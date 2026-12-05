// replay.cpp - run the console's FSR3 game-vector frame generation (native/m3b3/fsr3/: fi_mv_prep, fi_mv_scatter_keys,
// fi_mv_scatter_write, fi_resolve) on the PC, on a captured A/B pair (the replay capture, /data/ps5-fg/switches/replay), with
// Mesa's CPU Vulkan driver (lavapipe) in Docker. Same SPIR-V source, same pass order and push constants as fsr3.inc's
// active block for gens 1 (t = 0.5), with optical flow off (flag 256: OF fusion is ~0.4 % of the pixels) and no HUD /
// UI masks (they need MOTION's HUD passes; the world is what this is for).
//
// usage: replay <in-dir> <spv-dir> <out.raw> <flags-or (hex)> [<flags-and-not (hex)>]
//   in-dir: A.words B.words (3840x2160 uint32, linear: RGBA8 or 2:10:10:10 PQ words), A.mv B.mv (rw x rh half2),
//           A.depth B.depth (rw x rh float), params.txt "rwA rhA rwB rhB seqA hdr" (prep.py writes all of these)
//   spv-dir: fi_mv_prep.spv fi_mv_scatter_keys.spv fi_mv_scatter_write.spv fi_resolve_hw.spv fi_resolve_sw.spv
//   out.raw: the generated frame, 3840x2160 uint32 linear (same format as the inputs)
//   flags-or: added to the resolve's flags, e.g. 40000 = bit 18 fill_fix, 800 = bit 11 debug tint, 20000 = bit 17
// The base flags are what the console sends in an active block with these settings: 512 (active) | 256 (no OF) |
// 128 + 1 for 10-bit frames (the software 2:10:10:10 path, HW_HDR=0: lavapipe has no PS5 raw views).
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>

