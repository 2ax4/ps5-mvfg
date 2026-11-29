/* testpie.c - M3b-2b: a freestanding PIE used to test the in-process ELF loader.
 *
 * Built as a real position-independent ELF (lld -pie), so it carries R_X86_64_RELATIVE relocations. Its entry
 * test_entry(s) receives the in-game `struct alloc_shared *` (the same context the marker blob used) and writes a
 * marker file through its function pointers. The global `note` (a const char* initialized to a string literal) forces
 * an R_X86_64_RELATIVE relocation in .data - exactly what the loader must apply before the code can run.
 *
 * No libc, no imports. The context layout matches alloc_shared.h by including it directly.
 */
#include "alloc_shared.h"

typedef int (*open_t)(const char *, int, int);
typedef long (*write_t)(int, const void *, unsigned long);
typedef int (*close_t)(int);

/* a pointer to a string literal -> R_X86_64_RELATIVE in .data.
 * `volatile` so the compiler cannot constant-fold note[0]; it must load the pointer at runtime. */
static const char *volatile note = "M3b2b: loaded a real PIE inside the game\n";

unsigned long test_entry(struct alloc_shared *s) {
    if (!s || !s->fn_open)
        return 1;
    int fd = ((open_t)s->fn_open)(s->path, 0x601 /* O_WRONLY|O_CREAT|O_TRUNC */, 0777);
    if (fd < 0)
        return 2;
    ((write_t)s->fn_write)(fd, s->msg, s->msg_len);
    ((close_t)s->fn_close)(fd);
    /* touch the relocated global: 42 only if the R_X86_64_RELATIVE was applied correctly */
    return note[0] == 'M' ? 42 : 3;
}
