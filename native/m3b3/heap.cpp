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
#include <fcntl.h>
#include <unistd.h>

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

/* 2026-12-02 diagnostics: /data/ps5-fg/logs/ps5-heap.txt. A large request the direct chunks had no room for is written at once
 * (the process may not live to report it: on 13.00 the game closed inside the shader compiler when MOTION's resolve
 * grew), and lsfg_heap_dump() writes the chunks and the block table. No allocation and no formatting library here:
 * open / write / close only. At most 160 lines a session. */
static int g_heap_notes = 0;
static char *put_s(char *o, const char *t)
{
    while (*t)
        *o++ = *t++;
    return o;
}
static char *put_u(char *o, unsigned long long v)
{
    char t[24];
    int n = 0;
    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        *o++ = t[--n];
    return o;
}
static void heap_write(const char *b, size_t n)
{
    const int first = g_heap_notes++ == 0;
    const int fd = open("/data/ps5-fg/logs/ps5-heap.txt", O_WRONLY | O_CREAT | (first ? O_TRUNC : O_APPEND), 0666);
    if (fd >= 0) {
        (void)!write(fd, b, n);
        close(fd);
    }
}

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

/* requests passed to the system heap (calls, bytes asked for - not what is live), and one it refused */
static volatile unsigned long long g_sys_calls = 0, g_sys_bytes = 0;
static void heap_small(const char *what, size_t size)
{
    if (g_heap_notes >= 160)
        return;
    char b[200];
    char *o = b;
    o = put_s(o, "SYSTEM HEAP REFUSED ");
    o = put_s(o, what);
    o = put_s(o, " ");
    o = put_u(o, size);
    o = put_s(o, " bytes (after ");
    o = put_u(o, g_sys_calls);
    o = put_s(o, " calls, ");
    o = put_u(o, g_sys_bytes >> 10);
    o = put_s(o, " KiB asked for in all)");
    *o++ = (char)10;
    heap_write(b, (size_t)(o - b));
}

/* a large request with no room in the chunks: what was asked, what the system heap answered, and the chunks' state */
static void heap_note(const char *what, size_t size, int sys_tried, const void *sys)
{
    static int stacks = 0;
    if (g_heap_notes >= 160 || (size == 32u * 1024u * 1024u && ++stacks > 3))
        return;
    char b[320];
    char *o = b;
    heap_lock();
    size_t used = 0, total = 0, free_blocks = 0, free_max = 0;
    for (int i = 0; i < g_nchunks; i++)
        used += g_chunks[i].used, total += g_chunks[i].size;
    for (int i = 0; i < g_nlarge; i++)
        if (g_large[i].freed) {
            free_blocks++;
            if (g_large[i].cap > free_max)
                free_max = g_large[i].cap;
        }
    const int blocks = g_nlarge, chunks = g_nchunks;
    heap_unlock();
    o = put_s(o, what);
    o = put_s(o, " ");
    o = put_u(o, size);
    o = put_s(o, " bytes: no room in the chunks");
    o = put_s(o, !sys_tried ? " -> NULL (no system fallback)" : (sys ? " -> the system heap gave it" : " -> the system heap: NULL"));
    o = put_s(o, " | chunks ");
    o = put_u(o, (unsigned long long)chunks);
    o = put_s(o, ", used ");
    o = put_u(o, used >> 10);
    o = put_s(o, " of ");
    o = put_u(o, total >> 10);
    o = put_s(o, " KiB, blocks ");
    o = put_u(o, (unsigned long long)blocks);
    o = put_s(o, ", free ");
    o = put_u(o, free_blocks);
    o = put_s(o, " (largest ");
    o = put_u(o, free_max >> 10);
    o = put_s(o, " KiB)");
    *o++ = (char)10;
    heap_write(b, (size_t)(o - b));
}

