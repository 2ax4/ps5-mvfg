/* loop_label_inline.inc (from loop_label_multi_3thread.inc) - the frame loop with 1 or 2 generated frames per real frame (2026-11-28, "40->120").
 * Staged as /tmp/loop_label.inc by setup.sh when G6_MULTIGEN=1; loop_label_paced.inc (item 15, the proven
 * 30->60 loop) stays the default. Same design as the paced loop (HANDOFF items 11-15), generalised:
 *  - before arming, module_start times the display's vblank on the game's handle (measure_refresh):
 *    ~120 Hz -> 2 generated per real (t = 1/3, 2/3) at a 40 fps base; ~60 Hz -> 1 (t = 1/2) at 30 fps.
 *    The hook's limiter period is (gens + 1) vblanks, so each real frame and each generated one is on
 *    screen for exactly one vblank: gen 1/3, gen 2/3, real (or gen 1/2, real). Never shorter than the frame the
 *    game is timed for (game_fps_read, 2026-12-01): as shipped that is 30 fps, and faster it ran too fast.
 *  - the SetFlip hook keeps the limiter + display back-pressure (VideoOut holding > gens + 1 of our flips)
 *    and replaces the game's flip with a colour flush + a "frame N rendered" label in its own DCB.
 *  - THE GATE (gens 2): the hook holds the game's NEXT frame (its DCB is submitted after the hook returns)
 *    until the worker has submitted the chain for the previous frame, so our chain runs on the GPU right
 *    after that frame instead of queueing ~20 ms behind the next one (the "chain ~22 ms" of items 12-15).
 *    Bounded (12 ms); 8 timeouts in a row turn it off for the session (counted).
 *  - the worker records the chain BEFORE the label arrives (Record touches no pixels), so after the label
 *    only the copy-in and the submit stand between the game's frame and our chain.
 *  - presentation: our 4 registered buffers in rotation; before writing one, wait until VideoOut shows
 *    neither it nor a queued flip of it (the per-buffer guard: its last flip must be older than the one on
 *    screen). 3 flips per frame need that; the paced loop's two fixed pairs only fit 2.
 *  - even pacing (2026-12-04, automatic): when the game runs slower than the display needs, each block's frames are
 *    spread evenly over its real-frame interval (30 -> 90 shows 90 Hz on a VRR TV, 33 -> 99 shows 99); see "even
 *    pacing" at pace_gap_ticks. A game that fills the display (40 -> 120) keeps the vblank spacing.
 *  - pause/stop restore the game's own flip rate (the period's vblanks - 1: 1 = 30 at 60 Hz, 2 = 40 at 120 Hz). */

#include <sys/stat.h>

#define FLIP_RING 16
struct label_slot
{
    uint64_t handle, buf, mode, arg;
    uint32_t label;
    bool gpu_flip; /* gens 0, nothing of ours on top: the game's own flip went into its DCB (off_direct_ok) */
};
static label_slot g_lslots[FLIP_RING];
static volatile uint64_t g_worker_done = 0; /* the last seq the worker finished (worker writes) */
static volatile uint32_t *g_label = nullptr; /* GPU-written: seq of the latest fully rendered frame */
static uint64_t g_label_wait_ns = 0, g_label_timeouts = 0, g_real_flips = 0, g_real_only = 0;
static uint64_t g_label_fallbacks = 0;
static int32_t g_last_real_rc = 0;
static uint64_t g_arms = 1, g_pauses = 0, g_real_fallback_flips = 0;
/* diagnostic (final-1160 build 11): a trace of the pacing anomalies behind the dropped frames, with times, in
 * /data/ps5-fg/logs/ps5-fg-events.txt (at most 4000 lines a session; nothing is written while all is well) */
static uint64_t g_ev_n = 0, g_late_blocks = 0;
static uint64_t ev_ms(void) { return g_loop_start_tsc ? TSC_NS(g_loop_start_tsc, tsc()) / 1000000ull : 0; }
#define EV(...)                                                                                                        \
    do                                                                                                                 \
    {                                                                                                                  \
        if (g_ev_n < 4000)                                                                                             \
        {                                                                                                              \
            g_ev_n++;                                                                                                  \
            flog("/data/ps5-fg/logs/ps5-fg-events.txt", __VA_ARGS__);                                                              \
        }                                                                                                              \
    } while (0)

/* ---- display pacing (items 14-15) + the multi-generation settings ---- */
extern "C" int32_t sceVideoOutGetFlipStatus(int32_t handle, uint64_t status[16]);
extern "C" int32_t sceVideoOutWaitVblank(int32_t handle);
extern "C" uint64_t sceKernelGetTscFrequency(void);
#define VO_FLIP_QUEUE_FULL ((int32_t)0x80290012)
static uint64_t g_tsc_hz = 1596300119ull;       /* replaced by the kernel's figure */
static uint64_t g_period_ticks = 53210004ull;   /* the base frame period; measure_refresh sets it */
static uint64_t g_vblank_ticks = 26605002ull;   /* one vblank, measured */
static volatile uint32_t g_gens = 1;            /* generated frames per real frame: 1 or 2 */
static int32_t g_refresh_rc = -99;              /* sceVideoOutWaitVblank's rc during the measurement */
static uint64_t g_bp_waits = 0, g_bp_wait_ns = 0;        /* hook back-pressure */
static uint64_t g_guard_waits = 0, g_guard_timeouts = 0; /* worker per-buffer guard */
static uint64_t g_game_gaps = 0;                         /* the hook's "game gap" events (timeline.inc) */
static volatile int32_t g_game_flip_mode = -1;           /* the game's sceAgcDcbSetFlip mode, last seen (timeline.inc) */
static uint64_t g_flip_retries = 0;
static int64_t g_pending_max = 0;
/* the gate */
static volatile uint64_t g_chain_gate = 0; /* the last seq whose chain is submitted (or that has none) */
/* off by default since run fg120-run2: with the GPU saturated it never opened in time (40 waits, 40 timeouts)
 * and only cost the game 12 ms per try; the directory /data/ps5-fg/switches/gate turns it on (polled live) */
static volatile bool g_gate_on = false;
static bool g_gate_wanted = false;
/* the live generation count: /data/ps5-fg/switches/gens0|gens1 override measure_refresh's choice (g_gens_auto) */
static uint32_t g_gens_auto = 1;
/* 30 -> 60 live on a 120 Hz output. Mode 30 -> 60 picked while the output runs at 120 Hz and the game's frame
 * step is one this build knows (stock: timed for 30; patched: it measures its frame time - 30 fps is its right speed
 * either way): one generated frame per real one, each
 * frame held for 2 vblanks (VideoOut's flip rate 1), the limiter at 4 vblanks - an even 60 on screen with no new
 * output mode and no game code rewritten. Back to any other mode: flip rate 0 and the usual period. */
static volatile bool g_hold2 = false;
static uint64_t g_hold2_changes = 0;
static int g_launch_mode = -1; /* the Mode row at the first poll: the launch's (our frame-rate patch or not) */
static uint64_t g_gens_changes = 0;
extern "C" void ps5vk_ps5_set_flags(VkDevice device, uint32_t flags); /* patch_driver_ps5flags.py */
static uint32_t g_driver_flags = 0;
/* the live A/B /data/ps5-fg/switches/hidegens: the chains keep running inline, only the real frames are shown - artifacts
 * that stay come from the inline chain disturbing the game, artifacts that go are LSFG's interpolation */
static volatile bool g_hide_gens = false;
/* 2026-12-03: no generated frames (Mode OFF, UNLOCKED, /data/ps5-fg/switches/gens0) and nothing of ours drawn over the picture
 * (menu closed, stats overlay off, no capture): the hook lets the game's own flip into its DCB after our label, so the
 * GPU flips the game's buffer the moment the frame is done - as the game does without us. Before, every such frame
 * waited for its label on the worker, was CPU-copied into one of our buffers (~4.6 ms of flush + stream for a 4K
 * frame) and flipped from the present thread: ~5 ms later on screen and a core busy for it. The game's buffers are
 * in the registered set (the reghook appends ours after them, same handle, same indices), and its flip packet is the
 * one the pause already passes through. /data/ps5-fg/switches/off-copy (opt-out, live) goes back to the copy. */
static volatile bool g_off_direct = true;
static bool g_off_direct_logged = false;
static bool g_off_prev_gpu = false; /* the hook: the last published frame was flipped by the GPU */
static uint64_t g_off_gpu_flips = 0, g_off_copied = 0, g_off_switches = 0, g_off_waits_present = 0;
/* the frame capture: when /data/ps5-fg/switches/capture appears, the present thread writes everything it shows for the next
 * CAPTURE_FRAMES frames (gen 1/3, gen 2/3, real - or gen 1/2, real at 30 -> 60 - as tiled 64KB_R_X, the display layout) to
 * /data/ps5-fg/captures/ps5-cap-NN-<seq>-<kind>.raw, with /data/ps5-fg/captures/ps5-cap-index.txt; native/tools/detile_frames.py turns them
 * into PNGs. Once per appearance of the flag (remove it and make it again for another capture). */
#define CAPTURE_FRAMES 3
/* 2026-12-01: the capture is staged. Written straight to /data from the present thread, each image stalled the loop
 * for about a second, the blocks after the first came out real-only, and a set (real j-1, the two generated frames,
 * real j) was rarely complete. Now the four images are copied into the calibration capture's frame buffers
 * (mvcalib.inc: allocated once, on the first capture) as they are shown, and written only when the set is complete.
 * CAPTURE_TRIES: blocks to wait for a block with two generated frames after a real one before giving up. */
#define CAPTURE_TRIES 200
static int g_cap_have = 0;        /* images of the set so far: 1 = real j-1, 2/3 = + gen 1/2, CAP_COMPLETE = all */
#define CAP_COMPLETE 100          /* real j-1, the block's generated frames (1 or 2) and real j are staged */
static uint64_t g_cap_seq0 = 0;   /* j-1 */
static uint64_t g_cap_set_seq = 0; /* the complete set handed to the writer thread: j, its gens and target */
static uint32_t g_cap_set_gens = 0, g_cap_set_target = 0;
static uint32_t g_cap_set_keep = 0; /* of them, staged (V0.10 TEST 5G: 1 of 2 when there is room for 3 images only) */
static volatile int g_capture_left = 0;
static volatile int g_ui_real_left = 0; /* uicap: real frames captured alongside /data/ps5-fg/switches/ui-capture */
static bool g_capture_flag_seen = false;
static uint64_t g_capture_index = 0;
static uint64_t g_gate_waits = 0, g_gate_wait_ns = 0, g_gate_timeouts = 0, g_gate_run = 0;
/* 8 timeouts in a row turn the gate off for 2 s, then it tries again (run fg120-run1: it timed out on the
 * first 8 frames, while the GPU was saturated, and stayed off for the rest of the session) */
static uint64_t g_gate_off_until = 0, g_gate_rearms = 0;
/* the per-buffer guard */
static uint64_t g_vo_flips = 0;                              /* flips we submitted (ok) while armed */
static int64_t g_buf_last[4] = {-1000, -1000, -1000, -1000}; /* the flip number that last showed each buffer */
static uint64_t g_gen_made[3] = {0, 0, 0}; /* frames by how many generated frames they showed */

/* item 50: ONE COMMAND BUFFER PER BLOCK IN FLIGHT. ps5vk writes each dispatch's descriptor tables into the command
 * buffer's table chunks, and a reset starts the next recording at the first chunk again ("submission is
 * synchronous", ps5vk_cmd_buffer.c). An inline block is not: block k runs on the GPU after the game's frame k+1, long
 * after the worker re-recorded the single g_cmd for frame k+1 - so block k ran with block k+1's TABLES (the wrong ring
 * images for LSFG; mvcalib's slot 0 never written and its frames off by one, item 48). With a ring of CMD_RING, block
 * k's command buffer is reset only for block k + CMD_RING, after the ring waits have seen block k's marker.
 * /data/ps5-fg/switches/onecmd goes back to the single g_cmd (the A/B, live). */
#define CMD_RING 8
static VkCommandBuffer g_cmds[CMD_RING] = {};
static bool g_cmd_ring_ok = false;
static volatile bool g_cmd_ring_on = true;
static uint64_t g_cmd_ring_switches = 0;
/* the timing (early.inc): frame k's block right after frame k (early), or after frame k+1 (late). g_early is set from
 * early_possible() each time frame generation is armed; /data/ps5-fg/switches/late, or a generator the early timing does not
 * know, picks the late one */
static volatile bool g_early = false;
static volatile bool g_early_want = true;
/* the early timing's present: the real frame copied while our block runs (/data/ps5-fg/switches/noprecopy: after it), and a pair
 * queued behind the screen dropped once (/data/ps5-fg/switches/nodrop: kept) - both live */
static volatile bool g_lat_precopy_on = true, g_lat_drop_on = true;
/* each latency change on its own, live (early_poll), for A/B tests: the present thread's own label wait
 * (/data/ps5-fg/switches/nolabelwait), the spinning waits (/data/ps5-fg/switches/nospin), the flip-status reads behind DISP
 * (/data/ps5-fg/switches/nodisp), the free buffer shown longest ago (/data/ps5-fg/switches/rotate: a fixed rotation) */
static volatile bool g_lat_labelwait_on = true, g_lat_spin_on = true, g_lat_disp_on = true, g_buf_rotate = false;
/* the stats overlay's LAG row: the last second's average, real frame done on the GPU -> its flip into VideoOut (ms,
 * rounded; -1 none yet) - present_now updates it, the menu thread reads it */
static volatile int g_lat_recent_ms = -1;
static volatile int g_lat_screen_ms = -1; /* the same to the frame shown (VideoOut's flip status), -1: not known */
/* the device's fence (every dispatch's barrier writes it a rising value when the dispatch is over), when the CPU can
 * read it: the present thread waits on it for the block's sharpened real frame (early.inc) */
static volatile uint32_t *g_lat_fence = nullptr;

/* ---- the /data switches, cached (2026-11-30, base PS5 4.51: a stat on /data now and then takes 100-200 ms, and the
 * worker did ~20 of them every 0.5 s plus the counters file every 120 frames - each stall held up every frame behind
 * it: a hitch, or "worker too far behind" and a pause). The housekeeping thread stats every switch seen so far every
 * 250 ms, writes the ones the menu set, and writes the counters file; the worker only reads the cache. A switch looked
 * up for the first time is stat'ed once, right there. */
#define SW_MAX 192 /* ~54 fixed switches + one for each usable XML patch entry (menu.inc: MX_MAX 64) + room */
struct sw_ent
{
    char path[64];
    volatile int on;
    volatile int want; /* -1: nothing to write; 0 / 1: the menu set it, the housekeeping thread writes it */
};
static sw_ent g_sw[SW_MAX];
static volatile int g_sw_n = 0;
static volatile int g_sw_lock = 0;
/* the housekeeping thread could not be started: then the switches are read and written right where they are used,
 * as before the cache (more file I/O on the worker, but a switch created over FTP still applies) */
