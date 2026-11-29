/* readas.c - read the alloc_shared struct the loader left in the RUNNING game's .bss.
 *
 * The late-allocation attempt (m3b3c) wrote its struct at base+0xe7c7000 and its flip hook stored the
 * sceKernelAvailableDirectMemorySize probe (avail_size/phys) plus the allocation rcs. Reading it now
 * tells us the game's real remaining direct-memory budget after its 6.2 GiB block.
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

#include "alloc_shared.h"

#define TITLE_ID "PPSA38500"
#define VA_DATA 0xe7c7000u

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
        printf("readas: no game\n");
        return 1;
    }
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    struct alloc_shared s;
    memset(&s, 0, sizeof(s));
    if (mdbg_copyout(pid, (intptr_t)(base + VA_DATA), &s, sizeof(s)) != 0) {
        printf("readas: read failed\n");
        return 1;
    }
    printf("readas: pid %d base %#lx size %u magic %#llx\n", (int)pid, (unsigned long)base, (unsigned)sizeof(s),
           (unsigned long long)s.magic);
    printf("calls %llu created %llu create_rc %lld tid %#llx\n", (unsigned long long)s.calls,
           (unsigned long long)s.created, (long long)s.create_rc, (unsigned long long)s.tid);
    printf("dms %#llx avail_rc %#llx avail_size %#llx (%llu MiB) avail_phys %#llx\n", (unsigned long long)s.dms,
           (unsigned long long)s.avail_rc, (unsigned long long)s.avail_size,
           (unsigned long long)(s.avail_size >> 20), (unsigned long long)s.avail_phys);
    printf("first probe rc %#llx size %#llx (%llu MiB) phys %#llx done %llu\n",
           (unsigned long long)s.first_avail_rc, (unsigned long long)s.first_avail_size,
           (unsigned long long)(s.first_avail_size >> 20), (unsigned long long)s.first_avail_phys,
           (unsigned long long)s.first_probe_done);
    printf("sf_mod_rc %lld sf_pool_rc %lld alloc_pre %#llx pool_base %#llx pool_bytes %#llx\n", (long long)s.sf_mod_rc,
           (long long)s.sf_pool_rc, (unsigned long long)s.alloc_pre, (unsigned long long)s.pool_base,
           (unsigned long long)s.pool_bytes);
    printf("alloc_base %#llx alloc_errno %lld alloc_size %#llx image_loaded %llu\n", (unsigned long long)s.alloc_base,
           (long long)s.alloc_errno, (unsigned long long)s.alloc_size, (unsigned long long)s.image_loaded);
    klog_printf("readas: dms %#llx avail_size %#llx (%llu MiB) phys %#llx rc %#llx", (unsigned long long)s.dms,
                (unsigned long long)s.avail_size, (unsigned long long)(s.avail_size >> 20),
                (unsigned long long)s.avail_phys, (unsigned long long)s.avail_rc);
    printf("readas: done\n");
    return 0;
}
