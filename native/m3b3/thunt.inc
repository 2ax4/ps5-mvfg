/* thunt.inc - probe 12 (2026-12-04, AI-assisted; the GAME TAA L3+R3 garbage): where in the game's CPU memory does the
 * stale descriptor live? (included by dcbprobe.inc)
 *
 * What probe 11 found: after a live render-size change, the effect's tonemap (0x10697d4e00) reads two images from its
 * material table (s[2:3]) at +0x120 (RGBA8) and +0x160 (8_8) that still have the launch size (2560x1440) and the old
 * addresses. Every other pass of the effect reads its new 1920x1080 targets. The material table is a per-frame copy
 * in the command ring, so the CPU fills it each frame from a copy kept somewhere: an effect variable, a texture
 * object, a render-target object. This probe finds that copy and what points at it, so a fix can re-point it.
 *
 * Use (the worker polls it; one search per file): put /data/ps5-fg/switches/thunt.txt, lines of
 *     t <label> w0 w1 [.. w7]     hex 32-bit words in a row, 4-byte aligned (a T#'s first words, from a dump)
 *     q <label> v                 a hex 64-bit value, 8-byte aligned (e.g. an image's GPU address)
 *     ptr <n>                     pointer levels to follow (0..3, default 2)
 *     back <bytes>                how far before a hit a pointer may point (hex, default 0x800: the object's start)
 *     nogpu                       follow pointers only to hits in memory the GPU cannot see (CPU objects)
 * The search thread reads the file, deletes it, then walks every mapping sceKernelVirtualQuery lists that is
 * CPU-readable and not executable (the eboot's code is execute-only), 1 MiB at a time, each chunk re-checked with
 * sceKernelQueryMemoryProtection just before it is read. Level 0 finds the words; level k finds 8-byte values pointing
 * into [hit - back, hit + 0x40) of a level k-1 hit (the objects holding the copy, then their owners; each pointer is
 * given to the nearest hit at or after its value, so one location is one hit). Hits inside this
 * module's own buffers are left out. Writes /data/ps5-fg/logs/ps5-thunt.txt (the mappings, every hit with its
 * mapping) and ps5-thunt.bin (dcb-style records: kind 20 a level-0 hit's surroundings, kind 21 a pointer hit's;
 * index = level << 24 | pattern or parent hit). One search takes seconds on a thread of its own; no frame waits for it. */

extern "C" int sceKernelVirtualQuery(const void *addr, int flags, void *info, size_t size) __attribute__((weak));

#define TH_FLAG "/data/ps5-fg/switches/thunt.txt"
#define TH_LOG "/data/ps5-fg/logs/ps5-worker.txt"
#define TH_OUT_TXT "/data/ps5-fg/logs/ps5-thunt.txt"
#define TH_OUT_BIN "/data/ps5-fg/logs/ps5-thunt.bin"
#define TH_MAX_PAT 16
#define TH_MAX_HITS 256 /* all levels */
#define TH_MAX_L0 96    /* level-0 hits */
#define TH_MAX_PER_LEVEL 96
#define TH_MAX_PER_PAT 24 /* level-0 hits kept per pattern, of them at most TH_MAX_PER_PAT_GPU in memory the GPU sees */
#define TH_MAX_PER_PAT_GPU 8 /* (the frame rings hold copies of every table: they must not crowd out the game's own) */
#define TH_MAX_MAPS 4096
#define TH_CHUNK (1u << 20)
#define TH_TIME_NS 150000000000ull /* the whole search: stops (and says so) after 150 s */
#define TH_TXT_MAX (512u << 10)
#define TH_BIN_MAX (2u << 20)

/* SceKernelVirtualQueryInfo (72 bytes) */
struct th_vq
{
    uint64_t start, end, offset;
    int32_t prot, mtype;
    uint32_t bits; /* flexible 1, direct 2, stack 4, pooled 8, committed 16 */
    char name[32];
    uint32_t pad;
};
static_assert(sizeof(th_vq) == 72, "SceKernelVirtualQueryInfo is 72 bytes");

