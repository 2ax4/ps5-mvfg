/*
 * PS5 Vulkan driver - queue submission.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Milestone 5 Phase B5 (docs/M5_PHASE_B.md). Submission is synchronous, in
 * Mesa's immediate mode (the only sync type has no timeline):
 * 1. wait for the submission's input syncs (semaphores);
 * 2. copy the command buffers' PM4 words into the queue's GPU-visible
 *    submission buffer;
 * 3. end the stream as ps5-opengl ends a frame it does not present: the
 *    colour-buffer barrier, then a completion marker that has a value unique
 *    to this submission written into the buffer's last word (Phase B4);
 * 4. submit with sceAgcDriverSubmitDcb, pass sceAgcSuspendPoint and poll the
 *    marker as the test runner does: flush its cache line, compare, sleep
 *    1 ms, for up to 2 s;
 * 5. signal the output syncs (fences and semaphores).
 * A command buffer's copies (vkCmdCopyBuffer, Phase C2, ps5vk_cmd_buffer.c) are
 * CPU memcpys: memory is shared, so the submission is split at each copy -- the
 * words before it run and complete, the CPU copies, and the words after it run
 * next -- which keeps Vulkan's command order. A draw that samples a target an
 * earlier draw in the same command buffer rendered into splits the submission
 * the same way, with no copy to run: the colour flush such a draw carries is
 * not a wait, so the step boundary and its marker are what let the sample see
 * the render (ps5vk_draw.c, ps5vk_cmd_buffer_split).
 * CPU and GPU share memory, and the colour targets the command buffers render
 * to stay mapped for the application, so their CPU cache lines are evicted
 * before submission, keeping a CPU write from reaching memory after the
 * GPU's, and again once the marker arrives, so the CPU reads what the GPU
 * wrote; the test runner flushes its targets the same way (flush_gpu_data).
 * A submission without command buffers has nothing for the GPU and only
 * signals. A marker that never arrives loses the device.
 *
 * Console runs (docs/M5_PHASE_B.md): a stream of only the barrier and marker
 * completes, so empty command buffers work (pid 107), and the marker arrives
 * after the last draw has rendered (pid 108, b5-order), so a fence signalled
 * here is safe for readback. The suspend point takes ~125 µs whatever the
 * stream holds; heavier work than seen so far may need later polls.
 *
 * Once vkQueueSubmit returns, the GPU no longer reads anything the
 * submission pointed at, so command buffers may reuse their register tables.
 *
 * Presentation (Phase C1, run pid 134): a submission rendering into a
 * swapchain image starts with that image's wait packet, and a present
 * submits the image's flip alone (ps5vk_queue_flip, called from
 * ps5vk_wsi.c).
 */

#include "ps5vk_private.h"

_Static_assert(PS5VK_SPLIT_KIND_COUNT == 14, "ps5vk_queue_profile.split_kinds holds 14 kinds");
#include "ps5vk_debug.h"
#include "ps5vk_detile.h"

#include "vk_format.h"

#include <assert.h>
#include <sched.h>
#include <stdio.h>
#include <unistd.h>
#include <immintrin.h>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
#include <unistd.h>

/* the game bring-up (M3d): the reason a queue step failed, fd-level - Mesa's log does not
 * reach the console klog inside the title, so vk_queue_set_lost's message is invisible. */
static void ps5vk_queue_dbg(const char *what, unsigned value)
{
   int fd = open("/data/gta6-lsfg-agc.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
   if (fd >= 0) {
      (void)!write(fd, what, strlen(what));
      (void)!write(fd, " 0x", 3);
      char hex[9];
      for (int i = 7; i >= 0; i--)
         hex[7 - i] = "0123456789abcdef"[(value >> (i * 4)) & 0xf];
      hex[8] = '\n';
      (void)!write(fd, hex, 9);
      close(fd);
   }
}

#include "util/os_time.h"
#include "util/u_atomic.h"

/* the game bring-up (M3d): every queue-lost site reports itself fd-level (stderr is
 * unreachable inside the title). */
static void ps5vk_lost_dbg(const char *file, int line)
{
   int fd = open("/data/gta6-lsfg-agc.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
   if (fd >= 0) {
      char msg[96];
      int n = snprintf(msg, sizeof(msg), "LOST %s:%d\n", file, line);
      if (n > 0)
         (void)!write(fd, msg, (size_t)n);
      close(fd);
   }
}


/* One 2 MiB GPU-visible buffer per queue; its last word is the marker. */
#define PS5VK_SUBMISSION_BYTES UINT64_C(0x200000)

/* Each swapchain buffer's flip is a stream of its own just ahead of the marker
 * (ps5vk_queue_flip), outside the words a submission's steps are copied into:
 * a present returns before VideoOut shows the flip, so the next submission
 * must not write over a flip stream the command processor may still hold.
 * The AGC helper reserves 64 words for a flip and writes 19 of them. */
#define PS5VK_FLIP_STREAM_WORDS 256u
#define PS5VK_FLIP_STREAMS_WORDS (PS5VK_SWAPCHAIN_IMAGES_MAX * PS5VK_FLIP_STREAM_WORDS)

/* ps5-opengl's colour-buffer barrier (event 45, control 12) and completion
 * marker (event 40, control 0x30c), as the test runner encodes them; each
 * packet is 8 words (golden/b4). */
#define PS5VK_BARRIER_EVENT 45
#define PS5VK_BARRIER_CONTROL 12
#define PS5VK_COMPLETION_EVENT 40
#define PS5VK_COMPLETION_CONTROL 0x30c
#define PS5VK_STREAM_END_WORDS 16

/* The test runner's marker wait: 1 ms sleeps for up to 2 s. */
#define PS5VK_MARKER_POLLS 2000
#define PS5VK_MARKER_POLL_MICROSECONDS 1000
/* pcsx2-vk: in front of it, back-to-back reads and then short sleeps. A step is
 * usually done well inside a millisecond, and every submission step -- a
 * frame's, and one per sample of a target rendered earlier in its command
 * buffer (ps5vk_cmd_buffer_split) -- paid the first sleep whole: PCSX2 splits a
 * frame many times. About 1000 reads (each evicts the marker's line, a few
 * hundred nanoseconds) and 40 sleeps of 50 microseconds cover the first two
 * milliseconds; the 2 s bound after them is unchanged. */
#define PS5VK_MARKER_SPINS 1000
#define PS5VK_MARKER_SHORT_POLLS 40
#define PS5VK_MARKER_SHORT_MICROSECONDS 50
/* pcsx2-vk: the fast poll (ps5vk_private.h, fast_poll) reads the marker for up
 * to 100 ms -- longer than any frame's step, a present's display wait included
 * -- with a short pause and a yield between reads, and then falls back to the
 * sleeps above, whose 2 s bound still applies. */
#define PS5VK_FAST_POLL_NS UINT64_C(100000000)
#define PS5VK_FAST_POLL_PAUSES 32

uint8_t
ps5vk_agc_out_of_space(struct ps5vk_agc_command_buffer *buffer, uint32_t words, void *user_data)
{
   (void)buffer;
   (void)words;
   (void)user_data;
   return 0;
}

/* A target may be registered by several passes or query writes. Between
 * entries in one flush operation no GPU or CPU copy runs, so an identical
 * range needs eviction only once. Keep all records for their other users. */
static bool
ps5vk_target_already_flushed(const struct ps5vk_queue_batch *submit, uint32_t buffer_index,
                              const struct ps5vk_render_target *target)
{
   for (uint32_t i = 0; i <= buffer_index; i++) {
      const struct ps5vk_cmd_buffer *const cmd_buffer =
         container_of(submit->command_buffers[i], struct ps5vk_cmd_buffer, vk);
      util_dynarray_foreach (&cmd_buffer->targets, struct ps5vk_render_target, earlier) {
         if (i == buffer_index && earlier == target)
            return false;
         if (earlier->address == target->address && earlier->bytes == target->bytes)
            return true;
      }
   }
   return false;
}

/* Evicts every distinct target range, before and after each submission step. */
static void
ps5vk_queue_flush_targets(struct ps5vk_queue *queue, const struct ps5vk_queue_batch *submit)
{
   const uint64_t started = queue->profile.enabled ? os_time_get_nano() : 0;
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      const struct ps5vk_cmd_buffer *const cmd_buffer =
         container_of(submit->command_buffers[i], struct ps5vk_cmd_buffer, vk);
      util_dynarray_foreach (&cmd_buffer->targets, struct ps5vk_render_target, target) {
         /* A swapchain image never holds lines the CPU cached. An application
          * cannot map it. VideoOut's buffers are cleared and flushed when they
          * are opened. Every CPU path of the queue evicts what it read or wrote
          * (the copies, the blit, the clear). The flush this loop exists for,
          * host coherence of memory an application maps, has nothing to do
          * here. A 3840x2160 image is 32 MiB, evicted before and after every
          * step: 291 MiB and 4.5 ms of each frame of PCSX2's software renderer
          * on this driver (pcsx2-vk, the queue profile). */
         if (target->video >= 0)
            continue;
         if (ps5vk_target_already_flushed(submit, i, target))
            continue;
         ps5vk_flush_cpu_cache(target->address, target->bytes);
         if (queue->profile.enabled)
            queue->profile.flush_bytes += target->bytes;
      }
   }
   if (queue->profile.enabled)
      queue->profile.flush_ns += os_time_get_nano() - started;
}

/* A step's completion marker arrived, whichever poll saw it: its opt-in
 * profile (the step and its GPU time), then the targets' CPU cache lines, which
 * the GPU wrote under the lines evicted before the submission. */
static VkResult
ps5vk_queue_step_done(struct ps5vk_queue *queue, const struct ps5vk_queue_batch *submit,
                      uint64_t started, bool flush_after)
{
   if (queue->profile.enabled) {
      const uint64_t ns = os_time_get_nano() - started;
      queue->profile.steps++;
      queue->profile.gpu_ns += ns;
      /* pcsx2-vk (vk-285-60): below 4, 8, 12 and 16.7 ms (a vblank), 25,
       * 33.4 (two vblanks), and longer. */
      static const uint64_t limits[PS5VK_STEP_BUCKETS - 1] = {
         UINT64_C(4000000), UINT64_C(8000000), UINT64_C(12000000), UINT64_C(16700000),
         UINT64_C(25000000), UINT64_C(33400000)};
      unsigned bucket = 0;
      while (bucket < PS5VK_STEP_BUCKETS - 1 && ns >= limits[bucket])
         bucket++;
      queue->profile.step_buckets[bucket]++;
   }
   /* pcsx2-vk: a lazy queue evicts after a step only when the CPU runs work at
    * the split behind it or the submission ends there (ps5vk_private.h,
    * lazy_target_flush); flush_after says which. */
   if (flush_after)
      ps5vk_queue_flush_targets(queue, submit);
   return VK_SUCCESS;
}

/* pcsx2-vk: when PS5VK_HANG_DUMP names a path prefix, a completion marker that
 * never arrives leaves what the GPU was given for offline decoding, before the
 * device is marked lost: <prefix>.txt says which step of the submission hung,
 * and <prefix>.bin holds sections of {u32 kind, u32 index, u64 address,
 * u64 bytes, then the bytes for kinds 1 and 2}: kind 1 is the hung step's words,
 * kind 2 a register-table chunk of the submission's command buffers (the tables
 * those words point at), kind 3 a graphics pipeline's stage workspace (address
 * and size only, to map shader addresses back to pipelines). PCSX2's HW
 * renderer bring-up hung the console's GPU with no refusal (vk-285-13), and
 * the system restarts soon after such a hang, so this is written first. */
/* pcsx2-vk (vk-285-113): the hung step's words in the note itself, so a report
 * shows what the GPU was given without the .bin (which the reports do not
 * carry). The packets are split the way tools/pm4_decode.py splits them: a
 * type 2 packet is one word, the others are COUNT + 2 words, and only type 3
 * has an opcode, in bits 8..15 (0x27 and 0x2d are the draws, 0x9f, 0x63 and
 * 0x64 the register-table loads, 0x3c a wait on memory, 0x49 a release). A step
 * of ~1450 words is about thirty draws; one of ~92 is a draw and its barrier. */
#define PS5VK_HANG_NOTE_WORDS 2048

static void
ps5vk_hang_note_step(FILE *txt, const uint32_t *words, uint32_t word_count)
{
   uint32_t histogram[256] = {0};
   uint32_t type0 = 0, type2 = 0, packets = 0, at = 0;
   bool stopped = false;
   while (at < word_count) {
      const uint32_t header = words[at];
      const uint32_t type = header >> 30;
      const uint32_t size = type == 2 ? 1 : ((header >> 16) & 0x3FFF) + 2;
      if (type == 1 || size > word_count - at) {
         stopped = true;
         break;
      }
      if (type == 3)
         histogram[(header >> 8) & 0xFF]++;
      else if (type == 0)
         type0++;
      else
         type2++;
      packets++;
      at += size;
   }
   fprintf(txt, "pm4 of the hung step: %u packets (%u type 0, %u type 2), opcodes:", packets, type0,
           type2);
   for (uint32_t op = 0; op < 256; op++) {
      if (histogram[op] != 0)
         fprintf(txt, " 0x%02x x%u", op, histogram[op]);
   }
   if (stopped)
      fprintf(txt, "; the split stopped at word %u (header 0x%08x)", at, words[at]);
   fprintf(txt, "\n");
   const uint32_t shown = MIN2(word_count, PS5VK_HANG_NOTE_WORDS);
   fprintf(txt, "words of the hung step (%u of %u):", shown, word_count);
   for (uint32_t i = 0; i < shown; i++)
      fprintf(txt, "%s %08x", (i & 7) == 0 ? "\n" : "", words[i]);
   fprintf(txt, "\n");
}

static void
ps5vk_queue_dump_hang(struct ps5vk_queue *queue, const struct ps5vk_queue_batch *submit,
                      const uint32_t *words, uint32_t word_count, uint32_t value)
{
   const char *prefix = getenv("PS5VK_HANG_DUMP");
   /* the game bring-up (M3d): the title's environ cannot be extended, so the dump is
    * always on in this build with a fixed prefix. */
   if (prefix == NULL || prefix[0] == '\0')
      prefix = "/data/gta6-hang";
   /* pcsx2-vk (vk-285-113): the true index of the hung step, which step_count
    * (capped at PS5VK_MAX_SUBMISSION_STEPS) cannot give. */
   const uint32_t hung_step = queue->step_total > 0 ? queue->step_total - 1 : 0;
   struct ps5vk_device *const device = container_of(queue->vk.base.device, struct ps5vk_device, vk);
   char path[512];
   snprintf(path, sizeof(path), "%s.bin", prefix);
   FILE *const bin = fopen(path, "wb");
   uint32_t chunks = 0;
   uint64_t chunk_bytes = 0;
   uint32_t stages = 0;
   if (bin != NULL) {
      struct {
         uint32_t kind;
         uint32_t index;
         uint64_t address;
         uint64_t bytes;
      } header = {1u, hung_step, (uint64_t)(uintptr_t)words, (uint64_t)word_count * sizeof(uint32_t)};
      fwrite(&header, sizeof(header), 1, bin);
      fwrite(words, sizeof(uint32_t), word_count, bin);
      for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
         const struct ps5vk_cmd_buffer *const cmd_buffer =
            container_of(submit->command_buffers[i], struct ps5vk_cmd_buffer, vk);
         for (const struct ps5vk_table_chunk *chunk = cmd_buffer->table_chunks; chunk != NULL;
              chunk = chunk->next_in_buffer) {
            if (chunk->mapping.address == NULL || chunk_bytes > (UINT64_C(96) << 20))
               continue;
            header = (__typeof__(header)){2u, i, (uint64_t)(uintptr_t)chunk->mapping.address,
                                          (uint64_t)chunk->mapping.bytes};
            ps5vk_flush_cpu_cache(chunk->mapping.address, chunk->mapping.bytes);
            fwrite(&header, sizeof(header), 1, bin);
            fwrite(chunk->mapping.address, 1, chunk->mapping.bytes, bin);
            chunks++;
            chunk_bytes += chunk->mapping.bytes;
         }
      }
      uint32_t index = 0;
      for (const struct ps5vk_pipeline *pipeline = device->stages; pipeline != NULL;
           pipeline = pipeline->next_stage, index++) {
         const struct ps5vk_direct_mapping *const mapping = &pipeline->shaders.stage;
         if (mapping->address == NULL)
            continue;
         header = (__typeof__(header)){3u, index, (uint64_t)(uintptr_t)mapping->address,
                                       (uint64_t)mapping->bytes};
         fwrite(&header, sizeof(header), 1, bin);
         stages++;
      }
      fflush(bin);
      fsync(fileno(bin));
      fclose(bin);
   }
   snprintf(path, sizeof(path), "%s.txt", prefix);
   /* pcsx2-vk (vk-285-113): the note of an earlier hang stays as <prefix>.1.txt
    * instead of being overwritten, so a report carries the last two. The .bin
    * (up to ~100 MB) is not kept twice. */
   {
      char older[520];
      snprintf(older, sizeof(older), "%s.1.txt", prefix);
      (void)rename(path, older);
   }
   FILE *const txt = fopen(path, "w");
   if (txt != NULL) {
      if (device->breadcrumbs.address != NULL) {
         ps5vk_flush_cpu_cache(device->breadcrumbs.address, 64);
         fprintf(txt, "breadcrumb: draw serial %u completed last (recorded up to %u)%s\n",
                 *(volatile const uint32_t *)device->breadcrumbs.address, device->breadcrumb_serial,
                 device->breadcrumbs_on ? "" : " -- breadcrumbs off (vk_nocrumbs)");
      }
      if (device->gpu_fence.address != NULL) {
         ps5vk_flush_cpu_cache(device->gpu_fence.address, 64);
         fprintf(txt, "in-stream barrier fence: %u (barriers recorded up to %u; barrier %s, %u rescues)\n",
                 *(volatile const uint32_t *)device->gpu_fence.address, device->gpu_fence_value,
                 device->gpu_wait ? "on" : "off", queue->gpu_fence_rescues);
      }
      fprintf(txt,
              "completion marker 0x%08x not written within 2 s\n"
              "hung step: index %u of this submission (the ones before it completed), %u words at %p\n"
              "command buffers: %u, table chunks dumped: %u (%llu bytes), pipeline stages: %u\n",
              value, hung_step, word_count, (const void *)words, submit->command_buffer_count,
              chunks, (unsigned long long)chunk_bytes, stages);
      fprintf(txt,
              "submission: %u command buffers, %u splits, %u words before the end packets; %u steps "
              "run, the hung one the last (the list below keeps the first %u); %u size refusals so "
              "far\n",
              queue->submission_command_buffers, queue->submission_splits, queue->submission_words,
              queue->step_total, PS5VK_MAX_SUBMISSION_STEPS, queue->size_refusals);
      for (uint32_t step = 0; step < queue->step_count; step++)
         fprintf(txt, "step %u: %u words at %p\n", step, queue->steps[step].words,
                 (const void *)queue->steps[step].stream);
      const uint32_t recent = MIN2(queue->step_total, PS5VK_RECENT_STEPS);
      fprintf(txt, "latest steps (index:words, oldest first):");
      for (uint32_t i = 0; i < recent; i++) {
         const uint32_t index = queue->step_total - recent + i;
         fprintf(txt, " %u:%u", index, queue->recent_words[index % PS5VK_RECENT_STEPS]);
      }
      fprintf(txt, "\n");
      ps5vk_hang_note_step(txt, words, word_count);
      fflush(txt);
      fsync(fileno(txt));
      fclose(txt);
   }
   fprintf(stderr,
           "[ps5vk] GPU hang: completion marker 0x%08x, step %u of %u (%u words); submission of "
           "%u command buffers, %u splits, %u words; dump %s.bin/.txt\n",
           value, hung_step, queue->step_total, word_count, queue->submission_command_buffers,
           queue->submission_splits, queue->submission_words, prefix);
   fflush(stderr);
}

/* One split of a submission and the stream offset its step ends at: the words
 * before that offset are submitted and waited for before the CPU copies, and
 * the words after it are submitted afterwards (ps5vk_queue_run). The copies a
 * command buffer recorded at one position share an offset, and they run in
 * record order; a record with no copy is a synchronization split, which the
 * wait alone does the work of (ps5vk_cmd_buffer_split). */
struct ps5vk_copy_split {
   uint32_t offset;
   const struct ps5vk_memory_copy *copy;
};

/* One source texel decoded to the RGBA8 bytes a UNORM destination takes: what
 * the sampler's fetch would return (Vulkan's fill-in rule for the channels a
 * format does not have, which V0-formats measured) converted to eight-bit
 * UNORM. An sRGB format's value is linearised, a SNORM one mapped from its
 * signed range, a float one clamped; every format is one ps5vk_image.c's table
 * reports a descriptor word for, and the recording refuses the rest by name
 * before a blit is ever recorded. */
static float
ps5vk_half_to_float(uint16_t half)
{
   const uint32_t sign = (uint32_t)(half >> 15) << 31;
   const uint32_t exponent = (half >> 10) & 0x1fu;
   const uint32_t mantissa = half & 0x3ffu;
   uint32_t bits;
   if (exponent == 0)
      bits = sign; /* A subnormal half is far below an eight-bit level. */
   else if (exponent == 31)
      bits = sign | 0x7f800000u; /* An infinity or a NaN clamps either way. */
   else
      bits = sign | ((exponent - 15u + 127u) << 23) | (mantissa << 13);
   float value;
   memcpy(&value, &bits, sizeof(value));
   return value;
}

static uint8_t
ps5vk_unorm8(float value)
{
   return (uint8_t)CLAMP((int32_t)floorf(CLAMP(value, 0.0f, 1.0f) * 255.0f + 0.5f), 0, 255);
}

/* The little-endian word a packed texel's bytes hold. */
static uint32_t
ps5vk_packed_word(const uint8_t *texel, unsigned bytes)
{
   uint32_t word = 0;
   for (unsigned byte = 0; byte < bytes; byte++)
      word |= (uint32_t)texel[byte] << (8u * byte);
   return word;
}

