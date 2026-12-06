/* mvcalib.inc - the game motion-vector CALIBRATION capture (MVFG-DESIGN.md phase 1, HANDOFF item 48; 2026-11-28,
 * AI-assisted). Included by mvview.inc (G6_MVVIEW=1).
 *
 * `mkdir /data/ps5-fg/switches/mv-calib` -> CAL_N consecutive frames, each with:
 *   - the game's motion vectors + depth at the render size (the motion texture's descriptor, at most 2560x1440;
 *     exact: half2 bits + float bits = 8 B/texel), copied by one dispatch in that frame's inline chain (mvcalib.comp)
 *     into its own slot;
 *   - the final 4K frame the present thread shows for it (the frame ring image, 64KB_R_X tiled RGBA8), memcpy'd;
 *   - the input floats of the frames around it (the flip ring: each flip's apply-hook count + its 0xb0 inputs).
 * The chain recorded for frame k runs at frame k+1's flip, so its snapshot is (expected to be) frame k+1's vectors -
 * the offline tool (native/tools/fetch_calib.py) tests both pairings. A sequence with a gap or a chain that did not
 * run starts over (up to CAL_TRIES). Then the writer thread saves the set to /data/ps5-fg/logs and the buffers
 * are kept (allocated on the first arm that finds room - a failed try frees what it got, the next arm tries again;
 * their CPU cache lines cleaned before the GPU's first write).
 *
 * 2026-12-03: the slots were sized for 1344x756 (the Pro tester's PSSR at 35 %) while mvcalib.comp wrote 2560-wide
 * rows - past the buffer's end - and the dispatch covered 1344x752 only. Now each slot holds a whole 2560x1440 and
 * each frame's own size (and whether its frame is 10-bit) goes in the index for fetch_calib.py. Up to 3 frames, not 5
 * (~63 MB each with 4K frames); where only 2 fit (a base PS5 with MOTION + FSR3 built), 2: their one pair still tests
 * both pairings (slot 0's vectors as frame 1's, slot 1's as its own). */

#define CAL_N 3   /* slots, at most */
#define CAL_MIN 2 /* fewer fit: as many as did, down to this */
#define CAL_TRIES 12
#define CAL_MAX_W 2560u
#define CAL_MAX_H 1440u
#define CAL_MV_BYTES ((size_t)CAL_MAX_W * CAL_MAX_H * 8u)
/* 2026-12-06 (car-edges): the recorder failed on 440ad29 ("buffer 1/1 (33423360 bytes) -> -2: no room", even with
 * sharpening off): each motion slot was sized for a 2560x1440 render (29.5 MB) while the render is 1280x720 or
 * 1344x756 (7.4 / 8.1 MB). The slots are now sized for the render size when they are allocated (~21 MB back per slot,
 * ~64 MB for three), and a frame whose motion texture is larger than that is not captured (logged; the buffers are
 * kept once allocated, so a resolution change needs a game restart to size them again). */
static size_t g_cal_mv_bytes = CAL_MV_BYTES;
static uint32_t g_cal_cap_w = CAL_MAX_W, g_cal_cap_h = CAL_MAX_H;
#define CAL_FLIPS 16

