/* m2r.c - arm/read the RegisterBuffers2 ride-along hook (2026-11-26, AI-assisted).
 *
 * Idempotent, run it twice:
 *   1st run  (hook not installed): install the hook on the game's RegisterBuffers2 GOT slot and arm it. Exit, leaving it
 *             resident. Then the owner triggers a re-registration (rest the console and wake it, or change the display
 *             output settings) so the game calls RegisterBuffers2 again.
 *   2nd run  (hook installed): read what happened - did the game re-register, did our append succeed - report, and restore.
 */
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "reghook_blob.h"
#include "reg_shared.h"

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)

/* All VA_* are ELF virtual addresses; the payload adds the image base. */
#define VA_REG_STUB 0x8f678e0u    /* sceVideoOutRegisterBuffers2 PLT stub */
#define VA_REG_GOT 0xa3eaa28u     /* expected GOT slot it jumps through */
#define VA_CAVE 0x8f6a000u        /* a distinct slice of the text padding (0x8f692dc..0x8f6c000) */
#define VA_CAVE_END 0x8f6c000u
#define VA_DATA 0xe7c6000u        /* a distinct slice of the .bss tail (0x8f..; 0xe7c54e8..0xe7c8000) */
#define VA_EBOOT_END 0xe7c8000u
#define BUF_BYTES 33423360ULL
#define NBUF 4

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
    klog_printf("m2r: %s", line);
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
    const struct kinfo_proc *kp = (const struct kinfo_proc *)buf;
    return kp->ki_pid == pid ? (kp->ki_stat == 4) : -1;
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
        ok = (mdbg_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 &&
              memcmp(back, src, n) == 0);
    free(back);
    if (what)
        out("  %s: %zu bytes at %#lx %s\n", what, n, (unsigned long)addr, ok ? "written" : "FAILED");
    return ok ? 0 : -1;
}

static int stop_game(pid_t pid) {
    if (kill(pid, SIGSTOP) != 0)
        return 0;
    for (int i = 0; i < 100; i++) {
        if (proc_stopped(pid) == 1)
            return 1;
        sleep_ms(2);
    }
    return 1;
}

static void cont_game(pid_t pid, int stopped) {
    if (!stopped)
        return;
    for (int i = 0; i < 10; i++) {
        kill(pid, SIGCONT);
        sleep_ms(5);
        if (proc_stopped(pid) == 0)
            return;
    }
}

static int set_got(pid_t pid, uintptr_t got, uint64_t value, const char *what) {
    const int stopped = stop_game(pid);
    const int r = wr(pid, got, &value, sizeof(value), what);
    cont_game(pid, stopped);
    return r;
}

static uintptr_t lib_sym(pid_t pid, const char *const *libs, int nlibs, const char *sym) {
    for (int i = 0; i < nlibs; i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(pid, libs[i], &h) == 0) {
            const intptr_t a = kernel_dynlib_dlsym(pid, h, sym);
            if (a)
                return (uintptr_t)a;
        }
    }
    out("  WARNING: %s not found\n", sym);
    return 0;
}

static void report(const struct reg_shared *s) {
    out("seen_calls %lu\n", (unsigned long)s->seen_calls);
    if (s->seen_calls == 0) {
        out("the game has NOT re-registered yet. Trigger it: rest the console and wake it, or change the display/HDMI\n");
        out("output settings, then run this again. (Leaving the hook armed.)\n");
        return;
    }
    out("last game call: handle %#lx set %lu start %lu count %lu attr %#lx; game_rc %ld\n", (unsigned long)s->last[0],
        (unsigned long)s->last[1], (unsigned long)s->last[2], (unsigned long)s->last[3], (unsigned long)s->last[4],
        (long)s->game_rc);
    out("alloc_done %lu\n", (unsigned long)s->alloc_done);
    for (int i = 0; i < NBUF; i++)
        out("  buf[%d] alloc_rc %ld phys %#lx map_rc %ld virt %#lx\n", i, (long)s->alloc_rc[i],
            (unsigned long)s->buf_phys[i], (long)s->map_rc[i], (unsigned long)s->buf_virt[i]);
    if (s->expanded)
        out("SUCCESS: our %d buffers registered at index %lu (expand_rc 0). We can now flip them for generated frames.\n",
            NBUF, (unsigned long)s->our_start);
    else
        out("append not done: expand_rc %#lx (%ld), our_start %lu. The game registered (rc %ld) but our append did not "
            "take.\n",
            (unsigned long)(uint64_t)s->expand_rc, (long)s->expand_rc, (unsigned long)s->our_start, (long)s->game_rc);
}

