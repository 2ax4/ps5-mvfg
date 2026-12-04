/* upscale_live.inc (included by mvview.inc) - the render resolution and the output (1440p / 4K), changed while the
 * game runs, through the game's own device reset (2026-12, AI-assisted). The game's TAA upscales the lower render to
 * the output. The game always launches as shipped (render and post chain 2560x1440); no game code is patched.
 *
 * What the game does (offline, from the game's code; addresses at the usual base):
 *  - The size setup 0x64fe0a0 -> 0x2afc120 -> the fallback upscaler's slot 10 (0x62eadc0: the scales +0x90 render and
 *    +0x94 post chain, 2/3 and 2/3 as shipped), slot 11 -> 0xd6fabb0 (render size), slot 12 -> 0xd6ff360 (post-chain
 *    size). It runs at boot and from the listener 0x64fe220 of the game's DEVICE-RESET table.
 *  - That table is fired only by 0x852fa50 on the game's render thread, at a safe point of its own, when the byte
 *    0xe3bdd40 (reset pending) is 1: it waits for the GPU, takes its lock, needs its use count at 0, sets 0xe3bdd41
 *    while the listeners run, then clears both bytes. Not possible right now: it tries again the next frame.
 *  - The game sets 0xe3bdd40 = 1 itself (only when 0xe38418c == 1, the renderer is up) from its settings path, e.g.
 *    when HDR changes. The listeners re-run the size setup, re-initialise the upscaler from the new sizes (TAA, or its
 *    upscaling TAA when render != output; the jitter phases; its images) and re-create the render-size targets.
 *  - Slot 10 also runs on every size QUERY: ~120 places call 0x2afc120 through the pointer 0xb3d2150 with their
 *    outputs in locals (~22 calls a second), not only the size setup.
 *
 * What this file does:
 *  0. The Upscaler switch (/data/ps5-fg/switches/upscaler-taa, the menu's Upscaling > Upscaler): without it (OFF, the default)
 *     the slot-10 hook is not in the game and the game's upscaler runs exactly as shipped; bring-up only checks that
 *     it could go in. Every launch starts native, as main (ul_start_native: the four switches below are cleared, so
 *     nothing is remembered across launches); GAME TAA then puts the hook in live, until the game closes. OFF live: first back to the launch render and output through
 *     the game's reset (when a lower one runs), then the game's own slot-10 pointer back. A reset that does not take the
 *     launch render: tried again (3 at once, then one every 5 s for a minute); after that the hook stays in, passing
 *     the render the images were made with, until a later reset of the game's own takes the launch render (then the
 *     hook goes out) or the next launch.
 *  1. Slot 10 hooked in the vtable (the same RELRO write as mvview's slot 13), only on the fallback upscaler: the
 *     original runs first, then the APPLIED mode, if any, lowers the render scale +0x90 and, for 4K output, sets the
 *     post-chain scale +0x94 = 1.0 (3840x2160; the game stores 2/3 = 2560x1440). Never a render scale above the one
 *     the game launched with: targets made once at boot are that size. Every post-chain-size target is either re-made
 *     by a reset listener (0x64b0940: the upscaler, 0x3fcfed0, the 1/8-size pair 0x38691a0; 0x64fdeb0 -> 0x4236b30;
 *     0x645c840 -> 0x386a0e0) or re-made when its size differs (0x62c5200, 0x62c5990, 0x62e6c60).
 *  2. The mode from the menu's switches (/data/ps5-fg/switches/render-1080, /data/ps5-fg/switches/render-720; neither: as launched;
 *     /data/ps5-fg/switches/output-4k: 4K output, with GAME TAA only):
 *       1080 = render 1/2 (1920x1080 at the 3840-wide display), 720 = render 1/3 (1280x720). At 4K output the
 *       render is 1080 or 720 (1440 into 4K is not offered).
 *     A new mode becomes the applied one only inside the game's reset (0xe3bdd41 == 1): queries before that keep the
 *     sizes the current images were made with, and inside the reset the size setup, the upscaler and the re-created
 *     targets all see the new mode together.
 *  3. When the wanted mode differs from the applied one (a menu change), the
 *     worker sets 0xe3bdd40 = 1 - exactly what the game's own setter 0x852f9a0 does - only when the renderer is up, no
 *     reset is pending or running and the fallback upscaler is the active one. The game's render thread does the rest.
 *     For one mode: 3 requests one after another, then one every 5 s, 15 in all (a reset that ran without calling slot
 *     10 inside it did not take the mode: the log says so). The menu shows the sizes running now and "switching"
 *     while a mode waits (ul_menu_state).
 *  4. The apply hook (mvview.inc) compares the upscaler's sizes +0x44..+0x50 before each call: a change is a camera
 *     cut for frame generation (no frame generated across it), and the worker logs the sizes. */

#define UL_SLOT10 (MV_VT_FALLBACK + 10ull * 8ull)
#define UL_SLOT10_ORIG (GAME_BASE + 0x62eadc0ull)
#define UL_RESET_PENDING (GAME_BASE + 0xe3bdd40ull) /* byte: the game's device-reset request */
#define UL_IN_RESET (GAME_BASE + 0xe3bdd41ull)      /* byte: 1 while 0x852fa50 runs a reset */
#define UL_RENDERER_UP (GAME_BASE + 0xe38418cull)   /* byte: the game requests a reset only when this is 1 */
#define UL_KIND_NOW (GAME_BASE + 0xb3d2158ull)      /* the active upscaler's kind (6 = the fallback) */
#define UL_G_RENDER (GAME_BASE + 0xd6fabb0ull)      /* render w, h */
#define UL_G_POST (GAME_BASE + 0xd6ff360ull)        /* post-chain (upscaler output) w, h */
#define UL_FLAG_TAA "/data/ps5-fg/switches/upscaler-taa" /* the Upscaler row: GAME TAA (none: OFF) */
#define UL_FLAG_1080 "/data/ps5-fg/switches/render-1080"
#define UL_FLAG_720 "/data/ps5-fg/switches/render-720"
/* 4K output with GAME TAA, switched through the game's reset like the render (point 1 above) */
#define UL_FLAG_OUT4K "/data/ps5-fg/switches/output-4k"
#define UL_FLAG_KEEP "/data/ps5-fg/switches/upscale-keep" /* the menu's Keep after restart: no ul_start_native clearing */
#define UL_POST_1440 0x3f2aaaabu /* 2/3: the game's own post-chain scale */
#define UL_POST_4K 0x3f800000u   /* 1.0 */
#define UL_LOG "/data/ps5-fg/logs/ps5-worker.txt"
#define UL_MAX_TRIES 3   /* requests for one mode, one after another */
#define UL_SLOW_TRIES 12 /* then one every UL_SLOW_NS (a minute), before giving up */
#define UL_SLOW_NS 5000000000ull

enum
{
    UL_KEEP = 0, /* as the game launched */
    UL_1080 = 1,
    UL_720 = 2
};
/* a mode: the render (bits 0-3, UL_KEEP / UL_1080 / UL_720) | UL_OUT4K (4K output). At 4K the render is at
 * most 1080 (UL_KEEP there means 1080): 1440 into 4K was never run (memory) and is not offered. */
#define UL_OUT4K 0x10u
static const char *const UL_NAMES[6] = {"as launched",        "1080 (render 1/2)",        "720 (render 1/3)",
                                        "4K output, 1080 in", "4K output, 1080 (render 1/2)", "4K output, 720 (render 1/3)"};
static inline const char *ul_name(uint32_t m)
{
    const uint32_t r = m & 0xfu;
    return r < 3u ? UL_NAMES[r + ((m & UL_OUT4K) ? 3u : 0u)] : "?";
}
static const uint32_t UL_RENDER_BITS[3] = {0, 0x3f000000u, 0x3eaaaaabu}; /* 1/2, 1/3 */

static volatile bool g_ul_ready = false; /* checked at bring-up: the hook can go in (the fallback upscaler, sane scales) */
static volatile bool g_ul_on = false;    /* the slot-10 hook is in */
static volatile bool g_ul_stuck = false; /* OFF picked, the launch render did not come back: in until the next launch */
static bool g_ul_removing = false;       /* OFF picked: back to the launch render, then the hook out */
static uint32_t g_ul_boot_s90 = 0;     /* +0x90 when the hook went in (positive floats compare as their bits) */
static uint32_t g_ul_boot_rh = 0;      /* the render height then (+0x48): the menu offers it and below */
static uint32_t g_ul_boot_s94 = 0;     /* +0x94 then: the live 4K output needs the game's own 2/3 */
static volatile bool g_ul_out_ok = false; /* the Output row can switch (the game launched at its own 1440p) */
static uint64_t g_ul_orig10 = 0;
static volatile uint32_t g_ul_mode = UL_KEEP;    /* wanted: the worker writes, the hook reads */
static volatile uint32_t g_ul_applied = UL_KEEP; /* the mode the current images were made with (latched in a reset) */
static volatile uint64_t g_ul_s10_calls = 0;       /* slot 10 calls since the hook went in (queries + size setups) */
static volatile uint64_t g_ul_s10_reset_calls = 0; /* of those, calls while the game's reset runs */
static uint64_t g_ul_req_s10 = 0; /* g_ul_s10_reset_calls when the last reset was requested */
static volatile uint64_t g_ul_latches = 0;         /* new modes taken over inside a reset */
static volatile uint32_t g_ul_s10_last[3] = {};    /* the last call in a reset: mode, +0x90 bits, +0x94 bits */
static uint64_t g_ul_resets_req = 0, g_ul_req_tsc = 0;
static bool g_ul_req_open = false;
static volatile int g_ul_tries = 0; /* requests for the wanted mode (the menu reads it: ul_menu_state) */
static uint64_t g_ul_next_try = 0;   /* tsc: the next slow request */
static volatile uint64_t g_ul_size_cuts = 0;

