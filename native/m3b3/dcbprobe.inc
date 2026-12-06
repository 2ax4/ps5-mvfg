/* dcbprobe.inc - a one-shot dump of what the game submits to the GPU for one frame, for the UI-free capture (phase 0,
 * 2026-12-01, AI-assisted). Off unless /data/ps5-fg/switches/dcbdump appears; it is removed when the dump is armed, so one switch
 * = one dump (re-armable; the files are overwritten).
 *
 * Question: does the game draw its UI (Scaleform) straight into the display buffer after the scene (a UI-free copy
 * before the first UI draw is possible), or into its own target composited by one pass - and where in the frame?
 * Probe 1 (dump at the flip) showed the flip's command buffer is a separate 86-word present step on another thread:
 * the frame is recorded on the render thread (the upscaler's). Probe 2 found the game does not submit it through
 * sceAgcDriverSubmitDcb (its GOT slot was still unresolved in gameplay), so probe 3 reads the render thread's own
 * command buffer segment by segment (the out-of-space callback - see "probe 3" below). The SubmitDcb part stays: it
 * installs only if the slot matches, and logs either way. So:
 *  - the game's SubmitDcb GOT slot points at dcbp_submit_hook, installed in the same RELRO lift as the flip hook
 *    (lsfg_test.cpp: a second lift at runtime faulted, run 191246); it only forwards while the probe is not capturing;
 *  - at the upscaler's apply (mvview's hook) after arming: the render thread's context ([fs:0 - 0x28], command buffer
 *    at +0x12610, as PR #43) and its write pointer before / after the upscaler; capture starts;
 *  - every SubmitDcb until the next flip: the submitted words (kind 1, index = submission number), then what their
 *    table loads point at (kind 2) and what their INDIRECT_BUFFER packets call or chain to (kind 3, followed up to
 *    DCBP_DEPTH deep - a command buffer that runs out of space chains to its next segment), each only after
 *    sceKernelQueryMemoryProtection says the range is mapped and CPU-readable, each size-capped; the flip's own buffer
 *    (kind 4) ends the capture;
 *  - the worker writes /data/ps5-fg/logs/ps5-dcb.bin (the hang dump's sections: u32 kind, u32 index, u64 address, u64 bytes, then
 *    the bytes) and /data/ps5-fg/logs/ps5-dcb.txt; native/tools/dcb_probe_decode.py decodes them on a PC.
 * One visible hitch while capturing (copies on the render thread) and at the file write on the worker. */

extern "C" int sceKernelQueryMemoryProtection(void *addr, void **start, void **end, uint32_t *prot)
    __attribute__((weak));

#define DCBP_FLAG "/data/ps5-fg/switches/dcbdump"
#define DCBP_CAP_MAX (24u << 20)       /* the whole dump (bytes; 12 / 8 MiB if that much is not available) */
#define DCBP_SUBMIT_MAX (8u << 20)     /* one submitted buffer */
#define DCBP_TABLE_MAX (16u << 10)     /* one register table */
#define DCBP_TABLES_BUDGET (8u << 20)  /* all tables: the rest stays for command words (the frame's tail is the UI) */
#define DCBP_CALL_MAX (4u << 20)       /* one called / chained buffer */
#define DCBP_SEEN_SLOTS 16384u         /* distinct tables / calls remembered (open-addressing hash set) */
#define DCBP_DEPTH 64                  /* calls / chains followed */
#define DCBP_MAX_SUBMITS 256u          /* submissions captured */
#define DCBP_MAX_FLIPS 6u              /* flips seen while capturing before it stops anyway */

struct dcbp_head
{
    uint32_t *bottom, *top, *up, *down; /* as loop_label_inline.inc's agc_cb_head */
};
struct dcbp_rec
{
    uint32_t kind, index;
    uint64_t address, bytes;
};
/* sceAgcDriverSubmitDcb's argument (ps5vk_private.h, struct ps5vk_agc_submit_description) */
struct dcbp_submit_desc
{
    uint32_t *words;
    uint32_t word_count;
    uint8_t flag;
};

static uint8_t *g_dcbp_buf = nullptr;
static size_t g_dcbp_len = 0;
static volatile int g_dcbp_state = 0; /* 0 idle, 1 armed, 2 capturing (apply seen), 3 captured (to write) */
static volatile int g_dcbp_lock = 0;  /* submissions may come from several threads */
static char g_dcbp_txt[8192];
static size_t g_dcbp_txt_len = 0;
static size_t g_dcbp_cap = 0; /* what was allocated */
static uint64_t g_dcbp_seen[DCBP_SEEN_SLOTS];
static uint64_t g_dcbp_table_bytes = 0;
static uint32_t g_dcbp_applies = 0, g_dcbp_flips = 0; /* while capturing: the end is the first flip after the next apply */
/* the search for the game's UI layer (mvfg.inc, 2026-12-03): the same capture, armed by the worker when the UI masks'
 * self-check never agrees - no files then; the copied descriptor tables are searched for the UI layer's T# and the
 * bases found are left for mvfg_poll (g_dcbp_ui_ready) */
static bool g_dcbp_auto = false;
static volatile int g_dcbp_ui_ready = 0;
static uint64_t g_dcbp_ui_base[4] = {};
static uint32_t g_dcbp_ui_uses[4] = {};
static int g_dcbp_ui_n = 0;
static uint32_t g_dcbp_flips_after_next = 0;           /* probe 6: the end is the second flip after the next apply */
/* the mappings already asked about (sceKernelQueryMemoryProtection is a syscall; the frame's tables share a few) */
struct dcbp_map
{
    uint64_t start, end;
    uint32_t prot;
};
static dcbp_map g_dcbp_maps[16];
static uint32_t g_dcbp_nmaps = 0, g_dcbp_queries = 0;
static uint32_t g_dcbp_tables = 0, g_dcbp_tables_skipped = 0, g_dcbp_calls = 0, g_dcbp_calls_skipped = 0;
static uint32_t g_dcbp_submits = 0, g_dcbp_submits_skipped = 0;
static uint32_t g_dcbp_chains = 0; /* CHAIN packets seen and not followed */
static bool g_dcbp_truncated = false;
static uint64_t g_dcbp_t0 = 0, g_dcbp_copy_ns = 0;
/* the render thread at the upscaler's apply */
static uint64_t g_dcbp_apply_fs = 0, g_dcbp_apply_ctx = 0, g_dcbp_apply_cb = 0, g_dcbp_apply_bottom = 0,
                g_dcbp_apply_up0 = 0, g_dcbp_apply_up1 = 0;
/* the game's sceAgcDriverSubmitDcb: g_orig_submitdcb (lsfg_test.cpp, 0 = the hook is not installed) */
static uint64_t g_dcbp_submit_calls = 0;

static void dcbp_txt(const char *fmt, ...)
{
    if (g_dcbp_txt_len >= sizeof(g_dcbp_txt) - 1)
        return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(g_dcbp_txt + g_dcbp_txt_len, sizeof(g_dcbp_txt) - g_dcbp_txt_len, fmt, ap);
    va_end(ap);
    if (n > 0)
        g_dcbp_txt_len += (size_t)n < sizeof(g_dcbp_txt) - g_dcbp_txt_len ? (size_t)n : sizeof(g_dcbp_txt) - g_dcbp_txt_len - 1;
}

/* [p, p + n) mapped and CPU-readable (one mapping) - the only gate before reading the game's memory here */
static bool dcbp_readable(uint64_t p, uint64_t n)
{
    if (!sceKernelQueryMemoryProtection || p < 0x10000ull || p >= 0x0000800000000000ull || n == 0 || n > DCBP_CAP_MAX)
        return false;
    for (uint32_t i = 0; i < g_dcbp_nmaps; i++)
        if (g_dcbp_maps[i].start <= p && p < g_dcbp_maps[i].end)
            return (g_dcbp_maps[i].prot & 1u) != 0 && p + n <= g_dcbp_maps[i].end;
    void *start = nullptr, *end = nullptr;
    uint32_t prot = 0;
    g_dcbp_queries++;
    if (sceKernelQueryMemoryProtection((void *)(uintptr_t)p, &start, &end, &prot) != 0)
        return false;
    const dcbp_map m = {(uint64_t)(uintptr_t)start, (uint64_t)(uintptr_t)end, prot};
    if (m.start <= p && p < m.end)
        g_dcbp_maps[g_dcbp_nmaps < 16 ? g_dcbp_nmaps++ : (g_dcbp_queries & 15u)] = m;
    return (prot & 1u) != 0 && m.start <= p && p + n <= m.end;
}

static uint64_t dcbp_fs(void)
{
    uint64_t f;
    __asm__ volatile("mov %%fs:0, %0" : "=r"(f));
    return f;
}

/* seen before? (and remember it) - an open-addressing set; when full, everything counts as seen (no more copies) */
static bool dcbp_seen(uint64_t a)
{
    uint64_t h = (a >> 2) * 0x9E3779B97F4A7C15ull;
    for (uint32_t probe = 0; probe < DCBP_SEEN_SLOTS; probe++)
    {
        uint64_t *const s = &g_dcbp_seen[(h >> 50) & (DCBP_SEEN_SLOTS - 1u)];
        if (*s == a)
            return true;
        if (*s == 0)
        {
            *s = a;
            return false;
        }
        h += 0x9E3779B97F4A7C15ull;
    }
    return true;
}

static bool dcbp_append(uint32_t kind, uint32_t index, uint64_t address, const void *src, uint64_t bytes)
{
    if (g_dcbp_len + sizeof(dcbp_rec) + bytes > g_dcbp_cap)
    {
        g_dcbp_truncated = true;
        return false;
    }
    const dcbp_rec r = {kind, index, address, bytes};
    memcpy(g_dcbp_buf + g_dcbp_len, &r, sizeof(r));
    memcpy(g_dcbp_buf + g_dcbp_len + sizeof(r), src, (size_t)bytes);
    g_dcbp_len += sizeof(r) + (size_t)bytes;
    return true;
}

