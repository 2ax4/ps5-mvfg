#!/usr/bin/env python3
"""patch_lsfg_output_tiled.py - the game M3d: give LSFG's output image COLOR_ATTACHMENT usage, so
ps5vk stores it tiled (ps5vk_image_storage: tiled iff COLOR_ATTACHMENT or depth usage) - the same
64KB_R_X layout the frame images take the game's frames in and our display buffers carry. The
generate pass's imageStore then writes the display layout directly (ps5vk's storage descriptor
is the sampled image descriptor's first eight words, so it carries the tiled swizzle mode), and
the module's copy-out is a plain memcpy instead of ps5vk's ~50 ms CPU linear->tiled copy
(run 224709).

Run AFTER patch_lsfg_host.py on the /tmp work copy; setup.sh runs it unless
G6_OUTPUT_LINEAR=1. The module detects the tiling itself (the output's 2 MiB alignment)."""
import sys

path = "/tmp/lsfg-src/lsfg_backend.cpp"
old = ("\t\tVK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,\n"
       "\t\t/* the game: host-visible, the module CPU-copies the generated frame out */ true);")
new = ("\t\tVK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |\n"
       "\t\t\tVK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT /* the game: tiled, the display buffers' layout */,\n"
       "\t\t/* the game: host-visible, the module CPU-copies the generated frame out */ true);")
text = open(path).read()
n = text.count(old)
if n != 1:
    sys.exit(f"FAIL {path}: anchor matched {n}x (run patch_lsfg_host.py first)")
open(path, "w").write(text.replace(old, new))
print(f"patched {path}: the output image is tiled (COLOR_ATTACHMENT usage)")
