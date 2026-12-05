/* early.inc - the early timing (included by loop_label_inline.inc): frame k's block runs in frame k's own command
 * stream, right after the game rendered frame k, instead of after frame k+1. Frame k's generated frames, and frame k,
 * reach the screen one base frame sooner (25 ms at 40 fps, 33 ms at 30).
 *
 * The late timing needs the extra frame for the CPU copy-in: block k could only run once the CPU had copied frame k
 * into the ring image, which it can only start after frame k is rendered. With the copy-in on the GPU (copyin.inc)
 * the block does it itself. What the hook of frame k puts after frame k's label, in this order:
 *   1. a wait for that label: the GPU does not start the block until frame k is fully rendered (the label's packet
 *      only writes when everything before it is done; the block's dispatches would otherwise start beside it);
 *   2. the copy-in, behind the copy flag (the ring image and the output set are free again, as in copyin.inc). There
 *      are two, one per game display buffer: which one frame k is in is only known in the hook (its flip argument);
 *   3. the chain, ending in the chain marker.
 * The worker builds all of it for frame k+1 as soon as frame k is published, before anything else it does for frame
 * k, so the block is ready long before the next hook. Two things are only known in the hook, after the game's
 * upscaler has run for frame k, and the hook decides them by not running the block (frame k is then shown on its own):
 *   - a menu (no new motion lately) or a camera cut - fg_hook_flags. MOTION and FSR3 show real frames there anyway;
 *   - the game's motion and depth descriptors: the chain was recorded with frame k-1's. Different ones (another render
 *     size, or targets that alternate between frames) would read the wrong frame, so the block is skipped (counted).
 * The worker then starts the generators' history over for the next block, which knows whether block k ran: the hook
 * of frame k has decided before frame k is published.
 *
 * Generators: MOTION and FSR3 (g_gen_early: their snapshot and UI mask take frame k's own). LSFG stays on the late
 * timing. /data/ps5-fg/switches/late (the menu's Frame timing row) picks the late timing, which has a frame of buffer that
 * smooths dips. A timing is taken when frame generation is armed (a change in between would leave one frame with two
 * blocks or none): a change of either pauses frame generation, and the
 * worker re-arms in the new timing a moment later. */

extern "C" void ps5vk_debug_gpu_barrier(VkDevice device, uint64_t *fence, uint32_t *last_value, uint32_t *rescues,
                                        bool *enabled);
static VkCommandBuffer g_early_wcmd = VK_NULL_HANDLE;  /* the label wait (no dispatches, no tables) */
static VkCommandBuffer g_early_ccmd[CMD_RING][2] = {}; /* the copy-ins, kept like the chain's */
static bool g_early_ok = false;
static volatile uint32_t *g_early_dummy = nullptr; /* where the pieces before the chain write their end marker */
static uint64_t g_early_blocks = 0, g_early_fails = 0, g_early_arms = 0, g_early_ring_busy = 0;
static uint64_t g_early_skip_rereg = 0, g_early_skip_menu = 0, g_early_skip_cut = 0, g_early_skip_desc = 0;
static uint64_t g_early_restarts = 0, g_early_switches = 0;
#define EARLY_LOG PS5FG_LOG_DIR "/ps5-worker.txt"

static void early_init(void)
{
    VkCommandBuffer cmds[1 + CMD_RING * 2] = {};
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = g_pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1 + CMD_RING * 2;
    const VkResult r = g_vkdevice && g_pool ? vkAllocateCommandBuffers(g_vkdevice, &ai, cmds) : VK_ERROR_UNKNOWN;
    if (r == VK_SUCCESS)
    {
        g_early_wcmd = cmds[0];
        for (int i = 0; i < CMD_RING; i++)
            g_early_ccmd[i][0] = cmds[1 + 2 * i], g_early_ccmd[i][1] = cmds[2 + 2 * i];
    }
    /* the label's page: label 0, copy flag 64, chain marker 128, the early snapshot's marker 192 */
    g_early_dummy = (volatile uint32_t *)((volatile uint8_t *)g_label + 256);
    g_early_ok = r == VK_SUCCESS && g_ci_ready && g_label != nullptr;
    /* the device's fence, if the CPU can read it (the sharpened real frame's early copy) */
    {
        uint64_t f = 0;
        uint32_t lv = 0, rs = 0;
        bool en = false;
        if (g_vkdevice)
            ps5vk_debug_gpu_barrier(g_vkdevice, &f, &lv, &rs, &en);
        void *s0 = nullptr, *e0 = nullptr;
        uint32_t prot = 0;
        if (f && sceKernelQueryMemoryProtection && sceKernelQueryMemoryProtection((void *)(uintptr_t)f, &s0, &e0, &prot) == 0 &&
            (prot & 1u))
            g_lat_fence = (volatile uint32_t *)(uintptr_t)f;
        flog(EARLY_LOG, "early: the device's fence %#llx %s\n", (unsigned long long)f,
             g_lat_fence ? "readable: a sharpened real frame is copied as soon as it is sharpened" : "not readable");
    }
    flog(EARLY_LOG, "early: %s (%d)\n",
         g_early_ok ? "ready - with MOTION or FSR3, frame k's block runs right after frame k" : "UNAVAILABLE - the late timing",
         (int)r);
}

