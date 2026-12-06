/* hitch.inc - the hitch recorder (V0.10 TEST 5b, 2026-12-06; included by loop_label_inline.inc before the flip-time
 * sampler). Owner, TEST 5 on the Pro: PSSR + EARLY stutters and the frame time graph shows the spikes, the game at a
 * steady 40.0 (no game gaps, no drops); LATE "some spikes but way less". On a fixed 120 Hz output a spike is a flip
 * that missed its refresh: the frame before it stays on screen a refresh longer. Which part of the frame was late is
 * not in any log, so this records it.
 *
 * While the flip-time sampler runs (Tuning > Frame time graph, or /data/ps5-fg/switches/fliptimes):
 *   - the flip hook stamps each game frame: in (the game's CPU reached its flip), due (the 40 fps grid point), out
 *     (released to the GPU, after the limiter / back-pressure / gate)
 *   - the present thread stamps each block: frame done (its label seen), block done (marker), and per flip: buffer
 *     taken, filled (copied), sent (VideoOut took it), VideoOut's queue after it, and the count it is shown at
 *   - the sampler stamps when each count was shown and spots a hold: two of our flips of generating blocks shown
 *     1.5 refreshes or more apart
 * /data/ps5-fg/logs/ps5-fg-hitches.txt (the housekeeping thread writes it; started afresh each session):
 *   - one line a second while generating: holds; gen1 lead = gen1 sent -> shown (min / avg / max, ms: how close the
 *     block came to missing its refresh); frame = released -> frame done; block = frame done -> block done; to gen1 =
 *     block done -> gen1 sent; q = VideoOut's queue after gen1; late = frames whose CPU reached the hook after its grid
 *     point
 *   - one dump per hold (at most HT_MAX_DUMPS): the block whose flip missed, the one before and the one after, every
 *     time in ms from the refresh the flip missed (negative = before it). Nothing is changed in the timing. */
#define HT_LOG PS5FG_LOG_DIR "/ps5-fg-hitches.txt"
#define HT_BLK 128u  /* blocks, by seq */
#define HT_FLIP 512u /* flips, by VideoOut's count */
#define HT_MAX_DUMPS 400u
#define HT_MAX_LINES 7200u /* summary lines: two hours of generating */

struct ht_hook
{
    volatile uint64_t seq;
    uint64_t in, due, out;
};
struct ht_block
{
    volatile uint64_t seq;
    uint64_t done, start; /* frame done (label seen), block done (present_now) */
    uint32_t gens;
    uint64_t cnt[3], take[3], filled[3], sent[3];
    int32_t q[3];
};
struct ht_flip
{
    volatile uint64_t cnt;
    uint64_t seq;
    uint8_t kind; /* 0 gen1, 1 gen2, 2 real */
    uint8_t gens;
};
struct ht_shown
{
    volatile uint64_t cnt;
    uint64_t t;
};
static ht_hook g_ht_hook[HT_BLK];
static ht_block g_ht_blk[HT_BLK];
static ht_flip g_ht_flip[HT_FLIP];
static ht_shown g_ht_shown[HT_FLIP];
static volatile uint64_t g_ht_holds = 0, g_ht_hold_cnt = 0, g_ht_hold_t = 0, g_ht_last_seq = 0;
static volatile bool g_ht_on = false; /* the sampler runs (set by ft_thread) */
/* the present thread's next flip: set before take_buffer, read by show_filled */
static volatile uint8_t g_ht_kind = 255;
static uint64_t g_ht_kseq = 0, g_ht_take = 0;
static uint32_t g_ht_kgens = 0;

