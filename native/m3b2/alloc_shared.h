/* alloc_shared.h - M3b-2a: prove we can allocate fresh executable memory in the game and run code from it.
 * A one-shot SetFlip hook spawns a thread that mmaps RW memory; the payload copies a small code blob into it and lifts it
 * to R+X (kernel_mprotect); the thread then calls it. The blob writes a marker file via function pointers from this struct. */
#pragma once
#include <stdint.h>

#define A_MAGIC UINT64_C(0x6132334d46355350) /* "PS5FM32a" */
#define A_PLACEHOLDER UINT64_C(0x5a5a4132425a5a5a)

struct alloc_shared {
    uint64_t magic;
    uint64_t orig_setflip;
    uint64_t fn_create;  /* scePthreadCreate */
    uint64_t fn_usleep;  /* sceKernelUsleep */
    uint64_t fn_mmap;    /* mmap */
    uint64_t thread_entry_addr;
    uint64_t alloc_size; /* bytes to allocate for the code region */
    uint64_t run;
    /* function pointers the loaded blob uses (resolved by the payload) */
    uint64_t fn_open, fn_write, fn_close;
    char path[64];
    char msg[64];
    uint64_t msg_len;
    /* coordination */
    uint64_t calls;
    uint64_t created;
    int64_t create_rc;
    uint64_t tid;
    uint64_t alloc_base; /* mmap result (0 = failed) */
    int64_t alloc_errno;
    uint64_t alloc_done;
    uint64_t blob_ready; /* payload sets this once the blob is copied + made executable */
    uint64_t called;
    int64_t call_result;
    uint64_t heartbeat;
    uint64_t entry_offset; /* the thread calls alloc_base + entry_offset (e_entry - min_vaddr of the loaded PIE) */
    uint64_t fn_alloc_direct; /* sceKernelAllocateDirectMemory (for large modules; the anonymous mmap ceiling) */
    uint64_t fn_map_direct;   /* sceKernelMapDirectMemory */
    uint64_t alloc_pre;       /* a region pre-allocated by the loader (the reghook's mod_region). Non-zero =
                               * the thread uses it as alloc_base instead of allocating (13.00: the late
                               * spawned-thread alloc EAGAINs; the reghook allocates early where it works). */
    uint64_t init_array_addr; /* absolute address of the module's init_array (C++ static ctors), 0 = none */
    uint64_t init_array_count; /* number of entries */
    /* system allocator (resolved by the payload) so the module can route LARGE allocations
     * (the driver's 32 MB shader-compiler stack) to direct memory and keep small ones here */
    uint64_t fn_malloc;   /* system malloc */
    uint64_t fn_free;     /* system free */
    uint64_t fn_calloc;   /* system calloc */
    uint64_t fn_realloc;  /* system realloc */
    uint64_t fn_posix_memalign; /* system posix_memalign */
    /* M3e in-process load (2026-11-28): the in-game thread fills its own region by reading a prepared
     * image file, instead of the payload writing it from outside (that cross-process write wedges on
     * 13.00's region). Appended at the end: the module reads only the fields above, so its layout and
     * behavior are unchanged. path[] (above) holds the image file path. */
    uint64_t fn_read;        /* read, for the thread's file load */
    uint64_t image_size;     /* bytes to read from path into alloc_base (0 = old external-copy path) */
    uint64_t image_ready;    /* payload: the image file is complete, read it now */
    uint64_t image_loaded;   /* thread: 1 = full read, 2 = short read, 3 = open failed */
    uint64_t image_checksum; /* thread: fnv1a-64 of the bytes it read (the payload verifies) */
    /* 13.00: a big direct-memory pool the reghook mapped early; the module hands it to the driver
     * (ps5vk_ps5_set_pool) so device memory is bump-allocated from it, not mapped late (which EAGAINs). */
    uint64_t pool_base;
    uint64_t pool_bytes;
    /* a_sf's (the flip hook's) allocation results, so we can tell a late game-thread alloc apart from
     * a path that never ran: -111 = not attempted, else the sceKernelAllocateDirectMemory rc. */
    int64_t sf_mod_rc;
    int64_t sf_pool_rc;
    /* 13.00 late-placement (2026-11-28): the direct-memory size the reghook measured in the game, and
     * the availability probe, so the flip hook waits for the game's 6.2 GiB block to exist before it
     * takes the leftover fragment (searchEnd = dms; the old late path passed 0x380000000 > dms). */
    uint64_t dms;            /* 0 = unknown -> fall back to 0x380000000 */
    uint64_t fn_avail_direct;/* sceKernelAvailableDirectMemorySize */
    uint64_t avail_rc;       /* last probe */
    uint64_t avail_size;     /* largest free run */
    uint64_t avail_phys;
    /* the FIRST probe the flip hook makes (usually before the game's big block): if this is ENOMEM
     * while ~7 GiB is known free, the flip thread simply cannot query/allocate direct memory. */
    uint64_t first_avail_rc;
    uint64_t first_avail_size;
    uint64_t first_avail_phys;
    uint64_t first_probe_done;
    /* the stats overlay (m3b3/menu.inc): sensor functions the loader resolves by name in the game's libkernel
     * (0 = not exported there - that value shows "--"; importing them directly would abort the module load).
     * Their use follows PrefBar (X1NONs/PrefBar, GPL-3.0). Appended: every field above keeps its offset. */
    uint64_t fn_cpu_temp;    /* int sceKernelGetCpuTemperature(int *celsius) */
    uint64_t fn_soc_temp;    /* int sceKernelGetSocSensorTemperature(int sensor, int *celsius) - sensor 0 */
    uint64_t fn_fan_duty;    /* int sceKernelGetCurrentFanDuty(uint16_t *duty_q10, uint64_t *chassis) */
    uint64_t fn_cpu_usage;   /* int sceKernelGetCpuUsage(struct { int32 lo; uint32 tid; ts user, sys; } *, int32 *n) */
    uint64_t fn_thread_name; /* int sceKernelGetThreadName(uint32_t tid, char *name) */
    uint64_t fn_soc_clock;   /* int sceKernelGetSocClock(uint32_t domains[32]) - [20] = GPU MHz */
    uint64_t fn_soc_power;   /* int sceKernelGetSocPowerConsumption(uint32_t raw[28]) - mW in raw[lane * 3] */
};