static volatile bool g_hk_failed = false;
static int sw_find(const char *path)
{
    const int n = __atomic_load_n(&g_sw_n, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++)
        if (strcmp(g_sw[i].path, path) == 0)
            return i;
    return -1;
}
static int sw_add(const char *path, int on)
{
    while (__atomic_exchange_n(&g_sw_lock, 1, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
    int i = sw_find(path);
    if (i < 0 && g_sw_n < SW_MAX && strlen(path) < sizeof(g_sw[0].path))
    {
        i = g_sw_n;
        strcpy(g_sw[i].path, path);
        g_sw[i].on = on;
        g_sw[i].want = -1;
        __atomic_store_n(&g_sw_n, i + 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_sw_lock, 0, __ATOMIC_RELEASE);
    return i;
}
/* is the switch (a file or folder) there? */
static bool sw_on(const char *path)
{
    if (__atomic_load_n(&g_hk_failed, __ATOMIC_ACQUIRE))
    {
        struct stat st;
        return stat(path, &st) == 0;
    }
    const int i = sw_find(path);
    if (i >= 0)
        return g_sw[i].on != 0;
    struct stat st;
    const bool on = stat(path, &st) == 0;
    (void)sw_add(path, on ? 1 : 0);
    return on;
}
/* set it (a folder) or clear it: at once in the cache, on /data by the housekeeping thread */
static void sw_set(const char *path, bool on)
{
    int i = sw_find(path);
    if (i < 0)
        i = sw_add(path, on ? 1 : 0);
    if (i < 0 || __atomic_load_n(&g_hk_failed, __ATOMIC_ACQUIRE))
    {
        if (i >= 0)
            g_sw[i].on = on ? 1 : 0;
        if (on)
            (void)mkdir(path, 0777);
        else if (rmdir(path) != 0)
            (void)unlink(path);
        return;
    }
    g_sw[i].on = on ? 1 : 0;
    __atomic_store_n(&g_sw[i].want, on ? 1 : 0, __ATOMIC_RELEASE);
}
static volatile bool g_hk_counters = false; /* the worker asks for the counters file */
static volatile uint64_t g_hk_rounds = 0, g_hk_max_ns = 0;
static void write_counters(const char *why);
static void hitch_poll(void); /* hitch.inc: ps5-fg-hitches.txt, written here */
static void *hk_thread(void *arg)
{
    (void)arg;
    uint64_t next = 0;
    for (;;)
    {
        const uint64_t now = tsc();
        const int n = __atomic_load_n(&g_sw_n, __ATOMIC_ACQUIRE);
        for (int i = 0; i < n; i++)
        {
            const int w = __atomic_exchange_n(&g_sw[i].want, -1, __ATOMIC_ACQ_REL);
            if (w == 1)
                (void)mkdir(g_sw[i].path, 0777);
            else if (w == 0 && rmdir(g_sw[i].path) != 0)
                (void)unlink(g_sw[i].path);
        }
        if (now >= next)
        {
            for (int i = 0; i < n; i++)
            {
                struct stat st;
                const int on = stat(g_sw[i].path, &st) == 0 ? 1 : 0;
                if (__atomic_load_n(&g_sw[i].want, __ATOMIC_ACQUIRE) < 0) /* a write the menu asked for wins */
                    g_sw[i].on = on;
            }
            next = now + NS_TO_TSC(250000000ull);
        }
        if (__atomic_exchange_n(&g_hk_counters, false, __ATOMIC_ACQ_REL))
            write_counters("running");
        hitch_poll();
        const uint64_t d = TSC_NS(now, tsc());
        if (d > g_hk_max_ns)
            g_hk_max_ns = d;
        g_hk_rounds++;
        usleep(20000);
    }
    return nullptr;
}
alignas(0x4000) static uint8_t g_hk_stack[128u * 1024u];
static bool g_hk_ok = false;
static void start_hk_thread(void)
{
    pthread_attr_t attr;
    pthread_t th = {};
    if (pthread_attr_init(&attr) != 0)
        return;
    if (pthread_attr_setstack(&attr, g_hk_stack, sizeof(g_hk_stack)) == 0)
        g_hk_ok = pthread_create(&th, &attr, hk_thread, nullptr) == 0;
    pthread_attr_destroy(&attr);
    if (!g_hk_ok)
    {
        /* no thread to keep the cache fresh or write the menu's switches: back to reading and writing them directly,
         * starting with any write the menu asked for before this */
        __atomic_store_n(&g_hk_failed, true, __ATOMIC_RELEASE);
        const int n = __atomic_load_n(&g_sw_n, __ATOMIC_ACQUIRE);
        for (int i = 0; i < n; i++)
        {
            const int w = __atomic_exchange_n(&g_sw[i].want, -1, __ATOMIC_ACQ_REL);
            if (w == 1)
                (void)mkdir(g_sw[i].path, 0777);
            else if (w == 0 && rmdir(g_sw[i].path) != 0)
                (void)unlink(g_sw[i].path);
        }
    }
    flog("/data/ps5-fg/logs/ps5-worker.txt", "inline: housekeeping thread %s\n",
         g_hk_ok ? "on (switches cached, the counters file written there)"
                 : "FAILED - the worker reads and writes the switches and the counters file itself");
}

#if G6_MVVIEW
#include "dcbprobe.inc" /* one-shot frame command-buffer dump & automatic runtime UI-layer T# discovery */
#include "mvview.inc"   /* the motion-vector view (item 45): the game's motion/depth read through its own descriptors */
#endif
#if G6_MVFG
#include "mvfg.inc" /* motion-vector frame generation (item 51), the default generator; /data/ps5-fg/switches/lsfg picks LSFG */
#if G6_FSR3
#include "fsr3.inc" /* AMD FidelityFX FSR 3.1 (OF + Frame Interpolation); /data/ps5-fg/switches/fsr3 or menu Generator -> FSR3 */
#endif
#include "lsfg_hdr.inc" /* LSFG with 10-bit (HDR) display buffers: its views read/written as 2_10_10_10 per block */
#include "post_rcas.inc" /* FidelityFX RCAS sharpening + optional color/contrast polish (SDR + 10-bit HDR) */
#endif
#include "padhook.inc" /* remote camera control for unattended testing (/data/ps5-fg/logs/ps5-fg-pad.txt) */

static int64_t vo_pending(int32_t handle)
{
    uint64_t st[16] = {0};
    if (sceVideoOutGetFlipStatus(handle, st) != 0)
        return -1;
    const int64_t p = (int32_t)(st[6] >> 32);
    if (p > g_pending_max)
        g_pending_max = p;
    return p;
}

/* a flip, retried a vblank at a time while VideoOut's queue is full */
static int32_t flip_retry(int32_t handle, int32_t index, int32_t mode, int64_t arg, int tries)
{
    int32_t rc = sceVideoOutSubmitFlip(handle, index, mode, arg);
    for (int i = 0; rc == VO_FLIP_QUEUE_FULL && i < tries; i++)
    {
        g_flip_retries++;
        (void)sceVideoOutWaitVblank(handle);
        rc = sceVideoOutSubmitFlip(handle, index, mode, arg);
    }
    return rc;
}

/* one of our 4 buffers that VideoOut neither shows nor holds a flip of. With p flips still queued the one on screen
 * is flip number (g_vo_flips - p - 1); a buffer is free once its last flip is older than that, and not reserved (the
 * early copy of a real frame, until its flip). The free one shown longest ago: taking them in a fixed rotation, the
 * early copy (taken before its job's generated frames, flipped after them) made the rotation hand a generated frame the
 * buffer on screen with 2 generated frames - free only once that frame itself was shown, so every such job waited the
 * full 16 vblanks (console, 40 -> 120: the game at 17 fps). A vblank at a time, up to 16 (~133 ms at 120 Hz). */
static bool g_buf_res[4] = {};
static uint32_t g_rr = 0; /* the fixed rotation's next buffer (/data/ps5-fg/switches/rotate) */
static int free_buffer(int64_t p)
{
    if (g_buf_rotate)
    {
        const uint32_t b = g_rr;
        if (p < 0 || g_buf_res[b] || g_buf_last[b] >= (int64_t)g_vo_flips - p - 1)
            return -1;
        g_rr = (g_rr + 1) & 3;
        return (int)b;
    }
    int best = -1;
    for (int b = 0; b < 4; b++)
        if (!g_buf_res[b] && p >= 0 && g_buf_last[b] < (int64_t)g_vo_flips - p - 1 &&
            (best < 0 || g_buf_last[b] < g_buf_last[best]))
            best = b;
    return best;
}
static uint32_t take_buffer(int32_t handle)
{
    for (int i = 0; i < 16; i++)
    {
        const int b = free_buffer(vo_pending(handle));
        if (b >= 0)
            return (uint32_t)b;
        if (i == 0)
            g_guard_waits++;
        (void)sceVideoOutWaitVblank(handle);
    }
    g_guard_timeouts++;
    if (g_buf_rotate)
    {
        const uint32_t r = g_rr;
        g_rr = (g_rr + 1) & 3;
        return r;
    }
    int b = 0; /* none came free: the one not reserved shown longest ago */
    for (int k = 1; k < 4; k++)
        if (!g_buf_res[k] && (g_buf_res[b] || g_buf_last[k] < g_buf_last[b]))
            b = k;
    return (uint32_t)b;
}

/* the next of our buffers if it is free right now (take_buffer's test, no waiting), else -1: the early copy of a real
 * frame takes a buffer before the last pair may be off the screen, and waiting for one there held the generated frame
 * back a vblank (console, 2026-12-04: guard waits in 44 % of the jobs, from 2 %) - it then copies after the block */
static uint64_t g_lat_no_buf = 0;
static int take_buffer_now(int32_t handle)
{
    const int b = free_buffer(vo_pending(handle));
    if (b < 0)
    {
        g_lat_no_buf++;
        return -1;
    }
    g_buf_res[b] = true; /* until its flip (show_filled), or the job's end */
    return b;
}

/* a 4K frame copied with non-temporal stores: they bypass the CPU cache, so the GPU and the display read the
 * result with nothing flushed after, and the copy doesn't evict the game's working set. A source the GPU
 * wrote (the game's buffer, an LSFG output) has its CPU-cached lines dropped first (gpu_src): a line kept
 * from our read of the same memory frames ago would be stale (the zero-copy build's nt_copy, item 16). */
#include <immintrin.h>
extern "C" void ps5vk_flush_cpu_cache_nofence(const void *address, size_t bytes); /* the driver's, no fence */
static uint64_t g_flush_ns = 0, g_ntcopy_ns = 0, g_copies = 0;
/* ---- the copy pool: a frame's copy split by 64 KB tiles over the calling thread and CP_HELPERS more (a 4K frame on
 * one core is ~4.5 ms, and the present thread's copies sit between a frame being done and its flip). Each part
 * flushes and copies its own tiles. The helpers spin a few ms after a copy (copies come in pairs: the real frame, then
 * the generated one), then sleep. One copy at a time: a second caller meanwhile copies alone. ---- */
#include <pthread.h>
#define CP_HELPERS 2u
typedef void (*cp_fn)(void *ctx, size_t t0, size_t t1); /* tiles [t0, t1) */
static struct
{
    pthread_mutex_t mu;
    pthread_cond_t cv;
    volatile uint32_t gen;  /* a new copy */
    volatile uint32_t left; /* helpers still copying */
    cp_fn fn;
    void *ctx;
    size_t tiles;
    volatile int busy;
    bool ready;
} g_cp = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, nullptr, nullptr, 0, 0, false};
static uint64_t g_cp_parallel = 0, g_cp_alone = 0;
static volatile bool g_cp_on = true; /* /data/ps5-fg/switches/onecopy (live): one core */
static void cp_part(uint32_t part, size_t *t0, size_t *t1)
{
    const size_t per = (g_cp.tiles + CP_HELPERS) / (CP_HELPERS + 1u);
    *t0 = per * part;
    *t1 = part == CP_HELPERS ? g_cp.tiles : per * (part + 1u);
    if (*t0 > g_cp.tiles)
        *t0 = g_cp.tiles;
    if (*t1 > g_cp.tiles)
        *t1 = g_cp.tiles;
}
static void *cp_helper(void *arg)
{
    const uint32_t part = (uint32_t)(uintptr_t)arg;
    uint32_t seen = 0;
    for (;;)
    {
        /* a few ms of spinning, then sleep until the next copy */
        const uint64_t s0 = tsc();
        while (__atomic_load_n(&g_cp.gen, __ATOMIC_ACQUIRE) == seen && TSC_NS(s0, tsc()) < 4000000ull)
            __asm__ volatile("pause");
        if (__atomic_load_n(&g_cp.gen, __ATOMIC_ACQUIRE) == seen)
        {
            pthread_mutex_lock(&g_cp.mu);
            while (__atomic_load_n(&g_cp.gen, __ATOMIC_ACQUIRE) == seen)
                pthread_cond_wait(&g_cp.cv, &g_cp.mu);
            pthread_mutex_unlock(&g_cp.mu);
        }
        seen = __atomic_load_n(&g_cp.gen, __ATOMIC_ACQUIRE);
        size_t t0, t1;
        cp_part(part, &t0, &t1);
        if (t1 > t0)
            g_cp.fn(g_cp.ctx, t0, t1);
        __atomic_sub_fetch(&g_cp.left, 1u, __ATOMIC_RELEASE);
    }
    return nullptr;
}
static void cp_start(void)
{
    /* 32 KiB each: a helper only runs a tile copy (V0.10 TEST 3: 64 KiB took the module past its 32 MiB region) */
    static uint8_t stacks[CP_HELPERS][32 * 1024] __attribute__((aligned(16)));
    uint32_t ok = 0;
    for (uint32_t i = 0; i < CP_HELPERS; i++)
    {
        pthread_attr_t a;
        pthread_t th = {};
        if (pthread_attr_init(&a) != 0)
            continue;
        if (pthread_attr_setstack(&a, stacks[i], sizeof(stacks[i])) == 0 &&
            pthread_create(&th, &a, cp_helper, (void *)(uintptr_t)i) == 0)
            ok++;
        pthread_attr_destroy(&a);
    }
    g_cp.ready = ok == CP_HELPERS;
}
/* fn over tiles [0, tiles), split over the pool when it is free; false: done alone */
static bool cp_run(cp_fn fn, void *ctx, size_t tiles)
{
    int idle = 0;
    if (!g_cp.ready || !g_cp_on || tiles < 64u || !__atomic_compare_exchange_n(&g_cp.busy, &idle, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        fn(ctx, 0, tiles);
        g_cp_alone++;
        return false;
    }
    g_cp.fn = fn;
    g_cp.ctx = ctx;
    g_cp.tiles = tiles;
    __atomic_store_n(&g_cp.left, CP_HELPERS, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_cp.mu);
    __atomic_add_fetch(&g_cp.gen, 1u, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g_cp.cv);
    pthread_mutex_unlock(&g_cp.mu);
    size_t t0, t1;
    cp_part(CP_HELPERS, &t0, &t1);
    if (t1 > t0)
        fn(ctx, t0, t1);
    while (__atomic_load_n(&g_cp.left, __ATOMIC_ACQUIRE) != 0)
        __asm__ volatile("pause");
    __atomic_store_n(&g_cp.busy, 0, __ATOMIC_RELEASE);
    g_cp_parallel++;
    return true;
}
/* the CPU-cached lines of src's [a, b) dropped (a GPU-written source: a line kept from an earlier read is stale) */
__attribute__((target("clflushopt"))) static void cp_flush(const void *src, size_t a, size_t b)
{
    const char *p = (const char *)(((uintptr_t)src + a) & ~(uintptr_t)63);
    const char *const end = (const char *)src + b;
    for (; p < end; p += 64)
        _mm_clflushopt(p);
    _mm_mfence();
}
struct cp_plain
{
    void *dst;
    const void *src;
    size_t bytes;
    bool gpu_src;
};
__attribute__((target("avx2,clflushopt"))) static void cp_plain_tiles(void *ctx, size_t t0, size_t t1)
{
    const cp_plain &c = *(const cp_plain *)ctx;
    const size_t a = t0 * 65536u, b = t1 >= c.bytes / 65536u ? c.bytes : t1 * 65536u; /* the last part: any tail */
    if (c.gpu_src)
        cp_flush(c.src, a, b);
    uint8_t *d = (uint8_t *)c.dst + a;
    const uint8_t *s = (const uint8_t *)c.src + a;
    const size_t n = (b - a) / 128;
    for (size_t i = 0; i < n; i++, s += 128, d += 128)
    {
        _mm_prefetch((const char *)(s + 512), _MM_HINT_NTA);
        _mm_prefetch((const char *)(s + 576), _MM_HINT_NTA);
        const __m256i v0 = _mm256_load_si256((const __m256i *)(s));
        const __m256i v1 = _mm256_load_si256((const __m256i *)(s + 32));
        const __m256i v2 = _mm256_load_si256((const __m256i *)(s + 64));
        const __m256i v3 = _mm256_load_si256((const __m256i *)(s + 96));
        _mm256_stream_si256((__m256i *)(d), v0);
        _mm256_stream_si256((__m256i *)(d + 32), v1);
        _mm256_stream_si256((__m256i *)(d + 64), v2);
        _mm256_stream_si256((__m256i *)(d + 96), v3);
    }
    if (n * 128 < b - a)
        memcpy(d, s, (b - a) - n * 128);
    _mm_sfence();
}

__attribute__((target("avx2,clflushopt"))) static void frame_copy(void *dst, const void *src, size_t bytes, bool gpu_src)
{
    if (bytes >= (64u << 20) / 64u && (bytes % 65536u) == 0u)
    {
        const uint64_t t0 = tsc();
        cp_plain c = {dst, src, bytes, gpu_src};
        cp_run(cp_plain_tiles, &c, bytes / 65536u);
        g_ntcopy_ns += TSC_NS(t0, tsc());
        g_copies++;
        return;
    }
    const uint64_t t0 = tsc();
    if (gpu_src)
    {
        /* Zen 2 non-serializing CLFLUSHOPT across the buffer, ordered once by MFENCE */
        const char *p = (const char *)((uintptr_t)src & ~(uintptr_t)63);
        const char *const end = (const char *)src + bytes;
        for (; p < end; p += 64)
            _mm_clflushopt(p);
        _mm_mfence();
    }
    const uint64_t t1 = tsc();
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    const size_t n = bytes / 128;
    for (size_t i = 0; i < n; i++, s += 128, d += 128)
    {
        _mm_prefetch((const char *)(s + 512), _MM_HINT_NTA);
        _mm_prefetch((const char *)(s + 576), _MM_HINT_NTA);
        const __m256i a = _mm256_load_si256((const __m256i *)(s));
        const __m256i b = _mm256_load_si256((const __m256i *)(s + 32));
        const __m256i c = _mm256_load_si256((const __m256i *)(s + 64));
        const __m256i e = _mm256_load_si256((const __m256i *)(s + 96));
        _mm256_stream_si256((__m256i *)(d), a);
        _mm256_stream_si256((__m256i *)(d + 32), b);
        _mm256_stream_si256((__m256i *)(d + 64), c);
        _mm256_stream_si256((__m256i *)(d + 96), e);
    }
    if (n * 128 < bytes)
        memcpy(d, s, bytes - n * 128);
    _mm_sfence();
    const uint64_t t2 = tsc();
    g_flush_ns += TSC_NS(t0, t1);
    g_ntcopy_ns += TSC_NS(t1, t2);
    g_copies++;
}

#include "antilag.inc" /* Anti-Lag 2 / Reflex-style pre-input pacer (/data/ps5-fg/switches/antilag) */
static void hitch_pad(uint64_t now); /* hitch.inc (TEST 5C): menu_pad_hook stamps the game's controller reads */
#include "menu.inc" /* the in-game menu: pad hook, the /data switches, blended into every shown frame while open */

/* ---- spacing of the flips inside one block (VRR-safe, no switch) ----
 * A block is the generated flip(s) and then the real one. They used to be submitted back to back and left to
 * VideoOut's queue to space - which a fixed-refresh output does (one flip per vblank, or per 2 with the flip rate
 * at 1), and a VRR output does not: with no fixed vblank the queue drains as fast as the display's top refresh
 * allows, so the block's frames came out in a burst, then nothing until the next block.
 * Now each flip after the first in a block waits until one slot after the previous one was submitted, a slot being
 * one vblank (two while the 30 -> 60 hold is on) minus a small margin (1/16, at least 200 us). On a fixed-refresh
 * output this changes nothing on screen: the queue shows one flip per slot anyway, the gap is shorter than a slot,
 * so a flip is always queued before the vblank that shows it. On VRR the flip is shown when it is submitted, so
 * the frames of a block land a slot apart. Unmeasured refresh (g_vblank_ticks 0), a stopped loop: no wait. */
static uint64_t g_pace_prev = 0; /* tsc() of the block's previous flip; 0 = none yet (the present thread's) */
static uint64_t g_pace_waits = 0, g_pace_wait_ns = 0;

/* DISP, to the screen (the stats overlay, ps5-lsfg-run.txt): the real flips waiting to be shown - VideoOut's flip
 * count each becomes and its frame done - oldest first. VideoOut's flip status gives the time of the LAST flip shown
 * only, so a real flip is timed by a look while it is the last one: until the next flip (one vblank). With one
 * waiting flip, looked at only before the next job's flips, that window was almost never seen at 40 -> 120 (the real
 * flip shows during the next job's flips: 2 readings in 2000 frames, the overlay's DISP stayed "--"). Now they queue,
 * and the present thread also looks while it holds a flip (pace_nap) and while it waits for a frame (lat_wait_label).
 * The present thread's only (present_now, the holds, lat_wait_label) - no lock (V0.10 TEST 3b) */
struct ls_wait
{
    uint64_t count, ready;
    bool early;
};
#define LS_QUEUE 8u
static ls_wait g_ls_q[LS_QUEUE];
static uint32_t g_ls_head = 0, g_ls_tail = 0; /* the oldest, the next free; equal: none waiting */
static uint64_t g_ls_ns[2] = {}, g_ls_max[2] = {}, g_ls_n[2] = {}, g_ls_bad = 0, g_ls_missed = 0;
static uint32_t g_ls_logged = 0;
static int32_t g_lat_handle = -1; /* the display handle (present_frame_job), for lat_screen_poll while waiting */
static void lat_screen_poll(int32_t handle);
/* a hold's sleep (left_ns over 1.5 ms): while a real flip waits to be shown, in naps of at most 1 ms with a look at
 * VideoOut after each */
static void pace_nap(uint64_t left_ns)
{
    uint64_t us = (left_ns - 1000000ull) / 1000ull;
    if (g_ls_head != g_ls_tail && g_lat_handle >= 0)
    {
        usleep((unsigned)(us > 1000ull ? 1000ull : us));
        lat_screen_poll(g_lat_handle);
    }
    else
        usleep((unsigned)us);
}

/* ---- even pacing (2026-12-04), automatic ----
 * A block's frames must be shown evenly over the real-frame interval, or the picture stutters. On a variable-refresh
 * output a flip is shown when it is submitted, so the flip spacing IS the picture: with the fixed-refresh spacing
 * above (one vblank per flip, the real frame held until the next block) a 30 -> 90 block is 8.3 / 8.3 / 17.7 ms and
 * the TV's readout swings between ~120 and ~56 Hz. A game at 33 fps with 2 generated frames should be 99 Hz.
 * So when the game's real-frame interval ivl (measured, never under the limiter's period) is longer than the
 * display needs - ivl / (gens + 1) at least 10 % over a vblank - the block's frames are spread evenly, gap =
 * ivl / (gens + 1), and the first flip of each block is held to a grid ivl apart (a block up to gap / 2 early waits,
 * one a little late keeps the grid, anything else restarts it), so the real frame's hold is as even as the others.
 * When the game fills the display (40 -> 120 at 120 Hz: the gap would be one vblank) nothing changes: the spacing
 * above, shorter than a vblank, which a fixed-refresh queue needs and a VRR panel caps at its top rate anyway.
 * No VRR switch: VideoOut has no query for it that this build knows, and the rule is the same for both outputs - a
 * fixed-refresh output shows one flip per vblank whatever the spacing, so a rate its refresh does not divide (90 on
 * 120 Hz) is 3 frames in 4 vblanks either way. /data/ps5-fg/switches/noevenpace turns the even spacing off (live). */
static volatile bool g_even_off = false;       /* the opt-out switch (poll_live_switches) */
/* test aid (2026-12-05): /data/ps5-fg/switches/noflipspace (live) turns ALL spacing off - a block's flips go out back to back
 * as before this change - for an A/B on one build, and a way back if a fixed-refresh TV ever shows repeated frames */
static volatile bool g_space_off = false;

#include "hitch.inc" /* the hitch recorder (V0.10 TEST 5b): ps5-fg-hitches.txt while the sampler below runs */

/* test aid (2026-12-05): when each frame reached the screen. /data/ps5-fg/switches/fliptimes (live) starts a sampler thread that
 * reads VideoOut's flip status every 0.5 ms: word 0 counts the flips shown, word 2 is the TSC of the latest one. Two
 * consecutive ones (count + 1) give the time between two frames on screen, in 0.5 ms bins (the last: 40 ms and over).
 * A fixed-refresh output puts them on vblank multiples (8.33 / 16.67 ms at 120 Hz); a VRR output follows the flips. */
#define FT_BINS 81
static volatile bool g_ft_on = false;
static bool g_ft_started = false;
static volatile uint64_t g_ft_hist[FT_BINS];
static volatile uint64_t g_ft_polls = 0, g_ft_n = 0, g_ft_skipped = 0, g_ft_sum_us = 0, g_ft_sumsq_us = 0;
alignas(0x4000) static uint8_t g_ft_stack[64u * 1024u];
static void *ft_thread(void *)
{
    uint64_t last_count = 0, last_tsc = 0;
    for (;;)
    {
        /* also while the frame time graph shows (menu.inc menu_graph_on): each interval into its ring (mg_push) */
        const bool hist = g_ft_on, graph = menu_graph_on();
        if ((!hist && !graph) || g_handle < 0 || g_tsc_hz == 0)
        {
            last_count = 0;
            g_ht_on = false; /* the hitch recorder (hitch.inc) runs with the sampler */
            usleep(100000);
            continue;
        }
        g_ht_on = true;
        uint64_t st[16] = {0};
        if (sceVideoOutGetFlipStatus((int32_t)g_handle, st) == 0)
        {
            g_ft_polls++;
            const uint64_t c = st[0], t = st[2];
            if (last_count != 0 && c == last_count + 1 && t > last_tsc)
            {
                const uint64_t us = (t - last_tsc) * 1000000ull / g_tsc_hz;
                if (graph)
                    mg_push(us);
                if (hist)
                {
                    uint64_t b = us / 500u;
                    if (b >= FT_BINS)
                        b = FT_BINS - 1;
                    g_ft_hist[b]++;
                    g_ft_n++;
                    g_ft_sum_us += us;
                    g_ft_sumsq_us += us * us;
                }
            }
            else if (last_count != 0 && c > last_count + 1)
            {
                if (hist)
                    g_ft_skipped += c - last_count - 1;
                /* flips shown between two looks (the sampler was held up): their average, one bar each, so the graph
                 * keeps its time */
                const uint64_t k = c - last_count;
                if (graph && t > last_tsc && k <= 64u)
                {
                    const uint64_t us = (t - last_tsc) * 1000000ull / g_tsc_hz / k;
                    for (uint64_t i = 0; i < k; i++)
                        mg_push(us);
                }
            }
            if (c != last_count)
            {
                /* the hitch recorder: when count c was shown, and a hold if it came 1.5 refreshes after the one before */
                hitch_shown(c, t, last_count != 0 && c == last_count + 1 ? last_tsc : 0);
                last_count = c;
                last_tsc = t;
            }
        }
        usleep(500);
    }
    return nullptr;
}
static void ft_start(void)
{
    if (g_ft_started)
        return;
    g_ft_started = true;
    pthread_attr_t attr;
    pthread_t th = {};
    int rc = -99;
    if (pthread_attr_init(&attr) == 0)
    {
        if (pthread_attr_setstack(&attr, g_ft_stack, sizeof(g_ft_stack)) == 0)
            rc = pthread_create(&th, &attr, ft_thread, nullptr);
        pthread_attr_destroy(&attr);
    }
    flog("/data/ps5-fg/logs/ps5-worker.txt", "flip times: sampler thread create %d\n", rc);
}
static volatile uint64_t g_real_ivl_ticks = 0; /* the game's real-frame interval, smoothed (flip_hook writes it) */
static uint64_t g_vrr_grid = 0;                /* tsc() the previous block's first flip was due or sent (present thread) */
static uint64_t g_vrr_blocks = 0, g_vrr_grid_waits = 0, g_vrr_grid_wait_ns = 0, g_vrr_resyncs = 0;

/* the interval a block is spread over: the game's measured one, but never under the limiter's period (a game that
 * runs faster is held to it) and not more than 3 periods (a stall is no cadence) */
static uint64_t vrr_ivl_ticks(void)
{
    const uint64_t p = g_period_ticks;
    uint64_t ivl = g_real_ivl_ticks;
    if (ivl < p)
        ivl = p;
    if (p != 0 && ivl > p * 3)
        ivl = p * 3;
    return ivl;
}

/* true, with the gap, when this block is spread evenly (see above) */
static bool even_gap(uint64_t *gap_out)
{
    const uint64_t vb = g_vblank_ticks;
    if (g_even_off || g_hold2 || g_gens < 1 || vb == 0)
        return false;
    const uint64_t gap = vrr_ivl_ticks() / ((uint64_t)g_gens + 1u);
    if (gap < vb + vb / 10) /* the game fills the display: the vblank-short spacing below */
        return false;
    *gap_out = gap;
    return true;
}

static uint64_t pace_gap_ticks(void)
{
    const uint64_t vb = g_vblank_ticks;
    if (vb == 0 || g_tsc_hz == 0 || g_space_off)
        return 0;
    uint64_t even = 0;
    if (even_gap(&even))
        return even;
    const uint64_t slot = vb * (g_hold2 ? 2u : 1u);
    uint64_t margin = slot / 16;
    const uint64_t floor_margin = g_tsc_hz / 5000; /* 200 us */
    if (margin < floor_margin)
        margin = floor_margin;
    return slot > margin ? slot - margin : 0;
}

/* the first flip of a block, even spacing on: held to the grid one real-frame interval after the last block's first */
static void vrr_block_start(void)
{
    uint64_t gap = 0;
    if (!even_gap(&gap))
    {
        g_vrr_grid = 0;
        return;
    }
    const uint64_t ivl = vrr_ivl_ticks();
    const uint64_t t0 = tsc();
    const uint64_t due = g_vrr_grid ? g_vrr_grid + ivl : 0;
    g_vrr_blocks++;
    if (due && (int64_t)(due - t0) > 0 && due - t0 <= gap / 2)
    {
        for (;;)
        {
            const uint64_t t = tsc();
            if ((int64_t)(due - t) <= 0)
                break;
            const uint64_t left_ns = TSC_NS(t, due);
            if (left_ns > 1500000ull)
                pace_nap(left_ns);
            else
                __asm__ volatile("pause");
        }
        g_vrr_grid = due;
        g_vrr_grid_waits++;
        g_vrr_grid_wait_ns += TSC_NS(t0, tsc());
    }
    else if (due && (int64_t)(t0 - due) >= 0 && t0 - due < ivl / 8)
        g_vrr_grid = due; /* a little late: the grid stays, the average holds */
    else
    {
        if (due)
            g_vrr_resyncs++;
        g_vrr_grid = t0;
    }
}

static void pace_before_flip(void)
{
    const uint64_t prev = g_pace_prev;
    const uint64_t gap = pace_gap_ticks();
    if (gap == 0 || g_stopped)
        return;
    if (prev == 0)
    {
        vrr_block_start(); /* the first flip of a block: not held by the previous one, but by the grid (even spacing) */
        return;
    }
    const uint64_t due = prev + gap;
    const uint64_t w0 = tsc();
    if ((int64_t)(due - w0) <= 0 || due - w0 > gap) /* already late, or a clock step: never hold longer than a gap */
        return;
    for (;;)
    {
        const uint64_t t = tsc();
        if ((int64_t)(due - t) <= 0)
            break;
        const uint64_t left_ns = TSC_NS(t, due);
        if (left_ns > 1500000ull)
            pace_nap(left_ns);
        else
            __asm__ volatile("pause");
    }
    g_pace_waits++;
    g_pace_wait_ns += TSC_NS(w0, tsc());
}

/* our buffer b, flipped (already filled); true when VideoOut took it */
static bool show_filled(int32_t handle, uint32_t b, int32_t mode, int64_t arg, int tries, int32_t *rc_out)
{
    const uint64_t filled = tsc(); /* the hitch recorder: the copy into it is over */
    pace_before_flip(); /* a flip after the first of its block goes out one slot after the last */
    const int32_t rc = flip_retry(handle, (int32_t)(g_our_start + b), mode, arg, tries);
    if (rc_out)
        *rc_out = rc;
    if (rc != 0)
        return false;
    g_buf_last[b] = (int64_t)g_vo_flips;
    g_buf_res[b] = false;
    g_vo_flips++;
    g_pace_prev = tsc();
    hitch_flip(handle, filled);
    return true;
}
/* our buffer b, filled from src, flipped; true when VideoOut took it */
static bool show(int32_t handle, uint32_t b, const void *src, bool gpu_src, int32_t mode, int64_t arg, int tries,
                 int32_t *rc_out)
{
    menu_frame_copy((void *)(uintptr_t)g_our_bufs[b], src, (size_t)g_buf_bytes, gpu_src); /* frame_copy (+ the menu) */
    return show_filled(handle, b, mode, arg, tries, rc_out);
}

/* ---- before arming: how fast is the display? (the game's handle, from m2inj's struct) ---- */
/* build 30: the vblank period by a least-squares line through n vblank times. Before: (t[9] - t[1]) / 8 - eight
 * intervals, so one late wake-up of 0.5 ms moved the answer by 0.75 %: sessions on one console read 119.88, 120.06,
 * 120.19, 120.86 and 121.15 Hz. The limiter then ran the game at up to 40.38 fps against a 40.0 fps display; the
 * frames piled up and every few seconds three in a row lost their generated frames (the trace on 11.60: every
 * 4.7 s at 121.15 Hz, every 6.3 s or a multiple at ~120.4). 0 when a wait fails. */
/* the line's slope through the samples, each numbered by its vblank: the gap before it counted in units, rounded */
static double fit_slope(const uint64_t *t, int n, double unit)
{
    double sx = 0, sy = 0, sxx = 0, sxy = 0, x = 0;
    for (int i = 1; i <= n; i++)
    {
        x += (double)(uint64_t)((double)(t[i] - t[i - 1]) / unit + 0.5);
        const double y = (double)(t[i] - t[0]);
        sx += x, sy += y, sxx += x * x, sxy += x * y;
    }
    const double den = (double)n * sxx - sx * sx;
    return den > 0 ? ((double)n * sxy - sx * sy) / den : 0.0;
}
static uint64_t fit_vblank(int32_t handle, int n, int32_t *rc_out)
{
    uint64_t t[241]; /* per call: the bring-up, the menu's 120 Hz and the writer thread's tracking can each measure */
    int32_t rc = 0;
    uint64_t dmin = 0;
    const uint64_t floor_ticks = g_tsc_hz / 400; /* a gap under 2.5 ms is no refresh of a screen */
    if (n > 240)
        n = 240;
    (void)sceVideoOutWaitVblank(handle); /* the first wait lands at a random point of a vblank */
    t[0] = tsc();
    for (int i = 1; i <= n; i++)
    {
        const int32_t r = sceVideoOutWaitVblank(handle);
        if (r != 0)
            rc = r;
        t[i] = tsc();
        const uint64_t d = t[i] - t[i - 1];
        if (d >= floor_ticks && (!dmin || d < dmin))
            dmin = d;
    }
    if (rc_out)
        *rc_out = rc;
    /* #100 (unsuns06): x = the vblank's number, not the wait's. A wait that misses vblanks (the game busy at launch,
     * the thread preempted) spans k periods and counts k; with x = the wait's number, 5.50 on a base PS5 read 52-95 Hz
     * at 120 Hz and kept one generated frame. The first pass counts each gap in shortest gaps; a late wake-up makes
     * the shortest gap short, so the second pass counts again in the first pass's period. */
    if (rc != 0 || !dmin)
        return 0;
    const double p1 = fit_slope(t, n, (double)dmin);
    const double p2 = p1 > (double)dmin * 0.5 ? fit_slope(t, n, p1) : 0.0;
    return p2 > 0.0 ? (uint64_t)(p2 + 0.5) : 0;
}
/* ---- the frame rate the game is timed for (the game-speed fix, 2026-12-01) ----
 * As shipped, the game moves its world on by a fixed step per frame: it is timed for 30 fps (its own flip rate holds
 * it there). Our limiter took over that pacing at refresh / (generated + 1) - 40 fps at 120 Hz, and up to the refresh
 * with frame generation OFF - so with no frame-rate patch the game ran fast (Peynirli's report; reproduced on the
 * owner's Pro 13.00 at 120 Hz with no lock: "seems faster" at 40, "clearly fast" with frame generation OFF). Every
 * frame-rate patch (the built-in UNLOCKED / 40 LOCK / FULL, the PS Patch System's 60 FPS / 40 FPS) rewrites the
 * game's 1/30 s step (a variable in its data, at 0x0afab4a0) and takes out the code that forces it, and the game then
 * measures its frame time: any rate is the right speed, and only a lock (40) is kept. That variable is read here at
 * bring-up, so it holds whoever applied the patch - the game's code itself cannot be read from inside the game (its
 * text is execute-only). The real-frame period is then never shorter than the game's frame: frame generation OFF
 * keeps the game's pace. */
#define GT_STEP ((const volatile uint32_t *)(uintptr_t)0x0afab4a0ull) /* the game's frame step (data, RW segment) */
#define GT_STEP_STOCK 0x3d088889u   /* 1/30 s: as shipped */
#define GT_STEP_PATCHED 0x39aec33eu /* what every frame-rate patch writes there (game_patches.h, the XML's) */
#define GT_STEP_RW ((volatile uint32_t *)(uintptr_t)0x0afab4a0ull)
static uint32_t g_game_fps = 0; /* the game's frame rate to keep; 0 = free (no cap of ours) */
static const char *g_game_fps_why = "not read yet";
static uint32_t g_game_step = 0;
static bool data_flag(const char *path)
{
    return sw_on(path); /* the switch cache: measure_refresh also runs on the worker (menu.inc, a re-measure) */
}
static void game_fps_read(void)
{
    g_game_step = *GT_STEP;
    if (g_game_step == GT_STEP_STOCK)
        g_game_fps = 30, g_game_fps_why = "no frame-rate patch: the game steps its world per frame, timed for 30 fps";
    else if (g_game_step != GT_STEP_PATCHED)
        g_game_fps = 0, g_game_fps_why = "its frame step holds a value this build does not know - no cap of ours";
    else if (data_flag("/data/ps5-fg/switches/patch-fps-40"))
        g_game_fps = 40, g_game_fps_why = "40 LOCK: the game measures its frame time, kept at 40";
    else if (data_flag("/data/ps5-fg/switches/patch-120hz") && !data_flag("/data/ps5-fg/switches/patch-fps-unlock") &&
             !data_flag("/data/ps5-fg/switches/patch-fps-full"))
        g_game_fps = 40, g_game_fps_why = "120 Hz FORCED: 40 LOCK (the launcher's own, on by itself, or a frame-rate "
                                          "patch of your XML) - the game measures its frame time, kept at 40";
    else
        g_game_fps = 0, g_game_fps_why = "a frame-rate patch (UNLOCKED / FULL / the PS Patch System's): the game "
                                         "measures its frame time - any rate is its speed";
}
/* how many vblanks one game frame needs (0 = no need): a 2 % margin keeps 40 fps at 119.88 Hz three vblanks */
static uint64_t game_vblanks(uint64_t vb)
{
    if (!g_game_fps || !vb)
        return 0;
    const double need = (double)g_tsc_hz / (double)g_game_fps / (double)vb - 0.02;
    uint64_t k = need > 0.0 ? (uint64_t)need : 0;
    if ((double)k < need)
        k++;
    return k;
}
/* the limiter's period for a generated count: (gens + 1) vblanks - each frame on screen for one - and never shorter
 * than the game's frame */
static uint64_t period_for(uint32_t gens, uint64_t vb)
{
    const uint64_t k = game_vblanks(vb);
    return vb * (k > gens + 1 ? k : (uint64_t)gens + 1);
}
/* a screen refreshes at one of a few rates. A measurement taken while the game runs, or right after the
 * output was switched to 120 Hz from the menu, can be far off (a base PS5 at 4.51, 2026-12-02: 131.08 Hz on a 119.88 Hz
 * screen -> 40 -> 120's limiter at 32.77 fps instead of 39.96, a judder; 239 Hz three times at bring-up). So a reading
 * must be within 1.5 % of a known rate; up to 4 readings, then the known rate the output was set to. */
static double refresh_known(double hz)
{
    static const double KNOWN[] = {59.94, 60.0, 119.88, 120.0, 50.0, 100.0};
    double best = 0.0;
    for (double k : KNOWN)
        if (hz > k * 0.985 && hz < k * 1.015 && (best == 0.0 || (hz > k ? hz - k : k - hz) < (hz > best ? hz - best : best - hz)))
            best = k; /* the nearest: 119.88 and 120 are both within 1.5 % of either */
    return best;
}
static uint64_t fit_vblank_checked(int32_t handle, int32_t *rc_out)
{
    uint64_t vb = 0;
    double last_hz = 0.0;
    for (int tries = 0; tries < 4; tries++)
    {
        vb = fit_vblank(handle, 240, rc_out);
        const double hz = vb ? (double)g_tsc_hz / (double)vb : 0.0;
        last_hz = hz;
        if (vb && refresh_known(hz) > 0.0)
            return vb;
        flog("/data/ps5-fg/logs/ps5-worker.txt",
             "refresh: reading %d gave %.2f Hz - no screen's rate, measured again\n", tries + 1, hz);
    }
    /* (review, 2026-12-03) the nearest screen rate to the readings themselves - 131 Hz on a 119.88 Hz screen, 239 Hz =
     * two vblanks counted as one - and only with nothing usable the output as the menu asked for it: g_hz_applied is
     * set before the switch is tried, and the PS Patch System's forced 120 Hz never sets it */
    const double fallback = (last_hz > 90.0 && last_hz < 150.0) || (last_hz > 180.0 && last_hz < 260.0) ? 119.88
                            : last_hz > 40.0 && last_hz < 75.0                                      ? 59.94
                            : g_hz_applied == 1                                                     ? 119.88
                                                                                                    : 59.94;
    flog("/data/ps5-fg/logs/ps5-worker.txt",
         "refresh: no reading matched a screen's rate - %.2f Hz (the output as set) assumed\n", fallback);
    /* the last reading's rc stays: a failing WaitVblank still shows in g_refresh_rc and the counters */
    return (uint64_t)((double)g_tsc_hz / fallback + 0.5);
}
/* the frame-rate lock at once. The frame-rate patches are applied at launch, so a Mode switched to 40 -> 120 during
 * play left a game launched in 30 -> 60 at its stock 30 (30 + 2 generated = an uneven 90 on a 120 Hz output) until the
 * next launch. Of "40 LOCK"'s six writes only the frame step matters with this module running: it is data (1/30 s as
 * shipped, 1/3000 s patched = the game measures its frame time); two of the others are the game's own stores to it
 * (never seen putting 1/30 s back during play; counted if they do) and three set the game's flip rate, which the flip
 * hook overrides. So the worker writes the step itself: patched for 40 -> 120, 60 -> 120 and UNLOCKED; the stock value
 * back for 30 -> 60 and OFF, only where it wrote it. Nothing is written over a value this build does not know (another
 * mod's patch). /data/ps5-fg/switches/nolivestep turns this off. */
static bool g_step_ours = false;
static uint64_t g_step_writes = 0, g_step_restores = 0;
static void live_step(void)
{
    if (sw_on("/data/ps5-fg/switches/nolivestep"))
        return;
    const int m = g_ival[IT_MODE];
    const bool want = m == MODE_40_120 || m == MODE_60_120 || m == MODE_UNLOCKED;
    const bool stock = m == MODE_30_60 || m == MODE_OFF;
    const uint32_t cur = *GT_STEP;
    if (want && cur == GT_STEP_STOCK)
    {
        *GT_STEP_RW = GT_STEP_PATCHED;
        g_step_writes++;
        if (g_step_writes <= 8 || g_step_writes % 100 == 0)
            flog("/data/ps5-fg/logs/ps5-worker.txt",
                 "live: the game's frame step 1/30 s -> measured (the frame-rate lock at once; write %llu%s, read back %08x)\n",
                 (unsigned long long)g_step_writes, g_step_ours ? " - the game had put 1/30 s back" : "", *GT_STEP);
        g_step_ours = true;
    }
    else if (stock && g_step_ours && cur == GT_STEP_PATCHED)
    {
        *GT_STEP_RW = GT_STEP_STOCK;
        g_step_ours = false;
        g_step_restores++;
        flog("/data/ps5-fg/logs/ps5-worker.txt",
             "live: the game's frame step back to 1/30 s (the stock 30 fps; restore %llu, read back %08x)\n",
             (unsigned long long)g_step_restores, *GT_STEP);
    }
}
/* the limiter's period as it runs now: 4 vblanks while 30 -> 60 is held on a 120 Hz output (g_hold2) */
static uint64_t live_period(uint32_t gens, uint64_t vb)
{
    return g_hold2 ? vb * 4u : period_for(gens, vb);
}
static void measure_refresh(int32_t handle)
{
    int32_t rc = 0;
    const uint64_t vb = fit_vblank_checked(handle, &rc);
    g_refresh_rc = rc;
    const double hz = vb ? (double)g_tsc_hz / (double)vb : 0.0;
    game_fps_read();
    uint32_t gens = 1;
    if (rc == 0 && hz > 20.0 && hz < 300.0)
    {
        gens = hz >= 100.0 ? 2u : 1u;
        /* the game's frame decides it when known: 30 fps at 60 Hz -> 1, 40 at 120 Hz -> 2, 60 at 60 Hz -> 0 */
        const uint64_t k = game_vblanks(vb);
        if (k)
            gens = k - 1 < 2 ? (uint32_t)(k - 1) : 2u;
        g_vblank_ticks = vb;
    }
    /* the owner can force one generated frame at 120 Hz (e.g. 60 fps base): the file's existence */
    {
        struct stat st;
        if (sw_on("/data/ps5-fg/switches/x2"))
            gens = 1;
    }
    g_period_ticks = period_for(gens, g_vblank_ticks);
    g_gens = gens;
    g_gens_auto = gens;
    /* the game's own rate for this period when we stop (interval = vblanks per real frame; VideoOut's rates go to 2) */
    {
        const uint64_t iv = g_vblank_ticks ? g_period_ticks / g_vblank_ticks : 2;
        g_game_flip_rate = (int32_t)(iv > 3 ? 2 : iv ? iv - 1 : 0);
    }
    if (g_game_fps)
        flog("/data/ps5-fg/logs/ps5-worker.txt", "game frame rate: %u fps (step %08x) - %s\n", g_game_fps, g_game_step,
             g_game_fps_why);
    else
        flog("/data/ps5-fg/logs/ps5-worker.txt", "game frame rate: free (step %08x) - %s\n", g_game_step, g_game_fps_why);
    if (g_game_fps && game_vblanks(g_vblank_ticks) > (uint64_t)gens + 1)
        flog("/data/ps5-fg/logs/ps5-worker.txt",
             "game frame rate: %u fps does not fill %.2f Hz with %u generated per real frame - the game is kept at %u "
             "(its right speed) and some frames stay on screen longer; Frame rate -> 40 LOCK gives an even 40 -> 120\n",
             g_game_fps, hz, gens, g_game_fps);
    flog("/data/ps5-fg/logs/ps5-worker.txt",
         "refresh: handle %d wait rc 0x%08x vblank %.3f ms (%.2f Hz) -> %u generated per real frame, base %.2f fps, "
         "limiter %llu ticks, restore flip rate %d\n",
         (int)handle, (unsigned)rc, vb ? (double)vb * 1000.0 / (double)g_tsc_hz : 0.0, hz, gens,
         g_period_ticks ? (double)g_tsc_hz / (double)g_period_ticks : 0.0, (unsigned long long)g_period_ticks,
         (int)g_game_flip_rate);
}

/* ---- the owner's toggle: the directory /data/ps5-fg/switches/off means off (native/tools/fg_toggle.py) ---- */
#define FG_OFF_FLAG "/data/ps5-fg/switches/off"
static bool fg_wanted(void)
{
    struct stat st;
#if G6_MVFG
    if (g_fg_fmt_block)
        return false; /* mvfg.inc: the game's display format no longer matches our registered buffers */
#endif
    return !sw_on(FG_OFF_FLAG);
}
/* why fg_wanted() said no, for the pause's counters line */
static const char *fg_off_reason(void)
{
#if G6_MVFG
    if (g_fg_fmt_block)
        return "paused: display format changed (HDR switched in-game)";
#endif
    return "toggled off";
}

/* the live switches, read with the toggle (twice a second): how many generated frames per real one
 * (gens0 = none: the game's own cost alone; gens1 = one), and the gate. A changed count retimes the
 * limiter to (gens + 1) vblanks, never shorter than the game's frame (so OFF keeps the game's own pace, not the
 * refresh); going from none back to some restarts LSFG's history (Reset), so it
 * never interpolates across the frames it skipped. */
static void copyin_poll(void); /* copyin.inc, included with the presentation */
static void early_poll(void);  /* early.inc, included with the worker */
static void timeline_poll(void); /* timeline.inc: one line a minute in ps5-fg-timeline.txt */
static void poll_live_switches(void)
{
    struct stat st;
    menu_poll(); /* the menu's changed values -> the switches read below (they apply at once) */
    uint32_t want = g_gens_auto;
    {
        const bool od = !sw_on("/data/ps5-fg/switches/off-copy");
        if (od != g_off_direct || !g_off_direct_logged)
        {
            g_off_direct = od;
            g_off_direct_logged = true;
            flog("/data/ps5-fg/logs/ps5-worker.txt",
                 "live: no generated frames -> %s (/data/ps5-fg/switches/off-copy %s)\n",
                 od ? "the game's own flip, straight from its buffer (no copy)" : "copied into our buffers and flipped",
                 od ? "absent" : "present");
        }
    }
    if (sw_on("/data/ps5-fg/switches/gens0"))
        want = 0;
    else if (sw_on("/data/ps5-fg/switches/gens1"))
        want = 1;
    /* the frame-rate lock at once, and the game's frame rate read again (a change retimes the limiter) */
    live_step();
    {
        const uint32_t fps_was = g_game_fps, step_was = g_game_step;
        game_fps_read();
        if (g_game_fps != fps_was || g_game_step != step_was)
        {
            g_period_ticks = live_period(g_gens, g_vblank_ticks); /* (review) #168's hold too */
            flog("/data/ps5-fg/logs/ps5-worker.txt",
                 "live: game frame rate %u -> %u fps (0 = free; step %08x) - %s; limiter %.2f fps base\n", fps_was,
                 g_game_fps, g_game_step, g_game_fps_why, g_period_ticks ? (double)g_tsc_hz / (double)g_period_ticks : 0.0);
        }
    }
    /* even pacing is automatic (see pace_gap_ticks); the folder /data/ps5-fg/switches/noevenpace turns it off, live */
    {
        const bool off = sw_on("/data/ps5-fg/switches/noevenpace");
        if (off != g_even_off)
        {
            g_even_off = off;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: even pacing %s\n", off ? "OFF (the vblank spacing)" : "on (automatic)");
        }
    }
    {
        const bool off = sw_on("/data/ps5-fg/switches/noflipspace");
        if (off != g_space_off)
        {
            g_space_off = off;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: flip spacing %s\n",
                 off ? "OFF (/data/ps5-fg/switches/noflipspace: a block's flips back to back, as before)" : "on");
        }
    }
    {
        const bool on = sw_on("/data/ps5-fg/switches/fliptimes");
        if (on != g_ft_on)
        {
            if (on)
                ft_start();
            g_ft_on = on;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: flip times %s\n", on ? "on (sampler, run file line \"flip times\")" : "off");
        }
        static int graph_was = -1; /* the frame time graph (menu.inc) reads the same sampler */
        const bool graph = menu_graph_on();
        if ((int)graph != graph_was)
        {
            if (graph)
                ft_start();
            graph_was = graph;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: frame time graph %s\n", graph ? "on (the flip-time sampler feeds it)" : "off");
        }
    }
    /* Mode 30 -> 60 on a 120 Hz output, live (g_hold2) */
    /* (review) a 119.88 / 120 Hz output only: at 100 Hz, 4 vblanks are 25 fps and a stock game runs at 83 % speed */
    const double out_hz = g_vblank_ticks ? (double)g_tsc_hz / (double)g_vblank_ticks : 0.0;
    const bool out120 = out_hz > 115.0 && out_hz < 125.0;
    /* the game at its stock 30 (timed for 30) or with a frame-rate patch (it measures its frame time): either way the
     * limiter holds it at 30, its right speed */
    /* (review) never over another tool's frame patch: the PS Patch System's 120 Hz + 40 fps sets no switch of ours, so
     * the menu reads 30 -> 60 there with a patched step - holding it would drop that player to 30 + 1. A patched step
     * counts only when this module wrote it live (#167) or the launch had our 40 / 60 / UNLOCKED mode. */
    if (g_launch_mode < 0)
        g_launch_mode = g_ival[IT_MODE];
    const bool launch_patched = g_launch_mode == MODE_40_120 || g_launch_mode == MODE_60_120 || g_launch_mode == MODE_UNLOCKED;
    const bool step_known = g_game_step == GT_STEP_STOCK ||
                            (g_game_step == GT_STEP_PATCHED && (g_step_ours || launch_patched));
    const bool hold = out120 && step_known && g_ival[IT_MODE] == MODE_30_60;
    if (hold)
        want = 1;
    if (hold != g_hold2)
    {
        g_hold2 = hold;
        g_hold2_changes++;
        g_period_ticks = live_period(want, g_vblank_ticks);
        flog("/data/ps5-fg/logs/ps5-worker.txt",
             "live: 30 -> 60 at 120 Hz %s (each frame %u vblank%s, limiter %.2f fps base)\n", hold ? "ON" : "off",
             hold ? 2u : 1u, hold ? "s" : "", g_period_ticks ? (double)g_tsc_hz / (double)g_period_ticks : 0.0);
    }
    if (want != g_gens)
    {
        const uint32_t was = g_gens;
        g_period_ticks = live_period(want, g_vblank_ticks); /* never faster than the game's frame (game_fps_read) */
        g_gens = want;
        g_gens_changes++;
        if (was == 0 && g_backend)
            g_backend->Reset();
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: %u -> %u generated per real frame (limiter %llu ticks = %.2f fps base)\n",
             was, want, (unsigned long long)g_period_ticks,
             g_period_ticks ? (double)g_tsc_hz / (double)g_period_ticks : 0.0);
    }
    /* the driver's two live switches (patch_driver_ps5flags.py): no suspend point per submission step, no
     * in-stream barrier per compute dispatch - A/B levers for the ~10 ms the game loses per frame (item 39) */
    {
        const uint32_t flags = (sw_on("/data/ps5-fg/switches/nosuspend") ? 1u : 0u) |
                               (sw_on("/data/ps5-fg/switches/nobarrier") ? 2u : 0u);
        if (flags != g_driver_flags && g_vkdevice)
        {
            ps5vk_ps5_set_flags(g_vkdevice, flags);
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: driver suspend points per step %s, compute barrier %s\n",
                 (flags & 1u) ? "OFF" : "on", (flags & 2u) ? "OFF" : "on");
            g_driver_flags = flags;
        }
    }
    {
        /* (not before the calibration capture is set up - cal_init, from mvview_init: this poll first runs earlier in
         * the bring-up, and a capture folder left on the console from the session before made cal_alloc run without
         * an allocator: the game closed while the module started, twice, 11.60, 2026-12-01. A folder that is there at
         * the start counts as seen: a capture starts when it APPEARS.) */
        const bool cap = sw_on("/data/ps5-fg/switches/capture");
        if (g_cal_allocator == VK_NULL_HANDLE)
            g_capture_flag_seen = cap;
        else if (cap && !g_capture_flag_seen && !g_cap_write_req)
        {
            g_capture_index = 0;
            int fd = open("/data/ps5-fg/captures/ps5-cap-index.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
            if (fd >= 0)
                close(fd);
            const bool staged = cap_alloc(); /* its own staging buffers (mvcalib.inc) */
            g_cap_have = 0;
            __atomic_store_n(&g_capture_left, staged ? CAPTURE_TRIES : 0, __ATOMIC_RELEASE);
            flog("/data/ps5-fg/logs/ps5-worker.txt", staged ? "live: capture armed (one set: real, generated, real; staged)\n"
                                                                  : "live: capture NOT armed (no staging buffers)\n");
            g_capture_flag_seen = cap;
        }
        else
            g_capture_flag_seen = cap;
    }
    {
        const bool ring = !sw_on("/data/ps5-fg/switches/onecmd");
        if (ring != g_cmd_ring_on)
        {
            g_cmd_ring_on = ring;
            g_cmd_ring_switches++;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: %s\n",
                 ring ? "command buffer ring ON (each block keeps its own tables)"
                      : "ONE command buffer (the old way: a block runs with the next block's tables)");
        }
    }
    {
        const bool hide = sw_on("/data/ps5-fg/switches/hidegens");
        if (hide != g_hide_gens)
        {
            g_hide_gens = hide;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: generated frames %s\n", hide ? "HIDDEN (chains still inline)" : "shown");
        }
    }
    const bool gate = sw_on("/data/ps5-fg/switches/gate");
    if (gate != g_gate_wanted)
    {
        g_gate_wanted = gate;
        g_gate_on = gate;
        g_gate_run = 0;
        g_gate_off_until = 0;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: gate %s\n", gate ? "on" : "off");
    }
#if G6_MVVIEW
    mvview_poll();
    dcbp_poll(); /* dcbprobe: arm on /data/ps5-fg/switches/dcbdump, write the dump once captured */
#endif
#if G6_FSR3
    fsr3_poll(); /* first: mvfg_poll follows its answer in the same poll (FSR3 off -> MOTION at once, never LSFG between) */
#endif
#if G6_MVFG
    mvfg_poll();
    post_rcas_poll();
#endif
    copyin_poll();
    early_poll(); /* after the generators' polls: the timing follows the generator picked */
    padhook_poll();
    antilag_poll();
    timeline_poll();
}

