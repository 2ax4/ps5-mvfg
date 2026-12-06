/* mvview.inc - the game motion-vector view (G6_MVVIEW=1, inline loop only; 2026-11-28, AI-assisted; HANDOFF item 45).
 *
 * Proves the game's motion vectors (item 44) move with the camera, by reading them on the GPU the way a motion-vector
 * frame generator would:
 *  1. mvview_init (module_start): points slot 13 of the fallback upscaler's vtable (the apply, called once a frame with
 *     the render targets it reads) at mv_apply_hook, which copies the three 32-byte image descriptors - colour
 *     (inputs +0x00), depth (+0x08), motion vectors (+0x28), each obj->+8->+0x28->+0x18 as the game reads them - and
 *     forwards the call unchanged. Builds a compute pipeline (mvview.comp), three 8x8 dummy images as the views the
 *     game's descriptors are installed on (driver: ps5vk_ps5_set_raw_view, patch_driver_ps5rawview.py) and a
 *     CPU-mapped 1280x720 float4 buffer.
 *  2. /data/ps5-fg/switches/mv-capture appears (polled with the live switches): MV_CAPTURES captures, MV_SPACING frames apart.
 *     The worker adds one dispatch to that frame's chain (the block runs inside the game's DCB at the next flip):
 *     every 2nd texel of motion, depth and luma, decompressed through the game's descriptors, into the buffer.
 *  3. The present thread, once that chain's marker is reached, saves the buffer as /data/ps5-fg/captures/ps5-mv-NN-<seq>.bin and a
 *     line in /data/ps5-fg/captures/ps5-mv-index.txt (the descriptor words and the frame's input floats). Writing 14.7 MB stalls
 *     presentation ~0.1 s per capture. native/tools/fetch_mvview.py fetches and draws them.
 * The vtable slot stays hooked for the session (a pass-through: it copies 112 bytes a frame). */

#include "mvview_spv.h"
extern "C" void ps5vk_ps5_set_raw_view(VkImageView view, const uint32_t *words); /* patch_driver_ps5rawview.py */

#define MV_ACTIVE_ADDR (GAME_BASE + 0xb3d2138ull)  /* the active upscaler */
#define MV_OBJ_PSSR (GAME_BASE + 0xb3d2b70ull)     /* PSSR upscaler (PS5 Pro) */
#define MV_VT_PSSR (GAME_BASE + 0xa34c440ull)
#define MV_APPLY_SLOT_PSSR (MV_VT_PSSR + 13ull * 8ull)
#define MV_APPLY_ORIG_PSSR (GAME_BASE + 0x62e6c60ull)
#define MV_OBJ_FALLBACK (GAME_BASE + 0xb3d2db0ull) /* the fallback upscaler (PSSR is stubbed off on 13.00) */
#define MV_VT_FALLBACK (GAME_BASE + 0xa34c4e0ull)
#define MV_APPLY_SLOT (MV_VT_FALLBACK + 13ull * 8ull)
#define MV_APPLY_ORIG (GAME_BASE + 0x62eae60ull)
#define MV_W 1280u
#define MV_H 720u
#define MV_BYTES ((size_t)MV_W * MV_H * 16u)
#define MV_CAPTURES 10 /* phase 0's bar: 10 in a row, all valid */
#define MV_SPACING 20  /* frames between captures (half a second at 40 fps) */

