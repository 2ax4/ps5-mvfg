/* antilag.inc - Anti-Lag 2 / Reflex-style zero-jitter analytical pre-input pacer (v3).
 * Included by loop_label_inline.inc before latprobe.inc and menu.inc; toggled live via /data/ps5-fg/switches/antilag.
 *
 * Calibrated from live PPSA38500 traces (Base PS5 30->60, GPU-bound & limiter-bound):
 *  - PPSA38500 pipelines Sim(N+1) (worker pool, calls scePadReadState once/frame) || Render(N) (flip thread).
 *  - A period-2 jitter probe (DelayController v2) aliased with VideoOut's natural 2-frame pend_in 1/2 beat;
 *    instead, v3 computes the exact pre-input sleep analytically with ZERO artificial jitter:
 *      1. Debounce-keyed once per frame (5 ms guard on pad wake) so waking across flip_entry(N) never skips.
 *      2. Tracks two invariant EWMAs:
 *           * gpu_dt_ns: GPU bottom-of-pipe cadence (t_gpu_done(k) - t_gpu_done(k-1)) -> pred_gpu_done(seq)
 *           * ren_cpu_ns: pad_ENTER (before sleep!) -> flip_entry(N) (~12.5 ms, invariant to pre-input sleep!)
 *      3. Picks the binding frame deadline:
 *           target_flip = max(pred_gpu_done(seq), g_last_flip_tsc + g_period_ticks)
 *         and sleeps BEFORE g_menu_orig_pad until:
 *           wake = target_flip - (ren_cpu_ns + base_margin + extra_margin)
 *         waking immediately if the GPU label finishes early (*g_label >= seq) when GPU-bound.
 *      4. Self-protecting anti-bubble guard: if flip_hook arrives after GPU went idle (label >= seq_prev)
 *         while not limiter-bound, bumps extra_margin (+1 ms, up to +6 ms), decaying slowly when clean.
 *      5. NEVER waits on g_chain_marker or g_present_done (frame k's inline FG chain runs in frame k+1's DCB). */

static volatile bool g_al_on = false;
static bool g_al_prev_on = false;

static volatile uint32_t g_al_lock = 0;
static uint64_t g_al_last_gpu_seq = 0;
static uint64_t g_al_last_gpu_tsc = 0;
static uint64_t g_al_gpu_dt_ns = 33366000ull; /* EWMA of GPU completion cadence (ns) */

static uint64_t g_al_last_wake = 0;           /* debounce duplicate pad calls within 5 ms */
static uint64_t g_al_prev_enter = 0;
static uint64_t g_al_ft_ewma_ns = 33366000ull;
static uint64_t g_al_ren_cpu_ns = 13000000ull; /* EWMA of pad_ENTER -> flip_entry (invariant to sleep!) */
static uint64_t g_al_extra_margin_ns = 0;      /* adaptive anti-bubble margin (0..6 ms) */

static volatile uint64_t g_al_last_enter_tsc = 0;
static volatile uint64_t g_al_last_sleep_us = 0;
static volatile bool g_al_slept_frame = false;
static volatile bool g_al_gpu_bound_sleep = false;

/* tuning constants */
static const uint64_t AL_BASE_MARGIN_NS = 3000000ull; /* 3.0 ms safety lead before GPU finish / deadline */
static const uint64_t AL_MAX_SLEEP_NS = 18000000ull;  /* hard ceiling: never sleep > 18 ms in one frame */
static const uint64_t AL_MIN_REMAIN_NS = 15000000ull; /* always leave >= 15 ms of frame period for Sim(N+1) */
static const uint64_t AL_DEBOUNCE_NS = 5000000ull;    /* ignore duplicate pad reads within 5 ms */

/* telemetry */
static uint64_t g_al_sleeps = 0;
static uint64_t g_al_sleep_total_ns = 0;
static uint64_t g_al_gpu_limited = 0;
static uint64_t g_al_fps_limited = 0;
static uint64_t g_al_early_gpu_wakes = 0;
static uint64_t g_al_bubbles = 0;

static inline uint32_t al_read_label(void)
{
    if (!g_label)
        return 0;
    ps5vk_flush_cpu_cache((const void *)g_label, 4);
    return *g_label;
}