struct th_pat
{
    char label[16];
    uint32_t w[8];
    uint32_t nw, align;
    uint32_t hits, kept, kept_gpu;
};
struct th_hit
{
    uint64_t a;      /* where the words / the pointer are */
    uint64_t v;      /* level > 0: the pointer's value */
    uint32_t level;  /* 0 the words, 1.. a pointer to the hit `parent` */
    uint32_t parent; /* level 0: the pattern; else the hit index pointed into */
    int32_t map;     /* index in g_th_maps */
};
struct th_map
{
    uint64_t start, end;
    int32_t prot, mtype;
    uint32_t bits;
    char name[32];
};

static th_pat g_th_pat[TH_MAX_PAT];
static uint32_t g_th_npat = 0, g_th_levels = 2;
static uint64_t g_th_back = 0x800;
static bool g_th_nogpu = false;
static th_hit g_th_hits[TH_MAX_HITS];
static uint32_t g_th_nhits = 0;
/* the mapping list and the thread stack come from the heap when a search starts: the module must stay inside its
 * 32 MiB pre-reserved region (0x2000000; with these two static, 0x2038000 did not fit and the module loaded late,
 * without its pool, and could not start - 2026-12-04) */
static th_map *g_th_maps = nullptr;
static uint32_t g_th_nmaps = 0;
/* the windows a pointer may land in for level `level` (the hits of level - 1), sorted by start */
struct th_win
{
    uint64_t lo, hi;
    uint32_t hit;
};
static th_win g_th_win[TH_MAX_HITS];
static uint32_t g_th_nwin = 0;
static char *g_th_txt = nullptr;
static size_t g_th_txt_len = 0;
static uint8_t *g_th_bin = nullptr;
static size_t g_th_bin_len = 0;
static char g_th_file[4096];
static uint8_t g_th_filter[8192]; /* a bit per (w0 * K) >> 48: most words skip the patterns at once */
static volatile int g_th_state = 0; /* 0 idle, 1 searching, 2 done (back to 0 once the file is gone) */
static uint64_t g_th_t0 = 0, g_th_bytes = 0, g_th_chunks_skipped = 0;
static bool g_th_timeout = false;
#define TH_STACK_BYTES (256u * 1024u)
static uint8_t *g_th_stack = nullptr;

static void th_txt(const char *fmt, ...)
{
    if (!g_th_txt || g_th_txt_len >= TH_TXT_MAX - 1)
        return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(g_th_txt + g_th_txt_len, TH_TXT_MAX - g_th_txt_len, fmt, ap);
    va_end(ap);
    if (n > 0)
        g_th_txt_len += (size_t)n < TH_TXT_MAX - g_th_txt_len ? (size_t)n : TH_TXT_MAX - g_th_txt_len - 1;
}

static void th_rec(uint32_t kind, uint32_t index, uint64_t a, const void *p, uint64_t n)
{
    if (!g_th_bin || g_th_bin_len + sizeof(dcbp_rec) + n > TH_BIN_MAX)
        return;
    const dcbp_rec r = {kind, index, a, n};
    memcpy(g_th_bin + g_th_bin_len, &r, sizeof(r));
    memcpy(g_th_bin + g_th_bin_len + sizeof(r), p, n);
    g_th_bin_len += sizeof(r) + n;
}

