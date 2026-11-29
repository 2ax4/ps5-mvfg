/* allocmon.c - launch-time monitor for the game's own sceKernelAllocateDirectMemory (2026-11-28).
 *
 * Runs like m2inj: close the game, run this, launch the game. It catches the game at startup, resolves
 * sceKernelAllocateDirectMemory, finds its GOT slot (scan for the resolved address near the known
 * import GOT), and installs a ride-along hook that logs every call (size, align, type, rc, phys) into
 * a ring in the game's .bss. After ~60 s it dumps the log: how much direct memory the game reserves,
 * in how many calls, whether any fail (EAGAIN) or free - so we can decide if "let the game allocate
 * first, then us" leaves room on 13.00.
 */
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

#include "allochook_blob.h"
#include "alloc_mon_shared.h"

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_CAVE 0x8f6a000u
#define VA_DATA 0xe7c6000u
#define VA_EBOOT_END 0xe7c8000u
#define VA_GOT_SCAN_START 0xa3e0000u /* the import GOT lives around here (RegisterBuffers2 = 0xa3eaa28) */
#define VA_GOT_SCAN_END 0xa400000u
#define POLL_MS 30
#define WAIT_LAUNCH_S 120
#define WATCH_S 600

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    fflush(stdout);
    klog_printf("allocmon: %s", line);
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
typedef struct app_info {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
} app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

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
static int wr(pid_t pid, uintptr_t addr, const void *src, size_t n) {
    uint8_t *back = malloc(n);
    if (!back)
        return -1;
    int ok = (kernel_proc_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 &&
              memcmp(back, src, n) == 0);
    if (!ok)
        ok = (mdbg_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 && memcmp(back, src, n) == 0);
    free(back);
    return ok ? 0 : -1;
}
static int set_got(pid_t pid, uintptr_t got, uint64_t value) {
    int stopped = (kill(pid, SIGSTOP) == 0);
    if (stopped)
        for (int i = 0; i < 50 && proc_stopped(pid) != 1; i++)
            sleep_ms(2);
    const int r = wr(pid, got, &value, 8);
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(3);
            if (proc_stopped(pid) == 0)
                break;
        }
    return r;
}
/* scan the game's import-GOT region for every slot holding `target`; return how many */
static int find_got_slots(pid_t pid, uintptr_t base, uint64_t target, uintptr_t *out, int max) {
    static uint8_t chunk[0x2000];
    int n = 0;
    for (uintptr_t off = VA_GOT_SCAN_START; off < VA_GOT_SCAN_END; off += sizeof(chunk)) {
        if (rd(pid, base + off, chunk, sizeof(chunk)) != 0)
            continue;
        for (size_t i = 0; i + 8 <= sizeof(chunk); i += 8) {
            uint64_t v;
            memcpy(&v, chunk + i, 8);
            if (v == (uint64_t)target && n < max)
                out[n++] = base + off + i;
        }
    }
    return n;
}

/* copy the hook blob and patch its three embedded addresses; 0 = ok */
static int patch_blob(uint8_t *dst, uint64_t data, uint64_t orig, uint64_t src) {
    memcpy(dst, allochook_blob, allochook_blob_len);
    int nd = 0, no = 0, ns = 0;
    for (unsigned i = 0; i + 8 <= allochook_blob_len; i++) {
        uint64_t v;
        memcpy(&v, dst + i, 8);
        if (v == ALLOCMON_PLACEHOLDER) {
            memcpy(dst + i, &data, 8);
            nd++;
        } else if (v == ALLOCMON_ORIG_PLACEHOLDER) {
            memcpy(dst + i, &orig, 8);
            no++;
        } else if (v == ALLOCMON_SRC_PLACEHOLDER) {
            memcpy(dst + i, &src, 8);
            ns++;
        }
    }
    return (nd == 1 && no == 1 && ns == 1) ? 0 : -1;
}