/* the generator picked runs in the early timing: MOTION or FSR3, not LSFG */
static bool early_generator(void)
{
#if G6_MVFG
#if G6_FSR3
    if (g_fsr3_on)
        return g_fsr3_ready;
#endif
    return g_fg_on && g_fg_ready;
#else
    return false;
#endif
}

/* the timing frame generation is armed with: early when asked for and possible */
static bool early_possible(void)
{
    return g_early_want && g_early_ok && g_ci_ready && g_ci_on && early_generator();
}

/* the generators start their history over: the block of the frame before did not run */
static void early_restart_history(void)
{
#if G6_MVFG
    g_fg_last_seq = ~0ull;
#if G6_FSR3
    g_fsr3_last_seq = ~0ull;
#endif
#endif
    g_early_restarts++;
}

/* one piece before the chain: a copy from src into the ring image (none: an empty piece, for its wait alone), behind a
 * wait for *wait >= value. Its words, 0 when it could not be built. */
static uint32_t early_piece(VkCommandBuffer cmd, uint32_t *dst, uint32_t max, const void *src, void *frame,
                            const volatile void *wait, uint32_t value, uint64_t k)
{
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    if (cmd == VK_NULL_HANDLE || vkResetCommandBuffer(cmd, 0) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS)
        return 0;
    const bool ok = !src || ci_copy(cmd, src, frame);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS || !ok)
        return 0;
    (void)k;
    return ps5vk_ps5_build_inline(cmd, dst, max, (const void *)wait, value, (uint32_t *)g_early_dummy, 0);
}

/* the worker, as soon as frame k-1 is published: frame k's block, all of it, into its slot. False: no block for
 * frame k (it is then shown on its own, straight from the game's buffer). */
static bool early_build(uint64_t k, uint32_t gens)
{
    chain_slot &s = g_slots[k % 3];
    __atomic_store_n(&s.state, SLOT_NONE, __ATOMIC_RELEASE);
#if G6_MVFG
    const bool lh_ok = lsfg_hdr_prepare(gens, (uint32_t)(k & 1));
#endif
    void *frame = g_backend->FrameMapped(); /* frame k's ring image, before the generator moves on */
    const uint32_t target = (uint32_t)(k & 1);
    const uintptr_t g0 = (uintptr_t)game_buf(0), g1 = (uintptr_t)game_buf(1);
    if (!frame || !g0 || !g1)
        return false;
    if (!copyin_ring_free(frame, k))
    {
        g_early_ring_busy++; /* after a reset the image still belongs to a later frame: shown on its own */
        return false;
    }
    s.lw_words = early_piece(g_early_wcmd, s.lw, EARLY_LW_MAX, nullptr, nullptr, g_label, (uint32_t)k, k);
    s.cp_words[0] = early_piece(g_early_ccmd[k % CMD_RING][0], s.cp[0], EARLY_CP_MAX, (const void *)g0, frame,
                                g_copy_flag, (uint32_t)k, k);
    s.cp_words[1] = early_piece(g_early_ccmd[k % CMD_RING][1], s.cp[1], EARLY_CP_MAX, (const void *)g1, frame,
                                g_copy_flag, (uint32_t)k, k);
    s.cp_src[0] = g0;
    s.cp_src[1] = g1;
    if (!s.lw_words || !s.cp_words[0] || !s.cp_words[1])
    {
        g_early_fails++;
        return false;
    }
#if G6_MVVIEW
    /* the descriptors the generators record with (mv_snapshot: the game's last upscaler call, frame k-1's): the hook
     * compares frame k's own with them */
    {
        uint32_t words[3][8];
        uint64_t in[22];
        if (mv_snapshot(words, in))
            memcpy(s.mv, words, sizeof(s.mv));
        else
            memset(s.mv, 0, sizeof(s.mv));
    }
#endif
#if G6_MVFG
    const int ring_idx = post_rcas_ring_slot(frame);
#endif
    int post_slot = -1;
    uint32_t post_disp = 0; /* the sharpening's dispatches at the chain's start */
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkCommandBuffer const cmd = g_cmd_ring_ok && g_cmd_ring_on ? g_cmds[k % CMD_RING] : g_cmd;
    if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS)
        return false;
