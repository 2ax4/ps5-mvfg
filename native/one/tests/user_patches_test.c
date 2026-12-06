/* Host test of the players' XML patches: the parser (xml_patches.h) on patches/PPSA38500.xml and on edge cases, then
 * the payload's load / check / apply / list (user_patches.inc) on fake game memory, with temporary files for /data.
 *   bash native/one/tests/run_user_patches_test.sh */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* what ps5fg.c gives user_patches.inc */
#define TITLE_ID "PPSA38500"
#define VA_EBOOT_END 0xe7c8000u
#define VA_APPLY_SLOT (0xa34c4e0u + 13u * 8u)
#define VA_APPLY_SLOT_PSSR (0xa34c440u + 13u * 8u)
#define GP_BASE 0x400000u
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
static uint8_t *g_mem; /* the fake eboot image: VA 0 .. VA_EBOOT_END */
static int rd(pid_t pid, uintptr_t addr, void *dst, size_t n) {
    (void)pid;
    const uintptr_t b = (uintptr_t)g_mem;
    if (addr < b || addr + n > b + VA_EBOOT_END)
        return -1;
    memcpy(dst, (const void *)addr, n);
    return 0;
}
/* as ps5fg.c's wr(): at most 64 bytes a call (its read-back buffer) - v0.5 sent longer lines whole and they failed.
 * g_fail_va (an offset into the image) makes the next write that covers it fail once: a write error mid-entry. */
static uintptr_t g_fail_va;
static int wr(pid_t pid, uintptr_t addr, const void *src, size_t n) {
    (void)pid;
    const uintptr_t b = (uintptr_t)g_mem;
    if (n > 64 || addr < b || addr + n > b + VA_EBOOT_END)
        return -1;
    if (g_fail_va && addr <= b + g_fail_va && b + g_fail_va < addr + n) {
        g_fail_va = 0;
        return -1;
    }
    memcpy((void *)addr, src, n);
    return 0;
}

#define UP_HOST_TEST 1
static char g_dir[256], g_psp[300], g_ours[300], g_list[300], g_flag[300], g_allow[300], g_allow_res[300];
#define UP_ALLOW_WEATHER g_allow
#define UP_ALLOW_RES g_allow_res
#define UP_PSP_XML g_psp
#define UP_DIR g_ours
#define UP_LIST g_list
#define UP_FLAG_PREFIX g_flag
#include "../fingerprint.h"
#include "../game_patches.h"
#include "../user_patches.inc"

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