typedef uint64_t (*mv_fn6_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

/* written by the hook (the game's render thread), read by the worker: a sequence lock (odd while writing) */
static uint64_t g_mv_orig = 0;
static bool g_mv_pssr = false; /* the hooked apply is PSSR's (/data/ps5-fg/switches/keep-pssr on a Pro), not the fallback's */
static volatile uint64_t g_mv_seq = 0;
static volatile uint64_t g_mv_calls = 0;
static uint32_t g_mv_words[3][8]; /* motion, depth, colour */
static uint64_t g_mv_desc_ptr[3];
static uint64_t g_mv_in[22];

/* camera cuts (HANDOFF item 55): the apply resets its history when inputs +0x3d is set, or when the field of view
 * (+0x48) moved more than the upscaler's threshold (+0xa4) from the last frame's (+0xa0) - 0x62eae60+0x65..0xa9.
 * The same test here, before the call (the apply then overwrites +0xa0), counts the real frames that start a cut. */
static volatile uint64_t g_mv_cuts = 0, g_mv_cuts_flag = 0, g_mv_cuts_fov = 0;

/* the inputs, published for the loader (ps5fg.c reads them from outside the game, where chasing an unknown pointer
 * cannot fault): the free .bss after m4b's probe data (item 44: 0xe7c5500..0xe7c6000, unused since) */
#define MV_PUB_ADDR (GAME_BASE + 0xe7c5500ull)
#define MV_PUB_MAGIC 0x3142555056554d47ull /* "GMUVPUB1" */
struct mv_pub
{
    uint64_t magic, seq, calls, cuts, upscaler, in[22];
};

/* the GPU side */
static bool g_mv_ready = false;
static VkPipeline g_mv_pipeline = VK_NULL_HANDLE;
static VkPipelineLayout g_mv_playout = VK_NULL_HANDLE;
static VkDescriptorSet g_mv_set = VK_NULL_HANDLE;
static VkImageView g_mv_views[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
static void *g_mv_mapped = nullptr;

/* the capture (phase 0, item 47): worker records (IDLE -> RECORDED); the present thread, once the frame's chain ran,
 * hands the buffer to the writer thread (RECORDED -> SAVING) - a save never stalls presentation - or drops it
 * (RECORDED -> IDLE, logged with why); the writer saves it (SAVING -> IDLE). */
enum
{
    MV_IDLE = 0,
    MV_RECORDED = 1,
    MV_SAVING = 2
};
static volatile int g_mv_state = MV_IDLE;
static volatile int g_mv_left = 0;
static bool g_mv_flag_seen = false;
/* the UI-layer capture (/data/ps5-fg/switches/ui-capture; UI-free generation, phase 1): the game composites its UI from its own
 * 3840x2160 RGBA8 layer (premultiplied, blended ONE / ONE_MINUS_SRC_ALPHA onto the display buffer after the scene's
 * composite - dcbprobe 7/8). Its image descriptor (T#, as the game's compose draw reads it; auto-discovered by
 * dcbprobe.inc or overridden via /data/ps5-fg/switches/uidesc.txt) is installed on the views; mvview.comp sees the 3840x2160
 * size and writes the layer's RGBA at every 3rd texel. UI_CAPTURES captures; for each, the real frames of seq and
 * seq+1 are captured alongside (mvview_before_present). */
#define UI_CAPTURES 3
static uint32_t g_mv_ui_words[8] = {0xfbdd0800u, 0xc3800000u, 0x021bc3bfu, 0x91b00facu,
                                    0x00000000u, 0x00700000u, 0x006b0000u, 0x00fbdf06u};
static volatile bool g_mv_ui = false; /* the armed capture is the UI layer's */
/* the UI layer's memory is mapped, all of it (mvfg_poll's walk over the mappings, every poll): a GPU read of
 * unmapped memory is far worse than no masks or no capture (uimocap.inc reads it too) */
static volatile bool g_fg_ui_mapped = false;
static bool g_mv_rec_ui = false, g_mv_ui_flag_seen = false;
static uint64_t g_mv_spacing = MV_SPACING;
static uint64_t g_mv_rec_seq = 0, g_mv_next_seq = 0, g_mv_index = 0, g_mv_saved = 0, g_mv_lost = 0;
static int g_mv_fail_run = 0;
static uint32_t g_mv_rec_words[3][8];
static uint64_t g_mv_rec_in[22];
static uint64_t g_mv_rec_tsc = 0, g_mv_rec_misses = 0, g_mv_arm_misses = 0;
static uint64_t g_mv_save_seq = 0;
static uint32_t g_mv_save_nonzero = 0;
static bool g_mv_writer_ok = false;

static inline bool mv_plausible(uint64_t p)
{
    return p >= 0x10000ull && (p & 7ull) == 0 && p < 0x0000800000000000ull;
}
static inline uint64_t mv_ld(uint64_t p, uint64_t off)
{
    return mv_plausible(p) ? *(const volatile uint64_t *)(uintptr_t)(p + off) : 0;
}

/* an image descriptor's size from its dwords 1 and 2 (GFX10 image resource: WIDTH_LO dword1[31:30], WIDTH_HI
 * dword2[11:0], HEIGHT dword2[27:14], each stored minus 1) */
static inline void mv_desc_size(uint32_t d1, uint32_t d2, uint32_t *w, uint32_t *h)
{
    *w = ((d1 >> 30) | ((d2 & 0xfffu) << 2)) + 1u;
    *h = ((d2 >> 14) & 0x3fffu) + 1u;
}

#include "upscale_live.inc" /* the output and render, live: slot 10 hook, the game's own reset, the size-change cut */
#include "lod_bias.inc"     /* the game's own texture LOD bias below the output (/data/ps5-fg/switches/lodbias-auto) */

static void es_fallback_insert(void); /* mvfg.inc: the early snapshot with the game's own upscaler */

/* in place of the fallback upscaler's apply(result, upscaler, inputs): it takes no float arguments (its first
 * use of xmm0 is a load), so forwarding the six integer registers is the whole call */
static uint64_t mv_apply_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    lb_apply_before(b); /* lod_bias.inc: +0xa8 before the game reads it (no switch: nothing written) */
    if (mv_plausible(c))
    {
        const volatile uint64_t *q = (const volatile uint64_t *)(uintptr_t)c;
        const uint64_t s = g_mv_seq;
        __atomic_store_n(&g_mv_seq, s + 1, __ATOMIC_RELEASE);
        for (int i = 0; i < 22; i++)
            g_mv_in[i] = q[i];
        for (int t = 0; t < 3; t++)
        {
            const uint64_t obj = g_mv_in[t == 0 ? 5 : t == 1 ? 1 : 0]; /* motion +0x28, depth +0x08, colour +0x00 */
            const uint64_t desc = mv_ld(mv_ld(mv_ld(obj, 8), 0x28), 0x18);
            g_mv_desc_ptr[t] = desc;
            for (int j = 0; j < 4; j++)
            {
                const uint64_t w = mv_ld(desc, (uint64_t)j * 8);
                g_mv_words[t][2 * j] = (uint32_t)w;
                g_mv_words[t][2 * j + 1] = (uint32_t)(w >> 32);
            }
        }
        __atomic_store_n(&g_mv_seq, s + 2, __ATOMIC_RELEASE);
        g_mv_calls++;
        const bool flag = ((g_mv_in[7] >> 40) & 0xffu) != 0; /* +0x3d */
        const bool resized = ul_apply_before(b); /* upscale_live.inc: a reset re-made the images at another size */
        bool fov_jump = false;
        if (b == MV_OBJ_FALLBACK && mv_plausible(b))
        {
            float fov, prev, thr;
            const uint32_t fbits = (uint32_t)g_mv_in[9]; /* +0x48 */
            const uint32_t pbits = *(const volatile uint32_t *)(uintptr_t)(b + 0xa0);
            const uint32_t tbits = *(const volatile uint32_t *)(uintptr_t)(b + 0xa4);
            memcpy(&fov, &fbits, 4);
            memcpy(&prev, &pbits, 4);
            memcpy(&thr, &tbits, 4);
            const float dfov = prev > fov ? prev - fov : fov - prev;
            fov_jump = dfov > thr; /* false on NaN, as the game's ucomiss/jbe */
        }
        g_mv_cuts_flag += flag;
        g_mv_cuts_fov += (fov_jump && !flag);
        g_mv_cuts += (flag || fov_jump || resized);
        /* publish (a sequence lock: odd while writing) */
        volatile struct mv_pub *pub = (volatile struct mv_pub *)(uintptr_t)MV_PUB_ADDR;
        const uint64_t ps = pub->seq;
        pub->seq = ps | 1u;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        pub->calls = g_mv_calls;
        pub->cuts = g_mv_cuts;
        pub->upscaler = b;
        for (int i = 0; i < 22; i++)
            pub->in[i] = g_mv_in[i];
        pub->magic = MV_PUB_MAGIC;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        pub->seq = (ps | 1u) + 1u;
    }
    /* dcbprobe (armed only): where the render thread's command buffer stands before / after the upscaler records */
    dcbp_apply_before();
    const uint64_t r = ((mv_fn6_t)g_mv_orig)(a, b, c, d, e, f);
    if (b == MV_OBJ_FALLBACK)
        es_fallback_insert();
    dcbp_apply_after();
    ul_apply_after(a, b);
    ul_haze_after_reset(); /* upscale_live.inc: the heat-haze input zeroed once after every reset */
    return r;
}

/* the latest descriptors, consistent (false: none yet, or one of them missing) */
static bool mv_snapshot(uint32_t words[3][8], uint64_t in[22])
{
    for (int tries = 0; tries < 100; tries++)
    {
        const uint64_t s0 = __atomic_load_n(&g_mv_seq, __ATOMIC_ACQUIRE);
        if (s0 == 0)
            return false;
        if (s0 & 1)
            continue;
        memcpy(words, g_mv_words, sizeof(g_mv_words));
        memcpy(in, g_mv_in, sizeof(g_mv_in));
        const bool ok = g_mv_desc_ptr[0] && g_mv_desc_ptr[1] && g_mv_desc_ptr[2];
        if (__atomic_load_n(&g_mv_seq, __ATOMIC_ACQUIRE) == s0)
            return ok;
    }
    return false;
}

static bool mv_install_hook(void)
{
    const uint64_t active = *(volatile uint64_t *)(uintptr_t)MV_ACTIVE_ADDR;
    const uint64_t vptr = mv_plausible(active) ? *(volatile uint64_t *)(uintptr_t)active : 0;
    const bool is_pssr = (vptr == MV_VT_PSSR);
    const bool is_fb = (vptr == MV_VT_FALLBACK);
    if (!is_pssr && !is_fb)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "mvview: active upscaler %#llx has unknown vptr %#llx: refusing to hook\n",
             (unsigned long long)active, (unsigned long long)vptr);
        return false;
    }
    const uint64_t slot = is_pssr ? MV_APPLY_SLOT_PSSR : MV_APPLY_SLOT;
    const uint64_t expected = is_pssr ? MV_APPLY_ORIG_PSSR : MV_APPLY_ORIG;
    const uint64_t cur = *(volatile uint64_t *)(uintptr_t)slot;
    flog("/data/ps5-fg/logs/ps5-worker.txt",
         "mvview: active upscaler %#llx (%s, vptr %#llx), apply slot %#llx -> %#llx (expected %#llx)\n",
         (unsigned long long)active, is_pssr ? "PSSR" : "the fallback",
         (unsigned long long)vptr, (unsigned long long)slot, (unsigned long long)cur,
         (unsigned long long)expected);
    if (cur != expected)
        return false;
    g_mv_orig = cur;
    const uint64_t page = slot & ~0x3fffull;
    if (mprotect((void *)(uintptr_t)page, 0x4000, 0x3 /* PROT_READ|PROT_WRITE */) != 0)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "mvview: mprotect refused the vtable page\n");
        return false;
    }
    *(volatile uint64_t *)(uintptr_t)slot = (uint64_t)(uintptr_t)&mv_apply_hook;
    g_mv_pssr = is_pssr;
    const int back = mprotect((void *)(uintptr_t)page, 0x4000, 0x1 /* PROT_READ: RELRO back */);
    flog("/data/ps5-fg/logs/ps5-worker.txt", "mvview: %s apply hooked (slot now %#llx; RELRO back rc %d)\n",
         is_pssr ? "PSSR" : "fallback", (unsigned long long)*(volatile uint64_t *)(uintptr_t)slot, back);
    return true;
}

