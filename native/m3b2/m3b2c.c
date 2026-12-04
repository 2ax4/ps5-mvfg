/* m3b2c.c - M3b-2c: load a real SCE module (with imports) into the game and resolve its imports (2026-11-27).
 *
 * Generalizes m3b2b to a real PS5 module shape: no section headers, so everything is found through PT_DYNAMIC.
 * Loads an embedded module (testmod_blob.h = the raw SCE ELF from build-testmod.sh: module_start entry + 3 imports
 * open/write/close):
 *   1. parse program headers: PT_LOAD segments (map them) + PT_DYNAMIC (DT_STRTAB/DT_SYMTAB/DT_RELA/DT_NEEDED/
 *      DT_SCE_NEEDED_MODULE);
 *   2. thread mmaps one region sized for the whole module;
 *   3. copy each PT_LOAD segment, zero bss;
 *   4. apply R_X86_64_RELATIVE relocations (write base + addend at base + offset);
 *   5. resolve imports: for each R_X86_64_GLOB_DAT / R_X86_64_JUMP_SLOT relocation, read the mangled symbol name
 *      "NID#LIBID#MODULEID", look up the module's soname (DT_NEEDED, ordered by module id), get its handle
 *      (kernel_dynlib_handle), resolve the NID (kernel_dynlib_resolve), and write the address into the GOT;
 *   6. mprotect each PT_LOAD segment per its flags (text RX, rodata R, data RW);
 *   7. call base + e_entry = module_start(s); it writes /data/ps5-fg/logs/ps5-mod-ran.txt through the resolved open/write/close.
 *
 * Success = the marker file appears (module_start ran and its imports resolved) + the call returned.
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
#include "testmod_blob.h"

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_SF_STUB 0x8f69210u
#define VA_SF_GOT 0xa3eb6c0u
#define VA_CAVE 0x8f6b000u
#define VA_CAVE_END 0x8f6c000u
#define VA_DATA 0xe7c7000u
#define VA_EBOOT_END 0xe7c8000u
#define THREAD_ENTRY_OFF 0x200u
#define MARKER_PATH "/data/ps5-fg/logs/ps5-mod-ran.txt"
#define RUN_ENTRY 1 /* 0 = dry run: load + relocate + resolve imports, but do NOT call module_start */

/* --- ELF64 (little-endian x86_64) --- */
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
    Elf64_Sxword d_tag;
    union {
        Elf64_Xword d_val;
        Elf64_Addr d_ptr;
    } d_un;
} Elf64_Dyn;

typedef struct {
    Elf64_Word st_name;
    unsigned char st_info;
    unsigned char st_other;
    Elf64_Half st_shndx;
    Elf64_Addr st_value;
    Elf64_Xword st_size;
} Elf64_Sym;

typedef struct {
    Elf64_Addr r_offset;
    Elf64_Xword r_info;
    Elf64_Sxword r_addend;
} Elf64_Rela;

#define EM_X86_64 62
#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PF_X 1
#define PF_W 2
#define PF_R 4

#define DT_NULL 0
#define DT_NEEDED 1
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_JMPREL 23
#define DT_SCE_NEEDED_MODULE 0x61000045

#define ELF64_R_TYPE(i) ((uint32_t)((i) & 0xffffffff))
#define ELF64_R_SYM(i) ((uint32_t)((i) >> 32))
#define R_X86_64_GLOB_DAT 6
#define R_X86_64_JUMP_SLOT 7
#define R_X86_64_RELATIVE 8

#define MAX_NEEDED 8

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
    klog_printf("m3b2c: %s", line);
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
            if (a)
                return (uintptr_t)a;
        }
    }
    return 0;
}

/* vaddr -> file offset within the embedded ELF, via the PT_LOAD segment that contains it */
static uint64_t v2off(const Elf64_Phdr *ph, int phnum, uint64_t vaddr) {
    for (int i = 0; i < phnum; i++)
        if (ph[i].p_type == PT_LOAD && vaddr >= ph[i].p_vaddr && vaddr < ph[i].p_vaddr + ph[i].p_filesz)
            return ph[i].p_offset + (vaddr - ph[i].p_vaddr);
    return UINT64_MAX;
}

