/* menu_draw.h - the in-game menu's look and its compositing, with no console dependencies: menu.inc runs it on the
 * console, menu_preview.cpp on a PC (the same code, so a preview shows what the TV will).
 *
 * The menu owns a 1024 x 1152 region at the right of the screen, 8 x 9 of the display buffers' 64KB_R_X tiles
 * (128 x 128 texels each, 64 KiB contiguous; a texel's byte offset in its tile is dx(x) ^ dy(y)).
 *   md_render:     draws the menu into a canvas (premultiplied RGBA, 16 bits a channel).
 *   md_convert:    the canvas -> the region in tile order, premultiplied, in the display format: RGBA8 (alpha in the
 *                  top byte) for SDR; packed 2:10:10:10 PQ BT.2020 (1.0 = 203 cd/m2) plus an alpha byte a texel for HDR.
 *   md_copy_frame: a whole frame copied into a display buffer (streaming stores), the region's tiles blended with the
 *                  menu on the way (dst = menu + frame * (1 - alpha)); the display buffer itself is never read.
 * The design follows the approved mock-up (a neon panel: magenta -> violet -> cyan border, glowing selection, pills):
 * the CLASSIC style (md_render_classic). V0.10 adds ten more (menu_themes.h, owner: "add like 4 more variations and
 * have them all in there and the ability to switch between them"): Triangle / Square step through them (menu.inc).
 * Text: DejaVu Sans (menu_font.h, gen_menu_font.py; license third_party/dejavu-fonts/LICENSE). */
#pragma once
#include <immintrin.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "menu_font.h"

#define MD_W 1024
#define MD_H 1152
#define MD_INSET 34
#define MD_RAD 46
#define MD_L (MD_INSET + 54)
#define MD_ROW_H 98
#define MD_Y0 (MD_INSET + 272)
#define MD_TX0 20u /* the region's first tile column (x 2560) */
#define MD_TY0 4u  /* its first tile row (y 512: the panel centred on the 2160 lines) */
#define MD_TW 8u
#define MD_TH 9u
#define MD_TILES (MD_TW * MD_TH)
#define MD_TILE_TEXELS 16384u
#define MD_BUF_TPR 30u /* tiles in a display-buffer row (3840 / 128) */
#ifndef MD_VERSION
#define MD_VERSION "V0.10 TEST 5T"
#endif
#ifndef G6_FSR3
#define G6_FSR3 1 /* PC menu_preview.cpp builds without g6_build_config.h */
#endif

/* ---- the items: each one maps to /data/ps5-fg/switches/<name> switches (menu.inc). Four pages of them - the main page, Tuning,
 * Game patches and Upscaling, each showing only the rows that apply now (md_build_pages) - and one with the players'
 * own XML patches (built at run time, menu.inc). Circle goes back a page, or closes the menu on the main page. ---- */
enum
{
    IT_PRESET, /* the main page */
    IT_MODE,
    IT_GEN,
    IT_RCAS,
    IT_COLOR,
    IT_TUNING,  /* -> the tuning page */
    IT_PATCHES, /* -> the game patches page */
    IT_HUD,     /* tuning */
    IT_UIMASK,  /* the exact UI masks (mvfg.inc): /data/ps5-fg/switches/nouimask, /data/ps5-fg/switches/uimaskdebug */
    IT_SCENE,
    IT_GUARD,
    IT_FLOW,
    IT_LSFGHDR,
    IT_SAVE,    /* "Save as preset" */
    IT_OVERLAY, /* game patches */
    IT_BLUR,
    IT_SKIPINTRO,
    IT_WEATHER, /* "Dynamic weather" (HSgod's weather_fix, next launch) */
    IT_RES,     /* the game's launch render resolution: no row since 2026-12-04 (RENDER RESOLUTION, live) */
    IT_AUTO,    /* the auto-launcher arms the launches (native/auto, #124) */
    IT_XML,     /* -> the players' own XML patches */
    IT_OUTPUT,  /* upscaling: the output resolution (live, GAME TAA) */
    IT_RENDER,  /* upscaling: the render resolution, live */
    IT_UPSCALE, /* the main page: -> the upscaling page */
    IT_UPSCALER, /* upscaling: the upscaler the game uses (MD_UPS_*) */
    IT_ANTILAG,  /* tuning: Anti-Lag 2-style pre-input pacer (/data/ps5-fg/switches/antilag) */
    IT_TAAMODE,  /* game patches: PS5 Pro, PSSR at 35 % / 50 %, the game's TAA or PSSR at the game's own size (0 / 1 / 2 / 3:
                  * /data/ps5-fg/switches/patch-pssr-50, /data/ps5-fg/switches/patch-ps5-preset-taa,
                  * /data/ps5-fg/switches/patch-pssr-35-off (V0.10 TEST 5I); next launch) */
    IT_ULKEEP,   /* upscaling: the Upscaling picks kept across launches (/data/ps5-fg/switches/upscale-keep, upscale_live.inc) */
    IT_LODBIAS,  /* upscaling: the game's texture LOD bias (lod_bias.inc, /data/ps5-fg/switches/lodbias-auto) */
    IT_FOV,      /* game patches: Field of view (/data/ps5-fg/switches/patch-fov-110 .. -140, next launch) */
    IT_WSTORY,   /* game patches: Story Mode Weather Fix (VI-Patch's Weather fix 3.3: the season follows the story
                  * chapter; /data/ps5-fg/switches/patch-weather-story, next launch; one weather patch at a time with
                  * IT_WEATHER) */
    IT_LIGHTGFX, /* game patches: lighter shadows and volumetrics (LGFX_*: /data/ps5-fg/switches/patch-lightgfx,
                  * /data/ps5-fg/switches/patch-lightgfx-off; native/one/patches.inc, next launch) */
    IT_TIMING,   /* tuning: each block right after its own frame, or a frame later (early.inc, /data/ps5-fg/switches/late) */
    IT_GRAPH,    /* tuning: the live frame time graph in the stats overlay's place (/data/ps5-fg/switches/graph, at once) */
    IT_PROGFX,   /* upscaling, a Pro (PSSR or, since V0.10 TEST 5I, GAME TAA): the base PS5's graphics preset (the default) or
                  * the Pro's own (/data/ps5-fg/switches/patch-ps5-preset-off: native/one/patches.inc leaves "ps5-preset" out,
                  * or the same 22 places of "ps5-preset-taa"; next launch) */
    IT_COUNT
};
/* the rows' values (a row's last name, past the ones a press steps through, is shown only: switches set by hand that
 * no value stands for - the menu leaves those switches alone until the row is changed) */
enum
{
    MODE_40_120,
    MODE_60_120,
    MODE_30_60,
    MODE_UNLOCKED,
    MODE_OFF,
    MODE_OTHER
};
enum
{
    GEN_MOTION,
    GEN_LSFG,
    GEN_FSR3
};
enum
{
    HUD_DETECT,
    HUD_ALWAYS,
    HUD_SOFT,
    HUD_OTHER
};
enum
{
    UIM_ON,
    UIM_OFF,
    UIM_SHOW
};
enum
{
    SCENE_REAL,
    SCENE_BLEND,
    SCENE_MIXED
};
enum
{
    GUARD_ON,
    GUARD_OFF
};
enum
{
    BLUR_ON,
    BLUR_OFF
};
enum /* Lighter shadows (native/one/patches.inc): AUTO = on for a base PS5 by itself, off on a Pro */
{
    LGFX_AUTO,
    LGFX_ON,  /* /data/ps5-fg/switches/patch-lightgfx */
    LGFX_OFF  /* /data/ps5-fg/switches/patch-lightgfx-off */
};
enum
{
    OVL_OFF,
    OVL_STATS, /* bit 0: the stats overlay (at once) */
    OVL_GAME,  /* bit 1: the game's own FPS counter (next launch) */
    OVL_BOTH
};
enum
{
    OUT_1440,
    OUT_4K
};
/* the Upscaler row: the upscalers it can show. The first MD_UPS_PICK are the ones a press steps through (each with its
 * switches in menu.inc); the rest are shown only, when the game runs them. A new upscaler: its entry before UPS_PSSR,
 * MD_UPS_PICK + 1, and its switch in menu.inc. */
enum
{
    UPS_OFF,  /* the game's upscaler as shipped: no hook in it (the default) */
    UPS_TAA,  /* the game's own TAA upscaler, with the live render resolution (/data/ps5-fg/switches/upscaler-taa) */
    UPS_PSSR, /* PSSR, kept on a PS5 Pro (/data/ps5-fg/switches/keep-pssr): shown only */
    UPS_COUNT
};
#define MD_UPS_PICK 2
static const char *const MD_UPS_NAMES[UPS_COUNT] = {"OFF", "GAME TAA", "PSSR"};
static const char *const MD_UPS_HELP[UPS_COUNT] = {
    "The game’s upscaler as shipped, nothing changed in it.\nEach launch starts here unless Keep after restart is ON.",
    "The game’s own TAA upscales from the render resolution\nbelow, until the game closes. OFF: native at once.",
    "PSSR, kept on this PS5 Pro (/data/ps5-fg/switches/keep-pssr).\nShown only: it cannot be changed here."};
/* a Pro's Upscaler row (IT_TAAMODE shown as "Upscaler"): PSSR 35%, PSSR 50%, GAME TAA or PSSR NATIVE (TEST 5I), changed
 * at the next launch; [picked][running now] */
static const char *const MD_UPS_PRO_NEXT_HELP[4][4] = {
    {nullptr, "PSSR 35% at the next launch: restart the game to apply.\nPSSR 50% runs until then.",
     "PSSR 35% at the next launch: restart the game to apply.\nGAME TAA runs until then.",
     "PSSR 35% at the next launch: restart the game to apply.\nPSSR NATIVE runs until then."},
    {"PSSR 50% at the next launch: restart the game to apply.\nPSSR 35% runs until then.", nullptr,
     "PSSR 50% at the next launch: restart the game to apply.\nGAME TAA runs until then.",
     "PSSR 50% at the next launch: restart the game to apply.\nPSSR NATIVE runs until then."},
    {"GAME TAA at the next launch: restart the game to apply.\nPSSR 35% runs until then.",
     "GAME TAA at the next launch: restart the game to apply.\nPSSR 50% runs until then.", nullptr,
     "GAME TAA at the next launch: restart the game to apply.\nPSSR NATIVE runs until then."},
    {"PSSR NATIVE at the next launch: restart the game to apply.\nPSSR 35% runs until then.",
     "PSSR NATIVE at the next launch: restart the game to apply.\nPSSR 50% runs until then.",
     "PSSR NATIVE at the next launch: restart the game to apply.\nGAME TAA runs until then.", nullptr}};
/* the Render resolution row while a Pro runs PSSR (35 % / 50 %) */
static const char *const MD_RENDER_PSSR_PRO_HELP =
    "PSSR 35% renders at its own 1344x756. Pick GAME TAA\nabove (next launch) to change the render resolution.";