int main(void) {
    out("m2r: RegisterBuffers2 ride-along (run once to arm, again to read)\n");
    raise_rights();
    const pid_t pid = find_game();
    if (pid <= 0) {
        out("the game (%s) is not running\nm2r: done\n", TITLE_ID);
        return 1;
    }
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    uint8_t stub[6];
    int32_t disp = 0;
    if (!base || rd(pid, base + VA_REG_STUB, stub, 6) != 0 || stub[0] != 0xff || stub[1] != 0x25) {
        out("ABORT: RegisterBuffers2 stub not found\nm2r: done\n");
        return 1;
    }
    memcpy(&disp, stub + 2, 4);
    const uintptr_t got = base + VA_REG_STUB + 6 + (intptr_t)disp;
    if (got != base + VA_REG_GOT) {
        out("ABORT: stub jumps through %#lx, expected %#lx\nm2r: done\n", (unsigned long)got,
            (unsigned long)(base + VA_REG_GOT));
        return 1;
    }
    const uintptr_t cave = base + VA_CAVE, data = base + VA_DATA;
    uint64_t cur = 0;
    rd(pid, got, &cur, 8);
    out("game pid %d base %#lx; RegisterBuffers2 GOT %#lx -> %#lx\n", pid, (unsigned long)base, (unsigned long)got,
        (unsigned long)cur);

    /* ---- already installed? then READ ---- */
    if (cur == cave) {
        struct reg_shared s;
        rd(pid, data, &s, sizeof(s));
        if (s.magic != REG_MAGIC) {
            out("ABORT: GOT at our cave but struct not ours\nm2r: done\n");
            return 1;
        }
        report(&s);
        if (s.seen_calls > 0) {
            if (set_got(pid, got, s.orig_register, "GOT -> original (hook removed)") == 0)
                out("hook removed; any registered buffers stay registered\n");
        }
        out("m2r: done\n");
        return 0;
    }

    /* ---- not installed: INSTALL + ARM ---- */
    if (!cur || (cur >= base && cur < base + VA_EBOOT_END)) {
        out("ABORT: GOT target %#lx is not a library function\nm2r: done\n", (unsigned long)cur);
        return 1;
    }
    static uint8_t blob[VA_CAVE_END - VA_CAVE];
    if (reghook_blob_len > sizeof(blob)) {
        out("ABORT: blob too big\nm2r: done\n");
        return 1;
    }
    memcpy(blob, reghook_blob, reghook_blob_len);
    int ph = -1, nph = 0;
    for (unsigned i = 0; i + 8 <= reghook_blob_len; i++) {
        uint64_t v;
        memcpy(&v, blob + i, 8);
        if (v == REG_PLACEHOLDER) {
            ph = (int)i;
            nph++;
        }
    }
    if (nph != 1) {
        out("ABORT: placeholder x%d\nm2r: done\n", nph);
        return 1;
    }
    const uint64_t da = data;
    memcpy(blob + ph, &da, 8);

    const char *const kl[] = {"libkernel.sprx", "libkernel_sys.sprx", "libkernel_web.sprx"};
    struct reg_shared s;
    memset(&s, 0, sizeof(s));
    s.magic = REG_MAGIC;
    s.orig_register = cur;
    s.fn_alloc = lib_sym(pid, kl, 3, "sceKernelAllocateDirectMemory");
    s.fn_map = lib_sym(pid, kl, 3, "sceKernelMapDirectMemory");
    s.want_expand = 1;
    s.nbuf = NBUF;
    s.buf_bytes = BUF_BYTES;
    if (!s.fn_alloc || !s.fn_map) {
        out("ABORT: alloc/map did not resolve\nm2r: done\n");
        return 1;
    }
    if (wr(pid, data, &s, sizeof(s), "shared struct") != 0 || wr(pid, cave, blob, reghook_blob_len, "reghook blob") != 0) {
        out("ABORT: install writes failed\nm2r: done\n");
        return 1;
    }
    if (set_got(pid, got, cave, "GOT -> reghook") != 0) {
        out("ABORT: GOT swap failed\nm2r: done\n");
        return 1;
    }
    out("ARMED. Now trigger a re-registration:\n");
    out("  - rest the console (power button -> Enter Rest Mode) and wake it, OR\n");
    out("  - change the display output (Settings > Screen and Video), e.g. toggle resolution/HDR and back.\n");
    out("Then run m2r again to read the result. The hook is resident and survives rest mode.\n");
    out("m2r: done\n");
    return 0;
}
