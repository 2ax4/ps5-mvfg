/* m3b2b.c - M3b-2b: load a real PIE ELF into the game with the in-process loader and run its entry (2026-11-27).
 *
 * Builds on M3b-2a (fresh exec memory proven). Now, instead of a flat marker blob, we load a real ET_DYN ELF
 * (embedded testpie[], see testpie.c / build-testpie.sh):
 *   1. parse the ELF: PT_LOAD segments, .rela.dyn (R_X86_64_RELATIVE), e_entry;
 *   2. install the one-shot SetFlip hook; its thread mmaps one RW region sized for the whole module and waits;
 *   3. copy each PT_LOAD segment's file bytes into the region (base = mmap result, vaddr base = min p_vaddr), zero the
 *      bss tail;
 *   4. apply every R_X86_64_RELATIVE relocation: *(base + r_offset - min_vaddr) = base + r_addend - min_vaddr;
 *   5. lift the whole region to R+X (kernel_mprotect);
 *   6. signal the thread; it calls base + (e_entry - min_vaddr) = test_entry(s), which writes a marker and returns 42
 *      only if the relocation was applied (it dereferences a relocated string pointer);
 *   7. report and restore.
 *
 * Success = call_result 42 + the marker file, i.e. "a real PIE with relocations loads and runs inside the game".
 */
#include <sys/stat.h>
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
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "threadblob_blob.h"
#include "alloc_shared.h"
#include "testpie_blob.h"

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_SF_STUB 0x8f69210u
#define VA_SF_GOT 0xa3eb6c0u
#define VA_CAVE 0x8f6b000u
#define VA_CAVE_END 0x8f6c000u
#define VA_DATA 0xe7c7000u
#define VA_EBOOT_END 0xe7c8000u
#define THREAD_ENTRY_OFF 0x200u
#define MARKER_PATH "/data/ps5-fg/logs/ps5-m3b2b-ran.txt"
#define MARKER_MSG "M3b2b: marker written by the loaded PIE\n"

/* --- minimal ELF64 definitions (little-endian x86_64, as built by build-testpie.sh) --- */
typedef uint64_t Elf64_Addr, Elf64_Off, Elf64_Xword;
typedef uint16_t Elf64_Half;
typedef uint32_t Elf64_Word;
typedef int64_t Elf64_Sxword;

typedef struct {
    unsigned char e_ident[16];
    Elf64_Half e_type;
    Elf64_Half e_machine;
    Elf64_Word e_version;
    Elf64_Addr e_entry;
    Elf64_Off e_phoff;
    Elf64_Off e_shoff;
    Elf64_Word e_flags;
    Elf64_Half e_ehsize;
    Elf64_Half e_phentsize;
    Elf64_Half e_phnum;
    Elf64_Half e_shentsize;
    Elf64_Half e_shnum;
    Elf64_Half e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    Elf64_Word p_type;
    Elf64_Word p_flags;
    Elf64_Off p_offset;
    Elf64_Addr p_vaddr;
    Elf64_Addr p_paddr;
    Elf64_Xword p_filesz;
    Elf64_Xword p_memsz;
    Elf64_Xword p_align;
} Elf64_Phdr;

typedef struct {
    Elf64_Word sh_name;
    Elf64_Word sh_type;
    Elf64_Xword sh_flags;
    Elf64_Addr sh_addr;
    Elf64_Off sh_offset;
    Elf64_Xword sh_size;
    Elf64_Word sh_link;
    Elf64_Word sh_info;
    Elf64_Xword sh_addralign;
    Elf64_Xword sh_entsize;
} Elf64_Shdr;

typedef struct {
    Elf64_Addr r_offset;
    Elf64_Xword r_info;
    Elf64_Sxword r_addend;
} Elf64_Rela;

#define ET_DYN 3
#define EM_X86_64 62
#define PT_LOAD 1
#define SHT_RELA 4
#define ELF64_R_TYPE(i) ((uint32_t)((i) & 0xffffffff))
#define R_X86_64_RELATIVE 8

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

