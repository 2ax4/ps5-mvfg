#!/usr/bin/env python3
# PS5 Vulkan - fd-level stage trace in the standalone compiler.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Patch only the compiler work copy; preserve the pinned SDK source tree.

the game bring-up (M3c): the title process refuses dup2, so the compiler's
debug_stage trace (env-gated, printf to stderr) is unreachable inside the game.
This patch makes debug_stage append its label to /data/gta6-lsfg-dbg.txt with
open/write/close as well -- fd-level writes work everywhere in the title's
process (the loader's own marker files prove it), which localises a compiler
crash to one of the existing stage labels (import-spirv-begin/end,
shader-info-end, declare-args-end, postprocess-end, aco-end) in one run."""
import sys
from pathlib import Path

tree = Path(sys.argv[1])
path = tree / "libpsbc" / "psbc_compile.c"
text = path.read_text()

old_fn = """static void debug_stage(const char* label) {
    if (!getenv("PSBC_DEBUG_STAGE"))
        return;
    fprintf(stderr, "PSBC stage %s\\n", label);
    fflush(stderr);
}"""

new_fn = """static void debug_stage(const char* label) {
    /* the game bring-up: fd-level trace into /data (the title's stderr is
     * unreachable -- its process refuses dup2), so a compiler crash is
     * localised to a stage in one run without any env var. */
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

if text.count(old_fn) != 1:
    sys.exit(f"stage-trace: debug_stage anchor matched {text.count(old_fn)}x (need 1)")

old_inc = "#include <pthread.h>\n"
if text.count(old_inc) != 1:
    sys.exit(f"stage-trace: include anchor matched {text.count(old_inc)}x (need 1)")

text = text.replace(old_fn, new_fn)
text = text.replace(old_inc, old_inc + "#include <fcntl.h>\n#include <unistd.h>\n")
path.write_text(text)
print(f"stage-trace: {path} now appends stage labels to /data/gta6-lsfg-dbg.txt")