/* An 11- or 10-bit float channel: five exponent bits over mantissa_bits, with
 * the implicit one, which is the specification's rule (V0-formats). */
static float
ps5vk_float_channel_to_float(uint32_t raw, unsigned mantissa_bits)
{
   const uint32_t exponent = raw >> mantissa_bits;
   const uint32_t mantissa = raw & ((1u << mantissa_bits) - 1u);
   if (exponent == 0)
      return 0.0f;
   return (1.0f + (float)mantissa / (float)(1u << mantissa_bits)) *
          ldexpf(1.0f, (int)exponent - 15);
}

static float
ps5vk_sfloat32(const uint8_t *bytes)
{
   float value;
   memcpy(&value, bytes, sizeof(value));
   return value;
}

/* One integer component as eight-bit UNORM: an unsigned value scaled by the
 * range its width has (0x40 of a byte stays 0x40, 0x4000 of a short and
 * 0x40000000 of a word become 0x40 too), and a signed one through the same
 * scale after its negative half is clamped to zero, which is the rule the
 * console's own SNORM and sRGB blits follow for a value below zero. */
static uint8_t
ps5vk_integer8(uint32_t raw, unsigned bits, bool is_signed)
{
   if (is_signed) {
      const int32_t value = (int32_t)(raw << (32u - bits)) >> (32u - bits);
      if (value <= 0)
         return 0;
      return ps5vk_unorm8((float)value / (float)((UINT32_C(1) << (bits - 1u)) - 1u));
   }
   const uint32_t max = bits == 32 ? UINT32_MAX : (UINT32_C(1) << bits) - 1u;
   return ps5vk_unorm8((float)raw / (float)max);
}

/* An integer family's texel: channels components of bits bits, little endian,
 * red first. A channel the format does not have reads zero and alpha reads
 * opaque, which is Vulkan's fill rule for a fetch and the rule the console's
 * vertex probe measured (docs/HARDWARE_FINDINGS.md). */
static bool
ps5vk_integer_to_rgba8(const uint8_t *texel, unsigned bits, unsigned channels, bool is_signed,
                       uint8_t rgba[4])
{
   const unsigned bytes = bits / 8u;
   rgba[0] = rgba[1] = rgba[2] = 0;
   rgba[3] = 255;
   for (unsigned channel = 0; channel < channels; channel++) {
      uint32_t raw = 0;
      memcpy(&raw, texel + channel * bytes, bytes);
      rgba[channel] = ps5vk_integer8(raw, bits, is_signed);
   }
   return true;
}

bool
ps5vk_texel_to_rgba8(VkFormat format, const uint8_t *texel, uint8_t rgba[4])
{
   switch (format) {
   case VK_FORMAT_R8G8B8A8_UNORM:
      memcpy(rgba, texel, 4);
      return true;
   case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
      rgba[0] = texel[3];
      rgba[1] = texel[2];
      rgba[2] = texel[1];
      rgba[3] = texel[0];
      return true;
   case VK_FORMAT_R8G8B8A8_SRGB:
   case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
   case VK_FORMAT_B8G8R8A8_SRGB: {
      /* The byte-reversed B8G8R8A8 form holds its channels R last; the packed
       * A8B8G8R8 form's image memory is the R, G, B, A order its twin has
       * (ps5vk_format.storage_reversed), so it decodes like the identity row. */
      const bool blue_first = format == VK_FORMAT_B8G8R8A8_SRGB;
      for (unsigned channel = 0; channel < 3; channel++) {
         const uint8_t stored = texel[blue_first ? 2u - channel : channel];
         const float value = (float)stored / 255.0f;
         const float linear =
            value <= 0.04045f ? value / 12.92f : powf((value + 0.055f) / 1.055f, 2.4f);
         rgba[channel] = ps5vk_unorm8(linear);
      }
      rgba[3] = texel[3];
      return true;
   }
   case VK_FORMAT_R8G8B8A8_SNORM:
   case VK_FORMAT_A8B8G8R8_SNORM_PACK32: {
      const bool packed = format == VK_FORMAT_A8B8G8R8_SNORM_PACK32;
      /* An SNORM texel's value is its signed byte over 127, and the UNORM
       * destination clamps the negative half to zero -- which is what the
       * console's own fetch showed: a 0x20 byte (0.252) lands at 0x40. */
      for (unsigned channel = 0; channel < 3; channel++) {
         const int8_t stored = (int8_t)texel[packed ? 3u - channel : channel];
         rgba[channel] = ps5vk_unorm8((float)stored / 127.0f);
      }
      rgba[3] = packed ? ps5vk_unorm8((float)(int8_t)texel[0] / 127.0f) : 255;
      return true;
   }
   case VK_FORMAT_R8_UNORM:
      rgba[0] = texel[0];
      rgba[1] = 0;
      rgba[2] = 0;
      rgba[3] = 255;
      return true;
   case VK_FORMAT_R8G8_UNORM:
      rgba[0] = texel[0];
      rgba[1] = texel[1];
      rgba[2] = 0;
      rgba[3] = 255;
      return true;
   case VK_FORMAT_R16_UNORM:
   case VK_FORMAT_R16G16_UNORM: {
      const uint16_t *const values = (const uint16_t *)texel;
      const unsigned channels = format == VK_FORMAT_R16G16_UNORM ? 2u : 1u;
      for (unsigned channel = 0; channel < 4; channel++)
         rgba[channel] = channel < channels ? (uint8_t)(values[channel] / 257u)
                                            : (channel == 3 ? 255 : 0);
      return true;
   }
   case VK_FORMAT_R16G16B16A16_UNORM: {
      const uint16_t *const values = (const uint16_t *)texel;
      for (unsigned channel = 0; channel < 4; channel++)
         rgba[channel] = (uint8_t)(values[channel] / 257u);
      return true;
   }
   case VK_FORMAT_R16_SFLOAT:
   case VK_FORMAT_R16G16_SFLOAT: {
      const uint16_t *const values = (const uint16_t *)texel;
      const unsigned channels = format == VK_FORMAT_R16G16_SFLOAT ? 2u : 1u;
      for (unsigned channel = 0; channel < 4; channel++)
         rgba[channel] = channel < channels ? ps5vk_unorm8(ps5vk_half_to_float(values[channel]))
                                            : (channel == 3 ? 255 : 0);
      return true;
   }
   case VK_FORMAT_R16G16B16A16_SFLOAT: {
      const uint16_t *const values = (const uint16_t *)texel;
      for (unsigned channel = 0; channel < 4; channel++)
         rgba[channel] = ps5vk_unorm8(ps5vk_half_to_float(values[channel]));
      return true;
   }
   case VK_FORMAT_R32_SFLOAT:
   case VK_FORMAT_R32G32_SFLOAT: {
      const unsigned channels = format == VK_FORMAT_R32G32_SFLOAT ? 2u : 1u;
      for (unsigned channel = 0; channel < 4; channel++)
         rgba[channel] = channel < channels ? ps5vk_unorm8(ps5vk_sfloat32(texel + channel * 4u))
                                            : (channel == 3 ? 255 : 0);
      return true;
   }
   /* V0-formats' packed families: components that are not byte-aligned, so the
    * decode is per format rather than a copy. The rules are the specification's
    * and the sampler probe's console frames are what they are read against
    * (run_vulkan_format_sample_frames); tools/packed-format-check.py decodes the
    * same texels on the PC, and the blit case's readback is the colour both
    * name (run_vulkan_blit_format_frames). */
   case VK_FORMAT_R5G6B5_UNORM_PACK16: {
      const uint32_t word = ps5vk_packed_word(texel, 2);
      rgba[0] = ps5vk_unorm8((float)((word >> 11) & 0x1fu) / 31.0f);
      rgba[1] = ps5vk_unorm8((float)((word >> 5) & 0x3fu) / 63.0f);
      rgba[2] = ps5vk_unorm8((float)(word & 0x1fu) / 31.0f);
      rgba[3] = 255;
      return true;
   }
   case VK_FORMAT_A1R5G5B5_UNORM_PACK16: {
      const uint32_t word = ps5vk_packed_word(texel, 2);
      rgba[0] = ps5vk_unorm8((float)((word >> 10) & 0x1fu) / 31.0f);
      rgba[1] = ps5vk_unorm8((float)((word >> 5) & 0x1fu) / 31.0f);
      rgba[2] = ps5vk_unorm8((float)(word & 0x1fu) / 31.0f);
      rgba[3] = (word & 0x8000u) != 0 ? 255 : 0;
      return true;
   }
   case VK_FORMAT_B4G4R4A4_UNORM_PACK16: {
      const uint32_t word = ps5vk_packed_word(texel, 2);
      rgba[0] = ps5vk_unorm8((float)((word >> 4) & 0xfu) / 15.0f);
      rgba[1] = ps5vk_unorm8((float)((word >> 8) & 0xfu) / 15.0f);
      rgba[2] = ps5vk_unorm8((float)((word >> 12) & 0xfu) / 15.0f);
      rgba[3] = ps5vk_unorm8((float)(word & 0xfu) / 15.0f);
      return true;
   }
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32: {
      const uint32_t word = ps5vk_packed_word(texel, 4);
      rgba[0] = ps5vk_unorm8((float)(word & 0x3ffu) / 1023.0f);
      rgba[1] = ps5vk_unorm8((float)((word >> 10) & 0x3ffu) / 1023.0f);
      rgba[2] = ps5vk_unorm8((float)((word >> 20) & 0x3ffu) / 1023.0f);
      rgba[3] = ps5vk_unorm8((float)((word >> 30) & 0x3u) / 3.0f);
      return true;
   }
   case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: {
      const uint32_t word = ps5vk_packed_word(texel, 4);
      const float scale = ldexpf(1.0f, (int)((word >> 27) & 0x1fu) - 15) / 512.0f;
      rgba[0] = ps5vk_unorm8((float)(word & 0x1ffu) * scale);
      rgba[1] = ps5vk_unorm8((float)((word >> 9) & 0x1ffu) * scale);
      rgba[2] = ps5vk_unorm8((float)((word >> 18) & 0x1ffu) * scale);
      rgba[3] = 255;
      return true;
   }
   case VK_FORMAT_B10G11R11_UFLOAT_PACK32: {
      const uint32_t word = ps5vk_packed_word(texel, 4);
      rgba[0] = ps5vk_unorm8(ps5vk_float_channel_to_float(word & 0x7ffu, 6));
      rgba[1] = ps5vk_unorm8(ps5vk_float_channel_to_float((word >> 11) & 0x7ffu, 6));
      rgba[2] = ps5vk_unorm8(ps5vk_float_channel_to_float((word >> 22) & 0x3ffu, 5));
      rgba[3] = 255;
      return true;
   }
   case VK_FORMAT_R32G32B32A32_SFLOAT:
      for (unsigned channel = 0; channel < 4; channel++)
         rgba[channel] = ps5vk_unorm8(ps5vk_sfloat32(texel + channel * 4u));
      return true;
   /* The integer families the audit lists for BLIT_SRC: the same rule the
    * sampled integer probes read, scaled to the eight-bit destination. */
   case VK_FORMAT_R8_UINT:
      return ps5vk_integer_to_rgba8(texel, 8, 1, false, rgba);
   case VK_FORMAT_R8_SINT:
      return ps5vk_integer_to_rgba8(texel, 8, 1, true, rgba);
   case VK_FORMAT_R8G8_UINT:
      return ps5vk_integer_to_rgba8(texel, 8, 2, false, rgba);
   case VK_FORMAT_R8G8_SINT:
      return ps5vk_integer_to_rgba8(texel, 8, 2, true, rgba);
   case VK_FORMAT_R8G8B8A8_UINT:
      return ps5vk_integer_to_rgba8(texel, 8, 4, false, rgba);
   case VK_FORMAT_R8G8B8A8_SINT:
      return ps5vk_integer_to_rgba8(texel, 8, 4, true, rgba);
   case VK_FORMAT_A8B8G8R8_UINT_PACK32:
      return ps5vk_integer_to_rgba8(texel, 8, 4, false, rgba);
   case VK_FORMAT_A8B8G8R8_SINT_PACK32:
      return ps5vk_integer_to_rgba8(texel, 8, 4, true, rgba);
   case VK_FORMAT_R16_UINT:
      return ps5vk_integer_to_rgba8(texel, 16, 1, false, rgba);
   case VK_FORMAT_R16_SINT:
      return ps5vk_integer_to_rgba8(texel, 16, 1, true, rgba);
   case VK_FORMAT_R16G16_UINT:
      return ps5vk_integer_to_rgba8(texel, 16, 2, false, rgba);
   case VK_FORMAT_R16G16_SINT:
      return ps5vk_integer_to_rgba8(texel, 16, 2, true, rgba);
   case VK_FORMAT_R16G16B16A16_UINT:
      return ps5vk_integer_to_rgba8(texel, 16, 4, false, rgba);
   case VK_FORMAT_R16G16B16A16_SINT:
      return ps5vk_integer_to_rgba8(texel, 16, 4, true, rgba);
   case VK_FORMAT_R32_UINT:
      return ps5vk_integer_to_rgba8(texel, 32, 1, false, rgba);
   case VK_FORMAT_R32_SINT:
      return ps5vk_integer_to_rgba8(texel, 32, 1, true, rgba);
   case VK_FORMAT_R32G32_UINT:
      return ps5vk_integer_to_rgba8(texel, 32, 2, false, rgba);
   case VK_FORMAT_R32G32_SINT:
      return ps5vk_integer_to_rgba8(texel, 32, 2, true, rgba);
   case VK_FORMAT_R32G32B32A32_UINT:
      return ps5vk_integer_to_rgba8(texel, 32, 4, false, rgba);
   case VK_FORMAT_R32G32B32A32_SINT:
      return ps5vk_integer_to_rgba8(texel, 32, 4, true, rgba);
   case VK_FORMAT_A2B10G10R10_UINT_PACK32: {
      uint32_t word = 0;
      memcpy(&word, texel, sizeof(word));
      rgba[0] = ps5vk_integer8(word & 0x3ffu, 10, false);
      rgba[1] = ps5vk_integer8((word >> 10) & 0x3ffu, 10, false);
      rgba[2] = ps5vk_integer8((word >> 20) & 0x3ffu, 10, false);
      rgba[3] = ps5vk_integer8(word >> 30, 2, false);
      return true;
   }
   /* The one- and two-channel signed-normalised forms, and the byte order
    * VideoOut scans out: B first, so red is the third byte. */
   case VK_FORMAT_R8_SNORM:
      rgba[0] = ps5vk_unorm8((float)(int8_t)texel[0] / 127.0f);
      rgba[1] = rgba[2] = 0;
      rgba[3] = 255;
      return true;
   case VK_FORMAT_R8G8_SNORM:
      rgba[0] = ps5vk_unorm8((float)(int8_t)texel[0] / 127.0f);
      rgba[1] = ps5vk_unorm8((float)(int8_t)texel[1] / 127.0f);
      rgba[2] = 0;
      rgba[3] = 255;
      return true;
   case VK_FORMAT_B8G8R8A8_UNORM:
      rgba[0] = texel[2];
      rgba[1] = texel[1];
      rgba[2] = texel[0];
      rgba[3] = texel[3];
      return true;
   default:
      return false;
   }
}

/* One image clear, written on the CPU at the split point that recorded it: the
 * encoded texel over every texel of the region, through the destination side's
 * own map (the padded rows of a linear image, the measured tile map of a colour
 * attachment). The touched bytes are flushed once, over the range they span,
 * because the GPU reads what this wrote. */
void
ps5vk_clear_execute(const struct ps5vk_memory_copy *copy)
{
   const uint32_t texel_bytes = copy->destination_texel_bytes;
   /* A four-sample destination clears every sample: its texel is four samples in
    * four planes, each one a copy of the clear colour's four bytes (Phase C8). */
   const uint32_t samples = copy->destination_side.samples == 4 ? 4u : 1u;
   const uint32_t sample_bytes = texel_bytes / samples;
   uint64_t low = UINT64_MAX;
   uint64_t high = 0;
   for (uint32_t row = 0; row < copy->height; row++) {
      for (uint32_t column = 0; column < copy->width; column++) {
         for (uint32_t sample = 0; sample < samples; sample++) {
            const uint64_t at = ps5vk_image_copy_address(
               &copy->destination_side, (int32_t)(copy->destination_x + column),
               (int32_t)(copy->destination_y + row), sample_bytes, sample);
            memcpy((void *)(uintptr_t)at, copy->clear_texel, sample_bytes);
            low = MIN2(low, at);
            high = MAX2(high, at + sample_bytes);
         }
      }
   }
   if (low < high)
      ps5vk_flush_cpu_cache((const void *)(uintptr_t)low, (size_t)(high - low));
}

/* One resolve region: each destination texel takes the average of the four
 * sample words of its source texel. A four-sample texel's four samples are four
 * four-byte words in four 0x4000-byte planes, each at the texel's own swizzled
 * position (ps5vk_image.c, ps5vk_image_copy_address), which is what the console
 * measured; averaging is commutative, so which plane is which sample does not
 * matter here, only that the four are the four of that texel. */
static void
ps5vk_resolve_execute(const struct ps5vk_memory_copy *copy)
{
   const uint32_t sample_bytes = copy->source_texel_bytes / 4u;
   uint64_t source_low = UINT64_MAX;
   uint64_t source_high = 0;
   uint64_t destination_low = UINT64_MAX;
   uint64_t destination_high = 0;
   for (uint32_t row = 0; row < copy->height; row++) {
      for (uint32_t column = 0; column < copy->width; column++) {
         uint8_t resolved[4] = {0, 0, 0, 0};
         for (uint32_t byte = 0; byte < copy->destination_texel_bytes; byte++) {
            uint32_t total = 0;
            for (uint32_t sample = 0; sample < 4; sample++) {
               const uint64_t source_at =
                  ps5vk_image_copy_address(&copy->source_side, (int32_t)column, (int32_t)row,
                                           sample_bytes, sample);
               uint8_t value = 0;
               memcpy(&value, (const void *)(uintptr_t)(source_at + byte), sizeof(value));
               total += value;
               source_low = MIN2(source_low, source_at);
               source_high = MAX2(source_high, source_at + sample_bytes);
            }
            resolved[byte] = (uint8_t)((total + 2u) / 4u);
         }
         const uint64_t destination_at = ps5vk_image_copy_address(
            &copy->destination_side, (int32_t)(copy->destination_x + column),
            (int32_t)(copy->destination_y + row), copy->destination_texel_bytes, 0);
         memcpy((void *)(uintptr_t)destination_at, resolved, copy->destination_texel_bytes);
         destination_low = MIN2(destination_low, destination_at);
         destination_high = MAX2(destination_high, destination_at + copy->destination_texel_bytes);
      }
   }
   if (source_low < source_high)
      ps5vk_flush_cpu_cache((const void *)(uintptr_t)source_low, (size_t)(source_high - source_low));
   if (destination_low < destination_high)
      ps5vk_flush_cpu_cache((const void *)(uintptr_t)destination_low,
                            (size_t)(destination_high - destination_low));
}

/* One scaled blit region, resampled on the CPU at the split point that recorded
 * it: the destination's texels take the source texels their sample points name,
 * nearest or bilinear. Vulkan maps a destination texel's centre onto the source
 * rectangle's edges -- so a 2x upscale lands each source texel's centre on a
 * 2x2 block exactly -- and a sample outside the rectangle clamps to its edge,
 * which is the clamp-to-edge sampling the driver's descriptors use.
 *
 * The blend is on the texel bytes, which the recording has already restricted
 * to four-byte texels (and R8G8B8A8_UNORM for the filtered case,
 * ps5vk_image.c). The touched ranges are flushed around the write: the GPU
 * wrote the source and reads the destination. */