/* a pause, not an error: the hook forwards the game's own flips again, the worker drains what was
 * published, the handle goes back to the game's own rate; the toggle can re-arm */
static void fg_pause(const char *why)
{
    if (g_stopped)
        return;
    g_stopped = true;
    g_pauses++;
    EV("%llu ms: PAUSE (%s) flip seq %llu worker done %llu\n", (unsigned long long)ev_ms(), why,
       (unsigned long long)g_flip_seq, (unsigned long long)g_worker_done);
    g_loop_end_tsc = tsc();
    if (g_handle >= 0)
        g_rate_restore_rc = sceVideoOutSetFlipRate((int32_t)g_handle, g_game_flip_rate);
    write_counters(why);
}

extern "C" uint32_t ps5vk_debug_compute_barrier(VkDevice device);

/* the pipeline's counters (the pipeline itself is further down) */
static uint64_t g_present_last_ns = 0, g_present_jobs = 0, g_torn_skips = 0;
static uint64_t g_ring_waits = 0, g_ring_wait_ns = 0, g_queue_max = 0, g_direct_frames = 0;
static bool g_present_thread_ok = false;
static void inline_counters_append(void); /* the inline pipeline's line (defined below) */
static void copyin_counters_append(void);  /* copyin.inc */
static void early_counters_append(void);   /* early.inc */
static void label_counters_append(void)
{
    copyin_counters_append();
    early_counters_append();
    inline_counters_append();
    antilag_counters_append();
    {
        /* VideoOut's own count of flips it has shown (status word 0) and the TSC now: two samples give the shown rate,
         * which on a fixed-refresh output at its full rate is one new frame per vblank (fewer = repeated frames) */
        uint64_t st[16] = {0};
        const int32_t src = g_handle >= 0 ? sceVideoOutGetFlipStatus((int32_t)g_handle, st) : -9;
        flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
             "flip spacing: %s waits %llu wait_ms %llu gap_us %llu | vo_count %llu vo_tsc %llu now_tsc %llu status_rc %d\n",
             g_space_off ? "OFF (noflipspace)" : "on", (unsigned long long)g_pace_waits,
             (unsigned long long)(g_pace_wait_ns / 1000000ull),
             (unsigned long long)(pace_gap_ticks() * 1000000ull / (g_tsc_hz ? g_tsc_hz : 1)), (unsigned long long)st[0],
             (unsigned long long)st[2], (unsigned long long)tsc(), (int)src);
    }
    {
        char h[800];
        size_t k = 0;
        h[0] = 0;
        for (int i = 0; i < FT_BINS && k + 24 < sizeof(h); i++)
            if (g_ft_hist[i])
                k += (size_t)snprintf(h + k, sizeof(h) - k, " %d:%llu", i, (unsigned long long)g_ft_hist[i]);
        flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
             "flip times: %s polls %llu n %llu skipped %llu sum_us %llu sumsq_us %llu | bins(0.5ms):%s\n",
             g_ft_on ? "on" : "off", (unsigned long long)g_ft_polls, (unsigned long long)g_ft_n,
             (unsigned long long)g_ft_skipped, (unsigned long long)g_ft_sum_us, (unsigned long long)g_ft_sumsq_us, h);
    }
    flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
         "pipeline: present thread %s jobs %llu torn_skips %llu ring_waits %llu (%llu ms) queue_max %llu direct %llu "
         "last_present_us %llu | copies %llu flush_ms %llu stream_ms %llu\n",
         g_present_thread_ok ? "on" : "OFF", (unsigned long long)g_present_jobs, (unsigned long long)g_torn_skips,
         (unsigned long long)g_ring_waits, (unsigned long long)(g_ring_wait_ns / 1000000ull),
         (unsigned long long)g_queue_max, (unsigned long long)g_direct_frames,
         (unsigned long long)(g_present_last_ns / 1000), (unsigned long long)g_copies,
         (unsigned long long)(g_flush_ns / 1000000ull), (unsigned long long)(g_ntcopy_ns / 1000000ull));
    flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
         "no-gen frames: direct_flips %llu copied %llu switches %llu waited_for_present %llu (direct flip %s)\n",
         (unsigned long long)g_off_gpu_flips, (unsigned long long)g_off_copied, (unsigned long long)g_off_switches,
         (unsigned long long)g_off_waits_present, g_off_direct ? "on" : "off: /data/ps5-fg/switches/off-copy");
    flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
         "multi: gens %u vblank_us %llu period_ticks %llu refresh_rc 0x%08x restore_rate %d | made by gens: 0:%llu 1:%llu "
         "2:%llu | gate %s waits %llu wait_ms %llu timeouts %llu rearms %llu | gens changes %llu | 30->60 at 120 Hz %s "
         "(changes %llu, flip rate rc 0x%08x)\n"
         "pacing: tsc_hz %llu pending_now %lld pending_max %lld bp_waits %llu bp_wait_ms %llu guard_waits %llu "
         "guard_timeouts %llu flip_retries %llu vo_flips %llu\n"
         "label loop: state %s arms %llu pauses %llu real_fallback_flips %llu | compute_barrier %u published %llu "
         "worker_done %llu real_flips %llu (last rc %d) real_only %llu label_wait_ms %llu label_timeouts %llu "
         "fallbacks %llu label_now %u\n",
         (unsigned)g_gens, (unsigned long long)(g_vblank_ticks * 1000000ull / (g_tsc_hz ? g_tsc_hz : 1)),
         (unsigned long long)g_period_ticks, (unsigned)g_refresh_rc, (int)g_game_flip_rate,
         (unsigned long long)g_gen_made[0], (unsigned long long)g_gen_made[1], (unsigned long long)g_gen_made[2],
         g_gens < 2 ? "n/a" : (g_gate_on ? "on" : "off (cooling down)"), (unsigned long long)g_gate_waits,
         (unsigned long long)(g_gate_wait_ns / 1000000ull), (unsigned long long)g_gate_timeouts,
         (unsigned long long)g_gate_rearms, (unsigned long long)g_gens_changes, g_hold2 ? "ON" : "off",
         (unsigned long long)g_hold2_changes, (unsigned)g_rate_rc,
         (unsigned long long)g_tsc_hz, (long long)(g_handle >= 0 ? vo_pending((int32_t)g_handle) : -9),
         (long long)g_pending_max, (unsigned long long)g_bp_waits, (unsigned long long)(g_bp_wait_ns / 1000000ull),
         (unsigned long long)g_guard_waits, (unsigned long long)g_guard_timeouts, (unsigned long long)g_flip_retries,
         (unsigned long long)g_vo_flips, g_fatal ? "STOPPED (error)" : g_stopped ? "off" : "ON",
         (unsigned long long)g_arms, (unsigned long long)g_pauses, (unsigned long long)g_real_fallback_flips,
         g_vkdevice ? ps5vk_debug_compute_barrier(g_vkdevice) : 9u, (unsigned long long)g_flip_seq,
         (unsigned long long)g_worker_done, (unsigned long long)g_real_flips, (int)g_last_real_rc,
         (unsigned long long)g_real_only, (unsigned long long)(g_label_wait_ns / 1000000ull),
         (unsigned long long)g_label_timeouts, (unsigned long long)g_label_fallbacks, g_label ? (unsigned)*g_label : 0u);
    {
        uint64_t even = 0;
        const bool is_even = even_gap(&even);
        flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
             "even pacing: %s%s | measured real interval %.2f ms (%.2f fps) flip gap %.2f ms | blocks %llu grid_waits %llu "
             "grid_wait_ms %llu resyncs %llu\n",
             g_even_off ? "OFF (switch)" : "automatic", is_even ? ", spreading blocks now" : ", vblank spacing now",
             g_real_ivl_ticks && g_tsc_hz ? (double)g_real_ivl_ticks * 1000.0 / (double)g_tsc_hz : 0.0,
             g_real_ivl_ticks ? (double)g_tsc_hz / (double)g_real_ivl_ticks : 0.0,
             g_tsc_hz ? (double)pace_gap_ticks() * 1000.0 / (double)g_tsc_hz : 0.0, (unsigned long long)g_vrr_blocks,
             (unsigned long long)g_vrr_grid_waits, (unsigned long long)(g_vrr_grid_wait_ns / 1000000ull),
             (unsigned long long)g_vrr_resyncs);
    }
}

