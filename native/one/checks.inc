/* checks.inc (included by ps5fg.c) - the safety checks a build for other consoles needs (HANDOFF item 57).
 *  one_verify_game: called by m2inj (M2INJ_VERIFY) the moment the game is linked, BEFORE it writes anything: the
 *    game's code must hash to the build these addresses were made for (fingerprint.h from
 *    native/tools/eboot_fingerprint.py) and the code cave must still be empty. Read-only (mdbg). It reports which
 *    of the regions differs, so a mismatch says where. ONE_DIAG (build.sh DIAG=1, item 58) downgrades a fingerprint
 *    mismatch to a WARNING and also prints the differing bytes - to learn what a tester's build differs in. It does
 *    NOT loosen the per-write guards (m2inj's stub/GOT checks, m3b3c's SetFlip check, the world-wait apply-original
 *    and cave-empty checks, mvview's apply-original check); those stay hard, so nothing is written to a wrong site.
 *    The code cave must still be empty even under ONE_DIAG (a non-empty cave = a module already resident).
 *  tester_dll_ok (ONE_TESTER builds, which carry no Lossless.dll): the player's own Lossless.dll must be in
 *    /data/ps5-lsfg and be the version this was built and tested with. */
#include "fingerprint.h"
#if ONE_DIAG
#include "fingerprint_bytes.h" /* raw game bytes, git-ignored (eboot_fingerprint.py); diagnostic build only */
#endif

int one_verify_game(int pid, uintptr_t base);
int one_verify_game(int pid, uintptr_t base) {
    static uint8_t buf[0x1000];
    const size_t NREG = sizeof(FP_REGIONS) / sizeof(FP_REGIONS[0]);
    uint64_t h = 0xcbf29ce484222325ull;
    int mismatch = 0;
#if ONE_DIAG
    uint32_t cum = 0; /* offset into FP_BYTES */
#endif
    for (size_t r = 0; r < NREG; r++) {
        const uint32_t n = FP_REGIONS[r].len; /* every region fits in one buf (<= 0xe00) */
        if (n > sizeof(buf) || rd((pid_t)pid, base + FP_REGIONS[r].va, buf, n) != 0) {
            out("game check: could not read the game's code at %#x\n", FP_REGIONS[r].va);
            return 0;
        }
        uint64_t rh = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < n; i++) {
            rh = (rh ^ buf[i]) * 0x100000001b3ull;
            h = (h ^ buf[i]) * 0x100000001b3ull;
        }
        if (rh != FP_REGION_FNV[r]) {
            mismatch++;
            out("game check: region %u at %#x (+%#x) differs\n", (unsigned)r, FP_REGIONS[r].va, n);
#if ONE_DIAG
            uint32_t d = 0;
            while (d < n && buf[d] == FP_BYTES[cum + d])
                d++;
            char exp[49], act[49];
            for (int k = 0; k < 16 && d + (uint32_t)k < n; k++) {
                snprintf(exp + k * 3, 4, "%02x ", FP_BYTES[cum + d + k]);
                snprintf(act + k * 3, 4, "%02x ", buf[d + k]);
            }
            out("  first differs at +%#x: expected %s| got %s\n", d, exp, act);
#endif
        }
#if ONE_DIAG
        cum += n;
#endif
    }
    /* v0.6: our code no longer needs the whole 8 KiB cave empty - it goes around other mods already in the game's text
     * padding (cave.inc). A module already resident is told by our shared struct's marker. */
    uint64_t magic = 0;
    const int resident = rd((pid_t)pid, base + VA_REG_DATA, &magic, sizeof(magic)) == 0 && magic == REG_MAGIC;
    const int cave_ok = !resident && one_cave_compute((pid_t)pid, base);
    const int fp_ok = h == FP_HASH && mismatch == 0;
    out("game check: code fingerprint %016lx (expected %016lx), %d region(s) differ, code area %s\n",
        (unsigned long)h, (unsigned long)FP_HASH, mismatch,
        resident ? "ALREADY HOLDS frame generation" : cave_ok ? "has room for ours" : "has NO ROOM for ours");
    /* The fingerprint is a REPORT now, not a gate (2026-11-30): a backport patches bytes in place, so every address we
     * write stays valid while the fingerprints differ. What must hold is (a) no module already resident, and room for
     * our code in the text padding (cave.inc, v0.6: around other mods, not "the whole cave empty") and (b) every
     * individual write site still has its expected original bytes - m2inj's stub/GOT checks,
     * m3b3c's SetFlip check, mvview's apply-original and the world-wait stub all refuse on their own. Anything at a
     * site we do not recognise is skipped, so a foreign build gets "nothing done", not a half-patched game. */
    if (resident) {
        out("game check: frame generation is already resident in this game process -> refusing\n");
        return 0;
    }
    if (!cave_ok) {
        out("game check: no room for frame generation's code (the code area lines say what uses it) -> refusing\n");
        return 0;
    }
#if !ONE_DIAG
    if (!fp_ok)
        out("game check: a different build or backport (the fingerprint differs). Continuing: every write is checked\n"
            "  against its own original bytes first; unrecognised sites are skipped.\n");
    else
        out("game check: the build this was made for\n");
    return 1;
#else
    if (!fp_ok)
        out("game check: DIAGNOSTIC BUILD - the code differs, continuing anyway (per-site guards still apply).\n");
    else
        out("game check: the build this was made for\n");
    return 1;
#endif
}

#if ONE_TESTER
#define DLL_PATH "/data/ps5-lsfg/Lossless.dll"
#define DLL_SIZE 7521280ull
#define DLL_FNV 0xf472bfac9b8e3813ull /* Lossless Scaling 3.2.2.0's Lossless.dll */
static int tester_dll_ok(void) {
    const int fd = open(DLL_PATH, O_RDONLY);
    if (fd < 0) {
        why("no Lossless.dll in /data/ps5-lsfg - copy your own (Lossless Scaling 3.2.2.0) there over FTP");
        out("No Lossless.dll in /data/ps5-lsfg. Copy your own (Lossless Scaling 3.2.2.0, from its Steam folder) there "
            "over FTP, then send this again. Nothing done.\n");
        return 0;
    }
    static uint8_t buf[1 << 16];
    uint64_t h = 0xcbf29ce484222325ull, size = 0;
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        size += (uint64_t)n;
        for (ssize_t i = 0; i < n; i++)
            h = (h ^ buf[i]) * 0x100000001b3ull;
    }
    close(fd);
    if (size != DLL_SIZE || h != DLL_FNV) {
        why("the Lossless.dll in /data/ps5-lsfg is not Lossless Scaling 3.2.2.0's - replace it with that version");
        out("This Lossless.dll (%lu bytes, id %016lx) is not the version this build was tested with (Lossless Scaling "
            "3.2.2.0: %lu bytes, id %016lx). Nothing done.\n",
            (unsigned long)size, (unsigned long)h, (unsigned long)DLL_SIZE, (unsigned long)DLL_FNV);
        return 0;
    }
    out("Lossless.dll: Lossless Scaling 3.2.2.0, OK\n");
    return 1;
}
#endif