static bool th_mine(uint64_t a)
{
    const struct
    {
        const void *p;
        size_t n;
    } own[] = {{g_th_pat, sizeof(g_th_pat)}, {g_th_hits, sizeof(g_th_hits)}, {g_th_file, sizeof(g_th_file)},
               {g_th_stack, TH_STACK_BYTES}, {g_th_maps, sizeof(th_map) * TH_MAX_MAPS}, {g_th_win, sizeof(g_th_win)},
               {g_th_filter, sizeof(g_th_filter)}};
    for (const auto &o : own)
        if ((uint64_t)(uintptr_t)o.p <= a && a < (uint64_t)(uintptr_t)o.p + o.n)
            return true;
    if (g_th_txt && (uint64_t)(uintptr_t)g_th_txt <= a && a < (uint64_t)(uintptr_t)g_th_txt + TH_TXT_MAX)
        return true;
    if (g_th_bin && (uint64_t)(uintptr_t)g_th_bin <= a && a < (uint64_t)(uintptr_t)g_th_bin + TH_BIN_MAX)
        return true;
    return false;
}

static inline uint32_t th_fkey(uint32_t w) { return (uint32_t)(((uint64_t)w * 0x9E3779B97F4A7C15ull) >> 48); }

/* the pattern file; false: nothing usable (said why) */
static bool th_read_file(void)
{
    const int fd = open(TH_FLAG, O_RDONLY);
    if (fd < 0)
    {
        flog(TH_LOG, "thunt: %s is there but could not be opened (a folder? it must be a text file)\n", TH_FLAG);
        return false;
    }
    const ssize_t n = read(fd, g_th_file, sizeof(g_th_file) - 1);
    close(fd);
    (void)unlink(TH_FLAG);
    g_th_file[n > 0 ? n : 0] = 0;
    g_th_npat = 0;
    g_th_levels = 2;
    g_th_back = 0x800;
    g_th_nogpu = false;
    char *s = g_th_file;
    while (*s)
    {
        char *e = s;
        while (*e && *e != '\n')
            e++;
        const bool more = *e != 0;
        *e = 0;
        char *tok[12];
        int nt = 0;
        for (char *t = strtok(s, " \t\r"); t && nt < 12; t = strtok(nullptr, " \t\r"))
            tok[nt++] = t;
        if (nt >= 1 && !strcmp(tok[0], "nogpu"))
            g_th_nogpu = true;
        else if (nt >= 2 && !strcmp(tok[0], "ptr"))
        {
            const unsigned long v = strtoul(tok[1], nullptr, 0);
            g_th_levels = v > 3 ? 3u : (uint32_t)v;
        }
        else if (nt >= 2 && !strcmp(tok[0], "back"))
        {
            const unsigned long long v = strtoull(tok[1], nullptr, 16);
            g_th_back = v > 0x10000ull ? 0x10000ull : (v < 8 ? 8ull : v);
        }
        else if (nt >= 3 && (!strcmp(tok[0], "t") || !strcmp(tok[0], "q")) && g_th_npat < TH_MAX_PAT)
        {
            th_pat &p = g_th_pat[g_th_npat];
            memset(&p, 0, sizeof(p));
            snprintf(p.label, sizeof(p.label), "%s", tok[1]);
            if (tok[0][0] == 'q')
            {
                const unsigned long long v = strtoull(tok[2], nullptr, 16);
                p.w[0] = (uint32_t)v;
                p.w[1] = (uint32_t)(v >> 32);
                p.nw = 2;
                p.align = 8;
            }
            else
            {
                for (int i = 2; i < nt && p.nw < 8; i++)
                    p.w[p.nw++] = (uint32_t)strtoul(tok[i], nullptr, 16);
                p.align = 4;
            }
            if (p.w[0] != 0) /* a zero first word would match everywhere */
                g_th_npat++;
        }
        if (!more)
            break;
        s = e + 1;
    }
    if (!g_th_npat)
    {
        flog(TH_LOG, "thunt: no usable pattern in %s (lines \"t <label> <hex words>\" or \"q <label> <hex value>\")\n",
             TH_FLAG);
        return false;
    }
    memset(g_th_filter, 0, sizeof(g_th_filter));
    for (uint32_t i = 0; i < g_th_npat; i++)
    {
        const uint32_t k = th_fkey(g_th_pat[i].w[0]);
        g_th_filter[k >> 3] |= (uint8_t)(1u << (k & 7));
    }
    return true;
}

