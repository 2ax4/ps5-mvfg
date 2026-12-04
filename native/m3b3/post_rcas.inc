/* post_rcas.inc - HUD-safe AMD FidelityFX RCAS + optional Vibrance/Contrast post-processing for PS5 (ps5vk).
 * Included by loop_label_inline.inc after lsfg_hdr.inc (when G6_MVFG=1).
 *
 * Three pictures, one per ring image (64KB_R_X tiled, CPU-mapped, ~96 MiB): the real frame of ring slot r, sharpened,
 * is in picture r and is presented from its mapping. The 3-frame input ring itself stays untouched, so the
 * generators' analysis (motion, optical flow, the HUD check) never sees sharpened edges.
 *
 * Two ways, per block:
 *   - Sharpened once (2026-12-02; MOTION and FSR3, 10-bit buffers too since 2026-12-03): one dispatch, before the
 *     generator records - the ring's frame -> its picture. The generator's resolve then reads the two sharpened pictures instead of the
 *     ring's frames (its own descriptor sets over them: mvfg_post_sets / fsr3_post_sets), so the generated frames are
 *     built from sharpened pixels and need no pass of their own. Before, a block ran five full-screen dispatches (the
 *     real frame, and each generated frame through a scratch image and back): about 2.5 fps of a PS5 Pro's 40 in
 *     MOTION (36.6 with the real frame's dispatch alone, 35.2 with all five, measured with the profiling switches).
 *   - With 10-bit buffers the pictures hold the same 2:10:10:10 words as the ring (post_rcas.comp packs them back), so
 *     MOTION's resolve unpacks them as it does the ring's (mvfg.comp px()); FSR3 with hardware 10-bit reads them
 *     through their own 2_10_10_10 raw views, swapped in for the ring's right before its resolves (lsfg_hdr.inc
 *     fsr3_post_hw_views), in software 10-bit as bytes. /data/ps5-fg/switches/sharp1-hdr-off (live) keeps the old way there.
 *     (10-bit was left out at first for the raw views: FSR3's ring views carry format 50 while it records.)
 *   - As before (LSFG, the 2-picture fallback): the real frame -> its picture, then each generated frame
 *     OutputView(g, target) -> the picture nobody reads now -> OutputView(g, target). That picture is slot r + 1:
 *     frame seq - 2's, whose presentation is over before this block may run.
 *   - Uses 0 ps5vk raw-view slots: temporarily clears lsfg_hdr's format-50 overrides while recording post dispatches
 *     and restores them right after, so post_rcas.comp always reads/writes exact raw 32-bit pixels (SDR or 2:10:10:10).
 *     (FSR3's resolve, sharpened once with hardware 10-bit, puts two pictures in its own 5 slots, not more.)
 *   - Degrades cleanly on OOM: tries 3 pictures (~96 MiB, sharpened-once capable), falls back to 2 pictures (~64 MiB,
 *     reusing picture[target] as generated-frame scratch before sharpening the real frame) if the 3rd fails, or disables
 *     cleanly if fewer than 2 can be allocated.
 *
 * Live switches (also exposed in menu.inc):
 *   /data/ps5-fg/switches/rcas-low | -med | -high        (default: OFF)
 *   /data/ps5-fg/switches/color-subtle | -vivid | -cinema (default: OFF)
 *   /data/ps5-fg/switches/sharp1-hdr-off                  (default: sharpened once with 10-bit buffers too) */

#include "post_spv.h"

#define POST_W 3840u
#define POST_H 2160u
#define POST_FRAME_BYTES 33423360ull /* 3840 * 2176 * 4 (64KB_R_X display buffer size) */

enum
{
    POST_P_RCAS = 0,
    POST_P_COPY = 1,
    POST_PASSES = 2
};

