#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
/*
 * PS5 Vulkan driver - device memory on direct memory.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Milestone 5 Phase B3 (docs/M5_PHASE_B.md). Each VkDeviceMemory is one
 * direct-memory allocation, mapped for the CPU and the GPU at once, as the
 * runner and ps5-opengl map every GPU-visible allocation. The mapping lasts as
 * long as the memory: the GPU uses the same virtual addresses, and memory is
 * host-coherent, so vkMapMemory is only a view of it and flushing does
 * nothing.
 *
 * Shaders combine 32-bit pointers with a fixed address high word, so every
 * mapping must lie inside that word's 4 GiB window; allocations the kernel
 * places elsewhere fail with VK_ERROR_OUT_OF_DEVICE_MEMORY
 * (ps5vk_direct_memory.c).
 */

#include "ps5vk_private.h"

#include <assert.h>

#include "util/u_atomic.h"
#include "vk_alloc.h"
#include "vk_util.h"

/* The alignment ps5-opengl gives render allocations (PS5_RENDER_ALIGNMENT).
 * Allocations of at least that size get it, so resources that need it can be
 * bound at aligned offsets; smaller ones are page aligned. */
#define PS5VK_LARGE_ALIGNMENT UINT64_C(0x200000)

static void
ps5vk_device_memory_release(struct ps5vk_device *device, struct ps5vk_device_memory *memory,
                            const VkAllocationCallbacks *allocator)
{
   /* the game bring-up (M3d zero-copy): a borrowed mapping (start -1 with an address, ps5vk_gta6_memory_at)
    * belongs to someone else - nothing to unmap or release */
   if (!(memory->direct.start < 0 && memory->direct.address != NULL))
      ps5vk_direct_mapping_destroy(&memory->direct);
   vk_device_memory_destroy(&device->vk, allocator, &memory->vk);
   p_atomic_dec(&device->memory_allocation_count);
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_AllocateMemory(VkDevice _device, const VkMemoryAllocateInfo *pAllocateInfo,
                     const VkAllocationCallbacks *pAllocator, VkDeviceMemory *pMemory)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   /* Valid usage: an existing type, and this device has one. */
   assert(pAllocateInfo->memoryTypeIndex == 0);

   /* pcsx2-vk (vk-285-66): with PS5VK_WIDE_MEMORY the heap is the pool. */
   const uint64_t ceiling = ps5vk_wide_memory() && sceKernelGetDirectMemorySize() > 0
                               ? (uint64_t)sceKernelGetDirectMemorySize()
                               : PS5VK_ADDRESS_WINDOW_BYTES;
   if (pAllocateInfo->allocationSize > ceiling)
      return vk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   const uint64_t bytes = align64(pAllocateInfo->allocationSize, PS5VK_DIRECT_PAGE_BYTES);
   const uint64_t alignment =
      bytes >= PS5VK_LARGE_ALIGNMENT ? PS5VK_LARGE_ALIGNMENT : PS5VK_DIRECT_PAGE_BYTES;

   if (p_atomic_inc_return(&device->memory_allocation_count) > PS5VK_MAX_MEMORY_ALLOCATIONS) {
      p_atomic_dec(&device->memory_allocation_count);
      return vk_error(device, VK_ERROR_TOO_MANY_OBJECTS);
   }
   struct ps5vk_device_memory *const memory =
      vk_device_memory_create(&device->vk, pAllocateInfo, pAllocator, sizeof(*memory));
   if (!memory) {
      p_atomic_dec(&device->memory_allocation_count);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   const int32_t result =
      ps5vk_direct_mapping_create_device(&memory->direct, (size_t)bytes, (size_t)alignment);
   { /* the game (13.00 devmem log) */
      static int g_dm_log;
      if (g_dm_log < 24) {
         g_dm_log++;
         char b[256];
         int n = snprintf(b, sizeof(b),
            "AllocateMemory: size=%llu bytes=%llu ceiling=%llu wide=%d dms=%lld map_result=0x%08x addr=%p\n",
            (unsigned long long)pAllocateInfo->allocationSize, (unsigned long long)bytes,
            (unsigned long long)ceiling, (int)ps5vk_wide_memory(),
            (long long)sceKernelGetDirectMemorySize(), (unsigned)result, memory->direct.address);
         int fd = open("/data/gta6-devmem.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
         if (fd >= 0) { (void)!write(fd, b, (size_t)n); close(fd); }
      }
   }
   if (result != 0) {
      ps5vk_device_memory_release(device, memory, pAllocator);
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "%" PRIu64 " bytes of direct memory could not be mapped in the address "
                       "window: 0x%08x", bytes, (unsigned)result);
   }

   *pMemory = ps5vk_device_memory_to_handle(memory);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_FreeMemory(VkDevice _device, VkDeviceMemory _memory, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   VK_FROM_HANDLE(ps5vk_device_memory, memory, _memory);
   if (memory)
      ps5vk_device_memory_release(device, memory, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_GetDeviceMemoryCommitment(VkDevice _device, VkDeviceMemory _memory,
                                VkDeviceSize *pCommittedMemoryInBytes)
{
   (void)_device;
   VK_FROM_HANDLE(ps5vk_device_memory, memory, _memory);
   /* The whole allocation is committed: ps5vk_AllocateMemory maps it into the
    * address window in one piece, and nothing here allocates lazily
    * (VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT is not reported). */
   *pCommittedMemoryInBytes = memory->vk.size;
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_MapMemory2(VkDevice _device, const VkMemoryMapInfo *pMemoryMapInfo, void **ppData)
{
   (void)_device;
   VK_FROM_HANDLE(ps5vk_device_memory, memory, pMemoryMapInfo->memory);
   /* VK_MEMORY_MAP_PLACED_BIT_EXT needs VK_EXT_map_memory_placed, which is not
    * exposed; valid usage leaves offset and size inside the allocation. */
   assert(pMemoryMapInfo->flags == 0);
   assert(pMemoryMapInfo->offset < memory->vk.size);
   *ppData = (uint8_t *)memory->direct.address + pMemoryMapInfo->offset;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_UnmapMemory2(VkDevice _device, const VkMemoryUnmapInfo *pMemoryUnmapInfo)
{
   (void)_device;
   (void)pMemoryUnmapInfo;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_FlushMappedMemoryRanges(VkDevice _device, uint32_t memoryRangeCount,
                              const VkMappedMemoryRange *pMemoryRanges)
{
   (void)_device;
   (void)memoryRangeCount;
   (void)pMemoryRanges;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_InvalidateMappedMemoryRanges(VkDevice _device, uint32_t memoryRangeCount,
                                   const VkMappedMemoryRange *pMemoryRanges)
{
   (void)_device;
   (void)memoryRangeCount;
   (void)pMemoryRanges;
   return VK_SUCCESS;
}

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
