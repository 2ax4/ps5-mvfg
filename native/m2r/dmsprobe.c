/* dmsprobe.c - print the console's direct-memory size/availability (2026-11-28).
 *
 * The game's startup aborts (int 0x41) when its 6.08 GiB contiguous WC_GARLIC allocation
 * (sceKernelAllocateDirectMemory, searchEnd = sceKernelGetDirectMemorySize()) fails.
 * We need the exact dms to place our pool at the TOP of the direct range instead of the
 * middle. This payload needs no game; elfldr captures stdout on 9021.
 */
#include <stdint.h>
#include <stdio.h>

int64_t sceKernelGetDirectMemorySize(void);
int sceKernelAvailableDirectMemorySize(int64_t searchStart, int64_t searchEnd, uint64_t alignment, uint64_t *size,
                                       int64_t *physicalAddr);

int main(void) {
    const int64_t dms = sceKernelGetDirectMemorySize();
    printf("dms = %lld (0x%llx) = %lld MiB\n", (long long)dms, (unsigned long long)dms, (long long)(dms >> 20));
    /* the size of the largest allocatable block under the whole range, 2 MiB aligned */
    uint64_t size = 0;
    int64_t phys = -1;
    const int rc = sceKernelAvailableDirectMemorySize(0, dms, 0x200000, &size, &phys);
    printf("avail(0..dms, 2M): rc=%d size=%llu (0x%llx, %llu MiB) phys=%lld (0x%llx)\n", rc,
           (unsigned long long)size, (unsigned long long)size, (unsigned long long)(size >> 20), (long long)phys,
           (unsigned long long)phys);
    return 0;
}
