#!/usr/bin/env python3
"""patch_driver_gta6rawview.py - the game motion-vector view (2026-11-28): sample the GAME's own textures.

The game's motion vectors and depth (HANDOFF item 44) are DCC- / HTILE-compressed render targets; only a read through
the game's own 32-byte image descriptor (which carries the compression metadata address) gives their values. ps5vk
builds every image descriptor itself from the bound view when a draw or dispatch is recorded
(ps5vk_cmd_buffer_shader_resources -> ps5vk_write_image_descriptor). This adds one exported function:
    void ps5vk_gta6_set_raw_view(VkImageView view, const uint32_t *words)  // 8 words, or NULL to drop the view
After it, any sampled or storage image entry recorded for that view carries those 8 words instead of the ones ps5vk
derives (a combined/bare sampled entry keeps ps5vk's sampler words 8-11). Up to 8 views; the module uses small dummy
images of the right formats as the handles. Recording only reads the table, so the words in effect are the ones set
before the dispatch is recorded.

Idempotent. Run in WSL:  python3 -I patch_driver_gta6rawview.py ~/ps5hb-vk120/driver/ps5vk_draw.c
"""
import os
import sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_draw.c")
text = open(path).read()
TAG = "the game (raw image views)"
if TAG in text:
    print(f"{path}: already patched")
    sys.exit(0)

anchor_fn = ("/* Shared by draws and dispatches: the compiler's per-set table ABI and push\n"
             " * constant pointers have the same layout in every shader stage. */\n")
anchor_storage = ("                  ps5vk_write_image_descriptor(image_descriptor, &sampled);\n"
                  "                  memcpy(descriptor, image_descriptor, PS5VK_STORAGE_IMAGE_DESCRIPTOR_BYTES);\n"
                  "                  continue;\n")
anchor_combined = ("                  ps5vk_write_image_descriptor(descriptor, &sampled);\n"
                   "                  continue;\n"
                   "               }\n"
                   "               if (written->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||\n")
for a in (anchor_fn, anchor_storage, anchor_combined):
    if text.count(a) != 1:
        sys.exit(f"FAIL {path}: anchor matched {text.count(a)}x:\n{a}")

code = (
    "/* " + TAG + ": views whose image descriptor is the caller's 8 words (patch_driver_gta6rawview.py) - the\n"
    " * module samples the game's compressed render targets through the game's own descriptors. */\n"
    "#define PS5VK_GTA6_RAW_VIEWS 8\n"
    "static struct {\n"
    "   VkImageView view;\n"
    "   uint32_t words[8];\n"
    "} ps5vk_gta6_raw_views[PS5VK_GTA6_RAW_VIEWS];\n"
    "\n"
    "void\n"
    "ps5vk_gta6_set_raw_view(VkImageView view, const uint32_t *words)\n"
    "{\n"
    "   if (view == VK_NULL_HANDLE)\n"
    "      return;\n"
    "   int slot = -1;\n"
    "   for (int i = 0; i < PS5VK_GTA6_RAW_VIEWS; i++)\n"
    "      if (ps5vk_gta6_raw_views[i].view == view) {\n"
    "         slot = i;\n"
    "         break;\n"
    "      }\n"
    "   if (words == NULL) {\n"
    "      if (slot >= 0)\n"
    "         ps5vk_gta6_raw_views[slot].view = VK_NULL_HANDLE;\n"
    "      return;\n"
    "   }\n"
    "   for (int i = 0; slot < 0 && i < PS5VK_GTA6_RAW_VIEWS; i++)\n"
    "      if (ps5vk_gta6_raw_views[i].view == VK_NULL_HANDLE)\n"
    "         slot = i;\n"
    "   if (slot < 0)\n"
    "      return;\n"
    "   memcpy(ps5vk_gta6_raw_views[slot].words, words, sizeof(ps5vk_gta6_raw_views[slot].words));\n"
    "   ps5vk_gta6_raw_views[slot].view = view;\n"
    "}\n"
    "\n"
    "static const uint32_t *\n"
    "ps5vk_gta6_raw_words(VkImageView view)\n"
    "{\n"
    "   if (view == VK_NULL_HANDLE)\n"
    "      return NULL;\n"
    "   for (int i = 0; i < PS5VK_GTA6_RAW_VIEWS; i++)\n"
    "      if (ps5vk_gta6_raw_views[i].view == view)\n"
    "         return ps5vk_gta6_raw_views[i].words;\n"
    "   return NULL;\n"
    "}\n"
    "\n"
)
storage_new = ("                  ps5vk_write_image_descriptor(image_descriptor, &sampled);\n"
               "                  memcpy(descriptor, image_descriptor, PS5VK_STORAGE_IMAGE_DESCRIPTOR_BYTES);\n"
               "                  { /* " + TAG + " */\n"
               "                     const uint32_t *raw = ps5vk_gta6_raw_words(written->view);\n"
               "                     if (raw)\n"
               "                        memcpy(descriptor, raw, 32);\n"
               "                  }\n"
               "                  continue;\n")
combined_new = ("                  ps5vk_write_image_descriptor(descriptor, &sampled);\n"
                "                  { /* " + TAG + ": the image half only; the sampler words 8-11 stay ps5vk's */\n"
                "                     const uint32_t *raw = ps5vk_gta6_raw_words(written->view);\n"
                "                     if (raw)\n"
                "                        memcpy(descriptor, raw, 32);\n"
                "                  }\n"
                "                  continue;\n"
                "               }\n"
                "               if (written->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||\n")
text = text.replace(anchor_fn, code + anchor_fn)
text = text.replace(anchor_storage, storage_new)
text = text.replace(anchor_combined, combined_new)
open(path, "w").write(text)
print(f"patched {path}: ps5vk_gta6_set_raw_view + the two descriptor writers")
