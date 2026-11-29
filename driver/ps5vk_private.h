/*
 * PS5 Vulkan driver - private declarations.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Milestone 5 Phase B2 (docs/M5_PHASE_B.md). The driver is built on Mesa's
 * common Vulkan runtime (tools/build-vulkan-runtime.sh). Every object embeds
 * its runtime base first, and ps5vk_entrypoints.{c,h}, generated from vk.xml
 * with --prefix ps5vk (tools/build-driver.sh), name the entry points this
 * driver implements; the runtime's common entry points fill the rest.
 */

#ifndef PS5VK_PRIVATE_H
#define PS5VK_PRIVATE_H

#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "c11/threads.h"
#include "util/list.h"
#include "util/macros.h"
#include "util/u_dynarray.h"
#include "vk_buffer.h"
#include "vk_command_buffer.h"
#include "vk_common_entrypoints.h"
#include "vk_descriptor_set_layout.h"
#include "vk_device.h"
#include "vk_framebuffer.h"
#include "vk_device_memory.h"
#include "vk_graphics_state.h"
#include "vk_image.h"
#include "vk_instance.h"
#include "vk_log.h"
#include "vk_meta.h"
#include "vk_physical_device.h"
#include "vk_pipeline_layout.h"
#include "vk_queue.h"
#include "vk_sync.h"

#include "ps5vk_debug.h"
#include "psbc_compile.h"
#include "ps5vk_entrypoints.h"

#include <stdarg.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* pcsx2-vk (vk-285-107): the driver's lines for stdout and stderr go to the
 * application's deferred log when it offers one (ps5vk_log_hook, weak; stream 1
 * is stdout, 2 stderr). PS5SX2's ticker thread writes them out once a second,
 * so the GS thread, the recorder and the queue worker never wait on a write to
 * /data: in Shadow of the Colossus one took ~33 ms every few seconds (PCSX2's
 * vk-285-106 [vsslow] lines). Other streams, and every stream without the hook,
 * go as before. The calls below are routed here by the macros that follow;
 * ps5vk_device.c defines them. Needs proper testing. */
void ps5vk_log_hook(int stream, const char *text, size_t len) __attribute__((weak));
int ps5vk_vfprintf(FILE *stream, const char *format, va_list args);
int ps5vk_fprintf(FILE *stream, const char *format, ...) __attribute__((format(printf, 2, 3)));
int ps5vk_printf(const char *format, ...) __attribute__((format(printf, 1, 2)));
int ps5vk_fputc(int c, FILE *stream);
int ps5vk_fputs(const char *text, FILE *stream);
int ps5vk_fflush(FILE *stream);
#ifndef PS5VK_LOG_NO_MACROS
#define vfprintf(stream, format, args) ps5vk_vfprintf(stream, format, args)
#define fprintf(...) ps5vk_fprintf(__VA_ARGS__)
#define printf(...) ps5vk_printf(__VA_ARGS__)
#define fputc(c, stream) ps5vk_fputc(c, stream)
#define fputs(text, stream) ps5vk_fputs(text, stream)
#define fflush(stream) ps5vk_fflush(stream)
#endif

/* Vulkan 1.1, at both levels. Vulkan 1.1 adds no mandatory feature (every one
 * of its features may be reported false), and its promoted-to-core commands are
 * all here: the driver's own vkGet*Properties2/vkGet*Requirements2/vkBind*2 and,
 * for the rest (vkGetDeviceQueue2, the descriptor-update-template and
 * device-group commands, vkTrimCommandPool, vkCreateSamplerYcbcrConversion,
 * vkEnumeratePhysicalDeviceGroups and the external-object property queries),
 * Mesa's vk_common_* entry points, which vk_device_dispatch_table merges in
 * (driver/ps5vk_device.c). The 1.1 core property fields the runtime reports out
 * of vk_properties are filled in ps5vk_get_properties. PCSX2's GSDeviceVK skips
 * any device below 1.1 (GSDeviceVK.cpp EnumerateGPUs), which is what this level
 * unblocks; its shaders need no 1.1 feature (gl_VertexIndex is core, and it
 * requests no shaderDrawParameters).
 *
 * Not 1.2 or 1.3: those do mandate features and formats this driver has not
 * proven -- the CTS's dEQP-VK.api.info.extension_core_versions failed while the
 * instance claimed 1.3, because its version graph does not treat a later
 * version as supporting an earlier one. The two versions must agree, and the
 * runner's device-report case asserts the agreement on every gate
 * (docs/M5_PHASE_C.md, round 6).
 *
 * This is separate from the *ICD interface* version, which is what the loader
 * negotiates with vk_icdNegotiateLoaderICDInterfaceVersion
 * (driver/ps5vk_instance.c) and which is unaffected by this. */
#define PS5VK_INSTANCE_API_VERSION VK_API_VERSION_1_1
#define PS5VK_DEVICE_API_VERSION VK_API_VERSION_1_1
#define PS5VK_DRIVER_VERSION VK_MAKE_VERSION(0, 2, 0)

/* GPU-visible addresses. The shader compiler combines 32-bit pointers with a
 * fixed high word (--address32-hi 2, probes/m3/bindings.txt), and every console
 * mapping recorded so far lies at high word 2 (0x20001c000, 0x200200000), so
 * GPU-visible memory must lie in that word's 4 GiB window. */
#define PS5VK_ADDRESS_HIGH_WORD UINT64_C(2)
#define PS5VK_ADDRESS_WINDOW_BYTES (UINT64_C(1) << 32)

/* GPU-visible direct memory as the test runner allocates it: type 12, mapped
 * for CPU and GPU read and write (protection 0x33), in pages of 16 KiB. */
#define PS5VK_DIRECT_MEMORY_TYPE 0  /* the game 13.00: type 12 is the display pool (EAGAINs + black-screens); 0 = WB_ONION general host-visible */
#define PS5VK_MAP_PROTECTION 0x33
#define PS5VK_DIRECT_PAGE_BYTES UINT64_C(0x4000)

/* VkPhysicalDeviceLimits::maxMemoryAllocationCount, enforced per device. */
#define PS5VK_MAX_MEMORY_ALLOCATIONS 4096

/* Buffer size and bind alignment, equal to the minimum buffer offset
 * alignments (ps5vk_buffer.c). */
#define PS5VK_BUFFER_ALIGNMENT UINT64_C(256)

/* Push constants reach a shader as a driver-owned uniform buffer at one
 * reserved binding of set 0, because the compiler does not report where it
 * would otherwise place them (docs/M5_PHASE_C.md, C1b question 1). The NIR
 * path writes the load in libpsbc's standalone slot form, which the compiler
 * places at PSBC_GALLIUM_UBO_BINDING_BASE plus the slot
 * (lower_gallium_ubo_index). */
#define PS5VK_PUSH_CONSTANT_SLOT 0
#define PS5VK_PUSH_CONSTANT_BINDING (PSBC_GALLIUM_UBO_BINDING_BASE + PS5VK_PUSH_CONSTANT_SLOT)

/* VkPhysicalDeviceLimits::maxPushConstantsSize and maxVertexInputBindings
 * (ps5vk_physical_device.c). */
#define PS5VK_MAX_PUSH_CONSTANT_BYTES 128
#define PS5VK_MAX_VERTEX_BINDINGS 16

/* Whether [address, address + bytes) lies inside the address window. */
static inline bool
ps5vk_address_range_valid(uint64_t address, uint64_t bytes)
{
   return bytes != 0 && address >> 32 == PS5VK_ADDRESS_HIGH_WORD &&
          bytes <= PS5VK_ADDRESS_WINDOW_BYTES - (address & UINT32_MAX);
}

/* pcsx2-vk (vk-285-66): Mihawk's R86-R88 (upstream b2d372b, 1eb665e, 3313981).
 * The window binds only what shaders reach through 32-bit pointers: register
 * tables, push constants, the vertex-buffer and descriptor tables, code.
 * VkDeviceMemory reaches the GPU through descriptors, target registers and
 * packets with 48-bit addresses (ps5vk_draw.c writes every high word), and the
 * GPU reads and writes the whole 12 GiB direct-memory pool outside the window
 * (R87 on the console). With PS5VK_WIDE_MEMORY=1 (ps5vk_wide_memory)
 * VkDeviceMemory goes to a 256 GiB region at 0x40'0000'0000, first fit in
 * 2 MiB granules, and the heap is the whole pool. */
#define PS5VK_GPU_ADDRESS_LIMIT (UINT64_C(1) << 47)
static inline bool
ps5vk_gpu_range_valid(uint64_t address, uint64_t bytes)
{
   return bytes != 0 && address != 0 && address < PS5VK_GPU_ADDRESS_LIMIT &&
          bytes <= PS5VK_GPU_ADDRESS_LIMIT - address;
}
#define PS5VK_DEVICE_MEMORY_REGION ((uintptr_t)UINT64_C(0x4000000000))
#define PS5VK_DEVICE_MEMORY_REGION_BYTES (UINT64_C(256) << 30)
#define PS5VK_DEVICE_MEMORY_GRANULE UINT64_C(0x200000)
bool
ps5vk_wide_memory(void);

/* A GPU-visible direct-memory allocation, mapped for the CPU and the GPU at
 * one address inside the address window (ps5vk_direct_memory.c), or for
 * VkDeviceMemory with PS5VK_WIDE_MEMORY in the device memory region. */
struct ps5vk_direct_mapping {
   /* sceKernelAllocateDirectMemory's start, or -1 before it succeeds. */
   int64_t start;
   /* The allocation size, a whole number of direct-memory pages. */
   size_t bytes;
   /* The CPU and GPU address, or NULL before it is mapped. */
   void *address;
   /* pcsx2-vk (vk-285-66): the device memory region's granules it holds, first
    * and count; count 0 for none. */
   uint32_t granule;
   uint32_t granules;
};

/* pcsx2-vk (vk-285-66): ps5vk_direct_mapping_create for VkDeviceMemory: in the
 * device memory region with PS5VK_WIDE_MEMORY, anywhere the GPU reaches. */
int32_t
ps5vk_direct_mapping_create_device(struct ps5vk_direct_mapping *mapping, size_t bytes,
                                   size_t alignment);

/* ps5vk_direct_mapping_create's result for memory mapped outside the window. */
#define PS5VK_DIRECT_OUTSIDE_WINDOW INT32_C(-1)

/* Allocates and maps bytes of direct memory at alignment. Returns 0, the
 * failing sceKernel result, or PS5VK_DIRECT_OUTSIDE_WINDOW; on failure
 * nothing stays allocated. */
int32_t
ps5vk_direct_mapping_create(struct ps5vk_direct_mapping *mapping, size_t bytes, size_t alignment);

/* Unmaps and releases whatever of mapping exists. */
void
ps5vk_direct_mapping_destroy(struct ps5vk_direct_mapping *mapping);
/* the game 13.00: hand the driver a pre-mapped pool to bump-allocate device memory from. */
void ps5vk_gta6_set_pool(void *base, uint64_t bytes);

/* Evicts the CPU cache lines of a range: before the GPU reads what the CPU
 * wrote, and before the CPU reads what the GPU wrote. */
void
ps5vk_flush_cpu_cache(const void *address, size_t bytes);

/* pcsx2-vk (vk-285-113): the same eviction without the closing fence, for a
 * caller that flushes several ranges and fences once. */
void
ps5vk_flush_cpu_cache_nofence(const void *address, size_t bytes);

/* pcsx2-vk (vk-285-113): evicts the lines of one 64 KiB RGBA8 tile (a pointer to
 * its first byte) that the texels [xa, xb) by [ya, yb) live in, coordinates
 * inside the tile, and fences (ps5vk_detile.h). */
void
ps5vk_flush_cpu_cache_tile4(const void *tile, uint32_t xa, uint32_t xb, uint32_t ya, uint32_t yb);

/* pcsx2-vk (vk-285-113): whether the flushes use CLFLUSHOPT where the CPU has
 * it; the live flag vk_clflush turns it off (ps5vk_device_poll_live). */
void
ps5vk_flush_cpu_cache_allow_opt(bool allow);
bool
ps5vk_flush_cpu_cache_opt(void);

struct ps5vk_instance {
   struct vk_instance vk;
};

/* The one VideoOut display and its modes (ps5vk_wsi.c): their addresses are
 * the VkDisplayKHR and VkDisplayModeKHR handles. */
struct ps5vk_display {
   uint32_t unused;
};

struct ps5vk_physical_device {
   struct vk_physical_device vk;
   struct ps5vk_display display;
   struct ps5vk_display mode;
   /* pcsx2-vk (vk-285-131): the 119.88 Hz mode, listed only for a title whose
    * param.json declares high frame rates (ps5vk_wsi.c). */
   struct ps5vk_display high_mode;
};

/* A CPU-signalled binary sync object for fences and semaphores (ps5vk_sync.c). */
struct ps5vk_sync {
   struct vk_sync base;
   mtx_t lock;
   cnd_t changed;
   bool signaled;
};

extern const struct vk_sync_type ps5vk_sync_type;

/* An event (ps5vk_sync.c, Phase B5): the same host flag a binary sync object
 * is, with Vulkan's event semantics. vkSetEvent and vkResetEvent set and clear
 * it from the host; vkCmdSetEvent, vkCmdResetEvent and vkCmdWaitEvents do the
 * same from a submission, where the queue reaches them at a split point, so an
 * event's place in the command order is its place in the split order. The lock
 * is what makes the flag safe to set from another thread while a submission
 * waits on it. */
struct ps5vk_event {
   struct vk_object_base base;
   mtx_t lock;
   bool signaled;
};

/* A pipeline cache (ps5vk_pipeline_cache.c, Phase B6): AGC compiles a pipeline
 * when it is created and the driver stores nothing between runs, so the cache
 * object is the empty cache Vulkan allows an implementation to have, and this
 * struct is only its identity: vkGetPipelineCacheData reports no bytes and a
 * merge has nothing to do. */
struct ps5vk_pipeline_cache {
   struct vk_object_base base;
};

/* The steps one submission reaches the GPU as: one per split, which the copies
 * and the render-to-texture samples record (ps5vk_cmd_buffer_split). The
 * runner's capture reads them all, so a golden holds a whole submission and not
 * just its last piece. A submission that records more steps than this keeps the
 * first PS5VK_MAX_SUBMISSION_STEPS of them, which is what the capture reports. */
#define PS5VK_MAX_SUBMISSION_STEPS 8
/* pcsx2-vk (vk-285-113): how many of a submission's latest steps the hang note
 * lists (ps5vk_queue_dump_hang). */
#define PS5VK_RECENT_STEPS 8

struct ps5vk_queue_profile {
   bool enabled;
   uint64_t since, frames, steps, queue_ns, flush_ns, gpu_ns, flip_ns, flush_bytes;
   uint64_t copy_ns, sync_wait_ns, sync_signal_ns;
   /* pcsx2-vk (PS5VK_ASYNC_SUBMIT): the application thread's time in
    * vkQueueSubmit and vkQueuePresentKHR, and the part of it spent waiting for
    * a free job slot (ps5vk_queue_enqueue). Added atomically. */
   uint64_t app_ns, throttle_ns;
   /* pcsx2-vk: the deferred table flush's time and bytes (PS5VK_DEFER_TABLE_FLUSH). */
   uint64_t table_flush_ns, table_flush_bytes;
   /* pcsx2-vk: the split records the submissions carried, by kind
    * (enum ps5vk_split_kind). */
   uint64_t split_kinds[14];
   /* pcsx2-vk: which part of the marker wait saw each step complete
    * (enum ps5vk_wait_phase), and the length of the sleep after which a
    * sleeping part saw it -- the most the completion can have been noticed
    * late by, while the GPU had nothing to run. */
   uint64_t wait_phases[4];
   uint64_t late_ns;
   /* pcsx2-vk: the steps that held a VideoOut wait for a swapchain buffer
    * (at the submission's start, or in front of the rendering into it with the
    * late display wait), their time from submission to marker, and how many
    * of those waits were the late kind. */
   uint64_t display_steps, display_step_ns, display_late;
   /* pcsx2-vk (vk-285-39): the image clears the submissions carried that ran on
    * the GPU as a rendering's clear (ps5vk_image.c, cpu_transfers) rather than
    * on the CPU at a split. */
   uint64_t gpu_clears;
   /* pcsx2-vk (vk-285-71): the image copies that moved whole tiles
    * (ps5vk_image_copy_execute), and how many tiles. */
   uint64_t tile_copies, tile_copy_tiles;
   /* pcsx2-vk (vk-285-113): the readbacks (vkCmdCopyImageToBuffer) the submissions
    * carried: how many, the bytes they moved, the time the queue spent moving
    * them, and how many took the RGBA8 block copy (ps5vk_detile.h). */
   uint64_t readbacks, readback_bytes, readback_ns, readback_detiled;
   /* pcsx2-vk (vk-285-60): the steps by their time from submission to marker,
    * in PS5VK_STEP_BUCKETS buckets (ps5vk_queue_step_done). */
   uint64_t step_buckets[7];
};
#define PS5VK_STEP_BUCKETS 7

/* pcsx2-vk: the parts of the queue's marker wait (ps5vk_queue_run_step), in
 * the order it tries them. */
enum ps5vk_wait_phase {
   PS5VK_WAIT_SPIN,
   PS5VK_WAIT_FAST,
   PS5VK_WAIT_SHORT,
   PS5VK_WAIT_LONG,
};

/* pcsx2-vk: the command buffers one submission runs (ps5vk_queue.c): Mesa's
 * vk_queue_submit's own when the queue runs it at once, a copy of them in the
 * job when the worker runs it later (PS5VK_ASYNC_SUBMIT), since Mesa frees
 * the vk_queue_submit when driver_submit returns. */
struct ps5vk_queue_batch {
   uint32_t command_buffer_count;
   struct vk_command_buffer *const *command_buffers;
};

