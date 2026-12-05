/* profiles.inc - settings profiles: a named set of the /data/ps5-fg/switches/<name> switches, applied in one step.
 *
 * A profile lists the switches that are ON; applying it also removes every other SETTINGS switch (the ones the in-game
 * menu writes), so the console ends up with exactly the profile's settings. Diagnostics (testpad, capture, ...), the
 * players' XML entries (xml-*) and the lock files are never touched.
 *
 * When a profile is applied (at this payload's start, before the launch hook reads the patches' switches):
 *   - on request: the folder /data/ps5-fg/switches/profile-<id> exists -> that profile is applied and the folder removed;
 *   - by itself: no SETTINGS switch is set at all -> the built-in profile for this console model and firmware: the
 *     11.60 Pro's working profile, else "default" (v0.9 TEST 4: the game's motion blur off, as every preset has it).
 *     The menu always leaves the generator's and the HUD's switches, so "no settings" means the menu never wrote here:
 *     a clean install, or every switch deleted by hand. A console with settings of its own is left as it is, the
 *     game's blur included. (Up to TEST 3 this was once per console: the mark below kept a console whose switches were
 *     all deleted on the defaults, and testers had been told to delete them while keeping the logs folder.)
 * What happened is in the loader log, and the last applied profile's id in <logs>/ps5-fg-profile.txt.
 * Included by ps5fg.c after patches.inc (gp_model) - FG_PROFILE_ROOT and the two hooks below exist for the host test. */
#ifndef FG_PROFILE_ROOT
#define FG_PROFILE_ROOT "/data/ps5-fg/switches"
#endif
#ifndef FG_PROFILE_MARK
#define FG_PROFILE_MARK "/data/ps5-fg/logs/ps5-fg-profile.txt"
#endif
#define FG_PROFILE_MAX_ON 16
struct fg_profile {
    const char *id;    /* the folder is /data/ps5-fg/switches/profile-<id> */
    const char *title; /* for the log */
    int model;         /* GP_MODEL_PRO / GP_MODEL_BASE; GP_MODEL_UNKNOWN = any */
    uint32_t fw;       /* 0x11600000 = 11.60 (the low 16 bits are ignored); 0 = any */
    const char *on[FG_PROFILE_MAX_ON];
};
/* the switches the in-game menu writes (menu.inc menu_write_switches, 2026-12-03; up to TEST 3 this was the v0.5 list)
 * and the older game-patch ones: a profile sets all of these, the listed ones on and the rest off. The players' XML
 * entries (xml-*) and presets are not settings here: a profile leaves them as they are. */
static const char *const FG_SETTINGS[] = {
    "mvfg", "lsfg", "fsr3", "hybrid", "gens0", "gens1", "huddetect", "hudalways", "nohudmask", "nostale", "nocut",
    "noguard", "nouimask", "uimaskdebug", "lsfg-hdr", "flow50", "flow75", "flow100", "antilag", "nosuspend", "stats", "graph",
    "rcas-low", "rcas-med", "rcas-high", "color-subtle", "color-vivid", "color-cinema",
    "upscaler-taa", "render-1080", "render-720", "output-4k", "upscale-keep", "lodbias-auto", "noauto",
    "profile-balanced", "profile-fast", "profile-perf",
    "patch-fps-unlock", "patch-fps-40", "patch-fps-full", "patch-120hz", "patch-noblur", "patch-fpscounter",
    "patch-gpumem", "patch-skipintro", "patch-closefix", "patch-weather", "patch-fov-110", "patch-fov-120",
    "patch-fov-130", "patch-fov-140", "patch-weather-story"};
static const struct fg_profile FG_PROFILES[] = {
    /* the settings every 11.60 Pro session of the picture work ran with (2026-11-29 .. 12-01): 40 -> 120 with motion
     * vectors (the default generator: no switch), the display at 120 Hz, the game locked to 40, motion blur off (it
     * smears what moves by itself and reads as ghosting), no intro logos, the close-game fix */
    {"pro-11.60", "Working profile - PS5 Pro 11.60", GP_MODEL_PRO, 0x11600000u,
     {"patch-fps-40", "patch-120hz", "patch-noblur", "patch-skipintro", "patch-closefix", "nosuspend", NULL}},
    /* any other console (v0.9 TEST 4): the stock defaults with the game's motion blur off, as every preset has it -
     * blur smears what moves, and frame generation makes ghosts of it. Its id is not balanced / fast / perf / s<NN>:
     * /data/ps5-fg/switches/profile-<those> are the launch resolution's switches (patches.inc) */
    {"default", "Default - motion blur off", GP_MODEL_UNKNOWN, 0u, {"patch-noblur", NULL}},
};
#define FG_PROFILE_N (sizeof(FG_PROFILES) / sizeof(FG_PROFILES[0]))

