/*
 * PS5 Vulkan driver - GPU-visible direct memory.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Milestone 5 Phase B7 (docs/M5_PHASE_B.md). Every GPU-visible allocation of
 * the driver is direct memory as the test runner allocates it: VkDeviceMemory
 * (ps5vk_memory.c), the queue's submission buffer (ps5vk_queue.c), pipeline
 * stage workspaces (ps5vk_pipeline.c) and command buffers' register tables
 * (ps5vk_cmd_buffer.c). Each is type 12, mapped for CPU and GPU read and
 * write at one address, and must lie inside the address window.
 */

#include "ps5vk_private.h"

#include <assert.h>
#include <cpuid.h>
#include <immintrin.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "ps5vk_detile.h"
#include "util/log.h"

/* pcsx2-vk (vk-285-66): PS5VK_WIDE_MEMORY=1, read once (ps5vk_private.h). */
bool
ps5vk_wide_memory(void)
{
   static int wide = -1;
   if (wide < 0) {
      const char *const value = getenv("PS5VK_WIDE_MEMORY");
      /* the game (13.00 wide-memory default): the title ignores setenv and the 4 GiB window can't hold LSFG's
       * images on 13.00, so wide memory is ON unless PS5VK_WIDE_MEMORY=0. */
      wide = value == NULL || value[0] == '\0' || strcmp(value, "0") != 0;
   }
   return wide != 0;
}

/* pcsx2-vk (vk-285-66, upstream R88): the device memory region's granules, a
 * bit each, set while a mapping holds them; first fit, so freed ranges are used
 * again. The kernel has the last word: a mapping it puts elsewhere gives its
 * granules back at once. */
#define PS5VK_REGION_GRANULES                                                                      \
   ((uint32_t)(PS5VK_DEVICE_MEMORY_REGION_BYTES / PS5VK_DEVICE_MEMORY_GRANULE))
static uint64_t ps5vk_region_used[PS5VK_REGION_GRANULES / 64];
static pthread_mutex_t ps5vk_region_lock = PTHREAD_MUTEX_INITIALIZER;

static void
ps5vk_region_mark(uint32_t first, uint32_t count, bool used)
{
   for (uint32_t granule = first; granule < first + count; granule++) {
      const uint64_t bit = UINT64_C(1) << (granule % 64);
      if (used)
         ps5vk_region_used[granule / 64] |= bit;
      else
         ps5vk_region_used[granule / 64] &= ~bit;
   }
}

static uint32_t
ps5vk_region_take(uint32_t count)
{
   if (count == 0 || count > PS5VK_REGION_GRANULES)
      return UINT32_MAX;
   pthread_mutex_lock(&ps5vk_region_lock);
   uint32_t run = 0;
   for (uint32_t granule = 0; granule < PS5VK_REGION_GRANULES; granule++) {
      if (granule % 64 == 0 && ps5vk_region_used[granule / 64] == UINT64_MAX) {
         granule += 63;
         run = 0;
         continue;
      }
      if (ps5vk_region_used[granule / 64] & (UINT64_C(1) << (granule % 64))) {
         run = 0;
         continue;
      }
      if (++run == count) {
         const uint32_t first = granule + 1 - count;
         ps5vk_region_mark(first, count, true);
         pthread_mutex_unlock(&ps5vk_region_lock);
         return first;
      }
   }
   pthread_mutex_unlock(&ps5vk_region_lock);
   return UINT32_MAX;
}

static void
ps5vk_region_give(struct ps5vk_direct_mapping *mapping)
{
   if (mapping->granules == 0)
      return;
   pthread_mutex_lock(&ps5vk_region_lock);
   ps5vk_region_mark(mapping->granule, mapping->granules, false);
   pthread_mutex_unlock(&ps5vk_region_lock);
   mapping->granules = 0;
}

/* the game (13.00 pool): device memory is bump-allocated from a pool the reghook maps early (our injected
 * thread EAGAINs on late direct maps). A sub-range is start=-2: destroy leaves it to the pool. */
static void *g_gta6_pool_base;
static uint64_t g_gta6_pool_bytes;
static uint64_t g_gta6_pool_used;
static pthread_mutex_t g_gta6_pool_lock = PTHREAD_MUTEX_INITIALIZER;
void ps5vk_gta6_set_pool(void *base, uint64_t bytes)
{
   pthread_mutex_lock(&g_gta6_pool_lock);
   g_gta6_pool_base = base;
   g_gta6_pool_bytes = bytes;
   g_gta6_pool_used = 0;
   pthread_mutex_unlock(&g_gta6_pool_lock);
}
static bool ps5vk_gta6_pool_take(struct ps5vk_direct_mapping *mapping, size_t bytes, size_t alignment,
                                 bool window)
{
   if (g_gta6_pool_base == NULL)
      return false;
   const size_t a = alignment ? alignment : 1;
   pthread_mutex_lock(&g_gta6_pool_lock);
   const uint64_t off = (g_gta6_pool_used + (a - 1)) & ~(uint64_t)(a - 1);
   if (off + bytes > g_gta6_pool_bytes) {
      pthread_mutex_unlock(&g_gta6_pool_lock);
      return false; /* pool exhausted: fall back to the kernel */
   }
   /* the game (13.00 pool v2: window allocations only from an in-window pool): shaders reach window memory through 32-bit
    * pointers with high word PS5VK_ADDRESS_HIGH_WORD, so a sub-range outside the window is no use
    * there (the pool is mapped at 0x80'0200'0000): leave the pool untouched, the kernel maps it. */
   if (window &&
       !ps5vk_address_range_valid((uint64_t)(uintptr_t)((char *)g_gta6_pool_base + off), bytes)) {
      pthread_mutex_unlock(&g_gta6_pool_lock);
      return false;
   }
   g_gta6_pool_used = off + bytes;
   pthread_mutex_unlock(&g_gta6_pool_lock);
   *mapping = (struct ps5vk_direct_mapping){
      .start = -2, .bytes = bytes, .address = (char *)g_gta6_pool_base + off, .granule = 0, .granules = 0};
   return true;
}