typedef struct app_info {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
} app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    fflush(stdout);
    klog_printf("m3b2b: %s", line);
}
static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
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
static int proc_stopped(pid_t pid) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    static unsigned char buf[8192];
    size_t len = sizeof(buf);
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len == 0)
        return -1;
    return ((struct kinfo_proc *)buf)->ki_pid == pid ? (((struct kinfo_proc *)buf)->ki_stat == 4) : -1;
}
static int rd(pid_t pid, uintptr_t addr, void *dst, size_t n) {
    memset(dst, 0, n);
    return mdbg_copyout(pid, (intptr_t)addr, dst, n);
}
static int wr(pid_t pid, uintptr_t addr, const void *src, size_t n, const char *what) {
    uint8_t *back = malloc(n);
    if (!back)
        return -1;
    int ok = (kernel_proc_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 &&
              memcmp(back, src, n) == 0);
    if (!ok)
        ok = (mdbg_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 && memcmp(back, src, n) == 0);
    free(back);
    if (what)
        out("  %s: %zu bytes at %#lx %s\n", what, n, (unsigned long)addr, ok ? "written" : "FAILED");
    return ok ? 0 : -1;
}
static int set_got(pid_t pid, uintptr_t got, uint64_t value, const char *what) {
    int stopped = (kill(pid, SIGSTOP) == 0);
    if (stopped)
        for (int i = 0; i < 100 && proc_stopped(pid) != 1; i++)
            sleep_ms(2);
    const int r = wr(pid, got, &value, 8, what);
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(4);
            if (proc_stopped(pid) == 0)
                break;
        }
    return r;
}
static uintptr_t lib_sym(pid_t pid, const char *const *libs, int nlibs, const char *sym) {
    for (int i = 0; i < nlibs; i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(pid, libs[i], &h) == 0) {
            const intptr_t a = kernel_dynlib_dlsym(pid, h, sym);
            if (a) {
                out("  %s -> %#lx (%s)\n", sym, (unsigned long)a, libs[i]);
                return (uintptr_t)a;
            }
        }
    }
    out("  WARNING: %s not found\n", sym);
    return 0;
}

