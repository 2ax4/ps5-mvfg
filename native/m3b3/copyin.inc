/* copyin.inc - the game's frame copied into LSFG's ring image by the GPU, at the start of the frame's inline block
 * (included by loop_label_inline.inc). It replaces the worker's CPU copy (~5 ms of streaming plus a cache flush per
 * frame). /data/ps5-fg/switches/cpucopy (live) goes back to the CPU copy.
 *
 * Both sides are wrapped as storage buffers over their existing mappings with the driver's ps5vk_ps5_memory_at
 * (borrowed memory: nothing is allocated or unmapped). The game's display buffer and the ring image have the same
 * tiled layout, which is why the CPU copy is a memcpy, so the shader copies bytes too.
 *
 * Ordering: block k runs in frame k+1's command buffer, after the game rendered frame k+1 into its other display
 * buffer, and frame k+2 (which reuses frame k's buffer) comes after the block on the same ring, so the source is
 * intact. The block's copy-flag wait still guards the ring image: it may run only once the present thread has
 * finished with what the ring image held before. With the CPU copy the worker raised the flag after copying; here
 * the flag for block k is raised once frame k-1's chain is over (present_started), by whichever of the worker or
 * the present thread gets there second (copyin_release / copyin_after_started). If a block never runs (missed, or its
 * marker timed out) the present thread copies the frame in on the CPU before letting the next block go, so the
 * generators' history stays whole. In the early timing (early.inc) the copy is a piece of its own ahead of the chain.
 *
 * After a reset a ring image may still belong to a later frame than seq - 3 (ring_user_of): its chains and present
 * then decide when it is free, which the copy flag's one condition does not cover. Such a frame is copied on the CPU,
 * which waits for them (copyin_ring_free). */

#include "copyin_spv.h"

#define CI_CACHE 8 /* the game's 2 buffers, 3 ring images, and room for a re-registration */
#define CI_MODES 16
#define CI_LOG PS5FG_LOG_DIR "/ps5-worker.txt"

struct ci_buf
{
    uintptr_t addr;
    VkBuffer buffer;
    VkDeviceMemory memory;
};

static bool g_ci_ready = false;
static volatile bool g_ci_on = true; /* /data/ps5-fg/switches/cpucopy clears it */
static VkDevice g_ci_device = VK_NULL_HANDLE;
static VkPipeline g_ci_pipe = VK_NULL_HANDLE;
static VkPipelineLayout g_ci_playout = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_ci_dsl = VK_NULL_HANDLE;
static VkDescriptorPool g_ci_pool = VK_NULL_HANDLE;
static VkDescriptorSet g_ci_set = VK_NULL_HANDLE;
static ci_buf g_ci_bufs[CI_CACHE] = {};
static uint32_t g_ci_next = 0;
/* per frame: seq * 4 + its mode (the worker writes it after building the block): CI_CPU, or CI_GPU (the copy-in on
 * the GPU) */
enum
{
    CI_CPU = 0,
    CI_GPU = 1
};
static volatile uint64_t g_ci_mode[CI_MODES] = {};
static uint64_t g_ci_blocks = 0, g_ci_fallbacks = 0, g_ci_buffers_made = 0, g_ci_failures = 0, g_ci_switches = 0;

extern "C" VkResult ps5vk_ps5_memory_at(VkDevice device, void *address, uint64_t bytes, VkDeviceMemory *out);

