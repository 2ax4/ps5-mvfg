/* ps5fg_auto.c - the resident auto-launcher for the one payload (native/one). Send it once (or put it in the payload
 * manager's autoload): it stays running and arms frame generation for every game launch, so there is no
 * "send, then launch within 2 minutes" any more. Idea and loop shape from LPZ Framegen's auto launcher (Lilpez,
 * GPL-3.0); written for this project.
 *
 * Each cycle, with the game closed:
 *   1. the crash fallback: if the last session loaded frame generation but ended before it ran properly (the marker
 *      GUARD is still there), this launch is left alone - the game starts without it - and the next one tries again;
 *   2. otherwise it writes AUTOARM_FLAG and sends the embedded payload to the local ELF loader (127.0.0.1:9021). The
 *      payload sees the flag and waits for the launch with no time limit (m2inj), hooks it, and loads the module once
 *      the game is in the world;
 *   3. while the game runs: when the payload reports the module loaded, GUARD is created; when the module's run log
 *      (/data/ps5-fg/logs/ps5-lsfg-run.txt, rewritten by both the 120 and the 30 -> 60 module) shows HEALTHY_GEN generated
 *      frames, GUARD is removed again;
 *   4. when the game closes, the next cycle starts.
 * One launcher at a time (AUTO_LOCK); one armed payload at a time (the payload's own lock, ps5fg.c ARMED_LOCK). */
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
#include <pthread.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define LOG_PATH "/data/ps5-fg/logs/ps5-fg-auto.txt"
#define AUTO_LOCK "/data/ps5-fg/state/auto.pid"
#define AUTOARM_FLAG "/data/ps5-fg/switches/autoarm"   /* read and removed by the payload (ps5fg.c) */
#define LOADER_LOG "/data/ps5-fg/logs/ps5-fg-loader.txt"  /* the payload's report */
#define LOADER_PREV "/data/ps5-fg/logs/ps5-fg-loader-prev.txt" /* the last session's report, kept when the launcher arms again */
#define RUN_LOG "/data/ps5-fg/logs/ps5-lsfg-run.txt"      /* the module's counters: "flips=N gen=N ..." on the first line */
#define GUARD "/data/ps5-fg/switches/guard"            /* frame generation loaded, not yet seen running properly */
#define AUTO_STOP "/data/ps5-fg/switches/auto-stop"     /* a newer launcher asks this one to exit */
#define ARMED_LOCK "/data/ps5-fg/state/armed.pid"   /* the payload that waits for the launch (ps5fg.c) */
#define NOAUTO "/data/ps5-fg/switches/noauto"         /* the menu's Auto-launch OFF: launches run without frame generation */
#define HEALTHY_GEN 300                       /* generated frames that count as "running properly" (5-10 s) */

/* the payload, embedded at build time (build.sh copies it to a path without spaces) */
#ifndef PAYLOAD_ELF
#error "build with -DPAYLOAD_ELF=\"<path to ps5-fg.elf>\" (native/auto/build.sh)"
#endif
__asm__(".section .rodata\n.balign 16\n.global g_payload\ng_payload:\n.incbin \"" PAYLOAD_ELF "\"\n"
        ".global g_payload_end\ng_payload_end:\n.previous\n");
extern const unsigned char g_payload[], g_payload_end[];

typedef struct {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
} app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

/* on-screen notification (ps5-payload-sdk samples/hello_world, as native/m2r/fwprobe.c) */
typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
static void notify(const char *msg) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message), "%s", msg);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    klog_printf("ps5-fg-auto: %s", line);
    const int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0) {
        char stamp[32];
        const time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        const int n = (int)strftime(stamp, sizeof(stamp), "%H:%M:%S ", &tm);
        (void)!write(fd, stamp, (size_t)n);
        (void)!write(fd, line, strlen(line));
        close(fd);
    }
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

/* the game's eboot process (title PPSA38500), or 0 */
static pid_t find_game(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0)
        return 0;
    len += len / 4;
    uint8_t *buf = malloc(len);
    if (!buf || sysctl(mib, 4, buf, &len, NULL, 0) != 0) {
        free(buf);
        return 0;
    }
    pid_t found = 0;
    for (uint8_t *p = buf; p + sizeof(int) <= buf + len;) {
        const struct kinfo_proc *ki = (const struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0)
            break;
        app_info_t ai;
        memset(&ai, 0, sizeof(ai));
        /* as native/one/ps5fg.c: the title ID's offset in the app-info record is not fixed, so search all of it */
        if (sceKernelGetAppInfo(ki->ki_pid, &ai) == 0 && strstr(ki->ki_comm, "eboot") != NULL)
            for (size_t o = 0; o + 9 <= sizeof(ai); o++)
                if (memcmp((const char *)&ai + o, TITLE_ID, 9) == 0)
                    found = ki->ki_pid;
        p += ki->ki_structsize;
    }
    free(buf);
    return found;
}