void
ps5vk_blit_execute(const struct ps5vk_memory_copy *copy)
{
   const uint32_t source_texel_bytes = copy->source_texel_bytes;
   const uint32_t destination_texel_bytes = copy->destination_texel_bytes;
   const float left = (float)copy->source_x;
   const float top = (float)copy->source_y;
   const float right = left + copy->source_step_x * (float)copy->width;
   const float bottom = top + copy->source_step_y * (float)copy->height;
   /* The source rectangle's texel bounds, for the clamp. A mirrored step makes
    * the right and bottom below the left and top, so both ends sort. */
   const int32_t low_x = (int32_t)floorf(MIN2(left, right));
   const int32_t low_y = (int32_t)floorf(MIN2(top, bottom));
   const int32_t high_x = (int32_t)ceilf(MAX2(left, right)) - 1;
   const int32_t high_y = (int32_t)ceilf(MAX2(top, bottom)) - 1;
   uint64_t source_low = UINT64_MAX;
   uint64_t source_high = 0;
   uint64_t destination_low = UINT64_MAX;
   uint64_t destination_high = 0;

   for (uint32_t row = 0; row < copy->height; row++) {
      const float sample_y = top + ((float)row + 0.5f) * copy->source_step_y - 0.5f;
      for (uint32_t column = 0; column < copy->width; column++) {
         const float sample_x = left + ((float)column + 0.5f) * copy->source_step_x - 0.5f;
         uint8_t texel[16] = {0};
         uint8_t rgba[4] = {0, 0, 0, 0};
         if (!copy->linear) {
            const int32_t x = CLAMP((int32_t)floorf(sample_x + 0.5f), low_x, high_x);
            const int32_t y = CLAMP((int32_t)floorf(sample_y + 0.5f), low_y, high_y);
            const uint64_t at =
               ps5vk_image_copy_address(&copy->source_side, x, y, source_texel_bytes, 0);
            memcpy(texel, (const uint8_t *)(uintptr_t)at, source_texel_bytes);
            source_low = MIN2(source_low, at);
            source_high = MAX2(source_high, at + source_texel_bytes);
            /* The sampler's fetch, converted to the destination's four bytes:
             * the same format copies its words, and any other decode the
             * recording has already accepted (ps5vk_texel_to_rgba8). */
            if (!ps5vk_texel_to_rgba8(copy->source_format, texel, rgba))
               return;
         } else {
            /* Four texels around the sample point, each weighted by how close
             * the point is to it. A sample outside the rectangle clamps, so a
             * clamped pair is the same texel twice and the weights still add up
             * to one. */
            const float x0 = floorf(sample_x);
            const float y0 = floorf(sample_y);
            const float fx = sample_x - x0;
            const float fy = sample_y - y0;
            const int32_t ix0 = CLAMP((int32_t)x0, low_x, high_x);
            const int32_t iy0 = CLAMP((int32_t)y0, low_y, high_y);
            const int32_t ix1 = CLAMP((int32_t)x0 + 1, low_x, high_x);
            const int32_t iy1 = CLAMP((int32_t)y0 + 1, low_y, high_y);
            const uint64_t at[4] = {
               ps5vk_image_copy_address(&copy->source_side, ix0, iy0, source_texel_bytes, 0),
               ps5vk_image_copy_address(&copy->source_side, ix1, iy0, source_texel_bytes, 0),
               ps5vk_image_copy_address(&copy->source_side, ix0, iy1, source_texel_bytes, 0),
               ps5vk_image_copy_address(&copy->source_side, ix1, iy1, source_texel_bytes, 0),
            };
            const float weight[4] = {
               (1.0f - fx) * (1.0f - fy),
               fx * (1.0f - fy),
               (1.0f - fx) * fy,
               fx * fy,
            };
            for (unsigned tap = 0; tap < 4; tap++) {
               source_low = MIN2(source_low, at[tap]);
               source_high = MAX2(source_high, at[tap] + source_texel_bytes);
            }
            /* A filtered blit is between four-byte UNORM images, so the blend
             * is on their bytes (ps5vk_image.c). */
            for (uint32_t byte = 0; byte < 4; byte++) {
               float value = 0.0f;
               for (unsigned tap = 0; tap < 4; tap++)
                  value += (float)((const uint8_t *)(uintptr_t)at[tap])[byte] * weight[tap];
               rgba[byte] = (uint8_t)CLAMP((int32_t)floorf(value + 0.5f), 0, 255);
            }
         }
         const uint64_t destination_at = ps5vk_image_copy_address(
            &copy->destination_side, (int32_t)(copy->destination_x + column),
            (int32_t)(copy->destination_y + row), destination_texel_bytes, 0);
         const uint32_t encoded = ps5vk_rgba8_to_texel(copy->destination_format, rgba, texel);
         if (encoded == 0)
            return;
         memcpy((void *)(uintptr_t)destination_at, texel, encoded);
         destination_low = MIN2(destination_low, destination_at);
         destination_high = MAX2(destination_high, destination_at + destination_texel_bytes);
      }
   }
   if (source_low < source_high)
      ps5vk_flush_cpu_cache((const void *)(uintptr_t)source_low, (size_t)(source_high - source_low));
   if (destination_low < destination_high)
      ps5vk_flush_cpu_cache((const void *)(uintptr_t)destination_low,
                            (size_t)(destination_high - destination_low));
}

/* pcsx2-vk: the in-stream barrier's safety net (ps5vk_private.h,
 * PS5VK_GPU_BARRIER_*). A wait whose fence never reaches its value would hold
 * the command processor for good, and a GPU hang on the console ends the
 * process and soon after the system. When a step's completion marker is this
 * many polls (about as many milliseconds) late, the queue writes the release
 * value into the fence itself -- every wait compares GEQUAL, so whichever one is
 * waiting passes, and so does every one after it -- and turns the barrier off:
 * draws recorded from then on split again, and every later step starts with the
 * fence released (ps5vk_queue_run_step). A step that is late for any other
 * reason is untouched by the write and still ends in the hang dump. */
#define PS5VK_GPU_FENCE_RESCUE_POLLS 200

static void
ps5vk_queue_rescue_gpu_fence(struct ps5vk_queue *queue, struct ps5vk_device *device,
                             uint32_t marker_value)
{
   uint32_t *const fence = device->gpu_fence.address;
   ps5vk_flush_cpu_cache(fence, 2 * sizeof(*fence));
   const uint32_t seen = *(volatile const uint32_t *)fence;
   fence[0] = PS5VK_GPU_FENCE_RELEASED;
   fence[1] = 0;
   ps5vk_flush_cpu_cache(fence, 2 * sizeof(*fence));
   device->gpu_wait_rescued = true;
   device->gpu_wait = false;
   queue->gpu_fence_rescues++;
   fprintf(stderr,
           "[ps5vk] GPU wait rescue: step %u's completion marker 0x%08x is %u ms late; the fence "
           "held %u (barriers recorded up to %u); released it, and the in-stream barrier is off "
           "from here\n",
           queue->step_total > 0 ? queue->step_total - 1 : 0, marker_value,
           PS5VK_GPU_FENCE_RESCUE_POLLS * PS5VK_MARKER_POLL_MICROSECONDS / 1000, seen,
           device->gpu_fence_value);
   fflush(stderr);
}

/* pcsx2-vk: the queue profile's record of one marker wait (ps5vk_private.h,
 * wait_phases, late_ns, display_steps). */
static void
ps5vk_queue_note_wait(struct ps5vk_queue *queue, enum ps5vk_wait_phase phase, uint64_t late_ns,
                      bool display_step, uint64_t started)
{
   struct ps5vk_queue_profile *const p = &queue->profile;
   if (!p->enabled)
      return;
   p->wait_phases[phase]++;
   p->late_ns += late_ns;
   if (display_step) {
      p->display_steps++;
      p->display_step_ns += os_time_get_nano() - started;
      if (queue->display_wait_late)
         p->display_late++;
   }
}

/* Submits the words [start, end) of the stream with the colour-buffer barrier
 * and a completion marker, and waits for the marker: the whole submission when
 * it has no copies, or one step of a submission the copies split. Everything
 * the step holds has run once this returns, so the caller may copy on the CPU
 * (ps5vk_queue_run). */
static VkResult
ps5vk_queue_run_step(struct ps5vk_queue *queue, const struct ps5vk_queue_batch *submit,
                     uint32_t *const stream, size_t capacity, uint32_t *const marker,
                     uint32_t start, uint32_t end, uint32_t *capture, bool flush_before,
                     bool flush_after)
{
   struct ps5vk_agc_command_buffer command = {
      .bottom = stream + start,
      .top = stream + capacity,
      .up = stream + end,
      .down = stream + capacity,
      .callback = (uintptr_t)ps5vk_agc_out_of_space,
   };
   /* Zero is the marker word's cleared value, so no submission carries it. */
   queue->marker_value = queue->marker_value == UINT32_MAX ? 1 : queue->marker_value + 1;
   const uint32_t value = queue->marker_value;
   *marker = 0;
   const uint32_t *const barrier =
      sceAgcCbReleaseMem(&command, PS5VK_BARRIER_EVENT, PS5VK_BARRIER_CONTROL, 1, 0, NULL, 0, 0,
                         0, 1, 0, 0);
   const uint32_t *const completion =
      sceAgcCbReleaseMem(&command, PS5VK_COMPLETION_EVENT, PS5VK_COMPLETION_CONTROL, 0, 0, marker,
                         1, value, 0, 0, 0, 0);
   /* Mesa's immediate submission does not mark the queue lost when
    * driver_submit fails, so every failure after this point does. */
   if (!barrier || !completion || command.up > command.top) {
      ps5vk_queue_dbg("AGC helpers did not write the completion packets", 0);
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "the AGC helpers did not write the completion packets");
   }
   const uint32_t word_count = (uint32_t)(command.up - command.bottom);
   /* The words stay in the stream until the next submission replaces them, and
    * the runner's capture reads them there (ps5vk_debug_last_submission) --
    * unless the submission is split, where the step after this one lands its
    * own words on this step's end packets and the caller hands over a capture
    * buffer for them (ps5vk_queue_run_copy_steps, ps5vk_debug_submission_steps).
    */
   if (capture != NULL) {
      memcpy(capture, stream + start, (size_t)word_count * sizeof(uint32_t));
      ps5vk_flush_cpu_cache(capture, (size_t)word_count * sizeof(uint32_t));
   }
   const uint32_t *const words = capture != NULL ? capture : stream + start;
   queue->last_words = word_count;
   queue->last_stream = words;
   /* pcsx2-vk (vk-285-113): every step, not only the first PS5VK_MAX_SUBMISSION_STEPS. */
   queue->recent_words[queue->step_total % PS5VK_RECENT_STEPS] = word_count;
   queue->step_total++;
   if (queue->step_count < PS5VK_MAX_SUBMISSION_STEPS) {
      queue->steps[queue->step_count].stream = words;
      queue->steps[queue->step_count].words = word_count;
      queue->step_count++;
   }
   if (flush_before)
      ps5vk_queue_flush_targets(queue, submit);
   ps5vk_flush_cpu_cache(stream + start, word_count * sizeof(uint32_t));
   ps5vk_flush_cpu_cache(marker, sizeof(*marker));
   /* pcsx2-vk: the in-stream barriers' fence (PS5VK_GPU_BARRIER_*) starts every
    * step cleared, so each wait passes only once its own RELEASE_MEM has
    * written: the values one step waits for rise in record order. After a
    * rescue it starts released instead, so a wait recorded before the rescue
    * never holds the GPU again. Nothing else writes it while no step runs. */
   struct ps5vk_device *const device = container_of(queue->vk.base.device, struct ps5vk_device, vk);
   uint32_t *const fence = device->gpu_fence.address;
   if (fence != NULL) {
      fence[0] = device->gpu_wait_rescued ? PS5VK_GPU_FENCE_RELEASED : 0;
      fence[1] = 0;
      ps5vk_flush_cpu_cache(fence, 2 * sizeof(*fence));
   }
   /* Only a device that has recorded a barrier can have a wait to release. */
   const bool rescuable = fence != NULL && device->gpu_fence_value != 0;

   struct ps5vk_agc_submit_description description = {
      .words = stream + start,
      .word_count = word_count,
   };
   const uint64_t started = queue->profile.enabled ? os_time_get_nano() : 0;
   int32_t result = sceAgcDriverSubmitDcb(&description);
   if (result != 0) {
      ps5vk_queue_dbg("sceAgcDriverSubmitDcb failed", (unsigned)result);
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "sceAgcDriverSubmitDcb failed: 0x%08x",
                               (unsigned)result);
   }
   /* pcsx2-vk (vk-285-56): with vk_flipsuspend only the flip passes the suspend
    * point (ps5vk_private.h, step_suspend_off). */
   if (!device->step_suspend_off) {
      result = sceAgcSuspendPoint();
      if (result != 0) {
         ps5vk_queue_dbg("sceAgcSuspendPoint failed", (unsigned)result);
         ps5vk_lost_dbg(__FILE__, __LINE__);
         return vk_queue_set_lost(&queue->vk, "sceAgcSuspendPoint failed: 0x%08x", (unsigned)result);
      }
   }

   /* pcsx2-vk: whether this step holds the submission's display wait (the
    * queue profile's display step, ps5vk_queue_run). */
   const bool display_step = queue->display_wait_word >= (int64_t)start &&
                             queue->display_wait_word < (int64_t)end;
   for (unsigned poll = 0; poll < PS5VK_MARKER_SPINS; poll++) {
      ps5vk_flush_cpu_cache(marker, sizeof(*marker));
      if (*marker == value) {
         ps5vk_queue_note_wait(queue, PS5VK_WAIT_SPIN, 0, display_step, started);
         return ps5vk_queue_step_done(queue, submit, started, flush_after);
      }
      _mm_pause();
   }
   /* pcsx2-vk: the fast poll (ps5vk_private.h, fast_poll): keep reading, and
    * let any other thread that wants this CPU have it between the reads. */
   if (device->fast_poll) {
      const uint64_t fast_started = os_time_get_nano();
      for (;;) {
         ps5vk_flush_cpu_cache(marker, sizeof(*marker));
         if (*marker == value) {
            ps5vk_queue_note_wait(queue, PS5VK_WAIT_FAST, 0, display_step, started);
            return ps5vk_queue_step_done(queue, submit, started, flush_after);
         }
         if (os_time_get_nano() - fast_started >= PS5VK_FAST_POLL_NS)
            break;
         for (unsigned pause = 0; pause < PS5VK_FAST_POLL_PAUSES; pause++)
            _mm_pause();
         sched_yield();
      }
   }
   /* The length of the last sleep: a marker seen after it was written at most
    * that long before (the queue profile's late_ms). */
   uint64_t slept_ns = 0;
   for (unsigned poll = 0; poll < PS5VK_MARKER_SHORT_POLLS; poll++) {
      ps5vk_flush_cpu_cache(marker, sizeof(*marker));
      if (*marker == value) {
         ps5vk_queue_note_wait(queue, PS5VK_WAIT_SHORT, slept_ns, display_step, started);
         return ps5vk_queue_step_done(queue, submit, started, flush_after);
      }
      const uint64_t before = queue->profile.enabled ? os_time_get_nano() : 0;
      sceKernelUsleep(PS5VK_MARKER_SHORT_MICROSECONDS);
      if (queue->profile.enabled)
         slept_ns = os_time_get_nano() - before;
   }
   for (unsigned poll = 0; poll < PS5VK_MARKER_POLLS; poll++) {
      ps5vk_flush_cpu_cache(marker, sizeof(*marker));
      if (*marker == value) {
         if (poll > PS5VK_GPU_FENCE_RESCUE_POLLS && rescuable) {
            fprintf(stderr, "[ps5vk] GPU wait rescue: the step completed %u ms after the release\n",
                    (poll - PS5VK_GPU_FENCE_RESCUE_POLLS) * PS5VK_MARKER_POLL_MICROSECONDS / 1000);
            fflush(stderr);
         }
         ps5vk_queue_note_wait(queue, PS5VK_WAIT_LONG, slept_ns, display_step, started);
         return ps5vk_queue_step_done(queue, submit, started, flush_after);
      }
      if (poll == PS5VK_GPU_FENCE_RESCUE_POLLS && rescuable)
         ps5vk_queue_rescue_gpu_fence(queue, device, value);
      const uint64_t before = queue->profile.enabled ? os_time_get_nano() : 0;
      sceKernelUsleep(PS5VK_MARKER_POLL_MICROSECONDS);
      if (queue->profile.enabled)
         slept_ns = os_time_get_nano() - before;
   }
   ps5vk_queue_dump_hang(queue, submit, words, word_count, value);
   ps5vk_lost_dbg(__FILE__, __LINE__);
   return vk_queue_set_lost(&queue->vk, "completion marker 0x%08x not written within 2 s", value);
}

/* An event action recorded by vkCmdSetEvent and its neighbours (ps5vk_sync.c):
 * the flag is in this process, so a set or a reset is a store under the event's
 * lock, and a wait reads the flag under that lock, sleeps a millisecond and
 * reads it again, which is the shape the completion marker poll has. The poll
 * is what a host vkSetEvent on another thread is seen by, and its two-second
 * bound is what makes an event nothing ever sets a lost device with its own
 * reason instead of a hang.
 *
 * The sleep is os_time_sleep and not the sceKernelUsleep the marker poll uses:
 * the PC runner's sceKernelUsleep does not wait at all (nothing on the PC
 * completes asynchronously, host/ps5/ps5_host.cpp), while a host thread really
 * can set an event on the PC, so this wait has to keep time on both. A
 * condition variable would need fewer wakeups, but the runtime's c11 wrapper
 * for a *timed* wait returns without waiting on this build: the first version
 * of this wait polled two thousand times in 67 microseconds and lost the device
 * before the host's set arrived, which driver/tests/vk_b5_events_test.c
 * caught. */
static VkResult
ps5vk_event_execute(struct ps5vk_queue *queue, const struct ps5vk_memory_copy *record)
{
   struct ps5vk_event *const event = record->event;
   const bool wait = record->event_action == PS5VK_EVENT_ACTION_WAIT;
   for (unsigned poll = 0; poll < PS5VK_MARKER_POLLS; poll++) {
      mtx_lock(&event->lock);
      if (!wait) {
         event->signaled = record->event_action == PS5VK_EVENT_ACTION_SET;
         mtx_unlock(&event->lock);
         return VK_SUCCESS;
      }
      const bool signaled = event->signaled;
      mtx_unlock(&event->lock);
      if (signaled)
         return VK_SUCCESS;
      os_time_sleep(PS5VK_MARKER_POLL_MICROSECONDS);
   }
   ps5vk_lost_dbg(__FILE__, __LINE__);
   return vk_queue_set_lost(&queue->vk, "an event waited for was not set within %u ms",
                            PS5VK_MARKER_POLLS * PS5VK_MARKER_POLL_MICROSECONDS / 1000);
}

/* Runs a submission's steps, split where its copies and synchronization splits
 * fall (ps5vk_cmd_buffer_split): submit the words up to a split, wait for them,
 * run the copies recorded there on the CPU, then submit the words after it, so
 * a copy observes everything recorded before it and everything recorded after
 * it observes the copy (docs/M5_REFERENCE.md, C2), and a draw after a split
 * observes everything recorded before it (C4). The end packets of a step land
 * on the first words of the step after it, so the words as they were built are
 * kept aside and put back before each step runs. */