static const char *const MD_RENDER_PSSR50_PRO_HELP =
    "PSSR 50% renders at its own 1920x1080. Pick GAME TAA\nabove (next launch) to change the render resolution.";
static const char *const MD_RENDER_PSSRNAT_PRO_HELP =
    "PSSR NATIVE renders at the game’s own size. Pick GAME TAA\nabove (next launch) to change the render resolution.";
/* OFF picked while a lower render runs and the game's reset did not take the launch render back */
static const char *const MD_UPS_STUCK_HELP =
    "OFF at the next launch: the render could not go back\nwhile the game runs. Restart the game to apply.";
static const char *const MD_RENDER_OFF_HELP =
    "Upscaler OFF: the game renders as it launched. Pick\nGAME TAA above to change the render resolution.";
#define MD_PAGES 5     /* 0 main, 1 tuning, 2 game patches, 3 your XML patches, 4 upscaling */
#define MD_MAX_ITEMS 9 /* rows on a page, at most (game patches) */
#define MD_MAX_VALS 16
struct md_item
{
    const char *icon, *label;
    int nvals;                     /* the values a press steps through; 0: an action row */
    const char *vals[MD_MAX_VALS]; /* vals[nvals], when set: shown only (see above) */
    const char *help;              /* one or two lines ('\n') */
    bool info = false;             /* an action row that only tells something: no chevron */
    bool greyed = false;           /* shown, not changeable now (help says why) */
};
static const char *const MD_GEN_NAMES[3] = {"MOTION", "LSFG", "FSR3"};
static const md_item MD_IT[IT_COUNT] = {
    {"★", "Preset", 0, {}, ""}, /* values and help from md_state: the built-in presets and the players' own */
    {"⚡", "Mode", 5, {"40→120", "60→120", "30→60", "UNLOCKED", "OFF", "OTHER"}, ""}, /* help: MD_MODE_HELP */
    {"✦", "Generator", G6_FSR3 ? 3 : 2, {"MOTION", "LSFG", "FSR3"}, ""},  /* help: MD_GEN_HELP */
    {"◈", "Sharpness", 4, {"OFF", "LOW", "MED", "HIGH"},
     "FidelityFX RCAS sharpening on real & generated frames.\nSkips HUD elements. Applies at once (SDR + HDR)."},
    {"☀", "Color & contrast", 4, {"OFF", "SUBTLE", "VIVID", "CINEMA"},
     "Vibrance & highlight-safe contrast in the RCAS pass.\nApplies at once (SDR + HDR; free when RCAS is on)."},
    {"☰", "Tuning", 0, {}, "The HUD, Anti-Lag, scene changes, character guard, LSFG\nsettings - and saving your own preset."},
    {"⚙", "Game patches", 0, {}, "Overlay, blur, shadows, intro, weather, view, auto-launch\nand your own XML patches: no PS Patch System needed."},
    {"▣", "HUD", 3, {"DETECT", "ALWAYS", "SOFT", "OTHER"}, ""}, /* help: MD_HUD_HELP */
    {"▦", "UI masks", 3, {"ON", "OFF", "SHOW"},
     "ON: the game’s own UI layer keeps all HUD and subtitles\nsharp. OFF: the HUD setting above. SHOW tints it."},
    {"✂", "Scene changes", 2, {"REAL", "BLEND", "MIXED"},
     "Menus, pauses and camera cuts: REAL shows the real\nframe, BLEND generates frames across them anyway."},
    {"◉", "Character guard", 2, {"ON", "OFF"},
     "The player from the real frame inside their outline:\nno ghosting around them. MOTION (SDR) and LSFG."},
    {"≋", "LSFG flow scale", 4, {"AUTO", "50%", "75%", "100%"},
     "LSFG’s optical-flow resolution: lower is faster.\nApplies at the next launch."},
    {"☀", "LSFG in HDR", 2, {"OFF", "ON"}, "Lets LSFG run with HDR output.\nExperimental: tested on a base PS5 only."},
    {"✚", "Save as preset", 0, {}, ""}, /* help from md_state */
    {"▤", "Overlay", 4, {"OFF", "STATS", "GAME FPS", "BOTH"},
     "STATS: fps, temperatures, clocks, fan, APU watts (at once).\nGAME FPS: the game’s own counter (next launch)."},
    {"≈", "Motion blur", 2, {"ON", "OFF"}, "OFF: no blur smearing the generated frames.\nApplies at the next launch."},
    {"⇥", "Skip intro logos", 2, {"OFF", "ON"},
     "Skips the logo movie at startup (ZiZc3’s patch).\nApplies at the next launch."},
    {"☀", "Dynamic weather", 2, {"OFF", "ON"},
     "Rain, clouds & storms instead of always sunny.\nHSgod’s fix (experimental). At the next launch."},
    {"▦", "Launch res.", 4, {"QUALITY 1440P", "BALANCED 1260P", "FAST 1188P", "PERF 1116P"},
     "The game’s launch render resolution, upscaled to 4K:\nlower is faster (GPU headroom). At the next launch."},
    {"⚡", "Auto-launch", 2, {"ON", "OFF"},
     "With the auto-launcher ELF. OFF: launches run without\nframe generation until it is started again."},
    {"◈", "Your XML patches", 0, {},
     "Your own patches in the PS Patch System's XML format,\nfrom /data/ps5-fg/patches/ or its xml_prospero folder."},
    {"▦", "Output", 2, {"1440P", "4K"}, ""}, /* help: MD_OUT_HELP */
    {"◷", "Render resolution", 3, {"1440P", "1080P", "720P"}, /* from the launch render down (md_page_set) */
     "Below the output, the game’s TAA upscales: more fps, a\nsofter picture. Applies at once (a short hitch)."},
    {"▦", "Upscaling", 0, {}, "The game’s upscaler, its output (1440p / 4K) and the\nresolution it renders at."},
    {"✦", "Upscaler", MD_UPS_PICK, {}, ""}, /* values and help: MD_UPS_NAMES / MD_UPS_HELP (md_page_set) */
    {"⚡", "Anti-Lag", 2, {"OFF", "ON"},
     "Paces controller input just before GPU/frame deadlines\n(-11 to -20 ms latency, no FPS drop). Applies at once."},
    {"✦", "Upscaler", 4, {"PSSR 35%", "PSSR 50%", "GAME TAA", "PSSR NATIVE"}, /* a Pro's Upscaler row (md_build_pages) */
     "PSSR 35%: fastest. 50%: sharper. NATIVE: the game’s own\nsize, heaviest. GAME TAA: no foliage dots. Next launch."},
    {"↻", "Keep after restart", 2, {"OFF", "ON"},
     "ON: these picks come back each launch (one short hitch\nonce loaded)."},
    {"◈", "Texture detail", 2, {"OFF", "AUTO"},
     "The game’s own texture LOD bias. AUTO: textures as\nsharp as the render size allows. Applies at once."},
    {"◉", "Field of view", 5, {"OFF", "110 %", "120 %", "130 %", "140 %"},
     "Wider third-person view (ZiZc3’s VI-Patch FOV);\nfirst person as shipped. Applies at the next launch."},
    {"☀", "Story Mode Weather Fix", 2, {"OFF", "ON"},
     "The season follows the story chapter, not winter all\ngame (VI-Patch’s fix). Next launch; Dynamic weather off."},
    {"▤", "Lighter shadows", 3, {"AUTO", "ON", "OFF"},
     "Simpler shadows & fog: GPU time for frame generation.\nAUTO: on for a base PS5, off on a Pro. Next launch."},
    {"◷", "Frame timing", 2, {"EARLY", "LATE"},
     "EARLY: one frame less lag. LATE: a frame of buffer that\nsmooths dips. MOTION and FSR3. Applies at once."},
    {"▤", "Frame time graph", 2, {"OFF", "ON"},
     "The time between frames on screen, live, in the stats\noverlay’s place. A spike is a stutter. Applies at once."},
    {"◈", "Graphics", 2, {"PS5", "PS5 PRO"}, ""}, /* help: MD_PROGFX_HELP (md_page_set) */
};
/* the Graphics row (a Pro): [the value], with PSSR / with GAME TAA (V0.10 TEST 5I, owner: "we should also allow pro
 * graphics when on taa": the TAA patch without the PS5 preset's 22 places, native/one/patches.inc gp_pro_taa_skip) */
static const char *const MD_PROGFX_HELP[2] = {
    "The base PS5’s graphics settings with PSSR: the GPU\ntime frame generation needs at 40. Next launch.",
    "The Pro’s own graphics settings (ray-traced shadows)\nwith PSSR: heavier, may dip below 40. Next launch."};
static const char *const MD_PROGFX_TAA_HELP[2] = {
    "The base PS5’s graphics settings with GAME TAA: the\nGPU time frame generation needs at 40. Next launch.",
    "The Pro’s own graphics settings (ray-traced shadows)\nwith GAME TAA: heavier, may dip below 40. Next launch."};
/* the Render resolution row's values, the highest first: the row starts at the one the game launched with */
static const char *const MD_RENDER_VALS[3] = {"1440P", "1080P", "720P"};
/* the help of the rows whose values differ most: one a value */
static const char *const MD_MODE_HELP[6] = {
    "40 real fps, 2 generated after each: 120 Hz output.\nA 120 Hz screen. Applies at once.",
    "60 real fps, 1 generated after each: 120 Hz output. A\n120 Hz screen; dips in busy places. Applies at once.",
    "30 real fps, 1 generated after each: 60 on screen.\nAt once on a 120 Hz output; else at the next launch.",
    "No 30 fps cap and no frame generation: real frames\nonly, as fast as the game runs. Applies at once.",
    "No frame generation: the game’s own 30 fps, real\nframes only. The frame rate: at the next launch.",
    "Your /data switches make a mix no mode stands for.\nLeft / right picks a mode."};
static const char *const MD_GEN_HELP[3] = {
    "The game’s own motion vectors: the sharpest picture.\nThe character guard (Tuning) keeps the player clean.",
    "Lossless Scaling’s frame generation: the cleanest HUD\nand menus. Its flow scale (Tuning) sets its cost.",
    "AMD FidelityFX FSR 3.1 frame generation: sharp, and\nnative in HDR."};
static const char *const MD_HUD_HELP[4] = {
    "The minimap and HUD from the real frame while they\nare seen, their rectangles kept sharp.",
    "The minimap and HUD boxes always from the real frame.\nBest in HDR, where seeing them is harder.",
    "As DETECT, but the HUD rectangles are generated with\nthe rest instead of taken from the real frame.",
    "ALWAYS with generated HUD rectangles (set in /data).\nLeft / right picks one of the three."};

/* the Output row's help: [the value][the output the game runs at now: as chosen, or the other one]; live, through the
 * game's reset (upscale_live.inc) */
static const char *const MD_OUT_HELP[2][2] = {
    {"The game’s own 2560x1440, at the render size below.\nApplies at once (the game resets: a short hitch).",
     "Back to 1440p at the game’s next reset (a moment).\nStays at 4K if the game cannot reset now."},
    {"The game’s TAA upscales to 3840x2160 from 1080p or\n720p below. Applies at once. Costs GPU time.",
     "4K at the game’s next reset (a moment). The render\ngoes to 1080p. Costs GPU time."}};