/* the flip hook, frame seq released to the GPU */
static inline void hitch_hook(uint64_t seq, uint64_t in, uint64_t due, uint64_t out)
{
    if (!g_ht_on)
        return;
    ht_hook &h = g_ht_hook[seq % HT_BLK];
    h.in = in, h.due = due, h.out = out;
    __atomic_store_n(&h.seq, seq, __ATOMIC_RELEASE);
}
/* the present thread, a block starts (its marker reached, or none) */
static inline void hitch_block(uint64_t seq, uint64_t done, uint64_t start, uint32_t gens)
{
    if (!g_ht_on)
        return;
    ht_block &b = g_ht_blk[seq % HT_BLK];
    __atomic_store_n(&b.seq, 0ull, __ATOMIC_RELEASE);
    b.done = done, b.start = start, b.gens = gens;
    for (int i = 0; i < 3; i++)
        b.cnt[i] = b.take[i] = b.filled[i] = b.sent[i] = 0, b.q[i] = -1;
    __atomic_store_n(&b.seq, seq, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ht_last_seq, seq, __ATOMIC_RELEASE);
}
/* the present thread, before taking a buffer for flip `kind` of block seq */
static inline void hitch_next(uint64_t seq, uint8_t kind, uint32_t gens)
{
    if (!g_ht_on)
        return;
    g_ht_kseq = seq, g_ht_kgens = gens, g_ht_take = tsc();
    __atomic_store_n(&g_ht_kind, kind, __ATOMIC_RELEASE);
}
/* show_filled, after VideoOut took a flip (filled: when the copy into it was over) */
static void hitch_flip(int32_t handle, uint64_t filled)
{
    const uint8_t kind = __atomic_exchange_n(&g_ht_kind, (uint8_t)255, __ATOMIC_ACQ_REL);
    if (kind > 2 || !g_ht_on)
        return;
    const uint64_t sent = tsc();
    uint64_t st[16] = {0};
    if (sceVideoOutGetFlipStatus(handle, st) != 0)
        return;
    const int32_t q = (int32_t)(st[6] >> 32);
    const uint64_t cnt = st[0] + (uint64_t)(int64_t)q;
    ht_block &b = g_ht_blk[g_ht_kseq % HT_BLK];
    if (b.seq == g_ht_kseq)
        b.cnt[kind] = cnt, b.take[kind] = g_ht_take, b.filled[kind] = filled, b.sent[kind] = sent, b.q[kind] = q;
    ht_flip &f = g_ht_flip[cnt % HT_FLIP];
    f.seq = g_ht_kseq, f.kind = kind, f.gens = (uint8_t)g_ht_kgens;
    __atomic_store_n(&f.cnt, cnt, __ATOMIC_RELEASE);
}
/* the sampler: count c shown at t (VideoOut's flip status); prev_t is the count before it's time when c is the next
 * one (0: not known) */
static void hitch_shown(uint64_t c, uint64_t t, uint64_t prev_t)
{
    ht_shown &s = g_ht_shown[c % HT_FLIP];
    s.t = t;
    __atomic_store_n(&s.cnt, c, __ATOMIC_RELEASE);
    const uint64_t vb = g_vblank_ticks;
    if (!prev_t || !vb || t <= prev_t || (t - prev_t) < vb + vb / 2)
        return;
    const ht_flip &a = g_ht_flip[(c - 1) % HT_FLIP], &b = g_ht_flip[c % HT_FLIP];
    if (a.cnt != c - 1 || b.cnt != c || a.gens < 1 || b.gens < 1)
        return; /* not two of ours from generating blocks (a menu, a dropped pair: a real frame is meant to stay) */
    __atomic_add_fetch(&g_ht_holds, 1ull, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&g_ht_hold_cnt, __ATOMIC_ACQUIRE) == 0)
    {
        g_ht_hold_t = tsc();
        __atomic_store_n(&g_ht_hold_cnt, c, __ATOMIC_RELEASE);
    }
}