/* written by the apply hook (render thread) when the sizes change, read by the worker (a sequence lock) */
struct ul_sizes
{
    uint32_t rw, rh, pw, ph; /* +0x44/+0x48, +0x4c/+0x50 */
    uint32_t tw, th;         /* returned[+0]'s descriptor */
    uint32_t s90, s94;       /* the scales */
    uint64_t call;           /* apply call number */
};
static volatile uint64_t g_ul_seq = 0, g_ul_changes = 0;
static ul_sizes g_ul_cur = {};
static uint32_t g_ul_seen[4] = {}; /* +0x44..+0x50 as last seen by the hook */
static uint32_t g_ul_ret_seen[2] = {};
static uint64_t g_ul_logged = 0;

static inline uint32_t ul_ld32(uint64_t p, uint64_t off)
{
    return mv_plausible(p) ? *(const volatile uint32_t *)(uintptr_t)(p + off) : 0u;
}

/* in place of slot 10 (void f(this); the original takes no other argument and returns nothing) */
/* game resets that have run: the game remakes its images in one, so the UI layer the masks read may have moved */
static volatile uint32_t g_ul_resets_done = 0;

static void ul_slot10_hook(uint64_t self)
{
    ((void (*)(uint64_t))g_ul_orig10)(self);
    const bool in_reset = *(volatile uint8_t *)(uintptr_t)UL_IN_RESET == 1;
    if (in_reset)
    {
        const uint32_t want = __atomic_load_n(&g_ul_mode, __ATOMIC_ACQUIRE);
        if (want != g_ul_applied)
        {
            g_ul_applied = want;
            __atomic_add_fetch(&g_ul_latches, 1u, __ATOMIC_RELEASE);
        }
    }
    const uint32_t m = g_ul_applied;
    const bool out4k = (m & UL_OUT4K) != 0 && g_ul_out_ok;
    uint32_t r = m & 0xfu;
    if (out4k && r == UL_KEEP)
        r = UL_1080; /* 4K: at most 1080 in */
    if (r != UL_KEEP && r <= UL_720 && mv_plausible(self) && UL_RENDER_BITS[r] <= g_ul_boot_s90)
        *(volatile uint32_t *)(uintptr_t)(self + 0x90) = UL_RENDER_BITS[r];
    if (out4k && mv_plausible(self)) /* the original stored the game's own 2/3: the post chain at the display's 3840 */
        *(volatile uint32_t *)(uintptr_t)(self + 0x94) = UL_POST_4K;
    if (in_reset)
    {
        g_ul_s10_last[0] = m;
        g_ul_s10_last[1] = ul_ld32(self, 0x90);
        g_ul_s10_last[2] = ul_ld32(self, 0x94);
        __atomic_add_fetch(&g_ul_s10_reset_calls, 1u, __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&g_ul_s10_calls, 1u, __ATOMIC_RELEASE);
}

/* the apply hook, before the original call: true when the render / post size changed since the last frame (a reset
 * re-created the images) - not on the first frame seen */
static bool ul_apply_before(uint64_t b)
{
    if (!g_ul_ready || b != MV_OBJ_FALLBACK || !mv_plausible(b))
        return false;
    const uint32_t s[4] = {ul_ld32(b, 0x44), ul_ld32(b, 0x48), ul_ld32(b, 0x4c), ul_ld32(b, 0x50)};
    if (s[0] == g_ul_seen[0] && s[1] == g_ul_seen[1] && s[2] == g_ul_seen[2] && s[3] == g_ul_seen[3])
        return false;
    const bool resized = (g_ul_seen[0] | g_ul_seen[2]) != 0;
    memcpy(g_ul_seen, s, sizeof(s));
    g_ul_ret_seen[0] = g_ul_ret_seen[1] = ~0u; /* publish after the call, with the returned size */
    g_ul_size_cuts += resized;
    return resized;
}

/* after the original call: publish when the sizes or the returned image's size changed */
static void ul_apply_after(uint64_t a, uint64_t b)
{
    if (!g_ul_ready || b != MV_OBJ_FALLBACK || !mv_plausible(a) || !mv_plausible(b))
        return;
    const uint64_t obj = *(const volatile uint64_t *)(uintptr_t)a; /* returned[+0] */
    const uint64_t desc = mv_ld(mv_ld(mv_ld(obj, 8), 0x28), 0x18);
    uint32_t tw = 0, th = 0;
    if (mv_plausible(desc))
    {
        const uint64_t w0 = mv_ld(desc, 0), w1 = mv_ld(desc, 8);
        mv_desc_size((uint32_t)(w0 >> 32), (uint32_t)w1, &tw, &th);
    }
    if (tw == g_ul_ret_seen[0] && th == g_ul_ret_seen[1])
        return;
    g_ul_ret_seen[0] = tw;
    g_ul_ret_seen[1] = th;
    const uint64_t q = g_ul_seq;
    __atomic_store_n(&g_ul_seq, q + 1, __ATOMIC_RELEASE);
    g_ul_cur.rw = g_ul_seen[0];
    g_ul_cur.rh = g_ul_seen[1];
    g_ul_cur.pw = g_ul_seen[2];
    g_ul_cur.ph = g_ul_seen[3];
    g_ul_cur.tw = tw;
    g_ul_cur.th = th;
    g_ul_cur.s90 = ul_ld32(b, 0x90);
    g_ul_cur.s94 = ul_ld32(b, 0x94);
    g_ul_cur.call = g_mv_calls;
    __atomic_store_n(&g_ul_seq, q + 2, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_ul_changes, 1u, __ATOMIC_RELEASE);
}

/* the wanted mode from the switches (the worker's switch cache) */
static uint32_t ul_switch_mode(void)
{
    uint32_t r = sw_on(UL_FLAG_720) ? UL_720 : sw_on(UL_FLAG_1080) ? UL_1080 : UL_KEEP;
    const bool out4k = g_ul_out_ok && sw_on(UL_FLAG_OUT4K);
    if (out4k && r == UL_KEEP)
        r = UL_1080; /* 4K: 1080 in either way - one mode for the same images (no reset for nothing) */
    return r | (out4k ? UL_OUT4K : 0u);
}

/* slot 10 <- ptr, over the pointer expected there (the RELRO page lifted for the store); false: not written */
static bool ul_vt_write(uint64_t expect, uint64_t ptr)
{
    if (*(volatile uint64_t *)(uintptr_t)UL_SLOT10 != expect)
    {
        flog(UL_LOG, "upscale: slot 10 holds %#llx, not %#llx: left as it is\n",
             (unsigned long long)*(volatile uint64_t *)(uintptr_t)UL_SLOT10, (unsigned long long)expect);
        return false;
    }
    const uint64_t page = UL_SLOT10 & ~0x3fffull;
    if (mprotect((void *)(uintptr_t)page, 0x4000, 0x3) != 0)
    {
        flog(UL_LOG, "upscale: mprotect refused the vtable page: slot 10 left as it is\n");
        return false;
    }
    *(volatile uint64_t *)(uintptr_t)UL_SLOT10 = ptr;
    const int back = mprotect((void *)(uintptr_t)page, 0x4000, 0x1);
    if (back != 0)
        flog(UL_LOG, "upscale: the vtable page back to read-only: rc %d\n", back);
    return true;
}

/* GAME TAA: the hook in, the mode from the switches (the images were made with the launch render: g_ul_applied is
 * UL_KEEP whenever the hook is out) */
static void ul_hook_in(const char *why)
{
    if (!ul_vt_write(g_ul_orig10, (uint64_t)(uintptr_t)&ul_slot10_hook))
        return;
    g_ul_tries = 0;
    __atomic_store_n(&g_ul_on, true, __ATOMIC_RELEASE);
    const uint64_t up = MV_OBJ_FALLBACK;
    flog(UL_LOG,
         "upscale: Upscaler GAME TAA (%s): slot 10 hooked. Scales %#x / %#x, render %ux%u, post %ux%u (globals %ux%u / "
         "%ux%u); reset byte %u, in reset %u, renderer up %u\n",
         why, ul_ld32(up, 0x90), ul_ld32(up, 0x94), ul_ld32(up, 0x44), ul_ld32(up, 0x48), ul_ld32(up, 0x4c),
         ul_ld32(up, 0x50), *(volatile uint32_t *)(uintptr_t)UL_G_RENDER,
         *(volatile uint32_t *)(uintptr_t)(UL_G_RENDER + 4), *(volatile uint32_t *)(uintptr_t)UL_G_POST,
         *(volatile uint32_t *)(uintptr_t)(UL_G_POST + 4), *(volatile uint8_t *)(uintptr_t)UL_RESET_PENDING,
         *(volatile uint8_t *)(uintptr_t)UL_IN_RESET, *(volatile uint8_t *)(uintptr_t)UL_RENDERER_UP);
}

/* OFF, once the images are at the launch render again: the game's own pointer back. A call already inside the hook
 * finishes there (the module stays loaded); with the launch render applied the hook only passes through anyway. */
static void ul_hook_out(void)
{
    if (!ul_vt_write((uint64_t)(uintptr_t)&ul_slot10_hook, g_ul_orig10))
    {
        g_ul_removing = false;
        __atomic_store_n(&g_ul_stuck, true, __ATOMIC_RELEASE);
        flog(UL_LOG, "upscale: Upscaler OFF: the hook stays in (passing through) until the next launch\n");
        return;
    }
    __atomic_store_n(&g_ul_on, false, __ATOMIC_RELEASE);
    g_ul_removing = false;
    flog(UL_LOG, "upscale: Upscaler OFF: the game's slot 10 is back (slot-10 calls through the hook %llu, %llu inside "
                 "resets)\n",
         (unsigned long long)__atomic_load_n(&g_ul_s10_calls, __ATOMIC_ACQUIRE),
         (unsigned long long)__atomic_load_n(&g_ul_s10_reset_calls, __ATOMIC_ACQUIRE));
}

/* every launch starts native, as main: Upscaler OFF, output 1440p, the launch render, no hook. The switches are
 * cleared through the switch cache, so the menu shows OFF / 1440P too; the menu's thread (menu_install) and the
 * bring-up (ul_install) both call it, whichever comes first does it */
static void ul_start_native(void)
{
    static int done = 0;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL))
        return;
    if (sw_on(UL_FLAG_KEEP)) /* Keep after restart: the picks stay; ul_poll takes them once the renderer is up */
    {
        flog(UL_LOG, "upscale: Keep after restart ON: Upscaler %s, output %s, render %s from the last session\n",
             sw_on(UL_FLAG_TAA) ? "GAME TAA" : "OFF", sw_on(UL_FLAG_OUT4K) ? "4K" : "1440p",
             sw_on(UL_FLAG_720) ? "720" : sw_on(UL_FLAG_1080) ? "1080" : "as launched");
        return;
    }
    sw_set(UL_FLAG_TAA, false);
    sw_set(UL_FLAG_OUT4K, false);
    sw_set(UL_FLAG_1080, false);
    sw_set(UL_FLAG_720, false);
    flog(UL_LOG, "upscale: starts native each launch (Upscaler OFF, 1440p); Upscaling switches it live\n");
}