/* the Output row greyed: Upscaler OFF */
static const char *const MD_OUT_OFF_HELP =
    "The game’s own 1440p, no upscaling.\nPick GAME TAA for 4K.";
/* ... the game did not launch at its own 1440p (a launch size set by hand), or its upscaler is not hooked */
static const char *const MD_OUT_NOLIVE_HELP =
    "4K output needs the game’s own 1440p launch:\nrestart the game (the menu set it back to 1440p).";
/* ... PSSR runs */
static const char *const MD_OUT_PSSR_HELP = "PSSR upscales to the game’s own output.\nShown only.";

/* what the pages are built from */
struct md_state
{
    int v[IT_COUNT]; /* the values; v[IT_PRESET] indexes preset_names */
    bool hdr;
    int npresets;                          /* the presets a press steps through */
    const char *preset_names[MD_MAX_VALS]; /* [npresets]: the shown-only name (CUSTOM / STOCK) */
    const char *preset_help, *save_help;
    int out_now; /* the output the game runs at (OUT_*), -1: not known */
    int render_top; /* the Render resolution row: its first value (MD_RENDER_VALS), the launch render; -1 no row */
    bool render_off; /* the Render resolution row greyed: Upscaler OFF */
    bool out_off;    /* the Output row greyed: Upscaler OFF, or no live output */
    bool ups_stuck;  /* Upscaler OFF picked, but the hook stays in until the next launch (upscale_live.inc) */
    bool ups_greyed; /* the Upscaler row can change nothing (no live upscaler, or another launch render) */
    bool pro;        /* a PS5 Pro: its Upscaler row is PSSR 35% / 50% / GAME TAA (next launch) while one of them runs */
    bool pro_taa;    /* this launch runs the Pro's TAA mode: live control of the game's TAA is on by itself */
    bool pro_p50;    /* this launch runs PSSR at 50 % (/data/ps5-fg/switches/patch-pssr-50 at the module's start) */
    bool pro_pnat;   /* this launch runs PSSR at the game's own size (/data/ps5-fg/switches/patch-pssr-35-off; TEST 5I) */
    /* when set (menu.inc, with what runs now): the Upscaler and Render rows' help, the greyed Output row's help */
    const char *ups_help = nullptr, *render_help = nullptr, *out_off_help = nullptr;
};
/* pages 0-2 and 4: the rows that apply now (md_build_pages), with the item each one is (page 3 is built in menu.inc) */
static md_item g_md_rows[MD_PAGES][MD_MAX_ITEMS];
static int g_md_rowid[MD_PAGES][MD_MAX_ITEMS];
static volatile int g_md_rcount[MD_PAGES] = {};
/* page 3, the players' own XML patches: rows built at run time from the list the payload writes at launch (menu.inc
 * mx_build_rows; menu_preview.cpp fills samples). Every vals[] slot always points at a string. */
static md_item g_md_xitems[MD_MAX_ITEMS];
static volatile int g_md_xcount = 0;

static void md_page_set(int page, const int *ids, int n, const md_state &s)
{
    for (int i = 0; i < n && i < MD_MAX_ITEMS; i++)
    {
        const int id = ids[i];
        md_item it = MD_IT[id];
        const int v = s.v[id];
        if (id == IT_PRESET)
        {
            it.nvals = s.npresets;
            for (int j = 0; j < MD_MAX_VALS; j++)
                it.vals[j] = j <= s.npresets && s.preset_names[j] ? s.preset_names[j] : "";
            it.help = s.preset_help ? s.preset_help : "";
        }
        else if (id == IT_MODE)
            it.help = MD_MODE_HELP[v >= 0 && v <= MODE_OTHER ? v : 0];
        else if (id == IT_GEN)
            it.help = MD_GEN_HELP[v >= 0 && v <= GEN_FSR3 ? v : 0];
        else if (id == IT_HUD)
            it.help = MD_HUD_HELP[v >= 0 && v <= HUD_OTHER ? v : 0];
        else if (id == IT_SAVE)
            it.help = s.save_help ? s.save_help : "";
        else if (id == IT_OUTPUT)
        {
            const int o = v == OUT_4K ? OUT_4K : OUT_1440;
            it.help = MD_OUT_HELP[o][s.out_now >= 0 && s.out_now != o];
            if (s.out_off)
                it.greyed = true, it.help = s.out_off_help ? s.out_off_help : MD_OUT_OFF_HELP;
        }
        else if (id == IT_RENDER)
        {
            const int top = s.render_top > 0 && s.render_top < 3 ? s.render_top : 0;
            it.nvals = 3 - top;
            for (int j = 0; j < MD_MAX_VALS; j++)
                it.vals[j] = j < it.nvals ? MD_RENDER_VALS[top + j] : nullptr;
            if (s.render_off)
                it.greyed = true, it.help = s.pro && s.v[IT_UPSCALER] == UPS_PSSR
                                                ? (s.pro_p50 ? MD_RENDER_PSSR50_PRO_HELP
                                                   : s.pro_pnat ? MD_RENDER_PSSRNAT_PRO_HELP : MD_RENDER_PSSR_PRO_HELP)
                                                : MD_RENDER_OFF_HELP;
            else if (s.render_help)
                it.help = s.render_help;
        }
        else if (id == IT_UPSCALER) /* the ones past MD_UPS_PICK: shown only */
        {
            for (int j = 0; j < MD_MAX_VALS; j++)
                it.vals[j] = j < UPS_COUNT ? MD_UPS_NAMES[j] : nullptr;
            it.help = s.ups_help                  ? s.ups_help
                      : v == UPS_OFF && s.ups_stuck ? MD_UPS_STUCK_HELP
                                                    : MD_UPS_HELP[v >= 0 && v < UPS_COUNT ? v : UPS_OFF];
            if (s.ups_greyed)
                it.greyed = true;
            if (v == UPS_PSSR) /* PSSR kept by hand: shown, not changeable here */
                it.greyed = true;
        }
        else if (id == IT_TAAMODE) /* a Pro's Upscaler row: what runs now, or what the next launch runs */
        {
            const int now = s.pro_taa ? 2 : s.pro_p50 ? 1 : s.pro_pnat ? 3 : 0, pick = v >= 0 && v <= 3 ? v : 0;
            if (pick != now)
                it.help = MD_UPS_PRO_NEXT_HELP[pick][now];
            else if (pick == 2 && s.ups_help)
                it.help = s.ups_help; /* GAME TAA: the sizes it runs at now */
        }
        else if (id == IT_PROGFX) /* a Pro's Graphics row: with the upscaler picked for the next launch */
            it.help = (s.v[IT_TAAMODE] == 2 ? MD_PROGFX_TAA_HELP : MD_PROGFX_HELP)[v == 1 ? 1 : 0];
        g_md_rows[page][i] = it;
        g_md_rowid[page][i] = id;
    }
    g_md_rcount[page] = n < MD_MAX_ITEMS ? n : MD_MAX_ITEMS;
}
/* the four pages from the values: rows that do not apply now are left out (the character guard runs with MOTION and
 * LSFG in SDR, LSFG's rows show with LSFG, "LSFG in HDR" in HDR only) */
static void md_build_pages(const md_state &s)
{
    static const int MAIN[] = {IT_PRESET, IT_MODE, IT_GEN, IT_RCAS, IT_COLOR, IT_TUNING, IT_UPSCALE, IT_PATCHES};
    /* no Launch resolution row (2026-12-04): the game launches at its own size and RENDER RESOLUTION (Upscaling)
     * picks the render live - live changes only go down from the launch size, so a lower launch only took sizes
     * away. /data/ps5-fg/switches/profile-balanced / -fast / -perf set by hand still work (patches.inc); the menu clears them
     * when it writes the settings. */
    static const int PATCHES[] = {IT_OVERLAY, IT_BLUR, IT_LIGHTGFX, IT_SKIPINTRO, IT_WEATHER, IT_WSTORY, IT_FOV, IT_AUTO, IT_XML};
    const int npatches = (int)(sizeof(PATCHES) / sizeof(PATCHES[0]));
    const int gen = s.v[IT_GEN];
    int tuning[MD_MAX_ITEMS], n = 0;
    tuning[n++] = IT_HUD;
    if (gen != GEN_LSFG || s.hdr) /* MOTION, FSR3 and LSFG in HDR read the exact UI masks */
        tuning[n++] = IT_UIMASK;
    tuning[n++] = IT_SCENE;
    if (gen == GEN_LSFG || (gen == GEN_MOTION && !s.hdr))
        tuning[n++] = IT_GUARD;
    if (gen == GEN_LSFG)
        tuning[n++] = IT_FLOW;
    if (gen == GEN_LSFG && s.hdr)
        tuning[n++] = IT_LSFGHDR;
    if (gen != GEN_LSFG) /* LSFG always runs a frame later */
        tuning[n++] = IT_TIMING;
    tuning[n++] = IT_ANTILAG;
    /* the frame time graph: on every page but LSFG in HDR (experimental), whose eight rows fill it - the switch still
     * works there (/data/ps5-fg/switches/graph). Eight rows at most here, as before the Game patches page took nine */
    if (n < 7)
        tuning[n++] = IT_GRAPH;
    tuning[n++] = IT_SAVE;
    md_page_set(0, MAIN, (int)(sizeof(MAIN) / sizeof(MAIN[0])), s);
    md_page_set(1, tuning, n, s);
    md_page_set(2, PATCHES, npatches, s);
    /* no Render resolution row without the live render resolution in this session (another upscaler, or the hook
     * could not go in) */
    /* the Upscaling page: one Upscaler row. A Pro running PSSR 35% or the TAA mode: PSSR 35% / GAME TAA, next launch
     * (IT_TAAMODE); otherwise the main's OFF / GAME TAA, live. Every row is shown; one that cannot change now is
     * greyed with the reason (md_page_set) */
    int up[6], m = 0;
    const bool pro_row = s.pro && (s.pro_taa || s.v[IT_UPSCALER] == UPS_PSSR);
    up[m++] = pro_row ? IT_TAAMODE : IT_UPSCALER;
    if (pro_row) /* the Pro's graphics preset: PS5 (the default) or PS5 PRO, next launch (with GAME TAA too, TEST 5I) */
        up[m++] = IT_PROGFX;
    up[m++] = IT_OUTPUT;
    if (s.render_top >= 0)
        up[m++] = IT_RENDER, up[m++] = IT_LODBIAS; /* #195: texture detail, with the live render only */
    up[m++] = IT_ULKEEP;
    md_page_set(4, up, m, s);
}
/* the row an item is on (-1: not on that page now) */
static inline int md_row_of(int page, int id)
{
    for (int i = 0; page >= 0 && page < MD_PAGES && page != 3 && i < g_md_rcount[page]; i++)
        if (g_md_rowid[page][i] == id)
            return i;
    return -1;
}

