#!/usr/bin/env python3
"""Patch the ps5vk driver's compute dispatch recorder to fd-dump the pipeline's ISA
(first 256 bytes at the PGM address) ONCE, so the hang analysis can see whether the
shader code the GPU fetches is real. Writes to /data/gta6-isa.txt."""
import os
import sys

path = os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_compute.c")
text = open(path).read()

def sub(old, new):
    global text
    n = text.count(old)
    if n != 1:
        print(f"FAIL: anchor matched {n}x:\n{old[:140]}")
        sys.exit(1)
    text = text.replace(old, new)

# includes (fcntl/unistd may already be there from the dbg markers - check)
if "#include <fcntl.h>" not in text:
    sub('#include <string.h>\n',
        '#include <string.h>\n\n#include <fcntl.h>\n#include <unistd.h>\n')

# one-shot ISA dump in ps5vk_dispatch, right after the code_address is taken
sub('''   const uint64_t code_address = (uint64_t)(uintptr_t)pipeline->compute.code.address;
   const uint32_t start[3] = {0, 0, 0};''',
    '''   const uint64_t code_address = (uint64_t)(uintptr_t)pipeline->compute.code.address;
   /* the game bring-up (M3d): dump the first dispatch's ISA once - the hang analysis
    * needs to know the GPU fetches real code at the PGM address. */
   {
      static bool dumped = false;
      if (!dumped) {
         dumped = true;
         int fd = open("/data/gta6-isa.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
         if (fd >= 0) {
            char msg[128];
            int n = snprintf(msg, sizeof(msg), "pipeline %p code address %#llx local %ux%ux%u\\n",
                             (void *)pipeline, (unsigned long long)code_address,
                             pipeline->compute.local_size[0], pipeline->compute.local_size[1],
                             pipeline->compute.local_size[2]);
            if (n > 0)
               (void)!write(fd, msg, (size_t)n);
            const volatile uint32_t *isa = (const volatile uint32_t *)(uintptr_t)code_address;
            for (unsigned i = 0; i < 64; i++) {
               n = snprintf(msg, sizeof(msg), "%08x\\n", isa[i]);
               if (n > 0)
                  (void)!write(fd, msg, (size_t)n);
            }
            close(fd);
         }
      }
   }
   const uint32_t start[3] = {0, 0, 0};''')

open(path, "w").write(text)
print("patched ps5vk_compute.c: first dispatch dumps its ISA to /data/gta6-isa.txt")