/* the packets of one copied buffer (our copy): copy what its table loads point at, and follow its calls / chains.
 * Packet split as ps5vk_queue.c's hang note: type 2 one word, others COUNT + 2 words, type 3 opcode in bits 8..15.
 * Register-table loads 0x9f / 0x63 / 0x64 (the driver's sceAgcDcbSet{Cx,Sh}RegistersIndirect): address in words 1-2
 * (low 2 bits flags), count in word 4 (dwords or 8-byte records - the larger reading is copied when mapped).
 * INDIRECT_BUFFER 0x3f / 0x33: address in words 1-2, dword count in word 3's low 20 bits. A wrong guess only gives an
 * address that fails dcbp_readable. */
static void dcbp_follow(const uint32_t *w, uint64_t n, int depth, bool skip_chains)
{
    uint64_t i = 0;
    while (i < n)
    {
        const uint32_t h = w[i];
        const uint32_t type = h >> 30;
        const uint64_t size = (type == 2 || h == 0xffff1000u) ? 1 : ((h >> 16) & 0x3fffu) + 2u; /* 0xffff1000: a one-word NOP */
        if (type == 1 || size > n - i)
            break;
        if (type == 3)
        {
            const uint32_t op = (h >> 8) & 0xffu;
            const uint32_t *b = w + i + 1;
            if ((op == 0x9f || op == 0x63 || op == 0x64) && size >= 5)
            {
                const uint64_t a = ((uint64_t)b[1] << 32 | (b[0] & ~3u));
                uint64_t bytes = (uint64_t)b[3] * 8u;
                if (bytes > DCBP_TABLE_MAX)
                    bytes = DCBP_TABLE_MAX;
                if (bytes && !dcbp_readable(a, bytes))
                    bytes = (uint64_t)b[3] * 4u;
                if (bytes && bytes <= DCBP_TABLE_MAX && g_dcbp_table_bytes + bytes <= DCBP_TABLES_BUDGET &&
                    !dcbp_seen(a) && dcbp_readable(a, bytes) && dcbp_append(2, op, a, (const void *)(uintptr_t)a, bytes))
                {
                    g_dcbp_tables++;
                    g_dcbp_table_bytes += bytes;
                }
                else
                    g_dcbp_tables_skipped++;
            }
            else if ((op == 0x3f || op == 0x33) && size >= 4 && skip_chains && (b[2] & (1u << 20)))
                g_dcbp_chains++; /* a CHAIN to the next segment: not followed (its words may be the next segment's
                                    leftovers when this is a segment copied as it fills; segments come in order) */
            else if ((op == 0x3f || op == 0x33) && size >= 4 && depth < DCBP_DEPTH)
            {
                const uint64_t a = ((uint64_t)(b[1] & 0xffffu) << 32 | (b[0] & ~3u));
                const uint64_t bytes = (uint64_t)(b[2] & 0xfffffu) * 4u;
                if (bytes && bytes <= DCBP_CALL_MAX && !dcbp_seen(a) && dcbp_readable(a, bytes) &&
                    dcbp_append(3, op, a, (const void *)(uintptr_t)a, bytes))
                {
                    g_dcbp_calls++;
                    dcbp_follow((const uint32_t *)(g_dcbp_buf + g_dcbp_len - bytes), bytes / 4u, depth + 1, skip_chains);
                }
                else
                    g_dcbp_calls_skipped++;
            }
        }
        i += size;
    }
}

/* ---- probe 6: walk a frame's chain from its kick, once it is linked ----
 * Probe 5: the game submits one ~20-word kick per frame (from the flip thread, after a flip: the next frame's) whose
 * tail is a CHAIN into the frame's first job buffer; job buffers, 50 / 74-word barrier buffers and 14-word glue buffers
 * (a label write, then a CHAIN on) form a linked list that the game extends WHILE the GPU runs - at submit time the first
 * glue chained to address 0. So the kicks are kept, and at the end of the capture (two flips after the next apply, when
 * that frame is linked) each is walked: every link copied in order (kind 7, index = link number; their non-chain calls
 * and tables as before), following the last CHAIN of each link until a 0 / unreadable / already-seen target. */
#define DCBP_MAX_LINKS 4096u
static uint64_t g_dcbp_kicks[8][2];
static uint32_t g_dcbp_nkicks = 0, g_dcbp_links = 0;
/* probe 8: where each link record sits in the dump (this kick's), to rescan the frame's first / last links */
static uint32_t g_dcbp_link_off[DCBP_MAX_LINKS];
static uint32_t g_dcbp_link_n = 0;
/* probe 8: the pixel shader's user data (SH 0xc .. 0x2b, SPI_SHADER_USER_DATA_PS_*) holds pointers to its descriptor
 * tables; 256 bytes at each pointer into the game's transient memory are copied (kind 8), so the decoder can read the
 * T# descriptors of the composite and UI draws: which textures they sample. Budgeted, deduplicated, readable-checked. */
#define DCBP_UD_BUDGET (4u << 20)
/* probe 9 (2026-12-03, the GAME TAA L3+R3 garbage): a manual dump (the switch) copies the tables of EVERY link, and
 * the compute shaders' too (COMPUTE_USER_DATA_0..15 = SH 0x240..0x24f), so native/tools/dcb_sizes.py can compare
 * each image's size and tiling as written (colour / depth targets) with how later passes read it (T#). The automatic
 * UI-layer search keeps the first 16 / last 48 links, pixel shaders only. */
#define DCBP_UD_BUDGET_ALL (12u << 20)
#define DCBP_CS_UD0 0x240u
#define DCBP_CS_UD_N 16u
static bool g_dcbp_ud_all = false; /* set for the walk: every link, compute user data too */
/* probe 10 (2026-12-04, the same garbage): the frame's passes read the effect's inputs through tables a table points
 * at, and through buffers (V#) such as the 3 MiB raw buffer in the global table - none of them copied by probe 9. A
 * manual dump with /data/ps5-fg/switches/dcbdump-deep as well (left in place: one dump per /data/ps5-fg/switches/dcbdump) takes only the
 * frame's last DCBP_DEEP_LINKS links' tables (the post chain and the effect), follows the plain pointers inside each
 * copy two levels deep (256 bytes each, kind 8 with index = the depth), and copies each buffer a V# in them describes,
 * whole (kind 9, index = its stride; 16 bytes .. DCBP_VBUF_MAX, budgeted, deduplicated, readable-checked). */
#define DCBP_DEEP_FLAG "/data/ps5-fg/switches/dcbdump-deep"
#define DCBP_DEEP_LINKS 64u
#define DCBP_DEEP_DEPTH 2
#define DCBP_VBUF_MAX (4u << 20)
#define DCBP_VBUF_BUDGET (5u << 20)
static bool g_dcbp_deep = false;
static uint64_t g_dcbp_vbuf_bytes = 0;
static uint32_t g_dcbp_vbufs = 0, g_dcbp_vbufs_skipped = 0, g_dcbp_nested = 0;
/* probe 11 (2026-12-04, the same garbage): the effect's tonemap reads its picture through no descriptor the copied
 * tables show, so a deep dump also copies the shader code of each pass in those links (kind 10, index 0 = pixel shader
 * from SPI_SHADER_PGM_LO/HI_PS = SH 0x8/0x9, 1 = compute from COMPUTE_PGM_LO/HI = SH 0x20c/0x20d; DCBP_PGM_BYTES, or
 * less when the mapping ends sooner) for a disassembler on the PC - in a pass of their own before the tables, so the
 * buffers cannot crowd them out of the dump. With /data/ps5-fg/switches/dcbdump-noheap as well (left in place too), V# buffers
 * over 1 MiB other than raw ones (stride 1) - the game's 4 MiB descriptor heap and a 3 MiB stride-16 one, already in
 * earlier dumps - are not copied, so the global table's 3 MiB raw buffer fits the V# budget. */
#define DCBP_NOHEAP_FLAG "/data/ps5-fg/switches/dcbdump-noheap"
#define DCBP_PGM_BYTES (8u << 10)
#define DCBP_PGM_BUDGET (1u << 20)
static bool g_dcbp_noheap = false;
static bool g_dcbp_pgm_pass = false; /* the shader-code pass: registers only, no tables */
static uint64_t g_dcbp_pgm_bytes = 0;
static uint32_t g_dcbp_pgms = 0, g_dcbp_pgms_skipped = 0, g_dcbp_heap_skipped = 0;
static uint32_t g_dcbp_pgm_hi[2] = {}; /* the last PGM_HI seen (PS, compute): usually 0 */
static void dcbp_pgm(uint32_t lo, uint32_t cs)
{
    const uint64_t a = ((uint64_t)(g_dcbp_pgm_hi[cs] & 0xffu) << 32 | lo) << 8;
    if (!lo)
        return;
    if (g_dcbp_pgm_bytes + DCBP_PGM_BYTES > DCBP_PGM_BUDGET || dcbp_seen(a ^ 0x1000000000000000ull))
    {
        g_dcbp_pgms_skipped++;
        return;
    }
    for (uint64_t n = DCBP_PGM_BYTES; n >= 1024u; n >>= 1)
        if (dcbp_readable(a, n))
        {
            if (dcbp_append(10, cs, a, (const void *)(uintptr_t)a, n))
            {
                g_dcbp_pgms++;
                g_dcbp_pgm_bytes += n;
            }
            else
                g_dcbp_pgms_skipped++;
            return;
        }
    g_dcbp_pgms_skipped++;
}
#define DCBP_UD_BYTES 256u
#define DCBP_UD_BYTES_DEEP 2048u
static uint64_t g_dcbp_ud_bytes = 0;
static uint32_t g_dcbp_ud = 0, g_dcbp_ud_skipped = 0;
static void dcbp_ud_ptr_d(uint64_t p, int depth);
/* deep: a buffer a V# describes, whole */
static void dcbp_vbuf(uint64_t a, uint64_t bytes, uint32_t stride)
{
    if (g_dcbp_noheap && stride != 1u && bytes > (1u << 20))
    {
        g_dcbp_heap_skipped++;
        return;
    }
    /* noheap: 1 MiB of buffers, so the 2 KiB tables of the frame's last passes still fit the dump */
    if (g_dcbp_vbuf_bytes + bytes > (g_dcbp_noheap ? (1u << 20) : DCBP_VBUF_BUDGET) || dcbp_seen(a ^ 0x2000000000000000ull))
    {
        g_dcbp_vbufs_skipped++;
        return;
    }
    if (dcbp_readable(a, bytes) && dcbp_append(9, stride, a, (const void *)(uintptr_t)a, bytes))
    {
        g_dcbp_vbufs++;
        g_dcbp_vbuf_bytes += bytes;
    }
    else
        g_dcbp_vbufs_skipped++;
}
/* deep: the copy's V#s (16-byte aligned, word 3 TYPE 0 = buffer with a destination select) and plain pointers (the
 * upper word only the address's high bits) into the game's transient memory */