struct ps5vk_queue {
   struct vk_queue vk;
   /* The GPU-visible submission buffer (ps5vk_queue.c); its last word is the
   * completion marker. */
   struct ps5vk_direct_mapping submission;
   /* The value the last submission's completion marker carried. */
   uint32_t marker_value;
   /* The words of the last submission, which stay in the buffer above until
    * the next one: what ps5vk_debug_last_submission reports to the runner's
    * capture. */
   uint32_t last_words;
   /* Where the last submission's words start: a submission split by copies or
    * by a render-to-texture sample (ps5vk_cmd_buffer_split) leaves its last
    * piece there, and the runner's capture reads it
    * (ps5vk_debug_last_submission). */
   const uint32_t *last_stream;
   /* Every step of the last submission, in the order the GPU ran them. */
   struct {
      const uint32_t *stream;
      uint32_t words;
   } steps[PS5VK_MAX_SUBMISSION_STEPS];
   uint32_t step_count;
   /* pcsx2-vk (vk-285-113): what the hang note and the size refusal report
    * (ps5vk_queue.c). step_count stops at PS5VK_MAX_SUBMISSION_STEPS, so a note
    * that said "step 7" could not tell the eighth step of a submission from the
    * eightieth: step_total counts every step the running submission has run,
    * recent_words keeps the sizes of the last PS5VK_RECENT_STEPS of them, and
    * the submission_* fields hold the submission's shape (command buffers,
    * splits, and words before the end packets). size_refusals counts the
    * submissions refused for their size since the device was created. */
   uint32_t step_total;
   uint32_t recent_words[PS5VK_RECENT_STEPS];
   uint32_t submission_command_buffers;
   uint32_t submission_splits;
   uint32_t submission_words;
   uint32_t size_refusals;
   /* The words of those steps as they were submitted, end packets included,
    * for the steps of a split submission: the step after one lands its own
    * words on that one's end packets in the submission buffer, so a capture
    * that read the buffer afterwards would see two steps mixed. Owned by the
    * queue, and grown over submissions (ps5vk_queue.c). */
   uint32_t *step_capture;
   size_t step_capture_words;
   struct ps5vk_queue_profile profile;
   /* pcsx2-vk (PS5VK_LAZY_TARGET_FLUSH): evict the targets' CPU cache lines
    * before a submission's first step, after its last one, and after a step
    * whose split runs CPU work -- not around every step. A synchronization
    * split runs nothing on the CPU, and every CPU path at a split evicts the
    * ranges it touches; PCSX2's HW renderer splits ~230 times a frame, and the
    * per-step eviction was 6.4 GiB and 97 ms of every frame (vk-285-16). */
   bool lazy_target_flush;
   /* pcsx2-vk: the stuck in-stream barrier waits the queue released by hand
    * (ps5vk_queue_rescue_gpu_fence). */
   uint32_t gpu_fence_rescues;
   /* pcsx2-vk: where the running submission's first VideoOut wait sits in the
    * stream (-1 for none): the step whose words hold it is the one that waits
    * for the display, which the queue profile times on its own
    * (ps5vk_queue_run, late_display_wait). */
   int64_t display_wait_word;
   bool display_wait_late;
   /* pcsx2-vk: asynchronous submission (PS5VK_ASYNC_SUBMIT or the live flag
    * vk_async; ps5vk_queue.c). vkQueueSubmit waits for its semaphores, copies
    * the command buffers and the syncs to signal into a job and returns; a
    * worker thread runs the jobs in order -- the steps, the GPU waits, the CPU
    * copies at the splits and the target evictions -- and signals the syncs
    * when a submission has completed. vkQueuePresentKHR queues its flip as a
    * job behind the frame, so the flip still reaches the GPU after the frame's
    * words (ps5vk_wsi.c). The application thread no longer waits for the GPU:
    * on PCSX2 that thread records every draw, and the queue's time was up to
    * 15 ms of a frame (vk-285-23 at 6x). The jobs list is guarded by
    * jobs_lock; jobs_queued counts the jobs not yet finished, the running one
    * included. */
   mtx_t jobs_lock;
   cnd_t jobs_changed;
   struct list_head jobs;
   uint32_t jobs_queued;
   bool jobs_initialized;
   bool worker_started;
   bool worker_exit;
   thrd_t worker;
   /* pcsx2-vk (vk-285-87): the CPUs the worker ran its jobs on, since the
    * profile last printed them (ps5vk_record_report). */
   uint32_t worker_cpus[16];
};

/* One AGC register-table record: register offset and value. */
struct ps5vk_agc_register {
   uint16_t offset;
   uint16_t padding;
   uint32_t value;
};

/* The 16 CB_COLORi_* registers of one colour target (ps5vk_draw.c). */
#define PS5VK_TARGET_REGISTER_COUNT 16

/* The colour attachments this driver binds: **four**, which is the number it
 * advertises (VkPhysicalDeviceLimits.maxColorAttachments, ps5vk_physical_device.c)
 * and the specification's floor. One owner, two readers: the driver reports this
 * number and programs up to it, so the two cannot drift. */
#define PS5VK_MAX_COLOR_TARGETS 4

/* The 16 DB_* registers of a depth target and the DB_DEPTH_CONTROL word a draw
 * sets from its pipeline's depth state (ps5vk_draw.c, Phase C5). */
#define PS5VK_DEPTH_REGISTER_COUNT 16
#define PS5VK_DEPTH_CONTROL_REGISTER 0x200

/* The three stencil registers a draw whose pipeline tests stencil adds beside
 * the depth ones (ps5vk_draw.c, ps5vk_stencil_registers): DB_STENCIL_CONTROL
 * (R_02842C, the six front and back face operations), DB_STENCILREFMASK and
 * DB_STENCILREFMASK_BF (R_028430/R_028434, the reference, compare mask, write
 * mask and op value of each face). The offsets are the depth target's own
 * space -- (register - 0x28000) / 4 -- the way DB_DEPTH_CONTROL's 0x200 is
 * R_028800's (docs/HARDWARE_FINDINGS.md, the stencil entry). */
#define PS5VK_STENCIL_REGISTER_COUNT 3
#define PS5VK_STENCIL_CONTROL_REGISTER 0x10b
#define PS5VK_STENCIL_REFMASK_REGISTER 0x10c
#define PS5VK_STENCIL_REFMASK_BF_REGISTER 0x10d

/* The rasterizer registers a four-sample draw adds to its context table
 * (ps5vk_draw.c, ps5vk_multisample_registers): the sample count and distance,
 * the coverage mask, the four sample-location registers, the centroid
 * priorities, the rasterizer's MSAA enable and DB_EQAA (Phase C8). A
 * one-sample draw adds none: AGC's own context defaults already say one
 * sample, which is what every frame before C8 ran. */
#define PS5VK_MULTISAMPLE_REGISTER_COUNT 11

/* A colour target a command buffer renders into: its mapped memory, which the
 * CPU and the GPU share, and for a swapchain image the VideoOut handle and
 * buffer whose wait packet starts the submission (video is -1 otherwise).
 * pcsx2-vk: a depth attachment is tracked here too, with depth set, so a draw
 * that samples a depth image this command buffer rendered into is ordered
 * behind the render the way a colour one is (ps5vk_draw.c,
 * ps5vk_sampled_image) -- PCSX2 samples its own depth buffer. */
struct ps5vk_render_target {
   void *address;
   size_t bytes;
   int video;
   uint32_t buffer_index;
   bool depth;
   /* pcsx2-vk: whether a draw may have written the image since the last split
    * that flushed it -- a colour split flushes the colour targets, a depth split
    * every target (ps5vk_cmd_buffer_split). A sample of a target that is not
    * unflushed reads what memory holds and needs no split of its own, so a
    * command buffer that samples one rendered image many times waits once. */
   bool unflushed;
};

/* What a draw or dispatch that samples images this command buffer rendered
 * into needs in front of it (ps5vk_cmd_buffer_shader_resources): a colour
 * image, a depth image, or both. */
#define PS5VK_RENDERED_COLOUR (1u << 0)
#define PS5VK_RENDERED_DEPTH (1u << 1)

/* One side of a copy or a blit: where its texels are (ps5vk_image.c). A
 * row-layout side is linear with its level's padded row pitch; a tiled side
 * walks the map of its element size, whose block grid the level's width
 * strides by. */
struct ps5vk_image_copy_side {
   uint64_t address;
   uint64_t row_pitch;
   uint32_t level_width;
   /* pcsx2-vk (vk-285-71): the level's height in texels, so a copy can tell
    * where the level ends (ps5vk_image_copy_execute's whole tiles); 0 where a
    * side does not say. */
   uint32_t level_height;
   /* A packed mip tail combines its origin with the texel swizzle by XOR. */
   uint32_t tile_xor;
   /* The tile the map walks: 128x128 texels of a four-byte element, 256x128 of
    * a two-byte one, and 64x64 of the sixteen-byte texel a four-sample image
    * has (ps5vk_tile_extent). */
   uint32_t tile_width;
   uint32_t tile_height;
   /* The element's own size in bytes: two or four, which selects the map. */
   uint32_t element_bytes;
   /* One or four: a four-sample side's texel is four samples in four 0x4000-byte
    * planes inside the tile, which ps5vk_image_copy_address's sample names
    * (Phase C8). */
   uint32_t samples;
   /* Whether the side is a depth image, whose tile map differs from a colour
    * one's: ps5vk_image_copy_address walks ps5vk_tiled_depth_offset for it
    * (Phase C5's readbacks proved that map on the console). */
   bool depth;
   bool tiled;
   /* pcsx2-vk (vk-285-113): a side whose memory only the CPU touches -- the
    * buffer of a readback whose usage is transfer alone, which no shader, no
    * draw and no GPU copy reads. What the CPU writes there is read by the CPU
    * through its own cache, so the copy neither evicts the destination's lines
    * before it writes nor after (ps5vk_queue.c). Everything else is a side the
    * GPU may read, and its lines leave the cache as before. */
   bool host_only;
};

/* What a recorded event action does when the queue reaches its split
 * (ps5vk_sync.c records them, ps5vk_queue.c executes them). */
enum ps5vk_event_action {
   PS5VK_EVENT_ACTION_NONE = 0,
   PS5VK_EVENT_ACTION_SET,
   PS5VK_EVENT_ACTION_RESET,
   PS5VK_EVENT_ACTION_WAIT,
};

/* One split of a command buffer: a CPU copy it recorded, a scaled blit it has
 * to resample, or -- with no bytes and no addresses -- a synchronization split
 * with nothing to copy (ps5vk_cmd_buffer_split). after_words is where the split
 * falls in that buffer's words: the GPU has to finish everything recorded
 * before it before the CPU work, and everything recorded after it has to see
 * what that work wrote (ps5vk_queue.c). */
struct ps5vk_memory_copy {
   uint64_t source;
   uint64_t destination;
   uint64_t bytes;
   uint32_t after_words;
   /* A fill (vkCmdFillBuffer, Phase C2): the queue writes fill_value over
    * destination .. destination + bytes instead of copying, and source is then
    * unused. */
   bool fill;
   uint32_t fill_value;
   /* A copy whose texels are four-byte and whose bytes must be swapped as they
    * move: an upload into, or a readback out of, an image whose format's storage
    * is reversed (ps5vk_format.storage_reversed). Zero means no swap, which is
    * every other record; a nonzero value is the texel's size and the four bytes
    * are reversed one texel at a time. */
   uint32_t reverse_texel_bytes;
   /* A clear (vkCmdClearColorImage and vkCmdClearDepthStencilImage): the queue
    * writes clear_texel over the region of destination_side that
    * destination_x/y and width/height name, through the side's own texel map. */
   bool clear;
   uint8_t clear_texel[16];
   /* A copy whose source this process owns: vkCmdUpdateBuffer snapshots the
    * application's data, and the command buffer frees it when it is reset or
    * destroyed, because the application may free its own copy the moment the
    * call returns. */
   void *owned_source;
   /* A scaled blit (vkCmdBlitImage with rectangles of different sizes): the
    * queue resamples the region texel by texel where a copy is one memcpy per
    * run (ps5vk_queue.c, ps5vk_blit_execute). */
   bool blit;
   bool linear;
   /* A resolve (vkCmdResolveImage): the queue averages the four sample words of
    * each source texel into the destination's one (ps5vk_resolve_execute). */
   bool resolve;
   /* An upload into tiled storage (vkCmdCopyBufferToImage into an image whose
    * texels are placed by the measured map, C7): the queue walks the region's
    * texels, reading source_pitch apart and writing each at
    * ps5vk_image_copy_address of destination_side, because a tiled row is not a
    * run of bytes. width and height are the region's, destination_x and
    * destination_y its first texel, and destination_texel_bytes the texel's. */
   bool image_write;
   /* An image copy (vkCmdCopyImage, a one-to-one vkCmdBlitImage, or a readback
    * into a buffer): the queue walks the region's runs through both sides'
    * maps at the split point (ps5vk_image_copy_execute). The two sides carry
    * the placement, source_x and source_y the region's first source texel,
    * destination_x and destination_y its first destination texel, width and
    * height its size, and source_texel_bytes the element the runs step by. One
    * record holds the whole region: the recording used to expand it into one
    * record a run, which a 4K four-sample depth copy (one run a texel) does not
    * have the memory for. */
   bool image_copy;
   /* pcsx2-vk (vk-285-113): an image copy into a buffer (vkCmdCopyImageToBuffer):
    * what the queue profile counts as a readback. */
   bool readback;
   uint64_t source_pitch;
   /* A query-result copy (vkCmdCopyQueryPoolResults): the queue writes one
    * result per query, query_count of them from query_first, into destination
    * with query_stride bytes between them, as query_flags ask
    * (ps5vk_query_execute). */
   bool query;
   const struct ps5vk_query_pool *query_pool;
   uint32_t query_first;
   uint32_t query_count;
   uint64_t query_stride;
   uint32_t query_flags;
   struct ps5vk_image_copy_side source_side;
   struct ps5vk_image_copy_side destination_side;
   /* The source rectangle's first texel, where the destination rectangle
    * starts, its size, and the source texels one destination texel covers per
    * axis (negative in a mirrored direction). */
   int32_t source_x;
   int32_t source_y;
   uint32_t destination_x;
   uint32_t destination_y;
   uint32_t width;
   uint32_t height;
   /* The two sides' texel sizes and formats: a nearest blit between them is a
    * decode of the sampler's fetch into the destination's four bytes, and a
    * filtered one needs the same four-byte format on both sides
    * (ps5vk_image.c, ps5vk_blit_execute). */
   uint32_t source_texel_bytes;
   uint32_t destination_texel_bytes;
   VkFormat source_format;
   VkFormat destination_format;
   float source_step_x;
   float source_step_y;
   /* An event action (vkCmdSetEvent and neighbours, Phase B5): the queue sets,
    * resets or waits for this event's flag at this split point, which is what
    * puts the event's place in a submission's order into the split order. A
    * record with an action carries nothing else. */
   struct ps5vk_event *event;
   uint8_t event_action;
   /* pcsx2-vk: why a synchronization split (one with no work of its own) was
    * recorded, for the queue profile (enum ps5vk_split_reason). */
   uint8_t split_reason;
};

/* pcsx2-vk: the causes of a synchronization split, and the kinds the queue
 * profile counts step boundaries by (ps5vk_queue.c). */
/* pcsx2-vk: the most images one draw's sampled-image list keeps (struct
 * ps5vk_cmd_buffer, draw_sampled); a draw that samples more counts as having
 * sampled every image. PCSX2's draws sample at most three. */
#define PS5VK_DRAW_SAMPLED_MAX 16

/* pcsx2-vk (vk-285-120): the images sampled since the GPU last drained (struct
 * ps5vk_cmd_buffer, sampled_images) as a set: open addressing over slots whose
 * stamp says whether they hold an image of the current list, so the drain that
 * forgets the list is one increment however many images it held
 * (ps5vk_cmd_buffer.c). The walks of the plain list it replaces were ~5% of
 * PCSX2's GS thread in Ratchet & Clank at 6x: 6,081 draws a frame, each asking
 * about its colour targets and its sampled images, against ~150 listed images
 * (vk-285-118's profile). */
struct ps5vk_sampled_slot {
   uint64_t address;
   uint32_t stamp;
};

struct ps5vk_sampled_set {
   /* capacity slots, a power of two; NULL and 0 before the first image. */
   struct ps5vk_sampled_slot *slots;
   uint32_t capacity;
   /* The images in the current list: at most half the slots, so a probe
    * always reaches a slot of another stamp. */
   uint32_t count;
   /* The current list's stamp. A slot of any other stamp is empty; 0 is never
    * a list's, and the slots are cleared when the stamp wraps. */
   uint32_t stamp;
};

enum ps5vk_split_reason {
   PS5VK_SPLIT_UNKNOWN = 0,
   PS5VK_SPLIT_SAMPLE_COLOUR,
   PS5VK_SPLIT_SAMPLE_DEPTH,
   PS5VK_SPLIT_DEPTH_END,
   PS5VK_SPLIT_COMPUTE,
   /* pcsx2-vk: a draw renders into an image an earlier draw sampled
    * (PS5VK_WAR_BARRIER, ps5vk_draw.c). */
   PS5VK_SPLIT_WAR,
};
enum ps5vk_split_kind {
   PS5VK_SPLIT_KIND_SYNC_OTHER,
   PS5VK_SPLIT_KIND_SAMPLE_COLOUR,
   PS5VK_SPLIT_KIND_SAMPLE_DEPTH,
   PS5VK_SPLIT_KIND_DEPTH_END,
   PS5VK_SPLIT_KIND_COMPUTE,
   PS5VK_SPLIT_KIND_COPY,
   PS5VK_SPLIT_KIND_FILL,
   PS5VK_SPLIT_KIND_CLEAR,
   PS5VK_SPLIT_KIND_BLIT,
   PS5VK_SPLIT_KIND_RESOLVE,
   PS5VK_SPLIT_KIND_UPLOAD,
   PS5VK_SPLIT_KIND_IMAGE_COPY,
   PS5VK_SPLIT_KIND_QUERY,
   PS5VK_SPLIT_KIND_EVENT,
   PS5VK_SPLIT_KIND_COUNT,
};

