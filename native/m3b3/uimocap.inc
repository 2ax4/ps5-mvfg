/* uimocap.inc - the UI-motion capture (2026-12-02, AI-assisted; UI motion phase 0). Included by mvcalib.inc (its
 * pipeline, set layout and pool; G6_MVVIEW=1).
 *
 * Why: world-anchored markers (interaction prompts, waypoints) are drawn into the game's UI layer at their object's
 * place on screen. The exact UI masks hold every UI pixel from the nearer real frame, so in a camera turn a marker
 * moves in real-frame steps against a world that moves smoothly - judder. Moving UI by its own motion needs to know
 * how such a marker moves from frame to frame: with the world's motion right under it, with its object's (it floats
 * above it), or neither. This capture is what answers that offline.
 *
 * `/data/ps5-fg/switches/ui-motion` (a switch) -> UIMO_N consecutive blocks (at least UIMO_MIN, as memory allows), each with:
 *   - the game's UI layer at full resolution (3840x2160), two bytes a texel: alpha and the luma of its premultiplied
 *     colour (the layer sits on transparent black: enough to find each element and match it frame to frame);
 *   - the game's motion vectors and depth at every 2nd texel (1280x720: half2 bits + float bits, exact);
 * all by one dispatch of mvcalib.comp (pc.mode 1) in the block's chain. In block k the layer holds frame k+1's UI and
 * the vectors are frame k+1's (uicap2; calibration), so consecutive blocks give consecutive frames' UI and motion.
 * The calibration's 5 full frames (~315 MB) did not fit on a base PS5 with v0.8 (2026-12-02: the 3rd buffer refused,
 * -2); this takes ~24 MB a block, allocated on arming and given back once saved, and only while the layer is mapped.
 * Files: /data/ps5-fg/captures/ps5-uimo-<i>-<seq>.bin (the vectors, then the UI: 7372800 + 16588800 bytes), /data/ps5-fg/captures/ps5-uimo-index.txt.
 */

/* UIMO_N (3) and g_uimo_sets are in mvcalib.inc: its pool holds them */
#define UIMO_MIN 2
#define UIMO_TRIES 12
#define UIMO_MV_W 1280u
#define UIMO_MV_H 720u
#define UIMO_MV_BYTES ((size_t)UIMO_MV_W * UIMO_MV_H * 8u)
#define UIMO_UI_BYTES ((size_t)3840u * 2160u * 2u)
#define UIMO_BYTES (UIMO_MV_BYTES + UIMO_UI_BYTES)

enum
{
    UIMO_OFF = 0,
    UIMO_ARMED = 1,
    UIMO_RECORDED = 2,
    UIMO_SAVING = 3,
    UIMO_SAVED = 4 /* the worker gives the memory back (the allocator is not the writer thread's to use) */
};
static volatile int g_uimo_state = UIMO_OFF;
static bool g_uimo_flag_seen = false;
static VkBuffer g_uimo_buf[UIMO_N] = {};
static VmaAllocation g_uimo_alloc[UIMO_N] = {};
static void *g_uimo_map[UIMO_N] = {};
static int g_uimo_n = 0; /* slots allocated for this capture */
static volatile uint32_t g_uimo_count = 0;
static uint64_t g_uimo_seq[UIMO_N];
static volatile bool g_uimo_seen[UIMO_N], g_uimo_ran[UIMO_N];
static uint32_t g_uimo_words[UIMO_N][3][8]; /* motion, depth, the UI layer */
static uint64_t g_uimo_tries = 0;

static void uimo_free(void)
{
    for (int i = 0; i < UIMO_N; i++)
    {
        if (g_uimo_buf[i] != VK_NULL_HANDLE)
            vmaDestroyBuffer(g_cal_allocator, g_uimo_buf[i], g_uimo_alloc[i]);
        g_uimo_buf[i] = VK_NULL_HANDLE;
        g_uimo_alloc[i] = VK_NULL_HANDLE;
        g_uimo_map[i] = nullptr;
    }
    g_uimo_n = 0;
}