/* at bring-up, after mv_install_hook: can the slot-10 hook go in (the fallback upscaler only)? In only with GAME TAA,
 * live (ul_poll) */
static void ul_install(void)
{
    ul_start_native();
    const uint64_t cur = *(volatile uint64_t *)(uintptr_t)UL_SLOT10;
    const uint64_t active = *(volatile uint64_t *)(uintptr_t)MV_ACTIVE_ADDR;
    if (cur != UL_SLOT10_ORIG || active != MV_OBJ_FALLBACK)
    {
        flog(UL_LOG, "upscale: slot 10 holds %#llx (expected %#llx), active upscaler %#llx: no live upscaler - no "
                     "Upscaler switch or render resolution row\n",
             (unsigned long long)cur, (unsigned long long)UL_SLOT10_ORIG, (unsigned long long)active);
        return;
    }
    const uint64_t up = MV_OBJ_FALLBACK;
    const uint32_t s90 = ul_ld32(up, 0x90), rh = ul_ld32(up, 0x48);
    if (s90 < 0x3e000000u || s90 > 0x3f800000u || rh < 360u || rh > 2160u) /* 0.125..1.0, a sane height */
    {
        flog(UL_LOG, "upscale: the upscaler's render scale %#x / height %u look wrong: no live upscaler\n", s90, rh);
        return;
    }
    g_ul_orig10 = cur;
    g_ul_boot_s90 = s90;
    g_ul_boot_rh = rh;
    g_ul_boot_s94 = ul_ld32(up, 0x94);
    /* the 4K output only from the game's own 1440p launch (render and post chain 2/3) */
    __atomic_store_n(&g_ul_out_ok, s90 == UL_POST_1440 && g_ul_boot_s94 == UL_POST_1440, __ATOMIC_RELEASE);
    flog(UL_LOG, "upscale: Output: %s (launch scales %#x / %#x)\n",
         g_ul_out_ok ? "1440P / 4K through the game's reset" : "no - the game did not launch at its own 1440p", s90,
         g_ul_boot_s94);
    __atomic_store_n(&g_ul_ready, true, __ATOMIC_RELEASE);
    flog(UL_LOG, "upscale: Upscaler OFF: slot 10 left as the game's; launched with scales %#x / %#x, render %ux%u, "
                 "post %ux%u\n",
         s90, ul_ld32(up, 0x94), ul_ld32(up, 0x44), rh, ul_ld32(up, 0x4c), ul_ld32(up, 0x50));
}

/* for the menu (any thread): 0 the images are made with the wanted mode (or the hook is out), 1 a mode waits for the
 * game's reset (switching), 2 the resets did not take it (given up; OFF: the hook stays in until a later reset of the
 * game's own or the next launch) */
static int ul_menu_state(void)
{
    if (!__atomic_load_n(&g_ul_ready, __ATOMIC_ACQUIRE) || !__atomic_load_n(&g_ul_on, __ATOMIC_ACQUIRE))
        return 0;
    if (__atomic_load_n(&g_ul_stuck, __ATOMIC_ACQUIRE))
        return 2;
    if (__atomic_load_n(&g_ul_mode, __ATOMIC_ACQUIRE) == g_ul_applied)
        return 0;
    return g_ul_tries > UL_MAX_TRIES + UL_SLOW_TRIES ? 2 : 1;
}

static bool ul_fxo_reset_ok(void); /* the L3+R3 effect's own memory: below */

/* the game's own reset request, when it is safe to ask (say: log a refusal) */
static bool ul_request_reset(const char *why, bool say)
{
    const uint8_t up = *(volatile uint8_t *)(uintptr_t)UL_RENDERER_UP;
    const uint8_t pend = *(volatile uint8_t *)(uintptr_t)UL_RESET_PENDING;
    const uint8_t inr = *(volatile uint8_t *)(uintptr_t)UL_IN_RESET;
    const uint32_t kind = *(volatile uint32_t *)(uintptr_t)UL_KIND_NOW;
    const uint64_t active = *(volatile uint64_t *)(uintptr_t)MV_ACTIVE_ADDR;
    if (up != 1 || pend != 0 || inr != 0 || kind != 6 || active != MV_OBJ_FALLBACK)
    {
        if (say)
            flog(UL_LOG, "upscale: reset not requested yet (%s): renderer up %u, pending %u, in reset %u, kind %u, "
                         "active %#llx - trying again\n",
                 why, up, pend, inr, kind, (unsigned long long)active);
        return false;
    }
    if (!ul_fxo_reset_ok())
        return false; /* the L3+R3 effect's own memory: the game's goes back at a frame's end first (below) */
    g_ul_req_tsc = tsc();
    g_ul_req_s10 = __atomic_load_n(&g_ul_s10_reset_calls, __ATOMIC_ACQUIRE); /* the calls inside it: from here */
    g_ul_req_open = true;
    g_ul_resets_req++;
    *(volatile uint8_t *)(uintptr_t)UL_RESET_PENDING = 1; /* what the game's 0x852f9a0 does */
    flog(UL_LOG, "upscale: game reset requested #%llu (%s; wanted %s, images made with %s; slot-10 calls so far %llu, "
                 "%llu inside resets)\n",
         (unsigned long long)g_ul_resets_req, why, ul_name(g_ul_mode), ul_name(g_ul_applied),
         (unsigned long long)__atomic_load_n(&g_ul_s10_calls, __ATOMIC_ACQUIRE),
         (unsigned long long)__atomic_load_n(&g_ul_s10_reset_calls, __ATOMIC_ACQUIRE));
    return true;
}

/* The heat-haze target after a reset. After some live resets, far detail turned into "wavy glass" (a heat shimmer
 * that does not match the weather) until the next reset. The game's HeatHaze post effect (drawn in 0x3837d00) has
 * three 1/8-size targets, 0xbf0dc78 / 80 / 88. Every reset frees them and makes them again (0x3864d90 -> 0x3868f70)
 * without clearing their memory. Pass 2 reads the second one as its distortion input, and nothing ever writes it. A
 * launch gets zeroed pages. A reset reuses memory that the freed images held, so the distortion field starts as
 * leftover data. On the render thread, once after every reset (the target's object, its memory or the reset count
 * changed), that target is zeroed: only an uncompressed single-level 2D image inside a CPU-writable mapping. Otherwise
 * it is left alone and the worker logs why. */
#define UL_HAZE_IN (GAME_BASE + 0xbf0dc80ull)
#define UL_FLAG_NOHAZEFIX "/data/ps5-fg/switches/nohazefix" /* the heat-haze input left as the game makes it (live) */
#define UL_HAZE_MAX (8ull << 20)
static uint64_t g_ul_hz_gen = 0;         /* render thread: the target last handled */
static volatile bool g_ul_hz_off = false; /* worker -> render thread: UL_FLAG_NOHAZEFIX (no stat on the render thread) */
static volatile uint64_t g_ul_hz_n = 0;  /* targets handled (the worker logs each new one) */
static struct
{
    uint64_t base, bytes, nonzero;
    uint32_t w, h, fmt, sw, why; /* why: 0 = zeroed */
} g_ul_hz;
/* bytes per texel of GFX10 image formats 1-77 (0: not handled) */
static uint32_t ul_hz_bpp(uint32_t f)
{
    return f == 0u ? 0u : f <= 6u ? 1u : f <= 19u ? 2u : f <= 61u ? 4u : f <= 71u ? 8u : (f >= 75u && f <= 77u) ? 16u : 0u;
}
/* level 0 in whole swizzle blocks (256 B / 4 KiB / 64 KiB; a 2D block is 2^ceil(n/2) x 2^floor(n/2) texels,
 * n = log2(block bytes / texel bytes)); 0: linear or a mode not handled */
