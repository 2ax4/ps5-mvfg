/* fsr3.inc - AMD FidelityFX FSR 3.1 Frame Interpolation + Optical Flow v5 for PS5 (ps5vk).
 * Adapted from AMD FidelityFX SDK (MIT) to run inline inside the game's DCB alongside mvfg.inc and LSFG.
 * Included by loop_label_inline.inc after mvfg.inc (when G6_FSR3=1).
 *
 * Phase 2 (when mvfg/mvview is ready): Ultra-fast, barrier-batched FSR 3.1 Frame Interpolation fusing:
 *   - Hardware-tiled 1280x720 RGBA16F dual-depth (z_near, z_far) + exact nearest-occluder MV history ring
 *   - 4-level LDS Single-Pass Pyramid Downsampler + barrier-batched 1280x720 scatter/inpaint (58 -> 14 GPU barriers)
 *   - Streamlined 3-level 1-dir AMD Optical Flow v5 (480x270 -> 120x68, B->A) + dual-frame OpticalFlowVectorField
 *   - Single-pass 4K resolve with Frame A & Frame B dual-depth visibility, foliage/pole de-dilation, 2D HUD/horizon
 *     protection, silhouette-safe OF fusion, and hardware 2_10_10_10_UNORM HDR / 8-bit SDR.
 * Fallback (only when mvview hook is unavailable): Phase 1 standalone bidirectional Optical Flow (of_warp). */

#include "fsr3_spv.h"

#define FSR3_OW 3840u
#define FSR3_OH 2160u
#define FSR3_MW 1280u
#define FSR3_MH 720u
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
    FSR3_P_MV_PREP = 11,
    FSR3_P_MV_SKEYS = 12,
    FSR3_P_MV_SWRITE = 13,
    FSR3_P_MV_DOWN4 = 14,
    FSR3_P_FI_RESOLVE_HW = 15,
    FSR3_P_FI_RESOLVE_SW = 16,
    FSR3_P_MV_PREP_SNAP = 17, /* pass 11 reading MOTION's early snapshot (PSSR): fi_mv_prep.comp -DFROM_SNAP=1 */
    FSR3_PASSES = 18
};

struct fsr3_push
{
    uint32_t flags;      /* bit 0 = SW HDR, bit 1 = copy, bit 2 = hud_mask, bit 3 = cut/stale,
                            bit 4 = first_frame, bit 5 = hud_extra, bit 6 = hud_always, bit 7 = 10bit,
                            bit 8 = no_of, bit 9 = mv_prep_clear, bit 10 = is_cut */
    uint32_t level;
    uint32_t num_levels;
    uint32_t dir;        /* OF: 0 = B->A, 1 = A->B | MV/OF_FI: gens (1 or 2) | Resolve: gen index (0 or 1) */
    float t;
    uint32_t w;
    uint32_t h;
    uint32_t seq;
    uint32_t rw, rh; /* the render size (fi_mv_prep.comp): from the motion texture's descriptor */
};

static bool g_fsr3_ready = false;
static bool g_fsr3_fi_ready = false;
static bool g_fsr3_hw_hdr = false; /* true when lsfg_hdr.inc installed HW 2_10_10_10_UNORM descriptors for this block */
static volatile bool g_fsr3_on = false;
static volatile bool g_fsr3_noof = false;        /* live diagnostic /data/ps5-fg/switches/fsr3-noof: skip OF passes */
static volatile bool g_fsr3_allbarriers = false; /* live diagnostic /data/ps5-fg/switches/fsr3-allbarriers: barrier every dispatch */
static volatile bool g_fsr3_dbg = false;         /* live diagnostic /data/ps5-fg/switches/fsr3-dbg: fi_resolve tints each pixel by branch */
/* live A/B /data/ps5-fg/switches/fsr3-shadowmove (2026-12-03): fi_resolve bit 17 - where a screen-stationary shadow lies on
 * moving ground (the player's car's), the ground's texture is warped and the shadow kept at its screen place, in place
 * of holding the pixel at the real frame (the road behind and under the car at 30 fps). Compiled out of the
 * console's resolve (fi_resolve.comp FSR3_SHADOW_MOVE, #182 review): the switch changes nothing there; the PC replay
 * has it */
static volatile bool g_fsr3_shmove = false;
/* fi_resolve bit 18 (#182 fill_fix, 2026-12-03; ON by default since V0.10 TEST 3, owner 2026-12-05 - the car bumper
 * fix, as in hadobedo's base-ps5-test31; live opt-out /data/ps5-fg/switches/fsr3-nofillfix) - (1) holes (content only frame A
 * shows: off the screen or hidden in B) warped by A's own vectors, solved for the A pixel that lands here, in place of
 * the filled-in vector (seams at the screen edges, objects doubled across them); (2) a sample whose own motion is not
 * the motion used is another object's - thrown out (a second exhaust, a sign pasted on the background beside it).
 * Starts false so the first poll logs its state */
static volatile bool g_fsr3_fillfix = false;
/* TEST 5S, from Aznracer's PR #145 (fi_resolve.comp bits 27..30; his bits 24 / 25 moved): on by default, each turned off
 * live by its switch - fsr3-noshadowhold, fsr3-nocarrelight, fsr3-nocarroad, fsr3-nohudpanels. Start false so the first
 * poll logs their state. */
static volatile bool g_fsr3_shold = false, g_fsr3_crl = false, g_fsr3_croad = false, g_fsr3_hudp = false;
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
static VkImageView g_fsr3_of_ab = VK_NULL_HANDLE;         /* Phase 1: A->B flow | Phase 2: gen 0 forward-projected OF */
static VkImageView g_fsr3_of_ab1 = VK_NULL_HANDLE;        /* Phase 2: gen 1 forward-projected OF (allows parallel 4K resolves!) */
static VkImageView g_fsr3_dm[3] = {};                     /* Phase 2: 3-slot 1280x720 tiled RGBA16F (mv4K, near_near, near_far) */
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
static VkDescriptorSet g_fsr3_set_scale_fast[2][FSR3_LEVELS - 1] = {};
static VkDescriptorSet g_fsr3_set_warp[3][2][2] = {};

/* Phase 2 FI + Half-Res Tiled MV descriptor sets */
static VkDescriptorSet g_fsr3_set_of_clear = VK_NULL_HANDLE;
static VkDescriptorSet g_fsr3_set_of_scatter[2] = {};
static VkDescriptorSet g_fsr3_set_of_resolve = VK_NULL_HANDLE;
static VkDescriptorSet g_fsr3_set_mv_prep[3] = {};
/* with PSSR the game's motion + depth images are reused by PSSR and the frames after it long before this block runs:
 * pass 17 reads them from MOTION's early snapshot (mvfg.inc es_record, in the game's stream before PSSR) instead.
 * g_fsr3_snap_ok = its pipeline + sets exist; without them pass 11 reads the live images as before */
static VkDescriptorSet g_fsr3_set_mv_prep_snap[3] = {};
static bool g_fsr3_snap_ok = false;
static uint64_t g_fsr3_snap_blocks = 0, g_fsr3_live_blocks = 0;
static VkDescriptorSet g_fsr3_set_mv_skeys[3] = {};
static VkDescriptorSet g_fsr3_set_mv_swrite[3] = {};
/* UI motion's tile passes on this ring's vectors (mvfg.comp PASS 12, mvfg's layout): [s] reads dm[s] */
static VkDescriptorSet g_fsr3_set_uimo[3] = {};
static VkDescriptorSet g_fsr3_set_mv_down4[2][2] = {};    /* [gen 0..1][stage 0: l1->2..5, stage 1: l5->6..9] */
static VkDescriptorSet g_fsr3_set_fi_resolve[3][3][2][2] = {}; /* [frame r 0..2][dm_slot 0..2][gen 0..1][target 0..1] */
/* the same with the sharpened real frames in place of the ring's (post_rcas.inc, "sharpened once") */
static VkDescriptorSet g_fsr3_set_fi_resolve_post[3][3][2][2] = {};
static bool g_fsr3_post_sets = false; /* they exist */
static bool g_fsr3_post_pre = false;  /* this block's resolves read them */
/* lsfg_hdr.inc: with hardware 10-bit, the two pictures the resolve reads carry the 2_10_10_10 words in place of the
 * ring's (false: nothing installed - resolve in software) */
