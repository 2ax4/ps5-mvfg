/* cave_layout.h - where frame generation's code goes in the game's text padding (v0.6, 2026-12-01).
 *
 * Our three pieces lived at fixed places in VA 0x8f6a000..0x8f6c000 (the eboot's text padding: past the last code byte,
 * up to .rodata): m2inj's reghook blob at 0x8f6a000, the two world-wait counting stubs at 0x8f6af80 / 0x8f6afa0 and
 * m3b3c's threadblob at 0x8f6b000. Other mods use the same padding - VI-Patch (Ultrawide, FOV, Weather fix, Unlock hidden
 * settings) and the PS Patch System's code entries - and game packages with "all fixes" have some of them baked in. With
 * any byte in our 8 KiB in use, frame generation refused ("code cave NOT EMPTY"; Blossy's 13.60 Pro: the Weather fix at
 * 0x8f6a400..0x8f6a5b8 inside the reghook blob's place).
 *
 * Now each piece keeps its usual place when that is free (every console that worked before is unchanged), and otherwise
 * goes to the first free stretch of the padding. Taken: every byte that is not the padding byte (the one filling most
 * of the area: zero on the consoles seen so far; runs with gaps under 16 merged), every range
 * the caller names (a VI-Patch piece that is present, the lines of the XML entries and built-in patches written at this
 * launch - their data can hold zeros), each widened by CL_MARGIN on both sides. Our own pieces sit next to each other
 * without a margin. Pure logic: the host test (tests/cave_layout_test.c) runs it on made-up paddings. */
#pragma once
#include <stdint.h>
#include <string.h>

#define CL_LO 0x8f69300u   /* the padding: the last code byte is at 0x8f692db (eboot text segment memsz 0x8f692dc) */
#define CL_HI 0x8f6c000u   /* .rodata starts here (not executable) */
#define CL_MARGIN 32u      /* kept clear around anything taken */
#define CL_ALIGN 0x40u     /* where a moved piece may start */
#define CL_MAX_EXTRA 96

struct cl_range {
    uint32_t va, len;
};
struct cl_piece {
    const char *name;
    uint32_t pref, len; /* in: its usual place and size */
    uint32_t va;        /* out: where it goes (0 = no room) */
};

/* the known VI-Patch pieces for 01.002.001 (github.com/ZiZc3/VI-Patch src/patches.h; fwprobe.c lists the same) */
static const struct {
    uint32_t va, len;
    const char *who;
} CL_KNOWN[] = {
    {0x8f6a220u, 76u, "VI-Patch Ultrawide 21:9 / 32:9"},
    {0x8f6a270u, 302u, "VI-Patch FOV"},
    {0x8f6a400u, 506u, "VI-Patch Weather fix"},
    {0x8f6b880u, 79u, "VI-Patch Unlock hidden settings"},
    {0x8f6bfa8u, 80u, "VI-Patch FOV"},
};
#define CL_NKNOWN (sizeof(CL_KNOWN) / sizeof(CL_KNOWN[0]))

static uint8_t cl_taken[CL_HI - CL_LO];

static void cl_mark(uint32_t va, uint32_t len) {
    const uint32_t a = va > CL_LO + CL_MARGIN ? va - CL_MARGIN : CL_LO;
    const uint64_t e64 = (uint64_t)va + len + CL_MARGIN;
    const uint32_t b = e64 < CL_HI ? (uint32_t)e64 : CL_HI;
    for (uint32_t x = a < CL_LO ? CL_LO : a; x < b; x++)
        cl_taken[x - CL_LO] = 1;
}

/* the area's bytes (area[0] at CL_LO, CL_HI - CL_LO of them), the extra taken ranges, the pieces in the order they
 * are placed. Returns -1 when all have a place, else the index of the first piece that has none. */
static int cl_place(const uint8_t *area, uint8_t pad, const struct cl_range *extra, int nextra, struct cl_piece *p,
                    int np) {
    const uint32_t n = CL_HI - CL_LO;
    memset(cl_taken, 0, sizeof(cl_taken));
    for (uint32_t i = 0; i < n;) { /* the used runs, as fwprobe reports them: non-zero bytes, gaps under 16 merged */
        if (area[i] == pad) {
            i++;
            continue;
        }
        uint32_t j = i + 1, zeros = 0;
        for (uint32_t k = i; k < n && zeros < 16; k++) {
            zeros = area[k] != pad ? 0 : zeros + 1;
            if (area[k] != pad)
                j = k + 1;
        }
        cl_mark(CL_LO + i, j - i);
        i = j;
    }
    for (int r = 0; r < nextra; r++)
        if (extra[r].len && extra[r].va < CL_HI && extra[r].va + extra[r].len > CL_LO)
            cl_mark(extra[r].va, extra[r].len);
    for (int k = 0; k < np; k++) {
        p[k].va = 0;
        for (int pass = 0; pass < 2 && !p[k].va; pass++) {
            /* pass 0: its usual place only; pass 1: the first free aligned stretch from the bottom */
            const uint32_t first = pass ? CL_LO : p[k].pref, last = pass ? CL_HI : p[k].pref + 1;
            for (uint32_t va = first; !p[k].va && va < last && va + p[k].len <= CL_HI; va += pass ? CL_ALIGN : 1) {
                int ok = va >= CL_LO;
                for (uint32_t x = va; ok && x < va + p[k].len; x++)
                    ok = !cl_taken[x - CL_LO];
                for (int q = 0; ok && q < k; q++) /* our own pieces: no overlap, no margin needed */
                    ok = va + p[k].len <= p[q].va || p[q].va + p[q].len <= va;
                if (ok)
                    p[k].va = va;
            }
        }
        if (!p[k].va)
            return k;
    }
    return -1;
}

/* the known VI-Patch pieces that are present (any non-zero byte in their range): taken whole, zeros included */
static int cl_known_present(const uint8_t *area, uint8_t pad, struct cl_range *out, int cap, const char **who) {
    int m = 0;
    for (size_t k = 0; k < CL_NKNOWN && m < cap; k++) {
        int present = 0;
        for (uint32_t x = CL_KNOWN[k].va; !present && x < CL_KNOWN[k].va + CL_KNOWN[k].len && x < CL_HI; x++)
            present = x >= CL_LO && area[x - CL_LO] != pad;
        if (present) {
            out[m].va = CL_KNOWN[k].va, out[m].len = CL_KNOWN[k].len;
            if (who)
                who[m] = CL_KNOWN[k].who;
            m++;
        }
    }
    return m;
}

/* the byte that fills most of the area: the padding (zero on every console seen so far; a repack could use 0xcc) */
static uint8_t cl_pad_byte(const uint8_t *area) {
    static uint32_t count[256];
    memset(count, 0, sizeof(count));
    for (uint32_t i = 0; i < CL_HI - CL_LO; i++)
        count[area[i]]++;
    uint32_t best = 0;
    for (uint32_t b = 1; b < 256; b++)
        if (count[b] > count[best])
            best = b;
    return (uint8_t)best;
}