static VkResult
ps5vk_queue_run_copy_steps(struct ps5vk_queue *queue, const struct ps5vk_queue_batch *submit,
                           uint32_t *const stream, size_t capacity, uint32_t *const marker,
                           uint32_t words, struct util_dynarray *splits)
{
   struct ps5vk_device *const device = container_of(queue->vk.base.device, struct ps5vk_device, vk);
   const struct ps5vk_copy_split *const split = util_dynarray_begin(splits);
   const uint32_t split_count = util_dynarray_num_elements(splits, struct ps5vk_copy_split);
   uint32_t *const saved = words != 0 ? malloc((size_t)words * sizeof(uint32_t)) : NULL;
   if (words != 0 && saved == NULL)
      return vk_errorf(queue, VK_ERROR_OUT_OF_HOST_MEMORY,
                       "no memory for the words of a split submission");
   if (saved != NULL)
      memcpy(saved, stream, (size_t)words * sizeof(uint32_t));

   /* One step's words stay whole in the stream only until the next one lands
    * its end packets on them, so a split submission's capture keeps its own
    * copy of every step, end packets included (ps5vk_queue_run_step,
    * ps5vk_debug_submission_steps). It outlives this call: the runner's
    * capture reads it until the next submission replaces it.
    *
    * The steps are the words before the first split, one step per split, and
    * the words after the last one: at most split_count + 1 of them carry words,
    * and each writes its own end packets -- so the buffer holds one step's end
    * packets more than the split count alone suggests. Sizing it for the splits
    * alone is what wrote PS5VK_STREAM_END_WORDS words past this allocation on
    * every frame of a recording whose last split was followed by more words
    * (R6: two render passes with the resolve recorded between them; the check
    * below names that arithmetic instead of repeating it). */
   const size_t capture_steps = (size_t)split_count + 1;
   const size_t capture_words = (size_t)words + capture_steps * PS5VK_STREAM_END_WORDS;
   if (queue->step_capture_words < capture_words) {
      free(queue->step_capture);
      queue->step_capture = malloc(capture_words * sizeof(uint32_t));
      queue->step_capture_words = queue->step_capture == NULL ? 0 : capture_words;
      if (queue->step_capture == NULL) {
         free(saved);
         return vk_errorf(queue, VK_ERROR_OUT_OF_HOST_MEMORY,
                          "no memory for the words of a split submission's capture");
      }
   }
   size_t capture_at = 0;
   uint32_t start = 0;
   uint32_t at = 0;
   VkResult result = VK_SUCCESS;
   bool submitted_step = false;
   /* pcsx2-vk: the queue profile's split kinds (enum ps5vk_split_kind). */
   if (queue->profile.enabled) {
      for (uint32_t index = 0; index < split_count; index++) {
         const struct ps5vk_memory_copy *const record = split[index].copy;
         enum ps5vk_split_kind kind = PS5VK_SPLIT_KIND_SYNC_OTHER;
         if (record->resolve)
            kind = PS5VK_SPLIT_KIND_RESOLVE;
         else if (record->blit)
            kind = PS5VK_SPLIT_KIND_BLIT;
         else if (record->image_write)
            kind = PS5VK_SPLIT_KIND_UPLOAD;
         else if (record->image_copy)
            kind = PS5VK_SPLIT_KIND_IMAGE_COPY;
         else if (record->clear)
            kind = PS5VK_SPLIT_KIND_CLEAR;
         else if (record->query)
            kind = PS5VK_SPLIT_KIND_QUERY;
         else if (record->event_action != PS5VK_EVENT_ACTION_NONE)
            kind = PS5VK_SPLIT_KIND_EVENT;
         else if (record->fill)
            kind = PS5VK_SPLIT_KIND_FILL;
         else if (record->bytes != 0)
            kind = PS5VK_SPLIT_KIND_COPY;
         else if (record->split_reason == PS5VK_SPLIT_SAMPLE_COLOUR)
            kind = PS5VK_SPLIT_KIND_SAMPLE_COLOUR;
         else if (record->split_reason == PS5VK_SPLIT_SAMPLE_DEPTH)
            kind = PS5VK_SPLIT_KIND_SAMPLE_DEPTH;
         else if (record->split_reason == PS5VK_SPLIT_DEPTH_END)
            kind = PS5VK_SPLIT_KIND_DEPTH_END;
         else if (record->split_reason == PS5VK_SPLIT_COMPUTE)
            kind = PS5VK_SPLIT_KIND_COMPUTE;
         queue->profile.split_kinds[kind]++;
      }
   }
   while (at < split_count || start < words) {
      /* This step ends where the next copy falls, or at the stream's end. */
      const uint32_t end = at < split_count ? split[at].offset : words;
      /* A step with no words is a copy and nothing for the GPU to do -- a
       * command buffer that only records copies, which is the staging upload's
       * first one. There is nothing to submit and nothing to wait for: the
       * step before it has already completed, so the copy runs now. Submitting
       * it anyway would put an empty stream and its marker in front of the
       * frame the capture reads. */
      if (end != start) {
         /* R6: the capture buffer holds one step's end packets per *split*, but
          * a recording whose last split is followed by more words runs
          * split_count + 1 steps, and the last step's end packets land past the
          * buffer: a heap write of PS5VK_STREAM_END_WORDS words, which is what
          * corrupted the heap of an application that records two render passes
          * a frame (docs/M5_PHASE_C.md, R6). The check is here rather than only
          * in the size below so that a future change to how steps are counted
          * names itself instead of writing past the buffer. */
         const size_t step_words = (size_t)(end - start) + PS5VK_STREAM_END_WORDS;
         if (capture_at + step_words > queue->step_capture_words) {
            fprintf(stderr, "[ps5vk] step capture overflow: %zu words at %zu, buffer %zu\n",
                    step_words, capture_at, queue->step_capture_words);
            result = vk_errorf(queue, VK_ERROR_UNKNOWN,
                               "a split submission's step capture needs %zu words where the "
                               "buffer holds %zu (%u words, %u splits)",
                               capture_at + step_words, queue->step_capture_words, words,
                               split_count);
            break;
         }
         memcpy(stream + start, saved + start, (size_t)(end - start) * sizeof(uint32_t));
         /* pcsx2-vk: which evictions this step needs (ps5vk_private.h,
          * lazy_target_flush). Without the lazy flush, every step's. With it:
          * before the submission's first step (lines an application's
          * mapping left), and after a step that ends the submission or whose
          * split runs CPU work on the queue. */
         bool cpu_work_after = false;
         bool cpu_image_write_after = false;
         for (uint32_t next = at; next < split_count && split[next].offset == end; next++) {
            const struct ps5vk_memory_copy *const record = split[next].copy;
            if (!ps5vk_memory_copy_is_sync(record))
               cpu_work_after = true;
            if (record->clear || record->blit || record->resolve || record->image_write)
               cpu_image_write_after = true;
         }
         const bool lazy = queue->lazy_target_flush;
         bool flush_before = !lazy || !submitted_step;
         bool flush_after = !lazy || cpu_work_after || end == words;
         /* pcsx2-vk: with the eviction off (ps5vk_private.h,
          * target_eviction_off), only a step whose split writes image texels on
          * the CPU through a path that does not evict its destination first --
          * a clear, a blit, a resolve or an upload -- evicts the targets after
          * it. The copies, fills and image copies evict what they touch on both
          * sides of it, and nothing else on the CPU touches a target. */
         if (device->target_eviction_off) {
            flush_before = false;
            flush_after = cpu_image_write_after;
         }
         result = ps5vk_queue_run_step(queue, submit, stream, capacity, marker, start, end,
                                       queue->step_capture + capture_at, flush_before,
                                       flush_after);
         submitted_step = true;
         if (result != VK_SUCCESS)
            break;
         /* The end packets of this step take the reserve the stream keeps for
          * them, which is where the next step's copy starts. */
         capture_at += (size_t)(end - start) + PS5VK_STREAM_END_WORDS;
      }
      /* Every copy recorded at this offset runs now, in record order: the GPU
       * has finished the words before it and has not seen the words after. A
       * record with no bytes is a split with no copy, which the step boundary
       * and the marker waited for above have already done all the work of
       * (a draw that samples a target this submission rendered into,
       * ps5vk_draw.c). */
      const uint64_t copy_started = queue->profile.enabled ? os_time_get_nano() : 0;
      for (; at < split_count && split[at].offset == end; at++) {
         const struct ps5vk_memory_copy *const copy = split[at].copy;
         if (copy->resolve) {
            ps5vk_resolve_execute(copy);
            continue;
         }
         if (copy->blit) {
            ps5vk_blit_execute(copy);
            continue;
         }
         /* An upload into tiled storage is a region of texels, not a range of
          * bytes: every texel lives at the map's own place, so it too runs
          * before the empty-copy check (C7). */
         if (copy->image_write) {
            ps5vk_image_write_execute(copy);
            continue;
         }
         /* An image copy is the same shape: a region of one map's runs written
          * at another's, with no bytes of its own. */
         if (copy->image_copy) {
            /* pcsx2-vk (vk-285-71): whole tiles where the sides share a map,
             * unless the live flag vk_texelcopy asks for the runs. */
            const uint64_t image_copy_started =
               copy->readback && queue->profile.enabled ? os_time_get_nano() : 0;
            bool detiled = false;
            const uint32_t tiles = ps5vk_image_copy_execute(
               copy, !device->texel_copies, !device->slow_readback, &detiled);
            if (tiles != 0) {
               queue->profile.tile_copies++;
               queue->profile.tile_copy_tiles += tiles;
            }
            if (image_copy_started != 0) {
               /* pcsx2-vk (vk-285-113): the readbacks, their bytes and their time. */
               queue->profile.readbacks++;
               queue->profile.readback_bytes +=
                  (uint64_t)copy->width * copy->height * copy->source_texel_bytes;
               queue->profile.readback_ns += os_time_get_nano() - image_copy_started;
               if (detiled)
                  queue->profile.readback_detiled++;
            }
            continue;
         }
         /* A clear is a region of an image, not a range of bytes: it has no
          * bytes of its own, so it is dispatched before the empty-copy check. */
         if (copy->clear) {
            ps5vk_clear_execute(copy);
            continue;
         }
         /* A query-result copy computes its bytes from the pool's counters
          * rather than naming them, so it too runs before the empty-copy
          * check (Phase V0-query). */
         if (copy->query) {
            ps5vk_query_execute(copy);
            continue;
         }
         /* An event action carries no bytes either: it is the flag the command
          * named, set, reset or waited for at this point in the order. */
         if (copy->event_action != PS5VK_EVENT_ACTION_NONE) {
            result = ps5vk_event_execute(queue, copy);
            if (result != VK_SUCCESS)
               break;
            continue;
         }
         if (copy->bytes == 0)
            continue;
         if (copy->fill) {
            /* A fill writes the same word over the range, four bytes at a time
             * (valid usage aligns both ends). */
            uint32_t *const words = (uint32_t *)(uintptr_t)copy->destination;
            const uint64_t count = copy->bytes / 4;
            for (uint64_t word = 0; word < count; word++)
               words[word] = copy->fill_value;
            ps5vk_flush_cpu_cache((const void *)(uintptr_t)copy->destination,
                                  (size_t)copy->bytes);
            continue;
         }
         ps5vk_flush_cpu_cache((const void *)(uintptr_t)copy->source, (size_t)copy->bytes);
         if (copy->reverse_texel_bytes == 0) {
            memcpy((void *)(uintptr_t)copy->destination, (const void *)(uintptr_t)copy->source,
                   (size_t)copy->bytes);
         } else {
            /* An application's bytes meeting a reversed image's: the four bytes of
             * every texel swap as they move (ps5vk_format.storage_reversed). */
            const uint8_t *const from = (const uint8_t *)(uintptr_t)copy->source;
            uint8_t *const to = (uint8_t *)(uintptr_t)copy->destination;
            const uint32_t texel_bytes = copy->reverse_texel_bytes;
            for (uint64_t texel = 0; texel + texel_bytes <= copy->bytes; texel += texel_bytes) {
               for (uint32_t byte = 0; byte < texel_bytes; byte++)
                  to[texel + byte] = from[texel + texel_bytes - 1u - byte];
            }
         }
         ps5vk_flush_cpu_cache((const void *)(uintptr_t)copy->destination, (size_t)copy->bytes);
      }
      if (result != VK_SUCCESS)
         break;
      if (queue->profile.enabled)
         queue->profile.copy_ns += os_time_get_nano() - copy_started;
      start = end;
   }
   free(saved);
   return result;
}

/* Steps 2 to 4 for a submission with command buffers. */
/* pcsx2-vk: the deferred table flush (ps5vk_private.h, defer_table_flush):
 * every table chunk's used bytes leave the CPU cache, one fence for all of
 * them, before the submission's first step. */
static void
ps5vk_queue_flush_tables(struct ps5vk_queue *queue, const struct ps5vk_queue_batch *submit)
{
   const uint64_t started = queue->profile.enabled ? os_time_get_nano() : 0;
   uint64_t bytes = 0;
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      const struct ps5vk_cmd_buffer *const cmd_buffer =
         container_of(submit->command_buffers[i], struct ps5vk_cmd_buffer, vk);
      if (!cmd_buffer->tables_deferred)
         continue;
      for (const struct ps5vk_table_chunk *chunk = cmd_buffer->table_chunks; chunk != NULL;
           chunk = chunk->next_in_buffer) {
         if (chunk->used == 0 || chunk->mapping.address == NULL)
            continue;
         ps5vk_flush_cpu_cache_nofence(chunk->mapping.address, chunk->used);
         bytes += chunk->used;
      }
   }
   if (bytes != 0)
      _mm_mfence();
   if (queue->profile.enabled) {
      queue->profile.table_flush_ns += os_time_get_nano() - started;
      queue->profile.table_flush_bytes += bytes;
   }
}

/* pcsx2-vk (late_display_wait): whether a split record's CPU work writes into
 * [start, start + bytes). */
static bool
ps5vk_record_writes_range(const struct ps5vk_memory_copy *record, uint64_t start,
                          uint64_t bytes)
{
   if (ps5vk_memory_copy_is_sync(record))
      return false;
   const uint64_t end = start + bytes;
   if (record->destination >= start && record->destination < end)
      return true;
   return record->destination_side.address >= start && record->destination_side.address < end;
}

/* pcsx2-vk (late_display_wait): whether cmd_buffer holds its own wait for the
 * swapchain buffer target names in front of its rendering into it, so the
 * submission need not start with one. Not when a CPU copy, clear, blit,
 * resolve or upload at one of its splits writes into the buffer: the CPU runs
 * those between steps, and one ahead of the rendering would write into the
 * buffer while the display may still show it. */
static bool
ps5vk_queue_display_wait_is_late(const struct ps5vk_cmd_buffer *cmd_buffer,
                                 const struct ps5vk_render_target *target)
{
   if (target->buffer_index >= 32 ||
       (cmd_buffer->display_waits & (UINT32_C(1) << target->buffer_index)) == 0)
      return false;
   util_dynarray_foreach (&cmd_buffer->copies, struct ps5vk_memory_copy, record) {
      if (ps5vk_record_writes_range(record, (uint64_t)(uintptr_t)target->address, target->bytes))
         return false;
   }
   return true;
}

/* pcsx2-vk (vk-285-61): the GPU trace's report for one traced submission
 * (ps5vk_device.gpu_trace_on): where its GPU time went, from the timestamps
 * its recording wrote (PS5VK_TRACE_*), against the CPU's time from the first
 * submission to the last marker. */
static int
ps5vk_queue_trace_compare(const void *a, const void *b)
{
   const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
   return x < y ? -1 : x > y;
}

static void
ps5vk_queue_trace_report(struct ps5vk_queue *queue, const struct ps5vk_cmd_buffer *cmd_buffer,
                         uint64_t cpu_ns)
{
   struct ps5vk_device *const device = container_of(queue->vk.base.device, struct ps5vk_device, vk);
   const uint32_t n = cmd_buffer->trace_barriers;
   volatile uint64_t *const slots =
      (volatile uint64_t *)((uint8_t *)device->gpu_fence.address + PS5VK_TRACE_OFFSET);
   ps5vk_flush_cpu_cache((const void *)slots, (PS5VK_TRACE_FIRST_BARRIER + n) * sizeof(uint64_t));
   const uint64_t start = slots[PS5VK_TRACE_START], end = slots[PS5VK_TRACE_END];
   const double tick_ms = 10.0 / 1e6; /* the 100 MHz clock (ps5vk_query.c) */
   if (start == 0 || end == 0 || end < start) {
      fprintf(stderr, "[ps5vk] gputrace: incomplete (start %" PRIu64 " end %" PRIu64 ")\n", start,
              end);
      return;
   }
   const double gpu_ms = (double)(end - start) * tick_ms;
   const double cpu_ms = (double)cpu_ns / 1e6;
   double display_ms = -1.0, display_at_ms = -1.0;
   if (cmd_buffer->trace_display) {
      const uint64_t before = slots[PS5VK_TRACE_DISPLAY_BEFORE], after = slots[PS5VK_TRACE_DISPLAY_AFTER];
      if (before >= start && after >= before) {
         display_ms = (double)(after - before) * tick_ms;
         display_at_ms = (double)(before - start) * tick_ms;
      }
   }
   /* The gaps between one barrier's timestamp and the next, the start's and
    * the end's included: the work between two barriers and the drain. */
   uint64_t gaps[PS5VK_TRACE_SLOTS];
   uint32_t gap_at[3] = {0, 0, 0};
   uint64_t top[3] = {0, 0, 0};
   uint64_t previous = start, big_sum = 0;
   uint32_t big = 0, bad = 0, count = 0;
   for (uint32_t i = 0; i <= n; i++) {
      const uint64_t t = i < n ? slots[PS5VK_TRACE_FIRST_BARRIER + i] : end;
      if (t < previous || t == 0) {
         bad++;
         continue;
      }
      const uint64_t gap = t - previous;
      gaps[count++] = gap;
      if (gap * 10 > 500000) {
         big++;
         big_sum += gap;
      }
      for (int k = 0; k < 3; k++) {
         if (gap > top[k]) {
            for (int m = 2; m > k; m--) {
               top[m] = top[m - 1];
               gap_at[m] = gap_at[m - 1];
            }
            top[k] = gap;
            gap_at[k] = i;
            break;
         }
      }
      previous = t;
   }
   qsort(gaps, count, sizeof(gaps[0]), ps5vk_queue_trace_compare);
   const double median_us = count != 0 ? (double)gaps[count / 2] * 10.0 / 1000.0 : 0.0;
   fprintf(stderr,
           "[ps5vk] gputrace: cpu %.2f ms, gpu %.2f ms (outside %.2f), barriers %u (bad %u), "
           "display wait %.2f ms at +%.2f, gaps median %.1f us, >0.5 ms %u (%.2f ms), top %.2f@%u "
           "%.2f@%u %.2f@%u\n",
           cpu_ms, gpu_ms, cpu_ms - gpu_ms, n, bad, display_ms, display_at_ms, median_us, big,
           (double)big_sum * tick_ms, (double)top[0] * tick_ms, gap_at[0],
           (double)top[1] * tick_ms, gap_at[1], (double)top[2] * tick_ms, gap_at[2]);
}

/* pcsx2-vk (vk-285-113): a submission whose command buffers do not fit the
 * stream is refused with the queue lost ("a submission of more than N words"),
 * and the only trace was that message in the application's debug report. This
 * counts the words of all its command buffers, says how far over it was on the
 * stderr line a report carries, and hands the totals back for the message
 * itself, which PCSX2 keeps in its settings log. */
static void
ps5vk_queue_report_size_refusal(struct ps5vk_queue *queue, const struct ps5vk_queue_batch *submit,
                                uint32_t refused, size_t placed, size_t limit, size_t *total_out,
                                size_t *largest_out)
{
   size_t total = 0, largest = 0;
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      const struct ps5vk_cmd_buffer *const cmd_buffer =
         container_of(submit->command_buffers[i], struct ps5vk_cmd_buffer, vk);
      const size_t count = util_dynarray_num_elements(&cmd_buffer->words, uint32_t);
      total += count;
      largest = MAX2(largest, count);
   }
   queue->size_refusals++;
   fprintf(stderr,
           "[ps5vk] submission too large: command buffer %u of %u does not fit after %zu words "
           "(the stream takes %zu); %zu words in all, the largest command buffer %zu; refusal %u\n",
           refused, submit->command_buffer_count, placed, limit, total, largest,
           queue->size_refusals);
   fflush(stderr);
   *total_out = total;
   *largest_out = largest;
}

static VkResult
ps5vk_queue_run(struct ps5vk_queue *queue, const struct ps5vk_queue_batch *submit)
{
   /* pcsx2-vk: tables a recording left in the CPU cache (PS5VK_DEFER_TABLE_FLUSH). */
   ps5vk_queue_flush_tables(queue, submit);
   uint32_t *const stream = queue->submission.address;
   const size_t last = queue->submission.bytes / sizeof(uint32_t) - 1;
   /* The steps' words end where the flips' streams begin; the marker is the
    * buffer's last word, after both. */
   const size_t capacity = last - PS5VK_FLIP_STREAMS_WORDS;
   uint32_t *const marker = stream + last;
   size_t words = 0;

   /* The steps this submission runs as, which the runner's capture reads whole
    * (ps5vk_debug_last_submission). */
   queue->step_count = 0;
   queue->step_total = 0;

   /* A submission that renders into a swapchain image starts with the image's
    * wait packet: the GPU waits until VideoOut no longer scans that buffer out
    * (M2, C1). There is one VideoOut, so each buffer waits once. */
   const uint32_t wait_words = sceAgcDriverGetWaitRenderingPacketSizeInDwords();
   uint32_t waited = 0;
   queue->display_wait_word = -1;
   queue->display_wait_late = false;
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      const struct ps5vk_cmd_buffer *const cmd_buffer =
         container_of(submit->command_buffers[i], struct ps5vk_cmd_buffer, vk);
      /* pcsx2-vk (vk-285-39): the clears it recorded as renderings. */
      if (queue->profile.enabled)
         queue->profile.gpu_clears += cmd_buffer->gpu_clears;
      util_dynarray_foreach (&cmd_buffer->targets, struct ps5vk_render_target, target) {
         if (target->video < 0 || (waited & (UINT32_C(1) << target->buffer_index)))
            continue;
         /* pcsx2-vk: a wait the recording holds in front of its rendering into
          * the buffer (ps5vk_private.h, late_display_wait). */
         if (ps5vk_queue_display_wait_is_late(cmd_buffer, target))
            continue;
         if (wait_words > capacity - PS5VK_STREAM_END_WORDS - words)
            return vk_errorf(queue, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                             "no room for a wait packet in the submission buffer");
         uint32_t *up = stream + words;
         const uint32_t result = sceAgcDriverWaitUntilSafeForRendering(
            &up, wait_words, 0, (uint32_t)target->video, (int)target->buffer_index);
         if (result != 0 || up != stream + words + wait_words) {
            ps5vk_lost_dbg(__FILE__, __LINE__);
            return vk_queue_set_lost(&queue->vk,
                                     "the AGC helper did not write the wait packet of buffer %u: "
                                     "0x%08x", target->buffer_index, (unsigned)result);
         }
         words += wait_words;
         waited |= UINT32_C(1) << target->buffer_index;
      }
   }
   /* pcsx2-vk: the first step waits for the display when the submission
    * starts with a wait (the queue profile's display step). */
   if (waited != 0)
      queue->display_wait_word = 0;

   /* The copies and synchronization splits the command buffers recorded, and
    * the stream offset each of them falls at: the submission is split into
    * steps there (Phase C2, C4). */
   struct util_dynarray splits;
   util_dynarray_init(&splits, NULL);
   /* pcsx2-vk (vk-285-72): whether a command buffer before this one left
    * samples the GPU has not drained (ps5vk_private.h, drained). */
   bool undrained_samples = false;
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      const struct ps5vk_cmd_buffer *const cmd_buffer =
         container_of(submit->command_buffers[i], struct ps5vk_cmd_buffer, vk);
      const size_t count = util_dynarray_num_elements(&cmd_buffer->words, uint32_t);
      if (count > capacity - PS5VK_STREAM_END_WORDS - words) {
         size_t total, largest;
         ps5vk_queue_report_size_refusal(queue, submit, i, words, capacity - PS5VK_STREAM_END_WORDS,
                                         &total, &largest);
         util_dynarray_fini(&splits);
         /* The first part of the message is what PCSX2 matches on (GSDeviceVK.cpp,
          * DebugMessengerCallback); "this one holds" is the size it reads next. */
         return vk_errorf(queue, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "a submission of more than %zu words (this one holds %zu in %u command "
                          "buffers, the largest %zu)",
                          capacity - PS5VK_STREAM_END_WORDS, total, submit->command_buffer_count,
                          largest);
      }
      /* pcsx2-vk (vk-285-72): a GPU upload this recording made before its first
       * drain may overwrite an image a command buffer before it in this
       * submission sampled and never drained: a split in front of its words
       * gives the drain the upload's CPU copy had. */
      const size_t records = util_dynarray_num_elements(&cmd_buffer->copies, struct ps5vk_memory_copy);
      if (undrained_samples && cmd_buffer->upload_before_drain) {
         static const struct ps5vk_memory_copy boundary = {0};
         struct ps5vk_copy_split *const split =
            util_dynarray_grow(&splits, struct ps5vk_copy_split, 1);
         if (!split) {
            util_dynarray_fini(&splits);
            return vk_errorf(queue, VK_ERROR_OUT_OF_HOST_MEMORY,
                             "no memory to track the copies of a submission");
         }
         *split = (struct ps5vk_copy_split){.offset = (uint32_t)words, .copy = &boundary};
         undrained_samples = false;
      }
      const bool samples_left =
         cmd_buffer->sampled_images.count != 0 || cmd_buffer->sampled_overflow;
      undrained_samples = cmd_buffer->drained || records != 0 ? samples_left
                                                              : undrained_samples || samples_left;
      /* A copy or split falls after the words its command buffer had recorded
       * when the application recorded it, which is that command buffer's
       * words' start in the stream plus that offset. */
      util_dynarray_foreach (&cmd_buffer->copies, struct ps5vk_memory_copy, copy) {
         struct ps5vk_copy_split *const split =
            util_dynarray_grow(&splits, struct ps5vk_copy_split, 1);
         if (!split) {
            util_dynarray_fini(&splits);
            return vk_errorf(queue, VK_ERROR_OUT_OF_HOST_MEMORY,
                             "no memory to track the copies of a submission");
         }
         *split = (struct ps5vk_copy_split){
            .offset = (uint32_t)words + MIN2(copy->after_words, (uint32_t)count),
            .copy = copy,
         };
      }
      /* pcsx2-vk: otherwise the step that holds the first late wait does. */
      if (queue->display_wait_word < 0 && cmd_buffer->display_wait_at < count) {
         queue->display_wait_word = (int64_t)words + cmd_buffer->display_wait_at;
         queue->display_wait_late = true;
      }
      if (count != 0)
         memcpy(stream + words, util_dynarray_begin(&cmd_buffer->words), count * sizeof(uint32_t));
      words += count;
   }

   /* pcsx2-vk (vk-285-61): a submission of one traced recording has its trace
    * slots cleared before it runs and reported after (ps5vk_queue_trace_report). */
   const struct ps5vk_cmd_buffer *traced = NULL;
   struct ps5vk_device *const trace_device =
      container_of(queue->vk.base.device, struct ps5vk_device, vk);
   const struct ps5vk_cmd_buffer *only = NULL;
   uint32_t started_count = 0;
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      const struct ps5vk_cmd_buffer *const candidate =
         container_of(submit->command_buffers[i], struct ps5vk_cmd_buffer, vk);
      if (candidate->trace_started) {
         only = candidate;
         started_count++;
      }
   }
   if (started_count == 1 && trace_device->gpu_fence.address != NULL) {
      {
         traced = only;
         uint64_t *const slots =
            (uint64_t *)((uint8_t *)trace_device->gpu_fence.address + PS5VK_TRACE_OFFSET);
         const size_t bytes = (PS5VK_TRACE_FIRST_BARRIER + only->trace_barriers) * sizeof(uint64_t);
         memset(slots, 0, bytes);
         ps5vk_flush_cpu_cache(slots, bytes);
      }
   }
   const uint64_t trace_started = traced != NULL ? os_time_get_nano() : 0;

   /* pcsx2-vk (vk-285-113): the shape the hang note reports. */
   queue->submission_command_buffers = submit->command_buffer_count;
   queue->submission_splits = (uint32_t)util_dynarray_num_elements(&splits, struct ps5vk_copy_split);
   queue->submission_words = (uint32_t)words;

   VkResult result;
   if (util_dynarray_num_elements(&splits, struct ps5vk_copy_split) == 0) {
      /* Without copies or splits the submission is one step of every word,
       * ended by the barrier and the marker, as every frame recorded so far
       * has been. pcsx2-vk: with the eviction off, neither end evicts
       * (ps5vk_private.h, target_eviction_off). */
      const bool evict = !container_of(queue->vk.base.device, struct ps5vk_device, vk)
                             ->target_eviction_off;
      result = ps5vk_queue_run_step(queue, submit, stream, capacity, marker, 0, (uint32_t)words,
                                    NULL, evict, evict);
   } else {
      result = ps5vk_queue_run_copy_steps(queue, submit, stream, capacity, marker, (uint32_t)words,
                                          &splits);
   }
   util_dynarray_fini(&splits);
   if (traced != NULL && result == VK_SUCCESS) {
      ps5vk_queue_trace_report(queue, traced, os_time_get_nano() - trace_started);
      if (trace_device->gpu_trace_frames > 0 && --trace_device->gpu_trace_frames == 0) {
         trace_device->gpu_trace_on = false;
         fflush(stderr);
      }
   }
   return result;
}

