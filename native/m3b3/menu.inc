/* menu.inc - the in-game menu (loop_label_inline.inc). Idea after LPZ Framegen's menu (Lilpez, GPL-3.0); written for
 * this project. Its look and compositing are menu_draw.h (previewed on a PC with menu_preview.py).
 *
 * Open / close: hold L1 + R1 and click the touchpad. In the menu: Up / Down select, Left / Right / Cross change,
 * Circle goes back a page (closes the menu on the main page), Triangle / Square step through the menu's styles
 * (menu_draw.h MD_THEME_NAMES; kept as /data/ps5-fg/switches/menu-style-<slug>). While it is open (and while the
 * shortcut's buttons stay held) the game gets a neutral pad.
 *
 * Input: the game's scePadReadState GOT slot (eboot+0xa3ea780, libScePad NID YndgXqQVV7c) points to menu_pad_hook,
 * which calls the original and runs the menu on the buttons - on the game's input thread, memory only. The menu only
 * opens while our loop is putting frames on screen (a frame in the last 0.3 s), so it can never be open unseen.
 * Settings: every row is one or more of the /data/ps5-fg/switches/<name> switches the module already reads; the worker writes them
 * (menu_poll, from poll_live_switches), so they apply live and stay for the next launch. A row whose switches were set
 * by hand to a mix no value stands for shows OTHER / MIXED and leaves them alone until it is changed.
 * Presets: the Preset row sets the frame-generation and picture rows together (Mode, Generator, Sharpness, Color, Motion
 * blur, HUD, Scene changes, Character guard, LSFG flow scale) - never the overlay, skip intro or the XML patches. Four
 * are built in and worked out for this console and screen (AUTO, SHARP, CLEAN UI, LIGHT); the players' own are .txt
 * files of key=value lines in /data/ps5-fg/presets/ (listed by the payload at launch in /data/ps5-fg/logs/ps5-fg-preset-list.txt -
 * the module cannot list a folder), and "Save as preset" writes one. The row shows the preset the rows match: CUSTOM
 * when they match none, STOCK at the shipped defaults.
 * Drawing: a low-priority thread renders the menu when something on it changes (md_render, ~20-40 ms) and converts it
 * into the display format (md_convert) in one of two buffers; the present thread blends the finished one into every
 * frame it shows, during the copy show() makes anyway (md_copy_frame: the region's 72 tiles blended, the rest copied).
 * The stats overlay (top left, small text: real / total fps, CPU and GPU temperature, CPU use, GPU clock, fan) is a
 * second picture the same way, drawn into every shown frame while /data/ps5-fg/switches/stats is on (Game patches: Overlay).
 * Memory: ~22 MiB of CPU-mapped memory from the driver's pool, taken at bring-up (menu_alloc_vma, lsfg_test.cpp) - the
 * module's own direct-memory heap gets no chunks late in the game (2026-11-30: 79 tries, 0 chunks); direct memory at the
 * first opening is only the fallback. */
#include "menu_draw.h"
#define G6_HAS_MENU 1 /* lsfg_test.cpp: give the menu its memory at bring-up */

#define MENU_PAD_GOT (GAME_BASE + 0xa3ea780ull) /* scePadReadState */
#define MB_OPTIONS 0x8u
#define MB_UP 0x10u
#define MB_RIGHT 0x20u
#define MB_DOWN 0x40u
#define MB_LEFT 0x80u
#define MB_L1 0x400u
#define MB_R1 0x800u
#define MB_CIRCLE 0x2000u
#define MB_CROSS 0x4000u
#define MB_TOUCHPAD 0x100000u
#define MB_TRIANGLE 0x1000u /* the menu's style: the next one (V0.10) */
#define MB_SQUARE 0x8000u   /* the one before */
#define MENU_COMBO (MB_L1 | MB_R1 | MB_TOUCHPAD)
#define MENU_FRAME_BYTES (3840ull * 2176ull * 4ull) /* the layout menu_draw.h places its region in */

static volatile int g_ival[IT_COUNT] = {}; /* every row's value (menu_draw.h IT_*) */
static volatile bool g_menu_open = false;
static volatile int g_menu_page = 0;
static volatile int g_menu_sel = 0;
/* the menu's look (menu_draw.h MD_THEME_NAMES; MD_THEME_DEFAULT REFINED until one is picked): Triangle / Square on the
 * open menu. Kept as /data/ps5-fg/switches/menu-style-<slug>, not in the presets (MP_KEYS) */
static volatile int g_menu_style = MD_THEME_DEFAULT;
static volatile uint32_t g_menu_style_req = 0; /* bumped on a style press: the worker writes the switches (menu_poll) */
static uint32_t g_menu_style_done = 0;
static volatile uint32_t g_menu_change = 1; /* bumped on every visible change (the menu is drawn again) */
static volatile uint32_t g_menu_values = 0; /* bumped on every value change (the worker writes the switches) */
static uint32_t g_menu_values_applied = 0;
static bool g_menu_was_open = false;
static uint64_t g_menu_orig_pad = 0;
static int g_menu_hook_rc = -1; /* 0 = hooked */
static volatile uint64_t g_menu_pad_calls = 0, g_menu_masked = 0, g_menu_opens = 0;
static volatile uint64_t g_menu_last_show = 0; /* tsc of the last frame show() put on screen that could carry it */
static uint64_t g_menu_install_t = 0;
static bool g_menu_pad_logged = false;

/* input state (game thread). The game reads more than one pad handle a frame (2026-11-30: ~77 reads a second at
 * 40 fps): presses taken read-to-read across handles fired on nearly every read (the selection raced, the shortcut
 * toggled the menu on and off while held). So each handle keeps its last buttons and the menu works on all of them
 * together (a handle not read for 0.1 s drops out). */
#define MPAD_MAX 8
struct mpad_slot
{
    int32_t handle;
    uint32_t b;
    uint64_t t, reads;
};
static mpad_slot g_mpads[MPAD_MAX];
static int g_mnpads = 0;
static volatile int g_mpad_lock = 0; /* the pad hook's; the worker takes it too while it rebuilds the pages */
static uint32_t g_mpad_prev = 0;     /* the handles' buttons together, at the previous read */
static uint64_t g_mpad_repeat_t = 0;
static bool g_mpad_hold = false; /* the shortcut toggled: the game gets nothing until its buttons are released */

