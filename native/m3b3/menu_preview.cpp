/* menu_preview.cpp - run the in-game menu's console code (menu_draw.h) on a PC: one frame in the display buffers'
 * layout (3840 x 2176, 64KB_R_X tiles) through md_render + md_convert + md_copy_frame, as show() does on the console.
 * menu_preview.py builds and drives it (PNG in, PNG out, SDR and HDR).
 *   menu_preview <sel> <hdr 0|1> <values, one digit an item in IT_* order> <frame-in.raw> <frame-out.raw> [page 0-5]
 *                [output the game runs at: 0 1440p, 1 4K; default: the Output row's value]
 *                [the render the game launched with: 0 1440p, 1 1080p, -1 no Render resolution row; default 0]
 *                (the output first, then the launch render)
 * Pages: 0 main, 1 tuning, 2 game patches, 3 your XML patches with sample entries (the console builds it from the
 * payload's list, menu.inc), 4 the same page with no patches found, 5 upscaling (the menu's page 4: Upscaler digit 0 OFF
 * greys the Render resolution row, 1 GAME TAA). The Preset row lists the four built-in presets and
 * a sample of the players' own; its digit past them shows CUSTOM.
 * The raw frames are linear (row-major) 3840 x 2176 texels of 4 bytes, in the display format.
 * MD_THEME=<n> (environment): the menu's style n (MD_THEME_NAMES; default MD_THEME_DEFAULT, REFINED). */
#include <chrono>
#include <stdlib.h>

#include "menu_draw.h"

#define FW 3840u
#define FH 2176u

