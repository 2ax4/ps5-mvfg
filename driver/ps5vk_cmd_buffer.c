/*
 * PS5 Vulkan driver - command buffers.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Milestone 5 Phases B5 and B7 (docs/M5_PHASE_B.md). Command pools,
 * allocation, reset and freeing are Mesa's common implementation. A command
 * buffer adds the PM4 words recorded into it (ps5vk_draw.c), which submission
 * copies into the queue's GPU-visible buffer (ps5vk_queue.c), and the register
 * tables those words point at. The tables live in GPU-visible chunks the
 * command buffer keeps across resets: submission is synchronous, so once
 * vkQueueSubmit returns the GPU no longer reads them.
 */

#include "ps5vk_private.h"

#include <fcntl.h>
#include <unistd.h>
#include "ps5vk_debug.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "vk_alloc.h"
#include "vk_command_pool.h"

void
ps5vk_cmd_buffer_error(struct ps5vk_cmd_buffer *cmd_buffer, VkResult result,
                       const char *command, const char *file, int line, const char *format, ...)
{
   /* stderr is the title's trace even when it has no Vulkan debug messenger.
    * Keep Mesa's callback too, and evaluate the format arguments only once. */
   va_list args;
   va_start(args, format);
   fprintf(stderr, "[ps5vk] recording refusal in %s: ", command);
   vfprintf(stderr, format, args);
   fputc('\n', stderr);
   va_end(args);
   /* the game bring-up (M3d): the title's stderr is unreachable (its dup2 is refused),
    * so the refusal also goes fd-level where the frame loop can read it. */
   {
      char msg[512];
      int n = snprintf(msg, sizeof(msg), "[ps5vk] recording refusal in %s: ", command);
      va_start(args, format);
      if (n > 0 && (size_t)n < sizeof(msg) - 2)
         n += vsnprintf(msg + n, sizeof(msg) - n - 1, format, args);
      va_end(args);
      if (n < 0)
         n = 0;
      if ((size_t)n > sizeof(msg) - 2)
         n = (int)sizeof(msg) - 2;
      msg[n] = '\n';
      int fd = open("/data/gta6-lsfg-agc.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
      if (fd >= 0) {
         (void)!write(fd, msg, (size_t)n + 1);
         close(fd);
      }
   }
   va_start(args, format);
   vk_command_buffer_set_error(&cmd_buffer->vk,
                               __vk_errorv(cmd_buffer, result, file, line, format, args));
   va_end(args);
}

static void
ps5vk_cmd_buffer_release_tables(struct ps5vk_cmd_buffer *cmd_buffer)
{
   struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   struct ps5vk_table_chunk *chunk = cmd_buffer->table_chunks;
   while (chunk != NULL) {
      struct ps5vk_table_chunk *const next = chunk->next_in_buffer;
      /* The device's list is what the runner's capture reads, so a chunk that
       * goes away leaves it. */
      struct ps5vk_table_chunk **at = &device->table_chunks;
      while (*at != NULL && *at != chunk)
         at = &(*at)->next_in_device;
      if (*at == chunk)
         *at = chunk->next_in_device;
      ps5vk_direct_mapping_destroy(&chunk->mapping);
      free(chunk);
      chunk = next;
   }
   cmd_buffer->table_chunks = NULL;
   cmd_buffer->table_chunk = NULL;
   cmd_buffer->table_bytes_used = 0;
}

/* Forgets what was recorded: words, table use, bound pipeline, bound sets and
 * rendering. */
static void
ps5vk_cmd_buffer_clear_state(struct ps5vk_cmd_buffer *cmd_buffer)
{
   util_dynarray_clear(&cmd_buffer->words);
   util_dynarray_clear(&cmd_buffer->targets);
   /* pcsx2-vk (vk-285-120): and the targets' index with the list
    * (ps5vk_cmd_buffer_find_target). */
   if (cmd_buffer->target_slots != NULL)
      memset(cmd_buffer->target_slots, 0,
             (size_t)cmd_buffer->target_slot_capacity * sizeof(*cmd_buffer->target_slots));
   cmd_buffer->target_indexed = 0;
   /* pcsx2-vk (vk-285-58): a recording knows no register's value when it
    * starts (struct ps5vk_reg_shadow). */
   ps5vk_reg_shadow_forget(&cmd_buffer->reg_shadow);
   /* pcsx2-vk (vk-285-61): nor has it traced anything yet. */
   cmd_buffer->trace_started = false;
   cmd_buffer->trace_display = false;
   cmd_buffer->trace_barriers = 0;
   /* pcsx2-vk: a recording starts on a drained queue (ps5vk_queue.c). */
   ps5vk_cmd_buffer_forget_samples(cmd_buffer);
   cmd_buffer->draw_sampled_count = 0;
   /* pcsx2-vk (vk-285-72): as far as this recording knows; the queue orders it
    * against the command buffers before it (ps5vk_private.h, drained). */
   cmd_buffer->drained = false;
   cmd_buffer->upload_before_drain = false;
   /* pcsx2-vk: the late display waits belong to the recording that holds them. */
   cmd_buffer->display_waits = 0;
   cmd_buffer->display_wait_at = UINT32_MAX;
   cmd_buffer->gpu_clears = 0;
   /* A vkCmdUpdateBuffer snapshot belongs to the recording it was made for. */
   util_dynarray_foreach (&cmd_buffer->copies, struct ps5vk_memory_copy, copy)
      free(copy->owned_source);
   util_dynarray_clear(&cmd_buffer->copies);
   /* The chunks stay mapped across resets -- submission is synchronous -- but
    * the next recording starts at the first of them again. */
   cmd_buffer->table_chunk = cmd_buffer->table_chunks;
   cmd_buffer->table_bytes_used = 0;
   /* pcsx2-vk: the deferred table flush covers the next recording's tables
    * only (ps5vk_private.h, defer_table_flush). */
   for (struct ps5vk_table_chunk *chunk = cmd_buffer->table_chunks; chunk != NULL;
        chunk = chunk->next_in_buffer)
      chunk->used = 0;
   cmd_buffer->tables_deferred = false;
   cmd_buffer->pipeline = NULL;
   /* A set bound before the reset does not stay bound: the recording that
    * follows is a new command buffer's, and a stale set there would be one the
    * application never bound in it (ps5vk_descriptor_set.c). */
   memset(cmd_buffer->descriptor_sets, 0, sizeof(cmd_buffer->descriptor_sets));
   memset(cmd_buffer->descriptor_set_offsets, 0, sizeof(cmd_buffer->descriptor_set_offsets));
   /* Push descriptors are undefined when recording begins, and nothing bound
    * names a push set any more. */
   ps5vk_cmd_buffer_free_push_sets(cmd_buffer);
   cmd_buffer->rendering = false;
}

static VkResult
ps5vk_cmd_buffer_create(struct vk_command_pool *pool, VkCommandBufferLevel level,
                        struct vk_command_buffer **out_command_buffer)
{
   struct vk_device *const device = pool->base.device;
   struct ps5vk_cmd_buffer *const cmd_buffer =
      vk_zalloc(&pool->alloc, sizeof(*cmd_buffer), 8, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!cmd_buffer)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* pcsx2-vk (vk-285-86): with the recorder, a primary's commands are copied
    * into its queue too, on their way to the recorder's thread
    * (ps5vk_record.c). */
   const struct ps5vk_device *const ps5_device = container_of(device, struct ps5vk_device, vk);
   const VkResult result = vk_command_buffer_init_with_params(
      &cmd_buffer->vk, &(struct vk_command_buffer_init_params){
         .pool = pool,
         .ops = &ps5vk_cmd_buffer_ops,
         .level = level,
         .needs_cmd_queue =
            level == VK_COMMAND_BUFFER_LEVEL_SECONDARY || ps5_device->recorder != NULL,
      });
   if (result != VK_SUCCESS) {
      vk_free(&pool->alloc, cmd_buffer);
      return result;
   }
   util_dynarray_init(&cmd_buffer->words, NULL);
   util_dynarray_init(&cmd_buffer->targets, NULL);
   /* pcsx2-vk (vk-285-120): the sampled-image set and the targets' index start
    * empty (vk_zalloc) and allocate their slots on first use. */
   cmd_buffer->sampled_images = (struct ps5vk_sampled_set){0};
   cmd_buffer->target_slots = NULL;
   cmd_buffer->target_slot_capacity = 0;
   cmd_buffer->target_indexed = 0;
   util_dynarray_init(&cmd_buffer->copies, NULL);
   ps5vk_cmd_buffer_clear_state(cmd_buffer);

   *out_command_buffer = &cmd_buffer->vk;
   return VK_SUCCESS;
}

static void
ps5vk_cmd_buffer_reset(struct vk_command_buffer *vk_cmd_buffer, VkCommandBufferResetFlags flags)
{
   struct ps5vk_cmd_buffer *const cmd_buffer =
      container_of(vk_cmd_buffer, struct ps5vk_cmd_buffer, vk);
   /* pcsx2-vk (vk-285-86): the recorder's thread is done with this command
    * buffer's commands before they are freed, and with every command buffer
    * before the device's chunk list changes (ps5vk_record.c). */
   struct ps5vk_device *const record_device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   /* pcsx2-vk (vk-285-97): off the fast wrappers' list first. */
   ps5vk_record_end_cmd(record_device, cmd_buffer);
   ps5vk_record_sync_cmd(record_device, cmd_buffer);
   if (flags & VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT)
      ps5vk_record_sync(record_device);
   cmd_buffer->record_deferred = false;
   vk_command_buffer_reset(&cmd_buffer->vk);
   if (flags & VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT) {
      ps5vk_cmd_buffer_release_tables(cmd_buffer);
      util_dynarray_fini(&cmd_buffer->words);
      util_dynarray_init(&cmd_buffer->words, NULL);
   }
   ps5vk_cmd_buffer_clear_state(cmd_buffer);
}

static void
ps5vk_cmd_buffer_destroy(struct vk_command_buffer *vk_cmd_buffer)
{
   struct ps5vk_cmd_buffer *const cmd_buffer =
      container_of(vk_cmd_buffer, struct ps5vk_cmd_buffer, vk);
   struct vk_command_pool *const pool = cmd_buffer->vk.pool;
   /* pcsx2-vk (vk-285-86): as for a reset that releases the chunks. */
   ps5vk_record_sync(container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk));
   /* pcsx2-vk (vk-285-97): its handle may come back for another command buffer. */
   ps5vk_record_forget_cmd(container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk),
                           cmd_buffer);
   ps5vk_cmd_buffer_release_tables(cmd_buffer);
   ps5vk_cmd_buffer_free_push_sets(cmd_buffer);
   util_dynarray_foreach (&cmd_buffer->copies, struct ps5vk_memory_copy, copy)
      free(copy->owned_source);
   util_dynarray_fini(&cmd_buffer->targets);
   free(cmd_buffer->target_slots);
   free(cmd_buffer->sampled_images.slots);
   util_dynarray_fini(&cmd_buffer->copies);
   util_dynarray_fini(&cmd_buffer->words);
   vk_command_buffer_finish(&cmd_buffer->vk);
   vk_free(&pool->alloc, cmd_buffer);
}

