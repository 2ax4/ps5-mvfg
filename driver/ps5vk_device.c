/*
 * PS5 Vulkan driver - the logical device.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Milestone 5 Phases B2 and B5 (docs/M5_PHASE_B.md). vk_device_init rejects
 * device extensions and features the physical device does not support; this
 * file initialises AGC, the one queue of the one queue family
 * (ps5vk_queue.c) and the command buffer vtable of Mesa's common command
 * pools (ps5vk_cmd_buffer.c).
 */

#include "ps5vk_private.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <assert.h>

#include "util/os_time.h"

#include "vk_alloc.h"
#include "vk_cmd_enqueue_entrypoints.h"
#include "vk_common_entrypoints.h"
#include "vk_util.h"

/* AGC's library state belongs to the process: it is initialised once, with
 * the version the test runner passes (src/diagnostics.cpp). */
#define PS5VK_AGC_VERSION 8

static once_flag ps5vk_agc_once = ONCE_FLAG_INIT;
static int32_t ps5vk_agc_result;

static void
ps5vk_agc_init(void)
{
   ps5vk_agc_result = sceAgcInit(PS5VK_AGC_VERSION);
   /* pcsx2-vk (vk-285-37): AGC's colour target defaults, once for the process
    * and before any device records (ps5vk_draw.c). */
   if (ps5vk_agc_result == 0)
      ps5vk_draw_load_target_defaults();
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_CreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
                   const VkAllocationCallbacks *pAllocator, VkDevice *pDevice)
{
   VK_FROM_HANDLE(ps5vk_physical_device, physical_device, physicalDevice);
   assert(pCreateInfo->sType == VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);

   call_once(&ps5vk_agc_once, ps5vk_agc_init);
   if (ps5vk_agc_result != 0)
      return vk_errorf(physical_device, VK_ERROR_INITIALIZATION_FAILED,
                       "sceAgcInit(%d) failed: 0x%08x", PS5VK_AGC_VERSION,
                       (unsigned)ps5vk_agc_result);

   const VkAllocationCallbacks *const instance_alloc = &physical_device->vk.instance->alloc;
   struct ps5vk_device *const device = vk_zalloc2(instance_alloc, pAllocator, sizeof(*device), 8,
                                                  VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!device)
      return vk_error(physical_device, VK_ERROR_OUT_OF_HOST_MEMORY);

   struct vk_device_dispatch_table dispatch_table;
   vk_device_dispatch_table_from_entrypoints(&dispatch_table,
                                             &vk_cmd_enqueue_unless_primary_device_entrypoints, true);
   vk_device_dispatch_table_from_entrypoints(&dispatch_table, &ps5vk_device_entrypoints, false);
   VkResult result = vk_device_init(&device->vk, &physical_device->vk, &dispatch_table,
                                    pCreateInfo, pAllocator);
   if (result != VK_SUCCESS) {
      vk_free2(instance_alloc, pAllocator, device);
      return result;
   }
   device->vk.command_buffer_ops = &ps5vk_cmd_buffer_ops;
   /* Mesa owns the deep copies for deferred secondary commands. Replay them
    * into the primary, where its render pass supplies the actual attachments. */
   vk_device_dispatch_table_from_entrypoints(&device->command_dispatch,
                                             &ps5vk_device_entrypoints, true);
   vk_device_dispatch_table_from_entrypoints(&device->command_dispatch,
                                             &vk_common_device_entrypoints, false);
   device->vk.command_dispatch_table = &device->command_dispatch;
   /* Keep invalid nested execution a recording-time refusal. */
   device->vk.dispatch_table.CmdExecuteCommands = ps5vk_CmdExecuteCommands;

   for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; i++) {
      const VkDeviceQueueCreateInfo *const info = &pCreateInfo->pQueueCreateInfos[i];
      /* Valid usage guarantees an existing family and at most its queueCount
       * queues, created once: here family 0 with one queue. */
      assert(info->queueFamilyIndex == 0 && info->queueCount == 1 && !device->queue_initialized);
      result = ps5vk_queue_init(device, &device->queue, info);
      if (result != VK_SUCCESS) {
         vk_device_finish(&device->vk);
         vk_free2(instance_alloc, pAllocator, device);
         return result;
      }
      device->queue_initialized = true;
   }

   /* Holds the shader compiler's shared state for the device's pipelines;
    * psbc_init is reference counted. */
   psbc_init();

   /* Mesa's shared meta operations draw the colour clears (ps5vk_draw.c,
    * C1b); they belong to the device and build their own pipelines through
    * this driver's entry points. */
   result = ps5vk_meta_init(device);
   if (result != VK_SUCCESS) {
      psbc_shutdown();
      if (device->queue_initialized)
         ps5vk_queue_finish(&device->queue);
      vk_device_finish(&device->vk);
      vk_free2(instance_alloc, pAllocator, device);
      return result;
   }

   /* pcsx2-vk: GPU breadcrumbs for hang forensics (ps5vk_private.h). A
    * mapping that fails leaves them off. */
   device->breadcrumbs.start = -1;
   if (getenv("PS5VK_BREADCRUMBS") != NULL &&
       ps5vk_direct_mapping_create(&device->breadcrumbs, PS5VK_DIRECT_PAGE_BYTES,
                                   PS5VK_DIRECT_PAGE_BYTES) == 0)
      memset(device->breadcrumbs.address, 0, PS5VK_DIRECT_PAGE_BYTES);
   /* pcsx2-vk: full per-draw state (ps5vk_private.h). */
   const char *const full_state = getenv("PS5VK_FULL_STATE");
   device->full_state = full_state != NULL && full_state[0] != '\0' && strcmp(full_state, "0") != 0;
   device->breadcrumbs_on = true;
   /* pcsx2-vk: the in-stream colour barrier and the live flag files
    * (ps5vk_private.h, PS5VK_GPU_BARRIER_*). The fence mapping exists whenever
    * either can turn the barrier on; one that fails leaves the barrier off. */
   const char *const gpu_wait = getenv("PS5VK_GPU_WAIT");
   /* the game bring-up (M3d gpu-wait default): the title ignores setenv, so the in-stream barrier
    * (and with it the compute passes' cache wait, 8238634) is on unless PS5VK_GPU_WAIT=0. */
   const bool gpu_wait_asked = gpu_wait == NULL || gpu_wait[0] == '\0' || strcmp(gpu_wait, "0") != 0;
   const char *const live_dir = getenv("PS5VK_LIVE_DIR");
   if (live_dir != NULL && live_dir[0] != '\0')
      device->live_dir = strdup(live_dir);
   device->gpu_fence.start = -1;
   if ((gpu_wait_asked || device->live_dir != NULL) &&
       ps5vk_direct_mapping_create(&device->gpu_fence, PS5VK_DIRECT_PAGE_BYTES,
                                   PS5VK_DIRECT_PAGE_BYTES) == 0) {
      memset(device->gpu_fence.address, 0, PS5VK_DIRECT_PAGE_BYTES);
      ps5vk_flush_cpu_cache(device->gpu_fence.address, PS5VK_DIRECT_PAGE_BYTES);
   }
   device->gpu_wait = gpu_wait_asked && device->gpu_fence.address != NULL;
   /* pcsx2-vk: the targets' CPU-cache eviction (ps5vk_private.h). */
   const char *const eviction = getenv("PS5VK_TARGET_EVICTION");
   device->target_eviction_off = eviction != NULL && strcmp(eviction, "0") == 0;
   /* pcsx2-vk: asynchronous submission (ps5vk_private.h). */
   const char *const async = getenv("PS5VK_ASYNC_SUBMIT");
   device->async_submit = async != NULL && async[0] != '\0' && strcmp(async, "0") != 0;
   /* pcsx2-vk: the deferred table flush (ps5vk_private.h). */
   const char *const defer = getenv("PS5VK_DEFER_TABLE_FLUSH");
   device->defer_table_flush = defer != NULL && defer[0] != '\0' && strcmp(defer, "0") != 0;
   /* pcsx2-vk: the write-after-read drain (ps5vk_private.h, war_barrier). */
   const char *const war = getenv("PS5VK_WAR_BARRIER");
   device->war_barrier = war != NULL && war[0] != '\0' && strcmp(war, "0") != 0;
   /* pcsx2-vk: the late display wait and the fast poll (ps5vk_private.h). */
   const char *const late_wait = getenv("PS5VK_LATE_DISPLAY_WAIT");
   device->late_display_wait =
      late_wait != NULL && late_wait[0] != '\0' && strcmp(late_wait, "0") != 0;
   const char *const fast_poll = getenv("PS5VK_FAST_POLL");
   device->fast_poll = fast_poll != NULL && fast_poll[0] != '\0' && strcmp(fast_poll, "0") != 0;
   /* pcsx2-vk (vk-285-39): image clears on the CPU (ps5vk_private.h,
    * cpu_transfers). */
   const char *const cpu_transfers = getenv("PS5VK_CPU_TRANSFERS");
   device->cpu_transfers =
      cpu_transfers != NULL && cpu_transfers[0] != '\0' && strcmp(cpu_transfers, "0") != 0;
   /* pcsx2-vk (vk-285-56): the depth end's in-stream barrier and one suspend
    * point a frame (ps5vk_private.h). */
   const char *const depth_wait = getenv("PS5VK_DEPTH_GPU_WAIT");
   device->depth_gpu_wait = depth_wait != NULL && depth_wait[0] != '\0' && strcmp(depth_wait, "0") != 0;
   const char *const one_suspend = getenv("PS5VK_ONE_SUSPEND");
   device->step_suspend_off =
      one_suspend != NULL && one_suspend[0] != '\0' && strcmp(one_suspend, "0") != 0;
   /* pcsx2-vk (vk-285-70): a depth sample's in-stream barrier, on unless
    * PS5VK_DEPTH_SAMPLE_SPLIT asks for the split (ps5vk_private.h). */
   const char *const sample_split = getenv("PS5VK_DEPTH_SAMPLE_SPLIT");
   device->depth_sample_gpu =
      !(sample_split != NULL && sample_split[0] != '\0' && strcmp(sample_split, "0") != 0);
   /* pcsx2-vk (vk-285-72): uploads into row-layout images as CP DMA in the
    * stream (ps5vk_private.h, gpu_uploads); the live flag vk_cpuupload keeps
    * them on the CPU while the application runs. */
   const char *const gpu_upload = getenv("PS5VK_GPU_UPLOAD");
   device->gpu_upload_env =
      gpu_upload != NULL && gpu_upload[0] != '\0' && strcmp(gpu_upload, "0") != 0;
   device->gpu_uploads = device->gpu_upload_env;
   /* pcsx2-vk (vk-285-58): the register cache and the direct context writes
    * (ps5vk_private.h, reg_cache). */
   const char *const reg_cache = getenv("PS5VK_REG_CACHE");
   device->reg_cache = reg_cache != NULL && reg_cache[0] != '\0' && strcmp(reg_cache, "0") != 0;
   const char *const reg_direct = getenv("PS5VK_REG_DIRECT");
   device->reg_direct =
      reg_direct != NULL && reg_direct[0] != '\0' && strcmp(reg_direct, "0") != 0;
   /* pcsx2-vk (vk-285-86): the generic dynamic-state copy at pipeline binds (ps5vk_draw.c). */
   const char *const full_state_copy = getenv("PS5VK_FULL_STATE_COPY");
   device->full_state_copy = full_state_copy != NULL && full_state_copy[0] != '\0' &&
                             strcmp(full_state_copy, "0") != 0;
   /* pcsx2-vk (vk-285-59): the in-stream barrier's poll interval (1..0xffff;
    * unset or 0, the AGC helper's 0x40). */
   const char *const barrier_poll = getenv("PS5VK_BARRIER_POLL");
   const unsigned long poll = barrier_poll != NULL ? strtoul(barrier_poll, NULL, 0) : 0;
   device->barrier_poll_env = poll >= 1 && poll <= 0xffff ? (uint32_t)poll : PS5VK_GPU_BARRIER_WAIT_POLL;
   device->barrier_poll = device->barrier_poll_env;
   const char *const barrier_me = getenv("PS5VK_BARRIER_ME");
   device->barrier_me = barrier_me != NULL && barrier_me[0] != '\0' && strcmp(barrier_me, "0") != 0;

   /* pcsx2-vk (vk-285-86): the stage list's lock, and command recording on the
    * driver's own thread (ps5vk_record.c), last: its wrappers take over the
    * table this function has finished filling. A recorder that cannot start
    * leaves recording where it was. */
   device->stages_lock_initialized = mtx_init(&device->stages_lock, mtx_plain) == thrd_success;
   const char *const record_thread = getenv("PS5VK_RECORD_THREAD");
   if (record_thread != NULL && record_thread[0] != '\0' && strcmp(record_thread, "0") != 0) {
      if (!device->stages_lock_initialized)
         fprintf(stderr, "[ps5vk] recorder: no stage-list lock; recording stays on the "
                         "application's thread\n");
      else
         (void)ps5vk_record_init(device);
   }

   *pDevice = ps5vk_device_to_handle(device);
   return VK_SUCCESS;
}