/* decode_id: reverse of the tool's encode_id (base64 alphabet "A-Za-z0-9+-") */
static int decode_id(const char *s) {
    static const char *alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    int v = 0;
    for (; *s; s++) {
        const char *p = strchr(alpha, *s);
        if (!p)
            return -1;
        v = v * 64 + (int)(p - alpha);
    }
    return v;
}

int main(void) {
    (void)mkdir("/data/ps5-fg", 0777);
    (void)mkdir("/data/ps5-fg/logs", 0777); /* every log goes here */
    out("m3b2c: load a real SCE module (with imports) into the game and resolve its imports\n");
    raise_rights();
    const pid_t pid = find_game();
    if (pid <= 0) {
        out("the game not running\nm3b2c: done\n");
        return 1;
    }
    (void)unlink(MARKER_PATH);

    /* ---- parse the ELF header ---- */
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)testmod;
    if (testmod_len < sizeof(*eh) || eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' || eh->e_ident[2] != 'L' ||
        eh->e_ident[3] != 'F' || eh->e_ident[4] != 2 || eh->e_machine != EM_X86_64) {
        out("ABORT: embedded module is not a valid x86_64 ELF\nm3b2c: done\n");
        return 1;
    }
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(testmod + eh->e_phoff);

    /* ---- locate PT_DYNAMIC and collect LOAD segments ---- */
    const Elf64_Phdr *dynph = NULL;
    uint64_t min_vaddr = UINT64_MAX, max_vaddr = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_DYNAMIC)
            dynph = &ph[i];
        if (ph[i].p_type == PT_LOAD) {
            if (ph[i].p_vaddr < min_vaddr)
                min_vaddr = ph[i].p_vaddr;
            if (ph[i].p_vaddr + ph[i].p_memsz > max_vaddr)
                max_vaddr = ph[i].p_vaddr + ph[i].p_memsz;
            out("  PT_LOAD: off %#lx vaddr %#lx filesz %#lx memsz %#lx flg %#x\n", (unsigned long)ph[i].p_offset,
                (unsigned long)ph[i].p_vaddr, (unsigned long)ph[i].p_filesz, (unsigned long)ph[i].p_memsz, ph[i].p_flags);
        }
    }
    if (!dynph) {
        out("ABORT: no PT_DYNAMIC\nm3b2c: done\n");
        return 1;
    }
    const uint64_t total_size = align_up(max_vaddr - min_vaddr, 0x1000);
    const uint64_t entry_offset = eh->e_entry - min_vaddr;
    out("e_entry %#lx min_vaddr %#lx -> entry_offset %#lx, total_size %#lx\n", (unsigned long)eh->e_entry,
        (unsigned long)min_vaddr, (unsigned long)entry_offset, (unsigned long)total_size);

    /* ---- parse the dynamic table ---- */
    uint64_t strtab = 0, strsz = 0, symtab = 0, syment = 24, rela = 0, relasz = 0;
    uint32_t needed[MAX_NEEDED];
    int n_needed = 0;
    {
        const Elf64_Dyn *d = (const Elf64_Dyn *)(testmod + dynph->p_offset);
        const int nd = (int)(dynph->p_filesz / sizeof(Elf64_Dyn));
        for (int i = 0; i < nd; i++) {
            switch (d[i].d_tag) {
            case DT_NEEDED:
                if (n_needed < MAX_NEEDED)
                    needed[n_needed++] = (uint32_t)d[i].d_un.d_val;
                break;
            case DT_STRTAB: strtab = d[i].d_un.d_ptr; break;
            case DT_STRSZ: strsz = d[i].d_un.d_val; break;
            case DT_SYMTAB: symtab = d[i].d_un.d_ptr; break;
            case DT_SYMENT: syment = d[i].d_un.d_val; break;
            case DT_RELA: rela = d[i].d_un.d_ptr; break;
            case DT_RELASZ: relasz = d[i].d_un.d_val; break;
            case DT_NULL: goto dyn_done;
            }
        }
    }
