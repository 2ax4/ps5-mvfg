/* menu_preview.cpp - run the in-game menu's console code (menu_draw.h) on a PC: one frame in the display buffers'
 * layout (3840 x 2176, 64KB_R_X tiles) through md_render + md_convert + md_copy_frame, as show() does on the console.
 * menu_preview.py builds and drives it (PNG in, PNG out, SDR and HDR).
 *   menu_preview <sel> <hdr 0|1> <values, one digit an item> <frame-in.raw> <frame-out.raw> [page 0|1|2|3]
 * Page 2 is "Your XML patches" with sample entries (the console builds it from the payload's list, menu.inc); page 3
 * is the same page with no patches found.
 * The raw frames are linear (row-major) 3840 x 2176 texels of 4 bytes, in the display format. */
#include <chrono>
#include <stdlib.h>

#include "menu_draw.h"

#define FW 3840u
#define FH 2176u

/* page 2's rows as menu.inc's mx_build_rows makes them, from a sample list */
static void xml_samples(bool empty)
{
    static const char *const ONOFF[4] = {"OFF", "ON", "OFF", "OFF"};
    static const char *const NA[4] = {"UNAVAILABLE", "UNAVAILABLE", "UNAVAILABLE", "UNAVAILABLE"};
    static const char *const NONE[4] = {"", "", "", ""};
    int r = 0;
    auto row = [&](const char *icon, const char *label, int n, const char *const *vals, const char *help, bool info) {
        md_item &it = g_md_xitems[r++];
        it.icon = icon, it.label = label, it.nvals = n, it.help = help, it.info = info;
        for (int j = 0; j < 4; j++)
            it.vals[j] = vals[j];
    };
    if (empty)
        row("◈", "No XML patches found", 0, NONE,
            "Put .xml files in /data/ps5-fg-patches/ (or use the PS\nPatch System's file), then launch the game again.",
            true);
    else
    {
        row("◈", "60 FPS", 2, ONOFF,
            "Criminal's original. Requires 120 HZ screen and 120 HZ...\nApplied at this launch.", false);
        row("◈", "Full refresh (60 Hz: 60 cap, 120 Hz: uncapped)", 2, ONOFF,
            "Untested. Flip rate 0 instead of 1: caps at the screen...\nSwitched on: applies at the next launch.", false);
        row("◈", "PSSR off", 2, ONOFF,
            "From xml_prospero/PPSA38500.xml.\nNot applied at this launch: line 1 (0x9367550) would ...", false);
        row("◈", "Old camera distance", 1, NA,
            "From ps5-fg-patches/camera.xml.\nCannot be used: made for version 01.000.000 (this is ...", false);
        row("◈", "Brighter nights", 2, ONOFF, "Lifts the night ambient a little.\nOff. ON applies it at the next launch.",
            false);
        row("◈", "Skip intro logos", 2, ONOFF, "ZiZc3's patch.\nOff. ON applies it at the next launch.", false);
        row("◈", "Close game fix", 2, ONOFF, "Eizovoid's patch.\nOff. ON applies it at the next launch.", false);
        row("◈", "Motion blur off", 2, ONOFF,
            "From xml_prospero/PPSA38500.xml.\nNot applied at this launch: line 1 (0x4467792) overlaps...", false);
        row("↻", "More patches", 0, NONE, "The next patches in the list.", false);
    }
    row("←", "Back", 0, NONE, "Circle goes back too.", false);
    g_md_xcount = r;
}

static double ms_since(std::chrono::steady_clock::time_point t0)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}
static size_t buf_offset(uint32_t x, uint32_t y)
{
    return ((size_t)(y >> 7) * MD_BUF_TPR + (x >> 7)) * 65536u + (g_md_dx[x & 127] ^ g_md_dy[y & 127]);
}

