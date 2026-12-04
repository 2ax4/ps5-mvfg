/* pssroff.c - the "PSSR off" patch as a resident payload (the same patch as patches/PPSA38500.xml "PSSR off"), for
 * consoles without PS Patch System, or to keep it out of the XML.
 *
 * the game 01.002.001 (PPSA38500): the PSSR availability check's import stub at eboot+0x8f67550 becomes
 * "xor eax,eax; ret" (31 c0 c3), what the 13.00 backport writes (found with native/tools/fp_solve.c from that
 * backport's fingerprint). The game then uses its fallback upscaler - the one the frame generation reads its motion
 * vectors from - and the frame generation's game check passes on backports that leave PSSR alone (11.60).
 *
 * Owner flow: send pssroff.elf once (payload manager or port 9021) before starting the game. It stays running and
 * patches every the game launch, like the VI-Patch payload; it can run next to VI-Patch (they touch different bytes)
 * and next to the frame generation payload (send both before starting the game, in any order).
 *
 * Safety: it writes only these 3 bytes, only when all 16 bytes of the stub are exactly 01.002.001's original (any
 * other build or an already patched stub is left alone), with the game stopped for the write and read back after.
 * Log: /data/ps5-fg/logs/ps5-pssroff.txt. One instance: a second send says "already running" and exits.
 */
#include <sys/stat.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_PSSR_STUB 0x8f67550u
#define LOG_PATH "/data/ps5-fg/logs/ps5-pssroff.txt"
#define LOCK_PORT 47992 /* VI-Patch uses 47991 */
#define POLL_MS 5       /* the frame generation payload checks this stub ~250 ms after the game appears */
static const uint8_t ORIG[16] = {0xff, 0x25, 0x0a, 0x33, 0x48, 0x01, 0x68, 0x06, 0x01, 0x00, 0x00, 0xe9, 0x80, 0xef, 0xff, 0xff};
static const uint8_t PATCH[3] = {0x31, 0xc0, 0xc3}; /* xor eax,eax; ret */

typedef struct app_info {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
} app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
static void notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void notify(const char *fmt, ...) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof(req.message), fmt, ap);
    va_end(ap);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}
static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    fflush(stdout);
    klog_printf("pssroff: %s", line);
    const int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0) {
        (void)write(fd, line, strlen(line));
        close(fd);
    }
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
static int proc_state(pid_t pid) { /* -1 gone, 1 stopped, 0 running */
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    static unsigned char buf[8192];
    size_t len = sizeof(buf);
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len == 0 || ((struct kinfo_proc *)buf)->ki_pid != pid)
        return -1;
    return ((struct kinfo_proc *)buf)->ki_stat == 4;
}
static int rd(pid_t pid, uintptr_t addr, void *dst, size_t n) {
    memset(dst, 0, n);
    return mdbg_copyout(pid, (intptr_t)addr, dst, n);
}
/* as m2inj's wr(): kernel copyin, else the debugger write; verified by reading back */
static int wr(pid_t pid, uintptr_t addr, const void *src, size_t n) {
    uint8_t back[16];
    if (kernel_proc_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 && !memcmp(back, src, n))
        return 0;
    if (mdbg_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 && !memcmp(back, src, n))
        return 0;
    return -1;
}

#define GPUMEM_FLAG "/data/ps5-fg/logs/ps5-pssroff-gpumem"

static const uint32_t VA_GPUMEM[10] = {
    0x00c7a3e1u, 0x00c7a627u, 0x0148f3b7u, 0x064a230eu, 0x067a2cf2u,
    0x08480de4u, 0x084811d7u, 0x085443a4u, 0x08b032ecu, 0x08b03968u,
};
static const uint8_t GPU_ORIG[8]  = {0x00, 0x00, 0xc0, 0x85, 0x01, 0x00, 0x00, 0x00};
static const uint8_t GPU_PATCH[8] = {0x00, 0x00, 0xc0, 0x45, 0x01, 0x00, 0x00, 0x00};

static int want_gpumem(void) {
#if defined(BASEPS5) && BASEPS5
    return 1;
#else
    struct stat st;
    return stat(GPUMEM_FLAG, &st) == 0;
#endif
}