static void dcbp_deep_scan(const uint32_t *w, uint32_t nw, int depth)
{
    for (uint32_t j = 0; j + 1 < nw; j++)
    {
        const uint32_t lo = w[j], hi = w[j + 1];
        const uint64_t a = (uint64_t)(hi & 0xffffu) << 32 | lo;
        if ((j & 3u) == 0 && j + 3 < nw && (w[j + 3] >> 30) == 0 && (w[j + 3] & 0xfffu) != 0 &&
            a >= 0x1000000000ull && a < 0x10000000000ull)
        {
            const uint32_t stride = (hi >> 16) & 0x3fffu;
            const uint64_t ext = stride > 1 ? (uint64_t)stride * w[j + 2] : (uint64_t)w[j + 2];
            if (ext >= 16u && ext <= DCBP_VBUF_MAX)
                dcbp_vbuf(a, ext, stride);
        }
        if ((hi >> 16) == 0 && (lo & 0xfu) == 0 && depth < DCBP_DEEP_DEPTH)
            dcbp_ud_ptr_d(a, depth + 1);
    }
}
static void dcbp_ud_ptr_d(uint64_t p, int depth)
{
    if (p < 0x1000000000ull || p >= 0x1100000000ull || (p & 3u))
        return;
    /* probe 11: the effect's tonemap reads T#s up to +0x4a0 of its table - a deep dump copies the user data's own
     * tables (depth 0) DCBP_UD_BYTES_DEEP long, or 256 bytes when that much is not mapped */
    uint32_t n = (g_dcbp_deep && depth == 0) ? DCBP_UD_BYTES_DEEP : DCBP_UD_BYTES;
    if (g_dcbp_ud_bytes + n > (g_dcbp_ud_all ? DCBP_UD_BUDGET_ALL : DCBP_UD_BUDGET) ||
        dcbp_seen(p ^ 0x4000000000000000ull))
    {
        g_dcbp_ud_skipped++;
        return;
    }
    if (n != DCBP_UD_BYTES && !dcbp_readable(p, n))
        n = DCBP_UD_BYTES;
    const size_t at = g_dcbp_len;
    if (dcbp_readable(p, n) && dcbp_append(8, (uint32_t)depth, p, (const void *)(uintptr_t)p, n))
    {
        g_dcbp_ud++;
        g_dcbp_ud_bytes += n;
        if (depth)
            g_dcbp_nested++;
        if (g_dcbp_deep)
            dcbp_deep_scan((const uint32_t *)(g_dcbp_buf + at + sizeof(dcbp_rec)), n / 4u, depth);
    }
    else
        g_dcbp_ud_skipped++;
}
static void dcbp_ud_ptr(uint64_t p) { dcbp_ud_ptr_d(p, 0); }
/* one register set (inline SET_SH_REG values or a table's records): adjacent PS user-data pairs that form a pointer */
static void dcbp_ud_regs(const uint32_t *val, const uint8_t *have)
{
    for (uint32_t r = 0xc; r + 1 <= 0x2b; r++)
        if (have[r] && have[r + 1])
            dcbp_ud_ptr((uint64_t)(val[r + 1] & 0xffffu) << 32 | val[r]);
}
static void dcbp_ud_regs_cs(const uint32_t *val, const uint8_t *have)
{
    for (uint32_t r = 0; r + 1 < DCBP_CS_UD_N; r++)
        if (have[r] && have[r + 1])
            dcbp_ud_ptr((uint64_t)(val[r + 1] & 0xffffu) << 32 | val[r]);
}
static void dcbp_scan_userdata(const uint32_t *w, uint64_t n)
{
    uint64_t i = 0;
    while (i < n)
    {
        const uint32_t h = w[i];
        const uint32_t type = h >> 30;
        const uint64_t size = (type == 2 || h == 0xffff1000u) ? 1 : ((h >> 16) & 0x3fffu) + 2u;
        if (type == 1 || size > n - i)
            break;
        if (type == 3)
        {
            const uint32_t op = (h >> 8) & 0xffu;
            uint32_t val[0x2c] = {};
            uint8_t have[0x2c] = {};
            uint32_t cval[DCBP_CS_UD_N] = {};
            uint8_t chave[DCBP_CS_UD_N] = {};
            bool any = false, cany = false;
            uint32_t pgm_lo[2] = {}; /* probe 11: PGM_LO_PS / COMPUTE_PGM_LO set by this packet (0: not) */
            if (op == 0x76 && size >= 3)
            {
                const uint32_t reg = w[i + 1] & 0xffffu;
                for (uint64_t k = 0; k + 2 < size; k++)
                    if (g_dcbp_deep && (reg + k == 0x8u || reg + k == 0x20cu))
                        pgm_lo[reg + k == 0x20cu] = w[i + 2 + k];
                    else if (g_dcbp_deep && (reg + k == 0x9u || reg + k == 0x20du))
                        g_dcbp_pgm_hi[reg + k == 0x20du] = w[i + 2 + k];
                    else if (reg + k >= 0xc && reg + k < 0x2c)
                    {
                        val[reg + k] = w[i + 2 + k];
                        have[reg + k] = 1;
                        any = true;
                    }
                    else if (g_dcbp_ud_all && reg + k >= DCBP_CS_UD0 && reg + k < DCBP_CS_UD0 + DCBP_CS_UD_N)
                    {
                        cval[reg + k - DCBP_CS_UD0] = w[i + 2 + k];
                        chave[reg + k - DCBP_CS_UD0] = 1;
                        cany = true;
                    }
            }
            else if (op == 0x63 && size >= 5)
            {
                /* an SH table: its records live at the table's address (read live; tables are small) */
                const uint64_t a = ((uint64_t)w[i + 2] << 32 | (w[i + 1] & ~3u));
                uint64_t bytes = (uint64_t)w[i + 4] * 8u;
                if (bytes > DCBP_TABLE_MAX)
                    bytes = DCBP_TABLE_MAX;
                if (bytes && !dcbp_readable(a, bytes))
                    bytes = (uint64_t)w[i + 4] * 4u;
                if (bytes && bytes <= DCBP_TABLE_MAX && dcbp_readable(a, bytes))
                    for (uint64_t r = 0; r + 8 <= bytes; r += 8)
                    {
                        const uint16_t reg = *(const volatile uint16_t *)(uintptr_t)(a + r);
                        const uint32_t v = *(const volatile uint32_t *)(uintptr_t)(a + r + 4);
                        if (g_dcbp_deep && (reg == 0x8u || reg == 0x20cu))
                            pgm_lo[reg == 0x20cu] = v;
                        else if (g_dcbp_deep && (reg == 0x9u || reg == 0x20du))
                            g_dcbp_pgm_hi[reg == 0x20du] = v;
                        else if (reg >= 0xc && reg < 0x2c)
                        {
                            val[reg] = *(const volatile uint32_t *)(uintptr_t)(a + r + 4);
                            have[reg] = 1;
                            any = true;
                        }
                        else if (g_dcbp_ud_all && reg >= DCBP_CS_UD0 && reg < DCBP_CS_UD0 + DCBP_CS_UD_N)
                        {
                            cval[reg - DCBP_CS_UD0] = *(const volatile uint32_t *)(uintptr_t)(a + r + 4);
                            chave[reg - DCBP_CS_UD0] = 1;
                            cany = true;
                        }
                    }
            }
            if (any && !g_dcbp_pgm_pass)
                dcbp_ud_regs(val, have);
            if (cany && !g_dcbp_pgm_pass)
                dcbp_ud_regs_cs(cval, chave);
            for (uint32_t s = 0; s < 2 && g_dcbp_pgm_pass; s++)
                if (pgm_lo[s])
                    dcbp_pgm(pgm_lo[s], s);
        }
        i += size;
    }
}
static void dcbp_walk_chain(uint64_t a, uint64_t nwords, uint32_t kick)
{
    uint32_t link = 0;
    for (; link < DCBP_MAX_LINKS; link++)
    {
        const uint64_t bytes = nwords * 4u;
        if (!a || !nwords)
        {
            dcbp_txt("kick %u: link %u chains to %#llx x %llu - the end (unlinked)\n", kick, link, (unsigned long long)a,
                     (unsigned long long)nwords);
            break;
        }
        if (bytes > DCBP_CALL_MAX || !dcbp_readable(a, bytes))
        {
            dcbp_txt("kick %u: link %u at %#llx x %llu not readable / too big - the walk stops\n", kick, link,
                     (unsigned long long)a, (unsigned long long)nwords);
            break;
        }
        const size_t at = g_dcbp_len;
        if (!dcbp_append(7, kick << 16 | link, a, (const void *)(uintptr_t)a, bytes))
        {
            dcbp_txt("kick %u: link %u - the dump is full\n", kick, link);
            break;
        }
        g_dcbp_links++;
        if (g_dcbp_link_n < DCBP_MAX_LINKS)
            g_dcbp_link_off[g_dcbp_link_n++] = (uint32_t)at;
        const uint32_t *const w = (const uint32_t *)(g_dcbp_buf + at + sizeof(dcbp_rec));
        dcbp_follow(w, nwords, 0, true); /* its tables and non-chain calls; chains are the walk's */
        /* the link's last CHAIN is the next one */
        uint64_t next = 0, next_n = 0, i = 0;
        bool chained = false;
        while (i < nwords)
        {
            const uint32_t h = w[i];
            const uint32_t type = h >> 30;
            const uint64_t size = (type == 2 || h == 0xffff1000u) ? 1 : ((h >> 16) & 0x3fffu) + 2u; /* 0xffff1000: a one-word NOP */
            if (type == 1 || size > nwords - i)
                break;
            if (type == 3 && (((h >> 8) & 0xffu) == 0x3f || ((h >> 8) & 0xffu) == 0x33) && size >= 4 &&
                (w[i + 3] & (1u << 20)))
            {
                next = (uint64_t)(w[i + 2] & 0xffffu) << 32 | (w[i + 1] & ~3u);
                next_n = w[i + 3] & 0xfffffu;
                chained = true;
            }
            i += size;
        }
        if (!chained)
        {
            dcbp_txt("kick %u: link %u (%#llx x %llu) has no chain - the end\n", kick, link, (unsigned long long)a,
                     (unsigned long long)nwords);
            break;
        }
        if (next && dcbp_seen(next ^ 0x8000000000000000ull)) /* a loop (the chain set is separate from tables) */
        {
            dcbp_txt("kick %u: link %u chains back to %#llx - a loop, the walk stops\n", kick, link,
                     (unsigned long long)next);
            break;
        }
        a = next;
        nwords = next_n;
    }
    dcbp_txt("kick %u: %u links walked\n", kick, link + 1);
}

