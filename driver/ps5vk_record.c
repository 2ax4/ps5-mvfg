/*
 * PS5 Vulkan driver - command recording on the driver's own thread.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * pcsx2-vk (vk-285-86, PS5VK_RECORD_THREAD). PCSX2's GS thread records every
 * draw, and in Shadow of the Colossus's heaviest views the encoding -- the
 * register tables, the descriptor tables, the dynamic state -- was ~22% of
 * that thread's time (vk-285-84's profile), on a thread that was the frame
 * rate's limit. This file moves the encoding to a thread of its own:
 *
 * - The application's vkCmd* on a primary command buffer reach a generated
 *   wrapper (ps5vk_record_entrypoints.c, tools/ps5vk_record_gen.py) that has
 *   Mesa's vk_cmd_enqueue copy the command and its arguments into the command
 *   buffer's own queue -- the deep copies lavapipe and every secondary command
 *   buffer of this driver already use -- and hands the copy to the recorder
 *   (ps5vk_record_publish), in one ring for the whole device.
 * - The recorder's thread takes the copies in the order they were handed over
 *   and runs each through command_dispatch, this driver's own entry points, as
 *   secondary command buffers are replayed into their primary
 *   (ps5vk_CmdExecuteCommands). Every command buffer's commands keep their
 *   order, and so do the device-wide effects of encoding them.
 * - vkEndCommandBuffer waits until the recorder has encoded the command
 *   buffer's commands and then ends it where the application called it, so it
 *   still returns the recording's own result; vkBeginCommandBuffer and the
 *   resets wait for the command buffer's commands the same way. Submission,
 *   presentation, the waits for idle and every destruction wait for all of
 *   them (the generated sync wrappers): the device-wide state those touch --
 *   the live flags, the counters, the table-chunk and stage lists -- is then
 *   the application thread's alone, as it was before the recorder.
 *
 * The ring has one writer, the thread that began the recording (the owner),
 * and one reader, the recorder's thread. A recording begun on another thread
 * stays on that thread, as every recording was before (ps5vk_record_begin).
 *
 * Handing a copy over is a release store of the ring's count, made at every
 * action (a draw, a copy, a barrier, a rendering's start or end...) and every
 * PS5VK_RECORD_BATCH_BYTES of commands: the state-setting commands in front of
 * a draw go over with it, so the two threads share the count's cache line
 * about once a draw. The recorder spins a while before it sleeps, since the
 * next draw is usually microseconds away; a sleeping recorder is woken by the
 * next hand-over, and a wait by the application always wakes it
 * (ps5vk_record_wait), which is what bounds a wake-up missed between the two
 * threads' stores (the waits are timed as well).
 *
 * pcsx2-vk (vk-285-97): the ring holds records of their own size rather than
 * pointers to copies. The commands PCSX2 records around every draw -- the
 * draw, the pipeline, the uniform-buffer set with its offsets, the pushed
 * textures, the viewport, scissor and blend constants -- have wrappers of
 * their own in this file (the fast wrappers) that write the arguments
 * straight into the ring, a draw's worth in about four cache lines, with no
 * allocation, no list and no touch of the command buffer or the device;
 * everything else is still Mesa's copy, handed over as a record that points
 * at it. The fast wrappers take the commands of the owner's recordings they
 * know (a short list, filled at vkBeginCommandBuffer, emptied at the end, the
 * reset and the free) on any thread but the recorder's own; a recording they
 * don't know, and a push they can't pack (a pNext, too many writes), go the
 * old way in the same ring, so the order holds. The recorder's thread reads
 * the arguments while it encodes the command, and no entry point keeps a
 * pointer to them: the ring's bytes are free once it has moved past them.
 * Handles in a record stay valid until then because every destruction waits
 * for the recorder (the sync wrappers). The live flag vk_recslow sends every
 * recording that begins from then on the old way. The GS thread's profile
 * had ~10% of its time in the hand-over (vk-285-96), much of it in cache
 * lines crossing to the recorder's CPU on the other CCX.
 *
 * Needs proper testing: every driver check runs with the recorder too
 * (tools/check-driver.sh), but only PCSX2 has exercised it on the console.
 */

#include "ps5vk_private.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "util/os_time.h"
#include "util/timespec.h"
#include "util/u_dynarray.h"
#include "vk_cmd_enqueue_entrypoints.h"
#include "vk_pipeline_layout.h"
#include "vk_cmd_queue.h"

/* The ring's bytes: a power of two. SotC's heavy view hands over ~1.3 MB a
 * frame (~7,000 draws), so this is over a frame's lead on the recorder, and a
 * full ring only makes the application wait for room. */
#define PS5VK_RECORD_RING_BYTES (2u << 20)
#define PS5VK_RECORD_RING_MASK (PS5VK_RECORD_RING_BYTES - 1u)
/* Commands handed over at once, at most: the state-setting commands in front
 * of an action, or a vk_recbatch batch. */
#define PS5VK_RECORD_BATCH_BYTES 1024u
#define PS5VK_RECORD_LAZY_BATCH_BYTES 4096u
/* One record's bytes, at most (a bigger push goes the old way). */
#define PS5VK_RECORD_MAX_BYTES 4096u
/* A push's writes, at most, in a record (the recorder rebuilds them on its stack). */
#define PS5VK_RECORD_PUSH_WRITES 16u
/* How far ahead of its writes the owner asks for the ring's lines, and how far
 * ahead of its reads the recorder does. */
#define PS5VK_RECORD_PREFETCH_WRITE 256u
#define PS5VK_RECORD_PREFETCH_READ 512u
/* The recorder's stack: Mesa's meta operations can build a pipeline on it,
 * whose NIR passes run on the caller's stack (the compile itself has its own,
 * ps5vk_pipeline.c). */
#define PS5VK_RECORD_STACK_BYTES (8u * 1024u * 1024u)
/* Pause loops before the application sleeps in a wait (the recorder's own is
 * PS5VK_RECORD_IDLE_SPINS, ps5vk_private.h). */
#define PS5VK_RECORD_WAIT_SPINS 16384u
/* The longest either side sleeps before it looks again. */
#define PS5VK_RECORD_SLEEP_NS 1000000ll

#define PS5VK_RECORD_LINE 64

/* What a record holds. */
enum ps5vk_record_type {
   /* The rest of the ring is unused: the next record is at its start. Only
    * the type and the size are written. */
   PS5VK_RECORD_WRAP = 0,
   /* A vk_cmd_queue_entry: Mesa's copy, or the recorder's lean one. */
   PS5VK_RECORD_ENTRY,
   PS5VK_RECORD_DRAW,
   PS5VK_RECORD_DRAW_INDEXED,
   PS5VK_RECORD_BIND_PIPELINE,
   PS5VK_RECORD_BIND_SETS,
   PS5VK_RECORD_PUSH_SET,
   PS5VK_RECORD_SET_VIEWPORT,
   PS5VK_RECORD_SET_SCISSOR,
   PS5VK_RECORD_SET_BLEND_CONSTANTS,
};

/* Every record starts with this; its size is a multiple of 8. */
struct ps5vk_record_head {
   uint32_t type;
   uint32_t bytes;
   VkCommandBuffer cmd;
};

struct ps5vk_record_entry {
   struct ps5vk_record_head head;
   struct vk_cmd_queue_entry *entry;
};

struct ps5vk_record_draw {
   struct ps5vk_record_head head;
   uint32_t vertex_count, instance_count, first_vertex, first_instance;
};

struct ps5vk_record_draw_indexed {
   struct ps5vk_record_head head;
   uint32_t index_count, instance_count, first_index;
   int32_t vertex_offset;
   uint32_t first_instance, pad;
};

struct ps5vk_record_bind_pipeline {
   struct ps5vk_record_head head;
   VkPipeline pipeline;
   uint32_t bind_point, pad;
};

/* Followed by the sets (8 bytes each) and the offsets (4 bytes each, padded to 8). */
struct ps5vk_record_bind_sets {
   struct ps5vk_record_head head;
   VkPipelineLayout layout;
   uint32_t bind_point, first_set, set_count, offset_count;
};

/* Followed, per write, by a ps5vk_record_push_write and its infos. */
struct ps5vk_record_push_set {
   struct ps5vk_record_head head;
   VkPipelineLayout layout;
   uint32_t bind_point, set, write_count, pad;
};

struct ps5vk_record_push_write {
   uint32_t binding, element, count;
   VkDescriptorType type;
};

/* Followed by the viewports (VkViewport) or scissors (VkRect2D). */
struct ps5vk_record_rects {
   struct ps5vk_record_head head;
   uint32_t first, count;
};

struct ps5vk_record_blend_constants {
   struct ps5vk_record_head head;
   float constants[4];
};

