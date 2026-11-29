#!/usr/bin/env python3
"""Brace the 4 lost-dbg insertions that broke -Werror indentation (queue.c)."""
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

sub('''         if (result != 0 || up != stream + words + wait_words)
            ps5vk_lost_dbg(__FILE__, __LINE__);
            return vk_queue_set_lost(&queue->vk,
                                     "the AGC helper did not write the wait packet of buffer %u: "
                                     "0x%08x", target->buffer_index, (unsigned)result);''',
    '''         if (result != 0 || up != stream + words + wait_words) {
            ps5vk_lost_dbg(__FILE__, __LINE__);
            return vk_queue_set_lost(&queue->vk,
                                     "the AGC helper did not write the wait packet of buffer %u: "
                                     "0x%08x", target->buffer_index, (unsigned)result);
         }''')

sub('''   if (buffer_index >= ps5vk_swapchain_images())
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "a flip of buffer %u of %u", buffer_index,
                               ps5vk_swapchain_images());''',
    '''   if (buffer_index >= ps5vk_swapchain_images()) {
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "a flip of buffer %u of %u", buffer_index,
                               ps5vk_swapchain_images());
   }''')

sub('''   if (ps5vk_queue_flip_wait(video, marker - 1) != VK_SUCCESS)
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk,
                               "flip %" PRId64 " did not reach VideoOut within %d vblanks",
                               marker - 1, PS5VK_FLIP_WAITS);''',
    '''   if (ps5vk_queue_flip_wait(video, marker - 1) != VK_SUCCESS) {
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk,
                               "flip %" PRId64 " did not reach VideoOut within %d vblanks",
                               marker - 1, PS5VK_FLIP_WAITS);
   }''')

sub('''   if (!sceAgcDcbSetFlip(&command, (uint32_t)video, (int)buffer_index, PS5VK_FLIP_MODE, marker) ||
       command.up > command.top)
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "the AGC helper did not write the flip of buffer %u",
                               buffer_index);''',
    '''   if (!sceAgcDcbSetFlip(&command, (uint32_t)video, (int)buffer_index, PS5VK_FLIP_MODE, marker) ||
       command.up > command.top) {
      ps5vk_lost_dbg(__FILE__, __LINE__);
      return vk_queue_set_lost(&queue->vk, "the AGC helper did not write the flip of buffer %u",
                               buffer_index);
   }''')

open(path, "w").write(text)
print("braced the 4 lost-dbg sites")