const struct vk_command_buffer_ops ps5vk_cmd_buffer_ops = {
   .create = ps5vk_cmd_buffer_create,
   .reset = ps5vk_cmd_buffer_reset,
   .destroy = ps5vk_cmd_buffer_destroy,
};

void *
ps5vk_cmd_buffer_table(struct ps5vk_cmd_buffer *cmd_buffer, size_t bytes, size_t alignment)
{
   assert(alignment != 0 && (alignment & (alignment - 1)) == 0);
   bytes = ALIGN_POT(bytes, sizeof(uint64_t));
   assert(bytes <= PS5VK_TABLE_CHUNK_BYTES);
   for (;;) {
      if (cmd_buffer->table_chunk != NULL) {
         const struct ps5vk_direct_mapping *const chunk = &cmd_buffer->table_chunk->mapping;
         /* A descriptor's address has to keep its low byte zero, and the
          * chunk's first byte is aligned, so padding between tables is
          * enough. */
         const size_t offset = ALIGN_POT(cmd_buffer->table_bytes_used, alignment);
         if (offset <= chunk->bytes && bytes <= chunk->bytes - offset) {
            void *const table = (uint8_t *)chunk->address + offset;
            cmd_buffer->table_bytes_used = offset + bytes;
            /* pcsx2-vk: how far this recording's tables reach in the chunk. */
            if (cmd_buffer->table_chunk->used < offset + bytes)
               cmd_buffer->table_chunk->used = offset + bytes;
            return table;
         }
         cmd_buffer->table_chunk = cmd_buffer->table_chunk->next_in_buffer;
         cmd_buffer->table_bytes_used = 0;
         continue;
      }

      struct ps5vk_table_chunk *const node = malloc(sizeof(*node));
      if (node == NULL) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY,
                                 "no memory to track register tables");
         return NULL;
      }
      *node = (struct ps5vk_table_chunk){};
      const int32_t result =
         ps5vk_direct_mapping_create(&node->mapping, PS5VK_TABLE_CHUNK_BYTES,
                                     PS5VK_DIRECT_PAGE_BYTES);
      if (result != 0) {
         free(node);
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                                 "register tables could not be mapped in the address window: "
                                 "0x%08x", (unsigned)result);
         return NULL;
      }
      /* Append to the command buffer's list: the next table goes in this
       * chunk, and the chunks before it are full. */
      node->next_in_buffer = NULL;
      struct ps5vk_table_chunk **tail = &cmd_buffer->table_chunks;
      while (*tail != NULL)
         tail = &(*tail)->next_in_buffer;
      *tail = node;
      cmd_buffer->table_chunk = node;
      /* The device's list is what the runner's capture reads. */
      struct ps5vk_device *const device =
         container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
      node->next_in_device = device->table_chunks;
      device->table_chunks = node;
   }
}