_Static_assert(sizeof(struct ps5vk_record_head) == 16, "a record's header");
_Static_assert(sizeof(struct ps5vk_record_entry) % 8 == 0 && sizeof(struct ps5vk_record_draw) % 8 == 0 &&
                  sizeof(struct ps5vk_record_draw_indexed) % 8 == 0 &&
                  sizeof(struct ps5vk_record_bind_pipeline) % 8 == 0 &&
                  sizeof(struct ps5vk_record_bind_sets) % 8 == 0 &&
                  sizeof(struct ps5vk_record_push_set) % 8 == 0 &&
                  sizeof(struct ps5vk_record_push_write) % 8 == 0 &&
                  sizeof(struct ps5vk_record_rects) % 8 == 0 &&
                  sizeof(struct ps5vk_record_blend_constants) % 8 == 0 &&
                  sizeof(VkViewport) % 8 == 0 && sizeof(VkRect2D) % 8 == 0 &&
                  sizeof(VkDescriptorImageInfo) % 8 == 0 && sizeof(VkDescriptorBufferInfo) % 8 == 0,
               "records are multiples of 8 bytes");

/* The fast wrappers' list of recordings (the owner's). */
#define PS5VK_RECORD_FAST_CMDS 4u

struct ps5vk_recorder {
   struct ps5vk_device *device;
   void *allocation;
   /* The ring, line-aligned, and its allocation. */
   uint8_t *ring;
   void *ring_allocation;

   /* The owner's side, written by the owner alone and read by every fast
    * wrapper: the bytes written to the ring, the last count stored in
    * published and the last read from done, the hand-over's size, and the
    * recordings the fast wrappers take (read by any thread's vkCmd*). */
   _Alignas(PS5VK_RECORD_LINE) uint64_t head;
   uint64_t published_local;
   uint64_t done_seen;
   uint32_t batch_bytes;
   bool lazy;
   _Atomic(VkCommandBuffer) fast[PS5VK_RECORD_FAST_CMDS];
   /* The recorder's stack (the fast wrappers step aside on it), fixed at
    * start, and the rest of the owner's side. */
   _Alignas(PS5VK_RECORD_LINE) uintptr_t stack_low;
   size_t stack_bytes;
   pthread_t owner;
   bool owner_set;
   uint64_t app_items, app_fast, app_flushes, app_waits, app_wait_ticks, app_space_waits,
      app_wakes;

   /* Written by the owner, read by the recorder. */
   _Alignas(PS5VK_RECORD_LINE) _Atomic uint64_t published;
   /* Written by the recorder, read by the owner's waits. */
   _Alignas(PS5VK_RECORD_LINE) _Atomic uint64_t done;
   /* Written by the recorder when it sleeps and wakes, read by every hand-over. */
   _Alignas(PS5VK_RECORD_LINE) _Atomic uint32_t sleeping;
   /* Written by a waiting application, read after every command encoded. */
   _Alignas(PS5VK_RECORD_LINE) _Atomic uint32_t waiting;

   /* The recorder's side, and the CPUs it ran on (vk-285-87). */
   _Alignas(PS5VK_RECORD_LINE) uint64_t worker_ticks, worker_sleeps;
   uint32_t worker_records;
   uint32_t worker_cpus[16];

   _Alignas(PS5VK_RECORD_LINE) mtx_t lock;
   cnd_t wake; /* the recorder sleeps on it */
   cnd_t idle; /* a waiting application sleeps on it */
   _Atomic bool exit;
   pthread_t thread;
   bool started;
   void *stack;

   /* The report's previous values (ps5vk_record_report). */
   uint64_t last_items, last_fast, last_flushes, last_waits, last_wait_ticks, last_space_waits,
      last_wakes, last_bytes;
   uint64_t last_worker_ticks, last_sleeps, last_tsc, last_ns;
};

/* The recorder the fast wrappers serve: the first device's that has one. A
 * command buffer of any other device is never on its list. */
static _Atomic(struct ps5vk_recorder *) ps5vk_record_fast_rec;

/* The generated wrappers the fast ones fall back on (ps5vk_record_entrypoints.c). */
VKAPI_ATTR void VKAPI_CALL ps5vk_record_CmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount,
                                                uint32_t instanceCount, uint32_t firstVertex,
                                                uint32_t firstInstance);
VKAPI_ATTR void VKAPI_CALL ps5vk_record_CmdDrawIndexed(VkCommandBuffer commandBuffer,
                                                       uint32_t indexCount, uint32_t instanceCount,
                                                       uint32_t firstIndex, int32_t vertexOffset,
                                                       uint32_t firstInstance);
VKAPI_ATTR void VKAPI_CALL ps5vk_record_CmdBindPipeline(VkCommandBuffer commandBuffer,
                                                        VkPipelineBindPoint pipelineBindPoint,
                                                        VkPipeline pipeline);
VKAPI_ATTR void VKAPI_CALL ps5vk_record_CmdBindDescriptorSets(
   VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout,
   uint32_t firstSet, uint32_t descriptorSetCount, const VkDescriptorSet *pDescriptorSets,
   uint32_t dynamicOffsetCount, const uint32_t *pDynamicOffsets);
VKAPI_ATTR void VKAPI_CALL ps5vk_record_CmdPushDescriptorSet(
   VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout,
   uint32_t set, uint32_t descriptorWriteCount, const VkWriteDescriptorSet *pDescriptorWrites);
VKAPI_ATTR void VKAPI_CALL ps5vk_record_CmdSetViewport(VkCommandBuffer commandBuffer,
                                                       uint32_t firstViewport, uint32_t viewportCount,
                                                       const VkViewport *pViewports);
VKAPI_ATTR void VKAPI_CALL ps5vk_record_CmdSetScissor(VkCommandBuffer commandBuffer,
                                                      uint32_t firstScissor, uint32_t scissorCount,
                                                      const VkRect2D *pScissors);
VKAPI_ATTR void VKAPI_CALL ps5vk_record_CmdSetBlendConstants(VkCommandBuffer commandBuffer,
                                                             const float blendConstants[4]);

static inline uint64_t
ps5vk_record_ticks(void)
{
   return __builtin_ia32_rdtsc();
}

static void
ps5vk_record_deadline(struct timespec *deadline)
{
   struct timespec now;
   if (timespec_get(&now, TIME_UTC) == 0) {
      now.tv_sec = 0;
      now.tv_nsec = 0;
   }
   timespec_add_nsec(deadline, &now, PS5VK_RECORD_SLEEP_NS);
}

/* Wakes an application waiting in ps5vk_record_wait. */
static void
ps5vk_record_notify(struct ps5vk_recorder *rec)
{
   mtx_lock(&rec->lock);
   cnd_broadcast(&rec->idle);
   mtx_unlock(&rec->lock);
}

/* Wakes a sleeping recorder. */
static void
ps5vk_record_wake(struct ps5vk_recorder *rec)
{
   mtx_lock(&rec->lock);
   atomic_store(&rec->sleeping, 0);
   cnd_signal(&rec->wake);
   mtx_unlock(&rec->lock);
   rec->app_wakes++;
}

/* The infos a descriptor write of this type carries, or 0 for a type a record
 * does not pack (inline uniform blocks and the like, which need their pNext). */
static inline uint32_t
ps5vk_record_info_bytes(VkDescriptorType type, uint32_t count)
{
   switch (type) {
   case VK_DESCRIPTOR_TYPE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
      return (uint32_t)sizeof(VkDescriptorImageInfo) * count;
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      return (uint32_t)sizeof(VkBufferView) * count;
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      return (uint32_t)sizeof(VkDescriptorBufferInfo) * count;
   default:
      return 0;
   }
}

/* Encodes one of Mesa's copies: a list of one, through the driver's own entry points. */
static void
ps5vk_record_execute(struct ps5vk_device *device, VkCommandBuffer cmd,
                     struct vk_cmd_queue_entry *entry)
{
   struct vk_cmd_queue one;
   list_inithead(&one.cmds);
   list_addtail(&entry->cmd_link, &one.cmds);
   vk_cmd_queue_execute(&one, cmd, device->vk.command_dispatch_table);
}

/* Encodes one record through the driver's own entry points, as
 * vk_cmd_queue_execute does a copy of the same command. */