/* pcsx2-vk: asynchronous submission (ps5vk_private.h, PS5VK_ASYNC_SUBMIT). A
 * job is a submission -- its command buffers and the syncs it signals -- or a
 * present's flip and the semaphores it waits for, with the pointers stored
 * after the job itself. The worker runs the jobs in the order they were
 * queued, so a flip runs after the frame queued before it, and a submission
 * after every earlier one: the queue's single submission buffer is never
 * written while the GPU still reads it. At most PS5VK_ASYNC_MAX_JOBS are
 * queued; a fifth waits for the worker, which keeps the application at most
 * about two frames ahead of the GPU (PCSX2 also waits for its own fences). */
#define PS5VK_ASYNC_MAX_JOBS 4
/* How long the worker waits for a present's semaphore, which the submission
 * queued before the flip has signalled unless the application presents
 * without one. */
#define PS5VK_ASYNC_PRESENT_WAIT_NS UINT64_C(2000000000)

enum ps5vk_queue_job_kind {
   PS5VK_QUEUE_JOB_SUBMIT,
   PS5VK_QUEUE_JOB_FLIP,
};

struct ps5vk_queue_job {
   struct list_head link;
   enum ps5vk_queue_job_kind kind;
   /* A submission's command buffers (none for a signal-only submission, such
    * as vkQueueWaitIdle's). */
   struct ps5vk_queue_batch batch;
   /* A submission's syncs to signal, or a flip's semaphores to wait for. */
   uint32_t sync_count;
   struct vk_sync **syncs;
   /* A flip's VideoOut handle, buffer and marker (ps5vk_queue_flip). */
   int video;
   uint32_t buffer_index;
   int64_t marker;
};

static struct ps5vk_queue_job *
ps5vk_queue_job_alloc(enum ps5vk_queue_job_kind kind, uint32_t command_buffer_count,
                      uint32_t sync_count)
{
   const size_t bytes = sizeof(struct ps5vk_queue_job) +
                        (size_t)command_buffer_count * sizeof(struct vk_command_buffer *) +
                        (size_t)sync_count * sizeof(struct vk_sync *);
   struct ps5vk_queue_job *const job = calloc(1, bytes);
   if (job == NULL)
      return NULL;
   job->kind = kind;
   struct vk_command_buffer **const command_buffers = (struct vk_command_buffer **)(job + 1);
   job->batch.command_buffer_count = command_buffer_count;
   job->batch.command_buffers = command_buffers;
   job->sync_count = sync_count;
   job->syncs = (struct vk_sync **)(command_buffers + command_buffer_count);
   return job;
}

static void
ps5vk_queue_run_job(struct ps5vk_queue *queue, struct ps5vk_queue_job *job)
{
   struct ps5vk_device *const device = container_of(queue->vk.base.device, struct ps5vk_device, vk);
   if (job->kind == PS5VK_QUEUE_JOB_SUBMIT) {
      const uint64_t started = queue->profile.enabled ? os_time_get_nano() : 0;
      if (job->batch.command_buffer_count != 0 && !vk_queue_is_lost(&queue->vk)) {
         const VkResult result = ps5vk_queue_run(queue, &job->batch);
         /* The application learns of a failure from the next call that checks
          * the device (Mesa's fence waits and submits do), so a failure that did
          * not lose the queue already does now. */
         if (result != VK_SUCCESS && !vk_queue_is_lost(&queue->vk)) {
            ps5vk_lost_dbg(__FILE__, __LINE__);
            vk_queue_set_lost(&queue->vk, "an asynchronous submission failed: %d", (int)result);
         }
      }
      /* Signalled even after a failure, so no waiter blocks for good; the lost
       * device answers the wait. */
      for (uint32_t i = 0; i < job->sync_count; i++)
         vk_sync_signal(&device->vk, job->syncs[i], 0);
      if (queue->profile.enabled)
         queue->profile.queue_ns += os_time_get_nano() - started;
      return;
   }
   for (uint32_t i = 0; i < job->sync_count; i++) {
      const VkResult result =
         vk_sync_wait(&device->vk, job->syncs[i], 0, VK_SYNC_WAIT_COMPLETE,
                      os_time_get_absolute_timeout(PS5VK_ASYNC_PRESENT_WAIT_NS));
      if (result == VK_SUCCESS)
         vk_sync_reset(&device->vk, job->syncs[i]);
   }
   if (!vk_queue_is_lost(&queue->vk))
      (void)ps5vk_queue_flip(queue, job->video, job->buffer_index, job->marker, false);
}

static int
ps5vk_queue_worker(void *data)
{
   struct ps5vk_queue *const queue = data;
   mtx_lock(&queue->jobs_lock);
   for (;;) {
      while (list_is_empty(&queue->jobs) && !queue->worker_exit)
         cnd_wait(&queue->jobs_changed, &queue->jobs_lock);
      if (list_is_empty(&queue->jobs))
         break;
      struct ps5vk_queue_job *const job =
         list_first_entry(&queue->jobs, struct ps5vk_queue_job, link);
      mtx_unlock(&queue->jobs_lock);
      /* pcsx2-vk (vk-285-87): where the worker runs its jobs, for the profile. */
      int cpu = sceKernelGetCurrentCpu();
      if (cpu >= 0 && cpu < 16)
         queue->worker_cpus[cpu]++;
      ps5vk_queue_run_job(queue, job);
      cpu = sceKernelGetCurrentCpu();
      if (cpu >= 0 && cpu < 16)
         queue->worker_cpus[cpu]++;
      mtx_lock(&queue->jobs_lock);
      list_del(&job->link);
      queue->jobs_queued--;
      cnd_broadcast(&queue->jobs_changed);
      free(job);
   }
   mtx_unlock(&queue->jobs_lock);
   return 0;
}

/* Queues a job, starting the worker the first time; waits for a free slot. */
static VkResult
ps5vk_queue_enqueue(struct ps5vk_queue *queue, struct ps5vk_queue_job *job)
{
   mtx_lock(&queue->jobs_lock);
   if (!queue->worker_started) {
      queue->worker_exit = false;
      if (thrd_create(&queue->worker, ps5vk_queue_worker, queue) != thrd_success) {
         mtx_unlock(&queue->jobs_lock);
         free(job);
         return vk_errorf(queue, VK_ERROR_OUT_OF_HOST_MEMORY,
                          "the queue's worker thread could not be started");
      }
      queue->worker_started = true;
   }
   const uint64_t started = queue->profile.enabled ? os_time_get_nano() : 0;
   while (queue->jobs_queued >= PS5VK_ASYNC_MAX_JOBS)
      cnd_wait(&queue->jobs_changed, &queue->jobs_lock);
   if (queue->profile.enabled)
      p_atomic_add(&queue->profile.throttle_ns, os_time_get_nano() - started);
   list_addtail(&job->link, &queue->jobs);
   queue->jobs_queued++;
   cnd_broadcast(&queue->jobs_changed);
   mtx_unlock(&queue->jobs_lock);
   return VK_SUCCESS;
}

void
ps5vk_queue_drain(struct ps5vk_queue *queue)
{
   if (!queue->jobs_initialized)
      return;
   mtx_lock(&queue->jobs_lock);
   while (queue->jobs_queued != 0)
      cnd_wait(&queue->jobs_changed, &queue->jobs_lock);
   mtx_unlock(&queue->jobs_lock);
}

VkResult
ps5vk_queue_flip_async(struct ps5vk_queue *queue, int video, uint32_t buffer_index,
                       int64_t marker, struct vk_sync *const *waits, uint32_t wait_count)
{
   const uint64_t started = queue->profile.enabled ? os_time_get_nano() : 0;
   struct ps5vk_queue_job *const job = ps5vk_queue_job_alloc(PS5VK_QUEUE_JOB_FLIP, 0, wait_count);
   if (job == NULL)
      return vk_error(queue, VK_ERROR_OUT_OF_HOST_MEMORY);
   job->video = video;
   job->buffer_index = buffer_index;
   job->marker = marker;
   for (uint32_t i = 0; i < wait_count; i++)
      job->syncs[i] = waits[i];
   const VkResult result = ps5vk_queue_enqueue(queue, job);
   if (queue->profile.enabled)
      p_atomic_add(&queue->profile.app_ns, os_time_get_nano() - started);
   return result;
}

static VkResult
ps5vk_queue_submit(struct vk_queue *vk_queue, struct vk_queue_submit *submit)
{
   struct ps5vk_queue *const queue = container_of(vk_queue, struct ps5vk_queue, vk);
   struct vk_device *const device = vk_queue->base.device;
   struct ps5vk_device *const ps5_device = container_of(device, struct ps5vk_device, vk);
   /* pcsx2-vk: the live flag files (PS5VK_LIVE_DIR), for the draws recorded
    * after this submission. */
   ps5vk_device_poll_live(ps5_device);

   const uint64_t started = queue->profile.enabled ? os_time_get_nano() : 0;
   /* The waits run here in either mode: Mesa frees a wait's temporary payload
    * when driver_submit returns. */
   VkResult result = vk_sync_wait_many(device, submit->wait_count, submit->waits,
                                       VK_SYNC_WAIT_COMPLETE, UINT64_MAX);
   if (queue->profile.enabled)
      p_atomic_add(&queue->profile.sync_wait_ns, os_time_get_nano() - started);
   if (result != VK_SUCCESS)
      return result;

   /* pcsx2-vk: asynchronous submission (ps5vk_private.h): the command buffers
    * and the syncs to signal go to the worker, in a job of their own. */
   if (ps5_device->async_submit) {
      /* A submission without command buffers signals at once when nothing is
       * queued: every earlier submission has completed and signalled. */
      if (submit->command_buffer_count == 0 && queue->jobs_initialized) {
         mtx_lock(&queue->jobs_lock);
         const bool idle = queue->jobs_queued == 0;
         mtx_unlock(&queue->jobs_lock);
         if (idle)
            return vk_sync_signal_many(device, submit->signal_count, submit->signals);
      }
      struct ps5vk_queue_job *const job = ps5vk_queue_job_alloc(
         PS5VK_QUEUE_JOB_SUBMIT, submit->command_buffer_count, submit->signal_count);
      if (job == NULL)
         return vk_error(queue, VK_ERROR_OUT_OF_HOST_MEMORY);
      struct vk_command_buffer **const command_buffers =
         (struct vk_command_buffer **)job->batch.command_buffers;
      for (uint32_t i = 0; i < submit->command_buffer_count; i++)
         command_buffers[i] = submit->command_buffers[i];
      for (uint32_t i = 0; i < submit->signal_count; i++) {
         /* Binary syncs only: the physical device lists no timeline type. */
         assert(submit->signals[i].signal_value == 0);
         job->syncs[i] = submit->signals[i].sync;
      }
      result = ps5vk_queue_enqueue(queue, job);
      if (queue->profile.enabled)
         p_atomic_add(&queue->profile.app_ns, os_time_get_nano() - started);
      return result;
   }
   /* A switch from asynchronous submission: the jobs queued before it run
    * first. */
   ps5vk_queue_drain(queue);

   const struct ps5vk_queue_batch batch = {
      .command_buffer_count = submit->command_buffer_count,
      .command_buffers = submit->command_buffers,
   };
   if (submit->command_buffer_count != 0) {
      result = ps5vk_queue_run(queue, &batch);
      if (result != VK_SUCCESS)
         return result;
   }
   const uint64_t signal_started = queue->profile.enabled ? os_time_get_nano() : 0;
   result = vk_sync_signal_many(device, submit->signal_count, submit->signals);
   if (queue->profile.enabled) {
      const uint64_t finished = os_time_get_nano();
      queue->profile.sync_signal_ns += finished - signal_started;
      queue->profile.queue_ns += finished - started;
   }
   return result;
}

/* The flip mode the runner flips with. */
#define PS5VK_FLIP_MODE 1
/* The runner's flip wait: up to 200 vblanks. */
#define PS5VK_FLIP_WAITS 200
/* sceVideoOutGetFlipStatus fills 16 64-bit words; the fourth is the marker of
 * the latest flip shown. */
#define PS5VK_FLIP_STATUS_WORDS 16
#define PS5VK_FLIP_STATUS_MARKER 3

/* Waits, a vblank at a time as the runner waits, until VideoOut's flip status
 * reaches marker; VK_TIMEOUT when PS5VK_FLIP_WAITS vblanks pass first. */
static VkResult
ps5vk_queue_flip_wait(int video, int64_t marker)
{
   if (marker <= 0)
      return VK_SUCCESS;
   uint64_t status[PS5VK_FLIP_STATUS_WORDS];
   for (unsigned wait = 0; wait < PS5VK_FLIP_WAITS; wait++) {
      if (sceVideoOutGetFlipStatus(video, status) == 0 &&
          (int64_t)status[PS5VK_FLIP_STATUS_MARKER] >= marker)
         return VK_SUCCESS;
      sceVideoOutWaitVblank(video);
   }
   return VK_TIMEOUT;
}

/* A flip in a stream of its own, as run pid 134 presented (c1-present): the
 * previous flip first confirmed shown, so at most one flip is ever pending and
 * a buffer's flip stream is never rewritten while it may be read; then this one
 * submitted, through the suspend point, from its buffer's stream ahead of the
 * marker. With wait, it returns once VideoOut's flip status reaches marker, as
 * every present did until pcsx2-vk. Without, it returns at once: the flip
 * happens at the next vblank, and a submission that renders into the buffer
 * still on screen starts with that buffer's wait packet (ps5vk_queue_run), so
 * the GPU holds it until the display has left the buffer. That frees the
 * presenting thread for the vblank a synchronous present spent waiting: PCSX2's
 * GS thread spent ~16.8 ms of every 20 ms PAL frame here. */
/* pcsx2-vk (vk-285-56): the submission latency probe (the live flag
 * vk_dcbprobe). Between two frames, on the thread that submits, empty steps --
 * the colour barrier and the completion marker, nothing else -- each timed
 * from sceAgcDriverSubmitDcb to the marker: one at a time without the suspend
 * point, one at a time with it, and two at a time (the second's marker). On
 * the PS5 Pro a step took about a millisecond; on the original PS5 at firmware
 * 4.03 every step took about a vblank, whatever it held. */
#define PS5VK_DCB_PROBE_RUNS 12
UNUSED static uint64_t
ps5vk_queue_dcb_probe_one(struct ps5vk_queue *queue, uint32_t *stream, uint32_t *marker,
                          unsigned count, bool suspend)
{
   uint32_t value = 0;
   uint32_t *words[2];
   uint32_t word_counts[2];
   for (unsigned i = 0; i < count; i++) {
      uint32_t *const start = stream + i * 64;
      struct ps5vk_agc_command_buffer command = {
         .bottom = start, .top = start + 64, .up = start, .down = start + 64,
         .callback = (uintptr_t)ps5vk_agc_out_of_space,
      };
      queue->marker_value = queue->marker_value == UINT32_MAX ? 1 : queue->marker_value + 1;
      value = queue->marker_value;
      if (!sceAgcCbReleaseMem(&command, PS5VK_BARRIER_EVENT, PS5VK_BARRIER_CONTROL, 1, 0, NULL, 0, 0,
                              0, 1, 0, 0) ||
          !sceAgcCbReleaseMem(&command, PS5VK_COMPLETION_EVENT, PS5VK_COMPLETION_CONTROL, 0, 0, marker,
                              1, value, 0, 0, 0, 0))
         return 0;
      words[i] = start;
      word_counts[i] = (uint32_t)(command.up - start);
      ps5vk_flush_cpu_cache(start, word_counts[i] * sizeof(uint32_t));
   }
   *marker = 0;
   ps5vk_flush_cpu_cache(marker, sizeof(*marker));
   const uint64_t t0 = os_time_get_nano();
   for (unsigned i = 0; i < count; i++) {
      struct ps5vk_agc_submit_description description = {.words = words[i], .word_count = word_counts[i]};
      if (sceAgcDriverSubmitDcb(&description) != 0)
         return 0;
      if (suspend)
         (void)sceAgcSuspendPoint();
   }
   for (;;) {
      ps5vk_flush_cpu_cache(marker, sizeof(*marker));
      if (*marker == value)
         return os_time_get_nano() - t0;
      if (os_time_get_nano() - t0 > UINT64_C(200000000))
         return UINT64_MAX;
      _mm_pause();
   }
}

static int
ps5vk_queue_dcb_probe_compare(const void *a, const void *b)
{
   const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
   return x < y ? -1 : x > y;
}

/* pcsx2-vk (vk-285-58): the register-load probe, run with the submission probe:
 * what the command processor takes for the per-draw register tables. One step
 * holds `loads` copies of one load: an indirect context-register table of 16
 * records (CB_BLEND_RED..ALPHA four times over -- every draw that reads the
 * blend constants writes them itself), the same writes as direct
 * SET_CONTEXT_REG packets, or an indirect SH-register table of 16 records (the
 * pixel stage's user data, which every draw writes). The table lies in the
 * submission buffer, which the GPU reads as it reads the command buffers'
 * tables. */
