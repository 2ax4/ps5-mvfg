/* lsfg_hdr.inc - LSFG with 10-bit (HDR) display buffers (G6_MVFG=1; 2026-11-30, AI-assisted). Included by
 * loop_label_inline.inc after mvfg.inc: it uses mvfg's 10-bit detection (g_fg_hdr: mvfg_detect_hdr and the
 * /data/ps5-fg/switches/hdr | -sdr overrides) and the driver's raw-view hook that mvview declares (ps5vk_ps5_set_raw_view,
 * patch_driver_ps5rawview.py - already in the prebuilt driver).
 *
 * With HDR output the game's display buffers hold 2:10:10:10 words. LSFG's ring images and output images are
 * R8G8B8A8_UNORM (lsfg_test.cpp LSFG_FORMAT, lsfg_backend.h kOutputFormat), so its passes sampled each packed word as
 * four bytes and stored four bytes back: green generated frames. The shaders themselves are format-blind (the DLL's
 * mipmaps and generate passes sample with format Unknown; generate's output is a format-Unknown storage image,
 * StorageImageWriteWithoutFormat), and ps5vk builds every image descriptor when a dispatch is RECORDED. So while LSFG
 * is the generator and the buffers are 10-bit, each block is recorded with the ring and output views carrying the
 * descriptor ps5vk would build for them but with the 2_10_10_10_UNORM format word (50) in place of 8_8_8_8_UNORM (56):
 * the hardware decodes the words on every sample (bilinear too) and encodes them on every store. Bytes in, bytes out:
 * the copy-in, the copy-out and the real frame are untouched; no shader, image or pass is added. R and B may be
 * swapped inside LSFG (A2R10G10B10 read as A2B10G10R10); the round trip keeps them, only LSFG's luma weights see it.
 * LSFG's own HDR constants (HdrSupport, AdvancedColorKind) stay 0: they are for linear FP16 frames, not PQ words.
 * ps5vk does not advertise STORAGE_IMAGE for A2B10G10R10 (ps5vk_image.c): the stores through format 50 rely on the
 * hardware, which one console (a base PS5 at 13.60, the unmodified game) has shown working.
 *
 * OPT-IN: /data/ps5-fg/switches/lsfg-hdr (mvfg.inc g_fg_lsfg_hdr) turns it on; without it HDR selects mvfg as
 * before and this file installs nothing (the /data/ps5-fg/switches/lsfg-rawcheck self-test aside). With it, while the 10-bit
 * detector has a change pending (g_fg_hdr_votes, ~1 s at a start or an HDR/SDR flip) LSFG's generated frames are not
 * shown, and if the path cannot work here (lsfg-hdr UNAVAILABLE) HDR falls back to mvfg.
 *
 * The words mirror ps5vk_write_image_descriptor (driver/ps5vk_draw.c) for a tiled 3840x2160 one-level one-layer
 * image with identity swizzle; the address is the image's VMA mapping (ps5vk maps direct memory at its GPU address:
 * ps5vk_memory.c MapMemory, ps5vk_image.c BindImageMemory). /data/ps5-fg/switches/lsfg-rawcheck (live) installs the same
 * words with ps5vk's own word 56: LSFG must then look exactly as without them - it checks the words, not the 10-bit
 * path (with HDR output it brings back the green frames).
 *
 * The driver's table holds 8 raw views (PS5VK_PS5_RAW_VIEWS) and drops a set silently when it is full; mvview keeps
 * 3 (g_mv_views), so LSFG installs at most 5: the 3 ring images + this block's outputs (gens 1: one, gens 2: two), the
 * other output set's views removed first. A block that would need more is refused - logged, counted, real frames
 * only (a guard: with today's 3 + 5 split it cannot happen; the driver's drop itself cannot be detected).
 * The motion-vector generator samples the same ring and output views and unpacks the words itself (mvfg.comp px()),
 * so while it records, LSFG's raw views are all removed.
 * FSR3 sharpened once with 10-bit buffers (post_rcas.inc, 2026-12-03): right before its resolves, the ring views are
 * swapped for the two sharpened pictures that resolve reads (fsr3_post_hw_views: pictures 2 + outputs <= 2, within
 * the 5) - the pictures are 64KB_R_X 3840x2160 images at 2 MB like the ring's, so they take the same words. */

