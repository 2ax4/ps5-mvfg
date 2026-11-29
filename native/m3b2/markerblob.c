/* markerblob.c - the code copied into freshly-allocated executable memory and called. Flat, position-independent, entry
 * at offset 0, takes the shared struct in rdi. No imports, no string literals (path/msg come from the struct). Writes a
 * marker file via the resolved function pointers, returns 42 on success. */
#include <stdint.h>

#include "alloc_shared.h"

typedef int (*open_t)(const char *, int, int);
typedef long (*write_t)(int, const void *, uint64_t);
typedef int (*close_t)(int);

__attribute__((section(".text.entry"), used)) uint64_t marker_entry(struct alloc_shared *s) {
    if (!s->fn_open)
        return 1;
    int fd = ((open_t)(uintptr_t)s->fn_open)(s->path, 0x601 /* O_WRONLY|O_CREAT|O_TRUNC */, 0777);
    if (fd < 0)
        return 2;
    ((write_t)(uintptr_t)s->fn_write)(fd, s->msg, s->msg_len);
    ((close_t)(uintptr_t)s->fn_close)(fd);
    return 42;
}