enum
{
    CAL_OFF = 0,
    CAL_ARMED = 1,
    CAL_RECORDED = 2,
    CAL_SAVING = 3
};
static volatile int g_cal_state = CAL_OFF;
static bool g_cal_flag_seen = false, g_cal_alloc_ok = false, g_cal_alloc_tried = false;
static VkDevice g_cal_device = VK_NULL_HANDLE;
static VmaAllocator g_cal_allocator = VK_NULL_HANDLE;
static VkPipeline g_cal_pipeline = VK_NULL_HANDLE;
static VkPipelineLayout g_cal_playout = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_cal_layout = VK_NULL_HANDLE;
static VkDescriptorSet g_cal_sets[CAL_N] = {};
static void *g_cal_mv[CAL_N] = {};
static void *g_cal_frame[CAL_N] = {};
static volatile uint32_t g_cal_count = 0;
static uint64_t g_cal_seq[CAL_N], g_cal_frame_seq[CAL_N];
static uint32_t g_cal_w[CAL_N], g_cal_h[CAL_N]; /* each slot's render size (its motion texture's descriptor) */
static bool g_cal_hdr[CAL_N];                   /* its frame's buffers are 10-bit (2:10:10:10 PQ words) */
static VkBuffer g_cal_buf[CAL_N][2] = {};
static VmaAllocation g_cal_mem[CAL_N][2] = {};
static uint32_t g_cal_words[CAL_N][2][8];
static volatile bool g_cal_have[CAL_N], g_cal_ran[CAL_N];
static uint32_t g_cal_n = CAL_N; /* the slots cal_alloc found room for */
static uint64_t g_cal_attempts = 0;
/* 2026-12-03, the replay capture (/data/ps5-fg/switches/replay, native/tools/replay): each slot's frame is the one its vectors
 * belong to (seq + 1, the H1 pairing measured on 2026-12-03), so slots 0 and 1 are a complete A/B pair - motion and
 * depth of both and both final frames - for running the FSR3 shaders on the PC. 0 = the calibration's own alignment. */
static uint32_t g_cal_shift = 0;
#define UIMO_N 3                                 /* uimocap.inc (its sets come from this pool) */
static VkDescriptorSet g_uimo_sets[UIMO_N] = {};

/* every published frame: its number, the apply hook's call count then, and that frame's inputs (the flip hook) */
struct cal_flip
{
    uint64_t n, calls, tsc;
    uint64_t in[22];
};
static cal_flip g_cal_flips[CAL_FLIPS];
static cal_flip g_cal_fl[CAL_N][2]; /* per slot: the flips of frame seq and seq+1 */

/* the flip hook (the game's render thread), every frame, just before frame n is published */
static void mvview_on_flip(uint64_t n)
{
    cal_flip &f = g_cal_flips[n % CAL_FLIPS];
    uint32_t words[3][8];
    f.n = 0;
    if (!mv_snapshot(words, f.in))
        memset(f.in, 0, sizeof(f.in));
    f.calls = g_mv_calls;
    f.tsc = tsc();
    __atomic_store_n(&f.n, n, __ATOMIC_RELEASE);
}

/* the pipeline and sets, at module start (cheap); the buffers come with the first arm */
static void cal_init(VkDevice device, VmaAllocator allocator)
{
    const char *const L = "/data/ps5-fg/logs/ps5-worker.txt";
    g_cal_device = device;
    g_cal_allocator = allocator;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = g_mvcalib_spv_words * 4;
    smi.pCode = g_mvcalib_spv;
    VkShaderModule module = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(device, &smi, nullptr, &module);
    VkDescriptorSetLayoutBinding b[5] = {}; /* motion, depth, out; the UI layer, its copy (uimocap.inc) */
    for (uint32_t i = 0; i < 5; i++)
    {
        b[i].binding = i;
        b[i].descriptorType = i == 2 || i == 4 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = 5;
    lci.pBindings = b;
    if (r == VK_SUCCESS)
        r = vkCreateDescriptorSetLayout(device, &lci, nullptr, &g_cal_layout);
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &g_cal_layout;
    const VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 12}; /* mode (0 calibration, 1 UI motion), w, h */
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &pcr;
    if (r == VK_SUCCESS)
        r = vkCreatePipelineLayout(device, &pci, nullptr, &g_cal_playout);
    if (r == VK_SUCCESS)
    {
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = g_cal_playout;
        r = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &g_cal_pipeline);
    }
    if (r == VK_SUCCESS)
    {
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3 * (CAL_N + UIMO_N)},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * (CAL_N + UIMO_N)}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = CAL_N + UIMO_N;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = ps;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        r = vkCreateDescriptorPool(device, &ci, nullptr, &pool);
        VkDescriptorSetLayout layouts[CAL_N];
        for (int i = 0; i < CAL_N; i++)
            layouts[i] = g_cal_layout;
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool;
        ai.descriptorSetCount = CAL_N;
        ai.pSetLayouts = layouts;
        if (r == VK_SUCCESS)
            r = vkAllocateDescriptorSets(device, &ai, g_cal_sets);
        ai.descriptorSetCount = UIMO_N; /* the UI-motion capture's (uimocap.inc) */
        if (r == VK_SUCCESS)
            r = vkAllocateDescriptorSets(device, &ai, g_uimo_sets);
    }
    if (r != VK_SUCCESS)
        g_cal_pipeline = VK_NULL_HANDLE;
    flog(L, "mvcalib: pipeline + %d sets -> %d (mkdir /data/ps5-fg/switches/mv-calib for %d consecutive frames)\n", CAL_N, (int)r,
         CAL_N);
}