#include "mvcalib.inc" /* phase 1: the full-resolution calibration capture (/data/ps5-fg/switches/mv-calib) */

/* one capture to /data: the buffer as is (1280x720 float4) and its line in the index */
static void mv_save(uint64_t seq, uint64_t index)
{
    char path[96];
    snprintf(path, sizeof(path), "/data/ps5-fg/captures/ps5-%s-%02llu-%llu.bin", g_mv_rec_ui ? "ui" : "mv",
             (unsigned long long)index, (unsigned long long)seq);
    const uint64_t t0 = tsc();
    int64_t written = -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0)
    {
        written = 0;
        const uint8_t *p = (const uint8_t *)g_mv_mapped;
        size_t left = MV_BYTES;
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
    char words[3][96];
    for (int t = 0; t < 3; t++)
        snprintf(words[t], sizeof(words[t]), "%08x %08x %08x %08x %08x %08x %08x %08x", g_mv_rec_words[t][0],
                 g_mv_rec_words[t][1], g_mv_rec_words[t][2], g_mv_rec_words[t][3], g_mv_rec_words[t][4],
                 g_mv_rec_words[t][5], g_mv_rec_words[t][6], g_mv_rec_words[t][7]);
    const float *fl = (const float *)&g_mv_rec_in[7]; /* +0x38.. */
    flog("/data/ps5-fg/captures/ps5-mv-index.txt",
         "%02llu seq %llu bytes %lld write_ms %llu nonzero %u/4096 | motion %s | depth %s | colour %s | in+0x38 floats "
         "%g %g %g %g %g %g %g %g %g %g\n",
         (unsigned long long)index, (unsigned long long)seq, (long long)written,
         (unsigned long long)(TSC_NS(t0, tsc()) / 1000000ull), g_mv_save_nonzero, words[0], words[1], words[2], fl[0],
         fl[1], fl[2], fl[3], fl[4], fl[5], fl[6], fl[7], fl[8], fl[9]);
}

