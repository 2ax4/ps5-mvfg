/* menu.inc - the in-game menu (loop_label_inline.inc). Idea after LPZ Framegen's menu (Lilpez, GPL-3.0); written for
 * this project. Its look and compositing are menu_draw.h (previewed on a PC with menu_preview.py).
 *
 * Open / close: hold L1 + R1 and click the touchpad. In the menu: Up / Down select, Left / Right / Cross change,
 * Circle closes. While it is open (and while the shortcut's buttons stay held) the game gets a neutral pad.
 *
 * Input: the game's scePadReadState GOT slot (eboot+0xa3ea780, libScePad NID YndgXqQVV7c) points to menu_pad_hook,
 * which calls the original and runs the menu on the buttons - on the game's input thread, memory only. The menu only
 * opens while our loop is putting frames on screen (a frame in the last 0.3 s), so it can never be open unseen.
 * Settings: every item is one of the /data/ps5-fg-* switches the module already reads; the worker writes them
 * (menu_poll, from poll_live_switches), so they apply live and stay for the next launch.
 * Drawing: a low-priority thread renders the menu when something on it changes (md_render, ~20-40 ms) and converts it
 * into the display format (md_convert) in one of two buffers; the present thread blends the finished one into every
 * frame it shows, during the copy show() makes anyway (md_copy_frame: the region's 88 tiles blended, the rest copied).
 * Memory: ~25 MiB of CPU-mapped memory from the driver's pool, taken at bring-up (menu_alloc_vma, lsfg_test.cpp) - the
 * module's own direct-memory heap gets no chunks late in the game (2026-11-30: 79 tries, 0 chunks); direct memory at the
 * first opening is only the fallback. */
#include "menu_draw.h"
#define G6_HAS_MENU 1 /* lsfg_test.cpp: give the menu its memory at bring-up */

#define MENU_PAD_GOT (GAME_BASE + 0xa3ea780ull) /* scePadReadState */
#define MB_OPTIONS 0x8u
#define MB_UP 0x10u
#define MB_RIGHT 0x20u
#define MB_DOWN 0x40u
#define MB_LEFT 0x80u
#define MB_L1 0x400u
#define MB_R1 0x800u
#define MB_CIRCLE 0x2000u
#define MB_CROSS 0x4000u
#define MB_TOUCHPAD 0x100000u
#define MENU_COMBO (MB_L1 | MB_R1 | MB_TOUCHPAD)
#define MENU_FRAME_BYTES (3840ull * 2176ull * 4ull) /* the layout menu_draw.h places its region in */

static volatile int g_mval[MI_COUNT] = {};
static volatile int g_pval[PI_COUNT] = {}; /* the game patches page */
static volatile bool g_menu_open = false;
static volatile int g_menu_page = 0;
static volatile int g_menu_sel = 0;
static volatile uint32_t g_menu_change = 1; /* bumped on every visible change (the menu is drawn again) */
static volatile uint32_t g_menu_values = 0; /* bumped on every value change (the worker writes the switches) */
static uint32_t g_menu_values_applied = 0;
static bool g_menu_was_open = false;
static uint64_t g_menu_orig_pad = 0;
static int g_menu_hook_rc = -1; /* 0 = hooked */
static volatile uint64_t g_menu_pad_calls = 0, g_menu_masked = 0, g_menu_opens = 0;
static volatile uint64_t g_menu_last_show = 0; /* tsc of the last frame show() put on screen that could carry it */
static uint64_t g_menu_install_t = 0;
static bool g_menu_pad_logged = false;

/* input state (game thread). The game reads more than one pad handle a frame (2026-11-30: ~77 reads a second at
 * 40 fps): presses taken read-to-read across handles fired on nearly every read (the selection raced, the shortcut
 * toggled the menu on and off while held). So each handle keeps its last buttons and the menu works on all of them
 * together (a handle not read for 0.1 s drops out). */