extern "C" uint32_t *sceAgcCbReleaseMem(void *buffer, uint8_t event, int16_t control, uint64_t a, int8_t b,
                                        void *c, uint32_t d, uint64_t e, uint16_t f, uint16_t g, int8_t h,
                                        int32_t i);

/* wait until the GPU has written a label >= seq (frames complete in order) */
static bool wait_label(uint32_t seq)
{
    const uint64_t t0 = tsc();
    bool looked = false; /* the label had not landed at the first look */
#if G6_MVVIEW
    g_fxo_frames++;
    ul_fx_frame(); /* the L3+R3 effect just started: its descriptors re-pointed before more of its frames run */
#endif
    for (uint32_t spin = 0;; spin++)
    {
        ps5vk_flush_cpu_cache((const void *)g_label, 4);
        if ((int32_t)(*g_label - seq) >= 0)
        {
            const uint64_t done_t = tsc();
            antilag_on_gpu_done(seq, done_t);
            g_label_wait_ns += TSC_NS(t0, done_t);
#if G6_MVVIEW
            if (looked)
                ul_fxo_frame_landed(); /* the GPU just finished this frame: the L3+R3 effect's own memory goes in */
#endif
            return true;
        }
        if (!looked)
        {
            looked = true;
#if G6_MVVIEW
            ul_fxo_frame_wait(); /* the L3+R3 effect's colour image worked out while the GPU is busy */
#endif
        }
        if (TSC_NS(t0, tsc()) > 500000000ull) /* 0.5 s: something is wrong; flip anyway */
        {
            g_label_wait_ns += TSC_NS(t0, tsc());
            g_label_timeouts++;
            return false;
        }
        if (spin < 2000)
            __asm__ volatile("pause");
        else
            usleep(100);
    }
}