struct post_push
{
    uint32_t flags;  /* bit 0 = 10-bit HDR, bit 1 = hud_mask, bit 2 = hud_extra, bit 3 = hud_always */
    uint32_t seq;
    uint32_t w;
    uint32_t h;
    float sharpness; /* 0.0, 0.40, 0.68, 0.92 */
    float vibrance;  /* 0.0, 0.14, 0.28, 0.10 */
    float contrast;  /* 0.0, 0.06, 0.12, 0.18 */
    uint32_t pad;
};

static bool g_post_ready = false;
static volatile int g_post_rcas = 0;  /* 0 = OFF, 1 = LOW, 2 = MED, 3 = HIGH */
static volatile int g_post_color = 0; /* 0 = OFF, 1 = SUBTLE, 2 = VIVID, 3 = CINEMA */
static uint64_t g_post_blocks = 0, g_post_dispatches = 0, g_post_once_blocks = 0, g_post_once_hdr_blocks = 0;
static volatile bool g_post_once_hdr = true; /* sharpened once with 10-bit buffers (opt-out: /data/ps5-fg/switches/sharp1-hdr-off) */

static VkPipeline g_post_pipe[POST_PASSES] = {};
static VkPipelineLayout g_post_playout[POST_PASSES] = {};
static VkDescriptorSetLayout g_post_dsl[POST_PASSES] = {};
static VkDescriptorPool g_post_pool = VK_NULL_HANDLE;

static VkImage g_post_img[3] = {};
static VmaAllocation g_post_img_alloc[3] = {};
static VkImageView g_post_view[3] = {};
static void *g_post_mapped[3] = {};
static int g_post_imgs = 0; /* 3: full (~96 MiB, sharpened once); 2: base-PS5 fallback (~64 MiB, 5 dispatches) */
/* the frame count whose sharpened picture a slot holds, as recorded (a block that never ran wrote nothing: the next
 * block asks whether it ran) */
static uint64_t g_post_slot_count[3] = {~0ull, ~0ull, ~0ull};

static VkBuffer g_post_dummy_tags = VK_NULL_HANDLE;
static VmaAllocation g_post_dummy_tags_alloc = VK_NULL_HANDLE;

static VkDescriptorSet g_post_set_real[3] = {};       /* [ring slot]: the ring's frame -> its picture (3-img mode) */
static VkDescriptorSet g_post_set_real_2[3][2] = {};  /* [ring slot][target]: ring's frame -> picture[t] (2-img mode) */
static VkDescriptorSet g_post_set_gen[3][2][2] = {};  /* [ring slot][gen][target]: a generated frame -> scratch */
static VkDescriptorSet g_post_set_copy[3][2][2] = {}; /* ... and back */

static bool post_create_pass(VkDevice device, int pass, const VkDescriptorType *types, uint32_t n)
{
    VkDescriptorSetLayoutBinding b[4] = {};
    for (uint32_t i = 0; i < n; i++)
    {
        b[i].binding = i;
        b[i].descriptorType = types[i];
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = n;
    lci.pBindings = b;
    if (vkCreateDescriptorSetLayout(device, &lci, nullptr, &g_post_dsl[pass]) != VK_SUCCESS)
        return false;
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(post_push)};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &g_post_dsl[pass];
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &pci, nullptr, &g_post_playout[pass]) != VK_SUCCESS)
        return false;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = g_post_spv_words[pass] * 4u;
    smi.pCode = g_post_spv[pass];
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &smi, nullptr, &module) != VK_SUCCESS)
        return false;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.layout = g_post_playout[pass];
    const VkResult rc = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &g_post_pipe[pass]);
    if (rc != VK_SUCCESS)
        flog("/data/ps5-fg/logs/ps5-worker.txt", "post: pipeline pass %d FAILED (rc %d)\n", pass, (int)rc);
    return rc == VK_SUCCESS;
}

