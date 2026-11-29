/* emutls_simple.cpp - process-global emulated TLS for the injected module.
 *
 * Why: LLVM's emutls.c bootstraps per-thread storage through
 * pthread_key_create -> pthread_getspecific -> pthread_setspecific, and on this
 * console's game process the per-thread pthread state is broken for module
 * threads: pthread_setspecific faults at NULL+0x70 inside libkernel, and the
 * fs:0 thread pointer references unmapped memory (0x6ff904000). ACO's
 * thread_local instruction_buffer is the first thing on the compile path that
 * needs a TLS slot, so every shader compile died there (the marker-41 crash).
 *
 * The module has exactly six emutls variables (aco::instruction_buffer,
 * libc's call_once_context, debug_dump_flags.output/.rest, tl_qsort_r_arg,
 * tl_qsort_r_compar) and they are used on one thread at a time - the driver's
 * compile mutex serializes ACO - so a process-global slot table is a safe
 * replacement with no dependence on per-thread key storage at all.
 *
 * Control layout exactly as clang emits it on this target (verified against
 * the module ELF): { u64 size; u64 align; union { uintptr index } object;
 * void* value; } - 32 bytes, index 0 = unassigned, value 0 = zero-init. */
#include <cstdint>
#include <cstdlib>
#include <cstring>

extern "C" {

#define EMUTLS_SIMPLE_MAX_SLOTS 64

struct __emutls_control_simple
{
    uint64_t size;
    uint64_t align;
    union
    {
        uintptr_t index;
        void *address;
    } object;
    void *value;
};

static void *g_emutls_slots[EMUTLS_SIMPLE_MAX_SLOTS];
static uint64_t g_emutls_slot_count;
static volatile char g_emutls_lock;

__attribute__((visibility("default"))) void *__emutls_get_address(void *control)
{
    struct __emutls_control_simple *c = (struct __emutls_control_simple *)control;

    uintptr_t index = __atomic_load_n(&c->object.index, __ATOMIC_ACQUIRE);
    if (index == 0)
    {
        while (__atomic_test_and_set(&g_emutls_lock, __ATOMIC_ACQUIRE))
            ;
        index = c->object.index;
        if (index == 0)
        {
            index = ++g_emutls_slot_count;
            __atomic_store_n(&c->object.index, index, __ATOMIC_RELEASE);
        }
        __atomic_clear(&g_emutls_lock, __ATOMIC_RELEASE);
    }

    void *p = g_emutls_slots[index - 1];
    if (p == nullptr)
    {
        while (__atomic_test_and_set(&g_emutls_lock, __ATOMIC_ACQUIRE))
            ;
        p = g_emutls_slots[index - 1];
        if (p == nullptr)
        {
            uint64_t size = c->size ? c->size : 1;
            uint64_t align = c->align;
            if (align < sizeof(void *))
                align = sizeof(void *);
            if ((align & (align - 1)) != 0)
                align = 16;
            /* the module malloc: small -> system allocator, large -> direct memory */
            void *raw = malloc((size_t)(size + align));
            if (raw == nullptr)
                abort();
            p = (void *)(((uintptr_t)raw + align - 1) & ~(uintptr_t)(align - 1));
            if (c->value)
                memcpy(p, c->value, (size_t)size);
            else
                memset(p, 0, (size_t)size);
            g_emutls_slots[index - 1] = p;
        }
        __atomic_clear(&g_emutls_lock, __ATOMIC_RELEASE);
    }
    return p;
}

} /* extern "C" */