#define MPAD_MAX 8
struct mpad_slot
{
    int32_t handle;
    uint32_t b;
    uint64_t t, reads;
};
static mpad_slot g_mpads[MPAD_MAX];
static int g_mnpads = 0;
static volatile int g_mpad_lock = 0;
static uint32_t g_mpad_prev = 0; /* the handles' buttons together, at the previous read */
static uint64_t g_mpad_repeat_t = 0;
static bool g_mpad_hold = false; /* the shortcut toggled: the game gets nothing until its buttons are released */

static bool flag_on(const char *name)
{
    char p[64];
    snprintf(p, sizeof(p), "/data/ps5-fg-%s", name);
    struct stat st;
    return stat(p, &st) == 0;
}
static void flag_set(const char *name, bool on)
{
    char p[64];
    snprintf(p, sizeof(p), "/data/ps5-fg-%s", name);
    if (on)
        (void)mkdir(p, 0777);
    else if (rmdir(p) != 0)
        (void)unlink(p); /* a file switch */
}

/* the items' values from the switches as they are */
static void menu_read_switches(void)
{
    g_mval[MI_GEN] = flag_on("gens0") ? 2 : flag_on("gens1") ? 1 : 0;
    g_mval[MI_ENGINE] = flag_on("mvfg") ? 0 : 1;
    g_mval[MI_HUDBOX] = flag_on("huddetect") ? 1 : 0;
    g_mval[MI_STALE] = flag_on("nostale") ? 1 : 0;
    g_mval[MI_CUT] = flag_on("nocut") ? 1 : 0;
    g_mval[MI_HUDRECT] = flag_on("nohudmask") ? 1 : 0;
    g_mval[MI_LSFGHDR] = flag_on("lsfg-hdr") ? 1 : 0;
    g_mval[MI_FLOW] = flag_on("flow100") ? 3 : flag_on("flow75") ? 2 : flag_on("flow50") ? 1 : 0;
    g_pval[PI_FPS] = flag_on("patch-fps-unlock") ? 1 : flag_on("patch-fps-40") ? 2 : flag_on("patch-fps-full") ? 3 : 0;
    g_pval[PI_120HZ] = flag_on("patch-120hz") ? 1 : 0;
    g_pval[PI_BLUR] = flag_on("patch-noblur") ? 1 : 0;
    g_pval[PI_PSSR] = flag_on("patch-pssr-off") ? 1 : 0;
    g_pval[PI_FPSCOUNTER] = flag_on("patch-fpscounter") ? 1 : 0;
    g_pval[PI_GPUMEM] = flag_on("patch-gpumem") ? 1 : 0;
}
/* the worker: the switches from the items' values */
static void menu_write_switches(void)
{
    flag_set("gens0", g_mval[MI_GEN] == 2);
    flag_set("gens1", g_mval[MI_GEN] == 1);
    flag_set("mvfg", g_mval[MI_ENGINE] == 0);
    flag_set("huddetect", g_mval[MI_HUDBOX] == 1);
    flag_set("nostale", g_mval[MI_STALE] == 1);
    flag_set("nocut", g_mval[MI_CUT] == 1);
    flag_set("nohudmask", g_mval[MI_HUDRECT] == 1);
    flag_set("lsfg-hdr", g_mval[MI_LSFGHDR] == 1);
    flag_set("flow50", g_mval[MI_FLOW] == 1);
    flag_set("flow75", g_mval[MI_FLOW] == 2);
    flag_set("flow100", g_mval[MI_FLOW] == 3);
    /* the game patches: the one payload applies them at the next launch (native/one/patches.inc) */
    flag_set("patch-fps-unlock", g_pval[PI_FPS] == 1);
    flag_set("patch-fps-40", g_pval[PI_FPS] == 2);
    flag_set("patch-fps-full", g_pval[PI_FPS] == 3);
    flag_set("patch-120hz", g_pval[PI_120HZ] == 1);
    flag_set("patch-noblur", g_pval[PI_BLUR] == 1);
    flag_set("patch-pssr-off", g_pval[PI_PSSR] == 1);
    flag_set("patch-fpscounter", g_pval[PI_FPSCOUNTER] == 1);
    flag_set("patch-gpumem", g_pval[PI_GPUMEM] == 1);
}

