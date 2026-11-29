#!/usr/bin/env python3
"""patch_driver_isaall.py - the game M3d bisect: at the FIRST dispatch of EVERY compute pipeline,
append its RSRC1/2/3, wave size, workgroup, grid and its complete ISA to /data/gta6-isa-all.txt
(driver/ps5vk_compute.c, ps5vk_dispatch, next to the existing one-shot /data/gta6-isa.txt dump,
which stays as it was). Shows whether each replica compiled in CU mode like the real mipmaps
pass, and captures the whole mipmaps ISA for an offline diff against the host compiler.

The module truncates the file at module_start. Idempotent. Run in WSL:
  python3 -I patch_driver_isaall.py ~/ps5hb-vk120/driver/ps5vk_compute.c
"""
import os
import sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_compute.c")
text = open(path).read()
TAG = "the game bring-up (M3d isa-all)"
if TAG in text:
    print(f"{path}: already patched")
    sys.exit(0)

anchor = "   const uint32_t start[3] = {0, 0, 0};\n   const uint32_t threads[3] = {pipeline->compute.local_size[0],"
n = text.count(anchor)
if n != 1:
    sys.exit(f"FAIL {path}: anchor matched {n}x")
block = r'''   /* the game bring-up (M3d isa-all): every pipeline's first dispatch -> its RSRC words, shape
    * and complete ISA appended to /data/gta6-isa-all.txt (the module truncates it per run). */
   {
      static const void *isa_seen[256];
      static unsigned isa_seen_count = 0;
      bool known = false;
      for (unsigned i = 0; i < isa_seen_count; i++)
         if (isa_seen[i] == (const void *)pipeline) {
            known = true;
            break;
         }
      if (!known && isa_seen_count < 256) {
         isa_seen[isa_seen_count++] = (const void *)pipeline;
         int fd = open("/data/gta6-isa-all.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
         if (fd >= 0) {
            char line[256];
            int n = snprintf(line, sizeof(line),
                             "pipeline %u %p code %#llx bytes %u local %ux%ux%u grid %ux%ux%u rsrc1 %08x "
                             "rsrc2 %08x rsrc3 %08x wave%u\n",
                             isa_seen_count - 1, (void *)pipeline, (unsigned long long)code_address,
                             pipeline->compute.code_bytes, pipeline->compute.local_size[0],
                             pipeline->compute.local_size[1], pipeline->compute.local_size[2], groupCountX,
                             groupCountY, groupCountZ, pipeline->compute.rsrc1, pipeline->compute.rsrc2,
                             pipeline->compute.rsrc3, pipeline->compute.wave32 ? 32u : 64u);
            if (n > 0)
               (void)!write(fd, line, (size_t)n);
            const volatile uint32_t *isa = (const volatile uint32_t *)(uintptr_t)code_address;
            const unsigned words = pipeline->compute.code_bytes / 4u;
            for (unsigned i = 0; i < words; i += 8) {
               char *p = line;
               for (unsigned k = 0; k < 8 && i + k < words; k++)
                  p += snprintf(p, 10, " %08x", isa[i + k]);
               *p++ = '\n';
               (void)!write(fd, line, (size_t)(p - line));
            }
            close(fd);
         }
      }
   }
'''
text = text.replace(anchor, block + anchor)
open(path, "w").write(text)
print(f"patched {path}: every pipeline's ISA -> /data/gta6-isa-all.txt")