void
ps5vk_cmd_buffer_flush_table(struct ps5vk_cmd_buffer *cmd_buffer, const void *table, size_t bytes)
{
   const struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   if (device->defer_table_flush) {
      cmd_buffer->tables_deferred = true;
      return;
   }
   ps5vk_flush_cpu_cache(table, bytes);
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_BeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo *pBeginInfo)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   /* pcsx2-vk (vk-285-86): the previous recording's commands are encoded
    * before this one starts over (ps5vk_record.c). */
   ps5vk_record_sync_cmd(device, cmd_buffer);
   /* Resets a command buffer that is not in the initial state first. */
   vk_command_buffer_begin(&cmd_buffer->vk, pBeginInfo);
   /* Secondary commands are encoded only when the primary executes them. */
   cmd_buffer->record_deferred = ps5vk_record_begin(device, cmd_buffer);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_EndCommandBuffer(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   /* pcsx2-vk (vk-285-86): a recording on the recorder's thread ends here once
    * that thread has encoded all of it, so the result is the recording's own
    * (ps5vk_record.c). */
   if (cmd_buffer->record_deferred) {
      struct ps5vk_device *const record_device =
         container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
      ps5vk_record_end_cmd(record_device, cmd_buffer);
      ps5vk_record_sync_cmd(record_device, cmd_buffer);
      cmd_buffer->record_deferred = false;
   }
   /* pcsx2-vk (vk-285-61): a traced recording ends with its end timestamp. */
   if (cmd_buffer->trace_started && !vk_command_buffer_has_error(&cmd_buffer->vk)) {
      struct ps5vk_device *const device =
         container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
      uint32_t *const words = util_dynarray_grow(&cmd_buffer->words, uint32_t, PS5VK_TRACE_WORDS);
      if (words != NULL)
         ps5vk_encode_trace_timestamp(words, device->gpu_fence.address, PS5VK_TRACE_END);
   }
   return vk_command_buffer_end(&cmd_buffer->vk);
}

/* pcsx2-vk: FLUSH_AND_INV_DB_DATA_TS, the register database's GFX10 value for
 * the event that writes the depth block's caches back (gfx10.json, 43), with
 * the control word of the colour barrier this driver writes for event 45
 * (FLUSH_AND_INV_CB_DATA_TS). */
#define PS5VK_DEPTH_FLUSH_EVENT 43
#define PS5VK_DEPTH_FLUSH_CONTROL 12

/* A synchronization split with no copy: everything the queue needs is where it
 * falls in the words (ps5vk_queue.c, ps5vk_draw.c). */
