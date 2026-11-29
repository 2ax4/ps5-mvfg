/* readreg.c - read the reghook's reg_shared ring (second-allocator hook) from the running game.
 *
 * The reghook at registration installs hook2 on the 6.2 GiB call's import; hook2 logs every call and
 * the (main-thread, valid) availability probe after it into reg_shared.h2[]. This prints that ring.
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

#include "reg_shared.h"

#define TITLE_ID "PPSA38500"
#define VA_DATA 0xe7c6000u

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

int main(void) {
    const pid_t pid = find_game();
    if (pid <= 0) {
        printf("readreg: no game\n");
        return 1;
    }
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    static struct reg_shared s;
    memset(&s, 0, sizeof(s));
    if (mdbg_copyout(pid, (intptr_t)(base + VA_DATA), &s, sizeof(s)) != 0) {
        printf("readreg: read failed\n");
        return 1;
    }
    printf("readreg: pid %d base %#lx size %u magic %#llx dms %#llx avail %#llx (%llu MiB)\n", (int)pid,
           (unsigned long)base, (unsigned)sizeof(s), (unsigned long long)s.magic, (unsigned long long)s.dms,
           (unsigned long long)s.avail_size, (unsigned long long)(s.avail_size >> 20));
    printf("hook2: installed %llu got2 %#llx hook2 %#llx seq %llu n %llu late_done %llu\n",
           (unsigned long long)s.h2_installed, (unsigned long long)s.got2, (unsigned long long)s.hook2_addr,
           (unsigned long long)s.h2_seq, (unsigned long long)s.h2_n, (unsigned long long)s.late_done);
    printf("late alloc: region %#llx bytes %#llx alloc_rc %lld map_rc %lld | pool %#llx bytes %#llx phys %#llx "
           "alloc_rc %lld map_rc %lld\n",
           (unsigned long long)s.mod_region, (unsigned long long)s.mod_region_bytes, (long long)s.mod_alloc_rc,
           (long long)s.mod_map_rc, (unsigned long long)s.pool_base, (unsigned long long)s.pool_bytes,
           (unsigned long long)s.pool_phys, (long long)s.pool_alloc_rc, (long long)s.pool_map_rc);
    const uint64_t n = s.h2_n <= 64 ? s.h2_n : 64;
    for (uint64_t i = 0; i < n; i++) {
        const struct h2_ent *e = &s.h2[i];
        printf("[%2llu] size %#llx (%llu MiB) start %#llx end %#llx type %d rc %#x phys %#llx | avail rc %#llx "
               "size %#llx (%llu MiB) phys %#llx\n",
               (unsigned long long)i, (unsigned long long)e->size, (unsigned long long)(e->size >> 20),
               (unsigned long long)e->start, (unsigned long long)e->end, e->type, (unsigned)e->rc,
               (unsigned long long)e->phys, (unsigned long long)e->avail_rc,
               (unsigned long long)e->avail_size, (unsigned long long)(e->avail_size >> 20),
               (unsigned long long)e->avail_phys);
        klog_printf("readreg: [%llu] size %#llx rc %#x phys %#llx avail %#llx (%llu MiB)", (unsigned long long)i,
                    (unsigned long long)e->size, (unsigned)e->rc, (unsigned long long)e->phys,
                    (unsigned long long)e->avail_size, (unsigned long long)(e->avail_size >> 20));
    }
    printf("readreg: done\n");
    return 0;
}
