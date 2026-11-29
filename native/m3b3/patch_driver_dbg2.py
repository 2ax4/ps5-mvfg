#!/usr/bin/env python3
"""Add entry markers (e1/e2/e3) to the instrumented ps5vk driver, before the existing c1..c7.
Same rules: every anchor must match exactly once."""
import os
import sys

def patch(path, subs):
    text = open(path).read()
    for old, new in subs:
        n = text.count(old)
        if n != 1:
            print(f"FAIL {path}: anchor matched {n}x (need 1):\n{old[:120]}")
            sys.exit(1)
        text = text.replace(old, new)
    open(path, "w").write(text)
    print(f"patched {path} with {len(subs)} markers")

M = '   fprintf(stderr, "[dbg] %s\\n"); fflush(stderr);\n'

subs = [
    # e1: public API entry (first line of the function body)
    ("   VK_FROM_HANDLE(ps5vk_device, device, _device);\n   /* There is no pipeline cache: every pipeline compiles. */",
     "   VK_FROM_HANDLE(ps5vk_device, device, _device);\n" + (M % "e1 vkCreateComputePipelines") +
     "   /* There is no pipeline cache: every pipeline compiles. */"),
    # e2: per-pipeline create entered
    ("   struct ps5vk_pipeline *const pipeline =\n      vk_object_zalloc(&device->vk, allocator, sizeof(*pipeline), VK_OBJECT_TYPE_PIPELINE);",
     (M % "e2 create enter") +
     "   struct ps5vk_pipeline *const pipeline =\n      vk_object_zalloc(&device->vk, allocator, sizeof(*pipeline), VK_OBJECT_TYPE_PIPELINE);"),
    # e3: the pipeline object allocated
    ("   if (!pipeline)\n      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);",
     "   if (!pipeline)\n      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);\n" + (M % "e3 object alloc")),
]
patch(os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_compute.c"), subs)
print("entry markers e1-e3 added")