#if G6_MVFG
    g_gen_early = true;
    {
        /* the sharpening pass, once (post_rcas.inc), before the generator, as in the late timing */
        const chain_slot &ps = g_slots[(k - 1) % 3];
        const bool prev_ran = ps.seq == k - 1 && __atomic_load_n(&ps.state, __ATOMIC_ACQUIRE) == SLOT_CALLED;
#if G6_FSR3
        const bool gen_fsr3 = g_fsr3_on && g_fsr3_ready;
#else
        const bool gen_fsr3 = false;
#endif
        post_disp = g_post_dispatches;
        post_slot = post_rcas_once(cmd, k, ring_idx, gen_fsr3, !gen_fsr3 && g_fg_on && g_fg_ready && !g_fg_copy, prev_ran);
        post_disp = post_slot >= 0 ? g_post_dispatches - post_disp : 0u;
    }
#if G6_FSR3
    const bool has_gens = (g_fsr3_on && g_fsr3_ready)
                              ? (fsr3_record(cmd, k, gens, target) && (g_fg_copy || lh_ok))
                              : (g_fg_ready && g_fg_copy ? mvfg_record(cmd, k, gens, target)
                                                         : (g_fg_on && mvfg_record(cmd, k, gens, target)));
    g_fsr3_post_pre = false;
#else
    const bool has_gens = (g_fg_ready && g_fg_copy) || g_fg_on ? mvfg_record(cmd, k, gens, target) : false;
#endif
    g_fg_post_pre = false;
    g_gen_early = false;
    if (post_slot < 0)
        post_slot = post_rcas_record(cmd, k, ring_idx, has_gens ? gens : 0u, target);
#else
    const bool has_gens = false;
#endif
#if G6_MVVIEW
    mvview_record(cmd, k, g_inline_misses);
#endif
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
        return false;
    /* the chain waits for nothing itself: the pieces before it, in the same stream, did */
    const uint32_t n = ps5vk_ps5_build_inline(cmd, s.buf, INLINE_MAX_WORDS, nullptr, 0, (uint32_t *)g_chain_marker,
                                              (uint32_t)k);
    if (n == 0)
    {
        g_build_fails++;
        return false;
    }
    /* the sharpening's dispatches are the chain's first: the fence value after the last of them (present_frame_job
     * copies the sharpened real frame from then on). me_barrier.h's RELEASE_MEM of a dispatch's barrier. */
    s.post_fence = 0;
    for (uint32_t i = 0, seen = 0; post_disp && g_lat_fence && i + 6 <= n; i++)
        if (s.buf[i] == 0xc0064900u && s.buf[i + 1] == 0x0000c52du && s.buf[i + 2] == 0x20000000u &&
            s.buf[i + 3] == (uint32_t)(uintptr_t)g_lat_fence && s.buf[i + 4] == (uint32_t)((uint64_t)(uintptr_t)g_lat_fence >> 32) &&
            ++seen == post_disp)
        {
            s.post_fence = s.buf[i + 5];
            break;
        }
    s.seq = k;
    s.words = n;
    s.gens = has_gens ? gens : 0;
    s.frame = frame;
    s.target = target;
    s.post_slot = post_slot;
    copyin_set_mode(k, CI_GPU);
    __atomic_store_n(&s.state, SLOT_READY, __ATOMIC_RELEASE);
    g_ci_blocks++;
    g_early_blocks++;
    copyin_release(k); /* the copy flag, as for the late timing's GPU copy-in */
    if (g_early_blocks <= 4)
        flog(EARLY_LOG, "early: frame %llu block %u + %u + %u words (gens %u)\n", (unsigned long long)k, s.lw_words,
             s.cp_words[0], n, s.gens);
    return true;
}

