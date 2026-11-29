#!/usr/bin/env python3
"""Brace the async-job lost-dbg site (queue.c ~1875)."""
import os
import sys

path = os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_queue.c")
text = open(path).read()

old = '''         if (result != VK_SUCCESS && !vk_queue_is_lost(&queue->vk))
            ps5vk_lost_dbg(__FILE__, __LINE__);
            vk_queue_set_lost(&queue->vk, "an asynchronous submission failed: %d", (int)result);'''
new = '''         if (result != VK_SUCCESS && !vk_queue_is_lost(&queue->vk)) {
            ps5vk_lost_dbg(__FILE__, __LINE__);
            vk_queue_set_lost(&queue->vk, "an asynchronous submission failed: %d", (int)result);
         }'''
n = text.count(old)
assert n == 1, f"anchor matched {n}x"
open(path, "w").write(text.replace(old, new))
print("braced the async-job site")