/* everything cal_alloc got, back (a try that did not find room for all of it keeps nothing) */
static void cal_free(void)
{
    for (int i = 0; i < CAL_N; i++)
        for (int kind = 0; kind < 2; kind++)
            if (g_cal_buf[i][kind] != VK_NULL_HANDLE)
            {
                vmaDestroyBuffer(g_cal_allocator, g_cal_buf[i][kind], g_cal_mem[i][kind]);
                g_cal_buf[i][kind] = VK_NULL_HANDLE;
                g_cal_mem[i][kind] = VK_NULL_HANDLE;
            }
    for (int i = 0; i < CAL_N; i++)
        g_cal_mv[i] = g_cal_frame[i] = nullptr;
}

/* the frame capture's own staging (loop_label_inline.inc, /data/ps5-fg/switches/capture): real j-1, the block's generated
 * frames, real j - 3 images at 30 -> 60 (one generated), 4 with two. 2026-12-03: it used the calibration's frame
 * slots [0..3]; with those cut to 3 (2 where only 2 fit) slot 3 was past the array. Its own buffers now, frames only
 * (no motion slots): 3 x 33 MB, a 4th if there is room. Allocated on the first arm that finds room for 3. */
#define CAP_IMGS 4
static void *g_cap_img[CAP_IMGS] = {};
static VkBuffer g_cap_buf[CAP_IMGS] = {};
static VmaAllocation g_cap_mem[CAP_IMGS] = {};
static int g_cap_n = 0; /* images allocated (0 = none yet) */
static bool cap_alloc(void)
{
    if (g_cap_n >= 3)
        return true;
    if (g_cal_allocator == VK_NULL_HANDLE)
        return false;
    const char *const L = "/data/ps5-fg/logs/ps5-worker.txt";
    int n = 0;
    for (; n < CAP_IMGS; n++)
    {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = (VkDeviceSize)g_buf_bytes;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info = {};
        const VkResult r = vmaCreateBuffer(g_cal_allocator, &bci, &aci, &g_cap_buf[n], &g_cap_mem[n], &info);
        if (r != VK_SUCCESS || !info.pMappedData)
        {
            if (r == VK_SUCCESS)
                vmaDestroyBuffer(g_cal_allocator, g_cap_buf[n], g_cap_mem[n]);
            g_cap_buf[n] = VK_NULL_HANDLE;
            g_cap_mem[n] = VK_NULL_HANDLE;
            break;
        }
        g_cap_img[n] = info.pMappedData;
    }
    if (n < 3)
    {
        for (int i = 0; i < n; i++)
        {
            vmaDestroyBuffer(g_cal_allocator, g_cap_buf[i], g_cap_mem[i]);
            g_cap_buf[i] = VK_NULL_HANDLE;
            g_cap_mem[i] = VK_NULL_HANDLE;
            g_cap_img[i] = nullptr;
        }
        flog(L, "live: capture staging: room for %d images, 3 needed - freed (sharpening OFF before launch frees ~96 MiB)\n", n);
        return false;
    }
    g_cap_n = n;
    flog(L, "live: capture staging: %d images of %llu bytes (%s)\n", n, (unsigned long long)g_buf_bytes,
         n >= 4 ? "one or two generated frames" : "room for one generated frame: a 40 -> 120 set keeps the first of its two");
    return true;
}