/* pcsx2-vk (vk-285-71): whether a live flag file is there. stat(), not access():
 * on firmware 12.00 the app's sandbox still answers access() on a file that
 * exists with EPERM after the jailbreak (a tester's boot.log: "flags folder after
 * the jailbreak: stat rc=0 ... access rc=-1 errno=1"), so every live flag read
 * as absent there and the driver ran with none of them -- the in-stream barriers
 * off, ~100 steps a frame in Silent Hill 2 (2026-09-26). PCSX2's own switches
 * moved to stat() for the same answer before the jailbreak (vk-285-46). */
/* pcsx2-vk (vk-285-105): an application that keeps a snapshot of the live folder
 * answers from it, so the thread that submits (the GS thread) makes no system
 * call here: a stat() on /data takes ~0.05 ms, and now and then 30 ms (PCSX2's
 * port saw a ~34 ms GS stall every few seconds in Shadow of the Colossus, some
 * of them in the present, where this poll runs). PCSX2's port refreshes its
 * snapshot on its own thread once a second. The hook returns false for a path
 * it doesn't cover. Weak: without it, stat() as before. */
bool ps5vk_live_flag_hook(const char *path, bool *on) __attribute__((weak));

/* pcsx2-vk (vk-285-107): ps5vk_private.h's log routing. The parenthesised names
 * call the C library's own functions past that header's macros. */
