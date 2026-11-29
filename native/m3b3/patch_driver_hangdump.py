#!/usr/bin/env python3
"""Make the driver's hang dump ALWAYS ON in this build: default the prefix to
/data/gta6-hang when PS5VK_HANG_DUMP is unset (the game's environ can't be extended)."""
import os
import sys

path = os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_queue.c")
text = open(path).read()

old = '''   const char *const prefix = getenv("PS5VK_HANG_DUMP");
   if (prefix == NULL || prefix[0] == '\\0')
      return;'''
new = '''   const char *prefix = getenv("PS5VK_HANG_DUMP");
   /* the game bring-up (M3d): the title's environ cannot be extended, so the dump is
    * always on in this build with a fixed prefix. */
   if (prefix == NULL || prefix[0] == '\\0')
      prefix = "/data/gta6-hang";'''

n = text.count(old)
assert n == 1, f"anchor matched {n}x"
open(path, "w").write(text.replace(old, new))
print("hang dump now always-on at /data/gta6-hang")