bool
ps5vk_cmd_buffer_split(struct ps5vk_cmd_buffer *cmd_buffer, bool flush_depth, uint8_t reason)
{
   /* pcsx2-vk: a synchronization split already standing exactly where this one
    * falls -- nothing recorded since, as when a depth rendering's end split
    * (PS5VK_FULL_STATE, ps5vk_draw.c) is followed by a draw that samples that
    * depth image -- is the same step boundary. The depth flush then joins the
    * step that split ends, instead of becoming a step of its own. */
   struct ps5vk_memory_copy *standing = NULL;
   {
      const uint32_t here = (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t);
      const unsigned records =
         util_dynarray_num_elements(&cmd_buffer->copies, struct ps5vk_memory_copy);
      if (records > 0) {
         struct ps5vk_memory_copy *const last =
            util_dynarray_element(&cmd_buffer->copies, struct ps5vk_memory_copy, records - 1);
         if (last->after_words == here && ps5vk_memory_copy_is_sync(last))
            standing = last;
      }
   }
   /* pcsx2-vk: the step a split ends closes with the queue's colour barrier and
    * completion marker, and nothing in that pair names the depth block. A draw
    * that samples a depth image this command buffer rendered into has the depth
    * caches flushed at the end of the step that rendered it, in front of the
    * marker the queue waits for, so the sample after the wait reads what the
    * render wrote: the order RADV gives a depth-to-texture transition
    * (FLUSH_AND_INV_DB_DATA_TS, then the wait). */
   if (flush_depth) {
      uint32_t flush[16];
      struct ps5vk_agc_command_buffer command = {
         .bottom = flush,
         .top = flush + ARRAY_SIZE(flush),
         .up = flush,
         .down = flush + ARRAY_SIZE(flush),
         .callback = (uintptr_t)ps5vk_agc_out_of_space,
      };
      if (sceAgcCbReleaseMem(&command, PS5VK_DEPTH_FLUSH_EVENT, PS5VK_DEPTH_FLUSH_CONTROL, 1, 0,
                             NULL, 0, 0, 0, 1, 0, 0) == NULL) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "the AGC helpers did not encode the depth flush");
         return false;
      }
      const uint32_t count = (uint32_t)(command.up - command.bottom);
      uint32_t *const recorded = util_dynarray_grow(&cmd_buffer->words, uint32_t, count);
      if (!recorded) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY,
                                 "no memory for a depth flush");
         return false;
      }
      memcpy(recorded, flush, count * sizeof(*flush));
   }
   if (standing != NULL) {
      /* util_dynarray_grow on the words above does not move the copies array,
       * so the standing record is still where it was found. */
      standing->after_words = (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t);
   } else {
      struct ps5vk_memory_copy *const split =
         util_dynarray_grow(&cmd_buffer->copies, struct ps5vk_memory_copy, 1);
      if (!split) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY,
                                 "no memory to record a submission split");
         return false;
      }
      *split = (struct ps5vk_memory_copy){
         .after_words = (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t),
         .split_reason = reason,
      };
   }
   /* pcsx2-vk: the step this split ends has flushed the colour block (the
    * queue's end-of-step barrier) and, with flush_depth, the depth block, and the
    * queue waits for it before the words after it run: every target it flushed
    * holds its rendering in memory for any later sample. The draw that asked for
    * the split marks the targets it renders into unflushed again (ps5vk_draw.c). */
   util_dynarray_foreach (&cmd_buffer->targets, struct ps5vk_render_target, target) {
      if (flush_depth || !target->depth)
         target->unflushed = false;
   }
   /* pcsx2-vk: and every sample recorded before it has completed. */
   ps5vk_cmd_buffer_forget_samples(cmd_buffer);
   cmd_buffer->drained = true;
   return true;
}

/* pcsx2-vk: the in-stream colour barrier (ps5vk_private.h, PS5VK_GPU_BARRIER_*). */
uint32_t
ps5vk_cmd_buffer_gpu_barrier(struct ps5vk_cmd_buffer *cmd_buffer)
{
   struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   if (!device->gpu_wait || device->gpu_wait_rescued || device->gpu_fence.address == NULL)
      return 0;
   /* A synchronization split standing where the draw starts -- nothing recorded
    * since, as after a depth rendering's end split (PS5VK_FULL_STATE) -- already
    * ends a step whose barrier and marker the CPU waits for: the caller's split
    * joins it (ps5vk_cmd_buffer_split), and no barrier is needed here. */
   const uint32_t here = (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t);
   const unsigned records = util_dynarray_num_elements(&cmd_buffer->copies, struct ps5vk_memory_copy);
   if (records > 0) {
      const struct ps5vk_memory_copy *const last =
         util_dynarray_element(&cmd_buffer->copies, struct ps5vk_memory_copy, records - 1);
      if (last->after_words == here && ps5vk_memory_copy_is_sync(last))
         return 0;
   }
   /* Values rise in record order and never reach the rescue's release value;
    * 0 is the fence's cleared value (ps5vk_queue.c). */
   if (device->gpu_fence_value >= PS5VK_GPU_FENCE_RELEASED - 1)
      device->gpu_fence_value = 0;
   const uint32_t value = ++device->gpu_fence_value;
   device->gpu_barriers++;
   /* The barrier flushes the colour block, as a split's step end does, so every
    * colour target holds its rendering in memory for the draws after the wait.
    * The draw marks the targets it renders into unflushed again. */
   util_dynarray_foreach (&cmd_buffer->targets, struct ps5vk_render_target, target) {
      if (!target->depth)
         target->unflushed = false;
   }
   /* The wait holds the command processor until everything before the barrier
    * has completed, the samples of earlier draws included. */
   ps5vk_cmd_buffer_forget_samples(cmd_buffer);
   cmd_buffer->drained = true;
   return value;
}

/* pcsx2-vk (vk-285-70): the in-stream barrier for a depth sample
 * (ps5vk_private.h, depth_sample_gpu). */
