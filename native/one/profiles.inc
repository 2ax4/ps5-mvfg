/* profiles.inc - settings profiles: a named set of the /data/ps5-fg-* switches, applied in one step.
 *
 * A profile lists the switches that are ON; applying it also removes every other SETTINGS switch (the ones the in-game
 * menu writes), so the console ends up with exactly the profile's settings. Diagnostics (testpad, capture, ...), the
 * players' XML entries (xml-*) and the lock files are never touched.
 *
 * When a profile is applied (at this payload's start, before the launch hook reads the patches' switches):
 *   - on request: the folder /data/ps5-fg-profile-<id> exists -> that profile is applied and the folder removed;
 *   - by itself, once: no SETTINGS switch is set at all and no profile was applied before -> the built-in profile for
 *     this console model and firmware, if there is one. A console with settings of its own is left as it is.
 * What happened is in the loader log, and the last applied profile's id in <logs>/ps5-fg-profile.txt.
 * Included by ps5fg.c after patches.inc (gp_model) - FG_PROFILE_ROOT and the two hooks below exist for the host test. */
#ifndef FG_PROFILE_ROOT
#define FG_PROFILE_ROOT "/data"
#endif
#ifndef FG_PROFILE_MARK
#define FG_PROFILE_MARK "/data/ps5-framegen-logs/ps5-fg-profile.txt"
#endif
#define FG_PROFILE_MAX_ON 16
struct fg_profile {
    const char *id;    /* the folder is /data/ps5-fg-profile-<id> */
    const char *title; /* for the log */
    int model;         /* GP_MODEL_PRO / GP_MODEL_BASE; GP_MODEL_UNKNOWN = any */
    uint32_t fw;       /* 0x11600000 = 11.60 (the low 16 bits are ignored); 0 = any */
    const char *on[FG_PROFILE_MAX_ON];
};
/* the switches the in-game menu writes: a profile sets all of these, the listed ones on and the rest off */
static const char *const FG_SETTINGS[] = {
    "mvfg", "lsfg", "gens0", "gens1", "huddetect", "hudalways", "nostale", "nocut", "nohudmask", "lsfg-hdr",
    "flow50", "flow75", "flow100", "nosuspend", "stats",
    "patch-fps-unlock", "patch-fps-40", "patch-fps-full", "patch-120hz", "patch-noblur", "patch-fpscounter",
    "patch-gpumem", "patch-skipintro", "patch-closefix"};
static const struct fg_profile FG_PROFILES[] = {
    /* the settings every 11.60 Pro session of the picture work ran with (2026-11-29 .. 12-01): 40 -> 120 with motion
     * vectors (the default generator: no switch), the display at 120 Hz, the game locked to 40, motion blur off (it
     * smears what moves by itself and reads as ghosting), no intro logos, the close-game fix */
    {"pro-11.60", "Working profile - PS5 Pro 11.60", GP_MODEL_PRO, 0x11600000u,
     {"patch-fps-40", "patch-120hz", "patch-noblur", "patch-skipintro", "patch-closefix", "nosuspend", NULL}},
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
    snprintf(path, sizeof(path), FG_PROFILE_ROOT "/ps5-fg-%s", sw);
    return stat(path, &st) == 0;
}
static void fg_profile_apply(const struct fg_profile *p, const char *why) {
    char path[128], set[256], cleared[384];
    size_t ns = 0, nc = 0;
    set[0] = cleared[0] = 0;
    for (size_t i = 0; i < sizeof(FG_SETTINGS) / sizeof(FG_SETTINGS[0]); i++) {
        const char *sw = FG_SETTINGS[i];
        if (fg_profile_has(p, sw) || !fg_switch_on(sw))
            continue;
        snprintf(path, sizeof(path), FG_PROFILE_ROOT "/ps5-fg-%s", sw);
        if (rmdir(path) == 0 || unlink(path) == 0) {
            const int k = snprintf(cleared + nc, sizeof(cleared) - nc, " %s", sw);
            if (k > 0 && (size_t)k < sizeof(cleared) - nc)
                nc += (size_t)k;
        }
    }
    for (int i = 0; i < FG_PROFILE_MAX_ON && p->on[i]; i++) {
        snprintf(path, sizeof(path), FG_PROFILE_ROOT "/ps5-fg-%s", p->on[i]);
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
/* at the payload's start: a requested profile, else the console's own one on a console that has no settings yet */
static void fg_profiles(int model, uint32_t fw) {
    char path[128];
    struct stat st;
    for (size_t i = 0; i < FG_PROFILE_N; i++) {
        snprintf(path, sizeof(path), FG_PROFILE_ROOT "/ps5-fg-profile-%s", FG_PROFILES[i].id);
        if (stat(path, &st) == 0) {
            (void)rmdir(path);
            fg_profile_apply(&FG_PROFILES[i], "asked for with its folder");
            return;
        }
    }
    if (stat(FG_PROFILE_MARK, &st) == 0)
        return; /* a profile was applied before, or this console had its own settings: nothing by itself */
    for (size_t i = 0; i < sizeof(FG_SETTINGS) / sizeof(FG_SETTINGS[0]); i++)
        if (fg_switch_on(FG_SETTINGS[i])) {
            int fd = open(FG_PROFILE_MARK, O_WRONLY | O_CREAT | O_TRUNC, 0777);
            if (fd >= 0) {
                (void)write(fd, "own settings\n", 13);
                close(fd);
            }
            out("profile: this console has settings of its own: left as they are (a profile is applied with the folder "
                "/data/ps5-fg-profile-<id>; built in: %s)\n", FG_PROFILES[0].id);
            return;
        }
    for (size_t i = 0; i < FG_PROFILE_N; i++) {
        const struct fg_profile *p = &FG_PROFILES[i];
        if ((p->model == GP_MODEL_UNKNOWN || p->model == model) && (!p->fw || (p->fw & 0xffff0000u) == (fw & 0xffff0000u))) {
            fg_profile_apply(p, "no settings on this console yet, and it is the profile for this model and firmware");
            return;
        }
    }
    out("profile: no settings on this console and no built-in profile for it (model %d, firmware %#x): the defaults\n",
        model, fw);
}
