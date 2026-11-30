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
 *      (/data/ps5-lsfg-run.txt, rewritten by both the 120 and the 30 -> 60 module) shows HEALTHY_GEN generated
 *      frames, GUARD is removed again;
 *   4. when the game closes, the next cycle starts.
 * One launcher at a time (AUTO_LOCK); one armed payload at a time (the payload's own lock, ps5fg.c ARMED_LOCK). */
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
#define LOG_PATH "/data/ps5-fg-auto.txt"
#define AUTO_LOCK "/data/ps5-fg-auto.pid"
#define AUTOARM_FLAG "/data/ps5-fg-autoarm"   /* read and removed by the payload (ps5fg.c) */
#define LOADER_LOG "/data/ps5-fg-loader.txt"  /* the payload's report */
#define RUN_LOG "/data/ps5-lsfg-run.txt"      /* the module's counters: "flips=N gen=N ..." on the first line */
#define GUARD "/data/ps5-fg-guard"            /* frame generation loaded, not yet seen running properly */
#define AUTO_STOP "/data/ps5-fg-auto-stop"     /* a newer launcher asks this one to exit */
#define ARMED_LOCK "/data/ps5-fg-armed.pid"   /* the payload that waits for the launch (ps5fg.c) */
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

static int alive(pid_t p) {
    return p > 0 && p != getpid() && (kill(p, 0) == 0 || errno == EPERM);
}
static pid_t pid_in(const char *path) {
    char b[16] = {0};
    return read_text(path, b, sizeof(b)) ? (pid_t)atoi(b) : 0;
}
/* one launcher at a time: a newer one replaces the running one (asks it to exit; an older build that does not know
 * AUTO_STOP is ended after 6 s) */
static void take_auto_lock(void) {
    const pid_t p = pid_in(AUTO_LOCK);
    /* the lock names this launcher first: the old one exits when it sees AUTO_STOP and a lock that is not its own */
    char line[16];
    const int n = snprintf(line, sizeof(line), "%d\n", (int)getpid());
    const int fd = open(AUTO_LOCK, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0) {
        (void)!write(fd, line, (size_t)n);
        close(fd);
    }
    if (alive(p)) {
        touch(AUTO_STOP);
        for (int i = 0; i < 12 && alive(p); i++)
            usleep(500000);
        if (alive(p)) {
            (void)kill(p, SIGKILL);
            usleep(300000);
        }
        logf_("replaced the running launcher (pid %d)\n", (int)p);
        /* a payload the old launcher armed carries the old build: with the game closed it is only waiting - end it, so
         * this launcher arms its own (with the game running it may be loading: leave it) */
        const pid_t armed = pid_in(ARMED_LOCK);
        if (alive(armed) && find_game() <= 0) {
            (void)kill(armed, SIGKILL);
            usleep(300000);
            (void)unlink(ARMED_LOCK);
            (void)unlink(AUTOARM_FLAG);
            logf_("stopped the payload the old launcher had armed (pid %d)\n", (int)armed);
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

/* ---- the stats overlay's sensors: the module draws them (/data/ps5-fg-stats on), but the game process may not call
 * these (2026-11-30, 13.00: refused there). So this resident process samples them once a second while the game runs
 * and writes one line to SENSORS_PATH for the module. Calls and their use as PrefBar (X1NONs/PrefBar, GPL-3.0) makes
 * them from its own payload process; CPU use = 100 % minus each core's idle-thread (SceIdleCpu0..7) share. ---- */
#define STATS_FLAG "/data/ps5-fg-stats"
#define SENSORS_PATH "/data/ps5-fg-sensors.txt"
typedef struct {
    int64_t sec, nsec;
} ms_ts;
typedef struct {
    int32_t lo_data;
    uint32_t td_tid;
    ms_ts user, sys;
} ms_proc_stats;
_Static_assert(sizeof(ms_proc_stats) == 0x28, "sceKernelGetCpuUsage's entry is 0x28 bytes");
#define MS_MAX_THREADS 3072
static ms_proc_stats g_threads[MS_MAX_THREADS];
static int (*f_cpu_temp)(int *);
static int (*f_soc_temp)(int, int *);
static int (*f_fan)(uint16_t *, uint64_t *);
static int (*f_cpu_usage)(ms_proc_stats *, int32_t *);
static int (*f_thread_name)(uint32_t, char *);
static int (*f_soc_clock)(uint32_t *);
static int (*f_soc_power)(uint32_t *);
static unsigned g_idle_mask;
static uint32_t g_idle_tid[8];
static double g_prev_idle[8], g_prev_t;
static int g_cpu_pct = -1;

/* a libkernel function of this process, by name (the fan duty is only in libkernel_sys) */
static void *self_sym(const char *name) {
    static const char *const libs[] = {"libkernel_sys.sprx", "libkernel.sprx", "libkernel_web.sprx"};
    for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(getpid(), libs[i], &h) == 0) {
            const intptr_t a = kernel_dynlib_dlsym(getpid(), h, name);
            if (a)
                return (void *)a;
        }
    }
    return NULL;
}
static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
static int sample_cpu_use(void) {
    int32_t n = MS_MAX_THREADS;
    const int rc = f_cpu_usage(g_threads, &n);
    if (rc != 0 || n <= 0)
        return rc ? rc : -1;
    if (n > MS_MAX_THREADS)
        n = MS_MAX_THREADS;
    if (g_idle_mask != 0xffu && f_thread_name) /* each core's idle thread, until all 8 are known */
        for (int i = 0; i < n; i++) {
            char name[0x40] = {0};
            if (f_thread_name(g_threads[i].td_tid, name) != 0 || strncmp(name, "SceIdleCpu", 10) != 0 ||
                name[10] < '0' || name[10] > '7' || name[11])
                continue;
            const int core = name[10] - '0';
            if (!(g_idle_mask & (1u << core)))
                g_idle_tid[core] = g_threads[i].td_tid, g_idle_mask |= 1u << core;
        }
    double idle[8] = {0};
    unsigned seen = 0;
    for (int core = 0; core < 8; core++)
        if (g_idle_mask & (1u << core))
            for (int i = 0; i < n; i++)
                if (g_threads[i].td_tid == g_idle_tid[core]) {
                    const ms_proc_stats *t = &g_threads[i];
                    idle[core] = (double)(t->user.sec + t->sys.sec) + (double)(t->user.nsec + t->sys.nsec) / 1e9;
                    seen |= 1u << core;
                    break;
                }
    g_idle_mask = seen; /* a core whose idle thread vanished is looked for again */
    const double t = now_s();
    if (g_prev_t > 0 && t - g_prev_t > 0.2) {
        double busy = 0;
        int cores = 0;
        for (int core = 0; core < 8; core++)
            if (seen & (1u << core)) {
                double f = (idle[core] - g_prev_idle[core]) / (t - g_prev_t);
                f = f < 0 ? 0 : f > 1 ? 1 : f;
                busy += 1.0 - f, cores++;
            }
        g_cpu_pct = cores ? (int)(busy * 100.0 / cores + 0.5) : -1;
    }
    memcpy(g_prev_idle, idle, sizeof(idle));
    g_prev_t = t;
    return 0;
}
static void *sensors_thread(void *arg) {
    (void)arg;
    f_cpu_temp = (int (*)(int *))self_sym("sceKernelGetCpuTemperature");
    f_soc_temp = (int (*)(int, int *))self_sym("sceKernelGetSocSensorTemperature");
    f_fan = (int (*)(uint16_t *, uint64_t *))self_sym("sceKernelGetCurrentFanDuty");
    f_cpu_usage = (int (*)(ms_proc_stats *, int32_t *))self_sym("sceKernelGetCpuUsage");
    f_thread_name = (int (*)(uint32_t, char *))self_sym("sceKernelGetThreadName");
    f_soc_clock = (int (*)(uint32_t *))self_sym("sceKernelGetSocClock");
    f_soc_power = (int (*)(uint32_t *))self_sym("sceKernelGetSocPowerConsumption");
    int logged = 0;
    for (;;) {
        sleep(1);
        if (!exists(STATS_FLAG) || find_game() <= 0) {
            g_prev_t = 0;
            continue;
        }
        int cpu_c = -1, gpu_c = -1, fan = -1, mhz = -1, watts = -1, v = 0;
        int rc_ct = -1, rc_st = -1, rc_fan = -1, rc_clk = -1, rc_pw = -1, rc_use = -1;
        if (f_cpu_temp && (rc_ct = f_cpu_temp(&v)) == 0 && v > 0 && v < 150)
            cpu_c = v;
        if (f_soc_temp && (rc_st = f_soc_temp(0, &v)) == 0 && v > 0 && v < 150)
            gpu_c = v;
        uint16_t duty = 0;
        uint64_t chassis = 0;
        if (f_fan && (rc_fan = f_fan(&duty, &chassis)) == 0 && duty <= 1024u)
            fan = (int)(((uint32_t)duty * 100u + 512u) / 1024u); /* Q10 duty, not RPM */
        uint32_t dom[32] = {0};
        if (f_soc_clock && (rc_clk = f_soc_clock(dom)) == 0 && dom[20] >= 100u && dom[20] <= 5000u)
            mhz = (int)dom[20];
        uint32_t raw[28] = {0};
        if (f_soc_power && (rc_pw = f_soc_power(raw)) == 0) {
            uint64_t mw = 0;
            for (int lane = 0; lane < 8; lane++)
                mw += raw[lane * 3];
            if (mw > 0 && mw < 1000000u)
                watts = (int)(mw / 1000u);
        }
        if (f_cpu_usage)
            rc_use = sample_cpu_use();
        char line[192];
        const int len = snprintf(line, sizeof(line),
                                 "t=%ld cpu_c=%d gpu_c=%d cpu_pct=%d gpu_mhz=%d fan_pct=%d power_w=%d\n",
                                 (long)time(NULL), cpu_c, gpu_c, g_cpu_pct, mhz, fan, watts);
        const int fd = open(SENSORS_PATH ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0777);
        if (fd >= 0) {
            (void)!write(fd, line, (size_t)len);
            close(fd);
            (void)rename(SENSORS_PATH ".tmp", SENSORS_PATH); /* the module never reads half a line */
        }
        if (logged++ == 2) /* once, with the CPU use known */
            logf_("sensors: cpu temp rc %#x | soc temp rc %#x | fan rc %#x | cpu usage rc %#x idle cores %#x | soc "
                  "clock rc %#x | power rc %#x -> %s",
                  (unsigned)rc_ct, (unsigned)rc_st, (unsigned)rc_fan, (unsigned)rc_use, g_idle_mask, (unsigned)rc_clk,
                  (unsigned)rc_pw, line);
    }
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN); /* the sender of this payload may disconnect at any time */
    raise_rights();
    (void)unlink(LOG_PATH);
    take_auto_lock();
    {
        pthread_t th;
        if (pthread_create(&th, NULL, sensors_thread, NULL) == 0) /* the stats overlay's readings */
            pthread_detach(th);
    }
    logf_("resident (payload %zu bytes embedded)\n", (size_t)(g_payload_end - g_payload));
    printf("ps5-fg-auto: resident. Launch the game whenever you like; frame generation comes on by itself.\n"
           "Log: %s\n", LOG_PATH);
    fflush(stdout);
    notify("Frame generation: automatic mode on.\nLaunch the game whenever you like.");
    for (unsigned cycle = 1;; cycle++) {
        if (find_game() > 0) {
            logf_("cycle %u: the game is running - waiting for it to close (frame generation arms with the game closed)\n",
                  cycle);
            while (find_game() > 0)
                nap(2);
            nap(2);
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
        const pid_t armed = pid_in(ARMED_LOCK);
        if (alive(armed)) {
            logf_("cycle %u: a payload is already armed (pid %d) - waiting for the game launch\n", cycle, (int)armed);
        } else {
            (void)unlink(LOADER_LOG); /* the payload writes a new report; never read the last session's */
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
            if (!reported && file_has(LOADER_LOG, "ps5-fg: done")) {
                reported = 1;
                logf_("cycle %u: the payload stopped before the launch - see %s\n", cycle, LOADER_LOG);
                notify("Frame generation could not arm.\nSee /data/ps5-fg-loader.txt.");
            }
            nap(1);
        }
        logf_("cycle %u: the game started (pid %d)\n", cycle, (int)pid);
        int loaded = 0, healthy = 0;
        while (find_game() == pid) {
            if (!loaded && file_has(LOADER_LOG, "module loader returned 0")) {
                loaded = 1;
                touch(GUARD);
                logf_("cycle %u: frame generation loaded\n", cycle);
            }
            if (loaded && !healthy) {
                const long g = run_generated();
                if (g >= HEALTHY_GEN) {
                    healthy = 1;
                    (void)unlink(GUARD);
                    logf_("cycle %u: frame generation running (%ld generated frames)\n", cycle, g);
                }
            }
            nap(2);
        }
        logf_("cycle %u: the game closed (frame generation %s)\n", cycle,
              healthy ? "ran" : loaded ? "loaded but never ran properly - the next launch runs without it" : "not loaded");
        nap(2);
    }
    return 0;
}
