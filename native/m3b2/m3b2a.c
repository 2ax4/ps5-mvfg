/* m3b2a.c - M3b-2a: prove we can allocate fresh executable memory inside the game and run code from it (2026-11-27).
 *
 * This is the driving payload for the in-process-loader path. It reuses the proven one-shot SetFlip hook pattern (M3b-1a):
 *   1. swap the sceAgcDcbSetFlip GOT slot -> our threadblob cave;
 *   2. the hook spawns our thread (threadblob @ cave+0x200), which mmaps RW anonymous memory and waits;
 *   3. this payload copies the marker blob (92 B) into that region, lifts it to R+X with kernel_mprotect, and sets
 *      blob_ready;
 *   4. the thread CALLS the region; the marker writes a file via resolved fn_open/fn_write/fn_close and returns 42;
 *   5. we report the result and restore (stop the thread, put the GOT back).
 *
 * A non-zero call_result proves fresh executable memory runs inside the game -> the in-process ELF loader core is viable.
 * Nothing persists afterwards except the (unused) blob + struct already resident in the game's own cave/.bss tail.
 */
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "threadblob_blob.h"
#include "markerblob_blob.h"
#include "alloc_shared.h"

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_SF_STUB 0x8f69210u
#define VA_SF_GOT 0xa3eb6c0u
#define VA_CAVE 0x8f6b000u
#define VA_CAVE_END 0x8f6c000u
#define VA_DATA 0xe7c7000u
#define VA_EBOOT_END 0xe7c8000u
#define THREAD_ENTRY_OFF 0x200u
#define MARKER_PATH "/data/ps5-fg/logs/ps5-m3b2-ran.txt"
#define MARKER_MSG "M3b2a fresh exec memory works\n"
#define ALLOC_SIZE 0x1000u /* one page is plenty for the 92-byte marker blob */

typedef struct app_info {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
} app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    fflush(stdout);
    klog_printf("m3b2a: %s", line);
}
static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}
static void raise_rights(void) {
    static const uint8_t caps[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const pid_t self = getpid();
    if (kernel_get_ucred_authid(self) != AUTHID_DEBUGGER) {
        (void)kernel_set_ucred_authid(self, AUTHID_DEBUGGER);
        (void)kernel_set_ucred_caps(self, caps);
    }
}
static pid_t find_game(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0)
        return -1;
    len += len / 4;
    uint8_t *buf = malloc(len);
    if (!buf || sysctl(mib, 4, buf, &len, NULL, 0) != 0) {
        free(buf);
        return -1;
    }
    pid_t found = 0;
    for (uint8_t *p = buf; p + sizeof(int) <= buf + len;) {
        const struct kinfo_proc *ki = (const struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0)
            break;
        app_info_t ai;
        memset(&ai, 0, sizeof(ai));
        if (sceKernelGetAppInfo(ki->ki_pid, &ai) == 0 && strstr(ki->ki_comm, "eboot") != NULL)
            for (size_t o = 0; o + 9 <= sizeof(ai); o++)
                if (memcmp((const char *)&ai + o, TITLE_ID, 9) == 0)
                    found = ki->ki_pid;
        p += ki->ki_structsize;
    }
    free(buf);
    return found;
}
static int proc_stopped(pid_t pid) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    static unsigned char buf[8192];
    size_t len = sizeof(buf);
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len == 0)
        return -1;
    return ((struct kinfo_proc *)buf)->ki_pid == pid ? (((struct kinfo_proc *)buf)->ki_stat == 4) : -1;
}
static int rd(pid_t pid, uintptr_t addr, void *dst, size_t n) {
    memset(dst, 0, n);
    return mdbg_copyout(pid, (intptr_t)addr, dst, n);
}
static int wr(pid_t pid, uintptr_t addr, const void *src, size_t n, const char *what) {
    uint8_t *back = malloc(n);
    if (!back)
        return -1;
    int ok = (kernel_proc_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 &&
              memcmp(back, src, n) == 0);
    if (!ok)
        ok = (mdbg_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 && memcmp(back, src, n) == 0);
    free(back);
    if (what)
        out("  %s: %zu bytes at %#lx %s\n", what, n, (unsigned long)addr, ok ? "written" : "FAILED");
    return ok ? 0 : -1;
}
static int set_got(pid_t pid, uintptr_t got, uint64_t value, const char *what) {
    int stopped = (kill(pid, SIGSTOP) == 0);
    if (stopped)
        for (int i = 0; i < 100 && proc_stopped(pid) != 1; i++)
            sleep_ms(2);
    const int r = wr(pid, got, &value, 8, what);
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(4);
            if (proc_stopped(pid) == 0)
                break;
        }
    return r;
}
static uintptr_t lib_sym(pid_t pid, const char *const *libs, int nlibs, const char *sym) {
    for (int i = 0; i < nlibs; i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(pid, libs[i], &h) == 0) {
            const intptr_t a = kernel_dynlib_dlsym(pid, h, sym);
            if (a) {
                out("  %s -> %#lx (%s)\n", sym, (unsigned long)a, libs[i]);
                return (uintptr_t)a;
            }
        }
    }
    out("  WARNING: %s not found\n", sym);
    return 0;
}

