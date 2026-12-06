/* patches.inc (included by ps5fg.c) - the game patches of patches/PPSA38500.xml, applied by this payload at launch, so
 * the PS Patch System is not needed for them. Each one is switched on by /data/ps5-fg/switches/patch-<id> (the in-game menu's
 * "Game patches" page writes them; they apply at the next launch):
 *   fps-unlock | fps-40 | fps-full (one of the three), noblur, pssr-off, fpscounter, weather | weather-story (one of
 *   the two: the story fix wins), gpumem (base PS5),
 *   fov-110 | fov-120 | fov-130 | fov-140 (one of the four: the menu's Field of view), pssr-50 (a Pro with PSSR: in
 *   place of pssr-35, the menu's Upscaler row PSSR 50%); closefix is on unless
 *   /data/ps5-fg/switches/patch-closefix-off (v0.7: no menu row); lightgfx is on by itself on a base PS5 unless
 *   /data/ps5-fg/switches/patch-lightgfx-off, on a Pro (or a console not known) only with
 *   /data/ps5-fg/switches/patch-lightgfx (the menu's Lighter shadows: AUTO / ON / OFF).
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

/* PSSR ON (/data/ps5-fg/switches/keep-pssr - experimental, no menu item in v0.5: not yet confirmed on a copy that keeps PSSR;
 * the owner's 13.00 backport took it out, see below): the game keeps its PSSR upscaler and frame generation reads
 * the motion vectors from PSSR's apply instead of the fallback's (#73 / #36: the same inputs, 1440p colour, depth and
 * vectors). Three things follow at launch:
 *  - no automatic "PSSR off" (a switched-on /data/ps5-fg/switches/patch-pssr-off is overruled too, and said so);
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
/* PSSR at 35 % (bsk, #164, 2026-12-02): on a Pro whose copy keeps PSSR, PSSR is kept by default and the two built-in
 * patches that give its 1344x756 internal picture and the frame rate ("pssr-35", "ps5-preset") go on by themselves -
 * frame generation runs at that size (the render size is read live, #157). /data/ps5-fg/switches/nopssr turns PSSR off as
 * before: the game's own upscaler at its own size, as v0.8; /data/ps5-fg/switches/patch-pssr-35-off and -ps5-preset-off leave
 * one out. A base PS5, or a copy without PSSR, runs as v0.8. */
/* (2026-12-03: TAA mode on a Pro - /data/ps5-fg/switches/patch-ps5-preset-taa. PSSR on a Pro flashes where bright sky shows
 * through foliage; the game's own TAA does not. The one switch turns PSSR off, as /data/ps5-fg/switches/nopssr does, and
 * applies the built-in "PS5 preset on PS5 Pro with TAA" in place of the PSSR preset; the module takes the motion
 * snapshot right after the game's upscaler while it is on (m3b3/mvfg.inc, es_install).) */
static int gp_taa_mode(void) {
    struct stat st;
    return stat("/data/ps5-fg/switches/patch-ps5-preset-taa", &st) == 0;
}
static int gp_keep_pssr(void) {
    struct stat st;
    return stat("/data/ps5-fg/switches/nopssr", &st) != 0 && !gp_taa_mode();
}
static int gp_on(const char *id);
/* V0.10 TEST 5I (owner, 2026-12-06: "we should also allow pro graphics when on taa"): the menu's Graphics row PS5 PRO
 * (/data/ps5-fg/switches/patch-ps5-preset-off) with GAME TAA. The TAA patch is the PSSR preset's 22 places (the graphics
 * configuration: make_xml.py ps5_preset) and 22 more reads of the "is this a Pro" byte; with PS5 PRO the 22 of the
 * preset are left out, as the row already leaves the whole PSSR preset out with PSSR - the Pro's own graphics
 * configuration with the game's own TAA. 1 = a line of "ps5-preset-taa" this launch leaves as the game has it. */