uint32_t
ps5vk_cmd_buffer_gpu_barrier_depth(struct ps5vk_cmd_buffer *cmd_buffer)
{
   struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   if (!device->depth_sample_gpu)
      return 0;
   const uint32_t value = ps5vk_cmd_buffer_gpu_barrier(cmd_buffer);
   if (value == 0)
      return 0;
   /* Its event flushes the depth block too (CACHE_FLUSH_AND_INV_TS_EVENT), so
    * every depth target holds its rendering in memory as well, as after a split
    * with the depth flush; the draw marks the targets it renders into unflushed
    * again. */
   util_dynarray_foreach (&cmd_buffer->targets, struct ps5vk_render_target, target)
      target->unflushed = false;
   device->depth_sample_barriers++;
   return value;
}

/* pcsx2-vk: the late display wait (ps5vk_private.h, late_display_wait). */
bool
ps5vk_cmd_buffer_display_wait(struct ps5vk_cmd_buffer *cmd_buffer, int video,
                              uint32_t buffer_index)
{
   if (video < 0 || buffer_index >= 32 ||
       (cmd_buffer->display_waits & (UINT32_C(1) << buffer_index)) != 0)
      return true;
   const uint32_t count = sceAgcDriverGetWaitRenderingPacketSizeInDwords();
   /* pcsx2-vk (vk-285-61): a traced recording's timestamp in front of the wait. */
   struct ps5vk_device *const trace_device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   const bool trace = cmd_buffer->trace_started && trace_device->gpu_fence.address != NULL;
   if (trace) {
      uint32_t *const before = util_dynarray_grow(&cmd_buffer->words, uint32_t, PS5VK_TRACE_WORDS);
      if (before != NULL)
         ps5vk_encode_trace_timestamp(before, trace_device->gpu_fence.address,
                                      PS5VK_TRACE_DISPLAY_BEFORE);
   }
   const uint32_t at = (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t);
   uint32_t *const recorded = util_dynarray_grow(&cmd_buffer->words, uint32_t, count);
   if (!recorded) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY,
                              "no memory for a display wait");
      return false;
   }
   /* The helper reserves more words than it writes (ps5vk_queue.c: 32 against
    * 16) and the GPU skips the rest; zeroed, they are the same words whatever
    * the recording's memory held before. */
   memset(recorded, 0, count * sizeof(*recorded));
   uint32_t *up = recorded;
   const uint32_t result =
      sceAgcDriverWaitUntilSafeForRendering(&up, count, 0, (uint32_t)video, (int)buffer_index);
   if (result != 0 || up != recorded + count) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "the AGC helper did not write the display wait of buffer %u: 0x%08x",
                              buffer_index, (unsigned)result);
      return false;
   }
   cmd_buffer->display_waits |= UINT32_C(1) << buffer_index;
   if (cmd_buffer->display_wait_at == UINT32_MAX)
      cmd_buffer->display_wait_at = at;
   /* pcsx2-vk (vk-285-61): and behind it, once the display has left the buffer. */
   if (trace) {
      uint32_t *const after = util_dynarray_grow(&cmd_buffer->words, uint32_t, PS5VK_TRACE_WORDS);
      if (after != NULL) {
         ps5vk_encode_trace_timestamp(after, trace_device->gpu_fence.address,
                                      PS5VK_TRACE_DISPLAY_AFTER);
         cmd_buffer->trace_display = true;
      }
   }
   return true;
}

/* pcsx2-vk (vk-285-120): the home slot of an address in a table of mask + 1
 * slots, for the sampled-image set and the targets' index. Image and target
 * addresses keep their low byte zero (ps5vk_image.c), and the finaliser
 * spreads the rest over the slot bits. */
static inline uint32_t
ps5vk_address_slot(uint64_t address, uint32_t mask)
{
   uint64_t h = address >> 8;
   h ^= h >> 33;
   h *= UINT64_C(0xff51afd7ed558ccd);
   h ^= h >> 33;
   return (uint32_t)h & mask;
}

/* pcsx2-vk: the write-after-read list (ps5vk_private.h, sampled_images). */
void
ps5vk_cmd_buffer_forget_samples(struct ps5vk_cmd_buffer *cmd_buffer)
{
   struct ps5vk_sampled_set *const set = &cmd_buffer->sampled_images;
   set->count = 0;
   /* A new stamp empties every slot. At the wrap, after 2^32 drains, the
    * slots are cleared for real so that no old stamp comes back current. */
   if (++set->stamp == 0) {
      if (set->slots != NULL)
         memset(set->slots, 0, (size_t)set->capacity * sizeof(*set->slots));
      set->stamp = 1;
   }
   cmd_buffer->sampled_overflow = false;
}

static bool
ps5vk_sampled_set_contains(const struct ps5vk_sampled_set *set, uint64_t address)
{
   if (set->count == 0)
      return false;
   const uint32_t mask = set->capacity - 1;
   for (uint32_t at = ps5vk_address_slot(address, mask);; at = (at + 1) & mask) {
      const struct ps5vk_sampled_slot *const slot = &set->slots[at];
      if (slot->stamp != set->stamp)
         return false;
      if (slot->address == address)
         return true;
   }
}

/* Twice the slots (64 at first), holding the current list under stamp 1;
 * false, with the set as it was, when there is no memory for them. */