static void lsfg_heap_arena_line(const char *title); /* below: the arena's state */
/* the chunks and every block (KiB; f = free for reuse), under a title */
extern "C" void lsfg_heap_dump(const char *title)
{
    static char b[8192];
    static volatile int busy = 0;
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE))
        return;
    char *o = b;
    o = put_s(o, "-- ");
    o = put_s(o, title);
    o = put_s(o, ": ");
    heap_lock();
    for (int i = 0; i < g_nchunks; i++) {
        o = put_s(o, "chunk ");
        o = put_u(o, g_chunks[i].used >> 10);
        o = put_s(o, "/");
        o = put_u(o, g_chunks[i].size >> 10);
        o = put_s(o, " KiB; ");
    }
    o = put_s(o, "system heap calls ");
    o = put_u(o, g_sys_calls);
    o = put_s(o, " for ");
    o = put_u(o, g_sys_bytes >> 10);
    o = put_s(o, " KiB; kernel tries ");
    o = put_u(o, (unsigned long long)g_kernel_tries);
    o = put_s(o, "; blocks:");
    for (int i = 0; i < g_nlarge && o < b + sizeof(b) - 64; i++) {
        o = put_s(o, " ");
        o = put_u(o, g_large[i].cap >> 10);
        if (g_large[i].freed)
            o = put_s(o, "f");
        else if (g_large[i].size != g_large[i].cap) {
            o = put_s(o, "(");
            o = put_u(o, g_large[i].size >> 10);
            o = put_s(o, ")");
        }
    }
    heap_unlock();
    *o++ = (char)10;
    heap_write(b, (size_t)(o - b));
    lsfg_heap_arena_line(title);
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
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

/* ---- the arena: the module's own small blocks while a shader is compiled (2026-12-02) ----
 * Small allocations go to the game's own heap (above), and in the game that heap is nearly full: on a PS5 Pro 13.00 it
 * refused a 6,848-byte request in the middle of compiling MOTION's resolve once that shader had grown from 12,958 to
 * 15,981 words (/data/ps5-fg/logs/ps5-heap.txt: "SYSTEM HEAP REFUSED"), and Mesa does not check - the game closed in
 * nir_opt_copy_prop_vars. Every compile before had fitted in what the game happened to leave free. So while a compile
 * runs (lsfg_heap_scope: LSFG's, MOTION's, FSR3's and the sharpening pass's pipelines; LSFG's since 2026-12-03) small
 * blocks come from an arena of our own instead: the 32 MiB stack of module_start's thread test, which was never freed or
 * used again. Outside a scope nothing changes; a block is recognised by its address whoever frees it, and whenever.
 * Size classes (16-byte steps to 1 KiB, then four an octave), a free list each, new blocks cut from the top; no
 * splitting or joining - a compile's blocks all come back at its end and the next one asks for the same sizes. With
 * no room left the request goes to the system heap as before. */
#define ARENA_CLASSES 100
#define ARENA_MAGIC 0xA7E4u
struct arena_hdr { uint32_t cap; uint16_t cls; uint16_t magic; uint64_t pad; }; /* 16 bytes: blocks stay 16-aligned */
static uint8_t *g_arena_base = nullptr;
static size_t g_arena_size = 0, g_arena_used = 0, g_arena_live = 0, g_arena_live_peak = 0;
static void *g_arena_free[ARENA_CLASSES];
static volatile int g_arena_scope = 0;
static unsigned long long g_arena_allocs = 0, g_arena_full = 0;
static unsigned long long g_arena_full_bytes = 0; /* what the requests it had no room for asked for, in all */
static size_t g_arena_full_max = 0;               /* and the largest of them */