/* the chain: submit, open the gate for this frame, then wait for it */
static bool submit_gate_wait(VkCommandBuffer cmd, uint64_t seq)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    const VkResult r = vkQueueSubmit(g_queue, 1, &si, VK_NULL_HANDLE);
    __atomic_store_n(&g_chain_gate, seq, __ATOMIC_RELEASE);
    if (r != VK_SUCCESS)
    {
        g_last_submit_rc = (int64_t)r;
        stop_loop("vkQueueSubmit failed (chain)");
        return false;
    }
    if (vkQueueWaitIdle(g_queue) != VK_SUCCESS)
    {
        stop_loop("vkQueueWaitIdle failed (chain)");
        return false;
    }
    return true;
}

/* ---- the chain INSIDE THE GAME'S COMMAND STREAM (2026-11-28, HANDOFF item 42) ----
 * worker (frame_worker): when frame k is published it records k's chain and has the driver turn it into an inline
 *         block (ps5vk_ps5_build_inline: wait for "frame k copied", the chain, ps5vk's end packets writing the chain
 *         marker = k) - CPU only - then, when the game has rendered k (its label), copies k into LSFG's 3-frame ring
 *         and raises the copy flag to k.
 * hook    (flip_hook, frame k+1): after k+1's label it copies k's block INTO THE GAME'S DCB (space from sceAgcCbNop),
 *         so chain k runs on the GPU right after the game's frame k+1 - one chain per game frame, no ps5vk submission,
 *         no suspend point, nothing to queue behind. Copied, not called: an INDIRECT_BUFFER into the title's memory
 *         faults the GPU (ps5vk docs/M5_REFERENCE.md, B8).
 * present (present_thread): frame by frame, in order: once the hook of k+1 has taken k's block (or missed it), waits
 *         for the chain marker and shows gen 1/3, gen 2/3, real k - or k real-only when its chain did not run.
 * The GPU's wait for the copy flag sits in frame k+1's DCB, ahead of frame k+2 on the same ring, so the game cannot
 * render k+2 into the buffer being copied: no torn copies by construction. The copy flag is ALWAYS raised (even
 * after a label timeout), and a fatal stop raises it to the top, so the game's stream never waits on us forever. */
extern "C" uint32_t ps5vk_ps5_build_inline(VkCommandBuffer cmd, uint32_t *dst, uint32_t max_words,
                                            const void *wait_address, uint32_t wait_value, uint32_t *marker,
                                            uint32_t marker_value); /* patch_driver_ps5inline.py */
#if G6_MVFG
/* the early snapshot's block for `frame` (mvfg.inc), built by the worker right after the chain of frame - 2: one
 * dispatch, no wait, its own marker */
static void es_build(uint64_t frame)
{
    static bool said_built = false, said_hit = false;
    if (!g_es_on || !g_es_hooked || !g_es_cmds_ok || g_es_marker == nullptr)
        return;
    if (!said_hit && g_es_hits != 0)
    {
        said_hit = true;
        flog("/data/ps5-fg/logs/ps5-worker.txt",
             "early snapshot: running in the game's stream before PSSR (first frame %llu; built %llu, missed %llu)\n",
             (unsigned long long)g_es_last_hit, (unsigned long long)g_es_built, (unsigned long long)g_es_misses);
    }
    if ((frame % 1200u) == 0u)
        flog("/data/ps5-fg/logs/ps5-worker.txt", "early snapshot: at frame %llu: in the game's stream %llu, missed %llu (no room %llu, unreadable %llu), built %llu, build fails %llu\n",
             (unsigned long long)frame, (unsigned long long)g_es_hits, (unsigned long long)g_es_misses, (unsigned long long)g_es_fb_noroom,
             (unsigned long long)g_es_fb_unread, (unsigned long long)g_es_built, (unsigned long long)g_es_build_fails);
    es_slot &s = g_es_slots[frame % ES_RING];
    __atomic_store_n(&s.state, ES_NONE, __ATOMIC_RELEASE);
    VkCommandBuffer const cmd = g_es_cmds[frame % ES_RING];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS)
    {
        g_es_build_fails++;
        return;
    }
    const bool rec = es_record(cmd, frame);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS || !rec)
    {
        g_es_build_fails += rec;
        return;
    }
    const uint32_t n = ps5vk_ps5_build_inline(cmd, s.buf, ES_MAX_WORDS, nullptr, 0, (uint32_t *)g_es_marker, (uint32_t)frame);
    if (n == 0)
    {
        g_es_build_fails++;
        return;
    }
    s.frame = frame;
    s.words = n;
    __atomic_store_n(&s.state, ES_READY, __ATOMIC_RELEASE);
    g_es_built++;
    if (!said_built)
    {
        said_built = true;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "early snapshot: first block built (frame %llu, %u words)\n",
             (unsigned long long)frame, n);
    }
}
#endif
/* weak: if the loader could not resolve it, the address is 0 and nothing is inlined (real frames only) */
extern "C" uint32_t *sceAgcCbNop(void *cb, uint32_t dwords) __attribute__((weak));
/* the AGC command buffer's head (ps5vk_private.h, struct ps5vk_agc_command_buffer) */
struct agc_cb_head
{
    uint32_t *bottom, *top, *up, *down;
};
#define INLINE_MAX_WORDS (48u * 1024u)
enum
{
    SLOT_NONE = 0,
    SLOT_READY = 1,
    SLOT_CALLED = 2,
    SLOT_MISSED = 3
};
#define EARLY_LW_MAX 64u
#define EARLY_CP_MAX 512u
struct chain_slot
{
    volatile int state;
    uint64_t seq;
    uint32_t words;
    uint32_t gens; /* generated frames the chain writes (0: LSFG still building its history) */
    uint32_t buf[INLINE_MAX_WORDS];
    /* the early timing's pieces before the chain, and what the hook checks (early.inc) */
    uint32_t lw_words, lw[EARLY_LW_MAX];       /* the wait for the frame's own label */
    uint32_t cp_words[2], cp[2][EARLY_CP_MAX]; /* the copy-in, one per game display buffer */
    uintptr_t cp_src[2];                       /* the game buffer each copy-in reads */
    uint32_t mv[2][8];                         /* the game's motion and depth descriptors the chain was recorded with */
    uint32_t post_fence;                       /* the fence value once the sharpening is over (0: none) */
    void *frame;                               /* the ring image the block fills */
    uint32_t target;                           /* its output set */
    int post_slot;                             /* post_rcas.inc's picture it sharpened into (-1: none) */
};
static chain_slot g_slots[3];
static volatile bool g_inline_on = true;
static bool g_layout_checked = false;
static volatile uint64_t *g_copy_flag = nullptr; /* CPU-written, GPU-waited: the last frame copied into the ring */
static volatile uint32_t *g_chain_marker = nullptr; /* GPU-written: the last chain that finished */
static uint64_t g_inline_calls = 0, g_inline_misses = 0, g_inline_bad = 0, g_build_fails = 0, g_inline_words = 0;
static uint64_t g_marker_timeouts = 0, g_marker_wait_ns = 0;
static int64_t g_nop_delta = 0; /* what sceAgcCbNop moved the write pointer by, the first time */

static void raise_copy_flag(uint64_t seq)
{
    if (!g_copy_flag)
        return;
    if ((int64_t)(seq - *g_copy_flag) > 0 || seq == UINT64_C(0xfffffff0))
        *g_copy_flag = seq;
    ps5vk_flush_cpu_cache((const void *)g_copy_flag, 8);
}

/* the hook, on the game's flip thread: frame prev's block after this frame's label (`label` = that packet) */
static void inline_chain_into(void *cb, const uint32_t *label, uint64_t prev)
{
    if (!g_inline_on || prev == 0 || cb == nullptr || !sceAgcCbNop)
        return;
    chain_slot &s = g_slots[prev % 3];
    int ready = SLOT_READY;
    if (s.seq != prev || !__atomic_compare_exchange_n(&s.state, &ready, SLOT_CALLED, false, __ATOMIC_ACQ_REL,
                                                      __ATOMIC_ACQUIRE))
    {
        g_inline_misses++;
        EV("%llu ms: miss in the hook: block %llu not ready (slot seq %llu state %d, worker done %llu)\n",
           (unsigned long long)ev_ms(), (unsigned long long)prev, (unsigned long long)s.seq, (int)s.state,
           (unsigned long long)g_worker_done);
        return;
    }
    agc_cb_head *const c = (agc_cb_head *)cb;
    if (!g_layout_checked)
    {
        /* the label packet sceAgcCbReleaseMem just wrote is 8 words and ends at the write pointer */
        g_layout_checked = true;
        if (c->up != label + 8 || c->bottom > c->up || c->up > c->down)
        {
            g_inline_on = false;
            g_inline_bad++;
            __atomic_store_n(&s.state, SLOT_MISSED, __ATOMIC_RELEASE);
            return;
        }
    }
    uint32_t *const p = sceAgcCbNop(cb, s.words);
    const int64_t delta = p ? (int64_t)(c->up - p) : -1;
    if (g_nop_delta == 0)
        g_nop_delta = delta;
    if (!p || (delta != (int64_t)s.words && delta != (int64_t)s.words + 1))
    {
        /* not what this code expects of sceAgcCbNop: leave its NOP (harmless) and stop inlining */
        g_inline_on = false;
        g_inline_bad++;
        __atomic_store_n(&s.state, SLOT_MISSED, __ATOMIC_RELEASE);
        return;
    }
    memcpy(p, s.buf, (size_t)s.words * sizeof(uint32_t));
    if (delta == (int64_t)s.words + 1)
        p[s.words] = 0xffff1000u; /* a one-word type-3 NOP for the extra word */
    g_inline_calls++;
    g_inline_words += s.words;
}

static void inline_counters_append(void)
{
    flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
         "inline: %s cmd_ring %s (switches %llu) calls %llu misses %llu bad %llu build_fails %llu avg_words %llu "
         "nop_delta %lld | marker_wait_ms %llu marker_timeouts %llu | copy_flag %llu chain_marker %u\n",
         g_inline_on ? "on" : "OFF", g_cmd_ring_ok && g_cmd_ring_on ? "on" : "OFF",
         (unsigned long long)g_cmd_ring_switches, (unsigned long long)g_inline_calls, (unsigned long long)g_inline_misses,
         (unsigned long long)g_inline_bad, (unsigned long long)g_build_fails,
         (unsigned long long)(g_inline_calls ? g_inline_words / g_inline_calls : 0), (long long)g_nop_delta,
         (unsigned long long)(g_marker_wait_ns / 1000000ull), (unsigned long long)g_marker_timeouts,
         (unsigned long long)(g_copy_flag ? *g_copy_flag : 0), g_chain_marker ? (unsigned)*g_chain_marker : 0u);
#if G6_MVFG
    flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
         "mvfg: %s ready %d switches %llu blocks %llu generating %llu | stale %s blocks %llu (no new motion: menus) "
         "upscaler calls %llu, per block 0:%llu 1:%llu 2:%llu 3+:%llu | cuts %s %llu (flag %llu, fov %llu) blocks %llu | "
         "mv_corrupt %llu (max %u) | display %s, ours registered %s, format pauses %llu%s\n",
         g_fg_on ? "ON" : "off (LSFG)", (int)g_fg_ready, (unsigned long long)g_fg_switches,
         (unsigned long long)g_fg_blocks, (unsigned long long)g_fg_gen_blocks, g_fg_stale_on ? "on" : "OFF",
         (unsigned long long)g_fg_stale_blocks, (unsigned long long)g_mv_calls,
         (unsigned long long)g_fg_call_hist[0], (unsigned long long)g_fg_call_hist[1],
         (unsigned long long)g_fg_call_hist[2], (unsigned long long)g_fg_call_hist[3], g_fg_cut_on ? "on" : "OFF",
         (unsigned long long)g_mv_cuts, (unsigned long long)g_mv_cuts_flag, (unsigned long long)g_mv_cuts_fov,
         (unsigned long long)g_fg_cut_blocks, (unsigned long long)g_fg_mv_corrupt_blocks,
         (unsigned)g_fg_mv_corrupt_max, g_fg_hdr ? "10-bit" : "8-bit",
         g_fg_reg_fmt < 0 ? "not known yet" : g_fg_reg_fmt ? "10-bit" : "8-bit", (unsigned long long)g_fg_fmt_blocks,
         g_fg_fmt_block ? " (PAUSED now)" : "");
    lsfg_hdr_counters_append();
#if G6_FSR3
    flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
         "fsr3: %s (%s) ready %d fi_ready %d switches %llu blocks %llu generating %llu | luma %ux%u levels %d | "
         "vectors: early snapshot %llu, live %llu (snapshot pass %s)\n",
         g_fsr3_on ? "ON" : "off", g_fsr3_fi_ready ? "FI+OF" : "OF-only",
         (int)g_fsr3_ready, (int)g_fsr3_fi_ready, (unsigned long long)g_fsr3_switches,
         (unsigned long long)g_fsr3_blocks, (unsigned long long)g_fsr3_gen_blocks, FSR3_LW, FSR3_LH, FSR3_LEVELS,
         (unsigned long long)g_fsr3_snap_blocks, (unsigned long long)g_fsr3_live_blocks, g_fsr3_snap_ok ? "ok" : "not built");
#endif
    post_rcas_counters_append();
#endif
}

/* ---- presentation, in order ---- */
struct present_job
{
    label_slot f;
    uint64_t seq;
    uint32_t gens;   /* generated frames to show (0 = real only) */
    uint32_t target; /* LSFG's output set holding them */
    const void *real;
    bool real_gpu;   /* the real frame's source is GPU-written (the game's buffer): flush before the copy */
    int pre_buf = -1;    /* our buffer the real frame was already copied into (present_frame_job), or -1 */
    uint64_t t_ready = 0; /* when its frame was done on the GPU and queued (the latency counter) */
};
/* the latency counter (ps5-lsfg-run.txt): a real frame's flip reaching VideoOut, from its job being queued, and the
 * flips VideoOut held then; the early timing's one-off drops of a queued pair (present_now) */
static uint64_t g_lat_ns[2] = {}, g_lat_max[2] = {}, g_lat_n[2] = {}, g_lat_extra[2] = {}; /* [0] late, [1] early */
static uint64_t g_lat_precopied = 0, g_lat_precopied_post = 0, g_early_drops = 0;
/* the late timing's one-off drops of a pair queued behind the screen (present_now; /data/ps5-fg/switches/nolatedrop = off) */
static uint64_t g_late_drops = 0;
static volatile bool g_late_drop_on = true;
/* #153's drain in the flip hook: FSR3 in the late timing has its own way out of a queued pair */
static inline bool late_hook_drains(void)
{
#if G6_FSR3
    return g_fsr3_on;
#else
    return false;
#endif
}
/* a real flip VideoOut took: shown once its count reaches today's plus the flips pending (this one included) */
static void lat_screen_push(int32_t handle, uint64_t ready, bool early)
{
    uint64_t st[16] = {0};
    if (sceVideoOutGetFlipStatus(handle, st) != 0)
        return;
    if (g_ls_tail - g_ls_head >= LS_QUEUE) /* full (no look for a while): the oldest goes */
    {
        g_ls_head++;
        g_ls_missed++;
    }
    g_ls_q[g_ls_tail % LS_QUEUE] = ls_wait{st[0] + (uint64_t)(int64_t)(int32_t)(st[6] >> 32), ready, early};
    g_ls_tail++;
}
/* a look at VideoOut (its flip status: [0] flips shown, [2] the last one's time on the TSC, [6] >> 32 flips pending -
 * as vo_pending reads it): waiting flips already passed are missed; the oldest one shown last right now is timed. A
 * reading that is not 0..300 ms after the frame was done is not counted (the first few are logged) */
static void lat_screen_poll(int32_t handle)
{
    if (!g_lat_disp_on)
    {
        g_ls_head = g_ls_tail;
        return;
    }
    if (g_ls_head == g_ls_tail)
        return;
    uint64_t st[16] = {0};
    if (sceVideoOutGetFlipStatus(handle, st) != 0)
        return;
    while (g_ls_head != g_ls_tail && g_ls_q[g_ls_head % LS_QUEUE].count < st[0])
    {
        g_ls_head++;
        g_ls_missed++;
    }
    if (g_ls_head == g_ls_tail || g_ls_q[g_ls_head % LS_QUEUE].count != st[0])
        return;
    const ls_wait w = g_ls_q[g_ls_head % LS_QUEUE];
    g_ls_head++;
    const int64_t d = (int64_t)(st[2] - w.ready);
    const bool ok = d > 0 && (uint64_t)d < g_tsc_hz * 3u / 10u;
    if (g_ls_logged < 4 || (!ok && g_ls_logged < 8))
    {
        g_ls_logged++;
        flog("/data/ps5-fg/logs/ps5-worker.txt",
             "latency: flip status shown %llu (waited for %llu) [1] %llu [2] %llu | frame done at %llu, now %llu -> %s\n",
             (unsigned long long)st[0], (unsigned long long)w.count, (unsigned long long)st[1], (unsigned long long)st[2],
             (unsigned long long)w.ready, (unsigned long long)tsc(), ok ? "counted" : "not counted");
    }
    if (!ok)
    {
        g_ls_bad++;
        return;
    }
    const int e = w.early ? 1 : 0;
    const uint64_t ns = TSC_NS(w.ready, st[2]);
    g_ls_ns[e] += ns;
    g_ls_n[e]++;
    if (ns > g_ls_max[e])
        g_ls_max[e] = ns;
    static uint64_t win_ns = 0, win_n = 0, win_t0 = 0;
    win_ns += ns;
    win_n++;
    const uint64_t now = tsc();
    if (win_t0 == 0)
        win_t0 = now;
    else if (TSC_NS(win_t0, now) >= 1000000000ull)
    {
        g_lat_screen_ms = (int)((double)win_ns / 1e6 / (double)win_n + 0.5);
        win_ns = win_n = 0;
        win_t0 = now;
    }
}
static volatile uint64_t g_present_done = 0;    /* the last seq fully shown */
static volatile uint64_t g_present_started = 0; /* the last seq whose chain is over (it ran, or was missed) */

