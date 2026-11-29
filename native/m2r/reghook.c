/* reghook.c - rides along with the game's own sceVideoOutRegisterBuffers2 (2026-11-26, AI-assisted).
 *
 * Flat, position-independent blob (reghook.ld), entry at offset 0, execute-only safe (no data reads of its own; the
 * shared-struct address is a movabs immediate the payload patches). The game's RegisterBuffers2 GOT slot points here.
 * On each call we forward to the game's original registration unchanged, then - at that same moment, the one time the
 * system accepts new scan-out buffers - register our own extra buffers appended after the game's, reusing the game's own
 * attribute pointer so the pixel format matches exactly.
 */
#include <stdint.h>

#include "reg_shared.h"

static inline __attribute__((always_inline)) struct reg_shared *sp(void) {
    uint64_t p;
    __asm__ volatile("movabsq $0x5a5a4d52425a5a5a, %0" : "=r"(p)); /* REG_PLACEHOLDER */
    return (struct reg_shared *)(uintptr_t)p;
}

typedef int32_t (*reg_fn)(int32_t, int32_t, int32_t, void *, int32_t, void *, int32_t, void *);

__attribute__((section(".text.entry"), used)) uint64_t
reg_entry(uint64_t handle, uint64_t set_index, uint64_t start_index, uint64_t buffers, uint64_t count, uint64_t attr,
          uint64_t a7, uint64_t a8) {
    struct reg_shared *s = sp();
    s->seen_calls++;
    /* install the second-allocator hook (13.00): the 6.2 GiB call goes through a different import
     * (0x800299610) than libkernel's AllocateDirectMemory. Patch its GOT slot here, at registration,
     * on the game's main thread - where direct-memory queries/allocations actually work. */
    if (!s->fn_alloc2 && s->got2 && !s->h2_installed) {
        /* not resolved when m2inj armed us: read the slot now, on the game's main thread. Accept it only if it
         * points outside the eboot (a resolved system-library address); otherwise hook2 stays off. */
        const uint64_t eb = s->got2 - REG_VA_GOT2;
        const uint64_t live = *(volatile const uint64_t *)(uintptr_t)s->got2;
        if (live && (live < eb || live >= eb + REG_VA_EBOOT_END))
            s->fn_alloc2 = live;
    }
    if (s->fn_alloc2 && s->got2 && s->hook2_addr && !s->h2_installed) {
        int ok = 0;
        if (s->fn_mprotect) {
            typedef int (*mp_t)(void *, uint64_t, int);
            ok = (((mp_t)s->fn_mprotect)((void *)(uintptr_t)(s->got2 & ~UINT64_C(0xfff)), 0x1000, 3 /* RW */) == 0);
        }
        if (ok) {
            *(volatile uint64_t *)(uintptr_t)s->got2 = s->hook2_addr;
            s->h2_installed = 1;
        }
    }
    s->last[0] = handle;
    s->last[1] = set_index;
    s->last[2] = start_index;
    s->last[3] = count;
    s->last[4] = attr;

    /* dump the game's raw buffer-record array (first 96 bytes) so we can read 13.00's actual record
     * layout/stride; the array is in the eboot's data, a 96-byte read is in-bounds. */
    if (buffers) {
        const uint64_t *rb = (const uint64_t *)(uintptr_t)buffers;
        for (int i = 0; i < 12; i++)
            s->raw_rec[i] = rb[i];
    }

    if (s->want_expand && !s->alloc_done && s->fn_alloc && s->fn_map) {
        typedef int32_t (*alloc_t)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
        typedef int32_t (*map_t)(void **, uint64_t, int32_t, int32_t, int64_t, uint64_t);
        uint64_t n = s->nbuf > 6 ? 6 : s->nbuf;
        for (uint64_t i = 0; i < n; i++) {
            int64_t phys = 0;
            s->alloc_rc[i] = ((alloc_t)s->fn_alloc)(0, 0x380000000LL, s->buf_bytes, 0x20000, 12, &phys);
            s->buf_phys[i] = (uint64_t)phys;
            if (s->alloc_rc[i] == 0) {
                void *v = 0;
                s->map_rc[i] = ((map_t)s->fn_map)(&v, s->buf_bytes, 0x33, 0, phys, 0x20000);
                s->buf_virt[i] = (uint64_t)(uintptr_t)v;
            }
        }
        /* ---- 13.00: place our direct memory at the TOP of [0, dms) ----
         * The game later allocates one contiguous 0x185c00000 (6228 MiB) WC_GARLIC block with
         * searchStart 0 / searchEnd dms (eboot 0x894439d). Its own blocks end at 0x190e00000, so any
         * allocation in the middle splits that run and the game aborts (int 0x41 -> SIGBUS). We
         * measure dms here, keep GAME_LOW_END + GAME_BIG_REQ free below us, and take the top. */
        typedef int64_t (*dms_t)(void);
        typedef int32_t (*avail_t)(int64_t, int64_t, uint64_t, uint64_t *, int64_t *);
        int64_t dms = s->fn_dms ? ((dms_t)s->fn_dms)() : 0;
        s->dms = dms;
        if (dms > 0 && s->fn_avail) {
            uint64_t asz = 0;
            int64_t aphys = -1;
            s->avail_rc = ((avail_t)s->fn_avail)(0, dms, 0x200000, &asz, &aphys);
            s->avail_size = asz;
            s->avail_phys = aphys;
        }
        const int64_t region_bytes = MOD_REGION_BYTES;
        /* module region: the very top of the direct range (above the game's 13 MiB block spot) */
        int64_t region_top = dms > 0 ? dms : MOD_SEARCH_END;
        int64_t region_start = (region_top - region_bytes) & ~(int64_t)0x1fffff;
        /* driver pool: just below the game's fixed top block at GAME_TOP_BLOCK, so that spot and the
         * 6,236 MiB type-1 run below stay free */
        int64_t pool_top;
        int64_t pool_max;
        if (dms > GAME_TOP_BLOCK + (int64_t)0x1000000) {
            pool_top = GAME_TOP_BLOCK;
            pool_max = GAME_TOP_BLOCK - GAME_LOW_END - GAME_BIG_REQ - TOP_MARGIN;
        } else if (dms > 0) {
            pool_top = dms;
            pool_max = dms - (GAME_LOW_END + GAME_BIG_REQ) - TOP_MARGIN;
        } else {
            /* no getter: keep the old middle-of-the-range probe window (diagnostic only) */
            pool_top = MOD_SEARCH_END;
            pool_max = 0x14000000;
        }
        int64_t pool_want = (int64_t)MOD_POOL_BYTES;
        if (pool_want > pool_max)
            pool_want = pool_max & ~(int64_t)0x1fffff;
        if (pool_want < 0)
            pool_want = 0;
        int64_t pool_start = (pool_top - pool_want) & ~(int64_t)0x1fffff;
        if (pool_start < 0)
            pool_start = 0;
        s->top_use = (uint64_t)(region_bytes + pool_want);
        if (s->want_mod_region && s->mod_mem_type != 0xFF) {
            int64_t phys = 0;
            s->mod_alloc_rc = ((alloc_t)s->fn_alloc)(region_start, region_start + region_bytes, MOD_REGION_BYTES,
                                                     0x20000, (int32_t)s->mod_mem_type, &phys);
            if (s->mod_alloc_rc == 0) {
                void *v = 0;
                s->mod_map_rc = ((map_t)s->fn_map)(&v, MOD_REGION_BYTES, 0x33, 0, phys, 0x20000);
                if (s->mod_map_rc == 0) {
                    s->mod_region = (uint64_t)(uintptr_t)v;
                    s->mod_region_bytes = MOD_REGION_BYTES;
                }
            }
        } else if (s->want_mod_region && s->fn_mmap) {
            typedef void *(*mmap_t)(void *, uint64_t, int, int, int, int64_t);
            void *m = ((mmap_t)s->fn_mmap)(0, MOD_REGION_BYTES, 0x3, 0x1002, -1, 0); /* RW, PRIVATE|ANON */
            if (m != (void *)-1 && m != 0) {
                s->mod_region = (uint64_t)(uintptr_t)m;
                s->mod_region_bytes = MOD_REGION_BYTES;
                s->mod_alloc_rc = 0;
                s->mod_map_rc = 0;
            } else {
                s->mod_alloc_rc = -1;
            }
        }
        if (s->want_mod_region) {
            if (pool_want > 0) {
                int64_t pphys = 0;
                s->pool_alloc_rc = ((alloc_t)s->fn_alloc)(pool_start, pool_start + pool_want, (uint64_t)pool_want,
                                                          0x200000, MOD_POOL_TYPE, &pphys);
                if (s->pool_alloc_rc == 0) {
                    void *v = 0;
                    s->pool_map_rc = ((map_t)s->fn_map)(&v, (uint64_t)pool_want, 0x33, 0, pphys, 0x200000);
                    if (s->pool_map_rc == 0) {
                        s->pool_base = (uint64_t)(uintptr_t)v;
                        s->pool_bytes = (uint64_t)pool_want;
                        s->pool_phys = (uint64_t)pphys;
                    }
                }
            }
        }
        s->alloc_done = 1;
    }

    struct vbuf {
        uint64_t data, meta, r0, r1;
    };

    if (s->want_expand && s->alloc_done && attr) {
        /* Register the game's buffers AND ours in the game's own single call: copy the game's records, append ours,
         * and call RegisterBuffers2 once with the larger count. This is the normal multi-buffer path (not a second
         * registration), so the system accepts it. Done on EVERY registration, not only the first: a game that
         * registers again (11.60) would otherwise drop ours, and our indices would no longer exist. */
        const struct vbuf *gb = (const struct vbuf *)(uintptr_t)buffers;
        uint64_t gc = count > 8 ? 8 : count;
        uint64_t n = s->nbuf > 6 ? 6 : s->nbuf;
        struct vbuf ext[14];
        for (uint64_t i = 0; i < gc; i++) {
            ext[i] = gb[i];
            if (i < 2)
                s->game_bufs[i] = gb[i].data;
        }
        for (uint64_t i = 0; i < n; i++) {
            if (s->mirror_rec && gc > 0) {
                /* copy the game's buffer-0 record (meta/r0/r1) and only swap in our buffer address;
                 * 13.00 blanks video with meta=0, so this tests whether those fields must be valid */
                ext[gc + i] = gb[0];
                ext[gc + i].data = s->buf_virt[i];
            } else {
                ext[gc + i].data = s->buf_virt[i];
                ext[gc + i].meta = 0;
                ext[gc + i].r0 = 0;
                ext[gc + i].r1 = 0;
            }
        }
        const int32_t rc = ((reg_fn)s->orig_register)((int32_t)handle, (int32_t)set_index, (int32_t)start_index, ext,
                                                      (int32_t)(gc + n), (void *)(uintptr_t)attr, (int32_t)a7,
                                                      (void *)(uintptr_t)a8);
        if (s->expand_count++ == 0)
            s->expand_first_rc = rc;
        s->expand_rc = rc;
        s->our_start = start_index + gc;
        s->final_count = gc + n;
        s->game_rc = rc;
        if (rc == 0) {
            s->expanded = 1;
            return (uint64_t)(int64_t)rc;
        }
        /* Combined call failed: fall back to the game's own call so the game still has its buffers. Ours are not
         * registered now, so expanded goes back to 0 (the loader and the module refuse to use them). */
        s->expanded = 0;
        s->fallback = 1;
    }
    const int32_t game_rc = ((reg_fn)s->orig_register)((int32_t)handle, (int32_t)set_index, (int32_t)start_index,
                                                       (void *)(uintptr_t)buffers, (int32_t)count,
                                                       (void *)(uintptr_t)attr, (int32_t)a7, (void *)(uintptr_t)a8);
    if (!s->expanded)
        s->game_rc = game_rc;
    return (uint64_t)(int64_t)game_rc;
}

