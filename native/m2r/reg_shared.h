/* reg_shared.h - shared between the RegisterBuffers2 hook (inside the game) and the arm/read payload.
 * Lives in the unused tail of the game's .bss. The hook rides along with the game's own buffer registration: it lets the
 * game's call run, then registers our extra buffers in the same instant using the game's own attribute pointer. */
#pragma once
#include <stdint.h>

#define REG_MAGIC UINT64_C(0x6765526d46355350)       /* identifies our resident struct ("PS5FmReg") */
#define REG_PLACEHOLDER UINT64_C(0x5a5a4d52425a5a5a) /* movabs immediate in reghook.c, patched to the struct address */
/* The reghook runs at the game's startup RegisterBuffers2, where large direct allocations succeed
 * (m2inj allocs 132 MB of buffers there). It ALSO pre-allocates the module's load region here, early,
 * so the loader never has to allocate it late from a spawned thread (which EAGAINs on 13.00 despite
 * free memory - a late/thread-context failure). 32 MiB covers the ~21 MB module with margin. */
#define MOD_REGION_BYTES UINT64_C(0x2000000)
/* 13.00: a big direct-memory pool the reghook maps early (where big maps work) for the driver's device
 * memory. 1.25 GiB covers LSFG's ~1 GB. type 12 = GPU host-visible (the driver's proven 11.40 type). */
#define MOD_POOL_BYTES UINT64_C(0x40000000)
/* 13.00: our allocations must NOT sit in the middle of the direct range. The game's startup makes
 * ONE contiguous allocation of 0x185c00000 (6228 MiB, type 1 WC_GARLIC) with
 * searchStart=0 / searchEnd=sceKernelGetDirectMemorySize(); eboot 0x894439d..0x89443cc, which aborts
 * (int 0x41) when the allocator cannot find a 6228 MiB run. The game's own blocks end at
 * 0x190e00000, so anything we take in between splits that run. The reghook now measures dms and
 * places us at the TOP of [0, dms): pool just below dms, module region just below the pool. The
 * fallback below is only used if the getter is unavailable. */
#define MOD_SEARCH_START INT64_C(0x200000000) /* fallback: no dms getter */
#define MOD_SEARCH_END INT64_C(0x340000000)
/* what the game needs to keep below our top block: its ~6414 MiB of type-11 blocks ending at
 * 0x190e00000 plus the single 0x185c00000 (6228 MiB) type-1 block */
#define GAME_LOW_END INT64_C(0x190e00000)
#define GAME_BIG_REQ INT64_C(0x185c00000)
/* The game always puts its 13 MiB type-11 block at 0x34c200000 (13,506 MiB) — the live allocmon
 * map shows it there on every run, and that spot must stay free: when our pool covered it, the block
 * fell into the 6,236 MiB type-1 run and the game's 6.2 GiB allocation failed by exactly 13 MiB.
 * We keep [GAME_TOP_BLOCK, dms) for the game, and put our pool just below GAME_TOP_BLOCK. */
#define GAME_TOP_BLOCK INT64_C(0x34c200000)
/* keep this much of the big run unused below our pool, so the 6,236 MiB block and the remaining
 * small type-11 blocks always have room */
#ifndef TOP_MARGIN
#define TOP_MARGIN INT64_C(0x8000000) /* 128 MiB */
#endif
/* type 12 = display/host-visible direct memory: the type that actually allocates on 13.00 after the
 * game's big block (type 0 WB_ONION returns EAGAIN from the same thread and range). The 11.40 driver
 * used type 12 for its device memory too, and PS5SX2 uses it on this console for CPU-heavy memory.
 * Type 11 (the game's own GPU-block type) is NOT CPU-cached: run fg60-run4's loop CPU-copied 33 MB
 * into/out of a type-11 pool in ~94 ms (~350 MB/s; 11.40 type 12: ~3.5 ms), so only 2.2 generated
 * frames/s. Item 36's "type-12 pool crashes the game" has no fault in its klog (only the close-time
 * suspend timeout), and its type-12 1 GiB allocation itself succeeded at the game's big call. */
#ifndef MOD_POOL_TYPE
#define MOD_POOL_TYPE 12
#endif

/* The second allocator's GOT slot and its unresolved (lazy PLT) value, eboot-relative (PPSA38500).
 * Firmware-independent: these are offsets in the game, not in a system library. */
#define REG_VA_GOT2 0xa3eb400u
#define REG_VA_GOT2_LAZY 0x8f68c96u
#define REG_VA_EBOOT_END 0xe7c8000u
/* reg_shared sits at eboot+0xe7c6000 and alloc_shared at +0xe7c7000: only this much is ours. h2[] runs past
 * that page if all 64 entries fill, so the hook stops logging at the last entry that fits. */
#define REG_SHARED_PAGE 0x1000u
/* hook2's fixed offset in the reghook blob (reghook.ld places it, build.sh checks it, m2inj arms cave + this).
 * 0xC80, not the original 0xC00: reg_entry grew past 0xC00 with clang 21 (3082 bytes); hook2 (677) still ends
 * before native/one's world-wait stub at cave + 0xF80. */
#define REG_HOOK2_OFF 0xC80u