int main(void) {
    (void)mkdir("/data/ps5-fg", 0777);
    (void)mkdir("/data/ps5-fg/logs", 0777); /* every log goes here */
    out("m3b2b: load a real PIE into the game and run its entry\n");
    raise_rights();
    const pid_t pid = find_game();
    if (pid <= 0) {
        out("the game not running\nm3b2b: done\n");
        return 1;
    }
    (void)unlink(MARKER_PATH);

    /* ---- parse the embedded ELF ---- */
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)testpie;
    if (testpie_len < sizeof(*eh) || eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' || eh->e_ident[2] != 'L' ||
        eh->e_ident[3] != 'F' || eh->e_ident[4] != 2 || eh->e_machine != EM_X86_64 || eh->e_type != ET_DYN) {
        out("ABORT: embedded test PIE is not a valid x86_64 ET_DYN ELF\nm3b2b: done\n");
        return 1;
    }
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(testpie + eh->e_phoff);
    uint64_t min_vaddr = UINT64_MAX, max_vaddr = 0;
    int nload = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD)
            continue;
        nload++;
        if (ph[i].p_vaddr < min_vaddr)
            min_vaddr = ph[i].p_vaddr;
        if (ph[i].p_vaddr + ph[i].p_memsz > max_vaddr)
            max_vaddr = ph[i].p_vaddr + ph[i].p_memsz;
        out("  PT_LOAD %d: off %#lx vaddr %#lx filesz %#lx memsz %#lx flg %#x\n", i, (unsigned long)ph[i].p_offset,
            (unsigned long)ph[i].p_vaddr, (unsigned long)ph[i].p_filesz, (unsigned long)ph[i].p_memsz, ph[i].p_flags);
    }
    if (nload == 0 || min_vaddr == UINT64_MAX) {
        out("ABORT: no PT_LOAD segments\nm3b2b: done\n");
        return 1;
    }
    const uint64_t total_size = align_up(max_vaddr - min_vaddr, 0x1000);
    const uint64_t entry_offset = eh->e_entry - min_vaddr;
    out("  e_entry %#lx min_vaddr %#lx -> entry_offset %#lx, total_size %#lx\n", (unsigned long)eh->e_entry,
        (unsigned long)min_vaddr, (unsigned long)entry_offset, (unsigned long)total_size);

    /* find .rela.dyn via section headers */
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(testpie + eh->e_shoff);
    const Elf64_Shdr *shstr = (eh->e_shstrndx < eh->e_shnum) ? &sh[eh->e_shstrndx] : NULL;
    const Elf64_Shdr *rela = NULL;
    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_RELA)
            continue;
        const char *nm = shstr ? (const char *)(testpie + shstr->sh_offset + sh[i].sh_name) : "";
        if (strcmp(nm, ".rela.dyn") == 0) {
            rela = &sh[i];
            break;
        }
    }
    if (!rela) {
        out("ABORT: .rela.dyn not found\nm3b2b: done\n");
        return 1;
    }
    const int nrela = (int)(rela->sh_size / sizeof(Elf64_Rela));
    out("  .rela.dyn: %d entries at file offset %#lx\n", nrela, (unsigned long)rela->sh_offset);

    /* ---- resolve the SetFlip GOT and symbols (same as m3b2a) ---- */
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    uint8_t stub[6];
    int32_t disp = 0;
    if (!base || rd(pid, base + VA_SF_STUB, stub, 6) != 0 || stub[0] != 0xff || stub[1] != 0x25) {
        out("ABORT: SetFlip stub not found\nm3b2b: done\n");
        return 1;
    }
    memcpy(&disp, stub + 2, 4);
    const uintptr_t got = base + VA_SF_STUB + 6 + (intptr_t)disp;
    if (got != base + VA_SF_GOT) {
        out("ABORT: SetFlip GOT mismatch\nm3b2b: done\n");
        return 1;
    }
    const uintptr_t cave = base + VA_CAVE, data = base + VA_DATA;
    uint64_t cur = 0;
    rd(pid, got, &cur, 8);
    if (cur == cave || !cur || (cur >= base && cur < base + VA_EBOOT_END)) {
        out("ABORT: SetFlip GOT in an unexpected state (%#lx)\nm3b2b: done\n", (unsigned long)cur);
        return 1;
    }

    const char *const kl[] = {"libkernel.sprx", "libkernel_sys.sprx", "libkernel_web.sprx"};
    const char *const lc[] = {"libc.sprx", "libSceLibcInternal.sprx", "libkernel.sprx", "libkernel_sys.sprx",
                              "libkernel_web.sprx"};
    const uintptr_t create = lib_sym(pid, kl, 3, "scePthreadCreate");
    const uintptr_t usleep_fn = lib_sym(pid, kl, 3, "sceKernelUsleep");
    const uintptr_t mmap_fn = lib_sym(pid, lc, 5, "mmap");
    const uintptr_t open_fn = lib_sym(pid, lc, 5, "open");
    const uintptr_t write_fn = lib_sym(pid, lc, 5, "write");
    const uintptr_t close_fn = lib_sym(pid, lc, 5, "close");
    if (!create || !mmap_fn) {
        out("ABORT: required symbols not resolved (scePthreadCreate %#lx, mmap %#lx)\nm3b2b: done\n",
            (unsigned long)create, (unsigned long)mmap_fn);
        return 1;
    }

    /* ---- install the hook + shared struct (thread mmaps total_size) ---- */
    static uint8_t blob[VA_CAVE_END - VA_CAVE];
    memcpy(blob, threadblob_blob, threadblob_blob_len);
    int nph = 0;
    for (unsigned i = 0; i + 8 <= threadblob_blob_len; i++) {
        uint64_t v;
        memcpy(&v, blob + i, 8);
        if (v == A_PLACEHOLDER) {
            uint64_t da = data;
            memcpy(blob + i, &da, 8);
            nph++;
        }
    }
    if (nph != 1) {
        out("ABORT: placeholder x%d (need 1)\nm3b2b: done\n", nph);
        return 1;
    }
    struct alloc_shared s;
    memset(&s, 0, sizeof(s));
    s.magic = A_MAGIC;
    s.orig_setflip = cur;
    s.fn_create = create;
    s.fn_usleep = usleep_fn;
    s.fn_mmap = mmap_fn;
    s.thread_entry_addr = cave + THREAD_ENTRY_OFF;
    s.alloc_size = total_size;
    s.entry_offset = entry_offset;
    s.run = 1;
    s.fn_open = open_fn;
    s.fn_write = write_fn;
    s.fn_close = close_fn;
    {
        const char *p = MARKER_PATH;
        size_t i = 0;
        for (; p[i] && i < sizeof(s.path) - 1; i++)
            s.path[i] = p[i];
        s.path[i] = 0;
    }
    {
        const char *m = MARKER_MSG;
        size_t i = 0;
        for (; m[i] && i < sizeof(s.msg) - 1; i++)
            s.msg[i] = m[i];
        s.msg[i] = 0;
        s.msg_len = i;
    }
    if (wr(pid, data, &s, sizeof(s), "shared struct") != 0 ||
        wr(pid, cave, blob, threadblob_blob_len, "threadblob") != 0) {
        out("ABORT: install writes failed\nm3b2b: done\n");
        return 1;
    }
    if (set_got(pid, got, cave, "GOT -> one-shot hook") != 0) {
        out("ABORT: GOT swap failed\nm3b2b: done\n");
        return 1;
    }

    /* ---- wait for the thread to mmap the region ---- */
    out("thread entry at %#lx; waiting for its mmap...\n", (unsigned long)(cave + THREAD_ENTRY_OFF));
    int waited = 0;
    for (; waited < 100; waited++) {
        sleep_ms(100);
        rd(pid, data, &s, sizeof(s));
        if (s.alloc_done)
            break;
        if (proc_stopped(pid) < 0) {
            out("game gone\nm3b2b: done\n");
            return 1;
        }
    }
    rd(pid, data, &s, sizeof(s));
    out("after %d ms: created %lu rc %ld tid %#lx | alloc_done %lu alloc_base %#lx\n", waited * 100,
        (unsigned long)s.created, (long)s.create_rc, (unsigned long)s.tid, (unsigned long)s.alloc_done,
        (unsigned long)s.alloc_base);
    if (!s.alloc_done || !s.alloc_base) {
        out("thread did not allocate (mmap failed, or the thread did not run).\n");
        goto restore;
    }
    const uintptr_t ldbase = (uintptr_t)s.alloc_base; /* maps to min_vaddr */

    /* ---- copy segments + zero bss ---- */
    {
        uint8_t *zero = NULL;
        size_t zero_len = 0;
        for (int i = 0; i < eh->e_phnum; i++) {
            if (ph[i].p_type != PT_LOAD)
                continue;
            const uintptr_t dst = ldbase + (ph[i].p_vaddr - min_vaddr);
            if (ph[i].p_filesz) {
                if (wr(pid, dst, testpie + ph[i].p_offset, ph[i].p_filesz, "segment") != 0) {
                    out("ABORT: segment copy failed\n");
                    goto restore;
                }
            }
            const size_t bss = (size_t)(ph[i].p_memsz - ph[i].p_filesz);
            if (bss > 0) {
                if (!zero || zero_len < bss) {
                    free(zero);
                    zero_len = bss;
                    zero = calloc(1, zero_len);
                }
                if (wr(pid, dst + ph[i].p_filesz, zero, bss, "bss") != 0) {
                    out("ABORT: bss zeroing failed\n");
                    free(zero);
                    goto restore;
                }
            }
        }
        free(zero);
    }

    /* ---- apply R_X86_64_RELATIVE relocations ---- */
    {
        const Elf64_Rela *rel = (const Elf64_Rela *)(testpie + rela->sh_offset);
        int applied = 0;
        for (int i = 0; i < nrela; i++) {
            if (ELF64_R_TYPE(rel[i].r_info) != R_X86_64_RELATIVE)
                continue;
            const uint64_t value = ldbase + (uint64_t)rel[i].r_addend - min_vaddr;
            const uintptr_t dst = ldbase + (rel[i].r_offset - min_vaddr);
            if (wr(pid, dst, &value, 8, "reloc") != 0) {
                out("ABORT: relocation write failed\n");
                goto restore;
            }
            applied++;
        }
        out("applied %d R_X86_64_RELATIVE relocations\n", applied);
    }

    /* ---- lift the whole region to R+X ---- */
    {
        const int mp = kernel_mprotect(pid, (intptr_t)ldbase, total_size, PROT_READ | PROT_EXEC);
        out("kernel_mprotect(%#lx, %#lx, R+X) -> %d\n", (unsigned long)ldbase, (unsigned long)total_size, mp);
        if (mp != 0) {
            out("ABORT: could not make the region executable\n");
            goto restore;
        }
    }

    /* ---- run it ---- */
    {
        const uint64_t one = 1;
        wr(pid, data + __builtin_offsetof(struct alloc_shared, blob_ready), &one, 8, NULL);
    }
    waited = 0;
    for (; waited < 50; waited++) {
        sleep_ms(100);
        rd(pid, data, &s, sizeof(s));
        if (s.called)
            break;
        if (proc_stopped(pid) < 0) {
            out("game gone\nm3b2b: done\n");
            return 1;
        }
    }
    rd(pid, data, &s, sizeof(s));
    out("called %lu call_result %ld (42 = success)\n", (unsigned long)s.called, (long)s.call_result);

    {
        int fd = open(MARKER_PATH, O_RDONLY);
        if (fd >= 0) {
            char m[128];
            ssize_t n = read(fd, m, sizeof(m) - 1);
            close(fd);
            if (n > 0)
                m[n] = 0;
            out("marker file exists: \"%s\"\n", n > 0 ? m : "");
        } else {
            out("marker file not present (open errno %d)\n", errno);
        }
    }

    if (s.called && s.call_result == 42)
        out("SUCCESS: a real PIE (with relocations) loaded and ran inside the game. M3b-2b done.\n");
    else if (s.called)
        out("the entry ran but returned %ld (relocation likely wrong - note[0] was not 'M').\n", (long)s.call_result);
    else
        out("the entry never returned (likely a crash - relocation or segment mapping is wrong).\n");

restore:
    {
        const uint64_t zero = 0;
        wr(pid, data + __builtin_offsetof(struct alloc_shared, run), &zero, 8, NULL);
        sleep_ms(100);
        set_got(pid, got, cur, "GOT -> original");
    }
    out("restored (thread asked to stop)\nm3b2b: done\n");
    return 0;
}