static void th_list_maps(void)
{
    g_th_nmaps = 0;
    uint64_t a = 0x10000ull;
    uint64_t total = 0, readable = 0;
    while (g_th_nmaps < TH_MAX_MAPS && a < 0x0000800000000000ull)
    {
        th_vq q;
        memset(&q, 0, sizeof(q));
        if (sceKernelVirtualQuery((const void *)(uintptr_t)a, 1 /* SCE_KERNEL_VQ_FIND_NEXT */, &q, sizeof(q)) != 0)
            break;
        if (q.end <= a || q.end <= q.start)
            break;
        th_map &m = g_th_maps[g_th_nmaps++];
        m.start = q.start;
        m.end = q.end;
        m.prot = q.prot;
        m.mtype = q.mtype;
        m.bits = q.bits;
        memcpy(m.name, q.name, sizeof(m.name));
        m.name[31] = 0;
        total += q.end - q.start;
        a = q.end;
    }
    th_txt("mappings: %u\n", g_th_nmaps);
    for (uint32_t i = 0; i < g_th_nmaps; i++)
    {
        const th_map &m = g_th_maps[i];
        const bool scan = (m.prot & 1) && !(m.prot & 4) && !((m.bits & 8) && !(m.bits & 16));
        if (scan)
            readable += m.end - m.start;
        th_txt("  map %u %#llx-%#llx %llu KiB prot %#x type %d bits %#x %s%s\n", i, (unsigned long long)m.start,
               (unsigned long long)m.end, (unsigned long long)((m.end - m.start) >> 10), (unsigned)m.prot, m.mtype,
               m.bits, m.name, scan ? " SCAN" : "");
    }
    th_txt("mapped %llu MiB, searched %llu MiB\n", (unsigned long long)(total >> 20), (unsigned long long)(readable >> 20));
}

static int32_t th_map_of(uint64_t a)
{
    for (uint32_t i = 0; i < g_th_nmaps; i++)
        if (g_th_maps[i].start <= a && a < g_th_maps[i].end)
            return (int32_t)i;
    return -1;
}

/* the surroundings of a hit into the .bin, clipped to its mapping (still readable: checked again) */
static void th_context(uint32_t kind, uint32_t index, uint64_t a, uint64_t before, uint64_t after)
{
    void *s = nullptr, *e = nullptr;
    uint32_t pr = 0;
    if (sceKernelQueryMemoryProtection((void *)(uintptr_t)a, &s, &e, &pr) != 0 || !(pr & 1) || (pr & 4))
        return;
    uint64_t lo = a - before, hi = a + after;
    if (lo < (uint64_t)(uintptr_t)s || lo > a)
        lo = (uint64_t)(uintptr_t)s;
    if (hi > (uint64_t)(uintptr_t)e)
        hi = (uint64_t)(uintptr_t)e;
    th_rec(kind, index, lo, (const void *)(uintptr_t)lo, hi - lo);
}


