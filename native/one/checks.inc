/* checks.inc (included by gta6fg.c) - the safety checks a build for other consoles needs (HANDOFF item 57).
 *  one_verify_game: called by m2inj (M2INJ_VERIFY) the moment the game is linked, BEFORE it writes anything: the
 *    game's code must hash to the build these addresses were made for (fingerprint.h from
 *    native/tools/eboot_fingerprint.py) and the code cave must still be empty. Read-only (mdbg).
 *  tester_dll_ok (ONE_TESTER builds, which carry no Lossless.dll): the player's own Lossless.dll must be in
 *    /data/gta6-lsfg and be the version this was built and tested with. */
#include "fingerprint.h"

int one_verify_game(int pid, uintptr_t base);
int one_verify_game(int pid, uintptr_t base) {
    static uint8_t buf[0x1000];
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t r = 0; r < sizeof(FP_REGIONS) / sizeof(FP_REGIONS[0]); r++)
        for (uint32_t off = 0; off < FP_REGIONS[r].len; off += (uint32_t)sizeof(buf)) {
            const uint32_t left = FP_REGIONS[r].len - off;
            const uint32_t n = left < sizeof(buf) ? left : (uint32_t)sizeof(buf);
            if (rd((pid_t)pid, base + FP_REGIONS[r].va + off, buf, n) != 0) {
                out("game check: could not read the game's code at %#x\n", FP_REGIONS[r].va + off);
                return 0;
            }
            for (uint32_t i = 0; i < n; i++)
                h = (h ^ buf[i]) * 0x100000001b3ull;
        }
    int cave_ok = 1, first = -1;
    for (uint32_t off = 0; off < FP_CAVE_LEN && cave_ok; off += (uint32_t)sizeof(buf)) {
        if (rd((pid_t)pid, base + FP_CAVE_VA + off, buf, sizeof(buf)) != 0) {
            cave_ok = 0;
            break;
        }
        if (first < 0)
            first = buf[0];
        for (size_t i = 0; i < sizeof(buf) && cave_ok; i++)
            cave_ok = buf[i] == (uint8_t)first;
    }
    const int ok = h == FP_HASH && cave_ok;
    out("game check: code fingerprint %016lx (expected %016lx), code cave %s -> %s\n", (unsigned long)h,
        (unsigned long)FP_HASH, cave_ok ? "empty" : "NOT EMPTY",
        ok ? "the build this was made for" : "A DIFFERENT BUILD: not touching it");
    return ok;
}

#if ONE_TESTER
#define DLL_PATH "/data/gta6-lsfg/Lossless.dll"
#define DLL_SIZE 7521280ull
#define DLL_FNV 0xf472bfac9b8e3813ull /* Lossless Scaling 3.2.2.0's Lossless.dll */
static int tester_dll_ok(void) {
    const int fd = open(DLL_PATH, O_RDONLY);
    if (fd < 0) {
        out("No Lossless.dll in /data/gta6-lsfg. Copy your own (Lossless Scaling 3.2.2.0, from its Steam folder) there "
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
        out("This Lossless.dll (%lu bytes, id %016lx) is not the version this build was tested with (Lossless Scaling "
            "3.2.2.0: %lu bytes, id %016lx). Nothing done.\n",
            (unsigned long)size, (unsigned long)h, (unsigned long)DLL_SIZE, (unsigned long)DLL_FNV);
        return 0;
    }
    out("Lossless.dll: Lossless Scaling 3.2.2.0, OK\n");
    return 1;
}
#endif
