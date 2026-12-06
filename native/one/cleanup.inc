/* cleanup.inc - tester builds (v0.9 TEST 4, 2026-12-03): the switches earlier test rounds left in /data are removed at
 * the payload's start, and named in the loader log.
 *
 * Each of them exists for an A/B, a debug view, a capture or a test size. Left in /data, they change what frame
 * generation does or shows, and nothing in the menu says so: two testers with the same file saw different pictures.
 * Never touched: the player's own settings (what the in-game menu writes), the game patches (patch-*, closefix-off and
 * PSSR's included), their XML entries (xml-*), the launch resolution (profile-balanced / -fast / -perf), their presets,
 * nopssr / keep-pssr, fsr3-fillfix / fsr3-nofillfix, the hdr / sdr overrides (README), testpad, and the files the launcher and the
 * payload keep there. prof-* is left alone too: a tester build (G6_PROF=0) does not read it.
 * Included by ps5fg.c in tester builds, after profiles.inc. FG_CLEANUP_ROOT exists for the host test
 * (native/one/tests/profiles_test.c). */
#ifndef FG_CLEANUP_ROOT
#define FG_CLEANUP_ROOT "/data/ps5-fg/switches"
#endif
static const char *const FG_CLEANUP_NAMES[] = {
    /* A/B and debug switches the module reads live */
    "off",      /* frame generation off (native/tools/fg_toggle.py) */
    "hidegens", /* only the real frames shown */
    "x2",       /* one generated frame, whatever the mode */
    "blend2", "gate", "onecmd", "nobarrier", "noearlysnap", "noheadfix",
    "nohudextra", "nolivestep", "nouimotion", "nouiover", "noshadowedge",
    "noshadowhold", "nostillmean", "motion-nofillfix", "notemporal", /* bsk193's shadow merge (PR #1) */
    "nominimapring", /* bsk193's car-edges */
    "fsr3-dbg", /* FSR3's generated pixels tinted by the branch that made them */
    "fsr3-noof", "fsr3-allbarriers", "fsr3-shadowmove", "lsfg-rawcheck",
    "fsr3-noshadowhold", "fsr3-nocarrelight", "fsr3-nocarroad", "fsr3-nohudpanels", /* TEST 5S (PR #145) A/B */
    "uimaskdebug", /* the UI masks drawn magenta / cyan: the menu's UI mask SHOW now lasts one session */
    "uidesc.txt",  /* a hand-written UI layer, which overrides the automatic search */
    /* captures and dumps */
    "capture", "hitchdump", "replay", "dcbdump", "dcbdump-deep", "dcbdump-noheap", "thunt.txt",
    "mv-calib",
    /* test overrides */
    "allow-weather-fix"};
#define FG_CLEANUP_MAX 48
/* by pattern as well: test-* (each breaks a part on purpose) and profile-s<NN> (a test render size, which
 * takes precedence over the menu's Resolution row: patches.inc gp_res_profile_want) */
static int fg_cleanup_match(const char *name) {
    for (size_t i = 0; i < sizeof(FG_CLEANUP_NAMES) / sizeof(FG_CLEANUP_NAMES[0]); i++)
        if (!strcmp(name, FG_CLEANUP_NAMES[i]))
            return 1;
    if (!strncmp(name, "test-", 5))
        return 1;
    if (!strncmp(name, "profile-s", 9) && name[9]) {
        for (const char *c = name + 9; *c; c++)
            if (*c < '0' || *c > '9')
                return 0;
        return 1;
    }
    return 0;
}
static void fg_cleanup_add(char *buf, size_t cap, size_t *n, const char *name) {
    const char *const sw = name;
    const int k = snprintf(buf + *n, cap - *n, " %s", sw);
    if (k > 0 && (size_t)k < cap - *n)
        *n += (size_t)k;
}
static void fg_cleanup(void) {
    char found[FG_CLEANUP_MAX][64];
    int n = 0;
    DIR *d = opendir(FG_CLEANUP_ROOT);
    if (!d)
        return;
    for (struct dirent *e; n < FG_CLEANUP_MAX && (e = readdir(d)) != NULL;) {
        const size_t len = strlen(e->d_name);
        if (len < sizeof(found[0]) && fg_cleanup_match(e->d_name))
            memcpy(found[n++], e->d_name, len + 1);
    }
    closedir(d); /* removed after the walk, not during it */
    char gone[512], left[256];
    size_t ng = 0, nl = 0;
    gone[0] = left[0] = 0;
    for (int i = 0; i < n; i++) {
        char path[128];
        snprintf(path, sizeof(path), FG_CLEANUP_ROOT "/%s", found[i]);
        if (rmdir(path) == 0 || unlink(path) == 0)
            fg_cleanup_add(gone, sizeof(gone), &ng, found[i]);
        else
            fg_cleanup_add(left, sizeof(left), &nl, found[i]);
    }
    if (ng)
        out("cleanup: removed what earlier tests left in /data/ps5-fg/switches:%s (debug views, A/B switches, captures, test sizes - "
            "your own settings stay)\n",
            gone);
    if (nl)
        out("cleanup: could not remove:%s (a folder with files in it? Delete it by hand)\n", left);
}
