/* patches.inc (included by ps5fg.c) - the game patches of patches/PPSA38500.xml, applied by this payload at launch, so
 * the PS Patch System is not needed for them. Each one is switched on by /data/ps5-fg-patch-<id> (the in-game menu's
 * "Game patches" page writes them; they apply at the next launch):
 *   fps-unlock | fps-40 | fps-full (one of the three), noblur, pssr-off, fpscounter, gpumem (base PS5); closefix is
 *   on unless /data/ps5-fg-patch-closefix-off (v0.7: no menu row).
 * Then the players' own XML patches (user_patches.inc), in the same stop.
 * m2inj calls one_patch_game (M2INJ_PATCH) once for a new game process, before anything else - before the game check,
 * which then sees "PSSR off" as the 13.00 backport has it (as native/patch/pssroff.elf does).
 * Safety: a patch is written only when every one of its sites holds the original bytes (game_patches.h, checked against
 * the eboot by make_xml.py). A patch already in place (the PS Patch System loaded too) is left as it is; anything else
 * (another game build, another patch on the same bytes) is skipped and logged. The writes happen with the game stopped
 * and are read back. */
#include <strings.h>
#include <sys/stat.h>

#include "game_patches.h"

#define GP_BASE 0x400000u /* the XML's addresses are the eboot's at its usual base */
#define GP_STEP_SITE 0x0afab4a0u /* the game's 1/30 s frame step (data): every frame-rate patch rewrites it */

/* A base PS5 cannot start the game with frame generation unless "GPU memory -1 GiB" is on: the game's one 6236 MiB GPU
 * block no longer fits after our display buffers (a tester's 11.20 log: 6126 MiB left, rc 0x80020023, crash). So on a
 * base PS5 that patch is applied even when its switch is off. Base and Pro differ in direct memory: 12438 MiB on base
 * consoles, 13654 MiB on a Pro (the game's own sceKernelGetDirectMemorySize in the logs). The line sits between the
 * two; a reading below 8 GiB is not trusted (it would mean this process sees another budget) and changes nothing. */
int64_t sceKernelGetDirectMemorySize(void); /* libkernel (ps5platform/kernel.h) */
#define GP_DMS_BASE_MAX (INT64_C(13056) << 20) /* 12.75 GiB */
#define GP_DMS_PLAUSIBLE (INT64_C(8) << 30)
enum { GP_MODEL_UNKNOWN, GP_MODEL_BASE, GP_MODEL_PRO };
/* the console by its direct memory; *mib = what this process reads */
static int gp_model(int64_t *mib) {
    const int64_t dms = sceKernelGetDirectMemorySize();
    *mib = dms >> 20;
    return dms < GP_DMS_PLAUSIBLE ? GP_MODEL_UNKNOWN : dms < GP_DMS_BASE_MAX ? GP_MODEL_BASE : GP_MODEL_PRO;
}

/* PSSR ON (/data/ps5-fg-keep-pssr - experimental, no menu item in v0.5: not yet confirmed on a copy that keeps PSSR;
 * the owner's 13.00 backport took it out, see below): the game keeps its PSSR upscaler and frame generation reads
 * the motion vectors from PSSR's apply instead of the fallback's (#73 / #36: the same inputs, 1440p colour, depth and
 * vectors). Three things follow at launch:
 *  - no automatic "PSSR off" (a switched-on /data/ps5-fg-patch-pssr-off is overruled too, and said so);
 *  - a copy whose PSSR check is already off (the PS Patch System's "PSSR off") gets the check's first 3 bytes back -
 *    only when its other 13 bytes are the original stub's and the import slot it jumps through is filled (a system
 *    library, or the stub's own lazy-binding path). The owner's 13.00 backport goes further: its import slot is fixed
 *    to eboot+0x12d1, "xor eax,eax; ret" (2026-12-01, the Desktop eboot.elf and the console agree) - PSSR's system
 *    call is taken out, so nothing here can bring PSSR back on that copy, and it is said so;
 *  - on a Pro, when PSSR will really be live, "GPU memory -1 GiB" goes on by itself: PSSR's ~1 GiB sits below the
 *    game's GPU block, and with it live a stock 13.00 Pro had 24 MiB left after that block - our module region and
 *    1 GiB pool did not fit (black screen). -1 GiB gives that room back (#36 ran PSSR with the block at 4700 MiB,
 *    1536 MiB smaller, for 320 s).
 * A base PS5 has no PSSR: the switch changes nothing there. */