static bool
ps5vk_sampled_set_grow(struct ps5vk_sampled_set *set)
{
   if (set->capacity >= UINT32_C(1) << 30)
      return false;
   const uint32_t capacity = set->capacity != 0 ? set->capacity * 2 : 64;
   struct ps5vk_sampled_slot *const slots = calloc(capacity, sizeof(*slots));
   if (slots == NULL)
      return false;
   const uint32_t mask = capacity - 1;
   for (uint32_t old = 0; old < set->capacity; old++) {
      if (set->slots[old].stamp != set->stamp)
         continue;
      uint32_t at = ps5vk_address_slot(set->slots[old].address, mask);
      while (slots[at].stamp != 0)
         at = (at + 1) & mask;
      slots[at] = (struct ps5vk_sampled_slot){.address = set->slots[old].address, .stamp = 1};
   }
   free(set->slots);
   set->slots = slots;
   set->capacity = capacity;
   set->stamp = 1;
   return true;
}

/* Puts address in the set; false when it is not there and there is no memory
 * for it. */
static bool
ps5vk_sampled_set_add(struct ps5vk_sampled_set *set, uint64_t address)
{
   if (set->capacity != 0) {
      const uint32_t mask = set->capacity - 1;
      uint32_t at = ps5vk_address_slot(address, mask);
      while (set->slots[at].stamp == set->stamp) {
         if (set->slots[at].address == address)
            return true;
         at = (at + 1) & mask;
      }
      if (2 * (set->count + 1) <= set->capacity) {
         set->slots[at] = (struct ps5vk_sampled_slot){.address = address, .stamp = set->stamp};
         set->count++;
         return true;
      }
   }
   if (!ps5vk_sampled_set_grow(set))
      return false;
   const uint32_t mask = set->capacity - 1;
   uint32_t at = ps5vk_address_slot(address, mask);
   while (set->slots[at].stamp == set->stamp)
      at = (at + 1) & mask;
   set->slots[at] = (struct ps5vk_sampled_slot){.address = address, .stamp = set->stamp};
   set->count++;
   return true;
}

bool
ps5vk_cmd_buffer_sampled_earlier(const struct ps5vk_cmd_buffer *cmd_buffer, uint64_t address)
{
   return cmd_buffer->sampled_overflow ||
          ps5vk_sampled_set_contains(&cmd_buffer->sampled_images, address);
}

void
ps5vk_cmd_buffer_note_draw_samples(struct ps5vk_cmd_buffer *cmd_buffer)
{
   /* A count past the scratch's size marks a draw that sampled more images
    * than it holds (ps5vk_draw.c, ps5vk_sampled_image). */
   if (cmd_buffer->draw_sampled_count > PS5VK_DRAW_SAMPLED_MAX)
      cmd_buffer->sampled_overflow = true;
   const uint32_t count = MIN2(cmd_buffer->draw_sampled_count, PS5VK_DRAW_SAMPLED_MAX);
   for (uint32_t at = 0; at < count; at++) {
      if (!ps5vk_sampled_set_add(&cmd_buffer->sampled_images, cmd_buffer->draw_sampled[at])) {
         /* No memory for the entry: every image counts as sampled, which only
          * costs a drain. */
         cmd_buffer->sampled_overflow = true;
         break;
      }
   }
   cmd_buffer->draw_sampled_count = 0;
}

/* pcsx2-vk (vk-285-120): indexes targets[target_indexed..count) (struct
 * ps5vk_cmd_buffer, target_slots), growing the slots to at least twice count;
 * false when there is no memory for them, with nothing indexed past what was. */
static bool
ps5vk_cmd_buffer_index_targets(struct ps5vk_cmd_buffer *cmd_buffer, uint32_t count)
{
   if (2 * (uint64_t)count > cmd_buffer->target_slot_capacity) {
      uint64_t capacity = MAX2(cmd_buffer->target_slot_capacity, 32u);
      while (2 * (uint64_t)count > capacity)
         capacity *= 2;
      if (capacity > UINT32_C(1) << 30)
         return false;
      uint32_t *const slots = calloc((size_t)capacity, sizeof(*slots));
      if (slots == NULL)
         return false;
      free(cmd_buffer->target_slots);
      cmd_buffer->target_slots = slots;
      cmd_buffer->target_slot_capacity = (uint32_t)capacity;
      cmd_buffer->target_indexed = 0;
   }
   const struct ps5vk_render_target *const targets = cmd_buffer->targets.data;
   const uint32_t mask = cmd_buffer->target_slot_capacity - 1;
   for (uint32_t index = cmd_buffer->target_indexed; index < count; index++) {
      const void *const address = targets[index].address;
      for (uint32_t at = ps5vk_address_slot((uint64_t)(uintptr_t)address, mask);;
           at = (at + 1) & mask) {
         const uint32_t slot = cmd_buffer->target_slots[at];
         if (slot == 0) {
            cmd_buffer->target_slots[at] = index + 1;
            break;
         }
         /* An earlier entry of the address keeps the slot, as a walk from the
          * list's start would find it first. */
         if (targets[slot - 1].address == address)
            break;
      }
   }
   cmd_buffer->target_indexed = count;
   return true;
}