static uint64_t ul_hz_bytes(uint32_t w, uint32_t h, uint32_t bpp, uint32_t sw)
{
    uint32_t lb = 0;
    if (sw >= 1u && sw <= 3u)
        lb = 8;
    else if ((sw >= 4u && sw <= 7u) || (sw >= 20u && sw <= 23u))
        lb = 12;
    else if ((sw >= 8u && sw <= 11u) || (sw >= 16u && sw <= 19u) || (sw >= 24u && sw <= 27u))
        lb = 16;
    const uint32_t eb = bpp == 1u ? 0u : bpp == 2u ? 1u : bpp == 4u ? 2u : bpp == 8u ? 3u : bpp == 16u ? 4u : 99u;
    if (!lb || eb > lb)
        return 0;
    const uint32_t n = lb - eb, bw = 1u << ((n + 1u) / 2u), bh = 1u << (n / 2u);
    return (uint64_t)((w + bw - 1u) / bw * bw) * (uint64_t)((h + bh - 1u) / bh * bh) * bpp;
}
static void ul_haze_after_reset(void) /* render thread, after the apply */
{
    if (*(const volatile uint8_t *)(uintptr_t)UL_IN_RESET != 0)
        return;
    if (__atomic_load_n(&g_ul_hz_off, __ATOMIC_ACQUIRE)) /* off: nothing written; once removed, a target that changed
                                                          * meanwhile is zeroed at the next frame */
        return;
    const uint64_t obj = *(const volatile uint64_t *)(uintptr_t)UL_HAZE_IN;
    const uint64_t desc = mv_ld(mv_ld(mv_ld(obj, 8), 0x28), 0x18);
    if (!mv_plausible(desc))
        return;
    const uint64_t gen = obj ^ (mv_ld(desc, 0) << 3) ^ (__atomic_load_n(&g_ul_s10_reset_calls, __ATOMIC_ACQUIRE) << 47);
    if (gen == g_ul_hz_gen)
        return;
    g_ul_hz_gen = gen;
    uint32_t t[8];
    for (int i = 0; i < 8; i++)
        t[i] = *(const volatile uint32_t *)(uintptr_t)(desc + 4u * (uint64_t)i);
    const uint64_t base = ((uint64_t)(t[1] & 0xffu) << 32 | t[0]) << 8;
    const uint64_t meta = ((uint64_t)t[7] << 8 | (t[6] >> 24)) << 8;
    uint32_t w = 0, h = 0;
    mv_desc_size(t[1], t[2], &w, &h);
    const uint32_t fmt = (t[1] >> 20) & 0x1ffu, sw = (t[3] >> 20) & 0x1fu;
    const uint64_t bytes = ul_hz_bytes(w, h, ul_hz_bpp(fmt), sw);
    void *ms = nullptr, *me = nullptr;
    uint32_t prot = 0, why = 0;
    uint64_t nonzero = 0;
    if ((t[3] >> 28) != 9u || ((t[3] >> 12) & 0xffu) != 0u || !base || w > 4096u || h > 4096u)
        why = 1; /* not 2D, or base / last level not 0 */
    else if (!bytes)
        why = 2;
    else if (meta || ((t[6] >> 21) & 1u))
        why = 3;
    else if (bytes > UL_HAZE_MAX)
        why = 4;
    else if (!sceKernelQueryMemoryProtection ||
             sceKernelQueryMemoryProtection((void *)(uintptr_t)base, &ms, &me, &prot) != 0 ||
             base < (uint64_t)(uintptr_t)ms || base + bytes > (uint64_t)(uintptr_t)me || (prot & 3u) != 3u)
        why = 5;
    else
    {
        for (uint64_t o = 0; o < bytes; o += 8u)
            nonzero += *(const volatile uint64_t *)(uintptr_t)(base + o) != 0;
        memset((void *)(uintptr_t)base, 0, (size_t)bytes);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    g_ul_hz.base = base;
    g_ul_hz.bytes = bytes;
    g_ul_hz.nonzero = nonzero;
    g_ul_hz.w = w;
    g_ul_hz.h = h;
    g_ul_hz.fmt = fmt;
    g_ul_hz.sw = sw;
    g_ul_hz.why = why;
    __atomic_add_fetch(&g_ul_hz_n, 1u, __ATOMIC_RELEASE);
}
static void ul_haze_log(void) /* worker */
{
    static uint64_t logged = 0;
    const uint64_t n = __atomic_load_n(&g_ul_hz_n, __ATOMIC_ACQUIRE);
    if (n == logged)
        return;
    logged = n;
    static const char *const why[] = {"", "not a single-level 2D image", "format or swizzle not handled",
                                      "compressed", "larger than 8 MiB", "not in a CPU-writable mapping"};
    const uint32_t y = g_ul_hz.why; /* 0-5; the render thread may overwrite the record meanwhile: a log line only */
    if (y == 0u)
        flog(UL_LOG, "upscale: heat-haze input %ux%u (fmt %u sw %u) zeroed, %llu bytes; %llu of %llu qwords were not "
                     "zero\n",
             g_ul_hz.w, g_ul_hz.h, g_ul_hz.fmt, g_ul_hz.sw, (unsigned long long)g_ul_hz.bytes,
             (unsigned long long)g_ul_hz.nonzero, (unsigned long long)(g_ul_hz.bytes / 8u));
    else
        flog(UL_LOG, "upscale: heat-haze input NOT zeroed: %s (base %#llx %ux%u fmt %u sw %u)\n", why[y],
             (unsigned long long)g_ul_hz.base, g_ul_hz.w, g_ul_hz.h, g_ul_hz.fmt, g_ul_hz.sw);
}

/* ---- the L3+R3 effect at a lower render (2026-12-04, HANDOFF items 120-122) ----
 * The full-screen effect L3+R3 starts draws its own scene into a render-size pair (colour RGBA8 + mask 8_8), and its
 * tonemap (then a blur and a composite) samples an OUTPUT-size pair. As launched the two sizes are the same and the
 * picture is right. At a lower render, the game's reset makes a separate output-size pair (2560x1440) that no pass of
 * the frame draws into: the tonemap samples memory that now holds streamed texture pages - the tiles testers called a
 * "zoom". The game keeps both in a global at eboot +0xe7c5590: per image (colour at +0x00, mask at +0x18) the
 * render-size texture object, and 8 bytes on a render-target view of the output-size one (view vtable eboot
 * +0xa398cf8, its texture object at +8). A texture object (vtable eboot +0xa398c50): base address +0x18, height << 16
 * | width +0x38, format and flags +0x3c, its descriptor-heap entry +0x78 (32 bytes, the T#; the heap is the game's
 * 4 MiB one, 32-byte entries). Here, after each reset of ours with the hook in: when the two objects' sizes differ and
 * their formats match, every heap entry byte-identical to the output-size image's (two descriptor sets hold one each)
 * gets the render-size descriptor of its own set (the nearest entry whose words 0-3 are the render-size image's), so
 * the effect samples the scene it drew, as at the launch size (sampling is by UV, so the size does not matter).
 * Checked by hand on the Pro 13.00 first (native/m2r/pokecopy.c copied the four entries live): the effect's picture
 * was right again. */
#define UL_FX_GLOBAL (GAME_BASE + 0xe7c5590ull)
#define UL_VT_TEX (GAME_BASE + 0xa398c50ull)
#define UL_VT_RTV (GAME_BASE + 0xa398cf8ull)
#define UL_FX_SCAN (2ull << 20)     /* the heap searched on each side of the output-size image's own entry */
#define UL_FX_NEAR (256ull * 32ull) /* how far from a copy its set's render-size entry may be */

/* [p, p + n) mapped with at least `need` (1 read, 3 read + write) - the only gate before the game's memory here */
static bool ul_mem_ok(uint64_t p, uint64_t n, uint32_t need)
{
    if (!sceKernelQueryMemoryProtection || p < 0x10000ull || p >= 0x0000800000000000ull || !n)
        return false;
    void *s = nullptr, *e = nullptr;
    uint32_t pr = 0;
    if (sceKernelQueryMemoryProtection((void *)(uintptr_t)p, &s, &e, &pr) != 0)
        return false;
    return (pr & need) == need && (uint64_t)(uintptr_t)s <= p && p + n <= (uint64_t)(uintptr_t)e;
}
static inline uint64_t ul_q(uint64_t p) { return *(const volatile uint64_t *)(uintptr_t)p; }

/* a texture object's heap entry, checked (its T#'s word 0 is the object's base >> 8, or alt's: an entry re-pointed
 * here before); 0 if anything is off */
static uint64_t ul_tex_entry(uint64_t t, uint64_t alt)
{
    if (!t || (t & 7) || !ul_mem_ok(t, 0x80, 1) || ul_q(t) != UL_VT_TEX)
        return 0;
    const uint64_t e = ul_q(t + 0x78), base = ul_q(t + 0x18);
    if (!e || (e & 0x1f) || !base || (base & 0xff) || !ul_mem_ok(e, 32, 3))
        return 0;
    const uint32_t w0 = *(const volatile uint32_t *)(uintptr_t)e;
    return w0 == (uint32_t)(base >> 8) || (alt && w0 == (uint32_t)(alt >> 8)) ? e : 0;
}

static uint32_t g_ul_fx_fixed = 0;  /* heap entries re-pointed this launch */
static uint32_t g_ul_fx_said = ~0u; /* the reset count the "not found" line was written for */
/* The effect's images are made when it starts (the global's texture objects are 0 while it is off), with their
 * descriptors, so the re-point is due on its first frame each time; the poll alone left up to half a second of the
 * wrong picture at the start. The frame worker runs this (`frame`) as soon as it sees the objects appear; its line
 * waits here for the poll, so no file write lands in a frame's work. */
static char g_ul_fx_note[2][400];
static volatile bool g_ul_fx_noted[2] = {};
/* returns how many of the two images are settled (re-pointed, nothing to do, or no copy found): the frame side stops
 * at 2 */
static int ul_fx_check(bool frame)
{
    const uint32_t resets = __atomic_load_n(&g_ul_resets_done, __ATOMIC_ACQUIRE);
    if (!ul_mem_ok(UL_FX_GLOBAL, 0x30, 1))
        return 0;
    static const char *const what[2] = {"colour", "mask"};
    int settled = 0;
    for (int k = 0; k < 2; k++)
    {
        const uint64_t g = UL_FX_GLOBAL + 0x18ull * (uint64_t)k;
        const uint64_t rt = ul_q(g), rv = ul_q(g + 8);
        const uint64_t ot = (rv && !(rv & 7) && ul_mem_ok(rv, 0x10, 1) && ul_q(rv) == UL_VT_RTV) ? ul_q(rv + 8) : 0;
        const uint64_t er = ul_tex_entry(rt, 0), eo = er ? ul_tex_entry(ot, ul_q(rt + 0x18)) : 0;
        if (!er || !eo)
        {
            if (!frame && g_ul_fx_said != resets && g_ul_applied != UL_KEEP)
            {
                g_ul_fx_said = resets;
                flog(UL_LOG, "upscale: the L3+R3 effect's %s images were not found (eboot +0xe7c5590: %#llx / %#llx, "
                             "objects %s / %s): its picture is not checked\n",
                     what[k], (unsigned long long)rt, (unsigned long long)rv, er ? "ok" : "not a texture",
                     eo ? "ok" : "not a texture");
            }
            continue;
        }
        const uint64_t ir = ul_q(rt + 0x38), io = ul_q(ot + 0x38);
        settled++; /* from here on this image's answer is final (a failed query below takes it back) */
        if (rt == ot || (uint32_t)ir == (uint32_t)io || (ir >> 32) != (io >> 32))
            continue; /* one pair (the same size), or not the pair this is about (another format) */
        uint32_t R[8], O[8];
        for (int i = 0; i < 8; i++)
        {
            R[i] = ((const volatile uint32_t *)(uintptr_t)er)[i];
            O[i] = ((const volatile uint32_t *)(uintptr_t)eo)[i];
        }
        if (memcmp(R, O, 16) == 0)
            continue; /* done already */
        static uint64_t failed[2] = {};
        const uint64_t key = eo ^ ((uint64_t)O[0] << 32) ^ R[0];
        if (failed[k] == key)
            continue; /* found no copy to re-point for this pair before: said once */
        void *s = nullptr, *e = nullptr;
        uint32_t pr = 0;
        if (sceKernelQueryMemoryProtection((void *)(uintptr_t)eo, &s, &e, &pr) != 0 || (pr & 3u) != 3u)
        {
            settled--;
            continue;
        }
        const uint64_t ms = (uint64_t)(uintptr_t)s, me = (uint64_t)(uintptr_t)e;
        const uint64_t lo = eo - (eo - ms < UL_FX_SCAN ? (eo - ms) & ~31ull : UL_FX_SCAN);
        const uint64_t hi = me - eo < UL_FX_SCAN ? me : eo + UL_FX_SCAN;
        int n = 0, orphans = 0;
        for (uint64_t a = lo; a + 32 <= hi; a += 32)
        {
            if (memcmp((const void *)(uintptr_t)a, O, 32) != 0)
                continue;
            uint64_t y = 0; /* this set's render-size entry: the nearest one, either side */
            for (uint64_t d = 32; d <= UL_FX_NEAR && !y; d += 32)
            {
                if (a + d + 32 <= hi && memcmp((const void *)(uintptr_t)(a + d), R, 16) == 0)
                    y = a + d;
                else if (a >= lo + d && memcmp((const void *)(uintptr_t)(a - d), R, 16) == 0)
                    y = a - d;
            }
            if (!y)
            {
                orphans++;
                continue;
            }
            volatile uint64_t *dst = (volatile uint64_t *)(uintptr_t)a;
            const volatile uint64_t *src = (const volatile uint64_t *)(uintptr_t)y;
            for (int i = 3; i >= 0; i--) /* word 0 (the base) last */
                dst[i] = src[i];
            n++;
        }
        g_ul_fx_fixed += (uint32_t)n;
        failed[k] = n ? 0 : key;
        char *const line = g_ul_fx_note[k];
        snprintf(line, sizeof(g_ul_fx_note[k]),
                 "upscale: the L3+R3 effect's %s: its tonemap samples an output-size image (%ux%u, %#llx) no pass "
                 "draws at this render - %d descriptor(s) now show the render-size one it drew (%ux%u, %#llx)%s%s\n",
                 what[k], (uint32_t)io & 0xffffu, (uint32_t)io >> 16, (unsigned long long)ul_q(ot + 0x18), n,
                 (uint32_t)ir & 0xffffu, (uint32_t)ir >> 16, (unsigned long long)ul_q(rt + 0x18),
                 orphans ? " (some copies had no render-size entry near them: left)" : "",
                 frame ? " - on the frame it appeared" : " - at the poll");
        if (frame)
            g_ul_fx_noted[k] = true; /* the poll writes it */
        else
            flog(UL_LOG, "%s", line);
    }
    return settled;
}

/* the poll: the lines the frame side left */
static void ul_fx_say(void)
{
    for (int k = 0; k < 2; k++)
        if (g_ul_fx_noted[k])
        {
            g_ul_fx_noted[k] = false;
            flog(UL_LOG, "%s", g_ul_fx_note[k]);
        }
}

/* ---- the L3+R3 effect's colour image gets memory of its own at a lower render (2026-12-04, HANDOFF items 132-135) ----
 * The game maps its GPU memory in pieces and lets images it does not expect to be alive together share physical pages:
 * the effect's colour image shares its pages with 15-19 other mappings, at 720 and at 1080. At Render 720 one of them
 * is a set of colour tables (0xfbe2c90000, tables 8-10) whose passes write them between the effect's draws and its
 * tonemap's read - the 8x8-texel blocks (runs/v0.9-test5/notes.md, "ROOT CAUSE of the 720 residual"). At any live
 * render of ours the image (data + DCC keys, in 64 KiB) gets new direct memory mapped over the same addresses, so every
 * descriptor, register and clear the game holds stays valid and only the effect writes it (the test build on the Pro
 * 13.00, g14: 9.6 % garbage -> none at 720, 1080 right as well).
 *  - after each live reset (the poll): new direct memory of the size the render size gives, zeroed through a CPU
 *    mapping of its own (flushed, unmapped) - ready before the effect starts.
 *  - the effect's first frames: while the frame worker waits for a frame's label it reads the effect global; a new
 *    colour object -> its range and the game's memory behind it (sceKernelVirtualQuery). When the worker then SEES
 *    that label land, the GPU has just finished a frame, and the next frame's effect passes are our chain and half a
 *    frame away (the key clear is event ~7810 of ~16200): the new memory is mapped over the range then (MAP_FIXED, the
 *    same protection, well under a millisecond). A label that had landed before the worker looked is no such moment:
 *    a later frame then. Fallback: the effect off for a second (nothing uses the range).
 *  - put back (the game's memory at the range again, ours released): before each reset this module asks for and with
 *    /data/ps5-fg/switches/nofxown (live) - while the effect runs at the next frame's end the worker sees (the reset request
 *    waits for it, a second at most) - and at once when a reset of the game's own is seen due or the hook goes out.
 *    The range no longer ours (the game mapped it again): ours released. After a reset we did not see coming, the
 *    game's memory is not mapped back (it may be something else's by then): ours stays.
 * All of it runs on the worker thread (frames and polls); the frame side writes no log, the poll says what happened. */
#define UL_FLAG_NOFXOWN "/data/ps5-fg/switches/nofxown"
#define UL_FXO_PAGE 0x10000ull
#define UL_FXO_FIXED 0x10 /* SCE_KERNEL_MAP_FIXED */
#define UL_FXO_TYPE 12    /* the game's GPU mappings' memory type (every one seen) */
extern "C" int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
extern "C" int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
extern "C" int64_t sceKernelGetDirectMemorySize(void);
extern "C" int32_t sceKernelReleaseDirectMemory(int64_t, size_t) __attribute__((weak));
extern "C" int32_t sceKernelMunmap(void *, size_t) __attribute__((weak));
extern "C" void ps5vk_flush_cpu_cache_nofence(const void *address, size_t bytes); /* the driver's, no fence */

enum : uint32_t
{
    FXO_NONE = 0,  /* no memory of ours */
    FXO_READY = 1, /* ours allocated and zeroed, mapped nowhere */
    FXO_HELD = 2,  /* ours mapped over the effect's colour image */
    FXO_BACK = 3   /* the game's memory mapped back at a frame's end: ours (mapped nowhere) to be released */
};
struct ul_fxo
{
    uint32_t state;
    int64_t phys;
    uint64_t alloc_len, epoch; /* epoch: g_ul_s10_reset_calls when made (READY) / mapped (HELD) */
    uint64_t want_len;         /* an image larger than the memory made: the next memory this large */
    bool alloc_failed;
    uint64_t alloc_failed_epoch;
    /* the effect's current colour object, worked out (prepared) or refused */
    bool prepared;
    uint64_t obj, base, len, orig_off, prep_epoch;
    int32_t prot;
    uint32_t wh, refused;
    uint64_t refused_obj, failed_obj, seen_obj, seen_frame;
    int32_t map_rc;
    int64_t map_now;
    /* the swap, for the poll's log */
    uint32_t how; /* 1 at a frame's end, 2 with the effect off */
    uint64_t swap_frames;
    bool said_held;
    uint64_t said_refused, said_failed;
    int off_polls;
    /* putting the game's memory back while the effect runs: asked by the poll, done at a frame's end */
    bool back_wanted, back_done, back_failed; /* back_failed: a frame's-end try failed - no more waiting for one */
    uint64_t back_asked;
    const char *back_why;
    int back_result;
};
static ul_fxo g_fxo = {};
static uint64_t g_fxo_frames = 0, g_fxo_live = 0; /* frames' labels waited for, of them seen landing */

static bool ul_fxo_query(uint64_t p, th_vq *q)
{
    memset(q, 0, sizeof(*q));
    return sceKernelVirtualQuery && sceKernelVirtualQuery((const void *)(uintptr_t)p, 0, q, sizeof(*q)) == 0 &&
           q->start <= p && p < q->end;
}

/* the direct memory offset mapped at p, or -1 */
static int64_t ul_fxo_off_at(uint64_t p)
{
    th_vq q;
    if (!ul_fxo_query(p, &q) || !(q.bits & 2u))
        return -1;
    return (int64_t)(q.offset + (p - q.start));
}

static inline uint64_t ul_fxo_epoch(void) { return __atomic_load_n(&g_ul_s10_reset_calls, __ATOMIC_ACQUIRE); }
static inline bool ul_fxo_effect_on(void) { return ul_q(UL_FX_GLOBAL) != 0; }

/* a live render of ours, no reset asked for, due or running */
static bool ul_fxo_layout_ok(void)
{
    return __atomic_load_n(&g_ul_on, __ATOMIC_ACQUIRE) && g_ul_applied != UL_KEEP && !g_ul_req_open &&
           *(volatile uint8_t *)(uintptr_t)UL_RESET_PENDING == 0 && *(volatile uint8_t *)(uintptr_t)UL_IN_RESET == 0;
}
/* ... and no other render picked (a reset of ours comes): no memory made or mapped for this layout then */
static bool ul_fxo_settled(void) { return ul_fxo_layout_ok() && g_ul_mode == g_ul_applied; }

/* our memory back to the kernel: only when it is mapped nowhere (READY, BACK, or HELD with the range not ours) */
static void ul_fxo_free(const char *why)
{
    if (g_fxo.state == FXO_NONE)
        return;
    const int32_t rc = sceKernelReleaseDirectMemory ? sceKernelReleaseDirectMemory(g_fxo.phys, g_fxo.alloc_len) : -1;
    flog(UL_LOG, "fx own: %s - our memory (direct %#llx, %#llx bytes) released (rc %#x)\n", why,
         (unsigned long long)g_fxo.phys, (unsigned long long)g_fxo.alloc_len, (uint32_t)rc);
    g_fxo.state = FXO_NONE;
    g_fxo.phys = 0;
    g_fxo.alloc_len = 0;
}

/* HELD: the game's memory mapped back over the range, no log. 0 done (BACK), 1 the range is not ours any more,
 * 2 a reset ran since ours went in (the game's memory may be something else's: ours stays), 3 the map failed */
static int ul_fxo_map_back(void)
{
    if (ul_fxo_off_at(g_fxo.base) != g_fxo.phys)
        return 1;
    if (ul_fxo_epoch() != g_fxo.epoch)
        return 2;
    void *va = (void *)(uintptr_t)g_fxo.base;
    g_fxo.map_rc = sceKernelMapDirectMemory(&va, g_fxo.len, g_fxo.prot, UL_FXO_FIXED, g_fxo.orig_off, UL_FXO_PAGE);
    g_fxo.map_now = ul_fxo_off_at(g_fxo.base);
    if (g_fxo.map_now != (int64_t)g_fxo.orig_off)
        return 3;
    g_fxo.state = FXO_BACK;
    return 0;
}

/* what ul_fxo_map_back did, said; ours released where it is mapped nowhere */
static void ul_fxo_after_back(int r, const char *why, const char *when)
{
    if (r == 0)
    {
        flog(UL_LOG, "fx own: %s - the game's memory (direct %#llx) is back at %#llx..%#llx (%s)\n", why,
             (unsigned long long)g_fxo.orig_off, (unsigned long long)g_fxo.base,
             (unsigned long long)(g_fxo.base + g_fxo.len), when);
        ul_fxo_free("put back");
    }
    else if (r == 1)
        ul_fxo_free("the range is not ours any more (the game mapped it again)");
    else if (r == 2)
    {
        static uint64_t said = ~0ull;
        const uint64_t s10 = ul_fxo_epoch();
        if (said != s10)
        {
            said = s10;
            flog(UL_LOG, "fx own: %s, but a reset ran since ours went in (slot-10 calls in resets %llu -> %llu): the "
                         "game's memory (direct %#llx) may be something else's now - ours stays at %#llx\n",
                 why, (unsigned long long)g_fxo.epoch, (unsigned long long)s10, (unsigned long long)g_fxo.orig_off,
                 (unsigned long long)g_fxo.base);
        }
    }
    else
        flog(UL_LOG, "fx own: %s - putting the game's memory back at %#llx FAILED (rc %#x, direct there now %#llx): "
                     "ours stays\n",
             why, (unsigned long long)g_fxo.base, (uint32_t)g_fxo.map_rc, (unsigned long long)g_fxo.map_now);
}

/* everything of this layout undone now: the game's memory back (HELD), ours released */
static void ul_fxo_restore_now(const char *why)
{
    if (g_fxo.state == FXO_HELD)
        ul_fxo_after_back(ul_fxo_map_back(), why, "now");
    else
        ul_fxo_free(why);
    g_fxo.prepared = false;
    g_fxo.back_wanted = false;
    g_fxo.off_polls = 0;
}

/* the poll: the game's memory back - now if the effect is off (nothing uses the range), else at the next frame's end
 * the frame worker sees (a second at most, then now). true = done (or nothing to do) */
static bool ul_fxo_restore_safe(const char *why)
{
    if (g_fxo.state == FXO_HELD && ul_fxo_effect_on() && !g_fxo.back_failed)
    {
        if (!g_fxo.back_wanted)
        {
            g_fxo.back_wanted = true;
            g_fxo.back_done = false;
            g_fxo.back_asked = tsc();
            g_fxo.back_why = why;
            return false;
        }
        if (TSC_NS(g_fxo.back_asked, tsc()) < 1000000000ull)
            return false;
        flog(UL_LOG, "fx own: %s - no frame's end seen in a second: the game's memory goes back now\n", why);
    }
    ul_fxo_restore_now(why);
    return true;
}

/* a reset is asked for (ul_request_reset): false = not yet (the game's memory goes back at a frame's end first) */
static bool ul_fxo_reset_ok(void) { return ul_fxo_restore_safe("a reset is requested"); }

/* the game's reset is due or running, or the hook is out: undone now */
static void ul_fxo_reset_due(const char *why) { ul_fxo_restore_now(why); }

/* the poll: memory for the effect's colour image at the current render size (RGBA8 in 64 KiB tiles of 128x128, its
 * keys 8 KiB per 1024x512 rounded up to 64 KiB, or want_len if an image was found larger) */
static void ul_fxo_make_ready(void)
{
    const uint32_t w = *(volatile uint32_t *)(uintptr_t)UL_G_RENDER, h = *(volatile uint32_t *)(uintptr_t)(UL_G_RENDER + 4);
    if (!w || !h || w > 8192u || h > 8192u)
        return;
    const uint64_t data = (uint64_t)((w + 127u) / 128u) * ((h + 127u) / 128u) * UL_FXO_PAGE;
    const uint64_t keys =
        ((uint64_t)((w + 1023u) / 1024u) * ((h + 511u) / 512u) * 0x2000ull + UL_FXO_PAGE - 1) & ~(UL_FXO_PAGE - 1);
    const uint64_t len = data + keys > g_fxo.want_len ? data + keys : g_fxo.want_len;
    const uint64_t s10 = ul_fxo_epoch();
    int64_t phys = 0;
    const int32_t arc =
        sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), len, UL_FXO_PAGE, UL_FXO_TYPE, &phys);
    void *tmp = nullptr;
    const int32_t trc = arc == 0 ? sceKernelMapDirectMemory(&tmp, len, 0x33, 0, phys, UL_FXO_PAGE) : -1;
    if (arc != 0 || trc != 0 || !tmp)
    {
        if (arc == 0 && sceKernelReleaseDirectMemory)
            sceKernelReleaseDirectMemory(phys, len);
        g_fxo.alloc_failed = true;
        g_fxo.alloc_failed_epoch = s10;
        flog(UL_LOG, "fx own: no memory for the L3+R3 effect's colour image at %ux%u (%#llx bytes: allocate rc %#x, "
                     "map rc %#x) - its picture may show blocks at this render\n",
             w, h, (unsigned long long)len, (uint32_t)arc, (uint32_t)trc);
        return;
    }
    const uint64_t t0 = tsc();
    memset(tmp, 0, len);
    ps5vk_flush_cpu_cache_nofence(tmp, len);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const int32_t urc = sceKernelMunmap ? sceKernelMunmap(tmp, len) : -1;
    g_fxo.state = FXO_READY;
    g_fxo.phys = phys;
    g_fxo.alloc_len = len;
    g_fxo.epoch = s10;
    g_fxo.alloc_failed = false;
    flog(UL_LOG, "fx own: memory made ready for the L3+R3 effect's colour image at %ux%u: %#llx bytes, direct %#llx "
                 "(zeroed in %llu us, unmap rc %#x)\n",
         w, h, (unsigned long long)len, (unsigned long long)phys, (unsigned long long)(TSC_NS(t0, tsc()) / 1000ull),
         (uint32_t)urc);
}

