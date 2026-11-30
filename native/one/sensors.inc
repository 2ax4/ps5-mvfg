/* sensors.inc - the stats overlay's readings (the module draws them: m3b3/menu.inc, /data/ps5-fg-stats on), sampled
 * from a payload process and written to SENSORS_PATH once a second. The game process may not make these calls
 * (2026-11-30, 13.00: temperatures, clock and power 0x80020002, CPU use 0x8002004e, the fan duty not exported there).
 * Included by the auto-launcher (native/auto/ps5fg_auto.c, a thread) and by the one payload (ps5fg.c, after the module
 * is loaded, when no auto-launcher runs). The calls and their use follow PrefBar (X1NONs/PrefBar, GPL-3.0); CPU use =
 * 100 % minus each core's idle-thread (SceIdleCpu0..7) share. */
#include <sys/stat.h>

#define STATS_FLAG "/data/ps5-fg-stats"
#define SENSORS_PATH "/data/ps5-fg-sensors.txt"
#define SENSORS_AUTO_LOCK "/data/ps5-fg-auto.pid" /* the auto-launcher's lock: it samples when it runs */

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
static ms_proc_stats g_ms_threads[MS_MAX_THREADS];
static int (*f_cpu_temp)(int *);
static int (*f_soc_temp)(int, int *);
static int (*f_fan)(uint16_t *, uint64_t *);
static int (*f_cpu_usage)(ms_proc_stats *, int32_t *);
static int (*f_thread_name)(uint32_t, char *);
static int (*f_soc_clock)(uint32_t *);
static int (*f_soc_power)(uint32_t *);
static unsigned g_ms_idle_mask;
static uint32_t g_ms_idle_tid[8];
static double g_ms_prev_idle[8], g_ms_prev_t;
static int g_ms_cpu_pct = -1;

static int sensors_wanted(void) {
    struct stat st;
    return stat(STATS_FLAG, &st) == 0;
}
/* 1 = a live auto-launcher holds its lock (it does the sampling); the one payload asks, the launcher itself does not */
__attribute__((unused)) static int sensors_launcher_running(void) {
    char b[16] = {0};
    const int fd = open(SENSORS_AUTO_LOCK, O_RDONLY);
    if (fd < 0)
        return 0;
    (void)!read(fd, b, sizeof(b) - 1);
    close(fd);
    const pid_t p = (pid_t)atoi(b);
    return p > 0 && p != getpid() && kill(p, 0) == 0;
}
/* a libkernel function of this process, by name (the fan duty is only in libkernel_sys) */
static void *sensors_sym(const char *name) {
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
static void sensors_resolve(void) {
    f_cpu_temp = (int (*)(int *))sensors_sym("sceKernelGetCpuTemperature");
    f_soc_temp = (int (*)(int, int *))sensors_sym("sceKernelGetSocSensorTemperature");
    f_fan = (int (*)(uint16_t *, uint64_t *))sensors_sym("sceKernelGetCurrentFanDuty");
    f_cpu_usage = (int (*)(ms_proc_stats *, int32_t *))sensors_sym("sceKernelGetCpuUsage");
    f_thread_name = (int (*)(uint32_t, char *))sensors_sym("sceKernelGetThreadName");
    f_soc_clock = (int (*)(uint32_t *))sensors_sym("sceKernelGetSocClock");
    f_soc_power = (int (*)(uint32_t *))sensors_sym("sceKernelGetSocPowerConsumption");
}
static double sensors_now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
/* forget the CPU-use baseline (a pause in sampling must not count as one long interval) */
static void sensors_reset(void) {
    g_ms_prev_t = 0;
}
static int sensors_cpu_use(void) {
    int32_t n = MS_MAX_THREADS;
    const int rc = f_cpu_usage(g_ms_threads, &n);
    if (rc != 0 || n <= 0)
        return rc ? rc : -1;
    if (n > MS_MAX_THREADS)
        n = MS_MAX_THREADS;
    if (g_ms_idle_mask != 0xffu && f_thread_name) /* each core's idle thread, until all 8 are known */
        for (int i = 0; i < n; i++) {
            char name[0x40] = {0};
            if (f_thread_name(g_ms_threads[i].td_tid, name) != 0 || strncmp(name, "SceIdleCpu", 10) != 0 ||
                name[10] < '0' || name[10] > '7' || name[11])
                continue;
            const int core = name[10] - '0';
            if (!(g_ms_idle_mask & (1u << core)))
                g_ms_idle_tid[core] = g_ms_threads[i].td_tid, g_ms_idle_mask |= 1u << core;
        }
    double idle[8] = {0};
    unsigned seen = 0;
    for (int core = 0; core < 8; core++)
        if (g_ms_idle_mask & (1u << core))
            for (int i = 0; i < n; i++)
                if (g_ms_threads[i].td_tid == g_ms_idle_tid[core]) {
                    const ms_proc_stats *t = &g_ms_threads[i];
                    idle[core] = (double)(t->user.sec + t->sys.sec) + (double)(t->user.nsec + t->sys.nsec) / 1e9;
                    seen |= 1u << core;
                    break;
                }
    g_ms_idle_mask = seen; /* a core whose idle thread vanished is looked for again */
    const double t = sensors_now_s();
    if (g_ms_prev_t > 0 && t - g_ms_prev_t > 0.2) {
        double busy = 0;
        int cores = 0;
        for (int core = 0; core < 8; core++)
            if (seen & (1u << core)) {
                double f = (idle[core] - g_ms_prev_idle[core]) / (t - g_ms_prev_t);
                f = f < 0 ? 0 : f > 1 ? 1 : f;
                busy += 1.0 - f, cores++;
            }
        g_ms_cpu_pct = cores ? (int)(busy * 100.0 / cores + 0.5) : -1;
    }
    memcpy(g_ms_prev_idle, idle, sizeof(idle));
    g_ms_prev_t = t;
    return 0;
}
/* one sample, written to SENSORS_PATH (whole lines only: written aside, then renamed); diag gets the calls' rcs */
static void sensors_sample(char *diag, size_t dcap) {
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
        rc_use = sensors_cpu_use();
    char line[192];
    const int len = snprintf(line, sizeof(line), "t=%ld cpu_c=%d gpu_c=%d cpu_pct=%d gpu_mhz=%d fan_pct=%d power_w=%d\n",
                             (long)time(NULL), cpu_c, gpu_c, g_ms_cpu_pct, mhz, fan, watts);
    const int fd = open(SENSORS_PATH ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0) {
        (void)!write(fd, line, (size_t)len);
        close(fd);
        (void)rename(SENSORS_PATH ".tmp", SENSORS_PATH);
    }
    snprintf(diag, dcap,
             "cpu temp rc %#x | soc temp rc %#x | fan rc %#x | cpu usage rc %#x idle cores %#x | soc clock rc %#x | "
             "power rc %#x -> %s",
             (unsigned)rc_ct, (unsigned)rc_st, (unsigned)rc_fan, (unsigned)rc_use, g_ms_idle_mask, (unsigned)rc_clk,
             (unsigned)rc_pw, line);
}