static void uimo_reset_sequence(void)
{
    for (int i = 0; i < UIMO_N; i++)
    {
        g_uimo_seen[i] = false;
        g_uimo_ran[i] = false;
    }
    __atomic_store_n(&g_uimo_count, 0u, __ATOMIC_RELEASE);
}

/* the worker, with the live switches: arm on the switch (buffers taken now), give them back once saved */
static void uimo_poll(void)
{
    const char *const L = "/data/ps5-fg/logs/ps5-worker.txt";
    if (__atomic_load_n(&g_uimo_state, __ATOMIC_ACQUIRE) == UIMO_SAVED)
    {
        uimo_free();
        __atomic_store_n(&g_uimo_state, UIMO_OFF, __ATOMIC_RELEASE);
        flog(L, "uimo: memory given back\n");
    }
    const bool want = sw_on("/data/ps5-fg/switches/ui-motion");
    const bool rising = want && !g_uimo_flag_seen;
    g_uimo_flag_seen = want;
    if (!rising)
        return;
    sw_set("/data/ps5-fg/switches/ui-motion", false); /* one capture a switch */
    if (!g_mv_ready || !g_cal_pipeline || g_uimo_sets[UIMO_N - 1] == VK_NULL_HANDLE ||
        __atomic_load_n(&g_uimo_state, __ATOMIC_ACQUIRE) != UIMO_OFF ||
        __atomic_load_n(&g_cal_state, __ATOMIC_ACQUIRE) != CAL_OFF)
    {
        flog(L, "uimo: not now (ready %d, pipeline %d, sets %d, state %d, calibration %d)\n", (int)g_mv_ready,
             g_cal_pipeline != VK_NULL_HANDLE, g_uimo_sets[UIMO_N - 1] != VK_NULL_HANDLE, (int)g_uimo_state,
             (int)g_cal_state);
        return;
    }
    if (!g_fg_ui_mapped)
    {
        flog(L, "uimo: the UI layer %#llx is not mapped - no capture\n",
             (unsigned long long)(((uint64_t)(g_mv_ui_words[1] & 0xffu) << 32 | g_mv_ui_words[0]) << 8));
        return;
    }
    VkResult r = VK_SUCCESS;
    for (g_uimo_n = 0; g_uimo_n < UIMO_N; g_uimo_n++)
    {
        const int i = g_uimo_n;
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = UIMO_BYTES;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info = {};
        r = vmaCreateBuffer(g_cal_allocator, &bci, &aci, &g_uimo_buf[i], &g_uimo_alloc[i], &info);
        if (r != VK_SUCCESS || !info.pMappedData)
        {
            if (r == VK_SUCCESS)
                vmaDestroyBuffer(g_cal_allocator, g_uimo_buf[i], g_uimo_alloc[i]);
            g_uimo_buf[i] = VK_NULL_HANDLE;
            g_uimo_alloc[i] = VK_NULL_HANDLE;
            break;
        }
        g_uimo_map[i] = info.pMappedData;
        ps5vk_flush_cpu_cache(g_uimo_map[i], UIMO_BYTES); /* clean lines before the GPU's first write */
        VkDescriptorImageInfo ii[3] = {};
        for (int k = 0; k < 3; k++)
        {
            ii[k].imageView = g_mv_views[k]; /* motion, depth; the UI layer (the mask pass puts the same words on it) */
            ii[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        const VkDescriptorBufferInfo mvb = {g_uimo_buf[i], 0, UIMO_MV_BYTES};
        const VkDescriptorBufferInfo uib = {g_uimo_buf[i], UIMO_MV_BYTES, UIMO_UI_BYTES};
        VkWriteDescriptorSet w[5] = {};
        for (uint32_t k = 0; k < 5; k++)
        {
            w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[k].dstSet = g_uimo_sets[i];
            w[k].dstBinding = k;
            w[k].descriptorCount = 1;
            const bool buf = k == 2 || k == 4;
            w[k].descriptorType = buf ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            if (buf)
                w[k].pBufferInfo = k == 2 ? &mvb : &uib;
            else
                w[k].pImageInfo = &ii[k == 3 ? 2 : k];
        }
        vkUpdateDescriptorSets(g_cal_device, 5, w, 0, nullptr);
    }
    if (g_uimo_n < UIMO_MIN)
    {
        flog(L, "uimo: only %d of %d buffers (%zu bytes each; last -> %d) - no capture\n", g_uimo_n, UIMO_N, UIMO_BYTES,
             (int)r);
        uimo_free();
        return;
    }
    int fd = open("/data/ps5-fg/captures/ps5-uimo-index.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0)
        close(fd);
    g_uimo_tries = 0;
    uimo_reset_sequence();
    __atomic_store_n(&g_uimo_state, UIMO_ARMED, __ATOMIC_RELEASE);
    flog(L, "uimo: armed - %d consecutive blocks (%zu bytes each%s)\n", g_uimo_n, UIMO_BYTES,
         g_uimo_n < UIMO_N ? "; fewer than wanted: memory" : "");
}

/* the worker, in place of mvview_record while armed: this block's snapshot into the next slot */
static void uimo_record(VkCommandBuffer cmd, uint64_t seq)
{
    uint32_t c = __atomic_load_n(&g_uimo_count, __ATOMIC_ACQUIRE);
    if (c >= (uint32_t)g_uimo_n)
        return;
    if (!g_fg_ui_mapped) /* this poll's walk: no read of it now */
    {
        if (c > 0)
            uimo_reset_sequence();
        return;
    }
    if (c > 0 && seq != g_uimo_seq[c - 1] + 1)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "uimo: sequence broken at seq %llu (slot %u had %llu) - starting over\n",
             (unsigned long long)seq, c - 1, (unsigned long long)g_uimo_seq[c - 1]);
        uimo_reset_sequence();
        c = 0;
    }
    uint32_t words[3][8];
    uint64_t in[22];
    if (!mv_snapshot(words, in))
        return;
    ps5vk_ps5_set_raw_view(g_mv_views[0], words[0]);
    ps5vk_ps5_set_raw_view(g_mv_views[1], words[1]);
    ps5vk_ps5_set_raw_view(g_mv_views[2], g_mv_ui_words);
    const uint32_t mode = 1u;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_cal_pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_cal_playout, 0, 1, &g_uimo_sets[c], 0, nullptr);
    vkCmdPushConstants(cmd, g_cal_playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &mode);
    vkCmdDispatch(cmd, 1920u / 8u, 2160u / 8u, 1); /* a thread per two UI texels; the vectors on its first 1280x720 */
    g_uimo_seq[c] = seq;
    memcpy(g_uimo_words[c][0], words[0], sizeof(words[0]));
    memcpy(g_uimo_words[c][1], words[1], sizeof(words[1]));
    memcpy(g_uimo_words[c][2], g_mv_ui_words, sizeof(g_mv_ui_words));
    g_uimo_seen[c] = false;
    g_uimo_ran[c] = false;
    __atomic_store_n(&g_uimo_count, c + 1, __ATOMIC_RELEASE);
    if (c + 1 == (uint32_t)g_uimo_n)
        __atomic_store_n(&g_uimo_state, UIMO_RECORDED, __ATOMIC_RELEASE);
}