/* the hook of frame n, after its label: frame n's block (label wait, the copy-in of buffer `buf`, the chain) - or none,
 * the slot marked missed, where frame n is a menu or a cut frame or the block was recorded for other targets */
static void early_into(void *cb, const uint32_t *label, uint64_t n, uint64_t buf)
{
    if (!g_inline_on || cb == nullptr || !sceAgcCbNop)
        return;
#if G6_MVFG
    const uint32_t flags = fg_hook_flags(); /* this frame's: its upscaler has run by now */
#else
    const uint32_t flags = 0;
#endif
    chain_slot &s = g_slots[n % 3];
    int ready = SLOT_READY;
    if (s.seq != n || !__atomic_compare_exchange_n(&s.state, &ready, SLOT_CALLED, false, __ATOMIC_ACQ_REL,
                                                      __ATOMIC_ACQUIRE))
    {
        g_inline_misses++;
        EV("%llu ms: miss in the hook (early): block %llu not ready (slot seq %llu state %d, worker done %llu)\n",
           (unsigned long long)ev_ms(), (unsigned long long)n, (unsigned long long)s.seq, (int)s.state,
           (unsigned long long)g_worker_done);
        return;
    }
    const auto skip = [&](uint64_t &count) {
        count++;
        __atomic_store_n(&s.state, SLOT_MISSED, __ATOMIC_RELEASE);
    };
    if (flags & 1u)
        return skip(g_early_skip_menu);
    if (flags & 2u)
        return skip(g_early_skip_cut);
#if G6_MVVIEW
    /* the game's descriptors for frame n, from its upscaler call on this thread just before: the ones the chain was
     * recorded with, or it would read another frame's motion */
    if (memcmp(s.mv, (const void *)g_mv_words, sizeof(s.mv)) != 0)
    {
        if (g_early_skip_desc < 3)
            EV("%llu ms: early block %llu skipped: the game's motion / depth descriptors changed since it was built\n",
               (unsigned long long)ev_ms(), (unsigned long long)n);
        return skip(g_early_skip_desc);
    }
#endif
    const uint32_t b = (uint32_t)(buf & 1u);
    if ((uintptr_t)game_buf(b) != s.cp_src[b])
        return skip(g_early_skip_rereg); /* new display buffers since the block was built: its copy reads the old one */
    agc_cb_head *const c = (agc_cb_head *)cb;
    if (!g_layout_checked)
    {
        g_layout_checked = true;
        if (c->up != label + 8 || c->bottom > c->up || c->up > c->down)
        {
            g_inline_on = false;
            g_inline_bad++;
            __atomic_store_n(&s.state, SLOT_MISSED, __ATOMIC_RELEASE);
            return;
        }
    }
    const uint32_t words = s.lw_words + s.cp_words[b] + s.words;
    uint32_t *const p = sceAgcCbNop(cb, words);
    const int64_t delta = p ? (int64_t)(c->up - p) : -1;
    if (g_nop_delta == 0)
        g_nop_delta = delta;
    if (!p || (delta != (int64_t)words && delta != (int64_t)words + 1))
    {
        /* not what this code expects of sceAgcCbNop: leave its NOP (harmless) and stop inlining */
        g_inline_on = false;
        g_inline_bad++;
        __atomic_store_n(&s.state, SLOT_MISSED, __ATOMIC_RELEASE);
        return;
    }
    memcpy(p, s.lw, (size_t)s.lw_words * sizeof(uint32_t));
    memcpy(p + s.lw_words, s.cp[b], (size_t)s.cp_words[b] * sizeof(uint32_t));
    memcpy(p + s.lw_words + s.cp_words[b], s.buf, (size_t)s.words * sizeof(uint32_t));
    if (delta == (int64_t)words + 1)
        p[words] = 0xffff1000u; /* a one-word type-3 NOP for the extra word */
    g_inline_calls++;
    g_inline_words += words;
}

