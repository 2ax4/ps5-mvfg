#!/usr/bin/env python3
"""Patch the ps5vk driver's queue-lost sites to write the failing call + rc fd-level to
/data/gta6-lsfg-agc.txt (Mesa's log does not reach the console klog inside the game, so the
lost reason is otherwise invisible). Anchors must match exactly once."""
import os
import sys

path = os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_queue.c")
text = open(path).read()

HELPER = '''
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
      hex[8] = '\\n';
      (void)!write(fd, hex, 9);
      close(fd);
   }
}
'''

def sub(old, new):
    global text
    n = text.count(old)
    if n != 1:
        print(f"FAIL: anchor matched {n}x:\n{old[:140]}")
        sys.exit(1)
    text = text.replace(old, new)

# helper after the includes
sub('#include <string.h>\n\n#include "util/macros.h"\n' if text.count('#include "util/macros.h"\n') else '#include <string.h>\n',
    '#include <string.h>\n' + HELPER)

# the three step-run lost sites: log before returning
sub('''   if (!barrier || !completion || command.up > command.top)
      return vk_queue_set_lost(&queue->vk, "the AGC helpers did not write the completion packets");''',
    '''   if (!barrier || !completion || command.up > command.top) {
      ps5vk_queue_dbg("AGC helpers did not write the completion packets", 0);
      return vk_queue_set_lost(&queue->vk, "the AGC helpers did not write the completion packets");
   }''')

sub('''   int32_t result = sceAgcDriverSubmitDcb(&description);
   if (result != 0)
      return vk_queue_set_lost(&queue->vk, "sceAgcDriverSubmitDcb failed: 0x%08x",
                               (unsigned)result);''',
    '''   int32_t result = sceAgcDriverSubmitDcb(&description);
   if (result != 0) {
      ps5vk_queue_dbg("sceAgcDriverSubmitDcb failed", (unsigned)result);
      return vk_queue_set_lost(&queue->vk, "sceAgcDriverSubmitDcb failed: 0x%08x",
                               (unsigned)result);
   }''')

sub('''      result = sceAgcSuspendPoint();
      if (result != 0)
         return vk_queue_set_lost(&queue->vk, "sceAgcSuspendPoint failed: 0x%08x", (unsigned)result);''',
    '''      result = sceAgcSuspendPoint();
      if (result != 0) {
         ps5vk_queue_dbg("sceAgcSuspendPoint failed", (unsigned)result);
         return vk_queue_set_lost(&queue->vk, "sceAgcSuspendPoint failed: 0x%08x", (unsigned)result);
      }''')

open(path, "w").write(text)
print("patched ps5vk_queue.c: queue-lost sites write fd-level to /data/gta6-lsfg-agc.txt")