/* ---- the parser ---- */
static void test_repo_xml(const char *path) {
    size_t len = 0;
    char *b = slurp(path, &len);
    CHECK(b != NULL, "cannot read %s", path);
    if (!b)
        return;
    CHECK(xp_title_ok(b, len, "PPSA38500") == 1, "title PPSA38500");
    CHECK(xp_title_ok(b, len, "PPSA99999") == 0, "an unlisted title");
    struct xp_entry e;
    static struct xp_line l;
    size_t pos = 0;
    int n = 0;
    uint32_t ids[32];
    while (xp_next_entry(b, len, &pos, &e) && n < 32) {
        CHECK(strcmp(e.appver, "01.002.001") == 0, "entry %d AppVer %s", n, e.appver);
        CHECK(strcmp(e.appelf, "eboot.bin") == 0, "entry %d AppElf %s", n, e.appelf);
        CHECK(!e.bad && !e.unsupported && e.nlines > 0, "entry %d \"%s\": bad %d unsupported %d lines %d (%s)", n,
              e.name, e.bad, e.unsupported, e.nlines, e.why);
        for (int k = 0; k < n; k++)
            CHECK(ids[k] != e.id, "entries %d and %d share an id", k, n);
        ids[n] = e.id;
        if (n == 0) {
            CHECK(strcmp(e.name, "60 FPS") == 0, "first name \"%s\"", e.name);
            CHECK(e.nlines == 3, "60 FPS lines %d", e.nlines);
            size_t lp = e.body;
            char why[XP_WHY_MAX];
            CHECK(xp_next_line(b, e.body_end, &lp, &l, why, sizeof(why)) == XP_LINE_OK, "line 1");
            CHECK(l.addr == 0x045ec831u && l.len == 8 && l.bytes[0] == 0x90 && l.bytes[7] == 0x90, "line 1 %#x+%u",
                  l.addr, l.len);
            CHECK(xp_next_line(b, e.body_end, &lp, &l, why, sizeof(why)) == XP_LINE_OK, "line 2");
            CHECK(xp_next_line(b, e.body_end, &lp, &l, why, sizeof(why)) == XP_LINE_OK, "line 3");
            CHECK(l.addr == 0x0afab4a0u && l.len == 4 && l.bytes[0] == 0x3e && l.bytes[3] == 0x39, "line 3");
            CHECK(xp_next_line(b, e.body_end, &lp, &l, why, sizeof(why)) == XP_LINE_NONE, "only 3 lines");
        }
        n++;
    }
    CHECK(n == 23, "%d entries in the repo's XML (23 expected: with pssr-35, pssr-50, its jitter and texture bias, both ps5-presets, fx-lifetime, both weather patches, the four Field of view and lightgfx)", n);
    /* every built-in patch is one of the repo XML's entries, line for line (make_xml.py made both) */
    free(b);
    /* lighter shadows: on by default on a base PS5, so combined with everything - it shares no byte with frame
     * generation's own sites (UP_KEEP), the game check's regions, or another built-in patch */
    int lg = -1;
    for (int i = 0; i < GP_COUNT; i++)
        if (strcmp(GP_PATCHES[i].id, "lightgfx") == 0)
            lg = i;
    CHECK(lg >= 0 && GP_PATCHES[lg].nlines == 3, "lightgfx: %d", lg);
    for (uint32_t j = 0; lg >= 0 && j < GP_PATCHES[lg].nlines; j++) {
        const struct gp_line *x = &GP_PATCHES[lg].lines[j];
        const uint32_t va = x->addr - GP_BASE;
        CHECK(va < 0x8f692dcu, "lightgfx line %u (%#x) is not in the game's code", j, x->addr);
        for (size_t k = 0; k < sizeof(UP_KEEP) / sizeof(UP_KEEP[0]); k++)
            CHECK(!up_overlaps(va, x->len, UP_KEEP[k].va, UP_KEEP[k].len), "lightgfx line %u overlaps %s", j,
                  UP_KEEP[k].what);
        for (size_t k = 0; k < sizeof(FP_REGIONS) / sizeof(FP_REGIONS[0]); k++)
            CHECK(!up_overlaps(va, x->len, FP_REGIONS[k].va, FP_REGIONS[k].len), "lightgfx line %u in fingerprint %zu",
                  j, k);
        for (int i = 0; i < GP_COUNT; i++)
            for (uint32_t m = 0; i != lg && m < GP_PATCHES[i].nlines; m++)
                CHECK(!up_overlaps(x->addr, x->len, GP_PATCHES[i].lines[m].addr, GP_PATCHES[i].lines[m].len),
                      "lightgfx line %u overlaps \"%s\"", j, GP_PATCHES[i].name);
    }
    printf("repo XML: %d entries\n", n);
}