static bool fsr3_post_hw_views(uint32_t r, uint32_t gens, uint32_t target);
static inline VkDescriptorSet fsr3_fi_set(uint32_t r, uint32_t dms, uint32_t g, uint32_t t)
{
    return g_fsr3_post_pre ? g_fsr3_set_fi_resolve_post[r][dms][g][t] : g_fsr3_set_fi_resolve[r][dms][g][t];
}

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
    VkResult r = vmaCreateImage(allocator, &ici, &aci, &image, &alloc, nullptr);
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY)
    {
        aci.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        r = vmaCreateImage(allocator, &ici, &aci, &image, &alloc, nullptr);
    }
    if (r != VK_SUCCESS)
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
    VkDescriptorSetLayoutBinding b[10] = {};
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
        flog("/data/ps5-fg/logs/ps5-worker.txt", "fsr3: pipeline pass %d FAILED (rc %d)\n", pass, (int)rc);
    return rc == VK_SUCCESS;
}

static void fsr3_init(VkDevice device, VmaAllocator allocator)
{
    const char *const L = "/data/ps5-fg/logs/ps5-worker.txt";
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
    const VkDescriptorType t_of_clear[] = {SI, SB, ST, ST};
    const VkDescriptorType t_of_scatter[] = {SI, SI, SI, SB, ST};
    const VkDescriptorType t_of_resolve[] = {SI, SB, ST, ST};
    const VkDescriptorType t_mv_prep[] = {SI, SI, ST, ST, ST, SB, SB};
    const VkDescriptorType t_mv_prep_snap[] = {SB, SI, ST, ST, ST, SB, SB}; /* 0: MOTION's snapshot buffer; 1: unread */
    const VkDescriptorType t_mv_skeys[] = {SI, SB};
    const VkDescriptorType t_mv_swrite[] = {SI, SB, ST, ST};
    const VkDescriptorType t_mv_down4[] = {SI, ST, ST, ST, ST};
    const VkDescriptorType t_fi_resolve[] = {CS, CS, CS, SI, SI, SI, SB, ST, SB}; /* 8: the UI masks (mvfg.inc) */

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
        fsr3_pass(device, FSR3_P_FI_OF_CLEAR, t_of_clear, 4) &&
        fsr3_pass(device, FSR3_P_FI_OF_SCATTER, t_of_scatter, 5) &&
        fsr3_pass(device, FSR3_P_FI_OF_RESOLVE, t_of_resolve, 4) &&
        fsr3_pass(device, FSR3_P_MV_PREP, t_mv_prep, 7) &&
        fsr3_pass(device, FSR3_P_MV_SKEYS, t_mv_skeys, 2) &&
        fsr3_pass(device, FSR3_P_MV_SWRITE, t_mv_swrite, 4) &&
        fsr3_pass(device, FSR3_P_MV_DOWN4, t_mv_down4, 5) &&
        fsr3_pass(device, FSR3_P_FI_RESOLVE_HW, t_fi_resolve, 9);
    /* TEST 5S (PR #145): the SW HDR resolve (pass 16, the biggest shader) is built only when a block first needs it
     * (fsr3_record) - the console's shader compiler died on a bigger build of it once, and the HW path (pass 15) is
     * the one this game uses on the Pro */
    /* not part of ok_fi: without it FSR3 reads the live images, as before */
    g_fsr3_snap_ok = ok_fi && fsr3_pass(device, FSR3_P_MV_PREP_SNAP, t_mv_prep_snap, 7);
    flog(L, "fsr3: %d FSR 3.1 (OF + Fast Tiled FI HW/SW) pipelines -> OF %s, FI %s (%llu ms)\n",
         FSR3_PASSES, ok_of ? "ok" : "FAILED", ok_fi ? "ok" : "FAILED",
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
    g_fsr3_of_ab1 = fsr3_image(device, allocator, VK_FORMAT_R16G16_SFLOAT, g_fsr3_fw[0], g_fsr3_fh[0]);
    res = res && g_fsr3_of_ba && g_fsr3_of_ab && g_fsr3_of_ab1;

    const VkDeviceSize hist_bytes = 9u * 64u * sizeof(float);
    const VkDeviceSize scd_bytes = 64u;
    const VkDeviceSize of_keys_bytes = (VkDeviceSize)g_fsr3_fw[0] * g_fsr3_fh[0] * 4u * 2u;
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
        for (int s = 0; s < 3 && fi_res; s++)
        {
            g_fsr3_dm[s] = fsr3_image(device, allocator, VK_FORMAT_R16G16B16A16_SFLOAT, FSR3_MW, FSR3_MH);
            fi_res = g_fsr3_dm[s] != VK_NULL_HANDLE;
        }
    }

    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    res = res && vkCreateSampler(device, &sci, nullptr, &g_fsr3_sampler) == VK_SUCCESS;
    flog(L, "fsr3: resources (~24 MB total: 3x 720p tiled dual-depth + 270p OF) + sampler -> OF %s, FI %s\n",
         res ? "ok" : "FAILED", fi_res ? "ok" : "unavailable");
    if (!res)
        return;

    {
        /* + UI motion's 3 sets, + the 3 early-snapshot vector sets (1 SI, 2 SB, 3 ST each) */
        VkDescriptorPoolSize ps[4] = {{SI, 390}, {SB, 268}, {ST, 265}, {CS, 256}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 262;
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
        w.image(SI, g_fsr3_luma[s][0]);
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

    /* Phase 2 FI descriptor sets (sharing mvfg's g_fg_lvl[h][1..9], g_fg_keys, and g_fg_tags) */
    bool fi_sets = fi_res && sets;
    if (fi_sets)
    {
        const VkDeviceSize keys720_bytes = (VkDeviceSize)FSR3_MW * FSR3_MH * 4u * 2u;

        g_fsr3_set_of_clear = alloc_set(FSR3_P_FI_OF_CLEAR);
        if (!g_fsr3_set_of_clear) fi_sets = false;
        else
        {
            w.begin(g_fsr3_set_of_clear);
            w.image(SI, g_fsr3_of_raw[0]);
            w.buffer(g_fsr3_of_keys, of_keys_bytes);
            w.image(ST, g_fsr3_of_ab);
            w.image(ST, g_fsr3_of_ab1);
            w.commit(device);
        }

        for (int cur = 0; cur < 2; cur++)
        {
            g_fsr3_set_of_scatter[cur] = alloc_set(FSR3_P_FI_OF_SCATTER);
            if (!g_fsr3_set_of_scatter[cur]) { fi_sets = false; continue; }
            w.begin(g_fsr3_set_of_scatter[cur]);
            w.image(SI, g_fsr3_of_raw[0]);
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
            w.image(ST, g_fsr3_of_ab1);
            w.commit(device);
        }

        for (int s = 0; s < 3; s++)
        {
            g_fsr3_set_mv_prep[s] = alloc_set(FSR3_P_MV_PREP);
            g_fsr3_set_mv_skeys[s] = alloc_set(FSR3_P_MV_SKEYS);
            g_fsr3_set_mv_swrite[s] = alloc_set(FSR3_P_MV_SWRITE);
            if (!g_fsr3_set_mv_prep[s] || !g_fsr3_set_mv_skeys[s] || !g_fsr3_set_mv_swrite[s])
            {
                fi_sets = false;
                continue;
            }
            w.begin(g_fsr3_set_mv_prep[s]);
            w.image(SI, g_mv_views[0]);
            w.image(SI, g_mv_views[1]);
            w.image(ST, g_fsr3_dm[s]);
            w.image(ST, g_fg_lvl[0][1]);
            w.image(ST, g_fg_lvl[1][1]);
            w.buffer(g_fg_keys, keys720_bytes);
            w.buffer(g_fg_tags, FG_TAGS_BYTES);
            w.commit(device);

            if (g_fsr3_snap_ok && g_fg_snap)
            {
                g_fsr3_set_mv_prep_snap[s] = alloc_set(FSR3_P_MV_PREP_SNAP);
                if (g_fsr3_set_mv_prep_snap[s])
                {
                    w.begin(g_fsr3_set_mv_prep_snap[s]);
                    w.buffer(g_fg_snap, (VkDeviceSize)FG_RW * FG_RH * 8u * 3u); /* mvfg.inc: 3 slots of uvec2 */
                    w.image(SI, g_mv_views[1]);
                    w.image(ST, g_fsr3_dm[s]);
                    w.image(ST, g_fg_lvl[0][1]);
                    w.image(ST, g_fg_lvl[1][1]);
                    w.buffer(g_fg_keys, keys720_bytes);
                    w.buffer(g_fg_tags, FG_TAGS_BYTES);
                    w.commit(device);
                }
                else
                    g_fsr3_snap_ok = false;
            }
            else
                g_fsr3_snap_ok = false;

            w.begin(g_fsr3_set_mv_skeys[s]);
            w.image(SI, g_fsr3_dm[s]);
            w.buffer(g_fg_keys, keys720_bytes);
            w.commit(device);

            w.begin(g_fsr3_set_mv_swrite[s]);
            w.image(SI, g_fsr3_dm[s]);
            w.buffer(g_fg_keys, keys720_bytes);
            w.image(ST, g_fg_lvl[0][1]);
            w.image(ST, g_fg_lvl[1][1]);
            w.commit(device);

            /* UI motion (FSR3 does not need it: without it the UI is held, as before) */
            VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = g_fsr3_pool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &g_fg_dsl[13]; /* #163's 12 */
            g_fsr3_set_uimo[s] = VK_NULL_HANDLE;
            if (g_fg_dsl[13] && g_fg_masks && vkAllocateDescriptorSets(device, &ai, &g_fsr3_set_uimo[s]) == VK_SUCCESS)
            {
                w.begin(g_fsr3_set_uimo[s]);
                w.buffer(g_fg_masks, FG_MASK_BYTES);
                w.image(SI, g_fsr3_dm[s]);
                w.buffer(g_fg_tags, FG_TAGS_BYTES);
                w.commit(device);
            }
            else
                g_fsr3_set_uimo[s] = VK_NULL_HANDLE;
        }

        for (int h = 0; h < 2; h++)
        {
            g_fsr3_set_mv_down4[h][0] = alloc_set(FSR3_P_MV_DOWN4);
            g_fsr3_set_mv_down4[h][1] = alloc_set(FSR3_P_MV_DOWN4);
            if (!g_fsr3_set_mv_down4[h][0] || !g_fsr3_set_mv_down4[h][1])
            {
                fi_sets = false;
                continue;
            }
            w.begin(g_fsr3_set_mv_down4[h][0]);
            w.image(SI, g_fg_lvl[h][1]);
            w.image(ST, g_fg_lvl[h][2]);
            w.image(ST, g_fg_lvl[h][3]);
            w.image(ST, g_fg_lvl[h][4]);
            w.image(ST, g_fg_lvl[h][5]);
            w.commit(device);

            w.begin(g_fsr3_set_mv_down4[h][1]);
            w.image(SI, g_fg_lvl[h][5]);
            w.image(ST, g_fg_lvl[h][6]);
            w.image(ST, g_fg_lvl[h][7]);
            w.image(ST, g_fg_lvl[h][8]);
            w.image(ST, g_fg_lvl[h][9]);
            w.commit(device);
        }

        for (int r = 0; r < 3; r++)
            for (int dms = 0; dms < 3; dms++)
                for (int g = 0; g < 2; g++)
                    for (int target = 0; target < 2; target++)
                    {
                        const VkImageView a = g_backend->FrameView((uint64_t)((r + 2) % 3));
                        const VkImageView b = g_backend->FrameView((uint64_t)r);
                        const VkImageView out = g_backend->OutputView((uint32_t)g, (uint32_t)target);
                        const VkImageView ofv = (g == 0) ? g_fsr3_of_ab : g_fsr3_of_ab1;
                        if (!a || !b || !out) { fi_sets = false; continue; }
                        g_fsr3_set_fi_resolve[r][dms][g][target] = alloc_set(FSR3_P_FI_RESOLVE_HW);
                        if (!g_fsr3_set_fi_resolve[r][dms][g][target]) { fi_sets = false; continue; }
                        w.begin(g_fsr3_set_fi_resolve[r][dms][g][target]);
                        w.image(CS, a, g_fsr3_sampler);
                        w.image(CS, b, g_fsr3_sampler);
                        w.image(CS, ofv, g_fsr3_sampler);
                        w.image(SI, g_fg_lvl[g][1]);
                        w.image(SI, g_fsr3_dm[(dms + 2) % 3]);
                        w.image(SI, g_fsr3_dm[dms]);
                        w.buffer(g_fg_tags, FG_TAGS_BYTES); /* the UI masks' tags are 16.. */
                        w.image(ST, out);
                        w.buffer(g_fg_masks, FG_MASK_BYTES);
                        w.commit(device);
                    }
    }

    g_fsr3_ready = sets;
    g_fsr3_fi_ready = fi_sets;
    if (fi_sets)
        flog(L, "fsr3: UI motion sets -> %s\n",
             g_fsr3_set_uimo[0] && g_fsr3_set_uimo[1] && g_fsr3_set_uimo[2] ? "ok" : "FAILED (UI is held, not moved)");
    flog(L, "fsr3: descriptor sets -> OF %s, FI %s; %s (/data/ps5-fg/switches/fsr3 or menu Generator -> FSR3)\n",
         sets ? "ok" : "FAILED", fi_sets ? "ok" : "fallback-OF",
         fi_sets ? "READY (Phase 2 Fast Tiled FI+OF, barrier-batched)" : (sets ? "READY (Phase 1 OF-only)" : "not available"));
}

/* the resolve sets over the sharpening pass's three pictures (post_rcas.inc calls this once both exist) */
static bool fsr3_post_sets(VkDevice device, VkDescriptorPool pool, const VkImageView post_view[3])
{
    if (!g_fsr3_fi_ready || !g_backend)
        return false;
    const VkDescriptorType SI = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                           CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    fg_writer w;
    bool ok = true;
    for (int r = 0; r < 3; r++)
        for (int dms = 0; dms < 3; dms++)
            for (int g = 0; g < 2; g++)
                for (int target = 0; target < 2; target++)
                {
                    const VkImageView out = g_backend->OutputView((uint32_t)g, (uint32_t)target);
                    const VkImageView ofv = (g == 0) ? g_fsr3_of_ab : g_fsr3_of_ab1;
                    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    ai.descriptorPool = pool;
                    ai.descriptorSetCount = 1;
                    ai.pSetLayouts = &g_fsr3_dsl[FSR3_P_FI_RESOLVE_HW];
                    VkDescriptorSet set = VK_NULL_HANDLE;
                    if (!out || vkAllocateDescriptorSets(device, &ai, &set) != VK_SUCCESS || !set)
                    {
                        ok = false;
                        continue;
                    }
                    g_fsr3_set_fi_resolve_post[r][dms][g][target] = set;
                    w.begin(set);
                    w.image(CS, post_view[(r + 2) % 3], g_fsr3_sampler);
                    w.image(CS, post_view[r], g_fsr3_sampler);
                    w.image(CS, ofv, g_fsr3_sampler);
                    w.image(SI, g_fg_lvl[g][1]);
                    w.image(SI, g_fsr3_dm[(dms + 2) % 3]);
                    w.image(SI, g_fsr3_dm[dms]);
                    w.buffer(g_fg_tags, FG_TAGS_BYTES); /* the UI masks' tags are 16.. (was 64 bytes: out of range) */
                    w.image(ST, out);
                    w.buffer(g_fg_masks, FG_MASK_BYTES); /* binding 8, as the unsharpened sets (was left unwritten) */
                    w.commit(device);
                }
    g_fsr3_post_sets = ok;
    return ok;
}

/* FSR3 is built the first time it is selected, not at start-up (2026-12-01, the owner's Pro 13.00): its 17 pipelines
 * and ~24 MB were made for every player, MOTION and LSFG included, and its largest resolve took the game down inside
 * the shader compiler there. module_start only leaves the device and allocator here (fsr3_defer); fsr3_poll builds it
 * on the frame worker when /data/ps5-fg/switches/fsr3 first appears (frame generation pauses for those ~2 s), once a session.
 * Until it is ready - or when it could not be built - MOTION stays on (fsr3_active, mvfg_poll). */
static VkDevice g_fsr3_dev = VK_NULL_HANDLE;
static VmaAllocator g_fsr3_alloc = VK_NULL_HANDLE;
static bool g_fsr3_tried = false;
static void fsr3_defer(VkDevice device, VmaAllocator allocator)
{
    g_fsr3_dev = device;
    g_fsr3_alloc = allocator;
}
/* FSR3 selected and running (mvfg_poll: MOTION off only then) */
static bool fsr3_active(void)
{
    return g_fsr3_on && g_fsr3_ready;
}
static void fsr3_poll(void)
{
    const bool flag = sw_on("/data/ps5-fg/switches/fsr3");
    if (flag && !g_fsr3_tried && g_fsr3_dev != VK_NULL_HANDLE)
    {
        g_fsr3_tried = true;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "fsr3: selected - building it now (once a session; frame generation pauses "
                                     "meanwhile)\n");
        lsfg_heap_scope(1); /* the compiler's small blocks from our own arena, not the game's heap (heap.cpp) */
        fsr3_init(g_fsr3_dev, g_fsr3_alloc);
        lsfg_heap_scope(-1);
        if (!g_fsr3_ready)
            flog("/data/ps5-fg/logs/ps5-worker.txt", "fsr3: could not be built - MOTION stays on (see the fsr3: lines above)\n");
    }
    /* the diagnostic switches only while FSR3 can run: three stat() calls less per poll for everyone else */
    if (g_fsr3_ready && flag)
    {
        const bool noof = sw_on("/data/ps5-fg/switches/fsr3-noof");
        if (noof != g_fsr3_noof)
        {
            g_fsr3_noof = noof;
            g_fsr3_last_seq = ~0ull; /* the OF pyramid was not kept up while it was off: restart the history */
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: FSR3 Optical Flow passes %s (/data/ps5-fg/switches/fsr3-noof)\n",
                 noof ? "OFF (FI resolve only)" : "ON");
        }
        const bool allb = sw_on("/data/ps5-fg/switches/fsr3-allbarriers");
        if (allb != g_fsr3_allbarriers)
        {
            g_fsr3_allbarriers = allb;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: FSR3 barrier batching %s (/data/ps5-fg/switches/fsr3-allbarriers)\n",
                 allb ? "OFF (barrier after every dispatch)" : "ON (grouped dispatches)");
        }
        const bool dbg = sw_on("/data/ps5-fg/switches/fsr3-dbg");
        if (dbg != g_fsr3_dbg)
        {
            g_fsr3_dbg = dbg;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: FSR3 debug view %s (/data/ps5-fg/switches/fsr3-dbg)\n",
                 dbg ? "ON (generated pixels tinted by resolve branch)" : "off");
        }
        const bool fillfix = !sw_on("/data/ps5-fg/switches/fsr3-nofillfix");
        if (fillfix != g_fsr3_fillfix)
        {
            g_fsr3_fillfix = fillfix;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: FSR3 hole fill + motion check %s\n",
                 fillfix ? "ON (holes from A's own vectors, other objects' samples thrown out; /data/ps5-fg/switches/fsr3-nofillfix = off)"
                         : "OFF: the old fill (/data/ps5-fg/switches/fsr3-nofillfix)");
        }
        /* TEST 5S (PR #145): on unless switched off */
        static const struct { volatile bool *on; const char *sw, *what; } k5s[4] = {
            {&g_fsr3_shold, "/data/ps5-fg/switches/fsr3-noshadowhold", "shadow hold (MOTION's r17 / r18)"},
            {&g_fsr3_crl, "/data/ps5-fg/switches/fsr3-nocarrelight", "re-light around the car (in a car only)"},
            {&g_fsr3_croad, "/data/ps5-fg/switches/fsr3-nocarroad", "road behind the car + one-warp bands re-lit"},
            {&g_fsr3_hudp, "/data/ps5-fg/switches/fsr3-nohudpanels", "phone / stats panels, compass bar, subtitles"}};
        for (int i = 0; i < 4; ++i)
        {
            const bool on = !sw_on(k5s[i].sw);
            if (on != *k5s[i].on)
            {
                *k5s[i].on = on;
                flog("/data/ps5-fg/logs/ps5-worker.txt", "live: FSR3 %s %s (%s)\n", k5s[i].what, on ? "ON" : "OFF", k5s[i].sw);
            }
        }
        const bool shmove = sw_on("/data/ps5-fg/switches/fsr3-shadowmove");
        if (shmove != g_fsr3_shmove)
        {
            g_fsr3_shmove = shmove;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: FSR3 shadow on moving ground %s (/data/ps5-fg/switches/fsr3-shadowmove)\n",
                 shmove ? "on - but compiled out of this build (fi_resolve.comp FSR3_SHADOW_MOVE=0)" : "off");
        }
    }
    const bool want = g_fsr3_ready && flag;
    if (want == g_fsr3_on)
        return;
    g_fsr3_on = want;
    g_fsr3_switches++;
    g_fsr3_last_seq = ~0ull;
    if (!want && g_backend)
        g_backend->Reset();
    flog("/data/ps5-fg/logs/ps5-worker.txt", "live: FSR3 %s\n",
         want ? (g_fsr3_fi_ready
                     ? "ON (Phase 2: AMD FidelityFX FSR 3.1 Fast Tiled FI + OF, barrier-batched)"
                     : "ON (Phase 1: AMD FidelityFX Optical Flow v5, HDR+SDR)")
              : "off");
}