static bool post_create_image(VkDevice device, VmaAllocator allocator, bool tiled_mapped, VkImage *out_img,
                              VmaAllocation *out_alloc, VkImageView *out_view, void **out_mapped)
{
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {POST_W, POST_H, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (tiled_mapped)
        ici.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo aci = {};
    aci.usage = tiled_mapped ? VMA_MEMORY_USAGE_CPU_TO_GPU : VMA_MEMORY_USAGE_GPU_ONLY;
    if (tiled_mapped)
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

    VkImage img = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VmaAllocationInfo info = {};
    VkResult r = vmaCreateImage(allocator, &ici, &aci, &img, &alloc, &info);
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY)
    {
        aci.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        r = vmaCreateImage(allocator, &ici, &aci, &img, &alloc, &info);
    }
    if (r != VK_SUCCESS)
        return false;

    if (tiled_mapped)
    {
        VkMemoryRequirements req = {};
        vkGetImageMemoryRequirements(device, img, &req);
        if (!info.pMappedData || req.alignment < 0x200000ull || req.size < POST_FRAME_BYTES)
        {
            flog("/data/ps5-fg/logs/ps5-worker.txt",
                 "post: tiled real_post unusable (mapped %p align %llu size %llu)\n",
                 info.pMappedData, (unsigned long long)req.alignment, (unsigned long long)req.size);
            vmaDestroyImage(allocator, img, alloc);
            return false;
        }
        memset(info.pMappedData, 0, (size_t)POST_FRAME_BYTES);
        ps5vk_flush_cpu_cache(info.pMappedData, (size_t)POST_FRAME_BYTES);
    }

    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = img;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(device, &vci, nullptr, &view) != VK_SUCCESS)
    {
        vmaDestroyImage(allocator, img, alloc);
        return false;
    }

    *out_img = img;
    *out_alloc = alloc;
    *out_view = view;
    if (out_mapped)
        *out_mapped = info.pMappedData;
    return true;
}

static void post_cleanup_resources(VkDevice device, VmaAllocator allocator)
{
    for (int r = 0; r < 3; r++)
    {
        if (g_post_view[r])
            vkDestroyImageView(device, g_post_view[r], nullptr);
        if (g_post_img[r])
            vmaDestroyImage(allocator, g_post_img[r], g_post_img_alloc[r]);
        g_post_view[r] = VK_NULL_HANDLE;
        g_post_img[r] = VK_NULL_HANDLE;
        g_post_img_alloc[r] = VK_NULL_HANDLE;
        g_post_mapped[r] = nullptr;
    }
    g_post_imgs = 0;
    if (g_post_dummy_tags)
    {
        vmaDestroyBuffer(allocator, g_post_dummy_tags, g_post_dummy_tags_alloc);
        g_post_dummy_tags = VK_NULL_HANDLE;
        g_post_dummy_tags_alloc = VK_NULL_HANDLE;
    }
}