static void antilag_on_gpu_done(uint32_t seq, uint64_t now)
{
    while (__atomic_exchange_n(&g_al_lock, 1u, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
    if (g_al_last_gpu_seq != 0 && (uint64_t)seq == g_al_last_gpu_seq + 1 && now > g_al_last_gpu_tsc)
    {
        const uint64_t dt_ns = TSC_NS(g_al_last_gpu_tsc, now);
        if (dt_ns >= 5000000ull && dt_ns <= 100000000ull)
            g_al_gpu_dt_ns = (g_al_gpu_dt_ns * 3ull + dt_ns) / 4ull;
    }
    g_al_last_gpu_seq = (uint64_t)seq;
    g_al_last_gpu_tsc = now;
    __atomic_store_n(&g_al_lock, 0u, __ATOMIC_RELEASE);
}

static void antilag_on_flip_entry(uint64_t t_entry, uint64_t seq_prev, uint32_t label_entry, uint64_t due_flip)
{
    /* Measure pad_ENTER (before sleep!) -> flip_entry(N), so ren_cpu_ns never shrinks when we sleep */
    const uint64_t enter_t = __atomic_load_n(&g_al_last_enter_tsc, __ATOMIC_ACQUIRE);
    if (enter_t != 0 && t_entry >= enter_t)
    {
        const uint64_t cpu_ns = TSC_NS(enter_t, t_entry);
        if (cpu_ns >= 4000000ull && cpu_ns <= 25000000ull)
            g_al_ren_cpu_ns = (g_al_ren_cpu_ns * 7ull + cpu_ns) / 8ull;
    }

    if (g_al_slept_frame)
    {
        const bool past_grid = (due_flip == 0 || t_entry >= due_flip);
        if (g_al_gpu_bound_sleep && past_grid && seq_prev > 0 && (int32_t)(label_entry - (uint32_t)seq_prev) >= 0)
        {
            g_al_bubbles++;
            g_al_extra_margin_ns += 1000000ull;
            if (g_al_extra_margin_ns > 6000000ull)
                g_al_extra_margin_ns = 6000000ull;
        }
        else if (g_al_extra_margin_ns > 0)
        {
            g_al_extra_margin_ns = g_al_extra_margin_ns > 40000ull ? g_al_extra_margin_ns - 40000ull : 0;
        }
        g_al_slept_frame = false;
        g_al_gpu_bound_sleep = false;
    }
}

static void antilag_on_pad_pre(int32_t handle, bool menu_open)
{
    (void)handle;
    const uint64_t now = tsc();
    g_al_last_sleep_us = 0;

    if (!g_loop_ready || g_stopped || menu_open)
    {
        __atomic_store_n(&g_al_last_enter_tsc, now, __ATOMIC_RELEASE);
        return;
    }

    /* Debounce duplicate pad calls within 5 ms (never misses across flip_entry boundaries) */
    const uint64_t prev_wake = __atomic_load_n(&g_al_last_wake, __ATOMIC_ACQUIRE);
    if (prev_wake != 0 && now >= prev_wake && TSC_NS(prev_wake, now) < AL_DEBOUNCE_NS)
        return;

    /* Update pad-to-pad frame cadence EWMA */
    if (g_al_prev_enter != 0 && now > g_al_prev_enter)
    {
        const uint64_t ft_ns = TSC_NS(g_al_prev_enter, now);
        if (ft_ns >= 10000000ull && ft_ns <= 80000000ull)
            g_al_ft_ewma_ns = (g_al_ft_ewma_ns * 7ull + ft_ns) / 8ull;
    }
    g_al_prev_enter = now;
    __atomic_store_n(&g_al_last_enter_tsc, now, __ATOMIC_RELEASE);

    if (!__atomic_load_n(&g_al_on, __ATOMIC_ACQUIRE))
    {
        __atomic_store_n(&g_al_last_wake, now, __ATOMIC_RELEASE);
        return;
    }

    const uint64_t seq = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
    if (seq == 0)
    {
        __atomic_store_n(&g_al_last_wake, now, __ATOMIC_RELEASE);
        return;
    }

    /* Snapshot GPU timing state */
    while (__atomic_exchange_n(&g_al_lock, 1u, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
    const uint64_t gpu_seq = g_al_last_gpu_seq;
    const uint64_t gpu_tsc = g_al_last_gpu_tsc;
    const uint64_t gpu_dt_ns = g_al_gpu_dt_ns;
    __atomic_store_n(&g_al_lock, 0u, __ATOMIC_RELEASE);

    /* 1. Predicted GPU completion time of in-flight frame `seq` */
    uint64_t pred_gpu_done = 0;
    const uint32_t lbl_now = al_read_label();
    const int64_t in_flight = (int64_t)seq - (int64_t)lbl_now;
    if (in_flight >= 1 && gpu_seq != 0 && seq > gpu_seq && (seq - gpu_seq) <= 3 &&
        now >= gpu_tsc && TSC_NS(gpu_tsc, now) < 150000000ull &&
        gpu_dt_ns >= 5000000ull && gpu_dt_ns <= 100000000ull)
    {
        pred_gpu_done = gpu_tsc + NS_TO_TSC(gpu_dt_ns * (seq - gpu_seq));
    }

    /* 2. Limiter deadline for next flip (seq + 1) */
    uint64_t due_flip = 0;
    const uint64_t last_flip = __atomic_load_n(&g_last_flip_tsc, __ATOMIC_ACQUIRE);
    const uint64_t period = g_period_ticks;
    if (last_flip != 0 && period != 0 && now >= last_flip && TSC_NS(last_flip, now) < 150000000ull)
        due_flip = last_flip + period;

    /* Pick binding deadline and compute just-in-time wake */
    const bool gpu_binding = (pred_gpu_done > due_flip);
    const uint64_t target_flip = gpu_binding ? pred_gpu_done : due_flip;
    const uint64_t lead_ns = g_al_ren_cpu_ns + AL_BASE_MARGIN_NS + g_al_extra_margin_ns;
    const uint64_t lead_ticks = NS_TO_TSC(lead_ns);

    /* Cap sleep so Sim(N+1) always keeps >= AL_MIN_REMAIN_NS of the frame interval */
    uint64_t cap_ns = g_al_ft_ewma_ns > AL_MIN_REMAIN_NS ? (g_al_ft_ewma_ns - AL_MIN_REMAIN_NS) : 0ull;
    if (cap_ns > AL_MAX_SLEEP_NS)
        cap_ns = AL_MAX_SLEEP_NS;

    if (cap_ns > 0 && target_flip > lead_ticks && target_flip - lead_ticks > now)
    {
        uint64_t wake_tsc = target_flip - lead_ticks;
        const uint64_t max_wake = now + NS_TO_TSC(cap_ns);
        if (wake_tsc > max_wake)
            wake_tsc = max_wake;

        for (;;)
        {
            const uint64_t t = tsc();
            if (t >= wake_tsc || g_stopped || !__atomic_load_n(&g_al_on, __ATOMIC_ACQUIRE))
                break;
            if (gpu_binding && (int32_t)(al_read_label() - (uint32_t)seq) >= 0)
            {
                g_al_early_gpu_wakes++;
                break;
            }
            const uint64_t left_ns = TSC_NS(t, wake_tsc);
            if (left_ns > 1500000ull)
                usleep((unsigned)((left_ns - 1000000ull) / 1000ull));
            else
                __asm__ volatile("pause");
        }
        const uint64_t done_tsc = tsc();
        const uint64_t slept_ns = TSC_NS(now, done_tsc);
        g_al_last_sleep_us = slept_ns / 1000ull;
        __atomic_store_n(&g_al_last_wake, done_tsc, __ATOMIC_RELEASE);
        g_al_sleeps++;
        g_al_sleep_total_ns += slept_ns;
        g_al_slept_frame = true;
        g_al_gpu_bound_sleep = gpu_binding;
        if (gpu_binding)
            g_al_gpu_limited++;
        else
            g_al_fps_limited++;
    }
    else
    {
        __atomic_store_n(&g_al_last_wake, now, __ATOMIC_RELEASE);
    }
}

static void antilag_poll(void)
{
    const bool on = sw_on("/data/ps5-fg/switches/antilag");
    if (on != g_al_prev_on)
    {
        g_al_prev_on = on;
        g_al_extra_margin_ns = 0;
        __atomic_store_n(&g_al_on, on, __ATOMIC_RELEASE);
        flog("/data/ps5-fg/logs/ps5-worker.txt", "antilag: %s (analytical v3, /data/ps5-fg/switches/antilag)\n",
             on ? "ON" : "off");
    }
}

static void antilag_counters_append(void)
{
    flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
         "antilag: %s (v3) sleeps %llu (gpu %llu fps %llu) avg_sleep_us %llu | ren_cpu_us %llu gpu_dt_us %llu "
         "ft_us %llu margin_us %llu | early_wakes %llu bubbles %llu\n",
         g_al_on ? "ON" : "off", (unsigned long long)g_al_sleeps, (unsigned long long)g_al_gpu_limited,
         (unsigned long long)g_al_fps_limited,
         (unsigned long long)(g_al_sleeps ? (g_al_sleep_total_ns / 1000ull) / g_al_sleeps : 0ull),
         (unsigned long long)(g_al_ren_cpu_ns / 1000ull), (unsigned long long)(g_al_gpu_dt_ns / 1000ull),
         (unsigned long long)(g_al_ft_ewma_ns / 1000ull),
         (unsigned long long)((AL_BASE_MARGIN_NS + g_al_extra_margin_ns) / 1000ull),
         (unsigned long long)g_al_early_gpu_wakes, (unsigned long long)g_al_bubbles);
}