#define CK(x)                                                                         \
    do                                                                                \
    {                                                                                 \
        VkResult r_ = (x);                                                            \
        if (r_ != VK_SUCCESS)                                                         \
        {                                                                             \
            fprintf(stderr, "%s:%d: %s -> %d\n", __FILE__, __LINE__, #x, (int)r_);    \
            exit(1);                                                                  \
        }                                                                             \
    } while (0)

static const uint32_t W4 = 3840, H4 = 2160, MW = 1280, MH = 720, MN = MW * MH;

struct Push /* fsr3.inc fsr3_push */
{
    uint32_t flags, level, num_levels, dir;
    float t;
    uint32_t w, h, seq, rw, rh;
};

static VkDevice dev;
static VkPhysicalDevice pd;
static VkQueue queue;
static uint32_t qfam;
static VkCommandPool pool;

static std::vector<char> read_file(const std::string &p, size_t want = 0)
{
    FILE *f = fopen(p.c_str(), "rb");
    if (!f)
    {
        fprintf(stderr, "cannot open %s\n", p.c_str());
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    size_t n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<char> d(n);
    if (n && fread(d.data(), 1, n, f) != n)
    {
        fprintf(stderr, "short read %s\n", p.c_str());
        exit(1);
    }
    fclose(f);
    if (want && n != want)
    {
        fprintf(stderr, "%s: %zu bytes, expected %zu\n", p.c_str(), n, want);
        exit(1);
    }
    return d;
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    fprintf(stderr, "no memory type\n");
    exit(1);
}

struct Buf
{
    VkBuffer b;
    VkDeviceMemory m;
    void *p;
    size_t n;
};
static Buf make_buf(size_t n)
{
    Buf r{};
    r.n = n;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = n;
    ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    CK(vkCreateBuffer(dev, &ci, nullptr, &r.b));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, r.b, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CK(vkAllocateMemory(dev, &ai, nullptr, &r.m));
    CK(vkBindBufferMemory(dev, r.b, r.m, 0));
    CK(vkMapMemory(dev, r.m, 0, VK_WHOLE_SIZE, 0, &r.p));
    memset(r.p, 0, n);
    return r;
}

struct Img
{
    VkImage i;
    VkDeviceMemory m;
    VkImageView v;
    uint32_t w, h, bpp;
};
static Img make_img(VkFormat f, uint32_t w, uint32_t h, uint32_t bpp)
{
    Img r{};
    r.w = w;
    r.h = h;
    r.bpp = bpp;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    CK(vkCreateImage(dev, &ci, nullptr, &r.i));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, r.i, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, 0);
    CK(vkAllocateMemory(dev, &ai, nullptr, &r.m));
    CK(vkBindImageMemory(dev, r.i, r.m, 0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = r.i;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = f;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    CK(vkCreateImageView(dev, &vi, nullptr, &r.v));
    return r;
}

static VkCommandBuffer begin()
{
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb;
    CK(vkAllocateCommandBuffers(dev, &ai, &cb));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CK(vkBeginCommandBuffer(cb, &bi));
    return cb;
}
static void submit(VkCommandBuffer cb)
{
    CK(vkEndCommandBuffer(cb));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    CK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    CK(vkQueueWaitIdle(queue));
    vkFreeCommandBuffers(dev, pool, 1, &cb);
}
static void barrier(VkCommandBuffer cb)
{
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr,
                         0, nullptr);
}
/* every image to GENERAL (zeroed), then the given data uploaded */
static void to_general(Img &im)
{
    VkCommandBuffer cb = begin();
    VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = im.i;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &ib);
    VkClearColorValue z{};
    VkImageSubresourceRange rr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, im.i, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rr);
    submit(cb);
}
static void upload(Img &im, const void *data)
{
    const size_t n = (size_t)im.w * im.h * im.bpp;
    Buf s = make_buf(n);
    memcpy(s.p, data, n);
    VkCommandBuffer cb = begin();
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {im.w, im.h, 1};
    vkCmdCopyBufferToImage(cb, s.b, im.i, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    submit(cb);
    vkDestroyBuffer(dev, s.b, nullptr);
    vkFreeMemory(dev, s.m, nullptr);
}
static std::vector<char> download(Img &im)
{
    const size_t n = (size_t)im.w * im.h * im.bpp;
    Buf s = make_buf(n);
    VkCommandBuffer cb = begin();
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {im.w, im.h, 1};
    vkCmdCopyImageToBuffer(cb, im.i, VK_IMAGE_LAYOUT_GENERAL, s.b, 1, &c);
    submit(cb);
    std::vector<char> d(n);
    memcpy(d.data(), s.p, n);
    return d;
}

struct Pass
{
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline p;
    std::vector<VkDescriptorType> types;
};
static Pass make_pass(const std::string &spv, std::vector<VkDescriptorType> types)
{
    Pass r{};
    r.types = types;
    std::vector<VkDescriptorSetLayoutBinding> b(types.size());
    for (size_t i = 0; i < types.size(); i++)
        b[i] = {(uint32_t)i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dci.bindingCount = (uint32_t)b.size();
    dci.pBindings = b.data();
    CK(vkCreateDescriptorSetLayout(dev, &dci, nullptr, &r.dsl));
    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &r.dsl;
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &pr;
    CK(vkCreatePipelineLayout(dev, &pci, nullptr, &r.pl));
    std::vector<char> code = read_file(spv);
    VkShaderModuleCreateInfo sci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sci.codeSize = code.size();
    sci.pCode = (const uint32_t *)code.data();
    VkShaderModule sm;
    CK(vkCreateShaderModule(dev, &sci, nullptr, &sm));
    VkComputePipelineCreateInfo cci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    cci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cci.stage.module = sm;
    cci.stage.pName = "main";
    cci.layout = r.pl;
    CK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cci, nullptr, &r.p));
    return r;
}

static VkDescriptorPool dpool;
static VkSampler sampler;
/* one binding: an image view (SI / ST / CS) or a buffer (SB) */
struct Bind
{
    Img *img;
    Buf *buf;
};
static VkDescriptorSet make_set(Pass &ps, std::vector<Bind> bs)
{
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &ps.dsl;
    VkDescriptorSet s;
    CK(vkAllocateDescriptorSets(dev, &ai, &s));
    std::vector<VkDescriptorImageInfo> ii(bs.size());
    std::vector<VkDescriptorBufferInfo> bi(bs.size());
    std::vector<VkWriteDescriptorSet> w(bs.size());
    for (size_t i = 0; i < bs.size(); i++)
    {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = s;
        w[i].dstBinding = (uint32_t)i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = ps.types[i];
        if (ps.types[i] == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
        {
            bi[i] = {bs[i].buf->b, 0, VK_WHOLE_SIZE};
            w[i].pBufferInfo = &bi[i];
        }
        else
        {
            ii[i] = {ps.types[i] == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? sampler : VK_NULL_HANDLE, bs[i].img->v,
                     VK_IMAGE_LAYOUT_GENERAL};
            w[i].pImageInfo = &ii[i];
        }
    }
    vkUpdateDescriptorSets(dev, (uint32_t)w.size(), w.data(), 0, nullptr);
    return s;
}
static void run(VkCommandBuffer cb, Pass &ps, VkDescriptorSet s, const Push &pc, uint32_t gx, uint32_t gy)
{
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ps.p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ps.pl, 0, 1, &s, 0, nullptr);
    vkCmdPushConstants(cb, ps.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cb, gx, gy, 1);
    barrier(cb);
}