/* the buffers: CAL_N motion/depth slots (GPU-written) + CAL_N final-frame slots (CPU-written), from the pool */
static bool cal_alloc(void)
{
    if (g_cal_allocator == VK_NULL_HANDLE || g_cal_device == VK_NULL_HANDLE) /* before cal_init: nothing to allocate with */
        return false;
    const char *const L = "/data/ps5-fg/logs/ps5-worker.txt";
    g_cal_alloc_tried = true;
    g_cal_n = CAL_N;
    {
        /* the slots' size: this render's (CAL_MAX_W x CAL_MAX_H when it is not known yet) */
        uint32_t words[3][8], w = 0, h = 0;
        uint64_t in[22];
        g_cal_cap_w = CAL_MAX_W, g_cal_cap_h = CAL_MAX_H;
        if (mv_snapshot(words, in))
        {
            mv_desc_size(words[0][1], words[0][2], &w, &h);
            if (w >= 64u && h >= 64u && w <= CAL_MAX_W && h <= CAL_MAX_H)
                g_cal_cap_w = w, g_cal_cap_h = h;
        }
        g_cal_mv_bytes = (size_t)g_cal_cap_w * g_cal_cap_h * 8u;
    }
    const uint64_t t0 = tsc();
    for (int i = 0; i < (int)g_cal_n; i++)
    {
        for (int kind = 0; kind < 2; kind++)
        {
            VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = kind == 0 ? (VkDeviceSize)g_cal_mv_bytes : (VkDeviceSize)g_buf_bytes;
            bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            VmaAllocationCreateInfo aci = {};
            aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
            aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VkBuffer buffer = VK_NULL_HANDLE;
            VmaAllocation alloc = VK_NULL_HANDLE;
            VmaAllocationInfo info = {};
            const VkResult r = vmaCreateBuffer(g_cal_allocator, &bci, &aci, &buffer, &alloc, &info);
            if (r == VK_SUCCESS)
            {
                g_cal_buf[i][kind] = buffer;
                g_cal_mem[i][kind] = alloc;
            }
            if (r != VK_SUCCESS || !info.pMappedData)
            {
                if (i >= CAL_MIN)
                {
                    /* the slots before this one are whole: keep them (two frames test both pairings) */
                    for (int k = 0; k < 2; k++)
                        if (g_cal_buf[i][k] != VK_NULL_HANDLE)
                        {
                            vmaDestroyBuffer(g_cal_allocator, g_cal_buf[i][k], g_cal_mem[i][k]);
                            g_cal_buf[i][k] = VK_NULL_HANDLE;
                            g_cal_mem[i][k] = VK_NULL_HANDLE;
                        }
                    g_cal_mv[i] = g_cal_frame[i] = nullptr;
                    g_cal_n = (uint32_t)i;
                    flog(L, "mvcalib: buffer %d/%d (%llu bytes) -> %d: room for %d frames, not %d - capturing %d\n", i,
                         kind, (unsigned long long)bci.size, (int)r, i, CAL_N, i);
                    break;
                }
                flog(L, "mvcalib: buffer %d/%d (%llu bytes) -> %d: no room - all freed, mkdir again to retry (sharpening "
                        "OFF before launch frees ~96 MiB)\n",
                     i, kind, (unsigned long long)bci.size, (int)r);
                cal_free();
                return false;
            }
            if (kind == 0)
            {
                g_cal_mv[i] = info.pMappedData;
                /* phase 0's rule: clean the CPU's lines before the GPU's first write */
                ps5vk_flush_cpu_cache(g_cal_mv[i], g_cal_mv_bytes);
                VkDescriptorImageInfo ii[2] = {};
                VkWriteDescriptorSet w[3] = {};
                for (int k = 0; k < 2; k++)
                {
                    ii[k].imageView = g_mv_views[k]; /* motion, depth: the dummy views the raw words go on */
                    ii[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                    w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    w[k].dstSet = g_cal_sets[i];
                    w[k].dstBinding = (uint32_t)k;
                    w[k].descriptorCount = 1;
                    w[k].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                    w[k].pImageInfo = &ii[k];
                }
                VkDescriptorBufferInfo dbi = {buffer, 0, (VkDeviceSize)g_cal_mv_bytes};
                w[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                w[2].dstSet = g_cal_sets[i];
                w[2].dstBinding = 2;
                w[2].descriptorCount = 1;
                w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                w[2].pBufferInfo = &dbi;
                /* bindings 3 and 4 are the UI-motion capture's (mode 1): valid stand-ins here, never read */
                VkDescriptorImageInfo ui_ii = {VK_NULL_HANDLE, g_mv_views[2], VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet w2[2] = {w[0], w[2]};
                w2[0].dstBinding = 3;
                w2[0].pImageInfo = &ui_ii;
                w2[1].dstBinding = 4;
                vkUpdateDescriptorSets(g_cal_device, 3, w, 0, nullptr);
                vkUpdateDescriptorSets(g_cal_device, 2, w2, 0, nullptr);
            }
            else
                g_cal_frame[i] = info.pMappedData;
        }
    }
    flog(L, "mvcalib: %u x (%zu (%ux%u) + %llu) bytes allocated in %llu ms\n", g_cal_n, g_cal_mv_bytes, g_cal_cap_w, g_cal_cap_h,
         (unsigned long long)g_buf_bytes, (unsigned long long)(TSC_NS(t0, tsc()) / 1000000ull));
    return true;
}

static void cal_reset_sequence(void)
{
    for (int i = 0; i < CAL_N; i++)
    {
        g_cal_have[i] = false;
        g_cal_ran[i] = false;
        g_cal_frame_seq[i] = 0;
    }
    __atomic_store_n(&g_cal_count, 0u, __ATOMIC_RELEASE);
}

/* with the live switches (the worker thread) */
static void cal_poll(void)
{
    const bool want_cal = sw_on("/data/ps5-fg/switches/mv-calib"), want_rep = sw_on("/data/ps5-fg/switches/replay");
    const bool want = want_cal || want_rep;
    if (want && !g_cal_flag_seen && g_mv_ready && g_cal_pipeline &&
        __atomic_load_n(&g_cal_state, __ATOMIC_ACQUIRE) == CAL_OFF)
    {
        if (!g_cal_alloc_ok)
            g_cal_alloc_ok = cal_alloc();
        if (g_cal_alloc_ok)
        {
            int fd = open("/data/ps5-fg/captures/ps5-cal-index.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
            if (fd >= 0)
                close(fd);
            g_cal_attempts = 0;
            g_cal_shift = want_rep ? 1u : 0u;
            cal_reset_sequence();
            __atomic_store_n(&g_cal_state, CAL_ARMED, __ATOMIC_RELEASE);
            flog("/data/ps5-fg/logs/ps5-worker.txt", "mvcalib: armed (%u consecutive frames%s)\n", g_cal_n,
                 g_cal_shift ? ", replay: each slot's frame = seq + 1" : "");
        }
    }
    g_cal_flag_seen = want;
}

/* the worker, in place of mvview_record while armed: this frame's full-resolution snapshot into the next slot */
static void cal_record(VkCommandBuffer cmd, uint64_t seq)
{
    uint32_t c = __atomic_load_n(&g_cal_count, __ATOMIC_ACQUIRE);
    if (c >= g_cal_n)
        return;
    if (c > 0 && seq != g_cal_seq[c - 1] + 1)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "mvcalib: sequence broken at seq %llu (slot %u had %llu) - starting over\n",
             (unsigned long long)seq, c - 1, (unsigned long long)g_cal_seq[c - 1]);
        cal_reset_sequence();
        c = 0;
    }
    uint32_t words[3][8];
    uint64_t in[22];
    if (!mv_snapshot(words, in))
        return;
    uint32_t w = 0, h = 0;
    mv_desc_size(words[0][1], words[0][2], &w, &h);
    if (w > CAL_MAX_W || h > CAL_MAX_H || w < 64u || h < 64u || (size_t)w * h * 8u > g_cal_mv_bytes)
    {
        static uint32_t said_w = 0, said_h = 0;
        if (w != said_w || h != said_h)
            flog("/data/ps5-fg/logs/ps5-worker.txt", "mvcalib: motion texture %ux%u is outside 64x64 .. %ux%u (the slots: "
                 "%ux%u) - not captured\n", w, h, CAL_MAX_W, CAL_MAX_H, g_cal_cap_w, g_cal_cap_h);
        said_w = w;
        said_h = h;
        return;
    }
    ps5vk_ps5_set_raw_view(g_mv_views[0], words[0]);
    ps5vk_ps5_set_raw_view(g_mv_views[1], words[1]);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_cal_pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_cal_playout, 0, 1, &g_cal_sets[c], 0, nullptr);
    const uint32_t pcv[3] = {0u, w, h}; /* mode 0, the size */
    vkCmdPushConstants(cmd, g_cal_playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcv), pcv);
    vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, 1);
    g_cal_seq[c] = seq;
    g_cal_w[c] = w;
    g_cal_h[c] = h;
    memcpy(g_cal_words[c][0], words[0], sizeof(words[0]));
    memcpy(g_cal_words[c][1], words[1], sizeof(words[1]));
    g_cal_have[c] = false;
    g_cal_ran[c] = false;
    __atomic_store_n(&g_cal_count, c + 1, __ATOMIC_RELEASE);
    if (c + 1 == g_cal_n)
        __atomic_store_n(&g_cal_state, CAL_RECORDED, __ATOMIC_RELEASE);
}