/* Dispatch helper with selective per-group barrier emission: independent dispatches write disjoint images/buffers
 * with CS_PARTIAL_FLUSH only, while the group's final dispatch emits the full EOP + GLV_INV|GL1_INV barrier. */
static void fsr3_dispatch_ex(VkCommandBuffer cmd, int pass, VkDescriptorSet set, const fsr3_push &pc,
                             uint32_t gx, uint32_t gy, uint32_t gz, bool barrier)
{
    const bool suppress = !barrier && !g_fsr3_allbarriers && g_vkdevice != VK_NULL_HANDLE && (g_driver_flags & 2u) == 0u;
    if (suppress)
        ps5vk_ps5_set_flags(g_vkdevice, g_driver_flags | 2u);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fsr3_pipe[pass]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fsr3_playout[pass], 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, g_fsr3_playout[pass], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, gx, gy, gz);
    if (suppress)
        ps5vk_ps5_set_flags(g_vkdevice, g_driver_flags);
}

static void fsr3_dispatch(VkCommandBuffer cmd, int pass, VkDescriptorSet set, const fsr3_push &pc,
                          uint32_t gx, uint32_t gy, uint32_t gz)
{
    fsr3_dispatch_ex(cmd, pass, set, pc, gx, gy, gz, true);
}

