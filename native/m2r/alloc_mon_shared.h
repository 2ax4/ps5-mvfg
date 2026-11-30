/* alloc_mon_shared.h - log the game's own sceKernelAllocateDirectMemory calls (2026-11-28).
 * A ride-along hook on the game's AllocateDirectMemory GOT records each call (size, align, type, rc,
 * phys) into a ring in the game's .bss, so we can see how much direct memory the game reserves, when,
 * and whether any fails/frees - to decide whether "let the game allocate first, then us" has room. */
#pragma once
#include <stdint.h>

#define ALLOCMON_MAGIC UINT64_C(0x6e6f6d4146355350)       /* "PS5FAmon" */
#define ALLOCMON_PLACEHOLDER UINT64_C(0x5a5a4d41425a5a5a) /* movabs immediate the payload patches */
#define ALLOCMON_ORIG_PLACEHOLDER UINT64_C(0x5a5a4f52495a5a5a) /* per-blob forward target */
#define ALLOCMON_SRC_PLACEHOLDER UINT64_C(0x5a5a5349445a5a5a)  /* per-blob source id */
#define ALLOCMON_MAX 128

struct alloc_log {
    uint64_t size;
    uint64_t align;
    uint64_t phys;  /* *physAddrOut after the call (0 on failure) */
    uint64_t start; /* searchStart */
    uint64_t end;   /* searchEnd */
    int32_t mtype;
    int32_t rc;     /* AllocateDirectMemory return (0 = ok, 0x80020023 = EAGAIN) */
    int32_t src;    /* which hooked slot/implementation made the call */
};

struct allocmon_shared {
    uint64_t magic;
    uint64_t orig_alloc; /* original GOT value for sceKernelAllocateDirectMemory */
    uint64_t seq;        /* total calls seen (may exceed ALLOCMON_MAX) */
    uint64_t n;          /* entries stored (<= ALLOCMON_MAX) */
    struct alloc_log e[ALLOCMON_MAX];
};
