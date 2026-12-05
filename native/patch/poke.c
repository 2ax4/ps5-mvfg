/* poke.c - test tool (not needed to play): checked writes into the RUNNING game, from a list.
 *
 * Reads /data/ps5-fg/logs/ps5-poke.txt: one write per line, "<eboot offset hex> <expected bytes hex> <new bytes hex>"
 * (up to 32 bytes; '#' starts a comment). The game is stopped once (SIGSTOP), every line is checked - the bytes there
 * must be the expected ones (written) or already the new ones (left) - and the game is resumed. A line whose bytes are
 * neither is refused, and said so. Results in /data/ps5-fg/logs/ps5-poke-log.txt (rewritten each run); exits.
 * For finding, without a relaunch per try, which of a patch's writes a running game reacts to. */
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
#define LOG_PATH "/data/ps5-fg/logs/ps5-poke-log.txt"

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
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    fflush(stdout);
    klog_printf("poke: %s", line);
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
    uint8_t back[64];
    if (n > sizeof(back))
        return -1;
    if (kernel_proc_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 && !memcmp(back, src, n))
        return 0;
    if (mdbg_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 && !memcmp(back, src, n))
        return 0;
    return -1;
}


static int hexbytes(const char *s, uint8_t *out, int max) {
    int n = 0;
    while (s[0] && s[1] && n < max) {
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1)
            return -1;
        out[n++] = (uint8_t)v;
        s += 2;
    }
    return *s ? -1 : n;
}

int main(void) {
    (void)mkdir("/data/ps5-fg", 0777);
    (void)mkdir("/data/ps5-fg/logs", 0777);
    signal(SIGPIPE, SIG_IGN);
    (void)unlink(LOG_PATH);
    raise_rights();
    const pid_t pid = find_game();
    if (pid <= 0) {
        out("poke: the game is not running - nothing written\n");
        return 1;
    }
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    FILE *f = fopen("/data/ps5-fg/logs/ps5-poke.txt", "r");
    if (!base || !f) {
        out("poke: %s - nothing written\n", !base ? "no eboot base" : "no /data/ps5-fg/logs/ps5-poke.txt");
        return 1;
    }
    static struct { uint32_t va; int n; uint8_t exp[32], neu[32]; } w[64];
    int nw = 0;
    char line[512];
    while (nw < 64 && fgets(line, sizeof(line), f)) {
        char a[200], b[200];
        unsigned va;
        if (line[0] == '#' || sscanf(line, "%x %199s %199s", &va, a, b) != 3)
            continue;
        const int na = hexbytes(a, w[nw].exp, 32), nb = hexbytes(b, w[nw].neu, 32);
        if (na <= 0 || na != nb) {
            out("poke: line not understood: %s", line);
            continue;
        }
        w[nw].va = va;
        w[nw].n = na;
        nw++;
    }
    fclose(f);
    const int stopped = kill(pid, SIGSTOP) == 0;
    if (stopped)
        for (int i = 0; i < 50 && proc_state(pid) != 1; i++)
            sleep_ms(2);
    int res[64];
    for (int i = 0; i < nw; i++) {
        uint8_t cur[32];
        if (rd(pid, base + w[i].va, cur, (size_t)w[i].n) != 0)
            res[i] = -2;
        else if (!memcmp(cur, w[i].neu, (size_t)w[i].n))
            res[i] = 2;
        else if (memcmp(cur, w[i].exp, (size_t)w[i].n) != 0)
            res[i] = -1;
        else
            res[i] = wr(pid, base + w[i].va, w[i].neu, (size_t)w[i].n) == 0 ? 1 : -3;
    }
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(3);
            if (proc_state(pid) == 0)
                break;
        }
    int ok = 0;
    for (int i = 0; i < nw; i++) {
        ok += res[i] > 0;
        out("poke: eboot+%#x (%d bytes): %s\n", w[i].va, w[i].n,
            res[i] == 1 ? "written" : res[i] == 2 ? "already the new bytes" : res[i] == -1 ? "REFUSED - not the expected bytes" :
            res[i] == -2 ? "not readable" : "write failed");
    }
    out("poke: done pid %d, %d of %d in place (game %s)\n", (int)pid, ok, nw, stopped ? "stopped for the writes" : "NOT stopped");
    return ok == nw ? 0 : 2;
}