static void
ps5vk_record_run(struct ps5vk_device *device, const struct ps5vk_record_head *head)
{
   const struct vk_device_dispatch_table *const d = device->vk.command_dispatch_table;
   switch (head->type) {
   case PS5VK_RECORD_ENTRY: {
      const struct ps5vk_record_entry *const r = (const struct ps5vk_record_entry *)head;
      ps5vk_record_execute(device, head->cmd, r->entry);
      break;
   }
   case PS5VK_RECORD_DRAW: {
      const struct ps5vk_record_draw *const r = (const struct ps5vk_record_draw *)head;
      d->CmdDraw(head->cmd, r->vertex_count, r->instance_count, r->first_vertex, r->first_instance);
      break;
   }
   case PS5VK_RECORD_DRAW_INDEXED: {
      const struct ps5vk_record_draw_indexed *const r =
         (const struct ps5vk_record_draw_indexed *)head;
      d->CmdDrawIndexed(head->cmd, r->index_count, r->instance_count, r->first_index,
                        r->vertex_offset, r->first_instance);
      break;
   }
   case PS5VK_RECORD_BIND_PIPELINE: {
      const struct ps5vk_record_bind_pipeline *const r =
         (const struct ps5vk_record_bind_pipeline *)head;
      d->CmdBindPipeline(head->cmd, (VkPipelineBindPoint)r->bind_point, r->pipeline);
      break;
   }
   case PS5VK_RECORD_BIND_SETS: {
      const struct ps5vk_record_bind_sets *const r = (const struct ps5vk_record_bind_sets *)head;
      const VkDescriptorSet *const sets = (const VkDescriptorSet *)(r + 1);
      const uint32_t *const offsets = (const uint32_t *)(sets + r->set_count);
      d->CmdBindDescriptorSets(head->cmd, (VkPipelineBindPoint)r->bind_point, r->layout,
                               r->first_set, r->set_count, r->set_count != 0 ? sets : NULL,
                               r->offset_count, r->offset_count != 0 ? offsets : NULL);
      break;
   }
   case PS5VK_RECORD_PUSH_SET: {
      const struct ps5vk_record_push_set *const r = (const struct ps5vk_record_push_set *)head;
      VkWriteDescriptorSet writes[PS5VK_RECORD_PUSH_WRITES];
      const uint8_t *at = (const uint8_t *)(r + 1);
      for (uint32_t i = 0; i < r->write_count; i++) {
         const struct ps5vk_record_push_write *const in = (const struct ps5vk_record_push_write *)at;
         at += sizeof(*in);
         writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = in->binding,
            .dstArrayElement = in->element,
            .descriptorCount = in->count,
            .descriptorType = in->type,
         };
         switch (in->type) {
         case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
         case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            writes[i].pTexelBufferView = (const VkBufferView *)at;
            break;
         case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
         case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
         case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
         case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            writes[i].pBufferInfo = (const VkDescriptorBufferInfo *)at;
            break;
         default:
            writes[i].pImageInfo = (const VkDescriptorImageInfo *)at;
            break;
         }
         at += ps5vk_record_info_bytes(in->type, in->count);
      }
      d->CmdPushDescriptorSet(head->cmd, (VkPipelineBindPoint)r->bind_point, r->layout, r->set,
                              r->write_count, writes);
      break;
   }
   case PS5VK_RECORD_SET_VIEWPORT: {
      const struct ps5vk_record_rects *const r = (const struct ps5vk_record_rects *)head;
      d->CmdSetViewport(head->cmd, r->first, r->count, (const VkViewport *)(r + 1));
      break;
   }
   case PS5VK_RECORD_SET_SCISSOR: {
      const struct ps5vk_record_rects *const r = (const struct ps5vk_record_rects *)head;
      d->CmdSetScissor(head->cmd, r->first, r->count, (const VkRect2D *)(r + 1));
      break;
   }
   case PS5VK_RECORD_SET_BLEND_CONSTANTS: {
      const struct ps5vk_record_blend_constants *const r =
         (const struct ps5vk_record_blend_constants *)head;
      d->CmdSetBlendConstants(head->cmd, r->constants);
      break;
   }
   default:
      fprintf(stderr, "[ps5vk] recorder: unknown record type %u (%u bytes)\n", head->type,
              head->bytes);
      abort();
   }
}

static void *
ps5vk_record_worker(void *argument)
{
   struct ps5vk_recorder *const rec = argument;
   struct ps5vk_device *const device = rec->device;
   uint64_t done = atomic_load_explicit(&rec->done, memory_order_relaxed);
   for (;;) {
      uint64_t available = atomic_load_explicit(&rec->published, memory_order_acquire);
      if (available == done) {
         /* Nothing to encode. A waiting application hears so before the
          * recorder spins: the fence orders the last done store before the
          * look at waiting, so a wait that began meanwhile is not missed. */
         atomic_thread_fence(memory_order_seq_cst);
         if (atomic_load_explicit(&rec->waiting, memory_order_relaxed))
            ps5vk_record_notify(rec);
         const uint32_t idle_spins = device->record_idle_spins;
         for (unsigned spin = 0; spin < idle_spins && available == done; spin++) {
            __builtin_ia32_pause();
            available = atomic_load_explicit(&rec->published, memory_order_acquire);
         }
         if (available == done) {
            mtx_lock(&rec->lock);
            atomic_store(&rec->sleeping, 1);
            available = atomic_load(&rec->published);
            if (available == done && !atomic_load(&rec->exit))
               rec->worker_sleeps++;
            while (available == done && !atomic_load(&rec->exit)) {
               struct timespec deadline;
               ps5vk_record_deadline(&deadline);
               cnd_timedwait(&rec->wake, &rec->lock, &deadline);
               /* Still asleep as far as a hand-over can tell, whoever woke it. */
               atomic_store(&rec->sleeping, 1);
               available = atomic_load(&rec->published);
            }
            atomic_store(&rec->sleeping, 0);
            mtx_unlock(&rec->lock);
            if (available == done)
               break; /* exit, with everything encoded */
         }
      }
      const uint64_t started = ps5vk_record_ticks();
      while (done != available) {
         const struct ps5vk_record_head *const head =
            (const struct ps5vk_record_head *)(rec->ring + (done & PS5VK_RECORD_RING_MASK));
         const uint32_t bytes = head->bytes;
         /* pcsx2-vk (vk-285-97): the lines the owner wrote next, on their way
          * from its CPU while this record is encoded; only what it handed over. */
         if (available - done > PS5VK_RECORD_PREFETCH_READ)
            __builtin_prefetch(rec->ring + ((done + PS5VK_RECORD_PREFETCH_READ) &
                                            PS5VK_RECORD_RING_MASK),
                               0, 3);
         if (head->type != PS5VK_RECORD_WRAP)
            ps5vk_record_run(device, head);
         /* pcsx2-vk (vk-285-87): where the recorder runs, for the profile. */
         if ((++rec->worker_records & 255u) == 0) {
            const int cpu = sceKernelGetCurrentCpu();
            if (cpu >= 0 && cpu < 16)
               rec->worker_cpus[cpu]++;
         }
         done += bytes;
         atomic_store_explicit(&rec->done, done, memory_order_release);
         if (atomic_load_explicit(&rec->waiting, memory_order_relaxed))
            ps5vk_record_notify(rec);
      }
      rec->worker_ticks += ps5vk_record_ticks() - started;
   }
   return NULL;
}

bool
ps5vk_record_on_worker_slow(const struct ps5vk_device *device)
{
   const struct ps5vk_recorder *const rec = device->recorder;
   return rec != NULL && rec->started && pthread_equal(pthread_self(), rec->thread) != 0;
}

/* Makes every command written so far visible to the recorder, and wakes it
 * when it sleeps. The owner's alone. */
static inline void
ps5vk_record_flush(struct ps5vk_recorder *rec)
{
   if (rec->published_local == rec->head)
      return;
   rec->published_local = rec->head;
   rec->app_flushes++;
   atomic_store_explicit(&rec->published, rec->head, memory_order_release);
   /* Without a fence the recorder can go to sleep just as this store lands,
    * unseen by the look below; the next hand-over or any wait wakes it then,
    * and it looks again every PS5VK_RECORD_SLEEP_NS on its own. */
   if (atomic_load_explicit(&rec->sleeping, memory_order_relaxed))
      ps5vk_record_wake(rec);
}

/* Waits until the recorder's count reaches target. */
static void
ps5vk_record_wait(struct ps5vk_recorder *rec, uint64_t target)
{
   if (atomic_load_explicit(&rec->done, memory_order_acquire) >= target)
      return;
   const uint64_t started = ps5vk_record_ticks();
   /* A wait always leaves the recorder awake: a hand-over whose wake-up was
    * missed is found here at the latest. */
   atomic_thread_fence(memory_order_seq_cst);
   if (atomic_load_explicit(&rec->sleeping, memory_order_relaxed))
      ps5vk_record_wake(rec);
   unsigned spin = 0;
   while (atomic_load_explicit(&rec->done, memory_order_acquire) < target) {
      if (spin < PS5VK_RECORD_WAIT_SPINS) {
         spin++;
         __builtin_ia32_pause();
         continue;
      }
      mtx_lock(&rec->lock);
      atomic_store(&rec->waiting, 1);
      if (atomic_load(&rec->done) < target) {
         if (atomic_load(&rec->sleeping)) {
            atomic_store(&rec->sleeping, 0);
            cnd_signal(&rec->wake);
         }
         struct timespec deadline;
         ps5vk_record_deadline(&deadline);
         cnd_timedwait(&rec->idle, &rec->lock, &deadline);
      }
      atomic_store(&rec->waiting, 0);
      mtx_unlock(&rec->lock);
   }
   rec->done_seen = atomic_load_explicit(&rec->done, memory_order_relaxed);
   rec->app_waits++;
   rec->app_wait_ticks += ps5vk_record_ticks() - started;
}