#define PS5VK_PROBE_TABLE_WORD 0x60000u
UNUSED static uint64_t
ps5vk_queue_probe_loads(struct ps5vk_queue *queue, uint32_t *stream, uint32_t *marker, int kind,
                        unsigned loads)
{
   struct ps5vk_agc_register *const table =
      (struct ps5vk_agc_register *)(stream + PS5VK_PROBE_TABLE_WORD);
   for (unsigned i = 0; i < 16; i++)
      table[i] = (struct ps5vk_agc_register){
         .offset = kind == 2 ? (uint16_t)(0x0c + i) : (uint16_t)(0x105 + (i & 3)), .value = 0};
   ps5vk_flush_cpu_cache(table, 16 * sizeof(*table));
   /* vk-285-58: a 128-record context table (kind 3), the four blend constants
    * 32 times over, for what each record costs on top of the load. */
   struct ps5vk_agc_register *const long_table =
      (struct ps5vk_agc_register *)(stream + PS5VK_PROBE_TABLE_WORD + 0x100);
   if (kind == 3) {
      for (unsigned i = 0; i < 128; i++)
         long_table[i] = (struct ps5vk_agc_register){.offset = (uint16_t)(0x105 + (i & 3)), .value = 0};
      ps5vk_flush_cpu_cache(long_table, 128 * sizeof(*long_table));
   }
   /* vk-285-58: the in-stream colour barrier (kind 4), back to back, each with
    * its own fence value, as a draw records it; the fence starts cleared, as
    * every step does (ps5vk_queue_run_step). */
   struct ps5vk_device *const device = container_of(queue->vk.base.device, struct ps5vk_device, vk);
   uint32_t *const fence = device->gpu_fence.address;
   if (kind == 4) {
      if (fence == NULL || device->gpu_wait_rescued)
         return 0;
      fence[0] = 0;
      fence[1] = 0;
      ps5vk_flush_cpu_cache(fence, 2 * sizeof(*fence));
   }
   uint32_t *const limit = stream + PS5VK_PROBE_TABLE_WORD - 64;
   struct ps5vk_agc_command_buffer command = {
      .bottom = stream, .top = limit, .up = stream, .down = limit,
      .callback = (uintptr_t)ps5vk_agc_out_of_space,
   };
   queue->marker_value = queue->marker_value == UINT32_MAX ? 1 : queue->marker_value + 1;
   const uint32_t value = queue->marker_value;
   if (!sceAgcCbReleaseMem(&command, PS5VK_BARRIER_EVENT, PS5VK_BARRIER_CONTROL, 1, 0, NULL, 0, 0, 0,
                           1, 0, 0))
      return 0;
   for (unsigned l = 0; l < loads && command.up + 32 < limit; l++) {
      if (kind == 0) {
         if (!sceAgcDcbSetCxRegistersIndirect(&command, table, 16))
            return 0;
      } else if (kind == 1) {
         for (unsigned r = 0; r < 4; r++) {
            uint32_t *const w = command.up;
            w[0] = UINT32_C(0xC0046900); /* SET_CONTEXT_REG, four values */
            w[1] = 0x105;
            w[2] = w[3] = w[4] = w[5] = 0;
            command.up += 6;
         }
      } else if (kind == 3) {
         if (!sceAgcDcbSetCxRegistersIndirect(&command, long_table, 128))
            return 0;
      } else if (kind == 4) {
         ps5vk_encode_gpu_barrier(command.up, (uint64_t)(uintptr_t)fence, l + 1, 0, false);
         command.up += PS5VK_GPU_BARRIER_WORDS;
      } else {
         if (!sceAgcDcbSetShRegistersIndirect(&command, table, 16))
            return 0;
      }
   }
   if (!sceAgcCbReleaseMem(&command, PS5VK_COMPLETION_EVENT, PS5VK_COMPLETION_CONTROL, 0, 0, marker, 1,
                           value, 0, 0, 0, 0) ||
       command.up > limit)
      return 0;
   const uint32_t word_count = (uint32_t)(command.up - stream);
   ps5vk_flush_cpu_cache(stream, word_count * sizeof(uint32_t));
   *marker = 0;
   ps5vk_flush_cpu_cache(marker, sizeof(*marker));
   struct ps5vk_agc_submit_description description = {.words = stream, .word_count = word_count};
   const uint64_t t0 = os_time_get_nano();
   if (sceAgcDriverSubmitDcb(&description) != 0)
      return 0;
   for (;;) {
      ps5vk_flush_cpu_cache(marker, sizeof(*marker));
      if (*marker == value)
         return os_time_get_nano() - t0;
      if (os_time_get_nano() - t0 > UINT64_C(500000000)) {
         /* A barrier's wait that never passed would hold the GPU for good:
          * release every wait, as the queue's rescue does, and let the step
          * finish before the frames go on. */
         if (kind == 4) {
            fence[0] = PS5VK_GPU_FENCE_RELEASED;
            fence[1] = 0;
            ps5vk_flush_cpu_cache(fence, 2 * sizeof(*fence));
            const uint64_t released = os_time_get_nano();
            while (os_time_get_nano() - released < UINT64_C(200000000)) {
               ps5vk_flush_cpu_cache(marker, sizeof(*marker));
               if (*marker == value)
                  break;
               _mm_pause();
            }
         }
         return UINT64_MAX;
      }
      _mm_pause();
   }
}

/* pcsx2-vk (vk-285-59): the barrier probe. One step of `count` in-stream
 * colour barriers (PS5VK_GPU_BARRIER_*) back to back, each with its own fence
 * value, timed from the submission to the completion marker; variant 0 is the
 * barrier a draw records with the given poll interval, 1 its RELEASE_MEM alone,
 * 2 its wait alone on a value the fence already holds, 3 the barrier with the
 * wait on the ME instead of the PFP. vk-285-58 put 300 barriers at ~16.7 ms. */
static uint64_t
ps5vk_queue_probe_barriers(struct ps5vk_queue *queue, uint32_t *stream, uint32_t *marker,
                           unsigned count, uint32_t poll, int variant)
{
   struct ps5vk_device *const device = container_of(queue->vk.base.device, struct ps5vk_device, vk);
   uint32_t *const fence = device->gpu_fence.address;
   if (fence == NULL || device->gpu_wait_rescued)
      return 0;
   fence[0] = 0;
   fence[1] = 0;
   ps5vk_flush_cpu_cache(fence, 2 * sizeof(*fence));
   uint32_t *const limit = stream + PS5VK_PROBE_TABLE_WORD - 64;
   struct ps5vk_agc_command_buffer command = {
      .bottom = stream, .top = limit, .up = stream, .down = limit,
      .callback = (uintptr_t)ps5vk_agc_out_of_space,
   };
   queue->marker_value = queue->marker_value == UINT32_MAX ? 1 : queue->marker_value + 1;
   const uint32_t value = queue->marker_value;
   if (!sceAgcCbReleaseMem(&command, PS5VK_BARRIER_EVENT, PS5VK_BARRIER_CONTROL, 1, 0, NULL, 0, 0, 0,
                           1, 0, 0))
      return 0;
   for (unsigned l = 0; l < count && command.up + 32 < limit; l++) {
      uint32_t barrier[PS5VK_GPU_BARRIER_WORDS];
      ps5vk_encode_gpu_barrier(barrier, (uint64_t)(uintptr_t)fence, l + 1, poll, false);
      if (variant == 1) {
         memcpy(command.up, barrier, 8 * sizeof(uint32_t));
         command.up += 8;
      } else if (variant == 2) {
         barrier[12] = 0;
         memcpy(command.up, barrier + 8, 9 * sizeof(uint32_t));
         command.up += 9;
      } else {
         if (variant == 3)
            barrier[9] &= ~UINT32_C(0x100);
         memcpy(command.up, barrier, sizeof(barrier));
         command.up += PS5VK_GPU_BARRIER_WORDS;
      }
   }
   if (!sceAgcCbReleaseMem(&command, PS5VK_COMPLETION_EVENT, PS5VK_COMPLETION_CONTROL, 0, 0, marker, 1,
                           value, 0, 0, 0, 0) ||
       command.up > limit)
      return 0;
   const uint32_t word_count = (uint32_t)(command.up - stream);
   ps5vk_flush_cpu_cache(stream, word_count * sizeof(uint32_t));
   *marker = 0;
   ps5vk_flush_cpu_cache(marker, sizeof(*marker));
   struct ps5vk_agc_submit_description description = {.words = stream, .word_count = word_count};
   const uint64_t t0 = os_time_get_nano();
   if (sceAgcDriverSubmitDcb(&description) != 0)
      return 0;
   for (;;) {
      ps5vk_flush_cpu_cache(marker, sizeof(*marker));
      if (*marker == value)
         return os_time_get_nano() - t0;
      if (os_time_get_nano() - t0 > UINT64_C(500000000)) {
         /* Release every wait, as the queue's rescue does, so a wait that
          * never passed does not hold the GPU. */
         fence[0] = PS5VK_GPU_FENCE_RELEASED;
         fence[1] = 0;
         ps5vk_flush_cpu_cache(fence, 2 * sizeof(*fence));
         const uint64_t released = os_time_get_nano();
         while (os_time_get_nano() - released < UINT64_C(200000000)) {
            ps5vk_flush_cpu_cache(marker, sizeof(*marker));
            if (*marker == value)
               break;
            _mm_pause();
         }
         return UINT64_MAX;
      }
      _mm_pause();
   }
}

static void
ps5vk_queue_dcb_probe(struct ps5vk_queue *queue)
{
   uint32_t *const stream = queue->submission.address;
   const size_t last = queue->submission.bytes / sizeof(uint32_t) - 1;
   uint32_t *const marker = stream + last;
   /* vk-285-59: every run measured first, printed after, so no file write
    * falls between two runs (vk-285-58's first runs of each kind waited a
    * vblank). */
   static const struct {
      const char *name;
      unsigned count;
      uint32_t poll;
      int variant;
   } runs[] = {
      {"1 barrier, PFP wait", 1, 0x40, 0},
      {"1 barrier, ME wait", 1, 0x40, 3},
      {"30 barriers, ME wait", 30, 0x40, 3},
      {"300 barriers, ME wait", 300, 0x40, 3},
      {"300 barriers, ME wait, poll 4", 300, 4, 3},
      {"300 barriers, PFP wait", 300, 0x40, 0},
      {"300 RELEASE_MEM alone", 300, 0x40, 1},
      {"empty step", 0, 0x40, 1},
   };
   enum { RUNS = sizeof(runs) / sizeof(runs[0]), REPEATS = 8 };
   uint64_t ns[RUNS][REPEATS];
   for (unsigned r = 0; r < RUNS; r++)
      for (unsigned k = 0; k < REPEATS; k++)
         ns[r][k] = ps5vk_queue_probe_barriers(queue, stream, marker, runs[r].count, runs[r].poll,
                                               runs[r].variant);
   for (unsigned r = 0; r < RUNS; r++) {
      char list[REPEATS * 12] = {0};
      size_t used = 0;
      uint64_t sorted[REPEATS];
      for (unsigned k = 0; k < REPEATS; k++) {
         sorted[k] = ns[r][k];
         used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%.3f", k ? " " : "",
                                  ns[r][k] == UINT64_MAX ? -1.0 : (double)ns[r][k] / 1e6);
         if (used >= sizeof(list))
            used = sizeof(list) - 1;
      }
      qsort(sorted, REPEATS, sizeof(sorted[0]), ps5vk_queue_dcb_probe_compare);
      fprintf(stderr,
              "[ps5vk] barrier probe, %s: min %.3f ms (%.2f us each), median %.3f ms; each: %s\n",
              runs[r].name, (double)sorted[0] / 1e6,
              (double)sorted[0] / 1e3 / runs[r].count, (double)sorted[REPEATS / 2] / 1e6, list);
   }
   fflush(stderr);
}

VkResult
ps5vk_queue_flip(struct ps5vk_queue *queue, int video, uint32_t buffer_index, int64_t marker,
                 bool wait)
{
   {
      /* pcsx2-vk (vk-285-56): the probe, between the frame and its flip. */
      struct ps5vk_device *const probe_device =
         container_of(queue->vk.base.device, struct ps5vk_device, vk);
      if (probe_device->dcb_probe_pending) {
         probe_device->dcb_probe_pending = false;
         ps5vk_queue_dcb_probe(queue);
      }
   }
   const uint64_t started = queue->profile.enabled ? os_time_get_nano() : 0;
   if (buffer_index >= ps5vk_swapchain_images()) {
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "a flip of buffer %u of %u", buffer_index,
                               ps5vk_swapchain_images());
   }
   if (ps5vk_queue_flip_wait(video, marker - 1) != VK_SUCCESS) {
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk,
                               "flip %" PRId64 " did not reach VideoOut within %d vblanks",
                               marker - 1, PS5VK_FLIP_WAITS);
   }
   uint32_t *const buffer = queue->submission.address;
   const size_t last = queue->submission.bytes / sizeof(uint32_t) - 1;
   uint32_t *const stream =
      buffer + last - PS5VK_FLIP_STREAMS_WORDS + buffer_index * PS5VK_FLIP_STREAM_WORDS;
   const size_t capacity = PS5VK_FLIP_STREAM_WORDS - 1;
   struct ps5vk_agc_command_buffer command = {
      .bottom = stream,
      .top = stream + capacity,
      .up = stream,
      .down = stream + capacity,
      .callback = (uintptr_t)ps5vk_agc_out_of_space,
   };
   if (!sceAgcDcbSetFlip(&command, (uint32_t)video, (int)buffer_index, PS5VK_FLIP_MODE, marker) ||
       command.up > command.top) {
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "the AGC helper did not write the flip of buffer %u",
                               buffer_index);
   }
   const uint32_t word_count = (uint32_t)(command.up - command.bottom);
   /* A flip is a stream of its own in the same buffer: the capture reads this
    * count with the words (ps5vk_debug_last_submission) -- and it is the
    * submission the step list has to report, or a capture of a flip logs the
    * previous draw's step: the draw's length over the flip's words, which is
    * 104 words over 64 for c1-triangle and 40 words of the draw's own buffer
    * behind them (2026-09-20). */
   queue->last_words = word_count;
   queue->last_stream = stream;
   queue->step_count = 1;
   queue->steps[0].stream = stream;
   queue->steps[0].words = word_count;
   ps5vk_flush_cpu_cache(stream, word_count * sizeof(uint32_t));

   struct ps5vk_agc_submit_description description = {
      .words = stream,
      .word_count = word_count,
   };
   int32_t result = sceAgcDriverSubmitDcb(&description);
   if (result != 0) {
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "sceAgcDriverSubmitDcb failed for a flip: 0x%08x",
                               (unsigned)result);
   }
   result = sceAgcSuspendPoint();
   if (result != 0) {
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "sceAgcSuspendPoint failed after a flip: 0x%08x",
                               (unsigned)result);
   }

   if (wait && ps5vk_queue_flip_wait(video, marker) != VK_SUCCESS) {
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk,
                               "flip %" PRId64 " of buffer %u did not reach VideoOut within %d "
                               "vblanks", marker, buffer_index, PS5VK_FLIP_WAITS);
   }

   struct ps5vk_queue_profile *const p = &queue->profile;
   if (p->enabled) {
      const uint64_t now = os_time_get_nano();
      p->frames++;
      p->flip_ns += now - started;
      if (p->since == 0 || now - p->since >= UINT64_C(10000000000)) {
         if (p->since != 0) {
            const double ms = 1.0 / ((double)p->frames * 1000000.0);
            fprintf(stderr, "[ps5vk] profile frames=%" PRIu64 " steps/frame=%.2f "
                    "queue_ms=%.3f flush_ms=%.3f gpu_ms=%.3f flip_ms=%.3f "
                    "flush_MiB/frame=%.2f copy_ms=%.3f sync_wait_ms=%.3f sync_signal_ms=%.3f "
                    "app_ms=%.3f throttle_ms=%.3f table_flush_ms=%.3f table_flush_KiB/frame=%.1f\n",
                    p->frames,
                    (double)p->steps / p->frames, p->queue_ns * ms, p->flush_ns * ms,
                    p->gpu_ns * ms, p->flip_ns * ms,
                    (double)p->flush_bytes / (p->frames * 1048576.0),
                    p->copy_ns * ms, p->sync_wait_ns * ms, p->sync_signal_ns * ms,
                    p->app_ns * ms, p->throttle_ns * ms, p->table_flush_ns * ms,
                    (double)p->table_flush_bytes / (p->frames * 1024.0));
            /* pcsx2-vk: the split records per frame, by kind. */
            static const char *const kind_names[PS5VK_SPLIT_KIND_COUNT] = {
               "sync", "sample", "sample_depth", "depth_end", "compute", "copy", "fill",
               "clear", "blit", "resolve", "upload", "image_copy", "query", "event"};
            char kinds[512];
            size_t used = 0;
            kinds[0] = '\0';
            for (unsigned kind = 0; kind < PS5VK_SPLIT_KIND_COUNT && used < sizeof(kinds); kind++) {
               if (p->split_kinds[kind] == 0)
                  continue;
               const int wrote = snprintf(kinds + used, sizeof(kinds) - used, " %s=%.2f",
                                          kind_names[kind],
                                          (double)p->split_kinds[kind] / p->frames);
               if (wrote > 0)
                  used += (size_t)wrote;
            }
            fprintf(stderr, "[ps5vk] splits/frame%s", used != 0 ? kinds : " none");
            /* pcsx2-vk (vk-285-39): clears that ran on the GPU, which split nothing. */
            if (p->gpu_clears != 0)
               fprintf(stderr, " (gpu clears/frame=%.2f)", (double)p->gpu_clears / p->frames);
            /* pcsx2-vk (vk-285-71): image copies that moved whole tiles. */
            if (p->tile_copies != 0)
               fprintf(stderr, " (whole-tile copies/frame=%.2f, tiles/frame=%.1f)",
                       (double)p->tile_copies / p->frames, (double)p->tile_copy_tiles / p->frames);
            fprintf(stderr, "\n");
            /* pcsx2-vk (vk-285-113): the readbacks the CPU copied out of images. */
            if (p->readbacks != 0)
               fprintf(stderr,
                       "[ps5vk] readbacks/frame=%.2f (block copies %.2f, MiB/frame=%.2f, "
                       "ms/frame=%.3f, %.2f ms per MiB) mode=%s eviction=%s\n",
                       (double)p->readbacks / p->frames, (double)p->readback_detiled / p->frames,
                       (double)p->readback_bytes / (p->frames * 1048576.0), p->readback_ns * ms,
                       p->readback_bytes != 0 ? (double)p->readback_ns / 1e6 /
                                                   ((double)p->readback_bytes / 1048576.0)
                                              : 0.0,
                       container_of(queue->vk.base.device, struct ps5vk_device, vk)->slow_readback
                          ? "slow"
                          : "fast",
                       ps5vk_flush_cpu_cache_opt() ? "clflushopt" : "clflush");
            /* pcsx2-vk: what the sample splits sampled (ps5vk_private.h). */
            struct ps5vk_device *const device =
               container_of(queue->vk.base.device, struct ps5vk_device, vk);
            for (uint32_t n = 0; n < device->sample_split_note_count; n++) {
               const struct ps5vk_sample_split_note *const note = &device->sample_split_notes[n];
               fprintf(stderr,
                       "[ps5vk]   sampled set %u binding %u type %u %ux%u fmt %u (%" PRIu64
                       " B) vs target entry %" PRIu64 " B%s: %.2f/frame (e.g. stage 0x%x000)\n",
                       note->set, note->binding, note->type, note->width, note->height, note->format,
                       note->image_bytes, note->target_bytes,
                       note->current ? " (attachment of the rendering)" : "",
                       (double)note->count / p->frames, note->pixel_code);
            }
            device->sample_split_note_count = 0;
            /* pcsx2-vk: the in-stream barriers recorded (PS5VK_GPU_BARRIER_*)
             * and the live flags' state. */
            if (device->gpu_fence.address != NULL || device->breadcrumbs.address != NULL)
               fprintf(stderr,
                       "[ps5vk] gpu_barriers/frame=%.2f (depth ends %.2f, depth samples %.2f) barrier=%s "
                       "breadcrumbs=%s rescues=%u eviction=%s war_drains/frame=%.2f war=%s\n",
                       (double)device->gpu_barriers / p->frames,
                       (double)device->depth_barriers / p->frames,
                       (double)device->depth_sample_barriers / p->frames,
                       device->gpu_wait ? "on" : "off",
                       device->breadcrumbs.address != NULL && device->breadcrumbs_on ? "on" : "off",
                       queue->gpu_fence_rescues, device->target_eviction_off ? "off" : "on",
                       (double)device->war_drains / p->frames,
                       device->war_barrier && !device->war_off ? "on" : "off");
            /* pcsx2-vk (2026-11-15): how many of those barriers ended a compute
             * dispatch (ps5vk_private.h, compute_barrier_off). */
            if (device->compute_barriers != 0)
               fprintf(stderr, "[ps5vk] compute_barriers/frame=%.2f (one after each dispatch)\n",
                       (double)device->compute_barriers / p->frames);
            /* pcsx2-vk (vk-285-72): uploads into row-layout images that ran as
             * CP DMA in the stream (ps5vk_private.h, gpu_uploads). */
            if (device->gpu_upload_count != 0)
               fprintf(stderr,
                       "[ps5vk] gpu_uploads/frame=%.2f (KiB/frame=%.1f, dma packets/frame=%.1f, "
                       "barriers/frame=%.2f)\n",
                       (double)device->gpu_upload_count / p->frames,
                       (double)device->gpu_upload_bytes / 1024.0 / p->frames,
                       (double)device->gpu_upload_packets / p->frames,
                       (double)device->gpu_upload_barriers / p->frames);
            /* pcsx2-vk: where the marker waits saw the steps complete, how late
             * at most, and the display steps (ps5vk_queue_run_step). */
            fprintf(stderr,
                    "[ps5vk] waits/frame spin=%.2f fast=%.2f short=%.2f long=%.2f late_ms<=%.3f "
                    "display_steps/frame=%.2f display_ms=%.3f late_display/frame=%.2f "
                    "late_display_wait=%s fast_poll=%s\n",
                    (double)p->wait_phases[PS5VK_WAIT_SPIN] / p->frames,
                    (double)p->wait_phases[PS5VK_WAIT_FAST] / p->frames,
                    (double)p->wait_phases[PS5VK_WAIT_SHORT] / p->frames,
                    (double)p->wait_phases[PS5VK_WAIT_LONG] / p->frames, p->late_ns * ms,
                    (double)p->display_steps / p->frames, p->display_step_ns * ms,
                    (double)p->display_late / p->frames, device->late_display_wait ? "on" : "off",
                    device->fast_poll ? "on" : "off");
         }
         {
            /* pcsx2-vk (vk-285-58): what the draws programmed and how
             * (ps5vk_private.h, reg_cache). */
            struct ps5vk_device *const device =
               container_of(queue->vk.base.device, struct ps5vk_device, vk);
            if (p->since != 0 && p->frames != 0)
               fprintf(stderr,
                       "[ps5vk] registers/frame draws=%.0f cx=%.1f->%.1f sh=%.1f->%.1f "
                       "uc=%.1f->%.1f loads=%.1f direct_words=%.1f cache=%s context=%s\n",
                       (double)device->reg_draws / p->frames,
                       (double)device->reg_cx_in / p->frames, (double)device->reg_cx_out / p->frames,
                       (double)device->reg_sh_in / p->frames, (double)device->reg_sh_out / p->frames,
                       (double)device->reg_uc_in / p->frames, (double)device->reg_uc_out / p->frames,
                       (double)device->reg_loads / p->frames,
                       (double)device->reg_direct_words / p->frames,
                       device->reg_cache ? "on" : "off", device->reg_direct ? "direct" : "loads");
            if (p->since != 0 && p->frames != 0)
               fprintf(stderr,
                       "[ps5vk] step_ms <4:%" PRIu64 " <8:%" PRIu64 " <12:%" PRIu64 " <16.7:%" PRIu64
                       " <25:%" PRIu64 " <33.4:%" PRIu64 " more:%" PRIu64 " barrier_wait=%s poll=%u\n",
                       p->step_buckets[0], p->step_buckets[1], p->step_buckets[2],
                       p->step_buckets[3], p->step_buckets[4], p->step_buckets[5],
                       p->step_buckets[6], device->barrier_me ? "ME" : "PFP", device->barrier_poll);
            /* pcsx2-vk (vk-285-86): the recorder's hand-overs and waits. */
            if (p->since != 0 && p->frames != 0)
               ps5vk_record_report(device, p->frames);
            device->reg_draws = 0;
            device->reg_cx_in = device->reg_cx_out = 0;
            device->reg_sh_in = device->reg_sh_out = 0;
            device->reg_uc_in = device->reg_uc_out = 0;
            device->reg_loads = 0;
            device->reg_direct_words = 0;
         }
         container_of(queue->vk.base.device, struct ps5vk_device, vk)->gpu_barriers = 0;
         container_of(queue->vk.base.device, struct ps5vk_device, vk)->depth_barriers = 0;
         container_of(queue->vk.base.device, struct ps5vk_device, vk)->depth_sample_barriers = 0;
         container_of(queue->vk.base.device, struct ps5vk_device, vk)->war_drains = 0;
         container_of(queue->vk.base.device, struct ps5vk_device, vk)->compute_barriers = 0;
         {
            struct ps5vk_device *const device =
               container_of(queue->vk.base.device, struct ps5vk_device, vk);
            device->gpu_upload_count = 0;
            device->gpu_upload_barriers = 0;
            device->gpu_upload_packets = 0;
            device->gpu_upload_bytes = 0;
         }
         *p = (struct ps5vk_queue_profile){.enabled = true, .since = now};
      }
   }
   return VK_SUCCESS;
}

