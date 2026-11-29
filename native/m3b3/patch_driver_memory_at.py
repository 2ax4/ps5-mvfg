#!/usr/bin/env python3
"""patch_driver_memory_at.py - the game M3d zero-copy: a C entry point (the driver is linked into the
module, so no Vulkan extension plumbing is needed) that wraps an EXISTING direct-memory mapping
- already mapped for the CPU and the GPU by its owner, e.g. a display buffer the m2r injector
registered - as a VkDeviceMemory:

  VkResult ps5vk_gta6_memory_at(VkDevice device, void *address, uint64_t bytes, VkDeviceMemory *out);

Images bound to it (vkBindImageMemory, offset 0) live AT that address: LSFG's frame images become
our real-frame display buffers and its outputs our generated-frame ones, so the module's CPU
copies of the generated and the real frame go away. The memory is borrowed: freeing it (start -1
with an address) neither unmaps nor releases anything.

Idempotent. Run in WSL:  python3 -I patch_driver_memory_at.py ~/ps5hb-vk120/driver/ps5vk_memory.c
"""
import os
import sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_memory.c")
text = open(path).read()
TAG = "the game bring-up (M3d zero-copy)"
if TAG in text:
    print(f"{path}: already patched")
    sys.exit(0)

release_old = "   ps5vk_direct_mapping_destroy(&memory->direct);\n   vk_device_memory_destroy(&device->vk, allocator, &memory->vk);\n"
release_new = ("   /* " + TAG + ": a borrowed mapping (start -1 with an address, ps5vk_gta6_memory_at)\n"
               "    * belongs to someone else - nothing to unmap or release */\n"
               "   if (!(memory->direct.start < 0 && memory->direct.address != NULL))\n"
               "      ps5vk_direct_mapping_destroy(&memory->direct);\n"
               "   vk_device_memory_destroy(&device->vk, allocator, &memory->vk);\n")
if text.count(release_old) != 1:
    sys.exit(f"FAIL {path}: release anchor matched {text.count(release_old)}x")
text = text.replace(release_old, release_new)

text += r'''
/* the game bring-up (M3d zero-copy): a VkDeviceMemory that IS an existing direct-memory mapping
 * (mapped for the CPU and the GPU by its owner, e.g. a registered display buffer). An image bound
 * to it at offset 0 lives at that address. Borrowed: ps5vk_device_memory_release leaves it alone. */
VkResult
ps5vk_gta6_memory_at(VkDevice _device, void *address, uint64_t bytes, VkDeviceMemory *pMemory)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   if (device == NULL || address == NULL || bytes == 0 || pMemory == NULL)
      return VK_ERROR_INITIALIZATION_FAILED;
   const VkMemoryAllocateInfo info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = bytes,
      .memoryTypeIndex = 0,
   };
   if (p_atomic_inc_return(&device->memory_allocation_count) > PS5VK_MAX_MEMORY_ALLOCATIONS) {
      p_atomic_dec(&device->memory_allocation_count);
      return VK_ERROR_TOO_MANY_OBJECTS;
   }
   struct ps5vk_device_memory *const memory =
      vk_device_memory_create(&device->vk, &info, NULL, sizeof(*memory));
   if (!memory) {
      p_atomic_dec(&device->memory_allocation_count);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   memory->direct = (struct ps5vk_direct_mapping){.start = -1, .bytes = (size_t)bytes, .address = address};
   *pMemory = ps5vk_device_memory_to_handle(memory);
   return VK_SUCCESS;
}
'''
open(path, "w").write(text)
print(f"patched {path}: ps5vk_gta6_memory_at (borrowed device memory)")
