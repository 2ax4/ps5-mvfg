#!/usr/bin/env python3
"""Patch the ps5vk driver's recording-refusal logger to ALSO write the message fd-level to
/data/gta6-lsfg-agc.txt (its stderr goes nowhere inside the game). The refusal names the Vulkan
command and the reason - what the frame loop's DEVICE_LOST has been hiding."""
import os
import sys

path = os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_cmd_buffer.c")
text = open(path).read()

def sub(old, new):
    global text
    n = text.count(old)
    if n != 1:
        print(f"FAIL: anchor matched {n}x:\n{old[:140]}")
        sys.exit(1)
    text = text.replace(old, new)

# includes for open/write
sub('#include "ps5vk_private.h"\n',
    '#include "ps5vk_private.h"\n\n#include <fcntl.h>\n#include <unistd.h>\n' if '#include <fcntl.h>' not in text else '#include "ps5vk_private.h"\n')

old_logger = '''   va_start(args, format);
   fprintf(stderr, "[ps5vk] recording refusal in %s: ", command);
   vfprintf(stderr, format, args);
   fputc('\\n', stderr);
   va_end(args);'''

new_logger = '''   va_start(args, format);
   fprintf(stderr, "[ps5vk] recording refusal in %s: ", command);
   vfprintf(stderr, format, args);
   fputc('\\n', stderr);
   va_end(args);
   /* the game bring-up (M3d): the title's stderr is unreachable (its dup2 is refused),
    * so the refusal also goes fd-level where the frame loop can read it. */
   {
      char msg[512];
      int n = snprintf(msg, sizeof(msg), "[ps5vk] recording refusal in %s: ", command);
      va_start(args, format);
      if (n > 0 && (size_t)n < sizeof(msg) - 2)
         n += vsnprintf(msg + n, sizeof(msg) - n - 1, format, args);
      va_end(args);
      if (n < 0)
         n = 0;
      if ((size_t)n > sizeof(msg) - 2)
         n = (int)sizeof(msg) - 2;
      msg[n] = '\\n';
      int fd = open("/data/gta6-lsfg-agc.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
      if (fd >= 0) {
         (void)!write(fd, msg, (size_t)n + 1);
         close(fd);
      }
   }'''

sub(old_logger, new_logger)

open(path, "w").write(text)
print("patched ps5vk_cmd_buffer.c: recording refusals also write fd-level to /data/gta6-lsfg-agc.txt")
