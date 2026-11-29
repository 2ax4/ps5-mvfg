#!/usr/bin/env python3
"""Instrument EVERY vk_queue_set_lost(...) call site in the ps5vk driver: the line before
each call writes "LOST <file>:<line>" fd-level to /data/gta6-lsfg-agc.txt. Whatever sets the
frame loop's DEVICE_LOST will name itself."""
import os
import re
import sys

FILES = [
    "ps5vk_queue.c", "ps5vk_sync.c", "ps5vk_query.c", "ps5vk_wsi.c",
    "ps5vk_cmd_buffer.c", "ps5vk_device.c", "ps5vk_draw.c", "ps5vk_pipeline.c",
    "ps5vk_image.c", "ps5vk_memory.c", "ps5vk_descriptor_set.c",
]

HELPER = '''
/* the game bring-up (M3d): every queue-lost site reports itself fd-level (stderr is
 * unreachable inside the title). */
static void ps5vk_lost_dbg(const char *file, int line)
{
   int fd = open("/data/gta6-lsfg-agc.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
   if (fd >= 0) {
      char msg[96];
      int n = snprintf(msg, sizeof(msg), "LOST %s:%d\\n", file, line);
      if (n > 0)
         (void)!write(fd, msg, (size_t)n);
      close(fd);
   }
}
'''

def ensure_includes(text):
    if "#include <fcntl.h>" not in text:
        anchor = '#include "ps5vk_private.h"\n'
        if anchor in text:
            text = text.replace(anchor, anchor + "\n#include <fcntl.h>\n#include <unistd.h>\n", 1)
        else:
            # fall back: after the first #include line
            m = re.search(r'^#include .*\n', text, re.M)
            text = text[:m.end()] + "\n#include <fcntl.h>\n#include <unistd.h>\n" + text[m.end():]
    return text

total = 0
for name in FILES:
    path = os.path.expanduser(f"~/ps5hb-vk120/driver/{name}")
    try:
        text = open(path).read()
    except FileNotFoundError:
        continue
    lines = text.split("\n")
    hits = [i for i, l in enumerate(lines) if "vk_queue_set_lost(" in l]
    if not hits:
        continue
    # insert the helper before the first function definition (after the includes block)
    text = ensure_includes(text)
    lines = text.split("\n")
    # find a stable anchor: the first blank line after the last #include
    last_inc = max(i for i, l in enumerate(lines) if l.startswith("#include"))
    lines.insert(last_inc + 1, HELPER)
    # now walk backwards so insert indices stay valid; skip lines that are just the call in a comment
    hits = [i for i, l in enumerate(lines) if "vk_queue_set_lost(" in l and not l.strip().startswith("*")]
    for i in reversed(hits):
        indent = re.match(r"(\s*)", lines[i]).group(1)
        lines.insert(i, f"{indent}ps5vk_lost_dbg(__FILE__, __LINE__);")
    open(path, "w").write("\n".join(lines))
    print(f"{name}: {len(hits)} lost sites instrumented")
    total += len(hits)

print(f"total: {total} sites")
