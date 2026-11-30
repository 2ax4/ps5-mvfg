/* patches.inc (included by ps5fg.c) - the game patches of patches/PPSA38500.xml, applied by this payload at launch, so
 * the PS Patch System is not needed for them. Each one is switched on by /data/ps5-fg-patch-<id> (the in-game menu's
 * "Game patches" page writes them; they apply at the next launch):
 *   fps-unlock | fps-40 | fps-full (one of the three), noblur, pssr-off, fpscounter, gpumem (base PS5).
 * m2inj calls one_patch_game (M2INJ_PATCH) once for a new game process, before anything else - before the game check,
 * which then sees "PSSR off" as the 13.00 backport has it (as native/patch/pssroff.elf does).
 * Safety: a patch is written only when every one of its sites holds the original bytes (game_patches.h, checked against
 * the eboot by make_xml.py). A patch already in place (the PS Patch System loaded too) is left as it is; anything else
 * (another game build, another patch on the same bytes) is skipped and logged. The writes happen with the game stopped
 * and are read back. */
#include <sys/stat.h>

#include "game_patches.h"

#define GP_BASE 0x400000u /* the XML's addresses are the eboot's at its usual base */

/* A base PS5 cannot start the game with frame generation unless "GPU memory -1 GiB" is on: the game's one 6236 MiB GPU
 * block no longer fits after our display buffers (a tester's 11.20 log: 6126 MiB left, rc 0x80020023, crash). So on a
 * base PS5 that patch is applied even when its switch is off. Base and Pro differ in direct memory: 12438 MiB on base
 * consoles, 13654 MiB on a Pro (the game's own sceKernelGetDirectMemorySize in the logs). The line sits between the
 * two; a reading below 8 GiB is not trusted (it would mean this process sees another budget) and changes nothing. */
int64_t sceKernelGetDirectMemorySize(void); /* libkernel (ps5platform/kernel.h) */
#define GP_DMS_BASE_MAX (INT64_C(13056) << 20) /* 12.75 GiB */
#define GP_DMS_PLAUSIBLE (INT64_C(8) << 30)
/* 1 = a base PS5 by its direct memory; *mib = what this process reads */
static int gp_base_ps5(int64_t *mib) {
    const int64_t dms = sceKernelGetDirectMemorySize();
    *mib = dms >> 20;
    return dms >= GP_DMS_PLAUSIBLE && dms < GP_DMS_BASE_MAX;
}

static int gp_on(const char *id) {
    char p[64];
    snprintf(p, sizeof(p), "/data/ps5-fg-patch-%s", id);
    struct stat st;
    return stat(p, &st) == 0;
}
static int gp_is_fps(const char *id) {
    return strncmp(id, "fps-", 4) == 0 && strcmp(id, "fpscounter") != 0;
}

/* 0: the game's code is not readable yet (call again); 1: done (applied, skipped or nothing switched on) */
int one_patch_game(int pid);
int one_patch_game(int pid) {
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    if (!base)
        return 0;
    int want[GP_COUNT], n = 0, fps = 0;
    int64_t dms_mib = 0;
    const int base_ps5 = gp_base_ps5(&dms_mib);
    static int said; /* this can run more than once for one launch (0 = not readable yet): say it once */
    for (int i = 0; i < GP_COUNT; i++) {
        want[i] = gp_on(GP_PATCHES[i].id);
        if (want[i] && gp_is_fps(GP_PATCHES[i].id) && fps++) {
            out("game patches: %s also switched on - only one frame-rate patch at a time, skipped\n", GP_PATCHES[i].id);
            want[i] = 0;
        }
        if (!want[i] && base_ps5 && strcmp(GP_PATCHES[i].id, "gpumem") == 0) {
            want[i] = 1;
            if (!said)
                out("game patches: base PS5 (direct memory %lld MiB): \"%s\" switched on automatically - the game cannot "
                    "start with frame generation without it\n", (long long)dms_mib, GP_PATCHES[i].name);
        }
        /* PSSR off, always (unless /data/ps5-fg-keep-pssr): frame generation reads its motion vectors from the non-PSSR
         * upscaler, the world wait counts that upscaler's calls, and with PSSR live a Pro has ~1 GiB less free after the
         * game's GPU block (a tester's 13.00 Pro with the stock code: 24 MiB left, our module's memory failed, black
         * screen). A copy that already has it (a backport, the PS Patch System) is left as it is. */
        if (!want[i] && strcmp(GP_PATCHES[i].id, "pssr-off") == 0) {
            struct stat ks;
            if (stat("/data/ps5-fg-keep-pssr", &ks) != 0) {
                want[i] = 1;
                if (!said)
                    out("game patches: \"%s\" switched on automatically (frame generation needs the non-PSSR upscaler; "
                        "/data/ps5-fg-keep-pssr turns this off)\n", GP_PATCHES[i].name);
            }
        }
        n += want[i];
    }
    if (!said)
        out("game patches: this console's direct memory %lld MiB -> %s\n", (long long)dms_mib,
            base_ps5 ? "base PS5" : dms_mib >= (GP_DMS_BASE_MAX >> 20) ? "PS5 Pro" : "not known (nothing automatic)");
    said = 1;
    if (!n) {
        out("game patches: none switched on\n");
        return 1;
    }
    uint8_t cur[64];
    for (int i = 0; i < GP_COUNT; i++) /* readable yet? */
        if (want[i] && rd((pid_t)pid, base + GP_PATCHES[i].lines[0].addr - GP_BASE, cur, GP_PATCHES[i].lines[0].len) != 0)
            return 0;
    const int stopped = (kill(pid, SIGSTOP) == 0);
    if (stopped)
        for (int i = 0; i < 50 && proc_stopped(pid) != 1; i++)
            sleep_ms(2);
    char done[256] = "";
    int applied = 0;
    for (int i = 0; i < GP_COUNT; i++) {
        if (!want[i])
            continue;
        const struct gp_patch *p = &GP_PATCHES[i];
        uint32_t orig = 0, already = 0;
        for (uint32_t l = 0; l < p->nlines; l++) {
            const struct gp_line *ln = &p->lines[l];
            if (rd((pid_t)pid, base + ln->addr - GP_BASE, cur, ln->len) != 0)
                break;
            orig += memcmp(cur, ln->orig, ln->len) == 0;
            already += memcmp(cur, ln->patch, ln->len) == 0;
        }
        const char *what;
        if (already == p->nlines)
            what = "already in place";
        else if (orig + already != p->nlines)
            what = "SKIPPED: the game's bytes differ (another build or another patch)";
        else {
            uint32_t ok = 0;
            for (uint32_t l = 0; l < p->nlines; l++) {
                const struct gp_line *ln = &p->lines[l];
                ok += memcmp(ln->orig, ln->patch, ln->len) == 0 ||
                      wr((pid_t)pid, base + ln->addr - GP_BASE, ln->patch, ln->len) == 0;
            }
            what = ok == p->nlines ? "applied" : "FAILED to write (partly applied)";
            if (ok == p->nlines) {
                applied++;
                if (strlen(done) + strlen(p->id) + 3 < sizeof(done))
                    snprintf(done + strlen(done), sizeof(done) - strlen(done), "%s%s", done[0] ? ", " : "", p->id);
            }
        }
        out("game patches: %s (%u sites): %s\n", p->name, p->nlines, what);
    }
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(3);
            if (proc_stopped(pid) == 0)
                break;
        }
    out("game patches: %d applied%s%s\n", applied, applied ? ": " : "", done);
    return 1;
}
