#!/usr/bin/env python3
"""Patch /tmp/lsfg-src so the backend's frame images and output image are CPU-mapped
(host-visible VMA allocations), so the game's module can CPU-copy the game's just-flipped
4K buffer in and the generated frame out. Everything else stays GPU-only.
Anchors must match exactly once. Run AFTER the marker patches."""
import sys

def patch(src, subs):
    text = open(src).read()
    for old, new in subs:
        n = text.count(old)
        if n != 1:
            print(f"FAIL {src}: anchor matched {n}x:\n{old[:160]}")
            sys.exit(1)
        text = text.replace(old, new)
    open(src, "w").write(text)
    print(f"patched {src} ({len(subs)} edits)")

# ---- lsfg_vk.h: declare CreateHostImage ----
patch("/tmp/lsfg-src/lsfg_vk.h", [
    ("Image CreateImage(const Device& device, const VkImageCreateInfo& info);",
     "Image CreateImage(const Device& device, const VkImageCreateInfo& info);\n"
     "Image CreateHostImage(const Device& device, const VkImageCreateInfo& info, void** mapped);"),
])

# ---- lsfg_vk.cpp: implement CreateHostImage (before CreateUploadBuffer) ----
patch("/tmp/lsfg-src/lsfg_vk.cpp", [
    ("Buffer CreateUploadBuffer(const Device& device, VkDeviceSize size, VkBufferUsageFlags usage)",
     "/* the game (M3d): an image in host-visible memory with its mapping returned, so the module\n"
     " * can CPU-copy the game's buffers in and the generated frame out. */\n"
     "Image CreateHostImage(const Device& device, const VkImageCreateInfo& info, void** mapped)\n"
     "{\n"
     "\tif (!device.Ok())\n"
     "\t\treturn {};\n"
     "\tVmaAllocationCreateInfo aci = {};\n"
     "\taci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;\n"
     "\taci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;\n"
     "\tVkImage image = VK_NULL_HANDLE;\n"
     "\tVmaAllocation allocation = VK_NULL_HANDLE;\n"
     "\tVmaAllocationInfo vma_info = {};\n"
     "\tconst VkResult res = vmaCreateImage(device.allocator, &info, &aci, &image, &allocation, &vma_info);\n"
     "\tif (res != VK_SUCCESS)\n"
     "\t{\n"
     "\t\tdevice.Fail(\"vmaCreateImage host-visible \" + std::to_string(info.extent.width) + \"x\" +\n"
     "\t\t\t\t\t\tstd::to_string(info.extent.height) + \" format \" +\n"
     "\t\t\t\t\t\tstd::to_string(static_cast<int>(info.format)),\n"
     "\t\t\tres);\n"
     "\t\treturn {};\n"
     "\t}\n"
     "\tif (mapped)\n"
     "\t\t*mapped = vma_info.pMappedData;\n"
     "\treturn Image(device.allocator, image, allocation);\n"
     "}\n\n"
     "Buffer CreateUploadBuffer(const Device& device, VkDeviceSize size, VkBufferUsageFlags usage)"),
])

# ---- lsfg_common.cpp: CreateChainImage gains a mapped out-param; LsfgImage gains host_visible ----
patch("/tmp/lsfg-src/lsfg_common.cpp", [
    ("Image CreateChainImage(const Device& device, VkExtent2D extent, VkFormat format, VkImageUsageFlags usage)\n"
     "\t{",
     "Image CreateChainImage(const Device& device, VkExtent2D extent, VkFormat format, VkImageUsageFlags usage,\n"
     "\t                       void** mapped = nullptr)\n"
     "\t{"),
    ("\t\timage_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;\n"
     "\t\treturn CreateImage(device, image_ci);",
     "\t\timage_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;\n"
     "\t\treturn mapped ? CreateHostImage(device, image_ci, mapped) : CreateImage(device, image_ci);"),
    ("LsfgImage::LsfgImage(const Device& device, VkExtent2D extent_, VkFormat format_, VkImageUsageFlags usage)\n"
     "\t: extent{std::max(1u, extent_.width), std::max(1u, extent_.height)}\n"
     "\t, format{format_}\n"
     "{\n"
     "\timage = CreateChainImage(device, extent, format, usage);",
     "LsfgImage::LsfgImage(const Device& device, VkExtent2D extent_, VkFormat format_, VkImageUsageFlags usage,\n"
     "\t                   bool host_visible)\n"
     "\t: extent{std::max(1u, extent_.width), std::max(1u, extent_.height)}\n"
     "\t, format{format_}\n"
     "{\n"
     "\timage = host_visible ? CreateChainImage(device, extent, format, usage, &host_mapped)\n"
     "\t                     : CreateChainImage(device, extent, format, usage);"),
])