/* the writer: saves a capture the present thread handed over, so a 14.7 MB write never holds up presentation (item
 * 45: three ~100 ms saves on the present thread, during which the worker waited on the ring and blocks were missed) */
alignas(0x4000) static uint8_t g_mv_writer_stack[128u * 1024u];
/* final-1160 build 12: the periodic counters file is written here, not by the frame worker. On an 11.60 console the
 * trace (/data/ps5-fg/logs/ps5-fg-events.txt) showed nearly every burst of dropped frames starting on the frame after that write
 * (frame 120 k + 1): the file I/O held the worker past the next flip, its block was missed, and the misses cascaded. */
static volatile bool g_counters_req = false;
/* the frame capture's four staged images, written here and not on the present thread (2026-12-02: the 134 MB write
 * held presentation for one to four seconds per capture - a visible hitch in every set of a test run) */
static volatile bool g_cap_write_req = false;
static void cap_write_set(void); /* loop_label_inline.inc */
static void refresh_track(void); /* loop_label_inline.inc: keeps the limiter in step with the display */
static void *mv_writer(void *arg)
{
    (void)arg;
    for (;;)
    {
        if (g_counters_req)
        {
            g_counters_req = false;
            write_counters("running");
        }
        if (__atomic_load_n(&g_cal_state, __ATOMIC_ACQUIRE) == CAL_SAVING)
        {
            cal_save();
            continue;
        }
        if (g_cap_write_req)
        {
            cap_write_set();
            g_cap_write_req = false;
            continue;
        }
        if (__atomic_load_n(&g_uimo_state, __ATOMIC_ACQUIRE) == UIMO_SAVING)
        {
            uimo_save();
            continue;
        }
        if (__atomic_load_n(&g_mv_state, __ATOMIC_ACQUIRE) != MV_SAVING)
        {
            refresh_track();
            usleep(5000);
            continue;
        }
        const uint64_t index = g_mv_index++;
        mv_save(g_mv_save_seq, index);
        g_mv_saved++;
        __atomic_store_n(&g_mv_state, MV_IDLE, __ATOMIC_RELEASE);
        if (__atomic_load_n(&g_mv_left, __ATOMIC_ACQUIRE) == 0)
            flog("/data/ps5-fg/logs/ps5-worker.txt", "mvview: capture done (%llu saved, %llu lost)\n",
                 (unsigned long long)g_mv_saved, (unsigned long long)g_mv_lost);
    }
    return nullptr;
}

