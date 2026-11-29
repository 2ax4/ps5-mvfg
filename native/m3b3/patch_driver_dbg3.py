#!/usr/bin/env python3
"""Convert the driver's [dbg] markers from fprintf(stderr) to fd-level appends.
dup2 is refused in the game's process, so stdio never reaches our capture file;
open/write/close to /data works everywhere in this process (proven by crash.txt).
Transforms the existing marker lines in place (uniform template) and inserts a
per-file ps5vk_dbg() helper. Verifies counts: 9 markers in compute, 8 in pipeline."""
import os
import re
import sys

HELPER = '''
#include <fcntl.h>
#include <unistd.h>

/* [dbg] step marker: fd-level append to /data (no stdio: the title's dup2 is refused) */
static void ps5vk_dbg(const char *what)
{
   int fd = open("/data/gta6-lsfg-dbg.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
   if (fd >= 0) {
      (void)!write(fd, what, strlen(what));
      (void)!write(fd, "\\n", 1);
      close(fd);
   }
}
'''

pat = re.compile(r'   fprintf\(stderr, "\[dbg\] (.*?)\\n"\); fflush\(stderr\);')

def convert(path, expect, helper_anchor):
    text = open(path).read()
    found = pat.findall(text)
    if len(found) != expect:
        print(f"FAIL {path}: {len(found)} marker lines (need {expect}): {found}")
        sys.exit(1)
    text = pat.sub(r'   ps5vk_dbg("\1");', text)
    n = text.count(helper_anchor)
    if n != 1:
        print(f"FAIL {path}: helper anchor matched {n}x")
        sys.exit(1)
    text = text.replace(helper_anchor, helper_anchor + HELPER)
    open(path, "w").write(text)
    print(f"converted {path}: {expect} markers -> ps5vk_dbg ({', '.join(found)})")

convert(os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_compute.c"), 9,
        '#include "util/macros.h"\n')
convert(os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_pipeline.c"), 8,
        '#include "util/os_time.h"\n')
print("driver markers now fd-level")
