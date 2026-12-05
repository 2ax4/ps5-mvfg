/* layout_test.c - host test of the /data layout move (native/one/layout.inc): an install from before 2026-12-04 in a
 * stand-in /data (./t-data), moved into the stand-in /data/ps5-fg (./t-data/ps5-fg) by fg_layout_migrate().
 *   bash native/one/tests/run_layout_test.sh */
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FG_HOME "t-data/ps5-fg"
#define FG_OLD_ROOT "t-data"
static char g_out[1 << 14];
static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char line[1024];
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    strncat(g_out, line, sizeof(g_out) - strlen(g_out) - 1);
}
#include "../layout.inc"

static int g_fail, g_n;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        g_n++;                                                                                                         \
        if (!(c)) {                                                                                                    \
            g_fail++;                                                                                                  \
            printf("FAIL line %d: ", __LINE__);                                                                        \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)
static int has(const char *name) {
    char p[256];
    struct stat st;
    snprintf(p, sizeof(p), "t-data/%s", name);
    return lstat(p, &st) == 0;
}
static int is_dir(const char *name) {
    char p[256];
    struct stat st;
    snprintf(p, sizeof(p), "t-data/%s", name);
    return lstat(p, &st) == 0 && S_ISDIR(st.st_mode);
}
static void mk(const char *name) {
    char p[256];
    snprintf(p, sizeof(p), "t-data/%s", name);
    if (mkdir(p, 0777) != 0) {
        perror(p);
        exit(2);
    }
}
static void put(const char *name, const char *text) {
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
static int text_is(const char *name, const char *text) {
    char p[256], b[256] = "";
    snprintf(p, sizeof(p), "t-data/%s", name);
    FILE *f = fopen(p, "r");
    if (!f)
        return 0;
    size_t n = fread(b, 1, sizeof(b) - 1, f);
    fclose(f);
    b[n] = 0;
    return !strcmp(b, text);
}
static void reset(void) {
    if (system("rm -rf t-data") != 0)
        exit(2);
    mk("");
    g_out[0] = 0;
    g_lay_moved = g_lay_dropped = g_lay_left = g_lay_caps = 0;
    g_lay_note_n = 0;
    g_lay_note[0] = 0;
}

int main(void) {
    /* 1. a console that never had this project: only the folders, nothing else touched */
    reset();
    mk("homebrew");
    put("ps5upload.txt", "theirs\n");
    fg_layout_migrate();
    fg_layout_report();
    static const char *const DIRS[] = {"ps5-fg", "ps5-fg/logs", "ps5-fg/logs/old", "ps5-fg/switches", "ps5-fg/state",
                                       "ps5-fg/patches", "ps5-fg/presets", "ps5-fg/cache", "ps5-fg/captures"};
    for (size_t i = 0; i < sizeof(DIRS) / sizeof(DIRS[0]); i++)
        CHECK(is_dir(DIRS[i]), "new console: %s made", DIRS[i]);
    CHECK(is_dir("homebrew") && text_is("ps5upload.txt", "theirs\n"), "new console: other homebrew untouched");
    CHECK(g_out[0] == 0, "new console: nothing to say (%s)", g_out);

    /* 2. an install from before the move */
    reset();
    mk("ps5-fg-mvfg");
    mk("ps5-fg-patch-noblur");
    mk("ps5-fg-xml-0c65f701");
    put("ps5-fg-uidesc.txt", "layer\n"); /* a switch that is a file */
    put("ps5-fg-noguard", "");            /* a switch made as an empty file over FTP */
    mk("ps5-fg-preset-auto");             /* an AUTO request an older payload left */
    mk("ps5-fg-patches");
    put("ps5-fg-patches/mine.xml", "<x/>\n");
    mk("ps5-fg-presets");
    put("ps5-fg-presets/night.txt", "fsr3\n");
    put("ps5-fg-armed.pid", "123\n");
    put("ps5-fg-preset-list.txt", "AUTO\n");
    put("ps5-fg-loader.txt", "old loose loader log\n");
    mk("ps5-framegen-logs");
    put("ps5-framegen-logs/ps5-fg-loader.txt", "loader\n");
    put("ps5-framegen-logs/ps5-worker.txt", "worker\n");
    put("ps5-framegen-logs/ps5-cap-01-12-gen.raw", "raw\n");
    put("ps5-framegen-logs/ps5-cap-index.txt", "idx\n");
    mk("ps5-lsfg");
    put("ps5-lsfg/Lossless.dll", "dll\n");
    put("ps5-lsfg/module.img", "img\n");
    put("ps5-lsfg-run.txt", "flips=1\n");
    put("ps5-isa-all.txt", "isa\n");
    put("ps5-cap-00-12-real.raw", "raw\n");
    mk("ps5-mv-capture"); /* an old capture request */
    mk("ps5-fg"); /* the settings folder of PR #188 */
    put("ps5-fg/settings.txt", "mvfg\n");
    mk("homebrew");
    put("ps5upload.txt", "theirs\n");
    fg_layout_migrate();
    fg_layout_report();
    CHECK(is_dir("ps5-fg/switches/mvfg") && is_dir("ps5-fg/switches/patch-noblur") &&
              is_dir("ps5-fg/switches/xml-0c65f701"),
          "switches moved");
    CHECK(text_is("ps5-fg/switches/uidesc.txt", "layer\n"), "a switch that is a file moved with its text");
    CHECK(has("ps5-fg/switches/noguard") && !has("ps5-fg-noguard") && !has("ps5-fg/logs/ps5-fg-noguard"),
          "a switch made as an empty file is a switch, not a log");
    CHECK(!has("ps5-fg-preset-auto") && !has("ps5-fg/switches/preset-auto"), "an old AUTO request dropped");
    CHECK(!has("ps5-fg-mvfg") && !has("ps5-fg-patch-noblur") && !has("ps5-fg-uidesc.txt"), "old switches gone");
    CHECK(text_is("ps5-fg/patches/mine.xml", "<x/>\n") && !has("ps5-fg-patches"), "XML patches moved, old folder gone");
    CHECK(text_is("ps5-fg/presets/night.txt", "fsr3\n") && !has("ps5-fg-presets"), "presets moved");
    CHECK(!has("ps5-fg/state/armed.pid") && !has("ps5-fg-armed.pid") && !has("ps5-fg-preset-list.txt") &&
              !has("ps5-fg/state/preset-list.txt"),
          "a stale lock and an old menu list removed (the list is written again at every launch, in logs/)");
    CHECK(text_is("ps5-fg/logs/ps5-fg-loader.txt", "loader\n") && text_is("ps5-fg/logs/ps5-worker.txt", "worker\n") &&
              !has("ps5-framegen-logs"),
          "the logs folder moved");
    CHECK(text_is("ps5-fg/logs/old/ps5-fg-loader.txt", "old loose loader log\n"),
          "a much older loose loader log kept in logs/old, not over the newer one");
    CHECK(text_is("ps5-lsfg/Lossless.dll", "dll\n") && !has("ps5-lsfg/module.img"),
          "Lossless.dll stays in /data/ps5-lsfg (the pinned 30 -> 60 module reads it there), the old module image dropped");
    CHECK(text_is("ps5-fg/logs/ps5-lsfg-run.txt", "flips=1\n") && text_is("ps5-fg/logs/ps5-isa-all.txt", "isa\n"),
          "loose logs moved");
    CHECK(!has("ps5-cap-00-12-real.raw") && !has("ps5-fg/captures/ps5-cap-00-12-real.raw"), "old loose captures removed");
    CHECK(!has("ps5-fg/logs/ps5-cap-01-12-gen.raw") && !has("ps5-fg/logs/ps5-cap-index.txt"),
          "old captures in the old logs folder removed, not moved");
    CHECK(!has("ps5-mv-capture"), "an old capture request removed");
    CHECK(text_is("ps5-fg/settings.txt", "mvfg\n"), "settings.txt where it was");
    CHECK(is_dir("homebrew") && text_is("ps5upload.txt", "theirs\n"), "other homebrew untouched");
    CHECK(strstr(g_out, "layout: an earlier version's files moved into t-data/ps5-fg") != NULL, "one log line: %s", g_out);
    CHECK(strstr(g_out, "left where") == NULL, "nothing left behind: %s", g_out);

    /* 3. again: nothing to do, nothing said */
    g_out[0] = 0;
    g_lay_moved = g_lay_dropped = g_lay_left = g_lay_caps = 0;
    g_lay_note_n = 0;
    g_lay_note[0] = 0;
    fg_layout_migrate();
    fg_layout_report();
    CHECK(g_out[0] == 0, "second start: nothing to say (%s)", g_out);
    CHECK(is_dir("ps5-fg/switches/mvfg"), "second start: switches still there");

    /* 4. an older payload ran after this one: both places have things */
    mk("ps5-fg-mvfg");                   /* also in the new place: the old copy is only dropped */
    mk("ps5-fg-hdr");                    /* only in the old place: moved */
    mk("ps5-fg-patches");                /* the player's files: a clash keeps both */
    put("ps5-fg-patches/mine.xml", "<older/>\n");
    put("ps5-fg-patches/other.xml", "<o/>\n");
    mk("ps5-framegen-logs");             /* logs: the old file is the newer one */
    put("ps5-framegen-logs/ps5-worker.txt", "worker 2\n");
    g_out[0] = 0;
    fg_layout_migrate();
    fg_layout_report();
    CHECK(is_dir("ps5-fg/switches/mvfg") && !has("ps5-fg-mvfg"), "both: the old switch dropped");
    CHECK(is_dir("ps5-fg/switches/hdr") && !has("ps5-fg-hdr"), "both: an old-only switch moved");
    CHECK(text_is("ps5-fg/patches/mine.xml", "<x/>\n") && text_is("ps5-fg/patches/other.xml", "<o/>\n"),
          "both: the new XML kept, the other one moved");
    CHECK(text_is("ps5-fg-patches/mine.xml", "<older/>\n"), "both: the clashing old XML left where it was");
    CHECK(strstr(g_out, "left where it was") != NULL, "both: the leftover is reported: %s", g_out);
    CHECK(text_is("ps5-fg/logs/ps5-worker.txt", "worker\n") && text_is("ps5-fg/logs/old/ps5-worker.txt", "worker 2\n"),
          "both: the new layout's log kept, the old one in logs/old");

    /* 5. a console a test build of this layout moved the DLL on: it goes back to ps5-lsfg */
    reset();
    mk("ps5-fg");
    mk("ps5-fg/lossless");
    put("ps5-fg/lossless/Lossless.dll", "dll\n");
    fg_layout_migrate();
    fg_layout_report();
    CHECK(text_is("ps5-lsfg/Lossless.dll", "dll\n") && !has("ps5-fg/lossless"),
          "a DLL a test build moved is put back in /data/ps5-lsfg: %s", g_out);

    if (system("rm -rf t-data") != 0)
        return 2;
    printf("layout_test: %d checks, %d failed\n", g_n, g_fail);
    return g_fail ? 1 : 0;
}