/* the effect's colour object rt: its range and the game's memory behind it, checked. 0 = prepared, else why not */
static uint32_t ul_fxo_prepare(uint64_t rt)
{
    g_fxo.prepared = false;
    const uint64_t er = ul_tex_entry(rt, 0);
    if (!er)
        return 1;
    const uint64_t base = ul_q(rt + 0x18);
    const uint32_t wh = (uint32_t)ul_q(rt + 0x38), w = wh & 0xffffu, h = wh >> 16;
    const uint32_t bpp = *(const volatile uint16_t *)(uintptr_t)(rt + 0x0c);
    const uint32_t d6 = ((const volatile uint32_t *)(uintptr_t)er)[6], d7 = ((const volatile uint32_t *)(uintptr_t)er)[7];
    const uint64_t meta = ((((uint64_t)d7) << 8) | (d6 >> 24)) << 8;
    const uint64_t keys = (uint64_t)((w + 1023u) / 1024u) * ((h + 511u) / 512u) * 0x2000ull;
    const uint64_t data = (uint64_t)w * h * bpp;
    g_fxo.obj = rt;
    g_fxo.base = base;
    g_fxo.wh = wh;
    g_fxo.len = 0;
    if (bpp != 4 || !w || !h || !base || (base & (UL_FXO_PAGE - 1)) || !meta || meta < base + data ||
        meta - base > (64ull << 20))
        return 2;
    const uint64_t end = (meta + keys + UL_FXO_PAGE - 1) & ~(UL_FXO_PAGE - 1), len = end - base;
    g_fxo.len = len;
    th_vq q;
    if (!ul_fxo_query(base, &q) || !(q.bits & 2u) || end > q.end)
        return 3;
    if (q.mtype != UL_FXO_TYPE)
        return 4;
    g_fxo.orig_off = q.offset + (base - q.start);
    g_fxo.prot = q.prot;
    g_fxo.prep_epoch = ul_fxo_epoch();
    if (len > g_fxo.alloc_len)
    {
        g_fxo.want_len = len;
        return 5;
    }
    g_fxo.prepared = true;
    return 0;
}