/* pcsx2-vk: whether a recorded split carries no work of its own -- no copy,
 * fill, clear, blit, resolve, upload, image copy, query result or event: the
 * step boundary alone (ps5vk_cmd_buffer_split's own record). */
static inline bool
ps5vk_memory_copy_is_sync(const struct ps5vk_memory_copy *record)
{
   return record->bytes == 0 && !record->fill && !record->clear && !record->blit &&
          !record->resolve && !record->image_write && !record->image_copy && !record->query &&
          record->event_action == 0;
}

/* One region of vkCmdCopyImage or vkCmdBlitImage, in the shape both entry
 * points share: one level and one layer of each image, the texel the region
 * starts at on each side, and its extent (ps5vk_image.c, Phase C7). */
struct ps5vk_image_copy {
   VkImageSubresourceLayers source;
   VkImageSubresourceLayers destination;
   VkOffset3D source_offset;
   VkOffset3D destination_offset;
   VkExtent3D extent;
   /* A blit's source rectangle -- source_offset to source_end, which the
    * destination extent above scales onto -- and the two images' formats and
    * texel sizes. A mirrored blit's source_end is below its source_offset,
    * which the transform's sign keeps. */
   VkOffset3D source_end;
   VkFormat source_format;
   VkFormat destination_format;
   uint32_t source_texel_bytes;
   uint32_t destination_texel_bytes;
};

/* A vertex buffer bound for the next draws (vkCmdBindVertexBuffers2); a
 * binding that was never bound has size 0. */
struct ps5vk_vertex_buffer {
   uint64_t address;
   uint64_t size;
};

/* The descriptor sets this driver binds: **four**, which is the number it
 * advertises (VkPhysicalDeviceLimits.maxBoundDescriptorSets,
 * ps5vk_physical_device.c), and it advertises exactly what it binds.
 *
 * Three caps exist and they are a deliberate split, not a disagreement to be
 * reconciled: the compiler wrapper caps a *program* at eight sets
 * (PSBC_MAX_DESCRIPTOR_SETS, tooling/psbc/patch-descriptor-sets.py), the
 * compiler core at thirty-two (MAX_SETS, radv_constants.h), and the driver at
 * the specification's floor of four. R7 made the mechanism general on the
 * compiler side while the driver stayed at that floor, so an application that
 * one day needs more than four sets is a driver change -- widen this constant
 * and the tables it sizes -- and not another compiler project. Do not "fix" the
 * difference by narrowing the wrapper or by widening this past what is proved:
 * more than four is refused by name (ps5vk_CmdBindDescriptorSets,
 * ps5vk_draw.c). */
#define PS5VK_DESCRIPTOR_SET_COUNT 4

struct ps5vk_descriptor_set;

enum ps5vk_pipeline_stage {
   PS5VK_PIPELINE_STAGE_VERTEX,
   PS5VK_PIPELINE_STAGE_PIXEL,
   PS5VK_PIPELINE_STAGE_COUNT,
};

/* A command buffer (ps5vk_cmd_buffer.c, ps5vk_draw.c). */
/* One chunk of register tables: room for about 200 draws' tables
 * (ps5vk_cmd_buffer.c). */
#define PS5VK_TABLE_CHUNK_BYTES UINT64_C(0x40000)

/* One GPU-visible chunk of a command buffer's register tables. It is on two
 * lists: its command buffer's, and the device's, which the console test
 * runner reads for its capture (ps5vk_debug.h, ps5vk_debug_table_chunks). */
struct ps5vk_table_chunk {
   struct ps5vk_direct_mapping mapping;
   struct ps5vk_table_chunk *next_in_buffer;
   struct ps5vk_table_chunk *next_in_device;
   /* pcsx2-vk: the bytes from the chunk's start that tables of the current
    * recording reach (ps5vk_cmd_buffer_table), which a deferred table flush
    * evicts at submission (PS5VK_DEFER_TABLE_FLUSH, ps5vk_queue.c). */
   size_t used;
};

#define PS5VK_DYNAMIC_UNIFORM_COUNT 8

/* pcsx2-vk (vk-285-58, reg_cache): the register values a recording's words
 * have programmed since the GPU's state was last unknown to it, for the
 * context and SH registers below PS5VK_REG_SHADOW_COUNT (a bit per register
 * says the value is known), and the last linked uniform (UCONFIG) records.
 * The state is unknown at the start of every recording and after any words a
 * draw did not record itself or any copy or split record: a draw that finds
 * the words or the records moved on since the last draw that brought the
 * shadow up to date forgets it (ps5vk_draw.c), so a new step -- which the
 * queue submits as a DCB of its own -- starts with every register written.
 * The stamps mark the registers the draw being recorded writes, so only the
 * last of two records for one register counts. */
#define PS5VK_REG_SHADOW_COUNT 1024u
#define PS5VK_REG_SHADOW_UNIFORMS 3u
struct ps5vk_reg_shadow {
   uint32_t cx[PS5VK_REG_SHADOW_COUNT];
   uint32_t sh[PS5VK_REG_SHADOW_COUNT];
   uint64_t cx_known[PS5VK_REG_SHADOW_COUNT / 64];
   uint64_t sh_known[PS5VK_REG_SHADOW_COUNT / 64];
   uint32_t cx_stamp[PS5VK_REG_SHADOW_COUNT];
   uint32_t sh_stamp[PS5VK_REG_SHADOW_COUNT];
   uint32_t stamp;
   struct ps5vk_agc_register uc[PS5VK_REG_SHADOW_UNIFORMS];
   bool uc_known;
   uint32_t words_end;
   uint32_t copies_end;
};

struct ps5vk_cmd_buffer {
   struct vk_command_buffer vk;
   /* The PM4 words recorded into it, which submission copies into the
   * queue's buffer. */
   struct util_dynarray words;
   /* GPU-visible chunks holding the register tables the words point at, the
    * chunk in use and the bytes used in it. */
   struct ps5vk_table_chunk *table_chunks;
   struct ps5vk_table_chunk *table_chunk;
   size_t table_bytes_used;
   /* pcsx2-vk: a table of this recording was not evicted when it was written
    * (PS5VK_DEFER_TABLE_FLUSH): the queue evicts the chunks' used bytes at
    * submission. */
   bool tables_deferred;
   /* The bound graphics pipeline, or NULL. */
   struct ps5vk_pipeline *pipeline;
   /* The descriptor sets bound for the next draws, by set index
    * (vkCmdBindDescriptorSets; ps5vk_descriptor_set.c), and the dynamic offset
    * each was bound with (VkBindDescriptorSetsInfo.pDynamicOffsets, D1). */
   struct ps5vk_descriptor_set *descriptor_sets[PS5VK_DESCRIPTOR_SET_COUNT];
   uint32_t descriptor_set_offsets[PS5VK_DESCRIPTOR_SET_COUNT][PS5VK_DYNAMIC_UNIFORM_COUNT];
   /* The sets vkCmdPushDescriptorSetKHR wrote (VK_KHR_push_descriptor), linked
    * through next_in_pool: the command buffer's own, one per set index and set
    * layout a push named, each updated in place by later pushes because a push
    * changes only the descriptors it writes. A push binds its set through
    * descriptor_sets like vkCmdBindDescriptorSets, and a draw builds its tables
    * from the records at record time (ps5vk_draw.c), so a push after a draw
    * changes nothing that draw recorded. They live until recording starts over
    * or the command buffer is destroyed, so a pointer that meta state saved
    * across an operation still names a set when it is restored
    * (ps5vk_descriptor_set.c, ps5vk_cmd_buffer_free_push_sets). */
   struct ps5vk_descriptor_set *push_sets;
   /* The compute pipeline vkCmdBindPipeline bound for the next dispatches
    * (Phase D2). */
   struct ps5vk_pipeline *compute_pipeline;
   /* Every colour target rendered to (struct ps5vk_render_target): submission
    * evicts their CPU cache lines and starts with the wait packets of
    * swapchain buffers (ps5vk_queue.c). */
   struct util_dynarray targets;
   /* pcsx2-vk (vk-285-120): targets by address, for the lookups a draw makes
    * per sampled image and per attachment (ps5vk_cmd_buffer_find_target):
    * open addressing, each slot an entry's index plus one (0 is an empty
    * slot), an address's first entry only. target_indexed counts the entries
    * the slots cover; entries appended since are indexed on the next lookup,
    * whoever appended them. */
   uint32_t *target_slots;
   uint32_t target_slot_capacity;
   uint32_t target_indexed;
   /* pcsx2-vk (PS5VK_WAR_BARRIER): the images (uint64_t addresses) draws and
    * dispatches sampled since the GPU last drained -- a synchronization split
    * or an in-stream barrier -- and whether one sampled more images than
    * draw_sampled holds, which counts as having sampled every image. A draw
    * that renders into one of them first waits for the GPU to drain, the way a
    * draw that samples a rendered image does: nothing else orders an earlier
    * draw's texture fetches against a later draw's colour or depth writes,
    * because vkCmdPipelineBarrier records nothing (ps5vk_draw.c). Without it a
    * clear that follows a copy out of the same target in the same step can land
    * before the copy has read it (R&C: sky-coloured 32x32 blocks, vk-285-25).
    * vk-285-120: a set (struct ps5vk_sampled_set), no longer a list walked
    * once per colour target and once per sampled image of every draw. */
   struct ps5vk_sampled_set sampled_images;
   bool sampled_overflow;
   /* pcsx2-vk (vk-285-72): whether the recording has drained the GPU yet -- an
    * in-stream barrier or any split -- and whether it recorded a GPU upload
    * (ps5vk_private.h, gpu_uploads) before that. The sampled-image list only
    * knows this recording's draws, so the queue splits in front of a command
    * buffer whose upload came before its first drain when a command buffer
    * earlier in the same submission left samples undrained (ps5vk_queue_run):
    * the drain the CPU upload's own split used to give. */
   bool drained;
   bool upload_before_drain;
   /* The images the draw or dispatch being recorded samples, joined to
    * sampled_images once its own barrier is decided. */
   uint64_t draw_sampled[PS5VK_DRAW_SAMPLED_MAX];
   uint32_t draw_sampled_count;
   /* pcsx2-vk (late_display_wait): the swapchain buffers whose VideoOut wait
    * this recording holds in front of its first rendering into them
    * (ps5vk_cmd_buffer_display_wait), one bit per buffer index, and the word
    * offset of the first such wait (UINT32_MAX for none). */
   uint32_t display_waits;
   uint32_t display_wait_at;
   /* pcsx2-vk (vk-285-39, cpu_transfers): the clears recorded as renderings,
    * for the queue profile. */
   uint32_t gpu_clears;
   /* The CPU copies and synchronization splits recorded into it, in record
    * order: the queue submits the words before each of them and waits for
    * those to have run before the words after it do (ps5vk_queue.c). A record
    * with no bytes is a split with no copy: a draw that samples a target an
    * earlier draw in the same command buffer rendered into (ps5vk_draw.c). */
   struct util_dynarray copies;
   /* Whether a rendering is active, the smallest extent among its bound
    * attachments -- what a draw's scissor is clamped to (ps5vk_draw.c,
    * ps5vk_draw_scissor) -- and its CB_COLOR0 registers. */
   bool rendering;
   VkExtent2D target_extent;
   /* One row per colour attachment the rendering declares, in attachment order:
    * the draw copies as many rows into its context stream as the rendering has
    * attachments (ps5vk_draw.c). */
   struct ps5vk_agc_register target_registers[PS5VK_MAX_COLOR_TARGETS]
                                           [PS5VK_TARGET_REGISTER_COUNT];
   /* How many of those rows the last begin-rendering filled: the rendering's
    * colour attachment count, or 1 when it has none and every draw still
    * programs AGC's defaults (ps5vk_draw.c). The draw's context stream reserves
    * and copies this many rows. */
   uint32_t colour_attachment_count;
   /* pcsx2-vk: the images the current rendering writes -- its colour
    * attachments and its depth attachment -- which a draw marks unflushed
    * again after the split in front of it (ps5vk_draw.c). */
   void *rendering_targets[PS5VK_MAX_COLOR_TARGETS + 1];
   uint32_t rendering_target_count;
   /* The rasterizer registers a four-sample target needs, and how many of them
    * this rendering has: zero for a one-sample one (Phase C8). */
   uint32_t multisample_count;
   struct ps5vk_agc_register multisample_registers[PS5VK_MULTISAMPLE_REGISTER_COUNT];
   /* The rendering's depth attachment, when it has one: the DB registers every
    * draw's table then carries, after the colour target's (Phase C5). */
   bool depth_bound;

   /* Whether that attachment carries a stencil plane. Vulkan ignores the
    * stencil test when the rendering has no stencil attachment, so a draw
    * programs the stencil state words and DB_DEPTH_CONTROL's stencil bits only
    * when this is set (round 12). */
   bool stencil_bound;
   /* The depth attachment's format, which decides the words a depth-biased
    * pipeline's draw records: only the D32 float depth word is measured, so a
    * bias through another depth format is refused by name at the draw
    * (ps5vk_draw.c, R1). VK_FORMAT_UNDEFINED when no depth attachment is
    * bound, where Vulkan makes the bias inert. */
   VkFormat depth_format;
   struct ps5vk_agc_register depth_registers[PS5VK_DEPTH_REGISTER_COUNT];
   /* The rendering's attachment, for the clears vk_meta draws into it. */
   struct vk_meta_rendering_info render;
   /* Vertex buffers bound for the next draws. */
   struct ps5vk_vertex_buffer vertex_buffers[PS5VK_MAX_VERTEX_BINDINGS];
   /* The push-constant bytes recorded so far; a draw whose pipeline reads
    * push constants copies them into a GPU-visible buffer. */
   uint8_t push_constants[PS5VK_MAX_PUSH_CONSTANT_BYTES];
   /* The index buffer bound for the next indexed draws, its type, the bytes
    * its binding covers. Each indexed draw writes its INDEX_TYPE register
    * (ps5vk_draw.c). The size is what V0-robust clamps a draw's index
    * count to, so a count past the bound fetches no index outside it. */
   struct {
      uint64_t address;
      uint64_t size;
      VkIndexType type;
   } index_buffer;
   /* pcsx2-vk (vk-285-58): what this recording's draws have programmed
    * (struct ps5vk_reg_shadow, reg_cache). */
   struct ps5vk_reg_shadow reg_shadow;
   /* pcsx2-vk (vk-285-61): the GPU trace of this recording (gpu_trace_on):
    * whether its first draw wrote the start timestamp, the barrier timestamps
    * it wrote and whether it traced a display wait. */
   bool trace_started;
   bool trace_display;
   uint32_t trace_barriers;
   /* pcsx2-vk (vk-285-86): whether this recording's commands go to the
    * recorder's thread (ps5vk_record_begin), and the recorder's count of
    * commands handed over when this command buffer's last one was: it has
    * encoded all of them once its own count reaches it (ps5vk_record.c).
    * pcsx2-vk (vk-285-97): the count is in the ring's bytes, and the fast
    * wrappers leave it alone (ps5vk_record_end_cmd sets it).
    * pcsx2-vk (vk-285-96): a cache line of their own. The application's
    * thread reads record_deferred and writes record_seq for every command,
    * while the recorder's thread reads the trace fields above for every draw
    * it encodes; on one line, the two threads (on different CCXs in PCSX2's
    * layout) kept taking it from each other. */
   char record_pad_before[64];
   bool record_deferred;
   uint64_t record_seq;
   char record_pad_after[64];
};

/* pcsx2-vk (vk-285-61): the GPU trace's slots, 8-byte timestamps after the
 * fence in the gpu_fence page (ps5vk_device.gpu_trace_on), and the timestamp
 * packet V0-query measured (ps5vk_query.c: RELEASE_MEM, BOTTOM_OF_PIPE_TS,
 * the 100 MHz clock). */
#define PS5VK_TRACE_OFFSET 64u
#define PS5VK_TRACE_START 0u
#define PS5VK_TRACE_END 1u
#define PS5VK_TRACE_DISPLAY_BEFORE 2u
#define PS5VK_TRACE_DISPLAY_AFTER 3u
#define PS5VK_TRACE_FIRST_BARRIER 4u
#define PS5VK_TRACE_SLOTS 1900u
#define PS5VK_TRACE_FRAMES 12u
#define PS5VK_TRACE_WORDS 8u
static inline void
ps5vk_encode_trace_timestamp(uint32_t *out, const void *fence_page, uint32_t slot)
{
   const uint64_t address =
      (uint64_t)(uintptr_t)fence_page + PS5VK_TRACE_OFFSET + (uint64_t)slot * sizeof(uint64_t);
   out[0] = UINT32_C(0xc0064900);
   out[1] = UINT32_C(0x0030c528);
   out[2] = UINT32_C(0x63000000);
   out[3] = (uint32_t)address;
   out[4] = (uint32_t)(address >> 32);
   out[5] = 0;
   out[6] = 0;
   out[7] = 0;
}

/* pcsx2-vk (vk-285-58): forgets every register value the recording's shadow
 * holds (struct ps5vk_reg_shadow). */
static inline void
ps5vk_reg_shadow_forget(struct ps5vk_reg_shadow *shadow)
{
   memset(shadow->cx_known, 0, sizeof(shadow->cx_known));
   memset(shadow->sh_known, 0, sizeof(shadow->sh_known));
   shadow->uc_known = false;
   shadow->words_end = UINT32_MAX;
   shadow->copies_end = UINT32_MAX;
}

/* A command-buffer state a meta operation replaces, kept across it: Mesa's
 * meta code binds its own pipeline, vertex buffer, descriptor sets, push
 * constants and dynamic state, and the application's must survive
 * (ps5vk_draw.c). */
struct ps5vk_meta_saved_state {
   struct ps5vk_pipeline *pipeline;
   struct ps5vk_vertex_buffer vertex_buffers[PS5VK_MAX_VERTEX_BINDINGS];
   struct ps5vk_descriptor_set *descriptor_sets[PS5VK_DESCRIPTOR_SET_COUNT];
   uint32_t descriptor_set_offsets[PS5VK_DESCRIPTOR_SET_COUNT][PS5VK_DYNAMIC_UNIFORM_COUNT];
   uint8_t push_constants[PS5VK_MAX_PUSH_CONSTANT_BYTES];
   struct vk_dynamic_graphics_state dynamic;
};

