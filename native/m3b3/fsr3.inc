/* fsr3.inc - AMD FidelityFX FSR 3.1 Frame Interpolation + Optical Flow v5 for PS5 (ps5vk).
 * Adapted from AMD FidelityFX SDK (MIT) to run inline inside the game's DCB alongside mvfg.inc and LSFG.
 * Included by loop_label_inline.inc after mvfg.inc (when G6_FSR3=1).
 *
 * Phase 2 (when mvfg/mvview is ready): Ultra-fast FSR 3.1 Frame Interpolation fusing:
 *   - 2560x1440 exact per-pixel game motion vectors + reversed-Z depth (shared with mvfg.inc: ~0 extra MV VRAM)
 *   - Streamlined 3-level 1-dir AMD Optical Flow v5 (480x270 -> 120x68, B->A) + forward-projected OpticalFlowVectorField
 *   - Single-pass 4K resolve with inline Frame A/B depth visibility, depth-gated Optical Flow fusion,
 *     anti-double-image resolve, full Pass 7 HUD / minimap / UI preservation, and bit-exact 10-bit HDR / 8-bit SDR.
 * Fallback (when mvview is unavailable): Phase 1 standalone bidirectional Optical Flow (of_warp). */

#include "fsr3_spv.h"

#define FSR3_OW 3840u
#define FSR3_OH 2160u
#define FSR3_LW 480u
#define FSR3_LH 270u
#define FSR3_LEVELS 3

enum
{
    FSR3_P_LUMA = 0,
    FSR3_P_DOWN = 1,
    FSR3_P_SCD = 2,
    FSR3_P_SCD_FIN = 3,
    FSR3_P_SEARCH = 4,
    FSR3_P_FILTER = 5,
    FSR3_P_SCALE = 6,
    FSR3_P_WARP = 7,
    FSR3_P_FI_OF_CLEAR = 8,
    FSR3_P_FI_OF_SCATTER = 9,
    FSR3_P_FI_OF_RESOLVE = 10,
    FSR3_P_FI_RESOLVE_HW = 11,
    FSR3_P_FI_RESOLVE_SW = 12,
    FSR3_PASSES = 13
};

struct fsr3_push
{
    uint32_t flags;      /* bit 0 = HDR, bit 1 = copy, bit 2 = hud_mask, bit 3 = cut/stale,
                            bit 4 = first_frame, bit 5 = hud_extra, bit 6 = hud_always */
    uint32_t level;
    uint32_t num_levels;
    uint32_t dir;        /* OF: 0 = B->A, 1 = A->B | FI: half_ (0 or 1) */
    float t;
    uint32_t w;
    uint32_t h;
    uint32_t seq;
};

static bool g_fsr3_ready = false;
static bool g_fsr3_fi_ready = false;
static bool g_fsr3_hw_hdr = false; /* true when lsfg_hdr.inc installed HW 2_10_10_10_UNORM descriptors for this block */
static volatile bool g_fsr3_on = false;
static volatile bool g_fsr3_noof = false; /* live diagnostic /data/ps5-fg-fsr3-noof: skip OF passes for A/B profiling */
static uint64_t g_fsr3_last_seq = ~0ull;
static uint64_t g_fsr3_blocks = 0, g_fsr3_gen_blocks = 0, g_fsr3_switches = 0;

static VkPipeline g_fsr3_pipe[FSR3_PASSES] = {};
static VkPipelineLayout g_fsr3_playout[FSR3_PASSES] = {};
static VkDescriptorSetLayout g_fsr3_dsl[FSR3_PASSES] = {};
static VkDescriptorPool g_fsr3_pool = VK_NULL_HANDLE;
static VkSampler g_fsr3_sampler = VK_NULL_HANDLE;

static uint32_t g_fsr3_lw[FSR3_LEVELS], g_fsr3_lh[FSR3_LEVELS];
static uint32_t g_fsr3_fw[FSR3_LEVELS], g_fsr3_fh[FSR3_LEVELS];

static VkImageView g_fsr3_luma[2][FSR3_LEVELS] = {};
static VkImageView g_fsr3_of_raw[FSR3_LEVELS] = {};
static VkImageView g_fsr3_of_filt[FSR3_LEVELS] = {};
static VkImageView g_fsr3_of_pred[FSR3_LEVELS] = {};
static VkImageView g_fsr3_of_ba = VK_NULL_HANDLE;
static VkImageView g_fsr3_of_ab = VK_NULL_HANDLE; /* Phase 1: A->B flow | Phase 2: forward-projected OF field */
static VkBuffer g_fsr3_prev_hist = VK_NULL_HANDLE;
static VkBuffer g_fsr3_scd = VK_NULL_HANDLE;
static VkBuffer g_fsr3_of_keys = VK_NULL_HANDLE;