/* ---- probe 3: the render thread's own command buffer, segment by segment ----
 * The render context's command buffer (ctx + 0x12610: bottom, top, up, down, then the out-of-space callback at +0x20
 * and its user data at +0x28 - ps5vk_private.h struct ps5vk_agc_command_buffer) fills in segments; when one is full
 * AGC calls the callback for the next. Armed, the callback field is pointed at dcbp_seg_hook (a plain data write in the
 * game's heap, on the render thread that owns the struct): it copies the full segment (kind 5) and forwards. Restored
 * on the render thread at the first apply after the capture ends, only if the field still holds the wrapper; the
 * original pointer is never cleared (a copy of the struct may still call the wrapper). If the buffer never runs out of
 * space but moves per frame, frame N's region [bottom, top) is copied at the next apply (kind 6; only up to the highest
 * `up` seen is verified). */
static uint64_t g_dcbp_rcb = 0, g_dcbp_rcb_orig = 0;   /* the render command buffer and its game callback */
static uint64_t g_dcbp_rcb_bottom0 = 0, g_dcbp_rcb_top0 = 0, g_dcbp_rcb_maxup = 0;
static volatile bool g_dcbp_restore_pending = false;
static volatile int g_dcbp_restore_result = 0; /* 1 restored, 2 the field no longer held the wrapper (left alone) */
static uint32_t g_dcbp_segments = 0;
static bool g_dcbp_region_done = false;

static bool dcbp_writable(uint64_t p, uint64_t n)
{
    if (!dcbp_readable(p, n))
        return false;
    for (uint32_t i = 0; i < g_dcbp_nmaps; i++)
        if (g_dcbp_maps[i].start <= p && p < g_dcbp_maps[i].end)
            return (g_dcbp_maps[i].prot & 2u) != 0;
    return false;
}

static uint64_t dcbp_seg_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (a == g_dcbp_rcb && __atomic_load_n(&g_dcbp_state, __ATOMIC_ACQUIRE) == 2 && g_dcbp_buf)
    {
        while (__atomic_exchange_n(&g_dcbp_lock, 1, __ATOMIC_ACQUIRE))
            __asm__ volatile("pause");
        if (g_dcbp_state == 2)
        {
            const uint64_t c0 = tsc();
            const dcbp_head h = *(const dcbp_head *)(uintptr_t)a;
            const uint64_t bottom = (uint64_t)(uintptr_t)h.bottom, up = (uint64_t)(uintptr_t)h.up;
            if (bottom == g_dcbp_rcb_bottom0 && up > g_dcbp_rcb_maxup)
                g_dcbp_rcb_maxup = up;
            const uint64_t bytes = up > bottom ? up - bottom : 0;
            const size_t at = g_dcbp_len;
            const uint32_t k = g_dcbp_segments;
            bool ok = false;
            if (k < DCBP_MAX_SUBMITS && bytes && bytes <= DCBP_SUBMIT_MAX && dcbp_readable(bottom, bytes) &&
                dcbp_append(5, k, bottom, (const void *)(uintptr_t)bottom, bytes))
            {
                g_dcbp_segments++;
                ok = true;
                dcbp_follow((const uint32_t *)(g_dcbp_buf + at + sizeof(dcbp_rec)), bytes / 4u, 0, true);
            }
            dcbp_txt("segment %u: bottom %#llx up %#llx (%llu words), %llu words asked, %llu us after the apply%s\n", k,
                     (unsigned long long)bottom, (unsigned long long)up, (unsigned long long)(bytes / 4u),
                     (unsigned long long)(uint32_t)b, (unsigned long long)(TSC_NS(g_dcbp_t0, tsc()) / 1000ull),
                     ok ? "" : " (NOT captured)");
            g_dcbp_copy_ns += TSC_NS(c0, tsc());
        }
        __atomic_store_n(&g_dcbp_lock, 0, __ATOMIC_RELEASE);
    }
    typedef uint64_t (*fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    return ((fn6)g_dcbp_rcb_orig)(a, b, c, d, e, f);
}

/* the eboot's 84 AGC import slots (GOT 0xa3eb460 .. 0xa3eb6f8): which are resolved, i.e. which the game calls */
static void dcbp_log_agc_slots(void)
{
    char line[4096];
    size_t n = 0;
    int resolved = 0;
    for (uint64_t rva = 0xa3eb460ull; rva <= 0xa3eb6f8ull; rva += 8)
    {
        const uint64_t v = *(const volatile uint64_t *)(uintptr_t)(GAME_BASE + rva);
        if (!v)
            continue;
        resolved++;
        const int k = snprintf(line + n, sizeof(line) - n, " %llx=%llx", (unsigned long long)rva, (unsigned long long)v);
        if (k > 0 && (size_t)k < sizeof(line) - n)
            n += (size_t)k;
    }
    line[n < sizeof(line) ? n : sizeof(line) - 1] = 0;
    flog("/data/ps5-fg/logs/ps5-worker.txt", "dcbprobe: AGC import slots resolved: %d of 84:%s\n", resolved, line);
}

/* mvview's apply hook, on the render thread: where its command buffer stands around the upscaler; capture starts at
 * the first one after arming, and the next one (logged too) lets the capture end at the following flip */
