/* heap.cpp - M3c: override the module allocator so LARGE allocations (the driver's
 * 32 MB shader-compiler stack, ps5vk_pipeline.c PS5VK_COMPILE_STACK_BYTES) come
 * from GPU direct memory instead of the anonymous-mmap heap. In the game the
 * anonymous heap is tight (a 20 MB anonymous mmap fails) but direct memory has
 * >1 GiB free, and the driver already uses it for every GPU buffer. Without this
 * the compiler's pthread stack falls back to the small caller stack and the
 * ACO/SPIR-V compiler overflows it -> SIGSEGV in vkCreateComputePipelines.
 *
 * Small allocations (< 256 KiB) keep going to the system allocator (libSceLibcInternal),
 * whose address the loader stores in the shared struct (fn_malloc/fn_free/...). */
#include <cstddef>
#include <cstdint>
#include <cstring>

#define LSFG_LARGE_MIN   (256u * 1024u)     /* >= this -> direct memory */
#define LSFG_CHUNK       (64u * 1024u * 1024u)
#define LSFG_DIRECT_TYPE 12
#define LSFG_DIRECT_PROT 0x33
#define LSFG_PAGE        0x4000u            /* PS5 page = 16 KiB */
#define LSFG_MAX_CHUNKS  12                 /* up to 768 MiB of large allocations */

extern "C" {
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
}

/* system allocator, set once by lsfg_heap_init from the shared struct */
static void *(*g_malloc)(size_t) = nullptr;
static void (*g_free)(void *) = nullptr;
static void *(*g_calloc)(size_t, size_t) = nullptr;
static void *(*g_realloc)(void *, size_t) = nullptr;
static int (*g_posix_memalign)(void **, size_t, size_t) = nullptr;

extern "C" void lsfg_heap_init(void *(*m)(size_t), void (*f)(void *), void *(*c)(size_t, size_t),
                               void *(*r)(void *, size_t), int (*pm)(void **, size_t, size_t))
{
    g_malloc = m;
    g_free = f;
    g_calloc = c;
    g_realloc = r;
    g_posix_memalign = pm;
}

/* a bump allocator over direct-memory chunks. Large allocations are page-aligned
 * (pthread_attr_setstack needs it). A freed direct block goes back on a reuse list (best fit by its
 * capacity); chunk space itself is never returned.
 *
 * 2026-11-28 (13.00, run fg60-run2): the blocks used to be leaked on free. The driver mallocs and frees
 * a 32 MiB compiler stack for EVERY pipeline (ps5vk_pipeline.c PS5VK_COMPILE_STACK_BYTES), so 76
 * compiles wanted ~2.4 GiB of the 768 MiB cap: after ~24 the chunks were full (later compiles fell
 * back to a pthread-allocated stack), and the frame worker's 8 MiB stack then got NULL from both here
 * and the tight system heap -> "worker: stack 0 ... create -99", return 18, loop never armed. */
struct chunk { uint8_t *base; size_t size; size_t used; };
static chunk g_chunks[LSFG_MAX_CHUNKS];
static int g_nchunks = 0;

/* every direct block handed out: ptr, the size asked for (realloc copies that much), its capacity
 * (what it can be reused for) and whether it is free for reuse. A block must ALWAYS be recorded here:
 * free() of an unrecorded pointer goes to the system allocator, which must never see a direct block. */
#define LSFG_MAX_LARGE 512
struct large_rec { void *ptr; size_t size; size_t cap; bool freed; };
static large_rec g_large[LSFG_MAX_LARGE];
static int g_nlarge = 0;

/* the module allocates from several threads (its own, the driver's compile thread, the frame worker) */
static volatile int g_heap_lock = 0;
static void heap_lock(void)
{
    while (__atomic_exchange_n(&g_heap_lock, 1, __ATOMIC_ACQUIRE))
#if defined(__x86_64__) || defined(__i386__)
        __asm__ volatile("pause");
#elif defined(__aarch64__) || defined(__arm__)
        __asm__ volatile("yield");
#else
        __atomic_signal_fence(__ATOMIC_ACQUIRE);
#endif
}
static void heap_unlock(void)
{
    __atomic_store_n(&g_heap_lock, 0, __ATOMIC_RELEASE);
}

/* diagnostics: how the kernel answered the chunk requests (13.00 under the backport shim: the 64 MiB
 * type-12 chunks appear never to allocate late from the module's thread - see lsfg_heap_stats) */
static int32_t g_kernel_alloc_rc = 0, g_kernel_map_rc = 0;
static int g_kernel_tries = 0;