static void mpad_lock(void)
{
    while (__atomic_exchange_n(&g_mpad_lock, 1, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
}
static void mpad_unlock(void)
{
    __atomic_store_n(&g_mpad_lock, 0, __ATOMIC_RELEASE);
}

static bool flag_on(const char *name)
{
    char p[64];
    snprintf(p, sizeof(p), "/data/ps5-fg/switches/%s", name);
    return sw_on(p); /* loop_label_inline.inc's switch cache: the worker never waits on /data */
}
static void flag_set(const char *name, bool on)
{
    char p[64];
    snprintf(p, sizeof(p), "/data/ps5-fg/switches/%s", name);
    sw_set(p, on); /* at once in the cache; the housekeeping thread writes it */
}
static bool menu_stats_on(void)
{
    return (g_ival[IT_OVERLAY] & OVL_STATS) != 0;
}
/* the frame time graph (Tuning, 2026-12-05): drawn in the stats overlay's picture, in place of its readings */
static bool menu_graph_on(void)
{
    return g_ival[IT_GRAPH] == 1;
}
/* the stats overlay's picture shows: the readings, the graph, or both switched on (the graph then) */
static bool menu_ovl_on(void)
{
    return menu_stats_on() || menu_graph_on();
}
/* the graph's data: the time between two frames on screen, in 10 us units - written by the flip-time sampler
 * (loop_label_inline.inc ft_thread, which runs while the graph or /data/ps5-fg/switches/fliptimes is on), read by the menu
 * thread. One writer, one reader: the reader copies the newest entries after reading the count. */
#define MG_RING 512u
static volatile uint16_t g_mg_ring[MG_RING];
static volatile uint32_t g_mg_n = 0;
static void mg_push(uint64_t us)
{
    const uint64_t v = us / 10u;
    const uint32_t n = __atomic_load_n(&g_mg_n, __ATOMIC_RELAXED);
    g_mg_ring[n % MG_RING] = (uint16_t)(v > 65535u ? 65535u : v);
    __atomic_store_n(&g_mg_n, n + 1u, __ATOMIC_RELEASE);
}
/* THE STATUS BANNER (2026-12-03): one or two short lines in the top-right corner (top left until 2026-12-04), in a picture the stats overlay's size,
 * shown whether the overlay is on or not. It says what frame generation is doing when the player has to wait:
 * starting (it takes a while after the game's world is reached), on, and a render / output change that waits for
 * the game's reset (a short hitch). Before the module is in the game nothing of ours can draw: that part is the
 * payload's notification (native/one/ps5fg.c). The menu thread sets it and draws it; the present thread only reads
 * "until". Capitals only (the overlay's font). */
static char g_note[2][40];
static volatile uint64_t g_note_t0 = 0, g_note_ns = 0; /* shown from t0 (tsc) for ns; 0: none */
static volatile uint32_t g_note_seq = 0;
static bool menu_note_on(void)
{
    const uint64_t t0 = __atomic_load_n(&g_note_t0, __ATOMIC_ACQUIRE);
    return t0 != 0 && TSC_NS(t0, tsc()) < __atomic_load_n(&g_note_ns, __ATOMIC_ACQUIRE);
}
static void menu_note(const char *l1, const char *l2, unsigned ms)
{
    snprintf(g_note[0], sizeof(g_note[0]), "%s", l1 ? l1 : "");
    snprintf(g_note[1], sizeof(g_note[1]), "%s", l2 ? l2 : "");
    __atomic_store_n(&g_note_ns, (uint64_t)ms * 1000000ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_note_t0, tsc(), __ATOMIC_RELEASE);
    g_note_seq++;
    flog("/data/ps5-fg/logs/ps5-worker.txt", "banner: %s%s%s (%u ms)\n", g_note[0], g_note[1][0] ? " / " : "", g_note[1], ms);
}
static bool menu_hdr_now(void)
{
#if G6_MVFG
    return g_fg_hdr;
#else
    return false;
#endif
}

/* ---- the console and the screen, for the presets: the console by its direct memory (as the payload tells them
 * apart, native/one/patches.inc), the screen by sceVideoOutIsOutputSupported(15) at bring-up or the measured
 * refresh ---- */
extern "C" int64_t sceKernelGetDirectMemorySize(void);
static int g_menu_model = 0; /* 0 not known, 1 base PS5, 2 PS5 Pro */
static int64_t g_menu_dms_mib = 0;
static volatile int g_hz_offered = -1; /* 120 Hz output offered: 1 yes, 0 no, -1 not asked yet */
static bool menu_screen_120(void)
{
    if (g_hz_offered > 0)
        return true;
    return g_vblank_ticks && (double)g_tsc_hz / (double)g_vblank_ticks >= 100.0;
}

/* ---- page 3, the players' own XML patches. The payload lists every entry it found at launch in
 * /data/ps5-fg/logs/ps5-fg-xml-list.txt (native/one/user_patches.inc: id, state, file, name, note, detail, tab-separated); an entry
 * is switched on by /data/ps5-fg/switches/xml-<id> and applied at the next launch. The worker reads the list once
 * (menu_read_switches); the pad hook only moves pointers (mx_build_rows, mx_pad). ---- */
#define MX_LIST "/data/ps5-fg/logs/ps5-fg-xml-list.txt"
#define MX_MAX 64
#define MX_FIT 7 /* entries on one screen; more than that: MX_PER a screen and "More patches" */
#define MX_PER 6
struct mx_entry
{
    char id[9];
    char label[96];
    char help[2][200]; /* switched [off, on] */
    bool usable;
};
static mx_entry g_mx[MX_MAX];
static int g_mx_n = 0;
static volatile int g_mx_on[MX_MAX] = {};
static volatile int g_mx_off = 0; /* the first entry on the screen */
static const char *const MX_ONOFF[4] = {"OFF", "ON", "", ""};
static const char *const MX_NA[4] = {"UNAVAILABLE", "", "", ""};
static const char *const MX_NONE[4] = {"", "", "", ""};

static int mx_shown(void)
{
    if (g_mx_n <= MX_FIT)
        return g_mx_n;
    return g_mx_n - g_mx_off < MX_PER ? g_mx_n - g_mx_off : MX_PER;
}
static void mx_row(int r, const char *icon, const char *label, int nvals, const char *const *vals, const char *help,
                   bool info)
{
    md_item &it = g_md_xitems[r];
    it.icon = icon, it.label = label, it.nvals = nvals, it.help = help, it.info = info;
    for (int j = 0; j < MD_MAX_VALS; j++)
        it.vals[j] = j < 4 ? vals[j] : "";
}
static void mx_build_rows(void)
{
    int r = 0;
    if (!g_mx_n)
        mx_row(r++, "◈", "No XML patches found", 0, MX_NONE,
               "Put .xml files in /data/ps5-fg/patches/ (or use the PS\nPatch System's file), then launch the game again.",
               true);
    const int shown = mx_shown();
    for (int i = 0; i < shown; i++)
    {
        const int k = g_mx_off + i;
        const mx_entry &e = g_mx[k];
        mx_row(r++, "◈", e.label, e.usable ? 2 : 1, e.usable ? MX_ONOFF : MX_NA, e.help[e.usable && g_mx_on[k] ? 1 : 0],
               false);
    }
    if (g_mx_n > MX_FIT)
        mx_row(r++, "↻", "More patches", 0, MX_NONE, "The next patches in the list.\nCircle goes back.", false);
    g_md_xcount = r;
}
/* the value page 3's row i shows */
static int mx_row_val(int i)
{
    const int k = g_mx_off + i;
    return g_mx_n && i < mx_shown() && g_mx[k].usable ? g_mx_on[k] : 0;
}
static int mx_count_on(void)
{
    int n = 0;
    for (int k = 0; k < g_mx_n; k++)
        n += g_mx[k].usable && g_mx_on[k];
    return n;
}
/* the help's second line for an entry: what the last launch did with it, and what the switch now means */
static void mx_state_line(char *s, size_t n, const char *state, const char *detail, bool on)
{
    if (strcmp(state, "na") == 0)
        snprintf(s, n, "Cannot be used: %s", detail[0] ? detail : "see ps5-fg-loader.txt");
    else if (strcmp(state, "applied") == 0 || strcmp(state, "already") == 0)
        snprintf(s, n, on ? "Applied at this launch." : "Switched off: gone at the next launch.");
    else if (strcmp(state, "skipped") == 0)
        snprintf(s, n, on ? "Not applied at this launch: %s" : "Switched off (it was not applied: %s)", detail);
    else
        snprintf(s, n, on ? "Switched on: applies at the next launch." : "Off. ON applies it at the next launch.");
}
/* a small file, whole (the worker); its length, -1 when it cannot be opened */
static ssize_t menu_read_file(const char *path, char *buf, size_t cap)
{
    ssize_t n = 0;
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        buf[0] = 0;
        return -1;
    }
    ssize_t r;
    while (n < (ssize_t)cap - 1 && (r = read(fd, buf + n, cap - 1 - (size_t)n)) > 0)
        n += r;
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    return n;
}
/* the payload's list -> g_mx (the worker, once) */
static void mx_load(void)
{
    static char buf[48 * 1024];
    g_mx_n = 0;
    const ssize_t got = menu_read_file(MX_LIST, buf, sizeof(buf));
    const float hw = (float)(MD_W - 2 * MD_L);
    char *next = nullptr;
    for (char *line = buf; line && *line && g_mx_n < MX_MAX; line = next)
    {
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        if (line[0] == '#')
            continue;
        const char *f[6] = {"", "", "", "", "", ""};
        int nf = 0;
        for (char *p = line; p && nf < 6;)
        {
            f[nf++] = p;
            p = strchr(p, '\t');
            if (p)
                *p++ = 0;
        }
        if (nf < 4 || strlen(f[0]) != 8)
            continue;
        mx_entry &e = g_mx[g_mx_n];
        memcpy(e.id, f[0], 9);
        e.usable = strcmp(f[1], "na") != 0;
        snprintf(e.label, sizeof(e.label), "%s", f[3]);
        char l1[256], l2[256], c1[256], c2[256];
        if (f[4][0])
            snprintf(l1, sizeof(l1), "%s", f[4]);
        else
            snprintf(l1, sizeof(l1), "From %s.", f[2]);
        const char *a = md_fit(MF_HELP, l1, hw, c1, sizeof(c1));
        for (int v = 0; v < 2; v++)
        {
            mx_state_line(l2, sizeof(l2), f[1], f[5], v == 1);
            snprintf(e.help[v], sizeof(e.help[v]), "%s\n%s", a, md_fit(MF_HELP, l2, hw, c2, sizeof(c2)));
        }
        g_mx_n++;
    }
    for (int k = 0; k < g_mx_n; k++)
    {
        char name[24];
        snprintf(name, sizeof(name), "xml-%s", g_mx[k].id);
        g_mx_on[k] = g_mx[k].usable && flag_on(name);
    }
    g_mx_off = 0;
    mx_build_rows();
    flog("/data/ps5-fg/logs/ps5-worker.txt", "menu: %d XML patch entr%s from %s\n", g_mx_n, g_mx_n == 1 ? "y" : "ies",
         got >= 0 ? MX_LIST : "nowhere (no list: the payload writes it at launch)");
}
/* the pad on page 3 (the game's input thread: memory only) */
static void mx_pad(int s, uint32_t pressed)
{
    const int shown = mx_shown();
    if (s < shown)
    {
        const int k = g_mx_off + s;
        if (g_mx[k].usable && (pressed & (MB_LEFT | MB_RIGHT | MB_CROSS)))
        {
            g_mx_on[k] = !g_mx_on[k];
            g_md_xitems[s].help = g_mx[k].help[g_mx_on[k] ? 1 : 0];
            g_menu_values++, g_menu_change++;
        }
        return;
    }
    if (g_mx_n > MX_FIT && s == shown && (pressed & (MB_CROSS | MB_RIGHT)))
    {
        g_mx_off = g_mx_off + MX_PER < g_mx_n ? g_mx_off + MX_PER : 0;
        mx_build_rows();
        g_menu_sel = mx_shown(); /* still on "More patches" */
        g_menu_change++;
    }
}

/* ---- presets ---- */
/* V0.10 TEST 5K (owner, from a player's suggestion): the built-in presets per console, and they set the Upscaling page
 * too. A Pro: AUTO, QUALITY, BALANCED, PERFORMANCE; a base PS5: AUTO, BALANCED, PERFORMANCE (no QUALITY: it has no
 * headroom past its own picture). The players' own presets follow them in the row. */
#define MP_BUILTIN_MAX 4
#define MP_USER_MAX 10
#define MP_AUTO_VAL -2 /* a player's "key=auto": what AUTO picks on this console */
#define MP_DIR "/data/ps5-fg/presets"
#define MP_LIST "/data/ps5-fg/logs/ps5-fg-preset-list.txt"
enum
{
    MPK_AUTO,
    MPK_QUALITY,
    MPK_BALANCED,
    MPK_PERF,
    MPK_USER
};
struct mp_preset
{
    char name[16];      /* as the row shows it: capitals, digits, spaces, - . % */
    char file[48];      /* a player's: its file in MP_DIR */
    int8_t v[IT_COUNT]; /* -1: the row is left as it is. IT_OUTPUT: the Output picked (g_out_pick), IT_RENDER: the
                           render size picked (g_render_size), not the rows' places */
};
static mp_preset g_mp[MP_BUILTIN_MAX + MP_USER_MAX];
static int g_mp_nb = 3; /* the built-in presets on this console (menu_install: 4 on a Pro) */
static volatile int g_mp_n = 3;
static int g_render_size = 0;     /* the Render resolution picked: MD_RENDER_VALS' index (0 1440P, 1 1080P, 2 720P) */
static int g_out_pick = OUT_1440; /* the Output picked (OUT_1440 / OUT_4K) */
/* the built-in preset in place k of the row */
static int mp_kind(int k)
{
    if (k < 0 || k >= g_mp_nb)
        return MPK_USER;
    return g_mp_nb == 4 ? k : k == 0 ? MPK_AUTO : k + 1; /* a base PS5: no QUALITY */
}
static volatile int g_mp_pick = -1; /* the preset picked last: shown while the rows match it (presets can be alike) */
static volatile uint32_t g_mp_save_req = 0;
static uint32_t g_mp_save_done = 0;
static char g_mp_help[2][400];
static int g_mp_help_i = 0;
static char g_mp_save_help[240] =
    "Saves these settings as a .txt file in /data/ps5-fg/switches/\npresets/: it joins the Preset row. Share it with others.";
/* the keys of a preset file, and the values each one takes (in the row's order) */
struct mp_key
{
    const char *key;
    int id;
    const char *names[5];
};
static const mp_key MP_KEYS[] = {
    {"mode", IT_MODE, {"40-120", "60-120", "30-60", "unlocked", "off"}},
    {"generator", IT_GEN, {"motion", "lsfg", "fsr3", nullptr, nullptr}},
    {"sharpness", IT_RCAS, {"off", "low", "med", "high", nullptr}},
    {"color", IT_COLOR, {"off", "subtle", "vivid", "cinema", nullptr}},
    {"blur", IT_BLUR, {"on", "off", nullptr, nullptr, nullptr}},
    {"lightgfx", IT_LIGHTGFX, {"auto", "on", "off", nullptr, nullptr}},
    {"hud", IT_HUD, {"detect", "always", "soft", nullptr, nullptr}},
    {"uimask", IT_UIMASK, {"on", "off", "show", nullptr, nullptr}},
    {"scenes", IT_SCENE, {"real", "blend", nullptr, nullptr, nullptr}},
    {"guard", IT_GUARD, {"on", "off", nullptr, nullptr, nullptr}},
    {"flow", IT_FLOW, {"auto", "50", "75", "100", nullptr}},
    {"antilag", IT_ANTILAG, {"off", "on", nullptr, nullptr, nullptr}},
    {"timing", IT_TIMING, {"early", "late", nullptr, nullptr, nullptr}},
};
#define MP_NKEYS ((int)(sizeof(MP_KEYS) / sizeof(MP_KEYS[0])))

/* the built-in presets, worked out for this console, screen and output (memory only) */
static void mp_builtin(int k, mp_preset &p)
{
    static const char *const NAMES[MPK_USER] = {"AUTO", "QUALITY", "BALANCED", "PERFORMANCE"};
    const int kind = mp_kind(k);
    const bool pro = g_menu_model == 2, hdr = menu_hdr_now();
    snprintf(p.name, sizeof(p.name), "%s", NAMES[kind < MPK_USER ? kind : MPK_AUTO]);
    p.file[0] = 0;
    memset(p.v, -1, sizeof(p.v));
    p.v[IT_MODE] = pro && menu_screen_120() ? MODE_40_120 : MODE_30_60; /* 60 -> 120 dips in busy places */
    p.v[IT_GEN] = GEN_MOTION;
    p.v[IT_RCAS] = pro ? 1 : 0; /* LOW on a Pro; a base PS5 keeps its GPU time */
    p.v[IT_COLOR] = 0;
    p.v[IT_BLUR] = BLUR_OFF;
    p.v[IT_HUD] = hdr ? HUD_ALWAYS : HUD_DETECT; /* in HDR the HUD is harder to see: always from the real frame */
    p.v[IT_UIMASK] = UIM_ON; /* the HUD rows are the fallback while the masks are not on */
    p.v[IT_SCENE] = SCENE_REAL;
    p.v[IT_GUARD] = GUARD_ON;
    p.v[IT_FLOW] = 0;
    /* 2026-12-03 (owner): by intent, now that MOTION (bsk's tuning, the UI masks) and FSR3 (#153) beat LSFG - LSFG
     * stays in the Generator row, not in a preset. AUTO leaves the Upscaling page as it is; since V0.10 TEST 5K the
     * others set it too (a Pro: the upscaler and its graphics, next launch; a base PS5: the live upscaler, at once) */
    if (kind == MPK_QUALITY) /* a Pro only: its own graphics with PSSR at the game's own size, 30 -> 60, sharper */
    {
        p.v[IT_MODE] = MODE_30_60;
        p.v[IT_RCAS] = 2, p.v[IT_COLOR] = 3; /* the cinema grade: free with the sharpening */
        p.v[IT_TAAMODE] = 3, p.v[IT_PROGFX] = 1; /* PSSR NATIVE, PS5 PRO graphics */
    }
    else if (kind == MPK_BALANCED && pro) /* the Pro's own graphics with PSSR 35%, MOTION */
        p.v[IT_TAAMODE] = 0, p.v[IT_PROGFX] = 1;
    else if (kind == MPK_BALANCED) /* a base PS5: the game's own 1440p (no upscaling), MOTION */
        p.v[IT_UPSCALER] = UPS_OFF;
    else if (kind == MPK_PERF) /* the most GPU headroom: FSR3 is the lightest generator, no sharpening pass */
    {
        p.v[IT_GEN] = G6_FSR3 ? GEN_FSR3 : GEN_MOTION, p.v[IT_RCAS] = 0;
        if (pro) /* the base PS5's graphics with PSSR 35% */
            p.v[IT_TAAMODE] = 0, p.v[IT_PROGFX] = 0;
        else /* the game's TAA from 1080p to its own 1440p, kept after a restart (each launch starts native without) */
            p.v[IT_UPSCALER] = UPS_TAA, p.v[IT_RENDER] = 1, p.v[IT_OUTPUT] = OUT_1440, p.v[IT_ULKEEP] = 1;
    }
}
static void mp_builtins(void)
{
    for (int k = 0; k < g_mp_nb; k++)
        mp_builtin(k, g_mp[k]);
}
/* the shipped defaults (no switches): shown as STOCK, never picked */
static void mp_stock(mp_preset &p)
{
    memset(p.v, -1, sizeof(p.v));
    p.v[IT_MODE] = MODE_30_60, p.v[IT_GEN] = GEN_MOTION, p.v[IT_RCAS] = 0, p.v[IT_COLOR] = 0, p.v[IT_BLUR] = BLUR_ON;
    p.v[IT_LIGHTGFX] = LGFX_AUTO;
    p.v[IT_HUD] = HUD_DETECT, p.v[IT_UIMASK] = UIM_ON, p.v[IT_SCENE] = SCENE_REAL, p.v[IT_GUARD] = GUARD_ON;
    p.v[IT_FLOW] = 0, p.v[IT_ANTILAG] = 0, p.v[IT_TIMING] = 0;
}
static int mp_val(const mp_preset &p, int id)
{
    return p.v[id] == MP_AUTO_VAL ? g_mp[0].v[id] : p.v[id];
}
/* a row's value as a preset sets it: the Output and Render rows by the picks (their rows show what runs or a place) */
static int mp_cur(int id)
{
    return id == IT_OUTPUT ? g_out_pick : id == IT_RENDER ? g_render_size : g_ival[id];
}
static bool mp_matches(const mp_preset &p)
{
    for (int id = 0; id < IT_COUNT; id++)
        if (p.v[id] != -1 && mp_cur(id) != mp_val(p, id))
            return false;
    return true;
}
/* the rows a preset sets: of two that match, the Preset row shows the one that sets more (AUTO leaves the Upscaling
 * page alone, so it matches wherever BALANCED does) */
static int mp_nset(const mp_preset &p)
{
    int n = 0;
    for (int id = 0; id < IT_COUNT; id++)
        n += p.v[id] != -1;
    return n;
}
/* a preset picked (the pad: memory only) */
static void mp_apply(int k)
{
    mp_builtins();
    const mp_preset &p = g_mp[k];
    for (int id = 0; id < IT_COUNT; id++)
    {
        if (p.v[id] == -1)
            continue;
        const int v = mp_val(p, id);
        if (id == IT_OUTPUT)
            g_out_pick = v == OUT_4K ? OUT_4K : OUT_1440;
        else if (id == IT_RENDER)
            g_render_size = v >= 0 && v < 3 ? v : 0;
        else
            g_ival[id] = v;
    }
    g_mp_pick = k;
}
static const char *mp_vname(int id, int v)
{
    return v >= 0 && v < MD_MAX_VALS && MD_IT[id].vals[v] ? MD_IT[id].vals[v] : "?";
}
/* "40→120 · MOTION · sharp LOW · blur OFF": what a preset sets, short */
static void mp_summary(char *s, size_t n, const mp_preset &p)
{
    size_t o = 0;
    auto add = [&](const char *a, const char *b) {
        if (o < n)
            o += (size_t)snprintf(s + o, n - o, "%s%s%s", o ? " · " : "", a, b);
    };
    int v;
    if ((v = mp_val(p, IT_MODE)) >= 0)
        add("", mp_vname(IT_MODE, v));
    if ((v = mp_val(p, IT_GEN)) >= 0)
        add("", mp_vname(IT_GEN, v));
    if ((v = mp_val(p, IT_RCAS)) >= 0)
        add("sharp ", mp_vname(IT_RCAS, v));
    if ((v = mp_val(p, IT_COLOR)) > 0)
        add("color ", mp_vname(IT_COLOR, v));
    if ((v = mp_val(p, IT_FLOW)) > 0)
        add("flow ", mp_vname(IT_FLOW, v));
    if ((v = mp_val(p, IT_BLUR)) >= 0)
        add("blur ", mp_vname(IT_BLUR, v));
}
/* the Preset row's help for what it shows (two buffers: the menu thread may be drawing the other) */
static const char *mp_make_help(int shown, bool stock)
{
    char l1[200], l2[200], c1[200], c2[200], sum[160];
    if (shown >= 0)
        mp_summary(sum, sizeof(sum), g_mp[shown]);
    const int kind = shown >= 0 ? mp_kind(shown) : -1;
    const bool pro = g_menu_model == 2;
    if (kind == MPK_AUTO)
        snprintf(l1, sizeof(l1), "Recommended for this %s and %s:",
                 pro ? "PS5 Pro" : g_menu_model == 1 ? "base PS5" : "console",
                 menu_screen_120() ? "its 120 Hz screen" : "a 60 Hz screen");
    else if (kind == MPK_QUALITY) /* TEST 5K: the Upscaling part first, the frame generation in the line below */
        snprintf(l1, sizeof(l1), "Best picture: PRO graphics, PSSR NATIVE (next launch):");
    else if (kind == MPK_BALANCED)
        snprintf(l1, sizeof(l1), pro ? "PS5 PRO graphics, PSSR 35%% (next launch):"
                                     : "The game’s own 1440p, Upscaler OFF (at once):");
    else if (kind == MPK_PERF)
        snprintf(l1, sizeof(l1), pro ? "Most headroom: PS5 graphics, PSSR 35%% (next launch):"
                                     : "Most headroom: GAME TAA 1080p → 1440p (at once):");
    else if (shown >= 0)
        snprintf(l1, sizeof(l1), "Yours, from /data/ps5-fg/presets/%s:", g_mp[shown].file);
    else if (stock)
        snprintf(l1, sizeof(l1), "The shipped defaults: nothing set yet. AUTO is the");
    else
        snprintf(l1, sizeof(l1), "Your own mix. Left / right picks a preset (presets");
    if (shown >= 0)
        snprintf(l2, sizeof(l2), "Sets %s", sum);
    else if (stock)
        snprintf(l2, sizeof(l2), "recommended setup for this console and screen.");
    else
        snprintf(l2, sizeof(l2), "leave the overlay, skip intro and XML patches alone).");
    const float hw = (float)(MD_W - 2 * MD_L);
    g_mp_help_i ^= 1;
    char *h = g_mp_help[g_mp_help_i];
    snprintf(h, sizeof(g_mp_help[0]), "%s\n%s", md_fit(MF_HELP, l1, hw, c1, sizeof(c1)),
             md_fit(MF_HELP, l2, hw, c2, sizeof(c2)));
    return h;
}
/* the Preset row's value and the pages, from the values as they are now (the pad thread on a change; the worker,
 * holding the pad lock, when the output or the presets change) */
static int menu_out_now(void); /* the output the game runs at (below) */
static bool menu_out_live(void); /* the Output row can switch (below) */
static int menu_render_top(void); /* the Render resolution row (below) */
static int menu_render_launch_top(void);
/* the Upscaling page's picks, as picked (2026-12-03: the rows' values are only what is shown - the Render row's place
 * moves with the Output, and greyed rows show what runs). Written to the switches by the worker (menu_write_switches),
 * never read back from them while the game runs: a press is never lost to a switch read in between. */
/* this launch runs the Pro's TAA mode (/data/ps5-fg/switches/patch-ps5-preset-taa at the module's start: the payload switched
 * PSSR off and applied the preset). The row's own value is the choice for the NEXT launch and may differ. */
static bool g_taa_launched = false;
/* this launch runs PSSR at 50 % on a Pro (/data/ps5-fg/switches/patch-pssr-50 at the module's start; V0.10 TEST 3) */
static bool g_p50_launched = false;
/* this launch runs PSSR at the game's own size on a Pro (/data/ps5-fg/switches/patch-pssr-35-off; V0.10 TEST 5I) */
static bool g_pnat_launched = false;
/* g_render_size and g_out_pick, the Render and Output picks: with the presets (above) */
static int g_render_top_shown = -1; /* the Render row's first value (MD_RENDER_VALS) when its row was last built */
/* the Upscaler row: OFF / GAME TAA from /data/ps5-fg/switches/upscaler-taa (upscale_live.inc puts its slot-10 hook in or
 * out); PSSR, when the game runs it (mvview.inc hooked its apply), is shown only */
static int menu_upscaler_now(void)
{
#if G6_MVVIEW
    if (g_mv_pssr)
        return UPS_PSSR;
#endif
    return g_ival[IT_UPSCALER] == UPS_TAA ? UPS_TAA : UPS_OFF;
}
/* OFF picked, but the hook stays in until the next launch (the launch render did not come back) */
static bool menu_upscaler_stuck(void)
{
#if G6_MVVIEW
    return __atomic_load_n(&g_ul_stuck, __ATOMIC_ACQUIRE);
#else
    return false;
#endif
}
/* the live upscaler can go in this session (upscale_live.inc checked it at bring-up) */
static bool menu_ul_ready(void)
{
#if G6_MVVIEW
    return __atomic_load_n(&g_ul_ready, __ATOMIC_ACQUIRE);
#else
    return false;
#endif
}
/* 0 nothing waits, 1 a change waits for the game's reset (switching), 2 the resets did not take it (upscale_live.inc) */
static int menu_ups_state(void)
{
#if G6_MVVIEW
    return ul_menu_state();
#else
    return 0;
#endif
}
/* the Upscaler row can change nothing in this session: the game's upscaler is not hooked (yet), or the game launched
 * at another render (Launch resolution): no Render row, no 4K output. Never while GAME TAA is picked (OFF stays a pick) */
static bool menu_upscaler_greyed(void)
{
#if G6_MVVIEW
    if (g_mv_pssr || g_ival[IT_UPSCALER] == UPS_TAA)
        return false;
    if (!menu_ul_ready())
        return true;
    return menu_render_launch_top() < 0 && !menu_out_live();
#else
    return true;
#endif
}
/* the sizes the game's upscaler runs at this moment: render w, h (+0x44, +0x48) and its output, the post chain w, h
 * (+0x4c, +0x50) - the fallback upscaler's, read as data; false: not known (PSSR runs, or not sized yet) */
static bool menu_ups_sizes(uint32_t sz[4])
{
#if G6_MVVIEW
    if (g_mv_pssr || !mv_plausible(MV_OBJ_FALLBACK))
        return false;
    for (int i = 0; i < 4; i++)
    {
        sz[i] = *(const volatile uint32_t *)(uintptr_t)(MV_OBJ_FALLBACK + 0x44ull + 4ull * (uint64_t)i);
        if (sz[i] < 180u || sz[i] > 7680u)
            return false;
    }
    return true;
#else
    (void)sz;
    return false;
#endif
}
/* the sizes as one number: the worker draws the page again when it changes */
static uint32_t menu_ups_sizes_key(void)
{
    uint32_t sz[4];
    if (!menu_ups_sizes(sz))
        return 0;
    return ((sz[0] * 8191u + sz[1]) * 8191u + sz[2]) * 8191u + sz[3];
}
/* the Upscaling rows' help with what runs now ("Now: 1920x1080 -> 2560x1440"), so a change that did not apply
 * shows: [the Upscaler row, the Render row][two of each: the menu thread may be drawing the other one] */
static char g_ups_help[2][2][200];
static int g_ups_help_i = 0;
static void menu_ups_helps(int ups, bool greyed, const char **ups_help, const char **render_help)
{
    *ups_help = *render_help = nullptr;
    if (ups == UPS_PSSR)
        return; /* the static help: PSSR is shown only */
    uint32_t sz[4];
    const bool known = menu_ups_sizes(sz);
    const int st = menu_ups_state();
    char now[96] = "";
    if (known && sz[0] == sz[2] && sz[1] == sz[3])
        snprintf(now, sizeof(now), "Now: %ux%u, no upscaling.%s", sz[0], sz[1], st == 1 ? " Switching..." : "");
    else if (known)
        snprintf(now, sizeof(now), "Now: %ux%u → %ux%u.%s", sz[0], sz[1], sz[2], sz[3],
                 st == 1 ? " Switching..." : "");
    const char *l1;
    if (greyed)
        l1 = menu_ul_ready() ? "Needs the game's own 1440p launch: restart the game."
                             : "Not available yet: the game’s upscaler is not hooked.";
    else if (st == 2)
        l1 = ups == UPS_TAA ? "Applies at the game’s next reset, or a restart."
                            : "OFF applies at the game’s next reset, or a restart.";
    else
        l1 = ups == UPS_TAA ? "The game’s own TAA upscales from the render below."
                            : "The game’s upscaler as shipped, nothing changed in it.";
    const char *l2 = known ? now : ups == UPS_TAA ? "OFF: native at once." : "Every launch starts here (native 1440p).";
    g_ups_help_i ^= 1;
    char *u = g_ups_help[0][g_ups_help_i], *r = g_ups_help[1][g_ups_help_i];
    snprintf(u, sizeof(g_ups_help[0][0]), "%s\n%s", l1, l2);
    *ups_help = u;
    if (known)
    {
        snprintf(r, sizeof(g_ups_help[0][0]), "Below the output: more fps, a softer picture.\n%s", now);
        *render_help = r;
    }
}
static void menu_refresh(void)
{
    mp_builtins();
    const int n = g_mp_n;
    int shown = -1;
    const int pick = g_mp_pick;
    const bool picked = pick >= 0 && pick < n && mp_matches(g_mp[pick]);
    if (picked)
        shown = pick;
    for (int k = 0; !picked && k < n; k++) /* none picked, or it no longer matches: the one that sets the most */
        if (mp_matches(g_mp[k]) && (shown < 0 || mp_nset(g_mp[k]) > mp_nset(g_mp[shown])))
            shown = k;
    mp_preset stock;
    mp_stock(stock);
    const bool is_stock = shown < 0 && mp_matches(stock);
    g_ival[IT_PRESET] = shown >= 0 ? shown : n;
    g_ival[IT_UPSCALER] = menu_upscaler_now(); /* PSSR: shows what runs */
    /* the Upscaling rows show the picks while they can change; greyed, what runs (the Output) or the launch render */
    const int out_now = menu_out_now();
    const bool taa = g_ival[IT_UPSCALER] == UPS_TAA, out_off = !taa || !menu_out_live();
    g_ival[IT_OUTPUT] = !out_off ? g_out_pick : out_now == OUT_4K ? OUT_4K : OUT_1440;
    const int top = menu_render_top();
    g_render_top_shown = top;
    g_ival[IT_RENDER] = taa && top >= 0 && g_render_size > top ? g_render_size - top : 0; /* OFF: as launched */
    md_state s = {};
    for (int id = 0; id < IT_COUNT; id++)
        s.v[id] = g_ival[id];
    s.hdr = menu_hdr_now();
    s.npresets = n;
    for (int k = 0; k < n && k < MD_MAX_VALS - 1; k++)
        s.preset_names[k] = g_mp[k].name;
    s.preset_names[n < MD_MAX_VALS - 1 ? n : MD_MAX_VALS - 1] = is_stock ? "STOCK" : "CUSTOM";
    s.preset_help = mp_make_help(shown, is_stock);
    s.save_help = g_mp_save_help;
    s.out_now = out_now;
    s.render_top = top;
    s.render_off = !taa;
    s.pro = g_menu_model == 2;
    s.pro_taa = g_taa_launched;
    s.pro_p50 = g_p50_launched;
    s.pro_pnat = g_pnat_launched;
    s.out_off = out_off;
    s.ups_stuck = menu_upscaler_stuck();
    s.ups_greyed = menu_upscaler_greyed();
    menu_ups_helps(g_ival[IT_UPSCALER], s.ups_greyed, &s.ups_help, &s.render_help);
    s.out_off_help = !out_off                                 ? nullptr
                     : g_ival[IT_UPSCALER] == UPS_PSSR        ? MD_OUT_PSSR_HELP
                     : menu_ul_ready() && !menu_out_live() ? MD_OUT_NOLIVE_HELP
                                                              : MD_OUT_OFF_HELP;
    md_build_pages(s);
    g_menu_change++;
}

/* a preset's name as the row can show it: capitals, digits, spaces, - . % (the pill's letters) */
static void mp_set_name(mp_preset &p, const char *src, size_t len)
{
    size_t o = 0;
    bool space = true;
    for (size_t i = 0; i < len && src[i] && o < sizeof(p.name) - 1; i++)
    {
        char c = src[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 32);
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '%'))
            c = ' ';
        if (c == ' ' && space)
            continue;
        space = c == ' ';
        p.name[o++] = c;
    }
    while (o && p.name[o - 1] == ' ')
        o--;
    p.name[o] = 0;
}
static char *mp_trim(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r')
        s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
        s[--n] = 0;
    return s;
}
/* one of the players' presets (the worker): true when it sets anything */
static bool mp_parse(const char *file, mp_preset &p)
{
    char path[112], buf[4096];
    snprintf(path, sizeof(path), MP_DIR "/%s", file);
    if (menu_read_file(path, buf, sizeof(buf)) < 0)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "presets: %s cannot be opened\n", path);
        return false;
    }
    memset(p.v, -1, sizeof(p.v));
    snprintf(p.file, sizeof(p.file), "%s", file);
    const char *dot = strrchr(file, '.');
    mp_set_name(p, file, dot ? (size_t)(dot - file) : strlen(file));
    int set = 0, line_no = 0;
    char *next = nullptr;
    for (char *line = buf; line && *line; line = next)
    {
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        line_no++;
        char *t = mp_trim(line);
        char *eq = strchr(t, '=');
        if (!*t || *t == '#' || !eq)
            continue;
        *eq = 0;
        char *hash = strchr(eq + 1, '#'); /* a comment after the value */
        if (hash)
            *hash = 0;
        char *key = mp_trim(t), *val = mp_trim(eq + 1);
        for (char *c = key; *c; c++)
            *c = (char)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
        if (strcmp(key, "name") == 0)
        {
            mp_set_name(p, val, strlen(val));
            continue;
        }
        char lv[32];
        size_t o = 0;
        for (const char *c = val; *c && o < sizeof(lv) - 1; c++)
        {
            if ((uint8_t)c[0] == 0xe2 && (uint8_t)c[1] == 0x86 && (uint8_t)c[2] == 0x92) /* "→" */
            {
                lv[o++] = '-', c += 2;
                continue;
            }
            if (*c != '%' && *c != ' ')
                lv[o++] = (char)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
        }
        lv[o] = 0;
        int ki = -1, vi = -1;
        for (int k = 0; k < MP_NKEYS && ki < 0; k++)
            if (strcmp(key, MP_KEYS[k].key) == 0 || (strcmp(key, "colour") == 0 && MP_KEYS[k].id == IT_COLOR))
                ki = k;
        if (ki >= 0)
        {
            for (int j = 0; j < 5 && vi < 0; j++)
                if (MP_KEYS[ki].names[j] && strcmp(lv, MP_KEYS[ki].names[j]) == 0)
                    vi = j;
            if (vi < 0 && strcmp(lv, "auto") == 0)
                vi = MP_AUTO_VAL;
            if (vi < 0 && MP_KEYS[ki].id == IT_GEN && strcmp(lv, "hybrid") == 0)
                vi = GEN_FSR3; /* the hybrid is gone (2026-12-03): its presets run FSR3 */
        }
        const int id = ki >= 0 ? MP_KEYS[ki].id : -1;
        if (id >= 0 && vi >= MD_IT[id].nvals) /* FSR3 / HYBRID in a build without FSR3 */
            vi = -1;
        if (id < 0 || vi == -1)
        {
            flog("/data/ps5-fg/logs/ps5-worker.txt", "presets: %s line %d: \"%s=%s\" not known - left out\n", file, line_no, key,
                 val);
            continue;
        }
        p.v[id] = (int8_t)vi;
        set++;
    }
    if (!p.name[0])
        snprintf(p.name, sizeof(p.name), "PRESET");
    return set > 0;
}
/* the players' presets, from the list the payload wrote at launch (the worker) */
static void mp_load_user(void)
{
    char buf[2048];
    int n = g_mp_nb;
    const ssize_t got = menu_read_file(MP_LIST, buf, sizeof(buf));
    char *next = nullptr;
    for (char *line = buf; got > 0 && line && *line && n < g_mp_nb + MP_USER_MAX; line = next)
    {
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        char *f = mp_trim(line);
        if (*f && *f != '#' && !strchr(f, '/') && mp_parse(f, g_mp[n]))
            n++;
    }
    g_mp_n = n;
    flog("/data/ps5-fg/logs/ps5-worker.txt", "presets: %d of yours from %s\n", n - g_mp_nb,
         got >= 0 ? MP_LIST : "nowhere (no list: the payload writes it at launch)");
}
/* "Save as preset" (the worker): the rows a preset sets, to MP_DIR/my-preset-<n>.txt, and into the list at once */
static void mp_save(void)
{
    if (g_mp_n >= g_mp_nb + MP_USER_MAX)
    {
        snprintf(g_mp_save_help, sizeof(g_mp_save_help),
                 "The Preset row is full (%d of yours): take one out of\n/data/ps5-fg/presets/ first.", MP_USER_MAX);
        return;
    }
    (void)mkdir(MP_DIR, 0777);
    int num = 0;
    char file[48], path[112];
    for (int k = 1; k < 100 && !num; k++)
    {
        snprintf(path, sizeof(path), MP_DIR "/my-preset-%d.txt", k);
        struct stat st;
        if (stat(path, &st) != 0)
            num = k;
    }
    snprintf(file, sizeof(file), "my-preset-%d.txt", num);
    snprintf(path, sizeof(path), MP_DIR "/%s", file);
    char text[1024];
    int o = snprintf(text, sizeof(text),
                     "# A preset for the frame generation menu (Tuning: Save as preset). The menu lists the .txt files\n"
                     "# in /data/ps5-fg/presets/ at launch; \"key=auto\" takes what AUTO picks on the console.\n"
                     "name=My preset %d\n",
                     num);
    mp_preset &p = g_mp[g_mp_n];
    memset(p.v, -1, sizeof(p.v));
    for (int k = 0; k < MP_NKEYS && o < (int)sizeof(text); k++)
    {
        const int id = MP_KEYS[k].id, v = g_ival[id];
        if (v < 0 || v >= MD_IT[id].nvals || v >= 5 || !MP_KEYS[k].names[v]) /* OTHER / MIXED: left out */
            continue;
        o += snprintf(text + o, sizeof(text) - (size_t)o, "%s=%s\n", MP_KEYS[k].key, MP_KEYS[k].names[v]);
        p.v[id] = (int8_t)v;
    }
    const int fd = num ? open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777) : -1;
    const bool ok = fd >= 0 && write(fd, text, (size_t)o) == (ssize_t)o;
    if (fd >= 0)
        close(fd);
    if (!ok)
    {
        snprintf(g_mp_save_help, sizeof(g_mp_save_help), "Could not write %s.\nIs /data writable?", path);
        flog("/data/ps5-fg/logs/ps5-worker.txt", "presets: could not write %s\n", path);
        return;
    }
    snprintf(p.file, sizeof(p.file), "%s", file);
    char name[24];
    snprintf(name, sizeof(name), "MY PRESET %d", num);
    mp_set_name(p, name, strlen(name));
    g_mp_pick = g_mp_n;
    g_mp_n = g_mp_n + 1;
    snprintf(g_mp_save_help, sizeof(g_mp_save_help), "Saved as /data/ps5-fg/presets/%s: the\nPreset row has it as %s.",
             file, p.name);
    flog("/data/ps5-fg/logs/ps5-worker.txt", "presets: saved %s (%s)\n", path, p.name);
}

