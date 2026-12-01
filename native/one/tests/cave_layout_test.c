/* Host test for cave_layout.h (v0.6): where frame generation's three pieces go in the game's text padding.
 *   bash native/one/tests/run_cave_layout_test.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../cave_layout.h"

static int g_fail;
#define CHECK(c, ...)                                                                                                   \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            g_fail++;                                                                                                  \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)

static uint8_t area[CL_HI - CL_LO];
#define REGHOOK_LEN 3877u
#define THREAD_LEN 2068u
#define STUBS_LEN 53u

static void fill(uint32_t va, uint32_t len, uint8_t v) {
    for (uint32_t x = va; x < va + len; x++)
        if (x >= CL_LO && x < CL_HI) /* "First person" starts at 0x8f692e0, below the area */
            area[x - CL_LO] = v;
}
static void pieces(struct cl_piece *p) {
    p[0] = (struct cl_piece){"reghook", 0x8f6a000u, REGHOOK_LEN, 0};
    p[1] = (struct cl_piece){"threadblob", 0x8f6b000u, THREAD_LEN, 0};
    p[2] = (struct cl_piece){"stubs", 0x8f6af80u, STUBS_LEN, 0};
}
static int overlaps(uint32_t a, uint32_t al, uint32_t b, uint32_t bl) { return a < b + bl && b < a + al; }
/* every piece inside the area, clear of the others, clear of [va, va+len) by the margin */
static void check_clear(const struct cl_piece *p, uint32_t va, uint32_t len, const char *what) {
    for (int k = 0; k < 3; k++) {
        CHECK(p[k].va >= CL_LO && p[k].va + p[k].len <= CL_HI, "%s inside the area (%#x)", p[k].name, p[k].va);
        CHECK(!overlaps(p[k].va, p[k].len, va - CL_MARGIN, len + 2 * CL_MARGIN), "%s at %#x clear of %s",
              p[k].name, p[k].va, what);
        for (int q = 0; q < k; q++)
            CHECK(!overlaps(p[k].va, p[k].len, p[q].va, p[q].len), "%s and %s do not overlap", p[k].name, p[q].name);
    }
}
/* VI-Patch's five pieces with their bytes (non-zero, with a zero-data tail in the Weather fix) */
static void vipatch_all(void) {
    for (size_t k = 0; k < CL_NKNOWN; k++)
        fill(CL_KNOWN[k].va, CL_KNOWN[k].len, 0x90);
    fill(0x8f6a400u + 440u, 506u - 440u, 0); /* its data at the end reads zero until the game writes it */
}

int main(void) {
    struct cl_piece p[3];
    struct cl_range extra[CL_MAX_EXTRA];
    const char *who[CL_NKNOWN];

    /* 1. a fresh game: everything at its usual place */
    memset(area, 0, sizeof(area));
    pieces(p);
    CHECK(cl_pad_byte(area) == 0, "fresh padding is zero");
    CHECK(cl_place(area, 0, extra, 0, p, 3) < 0, "fresh: all placed");
    CHECK(p[0].va == 0x8f6a000u && p[1].va == 0x8f6b000u && p[2].va == 0x8f6af80u, "fresh: usual places %#x %#x %#x",
          p[0].va, p[1].va, p[2].va);

    /* 2. Blossy's 13.60 Pro: the Weather fix baked in at 0x8f6a400..0x8f6a5b8 - the launch hook moves, the rest stays */
    memset(area, 0, sizeof(area));
    fill(0x8f6a400u, 440u, 0x48);
    int nk = cl_known_present(area, 0, extra, (int)CL_NKNOWN, who);
    CHECK(nk == 1 && extra[0].va == 0x8f6a400u && extra[0].len == 506u, "the Weather fix is known (%d)", nk);
    pieces(p);
    CHECK(cl_place(area, 0, extra, nk, p, 3) < 0, "Weather fix: all placed");
    CHECK(p[0].va != 0x8f6a000u && (p[0].va % CL_ALIGN) == 0, "the launch hook moved to an aligned place (%#x)",
          p[0].va);
    CHECK(p[1].va == 0x8f6b000u && p[2].va == 0x8f6af80u, "loader and counters stay (%#x %#x)", p[1].va, p[2].va);
    check_clear(p, 0x8f6a400u, 506u, "the Weather fix");

    /* 3. every VI-Patch piece (its zero tail included through the known table), no XML: still room */
    memset(area, 0, sizeof(area));
    vipatch_all();
    nk = cl_known_present(area, 0, extra, (int)CL_NKNOWN, who);
    CHECK(nk == (int)CL_NKNOWN, "all VI-Patch pieces known (%d)", nk);
    pieces(p);
    CHECK(cl_place(area, 0, extra, nk, p, 3) < 0, "all VI-Patch: all placed");
    for (size_t k = 0; k < CL_NKNOWN; k++)
        check_clear(p, CL_KNOWN[k].va, CL_KNOWN[k].len, CL_KNOWN[k].who);

    /* 4. the same plus the owner's community XML code patches below the cave, all on: written ranges given as extra */
    {
        static const struct cl_range xml[] = {{0x8f692e0u, 156u}, {0x8f69380u, 126u}, {0x8f69580u, 378u},
                                              {0x8f69700u, 233u}, {0x8f69800u, 893u}, {0x8f69b80u, 1127u}};
        for (size_t i = 0; i < sizeof(xml) / sizeof(xml[0]); i++) {
            fill(xml[i].va, xml[i].len, 0x55);
            extra[nk + (int)i] = xml[i];
        }
        pieces(p);
        const int bad = cl_place(area, 0, extra, nk + 6, p, 3);
        /* free stretches left: ~416 B, ~4640 B (between the Weather fix and Unlock hidden settings) and ~1688 B - the
         * launch hook (3877 B) takes the big one, and the module loader (2068 B) fits nowhere: told, not forced */
        CHECK(bad == 1 && p[1].va == 0 && p[0].va >= 0x8f6a600u, "all VI-Patch + all XML code: no room for the module "
              "loader (bad %d, launch hook at %#x)", bad, p[0].va);
    }

    /* 5. a full area: the first piece has no room */
    memset(area, 0x77, sizeof(area));
    fill(CL_LO, 64, 0); /* a little padding, so 0x77 is not mistaken for it */
    memset(area + 64, 0x77, sizeof(area) - 64);
    pieces(p);
    CHECK(cl_place(area, 0, extra, 0, p, 3) == 0, "full: no room for the first piece");

    /* 6. a repack padded with 0xcc: the padding byte is found, everything at its usual place */
    memset(area, 0xcc, sizeof(area));
    pieces(p);
    CHECK(cl_pad_byte(area) == 0xcc, "0xcc padding found");
    CHECK(cl_place(area, 0xcc, extra, 0, p, 3) < 0 && p[0].va == 0x8f6a000u, "0xcc padding: usual places");

    /* 7. zero data inside a written XML entry: kept clear through its line range, not just its non-zero bytes */
    memset(area, 0, sizeof(area));
    fill(0x8f6a000u, 16u, 0x11); /* an entry at the usual place of the launch hook: 16 code bytes ... */
    struct cl_range one = {0x8f6a000u, 400u}; /* ... and a 384-byte zero table after them, all one line */
    pieces(p);
    CHECK(cl_place(area, 0, &one, 1, p, 3) < 0, "XML with zero data: all placed");
    check_clear(p, one.va, one.len, "the XML entry's whole line");

    printf("%s (%d failures)\n", g_fail ? "FAIL" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