/* the present thread, before frame seq goes on screen: did its chain run? after the last slot, judge the set */
static void uimo_after_present(uint64_t seq, bool ran)
{
    const int st = __atomic_load_n(&g_uimo_state, __ATOMIC_ACQUIRE);
    if (st != UIMO_ARMED && st != UIMO_RECORDED)
        return;
    const uint32_t c = __atomic_load_n(&g_uimo_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < c; i++)
        if (g_uimo_seq[i] == seq)
        {
            g_uimo_ran[i] = ran;
            g_uimo_seen[i] = true;
        }
    if (st != UIMO_RECORDED || c != (uint32_t)g_uimo_n || seq < g_uimo_seq[c - 1])
        return;
    bool ok = true;
    for (uint32_t i = 0; i < c; i++)
        ok = ok && g_uimo_seen[i] && g_uimo_ran[i];
    /* the calibration's lesson: a slot whose chain ran can come back all zero - look at its vectors */
    uint32_t empty_mask = 0;
    for (uint32_t i = 0; ok && i < c; i++)
    {
        ps5vk_flush_cpu_cache(g_uimo_map[i], UIMO_MV_BYTES);
        const uint32_t *w = (const uint32_t *)g_uimo_map[i];
        const size_t n = UIMO_MV_BYTES / 4;
        uint32_t nz = 0;
        for (size_t k = 0; k < 4096; k++)
            nz += w[(k * 2654435761ull) % n] != 0;
        if (nz == 0)
            empty_mask |= 1u << i;
    }
    if (empty_mask)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "uimo: slots 0x%x came back ALL ZERO although their chains ran\n", empty_mask);
        ok = false;
    }
    g_uimo_tries++;
    if (ok)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "uimo: blocks %llu..%llu complete (try %llu) - saving\n",
             (unsigned long long)g_uimo_seq[0], (unsigned long long)g_uimo_seq[c - 1], (unsigned long long)g_uimo_tries);
        __atomic_store_n(&g_uimo_state, UIMO_SAVING, __ATOMIC_RELEASE);
        return;
    }
    flog("/data/ps5-fg/logs/ps5-worker.txt", "uimo: try %llu incomplete - %s\n", (unsigned long long)g_uimo_tries,
         g_uimo_tries >= UIMO_TRIES ? "giving up" : "again");
    uimo_reset_sequence();
    __atomic_store_n(&g_uimo_state, g_uimo_tries >= UIMO_TRIES ? UIMO_SAVED : UIMO_ARMED, __ATOMIC_RELEASE);
}