/* one shown image to /data (the frame capture): its bytes as shown, tiled; and a line in the index */
static void capture_image(const void *image, uint64_t seq, const char *kind, uint32_t gens, uint32_t target)
{
    char path[96];
    snprintf(path, sizeof(path), "/data/ps5-fg/captures/ps5-cap-%02llu-%llu-%s.raw", (unsigned long long)g_capture_index,
             (unsigned long long)seq, kind);
    const uint64_t t0 = tsc();
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    int64_t written = -1;
    if (fd >= 0)
    {
        written = 0;
        const uint8_t *p = (const uint8_t *)image;
        size_t left = (size_t)g_buf_bytes;
        while (left > 0)
        {
            const size_t chunk = left < (4u << 20) ? left : (4u << 20);
            const ssize_t w = write(fd, p, chunk);
            if (w <= 0)
                break;
            written += w;
            p += w;
            left -= (size_t)w;
        }
        close(fd);
    }
    flog("/data/ps5-fg/captures/ps5-cap-index.txt", "%02llu seq %llu %s gens %u target %u bytes %lld write_ms %llu\n",
         (unsigned long long)g_capture_index, (unsigned long long)seq, kind, gens, target, (long long)written,
         (unsigned long long)(TSC_NS(t0, tsc()) / 1000000ull));
    g_capture_index++;
}

/* how many of a block's generated frames a set keeps: all that fit beside its two real frames. A Pro with PSSR, FSR3
 * and sharpening has room for 3 images only (mvcalib.inc cap_alloc), and a 40 -> 120 set needs 4: until TEST 5G no
 * set ever completed there ("capture gave up", 2026-12-06 auto-drive A/B); now it keeps the first generated frame */
static inline uint32_t cap_keep(uint32_t gens)
{
    const int room = g_cap_n - 2;
    return room <= 0 ? 0u : (gens < (uint32_t)room ? gens : (uint32_t)room);
}
static void present_now(const present_job &j)
{
    const uint64_t t0 = tsc();
    g_pace_prev = 0; /* the first flip of a block is not held */
    const int32_t h = (int32_t)j.f.handle;
    lat_screen_poll(h); /* a real flip waiting to be shown: perhaps the last one shown now */
    uint32_t shown = 0;
    const bool capture = __atomic_load_n(&g_capture_left, __ATOMIC_ACQUIRE) > 0;
    /* the early timing: a job arrives as its frame is done, so VideoOut should be about through the last one's flips.
     * Holding more than this job's generated frames means a pair queued behind the screen (after a hitch, at the frame
     * cap nothing drains it): one frame of latency for as long as it stays. This job shows its real frame only, once.
     * (PR #153's drain held the game instead, which in the early timing cost frames.) */
    uint32_t gens = j.gens;
    if (g_early && g_lat_drop_on && gens && vo_pending(h) > (int64_t)gens)
    {
        gens = 0;
        g_early_drops++;
    }
    /* the late timing (LSFG always; MOTION / FSR3 with Frame timing LATE): the same pair can stay queued behind the
     * screen after a hitch or a menu close, and only FSR3 had a way out (#153's drain in the hook, kept as it was). A
     * job arrives a frame after its own there, so one reading over is not yet stuck: two jobs in a row are - then this
     * job shows its real frame only, once (V0.10 TEST 3; /data/ps5-fg/switches/nolatedrop = off, live) */
    else if (!g_early && g_late_drop_on && gens && !late_hook_drains())
    {
        static int s_late_over = 0;
        if (vo_pending(h) > (int64_t)gens)
        {
            if (++s_late_over >= 2)
            {
                s_late_over = 0;
                gens = 0;
                g_late_drops++;
            }
        }
        else
            s_late_over = 0;
    }
    hitch_block(j.seq, j.t_ready, t0, gens); /* the hitch recorder: this block's times (hitch.inc) */
    for (uint32_t g = 0; g < gens; g++)
    {
        void *out = g_backend->OutputMapped(g, j.target);
        if (!out)
            break;
        hitch_next(j.seq, (uint8_t)(g < 2 ? g : 1), gens);
        const uint32_t b = take_buffer(h);
        /* a generated frame is worth 2 vblanks of retrying, no more; the output is GPU-written */
        g_submitted++;
        if (show(h, b, out, true, (int32_t)j.f.mode, (int64_t)j.f.arg, 2, nullptr))
        {
            g_submit_ok++;
            shown++;
        }
        else
            g_last_rc = -1;
        /* after show(): its copy flushed the output's CPU cache lines, so these bytes are fresh */
        if (capture && g < cap_keep(j.gens) && g_cap_have == 1 + (int)g && j.seq == g_cap_seq0 + 1)
        {
            memcpy(g_cap_img[1 + g], out, (size_t)g_buf_bytes);
            g_cap_have = 2 + (int)g;
        }
    }
    g_gen_made[shown < 3 ? shown : 2]++;
    if (shown)
        g_generated++;
    else
        g_real_only++;
    if (j.real)
    {
        int32_t rc = 0;
        hitch_next(j.seq, 2, gens);
        if (j.pre_buf >= 0)
            (void)show_filled(h, (uint32_t)j.pre_buf, (int32_t)j.f.mode, (int64_t)j.f.arg, 30, &rc);
        else
            (void)show(h, take_buffer(h), j.real, j.real_gpu, (int32_t)j.f.mode, (int64_t)j.f.arg, 30, &rc);
        if (rc == 0 && j.t_ready)
        {
            if (g_lat_disp_on)
                lat_screen_push(h, j.t_ready, g_early); /* to the screen: timed when it is shown (lat_screen_poll) */
            const int e = g_early ? 1 : 0;
            const uint64_t ns = TSC_NS(j.t_ready, tsc());
            g_lat_ns[e] += ns;
            g_lat_n[e]++;
            if (ns > g_lat_max[e])
                g_lat_max[e] = ns;
            {
                static uint64_t win_ns = 0, win_n = 0, win_t0 = 0;
                const uint64_t now = tsc();
                win_ns += ns;
                win_n++;
                if (win_t0 == 0)
                    win_t0 = now;
                else if (TSC_NS(win_t0, now) >= 1000000000ull)
                {
                    g_lat_recent_ms = (int)((double)win_ns / 1e6 / (double)win_n + 0.5);
                    win_ns = win_n = 0;
                    win_t0 = now;
                }
            }
            /* the flips VideoOut holds beyond this job's own (its generated frames and its real one) */
            const int64_t extra = vo_pending(h) - (int64_t)(shown + 1u);
            g_lat_extra[e] += extra > 0 ? (uint64_t)extra : 0u;
        }
        if (capture)
        {
            if (j.gens >= 1 && cap_keep(j.gens) >= 1 && g_cap_have == 1 + (int)cap_keep(j.gens) && j.seq == g_cap_seq0 + 1)
            {
                memcpy(g_cap_img[1 + cap_keep(j.gens)], j.real, (size_t)g_buf_bytes);
                g_cap_have = CAP_COMPLETE;
            }
            /* this real frame may be the j-1 of the next block - only out of a block that had all its generated
             * frames itself: the block after a real-only one shows its real frame three times (seen in two captured
             * sets: both generated frames equal to real j), which says nothing about the picture in normal running.
             * 2026-12-03: one generated frame (30 -> 60) as well as two */
            else if (j.gens >= 1 && shown == j.gens && cap_keep(j.gens) >= 1)
            {
                memcpy(g_cap_img[0], j.real, (size_t)g_buf_bytes);
                g_cap_seq0 = j.seq;
                g_cap_have = 1;
            }
            else
                g_cap_have = 0;
        }
        if (__atomic_load_n(&g_ui_real_left, __ATOMIC_ACQUIRE) > 0)
        {
            capture_image(j.real, j.seq, "real", j.gens, j.target);
            __atomic_sub_fetch(&g_ui_real_left, 1, __ATOMIC_ACQ_REL);
        }
        g_last_real_rc = rc;
        g_real_flips++;
        if (rc != 0)
        {
            if (flip_retry(h, (int32_t)j.f.buf, (int32_t)j.f.mode, (int64_t)j.f.arg, 30) == 0)
                g_vo_flips++;
            g_real_fallback_flips++;
            stop_loop("a real flip into our buffers failed");
        }
    }
    menu_status(g_real_flips, g_submit_ok);
    g_present_last_ns = TSC_NS(t0, tsc());
    g_copyout_ns += g_present_last_ns;
    g_present_jobs++;
    if (capture && g_cap_have == CAP_COMPLETE)
    {
        /* the set is complete: the slow part - 100 / 134 MB to /data - goes to mvview's writer thread, so that presentation
         * goes on (without it: written right here, as before) */
        g_cap_have = 0;
        g_cap_set_seq = j.seq;
        g_cap_set_gens = j.gens;
        g_cap_set_keep = cap_keep(j.gens);
        g_cap_set_target = j.target;
        __atomic_store_n(&g_capture_left, 0, __ATOMIC_RELEASE); /* no further copies into the buffers being written */
        if (g_mv_writer_ok)
            g_cap_write_req = true;
        else
            cap_write_set();
    }
    else if (capture && __atomic_sub_fetch(&g_capture_left, 1, __ATOMIC_ACQ_REL) == 0)
    {
        g_cap_have = 0;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: capture gave up (no complete real / generated / real set in %d blocks)\n", CAPTURE_TRIES);
    }
    g_pace_prev = 0;
    __atomic_store_n(&g_present_done, j.seq, __ATOMIC_RELEASE);
}

/* the four staged images of a complete set to /data, then the line the test scripts wait for (the writer thread) */
static void cap_write_set(void)
{
    const uint64_t t0 = tsc();
    capture_image(g_cap_img[0], g_cap_seq0, "real", 0, g_cap_set_target);
    if (g_cap_set_gens >= 2)
    {
        capture_image(g_cap_img[1], g_cap_set_seq, "gen1of3", g_cap_set_gens, g_cap_set_target);
        if (g_cap_set_keep >= 2) /* 3 images of room: the first generated frame only */
            capture_image(g_cap_img[2], g_cap_set_seq, "gen2of3", g_cap_set_gens, g_cap_set_target);
    }
    else
        capture_image(g_cap_img[1], g_cap_set_seq, "gen1of2", g_cap_set_gens, g_cap_set_target);
    capture_image(g_cap_img[1 + g_cap_set_keep], g_cap_set_seq, "real", g_cap_set_gens, g_cap_set_target);
    flog("/data/ps5-fg/logs/ps5-worker.txt", "live: capture done (%llu images, written in %llu ms off the present thread)\n",
         (unsigned long long)g_capture_index, (unsigned long long)(TSC_NS(t0, tsc()) / 1000000ull));
}

/* the jobs the worker queues for the present thread: a frame, its ring image, and its chain slot */
#include "copyin.inc" /* the game's frame into the ring image on the GPU, first in each block */

struct frame_job
{
    label_slot f;
    uint64_t seq;
    uint32_t target;
    const void *frame;  /* LSFG's ring image with this frame (the real one) */
    bool chained;       /* a block was built for it (its slot holds the decision) */
    int post_slot;      /* the block sharpened the real frame into this picture of post_rcas.inc's (-1: it did not) */
    bool gpu_copy;      /* its block copies the frame into the ring image (copyin.inc), not the worker */
    uint64_t t_ready = 0; /* set by queue_frame_job: the frame is done on the GPU */
    uint32_t post_fence = 0; /* early timing: the fence value once its block's sharpening is over (0: none) */
    bool label_wait = false; /* queued before its frame was done: present_frame_job waits for the label */
};
#define FJOB_RING 8
static frame_job g_fjobs[FJOB_RING];
static volatile uint64_t g_fjobs_pushed = 0, g_fjobs_taken = 0;

/* the early timing: the present thread's own wait for a frame's label - asleep until ~2 ms before the next label is
 * due (the last label plus the frames' interval), then spinning, so the frame is taken the moment it lands. Returns
 * when it was seen. */
static uint64_t g_lat_label_t = 0, g_lat_label_dt = 0, g_lat_nap_ns = 0, g_lat_naps = 0;
static uint64_t lat_wait_label(uint32_t seq)
{
    const uint64_t t0 = tsc(), lead = g_tsc_hz / 500u; /* 2 ms */
    for (;;)
    {
        ps5vk_flush_cpu_cache((const void *)g_label, 4);
        const uint64_t now = tsc();
        if ((int32_t)(*g_label - seq) >= 0)
        {
            if (g_lat_label_t && now - g_lat_label_t < g_tsc_hz / 5u) /* the interval, smoothed (a pause: not counted) */
                g_lat_label_dt = g_lat_label_dt ? (g_lat_label_dt * 7u + (now - g_lat_label_t)) / 8u : now - g_lat_label_t;
            g_lat_label_t = now;
            return now;
        }
        if (TSC_NS(t0, now) > 500000000ull)
            return now;
        if (g_ls_head != g_ls_tail && g_lat_handle >= 0)
            lat_screen_poll(g_lat_handle);
        if (!g_lat_spin_on || (g_lat_label_t && g_lat_label_dt && now + lead < g_lat_label_t + g_lat_label_dt))
        {
            const uint64_t n0 = tsc();
            usleep(g_lat_spin_on ? 500 : 100);
            g_lat_nap_ns += TSC_NS(n0, tsc());
            g_lat_naps++;
        }
        else
            __asm__ volatile("pause");
    }
}

static bool marker_reached(uint64_t seq)
{
    ps5vk_flush_cpu_cache((const void *)g_chain_marker, 4);
    return (int32_t)(*g_chain_marker - (uint32_t)seq) >= 0;
}

static void present_frame_job(const frame_job &j)
{
    uint32_t gens = 0;
    bool chain_ran = false; /* its marker was reached: everything in the block ran */
    int pre_buf = -1;       /* our buffer the real frame was copied into while the block ran */
    /* the early timing's jobs come before their frame is done (early_frame): the frame's label, waited for here */
    g_lat_handle = (int32_t)j.f.handle;
    const uint64_t t_ready = g_early && j.f.label && j.label_wait ? lat_wait_label(j.f.label) : j.t_ready;
    bool pre_post = false;  /* ... the sharpened picture (not the game's frame) */
    if (j.chained)
    {
        chain_slot &s = g_slots[j.seq % 3];
        /* the hook of seq+1 takes the block or not; with no next frame for 1.5 periods (a pause), it is missed */
        const uint64_t w0 = tsc();
        for (;;)
        {
            const int st = __atomic_load_n(&s.state, __ATOMIC_ACQUIRE);
            if (st != SLOT_READY || s.seq != j.seq)
                break;
            /* build 12: the hook of seq+1 has already run and did not take the block (it became ready too late):
             * nobody will take it now, so it is missed at once. Waiting the 1.5 periods below for it made the present
             * thread late, the worker waited for the present thread, the next block was late too - one late block
             * turned into a second of dropped frames and a pause (the trace on 11.60). */
            /* the early timing (early.inc): the block's own frame's hook takes it, not the next one's */
            const int64_t passed = (int64_t)(__atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE) - j.seq);
            if (g_early ? passed >= 0 : passed > 0)
            {
                int ready = SLOT_READY;
                if (__atomic_compare_exchange_n(&s.state, &ready, SLOT_MISSED, false, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE))
                {
                    g_late_blocks++;
                    EV("%llu ms: block %llu was ready after the hook had passed: shown real-only, no wait\n",
                       (unsigned long long)ev_ms(), (unsigned long long)j.seq);
                }
                break;
            }
            if (TSC_NS(w0, tsc()) > TSC_NS(0, g_period_ticks + g_period_ticks / 2))
            {
                int ready = SLOT_READY;
                if (__atomic_compare_exchange_n(&s.state, &ready, SLOT_MISSED, false, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE))
                {
                    g_inline_misses++;
                    EV("%llu ms: miss in present: no next game frame for 1.5 periods after %llu\n",
                       (unsigned long long)ev_ms(), (unsigned long long)j.seq);
                }
                break;
            }
            usleep(100);
        }
        if (s.seq == j.seq && __atomic_load_n(&s.state, __ATOMIC_ACQUIRE) == SLOT_CALLED)
        {
            /* the early timing: the real frame is final in the game's buffer now (its label is seen), and the game's
             * next frame renders into its other buffer - copy it into one of ours while the GPU runs our block, so
             * only the generated frames are copied after the marker. Not when the block sharpens the real frame (the
             * picture shown is the block's) */
            const void *const game_src = (const void *)(uintptr_t)game_buf(j.f.buf);
            /* with 2 generated frames a job needs 3 of our 4 buffers besides the one on screen: none to claim early */
            const bool one_gen = s.gens <= 1u;
            if (g_early && one_gen && j.post_slot < 0 && game_src && g_lat_precopy_on)
            {
                pre_buf = take_buffer_now((int32_t)j.f.handle);
                if (pre_buf >= 0)
                {
                    menu_frame_copy((void *)(uintptr_t)g_our_bufs[pre_buf], game_src, (size_t)g_buf_bytes, true);
                    g_lat_precopied++;
                }
            }
#if G6_MVFG
            /* sharpened: the picture shown is the block's, done once its first dispatches are (the sharpening comes
             * first) - wait for that fence value, then copy it while the generator runs */
            else if (g_early && one_gen && j.post_slot >= 0 && j.post_slot < 3 && j.post_fence && g_lat_fence &&
                     g_post_mapped[j.post_slot] && g_lat_precopy_on)
            {
                const uint64_t w0 = tsc();
                for (;;)
                {
                    ps5vk_flush_cpu_cache((const void *)g_lat_fence, 4);
                    if ((int32_t)(*g_lat_fence - j.post_fence) >= 0 || marker_reached(j.seq))
                        break;
                    if (TSC_NS(w0, tsc()) > 100000000ull)
                        break;
                    if (g_lat_spin_on)
                        __asm__ volatile("pause"); /* the sharpening: well under a millisecond */
                    else
                        usleep(50);
                }
                ps5vk_flush_cpu_cache((const void *)g_lat_fence, 4);
                if ((int32_t)(*g_lat_fence - j.post_fence) >= 0 || marker_reached(j.seq))
                {
                    pre_buf = take_buffer_now((int32_t)j.f.handle);
                    if (pre_buf >= 0)
                    {
                        menu_frame_copy((void *)(uintptr_t)g_our_bufs[pre_buf], g_post_mapped[j.post_slot],
                                        (size_t)g_buf_bytes, true);
                        pre_post = true;
                        g_lat_precopied_post++;
                    }
                }
            }
#endif
            /* the chain runs after the game's next frame (early timing: after its own): wait for its marker (up to
             * 300 ms) */
            const uint64_t m0 = tsc();
            bool reached = false;
            while (!(reached = marker_reached(j.seq)))
            {
                if (TSC_NS(m0, tsc()) > 300000000ull)
                    break;
                if (g_early && g_lat_spin_on)
                    __asm__ volatile("pause"); /* the rest of our block: a few ms at most, taken the moment it ends */
                else
                    usleep(100);
            }
            g_marker_wait_ns += TSC_NS(m0, tsc());
            if (TSC_NS(m0, tsc()) > 30000000ull)
                EV("%llu ms: chain %llu took %llu ms to reach its marker (reached %d)\n", (unsigned long long)ev_ms(),
                   (unsigned long long)j.seq, (unsigned long long)(TSC_NS(m0, tsc()) / 1000000ull), (int)reached);
            chain_ran = reached;
            if (reached)
                gens = g_hide_gens ? 0 : s.gens; /* the A/B: chains still run in the game's stream, real frames only */
            else
                g_marker_timeouts++;
        }
    }
    /* a GPU copy-in whose block never ran: the ring image still holds an old frame, and the next block reads this one
     * as its previous frame. Copy it in on the CPU before that block may run. */
    if (j.gpu_copy && !chain_ran)
    {
        if (j.f.label)
            (void)wait_label(j.f.label);
        const void *src = (const void *)(uintptr_t)game_buf(j.f.buf);
        if (src && j.frame)
            frame_copy((void *)j.frame, src, (size_t)g_buf_bytes, true);
        g_ci_fallbacks++;
    }
    /* the ring image was written by the GPU: its CPU-cached lines are dropped before it is read */
    const bool frame_gpu = j.gpu_copy && chain_ran;
    /* this frame's chain is over (it ran, or it was missed): the worker may copy into the ring image it read; with
     * the GPU copy-in, the next block's copy flag may go up (sequentially consistent with copyin_release) */
    __atomic_store_n(&g_present_started, j.seq, __ATOMIC_SEQ_CST);
    copyin_after_started(j.seq);