#define GP_PSSR_STUB 0x8f67550u
static const uint8_t GP_PSSR_ORIG[16] = {0xff, 0x25, 0x0a, 0x33, 0x48, 0x01, 0x68, 0x06,
                                         0x01, 0x00, 0x00, 0xe9, 0x80, 0xef, 0xff, 0xff}; /* jmp [GOT]; push; jmp PLT0 */
static const uint8_t GP_PSSR_OFF[3] = {0x31, 0xc0, 0xc3};                               /* xor eax,eax; ret */
/* THIS BUILD (PSSR 35 %, 2026-12-02): made for PSSR's 1344x756 internal picture - its frame generation reads the
 * game's motion at that size and generates nothing at another (mvfg.inc). So PSSR is kept by default here, and the
 * two built-in patches that give that size and the frame rate ("pssr-35", "ps5-preset") go on by themselves on a Pro
 * where PSSR is live - one ELF, no patch files or switch folders. /data/ps5-fg-nopssr turns PSSR off as other builds
 * do (then this build shows real frames only); /data/ps5-fg-patch-pssr-35-off and -ps5-preset-off leave one out. */
static int gp_keep_pssr(void) {
    struct stat st;
    return stat("/data/ps5-fg-nopssr", &st) != 0;
}
/* read-only, before anything is written: can PSSR be live at this launch? (say: log the finding) */
enum { GP_PSSR_UNREADABLE = -2, GP_PSSR_NO = -1, GP_PSSR_LIVE = 0, GP_PSSR_RESTORE = 1 };
static int gp_pssr_plan(pid_t pid, uintptr_t base, int say) {
    uint8_t cur[16];
    if (rd(pid, base + GP_PSSR_STUB, cur, sizeof(cur)) != 0)
        return GP_PSSR_UNREADABLE;
    if (memcmp(cur, GP_PSSR_ORIG, sizeof(cur)) == 0) {
        if (say)
            out("PSSR: the game's own check is in place - PSSR stays on\n");
        return GP_PSSR_LIVE;
    }
    if (memcmp(cur, GP_PSSR_OFF, 3) != 0 || memcmp(cur + 3, GP_PSSR_ORIG + 3, sizeof(cur) - 3) != 0) {
        if (say)
            out("PSSR: the check at %#x holds %02x %02x %02x %02x ... (not the game's, not \"PSSR off\") - left as it "
                "is; frame generation goes on with the other upscaler, GPU memory stays as it is\n", GP_PSSR_STUB,
                cur[0], cur[1], cur[2], cur[3]);
        return GP_PSSR_NO;
    }
    int32_t d;
    memcpy(&d, GP_PSSR_ORIG + 2, 4);
    const uintptr_t stub = base + GP_PSSR_STUB, got = stub + 6 + (intptr_t)d;
    uint64_t tgt = 0;
    const int linked = rd(pid, got, &tgt, 8) == 0 && tgt;
    const int in_eboot = tgt >= base && tgt < base + VA_EBOOT_END;
    if (!linked || (in_eboot && tgt != stub + 6)) {
        uint8_t fn[3] = {0};
        const int no = linked && rd(pid, (uintptr_t)tgt, fn, sizeof(fn)) == 0 && memcmp(fn, GP_PSSR_OFF, 3) == 0;
        if (say)
            out("PSSR: this copy took PSSR out - the check's import slot %#lx %s%s: PSSR cannot be switched on in this "
                "copy; frame generation goes on with the other upscaler, GPU memory stays as it is\n",
                (unsigned long)got, !linked ? "is empty" : no ? "points at a function that always answers \"no PSSR\""
                                                              : "points at code of its own",
                !linked ? "" : no ? " (a backport's)" : "");
        return GP_PSSR_NO;
    }
    if (say)
        out("PSSR: this copy has the check switched off; its import -> %#lx (%s) - putting the check back\n",
            (unsigned long)tgt, in_eboot ? "bound at its first call" : "a system library");
    return GP_PSSR_RESTORE;
}
/* with the game stopped, after gp_pssr_plan said GP_PSSR_RESTORE */
static void gp_pssr_restore(pid_t pid, uintptr_t base) {
    uint8_t cur[16];
    if (wr(pid, base + GP_PSSR_STUB, GP_PSSR_ORIG, 3) != 0 || rd(pid, base + GP_PSSR_STUB, cur, sizeof(cur)) != 0 ||
        memcmp(cur, GP_PSSR_ORIG, sizeof(cur)) != 0) {
        out("PSSR: could not put the check back at %#x\n", GP_PSSR_STUB);
        return;
    }
    out("PSSR: switched back on - the check at %#x is the game's again\n", GP_PSSR_STUB);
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

/* the players' presets for the in-game menu (m3b3/menu.inc): the module cannot list a folder, so the .txt files of
 * /data/ps5-fg-presets/ (the first 10 by name) go to /data/ps5-fg-preset-list.txt here, a name a line, at launch */
#define GP_PRESET_DIR "/data/ps5-fg-presets"
#define GP_PRESET_LIST "/data/ps5-framegen-logs/ps5-fg-preset-list.txt"
#define GP_PRESET_MAX 10
static int gp_name_cmp(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}
static void gp_list_presets(void) {
    char names[24][48];
    int n = 0;
    DIR *d = opendir(GP_PRESET_DIR);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && n < 24) {
            const size_t len = strlen(de->d_name);
            if (len < 5 || len >= sizeof(names[0]) || strcasecmp(de->d_name + len - 4, ".txt") != 0 ||
                de->d_name[0] == '.')
                continue;
            memcpy(names[n++], de->d_name, len + 1);
        }
        closedir(d);
    }
    qsort(names, (size_t)n, sizeof(names[0]), gp_name_cmp);
    FILE *f = fopen(GP_PRESET_LIST, "w");
    if (!f) {
        out("presets: could not write %s\n", GP_PRESET_LIST);
        return;
    }
    fprintf(f, "# the presets in %s, for the in-game menu (written at launch)\n", GP_PRESET_DIR);
    for (int i = 0; i < n && i < GP_PRESET_MAX; i++)
        fprintf(f, "%s\n", names[i]);
    fclose(f);
    if (n)
        out("presets: %d in %s for the menu%s\n", n < GP_PRESET_MAX ? n : GP_PRESET_MAX, GP_PRESET_DIR,
            n > GP_PRESET_MAX ? " (the first 10 by name)" : "");
}