static void patch_gpumem(pid_t pid, uintptr_t base) {
    int ok = 0;
    for (int i = 0; i < 10; i++) {
        uint8_t cur[8];
        if (rd(pid, base + VA_GPUMEM[i], cur, 8) != 0)
            continue;
        if (!memcmp(cur, GPU_PATCH, 8)) {
            ok++;
            continue;
        }
        if (!memcmp(cur, GPU_ORIG, 8) && wr(pid, base + VA_GPUMEM[i], GPU_PATCH, 8) == 0)
            ok++;
    }
    out("pid %d: GPU memory -1 GiB patched %d/10 sites\n", (int)pid, ok);
}

/* 1 applied, 2 already patched, -1 not this build / could not write, 0 not readable yet */
static int patch_once(pid_t pid, uintptr_t base) {
    uint8_t cur[16];
    if (rd(pid, base + VA_PSSR_STUB, cur, 16) != 0)
        return 0;
    if (!memcmp(cur, PATCH, 3) && !memcmp(cur + 3, ORIG + 3, 13)) {
        /* already patched (a backport or the XML did it): a base-PS5 build still needs the GPU-memory
         * patch, which the original early return skipped. Same stop/patch/resume window as below. */
        if (want_gpumem()) {
            const int stopped = kill(pid, SIGSTOP) == 0;
            if (stopped)
                for (int i = 0; i < 50 && proc_state(pid) != 1; i++)
                    sleep_ms(2);
            patch_gpumem(pid, base);
            if (stopped)
                for (int i = 0; i < 10; i++) {
                    kill(pid, SIGCONT);
                    sleep_ms(3);
                    if (proc_state(pid) == 0)
                        break;
                }
        }
        return 2;
    }
    if (memcmp(cur, ORIG, 16) != 0) {
        out("stub at %#lx is not 01.002.001's original:", (unsigned long)(base + VA_PSSR_STUB));
        for (int i = 0; i < 16; i++)
            out(" %02x", cur[i]);
        out("\n");
        return -1;
    }
    const int stopped = kill(pid, SIGSTOP) == 0;
    if (stopped)
        for (int i = 0; i < 50 && proc_state(pid) != 1; i++)
            sleep_ms(2);
    const int r = wr(pid, base + VA_PSSR_STUB, PATCH, sizeof(PATCH));
    if (r == 0 && want_gpumem())
        patch_gpumem(pid, base);
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(3);
            if (proc_state(pid) == 0)
                break;
        }
    return r == 0 ? 1 : -1;
}

int main(void) {
    (void)mkdir("/data/ps5-fg", 0777);
    (void)mkdir("/data/ps5-fg/logs", 0777); /* every log goes here */
    signal(SIGPIPE, SIG_IGN);
    struct sockaddr_in sa;
    const int lock = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(LOCK_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (lock < 0 || bind(lock, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        notify("PSSR off: already running");
        return 1;
    }
    (void)unlink(LOG_PATH);
    raise_rights();
    out("pssroff: PSSR off for the game 01.002.001 (eboot+%#x -> 31 c0 c3), firmware %#x\n", VA_PSSR_STUB,
        kernel_get_fw_version());
    if (find_game() > 0)
        notify("PSSR off: close the game and start it again (it is patched at launch).");
    else
        notify("PSSR off: ready. Start the game now.");

    pid_t done = find_game(); /* an instance already running when we start is not patched (too late) */
    for (;;) {
        const pid_t pid = find_game();
        if (pid <= 0 || pid == done) {
            if (pid <= 0)
                done = 0;
            sleep_ms(pid <= 0 ? POLL_MS : 500);
            continue;
        }
        int r = 0;
        uintptr_t base = 0;
        for (int i = 0; i < 2000 && r == 0 && proc_state(pid) >= 0; i++) { /* up to ~10 s for the eboot to map */
            if (!base)
                base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
            if (base)
                r = patch_once(pid, base);
            if (r == 0)
                sleep_ms(POLL_MS);
        }
        if (r == 1) {
            out("pid %d: PSSR off applied\n", (int)pid);
            notify("PSSR off applied");
        } else if (r == 2) {
            out("pid %d: already patched (PS Patch System XML or the backport)\n", (int)pid);
            notify("PSSR off: already in place");
        } else {
            out("pid %d: NOT patched (%s)\n", (int)pid, r < 0 ? "not 01.002.001, or the write failed" : "not reachable");
            notify("PSSR off: NOT applied - see /data/ps5-fg/logs/ps5-pssroff.txt");
        }
        done = pid;
    }
}