static void post_rcas_init(VkDevice device, VmaAllocator allocator)
{
    const char *const L = "/data/ps5-fg/logs/ps5-worker.txt";
    if (!g_backend)
    {
        flog(L, "post: needs g_backend\n");
        return;
    }
    const VkDescriptorType SI = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                           ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    const VkDescriptorType t_rcas[] = {SI, SB, ST};
    const VkDescriptorType t_copy[] = {SI, ST};

    const uint64_t c0 = tsc();
    const bool ok_pipes =
        post_create_pass(device, POST_P_RCAS, t_rcas, 3) &&
        post_create_pass(device, POST_P_COPY, t_copy, 2);
    if (!ok_pipes)
    {
        flog(L, "post: pipelines FAILED -> RCAS/color unavailable\n");
        return;
    }

    int n_imgs = 0;
    for (int r = 0; r < 3; r++)
    {
        if (!post_create_image(device, allocator, true, &g_post_img[r], &g_post_img_alloc[r], &g_post_view[r],
                               &g_post_mapped[r]))
            break;
        n_imgs++;
    }
    if (n_imgs < 2)
    {
        post_cleanup_resources(device, allocator);
        flog(L, "post: 4K image alloc failed (OOM?) -> RCAS/color disabled cleanly\n");
        return;
    }
    g_post_imgs = n_imgs;

    VkBuffer tags_buf = g_fg_tags;
    if (tags_buf == VK_NULL_HANDLE)
    {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = 64u;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info = {};
        if (vmaCreateBuffer(allocator, &bci, &aci, &g_post_dummy_tags, &g_post_dummy_tags_alloc, &info) != VK_SUCCESS ||
            !info.pMappedData)
        {
            post_cleanup_resources(device, allocator);
            flog(L, "post: dummy tags alloc failed -> RCAS/color disabled\n");
            return;
        }
        memset(info.pMappedData, 0, 64u);
        ps5vk_flush_cpu_cache(info.pMappedData, 64u);
        tags_buf = g_post_dummy_tags;
    }

    {
        /* its own 27 sets, and the generators' resolve sets over the three pictures (MOTION 12, FSR3 36), with the UI
         * masks (main) and #153's sets: both sides' additions (a larger pool costs next to nothing) */
        VkDescriptorPoolSize ps[4] = {{SI, 160}, {SB, 224}, {ST, 96}, {CS, 144}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 80;
        ci.poolSizeCount = 4;
        ci.pPoolSizes = ps;
        if (vkCreateDescriptorPool(device, &ci, nullptr, &g_post_pool) != VK_SUCCESS)
        {
            post_cleanup_resources(device, allocator);
            flog(L, "post: descriptor pool FAILED\n");
            return;
        }
    }

    auto alloc_set = [&](int pass) {
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_post_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_post_dsl[pass];
        VkDescriptorSet s = VK_NULL_HANDLE;
        return vkAllocateDescriptorSets(device, &ai, &s) == VK_SUCCESS ? s : VK_NULL_HANDLE;
    };

    fg_writer w;
    bool sets = true;
    if (g_post_imgs == 3)
    {
        for (int r = 0; r < 3; r++)
        {
            const VkImageView fv = g_backend->FrameView((uint64_t)r);
            g_post_set_real[r] = fv ? alloc_set(POST_P_RCAS) : VK_NULL_HANDLE;
            if (!g_post_set_real[r]) { sets = false; continue; }
            w.begin(g_post_set_real[r]);
            w.image(SI, fv);
            w.buffer(tags_buf, 64u);
            w.image(ST, g_post_view[r]);
            w.commit(device);
            for (int g = 0; g < 2; g++)
                for (int t = 0; t < 2; t++)
                {
                    const VkImageView ov = g_backend->OutputView((uint32_t)g, (uint32_t)t);
                    const VkImageView tmp = g_post_view[(r + 1) % 3];
                    if (!ov) { sets = false; continue; }
                    g_post_set_gen[r][g][t] = alloc_set(POST_P_RCAS);
                    g_post_set_copy[r][g][t] = alloc_set(POST_P_COPY);
                    if (!g_post_set_gen[r][g][t] || !g_post_set_copy[r][g][t]) { sets = false; continue; }
                    w.begin(g_post_set_gen[r][g][t]);
                    w.image(SI, ov);
                    w.buffer(tags_buf, 64u);
                    w.image(ST, tmp);
                    w.commit(device);

                    w.begin(g_post_set_copy[r][g][t]);
                    w.image(SI, tmp);
                    w.image(ST, ov);
                    w.commit(device);
                }
        }
    }
    else
    {
        /* 2-picture ~64 MiB fallback: reuse g_post_view[t] as generated-frame scratch before sharpening the real frame */
        for (int r = 0; r < 3; r++)
        {
            const VkImageView fv = g_backend->FrameView((uint64_t)r);
            if (!fv) { sets = false; continue; }
            for (int t = 0; t < 2; t++)
            {
                g_post_set_real_2[r][t] = alloc_set(POST_P_RCAS);
                if (!g_post_set_real_2[r][t]) { sets = false; continue; }
                w.begin(g_post_set_real_2[r][t]);
                w.image(SI, fv);
                w.buffer(tags_buf, 64u);
                w.image(ST, g_post_view[t]);
                w.commit(device);
            }
        }
        for (int g = 0; g < 2; g++)
            for (int t = 0; t < 2; t++)
            {
                const VkImageView ov = g_backend->OutputView((uint32_t)g, (uint32_t)t);
                if (!ov) { sets = false; continue; }
                g_post_set_gen[0][g][t] = alloc_set(POST_P_RCAS);
                g_post_set_copy[0][g][t] = alloc_set(POST_P_COPY);
                if (!g_post_set_gen[0][g][t] || !g_post_set_copy[0][g][t]) { sets = false; continue; }
                w.begin(g_post_set_gen[0][g][t]);
                w.image(SI, ov);
                w.buffer(tags_buf, 64u);
                w.image(ST, g_post_view[t]);
                w.commit(device);

                w.begin(g_post_set_copy[0][g][t]);
                w.image(SI, g_post_view[t]);
                w.image(ST, ov);
                w.commit(device);
            }
    }

    if (!sets)
    {
        post_cleanup_resources(device, allocator);
        flog(L, "post: descriptor sets FAILED -> RCAS/color disabled\n");
        return;
    }

    g_post_ready = true;
    if (g_post_imgs == 3)
    {
        const bool once = mvfg_post_sets(device, g_post_pool, g_post_view);
        flog(L, "post: FidelityFX RCAS + color READY (%llu ms; pictures %p / %p / %p, ~96 MiB, 0 raw-view slots); MOTION "
                "sharpened once: %s\n",
             (unsigned long long)(TSC_NS(c0, tsc()) / 1000000ull), g_post_mapped[0], g_post_mapped[1], g_post_mapped[2],
             once ? "yes (one dispatch a block)" : "no (its sets failed: five dispatches a block)");
    }
    else
    {
        flog(L, "post: FidelityFX RCAS + color READY (%llu ms; 2 pictures %p / %p, ~64 MiB fallback, 0 raw-view slots; "
                "five dispatches a block)\n",
             (unsigned long long)(TSC_NS(c0, tsc()) / 1000000ull), g_post_mapped[0], g_post_mapped[1]);
    }
}

static int post_rcas_ring_slot(const void *frame_mapped)
{
    if (!g_backend || !frame_mapped)
        return -1;
    for (int r = 0; r < 3; r++)
        if (g_backend->FrameMappedAt((uint64_t)r) == frame_mapped)
            return r;
    return -1;
}

/* built the first time RCAS or Color is switched on, not at start-up (2026-12-01): its three 4K images (~96 MiB) were
 * taken for every player with both off - a base PS5 has ~914 MiB free with the GPU memory patch. Once a session. */
static VkDevice g_post_dev = VK_NULL_HANDLE;
static VmaAllocator g_post_alloc = VK_NULL_HANDLE;
static bool g_post_tried = false;
static void post_rcas_defer(VkDevice device, VmaAllocator allocator)
{
    g_post_dev = device;
    g_post_alloc = allocator;
}
static void post_rcas_poll(void)
{
    const int rcas = sw_on("/data/ps5-fg/switches/rcas-high") ? 3
                   : sw_on("/data/ps5-fg/switches/rcas-med") ? 2
                   : sw_on("/data/ps5-fg/switches/rcas-low") ? 1 : 0;
    const int color = sw_on("/data/ps5-fg/switches/color-cinema") ? 3
                    : sw_on("/data/ps5-fg/switches/color-vivid") ? 2
                    : sw_on("/data/ps5-fg/switches/color-subtle") ? 1 : 0;
    if ((rcas || color) && !g_post_tried && g_post_dev != VK_NULL_HANDLE)
    {
        g_post_tried = true;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "post: RCAS / color switched on - building it now (once a session)\n");
        lsfg_heap_scope(1); /* the compiler's small blocks from our own arena, not the game's heap (heap.cpp) */
        post_rcas_init(g_post_dev, g_post_alloc);
        lsfg_heap_scope(-1);
    }
#if G6_FSR3
    /* FSR3's resolve sets over the pictures: once both are built, whichever came first (3-picture mode only) */
    static bool fsr3_tried = false;
    if (g_post_ready && g_post_imgs == 3 && g_fsr3_fi_ready && !fsr3_tried)
    {
        fsr3_tried = true;
        const bool once = fsr3_post_sets(g_post_dev, g_post_pool, g_post_view);
        /* with hardware 10-bit its resolve reads them through their own 2_10_10_10 raw views (lsfg_hdr.inc) */
        const bool hw10 = once && lh_post_views(g_post_view, g_post_mapped);
        flog("/data/ps5-fg/logs/ps5-worker.txt", "post: FSR3 sharpened once: %s; with hardware 10-bit: %s\n",
             once ? "yes (one dispatch a block)" : "no (its sets failed: five dispatches a block)",
             hw10 ? "yes (the pictures' 2_10_10_10 views)" : "no (five dispatches a block)");
    }
#endif
    const bool once_hdr = !sw_on("/data/ps5-fg/switches/sharp1-hdr-off"); /* opt-out */
    static bool once_hdr_logged = false;
    if (once_hdr != g_post_once_hdr || !once_hdr_logged)
    {
        once_hdr_logged = true;
        g_post_once_hdr = once_hdr;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: sharpened once with 10-bit buffers %s\n",
             once_hdr ? "ON (MOTION / FSR3 build their frames from the sharpened pictures)"
                      : "off (/data/ps5-fg/switches/sharp1-hdr-off: five dispatches a block, as before)");
    }
    if (rcas != g_post_rcas || color != g_post_color)
    {
        static const char *const kRcasNames[4] = {"OFF", "LOW", "MED", "HIGH"};
        static const char *const kColorNames[4] = {"OFF", "SUBTLE", "VIVID", "CINEMA"};
        g_post_rcas = rcas;
        g_post_color = color;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: post RCAS %s, color %s%s\n",
             kRcasNames[rcas], kColorNames[color], g_post_ready ? "" : " (post_rcas unavailable)");
    }
}