/* ---- 120 Hz output without the PS Patch System: the call its "120 Hz forced" makes (ps-patch-system,
 * host/shellcode/user_videoout_120hz.cpp: IsOutputSupported(handle, 15) > 0, then ConfigureOutput(handle, 15), after
 * the game's sceVideoOutOpen and before each RegisterBuffers). Ours comes later: at bring-up, right before the refresh
 * is measured, and from the menu at once - whether that late call takes is what the logs say. Its error text suggests
 * the PS Patch System may also patch ShellCore for it; IsOutputSupported's answer shows that. ---- */
extern "C" int32_t sceVideoOutIsOutputSupported(int32_t handle, uint32_t request, const void *, const void *,
                                                const void *);
extern "C" int32_t sceVideoOutConfigureOutput(int32_t handle, uint32_t request, const void *, const void *, const void *);
#define MENU_OUT_120HZ 15u
static int32_t g_hz_handle = -1;
static uint64_t g_hz_remeasure_t = 0;
static int g_hz_applied = 0; /* the menu value it was last applied for */
static void measure_refresh(int32_t handle); /* loop_label_inline.inc */
/* query, and configure when asked; true when the output was configured */
static bool menu_hz_apply(int32_t handle, bool configure, const char *when)
{
    const int32_t sup = sceVideoOutIsOutputSupported(handle, MENU_OUT_120HZ, nullptr, nullptr, nullptr);
    if (!configure)
    {
        flog("/data/ps5-worker.txt", "120 Hz output (%s): IsOutputSupported(%d, 15) = %#x (AUTO: not configured)\n",
             when, (int)handle, (unsigned)sup);
        return false;
    }
    if (sup <= 0)
    {
        flog("/data/ps5-worker.txt",
             "120 Hz output (%s): IsOutputSupported(%d, 15) = %#x -> not offered (the screen, or ShellCore refuses)\n",
             when, (int)handle, (unsigned)sup);
        return false;
    }
    const int32_t cfg = sceVideoOutConfigureOutput(handle, MENU_OUT_120HZ, nullptr, nullptr, nullptr);
    flog("/data/ps5-worker.txt", "120 Hz output (%s): IsOutputSupported(%d, 15) = %#x -> ConfigureOutput = %#x%s\n",
         when, (int)handle, (unsigned)sup, (unsigned)cfg, cfg == 0 ? " (ok)" : "");
    return cfg == 0;
}
/* bring-up (lsfg_test.cpp), before measure_refresh: always the query (the probe), the call when switched on */
static void menu_hz_bringup(int32_t handle)
{
    g_hz_handle = handle;
    const bool want = flag_on("patch-120hz");
    g_hz_applied = want ? 1 : 0;
    if (menu_hz_apply(handle, want, "bring-up"))
    {
        usleep(1500000); /* let the output settle before the refresh is measured */
        g_hz_remeasure_t = tsc() + NS_TO_TSC(5000000000ull); /* and once more later, in case it took longer */
    }
}

static bool menu_hdr_now(void)
{
#if G6_MVFG
    return g_fg_hdr;
#else
    return false;
#endif
}