/* page 3's rows as menu.inc's mx_build_rows makes them, from a sample list */
static void xml_samples(bool empty)
{
    static const char *const ONOFF[4] = {"OFF", "ON", "", ""};
    static const char *const NA[4] = {"UNAVAILABLE", "", "", ""};
    static const char *const NONE[4] = {"", "", "", ""};
    int r = 0;
    auto row = [&](const char *icon, const char *label, int n, const char *const *vals, const char *help, bool info) {
        md_item &it = g_md_xitems[r++];
        it.icon = icon, it.label = label, it.nvals = n, it.help = help, it.info = info;
        for (int j = 0; j < MD_MAX_VALS; j++)
            it.vals[j] = j < 4 ? vals[j] : "";
    };
    if (empty)
        row("◈", "No XML patches found", 0, NONE,
            "Put .xml files in /data/ps5-fg/patches/ (or use the PS\nPatch System's file), then launch the game again.",
            true);
    else
    {
        row("◈", "AP8 - Native 60 - PSSR 35% - 432p output target", 2, ONOFF,
            "From xml_prospero/PPSA38500.xml.\nApplied at this launch.", false);
        row("◈", "Full refresh (60 Hz: 60 cap, 120 Hz: uncapped)", 2, ONOFF,
            "Untested. Flip rate 0 instead of 1: caps at the screen...\nSwitched on: applies at the next launch.", false);
        row("◈", "PSSR off", 2, ONOFF,
            "From xml_prospero/PPSA38500.xml.\nNot applied at this launch: line 1 (0x9367550) would ...", false);
        row("◈", "Old camera distance", 1, NA,
            "From ps5-fg-patches/camera.xml.\nCannot be used: made for version 01.000.000 (this is ...", false);
        row("◈", "Brighter nights", 2, ONOFF, "Lifts the night ambient a little.\nOff. ON applies it at the next launch.",
            false);
        row("◈", "Motion blur off", 2, ONOFF,
            "From xml_prospero/PPSA38500.xml.\nNot applied at this launch: line 1 (0x4467792) overlaps...", false);
        row("↻", "More patches", 0, NONE, "The next patches in the list.\nCircle goes back.", false);
    }
    g_md_xcount = r;
}
/* pages 0-2 as menu.inc's menu_refresh builds them, with sample presets */
static void page_samples(const int *v, bool hdr, int out_now, int render_top)
{
    md_state s = {};
    for (int id = 0; id < IT_COUNT; id++)
        s.v[id] = v[id];
    s.hdr = hdr;
    /* the built-in presets as menu.inc's mp_builtin makes them (V0.10 TEST 5K): a Pro has QUALITY, a base PS5 not */
    const bool pro = getenv("MD_PRO") != nullptr;
    static const char *const NAMES_PRO[] = {"AUTO", "QUALITY", "BALANCED", "PERFORMANCE", "NIGHT DRIVE", "CUSTOM"};
    static const char *const NAMES_BASE[] = {"AUTO", "BALANCED", "PERFORMANCE", "NIGHT DRIVE", "CUSTOM"};
    const int np = pro ? 5 : 4;
    s.npresets = np;
    for (int k = 0; k <= np; k++)
        s.preset_names[k] = pro ? NAMES_PRO[k] : NAMES_BASE[k];
    static const char *const HELP_PRO[] = {
        "Recommended for this PS5 Pro and its 120 Hz screen:\nSets 40→120 · MOTION · sharp LOW · blur OFF",
        "Best picture: PRO graphics, PSSR NATIVE (next launch):\nSets 30→60 · MOTION · sharp MED · color CINEMA · blur OFF",
        "PS5 PRO graphics, PSSR 35% (next launch):\nSets 40→120 · MOTION · sharp LOW · blur OFF",
        "Most headroom: PS5 graphics, PSSR 35% (next launch):\nSets 40→120 · FSR3 · sharp OFF · blur OFF",
        "Yours, from /data/ps5-fg/presets/night-drive.txt:\nSets FSR3 · sharp MED · color CINEMA",
        "Your own mix. Left / right picks a preset (presets\nleave the overlay, skip intro and XML patches alone)."};
    static const char *const HELP_BASE[] = {
        "Recommended for this base PS5 and a 60 Hz screen:\nSets 30→60 · MOTION · sharp OFF · blur OFF",
        "The game’s own 1440p, Upscaler OFF (at once):\nSets 30→60 · MOTION · sharp OFF · blur OFF",
        "Most headroom: GAME TAA 1080p → 1440p (at once):\nSets 30→60 · FSR3 · sharp OFF · blur OFF",
        "Yours, from /data/ps5-fg/presets/night-drive.txt:\nSets FSR3 · sharp MED · color CINEMA",
        "Your own mix. Left / right picks a preset (presets\nleave the overlay, skip intro and XML patches alone)."};
    const int p = v[IT_PRESET] >= 0 && v[IT_PRESET] <= np ? v[IT_PRESET] : np;
    s.preset_help = pro ? HELP_PRO[p] : HELP_BASE[p];
    s.save_help = "Saves these settings as a .txt file in /data/ps5-fg/switches/\npresets/: it joins the Preset row. Share it with others.";
    s.out_now = out_now >= 0 ? out_now : v[IT_OUTPUT];
    s.render_top = render_top;
    s.pro = getenv("MD_PRO") != nullptr;         /* MD_PRO=1: a PS5 Pro (the Upscaling page's first row) */
    s.pro_taa = getenv("MD_PRO_TAA") != nullptr; /* MD_PRO_TAA=1: launched in the Pro's TAA mode */
    s.pro_p50 = getenv("MD_PRO_P50") != nullptr; /* MD_PRO_P50=1: launched with PSSR at 50 % */
    s.pro_pnat = getenv("MD_PRO_PNAT") != nullptr; /* MD_PRO_PNAT=1: launched with PSSR at the game's own size */
    s.render_off = v[IT_UPSCALER] != UPS_TAA; /* the Render resolution row greyed while the Upscaler is OFF */
    s.out_off = v[IT_UPSCALER] != UPS_TAA; /* the Output row greyed while the Upscaler is OFF */
    s.ups_stuck = false;
    /* the Upscaling rows' live help (menu.inc menu_ups_helps builds it from the sizes running now): samples */
    if (v[IT_UPSCALER] == UPS_TAA)
    {
        /* "Now:" follows the Render and Output rows' values */
        static const char *const RENDER[3] = {"2560x1440", "1920x1080", "1280x720"};
        static char ups[128], ren[128];
        const char *r = RENDER[v[IT_RENDER] >= 0 && v[IT_RENDER] <= 2 ? v[IT_RENDER] : 1];
        const char *o = v[IT_OUTPUT] == 1 ? "3840x2160" : "2560x1440";
        snprintf(ups, sizeof(ups), "The game’s own TAA upscales from the render below.\nNow: %s → %s.", r, o);
        snprintf(ren, sizeof(ren), "Below the output: more fps, a softer picture.\nNow: %s → %s.", r, o);
        s.ups_help = ups;
        s.render_help = ren;
    }
    else if (v[IT_UPSCALER] == UPS_OFF)
    {
        s.ups_help = "The game’s upscaler as shipped, nothing changed in it.\nNow: 2560x1440, no upscaling.";
        s.render_help = "Below the output: more fps, a softer picture.\nNow: 2560x1440, no upscaling.";
    }
    md_build_pages(s);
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
    v.theme = getenv("MD_THEME") ? atoi(getenv("MD_THEME")) : MD_THEME_DEFAULT;
    v.page = argc > 6 ? atoi(argv[6]) : 0;
    xml_samples(v.page == 4);
    if (v.page == 4)
        v.page = 3;
    else if (v.page == 5)
        v.page = 4;
    int ival[IT_COUNT] = {};
    for (int i = 0; i < IT_COUNT && argv[3][i]; i++)
        ival[i] = argv[3][i] - '0';
    page_samples(ival, v.hdr, argc > 7 ? atoi(argv[7]) : -1, argc > 8 ? atoi(argv[8]) : 0);
    int count = 0;
    (void)md_page_items(v.page, &count);
    for (int i = 0; i < count; i++)
        v.vals[i] = v.page == 3 ? (i == 0 || i == 4) : ival[g_md_rowid[v.page][i]];
    v.real_fps = 40, v.gen_fps = 80;

    /* the help lines must fit between the panel's margins: every item's, every value's */
    auto check = [](const char *what, int i, const char *h) {
        while (h && *h)
        {
            const float w = md_text_w(MF_HELP, h, 0.f);
            if (w > MD_W - 2 * MD_L)
                printf("WARN: %s %d help line is %.0f px wide (room: %d): %.40s...\n", what, i, w, MD_W - 2 * MD_L, h);
            while (*h && *h != '\n')
                h++;
            if (*h)
                h++;
        }
    };
    for (int i = 0; i < IT_COUNT; i++)
        check("item", i, MD_IT[i].help);
    for (int i = 0; i < 6; i++)
        check("mode", i, MD_MODE_HELP[i]);
    for (int i = 0; i < 4; i++)
    {
        if (i < 3) /* MOTION / LSFG / FSR3 (the hybrid is gone) */
            check("generator", i, MD_GEN_HELP[i]);
        check("hud", i, MD_HUD_HELP[i]), check("output", i, MD_OUT_HELP[i / 2][i % 2]);
    }
    for (int i = 0; i < UPS_COUNT; i++)
        check("upscaler", i, MD_UPS_HELP[i]);
    check("upscaler stuck", 0, MD_UPS_STUCK_HELP);
    check("render off", 0, MD_RENDER_OFF_HELP);
    check("output off", 0, MD_OUT_OFF_HELP);
    check("pro graphics", 0, MD_PROGFX_HELP[0]), check("pro graphics", 1, MD_PROGFX_HELP[1]);
    check("pro graphics taa", 0, MD_PROGFX_TAA_HELP[0]), check("pro graphics taa", 1, MD_PROGFX_TAA_HELP[1]);
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            if (MD_UPS_PRO_NEXT_HELP[i][j])
                check("pro upscaler next", i * 4 + j, MD_UPS_PRO_NEXT_HELP[i][j]);
    check("render pssr native", 0, MD_RENDER_PSSRNAT_PRO_HELP);
    for (int page = 0; page < MD_PAGES; page++)
    {
        int n = 0;
        const md_item *items = md_page_items(page, &n);
        for (int i = 0; i < n; i++)
            check(page == 3 ? "xml row" : "row", i, items[i].help);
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
    md_stats_view sv = {40, 120, 63, 71, 47, 2230, 38, 186};
    sv.lag_ms = getenv("MD_NO_LAG") ? -1 : 21; /* MD_NO_LAG=1: the LAG / DISP rows as "--" */
    sv.shown_ms = getenv("MD_NO_LAG") ? -1 : 35;
    /* MD_GRAPH=1: the frame time graph in its place - 40 -> 120 at 120 Hz (8.33 ms) with a held frame now and then
     * (16.67 ms), a dip (25 / 33 ms) and one long one (50 ms, clipped at the top) */
    static uint16_t ft[MS_GRAPH_MAX];
    if (getenv("MD_GRAPH"))
    {
        for (int i = 0; i < MS_GRAPH_MAX; i++)
            ft[i] = (uint16_t)(i % 97 == 40 || i % 131 == 7 ? 1667 : 833 + (i * 37 % 9) - 4);
        ft[200] = 2500, ft[201] = 3333, ft[202] = 1667, ft[290] = 5000;
        sv.ft = ft, sv.ft_n = getenv("MD_GRAPH_N") ? atoi(getenv("MD_GRAPH_N")) : MS_GRAPH_MAX;
        sv.slot_ms = 1000.f / 119.88f;
    }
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