static uint64_t g_dcbp_next_up0 = 0, g_dcbp_next_cb = 0;
static void dcbp_apply_before(void)
{
    /* the render thread owns the struct: the callback goes back here, only if the field still holds the wrapper */
    if (g_dcbp_restore_pending && g_dcbp_rcb)
    {
        volatile uint64_t *const field = (volatile uint64_t *)(uintptr_t)(g_dcbp_rcb + 0x20);
        if (*field == (uint64_t)(uintptr_t)&dcbp_seg_hook)
        {
            *field = g_dcbp_rcb_orig;
            g_dcbp_restore_result = 1;
        }
        else
            g_dcbp_restore_result = 2;
        g_dcbp_restore_pending = false;
    }
    if (g_dcbp_state == 2)
    {
        g_dcbp_next_cb = 0;
        const uint64_t fs = dcbp_fs();
        if (dcbp_readable(fs - 0x28, 8))
        {
            const uint64_t ctx = *(const volatile uint64_t *)(uintptr_t)(fs - 0x28);
            if (dcbp_readable(ctx + 0x12610, 0x30))
            {
                g_dcbp_next_cb = ctx + 0x12610;
                const dcbp_head h = *(const dcbp_head *)(uintptr_t)g_dcbp_next_cb;
                const uint64_t cbf = *(const volatile uint64_t *)(uintptr_t)(g_dcbp_next_cb + 0x20);
                g_dcbp_next_up0 = (uint64_t)(uintptr_t)h.up;
                while (__atomic_exchange_n(&g_dcbp_lock, 1, __ATOMIC_ACQUIRE))
                    __asm__ volatile("pause");
                if (g_dcbp_state == 2)
                {
                    dcbp_txt("next apply head: cb %#llx (%s) bottom %#llx top %#llx up %#llx | callback %s, %u segments so "
                             "far\n", (unsigned long long)g_dcbp_next_cb,
                             g_dcbp_next_cb == g_dcbp_rcb ? "the same" : "ANOTHER",
                             (unsigned long long)(uintptr_t)h.bottom, (unsigned long long)(uintptr_t)h.top,
                             (unsigned long long)(uintptr_t)h.up,
                             cbf == (uint64_t)(uintptr_t)&dcbp_seg_hook ? "still ours" : "NOT ours any more",
                             g_dcbp_segments);
                    /* no segment filled and the buffer moved: frame N's region, as far as it was allocated */
                    const uint64_t b0 = g_dcbp_rcb_bottom0, t0 = g_dcbp_rcb_top0;
                    if (!g_dcbp_region_done && g_dcbp_segments == 0 && (uint64_t)(uintptr_t)h.bottom != b0 && t0 > b0)
                    {
                        g_dcbp_region_done = true;
                        uint64_t bytes = t0 - b0;
                        if (bytes > DCBP_SUBMIT_MAX)
                            bytes = DCBP_SUBMIT_MAX;
                        const size_t at = g_dcbp_len;
                        if (dcbp_readable(b0, bytes) && dcbp_append(6, 0, b0, (const void *)(uintptr_t)b0, bytes))
                            dcbp_follow((const uint32_t *)(g_dcbp_buf + at + sizeof(dcbp_rec)), bytes / 4u, 0, false);
                        dcbp_txt("region: frame N's buffer %#llx .. %#llx copied (%llu bytes%s); verified up to %#llx (the "
                                 "highest up seen)\n", (unsigned long long)b0, (unsigned long long)(b0 + bytes),
                                 (unsigned long long)bytes, g_dcbp_len > at ? "" : ", NOT copied",
                                 (unsigned long long)g_dcbp_rcb_maxup);
                    }
                }
                __atomic_store_n(&g_dcbp_lock, 0, __ATOMIC_RELEASE);
            }
        }
        return;
    }
    if (g_dcbp_state != 1)
        return;
    const uint64_t fs = dcbp_fs();
    g_dcbp_apply_fs = fs;
    if (!dcbp_readable(fs - 0x28, 8))
        return;
    const uint64_t ctx = *(const volatile uint64_t *)(uintptr_t)(fs - 0x28);
    g_dcbp_apply_ctx = ctx;
    if (!dcbp_readable(ctx + 0x12610, 0x30))
        return;
    const uint64_t cb = ctx + 0x12610;
    const dcbp_head *const c = (const dcbp_head *)(uintptr_t)cb;
    g_dcbp_apply_cb = cb;
    g_dcbp_apply_bottom = (uint64_t)(uintptr_t)c->bottom;
    g_dcbp_apply_up0 = (uint64_t)(uintptr_t)c->up;
    /* the segment hook: only on a writable struct with a callback, and only once per session's struct */
    const uint64_t cbf = *(const volatile uint64_t *)(uintptr_t)(cb + 0x20);
    const uint64_t ud = *(const volatile uint64_t *)(uintptr_t)(cb + 0x28);
    const bool cbf_in_eboot = cbf >= GAME_BASE && cbf < GAME_BASE + 0xe7c8000ull;
    bool installed = false;
    if (cbf == (uint64_t)(uintptr_t)&dcbp_seg_hook)
        installed = g_dcbp_rcb == cb; /* still ours from an earlier dump */
    else if (cbf && dcbp_writable(cb + 0x20, 8))
    {
        g_dcbp_rcb_orig = cbf;
        g_dcbp_rcb = cb;
        *(volatile uint64_t *)(uintptr_t)(cb + 0x20) = (uint64_t)(uintptr_t)&dcbp_seg_hook;
        installed = true;
    }
    g_dcbp_rcb_bottom0 = g_dcbp_apply_bottom;
    g_dcbp_rcb_top0 = (uint64_t)(uintptr_t)c->top;
    g_dcbp_rcb_maxup = g_dcbp_apply_up0;
    dcbp_txt("render cb: %#llx bottom %#llx top %#llx (%llu words) up %#llx down %#llx | callback %#llx (%s) user data "
             "%#llx -> segment hook %s\n", (unsigned long long)cb, (unsigned long long)g_dcbp_apply_bottom,
             (unsigned long long)g_dcbp_rcb_top0,
             (unsigned long long)((g_dcbp_rcb_top0 - g_dcbp_apply_bottom) / 4u), (unsigned long long)g_dcbp_apply_up0,
             (unsigned long long)(uintptr_t)c->down, (unsigned long long)cbf,
             cbf_in_eboot ? "the game's code" : "a system library", (unsigned long long)ud,
             installed ? "INSTALLED" : (cbf ? "not installed (not writable)" : "not installed (no callback)"));
}
static void dcbp_apply_after(void)
{
    if (g_dcbp_state == 2)
    {
        while (__atomic_exchange_n(&g_dcbp_lock, 1, __ATOMIC_ACQUIRE))
            __asm__ volatile("pause");
        if (g_dcbp_state == 2)
        {
            g_dcbp_applies++;
            const uint64_t up1 = g_dcbp_next_cb ? (uint64_t)(uintptr_t)((const dcbp_head *)(uintptr_t)g_dcbp_next_cb)->up : 0;
            dcbp_txt("next apply %u: cb %#llx up before %#llx after %#llx, %llu us after the first; submissions so far %u\n",
                     g_dcbp_applies, (unsigned long long)g_dcbp_next_cb, (unsigned long long)g_dcbp_next_up0,
                     (unsigned long long)up1, (unsigned long long)(TSC_NS(g_dcbp_t0, tsc()) / 1000ull),
                     g_dcbp_submits + g_dcbp_submits_skipped);
        }
        __atomic_store_n(&g_dcbp_lock, 0, __ATOMIC_RELEASE);
        return;
    }
    if (g_dcbp_state != 1)
        return;
    if (g_dcbp_apply_cb)
        g_dcbp_apply_up1 = (uint64_t)(uintptr_t)((const dcbp_head *)(uintptr_t)g_dcbp_apply_cb)->up;
    if (g_dcbp_apply_up1 > g_dcbp_rcb_maxup)
        g_dcbp_rcb_maxup = g_dcbp_apply_up1;
    dcbp_txt("apply: thread fs %#llx ctx %#llx cb %#llx bottom %#llx up before %#llx after %#llx (+%llu words)\n",
             (unsigned long long)g_dcbp_apply_fs, (unsigned long long)g_dcbp_apply_ctx,
             (unsigned long long)g_dcbp_apply_cb, (unsigned long long)g_dcbp_apply_bottom,
             (unsigned long long)g_dcbp_apply_up0, (unsigned long long)g_dcbp_apply_up1,
             (unsigned long long)((g_dcbp_apply_up1 - g_dcbp_apply_up0) / 4u));
    g_dcbp_t0 = tsc();
    __atomic_store_n(&g_dcbp_state, 2, __ATOMIC_RELEASE); /* capture every submission until the next flip */
}

/* ---- automatic runtime UI-layer T# discovery (2026-12-02) ----
 * The game's 3840x2160 RGBA8 premultiplied UI layer shifts in GPU memory across consoles, memory recipes and internal
 * render-resolution profiles (base PS5 1440p: 0xfbdd080000, PS5 Pro 13.60: 0xfbdbf80000, base PS5 1116p: 0xfbe3880000).
 * Rather than requiring /data/ps5-fg/switches/uidesc.txt, we keep the last 4 SubmitDcb kicks and, once per session on a flip,
 * walk one completed kick's CHAIN links read-only (zero heap allocation, < 0.5 ms) and scan its last 64 links' pixel-
 * shader descriptor tables for the unique 3840x2160 fmt 56 UI T# (w[1] & ~0xff == 0xc3800000, w[2] == 0x021bc3bf,
 * w[3] == 0x91b00fac). Once found (state 1 -> 2 in mvfg_poll), both hooks short-circuit on one atomic load. */
static volatile int g_uiauto_state = 0; /* 0 = scanning, 1 = found (ready for mvfg_poll), 2 = done / manual override */
/* /data/ps5-fg/switches/uidesc.txt named the layer (mvview.inc): TEST 5N's scan every UIM_RESCAN_POLLS leaves it alone */
static volatile bool g_uiauto_manual = false;
static volatile int g_uiauto_lock = 0;
static uint32_t g_uiauto_words[8] = {};
static uint64_t g_uiauto_us = 0;
static uint32_t g_uiauto_links = 0, g_uiauto_tries = 0;
static uint64_t g_uiauto_kicks[4][2] = {};
static uint32_t g_uiauto_kseq = 0, g_uiauto_flips = 0;
static dcbp_map g_uiauto_maps[16];
static uint32_t g_uiauto_nmaps = 0, g_uiauto_queries = 0;
static uint64_t g_uiauto_seen[1024];

static bool uiauto_readable(uint64_t p, uint64_t n)
{
    if (!sceKernelQueryMemoryProtection || p < 0x10000ull || p >= 0x0000800000000000ull || n == 0 || n > DCBP_CALL_MAX)
        return false;
    for (uint32_t i = 0; i < g_uiauto_nmaps; i++)
        if (g_uiauto_maps[i].start <= p && p < g_uiauto_maps[i].end)
            return (g_uiauto_maps[i].prot & 1u) != 0 && p + n <= g_uiauto_maps[i].end;
    void *start = nullptr, *end = nullptr;
    uint32_t prot = 0;
    g_uiauto_queries++;
    if (sceKernelQueryMemoryProtection((void *)(uintptr_t)p, &start, &end, &prot) != 0)
        return false;
    const dcbp_map m = {(uint64_t)(uintptr_t)start, (uint64_t)(uintptr_t)end, prot};
    if (m.start <= p && p < m.end)
        g_uiauto_maps[g_uiauto_nmaps < 16 ? g_uiauto_nmaps++ : (g_uiauto_queries & 15u)] = m;
    return (prot & 1u) != 0 && m.start <= p && p + n <= m.end;
}

