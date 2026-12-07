/* ---- the FM radio mod (mastersword64/GTA6-FM, GPL-3.0; 2026-12-07): its overlay and its pad through the block its
 * payload looks for. The radio's payload draws its own panel and a now-playing widget, and shows them through a fork
 * of this module: the fork keeps a block in the game's free .bss at eboot +0xe7c5800 (between mv_pub at +0xe7c5500 and
 * reg_shared at +0xe7c6000) with two buffers in the game's memory for its pictures, the pad's buttons, and where its
 * picture goes. The same block here, in the radio's layout (its src/player/fm_bridge.h), so it works with this build:
 *  - only when /data/gta6-fm exists at bring-up (the radio makes it on its first run): ~10 MiB more from the driver's
 *    pool. Without the folder nothing is allocated and nothing is written to the game's memory.
 *  - its picture: up to 4 x 8 tiles (512 x 1024) in the display buffers' tile order, premultiplied 8-bit sRGB, as
 *    10-bit codes in a 2:10:10:10 word (fm_hdr 1) or RGBA8 (fm_hdr 0), and an alpha byte per texel. The menu thread
 *    converts it into the display's own format (md_convert_fm: PQ in HDR, as our menu) when it changes; the present
 *    thread blends that like the menu - as the last layer, so ours stay on top where they meet.
 *  - its descriptor is checked first: it must name one of our two buffers and fit on the screen.
 *  - the pad: the buttons of all handles at every read, and whether our menu is open. While the radio's panel is open
 *    (and it still draws: it redraws ten times a second) the game gets no buttons, as with our menu. ---- */
#define FM_BRIDGE_ADDR (GAME_BASE + 0xe7c5800ull)
#define FM_BRIDGE_MAGIC 0x4742444d46365347ull /* "GS6FMDBG" */
#define FM_LAYER_MAGIC 0x5259414c4d465347ull  /* "GSFMLAYR" */
#define FM_DIR "/data/gta6-fm"
#define FM_MAX_TW 4u
#define FM_MAX_TH 8u
#define FM_COL_BYTES ((size_t)FM_MAX_TW * FM_MAX_TH * MD_TILE_TEXELS * 4u)
#define FM_ALPHA_BYTES ((size_t)FM_MAX_TW * FM_MAX_TH * MD_TILE_TEXELS)
#define FM_BUF_BYTES (FM_COL_BYTES + FM_ALPHA_BYTES) /* one of the radio's buffers: colour, then alpha */
#define FM_SCREEN_TH ((uint32_t)(MENU_FRAME_BYTES / 65536u / MD_BUF_TPR)) /* 17 tile rows */
#define FM_LOG "/data/ps5-fg/logs/ps5-worker.txt"
struct fm_bridge
{
    uint64_t magic;          /* FM_BRIDGE_MAGIC once this side has set the block up */
    uint32_t mvfg_menu_open; /* 1 while our menu shows */
    uint32_t pad_buttons;    /* the buttons of all pad handles, every read */
    uint64_t pad_seq;        /* +1 every read */
    uint64_t buf_va[2];      /* the radio's two buffers (game-process addresses) */
    uint64_t buf_bytes;      /* FM_BUF_BYTES */
    /* the radio's: */
    uint64_t fm_magic;     /* FM_LAYER_MAGIC when the rest is valid */
    uint32_t fm_tx0, fm_ty0; /* its first tile in the display buffer (30 x 17 tiles) */
    uint32_t fm_tw, fm_th;   /* its tile counts */
    uint64_t fm_col_va;      /* one of buf_va[] */
    uint64_t fm_alpha_va;    /* fm_col_va + FM_COL_BYTES */
    float fm_alpha;          /* unused (1.0) */
    uint32_t fm_hdr;         /* 1: 2:10:10:10 words, 0: RGBA8 */
    uint32_t fm_active;      /* 1: show it */
    uint32_t fm_menu_open;   /* 1: its panel is open - the game should get no buttons */
    uint64_t fm_seq;         /* +1 each picture */
};
static_assert(sizeof(fm_bridge) == 112 && __builtin_offsetof(fm_bridge, fm_magic) == 48 &&
                  __builtin_offsetof(fm_bridge, fm_seq) == 104,
              "the radio's fm_bridge.h layout");

static volatile fm_bridge *g_fmb = nullptr; /* set once the block is up */
static uint8_t *g_fm_buf[2] = {};
static menu_pic g_fpic = {nullptr, {}, {}, {}, -1, -1}; /* its picture in our display format (no canvas) */
static uint32_t g_fm_geo[2][4] = {};                     /* each picture's tx0, ty0, tw, th */
static uint64_t g_fm_seen_seq = 0, g_fm_seen_t = 0;      /* the pad hook's: the radio's last new picture */
static uint64_t g_fm_pictures = 0, g_fm_masked = 0;