/* ---- the output the game runs at: the fallback upscaler's post-chain scale (+0x94; 2/3 as shipped = 1440p, 1.0 =
 * 4K). Our slot-10 hook (upscale_live.inc) sets 1.0 inside the game's reset when GAME TAA and Output 4K are picked.
 * Read from the upscaler object (data) at every refresh, never from the game's code (execute-only). ---- */
static int menu_out_now(void)
{
#if G6_MVVIEW
    if (!mv_plausible(MV_OBJ_FALLBACK))
        return -1;
    const uint32_t post = *(const volatile uint32_t *)(uintptr_t)(MV_OBJ_FALLBACK + 0x94ull);
    if (post == 0x3f800000u) /* 1.0 */
        return OUT_4K;
    if (post >= 0x3e000000u && post < 0x3f800000u) /* 0.125 .. <1.0: the shipped 2/3 */
        return OUT_1440;
    return -1; /* 0 (not sized yet) or anything else: not known yet */
#else
    return -1;
#endif
}
/* can the Output row switch (the hook can go in, the game launched at its own 1440p)? */
static bool menu_out_live(void)
{
#if G6_MVVIEW
    return __atomic_load_n(&g_ul_out_ok, __ATOMIC_ACQUIRE);
#else
    return false;
#endif
}