static VkDescriptorSet g_fsr3_set_luma[3][2] = {};
static VkDescriptorSet g_fsr3_set_down[2][FSR3_LEVELS - 1] = {};
static VkDescriptorSet g_fsr3_set_scd[2] = {};
static VkDescriptorSet g_fsr3_set_scd_fin = VK_NULL_HANDLE;
static VkDescriptorSet g_fsr3_set_search[2][2][FSR3_LEVELS] = {};
static VkDescriptorSet g_fsr3_set_filter[2][FSR3_LEVELS] = {};
static VkDescriptorSet g_fsr3_set_scale[2][2][FSR3_LEVELS - 1] = {};
static VkDescriptorSet g_fsr3_set_scale_fast[2][FSR3_LEVELS - 1] = {}; /* Phase 2: scales directly from of_raw (skips coarse filter!) */
static VkDescriptorSet g_fsr3_set_warp[3][2][2] = {};

/* Phase 2 FI descriptor sets */
static VkDescriptorSet g_fsr3_set_of_clear = VK_NULL_HANDLE;
static VkDescriptorSet g_fsr3_set_of_scatter[2] = {};
static VkDescriptorSet g_fsr3_set_of_resolve = VK_NULL_HANDLE;
static VkDescriptorSet g_fsr3_set_fi_resolve[3][2][2] = {};

static VkImageView fsr3_image(VkDevice device, VmaAllocator allocator, VkFormat fmt, uint32_t w, uint32_t h)
{
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    if (vmaCreateImage(allocator, &ici, &aci, &image, &alloc, nullptr) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    return vkCreateImageView(device, &vci, nullptr, &view) == VK_SUCCESS ? view : VK_NULL_HANDLE;
}

static VkBuffer fsr3_buffer(VmaAllocator allocator, VkDeviceSize bytes, bool mapped, void **out_mapped)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = mapped ? VMA_MEMORY_USAGE_CPU_TO_GPU : VMA_MEMORY_USAGE_GPU_ONLY;
    if (mapped)
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VmaAllocationInfo info = {};
    if (vmaCreateBuffer(allocator, &bci, &aci, &buffer, &alloc, &info) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    if (out_mapped)
        *out_mapped = info.pMappedData;
    return buffer;
}

static bool fsr3_pass(VkDevice device, int pass, const VkDescriptorType *types, uint32_t n)
{
    VkDescriptorSetLayoutBinding b[8] = {};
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
    if (vkCreateDescriptorSetLayout(device, &lci, nullptr, &g_fsr3_dsl[pass]) != VK_SUCCESS)
        return false;
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fsr3_push)};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &g_fsr3_dsl[pass];
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &pci, nullptr, &g_fsr3_playout[pass]) != VK_SUCCESS)
        return false;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = g_fsr3_spv_words[pass] * 4u;
    smi.pCode = g_fsr3_spv[pass];
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &smi, nullptr, &module) != VK_SUCCESS)
        return false;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.layout = g_fsr3_playout[pass];
    const VkResult rc = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &g_fsr3_pipe[pass]);
    if (rc != VK_SUCCESS)
        flog("/data/ps5-worker.txt", "fsr3: pipeline pass %d FAILED (rc %d)\n", pass, (int)rc);
    return rc == VK_SUCCESS;
}