/* ---- the game's scePadReadState, through us ---- */
typedef int32_t (*pad_read_fn)(int32_t, void *);
static uint64_t g_mbtn_seen[31]; /* each button: the last read it was down at */
static void menu_input(uint32_t b, uint64_t now)
{
    /* a press: down now and not down at any read in the last 50 ms (an empty read in between is not a release) */
    uint32_t pressed = 0, recent = 0;
    for (int i = 0; i < 31; i++)
    {
        const uint32_t bit = 1u << i;
        const uint64_t seen = g_mbtn_seen[i];
        const bool was = seen && seen <= now && TSC_NS(seen, now) < 50000000ull;
        if (b & bit)
        {
            if (!was)
                pressed |= bit;
            g_mbtn_seen[i] = now;
            recent |= bit;
        }
        else if (was)
            recent |= bit;
    }
    g_mpad_prev = b;
    const uint64_t last = g_menu_last_show;
    const bool live = last && (now < last || TSC_NS(last, now) < 300000000ull);
    if (!live) /* our loop is not on screen (stopped, or not a layout the menu fits): no menu */
    {
        if (g_menu_open)
            g_menu_open = false, g_menu_change++;
        g_mpad_hold = false;
        return;
    }
    /* the shortcut: the press that completes L1 + R1 + touchpad toggles the menu */
    if ((b & MENU_COMBO) == MENU_COMBO && (pressed & MENU_COMBO))
    {
        g_menu_open = !g_menu_open;
        if (g_menu_open)
        {
            g_menu_page = 0, g_menu_sel = 0;
            g_menu_opens++;
        }
        g_menu_change++;
        g_mpad_hold = true;
        return;
    }
    if (g_mpad_hold && !(recent & MENU_COMBO))
        g_mpad_hold = false;
    if (!g_menu_open || g_mpad_hold)
        return;
    uint32_t nav = pressed;
    if (b & (MB_UP | MB_DOWN)) /* held up / down repeats */
    {
        if (pressed & (MB_UP | MB_DOWN))
            g_mpad_repeat_t = now + NS_TO_TSC(350000000ull);
        else if (now >= g_mpad_repeat_t)
        {
            nav |= b & (MB_UP | MB_DOWN);
            g_mpad_repeat_t = now + NS_TO_TSC(120000000ull);
        }
    }
    int count = 0;
    const md_item *items = md_page_items(g_menu_page, &count);
    volatile int *vals = g_menu_page ? g_pval : g_mval;
    if (nav & MB_UP)
        g_menu_sel = (g_menu_sel + count - 1) % count, g_menu_change++;
    if (nav & MB_DOWN)
        g_menu_sel = (g_menu_sel + 1) % count, g_menu_change++;
    const int s = g_menu_sel;
    if (pressed & MB_CIRCLE) /* back a page, or close */
    {
        if (g_menu_page)
            g_menu_page = 0, g_menu_sel = MI_PATCHES;
        else
            g_menu_open = false;
        g_menu_change++;
        return;
    }
    if (!items[s].nvals) /* the action rows */
    {
        if (!g_menu_page && s == MI_PATCHES && (pressed & (MB_CROSS | MB_RIGHT)))
            g_menu_page = 1, g_menu_sel = 0, g_menu_change++;
        else if (!g_menu_page && s == MI_CLOSE && (pressed & MB_CROSS))
            g_menu_open = false, g_menu_change++;
        else if (g_menu_page && s == PI_BACK && (pressed & (MB_CROSS | MB_LEFT)))
            g_menu_page = 0, g_menu_sel = MI_PATCHES, g_menu_change++;
        return;
    }
    const int d = (pressed & (MB_RIGHT | MB_CROSS)) ? 1 : (pressed & MB_LEFT) ? -1 : 0;
    if (d)
    {
        const int n = items[s].nvals;
        vals[s] = (vals[s] + n + d) % n;
        g_menu_values++;
        g_menu_change++;
    }
}
/* this handle's buttons in, all handles' buttons out (those read in the last 0.1 s) */
static uint32_t menu_pad_merge(int32_t handle, uint32_t b, uint64_t now)
{
    mpad_slot *s = nullptr;
    for (int i = 0; i < g_mnpads && !s; i++)
        if (g_mpads[i].handle == handle)
            s = &g_mpads[i];
    if (!s)
    {
        s = &g_mpads[g_mnpads < MPAD_MAX ? g_mnpads++ : MPAD_MAX - 1];
        s->handle = handle, s->reads = 0;
    }
    s->b = b, s->t = now, s->reads++;
    uint32_t all = 0;
    for (int i = 0; i < g_mnpads; i++)
        if (g_mpads[i].t <= now && TSC_NS(g_mpads[i].t, now) < 100000000ull)
            all |= g_mpads[i].b;
    return all;
}
static int32_t menu_pad_hook(int32_t handle, void *data)
{
    const int32_t rc = ((pad_read_fn)(uintptr_t)g_menu_orig_pad)(handle, data);
    g_menu_pad_calls++;
    if (rc != 0 || !data)
        return rc;
    uint8_t *d = (uint8_t *)data;
    const uint32_t own = *(const uint32_t *)d;
    while (__atomic_exchange_n(&g_mpad_lock, 1, __ATOMIC_ACQUIRE)) /* in case the game reads from two threads */
        __asm__ volatile("pause");
    const uint64_t now = tsc();
    const uint32_t b = menu_pad_merge(handle, own & 0x7fffffffu, now);
    menu_input(b, now);
    const bool mask = g_menu_open || g_mpad_hold || (b & MENU_COMBO) == MENU_COMBO;
    __atomic_store_n(&g_mpad_lock, 0, __ATOMIC_RELEASE);
    if (mask)
    {
        *(uint32_t *)d = own & 0x80000000u; /* no buttons (the top bit is not a button) */
        d[4] = d[5] = d[6] = d[7] = 0x80; /* sticks centred */
        d[8] = d[9] = 0;                  /* triggers released */
        d[52] = 0;                        /* ScePadData.touchData.touchNum: no touches */
        g_menu_masked++;
    }
    return rc;
}