static int
ps5vk_log_stream(FILE *stream)
{
   if (ps5vk_log_hook == NULL)
      return 0;
   return stream == stdout ? 1 : stream == stderr ? 2 : 0;
}

int
ps5vk_vfprintf(FILE *stream, const char *format, va_list args)
{
   const int which = ps5vk_log_stream(stream);
   if (which == 0)
      return (vfprintf)(stream, format, args);
   char line[2048];
   const int n = vsnprintf(line, sizeof(line), format, args);
   if (n > 0)
      ps5vk_log_hook(which, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
   return n;
}

int
ps5vk_fprintf(FILE *stream, const char *format, ...)
{
   va_list args;
   va_start(args, format);
   const int n = ps5vk_vfprintf(stream, format, args);
   va_end(args);
   return n;
}

int
ps5vk_printf(const char *format, ...)
{
   va_list args;
   va_start(args, format);
   const int n = ps5vk_vfprintf(stdout, format, args);
   va_end(args);
   return n;
}

int
ps5vk_fputc(int c, FILE *stream)
{
   const int which = ps5vk_log_stream(stream);
   if (which == 0)
      return (fputc)(c, stream);
   const char ch = (char)c;
   ps5vk_log_hook(which, &ch, 1);
   return (unsigned char)c;
}

int
ps5vk_fputs(const char *text, FILE *stream)
{
   const int which = ps5vk_log_stream(stream);
   if (which == 0)
      return (fputs)(text, stream);
   ps5vk_log_hook(which, text, strlen(text));
   return 0;
}

int
ps5vk_fflush(FILE *stream)
{
   /* The hook's streams are flushed by the application's writer. */
   if (stream != NULL && ps5vk_log_stream(stream) != 0)
      return 0;
   return (fflush)(stream);
}

static bool
ps5vk_live_flag(const char *path)
{
   bool on = false;
   if (ps5vk_live_flag_hook != NULL && ps5vk_live_flag_hook(path, &on))
      return on;
   struct stat st;
   return stat(path, &st) == 0;
}

/* pcsx2-vk: the live flag files (ps5vk_private.h, live_dir). stat() is one
 * system call a file, once a second at most. */
void
ps5vk_device_poll_live(struct ps5vk_device *device)
{
   if (device->live_dir == NULL)
      return;
   const uint64_t now = os_time_get_nano();
   if (device->live_polled_ns != 0 && now - device->live_polled_ns < UINT64_C(1000000000))
      return;
   device->live_polled_ns = now;
   char path[512];
   snprintf(path, sizeof(path), "%s/vk_gpuwait", device->live_dir);
   const bool gpu_wait = ps5vk_live_flag(path) && device->gpu_fence.address != NULL &&
                         !device->gpu_wait_rescued;
   snprintf(path, sizeof(path), "%s/vk_nocrumbs", device->live_dir);
   const bool breadcrumbs = !ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_noevict", device->live_dir);
   const bool eviction_off = ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_async", device->live_dir);
   const bool async = ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_deferflush", device->live_dir);
   const bool defer = ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_nowar", device->live_dir);
   const bool war_off = ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_latewait", device->live_dir);
   const bool late_wait = ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_fastpoll", device->live_dir);
   const bool fast_poll = ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_cputransfer", device->live_dir);
   const bool cpu_transfers = ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_depthwait", device->live_dir);
   const bool depth_wait = ps5vk_live_flag(path);
   /* pcsx2-vk (vk-285-71): vk_flipsuspend, no longer vk_onesuspend, whose file
    * the test builds shipped and which now does nothing (ps5vk_private.h,
    * step_suspend_off). */
   snprintf(path, sizeof(path), "%s/vk_flipsuspend", device->live_dir);
   const bool one_suspend = ps5vk_live_flag(path);
   /* pcsx2-vk (vk-285-70): the flag turns the depth sample's split back on. */
   snprintf(path, sizeof(path), "%s/vk_depthsamplesplit", device->live_dir);
   const bool depth_sample = !ps5vk_live_flag(path);
   /* pcsx2-vk (vk-285-71): the flag makes every image copy walk its runs again. */
   snprintf(path, sizeof(path), "%s/vk_texelcopy", device->live_dir);
   const bool texel_copies = ps5vk_live_flag(path);
   /* pcsx2-vk (vk-285-113): the flag keeps readbacks on vk-285-112's walk and the
    * plain cache flush where the CPU has the quicker one. */
   snprintf(path, sizeof(path), "%s/vk_slowreadback", device->live_dir);
   const bool slow_readback = ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_clflush", device->live_dir);
   const bool clflush_plain = ps5vk_live_flag(path);
   /* pcsx2-vk (vk-285-72): the flag keeps uploads into row-layout images on the
    * CPU, at a split (ps5vk_private.h, gpu_uploads). */
   snprintf(path, sizeof(path), "%s/vk_cpuupload", device->live_dir);
   const bool gpu_uploads = device->gpu_upload_env && !ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_dcbprobe", device->live_dir);
   const bool dcb_probe = ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_regcache", device->live_dir);
   const bool reg_cache = ps5vk_live_flag(path);
   snprintf(path, sizeof(path), "%s/vk_regdirect", device->live_dir);
   const bool reg_direct = ps5vk_live_flag(path);
   /* pcsx2-vk (vk-285-59): the smallest interval whose flag is there. */
   uint32_t barrier_poll = device->barrier_poll_env;
   snprintf(path, sizeof(path), "%s/vk_poll16", device->live_dir);
   if (ps5vk_live_flag(path))
      barrier_poll = 16;
   snprintf(path, sizeof(path), "%s/vk_poll4", device->live_dir);
   if (ps5vk_live_flag(path))
      barrier_poll = 4;
   snprintf(path, sizeof(path), "%s/vk_poll1", device->live_dir);
   if (ps5vk_live_flag(path))
      barrier_poll = 1;
   snprintf(path, sizeof(path), "%s/vk_mewait", device->live_dir);
   const bool barrier_me = ps5vk_live_flag(path);
   /* pcsx2-vk (2026-11-15): the flag leaves the barrier out of the dispatches
    * recorded from now on (ps5vk_private.h, compute_barrier_off). */
   snprintf(path, sizeof(path), "%s/vk_nocsbarrier", device->live_dir);
   const bool compute_barrier_off = ps5vk_live_flag(path);
   /* pcsx2-vk (vk-285-86): the flag keeps the recordings that begin from now on
    * on the application's thread (ps5vk_record.c). */
   snprintf(path, sizeof(path), "%s/vk_recordsync", device->live_dir);
   const bool record_on = device->recorder != NULL && !ps5vk_live_flag(path);
   /* pcsx2-vk (vk-285-87): the recorder's pause loop before it sleeps, and its
    * batched hand-over (ps5vk_record.c). */
   uint32_t record_idle_spins = PS5VK_RECORD_IDLE_SPINS;
   snprintf(path, sizeof(path), "%s/vk_recspin1k", device->live_dir);
   if (ps5vk_live_flag(path))
      record_idle_spins = 1024;
   snprintf(path, sizeof(path), "%s/vk_recspin0", device->live_dir);
   if (ps5vk_live_flag(path))
      record_idle_spins = 0;
   snprintf(path, sizeof(path), "%s/vk_recbatch", device->live_dir);
   const bool record_lazy = ps5vk_live_flag(path);
   /* pcsx2-vk (vk-285-97): recordings that begin from now on skip the fast
    * wrappers (ps5vk_record.c). */
   snprintf(path, sizeof(path), "%s/vk_recslow", device->live_dir);
   const bool record_fast_off = ps5vk_live_flag(path);
   /* pcsx2-vk (vk-285-61): the GPU trace, once per appearance of its flag. */
   snprintf(path, sizeof(path), "%s/vk_gputrace", device->live_dir);
   const bool gpu_trace = ps5vk_live_flag(path);
   if (gpu_trace && !device->gpu_trace_seen && device->gpu_fence.address != NULL) {
      device->gpu_trace_frames = PS5VK_TRACE_FRAMES;
      device->gpu_trace_on = true;
      fprintf(stderr, "[ps5vk] gputrace: tracing the next %u recordings\n", PS5VK_TRACE_FRAMES);
   }
   device->gpu_trace_seen = gpu_trace;
   if (dcb_probe && !device->dcb_probe_seen)
      device->dcb_probe_pending = true;
   device->dcb_probe_seen = dcb_probe;
   if (gpu_wait != device->gpu_wait || breadcrumbs != device->breadcrumbs_on ||
       eviction_off != device->target_eviction_off || async != device->async_submit ||
       defer != device->defer_table_flush || war_off != device->war_off ||
       late_wait != device->late_display_wait || fast_poll != device->fast_poll ||
       cpu_transfers != device->cpu_transfers || depth_wait != device->depth_gpu_wait ||
       one_suspend != device->step_suspend_off || reg_cache != device->reg_cache ||
       reg_direct != device->reg_direct || barrier_poll != device->barrier_poll ||
       barrier_me != device->barrier_me || depth_sample != device->depth_sample_gpu ||
       texel_copies != device->texel_copies || gpu_uploads != device->gpu_uploads ||
       slow_readback != device->slow_readback || clflush_plain != device->clflush_plain ||
       record_on != device->record_on || record_idle_spins != device->record_idle_spins ||
       record_lazy != device->record_lazy || record_fast_off != device->record_fast_off ||
       compute_barrier_off != device->compute_barrier_off || !device->live_reported) {
      fprintf(stderr,
              "[ps5vk] live flags: in-stream colour barrier %s, breadcrumbs %s, target eviction "
              "%s, async submit %s, deferred table flush %s, write-after-read drain %s, late "
              "display wait %s, fast poll %s, image clears on the %s, depth end %s, depth "
              "sample %s, image copies by %s, uploads on the %s, suspend points %s, register "
              "cache %s, context writes %s, barrier poll %u, barrier wait on the %s, "
              "recording on the %s (spin %u, hand-over %s, %s wrappers), readbacks %s, cache "
              "flush %s, barrier after a dispatch %s%s\n",
              gpu_wait ? "on" : "off",
              breadcrumbs && device->breadcrumbs.address != NULL ? "on" : "off",
              eviction_off ? "off" : "on", async ? "on" : "off", defer ? "on" : "off",
              device->war_barrier && !war_off ? "on" : "off", late_wait ? "on" : "off",
              fast_poll ? "on" : "off", cpu_transfers ? "CPU" : "GPU",
              depth_wait ? "in-stream" : "split", depth_sample ? "in-stream" : "split",
              texel_copies ? "runs" : "tiles", gpu_uploads ? "GPU" : "CPU",
              one_suspend ? "at flips" : "every step", reg_cache ? "on" : "off",
              reg_direct ? "direct" : "table loads", barrier_poll, barrier_me ? "ME" : "PFP",
              record_on ? "recorder's thread"
              : device->recorder != NULL ? "application's thread (vk_recordsync)"
                                         : "application's thread",
              record_idle_spins, record_lazy ? "in batches" : "at actions",
              record_fast_off ? "generic" : "fast", slow_readback ? "slow" : "fast",
              clflush_plain ? "clflush" : "clflushopt if the CPU has it",
              compute_barrier_off ? "off" : "on",
              device->gpu_wait_rescued ? " (barrier off after a rescue)" : "");
      fflush(stderr);
      device->live_reported = true;
   }
   device->depth_gpu_wait = depth_wait;
   device->depth_sample_gpu = depth_sample;
   device->texel_copies = texel_copies;
   /* pcsx2-vk (vk-285-113): a readback reads the flag at its split. */
   device->slow_readback = slow_readback;
   device->clflush_plain = clflush_plain;
   ps5vk_flush_cpu_cache_allow_opt(!clflush_plain);
   /* pcsx2-vk (vk-285-72): a command reads it once, at its recording. */
   device->gpu_uploads = gpu_uploads;
   device->step_suspend_off = one_suspend;
   /* pcsx2-vk (vk-285-58): a draw reads both once; a recording that sees the
    * cache switched on starts from an unknown state (the shadow's words and
    * records no longer match), and one that sees it off records every load. */
   device->reg_cache = reg_cache;
   device->reg_direct = reg_direct;
   /* pcsx2-vk (vk-285-59): the barriers a draw records from now on. */
   device->barrier_poll = barrier_poll;
   device->barrier_me = barrier_me;
   /* pcsx2-vk (2026-11-15): a dispatch reads it once, at its recording. */
   device->compute_barrier_off = compute_barrier_off;
   /* pcsx2-vk (vk-285-86): read at each vkBeginCommandBuffer; a recording that
    * began on either thread ends there. */
   device->record_on = record_on;
   /* pcsx2-vk (vk-285-87): the recorder's thread and the owner read them as
    * they go; a stale read only delays a sleep or a hand-over. */
   device->record_idle_spins = record_idle_spins;
   device->record_lazy = record_lazy;
   /* pcsx2-vk (vk-285-97): read at each vkBeginCommandBuffer. */
   device->record_fast_off = record_fast_off;
   /* pcsx2-vk: a recording that began with the late wait keeps the waits it
    * recorded, and the queue honours them whatever the flag says later
    * (ps5vk_queue_run); the fast poll applies from the next marker wait. */
   device->late_display_wait = late_wait;
   device->fast_poll = fast_poll;
   /* pcsx2-vk (vk-285-39): a clear follows the flag its recording saw. */
   device->cpu_transfers = cpu_transfers;
   /* A drain switched off records nothing; the list keeps being kept, so one
    * switched back on at a draw orders against every sample since the last
    * drain. */
   device->war_off = war_off;
   /* A command buffer recorded across a switch is still whole: a table either
    * was evicted when written or marks the command buffer for the queue. */
   device->defer_table_flush = defer;
   device->gpu_wait = gpu_wait;
   device->breadcrumbs_on = breadcrumbs;
   device->target_eviction_off = eviction_off;
   /* A switch of the submission mode takes effect at the next submission; one
    * back to synchronous drains the worker first (ps5vk_queue_submit). */
   device->async_submit = async;
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_DestroyDevice(VkDevice _device, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   (void)pAllocator;
   if (!device)
      return;
   /* pcsx2-vk (vk-285-86): the recorder finishes and stops first. */
   ps5vk_record_finish(device);
   ps5vk_meta_finish(device);
   if (device->queue_initialized)
      ps5vk_queue_finish(&device->queue);
   if (device->breadcrumbs.address != NULL)
      ps5vk_direct_mapping_destroy(&device->breadcrumbs);
   if (device->gpu_fence.address != NULL)
      ps5vk_direct_mapping_destroy(&device->gpu_fence);
   free(device->live_dir);
   if (device->stages_lock_initialized)
      mtx_destroy(&device->stages_lock);
   psbc_shutdown();
   vk_device_finish(&device->vk);
   vk_free(&device->vk.alloc, device);
}