static void *record_new(void *p, size_t size)
{
    g_large[g_nlarge].ptr = p;
    g_large[g_nlarge].size = size;
    g_large[g_nlarge].cap = size;
    g_large[g_nlarge].freed = false;
    g_nlarge++;
    return p;
}

static void *direct_alloc_locked(size_t size, size_t align)
{
    if (size == 0)
        size = 1;
    if (align < sizeof(void *))
        align = sizeof(void *);
    if ((align & (align - 1)) != 0)
        align = LSFG_PAGE;
    /* 1. a freed block that fits (best fit, so an 8 MiB request leaves a 32 MiB block alone) */
    int best = -1;
    for (int i = 0; i < g_nlarge; i++) {
        const large_rec *r = &g_large[i];
        if (r->freed && r->cap >= size && ((uintptr_t)r->ptr & (align - 1)) == 0 &&
            (best < 0 || r->cap < g_large[best].cap))
            best = i;
    }
    if (best >= 0) {
        g_large[best].freed = false;
        g_large[best].size = size;
        return g_large[best].ptr;
    }
    /* 2. new space - only while it can be recorded */
    if (g_nlarge >= LSFG_MAX_LARGE)
        return nullptr;
    for (int i = 0; i < g_nchunks; i++) {
        /* align the ADDRESS, not the offset: the mapped base is only 16 KiB-aligned, so a 2 MiB
         * request needs base+off aligned (the old code aligned off alone and broke the contract) */
        size_t off = g_chunks[i].used;
        const size_t mis = ((uintptr_t)g_chunks[i].base + off) & (align - 1);
        if (mis)
            off += align - mis;
        if (off <= g_chunks[i].size && size <= g_chunks[i].size - off) {
            void *p = g_chunks[i].base + off;
            g_chunks[i].used = off + size;
            return record_new(p, size);
        }
    }
    if (g_nchunks >= LSFG_MAX_CHUNKS)
        return nullptr;
    size_t need = (size > LSFG_CHUNK) ? size : LSFG_CHUNK;
    need = (need + LSFG_PAGE - 1) & ~(LSFG_PAGE - 1);
    int64_t phys = -1;
    g_kernel_tries++;
    g_kernel_alloc_rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), need, LSFG_PAGE,
                                                      LSFG_DIRECT_TYPE, &phys);
    if (g_kernel_alloc_rc != 0)
        return nullptr;
    void *addr = nullptr;
    g_kernel_map_rc = sceKernelMapDirectMemory(&addr, need, LSFG_DIRECT_PROT, 0, phys, LSFG_PAGE);
    if (g_kernel_map_rc != 0 || !addr)
        return nullptr;
    chunk *ch = &g_chunks[g_nchunks++];
    ch->base = (uint8_t *)addr;
    ch->size = need;
    ch->used = 0;
    size_t off = 0;
    const size_t mis = (uintptr_t)ch->base & (align - 1);
    if (mis)
        off = align - mis;
    void *p = ch->base + off;
    ch->used = off + size;
    return record_new(p, size);
}

static void *direct_alloc(size_t size, size_t align)
{
    heap_lock();
    void *const p = direct_alloc_locked(size, align);
    heap_unlock();
    return p;
}

/* the record of a direct block (live or freed), or -1 for a system-heap pointer */
static int find_direct_locked(const void *p)
{
    for (int i = 0; i < g_nlarge; i++)
        if (g_large[i].ptr == p)
            return i;
    return -1;
}

/* a LIVE direct block, and the size it was asked for */
static bool is_direct(const void *p, size_t *size_out)
{
    heap_lock();
    const int i = find_direct_locked(p);
    const bool live = i >= 0 && !g_large[i].freed;
    if (live && size_out)
        *size_out = g_large[i].size;
    heap_unlock();
    return live;
}

/* for the module's logs: kernel chunk attempts, chunks held, the last kernel rcs, blocks recorded */
extern "C" void lsfg_heap_stats(int *tries, int *chunks, int32_t *alloc_rc, int32_t *map_rc, int *records)
{
    heap_lock();
    *tries = g_kernel_tries;
    *chunks = g_nchunks;
    *alloc_rc = g_kernel_alloc_rc;
    *map_rc = g_kernel_map_rc;
    *records = g_nlarge;
    heap_unlock();
}