static void post_dispatch(VkCommandBuffer cmd, int pass, VkDescriptorSet set, const post_push &pc)
{
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_post_pipe[pass]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_post_playout[pass], 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, g_post_playout[pass], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (POST_W + 7u) / 8u, (POST_H + 7u) / 8u, 1u);
}

/* the pass has something to do on this block, and pixels it can trust: never guess the pixel encoding before the HDR
 * auto-detection has settled, during an HDR switch, or in test-copy mode */
static bool post_wanted(int ring_idx)
{
    return g_post_ready && (g_post_rcas != 0 || g_post_color != 0) && ring_idx >= 0 && ring_idx < 3 &&
           g_fg_hdr_voted && !g_fg_copy && (g_lh_forced || g_fg_hdr_votes <= 0);
}

static post_push post_constants(uint64_t seq)
{
    static const float kSharp[4] = {0.0f, 0.40f, 0.68f, 0.92f};
    static const float kVib[4]   = {0.0f, 0.14f, 0.28f, 0.10f};
    static const float kCon[4]   = {0.0f, 0.06f, 0.12f, 0.18f};
    post_push pc = {};
    pc.flags = (g_fg_hdr ? 1u : 0u) | (g_fg_hud_mask ? 2u : 0u) |
               (g_fg_hud_extra ? 4u : 0u) | (g_fg_hud_always ? 8u : 0u);
    pc.seq = (uint32_t)seq;
    pc.w = POST_W;
    pc.h = POST_H;
    pc.sharpness = kSharp[g_post_rcas & 3];
    pc.vibrance = kVib[g_post_color & 3];
    pc.contrast = kCon[g_post_color & 3];
    return pc;
}