static bool th_pass(uint32_t level)
{
    uint64_t wmin = ~0ull, wmax = 0;
    if (level > 0)
    {
        g_th_nwin = 0;
        for (uint32_t i = 0; i < g_th_nhits; i++)
            if (g_th_hits[i].level == level - 1 &&
                !(g_th_nogpu && g_th_hits[i].map >= 0 && (g_th_maps[g_th_hits[i].map].prot & 0x30)))
            {
                const uint64_t a = g_th_hits[i].a;
                th_win w = {a > g_th_back ? a - g_th_back : 0, a + 0x40, i};
                uint32_t j = g_th_nwin++;
                while (j > 0 && g_th_win[j - 1].lo > w.lo)
                {
                    g_th_win[j] = g_th_win[j - 1];
                    j--;
                }
                g_th_win[j] = w;
                if (w.lo < wmin)
                    wmin = w.lo;
                if (w.hi > wmax)
                    wmax = w.hi;
            }
        if (!g_th_nwin)
            return false;
    }
    uint32_t found = 0;
    for (uint32_t mi = 0; mi < g_th_nmaps && !g_th_timeout; mi++)
    {
        const th_map &m = g_th_maps[mi];
        if (!(m.prot & 1) || (m.prot & 4) || ((m.bits & 8) && !(m.bits & 16)))
            continue;
        if (m.end - m.start >= (64ull << 20)) /* a large one: said first, so a fault points at its mapping */
            flog(TH_LOG, "thunt: level %u, map %u %#llx %llu MiB prot %#x type %d %s\n", level, mi,
                 (unsigned long long)m.start, (unsigned long long)((m.end - m.start) >> 20), (unsigned)m.prot, m.mtype,
                 m.name);
        for (uint64_t c = m.start; c < m.end && !g_th_timeout; c += TH_CHUNK)
        {
            if (TSC_NS(g_th_t0, tsc()) > TH_TIME_NS)
            {
                g_th_timeout = true;
                th_txt("TIME LIMIT at level %u, map %u %#llx\n", level, mi, (unsigned long long)c);
                break;
            }
            uint64_t n = m.end - c < TH_CHUNK ? m.end - c : TH_CHUNK;
            void *s = nullptr, *e = nullptr;
            uint32_t pr = 0;
            if (sceKernelQueryMemoryProtection((void *)(uintptr_t)c, &s, &e, &pr) != 0 || !(pr & 1) || (pr & 4) ||
                (uint64_t)(uintptr_t)s > c)
            {
                g_th_chunks_skipped++;
                continue;
            }
            const uint64_t lim = (uint64_t)(uintptr_t)e; /* words of a pattern may run past the chunk, not past this */
            if (c + n > lim)
                n = lim - c;
            g_th_bytes += n;
            if (level == 0)
            {
                const uint32_t *w = (const uint32_t *)(uintptr_t)c;
                const uint64_t nw = n / 4;
                for (uint64_t i = 0; i < nw; i++)
                {
                    const uint32_t v = w[i];
                    const uint32_t k = th_fkey(v);
                    if (!(g_th_filter[k >> 3] & (1u << (k & 7))))
                        continue;
                    const uint64_t a = c + 4 * i;
                    for (uint32_t pi = 0; pi < g_th_npat; pi++)
                    {
                        th_pat &p = g_th_pat[pi];
                        if (p.w[0] != v || (a & (p.align - 1)) || a + 4ull * p.nw > lim)
                            continue;
                        bool ok = true;
                        for (uint32_t j = 1; j < p.nw && ok; j++)
                            ok = w[i + j] == p.w[j];
                        if (!ok || th_mine(a))
                            continue;
                        p.hits++;
                        const bool gpu = (m.prot & 0x30) != 0;
                        if (found < TH_MAX_L0 && g_th_nhits < TH_MAX_HITS && p.kept < TH_MAX_PER_PAT &&
                            !(gpu && p.kept_gpu >= TH_MAX_PER_PAT_GPU))
                        {
                            p.kept++;
                            p.kept_gpu += gpu ? 1u : 0u;
                            g_th_hits[g_th_nhits] = {a, 0, 0, pi, (int32_t)mi};
                            th_context(20, pi, a, 0x800, 0x100);
                            g_th_nhits++;
                            found++;
                        }
                    }
                }
            }
            else
            {
                const uint64_t *q = (const uint64_t *)(uintptr_t)c;
                const uint64_t nq = n / 8;
                for (uint64_t i = 0; i < nq; i++)
                {
                    const uint64_t v = q[i];
                    if (v < wmin || v >= wmax)
                        continue;
                    const uint64_t a = c + 8 * i;
                    /* the window whose hit is nearest at or after the value (the object it points to holds it) */
                    int32_t best = -1;
                    uint64_t bestd = ~0ull;
                    for (uint32_t wi = 0; wi < g_th_nwin; wi++)
                    {
                        const th_win &w = g_th_win[wi];
                        if (w.lo > v)
                            break;
                        if (v >= w.hi)
                            continue;
                        const uint64_t ha = g_th_hits[w.hit].a;
                        if (ha <= a && a < ha + 32) /* the hit's own words */
                            continue;
                        const uint64_t d = ha >= v ? ha - v : (v - ha) + 0x100000ull;
                        if (d < bestd)
                        {
                            bestd = d;
                            best = (int32_t)wi;
                        }
                    }
                    if (best < 0 || th_mine(a))
                        continue;
                    if (found < TH_MAX_PER_LEVEL && g_th_nhits < TH_MAX_HITS)
                    {
                        const uint32_t ph = g_th_win[best].hit;
                        g_th_hits[g_th_nhits] = {a, v, level, ph, (int32_t)mi};
                        th_context(21, level << 24 | ph, a, 0x200, 0x200);
                        g_th_nhits++;
                    }
                    found++;
                }
            }
        }
    }
    th_txt("level %u: %u hit(s)%s\n", level, found,
           found > (level ? TH_MAX_PER_LEVEL : TH_MAX_L0) ? " (only the first ones kept)" : "");
    return found > 0;
}