/* An upload into tiled storage (C7): the source is linear, the destination a
 * tiled side, so the region's texels are read row by row from the source's pitch
 * and written one at a time at the place the image's own map gives them. */
void
ps5vk_image_write_execute(const struct ps5vk_memory_copy *copy)
{
   const uint8_t *const source = (const uint8_t *)(uintptr_t)copy->source;
   const uint32_t texel_bytes = copy->destination_texel_bytes;
   ps5vk_flush_cpu_cache(source, (size_t)(copy->source_pitch * (copy->height - 1u) +
                                          (uint64_t)copy->width * texel_bytes));
   uint64_t low = UINT64_MAX, high = 0;
   for (uint32_t row = 0; row < copy->height; row++) {
      const uint8_t *const row_source = source + (uint64_t)row * copy->source_pitch;
      for (uint32_t x = 0; x < copy->width; x++) {
         uint8_t *const destination =
            (uint8_t *)(uintptr_t)ps5vk_image_copy_address(
               &copy->destination_side, (int32_t)(copy->destination_x + x),
               (int32_t)(copy->destination_y + row), texel_bytes, 0);
         low = MIN2(low, (uint64_t)(uintptr_t)destination);
         high = MAX2(high, (uint64_t)(uintptr_t)destination + texel_bytes);
         const uint8_t *const texel = row_source + (uint64_t)x * texel_bytes;
         if (copy->reverse_texel_bytes == 0) {
            memcpy(destination, texel, texel_bytes);
         } else {
            for (uint32_t byte = 0; byte < texel_bytes; byte++)
               destination[byte] = texel[texel_bytes - 1u - byte];
         }
      }
   }
   /* The sampler reads these texels once the words after the split have run. */
   if (low < high)
      ps5vk_flush_cpu_cache((const void *)(uintptr_t)low, (size_t)(high - low));
}

/* The inverse of ps5vk_texel_to_rgba8 for the formats the driver can write a
 * blit *into*: the eight-bit UNORM the resampler produced, encoded as the
 * destination format's texel. Zero means no encode, which the recorded blit
 * refuses by name (ps5vk_image.c); the packed float forms and the two depth
 * formats are that case. The scaling rules are the decode's own read backwards,
 * so a round trip through the two functions returns the byte the frame held. */
static uint32_t
ps5vk_scale8(uint8_t value, uint32_t max)
{
   /* 64 bits wide: a 32-bit channel's maximum overflows a 32-bit product, and
    * the wrap made every 32-bit integer encode zero (round 5's host run,
    * docs/M5_PHASE_C.md). */
   return (uint32_t)(((uint64_t)value * max + 127u) / 255u);
}

/* IEEE binary16, round to nearest even: the decode's ps5vk_half_to_float read
 * backwards for the values a blit carries. */
static uint16_t
ps5vk_float_to_half(float value)
{
   uint32_t bits = 0;
   memcpy(&bits, &value, sizeof(bits));
   const uint32_t sign = (bits >> 16) & 0x8000u;
   const int32_t exponent = (int32_t)((bits >> 23) & 0xffu) - 127 + 15;
   uint32_t mantissa = bits & 0x7fffffu;
   if (((bits >> 23) & 0xffu) == 0xffu)
      return (uint16_t)(sign | 0x7c00u | (mantissa != 0 ? 0x200u : 0u));
   if (exponent >= 0x1f)
      return (uint16_t)(sign | 0x7c00u);
   if (exponent <= 0) {
      if (exponent < -10)
         return (uint16_t)sign;
      mantissa |= 0x800000u;
      const uint32_t shift = (uint32_t)(14 - exponent);
      const uint32_t half = mantissa >> shift;
      const uint32_t round = (mantissa >> (shift - 1u)) & 1u;
      return (uint16_t)(sign | ((half + round) >> 1));
   }
   const uint32_t half = (uint32_t)exponent << 10 | (mantissa >> 13);
   const uint32_t round = (mantissa >> 12) & 1u;
   return (uint16_t)(sign | (half + round));
}

/* channels components of bits bits, little endian, red first: the integer and
 * normalised families' encode, which is ps5vk_integer_to_rgba8 read backwards.
 * Returns the bytes it wrote into texel. */
static uint32_t
ps5vk_rgba8_from_integer(const uint8_t rgba[4], unsigned bits, unsigned channels, bool is_signed,
                         uint8_t texel[16])
{
   const unsigned bytes = bits / 8u;
   memset(texel, 0, 16);
   for (unsigned channel = 0; channel < channels; channel++) {
      uint32_t value = 0;
      if (is_signed)
         value = (uint32_t)(int32_t)ps5vk_scale8(rgba[channel], (1u << (bits - 1u)) - 1u);
      else
         value = ps5vk_scale8(rgba[channel], bits == 32 ? UINT32_MAX : (1u << bits) - 1u);
      memcpy(texel + channel * bytes, &value, bytes);
   }
   return channels * bytes;
}

uint32_t
ps5vk_rgba8_to_texel(VkFormat format, const uint8_t rgba[4], uint8_t texel[16])
{
   memset(texel, 0, 16);
   switch (format) {
   case VK_FORMAT_R8G8B8A8_UNORM:
      memcpy(texel, rgba, 4);
      return 4;
   case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
      texel[0] = rgba[3];
      texel[1] = rgba[2];
      texel[2] = rgba[1];
      texel[3] = rgba[0];
      return 4;
   case VK_FORMAT_B8G8R8A8_UNORM:
      texel[0] = rgba[2];
      texel[1] = rgba[1];
      texel[2] = rgba[0];
      texel[3] = rgba[3];
      return 4;
   case VK_FORMAT_R8G8B8A8_SRGB:
   case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
   case VK_FORMAT_B8G8R8A8_SRGB: {
      /* The byte-reversed B8G8R8A8 form writes the three encoded channels in
       * B, G, R order; the packed A8B8G8R8 one writes its storage's own
       * R, G, B, A order (ps5vk_format.storage_reversed). */
      const bool blue_first = format == VK_FORMAT_B8G8R8A8_SRGB;
      for (unsigned channel = 0; channel < 3; channel++) {
         const float linear = (float)rgba[channel] / 255.0f;
         const float encoded = linear <= 0.0031308f
                                  ? linear * 12.92f
                                  : 1.055f * powf(linear, 1.0f / 2.4f) - 0.055f;
         texel[blue_first ? 2u - channel : channel] =
            (uint8_t)CLAMP((int32_t)floorf(encoded * 255.0f + 0.5f), 0, 255);
      }
      texel[3] = rgba[3];
      return 4;
   }
   case VK_FORMAT_R8_UNORM:
      texel[0] = rgba[0];
      return 1;
   case VK_FORMAT_R8G8_UNORM:
      texel[0] = rgba[0];
      texel[1] = rgba[1];
      return 2;
   case VK_FORMAT_R16_UNORM:
   case VK_FORMAT_R16G16_UNORM:
   case VK_FORMAT_R16G16B16A16_UNORM: {
      const unsigned channels = format == VK_FORMAT_R16_UNORM ? 1u
                               : format == VK_FORMAT_R16G16_UNORM ? 2u
                                                                  : 4u;
      return ps5vk_rgba8_from_integer(rgba, 16, channels, false, texel);
   }
   case VK_FORMAT_R16_SFLOAT:
   case VK_FORMAT_R16G16_SFLOAT:
   case VK_FORMAT_R16G16B16A16_SFLOAT: {
      const unsigned channels = format == VK_FORMAT_R16_SFLOAT ? 1u
                               : format == VK_FORMAT_R16G16_SFLOAT ? 2u
                                                                   : 4u;
      for (unsigned channel = 0; channel < channels; channel++) {
         const uint16_t half = ps5vk_float_to_half((float)rgba[channel] / 255.0f);
         memcpy(texel + channel * 2u, &half, sizeof(half));
      }
      return channels * 2u;
   }
   case VK_FORMAT_R32_SFLOAT:
   case VK_FORMAT_R32G32_SFLOAT:
   case VK_FORMAT_R32G32B32A32_SFLOAT: {
      const unsigned channels = format == VK_FORMAT_R32_SFLOAT ? 1u
                               : format == VK_FORMAT_R32G32_SFLOAT ? 2u
                                                                   : 4u;
      for (unsigned channel = 0; channel < channels; channel++) {
         const float value = (float)rgba[channel] / 255.0f;
         memcpy(texel + channel * 4u, &value, sizeof(value));
      }
      return channels * 4u;
   }
   case VK_FORMAT_R5G6B5_UNORM_PACK16: {
      const uint32_t word = ps5vk_scale8(rgba[0], 31u) << 11 | ps5vk_scale8(rgba[1], 63u) << 5 |
                            ps5vk_scale8(rgba[2], 31u);
      memcpy(texel, &word, 2);
      return 2;
   }
   case VK_FORMAT_A1R5G5B5_UNORM_PACK16: {
      const uint32_t word = (rgba[3] >= 128 ? 1u : 0u) << 15 | ps5vk_scale8(rgba[0], 31u) << 10 |
                            ps5vk_scale8(rgba[1], 31u) << 5 | ps5vk_scale8(rgba[2], 31u);
      memcpy(texel, &word, 2);
      return 2;
   }
   case VK_FORMAT_B4G4R4A4_UNORM_PACK16: {
      const uint32_t word = ps5vk_scale8(rgba[3], 15u) << 12 | ps5vk_scale8(rgba[0], 15u) << 8 |
                            ps5vk_scale8(rgba[1], 15u) << 4 | ps5vk_scale8(rgba[2], 15u);
      memcpy(texel, &word, 2);
      return 2;
   }
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32: {
      const uint32_t word = ps5vk_scale8(rgba[3], 3u) << 30 | ps5vk_scale8(rgba[2], 1023u) << 20 |
                            ps5vk_scale8(rgba[1], 1023u) << 10 | ps5vk_scale8(rgba[0], 1023u);
      memcpy(texel, &word, 4);
      return 4;
   }
   case VK_FORMAT_A2B10G10R10_UINT_PACK32: {
      const uint32_t word = ps5vk_scale8(rgba[3], 3u) << 30 | ps5vk_scale8(rgba[2], 1023u) << 20 |
                            ps5vk_scale8(rgba[1], 1023u) << 10 | ps5vk_scale8(rgba[0], 1023u);
      memcpy(texel, &word, 4);
      return 4;
   }
   /* The integer families, one case a width: the block size alone does not name
    * the component width -- an R8G8 texel is two bytes of *eight* bits each, not
    * one of sixteen -- so each format carries the (bits, channels, signedness)
    * ps5vk_integer_to_rgba8's decode names for it, and the encode is that
    * function read backwards. */
   case VK_FORMAT_R8_UINT:
      return ps5vk_rgba8_from_integer(rgba, 8, 1, false, texel);
   case VK_FORMAT_R8_SINT:
      return ps5vk_rgba8_from_integer(rgba, 8, 1, true, texel);
   case VK_FORMAT_R8G8_UINT:
      return ps5vk_rgba8_from_integer(rgba, 8, 2, false, texel);
   case VK_FORMAT_R8G8_SINT:
      return ps5vk_rgba8_from_integer(rgba, 8, 2, true, texel);
   case VK_FORMAT_R8G8B8A8_UINT:
      return ps5vk_rgba8_from_integer(rgba, 8, 4, false, texel);
   case VK_FORMAT_R8G8B8A8_SINT:
      return ps5vk_rgba8_from_integer(rgba, 8, 4, true, texel);
   case VK_FORMAT_A8B8G8R8_UINT_PACK32:
      return ps5vk_rgba8_from_integer(rgba, 8, 4, false, texel);
   case VK_FORMAT_A8B8G8R8_SINT_PACK32:
      return ps5vk_rgba8_from_integer(rgba, 8, 4, true, texel);
   case VK_FORMAT_R16_UINT:
      return ps5vk_rgba8_from_integer(rgba, 16, 1, false, texel);
   case VK_FORMAT_R16_SINT:
      return ps5vk_rgba8_from_integer(rgba, 16, 1, true, texel);
   case VK_FORMAT_R16G16_UINT:
      return ps5vk_rgba8_from_integer(rgba, 16, 2, false, texel);
   case VK_FORMAT_R16G16_SINT:
      return ps5vk_rgba8_from_integer(rgba, 16, 2, true, texel);
   case VK_FORMAT_R16G16B16A16_UINT:
      return ps5vk_rgba8_from_integer(rgba, 16, 4, false, texel);
   case VK_FORMAT_R16G16B16A16_SINT:
      return ps5vk_rgba8_from_integer(rgba, 16, 4, true, texel);
   case VK_FORMAT_R32_UINT:
      return ps5vk_rgba8_from_integer(rgba, 32, 1, false, texel);
   case VK_FORMAT_R32_SINT:
      return ps5vk_rgba8_from_integer(rgba, 32, 1, true, texel);
   case VK_FORMAT_R32G32_UINT:
      return ps5vk_rgba8_from_integer(rgba, 32, 2, false, texel);
   case VK_FORMAT_R32G32_SINT:
      return ps5vk_rgba8_from_integer(rgba, 32, 2, true, texel);
   case VK_FORMAT_R32G32B32A32_UINT:
      return ps5vk_rgba8_from_integer(rgba, 32, 4, false, texel);
   case VK_FORMAT_R32G32B32A32_SINT:
      return ps5vk_rgba8_from_integer(rgba, 32, 4, true, texel);
   default:
      return 0;
   }
}

uint32_t
ps5vk_rgba8_texel_bytes(VkFormat format)
{
   uint8_t texel[16];
   const uint8_t rgba[4] = {0, 0, 0, 255};
   return ps5vk_rgba8_to_texel(format, rgba, texel);
}

/* One recorded image copy as vk-285-70 and earlier walked it, kept for the live
 * flag vk_texelcopy and for four-sample sides: the runs of the region, each side
 * placed by its own map, moved at the split point. The walk is the one the
 * recording used to do itself, run here instead so that one record holds a
 * whole region -- a four-sample depth image's sixteen-byte texel is one run
 * each, and expanding a 4K copy's 8.3 million runs into records needs more
 * memory than an application has (the console run that found this is in
 * docs/HARDWARE_FINDINGS.md). The run length is PS5VK_TILED_RUN_BYTES
 * (ps5vk_private.h), stepped from the region's first texel. */
static void
ps5vk_image_copy_legacy(const struct ps5vk_memory_copy *copy)
{
   const uint32_t texel_bytes = copy->source_texel_bytes;
   const uint64_t row_bytes = (uint64_t)copy->width * texel_bytes;
   /* Two row-layout sides can copy a whole row at once. Tiled sides keep
    * the measured contiguous run size so no memcpy crosses a tile boundary. */
   const uint64_t run_texels = !copy->source_side.tiled && !copy->destination_side.tiled
                                  ? MAX2(copy->width, 1u)
                                  : MAX2(PS5VK_TILED_RUN_BYTES / texel_bytes, 1u);
   for (uint32_t row = 0; row < copy->height; row++) {
      for (uint64_t at = 0; at < row_bytes; at += run_texels * texel_bytes) {
         const uint64_t run_bytes = MIN2(row_bytes - at, run_texels * texel_bytes);
         const uint64_t source_at = ps5vk_image_copy_address(
            &copy->source_side, copy->source_x + (int32_t)(at / texel_bytes),
            copy->source_y + (int32_t)row, texel_bytes, 0);
         const uint64_t destination_at = ps5vk_image_copy_address(
            &copy->destination_side, copy->destination_x + (uint32_t)(at / texel_bytes),
            copy->destination_y + row, texel_bytes, 0);
         ps5vk_flush_cpu_cache((const void *)(uintptr_t)source_at, (size_t)run_bytes);
         /* pcsx2-vk: the destination's lines leave the cache before the run is
          * written too. A run that starts or ends inside a line merges into the
          * line the CPU holds, and a line a prefetch brought in before the GPU
          * last wrote it would carry stale bytes back to memory with the run --
          * which the targets' eviction around every step used to rule out, and
          * which PS5VK_TARGET_EVICTION=0 leaves to each CPU path (ps5vk_private.h). */
         ps5vk_flush_cpu_cache((const void *)(uintptr_t)destination_at, (size_t)run_bytes);
         if (copy->reverse_texel_bytes == 0) {
            memcpy((void *)(uintptr_t)destination_at, (const void *)(uintptr_t)source_at,
                   (size_t)run_bytes);
         } else {
            /* A readback out of a reversed image: the four bytes of every texel
             * swap as the run moves (ps5vk_format.storage_reversed). */
            const uint8_t *const from = (const uint8_t *)(uintptr_t)source_at;
            uint8_t *const to = (uint8_t *)(uintptr_t)destination_at;
            for (uint64_t texel = 0; texel + texel_bytes <= run_bytes; texel += texel_bytes) {
               for (uint32_t byte = 0; byte < texel_bytes; byte++)
                  to[texel + byte] = from[texel + texel_bytes - 1u - byte];
            }
         }
         /* The source's lines leave the cache again, as the blit's and the
          * resolve's do: a swapchain image is outside the targets' flush
          * (ps5vk_queue_flush_targets), so no CPU path may leave its lines
          * behind for a later read to find stale. */
         ps5vk_flush_cpu_cache((const void *)(uintptr_t)source_at, (size_t)run_bytes);
         ps5vk_flush_cpu_cache((const void *)(uintptr_t)destination_at, (size_t)run_bytes);
      }
   }
}

/* pcsx2-vk (vk-285-71): how many texels, from an x that is a multiple of it, a
 * one-sample side keeps at consecutive addresses -- the rest of the row on a
 * row-layout side, and on a tiled one what its own map says, probed at the
 * first texel: four four-byte or eight two-byte colour texels, but eight
 * one-byte ones (sixteen bytes there hold two rows, ps5vk_tiled_1b_terms), two
 * eight-byte ones, and two of a depth map (a two-by-two block,
 * ps5vk_tiled_depth_offset). The run walk used sixteen bytes' worth for every
 * map and stepped it from the region's first texel wherever that was, so a
 * one-byte or depth copy, or one starting off such a group (an x not a
 * multiple of 4 in RGBA8, which a 3x, 5x or 6x scale's rectangles have), moved
 * texels of the next row or group along with its own (a host check of each
 * map's copies against the map itself, 2026-09-27). Every one of these maps is
 * linear over the bits of x and y (a tile_xor included), so the group at the
 * first texel is the group at every multiple of it. */
static uint32_t
ps5vk_image_copy_group(const struct ps5vk_image_copy_side *side, uint32_t texel_bytes)
{
   if (!side->tiled)
      return UINT32_MAX;
   const uint64_t first = ps5vk_image_copy_address(side, 0, 0, texel_bytes, 0);
   uint32_t group = 1;
   while (group < 64u) {
      bool contiguous = true;
      for (uint32_t texel = group; texel < group * 2u && contiguous; texel++)
         contiguous = ps5vk_image_copy_address(side, (int32_t)texel, 0, texel_bytes, 0) ==
                      first + (uint64_t)texel * texel_bytes;
      if (!contiguous)
         break;
      group *= 2u;
   }
   return group;
}

/* pcsx2-vk (vk-285-71): flushes the memory a rectangle of one side covers from
 * the CPU's caches: the whole 64 KiB tiles it touches on a tiled side, each
 * row's bytes on a row-layout one. */
static void
ps5vk_image_copy_flush_rect(const struct ps5vk_image_copy_side *side, int64_t x, int64_t y,
                            uint32_t width, uint32_t height, uint32_t texel_bytes)
{
   if (!side->tiled) {
      for (uint32_t row = 0; row < height; row++)
         ps5vk_flush_cpu_cache((const void *)(uintptr_t)(side->address +
                                                        (uint64_t)(y + row) * side->row_pitch +
                                                        (uint64_t)x * texel_bytes),
                               (size_t)width * texel_bytes);
      return;
   }
   const int64_t tile_width = side->tile_width, tile_height = side->tile_height;
   for (int64_t tile_y = y / tile_height; tile_y <= (y + height - 1) / tile_height; tile_y++) {
      for (int64_t tile_x = x / tile_width; tile_x <= (x + width - 1) / tile_width; tile_x++) {
         const uint64_t at = ps5vk_image_copy_address(side, (int32_t)(tile_x * tile_width),
                                                      (int32_t)(tile_y * tile_height),
                                                      texel_bytes, 0) &
                             ~(PS5VK_TILE_BYTES - 1u);
         ps5vk_flush_cpu_cache((const void *)(uintptr_t)at, (size_t)PS5VK_TILE_BYTES);
      }
   }
}