/* ---- the pictures: rendered on the menu thread, blended by the present thread ---- */
static uint16_t *g_mcv = nullptr;             /* the canvas (md_render) */
static uint32_t *g_mcol[2] = {};              /* two finished pictures in the display format (md_convert) */
static uint8_t *g_malpha[2] = {};
static volatile bool g_mpic_hdr[2] = {};      /* the format each was converted to */
static volatile int g_mfront = -1;            /* the picture to show (-1: none yet) */
static volatile int g_mreading = -1;          /* the picture the present thread is blending from */
static volatile int g_mstat_real = -1, g_mstat_gen = -1; /* the status chips (fps; -1 measuring) */
static volatile uint32_t g_mstat_seq = 0;
static uint64_t g_mstat_t = 0, g_mstat_real0 = 0, g_mstat_gen0 = 0;
static int g_mthread_rc = -99;
static bool g_malloc_failed = false;
static uint64_t g_mrenders = 0, g_mblends = 0;

#define MENU_CV_BYTES ((size_t)MD_W * MD_H * 8u)
#define MENU_COL_BYTES ((size_t)MD_TILES * MD_TILE_TEXELS * 4u)
#define MENU_ALPHA_BYTES ((size_t)MD_TILES * MD_TILE_TEXELS)
#define MENU_MEM_BYTES (MENU_CV_BYTES + 2u * MENU_COL_BYTES + 2u * MENU_ALPHA_BYTES + 64u)
/* the canvas and both pictures out of one block (every part a multiple of 64 bytes) */
static void menu_carve(void *mem)
{
    uint8_t *p = (uint8_t *)(((uintptr_t)mem + 63u) & ~(uintptr_t)63u);
    g_mcol[0] = (uint32_t *)(p + MENU_CV_BYTES);
    g_mcol[1] = (uint32_t *)(p + MENU_CV_BYTES + MENU_COL_BYTES);
    g_malpha[0] = p + MENU_CV_BYTES + 2u * MENU_COL_BYTES;
    g_malpha[1] = g_malpha[0] + MENU_ALPHA_BYTES;
    __atomic_store_n(&g_mcv, (uint16_t *)p, __ATOMIC_RELEASE); /* last: the menu thread starts from it */
}
/* bring-up (lsfg_test.cpp, its own thread, right after mvfg_init - the allocator is externally synchronized): the
 * memory from the driver's pool, CPU-mapped like LSFG's frame images (which show() reads at full speed) */