static void copyin_init(VkDevice device)
{
    g_ci_device = device;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = g_copyin_spv_words * 4;
    smi.pCode = g_copyin_spv;
    VkShaderModule module = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(device, &smi, nullptr, &module);
    VkDescriptorSetLayoutBinding b[2] = {};
    for (uint32_t i = 0; i < 2; i++)
    {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = 2;
    lci.pBindings = b;
    if (r == VK_SUCCESS)
        r = vkCreateDescriptorSetLayout(device, &lci, nullptr, &g_ci_dsl);
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &g_ci_dsl;
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &pcr;
    if (r == VK_SUCCESS)
        r = vkCreatePipelineLayout(device, &pci, nullptr, &g_ci_playout);
    VkComputePipelineCreateInfo cpi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = module;
    cpi.stage.pName = "main";
    cpi.layout = g_ci_playout;
    cpi.basePipelineIndex = -1;
    if (r == VK_SUCCESS)
        r = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpi, nullptr, &g_ci_pipe);
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    if (r == VK_SUCCESS)
        r = vkCreateDescriptorPool(device, &dpi, nullptr, &g_ci_pool);
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_ci_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_ci_dsl;
    if (r == VK_SUCCESS)
        r = vkAllocateDescriptorSets(device, &ai, &g_ci_set);
    if (module != VK_NULL_HANDLE)
        vkDestroyShaderModule(device, module, nullptr);
    g_ci_ready = r == VK_SUCCESS;
    flog(CI_LOG, "copyin: GPU copy-in %s (%d)\n", g_ci_ready ? "ready" : "UNAVAILABLE - the CPU copies the frames",
         (int)r);
}

/* a storage buffer over the g_buf_bytes at addr (a display buffer or a ring image), made once and kept. Descriptors
 * are written into the command buffer when a dispatch is recorded, so a buffer replaced here after its last
 * recording is no longer referenced. */
static VkBuffer copyin_buffer(uintptr_t addr)
{
    for (const ci_buf &c : g_ci_bufs)
        if (c.addr == addr && c.buffer != VK_NULL_HANDLE)
            return c.buffer;
    ci_buf &c = g_ci_bufs[g_ci_next];
    g_ci_next = (g_ci_next + 1) % CI_CACHE;
    if (c.buffer != VK_NULL_HANDLE)
        vkDestroyBuffer(g_ci_device, c.buffer, nullptr);
    if (c.memory != VK_NULL_HANDLE)
        vkFreeMemory(g_ci_device, c.memory, nullptr);
    c = ci_buf{};
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = (VkDeviceSize)g_buf_bytes;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult r = ps5vk_ps5_memory_at(g_ci_device, (void *)addr, (uint64_t)g_buf_bytes, &c.memory);
    if (r == VK_SUCCESS)
        r = vkCreateBuffer(g_ci_device, &bci, nullptr, &c.buffer);
    if (r == VK_SUCCESS)
        r = vkBindBufferMemory(g_ci_device, c.buffer, c.memory, 0);
    g_ci_buffers_made++;
    flog(CI_LOG, "copyin: buffer at %p (%llu bytes) -> %d\n", (void *)addr, (unsigned long long)g_buf_bytes, (int)r);
    if (r != VK_SUCCESS)
    {
        if (c.buffer != VK_NULL_HANDLE)
            vkDestroyBuffer(g_ci_device, c.buffer, nullptr);
        if (c.memory != VK_NULL_HANDLE)
            vkFreeMemory(g_ci_device, c.memory, nullptr);
        c = ci_buf{};
        return VK_NULL_HANDLE;
    }
    c.addr = addr;
    return c.buffer;
}