# ---- lsfg_common.h: LsfgImage's ctor flag, mapped member, accessor ----
patch("/tmp/lsfg-src/lsfg_common.h", [
    ("\tLsfgImage(const Device& device, VkExtent2D extent_, VkFormat format = LSFG_DEFAULT_FORMAT,\n"
     "\t\tVkImageUsageFlags usage = LSFG_DEFAULT_USAGE);",
     "\tLsfgImage(const Device& device, VkExtent2D extent_, VkFormat format = LSFG_DEFAULT_FORMAT,\n"
     "\t\tVkImageUsageFlags usage = LSFG_DEFAULT_USAGE, bool host_visible = false);"),
    ("\tvoid SetLayout(VkImageLayout new_layout) { layout = new_layout; }",
     "\tvoid SetLayout(VkImageLayout new_layout) { layout = new_layout; }\n"
     "\t[[nodiscard]] void* Mapped() const { return host_mapped; } /* the game: host-visible patch */"),
    ("\tVkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};",
     "\tVkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};\n"
     "\tvoid* host_mapped = nullptr; /* the game: host-visible patch */"),
])

# ---- lsfg_chain.cpp: the input frames become host-visible ----
patch("/tmp/lsfg-src/lsfg_chain.cpp", [
    ("        image = LsfgImage(device, extent, format,\n"
     "                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |\n"
     "                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);",
     "        image = LsfgImage(device, extent, format,\n"
     "                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |\n"
     "                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,\n"
     "                          /* the game: host-visible, the module CPU-copies the game's frames in */ true);"),
])

# ---- lsfg_backend.cpp/h: the output image becomes host-visible + mapped accessors ----
patch("/tmp/lsfg-src/lsfg_backend.cpp", [
    ("\tm_output = std::make_unique<LsfgImage>(m_device, extent, kOutputFormat,\n"
     "\t\tVK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);",
     "\tm_output = std::make_unique<LsfgImage>(m_device, extent, kOutputFormat,\n"
     "\t\tVK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,\n"
     "\t\t/* the game: host-visible, the module CPU-copies the generated frame out */ true);"),
    ("VkImage Backend::OutputImage() const\n"
     "{\n"
     "\treturn m_output ? m_output->Handle() : VK_NULL_HANDLE;\n"
     "}",
     "VkImage Backend::OutputImage() const\n"
     "{\n"
     "\treturn m_output ? m_output->Handle() : VK_NULL_HANDLE;\n"
     "}\n\n"
     "/* the game (M3d): the CPU-mapped memory of the current frame image and of the output image */\n"
     "void* Backend::FrameMapped() const\n"
     "{\n"
     "\treturn m_chain ? m_chain->Input(m_count).Mapped() : nullptr;\n"
     "}\n\n"
     "void* Backend::OutputMapped() const\n"
     "{\n"
     "\treturn m_output ? m_output->Mapped() : nullptr;\n"
     "}"),
])
patch("/tmp/lsfg-src/lsfg_backend.h", [
    ("\tVkImage OutputImage() const;",
     "\tVkImage OutputImage() const;\n"
     "\tvoid* FrameMapped() const;  /* the game: the current frame image's CPU mapping */\n"
     "\tvoid* OutputMapped() const; /* the game: the output image's CPU mapping */"),
])

print("host-visible patches applied: frames + output CPU-mapped, accessors added")