/* the colour object rt seen (frame or poll): worked out once */
static void ul_fxo_look(uint64_t rt)
{
    if ((g_fxo.prepared && g_fxo.obj == rt) || rt == g_fxo.failed_obj || rt == g_fxo.refused_obj)
        return;
    if (g_fxo.seen_obj != rt)
    {
        g_fxo.seen_obj = rt;
        g_fxo.seen_frame = g_fxo_frames;
    }
    const uint32_t why = ul_fxo_prepare(rt);
    if (why)
    {
        g_fxo.refused = why;
        g_fxo.refused_obj = rt;
    }
}

/* READY: our memory over the prepared range */
static bool ul_fxo_swap(uint32_t how)
{
    void *va = (void *)(uintptr_t)g_fxo.base;
    g_fxo.map_rc = sceKernelMapDirectMemory(&va, g_fxo.len, g_fxo.prot, UL_FXO_FIXED, g_fxo.phys, UL_FXO_PAGE);
    g_fxo.map_now = ul_fxo_off_at(g_fxo.base);
    g_fxo.prepared = false;
    if (g_fxo.map_now == g_fxo.phys)
    {
        g_fxo.state = FXO_HELD;
        g_fxo.back_failed = false;
        g_fxo.epoch = ul_fxo_epoch();
        g_fxo.how = how;
        g_fxo.swap_frames = g_fxo_frames - g_fxo.seen_frame;
        g_fxo.said_held = false;
        return true;
    }
    if (g_fxo.map_rc == 0 && va && (uint64_t)(uintptr_t)va != g_fxo.base && sceKernelMunmap)
        sceKernelMunmap(va, g_fxo.len); /* landed somewhere else: out again */
    g_fxo.failed_obj = g_fxo.obj;
    return false;
}