#if G6_MVVIEW
    /* the calibration copies this frame's ring image BEFORE it is presented: once it is, the worker may refill it */
    if (frame_gpu && j.frame && cal_armed())
    {
        ps5vk_flush_cpu_cache_nofence(j.frame, (size_t)g_buf_bytes);
        _mm_mfence();
    }
#if G6_MVFG
    cal_after_present(j.seq, chain_ran, j.frame, g_fg_hdr); /* 10-bit frames: fetch_calib.py unpacks 2:10:10:10 */
#else
    cal_after_present(j.seq, chain_ran, j.frame, false);
#endif
    uimo_after_present(j.seq, chain_ran); /* the UI-motion capture: did its blocks' chains run */
    /* a UI-layer capture that ran in this frame's chain: its real frames are captured by this present and the next */
    mvview_before_present(j.seq, chain_ran);
#endif
#if G6_MVFG
    mvfg_after_chain(j.seq, chain_ran); /* phase 2: the UI masks' self-check */
    if (chain_ran && g_fg_tags_cpu)
    {
        ps5vk_flush_cpu_cache((const void *)&g_fg_tags_cpu[FG_TAG_MVC], 12);
        const uint32_t bad = g_fg_tags_cpu[FG_TAG_MVC + (uint32_t)((j.seq + (g_early ? 0ull : 1ull)) % 3ull)];
        if (bad > g_fg_mv_corrupt_max)
            g_fg_mv_corrupt_max = bad;
        if (bad >= 64u)
            g_fg_mv_corrupt_blocks++;
    }
    const bool use_post = chain_ran && j.post_slot >= 0 && j.post_slot < 3 && g_post_mapped[j.post_slot] != nullptr;
    present_now(present_job{j.f, j.seq, gens, j.target, use_post ? g_post_mapped[j.post_slot] : j.frame,
                            use_post || frame_gpu, use_post == pre_post ? pre_buf : -1, t_ready});
#else
    present_now(present_job{j.f, j.seq, gens, j.target, j.frame, frame_gpu, pre_buf, t_ready});
#endif
    for (bool &r : g_buf_res)
        r = false; /* a buffer claimed early and not flipped (the frame shown from elsewhere) is free again */
#if G6_MVVIEW
    /* after the frame is on screen; the save itself runs on mvview's writer thread */
    mvview_after_chain(j.seq, chain_ran, j.chained,
                       j.chained ? __atomic_load_n(&g_slots[j.seq % 3].state, __ATOMIC_ACQUIRE) : -1, g_inline_misses);
#endif
}

static void *present_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        const uint64_t taken = g_fjobs_taken;
        if (taken == __atomic_load_n(&g_fjobs_pushed, __ATOMIC_ACQUIRE))
        {
            usleep(100);
            continue;
        }
        const frame_job j = g_fjobs[taken % FJOB_RING];
        present_frame_job(j);
        __atomic_store_n(&g_fjobs_taken, taken + 1, __ATOMIC_RELEASE);
    }
    return nullptr;
}

/* everything queued has reached the screen */
static void drain_presents(void)
{
    while (__atomic_load_n(&g_fjobs_taken, __ATOMIC_ACQUIRE) != __atomic_load_n(&g_fjobs_pushed, __ATOMIC_ACQUIRE))
        usleep(100);
}

alignas(0x4000) static uint8_t g_present_stack[512u * 1024u];
static void early_init(void); /* early.inc, included with the worker */
static void start_present_thread(void)
{
    start_hk_thread();
    pthread_attr_t attr;
    pthread_t th = {};
    int rc_set = -99, rc_create = -99;
    if (pthread_attr_init(&attr) == 0)
    {
        rc_set = pthread_attr_setstack(&attr, g_present_stack, sizeof(g_present_stack));
        if (rc_set == 0)
            rc_create = pthread_create(&th, &attr, present_thread, nullptr);
        pthread_attr_destroy(&attr);
    }
    g_present_thread_ok = rc_create == 0;
    cp_start(); /* the copy pool's helpers (frame_copy) */
    {
        /* item 50: the command buffer ring */
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = CMD_RING;
        const VkResult r = g_vkdevice && g_pool ? vkAllocateCommandBuffers(g_vkdevice, &ai, g_cmds) : VK_ERROR_UNKNOWN;
        g_cmd_ring_ok = r == VK_SUCCESS;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "inline: command buffer ring of %d -> %d (%s)\n", CMD_RING, (int)r,
             g_cmd_ring_ok ? "each block keeps its own tables" : "single command buffer");
        copyin_init(g_vkdevice);
    }
    /* the copy flag and the chain marker share the frame label's GPU-visible page (zeroed at allocation) */
    g_copy_flag = (volatile uint64_t *)((volatile uint8_t *)g_label + 64);
    g_chain_marker = (volatile uint32_t *)((volatile uint8_t *)g_label + 128);
    early_init(); /* after the copy-in's pipeline and the label's page */
#if G6_MVFG
    {
        /* the early snapshot (mvfg.inc): its own command buffers (a block's tables must outlive it) and marker */
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = ES_RING;
        g_es_cmds_ok = g_vkdevice && g_pool && vkAllocateCommandBuffers(g_vkdevice, &ai, g_es_cmds) == VK_SUCCESS;
        g_es_marker = (volatile uint32_t *)((volatile uint8_t *)g_label + 192);
        if (g_es_cmds_ok)
            es_install();
        else
            flog("/data/ps5-fg/logs/ps5-worker.txt", "early snapshot: no command buffers - off\n");
    }
#endif
    flog("/data/ps5-fg/logs/ps5-worker.txt", "inline: present thread setstack %d create %d; copy flag %p, chain marker %p\n",
         rc_set, rc_create, (void *)g_copy_flag, (void *)g_chain_marker);
}

/* a frame shown straight from the game's buffer, after everything before it (the first frame after arming, gens 0) */
static void direct_frame(const label_slot &f, uint64_t seq)
{
    drain_presents();
    if (f.label)
        (void)wait_label(f.label);
    raise_copy_flag(seq);
    const void *src = (const void *)(uintptr_t)game_buf(f.buf);
    g_direct_frames++;
    __atomic_store_n(&g_present_started, seq, __ATOMIC_RELEASE);
    present_now(present_job{f, seq, 0, 0, src, true});
}

/* a frame the GPU flipped itself (the hook let the game's flip through): nothing to copy or show. Its bookkeeping, so
 * that the next frame of ours finds the pipeline where it expects it: shown, its copy flag up, and its GPU time for
 * Anti-Lag (the label wait, which holds up nothing on screen now) */
static void gpu_flip_frame(const label_slot &f, uint64_t seq)
{
    g_slots[seq % 3].state = SLOT_NONE;
    drain_presents();
    raise_copy_flag(seq);
    g_off_gpu_flips++;
    g_gen_made[0]++;
    g_real_only++;
    g_real_flips++;
    if (g_buf_bytes == MENU_FRAME_BYTES)
        g_menu_last_show = tsc(); /* our loop is on screen: the menu shortcut works (menu.inc's pad hook) */
    __atomic_store_n(&g_present_started, seq, __ATOMIC_RELEASE);
    __atomic_store_n(&g_present_done, seq, __ATOMIC_RELEASE);
    if (f.label)
        (void)wait_label(f.label);
}

static void queue_frame_job(const frame_job &j)
{
    if (j.frame)
        ring_user_set(j.frame, j.seq); /* copyin.inc: the GPU copy-in leaves this image alone while it is in use */
    if (!g_present_thread_ok)
    {
        present_frame_job(j);
        return;
    }
    while (__atomic_load_n(&g_fjobs_pushed, __ATOMIC_ACQUIRE) - __atomic_load_n(&g_fjobs_taken, __ATOMIC_ACQUIRE) >=
           FJOB_RING)
        usleep(100);
    g_fjobs[g_fjobs_pushed % FJOB_RING] = j;
    g_fjobs[g_fjobs_pushed % FJOB_RING].t_ready = tsc();
    __atomic_store_n(&g_fjobs_pushed, g_fjobs_pushed + 1, __ATOMIC_RELEASE);
    const uint64_t depth = g_fjobs_pushed - __atomic_load_n(&g_fjobs_taken, __ATOMIC_ACQUIRE);
    if (depth > g_queue_max)
        g_queue_max = depth;
}

/* every 120 real frames: the counters file (flips=, gen=, ...), off the frame path where a thread can take it */
static void request_counters(void)
{
    if ((g_flips % 120) != 0)
        return;
    if (g_hk_ok)
        g_hk_counters = true; /* written by the housekeeping thread: file I/O off the frame path (#93) */
    else
#if G6_MVVIEW
    if (g_mv_writer_ok)
        g_counters_req = true; /* build 12: written by the writer thread (file I/O off the frame worker) */
    else
#endif
        write_counters("running");
}
static void worker_frame_tail(uint32_t gens, bool built, uint64_t ring_wait_us, uint64_t copyin_us);
#include "early.inc" /* frame k's block right after frame k */
#include "timeline.inc" /* one line a minute: ps5-fg-timeline.txt */