static int one_entry(const char *xml, struct xp_entry *e) {
    size_t pos = 0;
    return xp_next_entry(xml, strlen(xml), &pos, e);
}
static int first_line(const char *xml, struct xp_line *l, char *why) {
    struct xp_entry e;
    if (!one_entry(xml, &e))
        return -1;
    size_t lp = e.body;
    return xp_next_line(xml, e.body_end, &lp, l, why, XP_WHY_MAX);
}
static int first_entry_line(const char *xml, struct xp_entry *e, struct xp_line *l, char *why) {
    if (!one_entry(xml, e))
        return -1;
    size_t lp = e->body;
    return xp_entry_line(e, xml, &lp, l, why, XP_WHY_MAX);
}
#define ENTRY(attrs, lines) "<Patch><Metadata " attrs "><PatchList>" lines "</PatchList></Metadata></Patch>"
static void test_edges(void) {
    struct xp_entry e;
    static struct xp_line l;
    char why[XP_WHY_MAX];
    CHECK(one_entry(ENTRY("Name=\"A &amp; B &lt;1&gt; &quot;q&quot; &#65;&#x42; &bogus;\" Note=\"x > y\"",
                          "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"90\"/>"),
                    &e) == 1,
          "entities: parsed");
    CHECK(strcmp(e.name, "A & B <1> \"q\" AB &bogus;") == 0, "entities: \"%s\"", e.name);
    CHECK(strcmp(e.note, "x > y") == 0, "'>' inside a value: \"%s\"", e.note);
    CHECK(e.nlines == 1 && !e.bad, "entities: lines %d bad %d", e.nlines, e.bad);
    CHECK(one_entry("<Patch><Metadata Name=\"empty\" AppVer=\"01.002.001\"/></Patch>", &e) == 1 && e.nlines == 0,
          "self-closed entry");
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"90 9 0 91\"/>"), &l,
                     why) == XP_LINE_OK && l.len == 3 && l.bytes[2] == 0x91,
          "bytes with spaces: len %u", l.len);
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"0x9091\"/>"), &l, why) ==
                  XP_LINE_OK &&
              l.len == 2 && l.bytes[1] == 0x91,
          "bytes with 0x");
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"909\"/>"), &l, why) ==
              XP_LINE_BAD,
          "odd hex");
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"90zz\"/>"), &l, why) ==
              XP_LINE_BAD,
          "non-hex");
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"bytes32\" Address=\"0x500000\" Value=\"0x12345678\"/>"), &l,
                     why) == XP_LINE_OK &&
              l.len == 4 && l.bytes[0] == 0x78 && l.bytes[3] == 0x12,
          "bytes32 little-endian");
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"bytes16\" Address=\"0x500000\" Value=\"-1\"/>"), &l, why) ==
                  XP_LINE_OK &&
              l.len == 2 && l.bytes[0] == 0xff && l.bytes[1] == 0xff,
          "bytes16 -1");
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"bytes64\" Address=\"0x500000\" Value=\"258\"/>"), &l, why) ==
                  XP_LINE_OK &&
              l.len == 8 && l.bytes[0] == 2 && l.bytes[1] == 1 && l.bytes[7] == 0,
          "bytes64 decimal");
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"float32\" Address=\"0x500000\" Value=\"1.5\"/>"), &l, why) ==
                  XP_LINE_OK &&
              l.len == 4 && l.bytes[3] == 0x3f && l.bytes[2] == 0xc0,
          "float32 1.5");
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"float64\" Address=\"0x500000\" Value=\"0.5\"/>"), &l, why) ==
                  XP_LINE_OK &&
              l.len == 8 && l.bytes[7] == 0x3f && l.bytes[6] == 0xe0,
          "float64 0.5");
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"utf8\" Address=\"0x500000\" Value=\"Hi&amp;\"/>"), &l, why) ==
                  XP_LINE_OK &&
              l.len == 3 && l.bytes[2] == '&',
          "utf8");
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"mask\" Address=\"0x500000\" Value=\"90\"/>"), &l, why) ==
                  XP_LINE_UNSUPPORTED &&
              strstr(why, "mask"),
          "mask unsupported: %s", why);
    CHECK(first_line(ENTRY("Name=\"s\"", "<Line Type=\"bytes\" Value=\"90\"/>"), &l, why) == XP_LINE_BAD,
          "no address");
    CHECK(one_entry(ENTRY("Name=\"m\"", "<Line Type=\"mask\" Address=\"0x500000\" Value=\"90\"/>"
                                        "<Line Type=\"bytes\" Address=\"0x500010\" Value=\"90\"/>"),
                    &e) == 1 &&
              e.unsupported == 1 && e.nlines == 2,
          "an entry with one unsupported line");
    struct xp_entry a, c;
    one_entry(ENTRY("Name=\"x\" Note=\"one\"", "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"90\"/>"), &a);
    one_entry(ENTRY("Name=\"x\" Note=\"two\"", "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"90\"/>"), &c);
    CHECK(a.id == c.id, "the note does not change the id");
    one_entry(ENTRY("Name=\"x\"", "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"91\"/>"), &c);
    CHECK(a.id != c.id, "a changed value changes the id");
    /* ImageBase (PS Patch System files that give addresses relative to 0): moved to the usual base 0x400000 */
    CHECK(first_entry_line(ENTRY("Name=\"ib\" ImageBase=\"0x00000000\"",
                                 "<Line Type=\"bytes\" Address=\"0x00a724cd\" Value=\"90\"/>"),
                           &e, &l, why) == XP_LINE_OK &&
              e.imagebase == 0 && l.addr == 0x00e724cdu && !e.bad,
          "ImageBase 0: %#x (imagebase %#x)", l.addr, e.imagebase);
    CHECK(first_line(ENTRY("Name=\"ib\" ImageBase=\"0x00000000\"",
                           "<Line Type=\"bytes\" Address=\"0x00a724cd\" Value=\"90\"/>"),
                     &l, why) == XP_LINE_OK &&
              l.addr == 0x00a724cdu,
          "xp_next_line still gives the address as written");
    one_entry(ENTRY("Name=\"ib\" ImageBase=\"0x0\"", "<Line Type=\"bytes\" Address=\"0x00a724cd\" Value=\"90\"/>"), &a);
    one_entry(ENTRY("Name=\"ib\"", "<Line Type=\"bytes\" Address=\"0x00e724cd\" Value=\"90\"/>"), &c);
    CHECK(a.id == c.id, "the same patch with ImageBase 0 has the id of the one at the usual base");
    one_entry(ENTRY("Name=\"x\" ImageBase=\"0x400000\"", "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"90\"/>"),
              &c);
    one_entry(ENTRY("Name=\"x\"", "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"90\"/>"), &a);
    CHECK(a.id == c.id && c.imagebase == XP_BASE && a.imagebase == XP_BASE,
          "ImageBase 0x400000 is the same as none (ids %08x %08x)", a.id, c.id);
    CHECK(first_entry_line(ENTRY("Name=\"ib\" ImageBase=\"0x800000\"",
                                 "<Line Type=\"bytes\" Address=\"0x00500000\" Value=\"90\"/>"),
                           &e, &l, why) == XP_LINE_BAD &&
              strstr(why, "below its ImageBase") && e.bad,
          "an address below its ImageBase: %s", why);
    CHECK(first_entry_line(ENTRY("Name=\"ib\" ImageBase=\"0x0\"",
                                 "<Line Type=\"bytes\" Address=\"0xfffff000\" Value=\"90\"/>"),
                           &e, &l, why) == XP_LINE_BAD &&
              e.bad,
          "an address moved past 4 GiB");
    CHECK(one_entry(ENTRY("Name=\"ib\" ImageBase=\"zz\"", "<Line Type=\"bytes\" Address=\"0x500000\" Value=\"90\"/>"),
                    &e) == 1 &&
              e.bad && strstr(e.why, "ImageBase"),
          "ImageBase that is not a number: %s", e.why);
    CHECK(one_entry("<Patch><Metadata Name=\"u\"><PatchList><Line Type=\"bytes\" Address=\"0x500000\" Value=\"90\"/>",
                    &e) == 1 &&
              e.bad,
          "no </Metadata>");
    printf("edge cases done\n");
}