static int fg_profile_has(const struct fg_profile *p, const char *sw) {
    for (int i = 0; i < FG_PROFILE_MAX_ON && p->on[i]; i++)
        if (!strcmp(p->on[i], sw))
            return 1;
    return 0;
}
static int fg_switch_on(const char *sw) {
    char path[128];
    struct stat st;
    snprintf(path, sizeof(path), FG_PROFILE_ROOT "/%s", sw);
    return stat(path, &st) == 0;
}
static void fg_profile_apply(const struct fg_profile *p, const char *why) {
    char path[128], set[256], cleared[768]; /* FG_SETTINGS grew to 45 names (TEST 4) */
    size_t ns = 0, nc = 0;
    set[0] = cleared[0] = 0;
    for (size_t i = 0; i < sizeof(FG_SETTINGS) / sizeof(FG_SETTINGS[0]); i++) {
        const char *sw = FG_SETTINGS[i];
        if (fg_profile_has(p, sw) || !fg_switch_on(sw))
            continue;
        snprintf(path, sizeof(path), FG_PROFILE_ROOT "/%s", sw);
        if (rmdir(path) == 0 || unlink(path) == 0) {
            const int k = snprintf(cleared + nc, sizeof(cleared) - nc, " %s", sw);
            if (k > 0 && (size_t)k < sizeof(cleared) - nc)
                nc += (size_t)k;
        }
    }
    for (int i = 0; i < FG_PROFILE_MAX_ON && p->on[i]; i++) {
        snprintf(path, sizeof(path), FG_PROFILE_ROOT "/%s", p->on[i]);
        (void)mkdir(path, 0777);
        const int k = snprintf(set + ns, sizeof(set) - ns, " %s", p->on[i]);
        if (k > 0 && (size_t)k < sizeof(set) - ns)
            ns += (size_t)k;
    }
    int fd = open(FG_PROFILE_MARK, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0) {
        (void)write(fd, p->id, strlen(p->id));
        (void)write(fd, "\n", 1);
        close(fd);
    }
    out("profile: \"%s\" (%s) applied - %s. On:%s.%s%s%s Change any of it in the in-game menu.\n", p->title, p->id, why, set,
        nc ? " Switched off:" : "", nc ? cleared : "", nc ? "." : "");
}
/* 2026-12-04: a person's settings.txt edit (settings.inc) is a choice: it cancels a pending AUTO request (the module
 * would otherwise apply AUTO over it at its start), and right after one this start applies no automatic profile (an
 * edit that switched every setting off would otherwise look like a clean console and be undone) */
static int fg_edit_applied = 0;
static void fg_auto_request_drop(const char *why) {
    const char *const p = FG_PROFILE_ROOT "/preset-auto";
    struct stat st;
    if (stat(p, &st) != 0)
        return;
    if (rmdir(p) != 0)
        (void)unlink(p); /* made by hand as a file */
    out("profile: the AUTO preset request is dropped - %s\n", why);
}
/* at the payload's start: a requested profile, else the console's built-in one on a console that has no settings */
static void fg_profiles(int model, uint32_t fw) {
    char path[128];
    struct stat st;
    for (size_t i = 0; i < FG_PROFILE_N; i++) {
        snprintf(path, sizeof(path), FG_PROFILE_ROOT "/profile-%s", FG_PROFILES[i].id);
        if (stat(path, &st) == 0) {
            (void)rmdir(path);
            fg_profile_apply(&FG_PROFILES[i], "asked for with its folder");
            return;
        }
    }
    for (size_t i = 0; i < sizeof(FG_SETTINGS) / sizeof(FG_SETTINGS[0]); i++)
        if (fg_switch_on(FG_SETTINGS[i])) {
            if (stat(FG_PROFILE_MARK, &st) == 0)
                return; /* said before (or a profile was applied then): nothing to do */
            int fd = open(FG_PROFILE_MARK, O_WRONLY | O_CREAT | O_TRUNC, 0777);
            if (fd >= 0) {
                (void)write(fd, "own settings\n", 13);
                close(fd);
            }
            out("profile: this console has settings of its own: left as they are (a profile is applied with the folder "
                "/data/ps5-fg/switches/profile-<id>; built in: %s, %s)\n",
                FG_PROFILES[0].id, FG_PROFILES[FG_PROFILE_N - 1].id);
            return;
        }
    /* no settings at all: the menu never wrote here - whatever the mark says (the logs folder outlives the switches) */
    if (fg_edit_applied) {
        out("profile: no settings on this console after the settings.txt edit just applied - left as the edit asks, no "
            "profile and no AUTO request\n");
        return;
    }
    for (size_t i = 0; i < FG_PROFILE_N; i++) {
        const struct fg_profile *p = &FG_PROFILES[i];
        if ((p->model == GP_MODEL_UNKNOWN || p->model == model) && (!p->fw || (p->fw & 0xffff0000u) == (fw & 0xffff0000u))) {
            fg_profile_apply(p, "no settings on this console (a clean install, or its switches were deleted), and it is "
                                "the profile for this model and firmware");
            /* 2026-12-03: and the menu's AUTO preset on top, once. The console's model is not readable here before
             * the game runs (a Pro 11.60 got "default": 30 -> 60 on a 120 Hz screen), and the screen never is; the
             * module knows both, so it is asked to apply AUTO - what the menu recommends for this console and screen -
             * at its start (m3b3/menu.inc), and removes the request. A console with settings is never asked. */
            (void)mkdir(FG_PROFILE_ROOT "/preset-auto", 0777);
            out("profile: the menu's AUTO preset is asked for too (applied when frame generation starts)\n");
            return;
        }
    }
    out("profile: no settings on this console and no built-in profile for it (model %d, firmware %#x): the defaults\n",
        model, fw);
}