/* what one picture of the menu shows */
struct md_view
{
    int page; /* 0 the main page, 1 tuning, 2 game patches, 3 your XML patches, 4 upscaling */
    int sel;
    int vals[MD_MAX_ITEMS]; /* the page's values, a row each */
    int real_fps, gen_fps;  /* < 0: still measuring */
    bool hdr;
    int theme = 0; /* the style (MD_THEME_NAMES): 0 the classic one (md_render_classic), the rest menu_themes.h */
};
/* the menu's styles, in the order Triangle steps through them (Square: back). The pick is kept as
 * /data/ps5-fg/switches/menu-style-<slug> (none: MD_THEME_DEFAULT; menu.inc) */
#define MD_THEMES 11
#define MD_THEME_DEFAULT 1 /* REFINED: a new install's style (owner, 2026-12-06) */
static const char *const MD_THEME_NAMES[MD_THEMES] = {"CLASSIC", "REFINED", "TILES",    "NEON MAX", "SUNSET", "CYBER",
                                                      "CLEAN",   "LUXE",    "TERMINAL", "AURORA",   "RACING"};
static const char *const MD_THEME_SLUGS[MD_THEMES] = {"classic", "refined", "tiles",    "neon-max", "sunset", "cyber",
                                                      "clean",   "luxe",    "terminal", "aurora",   "racing"};
static inline const md_item *md_page_items(int page, int *count)
{
    if (page == 3)
    {
        *count = g_md_xcount;
        return g_md_xitems;
    }
    const int p = page >= 0 && page < MD_PAGES ? page : 0;
    *count = g_md_rcount[p];
    return g_md_rows[p];
}

/* ---- small maths without libm ---- */
struct md_rgb
{
    float r, g, b;
};
static const md_rgb MD_MAG = {255, 47, 214}, MD_CYAN = {46, 230, 255}, MD_VIOLET = {150, 90, 255};
static const md_rgb MD_WHITE = {255, 255, 255};

static inline float md_clip01(float v)
{
    return v < 0.f ? 0.f : v > 1.f ? 1.f : v;
}
static inline float md_abs(float v)
{
    return v < 0.f ? -v : v;
}
static inline float md_max(float a, float b)
{
    return a > b ? a : b;
}
static inline float md_min(float a, float b)
{
    return a < b ? a : b;
}
static inline float md_sqrt(float v)
{
    return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(v)));
}
/* e^x for x <= 0 (0 below -30): 2^(x log2 e), a degree-5 polynomial for the fraction */
static inline float md_exp(float x)
{
    if (x < -30.f)
        return 0.f;
    const float t = x * 1.44269504f;
    int i = (int)t;
    if ((float)i > t)
        i--;
    const float f = t - (float)i;
    const float p =
        1.f + f * (0.69314718f + f * (0.24022651f + f * (0.05550411f + f * (0.00961813f + f * 0.00133336f))));
    union
    {
        uint32_t u;
        float v;
    } s;
    s.u = (uint32_t)(i + 127) << 23;
    return p * s.v;
}
static inline md_rgb md_mix(md_rgb a, md_rgb b, float t)
{
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}
/* the canvas being drawn: the menu's (MD_W x MD_H) or the stats overlay's (MS_W x MS_H); one drawing thread */
static int g_md_cw = MD_W, g_md_ch = MD_H;
/* signed distance to a rounded rectangle (centre, half extents, corner radius) */
static inline float md_sd_rrect(float px, float py, float cx, float cy, float hw, float hh, float r)
{
    const float qx = md_abs(px - cx) - (hw - r), qy = md_abs(py - cy) - (hh - r);
    const float ox = md_max(qx, 0.f), oy = md_max(qy, 0.f);
    return md_sqrt(ox * ox + oy * oy) + md_min(md_max(qx, qy), 0.f) - r;
}
/* the border gradient: magenta top-left -> violet -> cyan bottom-right */
static inline md_rgb md_grad(float px, float py)
{
    const float t = md_clip01(px / (float)g_md_cw * 0.55f + py / (float)g_md_ch * 0.45f);
    return t < 0.5f ? md_mix(MD_MAG, MD_VIOLET, t / 0.5f) : md_mix(MD_VIOLET, MD_CYAN, (t - 0.5f) / 0.5f);
}

/* ---- the canvas: MD_W x MD_H, premultiplied RGBA, 0..65535 = 0..1 ---- */
static inline void md_over(uint16_t *c, md_rgb k, float a)
{
    if (!(a > 0.0004f))
        return;
    if (a > 1.f)
        a = 1.f;
    const float s = a * (65535.f / 255.f), t = 1.f - a;
    c[0] = (uint16_t)(k.r * s + (float)c[0] * t + 0.5f);
    c[1] = (uint16_t)(k.g * s + (float)c[1] * t + 0.5f);
    c[2] = (uint16_t)(k.b * s + (float)c[2] * t + 0.5f);
    c[3] = (uint16_t)(a * 65535.f + (float)c[3] * t + 0.5f);
}
static inline uint16_t *md_px(uint16_t *cv, int x, int y)
{
    return cv + ((size_t)y * (size_t)g_md_cw + (size_t)x) * 4u;
}
static inline void md_box(int &x0, int &y0, int &x1, int &y1)
{
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > g_md_cw)
        x1 = g_md_cw;
    if (y1 > g_md_ch)
        y1 = g_md_ch;
}

/* ---- text ---- */
static uint32_t md_utf8(const char *&s)
{
    const uint8_t c = (uint8_t)*s++;
    if (c < 0x80)
        return c;
    int more = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
    uint32_t cp = more == 1 ? (c & 0x1Fu) : more == 2 ? (c & 0x0Fu) : (c & 0x07u);
    while (more-- > 0 && (*s & 0xC0) == 0x80)
        cp = (cp << 6) | ((uint8_t)*s++ & 0x3Fu);
    return cp;
}
static const mf_glyph *md_glyph(int font, uint32_t cp)
{
    const mf_font &f = g_mf_fonts[font];
    for (uint32_t i = f.first; i < (uint32_t)f.first + f.count; i++)
        if (g_mf_glyphs[i].cp == cp)
            return &g_mf_glyphs[i];
    return nullptr;
}
/* a string's width: advances plus the letter spacing between them (one line) */
static float md_text_w(int font, const char *s, float sp)
{
    float w = 0.f;
    int n = 0;
    while (*s && *s != '\n')
    {
        const mf_glyph *g = md_glyph(font, md_utf8(s));
        if (g)
            w += g->adv, n++;
    }
    return w + (n > 1 ? sp * (float)(n - 1) : 0.f);
}
/* s if it fits w px (one line, no letter spacing), else its start with "..." in out (cut between characters) */
static const char *md_fit(int font, const char *s, float w, char *out, size_t cap)
{
    if (md_text_w(font, s, 0.f) <= w)
        return s;
    size_t n = strlen(s);
    while (n > 0)
    {
        do /* back to a character's first byte */
            n--;
        while (n > 0 && ((unsigned char)s[n] & 0xc0) == 0x80);
        if (n + 4 > cap)
            continue;
        memcpy(out, s, n);
        memcpy(out + n, "...", 4);
        if (md_text_w(font, out, 0.f) <= w)
            return out;
    }
    return "...";
}
/* a row's label in capitals, as the values and titles are (2026-12-03: every text of the menu but the two help lines
 * is in capitals). ASCII letters only: the bytes of a longer UTF-8 character are left as they are. Rows built at run
 * time (presets, the players' XML patches) come through here too. */
static const char *md_caps(const char *s, char *out, size_t cap)
{
    size_t i = 0;
    for (; s[i] && i + 1 < cap; i++)
        out[i] = s[i] >= 'a' && s[i] <= 'z' ? (char)(s[i] - 32) : s[i];
    out[i] = 0;
    return out;
}
enum
{
    MD_PLAIN,
    MD_TITLE_GRAD, /* white -> pink downwards (the title) */
    MD_HGRAD,      /* g_md_hk0 -> g_md_hk1 from x g_md_hx0 to g_md_hx1 (menu_themes.h) */
    MD_VGRAD       /* g_md_vk0 -> g_md_vk1 from y g_md_vy0 to g_md_vy1 (menu_themes.h) */
};
static float g_md_text_a = 1.f; /* text opacity (md_stext's shadow) */
static float g_md_hx0 = 0.f, g_md_hx1 = 1.f, g_md_vy0 = 0.f, g_md_vy1 = 1.f;
static md_rgb g_md_hk0 = {255, 255, 255}, g_md_hk1 = {255, 255, 255}, g_md_vk0 = {255, 255, 255},
              g_md_vk1 = {255, 255, 255};
static float g_md_skew = 0.f; /* slanted text (menu_themes.h): px to the right a px above the baseline; 0 upright */
static void md_glyph_blit(uint16_t *cv, const mf_glyph *g, int ox, int oy, md_rgb k, int style, float base)
{
    for (int j = 0; j < g->h; j++)
    {
        const int y = oy + g->yoff + j;
        if (y < 0 || y >= g_md_ch)
            continue;
        md_rgb kk = k;
        if (style == MD_TITLE_GRAD)
            kk = md_mix(MD_WHITE, md_rgb{255, 170, 235}, md_clip01(((float)y + 0.5f - (MD_INSET + 50)) / 80.f));
        else if (style == MD_VGRAD)
            kk = md_mix(g_md_vk0, g_md_vk1, md_clip01(((float)y + 0.5f - g_md_vy0) / (g_md_vy1 - g_md_vy0)));
        /* slanted: the row moved right by a whole px and a fraction; each px gets its own coverage less the fraction
         * plus the fraction of the one before it (added, then drawn once: no lighter seams inside the strokes) */
        const float sh = g_md_skew != 0.f ? g_md_skew * (base - ((float)y + 0.5f)) : 0.f;
        const int si = (int)(sh + 64.f) - 64;
        const float sf = sh - (float)si;
        float carry = 0.f;
        md_rgb ck = kk;
        for (int i = 0; i <= g->w; i++)
        {
            const int x = ox + g->xoff + i + si;
            float a = 0.f;
            md_rgb kc = ck;
            if (i < g->w)
            {
                const uint32_t n = (uint32_t)(j * g->w + i);
                const uint32_t v = (g_mf_bits[g->off + (n >> 1)] >> ((n & 1u) * 4u)) & 15u;
                if (v)
                {
                    a = (float)v * (g_md_text_a / 15.f);
                    kc = style == MD_HGRAD ? md_mix(g_md_hk0, g_md_hk1,
                                                    md_clip01(((float)x + 0.5f - g_md_hx0) / (g_md_hx1 - g_md_hx0)))
                                           : kk;
                }
            }
            const float o = a * (1.f - sf) + carry;
            carry = a * sf, ck = kc;
            if (o > 0.f && x >= 0 && x < g_md_cw)
                md_over(md_px(cv, x, y), kc, o);
        }
    }
}
/* one line of text with its pen at (x, y) (left, ascender); returns the pen's end */
static float md_text(uint16_t *cv, int font, float x, float y, const char *s, md_rgb k, float sp, int style = MD_PLAIN)
{
    float pen = x;
    const float base = y + (float)g_mf_fonts[font].px * 0.76f; /* about the baseline: where slanted text stays put */
    while (*s && *s != '\n')
    {
        const mf_glyph *g = md_glyph(font, md_utf8(s));
        if (!g)
            continue;
        if (g->w)
            md_glyph_blit(cv, g, (int)(pen + 0.5f), (int)(y + 0.5f), k, style, base);
        pen += g->adv + sp;
    }
    return pen;
}
static void md_image(uint16_t *cv, const mf_image &im, int x, int y, md_rgb k, float amul)
{
    for (int j = 0; j < im.h; j++)
    {
        const int py = y + im.yoff + j;
        if (py < 0 || py >= g_md_ch)
            continue;
        for (int i = 0; i < im.w; i++)
        {
            const int px = x + im.xoff + i;
            const uint8_t v = im.a[j * im.w + i];
            if (v && px >= 0 && px < g_md_cw)
                md_over(md_px(cv, px, py), k, (float)v * (amul / 255.f));
        }
    }
}

