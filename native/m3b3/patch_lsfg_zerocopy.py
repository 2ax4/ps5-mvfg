#!/usr/bin/env python3
"""patch_lsfg_zerocopy.py - the game M3d zero-copy: LSFG's two frame images and two output images can
live IN our registered display buffers (memory from the driver's ps5vk_gta6_memory_at, handed over
in lsfg::g_bind_frames / g_bind_outputs before Backend::Create):
  - frames[i] bound to the real-frame buffer of pair i: the module's copy-in writes the game's frame
    straight into what it then flips (no second copy of the real frame);
  - output target 0/1 bound to the generated-frame buffers: frame `count` generates into target
    count & 1, so the GPU writes the generated frame where the display reads it (no copy-out, no
    output flush). Input(count) and target count & 1 are the same pair by construction.
Unset slots keep the old images (VMA, host-visible), so the module can fall back.
Run AFTER patch_lsfg_host.py and patch_lsfg_output_tiled.py on the /tmp work copy."""
import sys


def patch(path, subs):
    text = open(path).read()
    for old, new in subs:
        n = text.count(old)
        if n != 1:
            sys.exit(f"FAIL {path}: anchor matched {n}x:\n{old[:200]}")
        text = text.replace(old, new)
    open(path, "w").write(text)
    print(f"patched {path} ({len(subs)} edits)")


S = "/tmp/lsfg-src/"

patch(S + "lsfg_vk.h", [
    ("Image CreateHostImage(const Device& device, const VkImageCreateInfo& info, void** mapped);",
     "Image CreateHostImage(const Device& device, const VkImageCreateInfo& info, void** mapped);\n"
     "/* the game zero-copy: an image bound at offset 0 to memory someone else owns (a display buffer) */\n"
     "Image CreateBoundImage(const Device& device, const VkImageCreateInfo& info, VkDeviceMemory memory);\n"
     "/* the game zero-copy: set by the module before Backend::Create; VK_NULL_HANDLE = the old image */\n"
     "extern VkDeviceMemory g_bind_frames[2];\n"
     "extern VkDeviceMemory g_bind_outputs[2];"),
])

patch(S + "lsfg_vk.cpp", [
    # a bound image has no VMA allocation and lives for the process: nothing to free
    ("\tif (image != VK_NULL_HANDLE)\n\t\tvmaDestroyImage(allocator, image, allocation);",
     "\tif (image != VK_NULL_HANDLE && allocation != VK_NULL_HANDLE) /* the game: bound images are kept */\n"
     "\t\tvmaDestroyImage(allocator, image, allocation);"),
    ("Buffer CreateUploadBuffer(const Device& device, VkDeviceSize size, VkBufferUsageFlags usage)",
     "VkDeviceMemory g_bind_frames[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};\n"
     "VkDeviceMemory g_bind_outputs[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};\n\n"
     "Image CreateBoundImage(const Device& device, const VkImageCreateInfo& info, VkDeviceMemory memory)\n"
     "{\n"
     "\tif (!device.Ok())\n"
     "\t\treturn {};\n"
     "\tVkImage image = VK_NULL_HANDLE;\n"
     "\tVkResult res = vkCreateImage(device.device, &info, nullptr, &image);\n"
     "\tif (res == VK_SUCCESS)\n"
     "\t\tres = vkBindImageMemory(device.device, image, memory, 0);\n"
     "\tif (res != VK_SUCCESS)\n"
     "\t{\n"
     "\t\tdevice.Fail(\"zero-copy image in a display buffer \" + std::to_string(info.extent.width) + \"x\" +\n"
     "\t\t\t\t\t\tstd::to_string(info.extent.height),\n"
     "\t\t\tres);\n"
     "\t\treturn {};\n"
     "\t}\n"
     "\treturn Image(device.allocator, image, VK_NULL_HANDLE);\n"
     "}\n\n"
     "Buffer CreateUploadBuffer(const Device& device, VkDeviceSize size, VkBufferUsageFlags usage)"),
])