/* bring-up (lsfg_test.cpp, after menu_alloc_vma): the radio's two buffers and our two pictures, then the block */
static void fm_alloc_vma(VmaAllocator allocator)
{
    struct stat st;
    if (stat(FM_DIR, &st) != 0 || !S_ISDIR(st.st_mode))
        return; /* no radio on this console */
    const size_t bytes = 2u * FM_BUF_BYTES + 2u * FM_COL_BYTES + 2u * FM_ALPHA_BYTES + 64u;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VmaAllocationInfo info = {};
    const VkResult r = allocator ? vmaCreateBuffer(allocator, &bci, &aci, &buffer, &alloc, &info) : VK_ERROR_UNKNOWN;
    void *mem = r == VK_SUCCESS ? info.pMappedData : nullptr;
    const char *from = "the driver's pool";
    if (!mem)
        mem = aligned_alloc(64, bytes), from = "direct memory";
    if (!mem)
    {
        flog(FM_LOG, "fm radio: %s found, but no memory for its pictures (%zu KiB, pool %d) - not shown\n", FM_DIR,
             bytes >> 10, (int)r);
        return;
    }
    uint8_t *p = (uint8_t *)(((uintptr_t)mem + 63u) & ~(uintptr_t)63u);
    g_fm_buf[0] = p, p += FM_BUF_BYTES;
    g_fm_buf[1] = p, p += FM_BUF_BYTES;
    g_fpic.col[0] = (uint32_t *)p, p += FM_COL_BYTES;
    g_fpic.col[1] = (uint32_t *)p, p += FM_COL_BYTES;
    g_fpic.alpha[0] = p, p += FM_ALPHA_BYTES;
    g_fpic.alpha[1] = p;
    volatile fm_bridge *b = (volatile fm_bridge *)(uintptr_t)FM_BRIDGE_ADDR;
    memset((void *)b, 0, sizeof(fm_bridge));
    b->buf_va[0] = (uint64_t)(uintptr_t)g_fm_buf[0];
    b->buf_va[1] = (uint64_t)(uintptr_t)g_fm_buf[1];
    b->buf_bytes = FM_BUF_BYTES;
    __atomic_store_n(&b->magic, FM_BRIDGE_MAGIC, __ATOMIC_RELEASE); /* last: the radio starts from it */
    g_fmb = b;
    flog(FM_LOG, "fm radio: fm_bridge at %#llx, buffers %p / %p (%zu KiB from %s) - its overlay and pad are on\n",
         (unsigned long long)FM_BRIDGE_ADDR, (void *)g_fm_buf[0], (void *)g_fm_buf[1], bytes >> 10, from);
}

/* the pad hook, under g_mpad_lock: the buttons out; true while the radio's panel is open and still drawn */
static bool fm_pad(uint32_t buttons, bool menu_open, uint64_t now)
{
    volatile fm_bridge *f = g_fmb;
    if (!f)
        return false;
    f->pad_buttons = buttons;
    f->mvfg_menu_open = menu_open ? 1u : 0u;
    f->pad_seq = f->pad_seq + 1u;
    const uint64_t seq = f->fm_seq;
    if (seq != g_fm_seen_seq)
        g_fm_seen_seq = seq, g_fm_seen_t = now;
    /* a radio that stopped (its panel left open) gives the pad back after a second */
    const bool open = f->fm_menu_open == 1u && g_fm_seen_t && g_fm_seen_t <= now && TSC_NS(g_fm_seen_t, now) < 1000000000ull;
    if (open)
        g_fm_masked++;
    return open;
}

/* the present thread: is there a picture of the radio's to blend? */
static bool fm_shown(void)
{
    return g_fmb && __atomic_load_n(&g_fpic.front, __ATOMIC_SEQ_CST) >= 0;
}

/* the menu thread, every pass: convert the radio's newest picture when it (or the display's format) changed */
static void fm_update(bool hdr)
{
    volatile fm_bridge *f = g_fmb;
    if (!f)
        return;
    static uint64_t done_seq = 0;
    static int done_hdr = -1, bad = 0;
    if (f->fm_magic != FM_LAYER_MAGIC || f->fm_active != 1u)
    {
        pic_hide(g_fpic);
        done_hdr = -1;
        return;
    }
    const uint64_t seq = f->fm_seq;
    if (seq == done_seq && (int)hdr == done_hdr)
        return;
    const uint64_t col_va = f->fm_col_va, alpha_va = f->fm_alpha_va;
    const uint32_t tx0 = f->fm_tx0, ty0 = f->fm_ty0, tw = f->fm_tw, th = f->fm_th, wide = f->fm_hdr;
    const int k = col_va == (uint64_t)(uintptr_t)g_fm_buf[0] ? 0 : col_va == (uint64_t)(uintptr_t)g_fm_buf[1] ? 1 : -1;
    const bool ok = k >= 0 && alpha_va == col_va + FM_COL_BYTES && tw >= 1u && tw <= FM_MAX_TW && th >= 1u &&
                    th <= FM_MAX_TH && tx0 < MD_BUF_TPR && tx0 + tw <= MD_BUF_TPR && ty0 < FM_SCREEN_TH &&
                    ty0 + th <= FM_SCREEN_TH && wide <= 1u;
    done_seq = seq, done_hdr = (int)hdr;
    if (!ok)
    {
        pic_hide(g_fpic);
        if (bad++ < 3)
            flog(FM_LOG, "fm radio: picture %llu not shown - col %#llx alpha %#llx, tiles %u,%u %ux%u, format %u\n",
                 (unsigned long long)seq, (unsigned long long)col_va, (unsigned long long)alpha_va, tx0, ty0, tw, th,
                 wide);
        return;
    }
    const uint64_t t0 = tsc();
    const int back = pic_back(g_fpic);
    md_convert_fm((const uint32_t *)g_fm_buf[k], g_fm_buf[k] + FM_COL_BYTES, (size_t)tw * th * MD_TILE_TEXELS, wide == 1u,
                  g_fpic.col[back], g_fpic.alpha[back], hdr);
    g_fm_geo[back][0] = tx0, g_fm_geo[back][1] = ty0, g_fm_geo[back][2] = tw, g_fm_geo[back][3] = th;
    pic_publish(g_fpic, back, hdr);
    if (g_fm_pictures++ < 3)
        flog(FM_LOG, "fm radio: picture %llu shown (tiles %u,%u %ux%u, %s in, %s out, %llu us)\n", (unsigned long long)seq,
             tx0, ty0, tw, th, wide ? "10-bit" : "RGBA8", hdr ? "HDR" : "SDR",
             (unsigned long long)(TSC_NS(t0, tsc()) / 1000ull));
}