static uint32_t arena_class(size_t size, size_t *cap)
{
    if (size <= 1024) {
        const size_t k = size ? (size + 15) >> 4 : 1;
        *cap = k << 4;
        return (uint32_t)k; /* 1..64 */
    }
    const unsigned msb = 63u - (unsigned)__builtin_clzll((unsigned long long)(size - 1)); /* 10..17 */
    const size_t step = (size_t)1 << (msb - 2);
    const size_t c = (size + step - 1) & ~(step - 1);
    *cap = c;
    return 64u + (msb - 10u) * 4u + (uint32_t)((c >> (msb - 2)) - 4u); /* 65..96 */
}
static bool arena_on(void)
{
    return g_arena_base != nullptr && __atomic_load_n(&g_arena_scope, __ATOMIC_ACQUIRE) > 0;
}
static void *arena_alloc(size_t size)
{
    size_t cap = 0;
    const uint32_t cls = arena_class(size, &cap);
    heap_lock();
    void *p = g_arena_free[cls];
    if (p)
        g_arena_free[cls] = *(void **)p;
    else if (g_arena_used + cap + sizeof(arena_hdr) <= g_arena_size) {
        arena_hdr *const h = (arena_hdr *)(g_arena_base + g_arena_used);
        g_arena_used += cap + sizeof(arena_hdr);
        h->cap = (uint32_t)cap;
        h->cls = (uint16_t)cls;
        h->magic = ARENA_MAGIC;
        h->pad = 0;
        p = h + 1;
    } else {
        /* 2026-12-03: no room left at the top - a free block of a larger class instead (no splitting: the rest of it
         * idles until the block comes back to its own list), at most 4x the request (+ 4 KiB) so small requests do
         * not eat the big blocks. The compile's live blocks peaked far below the arena (main 9a55b84 on a Pro: 18.8 of
         * 32 MiB) while the top ran out through blocks of other sizes: 34086 requests went to the system heap - v0.8
         * had 0, and the game's heap running out was v0.8's start-up crash on a base PS5. */
        for (int pass = 0; pass < 2 && !p; pass++) /* then, last before the system heap, any larger free block */
        for (uint32_t c = cls + 1; c < ARENA_CLASSES && !p; c++) {
            void *const b = g_arena_free[c];
            if (!b)
                continue;
            const size_t bcap = ((const arena_hdr *)b - 1)->cap;
            if (pass == 0 && bcap > 4 * cap + 4096)
                break;
            g_arena_free[c] = *(void **)b;
            p = b;
            cap = bcap;
        }
    }
    if (p) {
        g_arena_allocs++;
        g_arena_live += cap;
        if (g_arena_live > g_arena_live_peak)
            g_arena_live_peak = g_arena_live;
    } else {
        g_arena_full++;
        g_arena_full_bytes += size;
        if (size > g_arena_full_max)
            g_arena_full_max = size;
    }
    heap_unlock();
    return p;
}
/* the block's capacity if p is one of the arena's, else 0 */
static size_t arena_cap(const void *p)
{
    const uint8_t *const q = (const uint8_t *)p;
    if (!g_arena_base || q < g_arena_base + sizeof(arena_hdr) || q >= g_arena_base + g_arena_size ||
        ((uintptr_t)q & 15u) != 0)
        return 0;
    const arena_hdr *const h = (const arena_hdr *)q - 1;
    return h->magic == ARENA_MAGIC && h->cls < ARENA_CLASSES ? h->cap : 0;
}
static bool arena_free(void *p)
{
    const size_t cap = arena_cap(p);
    if (!cap)
        return false;
    const uint32_t cls = ((const arena_hdr *)p - 1)->cls;
    heap_lock();
    *(void **)p = g_arena_free[cls];
    g_arena_free[cls] = p;
    g_arena_live -= cap;
    heap_unlock();
    return true;
}
/* the bytes the requests it had no room for asked for (they went to the system heap), and the largest */
extern "C" void lsfg_heap_arena_misses(unsigned long long *bytes, size_t *largest)
{
    heap_lock();
    *bytes = g_arena_full_bytes;
    *largest = g_arena_full_max;
    heap_unlock();
}
/* module_start hands over a block nobody else uses (its thread test's stack) */
extern "C" void lsfg_heap_arena(void *base, size_t size)
{
    heap_lock();
    if (!g_arena_base && base && size >= (1u << 20) && ((uintptr_t)base & 15u) == 0) {
        g_arena_base = (uint8_t *)base;
        g_arena_size = size;
        g_arena_used = 0;
    }
    heap_unlock();
}
/* +1 before pipelines are built, -1 after: small blocks come from the arena in between (any thread) */
extern "C" void lsfg_heap_scope(int delta)
{
    __atomic_add_fetch(&g_arena_scope, delta, __ATOMIC_ACQ_REL);
}
extern "C" void lsfg_heap_arena_stats(size_t *size, size_t *used, size_t *live, size_t *peak, unsigned long long *allocs,
                                      unsigned long long *full)
{
    heap_lock();
    *size = g_arena_size;
    *used = g_arena_used;
    *live = g_arena_live;
    *peak = g_arena_live_peak;
    *allocs = g_arena_allocs;
    *full = g_arena_full;
    heap_unlock();
}