/* ---- shapes ---- */
static void md_dot(uint16_t *cv, float cx, float cy, md_rgb k, float r)
{
    int x0 = (int)(cx - r - 2), y0 = (int)(cy - r - 2), x1 = (int)(cx + r + 3), y1 = (int)(cy + r + 3);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float dx = (float)x + 0.5f - cx, dy = (float)y + 0.5f - cy;
            md_over(md_px(cv, x, y), k, md_clip01(r + 0.5f - md_sqrt(dx * dx + dy * dy)));
        }
}
/* a horizontal hairline at y (anti-aliased over w px), between x0 and x1 (exclusive, pixel centres); fade: its ends
 * fade in and out over that many px */
static void md_hline(uint16_t *cv, float yl, float w, float xa, float xb, md_rgb k, float amul, bool grad,
                     float fade = 0.f)
{
    int x0 = (int)xa, y0 = (int)(yl - w - 1), x1 = (int)xb + 1, y1 = (int)(yl + w + 2);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
    {
        const float a = md_clip01(1.f - md_abs((float)y + 0.5f - yl) / w) * amul;
        if (a <= 0.f)
            continue;
        for (int x = x0; x < x1; x++)
        {
            const float px = (float)x + 0.5f;
            if (!(px > xa && px < xb))
                continue;
            const float f = fade > 0.f ? md_clip01(md_min(px - xa, xb - px) / fade) : 1.f;
            md_over(md_px(cv, x, y), grad ? md_grad(px, (float)y + 0.5f) : k, a * f * (2.f - f));
        }
    }
}
/* a rounded "pill" shape: outer glow (glow_a * e^(-d / glow_r)), fill, stroke - each optional (0) */
static void md_capsule(uint16_t *cv, float cx, float cy, float hw, float hh, float r, md_rgb k, float glow_a,
                       float glow_r, float fill_a, float stroke_a, float stroke_w)
{
    const float m = glow_a > 0.f ? glow_r * 7.f : 3.f;
    int x0 = (int)(cx - hw - m), y0 = (int)(cy - hh - m), x1 = (int)(cx + hw + m + 1), y1 = (int)(cy + hh + m + 1);
    md_box(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            const float d = md_sd_rrect((float)x + 0.5f, (float)y + 0.5f, cx, cy, hw, hh, r);
            uint16_t *c = md_px(cv, x, y);
            if (glow_a > 0.f && d > 0.f)
                md_over(c, k, glow_a * md_exp(-d / glow_r));
            if (fill_a > 0.f)
                md_over(c, k, md_clip01(0.5f - d) * fill_a);
            if (stroke_a > 0.f)
                md_over(c, k, md_clip01(1.f - md_abs(d + stroke_w) / stroke_w) * stroke_a);
        }
}

/* an outlined triangle pointing up (the Triangle button), r: from its centre to a corner */
static void md_tri_ring(uint16_t *cv, float cx, float cy, float r, float th, md_rgb k, float amul)
{
    int x0 = (int)(cx - r - th - 2), y0 = (int)(cy - r - th - 2), x1 = (int)(cx + r + th + 3), y1 = (int)(cy + r + th + 3);
    md_box(x0, y0, x1, y1);
    const float k3 = 1.7320508f, s = r * 0.8660254f; /* s: half a side */
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
        {
            /* an equilateral triangle's distance (y up, its centre at 0) */
            float px = md_abs((float)x + 0.5f - cx) - s, py = (cy - ((float)y + 0.5f)) + s / k3;
            if (px + k3 * py > 0.f)
            {
                const float nx = (px - k3 * py) * 0.5f, ny = (-k3 * px - py) * 0.5f;
                px = nx, py = ny;
            }
            px -= px < -2.f * s ? -2.f * s : px > 0.f ? 0.f : px;
            const float d = md_sqrt(px * px + py * py) * (py < 0.f ? 1.f : -1.f);
            md_over(md_px(cv, x, y), k, md_clip01(th * 0.5f + 0.5f - md_abs(d)) * amul);
        }
}
/* what Triangle does: the style's name after the button, right-aligned at xr (a capsule around it when cap_a > 0);
 * returns its left edge */
static float md_style_hint(uint16_t *cv, const md_view &v, float xr, float yf, md_rgb tri, md_rgb text, md_rgb cap,
                           float cap_a)
{
    const char *name = MD_THEME_NAMES[v.theme >= 0 && v.theme < MD_THEMES ? v.theme : 0];
    const float tw = md_text_w(MF_FOOT, name, 3.f), w = tw + 62.f, x0 = xr - w, cy = yf + 14.f;
    if (cap_a > 0.f)
        md_capsule(cv, x0 + w / 2.f, cy, w / 2.f, 22.f, 22.f, cap, 0.f, 1.f, 0.f, cap_a, 0.8f);
    md_tri_ring(cv, x0 + 26.f, cy + 1.5f, 11.f, 2.6f, tri, 1.f);
    md_text(cv, MF_FOOT, x0 + 46.f, yf, name, text, 3.f);
    return x0;
}