/* ---- the Render resolution row (upscale_live.inc): from the render the game launched with down, only when the
 * slot-10 hook can go in (the fallback upscaler); greyed while the Upscaler is OFF (the pick is kept for GAME TAA).
 * Its value is the place in the row (the row starts at 1080P at 4K output); g_render_size is the size picked. ---- */
/* the launch render's place in MD_RENDER_VALS (0 1440P, 1 1080P); -1: no Render row (another launch render, or no
 * live upscaler) */
static int menu_render_launch_top(void)
{
#if G6_MVVIEW
    if (!__atomic_load_n(&g_ul_ready, __ATOMIC_ACQUIRE))
        return -1;
    return g_ul_boot_rh == 1440u ? 0 : g_ul_boot_rh == 1080u ? 1 : -1;
#else
    return -1;
#endif
}
/* the row's first value: the launch render, or 1080P at 4K output (upscale_live.inc: 1440 into 4K is not offered) */
static int menu_render_top(void)
{
    const int top = menu_render_launch_top();
    return top == 0 && g_ival[IT_UPSCALER] == UPS_TAA && menu_out_live() && g_out_pick == OUT_4K ? 1 : top;
}
/* the render and output picks -> the switches (upscale_live.inc applies them only with GAME TAA; kept while OFF, so
 * GAME TAA again brings them back) */
static void menu_render_write(void)
{
    const int launch_top = menu_render_launch_top();
    if (launch_top >= 0)
    {
        flag_set("render-1080", g_render_size == 1 && launch_top == 0); /* the launch render itself: no switch */
        flag_set("render-720", g_render_size == 2);
    }
    if (menu_out_live())
        flag_set("output-4k", g_out_pick == OUT_4K);
}

/* ---- the rows <-> the switches ---- */
/* Mode from the frame-generation, frame-rate and 120 Hz switches */
static int menu_mode_from_switches(void)
{
    const int g = flag_on("gens0") ? 2 : flag_on("gens1") ? 1 : 0;
    const int fps = flag_on("patch-fps-unlock") ? 1 : flag_on("patch-fps-40") ? 2 : flag_on("patch-fps-full") ? 3 : 0;
    const bool hz = flag_on("patch-120hz");
    if (g == 0 && hz && (fps == 0 || fps == 2)) /* no frame-rate patch with 120 Hz: the payload's 40 LOCK */
        return MODE_40_120;
    if (g == 1 && hz && fps == 3)
        return MODE_60_120;
    if (g == 0 && !hz && fps == 0)
        return MODE_30_60;
    if (g == 2 && !hz && fps == 1)
        return MODE_UNLOCKED;
    if (g == 2 && !hz && fps == 0)
        return MODE_OFF;
    return MODE_OTHER;
}
/* 120 Hz output wanted by the menu (OTHER: the switch as it is) */
static bool menu_hz_wanted(void)
{
    const int m = g_ival[IT_MODE];
    return m == MODE_OTHER ? flag_on("patch-120hz") : m == MODE_40_120 || m == MODE_60_120;
}
/* the rows' values from the switches as they are (at launch, and each time the menu opens: menu_poll) */
static void menu_read_values(void)
{
    g_ival[IT_MODE] = menu_mode_from_switches();
#if G6_FSR3
    g_ival[IT_GEN] = flag_on("fsr3") ? GEN_FSR3 : flag_on("lsfg") ? GEN_LSFG : GEN_MOTION;
#else
    g_ival[IT_GEN] = flag_on("lsfg") ? GEN_LSFG : GEN_MOTION; /* MOTION unless /data/ps5-fg/switches/lsfg (mvfg.inc) */
#endif
    g_ival[IT_RCAS] = flag_on("rcas-high") ? 3 : flag_on("rcas-med") ? 2 : flag_on("rcas-low") ? 1 : 0;
    g_ival[IT_COLOR] = flag_on("color-cinema") ? 3 : flag_on("color-vivid") ? 2 : flag_on("color-subtle") ? 1 : 0;
    const bool always = flag_on("hudalways"), soft = flag_on("nohudmask"); /* DETECT unless hudalways (mvfg.inc) */
    g_ival[IT_HUD] = always ? (soft ? HUD_OTHER : HUD_ALWAYS) : soft ? HUD_SOFT : HUD_DETECT;
    const bool stale = flag_on("nostale"), cut = flag_on("nocut");
    g_ival[IT_SCENE] = stale != cut ? SCENE_MIXED : stale ? SCENE_BLEND : SCENE_REAL;
    g_ival[IT_GUARD] = flag_on("noguard") ? GUARD_OFF : GUARD_ON;
    g_ival[IT_UIMASK] = flag_on("nouimask") ? UIM_OFF : flag_on("uimaskdebug") ? UIM_SHOW : UIM_ON;
    g_ival[IT_FLOW] = flag_on("flow100") ? 3 : flag_on("flow75") ? 2 : flag_on("flow50") ? 1 : 0;
    g_ival[IT_LSFGHDR] = flag_on("lsfg-hdr") ? 1 : 0;
    g_ival[IT_ANTILAG] = flag_on("antilag") ? 1 : 0;
    g_ival[IT_ULKEEP] = flag_on("upscale-keep") ? 1 : 0;
    g_ival[IT_TIMING] = flag_on("late") ? 1 : 0;
    g_ival[IT_GRAPH] = flag_on("graph") ? 1 : 0;
    g_ival[IT_OVERLAY] = (flag_on("stats") ? OVL_STATS : 0) | (flag_on("patch-fpscounter") ? OVL_GAME : 0);
    g_ival[IT_BLUR] = flag_on("patch-noblur") ? BLUR_OFF : BLUR_ON;
    g_ival[IT_SKIPINTRO] = flag_on("patch-skipintro") ? 1 : 0;
    g_ival[IT_WEATHER] = flag_on("patch-weather") ? 1 : 0;
    g_ival[IT_WSTORY] = flag_on("patch-weather-story") ? 1 : 0;
    g_ival[IT_LIGHTGFX] = flag_on("patch-lightgfx-off") ? LGFX_OFF : flag_on("patch-lightgfx") ? LGFX_ON : LGFX_AUTO;
    g_ival[IT_FOV] = flag_on("patch-fov-140")   ? 4
                     : flag_on("patch-fov-130") ? 3
                     : flag_on("patch-fov-120") ? 2
                     : flag_on("patch-fov-110") ? 1
                                                : 0;
    g_ival[IT_TAAMODE] = flag_on("patch-ps5-preset-taa") ? 2 : flag_on("patch-pssr-50") ? 1 : flag_on("patch-pssr-35-off") ? 3 : 0; /* 35 / 50 / TAA / NATIVE */
    g_ival[IT_PROGFX] = flag_on("patch-ps5-preset-off") ? 1 : 0; /* a Pro with PSSR: PS5 (default) / PS5 PRO graphics */
    g_ival[IT_RES] = flag_on("profile-perf") ? 3 : flag_on("profile-fast") ? 2 : flag_on("profile-balanced") ? 1 : 0;
    g_ival[IT_AUTO] = flag_on("noauto") ? 1 : 0; /* ON unless /data/ps5-fg/switches/noauto (native/auto) */
    /* the output: 4K only with GAME TAA and /data/ps5-fg/switches/output-4k (upscale_live.inc switches it through the game's
     * reset); otherwise the game's own 1440p */
    g_ival[IT_UPSCALER] = flag_on("upscaler-taa") ? UPS_TAA : UPS_OFF; /* OFF unless picked */
    g_out_pick = flag_on("output-4k") ? OUT_4K : OUT_1440;
    g_render_size = flag_on("render-720") ? 2 : flag_on("render-1080") ? 1 : 0; /* MD_RENDER_VALS */
    g_ival[IT_LODBIAS] = flag_on("lodbias-auto") ? 1 : 0; /* lod_bias.inc reads it live */
    int style = -1; /* the first menu-style-* switch on; none: MD_THEME_DEFAULT (REFINED) */
    for (int k = 0; k < MD_THEMES && style < 0; k++)
    {
        char n[48];
        snprintf(n, sizeof(n), "menu-style-%s", MD_THEME_SLUGS[k]);
        if (flag_on(n))
            style = k;
    }
    g_menu_style = style < 0 ? MD_THEME_DEFAULT : style;
}
/* at launch: the XML patch list, the rows' values, the player's own presets */
static void menu_read_switches(void)
{
    mx_load();
    menu_read_values();
    mp_load_user();
}
/* the worker: the menu's style, one switch a style (CLASSIC's too: none on is the default, REFINED) - only these
 * switches, so a style press touches nothing else */