struct reg_shared {
    uint64_t magic;
    uint64_t orig_register; /* original GOT value for sceVideoOutRegisterBuffers2 */
    uint64_t fn_alloc;      /* sceKernelAllocateDirectMemory (the scan-out buffers) */
    uint64_t fn_map;        /* sceKernelMapDirectMemory */
    uint64_t fn_mmap;       /* mmap - for the module region (CPU/flexible memory, NOT display memory:
                             * a 32 MB type-12 direct alloc here black-screens the 13.00 compositor) */
    uint64_t want_expand;   /* 1 = allocate + append our buffers when the game next registers */
    uint64_t nbuf;          /* how many buffers to append (<= 6) */
    uint64_t buf_bytes;     /* bytes per buffer */
    uint64_t mirror_rec;    /* 1 = our appended record copies the game's buffer-0 record (meta/r0/r1),
                             * only .data swapped to ours (13.00 diag: meta=0 may blank video) */
    uint64_t want_mod_region; /* 1 = pre-allocate the module region in the hook (default); 0 = skip it
                               * (control: 13.00 add0 black-screens with it, so isolate the alloc) */
    uint64_t mod_mem_type;    /* direct-memory type for the module region (0 = mmap/CPU instead).
                               * The driver needs GPU-window DIRECT memory (handoff fix #1: mmap fails /
                               * the driver can't run from it). type 12 is the DISPLAY type and
                               * black-screens 13.00; try a non-display type (e.g. 0 = WB_ONION). */
    /* written by the hook */
    uint64_t seen_calls;    /* how many times the game called RegisterBuffers2 since arming */
    uint64_t last[5];       /* handle, setIndex, startIndex, count, attr of the most recent game call */
    uint64_t alloc_done;
    int64_t alloc_rc[6];
    int64_t map_rc[6];
    uint64_t buf_phys[6];
    uint64_t buf_virt[6];
    int64_t game_rc;        /* rc of the combined registration (or the fallback original) */
    uint64_t expanded;      /* 1 = the combined game+ours registration succeeded */
    int64_t expand_rc;      /* rc of the combined call */
    uint64_t our_start;     /* the buffer index our buffers got (game's count) */
    uint64_t final_count;   /* total buffers registered in the combined call */
    uint64_t fallback;      /* 1 = combined call failed, fell back to the game's original call */
    uint64_t game_bufs[2];  /* the game's own buffer .data addresses of its LATEST registration (read live) */
    uint64_t raw_rec[12];   /* the first 96 bytes of the game's buffer-record array, as the hook saw it,
                             * so we can read 13.00's actual record stride/layout (11.40 was 0x20 = 4 u64) */
    /* the module's load region, pre-allocated early by the hook (MOD_REGION_BYTES). 0 = not allocated. */
    uint64_t mod_region;        /* virt address the module loads at (ldbase) */
    uint64_t mod_region_bytes;  /* its size (MOD_REGION_BYTES) */
    int64_t mod_alloc_rc;       /* sceKernelAllocateDirectMemory rc for it */
    int64_t mod_map_rc;         /* sceKernelMapDirectMemory rc for it */
    /* the driver's device-memory pool, mapped early (type 12, GPU host-visible) */
    uint64_t pool_base;
    uint64_t pool_bytes;
    int64_t pool_alloc_rc;
    int64_t pool_map_rc;
    /* 13.00 top-placement: the game's direct-memory size at registration, the availability probe,
     * and where the pool actually landed. Appended so every earlier offset stays put. */
    uint64_t fn_dms;        /* resolved sceKernelGetDirectMemorySize (0 = unavailable) */
    uint64_t fn_avail;      /* resolved sceKernelAvailableDirectMemorySize (0 = unavailable) */
    int64_t dms;            /* the value the hook measured in the game process */
    int64_t avail_rc;       /* rc of the availability probe over [0, dms) */
    uint64_t avail_size;    /* largest free run the probe reported */
    int64_t avail_phys;     /* its physical address */
    uint64_t pool_phys;     /* physical address of the pool */
    uint64_t top_use;       /* bytes we placed at the top (region + pool) */
    /* second allocator (the 6.2 GiB call's import; 0x800299610 on 13.00 only - a system-library address,
     * different on every firmware, so it is never hardcoded: fn_alloc2 = 0 means "read the GOT slot live at
     * registration, and skip hook2 if it is still unresolved"). Patched into its GOT slot at
     * registration and hooked on the game's MAIN thread, where sceKernelAvailableDirectMemorySize
     * actually works (the flip thread returns ENOMEM even with 7 GiB free). Every call and the free
     * space after it is logged here. */
    uint64_t fn_alloc2;
    uint64_t fn_mprotect;
    uint64_t got2;
    uint64_t hook2_addr;
    uint64_t h2_installed;
    uint64_t h2_seq;
    uint64_t h2_n;
    uint64_t h2_total;      /* sum of sizes seen by hook2 (to trigger after the type-11 total) */
    uint64_t late_done;     /* hook2 has attempted the post-big-block allocation */
    /* The game may register its display buffers more than once (11.60; HDR on 13.00): a later registration
     * of the same handle/set/start gets ours appended again, otherwise the frame loop's indices 2..5 vanish
     * (flips fail 0x8029000a). expand_count counts the combined calls; expand_rc holds the latest rc,
     * expand_first_rc the first. */
    uint64_t expand_count;  /* combined (game + ours) registrations made */
    int64_t expand_first_rc; /* rc of the first one (expand_rc holds the latest) */
    /* Identity of the registration our buffers were first appended to; a different set is left alone. */
    uint64_t first_handle;
    uint64_t first_set;
    uint64_t first_start;
    /* The attribute struct copied at CALL time (the game's pointer is stale later); attr0 = the first call (any
     * set, a diagnostic), attr1 = the latest registration ours were appended to. Its pixel-format word (attr1[4])
     * is what the module's HDR veto reads. */
    uint64_t attr0[8];
    uint64_t attr1[8];
    uint64_t first_attr_seen;
    struct h2_ent {
        uint64_t size, start, end, phys;
        int32_t type;
        int32_t rc;
        int64_t avail_rc;
        uint64_t avail_size;
        int64_t avail_phys;
    } h2[64];
};
