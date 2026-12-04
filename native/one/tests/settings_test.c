/* Host test of the settings file (settings.inc): a temporary folder stands in for /data, and each case is what a
 * person, the in-game menu or a stray file would leave there.
 *   bash native/one/tests/run_settings_test.sh */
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
#include <unistd.h>

/* what ps5fg.c gives settings.inc */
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
/* what profiles.inc gives settings.inc */
static int fg_edit_applied = 0;
static int g_auto_dropped = 0;
static void fg_auto_request_drop(const char *why) {
    (void)why;
    g_auto_dropped++;
}
static char g_top[64], g_root[128], g_dir[96], g_xml[96];
#define ST_ROOT g_root
#define ST_DIR g_dir
#define ST_XML_LIST g_xml
#include "../settings.inc"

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
static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    fputs(text, f);
    fclose(f);
}
/* paths in the stand-in /data/ps5-fg/switches: sw("mvfg") = <root>/mvfg */
static const char *sw(const char *name) {
    static char p[4][400];
    static int k;
    k = (k + 1) % 4;
    snprintf(p[k], sizeof(p[k]), "%s/%s", g_root, name);
    return p[k];
}
static const char *in_dir(const char *name) {
    static char p[400];
    snprintf(p, sizeof(p), "%s/%s", g_dir, name);
    return p;
}
static int there(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}
static int is_dir(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
/* the payload's two steps, as ps5fg.c runs them */
static void launch(void) {
    g_out[0] = 0;
    (void)st_apply_edit("test");
    st_write(1);
}
/* is this exact line (up to its note) in settings.txt? "mvfg" = on, "#mvfg" = off */
static int listed(const char *first) {
    size_t len = 0;
    char *b = slurp(in_dir("settings.txt"), &len);
    if (!b)
        return 0;
    int found = 0;
    const size_t fl = strlen(first);
    for (char *p = b; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (!strncmp(p, first, fl) && (p[fl] == ' ' || p[fl] == '\n')) {
            found = 1;
            break;
        }
    free(b);
    return found;
}
/* the person's edit: one line of settings.txt replaced by another */
static void edit(const char *from, const char *to) {
    size_t len = 0;
    char *b = slurp(in_dir("settings.txt"), &len);
    CHECK(b != NULL, "no settings.txt to edit");
    if (!b)
        return;
    const size_t fl = strlen(from);
    char *at = NULL;
    for (char *p = b; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (!strncmp(p, from, fl) && (p[fl] == ' ' || p[fl] == '\n')) {
            at = p;
            break;
        }
    CHECK(at != NULL, "no line \"%s\" to edit", from);
    if (at) {
        FILE *f = fopen(in_dir("settings.txt"), "wb");
        fwrite(b, 1, (size_t)(at - b), f);
        fputs(to, f);
        fputs(at + fl, f);
        fclose(f);
    }
    free(b);
}
static int same_files(const char *a, const char *b) {
    size_t la = 0, lb = 0;
    char pa[400];
    snprintf(pa, sizeof(pa), "%s", a);
    char *x = slurp(pa, &la), *y = slurp(b, &lb);
    const int same = x && y && la == lb && memcmp(x, y, la) == 0;
    free(x);
    free(y);
    return same;
}

static void test_first_run(void) {
    /* a console as testers have them: switches as folders (the menu, the PC tools) and as empty files (FTP), logs,
     * lock files, the launcher's markers and the data folders next to them */
    mkdir(sw("mvfg"), 0777);
    put(sw("patch-noblur"), "");
    put(sw("loader.txt"), "a log\n");
    put(sw("armed.pid"), "123 456\n");
    put(sw("autoarm"), "");
    put(sw("guard"), "");
    mkdir(sw("presets"), 0777);
    mkdir(sw("patches"), 0777);
    char p[500];
    snprintf(p, sizeof(p), "%s/mine.xml", sw("patches"));
    put(p, "<Patch/>\n");
    launch();
    CHECK(there(in_dir("settings.txt")) && same_files(in_dir("settings.txt"), in_dir("settings.applied")),
          "first run: settings.txt and settings.applied written, the same bytes");
    CHECK(listed("mvfg") && listed("patch-noblur"), "first run: what is on is listed as on");
    CHECK(listed("#lsfg") && listed("#patch-fps-40") && listed("#testpad"), "first run: known switches listed as off");
    CHECK(!listed("loader.txt") && !listed("armed.pid") && !listed("autoarm") && !listed("guard") && !listed("presets") &&
              !listed("patches") && !listed("#patches"),
          "first run: logs, locks, markers and data folders are not switches");
    size_t len = 0;
    char *b = slurp(in_dir("settings.txt"), &len);
    CHECK(b && strstr(b, "\n## Mode and generator\n") && strstr(b, "\n## Game patches\n") && strstr(b, "\n## Diagnostics\n"),
          "first run: the groups have headings");
    CHECK(b && strstr(b, "## Generator: LSFG") && strstr(b, "## Motion blur off"), "first run: notes after the names");
    CHECK(b && !strstr(b, "\n## Other\n"), "first run: no Other group without unknown switches");
    free(b);
    CHECK(strstr(g_out, "settings.txt written - 2 switch(es) on") != NULL, "first run: the log line: %s", g_out);
    CHECK(there(sw("autoarm")) && there(sw("guard")) && there(p), "first run: nothing else was touched");
}
static void test_edit(void) {
    edit("#lsfg", "lsfg");
    edit("mvfg", "#mvfg");
    fg_edit_applied = 0, g_auto_dropped = 0;
    launch();
    CHECK(fg_edit_applied == 1 && g_auto_dropped == 1, "edit: a pending AUTO request is dropped (%d / %d)",
          fg_edit_applied, g_auto_dropped);
    CHECK(is_dir(sw("lsfg")), "edit: lsfg turned on, as a folder (what the menu and the PC tools make)");
    CHECK(!there(sw("mvfg")), "edit: mvfg turned off");
    CHECK(there(sw("patch-noblur")), "edit: a switch not edited stays");
    CHECK(strstr(g_out, "turned on: lsfg; turned off: mvfg") != NULL, "edit: said in the log: %s", g_out);
    CHECK(listed("lsfg") && listed("#mvfg"), "edit: the file shows the new state");
    CHECK(same_files(in_dir("settings.txt"), in_dir("settings.applied")), "edit: applied copy in step");
}
static void test_menu_change(void) {
    /* the in-game menu during play: one on, one off; the file is not touched */
    mkdir(sw("stats"), 0777);
    rmdir(sw("lsfg"));
    launch();
    CHECK(there(sw("stats")) && !there(sw("lsfg")), "menu: an unchanged file applies nothing");
    CHECK(listed("stats") && listed("#lsfg"), "menu: its changes are in the file at the next start");
    CHECK(strstr(g_out, "edited") == NULL, "menu: no edit reported: %s", g_out);
    /* both at once: the menu turned antilag on after the file was written (it still says #antilag), then the person
     * edited another line - the person's line is applied, the menu's switch is not undone */
    mkdir(sw("antilag"), 0777);
    edit("#fsr3", "fsr3");
    launch();
    CHECK(there(sw("fsr3")), "menu + edit: the edited line is applied");
    CHECK(there(sw("antilag")), "menu + edit: a line the person did not change does not undo the menu");
    CHECK(listed("antilag") && listed("fsr3"), "menu + edit: both in the file");
}
static void test_kinds(void) {
    /* off: an empty folder and an empty file go; a file with content and a folder with files stay */
    mkdir(sw("gens0"), 0777);
    put(sw("gens1"), "");
    put(sw("x2"), "content");
    mkdir(sw("hidegens"), 0777);
    char p[500];
    snprintf(p, sizeof(p), "%s/keep.bin", sw("hidegens"));
    put(p, "x");
    launch();
    CHECK(listed("gens0") && listed("gens1") && listed("x2") && listed("hidegens"),
          "kinds: a known switch is on however it was made");
    edit("gens0", "#gens0");
    edit("gens1", "#gens1");
    edit("x2", "#x2");
    edit("hidegens", "#hidegens");
    launch();
    CHECK(!there(sw("gens0")), "kinds: an empty folder is removed");
    CHECK(!there(sw("gens1")), "kinds: an empty file is removed");
    CHECK(there(sw("x2")), "kinds: a file with content is left alone");
    CHECK(there(sw("hidegens")) && there(p), "kinds: a folder with files in it is left alone");
    CHECK(strstr(g_out, "a file with content") && strstr(g_out, "a folder with files in it"), "kinds: said why: %s", g_out);
    CHECK(listed("x2") && listed("hidegens"), "kinds: what could not be removed is still shown as on");
    unlink(p);
    rmdir(sw("hidegens"));
    unlink(sw("x2"));
    launch();
}
static void test_crlf_bom(void) {
    mkdir(sw("stats"), 0777);
    launch();
    put(in_dir("settings.txt"), "\xef\xbb\xbfgens1  \r\n#stats\t\r\n## a note of mine\r\n\r\n   quiet   ## with a note\r\n# just a remark\r\n");
    launch();
    CHECK(there(sw("gens1")) && there(sw("quiet")), "CRLF + BOM: the first line and an indented line are read");
    CHECK(!there(sw("stats")), "CRLF + BOM: #name with a trailing tab is read");
    CHECK(strstr(g_out, "ignored") == NULL, "CRLF + BOM: notes and remarks are not bad lines: %s", g_out);
    /* an editor that only changed the line ends: nothing to apply, and the menu's change since stays */
    size_t len = 0;
    char *b = slurp(in_dir("settings.txt"), &len);
    FILE *f = fopen(in_dir("settings.txt"), "wb");
    for (size_t i = 0; i < len; i++) {
        if (b[i] == '\n')
            fputc('\r', f);
        fputc(b[i], f);
    }
    fclose(f);
    free(b);
    rmdir(sw("gens1")); /* the menu */
    launch();
    CHECK(!there(sw("gens1")) && there(sw("quiet")), "CRLF resave: changes nothing");
    rmdir(sw("quiet"));
}
static void test_bad_names(void) {
    char longname[60];
    memset(longname, 'a', 49);
    longname[49] = 0;
    char text[600];
    snprintf(text, sizeof(text), "../x\na/b\n%s\nUPPER\n#../y\nna me\npatches\n#patches\n#presets\nloader.txt\n#armed.pid\nautoarm\n"
                                 "#guard\n..\nnohudextra\n", longname);
    launch();
    put(in_dir("settings.txt"), text);
    launch();
    char p[500];
    snprintf(p, sizeof(p), "%s/x", g_top);
    CHECK(!there(p), "bad names: nothing made above the folder");
    snprintf(p, sizeof(p), "%s/x", g_root);
    /* (sw("..") is the folder above the switches folder now: "nothing made above the folder" covers "..") */
    CHECK(!there(p) && !there(sw("a")) && !there(sw(longname)) && !there(sw("UPPER")) && !there(sw("na")),
          "bad names: nothing made for them");
    snprintf(p, sizeof(p), "%s/x", g_dir);
    CHECK(!there(p), "bad names: nothing made in the folder above the switches");
    CHECK(there(sw("armed.pid")) && there(sw("guard")) && there(sw("autoarm")) && is_dir(sw("presets")),
          "bad names: locks, markers and data folders are not removed");
    snprintf(p, sizeof(p), "%s/mine.xml", sw("patches"));
    CHECK(there(p), "bad names: a patches folder and its files untouched");
    CHECK(there(sw("nohudextra")), "bad names: the good line among them is applied");
    const char *first = strstr(g_out, "ignored");
    CHECK(first && !strstr(first + 1, "ignored"), "bad names: said once: %s", g_out);
    CHECK(strstr(g_out, "14 line(s)") != NULL, "bad names: all 14 counted: %s", g_out);
    rmdir(sw("nohudextra"));
}
static void test_other(void) {
    /* a switch this build does not know (a newer module's): shown under Other, and it can be turned off; a folder with
     * files in it that is no switch is nobody's to list or remove */
    mkdir(sw("newthing"), 0777);
    mkdir(sw("mydata"), 0777);
    mkdir(sw("xml-0badf00d"), 0777);
    mkdir(sw("profile-s31"), 0777);
    char p[500];
    snprintf(p, sizeof(p), "%s/file", sw("mydata"));
    put(p, "x");
    put(g_xml, "# your XML patches as found at the last launch\n"
               "1234abcd\toff\tps5-fg-patches/mine.xml\tMy patch\tnote\t\n"
               "5678abcd\tna\tps5-fg-patches/mine.xml\tNot for this build\tnote\twhy\n");
    launch();
    size_t len = 0;
    char *b = slurp(in_dir("settings.txt"), &len);
    const char *other = b ? strstr(b, "\n## Other\n") : NULL;
    CHECK(other && strstr(other, "\nnewthing\n"), "other: an unknown switch is listed under Other, on");
    CHECK(b && !strstr(b, "mydata"), "other: a folder with files is not listed");
    CHECK(listed("#xml-1234abcd") && b && strstr(b, "## My patch (ps5-fg-patches/mine.xml)"),
          "other: an XML entry of the list, off, with its name");
    CHECK(!listed("#xml-5678abcd") && !listed("xml-5678abcd"), "other: an XML entry that cannot be applied is not listed");
    CHECK(listed("xml-0badf00d") && listed("profile-s31"), "other: found switches go to their group by name");
    free(b);
    edit("newthing", "#newthing");
    edit("#xml-1234abcd", "xml-1234abcd");
    launch();
    CHECK(!there(sw("newthing")), "other: an unknown switch can be turned off");
    CHECK(there(sw("xml-1234abcd")), "other: an XML entry can be turned on");
    put(in_dir("settings.txt"), "#mydata\n");
    launch();
    CHECK(there(p), "other: a folder with files is never removed");
    unlink(g_xml);
    rmdir(sw("xml-1234abcd"));
    rmdir(sw("xml-0badf00d"));
    rmdir(sw("profile-s31"));
}
static void test_no_applied(void) {
    /* settings.txt copied from another console (no settings.applied): every line of it is applied */
    launch();
    unlink(in_dir("settings.applied"));
    mkdir(sw("stats"), 0777);
    put(in_dir("settings.txt"), "flow75\n#stats\n");
    launch();
    CHECK(there(sw("flow75")) && !there(sw("stats")), "no applied copy: the whole file is applied");
    CHECK(there(in_dir("settings.applied")), "no applied copy: written again");
    rmdir(sw("flow75"));
}
static void test_game_launch(void) {
    /* the payload was started (by the launcher, when the last game closed) and waits; the person edits the file and
     * then launches the game: the edit is applied at the launch, not one launch late */
    launch();
    edit("#gate", "gate");
    g_out[0] = 0;
    st_at_game_launch();
    CHECK(there(sw("gate")) && listed("gate"), "game launch: an edit made while the payload waited is applied");
    CHECK(strstr(g_out, "at the game launch") != NULL, "game launch: said in the log: %s", g_out);
    g_out[0] = 0;
    st_at_game_launch();
    CHECK(g_out[0] == 0, "game launch: nothing edited, nothing said: %s", g_out);
    rmdir(sw("gate"));
}
static void test_round_trip(void) {
    launch();
    size_t l1 = 0, l2 = 0;
    char *a = slurp(in_dir("settings.txt"), &l1);
    launch();
    char *b = slurp(in_dir("settings.txt"), &l2);
    CHECK(a && b && l1 == l2 && memcmp(a, b, l1) == 0, "round trip: a second start writes the same bytes");
    CHECK(strstr(g_out, "edited") == NULL, "round trip: and applies nothing: %s", g_out);
    /* every line we write reads back as what it was written for */
    static struct st_line v[ST_MAX];
    int bad = 0, on = 0;
    const int n = st_parse(b, l2, v, &bad, NULL, 0);
    for (int i = 0; i < n; i++) {
        on += v[i].on;
        const int k = st_find(v[i].name);
        CHECK(k >= 0 && st_list[k].on == v[i].on, "round trip: %s reads back with its state", v[i].name);
    }
    CHECK(bad == 0 && n == st_n, "round trip: %d lines read back, %d written, %d bad", n, st_n, bad);
    char line[2048];
    st_on_line(line, sizeof(line));
    CHECK(strstr(line, " patch-noblur") != NULL, "the one-line list of what is on: %s", line);
    free(a);
    free(b);
    /* the table itself: every name is one the file can hold, none twice */
    int nodesc = 0;
    for (int i = 0; i < st_n; i++) {
        CHECK(st_name_ok(st_list[i].name) && !st_not_switch(st_list[i].name), "table: %s is a good name", st_list[i].name);
        for (int k = 0; k < i; k++)
            CHECK(strcmp(st_list[i].name, st_list[k].name) != 0, "table: %s is listed twice", st_list[i].name);
        nodesc += !st_list[i].desc[0];
    }
    for (size_t i = 0; i < sizeof(ST_KNOWN) / sizeof(ST_KNOWN[0]); i++)
        CHECK(strlen(ST_KNOWN[i].desc) < ST_DESC_MAX, "table: the note of %s is cut short", ST_KNOWN[i].name);
    printf("switches listed: %d (%d on, %d without a note)\n", st_n, on, nodesc);
}

int main(void) {
    snprintf(g_top, sizeof(g_top), "/tmp/ps5fg-settings-XXXXXX");
    if (!mkdtemp(g_top)) {
        printf("FAIL: no temporary folder\n");
        return 1;
    }
    char data[80];
    snprintf(data, sizeof(data), "%s/data", g_top);
    snprintf(g_dir, sizeof(g_dir), "%s/ps5-fg", data);
    snprintf(g_root, sizeof(g_root), "%s/switches", g_dir);
    snprintf(g_xml, sizeof(g_xml), "%s/xml-list.txt", g_top);
    mkdir(data, 0777);
    mkdir(g_dir, 0777);
    mkdir(g_root, 0777);
    test_first_run();
    test_edit();
    test_menu_change();
    test_kinds();
    test_crlf_bom();
    test_bad_names();
    test_other();
    test_no_applied();
    test_game_launch();
    test_round_trip();
    char cmd[400];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_top);
    if (system(cmd) != 0)
        printf("note: could not remove %s\n", g_top);
    printf("%s (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
