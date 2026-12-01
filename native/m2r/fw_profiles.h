/* fw_profiles.h - everything in the launch hook that depends on the console's FIRMWARE (not the game build).
 *
 * The game-side addresses (GOT slots, code cave, upscaler vtable, the code fingerprint) belong to the game build
 * (PPSA38500 + its backport) and are the same on every firmware. What differs per firmware is listed here, one row
 * per firmware, picked at startup from kernel_get_fw_version() (ps5-payload-sdk: sdk_ps5_ver, e.g. 0x11600000).
 *
 * To add a firmware: add a row with tested = 0, run it, and set tested = 1 once a full session works. Leave
 * alloc2_fallback at 0 unless you have read the second allocator's resolved address on that firmware from a klog
 * (m2inj prints "second allocator GOT ... = ..."): 0 is always safe (hook2 is skipped while the GOT slot is
 * unresolved and the SetFlip hook takes the memory late instead).
 *
 * The -D build knobs (NBUF, MOD_MEM_TYPE, REGHOOK_ALLOC) still override the row for diagnostic builds.
 * A firmware with no row runs with FW_GENERIC and is logged as untested (2026-11-30): every row has the same recipe
 * (4 buffers, type 12, no early region) and the one per-firmware value, alloc2_fallback, is optional (0 is always
 * safe). So the rows record what has been tried, they are not needed to run. Whether a console has room for the
 * buffers depends on its free direct memory (console model, backport), not on the firmware, and a failed allocation
 * leaves the game's own registration alone. -DFW_REFUSE_UNKNOWN=1 restores the old refusal. A version that cannot be
 * read (0) is always refused.
 */
#pragma once
#include <stdint.h>

struct fw_profile {
    uint32_t fw;              /* kernel_get_fw_version() & 0xffff0000 */
    const char *name;
    int tested;               /* 1 = a full session has worked on this firmware */
    uint64_t alloc2_fallback; /* the second direct-memory allocator's system-library address, used only while its GOT
                               * slot is still lazy at arm time; 0 = none (re-read live at registration) */
    uint32_t nbuf;            /* display buffers appended to the game's 2 (the frame loop needs 4) */
    uint32_t mod_mem_type;    /* direct-memory type for the module region (0xFF = mmap) */
    uint32_t want_mod_region; /* 1 = the reghook pre-allocates the module region + pool at registration */
};