/* ---- the payload's load / check / apply / list ---- */
static struct up_ent *find(const char *name) {
    for (int k = 0; k < up_n; k++)
        if (strcmp(up_ents[k].e.name, name) == 0)
            return &up_ents[k];
    return NULL;
}
static void switch_on(const char *name) {
    struct up_ent *u = find(name);
    CHECK(u != NULL, "no entry \"%s\"", name);
    if (!u)
        return;
    char p[400];
    snprintf(p, sizeof(p), "%s%08x", g_flag, u->e.id);
    mkdir(p, 0777);
}
static int gp_index(const char *id) {
    for (int i = 0; i < GP_COUNT; i++)
        if (strcmp(GP_PATCHES[i].id, id) == 0)
            return i;
    return -1;
}

static void test_apply(const char *repo_xml) {
    snprintf(g_dir, sizeof(g_dir), "/tmp/up-test-XXXXXX");
    if (!mkdtemp(g_dir)) {
        CHECK(0, "mkdtemp");
        return;
    }
    snprintf(g_psp, sizeof(g_psp), "%s/PPSA38500.xml", g_dir);
    snprintf(g_ours, sizeof(g_ours), "%s/patches", g_dir);
    snprintf(g_list, sizeof(g_list), "%s/list.txt", g_dir);
    snprintf(g_flag, sizeof(g_flag), "%s/xml-", g_dir);
    snprintf(g_allow, sizeof(g_allow), "%s/allow-weather-fix", g_dir);
    snprintf(g_allow_res, sizeof(g_allow_res), "%s/allow-res-patches", g_dir);
    mkdir(g_ours, 0777);
    size_t len;
    char *x = slurp(repo_xml, &len);
    put(g_psp, x);
    free(x);
    const int nb = gp_index("noblur");
    char blur[160];
    snprintf(blur, sizeof(blur), "<Line Type=\"bytes\" Address=\"%#x\" Value=\"ffff\"/>", GP_PATCHES[nb].lines[0].addr);
    char blur0[160]; /* the same line at ImageBase 0 */
    snprintf(blur0, sizeof(blur0), "<Line Type=\"bytes\" Address=\"%#x\" Value=\"ffff\"/>",
             GP_PATCHES[nb].lines[0].addr - GP_BASE);
    char cave[160];
    snprintf(cave, sizeof(cave), "<Line Type=\"bytes\" Address=\"%#x\" Value=\"cc\"/>", FP_CAVE_VA + GP_BASE + 0x10);
    /* long lines (v0.5.1): a 200-byte code line plus a jump, and an entry whose 100-byte line fails mid-write */
    char hex200[401], hex100[201];
    for (int i = 0; i < 200; i++)
        snprintf(hex200 + 2 * i, 3, "%02x", (i * 7 + 1) & 0xff);
    for (int i = 0; i < 100; i++)
        snprintf(hex100 + 2 * i, 3, "%02x", 0xc0 | (i & 0x3f));
    char longs[1200];
    snprintf(longs, sizeof(longs),
             "<Metadata Name=\"Long\" AppVer=\"01.002.001\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x00800000\" Value=\"%s\"/>"
             "<Line Type=\"bytes\" Address=\"0x00800400\" Value=\"e9\"/></PatchList></Metadata>\n"
             "<Metadata Name=\"Fails\" AppVer=\"01.002.001\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x00900000\" Value=\"aa\"/>"
             "<Line Type=\"bytes\" Address=\"0x00900100\" Value=\"%s\"/></PatchList></Metadata>\n",
             hex200, hex100);
    char a[8192];
    snprintf(a, sizeof(a),
             "<Patch><TitleID><ID>PPSA38500</ID></TitleID>\n"
             "<Metadata Name=\"Good\" AppVer=\"01.002.001\" AppElf=\"eboot.bin\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x00500000\" Value=\"11223344\"/></PatchList></Metadata>\n"
             "<Metadata Name=\"Cave\" AppVer=\"01.002.001\"><PatchList>%s</PatchList></Metadata>\n"
             "<Metadata Name=\"Blur clash\" AppVer=\"01.002.001\"><PatchList>%s</PatchList></Metadata>\n"
             "<Metadata Name=\"Overlap good\" AppVer=\"01.002.001\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x00500002\" Value=\"aabb\"/></PatchList></Metadata>\n"
             "<Metadata Name=\"Old version\" AppVer=\"01.000.000\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x00700000\" Value=\"55\"/></PatchList></Metadata>\n"
             "<Metadata Name=\"Mask\" AppVer=\"01.002.001\"><PatchList>"
             "<Line Type=\"mask\" Address=\"0x00700000\" Value=\"55\"/></PatchList></Metadata>\n"
             "<Metadata Name=\"Outside\" AppVer=\"01.002.001\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x20000000\" Value=\"55\"/></PatchList></Metadata>\n"
             "<Metadata Name=\"Noop\" AppVer=\"01.002.001\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x00600000\" Value=\"00000000\"/></PatchList></Metadata>\n"
             "<Metadata Name=\"60 FPS\" Note=\"the same as the PS Patch System's\" AppVer=\"01.002.001\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x045ec831\" Value=\"9090909090909090\" />"
             "<Line Type=\"bytes\" Address=\"0x04373ef3\" Value=\"9090909090909090\" />"
             "<Line Type=\"bytes\" Address=\"0x0afab4a0\" Value=\"3ec3ae39\" /></PatchList></Metadata>\n"
             /* ImageBase 0 (addresses relative to 0): written 0x400000 higher than written, and checked there */
             "<Metadata Name=\"Base zero\" AppVer=\"01.002.001\" ImageBase=\"0x00000000\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x00a80000\" Value=\"77\"/></PatchList></Metadata>\n"
             "<Metadata Name=\"Base zero blur\" AppVer=\"01.002.001\" ImageBase=\"0x0\"><PatchList>%s</PatchList></Metadata>\n"
             "<Metadata Name=\"Other elf\" AppVer=\"01.002.001\" AppElf=\"libfoo.prx\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x00700000\" Value=\"55\"/></PatchList></Metadata>\n"
             "%s"
             /* v0.6 TEST 3: a Weather fix (its code in the padding, its hook at 0x0191bf25) */
             "<Metadata Name=\"Weather\" AppVer=\"01.002.001\"><PatchList>"
             "<Line Type=\"bytes\" Address=\"0x0936a400\" Value=\"803d49c9820400\"/>"
             "<Line Type=\"bytes\" Address=\"0x0191bf25\" Value=\"e9d6e4a407cccc\"/></PatchList></Metadata>\n"
             "</Patch>\n",
             cave, blur, blur0, longs);
    char p[400];
    snprintf(p, sizeof(p), "%s/a.xml", g_ours);
    put(p, a);
    snprintf(p, sizeof(p), "%s/other-game.xml", g_ours);
    put(p, "<Patch><TitleID><ID>PPSA00001</ID></TitleID><Metadata Name=\"Not ours\"><PatchList>"
           "<Line Type=\"bytes\" Address=\"0x00500000\" Value=\"99\"/></PatchList></Metadata></Patch>");

    up_load();
    CHECK(up_nfiles == 2, "files read %d (the other game's is skipped)", up_nfiles);
    CHECK(up_n == 23 + 14, "entries %d (23 + 14: the duplicate once, Weather and the two ImageBase 0 included)", up_n);
    /* V0.10 TEST 2: the repo's own Story Mode Weather Fix entry hooks 0x0191bf25 too - on this page it points to the
     * built-in row like any XML Weather fix */
    CHECK(find("Story Mode Weather Fix") && find("Story Mode Weather Fix")->state == UP_NA &&
              strcmp(find("Story Mode Weather Fix")->why, UP_CRASH_WHY) == 0,
          "Story Mode Weather Fix (repo XML): unavailable here, the built-in row named (%d \"%s\")",
          find("Story Mode Weather Fix") ? find("Story Mode Weather Fix")->state : -1,
          find("Story Mode Weather Fix") ? find("Story Mode Weather Fix")->why : "");
    /* v0.6 TEST 3: the Weather fix (its hook at 0x0191bf25) is unavailable by default, with the reason */
    CHECK(find("Weather") && find("Weather")->state == UP_NA && strcmp(find("Weather")->why, UP_CRASH_WHY) == 0,
          "Weather: unavailable by default (%d \"%s\")", find("Weather") ? find("Weather")->state : -1,
          find("Weather") ? find("Weather")->why : "");
    CHECK(find("Not ours") == NULL, "another game's entry listed");
    CHECK(find("Old version") && find("Old version")->state == UP_NA, "old version is unavailable");
    CHECK(find("Mask") && find("Mask")->state == UP_NA && strstr(find("Mask")->why, "not supported"), "mask");
    CHECK(find("Other elf") && find("Other elf")->state == UP_NA, "another elf is unavailable");
    CHECK(up_want == 0, "nothing switched on yet");
    const char *on[] = {"Good", "Cave", "Blur clash", "Overlap good", "Old version", "Mask", "Outside", "Noop", "60 FPS",
                        "Long", "Fails", "Weather", "Base zero", "Base zero blur"};
    for (size_t i = 0; i < sizeof(on) / sizeof(on[0]); i++)
        switch_on(on[i]);
    up_load();
    CHECK(up_want == 10, "switched on and usable: %d (10 expected: \"60 FPS\" is a frame-rate entry)", up_want);
    /* the allow switch makes the Weather fix usable again (it is switched on above), and gone again without it */
    mkdir(g_allow, 0777);
    up_load();
    CHECK(find("Weather") && find("Weather")->state == UP_WANT && up_want == 11, "Weather: usable with the allow switch (%d, want %d)",
          find("Weather") ? find("Weather")->state : -1, up_want);
    rmdir(g_allow);
    up_load();
    CHECK(find("Weather") && find("Weather")->state == UP_NA && up_want == 10, "Weather: unavailable again (want %d)", up_want);
    /* V0.9 TEST 7: entries that set the frame rate, the output size or the render share are unavailable - the mod sets
     * these (the PS Patch System file here is the repo's XML: its frame-rate and PSSR scale entries are such entries) */
    static const char *const RES[] = {"60 FPS", "Full refresh (60 Hz: 60 cap, 120 Hz: uncapped)", "Locked 40 FPS (120 Hz)",
                                      "PSSR scale 35 % (1344x756 at 4K)", "PSSR scale 50 % (1920x1080 at 4K)"};
    for (size_t i = 0; i < sizeof(RES) / sizeof(RES[0]); i++) {
        const struct up_ent *r = find(RES[i]);
        CHECK(r && r->state == UP_NA && strcmp(r->why, UP_RES_WHY) == 0, "%s: unavailable (%d \"%s\")", RES[i],
              r ? r->state : -1, r ? r->why : "");
    }
    static const char *const NOT_RES[] = {"Motion blur off (cleaner generated frames)", "PSSR off (frame generation on backports that keep PSSR)",
                                          "PSSR jitter 128 phases (for PSSR 35 %)", "PS5 preset on PS5 Pro with TAA", "Good"};
    for (size_t i = 0; i < sizeof(NOT_RES) / sizeof(NOT_RES[0]); i++) {
        const struct up_ent *r = find(NOT_RES[i]);
        CHECK(r && strcmp(r->why, UP_RES_WHY) != 0, "%s: not a resolution / frame-rate entry (%d \"%s\")", NOT_RES[i],
              r ? r->state : -1, r ? r->why : "");
    }
    /* so no player entry writes the game's frame step, and "40 LOCK" goes on by itself with 120 Hz FORCED (patches.inc) */
    CHECK(up_wants_site(0x0afab4a0u, 4) == 0, "the frame step is not written by a player entry (no allow switch)");
    /* the allow switch makes them usable again; it stays for the rest of this test (the apply checks write "60 FPS") */
    mkdir(g_allow_res, 0777);
    up_load();
    CHECK(find("60 FPS") && find("60 FPS")->state == UP_WANT && up_want == 11, "60 FPS: usable with the allow switch (%d, want %d)",
          find("60 FPS") ? find("60 FPS")->state : -1, up_want);
    /* 0.6: a switched-on frame-rate entry ("60 FPS" writes the game's frame step) keeps "40 LOCK" from going on by
     * itself with 120 Hz FORCED (patches.inc) */
    CHECK(up_wants_site(0x0afab4a0u, 4) == 1, "the frame step is written by a switched-on entry");
    CHECK(up_wants_site(0x0afab4a4u, 4) == 0, "nothing switched on writes just past the frame step");

    g_mem = mmap(NULL, VA_EBOOT_END, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(g_mem != MAP_FAILED, "mmap");
    if (g_mem == MAP_FAILED)
        return;
    const uintptr_t base = (uintptr_t)g_mem;
    int want[GP_COUNT] = {0};
    want[nb] = 1; /* motion blur off is on at this launch */
    g_fail_va = 0x500100 + 70; /* "Fails": its 100-byte line's second piece cannot be written (once) */
    up_apply(1, base, want);
    struct up_ent *u;
    u = find("Good");
    CHECK(u->state == UP_APPLIED && memcmp(g_mem + 0x100000, "\x11\x22\x33\x44", 4) == 0, "Good: state %d", u->state);
    /* v0.6: the text padding is open to the players' entries - frame generation's own code goes around them (cave.inc) */
    u = find("Cave");
    CHECK(u->state == UP_APPLIED && g_mem[FP_CAVE_VA + 0x10] == 0xcc, "Cave: %d %s", u->state, u->why);
    { /* and its line is among the ranges frame generation keeps clear of (up_written_ranges, cave.inc) */
        uint32_t va[64], len[64];
        const int n = up_written_ranges(va, len, 64, 0x8f69300u, 0x8f6c000u); /* cave_layout.h's CL_LO / CL_HI */
        int seen = 0, outside = 0;
        for (int i = 0; i < n; i++) {
            seen |= va[i] == FP_CAVE_VA + 0x10 && len[i] == 1;
            outside += va[i] + len[i] <= 0x8f69300u || va[i] >= 0x8f6c000u;
        }
        CHECK(seen, "the written ranges hold the Cave entry's line (%d ranges)", n);
        CHECK(outside == 0, "only lines in the padding are listed (%d outside)", outside);
        CHECK(up_written_ranges(va, len, 64, 0, 0xffffffffu) > n, "lines elsewhere (Good at 0x100000) are left out");
    }
    u = find("Blur clash");
    CHECK(u->state == UP_SKIPPED && strstr(u->why, "built-in"), "Blur clash: %d %s", u->state, u->why);
    /* ImageBase 0: written at its real place (0x400000 above the number in the file), not 4 MiB below it, and its
     * lines meet the same checks there (the built-in motion-blur patch is on) */
    u = find("Base zero");
    CHECK(u->state == UP_APPLIED && g_mem[0xa80000] == 0x77 && g_mem[0x680000] == 0, "Base zero: %d %s (at %02x, 4 MiB below %02x)",
          u->state, u->why, g_mem[0xa80000], g_mem[0x680000]);
    CHECK(strstr(g_out, "its ImageBase is 0: the addresses below are moved to the usual base 0x400000"),
          "the log says the addresses were moved");
    u = find("Base zero blur");
    CHECK(u->state == UP_SKIPPED && strstr(u->why, "built-in"), "Base zero blur: %d %s", u->state, u->why);
    u = find("Overlap good");
    CHECK(u->state == UP_SKIPPED && strstr(u->why, "overlaps your \"Good\"") && g_mem[0x100002] == 0x33,
          "Overlap good: %d %s", u->state, u->why);
    u = find("Outside");
    CHECK(u->state == UP_SKIPPED && strstr(u->why, "outside"), "Outside: %d %s", u->state, u->why);
    u = find("Noop");
    CHECK(u->state == UP_ALREADY, "Noop: %d", u->state);
    u = find("60 FPS");
    CHECK(u->state == UP_APPLIED && g_mem[0x045ec831 - GP_BASE] == 0x90 && g_mem[0x0afab4a0 - GP_BASE] == 0x3e,
          "60 FPS: %d %s", u->state, u->why);
    CHECK(find("Old version")->state == UP_NA && g_mem[0x300000] == 0, "an unavailable entry stays unwritten");
    /* v0.5.1: a line over 64 bytes goes in (in pieces), and a failed write leaves nothing of its entry behind */
    u = find("Long");
    int long_ok = u && u->state == UP_APPLIED && g_mem[0x400400] == 0xe9;
    for (int i = 0; long_ok && i < 200; i++)
        long_ok = g_mem[0x400000 + i] == ((i * 7 + 1) & 0xff);
    CHECK(long_ok, "Long: a 200-byte line written whole (state %d %s)", u ? u->state : -1, u ? u->why : "");
    u = find("Fails");
    int clean = g_mem[0x500000] == 0;
    for (int i = 0; clean && i < 100; i++)
        clean = g_mem[0x500100 + i] == 0;
    CHECK(u && u->state == UP_SKIPPED && strstr(u->why, "nothing of it was kept") && clean,
          "Fails: rolled back (state %d, %s, memory clean %d)", u ? u->state : -1, u ? u->why : "", clean);
    CHECK(g_fail_va == 0, "the injected write failure was hit");

    up_write_list();
    size_t ll = 0;
    char *list = slurp(g_list, &ll);
    int lines = 0;
    for (size_t i = 0; list && i < ll; i++)
        lines += list[i] == '\n';
    CHECK(lines == 1 + up_n, "list lines %d", lines);
    CHECK(list && strstr(list, "\tapplied\tps5-fg-patches/a.xml\tGood\t"), "list: Good applied");
    CHECK(list && strstr(list, "\tapplied\tps5-fg-patches/a.xml\tCave\t"), "list: Cave applied (v0.6)");
    CHECK(list && strstr(list, "\tna\tps5-fg-patches/a.xml\tOld version\t"), "list: Old version na");
    CHECK(list && strstr(list, "\tapplied\txml_prospero/PPSA38500.xml\t60 FPS\t"), "list: 60 FPS from the PS file");
    free(list);

    /* the game's code is not this build's: nothing is written */
    memset(g_mem, 0, 0x200000);
    up_test_gate = 0;
    up_load();
    up_apply(1, base, want);
    u = find("Good");
    CHECK(u->state == UP_SKIPPED && strstr(u->why, "not 01.002.001") && g_mem[0x100000] == 0, "gate: %d %s",
          u->state, u->why);
    up_test_gate = 1;
    munmap(g_mem, VA_EBOOT_END);
    char cmd[400];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
    if (system(cmd) != 0)
        printf("note: could not remove %s\n", g_dir);
}

/* up_psp_padding_ranges (cave.inc keeps clear of them): the padding lines of the PS Patch System's own file, switched
 * on here or not, for this build only; lines outside [lo, hi) and the entries of our own folder are not in it */
static void test_psp_padding(void) {
    snprintf(g_dir, sizeof(g_dir), "/tmp/up-psp-XXXXXX");
    if (!mkdtemp(g_dir)) {
        CHECK(0, "mkdtemp");
        return;
    }
    snprintf(g_psp, sizeof(g_psp), "%s/PPSA38500.xml", g_dir);
    snprintf(g_ours, sizeof(g_ours), "%s/patches", g_dir);
    snprintf(g_list, sizeof(g_list), "%s/list.txt", g_dir);
    snprintf(g_flag, sizeof(g_flag), "%s/xml-", g_dir);
    snprintf(g_allow, sizeof(g_allow), "%s/allow-weather-fix", g_dir);
    mkdir(g_ours, 0777);
#define PE(name, attrs, addr, value)                                                                                    \
    "<Metadata Name=\"" name "\" AppVer=\"01.002.001\"" attrs "><PatchList><Line Type=\"bytes\" Address=\"" addr        \
    "\" Value=\"" value "\"/></PatchList></Metadata>\n"
    put(g_psp, "<Patch><TitleID><ID>PPSA38500</ID></TitleID>\n" /* */
               PE("Weather", "", "0x0936a400", "803d49c9820400")
               PE("Straddles the code end", "", "0x093692f0", "cccccccccccccccccccccccccccccccccccccccc")
               PE("Not in the padding", "", "0x00500000", "90")
               PE("Base zero", " ImageBase=\"0x0\"", "0x08f6b100", "cc")
               PE("Other elf", " AppElf=\"libfoo.prx\"", "0x0936b200", "cc")
               "<Metadata Name=\"Old version\" AppVer=\"01.000.000\"><PatchList>"
               "<Line Type=\"bytes\" Address=\"0x0936b300\" Value=\"cc\"/></PatchList></Metadata>\n"
               "</Patch>\n");
    char p[400];
    snprintf(p, sizeof(p), "%s/ours.xml", g_ours);
    put(p, "<Patch><TitleID><ID>PPSA38500</ID></TitleID>\n" PE("Ours in the padding", "", "0x0936b400", "cc") "</Patch>\n");
#undef PE
    up_load();
    CHECK(up_nfiles == 2 && up_n == 7, "files %d entries %d (2 and 7 expected)", up_nfiles, up_n);
    uint32_t va[16], len[16];
    const int n = up_psp_padding_ranges(va, len, 16, 0x8f69300u, 0x8f6c000u);
    CHECK(n == 3, "padding lines %d (3 expected)", n);
    const uint32_t want_va[3] = {0x8f6a400u, 0x8f692f0u, 0x8f6b100u}, want_len[3] = {7, 20, 1};
    for (int i = 0; i < 3 && i < n; i++)
        CHECK(va[i] == want_va[i] && len[i] == want_len[i], "padding line %d: %#x+%u (%#x+%u expected)", i, va[i],
              len[i], want_va[i], want_len[i]);
    CHECK(up_psp_padding_ranges(va, len, 1, 0x8f69300u, 0x8f6c000u) == 1, "at most cap lines");
    char cmd[400];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
    if (system(cmd) != 0)
        printf("note: could not remove %s\n", g_dir);
    printf("PS Patch System padding lines done\n");
}

int main(int argc, char **argv) {
    const char *repo_xml = argc > 1 ? argv[1] : "patches/PPSA38500.xml";
    test_repo_xml(repo_xml);
    test_edges();
    test_apply(repo_xml);
    test_psp_padding();
    printf("%s (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
