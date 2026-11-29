#!/usr/bin/env python3
"""patch_driver_gpuwait.py - the game M3d: the driver's in-stream barrier ON by default
(driver/ps5vk_device.c). It is what makes each compute dispatch end with a cache barrier
(commit 8238634: RELEASE_MEM event 45 with GLV_INV | GL1_INV, then the fence wait) - without it
a later LSFG pass samples stale L1 lines of an image an earlier pass stored, and the generated
frame warps wherever the picture moves (measured on this Pro: 18% of pixels >16 off without,
<0.2% with). PS5SX2 turns it on through PS5VK_LIVE_DIR + the vk_gpuwait flag file, but the
title ignores setenv, so here the default flips: on unless PS5VK_GPU_WAIT=0.

Idempotent. Run in WSL:  python3 -I patch_driver_gpuwait.py ~/ps5hb-vk120/driver/ps5vk_device.c
"""
import os
import sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_device.c")
text = open(path).read()
TAG = "the game bring-up (M3d gpu-wait default)"
if TAG in text:
    print(f"{path}: already patched")
    sys.exit(0)
old = ("   const bool gpu_wait_asked = gpu_wait != NULL && gpu_wait[0] != '\\0' && strcmp(gpu_wait, \"0\") != 0;\n")
new = ("   /* " + TAG + ": the title ignores setenv, so the in-stream barrier\n"
       "    * (and with it the compute passes' cache wait, 8238634) is on unless PS5VK_GPU_WAIT=0. */\n"
       "   const bool gpu_wait_asked = gpu_wait == NULL || gpu_wait[0] == '\\0' || strcmp(gpu_wait, \"0\") != 0;\n")
n = text.count(old)
if n != 1:
    sys.exit(f"FAIL {path}: anchor matched {n}x")
open(path, "w").write(text.replace(old, new))
print(f"patched {path}: in-stream barrier on by default")