/* 2026-12-01: when the kernel gives this heap no 64 MiB chunk (13.00 under the backport shim: "kernel chunk tries N,
 * chunks held 0"), every driver shader compile asked for its 32 MiB stack in vain and ran on the calling thread's own
 * stack (ps5vk_pipeline.c's last fallback, whose handler catches no stack overflow). Deep enough for LSFG's and
 * MOTION's shaders; FSR3's largest resolve took the game down inside the compiler. module_start probes for a kernel
 * chunk before it hands the device-memory pool to the driver, and on a no gives the heap the pool's last 64 MiB
 * (CPU-cached type 12, CPU read/write) - the compile stacks then come from here, freed and reused per compile. */
extern "C" bool lsfg_heap_probe(void)
{
    heap_lock();
    bool ok = g_nchunks > 0;
    if (!ok && g_nchunks < LSFG_MAX_CHUNKS) {
        int64_t phys = -1;
        g_kernel_tries++;
        g_kernel_alloc_rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), LSFG_CHUNK, LSFG_PAGE,
                                                          LSFG_DIRECT_TYPE, &phys);
        void *addr = nullptr;
        if (g_kernel_alloc_rc == 0)
            g_kernel_map_rc = sceKernelMapDirectMemory(&addr, LSFG_CHUNK, LSFG_DIRECT_PROT, 0, phys, LSFG_PAGE);
        if (g_kernel_alloc_rc == 0 && g_kernel_map_rc == 0 && addr) {
            chunk *ch = &g_chunks[g_nchunks++];
            ch->base = (uint8_t *)addr;
            ch->size = LSFG_CHUNK;
            ch->used = 0;
            ok = true;
        }
    }
    heap_unlock();
    return ok;
}
extern "C" void lsfg_heap_add_chunk(void *base, size_t size)
{
    heap_lock();
    if (base && size && g_nchunks < LSFG_MAX_CHUNKS) {
        chunk *ch = &g_chunks[g_nchunks++];
        ch->base = (uint8_t *)base;
        ch->size = size;
        ch->used = 0;
    }
    heap_unlock();
}

/* free a direct block for reuse; false = not ours (a system-heap pointer) */
static bool direct_free(void *p)
{
    heap_lock();
    const int i = find_direct_locked(p);
    if (i >= 0)
        g_large[i].freed = true; /* a second free of the same block stays a no-op */
    heap_unlock();
    return i >= 0;
}

extern "C" void *malloc(size_t size)
{
    if (size >= LSFG_LARGE_MIN) {
        void *p = direct_alloc(size, LSFG_PAGE);
        if (p)
            return p;
    }
    if (g_malloc)
        return g_malloc(size);
    return direct_alloc(size, 16); /* before lsfg_heap_init: serve from direct memory too */
}

extern "C" void free(void *p)
{
    if (!p)
        return;
    if (direct_free(p))
        return; /* back on the reuse list */
    if (g_free)
        g_free(p);
}

extern "C" void *calloc(size_t n, size_t s)
{
    if (n && s > (size_t)-1 / n)
        return nullptr;
    const size_t total = n * s;
    if (total >= LSFG_LARGE_MIN) {
        void *p = direct_alloc(total, LSFG_PAGE);
        if (p) {
            memset(p, 0, total);
            return p;
        }
        return nullptr;
    }
    if (g_calloc)
        return g_calloc(n, s);
    void *p = direct_alloc(total ? total : 1, 16);
    if (p)
        memset(p, 0, total ? total : 1);
    return p;
}

extern "C" void *realloc(void *p, size_t size)
{
    if (!p)
        return malloc(size);
    size_t old = 0;
    if (is_direct(p, &old)) {
        void *q = malloc(size);
        if (q) {
            const size_t copy = old < size ? old : size;
            if (copy)
                memcpy(q, p, copy);
            free(p); /* the old block goes back on the reuse list (after the copy) */
        }
        return q;
    }
    if (g_realloc)
        return g_realloc(p, size);
    return nullptr;
}

extern "C" int posix_memalign(void **memptr, size_t alignment, size_t size)
{
    if (alignment < sizeof(void *))
        alignment = sizeof(void *);
    if ((alignment & (alignment - 1)) != 0)
        return 22; /* EINVAL */
    if (size >= LSFG_LARGE_MIN || !g_posix_memalign) {
        void *p = direct_alloc(size, alignment);
        if (!p)
            return 12; /* ENOMEM */
        *memptr = p;
        return 0;
    }
    return g_posix_memalign(memptr, alignment, size);
}

/* aligned_alloc/memalign in terms of posix_memalign (which routes large to direct memory) */
extern "C" void *aligned_alloc(size_t alignment, size_t size)
{
    void *p = nullptr;
    if (posix_memalign(&p, alignment, size) != 0)
        return nullptr;
    return p;
}

extern "C" void *memalign(size_t alignment, size_t size)
{
    return aligned_alloc(alignment, size);
}