int32_t
ps5vk_direct_mapping_create(struct ps5vk_direct_mapping *mapping, size_t bytes, size_t alignment)
{
   if (ps5vk_gta6_pool_take(mapping, bytes, alignment, true))
      return 0;
   assert(bytes != 0 && bytes % PS5VK_DIRECT_PAGE_BYTES == 0);
   *mapping = (struct ps5vk_direct_mapping){.start = -1, .bytes = bytes, .address = NULL};

   int64_t start = -1;
   int32_t result = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), bytes,
                                                  alignment, PS5VK_DIRECT_MEMORY_TYPE, &start);
   if (result != 0)
      return result;
   mapping->start = start;

   void *address = NULL;
   result = sceKernelMapDirectMemory(&address, bytes, PS5VK_MAP_PROTECTION, 0, start, alignment);
   if (result == 0 && address) {
      mapping->address = address;
      if (ps5vk_address_range_valid((uint64_t)(uintptr_t)address, bytes))
         return 0;
   }
   if (result == 0)
      result = PS5VK_DIRECT_OUTSIDE_WINDOW;
   ps5vk_direct_mapping_destroy(mapping);
   return result;
}

/* pcsx2-vk (vk-285-66): VkDeviceMemory. Without PS5VK_WIDE_MEMORY, the window
 * as before. With it, the device memory region's first fit, or the kernel's
 * own choice when it will not map there; any address the GPU reaches is
 * accepted (upstream R88). */
int32_t
ps5vk_direct_mapping_create_device(struct ps5vk_direct_mapping *mapping, size_t bytes,
                                   size_t alignment)
{
   if (ps5vk_gta6_pool_take(mapping, bytes, alignment, false))
      return 0;
   if (!ps5vk_wide_memory())
      return ps5vk_direct_mapping_create(mapping, bytes, alignment);
   assert(bytes != 0 && bytes % PS5VK_DIRECT_PAGE_BYTES == 0);
   *mapping = (struct ps5vk_direct_mapping){.start = -1, .bytes = bytes, .address = NULL};

   int64_t start = -1;
   int32_t result = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), bytes,
                                                  alignment, PS5VK_DIRECT_MEMORY_TYPE, &start);
   if (result != 0)
      return result;
   mapping->start = start;

   const uint64_t step = align64(bytes, PS5VK_DEVICE_MEMORY_GRANULE);
   const uint32_t count = (uint32_t)(step / PS5VK_DEVICE_MEMORY_GRANULE);
   const uint32_t first = ps5vk_region_take(count);
   void *hint = NULL;
   if (first != UINT32_MAX) {
      mapping->granule = first;
      mapping->granules = count;
      hint = (void *)(PS5VK_DEVICE_MEMORY_REGION + (uintptr_t)first * PS5VK_DEVICE_MEMORY_GRANULE);
   }
   void *address = hint;
   result = sceKernelMapDirectMemory(&address, bytes, PS5VK_MAP_PROTECTION, 0, start, alignment);
   if (result != 0 && hint != NULL) {
      ps5vk_region_give(mapping);
      address = NULL;
      result = sceKernelMapDirectMemory(&address, bytes, PS5VK_MAP_PROTECTION, 0, start, alignment);
   }
   if (result == 0 && address) {
      mapping->address = address;
      if (address != hint)
         ps5vk_region_give(mapping);
      if (ps5vk_gpu_range_valid((uint64_t)(uintptr_t)address, bytes))
         return 0;
   }
   if (result == 0)
      result = PS5VK_DIRECT_OUTSIDE_WINDOW;
   ps5vk_direct_mapping_destroy(mapping);
   return result;
}