static void menu_write_style(void)
{
    const int style = g_menu_style;
    for (int k = 0; k < MD_THEMES; k++)
    {
        char n[48];
        snprintf(n, sizeof(n), "menu-style-%s", MD_THEME_SLUGS[k]);
        flag_set(n, style == k);
    }
}
/* the worker: the switches from the rows' values (a row showing OTHER / MIXED leaves its switches alone) */
static void menu_write_switches(void)
{
    const int mode = g_ival[IT_MODE];
    if (mode != MODE_OTHER)
    {
        /* 40 -> 120: no frame-rate patch - with 120 Hz the payload switches 40 LOCK on by itself, unless a frame-rate
         * patch of the player's own XML is on (native/one/patches.inc) */
        flag_set("gens0", mode == MODE_UNLOCKED || mode == MODE_OFF);
        flag_set("gens1", mode == MODE_60_120);
        flag_set("patch-fps-unlock", mode == MODE_UNLOCKED);
        flag_set("patch-fps-40", false);
        flag_set("patch-fps-full", mode == MODE_60_120);
        flag_set("patch-120hz", mode == MODE_40_120 || mode == MODE_60_120);
    }
    const int gen = g_ival[IT_GEN];
#if G6_FSR3
    flag_set("fsr3", gen == GEN_FSR3);
    flag_set("hybrid", false); /* the hybrid is gone (2026-12-03): an old switch is cleared */
#endif
    flag_set("lsfg", gen == GEN_LSFG);
    flag_set("mvfg", gen == GEN_MOTION); /* the old opt-in flag, kept in step for older builds */
    flag_set("rcas-low", g_ival[IT_RCAS] == 1);
    flag_set("rcas-med", g_ival[IT_RCAS] == 2);
    flag_set("rcas-high", g_ival[IT_RCAS] == 3);
    flag_set("color-subtle", g_ival[IT_COLOR] == 1);
    flag_set("color-vivid", g_ival[IT_COLOR] == 2);
    flag_set("color-cinema", g_ival[IT_COLOR] == 3);
    const int hud = g_ival[IT_HUD];
    if (hud != HUD_OTHER)
    {
        flag_set("hudalways", hud == HUD_ALWAYS);
        flag_set("huddetect", hud != HUD_ALWAYS); /* the old opt-in, kept in step for older builds */
        flag_set("nohudmask", hud == HUD_SOFT);
    }
    const int scene = g_ival[IT_SCENE];
    if (scene != SCENE_MIXED)
    {
        flag_set("nostale", scene == SCENE_BLEND);
        flag_set("nocut", scene == SCENE_BLEND);
    }
    flag_set("noguard", g_ival[IT_GUARD] == GUARD_OFF);
    flag_set("nouimask", g_ival[IT_UIMASK] == UIM_OFF); /* mvfg_poll reads both live */
    flag_set("uimaskdebug", g_ival[IT_UIMASK] == UIM_SHOW);
    flag_set("flow50", g_ival[IT_FLOW] == 1);
    flag_set("flow75", g_ival[IT_FLOW] == 2);
    flag_set("flow100", g_ival[IT_FLOW] == 3);
    flag_set("lsfg-hdr", g_ival[IT_LSFGHDR] == 1);
    flag_set("antilag", g_ival[IT_ANTILAG] == 1); /* live: antilag_poll reads /data/ps5-fg/switches/antilag */
    flag_set("upscale-keep", g_ival[IT_ULKEEP] == 1); /* read at the next launch (ul_start_native) */
    flag_set("late", g_ival[IT_TIMING] == 1);     /* live: early_poll reads /data/ps5-fg/switches/late */
    flag_set("stats", (g_ival[IT_OVERLAY] & OVL_STATS) != 0); /* at once (the menu thread follows the value) */
    flag_set("graph", g_ival[IT_GRAPH] == 1); /* at once, as stats (the flip-time sampler starts with it) */
    /* the game patches: the one payload applies them at the next launch (native/one/patches.inc). GPU memory and the
     * close game fix are no menu rows any more: GPU memory goes on by itself where it is needed, the close fix is on
     * unless /data/ps5-fg/switches/patch-closefix-off - the menu leaves both switches alone, and PSSR's */
    flag_set("patch-fpscounter", (g_ival[IT_OVERLAY] & OVL_GAME) != 0);
    flag_set("patch-noblur", g_ival[IT_BLUR] == BLUR_OFF);
    flag_set("patch-skipintro", g_ival[IT_SKIPINTRO] == 1);
    flag_set("patch-weather", g_ival[IT_WEATHER] == 1);
    flag_set("patch-weather-story", g_ival[IT_WSTORY] == 1);
    flag_set("patch-lightgfx", g_ival[IT_LIGHTGFX] == LGFX_ON); /* AUTO: neither (the payload decides by the model) */
    flag_set("patch-lightgfx-off", g_ival[IT_LIGHTGFX] == LGFX_OFF);
    flag_set("patch-fov-110", g_ival[IT_FOV] == 1); /* one at a time (native/one/patches.inc gp_is_fov) */
    flag_set("patch-fov-120", g_ival[IT_FOV] == 2);
    flag_set("patch-fov-130", g_ival[IT_FOV] == 3);
    flag_set("patch-fov-140", g_ival[IT_FOV] == 4);
    flag_set("patch-ps5-preset-taa", g_ival[IT_TAAMODE] == 2); /* TAA mode on a Pro (native/one/patches.inc) */
    flag_set("patch-pssr-50", g_ival[IT_TAAMODE] == 1);        /* PSSR at 50 % on a Pro, in place of 35 % */
    flag_set("patch-pssr-35-off", g_ival[IT_TAAMODE] == 3);    /* TEST 5I: PSSR NATIVE - neither 35 % nor 50 %, the game's own size */
    /* the Pro's own graphics settings with PSSR (2026-12-05, owner: "guys who want their ray trace shadows back"):
     * native/one/patches.inc leaves the built-in "PS5 preset on PS5 Pro with PSSR" out; with GAME TAA (TEST 5I) the same
     * 22 places of the TAA patch. Next launch. */
    flag_set("patch-ps5-preset-off", g_ival[IT_PROGFX] == 1);
    /* the launch render resolution (QUALITY: the game's own 1440p): written into the game at the next launch */
    /* no Launch resolution row any more: the game launches at its own size, RENDER RESOLUTION picks the render live */
    g_ival[IT_RES] = 0;
    flag_set("profile-balanced", false);
    flag_set("profile-fast", false);
    flag_set("profile-perf", false);
    flag_set("noauto", g_ival[IT_AUTO] == 1);
    if (g_ival[IT_UPSCALER] != UPS_PSSR) /* live: upscale_live.inc puts its hook in / out */
        flag_set("upscaler-taa", g_ival[IT_UPSCALER] == UPS_TAA);
    menu_render_write(); /* live: upscale_live.inc asks for the game's reset */
    flag_set("lodbias-auto", g_ival[IT_LODBIAS] == 1); /* live: lod_bias.inc */
    /* the players' own XML patches (page 3): applied at the next launch (native/one/user_patches.inc) */
    for (int k = 0; k < g_mx_n; k++)
        if (g_mx[k].usable)
        {
            char name[24];
            snprintf(name, sizeof(name), "xml-%s", g_mx[k].id);
            flag_set(name, g_mx_on[k] != 0);
        }
}

/* ---- 120 Hz output without the PS Patch System: the call its "120 Hz forced" makes (ps-patch-system,
 * host/shellcode/user_videoout_120hz.cpp: IsOutputSupported(handle, 15) > 0, then ConfigureOutput(handle, 15), after
 * the game's sceVideoOutOpen and before each RegisterBuffers). Ours comes later: at bring-up, right before the refresh
 * is measured, and from the menu at once - whether that late call takes is what the logs say. Its error text suggests
 * the PS Patch System may also patch ShellCore for it; IsOutputSupported's answer shows that. ---- */
extern "C" int32_t sceVideoOutIsOutputSupported(int32_t handle, uint32_t request, const void *, const void *,
                                                const void *);
extern "C" int32_t sceVideoOutConfigureOutput(int32_t handle, uint32_t request, const void *, const void *, const void *);
#define MENU_OUT_120HZ 15u
static int32_t g_hz_handle = -1;
static uint64_t g_hz_remeasure_t = 0;
static int g_hz_applied = 0; /* the menu value it was last applied for */
static void measure_refresh(int32_t handle); /* loop_label_inline.inc */
/* query, and configure when asked; true when the output was configured */
static bool menu_hz_apply(int32_t handle, bool configure, const char *when)
{
    const int32_t sup = sceVideoOutIsOutputSupported(handle, MENU_OUT_120HZ, nullptr, nullptr, nullptr);
    g_hz_offered = sup > 0 ? 1 : 0; /* the presets: is this a 120 Hz screen */
    if (!configure)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "120 Hz output (%s): IsOutputSupported(%d, 15) = %#x (AUTO: not configured)\n",
             when, (int)handle, (unsigned)sup);
        return false;
    }
    if (sup <= 0)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt",
             "120 Hz output (%s): IsOutputSupported(%d, 15) = %#x -> not offered (the screen, or ShellCore refuses)\n",
             when, (int)handle, (unsigned)sup);
        return false;
    }
    const int32_t cfg = sceVideoOutConfigureOutput(handle, MENU_OUT_120HZ, nullptr, nullptr, nullptr);
    flog("/data/ps5-fg/logs/ps5-worker.txt", "120 Hz output (%s): IsOutputSupported(%d, 15) = %#x -> ConfigureOutput = %#x%s\n",
         when, (int)handle, (unsigned)sup, (unsigned)cfg, cfg == 0 ? " (ok)" : "");
    return cfg == 0;
}
/* bring-up (lsfg_test.cpp), before measure_refresh: always the query (the probe), the call when switched on */
static void menu_hz_bringup(int32_t handle)
{
    g_hz_handle = handle;
    const bool want = flag_on("patch-120hz");
    g_hz_applied = want ? 1 : 0;
    if (menu_hz_apply(handle, want, "bring-up"))
    {
        usleep(1500000); /* let the output settle before the refresh is measured */
        g_hz_remeasure_t = tsc() + NS_TO_TSC(5000000000ull); /* and once more later, in case it took longer */
    }
}

/* ---- the game's scePadReadState, through us ---- */
typedef int32_t (*pad_read_fn)(int32_t, void *);
/* each button's state as the menu sees it: down from the first read it is down at; up again once it has read up at two
 * reads in a row from two different game frames (MBTN_UP_NS apart: the game's handles are read at the same instant) */
#define MBTN_UP_NS 15000000ull
static bool g_mbtn_down[31];
static uint64_t g_mbtn_up_t[31]; /* the first read it was up at, since it was down (0: none) */
static uint8_t g_mbtn_up_n[31];  /* up reads in a row since it was down */
/* a pick that goes through the game's reset (Render, Output, Upscaler OFF) takes our loop off the screen for 0.5 to
 * 1.1 s, and the menu closed itself on every one (2026-12-03, TEST 3 on the Pro: 7 of 7). It stays open through such
 * a gap: within 4 s of the last frame it was on, while a pick of the last 4 s or an Upscaling change still waits for
 * its reset. The game still gets no buttons and presses still count; the menu is drawn again when our loop is back.
 * A longer gap (the loop stopped, a layout the menu does not fit) closes it as before. */
static volatile uint64_t g_menu_pick_t = 0; /* tsc of the last value change (menu_input) */
static bool menu_gap_kept(uint64_t last, uint64_t now)
{
    if (!g_menu_open || !last || now < last || TSC_NS(last, now) >= 4000000000ull)
        return false;
    const uint64_t pick = g_menu_pick_t;
    return (pick && pick <= now && TSC_NS(pick, now) < 4000000000ull) || menu_ups_state() == 1;
}
static void menu_input(uint32_t b, uint64_t now)
{
    /* a press: down now while the button was up. The game reads the pad once a game frame, and in the city it delivers
     * its frames ~50 ms apart every other frame (2026-12-02, base PS5, 2,932 gaps of 46..58 ms in one session): a
     * button held across such a gap was down at the read before it, so it stays one press however long the gap. An
     * empty read in between is not a release either: up needs up reads in two different frames. (Until V0.9 TEST 10 a
     * press needed 150 ms with no down read before it: quick taps in a row were lost and the menu looked hung - owner,
     * 2026-12-04. A simulation of the game's read timing: 60-90 ms taps, 1 of 5 counted at 40 fps; now 5 of 5, and 4-5
     * of 5 with the city's 25 / 50 ms frames; TEST 10a's 40 ms still lost 2-3 of 5 there.) */
    uint32_t pressed = 0, recent = 0;
    for (int i = 0; i < 31; i++)
    {
        const uint32_t bit = 1u << i;
        if (b & bit)
        {
            if (!g_mbtn_down[i])
                pressed |= bit;
            g_mbtn_down[i] = true;
            g_mbtn_up_t[i] = 0, g_mbtn_up_n[i] = 0;
        }
        else if (g_mbtn_down[i])
        {
            if (!g_mbtn_up_t[i] || now < g_mbtn_up_t[i])
                g_mbtn_up_t[i] = now;
            if (g_mbtn_up_n[i] < 255)
                g_mbtn_up_n[i]++;
            if (g_mbtn_up_n[i] >= 2 && TSC_NS(g_mbtn_up_t[i], now) >= MBTN_UP_NS)
                g_mbtn_down[i] = false;
        }
        if (g_mbtn_down[i])
            recent |= bit;
    }
    g_mpad_prev = b;
    const uint64_t last = g_menu_last_show;
    const bool live = last && (now < last || TSC_NS(last, now) < 300000000ull);
    if (!live && !menu_gap_kept(last, now)) /* our loop is not on screen (stopped, or not a layout the menu fits) */
    {
        if (g_menu_open)
            g_menu_open = false, g_menu_change++;
        g_mpad_hold = false;
        return;
    }
    /* the shortcut: the press that completes L1 + R1 + touchpad toggles the menu */
    if ((b & MENU_COMBO) == MENU_COMBO && (pressed & MENU_COMBO))
    {
        g_menu_open = !g_menu_open;
        if (g_menu_open)
        {
            g_menu_page = 0, g_menu_sel = 0;
            g_menu_opens++;
        }
        g_menu_change++;
        g_mpad_hold = true;
        return;
    }
    if (g_mpad_hold && !(recent & MENU_COMBO))
        g_mpad_hold = false;
    if (!g_menu_open || g_mpad_hold)
        return;
    if (pressed & (MB_TRIANGLE | MB_SQUARE)) /* the menu's style: Triangle the next one, Square the one before */
    {
        const int st = g_menu_style >= 0 && g_menu_style < MD_THEMES ? g_menu_style : 0;
        g_menu_style = (st + ((pressed & MB_TRIANGLE) ? 1 : MD_THEMES - 1)) % MD_THEMES;
        g_menu_style_req++, g_menu_change++;
        return;
    }
    uint32_t nav = pressed;
    if (recent & (MB_UP | MB_DOWN)) /* held up / down repeats: after 250 ms, then every 70 ms (was 350 / 120) */
    {
        if (pressed & (MB_UP | MB_DOWN))
            g_mpad_repeat_t = now + NS_TO_TSC(250000000ull);
        else if ((b & (MB_UP | MB_DOWN)) && now >= g_mpad_repeat_t)
        {
            nav |= b & (MB_UP | MB_DOWN);
            g_mpad_repeat_t = now + NS_TO_TSC(70000000ull);
        }
    }
    const int page = g_menu_page >= 0 && g_menu_page < MD_PAGES ? g_menu_page : 0;
    int count = 0;
    const md_item *items = md_page_items(page, &count);
    if (count < 1)
        return;
    if (g_menu_sel >= count) /* the rows of a page can change (the generator, HDR, page 3's list) */
        g_menu_sel = count - 1;
    if (nav & MB_UP)
        g_menu_sel = (g_menu_sel + count - 1) % count, g_menu_change++;
    if (nav & MB_DOWN)
        g_menu_sel = (g_menu_sel + 1) % count, g_menu_change++;
    const int s = g_menu_sel;
    auto go_to = [](int p, int row) {
        g_menu_page = p, g_menu_sel = row > 0 ? row : 0;
        g_menu_change++;
    };
    if (pressed & MB_CIRCLE) /* back a page, or close */
    {
        if (page == 3)
            go_to(2, md_row_of(2, IT_XML));
        else if (page == 4)
            go_to(0, md_row_of(0, IT_UPSCALE));
        else if (page == 2)
            go_to(0, md_row_of(0, IT_PATCHES));
        else if (page == 1)
            go_to(0, md_row_of(0, IT_TUNING));
        else
            g_menu_open = false, g_menu_change++;
        return;
    }
    if (page == 3) /* your XML patches */
    {
        mx_pad(s, pressed);
        return;
    }
    const int id = g_md_rowid[page][s];
    if (!items[s].nvals) /* the action rows */
    {
        const bool go = (pressed & (MB_CROSS | MB_RIGHT)) != 0;
        if (id == IT_TUNING && go)
            go_to(1, 0);
        else if (id == IT_PATCHES && go)
            go_to(2, 0);
        else if (id == IT_UPSCALE && go)
            go_to(4, 0);
        else if (id == IT_XML && go)
        {
            g_mx_off = 0;
            mx_build_rows();
            go_to(3, 0);
        }
        else if (id == IT_SAVE && (pressed & MB_CROSS))
            g_mp_save_req++; /* the worker writes the file (menu_poll) */
        return;
    }
    const int d = (pressed & (MB_RIGHT | MB_CROSS)) ? 1 : (pressed & MB_LEFT) ? -1 : 0;
    if (!d || id < 0 || id >= IT_COUNT || items[s].nvals < 2 || items[s].greyed) /* nothing to pick now */
        return;
    if (id == IT_UPSCALER && g_ival[id] == UPS_PSSR) /* PSSR kept: shown only */
        return;
    const int n = items[s].nvals, cur = g_ival[id];
    const int next = cur < 0 || cur >= n ? (d > 0 ? 0 : n - 1) : (cur + n + d) % n; /* from OTHER / CUSTOM: an end */
    if (id == IT_PRESET)
        mp_apply(next);
    else
        g_ival[id] = next;
    /* one weather patch at a time (native/one/patches.inc applies only the story fix when both are on): Dynamic weather
     * picks from every cycle with no forecast, the Story Mode Weather Fix sets the chapter's season */
    if (id == IT_WEATHER && next == 1)
        g_ival[IT_WSTORY] = 0;
    else if (id == IT_WSTORY && next == 1)
        g_ival[IT_WEATHER] = 0;
    if (id == IT_RENDER && g_render_top_shown >= 0) /* the size picked, from the row as it was shown */
        g_render_size = g_render_top_shown + next < 3 ? g_render_top_shown + next : 2;
    else if (id == IT_OUTPUT)
        g_out_pick = next == OUT_4K ? OUT_4K : OUT_1440;
    g_menu_values++;
    g_menu_pick_t = now; /* the menu stays open through the gap this pick may cause (menu_gap_kept) */
    menu_refresh();
}
/* this handle's buttons in, all handles' buttons out (those read in the last 0.1 s) */
static uint32_t menu_pad_merge(int32_t handle, uint32_t b, uint64_t now)
{
    mpad_slot *s = nullptr;
    for (int i = 0; i < g_mnpads && !s; i++)
        if (g_mpads[i].handle == handle)
            s = &g_mpads[i];
    if (!s)
    {
        s = &g_mpads[g_mnpads < MPAD_MAX ? g_mnpads++ : MPAD_MAX - 1];
        s->handle = handle, s->reads = 0;
    }
    s->b = b, s->t = now, s->reads++;
    uint32_t all = 0;
    for (int i = 0; i < g_mnpads; i++)
        if (g_mpads[i].t <= now && TSC_NS(g_mpads[i].t, now) < 100000000ull)
            all |= g_mpads[i].b;
    return all;
}
static bool fm_pad(uint32_t buttons, bool menu_open, uint64_t now); /* fmradio.inc */
static int32_t menu_pad_hook(int32_t handle, void *data)
{
    hitch_pad(tsc()); /* the game's frame starts (TEST 5C), before anti-lag's sleep */
    antilag_on_pad_pre(handle, g_menu_open);
    const int32_t rc = ((pad_read_fn)(uintptr_t)g_menu_orig_pad)(handle, data);
    g_menu_pad_calls++;
    if (rc != 0 || !data)
        return rc;
    uint8_t *d = (uint8_t *)data;
    if (g_pad_on)
        pad_apply(d); /* padhook.inc: a test tool, off unless /data/ps5-fg/switches/testpad */
    const uint32_t own = *(const uint32_t *)d;
    while (__atomic_exchange_n(&g_mpad_lock, 1, __ATOMIC_ACQUIRE)) /* in case the game reads from two threads */
        __asm__ volatile("pause");
    const uint64_t now = tsc();
    const uint32_t b = menu_pad_merge(handle, own & 0x7fffffffu, now);
    menu_input(b, now);
    const bool fm_open = fm_pad(b, g_menu_open, now); /* the FM radio mod's panel (fmradio.inc) */
    const bool mask = g_menu_open || g_mpad_hold || fm_open || (b & MENU_COMBO) == MENU_COMBO;
    __atomic_store_n(&g_mpad_lock, 0, __ATOMIC_RELEASE);
    if (mask)
    {
        *(uint32_t *)d = own & 0x80000000u; /* no buttons (the top bit is not a button) */
        d[4] = d[5] = d[6] = d[7] = 0x80; /* sticks centred */
        d[8] = d[9] = 0;                  /* triggers released */
        d[52] = 0;                        /* ScePadData.touchData.touchNum: no touches */
        g_menu_masked++;
    }
    return rc;
}