static void menu_alloc_vma(VmaAllocator allocator)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = MENU_MEM_BYTES;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VmaAllocationInfo info = {};
    const VkResult r = allocator ? vmaCreateBuffer(allocator, &bci, &aci, &buffer, &alloc, &info) : VK_ERROR_UNKNOWN;
    if (r == VK_SUCCESS && info.pMappedData)
        menu_carve(info.pMappedData);
    flog("/data/ps5-worker.txt", "menu: %llu KiB from the driver's pool -> %d (mapped %p)\n",
         (unsigned long long)(MENU_MEM_BYTES >> 10), (int)r, info.pMappedData);
}
/* the menu thread, at the first opening, only if bring-up had no memory for it: direct memory */
static bool menu_alloc(void)
{
    void *mem = aligned_alloc(64, MENU_MEM_BYTES);
    if (!mem)
        return false;
    menu_carve(mem);
    return true;
}

static void *menu_thread(void *arg)
{
    (void)arg;
    uint32_t drawn_change = 0, drawn_stat = 0;
    int drawn_hdr = -1;
    for (;;)
    {
        if (!g_menu_open)
        {
            if (__atomic_load_n(&g_mfront, __ATOMIC_SEQ_CST) >= 0)
                __atomic_store_n(&g_mfront, -1, __ATOMIC_SEQ_CST); /* the next opening starts from a fresh picture */
            drawn_hdr = -1;
            usleep(20000);
            continue;
        }
        if (!__atomic_load_n(&g_mcv, __ATOMIC_ACQUIRE))
        {
            const bool first = !g_malloc_failed;
            const bool ok = first && menu_alloc();
            if (first) /* one line, not one per opening */
                flog("/data/ps5-worker.txt", "menu: picture buffers %s\n",
                     ok ? "from direct memory" : "NOT allocated (no pool memory at bring-up, no direct memory): menu off");
            if (!ok)
            {
                g_malloc_failed = true;
                g_menu_open = false;
                g_menu_change++;
                continue;
            }
        }
        const bool hdr = menu_hdr_now();
        const uint32_t ch = g_menu_change, st = g_mstat_seq;
        if (__atomic_load_n(&g_mfront, __ATOMIC_SEQ_CST) >= 0 && ch == drawn_change && st == drawn_stat &&
            (int)hdr == drawn_hdr)
        {
            usleep(4000);
            continue;
        }
        md_view v = {};
        v.page = g_menu_page;
        v.sel = g_menu_sel;
        int count = 0;
        (void)md_page_items(v.page, &count);
        for (int i = 0; i < count; i++)
            v.vals[i] = v.page ? g_pval[i] : g_mval[i];
        v.real_fps = g_mstat_real, v.gen_fps = g_mstat_gen;
        v.hdr = hdr;
        const uint64_t t0 = tsc();
        md_render(g_mcv, v);
        const uint64_t t1 = tsc();
        /* the other picture than the one on screen, once the present thread is not blending from it */
        const int back = __atomic_load_n(&g_mfront, __ATOMIC_SEQ_CST) == 0 ? 1 : 0;
        while (__atomic_load_n(&g_mreading, __ATOMIC_SEQ_CST) == back)
            usleep(200);
        md_convert(g_mcv, g_mcol[back], g_malpha[back], hdr);
        g_mpic_hdr[back] = hdr;
        __atomic_store_n(&g_mfront, back, __ATOMIC_SEQ_CST);
        const uint64_t t2 = tsc();
        drawn_change = ch, drawn_stat = st, drawn_hdr = hdr;
        if (g_mrenders++ < 3)
            flog("/data/ps5-worker.txt", "menu: picture %llu (%s): render %llu ms, convert %llu ms\n",
                 (unsigned long long)g_mrenders, hdr ? "HDR" : "SDR", (unsigned long long)(TSC_NS(t0, t1) / 1000000ull),
                 (unsigned long long)(TSC_NS(t1, t2) / 1000000ull));
    }
    return nullptr;
}