static int exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}
static void touch(const char *path) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0)
        close(fd);
}
/* the first `cap` bytes of a small text file, NUL-terminated; 0 = not readable */
static int read_text(const char *path, char *buf, size_t cap) {
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    const ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    return n > 0;
}
static int file_has(const char *path, const char *needle) {
    static char buf[65536];
    return read_text(path, buf, sizeof(buf)) && strstr(buf, needle) != NULL;
}
/* why the payload stopped before the launch, for the notification (owner, 2026-12-06: "could not arm. See ..." said
 * nothing): its last "why: " line (one/ps5fg.c why()), else - a payload from before that line existed - the line right
 * before its "ps5-fg: done", which is where every stop writes what happened. Empty when neither is there. */
static void loader_reason(char *res, size_t cap) {
    static char buf[65536];
    res[0] = 0;
    if (cap < 2 || !read_text(LOADER_LOG, buf, sizeof(buf)))
        return;
    const char *w = NULL;
    for (const char *p = buf; (p = strstr(p, "why: ")) != NULL; p += 5)
        if (p == buf || p[-1] == '\n')
            w = p + 5;
    if (!w) {
        const char *d = strstr(buf, "\nps5-fg: done");
        if (!d)
            return;
        w = d;
        while (w > buf && w[-1] != '\n')
            w--;
    }
    size_t n = strcspn(w, "\r\n");
    if (n >= cap)
        n = cap - 1;
    while (n > 0 && (w[n - 1] == '.' || w[n - 1] == ' '))
        n--; /* the notification adds its own full stop */
    memcpy(res, w, n);
    res[n] = 0;
}
/* real frames the module handled so far ("flips=N" starts the run log's first line); -1 = not there yet */
static long run_flips(void) {
    char buf[1024];
    if (!read_text(RUN_LOG, buf, sizeof(buf)) || strncmp(buf, "flips=", 6) != 0)
        return -1;
    return strtol(buf + 6, NULL, 10);
}
/* generated frames so far, from the module's run log ("... gen=N ..." on its first line); -1 = not there yet */
static long run_generated(void) {
    char buf[1024];
    if (!read_text(RUN_LOG, buf, sizeof(buf)))
        return -1;
    const char *g = strstr(buf, " gen=");
    return g ? strtol(g + 5, NULL, 10) : -1;
}

/* send the embedded payload to the local ELF loader */
static int send_payload(void) {
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
        return -errno;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(9021);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        const int e = errno;
        close(s);
        return -e;
    }
    int rc = 0;
    for (const unsigned char *p = g_payload; p < g_payload_end;) {
        const size_t n = (size_t)(g_payload_end - p) > 65536 ? 65536 : (size_t)(g_payload_end - p);
        const ssize_t w = write(s, p, n);
        if (w <= 0) {
            rc = -EIO;
            break;
        }
        p += w;
    }
    close(s);
    return rc;
}

#include "../one/locks.inc" /* the lock files, with the owner's start time (shared with the one payload) */

static int alive(pid_t p) {
    return p > 0 && p != getpid() && (kill(p, 0) == 0 || errno == EPERM);
}
static pid_t pid_in(const char *path) {
    char b[16] = {0};
    return read_text(path, b, sizeof(b)) ? (pid_t)atoi(b) : 0;
}
/* one launcher at a time: a newer one replaces the running one (asks it to exit; one that does not is ended after
 * 6 s - only when its lock's start time proves the pid is still that launcher) */
