/* readalloc.c - read the allocmon ring that is still resident in the RUNNING game's .bss.
 *
 * The monitor (installed at startup by the 05:53 run) writes its entries at base+0xe7c6000:
 *   struct { u64 magic, orig_alloc, seq, n; struct alloc_log e[128]; }
 *   struct alloc_log { u64 size, align, phys, start, end; s32 mtype, rc, src; }  (56 bytes)
 * This payload only READS that memory and prints the entries, so it cannot disturb the game.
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
#define ALLOCMON_MAGIC UINT64_C(0x6e6f6d4146355350) /* "PS5FAmon", as alloc_mon_shared.h */
#define VA_DATA 0xe7c6000u
#define MAXE 128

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

struct ent {
    uint64_t size, align, phys, start, end;
    int32_t mtype, rc, src;
};

static void say(const char *s) {
    printf("%s\n", s);
    klog_printf("readalloc: %s", s);
}

int main(void) {
    const pid_t pid = find_game();
    if (pid <= 0) {
        printf("readalloc: no game\n");
        return 1;
    }
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    char line[256];
    snprintf(line, sizeof(line), "pid %d base %#lx", (int)pid, (unsigned long)base);
    say(line);
    const uintptr_t data = base + VA_DATA;
    uint64_t hdr[4] = {0, 0, 0, 0};
    if (mdbg_copyout(pid, (intptr_t)data, hdr, sizeof(hdr)) != 0) {
        say("header read failed");
        return 1;
    }
    snprintf(line, sizeof(line), "magic %#llx orig %#llx seq %llu n %llu", (unsigned long long)hdr[0],
             (unsigned long long)hdr[1], (unsigned long long)hdr[2], (unsigned long long)hdr[3]);
    say(line);
    if (hdr[0] != ALLOCMON_MAGIC) {
        say("no allocmon struct (magic mismatch)");
        return 1;
    }
    const uint64_t n = hdr[3] <= MAXE ? hdr[3] : MAXE;
    for (uint64_t i = 0; i < n; i++) {
        struct ent e;
        const uintptr_t ep = data + 4 * sizeof(uint64_t) + (uintptr_t)(i * sizeof(struct ent));
        if (mdbg_copyout(pid, (intptr_t)ep, &e, sizeof(e)) != 0) {
            say("entry read failed");
            break;
        }
        snprintf(line, sizeof(line),
                 "[%2llu] src %d start %#llx end %#llx size %#llx (%llu MiB) align %#llx type %d rc %#x phys %#llx",
                 (unsigned long long)i, e.src, (unsigned long long)e.start, (unsigned long long)e.end,
                 (unsigned long long)e.size, (unsigned long long)(e.size >> 20), (unsigned long long)e.align,
                 e.mtype, (unsigned)e.rc, (unsigned long long)e.phys);
        say(line);
    }
    say("done");
    return 0;
}