static void fsr3_fg_dispatch(VkCommandBuffer cmd, int pass, VkDescriptorSet set, const fg_push &pc,
                             uint32_t w, uint32_t h, bool barrier)
{
    const bool suppress = !barrier && !g_fsr3_allbarriers && g_vkdevice != VK_NULL_HANDLE && (g_driver_flags & 2u) == 0u;
    if (suppress)
        ps5vk_ps5_set_flags(g_vkdevice, g_driver_flags | 2u);
    fg_dispatch(cmd, pass, set, pc, w, h);
    if (suppress)
        ps5vk_ps5_set_flags(g_vkdevice, g_driver_flags);
}

/* the resolve's pass for this block. Sharpened once with hardware 10-bit (post_rcas.inc): every view the passes before
 * it read is the ring's, so only now, after them, do the two pictures it reads take the ring's 2_10_10_10 words
 * (lsfg_hdr.inc); if they cannot, nothing of ours is installed and it resolves in software (bit 0, pass 16). */
static int fsr3_post_res_pass(int res_pass, uint32_t r, uint32_t gens, uint32_t target, uint32_t *flags)
{
    if (!g_fsr3_post_pre || !g_fsr3_hw_hdr || fsr3_post_hw_views(r, gens, target))
        return res_pass;
    *flags |= 1u;
    return FSR3_P_FI_RESOLVE_SW;
}