/* ---- second direct-memory allocator (13.00's 6.2 GiB call), hooked at registration ----
 * Runs on whatever thread calls it - the game's startup/main thread - where the availability probe
 * is valid. Forwards to the resolved implementation (stored by m2inj) and logs the request, the rc,
 * the physical result, and the largest free run immediately after the call. */
typedef int32_t (*h2_alloc_t)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
typedef int32_t (*h2_avail_t)(int64_t, int64_t, uint64_t, uint64_t *, int64_t *);

__attribute__((section(".hook2text"), used, noinline)) uint64_t
hook2(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    struct reg_shared *s = sp();
    const int32_t rc = ((h2_alloc_t)s->fn_alloc2)((int64_t)a, (int64_t)b, c, d, (int32_t)e, (int64_t *)(uintptr_t)f);
    /* only the entries inside reg_shared's own page: past it is m3b3c's alloc_shared */
    if (s->h2_n < 64 && __builtin_offsetof(struct reg_shared, h2) + (s->h2_n + 1) * sizeof(struct h2_ent) <=
                            REG_SHARED_PAGE) {
        struct h2_ent *x = &s->h2[s->h2_n];
        x->size = c;
        x->start = a;
        x->end = b;
        x->type = (int32_t)e;
        x->rc = rc;
        x->phys = f ? *(const volatile uint64_t *)(uintptr_t)f : 0;
        x->avail_rc = -1;
        x->avail_size = 0;
        x->avail_phys = 0;
        if (s->fn_avail && s->dms > 0) {
            uint64_t asz = 0;
            int64_t aph = 0;
            const int32_t arc = ((h2_avail_t)s->fn_avail)(0, (int64_t)s->dms, 0x200000, &asz, &aph);
            x->avail_rc = arc;
            x->avail_size = asz;
            x->avail_phys = aph;
        }
        s->h2_n++;
    }
    s->h2_seq++;
    /* The 6.2 GiB block has just been placed on the game's main thread - the one context where
     * direct-memory allocation works (the flip thread gets ENOMEM even with GiB free). Take the
     * module region + a conservative pool now, below the big block's run, and let the game's later
     * type-11 blocks use the rest. */
    if (rc == 0 && c == UINT64_C(0x185c00000) && !s->late_done) {
        s->late_done = 1;
        typedef int32_t (*alloc_t)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
        typedef int32_t (*map_t)(void **, uint64_t, int32_t, int32_t, int64_t, uint64_t);
        const int64_t search_end = s->dms ? (int64_t)s->dms : (int64_t)0x380000000LL;
        if (s->fn_alloc && s->fn_map) {
            /* Backport shim active (11.40 environment): direct allocations no longer kill scan-out.
             * Take the module region + a conservative pool right after the game's big block. */
            int64_t rphys = 0;
            s->mod_alloc_rc = ((alloc_t)s->fn_alloc)(0, search_end, MOD_REGION_BYTES, 0x20000,
                                                     (int32_t)s->mod_mem_type, &rphys);
            if (s->mod_alloc_rc == 0) {
                void *v = (void *)(uintptr_t)UINT64_C(0x8000000000);
                s->mod_map_rc = ((map_t)s->fn_map)(&v, MOD_REGION_BYTES, 0x33, 0, rphys, 0x20000);
                if (s->mod_map_rc == 0) {
                    s->mod_region = (uint64_t)(uintptr_t)v;
                    s->mod_region_bytes = MOD_REGION_BYTES;
                }
            }
            int64_t pphys = 0;
            s->pool_alloc_rc = ((alloc_t)s->fn_alloc)(0, search_end, (uint64_t)0x40000000 /* 1 GiB */, 0x200000,
                                                      MOD_POOL_TYPE, &pphys);
            if (s->pool_alloc_rc == 0) {
                void *v = (void *)(uintptr_t)UINT64_C(0x8002000000);
                s->pool_map_rc = ((map_t)s->fn_map)(&v, 0x40000000, 0x33, 0, pphys, 0x200000);
                if (s->pool_map_rc == 0) {
                    s->pool_base = (uint64_t)(uintptr_t)v;
                    s->pool_bytes = 0x40000000;
                    s->pool_phys = (uint64_t)pphys;
                }
            }
        }
    }
    return (uint64_t)(int64_t)rc;
}
