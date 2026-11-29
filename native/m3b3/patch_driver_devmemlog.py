#!/usr/bin/env python3
"""patch_driver_devmemlog.py - the game 13.00: log WHY device-memory allocation fails.

Backend::Create fails with VK_ERROR_OUT_OF_DEVICE_MEMORY on the first host-visible 4K image, even with
wide memory on. The driver's reason code goes to vk_errorf (no visible sink in the game). This adds a
fd-level log of each ps5vk_AllocateMemory: the requested size, the ceiling, wide-memory flag,
sceKernelGetDirectMemorySize(), and the mapping result -> /data/gta6-devmem.txt (first 24 calls).

Idempotent. Run in WSL:  python3 -I patch_driver_devmemlog.py ~/ps5hb-vk120/driver/ps5vk_memory.c
"""
import os
import sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_memory.c")
text = open(path).read()
TAG = "the game (13.00 devmem log)"
if TAG in text:
    print(f"{path}: already patched")
    sys.exit(0)

anchor = ("   const int32_t result =\n"
          "      ps5vk_direct_mapping_create_device(&memory->direct, (size_t)bytes, (size_t)alignment);\n")
inject = anchor + (
    "   { /* " + TAG + " */\n"
    "      static int g_dm_log;\n"
    "      if (g_dm_log < 24) {\n"
    "         g_dm_log++;\n"
    "         char b[256];\n"
    "         int n = snprintf(b, sizeof(b),\n"
    "            \"AllocateMemory: size=%llu bytes=%llu ceiling=%llu wide=%d dms=%lld map_result=0x%08x addr=%p\\n\",\n"
    "            (unsigned long long)pAllocateInfo->allocationSize, (unsigned long long)bytes,\n"
    "            (unsigned long long)ceiling, (int)ps5vk_wide_memory(),\n"
    "            (long long)sceKernelGetDirectMemorySize(), (unsigned)result, memory->direct.address);\n"
    "         int fd = open(\"/data/gta6-devmem.txt\", O_WRONLY | O_CREAT | O_APPEND, 0777);\n"
    "         if (fd >= 0) { (void)!write(fd, b, (size_t)n); close(fd); }\n"
    "      }\n"
    "   }\n")

if text.count(anchor) != 1:
    sys.exit(f"FAIL {path}: anchor matched {text.count(anchor)}x")
text = text.replace(anchor, inject)

# make sure the fd headers are present
if "#include <fcntl.h>" not in text:
    text = "#include <fcntl.h>\n#include <unistd.h>\n#include <stdio.h>\n" + text

open(path, "w").write(text)
print(f"patched {path}: ps5vk_AllocateMemory logs to /data/gta6-devmem.txt")
