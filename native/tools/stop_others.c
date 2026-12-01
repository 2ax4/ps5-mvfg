/* stop_others.c - stop any other payload that is waiting for the launch.
 *
 * The one-payload flow refuses to arm when another instance is already waiting ("another ps5-fg payload (pid N) is
 * already waiting"), which is the case when a resident launcher is armed. Send this once, then send the payload you
 * want. It lists the processes it sees and kills the ones whose process name says "payload" (the elfldr name of a
 * running payload), or one of the names the auto-launcher and the one payload give themselves (auto-ps5-mvfg.elf,
 * ps5-mvfg.elf, compared on their first 16 characters, as the listing may cut them there); the game ("eboot.bin")
 * and the shell are never touched.
 *
 * Build: bash native/tools/build-stop-others.sh
 */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0) {
        printf("stop-others: cannot list processes\n");
        return 1;
    }
    char *buf = malloc(len);
    if (!buf)
        return 1;
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len == 0) {
        printf("stop-others: cannot list processes\n");
        return 1;
    }
    const pid_t me = getpid();
    int killed = 0, listed = 0;
    for (char *p = buf; p + sizeof(struct kinfo_proc) <= buf + len;) {
        const struct kinfo_proc *ki = (const struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0)
            break;
        if (ki->ki_pid > 1 && ki->ki_pid != me) {
            if (listed < 80) {
                printf("stop-others: pid %d comm %s\n", (int)ki->ki_pid, ki->ki_comm);
                listed++;
            }
            if (strstr(ki->ki_comm, "payload") != NULL || strncmp(ki->ki_comm, "auto-ps5-mvfg.elf", 16) == 0 ||
                strncmp(ki->ki_comm, "ps5-mvfg.elf", 16) == 0) {
                printf("stop-others: killing %d (%s)\n", (int)ki->ki_pid, ki->ki_comm);
                kill(ki->ki_pid, SIGKILL);
                killed++;
            }
        }
        p += ki->ki_structsize;
    }
    free(buf);
    printf("stop-others: done (%d stopped) - send the payload you want now\n", killed);
    return 0;
}