static inline double ht_ms(uint64_t t, uint64_t ref)
{
    if (!t || !ref || !g_tsc_hz)
        return 0.0;
    return ((double)(int64_t)(t - ref)) * 1000.0 / (double)g_tsc_hz;
}
static uint64_t ht_shown_at(uint64_t cnt)
{
    const ht_shown &s = g_ht_shown[cnt % HT_FLIP];
    return cnt && s.cnt == cnt ? s.t : 0;
}
/* one block of a dump, times from ref */
static int ht_block_line(char *o, size_t n, uint64_t seq, uint64_t ref, uint64_t missed_cnt)
{
    const ht_block &b = g_ht_blk[seq % HT_BLK];
    const ht_hook &h = g_ht_hook[seq % HT_BLK];
    int k = snprintf(o, n, "  block %llu:", (unsigned long long)seq);
    if (h.seq == seq)
        k += snprintf(o + k, n - (size_t)k, " hook in %+.1f due %+.1f out %+.1f%s |", ht_ms(h.in, ref), ht_ms(h.due, ref),
                      ht_ms(h.out, ref), h.due && h.in > h.due + g_tsc_hz / 2000u ? " (game late)" : "");
    else
        k += snprintf(o + k, n - (size_t)k, " hook not recorded |");
    if (b.seq != seq)
        return k + snprintf(o + k, n - (size_t)k, " block not recorded\n");
    k += snprintf(o + k, n - (size_t)k, " frame done %+.1f | block done %+.1f | gens %u", ht_ms(b.done, ref),
                  ht_ms(b.start, ref), b.gens);
    static const char *const names[3] = {"gen1", "gen2", "real"};
    for (int i = 0; i < 3 && k < (int)n - 96; i++)
    {
        if (!b.sent[i])
            continue;
        const uint64_t sh = ht_shown_at(b.cnt[i]);
        k += snprintf(o + k, n - (size_t)k, " | %s%s taken %+.1f filled %+.1f sent %+.1f q%d shown ", names[i],
                      b.cnt[i] == missed_cnt ? " (LATE)" : "", ht_ms(b.take[i], ref), ht_ms(b.filled[i], ref),
                      ht_ms(b.sent[i], ref), (int)b.q[i]);
        k += sh ? snprintf(o + k, n - (size_t)k, "%+.1f", ht_ms(sh, ref)) : snprintf(o + k, n - (size_t)k, "?");
    }
    return k + snprintf(o + k, n - (size_t)k, "\n");
}