/* ---- the pictures: rendered on the menu thread, blended by the present thread. Two of them, each double-buffered:
 * the menu (while open) and the stats overlay (while switched on). The present thread claims a picture (reading) for
 * the length of one frame copy; the menu thread converts into the other one and then swaps (front). ---- */
struct menu_pic
{
    uint16_t *cv;          /* the canvas (md_render / md_render_stats) */
    uint32_t *col[2];      /* two finished pictures in the display format (md_convert) */
    uint8_t *alpha[2];
    volatile bool hdr[2];  /* the format each was converted to */
    volatile int front;    /* the picture to show (-1: none yet) */
    volatile int reading;  /* the picture the present thread is blending from */
};
static menu_pic g_mpic = {nullptr, {}, {}, {}, -1, -1}; /* the menu */
static menu_pic g_spic = {nullptr, {}, {}, {}, -1, -1}; /* the stats overlay */
static menu_pic g_bpic = {nullptr, {}, {}, {}, -1, -1}; /* the status banner (its own picture, the stats overlay's size) */
static volatile int g_mstat_real = -1, g_mstat_gen = -1; /* fps for the status chips and the overlay; -1 measuring */
static volatile uint32_t g_mstat_seq = 0;
static uint64_t g_mstat_t = 0, g_mstat_real0 = 0, g_mstat_gen0 = 0;
static int g_mthread_rc = -99;
static bool g_malloc_failed = false;
static volatile bool g_mmem_ready = false;
static uint64_t g_mrenders = 0, g_mblends = 0, g_srenders = 0;

/* the present thread: claim the picture on show, then make sure it still is (the menu thread may have swapped) */
static int pic_claim(menu_pic &p)
{
    int f = __atomic_load_n(&p.front, __ATOMIC_SEQ_CST);
    for (;;)
    {
        __atomic_store_n(&p.reading, f, __ATOMIC_SEQ_CST);
        const int f2 = __atomic_load_n(&p.front, __ATOMIC_SEQ_CST);
        if (f2 == f)
            return f;
        f = f2;
    }
}
static void pic_release(menu_pic &p)
{
    __atomic_store_n(&p.reading, -1, __ATOMIC_SEQ_CST);
}
/* the menu thread: the picture that is not on screen, once the present thread is not blending from it */
static int pic_back(menu_pic &p)
{
    const int back = __atomic_load_n(&p.front, __ATOMIC_SEQ_CST) == 0 ? 1 : 0;
    while (__atomic_load_n(&p.reading, __ATOMIC_SEQ_CST) == back)
        usleep(200);
    return back;
}
static void pic_publish(menu_pic &p, int i, bool hdr)
{
    p.hdr[i] = hdr;
    __atomic_store_n(&p.front, i, __ATOMIC_SEQ_CST);
}
static void pic_hide(menu_pic &p)
{
    if (__atomic_load_n(&p.front, __ATOMIC_SEQ_CST) >= 0)
        __atomic_store_n(&p.front, -1, __ATOMIC_SEQ_CST); /* the next showing starts from a fresh picture */
}

#include "fmradio.inc" /* the FM radio mod's overlay and pad */

#define MENU_CV_BYTES ((size_t)MD_W * MD_H * 8u)
#define MENU_COL_BYTES ((size_t)MD_TILES * MD_TILE_TEXELS * 4u)
#define MENU_ALPHA_BYTES ((size_t)MD_TILES * MD_TILE_TEXELS)
#define STATS_CV_BYTES ((size_t)MS_W * MS_H * 8u)
#define STATS_COL_BYTES ((size_t)MS_TW * MS_TH * MD_TILE_TEXELS * 4u)
#define STATS_ALPHA_BYTES ((size_t)MS_TW * MS_TH * MD_TILE_TEXELS)
#define MENU_MEM_BYTES                                                                                                 \
    (MENU_CV_BYTES + 2u * MENU_COL_BYTES + 2u * MENU_ALPHA_BYTES + STATS_CV_BYTES + 2u * STATS_COL_BYTES +             \
     2u * STATS_ALPHA_BYTES + STATS_CV_BYTES + 2u * STATS_COL_BYTES + 2u * STATS_ALPHA_BYTES + 64u)
/* both canvases and all four pictures out of one block (every part a multiple of 64 bytes) */
static void menu_carve(void *mem)
{
    uint8_t *p = (uint8_t *)(((uintptr_t)mem + 63u) & ~(uintptr_t)63u);
    g_mpic.cv = (uint16_t *)p, p += MENU_CV_BYTES;
    g_mpic.col[0] = (uint32_t *)p, p += MENU_COL_BYTES;
    g_mpic.col[1] = (uint32_t *)p, p += MENU_COL_BYTES;
    g_mpic.alpha[0] = p, p += MENU_ALPHA_BYTES;
    g_mpic.alpha[1] = p, p += MENU_ALPHA_BYTES;
    g_spic.cv = (uint16_t *)p, p += STATS_CV_BYTES;
    g_spic.col[0] = (uint32_t *)p, p += STATS_COL_BYTES;
    g_spic.col[1] = (uint32_t *)p, p += STATS_COL_BYTES;
    g_spic.alpha[0] = p, p += STATS_ALPHA_BYTES;
    g_spic.alpha[1] = p, p += STATS_ALPHA_BYTES;
    g_bpic.cv = (uint16_t *)p, p += STATS_CV_BYTES;
    g_bpic.col[0] = (uint32_t *)p, p += STATS_COL_BYTES;
    g_bpic.col[1] = (uint32_t *)p, p += STATS_COL_BYTES;
    g_bpic.alpha[0] = p, p += STATS_ALPHA_BYTES;
    g_bpic.alpha[1] = p;
    __atomic_store_n(&g_mmem_ready, true, __ATOMIC_RELEASE); /* last: the menu thread starts from it */
}
/* bring-up (lsfg_test.cpp, its own thread, right after mvfg_init - the allocator is externally synchronized): the
 * memory from the driver's pool, CPU-mapped like LSFG's frame images (which show() reads at full speed) */
static void menu_alloc_vma(VmaAllocator allocator)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = MENU_MEM_BYTES;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VmaAllocationInfo info = {};
    const VkResult r = allocator ? vmaCreateBuffer(allocator, &bci, &aci, &buffer, &alloc, &info) : VK_ERROR_UNKNOWN;
    if (r == VK_SUCCESS && info.pMappedData)
        menu_carve(info.pMappedData);
    flog("/data/ps5-fg/logs/ps5-worker.txt", "menu: %llu KiB from the driver's pool -> %d (mapped %p)\n",
         (unsigned long long)(MENU_MEM_BYTES >> 10), (int)r, info.pMappedData);
}
/* the menu thread, only if bring-up had no memory for it: direct memory */
static bool menu_alloc(void)
{
    void *mem = aligned_alloc(64, MENU_MEM_BYTES);
    if (!mem)
        return false;
    menu_carve(mem);
    return true;
}

/* ---- the stats overlay's sensors: the functions the loader resolved in the game's libkernel (alloc_shared), used
 * the way PrefBar (X1NONs/PrefBar, GPL-3.0) uses them. CPU use = 100 % minus the share of each core's idle thread
 * (SceIdleCpu0..7) in the time between two samples. ---- */
static const alloc_shared *g_menu_ash = nullptr; /* lsfg_test.cpp: the loader's struct */
struct ms_ts
{
    int64_t sec, nsec;
};
struct ms_proc_stats
{
    int32_t lo_data;
    uint32_t td_tid;
    ms_ts user, sys;
};
static_assert(sizeof(ms_proc_stats) == 0x28, "sceKernelGetCpuUsage's entry is 0x28 bytes");
#define MS_MAX_THREADS 3072
/* 120 KiB, allocated on the stats overlay's first CPU reading - not in the module's image, which must stay inside its
 * 32 MiB region (V0.10 TEST 3: #181's helpers took it over) */
static ms_proc_stats *g_ms_threads = nullptr;
static uint32_t g_ms_idle_tid[8];
static unsigned g_ms_idle_mask = 0;
static double g_ms_prev_idle[8];
static uint64_t g_ms_prev_t = 0;
static int g_ms_cpu_pct = -1;
static uint64_t g_ms_samples = 0;

static void stats_cpu_use(const alloc_shared *a, int32_t *rc_out, int32_t *n_out)
{
    if (!g_ms_threads)
        g_ms_threads = (ms_proc_stats *)calloc(MS_MAX_THREADS, sizeof(ms_proc_stats));
    if (!g_ms_threads)
    {
        *rc_out = -1, *n_out = 0;
        return;
    }
    int32_t n = MS_MAX_THREADS;
    const int32_t rc = ((int32_t(*)(ms_proc_stats *, int32_t *))a->fn_cpu_usage)(g_ms_threads, &n);
    *rc_out = rc, *n_out = n;
    if (rc != 0 || n <= 0)
        return;
    if (n > MS_MAX_THREADS)
        n = MS_MAX_THREADS;
    if (g_ms_idle_mask != 0xffu && a->fn_thread_name) /* find each core's idle thread (until all 8 are known) */
        for (int i = 0; i < n; i++)
        {
            char name[0x40] = {};
            if (((int32_t(*)(uint32_t, char *))a->fn_thread_name)(g_ms_threads[i].td_tid, name) != 0 ||
                strncmp(name, "SceIdleCpu", 10) != 0 || name[10] < '0' || name[10] > '7' || name[11])
                continue;
            const int core = name[10] - '0';
            if (!(g_ms_idle_mask & (1u << core)))
                g_ms_idle_tid[core] = g_ms_threads[i].td_tid, g_ms_idle_mask |= 1u << core;
        }
    if (!g_ms_idle_mask)
        return;
    const uint64_t now = tsc();
    double idle[8] = {};
    unsigned seen = 0;
    for (int core = 0; core < 8; core++)
        if (g_ms_idle_mask & (1u << core))
            for (int i = 0; i < n; i++)
                if (g_ms_threads[i].td_tid == g_ms_idle_tid[core])
                {
                    const ms_proc_stats &t = g_ms_threads[i];
                    idle[core] = (double)(t.user.sec + t.sys.sec) + (double)(t.user.nsec + t.sys.nsec) / 1e9;
                    seen |= 1u << core;
                    break;
                }
    g_ms_idle_mask = seen; /* a core whose idle thread vanished is looked for again */
    if (g_ms_prev_t)
    {
        const double dt = (double)TSC_NS(g_ms_prev_t, now) / 1e9;
        double busy = 0;
        int cores = 0;
        for (int core = 0; core < 8 && dt > 0.1; core++)
            if (seen & (1u << core))
            {
                double f = (idle[core] - g_ms_prev_idle[core]) / dt;
                f = f < 0 ? 0 : f > 1 ? 1 : f;
                busy += 1.0 - f, cores++;
            }
        if (cores)
            g_ms_cpu_pct = (int)(busy * 100.0 / cores + 0.5);
    }
    for (int core = 0; core < 8; core++)
        g_ms_prev_idle[core] = idle[core];
    g_ms_prev_t = now;
}