int main(int argc, char **argv)
{
    if (argc < 5)
    {
        fprintf(stderr, "usage: replay <in-dir> <spv-dir> <out.raw> <flags-or hex> [<flags-and-not hex>]\n");
        return 2;
    }
    const std::string in = argv[1], spv = argv[2], outp = argv[3];
    const uint32_t f_or = (uint32_t)strtoul(argv[4], nullptr, 16);
    const uint32_t f_not = argc > 5 ? (uint32_t)strtoul(argv[5], nullptr, 16) : 0u;

    uint32_t rwA, rhA, rwB, rhB, hdr;
    unsigned long long seqA;
    {
        std::vector<char> p = read_file(in + "/params.txt");
        p.push_back(0);
        if (sscanf(p.data(), "%u %u %u %u %llu %u", &rwA, &rhA, &rwB, &rhB, &seqA, &hdr) != 6)
        {
            fprintf(stderr, "params.txt: rwA rhA rwB rhB seqA hdr\n");
            return 1;
        }
    }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst;
    CK(vkCreateInstance(&ici, nullptr, &inst));
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    if (!n)
    {
        fprintf(stderr, "no Vulkan device (lavapipe: VK_ICD_FILENAMES)\n");
        return 1;
    }
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(inst, &n, pds.data());
    pd = pds[0];
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    fprintf(stderr, "device: %s\n", props.deviceName);
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf.data());
    for (qfam = 0; qfam < qn && !(qf[qfam].queueFlags & VK_QUEUE_COMPUTE_BIT); qfam++)
        ;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkPhysicalDeviceFeatures feats{};
    feats.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &feats;
    CK(vkCreateDevice(pd, &dci, nullptr, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.queueFamilyIndex = qfam;
    CK(vkCreateCommandPool(dev, &cpi, nullptr, &pool));
    VkDescriptorPoolSize ps[4] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64},
                                  {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 32;
    dpi.poolSizeCount = 4;
    dpi.pPoolSizes = ps;
    CK(vkCreateDescriptorPool(dev, &dpi, nullptr, &dpool));
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR; /* the console's FSR3 sampler: linear, clamped */
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    CK(vkCreateSampler(dev, &sci, nullptr, &sampler));

    const VkDescriptorType SI = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                           SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    Pass prep = make_pass(spv + "/fi_mv_prep.spv", {SI, SI, ST, ST, ST, SB, SB});
    Pass skeys = make_pass(spv + "/fi_mv_scatter_keys.spv", {SI, SB});
    Pass swrite = make_pass(spv + "/fi_mv_scatter_write.spv", {SI, SB, ST, ST});
    Pass resolve = make_pass(spv + (hdr ? "/fi_resolve_sw.spv" : "/fi_resolve_hw.spv"), {CS, CS, CS, SI, SI, SI, SB, ST, SB});

    Img mvA = make_img(VK_FORMAT_R16G16_SFLOAT, rwA, rhA, 4), dpA = make_img(VK_FORMAT_R32_SFLOAT, rwA, rhA, 4);
    Img mvB = make_img(VK_FORMAT_R16G16_SFLOAT, rwB, rhB, 4), dpB = make_img(VK_FORMAT_R32_SFLOAT, rwB, rhB, 4);
    Img dm[3] = {make_img(VK_FORMAT_R16G16B16A16_SFLOAT, MW, MH, 8), make_img(VK_FORMAT_R16G16B16A16_SFLOAT, MW, MH, 8),
                 make_img(VK_FORMAT_R16G16B16A16_SFLOAT, MW, MH, 8)};
    Img lvlA = make_img(VK_FORMAT_R16G16B16A16_SFLOAT, MW, MH, 8), lvlB = make_img(VK_FORMAT_R16G16B16A16_SFLOAT, MW, MH, 8);
    Img frA = make_img(VK_FORMAT_R8G8B8A8_UNORM, W4, H4, 4), frB = make_img(VK_FORMAT_R8G8B8A8_UNORM, W4, H4, 4);
    Img of = make_img(VK_FORMAT_R16G16_SFLOAT, 60, 34, 4);
    Img out = make_img(VK_FORMAT_R8G8B8A8_UNORM, W4, H4, 4);
    for (Img *im : {&mvA, &dpA, &mvB, &dpB, &dm[0], &dm[1], &dm[2], &lvlA, &lvlB, &frA, &frB, &of, &out})
        to_general(*im);
    upload(mvA, read_file(in + "/A.mv", (size_t)rwA * rhA * 4).data());
    upload(dpA, read_file(in + "/A.depth", (size_t)rwA * rhA * 4).data());
    upload(mvB, read_file(in + "/B.mv", (size_t)rwB * rhB * 4).data());
    upload(dpB, read_file(in + "/B.depth", (size_t)rwB * rhB * 4).data());
    upload(frA, read_file(in + "/A.words", (size_t)W4 * H4 * 4).data());
    upload(frB, read_file(in + "/B.words", (size_t)W4 * H4 * 4).data());
    Buf keys = make_buf((size_t)2 * MN * 4), tags = make_buf(256 * 4), masks = make_buf((size_t)8 << 20);

    const uint32_t a = (uint32_t)seqA, b = a + 1u;
    VkDescriptorSet sPrepA = make_set(prep, {{&mvA}, {&dpA}, {&dm[a % 3]}, {&lvlA}, {&lvlB}, {nullptr, &keys}, {nullptr, &tags}});
    VkDescriptorSet sPrepB = make_set(prep, {{&mvB}, {&dpB}, {&dm[b % 3]}, {&lvlA}, {&lvlB}, {nullptr, &keys}, {nullptr, &tags}});
    VkDescriptorSet sKeys = make_set(skeys, {{&dm[b % 3]}, {nullptr, &keys}});
    VkDescriptorSet sWrite = make_set(swrite, {{&dm[b % 3]}, {nullptr, &keys}, {&lvlA}, {&lvlB}});
    VkDescriptorSet sRes = make_set(resolve, {{&frA}, {&frB}, {&of}, {&lvlA}, {&dm[(b + 2) % 3]}, {&dm[b % 3]},
                                              {nullptr, &tags}, {&out}, {nullptr, &masks}});

    const uint32_t base = (hdr ? (1u | 128u) : 0u) | 256u | 512u;
    Push pc{};
    pc.num_levels = 3;
    pc.dir = 1; /* gens */
    pc.t = 0.5f;
    VkCommandBuffer cb = begin();
    /* frame A's depth/motion: the block before (seq a - 1) prepared it into dm[a % 3], tagged a */
    pc.flags = base & ~512u;
    pc.w = MW, pc.h = MH, pc.seq = a - 1u, pc.rw = rwA, pc.rh = rhA;
    run(cb, prep, sPrepA, pc, (MW + 7) / 8, (MH + 7) / 8);
    /* block a: frame B's into dm[b % 3] (tag b), clearing the scatter targets (flag 512) */
    pc.flags = base;
    pc.seq = a, pc.rw = rwB, pc.rh = rhB;
    run(cb, prep, sPrepB, pc, (MW + 7) / 8, (MH + 7) / 8);
    /* block b: scatter B's vectors to t, then the resolve (seq b: dmPrev = dm[(b + 2) % 3] = A, dmCurr = dm[b % 3]) */
    pc.seq = b;
    run(cb, skeys, sKeys, pc, (MW + 7) / 8, (MH + 7) / 8);
    run(cb, swrite, sWrite, pc, (MW + 7) / 8, (MH + 7) / 8);
    pc.flags = (base | f_or) & ~f_not;
    pc.w = W4, pc.h = H4, pc.dir = 0; /* gen index */
    run(cb, resolve, sRes, pc, (W4 + 7) / 8, (H4 + 7) / 8);
    submit(cb);

    std::vector<char> o = download(out);
    FILE *f = fopen(outp.c_str(), "wb");
    if (!f || fwrite(o.data(), 1, o.size(), f) != o.size())
    {
        fprintf(stderr, "cannot write %s\n", outp.c_str());
        return 1;
    }
    fclose(f);
    const uint32_t *tg = (const uint32_t *)tags.p;
    fprintf(stderr, "resolve flags 0x%x | tags: frame A %u, frame B %u, mv-corrupt %u/%u/%u, NaN reads %u\n", pc.flags,
            tg[12 + a % 3], tg[12 + b % 3], tg[224], tg[225], tg[226], tg[10]);
    return 0;
}