static bool uiauto_seen(uint64_t a)
{
    uint64_t h = (a >> 2) * 0x9E3779B97F4A7C15ull;
    for (uint32_t probe = 0; probe < 1024u; probe++)
    {
        uint64_t *const s = &g_uiauto_seen[(h >> 54) & 1023u];
        if (*s == a)
            return true;
        if (*s == 0)
        {
            *s = a;
            return false;
        }
        h += 0x9E3779B97F4A7C15ull;
    }
    return true;
}

static bool uiauto_check_table(uint64_t p)
{
    if (p < 0x1000000000ull || p >= 0x1100000000ull || (p & 3u))
        return false;
    if (uiauto_seen(p ^ 0x4000000000000000ull) || !uiauto_readable(p, DCBP_UD_BYTES))
        return false;
    /* tables mix 16-byte V# and 32-byte T# on 16-byte boundaries */
    for (uint32_t o = 0; o + 32u <= DCBP_UD_BYTES; o += 16u)
    {
        const uint32_t *const d = (const uint32_t *)(uintptr_t)(p + o);
        if ((d[1] & 0xffffff00u) == 0xc3800000u && d[2] == 0x021bc3bfu && d[3] == 0x91b00facu)
        {
            const uint64_t base = ((uint64_t)(d[1] & 0xffu) << 32 | d[0]) << 8;
            if (base >= 0x1000000000ull && base < 0x0000800000000000ull)
            {
                for (int k = 0; k < 8; k++)
                    g_uiauto_words[k] = d[k];
                return true;
            }
        }
    }
    return false;
}

static bool uiauto_scan_link(uint64_t a, uint64_t nwords)
{
    if (!a || !nwords || nwords > (DCBP_CALL_MAX / 4u) || !uiauto_readable(a, nwords * 4u))
        return false;
    const uint32_t *const w = (const uint32_t *)(uintptr_t)a;
    uint64_t i = 0;
    while (i < nwords)
    {
        const uint32_t h = w[i];
        const uint32_t type = h >> 30;
        const uint64_t size = (type == 2 || h == 0xffff1000u) ? 1 : ((h >> 16) & 0x3fffu) + 2u;
        if (type == 1 || size > nwords - i)
            break;
        if (type == 3)
        {
            const uint32_t op = (h >> 8) & 0xffu;
            uint32_t val[0x2c] = {};
            uint8_t have[0x2c] = {};
            bool any = false;
            if (op == 0x76 && size >= 3)
            {
                const uint32_t reg = w[i + 1] & 0xffffu;
                for (uint64_t k = 0; k + 2 < size; k++)
                    if (reg + k >= 0xc && reg + k < 0x2c)
                    {
                        val[reg + k] = w[i + 2 + k];
                        have[reg + k] = 1;
                        any = true;
                    }
            }
            else if (op == 0x63 && size >= 5)
            {
                const uint64_t ta = ((uint64_t)w[i + 2] << 32 | (w[i + 1] & ~3u));
                uint64_t bytes = (uint64_t)w[i + 4] * 8u;
                if (bytes > DCBP_TABLE_MAX)
                    bytes = DCBP_TABLE_MAX;
                if (bytes && !uiauto_readable(ta, bytes))
                    bytes = (uint64_t)w[i + 4] * 4u;
                if (bytes && bytes <= DCBP_TABLE_MAX && uiauto_readable(ta, bytes))
                    for (uint64_t r = 0; r + 8 <= bytes; r += 8)
                    {
                        const uint16_t reg = *(const volatile uint16_t *)(uintptr_t)(ta + r);
                        if (reg >= 0xc && reg < 0x2c)
                        {
                            val[reg] = *(const volatile uint32_t *)(uintptr_t)(ta + r + 4);
                            have[reg] = 1;
                            any = true;
                        }
                    }
            }
            if (any)
            {
                for (uint32_t r = 0xc; r + 1 <= 0x2b; r++)
                    if (have[r] && have[r + 1] && uiauto_check_table((uint64_t)(val[r + 1] & 0xffffu) << 32 | val[r]))
                        return true;
            }
        }
        i += size;
    }
    return false;
}

static bool uiauto_scan_kick(uint64_t a, uint64_t nwords, uint32_t *out_links)
{
    uint64_t tail_a[64], tail_n[64];
    uint32_t count = 0;
    for (uint32_t link = 0; link < 2048u; link++)
    {
        if (!a || !nwords || nwords > (DCBP_CALL_MAX / 4u) || !uiauto_readable(a, nwords * 4u))
            break;
        tail_a[count & 63u] = a;
        tail_n[count & 63u] = nwords;
        count++;
        const uint32_t *const w = (const uint32_t *)(uintptr_t)a;
        uint64_t next = 0, next_n = 0, i = 0;
        bool chained = false;
        while (i < nwords)
        {
            const uint32_t h = w[i];
            const uint32_t type = h >> 30;
            const uint64_t size = (type == 2 || h == 0xffff1000u) ? 1 : ((h >> 16) & 0x3fffu) + 2u;
            if (type == 1 || size > nwords - i)
                break;
            if (type == 3 && (((h >> 8) & 0xffu) == 0x3f || ((h >> 8) & 0xffu) == 0x33) && size >= 4 &&
                (w[i + 3] & (1u << 20)))
            {
                next = (uint64_t)(w[i + 2] & 0xffffu) << 32 | (w[i + 1] & ~3u);
                next_n = w[i + 3] & 0xfffffu;
                chained = true;
            }
            i += size;
        }
        if (!chained || !next || uiauto_seen(next ^ 0x8000000000000000ull))
            break;
        a = next;
        nwords = next_n;
    }
    if (out_links)
        *out_links = count;
    const uint32_t keep = count < 64u ? count : 64u;
    /* scan backwards from the newest link: the UI compose pass sits ~6 links before the end */
    for (uint32_t k = 0; k < keep; k++)
    {
        const uint32_t idx = (count - 1u - k) & 63u;
        if (uiauto_scan_link(tail_a[idx], tail_n[idx]))
            return true;
    }
    return false;
}

/* the game's sceAgcDriverSubmitDcb (its GOT slot points here for the session): forwarded; while capturing, the
 * submitted buffer and what it points at are copied first (the words are final once submitted) */
static uint64_t dcbp_submit_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    g_dcbp_submit_calls++;
    if (__atomic_load_n(&g_uiauto_state, __ATOMIC_ACQUIRE) == 0 && __atomic_load_n(&g_dcbp_state, __ATOMIC_ACQUIRE) == 0)
    {
        if (__atomic_exchange_n(&g_uiauto_lock, 1, __ATOMIC_ACQUIRE) == 0)
        {
            if (g_uiauto_state == 0 && uiauto_readable(a, sizeof(dcbp_submit_desc)))
            {
                const dcbp_submit_desc *const s = (const dcbp_submit_desc *)(uintptr_t)a;
                const uint64_t wp = (uint64_t)(uintptr_t)s->words;
                const uint64_t wn = s->word_count;
                if (wp && wn >= 4u && wn <= 65536u)
                {
                    g_uiauto_kicks[g_uiauto_kseq & 3u][0] = wp;
                    g_uiauto_kicks[g_uiauto_kseq & 3u][1] = wn;
                    g_uiauto_kseq++;
                }
            }
            __atomic_store_n(&g_uiauto_lock, 0, __ATOMIC_RELEASE);
        }
    }
    if (__atomic_load_n(&g_dcbp_state, __ATOMIC_ACQUIRE) == 2 && g_dcbp_buf)
    {
        while (__atomic_exchange_n(&g_dcbp_lock, 1, __ATOMIC_ACQUIRE))
            __asm__ volatile("pause");
        if (g_dcbp_state == 2)
        {
            const uint64_t c0 = tsc();
            const uint32_t k = g_dcbp_submits + g_dcbp_submits_skipped;
            uint64_t wp = 0, wn = 0;
            if (dcbp_readable(a, sizeof(dcbp_submit_desc)))
            {
                const dcbp_submit_desc *const s = (const dcbp_submit_desc *)(uintptr_t)a;
                wp = (uint64_t)(uintptr_t)s->words;
                wn = s->word_count;
            }
            const uint64_t bytes = wn * 4u;
            const size_t at = g_dcbp_len;
            if (k < DCBP_MAX_SUBMITS && bytes && bytes <= DCBP_SUBMIT_MAX && dcbp_readable(wp, bytes) &&
                dcbp_append(1, k, wp, (const void *)(uintptr_t)wp, bytes))
            {
                g_dcbp_submits++;
                /* its chain is walked at the end, once linked (probe 6): only its tables and calls now */
                dcbp_follow((const uint32_t *)(g_dcbp_buf + at + sizeof(dcbp_rec)), wn, 0, true);
                if (g_dcbp_nkicks < 8)
                {
                    g_dcbp_kicks[g_dcbp_nkicks][0] = wp;
                    g_dcbp_kicks[g_dcbp_nkicks][1] = wn;
                    g_dcbp_nkicks++;
                }
            }
            else
                g_dcbp_submits_skipped++;
            dcbp_txt("submit %u: thread fs %#llx (%s the apply's) words %#llx x %llu flag %u%s\n", k,
                     (unsigned long long)dcbp_fs(), dcbp_fs() == g_dcbp_apply_fs ? "same as" : "OTHER than",
                     (unsigned long long)wp, (unsigned long long)wn,
                     dcbp_readable(a, sizeof(dcbp_submit_desc)) ? (unsigned)((const dcbp_submit_desc *)(uintptr_t)a)->flag : 0u,
                     g_dcbp_len > at ? "" : " (NOT captured)");
            g_dcbp_copy_ns += TSC_NS(c0, tsc());
        }
        __atomic_store_n(&g_dcbp_lock, 0, __ATOMIC_RELEASE);
    }
    typedef uint64_t (*fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    return ((fn6)g_orig_submitdcb)(a, b, c, d, e, f);
}