extern const struct vk_command_buffer_ops ps5vk_cmd_buffer_ops;

/* Space for bytes of register tables in cmd_buffer's GPU-visible chunks, or
 * NULL after recording VK_ERROR_OUT_OF_DEVICE_MEMORY. The result is aligned
 * to alignment, which descriptors need: a descriptor names a 256-byte aligned
 * address (ps5vk_buffer.c). */
void *
ps5vk_cmd_buffer_table(struct ps5vk_cmd_buffer *cmd_buffer, size_t bytes, size_t alignment);

/* Frees the sets vkCmdPushDescriptorSetKHR made for cmd_buffer: when recording
 * starts over and when the command buffer is destroyed (ps5vk_cmd_buffer.c). */
void
ps5vk_cmd_buffer_free_push_sets(struct ps5vk_cmd_buffer *cmd_buffer);

/* Records a synchronization split with no copy at this point in cmd_buffer's
 * words: the queue submits the words recorded before it, waits for that step to
 * complete, and only then runs the words recorded after it (ps5vk_queue.c).
 * With flush_depth, the step first flushes the depth block's caches
 * (FLUSH_AND_INV_DB_DATA_TS), because the queue's own end-of-step barrier is the
 * colour one (pcsx2-vk). False, and the command buffer records an error, when
 * there is no memory for the record. */
bool
ps5vk_cmd_buffer_split(struct ps5vk_cmd_buffer *cmd_buffer, bool flush_depth,
                       uint8_t reason);

/* pcsx2-vk: the in-stream colour barrier (PS5VK_GPU_WAIT). A split makes the
 * CPU wait for the colour flush: the queue ends the step with RELEASE_MEM event
 * 45 and the completion marker, polls for the marker and only then submits the
 * rest (ps5vk_cmd_buffer_split) -- ~50 us a split on the console, and PCSX2's
 * full-barrier draws ask for ~220 of them a frame (vk-285-21). This is the same
 * wait on the GPU: a RELEASE_MEM that flushes and invalidates the colour caches
 * as the barrier does and, once it has, writes a fence value, then a
 * WAIT_REG_MEM64 that holds the command processor until the fence reaches that
 * value. It is the sequence RADV's gfx10 cache flush writes for a colour write
 * read by a later draw (FLUSH_AND_INV_CB_DATA_TS with a 32-bit write, then
 * WAIT_REG_MEM).
 *
 * Every field is one the console has run:
 *   - RELEASE_MEM: dword 1 is the colour barrier's (event 45, index 5, GLV_INV |
 *     GL1_INV), dword 2 the completion marker's (DST_SEL memory, DATA_SEL 32-bit
 *     value), then the address, the value and two zero words, as the marker's
 *     (ps5vk_queue.c; host/agc/agc_host.cpp models both);
 *   - WAIT_REG_MEM64: the AGC helper's wait-until-safe packet
 *     (sceAgcDriverWaitUntilSafeForRendering; host/agc/agc_host.cpp): memory
 *     space, PFP engine, cache policy bypass, a 64-bit address, reference and
 *     mask, poll interval 0x40 -- with the function GEQUAL (5) where the helper
 *     waits for EQUAL (3), so the queue can release a wait that never passes by
 *     writing a larger value itself (ps5vk_queue_run_step).
 *
 * The fence is the first eight bytes of the device's gpu_fence mapping: the
 * wait compares 64 bits and the RELEASE_MEM writes the low 32, so the high word
 * stays 0. The queue zeroes the fence before every step (ps5vk_queue.c), and the
 * values one step waits for rise in record order. */
#define PS5VK_GPU_BARRIER_RELEASE_HEADER UINT32_C(0xc0064900)
#define PS5VK_GPU_BARRIER_RELEASE_EVENT UINT32_C(0x0000c52d)
#define PS5VK_GPU_BARRIER_RELEASE_DATA UINT32_C(0x20000000)
#define PS5VK_GPU_BARRIER_WAIT_HEADER UINT32_C(0xc0079300)
#define PS5VK_GPU_BARRIER_WAIT_GEQUAL UINT32_C(0x06000115)
#define PS5VK_GPU_BARRIER_WAIT_POLL UINT32_C(0x40)
#define PS5VK_GPU_BARRIER_WORDS 17
/* The fence values a barrier writes stay below this one, which the queue writes
 * to release every wait at once (ps5vk_queue_run_step's rescue). */
#define PS5VK_GPU_FENCE_RELEASED UINT32_C(0xfffffff0)

/* pcsx2-vk (vk-285-59): the wait's poll interval, which the barrier takes from
 * the device (ps5vk_device.barrier_poll): the AGC helper's 0x40 by default,
 * RADV's 4 (radv_cp_wait_mem) or 1 with the live flags vk_poll4 / vk_poll1. A
 * wait whose first read fails reads again only after the interval, and on the
 * original PS5 each barrier cost ~55 us, however little it waited for
 * (vk-285-58's probe). */
/* pcsx2-vk (vk-285-60): me makes the wait the ME's instead of the PFP's (the
 * engine RADV's radv_cp_wait_mem leaves it on). vk-285-59's probe on the
 * original PS5 at firmware 4.03: every step whose PFP wait had to wait was held
 * until the next vblank (25 runs of 25, 30 barriers as long as 300), while the
 * barrier itself cost 0.56 us with the wait on the ME. */
#define PS5VK_GPU_BARRIER_WAIT_PFP UINT32_C(0x100)
static inline void
ps5vk_encode_gpu_barrier(uint32_t *out, uint64_t fence, uint32_t value, uint32_t poll, bool me)
{
   const uint32_t low = (uint32_t)fence, high = (uint32_t)(fence >> 32);
   out[0] = PS5VK_GPU_BARRIER_RELEASE_HEADER;
   out[1] = PS5VK_GPU_BARRIER_RELEASE_EVENT;
   out[2] = PS5VK_GPU_BARRIER_RELEASE_DATA;
   out[3] = low;
   out[4] = high;
   out[5] = value;
   out[6] = 0;
   out[7] = 0;
   out[8] = PS5VK_GPU_BARRIER_WAIT_HEADER;
   out[9] = me ? PS5VK_GPU_BARRIER_WAIT_GEQUAL & ~PS5VK_GPU_BARRIER_WAIT_PFP
               : PS5VK_GPU_BARRIER_WAIT_GEQUAL;
   out[10] = low;
   out[11] = high;
   out[12] = value;
   out[13] = 0;
   out[14] = UINT32_MAX;
   out[15] = UINT32_MAX;
   out[16] = poll != 0 ? poll : PS5VK_GPU_BARRIER_WAIT_POLL;
}

/* pcsx2-vk (vk-285-70): the same barrier with another end-of-pipe event in
 * RELEASE_MEM's first dword (its low six bits; the index and the GLV_INV |
 * GL1_INV cache action stay). CACHE_FLUSH_AND_INV_TS_EVENT flushes the depth
 * block's caches along with the colour block's (the register database's GFX10
 * value, 20; RADV picks it when both blocks need flushing), for a draw that
 * samples a depth image this command buffer rendered (depth_sample_gpu). */
#define PS5VK_CACHE_FLUSH_AND_INV_TS_EVENT UINT32_C(20)

/* pcsx2-vk (vk-285-72): CP DMA, the PM4 DMA_DATA packet (opcode 0x50, seven
 * words), in the layout RADV's radv_cs_emit_cp_dma writes for GFX9 and later and
 * AGC's own sceAgcDcbDmaData uses (KytyPS5's reimplementation of it; the
 * ps5-agc-gears homebrew fills a depth target through that helper on the
 * console):
 *   - word 1: ENGINE 0 (bit 0, the ME), SRC_CACHE_POLICY and DST_CACHE_POLICY 0,
 *     DST_SEL 3 (bits 20-21) and SRC_SEL 3 (bits 29-30) -- both addresses through
 *     L2, which RADV uses from GFX9 on ("coherent and faster") -- and CP_SYNC
 *     (bit 31) on a copy's last packet: the ME then waits until every DMA
 *     before it has written before it takes the next packet, so a draw after the
 *     copy reads what it wrote;
 *   - words 2-5: the source address, then the destination, low word first;
 *   - word 6: the byte count (bits 0-25), with the write confirm on (DIS_WC,
 *     bit 31, clear) and no address-space or increment overrides.
 * The step's completion marker ends with GL2_WB | GL2_INV (control 0x30c), so
 * what the copy left in L2 reaches memory by the time the CPU reads it. */
#define PS5VK_DMA_HEADER UINT32_C(0xc0055000)
#define PS5VK_DMA_L2_TO_L2 UINT32_C(0x60300000)
#define PS5VK_DMA_CP_SYNC UINT32_C(0x80000000)
#define PS5VK_DMA_WORDS 7
/* The most one packet moves, a multiple of 32 bytes (RADV's
 * cp_dma_max_byte_count for GFX9 and later). */
#define PS5VK_DMA_MAX_BYTES UINT32_C(0x3ffffe0)
static inline void
ps5vk_encode_dma_copy(uint32_t *out, uint64_t destination, uint64_t source, uint32_t bytes,
                      bool sync)
{
   out[0] = PS5VK_DMA_HEADER;
   out[1] = PS5VK_DMA_L2_TO_L2 | (sync ? PS5VK_DMA_CP_SYNC : 0);
   out[2] = (uint32_t)source;
   out[3] = (uint32_t)(source >> 32);
   out[4] = (uint32_t)destination;
   out[5] = (uint32_t)(destination >> 32);
   out[6] = bytes & UINT32_C(0x3ffffff);
}
static inline void
ps5vk_encode_gpu_barrier_event(uint32_t *out, uint64_t fence, uint32_t value, uint32_t poll,
                               bool me, uint32_t event)
{
   ps5vk_encode_gpu_barrier(out, fence, value, poll, me);
   out[1] = (PS5VK_GPU_BARRIER_RELEASE_EVENT & ~UINT32_C(0x3f)) | (event & UINT32_C(0x3f));
}

/* pcsx2-vk (vk-285-70): the in-stream barrier for a draw that samples a depth
 * image this command buffer rendered (depth_sample_gpu): as
 * ps5vk_cmd_buffer_gpu_barrier, and it marks the depth targets flushed too,
 * since its barrier's event flushes the depth block (encode it with
 * ps5vk_encode_gpu_barrier_event and PS5VK_CACHE_FLUSH_AND_INV_TS_EVENT). 0 in
 * the same cases, and when depth_sample_gpu is off: the caller then splits with
 * the depth flush. */
uint32_t
ps5vk_cmd_buffer_gpu_barrier_depth(struct ps5vk_cmd_buffer *cmd_buffer);

/* Stands an in-stream colour barrier in for a split at this point of
 * cmd_buffer's words: returns the fence value the draw's barrier writes and
 * waits for, and marks every colour target flushed, as a split does. 0 when the
 * barrier is off (PS5VK_GPU_WAIT, the live flag, a rescue), and when a
 * synchronization split already stands here -- nothing recorded since, so the
 * step boundary drains everything -- and the caller splits instead
 * (ps5vk_draw.c). */
uint32_t
ps5vk_cmd_buffer_gpu_barrier(struct ps5vk_cmd_buffer *cmd_buffer);

/* pcsx2-vk (late_display_wait): records the VideoOut wait for a swapchain
 * buffer at this point of cmd_buffer's words -- in front of the first
 * rendering into it -- once per recording and buffer, the packet the queue
 * otherwise puts at the submission's start. False, and the command buffer
 * records an error, when the helper or the memory fails. */
bool
ps5vk_cmd_buffer_display_wait(struct ps5vk_cmd_buffer *cmd_buffer, int video,
                              uint32_t buffer_index);

/* pcsx2-vk (vk-285-37): looks up AGC's colour target defaults once for the
 * process (ps5vk_draw.c); ps5vk_CreateDevice calls it right after sceAgcInit. */
void
ps5vk_draw_load_target_defaults(void);

struct ps5vk_device;

/* Whether an attachment of this size, sample count and depth format (or
 * VK_FORMAT_UNDEFINED for colour) is one this driver renders into
 * (ps5vk_draw.c). */
bool
ps5vk_attachment_size_supported(const struct ps5vk_device *device, VkExtent2D extent,
                                VkSampleCountFlagBits samples, VkFormat depth_format);

/* pcsx2-vk (PS5VK_WAR_BARRIER): the sampled-image list (struct ps5vk_cmd_buffer,
 * sampled_images). forget: the GPU drained, so no earlier sample is still in
 * flight. sampled_earlier: whether a draw since the last drain sampled the
 * image at address. note_draw_samples: joins the recording draw's or
 * dispatch's samples to the list. */
void
ps5vk_cmd_buffer_forget_samples(struct ps5vk_cmd_buffer *cmd_buffer);
bool
ps5vk_cmd_buffer_sampled_earlier(const struct ps5vk_cmd_buffer *cmd_buffer, uint64_t address);
void
ps5vk_cmd_buffer_note_draw_samples(struct ps5vk_cmd_buffer *cmd_buffer);

/* pcsx2-vk (vk-285-120): the first entry of cmd_buffer's targets whose address
 * is address, or NULL -- what a walk of the list from its start finds, through
 * the index (struct ps5vk_cmd_buffer, target_slots). */
struct ps5vk_render_target *
ps5vk_cmd_buffer_find_target(struct ps5vk_cmd_buffer *cmd_buffer, const void *address);

/* pcsx2-vk: evicts a table the draw wrote into cmd_buffer's table chunks, or
 * with PS5VK_DEFER_TABLE_FLUSH leaves it to the queue (ps5vk_private.h,
 * defer_table_flush). */
void
ps5vk_cmd_buffer_flush_table(struct ps5vk_cmd_buffer *cmd_buffer, const void *table, size_t bytes);

/* Records that cmd_buffer cannot encode a command: logs why, and recording
 * ends with result at vkEndCommandBuffer. */
void PRINTFLIKE(6, 7)
ps5vk_cmd_buffer_error(struct ps5vk_cmd_buffer *cmd_buffer, VkResult result,
                       const char *command, const char *file, int line, const char *format, ...);
#define ps5vk_cmd_buffer_refuse(cmd_buffer, result, ...)                                         \
   ps5vk_cmd_buffer_error(cmd_buffer, result, __func__, __FILE__, __LINE__, __VA_ARGS__)

