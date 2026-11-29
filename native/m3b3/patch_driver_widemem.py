#!/usr/bin/env python3
"""patch_driver_widemem.py - the game 13.00: make PS5VK_WIDE_MEMORY default ON.

Backend::Create failed on 13.00 with VK_ERROR_OUT_OF_DEVICE_MEMORY on the first host-visible 4K image
(gta6-lsfg-err.txt). With wide memory OFF the driver's device memory must fit a 4 GiB window, which the
game already fills on 13.00; wide memory lets device memory use the whole direct-memory pool (anywhere
the GPU reaches). The title ignores setenv, so the env default has to be patched, exactly like the
gpu-wait default. ON unless PS5VK_WIDE_MEMORY=0.

Idempotent. Run in WSL:  python3 -I patch_driver_widemem.py ~/ps5hb-vk120/driver/ps5vk_direct_memory.c
"""
import os
import sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_direct_memory.c")
text = open(path).read()
TAG = "the game (13.00 wide-memory default)"
if TAG in text:
    print(f"{path}: already patched")
    sys.exit(0)

old = '      const char *const value = getenv("PS5VK_WIDE_MEMORY");\n' \
      '      wide = value != NULL && value[0] != \'\\0\' && strcmp(value, "0") != 0;\n'
new = '      const char *const value = getenv("PS5VK_WIDE_MEMORY");\n' \
      '      /* ' + TAG + ': the title ignores setenv and the 4 GiB window can\'t hold LSFG\'s\n' \
      '       * images on 13.00, so wide memory is ON unless PS5VK_WIDE_MEMORY=0. */\n' \
      '      wide = value == NULL || value[0] == \'\\0\' || strcmp(value, "0") != 0;\n'

if text.count(old) != 1:
    sys.exit(f"FAIL {path}: anchor matched {text.count(old)}x")
text = text.replace(old, new)
open(path, "w").write(text)
print(f"patched {path}: PS5VK_WIDE_MEMORY defaults ON")