/* the flip hook, first thing (before our label and chain): every flip while capturing is logged; the first one after
 * the next apply ends the capture (the flip thread may run a frame behind the render thread: the first flip after the
 * apply can be the previous frame's, and the frame's post-processing and UI are not submitted yet) */
static void dcbp_at_flip(uint64_t cb, uint64_t handle, uint64_t index)
{
    if (__atomic_load_n(&g_uiauto_state, __ATOMIC_ACQUIRE) == 0 && __atomic_load_n(&g_dcbp_state, __ATOMIC_ACQUIRE) == 0)
    {
        const uint32_t fl = ++g_uiauto_flips;
        if (fl >= 30u && (fl % 15u) == 0u && g_uiauto_tries < 120u &&
            __atomic_exchange_n(&g_uiauto_lock, 1, __ATOMIC_ACQUIRE) == 0)
        {
            if (g_uiauto_state == 0 && g_uiauto_kseq >= 2u)
            {
                g_uiauto_tries++;
                g_uiauto_nmaps = g_uiauto_queries = 0;
                memset(g_uiauto_seen, 0, sizeof(g_uiauto_seen));
                const uint64_t t0 = tsc();
                const uint32_t avail = g_uiauto_kseq < 4u ? g_uiauto_kseq - 1u : 3u;
                for (uint32_t age = 2u; age <= avail + 1u; age++)
                {
                    const uint32_t slot = (g_uiauto_kseq - age) & 3u;
                    uint32_t links = 0;
                    if (uiauto_scan_kick(g_uiauto_kicks[slot][0], g_uiauto_kicks[slot][1], &links))
                    {
                        g_uiauto_links = links;
                        g_uiauto_us = TSC_NS(t0, tsc()) / 1000ull;
                        __atomic_store_n(&g_uiauto_state, 1, __ATOMIC_RELEASE);
                        break;
                    }
                }
            }
            __atomic_store_n(&g_uiauto_lock, 0, __ATOMIC_RELEASE);
        }
    }
    if (__atomic_load_n(&g_dcbp_state, __ATOMIC_ACQUIRE) != 2 || !g_dcbp_buf)
        return;
    while (__atomic_exchange_n(&g_dcbp_lock, 1, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
    if (g_dcbp_state != 2)
    {
        __atomic_store_n(&g_dcbp_lock, 0, __ATOMIC_RELEASE);
        return;
    }
    g_dcbp_flips++;
    dcbp_txt("flip %u: cb %#llx handle %#llx buffer index %llu, %llu us after the apply, after %u submissions | thread fs "
             "%#llx (%s the apply's)\n",
             g_dcbp_flips, (unsigned long long)cb, (unsigned long long)handle, (unsigned long long)index,
             (unsigned long long)(TSC_NS(g_dcbp_t0, tsc()) / 1000ull), g_dcbp_submits + g_dcbp_submits_skipped,
             (unsigned long long)dcbp_fs(), dcbp_fs() == g_dcbp_apply_fs ? "same as" : "OTHER than");
    /* probe 6: two flips after the next apply, the kicked frame is linked (the flip thread runs a frame behind) */
    if (g_dcbp_applies >= 1)
        g_dcbp_flips_after_next++;
    const bool end = g_dcbp_flips_after_next >= 2 || g_dcbp_flips >= DCBP_MAX_FLIPS || g_dcbp_truncated ||
                     g_dcbp_submits + g_dcbp_submits_skipped >= DCBP_MAX_SUBMITS;
    if (!end)
    {
        __atomic_store_n(&g_dcbp_lock, 0, __ATOMIC_RELEASE);
        return;
    }
    dcbp_txt("display buffers: game %#llx %#llx; ours %#llx %#llx %#llx %#llx (from index %llu)\n",
             (unsigned long long)game_buf(0), (unsigned long long)game_buf(1), (unsigned long long)g_our_bufs[0],
             (unsigned long long)g_our_bufs[1], (unsigned long long)g_our_bufs[2], (unsigned long long)g_our_bufs[3],
             (unsigned long long)g_our_start);
    if (dcbp_readable(cb, sizeof(dcbp_head)))
    {
        const dcbp_head h = *(const dcbp_head *)(uintptr_t)cb;
        const uint64_t bottom = (uint64_t)(uintptr_t)h.bottom, up = (uint64_t)(uintptr_t)h.up;
        const uint64_t bytes = up > bottom ? up - bottom : 0;
        if (bytes && bytes <= DCBP_SUBMIT_MAX && dcbp_readable(bottom, bytes))
            dcbp_append(4, 0, bottom, (const void *)(uintptr_t)bottom, bytes);
        dcbp_txt("flip buffer: bottom %#llx up %#llx (%llu words)\n", (unsigned long long)bottom,
                 (unsigned long long)up, (unsigned long long)(bytes / 4u));
    }
    {
        const uint64_t w0 = tsc();
        for (uint32_t k = 0; k < g_dcbp_nkicks; k++)
        {
            dcbp_txt("kick %u: %#llx x %llu - walking its chain\n", k, (unsigned long long)g_dcbp_kicks[k][0],
                     (unsigned long long)g_dcbp_kicks[k][1]);
            /* the kick's own words again, live: its tail chain may have been relinked since it was submitted */
            g_dcbp_link_n = 0;
            dcbp_walk_chain(g_dcbp_kicks[k][0], g_dcbp_kicks[k][1], k);
            /* probe 8: the descriptor tables of the frame's first 16 and last 48 links (the composite and the UI);
             * probe 9: a manual dump takes every link's, compute shaders' too */
            const uint32_t ud0 = g_dcbp_ud;
            g_dcbp_ud_all = !g_dcbp_auto;
            if (g_dcbp_deep) /* probe 11: the shader code first */
            {
                g_dcbp_pgm_pass = true;
                for (uint32_t l = 0; l < g_dcbp_link_n; l++)
                    if (l + DCBP_DEEP_LINKS >= g_dcbp_link_n)
                    {
                        const dcbp_rec *const r = (const dcbp_rec *)(g_dcbp_buf + g_dcbp_link_off[l]);
                        dcbp_scan_userdata((const uint32_t *)(r + 1), r->bytes / 4u);
                    }
                g_dcbp_pgm_pass = false;
            }
            for (uint32_t l = 0; l < g_dcbp_link_n; l++)
                if (g_dcbp_deep ? l + DCBP_DEEP_LINKS >= g_dcbp_link_n
                                : (g_dcbp_ud_all || l < 16 || l + 48 >= g_dcbp_link_n))
                {
                    const dcbp_rec *const r = (const dcbp_rec *)(g_dcbp_buf + g_dcbp_link_off[l]);
                    dcbp_scan_userdata((const uint32_t *)(r + 1), r->bytes / 4u);
                }
            dcbp_txt("kick %u: %u descriptor-table copies (%s) from %s\n", k, g_dcbp_ud - ud0,
                     g_dcbp_ud_all ? "pixel and compute shader user data" : "pixel shader user data",
                     g_dcbp_deep ? "its last 64 links, two levels deep, with their V# buffers"
                                 : (g_dcbp_ud_all ? "all its links" : "its first 16 / last 48 links"));
        }
        dcbp_txt("chain walk: %u links in %llu us; descriptor tables %u copied (%llu KiB), %u skipped\n", g_dcbp_links,
                 (unsigned long long)(TSC_NS(w0, tsc()) / 1000ull), g_dcbp_ud,
                 (unsigned long long)(g_dcbp_ud_bytes >> 10), g_dcbp_ud_skipped);
        if (g_dcbp_deep)
        {
            dcbp_txt("deep: %u of the tables were pointed at by other tables; %u V# buffers copied (%llu KiB), %u skipped\n",
                     g_dcbp_nested, g_dcbp_vbufs, (unsigned long long)(g_dcbp_vbuf_bytes >> 10), g_dcbp_vbufs_skipped);
            dcbp_txt("deep: shader programs %u copied (%llu KiB), %u skipped or seen; large non-raw V# buffers %s (%u left out)\n",
                     g_dcbp_pgms, (unsigned long long)(g_dcbp_pgm_bytes >> 10), g_dcbp_pgms_skipped,
                     g_dcbp_noheap ? "left out" : "copied when it fits", g_dcbp_heap_skipped);
        }
    }
    dcbp_txt("captured %u segments and %u submissions (skipped %u) over %u flip(s) and %u later apply(s) in %llu us "
             "(copying %llu us); tables %u, %llu KiB (skipped %u), called buffers %u (skipped %u), chains not followed "
             "%u; %u memory queries; dump %zu of %zu bytes%s; SubmitDcb calls so far %llu\n",
             g_dcbp_segments, g_dcbp_submits, g_dcbp_submits_skipped, g_dcbp_flips, g_dcbp_applies,
             (unsigned long long)(TSC_NS(g_dcbp_t0, tsc()) / 1000ull), (unsigned long long)(g_dcbp_copy_ns / 1000ull),
             g_dcbp_tables, (unsigned long long)(g_dcbp_table_bytes >> 10), g_dcbp_tables_skipped, g_dcbp_calls,
             g_dcbp_calls_skipped, g_dcbp_chains, g_dcbp_queries, g_dcbp_len, g_dcbp_cap,
             g_dcbp_truncated ? " (TRUNCATED at the cap)" : "", (unsigned long long)g_dcbp_submit_calls);
    g_dcbp_restore_pending = g_dcbp_rcb != 0; /* the render thread puts the callback back at its next apply */
    __atomic_store_n(&g_dcbp_state, 3, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dcbp_lock, 0, __ATOMIC_RELEASE);
}

static void dcbp_write(const char *path, const void *p, size_t n)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0)
        return;
    const uint8_t *q = (const uint8_t *)p;
    while (n)
    {
        const ssize_t k = write(fd, q, n > (1u << 20) ? (1u << 20) : n);
        if (k <= 0)
            break;
        q += k;
        n -= (size_t)k;
    }
    close(fd);
}