static const struct fw_profile FW_PROFILES[] = {
    /* the author's console: PS5 Pro, 13.00, backport shim - the values the original code had */
    {0x13000000u, "13.00", 1, UINT64_C(0x800299610), 4, 12, 0},
    /* 13.00's library address does not apply, the rest is 13.00's recipe (which its comments say behaves "exactly
     * like 11.40" under the backport shim). fwprobe on a PS5 Pro, 11.60 (2026-11-29, 2 runs): the allocator slot is
     * already resolved when m2inj arms (0x8003146c0 both runs), so no fallback is needed; 0x800299610 is mapped but
     * none of the memory functions. That console's backport leaves the PSSR check (0x8f67550) alone, so the game
     * picks another upscaler (eboot+0xb3d2b70) instead of the fallback the frame generation reads (+0xb3d2db0), and
     * the game check fails. fp_solve on its dumped bytes: the 13.00 backport writes 31 c0 c3 there and every other
     * checked byte is identical. With "PSSR off" (native/patch/pssroff.elf) the same console passes the game
     * check (FP_HASH exactly) and uses the fallback upscaler. In a 40 -> 120 session the game registered its display
     * buffers twice (fixed in reghook.c); frame generation then ran, with flicker and FPS drops still to solve, so
     * tested stays 0. */
    {0x11600000u, "11.60", 0, 0, 4, 12, 0},
    /* a base PS5 on 11.40 (2026-11-29, PR #15): the second allocator's GOT slot is already resolved at arm
     * (0x800295610 every run), so no fallback; 4 buffers, type 12, no early region - the values every session there
     * ran with. Requires the "GPU memory -1 GiB (base PS5)" game patch (patches/PPSA38500.xml): a base PS5 has ~76 MiB
     * spare after the game's single 6236 MiB block, which is not enough for the display buffers. With that patch a full
     * session ran at 2560x1440, HDR auto-detected: 28.9 real + 28.6 generated fps (docs/base-ps5-11.40). */
    {0x11400000u, "11.40", 1, 0, 4, 12, 0},
    /* a PS5 Pro on 13.60 (0x13600007; 2026-11-30, issue #20), PKG install, with the 5.xx+ backport that carries the
     * bp_helper shim (fakelib/libSceRtc.sprx + bp_helper.bind; its eboot already has the PSSR stub, so the game check
     * matches FP_HASH exactly). allocmon: the second allocator's GOT slot is already resolved at arm, to 0x800299610
     * (the same address as 13.00); the game's 6236 MiB type-1 block lands at 0x182800000 and m2inj then reports
     * 1106 MiB free, so the 13.00 recipe fits: 4 buffers registered in one call (rc 0), module region + 1 GiB pool
     * allocated late. Sessions: 30 -> 60 on a 60 Hz TV, SDR, LSFG (29.4 real + 29.3 generated fps) and mvfg
     * (the fg-mvfg flag directory: 30.0 + 29.9). Without a backport 13.60 leaves ~135 MiB after the game's blocks
     * (PSSR off alone does not change that), so the backport is required. Short sessions only, so tested stays 0. */
    {0x13600000u, "13.60", 0, UINT64_C(0x800299610), 4, 12, 0},
    /* (after the existing rows: tests/hook_fw_test.c expects 13.00 first and 11.60 second)
     * Base PS5, 4.50 (raw 0x04500005, 2026-11-30): two read-only fwprobe launches observed a
     * matching game fingerprint, the fallback upscaler, and the second allocator already resolved
     * at arm (0x800209600 both times). The second run held that address for the full 240 s.
     * Keep the fallback at 0: 13.00's address is not a memory function on this firmware.
     * A 229 s mvfg session at 119.88 Hz ran at 29.9 real + 59.4 generated fps, with no marker
     * timeouts or command-build failures. Short session, visual quality unconfirmed: tested stays 0.
     * Base-console builds require SF_POOL_BYTES=0 and the base PS5 GPU-memory game patch. */
    {0x04500000u, "4.50", 0, 0, 4, 12, 0},
    /* Base PS5, 13.40 (raw 0x13400002, fwprobe 2026-11-30): game fingerprint PASS
     * (f0dbef4206a1328c); PSSR stub already patched by the console's backport (31 c0 c3 33);
     * RegisterBuffers2/SetFlip GOTs ok; 13.00's 0x800299610 is mapped but is not a memory function,
     * so no fallback; the second allocator's GOT is already resolved at arm (0x800299610).
     * Same recipe as 11.40/4.50. No full frame-gen session yet, so tested stays 0. */
    {0x13400000u, "13.40", 0, 0, 4, 12, 0},
    /* 5.50, base PS5 (raw 0x05500008, 2026-11-30): three read-only fwprobe launches. The backport leaves the PSSR
     * check (0x8f67550) alone; with "PSSR off" the fingerprint matches FP_HASH exactly (31 c0 c3 there, every other
     * byte identical). The PS Patch System's "PSSR off" landed after the 186 ms arm moment; pssroff.elf patched in
     * time (the payload now applies it itself). Fallback upscaler (+0xb7d2db0); the second allocator's slot is
     * resolved at arm (0x800211770 in all three runs), so no fallback, as on 11.60 / 4.50. A 13 min session at
     * 120 Hz, HDR: 29.6 real + 56.6 generated fps; flicker in the first minutes, so tested stays 0. */
    {0x05500000u, "5.50", 0, 0, 4, 12, 0},
};
static const struct fw_profile FW_GENERIC = {0, "unknown", 0, 0, 4, 12, 0};

/* the firmware's row; &FW_GENERIC for a firmware with no row (untested); NULL = the version could not be read, or no
 * row in a FW_REFUSE_UNKNOWN build */
static inline const struct fw_profile *fw_profile_for(uint32_t raw_fw) {
    const uint32_t fw = raw_fw & 0xffff0000u;
    if (!fw)
        return 0;
    for (unsigned i = 0; i < sizeof(FW_PROFILES) / sizeof(FW_PROFILES[0]); i++)
        if (FW_PROFILES[i].fw == fw)
            return &FW_PROFILES[i];
#if defined(FW_REFUSE_UNKNOWN) && FW_REFUSE_UNKNOWN
    return 0;
#else
    return &FW_GENERIC;
#endif
}

/* fn_alloc2 for m2inj to arm with, from the GOT slot's value `got_val` read at arm time (eboot at
 * [base, base + eboot_end)). Resolved (outside the eboot) -> it; unresolved -> the firmware's fallback (0 = none,
 * the reghook re-reads the slot at registration). For the 13.00 row this is the original expression exactly:
 * (v2 == 0 || v2 == base + lazy) ? 0x800299610 : v2 - except that any other eboot-internal value also counts as
 * unresolved (the original would have forwarded the game's 6.2 GiB call into its own image). */
static inline uint64_t fw_alloc2_at_arm(const struct fw_profile *p, uint64_t got_val, uint64_t base,
                                        uint64_t eboot_end) {
    const int unresolved = got_val == 0 || (got_val >= base && got_val < base + eboot_end);
    return unresolved ? p->alloc2_fallback : got_val;
}
