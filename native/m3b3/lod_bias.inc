/* lod_bias.inc (included by mvview.inc) - the game's own texture LOD bias for a lower render size, live (2026-12,
 * AI-assisted). Below the output the game's samplers keep the output's mip bias, so textures are softer than the
 * render size needs. The game has the setting itself; this file only turns it on.
 *
 * DATA WRITES ONLY: one field of the fallback upscaler (MV_OBJ_FALLBACK); no game code is read or written.
 *  - The game's apply (0x62eae60, our slot-13 hook, the game's render thread) reads the mode +0xa8 every call
 *    (0x62ebac5): 0 -> bias 0; 1 -> log2(render w +0x44 / output w +0x4c) - 1 (0x62ecda5); 2 -> the float at +0xb0.
 *    When the result differs from the global 0xe392a48 it stores it and re-makes the sampler descriptors itself
 *    (0x62ecded..0x62ece65 -> 0x394d3f0): every sampler in use, the bias in 1/16 steps toward zero. No device reset.
 *  - With /data/ps5-fg/switches/lodbias-auto we write mode 1 from the apply hook right before the original apply (same
 *    thread, nothing races), only while render < output: 1080 -> 1440 gives -1.415 (-1.375 in the samplers). The
 *    game computes it from the sizes of each apply, so a live render change (upscale_live.inc) is followed by itself;
 *    if the game's reset puts its own mode back, the next apply writes ours again.
 *  - No switch, or render at the output size: the game's own mode back (nothing written if we never wrote). Before
 *    the first write the game's mode must be 0..2, else nothing is written this session (logged). */

#define LB_LOG "/data/ps5-fg/logs/ps5-worker.txt"
#define LB_FLAG "/data/ps5-fg/switches/lodbias-auto"
#define LB_BIAS_NOW (GAME_BASE + 0xe392a48ull) /* float: the bias the samplers were last made with */

static volatile bool g_lb_want = false; /* worker -> hook */
static volatile bool g_lb_refused = false;
static volatile uint32_t g_lb_refused_mode = 0;
static volatile uint64_t g_lb_writes = 0;
static bool g_lb_active = false; /* the hook's own (render thread): our mode is in */
static uint32_t g_lb_saved_mode = 0;

/* the apply hook (mvview.inc), right before the original apply */
static void lb_apply_before(uint64_t b)
{
    if (b != MV_OBJ_FALLBACK || !mv_plausible(b))
        return;
    volatile uint32_t *const mode = (volatile uint32_t *)(uintptr_t)(b + 0xa8);
    bool on = !g_lb_refused && __atomic_load_n(&g_lb_want, __ATOMIC_ACQUIRE);
    if (on) /* only below the output */
    {
        const uint32_t rw = *(const volatile uint32_t *)(uintptr_t)(b + 0x44);
        const uint32_t ow = *(const volatile uint32_t *)(uintptr_t)(b + 0x4c);
        on = rw != 0u && rw < ow;
    }
    if (!on)
    {
        if (g_lb_active) /* the game's own mode back */
        {
            *mode = g_lb_saved_mode;
            g_lb_active = false;
            __atomic_add_fetch(&g_lb_writes, 1u, __ATOMIC_RELEASE);
        }
        return;
    }
    if (!g_lb_active)
    {
        const uint32_t m0 = *mode;
        if (m0 > 2u)
        {
            g_lb_refused_mode = m0;
            __atomic_store_n(&g_lb_refused, true, __ATOMIC_RELEASE);
            return;
        }
        g_lb_saved_mode = m0;
        g_lb_active = true;
    }
    if (*mode != 1u) /* the first write, or ours again after the game's reset */
    {
        *mode = 1u;
        __atomic_add_fetch(&g_lb_writes, 1u, __ATOMIC_RELEASE);
    }
}

/* the worker (mvview_poll): the switch, and what the samplers were made with after a change */
static bool g_lb_want_seen = false, g_lb_refused_logged = false;
static uint64_t g_lb_writes_seen = 0;
static uint32_t g_lb_sizes_seen = 0;
static int g_lb_readback = 0; /* polls left before the read-back line */
static void lod_bias_poll(void)
{
    if (!g_ul_ready || !mv_plausible(MV_OBJ_FALLBACK))
        return;
    const uint64_t b = MV_OBJ_FALLBACK;
    if (g_lb_refused && !g_lb_refused_logged)
    {
        g_lb_refused_logged = true;
        flog(LB_LOG, "lodbias: REFUSED - +0xa8 %u (want 0..2): nothing written\n", g_lb_refused_mode);
    }
    const bool want = sw_on(LB_FLAG);
    if (want != g_lb_want_seen)
    {
        flog(LB_LOG, "lodbias: %s\n", want ? "AUTO (below the output)" : "OFF (the game's own)");
        __atomic_store_n(&g_lb_want, want, __ATOMIC_RELEASE);
        g_lb_want_seen = want;
        g_lb_readback = 4;
    }
    const uint64_t wr = __atomic_load_n(&g_lb_writes, __ATOMIC_ACQUIRE);
    const uint32_t rw = *(const volatile uint32_t *)(uintptr_t)(b + 0x44);
    if ((wr != g_lb_writes_seen || (want && rw != g_lb_sizes_seen)) && g_lb_readback < 2)
        g_lb_readback = 2; /* a write of the hook's own, or a render change while AUTO is on */
    g_lb_writes_seen = wr, g_lb_sizes_seen = rw;
    if (g_lb_readback > 0 && --g_lb_readback == 0)
    {
        float bias;
        const uint32_t bb = *(const volatile uint32_t *)(uintptr_t)LB_BIAS_NOW;
        memcpy(&bias, &bb, 4);
        flog(LB_LOG, "lodbias: samplers made with %.3f (%.4f in 1/16 steps), mode %u, render %ux%u -> %ux%u, writes %llu\n",
             (double)bias, (double)((float)(int)(bias * 16.0f) / 16.0f), *(const volatile uint32_t *)(uintptr_t)(b + 0xa8),
             rw, *(const volatile uint32_t *)(uintptr_t)(b + 0x48), *(const volatile uint32_t *)(uintptr_t)(b + 0x4c),
             *(const volatile uint32_t *)(uintptr_t)(b + 0x50), (unsigned long long)wr);
    }
}