/* arm a capture (the switch, or mvfg's UI layer search: automatic, no files written); false: not armed (said why) */
static bool dcbp_arm(bool automatic)
{
    if (!sceKernelQueryMemoryProtection)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "dcbprobe: not available (sceKernelQueryMemoryProtection missing) - no dump\n");
        return false;
    }
    if (g_dcbp_restore_pending)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "dcbprobe: the last dump's callback is not restored yet - try again in a moment\n");
        return false;
    }
    if (!automatic)
        dcbp_log_agc_slots();
    g_dcbp_auto = automatic;
    g_dcbp_cap = 0;
    static const size_t caps[3] = {DCBP_CAP_MAX, 12u << 20, 8u << 20};
    for (int i = 0; i < 3 && !g_dcbp_buf; i++)
    {
        g_dcbp_buf = (uint8_t *)malloc(caps[i]);
        if (g_dcbp_buf)
            g_dcbp_cap = caps[i];
    }
    if (!g_dcbp_buf)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "dcbprobe: no memory for a dump buffer (24, 12, 8 MiB all refused)\n");
        return false;
    }
    g_dcbp_len = 0;
    memset(g_dcbp_seen, 0, sizeof(g_dcbp_seen));
    g_dcbp_table_bytes = 0;
    g_dcbp_applies = g_dcbp_flips = 0;
    g_dcbp_nmaps = g_dcbp_queries = 0;
    g_dcbp_next_cb = g_dcbp_next_up0 = 0;
    g_dcbp_tables = g_dcbp_tables_skipped = g_dcbp_calls = g_dcbp_calls_skipped = 0;
    g_dcbp_submits = g_dcbp_submits_skipped = 0;
    g_dcbp_truncated = false;
    g_dcbp_copy_ns = 0;
    g_dcbp_apply_fs = g_dcbp_apply_ctx = g_dcbp_apply_cb = g_dcbp_apply_bottom = 0;
    g_dcbp_apply_up0 = g_dcbp_apply_up1 = 0;
    g_dcbp_segments = g_dcbp_chains = 0;
    g_dcbp_region_done = false;
    g_dcbp_flips_after_next = 0;
    g_dcbp_nkicks = g_dcbp_links = 0;
    g_dcbp_link_n = 0;
    g_dcbp_ud = g_dcbp_ud_skipped = 0;
    g_dcbp_ud_bytes = 0;
    g_dcbp_deep = !automatic && sw_on(DCBP_DEEP_FLAG);
    g_dcbp_noheap = g_dcbp_deep && sw_on(DCBP_NOHEAP_FLAG);
    g_dcbp_vbuf_bytes = 0;
    g_dcbp_vbufs = g_dcbp_vbufs_skipped = g_dcbp_nested = 0;
    g_dcbp_pgm_bytes = 0;
    g_dcbp_pgms = g_dcbp_pgms_skipped = g_dcbp_heap_skipped = 0;
    g_dcbp_pgm_hi[0] = g_dcbp_pgm_hi[1] = 0;
    g_dcbp_restore_result = 0;
    g_dcbp_txt_len = 0;
    __atomic_store_n(&g_dcbp_state, 1, __ATOMIC_RELEASE);
    flog("/data/ps5-fg/logs/ps5-worker.txt", "dcbprobe: armed%s%s - the render thread's command buffer is captured from the next "
         "upscaler call (SubmitDcb hook %s; %zu MiB)\n", automatic ? " (the UI layer search: no files)" : "",
         g_dcbp_deep ? (g_dcbp_noheap ? " (deep: the last 64 links' tables two levels down, with their V# buffers but not "
                                        "the descriptor heap, and their shader code)"
                                      : " (deep: the last 64 links' tables two levels down, with their V# buffers and "
                                        "their shader code)")
                     : "",
         g_orig_submitdcb ? "installed" : "not installed", g_dcbp_cap >> 20);
    return true;
}
static bool dcbp_idle(void) { return g_dcbp_state == 0 && !g_dcbp_restore_pending; }

/* the UI layer's T#: words 1..6 as the built-in base PS5 one (a 3840x2160 RGBA8 view in the game's layout), the base in
 * word 0 and word 1's low byte, its metadata right after the image (word 7 = (base + 0x1FE0000) >> 16). In a frame
 * captured on the owner's PS5 Pro 13.00 with PSSR at 35 % exactly one image matched: 0xfbe75a0000, the one the game's
 * UI compose draw reads (base PS5 0xfbdd080000, idarius' Pro 13.60 0xfbdbf80000) */
static bool dcbp_is_ui_tsharp(const uint32_t *d)
{
    const uint64_t base = ((uint64_t)(d[1] & 0xffu) << 32 | d[0]) << 8;
    return base != 0 && (d[1] & 0xffffff00u) == 0xc3800000u && d[2] == 0x021bc3bfu && d[3] == 0x91b00facu && d[4] == 0u &&
           d[5] == 0x00700000u && d[6] == 0x006b0000u && d[7] == (uint32_t)((base + 0x1FE0000ull) >> 16);
}
/* the distinct UI layer bases in the dump's copied descriptor tables (kind 8), most used first */
static void dcbp_ui_scan(void)
{
    g_dcbp_ui_n = 0;
    size_t at = 0;
    while (g_dcbp_buf && at + sizeof(dcbp_rec) <= g_dcbp_len)
    {
        dcbp_rec r;
        memcpy(&r, g_dcbp_buf + at, sizeof(r));
        const size_t body = at + sizeof(dcbp_rec);
        if (r.bytes > g_dcbp_len - body)
            break;
        for (uint64_t o = 0; r.kind == 8 && o + 32u <= r.bytes; o += 16u)
        {
            uint32_t d[8];
            memcpy(d, g_dcbp_buf + body + o, sizeof(d));
            if (!dcbp_is_ui_tsharp(d))
                continue;
            const uint64_t base = ((uint64_t)(d[1] & 0xffu) << 32 | d[0]) << 8;
            int k = 0;
            while (k < g_dcbp_ui_n && g_dcbp_ui_base[k] != base)
                k++;
            if (k == g_dcbp_ui_n)
            {
                if (k == 4)
                    continue;
                g_dcbp_ui_base[k] = base;
                g_dcbp_ui_uses[k] = 0;
                g_dcbp_ui_n++;
            }
            g_dcbp_ui_uses[k]++;
        }
        at = body + r.bytes;
    }
    for (int i = 1; i < g_dcbp_ui_n; i++)
        for (int j = i; j > 0 && g_dcbp_ui_uses[j] > g_dcbp_ui_uses[j - 1]; j--)
        {
            const uint64_t b = g_dcbp_ui_base[j];
            const uint32_t u = g_dcbp_ui_uses[j];
            g_dcbp_ui_base[j] = g_dcbp_ui_base[j - 1], g_dcbp_ui_uses[j] = g_dcbp_ui_uses[j - 1];
            g_dcbp_ui_base[j - 1] = b, g_dcbp_ui_uses[j - 1] = u;
        }
}

#include "thunt.inc" /* probe 12: the game's memory searched for descriptor words (/data/ps5-fg/switches/thunt.txt) */

/* with the live switches (the worker): arm on the switch, write the dump once it is captured */
static void dcbp_poll(void)
{
    thunt_poll();
    /* the cached switch (no /data I/O on the worker); cleared through the cache, the housekeeping thread removes it */
    if (g_dcbp_state == 0 && sw_on(DCBP_FLAG))
    {
        sw_set(DCBP_FLAG, false);
        dcbp_arm(false);
    }
    else if (g_dcbp_restore_result)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "dcbprobe: the render buffer's callback %s\n",
             g_dcbp_restore_result == 1 ? "is restored" : "had changed meanwhile - left alone (not ours any more)");
        g_dcbp_restore_result = 0;
    }
    if (g_dcbp_state == 3)
    {
        dcbp_ui_scan();
        if (!g_dcbp_auto)
        {
            dcbp_write("/data/ps5-fg/logs/ps5-dcb.bin", g_dcbp_buf, g_dcbp_len);
            dcbp_write("/data/ps5-fg/logs/ps5-dcb.txt", g_dcbp_txt, g_dcbp_txt_len);
            flog("/data/ps5-fg/logs/ps5-worker.txt", "dcbprobe: wrote /data/ps5-fg/logs/ps5-dcb.bin (%zu bytes) and /data/ps5-fg/logs/ps5-dcb.txt:\n%s",
                 g_dcbp_len, g_dcbp_txt);
            for (int k = 0; k < g_dcbp_ui_n; k++)
                flog("/data/ps5-fg/logs/ps5-worker.txt", "dcbprobe: the UI layer's descriptor (3840x2160 RGBA8, the game's layout): "
                     "%#llx in %u table(s)\n", (unsigned long long)g_dcbp_ui_base[k], g_dcbp_ui_uses[k]);
        }
        g_dcbp_ui_ready = 1;
        memset(g_dcbp_buf, 0, g_dcbp_len); /* freed memory keeps its bytes: no stale copies for probe 12 to find */
        free(g_dcbp_buf);
        g_dcbp_buf = nullptr;
        __atomic_store_n(&g_dcbp_state, 0, __ATOMIC_RELEASE);
    }
}
