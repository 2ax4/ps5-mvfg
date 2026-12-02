/* post_rcas.inc - HUD-safe AMD FidelityFX RCAS + optional Vibrance/Contrast post-processing for PS5 (ps5vk).
 * Included by loop_label_inline.inc after lsfg_hdr.inc (when G6_MVFG=1).
 *
 * Works across all three generators (MOTION / mvfg, FSR3, LSFG) in both 8-bit SDR and 10-bit PQ HDR:
 *   - Real frame: FrameView(ring_idx) -> g_post_real[target] (64KB_R_X tiled, CPU-mapped), leaving the 3-frame
 *     input ring untouched so next frame's FG/OF never sees sharpened edges.
 *   - Generated frames: OutputView(g, target) -> g_post_tmp (GPU-only) -> OutputView(g, target) via PASS 1 raw copy.
 *   - Uses 0 ps5vk raw-view slots: temporarily clears lsfg_hdr's format-50 overrides while recording post dispatches
 *     and restores them right after, so post_rcas.comp always reads/writes exact raw 32-bit pixels (SDR or 2:10:10:10).
 *   - Allocates ~96 MiB total (2 x 32 MiB CPU-mapped tiled + 1 x 32 MiB GPU-only); degrades cleanly to disabled on OOM.
 *
 * Live switches (also exposed in menu.inc):
 *   /data/ps5-fg-rcas-low | -med | -high        (default: OFF)
 *   /data/ps5-fg-color-subtle | -vivid | -cinema (default: OFF) */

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
static uint64_t g_post_blocks = 0, g_post_dispatches = 0;

static VkPipeline g_post_pipe[POST_PASSES] = {};
static VkPipelineLayout g_post_playout[POST_PASSES] = {};
static VkDescriptorSetLayout g_post_dsl[POST_PASSES] = {};
static VkDescriptorPool g_post_pool = VK_NULL_HANDLE;

static VkImage g_post_real_img[2] = {};
static VmaAllocation g_post_real_alloc[2] = {};
static VkImageView g_post_real_view[2] = {};
static void *g_post_real_mapped[2] = {};

static VkImage g_post_tmp_img = VK_NULL_HANDLE;
static VmaAllocation g_post_tmp_alloc = VK_NULL_HANDLE;
static VkImageView g_post_tmp_view = VK_NULL_HANDLE;

static VkBuffer g_post_dummy_tags = VK_NULL_HANDLE;
static VmaAllocation g_post_dummy_tags_alloc = VK_NULL_HANDLE;

static VkDescriptorSet g_post_set_real[3][2] = {}; /* [ring_idx 0..2][target 0..1] */
static VkDescriptorSet g_post_set_gen[2][2] = {};  /* [gen 0..1][target 0..1] */
static VkDescriptorSet g_post_set_copy[2][2] = {}; /* [gen 0..1][target 0..1] */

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
        flog("/data/ps5-worker.txt", "post: pipeline pass %d FAILED (rc %d)\n", pass, (int)rc);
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
            flog("/data/ps5-worker.txt",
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
    for (int t = 0; t < 2; t++)
    {
        if (g_post_real_view[t])
            vkDestroyImageView(device, g_post_real_view[t], nullptr);
        if (g_post_real_img[t])
            vmaDestroyImage(allocator, g_post_real_img[t], g_post_real_alloc[t]);
        g_post_real_view[t] = VK_NULL_HANDLE;
        g_post_real_img[t] = VK_NULL_HANDLE;
        g_post_real_alloc[t] = VK_NULL_HANDLE;
        g_post_real_mapped[t] = nullptr;
    }
    if (g_post_tmp_view)
        vkDestroyImageView(device, g_post_tmp_view, nullptr);
    if (g_post_tmp_img)
        vmaDestroyImage(allocator, g_post_tmp_img, g_post_tmp_alloc);
    g_post_tmp_view = VK_NULL_HANDLE;
    g_post_tmp_img = VK_NULL_HANDLE;
    g_post_tmp_alloc = VK_NULL_HANDLE;
    if (g_post_dummy_tags)
    {
        vmaDestroyBuffer(allocator, g_post_dummy_tags, g_post_dummy_tags_alloc);
        g_post_dummy_tags = VK_NULL_HANDLE;
        g_post_dummy_tags_alloc = VK_NULL_HANDLE;
    }
}