/* ---- the menu ---- */
static void md_render_classic(uint16_t *cv, const md_view &v)
{
    /* the panel, in one pass from transparent: outer glow, translucent body, top sheen, gradient border */
    g_md_cw = MD_W, g_md_ch = MD_H;
    const float cx = MD_W / 2.f, cy = MD_H / 2.f, hw = MD_W / 2.f - MD_INSET, hh = MD_H / 2.f - MD_INSET;
    const md_rgb BODY0 = {27, 15, 51}, BODY1 = {10, 18, 34};
    for (int y = 0; y < MD_H; y++)
    {
        const float py = (float)y + 0.5f;
        const md_rgb body = md_mix(BODY0, BODY1, py / MD_H);
        const float sheen = md_clip01(1.f - (py - MD_INSET) / 220.f) * 0.05f;
        /* well inside the border (d < -3.5: no glow, no stroke) a row is one colour: worked out once */
        uint16_t in[4] = {0, 0, 0, 0};
        md_over(in, body, 0.88f);
        md_over(in, MD_WHITE, sheen);
        uint16_t *const row = md_px(cv, 0, y);
        /* the pixel at x, unless it is well inside the border (d < -3.5): then false and nothing written */
        auto edge = [&](int x) {
            const float px = (float)x + 0.5f;
            const float d = md_sd_rrect(px, py, cx, cy, hw, hh, MD_RAD);
            if (d < -3.5f)
                return false;
            uint16_t *c = row + 4 * x;
            c[0] = c[1] = c[2] = c[3] = 0;
            if (d > 100.f)
                return true;
            const md_rgb gr = md_grad(px, py);
            if (d > 0.f)
                md_over(c, gr, 0.55f * md_exp(-d / 11.f));
            const float inside = md_clip01(0.5f - d);
            if (inside > 0.f)
            {
                md_over(c, body, inside * 0.88f);
                md_over(c, MD_WHITE, inside * sheen);
            }
            md_over(c, gr, md_clip01(1.f - md_abs(d + 1.5f) / 1.5f));
            return true;
        };
        /* the panel is convex, so a row's inside is one run: the edge pixels from the left and from the right up to it,
         * then the run in one colour (V0.9 TEST 10: the distance was worked out for all 1.2 M pixels on every redraw,
         * about half of the menu's drawing time - the picture is the same) */
        int x0 = 0;
        while (x0 < MD_W && edge(x0))
            x0++;
        if (x0 == MD_W)
            continue;
        int x1 = MD_W - 1;
        while (x1 > x0 && edge(x1))
            x1--;
        for (int x = x0; x <= x1; x++)
            memcpy(row + 4 * x, in, 8);
    }

    /* header: title, subtitle, sparkle */
    const float L = MD_L;
    md_text(cv, MF_TITLE, L, MD_INSET + 34, "PS5-MVFG", MD_WHITE, 3.f, MD_TITLE_GRAD);
    md_text(cv, MF_SUB, L + 2, MD_INSET + 136,
            v.page == 4   ? "UPSCALING"
            : v.page == 3 ? "YOUR XML PATCHES"
            : v.page == 2 ? "GAME PATCHES"
            : v.page == 1 ? "TUNING"
                          : "FRAME GEN  ·  " MD_VERSION,
            MD_MAG, 7.f);
    const int sx = MD_W - MD_INSET - 150, sy = MD_INSET + 26;
    md_image(cv, g_mf_glow, sx, sy, MD_MAG, 0.9f);
    md_text(cv, MF_SPARK, (float)sx, (float)sy, "✦", md_rgb{255, 120, 230}, 0.f);

    /* status chips: real fps, generated fps, the output format */
    {
        const float y = MD_INSET + 196;
        char s[32];
        float x = L;
        md_dot(cv, x + 8, y + 15, MD_CYAN, 7);
        if (v.real_fps >= 0)
            snprintf(s, sizeof(s), "%d REAL", v.real_fps);
        else
            snprintf(s, sizeof(s), "-- REAL");
        x = md_text(cv, MF_STAT, x + 26, y, s, md_rgb{200, 230, 245}, 2.f) + 44.f;
        md_dot(cv, x + 8, y + 15, MD_MAG, 7);
        if (v.gen_fps >= 0)
            snprintf(s, sizeof(s), "%d GEN", v.gen_fps);
        else
            snprintf(s, sizeof(s), "-- GEN");
        x = md_text(cv, MF_STAT, x + 26, y, s, md_rgb{245, 205, 235}, 2.f) + 56.f;
        md_text(cv, MF_STAT, x, y, v.hdr ? "HDR 10-BIT" : "SDR 8-BIT", md_rgb{150, 158, 190}, 2.f);
    }
    md_hline(cv, MD_INSET + 252, 1.2f, L - 10, MD_W - L + 10, MD_WHITE, 0.7f, true);

    /* the rows (nine fit at 71 px a row, eight at 80, seven at 90, six at the mock-up's 98) */
    int count = 0;
    const md_item *items = md_page_items(v.page, &count);
    if (count > MD_MAX_ITEMS)
        count = MD_MAX_ITEMS;
    const float row_h = count > 8 ? 71.f : count > 7 ? 80.f : count > 6 ? 90.f : (float)MD_ROW_H;
    for (int i = 0; i < count; i++)
    {
        const md_item &it = items[i];
        const float ry = MD_Y0 + (float)i * row_h, rc = ry + row_h / 2.f;
        const bool sel = i == v.sel;
        if (sel) /* a glowing magenta capsule */
        {
            const float chw = MD_W / 2.f - MD_INSET - 22, chh = row_h / 2.f - 8, cr = (row_h - 16) / 2.f;
            md_capsule(cv, MD_W / 2.f, rc, chw, chh, cr, MD_MAG, 0.45f, 8.f, 0.f, 0.f, 1.f);
            md_capsule(cv, MD_W / 2.f, rc, chw, chh, cr, MD_MAG, 0.f, 1.f, 0.16f, 1.f, 1.f);
        }
        else if (i < count - 1) /* separators */
            md_hline(cv, ry + row_h, 0.8f, L, MD_W - L, MD_WHITE, 0.07f, false);
        const md_rgb ic = sel ? MD_MAG : (i % 2 == 0 ? md_rgb{120, 200, 255} : md_rgb{200, 140, 255});
        md_text(cv, MF_ICON, L + 4, rc - 30, it.icon, ic, 0.f);
        const int lf = sel ? MF_ROWB : MF_ROW;
        const md_rgb lc = it.greyed ? md_rgb{120, 126, 150} : sel ? MD_WHITE : md_rgb{226, 230, 242};
        const float rx_end = MD_W - L + 6, lx = L + 82;
        char cut[128], caps[128];
        const char *const label = md_caps(it.label, caps, sizeof(caps));
        if (!it.nvals)
        {
            const bool chev = !it.info && strcmp(it.icon, "←") != 0; /* "Back" and information rows have none */
            md_text(cv, lf, lx, rc - 26, md_fit(lf, label, rx_end - (chev ? 48.f : 0.f) - lx, cut, sizeof(cut)), lc,
                    0.f);
            if (chev)
                md_text(cv, MF_CHEV, rx_end - 28, rc - 34, "›", md_rgb{220, 226, 240}, 0.f);
            continue;
        }
        int vi = v.vals[i];
        const bool shown_only = vi == it.nvals && vi < MD_MAX_VALS && it.vals[vi] && it.vals[vi][0];
        if (vi < 0 || (vi >= it.nvals && !shown_only))
            vi = 0;
        const char *s = it.vals[vi] ? it.vals[vi] : "";
        const bool on = !shown_only && !it.greyed && strcmp(s, "OFF") != 0 && strcmp(s, "UNAVAILABLE") != 0;
        const md_rgb col = on ? MD_CYAN : md_rgb{138, 144, 168};
        const float tw = md_text_w(MF_PILL, s, 2.f);
        float pw = (float)(int)(tw + 70.f + (sel ? 36.f : 0.f));
        if (pw < 150.f)
            pw = 150.f;
        /* a long name stays whole on its selected row (V0.10 TEST 2: "Story Mode Weather Fix"): the regular face in place
         * of the bold one, and the selected pill only as wide as its knob and value need. Rows that fit are as before. */
        int lfw = lf;
        if (sel && md_text_w(lf, label, 0.f) > rx_end - pw - 20.f - lx)
        {
            lfw = MF_ROW;
            const float need = md_text_w(MF_ROW, label, 0.f);
            if (need > rx_end - pw - 20.f - lx)
                pw = (float)(int)md_max(tw + 82.f, rx_end - 20.f - lx - need);
        }
        const float pcx = rx_end - pw / 2.f;
        md_text(cv, lfw, lx, rc - 26, md_fit(lfw, label, rx_end - pw - 20.f - lx, cut, sizeof(cut)), lc, 0.f);
        md_capsule(cv, pcx, rc, pw / 2.f, 30.f, 30.f, col, on ? 0.35f : 0.f, 7.f, on ? 0.14f : 0.06f, 1.f, 1.f);
        float tx;
        if (sel) /* the knob */
        {
            md_capsule(cv, pcx, rc, pw / 2.f, 30.f, 30.f, MD_MAG, 0.f, 1.f, 0.22f, 0.f, 1.f);
            md_dot(cv, pcx - pw / 2.f + 30.f, rc, MD_MAG, 13.f);
            tx = pcx - pw / 2.f + 56.f;
        }
        else
            tx = pcx - tw / 2.f;
        md_text(cv, MF_PILL, tx, rc - 19, s, on ? md_rgb{235, 252, 255} : col, 2.f);
    }

    /* help (up to two lines), footer: credit with the X logo, what Circle does */
    {
        const char *h = (v.sel >= 0 && v.sel < count && items[v.sel].help) ? items[v.sel].help : "";
        float y = MD_Y0 + (float)count * row_h + 26.f;
        for (int line = 0; line < 2 && *h; line++, y += 36.f)
        {
            md_text(cv, MF_HELP, L, y, h, md_rgb{154, 163, 192}, 0.f);
            while (*h && *h != '\n')
                h++;
            if (*h == '\n')
                h++;
        }
    }
    const float yf = MD_H - MD_INSET - 62;
    const md_rgb FOOT = {125, 132, 163};
    const float xl = L + md_text_w(MF_FOOT, "MENU BY", 4.f) + 18.f;
    md_text(cv, MF_FOOT, L, yf, "MENU BY", FOOT, 4.f);
    md_image(cv, g_mf_xlogo, (int)(xl + 0.5f), (int)yf + 3, md_rgb{200, 206, 225}, 1.f);
    md_text(cv, MF_FOOT, xl + MF_XLOGO_BOX + 14, yf, "@SWORD_PDF", md_rgb{190, 196, 220}, 3.f);
    const char *hint = v.page ? "○  BACK" : "○  CLOSE";
    const float hw_ = md_text_w(MF_FOOT, hint, 2.f) + 36.f;
    md_capsule(cv, MD_W - L - hw_ / 2.f + 6.f, yf + 14.f, hw_ / 2.f, 22.f, 22.f, FOOT, 0.f, 1.f, 0.f, 0.8f, 0.8f);
    md_text(cv, MF_FOOT, MD_W - L - hw_ + 24.f, yf, hint, md_rgb{160, 168, 196}, 2.f);
    md_style_hint(cv, v, MD_W - L - hw_ + 6.f - 14.f, yf, md_rgb{90, 226, 190}, md_rgb{160, 168, 196}, FOOT, 0.8f);
}

#include "menu_themes.h"
/* the menu in the style picked (v.theme) */
static void md_render(uint16_t *cv, const md_view &v)
{
    switch (v.theme)
    {
    case 1:
    case 2:
    case 3:
        md_render_glass(cv, v, v.theme - 1); /* REFINED, TILES, NEON MAX */
        break;
    case 4:
        md_render_sunset(cv, v);
        break;
    case 5:
        md_render_cyber(cv, v);
        break;
    case 6:
        md_render_clean(cv, v);
        break;
    case 7:
        md_render_luxe(cv, v);
        break;
    case 8:
        md_render_terminal(cv, v);
        break;
    case 9:
        md_render_aurora(cv, v);
        break;
    case 10:
        md_render_racing(cv, v);
        break;
    default:
        md_render_classic(cv, v);
    }
}

/* ---- the stats overlay (top left): small text only - real and total fps, CPU temperature and use, GPU temperature
 * and clock, fan, APU power. The sensors are read the way PrefBar (X1NONs/PrefBar, GPL-3.0) reads them (menu.inc);
 * the fps are our own counts: real = the game's frames shown, total = everything shown (real + generated). ---- */
#define MS_W 384
#define MS_H 256
#define MS_TX0 0u /* the region's first tile: the top-left corner */
#define MS_TY0 0u
#define MS_TW (MS_W / 128u)
#define MS_TH (MS_H / 128u)
#define MS_BTX0 (MD_BUF_TPR - MS_TW) /* the status banner's first tile: the top-right corner (owner, 2026-12-04: where
                                       * the console's own notifications show) */
struct md_stats_view
{
    int real_fps, total_fps; /* < 0: measuring */
    int cpu_c, gpu_c;        /* temperatures (C); < 0: not available */
    int cpu_pct;             /* CPU use over all 8 cores; < 0: not available */
    int gpu_mhz;             /* GPU clock; < 0: not available */
    int fan_pct;             /* fan duty; < 0: not available */
    int power_w;             /* APU (SoC) power, watts; < 0: not available */
    int lag_ms = -1;         /* a real frame done on the GPU -> its flip into VideoOut, the last second's average */
    int shown_ms = -1;       /* ... -> it shown (VideoOut's flip status); < 0: not known */
    /* the status banner (2026-12-03): one or two lines above the readings, in capitals (MF_STAT has no small
     * letters) - "FRAME GEN STARTING", "APPLYING RESOLUTION"... nullptr: none. rows: the readings are drawn too. */
    const char *note1 = nullptr, *note2 = nullptr;
    bool rows = true;
    bool right = false; /* the banner's lines against the picture's right edge (the banner alone, top right) */
    /* the frame time graph (2026-12-05, Tuning > Frame time graph): when set, the fps row, then the graph and its
     * MAX / SPIKES row in place of the readings. ft: the time between two frames on screen (VideoOut's flip status),
     * in 10 us units, oldest first; slot_ms: the output's refresh interval (the grid lines) */
    const uint16_t *ft = nullptr;
    int ft_n = 0;
    float slot_ms = 1000.f / 120.f;
};
/* white, amber when warm, red when hot */
static md_rgb md_level_col(int v, int warn, int hot)
{
    return v >= hot ? md_rgb{255, 92, 110} : v >= warn ? md_rgb{255, 196, 96} : md_rgb{242, 244, 250};
}
static void md_num(char *s, size_t n, int v, const char *unit)
{
    if (v < 0)
        snprintf(s, n, "--");
    else
        snprintf(s, n, "%d%s", v, unit);
}
/* text with a soft dark shadow (readable over bright scenes); returns the pen's end */
static float md_stext(uint16_t *cv, float x, float y, const char *s, md_rgb k)
{
    g_md_text_a = 0.55f;
    md_text(cv, MF_STAT, x + 2.f, y + 2.f, s, md_rgb{0, 0, 0}, 1.f);
    g_md_text_a = 1.f;
    return md_text(cv, MF_STAT, x, y, s, k, 1.f);
}
/* the frame time graph: a bar a frame on screen, newest on the right, 4 refresh slots tall (33 ms at 120 Hz; longer
 * ones reach the top), grid lines a slot apart. A bar's colour against the window's usual interval (its most common
 * 0.5 ms bin): cyan up to 1.25x, amber up to 1.75x, red over (a frame held a vblank more at 120 Hz: 16.7 vs 8.3 ms).
 * Below it the window's longest interval and its SPIKES: intervals over 1.5x the usual one. */