#define LH_FMT_8888 56u    /* 8_8_8_8_UNORM: ps5vk's word for R8G8B8A8_UNORM (ps5vk_image.c) - the self-test */
#define LH_FMT_2101010 50u /* 2_10_10_10_UNORM: ps5vk's word for A2B10G10R10_UNORM_PACK32 */
#define LH_RAW_SLOTS 8u    /* the driver's raw-view table (PS5VK_PS5_RAW_VIEWS) */
#if G6_MVVIEW
/* mvview's g_mv_views (mvview.inc, mvcalib.inc, mvfg.inc), never removed */
#define LH_OTHER_SLOTS ((uint32_t)(sizeof(g_mv_views) / sizeof(g_mv_views[0])))
#else
#define LH_OTHER_SLOTS 0u
#endif
#define LH_BUDGET (LH_RAW_SLOTS - LH_OTHER_SLOTS)
#define LH_VIEWS 10   /* [0..2] the ring images, [3 + 2 * g + t] output g of set t, [7..9] post_rcas.inc's pictures */
#define LH_RING_OUT 7 /* the ring and output views (lh_init); the pictures come with the sharpening pass (lh_post_views) */
#define LH_LOG "/data/ps5-fg/logs/ps5-worker.txt"
#define LH_RAWCHECK_FLAG "/data/ps5-fg/switches/lsfg-rawcheck"

extern "C" void ps5vk_flush_cpu_cache_nofence(const void *address, size_t bytes); /* the driver's, no fence */

static VkImageView g_lh_view[LH_VIEWS] = {};
static uintptr_t g_lh_addr[LH_VIEWS] = {};
static int g_lh_state = 0;            /* 0 = not looked at yet, 1 = ready, -1 = unavailable (logged once) */
static uint32_t g_lh_installed = 0;   /* the views (bits of g_lh_view) whose words are in the driver's table */
static uint32_t g_lh_installed_fmt = 0;
static uint32_t g_lh_fmt = 0;         /* LSFG's blocks: 0 = ps5vk's own descriptors, 56 (self-test), 50 (10-bit) */
static bool g_lh_rawcheck = false;
static bool g_lh_forced = false; /* /data/ps5-fg/switches/hdr or -sdr: the detector (and its pending votes) is skipped */
static bool g_lh_refusing = false;
static uint64_t g_lh_next_poll = 0;
static uint64_t g_lh_blocks = 0, g_lh_check_blocks = 0, g_lh_switches = 0, g_lh_refused = 0, g_lh_nopath = 0;
static uint64_t g_lh_pending = 0; /* opted-in blocks hidden while the 10-bit detector had a change pending */
/* mvfg.inc's fallback: the 10-bit path cannot work here -> HDR selects mvfg, as without /data/ps5-fg/switches/lsfg-hdr */
static bool lsfg_hdr_unavailable(void) { return g_lh_state < 0; }
/* this block's LSFG views carry the 2_10_10_10 words: whatever samples / stores them (the Guard, the UI mask
 * self-check) gets decoded colours from the hardware, not packed bytes (mvfg.inc lsfg_guard_record) */
static bool lsfg_hdr_hw(void) { return g_lh_fmt == LH_FMT_2101010; }

/* the 8 words ps5vk_write_image_descriptor writes for one of LSFG's 4K images, with format word fmt */
static void lh_words(uintptr_t addr, uint32_t fmt, uint32_t w[8])
{
    const uint64_t a = (uint64_t)addr;
    w[0] = (uint32_t)(a >> 8);
    w[1] = (fmt << 20) | (((LSFG_W - 1u) & 3u) << 30) | (uint32_t)(a >> 40);
    w[2] = ((LSFG_W - 1u) >> 2) | ((LSFG_H - 1u) << 14) | 0x80000000u; /* PS5VK_TEXTURE_RESOURCE_LEVEL */
    w[3] = 0x90000000u | 0x01b00000u | 0x0facu; /* 2D kind | tiled 64KB_R_X | RGBA selectors; levels 0..0 */
    w[4] = 0;                                   /* one layer, no custom pitch (tiled) */
    w[5] = 0x00400000u;                         /* PS5VK_TEXTURE_SINGLE_LEVEL, last level 0 */
    w[6] = 0;
    w[7] = 0;
}