dyn_done:
    out("  dynamic: strtab %#lx strsz %#lx symtab %#lx rela %#lx relasz %#lx, %d NEEDED modules\n",
        (unsigned long)strtab, (unsigned long)strsz, (unsigned long)symtab, (unsigned long)rela,
        (unsigned long)relasz, n_needed);
    if (!strtab || !symtab || !rela) {
        out("ABORT: dynamic table missing required entries\nm3b2c: done\n");
        return 1;
    }

    const uint64_t strtab_off = v2off(ph, eh->e_phnum, strtab);
    const uint64_t symtab_off = v2off(ph, eh->e_phnum, symtab);
    const uint64_t rela_off = v2off(ph, eh->e_phnum, rela);
    if (strtab_off == UINT64_MAX || symtab_off == UINT64_MAX || rela_off == UINT64_MAX) {
        out("ABORT: could not map dynamic addresses to file offsets\nm3b2c: done\n");
        return 1;
    }
    out("  strtab at file %#lx, symtab at file %#lx, rela at file %#lx\n", (unsigned long)strtab_off,
        (unsigned long)symtab_off, (unsigned long)rela_off);

    /* ---- resolve the SetFlip GOT + symbols ---- */
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    uint8_t stub[6];
    int32_t disp = 0;
    if (!base || rd(pid, base + VA_SF_STUB, stub, 6) != 0 || stub[0] != 0xff || stub[1] != 0x25) {
        out("ABORT: SetFlip stub not found\nm3b2c: done\n");
        return 1;
    }
    memcpy(&disp, stub + 2, 4);
    const uintptr_t got = base + VA_SF_STUB + 6 + (intptr_t)disp;
    if (got != base + VA_SF_GOT) {
        out("ABORT: SetFlip GOT mismatch\nm3b2c: done\n");
        return 1;
    }
    const uintptr_t cave = base + VA_CAVE, data = base + VA_DATA;
    uint64_t cur = 0;
    rd(pid, got, &cur, 8);
    if (cur == cave || !cur || (cur >= base && cur < base + VA_EBOOT_END)) {
        out("ABORT: SetFlip GOT in an unexpected state (%#lx)\nm3b2c: done\n", (unsigned long)cur);
        return 1;
    }
    const char *const kl[] = {"libkernel.sprx", "libkernel_sys.sprx", "libkernel_web.sprx"};
    const char *const lc[] = {"libc.sprx", "libSceLibcInternal.sprx", "libkernel.sprx", "libkernel_sys.sprx",
                              "libkernel_web.sprx"};
    const uintptr_t create = lib_sym(pid, kl, 3, "scePthreadCreate");
    const uintptr_t usleep_fn = lib_sym(pid, kl, 3, "sceKernelUsleep");
    const uintptr_t mmap_fn = lib_sym(pid, lc, 5, "mmap");
    if (!create || !mmap_fn) {
        out("ABORT: required symbols not resolved (scePthreadCreate %#lx, mmap %#lx)\nm3b2c: done\n",
            (unsigned long)create, (unsigned long)mmap_fn);
        return 1;
    }

    /* ---- install the hook + shared struct ---- */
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
        out("ABORT: placeholder x%d (need 1)\nm3b2c: done\n", nph);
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
    /* the module writes its own marker; open/write/close fn pointers are not used by module_start */
    s.fn_open = 0;
    s.fn_write = 0;
    s.fn_close = 0;
    if (wr(pid, data, &s, sizeof(s), "shared struct") != 0 ||
        wr(pid, cave, blob, threadblob_blob_len, "threadblob") != 0) {
        out("ABORT: install writes failed\nm3b2c: done\n");
        return 1;
    }
    if (set_got(pid, got, cave, "GOT -> one-shot hook") != 0) {
        out("ABORT: GOT swap failed\nm3b2c: done\n");
        return 1;
    }

    /* ---- wait for the thread to mmap ---- */
    out("thread entry at %#lx; waiting for its mmap...\n", (unsigned long)(cave + THREAD_ENTRY_OFF));
    int waited = 0;
    for (; waited < 100; waited++) {
        sleep_ms(100);
        rd(pid, data, &s, sizeof(s));
        if (s.alloc_done)
            break;
        if (proc_stopped(pid) < 0) {
            out("game gone\nm3b2c: done\n");
            return 1;
        }
    }
    rd(pid, data, &s, sizeof(s));
    out("after %d ms: created %lu rc %ld tid %#lx | alloc_done %lu alloc_base %#lx\n", waited * 100,
        (unsigned long)s.created, (long)s.create_rc, (unsigned long)s.tid, (unsigned long)s.alloc_done,
        (unsigned long)s.alloc_base);
    if (!s.alloc_done || !s.alloc_base) {
        out("thread did not allocate.\n");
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
            if (ph[i].p_filesz &&
                wr(pid, dst, testmod + ph[i].p_offset, ph[i].p_filesz, "segment") != 0) {
                out("ABORT: segment copy failed\n");
                goto restore;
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

    /* ---- apply relocations (RELATIVE + GLOB_DAT/JUMP_SLOT imports) ---- */
    {
        const int nrela = (int)(relasz / sizeof(Elf64_Rela));
        int rel_applied = 0, imp_applied = 0, imp_failed = 0;
        for (int i = 0; i < nrela; i++) {
            Elf64_Rela r;
            memcpy(&r, testmod + rela_off + (uint64_t)i * sizeof(Elf64_Rela), sizeof(r));
            const uint32_t type = ELF64_R_TYPE(r.r_info);
            const uintptr_t dst = ldbase + (r.r_offset - min_vaddr);
            if (type == R_X86_64_RELATIVE) {
                const uint64_t value = ldbase + (uint64_t)r.r_addend - min_vaddr;
                if (wr(pid, dst, &value, 8, NULL) != 0)
                    out("  reloc RELATIVE @%#lx FAILED\n", (unsigned long)r.r_offset);
                else
                    rel_applied++;
            } else if (type == R_X86_64_GLOB_DAT || type == R_X86_64_JUMP_SLOT) {
                const uint32_t symidx = ELF64_R_SYM(r.r_info);
                Elf64_Sym sym;
                memcpy(&sym, testmod + symtab_off + (uint64_t)symidx * syment, sizeof(sym));
                const char *mangled = (sym.st_name < strsz) ? (const char *)(testmod + strtab_off + sym.st_name) : "";
                /* mangled = NID#LIBID#MODULEID */
                const char *h1 = strchr(mangled, '#');
                const char *h2 = h1 ? strchr(h1 + 1, '#') : NULL;
                if (!h1 || !h2) {
                    out("  import sym[%u] bad name '%s'\n", symidx, mangled);
                    imp_failed++;
                    continue;
                }
                const int module_id = decode_id(h2 + 1);
                if (module_id < 1 || module_id > n_needed) {
                    out("  import sym[%u] module_id %d out of range\n", symidx, module_id);
                    imp_failed++;
                    continue;
                }
                /* soname for module_id: the module_id-th DT_NEEDED (1-based) */
                char soname[64];
                {
                    const char *nm = (needed[module_id - 1] < strsz)
                                         ? (const char *)(testmod + strtab_off + needed[module_id - 1])
                                         : "";
                    size_t k = 0;
                    for (; nm[k] && k < sizeof(soname) - 1; k++)
                        soname[k] = nm[k];
                    soname[k] = 0;
                    /* the module records ".prx"; kernel_dynlib_handle wants ".sprx" */
                    const size_t sl = strlen(soname);
                    /* ".sprx" is one byte longer than ".prx": only rename when it still fits
                     * (sl == 63 would write the NUL one byte past soname[64]) */
                    if (sl >= 4 && sl + 1 < sizeof(soname) && strcmp(soname + sl - 4, ".prx") == 0)
                        strcpy(soname + sl - 4, ".sprx");
                }
                char nid[32];
                {
                    size_t nlen = (size_t)(h1 - mangled);
                    if (nlen >= sizeof(nid))
                        nlen = sizeof(nid) - 1;
                    memcpy(nid, mangled, nlen);
                    nid[nlen] = 0;
                }
                uint32_t h = 0;
                intptr_t addr = 0;
                if (kernel_dynlib_handle(pid, soname, &h) == 0 && h != 0)
                    addr = kernel_dynlib_resolve(pid, h, nid);
                if (addr) {
                    const uint64_t value = (uint64_t)addr; /* GLOB_DAT/JUMP_SLOT addend is 0 for these imports */
                    if (wr(pid, dst, &value, 8, NULL) == 0) {
                        imp_applied++;
                        out("  import sym[%u] %s (mod %s) -> %#lx\n", symidx, nid, soname, (unsigned long)addr);
                    } else {
                        imp_failed++;
                    }
                } else {
                    out("  import sym[%u] %s (mod %s) NOT RESOLVED\n", symidx, nid, soname);
                    imp_failed++;
                }
            }
        }
        out("relocations: %d RELATIVE, %d imports resolved, %d failed\n", rel_applied, imp_applied, imp_failed);
        if (imp_failed > 0) {
            out("ABORT: some imports failed to resolve\n");
            goto restore;
        }
    }

    /* ---- permissions: whole-region RWX (data writable AND executable, for the driver's globals) ---- */
    {
        const int mp = kernel_mprotect(pid, (intptr_t)ldbase, total_size, PROT_READ | PROT_WRITE | PROT_EXEC);
        out("  mprotect whole region %#lx..%#lx RWX -> %d\n", (unsigned long)ldbase,
            (unsigned long)(ldbase + total_size), mp);
        if (mp != 0)
            out("  WARNING: whole-region mprotect failed\n");
    }

#if RUN_ENTRY
    /* ---- run module_start ---- */
    {
        uint64_t g0 = 0, g1 = 0, g2 = 0, e0 = 0;
        rd(pid, ldbase + 0x8000, &g0, 8);
        rd(pid, ldbase + 0x8008, &g1, 8);
        rd(pid, ldbase + 0x8010, &g2, 8);
        rd(pid, ldbase + 0x10, &e0, 8);
        out("  pre-call: GOT open=%#lx write=%#lx close=%#lx | entry[0x10]=%#lx\n", (unsigned long)g0,
            (unsigned long)g1, (unsigned long)g2, (unsigned long)e0);
    }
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
            out("game gone\n");
            {
                int fd = open(MARKER_PATH, O_RDONLY);
                if (fd >= 0) {
                    out("  marker WAS written before the crash -> module_start ran open/write/close and crashed after\n");
                    close(fd);
                } else {
                    out("  marker NOT present -> module_start crashed before/during its open call\n");
                }
            }
            return 1;
        }
    }
    rd(pid, data, &s, sizeof(s));
    out("called %lu call_result %ld (module_start returns 0)\n", (unsigned long)s.called, (long)s.call_result);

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

    if (s.called && s.call_result == 0) {
        int fd = open(MARKER_PATH, O_RDONLY);
        if (fd >= 0) {
            close(fd);
            out("SUCCESS: a real SCE module (with resolved imports) loaded and ran inside the game. M3b-2c done.\n");
        } else {
            out("module_start returned but the marker was not written (an import may have been mis-resolved).\n");
        }
    } else if (s.called) {
        out("module_start returned %ld (expected 0).\n", (long)s.call_result);
    } else {
        out("module_start never returned (crash - import resolution or mapping is wrong).\n");
    }
#else
    {
        uint64_t g0 = 0, g1 = 0, g2 = 0, e0 = 0;
        rd(pid, ldbase + 0x8000, &g0, 8);
        rd(pid, ldbase + 0x8008, &g1, 8);
        rd(pid, ldbase + 0x8010, &g2, 8);
        rd(pid, ldbase + 0x10, &e0, 8);
        out("  DRY RUN: GOT open=%#lx write=%#lx close=%#lx | entry[0x10]=%#lx\n", (unsigned long)g0,
            (unsigned long)g1, (unsigned long)g2, (unsigned long)e0);
    }
    out("dry run: module mapped, relocations applied, imports resolved; module_start NOT called.\n");
#endif

restore:
    {
        const uint64_t zero = 0;
        wr(pid, data + __builtin_offsetof(struct alloc_shared, run), &zero, 8, NULL);
        sleep_ms(100);
        set_got(pid, got, cur, "GOT -> original");
    }
    out("restored (thread asked to stop)\nm3b2c: done\n");
    return 0;
}