static void *th_thread(void *arg)
{
    (void)arg;
    g_th_t0 = tsc();
    g_th_bytes = g_th_chunks_skipped = 0;
    g_th_timeout = false;
    g_th_nhits = 0;
    g_th_txt_len = g_th_bin_len = 0;
    if (!g_th_txt)
        g_th_txt = (char *)malloc(TH_TXT_MAX);
    if (!g_th_bin)
        g_th_bin = (uint8_t *)malloc(TH_BIN_MAX);
    if (!g_th_maps)
        g_th_maps = (th_map *)malloc(sizeof(th_map) * TH_MAX_MAPS);
    if (!g_th_txt || !g_th_bin || !g_th_maps || !th_read_file())
    {
        if (!g_th_txt || !g_th_bin || !g_th_maps)
            flog(TH_LOG, "thunt: no memory for the result buffers\n");
        __atomic_store_n(&g_th_state, 2, __ATOMIC_RELEASE);
        return nullptr;
    }
    flog(TH_LOG, "thunt: searching the game's memory for %u pattern(s), %u pointer level(s), back %#llx\n", g_th_npat,
         g_th_levels, (unsigned long long)g_th_back);
    th_txt("thunt: %u pattern(s), %u pointer level(s), back %#llx\n", g_th_npat, g_th_levels,
           (unsigned long long)g_th_back);
    for (uint32_t i = 0; i < g_th_npat; i++)
    {
        th_txt("  pattern %u %s align %u:", i, g_th_pat[i].label, g_th_pat[i].align);
        for (uint32_t j = 0; j < g_th_pat[i].nw; j++)
            th_txt(" %08x", g_th_pat[i].w[j]);
        th_txt("\n");
    }
    th_list_maps();
    for (uint32_t lv = 0; lv <= g_th_levels && !g_th_timeout; lv++)
    {
        const uint64_t t = tsc();
        const bool any = th_pass(lv);
        th_txt("level %u took %llu ms\n", lv, (unsigned long long)(TSC_NS(t, tsc()) / 1000000ull));
        if (!any)
            break;
    }
    for (uint32_t i = 0; i < g_th_npat; i++)
        th_txt("pattern %u %s: %u hit(s), %u kept (%u in GPU-visible memory)\n", i, g_th_pat[i].label,
               g_th_pat[i].hits, g_th_pat[i].kept, g_th_pat[i].kept_gpu);
    th_txt("hits:\n");
    for (uint32_t i = 0; i < g_th_nhits; i++)
    {
        const th_hit &h = g_th_hits[i];
        const th_map *m = h.map >= 0 ? &g_th_maps[h.map] : nullptr;
        if (h.level == 0)
            th_txt("  hit %u L0 %#llx pattern %s", i, (unsigned long long)h.a, g_th_pat[h.parent].label);
        else
            th_txt("  hit %u L%u %#llx = %#llx -> hit %u %+lld", i, h.level, (unsigned long long)h.a,
                   (unsigned long long)h.v, h.parent, (long long)(h.v - g_th_hits[h.parent].a));
        if (m)
            th_txt(" | map %d +%#llx prot %#x type %d bits %#x %s", h.map, (unsigned long long)(h.a - m->start),
                   (unsigned)m->prot, m->mtype, m->bits, m->name);
        if (h.a >= GAME_BASE && h.a < GAME_BASE + 0x10000000ull)
            th_txt(" | eboot +%#llx", (unsigned long long)(h.a - GAME_BASE));
        th_txt("\n");
    }
    th_txt("searched %llu MiB in %llu ms (%llu chunks skipped: no longer readable)%s\n",
           (unsigned long long)(g_th_bytes >> 20), (unsigned long long)(TSC_NS(g_th_t0, tsc()) / 1000000ull),
           (unsigned long long)g_th_chunks_skipped, g_th_timeout ? " - STOPPED AT THE TIME LIMIT" : "");
    dcbp_write(TH_OUT_BIN, g_th_bin, g_th_bin_len);
    dcbp_write(TH_OUT_TXT, g_th_txt, g_th_txt_len);
    flog(TH_LOG, "thunt: done - %u hit(s) in all, %llu MiB searched in %llu ms%s; wrote %s and %s\n", g_th_nhits,
         (unsigned long long)(g_th_bytes >> 20), (unsigned long long)(TSC_NS(g_th_t0, tsc()) / 1000000ull),
         g_th_timeout ? " (time limit)" : "", TH_OUT_TXT, TH_OUT_BIN);
    __atomic_store_n(&g_th_state, 2, __ATOMIC_RELEASE);
    return nullptr;
}

