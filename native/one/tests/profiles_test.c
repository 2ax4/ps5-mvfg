/* Host test of a tester build's start-up switch handling (v0.9 TEST 4): the cleanup of what earlier test rounds left in
 * /data (cleanup.inc), and the settings profiles (profiles.inc: the built-in "default" turns the game's motion blur off
 * on a console with no settings). Runs in the run script's temporary folder, with ./t-data as /data.
 *   bash native/one/tests/run_profiles_test.sh */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* what ps5fg.c gives profiles.inc and cleanup.inc */
#define FG_PROFILE_ROOT "t-data"
#define FG_PROFILE_MARK "t-data/ps5-framegen-logs/ps5-fg-profile.txt"
#define FG_CLEANUP_ROOT "t-data"
enum { GP_MODEL_UNKNOWN, GP_MODEL_BASE, GP_MODEL_PRO }; /* patches.inc */
static char g_out[1 << 14];
static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char line[1024];
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    if (strlen(g_out) + strlen(line) < sizeof(g_out))
        strcat(g_out, line);
}
#include "../profiles.inc"
#include "../cleanup.inc"

static int g_fail = 0, g_checks = 0;
#define CHECK(cond, what)                                                                                              \
    do {                                                                                                               \
        g_checks++;                                                                                                    \
        if (!(cond)) {                                                                                                 \
            g_fail++;                                                                                                  \
            printf("FAIL line %d: %s\n", __LINE__, what);                                                              \
        }                                                                                                              \
    } while (0)

static int has(const char *name) {
    char p[256];
    struct stat st;
    snprintf(p, sizeof(p), "t-data/%s", name);
    return stat(p, &st) == 0;
}
static void mk(const char *name) {
    char p[256];
    snprintf(p, sizeof(p), "t-data/%s", name);
    if (mkdir(p, 0777) != 0) {
        perror(p);
        exit(2);
    }
}
static void mkfile(const char *name, const char *text) {
    char p[256];
    snprintf(p, sizeof(p), "t-data/%s", name);
    FILE *f = fopen(p, "w");
    if (!f) {
        perror(p);
        exit(2);
    }
    fputs(text, f);
    fclose(f);
}
static const char *mark(void) {
    static char b[64];
    b[0] = 0;
    FILE *f = fopen(FG_PROFILE_MARK, "r");
    if (f) {
        size_t n = fread(b, 1, sizeof(b) - 1, f);
        b[n] = 0;
        fclose(f);
    }
    return b;
}
static void fresh(const char *title) {
    printf("\n== %s\n", title);
    if (system("rm -rf t-data") != 0)
        exit(2);
    mk("");
    mk("ps5-framegen-logs");
    g_out[0] = 0;
}
#define BASE_1300 GP_MODEL_BASE, 0x13000040u
#define PRO_1300 GP_MODEL_PRO, 0x13000040u

