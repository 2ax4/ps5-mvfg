#!/usr/bin/env python3
"""Patch the ps5vk driver source with [dbg] step markers through the compute-compile path.
Every marker goes to stderr (unbuffered) + fflush, so it survives a hard SIGSEGV and lands in
the game's redirected stderr -> /data/gta6-lsfg-stdout.txt. Each anchor must match exactly once.
"""
import os
import sys

def patch(path, subs):
    text = open(path).read()
    for old, new in subs:
        n = text.count(old)
        if n != 1:
            print(f"FAIL {path}: anchor matched {n}x (need 1):\n{old[:120]}")
            sys.exit(1)
        text = text.replace(old, new)
    open(path, "w").write(text)
    print(f"patched {path} with {len(subs)} markers")

M = '   fprintf(stderr, "[dbg] %s\\n"); fflush(stderr);\n'

# ---- ps5vk_compute.c: ps5vk_compute_pipeline_compile ----
subs_compute = [
    # c1: function entry (after the handles)
    ("   VK_FROM_HANDLE(vk_pipeline_layout, layout, info->layout);\n",
     "   VK_FROM_HANDLE(vk_pipeline_layout, layout, info->layout);\n" + M % "c1 enter"),
    # c2: entry point parsed
    ("   PsbcCompileOptions options = {",
     M % "c2 entrypoint" + "   PsbcCompileOptions options = {"),
    # c3: descriptor + specialization options done
    ("   for (uint32_t i = 0; layout && i < layout->push_range_count; i++) {",
     M % "c3 options" + "   for (uint32_t i = 0; layout && i < layout->push_range_count; i++) {"),
    # c4: push constants checked
    ("   /* R10: what this compiler has no path for is refused before it runs, so the",
     M % "c4 pushconst" + "   /* R10: what this compiler has no path for is refused before it runs, so the"),
    # c5: refusal scan done, mutex locked
    ("   call_once(&ps5vk_compile_once, ps5vk_compile_mutex_init);\n   mtx_lock(&ps5vk_compile_mutex);\n",
     "   call_once(&ps5vk_compile_once, ps5vk_compile_mutex_init);\n   mtx_lock(&ps5vk_compile_mutex);\n" + M % "c5 mutex"),
    # c7: the deep compile returned
    ("   mtx_unlock(&ps5vk_compile_mutex);\n   const PsbcShaderMetadata metadata = output.metadata;",
     "   mtx_unlock(&ps5vk_compile_mutex);\n" + M % "c7 deep done" + "   const PsbcShaderMetadata metadata = output.metadata;"),
]
patch(os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_compute.c"), subs_compute)

# ---- ps5vk_pipeline.c: deep / uncached / worker ----
subs_pipeline = [
    # d1: cache checked
    ("   if (cacheable && ps5vk_shader_cache_load(&key, output))\n      return PSBC_RESULT_OK;",
     "   if (cacheable && ps5vk_shader_cache_load(&key, output))\n      return PSBC_RESULT_OK;\n" + M % "d1 cache"),
    # u1: 32MB stack allocated
    ("   char *const stack = malloc(PS5VK_COMPILE_STACK_BYTES);\n   if (pthread_attr_init(&attributes) != 0)",
     "   char *const stack = malloc(PS5VK_COMPILE_STACK_BYTES);\n" + (M % "u1 stack alloc") +
     "   if (pthread_attr_init(&attributes) != 0)"),
    # u2: setstack/setstacksize done
    ("   if (created != 0)\n      created = pthread_attr_setstacksize(&attributes, PS5VK_COMPILE_STACK_BYTES);\n",
     "   if (created != 0)\n      created = pthread_attr_setstacksize(&attributes, PS5VK_COMPILE_STACK_BYTES);\n" + M % "u2 setstack"),
    # u3: pthread_create returned
    ("   pthread_attr_destroy(&attributes);\n   if (created == 0)",
     "   pthread_attr_destroy(&attributes);\n" + M % "u3 create" + "   if (created == 0)"),
    # w1: worker entered
    ("   struct ps5vk_compile_call *const call = argument;\n",
     "   struct ps5vk_compile_call *const call = argument;\n" + M % "w1 worker enter"),
    # w2: sigactions installed
    ("   ps5vk_compile_raised = 0;\n   if (!caught_abort && !caught_trap) {",
     M % "w2 sigaction" + "   ps5vk_compile_raised = 0;\n   if (!caught_abort && !caught_trap) {"),
    # w3: sigsetjmp done, about to compile (the setjmp branch)
    ("   } else if (sigsetjmp(ps5vk_compile_jump, 1) == 0) {\n      call->result = call->nir ? psbc_compile_nir(call->nir, call->options, call->output)",
     "   } else if (sigsetjmp(ps5vk_compile_jump, 1) == 0) {\n" + (M % "w3 setjmp") +
     "      call->result = call->nir ? psbc_compile_nir(call->nir, call->options, call->output)"),
    # w4: the compile call returned (second branch, disambiguated by the following else + comment)
    ("                                                     call->output);\n   } else {\n      /* The compiler raised",
     "                                                     call->output);\n" + (M % "w4 compiled") +
     "   } else {\n      /* The compiler raised"),
]
patch(os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_pipeline.c"), subs_pipeline)
print("driver instrumented: c1-c7, d1, u1-u3, w1-w4")
