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
#define FG_CLEANUP_ROOT "/data"
#endif
static const char *const FG_CLEANUP_NAMES[] = {
    /* A/B and debug switches the module reads live */
    "ps5-fg-off",      /* frame generation off (native/tools/fg_toggle.py) */
    "ps5-fg-hidegens", /* only the real frames shown */
    "ps5-fg-x2",       /* one generated frame, whatever the mode */
    "ps5-fg-blend2", "ps5-fg-gate", "ps5-fg-onecmd", "ps5-fg-nobarrier", "ps5-fg-noearlysnap", "ps5-fg-noheadfix",
    "ps5-fg-nohudextra", "ps5-fg-nolivestep", "ps5-fg-nouimotion", "ps5-fg-nouiover",
    "ps5-fg-fsr3-dbg", /* FSR3's generated pixels tinted by the branch that made them */
    "ps5-fg-fsr3-noof", "ps5-fg-fsr3-allbarriers", "ps5-fg-fsr3-shadowmove", "ps5-fg-lsfg-rawcheck",
    "ps5-fg-uimaskdebug", /* the UI masks drawn magenta / cyan: the menu's UI mask SHOW now lasts one session */
    "ps5-fg-uidesc.txt",  /* a hand-written UI layer, which overrides the automatic search */
    /* captures and dumps */
    "ps5-fg-capture", "ps5-fg-replay", "ps5-fg-dcbdump", "ps5-fg-dcbdump-deep", "ps5-fg-dcbdump-noheap", "ps5-fg-thunt.txt",
    "ps5-mv-calib",
    /* test overrides */
    "ps5-fg-allow-weather-fix"};
#define FG_CLEANUP_MAX 48
/* by pattern as well: ps5-fg-test-* (each breaks a part on purpose) and ps5-fg-profile-s<NN> (a test render size, which
 * takes precedence over the menu's Resolution row: patches.inc gp_res_profile_want) */
static int fg_cleanup_match(const char *name) {
    for (size_t i = 0; i < sizeof(FG_CLEANUP_NAMES) / sizeof(FG_CLEANUP_NAMES[0]); i++)
        if (!strcmp(name, FG_CLEANUP_NAMES[i]))
            return 1;
    if (!strncmp(name, "ps5-fg-test-", 12))
        return 1;
    if (!strncmp(name, "ps5-fg-profile-s", 16) && name[16]) {
        for (const char *c = name + 16; *c; c++)
            if (*c < '0' || *c > '9')
                return 0;
        return 1;
    }
    return 0;
}
static void fg_cleanup_add(char *buf, size_t cap, size_t *n, const char *name) {
    const char *const sw = strncmp(name, "ps5-fg-", 7) == 0 ? name + 7 : name;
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
        out("cleanup: removed what earlier tests left in /data:%s (debug views, A/B switches, captures, test sizes - "
            "your own settings stay)\n",
            gone);
    if (nl)
        out("cleanup: could not remove:%s (a folder with files in it? Delete it by hand)\n", left);
}