static uint32_t g_ht_dumps = 0, g_ht_lines = 0;
static uint64_t g_ht_next_line = 0, g_ht_sum_seq = 0, g_ht_sum_holds = 0;
static bool g_ht_started = false;
/* the housekeeping thread (every 20 ms) */
static void hitch_poll(void)
{
    if (!g_ht_on || !g_tsc_hz || !g_vblank_ticks)
        return;
    const uint64_t now = tsc();
    if (!g_ht_started)
    {
        g_ht_started = true;
        (void)unlink(HT_LOG);
        flog(HT_LOG, "hitch recorder (V0.10 TEST 5b): a hold = two of our flips shown >= 1.5 refreshes apart | refresh "
                     "%.3f ms | per second: holds, gen1 lead (sent -> shown) min/avg/max, frame (released -> done), block "
                     "(done -> block done), to gen1 (block done -> sent), q (VideoOut's queue after gen1), late (game CPU "
                     "past its grid point) | times in ms\n",
             (double)g_vblank_ticks * 1000.0 / (double)g_tsc_hz);
        g_ht_next_line = now + g_tsc_hz;
        g_ht_sum_seq = __atomic_load_n(&g_ht_last_seq, __ATOMIC_ACQUIRE);
        g_ht_sum_holds = __atomic_load_n(&g_ht_holds, __ATOMIC_ACQUIRE);
    }
    /* a hold, 150 ms on (the block after it has been shown too): its dump */
    const uint64_t hc = __atomic_load_n(&g_ht_hold_cnt, __ATOMIC_ACQUIRE);
    if (hc && TSC_NS(g_ht_hold_t, now) >= 150000000ull)
    {
        if (g_ht_dumps < HT_MAX_DUMPS)
        {
            g_ht_dumps++;
            const ht_flip &f = g_ht_flip[hc % HT_FLIP];
            const uint64_t prev_shown = ht_shown_at(hc - 1), shown = ht_shown_at(hc);
            const uint64_t ref = prev_shown ? prev_shown + g_vblank_ticks : 0; /* the refresh flip hc missed */
            static char buf[2048];
            int k = snprintf(buf, sizeof(buf),
                             "HOLD %u at %.2f s: count %llu (%s of block %llu) shown %.1f ms after the one before "
                             "(the frame before it stayed %d refreshes) | times from the refresh it missed\n",
                             g_ht_dumps, (double)ev_ms() / 1000.0, (unsigned long long)hc,
                             f.cnt == hc ? (f.kind == 0 ? "gen1" : f.kind == 1 ? "gen2" : "real") : "?",
                             (unsigned long long)(f.cnt == hc ? f.seq : 0), prev_shown && shown ? ht_ms(shown, prev_shown) : 0.0,
                             prev_shown && shown ? (int)((shown - prev_shown + g_vblank_ticks / 2) / g_vblank_ticks) : 0);
            if (f.cnt == hc && ref)
                for (uint64_t s = f.seq - 1; s <= f.seq + 1 && k < (int)sizeof(buf) - 600; s++)
                    k += ht_block_line(buf + k, sizeof(buf) - (size_t)k, s, ref, hc);
            flog(HT_LOG, "%s", buf);
        }
        __atomic_store_n(&g_ht_hold_cnt, 0ull, __ATOMIC_RELEASE);
    }
    /* the second's line: every block done since the last line, once its real frame has been shown */
    if (now < g_ht_next_line)
        return;
    g_ht_next_line = now + g_tsc_hz;
    const uint64_t last = __atomic_load_n(&g_ht_last_seq, __ATOMIC_ACQUIRE);
    const uint64_t holds = __atomic_load_n(&g_ht_holds, __ATOMIC_ACQUIRE);
    uint64_t from = g_ht_sum_seq + 1;
    if (last < from + 2 || last - from > HT_BLK - 8)
    {
        g_ht_sum_seq = last > 2 ? last - 2 : 0; /* nothing new, or behind: start again */
        g_ht_sum_holds = holds;
        return;
    }
    const uint64_t to = last - 2; /* the newest two may not be on screen yet */
    double lead_min = 1e9, lead_max = 0, lead_sum = 0, fr_sum = 0, fr_max = 0, bl_sum = 0, bl_max = 0, cp_sum = 0,
           cp_max = 0, q_sum = 0;
    uint32_t n_lead = 0, n_fr = 0, n_bl = 0, n_gen = 0, late = 0;
    for (uint64_t s = from; s <= to; s++)
    {
        const ht_block &b = g_ht_blk[s % HT_BLK];
        const ht_hook &h = g_ht_hook[s % HT_BLK];
        if (b.seq != s || b.gens < 1)
            continue;
        n_gen++;
        if (h.seq == s)
        {
            if (h.due && h.in > h.due + g_tsc_hz / 2000u)
                late++;
            if (b.done > h.out)
            {
                const double d = ht_ms(b.done, h.out);
                fr_sum += d, n_fr++;
                if (d > fr_max)
                    fr_max = d;
            }
        }
        if (b.start >= b.done && b.done)
        {
            const double d = ht_ms(b.start, b.done);
            bl_sum += d, n_bl++;
            if (d > bl_max)
                bl_max = d;
        }
        const uint64_t sh = ht_shown_at(b.cnt[0]);
        if (b.sent[0] && sh > b.sent[0])
        {
            const double l = ht_ms(sh, b.sent[0]), c = ht_ms(b.sent[0], b.start);
            lead_sum += l, n_lead++;
            if (l < lead_min)
                lead_min = l;
            if (l > lead_max)
                lead_max = l;
            cp_sum += c, q_sum += b.q[0];
            if (c > cp_max)
                cp_max = c;
        }
    }
    g_ht_sum_seq = to;
    const uint64_t dh = holds - g_ht_sum_holds;
    g_ht_sum_holds = holds;
    if (n_gen == 0 || g_ht_lines >= HT_MAX_LINES)
        return;
    g_ht_lines++;
    flog(HT_LOG, "%8.1f s | %2u blocks | holds %llu | gen1 lead %.1f / %.1f / %.1f | frame %.1f / %.1f | block %.1f / %.1f | "
                 "to gen1 %.1f / %.1f | q %.2f | late %u%s\n",
         (double)ev_ms() / 1000.0, n_gen, (unsigned long long)dh, n_lead ? lead_min : 0.0,
         n_lead ? lead_sum / n_lead : 0.0, lead_max, n_fr ? fr_sum / n_fr : 0.0, fr_max, n_bl ? bl_sum / n_bl : 0.0,
         bl_max, n_lead ? cp_sum / n_lead : 0.0, cp_max, n_lead ? q_sum / n_lead : 0.0, late,
         g_early ? "" : " (late timing)");
}
