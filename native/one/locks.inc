/* locks.inc - the payloads' lock files (/data/ps5-fg-auto.pid: the auto-launcher; /data/ps5-fg-armed.pid: the one
 * payload waiting for the launch), included by native/one/ps5fg.c and native/auto/ps5fg_auto.c.
 * A lock holds "<pid> <start>": start = the process's start time (kinfo_proc ki_start, in microseconds). Lock files
 * survive a console restart and pids are reused after one, so a lock counts only while its pid runs AND started at
 * that time (2026-11-30: after a restart a stale lock named a live, unrelated pid - the launcher would have asked it
 * to stop and then killed it). A lock without a start (written by an older build) counts while its pid runs, but is
 * never grounds for a kill. */
#include <sys/sysctl.h>
#include <sys/user.h>

/* the start time of a running process, or -1 */
static long long lock_proc_start(pid_t pid) {
    if (pid <= 0)
        return -1;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    unsigned char buf[8192]; /* the kernel's kinfo_proc can be larger than the SDK's */
    size_t len = sizeof(buf);
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len < sizeof(struct kinfo_proc))
        return -1;
    const struct kinfo_proc *kp = (const struct kinfo_proc *)buf;
    if (kp->ki_pid != pid)
        return -1;
    return (long long)kp->ki_start.tv_sec * 1000000LL + (long long)kp->ki_start.tv_usec;
}
/* this process takes the lock */
static void lock_write(const char *path) {
    char line[48];
    const int n = snprintf(line, sizeof(line), "%d %lld\n", (int)getpid(), lock_proc_start(getpid()));
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0) {
        (void)!write(fd, line, (size_t)n);
        close(fd);
    }
}
/* the lock's live owner, or 0 (no lock, gone, or a pid reused since). *verified = 1 when its start time matched (only
 * then may it be stopped by force); 0 for an older build's lock without one */
static pid_t lock_owner(const char *path, int *verified) {
    if (verified)
        *verified = 0;
    char b[48] = {0};
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    (void)!read(fd, b, sizeof(b) - 1);
    close(fd);
    long long pid = 0, start = -1;
    const int n = sscanf(b, "%lld %lld", &pid, &start);
    if (n < 1 || pid <= 0)
        return 0;
    const long long s = lock_proc_start((pid_t)pid);
    if (s < 0)
        return 0;
    if (n >= 2) {
        if (s != start)
            return 0;
        if (verified)
            *verified = 1;
    }
    return (pid_t)pid;
}