static void mv_start_writer(void)
{
    pthread_attr_t attr;
    pthread_t th = {};
    int rc_set = -99, rc_create = -99;
    if (pthread_attr_init(&attr) == 0)
    {
        rc_set = pthread_attr_setstack(&attr, g_mv_writer_stack, sizeof(g_mv_writer_stack));
        if (rc_set == 0)
            rc_create = pthread_create(&th, &attr, mv_writer, nullptr);
        pthread_attr_destroy(&attr);
    }
    g_mv_writer_ok = rc_create == 0;
    flog("/data/ps5-fg/logs/ps5-worker.txt", "mvview: writer thread setstack %d create %d\n", rc_set, rc_create);
}

static VkImageView mv_dummy_view(VkDevice device, VmaAllocator allocator, VkFormat format)
{
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {8, 8, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VkResult r = vmaCreateImage(allocator, &ici, &aci, &image, &alloc, nullptr);
    VkImageView view = VK_NULL_HANDLE;
    if (r == VK_SUCCESS)
    {
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        r = vkCreateImageView(device, &vci, nullptr, &view);
    }
    flog("/data/ps5-fg/logs/ps5-worker.txt", "mvview: dummy view format %d -> %d\n", (int)format, (int)r);
    return r == VK_SUCCESS ? view : VK_NULL_HANDLE;
}

static void mvview_init(VkDevice device, VmaAllocator allocator)
{
    const char *const L = "/data/ps5-fg/logs/ps5-worker.txt";
    /* 2026-12-02: the UI layer's descriptor at start too, not only when a UI capture is armed (bring-up thread, not the
     * worker). Taken only if it is a 3840x2160 RGBA8 view like the built-in one; manual file overrides auto-discovery. */
    {
        FILE *const f = fopen("/data/ps5-fg/switches/uidesc.txt", "r");
        if (f)
        {
            uint32_t w[8];
            const bool ok = fscanf(f, "%x %x %x %x %x %x %x %x", &w[0], &w[1], &w[2], &w[3], &w[4], &w[5], &w[6], &w[7]) == 8 &&
                            w[2] == g_mv_ui_words[2] && w[3] == g_mv_ui_words[3];
            fclose(f);
            if (ok)
            {
                memcpy(g_mv_ui_words, w, sizeof(w));
                g_uiauto_manual = true;
                __atomic_store_n(&g_uiauto_state, 2, __ATOMIC_RELEASE); /* manual file overrides auto-discovery */
            }
            flog(L, "mvview: /data/ps5-fg/switches/uidesc.txt %s (UI layer %#llx)\n",
                 ok ? "taken" : "IGNORED (not 8 words of a 3840x2160 view)",
                 (unsigned long long)(((uint64_t)(g_mv_ui_words[1] & 0xffu) << 32 | g_mv_ui_words[0]) << 8));
        }
    }
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = g_mvview_spv_words * 4;
    smi.pCode = g_mvview_spv;
    VkShaderModule module = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(device, &smi, nullptr, &module);
    if (r != VK_SUCCESS)
    {
        flog(L, "mvview: shader module %d\n", (int)r);
        return;
    }
    VkDescriptorSetLayoutBinding b[4] = {};
    for (uint32_t i = 0; i < 4; i++)
    {
        b[i].binding = i;
        b[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = 4;
    lci.pBindings = b;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    r = vkCreateDescriptorSetLayout(device, &lci, nullptr, &layout);
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &layout;
    if (r == VK_SUCCESS)
        r = vkCreatePipelineLayout(device, &pci, nullptr, &g_mv_playout);
    if (r == VK_SUCCESS)
    {
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = g_mv_playout;
        r = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &g_mv_pipeline);
    }
    flog(L, "mvview: set layout + pipeline layout + pipeline -> %d\n", (int)r);
    if (r != VK_SUCCESS)
        return;
    g_mv_views[0] = mv_dummy_view(device, allocator, VK_FORMAT_R16G16_SFLOAT);
    g_mv_views[1] = mv_dummy_view(device, allocator, VK_FORMAT_R32_SFLOAT);
    g_mv_views[2] = mv_dummy_view(device, allocator, VK_FORMAT_R16G16B16A16_SFLOAT);
    if (!g_mv_views[0] || !g_mv_views[1] || !g_mv_views[2])
        return;
    VkBuffer buffer = VK_NULL_HANDLE;
    {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = MV_BYTES;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocation alloc = VK_NULL_HANDLE;
        VmaAllocationInfo info = {};
        r = vmaCreateBuffer(allocator, &bci, &aci, &buffer, &alloc, &info);
        g_mv_mapped = info.pMappedData;
        flog(L, "mvview: buffer %zu bytes -> %d, mapped %p\n", MV_BYTES, (int)r, g_mv_mapped);
        if (r != VK_SUCCESS || !g_mv_mapped)
            return;
        /* item 45's all-zero first capture: this memory is CPU-cached (type 12) and may still hold DIRTY lines from an
         * earlier use of the pool; the save's flush after the GPU write then wrote those stale bytes back over the
         * GPU's. Clean them out now, before the GPU ever writes here (after this the CPU only reads the buffer, so its
         * lines stay clean and the save's flush only invalidates). */
        const uint64_t f0 = tsc();
        ps5vk_flush_cpu_cache(g_mv_mapped, MV_BYTES);
        flog(L, "mvview: buffer's CPU cache lines flushed once (%llu us)\n", (unsigned long long)(TSC_NS(f0, tsc()) / 1000ull));
    }
    {
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 1;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = ps;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        r = vkCreateDescriptorPool(device, &ci, nullptr, &pool);
        if (r == VK_SUCCESS)
        {
            VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = pool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &layout;
            r = vkAllocateDescriptorSets(device, &ai, &g_mv_set);
        }
        flog(L, "mvview: descriptor set -> %d\n", (int)r);
        if (r != VK_SUCCESS)
            return;
        VkDescriptorImageInfo ii[3] = {};
        VkWriteDescriptorSet w[4] = {};
        for (int i = 0; i < 3; i++)
        {
            ii[i].imageView = g_mv_views[i];
            ii[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = g_mv_set;
            w[i].dstBinding = (uint32_t)i;
            w[i].descriptorCount = 1;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            w[i].pImageInfo = &ii[i];
        }
        VkDescriptorBufferInfo dbi = {buffer, 0, MV_BYTES};
        w[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[3].dstSet = g_mv_set;
        w[3].dstBinding = 3;
        w[3].descriptorCount = 1;
        w[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[3].pBufferInfo = &dbi;
        vkUpdateDescriptorSets(device, 4, w, 0, nullptr);
    }
    if (!mv_install_hook())
        return;
    ul_install(); /* upscale_live.inc: the Upscaler's slot-10 hook (the fallback upscaler only) */
    cal_init(device, allocator);
    mv_start_writer();
    g_mv_ready = true;
    flog(L, "mvview: ready (mkdir /data/ps5-fg/switches/mv-capture for %d captures, %d frames apart; writer thread %s)\n",
         MV_CAPTURES, MV_SPACING, g_mv_writer_ok ? "on" : "OFF - the present thread saves");
}


/* with the live switches (twice a second) */
static bool g_mv_arm_pending = false; /* the worker takes the misses baseline at its next look (it sees the counter) */
static void mvview_poll(void)
{
    const bool want = sw_on("/data/ps5-fg/switches/mv-capture");
    if (want && !g_mv_flag_seen && g_mv_ready)
    {
        int fd = open("/data/ps5-fg/captures/ps5-mv-index.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
        if (fd >= 0)
            close(fd);
        if (__atomic_load_n(&g_mv_state, __ATOMIC_ACQUIRE) == MV_IDLE)
            g_mv_index = 0;
        g_mv_next_seq = 0;
        g_mv_saved = 0;
        g_mv_lost = 0;
        g_mv_fail_run = 0;
        g_mv_arm_pending = true;
        g_mv_ui = false;
        g_mv_spacing = MV_SPACING;
        __atomic_store_n(&g_mv_left, MV_CAPTURES, __ATOMIC_RELEASE);
        flog("/data/ps5-fg/logs/ps5-worker.txt", "mvview: capture armed (%d, hook calls so far %llu)\n", MV_CAPTURES,
             (unsigned long long)g_mv_calls);
    }
    g_mv_flag_seen = want;
    /* the UI-layer capture: consecutive frames, with the real frames captured alongside */
    const bool ui_want = sw_on("/data/ps5-fg/switches/ui-capture"); /* the cached switch (no /data I/O on the worker) */
    if (ui_want && !g_mv_ui_flag_seen && g_mv_ready && __atomic_load_n(&g_mv_left, __ATOMIC_ACQUIRE) == 0 &&
        __atomic_load_n(&g_mv_state, __ATOMIC_ACQUIRE) == MV_IDLE)
    {
        FILE *const f = fopen("/data/ps5-fg/switches/uidesc.txt", "r");
        if (f)
        {
            uint32_t w[8];
            if (fscanf(f, "%x %x %x %x %x %x %x %x", &w[0], &w[1], &w[2], &w[3], &w[4], &w[5], &w[6], &w[7]) == 8)
                memcpy(g_mv_ui_words, w, sizeof(w));
            fclose(f);
        }
        const uint64_t base = ((uint64_t)(g_mv_ui_words[1] & 0xffu) << 32 | g_mv_ui_words[0]) << 8;
        void *start = nullptr, *end = nullptr;
        uint32_t prot = 0;
        const int q = sceKernelQueryMemoryProtection
                          ? sceKernelQueryMemoryProtection((void *)(uintptr_t)base, &start, &end, &prot)
                          : -1;
        const uint64_t need_end = base + 3840ull * 2160ull * 4ull;
        bool mapped = q == 0 && (uint64_t)(uintptr_t)start <= base;
        uint64_t covered = mapped ? (uint64_t)(uintptr_t)end : 0;
        for (int sp = 1; mapped && covered < need_end && sp < 16; sp++)
        {
            void *s2 = nullptr, *e2 = nullptr;
            uint32_t p2 = 0;
            if (sceKernelQueryMemoryProtection((void *)(uintptr_t)covered, &s2, &e2, &p2) != 0 ||
                (uint64_t)(uintptr_t)s2 != covered || (uint64_t)(uintptr_t)e2 <= covered)
                mapped = false;
            else
                covered = (uint64_t)(uintptr_t)e2;
        }
        mapped = mapped && covered >= need_end;
        flog("/data/ps5-fg/logs/ps5-worker.txt",
             "uicap: UI layer %#llx: query rc %d, mapping %#llx .. %#llx prot %#x -> %s\n",
             (unsigned long long)base, q, (unsigned long long)(uintptr_t)start, (unsigned long long)(uintptr_t)end, prot,
             mapped ? "capturing" : "NOT mapped as expected - no capture");
        if (mapped)
        {
            int fd = open("/data/ps5-fg/captures/ps5-mv-index.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
            if (fd >= 0)
                close(fd);
            g_mv_index = 0;
            g_mv_next_seq = 0;
            g_mv_saved = g_mv_lost = 0;
            g_mv_fail_run = 0;
            g_mv_arm_pending = true;
            g_mv_ui = true;
            g_mv_spacing = 1;
            __atomic_store_n(&g_mv_left, UI_CAPTURES, __ATOMIC_RELEASE);
            g_capture_index = 0;
            fd = open("/data/ps5-fg/captures/ps5-cap-index.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
            if (fd >= 0)
                close(fd);
        }
    }
    g_mv_ui_flag_seen = ui_want;
    cal_poll();
    ul_poll(); /* upscale_live.inc */
    lod_bias_poll(); /* lod_bias.inc */
    uimo_poll();
}

/* the worker, between Record and vkEndCommandBuffer: one dispatch into this frame's chain */
static void mvview_record(VkCommandBuffer cmd, uint64_t seq, uint64_t misses_now)
{
    if (g_mv_arm_pending)
    {
        g_mv_arm_pending = false;
        g_mv_arm_misses = misses_now;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "mvview: inline misses at arming %llu (seq %llu)\n", (unsigned long long)misses_now,
             (unsigned long long)seq);
    }
    /* the calibration capture has the frame to itself while it runs */
    const int cal = __atomic_load_n(&g_cal_state, __ATOMIC_ACQUIRE);
    if (cal == CAL_ARMED)
    {
        cal_record(cmd, seq);
        return;
    }
    if (cal != CAL_OFF)
        return;
    /* so has the UI-motion capture (uimocap.inc) */
    const int uimo = __atomic_load_n(&g_uimo_state, __ATOMIC_ACQUIRE);
    if (uimo == UIMO_ARMED)
    {
        uimo_record(cmd, seq);
        return;
    }
    if (uimo != UIMO_OFF)
        return;
    if (!g_mv_ready || __atomic_load_n(&g_mv_left, __ATOMIC_ACQUIRE) <= 0 ||
        __atomic_load_n(&g_mv_state, __ATOMIC_ACQUIRE) != MV_IDLE || seq < g_mv_next_seq)
        return;
    g_mv_rec_ui = g_mv_ui;
    if (g_mv_rec_ui)
    {
        /* the UI layer on all three views (the shader reads only the colour one in this mode) */
        for (int i = 0; i < 3; i++)
            memcpy(g_mv_rec_words[i], g_mv_ui_words, sizeof(g_mv_ui_words));
    }
    else if (!mv_snapshot(g_mv_rec_words, g_mv_rec_in))
        return;
    for (int i = 0; i < 3; i++)
        ps5vk_ps5_set_raw_view(g_mv_views[i], g_mv_rec_words[i]);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_mv_pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_mv_playout, 0, 1, &g_mv_set, 0, nullptr);
    vkCmdDispatch(cmd, MV_W / 8u, MV_H / 8u, 1);
    g_mv_rec_seq = seq;
    g_mv_rec_tsc = tsc();
    g_mv_rec_misses = misses_now;
    __atomic_store_n(&g_mv_state, MV_RECORDED, __ATOMIC_RELEASE);
}

/* the present thread, before frame seq is presented: a UI-layer capture whose chain ran in this frame gets its real
 * frames - this one and the next (real only, independent of the staged 4-frame capture) */
#define UI_REAL_FRAMES 2
static void mvview_before_present(uint64_t seq, bool ran)
{
    if (!ran || !g_mv_rec_ui || __atomic_load_n(&g_mv_state, __ATOMIC_ACQUIRE) != MV_RECORDED || seq != g_mv_rec_seq ||
        __atomic_load_n(&g_ui_real_left, __ATOMIC_ACQUIRE) > 0)
        return;
    __atomic_store_n(&g_ui_real_left, UI_REAL_FRAMES, __ATOMIC_RELEASE);
    flog("/data/ps5-fg/logs/ps5-worker.txt", "uicap: seq %llu ran -> its real frames %llu and %llu captured with it\n",
         (unsigned long long)seq, (unsigned long long)seq, (unsigned long long)seq + 1);
}

/* the present thread, after frame seq is on screen: hand the capture to the writer if its chain ran, else drop it -
 * every outcome logged with what the frame's block went through (chained = a block was built for it; slot = what the
 * hook of seq+1 did with it: 2 taken, 3 missed, 1 still waiting; ran = the chain's marker reached seq) */
static void mvview_after_chain(uint64_t seq, bool ran, bool chained, int slot_state, uint64_t misses_now)
{
    if (__atomic_load_n(&g_mv_state, __ATOMIC_ACQUIRE) != MV_RECORDED || seq < g_mv_rec_seq)
        return;
    const unsigned long long age_ms = (unsigned long long)(TSC_NS(g_mv_rec_tsc, tsc()) / 1000000ull);
    if (seq == g_mv_rec_seq && ran)
    {
        ps5vk_flush_cpu_cache(g_mv_mapped, MV_BYTES); /* the GPU wrote it: drop the CPU's (clean) lines before reading */
        /* a quick look at 4096 values spread over the buffer: an all-zero capture shows up here, not only offline */
        const float *v = (const float *)g_mv_mapped;
        const size_t n = MV_BYTES / sizeof(float);
        uint32_t nz = 0;
        for (size_t i = 0; i < 4096; i++)
            nz += v[(i * 2654435761ull) % n] != 0.0f;
        g_mv_save_nonzero = nz;
        g_mv_save_seq = seq;
        g_mv_next_seq = seq + g_mv_spacing;
        g_mv_fail_run = 0;
        const int left = __atomic_sub_fetch(&g_mv_left, 1, __ATOMIC_ACQ_REL);
        flog("/data/ps5-fg/logs/ps5-worker.txt",
             "mvview: seq %llu ran -> saving (nonzero %u/4096, %llu ms after recording, misses +%llu since recording, "
             "+%llu since armed; %d to go)\n",
             (unsigned long long)seq, nz, age_ms, (unsigned long long)(misses_now - g_mv_rec_misses),
             (unsigned long long)(misses_now - g_mv_arm_misses), left);
        if (g_mv_writer_ok)
            __atomic_store_n(&g_mv_state, MV_SAVING, __ATOMIC_RELEASE);
        else
        {
            mv_save(seq, g_mv_index++);
            g_mv_saved++;
            __atomic_store_n(&g_mv_state, MV_IDLE, __ATOMIC_RELEASE);
        }
        return;
    }
    /* its block was missed, or the frame went out without a chain: try again on a later frame - but a capture that
     * keeps failing must not cost every frame's generated frames, so 8 in a row cancel it */
    g_mv_lost++;
    flog("/data/ps5-fg/logs/ps5-worker.txt",
         "mvview: seq %llu LOST (recorded for %llu; chained %d, slot %d, ran %d; %llu ms after recording, misses +%llu "
         "since recording)\n",
         (unsigned long long)seq, (unsigned long long)g_mv_rec_seq, (int)chained, slot_state, (int)ran, age_ms,
         (unsigned long long)(misses_now - g_mv_rec_misses));
    if (++g_mv_fail_run >= 8)
    {
        __atomic_store_n(&g_mv_left, 0, __ATOMIC_RELEASE);
        flog("/data/ps5-fg/logs/ps5-worker.txt", "mvview: capture cancelled after 8 lost in a row (%llu saved)\n",
             (unsigned long long)g_mv_saved);
    }
    __atomic_store_n(&g_mv_state, MV_IDLE, __ATOMIC_RELEASE);
}