int main(void) {
    (void)mkdir("/data/ps5-fg", 0777);
    (void)mkdir("/data/ps5-fg/logs", 0777); /* every log goes here */
    out("m3b2a: allocate fresh executable memory in the game and run code from it\n");
    raise_rights();
    const pid_t pid = find_game();
    if (pid <= 0) {
        out("the game not running\nm3b2a: done\n");
        return 1;
    }
    (void)unlink(MARKER_PATH); /* clean slate so the file check is meaningful */

    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    uint8_t stub[6];
    int32_t disp = 0;
    if (!base || rd(pid, base + VA_SF_STUB, stub, 6) != 0 || stub[0] != 0xff || stub[1] != 0x25) {
        out("ABORT: SetFlip stub not found\nm3b2a: done\n");
        return 1;
    }
    memcpy(&disp, stub + 2, 4);
    const uintptr_t got = base + VA_SF_STUB + 6 + (intptr_t)disp;
    if (got != base + VA_SF_GOT) {
        out("ABORT: SetFlip GOT mismatch\nm3b2a: done\n");
        return 1;
    }
    const uintptr_t cave = base + VA_CAVE, data = base + VA_DATA;
    uint64_t cur = 0;
    rd(pid, got, &cur, 8);
    if (cur == cave || !cur || (cur >= base && cur < base + VA_EBOOT_END)) {
        out("ABORT: SetFlip GOT in an unexpected state (%#lx)\nm3b2a: done\n", (unsigned long)cur);
        return 1;
    }

    const char *const kl[] = {"libkernel.sprx", "libkernel_sys.sprx", "libkernel_web.sprx"};
    const char *const lc[] = {"libc.sprx", "libSceLibcInternal.sprx", "libkernel.sprx", "libkernel_sys.sprx",
                              "libkernel_web.sprx"};
    const uintptr_t create = lib_sym(pid, kl, 3, "scePthreadCreate");
    const uintptr_t usleep_fn = lib_sym(pid, kl, 3, "sceKernelUsleep");
    const uintptr_t mmap_fn = lib_sym(pid, lc, 5, "mmap");
    const uintptr_t open_fn = lib_sym(pid, lc, 5, "open");
    const uintptr_t write_fn = lib_sym(pid, lc, 5, "write");
    const uintptr_t close_fn = lib_sym(pid, lc, 5, "close");
    if (!create || !mmap_fn) {
        out("ABORT: required symbols not resolved (scePthreadCreate %#lx, mmap %#lx)\nm3b2a: done\n",
            (unsigned long)create, (unsigned long)mmap_fn);
        return 1;
    }

    static uint8_t blob[VA_CAVE_END - VA_CAVE];
    memcpy(blob, threadblob_blob, threadblob_blob_len);
    int nph = 0;
    for (unsigned i = 0; i + 8 <= threadblob_blob_len; i++) {
        uint64_t v;
        memcpy(&v, blob + i, 8);
        if (v == A_PLACEHOLDER) {
            uint64_t da = data;
            memcpy(blob + i, &da, 8);
            nph++;
        }
    }
    if (nph != 1) {
        out("ABORT: placeholder x%d (need 1)\nm3b2a: done\n", nph);
        return 1;
    }

    struct alloc_shared s;
    memset(&s, 0, sizeof(s));
    s.magic = A_MAGIC;
    s.orig_setflip = cur;
    s.fn_create = create;
    s.fn_usleep = usleep_fn;
    s.fn_mmap = mmap_fn;
    s.thread_entry_addr = cave + THREAD_ENTRY_OFF;
    s.alloc_size = ALLOC_SIZE;
    s.run = 1;
    s.fn_open = open_fn;
    s.fn_write = write_fn;
    s.fn_close = close_fn;
    {
        const char *p = MARKER_PATH;
        size_t i = 0;
        for (; p[i] && i < sizeof(s.path) - 1; i++)
            s.path[i] = p[i];
        s.path[i] = 0;
    }
    {
        const char *m = MARKER_MSG;
        size_t i = 0;
        for (; m[i] && i < sizeof(s.msg) - 1; i++)
            s.msg[i] = m[i];
        s.msg[i] = 0;
        s.msg_len = i;
    }

    if (wr(pid, data, &s, sizeof(s), "shared struct") != 0 ||
        wr(pid, cave, blob, threadblob_blob_len, "threadblob") != 0) {
        out("ABORT: install writes failed\nm3b2a: done\n");
        return 1;
    }
    if (set_got(pid, got, cave, "GOT -> one-shot hook") != 0) {
        out("ABORT: GOT swap failed\nm3b2a: done\n");
        return 1;
    }

    out("thread entry at %#lx; waiting for its mmap...\n", (unsigned long)(cave + THREAD_ENTRY_OFF));
    int waited = 0;
    for (; waited < 100; waited++) {
        sleep_ms(100);
        rd(pid, data, &s, sizeof(s));
        if (s.alloc_done)
            break;
        if (proc_stopped(pid) < 0) {
            out("game gone\nm3b2a: done\n");
            return 1;
        }
    }
    rd(pid, data, &s, sizeof(s));
    out("after %d ms: created %lu rc %ld tid %#lx | alloc_done %lu alloc_base %#lx\n", waited * 100,
        (unsigned long)s.created, (long)s.create_rc, (unsigned long)s.tid, (unsigned long)s.alloc_done,
        (unsigned long)s.alloc_base);
    if (!s.alloc_done || !s.alloc_base) {
        out("thread did not allocate (mmap failed, or the thread did not run).\n");
        goto restore;
    }

    /* copy the marker blob into the fresh RW region, then lift it to R+X (W^X-safe: RW -> RX, never RWX) */
    if (wr(pid, (uintptr_t)s.alloc_base, markerblob_blob, markerblob_blob_len, "markerblob into fresh memory") != 0) {
        out("ABORT: could not write the marker blob into the mmap'd region\n");
        goto restore;
    }
    const int mp = kernel_mprotect(pid, (intptr_t)s.alloc_base, ALLOC_SIZE, PROT_READ | PROT_EXEC);
    out("kernel_mprotect(%#lx, %#x, R+X) -> %d\n", (unsigned long)s.alloc_base, (unsigned)ALLOC_SIZE, mp);
    if (mp != 0) {
        out("ABORT: could not make the region executable (kernel_mprotect %d)\n", mp);
        goto restore;
    }

    const uint64_t one = 1;
    wr(pid, data + __builtin_offsetof(struct alloc_shared, blob_ready), &one, 8, NULL);

    waited = 0;
    for (; waited < 50; waited++) {
        sleep_ms(100);
        rd(pid, data, &s, sizeof(s));
        if (s.called)
            break;
        if (proc_stopped(pid) < 0) {
            out("game gone\nm3b2a: done\n");
            return 1;
        }
    }
    rd(pid, data, &s, sizeof(s));
    out("called %lu call_result %ld (42 = success)\n", (unsigned long)s.called, (long)s.call_result);

    {
        int fd = open(MARKER_PATH, O_RDONLY);
        if (fd >= 0) {
            char m[64];
            ssize_t n = read(fd, m, sizeof(m) - 1);
            close(fd);
            if (n > 0)
                m[n] = 0;
            out("marker file exists: \"%s\"\n", n > 0 ? m : "");
        } else {
            out("marker file not present (open errno %d)\n", errno);
        }
    }

    if (s.called && s.call_result == 42)
        out("SUCCESS: fresh executable memory runs inside the game. The in-process loader core is proven.\n");
    else if (s.called)
        out("the call returned %ld (ran, but the marker write path failed - see the file check).\n", (long)s.call_result);
    else
        out("the call never returned - fresh exec memory is blocked (likely a kernel exec guard).\n");

restore:
    {
        const uint64_t zero = 0;
        wr(pid, data + __builtin_offsetof(struct alloc_shared, run), &zero, 8, NULL);
        sleep_ms(100);
        set_got(pid, got, cur, "GOT -> original");
    }
    out("restored (thread asked to stop)\nm3b2a: done\n");
    return 0;
}