/* the readings the auto-launcher writes once a second (native/auto/ps5fg_auto.c): the sensor calls are refused inside
 * the game process (2026-11-30, 13.00: temperatures, clock and power 0x80020002, CPU use 0x8002004e, the fan duty not
 * exported there), and work from a payload process - where PrefBar calls them too */
#define SENSORS_PATH "/data/ps5-fg/logs/ps5-fg-sensors.txt"
static bool g_ms_inproc_dead = false; /* the in-game calls were all refused: only the launcher's file */
static bool stats_from_file(md_stats_view &v)
{
    const int fd = open(SENSORS_PATH, O_RDONLY);
    if (fd < 0)
        return false;
    char b[256];
    const ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0)
        return false;
    b[n] = 0;
    long t = 0;
    int cc = -1, gc = -1, cp = -1, gm = -1, fp = -1, pw = -1;
    if (sscanf(b, "t=%ld cpu_c=%d gpu_c=%d cpu_pct=%d gpu_mhz=%d fan_pct=%d power_w=%d", &t, &cc, &gc, &cp, &gm, &fp,
               &pw) != 7)
        return false;
    const long now = (long)time(nullptr);
    if (now - t > 3 || t - now > 3)
        return false; /* stale: no launcher sampling (sent without it, or stopped) */
    v.cpu_c = cc, v.gpu_c = gc, v.cpu_pct = cp, v.gpu_mhz = gm, v.fan_pct = fp, v.power_w = pw;
    return true;
}

/* the same calls inside the game (other firmwares may allow them) */
static void stats_inproc(md_stats_view &v, char *why, size_t why_n)
{
    const alloc_shared *a = g_menu_ash;
    int32_t rc_ct = -1, rc_st = -1, rc_fan = -1, rc_use = -1, n_use = 0, rc_clk = -1, rc_pw = -1;
    if (a && a->fn_cpu_temp)
    {
        int t = 0;
        rc_ct = ((int32_t(*)(int *))a->fn_cpu_temp)(&t);
        if (rc_ct == 0 && t > 0 && t < 150)
            v.cpu_c = t;
    }
    if (a && a->fn_soc_temp)
    {
        int t = 0;
        rc_st = ((int32_t(*)(int, int *))a->fn_soc_temp)(0, &t);
        if (rc_st == 0 && t > 0 && t < 150)
            v.gpu_c = t;
    }
    if (a && a->fn_fan_duty)
    {
        uint16_t duty = 0;
        uint64_t chassis = 0;
        rc_fan = ((int32_t(*)(uint16_t *, uint64_t *))a->fn_fan_duty)(&duty, &chassis);
        if (rc_fan == 0 && duty <= 1024u)
            v.fan_pct = (int)(((uint32_t)duty * 100u + 512u) / 1024u); /* Q10 duty, not RPM */
    }
    if (a && a->fn_soc_clock)
    {
        uint32_t dom[32] = {};
        rc_clk = ((int32_t(*)(uint32_t *))a->fn_soc_clock)(dom);
        if (rc_clk == 0 && dom[20] >= 100u && dom[20] <= 5000u)
            v.gpu_mhz = (int)dom[20];
    }
    if (a && a->fn_soc_power)
    {
        uint32_t raw[28] = {};
        rc_pw = ((int32_t(*)(uint32_t *))a->fn_soc_power)(raw);
        uint64_t mw = 0;
        for (int lane = 0; lane < 8; lane++)
            mw += raw[lane * 3];
        if (rc_pw == 0 && mw > 0 && mw < 1000000u)
            v.power_w = (int)(mw / 1000u);
    }
    if (a && a->fn_cpu_usage)
        stats_cpu_use(a, &rc_use, &n_use);
    v.cpu_pct = g_ms_cpu_pct;
    if (rc_ct != 0 && rc_st != 0 && rc_fan != 0 && rc_use != 0 && rc_clk != 0 && rc_pw != 0)
        g_ms_inproc_dead = true;
    snprintf(why, why_n,
             "in the game: cpu temp rc %#x | soc temp rc %#x | fan rc %#x | cpu usage rc %#x n %d idle cores %#x | soc "
             "clock rc %#x | power rc %#x",
             (unsigned)rc_ct, (unsigned)rc_st, (unsigned)rc_fan, (unsigned)rc_use, n_use, g_ms_idle_mask,
             (unsigned)rc_clk, (unsigned)rc_pw);
}

static void stats_sample(md_stats_view &v)
{
    v.real_fps = g_mstat_real;
    v.total_fps = g_mstat_real >= 0 && g_mstat_gen >= 0 ? g_mstat_real + g_mstat_gen : -1;
    v.lag_ms = g_lat_recent_ms;
    v.shown_ms = g_lat_screen_ms;
    v.cpu_c = v.gpu_c = v.cpu_pct = v.gpu_mhz = v.fan_pct = v.power_w = -1;
    char why[256] = "from the auto-launcher's readings";
    if (!stats_from_file(v))
    {
        if (!g_ms_inproc_dead)
            stats_inproc(v, why, sizeof(why));
        else
            snprintf(why, sizeof(why), "no readings: the game process may not read the sensors, and no auto-launcher "
                                       "is writing %s", SENSORS_PATH);
    }
    if (++g_ms_samples == 3 || g_ms_samples % 600 == 0) /* at the start, then every ~10 min */
        flog("/data/ps5-fg/logs/ps5-worker.txt", "stats: cpu %d C %d %% | gpu %d C %d MHz | fan %d %% | power %d W (%s)\n", v.cpu_c,
             v.cpu_pct, v.gpu_c, v.gpu_mhz, v.fan_pct, v.power_w, why);
}

static void *menu_thread(void *arg)
{
    (void)arg;
    uint32_t drawn_change = 0, drawn_stat = 0, s_drawn_stat = 0;
    int drawn_hdr = -1, s_drawn_hdr = -1;
    uint64_t s_drawn_t = 0;
    for (;;)
    {
        /* the status banner: what to say now */
        {
            static int said_on = 0, ul_was = 0;
            static uint64_t t_start = 0;
            if (!t_start)
            {
                t_start = tsc();
                menu_note("FRAME GEN STARTING", "PLEASE WAIT", 45000);
            }
            /* the second reading with generated frames: the first one covers part of the start (35 / 101 at 40 / 120) */
            static uint32_t on_seq = 0;
            if (!said_on && g_mstat_gen > 0 && !on_seq)
                on_seq = g_mstat_seq;
            if (!said_on && g_mstat_gen > 0 && on_seq && g_mstat_seq != on_seq)
            {
                char l2[40];
                snprintf(l2, sizeof(l2), "%d REAL  %d TOTAL", (int)g_mstat_real, (int)g_mstat_real + (int)g_mstat_gen);
                menu_note("FRAME GEN ON", l2, 10000);
                said_on = 1;
            }
            const int ul = menu_ups_state();
            if (ul == 1 && ul_was != 1)
                menu_note("APPLYING CHANGES", "A SHORT HITCH", 60000);
            else if (ul == 0 && ul_was == 1)
                menu_note("RESOLUTION APPLIED", "", 3000);
            else if (ul == 2 && ul_was == 1)
                menu_note("CHANGE NOT APPLIED", "RESTART THE GAME", 6000);
            ul_was = ul;
        }
        fm_update(menu_hdr_now()); /* the FM radio mod's picture, converted when it changes (fmradio.inc) */
        const bool note = menu_note_on();
        const bool open = g_menu_open, stats = menu_ovl_on(), graph = menu_graph_on();
        static int s_drawn_graph = -1;
        static uint32_t b_drawn_seq = 0;
        static int b_drawn_hdr = -1;
        if (!open)
            pic_hide(g_mpic), drawn_hdr = -1;
        if (!stats)
            pic_hide(g_spic), s_drawn_hdr = -1;
        if (!note)
            pic_hide(g_bpic), b_drawn_hdr = -1;
        if (!open && !stats && !note)
        {
            usleep(20000);
            continue;
        }
        if (!__atomic_load_n(&g_mmem_ready, __ATOMIC_ACQUIRE))
        {
            const bool first = !g_malloc_failed;
            const bool ok = first && menu_alloc();
            if (first) /* one line, not one per opening */
                flog("/data/ps5-fg/logs/ps5-worker.txt", "menu: picture buffers %s\n",
                     ok ? "from direct memory" : "NOT allocated (no pool memory at bring-up, no direct memory): menu off");
            if (!ok)
            {
                g_malloc_failed = true;
                if (g_menu_open)
                    g_menu_open = false, g_menu_change++;
                usleep(20000);
                continue;
            }
        }
        const bool hdr = menu_hdr_now();
        /* the stats overlay: once a second (new fps, new readings), or when the format changes */
        const uint32_t st = g_mstat_seq;
        const uint64_t now = tsc();
        /* the status banner: only when its text changes (it has no numbers of its own to refresh) */
        if (note && (__atomic_load_n(&g_bpic.front, __ATOMIC_SEQ_CST) < 0 || g_note_seq != b_drawn_seq ||
                     (int)hdr != b_drawn_hdr))
        {
            md_stats_view bv = {};
            bv.rows = false, bv.right = true, bv.note1 = g_note[0], bv.note2 = g_note[1];
            md_render_stats(g_bpic.cv, bv);
            const int back = pic_back(g_bpic);
            md_convert(g_bpic.cv, g_bpic.col[back], g_bpic.alpha[back], hdr, MS_W, MS_H);
            pic_publish(g_bpic, back, hdr);
            b_drawn_seq = g_note_seq, b_drawn_hdr = hdr;
        }
        /* the frame time graph: 10 times a second (its bars scroll), the sensors not read (it shows no readings) */
        if (stats && (__atomic_load_n(&g_spic.front, __ATOMIC_SEQ_CST) < 0 || st != s_drawn_stat ||
                      (int)hdr != s_drawn_hdr || (int)graph != s_drawn_graph ||
                      TSC_NS(s_drawn_t, now) >= (graph ? 100000000ull : 1000000000ull)))
        {
            md_stats_view sv = {};
            static uint16_t ft[MS_GRAPH_MAX];
            if (graph)
            {
                const uint32_t n = __atomic_load_n(&g_mg_n, __ATOMIC_ACQUIRE);
                const uint32_t k = n < (uint32_t)MS_GRAPH_MAX ? n : (uint32_t)MS_GRAPH_MAX;
                for (uint32_t i = 0; i < k; i++)
                    ft[i] = g_mg_ring[(n - k + i) % MG_RING];
                sv.real_fps = g_mstat_real;
                sv.total_fps = g_mstat_real >= 0 && g_mstat_gen >= 0 ? g_mstat_real + g_mstat_gen : -1;
                sv.ft = ft, sv.ft_n = (int)k;
                sv.slot_ms = g_vblank_ticks && g_tsc_hz ? (float)((double)g_vblank_ticks * 1000.0 / (double)g_tsc_hz)
                                                        : 1000.f / 120.f;
            }
            else
                stats_sample(sv);
            md_render_stats(g_spic.cv, sv);
            const int back = pic_back(g_spic);
            md_convert(g_spic.cv, g_spic.col[back], g_spic.alpha[back], hdr, MS_W, MS_H);
            pic_publish(g_spic, back, hdr);
            s_drawn_stat = st, s_drawn_hdr = hdr, s_drawn_t = now, s_drawn_graph = graph;
            g_srenders++;
        }
        /* the menu: when something on it changed */
        const uint32_t ch = g_menu_change;
        if (open && (__atomic_load_n(&g_mpic.front, __ATOMIC_SEQ_CST) < 0 || ch != drawn_change || st != drawn_stat ||
                     (int)hdr != drawn_hdr))
        {
            md_view v = {};
            v.page = g_menu_page >= 0 && g_menu_page < MD_PAGES ? g_menu_page : 0;
            v.sel = g_menu_sel;
            int count = 0;
            (void)md_page_items(v.page, &count);
            for (int i = 0; i < count && i < MD_MAX_ITEMS; i++)
            {
                const int id = v.page != 3 ? g_md_rowid[v.page][i] : -1;
                v.vals[i] = v.page == 3 ? mx_row_val(i) : id >= 0 && id < IT_COUNT ? g_ival[id] : 0;
            }
            v.real_fps = g_mstat_real, v.gen_fps = g_mstat_gen;
            v.hdr = hdr;
            v.theme = g_menu_style;
            const uint64_t t0 = tsc();
            md_render(g_mpic.cv, v);
            const uint64_t t1 = tsc();
            const int back = pic_back(g_mpic);
            md_convert(g_mpic.cv, g_mpic.col[back], g_mpic.alpha[back], hdr);
            pic_publish(g_mpic, back, hdr);
            const uint64_t t2 = tsc();
            drawn_change = ch, drawn_stat = st, drawn_hdr = hdr;
            if (g_mrenders++ < 3)
                flog("/data/ps5-fg/logs/ps5-worker.txt", "menu: picture %llu (%s): render %llu ms, convert %llu ms\n",
                     (unsigned long long)g_mrenders, hdr ? "HDR" : "SDR",
                     (unsigned long long)(TSC_NS(t0, t1) / 1000000ull), (unsigned long long)(TSC_NS(t1, t2) / 1000000ull));
        }
        usleep(4000);
    }
    return nullptr;
}

/* the present thread (show()): the frame into our display buffer - with the menu and / or the stats overlay
 * blended in */
static void menu_frame_copy(void *dst, const void *src, size_t bytes, bool gpu_src)
{
    if (bytes != MENU_FRAME_BYTES)
    {
        frame_copy(dst, src, bytes, gpu_src);
        return;
    }
    g_menu_last_show = tsc();
    const bool hdr = menu_hdr_now();
    md_layer ly[4];
    int n = 0;
    bool menu_claimed = false, stats_claimed = false, banner_claimed = false, fm_claimed = false;
    if (g_menu_open)
    {
        const int f = pic_claim(g_mpic);
        menu_claimed = true;
        if (f >= 0 && g_mpic.hdr[f] == hdr)
            ly[n++] = md_layer{MD_TX0, MD_TY0, MD_TW, MD_TH, g_mpic.col[f], g_mpic.alpha[f], hdr};
    }
    const bool stats_on = menu_ovl_on();
    if (stats_on)
    {
        const int f = pic_claim(g_spic);
        stats_claimed = true;
        if (f >= 0 && g_spic.hdr[f] == hdr)
            ly[n++] = md_layer{MS_TX0, MS_TY0, MS_TW, MS_TH, g_spic.col[f], g_spic.alpha[f], hdr};
    }
    if (menu_note_on()) /* the banner: top right (the stats overlay keeps the top left) */
    {
        const int f = pic_claim(g_bpic);
        banner_claimed = true;
        if (f >= 0 && g_bpic.hdr[f] == hdr)
            ly[n++] = md_layer{MS_BTX0, MS_TY0, MS_TW, MS_TH, g_bpic.col[f], g_bpic.alpha[f], hdr};
    }
    if (fm_shown()) /* the FM radio mod's picture: last, so ours stay on top where they meet */
    {
        const int f = pic_claim(g_fpic);
        fm_claimed = true;
        if (f >= 0 && g_fpic.hdr[f] == hdr)
            ly[n++] = md_layer{g_fm_geo[f][0], g_fm_geo[f][1], g_fm_geo[f][2], g_fm_geo[f][3], g_fpic.col[f],
                               g_fpic.alpha[f], hdr};
    }
    if (!n)
        frame_copy(dst, src, bytes, gpu_src); /* nothing to blend (yet): the next frame has it */
    else
    {
        /* split over the copy pool by tiles; each part drops its own source lines first (as frame_copy) */
        struct mc
        {
            void *dst;
            const void *src;
            size_t bytes;
            bool gpu_src;
            const md_layer *ly;
            int n;
        } c = {dst, src, bytes, gpu_src, ly, n};
        const uint64_t t0 = tsc();
        cp_run(
            [](void *ctx, size_t a, size_t b) {
                const mc &m = *(const mc *)ctx;
                if (m.gpu_src)
                    cp_flush(m.src, a * 65536u, b >= m.bytes / 65536u ? m.bytes : b * 65536u);
                md_copy_tiles(m.dst, m.src, m.bytes, m.ly, m.n, a, b);
            },
            &c, bytes / 65536u);
        g_ntcopy_ns += TSC_NS(t0, tsc());
        g_copies++;
        g_mblends++;
    }
    if (menu_claimed)
        pic_release(g_mpic);
    if (stats_claimed)
        pic_release(g_spic);
    if (banner_claimed)
        pic_release(g_bpic);
    if (fm_claimed)
        pic_release(g_fpic);
}