static inline bool
ps5vk_record_is_owner(const struct ps5vk_recorder *rec)
{
   return rec->owner_set && pthread_equal(pthread_self(), rec->owner) != 0;
}

/* Whether a command buffer is on the fast wrappers' list. */
static inline bool
ps5vk_record_fast_listed(const struct ps5vk_recorder *rec, VkCommandBuffer cmd)
{
   for (unsigned i = 0; i < PS5VK_RECORD_FAST_CMDS; i++) {
      if (atomic_load_explicit(&((struct ps5vk_recorder *)rec)->fast[i], memory_order_relaxed) == cmd)
         return true;
   }
   return false;
}

static bool
ps5vk_record_fast_remove(struct ps5vk_recorder *rec, VkCommandBuffer cmd)
{
   for (unsigned i = 0; i < PS5VK_RECORD_FAST_CMDS; i++) {
      if (atomic_load_explicit(&rec->fast[i], memory_order_relaxed) == cmd) {
         atomic_store_explicit(&rec->fast[i], NULL, memory_order_relaxed);
         return true;
      }
   }
   return false;
}

static bool
ps5vk_record_fast_empty(const struct ps5vk_recorder *rec)
{
   for (unsigned i = 0; i < PS5VK_RECORD_FAST_CMDS; i++) {
      if (atomic_load_explicit(&((struct ps5vk_recorder *)rec)->fast[i], memory_order_relaxed) != NULL)
         return false;
   }
   return true;
}

/* The recorder whose fast wrappers take this command buffer's commands here:
 * one of the owner's recordings on the list, on any thread but the recorder's
 * own (Mesa's common commands call back into the application's table there,
 * and those calls run where they are). NULL otherwise. */
static inline struct ps5vk_recorder *
ps5vk_record_fast_recorder(VkCommandBuffer cmd)
{
   struct ps5vk_recorder *const rec =
      atomic_load_explicit(&ps5vk_record_fast_rec, memory_order_relaxed);
   if (rec == NULL || !ps5vk_record_fast_listed(rec, cmd))
      return NULL;
   const uintptr_t here = (uintptr_t)__builtin_frame_address(0);
   return here - rec->stack_low >= rec->stack_bytes ? rec : NULL;
}

void
ps5vk_record_sync(struct ps5vk_device *device)
{
   struct ps5vk_recorder *const rec = device->recorder;
   if (rec == NULL || ps5vk_record_on_worker(device))
      return;
   if (ps5vk_record_is_owner(rec)) {
      ps5vk_record_flush(rec);
      ps5vk_record_wait(rec, rec->head);
   } else {
      /* Another thread: what the owner has handed over. The owner's own
       * unpublished commands belong to recordings still in its hands. */
      ps5vk_record_wait(rec, atomic_load_explicit(&rec->published, memory_order_acquire));
   }
}

void
ps5vk_record_sync_cmd(struct ps5vk_device *device, struct ps5vk_cmd_buffer *cmd_buffer)
{
   struct ps5vk_recorder *const rec = device->recorder;
   if (rec == NULL || ps5vk_record_on_worker(device))
      return;
   const bool owner = ps5vk_record_is_owner(rec);
   uint64_t target = cmd_buffer->record_seq;
   /* pcsx2-vk (vk-285-97): a recording the fast wrappers take has all of its
    * commands before the head (they don't count them per command buffer). */
   if (owner && ps5vk_record_fast_listed(rec, vk_command_buffer_to_handle(&cmd_buffer->vk)))
      target = rec->head;
   if (target == 0 || atomic_load_explicit(&rec->done, memory_order_acquire) >= target)
      return;
   if (owner)
      ps5vk_record_flush(rec);
   ps5vk_record_wait(rec, target);
}

bool
ps5vk_record_begin(struct ps5vk_device *device, struct ps5vk_cmd_buffer *cmd_buffer)
{
   struct ps5vk_recorder *const rec = device->recorder;
   if (rec == NULL)
      return false;
   const VkCommandBuffer handle = vk_command_buffer_to_handle(&cmd_buffer->vk);
   /* A recording that began over one that never ended is a new one. */
   ps5vk_record_fast_remove(rec, handle);
   /* A command buffer with no queue for the copies stays where it is. */
   if (!device->record_on || cmd_buffer->vk.cmd_queue.ctx == NULL ||
       cmd_buffer->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY || ps5vk_record_on_worker(device))
      return false;
   const pthread_t self = pthread_self();
   if (!rec->owner_set) {
      rec->owner = self;
      rec->owner_set = true;
   } else if (!pthread_equal(self, rec->owner)) {
      /* Another thread records: it keeps its recordings, unless the owner has
       * nothing in the ring and no recording the fast wrappers take -- a GS
       * thread that was restarted, say -- when it becomes the owner. */
      if (rec->published_local != rec->head ||
          atomic_load_explicit(&rec->done, memory_order_acquire) != rec->head ||
          !ps5vk_record_fast_empty(rec))
         return false;
      rec->owner = self;
   }
   /* pcsx2-vk (vk-285-97): the hand-over size, and the fast wrappers for this
    * recording (a list of a few; vk_recslow keeps them off). */
   rec->lazy = device->record_lazy;
   rec->batch_bytes = rec->lazy ? PS5VK_RECORD_LAZY_BATCH_BYTES : PS5VK_RECORD_BATCH_BYTES;
   if (!device->record_fast_off && rec->stack_bytes != 0 &&
       atomic_load_explicit(&ps5vk_record_fast_rec, memory_order_relaxed) == rec) {
      for (unsigned i = 0; i < PS5VK_RECORD_FAST_CMDS; i++) {
         if (atomic_load_explicit(&rec->fast[i], memory_order_relaxed) == NULL) {
            atomic_store_explicit(&rec->fast[i], handle, memory_order_relaxed);
            break;
         }
      }
   }
   return true;
}

void
ps5vk_record_end_cmd(struct ps5vk_device *device, struct ps5vk_cmd_buffer *cmd_buffer)
{
   struct ps5vk_recorder *const rec = device->recorder;
   if (rec == NULL)
      return;
   /* Its last command is before the head: the fast wrappers kept no count. */
   if (ps5vk_record_fast_remove(rec, vk_command_buffer_to_handle(&cmd_buffer->vk)))
      cmd_buffer->record_seq = rec->head;
}

void
ps5vk_record_forget_cmd(struct ps5vk_device *device, struct ps5vk_cmd_buffer *cmd_buffer)
{
   struct ps5vk_recorder *const rec = device->recorder;
   if (rec != NULL)
      ps5vk_record_fast_remove(rec, vk_command_buffer_to_handle(&cmd_buffer->vk));
}

/* Waits until the ring has room for bytes more at the head: the recorder is a
 * whole ring behind. */
static void
ps5vk_record_room(struct ps5vk_recorder *rec, uint32_t bytes)
{
   if (rec->head + bytes - rec->done_seen <= PS5VK_RECORD_RING_BYTES)
      return;
   rec->done_seen = atomic_load_explicit(&rec->done, memory_order_acquire);
   if (rec->head + bytes - rec->done_seen <= PS5VK_RECORD_RING_BYTES)
      return;
   rec->app_space_waits++;
   ps5vk_record_flush(rec);
   ps5vk_record_wait(rec, rec->head + bytes - PS5VK_RECORD_RING_BYTES);
}

/* The reservation's slow path: a record that would cross the ring's end
 * leaves a wrap record there and starts at the beginning, and a ring with no
 * room waits. */
static void *
ps5vk_record_reserve_slow(struct ps5vk_recorder *rec, uint32_t bytes)
{
   uint32_t at = (uint32_t)rec->head & PS5VK_RECORD_RING_MASK;
   if (at + bytes > PS5VK_RECORD_RING_BYTES) {
      /* The records are multiples of 8, so the end has room for the wrap's
       * type and size. */
      ps5vk_record_room(rec, 8);
      struct ps5vk_record_head *const wrap = (struct ps5vk_record_head *)(rec->ring + at);
      wrap->type = PS5VK_RECORD_WRAP;
      wrap->bytes = PS5VK_RECORD_RING_BYTES - at;
      rec->head += PS5VK_RECORD_RING_BYTES - at;
      at = 0;
   }
   ps5vk_record_room(rec, bytes);
   return rec->ring + at;
}