struct ps5vk_device {
   struct vk_device vk;
   struct vk_device_dispatch_table command_dispatch;
   /* The one queue of the one queue family, when the application requested it. */
   struct ps5vk_queue queue;
   bool queue_initialized;
   /* Live VkDeviceMemory objects, at most PS5VK_MAX_MEMORY_ALLOCATIONS. */
   int32_t memory_allocation_count;
   /* VideoOut, while a swapchain owns it (ps5vk_wsi.c). */
   struct ps5vk_video_out *video_out;
   /* Mesa's shared meta operations, which draw the colour clears
    * (ps5vk_draw.c); initialised with the device. */
   struct vk_meta_device meta;
   bool meta_initialized;
   /* The 16-byte block the last draw's push constants were copied into, and its
    * size in bytes: what vkCmdPushConstants reaches a stage through, kept for
    * the debug API so a probe can assert the upload rather than infer it from
    * pixels (R9, ps5vk_debug.h). Zero before the first draw. */
   void *push_constant_block;
   uint32_t push_constant_bytes;
   /* The 16-byte descriptor entry the reserved set-0 binding got in the last
    * draw's table -- its address, the stride word and all -- so a probe can read
    * the whole chain back (R9's answer needed exactly that). */
   const uint32_t *push_constant_descriptor;
   /* Where the last draw programmed the push-constant pointer and what it wrote
    * there, for the debug API: UINT32_MAX when the stage read none. */
   uint32_t push_constant_user_data_dword;
   uint32_t push_constant_user_data_stage;
   uint32_t push_constant_user_data_low;
   uint32_t push_constant_user_data_high;
   /* The vertex input the last draw programmed, for the debug API
    * (ps5vk_debug_draw_vertex_input): the base-vertex user-data dword and the
    * value written there -- UINT32_MAX and zero when the vertex stage reads
    * none -- and each binding's vertex-buffer record element count. */
   uint32_t draw_base_vertex_dword;
   uint32_t draw_base_vertex;
   uint32_t draw_vertex_record_count;
   uint32_t draw_vertex_records[PS5VK_MAX_VERTEX_BINDINGS];
   /* The tables the last draw built, one entry per set each stage read, with
    * the dword each pointer was written to (R7, ps5vk_debug_descriptor_tables).
    * The count is reset at the start of every draw, so a probe reads the frame's
    * last one. */
   uint32_t descriptor_table_count;
   ps5vk_debug_table descriptor_tables[PS5VK_PIPELINE_STAGE_COUNT * PS5VK_DESCRIPTOR_SET_COUNT];
   /* The last begin-rendering's colour attachments, for the debug API: how many
    * it declared and the CB_COLORi_BASE address word each one's row carries
    * (R7 step 1b, ps5vk_debug_colour_targets). */
   uint32_t target_attachment_count;
   uint32_t target_base_offsets[PS5VK_MAX_COLOR_TARGETS];
   uint32_t target_base_values[PS5VK_MAX_COLOR_TARGETS];
   /* The pipelines whose stage mapping exists, newest first: what
    * ps5vk_debug_pipeline_stages reports to the runner's capture. */
   struct ps5vk_pipeline *stages;
   /* The command buffers' table chunks, newest first: where the register
    * tables a submission names live (ps5vk_debug_table_chunks). */
   struct ps5vk_table_chunk *table_chunks;
   /* The live buffers, newest first: the addresses a submission names, which
    * a capture has to carry so a PC rebuild can pin them
    * (ps5vk_debug_buffers). */
   struct ps5vk_buffer *buffers;
   /* pcsx2-vk: GPU breadcrumbs (PS5VK_BREADCRUMBS). Every draw is followed by
    * an end-of-pipe RELEASE_MEM that writes the draw's serial into word 0 of
    * this mapping, so after a GPU hang the word says which draw last completed
    * (ps5vk_queue_dump_hang). Unmapped (address NULL) when not enabled. */
   struct ps5vk_direct_mapping breadcrumbs;
   uint32_t breadcrumb_serial;
   /* pcsx2-vk: whether draws write their breadcrumb while the mapping exists;
    * the live flag vk_nocrumbs turns them off (ps5vk_device_poll_live). */
   bool breadcrumbs_on;
   /* pcsx2-vk: the in-stream colour barrier (PS5VK_GPU_BARRIER_*): the fence
    * mapping (unmapped when neither PS5VK_GPU_WAIT nor PS5VK_LIVE_DIR is set),
    * the value the last barrier recorded, whether draws use the barrier now,
    * whether the queue ever had to release a stuck wait by hand -- which turns
    * the barrier off for the rest of the device's life -- and the barriers
    * recorded since the queue profile last printed. */
   struct ps5vk_direct_mapping gpu_fence;
   uint32_t gpu_fence_value;
   bool gpu_wait;
   bool gpu_wait_rescued;
   uint32_t gpu_barriers;
   /* pcsx2-vk (vk-285-56): how many of them ended a depth rendering
    * (depth_gpu_wait), since the queue profile last printed. */
   uint32_t depth_barriers;
   /* pcsx2-vk (vk-285-70): and how many stood in for a depth sample's split
    * (depth_sample_gpu). */
   uint32_t depth_sample_barriers;
   /* pcsx2-vk: PS5VK_WAR_BARRIER=1 turns on the write-after-read drain
    * (struct ps5vk_cmd_buffer, sampled_images); the live flag vk_nowar turns it
    * off again while the application runs. war_drains counts the drains it
    * recorded since the queue profile last printed. */
   bool war_barrier;
   bool war_off;
   uint32_t war_drains;
   /* pcsx2-vk (2026-11-15): the L1 caches after a compute dispatch
    * (ps5vk_compute.c, ps5vk_dispatch). Each dispatch ends with the in-stream
    * barrier, whose cache action invalidates them (GLV_INV | GL1_INV), so the
    * dispatch or draw after it reads what this one stored and not the lines an
    * earlier pass left in a compute unit's L1. The live flag vk_nocsbarrier
    * leaves the barrier out while the application runs; compute_barriers counts
    * the ones recorded since the queue profile last printed. */
   bool compute_barrier_off;
   uint32_t compute_barriers;
   /* pcsx2-vk: PS5VK_LIVE_DIR, a directory whose flag files the queue reads
    * about once a second (ps5vk_device_poll_live): vk_gpuwait turns the
    * in-stream barrier on and vk_nocrumbs the breadcrumbs off, while the
    * application runs. NULL when unset. */
   char *live_dir;
   uint64_t live_polled_ns;
   /* pcsx2-vk (vk-285-72): whether the live flags line was printed once, so the
    * log names the switches even when every flag matches its default. */
   bool live_reported;
   /* pcsx2-vk: PS5VK_TARGET_EVICTION=0 or the live flag vk_noevict. The queue
    * evicts every render target's CPU cache lines around a submission (and with
    * PS5VK_LAZY_TARGET_FLUSH around every step with CPU work) for an
    * application that maps a target's memory and reads or writes it on the CPU.
    * PCSX2 never does, and every CPU path of the queue evicts what it touches --
    * the copies and image copies on both sides of the access -- so with this set
    * only a step followed by a CPU clear, blit, resolve or upload evicts the
    * targets (ps5vk_queue_run_copy_steps). The eviction grows with the
    * targets: at R&C's heavy spot it was 0.65 ms a frame at 1x and 9.5 ms at 6x
    * (624 MiB, vk-285-23). */
   bool target_eviction_off;
   /* pcsx2-vk: PS5VK_ASYNC_SUBMIT=1 or the live flag vk_async: submissions and
    * presents run on the queue's worker thread (ps5vk_queue.c). */
   bool async_submit;
   /* pcsx2-vk: PS5VK_DEFER_TABLE_FLUSH=1 or the live flag vk_deferflush. Every
    * draw writes its register, descriptor, vertex and push-constant tables into
    * the command buffer's table chunks and evicted each from the CPU cache at
    * once -- five or six clflush runs and an mfence each, ~3000 times a frame on
    * PCSX2's GS thread. With this set a draw only marks the command buffer, and
    * the queue evicts every chunk's used bytes once, before the submission's
    * first step (ps5vk_queue_run) -- on the worker thread with
    * PS5VK_ASYNC_SUBMIT. The GPU reads none of them before that. */
   bool defer_table_flush;
   /* pcsx2-vk: PS5VK_LATE_DISPLAY_WAIT=1 or the live flag vk_latewait. A
    * submission that renders into a swapchain image starts with that buffer's
    * VideoOut wait (ps5vk_queue_run), so the GPU runs none of the frame until
    * the display has left the buffer -- which it does at the vblank that shows
    * the previous frame. PCSX2 records a whole frame and its present into one
    * submission, so every frame started at a vblank, and a frame whose GPU work
    * was a little over one vblank period flipped two vblanks later: 60 fps fell
    * straight to 30 (the Return of the King's fog at 6x, vk-285-34). With this
    * set the wait goes where the rendering into the swapchain image begins
    * (ps5vk_cmd_buffer_display_wait, from vkCmdBeginRendering), so the frame's
    * other work runs while the display still shows the buffer, and only the
    * present pass waits. The queue still starts with the wait for a buffer a
    * command buffer touched some other way. */
   bool late_display_wait;
   /* pcsx2-vk: PS5VK_FAST_POLL=1 or the live flag vk_fastpoll. After its
    * back-to-back reads the marker wait sleeps 50 us at a time for about 2 ms
    * and then 1 ms at a time, and the GPU sits idle from the step's end until
    * the sleep after it ends: up to a millisecond for each step longer than
    * about 2 ms, the present step's display wait included, which can put a
    * flip past its vblank. With this set the wait keeps reading the marker,
    * yielding the CPU between reads, for up to PS5VK_FAST_POLL_NS before the
    * sleeps (ps5vk_queue_run_step). */
   bool fast_poll;
   /* pcsx2-vk (vk-285-39): PS5VK_CPU_TRANSFERS=1 or the live flag
    * vk_cputransfer keeps vkCmdClearColorImage and vkCmdClearDepthStencilImage
    * on the CPU at a split, texel by texel through the image's tile map, as
    * every clear ran before. Off -- the default -- a clear of a one-level,
    * one-layer, one-sample tiled image the driver renders into is a rendering
    * whose attachment loads with the clear value (vk_meta_clear_color_image and
    * vk_meta_clear_depth_stencil_image, the load-op clear this driver draws):
    * PCSX2 clears whole 6x targets this way, and the CPU clear of one cost
    * ~75 ms (Castlevania at 11 fps, GT4's menus at 3 fps, vk-285-38). */
   bool cpu_transfers;
   /* pcsx2-vk (vk-285-56): PS5VK_DEPTH_GPU_WAIT=1 or the live flag
    * vk_depthwait. With full state, a depth rendering ends the submission step
    * it is in (ps5vk_draw.c), so the next rendering starts on a drained GPU;
    * that is a CPU round trip, and on the original PS5 at firmware 4.03 every
    * submission step took about a vblank to complete whatever it held (three
    * depth ends a frame put R&C at 15 fps at 1x as at 4x, 2026-09-26). With
    * this set the rendering ends with the in-stream colour barrier instead
    * (PS5VK_GPU_BARRIER_*): the command processor waits for everything before
    * it with the colour block flushed -- the drain the split gave -- inside the
    * step. Needs the in-stream barrier (vk_gpuwait); without it, it splits. */
   bool depth_gpu_wait;
   /* pcsx2-vk (vk-285-70): on unless PS5VK_DEPTH_SAMPLE_SPLIT=1 or the live
    * flag vk_depthsamplesplit. A draw that samples a depth image this command
    * buffer rendered used to split the submission with the depth block's caches
    * flushed in front of it (ps5vk_cmd_buffer_split); with this it takes the
    * in-stream barrier instead, its RELEASE_MEM flushing the depth block with the
    * colour block (CACHE_FLUSH_AND_INV_TS_EVENT, ps5vk_encode_gpu_barrier_event),
    * which is RADV's order for a depth-to-texture transition on GFX10 (the
    * cache flush event, then the wait). A tester's Guitar Hero III on firmware
    * 6.02 sampled its depth image 2 to 4 times a frame: 3 to 7 steps a frame,
    * each held about a vblank, 13-26 fps at any resolution (2026-09-26). Needs
    * the in-stream barrier (vk_gpuwait); without it, it splits. */
   bool depth_sample_gpu;
   /* pcsx2-vk (vk-285-71): the live flag vk_texelcopy. Every image copy walks
    * sixteen-byte runs again, as before vk-285-71, instead of moving the whole
    * tiles two sides of one map share (ps5vk_image_copy_execute). A tester's
    * SSX Tricky spent 43 ms a frame in 2-4 such copies of 2048x1792 images
    * (firmware 8.40, 2026-09-27). */
   bool texel_copies;
   /* pcsx2-vk (vk-285-113): the live flag vk_slowreadback. Readbacks (images
    * copied into buffers) take the sixteen-byte walk with its four cache flushes
    * a run again, as before vk-285-113, instead of the block copy and the
    * cheaper eviction (ps5vk_image_copy_execute). A tester's Guitar Hero II ran
    * 8-21 ms a frame in that walk (the v112 logs, 2026-09-29). */
   bool slow_readback;
   /* pcsx2-vk (vk-285-113): the live flag vk_clflush keeps the plain CLFLUSH
    * where the CPU has CLFLUSHOPT (ps5vk_flush_cpu_cache_allow_opt). */
   bool clflush_plain;
   /* pcsx2-vk (vk-285-72): PS5VK_GPU_UPLOAD=1, unless the live flag
    * vk_cpuupload. An upload into a row-layout image (vkCmdCopyBufferToImage)
    * was a CPU copy at a submission split, like every copy. With this it is CP
    * DMA in the command buffer's own words (PS5VK_DMA_*, ps5vk_image.c), behind
    * the in-stream barrier when a draw since the GPU last drained sampled the
    * image (sampled_images), and the submission does not split there. PCSX2
    * puts an upload into a texture the frame already sampled into the frame's
    * own command buffer (GSTextureVK::Update); on a tester's original PS5 at
    * firmware 8.40 each such split was a step held about a vblank, and Gran
    * Turismo 4 ran 2.4-3 steps a frame at 25-29 ms a frame (2026-09-26). An
    * upload into a sampled image needs the in-stream barrier (vk_gpuwait);
    * without it that upload splits as before. gpu_upload_env is the
    * environment's default; the counters count since the queue profile last
    * printed. */
   bool gpu_upload_env;
   bool gpu_uploads;
   uint32_t gpu_upload_count;
   uint32_t gpu_upload_barriers;
   uint32_t gpu_upload_packets;
   uint64_t gpu_upload_bytes;
   /* pcsx2-vk (vk-285-56): PS5VK_ONE_SUSPEND=1 or the live flag vk_flipsuspend
    * (vk_onesuspend until vk-285-70). The queue passes sceAgcSuspendPoint after
    * every submission step, as the test runner did; games pass it once a frame.
    * With this set only the flip does (ps5vk_queue_flip). It helped R&C on an
    * original PS5 at firmware 4.03 (with vk_depthwait, 15 -> ~45 fps), but on
    * the Pro at 11.40 it holds each submission until the next flip: Return of the
    * King's fog at 6x took 25-33 ms a frame with it (30 fps) and 18 ms without
    * (54 fps), and with depth ends split again its eight steps took 70 ms
    * (2026-09-26). The testers' consoles that shipped with the flag (6.02 to
    * 11.60) showed the same held steps, the one at 12.00 that never read it did
    * not. vk-285-71 renames the flag so the file the test builds shipped stops
    * applying: opt in where suspend points prove costly. */
   bool step_suspend_off;
   /* pcsx2-vk (vk-285-56): the live flag vk_dcbprobe appearing asks for one
    * run of the submission latency probe at the next flip (ps5vk_queue.c,
    * ps5vk_queue_dcb_probe); dcb_probe_seen keeps it from running again until
    * the file goes away and comes back. */
   bool dcb_probe_pending;
   bool dcb_probe_seen;
   /* pcsx2-vk (vk-285-58): PS5VK_REG_CACHE=1 or the live flag vk_regcache. A
    * draw programs every register its tables hold -- about 120 records through
    * three indirect loads -- whatever the draw before it programmed; the
    * command processor fetches each table from memory before it can go on,
    * and every context write after a draw rolls the context. With this set a
    * draw leaves out a record whose register this recording already holds at
    * that value (struct ps5vk_reg_shadow), and a load with nothing left in it.
    * PS5VK_REG_DIRECT=1 or the live flag vk_regdirect writes the context
    * records it keeps as SET_CONTEXT_REG packets in the draw's own words
    * instead of a table the command processor fetches (ps5vk_draw.c). The
    * counters are the draws and records since the queue profile last printed. */
   bool reg_cache;
   bool reg_direct;
   /* pcsx2-vk (vk-285-86): PS5VK_FULL_STATE_COPY=1 binds pipelines with Mesa's generic dynamic-state
    * copy instead of ps5vk_bind_dynamic_state's (ps5vk_draw.c). */
   bool full_state_copy;
   /* pcsx2-vk (vk-285-59): the in-stream barrier's poll interval
    * (ps5vk_encode_gpu_barrier): PS5VK_BARRIER_POLL, or the live flags
    * vk_poll1 / vk_poll4 / vk_poll16. */
   uint32_t barrier_poll;
   uint32_t barrier_poll_env;
   /* pcsx2-vk (vk-285-60): PS5VK_BARRIER_ME=1 or the live flag vk_mewait: the
    * in-stream barrier's wait on the ME (ps5vk_encode_gpu_barrier). */
   bool barrier_me;
   /* pcsx2-vk (vk-285-61): the GPU trace. The live flag vk_gputrace appearing
    * traces the next PS5VK_TRACE_FRAMES recordings: GPU timestamps at their
    * first draw, after every in-stream barrier, around the late display wait
    * and at their end, in the gpu_fence page (PS5VK_TRACE_*), which the queue
    * reads once the submission has run (ps5vk_queue_trace_report). */
   bool gpu_trace_on;
   bool gpu_trace_seen;
   uint32_t gpu_trace_frames;
   uint64_t reg_draws;
   uint64_t reg_cx_in, reg_cx_out;
   uint64_t reg_sh_in, reg_sh_out;
   uint64_t reg_uc_in, reg_uc_out;
   uint64_t reg_loads;
   uint64_t reg_direct_words;
   /* pcsx2-vk: full per-draw state (PS5VK_FULL_STATE). Context registers
    * persist from draw to draw (HARDWARE_FINDINGS.md, R25), and the default
    * recording leaves some of them to whichever draw wrote them last: a
    * non-blending pipeline inherits the previous draw's CB_BLEND0_CONTROL
    * (dual-source blending included), a colour-only rendering keeps the last
    * depth surface bound with only DB_DEPTH_CONTROL zeroed, and a pipeline
    * whose rasterizer word is 0 keeps the previous one. With this set every
    * draw programs all three -- blend off, a null depth surface as RADV's
    * radv_emit_null_ds_state does, the rasterizer word -- and a rendering with
    * a depth attachment ends the submission step it is in, so the next
    * rendering starts on a drained GPU. Off by default: the recorded goldens
    * hold the default words. */
   bool full_state;
   /* pcsx2-vk: what the draws that split to sample a rendered colour image
    * sampled, for the queue profile (PS5VK_PROFILE): the image's extent,
    * format and size, the size of the target entry it matched, and whether it
    * is an attachment of the rendering it is sampled in. */
   struct ps5vk_sample_split_note {
      uint32_t width, height, format, count;
      uint64_t image_bytes, target_bytes;
      bool current;
      uint32_t set, binding, type, pixel_code;
   } sample_split_notes[16];
   uint32_t sample_split_note_count;
   uint32_t sample_split_logged;
   uint32_t sample_split_current_logged;
   /* pcsx2-vk (vk-285-86): command recording on the driver's own thread
    * (PS5VK_RECORD_THREAD, ps5vk_record.c). NULL when off. With it, the
    * application's vkCmd* on a primary command buffer copy their arguments
    * (Mesa's vk_cmd_enqueue) and return; the recorder's thread encodes them
    * through command_dispatch in the order they were made, while the
    * application goes on. PCSX2's GS thread records every draw, and encoding
    * them was ~22% of its time in Shadow of the Colossus (vk-285-84). */
   struct ps5vk_recorder *recorder;
   /* What the application's table held before the recorder's wrappers took
    * its places, and Mesa's deep copies of every command (ps5vk_record.c). */
   struct vk_device_dispatch_table record_direct;
   struct vk_device_dispatch_table record_enqueue;
   /* The recorder thread's stack, which tells its own calls apart from the
    * application's (ps5vk_record_on_worker): zero bytes when the thread's
    * stack is not one this driver allocated. */
   uintptr_t record_stack_low;
   size_t record_stack_bytes;
   /* Whether a primary command buffer that begins now is recorded on the
    * thread; the live flag vk_recordsync keeps new recordings on the
    * application's thread (ps5vk_device_poll_live). */
   bool record_on;
   /* pcsx2-vk (vk-285-87): the recorder's pause loop before it sleeps (the live
    * flags vk_recspin0 and vk_recspin1k shorten it) and whether the commands go
    * over only in batches of PS5VK_RECORD_LAZY_BATCH rather than at every action
    * (the live flag vk_recbatch). */
   uint32_t record_idle_spins;
   bool record_lazy;
   /* pcsx2-vk (vk-285-97): the live flag vk_recslow keeps the recordings that
    * begin from now on off the fast wrappers (ps5vk_record.c). */
   bool record_fast_off;
   /* Guards the stages list above: a graphics pipeline joins it at its first
    * draw, which the recorder's thread may encode while the application
    * creates or destroys another pipeline. */
   mtx_t stages_lock;
   bool stages_lock_initialized;
};

