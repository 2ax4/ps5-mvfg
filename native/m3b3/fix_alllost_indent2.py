#!/usr/bin/env python3
"""Brace the remaining 3 flip-path lost-dbg insertions (queue.c 2460/2465/2470)."""
import os
import sys

path = os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_queue.c")
text = open(path).read()

def sub(old, new):
    global text
    n = text.count(old)
    if n != 1:
        print(f"FAIL: anchor matched {n}x:\n{old[:120]}")
        sys.exit(1)
    text = text.replace(old, new)

sub('''   int32_t result = sceAgcDriverSubmitDcb(&description);
   if (result != 0)
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "sceAgcDriverSubmitDcb failed for a flip: 0x%08x",
                               (unsigned)result);
   result = sceAgcSuspendPoint();
   if (result != 0)
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "sceAgcSuspendPoint failed after a flip: 0x%08x",
                               (unsigned)result);

   if (wait && ps5vk_queue_flip_wait(video, marker) != VK_SUCCESS)
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk,
                               "flip %" PRId64 " of buffer %u did not reach VideoOut within %d "
                               "vblinks", marker, buffer_index, PS5VK_FLIP_WAITS);'''.replace("vblinks", "vblanks"),
    '''   int32_t result = sceAgcDriverSubmitDcb(&description);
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
   }''')

open(path, "w").write(text)
print("braced the remaining 3 flip-path sites")