/* the present thread, BEFORE frame seq goes on screen (item 48: copied after it, the last frame of the set matched
 * nothing - the worker may refill a ring image as soon as its frame has been presented): its final frame into its
 * slot; after the last, judge the set */
/* a calibration capture is under way: cal_after_present will copy ring images on the CPU */
static bool cal_armed(void)
{
    const int st = __atomic_load_n(&g_cal_state, __ATOMIC_ACQUIRE);
    return st == CAL_ARMED || st == CAL_RECORDED;
}

static void cal_after_present(uint64_t seq, bool ran, const void *frame, bool hdr)
{
    const int st = __atomic_load_n(&g_cal_state, __ATOMIC_ACQUIRE);
    if (st != CAL_ARMED && st != CAL_RECORDED)
        return;
    const uint32_t c = __atomic_load_n(&g_cal_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < c; i++)
    {
        if (g_cal_seq[i] + g_cal_shift != seq)
            continue;
        if (frame)
            memcpy(g_cal_frame[i], frame, (size_t)g_buf_bytes);
        for (int k = 0; k < 2; k++)
        {
            const cal_flip &f = g_cal_flips[(seq + (uint64_t)k) % CAL_FLIPS];
            if (__atomic_load_n(&f.n, __ATOMIC_ACQUIRE) == seq + (uint64_t)k)
                g_cal_fl[i][k] = f;
            else
                memset(&g_cal_fl[i][k], 0, sizeof(g_cal_fl[i][k]));
        }
        g_cal_frame_seq[i] = seq;
        g_cal_hdr[i] = hdr;
        g_cal_ran[i] = ran;
        g_cal_have[i] = frame != nullptr;
    }
    if (st != CAL_RECORDED || c != g_cal_n || seq < g_cal_seq[g_cal_n - 1] + g_cal_shift)
        return;
    bool ok = true;
    for (uint32_t i = 0; i < g_cal_n; i++)
        ok = ok && g_cal_have[i] && g_cal_ran[i] && g_cal_frame_seq[i] == g_cal_seq[i] + g_cal_shift &&
             (i == 0 || g_cal_seq[i] == g_cal_seq[i - 1] + 1);
    /* item 48: a slot whose chain ran can still come back ALL ZERO (seen on the first slot after a lost attempt);
     * look at 4096 words of each before accepting the set */
    uint32_t empty_mask = 0;
    for (uint32_t i = 0; ok && i < g_cal_n; i++)
    {
        ps5vk_flush_cpu_cache(g_cal_mv[i], g_cal_mv_bytes);
        const uint32_t *w = (const uint32_t *)g_cal_mv[i];
        const size_t n = (size_t)g_cal_w[i] * g_cal_h[i] * 2u; /* the words this frame's size filled */
        uint32_t nz = 0;
        for (size_t k = 0; k < 4096; k++)
            nz += w[(k * 2654435761ull) % n] != 0;
        if (nz == 0)
            empty_mask |= 1u << i;
    }
    if (empty_mask)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "mvcalib: slots 0x%x came back ALL ZERO although their chains ran\n", empty_mask);
        ok = false;
    }
    g_cal_attempts++;
    if (ok)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "mvcalib: frames %llu..%llu complete (try %llu) - saving\n",
             (unsigned long long)g_cal_seq[0], (unsigned long long)g_cal_seq[g_cal_n - 1],
             (unsigned long long)g_cal_attempts);
        __atomic_store_n(&g_cal_state, CAL_SAVING, __ATOMIC_RELEASE);
        return;
    }
    char why[160];
    int n = 0;
    for (uint32_t i = 0; i < g_cal_n && n < (int)sizeof(why) - 24; i++)
        n += snprintf(why + n, sizeof(why) - (size_t)n, " %llu:h%dr%d", (unsigned long long)g_cal_seq[i],
                      (int)g_cal_have[i], (int)g_cal_ran[i]);
    flog("/data/ps5-fg/logs/ps5-worker.txt", "mvcalib: try %llu incomplete (%s) - %s\n", (unsigned long long)g_cal_attempts, why,
         g_cal_attempts >= CAL_TRIES ? "giving up" : "again");
    cal_reset_sequence();
    __atomic_store_n(&g_cal_state, g_cal_attempts >= CAL_TRIES ? CAL_OFF : CAL_ARMED, __ATOMIC_RELEASE);
}