#include "user_patches.inc" /* the players' own XML patches */

/* 0: the game's code is not readable yet (call again); 1: done (applied, skipped or nothing switched on) */
int one_patch_game(int pid);
int one_patch_game(int pid) {
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    if (!base)
        return 0;
    static int loaded_for; /* the players' files: read once for a game process */
    if (loaded_for != pid) {
        up_load();
        gp_list_presets();
        loaded_for = pid;
    }
    int want[GP_COUNT], n = 0, fps = 0;
    int64_t dms_mib = 0;
    const int model = gp_model(&dms_mib);
    const int keep = gp_keep_pssr();
    static int said; /* this can run more than once for one launch (0 = not readable yet): say it once */
    /* PSSR ON: whether PSSR can really be live decides "PSSR off" and the GPU memory below (read-only here) */
    int pssr = GP_PSSR_NO;
    if (keep && model != GP_MODEL_BASE) {
        if (!said)
            out("PSSR: this build keeps PSSR (it is made for PSSR at 35 %%; /data/ps5-fg-nopssr turns PSSR off)\n");
        pssr = gp_pssr_plan((pid_t)pid, base, !said);
        if (pssr == GP_PSSR_UNREADABLE)
            return 0; /* the game's code is not readable yet */
    }
    const int pssr_live = pssr == GP_PSSR_LIVE || pssr == GP_PSSR_RESTORE;
    for (int i = 0; i < GP_COUNT; i++) {
        const char *id = GP_PATCHES[i].id;
        want[i] = gp_on(id);
        if (want[i] && gp_is_fps(id) && fps++) {
            out("game patches: %s also switched on - only one frame-rate patch at a time, skipped\n", id);
            want[i] = 0;
        }
        if (strcmp(id, "gpumem") == 0 && !want[i] && (model == GP_MODEL_BASE || (pssr_live && model == GP_MODEL_PRO))) {
            want[i] = 1;
            if (!said && model == GP_MODEL_BASE)
                out("game patches: base PS5 (direct memory %lld MiB): \"%s\" switched on automatically - the game cannot "
                    "start with frame generation without it\n", (long long)dms_mib, GP_PATCHES[i].name);
            else if (!said)
                out("game patches: PSSR will be live on this Pro: \"%s\" switched on automatically - PSSR's memory and "
                    "frame generation's do not both fit otherwise\n", GP_PATCHES[i].name);
        }
        /* this build's two own patches: on by default on a Pro where PSSR is live (see gp_keep_pssr) */
        if (strcmp(id, "pssr-35") == 0 || strcmp(id, "ps5-preset") == 0) {
            const int off = gp_on(strcmp(id, "pssr-35") == 0 ? "pssr-35-off" : "ps5-preset-off");
            if (!pssr_live || model != GP_MODEL_PRO) {
                if (want[i] && !said)
                    out("game patches: \"%s\" is switched on, but PSSR is not live on this console / copy - not applied\n",
                        GP_PATCHES[i].name);
                want[i] = 0;
            } else if (!want[i] && !off) {
                want[i] = 1;
                if (!said)
                    out("game patches: \"%s\" on by default in this build (/data/ps5-fg-patch-%s-off turns it off)\n",
                        GP_PATCHES[i].name, id);
            }
        }
        /* the close game fix: on unless /data/ps5-fg-patch-closefix-off (no menu row since v0.7 - it only fixes
         * the hang / CE-108255-1 when the game is closed from the PS menu after loading a save) */
        if (strcmp(id, "closefix") == 0 && !want[i] && !gp_on("closefix-off")) {
            want[i] = 1;
            if (!said)
                out("game patches: \"%s\" on by default (/data/ps5-fg-patch-closefix-off turns it off)\n",
                    GP_PATCHES[i].name);
        }
        /* PSSR off, always (unless /data/ps5-fg-keep-pssr): frame generation reads its motion vectors from the
         * non-PSSR upscaler by default, and with PSSR live a Pro has ~1 GiB less free after the game's GPU block (a
         * tester's 13.00 Pro with the stock code: 24 MiB left, our module's memory failed, black screen). A copy that
         * already has it (a backport, the PS Patch System) is left as it is. */
        if (strcmp(id, "pssr-off") == 0) {
            if (keep) {
                if (want[i] && !said)
                    out("game patches: \"%s\" is switched on, but /data/ps5-fg-keep-pssr is there - not applied\n",
                        GP_PATCHES[i].name);
                want[i] = 0;
            } else if (!want[i]) {
                want[i] = 1;
                if (!said)
                    out("game patches: \"%s\" switched on automatically (frame generation uses the non-PSSR upscaler; "
                        "/data/ps5-fg-keep-pssr turns this off, experimental)\n", GP_PATCHES[i].name);
            }
        }
        n += want[i];
    }
    /* 120 Hz FORCED (the menu) with no frame-rate patch: as shipped the game moves its world on by a fixed step per
     * frame, timed for 30 fps, and frame generation's 40 -> 120 would run it a third too fast (Peynirli's report,
     * reproduced on the owner's Pro 2026-12-01). "40 LOCK" goes on by itself then - unless a frame-rate patch of the
     * player's own XML is switched on (every one writes the game's frame step at GP_STEP_SITE). The module keeps the
     * game at the rate it is timed for either way (loop_label_inline.inc, game_fps_read). */
    if (!fps && gp_on("120hz") && !up_wants_site(GP_STEP_SITE, 4))
        for (int i = 0; i < GP_COUNT; i++)
            if (strcmp(GP_PATCHES[i].id, "fps-40") == 0 && !want[i]) {
                want[i] = 1;
                n++;
                if (!said)
                    out("game patches: 120 Hz output is FORCED and no frame-rate patch is on: \"%s\" switched on "
                        "automatically - as shipped the game is timed for 30 fps and runs fast at 40 (the menu's Frame "
                        "rate picks another)\n", GP_PATCHES[i].name);
            }
    if (!said) {
        out("game patches: this console's direct memory %lld MiB -> %s\n", (long long)dms_mib,
            model == GP_MODEL_BASE ? "base PS5" : model == GP_MODEL_PRO ? "PS5 Pro" : "not known (nothing automatic)");
        if (keep && model == GP_MODEL_BASE)
            out("PSSR: a base PS5 has no PSSR - nothing changes\n");
        if (!pssr_live)
            /* (said on the screen too: with only real frames nothing else tells why) */
            out("THIS BUILD IS MADE FOR PSSR AT 35 %% (PS5 Pro, a game copy that keeps PSSR): PSSR is not live here, the game "
                "renders at another size, and frame generation will show real frames only. Use the build for your "
                "setup.\n"),
            notify("Frame generation: this build needs PSSR (PS5 Pro, a copy that keeps PSSR). PSSR is not live here - "
                   "real frames only.");
    }
    said = 1;
    const int restore = pssr == GP_PSSR_RESTORE;
    if (!n && !restore && !up_want) {
        out("game patches: none switched on\n");
        up_write_list();
        return 1;
    }
    uint8_t cur[64];
    if (rd((pid_t)pid, base + GP_PSSR_STUB, cur, 16) != 0) /* readable yet? (the code; the patches' sites are in it) */
        return 0;
    for (int i = 0; i < GP_COUNT; i++)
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
    if (restore)
        gp_pssr_restore((pid_t)pid, base);
    up_apply((pid_t)pid, base, want);
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(3);
            if (proc_stopped(pid) == 0)
                break;
        }
    out("game patches: %d applied%s%s\n", applied, applied ? ": " : "", done);
    up_write_list();
    return 1;
}