/* the writer thread: the set to /data (~24 MB a block), then the worker gives the memory back */
static void uimo_save(void)
{
    const uint64_t t0 = tsc();
    for (int i = 0; i < g_uimo_n; i++)
    {
        ps5vk_flush_cpu_cache(g_uimo_map[i], UIMO_BYTES); /* the GPU wrote it; its lines were clean */
        const uint8_t *ui = (const uint8_t *)g_uimo_map[i] + UIMO_MV_BYTES;
        uint32_t texels = 0; /* alpha > 0 (an empty layer is fine: a faded HUD - just told) */
        for (size_t k = 0; k < UIMO_UI_BYTES; k += 2)
            texels += ui[k] != 0;
        char path[96];
        snprintf(path, sizeof(path), "/data/ps5-fg/captures/ps5-uimo-%d-%llu.bin", i, (unsigned long long)g_uimo_seq[i]);
        cal_write_file(path, g_uimo_map[i], UIMO_BYTES);
        char line[512];
        int n = snprintf(line, sizeof(line), "%d seq %llu ran %d ui_texels %u | motion", i,
                         (unsigned long long)g_uimo_seq[i], (int)g_uimo_ran[i], texels);
        static const char *const names[3] = {"motion", "depth", "ui"};
        for (int v = 0; v < 3; v++)
        {
            if (v > 0)
                n += snprintf(line + n, sizeof(line) - (size_t)n, " | %s", names[v]);
            for (int k = 0; k < 8; k++)
                n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x", g_uimo_words[i][v][k]);
        }
        flog("/data/ps5-fg/captures/ps5-uimo-index.txt", "%s\n", line);
    }
    flog("/data/ps5-fg/logs/ps5-worker.txt", "uimo: saved %d blocks in %llu ms (/data/ps5-fg/captures/ps5-uimo-*.bin, ps5-uimo-index.txt)\n",
         g_uimo_n, (unsigned long long)(TSC_NS(t0, tsc()) / 1000000ull));
    __atomic_store_n(&g_uimo_state, UIMO_SAVED, __ATOMIC_RELEASE);
}
