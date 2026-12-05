/* V0.10 TEST 3: one line a minute in ps5-fg-timeline.txt (report.zip takes every .txt of the logs folder), so "it got
 * worse after N minutes" shows in a tester's logs. Each line covers the minute before it:
 *   real / gen    real frames and generated frames shown a second
 *   ivl           the game's real-frame interval now (smoothed), ms
 *   gaps          the game's late frames (the "game gap" events: an interval over 1.4 base periods)
 *   bp / guard    the flip hook's back-pressure waits / the present thread's waits for a free display buffer
 *   drops         pairs queued behind the screen dropped once (early + late timing)
 *   pending       VideoOut's queued flips at the moment of the line
 *   disp          a real frame done -> on screen (VideoOut's flip status), the minute's average
 *   render        the render size the game's motion has (MOTION / FSR3 builds)
 *   gpu           the GPU's temperature, clock and the APU's power - only while the stats overlay runs (its readings
 *                 file is fresh; the auto-launcher samples the sensors only then)
 * From the worker's switch poll (every 0.5 s, after a frame's work). At most TL_MAX_LINES lines a session; the file is
 * started afresh when the module starts. Also: the game's flip mode (sceAgcDcbSetFlip's), once and on a change. */
#define TL_LOG PS5FG_LOG_DIR "/ps5-fg-timeline.txt"
#define TL_MAX_LINES 600u
#define TL_EVERY_NS 60000000000ull

struct tl_snap
{
    uint64_t t, real, gen, gaps, bp, guard, drops, ls_ns, ls_n;
};
static tl_snap g_tl_prev = {};
static uint32_t g_tl_lines = 0;
static uint64_t g_tl_t0 = 0;
static int32_t g_tl_mode_said = -2;

static tl_snap tl_take(uint64_t now)
{
    tl_snap s;
    s.t = now;
    s.real = g_real_flips;
    s.gen = g_submit_ok;
    s.gaps = g_game_gaps;
    s.bp = g_bp_waits;
    s.guard = g_guard_waits;
    s.drops = g_early_drops + g_late_drops;
    s.ls_ns = g_ls_ns[0] + g_ls_ns[1];
    s.ls_n = g_ls_n[0] + g_ls_n[1];
    return s;
}

static const char *tl_generator(void)
{
#if G6_FSR3
    if (g_fsr3_on)
        return "FSR3";
#endif
#if G6_MVFG
    if (g_fg_on)
        return "MOTION";
#endif
    return "LSFG";
}

static void timeline_poll(void)
{
    const uint64_t now = tsc();
    const int32_t mode = g_game_flip_mode;
    if (mode != g_tl_mode_said && mode != -1)
    {
        g_tl_mode_said = mode;
        flog(PS5FG_LOG_DIR "/ps5-worker.txt", "timeline: the game's flip mode is %d\n", (int)mode);
    }
    if (g_tl_t0 == 0)
    {
        g_tl_t0 = now;
        g_tl_prev = tl_take(now);
        {
            const int fd = open(TL_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644); /* a new file each session */
            if (fd >= 0)
                close(fd);
        }
        flog(TL_LOG, "one line a minute (V0.10 TEST 3): min | real/gen shown a second | game interval | game gaps | "
                     "hook waits / buffer waits | queued pairs dropped | VideoOut queued now | frame done -> on screen | "
                     "generator, timing | render size | GPU C, MHz, APU W (with the stats overlay on)\n");
        return;
    }
    if (g_tl_lines >= TL_MAX_LINES || TSC_NS(g_tl_prev.t, now) < TL_EVERY_NS)
        return;
    const tl_snap c = tl_take(now);
    const tl_snap &p = g_tl_prev;
    const double s = (double)TSC_NS(p.t, now) / 1e9;
    const double disp = c.ls_n > p.ls_n ? (double)(c.ls_ns - p.ls_ns) / 1e6 / (double)(c.ls_n - p.ls_n) : -1.0;
    const int64_t pend = g_handle >= 0 ? vo_pending((int32_t)g_handle) : -1;
    unsigned rw = 0, rh = 0;
#if G6_MVFG
    rw = g_fg_rw, rh = g_fg_rh;
#endif
    char gpu[48] = "-";
    md_stats_view v{};
    v.gpu_c = v.gpu_mhz = v.power_w = -1;
    if (stats_from_file(v))
        snprintf(gpu, sizeof(gpu), "%d C %d MHz %d W", v.gpu_c, v.gpu_mhz, v.power_w);
    char disp_s[16] = "-";
    if (disp >= 0.0)
        snprintf(disp_s, sizeof(disp_s), "%.1f ms", disp);
    flog(TL_LOG,
         "%3llu min | real %5.1f gen %5.1f | ivl %5.1f ms | gaps %llu | bp %llu guard %llu | drops %llu | pending %lld | "
         "disp %s | %s %s%s | render %ux%u | gpu %s\n",
         (unsigned long long)(TSC_NS(g_tl_t0, now) / 60000000000ull), (double)(c.real - p.real) / s,
         (double)(c.gen - p.gen) / s, (double)TSC_NS(0, g_real_ivl_ticks) / 1e6, (unsigned long long)(c.gaps - p.gaps),
         (unsigned long long)(c.bp - p.bp), (unsigned long long)(c.guard - p.guard),
         (unsigned long long)(c.drops - p.drops), (long long)pend, disp_s, tl_generator(), g_early ? "early" : "late",
         g_stopped ? " PAUSED" : "", rw, rh, gpu);
    g_tl_lines++;
    if (g_tl_lines == TL_MAX_LINES)
        flog(TL_LOG, "(%u lines: no more this session)\n", TL_MAX_LINES);
    g_tl_prev = c;
}