static void post_rcas_init(VkDevice device, VmaAllocator allocator)
{
    const char *const L = "/data/ps5-worker.txt";
    if (!g_backend)
    {
        flog(L, "post: needs g_backend\n");
        return;
    }
    const VkDescriptorType SI = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                           ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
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

    bool ok_res =
        post_create_image(device, allocator, true, &g_post_real_img[0], &g_post_real_alloc[0],
                          &g_post_real_view[0], &g_post_real_mapped[0]) &&
        post_create_image(device, allocator, true, &g_post_real_img[1], &g_post_real_alloc[1],
                          &g_post_real_view[1], &g_post_real_mapped[1]) &&
        post_create_image(device, allocator, false, &g_post_tmp_img, &g_post_tmp_alloc,
                          &g_post_tmp_view, nullptr);
    if (!ok_res)
    {
        post_cleanup_resources(device, allocator);
        flog(L, "post: 4K image alloc failed (OOM?) -> RCAS/color disabled cleanly\n");
        return;
    }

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
        VkDescriptorPoolSize ps[3] = {{SI, 16}, {SB, 16}, {ST, 16}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 16;
        ci.poolSizeCount = 3;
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
    for (int r = 0; r < 3; r++)
    {
        const VkImageView fv = g_backend->FrameView((uint64_t)r);
        if (!fv) { sets = false; continue; }
        for (int t = 0; t < 2; t++)
        {
            g_post_set_real[r][t] = alloc_set(POST_P_RCAS);
            if (!g_post_set_real[r][t]) { sets = false; continue; }
            w.begin(g_post_set_real[r][t]);
            w.image(SI, fv);
            w.buffer(tags_buf, 64u);
            w.image(ST, g_post_real_view[t]);
            w.commit(device);
        }
    }
    for (int g = 0; g < 2; g++)
        for (int t = 0; t < 2; t++)
        {
            const VkImageView ov = g_backend->OutputView((uint32_t)g, (uint32_t)t);
            if (!ov) { sets = false; continue; }
            g_post_set_gen[g][t] = alloc_set(POST_P_RCAS);
            g_post_set_copy[g][t] = alloc_set(POST_P_COPY);
            if (!g_post_set_gen[g][t] || !g_post_set_copy[g][t]) { sets = false; continue; }
            w.begin(g_post_set_gen[g][t]);
            w.image(SI, ov);
            w.buffer(tags_buf, 64u);
            w.image(ST, g_post_tmp_view);
            w.commit(device);

            w.begin(g_post_set_copy[g][t]);
            w.image(SI, g_post_tmp_view);
            w.image(ST, ov);
            w.commit(device);
        }

    if (!sets)
    {
        post_cleanup_resources(device, allocator);
        flog(L, "post: descriptor sets FAILED -> RCAS/color disabled\n");
        return;
    }

    g_post_ready = true;
    flog(L, "post: FidelityFX RCAS + color READY (%llu ms; real_post %p / %p, ~96 MiB, 0 raw-view slots)\n",
         (unsigned long long)(TSC_NS(c0, tsc()) / 1000000ull), g_post_real_mapped[0], g_post_real_mapped[1]);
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
    const int rcas = sw_on("/data/ps5-fg-rcas-high") ? 3
                   : sw_on("/data/ps5-fg-rcas-med") ? 2
                   : sw_on("/data/ps5-fg-rcas-low") ? 1 : 0;
    const int color = sw_on("/data/ps5-fg-color-cinema") ? 3
                    : sw_on("/data/ps5-fg-color-vivid") ? 2
                    : sw_on("/data/ps5-fg-color-subtle") ? 1 : 0;
    if ((rcas || color) && !g_post_tried && g_post_dev != VK_NULL_HANDLE)
    {
        g_post_tried = true;
        flog("/data/ps5-worker.txt", "post: RCAS / color switched on - building it now (once a session)\n");
        lsfg_heap_scope(1); /* the compiler's small blocks from our own arena, not the game's heap (heap.cpp) */
        post_rcas_init(g_post_dev, g_post_alloc);
        lsfg_heap_scope(-1);
    }
    if (rcas != g_post_rcas || color != g_post_color)
    {
        static const char *const kRcasNames[4] = {"OFF", "LOW", "MED", "HIGH"};
        static const char *const kColorNames[4] = {"OFF", "SUBTLE", "VIVID", "CINEMA"};
        g_post_rcas = rcas;
        g_post_color = color;
        flog("/data/ps5-worker.txt", "live: post RCAS %s, color %s%s\n",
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

/* Called inside worker_frame()'s inline command buffer right AFTER the active generator recorded its passes.
 * Returns true when g_post_real[target] was recorded for this block (so present_frame_job may display it if chain_ran). */
static bool post_rcas_record(VkCommandBuffer cmd, uint64_t seq, int ring_idx, uint32_t gen_count, uint32_t target)
{
    const int rcas = g_post_rcas;
    const int color = g_post_color;
    if (!g_post_ready || (rcas == 0 && color == 0) || ring_idx < 0 || ring_idx >= 3)
        return false;
    /* Never guess pixel encoding before HDR auto-detection has settled, during an HDR switch, or in test-copy mode */
    if (!g_fg_hdr_voted || g_fg_copy || (!g_lh_forced && g_fg_hdr_votes > 0))
        return false;

    static const float kSharp[4] = {0.0f, 0.40f, 0.68f, 0.92f};
    static const float kVib[4]   = {0.0f, 0.14f, 0.28f, 0.10f};
    static const float kCon[4]   = {0.0f, 0.06f, 0.12f, 0.18f};

    post_push pc = {};
    pc.flags = (g_fg_hdr ? 1u : 0u) | (g_fg_hud_mask ? 2u : 0u) |
               (g_fg_hud_extra ? 4u : 0u) | (g_fg_hud_always ? 8u : 0u);
    pc.seq = (uint32_t)seq;
    pc.w = POST_W;
    pc.h = POST_H;
    pc.sharpness = kSharp[rcas];
    pc.vibrance = kVib[color];
    pc.contrast = kCon[color];

    /* ps5vk builds image descriptors at dispatch record time: clear any format-50 raw-view overrides so post_rcas
     * and post_copy always read/write exact raw 32-bit bytes across MOTION, FSR3, and LSFG, then restore them. */
    const uint32_t save_inst = g_lh_installed;
    const uint32_t save_fmt = g_lh_installed_fmt;
    if (save_inst)
        lh_install(0, 0);

    const uint32_t t = target & 1u;
    const uint32_t ng = gen_count > 2u ? 2u : gen_count;

    /* 1. Real frame: FrameView(ring_idx) -> g_post_real[t] (input ring stays untouched for next frame's FG/OF) */
    post_dispatch(cmd, POST_P_RCAS, g_post_set_real[ring_idx][t], pc);

    /* 2. Generated frames: OutputView(g, t) -> g_post_tmp -> OutputView(g, t) */
    for (uint32_t g = 0; g < ng && !FG_PROF(6); g++)
    {
        post_dispatch(cmd, POST_P_RCAS, g_post_set_gen[g][t], pc);
        if (!FG_PROF(7))
            post_dispatch(cmd, POST_P_COPY, g_post_set_copy[g][t], pc);
    }

    if (save_inst)
        lh_install(save_inst, save_fmt);

    g_post_blocks++;
    g_post_dispatches += 1u + 2u * ng;
    return true;
}

static void post_rcas_counters_append(void)
{
    static const char *const kRcasNames[4] = {"OFF", "LOW", "MED", "HIGH"};
    static const char *const kColorNames[4] = {"OFF", "SUBTLE", "VIVID", "CINEMA"};
    flog("/data/ps5-lsfg-run.txt", "post: %s | rcas %s color %s | blocks %llu dispatches %llu\n",
         g_post_ready ? "ready" : "unavailable", kRcasNames[g_post_rcas], kColorNames[g_post_color],
         (unsigned long long)g_post_blocks, (unsigned long long)g_post_dispatches);
}