static void fsr3_init(VkDevice device, VmaAllocator allocator)
{
    const char *const L = "/data/ps5-worker.txt";
    if (!g_backend)
    {
        flog(L, "fsr3: needs g_backend\n");
        return;
    }
    const VkDescriptorType SI = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                           ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    const VkDescriptorType t_luma[] = {CS, ST};
    const VkDescriptorType t_down[] = {SI, ST};
    const VkDescriptorType t_scd[] = {SI, SB, SB};
    const VkDescriptorType t_scd_fin[] = {SB};
    const VkDescriptorType t_search[] = {SI, SI, SI, ST, SB};
    const VkDescriptorType t_filter[] = {SI, ST};
    const VkDescriptorType t_scale[] = {SI, SI, SI, ST, SB};
    const VkDescriptorType t_warp[] = {CS, CS, CS, CS, SB, ST};
    const VkDescriptorType t_of_clear[] = {SI, SB, ST};
    const VkDescriptorType t_of_scatter[] = {SI, SI, SI, SB, ST};
    const VkDescriptorType t_of_resolve[] = {SI, SB, ST};
    const VkDescriptorType t_fi_resolve[] = {CS, CS, CS, SI, SB, SB, SB, ST};

    const uint64_t c0 = tsc();
    const bool ok_of =
        fsr3_pass(device, FSR3_P_LUMA, t_luma, 2) &&
        fsr3_pass(device, FSR3_P_DOWN, t_down, 2) &&
        fsr3_pass(device, FSR3_P_SCD, t_scd, 3) &&
        fsr3_pass(device, FSR3_P_SCD_FIN, t_scd_fin, 1) &&
        fsr3_pass(device, FSR3_P_SEARCH, t_search, 5) &&
        fsr3_pass(device, FSR3_P_FILTER, t_filter, 2) &&
        fsr3_pass(device, FSR3_P_SCALE, t_scale, 5) &&
        fsr3_pass(device, FSR3_P_WARP, t_warp, 6);
    const bool ok_fi = ok_of &&
        fsr3_pass(device, FSR3_P_FI_OF_CLEAR, t_of_clear, 3) &&
        fsr3_pass(device, FSR3_P_FI_OF_SCATTER, t_of_scatter, 5) &&
        fsr3_pass(device, FSR3_P_FI_OF_RESOLVE, t_of_resolve, 3) &&
        fsr3_pass(device, FSR3_P_FI_RESOLVE_HW, t_fi_resolve, 8) &&
        fsr3_pass(device, FSR3_P_FI_RESOLVE_SW, t_fi_resolve, 8);
    flog(L, "fsr3: 13 FSR 3.1 (OF + FI HW/SW) pipelines -> OF %s, FI %s (%llu ms)\n",
         ok_of ? "ok" : "FAILED", ok_fi ? "ok" : "FAILED",
         (unsigned long long)(TSC_NS(c0, tsc()) / 1000000ull));
    if (!ok_of)
        return;

    bool res = true;
    for (int l = 0; l < FSR3_LEVELS; l++)
    {
        g_fsr3_lw[l] = l == 0 ? FSR3_LW : (g_fsr3_lw[l - 1] + 1u) / 2u;
        g_fsr3_lh[l] = l == 0 ? FSR3_LH : (g_fsr3_lh[l - 1] + 1u) / 2u;
        g_fsr3_fw[l] = (g_fsr3_lw[l] + 7u) / 8u;
        g_fsr3_fh[l] = (g_fsr3_lh[l] + 7u) / 8u;
        for (int s = 0; s < 2; s++)
        {
            g_fsr3_luma[s][l] = fsr3_image(device, allocator, VK_FORMAT_R8_UINT, g_fsr3_lw[l], g_fsr3_lh[l]);
            res = res && g_fsr3_luma[s][l];
        }
        g_fsr3_of_raw[l] = fsr3_image(device, allocator, VK_FORMAT_R16G16_SFLOAT, g_fsr3_fw[l], g_fsr3_fh[l]);
        g_fsr3_of_filt[l] = fsr3_image(device, allocator, VK_FORMAT_R16G16_SFLOAT, g_fsr3_fw[l], g_fsr3_fh[l]);
        g_fsr3_of_pred[l] = fsr3_image(device, allocator, VK_FORMAT_R16G16_SFLOAT, g_fsr3_fw[l], g_fsr3_fh[l]);
        res = res && g_fsr3_of_raw[l] && g_fsr3_of_filt[l] && g_fsr3_of_pred[l];
    }
    g_fsr3_of_ba = fsr3_image(device, allocator, VK_FORMAT_R16G16_SFLOAT, g_fsr3_fw[0], g_fsr3_fh[0]);
    g_fsr3_of_ab = fsr3_image(device, allocator, VK_FORMAT_R16G16_SFLOAT, g_fsr3_fw[0], g_fsr3_fh[0]);
    res = res && g_fsr3_of_ba && g_fsr3_of_ab;

    const VkDeviceSize hist_bytes = 9u * 64u * sizeof(float);
    const VkDeviceSize scd_bytes = 64u;
    const VkDeviceSize of_keys_bytes = (VkDeviceSize)g_fsr3_fw[0] * g_fsr3_fh[0] * 4u;
    void *hist_map = nullptr, *scd_map = nullptr;
    g_fsr3_prev_hist = fsr3_buffer(allocator, hist_bytes, true, &hist_map);
    g_fsr3_scd = fsr3_buffer(allocator, scd_bytes, true, &scd_map);
    res = res && g_fsr3_prev_hist && g_fsr3_scd && hist_map && scd_map;
    if (hist_map)
    {
        memset(hist_map, 0, hist_bytes);
        ps5vk_flush_cpu_cache(hist_map, hist_bytes);
    }
    if (scd_map)
    {
        memset(scd_map, 0, scd_bytes);
        ps5vk_flush_cpu_cache(scd_map, scd_bytes);
    }

    bool fi_res = ok_fi && g_fg_ready;
    if (fi_res)
    {
        g_fsr3_of_keys = fsr3_buffer(allocator, of_keys_bytes, false, nullptr);
        fi_res = g_fsr3_of_keys != VK_NULL_HANDLE;
    }

    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    res = res && vkCreateSampler(device, &sci, nullptr, &g_fsr3_sampler) == VK_SUCCESS;
    flog(L, "fsr3: resources (~2 MB total, zero extra 1440p images!) + sampler -> OF %s, FI %s\n",
         res ? "ok" : "FAILED", fi_res ? "ok" : "unavailable");
    if (!res)
        return;

    {
        VkDescriptorPoolSize ps[4] = {{SI, 200}, {SB, 128}, {ST, 128}, {CS, 128}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 128;
        ci.poolSizeCount = 4;
        ci.pPoolSizes = ps;
        if (vkCreateDescriptorPool(device, &ci, nullptr, &g_fsr3_pool) != VK_SUCCESS)
        {
            flog(L, "fsr3: descriptor pool FAILED\n");
            return;
        }
    }

    auto alloc_set = [&](int pass) {
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_fsr3_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_fsr3_dsl[pass];
        VkDescriptorSet s = VK_NULL_HANDLE;
        return vkAllocateDescriptorSets(device, &ai, &s) == VK_SUCCESS ? s : VK_NULL_HANDLE;
    };

    fg_writer w;
    bool sets = true;

    for (int r = 0; r < 3; r++)
    {
        const VkImageView frame = g_backend->FrameView((uint64_t)r);
        if (!frame) { sets = false; continue; }
        for (int s = 0; s < 2; s++)
        {
            g_fsr3_set_luma[r][s] = alloc_set(FSR3_P_LUMA);
            if (!g_fsr3_set_luma[r][s]) { sets = false; continue; }
            w.begin(g_fsr3_set_luma[r][s]);
            w.image(CS, frame, g_fsr3_sampler);
            w.image(ST, g_fsr3_luma[s][0]);
            w.commit(device);
        }
    }

    for (int s = 0; s < 2; s++)
    {
        for (int l = 0; l < FSR3_LEVELS - 1; l++)
        {
            g_fsr3_set_down[s][l] = alloc_set(FSR3_P_DOWN);
            if (!g_fsr3_set_down[s][l]) { sets = false; continue; }
            w.begin(g_fsr3_set_down[s][l]);
            w.image(SI, g_fsr3_luma[s][l]);
            w.image(ST, g_fsr3_luma[s][l + 1]);
            w.commit(device);
        }
        g_fsr3_set_scd[s] = alloc_set(FSR3_P_SCD);
        if (!g_fsr3_set_scd[s]) { sets = false; continue; }
        w.begin(g_fsr3_set_scd[s]);
        w.image(SI, g_fsr3_luma[s][0]); /* 480x270 L0 luma */
        w.buffer(g_fsr3_prev_hist, hist_bytes);
        w.buffer(g_fsr3_scd, scd_bytes);
        w.commit(device);
    }

    g_fsr3_set_scd_fin = alloc_set(FSR3_P_SCD_FIN);
    if (!g_fsr3_set_scd_fin)
        sets = false;
    else
    {
        w.begin(g_fsr3_set_scd_fin);
        w.buffer(g_fsr3_scd, scd_bytes);
        w.commit(device);
    }

    for (int cur = 0; cur < 2; cur++)
    {
        const int prev = cur ^ 1;
        for (int dir = 0; dir < 2; dir++)
        {
            const int first = dir == 0 ? cur : prev;
            const int second = dir == 0 ? prev : cur;
            for (int l = 0; l < FSR3_LEVELS; l++)
            {
                g_fsr3_set_search[cur][dir][l] = alloc_set(FSR3_P_SEARCH);
                if (!g_fsr3_set_search[cur][dir][l]) { sets = false; continue; }
                w.begin(g_fsr3_set_search[cur][dir][l]);
                w.image(SI, g_fsr3_luma[first][l]);
                w.image(SI, g_fsr3_luma[second][l]);
                w.image(SI, l < FSR3_LEVELS - 1 ? g_fsr3_of_pred[l] : g_fsr3_of_filt[l]);
                w.image(ST, g_fsr3_of_raw[l]);
                w.buffer(g_fsr3_scd, scd_bytes);
                w.commit(device);
            }
            for (int l = 0; l < FSR3_LEVELS - 1; l++)
            {
                g_fsr3_set_scale[cur][dir][l] = alloc_set(FSR3_P_SCALE);
                if (!g_fsr3_set_scale[cur][dir][l]) { sets = false; continue; }
                w.begin(g_fsr3_set_scale[cur][dir][l]);
                w.image(SI, g_fsr3_luma[first][l + 1]);
                w.image(SI, g_fsr3_luma[second][l + 1]);
                w.image(SI, g_fsr3_of_filt[l + 1]);
                w.image(ST, g_fsr3_of_pred[l]);
                w.buffer(g_fsr3_scd, scd_bytes);
                w.commit(device);
            }
        }
        /* Fast Phase 2 scale sets (B->A only): read coarse of_raw directly, skipping coarse of_filter barriers */
        for (int l = 0; l < FSR3_LEVELS - 1; l++)
        {
            g_fsr3_set_scale_fast[cur][l] = alloc_set(FSR3_P_SCALE);
            if (!g_fsr3_set_scale_fast[cur][l]) { sets = false; continue; }
            w.begin(g_fsr3_set_scale_fast[cur][l]);
            w.image(SI, g_fsr3_luma[cur][l + 1]);
            w.image(SI, g_fsr3_luma[prev][l + 1]);
            w.image(SI, g_fsr3_of_raw[l + 1]);
            w.image(ST, g_fsr3_of_pred[l]);
            w.buffer(g_fsr3_scd, scd_bytes);
            w.commit(device);
        }
    }

    for (int dir = 0; dir < 2; dir++)
    {
        for (int l = 0; l < FSR3_LEVELS; l++)
        {
            g_fsr3_set_filter[dir][l] = alloc_set(FSR3_P_FILTER);
            if (!g_fsr3_set_filter[dir][l]) { sets = false; continue; }
            const VkImageView dst = l == 0 ? (dir == 0 ? g_fsr3_of_ba : g_fsr3_of_ab) : g_fsr3_of_filt[l];
            w.begin(g_fsr3_set_filter[dir][l]);
            w.image(SI, g_fsr3_of_raw[l]);
            w.image(ST, dst);
            w.commit(device);
        }
    }

    for (int r = 0; r < 3; r++)
        for (int g = 0; g < 2; g++)
            for (int target = 0; target < 2; target++)
            {
                const VkImageView a = g_backend->FrameView((uint64_t)((r + 2) % 3));
                const VkImageView b = g_backend->FrameView((uint64_t)r);
                const VkImageView out = g_backend->OutputView((uint32_t)g, (uint32_t)target);
                if (!a || !b || !out) { sets = false; continue; }
                g_fsr3_set_warp[r][g][target] = alloc_set(FSR3_P_WARP);
                if (!g_fsr3_set_warp[r][g][target]) { sets = false; continue; }
                w.begin(g_fsr3_set_warp[r][g][target]);
                w.image(CS, a, g_fsr3_sampler);
                w.image(CS, b, g_fsr3_sampler);
                w.image(CS, g_fsr3_of_ba, g_fsr3_sampler);
                w.image(CS, g_fsr3_of_ab, g_fsr3_sampler);
                w.buffer(g_fsr3_scd, scd_bytes);
                w.image(ST, out);
                w.commit(device);
            }

    /* Phase 2 FI descriptor sets (sharing mvfg's 2560x1440 MV/depth ring & pyramid) */
    bool fi_sets = fi_res && sets;
    if (fi_sets)
    {
        const size_t rn = (size_t)FG_RW * FG_RH;
        const VkDeviceSize snap_bytes = rn * 8u * 3u, keys_bytes = rn * 4u * 2u;

        g_fsr3_set_of_clear = alloc_set(FSR3_P_FI_OF_CLEAR);
        if (!g_fsr3_set_of_clear) fi_sets = false;
        else
        {
            w.begin(g_fsr3_set_of_clear);
            w.image(SI, g_fsr3_of_raw[0]);
            w.buffer(g_fsr3_of_keys, of_keys_bytes);
            w.image(ST, g_fsr3_of_ab);
            w.commit(device);
        }

        for (int cur = 0; cur < 2; cur++)
        {
            g_fsr3_set_of_scatter[cur] = alloc_set(FSR3_P_FI_OF_SCATTER);
            if (!g_fsr3_set_of_scatter[cur]) { fi_sets = false; continue; }
            w.begin(g_fsr3_set_of_scatter[cur]);
            w.image(SI, g_fsr3_of_raw[0]); /* reads L0 raw directly: fi_of_scatter runs AMD's 3x3 coherent filter! */
            w.image(SI, g_fsr3_luma[cur][0]);
            w.image(SI, g_fsr3_luma[cur ^ 1][0]);
            w.buffer(g_fsr3_of_keys, of_keys_bytes);
            w.image(ST, g_fsr3_of_pred[0]);
            w.commit(device);
        }

        g_fsr3_set_of_resolve = alloc_set(FSR3_P_FI_OF_RESOLVE);
        if (!g_fsr3_set_of_resolve) fi_sets = false;
        else
        {
            w.begin(g_fsr3_set_of_resolve);
            w.image(SI, g_fsr3_of_pred[0]);
            w.buffer(g_fsr3_of_keys, of_keys_bytes);
            w.image(ST, g_fsr3_of_ab);
            w.commit(device);
        }

        for (int r = 0; r < 3; r++)
            for (int g = 0; g < 2; g++)
                for (int target = 0; target < 2; target++)
                {
                    const VkImageView a = g_backend->FrameView((uint64_t)((r + 2) % 3));
                    const VkImageView b = g_backend->FrameView((uint64_t)r);
                    const VkImageView out = g_backend->OutputView((uint32_t)g, (uint32_t)target);
                    if (!a || !b || !out) { fi_sets = false; continue; }
                    g_fsr3_set_fi_resolve[r][g][target] = alloc_set(FSR3_P_FI_RESOLVE_HW);
                    if (!g_fsr3_set_fi_resolve[r][g][target]) { fi_sets = false; continue; }
                    w.begin(g_fsr3_set_fi_resolve[r][g][target]);
                    w.image(CS, a, g_fsr3_sampler);
                    w.image(CS, b, g_fsr3_sampler);
                    w.image(CS, g_fsr3_of_ab, g_fsr3_sampler);
                    w.image(SI, g_fg_lvl[g][0]);
                    w.buffer(g_fg_keys, keys_bytes);
                    w.buffer(g_fg_snap, snap_bytes);
                    w.buffer(g_fg_tags, 64u);
                    w.image(ST, out);
                    w.commit(device);
                }
    }

    g_fsr3_ready = sets;
    g_fsr3_fi_ready = fi_sets;
    flog(L, "fsr3: descriptor sets -> OF %s, FI %s; %s (/data/ps5-fg-fsr3 or menu Generator -> FSR3)\n",
         sets ? "ok" : "FAILED", fi_sets ? "ok" : "fallback-OF",
         fi_sets ? "READY (Phase 2 fast FI+OF)" : (sets ? "READY (Phase 1 OF-only)" : "not available"));
}

static void fsr3_poll(void)
{
    struct stat st;
    const bool noof = stat("/data/ps5-fg-fsr3-noof", &st) == 0;
    if (noof != g_fsr3_noof)
    {
        g_fsr3_noof = noof;
        flog("/data/ps5-worker.txt", "live: FSR3 Optical Flow passes %s (/data/ps5-fg-fsr3-noof)\n",
             noof ? "OFF (FI resolve only)" : "ON");
    }
    const bool want = g_fsr3_ready && stat("/data/ps5-fg-fsr3", &st) == 0;
    if (want == g_fsr3_on)
        return;
    g_fsr3_on = want;
    g_fsr3_switches++;
    g_fsr3_last_seq = ~0ull;
    if (!want && g_backend)
        g_backend->Reset();
    flog("/data/ps5-worker.txt", "live: FSR3 %s\n",
         want ? (g_fsr3_fi_ready
                     ? "ON (Phase 2: AMD FidelityFX FSR 3.1 Fast FI + Depth-Gated OF, HDR+SDR)"
                     : "ON (Phase 1: AMD FidelityFX Optical Flow v5, HDR+SDR)")
              : "off");
}

static void fsr3_dispatch(VkCommandBuffer cmd, int pass, VkDescriptorSet set, const fsr3_push &pc,
                          uint32_t gx, uint32_t gy, uint32_t gz)
{
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fsr3_pipe[pass]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fsr3_playout[pass], 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, g_fsr3_playout[pass], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, gx, gy, gz);
}