/* The runs of part of a one-sample image copy: the rectangle width x height
 * texels at (x, y) inside the region, each side placed by its own map. A run
 * ends where either side's contiguous group ends (ps5vk_image_copy_group), so
 * no memcpy reaches past the texels it names. A rectangle of 16 KiB or more
 * whose tiled sides start on a tile boundary takes its cache flushes whole --
 * both sides' memory before the runs and again after them, the same lines the
 * runs flushed one by one, each with a fence of its own -- and a smaller one
 * keeps the flushes around every run. */
static void
ps5vk_image_copy_runs(const struct ps5vk_memory_copy *copy, uint32_t x, uint32_t y,
                      uint32_t width, uint32_t height, uint32_t source_group,
                      uint32_t destination_group)
{
   const uint32_t texel_bytes = copy->source_texel_bytes;
   const struct ps5vk_image_copy_side *const source = &copy->source_side;
   const struct ps5vk_image_copy_side *const destination = &copy->destination_side;
   const bool whole = (uint64_t)width * height * texel_bytes >= 16384u &&
                      (!source->tiled || (source->address & (PS5VK_TILE_BYTES - 1u)) == 0) &&
                      (!destination->tiled ||
                       (destination->address & (PS5VK_TILE_BYTES - 1u)) == 0);
   const int64_t source_x0 = (int64_t)copy->source_x + x, source_y0 = (int64_t)copy->source_y + y;
   const int64_t destination_x0 = (int64_t)copy->destination_x + x;
   const int64_t destination_y0 = (int64_t)copy->destination_y + y;
   /* pcsx2-vk (vk-285-113): a destination only the CPU reads (ps5vk_private.h,
    * host_only) is not evicted: the CPU reads what it wrote through its own
    * cache. The source's lines are evicted as before. */
   const bool evict_destination = !destination->host_only;
   if (whole) {
      ps5vk_image_copy_flush_rect(source, source_x0, source_y0, width, height, texel_bytes);
      if (evict_destination)
         ps5vk_image_copy_flush_rect(destination, destination_x0, destination_y0, width, height,
                                     texel_bytes);
   }
   for (uint32_t row = y; row < y + height; row++) {
      for (uint32_t column = x; column < x + width;) {
         const int64_t source_x = (int64_t)copy->source_x + column;
         const uint64_t destination_x = (uint64_t)copy->destination_x + column;
         uint32_t texels = x + width - column;
         if (source_group != UINT32_MAX)
            texels = MIN2(texels, source_group - (uint32_t)((uint64_t)source_x % source_group));
         if (destination_group != UINT32_MAX)
            texels = MIN2(texels,
                          destination_group - (uint32_t)(destination_x % destination_group));
         const uint64_t run_bytes = (uint64_t)texels * texel_bytes;
         const uint64_t source_at = ps5vk_image_copy_address(
            source, (int32_t)source_x, copy->source_y + (int32_t)row, texel_bytes, 0);
         const uint64_t destination_at = ps5vk_image_copy_address(
            destination, (uint32_t)destination_x, copy->destination_y + row, texel_bytes, 0);
         /* Both sides' lines leave the cache before the run and again after it,
          * as in ps5vk_image_copy_legacy (the reasons are there). */
         if (!whole) {
            ps5vk_flush_cpu_cache((const void *)(uintptr_t)source_at, (size_t)run_bytes);
            if (evict_destination)
               ps5vk_flush_cpu_cache((const void *)(uintptr_t)destination_at, (size_t)run_bytes);
         }
         if (copy->reverse_texel_bytes == 0) {
            memcpy((void *)(uintptr_t)destination_at, (const void *)(uintptr_t)source_at,
                   (size_t)run_bytes);
         } else {
            const uint8_t *const from = (const uint8_t *)(uintptr_t)source_at;
            uint8_t *const to = (uint8_t *)(uintptr_t)destination_at;
            for (uint64_t texel = 0; texel + texel_bytes <= run_bytes; texel += texel_bytes) {
               for (uint32_t byte = 0; byte < texel_bytes; byte++)
                  to[texel + byte] = from[texel + texel_bytes - 1u - byte];
            }
         }
         if (!whole) {
            ps5vk_flush_cpu_cache((const void *)(uintptr_t)source_at, (size_t)run_bytes);
            if (evict_destination)
               ps5vk_flush_cpu_cache((const void *)(uintptr_t)destination_at, (size_t)run_bytes);
         }
         column += texels;
      }
   }
   if (whole) {
      ps5vk_image_copy_flush_rect(source, source_x0, source_y0, width, height, texel_bytes);
      if (evict_destination)
         ps5vk_image_copy_flush_rect(destination, destination_x0, destination_y0, width, height,
                                     texel_bytes);
   }
}

/* pcsx2-vk (vk-285-71): whether a copy's two sides share one tile map that a
 * whole tile can be moved by: both tiled, colour, one sample, the same element
 * and tile, no packed-mip XOR, no byte swap, and the region's corners on tile
 * corners on both sides. Inside such a tile a texel's swizzled place depends on
 * its place in the tile alone, so the source tile's 0x10000 bytes are the
 * destination tile's. A sixteen-byte element's tile is turned by its block's
 * parity in the grid (ps5vk_tiled_texel_offset), so it is left to the runs. */
static bool
ps5vk_image_copy_tiles_match(const struct ps5vk_memory_copy *copy)
{
   const struct ps5vk_image_copy_side *const source = &copy->source_side;
   const struct ps5vk_image_copy_side *const destination = &copy->destination_side;
   const uint32_t tile_width = source->tile_width;
   const uint32_t tile_height = source->tile_height;
   if (!source->tiled || !destination->tiled || source->depth || destination->depth ||
       source->samples != 1 || destination->samples != 1 || source->element_bytes == 16u ||
       source->element_bytes != destination->element_bytes ||
       copy->source_texel_bytes != source->element_bytes || tile_width == 0 ||
       tile_height == 0 || destination->tile_width != tile_width ||
       destination->tile_height != tile_height || source->tile_xor != 0 ||
       destination->tile_xor != 0 || copy->reverse_texel_bytes != 0 ||
       destination->level_height == 0 || copy->width == 0 || copy->height == 0)
      return false;
   /* The tile holds 0x10000 bytes of texels, nothing else. */
   if ((uint64_t)tile_width * tile_height * source->element_bytes != PS5VK_TILE_BYTES)
      return false;
   return copy->source_x >= 0 && copy->source_y >= 0 &&
          (uint32_t)copy->source_x % tile_width == 0 &&
          (uint32_t)copy->source_y % tile_height == 0 &&
          copy->destination_x % tile_width == 0 && copy->destination_y % tile_height == 0;
}

/* pcsx2-vk (vk-285-113): whether a copy is one the RGBA8 block copy takes
 * (ps5vk_detile.h): out of a one-sample four-byte colour tile map of 128x128
 * texels whose tile grid starts on a tile (no packed-mip XOR, no byte swap, the
 * image's address on a 64 KiB boundary, so a tile's lines are what the flush
 * of it names), into a row-layout side, the region inside the level. */
static bool
ps5vk_image_copy_detile_match(const struct ps5vk_memory_copy *copy)
{
   const struct ps5vk_image_copy_side *const source = &copy->source_side;
   const struct ps5vk_image_copy_side *const destination = &copy->destination_side;
   if (!source->tiled || source->depth || source->samples != 1 || source->element_bytes != 4u ||
       source->tile_width != 128u || source->tile_height != 128u || source->tile_xor != 0 ||
       copy->source_texel_bytes != 4u || destination->tiled || destination->samples > 1 ||
       copy->reverse_texel_bytes != 0 || copy->width == 0 || copy->height == 0 ||
       copy->source_x < 0 || copy->source_y < 0 ||
       (source->address & (PS5VK_TILE_BYTES - 1u)) != 0 || source->level_width == 0)
      return false;
   /* The region inside the level (rounded up to whole tiles, which the image
    * holds). A side that does not say its height (0) is not vouched for. */
   const uint64_t tiles_wide = DIV_ROUND_UP(source->level_width, 128u);
   const uint64_t tiles_high = DIV_ROUND_UP(source->level_height, 128u);
   return source->level_height != 0 &&
          (uint64_t)copy->source_x + copy->width <= tiles_wide * 128u &&
          (uint64_t)copy->source_y + copy->height <= tiles_high * 128u;
}

/* pcsx2-vk (vk-285-113): the block copy. Each tile the region touches has the
 * lines the region's texels are in evicted, is moved, and has them evicted again
 * -- the runs' discipline (ps5vk_image_copy_legacy explains it), for the lines
 * the copy reads instead of the sixteen bytes a run did, and a fence a tile
 * instead of four a run. A destination the GPU may read is evicted row by row
 * before and after; a host-only one is not (ps5vk_private.h). */
static void
ps5vk_image_copy_detile(const struct ps5vk_memory_copy *copy)
{
   const struct ps5vk_image_copy_side *const source = &copy->source_side;
   const struct ps5vk_image_copy_side *const destination = &copy->destination_side;
   const uint32_t tiles_per_row = DIV_ROUND_UP(source->level_width, 128u);
   const uint32_t x0 = (uint32_t)copy->source_x, y0 = (uint32_t)copy->source_y;
   const uint32_t width = copy->width, height = copy->height;
   const uint64_t pitch = destination->row_pitch;
   uint8_t *const dst = (uint8_t *)(uintptr_t)(destination->address +
                                               (uint64_t)copy->destination_y * pitch +
                                               (uint64_t)copy->destination_x * 4u);
   const bool evict_destination = !destination->host_only;
   if (evict_destination) {
      for (uint32_t row = 0; row < height; row++)
         ps5vk_flush_cpu_cache_nofence(dst + (uint64_t)row * pitch, (size_t)width * 4u);
      _mm_mfence();
   }
   for (uint32_t tile_y = y0 >> 7; tile_y <= (y0 + height - 1u) >> 7; tile_y++) {
      const uint32_t ya = tile_y * 128u > y0 ? 0u : y0 - tile_y * 128u;
      const uint32_t yb =
         (y0 + height) - tile_y * 128u < 128u ? (y0 + height) - tile_y * 128u : 128u;
      for (uint32_t tile_x = x0 >> 7; tile_x <= (x0 + width - 1u) >> 7; tile_x++) {
         const uint32_t xa = tile_x * 128u > x0 ? 0u : x0 - tile_x * 128u;
         const uint32_t xb =
            (x0 + width) - tile_x * 128u < 128u ? (x0 + width) - tile_x * 128u : 128u;
         const uint8_t *const tile =
            (const uint8_t *)(uintptr_t)source->address +
            ((uint64_t)tile_y * tiles_per_row + tile_x) * PS5VK_DETILE4_TILE_BYTES;
         ps5vk_flush_cpu_cache_tile4(tile, xa, xb, ya, yb);
         ps5vk_detile4_tile(tile, xa, xb, ya, yb,
                            dst + (uint64_t)(tile_y * 128u + ya - y0) * pitch +
                               (uint64_t)(tile_x * 128u + xa - x0) * 4u,
                            pitch);
         ps5vk_flush_cpu_cache_tile4(tile, xa, xb, ya, yb);
      }
   }
   if (evict_destination) {
      for (uint32_t row = 0; row < height; row++)
         ps5vk_flush_cpu_cache_nofence(dst + (uint64_t)row * pitch, (size_t)width * 4u);
      _mm_mfence();
   }
}

uint32_t
ps5vk_image_copy_execute(const struct ps5vk_memory_copy *copy, bool whole_tiles,
                         bool fast_readback, bool *detiled)
{
   if (detiled != NULL)
      *detiled = false;
   /* pcsx2-vk (vk-285-113): a copy into a row-layout side -- a readback into a
    * buffer, whose side names no sample count -- has one sample, and with the
    * fast readback is a copy like any other. Before this it read as more than
    * one and took vk-285-70's walk, which evicts both sides' lines and fences
    * four times for every sixteen bytes it moves (a tester's Guitar Hero II
    * spent 8-21 ms a frame in it). */
   const bool destination_row_layout =
      fast_readback && !copy->destination_side.tiled && copy->destination_side.samples <= 1;
   if (fast_readback && ps5vk_image_copy_detile_match(copy)) {
      ps5vk_image_copy_detile(copy);
      if (detiled != NULL)
         *detiled = true;
      return 0;
   }
   /* The live flag vk_texelcopy, and four-sample sides (whose texels are
    * planes the group probe does not describe), keep vk-285-70's walk. */
   if (!whole_tiles || copy->source_side.samples != 1 ||
       (copy->destination_side.samples != 1 && !destination_row_layout)) {
      ps5vk_image_copy_legacy(copy);
      return 0;
   }
   const uint32_t source_group = ps5vk_image_copy_group(&copy->source_side, copy->source_texel_bytes);
   const uint32_t destination_group =
      ps5vk_image_copy_group(&copy->destination_side, copy->source_texel_bytes);
   if (!ps5vk_image_copy_tiles_match(copy)) {
      ps5vk_image_copy_runs(copy, 0, 0, copy->width, copy->height, source_group,
                            destination_group);
      return 0;
   }
   const struct ps5vk_image_copy_side *const source = &copy->source_side;
   const struct ps5vk_image_copy_side *const destination = &copy->destination_side;
   const uint32_t tile_width = source->tile_width;
   const uint32_t tile_height = source->tile_height;
   /* A tile the region covers only in part moves whole as well when the rest of
    * the destination tile lies past the level's last column or row: the padding
    * no texel of the image uses, and the source texels that land there are only
    * read. Anywhere else the part takes the runs. */
   const bool to_last_column = copy->destination_x + copy->width >= destination->level_width;
   const bool to_last_row = copy->destination_y + copy->height >= destination->level_height;
   uint32_t moved = 0;
   for (uint32_t y = 0; y < copy->height; y += tile_height) {
      const uint32_t rows = MIN2(tile_height, copy->height - y);
      for (uint32_t x = 0; x < copy->width; x += tile_width) {
         const uint32_t columns = MIN2(tile_width, copy->width - x);
         if ((rows != tile_height && !to_last_row) || (columns != tile_width && !to_last_column)) {
            ps5vk_image_copy_runs(copy, x, y, columns, rows, source_group, destination_group);
            continue;
         }
         /* The tile's first texel is its first byte (the swizzle of (0, 0)). */
         const void *const from = (const void *)(uintptr_t)ps5vk_image_copy_address(
            source, copy->source_x + (int32_t)x, copy->source_y + (int32_t)y,
            copy->source_texel_bytes, 0);
         void *const to = (void *)(uintptr_t)ps5vk_image_copy_address(
            destination, copy->destination_x + x, copy->destination_y + y,
            copy->source_texel_bytes, 0);
         /* The runs' cache discipline, a tile at a time: both sides' lines
          * leave the cache before the move and again after it. */
         ps5vk_flush_cpu_cache(from, PS5VK_TILE_BYTES);
         ps5vk_flush_cpu_cache(to, PS5VK_TILE_BYTES);
         memcpy(to, from, PS5VK_TILE_BYTES);
         ps5vk_flush_cpu_cache(from, PS5VK_TILE_BYTES);
         ps5vk_flush_cpu_cache(to, PS5VK_TILE_BYTES);
         moved++;
      }
   }
   return moved;
}

VkResult
ps5vk_queue_init(struct ps5vk_device *device, struct ps5vk_queue *queue,
                 const VkDeviceQueueCreateInfo *info)
{
   VkResult result = vk_queue_init(&queue->vk, &device->vk, info, 0);
   if (result != VK_SUCCESS)
      return result;
   /* Opt-in timing only; no command words or synchronization behavior change. */
   FILE *profile = fopen("/app0/ps5vk-profile.txt", "rb");
   queue->profile = (struct ps5vk_queue_profile){.enabled = profile != NULL ||
                                                 getenv("PS5VK_PROFILE") != NULL};
   /* pcsx2-vk: lazy target eviction (ps5vk_private.h). */
   const char *const lazy = getenv("PS5VK_LAZY_TARGET_FLUSH");
   queue->lazy_target_flush = lazy != NULL && lazy[0] != '\0' && strcmp(lazy, "0") != 0;
   if (profile)
      fclose(profile);
   queue->marker_value = 0;
   /* pcsx2-vk: no display wait until a submission names one (ps5vk_queue_run). */
   queue->display_wait_word = -1;
   queue->display_wait_late = false;
   queue->last_words = 0;
   queue->last_stream = NULL;

   const int32_t mapped = ps5vk_direct_mapping_create(&queue->submission, PS5VK_SUBMISSION_BYTES,
                                                      PS5VK_SUBMISSION_BYTES);
   if (mapped != 0) {
      vk_queue_finish(&queue->vk);
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "the queue's submission buffer could not be mapped in the address "
                       "window: 0x%08x", (unsigned)mapped);
   }
   /* The AGC helpers reserve more words than they write -- the wait packet 32
    * against its 16 and the flip 64 against its 19 -- and the console leaves
    * whatever the buffer held in the rest: a frame's wait carries the previous
    * submission's words at that offset and a flip carries the frame's tail
    * (runner pid 109, run pid 113; docs/M5_PHASE_C.md). Direct memory is
    * recycled without being cleared, so the first submission's reserved words
    * would otherwise hold another process's leftovers and the streams would
    * not be reproducible. Zeroing once, here, leaves everything the helpers do
    * not write a function of this queue's own submissions. */
   memset(queue->submission.address, 0, (size_t)queue->submission.bytes);
   /* Until the first submission the capture reads from the buffer's start,
    * which is where the words of the first one will lie. */
   queue->last_stream = queue->submission.address;

   /* pcsx2-vk: the asynchronous submission's job list (ps5vk_private.h); the
    * worker starts with the first job. */
   list_inithead(&queue->jobs);
   queue->jobs_queued = 0;
   queue->worker_started = false;
   queue->worker_exit = false;
   if (mtx_init(&queue->jobs_lock, mtx_plain) != thrd_success) {
      ps5vk_direct_mapping_destroy(&queue->submission);
      vk_queue_finish(&queue->vk);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   if (cnd_init(&queue->jobs_changed) != thrd_success) {
      mtx_destroy(&queue->jobs_lock);
      ps5vk_direct_mapping_destroy(&queue->submission);
      vk_queue_finish(&queue->vk);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   queue->jobs_initialized = true;

   queue->vk.driver_submit = ps5vk_queue_submit;
   return VK_SUCCESS;
}

void
ps5vk_queue_finish(struct ps5vk_queue *queue)
{
   /* pcsx2-vk: every queued job runs, then the worker ends, before the
    * submission buffer it submits from is unmapped. */
   if (queue->jobs_initialized) {
      ps5vk_queue_drain(queue);
      mtx_lock(&queue->jobs_lock);
      const bool started = queue->worker_started;
      queue->worker_exit = true;
      cnd_broadcast(&queue->jobs_changed);
      mtx_unlock(&queue->jobs_lock);
      if (started)
         thrd_join(queue->worker, NULL);
      cnd_destroy(&queue->jobs_changed);
      mtx_destroy(&queue->jobs_lock);
      queue->jobs_initialized = false;
   }
   vk_queue_finish(&queue->vk);
   ps5vk_direct_mapping_destroy(&queue->submission);
   free(queue->step_capture);
}

void
ps5vk_debug_gpu_barrier(VkDevice _device, uint64_t *fence, uint32_t *last_value, uint32_t *rescues,
                        bool *enabled)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   if (fence != NULL)
      *fence = device != NULL ? (uint64_t)(uintptr_t)device->gpu_fence.address : 0;
   if (last_value != NULL)
      *last_value = device != NULL ? device->gpu_fence_value : 0;
   if (rescues != NULL)
      *rescues = device != NULL && device->queue_initialized ? device->queue.gpu_fence_rescues : 0;
   if (enabled != NULL)
      *enabled = device != NULL && device->gpu_wait;
}

uint32_t
ps5vk_debug_compute_barrier(VkDevice _device)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   return device != NULL && device->gpu_wait && !device->gpu_wait_rescued &&
          device->gpu_fence.address != NULL && !device->compute_barrier_off;
}

/* the game (live device switches): the title ignores PS5VK_* environment variables and the live flag files, so the
 * module sets these itself (patch_driver_gta6flags.py): bit 0 = no suspend point after each submission
 * step, bit 1 = no in-stream barrier after each compute dispatch (dispatches recorded from now on). */
void
ps5vk_gta6_set_flags(VkDevice _device, uint32_t flags)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   if (device == NULL)
      return;
   device->step_suspend_off = (flags & 1u) != 0;
   device->compute_barrier_off = (flags & 2u) != 0;
}

/* the game (the chain inline in the game's DCB): frame n's chain is copied into the game's own DCB of frame n+1 by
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

const uint32_t *
ps5vk_debug_last_submission(VkDevice _device, uint32_t *dwords)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   const bool queued = device != NULL && device->queue_initialized;
   if (dwords != NULL)
      *dwords = queued ? device->queue.last_words : 0;
   return queued ? device->queue.last_stream : NULL;
}

int64_t
ps5vk_debug_display_wait(VkDevice _device, bool *late)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   const bool queued = device != NULL && device->queue_initialized;
   if (late != NULL)
      *late = queued && device->queue.display_wait_late;
   return queued ? device->queue.display_wait_word : -1;
}

uint32_t
ps5vk_debug_submission_steps(VkDevice _device, ps5vk_debug_stage *steps, uint32_t capacity)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   if (device == NULL || !device->queue_initialized || steps == NULL)
      return 0;
   const uint32_t count = device->queue.step_count;
   for (uint32_t index = 0; index < count && index < capacity; index++) {
      steps[index].address = (void *)(uintptr_t)device->queue.steps[index].stream;
      steps[index].bytes = device->queue.steps[index].words * sizeof(uint32_t);
   }
   return count;
}
