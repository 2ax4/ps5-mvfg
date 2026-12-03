/* Host test of the report bundle (report.inc): bundles are built from temporary folders standing in for
 * /data/ps5-framegen-logs and /data/ps5-fg. This program checks what it can see itself (report.txt, the log lines,
 * the older copy) and leaves each case's folder with an expect.txt - the names the zip must hold, in order - for the
 * runner, which opens every zip with unzip and with Python's zipfile and compares names, sizes and contents.
 *   bash native/one/tests/run_report_test.sh */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* what ps5fg.c gives report.inc */
static char g_out[1 << 16];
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
static char g_case[96], g_fg[112], g_logs[112], g_xmldir[112], g_psp[128];
#define RP_DIR g_fg
#define RP_LOGS g_logs
#define RP_XML_DIR g_xmldir
#define RP_PSP_XML g_psp
#include "../report.inc"

static int g_fail;
#define CHECK(c, ...)                                                                                                   \
    do {                                                                                                                \
        if (!(c)) {                                                                                                     \
            g_fail++;                                                                                                   \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                 \
            printf(__VA_ARGS__);                                                                                        \
            printf("\n");                                                                                               \
        }                                                                                                               \
    } while (0)

static const char HEAD[] = "build: test build\nfirmware: 11.60 (0x11600000)\nconsole: PS5 Pro (direct memory 13654 MiB)\n";

static char *slurp(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    *len = fread(b, 1, (size_t)n, f);
    b[*len] = 0;
    fclose(f);
    return b;
}
static void put_bytes(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    fwrite(data, 1, len, f);
    fclose(f);
}
static void put_text(const char *path, const char *text) {
    put_bytes(path, text, strlen(text));
}
static const char *in(const char *dir, const char *name) {
    static char p[4][300];
    static int k;
    k = (k + 1) % 4;
    snprintf(p[k], sizeof(p[k]), "%s/%s", dir, name);
    return p[k];
}
/* a file of n bytes that are not all the same (so a wrong offset or a wrong CRC shows) */
static void put_size(const char *path, size_t n, unsigned seed) {
    uint8_t *b = malloc(n ? n : 1);
    for (size_t i = 0; i < n; i++)
        b[i] = (uint8_t)("0123456789abcdef\n"[(i * 7 + seed) % 17]);
    put_bytes(path, b, n);
    free(b);
}
static void set_mtime(const char *path, time_t t) {
    const struct timespec ts[2] = {{t, 0}, {t, 0}};
    utimensat(AT_FDCWD, path, ts, 0);
}
/* a new case: <top>/<name>/ with logs/ (unless no_logs), fg/ and xml/ */
static void start_case(const char *top, const char *name, int no_logs) {
    snprintf(g_case, sizeof(g_case), "%s/%s", top, name);
    snprintf(g_logs, sizeof(g_logs), "%s/logs", g_case);
    snprintf(g_fg, sizeof(g_fg), "%s/fg", g_case);
    snprintf(g_xmldir, sizeof(g_xmldir), "%s/xml", g_case);
    snprintf(g_psp, sizeof(g_psp), "%s/PPSA00000.xml", g_case);
    mkdir(g_case, 0777);
    if (!no_logs)
        mkdir(g_logs, 0777);
    mkdir(g_fg, 0777);
    g_out[0] = 0;
}
/* the zip's size, and its first entry (report.txt) read straight from the file: local header 30 bytes + the name */
static char *zip_report(size_t *zlen) {
    size_t len = 0;
    char *z = slurp(in(g_fg, "report.zip"), &len);
    *zlen = len;
    if (!z || len < 40 || memcmp(z, "PK\x03\x04", 4) != 0 || memcmp(z + 30, "report.txt", 10) != 0) {
        free(z);
        return NULL;
    }
    uint32_t n;
    memcpy(&n, z + 22, 4);
    char *t = malloc((size_t)n + 1);
    memcpy(t, z + 40, n);
    t[n] = 0;
    free(z);
    return t;
}