/* pcsx2-vk (vk-285-86): the recorder (ps5vk_record.c). The pause loop before it
 * sleeps (on the order of 100 us at the default) and the batch its commands go
 * over in with vk_recbatch (vk-285-87). */
#define PS5VK_RECORD_IDLE_SPINS 16384u
#define PS5VK_RECORD_LAZY_BATCH 128u
VkResult ps5vk_record_init(struct ps5vk_device *device);
void ps5vk_record_finish(struct ps5vk_device *device);
/* Hands the command(s) the wrapper just had Mesa copy into the command
 * buffer's queue to the recorder's thread; an action (a draw, a copy, a
 * barrier...) also makes everything handed over so far visible to it. */
void ps5vk_record_publish(struct ps5vk_device *device, VkCommandBuffer command_buffer, bool action);
/* pcsx2-vk (vk-285-92): the recorder's own copies of the per-draw descriptor binds (ps5vk_record.c). */
void ps5vk_record_lean_bind_descriptor_sets(struct ps5vk_device *device, VkCommandBuffer command_buffer,
                                            VkPipelineBindPoint pipeline_bind_point, VkPipelineLayout layout,
                                            uint32_t first_set, uint32_t set_count, const VkDescriptorSet *sets,
                                            uint32_t dynamic_offset_count, const uint32_t *dynamic_offsets);
void ps5vk_record_lean_push_descriptor_set(struct ps5vk_device *device, VkCommandBuffer command_buffer,
                                           VkPipelineBindPoint pipeline_bind_point, VkPipelineLayout layout,
                                           uint32_t set, uint32_t write_count,
                                           const VkWriteDescriptorSet *writes);
/* Waits until the recorder's thread has encoded everything handed to it: the
 * device-wide state a submission, a present or a destruction touches is then
 * the application thread's again. */
void ps5vk_record_sync(struct ps5vk_device *device);
/* The same for one command buffer's commands. */
void ps5vk_record_sync_cmd(struct ps5vk_device *device, struct ps5vk_cmd_buffer *cmd_buffer);
/* Whether a primary command buffer beginning on this thread is recorded on the
 * recorder's thread. */
bool ps5vk_record_begin(struct ps5vk_device *device, struct ps5vk_cmd_buffer *cmd_buffer);
/* pcsx2-vk (vk-285-97): a recording leaves the fast wrappers' list at its end
 * or reset (its record_seq becomes the ring's head), and at its free. */
void ps5vk_record_end_cmd(struct ps5vk_device *device, struct ps5vk_cmd_buffer *cmd_buffer);
void ps5vk_record_forget_cmd(struct ps5vk_device *device, struct ps5vk_cmd_buffer *cmd_buffer);
bool ps5vk_record_on_worker_slow(const struct ps5vk_device *device);
/* The generated wrappers (ps5vk_record_entrypoints.c, tools/ps5vk_record_gen.py). */
void ps5vk_record_install(struct vk_device_dispatch_table *table);
/* The recorder's line in the queue profile (ps5vk_queue_flip). */
void ps5vk_record_report(struct ps5vk_device *device, uint64_t frames);

/* The stage list's lock (ps5vk_device.stages_lock); a device whose lock could
 * not be made has no recorder, so nothing to guard it from. */
static inline void
ps5vk_stages_lock(struct ps5vk_device *device)
{
   if (device->stages_lock_initialized)
      mtx_lock(&device->stages_lock);
}

static inline void
ps5vk_stages_unlock(struct ps5vk_device *device)
{
   if (device->stages_lock_initialized)
      mtx_unlock(&device->stages_lock);
}

/* Whether this call runs on the recorder's thread: Mesa's common commands
 * dispatch the commands they are made of through the application's table, and
 * the recorder's thread runs those where they are. */
static inline bool
ps5vk_record_on_worker(const struct ps5vk_device *device)
{
   if (device->record_stack_bytes != 0) {
      const uintptr_t here = (uintptr_t)__builtin_frame_address(0);
      return here - device->record_stack_low < device->record_stack_bytes;
   }
   return ps5vk_record_on_worker_slow(device);
}

/* One direct-memory allocation, mapped for the CPU and the GPU while it lives. */
struct ps5vk_device_memory {
   struct vk_device_memory vk;
   /* vk.size rounded up to the direct-memory page. */
   struct ps5vk_direct_mapping direct;
};

/* A range of one allocation; vk.device_address is its GPU address once bound. */
struct ps5vk_buffer {
   struct vk_buffer vk;
   /* The memory the buffer is bound to, or NULL before it is bound. */
   struct ps5vk_device_memory *memory;
   /* The device's live buffers, newest first, for the runner's capture
    * (ps5vk_debug.h, ps5vk_debug_buffers). */
   struct ps5vk_buffer *next_in_device;
};

/* A view of a buffer's bytes as texels (vkCreateBufferView, ps5vk_buffer.c):
 * the buffer, the format its bytes are read as, and the range the view names.
 * Nothing samples one yet -- that is a uniform or storage texel buffer, Phase
 * D2, and the descriptor-set layout refuses those bindings by name -- but the
 * command has its path, and the format a view may name is the same reporting
 * rule the descriptor path follows: a format carrying a texel-buffer feature. */
struct ps5vk_buffer_view {
   struct vk_object_base base;
   struct ps5vk_buffer *buffer;
   VkFormat format;
   uint64_t offset;
   uint64_t range;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_buffer_view, base, VkBufferView, VK_OBJECT_TYPE_BUFFER_VIEW)

/* How an image's texels are stored (ps5vk_image.c). */
enum ps5vk_image_storage {
   /* Each level row-major, rows padded to 256 bytes: images that are not
    * attachments. */
   PS5VK_IMAGE_STORAGE_ROWS,
   /* Each level in 64 KiB tiles, rounded up to 2 MiB: attachments. */
   PS5VK_IMAGE_STORAGE_TILES,
};

struct ps5vk_image {
   struct vk_image vk;
   enum ps5vk_image_storage storage;
   /* The memory requirements: storage size and bind alignment. */
   uint64_t size;
   uint64_t alignment;
   /* The memory the image is bound to and its GPU address, once bound; a
    * swapchain image has an address from its creation and no memory. */
   struct ps5vk_device_memory *memory;
   uint64_t address;
   /* Where a stencil-bearing depth image's stencil plane starts, from the
    * image's address: the one-byte plane AddrLib computes beside the depth
    * surface in the same 64 KiB Z_X swizzle, at the base alignment it reports
    * (ps5vk_image_stencil_plane). Zero for every format without a stencil,
    * which is what tells a draw to program DB_STENCIL_INFO disabled. */
   uint64_t stencil_offset;
   /* A swapchain image's VideoOut handle and buffer index; video is -1 for
    * every other image. */
   int video;
   uint32_t buffer_index;
   /* pcsx2-vk (vk-285-120): what a draw that samples the image reads of its
    * format, looked up once at creation (ps5vk_image_cache_format) instead of
    * on every sample (ps5vk_draw.c, ps5vk_sampled_image): the table entry
    * (ps5vk_find_format, NULL for a format the table lacks), the block's
    * bytes, the texels a 256-byte-aligned row holds, and whether the format
    * has depth and stencil. */
   const struct ps5vk_format *format_entry;
   uint32_t texel_bytes;
   uint32_t row_pitch_texels;
   bool has_depth;
   bool has_stencil;
};

/* pcsx2-vk (vk-285-120): fills image's format fields from image->vk (struct
 * ps5vk_image, format_entry); every path that creates an image calls it. */
void
ps5vk_image_cache_format(struct ps5vk_image *image);

/* A sampler: the one state the M3 texture canary ran (ps5vk_image.c). word is
 * word 10 of the 48-byte combined image-sampler descriptor a draw writes
 * (ps5vk_draw.c), the only descriptor word the sampler decides. */
struct ps5vk_sampler {
   struct vk_object_base base;
   /* Word 10 of the combined image-sampler descriptor: the filter pair and the
    * mip filter, which vkCreateSampler encodes (ps5vk_image.c). */
   uint32_t word;
   /* Word 9: the LOD range minLod to maxLod reaches. The single-level path
    * keeps the canary's own word (ps5vk_draw.c, ps5vk_write_image_descriptor);
    * a view with more than one level writes this one. */
   uint32_t lod_word;
   /* Word 8: the three 3-bit address modes, U in bits 0-2, V in 3-5 and W in
    * 6-8, which vkCreateSampler encodes from addressModeU/V/W (R2,
    * ps5vk_image.c). The value the M3 texture canary's descriptor carried is
    * clamp-to-edge on all three axes. */
   uint32_t address_word;
   /* Word 11: the border colour a clamp-to-border axis returns, as the sampler
    * word's BORDER_COLOR_TYPE (bits 30-31: transparent black 0, opaque black 1,
    * opaque white 2 -- Mesa's public ac_build_sampler_descriptor). Zero, the
    * canary's transparent black, is every sampler before R57. */
   uint32_t border_word;
};

/* SPIR-V's header, OpMemoryModel, OpCapability, OpEntryPoint, OpExecutionMode
 * and the execution models, which the capability refusal, the entry-point and
 * the local-size checks read (ps5vk_pipeline.c, ps5vk_compute.c). */
#define PS5VK_SPIRV_MAGIC 0x07230203u
#define PS5VK_SPIRV_HEADER_WORDS 5
#define PS5VK_SPIRV_OP_MEMORY_MODEL 14
#define PS5VK_SPIRV_OP_ENTRY_POINT 15
#define PS5VK_SPIRV_OP_CAPABILITY 17
#define PS5VK_SPIRV_OP_DECORATE 71
/* OpDecorate's own decorations, for the input-attachment scan. */
#define PS5VK_SPIRV_DECORATION_BINDING 33
#define PS5VK_SPIRV_DECORATION_DESCRIPTOR_SET 34
#define PS5VK_SPIRV_DECORATION_INPUT_ATTACHMENT_INDEX 43
/* The input attachments one pipeline stage may read: Vulkan's own per-stage
 * limit is 4 in the core profile this device reports
 * (VkPhysicalDeviceLimits::maxPerStageDescriptorInputAttachments), and the
 * table is sized from the advertised number rather than from it. */
#define PS5VK_MAX_INPUT_ATTACHMENTS 8
/* Room for the bindings one shader declares: PSBC_MAX_DESCRIPTOR_BINDINGS is the
 * compiler's own cap and no probe here declares more than a handful. */
#define PS5VK_MAX_SPIRV_BINDINGS 32
#define PS5VK_SPIRV_OP_EXECUTION_MODE 16
#define PS5VK_SPIRV_EXECUTION_MODE_LOCAL_SIZE 17
#define PS5VK_SPIRV_EXECUTION_MODEL_VERTEX 0
#define PS5VK_SPIRV_EXECUTION_MODEL_FRAGMENT 4
#define PS5VK_SPIRV_EXECUTION_MODEL_COMPUTE 5

/* Room for a shader's declared capability list in a refusal's sentence: the
 * most any deployed shader declares is four, and each name and number is under
 * forty bytes (ps5vk_pipeline.c, R10). */
#define PS5VK_CAPABILITY_LIST_BYTES 256

/* The compiler and AGC's shader creation are serialised by one mutex, which the
 * graphics and compute paths share (ps5vk_pipeline.c, ps5vk_compute.c). */
extern once_flag ps5vk_compile_once;
extern mtx_t ps5vk_compile_mutex;
void
ps5vk_compile_mutex_init(void);

/* One compile, run on a thread of this repository's own with a stack the
 * application's thread size cannot shrink (ps5vk_pipeline.c). aborted, when it
 * is not NULL, comes back true when the compiler raised instead of returning --
 * a shader it cannot lower (R10). */
PsbcResult
ps5vk_compile_shader_deep(struct nir_shader *nir, const uint32_t *words, size_t size,
                          const PsbcCompileOptions *options, PsbcShaderOutput *output,
                          bool *aborted);

#define PS5VK_MAX_USER_DATA 16
bool
ps5vk_cmd_buffer_shader_resources(struct ps5vk_cmd_buffer *cmd_buffer,
                                  const struct ps5vk_pipeline *pipeline,
                                  const PsbcShaderMetadata *const *metadata,
                                  const VkShaderStageFlags *stage_bits, uint32_t stage_count,
                                  uint32_t user_data[][PS5VK_MAX_USER_DATA], uint32_t *rendered);

/* A pipeline's descriptor bindings across sets for one stage bit, into the
 * compiler options (ps5vk_pipeline.c); a compute pipeline calls it with
 * VK_SHADER_STAGE_COMPUTE_BIT. */
VkResult
ps5vk_descriptor_options(struct ps5vk_device *device, const struct vk_pipeline_layout *layout,
                         VkShaderStageFlags stage_bit, PsbcCompileOptions *options);

/* R9: a stage's VkSpecializationInfo into the compiler options, which carry it to
 * spirv_to_nir (tooling/psbc/patch-specialization.py); a NULL or empty one
 * specialises nothing. Valid usage is checked here and refused by name, because
 * an entry outside the data would be read past its end (ps5vk_pipeline.c). The
 * options point at the application's arrays, which outlive the compile. */
VkResult
ps5vk_specialization_options(struct ps5vk_device *device, const VkSpecializationInfo *info,
                             const char *stage_name, PsbcCompileOptions *options);

/* Whether the command buffer has recorded a write to the buffer range: the
 * indirect draw and dispatch read their parameters when they are recorded, so
 * one whose parameters the same command buffer writes is refused
 * (ps5vk_draw.c, ps5vk_compute.c). */
bool
ps5vk_cmd_buffer_writes_range(const struct ps5vk_cmd_buffer *cmd_buffer, uint64_t address,
                              uint64_t bytes);

/* Releases a pipeline of either bind point: its compiled stages, its shader
 * stage mapping and a compute pipeline's own code mapping (ps5vk_pipeline.c). */
void
ps5vk_pipeline_free(struct ps5vk_device *device, struct ps5vk_pipeline *pipeline,
                    const VkAllocationCallbacks *allocator);

/* A shader module: the SPIR-V words, compiled when a pipeline uses them. */
struct ps5vk_shader_module {
   struct vk_object_base base;
   size_t size;
   uint32_t words[];
};

/* Whether a module is a well-formed SPIR-V instruction stream in host byte order
 * that declares an entry point named name for the execution model
 * (ps5vk_pipeline.c; the compute path checks its own stage with it). */
bool
ps5vk_spirv_has_entry_point(const struct ps5vk_shader_module *module, uint32_t model,
                            const char *name);

/* R10: the bindings a stage reads as input attachments, from the module's own
 * InputAttachmentIndex, DescriptorSet and Binding decorations
 * (ps5vk_pipeline.c). The draw fills them from the subpass's input attachment
 * rather than from a descriptor write, which Vulkan does not allow for this
 * type. */
struct ps5vk_input_attachment
{
   uint8_t set;
   uint8_t binding;
   uint8_t stage;
   uint32_t index;
};
uint32_t
ps5vk_spirv_input_attachments(const uint32_t *words, size_t size, uint8_t stage,
                              struct ps5vk_input_attachment *out, uint32_t capacity);

/* The (set, binding) pairs a module declares, from its own decorations: what a
 * stage may legitimately build a table entry for. */
struct ps5vk_spirv_binding
{
   uint8_t set;
   uint8_t binding;
};
uint32_t
ps5vk_spirv_bindings(const uint32_t *words, size_t size, struct ps5vk_spirv_binding *out,
                     uint32_t capacity);

/* R10: what this compiler has no path for, which a shader is refused for before
 * the compiler runs (ps5vk_pipeline.c). The graphics and compute paths both
 * call ps5vk_spirv_refusal and write its reason into their refusal;
 * ps5vk_spirv_capability_list fills in the declared set for a refusal that
 * cannot name the one thing at fault. */
bool
ps5vk_spirv_refusal(const uint32_t *words, size_t size, char *reason, size_t reason_size);
const char *
ps5vk_capability_name(uint32_t value);
void
ps5vk_spirv_capability_list(const uint32_t *words, size_t size, char *out, size_t out_size);

/* A query pool: one direct-memory mapping the GPU writes counters into and the
 * CPU reads them from, two eight-byte counters per query. An occlusion query
 * samples the z-pass counter at vkCmdBeginQuery and vkCmdEndQuery and
 * vkGetQueryPoolResults subtracts and scales them; a timestamp query has one
 * counter, where vkCmdWriteTimestamp has the GPU write its clock
 * (ps5vk_query.c). */
struct ps5vk_query_pool {
   struct vk_object_base base;
   VkQueryType type;
   uint32_t count;
   struct ps5vk_direct_mapping mapping;
};

/* Descriptor-set table entry sizes the shader compiler reads, as the probe
 * shaders compiled and the hardware ran them (tools/build-probe-shaders.sh). */
#define PS5VK_UNIFORM_BUFFER_DESCRIPTOR_BYTES 16
/* A texel buffer's descriptor is a buffer descriptor too, with the view's
 * format in word 3 (driver/ps5vk_draw.c, PS5VK_TEXEL_BUFFER_FORMAT). */
#define PS5VK_TEXEL_BUFFER_DESCRIPTOR_BYTES 16
/* A storage image's entry is a 32-byte image descriptor and no sampler, where a
 * combined image sampler's is that same descriptor with a 16-byte sampler after
 * it (ps5-opengl-sdk-0.3.0's fork validates the same strides). */
#define PS5VK_STORAGE_IMAGE_DESCRIPTOR_BYTES 32
/* A storage buffer's table entry (Phase D2): the size the compiler takes for
 * one, the stride the V0-compute probe declared binding 0 with
 * (src/diagnostics.cpp, kStorageBufferStride). */
#define PS5VK_STORAGE_BUFFER_DESCRIPTOR_BYTES 16
#define PS5VK_COMBINED_IMAGE_SAMPLER_DESCRIPTOR_BYTES 48