int main(void) {
    fresh("a clean console: nothing to clean, the default profile turns the blur off");
    fg_cleanup();
    CHECK(!strstr(g_out, "cleanup:"), "no cleanup line when nothing was left");
    fg_profiles(BASE_1300);
    CHECK(has("ps5-fg-patch-noblur"), "patch-noblur created");
    CHECK(!strcmp(mark(), "default\n"), "the mark names the default profile");
    CHECK(strstr(g_out, "\"Default - motion blur off\" (default) applied") != NULL, "the log says so");
    g_out[0] = 0;
    fg_profiles(BASE_1300);
    CHECK(g_out[0] == 0, "the next start: patch-noblur is a setting now, nothing more");

    fresh("the menu wrote here with the blur ON: the player's choice stays");
    mk("ps5-fg-mvfg");
    mk("ps5-fg-huddetect"); /* the menu always writes the generator's and the HUD's switches */
    fg_profiles(PRO_1300);
    CHECK(!has("ps5-fg-patch-noblur"), "no patch-noblur");
    CHECK(!strcmp(mark(), "own settings\n"), "marked as own settings");
    CHECK(strstr(g_out, "settings of its own") != NULL, "the log says so once");
    g_out[0] = 0;
    fg_profiles(PRO_1300);
    CHECK(g_out[0] == 0 && !has("ps5-fg-patch-noblur"), "and only once");

    fresh("newer settings only (sharpening + colour): own settings too (the v0.5 list missed them)");
    mk("ps5-fg-rcas-med");
    mk("ps5-fg-color-cinema");
    fg_profiles(PRO_1300);
    CHECK(!has("ps5-fg-patch-noblur"), "no patch-noblur");

    fresh("every switch deleted, the logs folder kept (mark 'own settings'): the default again");
    mkfile("ps5-framegen-logs/ps5-fg-profile.txt", "own settings\n");
    mk("ps5-fg-xml-0c65f701"); /* an XML entry is not a menu setting */
    fg_profiles(PRO_1300);
    CHECK(has("ps5-fg-patch-noblur"), "patch-noblur created");
    CHECK(has("ps5-fg-xml-0c65f701"), "the XML entry kept");

    fresh("every switch deleted after the default was applied once (mark 'default'): the default again");
    mkfile("ps5-framegen-logs/ps5-fg-profile.txt", "default\n");
    fg_profiles(BASE_1300);
    CHECK(has("ps5-fg-patch-noblur"), "patch-noblur created");

    fresh("a clean console asks for AUTO once; a settings.txt edit drops the request");
    fg_profiles(PRO_1300);
    CHECK(has("ps5-fg-preset-auto"), "the AUTO request made on a clean console");
    g_out[0] = 0;
    fg_auto_request_drop("settings.txt was edited");
    CHECK(!has("ps5-fg-preset-auto"), "the request removed");
    CHECK(strstr(g_out, "AUTO preset request is dropped") != NULL, "the log says so");
    g_out[0] = 0;
    fg_auto_request_drop("again");
    CHECK(g_out[0] == 0, "nothing to drop: quiet");
    mkfile("ps5-fg-preset-auto", ""); /* made by hand as a file */
    fg_auto_request_drop("a file");
    CHECK(!has("ps5-fg-preset-auto"), "a file request removed too");

    fresh("an edit that switched every setting off: no profile, no AUTO (the edit is not undone)");
    fg_edit_applied = 1;
    fg_profiles(PRO_1300);
    fg_edit_applied = 0;
    CHECK(!has("ps5-fg-patch-noblur") && !has("ps5-fg-preset-auto"), "nothing applied, nothing asked");
    CHECK(strstr(g_out, "left as the edit asks") != NULL, "the log says so");

    fresh("an 11.60 Pro with no settings: its working profile, as before");
    fg_profiles(GP_MODEL_PRO, 0x11600000u);
    CHECK(has("ps5-fg-patch-fps-40") && has("ps5-fg-patch-120hz") && has("ps5-fg-patch-noblur") &&
              has("ps5-fg-patch-skipintro") && has("ps5-fg-nosuspend"),
          "the 11.60 profile's switches");
    CHECK(!strcmp(mark(), "pro-11.60\n"), "the mark names it");
    fresh("an 11.60 base PS5: the default");
    fg_profiles(GP_MODEL_BASE, 0x11600000u);
    CHECK(has("ps5-fg-patch-noblur") && !has("ps5-fg-patch-fps-40"), "default only");

    fresh("a requested profile: the menu's settings reset, the player's XML entries and presets kept");
    mk("ps5-fg-profile-default");
    mk("ps5-fg-rcas-med");
    mk("ps5-fg-color-cinema");
    mk("ps5-fg-profile-balanced");
    mk("ps5-fg-upscaler-taa");
    mk("ps5-fg-fsr3");
    mk("ps5-fg-xml-0c65f701");
    mk("ps5-fg-presets");
    mkfile("ps5-fg-presets/mine.txt", "x\n");
    fg_profiles(BASE_1300);
    CHECK(!has("ps5-fg-profile-default"), "the request folder removed");
    CHECK(has("ps5-fg-patch-noblur"), "patch-noblur on");
    CHECK(!has("ps5-fg-rcas-med") && !has("ps5-fg-color-cinema") && !has("ps5-fg-profile-balanced") &&
              !has("ps5-fg-upscaler-taa") && !has("ps5-fg-fsr3"),
          "the menu's settings off");
    CHECK(has("ps5-fg-xml-0c65f701") && has("ps5-fg-presets/mine.txt"), "XML entry and presets kept");

    fresh("the cleanup: what earlier tests left goes, the player's things stay");
    static const char *const GONE[] = {"ps5-fg-off",          "ps5-fg-hidegens",      "ps5-fg-x2",
                                       "ps5-fg-blend2",       "ps5-fg-gate",          "ps5-fg-onecmd",
                                       "ps5-fg-nobarrier",    "ps5-fg-noearlysnap",   "ps5-fg-noheadfix",
                                       "ps5-fg-nohudextra",   "ps5-fg-nolivestep",    "ps5-fg-nouimotion",
                                       "ps5-fg-nouiover",     "ps5-fg-fsr3-dbg",      "ps5-fg-fsr3-noof",
                                       "ps5-fg-fsr3-allbarriers", "ps5-fg-fsr3-shadowmove", "ps5-fg-lsfg-rawcheck",
                                       "ps5-fg-uimaskdebug",  "ps5-fg-capture",       "ps5-fg-dcbdump",
                                       "ps5-mv-calib",        "ps5-fg-allow-weather-fix", "ps5-fg-test-copy",
                                       "ps5-fg-test-stage3",  "ps5-fg-test-cavemove", "ps5-fg-profile-s30",
                                       "ps5-fg-profile-s27"};
    static const char *const STAY[] = {"ps5-fg-testpad",      "ps5-fg-nopssr",        "ps5-fg-keep-pssr",
                                       "ps5-fg-fsr3-fillfix", "ps5-fg-hdr",           "ps5-fg-sdr",
                                       "ps5-fg-profile-balanced", "ps5-fg-profile-default", "ps5-fg-profile-s",
                                       "ps5-fg-profile-s3x",  "ps5-fg-xml-0c65f701",  "ps5-fg-patch-closefix-off",
                                       "ps5-fg-patch-pssr-off", "ps5-fg-mvfg",        "ps5-fg-rcas-med",
                                       "ps5-fg-presets",      "ps5-fg-test",          "ps5-fg-nouimask",
                                       "ps5-fg-noguard",      "ps5-lsfg",             "ps5-framegen-logs/keep",
                                       "ps5-fg-fsr3-nofillfix"};
    for (size_t i = 0; i < sizeof(GONE) / sizeof(GONE[0]); i++)
        mk(GONE[i]);
    for (size_t i = 0; i < sizeof(STAY) / sizeof(STAY[0]); i++)
        mk(STAY[i]);
    mkfile("ps5-fg-uidesc.txt", "fbe3be00 c3800000 021bc3bf 91b00fac 00000000 00700000 006b0000 00fbe5bc\n"); /* gone */
    mkfile("ps5-fg-pad.txt", "press 4000 100\n");                                                         /* stays */
    mkfile("ps5-fg-uimask-ok.txt", "fbe75a00 c3800000 sdr\n");                                             /* stays */
    mk("ps5-fg-replay"); /* not empty: left, and said so */
    mkfile("ps5-fg-replay/set.bin", "x");
    fg_cleanup();
    for (size_t i = 0; i < sizeof(GONE) / sizeof(GONE[0]); i++) {
        char what[96];
        snprintf(what, sizeof(what), "removed: %s", GONE[i]);
        CHECK(!has(GONE[i]), what);
    }
    for (size_t i = 0; i < sizeof(STAY) / sizeof(STAY[0]); i++) {
        char what[96];
        snprintf(what, sizeof(what), "kept: %s", STAY[i]);
        CHECK(has(STAY[i]), what);
    }
    CHECK(!has("ps5-fg-uidesc.txt"), "removed: the uidesc.txt file");
    CHECK(has("ps5-fg-pad.txt") && has("ps5-fg-uimask-ok.txt"), "kept: the pad and UI-mask files");
    CHECK(has("ps5-fg-replay/set.bin"), "kept: a folder with files in it");
    CHECK(strstr(g_out, "cleanup: removed what earlier tests left in /data:") != NULL, "one removed line");
    CHECK(strstr(g_out, " hidegens") && strstr(g_out, " ps5-mv-calib") && strstr(g_out, " uidesc.txt") &&
              strstr(g_out, " profile-s30"),
          "the removed line names them");
    CHECK(strstr(g_out, "cleanup: could not remove: replay (") != NULL, "the folder with files is named");
    g_out[0] = 0;
    fg_cleanup();
    CHECK(!strstr(g_out, "cleanup: removed"), "the next start removes nothing more");

    fresh("the cleanup, then the profiles: a console whose only switch was the UI-mask debug view is a clean one");
    mk("ps5-fg-uimaskdebug");
    fg_cleanup();
    fg_profiles(BASE_1300);
    CHECK(!has("ps5-fg-uimaskdebug") && has("ps5-fg-patch-noblur"), "debug view gone, blur off");

    if (system("rm -rf t-data") != 0)
        return 2;
    printf("\nprofiles_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