static void take_auto_lock(void) {
    int verified = 0;
    pid_t p = lock_owner(AUTO_LOCK, &verified);
    if (p == getpid())
        p = 0;
    /* the lock names this launcher first: the old one exits when it sees AUTO_STOP and a lock that is not its own */
    lock_write(AUTO_LOCK);
    if (p > 0) {
        touch(AUTO_STOP);
        for (int i = 0; i < 12 && alive(p); i++)
            usleep(500000);
        if (alive(p)) {
            if (verified) {
                (void)kill(p, SIGKILL);
                usleep(300000);
            } else
                logf_("the old launcher (pid %d, an older build's lock) did not exit; not forced\n", (int)p);
        }
        logf_("replaced the running launcher (pid %d)\n", (int)p);
    }
    /* any other launcher by name: one whose lock was overwritten or could not be verified */
    if (kill_named(AUTO_PROC_NAME) > 0) {
        usleep(300000);
        logf_("ended an older launcher found by name\n");
    }
    {
        /* a payload an older launcher armed carries the old build: with the game closed it is only waiting - end it,
         * so this launcher arms its own (with the game running it may be loading: leave it). By a verified lock, or
         * by name. */
        int armed_verified = 0;
        const pid_t armed = lock_owner(ARMED_LOCK, &armed_verified);
        if (armed > 0 && armed_verified && find_game() <= 0) {
            (void)kill(armed, SIGKILL);
            usleep(300000);
            (void)unlink(ARMED_LOCK);
            (void)unlink(AUTOARM_FLAG);
            logf_("stopped the payload the old launcher had armed (pid %d)\n", (int)armed);
        }
        /* an armed payload found by name, with the game closed: it carries an older build */
        if (find_game() <= 0 && kill_named(ONE_PROC_NAME) > 0) {
            usleep(300000);
            (void)unlink(ARMED_LOCK);
            (void)unlink(AUTOARM_FLAG);
            logf_("stopped an armed payload found by name\n");
        }
    }
    (void)unlink(AUTO_STOP);
}
/* a newer launcher took over: exit (checked in every wait) */
static void check_stop(void) {
    if (exists(AUTO_STOP) && pid_in(AUTO_LOCK) != getpid()) {
        logf_("a newer launcher took over - exiting\n");
        exit(0);
    }
}
static void nap(unsigned s) {
    sleep(s);
    check_stop();
}

#include "../one/sensors.inc" /* the stats overlay's readings (shared with the one payload, ps5fg.c) */

/* the readings, once a second while the overlay is on and the game runs */
static void *sensors_thread(void *arg) {
    (void)arg;
    sensors_resolve();
    int logged = 0;
    for (;;) {
        sleep(1);
        if (!sensors_wanted() || find_game() <= 0) {
            sensors_reset();
            continue;
        }
        char diag[384];
        sensors_sample(diag, sizeof(diag));
        if (logged++ == 2) /* once, with the CPU use known */
            logf_("sensors: %s", diag);
    }
    return NULL;
}