#define MS_GRAPH_MAX 336 /* bars: the picture's width less its margins (2.8 s at 120 Hz) */
static void md_ft_graph(uint16_t *cv, const md_stats_view &v, float x0, float y, float line)
{
    const md_rgb LABEL = {176, 182, 204}, VAL = {242, 244, 250}, CYAN = {110, 220, 255}, AMBER = {255, 196, 96},
                 RED = {255, 92, 110};
    const int gx0 = (int)x0, gx1 = gx0 + MS_GRAPH_MAX, gy0 = (int)y, gy1 = MS_H - (int)line - 6;
    const float slot = v.slot_ms > 2.f && v.slot_ms < 50.f ? v.slot_ms : 1000.f / 120.f;
    const float px_ms = (float)(gy1 - gy0) / (4.f * slot);
    for (int yy = gy0; yy < gy1; yy++) /* a dark backing: readable over bright scenes */
        for (int xx = gx0; xx < gx1; xx++)
            md_over(md_px(cv, xx, yy), md_rgb{0, 0, 0}, 0.5f);
    for (int k = 1; k < 4; k++) /* a line a refresh slot: 8.3 / 16.7 / 25 ms at 120 Hz */
    {
        const int gy = gy1 - (int)((float)k * slot * px_ms + 0.5f);
        for (int xx = gx0; xx < gx1; xx++)
            md_over(md_px(cv, xx, gy), md_rgb{255, 255, 255}, k == 1 ? 0.30f : 0.16f);
    }
    const int n = v.ft && v.ft_n > 0 ? (v.ft_n < MS_GRAPH_MAX ? v.ft_n : MS_GRAPH_MAX) : 0;
    const uint16_t *ft = n ? v.ft + (v.ft_n - n) : nullptr;
    uint16_t hist[81] = {};
    int maxv = 0;
    for (int i = 0; i < n; i++)
    {
        const int b = ft[i] / 50; /* 0.5 ms bins (10 us units) */
        hist[b < 80 ? b : 80]++;
        maxv = ft[i] > maxv ? ft[i] : maxv;
    }
    int mode = 0;
    for (int b = 1; b < 80; b++)
        mode = hist[b] > hist[mode] ? b : mode;
    const float usual = n ? ((float)mode + 0.5f) * 0.5f : slot;
    /* two passes: the usual bars (a faint fill under a bright 2 px top - the line to follow), then the slow ones over
     * them, solid and 3 px wide (a 1 px bar is a hair on a 4K screen) */
    int spikes = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n; i++)
        {
            const float ms = (float)ft[i] / 100.f;
            const bool slow = ms > usual * 1.25f;
            if (slow != (pass == 1))
                continue;
            const md_rgb k = !slow ? CYAN : ms <= usual * 1.75f ? AMBER : RED;
            spikes += pass == 1 && ms > usual * 1.5f;
            int h = (int)(ms * px_ms + 0.5f);
            h = h < 2 ? 2 : h > gy1 - gy0 ? gy1 - gy0 : h;
            const int xc = gx1 - n + i;
            for (int xx = slow ? xc - 1 : xc; xx <= (slow ? xc + 1 : xc); xx++)
            {
                if (xx < gx0 || xx >= gx1)
                    continue;
                for (int yy = gy1 - h; yy < gy1; yy++)
                    md_over(md_px(cv, xx, yy), k, slow ? 0.95f : yy < gy1 - h + 2 ? 1.f : 0.22f);
            }
        }
    /* MAX 17 MS   SPIKES 3 (whole ms: 8 / 17 / 25 / 33 at 120 Hz) */
    char s[32];
    const float ty = (float)MS_H - line;
    float x = md_stext(cv, x0, ty, "MAX", LABEL) + 9.f;
    if (n)
        snprintf(s, sizeof(s), "%d MS", (maxv + 50) / 100);
    else
        snprintf(s, sizeof(s), "--");
    x = md_stext(cv, x, ty, s, n && (float)maxv / 100.f > usual * 1.5f ? RED : n ? VAL : LABEL) + 24.f;
    x = md_stext(cv, x, ty, "SPIKES", LABEL) + 9.f;
    md_num(s, sizeof(s), n ? spikes : -1, "");
    md_stext(cv, x, ty, s, spikes ? RED : n ? VAL : LABEL);
}
static void md_render_stats(uint16_t *cv, const md_stats_view &v)
{
    g_md_cw = MS_W, g_md_ch = MS_H;
    memset(cv, 0, (size_t)MS_W * MS_H * 8u);
    const md_rgb LABEL = {176, 182, 204}, VAL = {242, 244, 250};
    const float x0 = 24.f, gap = 9.f, line = 34.f; /* a small margin from the screen's corner */
    char s[32];
    float y = 18.f;
    /* a banner line's pen: the margin from the left, or as far from the right edge (its shadow inside the picture) */
    const auto bx = [&](const char *s) { return v.right ? (float)MS_W - x0 - 2.f - md_text_w(MF_STAT, s, 1.f) : x0; };
    if (v.note1 && v.note1[0]) /* the status banner: pink like the menu's title line, its second line in the label grey */
    {
        md_stext(cv, bx(v.note1), y, v.note1, md_rgb{255, 120, 230});
        y += line;
        if (v.note2 && v.note2[0])
        {
            md_stext(cv, bx(v.note2), y, v.note2, LABEL);
            y += line;
        }
        y += 6.f;
    }
    if (!v.rows)
        return;
    /* 40 REAL   120 TOTAL */
    md_num(s, sizeof(s), v.real_fps, "");
    float x = md_stext(cv, x0, y, s, VAL) + gap;
    x = md_stext(cv, x, y, "REAL", LABEL) + 3.f * gap;
    md_num(s, sizeof(s), v.total_fps, "");
    x = md_stext(cv, x, y, s, VAL) + gap;
    md_stext(cv, x, y, "TOTAL", LABEL);
    if (v.ft) /* the frame time graph in place of the readings */
    {
        md_ft_graph(cv, v, x0, y + line + 4.f, line);
        return;
    }
    /* the rows in three columns: label, temperature / duty, use / clock */
    const float c1 = x0 + 80.f, c2 = c1 + 96.f;
    /* CPU 63°C 47% */
    y += line;
    md_stext(cv, x0, y, "CPU", LABEL);
    md_num(s, sizeof(s), v.cpu_c, "°C");
    md_stext(cv, c1, y, s, v.cpu_c < 0 ? LABEL : md_level_col(v.cpu_c, 70, 85));
    md_num(s, sizeof(s), v.cpu_pct, "%");
    md_stext(cv, c2, y, s, VAL);
    /* GPU 71°C 2230 MHZ */
    y += line;
    md_stext(cv, x0, y, "GPU", LABEL);
    md_num(s, sizeof(s), v.gpu_c, "°C");
    md_stext(cv, c1, y, s, v.gpu_c < 0 ? LABEL : md_level_col(v.gpu_c, 70, 85));
    md_num(s, sizeof(s), v.gpu_mhz, " MHZ");
    md_stext(cv, c2, y, s, VAL);
    /* FAN 38% */
    y += line;
    md_stext(cv, x0, y, "FAN", LABEL);
    md_num(s, sizeof(s), v.fan_pct, "%");
    md_stext(cv, c1, y, s, v.fan_pct < 0 ? LABEL : md_level_col(v.fan_pct, 70, 90));
    /* APU 212 W (sceKernelGetSocPowerConsumption: its 8 lanes in mW, summed as PrefBar does, which calls it the SoC /
     * APU power) */
    y += line;
    md_stext(cv, x0, y, "APU", LABEL);
    md_num(s, sizeof(s), v.power_w, " W");
    md_stext(cv, c1, y, s, v.power_w < 0 ? LABEL : VAL);
    /* LAG 8 MS / DISP 20 MS: our part of the delay - a real frame done -> its flip queued, and -> it on screen. Two
     * rows: on one, a two-digit LAG ran into DISP ("LAG 21 MSDISP --", owner's screenshot, V0.10 TEST 3) and DISP's
     * value would not fit the overlay's width after it */
    y += line;
    if (y + line <= (float)MS_H)
    {
        md_stext(cv, x0, y, "LAG", LABEL);
        md_num(s, sizeof(s), v.lag_ms, " MS");
        md_stext(cv, c1, y, s, v.lag_ms < 0 ? LABEL : VAL);
    }
    y += line;
    if (y + line <= (float)MS_H)
    {
        md_stext(cv, x0, y, "DISP", LABEL);
        md_num(s, sizeof(s), v.shown_ms, " MS");
        md_stext(cv, c1, y, s, v.shown_ms < 0 ? LABEL : VAL);
    }
}

/* ---- the display layout ---- */
static uint32_t g_md_dx[128], g_md_dy[128];
static void md_init_tiling(void)
{
    for (uint32_t i = 0; i < 128; i++)
    {
        g_md_dx[i] = ((i << 2) & 0x0Cu) ^ ((i << 5) & 0x380u) ^ ((i << 4) & 0x400u) ^ ((i << 6) & 0x800u) ^
                     ((i << 9) & 0xA000u);
        g_md_dy[i] = ((i << 4) & 0x70u) ^ ((i << 5) & 0xF00u) ^ ((i << 9) & 0x1000u) ^ ((i << 8) & 0x4000u);
    }
}
/* a region texel's index in tile-ordered picture arrays (tw tiles a row, MD_TILE_TEXELS each) */
static inline uint32_t md_tile_index(uint32_t x, uint32_t y, uint32_t tw)
{
    return ((y >> 7) * tw + (x >> 7)) * MD_TILE_TEXELS + ((g_md_dx[x & 127] ^ g_md_dy[y & 127]) >> 2);
}
/* a picture blended into the display buffers: its tiles, and its arrays in the display format (md_convert) */
struct md_layer
{
    uint32_t tx0, ty0, tw, th; /* its first tile and tile counts in the display buffer (30 tiles a row) */
    const uint32_t *col;
    const uint8_t *alpha;
    bool hdr;
};

/* the canvas -> the menu arrays in the display format. col: MD_TILES * MD_TILE_TEXELS texels; alpha: as many bytes
 * (HDR only; SDR keeps alpha in the texel's top byte) */