void
ps5vk_direct_mapping_destroy(struct ps5vk_direct_mapping *mapping)
{
   if (mapping->start == -2) { /* the game (13.00 pool): borrowed from the pool */
      mapping->address = NULL;
      mapping->start = -1;
      return;
   }
   if (mapping->address) {
      const int32_t result = sceKernelMunmap(mapping->address, mapping->bytes);
      if (result != 0)
         mesa_loge("sceKernelMunmap(%p, %zu bytes) failed: 0x%08x", mapping->address,
                   mapping->bytes, (unsigned)result);
   }
   if (mapping->start >= 0) {
      const int32_t result = sceKernelReleaseDirectMemory(mapping->start, mapping->bytes);
      if (result != 0)
         mesa_loge("sceKernelReleaseDirectMemory(0x%" PRIx64 ", %zu bytes) failed: 0x%08x",
                   (uint64_t)mapping->start, mapping->bytes, (unsigned)result);
   }
   ps5vk_region_give(mapping);
   mapping->start = -1;
   mapping->address = NULL;
}

/* pcsx2-vk (vk-285-113): CLFLUSHOPT where the CPU has it (CPUID leaf 7, EBX bit
 * 23; every Zen does). CLFLUSH is ordered against every other flush and store,
 * so a range of it is one line at a time; CLFLUSHOPT is ordered only against the
 * writes to its own line and against fences, so the lines of a range overlap.
 * Every caller ends a range with an MFENCE, which orders the whole range against
 * what follows exactly as before. A CPU without the instruction, or the live
 * flag vk_clflush (ps5vk_flush_cpu_cache_allow_opt), keeps the plain one. */
static int ps5vk_clflushopt_cpu = -1;
static int ps5vk_clflushopt_allowed = 1;

static bool
ps5vk_flush_use_opt(void)
{
   if (!__atomic_load_n(&ps5vk_clflushopt_allowed, __ATOMIC_RELAXED))
      return false;
   int cpu = __atomic_load_n(&ps5vk_clflushopt_cpu, __ATOMIC_RELAXED);
   if (cpu < 0) {
      unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
      cpu = 0;
      if (__get_cpuid_max(0, NULL) >= 7) {
         __cpuid_count(7, 0, eax, ebx, ecx, edx);
         cpu = (ebx & (1u << 23)) != 0;
      }
      __atomic_store_n(&ps5vk_clflushopt_cpu, cpu, __ATOMIC_RELAXED);
   }
   return cpu != 0;
}

void
ps5vk_flush_cpu_cache_allow_opt(bool allow)
{
   __atomic_store_n(&ps5vk_clflushopt_allowed, allow ? 1 : 0, __ATOMIC_RELAXED);
}

bool
ps5vk_flush_cpu_cache_opt(void)
{
   return ps5vk_flush_use_opt();
}

__attribute__((target("clflushopt"))) static void
ps5vk_flush_lines_opt(uintptr_t at, uintptr_t end)
{
   for (; at < end; at += 64)
      _mm_clflushopt((void *)at);
}

static void
ps5vk_flush_lines_plain(uintptr_t at, uintptr_t end)
{
   for (; at < end; at += 64)
      _mm_clflush((const void *)at);
}

/* pcsx2-vk: the walk starts at the line that holds the first byte. Starting at
 * the address itself stepped past the last line of a range that begins inside
 * a line and ends in the next one (a 64-byte range at 0x30 flushed only the line
 * at 0x00), which a CPU copy of an unaligned run of texels leaves behind. */
void
ps5vk_flush_cpu_cache_nofence(const void *address, size_t bytes)
{
   if (bytes == 0)
      return;
   const uintptr_t end = (uintptr_t)address + bytes;
   const uintptr_t start = (uintptr_t)address & ~(uintptr_t)63;
   if (ps5vk_flush_use_opt())
      ps5vk_flush_lines_opt(start, end);
   else
      ps5vk_flush_lines_plain(start, end);
}

void
ps5vk_flush_cpu_cache(const void *address, size_t bytes)
{
   if (bytes == 0)
      return;
   ps5vk_flush_cpu_cache_nofence(address, bytes);
   _mm_mfence();
}

/* pcsx2-vk (vk-285-113): the lines of one 64 KiB RGBA8 tile that a rectangle of
 * it has texels in (ps5vk_detile.h), then one fence. */
static void
ps5vk_flush_line_plain(void *context, uint32_t offset)
{
   _mm_clflush((const uint8_t *)context + offset);
}

__attribute__((target("clflushopt"))) static void
ps5vk_flush_line_opt(void *context, uint32_t offset)
{
   _mm_clflushopt((uint8_t *)context + offset);
}

__attribute__((target("clflushopt"))) static void
ps5vk_flush_tile4_opt(void *tile, uint32_t xa, uint32_t xb, uint32_t ya, uint32_t yb)
{
   ps5vk_detile4_lines(xa, xb, ya, yb, ps5vk_flush_line_opt, tile);
}

void
ps5vk_flush_cpu_cache_tile4(const void *tile, uint32_t xa, uint32_t xb, uint32_t ya, uint32_t yb)
{
   if (ps5vk_flush_use_opt())
      ps5vk_flush_tile4_opt((void *)(uintptr_t)tile, xa, xb, ya, yb);
   else
      ps5vk_detile4_lines(xa, xb, ya, yb, ps5vk_flush_line_plain, (void *)(uintptr_t)tile);
   _mm_mfence();
}