/* the worker (dcbp_poll): a search per /data/ps5-fg/switches/thunt.txt */
static void thunt_poll(void)
{
    const int st = __atomic_load_n(&g_th_state, __ATOMIC_ACQUIRE);
    if (st == 0 && sw_on(TH_FLAG))
    {
        if (!sceKernelVirtualQuery || !sceKernelQueryMemoryProtection)
        {
            flog(TH_LOG, "thunt: sceKernelVirtualQuery / sceKernelQueryMemoryProtection not resolved - no search\n");
            (void)unlink(TH_FLAG);
            __atomic_store_n(&g_th_state, 2, __ATOMIC_RELEASE);
            return;
        }
        __atomic_store_n(&g_th_state, 1, __ATOMIC_RELEASE);
        pthread_attr_t attr;
        pthread_t th = {};
        bool ok = false;
        if (!g_th_stack)
        {
            void *stk = nullptr;
            if (posix_memalign(&stk, 0x4000, TH_STACK_BYTES) == 0)
                g_th_stack = (uint8_t *)stk;
        }
        if (g_th_stack && pthread_attr_init(&attr) == 0)
        {
            if (pthread_attr_setstack(&attr, g_th_stack, TH_STACK_BYTES) == 0)
                ok = pthread_create(&th, &attr, th_thread, nullptr) == 0;
            pthread_attr_destroy(&attr);
        }
        if (!ok)
        {
            flog(TH_LOG, "thunt: the search thread could not be started\n");
            (void)unlink(TH_FLAG);
            __atomic_store_n(&g_th_state, 2, __ATOMIC_RELEASE);
        }
    }
    else if (st == 2 && !sw_on(TH_FLAG))
        __atomic_store_n(&g_th_state, 0, __ATOMIC_RELEASE);
}