int main(void) {
    out("allocmon: log the game's sceKernelAllocateDirectMemory calls. Close the game, then launch it.\n");
    raise_rights();

    pid_t pid = 0;
    uintptr_t base = 0, alloc_addr = 0;
    uintptr_t gots[8];
    int ngot = 0;
    const char *const kl[] = {"libkernel.sprx", "libkernel_sys.sprx", "libkernel_web.sprx"};
    for (int t = 0; t < (WAIT_LAUNCH_S * 1000) / POLL_MS; t++) {
        pid = find_game();
        if (pid > 0) {
            base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
            if (base) {
                for (int li = 0; li < 3 && !alloc_addr; li++) {
                    uint32_t h = 0;
                    if (kernel_dynlib_handle(pid, kl[li], &h) == 0) {
                        const intptr_t a = kernel_dynlib_dlsym(pid, h, "sceKernelAllocateDirectMemory");
                        if (a) {
                            alloc_addr = (uintptr_t)a;
                            out("lib %s: AllocateDirectMemory %#lx\n", kl[li], (unsigned long)a);
                        }
                    }
                }
                if (alloc_addr) {
                    ngot = find_got_slots(pid, base, alloc_addr, gots, 8);
                    if (ngot > 0)
                        break;
                }
            }
        }
        if ((t % (1000 / POLL_MS)) == 0 && t > 0)
            out("...waiting for the game + its AllocateDirectMemory GOT (%ds)\n", (t * POLL_MS) / 1000);
        sleep_ms(POLL_MS);
    }
    if (!pid || ngot == 0) {
        out("ABORT: game or AllocateDirectMemory GOT not found (pid %d base %#lx alloc %#lx got %d)\nallocmon: done\n",
            (int)pid, (unsigned long)base, (unsigned long)alloc_addr, ngot);
        return 1;
    }
    out("hooked pid %d: AllocateDirectMemory %#lx at %d GOT slot(s):", (int)pid, (unsigned long)alloc_addr, ngot);
    for (int i = 0; i < ngot; i++)
        out(" %#lx", (unsigned long)gots[i]);
    out("\n");
    /* The 6.2 GiB type-1 call goes through a SECOND direct-memory implementation (GOT 0xa3eb400,
     * from the eboot disassembly 0x89443c3 -> 0x4387980 -> PLT 0x8f68c90). It resolves to a
     * different address than libkernel's AllocateDirectMemory, so it needs its own forwarding blob. */
    const uintptr_t cave = base + VA_CAVE, data = base + VA_DATA;
    const uintptr_t slot2 = base + 0xa3eb400u;
    uint64_t v2 = 0;
    const int have2 = (rd(pid, slot2, &v2, 8) == 0 && v2 != 0 && v2 != (uint64_t)(base + 0x8f68c96u));
    out("second implementation slot %#lx: value %#llx (%s)\n", (unsigned long)slot2, (unsigned long long)v2,
        have2 ? "hooking" : "skipped");

    /* build one blob copy per implementation: shared data ring, embedded forward target + src id */
    const unsigned blen = allochook_blob_len;
    static uint8_t blob1[0x2000];
    static uint8_t blob2[0x2000];
    if (blen > sizeof(blob1) || patch_blob(blob1, data, alloc_addr, 1) != 0 ||
        (have2 && patch_blob(blob2, data, v2, 2) != 0)) {
        out("ABORT: blob patch failed (len %u)\nallocmon: done\n", blen);
        return 1;
    }
    struct allocmon_shared s;
    memset(&s, 0, sizeof(s));
    s.magic = ALLOCMON_MAGIC;
    s.orig_alloc = alloc_addr;
    if (wr(pid, data, &s, sizeof(s)) != 0 || wr(pid, cave, blob1, blen) != 0 ||
        (have2 && wr(pid, cave + 0x200, blob2, blen) != 0)) {
        out("ABORT: install writes failed (data %u B)\nallocmon: done\n", (unsigned)sizeof(s));
        return 1;
    }
    int installed = 0;
    for (int i = 0; i < ngot; i++) {
        if (set_got(pid, gots[i], cave) != 0) {
            out("ABORT: GOT swap %d failed\nallocmon: done\n", i);
            return 1;
        }
        installed++;
    }
    if (have2 && set_got(pid, slot2, cave + 0x200) == 0)
        installed++;
    out("installed on %d slot(s); streaming the game's direct-memory allocations for %ds...\n", installed, WATCH_S);

    uint64_t printed = 0;
    for (int t = 0; t < WATCH_S; t++) {
        sleep_ms(1000);
        uint64_t hdr[4] = {0, 0, 0, 0}; /* magic, orig_alloc, seq, n */
        if (rd(pid, data, hdr, sizeof(hdr)) == 0 && hdr[3] > printed && hdr[3] <= ALLOCMON_MAX) {
            for (uint64_t k = printed; k < hdr[3]; k++) {
                struct alloc_log e;
                const uintptr_t ep = data + 4 * sizeof(uint64_t) + (uintptr_t)(k * sizeof(struct alloc_log));
                if (rd(pid, ep, &e, sizeof(e)) != 0)
                    break;
                out("  [%3lu] src %d start %#llx end %#llx size %#llx (%llu MiB) align %#llx type %d rc %#x phys %#llx\n",
                    (unsigned long)k, e.src, (unsigned long long)e.start, (unsigned long long)e.end,
                    (unsigned long long)e.size, (unsigned long long)(e.size >> 20), (unsigned long long)e.align,
                    e.mtype, (unsigned)e.rc, (unsigned long long)e.phys);
            }
            printed = hdr[3];
        }
        if (proc_stopped(pid) < 0) {
            out("game ended after %ds (%lu entries captured live)\n", t, (unsigned long)printed);
            break;
        }
    }

    rd(pid, data, &s, sizeof(s));
    out("=== AllocateDirectMemory calls: total seen %lu, logged %lu ===\n", (unsigned long)s.seq,
        (unsigned long)s.n);
    uint64_t total_ok = 0, total_fail = 0;
    int fails = 0;
    for (uint64_t i = 0; i < s.n && i < ALLOCMON_MAX; i++) {
        const struct alloc_log *e = &s.e[i];
        if (e->rc == 0)
            total_ok += e->size;
        else {
            total_fail += e->size;
            fails++;
        }
    }
    out("=== SUMMARY: %lu calls, %d failed; total requested OK %llu MiB, failed %llu MiB ===\n",
        (unsigned long)s.n, fails, (unsigned long long)(total_ok >> 20), (unsigned long long)(total_fail >> 20));
    out("allocmon: done\n");
    return 0;
}