/* the present thread, every shown frame: real and generated fps, once a second (while the menu, the overlay or the
 * banner shows them) */
static void menu_status(uint64_t real_flips, uint64_t gen_shown)
{
    if (!g_menu_open && !menu_ovl_on() && !menu_note_on()) /* the banner needs them too: "FRAME GEN ON" waits for them */
    {
        g_mstat_t = 0;
        g_mstat_real = g_mstat_gen = -1;
        return;
    }
    const uint64_t now = tsc();
    if (!g_mstat_t)
    {
        g_mstat_t = now, g_mstat_real0 = real_flips, g_mstat_gen0 = gen_shown;
        return;
    }
    const uint64_t ns = TSC_NS(g_mstat_t, now);
    if (ns > 3000000000ull) /* not called for a while (Mode OFF's direct flips, #186; a pause): start a new second */
    {
        g_mstat_t = now, g_mstat_real0 = real_flips, g_mstat_gen0 = gen_shown;
        return;
    }
    if (ns < 1000000000ull)
        return;
    const double s = (double)ns / 1e9;
    g_mstat_real = (int)((double)(real_flips - g_mstat_real0) / s + 0.5);
    g_mstat_gen = (int)((double)(gen_shown - g_mstat_gen0) / s + 0.5);
    g_mstat_seq++;
    g_mstat_t = now, g_mstat_real0 = real_flips, g_mstat_gen0 = gen_shown;
}

/* the worker thread, once: hook the pad (the .got is RELRO: lifted for the store, as for SetFlip), start the menu
 * thread */
alignas(0x4000) static uint8_t g_menu_stack[256u * 1024u];
static bool g_menu_facts_hdr = false, g_menu_facts_120 = false;
static void menu_install(void)
{
    const int64_t dms = sceKernelGetDirectMemorySize();
    g_menu_dms_mib = dms >> 20;
    g_menu_model = dms < (INT64_C(8) << 30) ? 0 : dms < (INT64_C(13056) << 20) ? 1 : 2; /* as native/one/patches.inc */
    g_mp_nb = g_mp_n = g_menu_model == 2 ? 4 : 3; /* TEST 5K: QUALITY on a Pro only (the players' presets follow) */
#if G6_MVVIEW
    ul_start_native(); /* upscale_live.inc: the Upscaling rows start native each launch unless Keep after restart (before they are read) */
#endif
    /* the Pro's TAA mode: live control of the game's TAA and the 720p render go on by themselves - the mode is made for
     * that size (about PSSR 35%'s cost; at the launch size it does not hold 40), and it took three steps on two pages.
     * One change from the launch size, which is the clean one. The Render resolution row changes it from there. */
    g_taa_launched = g_menu_model == 2 && flag_on("patch-ps5-preset-taa");
    g_p50_launched = g_menu_model == 2 && !g_taa_launched && flag_on("patch-pssr-50");
    g_pnat_launched = g_menu_model == 2 && !g_taa_launched && !g_p50_launched && flag_on("patch-pssr-35-off");
#if G6_MVVIEW
    if (g_taa_launched && sw_on(UL_FLAG_KEEP))
    {
        /* Keep after restart: the render (and output) picked last time stay - only GAME TAA is the mode's own */
        sw_set(UL_FLAG_TAA, true);
        flog("/data/ps5-fg/logs/ps5-worker.txt", "menu: the Pro's TAA mode - GAME TAA switched on; render %s kept (Keep "
                                                       "after restart)\n",
             sw_on(UL_FLAG_720) ? "720p" : sw_on(UL_FLAG_1080) ? "1080p" : "as launched");
    }
    else if (g_taa_launched)
    {
        sw_set(UL_FLAG_TAA, true);
        sw_set(UL_FLAG_720, true);
        flog("/data/ps5-fg/logs/ps5-worker.txt", "menu: the Pro's TAA mode - GAME TAA and the 720p render switched on\n");
    }
#endif
    menu_read_switches();
    g_menu_facts_hdr = menu_hdr_now(), g_menu_facts_120 = menu_screen_120();
    /* a new install (2026-12-03): the payload found no settings on this console and asks for the AUTO preset - what
     * this menu recommends for this console and screen (a Pro on a 120 Hz screen: 40 -> 120) - once
     * (native/one/profiles.inc). Applied as if picked on the Preset row; the request is removed. */
    if (flag_on("preset-auto"))
    {
        mp_apply(0);
        menu_write_switches();
        flag_set("preset-auto", false);
        flog("/data/ps5-fg/logs/ps5-worker.txt", "menu: a new install - the AUTO preset applied (mode %d, generator %d)\n",
             g_ival[IT_MODE], g_ival[IT_GEN]);
    }
    mpad_lock();
    menu_refresh();
    mpad_unlock();
    flog("/data/ps5-fg/logs/ps5-worker.txt", "menu: presets for a %s (direct memory %lld MiB), 120 Hz screen %s - shows %s\n",
         g_menu_model == 2 ? "PS5 Pro" : g_menu_model == 1 ? "base PS5" : "console not known",
         (long long)g_menu_dms_mib, g_hz_offered > 0 ? "yes" : g_hz_offered == 0 ? "no" : "not asked yet",
         g_ival[IT_PRESET] < g_mp_n ? g_mp[g_ival[IT_PRESET]].name : "CUSTOM / STOCK");
    md_init_tiling();
    g_menu_install_t = tsc();
    const uint64_t cur = *(volatile uint64_t *)(uintptr_t)MENU_PAD_GOT;
    if (!cur || (cur >= GAME_BASE && cur < GAME_BASE + 0xe7c8000ull))
    {
        g_menu_hook_rc = 1; /* not a library address: leave it */
    }
    else
    {
        g_menu_orig_pad = cur;
        const uint64_t page = MENU_PAD_GOT & ~0x3fffull;
        if (mprotect((void *)(uintptr_t)page, 0x4000, 0x3) != 0)
            g_menu_hook_rc = 2;
        else
        {
            *(volatile uint64_t *)(uintptr_t)MENU_PAD_GOT = (uint64_t)(uintptr_t)&menu_pad_hook;
            mprotect((void *)(uintptr_t)page, 0x4000, 0x1);
            g_menu_hook_rc = 0;
        }
    }
    if (g_menu_hook_rc == 0)
    {
        pthread_attr_t attr;
        pthread_t th = {};
        if (pthread_attr_init(&attr) == 0)
        {
            if (pthread_attr_setstack(&attr, g_menu_stack, sizeof(g_menu_stack)) == 0)
                g_mthread_rc = pthread_create(&th, &attr, menu_thread, nullptr);
            pthread_attr_destroy(&attr);
        }
    }
    flog("/data/ps5-fg/logs/ps5-worker.txt",
         "menu: %s (scePadReadState %#llx, menu thread %d) - hold L1 + R1 and click the touchpad to open it\n",
         g_menu_hook_rc == 0   ? "ready"
         : g_menu_hook_rc == 1 ? "NOT hooked: the pad slot is not a library address"
                               : "NOT hooked: the .got page could not be lifted",
         (unsigned long long)g_menu_orig_pad, g_mthread_rc);
}

/* the worker (poll_live_switches, twice a second): write changed values to the switches; log opening / closing */
static void menu_poll(void)
{
    const bool open = g_menu_open;
    if (!g_menu_pad_logged && g_menu_install_t && TSC_NS(g_menu_install_t, tsc()) > 20000000000ull)
    {
        g_menu_pad_logged = true; /* one line after 20 s: is the game reading the pad through us? */
        flog("/data/ps5-fg/logs/ps5-worker.txt", "menu: %llu pad reads in the first 20 s\n", (unsigned long long)g_menu_pad_calls);
    }
    if (open != g_menu_was_open)
    {
        g_menu_was_open = open;
        char pads[160] = "";
        for (int i = 0, n = 0; i < g_mnpads && n < (int)sizeof(pads) - 40; i++)
            n += snprintf(pads + n, sizeof(pads) - (size_t)n, " %#x:%llu", (unsigned)g_mpads[i].handle,
                          (unsigned long long)g_mpads[i].reads);
        flog("/data/ps5-fg/logs/ps5-worker.txt",
             "menu: %s (opens %llu, pad reads %llu, masked %llu, pictures %llu, frames %llu; handle:reads%s)\n",
             open ? "opened" : "closed", (unsigned long long)g_menu_opens, (unsigned long long)g_menu_pad_calls,
             (unsigned long long)g_menu_masked, (unsigned long long)g_mrenders, (unsigned long long)g_mblends, pads);
        /* TEST 5S: opened - the rows from the switches as they are now. Before, the menu kept what it read at launch,
         * and its next save put that back over a switch changed from outside it (2026-12-07: FSR3 set over FTP, then a
         * Sharpness change in the menu - its save wrote generator MOTION and turned FSR3 off). Under the pad hook's
         * lock, and not while a press is still on its way to the switches (that one wins, as before). */
        if (open)
        {
            mpad_lock();
            if (g_menu_values == g_menu_values_applied && g_menu_style_req == g_menu_style_done)
            {
                menu_read_values();
                menu_refresh();
            }
            mpad_unlock();
        }
    }
    /* 120 Hz output switched on from the menu: the call at once, the refresh measured again 2 s later (the generated
     * frames per real one follow it). Back to AUTO: the output stays as it is until the next launch. */
    if (g_hz_handle >= 0 && (int)menu_hz_wanted() != g_hz_applied)
    {
        g_hz_applied = menu_hz_wanted() ? 1 : 0;
        if (g_hz_applied && menu_hz_apply(g_hz_handle, true, "menu"))
            g_hz_remeasure_t = tsc() + NS_TO_TSC(2000000000ull);
        else if (!g_hz_applied)
            flog("/data/ps5-fg/logs/ps5-worker.txt", "120 Hz output: AUTO - the output stays as it is until the next launch\n");
    }
    if (g_hz_remeasure_t && tsc() >= g_hz_remeasure_t)
    {
        /* only when the output had not switched yet: a measurement taken while the game runs is noisy (2026-11-30:
         * 121.01 Hz on a 119.92 Hz screen -> a 40.34 fps limiter against a 39.97 fps cadence = recurring stutter) */
        g_hz_remeasure_t = 0;
        const double hz = g_vblank_ticks ? (double)g_tsc_hz / (double)g_vblank_ticks : 0.0;
        if (hz < 100.0)
            measure_refresh(g_hz_handle); /* logs "refresh: ..." */
        else
            flog("/data/ps5-fg/logs/ps5-worker.txt", "refresh: already %.2f Hz - kept, not measured again\n", hz);
    }
    /* the presets follow the output (HDR on / off, the screen's 120 Hz found), and a preset saved; the Render
     * resolution row appears once its hook is in (the upscaler is hooked after the worker started) */
    const bool hdr = menu_hdr_now(), s120 = menu_screen_120();
    const uint32_t save = g_mp_save_req;
    static int render_top_seen = -1, upscaler_seen = -1, state_seen = 0, out_seen = -2;
    static uint32_t sizes_seen = 0;
    const int render_top = menu_render_top(), upscaler = menu_upscaler_now(), state = menu_ups_state();
    const int out = menu_out_now() + (menu_out_live() ? 8 : 0); /* the live output, as it switches */
    const uint32_t sizes = menu_ups_sizes_key(); /* the render / output running now (the rows' "Now:" help) */
    const bool render_row = render_top != render_top_seen || upscaler != upscaler_seen || state != state_seen ||
                            out != out_seen || sizes != sizes_seen;
    if (render_row) /* only drawn again: the values come from the picks (never from the switches, which a press made
                     * just now may not have reached yet) */
        render_top_seen = render_top, upscaler_seen = upscaler, state_seen = state, out_seen = out, sizes_seen = sizes;
    if (render_row || hdr != g_menu_facts_hdr || s120 != g_menu_facts_120 || save != g_mp_save_done)
    {
        if (save != g_mp_save_done)
            g_mp_save_done = save, mp_save();
        g_menu_facts_hdr = hdr, g_menu_facts_120 = s120;
        mpad_lock();
        menu_refresh();
        mpad_unlock();
    }
    const uint32_t sreq = g_menu_style_req;
    if (sreq != g_menu_style_done)
    {
        g_menu_style_done = sreq;
        menu_write_style();
        const int st = g_menu_style;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "menu: style %s\n", MD_THEME_NAMES[st >= 0 && st < MD_THEMES ? st : 0]);
    }
    const uint32_t v = g_menu_values;
    if (v == g_menu_values_applied)
        return;
    g_menu_values_applied = v;
    menu_write_switches();
    const int pr = g_ival[IT_PRESET];
    flog("/data/ps5-fg/logs/ps5-worker.txt",
         "menu: switches written (preset %s | mode %d generator %d sharpness %d color %d | hud %d uimask %d scenes %d "
         "guard %d flow %d lsfghdr %d antilag %d timing %s graph %d | pro graphics %d | overlay %d noblur %d skipintro %d weather %d wstory %d fov %d "
         "resolution %d lightgfx %d | upscaler %d output %d render %d | your XML patches on %d of %d)\n",
         pr >= 0 && pr < g_mp_n ? g_mp[pr].name : "CUSTOM / STOCK", g_ival[IT_MODE], g_ival[IT_GEN], g_ival[IT_RCAS],
         g_ival[IT_COLOR], g_ival[IT_HUD], g_ival[IT_UIMASK], g_ival[IT_SCENE], g_ival[IT_GUARD], g_ival[IT_FLOW],
         g_ival[IT_LSFGHDR], g_ival[IT_ANTILAG], g_ival[IT_TIMING] ? "late" : "early", g_ival[IT_GRAPH], g_ival[IT_PROGFX], g_ival[IT_OVERLAY], g_ival[IT_BLUR],
         g_ival[IT_SKIPINTRO], g_ival[IT_WEATHER], g_ival[IT_WSTORY], g_ival[IT_FOV], g_ival[IT_RES], g_ival[IT_LIGHTGFX],
         g_ival[IT_UPSCALER], g_out_pick, g_render_size, mx_count_on(), g_mx_n);
}