static int gp_pro_taa_skip(const struct gp_patch *p, const struct gp_line *ln) {
    if (strcmp(p->id, "ps5-preset-taa") != 0 || !gp_on("ps5-preset-off"))
        return 0;
    for (int i = 0; i < GP_COUNT; i++)
        if (strcmp(GP_PATCHES[i].id, "ps5-preset") == 0) {
            for (uint32_t l = 0; l < GP_PATCHES[i].nlines; l++)
                if (GP_PATCHES[i].lines[l].addr == ln->addr)
                    return 1;
            return 0;
        }
    return 0;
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
    snprintf(p, sizeof(p), "/data/ps5-fg/switches/patch-%s", id);
    struct stat st;
    return stat(p, &st) == 0;
}
static int gp_is_fps(const char *id) {
    return strncmp(id, "fps-", 4) == 0 && strcmp(id, "fpscounter") != 0;
}
/* the Field of view presets: the same code and hooks, each with its own value word - one at a time */
static int gp_is_fov(const char *id) { return strncmp(id, "fov-", 4) == 0; }

/* the players' presets for the in-game menu (m3b3/menu.inc): the module cannot list a folder, so the .txt files of
 * /data/ps5-fg/presets/ (the first 10 by name) go to /data/ps5-fg/logs/ps5-fg-preset-list.txt here, a name a line, at launch */
#define GP_PRESET_DIR "/data/ps5-fg/presets"
#define GP_PRESET_LIST "/data/ps5-fg/logs/ps5-fg-preset-list.txt"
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

/* Internal render-resolution profiles (GPL-3.0; sites & mod-4 rule from HSgod/ps5-fpsunlocker-gta6 and
 * Lilpez/LPZ-Framegen). Keeps 4K (3840x2160) display buffers and scales <= 67% (no heap expansion needed):
 *   0 QUALITY  (stock): 67% (2560x1440) - eboot untouched
 *   1 BALANCED:         58% (2240x1260, 35/60 + a hair: 0x3f155785) - not 60 % / 1296p: 2304x1296 hit permanent
 *                       motion_tex transient-heap aliasing (1,889/1,889 mv_corrupt on Base PS5); 1260p: 0/1,529
 *   2 FAST:             55% (2112x1188, 0.55f)
 *   3 PERF:             52% (1984x1116, 31/60 + a hair: 0x3f044674) - not 50 % / 1080p: there the game puts its
 *                       1080p HUD target on the motion vectors' memory (2026-12-02 captures: 23-25 % garbage with the
 *                       HUD up, 0 % without it; 1116p: 0 %), and frame generation drops to the real frames
 * Patches both TAA2U::Update (0x62eadc0, 18 B, base PS5 / fallback) and PSSR::GetRenderDimensions
 * (0x62e6bc5, 11 B, PS5 Pro when PSSR stays on), only when the site holds original bytes or an earlier scale patch. */
#define GP_TAA2U_RES_RVA 0x62eadc0u
#define GP_PSSR_RES_RVA 0x62e6bc5u
static const uint8_t GP_TAA2U_ORIG[18] = {0xc4, 0xe2, 0x79, 0x18, 0x05, 0x23, 0x0c, 0x99, 0x03,
                                          0xc5, 0xf8, 0x13, 0x87, 0x90, 0x00, 0x00, 0x00, 0xc3};
static const uint8_t GP_TAA2U_TAIL[13] = {0x89, 0x87, 0x90, 0x00, 0x00, 0x00, 0x89, 0x87, 0x94, 0x00, 0x00, 0x00, 0xc3};
static const uint8_t GP_PSSR_RES_ORIG[11] = {0x41, 0x81, 0xf8, 0x70, 0x08, 0x00, 0x00, 0x75, 0x1a, 0x81, 0xf9};
static const uint8_t GP_PSSR_RES_TAIL[6] = {0xc5, 0xf9, 0x6e, 0xc0, 0xeb, 0x37};
struct gp_res_profile {
    const char *id, *name;
    uint32_t scale_bits; /* IEEE-754 float32 bits */
    uint32_t w, h;
};
static const struct gp_res_profile GP_RES_PROFILES[4] = {
    {"quality", "Quality (67%, 2560x1440)", 0u, 2560u, 1440u},
    {"balanced", "Balanced (58%, 2240x1260)", 0x3f155785u /* (35 + 0.002) / 60 */, 2240u, 1260u},
    {"fast", "Fast (55%, 2112x1188)", 0x3f0ccccdu /* 0.55f */, 2112u, 1188u},
    {"perf", "Perf (52%, 1984x1116)", 0x3f044674u /* (31 + 0.002) / 60 */, 1984u, 1116u},
};
/* a test size: /data/ps5-fg/switches/profile-s<NN> (NN 27..40) renders at NN/60 of 4K - the steps that keep both sides a
 * multiple of 4 (31: 1984x1116, 32: 2048x1152). Returned as GP_RES_CUSTOM + NN; checked before the menu's rows. */