struct ps5vk_render_target *
ps5vk_cmd_buffer_find_target(struct ps5vk_cmd_buffer *cmd_buffer, const void *address)
{
   const uint32_t count =
      (uint32_t)util_dynarray_num_elements(&cmd_buffer->targets, struct ps5vk_render_target);
   struct ps5vk_render_target *const targets = cmd_buffer->targets.data;
   if (count == 0)
      return NULL;
   if (cmd_buffer->target_indexed != count) {
      /* Only a recording that starts over empties the list, and
       * ps5vk_cmd_buffer_clear_state empties the index with it -- anything
       * else that empties the list must do the same. An index that covers
       * more entries than the list holds is rebuilt rather than trusted. */
      if (cmd_buffer->target_indexed > count) {
         memset(cmd_buffer->target_slots, 0,
                (size_t)cmd_buffer->target_slot_capacity * sizeof(*cmd_buffer->target_slots));
         cmd_buffer->target_indexed = 0;
      }
      if (!ps5vk_cmd_buffer_index_targets(cmd_buffer, count)) {
         /* No memory for the index: the walk it stands for. */
         for (uint32_t at = 0; at < count; at++) {
            if (targets[at].address == address)
               return &targets[at];
         }
         return NULL;
      }
   }
   const uint32_t mask = cmd_buffer->target_slot_capacity - 1;
   for (uint32_t at = ps5vk_address_slot((uint64_t)(uintptr_t)address, mask);;
        at = (at + 1) & mask) {
      const uint32_t slot = cmd_buffer->target_slots[at];
      if (slot == 0)
         return NULL;
      if (targets[slot - 1].address == address)
         return &targets[slot - 1];
   }
}

/* A copy is a CPU memcpy here: memory is shared, and the queue performs it at
 * a submission split point so it keeps Vulkan's command order. Recording it
 * is therefore a record of the ranges and where they fall in the words
 * (ps5vk_queue.c). */
VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdCopyMemoryKHR(VkCommandBuffer commandBuffer, const VkCopyDeviceMemoryInfoKHR *pInfo)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   if (vk_command_buffer_has_error(&cmd_buffer->vk))
      return;
   for (uint32_t r = 0; r < pInfo->regionCount; r++) {
      const VkDeviceMemoryCopyKHR *const region = &pInfo->pRegions[r];
      /* The common entry point copies one region as the same size on both
       * sides; the smaller of the two ranges is what a copy may touch. */
      const uint64_t bytes = MIN2(region->srcRange.size, region->dstRange.size);
      /* An unbound buffer has no address, and a copy of no bytes copies
       * nothing. */
      if (region->srcRange.address == 0 || region->dstRange.address == 0 || bytes == 0)
         continue;
      struct ps5vk_memory_copy *const copy =
         util_dynarray_grow(&cmd_buffer->copies, struct ps5vk_memory_copy, 1);
      if (!copy) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY,
                                 "no memory to record a buffer copy");
         return;
      }
      /* after_words is where the copy falls in this command buffer's own
       * words, which is what the queue splits the submission at. */
      *copy = (struct ps5vk_memory_copy){
         .source = region->srcRange.address,
         .destination = region->dstRange.address,
         .bytes = bytes,
         .after_words = (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t),
      };
   }
}

/* Secondary commands use Mesa's owned command queue. Encoding into the primary
 * binds the current subpass attachments, including an unspecified inheritance
 * framebuffer. No GPU INDIRECT_BUFFER is used (the B8 hardware invariant). */
VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdExecuteCommands(VkCommandBuffer commandBuffer, uint32_t commandBufferCount,
                         const VkCommandBuffer *pCommandBuffers)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   if (vk_command_buffer_has_error(&cmd_buffer->vk))
      return;
   if (cmd_buffer->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "vkCmdExecuteCommands is recorded into a primary: a secondary that "
                              "executes another would have to be copied twice");
      return;
   }
   for (uint32_t i = 0; i < commandBufferCount; i++) {
      VK_FROM_HANDLE(ps5vk_cmd_buffer, secondary, pCommandBuffers[i]);
      if (secondary == NULL || secondary->vk.level != VK_COMMAND_BUFFER_LEVEL_SECONDARY) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "vkCmdExecuteCommands executes secondary command buffers");
         return;
      }
      vk_cmd_queue_execute(&secondary->vk.cmd_queue, commandBuffer,
                            cmd_buffer->vk.base.device->command_dispatch_table);
   }
}

/* vkCmdFillBuffer and vkCmdUpdateBuffer are CPU work at the same submission
 * split point a copy uses: memory is shared, so the queue writes where the
 * recording reaches it and Vulkan's command order holds (ps5vk_queue.c). The
 * application's data is snapshotted here, because it may free it as soon as the
 * call returns. */
VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdFillBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset,
                    VkDeviceSize size, uint32_t data)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   VK_FROM_HANDLE(ps5vk_buffer, buffer, dstBuffer);
   if (vk_command_buffer_has_error(&cmd_buffer->vk))
      return;
   /* Valid usage: the range is inside the buffer and four-byte aligned, and
    * VK_WHOLE_SIZE fills the rest of the buffer. */
   assert((dstOffset % 4) == 0 && dstOffset <= buffer->vk.size);
   if (size == VK_WHOLE_SIZE)
      size = buffer->vk.size - dstOffset;
   assert((size % 4) == 0 && size <= buffer->vk.size - dstOffset);
   /* A buffer that is not bound has no address, and filling no bytes fills
    * nothing; valid usage forbids the first. */
   if (buffer->vk.device_address == 0 || size == 0)
      return;
   struct ps5vk_memory_copy *const copy =
      util_dynarray_grow(&cmd_buffer->copies, struct ps5vk_memory_copy, 1);
   if (!copy) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY,
                              "no memory to record a buffer fill");
      return;
   }
   *copy = (struct ps5vk_memory_copy){
      .destination = buffer->vk.device_address + dstOffset,
      .bytes = size,
      .fill = true,
      .fill_value = data,
      .after_words = (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t),
   };
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdUpdateBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset,
                      VkDeviceSize dataSize, const void *pData)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   VK_FROM_HANDLE(ps5vk_buffer, buffer, dstBuffer);
   if (vk_command_buffer_has_error(&cmd_buffer->vk))
      return;
   /* Valid usage: at most 64 KiB, four-byte aligned, inside the buffer. */
   assert((dstOffset % 4) == 0 && (dataSize % 4) == 0 && dataSize <= 65536 &&
          dstOffset + dataSize <= buffer->vk.size);
   if (buffer->vk.device_address == 0 || dataSize == 0)
      return;
   void *const snapshot = malloc((size_t)dataSize);
   if (!snapshot) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY,
                              "no memory to record a buffer update");
      return;
   }
   memcpy(snapshot, pData, (size_t)dataSize);
   struct ps5vk_memory_copy *const copy =
      util_dynarray_grow(&cmd_buffer->copies, struct ps5vk_memory_copy, 1);
   if (!copy) {
      free(snapshot);
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY,
                              "no memory to record a buffer update");
      return;
   }
   *copy = (struct ps5vk_memory_copy){
      .source = (uint64_t)(uintptr_t)snapshot,
      .destination = buffer->vk.device_address + dstOffset,
      .bytes = dataSize,
      .owned_source = snapshot,
      .after_words = (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t),
   };
}