/* the worker, early timing: frame k was published (its block, built at frame k-1, ran or was skipped in the hook) */
static void early_frame(const label_slot &f, uint64_t k, bool first, uint32_t gens)
{
    chain_slot &s = g_slots[k % 3];
    const int st = __atomic_load_n(&s.state, __ATOMIC_ACQUIRE);
    const bool block = !first && s.seq == k && st != SLOT_NONE;
    const void *src = (const void *)(uintptr_t)game_buf(f.buf);
    if (!block || !src)
    {
        /* no block for this frame (the first after arming, generation off, or not built): shown straight from the
         * game's buffer. The ring has no frame k. */
        int ready = SLOT_READY;
        if (s.seq == k)
            (void)__atomic_compare_exchange_n(&s.state, &ready, SLOT_MISSED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        direct_frame(f, k);
        if (g_backend)
            g_backend->Reset();
    }
    /* block k did not run (skipped or missed by the hook, or none): the next one starts the generators' history over -
     * the hook of frame k has decided by now */
    if (!block || !src || st != SLOT_CALLED)
        early_restart_history();
    /* frame k+1's block first: the next hook is a frame away */
    if (!g_stopped && gens > 0 && g_inline_on && sceAgcCbNop && g_copy_flag)
        (void)early_build(k + 1, gens);
#if G6_MVFG
    es_build(k + 2); /* after block k+1: recorded in the order they run (block k+1, then frame k+2's snapshot) */
#endif
    if (!block || !src)
    {
        request_counters();
        return;
    }
    /* queued before its frame is done: the present thread waits for the label itself (present_frame_job), so the
     * real frame's early copy starts the moment it lands, not after a hand-off from here */
    frame_job job{f, k, s.target, s.frame, true, s.post_slot, true};
    job.post_fence = s.post_fence;
    job.label_wait = g_lat_labelwait_on;
    if (!job.label_wait && f.label)
        (void)wait_label(f.label);
    queue_frame_job(job);
    if (job.label_wait && f.label)
        (void)wait_label(f.label);
#if G6_MVFG
    lsfg_hdr_check(g_flips, k, s.target, src);
#endif
    worker_frame_tail(gens, true, 0, 0);
}

/* the live switch and the generator: a timing other than the one armed with pauses, the worker re-arms in the new one */
static void early_poll(void)
{
    g_lat_precopy_on = !sw_on("/data/ps5-fg/switches/noprecopy");
    g_lat_drop_on = !sw_on("/data/ps5-fg/switches/nodrop");
    g_late_drop_on = !sw_on("/data/ps5-fg/switches/nolatedrop");
    g_cp_on = !sw_on("/data/ps5-fg/switches/onecopy");
    {
        const bool lw = !sw_on("/data/ps5-fg/switches/nolabelwait"), sp = !sw_on("/data/ps5-fg/switches/nospin"),
                   dp = !sw_on("/data/ps5-fg/switches/nodisp"), rot = sw_on("/data/ps5-fg/switches/rotate");
        static int s_logged = -1;
        const int bits = (lw ? 1 : 0) | (sp ? 2 : 0) | (dp ? 4 : 0) | (rot ? 8 : 0) |
                         (g_cp_on ? 32 : 0) | (g_lat_precopy_on ? 64 : 0) | (g_lat_drop_on ? 128 : 0) |
                         (g_late_drop_on ? 256 : 0);
        g_lat_labelwait_on = lw, g_lat_spin_on = sp, g_lat_disp_on = dp, g_buf_rotate = rot;
        if (bits != s_logged)
        {
            s_logged = bits;
            flog(EARLY_LOG, "live: latency changes - three-core copies %s, early copy %s, queued-pair drop %s (late "
                            "timing %s), own label wait %s, spinning waits %s, DISP %s, buffers %s\n",
                 g_cp_on ? "on" : "OFF", g_lat_precopy_on ? "on" : "OFF", g_lat_drop_on ? "on" : "OFF",
                 g_late_drop_on ? "on" : "OFF",
                 lw ? "on" : "OFF", sp ? "on" : "OFF", dp ? "on" : "OFF", rot ? "fixed rotation" : "free shown longest ago");
        }
    }
    const bool want = !sw_on("/data/ps5-fg/switches/late");
    if (want != g_early_want)
    {
        g_early_want = want;
        flog(EARLY_LOG, "live: timing %s\n",
             want ? "early with MOTION and FSR3 (each block right after its own frame)" : "late (/data/ps5-fg/switches/late)");
    }
    if (!g_stopped && g_early != early_possible())
    {
        g_early_switches++;
        flog(EARLY_LOG, "live: timing now %s (pausing to re-arm)\n", early_possible() ? "early" : "late");
        fg_pause("the timing changed");
    }
}

static void early_counters_append(void)
{
    flog(PS5FG_LOG_DIR "/ps5-lsfg-run.txt",
         "early: %s (wanted %s, ready %d, armed %llu times, switches %llu) | blocks %llu fails %llu ring_busy %llu | "
         "skipped: menu %llu cut %llu descriptors %llu re-registered %llu | history restarts %llu\n",
         g_early ? "ON" : "off (late timing)", g_early_want ? "yes" : "no (/data/ps5-fg/switches/late)", (int)g_early_ok,
         (unsigned long long)g_early_arms, (unsigned long long)g_early_switches, (unsigned long long)g_early_blocks,
         (unsigned long long)g_early_fails, (unsigned long long)g_early_ring_busy, (unsigned long long)g_early_skip_menu,
         (unsigned long long)g_early_skip_cut, (unsigned long long)g_early_skip_desc,
         (unsigned long long)g_early_skip_rereg, (unsigned long long)g_early_restarts);
    double avg[2], held[2];
    for (int e = 0; e < 2; e++)
    {
        avg[e] = g_lat_n[e] ? (double)g_lat_ns[e] / 1e6 / (double)g_lat_n[e] : 0.0;
        held[e] = g_lat_n[e] ? (double)g_lat_extra[e] / (double)g_lat_n[e] : 0.0;
    }
    flog(PS5FG_LOG_DIR "/ps5-lsfg-run.txt",
         "latency: a real frame's flip into VideoOut after its frame was done - early %.2f ms avg, %.2f max (%llu "
         "frames), late %.2f ms avg, %.2f max (%llu frames) | flips queued beyond the job's own: early %.2f, late %.2f "
         "| real frame copied while the block ran %llu, sharpened %llu (%s), no buffer free yet %llu | queued pairs "
         "dropped %llu (%s), late timing %llu (%s) | "
         "frame copies on %u cores %llu, alone %llu (%s) | usleep(500) slept %.0f us avg\n"
         "latency to the screen (VideoOut's flip status): early %.2f ms avg, %.2f max (%llu), late %.2f ms avg, %.2f max "
         "(%llu) | readings not counted %llu, flips shown before a look %llu\n",
         avg[1], (double)g_lat_max[1] / 1e6, (unsigned long long)g_lat_n[1], avg[0], (double)g_lat_max[0] / 1e6,
         (unsigned long long)g_lat_n[0], held[1], held[0], (unsigned long long)g_lat_precopied,
         (unsigned long long)g_lat_precopied_post, g_lat_precopy_on ? "on" : "OFF: /data/ps5-fg/switches/noprecopy",
         (unsigned long long)g_lat_no_buf, (unsigned long long)g_early_drops,
         g_lat_drop_on ? "on" : "OFF: /data/ps5-fg/switches/nodrop", (unsigned long long)g_late_drops,
         g_late_drop_on ? (late_hook_drains() ? "on; FSR3 drains in the hook" : "on") : "OFF: /data/ps5-fg/switches/nolatedrop",
         CP_HELPERS + 1u, (unsigned long long)g_cp_parallel,
         (unsigned long long)g_cp_alone, !g_cp.ready ? "helpers did not start" : g_cp_on ? "on" : "OFF: /data/ps5-fg/switches/onecopy",
         g_lat_naps ? (double)g_lat_nap_ns / 1e3 / (double)g_lat_naps : 0.0,
         g_ls_n[1] ? (double)g_ls_ns[1] / 1e6 / (double)g_ls_n[1] : 0.0, (double)g_ls_max[1] / 1e6,
         (unsigned long long)g_ls_n[1], g_ls_n[0] ? (double)g_ls_ns[0] / 1e6 / (double)g_ls_n[0] : 0.0,
         (double)g_ls_max[0] / 1e6, (unsigned long long)g_ls_n[0], (unsigned long long)g_ls_bad,
         (unsigned long long)g_ls_missed);
}