static void test_basic(const char *top) {
    start_case(top, "basic", 0);
    /* the logs: the loader's, the one before (60 lines), the module's (10 lines), one with bytes that are not text */
    put_bytes(in(g_logs, "ps5-fg-loader.txt"), "this launch\n", 12);
    FILE *f = fopen(in(g_logs, "ps5-fg-loader-prev.txt"), "wb");
    for (int i = 1; i <= 60; i++)
        fprintf(f, "prev line %d\n", i);
    fclose(f);
    f = fopen(in(g_logs, "ps5-worker.txt"), "wb");
    for (int i = 1; i <= 10; i++)
        fprintf(f, "worker line %d\n", i);
    fprintf(f, "worker last line, no line end");
    fclose(f);
    put_bytes(in(g_logs, "bytes.txt"), "a\0b\xff\r\n\x01z", 8);
    put_bytes(in(g_logs, "UPPER.TXT"), "upper\n", 6);
    put_bytes(in(g_logs, "empty.txt"), "", 0);
    /* not bundled: larger than 2 MiB, a capture, a folder and a link named .txt */
    put_size(in(g_logs, "big.txt"), (2u << 20) + 1, 1);
    put_size(in(g_logs, "ps5-cap-00.raw"), 4096, 2);
    put_size(in(g_logs, "notes.log"), 100, 3);
    mkdir(in(g_logs, "folder.txt"), 0777);
    CHECK(symlink("/etc/hostname", in(g_logs, "link.txt")) == 0, "symlink");
    put_bytes(in(g_fg, "settings.txt"), "## settings\nmvfg\n#lsfg\n", 23);
    mkdir(g_xmldir, 0777);
    put_bytes(in(g_xmldir, "mine.xml"), "<Patch/>\n", 9);
    put_bytes(g_psp, "<Patch></Patch>\n", 16);
    put_bytes(in(g_fg, "report.zip"), "the bundle before", 17);
    put_bytes(in(g_fg, "report-prev.zip"), "two bundles ago", 15);

    rp_bundle(HEAD, " mvfg patch-noblur");

    size_t zl = 0, pl = 0;
    char *t = zip_report(&zl);
    CHECK(t != NULL, "basic: report.zip starts with report.txt");
    if (t) {
        CHECK(strstr(t, "written: 20") && strstr(t, "UTC"), "basic: the date");
        CHECK(strstr(t, "build: test build\nfirmware: 11.60"), "basic: the caller's lines");
        CHECK(strstr(t, "switches on: mvfg patch-noblur\n"), "basic: the switches in one line");
        CHECK(strstr(t, "your XML patch files: xml_prospero/PPSA00000.xml (16 bytes), ps5-fg-patches/mine.xml (9 bytes)\n"),
              "basic: the XML patch files");
        CHECK(strstr(t, "  logs/ps5-worker.txt, ") && strstr(t, "  settings.txt, 23, 20"), "basic: sizes and times");
        CHECK(strstr(t, "  big.txt, 2097153 bytes: larger than 2 MiB\n"), "basic: the file left out is named");
        CHECK(!strstr(t, "ps5-cap-00.raw") && !strstr(t, "link.txt") && !strstr(t, "folder.txt"),
              "basic: captures, links and folders are not even listed");
        CHECK(strstr(t, "\nprev line 21\n") && strstr(t, "\nprev line 60\n") && !strstr(t, "\nprev line 20\n"),
              "basic: the last 40 lines of the loader log before");
        CHECK(strstr(t, "\nworker line 1\n") && strstr(t, "worker last line, no line end\n"),
              "basic: a short log whole, its last line ended");
        free(t);
    }
    char *p = slurp(in(g_fg, "report-prev.zip"), &pl);
    CHECK(p && pl == 17 && memcmp(p, "the bundle before", 17) == 0, "basic: the bundle before is kept as report-prev.zip");
    free(p);
    CHECK(access(in(g_fg, "report.zip.tmp"), F_OK) != 0, "basic: no .tmp left");
    CHECK(strstr(g_out, "report.zip written - 8 file(s)") && strstr(g_out, "some logs left out"), "basic: the log line: %s", g_out);
    put_text(in(g_case, "expect.txt"), "report.txt\nlogs/UPPER.TXT\nlogs/bytes.txt\nlogs/empty.txt\nlogs/ps5-fg-loader-prev.txt\n"
                                       "logs/ps5-fg-loader.txt\nlogs/ps5-worker.txt\nsettings.txt\n");
}
static void test_empty(const char *top) {
    /* an empty logs folder, no settings.txt */
    start_case(top, "empty", 0);
    rp_bundle(HEAD, "");
    size_t zl = 0;
    char *t = zip_report(&zl);
    CHECK(t && strstr(t, "switches on: none\n") && strstr(t, "your XML patch files: none\n") &&
              strstr(t, "settings.txt: not there") && strstr(t, "ps5-fg-loader-prev.txt (the loader log of the session before): not there"),
          "empty: report.txt says what is missing");
    free(t);
    CHECK(strstr(g_out, "written - 1 file(s)") != NULL, "empty: the log line: %s", g_out);
    put_text(in(g_case, "expect.txt"), "report.txt\n");
    /* no logs folder at all */
    start_case(top, "nologs", 1);
    put_bytes(in(g_fg, "settings.txt"), "mvfg\n", 5);
    rp_bundle(HEAD, " mvfg");
    CHECK(strstr(g_out, "written - 2 file(s)") != NULL, "no logs folder: the log line: %s", g_out);
    put_text(in(g_case, "expect.txt"), "report.txt\nsettings.txt\n");
}
static void test_many(const char *top) {
    /* more logs than the bundle holds: 70, older to newer by number - the 62 newest go in */
    start_case(top, "many", 0);
    put_bytes(in(g_fg, "settings.txt"), "mvfg\n", 5);
    const time_t t0 = time(NULL) - 100000;
    for (int i = 0; i < 70; i++) {
        char name[32];
        snprintf(name, sizeof(name), "log-%02d.txt", i);
        put_size(in(g_logs, name), 100 + (size_t)i, (unsigned)i);
        set_mtime(in(g_logs, name), t0 + i * 60);
    }
    rp_bundle(HEAD, " mvfg");
    size_t zl = 0;
    char *t = zip_report(&zl);
    CHECK(t && strstr(t, "  log-07.txt, 107 bytes: the bundle holds 64 files") && !strstr(t, "  log-08.txt, 108 bytes"),
          "many: the 8 oldest are named as left out");
    free(t);
    CHECK(strstr(g_out, "written - 64 file(s)") != NULL, "many: 64 files: %s", g_out);
    FILE *f = fopen(in(g_case, "expect.txt"), "wb");
    fprintf(f, "report.txt\n");
    for (int i = 8; i < 70; i++)
        fprintf(f, "logs/log-%02d.txt\n", i);
    fprintf(f, "settings.txt\n");
    fclose(f);
}
static void test_total(const char *top) {
    /* more bytes than the bundle holds: nine logs of 2 MiB - the newest seven fit under 16 MiB */
    start_case(top, "total", 0);
    const time_t t0 = time(NULL) - 100000;
    for (int i = 0; i < 9; i++) {
        char name[32];
        snprintf(name, sizeof(name), "two-mib-%d.txt", i);
        put_size(in(g_logs, name), 2u << 20, (unsigned)i);
        set_mtime(in(g_logs, name), t0 + i * 60);
    }
    rp_bundle(HEAD, "");
    size_t zl = 0;
    char *t = zip_report(&zl);
    CHECK(t && strstr(t, "  two-mib-1.txt, 2097152 bytes: the bundle holds 16 MiB"), "total: the oldest are named as left out");
    free(t);
    CHECK(zl > (14u << 20) && zl <= (16u << 20), "total: the zip is %lu bytes, at most 16 MiB", (unsigned long)zl);
    FILE *f = fopen(in(g_case, "expect.txt"), "wb");
    fprintf(f, "report.txt\n");
    for (int i = 2; i < 9; i++)
        fprintf(f, "logs/two-mib-%d.txt\n", i);
    fclose(f);
}
static void test_cannot_write(const char *top) {
    /* the bundle's folder cannot be made (a file is in its place): one line in the log, nothing else */
    start_case(top, "blocked", 0);
    rmdir(g_fg);
    put_bytes(g_fg, "a file where the folder should be", 33);
    put_bytes(in(g_logs, "a.txt"), "a\n", 2);
    rp_bundle(HEAD, "");
    CHECK(strstr(g_out, "report: could not make") != NULL, "blocked: said in the log: %s", g_out);
    unlink(g_fg);
    rmdir(g_case); /* not a case for the runner: no zip (the folder is not empty, so this only removes it if it is) */
    unlink(in(g_logs, "a.txt"));
    rmdir(g_logs);
    rmdir(g_case);
}
static void test_crc(void) {
    /* the standard check value of CRC-32 */
    CHECK(rp_crc32((const uint8_t *)"123456789", 9) == 0xcbf43926u, "crc32(\"123456789\") = %08x", rp_crc32((const uint8_t *)"123456789", 9));
    CHECK(rp_crc32((const uint8_t *)"", 0) == 0, "crc32 of nothing");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: report_test <an empty folder>\n");
        return 2;
    }
    test_crc();
    test_basic(argv[1]);
    test_empty(argv[1]);
    test_many(argv[1]);
    test_total(argv[1]);
    test_cannot_write(argv[1]);
    printf("%s (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