/* Sharpened once. Called inside worker_frame()'s inline command buffer BEFORE the generator records, with which
 * generator that will be (FSR3 without the hybrid, or MOTION). Records the real frame's dispatch and tells that
 * generator to read the sharpened pictures (g_fsr3_post_pre / g_fg_post_pre, for this block's recording only).
 * Returns the picture slot the real frame is presented from, or -1: not this way (post_rcas_record then).
 * prev_ran: the block of frame seq - 1 was taken into the game's stream, so what it recorded has run. */
static int post_rcas_once(VkCommandBuffer cmd, uint64_t seq, int ring_idx, bool gen_fsr3, bool gen_mvfg, bool prev_ran)
{
    g_fg_post_pre = false;
#if G6_FSR3
    g_fsr3_post_pre = false;
    const bool fs = gen_fsr3 && g_fsr3_post_sets;
#else
    const bool fs = false;
    (void)gen_fsr3;
#endif
    const bool mv = gen_mvfg && g_fg_post_sets;
    if (g_post_imgs < 3 || !post_wanted(ring_idx) || FG_PROF(10) || (!fs && !mv))
        return -1;
    /* 10-bit buffers: the pictures hold the ring's packed words. MOTION unpacks them itself; FSR3 with hardware 10-bit
     * needs their raw views (fsr3_post_hw_views), without it (lsfg-hdr unavailable) it unpacks them too. */
    /* (t36 review) only once the output has settled: the game's buffers and ours registered in the same format, no
     * pause for a format change pending. The moment HDR is switched on in-game, the detector says 10-bit while our
     * buffers (and FSR3's ring views) are still 8-bit until the pause takes hold, and a block recorded then with the
     * pictures' 10-bit views crashed the game (base PS5, 4.51, FSR3, hardware 10-bit). The old way meanwhile, as
     * test27 shows it survives the switch. */
    const bool hdr_settled = g_fg_reg_fmt == (g_fg_hdr ? 1 : 0) && !g_fg_fmt_block && !g_fg_veto_clash;
#if G6_FSR3
    if (g_fg_hdr && (!g_post_once_hdr || !hdr_settled || (fs && g_fsr3_hw_hdr && !g_lh_post_ok)))
        return -1;
#else
    if (g_fg_hdr && (!g_post_once_hdr || !hdr_settled))
        return -1;
#endif
    /* the count the generator's record is about to give this frame */
#if G6_FSR3
    const uint64_t count = g_backend->Count();
#else
    const uint64_t count = g_backend->Count();
#endif
    if ((int)(count % 3) != ring_idx)
        return -1;
    /* the HUD's state for the sharpening (skip_rcas_hud): the HUD check of this block has not run yet at this point
     * of the stream, the one of the block before has - a frame's lag on a HUD that appears or goes */
    const post_push pc = post_constants(seq - 1);
    const int prev = (ring_idx + 2) % 3;
    /* ps5vk builds image descriptors at record time: the ring's format-50 raw views (FSR3, hardware 10-bit) off for
     * these dispatches, which read and write raw words, and back for the generator's passes (post_rcas_record too) */
    const uint32_t save_inst = g_lh_installed;
    const uint32_t save_fmt = g_lh_installed_fmt;
    if (save_inst)
        lh_install(0, 0);
    /* the frame before: its own block sharpened it - unless that block did not run, or did not sharpen (the pass
     * just switched on, another generator until now). Then here, from the ring: it still holds that frame. */
    if (!(prev_ran && g_post_slot_count[prev] == count - 1))
    {
        post_dispatch(cmd, POST_P_RCAS, g_post_set_real[prev], pc);
        g_post_slot_count[prev] = count - 1;
        g_post_dispatches++;
    }
    post_dispatch(cmd, POST_P_RCAS, g_post_set_real[ring_idx], pc);
    g_post_slot_count[ring_idx] = count;
    if (save_inst)
        lh_install(save_inst, save_fmt);
    g_fg_post_pre = mv;
#if G6_FSR3
    g_fsr3_post_pre = fs;
#endif
    g_post_blocks++;
    g_post_once_blocks++;
    g_post_once_hdr_blocks += g_fg_hdr ? 1u : 0u;
    g_post_dispatches++;
    return ring_idx;
}