/* One binding of a descriptor set layout and its place in the set's table. */
struct ps5vk_descriptor_binding {
   VkDescriptorType type;
   uint32_t count;
   VkShaderStageFlags stages;
   /* Table offset and entry size in bytes; stride 0 marks a type no pipeline
    * can use yet. */
   uint32_t offset;
   uint32_t stride;
   uint32_t dynamic_index;
   uint32_t record_index;
};

/* A descriptor set layout: bindings indexed by binding number. */
struct ps5vk_descriptor_set_layout {
   struct vk_descriptor_set_layout vk;
   uint32_t binding_count;
   uint32_t table_bytes;
   uint32_t descriptor_count;
   struct ps5vk_descriptor_binding bindings[];
};

/* What vkUpdateDescriptorSets recorded for one binding of a set: the GPU
 * address the descriptor names, the bytes of the buffer the binding covers,
 * and the type it was written with. The type stays
 * VK_DESCRIPTOR_TYPE_MAX_ENUM while no write names the binding, which is what
 * a draw refuses. The descriptor's own words are the draw's to build: the
 * entry size, element count and flags come from the compiler's metadata
 * (ps5vk_draw.c). A combined image sampler write records the view and sampler
 * it names in place of the address and size, and the draw builds its 48 bytes
 * from the image the view names and the sampler's word. */
/* The descriptor word 3's DST_SEL channel selectors, three bits each from bit
 * 0 (SQ_SEL_0 is 0, SQ_SEL_1 is 1, the components 4 to 7): one per number of
 * channels a format has. The hardware aliases the components a format does not
 * have rather than returning zero and one for them, so a sampled format's
 * selector is what supplies Vulkan's fill-in rule, not the FORMAT field
 * (HARDWARE_FINDINGS.md, the format probe's first run). */
#define PS5VK_FORMAT_SWIZZLE_R001 UINT32_C(0x0204)
#define PS5VK_FORMAT_SWIZZLE_RG01 UINT32_C(0x022c)
#define PS5VK_FORMAT_SWIZZLE_RGB1 UINT32_C(0x03ac)
#define PS5VK_FORMAT_SWIZZLE_RGBA UINT32_C(0x0fac)
/* The same four channels in the opposite memory order (A8B8G8R8): the fetch's
 * X is the memory's alpha, so the selectors are W, Z, Y, X. */
#define PS5VK_FORMAT_SWIZZLE_WZYX UINT32_C(0x0977)
/* The packed formats' channel selectors (V0-formats): the same three bits a
 * channel, X = 4, Y = 5, Z = 6, W = 7, 0.0 = 0 and 1.0 = 2, read off the
 * hardware format's memory order and the Vulkan format's own. */
#define PS5VK_FORMAT_SWIZZLE_ZYX1 UINT32_C(0x052e)
#define PS5VK_FORMAT_SWIZZLE_ZYXW UINT32_C(0x0f2e)
#define PS5VK_FORMAT_SWIZZLE_YZWX UINT32_C(0x09f5)
#define PS5VK_FORMAT_SWIZZLE_XYZ1 UINT32_C(0x05ac)

/* One entry of the format table (ps5vk_image.c): the format, the features the
 * probes proved for it, the GFX10 IMG_DATA_FORMAT the combined image sampler
 * descriptor's FORMAT field carries and the DST_SEL word its swizzle field
 * carries. 0 for the format means no recorded value, and a sampled image of
 * that format is refused (V0-formats). */
struct ps5vk_format {
   VkFormat format;
   VkFormatFeatureFlags optimal_features;
   VkFormatFeatureFlags buffer_features;
   uint32_t image_format;
   uint32_t dst_sel;
   /* Whether the image's memory holds this format's texels with their four bytes
    * in the reverse of Vulkan's order (round 17). The console applies the sRGB
    * curve to the first three *fetched* components, so a format whose red is the
    * fourth byte of its texel (`A8B8G8R8_SRGB_PACK32`, whose layout is A, B, G,
    * R) could never have its red linearised if the texels were stored as Vulkan
    * describes them. Storing them the way its `R8G8B8A8_SRGB` twin is stored
    * makes the fetch's first three components the three colour channels, and the
    * driver swaps the four bytes at every boundary where an application's bytes
    * meet the image's: the uploads, the readbacks and the two blit directions.
    * The image's layout is the driver's own (every image is created with
    * VK_IMAGE_TILING_OPTIMAL), so nothing else observes the order. False for
    * every other format, which is every entry that stops before this field. */
   bool storage_reversed;
};

const struct ps5vk_format *
ps5vk_find_format(VkFormat format);

/* A colour target's CB_COLOR0_INFO encoding: the register database's
 * V_028C70_COLOR_* data format, V_028C70_NUMBER_* number type and
 * V_028C70_SWAP_* component order, which ps5-opengl's sceGnmCreateRenderTarget
 * writes from the same source (its sceGnmDfGetRtChannelType/Order) and Mesa's
 * ac_get_cb_format/ac_translate_colorswap pick for the same formats
 * (driver/ps5vk_image.c). A format with no entry cannot be rendered into. */
struct ps5vk_colour_format {
   VkFormat format;
   uint32_t cb_format;
   uint32_t cb_number_type;
   uint32_t cb_comp_swap;
   /* The SPI_SHADER_COL_FORMAT nibble every pipeline drawing into this format
    * compiles its pixel stage for, or 0 for the ones whose export the driver
    * still leaves to the compiler's default unless the attachment blends
    * (the normalized and floating classes, ps5vk_pipeline.c). The integer
    * targets need theirs always: Mesa exports them as UINT16_ABGR or
    * SINT16_ABGR whatever the blend state. */
   uint32_t export_format;
};

const struct ps5vk_colour_format *
ps5vk_find_colour_format(VkFormat format);

/* One recorded query-result copy, run at its split point: the results the pool's
 * counters hold, written into the destination buffer (ps5vk_query.c). */
void
ps5vk_query_execute(const struct ps5vk_memory_copy *copy);

/* Where texel (x, y) of one side of a copy or a blit lives: its address plus the
 * row layout's pitch or the tiled map's offset (ps5vk_image.c). The queue's
 * resampler walks the same maps a copy does. */
uint64_t
ps5vk_image_copy_address(const struct ps5vk_image_copy_side *side, int32_t x, int32_t y,
                         uint32_t texel_bytes, uint32_t sample);

/* Where one level of a tiled image starts, from the measured chain table, or
 * UINT64_MAX for a shape the oracle has not been run for (ps5vk_image.c, C7). */
uint64_t
ps5vk_image_tiled_level_base(const struct ps5vk_image *image, uint32_t level);

/* One layer's bytes for an image whose per-layer shape the measured chain table
 * covers, or 0 for a shape it does not: a slice is a chain of its own and the
 * layers are consecutive (docs/HARDWARE_FINDINGS.md, D1). */
uint64_t
ps5vk_image_layer_bytes(const struct ps5vk_image *image);

/* Where one level of one layer of a tiled image starts, or UINT64_MAX for a
 * shape no measurement covers. */
uint64_t
ps5vk_image_tiled_layer_level_base(const struct ps5vk_image *image, uint32_t level,
                                   uint32_t layer);

/* One recorded upload into tiled storage, run at its split point: the queue
 * walks the region's texels (ps5vk_queue.c). */
void
ps5vk_image_write_execute(const struct ps5vk_memory_copy *copy);

/* One recorded image copy, run at its split point: the queue walks the region's
 * runs through both sides' maps, which is the same walk the recording used to
 * do itself -- one record a run, which a four-sample depth image (a sixteen-byte
 * texel, so one run each) needs 8.3 million of for a 4K image, more than the
 * application's allocator has (ps5vk_queue.c, ps5vk_image.c). */
/* pcsx2-vk (vk-285-113): with fast_readback (unless the live flag
 * vk_slowreadback), a copy out of a four-byte one-sample colour tile map into a
 * row-layout side -- a readback -- is moved a 128-byte block at a time
 * (ps5vk_detile.h) with the source's lines evicted around each tile and no
 * eviction of a host-only destination, and any other copy into a row-layout
 * side takes the run walk with that destination rule instead of the
 * sixteen-byte walk with four fences a run that every readback took (its
 * destination side names no sample count, which the test below read as more
 * than one). *detiled (if not NULL) says whether the block copy took it. */
/* pcsx2-vk (vk-285-71): with whole_tiles, a copy between two tiled colour sides
 * of one map whose corners sit on tile corners moves each 64 KiB tile it covers
 * with one memcpy (and one cache flush of the tile a side, not one a sixteen-byte
 * run), and walks the runs only in tiles the region covers in part short of the
 * level's edge. Returns the tiles moved whole. */
uint32_t
ps5vk_image_copy_execute(const struct ps5vk_memory_copy *copy, bool whole_tiles,
                         bool fast_readback, bool *detiled);

/* The bytes a tiled row keeps contiguous: the map's low bits are the texel's
 * low bits inside this span and no more, so a copy runs four four-byte texels,
 * eight two-byte ones, or one sixteen-byte one at a time (ps5vk_image.c). */
#define PS5VK_TILED_RUN_BYTES 16u

/* ps5-opengl's tile size: a tiled image's 64 KiB blocks, whatever the texel
 * (ps5vk_image.c; ps5vk_image_copy_execute moves them whole). */
#define PS5VK_TILE_BYTES UINT64_C(0x10000)

/* One source texel decoded to the RGBA8 bytes a UNORM destination takes: the
 * sampler's fetch for that format, converted to eight-bit UNORM. False for a
 * format with no decode, which the blit's recording refuses by name
 * (ps5vk_queue.c). */
bool
ps5vk_texel_to_rgba8(VkFormat format, const uint8_t *texel, uint8_t rgba[4]);

/* The bytes one RGBA8 texel becomes in a blit's destination format, or zero for
 * a format the driver cannot write a blit into. The recording refuses that case
 * by name (ps5vk_queue.c, ps5vk_image.c). */
uint32_t
ps5vk_rgba8_texel_bytes(VkFormat format);

/* The same encode, with the RGBA8 texel's bytes in hand: the inverse of
 * ps5vk_texel_to_rgba8's decode, so a blit into a format and the sampler's
 * fetch of it agree. Returns the bytes written into texel, zero for a format
 * with no encode. */
uint32_t
ps5vk_rgba8_to_texel(VkFormat format, const uint8_t rgba[4], uint8_t texel[16]);

struct ps5vk_descriptor_buffer {
   uint64_t address;
   uint64_t size;
   VkDescriptorType type;
   VkImageView view;
   VkSampler sampler;
   /* A uniform or storage texel buffer's write names a view, not a range: the
    * view's buffer, offset, range and format are what the draw's V# needs
    * (ps5vk_draw.c). */
   VkBufferView buffer_view;
};

/* A descriptor set: one record per array element of the layout it was allocated
 * with, and that layout itself. The layout is reference counted because
 * vkUpdateDescriptorSets and vkCmdBindDescriptorSets take no layout, and the
 * records are indexed by binding.record_index plus array element. */
struct ps5vk_descriptor_set {
   struct vk_object_base base;
   struct ps5vk_descriptor_set_layout *layout;
   /* The pool's live sets, newest first; NULL for the last one. A command
    * buffer's push sets are linked through it the same way
    * (ps5vk_cmd_buffer.push_sets), since no pool holds them. */
   struct ps5vk_descriptor_set *next_in_pool;
   /* For a push set, the set index its pushes name; unused otherwise. */
   uint32_t push_set_index;
   struct ps5vk_descriptor_buffer buffers[];
};

/* One descriptor size a pool was created with, and how many of it no set
 * holds yet: vkAllocateDescriptorSets takes them, and freeing or resetting a
 * set gives them back (ps5vk_descriptor_set.c). */
struct ps5vk_descriptor_pool_size {
   VkDescriptorType type;
   uint32_t remaining;
};

/* A descriptor pool. It allocates its sets from the device and is the only
 * thing that owns them, so vkDestroyDevice frees nothing itself. */
struct ps5vk_descriptor_pool {
   struct vk_object_base base;
   struct ps5vk_descriptor_set *sets;
   /* The live sets, which vkAllocateDescriptorSets caps at max_sets. */
   uint32_t set_count;
   uint32_t max_sets;
   uint32_t size_count;
   struct ps5vk_descriptor_pool_size sizes[];
};

/* What the application wrote into one array element of the set bound at set_index,
 * or NULL when no set is bound there or the binding holds no write
 * (ps5vk_descriptor_set.c). A draw builds its set-0 tables from it. */
const struct ps5vk_descriptor_buffer *
ps5vk_cmd_buffer_descriptor(const struct ps5vk_cmd_buffer *cmd_buffer, uint32_t set_index,
                            uint32_t binding, uint32_t element);

/* A compiled shader stage: the AGC package and the compiler's metadata. */
struct ps5vk_shader_package {
   uint8_t *data;
   size_t size;
   PsbcShaderMetadata metadata;
};

/* The stage workspace of a pipeline's AGC shader objects, as the test runner
 * lays it out (link_shader_packages): both packages' headers and code from
 * the start, the linked context records and uniform records
 * sceAgcLinkShaders writes at fixed offsets. */
#define PS5VK_STAGE_BYTES UINT64_C(0x10000)
#define PS5VK_STAGE_CONTEXT_OFFSET 0x5000
#define PS5VK_STAGE_CONTEXT_RECORDS 34
#define PS5VK_STAGE_UNIFORM_OFFSET 0x6000
#define PS5VK_STAGE_UNIFORM_RECORDS 3
/* pcsx2-vk: the largest workspace a pipeline whose shaders overflow the
 * runner's layout gets (ps5vk_pipeline_create_shaders). */
#define PS5VK_STAGE_MAX_BYTES UINT64_C(0x100000)

/* The context and SH register tables sceAgcCreateShader leaves in a shader
 * object. */
struct ps5vk_shader_tables {
   const struct ps5vk_agc_register *cx;
   const struct ps5vk_agc_register *sh;
   uint32_t cx_count;
   uint32_t sh_count;
};

/* A pipeline's AGC shader objects, created the first time a command buffer
 * draws with it (ps5vk_pipeline.c). */
struct ps5vk_pipeline_shaders {
   mtx_t lock;
   bool attempted;
   VkResult result;
   struct ps5vk_direct_mapping stage;
   /* pcsx2-vk: where sceAgcLinkShaders wrote the linked context and uniform
    * records in the workspace: PS5VK_STAGE_CONTEXT_OFFSET and
    * PS5VK_STAGE_UNIFORM_OFFSET when the shaders fit the runner's layout, and
    * the regions after the pixel code when they do not. */
   uint32_t context_offset;
   uint32_t uniform_offset;
   struct ps5vk_shader_tables tables[PS5VK_PIPELINE_STAGE_COUNT];
};

/* One vertex binding of a pipeline's vertex input. */
struct ps5vk_vertex_binding {
   uint32_t stride;
   bool used;
};

/* A graphics pipeline: one package per stage (ps5vk_pipeline.c). */
struct ps5vk_pipeline {
   struct vk_object_base base;
   struct ps5vk_shader_package stages[PS5VK_PIPELINE_STAGE_COUNT];
   /* SPI_SHADER_COL_FORMAT export nibbles the pixel stage was compiled for. */
   uint32_t spi_shader_col_format;
   /* The primitive type the shaders were linked as (DI_PT_TRILIST, DI_PT_TRISTRIP
    * or DI_PT_LINELIST): the strip's alternating winding is the hardware's, which
    * is why the topology reaches the link rather than a draw-time register
    * (ps5vk_pipeline.c, R6 and R8 of the port's requests). */
   uint32_t link_primitive_type;
   /* The pipeline's colour write mask: 0xf for RGBA, 0 for a pipeline that
    * writes no colour (vk_meta's depth clear is one). A draw whose pipeline
    * writes none carries CB_TARGET_MASK and CB_SHADER_MASK zeroed in its table,
    * beside the depth registers (Phase C5, ps5vk_draw.c). */
   uint32_t colour_write_mask;
   /* pcsx2-vk: the CB_SHADER_MASK (0x08f) word a draw records beside that mask
    * when it is not target 0's RGBA: the components the pixel stage exports, for
    * the targets the mask enables and the second source a dual-source blend
    * reads -- never the write mask itself, because a masked-off alpha can still
    * be a blend factor (ps5vk_pipeline.c, ps5vk_graphics_pipeline_create). */
   uint32_t cb_shader_mask;
   /* The pipeline's CB_BLEND0_CONTROL word (0x1e0), from the attachment's
    * colour-blend state: 0 for a pipeline that does not blend, which is the
    * state every draw before V0-formats' colour targets ran with. A draw whose
    * pipeline blends records that word and CB_COLOR_CONTROL (0x202) beside its
    * colour target's registers (ps5vk_pipeline.c, ps5vk_draw.c). */
   uint32_t blend_control;
   /* Whether that word's state reads the blend constants: the draw records
    * CB_BLEND_RED/GREEN/BLUE/ALPHA (0x105 to 0x108) from the command buffer's
    * blend constants when it is set -- the pipeline's own, which
    * vkCmdBindPipeline seeds, or vkCmdSetBlendConstants' for a pipeline that
    * declares them dynamic (pcsx2-vk) -- and records neither those four nor the
    * blend word for a pipeline that does not blend. A pipeline that blends with
    * anything else writes exactly the words it wrote before constant factors
    * were programmable, so no recorded stream changes. */
   bool blend_uses_constants;
   /* R1: the pipeline's PA_SU_SC_MODE_CNTL word (0x205), from cullMode and
    * frontFace, or 0 for a pipeline that culls nothing -- which is the state
    * every draw before R1 ran with, so a draw that does not cull records no
    * rasterizer word at all (ps5vk_draw.c). */
   uint32_t rasterizer_word;
   /* R1: whether the pipeline discards every rasterized primitive
    * (rasterizerDiscardEnable): the draw records PA_CL_CLIP_CNTL (0x204) with
    * DX_RASTERIZATION_KILL set. */
   bool discard_rasterizer;
   /* R8: whether the pipeline rasterizes lines (VK_PRIMITIVE_TOPOLOGY_LINE_LIST):
    * its draws record the line's own three words -- VGT_GS_OUT_PRIM_TYPE, the
    * width and the line control (ps5vk_draw.c) -- and no other pipeline's do. */
   bool line_rasterizer;
   /* Why command buffers cannot draw with the pipeline yet, or NULL. */
   const char *draw_refusal;
   /* What vkCmdBindPipeline puts into the command buffer's dynamic state:
    * the viewport and scissor of a pipeline that declares them statically.
    * The draw reads them from the command buffer, so a pipeline that declares
    * them dynamic leaves what vkCmdSetViewport and vkCmdSetScissor set. */
   struct vk_dynamic_graphics_state dynamic;
   /* The vertex input's bindings, indexed by binding number. */
   struct ps5vk_vertex_binding vertex_bindings[PS5VK_MAX_VERTEX_BINDINGS];
   /* The push-constant bytes the pipeline reads, 0 when it reads none, and
    * the stages that read them. */
   uint32_t push_constant_bytes;
   VkShaderStageFlags push_constant_stages;
   struct ps5vk_pipeline_shaders shaders;
   /* R10: the bindings this pipeline's stages read as input attachments, taken
    * from their modules at creation because the application may destroy a
    * module afterwards. The draw builds those entries from the subpass's input
    * attachment instead of from the application's descriptor writes, which
    * Vulkan forbids for this type (ps5vk_draw.c). */
   struct ps5vk_input_attachment input_attachments[PS5VK_MAX_INPUT_ATTACHMENTS];
   uint32_t input_attachment_count;
   /* The bind point the pipeline was created for: VK_PIPELINE_BIND_POINT_GRAPHICS
    * (zero, which is what a zeroed graphics pipeline is) or COMPUTE -- the only
    * one that fills the block below (Phase D2). */
   VkPipelineBindPoint bind_point;
   /* A compute pipeline: the compiler's ISA in a GPU-visible mapping and the
    * resource words a dispatch programs, which the compiler reports
    * (ps5vk_compute.c). */
   struct {
      struct ps5vk_direct_mapping code;
      PsbcShaderMetadata metadata;
      uint32_t code_bytes;
      uint32_t rsrc1;
      uint32_t rsrc2;
      uint32_t rsrc3;
      /* The shader's local size, from its SPIR-V: the dispatch programs it as
       * COMPUTE_NUM_THREAD_X/Y/Z, which is the workgroup's shape. */
      uint32_t local_size[3];
      /* The wave size the compiler reports, which DISPATCH_DIRECT's CS_W32_EN has
       * to agree with (the 0.2.0-era compiler reported a VGPR granule instead, and
       * the driver inferred the size from that). */
      bool wave32;
   } compute;
   /* The device's list of pipelines whose stage mapping exists, in creation
    * order, which ps5vk_debug_pipeline_stages walks for the runner's capture. */
   bool stage_registered;
   struct ps5vk_pipeline *next_stage;
};