static void worker_frame(const label_slot &f, uint64_t seq, bool first)
{
    g_flips++;
    const int32_t h = (int32_t)f.handle;
    if (!g_stopped)
    {
        /* every vblank on the handle while we run (the hook holds the game at its base rate) */
        g_handle = (int64_t)h;
        g_rate_rc = sceVideoOutSetFlipRate(h, g_hold2 ? 1 : 0); /* 2 vblanks a flip while 30 -> 60 is held */
        g_rate_calls++;
    }
    if (f.gpu_flip)
    {
        gpu_flip_frame(f, seq);
        if (first && g_backend)
            g_backend->Reset();
        request_counters();
        return;
    }
    const uint32_t gens = g_gens;
    if (first && !g_stopped)
    {
        /* armed: this arming's timing (early.inc); no block built before it may run */
        g_early = early_possible();
        g_early_arms += g_early ? 1u : 0u;
        for (chain_slot &o : g_slots)
        {
            int ready = SLOT_READY;
            (void)__atomic_compare_exchange_n(&o.state, &ready, SLOT_MISSED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
        flog(EARLY_LOG, "armed: %s timing\n", g_early ? "early" : "late");
    }
    if (g_early)
    {
        early_frame(f, seq, first, gens);
        return;
    }
    const void *src = (const void *)(uintptr_t)game_buf(f.buf);
    /* run 230716: the first frame after arming goes out real-only, straight; LSFG starts its history over */
    if (first || gens == 0 || !g_inline_on || !sceAgcCbNop || !src || !g_backend->FrameMapped() || !g_copy_flag)
    {
        g_slots[seq % 3].state = SLOT_NONE;
        if (gens == 0)
            g_off_copied++;
        direct_frame(f, seq);
        if (first && g_backend)
            g_backend->Reset();
        /* frame generation OFF (gens 0) runs every frame through here: its real frames still reach the counters
         * file, which the auto-launcher judges an OFF session by (#71) - it used to stop updating with OFF */
        request_counters();
        return;
    }

    /* 1. the chain, recorded and built into this frame's slot AT ONCE: it touches no pixels, so it waits for
     *    nothing - the block is ready long before the hook of seq+1 looks for it (waiting here first, for the ring
     *    image, made the hook miss blocks whenever the GPU was busy: 116 of 720 at flow 1.0). The block slot was
     *    seq-3's, copied into the game's DCB at hook seq-2. */
    chain_slot &s = g_slots[seq % 3];
    __atomic_store_n(&s.state, SLOT_NONE, __ATOMIC_RELEASE);
#if G6_MVFG
    /* LSFG with 10-bit display buffers (lsfg_hdr.inc): this block's view descriptors, and LSFG's history restart when
     * they change - before the ring image is taken, like every other Reset */
    const bool lh_ok = lsfg_hdr_prepare(gens, (uint32_t)(seq & 1));
#endif
    void *frame = g_backend->FrameMapped(); /* this frame's ring image, before Record moves on */
#if G6_MVFG
    const int ring_idx = post_rcas_ring_slot(frame);
#endif
    const uint32_t target = (uint32_t)(seq & 1);
    bool built = false;
    bool gpu_copy = false;
    int post_slot = -1;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    /* item 50: this block's own command buffer, so its tables outlive the next recordings until it has run */
    VkCommandBuffer const cmd = g_cmd_ring_ok && g_cmd_ring_on ? g_cmds[seq % CMD_RING] : g_cmd;
    if (vkResetCommandBuffer(cmd, 0) == VK_SUCCESS && vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS)
    {
        /* the frame into the ring image on the GPU, before anything in the block reads it (copyin.inc) */
        gpu_copy = g_ci_on && copyin_ring_free(frame, seq) && copyin_record(cmd, src, frame);
#if G6_MVFG
        /* item 51: the motion-vector generator in place of LSFG's chain, on the same ring and output images.
         * g_fg_copy: no trusted format yet or generation blocked - write the real frame through so our display
         * buffers never hold an old generated frame (the game keeps presenting them).
         * lh_ok false: 10-bit buffers with no 10-bit path for LSFG - the chain keeps its history, real frames shown */
#if G6_FSR3
        /* the sharpening pass, once (post_rcas.inc): the real frame's dispatch before the generator's, which then
         * builds its frames from the sharpened pictures. FSR3 or MOTION. */
        {
            const chain_slot &ps = g_slots[(seq - 1) % 3];
            const bool prev_ran = ps.seq == seq - 1 && __atomic_load_n(&ps.state, __ATOMIC_ACQUIRE) == SLOT_CALLED;
            const bool gen_fsr3 = g_fsr3_on && g_fsr3_ready;
            post_slot = post_rcas_once(cmd, seq, ring_idx, gen_fsr3,
                                       !gen_fsr3 && g_fg_on && g_fg_ready && !g_fg_copy, prev_ran);
        }
        const bool has_gens = (g_fsr3_on && g_fsr3_ready)
                                  ? (fsr3_record(cmd, seq, gens, target) && (g_fg_copy || lh_ok))
                                  : (g_fg_ready && g_fg_copy
                                         ? mvfg_record(cmd, seq, gens, target)
                                         : (g_fg_on ? mvfg_record(cmd, seq, gens, target)
                                                    : (g_backend->Record(cmd, gens, target) && lh_ok)));
        /* LSFG generated (or tried): the game's motion snapshot, and the Guard on its frames (mvfg.inc) */
        if (!(g_fsr3_on && g_fsr3_ready) && !(g_fg_ready && g_fg_copy) && !g_fg_on)
            lsfg_guard_record(cmd, seq, gens, target, has_gens);
#else
        {
            const chain_slot &ps = g_slots[(seq - 1) % 3];
            const bool prev_ran = ps.seq == seq - 1 && __atomic_load_n(&ps.state, __ATOMIC_ACQUIRE) == SLOT_CALLED;
            post_slot = post_rcas_once(cmd, seq, ring_idx, false, g_fg_on && g_fg_ready && !g_fg_copy, prev_ran);
        }
        const bool has_gens = g_fg_ready && g_fg_copy
                                  ? mvfg_record(cmd, seq, gens, target)
                                  : (g_fg_on ? mvfg_record(cmd, seq, gens, target)
                                             : (g_backend->Record(cmd, gens, target) && lh_ok));
        if (!(g_fg_ready && g_fg_copy) && !g_fg_on)
            lsfg_guard_record(cmd, seq, gens, target, has_gens);
#endif
        g_fg_post_pre = false; /* the generator has recorded: nothing after it reads the sharpened pictures */
#if G6_FSR3
        g_fsr3_post_pre = false;
#endif
        if (post_slot < 0)
            post_slot = post_rcas_record(cmd, seq, ring_idx, has_gens ? gens : 0u, target);
#else
        const bool has_gens = g_backend->Record(cmd, gens, target);
#endif
#if G6_MVVIEW
        mvview_record(cmd, seq, g_inline_misses); /* a capture's one dispatch, after the chain, in the same block */
#endif
        if (vkEndCommandBuffer(cmd) == VK_SUCCESS)
        {
            const uint32_t n = ps5vk_ps5_build_inline(cmd, s.buf, INLINE_MAX_WORDS, (const void *)g_copy_flag,
                                                       (uint32_t)seq, (uint32_t *)g_chain_marker, (uint32_t)seq);
            if (n != 0)
            {
                s.seq = seq;
                s.words = n;
                s.gens = has_gens ? gens : 0;
                __atomic_store_n(&s.state, SLOT_READY, __ATOMIC_RELEASE);
                built = true;
                if (g_flips < 8)
                    flog("/data/ps5-fg/logs/ps5-worker.txt", "inline: frame %llu block %u words (gens %u)\n",
                         (unsigned long long)seq, n, s.gens);
            }
            else
                g_build_fails++;
        }
    }
#if G6_MVFG
    es_build(seq + 2); /* after this frame's chain: recorded in the order they run (chain seq, then frame seq+2's snapshot) */
#endif
    copyin_set_mode(seq, gpu_copy ? CI_GPU : CI_CPU);
    if (gpu_copy)
    {
        /* the block copies the frame itself. Its copy flag goes up once frame seq-1's chain is over (copyin.inc): by
         * then present seq-2 is done with the output set this block writes, and present seq-3 with this ring image */
        if (f.label)
            (void)wait_label(f.label);
#if G6_MVFG
        lsfg_hdr_check(g_flips, seq, target, src); /* the game's buffer: the ring image is filled later, on the GPU */
#endif
        queue_frame_job(frame_job{f, seq, target, frame, built, post_slot, true});
        copyin_release(seq);
        worker_frame_tail(gens, built, 0, 0);
        return;
    }

    /* 2. the game rendered it: into the ring - this frame's ring image was frame seq-3's, so chain seq-2 (which
     *    samples it) must be over and present seq-3 (which shows it) done (normally long since) */
    if (f.label)
        (void)wait_label(f.label);
    const uint64_t w0 = tsc();
    bool waited = false;
    /* 2026-12-01: while the frame capture writes (~300 ms an image on the present thread), the worker must not refill
     * the ring image or let a chain overwrite the output image being saved: torn captures otherwise (a real frame
     * from two frames, seen at 25478). The game stalls for the capture either way; wait for it (up to 4 s). */
    const bool capturing = __atomic_load_n(&g_capture_left, __ATOMIC_ACQUIRE) > 0;
    while ((int64_t)(__atomic_load_n(&g_present_started, __ATOMIC_ACQUIRE) - (seq - 2)) < 0 ||
           (int64_t)(__atomic_load_n(&g_present_done, __ATOMIC_ACQUIRE) - (seq - 3)) < 0)
    {
        waited = true;
        if (TSC_NS(w0, tsc()) > (capturing ? 4000000000ull : 500000000ull))
            break; /* something is stuck: carry on (counted) */
        usleep(100);
    }
    const uint64_t w1 = tsc();
    if (waited)
    {
        g_ring_waits++;
        g_ring_wait_ns += TSC_NS(w0, w1);
        if (TSC_NS(w0, w1) > 5000000ull)
            EV("%llu ms: worker frame %llu waited %llu ms for the present thread (started %llu done %llu)\n",
               (unsigned long long)ev_ms(), (unsigned long long)seq, (unsigned long long)(TSC_NS(w0, w1) / 1000000ull),
               (unsigned long long)g_present_started, (unsigned long long)g_present_done);
    }
    const uint64_t t0 = tsc();
    frame_copy(frame, src, (size_t)g_buf_bytes, true);
    const uint64_t t1 = tsc();
    g_copyin_ns += TSC_NS(t0, t1);

    /* 3. the flag the GPU waits for. This frame's chain writes LSFG's output set seq & 1, which present seq-2 reads:
     *    normally shown long ago; if the presentation lags, hold the GPU (at most 30 ms) rather than let the chain
     *    write over a frame being shown */
    {
        const uint64_t o0 = tsc();
        while ((int64_t)(__atomic_load_n(&g_present_done, __ATOMIC_ACQUIRE) - (seq - 2)) < 0 &&
               TSC_NS(o0, tsc()) < (__atomic_load_n(&g_capture_left, __ATOMIC_ACQUIRE) > 0 ? 4000000000ull : 30000000ull))
            usleep(100);
    }
#if G6_MVFG
    lsfg_hdr_check(g_flips, seq, target, frame); /* every 600 frames: the generated frame's top bytes vs the real's */
#endif
    raise_copy_flag(seq);

    /* 4. to the present thread */
    queue_frame_job(frame_job{f, seq, target, frame, built, post_slot, false});
    worker_frame_tail(gens, built, waited ? TSC_NS(w0, w1) / 1000 : 0, TSC_NS(t0, t1) / 1000);
}

/* the timing line, the counters and the burst count, after each frame (both copy-ins, both timings) */
static void worker_frame_tail(uint32_t gens, bool built, uint64_t ring_wait_us, uint64_t copyin_us)
{
    if (g_flips <= 60 || (g_flips % 6000) == 0) /* build 12: rarely - a file write on the frame worker */
        flog("/data/ps5-fg/logs/ps5-timing.txt",
             "frame %llu gens %u built %d: ring-wait %llu us, copyin %llu us | inline calls %llu misses %llu bad %llu "
             "build fails %llu avg words %llu | marker wait %llu ms timeouts %llu | queue max %llu shown %llu real-only "
             "%llu\n",
             (unsigned long long)g_flips, gens, built ? 1 : 0, (unsigned long long)ring_wait_us,
             (unsigned long long)copyin_us, (unsigned long long)g_inline_calls,
             (unsigned long long)g_inline_misses, (unsigned long long)g_inline_bad, (unsigned long long)g_build_fails,
             (unsigned long long)(g_inline_calls ? g_inline_words / g_inline_calls : 0),
             (unsigned long long)(g_marker_wait_ns / 1000000ull), (unsigned long long)g_marker_timeouts,
             (unsigned long long)g_queue_max, (unsigned long long)g_present_done, (unsigned long long)g_real_only);
    request_counters();
    if (!g_stopped && g_burst_left > 0 && --g_burst_left == 0)
        stop_loop("burst complete");
}

/* the hook: may this frame go out on the game's own flip? No generated frames, and nothing of ours in the picture -
 * the menu and the stats overlay are drawn into our copy, and a capture reads it */
static bool off_direct_ok(void)
{
    /* the status banner (menu.inc menu_note) is drawn only into our copied frames, and "FRAME GEN ON" waits for the
     * frame rates the present thread measures: copies while it shows */
    return g_off_direct && g_gens == 0 && !g_hold2 && !g_menu_open && !menu_ovl_on() && !menu_note_on() &&
           __atomic_load_n(&g_capture_left, __ATOMIC_ACQUIRE) <= 0 && __atomic_load_n(&g_ui_real_left, __ATOMIC_ACQUIRE) <= 0;
}

typedef uint64_t (*fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static uint64_t flip_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (g_loop_ready && !g_stopped)
    {
        dcbp_at_flip(a, b, c); /* dcbprobe (armed only): the game's frame, before our label and chain go in */
        /* our base-rate lock (the handle's flip rate is every vblank while the loop runs) */
        const uint64_t now = tsc();
        const uint32_t al_lbl_entry = __atomic_load_n(&g_al_on, __ATOMIC_ACQUIRE) ? al_read_label() : 0u;
        const uint64_t al_due_prev = g_last_flip_tsc != 0 ? g_last_flip_tsc + g_period_ticks : 0ull;
        antilag_on_flip_entry(now, g_flip_seq, al_lbl_entry, al_due_prev);
        if (g_loop_start_tsc == 0)
            g_loop_start_tsc = now;
        {
            static uint64_t prev_entry = 0;
            if (prev_entry != 0 && (now - prev_entry) > g_period_ticks + g_period_ticks * 2 / 5)
            {
                g_game_gaps++;
                EV("%llu ms: game gap %llu ms before flip %llu (worker done %llu)\n", (unsigned long long)ev_ms(),
                   (unsigned long long)(TSC_NS(prev_entry, now) / 1000000ull), (unsigned long long)(g_flip_seq + 1),
                   (unsigned long long)g_worker_done);
            }
            if (prev_entry != 0)
            {
                /* the game's real-frame interval (entry to entry), smoothed 1/8; a stall or a double call is no sample */
                const uint64_t d = now - prev_entry;
                if (g_period_ticks != 0 && d >= g_period_ticks / 2 && d <= g_period_ticks * 3)
                {
                    const uint64_t cur = g_real_ivl_ticks;
                    g_real_ivl_ticks = cur ? (uint64_t)((int64_t)cur + ((int64_t)d - (int64_t)cur) / 8) : d;
                }
            }
            prev_entry = now;
        }
        if (g_last_flip_tsc != 0)
        {
            const uint64_t due = g_last_flip_tsc + g_period_ticks;
            if (now < due)
            {
                for (;;)
                {
                    const uint64_t t = tsc();
                    if (t >= due)
                        break;
                    const uint64_t left_ns = TSC_NS(t, due);
                    if (left_ns > 1500000ull)
                        usleep((unsigned)((left_ns - 1000000ull) / 1000ull));
                    else
                        __asm__ volatile("pause");
                }
                g_limit_wait_ns += TSC_NS(now, tsc());
                g_limited++;
                g_last_flip_tsc = due;
            }
            else
                /* build 13: a frame that is a little late keeps its place on the 40 fps grid, so the next one may come
                 * sooner and the average stays 40 while the game has time to spare (before, every late frame moved the
                 * grid: 39.2 fps with 5 ms to spare). More than half a period late: start a new grid. */
                g_last_flip_tsc = (now - due) < g_period_ticks / 2 ? due : now;
        }
        else
            g_last_flip_tsc = now;

        /* back-pressure from the display: while VideoOut still holds more than one frame's flips.
         * At 60 Hz 2x (g_gens == 1), if pending stays >= 2 for 2+ consecutive flips (e.g. after menu close),
         * drain back to <= 1 so take_buffer() stops hitting guard_waits (+16.7 ms latency) on every frame. */
        {
            static int s_over_run = 0;
            int64_t limit = (int64_t)g_gens + 1;
            const uint64_t w0 = tsc();
            int64_t p = vo_pending((int32_t)b);
#if G6_FSR3
            /* #153's drain: with FSR3 only (owner: Arctco's FSR3 work leaves MOTION alone), and in the late timing only.
             * In the early timing (early.inc) a job is queued right after its own frame, so two flips still queued at
             * the next hook are normal there, and holding the game for them cost it frames (drain runs 130 -> 322) */
            const bool drain = g_fsr3_on && !g_early;
#else
            const bool drain = false;
#endif
            if (drain && g_gens == 1 && p >= 2)
            {
                if (++s_over_run >= 2)
                    limit = 1;
            }
            else
                s_over_run = 0;
            int spins = 0;
            while (p > limit && spins < 200)
            {
                usleep(500);
                p = vo_pending((int32_t)b);
                spins++;
            }
            if (spins)
            {
                g_bp_waits++;
                g_bp_wait_ns += TSC_NS(w0, tsc());
                if (p <= 1)
                    s_over_run = 0;
            }
        }
        /* the gate: this frame's DCB goes to the GPU when we return, so hold it until the previous frame's
         * chain is queued - at most 12 ms; 8 timeouts in a row turn it off for 2 s */
        if (!g_gate_on && g_gate_off_until != 0 && tsc() >= g_gate_off_until)
        {
            g_gate_on = true;
            g_gate_run = 0;
            g_gate_rearms++;
        }
        if (g_gens >= 2 && g_gate_on && g_flip_seq != 0)
        {
            const uint64_t want = g_flip_seq;
            if ((int64_t)(__atomic_load_n(&g_chain_gate, __ATOMIC_ACQUIRE) - want) < 0)
            {
                const uint64_t w0 = tsc();
                bool opened = false;
                g_gate_waits++;
                for (;;)
                {
                    if ((int64_t)(__atomic_load_n(&g_chain_gate, __ATOMIC_ACQUIRE) - want) >= 0)
                    {
                        opened = true;
                        break;
                    }
                    if (TSC_NS(w0, tsc()) > 12000000ull || g_stopped)
                        break;
                    __asm__ volatile("pause");
                }
                g_gate_wait_ns += TSC_NS(w0, tsc());
                if (opened)
                    g_gate_run = 0;
                else
                {
                    g_gate_timeouts++;
                    if (++g_gate_run >= 8)
                    {
                        g_gate_on = false;
                        g_gate_off_until = tsc() + 2ull * g_tsc_hz;
                    }
                }
            }
        }
        /* the loop can stop during the waits above; a frame published after the worker has exited would
         * lose its flip - so check again, and let the game flip it itself */
        if (g_stopped)
            return ((fn6)g_orig_setflip)(a, b, c, d, e, f);
        /* the hitch recorder (hitch.inc): this frame's arrival, its grid point, its release to the GPU */
        hitch_hook(g_flip_seq + 1, now, al_due_prev, tsc());
        /* the label instead of the flip, unless the worker is too far behind to take more */
        const uint64_t n = g_flip_seq + 1;
        if (n - g_worker_done < FLIP_RING - 2)
        {
            /* no generated frames and nothing of ours to draw: the game's own flip after the label (g_off_direct).
             * Only once every frame before it is on screen - the last one flipped by the GPU too, or shown by us - so
             * that a flip of ours can never reach VideoOut after this one. The switch from copies: the worker shows
             * a copied frame before it is done with it, so wait for the worker (at most 50 ms, once per switch: the
             * last frame's GPU time plus its copy). A frame with a chain is shown only after the next hook (which
             * puts its chain in), so after generation one more frame goes by copy first. */
            const bool want_gpu = off_direct_ok();
            bool gpu_flip = want_gpu && g_off_prev_gpu;
            if (want_gpu && !gpu_flip)
            {
                const uint64_t prev = g_flip_seq, w0 = tsc();
                g_off_waits_present++;
                while ((int64_t)(__atomic_load_n(&g_worker_done, __ATOMIC_ACQUIRE) - prev) < 0 &&
                       TSC_NS(w0, tsc()) < 50000000ull && !g_stopped)
                    usleep(200);
                if (g_stopped) /* paused during the wait: as above, the game flips it itself */
                    return ((fn6)g_orig_setflip)(a, b, c, d, e, f);
                gpu_flip = (int64_t)(__atomic_load_n(&g_present_done, __ATOMIC_ACQUIRE) - prev) >= 0;
            }
            uint32_t *const flush = sceAgcCbReleaseMem((void *)a, 45, 12, 1, 0, nullptr, 0, 0, 0, 1, 0, 0);
            uint32_t *const done = flush ? sceAgcCbReleaseMem((void *)a, 40, 0x30c, 0, 0, (void *)g_label, 1,
                                                              (uint64_t)(uint32_t)n, 0, 0, 0, 0)
                                         : nullptr;
            if (done)
            {
                /* frame n-1's chain, inline in the game's DCB after frame n's label (item 42); early timing: frame n's
                 * own block (early.inc). None before a frame the GPU flips (no generated frames: nothing of ours) */
                uint64_t ret = (uint64_t)(uintptr_t)done;
                if (gpu_flip)
                    ret = ((fn6)g_orig_setflip)(a, b, c, d, e, f); /* the game's flip, as it asked, after the label */
                else if (g_early)
                    early_into((void *)a, done, n, c);
                else
                    inline_chain_into((void *)a, done, g_flip_seq);
                if (gpu_flip != g_off_prev_gpu)
                    g_off_switches++;
                g_off_prev_gpu = gpu_flip;
                label_slot *const slot = &g_lslots[n % FLIP_RING];
                slot->handle = b;
                slot->buf = c;
                slot->mode = d;
                g_game_flip_mode = (int32_t)d;
                slot->arg = e;
                slot->label = (uint32_t)n;
                slot->gpu_flip = gpu_flip;
#if G6_MVVIEW
                mvview_on_flip(n); /* frame n's inputs (its apply ran earlier in this frame), for the calibration */
#endif
                __atomic_store_n(&g_flip_seq, n, __ATOMIC_RELEASE);
#if G6_MVFG
                g_es_next_frame = n + 1; /* what the game records from here on is frame n+1 (the early snapshot) */
#endif
                g_hook_calls++;
                return ret;
            }
        }
        g_label_fallbacks++;
        g_off_prev_gpu = false;
        if (n - g_worker_done >= FLIP_RING - 2)
            fg_pause("worker too far behind");
        else
            stop_loop("AGC refused the label");
    }
    return ((fn6)g_orig_setflip)(a, b, c, d, e, f);
}

/* the frame worker: every published frame, in order (each one's flip is ours to do) - it records, builds and copies;
 * the hook puts the chains into the game's stream and the present thread shows the frames (the block above) */
static uint64_t g_poll_ns = 0, g_polls = 0;
/* build 30: and kept in step while it runs (the writer thread, every 20 s, 1 s of vblanks): the limiter's period
 * follows the display's clock instead of one reading at the start. A reading more than 1 % off is not believed, nor
 * one more than 0.2 % from the screen's known rate (refresh_known): on a base PS5 at 4.51 (2026-12-02) a 120.61 Hz
 * reading on a 119.88 Hz screen moved 40 -> 120's limiter to 40.02 fps, faster than the screen's 39.96 - a frame
 * held one vblank short every ~17 s. Good readings there stay within 0.02 %. */
static void refresh_track(void)
{
    static uint64_t next = 0;
    static int logged = 0;
    const uint64_t now = tsc();
    if (g_handle < 0 || g_stopped || !g_loop_ready || now < next)
        return;
    next = now + NS_TO_TSC(20000000000ull);
    int32_t rc = 0;
    const uint64_t vb = fit_vblank((int32_t)g_handle, 120, &rc);
    const uint64_t cur = g_vblank_ticks;
    if (!vb || !cur || vb > cur + cur / 100 || vb + cur / 100 < cur)
        return;
    {
        static int rejected = 0;
        const double khz = refresh_known((double)g_tsc_hz / (double)cur), rhz = (double)g_tsc_hz / (double)vb;
        if (khz > 0.0 && (rhz < khz * 0.998 || rhz > khz * 1.002))
        {
            if (rejected++ < 12)
                flog("/data/ps5-fg/logs/ps5-worker.txt",
                     "refresh: tracked %.3f Hz - more than 0.2 %% from the screen's %.2f Hz, not used\n", rhz, khz);
            return;
        }
    }
    const uint64_t nv = (cur * 3 + vb) / 4; /* a quarter of the way: steady against one noisy reading */
    g_vblank_ticks = nv;
    g_period_ticks = live_period(g_gens, nv);
    if (logged < 12)
    {
        logged++;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "refresh: tracked %.4f ms (%.3f Hz), limiter now %.4f fps\n",
             (double)vb * 1000.0 / (double)g_tsc_hz, (double)g_tsc_hz / (double)vb,
             (double)g_tsc_hz / (double)g_period_ticks);
    }
}
/* 2026-12-02: a job module_start hands to the frame worker and waits for - for the worker's 8 MiB stack. On 13.00 under
 * the backport shim the driver cannot start its own 32 MiB compile thread during start-up (no room for that stack in
 * the heap's one chunk: /data/ps5-fg/logs/ps5-heap.txt), so a pipeline built in module_start is compiled on module_start's own
 * thread, whose stack is whatever the loader's thread was given. MOTION's resolve is the largest shader built at
 * start-up and the compiler recurses over its control flow (fifteen levels of nir_opt_copy_prop_vars in a klog
 * backtrace): it is built where there is room. (That backtrace's crash itself was the game's heap running out, not
 * the stack - heap.cpp's arena.) The worker only idles until the flip hook is installed. */
static void *volatile g_worker_job = nullptr; /* a void (*)(void *) */
static void *volatile g_worker_job_arg = nullptr;
static volatile uint32_t g_worker_job_done = 0;
/* true: fn(arg) has run on the worker. false: the worker did not take it within timeout_ms - the caller runs it */
static bool worker_run(void (*fn)(void *), void *arg, uint32_t timeout_ms)
{
    __atomic_store_n(&g_worker_job_done, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_worker_job_arg, arg, __ATOMIC_RELEASE);
    __atomic_store_n(&g_worker_job, (void *)fn, __ATOMIC_RELEASE);
    const uint64_t t0 = tsc();
    bool taken = false; /* past the time limit and the worker holds it: wait for as long as it takes */
    while (!__atomic_load_n(&g_worker_job_done, __ATOMIC_ACQUIRE))
    {
        if (!taken && TSC_NS(t0, tsc()) > (uint64_t)timeout_ms * 1000000ull)
        {
            void *expect = (void *)fn;
            if (__atomic_compare_exchange_n(&g_worker_job, &expect, (void *)nullptr, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                return false;
            taken = true;
        }
        usleep(500);
    }
    return true;
}
static void worker_take_job(void)
{
    void *job = __atomic_load_n(&g_worker_job, __ATOMIC_ACQUIRE);
    if (!job || !__atomic_compare_exchange_n(&g_worker_job, &job, (void *)nullptr, false, __ATOMIC_ACQ_REL,
                                             __ATOMIC_ACQUIRE))
        return;
    ((void (*)(void *))job)(__atomic_load_n(&g_worker_job_arg, __ATOMIC_ACQUIRE));
    __atomic_store_n(&g_worker_job_done, 1u, __ATOMIC_RELEASE);
}
static void *frame_worker(void *arg)
{
    (void)arg;
    menu_install(); /* hook the pad for the in-game menu (menu.inc) */
    uint64_t done = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
    g_worker_done = done;
    __atomic_store_n(&g_chain_gate, done, __ATOMIC_RELEASE);
    __atomic_store_n(&g_present_done, done, __ATOMIC_RELEASE);
    __atomic_store_n(&g_present_started, done, __ATOMIC_RELEASE);
    /* run 230716: the first frame after arming goes real-only (the game's own buffer leaves the screen) */
    bool first = true;
    bool want = true;
    uint64_t next_poll = 0;
    uint64_t idle_since = 0;
    for (;;)
    {
        worker_take_job(); /* module_start's (worker_run above): before any frame flows */
        const uint64_t now = tsc();
        /* build 29: the switches are polled right after a frame's work is done (below), when the worker has the most
         * time before the next frame. Polled here, at any moment, the poll (some twenty stat() calls, ~2.5 ms) now and
         * then landed just as a frame arrived and made its block late: three frames without their generated frames,
         * every 6.3 s or a multiple (the poll's 502.6 ms against the 25 ms frame: the trace on 11.60, 126 times in 43
         * minutes). Here only while no frames flow (paused, stopped, or nothing for a second). */
        if (now >= next_poll && (g_stopped || now >= next_poll + NS_TO_TSC(1000000000ull)))
        {
            want = fg_wanted();
            poll_live_switches();
            next_poll = now + NS_TO_TSC(500000000ull);
        }
        if (g_fatal)
            raise_copy_flag(UINT64_C(0xfffffff0)); /* an error stop: no chain in the game's stream may wait on us */
        const uint64_t s = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
        if (s != done)
        {
            idle_since = 0;
            const uint64_t next = done + 1;
            const label_slot slot = g_lslots[next % FLIP_RING];
            worker_frame(slot, next, first || g_stopped);
            first = false;
            done = next;
            g_worker_done = done;
            if (tsc() >= next_poll)
            {
                const uint64_t p0 = tsc();
                want = fg_wanted();
                poll_live_switches();
                next_poll = p0 + NS_TO_TSC(500000000ull);
                g_poll_ns += TSC_NS(p0, tsc());
                if (++g_polls == 40)
                    flog("/data/ps5-fg/logs/ps5-worker.txt", "worker: a switches poll takes %llu us on average (40 polls)\n",
                         (unsigned long long)(g_poll_ns / 40ull / 1000ull));
            }
            continue;
        }
        if (!g_stopped)
        {
            if (!want)
                fg_pause(fg_off_reason());
            usleep(250);
            continue;
        }
        drain_presents(); /* paused or stopped: everything queued reaches the screen */
        if (want && !g_fatal)
        {
            if (idle_since == 0)
                idle_since = tsc();
            else if (TSC_NS(idle_since, tsc()) > 100000000ull)
            {
                first = true;
                g_last_flip_tsc = 0;
                g_loop_end_tsc = 0;
                g_arms++;
                g_stopped = false;
                idle_since = 0;
                write_counters("armed (toggle on, or the display format matches again)");
            }
            usleep(1000);
            continue;
        }
        idle_since = 0;
        usleep(20000);
    }
    return nullptr;
}