static bool fsr3_record(VkCommandBuffer cmd, uint64_t seq, uint32_t gens, uint32_t target)
{
    const uint64_t count = g_backend->Advance();
    const uint32_t r = (uint32_t)(count % 3ull);
    const uint32_t cur = (uint32_t)(count & 1ull);
    if (gens < 1u || gens > 2u)
        gens = 1u;

    const bool first = (g_fsr3_last_seq != seq - 1ull) || (count < 1ull);
    g_fsr3_last_seq = seq;
    g_fsr3_blocks++;

    if (g_fg_copy)
    {
        fsr3_push pc = {};
        pc.flags = (g_fg_hdr ? 1u : 0u) | 2u;
        pc.w = FSR3_OW;
        pc.h = FSR3_OH;
        pc.seq = (uint32_t)seq;
        for (uint32_t g = 0; g < gens; g++)
        {
            pc.t = gens == 2u ? (g == 0u ? 1.0f / 3.0f : 2.0f / 3.0f) : 0.5f;
            fsr3_dispatch(cmd, FSR3_P_WARP, g_fsr3_set_warp[r][g][target & 1u], pc,
                          (FSR3_OW + 7u) / 8u, (FSR3_OH + 7u) / 8u, 1u);
        }
        g_fsr3_gen_blocks++;
        return true;
    }

    uint32_t words[3][8];
    uint64_t in[22];
    const bool use_fi = g_fsr3_fi_ready && mv_snapshot(words, in);

    const bool sw_hdr = g_fg_hdr && !g_fsr3_hw_hdr; /* 0 when SDR or HW 2_10_10_10_UNORM! */
    fsr3_push pc = {};
    pc.num_levels = FSR3_LEVELS;
    pc.seq = (uint32_t)seq;
    pc.flags = (sw_hdr ? 1u : 0u) | (g_fg_hud_mask ? 4u : 0u) | (first ? 16u : 0u) |
               (g_fg_hud_extra ? 32u : 0u) | (g_fg_hud_always ? 64u : 0u) | (g_fg_hdr ? 128u : 0u);

    /* ==================== PHASE 2: FAST FULL FSR 3.1 (GAME MVs + DEPTH + 3-LEVEL 1-DIR OF) ==================== */
    if (use_fi)
    {
        ps5vk_ps5_set_raw_view(g_mv_views[0], words[0]);
        ps5vk_ps5_set_raw_view(g_mv_views[1], words[1]);

        fg_push fpc = {};
        fpc.seq = (uint32_t)seq;
        fpc.ntimes = gens;
        fpc.t0 = gens == 2u ? 1.0f / 3.0f : 0.5f;
        fpc.t1 = 2.0f / 3.0f;
        /* Pass 7 HUD detector reads the same ring images: tell it software HDR unpack only if HW 2_10_10_10 is off */
        fpc.hud_mask = (g_fg_hud_mask ? 1u : 0u) | (sw_hdr ? 2u : 0u) |
                       (g_fg_hud_extra ? 4u : 0u) | (g_fg_hud_always ? 16u : 0u);

        const uint64_t calls = g_mv_calls;
        const uint64_t new_calls = calls - g_fg_calls_seen;
        g_fg_calls_seen = calls;
        g_fg_call_hist[new_calls < 3 ? new_calls : 3]++;
        g_fg_zero_run = new_calls ? 0u : g_fg_zero_run + 1u;
        const bool stale = g_fg_stale_on && g_fg_zero_run >= FG_STALE_RUN;
        g_fg_stale_blocks += stale;
        const uint64_t cuts = g_mv_cuts;
        const bool cut = g_fg_cut_on && cuts != g_fg_cuts_seen && new_calls != 0;
        g_fg_cuts_seen = cuts;
        g_fg_cut_blocks += cut;
        fpc.stale = (stale ? 1u : 0u) | (cut ? 2u : 0u);
        if (stale || cut)
            pc.flags |= 8u;

        /* Snapshot frame seq+1's 2560x1440 MVs + reversed-Z depth into shared g_fg_snap ring */
        fg_dispatch(cmd, 0, g_fg_set_snap, fpc, FG_RW, FG_RH);
        g_fg_last_seq = seq;

        /* Skip OF & MV pyramid entirely on menus/cuts (instant passthrough -> zero wasted GPU time!) */
        const bool active = !first && !stale && !cut;
        const bool run_of = !g_fsr3_noof;
        if (!run_of)
            pc.flags |= 256u;

        /* Always build 480x270 luma pyramid unless stale menu or noof (so next frame after a cut has valid prev luma) */
        if (!stale && run_of)
        {
            pc.level = 0u;
            pc.w = g_fsr3_lw[0];
            pc.h = g_fsr3_lh[0];
            fsr3_dispatch(cmd, FSR3_P_LUMA, g_fsr3_set_luma[r][cur], pc,
                          (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u);
            for (int l = 0; l < FSR3_LEVELS - 1; l++)
            {
                pc.level = (uint32_t)(l + 1);
                pc.w = g_fsr3_lw[l + 1];
                pc.h = g_fsr3_lh[l + 1];
                fsr3_dispatch(cmd, FSR3_P_DOWN, g_fsr3_set_down[cur][l], pc,
                              (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u);
            }
        }

        if (active)
        {
            /* 1. Streamlined 3-level 1-dir Optical Flow (B->A: L2->L1->L0) */
            if (run_of)
            {
                pc.dir = 0u;
                for (int l = FSR3_LEVELS - 1; l >= 0; l--)
                {
                    pc.level = (uint32_t)l;
                    pc.w = g_fsr3_fw[l];
                    pc.h = g_fsr3_fh[l];
                    fsr3_dispatch(cmd, FSR3_P_SEARCH, g_fsr3_set_search[cur][0][l], pc, pc.w, pc.h, 1u);
                    if (l > 0)
                    {
                        pc.level = (uint32_t)(l - 1);
                        pc.w = g_fsr3_fw[l - 1];
                        pc.h = g_fsr3_fh[l - 1];
                        fsr3_dispatch(cmd, FSR3_P_SCALE, g_fsr3_set_scale_fast[cur][l - 1], pc,
                                      (pc.w + 3u) / 4u, (pc.h + 3u) / 4u, 1u);
                    }
                }
            }

            /* 2. Dilate + depth-atomic forward-project 2560x1440 game MVs + 9-level hole-fill pyramid */
            fg_dispatch(cmd, 1, g_fg_set_prep, fpc, FG_RW, FG_RH);
            fg_dispatch(cmd, 2, g_fg_set_scatter, fpc, FG_RW, FG_RH);
            fg_dispatch(cmd, 3, g_fg_set_scatter2, fpc, FG_RW, FG_RH);
            for (uint32_t h = 0; h < gens; h++)
            {
                for (int l = 0; l < FG_LEVELS; l++)
                    fg_dispatch(cmd, 4, g_fg_set_down[h][l], fpc, g_fg_lvl_w[l + 1], g_fg_lvl_h[l + 1]);
                for (int l = FG_LEVELS - 1; l >= 0; l--)
                    fg_dispatch(cmd, 5, g_fg_set_up[h][l], fpc, g_fg_lvl_w[l], g_fg_lvl_h[l]);
            }

            /* 3. Shared Pass 7 HUD box detection -> g_fg_tags[3] */
            if (fpc.hud_mask & 1u)
            {
                fpc.half_ = 0u;
                fg_dispatch(cmd, 7, g_fg_set_resolve[r][0][target & 1u], fpc, 1u, 1u);
                fpc.half_ = 1u;
                fg_dispatch(cmd, 7, g_fg_set_resolve[r][0][target & 1u], fpc, 1u, 1u);
            }
        }

        /* 4. Per generated frame: forward-projected OF vector field (60x34) + single-pass 4K FSR 3.1 resolve */
        const int res_pass = sw_hdr ? FSR3_P_FI_RESOLVE_SW : FSR3_P_FI_RESOLVE_HW;
        for (uint32_t g = 0; g < gens; g++)
        {
            pc.t = (g == 0u) ? fpc.t0 : fpc.t1;
            pc.dir = g;
            if (active && run_of)
            {
                pc.w = g_fsr3_fw[0];
                pc.h = g_fsr3_fh[0];
                const uint32_t of_gx = (pc.w + 7u) / 8u, of_gy = (pc.h + 7u) / 8u;
                fsr3_dispatch(cmd, FSR3_P_FI_OF_CLEAR, g_fsr3_set_of_clear, pc, of_gx, of_gy, 1u);
                fsr3_dispatch(cmd, FSR3_P_FI_OF_SCATTER, g_fsr3_set_of_scatter[cur], pc, of_gx, of_gy, 1u);
                fsr3_dispatch(cmd, FSR3_P_FI_OF_RESOLVE, g_fsr3_set_of_resolve, pc, of_gx, of_gy, 1u);
            }
            pc.w = FSR3_OW;
            pc.h = FSR3_OH;
            fsr3_dispatch(cmd, res_pass, g_fsr3_set_fi_resolve[r][g][target & 1u], pc,
                          (FSR3_OW + 7u) / 8u, (FSR3_OH + 7u) / 8u, 1u);
        }
        g_fsr3_gen_blocks++;
        return true;
    }

    /* ==================== PHASE 1 FALLBACK: RGB-ONLY BIDIRECTIONAL OPTICAL FLOW ==================== */
    pc.level = 0u;
    pc.w = g_fsr3_lw[0];
    pc.h = g_fsr3_lh[0];
    fsr3_dispatch(cmd, FSR3_P_LUMA, g_fsr3_set_luma[r][cur], pc,
                  (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u);
    for (int l = 0; l < FSR3_LEVELS - 1; l++)
    {
        pc.level = (uint32_t)(l + 1);
        pc.w = g_fsr3_lw[l + 1];
        pc.h = g_fsr3_lh[l + 1];
        fsr3_dispatch(cmd, FSR3_P_DOWN, g_fsr3_set_down[cur][l], pc,
                      (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u);
    }
    pc.level = 0u;
    pc.w = g_fsr3_lw[0];
    pc.h = g_fsr3_lh[0];
    fsr3_dispatch(cmd, FSR3_P_SCD, g_fsr3_set_scd[cur], pc, 3u, 3u, 1u);
    fsr3_dispatch(cmd, FSR3_P_SCD_FIN, g_fsr3_set_scd_fin, pc, 1u, 1u, 1u);

    if (!first)
    {
        for (int pass_dir = 0; pass_dir < 2; pass_dir++)
        {
            const uint32_t dir = (pass_dir == 0) ? 1u : 0u;
            pc.dir = dir;
            for (int l = FSR3_LEVELS - 1; l >= 0; l--)
            {
                pc.level = (uint32_t)l;
                pc.w = g_fsr3_fw[l];
                pc.h = g_fsr3_fh[l];
                fsr3_dispatch(cmd, FSR3_P_SEARCH, g_fsr3_set_search[cur][dir][l], pc, pc.w, pc.h, 1u);
                fsr3_dispatch(cmd, FSR3_P_FILTER, g_fsr3_set_filter[dir][l], pc,
                              (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u);
                if (l > 0)
                {
                    pc.level = (uint32_t)(l - 1);
                    pc.w = g_fsr3_fw[l - 1];
                    pc.h = g_fsr3_fh[l - 1];
                    fsr3_dispatch(cmd, FSR3_P_SCALE, g_fsr3_set_scale[cur][dir][l - 1], pc,
                                  (pc.w + 3u) / 4u, (pc.h + 3u) / 4u, 1u);
                }
            }
        }
    }

    pc.level = 0u;
    pc.dir = 0u;
    pc.w = FSR3_OW;
    pc.h = FSR3_OH;
    for (uint32_t g = 0; g < gens; g++)
    {
        pc.t = gens == 2u ? (g == 0u ? 1.0f / 3.0f : 2.0f / 3.0f) : 0.5f;
        fsr3_dispatch(cmd, FSR3_P_WARP, g_fsr3_set_warp[r][g][target & 1u], pc,
                      (FSR3_OW + 7u) / 8u, (FSR3_OH + 7u) / 8u, 1u);
    }
    g_fsr3_gen_blocks++;
    return true;
}