/* the present thread (show()): the frame into our display buffer - with the menu blended in while it is open */
static void menu_frame_copy(void *dst, const void *src, size_t bytes, bool gpu_src)
{
    if (bytes != MENU_FRAME_BYTES)
    {
        frame_copy(dst, src, bytes, gpu_src);
        return;
    }
    g_menu_last_show = tsc();
    if (!g_menu_open)
    {
        frame_copy(dst, src, bytes, gpu_src);
        return;
    }
    int f = __atomic_load_n(&g_mfront, __ATOMIC_SEQ_CST);
    for (;;) /* claim the picture, then make sure it is still the one to show (the menu thread may have swapped) */
    {
        __atomic_store_n(&g_mreading, f, __ATOMIC_SEQ_CST);
        const int f2 = __atomic_load_n(&g_mfront, __ATOMIC_SEQ_CST);
        if (f2 == f)
            break;
        f = f2;
    }
    if (f < 0 || g_mpic_hdr[f] != menu_hdr_now())
    {
        __atomic_store_n(&g_mreading, -1, __ATOMIC_SEQ_CST);
        frame_copy(dst, src, bytes, gpu_src); /* no picture in this format yet: the next frame has it */
        return;
    }
    const uint64_t t0 = tsc();
    if (gpu_src) /* as frame_copy: drop the source's CPU-cached lines first */
    {
        ps5vk_flush_cpu_cache_nofence(src, bytes);
        _mm_mfence();
    }
    const uint64_t t1 = tsc();
    md_copy_frame(dst, src, bytes, g_mcol[f], g_malpha[f], g_mpic_hdr[f]);
    const uint64_t t2 = tsc();
    __atomic_store_n(&g_mreading, -1, __ATOMIC_SEQ_CST);
    g_flush_ns += TSC_NS(t0, t1);
    g_ntcopy_ns += TSC_NS(t1, t2);
    g_copies++;
    g_mblends++;
}

/* the present thread, every shown frame: the status chips' fps, once a second (only while open) */
static void menu_status(uint64_t real_flips, uint64_t gen_shown)
{
    if (!g_menu_open)
    {
        g_mstat_t = 0;
        g_mstat_real = g_mstat_gen = -1;
        return;
    }
    const uint64_t now = tsc();
    if (!g_mstat_t)
    {
        g_mstat_t = now, g_mstat_real0 = real_flips, g_mstat_gen0 = gen_shown;
        return;
    }
    const uint64_t ns = TSC_NS(g_mstat_t, now);
    if (ns < 1000000000ull)
        return;
    const double s = (double)ns / 1e9;
    g_mstat_real = (int)((double)(real_flips - g_mstat_real0) / s + 0.5);
    g_mstat_gen = (int)((double)(gen_shown - g_mstat_gen0) / s + 0.5);
    g_mstat_seq++;
    g_mstat_t = now, g_mstat_real0 = real_flips, g_mstat_gen0 = gen_shown;
}

/* the worker thread, once: hook the pad (the .got is RELRO: lifted for the store, as for SetFlip), start the menu
 * thread */
alignas(0x4000) static uint8_t g_menu_stack[256u * 1024u];
static void menu_install(void)
{
    menu_read_switches();
    md_init_tiling();
    g_menu_install_t = tsc();
    const uint64_t cur = *(volatile uint64_t *)(uintptr_t)MENU_PAD_GOT;
    if (!cur || (cur >= GAME_BASE && cur < GAME_BASE + 0xe7c8000ull))
    {
        g_menu_hook_rc = 1; /* not a library address: leave it */
    }
    else
    {
        g_menu_orig_pad = cur;
        const uint64_t page = MENU_PAD_GOT & ~0x3fffull;
        if (mprotect((void *)(uintptr_t)page, 0x4000, 0x3) != 0)
            g_menu_hook_rc = 2;
        else
        {
            *(volatile uint64_t *)(uintptr_t)MENU_PAD_GOT = (uint64_t)(uintptr_t)&menu_pad_hook;
            mprotect((void *)(uintptr_t)page, 0x4000, 0x1);
            g_menu_hook_rc = 0;
        }
    }
    if (g_menu_hook_rc == 0)
    {
        pthread_attr_t attr;
        pthread_t th = {};
        if (pthread_attr_init(&attr) == 0)
        {
            if (pthread_attr_setstack(&attr, g_menu_stack, sizeof(g_menu_stack)) == 0)
                g_mthread_rc = pthread_create(&th, &attr, menu_thread, nullptr);
            pthread_attr_destroy(&attr);
        }
    }
    flog("/data/ps5-worker.txt",
         "menu: %s (scePadReadState %#llx, menu thread %d) - hold L1 + R1 and click the touchpad to open it\n",
         g_menu_hook_rc == 0   ? "ready"
         : g_menu_hook_rc == 1 ? "NOT hooked: the pad slot is not a library address"
                               : "NOT hooked: the .got page could not be lifted",
         (unsigned long long)g_menu_orig_pad, g_mthread_rc);
}

