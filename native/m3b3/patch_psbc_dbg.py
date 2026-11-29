#!/usr/bin/env python3
"""Patch the opengnm-psbc compiler's debug_stage to write fd-level to /data/gta6-lsfg-dbg.txt
(the title's stderr is unreachable: its process refuses dup2). The existing stage labels
(import-spirv-begin/end, shader-info-end, declare-args-end, postprocess-end, aco-end) then
appear in the dbg trace without needing any env var. Anchors must match exactly once."""
import os
import sys

path = os.path.expanduser("~/ps5hb-vk120/.deps/native/opengl-sdk/third_party/opengnm-psbc/libpsbc/psbc_compile.c")  # the SDK tree: build-psbc-ps5.sh rsyncs FROM here INTO the work copy
text = open(path).read()

def sub(old, new):
    global text
    n = text.count(old)
    if n != 1:
        print(f"FAIL: anchor matched {n}x:\n{old[:150]}")
        sys.exit(1)
    text = text.replace(old, new)

# includes for open/write/close
sub("#include <pthread.h>\n",
    "#include <pthread.h>\n#include <fcntl.h>\n#include <unistd.h>\n")

old_fn = """static void debug_stage(const char* label) {
    if (!getenv("PSBC_DEBUG_STAGE"))
        return;
    fprintf(stderr, "PSBC stage %s\\n", label);
    fflush(stderr);
}"""
new_fn = """static void debug_stage(const char* label) {
    /* fd-level trace into /data: the title's stderr is unreachable (its dup2 is refused) */
    int fd = open("/data/gta6-lsfg-dbg.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0) {
        (void)!write(fd, label, strlen(label));
        (void)!write(fd, "\\n", 1);
        close(fd);
    }
    if (!getenv("PSBC_DEBUG_STAGE"))
        return;
    fprintf(stderr, "PSBC stage %s\\n", label);
    fflush(stderr);
}"""
sub(old_fn, new_fn)

open(path, "w").write(text)
print("patched psbc_compile.c: debug_stage now fd-level")