#define GP_RES_CUSTOM 100
static int gp_res_profile_want(void) {
    struct stat st;
    for (int nn = 27; nn <= 40; nn++) {
        char p[48];
        snprintf(p, sizeof(p), "/data/ps5-fg/switches/profile-s%d", nn);
        if (stat(p, &st) == 0)
            return GP_RES_CUSTOM + nn;
    }
    if (stat("/data/ps5-fg/switches/profile-perf", &st) == 0)
        return 3;
    if (stat("/data/ps5-fg/switches/profile-fast", &st) == 0)
        return 2;
    if (stat("/data/ps5-fg/switches/profile-balanced", &st) == 0)
        return 1;
    return 0;
}
static int gp_apply_res_site(pid_t pid, uintptr_t base, uint32_t rva, const uint8_t *orig, const uint8_t *tail,
                             size_t len, uint32_t scale_bits, const char *label) {
    uint8_t cur[18], patch[18], rb[18];
    patch[0] = 0xb8;
    patch[1] = (uint8_t)(scale_bits & 0xffu);
    patch[2] = (uint8_t)((scale_bits >> 8) & 0xffu);
    patch[3] = (uint8_t)((scale_bits >> 16) & 0xffu);
    patch[4] = (uint8_t)((scale_bits >> 24) & 0xffu);
    memcpy(patch + 5, tail, len - 5);
    if (rd(pid, base + rva, cur, len) != 0) {
        out("game patches: profile %s (%#x): unreadable\n", label, rva);
        return 0;
    }
    if (memcmp(cur, patch, len) == 0) {
        out("game patches: profile %s (%#x): already in place\n", label, rva);
        return 0;
    }
    const int is_orig = memcmp(cur, orig, len) == 0;
    const int is_scaled = cur[0] == 0xb8 && memcmp(cur + 5, tail, len - 5) == 0;
    if (!is_orig && !is_scaled) {
        out("game patches: profile %s (%#x): SKIPPED (bytes differ: %02x %02x %02x %02x)\n", label, rva, cur[0],
            cur[1], cur[2], cur[3]);
        return 0;
    }
    if (wr(pid, base + rva, patch, len) != 0 || rd(pid, base + rva, rb, len) != 0 || memcmp(rb, patch, len) != 0) {
        out("game patches: profile %s (%#x): FAILED to write\n", label, rva);
        return 0;
    }
    out("game patches: profile %s (%#x): applied\n", label, rva);
    return 1;
}
static void gp_apply_res_profile(pid_t pid, uintptr_t base, int prof, int keep_pssr, int *applied, char *done,
                                 size_t done_sz) {
    struct gp_res_profile custom;
    char custom_id[16], custom_name[48];
    const struct gp_res_profile *p;
    if (prof > GP_RES_CUSTOM) {
        const int nn = prof - GP_RES_CUSTOM;
        const float s = ((float)nn + 0.002f) / 60.0f; /* a hair above n/60: 31/60 in float is 0.51666665, x3840 = 1983.9999 */
        custom.w = 64u * (uint32_t)nn, custom.h = 36u * (uint32_t)nn;
        memcpy(&custom.scale_bits, &s, 4);
        snprintf(custom_id, sizeof(custom_id), "s%d", nn);
        snprintf(custom_name, sizeof(custom_name), "Test (%d/60, %ux%u)", nn, custom.w, custom.h);
        custom.id = custom_id, custom.name = custom_name;
        p = &custom;
    } else if (prof <= 0 || prof >= 4) {
        return;
    } else {
        p = &GP_RES_PROFILES[prof];
    }
    out("game patches: render profile %s\n", p->name);
    int ok = 0;
    ok += gp_apply_res_site(pid, base, GP_TAA2U_RES_RVA, GP_TAA2U_ORIG, GP_TAA2U_TAIL, sizeof(GP_TAA2U_ORIG),
                            p->scale_bits, "TAA2U");
    /* pssr-35 (bsk) / pssr-50 are the same site: a Pro that keeps PSSR keeps its scale - a profile there would be slower */
    if (keep_pssr)
        out("game patches: profile: PSSR's site left at its scale (the profile sets the game's own upscaler)\n");
    else
        ok += gp_apply_res_site(pid, base, GP_PSSR_RES_RVA, GP_PSSR_RES_ORIG, GP_PSSR_RES_TAIL, sizeof(GP_PSSR_RES_ORIG),
                                p->scale_bits, "PSSR");
    if (ok > 0) {
        (*applied)++;
        char tag[32];
        snprintf(tag, sizeof(tag), "profile-%s", p->id);
        if (strlen(done) + strlen(tag) + 3 < done_sz)
            snprintf(done + strlen(done), done_sz - strlen(done), "%s%s", done[0] ? ", " : "", tag);
    }
}

