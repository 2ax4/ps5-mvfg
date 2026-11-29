#!/usr/bin/env python3
"""patch_driver_gta6inline.py - the game (2026-11-28, HANDOFF item 42): a recorded chain as words to copy INTO THE GAME'S
OWN command buffer.

ps5vk can keep one submission in flight, and each LSFG chain waited ~30 ms behind the game's next frame (item 41).
Instead the module's SetFlip hook copies frame n's chain into the game's DCB of frame n+1, after the game's work: one
chain per game frame, no ps5vk submission, no suspend point. It is copied, not called: a PM4 INDIRECT_BUFFER into the
title's memory faults the GPU (docs/M5_REFERENCE.md, B8 - the command processor fetches called buffers in the system
context), while the words of a submitted DCB are fetched fine and every address they name (tables, images, the
fence, labels) is read and written in the title's context, as ps5vk's own submissions are.

    uint32_t ps5vk_gta6_build_inline(VkCommandBuffer cmd, uint32_t *dst, uint32_t max_words,
                                     const void *wait_address, uint32_t wait_value,
                                     uint32_t *marker, uint32_t marker_value)
writes into dst (CPU memory; the hook copies it):
  1. WAIT_REG_MEM64 until the 64-bit value at wait_address >= wait_value (the in-stream barrier's wait packet, on the
     ME): the module's CPU copy of the game's frame into LSFG's ring has finished;
  2. the command buffer's words as recorded (refused, 0, if it recorded CPU copies or synchronization splits, or
     colour targets - a compute chain has none);
  3. the queue's own end packets: the colour barrier and the completion marker, here `marker` = marker_value.
Returns the word count, or 0 when refused / too big. The register tables are flushed as ps5vk_queue_flush_tables does.
No fence reset: the in-stream barriers' values rise device-wide in record order and these blocks run in record order,
so the fence always holds a smaller value when a block starts (only a value wrap, every 2^32 barriers, breaks one).

Idempotent. Run in WSL:  python3 -I patch_driver_gta6inline.py ~/ps5hb-vk120/driver/ps5vk_queue.c
"""
import os
import sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_queue.c")
text = open(path).read()
TAG = "the game (the chain inline in the game's DCB)"
if TAG in text:
    print(f"{path}: already patched")
    sys.exit(0)
anchor = ("const uint32_t *\n"
          "ps5vk_debug_last_submission(VkDevice _device, uint32_t *dwords)\n")
if text.count(anchor) != 1:
    sys.exit(f"FAIL {path}: anchor matched {text.count(anchor)}x")
code = r'''/* GTA_TAG: frame n's chain is copied into the game's own DCB of frame n+1 by
 * the module's SetFlip hook (patch_driver_gta6inline.py): a wait for the module's copy of the game's frame, the
 * recorded words, and the queue's end packets with the caller's marker. 0 when the recording needs CPU work between
 * steps (copies, splits) or has colour targets, or does not fit. */
uint32_t
ps5vk_gta6_build_inline(VkCommandBuffer commandBuffer, uint32_t *dst, uint32_t max_words,
                        const void *wait_address, uint32_t wait_value, uint32_t *marker,
                        uint32_t marker_value)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   if (cmd_buffer == NULL || dst == NULL || marker == NULL ||
       vk_command_buffer_has_error(&cmd_buffer->vk))
      return 0;
   if (util_dynarray_num_elements(&cmd_buffer->copies, struct ps5vk_memory_copy) != 0 ||
       util_dynarray_num_elements(&cmd_buffer->targets, struct ps5vk_render_target) != 0)
      return 0;
   const uint32_t count = (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t);
   const uint32_t wait_words = wait_address != NULL ? 9u : 0u;
   if ((uint64_t)count + wait_words + PS5VK_STREAM_END_WORDS > max_words)
      return 0;
   /* the register tables the words point at, as ps5vk_queue_flush_tables does at submission */
   if (cmd_buffer->tables_deferred) {
      for (const struct ps5vk_table_chunk *chunk = cmd_buffer->table_chunks; chunk != NULL;
           chunk = chunk->next_in_buffer) {
         if (chunk->used != 0 && chunk->mapping.address != NULL)
            ps5vk_flush_cpu_cache_nofence(chunk->mapping.address, chunk->used);
      }
      _mm_mfence();
   }
   uint32_t *p = dst;
   if (wait_address != NULL) {
      /* the in-stream barrier's WAIT_REG_MEM64 (ps5vk_encode_gpu_barrier), on the ME */
      const uint64_t at = (uint64_t)(uintptr_t)wait_address;
      p[0] = PS5VK_GPU_BARRIER_WAIT_HEADER;
      p[1] = PS5VK_GPU_BARRIER_WAIT_GEQUAL & ~PS5VK_GPU_BARRIER_WAIT_PFP;
      p[2] = (uint32_t)at;
      p[3] = (uint32_t)(at >> 32);
      p[4] = wait_value;
      p[5] = 0;
      p[6] = UINT32_MAX;
      p[7] = UINT32_MAX;
      p[8] = PS5VK_GPU_BARRIER_WAIT_POLL;
      p += 9;
   }
   if (count != 0)
      memcpy(p, util_dynarray_begin(&cmd_buffer->words), (size_t)count * sizeof(uint32_t));
   p += count;
   struct ps5vk_agc_command_buffer command = {
      .bottom = dst,
      .top = dst + max_words,
      .up = p,
      .down = dst + max_words,
      .callback = (uintptr_t)ps5vk_agc_out_of_space,
   };
   const uint32_t *const barrier =
      sceAgcCbReleaseMem(&command, PS5VK_BARRIER_EVENT, PS5VK_BARRIER_CONTROL, 1, 0, NULL, 0, 0,
                         0, 1, 0, 0);
   const uint32_t *const completion =
      sceAgcCbReleaseMem(&command, PS5VK_COMPLETION_EVENT, PS5VK_COMPLETION_CONTROL, 0, 0, marker,
                         1, marker_value, 0, 0, 0, 0);
   if (barrier == NULL || completion == NULL || command.up > command.top)
      return 0;
   return (uint32_t)(command.up - dst);
}

'''.replace("GTA_TAG", TAG)
open(path, "w").write(text.replace(anchor, code + anchor))
print(f"patched {path}: ps5vk_gta6_build_inline")
