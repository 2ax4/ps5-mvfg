/* allochook.c - ride-along hook on the game's sceKernelAllocateDirectMemory (2026-11-28).
 * Flat, position-independent, execute-only safe (no own data reads; the three addresses below are
 * movabs immediates the payload patches per copy). On each call: forward to the original, then log
 * the request into the shared ring. Two copies of this blob are installed (one per resolved GOT
 * slot/implementation); each carries its own forward target and source id.
 */
#include <stdint.h>

#include "alloc_mon_shared.h"

static inline __attribute__((always_inline)) struct allocmon_shared *sp(void) {
    uint64_t p;
    __asm__ volatile("movabsq $0x5a5a4d41425a5a5a, %0" : "=r"(p)); /* ALLOCMON_PLACEHOLDER */
    return (struct allocmon_shared *)(uintptr_t)p;
}

static inline __attribute__((always_inline)) uint64_t orig_fn(void) {
    uint64_t p;
    __asm__ volatile("movabsq $0x5a5a4f52495a5a5a, %0" : "=r"(p)); /* ALLOCMON_ORIG_PLACEHOLDER */
    return p;
}

static inline __attribute__((always_inline)) uint64_t src_id(void) {
    uint64_t p;
    __asm__ volatile("movabsq $0x5a5a5349445a5a5a, %0" : "=r"(p)); /* ALLOCMON_SRC_PLACEHOLDER */
    return p;
}

/* sceKernelAllocateDirectMemory(searchStart, searchEnd, len, alignment, memoryType, physAddrOut) */
typedef int32_t (*alloc_fn)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);

__attribute__((section(".text.entry"), used)) uint64_t
a_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    struct allocmon_shared *s = sp();
    const int32_t rc =
        ((alloc_fn)(uintptr_t)orig_fn())((int64_t)a, (int64_t)b, c, d, (int32_t)e, (int64_t *)(uintptr_t)f);
    if (s->n < ALLOCMON_MAX) {
        s->e[s->n].size = c;
        s->e[s->n].align = d;
        s->e[s->n].start = a;
        s->e[s->n].end = b;
        s->e[s->n].mtype = (int32_t)e;
        s->e[s->n].rc = rc;
        s->e[s->n].phys = (f != 0) ? *(const volatile uint64_t *)(uintptr_t)f : 0;
        s->e[s->n].src = (int32_t)src_id();
        s->n++;
    }
    s->seq++;
    return (uint64_t)(int64_t)rc;
}
