#!/usr/bin/env python3
"""patch_lsfg_frames_devlocal.py - the game M3d A/B: put the chain's frame images back in
device-local memory, as PS5SX2 (where LSFG runs fine) has them: VMA_MEMORY_USAGE_GPU_ONLY,
not mapped. Everything else from patch_lsfg_host.py stays (the output image is still
host-visible; FrameMapped() then returns nullptr and the module skips its copy-in).

Why: the hung dispatch is the mipmaps pass (run 220429), and the frame image it samples
(4K, tiled 64KB_R_X) is the one pass-0 input the the game build changed.

Run AFTER patch_lsfg_host.py, on the /tmp work copy. setup.sh runs it when
G6_FRAMES_DEVICE_LOCAL=1."""
import sys

path = "/tmp/lsfg-src/lsfg_chain.cpp"
old = "/* the game: host-visible, the module CPU-copies the game's frames in */ true);"
new = "/* the game A/B: device-local, as PS5SX2 has them (no copy-in) */ false);"
text = open(path).read()
n = text.count(old)
if n != 1:
    sys.exit(f"FAIL {path}: anchor matched {n}x (run patch_lsfg_host.py first)")
open(path, "w").write(text.replace(old, new))
print(f"patched {path}: frame images device-local (A/B)")