/* one g_buf_bytes copy from src to dst on the GPU, then a barrier; false (nothing recorded) when it cannot be made */
static bool ci_copy(VkCommandBuffer cmd, const void *src, void *dst)
{
    if (!g_ci_ready || !src || !dst || (g_buf_bytes & 15u) != 0)
        return false;
    const VkBuffer s = copyin_buffer((uintptr_t)src), d = copyin_buffer((uintptr_t)dst);
    if (s == VK_NULL_HANDLE || d == VK_NULL_HANDLE)
    {
        g_ci_failures++;
        return false;
    }
    const VkDescriptorBufferInfo bi[2] = {{s, 0, VK_WHOLE_SIZE}, {d, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[2] = {};
    for (uint32_t i = 0; i < 2; i++)
    {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = g_ci_set;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[i].pBufferInfo = &bi[i];
    }
    vkUpdateDescriptorSets(g_ci_device, 2, w, 0, nullptr);
    const uint32_t n = (uint32_t)(g_buf_bytes / 16u);
    const uint32_t groups = (n + 63u) / 64u;
    const uint32_t pc[2] = {n, groups * 64u};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_ci_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_ci_playout, 0, 1, &g_ci_set, 0, nullptr);
    vkCmdPushConstants(cmd, g_ci_playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
    vkCmdDispatch(cmd, groups, 1, 1);
    /* what follows reads the copy */
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
    return true;
}

/* the frame each ring image last went to the present thread with (0: none yet). A backend reset starts the ring over,
 * so an image can come round again while a frame queued less than three frames ago still reads it. */
static struct
{
    const void *img;
    uint64_t seq;
} g_ring_users[4] = {};

static void ring_user_set(const void *img, uint64_t seq)
{
    int at = 0;
    for (int i = 0; i < 4; i++)
        if (g_ring_users[i].img == img || !g_ring_users[i].img)
        {
            at = i;
            break;
        }
        else if (g_ring_users[i].seq < g_ring_users[at].seq)
            at = i;
    g_ring_users[at].img = img;
    g_ring_users[at].seq = seq;
}

/* the ring image dst may take frame seq on the GPU: it last held frame seq - 3 or earlier (not a later one, as after a
 * reset) */
static bool copyin_ring_free(const void *dst, uint64_t seq)
{
    uint64_t u = 0;
    for (const auto &r : g_ring_users)
        if (r.img == dst)
            u = r.seq;
    return !(u && (int64_t)(u - (seq - 3)) > 0 && (int64_t)(u - seq) < 0);
}

/* the copy-in, first in the block */
static bool copyin_record(VkCommandBuffer cmd, const void *src, void *dst)
{
    if (!g_ci_on || !ci_copy(cmd, src, dst))
        return false;
    g_ci_blocks++;
    return true;
}

static bool copyin_mode_is(uint64_t seq, int mode)
{
    return __atomic_load_n(&g_ci_mode[seq % CI_MODES], __ATOMIC_SEQ_CST) == seq * 4u + (uint64_t)mode;
}

/* the worker, once block seq is built: how its frame reaches the ring and the screen */
static void copyin_set_mode(uint64_t seq, int mode)
{
    __atomic_store_n(&g_ci_mode[seq % CI_MODES], seq * 4u + (uint64_t)mode, __ATOMIC_SEQ_CST);
}

/* the worker, after queueing a GPU-copy frame: its block may run once frame seq-1's chain is over. The present thread
 * makes the same check from its side (copyin_after_started); both stores and loads are sequentially consistent, so
 * at least one of the two sees the other's and raises the flag. */
static void copyin_release(uint64_t seq)
{
    if ((int64_t)(__atomic_load_n(&g_present_started, __ATOMIC_SEQ_CST) - (seq - 1)) >= 0)
        raise_copy_flag(seq);
}

/* the present thread, right after marking frame seq's chain over */
static void copyin_after_started(uint64_t seq)
{
    if (copyin_mode_is(seq + 1, CI_GPU))
        raise_copy_flag(seq + 1);
}

static void copyin_poll(void)
{
    const bool on = !sw_on("/data/ps5-fg/switches/cpucopy"); /* the housekeeping thread's cache */
    if (on != g_ci_on)
    {
        g_ci_on = on;
        g_ci_switches++;
        flog(CI_LOG, "live: frame copy-in on the %s\n", on ? "GPU" : "CPU (/data/ps5-fg/switches/cpucopy)");
    }
}

static void copyin_counters_append(void)
{
    flog(PS5FG_LOG_DIR "/ps5-lsfg-run.txt",
         "copyin: %s %s | gpu blocks %llu cpu fallbacks %llu failures %llu buffers %llu switches %llu\n",
         g_ci_ready ? "ready" : "UNAVAILABLE", g_ci_on ? "GPU" : "CPU (/data/ps5-fg/switches/cpucopy)",
         (unsigned long long)g_ci_blocks, (unsigned long long)g_ci_fallbacks, (unsigned long long)g_ci_failures,
         (unsigned long long)g_ci_buffers_made, (unsigned long long)g_ci_switches);
}