/* the frame worker, at each frame: the L3+R3 effect's images appearing (it started) -> their descriptors re-pointed now
 * (ul_fx_check above), not at the next poll; retried for a few frames while the game is still filling them in.
 * Also after a game reset with the effect on (g17, 2026-12-04: a render change while the effect showed): the reset
 * remakes its images at the same object addresses, and until the next poll its tonemap read an output-size image
 * no pass draws - about a second of garbage */
static uint64_t g_ul_fx_seen[2] = {};
static uint32_t g_ul_fx_tries = 0;
static uint64_t g_ul_fx_epoch = 0; /* the reset epoch (ul_fxo_epoch) the last check ran in */
/* the game's images as they stand: our render on, no reset pending or running (the game's own two bytes). Unlike
 * ul_fxo_layout_ok it does not wait for the poll to close our request (g_ul_req_open): the frames right after a reset
 * already read the remade images, and the poll's own check came up to a second later (g17b). The own memory
 * (ul_fxo_*) keeps the stricter gate */
static bool ul_fx_frame_ok(void)
{
    return __atomic_load_n(&g_ul_on, __ATOMIC_ACQUIRE) && g_ul_applied != UL_KEEP &&
           *(volatile uint8_t *)(uintptr_t)UL_RESET_PENDING == 0 && *(volatile uint8_t *)(uintptr_t)UL_IN_RESET == 0;
}
static void ul_fx_frame(void)
{
    const uint64_t c = ul_q(UL_FX_GLOBAL), m = ul_q(UL_FX_GLOBAL + 0x18), ep = ul_fxo_epoch();
    if (c != g_ul_fx_seen[0] || m != g_ul_fx_seen[1])
    {
        g_ul_fx_seen[0] = c;
        g_ul_fx_seen[1] = m;
        g_ul_fx_tries = (c || m) ? 16 : 0;
        if (!c)
            g_fxo.seen_obj = 0; /* it ended: the game reuses the object's address, so the next start counts anew */
    }
    else if ((c || m) && ep != g_ul_fx_epoch && !g_ul_fx_tries)
        g_ul_fx_tries = 16; /* a reset ran (or runs) with the effect on: checked again once the layout is settled */
    if (!g_ul_fx_tries)
        return;
    if (!ul_fx_frame_ok())
    {
        g_ul_fx_tries = 0; /* a reset is on its way or running: re-armed by its epoch once it is over */
        return;
    }
    g_ul_fx_epoch = ep;
    g_ul_fx_tries--;
    if (ul_fx_check(true) == 2)
        g_ul_fx_tries = 0;
}

/* the frame worker, the first time it finds a frame's label not landed yet (the GPU is on that frame) */
static void ul_fxo_frame_wait(void)
{
    if (g_fxo.state != FXO_READY || !ul_fxo_settled())
        return;
    const uint64_t rt = ul_q(UL_FX_GLOBAL);
    if (rt)
        ul_fxo_look(rt);
}

/* ... and when it then sees that label land: the GPU has just finished a frame, the next frame's effect passes are
 * half a frame away - the moment to change what the range maps */
static void ul_fxo_frame_landed(void)
{
    g_fxo_live++;
    if (g_fxo.back_wanted)
    {
        g_fxo.back_wanted = false;
        g_fxo.back_done = true;
        g_fxo.back_result = g_fxo.state == FXO_HELD ? ul_fxo_map_back() : 1;
        return;
    }
    if (g_fxo.state != FXO_READY || !g_fxo.prepared || !ul_fxo_settled() || g_fxo.prep_epoch != ul_fxo_epoch())
        return;
    if (ul_q(UL_FX_GLOBAL) != g_fxo.obj)
    {
        g_fxo.prepared = false;
        return;
    }
    ul_fxo_swap(1);
}

/* the worker's poll (twice a second), with no reset asked for, due or running */
static void ul_fxo_check(void)
{
    /* what the frame side did */
    if (g_fxo.back_done)
    {
        g_fxo.back_done = false;
        g_fxo.back_failed = g_fxo.back_result >= 2;
        if (g_fxo.back_result != 1 || g_fxo.state != FXO_NONE)
            ul_fxo_after_back(g_fxo.back_result, g_fxo.back_why ? g_fxo.back_why : "asked", "at a frame's end");
    }
    if (g_fxo.state == FXO_HELD && !g_fxo.said_held)
    {
        g_fxo.said_held = true;
        flog(UL_LOG, "fx own: the L3+R3 effect's colour image %ux%u at %#llx..%#llx has memory of its own (direct "
                     "%#llx, was %#llx; prot %#x) - %s, %llu frame(s) after it appeared (labels seen landing: %llu of "
                     "%llu)\n",
             g_fxo.wh & 0xffffu, g_fxo.wh >> 16, (unsigned long long)g_fxo.base,
             (unsigned long long)(g_fxo.base + g_fxo.len), (unsigned long long)g_fxo.phys,
             (unsigned long long)g_fxo.orig_off, (uint32_t)g_fxo.prot,
             g_fxo.how == 1 ? "at a frame's end" : "with the effect off", (unsigned long long)g_fxo.swap_frames,
             (unsigned long long)g_fxo_live, (unsigned long long)g_fxo_frames);
    }
    if (g_fxo.failed_obj && g_fxo.said_failed != g_fxo.failed_obj)
    {
        g_fxo.said_failed = g_fxo.failed_obj;
        flog(UL_LOG, "fx own: mapping our memory (direct %#llx) over the L3+R3 effect's colour image at %#llx FAILED "
                     "(rc %#x, direct there now %#llx, was %#llx) - left for this image\n",
             (unsigned long long)g_fxo.phys, (unsigned long long)g_fxo.base, (uint32_t)g_fxo.map_rc,
             (unsigned long long)g_fxo.map_now, (unsigned long long)g_fxo.orig_off);
    }
    if (g_fxo.refused_obj && g_fxo.said_refused != g_fxo.refused_obj)
    {
        g_fxo.said_refused = g_fxo.refused_obj;
        static const char *const reason[6] = {"",
                                              "not a texture object",
                                              "not the layout this knows (RGBA8, keys after the data)",
                                              "not inside one direct mapping",
                                              "the game's memory there is not of the type ours is",
                                              "larger than the memory made ready: more is made"};
        flog(UL_LOG, "fx own: the L3+R3 effect's colour image %ux%u at %#llx (%#llx bytes): %s\n", g_fxo.wh & 0xffffu,
             g_fxo.wh >> 16, (unsigned long long)g_fxo.base, (unsigned long long)g_fxo.len,
             g_fxo.refused < 6 ? reason[g_fxo.refused] : "?");
        if (g_fxo.refused == 5)
        {
            if (g_fxo.state == FXO_READY)
                ul_fxo_free("a larger image");
            g_fxo.refused_obj = 0; /* looked at again once the larger memory is ready */
        }
    }
    if (g_fxo.state == FXO_BACK)
        ul_fxo_free("put back");
    /* the switch off: the game's memory back (at a frame's end while the effect runs) */
    static bool said_off = false;
    if (sw_on(UL_FLAG_NOFXOWN))
    {
        if (!said_off)
            flog(UL_LOG, "fx own: /data/ps5-fg/switches/nofxown is there - the L3+R3 effect keeps the game's memory\n");
        said_off = true;
        ul_fxo_restore_safe("/data/ps5-fg/switches/nofxown is there");
        g_fxo.refused_obj = g_fxo.failed_obj = 0;
        return;
    }
    said_off = false;
    if (g_fxo.state == FXO_HELD)
    {
        if (ul_fxo_off_at(g_fxo.base) != g_fxo.phys)
            ul_fxo_free("the range is not ours any more (the game mapped it again)");
        return;
    }
    if (!ul_fxo_layout_ok())
    {
        ul_fxo_restore_now("as launched");
        return;
    }
    const uint64_t s10 = ul_fxo_epoch();
    if (g_fxo.state == FXO_READY && g_fxo.epoch != s10)
    {
        ul_fxo_free("a reset since it was made");
        g_fxo.prepared = false;
    }
    if (!ul_fxo_settled())
        return; /* another render is picked: its reset comes first */
    if (g_fxo.state == FXO_NONE && !(g_fxo.alloc_failed && g_fxo.alloc_failed_epoch == s10))
        ul_fxo_make_ready();
    if (g_fxo.state != FXO_READY)
        return;
    /* the colour object also looked at here (no frame may have looked); the fallback: once the effect is off */
    const uint64_t rt = ul_q(UL_FX_GLOBAL);
    if (rt)
    {
        g_fxo.off_polls = 0;
        ul_fxo_look(rt);
        return;
    }
    if (g_fxo.prepared && g_fxo.prep_epoch == s10 && ++g_fxo.off_polls >= 2)
    {
        if (ul_fxo_off_at(g_fxo.base) == (int64_t)g_fxo.orig_off)
            ul_fxo_swap(2);
        else
            g_fxo.prepared = false;
    }
}

