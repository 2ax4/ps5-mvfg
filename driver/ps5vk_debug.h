/*
 * PS5 Vulkan driver - test-only access to image storage.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Milestone 5 Phase C1 (docs/M5_PHASE_C.md). Not part of any Vulkan API.
 * Swapchain images have no VkDeviceMemory an application could map, so the
 * console test runner (src/diagnostics.cpp) reads presented frames back
 * through this function. The PC's loader driver does not export it.
 *
 * The second export is what a PC rebuild needs from a console run: the stage
 * mappings the driver compiled its pipelines into. AGC relocates each
 * pipeline's shader headers in place and writes its linked context and
 * uniforms there, and the PC model cannot compute any of that -- it replays
 * it. One run with one pipeline is covered by the capture's stage image; a
 * frame with a second pipeline, which every vk_meta clear, blit, depth clear
 * and resolve has, needs the second one too (docs/M5_PHASE_C.md, the PC
 * model's pipeline capture).
 */

#ifndef PS5VK_DEBUG_H
#define PS5VK_DEBUG_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The CPU address of an image's texel storage and its size in bytes, or NULL
 * and 0 for an image without storage. */
void *
ps5vk_debug_image_storage(VkImage image, size_t *bytes);

/* An occlusion query pool's counters: their CPU address and the mapping's size
 * in bytes, or NULL and 0 for no pool (Phase V0-query). The console test runner
 * logs them with the frame's capture because the submission's ZPASS_DONE
 * samples name these addresses, and a PC replay has to hand the pool the same
 * mapping for the two streams to compare (tools/ps5vk_log.py's region kinds). */
void *
ps5vk_debug_query_pool_storage(VkQueryPool pool, size_t *bytes);

/* One pipeline's stage mapping: GPU-visible memory AGC relocated the
 * pipeline's headers in and linked its context and uniforms in. */
typedef struct ps5vk_debug_stage {
   void *address;
   size_t bytes;
} ps5vk_debug_stage;

/* The device's live pipeline stages, in the order their pipelines created
 * them, up to capacity; returns how many there are. The console test runner
 * logs them so a PC rebuild can replay the pipelines the console ran. */
uint32_t
ps5vk_debug_pipeline_stages(VkDevice device, ps5vk_debug_stage *stages, uint32_t capacity);

/* The primitive type a graphics pipeline hands sceAgcLinkShaders -- AMD's DI_PT_*
 * value, VGT_PRIMITIVE_TYPE's (ps5vk_pipeline.c) -- or 0 for no pipeline or a
 * compute one. The PC model replays the link's outputs rather than computing
 * them, so this is where a host check reads what the console's link is told. */
uint32_t
ps5vk_debug_pipeline_primitive_type(VkPipeline pipeline);

/* Why command buffers refuse to draw with a graphics pipeline, or NULL when they
 * draw with it: the reason vkCmdDraw* names when it refuses (ps5vk_pipeline.c,
 * ps5vk_draw_refusal). A pipeline is created with its state whatever the answer,
 * so this is how a host check asks the question a draw would, without the
 * console capture a PC draw of the pipeline needs. NULL for no pipeline or a
 * compute one. */
const char *
ps5vk_debug_pipeline_draw_refusal(VkPipeline pipeline);

/* The colour words a draw with a graphics pipeline records (pcsx2-vk): its
 * CB_BLEND0_CONTROL word (0 when it does not blend), and the CB_TARGET_MASK and
 * CB_SHADER_MASK words it writes beside them when its write masks are not
 * target 0's RGBA -- 0xf and the pixel package's own mask otherwise, which the
 * draw leaves to the viewport block and the package. False for no pipeline or a
 * compute one. Like the refusal above, this is the draw's answer without the
 * console capture a PC draw of the pipeline needs. */
bool
ps5vk_debug_pipeline_colour_words(VkPipeline pipeline, uint32_t *blend_control,
                                  uint32_t *target_mask, uint32_t *shader_mask);

