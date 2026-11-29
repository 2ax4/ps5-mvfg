/* symprobe.c - identify the direct-memory imports behind the game's GOT slots.
 *
 * The big allocation at 0x89443c3 gets searchEnd from the getter at 0x894439d (PLT 0x8f66a00 ->
 * GOT base+0xa3ea2b8). This resolves candidate libkernel/libSceAgc symbols in the running game and
 * prints their addresses next to the live GOT values, so we know whether searchEnd is dms, an
 * availability value, or something else.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#define TITLE_ID "PPSA38500"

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

static const char *const LIBS[] = {"libkernel.sprx", "libkernel_sys.sprx", "libkernel_web.sprx",
                                   "libSceAgc.sprx", "libSceAgcDriver.sprx"};
static const char *const SYMS[] = {"sceKernelAllocateDirectMemory", "sceKernelMapDirectMemory",
                                   "sceKernelAvailableDirectMemorySize", "sceKernelGetDirectMemorySize",
                                   "sceKernelReleaseDirectMemory", "sceKernelAllocateMainDirectMemory"};

int main(void) {
    const pid_t pid = find_game();
    if (pid <= 0) {
        printf("symprobe: no game\n");
        return 1;
    }
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    printf("symprobe: pid %d base %#lx\n", (int)pid, (unsigned long)base);
    klog_printf("symprobe: pid %d base %#lx", (int)pid, (unsigned long)base);

    static const uintptr_t slots[] = {0xa3ea2b0u, 0xa3ea2b8u, 0xa3ea2a8u, 0xa3ea2a0u, 0xa3eb400u};
    printf("GOT slots (runtime):\n");
    for (unsigned i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
        uint64_t v = 0;
        (void)mdbg_copyout(pid, (intptr_t)(base + slots[i]), &v, 8);
        printf("  %#lx -> %#llx\n", (unsigned long)(base + slots[i]), (unsigned long long)v);
        klog_printf("symprobe: GOT %#lx -> %#llx", (unsigned long)(base + slots[i]), (unsigned long long)v);
    }

    for (unsigned li = 0; li < sizeof(LIBS) / sizeof(LIBS[0]); li++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(pid, LIBS[li], &h) != 0)
            continue;
        for (unsigned si = 0; si < sizeof(SYMS) / sizeof(SYMS[0]); si++) {
            const intptr_t a = kernel_dynlib_dlsym(pid, h, SYMS[si]);
            if (a) {
                printf("  %s.%s = %#llx\n", LIBS[li], SYMS[si], (unsigned long long)a);
                klog_printf("symprobe: %s.%s = %#llx", LIBS[li], SYMS[si], (unsigned long long)a);
            }
        }
    }
    printf("symprobe: done\n");
    klog_printf("symprobe: done");
    return 0;
}