patch(S + "lsfg_common.cpp", [
    ("\t                       void** mapped = nullptr)\n\t{",
     "\t                       void** mapped = nullptr, VkDeviceMemory bind = VK_NULL_HANDLE)\n\t{"),
    ("\t\treturn mapped ? CreateHostImage(device, image_ci, mapped) : CreateImage(device, image_ci);",
     "\t\tif (bind != VK_NULL_HANDLE) /* the game zero-copy */\n"
     "\t\t\treturn CreateBoundImage(device, image_ci, bind);\n"
     "\t\treturn mapped ? CreateHostImage(device, image_ci, mapped) : CreateImage(device, image_ci);"),
    ("LsfgImage::LsfgImage(const Device& device, VkExtent2D extent_, VkFormat format_, VkImageUsageFlags usage,\n"
     "\t                   bool host_visible)",
     "LsfgImage::LsfgImage(const Device& device, VkExtent2D extent_, VkFormat format_, VkImageUsageFlags usage,\n"
     "\t                   bool host_visible, VkDeviceMemory bind)"),
    ("\timage = host_visible ? CreateChainImage(device, extent, format, usage, &host_mapped)\n"
     "\t                     : CreateChainImage(device, extent, format, usage);",
     "\timage = bind != VK_NULL_HANDLE ? CreateChainImage(device, extent, format, usage, nullptr, bind)\n"
     "\t      : host_visible            ? CreateChainImage(device, extent, format, usage, &host_mapped)\n"
     "\t                                : CreateChainImage(device, extent, format, usage);"),
])

patch(S + "lsfg_common.h", [
    ("\t\tVkImageUsageFlags usage = LSFG_DEFAULT_USAGE, bool host_visible = false);",
     "\t\tVkImageUsageFlags usage = LSFG_DEFAULT_USAGE, bool host_visible = false,\n"
     "\t\tVkDeviceMemory bind = VK_NULL_HANDLE /* the game zero-copy */);"),
])

patch(S + "lsfg_chain.cpp", [
    ("    for (auto& image : frames) {\n        image = LsfgImage(device, extent, format,",
     "    for (size_t fi = 0; fi < frames.size(); ++fi) {\n        auto& image = frames[fi];\n"
     "        image = LsfgImage(device, extent, format,"),
    ("/* the game: host-visible, the module CPU-copies the game's frames in */ true);",
     "/* the game: host-visible, the module CPU-copies the game's frames in */ true,\n"
     "                          /* the game zero-copy */ fi < 2 ? g_bind_frames[fi] : VK_NULL_HANDLE);"),
])

USAGE = ("\t\tVK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |\n"
         "\t\t\tVK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT /* the game: tiled, the display buffers' layout */,\n")
patch(S + "lsfg_backend.cpp", [
    ("\t\t/* the game: host-visible, the module CPU-copies the generated frame out */ true);\n"
     "\tif (m_device.Ok())\n"
     "\t\tm_chain->SetTarget(m_device, 1, 0, 0, m_output->View());",
     "\t\t/* the game: host-visible, the module CPU-copies the generated frame out */ true, g_bind_outputs[0]);\n"
     "\tif (m_device.Ok())\n"
     "\t\tm_chain->SetTarget(m_device, 1, 0, 0, m_output->View());\n"
     "\t/* the game zero-copy: a second output (target 1) in the other generated-frame display buffer */\n"
     "\tif (m_device.Ok() && g_bind_outputs[1] != VK_NULL_HANDLE)\n"
     "\t{\n"
     "\t\tm_output2 = std::make_unique<LsfgImage>(m_device, extent, kOutputFormat,\n" + USAGE +
     "\t\t\ttrue, g_bind_outputs[1]);\n"
     "\t\tif (m_device.Ok())\n"
     "\t\t\tm_chain->SetTarget(m_device, 1, 0, 1, m_output2->View());\n"
     "\t}"),
    ("\tm_chain->DispatchGeneration(cmdbuf, count, 1, 0, 0, m_output->Handle(), m_output->Extent());\n"
     "\tm_output->SetLayout(VK_IMAGE_LAYOUT_GENERAL);",
     "\t/* the game zero-copy: frame `count` generates into target count & 1 - the display buffer pair it\n"
     "\t * shares with Input(count) */\n"
     "\tconst bool second = m_output2 && (count & 1);\n"
     "\tLsfgImage& out = second ? *m_output2 : *m_output;\n"
     "\tm_chain->DispatchGeneration(cmdbuf, count, 1, 0, second ? 1u : 0u, out.Handle(), out.Extent());\n"
     "\tout.SetLayout(VK_IMAGE_LAYOUT_GENERAL);"),
    ("\tm_output.reset();", "\tm_output.reset();\n\tm_output2.reset();"),
])

patch(S + "lsfg_backend.h", [
    ("\tstd::unique_ptr<LsfgImage> m_output;",
     "\tstd::unique_ptr<LsfgImage> m_output;\n"
     "\tstd::unique_ptr<LsfgImage> m_output2; /* the game zero-copy: target 1 */"),
    ("\tvoid* FrameMapped() const;  /* the game: the current frame image's CPU mapping */",
     "\tvoid* FrameMapped() const;  /* the game: the current frame image's CPU mapping */\n"
     "\tu64 FrameCount() const { return m_count; } /* the game zero-copy: the next Record's count */\n"
     "\tbool TwoTargets() const { return m_output2 != nullptr; } /* the game zero-copy */"),
])
print("zero-copy patches applied")
