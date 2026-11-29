/* peekeboot.c - read the RUNNING the game process's own code and compare it with the PC dump.
 *
 * The Desktop dump is a backport copy, so it may not be the build the console mounts. This payload
 * reads the live process (base = kernel_dynlib_mapbase_addr + the vaddrs we disassembled) and prints
 * hex + fnv1a64 hashes of: the crash-allocation site, the RegisterBuffers2 PLT stub, the two direct
 * memory GOT slots, and the image start. Comparing those with the extracted dump proves/disproves
 * that the disassembled eboot is the mounted one.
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

static uint64_t fnv1a_seed(uint64_t h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * UINT64_C(0x100000001b3);
    return h;
}
static uint64_t fnv1a(const uint8_t *p, size_t n) {
    return fnv1a_seed(UINT64_C(0xcbf29ce484222325), p, n);
}

static void hexdump(const char *tag, uintptr_t va, const uint8_t *b, size_t n) {
    char line[3 * 32 + 8];
    for (size_t i = 0; i < n; i += 16) {
        size_t k = n - i < 16 ? n - i : 16;
        int o = 0;
        for (size_t j = 0; j < k; j++)
            o += snprintf(line + o, sizeof(line) - (size_t)o, "%02x", b[i + j]);
        printf("%s va %#lx +%#zx: %s\n", tag, (unsigned long)va, i, line);
        klog_printf("peekeboot: %s va %#lx +%#zx: %s", tag, (unsigned long)va, i, line);
    }
}

int main(void) {
    printf("peekeboot: reading the running game's code\n");
    klog_printf("peekeboot: start");
    const pid_t pid = find_game();
    if (pid <= 0) {
        printf("peekeboot: no the game process\n");
        klog_printf("peekeboot: no the game process");
        return 1;
    }
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    printf("peekeboot: pid %d base %#lx\n", (int)pid, (unsigned long)base);
    klog_printf("peekeboot: pid %d base %#lx", (int)pid, (unsigned long)base);

    static uint8_t buf[0x20000];
    /* the crash-allocation site: runtime 0x8944390 -> vaddr 0x8544390 */
    const uintptr_t site_va = 0x8544390u;
    if (mdbg_copyout(pid, (intptr_t)(base + site_va), buf, 0x60) == 0)
        hexdump("site", 0x8944390u, buf, 0x60);
    else
        printf("peekeboot: site read failed\n");
    {
        uint64_t h = UINT64_C(0xcbf29ce484222325);
        int ok = 1;
        for (size_t off = 0; off < 0x8000; off += 0x2000) {
            if (mdbg_copyout(pid, (intptr_t)(base + 0x8540000u + off), buf, 0x2000) != 0) {
                ok = 0;
                break;
            }
            h = fnv1a_seed(h, buf, 0x2000);
        }
        if (ok) {
            printf("HASH site32k va 0x8940000 fnv %016llx\n", (unsigned long long)h);
            klog_printf("peekeboot: HASH site32k va 0x8940000 fnv %016llx", (unsigned long long)h);
        } else
            printf("peekeboot: hash read failed\n");
    }
    /* image start (file offset 0x4000) + RegisterBuffers2 PLT stub + direct-memory GOT slots */
    if (mdbg_copyout(pid, (intptr_t)(base + 0x0u), buf, 0x40) == 0) {
        hexdump("image", 0x400000u, buf, 0x40);
        const uint64_t h = fnv1a(buf, 0x40);
        printf("HASH image64 fnv %016llx\n", (unsigned long long)h);
    }
    if (mdbg_copyout(pid, (intptr_t)(base + 0x8f678d0u), buf, 0x30) == 0)
        hexdump("plt", 0x8f678d0u + 0x400000u, buf, 0x30);
    uint64_t got[4] = {0, 0, 0, 0};
    const uintptr_t gv[4] = {0xa3eaa28u, 0xa3ea2b0u, 0xa3eb400u, 0xa3eb408u};
    for (int i = 0; i < 4; i++)
        (void)mdbg_copyout(pid, (intptr_t)(base + gv[i]), &got[i], 8);
    printf("GOT 0x%lx=%#llx  0x%lx=%#llx  0x%lx=%#llx  0x%lx=%#llx\n", (unsigned long)(base + gv[0]),
           (unsigned long long)got[0], (unsigned long)(base + gv[1]), (unsigned long long)got[1],
           (unsigned long)(base + gv[2]), (unsigned long long)got[2], (unsigned long)(base + gv[3]),
           (unsigned long long)got[3]);
    klog_printf("peekeboot: GOT %#llx %#llx %#llx %#llx", (unsigned long long)got[0],
                (unsigned long long)got[1], (unsigned long long)got[2], (unsigned long long)got[3]);
    printf("peekeboot: done\n");
    klog_printf("peekeboot: done");
    return 0;
}