#include "user_patches.inc" /* the players' own XML patches */
static void st_at_game_launch(void); /* settings.inc: a settings.txt edited while this payload waited for the launch */

/* 0: the game's code is not readable yet (call again); 1: done (applied, skipped or nothing switched on) */
int one_patch_game(int pid);
int one_patch_game(int pid) {
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    if (!base)
        return 0;
    static int loaded_for; /* the players' files: read once for a game process */
    if (loaded_for != pid) {
        st_at_game_launch(); /* before any switch is read for this game process */
        up_load();
        gp_list_presets();
        loaded_for = pid;
    }
    int want[GP_COUNT], n = 0, fps = 0, fov = 0;
    int64_t dms_mib = 0;
    const int model = gp_model(&dms_mib);
    const int keep = gp_keep_pssr();
    static int said; /* this can run more than once for one launch (0 = not readable yet): say it once */
    /* PSSR ON: whether PSSR can really be live decides "PSSR off" and the GPU memory below (read-only here) */
    int pssr = GP_PSSR_NO;
    if (keep && model != GP_MODEL_BASE) {
        if (!said)
            out("PSSR: kept by default on a Pro (PSSR at %s, frame generation at its %s; /data/ps5-fg/switches/nopssr "
                "turns PSSR off)\n", gp_on("pssr-50") ? "50 %" : "35 %", gp_on("pssr-50") ? "1920x1080" : "1344x756");
        pssr = gp_pssr_plan((pid_t)pid, base, !said);
        if (pssr == GP_PSSR_UNREADABLE)
            return 0; /* the game's code is not readable yet */
    }
    const int pssr_live = pssr == GP_PSSR_LIVE || pssr == GP_PSSR_RESTORE;
    /* PSSR at 50 % (owner, 2026-12-05; /data/ps5-fg/switches/patch-pssr-50 = the menu's Upscaler row PSSR 50%): the same site as
     * pssr-35, so in its place. With it the 128-phase jitter (8 x 2^2 = 32 would do at 2x; more phases cost nothing
     * and the 35 % tests saw fewer flickering dots with more), and not the 35 % texture bias patch: at 50 % the game's
     * own formula gives -2.0, nearer its own size's -1.58 than the patch's -1.0 */
    const int p50 = pssr_live && model == GP_MODEL_PRO && gp_on("pssr-50");
    for (int i = 0; i < GP_COUNT; i++) {
        const char *id = GP_PATCHES[i].id;
        want[i] = gp_on(id);
        if (want[i] && gp_is_fps(id) && fps++) {
            out("game patches: %s also switched on - only one frame-rate patch at a time, skipped\n", id);
            want[i] = 0;
        }
        if (want[i] && gp_is_fov(id) && fov++) {
            out("game patches: %s also switched on - only one Field of view at a time, skipped\n", id);
            want[i] = 0;
        }
        /* Dynamic weather (every cycle, no forecast) and the Story Mode Weather Fix (the chapter's season) pull the
         * weather two ways: one at a time, the story fix when both are on (the menu keeps them apart) */
        if (want[i] && strcmp(id, "weather") == 0 && gp_on("weather-story")) {
            if (!said)
                out("game patches: \"%s\" is switched on with the Story Mode Weather Fix - one weather patch at a "
                    "time, not applied\n", GP_PATCHES[i].name);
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
        /* (2026-12-03: and the two that belong to PSSR at 35 % - its jitter length and its texture bias; they go with
         * pssr-35: with /data/ps5-fg/switches/patch-pssr-35-off they stay off too, as the game's own size needs neither) */
        const int with35 = strcmp(id, "pssr-jitter") == 0 || strcmp(id, "pssr-lodbias") == 0;
        if (strcmp(id, "pssr-50") == 0 && want[i] && !p50) {
            if (!said)
                out("game patches: \"%s\" is switched on, but PSSR is not live on this console / copy - not applied\n",
                    GP_PATCHES[i].name);
            want[i] = 0;
        }
        if (strcmp(id, "pssr-35") == 0 || strcmp(id, "ps5-preset") == 0 || with35) {
            int off = gp_on(strcmp(id, "pssr-35") == 0 ? "pssr-35-off" : strcmp(id, "ps5-preset") == 0 ? "ps5-preset-off" :
                            strcmp(id, "pssr-jitter") == 0 ? "pssr-jitter-off" : "pssr-lodbias-off") ||
                      (with35 && gp_on("pssr-35-off"));
            if (p50 && (strcmp(id, "pssr-35") == 0 || strcmp(id, "pssr-lodbias") == 0)) {
                if (want[i] && !said) /* switched on by hand: the same site / not for 50 % */
                    out("game patches: PSSR 50 %% chosen (/data/ps5-fg/switches/patch-pssr-50): \"%s\" not applied\n",
                        GP_PATCHES[i].name);
                want[i] = 0;
                continue;
            }
            if (p50 && strcmp(id, "pssr-jitter") == 0)
                off = gp_on("pssr-jitter-off"); /* with 50 %, whatever pssr-35-off says */
            if (!pssr_live || model != GP_MODEL_PRO) {
                if (want[i] && !said)
                    out("game patches: \"%s\" is switched on, but PSSR is not live on this console / copy - not applied\n",
                        GP_PATCHES[i].name);
                want[i] = 0;
            } else if (!want[i] && !off) {
                want[i] = 1;
                if (!said)
                    out("game patches: \"%s\" on by default in this build (/data/ps5-fg/switches/patch-%s-off turns it off)\n",
                        GP_PATCHES[i].name, id);
            }
        }
        /* the L3+R3 effect's image lifetimes (make_xml.py fx_lifetime): on where the render can go below the output -
         * the Pro's TAA mode, and a base PS5 (no PSSR; GAME TAA's render size is picked live, so at launch it is not
         * known yet - Tombons' notes; Arctco's base PS5 13.60 at 1080 -> 4K: the 4K artifacts gone). /data/ps5-fg/switches/
         * patch-fx-lifetime-off leaves it out */
        if (strcmp(id, "fx-lifetime") == 0 && !want[i] && !pssr_live &&
            (model == GP_MODEL_BASE || (model == GP_MODEL_PRO && gp_taa_mode())) && !gp_on("fx-lifetime-off"))
        {
            want[i] = 1;
            if (!said)
                out("game patches: \"%s\" on %s (/data/ps5-fg/switches/patch-fx-lifetime-off turns it off)\n",
                    GP_PATCHES[i].name, model == GP_MODEL_BASE ? "on a base PS5" : "with TAA mode");
        }
        /* the TAA preset: a Pro only, and only with PSSR off (its switch turns PSSR off; on a copy where PSSR could
         * not be switched off it must not go on - its first 22 places are the PSSR preset's) */
        if (strcmp(id, "ps5-preset-taa") == 0 && want[i] && (pssr_live || model != GP_MODEL_PRO)) {
            if (!said)
                out("game patches: \"%s\" is switched on, but %s - not applied\n", GP_PATCHES[i].name,
                    model != GP_MODEL_PRO ? "this is not a PS5 Pro" : "PSSR is still live");
            want[i] = 0;
        }
        /* lighter shadows and volumetrics (LPZ Framegen's GFX_FIX, from #170): GPU time back for frame generation on a
         * base PS5, where 40 -> 120 has the least room - on there by itself, unless /data/ps5-fg/switches/patch-lightgfx-off
         * (the menu's Game patches page, Lighter shadows OFF). A Pro, or a console not known, keeps the game's graphics
         * unless /data/ps5-fg/switches/patch-lightgfx (the row's ON). The -off switch wins. */
        if (strcmp(id, "lightgfx") == 0) {
            if (gp_on("lightgfx-off")) {
                if (!said)
                    out("game patches: \"%s\" off (/data/ps5-fg/switches/patch-lightgfx-off)\n", GP_PATCHES[i].name);
                want[i] = 0;
            } else if (!want[i] && model == GP_MODEL_BASE) {
                want[i] = 1;
                if (!said)
                    out("game patches: base PS5: \"%s\" on by default - GPU time for frame generation "
                        "(/data/ps5-fg/switches/patch-lightgfx-off turns it off)\n", GP_PATCHES[i].name);
            }
        }
        /* the close game fix: on unless /data/ps5-fg/switches/patch-closefix-off (no menu row since v0.7 - it only fixes
         * the hang / CE-108255-1 when the game is closed from the PS menu after loading a save) */
        if (strcmp(id, "closefix") == 0 && !want[i] && !gp_on("closefix-off")) {
            want[i] = 1;
            if (!said)
                out("game patches: \"%s\" on by default (/data/ps5-fg/switches/patch-closefix-off turns it off)\n",
                    GP_PATCHES[i].name);
        }
        /* PSSR off, always (unless /data/ps5-fg/switches/keep-pssr): frame generation reads its motion vectors from the
         * non-PSSR upscaler by default, and with PSSR live a Pro has ~1 GiB less free after the game's GPU block (a
         * tester's 13.00 Pro with the stock code: 24 MiB left, our module's memory failed, black screen). A copy that
         * already has it (a backport, the PS Patch System) is left as it is. */
        if (strcmp(id, "pssr-off") == 0) {
            if (keep) {
                if (want[i] && !said)
                    out("game patches: \"%s\" is switched on, but /data/ps5-fg/switches/keep-pssr is there - not applied\n",
                        GP_PATCHES[i].name);
                want[i] = 0;
            } else if (!want[i]) {
                want[i] = 1;
                if (!said)
                    out("game patches: \"%s\" switched on automatically (frame generation uses the non-PSSR upscaler; "
                        "/data/ps5-fg/switches/keep-pssr turns this off, experimental)\n", GP_PATCHES[i].name);
            }
        }
        n += want[i];
    }
    /* 120 Hz FORCED (the menu) with no frame-rate patch: as shipped the game moves its world on by a fixed step per
     * frame, timed for 30 fps, and frame generation's 40 -> 120 would run it a third too fast (Peynirli's report,
     * reproduced on the owner's Pro 2026-12-01). "40 LOCK" goes on by itself then - unless a frame-rate patch of the
     * player's own XML is switched on (every one writes the game's frame step at GP_STEP_SITE; since V0.9 TEST 7 such
     * entries run only with /data/ps5-fg/switches/allow-res-patches, user_patches.inc up_res_entry). The module keeps the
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
        if (!pssr_live && keep && model == GP_MODEL_PRO)
            out("PSSR: not live on this copy / launch - frame generation runs at the game's own render size, as without "
                "PSSR\n");
    }
    said = 1;
    const int restore = pssr == GP_PSSR_RESTORE;
    const int res_prof = gp_res_profile_want();
    if (!n && !restore && !res_prof && !up_want) {
        out("game patches: none switched on\n");
        up_write_list();
        return 1;
    }
    uint8_t cur[512]; /* a line of a game patch at a time (the Field of view's code: 302 bytes) */
    _Static_assert(GP_LINE_MAX <= sizeof(cur), "a game patch line is longer than the compare buffer");
    if (rd((pid_t)pid, base + GP_PSSR_STUB, cur, 16) != 0) /* readable yet? (the code; the patches' sites are in it) */
        return 0;
    if (res_prof && rd((pid_t)pid, base + GP_TAA2U_RES_RVA, cur, sizeof(GP_TAA2U_ORIG)) != 0)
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
        uint32_t orig = 0, already = 0, used = 0; /* used: the lines this launch writes (gp_pro_taa_skip) */
        for (uint32_t l = 0; l < p->nlines; l++) {
            const struct gp_line *ln = &p->lines[l];
            if (gp_pro_taa_skip(p, ln))
                continue;
            used++;
            if (rd((pid_t)pid, base + ln->addr - GP_BASE, cur, ln->len) != 0)
                break;
            orig += memcmp(cur, ln->orig, ln->len) == 0;
            already += memcmp(cur, ln->patch, ln->len) == 0;
        }
        if (used != p->nlines)
            out("game patches: Graphics PS5 PRO with GAME TAA (/data/ps5-fg/switches/patch-ps5-preset-off): \"%s\" without "
                "the PS5 preset's %u places - the Pro's own graphics with the game's TAA\n", p->name, p->nlines - used);
        const char *what;
        if (already == used)
            what = "already in place";
        else if (orig + already != used)
            what = "SKIPPED: the game's bytes differ (another build or another patch)";
        else {
            /* each line not in place yet, in pieces of at most 64 bytes (up_write: wr() refuses more - the Field of
             * view's 302-byte code line failed whole while its 8-byte hooks went in, and the game jumped into empty
             * padding). If one fails, every line written is put back, newest first (the failed one too: some of its
             * pieces may be in), so no hook is left pointing at code that is not there. */
            static uint32_t wrote[GP_NLINES_MAX];
            static char why[96];
            uint32_t nw = 0, failed = 0;
            for (uint32_t l = 0; l < p->nlines && !failed; l++) {
                const struct gp_line *ln = &p->lines[l];
                const uintptr_t at = base + ln->addr - GP_BASE;
                if (gp_pro_taa_skip(p, ln))
                    continue; /* the PS5 preset's place, left as the game has it (Graphics PS5 PRO) */
                if (rd((pid_t)pid, at, cur, ln->len) == 0 && memcmp(cur, ln->patch, ln->len) == 0)
                    continue; /* already these bytes */
                wrote[nw++] = l;
                if (up_write((pid_t)pid, at, ln->patch, ln->len) != 0)
                    failed = l + 1;
            }
            if (!failed) {
                what = "applied";
                applied++;
                if (strlen(done) + strlen(p->id) + 3 < sizeof(done))
                    snprintf(done + strlen(done), sizeof(done) - strlen(done), "%s%s", done[0] ? ", " : "", p->id);
            } else {
                int back_ok = 1;
                for (uint32_t k = nw; k-- > 0;) {
                    const struct gp_line *ln = &p->lines[wrote[k]];
                    back_ok &= up_write((pid_t)pid, base + ln->addr - GP_BASE, ln->orig, ln->len) == 0;
                }
                snprintf(why, sizeof(why), back_ok ? "FAILED to write line %u - put back as it was"
                                                   : "FAILED to write line %u, and putting it back FAILED - close the game",
                         failed);
                what = why;
            }
        }
        out("game patches: %s (%u sites): %s\n", p->name, used, what);
    }
    if (restore)
        gp_pssr_restore((pid_t)pid, base);
    if (res_prof) {
        int keep_pssr = 0;
        for (int i = 0; i < GP_COUNT; i++)
            if (want[i] && (strcmp(GP_PATCHES[i].id, "pssr-35") == 0 || strcmp(GP_PATCHES[i].id, "pssr-50") == 0))
                keep_pssr = 1;
        gp_apply_res_profile((pid_t)pid, base, res_prof, keep_pssr, &applied, done, sizeof(done));
    }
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