/* The SPI_SHADER_COL_FORMAT nibbles a graphics pipeline compiled its pixel
 * stage for, one per colour attachment (ps5vk_color_export_options), or 0 when
 * it left every export to the compiler's default, and for no pipeline or a
 * compute one. The second source's MRT1 nibble is the compiler's, not here. */
uint32_t
ps5vk_debug_pipeline_colour_exports(VkPipeline pipeline);

/* The command buffers' GPU-visible table chunks, newest first, up to
 * capacity; returns how many there are. The register tables a submission
 * names live in these, so a capture of the words is only comparable with a
 * capture of the tables they point at. */
uint32_t
ps5vk_debug_table_chunks(VkDevice device, ps5vk_debug_stage *chunks, uint32_t capacity);

/* The 16 bytes the last draw's push constants were copied into, and how many of
 * them the draw's pipeline reads (R9): the block a stage's reserved set-0
 * binding points at, so a probe can assert the upload itself rather than infer
 * it from pixels. *block is NULL and *bytes zero before the first draw. */
void
ps5vk_debug_push_constants(VkDevice device, const void **block, uint32_t *bytes,
                           const uint32_t **descriptor);
/* Where the last draw programmed the push-constant pointer: the stage, the
 * user-data dword and the two words written there (R9). *dword is UINT32_MAX
 * when no stage read push constants. */
void
ps5vk_debug_push_constant_user_data(VkDevice device, uint32_t *stage, uint32_t *dword,
                                    uint32_t *low, uint32_t *high);

/* The vertex input the last draw programmed: the base-vertex user-data dword
 * (UINT32_MAX when the vertex stage reads none) and the value written there --
 * the index buffer's vertex offset for an indexed draw, the first vertex for a
 * non-indexed one -- and each vertex-buffer record's element count, up to
 * capacity. Returns how many bindings the draw's table has. */
uint32_t
ps5vk_debug_draw_vertex_input(VkDevice device, uint32_t *base_vertex_dword, uint32_t *base_vertex,
                              uint32_t *records, uint32_t capacity);

/* One descriptor table the last draw built (R7): the stage that reads it, the
 * set it belongs to, the user-data dword its pointer was written to, the pointer
 * as programmed and the table's size in bytes. */
typedef struct ps5vk_debug_table {
   uint32_t stage;
   uint32_t set;
   uint32_t user_data_dword;
   uint32_t address_low;
   uint32_t address_high;
   /* The table itself, as the draw allocated it: the words a caller reads
    * instead of the address the ABI carries, which is one dword in this
    * driver's 32-bit-pointer build. */
   const uint32_t *words;
   size_t bytes;
} ps5vk_debug_table;

/* The tables the last draw built, in the order it built them, up to capacity;
 * returns how many there are. One per set each stage read, because a set's table
 * is sized from that set's own bindings and its pointer is its own user-data
 * dword: a probe asserts both sets' pointers and contents from this rather than
 * inferring them from pixels (R7, docs/M5_PHASE_C.md). */
uint32_t
ps5vk_debug_descriptor_tables(VkDevice device, ps5vk_debug_table *tables, uint32_t capacity);

/* One colour attachment of the last begin-rendering, as the draw programmed it:
 * the attachment's index, the dword offset of its CB_COLORi_BASE register, and
 * the address word written there. This is what makes the per-attachment table
 * (ps5vk_draw.c, ps5vk_target_offsets) assertable on the host: the offsets are
 * the derivation and the values are the attachments, so a driver that programmed
 * one target and reused its row for the others reports one address twice, and a
 * driver that derived the wrong column reports an offset its neighbours share
 * (R7 step 1b; the probe is v0-mrt in src/diagnostics.cpp). */
typedef struct ps5vk_debug_target {
   uint32_t index;
   uint32_t base_offset;
   uint32_t base_value;
} ps5vk_debug_target;

/* The colour attachments of the last begin-rendering, in attachment order, up to
 * capacity; returns how many there were. */
uint32_t
ps5vk_debug_colour_targets(VkDevice device, ps5vk_debug_target *targets, uint32_t capacity);