static void lh_name(int i, char *buf, size_t n)
{
    if (i < 3)
        snprintf(buf, n, "frame%d", i);
    else if (i < LH_RING_OUT)
        snprintf(buf, n, "out[g%d][t%d]", (i - 3) / 2, (i - 3) % 2);
    else
        snprintf(buf, n, "post%d", i - LH_RING_OUT);
}

/* the views and addresses, once (the worker, the first time a block wants them): one line each, with the words */
static void lh_init(void)
{
    g_lh_state = -1;
    bool ok = g_backend != nullptr;
    for (int i = 0; g_backend && i < LH_RING_OUT; i++)
    {
        const uint32_t g = (uint32_t)(i - 3) / 2u, t = (uint32_t)(i - 3) % 2u;
        g_lh_view[i] = i < 3 ? g_backend->FrameView((uint64_t)i) : g_backend->OutputView(g, t);
        g_lh_addr[i] = (uintptr_t)(i < 3 ? g_backend->FrameMappedAt((uint64_t)i) : g_backend->OutputMapped(g, t));
        uint32_t w[8];
        lh_words(g_lh_addr[i], LH_FMT_2101010, w);
        char name[24];
        lh_name(i, name, sizeof(name));
        const bool good = g_lh_view[i] != VK_NULL_HANDLE && g_lh_addr[i] != 0 && (g_lh_addr[i] & 0x1fffffu) == 0;
        flog(LH_LOG,
             "lsfg-hdr: %s view %p addr %p%s words(2_10_10_10) %08x %08x %08x %08x %08x %08x %08x %08x\n", name,
             (void *)g_lh_view[i], (void *)g_lh_addr[i], good ? "" : " (NOT USABLE: no view, no mapping or not 2 MB aligned)",
             w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        ok = ok && good;
    }
    if (ok)
        g_lh_state = 1;
    flog(LH_LOG, "lsfg-hdr: %s (raw-view budget %u: the driver's %u, mvview keeps %u)\n",
         ok ? "ready" : "UNAVAILABLE - with 10-bit buffers LSFG shows real frames only", LH_BUDGET, LH_RAW_SLOTS,
         LH_OTHER_SLOTS);
}

/* the driver's table to `want` (bits of g_lh_view) with format word fmt, removals first so it never holds more
 * than the larger of the two sets; over the budget nothing of ours is installed and the answer is false */
static bool lh_install(uint32_t want, uint32_t fmt)
{
    const bool over = (uint32_t)__builtin_popcount(want) > LH_BUDGET;
    if (over)
        want = 0;
    for (int i = 0; i < LH_VIEWS; i++)
        if ((g_lh_installed >> i & 1u) != 0 && (want >> i & 1u) == 0)
            ps5vk_ps5_set_raw_view(g_lh_view[i], nullptr);
    for (int i = 0; i < LH_VIEWS; i++)
        if ((want >> i & 1u) != 0 && ((g_lh_installed >> i & 1u) == 0 || fmt != g_lh_installed_fmt))
        {
            uint32_t w[8];
            lh_words(g_lh_addr[i], fmt, w);
            ps5vk_ps5_set_raw_view(g_lh_view[i], w);
        }
    g_lh_installed = want;
    g_lh_installed_fmt = want ? fmt : 0u;
    return !over;
}

#if G6_FSR3
/* the sharpening pass's three pictures (post_rcas.inc, once they exist): their views and mappings, one line each with
 * the words. False when one is not usable - FSR3 with hardware 10-bit then does not sharpen once. */
static bool g_lh_post_ok = false;
static bool lh_post_views(const VkImageView view[3], void *const mapped[3])
{
    bool ok = true;
    for (int p = 0; p < 3; p++)
    {
        const int i = LH_RING_OUT + p;
        g_lh_view[i] = view[p];
        g_lh_addr[i] = (uintptr_t)mapped[p];
        uint32_t w[8];
        lh_words(g_lh_addr[i], LH_FMT_2101010, w);
        char name[24];
        lh_name(i, name, sizeof(name));
        const bool good = g_lh_view[i] != VK_NULL_HANDLE && g_lh_addr[i] != 0 && (g_lh_addr[i] & 0x1fffffu) == 0;
        flog(LH_LOG,
             "lsfg-hdr: %s view %p addr %p%s words(2_10_10_10) %08x %08x %08x %08x %08x %08x %08x %08x\n", name,
             (void *)g_lh_view[i], (void *)g_lh_addr[i], good ? "" : " (NOT USABLE: no view, no mapping or not 2 MB aligned)",
             w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        ok = ok && good;
    }
    g_lh_post_ok = ok;
    return ok;
}
#endif

/* worker_frame, before it takes this frame's ring image and records the block (a history Reset is only safe there):
 * the views' descriptors for this block. False when its generated frames must not be shown (10-bit buffers and no
 * 10-bit path for them). */
#if G6_FSR3
/* Hardware 2_10_10_10_UNORM helper for FSR3: installs raw format-50 descriptors on the 3 ring images + this block's
 * output images when display is 10-bit HDR (exact same proven path as LSFG 10-bit, budget <= 5 raw views).
 * Returns true if hardware 2_10_10_10 decode/encode is active for this block (shaders use single-instruction
 * hardware textureLod / imageStore instead of 4-tap software bit-unpack!). */
static bool fsr3_hw_hdr_prepare(uint32_t gens, uint32_t target)
{
    const bool pending = !g_lh_forced && g_fg_hdr_votes > 0;
    if (!g_fg_hdr || g_fg_copy || pending)
    {
        lh_install(0, 0);
        return false;
    }
    if (g_lh_state == 0)
        lh_init();
    if (g_lh_state != 1)
    {
        lh_install(0, 0);
        return false;
    }
    uint32_t want = 0x7u; /* 3 ring images */
    const uint32_t n = gens < 1u ? 1u : gens > 2u ? 2u : gens;
    for (uint32_t g = 0; g < n; g++)
        want |= 1u << (3u + 2u * g + (target & 1u));
    return lh_install(want, LH_FMT_2101010);
}

/* FSR3 sharpened once with hardware 10-bit (fsr3.inc, right before its resolves - every pass before them has recorded
 * with the ring's views): the resolve reads pictures (r + 2) % 3 and r in place of the ring's frames, so those two
 * carry the 2_10_10_10 words now, with this block's outputs; the ring's are removed. lsfg_hdr_prepare puts the ring's
 * back for the next block. False: nothing of ours is installed (the caller resolves in software). */
static bool fsr3_post_hw_views(uint32_t r, uint32_t gens, uint32_t target)
{
    if (!g_lh_post_ok || g_lh_state != 1 || r > 2u)
    {
        lh_install(0, 0);
        return false;
    }
    uint32_t want = (1u << (LH_RING_OUT + (r + 2u) % 3u)) | (1u << (LH_RING_OUT + r));
    const uint32_t n = gens < 1u ? 1u : gens > 2u ? 2u : gens;
    for (uint32_t g = 0; g < n; g++)
        want |= 1u << (3u + 2u * g + (target & 1u));
    return lh_install(want, LH_FMT_2101010);
}
#endif

static bool lsfg_hdr_prepare(uint32_t gens, uint32_t target)
{
    const uint64_t now = tsc();
    if (now >= g_lh_next_poll)
    {
        const bool rc = sw_on(LH_RAWCHECK_FLAG);
        if (rc != g_lh_rawcheck)
        {
            g_lh_rawcheck = rc;
            flog(LH_LOG, "live: LSFG raw-view self-test %s\n",
                 rc ? "ON (" LH_RAWCHECK_FLAG ": ps5vk's own 8_8_8_8 words, installed by the module)" : "off");
        }
        g_lh_forced = sw_on("/data/ps5-fg/switches/hdr") || sw_on("/data/ps5-fg/switches/sdr");
        g_lh_next_poll = now + NS_TO_TSC(500000000ull);
    }
#if G6_FSR3
    if (g_fsr3_on)
    {
        g_lh_fmt = 0;
        g_fsr3_hw_hdr = fsr3_hw_hdr_prepare(gens, target);
        return !(!g_lh_forced && g_fg_hdr_votes > 0);
    }
    g_fsr3_hw_hdr = false;
    if (g_fg_on)
#else
    if (g_fg_on)
#endif
    {
        g_lh_fmt = 0;
        lh_install(0, 0); /* mvfg records: it reads the same views as bytes */
        return true;
    }
    const bool hdr = g_fg_hdr && g_fg_lsfg_hdr; /* 10-bit buffers and the path not turned off */
    if (g_lh_state == 0 && (hdr || g_lh_rawcheck))
        lh_init();
    const uint32_t fmt = g_lh_state != 1 ? 0u : g_lh_rawcheck ? LH_FMT_8888 : hdr ? LH_FMT_2101010 : 0u;
    if (fmt != g_lh_fmt)
    {
        /* the 10-bit decode on or off: LSFG's history was built from the other reading of the same bytes */
        const bool restart = (fmt == LH_FMT_2101010) != (g_lh_fmt == LH_FMT_2101010);
        flog(LH_LOG, "live: LSFG %s%s\n",
             fmt == LH_FMT_2101010 ? "10-bit path ON: frame + output views read/written as 2_10_10_10"
             : fmt == LH_FMT_8888  ? "raw-view self-test: frame + output views carry the module's 8_8_8_8 words"
                                   : "10-bit path off: ps5vk's own R8G8B8A8 descriptors",
             restart ? " (LSFG restarts its history)" : "");
        if (restart && g_backend)
            g_backend->Reset();
        g_lh_fmt = fmt;
        g_lh_switches++;
    }
    /* the path on and the detector about to change its answer (the buffers' format is not the one LSFG records
     * with): its generated frames would be green or wrong for ~1 s - real frames only until it has decided */
    const bool pending = g_fg_lsfg_hdr && !g_lh_forced && g_fg_hdr_votes > 0; /* forced: the votes are stale */
    g_lh_pending += pending;
    if (fmt == 0u)
    {
        lh_install(0, 0);
        if (pending)
            return false;
        if (hdr)
        {
            g_lh_nopath++; /* 10-bit buffers and no 10-bit path (lsfg-hdr UNAVAILABLE): real frames only */
            return false;
        }
        return true;
    }
    uint32_t want = 0x7u; /* the 3 ring images: this frame, the one before (generate), the next one's (idle) */
    const uint32_t n = gens < 1u ? 1u : gens > 2u ? 2u : gens;
    for (uint32_t g = 0; g < n; g++)
        want |= 1u << (3u + 2u * g + (target & 1u));
    if (!lh_install(want, fmt))
    {
        g_lh_refused++;
        if (!g_lh_refusing)
            flog(LH_LOG,
                 "lsfg-hdr: REFUSED: %d raw views needed, budget %u (the driver's %u, mvview keeps %u) - %s\n",
                 __builtin_popcount(want), LH_BUDGET, LH_RAW_SLOTS, LH_OTHER_SLOTS,
                 hdr ? "real frames only" : "ps5vk's own descriptors");
        g_lh_refusing = true;
        return !hdr;
    }
    if (g_lh_refusing)
        flog(LH_LOG, "lsfg-hdr: raw views fit again (%d of %u)\n", __builtin_popcount(want), LH_BUDGET);
    g_lh_refusing = false;
    if (fmt == LH_FMT_2101010)
        g_lh_blocks++;
    else
        g_lh_check_blocks++;
    return !pending;
}

/* 4096 pixels spread over a 4K image, the same ones in the generated and the real frame (mvfg_detect_hdr's spread) */
static inline size_t lh_px(uint32_t i)
{
    return (size_t)(((uint64_t)i * 2654435761ull + 12345ull) % ((uint64_t)LSFG_W * LSFG_H));
}

struct lh_stats
{
    uint32_t out_c0, out_ff, real_c0, real_ff; /* top byte >= 0xc0 (opaque 10-bit) and == 0xff (8-bit alpha) */
    uint32_t jumps;                            /* a 10-bit channel 128+ units from the real frame's */
    uint64_t diff_sum;                         /* the three 10-bit channels' differences, summed */
};

static void lh_compare(const void *out, const void *real, lh_stats *s)
{
    const volatile uint32_t *o = (const volatile uint32_t *)out, *r = (const volatile uint32_t *)real;
    const uint32_t n = 4096u;
    /* the GPU wrote the output (and the game the real frame's source): their sampled lines leave the CPU cache first */
    for (uint32_t i = 0; i < n; i++)
    {
        ps5vk_flush_cpu_cache_nofence((const void *)(o + lh_px(i)), 4);
        ps5vk_flush_cpu_cache_nofence((const void *)(r + lh_px(i)), 4);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *s = lh_stats{};
    for (uint32_t i = 0; i < n; i++)
    {
        const uint32_t a = o[lh_px(i)], b = r[lh_px(i)];
        s->out_c0 += (a >> 24) >= 0xc0u;
        s->out_ff += (a >> 24) == 0xffu;
        s->real_c0 += (b >> 24) >= 0xc0u;
        s->real_ff += (b >> 24) == 0xffu;
        uint32_t worst = 0;
        for (int c = 0; c < 3; c++)
        {
            const int32_t d = (int32_t)((a >> (10 * c)) & 1023u) - (int32_t)((b >> (10 * c)) & 1023u);
            const uint32_t ad = (uint32_t)(d < 0 ? -d : d);
            s->diff_sum += ad;
            worst = ad > worst ? ad : worst;
        }
        s->jumps += worst >= 128u;
    }
}

/* worker_frame, after the output-set wait and before the copy flag: output set `target` then holds block seq-2's
 * output (shown, and block seq waits for the flag before writing it), `real` this frame's ring image. Every 600
 * frames while LSFG is the generator and the buffers are 10-bit (or the self-test is on). Read as 10-bit words, a
 * generated frame from the 10-bit path differs from the real frame by the motion between them; one blended as bytes
 * has its fields broken wherever the bytes differed (jumps of 128+ units): compare against the self-test (its words
 * are 8_8_8_8, so with HDR output it is the old byte path) at the same spot. Both images keep their top byte >= 0xc0
 * with 10-bit buffers either way (an opaque alpha over six channel bits), so that share is only a sanity column. */
static void lsfg_hdr_check(uint64_t flips, uint64_t seq, uint32_t target, const void *real)
{
#if G6_FSR3
    if (g_fsr3_on)
        return;
#endif
    if ((flips % 600u) != 0 || g_fg_on || (!(g_fg_hdr && g_fg_lsfg_hdr) && g_lh_fmt == 0u) || !g_backend || !real)
        return;
    const void *out = g_backend->OutputMapped(0, target);
    if (!out)
        return;
    const uint64_t t0 = tsc();
    lh_stats s;
    lh_compare(out, real, &s);
    flog(LH_LOG,
         "lsfg-hdr: check frame %llu (seq %llu, %s): generated set %u vs real, as 10-bit words: jumps>=128 %u/4096, mean "
         "channel diff %.1f | top byte >= 0xc0 gen %u real %u, 0xff gen %u real %u (of 4096) | %llu us\n",
         (unsigned long long)flips, (unsigned long long)seq,
         g_lh_fmt == LH_FMT_2101010 ? "2_10_10_10" : g_lh_fmt == LH_FMT_8888 ? "self-test 8_8_8_8" : "ps5vk's own",
         target, s.jumps, (double)s.diff_sum / (3.0 * 4096.0), s.out_c0, s.real_c0, s.out_ff, s.real_ff,
         (unsigned long long)(TSC_NS(t0, tsc()) / 1000ull));
}

/* the run log's line (write_counters -> inline_counters_append) */
static void lsfg_hdr_counters_append(void)
{
    flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
         "lsfg-hdr: %s | on blocks %llu self-test blocks %llu | now %s, display buffers %s | switches %llu refused %llu "
         "no-path %llu pending %llu | raw views %d/%u (%s)\n",
         g_fg_lsfg_hdr ? "on (/data/ps5-fg/switches/lsfg-hdr)" : "off (the default)", (unsigned long long)g_lh_blocks,
         (unsigned long long)g_lh_check_blocks,
#if G6_FSR3
         g_fsr3_on                      ? (g_fsr3_hw_hdr ? "fsr3 2_10_10_10" : "parked (fsr3)")
         : g_fg_on                      ? "parked (mvfg)"
#else
         g_fg_on                        ? "parked (mvfg)"
#endif
         : g_lh_fmt == LH_FMT_2101010 ? "2_10_10_10"
         : g_lh_fmt == LH_FMT_8888    ? "self-test 8_8_8_8"
                                        : "off",
         g_fg_hdr ? "10-bit" : "8-bit", (unsigned long long)g_lh_switches, (unsigned long long)g_lh_refused,
         (unsigned long long)g_lh_nopath, (unsigned long long)g_lh_pending, __builtin_popcount(g_lh_installed), LH_BUDGET,
         g_lh_state == 1 ? "ready" : g_lh_state < 0 ? "UNAVAILABLE" : "not needed yet");
}