int main(int argc, char **argv)
{
    if (argc < 6)
    {
        fprintf(stderr, "usage: %s <sel> <hdr> <values> <in.raw> <out.raw>\n", argv[0]);
        return 2;
    }
    md_init_tiling();
    md_view v = {};
    v.sel = atoi(argv[1]);
    v.hdr = atoi(argv[2]) != 0;
    v.page = argc > 6 ? atoi(argv[6]) : 0;
    xml_samples(v.page == 3);
    if (v.page == 3)
        v.page = 2;
    for (int i = 0; i < MD_MAX_ITEMS && argv[3][i]; i++)
        v.vals[i] = argv[3][i] - '0';
    v.real_fps = 40, v.gen_fps = 80;

    /* the help lines must fit between the panel's margins, on every page */
    for (int page = 0; page < 3; page++)
    {
        int count = 0;
        const md_item *items = md_page_items(page, &count);
        for (int i = 0; i < count; i++)
            for (const char *h = items[i].help; *h;)
            {
                const float w = md_text_w(MF_HELP, h, 0.f);
                if (w > MD_W - 2 * MD_L)
                    printf("WARN: page %d item %d help line is %.0f px wide (room: %d)\n", page, i, w, MD_W - 2 * MD_L);
                while (*h && *h != '\n')
                    h++;
                if (*h)
                    h++;
            }
    }

    const size_t bytes = (size_t)FW * FH * 4u;
    uint8_t *lin = (uint8_t *)malloc(bytes);
    uint8_t *src = (uint8_t *)aligned_alloc(64, bytes), *dst = (uint8_t *)aligned_alloc(64, bytes);
    uint16_t *cv = (uint16_t *)aligned_alloc(64, (size_t)MD_W * MD_H * 8u);
    uint32_t *col = (uint32_t *)aligned_alloc(64, (size_t)MD_TILES * MD_TILE_TEXELS * 4u);
    uint8_t *alpha = (uint8_t *)aligned_alloc(64, (size_t)MD_TILES * MD_TILE_TEXELS);
    FILE *f = fopen(argv[4], "rb");
    if (!f || fread(lin, 1, bytes, f) != bytes)
    {
        fprintf(stderr, "cannot read %s\n", argv[4]);
        return 1;
    }
    fclose(f);
    for (uint32_t y = 0; y < FH; y++)
        for (uint32_t x = 0; x < FW; x++)
            memcpy(src + buf_offset(x, y), lin + ((size_t)y * FW + x) * 4u, 4);

    auto t0 = std::chrono::steady_clock::now();
    md_render(cv, v);
    const double t_render = ms_since(t0);
    t0 = std::chrono::steady_clock::now();
    md_convert(cv, col, alpha, v.hdr);
    const double t_convert = ms_since(t0);
    /* the stats overlay, with sample readings */
    uint16_t *scv = (uint16_t *)aligned_alloc(64, (size_t)MS_W * MS_H * 8u);
    uint32_t *scol = (uint32_t *)aligned_alloc(64, (size_t)MS_TW * MS_TH * MD_TILE_TEXELS * 4u);
    uint8_t *salpha = (uint8_t *)aligned_alloc(64, (size_t)MS_TW * MS_TH * MD_TILE_TEXELS);
    const md_stats_view sv = {40, 120, 63, 71, 47, 2230, 38, 186};
    t0 = std::chrono::steady_clock::now();
    md_render_stats(scv, sv);
    md_convert(scv, scol, salpha, v.hdr, MS_W, MS_H);
    printf("stats overlay: render + convert %.1f ms\n", ms_since(t0));
    const md_layer ly[2] = {{MD_TX0, MD_TY0, MD_TW, MD_TH, col, alpha, v.hdr},
                            {MS_TX0, MS_TY0, MS_TW, MS_TH, scol, salpha, v.hdr}};
    md_copy_frame(dst, src, bytes, nullptr, 0); /* warm-up: the buffers' first touch */
    double t_copy = 1e9, t_plain = 1e9;
    for (int rep = 0; rep < 5; rep++)
    {
        t0 = std::chrono::steady_clock::now();
        md_copy_frame(dst, src, bytes, nullptr, 0); /* without the menu: every tile copied */
        const double p = ms_since(t0);
        t0 = std::chrono::steady_clock::now();
        md_copy_frame(dst, src, bytes, ly, 2);
        const double m = ms_since(t0);
        t_plain = p < t_plain ? p : t_plain;
        t_copy = m < t_copy ? m : t_copy;
    }
    printf("render %.1f ms, convert %.1f ms, frame copy with the menu %.2f ms (plain copy %.2f ms)\n", t_render,
           t_convert, t_copy, t_plain);

    for (uint32_t y = 0; y < FH; y++)
        for (uint32_t x = 0; x < FW; x++)
            memcpy(lin + ((size_t)y * FW + x) * 4u, dst + buf_offset(x, y), 4);
    f = fopen(argv[5], "wb");
    if (!f || fwrite(lin, 1, bytes, f) != bytes)
    {
        fprintf(stderr, "cannot write %s\n", argv[5]);
        return 1;
    }
    fclose(f);
    return 0;
}