/* The device's live bound buffers, newest first, up to capacity; returns how
 * many there are. A submission names their addresses -- an index buffer's
 * INDEX_BASE, a vertex-buffer table's first record -- so a capture that
 * lists them lets a replay hand the same addresses to a PC rebuild's own
 * buffers (tools/golden.py, a driver run's replay). Buffers that are not
 * bound yet have no address and are skipped. */
uint32_t
ps5vk_debug_buffers(VkDevice device, ps5vk_debug_stage *buffers, uint32_t capacity);

/* The words of the last command stream the device queued, and their count in
 * dwords, or NULL and 0 before the first submission. They stay valid until
 * the next submission replaces them. */
const uint32_t *
ps5vk_debug_last_submission(VkDevice device, uint32_t *dwords);

/* pcsx2-vk (late_display_wait): where the last submission's first VideoOut
 * wait sat in its stream, -1 for none, and whether it was a late one -- a
 * command buffer's own, in front of its rendering into the swapchain image --
 * rather than the queue's at the submission's start. */
int64_t
ps5vk_debug_display_wait(VkDevice device, bool *late);

/* pcsx2-vk (vk-285-39, cpu_transfers): how many image clears the command
 * buffer's recording made renderings of, rather than CPU clears at a split. */
uint32_t
ps5vk_debug_gpu_clears(VkCommandBuffer command_buffer);

/* The steps of the last submission, in the order the GPU ran them, up to
 * capacity; returns how many there are. A submission is one step unless its
 * copies or a render-to-texture sample split it (ps5vk_cmd_buffer_split), and
 * the words of the steps after the first stay valid exactly as
 * ps5vk_debug_last_submission's do, so a capture reads the whole submission
 * through this. */
uint32_t
ps5vk_debug_submission_steps(VkDevice device, ps5vk_debug_stage *steps, uint32_t capacity);

/* The VideoOut handle the device presents through, or -1 when it presents
 * through none. A submission's wait packet carries it, so a replay that
 * presents has to know it (tools/golden.py, a driver run's replay). */
int
ps5vk_debug_video_handle(VkDevice device);

/* pcsx2-vk: the in-stream colour barrier (ps5vk_private.h, PS5VK_GPU_BARRIER_*):
 * the fence's GPU address (0 when it is unmapped), the value the last barrier
 * recorded, the stuck waits the queue released, and whether draws use the
 * barrier now. */
void
ps5vk_debug_gpu_barrier(VkDevice device, uint64_t *fence, uint32_t *last_value, uint32_t *rescues,
                        bool *enabled);

/* pcsx2-vk (2026-11-15): 1 when a compute dispatch recorded now ends with the
 * in-stream barrier, whose cache action lets the dispatch or draw after it read
 * what this one stored (ps5vk_private.h, compute_barrier_off): the barrier is on,
 * no stuck wait turned it off, and the live flag vk_nocsbarrier is not set. 0
 * otherwise. A title whose compute passes store an image, sample it and store it
 * again within one frame asks before it runs them: without the barrier a later
 * pass can sample what an earlier one stored a moment before. */
uint32_t
ps5vk_debug_compute_barrier(VkDevice device);

/* pcsx2-vk (vk-285-87): the driver's own threads, for a title that places its
 * threads on the CPUs: bit 0 of the result when *recorder holds the recorder's
 * thread (PS5VK_RECORD_THREAD, ps5vk_record.c), bit 1 when *queue_worker holds
 * the asynchronous queue's worker (ps5vk_queue.c), which starts at the first
 * asynchronous submission. */
uint32_t
ps5vk_debug_threads(VkDevice device, pthread_t *recorder, pthread_t *queue_worker);

/* pcsx2-vk (vk-285-94): whether timestamps recorded from now on carry the
 * completion marker's cache actions (flush != 0, the default) or none, as
 * radv's do. Returns whether they carried them before. For a GPU profiler that
 * writes a timestamp after every draw. */
uint32_t
ps5vk_debug_timestamp_flush(uint32_t flush);

#ifdef __cplusplus
}
#endif

#endif /* PS5VK_DEBUG_H */