static void cal_write_file(const char *path, const void *data, size_t bytes)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0)
        return;
    const uint8_t *p = (const uint8_t *)data;
    while (bytes > 0)
    {
        const size_t chunk = bytes < (4u << 20) ? bytes : (4u << 20);
        const ssize_t w = write(fd, p, chunk);
        if (w <= 0)
            break;
        p += w;
        bytes -= (size_t)w;
    }
    close(fd);
}

/* the writer thread: the whole set to /data/ps5-fg/logs, then off */
static void cal_save(void)
{
    const uint64_t t0 = tsc();
    for (int i = 0; i < (int)g_cal_n; i++)
    {
        ps5vk_flush_cpu_cache(g_cal_mv[i], g_cal_mv_bytes); /* the GPU wrote it; its lines were clean */
        char path[96];
        snprintf(path, sizeof(path), "/data/ps5-fg/captures/ps5-cal-mv-%d-%llu.bin", i, (unsigned long long)g_cal_seq[i]);
        cal_write_file(path, g_cal_mv[i], (size_t)g_cal_w[i] * g_cal_h[i] * 8u);
        snprintf(path, sizeof(path), "/data/ps5-fg/captures/ps5-cal-frame-%d-%llu.raw", i, (unsigned long long)g_cal_seq[i]);
        cal_write_file(path, g_cal_frame[i], (size_t)g_buf_bytes);
        char line[1600];
        int n = snprintf(line, sizeof(line), "%d seq %llu ran %d size %ux%u hdr %d frame %llu | motion", i,
                         (unsigned long long)g_cal_seq[i], (int)g_cal_ran[i], g_cal_w[i], g_cal_h[i], (int)g_cal_hdr[i],
                         (unsigned long long)g_cal_frame_seq[i]);
        for (int k = 0; k < 8; k++)
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x", g_cal_words[i][0][k]);
        n += snprintf(line + n, sizeof(line) - (size_t)n, " | depth");
        for (int k = 0; k < 8; k++)
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x", g_cal_words[i][1][k]);
        for (int k = 0; k < 2; k++)
        {
            const cal_flip &f = g_cal_fl[i][k];
            n += snprintf(line + n, sizeof(line) - (size_t)n, " | flip %llu calls %llu tsc %llu in+0x28..0x5f",
                          (unsigned long long)f.n, (unsigned long long)f.calls, (unsigned long long)f.tsc);
            for (int q = 5; q < 12; q++)
                n += snprintf(line + n, sizeof(line) - (size_t)n, " %016llx", (unsigned long long)f.in[q]);
        }
        flog("/data/ps5-fg/captures/ps5-cal-index.txt", "%s\n", line);
    }
    flog("/data/ps5-fg/logs/ps5-worker.txt", "mvcalib: saved %u frames in %llu ms\n", g_cal_n,
         (unsigned long long)(TSC_NS(t0, tsc()) / 1000000ull));
    __atomic_store_n(&g_cal_state, CAL_OFF, __ATOMIC_RELEASE);
}

#include "uimocap.inc" /* the UI-motion capture (/data/ps5-fg/switches/ui-motion): its pipeline and pool are these */