/* with the live switches (the worker, twice a second) */
static void ul_poll(void)
{
    ul_haze_log();
    __atomic_store_n(&g_ul_hz_off, sw_on(UL_FLAG_NOHAZEFIX), __ATOMIC_RELEASE); /* read here, used by the render thread */
    if (!__atomic_load_n(&g_ul_ready, __ATOMIC_ACQUIRE))
        return;
    /* the Upscaler switch */
    const bool taa = sw_on(UL_FLAG_TAA);
    if (taa && !__atomic_load_n(&g_ul_on, __ATOMIC_ACQUIRE))
        ul_hook_in("switched on live");
    else if (taa && (g_ul_removing || g_ul_stuck))
    {
        g_ul_removing = false;
        __atomic_store_n(&g_ul_stuck, false, __ATOMIC_RELEASE);
        g_ul_tries = 0;
        flog(UL_LOG, "upscale: Upscaler GAME TAA again: the hook stays in\n");
    }
    else if (!taa && __atomic_load_n(&g_ul_on, __ATOMIC_ACQUIRE) && !g_ul_removing && !g_ul_stuck)
    {
        g_ul_removing = true;
        g_ul_tries = 0;
        flog(UL_LOG, "upscale: Upscaler OFF picked: %s\n",
             g_ul_applied == UL_KEEP ? "the hook goes out" : "back to the launch render / output first, then the hook out");
    }
    if (!__atomic_load_n(&g_ul_on, __ATOMIC_ACQUIRE))
    {
        ul_fxo_reset_due("the Upscaler hook is out"); /* the L3+R3 effect's own memory */
        return;
    }
    const uint32_t m = g_ul_removing || g_ul_stuck ? (uint32_t)UL_KEEP : ul_switch_mode();
    if (m != g_ul_mode)
    {
        flog(UL_LOG, "upscale: render resolution / output %s -> %s (images made with %s)\n", ul_name(g_ul_mode),
             ul_name(m), ul_name(g_ul_applied));
        __atomic_store_n(&g_ul_mode, m, __ATOMIC_RELEASE);
        g_ul_tries = 0;
    }
    /* the reset ran (the game cleared both bytes) */
    static uint64_t s10_seen = 0;
    const uint64_t s10 = __atomic_load_n(&g_ul_s10_reset_calls, __ATOMIC_ACQUIRE);
    if (g_ul_req_open && *(volatile uint8_t *)(uintptr_t)UL_RESET_PENDING == 0 &&
        *(volatile uint8_t *)(uintptr_t)UL_IN_RESET == 0)
    {
        g_ul_req_open = false;
        __atomic_add_fetch(&g_ul_resets_done, 1u, __ATOMIC_RELEASE); /* mvfg_poll looks for the UI layer again */
        flog(UL_LOG, "upscale: the game's reset ran within %.0f ms of the request; slot-10 calls inside resets %llu -> "
                     "%llu (all calls incl. size queries %llu); images now made with %s (latches %llu)%s\n",
             (double)TSC_NS(g_ul_req_tsc, tsc()) / 1e6, (unsigned long long)g_ul_req_s10, (unsigned long long)s10,
             (unsigned long long)__atomic_load_n(&g_ul_s10_calls, __ATOMIC_ACQUIRE), ul_name(g_ul_applied),
             (unsigned long long)__atomic_load_n(&g_ul_latches, __ATOMIC_ACQUIRE),
             s10 == g_ul_req_s10 ? " - NO slot-10 call inside it: the mode was not taken" : "");
    }
    if (s10 != s10_seen)
    {
        s10_seen = s10;
        flog(UL_LOG, "upscale: slot 10 inside a reset (#%llu, %s): scales %#x / %#x; globals render %ux%u, post %ux%u\n",
             (unsigned long long)s10, ul_name(g_ul_s10_last[0]), g_ul_s10_last[1],
             g_ul_s10_last[2], *(volatile uint32_t *)(uintptr_t)UL_G_RENDER,
             *(volatile uint32_t *)(uintptr_t)(UL_G_RENDER + 4), *(volatile uint32_t *)(uintptr_t)UL_G_POST,
             *(volatile uint32_t *)(uintptr_t)(UL_G_POST + 4));
    }
    /* the L3+R3 effect's pair (above): once no reset is pending or running */
    if (!g_ul_req_open && *(volatile uint8_t *)(uintptr_t)UL_RESET_PENDING == 0 &&
        *(volatile uint8_t *)(uintptr_t)UL_IN_RESET == 0)
    {
        ul_fx_say();
        ul_fx_check(false);
        ul_fxo_check(); /* the L3+R3 effect's own memory (above) */
    }
    else
    {
        ul_fxo_reset_due("the game's reset is due");
    }
    /* the wanted mode is not the one the images were made with: ask for the game's reset */
    if (!g_ul_req_open && g_ul_mode != g_ul_applied)
    {
        static uint32_t said_for = ~0u;
        static int said_slow = -1;
        const uint64_t now = tsc();
        const int tries = g_ul_tries;
        if (tries < UL_MAX_TRIES || (tries < UL_MAX_TRIES + UL_SLOW_TRIES && now >= g_ul_next_try))
        {
            if (tries < UL_MAX_TRIES)
                said_slow = -1;
            else if (said_slow != (int)g_ul_mode)
            {
                said_slow = (int)g_ul_mode;
                flog(UL_LOG, "upscale: %d resets did not take %s: trying again every %llu s for a minute\n",
                     UL_MAX_TRIES, ul_name(g_ul_mode), (unsigned long long)(UL_SLOW_NS / 1000000000ull));
            }
            if (ul_request_reset(tries ? "the last reset did not take the mode, again" : "render resolution changed",
                                 said_for != g_ul_mode))
            {
                g_ul_tries = tries + 1;
                g_ul_next_try = now + NS_TO_TSC(UL_SLOW_NS);
            }
            said_for = g_ul_mode;
        }
        else if (tries == UL_MAX_TRIES + UL_SLOW_TRIES)
        {
            g_ul_tries = tries + 1;
            said_slow = -1;
            flog(UL_LOG, "upscale: %d resets did not take %s: giving up until it is changed again (a reset of the "
                         "game's own still takes it)\n",
                 UL_MAX_TRIES + UL_SLOW_TRIES, ul_name(g_ul_mode));
            if (g_ul_removing)
            {
                g_ul_removing = false;
                __atomic_store_n(&g_ul_stuck, true, __ATOMIC_RELEASE);
                flog(UL_LOG, "upscale: Upscaler OFF: the launch render did not come back live - the hook stays in, "
                             "passing %s through, until the next launch (OFF applies then)\n",
                     ul_name(g_ul_applied));
            }
        }
    }
    /* stuck (OFF picked, the resets did not take the launch render), and a later reset took it after all (the game's
     * own, e.g. HDR switched: the hook latches the wanted UL_KEEP inside any reset) - finish OFF now */
    if (__atomic_load_n(&g_ul_stuck, __ATOMIC_ACQUIRE) && !taa && g_ul_applied == UL_KEEP)
    {
        __atomic_store_n(&g_ul_stuck, false, __ATOMIC_RELEASE);
        g_ul_removing = true;
        flog(UL_LOG, "upscale: Upscaler OFF: a later reset took the launch render - the hook goes out now\n");
    }
    /* OFF: the images are at the launch render again and no reset is pending or running - the game's pointer back */
    if (g_ul_removing && !g_ul_req_open && g_ul_mode == UL_KEEP && g_ul_applied == UL_KEEP &&
        *(volatile uint8_t *)(uintptr_t)UL_RESET_PENDING == 0 && *(volatile uint8_t *)(uintptr_t)UL_IN_RESET == 0)
        ul_hook_out();
    const uint64_t n = __atomic_load_n(&g_ul_changes, __ATOMIC_ACQUIRE);
    if (n != g_ul_logged)
    {
        ul_sizes c = {};
        for (int tries = 0; tries < 100; tries++)
        {
            const uint64_t s0 = __atomic_load_n(&g_ul_seq, __ATOMIC_ACQUIRE);
            if (s0 & 1)
                continue;
            memcpy(&c, (const void *)&g_ul_cur, sizeof(c));
            if (__atomic_load_n(&g_ul_seq, __ATOMIC_ACQUIRE) == s0)
                break;
        }
        g_ul_logged = n;
        flog(UL_LOG,
             "upscale: render %ux%u, post %ux%u, returned %ux%u (%s; scales %#x / %#x; apply call %llu; size cuts "
             "%llu)\n",
             c.rw, c.rh, c.pw, c.ph, c.tw, c.th, ul_name(g_ul_applied), c.s90, c.s94, (unsigned long long)c.call,
             (unsigned long long)g_ul_size_cuts);
    }
}