static void lsfg_heap_arena_line(const char *title)
{
    char b[256];
    char *o = b;
    heap_lock();
    const size_t size = g_arena_size, used = g_arena_used, live = g_arena_live, peak = g_arena_live_peak;
    const unsigned long long allocs = g_arena_allocs, full = g_arena_full;
    heap_unlock();
    o = put_s(o, "-- ");
    o = put_s(o, title);
    o = put_s(o, ": arena ");
    o = put_u(o, size >> 10);
    o = put_s(o, " KiB, cut ");
    o = put_u(o, used >> 10);
    o = put_s(o, ", live ");
    o = put_u(o, live >> 10);
    o = put_s(o, ", live peak ");
    o = put_u(o, peak >> 10);
    o = put_s(o, " KiB; ");
    o = put_u(o, allocs);
    o = put_s(o, " blocks handed out, ");
    o = put_u(o, full);
    o = put_s(o, " requests it had no room for");
    *o++ = (char)10;
    heap_write(b, (size_t)(o - b));
}

extern "C" void *malloc(size_t size)
{
    if (size >= LSFG_LARGE_MIN) {
        void *p = direct_alloc(size, LSFG_PAGE);
        if (p)
            return p;
        if (g_malloc) {
            void *q = g_malloc(size);
            heap_note("malloc", size, 1, q);
            return q;
        }
    } else if (arena_on()) {
        void *p = arena_alloc(size);
        if (p)
            return p;
    }
    if (g_malloc) {
        void *q = g_malloc(size);
        g_sys_calls++;
        g_sys_bytes += size;
        if (!q)
            heap_small("malloc", size);
        return q;
    }
    return direct_alloc(size, 16); /* before lsfg_heap_init: serve from direct memory too */
}

extern "C" void free(void *p)
{
    if (!p)
        return;
    if (arena_free(p))
        return; /* back on its size class's list */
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
        heap_note("calloc", total, 0, nullptr);
        return nullptr;
    }
    if (arena_on()) {
        void *p = arena_alloc(total);
        if (p) {
            memset(p, 0, total ? total : 1);
            return p;
        }
    }
    if (g_calloc) {
        void *q = g_calloc(n, s);
        g_sys_calls++;
        g_sys_bytes += total;
        if (!q)
            heap_small("calloc", total);
        return q;
    }
    void *p = direct_alloc(total ? total : 1, 16);
    if (p)
        memset(p, 0, total ? total : 1);
    return p;
}

extern "C" void *realloc(void *p, size_t size)
{
    if (!p)
        return malloc(size);
    const size_t acap = arena_cap(p);
    if (acap) {
        if (size <= acap)
            return p; /* it fits where it is */
        void *q = malloc(size);
        if (q) {
            memcpy(q, p, acap);
            free(p);
        }
        return q;
    }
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
    if (g_realloc) {
        void *q = g_realloc(p, size);
        g_sys_calls++;
        g_sys_bytes += size;
        if (!q && size)
            heap_small("realloc", size);
        return q;
    }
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
    if (alignment <= 16 && arena_on()) {
        void *p = arena_alloc(size);
        if (p) {
            *memptr = p;
            return 0;
        }
    }
    const int rc = g_posix_memalign(memptr, alignment, size);
    g_sys_calls++;
    g_sys_bytes += size;
    if (rc != 0)
        heap_small("posix_memalign", size);
    return rc;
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