/* the worker (poll_live_switches, twice a second): write changed values to the switches; log opening / closing */
static void menu_poll(void)
{
    const bool open = g_menu_open;
    if (!g_menu_pad_logged && g_menu_install_t && TSC_NS(g_menu_install_t, tsc()) > 20000000000ull)
    {
        g_menu_pad_logged = true; /* one line after 20 s: is the game reading the pad through us? */
        flog("/data/ps5-worker.txt", "menu: %llu pad reads in the first 20 s\n", (unsigned long long)g_menu_pad_calls);
    }
    if (open != g_menu_was_open)
    {
        g_menu_was_open = open;
        char pads[160] = "";
        for (int i = 0, n = 0; i < g_mnpads && n < (int)sizeof(pads) - 40; i++)
            n += snprintf(pads + n, sizeof(pads) - (size_t)n, " %#x:%llu", (unsigned)g_mpads[i].handle,
                          (unsigned long long)g_mpads[i].reads);
        flog("/data/ps5-worker.txt",
             "menu: %s (opens %llu, pad reads %llu, masked %llu, pictures %llu, frames %llu; handle:reads%s)\n",
             open ? "opened" : "closed", (unsigned long long)g_menu_opens, (unsigned long long)g_menu_pad_calls,
             (unsigned long long)g_menu_masked, (unsigned long long)g_mrenders, (unsigned long long)g_mblends, pads);
    }
    /* 120 Hz output switched on from the menu: the call at once, the refresh measured again 2 s later (the generated
     * frames per real one follow it). Back to AUTO: the output stays as it is until the next launch. */
    if (g_hz_handle >= 0 && g_pval[PI_120HZ] != g_hz_applied)
    {
        g_hz_applied = g_pval[PI_120HZ];
        if (g_hz_applied && menu_hz_apply(g_hz_handle, true, "menu"))
            g_hz_remeasure_t = tsc() + NS_TO_TSC(2000000000ull);
        else if (!g_hz_applied)
            flog("/data/ps5-worker.txt", "120 Hz output: AUTO - the output stays as it is until the next launch\n");
    }
    if (g_hz_remeasure_t && tsc() >= g_hz_remeasure_t)
    {
        g_hz_remeasure_t = 0;
        measure_refresh(g_hz_handle); /* logs "refresh: ..." */
    }
    const uint32_t v = g_menu_values;
    if (v == g_menu_values_applied)
        return;
    g_menu_values_applied = v;
    menu_write_switches();
    flog("/data/ps5-worker.txt",
         "menu: switches written (gen %d engine %d hudbox %d stale %d cut %d hudrect %d lsfghdr %d flow %d | patches: "
         "fps %d 120hz %d noblur %d pssroff %d fpscounter %d gpumem %d)\n",
         g_mval[MI_GEN], g_mval[MI_ENGINE], g_mval[MI_HUDBOX], g_mval[MI_STALE], g_mval[MI_CUT], g_mval[MI_HUDRECT],
         g_mval[MI_LSFGHDR], g_mval[MI_FLOW], g_pval[PI_FPS], g_pval[PI_120HZ], g_pval[PI_BLUR], g_pval[PI_PSSR],
         g_pval[PI_FPSCOUNTER], g_pval[PI_GPUMEM]);
}