/* Room for a record at the head (the owner's alone); the record goes over
 * with ps5vk_record_commit. */
static inline void *
ps5vk_record_reserve(struct ps5vk_recorder *rec, uint32_t bytes)
{
   const uint64_t head = rec->head;
   const uint32_t at = (uint32_t)head & PS5VK_RECORD_RING_MASK;
   /* The line a few records on was read on the recorder's CPU a lap ago: ask
    * for it to be writable here before the writes reach it. */
   __builtin_prefetch(rec->ring + ((at + PS5VK_RECORD_PREFETCH_WRITE) & PS5VK_RECORD_RING_MASK), 1,
                      3);
   if (likely(at + bytes <= PS5VK_RECORD_RING_BYTES &&
              head + bytes - rec->done_seen <= PS5VK_RECORD_RING_BYTES))
      return rec->ring + at;
   return ps5vk_record_reserve_slow(rec, bytes);
}

/* A fast wrapper's record is written: it counts, and goes over at an action
 * or with a full batch. */
static inline void
ps5vk_record_commit(struct ps5vk_recorder *rec, uint32_t bytes, bool action)
{
   rec->head += bytes;
   rec->app_items++;
   rec->app_fast++;
   if ((action && !rec->lazy) || rec->head - rec->published_local >= rec->batch_bytes)
      ps5vk_record_flush(rec);
}

/* Puts one copied command in the ring (the owner's alone). */
static inline void
ps5vk_record_put(struct ps5vk_recorder *rec, struct ps5vk_cmd_buffer *cmd_buffer,
                 struct vk_cmd_queue_entry *entry)
{
   struct ps5vk_record_entry *const r = ps5vk_record_reserve(rec, sizeof(*r));
   r->head = (struct ps5vk_record_head){
      .type = PS5VK_RECORD_ENTRY,
      .bytes = sizeof(*r),
      .cmd = vk_command_buffer_to_handle(&cmd_buffer->vk),
   };
   r->entry = entry;
   rec->head += sizeof(*r);
   rec->app_items++;
}

/* Moves what the command buffer's queue holds to the ring. */
static inline void
ps5vk_record_take_queue(struct ps5vk_recorder *rec, struct ps5vk_cmd_buffer *cmd_buffer)
{
   struct vk_cmd_queue *const queue = &cmd_buffer->vk.cmd_queue;
   /* A primary's queue holds only what the wrapper's call just copied (one
    * command, as a rule): each copy leaves it for the ring, where the
    * recorder's thread owns its link. */
   while (!list_is_empty(&queue->cmds)) {
      struct vk_cmd_queue_entry *const entry =
         list_first_entry(&queue->cmds, struct vk_cmd_queue_entry, cmd_link);
      list_del(&entry->cmd_link);
      ps5vk_record_put(rec, cmd_buffer, entry);
   }
}

/* The hand-over after a command's copy. */
static inline void
ps5vk_record_after_put(struct ps5vk_recorder *rec, struct ps5vk_cmd_buffer *cmd_buffer, bool action)
{
   cmd_buffer->record_seq = rec->head;
   /* pcsx2-vk (vk-285-87): vk_recbatch hands over in batches only. */
   if ((action && !rec->lazy) || rec->head - rec->published_local >= rec->batch_bytes)
      ps5vk_record_flush(rec);
}

void
ps5vk_record_publish(struct ps5vk_device *device, VkCommandBuffer command_buffer, bool action)
{
   struct ps5vk_recorder *const rec = device->recorder;
   struct ps5vk_cmd_buffer *const cmd_buffer = ps5vk_cmd_buffer_from_handle(command_buffer);
   ps5vk_record_take_queue(rec, cmd_buffer);
   ps5vk_record_after_put(rec, cmd_buffer, action);
}

/*
 * pcsx2-vk (vk-285-92): leaner copies of the two commands PCSX2 records
 * around every draw, vkCmdBindDescriptorSets (its uniform buffers) and
 * vkCmdPushDescriptorSet (its textures). Mesa's vk_cmd_enqueue copies take a
 * reference on the pipeline layout per call (a locked add, and a locked
 * subtract at the command buffer's reset) and allocate every array
 * separately; with the list hand-over and the wrapper they were ~6% of
 * PCSX2's GS thread in Shadow of the Colossus's heavy view (vk-285-90's
 * profile, ~7,000 draws a frame). These make the same vk_cmd_queue_entry in
 * one allocation, reference a layout once per run of commands that use it
 * (the queue's last reference is the same layout: it stays referenced until
 * the queue is reset, as Mesa's own copies keep it), and put the entry in the
 * ring directly. A push with any pNext (inline uniform blocks, acceleration
 * structures) takes Mesa's copy. Since vk-285-97 they serve only the
 * recordings the fast wrappers don't take. Needs proper testing.
 */
static inline void
ps5vk_record_ref_layout(struct vk_cmd_queue *queue, VkPipelineLayout layout)
{
   VK_FROM_HANDLE(vk_pipeline_layout, vklayout, layout);
   const unsigned count = util_dynarray_num_elements(&queue->pipeline_layouts, struct vk_pipeline_layout *);
   if (count != 0 &&
       *util_dynarray_element(&queue->pipeline_layouts, struct vk_pipeline_layout *, count - 1) == vklayout)
      return;
   vk_pipeline_layout_ref(vklayout);
   util_dynarray_append(&queue->pipeline_layouts, vklayout);
}

static inline size_t
ps5vk_record_entry_bytes(enum vk_cmd_type type)
{
   return ALIGN_POT(vk_cmd_queue_type_sizes[type], 8);
}