static void md_convert(const uint16_t *cv, uint32_t *col, uint8_t *alpha, bool hdr, uint32_t w = MD_W,
                       uint32_t h = MD_H)
{
    const uint32_t tw = w / 128u;
    for (uint32_t y = 0; y < h; y++)
    {
        const uint16_t *c = cv + (size_t)y * w * 4u;
        uint64_t last_key = ~0ull; /* the previous texel of the row: most of the panel repeats along a row */
        uint32_t last_col = 0;
        uint8_t last_a = 0;
        for (uint32_t x = 0; x < w; x++, c += 4)
        {
            const uint32_t idx = md_tile_index(x, y, tw);
            if (hdr)
            {
                uint64_t key;
                memcpy(&key, c, 8);
                if (key == last_key)
                {
                    col[idx] = last_col;
                    alpha[idx] = last_a;
                    continue;
                }
                last_key = key;
            }
            const uint32_t a8 = ((uint32_t)c[3] * 255u + 32767u) / 65535u;
            if (!hdr)
            {
                uint32_t r = ((uint32_t)c[0] * 255u + 32767u) / 65535u, g = ((uint32_t)c[1] * 255u + 32767u) / 65535u,
                         b = ((uint32_t)c[2] * 255u + 32767u) / 65535u;
                col[idx] = r | (g << 8) | (b << 16) | (a8 << 24);
                continue;
            }
            if (!a8)
            {
                col[idx] = last_col = 0;
                alpha[idx] = last_a = 0;
                continue;
            }
            /* unpremultiply -> sRGB code -> linear -> BT.2020 -> PQ code, premultiplied again */
            const float inv = 255.f / (float)c[3];
            float lin[3];
            for (int k = 0; k < 3; k++)
            {
                int code = (int)((float)c[k] * inv + 0.5f);
                lin[k] = g_mf_srgb_lin[code < 0 ? 0 : code > 255 ? 255 : code];
            }
            const float l2020[3] = {0.6274f * lin[0] + 0.3293f * lin[1] + 0.0433f * lin[2],
                                    0.0691f * lin[0] + 0.9195f * lin[1] + 0.0114f * lin[2],
                                    0.0164f * lin[0] + 0.0880f * lin[1] + 0.8956f * lin[2]};
            uint32_t pq[3];
            for (int k = 0; k < 3; k++)
            {
                const int i = (int)(md_sqrt(md_clip01(l2020[k])) * 4095.f + 0.5f);
                pq[k] = (uint32_t)g_mf_pq[i > 4095 ? 4095 : i] * a8 / 255u;
            }
            col[idx] = last_col = pq[0] | (pq[1] << 10) | (pq[2] << 20);
            alpha[idx] = last_a = (uint8_t)a8;
        }
    }
}

/* the FM radio mod's picture (fmradio.inc) -> our display format, texel for texel (both in the display buffers' tile
 * order). Its texels: premultiplied 8-bit sRGB, either widened to 10 bits in a 2:10:10:10 word (src_wide; the radio's
 * "HDR", which is still sRGB codes) or RGBA8, with the alpha in its own byte array. Out as md_convert's: RGBA8 with
 * the alpha on top (SDR), or PQ BT.2020 premultiplied + an alpha byte (HDR) - so it shows at our menu's brightness. */
static void md_convert_fm(const uint32_t *src, const uint8_t *src_a, size_t texels, bool src_wide, uint32_t *col,
                          uint8_t *alpha, bool hdr)
{
    uint32_t last_key = 0, last_col = 0;
    uint8_t last_ka = 0;
    bool have_last = false;
    for (size_t i = 0; i < texels; i++)
    {
        const uint32_t a8 = src_a[i];
        if (!a8)
        {
            col[i] = 0;
            if (hdr)
                alpha[i] = 0;
            continue;
        }
        const uint32_t w = src[i];
        const uint32_t r = src_wide ? (w & 0x3ffu) >> 2 : w & 0xffu, g = src_wide ? ((w >> 10) & 0x3ffu) >> 2 : (w >> 8) & 0xffu,
                       b = src_wide ? ((w >> 20) & 0x3ffu) >> 2 : (w >> 16) & 0xffu;
        if (!hdr)
        {
            col[i] = (r > a8 ? a8 : r) | ((g > a8 ? a8 : g) << 8) | ((b > a8 ? a8 : b) << 16) | (a8 << 24);
            continue;
        }
        const uint32_t key = r | (g << 8) | (b << 16);
        if (have_last && key == last_key && (uint8_t)a8 == last_ka) /* text and panels repeat along the rows */
        {
            col[i] = last_col;
            alpha[i] = (uint8_t)a8;
            continue;
        }
        /* unpremultiply -> sRGB code -> linear -> BT.2020 -> PQ code, premultiplied again (as md_convert) */
        const uint32_t c8[3] = {r, g, b};
        float lin[3];
        for (int k = 0; k < 3; k++)
        {
            const uint32_t code = (c8[k] * 255u + a8 / 2u) / a8;
            lin[k] = g_mf_srgb_lin[code > 255u ? 255u : code];
        }
        const float l2020[3] = {0.6274f * lin[0] + 0.3293f * lin[1] + 0.0433f * lin[2],
                                0.0691f * lin[0] + 0.9195f * lin[1] + 0.0114f * lin[2],
                                0.0164f * lin[0] + 0.0880f * lin[1] + 0.8956f * lin[2]};
        uint32_t pq[3];
        for (int k = 0; k < 3; k++)
        {
            const int j = (int)(md_sqrt(md_clip01(l2020[k])) * 4095.f + 0.5f);
            pq[k] = (uint32_t)g_mf_pq[j > 4095 ? 4095 : j] * a8 / 255u;
        }
        col[i] = last_col = pq[0] | (pq[1] << 10) | (pq[2] << 20);
        alpha[i] = (uint8_t)a8;
        last_key = key, last_ka = (uint8_t)a8, have_last = true;
    }
}

/* one tile: dst = menu + src * (1 - alpha), 8 texels at a time, streaming stores */
__attribute__((target("avx2"))) static void md_blend_tile_sdr(uint8_t *dst, const uint8_t *src, const uint32_t *col)
{
    const __m256i z = _mm256_setzero_si256(), k256 = _mm256_set1_epi16(256);
    for (uint32_t i = 0; i < MD_TILE_TEXELS; i += 8)
    {
        const __m256i d = _mm256_load_si256((const __m256i *)(src + i * 4u));
        const __m256i s = _mm256_load_si256((const __m256i *)(col + i));
        if (_mm256_testz_si256(s, s)) /* nothing of the menu here */
        {
            _mm256_stream_si256((__m256i *)(dst + i * 4u), d);
            continue;
        }
        const __m256i slo = _mm256_unpacklo_epi8(s, z), shi = _mm256_unpackhi_epi8(s, z);
        __m256i alo = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(slo, 0xFF), 0xFF);
        __m256i ahi = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(shi, 0xFF), 0xFF);
        alo = _mm256_sub_epi16(_mm256_sub_epi16(k256, alo), _mm256_srli_epi16(alo, 7)); /* 256 - a - a/128 */
        ahi = _mm256_sub_epi16(_mm256_sub_epi16(k256, ahi), _mm256_srli_epi16(ahi, 7));
        const __m256i dlo = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_unpacklo_epi8(d, z), alo), 8);
        const __m256i dhi = _mm256_srli_epi16(_mm256_mullo_epi16(_mm256_unpackhi_epi8(d, z), ahi), 8);
        _mm256_stream_si256((__m256i *)(dst + i * 4u), _mm256_adds_epu8(_mm256_packus_epi16(dlo, dhi), s));
    }
}
__attribute__((target("avx2"))) static void md_blend_tile_hdr(uint8_t *dst, const uint8_t *src, const uint32_t *col,
                                                               const uint8_t *alpha)
{
    const __m256i m10 = _mm256_set1_epi32(0x3ff), k256 = _mm256_set1_epi32(256),
                  top = _mm256_set1_epi32((int)0xC0000000u);
    for (uint32_t i = 0; i < MD_TILE_TEXELS; i += 8)
    {
        const __m256i d = _mm256_load_si256((const __m256i *)(src + i * 4u));
        const __m256i a = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(alpha + i)));
        if (_mm256_testz_si256(a, a))
        {
            _mm256_stream_si256((__m256i *)(dst + i * 4u), d);
            continue;
        }
        const __m256i s = _mm256_load_si256((const __m256i *)(col + i));
        const __m256i ia = _mm256_sub_epi32(_mm256_sub_epi32(k256, a), _mm256_srli_epi32(a, 7));
        __m256i out = _mm256_and_si256(d, top);
        for (int sh = 0; sh < 30; sh += 10)
        {
            const __m256i dc = _mm256_and_si256(_mm256_srli_epi32(d, sh), m10);
            const __m256i sc = _mm256_and_si256(_mm256_srli_epi32(s, sh), m10);
            const __m256i c =
                _mm256_min_epu32(_mm256_add_epi32(_mm256_srli_epi32(_mm256_mullo_epi32(dc, ia), 8), sc), m10);
            out = _mm256_or_si256(out, _mm256_slli_epi32(c, sh));
        }
        _mm256_stream_si256((__m256i *)(dst + i * 4u), out);
    }
}
__attribute__((target("avx2"))) static void md_copy_tile(uint8_t *dst, const uint8_t *src)
{
    for (uint32_t o = 0; o < 65536u; o += 128)
    {
        const __m256i a = _mm256_load_si256((const __m256i *)(src + o));
        const __m256i b = _mm256_load_si256((const __m256i *)(src + o + 32));
        const __m256i c = _mm256_load_si256((const __m256i *)(src + o + 64));
        const __m256i e = _mm256_load_si256((const __m256i *)(src + o + 96));
        _mm256_stream_si256((__m256i *)(dst + o), a);
        _mm256_stream_si256((__m256i *)(dst + o + 32), b);
        _mm256_stream_si256((__m256i *)(dst + o + 64), c);
        _mm256_stream_si256((__m256i *)(dst + o + 96), e);
    }
}
/* a whole frame (bytes: whole tiles, 30 to a row) into a display buffer, each layer blended into its tiles on the way
 * (layers do not overlap) */
/* tiles [t0, t1) of md_copy_frame (the copy pool's parts); the tail past the last whole tile with the last part */
static void md_copy_tiles(void *dst, const void *src, size_t bytes, const md_layer *ly, int nly, size_t t0, size_t t1)
{
    const size_t tiles = bytes / 65536u;
    for (size_t t = t0; t < t1; t++)
    {
        uint8_t *d = (uint8_t *)dst + t * 65536u;
        const uint8_t *s = (const uint8_t *)src + t * 65536u;
        const uint32_t tx = (uint32_t)(t % MD_BUF_TPR), ty = (uint32_t)(t / MD_BUF_TPR);
        const md_layer *l = nullptr;
        for (int i = 0; i < nly && !l; i++)
            if (ly[i].col && tx >= ly[i].tx0 && tx < ly[i].tx0 + ly[i].tw && ty >= ly[i].ty0 &&
                ty < ly[i].ty0 + ly[i].th)
                l = &ly[i];
        if (l)
        {
            const size_t k = (size_t)(ty - l->ty0) * l->tw + (tx - l->tx0);
            if (l->hdr)
                md_blend_tile_hdr(d, s, l->col + k * MD_TILE_TEXELS, l->alpha + k * MD_TILE_TEXELS);
            else
                md_blend_tile_sdr(d, s, l->col + k * MD_TILE_TEXELS);
        }
        else
            md_copy_tile(d, s);
    }
    if (t1 >= tiles && tiles * 65536u < bytes)
        memcpy((uint8_t *)dst + tiles * 65536u, (const uint8_t *)src + tiles * 65536u, bytes - tiles * 65536u);
    _mm_sfence();
}
static void md_copy_frame(void *dst, const void *src, size_t bytes, const md_layer *ly, int nly)
{
    md_copy_tiles(dst, src, bytes, ly, nly, 0, bytes / 65536u);
}