int main(void) {
    /* the folders it writes in (the payload makes the rest and moves an earlier version's files in: layout.inc) */
    (void)mkdir("/data/ps5-fg", 0777);
    (void)mkdir("/data/ps5-fg/logs", 0777); /* every log goes here */
    (void)mkdir("/data/ps5-fg/state", 0777);
    (void)mkdir("/data/ps5-fg/switches", 0777);
    proc_set_name(AUTO_PROC_NAME); /* listed (and endable) in a payload manager; how a newer launcher finds this one */
    signal(SIGPIPE, SIG_IGN); /* the sender of this payload may disconnect at any time */
    raise_rights();
    (void)unlink(LOG_PATH);
    take_auto_lock();
    /* Auto-launch OFF lasts until the launcher is started again (sent, or the console's autoload): with frame generation
     * off the menu that switches it back is not reachable, so a new start is the way back */
    const int was_off = rmdir(NOAUTO) == 0 || unlink(NOAUTO) == 0; /* the menu writes a folder; a file works too */
    if (was_off)
        logf_("Auto-launch was OFF (the menu): on again with this start\n");
    {
        pthread_t th;
        if (pthread_create(&th, NULL, sensors_thread, NULL) == 0) /* the stats overlay's readings */
            pthread_detach(th);
    }
    logf_("resident (payload %zu bytes embedded)\n", (size_t)(g_payload_end - g_payload));
    printf("ps5-fg-auto: resident. Launch the game whenever you like; frame generation comes on by itself.\n"
           "Log: %s\n", LOG_PATH);
    fflush(stdout);
    notify(was_off ? "Frame generation: automatic mode on (Auto-launch was OFF - on again).\nLaunch the game whenever "
                     "you like."
                   : "Frame generation: automatic mode on.\nLaunch the game whenever you like.");
    for (unsigned cycle = 1;; cycle++) {
        if (find_game() > 0) {
            logf_("cycle %u: the game is running - waiting for it to close (frame generation arms with the game closed)\n",
                  cycle);
            while (find_game() > 0)
                nap(2);
            nap(2);
        }
        if (exists(NOAUTO)) {
            logf_("cycle %u: Auto-launch is OFF (the menu) - this launch runs without frame generation; start the "
                  "launcher again to turn it back on\n", cycle);
            pid_t pid = 0;
            while ((pid = find_game()) <= 0)
                nap(2);
            notify("Frame generation: Auto-launch is OFF (menu).\nSend the auto-launcher again to turn it back on.");
            while (find_game() == pid)
                nap(2);
            continue;
        }
        if (exists(GUARD)) {
            (void)unlink(GUARD);
            logf_("cycle %u: the last session loaded frame generation but ended before it ran properly - this launch "
                  "runs without it, the next one tries again\n", cycle);
            notify("Frame generation did not start properly last time.\nThis launch runs without it; the next one "
                   "tries again.");
            pid_t pid = 0;
            while ((pid = find_game()) <= 0)
                nap(2);
            while (find_game() == pid)
                nap(2);
            continue;
        }
        (void)unlink(RUN_LOG); /* this session's counters only */
        const pid_t armed = lock_owner(ARMED_LOCK, NULL);
        if (armed > 0 && armed != getpid()) {
            logf_("cycle %u: a payload is already armed (pid %d) - waiting for the game launch\n", cycle, (int)armed);
        } else {
            /* the payload writes a new report; never read the last session's - but keep it: a game that crashed before
             * frame generation loaded has only those lines (where our code went, what was refused) */
            if (rename(LOADER_LOG, LOADER_PREV) == 0)
                logf_("cycle %u: the last session's loader report is kept as %s\n", cycle, LOADER_PREV);
            touch(AUTOARM_FLAG);
            const int rc = send_payload();
            if (rc != 0) {
                (void)unlink(AUTOARM_FLAG);
                logf_("cycle %u: could not reach the ELF loader on 127.0.0.1:9021 (%d) - retrying in 10 s\n", cycle, rc);
                nap(10);
                continue;
            }
            logf_("cycle %u: frame generation armed - waiting for the game launch\n", cycle);
        }
        pid_t pid = 0;
        int reported = 0;
        while ((pid = find_game()) <= 0) {
            /* the payload stopped before the game started (e.g. no Lossless.dll for a tester build): say so once */
            if (!reported && file_has(LOADER_LOG, "has no profile in fw_profiles.h")) { /* m2inj's line */
                /* no row for this firmware: re-arming at every launch can never work (the payload already showed
                 * a notification saying so) - stop instead of failing again each time */
                logf_("cycle %u: this firmware has no profile in this build - the launcher stops (see %s)\n", cycle,
                      LOADER_LOG);
                exit(0);
            }
            if (!reported && file_has(LOADER_LOG, "ps5-fg: done")) {
                reported = 1;
                char reason[240], msg[400];
                loader_reason(reason, sizeof(reason));
                logf_("cycle %u: the payload stopped before the launch%s%s - see %s\n", cycle, reason[0] ? ": " : "",
                      reason, LOADER_LOG);
                if (reason[0])
                    snprintf(msg, sizeof(msg), "Frame generation could not arm:\n%s.\n(Full report: %s)", reason,
                             LOADER_LOG);
                else
                    snprintf(msg, sizeof(msg), "Frame generation could not arm.\nSee %s.", LOADER_LOG);
                notify(msg);
            }
            nap(1);
        }
        logf_("cycle %u: the game started (pid %d)\n", cycle, (int)pid);
        int loaded = 0, healthy = 0, off = 0;
        while (find_game() == pid) {
            if (!loaded && file_has(LOADER_LOG, "module loader returned 0")) {
                loaded = 1;
                touch(GUARD);
                logf_("cycle %u: frame generation loaded\n", cycle);
            }
            if (loaded && !healthy) {
                /* generation switched off in the menu (gens0): no generated frames is expected, so judge the session
                 * by real frames - the module still counts them, and a bring-up crash still leaves the guard */
                const int gen_off = exists("/data/ps5-fg/switches/gens0");
                const long n = gen_off ? run_flips() : run_generated();
                if (n >= HEALTHY_GEN) {
                    healthy = 1;
                    off = gen_off;
                    (void)unlink(GUARD);
                    logf_("cycle %u: frame generation running (%ld %s)\n", cycle, n,
                          gen_off ? "real frames, generation switched off" : "generated frames");
                }
            }
            nap(2);
        }
        logf_("cycle %u: the game closed (frame generation %s)\n", cycle,
              healthy ? (off ? "ran, generation switched off" : "ran")
              : loaded ? "loaded but never ran properly - the next launch runs without it"
                       : "not loaded - its loader report stays as " LOADER_PREV " after the next arming");
        nap(2);
    }
    return 0;
}