/* A swapchain's images: VideoOut's two registered framebuffers.
 * pcsx2-vk (vk-285-62): or three, with PS5VK_SWAPCHAIN_IMAGES=3
 * (ps5vk_swapchain_images): a frame then renders into a buffer the display left
 * two flips ago, so its present pass does not wait for a vblank, and a frame
 * the GPU starts late -- the original PS5 at firmware 4.03 held about a third
 * of R&C's frames ~15.7 ms before their first packet ran (vk-285-61's trace) --
 * still flips in time. The arrays hold the most. */
#define PS5VK_SWAPCHAIN_IMAGES_MAX 3
#define PS5VK_SWAPCHAIN_IMAGES 2
uint32_t
ps5vk_swapchain_images(void);

/* VideoOut and its framebuffers (ps5vk_wsi.c), owned by the newest swapchain
 * of a chain of replacements. */
struct ps5vk_video_out {
   int handle;
   bool registered;
   /* VideoOut accepted its high-frame-rate output for this handle, which is
    * restored before the handle closes. */
   bool high_frame_rate;
   struct ps5vk_direct_mapping buffers;
   /* The buffer on screen, or UINT32_MAX before the first flip. */
   uint32_t shown;
   /* The marker of the last flip. */
   int64_t flip_marker;
};

struct ps5vk_swapchain {
   struct vk_object_base base;
   /* NULL once a newer swapchain has taken VideoOut over. */
   struct ps5vk_video_out *video;
   struct ps5vk_image *images[PS5VK_SWAPCHAIN_IMAGES_MAX];
   /* The image the application holds, or UINT32_MAX. */
   uint32_t acquired;
   bool retired;
};

VK_DEFINE_HANDLE_CASTS(ps5vk_instance, vk.base, VkInstance, VK_OBJECT_TYPE_INSTANCE)
VK_DEFINE_HANDLE_CASTS(ps5vk_physical_device, vk.base, VkPhysicalDevice,
                       VK_OBJECT_TYPE_PHYSICAL_DEVICE)
VK_DEFINE_HANDLE_CASTS(ps5vk_device, vk.base, VkDevice, VK_OBJECT_TYPE_DEVICE)
VK_DEFINE_HANDLE_CASTS(ps5vk_queue, vk.base, VkQueue, VK_OBJECT_TYPE_QUEUE)
VK_DEFINE_HANDLE_CASTS(ps5vk_cmd_buffer, vk.base, VkCommandBuffer, VK_OBJECT_TYPE_COMMAND_BUFFER)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_device_memory, vk.base, VkDeviceMemory,
                               VK_OBJECT_TYPE_DEVICE_MEMORY)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_buffer, vk.base, VkBuffer, VK_OBJECT_TYPE_BUFFER)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_image, vk.base, VkImage, VK_OBJECT_TYPE_IMAGE)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_sampler, base, VkSampler, VK_OBJECT_TYPE_SAMPLER)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_query_pool, base, VkQueryPool, VK_OBJECT_TYPE_QUERY_POOL)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_shader_module, base, VkShaderModule,
                               VK_OBJECT_TYPE_SHADER_MODULE)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_descriptor_set_layout, vk.base, VkDescriptorSetLayout,
                               VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_descriptor_set, base, VkDescriptorSet,
                               VK_OBJECT_TYPE_DESCRIPTOR_SET)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_descriptor_pool, base, VkDescriptorPool,
                               VK_OBJECT_TYPE_DESCRIPTOR_POOL)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_pipeline, base, VkPipeline, VK_OBJECT_TYPE_PIPELINE)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_swapchain, base, VkSwapchainKHR,
                               VK_OBJECT_TYPE_SWAPCHAIN_KHR)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_event, base, VkEvent, VK_OBJECT_TYPE_EVENT)
VK_DEFINE_NONDISP_HANDLE_CASTS(ps5vk_pipeline_cache, base, VkPipelineCache,
                               VK_OBJECT_TYPE_PIPELINE_CACHE)

/* ps5vk_physical_device.c: the instance's physical-device callbacks. */
VkResult
ps5vk_physical_device_create(struct ps5vk_instance *instance,
                             struct ps5vk_physical_device **out_device);

void
ps5vk_physical_device_destroy(struct vk_physical_device *device);

/* ps5vk_queue.c: the queue and its submission buffer. */
VkResult
ps5vk_queue_init(struct ps5vk_device *device, struct ps5vk_queue *queue,
                 const VkDeviceQueueCreateInfo *info);

void
ps5vk_queue_finish(struct ps5vk_queue *queue);

/* pcsx2-vk: the 2D image, framebuffer and viewport extent the device reports:
 * 4096, or PS5VK_MAX_EXTENT_2D's 8192 or 16384 (ps5vk_physical_device.c). */
uint32_t
ps5vk_max_extent_2d(void);

/* pcsx2-vk: waits until the queue's worker has run every job queued so far
 * (PS5VK_ASYNC_SUBMIT); returns at once when nothing is queued. */
void
ps5vk_queue_drain(struct ps5vk_queue *queue);

/* pcsx2-vk: queues a present's flip behind the submissions queued before it
 * (PS5VK_ASYNC_SUBMIT): the worker waits for and resets the wait syncs, then
 * flips (ps5vk_queue_flip). The syncs are the semaphores' own payloads. */
VkResult
ps5vk_queue_flip_async(struct ps5vk_queue *queue, int video, uint32_t buffer_index,
                       int64_t marker, struct vk_sync *const *waits, uint32_t wait_count);

/* pcsx2-vk: reads PS5VK_LIVE_DIR's flag files when a second has passed since
 * the last read (ps5vk_device.c); the queue calls it once per submission. */
void
ps5vk_device_poll_live(struct ps5vk_device *device);

/* Submits the flip of a VideoOut buffer in a stream of its own, once the
 * previous flip is shown; with wait, returns when VideoOut's flip status
 * reaches marker (ps5vk_queue.c). */
VkResult
ps5vk_queue_flip(struct ps5vk_queue *queue, int video, uint32_t buffer_index, int64_t marker,
                 bool wait);

/* ps5vk_query.c: occlusion queries, which are the GPU's z-pass counter
 * sampled around a region and scaled to samples. */
VkResult
ps5vk_CreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo *pCreateInfo,
                      const VkAllocationCallbacks *pAllocator, VkQueryPool *pQueryPool);

void
ps5vk_DestroyQueryPool(VkDevice device, VkQueryPool queryPool,
                       const VkAllocationCallbacks *pAllocator);

VkResult
ps5vk_GetQueryPoolResults(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery,
                          uint32_t queryCount, size_t dataSize, void *pData, VkDeviceSize stride,
                          VkQueryResultFlags flags);

void
ps5vk_ResetQueryPool(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery,
                     uint32_t queryCount);

/* ps5vk_pipeline.c: creates the pipeline's AGC shader objects on first use;
 * the result of that one attempt. */
VkResult
ps5vk_pipeline_prepare_shaders(struct ps5vk_device *device, struct ps5vk_pipeline *pipeline);

struct nir_shader;

/* ps5vk_nir.c: a clone of the NIR a meta pipeline stage carries, with push
 * constants lowered to the reserved uniform-buffer binding and the dead layer
 * output removed; NULL when it cannot be cloned. Release it with
 * ps5vk_nir_free. */
struct nir_shader *
ps5vk_nir_prepare(const struct nir_shader *source, uint32_t push_constant_bytes);

struct nir_shader *
ps5vk_nir_noop_fragment(void);

void
ps5vk_nir_free(struct nir_shader *nir);

/* ps5vk_draw.c: the device's vk_meta, with the flags this driver can honestly
 * set (docs/M5_PHASE_C.md, C1b question 2). */
VkResult
ps5vk_meta_init(struct ps5vk_device *device);

void
ps5vk_meta_finish(struct ps5vk_device *device);

/* The AGC command-buffer and submission ABI, as src/agc_abi.hpp and the test
 * runner declare them: helpers append packets at up and return their start. */
struct ps5vk_agc_command_buffer {
   uint32_t *bottom;
   uint32_t *top;
   uint32_t *up;
   uint32_t *down;
   uintptr_t callback;
   void *user_data;
   uint32_t reserved_dwords;
   uint32_t padding;
};

struct ps5vk_agc_submit_description {
   void *words;
   uint32_t word_count;
   uint8_t flag;
   uint8_t padding[3];
};

/* The callback AGC calls when a helper needs more words than a command buffer
 * has left (ps5vk_queue.c); the driver sizes its buffers so that it never
 * happens. */
uint8_t
ps5vk_agc_out_of_space(struct ps5vk_agc_command_buffer *buffer, uint32_t words, void *user_data);

/* libSceAgc and libSceAgcDriver on the console; host/agc/agc_host.cpp and
 * host/ps5/ps5_host.cpp on the PC. */
int32_t
sceAgcInit(uint32_t version);

void *
sceAgcGetRegisterDefaults(void);

int32_t
sceAgcCreateShader(void **shader, void *header, void *code);

int32_t
sceAgcLinkShaders(void *context, void *uniforms, void *reserved, void *vertex_shader,
                  void *pixel_shader, uint32_t primitive_type);

uint32_t *
sceAgcDcbSetCxRegistersIndirect(void *buffer, const void *table, uint32_t count);

uint32_t *
sceAgcDcbSetUcRegistersIndirect(void *buffer, const void *table, uint32_t count);

uint32_t *
sceAgcDcbSetShRegistersIndirect(void *buffer, const void *table, uint32_t count);

/* SET_SH_REG: count values from one SH register offset, in the stream itself.
 * A draw writes its stage's user data with it (offset 0x8c for the vertex
 * stage, 0x0c for the pixel stage), because the register tables a shader
 * object carries hold no user-data registers (console run pid 117). */
uint32_t *
sceAgcCbSetShRegisterRangeDirect(void *buffer, uint32_t offset, const uint32_t *values,
                                 uint32_t count);

/* The index-buffer packets of an indexed draw, in the order the recorded
 * streams use them: SET_UCONFIG_REG_INDEX of the index size, INDEX_BASE,
 * INDEX_BUFFER_SIZE and DRAW_INDEX_2 (host/agc/agc_host.cpp,
 * golden/runner/m3-vertex-1.json). Size 0 is UINT16, size 1 is UINT32 (R19). */
uint32_t *
sceAgcDcbSetIndexSize(void *buffer, uint8_t size, uint8_t reserved);

uint32_t *
sceAgcDcbSetIndexBuffer(void *buffer, void *indices);

uint32_t *
sceAgcDcbSetIndexCount(void *buffer, uint32_t count);

uint32_t *
sceAgcDcbDrawIndex(void *buffer, uint32_t count, void *indices, uint64_t modifier);

uint32_t *
sceAgcDcbDrawIndexAuto(void *buffer, uint32_t count, uint64_t modifier);

/* How many instances the draw that follows runs: the packet ps5-opengl's
 * runtime emits immediately before an instanced draw, and one to put the count
 * back to one after it (ps5_agc_set_instances, the AGC library's
 * sceAgcDcbSetNumInstances). */
uint32_t *
sceAgcDcbSetNumInstances(void *buffer, uint32_t count);

uint32_t *
sceAgcCbReleaseMem(void *buffer, uint8_t event, int16_t control, uint64_t a, int8_t b, void *c,
                   uint32_t d, uint64_t e, uint16_t f, uint16_t g, int8_t h, int32_t i);

int32_t
sceAgcDriverSubmitDcb(void *description);

int32_t
sceAgcSuspendPoint(void);

uint32_t
sceAgcDriverGetWaitRenderingPacketSizeInDwords(void);

/* Writes the wait packet for a VideoOut buffer at *up and advances it;
 * returns 0 on success. */
uint32_t
sceAgcDriverWaitUntilSafeForRendering(uint32_t **up, uint32_t words, uint32_t reserved,
                                      uint32_t video, int buffer_index);

uint32_t *
sceAgcDcbSetFlip(void *buffer, uint32_t video, int buffer_index, uint32_t mode, int64_t marker);

/* libSceVideoOut on the console, host/ps5/ps5_host.cpp on the PC, declared as
 * the test runner declares them; the arguments named reserved are 0 in the
 * runner, ProsperoLight and ps5-opengl. */
int
sceVideoOutOpen(int32_t user, int32_t bus, int32_t index, const void *parameter);

int
sceVideoOutClose(int32_t handle);

int
sceVideoOutSetFlipRate(int32_t handle, int32_t rate);

void
sceVideoOutSetBufferAttribute2(void *attribute, uint64_t pixel_format, uint32_t reserved1,
                               uint32_t width, uint32_t height, uint64_t reserved2,
                               uint32_t reserved3, uint64_t reserved4);

int
sceVideoOutRegisterBuffers2(int32_t handle, int32_t set, int32_t start, void *buffers,
                            int32_t count, void *attribute, int32_t reserved, void *option);

int
sceVideoOutUnregisterBuffers(int32_t handle, int32_t set);

int
sceVideoOutGetFlipStatus(int32_t handle, void *status);

int
sceVideoOutWaitVblank(int32_t handle);

int
sceVideoOutIsFlipPending(int32_t handle);

/* pcsx2-vk (133r57e): a flip from the CPU, at the next vblank with mode 1. Only
 * the output check's flips of the cleared buffers (ps5vk_wsi.c): a frame's
 * flip is a GPU submission (ps5vk_queue_flip). */
int
sceVideoOutSubmitFlip(int32_t handle, int32_t buffer, uint32_t mode, int64_t argument);

/* pcsx2-vk (vk-285-131, from PS5_Vulkan's R51): the output selector. Mode 15 is
 * VideoOut's high-frame-rate output (119.88 Hz) and mode 1 puts the default
 * back; the other arguments are NULL in ps5-opengl's runtime and here. */
int
sceVideoOutIsOutputSupported(int32_t handle, uint32_t mode, const void *a, const void *b,
                             const void *c);

int
sceVideoOutConfigureOutput(int32_t handle, uint32_t mode, const void *a, const void *b,
                           const void *c);

int
sceKernelUsleep(uint32_t microseconds);

/* pcsx2-vk (vk-285-87): the CPU the calling thread runs on, for the recorder's
 * and the queue worker's placement in the profile (host: sched_getcpu). */
int
sceKernelGetCurrentCpu(void);

/* The PS5 kernel: libkernel on the console, host/ps5/ps5_host.cpp on the PC.
 * Declared as the test runner declares them (src/diagnostics.cpp). */
int64_t
sceKernelGetDirectMemorySize(void);

int32_t
sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t bytes,
                              size_t alignment, int type, int64_t *start);

int32_t
sceKernelMapDirectMemory(void **address, size_t bytes, int protection, int flags, int64_t start,
                         size_t alignment);

int32_t
sceKernelMunmap(void *address, size_t bytes);

int32_t
sceKernelReleaseDirectMemory(int64_t start, size_t bytes);

/* pcsx2-vk (vk-285-131, vk-285-133): the output, for the application
 * (ps5vk_wsi.c). The refresh rate the open output runs at, in millihertz, and
 * 0 while none is open; the default output put back before the process ends,
 * true when a 120 Hz output took it; and the param.json finding with what the
 * last output did, as one line for the application's own log. */
uint32_t
ps5vk_output_refresh_millihertz(void);

bool
ps5vk_output_restore_default(void);

const char *
ps5vk_output_status(void);

#ifdef __cplusplus
}
#endif

#endif /* PS5VK_PRIVATE_H */