void
ps5vk_debug_push_constants(VkDevice _device, const void **block, uint32_t *bytes,
                           const uint32_t **descriptor)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   /* pcsx2-vk (vk-285-86): what the recorder has encoded so far. */
   if (device != NULL)
      ps5vk_record_sync(device);
   if (block != NULL)
      *block = device != NULL ? device->push_constant_block : NULL;
   if (bytes != NULL)
      *bytes = device != NULL ? device->push_constant_bytes : 0;
   if (descriptor != NULL)
      *descriptor = device != NULL ? device->push_constant_descriptor : NULL;
}

void
ps5vk_debug_push_constant_user_data(VkDevice _device, uint32_t *stage, uint32_t *dword,
                                    uint32_t *low, uint32_t *high)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   /* pcsx2-vk (vk-285-86): what the recorder has encoded so far. */
   if (device != NULL)
      ps5vk_record_sync(device);
   const bool written = device != NULL && device->push_constant_user_data_dword != UINT32_MAX;
   if (stage != NULL)
      *stage = written ? device->push_constant_user_data_stage : 0;
   if (dword != NULL)
      *dword = written ? device->push_constant_user_data_dword : UINT32_MAX;
   if (low != NULL)
      *low = written ? device->push_constant_user_data_low : 0;
   if (high != NULL)
      *high = written ? device->push_constant_user_data_high : 0;
}

uint32_t
ps5vk_debug_draw_vertex_input(VkDevice _device, uint32_t *base_vertex_dword, uint32_t *base_vertex,
                              uint32_t *records, uint32_t capacity)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   /* pcsx2-vk (vk-285-86): what the recorder has encoded so far. */
   if (device != NULL)
      ps5vk_record_sync(device);
   if (base_vertex_dword != NULL)
      *base_vertex_dword = device != NULL ? device->draw_base_vertex_dword : UINT32_MAX;
   if (base_vertex != NULL)
      *base_vertex = device != NULL ? device->draw_base_vertex : 0;
   const uint32_t count = device != NULL ? device->draw_vertex_record_count : 0;
   for (uint32_t i = 0; records != NULL && i < count && i < capacity; i++)
      records[i] = device->draw_vertex_records[i];
   return count;
}

uint32_t
ps5vk_debug_descriptor_tables(VkDevice _device, ps5vk_debug_table *tables, uint32_t capacity)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   /* pcsx2-vk (vk-285-86): what the recorder has encoded so far. */
   if (device != NULL)
      ps5vk_record_sync(device);
   const uint32_t count = device != NULL ? device->descriptor_table_count : 0;
   if (tables == NULL || capacity == 0)
      return count;
   const uint32_t copied = MIN2(count, capacity);
   for (uint32_t at = 0; at < copied; at++)
      tables[at] = device->descriptor_tables[at];
   return count;
}

uint32_t
ps5vk_debug_colour_targets(VkDevice _device, ps5vk_debug_target *targets, uint32_t capacity)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   /* pcsx2-vk (vk-285-86): what the recorder has encoded so far. */
   if (device != NULL)
      ps5vk_record_sync(device);
   const uint32_t count = device != NULL ? device->target_attachment_count : 0;
   if (device == NULL || targets == NULL || capacity == 0)
      return count;
   const uint32_t copied = MIN2(count, capacity);
   for (uint32_t at = 0; at < copied; at++)
      targets[at] = (ps5vk_debug_target){
         .index = at,
         .base_offset = device->target_base_offsets[at],
         .base_value = device->target_base_values[at],
      };
   return count;
}

uint32_t
ps5vk_debug_table_chunks(VkDevice _device, ps5vk_debug_stage *chunks, uint32_t capacity)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   /* pcsx2-vk (vk-285-86): what the recorder has encoded so far. */
   if (device != NULL)
      ps5vk_record_sync(device);
   uint32_t count = 0;
   for (const struct ps5vk_table_chunk *chunk = device ? device->table_chunks : NULL;
        chunk != NULL; chunk = chunk->next_in_device)
      count++;
   if (chunks == NULL || capacity == 0)
      return count;
   uint32_t at = 0;
   for (const struct ps5vk_table_chunk *chunk = device ? device->table_chunks : NULL;
        chunk != NULL && at < capacity; chunk = chunk->next_in_device) {
      chunks[at++] = (ps5vk_debug_stage){
         .address = chunk->mapping.address,
         .bytes = chunk->mapping.bytes,
      };
   }
   return count;
}

uint32_t
ps5vk_debug_gpu_clears(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   if (cmd_buffer != NULL)
      ps5vk_record_sync_cmd(container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk),
                            cmd_buffer);
   return cmd_buffer != NULL ? cmd_buffer->gpu_clears : 0;
}