void
ps5vk_record_lean_bind_descriptor_sets(struct ps5vk_device *device, VkCommandBuffer command_buffer,
                                       VkPipelineBindPoint pipeline_bind_point, VkPipelineLayout layout,
                                       uint32_t first_set, uint32_t set_count, const VkDescriptorSet *sets,
                                       uint32_t dynamic_offset_count, const uint32_t *dynamic_offsets)
{
   struct ps5vk_recorder *const rec = device->recorder;
   struct ps5vk_cmd_buffer *const cmd_buffer = ps5vk_cmd_buffer_from_handle(command_buffer);
   if (vk_command_buffer_has_error(&cmd_buffer->vk))
      return;
   struct vk_cmd_queue *const queue = &cmd_buffer->vk.cmd_queue;
   const size_t head = ps5vk_record_entry_bytes(VK_CMD_BIND_DESCRIPTOR_SETS);
   const size_t sets_bytes = sets != NULL ? ALIGN_POT(sizeof(VkDescriptorSet) * set_count, 8) : 0;
   const size_t offsets_bytes = dynamic_offsets != NULL ? sizeof(uint32_t) * dynamic_offset_count : 0;
   struct vk_cmd_queue_entry *const cmd = linear_alloc_child(queue->ctx, head + sets_bytes + offsets_bytes);
   if (cmd == NULL) {
      vk_command_buffer_set_error(&cmd_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   char *const tail = (char *)cmd + head;
   cmd->type = VK_CMD_BIND_DESCRIPTOR_SETS;
   cmd->u.bind_descriptor_sets.pipeline_bind_point = pipeline_bind_point;
   cmd->u.bind_descriptor_sets.layout = layout;
   cmd->u.bind_descriptor_sets.first_set = first_set;
   cmd->u.bind_descriptor_sets.descriptor_set_count = set_count;
   cmd->u.bind_descriptor_sets.descriptor_sets = NULL;
   if (sets != NULL) {
      cmd->u.bind_descriptor_sets.descriptor_sets = (VkDescriptorSet *)tail;
      memcpy(tail, sets, sizeof(VkDescriptorSet) * set_count);
   }
   cmd->u.bind_descriptor_sets.dynamic_offset_count = dynamic_offset_count;
   cmd->u.bind_descriptor_sets.dynamic_offsets = NULL;
   if (dynamic_offsets != NULL) {
      cmd->u.bind_descriptor_sets.dynamic_offsets = (uint32_t *)(tail + sets_bytes);
      memcpy(tail + sets_bytes, dynamic_offsets, sizeof(uint32_t) * dynamic_offset_count);
   }
   ps5vk_record_ref_layout(queue, layout);
   ps5vk_record_take_queue(rec, cmd_buffer); /* nothing, as a rule: keeps the order if not */
   ps5vk_record_put(rec, cmd_buffer, cmd);
   ps5vk_record_after_put(rec, cmd_buffer, false);
}

static inline size_t
ps5vk_record_write_info_bytes(const VkWriteDescriptorSet *write)
{
   switch (write->descriptorType) {
   case VK_DESCRIPTOR_TYPE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
      return ALIGN_POT(sizeof(VkDescriptorImageInfo) * write->descriptorCount, 8);
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      return ALIGN_POT(sizeof(VkBufferView) * write->descriptorCount, 8);
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      return ALIGN_POT(sizeof(VkDescriptorBufferInfo) * write->descriptorCount, 8);
   default:
      return 0;
   }
}

void
ps5vk_record_lean_push_descriptor_set(struct ps5vk_device *device, VkCommandBuffer command_buffer,
                                      VkPipelineBindPoint pipeline_bind_point, VkPipelineLayout layout,
                                      uint32_t set, uint32_t write_count, const VkWriteDescriptorSet *writes)
{
   struct ps5vk_recorder *const rec = device->recorder;
   struct ps5vk_cmd_buffer *const cmd_buffer = ps5vk_cmd_buffer_from_handle(command_buffer);
   size_t infos_bytes = 0;
   for (uint32_t i = 0; i < write_count; i++) {
      if (writes[i].pNext != NULL) {
         /* Mesa's copy knows the chains. */
         device->record_enqueue.CmdPushDescriptorSet(command_buffer, pipeline_bind_point, layout, set,
                                                     write_count, writes);
         ps5vk_record_publish(device, command_buffer, false);
         return;
      }
      infos_bytes += ps5vk_record_write_info_bytes(&writes[i]);
   }
   if (vk_command_buffer_has_error(&cmd_buffer->vk))
      return;
   struct vk_cmd_queue *const queue = &cmd_buffer->vk.cmd_queue;
   const size_t head = ps5vk_record_entry_bytes(VK_CMD_PUSH_DESCRIPTOR_SET);
   const size_t writes_bytes = writes != NULL ? sizeof(VkWriteDescriptorSet) * write_count : 0;
   struct vk_cmd_queue_entry *const cmd =
      linear_alloc_child(queue->ctx, head + ALIGN_POT(writes_bytes, 8) + infos_bytes);
   if (cmd == NULL) {
      vk_command_buffer_set_error(&cmd_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   cmd->type = VK_CMD_PUSH_DESCRIPTOR_SET;
   cmd->u.push_descriptor_set.pipeline_bind_point = pipeline_bind_point;
   cmd->u.push_descriptor_set.layout = layout;
   cmd->u.push_descriptor_set.set = set;
   cmd->u.push_descriptor_set.descriptor_write_count = write_count;
   cmd->u.push_descriptor_set.descriptor_writes = NULL;
   if (writes != NULL) {
      VkWriteDescriptorSet *const dst = (VkWriteDescriptorSet *)((char *)cmd + head);
      char *info = (char *)dst + ALIGN_POT(writes_bytes, 8);
      memcpy(dst, writes, writes_bytes);
      for (uint32_t i = 0; i < write_count; i++) {
         const size_t bytes = ps5vk_record_write_info_bytes(&writes[i]);
         if (bytes == 0)
            continue;
         switch (writes[i].descriptorType) {
         case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
         case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            memcpy(info, writes[i].pTexelBufferView, sizeof(VkBufferView) * writes[i].descriptorCount);
            dst[i].pTexelBufferView = (const VkBufferView *)info;
            break;
         case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
         case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
         case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
         case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            memcpy(info, writes[i].pBufferInfo, sizeof(VkDescriptorBufferInfo) * writes[i].descriptorCount);
            dst[i].pBufferInfo = (const VkDescriptorBufferInfo *)info;
            break;
         default:
            memcpy(info, writes[i].pImageInfo, sizeof(VkDescriptorImageInfo) * writes[i].descriptorCount);
            dst[i].pImageInfo = (const VkDescriptorImageInfo *)info;
            break;
         }
         info += bytes;
      }
      cmd->u.push_descriptor_set.descriptor_writes = dst;
   }
   ps5vk_record_ref_layout(queue, layout);
   ps5vk_record_take_queue(rec, cmd_buffer);
   ps5vk_record_put(rec, cmd_buffer, cmd);
   ps5vk_record_after_put(rec, cmd_buffer, false);
}

/*
 * pcsx2-vk (vk-285-97): the fast wrappers (see the top of the file). Each one
 * writes its record at the ring's head when its command buffer is on the list,
 * and otherwise calls the generated wrapper, which decides as before.
 */
VKAPI_ATTR void VKAPI_CALL
ps5vk_record_fast_CmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount,
                          uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance)
{
   struct ps5vk_recorder *const rec = ps5vk_record_fast_recorder(commandBuffer);
   if (likely(rec != NULL)) {
      struct ps5vk_record_draw *const r = ps5vk_record_reserve(rec, sizeof(*r));
      r->head = (struct ps5vk_record_head){PS5VK_RECORD_DRAW, sizeof(*r), commandBuffer};
      r->vertex_count = vertexCount;
      r->instance_count = instanceCount;
      r->first_vertex = firstVertex;
      r->first_instance = firstInstance;
      ps5vk_record_commit(rec, sizeof(*r), true);
      return;
   }
   ps5vk_record_CmdDraw(commandBuffer, vertexCount, instanceCount, firstVertex, firstInstance);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_record_fast_CmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount,
                                 uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
                                 uint32_t firstInstance)
{
   struct ps5vk_recorder *const rec = ps5vk_record_fast_recorder(commandBuffer);
   if (likely(rec != NULL)) {
      struct ps5vk_record_draw_indexed *const r = ps5vk_record_reserve(rec, sizeof(*r));
      r->head = (struct ps5vk_record_head){PS5VK_RECORD_DRAW_INDEXED, sizeof(*r), commandBuffer};
      r->index_count = indexCount;
      r->instance_count = instanceCount;
      r->first_index = firstIndex;
      r->vertex_offset = vertexOffset;
      r->first_instance = firstInstance;
      r->pad = 0;
      ps5vk_record_commit(rec, sizeof(*r), true);
      return;
   }
   ps5vk_record_CmdDrawIndexed(commandBuffer, indexCount, instanceCount, firstIndex, vertexOffset,
                               firstInstance);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_record_fast_CmdBindPipeline(VkCommandBuffer commandBuffer,
                                  VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline)
{
   struct ps5vk_recorder *const rec = ps5vk_record_fast_recorder(commandBuffer);
   if (likely(rec != NULL)) {
      struct ps5vk_record_bind_pipeline *const r = ps5vk_record_reserve(rec, sizeof(*r));
      r->head = (struct ps5vk_record_head){PS5VK_RECORD_BIND_PIPELINE, sizeof(*r), commandBuffer};
      r->pipeline = pipeline;
      r->bind_point = (uint32_t)pipelineBindPoint;
      r->pad = 0;
      ps5vk_record_commit(rec, sizeof(*r), false);
      return;
   }
   ps5vk_record_CmdBindPipeline(commandBuffer, pipelineBindPoint, pipeline);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_record_fast_CmdBindDescriptorSets(VkCommandBuffer commandBuffer,
                                        VkPipelineBindPoint pipelineBindPoint,
                                        VkPipelineLayout layout, uint32_t firstSet,
                                        uint32_t descriptorSetCount,
                                        const VkDescriptorSet *pDescriptorSets,
                                        uint32_t dynamicOffsetCount,
                                        const uint32_t *pDynamicOffsets)
{
   struct ps5vk_recorder *const rec = ps5vk_record_fast_recorder(commandBuffer);
   const uint32_t set_count = pDescriptorSets != NULL ? descriptorSetCount : 0;
   const uint32_t offset_count = pDynamicOffsets != NULL ? dynamicOffsetCount : 0;
   const uint32_t bytes = (uint32_t)sizeof(struct ps5vk_record_bind_sets) +
                          (uint32_t)sizeof(VkDescriptorSet) * set_count +
                          ALIGN_POT((uint32_t)sizeof(uint32_t) * offset_count, 8);
   if (likely(rec != NULL && set_count <= 64 && offset_count <= 128)) {
      struct ps5vk_record_bind_sets *const r = ps5vk_record_reserve(rec, bytes);
      r->head = (struct ps5vk_record_head){PS5VK_RECORD_BIND_SETS, bytes, commandBuffer};
      r->layout = layout;
      r->bind_point = (uint32_t)pipelineBindPoint;
      r->first_set = firstSet;
      r->set_count = set_count;
      r->offset_count = offset_count;
      VkDescriptorSet *const sets = (VkDescriptorSet *)(r + 1);
      for (uint32_t i = 0; i < set_count; i++)
         sets[i] = pDescriptorSets[i];
      uint32_t *const offsets = (uint32_t *)(sets + set_count);
      for (uint32_t i = 0; i < offset_count; i++)
         offsets[i] = pDynamicOffsets[i];
      ps5vk_record_commit(rec, bytes, false);
      return;
   }
   ps5vk_record_CmdBindDescriptorSets(commandBuffer, pipelineBindPoint, layout, firstSet,
                                      descriptorSetCount, pDescriptorSets, dynamicOffsetCount,
                                      pDynamicOffsets);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_record_fast_CmdPushDescriptorSet(VkCommandBuffer commandBuffer,
                                       VkPipelineBindPoint pipelineBindPoint,
                                       VkPipelineLayout layout, uint32_t set,
                                       uint32_t descriptorWriteCount,
                                       const VkWriteDescriptorSet *pDescriptorWrites)
{
   struct ps5vk_recorder *const rec = ps5vk_record_fast_recorder(commandBuffer);
   if (likely(rec != NULL && descriptorWriteCount <= PS5VK_RECORD_PUSH_WRITES)) {
      uint32_t bytes = sizeof(struct ps5vk_record_push_set);
      bool packable = true;
      for (uint32_t i = 0; i < descriptorWriteCount; i++) {
         const VkWriteDescriptorSet *const write = &pDescriptorWrites[i];
         const uint32_t info = ps5vk_record_info_bytes(write->descriptorType, write->descriptorCount);
         packable &= write->pNext == NULL && info != 0;
         bytes += (uint32_t)sizeof(struct ps5vk_record_push_write) + info;
      }
      if (likely(packable && bytes <= PS5VK_RECORD_MAX_BYTES)) {
         struct ps5vk_record_push_set *const r = ps5vk_record_reserve(rec, bytes);
         r->head = (struct ps5vk_record_head){PS5VK_RECORD_PUSH_SET, bytes, commandBuffer};
         r->layout = layout;
         r->bind_point = (uint32_t)pipelineBindPoint;
         r->set = set;
         r->write_count = descriptorWriteCount;
         r->pad = 0;
         uint8_t *at = (uint8_t *)(r + 1);
         for (uint32_t i = 0; i < descriptorWriteCount; i++) {
            const VkWriteDescriptorSet *const write = &pDescriptorWrites[i];
            struct ps5vk_record_push_write *const out = (struct ps5vk_record_push_write *)at;
            out->binding = write->dstBinding;
            out->element = write->dstArrayElement;
            out->count = write->descriptorCount;
            out->type = write->descriptorType;
            at += sizeof(*out);
            switch (write->descriptorType) {
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
               VkBufferView *const views = (VkBufferView *)at;
               for (uint32_t j = 0; j < write->descriptorCount; j++)
                  views[j] = write->pTexelBufferView[j];
               at += sizeof(VkBufferView) * write->descriptorCount;
               break;
            }
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: {
               VkDescriptorBufferInfo *const infos = (VkDescriptorBufferInfo *)at;
               for (uint32_t j = 0; j < write->descriptorCount; j++)
                  infos[j] = write->pBufferInfo[j];
               at += sizeof(VkDescriptorBufferInfo) * write->descriptorCount;
               break;
            }
            default: {
               VkDescriptorImageInfo *const infos = (VkDescriptorImageInfo *)at;
               for (uint32_t j = 0; j < write->descriptorCount; j++)
                  infos[j] = write->pImageInfo[j];
               at += sizeof(VkDescriptorImageInfo) * write->descriptorCount;
               break;
            }
            }
         }
         ps5vk_record_commit(rec, bytes, false);
         return;
      }
   }
   ps5vk_record_CmdPushDescriptorSet(commandBuffer, pipelineBindPoint, layout, set,
                                     descriptorWriteCount, pDescriptorWrites);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_record_fast_CmdSetViewport(VkCommandBuffer commandBuffer, uint32_t firstViewport,
                                 uint32_t viewportCount, const VkViewport *pViewports)
{
   struct ps5vk_recorder *const rec = ps5vk_record_fast_recorder(commandBuffer);
   const uint32_t bytes = (uint32_t)sizeof(struct ps5vk_record_rects) +
                          (uint32_t)sizeof(VkViewport) * viewportCount;
   if (likely(rec != NULL && viewportCount <= 16)) {
      struct ps5vk_record_rects *const r = ps5vk_record_reserve(rec, bytes);
      r->head = (struct ps5vk_record_head){PS5VK_RECORD_SET_VIEWPORT, bytes, commandBuffer};
      r->first = firstViewport;
      r->count = viewportCount;
      VkViewport *const out = (VkViewport *)(r + 1);
      for (uint32_t i = 0; i < viewportCount; i++)
         out[i] = pViewports[i];
      ps5vk_record_commit(rec, bytes, false);
      return;
   }
   ps5vk_record_CmdSetViewport(commandBuffer, firstViewport, viewportCount, pViewports);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_record_fast_CmdSetScissor(VkCommandBuffer commandBuffer, uint32_t firstScissor,
                                uint32_t scissorCount, const VkRect2D *pScissors)
{
   struct ps5vk_recorder *const rec = ps5vk_record_fast_recorder(commandBuffer);
   const uint32_t bytes = (uint32_t)sizeof(struct ps5vk_record_rects) +
                          (uint32_t)sizeof(VkRect2D) * scissorCount;
   if (likely(rec != NULL && scissorCount <= 16)) {
      struct ps5vk_record_rects *const r = ps5vk_record_reserve(rec, bytes);
      r->head = (struct ps5vk_record_head){PS5VK_RECORD_SET_SCISSOR, bytes, commandBuffer};
      r->first = firstScissor;
      r->count = scissorCount;
      VkRect2D *const out = (VkRect2D *)(r + 1);
      for (uint32_t i = 0; i < scissorCount; i++)
         out[i] = pScissors[i];
      ps5vk_record_commit(rec, bytes, false);
      return;
   }
   ps5vk_record_CmdSetScissor(commandBuffer, firstScissor, scissorCount, pScissors);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_record_fast_CmdSetBlendConstants(VkCommandBuffer commandBuffer, const float blendConstants[4])
{
   struct ps5vk_recorder *const rec = ps5vk_record_fast_recorder(commandBuffer);
   if (likely(rec != NULL)) {
      struct ps5vk_record_blend_constants *const r = ps5vk_record_reserve(rec, sizeof(*r));
      r->head = (struct ps5vk_record_head){PS5VK_RECORD_SET_BLEND_CONSTANTS, sizeof(*r),
                                           commandBuffer};
      memcpy(r->constants, blendConstants, sizeof(r->constants));
      ps5vk_record_commit(rec, sizeof(*r), false);
      return;
   }
   ps5vk_record_CmdSetBlendConstants(commandBuffer, blendConstants);
}

VkResult
ps5vk_record_init(struct ps5vk_device *device)
{
   void *const allocation = calloc(1, sizeof(struct ps5vk_recorder) + PS5VK_RECORD_LINE);
   if (allocation == NULL)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   struct ps5vk_recorder *const rec =
      (struct ps5vk_recorder *)ALIGN_POT((uintptr_t)allocation, PS5VK_RECORD_LINE);
   rec->allocation = allocation;
   rec->device = device;
   /* pcsx2-vk (vk-285-97): the ring, on pages of its own. */
   rec->ring_allocation = malloc(PS5VK_RECORD_RING_BYTES + 4096u);
   if (rec->ring_allocation == NULL) {
      free(allocation);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   rec->ring = (uint8_t *)ALIGN_POT((uintptr_t)rec->ring_allocation, (uintptr_t)4096);
   rec->batch_bytes = PS5VK_RECORD_BATCH_BYTES;
   /* Read by the recorder's thread from its first idle moment on (vk-285-87). */
   device->record_idle_spins = PS5VK_RECORD_IDLE_SPINS;
   device->record_lazy = false;
   device->record_fast_off = false;
   if (mtx_init(&rec->lock, mtx_plain) != thrd_success) {
      free(rec->ring_allocation);
      free(allocation);
      return vk_error(device, VK_ERROR_INITIALIZATION_FAILED);
   }
   if (cnd_init(&rec->wake) != thrd_success) {
      mtx_destroy(&rec->lock);
      free(rec->ring_allocation);
      free(allocation);
      return vk_error(device, VK_ERROR_INITIALIZATION_FAILED);
   }
   if (cnd_init(&rec->idle) != thrd_success) {
      cnd_destroy(&rec->wake);
      mtx_destroy(&rec->lock);
      free(rec->ring_allocation);
      free(allocation);
      return vk_error(device, VK_ERROR_INITIALIZATION_FAILED);
   }

   /* The thread, on a stack this driver owns, whose range then identifies the
    * recorder's own calls (ps5vk_record_on_worker); failing that, a stack of
    * the size asked for, identified by the thread's handle. */
   pthread_attr_t attributes;
   int created = pthread_attr_init(&attributes);
   void *stack = NULL;
   bool own_stack = false;
   if (created == 0) {
      stack = malloc(PS5VK_RECORD_STACK_BYTES);
      created = stack != NULL
                   ? pthread_attr_setstack(&attributes, stack, PS5VK_RECORD_STACK_BYTES)
                   : -1;
      own_stack = created == 0;
      if (created != 0)
         created = pthread_attr_setstacksize(&attributes, PS5VK_RECORD_STACK_BYTES);
      if (!own_stack) {
         free(stack);
         stack = NULL;
      }
      /* The range is known before the thread runs a command. */
      device->record_stack_low = own_stack ? (uintptr_t)stack : 0;
      device->record_stack_bytes = own_stack ? PS5VK_RECORD_STACK_BYTES : 0;
      rec->stack_low = device->record_stack_low;
      rec->stack_bytes = device->record_stack_bytes;
      device->recorder = rec;
      if (created == 0)
         created = pthread_create(&rec->thread, &attributes, ps5vk_record_worker, rec);
      pthread_attr_destroy(&attributes);
   }
   if (created != 0) {
      device->recorder = NULL;
      device->record_stack_low = 0;
      device->record_stack_bytes = 0;
      free(stack);
      cnd_destroy(&rec->idle);
      cnd_destroy(&rec->wake);
      mtx_destroy(&rec->lock);
      free(rec->ring_allocation);
      free(allocation);
      fprintf(stderr, "[ps5vk] recorder: the thread could not be started (%d); recording stays "
                      "on the application's thread\n", created);
      return VK_ERROR_INITIALIZATION_FAILED;
   }
   rec->stack = stack;
   rec->started = true;
   rec->last_tsc = ps5vk_record_ticks();
   rec->last_ns = os_time_get_nano();

   /* The application's table: what it held, Mesa's copies of every command,
    * and the wrappers in the places of the commands and of the calls that
    * wait for the recorder. */
   device->record_direct = device->vk.dispatch_table;
   memset(&device->record_enqueue, 0, sizeof(device->record_enqueue));
   vk_device_dispatch_table_from_entrypoints(&device->record_enqueue,
                                             &vk_cmd_enqueue_device_entrypoints, true);
   ps5vk_record_install(&device->vk.dispatch_table);
   device->record_on = true;
   /* pcsx2-vk (vk-285-97): the fast wrappers serve the first device with a
    * recorder whose thread's stack tells its calls apart. */
   struct ps5vk_recorder *expected = NULL;
   const bool fast = own_stack && atomic_compare_exchange_strong(&ps5vk_record_fast_rec, &expected, rec);
   fprintf(stderr, "[ps5vk] recorder: primary command buffers are encoded on the driver's own "
                   "thread (stack %s, ring %u KiB, hand-over every action or %u bytes, fast "
                   "wrappers %s)\n",
           own_stack ? "owned" : "by size", PS5VK_RECORD_RING_BYTES >> 10, PS5VK_RECORD_BATCH_BYTES,
           fast ? "on" : "off");
   return VK_SUCCESS;
}

void
ps5vk_record_finish(struct ps5vk_device *device)
{
   struct ps5vk_recorder *const rec = device->recorder;
   if (rec == NULL)
      return;
   ps5vk_record_sync(device);
   mtx_lock(&rec->lock);
   atomic_store(&rec->exit, true);
   cnd_signal(&rec->wake);
   mtx_unlock(&rec->lock);
   pthread_join(rec->thread, NULL);
   /* The application's table goes back to what it was: a call that races the
    * device's destruction is the application's bug either way, but not one
    * into a freed recorder. */
   device->vk.dispatch_table = device->record_direct;
   struct ps5vk_recorder *expected = rec;
   atomic_compare_exchange_strong(&ps5vk_record_fast_rec, &expected, NULL);
   device->recorder = NULL;
   device->record_stack_low = 0;
   device->record_stack_bytes = 0;
   free(rec->stack);
   cnd_destroy(&rec->idle);
   cnd_destroy(&rec->wake);
   mtx_destroy(&rec->lock);
   free(rec->ring_allocation);
   free(rec->allocation);
}

/* The two CPUs a histogram's samples fell on most, as "cpu:percent,cpu:percent",
 * and the histogram cleared. */
static void
ps5vk_record_cpus(uint32_t *histogram, char *out, size_t out_size)
{
   uint32_t counts[16];
   memcpy(counts, histogram, sizeof(counts));
   memset(histogram, 0, sizeof(counts));
   uint64_t total = 0;
   int first = -1, second = -1;
   for (int cpu = 0; cpu < 16; cpu++) {
      total += counts[cpu];
      if (counts[cpu] == 0)
         continue;
      if (first < 0 || counts[cpu] > counts[first]) {
         second = first;
         first = cpu;
      } else if (second < 0 || counts[cpu] > counts[second]) {
         second = cpu;
      }
   }
   if (total == 0) {
      snprintf(out, out_size, "-");
      return;
   }
   if (second < 0)
      snprintf(out, out_size, "%d:%u", first, (unsigned)(counts[first] * 100u / total));
   else
      snprintf(out, out_size, "%d:%u,%d:%u", first, (unsigned)(counts[first] * 100u / total), second,
               (unsigned)(counts[second] * 100u / total));
}

void
ps5vk_record_report(struct ps5vk_device *device, uint64_t frames)
{
   struct ps5vk_recorder *const rec = device->recorder;
   if (rec == NULL || frames == 0)
      return;
   /* The counters only grow; the report reads them from whichever thread
    * flips, so it prints their growth since the last report. */
   const uint64_t items = rec->app_items, fast = rec->app_fast, flushes = rec->app_flushes;
   const uint64_t waits = rec->app_waits;
   const uint64_t wait_ticks = rec->app_wait_ticks, space_waits = rec->app_space_waits;
   const uint64_t wakes = rec->app_wakes, worker_ticks = rec->worker_ticks;
   const uint64_t sleeps = rec->worker_sleeps, bytes = rec->head;
   const uint64_t tsc = ps5vk_record_ticks(), ns = os_time_get_nano();
   const double ticks_per_ms =
      ns > rec->last_ns ? (double)(tsc - rec->last_tsc) / ((double)(ns - rec->last_ns) / 1e6) : 0.0;
   const double per_frame = 1.0 / (double)frames;
   char recorder_cpus[32], queue_cpus[32];
   ps5vk_record_cpus(rec->worker_cpus, recorder_cpus, sizeof(recorder_cpus));
   ps5vk_record_cpus(device->queue.worker_cpus, queue_cpus, sizeof(queue_cpus));
   const uint64_t new_items = items - rec->last_items;
   if (ticks_per_ms > 0.0)
      fprintf(stderr,
              "[ps5vk] recorder commands/frame=%.1f handovers/frame=%.1f app_waits/frame=%.2f "
              "app_wait_ms/frame=%.3f ring_full=%" PRIu64 " wakes/frame=%.2f worker_ms/frame=%.3f "
              "worker_sleeps/frame=%.2f new_recordings=%s spin=%u batch=%s cpu recorder=%s "
              "queue=%s ring_kb/frame=%.1f fast=%.0f%%\n",
              (double)new_items * per_frame,
              (double)(flushes - rec->last_flushes) * per_frame,
              (double)(waits - rec->last_waits) * per_frame,
              (double)(wait_ticks - rec->last_wait_ticks) / ticks_per_ms * per_frame,
              space_waits - rec->last_space_waits, (double)(wakes - rec->last_wakes) * per_frame,
              (double)(worker_ticks - rec->last_worker_ticks) / ticks_per_ms * per_frame,
              (double)(sleeps - rec->last_sleeps) * per_frame,
              device->record_on ? (device->record_fast_off ? "threaded (vk_recslow)" : "threaded")
                                : "on the application's thread",
              device->record_idle_spins, device->record_lazy ? "lazy" : "actions", recorder_cpus,
              queue_cpus, (double)(bytes - rec->last_bytes) / 1024.0 * per_frame,
              new_items != 0 ? 100.0 * (double)(fast - rec->last_fast) / (double)new_items : 0.0);
   rec->last_items = items;
   rec->last_fast = fast;
   rec->last_flushes = flushes;
   rec->last_waits = waits;
   rec->last_wait_ticks = wait_ticks;
   rec->last_space_waits = space_waits;
   rec->last_wakes = wakes;
   rec->last_bytes = bytes;
   rec->last_worker_ticks = worker_ticks;
   rec->last_sleeps = sleeps;
   rec->last_tsc = tsc;
   rec->last_ns = ns;
}

uint32_t
ps5vk_debug_threads(VkDevice _device, pthread_t *recorder, pthread_t *queue_worker)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   uint32_t found = 0;
   if (device == NULL)
      return 0;
   if (device->recorder != NULL && device->recorder->started) {
      if (recorder != NULL)
         *recorder = device->recorder->thread;
      found |= 1u;
   }
   if (device->queue_initialized && device->queue.jobs_initialized) {
      mtx_lock(&device->queue.jobs_lock);
      const bool started = device->queue.worker_started;
      if (started && queue_worker != NULL)
         *queue_worker = device->queue.worker;
      mtx_unlock(&device->queue.jobs_lock);
      if (started)
         found |= 2u;
   }
   return found;
}