static bool fsr3_record(VkCommandBuffer cmd, uint64_t seq, uint32_t gens, uint32_t target)
{
    /* an HDR switch changes how every frame is encoded: the history's frames are the other encoding */
    static bool s_hdr = false;
    if (g_fg_hdr != s_hdr)
    {
        s_hdr = g_fg_hdr;
        g_fsr3_last_seq = ~0ull;
    }
    const uint64_t count = g_backend->Advance();
    const uint32_t r = (uint32_t)(count % 3ull);
    const uint32_t cur = (uint32_t)(count & 1ull);
    if (gens < 1u || gens > 2u)
        gens = 1u;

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
            fsr3_dispatch_ex(cmd, FSR3_P_WARP, g_fsr3_set_warp[r][g][target & 1u], pc,
                             (FSR3_OW + 7u) / 8u, (FSR3_OH + 7u) / 8u, 1u, g + 1u == gens);
        }
        g_fsr3_blocks++;
        g_fsr3_gen_blocks++;
        return true;
    }

    const bool sw_hdr = g_fg_hdr && !g_fsr3_hw_hdr;

    /* ==================== PHASE 2: FAST TILED FSR 3.1 (720P DUAL-DEPTH MV + SPD + 1-DIR OF) ==================== */
    if (g_fsr3_fi_ready)
    {
        uint32_t words[3][8];
        uint64_t in[22];
        if (!mv_snapshot(words, in))
        {
            /* Upscaler has not run yet: present real frame cleanly with 0 dispatches (matches mvfg/LSFG pacing). */
            g_fsr3_last_seq = ~0ull;
            return false;
        }

        ps5vk_ps5_set_raw_view(g_mv_views[0], words[0]);
        ps5vk_ps5_set_raw_view(g_mv_views[1], words[1]);
        uint32_t rw = 0, rh = 0;
        if (!fg_render_size(words, &rw, &rh)) /* mvfg.inc: outside 256x144..2560x1440 -> real frames */
        {
            g_fsr3_last_seq = ~0ull;
            return false;
        }
        fg_bad_count(1, "fsr3");

        /* (review of #158) one primed block, as before: every dmPrev read in fi_resolve.comp checks the slot's frame tag
         * and falls back to B's depth when it is old, and a second primed block costs a generated frame per restart */
        const bool first = (g_fsr3_last_seq != seq - 1ull) || (count < 1ull);
        g_fsr3_last_seq = seq;
        g_fsr3_blocks++;

        /* a menu (no new motion lately) or a camera cut. The early timing's hook answers it for its frame instead and
         * does not run such a block at all (early.inc): here it is neither */
        bool stale = false, cut = false;
        if (!g_gen_early)
        {
            const uint64_t calls = g_mv_calls;
            const uint64_t new_calls = calls - g_fg_calls_seen;
            g_fg_calls_seen = calls;
            g_fg_call_hist[new_calls < 3 ? new_calls : 3]++;
            g_fg_zero_run = new_calls ? 0u : g_fg_zero_run + 1u;
            stale = g_fg_stale_on && g_fg_zero_run >= FG_STALE_RUN;
            g_fg_stale_blocks += stale;
            const uint64_t cuts = g_mv_cuts;
            cut = g_fg_cut_on && cuts != g_fg_cuts_seen && new_calls != 0;
            g_fg_cuts_seen = cuts;
            g_fg_cut_blocks += cut;
        }

        const bool active = !first && !stale && !cut;
        const bool run_of = !g_fsr3_noof;
        const float t0 = gens == 2u ? (1.0f / 3.0f) : 0.5f;
        const float t1 = 2.0f / 3.0f;

        fsr3_push pc = {};
        pc.rw = rw;
        pc.rh = rh;
        pc.num_levels = FSR3_LEVELS;
        pc.seq = (uint32_t)seq;
        pc.flags = (sw_hdr ? 1u : 0u) | (g_fg_hud_mask ? 4u : 0u) | (first ? 16u : 0u) |
                   (g_fg_hud_extra ? 32u : 0u) | (g_fg_hud_always ? 64u : 0u) | (g_fg_hdr ? 128u : 0u) |
                   (!run_of ? 256u : 0u) | (active ? 512u : 0u) | ((stale || cut) ? 8u : 0u) | (cut ? 1024u : 0u) |
                   (g_fsr3_dbg ? 2048u : 0u);
        /* the exact UI masks (mvfg.inc phase 2): bit 12 = use them (the shader still checks both slots' tags),
         * bit 13 = the debug tint. The mask pass and its self-check run only in an active block. */
        const bool uim = mvfg_uimask_can();
        if (uim && g_fg_uimask_on)
            pc.flags |= 4096u;
        if (uim && g_fg_uimask_debug)
            pc.flags |= 8192u;
        if (g_fsr3_shmove)
            pc.flags |= 131072u; /* bit 17: fi_resolve's shadow_move() */
        if (g_fsr3_fillfix)
            pc.flags |= 262144u; /* bit 18: fi_resolve's fill_fix() */
        if (g_fg_shadow_edge)
            pc.flags |= 2097152u; /* bit 21: fi_resolve's shadow_edge() (TEST 5H; mvfg.inc's noshadowedge switch) */
        if (g_fg_no_exitfix)
            pc.flags |= 4194304u; /* bit 22: no exit-band fix (TEST 5O; mvfg.inc's noexitfix switch) */
        if (g_fg_exit_debug)
            pc.flags |= 8388608u; /* bit 23: the exit band tinted (mvfg.inc's exitdebug switch) */
        if (g_fg_no_edgetol)
            pc.flags |= 16777216u; /* bit 24: no edge tolerance for B (TEST 5R; mvfg.inc's noedgetol switch) */
        if (g_fg_no_seamfeather)
            pc.flags |= 33554432u; /* bit 25: the exit band's seam not feathered / matched (TEST 5R; noseamfeather) */
        if (g_fg_no_bandgain)
            pc.flags |= 67108864u; /* bit 26: the exit band's brightness not matched (TEST 5R; nobandgain) */
        if (g_fsr3_shold)
            pc.flags |= 134217728u; /* bit 27: fi_resolve's shadow_hold() (TEST 5S, PR #145; fsr3-noshadowhold) */
        if (g_fsr3_crl)
            pc.flags |= 268435456u; /* bit 28: car_relight() (TEST 5S, PR #145; fsr3-nocarrelight) */
        if (g_fsr3_croad)
            pc.flags |= 536870912u; /* bit 29: car_road() (TEST 5S, PR #145; fsr3-nocarroad) */
        if (g_fsr3_hudp)
            pc.flags |= 1073741824u; /* bit 30: hud_panels() (TEST 5S, PR #145; fsr3-nohudpanels) */
        /* bit 20 (V0.10 TEST 5E): the early timing preps B in this block, before the resolves (every path below) - the
         * resolve takes B's tag as this block's instead of reading back the prep's store in the same block, which on the
         * Pro could still return the slot's old frame (TEST 5D: every generated frame a copy of B) */
        if (g_gen_early)
            pc.flags |= 1048576u;

        /* the slot MV_PREP fills: the live motion is frame seq+1's (late timing: the block runs after the game's next
         * frame) or frame seq's own (early timing), and the rest of the block reads dm[curr_slot] either way */
        const uint32_t curr_slot = (uint32_t)(seq % 3ull);
        const uint32_t next_slot = g_gen_early ? curr_slot : (uint32_t)((seq + 1ull) % 3ull);
        /* early timing: the game's UI layer holds frame seq's own UI, complete (the block starts after the frame's
         * label): its mask now, in every block, ahead of the check and the resolves that read it */
        if (uim && g_gen_early)
            mvfg_uimask_pass(cmd, seq - 1u); /* writes slot seq (mvfg.comp pass 11 takes pc.seq + 1) */
        const uint32_t mv_gx = (FSR3_MW + 7u) / 8u, mv_gy = (FSR3_MH + 7u) / 8u;

        /* frame seq+1's motion + depth (owner's Pro, PSSR on, 2026-12-04: FSR3 ghosted around the character and did not
         * feel like 120; TAA mode was fine). With PSSR the live images this block would read have long been reused by
         * PSSR and the frames after it, so pass 17 reads MOTION's early snapshot of frame seq+1 instead - copied in the
         * game's own stream before PSSR (mvfg.inc es_record), the same copy MOTION reads - at the size kept with it.
         * The Pro's TAA mode has an early snapshot too (es_fallback_insert, after the upscaler's apply), so FSR3 reads it
         * there as well. Without one for that frame (base PS5, a Pro with PSSR off and no TAA mode, /data/ps5-fg/switches/
         * noearlysnap) pass 11 reads the live images as before.
         * The early timing (#181): the block's motion is frame seq's own, and its snapshot is in slot seq - it asked for
         * seq + 1 there too, so FSR3 never read the snapshot and took the live vectors PSSR had reused (Pro, V0.10 TEST 3:
         * snapshot 0 of 2838 blocks, 33 % of the vectors too long; late timing: the snapshot again) */
        const uint64_t snap_frame = g_gen_early ? seq : seq + 1ull;
        const bool from_snap = g_fsr3_snap_ok && g_fsr3_set_mv_prep_snap[next_slot] != VK_NULL_HANDLE && es_early(seq) &&
                               g_fg_slot_seq[next_slot] == snap_frame && g_fg_slot_w[next_slot] != 0u &&
                               g_fg_slot_h[next_slot] != 0u;
        const int mv_pass = from_snap ? FSR3_P_MV_PREP_SNAP : FSR3_P_MV_PREP;
        const VkDescriptorSet mv_set = from_snap ? g_fsr3_set_mv_prep_snap[next_slot] : g_fsr3_set_mv_prep[next_slot];
        /* V0.10 TEST 5D (owner's PS5 capture, 2026-12-06: EARLY "spastic", LATE fluid): fi_mv_prep.comp works on frame
         * pc.seq + 1 - the snapshot slot it reads (pass 17), the frame tag and the vector-check counter it writes - as the
         * late timing needs. The early timing preps frame seq itself (next_slot = seq % 3, checked above), but the pass
         * was given pc.seq = seq: it read snapshot slot seq + 1, which in the early timing still holds frame seq - 2's
         * motion + depth (frame seq + 1's copy runs in its own stream, after this block). A steady pan looks right with
         * motion two frames old; any change of speed or direction made the generated frames carry on with the old
         * motion: 4 jerks a second while turning in the owner's capture, 0.2 in LATE's half. The pass now gets seq - 1
         * in the early timing, as mvfg_uimask_pass above does for the same reason. */
        const uint32_t mv_seq = (uint32_t)(g_gen_early ? seq - 1ull : seq);
        if (from_snap)
        {
            pc.rw = g_fg_slot_w[next_slot];
            pc.rh = g_fg_slot_h[next_slot];
            g_fsr3_snap_blocks++;
        }
        else
            g_fsr3_live_blocks++;
        static int said_src = -1, said_n = 0;
        if (said_src != (int)from_snap && said_n < 16)
        {
            said_src = (int)from_snap;
            said_n++;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "fsr3: frame %llu: motion + depth %s\n",
                 (unsigned long long)seq,
                 from_snap ? "from the early snapshot (the copy MOTION reads, made in the game's stream)"
                           : "from the game's live images (no early snapshot for this frame)");
        }

        /* First block after startup / generator switch / missed frame: prime dm[next_slot] + cur luma pyramid
         * and return false so only the real frame is presented (no stale frameA flash or extra VideoOut flips!). */
        if (first)
        {
            pc.dir = gens;
            pc.w = FSR3_MW;
            pc.h = FSR3_MH;
            pc.seq = mv_seq;
            fsr3_dispatch_ex(cmd, mv_pass, mv_set, pc, mv_gx, mv_gy, 1u, !run_of);
            pc.seq = (uint32_t)seq;
            if (run_of)
            {
                pc.level = 0u;
                pc.w = g_fsr3_lw[0];
                pc.h = g_fsr3_lh[0];
                fsr3_dispatch(cmd, FSR3_P_LUMA, g_fsr3_set_luma[r][cur], pc, (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u);
                for (int l = 0; l < FSR3_LEVELS - 1; l++)
                {
                    pc.level = (uint32_t)(l + 1);
                    pc.w = g_fsr3_lw[l + 1];
                    pc.h = g_fsr3_lh[l + 1];
                    fsr3_dispatch(cmd, FSR3_P_DOWN, g_fsr3_set_down[cur][l], pc, (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u);
                }
            }
            return false;
        }

        const int res_pass = sw_hdr ? FSR3_P_FI_RESOLVE_SW : FSR3_P_FI_RESOLVE_HW;
        /* TEST 5S (PR #145): pass 16 built the first time it is needed (fsr3_init); failed: no FSR3 frames this
         * session in the SW HDR mode, logged once */
        if (res_pass == FSR3_P_FI_RESOLVE_SW && g_fsr3_pipe[res_pass] == VK_NULL_HANDLE)
        {
            static bool tried = false;
            if (!tried)
            {
                tried = true;
                const VkDescriptorType CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, SI = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                       SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                const VkDescriptorType t_fi_resolve[] = {CS, CS, CS, SI, SI, SI, SB, ST, SB};
                flog("/data/ps5-fg/logs/ps5-worker.txt", "fsr3: SW HDR resolve (pass 16) needed - building it now\n");
                const bool ok = fsr3_pass(g_fsr3_dev, FSR3_P_FI_RESOLVE_SW, t_fi_resolve, 9);
                flog("/data/ps5-fg/logs/ps5-worker.txt", "fsr3: SW HDR resolve -> %s\n", ok ? "ok" : "FAILED");
            }
            if (g_fsr3_pipe[res_pass] == VK_NULL_HANDLE)
                return false;
        }

        /* Menu / pause (stale) or camera cut: fast passthrough (keeps 120 fps stats counter steady, zero MV/OF work) */
        if (!active)
        {
            const bool prime_luma = !stale && run_of;
            pc.dir = gens;
            pc.w = FSR3_MW;
            pc.h = FSR3_MH;
            pc.seq = mv_seq;
            fsr3_dispatch_ex(cmd, mv_pass, mv_set, pc, mv_gx, mv_gy, 1u, !prime_luma);
            pc.seq = (uint32_t)seq;
            if (prime_luma)
            {
                pc.level = 0u;
                pc.w = g_fsr3_lw[0];
                pc.h = g_fsr3_lh[0];
                fsr3_dispatch(cmd, FSR3_P_LUMA, g_fsr3_set_luma[r][cur], pc, (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u);
                for (int l = 0; l < FSR3_LEVELS - 1; l++)
                {
                    pc.level = (uint32_t)(l + 1);
                    pc.w = g_fsr3_lw[l + 1];
                    pc.h = g_fsr3_lh[l + 1];
                    fsr3_dispatch(cmd, FSR3_P_DOWN, g_fsr3_set_down[cur][l], pc, (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u);
                }
            }
            pc.w = FSR3_OW;
            pc.h = FSR3_OH;
            const int rp = fsr3_post_res_pass(res_pass, r, gens, target, &pc.flags);
            for (uint32_t g = 0; g < gens; g++)
            {
                pc.t = (g == 0u) ? t0 : t1;
                pc.dir = g;
                fsr3_dispatch_ex(cmd, rp, fsr3_fi_set((uint32_t)r, (uint32_t)curr_slot, g, target & 1u), pc,
                                 (FSR3_OW + 7u) / 8u, (FSR3_OH + 7u) / 8u, 1u, g + 1u == gens);
            }
            g_fsr3_gen_blocks++;
            return true;
        }

        fg_push fpc = {};
        fpc.seq = (uint32_t)seq;
        fpc.ntimes = gens;
        fpc.t0 = t0;
        fpc.t1 = t1;
        fpc.hud_mask = (g_fg_hud_mask ? 1u : 0u) | (sw_hdr ? 2u : 0u) |
                       (g_fg_hud_extra ? 4u : 0u) | (g_fg_hud_always ? 16u : 0u) |
                       (g_fg_hdr ? 2048u : 0u) | 32768u; /* bit 15: #153's HUD rules in pass 7 (mvfg.comp ARC_HUD) */
        const bool has_hud = (fpc.hud_mask & 1u) != 0u;
        const uint32_t of_gx = (g_fsr3_fw[0] + 7u) / 8u, of_gy = (g_fsr3_fh[0] + 7u) / 8u;

        /* Group 1: MV snapshot+clear (720p) + OF luma L0 (270p) + OF keys clear (60x34) + HUD Pass 7 half_ 0 */
        pc.dir = gens;
        pc.w = FSR3_MW;
        pc.h = FSR3_MH;
        pc.seq = mv_seq;
        fsr3_dispatch_ex(cmd, mv_pass, mv_set, pc, mv_gx, mv_gy, 1u, !run_of && !has_hud);
        pc.seq = (uint32_t)seq;
        if (run_of)
        {
            pc.level = 0u;
            pc.w = g_fsr3_lw[0];
            pc.h = g_fsr3_lh[0];
            fsr3_dispatch_ex(cmd, FSR3_P_LUMA, g_fsr3_set_luma[r][cur], pc, (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u, false);

            pc.dir = gens;
            pc.w = g_fsr3_fw[0];
            pc.h = g_fsr3_fh[0];
            fsr3_dispatch_ex(cmd, FSR3_P_FI_OF_CLEAR, g_fsr3_set_of_clear, pc, of_gx, of_gy, 1u, !has_hud);
        }
        if (has_hud)
        {
            fpc.half_ = 0u;
            fsr3_fg_dispatch(cmd, 7, g_fg_set_resolve[r][0][target & 1u], fpc, 1u, 1u, true);
        }

        /* Group 2: MV scatter atomic keys (720p) + OF luma L0->L1 + HUD Pass 7 half_ 1 */
        pc.dir = gens;
        pc.t = t0;
        pc.w = FSR3_MW;
        pc.h = FSR3_MH;
        fsr3_dispatch_ex(cmd, FSR3_P_MV_SKEYS, g_fsr3_set_mv_skeys[curr_slot], pc, mv_gx, mv_gy, 1u, !run_of && !has_hud);
        if (run_of)
        {
            pc.level = 1u;
            pc.w = g_fsr3_lw[1];
            pc.h = g_fsr3_lh[1];
            fsr3_dispatch_ex(cmd, FSR3_P_DOWN, g_fsr3_set_down[cur][0], pc, (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u, !has_hud);
        }
        if (has_hud)
        {
            fpc.half_ = 1u;
            fsr3_fg_dispatch(cmd, 7, g_fg_set_resolve[r][0][target & 1u], fpc, FG_HUD_GROUPS * 8u, 8u, true);
        }

        /* Group 3: MV scatter winners (720p) + OF luma L1->L2 */
        pc.dir = gens;
        pc.t = t0;
        pc.w = FSR3_MW;
        pc.h = FSR3_MH;
        fsr3_dispatch_ex(cmd, FSR3_P_MV_SWRITE, g_fsr3_set_mv_swrite[curr_slot], pc, mv_gx, mv_gy, 1u, !run_of);
        if (run_of)
        {
            pc.level = 2u;
            pc.w = g_fsr3_lw[2];
            pc.h = g_fsr3_lh[2];
            fsr3_dispatch_ex(cmd, FSR3_P_DOWN, g_fsr3_set_down[cur][1], pc, (pc.w + 7u) / 8u, (pc.h + 7u) / 8u, 1u, true);
        }

        /* Group 4: 4-level LDS SPD Down stage 0 (l1 -> l2..l5) + OF Search L2 */
        const uint32_t d4_gx0 = (g_fg_lvl_w[2] + 7u) / 8u, d4_gy0 = (g_fg_lvl_h[2] + 7u) / 8u;
        fsr3_dispatch_ex(cmd, FSR3_P_MV_DOWN4, g_fsr3_set_mv_down4[0][0], pc, d4_gx0, d4_gy0, 1u, gens == 1u && !run_of);
        if (gens > 1u)
            fsr3_dispatch_ex(cmd, FSR3_P_MV_DOWN4, g_fsr3_set_mv_down4[1][0], pc, d4_gx0, d4_gy0, 1u, !run_of);
        if (run_of)
        {
            pc.dir = 0u;
            pc.level = 2u;
            pc.w = g_fsr3_fw[2];
            pc.h = g_fsr3_fh[2];
            fsr3_dispatch_ex(cmd, FSR3_P_SEARCH, g_fsr3_set_search[cur][0][2], pc, pc.w, pc.h, 1u, true);
        }

        /* Group 5: 4-level LDS SPD Down stage 1 (l5 -> l6..l9) + OF Scale L2->L1 */
        const uint32_t d4_gx1 = (g_fg_lvl_w[6] + 7u) / 8u, d4_gy1 = (g_fg_lvl_h[6] + 7u) / 8u;
        fsr3_dispatch_ex(cmd, FSR3_P_MV_DOWN4, g_fsr3_set_mv_down4[0][1], pc, d4_gx1, d4_gy1, 1u, gens == 1u && !run_of);
        if (gens > 1u)
            fsr3_dispatch_ex(cmd, FSR3_P_MV_DOWN4, g_fsr3_set_mv_down4[1][1], pc, d4_gx1, d4_gy1, 1u, !run_of);
        if (run_of)
        {
            pc.dir = 0u;
            pc.level = 1u;
            pc.w = g_fsr3_fw[1];
            pc.h = g_fsr3_fh[1];
            fsr3_dispatch_ex(cmd, FSR3_P_SCALE, g_fsr3_set_scale_fast[cur][1], pc, (pc.w + 3u) / 4u, (pc.h + 3u) / 4u, 1u, true);
        }

        /* Groups 6..13: Pyramid Up (l = 8 -> 1 for h=0 & h=1) paired in lockstep with remaining 5 OF passes */
        for (int step = 0; step < 8; step++)
        {
            const int l = 8 - step;
            const bool has_of_step = run_of && (step < 5);
            fpc.rw = g_fg_lvl_w[l]; /* mvfg.comp pass 5: the level's size (FSR3 fills the whole 1280x720 level 1) */
            fpc.rh = g_fg_lvl_h[l];
            fsr3_fg_dispatch(cmd, 5, g_fg_set_up[0][l], fpc, g_fg_lvl_w[l], g_fg_lvl_h[l], gens == 1u && !has_of_step);
            if (gens > 1u)
                fsr3_fg_dispatch(cmd, 5, g_fg_set_up[1][l], fpc, g_fg_lvl_w[l], g_fg_lvl_h[l], !has_of_step);
            if (has_of_step)
            {
                if (step == 0)
                {
                    pc.dir = 0u;
                    pc.level = 1u;
                    pc.w = g_fsr3_fw[1];
                    pc.h = g_fsr3_fh[1];
                    fsr3_dispatch_ex(cmd, FSR3_P_SEARCH, g_fsr3_set_search[cur][0][1], pc, pc.w, pc.h, 1u, true);
                }
                else if (step == 1)
                {
                    pc.dir = 0u;
                    pc.level = 0u;
                    pc.w = g_fsr3_fw[0];
                    pc.h = g_fsr3_fh[0];
                    fsr3_dispatch_ex(cmd, FSR3_P_SCALE, g_fsr3_set_scale_fast[cur][0], pc, (pc.w + 3u) / 4u, (pc.h + 3u) / 4u, 1u, true);
                }
                else if (step == 2)
                {
                    pc.dir = 0u;
                    pc.level = 0u;
                    pc.w = g_fsr3_fw[0];
                    pc.h = g_fsr3_fh[0];
                    fsr3_dispatch_ex(cmd, FSR3_P_SEARCH, g_fsr3_set_search[cur][0][0], pc, pc.w, pc.h, 1u, true);
                }
                else if (step == 3)
                {
                    pc.dir = gens;
                    pc.t = t0;
                    pc.w = g_fsr3_fw[0];
                    pc.h = g_fsr3_fh[0];
                    fsr3_dispatch_ex(cmd, FSR3_P_FI_OF_SCATTER, g_fsr3_set_of_scatter[cur], pc, of_gx, of_gy, 1u, true);
                }
                else
                {
                    pc.dir = gens;
                    pc.t = t0;
                    pc.w = g_fsr3_fw[0];
                    pc.h = g_fsr3_fh[0];
                    fsr3_dispatch_ex(cmd, FSR3_P_FI_OF_RESOLVE, g_fsr3_set_of_resolve, pc, of_gx, of_gy, 1u, true);
                }
            }
        }

        /* UI motion (mvfg.comp PASS 12 on frame seq's vectors, dm[curr_slot]): with the exact masks on, UI that moves
         * with the world (prompts, markers over their objects) is moved, not held - fi_resolve bit 14 */
        if ((pc.flags & 4096u) && g_fg_uimo_on && g_fsr3_set_uimo[curr_slot])
        {
            mvfg_uimo_tiles(cmd, 13, g_fsr3_set_uimo[curr_slot], fpc); /* #163's 12 */
            pc.flags |= 16384u;
        }

        /* Group 14: Parallel 4K FSR 3.1 Resolve (g = 0 and g = 1 run back-to-back sharing hot L1/L2 caches!) */
        if (uim)
            mvfg_uimask_check(cmd, seq, g_fg_set_resolve[r][0][target & 1u], sw_hdr, g_fg_hdr);
        pc.w = FSR3_OW;
        pc.h = FSR3_OH;
        const int rp = fsr3_post_res_pass(res_pass, r, gens, target, &pc.flags);
        for (uint32_t g = 0; g < gens; g++)
        {
            pc.t = (g == 0u) ? t0 : t1;
            pc.dir = g;
            fsr3_dispatch_ex(cmd, rp, fsr3_fi_set((uint32_t)r, (uint32_t)curr_slot, g, target & 1u), pc,
                             (FSR3_OW + 7u) / 8u, (FSR3_OH + 7u) / 8u, 1u, g + 1u == gens);
        }
        if (uim && !g_gen_early)
            mvfg_uimask_pass(cmd, seq); /* last: the game's UI for frame seq+1 is complete by now (early timing: frame
                                         * seq's was taken at the block's start) */
        g_fsr3_gen_blocks++;
        return true;
    }

    /* ==================== PHASE 1 FALLBACK: RGB-ONLY BIDIRECTIONAL OPTICAL FLOW ==================== */
    const bool first = (g_fsr3_last_seq != seq - 1ull) || (count < 1ull);
    g_fsr3_last_seq = seq;
    g_fsr3_blocks++;

    fsr3_push pc = {};
    pc.num_levels = FSR3_LEVELS;
    pc.seq = (uint32_t)seq;
    pc.flags = (sw_hdr ? 1u : 0u) | (g_fg_hud_mask ? 4u : 0u) | (first ? 16u : 0u) |
               (g_fg_hud_extra ? 32u : 0u) | (g_fg_hud_always ? 64u : 0u) | (g_fg_hdr ? 128u : 0u);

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

    if (first)
        return false;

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

    pc.level = 0u;
    pc.dir = 0u;
    pc.w = FSR3_OW;
    pc.h = FSR3_OH;
    for (uint32_t g = 0; g < gens; g++)
    {
        pc.t = gens == 2u ? (g == 0u ? 1.0f / 3.0f : 2.0f / 3.0f) : 0.5f;
        fsr3_dispatch_ex(cmd, FSR3_P_WARP, g_fsr3_set_warp[r][g][target & 1u], pc,
                         (FSR3_OW + 7u) / 8u, (FSR3_OH + 7u) / 8u, 1u, g + 1u == gens);
    }
    g_fsr3_gen_blocks++;
    return true;
}