/* As before. Called right AFTER the active generator recorded its passes, when post_rcas_once did not take the
 * block. Returns the picture slot the real frame is presented from (present_frame_job shows it if the chain ran),
 * or -1. */
static int post_rcas_record(VkCommandBuffer cmd, uint64_t seq, int ring_idx, uint32_t gen_count, uint32_t target)
{
    if (!post_wanted(ring_idx))
        return -1;
    const post_push pc = post_constants(seq);

    /* ps5vk builds image descriptors at dispatch record time: clear any format-50 raw-view overrides so post_rcas
     * and post_copy always read/write exact raw 32-bit bytes across MOTION, FSR3, and LSFG, then restore them. */
    const uint32_t save_inst = g_lh_installed;
    const uint32_t save_fmt = g_lh_installed_fmt;
    if (save_inst)
        lh_install(0, 0);

    const uint32_t t = target & 1u;
    const uint32_t ng = gen_count > 2u ? 2u : gen_count;

    int out_slot;
    if (g_post_imgs == 3)
    {
        /* 1. Real frame: FrameView(ring_idx) -> its picture (input ring stays untouched for next frame's FG/OF) */
        post_dispatch(cmd, POST_P_RCAS, g_post_set_real[ring_idx], pc);
        g_post_slot_count[ring_idx] = g_backend->Count() - 1; /* the generator's record has counted this frame */

        /* 2. Generated frames: OutputView(g, t) -> picture slot + 1 (frame seq - 2's: shown long ago) -> OutputView(g, t) */
        for (uint32_t g = 0; g < ng && !FG_PROF(6); g++)
        {
            post_dispatch(cmd, POST_P_RCAS, g_post_set_gen[ring_idx][g][t], pc);
            if (!FG_PROF(7))
                post_dispatch(cmd, POST_P_COPY, g_post_set_copy[ring_idx][g][t], pc);
            g_post_slot_count[(ring_idx + 1) % 3] = ~0ull;
        }
        out_slot = ring_idx;
    }
    else
    {
        /* 2-picture fallback (~64 MiB): generated frames first using g_post_view[t] as scratch, real frame last */
        for (uint32_t g = 0; g < ng && !FG_PROF(6); g++)
        {
            post_dispatch(cmd, POST_P_RCAS, g_post_set_gen[0][g][t], pc);
            if (!FG_PROF(7))
                post_dispatch(cmd, POST_P_COPY, g_post_set_copy[0][g][t], pc);
        }
        post_dispatch(cmd, POST_P_RCAS, g_post_set_real_2[ring_idx][t], pc);
        out_slot = (int)t;
    }

    if (save_inst)
        lh_install(save_inst, save_fmt);

    g_post_blocks++;
    g_post_dispatches += 1u + 2u * ng;
    return out_slot;
}

static void post_rcas_counters_append(void)
{
    static const char *const kRcasNames[4] = {"OFF", "LOW", "MED", "HIGH"};
    static const char *const kColorNames[4] = {"OFF", "SUBTLE", "VIVID", "CINEMA"};
    flog("/data/ps5-fg/logs/ps5-lsfg-run.txt",
         "post: %s | rcas %s color %s | blocks %llu (sharpened once %llu, 10-bit %llu%s) dispatches %llu\n",
         g_post_ready ? "ready" : "unavailable", kRcasNames[g_post_rcas], kColorNames[g_post_color],
         (unsigned long long)g_post_blocks, (unsigned long long)g_post_once_blocks,
         (unsigned long long)g_post_once_hdr_blocks, g_post_once_hdr ? "" : ", off for 10-bit",
         (unsigned long long)g_post_dispatches);
}
