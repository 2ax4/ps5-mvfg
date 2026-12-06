/* mvfg.inc - the game MOTION-VECTOR FRAME GENERATION (G6_MVFG=1; 2026-11-28, AI-assisted; MVFG-DESIGN.md phase 3,
 * HANDOFF item 51). Included by loop_label_inline.inc after mvview.inc (it uses mvview's upscaler hook, its
 * descriptor snapshot mv_snapshot and its two dummy views for the game's motion and depth).
 *
 * This generator is the default (since v0.5); /data/ps5-fg/switches/lsfg (live, or the menu's Generator row) switches the chain
 * to LSFG, removing it switches back (LSFG's history restarts when it comes on). Everything else stays: the inline block, the frame ring, the output images the present thread
 * shows, the pacing. Per block j (recorded at frame j's publish, run at frame j+1's flip - item 50's command-buffer
 * ring keeps its tables and push constants alive until then):
 *   pass 0  snapshot the live motion + depth (frame j+1's, items 48/50) into ring slot (j+1) % 3, tagged j+1;
 *   then, if the previous block snapshotted frame j:
 *   pass 1  dilate frame j's motion (nearest depth in 3x3); clear the scatter keys and level 0
 *   pass 2,3 scatter B's texels to t (2x2, nearest depth wins: atomicMax), then their motion
 *   pass 4,5 pyramid down (farthest valid) and up (holes take the parent), per generated frame
 *   pass 7  (HUD rectangles on) is the minimap / compass up? once per block, for both resolves
 *   pass 6  resolve each generated frame at 4K into LSFG's output image (mvfg.comp has the details).
 * Phase 2 (2026-12-01, the exact UI masks; mvfg.comp's header): pass 8 keeps the game's UI layer (frame j+1's, live
 * when the block runs - uicap run 2) as a 1-bit 4K mask in a 3-slot ring; pass 7 half_ 2 checks B's mask against B's
 * alpha-255 UI mark, and mvfg_after_chain turns the masks on (hud_mask bit 9) only while they agree (HDR: a
 * brightness correlation instead of the mark). Needs the layer's memory mapped; /data/ps5-fg/switches/nouimask turns it off.
 * The GPU checks the tags itself: a frame whose snapshot never ran is shown as itself, not guessed. */

#include "mvfg_spv.h"

/* the ring and the images: the largest render (2560x1440, a 1440p launch; the game never renders above its launch
 * size). The live size (the motion texture's own descriptor, each block) is what the passes run at. */
#define FG_RW 2560u
#define FG_RH 1440u
#define FG_OW 3840u
#define FG_OH 2160u
/* build 23: 9 levels (down to 5x3), was 6 (down to 40x23). A hole wider than the coarsest cell (64 texels) found no
 * valid parent and kept motion 0: at the screen's edge in a pan faster than ~145 px a frame (and beside near objects)
 * the generated frame showed A and B unwarped, blended - a band of double image (real frames, 11.60, 219 px/frame:
 * the band matched A unwarped). With 9 levels every hole gets the farthest motion around it. */
#define FG_LEVELS 9
#define FG_PASSES 14 /* 8 = the Guard (mvfg.comp, guard_dispatch below), 9 = the LSFG Guard (#153: head fix, HDR), 10 = the hole
                     * motion check (#164), 11 = the UI mask (#138's 10, mvfg_uimask_pass), 12 = UI motion (#163's 11,
                     * mvfg_record), 13 = the same on FSR3's vectors (#163's 12, fsr3_record; its sets are FSR3's) */
/* pass 7 half_ 1 (the HUD elements' votes): work groups of 64, one grid point per invocation (mvfg.comp, which has the
 * same number as its own FG_HUD_GROUPS: keep the two equal) - the boxes
 * hold 7233 points today (114 groups); more points than invocations are still all taken, a few per invocation */
#define FG_HUD_GROUPS 128u
/* phase 2: the UI masks (mvfg.comp: 1 bit a 4K pixel, 3 slots) and the tags buffer (256 words) */
#define FG_MW (FG_OW / 32u)
#define FG_MASK_WORDS ((size_t)FG_MW * FG_OH)
/* two planes (any UI, opaque UI) x 3 slots (~6 MB), then the UI colour at the self-check's 4096 grid points x 3 slots */
/* then UI motion (mvfg.comp PASS 11): per 32x32 tile (120 x 68) its motion + state, and 3 lists of 8 tiles a tile */
#define FG_UIMO_TILES (120u * 68u)
#define FG_MASK_BYTES (FG_MASK_WORDS * 4u * 2u * 3u + 4096u * 4u * 3u + FG_UIMO_TILES * (2u + 3u * 8u) * 4u)
#define FG_TAGS_BYTES (256u * 4u) /* mvfg.comp TAGS: 0..15 the generators', 16.. the UI masks' */
#define FG_TAG_UIM 16   /* 16..18: the mask slots */
#define FG_TAG_UISIZE 19
#define FG_TAG_UIRAN 20
#define FG_TAG_UISTAMP 21
#define FG_TAG_UIMO 22 /* 22: the block PASS 11 last ran for; 23 list overflows, 24 MOVING tiles, 25 tiles with UI,
                       * 26 UNSURE tiles, 27 tiles held because the world under them moved < 1 px, 28 the block whose
                       * half_ 1 ran last (its states are the previous block's to the next), 29 tiles made MOVING by
                       * the previous block's motion or a neighbour's (counted in 24 too), 30 tiles made MOVING by the
                       * far points or the local search (behind an obstacle; in 24 too) */
#define FG_TAG_UISCNT 32 /* 32..63: the self-check's counts */
#define FG_TAG_UISTAT 64 /* 64..223: its brightness sums, 5 floats per invocation (HDR's check) */
#define FG_TAG_MVC 224 /* 224..226: #153's 3-slot motion-corruption counters (PASS 0 / fi_mv_prep) - its 24..26 are
                       * UI motion's on main */
#define FG_TAG_STATS 227 /* TEST 5S (PR #145): pass 7's sixth grid, the vehicle stats panel's votes (FSR3 only); cleared by
                          * pass 7 half 0 with 4..8; read by fi_resolve.comp */

struct fg_push
{
    uint32_t seq, ntimes;
    float t0, t1, t;
    uint32_t half_, hud_mask, stale; /* stale: bit 0 = no new motion (a menu), bit 1 = this frame starts a camera cut */
    uint32_t rw, rh; /* the render size the pass works at (mvfg.comp); pyramid passes: the finer level's */
    float s;         /* FG_OW / rw */
    float vib, con;  /* pass 9's restore (v0.9): the colour grade of the sharpening pass (post_rcas.inc), or 0 */
};
/* the fixed HUD rectangles (minimap, compass) shown from the nearer real frame while the shader sees that overlay up;
 * /data/ps5-fg/switches/nohudmask turns it off */
static volatile bool g_fg_hud_mask = true;
/* The HUD boxes only while the minimap / compass is seen on screen (#27's check): the default again since the owner's
 * test of main with #92 (2026-11-30, Pro 13.00 SDR: DETECT judged best). /data/ps5-fg/switches/hudalways (live) keeps them always
 * on with the minimap's own panel shape (TEST 5N; before: the full 40..720 x 1720..2150 rectangle, which held a box of the
 * road at the game's rate; the earlier default: one test saw #27's check miss the minimap in a moving
 * scene). The old opt-in /data/ps5-fg/switches/huddetect now means the default. */
static volatile bool g_fg_hud_always = false;
/* the extra HUD rectangles (mvfg.comp, hud_mask bit 2): status bars, money, vehicle-name popup. On unless
 * /data/ps5-fg/switches/nohudextra exists (live, for A/B). */
static volatile bool g_fg_hud_extra = true;
/* the LSFG Guard (2026-12-02, mvfg.comp pass 8): with LSFG generating, the player is taken from the real frame inside
 * her outline (the game's depth and motion). On by default (SDR + HDR for LSFG); /data/ps5-fg/switches/noguard turns it off */
static volatile bool g_fg_guard_on = true;
/* the Guard's head fix (mvfg.comp pass 8, hud_mask bit 14: LPZ's per-pixel check on her outline and around her), with
 * LSFG only. On unless /data/ps5-fg/switches/noheadfix (live, for A/B) */
static volatile bool g_fg_headfix_on = true;
#define FG_GUARD_HEADFIX (1u << 14)
/* V0.10 TEST 5H / 5J: the shadow's edge (the box around the car at speed, owner 2026-12-06): near a screen-still shadow's
 * edge (MOTION's r5 hold, its soft-edge echo; FSR3's branch 3) the warped sample whose brightness is clearly the nearer
 * to the same place's (TEST 5H mixed the two). MOTION hud_mask bit 16, FSR3 flags bit 21. On unless
 * /data/ps5-fg/switches/noshadowedge */
static volatile bool g_fg_shadow_edge = true;
static uint64_t g_fg_guard_blocks = 0;
/* the hybrid (FSR3's picture with LSFG's UI pixels) is gone (owner, 2026-12-03): the exact UI masks keep every
 * generator's UI; mvfg.comp pass 9 is the LSFG Guard (#153) now */
/* HDR output: the game's display buffers are 2:10:10:10 words instead of four bytes, and the resolve pass unpacks
 * them itself (mvfg.comp px(); the images stay R8G8B8A8 - the same 32 bits). Found from the game's own buffer
 * (mvfg_detect_hdr), with the pixel format the game registered as a veto (mvfg_registered_fmt): 8-bit registered
 * means never unpack. /data/ps5-fg/switches/hdr or /data/ps5-fg/switches/sdr forces it either way. LSFG's
 * passes do not know the layout - lsfg_hdr.inc reads and writes them as 2_10_10_10 for it (below; opt-in:
 * /data/ps5-fg/switches/lsfg-hdr). */
static volatile bool g_fg_hdr = false;
static int g_fg_hdr_votes = 0;
static int g_fg_veto_votes = 0;              /* polls in a row the detector said 10-bit on an 8-bit registration */
static volatile bool g_fg_veto_clash = false; /* ... 3 of them: the two disagree - paused (mvfg_check_reg_format) */
static volatile bool g_fg_fmt_unknown = false; /* registered as a format the passes cannot read: real frames only */
/* LSFG with 10-bit buffers (OPT-IN: /data/ps5-fg/switches/lsfg-hdr, live, turns it on): its frame and output views are read
 * and written as 2_10_10_10 (lsfg_hdr.inc), so HDR no longer selects mvfg by itself - the mvfg flag decides, as in
 * SDR. Off (the default), or when that path cannot work here (lsfg_hdr_unavailable), HDR selects mvfg. Tested only
 * on a base PS5 at 13.60 with the unmodified game, 30 -> 60; 40 -> 120 (all 5 raw-view slots) and the Pro are not. */
static volatile bool g_fg_lsfg_hdr = false;
static bool lsfg_hdr_unavailable(void); /* lsfg_hdr.inc: the 10-bit path cannot work here -> HDR selects mvfg */

/* The pixel format the game registered its display buffers with: SceVideoOutBufferAttribute2.pixelFormat (+0x20), as
 * the reghook copied it at RegisterBuffers2 (reg_shared attr1: the latest registration ours were appended to, never
 * another set's). 0 = 0x80.. (8 bits per channel, e.g. 0x8000000022000000 in SDR: never unpack), 1 = 0x81.. (on a
 * base PS5 at 4.51 the buffers then hold 2:10:10:10, but a Pro 13.00 showed 0x8100070422000000 over 8-bit content - so
 * 1 only lets the detector decide),
 * 2 = another format (e.g. 0xc0.. 16-bit float: the passes cannot read it), -1 = none recorded, -2 = a registration was
 * being recorded while this read (ask again next poll). *format = the value. The reghook bumps seen_calls on entry
 * and expand_count right after it copies attr1, so both are read before and after the attribute. */
static int mvfg_registered_fmt(uint64_t *format)
{
    const volatile struct reg_shared *reg = (const volatile struct reg_shared *)REG_STRUCT_ADDR;
    *format = 0;
    if (reg->magic != REG_MAGIC_MIRROR || !reg->expand_count)
        return -1;
    const uint64_t seen0 = reg->seen_calls, ex0 = reg->expand_count;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint64_t fmt = reg->attr1[4];
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (reg->seen_calls != seen0 || reg->expand_count != ex0)
        return -2;
    *format = fmt;
    switch (fmt >> 56)
    {
    case 0x80u:
        return 0;
    case 0x81u:
        return 1;
    default:
        return fmt ? 2 : -1;
    }
}

/* 1 = 10-bit, 0 = 8-bit, -1 = cannot tell. The top byte of a pixel: 8-bit buffers carry alpha there (0xff, or 0x00,
 * or anything if the game left a value in alpha); a 10-bit pixel has its 2-bit alpha in the top two bits (opaque:
 * the byte is >= 0xc0) over six bits of a colour channel, so it varies with the picture. Opaque 10-bit: nearly every
 * sampled byte >= 0xc0 and not nearly all 0xff. Read-only, 4096 pixels spread over the buffer. */
static int mvfg_detect_hdr(void)
{
    const volatile uint8_t *b = (const volatile uint8_t *)(uintptr_t)game_buf(0);
    if (!b)
        return -1;
    const uint32_t npx = 3840u * 2176u, n = 4096u;
    uint32_t ge_c0 = 0, ff = 0;
    for (uint32_t i = 0; i < n; i++)
    {
        const uint32_t px = (uint32_t)(((uint64_t)i * 2654435761ull + 12345ull) % npx);
        const uint8_t top = b[(size_t)px * 4u + 3u];
        ge_c0 += top >= 0xc0u;
        ff += top == 0xffu;
    }
    /* not every pixel: the buffer is 2176 rows for a 2160-row picture, and the 16 spare rows stay zero (the first
     * version asked for all of them and never saw a 10-bit buffer) */
    if (ge_c0 >= n * 19u / 20u && ff < n * 9u / 10u)
        return 1;
    if (ff >= n * 19u / 20u || ge_c0 < n / 2u)
        return 0;
    return -1;
}
/* menus (HANDOFF item 53): the game does not call its upscaler there, so the motion stays the last world frame's.
 * FG_STALE_RUN blocks in a row without a new apply call -> the snapshot is tagged STALE and the generated frames are the
 * nearer real frame. Two, not one: a single block without a call may be timing (the call landing a block late).
 * /data/ps5-fg/switches/nostale turns it off. */
#define FG_STALE_RUN 2u
static volatile bool g_fg_stale_on = true;
static uint64_t g_fg_calls_seen = 0, g_fg_stale_blocks = 0, g_fg_call_hist[4] = {};
static uint32_t g_fg_zero_run = 0;
/* camera cuts (HANDOFF item 55): a real frame for which the game reset its upscaler's history (mvview's g_mv_cuts) is
 * tagged CUT; the frames generated between it and the frame before are the nearer real frame (the motion across a cut
 * is meaningless). /data/ps5-fg/switches/nocut turns it off. */
static volatile bool g_fg_cut_on = true;
static uint64_t g_fg_cuts_seen = 0, g_fg_cut_blocks = 0;

static bool g_fg_ready = false;
static volatile bool g_fg_on = false;
static volatile bool g_fg_test_noresolve = false;
/* dev builds only (G6_PROF=1 in front of build-m3b3c.sh): /data/ps5-fg/switches/prof-<name> leaves one part of the block out,
 * live, so its GPU time shows in the counters (real fps, marker wait). The picture is wrong while one is on. */
#ifndef G6_PROF
#define G6_PROF 0
#endif
#if G6_PROF
static const char *const FG_PROF_NAMES[] = {"guard-noapply", "guard-norec", "guard-nomask", "nopyr",     "noscatter",
                                            "noprep",        "post-nogen",  "post-nocopy",  "nohudchk",  "guard-apply1",
                                            "post-legacy"};
#define FG_PROF_N ((int)(sizeof(FG_PROF_NAMES) / sizeof(FG_PROF_NAMES[0])))
static volatile uint32_t g_fg_prof = 0;
#define FG_PROF(bit) (((g_fg_prof) >> (bit)) & 1u)
#else
#define FG_PROF(bit) 0u
#endif
static volatile bool g_es_on = true; /* the early snapshot (below); /data/ps5-fg/switches/noearlysnap turns it off */
static volatile bool g_fg_blend2 = false; /* /data/ps5-fg/switches/blend2: both-visible pixels blended from the two real frames (bit 5) */
/* /data/ps5-fg/switches/motion-nofillfix: MOTION without #182's fill_fix (Arctco's FSR3 rules ported to mvfg.comp's resolve:
 * holes by A's own vectors, samples of another object thrown out, still places kept; hud_mask bit 19) */
static volatile bool g_fg_no_fillfix = false;
/* /data/ps5-fg/switches/notemporal: without the temporal check (mvfg.comp r17, hud_mask bit 20 - it was bit 15, which is
 * also ARC_HUD, #153's FSR3-only HUD rules, then bit 16, which TEST 5J's shadow edge took) */
static volatile bool g_fg_no_temporal = false;
/* /data/ps5-fg/switches/noexitfix: without TEST 5O's exit-band fix (mvfg.comp, hud_mask bit 21): the band at the
 * screen's edge whose B sample is off the screen - at speed the bottom of the screen - takes the scattered texel's vector
 * again, the seam's depth, and r5 / fill_fix (2) against this frame's motion */
static volatile bool g_fg_no_exitfix = false;
/* /data/ps5-fg/switches/exitdebug: TEST 5O's exit band tinted by the rule that drew it (mvfg.comp, hud_mask bit 22) */
static volatile bool g_fg_exit_debug = false;
/* /data/ps5-fg/switches/noedgetol: TEST 5Q2's edge tolerance for B's sample off (mvfg.comp, hud_mask bit 24; FSR3: fsr3.inc, flags bit 24) */
static volatile bool g_fg_no_edgetol = false;
/* /data/ps5-fg/switches/noseamfeather: TEST 5Q3/5Q5's exit-band seam off - feather and brightness match (mvfg.comp, hud_mask bit 25; FSR3: flags bit 25) */
static volatile bool g_fg_no_seamfeather = false;
/* /data/ps5-fg/switches/nobandgain: TEST 5Q5's exit-band brightness match alone off (mvfg.comp, hud_mask bit 26; FSR3: flags bit 26) */
static volatile bool g_fg_no_bandgain = false;
/* /data/ps5-fg/switches/nominimapring: r17/r18 skip nearhud's whole bottom-left corner again (x < 850, y > 1600), not only the
 * minimap panel and 40 px around it (car-edges: a box beside the minimap at speed; mvfg.comp, hud_mask bit 27) */
static volatile bool g_fg_no_minimapring = false;
/* /data/ps5-fg/switches/noshadowhold: without r18, the same check where one sample alone is visible (the chase camera's
 * shadow under the bumper; mvfg.comp, hud_mask bit 17) - its round 2 (the 4-tap means, the UI-over rule left out where
 * r17 / r18 held the pixel) included */
static volatile bool g_fg_no_shadowhold = false;
/* /data/ps5-fg/switches/nostillmean: no still-pixel mean and no r5 unwarped blend where the UI is known (bumper-holes r4:
 * tearing and ghosting on the road at speed, at some softness; an option until judged on the console - r5 made it off by
 * default; mvfg.comp, hud_mask bit 18) */
static volatile bool g_fg_no_still_mean = false;
static volatile bool g_fg_no_uiover = false; /* /data/ps5-fg/switches/nouiover: without the UI-over-the-generated-world rule (mvfg.comp, bit 9) */
static uint64_t g_fg_size_skips = 0; /* blocks not generated: the game's render size is not this build's */
/* cost switches (2026-12-02: r18 left 0.1 ms of a 25 ms frame spare where the creator's main left 5.8): each of our
 * additions can be left out live, to measure what it costs. /data/ps5-fg/switches/test-nop8: no pass 8 (the hole motion
 * check); -nofill: pass 5 without the fill from the hole's border (hud_mask bit 6); -floor: the resolve is the two
 * warped samples blended and nothing else (bit 7); -novis: no depth / motion visibility test on A (bit 8). */
static volatile bool g_fg_test_nop8 = false, g_fg_test_nofill = false, g_fg_test_lite = false, g_fg_test_novis = false;
static volatile bool g_fg_copy = false;    /* copy the real frame into our display buffers (generation off) */
static volatile bool g_fg_hdr_voted = false; /* the 10-bit detector has given a definite answer (or a flag forced it) */
/* Our 4 display buffers keep the pixel format of the registration they were appended to (the reghook passes the
 * game's attribute of that call). The game can switch HDR in its own settings without registering again (owner,
 * 2026-11-30: HDR -> SDR in-game, the detector voted 8-bit, our buffers still showed as 10-bit - a broken picture
 * until a restart). So the format ours were registered with is learned from the settled detector after each combined
 * registration, and while the game's buffers are in the other format ours are not presented: fg_wanted() is false,
 * the loop pauses and the game's own flips reach the screen. Back to the registered format, or a new combined
 * registration in the new one, and it re-arms. */
static int g_fg_reg_fmt = -1;               /* our buffers as registered: 1 = 10-bit, 0 = 8-bit, -1 = not known yet */
static uint64_t g_fg_reg_expands = ~0ull;   /* the reghook's expand_count g_fg_reg_fmt belongs to */
static uint64_t g_fg_reg_change_tsc = 0;    /* when expand_count last changed after the load (0 = not since) */
static volatile bool g_fg_fmt_block = false; /* the game's format differs from ours: do not present ours */
static uint64_t g_fg_fmt_blocks = 0;        /* times it blocked */
static uint64_t g_fg_last_seq = ~0ull; /* the last block that recorded a snapshot (seq) */
/* the live render size: the last one seen, and the size and frame each ring slot was snapshotted with. Generation
 * waits until slots j and j-1 hold the same size (the blocks right after a change show real frames). */
static uint32_t g_fg_rw = 0, g_fg_rh = 0, g_fg_slot_w[3] = {}, g_fg_slot_h[3] = {};
static uint64_t g_fg_slot_seq[3] = {~0ull, ~0ull, ~0ull}, g_fg_size_changes = 0, g_fg_size_holds = 0;
/* the tags buffer, mapped: tags 9 / 10 count the NaN / Inf motion vectors MOTION's snapshot / FSR3's motion prep
 * replaced, tag 11 the finite ones longer than the render is wide (left as they are), for whichever generator runs;
 * its window right after a generator switch may still hold a few of the other one's. Map: next to g_fg_tags. */
static volatile uint32_t *g_fg_tags_cpu = nullptr;
static uint32_t g_fg_bad_seen[2] = {}, g_fg_long_seen = 0, g_fg_bad_frames[2] = {};
static bool g_fg_bad_said[2] = {};
static uint64_t g_fg_blocks = 0, g_fg_gen_blocks = 0, g_fg_switches = 0;
static VkPipeline g_fg_pipe[FG_PASSES] = {};
static VkPipelineLayout g_fg_playout[FG_PASSES] = {};
static VkDescriptorSetLayout g_fg_dsl[FG_PASSES] = {};
static VkDescriptorPool g_fg_pool = VK_NULL_HANDLE;
static VkDescriptorSet g_fg_set_snap, g_fg_set_prep, g_fg_set_scatter, g_fg_set_scatter2;
static VkDescriptorSet g_fg_set_down[2][FG_LEVELS], g_fg_set_up[2][FG_LEVELS];
static VkDescriptorSet g_fg_set_hole[2]; /* pass 10 (the hole motion check), per generated frame */
static VkDescriptorSet g_fg_set_resolve[3][2][2]; /* [frame count % 3][generation][output set] */
/* the same sets with the sharpened real frames in place of the ring's (post_rcas.inc, "sharpened once"): made with
 * the sharpening pass; the resolves and the Guard's last step read them in the blocks that pass says so */
static VkDescriptorSet g_fg_set_resolve_post[3][2][2];
static bool g_fg_post_sets = false; /* they exist */
static bool g_fg_post_pre = false;  /* this block reads them */
static inline VkDescriptorSet fg_resolve_set(uint32_t r, uint32_t g, uint32_t t)
{
    return g_fg_post_pre ? g_fg_set_resolve_post[r][g][t] : g_fg_set_resolve[r][g][t];
}
static VkImageView g_fg_dil = VK_NULL_HANDLE;
static VkImageView g_fg_lvl[2][FG_LEVELS + 1] = {};
static uint32_t g_fg_lvl_w[FG_LEVELS + 1], g_fg_lvl_h[FG_LEVELS + 1];
/* g_fg_tags (16 words, shared by MOTION / LSFG's Guard, FSR3 and post_rcas). MOTION's passes 0 / 8 (also run for
 * LSFG's Guard, lsfg_guard_record) and FSR3's passes never run in the same frame: lsfg_guard_record is skipped while
 * FSR3 is on (loop_label_inline.inc), so tags 11 and 13 below have one writer at a time.
 *   0..2   MOTION: frame tag per snapshot slot (seq + 1 | STALE / CUT), pass 0
 *   3      HUD check result (seq << HUD_SHIFT | HUD_* bits), pass 7; read by the resolves, FSR3 and post_rcas
 *   4..8   HUD votes per element (horizontal | vertical << 16): added by pass 7 half 1, cleared by pass 7 half 0
 *   9      NaN / Inf motion vectors replaced, MOTION's pass 0 (count, never cleared)
 *   10     NaN / Inf motion vectors replaced, FSR3's fi_mv_prep (count, never cleared)
 *   11     finite motion vectors longer than the render is wide, left as they are: pass 0 or fi_mv_prep (count)
 *   12..14 FSR3: frame tag per slot (seq | mark), fi_mv_prep; read by fi_resolve (tCur / tPrv)
 *   13     also the Guard's reference depth (float bits), pass 8 step 0 (main's layout, never with FSR3)
 *   15     HUD hold counters, 6 bits per element, pass 7; read by the resolves and post_rcas
 * Tags 12..14 are never counters: not zeroed here, not read by fg_bad_count. */
static VkBuffer g_fg_snap = VK_NULL_HANDLE, g_fg_keys = VK_NULL_HANDLE, g_fg_tags = VK_NULL_HANDLE;
static uint64_t g_fg_mv_corrupt_blocks = 0;
static uint32_t g_fg_mv_corrupt_max = 0;
/* phase 2: the exact UI masks */
static VkBuffer g_fg_masks = VK_NULL_HANDLE;
static VkDescriptorSet g_fg_set_uimask = VK_NULL_HANDLE;
static void *g_fg_tags_mapped = nullptr;
static volatile bool g_fg_uimask_want = true;  /* /data/ps5-fg/switches/nouimask turns it off (live) */
static volatile bool g_fg_uimask_debug = false; /* /data/ps5-fg/switches/uimaskdebug: the masked pixels tinted magenta (live) */
/* UI motion (2026-12-02, mvfg.comp PASS 12; #163's 11): with the exact masks, UI that moves with the world (prompts, markers) is
 * moved, not held; /data/ps5-fg/switches/nouimotion turns it off (live) */
static volatile bool g_fg_uimo_on = true;
static VkDescriptorSet g_fg_set_uimo = VK_NULL_HANDLE;
static uint64_t g_fg_uimo_blocks = 0;
/* g_fg_ui_mapped (the UI layer's memory is mapped, queried every poll) lives in mvview.inc: uimocap reads it too */
static volatile bool g_fg_uimask_on = false;   /* the self-check agrees: the resolves use the masks (bit 9) */
/* The UI layer the self-check confirmed in an earlier session (2026-12-02, owner: a session started with the HUD hidden
 * never got the masks - a lone marker is 1 grid point, the check needs 8): /data/ps5-fg/state/uimask-ok.txt keeps one line
 * per confirmed layer, its 8 descriptor words and the mode ("sdr" / "hdr"). The same words in the same mode at start:
 * the masks are on from the first block and the self-check goes on watching; 3 checks in a row that disagree turn
 * them off as before, and then only an agreeing check turns them back on this session. Another console, render
 * resolution or game version is another layer: confirmed once, as before. */
#define FG_UIMASK_OK_FILE "/data/ps5-fg/state/uimask-ok.txt"
static bool g_fg_uim_known[2] = {false, false}; /* [hdr]: this layer was confirmed before in that mode */
static bool g_fg_uim_distrust = false;          /* the checks turned the remembered masks off this session */
static volatile bool g_fg_uimask_reset = false; /* the worker stopped the mask pass: the present thread starts over */
static uint64_t g_fg_uim_passes = 0, g_fg_uim_checks = 0, g_fg_uim_few = 0, g_fg_uim_disagree = 0, g_fg_uim_ons = 0;
static uint32_t g_fg_uim_good_run = 0, g_fg_uim_bad_run = 0, g_fg_uim_last_set = 0, g_fg_uim_last_good = 0;
static uint64_t g_fg_uim_skip[4] = {}, g_fg_uim_calls = 0, g_fg_uim_partial = 0;
static volatile uint64_t g_fg_uim_check_blocks = 0; /* blocks the worker recorded the check in */
/* which recent blocks the worker recorded a check in (seq + 1 at seq % 64): a block without one (masks switched off,
 * LSFG, a first / menu / cut block) is not a missing stamp (emoose's log: 'no stamp' counted the switched-off blocks) */
static volatile uint64_t g_fg_uim_rec[64] = {};
static uint64_t g_fg_uim_none = 0;
/* the search for the game's UI layer (2026-12-03). The built-in layer is a base PS5's; on the owner's PS5 Pro 13.00 with
 * PSSR at 35 % the game's UI was at 0xfbe75a0000 (idarius' Pro 13.60: 0xfbdbf80000) - the image its UI compose draw
 * reads, the only one with the UI layer's descriptor in a frame's descriptor tables (dcbprobe.inc). When no check has
 * agreed for UIM_SEARCH_AFTER checks in a row with the masks off, the present thread asks (g_fg_uim_search_want); the
 * worker captures one frame (dcbprobe, no files; at most UIM_SEARCHES a session) and takes the layer found there; the
 * checks then decide as for any layer. A confirmed layer goes to FG_UIMASK_OK_FILE, and the next session starts with
 * the last one there (unless /data/ps5-fg/switches/uidesc.txt names one). */
#define UIM_SEARCH_AFTER 120u /* ~3 s of generated blocks */
#define UIM_SEARCHES 3
/* TEST 5N: the chain scan (dcbprobe.inc uiauto_*, ~0.2-0.3 ms on one flip) again every 20 polls (~10 s), not once a
 * session: whatever made the game remake its images - our Upscaling rows, its own reset, a 120 Hz or HDR change - the
 * layer in use is checked against the one its UI compose draw reads, and a move is followed (the masks off meanwhile,
 * as for the first find). Before, only our own upscaler's resets (g_ul_resets_done) looked again. */
#define UIM_RESCAN_POLLS 20u
static volatile bool g_fg_uim_search_want = false;
static volatile bool g_fg_uim_newlayer = false; /* the worker took another layer: the present thread starts its streaks over */
static uint32_t g_fg_uim_fail_run = 0;          /* present thread: checks in a row that did not agree */
static bool g_fg_uim_confirmed = false;         /* present thread: a check agreed with this layer this session */
static int g_fg_uim_searches = 0;               /* worker */
static volatile bool g_fg_uim_layer_found = false; /* a search / the chain scan named the layer in use: no more searches */
static uint64_t g_fg_uim_okbase[8] = {};        /* the layers in FG_UIMASK_OK_FILE and their modes (1 SDR, 2 HDR) */
static uint8_t g_fg_uim_okmode[8] = {};
static int g_fg_uim_okn = 0;
static uint64_t uim_base(const uint32_t *w) { return ((uint64_t)(w[1] & 0xffu) << 32 | w[0]) << 8; }
/* the UI layer's descriptor at a base: the built-in one's words but for the base and its metadata (dcbp_is_ui_tsharp) */
static void uim_words(uint64_t base, uint32_t *w)
{
    w[0] = (uint32_t)(base >> 8);
    w[1] = 0xc3800000u | (uint32_t)((base >> 40) & 0xffu);
    w[2] = 0x021bc3bfu, w[3] = 0x91b00facu, w[4] = 0u, w[5] = 0x00700000u, w[6] = 0x006b0000u;
    w[7] = (uint32_t)((base + 0x1FE0000ull) >> 16);
}
static uint8_t uim_okmodes(uint64_t base)
{
    uint8_t m = 0;
    for (int i = 0; i < g_fg_uim_okn; i++)
        if (g_fg_uim_okbase[i] == base)
            m |= g_fg_uim_okmode[i];
    return m;
}
/* present thread: a check that did not agree (too little UI, or disagreeing), UIM_SEARCH_AFTER in a row:
 *  - the layer in use is the one the game's own draws read (g_fg_uim_layer_found: the chain scan, every
 *    UIM_RESCAN_POLLS, or a search named it since the last reset): nothing. "Too little UI" is the HUD hidden - a
 *    cutscene, the phone, a menu, the world still loading - and says nothing against the layer; only checks that
 *    disagree (3 in a row, mvfg_after_chain) turn it off.
 *  - not named yet: ask the worker to look (at most UIM_SEARCHES a session) - a remembered layer that is not the UI
 *    this launch (PSSR switched, another setup) holds no opaque UI and never disagrees;
 *  - not named, the searches used up, masks on from FG_UIMASK_OK_FILE and not confirmed this session: back to the HUD
 *    rules until a check agrees, as before.
 * TEST 5N (tester Chris, 2026-12-06: "the UI seems to peel away the faster I drive ... all settings end in the same";
 * the owner: the UI mask breaks after a resolution or 120 Hz change until SHOW -> ON): before, 120 checks of too little
 * UI turned the remembered masks off whatever the layer - in nearly every session we have a log of (v0.10 TEST 3 on the
 * Pro: 2555 of 2555 checks too little, the masks off all session; after a render change on v0.9 TEST 7: off for 2900
 * blocks) - and with them off the HUD rules held the minimap's box from the real frames (HUD ALWAYS: a 680 x 430
 * rectangle, the road in it a real frame behind at speed). */
static void uim_no_agreement(void)
{
    if (++g_fg_uim_fail_run < UIM_SEARCH_AFTER)
        return;
    g_fg_uim_fail_run = 0;
    if (g_fg_uim_layer_found)
        return; /* the game's own layer: no UI on screen, nothing to search and nothing against it */
    if (g_fg_uim_searches < UIM_SEARCHES)
    {
        g_fg_uim_search_want = true; /* the game's draws decide first */
        return;
    }
    if (!g_fg_uimask_on || g_fg_uim_confirmed)
        return;
    g_fg_uimask_on = false;
    g_fg_uim_distrust = true; /* the remembered word is not enough again this session: an agreeing check first */
    flog("/data/ps5-fg/logs/ps5-worker.txt", "uimask: OFF - the remembered layer gave no agreeing check in %u and the "
         "game's draws never named it: back to the HUD rules until one agrees\n", UIM_SEARCH_AFTER);
}
static VkSampler g_fg_sampler = VK_NULL_HANDLE;

static VkImageView fg_image(VkDevice device, VmaAllocator allocator, uint32_t w, uint32_t h)
{
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    if (vmaCreateImage(allocator, &ici, &aci, &image, &alloc, nullptr) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = ici.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    return vkCreateImageView(device, &vci, nullptr, &view) == VK_SUCCESS ? view : VK_NULL_HANDLE;
}

static VkBuffer fg_buffer(VmaAllocator allocator, VkDeviceSize bytes, bool mapped, void **out_mapped)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = mapped ? VMA_MEMORY_USAGE_CPU_TO_GPU : VMA_MEMORY_USAGE_GPU_ONLY;
    if (mapped)
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VmaAllocationInfo info = {};
    if (vmaCreateBuffer(allocator, &bci, &aci, &buffer, &alloc, &info) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    if (out_mapped)
        *out_mapped = info.pMappedData;
    return buffer;
}

/* a pass: its set layout (the given descriptor types at bindings 0..n-1), the shared push-constant range, the pipeline */
static bool fg_pass(VkDevice device, int pass, const VkDescriptorType *types, uint32_t n)
{
    VkDescriptorSetLayoutBinding b[8] = {};
    for (uint32_t i = 0; i < n; i++)
    {
        b[i].binding = i;
        b[i].descriptorType = types[i];
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = n;
    lci.pBindings = b;
    if (vkCreateDescriptorSetLayout(device, &lci, nullptr, &g_fg_dsl[pass]) != VK_SUCCESS)
        return false;
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fg_push)};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &g_fg_dsl[pass];
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &pci, nullptr, &g_fg_playout[pass]) != VK_SUCCESS)
        return false;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = g_mvfg_spv_words[pass] * 4;
    smi.pCode = g_mvfg_spv[pass];
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &smi, nullptr, &module) != VK_SUCCESS)
        return false;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.layout = g_fg_playout[pass];
    return vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &g_fg_pipe[pass]) == VK_SUCCESS;
}

/* descriptor writing: up to 12 bindings of one set (FSR3's resolve has 9 with the UI masks) */
struct fg_writer
{
    VkWriteDescriptorSet w[12];
    VkDescriptorImageInfo ii[12];
    VkDescriptorBufferInfo bi[12];
    uint32_t n;
    VkDescriptorSet set;
    void begin(VkDescriptorSet s)
    {
        memset(this, 0, sizeof(*this));
        set = s;
    }
    void image(VkDescriptorType type, VkImageView view, VkSampler sampler = VK_NULL_HANDLE)
    {
        ii[n] = {sampler, view, VK_IMAGE_LAYOUT_GENERAL};
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[n].dstSet = set;
        w[n].dstBinding = n;
        w[n].descriptorCount = 1;
        w[n].descriptorType = type;
        w[n].pImageInfo = &ii[n];
        n++;
    }
    void buffer(VkBuffer b, VkDeviceSize bytes)
    {
        bi[n] = {b, 0, bytes};
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[n].dstSet = set;
        w[n].dstBinding = n;
        w[n].descriptorCount = 1;
        w[n].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    void commit(VkDevice device) { vkUpdateDescriptorSets(device, n, w, 0, nullptr); }
};

extern "C" void lsfg_heap_dump(const char *title); /* heap.cpp: the chunks and blocks into /data/ps5-fg/logs/ps5-heap.txt */
extern "C" void lsfg_heap_scope(int delta);        /* heap.cpp: +1 / -1 around building pipelines (its arena) */
static void mvfg_init(VkDevice device, VmaAllocator allocator)
{
    const char *const L = "/data/ps5-fg/logs/ps5-worker.txt";
    if (!g_mv_ready || !g_backend)
    {
        flog(L, "mvfg: needs mvview's hook (ready %d) and the backend\n", (int)g_mv_ready);
        return;
    }
    {
        FILE *const f = fopen(FG_UIMASK_OK_FILE, "r");
        uint64_t last = 0;
        if (f)
        {
            uint32_t w[8];
            char mode[8];
            while (fscanf(f, "%x %x %x %x %x %x %x %x %7s", &w[0], &w[1], &w[2], &w[3], &w[4], &w[5], &w[6], &w[7], mode) == 9)
            {
                const uint8_t m = strcmp(mode, "hdr") == 0 ? 2 : strcmp(mode, "sdr") == 0 ? 1 : 0;
                if (!m || !dcbp_is_ui_tsharp(w))
                    continue;
                last = uim_base(w);
                if (g_fg_uim_okn < 8)
                    g_fg_uim_okbase[g_fg_uim_okn] = last, g_fg_uim_okmode[g_fg_uim_okn++] = m;
            }
            fclose(f);
        }
        /* where the game's UI was last time (the search's or a check's confirmation), unless /data/ps5-fg/switches/uidesc.txt
         * named a layer */
        if (last && uim_base(g_mv_ui_words) == 0xfbdd080000ull && last != 0xfbdd080000ull)
        {
            uim_words(last, g_mv_ui_words);
            g_fg_ui_mapped = false; /* the worker's mapping walk checks this base before a mask pass reads it */
        }
        const uint8_t km = uim_okmodes(uim_base(g_mv_ui_words));
        g_fg_uim_known[0] = (km & 1u) != 0;
        g_fg_uim_known[1] = (km & 2u) != 0;
        flog(L, "mvfg: UI layer %#llx confirmed in an earlier session: SDR %s, HDR %s (%s)\n",
             (unsigned long long)(((uint64_t)(g_mv_ui_words[1] & 0xffu) << 32 | g_mv_ui_words[0]) << 8),
             g_fg_uim_known[0] ? "yes - masks on at start" : "no", g_fg_uim_known[1] ? "yes - masks on at start" : "no",
             f ? FG_UIMASK_OK_FILE : "no " FG_UIMASK_OK_FILE " yet");
    }
    const VkDescriptorType SI = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                           ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    const VkDescriptorType t0[] = {SI, SI, SB, SB}, t1[] = {SB, ST, SB, ST, ST}, t2[] = {ST, SB}, t3[] = {ST, SB, ST, ST},
                           t4[] = {ST, ST}, t6[] = {CS, CS, ST, SB, SB, SB, ST, SB}, t8[] = {ST, SB, SB, SB},
                           t11[] = {SI, SB, SB}, t12[] = {SB, SB, SB}, t13[] = {SB, SI, SB};
    const uint64_t c0 = tsc();
#if G6_PROF
    lsfg_heap_dump("before MOTION's pipelines");
#endif
#if G6_PROF
    bool ok = fg_pass(device, 0, t0, 4) && fg_pass(device, 1, t1, 5) && fg_pass(device, 2, t2, 2) &&
              fg_pass(device, 3, t3, 4) && fg_pass(device, 4, t4, 2) && fg_pass(device, 5, t4, 2);
    lsfg_heap_dump("before MOTION's pass 6");
    ok = ok && fg_pass(device, 6, t6, 8);
    lsfg_heap_dump("after MOTION's pass 6");
    ok = ok && fg_pass(device, 7, t6, 8) && fg_pass(device, 8, t6, 8) && fg_pass(device, 9, t6, 8) &&
         fg_pass(device, 10, t8, 4) && fg_pass(device, 11, t11, 3) && fg_pass(device, 12, t12, 3) &&
         fg_pass(device, 13, t13, 3);
#else
    const bool ok = fg_pass(device, 0, t0, 4) && fg_pass(device, 1, t1, 5) && fg_pass(device, 2, t2, 2) &&
                    fg_pass(device, 3, t3, 4) && fg_pass(device, 4, t4, 2) && fg_pass(device, 5, t4, 2) &&
                    fg_pass(device, 6, t6, 8) && fg_pass(device, 7, t6, 8) && fg_pass(device, 8, t6, 8) &&
                    fg_pass(device, 9, t6, 8) && fg_pass(device, 10, t8, 4) && fg_pass(device, 11, t11, 3) &&
                    fg_pass(device, 12, t12, 3) && fg_pass(device, 13, t13, 3);
#endif
    flog(L, "mvfg: 13 pipelines -> %s (%llu ms)\n", ok ? "ok" : "FAILED", (unsigned long long)(TSC_NS(c0, tsc()) / 1000000ull));
    if (!ok)
        return;

    /* resources (~230 MB from the pool) */
    const size_t rn = (size_t)FG_RW * FG_RH;
    void *tags_mapped = nullptr;
    g_fg_snap = fg_buffer(allocator, rn * 8u * 3u, false, nullptr);
    g_fg_keys = fg_buffer(allocator, rn * 4u * 2u, false, nullptr);
    g_fg_tags = fg_buffer(allocator, FG_TAGS_BYTES, true, &tags_mapped);
    g_fg_masks = fg_buffer(allocator, FG_MASK_BYTES, false, nullptr); /* phase 2: ~6 MB */
    g_fg_dil = fg_image(device, allocator, FG_RW, FG_RH);
    bool res = g_fg_snap && g_fg_keys && g_fg_tags && tags_mapped && g_fg_dil && g_fg_masks;
    for (int l = 0; l <= FG_LEVELS; l++)
    {
        g_fg_lvl_w[l] = l == 0 ? FG_RW : (g_fg_lvl_w[l - 1] + 1) / 2;
        g_fg_lvl_h[l] = l == 0 ? FG_RH : (g_fg_lvl_h[l - 1] + 1) / 2;
        for (int h = 0; h < 2; h++)
        {
            g_fg_lvl[h][l] = fg_image(device, allocator, g_fg_lvl_w[l], g_fg_lvl_h[l]);
            res = res && g_fg_lvl[h][l];
        }
    }
    if (tags_mapped)
    {
        memset(tags_mapped, 0xff, FG_TAGS_BYTES); /* no frame has a snapshot (or a UI mask) yet */
        g_fg_tags_cpu = (volatile uint32_t *)tags_mapped;
        g_fg_tags_cpu[9] = 0; /* NaN / Inf replaced: MOTION, FSR3 */
        g_fg_tags_cpu[10] = 0;
        g_fg_tags_cpu[11] = 0; /* finite but too long, left as they are: MOTION or FSR3 (12..14: FSR3's frame tags) */
        for (int k = FG_TAG_UIMO + 1; k <= FG_TAG_UIMO + 8; k++)
            if (k != FG_TAG_UIMO + 6)
                ((uint32_t *)tags_mapped)[k] = 0u; /* UI motion's counters */
        ((uint32_t *)tags_mapped)[FG_TAG_MVC + 0] = ((uint32_t *)tags_mapped)[FG_TAG_MVC + 1] =
            ((uint32_t *)tags_mapped)[FG_TAG_MVC + 2] = 0u; /* #153's counters */
        ps5vk_flush_cpu_cache(tags_mapped, FG_TAGS_BYTES);
        g_fg_tags_mapped = tags_mapped;
    }
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    res = res && vkCreateSampler(device, &sci, nullptr, &g_fg_sampler) == VK_SUCCESS;
    flog(L, "mvfg: buffers + images (~%zu MB, UI masks %zu KB) + sampler -> %s\n",
         (rn * 8u * 3u + rn * 8u + rn * 8u * 3u + rn * 8u) >> 20, (FG_MASK_BYTES) >> 10, res ? "ok" : "FAILED");
    if (!res)
        return;

    /* descriptor sets */
    {
        VkDescriptorPoolSize ps[4] = {{SI, 12}, {SB, 152}, {ST, 128}, {CS, 32}}; /* main's and #153's additions */
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 92;
        ci.poolSizeCount = 4;
        ci.pPoolSizes = ps;
        if (vkCreateDescriptorPool(device, &ci, nullptr, &g_fg_pool) != VK_SUCCESS)
        {
            flog(L, "mvfg: descriptor pool FAILED\n");
            return;
        }
    }
    auto alloc_set = [&](int pass) {
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_fg_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_fg_dsl[pass];
        VkDescriptorSet s = VK_NULL_HANDLE;
        return vkAllocateDescriptorSets(device, &ai, &s) == VK_SUCCESS ? s : VK_NULL_HANDLE;
    };
    const VkDeviceSize snap_bytes = rn * 8u * 3u, keys_bytes = rn * 4u * 2u;
    fg_writer w;
    bool sets = true;
    g_fg_set_snap = alloc_set(0);
    w.begin(g_fg_set_snap);
    w.image(SI, g_mv_views[0]); /* the game's motion (raw words installed per block) */
    w.image(SI, g_mv_views[1]); /* the game's depth */
    w.buffer(g_fg_snap, snap_bytes);
    w.buffer(g_fg_tags, FG_TAGS_BYTES);
    w.commit(device);
    g_fg_set_prep = alloc_set(1);
    w.begin(g_fg_set_prep);
    w.buffer(g_fg_snap, snap_bytes);
    w.image(ST, g_fg_dil);
    w.buffer(g_fg_keys, keys_bytes);
    w.image(ST, g_fg_lvl[0][0]);
    w.image(ST, g_fg_lvl[1][0]);
    w.commit(device);
    g_fg_set_scatter = alloc_set(2);
    w.begin(g_fg_set_scatter);
    w.image(ST, g_fg_dil);
    w.buffer(g_fg_keys, keys_bytes);
    w.commit(device);
    g_fg_set_scatter2 = alloc_set(3);
    w.begin(g_fg_set_scatter2);
    w.image(ST, g_fg_dil);
    w.buffer(g_fg_keys, keys_bytes);
    w.image(ST, g_fg_lvl[0][0]);
    w.image(ST, g_fg_lvl[1][0]);
    w.commit(device);
    sets = g_fg_set_snap && g_fg_set_prep && g_fg_set_scatter && g_fg_set_scatter2;
    for (int h = 0; h < 2; h++)
        for (int l = 0; l < FG_LEVELS; l++)
        {
            g_fg_set_down[h][l] = alloc_set(4);
            w.begin(g_fg_set_down[h][l]);
            w.image(ST, g_fg_lvl[h][l]);
            w.image(ST, g_fg_lvl[h][l + 1]);
            w.commit(device);
            g_fg_set_up[h][l] = alloc_set(5);
            w.begin(g_fg_set_up[h][l]);
            w.image(ST, g_fg_lvl[h][l]);
            w.image(ST, g_fg_lvl[h][l + 1]);
            w.commit(device);
            sets = sets && g_fg_set_down[h][l] && g_fg_set_up[h][l];
        }
    for (int h = 0; h < 2; h++)
    {
        g_fg_set_hole[h] = alloc_set(10);
        w.begin(g_fg_set_hole[h]);
        w.image(ST, g_fg_lvl[h][0]);
        w.buffer(g_fg_keys, keys_bytes);
        w.buffer(g_fg_snap, snap_bytes);
        w.buffer(g_fg_tags, FG_TAGS_BYTES);
        w.commit(device);
        sets = sets && g_fg_set_hole[h];
    }
    for (int r = 0; r < 3; r++)
        for (int g = 0; g < 2; g++)
            for (int target = 0; target < 2; target++)
            {
                const VkImageView a = g_backend->FrameView((uint64_t)((r + 2) % 3)); /* frame count - 1 */
                const VkImageView b = g_backend->FrameView((uint64_t)r);             /* frame count */
                const VkImageView out = g_backend->OutputView((uint32_t)g, (uint32_t)target);
                if (!a || !b || !out)
                {
                    sets = false;
                    continue;
                }
                g_fg_set_resolve[r][g][target] = alloc_set(6);
                w.begin(g_fg_set_resolve[r][g][target]);
                w.image(CS, a, g_fg_sampler);
                w.image(CS, b, g_fg_sampler);
                w.image(ST, g_fg_lvl[g][0]);
                w.buffer(g_fg_keys, keys_bytes);
                w.buffer(g_fg_snap, snap_bytes);
                w.buffer(g_fg_tags, FG_TAGS_BYTES);
                w.image(ST, out);
                w.buffer(g_fg_masks, FG_MASK_BYTES);
                w.commit(device);
                sets = sets && g_fg_set_resolve[r][g][target];
            }
    /* phase 2: the UI mask pass reads the game's UI layer through mvview's colour view (its raw words are installed
     * right before each dispatch: the driver's 8 raw-view slots are all taken - mvview 3, lsfg_hdr 5) */
    g_fg_set_uimask = alloc_set(11); /* #138's pass 10 is 11 here */
    if (g_fg_set_uimask)
    {
        w.begin(g_fg_set_uimask);
        w.image(SI, g_mv_views[2]);
        w.buffer(g_fg_masks, FG_MASK_BYTES);
        w.buffer(g_fg_tags, FG_TAGS_BYTES);
        w.commit(device);
    }
    /* UI motion (PASS 11): the masks (its tile results and lists are in the same buffer), frame j's vectors, the tags */
    g_fg_set_uimo = alloc_set(12); /* #163's 11 */
    if (g_fg_set_uimo)
    {
        w.begin(g_fg_set_uimo);
        w.buffer(g_fg_masks, FG_MASK_BYTES);
        w.buffer(g_fg_snap, snap_bytes);
        w.buffer(g_fg_tags, FG_TAGS_BYTES);
        w.commit(device);
    }
    flog(L, "mvfg: UI motion set -> %s\n", g_fg_set_uimo ? "ok" : "FAILED (UI is held, not moved)");
    flog(L, "mvfg: UI mask set -> %s (layer %#llx)\n", g_fg_set_uimask ? "ok" : "FAILED (no exact UI masks)",
         (unsigned long long)(((uint64_t)(g_mv_ui_words[1] & 0xffu) << 32 | g_mv_ui_words[0]) << 8));
    g_fg_ready = sets;
    flog(L, "mvfg: descriptor sets -> %s; %s (the default generator; /data/ps5-fg/switches/lsfg or the menu picks LSFG)\n",
         sets ? "ok" : "FAILED",
         sets ? "READY" : "not available");
}

/* the resolve sets over the sharpening pass's three pictures (post_rcas.inc calls this once they exist) */
static bool mvfg_post_sets(VkDevice device, VkDescriptorPool pool, const VkImageView post_view[3])
{
    if (!g_fg_ready || !g_backend)
        return false;
    const VkDescriptorType ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    const size_t rn = (size_t)FG_RW * FG_RH;
    const VkDeviceSize snap_bytes = rn * 8u * 3u, keys_bytes = rn * 4u * 2u;
    fg_writer w;
    bool ok = true;
    for (int r = 0; r < 3; r++)
        for (int g = 0; g < 2; g++)
            for (int target = 0; target < 2; target++)
            {
                const VkImageView out = g_backend->OutputView((uint32_t)g, (uint32_t)target);
                VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                ai.descriptorPool = pool;
                ai.descriptorSetCount = 1;
                ai.pSetLayouts = &g_fg_dsl[6];
                VkDescriptorSet set = VK_NULL_HANDLE;
                if (!out || vkAllocateDescriptorSets(device, &ai, &set) != VK_SUCCESS || !set)
                {
                    ok = false;
                    continue;
                }
                g_fg_set_resolve_post[r][g][target] = set;
                w.begin(set);
                w.image(CS, post_view[(r + 2) % 3], g_fg_sampler); /* frame count - 1, sharpened */
                w.image(CS, post_view[r], g_fg_sampler);           /* frame count, sharpened */
                w.image(ST, g_fg_lvl[g][0]);
                w.buffer(g_fg_keys, keys_bytes);
                w.buffer(g_fg_snap, snap_bytes);
                w.buffer(g_fg_tags, FG_TAGS_BYTES); /* the UI masks' tags are 16.. (was 64 bytes: out of range) */
                w.image(ST, out);
                w.buffer(g_fg_masks, FG_MASK_BYTES); /* binding 8, as the unsharpened sets (was left unwritten) */
                w.commit(device);
            }
    g_fg_post_sets = ok;
    return ok;
}

/* with the live switches (the worker thread) */
/* the reghook's view of the registrations, for the worker log at every format event (what the game did, if anything) */
static void mvfg_log_reg(const char *why)
{
    const volatile struct reg_shared *r = (const volatile struct reg_shared *)REG_STRUCT_ADDR;
    if (r->magic != REG_MAGIC)
    {
        flog("/data/ps5-fg/logs/ps5-worker.txt", "reg: %s (no reghook struct)\n", why);
        return;
    }
    flog("/data/ps5-fg/logs/ps5-worker.txt",
         "reg: %s | game calls %llu, combined %llu (last rc %lld), expanded %llu, total %llu | last handle %#llx set %llu "
         "start %llu count %llu attr %#llx | game buffers (latest registration) %#llx %#llx | attr1 %016llx %016llx "
         "%016llx %016llx %016llx %016llx %016llx %016llx\n",
         why, (unsigned long long)r->seen_calls, (unsigned long long)r->expand_count, (long long)r->expand_rc,
         (unsigned long long)r->expanded, (unsigned long long)r->final_count, (unsigned long long)r->last[0],
         (unsigned long long)r->last[1], (unsigned long long)r->last[2], (unsigned long long)r->last[3],
         (unsigned long long)r->last[4], (unsigned long long)r->game_bufs[0], (unsigned long long)r->game_bufs[1],
         (unsigned long long)r->attr1[0],
         (unsigned long long)r->attr1[1], (unsigned long long)r->attr1[2], (unsigned long long)r->attr1[3],
         (unsigned long long)r->attr1[4], (unsigned long long)r->attr1[5], (unsigned long long)r->attr1[6],
         (unsigned long long)r->attr1[7]);
}

/* after the detector, every poll: the format our buffers were registered with vs the game's now (g_fg_fmt_block) */
static void mvfg_check_reg_format(void)
{
    const volatile struct reg_shared *r = (const volatile struct reg_shared *)REG_STRUCT_ADDR;
    const uint64_t ex = r->magic == REG_MAGIC ? r->expand_count : 0;
    const uint64_t now = tsc();
    if (ex != g_fg_reg_expands)
    {
        if (g_fg_reg_expands != ~0ull)
        {
            g_fg_reg_change_tsc = now | 1u; /* never 0 */
            mvfg_log_reg("our buffers were registered again");
        }
        g_fg_reg_expands = ex;
        g_fg_reg_fmt = -1;
    }
    /* learned only from a settled answer: the detector has voted and has no change pending, and a new registration is
     * at least 2 s old (the game may still present the old format right after it) */
    if (g_fg_reg_fmt < 0 && g_fg_hdr_voted && g_fg_hdr_votes == 0 &&
        (g_fg_reg_change_tsc == 0 || TSC_NS(g_fg_reg_change_tsc, now) > 2000000000ull))
    {
        g_fg_reg_fmt = g_fg_hdr ? 1 : 0;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: our display buffers are registered as %s\n",
             g_fg_reg_fmt ? "10-bit (HDR)" : "8-bit (SDR)");
    }
    /* also when the detector and the registered format disagree (8-bit registered, 10-bit content): the game switched
     * HDR without registering, or the detector misreads the picture - either way the game's own frames are shown */
    const bool block = (g_fg_reg_fmt >= 0 && (g_fg_hdr ? 1 : 0) != g_fg_reg_fmt) || g_fg_veto_clash;
    if (block == g_fg_fmt_block)
        return;
    g_fg_fmt_block = block;
    g_fg_fmt_blocks += block ? 1u : 0u;
    flog("/data/ps5-fg/logs/ps5-worker.txt", "live: %s\n",
         block ? (g_fg_veto_clash ? "the game's buffers look 10-bit but are registered 8-bit (HDR switched in-game?): "
                                    "frame generation PAUSED, the game's own frames are shown"
                                  : "the game's display buffers changed format (HDR switched in-game?) but ours are still "
                                    "registered with the old one: frame generation PAUSED, the game's own frames are shown")
               : "the game's display buffers match ours again: frame generation can re-arm");
    mvfg_log_reg(block ? "format changed" : "format matches");
}

#if G6_FSR3
static bool fsr3_active(void); /* fsr3.inc (included after this file): FSR3 selected and running */
#endif
/* phase 2: may the mask pass read the UI layer? (the GPU must never read unmapped memory) */
/* the game's reset remade its images (upscale_live.inc): the UI layer the masks read is not known again until the chain
 * scan or the search finds it. No mask pass meanwhile: the old address holds other data, and masks from it are noise. */
static volatile bool g_fg_uim_relocate = false;
static bool mvfg_uimask_can(void)
{
    return g_fg_uimask_want && g_fg_ui_mapped && !g_fg_uim_relocate && g_fg_set_uimask != VK_NULL_HANDLE;
}

/* the present thread, after block seq's chain ran: pass 7 half_ 2's counts -> the masks on / off. On after 2 checks in
 * a row that agree (SDR: >= 80 % of grid points in B's opaque mask are 255 in B; HDR: brightness r >= 0.90), off after
 * 3 that do not. */
static void mvfg_after_chain(uint64_t seq, bool ran)
{
    if (g_fg_uimask_reset)
    {
        g_fg_uimask_reset = false;
        g_fg_uim_good_run = g_fg_uim_bad_run = 0;
    }
    if (g_fg_uim_newlayer) /* the worker took another layer (the search): its checks start from nothing */
    {
        g_fg_uim_newlayer = false;
        g_fg_uim_good_run = g_fg_uim_bad_run = 0;
        g_fg_uim_fail_run = 0;
        g_fg_uim_confirmed = false;
        g_fg_uim_distrust = false;
    }
    if (!g_fg_tags_mapped)
        return;
    volatile uint32_t *const t = (volatile uint32_t *)g_fg_tags_mapped;
    const char *const L = "/data/ps5-fg/logs/ps5-worker.txt";
    /* diagnostics: the first 3 of each reason, with the tags, and a summary every 9600 frames (~80 s at 120 Hz): a
     * /data write can take 100-200 ms (#93), and this is the present thread */
    auto skip = [&](int why) {
        const uint64_t n = ++g_fg_uim_skip[why];
        if (n <= 3)
        {
            static const char *const what[4] = {"its chain did not run", "no check stamp", "B had no mask",
                                                "the next check came in while reading"};
            flog(L, "uimask: block %llu gave no check (%s, #%llu) | mask tags %08x %08x %08x, pass 11 saw %ux%u for "
                    "frame %u, stamp %u, count[0] %08x | masks %s, mask passes %llu, check blocks %llu\n",
                 (unsigned long long)seq, what[why], (unsigned long long)n, t[FG_TAG_UIM], t[FG_TAG_UIM + 1],
                 t[FG_TAG_UIM + 2], t[FG_TAG_UISIZE] >> 16, t[FG_TAG_UISIZE] & 0xffffu, t[FG_TAG_UIRAN],
                 t[FG_TAG_UISTAMP], t[FG_TAG_UISCNT], g_fg_uimask_on ? "ON" : "off", (unsigned long long)g_fg_uim_passes,
                 (unsigned long long)g_fg_uim_check_blocks);
        }
    };
    if ((++g_fg_uim_calls % 9600) == 0)
        flog(L, "uimask: summary at block %llu: checks %llu (too little UI %llu, disagreed %llu), no check recorded %llu, "
                "skipped: not run %llu, no stamp %llu, no mask in B %llu, overwritten %llu, partial %llu | mask passes %llu, "
                "check blocks %llu, masks %s (ons %llu)\n",
             (unsigned long long)seq, (unsigned long long)g_fg_uim_checks, (unsigned long long)g_fg_uim_few,
             (unsigned long long)g_fg_uim_disagree, (unsigned long long)g_fg_uim_none,
             (unsigned long long)g_fg_uim_skip[0],
             (unsigned long long)g_fg_uim_skip[1], (unsigned long long)g_fg_uim_skip[2],
             (unsigned long long)g_fg_uim_skip[3], (unsigned long long)g_fg_uim_partial, (unsigned long long)g_fg_uim_passes,
             (unsigned long long)g_fg_uim_check_blocks, g_fg_uimask_on ? "ON" : "off", (unsigned long long)g_fg_uim_ons);
    if ((g_fg_uim_calls % 2400) == 0 && g_fg_uimo_blocks)
    {
        ps5vk_flush_cpu_cache(g_fg_tags_mapped, FG_TAGS_BYTES);
        static uint32_t last[7] = {};
        const uint32_t now[7] = {t[FG_TAG_UIMO + 2], t[FG_TAG_UIMO + 3], t[FG_TAG_UIMO + 1], t[FG_TAG_UIMO + 4],
                                 t[FG_TAG_UIMO + 5], t[FG_TAG_UIMO + 7], t[FG_TAG_UIMO + 8]};
        flog(L, "uimotion: at block %llu (%s, %llu blocks with it): tiles with UI %u, moving %u (rescued %u, searched %u), "
                "unsure %u, slow %u, list overflows %u (since the last line)\n",
             (unsigned long long)seq, g_fg_uimo_on ? "on" : "OFF", (unsigned long long)g_fg_uimo_blocks,
             now[1] - last[1], now[0] - last[0], now[5] - last[5], now[6] - last[6], now[3] - last[3], now[4] - last[4],
             now[2] - last[2]);
        memcpy(last, now, sizeof(last));
    }
    if (g_fg_uim_passes == 0)
        return; /* the mask pass never ran (LSFG, unmapped, switched off): nothing to say */
    /* switched off (menu OFF, /data/ps5-fg/switches/nouimask) or unmapped: a check recorded before that may still arrive -
     * it must not count towards turning the masks back on (emoose's log: ON logged right after the switch-off, then
     * OFF again). The streaks start over when they are wanted again. */
    if (!mvfg_uimask_can())
    {
        g_fg_uim_good_run = g_fg_uim_bad_run = 0;
        g_fg_uim_none++;
        return;
    }
    /* confirmed in an earlier session (this console, these words, this mode): on now, the checks below go on */
    if (!g_fg_uimask_on && !g_fg_uim_distrust && g_fg_uim_known[g_fg_hdr ? 1 : 0])
    {
        g_fg_uimask_on = true;
        g_fg_uim_ons++;
        flog(L, "uimask: ON at block %llu (%s: this UI layer was confirmed in an earlier session, %s): the exact UI masks "
                "replace the HUD rules, the self-check goes on\n",
             (unsigned long long)seq, g_fg_hdr ? "HDR" : "SDR", FG_UIMASK_OK_FILE);
    }
    if (g_fg_uim_rec[seq & 63u] != seq + 1)
    {
        g_fg_uim_none++; /* the worker recorded no check in this block */
        return;
    }
    ps5vk_flush_cpu_cache(g_fg_tags_mapped, FG_TAGS_BYTES); /* the GPU wrote them: drop the CPU's (clean) lines */
    if (!ran)
    {
        skip(0);
        return;
    }
    if (t[FG_TAG_UISTAMP] != (uint32_t)seq)
    {
        skip(1);
        return;
    }
    uint32_t nset = 0, ngood = 0, nwords = 0;
    uint64_t missing = 0;
    for (int i = 0; i < 32; i++)
    {
        const uint32_t v = t[FG_TAG_UISCNT + i];
        if (v == 0xffffffffu)
        {
            missing |= 1ull << i;
            continue;
        }
        nwords++;
        nset += v >> 16;
        ngood += v & 0xffffu;
    }
    if (missing && ++g_fg_uim_partial <= 3)
        flog(L, "uimask: block %llu: %u of 32 count words arrived (missing %016llx; word 0 %08x, 31 %08x)\n",
             (unsigned long long)seq, nwords, (unsigned long long)missing, t[FG_TAG_UISCNT], t[FG_TAG_UISCNT + 31]);
    if (nwords < 32)
    {
        skip(2);
        return;
    }
    ps5vk_flush_cpu_cache((const void *)g_fg_tags_cpu, FG_TAGS_BYTES);
    if (t[FG_TAG_UISTAMP] != (uint32_t)seq)
    {
        skip(3);
        return;
    }
    double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
    for (int i = 0; i < 32; i++)
    {
        float f[5];
        for (int k = 0; k < 5; k++)
        {
            const uint32_t w = t[FG_TAG_UISTAT + i * 5 + k];
            memcpy(&f[k], &w, 4);
        }
        sx += f[0], sy += f[1], sxx += f[2], syy += f[3], sxy += f[4];
    }
    const double n = (double)nset;
    const double vx = n > 0 ? sxx / n - (sx / n) * (sx / n) : 0, vy = n > 0 ? syy / n - (sy / n) * (sy / n) : 0;
    const double cov = n > 0 ? sxy / n - (sx / n) * (sy / n) : 0;
    const double r = vx > 0 && vy > 0 ? cov / __builtin_sqrt(vx * vy) : 0;
    const bool hdr = g_fg_hdr;
    g_fg_uim_checks++;
    g_fg_uim_last_set = nset;
    g_fg_uim_last_good = ngood;
    if (g_fg_uim_checks <= 3 || (g_fg_uim_checks % 2400) == 0)
        flog(L, "uimask: check %llu (block %llu, %s): %u grid points in B's opaque mask, %u of them 255 in B, brightness "
                "r %.3f (UI spread %.1f) | masks %s, passes %llu, too little UI %llu, disagreed %llu\n",
             (unsigned long long)g_fg_uim_checks, (unsigned long long)seq, hdr ? "HDR" : "SDR", nset, ngood, r,
             vx > 0 ? __builtin_sqrt(vx) : 0.0, g_fg_uimask_on ? "ON" : "off", (unsigned long long)g_fg_uim_passes,
             (unsigned long long)g_fg_uim_few, (unsigned long long)g_fg_uim_disagree);
    /* too little to judge: under 8 points, or a UI of one brightness (no correlation to measure) */
    if (nset < 8 || vx < 100.0)
    {
        g_fg_uim_few++;
        uim_no_agreement();
        return;
    }
    /* SDR: the alpha mark AND the brightness; HDR: the brightness, as before. 2026-12-03 (owner's PS5 Pro 13.00, PSSR at
     * 35 %): the layer read there was not the UI (its SHOW view: blocks over the road and the trees), yet a few checks
     * passed the mark test (109 of 109 points) at brightness r -0.35 .. 0.20 - the masks came on for a few blocks at a
     * time and the layer was remembered for the next session. The right layer's r is 0.995 .. 0.999 (#138, offline). */
    const bool bright = r >= 0.90;
    if (hdr ? bright : bright && (uint64_t)ngood * 5u >= (uint64_t)nset * 4u)
    {
        g_fg_uim_bad_run = 0;
        g_fg_uim_fail_run = 0;
        g_fg_uim_confirmed = true;
        if (++g_fg_uim_good_run >= 2 && !g_fg_uimask_on)
        {
            g_fg_uimask_on = true;
            g_fg_uim_ons++;
            g_fg_uim_distrust = false;
            flog(L, "uimask: ON at block %llu (%s: %u of %u mask points are the game's UI mark, brightness r %.3f): "
                    "the exact UI masks replace the HUD rules\n",
                 (unsigned long long)seq, hdr ? "HDR" : "SDR", ngood, nset, r);
            if (!g_fg_uim_known[hdr ? 1 : 0]) /* once a layer and mode: the next sessions start with the masks on */
            {
                g_fg_uim_known[hdr ? 1 : 0] = true;
                FILE *const f = fopen(FG_UIMASK_OK_FILE, "a");
                if (f)
                {
                    const uint32_t *const w = g_mv_ui_words;
                    fprintf(f, "%08x %08x %08x %08x %08x %08x %08x %08x %s\n", w[0], w[1], w[2], w[3], w[4], w[5], w[6],
                            w[7], hdr ? "hdr" : "sdr");
                    fclose(f);
                }
                flog(L, "uimask: this UI layer (%s) remembered in %s -> %s\n", hdr ? "HDR" : "SDR", FG_UIMASK_OK_FILE,
                     f ? "ok" : "FAILED");
            }
        }
    }
    else
    {
        g_fg_uim_good_run = 0;
        g_fg_uim_disagree++;
        uim_no_agreement();
        if (++g_fg_uim_bad_run >= 3 && g_fg_uimask_on)
        {
            g_fg_uimask_on = false;
            g_fg_uim_distrust = true; /* not the remembered layer's word again this session: an agreeing check first */
            flog(L, "uimask: OFF at block %llu (%s: %u of %u mask points are the game's UI mark, brightness r %.3f - 3 "
                    "checks in a row disagree): back to the HUD rules\n",
                 (unsigned long long)seq, hdr ? "HDR" : "SDR", ngood, nset, r);
        }
    }
}

static void mvfg_poll(void)
{
    /* a game reset ran (a live output or render resolution change): look for the UI layer again, both ways */
    {
        static uint32_t resets_seen = 0;
        const uint32_t resets = __atomic_load_n(&g_ul_resets_done, __ATOMIC_ACQUIRE);
        if (resets != resets_seen)
        {
            resets_seen = resets;
            g_fg_uim_relocate = true;
            g_fg_uimask_on = false;
            g_fg_uim_distrust = false;
            g_fg_uim_layer_found = false;
            g_fg_uim_searches = 0;
            g_fg_uimask_reset = true;
            g_fg_uim_newlayer = true;
            g_uiauto_tries = 0;
            g_uiauto_flips = 0;
            __atomic_store_n(&g_uiauto_state, 0, __ATOMIC_RELEASE);
            g_fg_uim_search_want = true;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "uimask: the game reset (its images were remade): no masks "
                 "until its UI layer is found again\n");
        }
    }
    /* the UI layer search (g_fg_uim_search_want): one frame captured; the layer found is checked like any other, once
     * the mapping walk below has found it mapped (the mask pass reads nothing before that) */
    if (g_fg_uim_search_want && dcbp_idle())
    {
        g_fg_uim_search_want = false;
        if (g_fg_uimask_want && g_fg_uim_searches < UIM_SEARCHES && dcbp_arm(true))
            flog("/data/ps5-fg/logs/ps5-worker.txt", "uimask: no check agreed in %u - looking for the game's UI layer in one frame's "
                 "draws (search %d of %d)\n", UIM_SEARCH_AFTER, ++g_fg_uim_searches, UIM_SEARCHES);
    }
    if (g_dcbp_ui_ready)
    {
        g_dcbp_ui_ready = 0;
        const uint64_t cur = uim_base(g_mv_ui_words);
        if (g_dcbp_ui_n != 0)
            g_fg_uim_relocate = false;
        if (g_dcbp_ui_n == 0)
            flog("/data/ps5-fg/logs/ps5-worker.txt", "uimask: no UI layer in that frame's draws (no UI drawn then?) - %s\n",
                 g_fg_uim_searches < UIM_SEARCHES ? "another search later" : "no more searches this session");
        else if (g_dcbp_ui_base[0] == cur && (g_fg_uim_layer_found = true))
            flog("/data/ps5-fg/logs/ps5-worker.txt", "uimask: the game's UI layer is the one in use (%#llx, %u table(s)) - the checks go on\n",
                 (unsigned long long)cur, g_dcbp_ui_uses[0]);
        else
        {
            const uint64_t b = g_dcbp_ui_base[0];
            uim_words(b, g_mv_ui_words); /* the worker's: the next mask pass reads it, once mapped */
            g_fg_uim_layer_found = true; /* the game's compose draw reads it: no further searches */
            g_fg_ui_mapped = false;
            g_fg_uimask_on = false;
            const uint8_t km = uim_okmodes(b);
            g_fg_uim_known[0] = (km & 1u) != 0;
            g_fg_uim_known[1] = (km & 2u) != 0;
            g_fg_uimask_reset = true;
            g_fg_uim_newlayer = true;
            const uint32_t *const w = g_mv_ui_words;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "uimask: the game's UI layer is %#llx (read by its UI compose draw; %u table(s)%s), "
                 "not %#llx - in use now, the checks decide (descriptor %08x %08x %08x %08x %08x %08x %08x %08x)\n",
                 (unsigned long long)b, g_dcbp_ui_uses[0], g_dcbp_ui_n > 1 ? ", more than one found: the most used" : "",
                 (unsigned long long)cur, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
    }
    /* phase 2: the switch and the UI layer's mapping (a GPU read of unmapped memory is far worse than no masks) */
    {
        /* #153 (Arctco): the UI layer's T# read from the frame's command chain once a session (dcbprobe.inc uiauto_*),
         * before any check - taken when it has the UI layer's whole descriptor (dcbp_is_ui_tsharp) and is not the one in
         * use; the checks then decide, as for the search's layer. The mapping walk below checks it before a mask pass. */
        static bool logged = false;
        static uint64_t logged_base = 0;
        static uint64_t scan_said = ~0ull; /* TEST 5N: the last scan answer logged (the scan repeats every ~10 s) */
        static uint32_t scans = 0;
        if (__atomic_load_n(&g_uiauto_state, __ATOMIC_ACQUIRE) == 1)
        {
            const uint64_t ab = uim_base(g_uiauto_words), cur = uim_base(g_mv_ui_words);
            const bool sig = dcbp_is_ui_tsharp(g_uiauto_words);
            __atomic_store_n(&g_uiauto_state, 2, __ATOMIC_RELEASE);
            scans++;
            const uint64_t said = sig ? ab : 1ull;
            if (said != scan_said || ab != cur || !g_fg_uim_layer_found)
                flog("/data/ps5-fg/logs/ps5-worker.txt", "uimask: the chain scan found UI layer %#llx (%llu us, %u links, try %u, "
                                                         "scan %u)%s\n",
                     (unsigned long long)ab, (unsigned long long)g_uiauto_us, g_uiauto_links, g_uiauto_tries, scans,
                     !sig ? " - not the UI layer's whole descriptor, ignored"
                          : ab == cur ? " - the one in use" : " - in use now, the checks decide");
            scan_said = said;
            if (sig)
                g_fg_uim_relocate = false;
            if (sig && ab == cur)
                g_fg_uim_layer_found = true;
            if (sig && ab != cur)
            {
                uim_words(ab, g_mv_ui_words);
                g_fg_uimask_on = false;
                const uint8_t km = uim_okmodes(ab);
                g_fg_uim_known[0] = (km & 1u) != 0;
                g_fg_uim_known[1] = (km & 2u) != 0;
                g_fg_uim_layer_found = true;
                g_fg_uimask_reset = true;
                g_fg_uim_newlayer = true;
            }
        }
        /* TEST 5N: the scan again every UIM_RESCAN_POLLS polls (above), from fresh kicks (kseq 0: the flip hook waits for
         * two new ones), unless uidesc.txt named the layer; a scan still trying is left alone, one that gave up (120
         * tries) starts over */
        {
            static uint32_t polls = 0;
            const int st = __atomic_load_n(&g_uiauto_state, __ATOMIC_ACQUIRE);
            if (!g_uiauto_manual && ++polls >= UIM_RESCAN_POLLS && (st == 2 || (st == 0 && g_uiauto_tries >= 120u)) &&
                __atomic_exchange_n(&g_uiauto_lock, 1, __ATOMIC_ACQUIRE) == 0)
            {
                polls = 0;
                g_uiauto_kseq = 0;
                g_uiauto_flips = 0;
                g_uiauto_tries = 0;
                __atomic_store_n(&g_uiauto_state, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_uiauto_lock, 0, __ATOMIC_RELEASE);
            }
        }
        const bool want = !sw_on("/data/ps5-fg/switches/nouimask");
        const uint64_t base = ((uint64_t)(g_mv_ui_words[1] & 0xffu) << 32 | g_mv_ui_words[0]) << 8;
        void *start = nullptr, *end = nullptr;
        uint32_t prot = 0;
        const int q = sceKernelQueryMemoryProtection
                          ? sceKernelQueryMemoryProtection((void *)(uintptr_t)base, &start, &end, &prot)
                          : -1;
        const uint64_t need_end = base + (uint64_t)FG_OW * FG_OH * 4ull;
        bool mapped = q == 0 && (uint64_t)(uintptr_t)start <= base;
        uint64_t covered = mapped ? (uint64_t)(uintptr_t)end : 0;
        int spans = mapped ? 1 : 0;
        while (mapped && covered < need_end && spans < 16)
        {
            void *s2 = nullptr, *e2 = nullptr;
            uint32_t p2 = 0;
            const int q2 = sceKernelQueryMemoryProtection((void *)(uintptr_t)covered, &s2, &e2, &p2);
            if (q2 != 0 || (uint64_t)(uintptr_t)s2 != covered || (uint64_t)(uintptr_t)e2 <= covered)
                mapped = false;
            else
                covered = (uint64_t)(uintptr_t)e2, spans++;
        }
        mapped = mapped && covered >= need_end;
        if (want != g_fg_uimask_want || mapped != g_fg_ui_mapped || !logged || base != logged_base)
        {
            logged_base = base;
            flog("/data/ps5-fg/logs/ps5-worker.txt",
                 "live: exact UI masks %s; UI layer %#llx %s (rc %d, %#llx .. %#llx prot %#x; %d mapping(s) to %#llx)\n",
                 want ? "wanted" : "OFF (/data/ps5-fg/switches/nouimask)", (unsigned long long)base,
                 mapped ? "mapped" : "NOT mapped - no mask pass", q, (unsigned long long)(uintptr_t)start,
                 (unsigned long long)(uintptr_t)end, prot, spans, (unsigned long long)covered);
            logged = true;
        }
        g_fg_uimask_want = want;
        const bool uimo = !sw_on("/data/ps5-fg/switches/nouimotion");
        if (uimo != g_fg_uimo_on)
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: UI motion %s\n",
                 uimo ? "on (UI that moves with the world is moved, not held)" : "OFF (/data/ps5-fg/switches/nouimotion: all UI held)");
        g_fg_uimo_on = uimo;
        const bool dbg = sw_on("/data/ps5-fg/switches/uimaskdebug");
        if (dbg != g_fg_uimask_debug)
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: UI mask debug view %s\n",
                 dbg ? "ON (/data/ps5-fg/switches/uimaskdebug: masked pixels magenta in the generated frames)" : "off");
        g_fg_uimask_debug = dbg;
        g_fg_ui_mapped = mapped;
        if (!mvfg_uimask_can() && g_fg_uimask_on)
        {
            g_fg_uimask_on = false;
            g_fg_uimask_reset = true;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "uimask: OFF (%s)\n",
                 !want ? "switched off" : "the layer is not mapped");
        }
    }
#if G6_PROF
    {
        uint32_t p = 0;
        for (int i = 0; i < FG_PROF_N; i++)
        {
            char path[64];
            snprintf(path, sizeof(path), "/data/ps5-fg/switches/prof-%s", FG_PROF_NAMES[i]);
            if (sw_on(path))
                p |= 1u << i;
        }
        if (p != g_fg_prof)
        {
            g_fg_prof = p;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: PROFILING switches %#x (parts of the block left out; the picture is wrong)\n",
                 (unsigned)p);
        }
    }
#endif
    const bool mask = !sw_on("/data/ps5-fg/switches/nohudmask");
    if (mask != g_fg_hud_mask)
    {
        g_fg_hud_mask = mask;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: mvfg HUD rectangles (minimap, compass) %s\n",
             mask ? "shown from the nearer real frame while up" : "interpolated like the rest");
    }
    const bool always = sw_on("/data/ps5-fg/switches/hudalways");
    static bool hud_logged = false;
    if (always != g_fg_hud_always || !hud_logged)
    {
        g_fg_hud_always = always;
        hud_logged = true;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: mvfg HUD boxes %s\n",
             always ? "always on, the minimap's own panel shape (/data/ps5-fg/switches/hudalways)"
                    : "only while the minimap / compass is seen on screen (the default)");
    }
    {
        const bool extra = !sw_on("/data/ps5-fg/switches/nohudextra");
        static bool logged = false;
        if (extra != g_fg_hud_extra || !logged)
        {
            g_fg_hud_extra = extra;
            logged = true;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: mvfg money / status bars / vehicle popup [pr-1160-quality r1] %s\n",
                 extra ? "each held by its own pixels while it is seen on screen"
                       : "interpolated like the rest");
        }
    }
    {
        const bool guard = !sw_on("/data/ps5-fg/switches/noguard");
        static bool logged = false;
        if (guard != g_fg_guard_on || !logged)
        {
            g_fg_guard_on = guard;
            logged = true;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: Guard %s\n",
                 guard ? "on (LSFG and MOTION: the player from the real frame inside her outline)" : "off (/data/ps5-fg/switches/noguard)");
        }
        const bool headfix = !sw_on("/data/ps5-fg/switches/noheadfix");
        static bool hf_logged = false;
        if (headfix != g_fg_headfix_on || !hf_logged)
        {
            g_fg_headfix_on = headfix;
            hf_logged = true;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: Guard head fix %s\n",
                 headfix ? "on (LSFG: invented pixels on her outline and around her from the real frame)"
                         : "off (/data/ps5-fg/switches/noheadfix)");
        }
    }
    {
        const bool edge = !sw_on("/data/ps5-fg/switches/noshadowedge");
        static bool logged = false;
        if (edge != g_fg_shadow_edge || !logged)
        {
            g_fg_shadow_edge = edge;
            logged = true;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: shadow edge fix %s\n",
                 edge ? "on, TEST 5J (MOTION and FSR3: the road moves under a still shadow's edge; /data/ps5-fg/switches/noshadowedge = off)"
                      : "off: the old hold (/data/ps5-fg/switches/noshadowedge)");
        }
    }
    {
        bool hdr = g_fg_hdr;
        const char *how = "found from the game's buffer";
        uint64_t fmt = 0;
        const int reg = mvfg_registered_fmt(&fmt);
        static uint64_t logged_fmt = ~0ull;
        if (reg != -2 && fmt != logged_fmt)
        {
            logged_fmt = fmt;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: the game registered its display buffers as pixel format %#llx: %s\n",
                 (unsigned long long)fmt,
                 reg == 0   ? "8 bits per channel, never unpacked"
                 : reg == 1 ? "10 bits per channel registered, the buffer test decides"
                 : reg == 2 ? "a format the passes cannot read: real frames only (please report the value)"
                            : "none recorded: the buffer test decides");
        }
        /* /data/ps5-fg/switches/hdr or ps5-fg-sdr: forced either way, the veto included */
        const int forced = sw_on("/data/ps5-fg/switches/hdr") ? 1 : (sw_on("/data/ps5-fg/switches/sdr") ? 0 : -1);
        /* (review of #42) kept while a registration is being recorded (reg -2): clearing it first let frame generation
         * run for one poll in the middle of a registration of a format the passes cannot read */
        if (reg != -2)
            g_fg_fmt_unknown = false;
        if (forced == 1 || forced == 0)
        {
            hdr = forced == 1, how = "forced by /data/ps5-fg/switches/hdr | -sdr", g_fg_hdr_voted = true;
            g_fg_veto_votes = 0, g_fg_veto_clash = false;
        }
        else if (reg == -2)
        {
            /* a registration is being recorded: decide next poll */
        }
        else if (reg == 0)
        {
            /* 8-bit registered: never unpack (the buffer test alone once took SDR frames for 10-bit on a base PS5 at
             * 4.51 - a flashing yellow wash). If the test keeps saying 10-bit the two disagree: paused, not guessed. */
            hdr = false, how = "registered 8-bit", g_fg_hdr_voted = true, g_fg_hdr_votes = 0;
            const int d = mvfg_detect_hdr();
            if (d == 0)
                g_fg_veto_votes = 0;
            else if (d == 1 && g_fg_veto_votes < 3)
                g_fg_veto_votes++;
            const bool clash = g_fg_veto_votes >= 3;
            if (clash != g_fg_veto_clash)
            {
                g_fg_veto_clash = clash;
                flog("/data/ps5-fg/logs/ps5-worker.txt", "live: buffer test vs registered format: %s\n",
                     clash ? "10-bit content on an 8-bit registration - they disagree" : "they agree again");
            }
        }
        else if (reg == 2)
        {
            g_fg_fmt_unknown = true; /* copy mode below: the real frames through, never a guess */
            g_fg_veto_votes = 0, g_fg_veto_clash = false;
        }
        else
        {
            g_fg_veto_votes = 0, g_fg_veto_clash = false;
            /* three polls in a row must agree before it changes (a black or a white screen says nothing). Until the
             * detector says something definite, generation stays in copy mode - a guess here writes garbage into our
             * display buffers and the game keeps presenting them. */
            const int d = mvfg_detect_hdr();
            if (d >= 0)
                g_fg_hdr_voted = true;
            if (d < 0 || (d == 1) == g_fg_hdr)
                g_fg_hdr_votes = 0;
            else if (++g_fg_hdr_votes >= 3)
                hdr = d == 1, g_fg_hdr_votes = 0;
        }
        if (hdr != g_fg_hdr)
        {
            g_fg_hdr = hdr;
            if (g_fg_uimask_on)
            {
                g_fg_uimask_on = false; /* the other mode's self-check must agree first */
                g_fg_uimask_reset = true;
                flog("/data/ps5-fg/logs/ps5-worker.txt", "uimask: OFF (the output changed to %s: checked again)\n",
                     hdr ? "HDR" : "SDR");
            }
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: mvfg display buffers are %s (%s)\n",
                 hdr ? "10-bit (HDR output): unpacked in the resolve pass" : "8-bit (SDR output)", how);
        }
    }
    mvfg_check_reg_format();
    const bool stale_on = !sw_on("/data/ps5-fg/switches/nostale");
    if (stale_on != g_fg_stale_on)
    {
        g_fg_stale_on = stale_on;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: mvfg without new motion (menus) %s\n",
             stale_on ? "shows the nearer real frame" : "warps with the old motion");
    }
    const bool cut_on = !sw_on("/data/ps5-fg/switches/nocut");
    if (cut_on != g_fg_cut_on)
    {
        g_fg_cut_on = cut_on;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: mvfg camera cuts %s\n",
             cut_on ? "show the nearer real frame" : "are interpolated like the rest");
    }
    /* 10-bit (HDR) display buffers: the input images hold packed 2:10:10:10 words, so the resolve unpacks them and
     * packs its output back the same way (mvfg.comp bytes(); nothing converts our buffers on present). LSFG's chain
     * blends the packed words as four bytes, so HDR selects mvfg by itself - unless the opt-in /data/ps5-fg/switches/lsfg-hdr
     * (lsfg_hdr.inc: LSFG's views read/written as 2_10_10_10) is set and that path works here.
     * Until the detector has voted, our display buffers get the real frame copied through instead of a guess. */
    /* the generator: MOTION by default (2026-11-30: testers without the old opt-in flag were all on LSFG in SDR);
     * /data/ps5-fg/switches/lsfg picks LSFG (the menu's Generator row writes it). The old /data/ps5-fg/switches/mvfg flag only ever meant
     * MOTION, which is now the default anyway. */
    const bool mvfg_flag = !sw_on("/data/ps5-fg/switches/lsfg");
#if G6_FSR3
    /* MOTION is off only while FSR3 actually runs: selected but not built (yet), or failed to build, MOTION stays on -
     * falling through to LSFG instead brought back its green frames in HDR (fsr3.inc polls first, fsr3_active) */
    const bool fsr3_on = fsr3_active();
#endif
    const bool lsfg_hdr = sw_on("/data/ps5-fg/switches/lsfg-hdr"); /* opt-in */
    if (lsfg_hdr != g_fg_lsfg_hdr)
    {
        g_fg_lsfg_hdr = lsfg_hdr;
        flog("/data/ps5-fg/logs/ps5-worker.txt", "live: LSFG with 10-bit buffers %s\n",
             lsfg_hdr ? "on (/data/ps5-fg/switches/lsfg-hdr: its views read/written as 2_10_10_10, lsfg_hdr.inc)"
                      : "off (HDR selects mvfg by itself)");
    }
#if G6_FSR3
    const bool want = !fsr3_on && g_fg_ready && (mvfg_flag || (g_fg_hdr && (!g_fg_lsfg_hdr || lsfg_hdr_unavailable())));
#else
    const bool want = g_fg_ready && (mvfg_flag || (g_fg_hdr && (!g_fg_lsfg_hdr || lsfg_hdr_unavailable())));
#endif
    /* diagnostic (final-1160 build 10): /data/ps5-fg/switches/test-copy forces copy mode live - the generated frames become
     * copies of the real one and passes 1-5 and 7 are skipped, so the game's frame time with and without it is what
     * the generation costs on the GPU */
    {
        const bool test_copy = sw_on("/data/ps5-fg/switches/test-copy");
        static bool was = false;
        if (test_copy != was)
        {
            was = test_copy;
            flog("/data/ps5-fg/logs/ps5-worker.txt", "live: test copy mode %s\n", test_copy ? "ON (no generation)" : "off");
        }
        g_fg_copy = !g_fg_hdr_voted || g_fg_fmt_unknown || test_copy;
        /* diagnostic (build 13): /data/ps5-fg/switches/test-noresolve - everything runs but the two 4K resolves only copy the
         * real frame: against the normal run that is the resolves' GPU cost, against test-copy the other passes' */
        g_fg_test_noresolve = sw_on("/data/ps5-fg/switches/test-noresolve");
        {
            const bool a = sw_on("/data/ps5-fg/switches/test-nop8"), b = sw_on("/data/ps5-fg/switches/test-nofill");
            bool c = sw_on("/data/ps5-fg/switches/test-floor");
            g_fg_test_novis = sw_on("/data/ps5-fg/switches/test-stage2") || sw_on("/data/ps5-fg/switches/test-stage3");
            c = c || sw_on("/data/ps5-fg/switches/test-stage3");
            if (a != g_fg_test_nop8 || b != g_fg_test_nofill || c != g_fg_test_lite)
                flog("/data/ps5-fg/logs/ps5-worker.txt", "live: cost switches - pass 8 %s, border fill %s, resolve %s\n", a ? "OFF" : "on",
                     b ? "OFF" : "on", c ? "FLOOR" : "full");
            g_fg_test_nop8 = a, g_fg_test_nofill = b, g_fg_test_lite = c;
            g_fg_no_uiover = sw_on("/data/ps5-fg/switches/nouiover");
            g_fg_no_temporal = sw_on("/data/ps5-fg/switches/notemporal");
            {
                const bool x = sw_on("/data/ps5-fg/switches/noexitfix");
                if (x != g_fg_no_exitfix)
                    flog("/data/ps5-fg/logs/ps5-worker.txt", "live: MOTION exit-band fix %s\n",
                         x ? "OFF (/data/ps5-fg/switches/noexitfix)" : "on (the band at speed warped on)");
                g_fg_no_exitfix = x;
            }
            g_fg_exit_debug = sw_on("/data/ps5-fg/switches/exitdebug");
            {
                const bool x = sw_on("/data/ps5-fg/switches/noedgetol");
                if (x != g_fg_no_edgetol)
                    flog("/data/ps5-fg/logs/ps5-worker.txt", "live: MOTION edge tolerance %s\n",
                         x ? "OFF (/data/ps5-fg/switches/noedgetol)" : "on (B's sample up to 2 px past the edge)");
                g_fg_no_edgetol = x;
            }
            g_fg_no_seamfeather = sw_on("/data/ps5-fg/switches/noseamfeather");
            g_fg_no_bandgain = sw_on("/data/ps5-fg/switches/nobandgain");
            g_fg_no_minimapring = sw_on("/data/ps5-fg/switches/nominimapring");
            g_fg_no_shadowhold = sw_on("/data/ps5-fg/switches/noshadowhold");
            g_fg_no_still_mean = sw_on("/data/ps5-fg/switches/nostillmean");
            g_fg_blend2 = sw_on("/data/ps5-fg/switches/blend2");
            g_fg_no_fillfix = sw_on("/data/ps5-fg/switches/motion-nofillfix");
            const bool es = !sw_on("/data/ps5-fg/switches/noearlysnap");
            if (es != g_es_on)
                flog("/data/ps5-fg/logs/ps5-worker.txt", "live: early snapshot %s\n", es ? "on" : "OFF (/data/ps5-fg/switches/noearlysnap)");
            g_es_on = es;
        }
    }
    if (want == g_fg_on)
        return;
    g_fg_on = want;
    g_fg_switches++;
    g_fg_last_seq = ~0ull;
    if (!want && g_backend)
        g_backend->Reset(); /* LSFG's history is stale after frames it did not see */
#if G6_FSR3
    flog("/data/ps5-fg/logs/ps5-worker.txt", "live: %s\n",
         want      ? "MOTION-VECTOR frame generation (mvfg)"
         : fsr3_on ? "mvfg off (FSR3 on)"
                     : "LSFG frame generation (mvfg off; LSFG restarts its history)");
#else
    flog("/data/ps5-fg/logs/ps5-worker.txt", "live: %s\n",
         want ? "MOTION-VECTOR frame generation (mvfg)" : "LSFG frame generation (mvfg off; LSFG restarts its history)");
#endif
}

static void fg_dispatch(VkCommandBuffer cmd, int pass, VkDescriptorSet set, const fg_push &pc, uint32_t w, uint32_t h)
{
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fg_pipe[pass]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fg_playout[pass], 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, g_fg_playout[pass], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, 1);
}

/* the render size of the game's motion (the descriptor mv_snapshot took: 2560x1440, or lower with a lower render);
 * false outside 256x144 .. FG_RW x FG_RH (then nothing is snapshotted or generated: real frames). With PSSR kept
 * (mvview hooked PSSR's apply) it is 2560x1440 as before, whatever the descriptor says; a different one is logged. */
static bool fg_render_size(const uint32_t words[3][8], uint32_t *w, uint32_t *h)
{
    mv_desc_size(words[0][1], words[0][2], w, h);
    /* PSSR at a reduced scale (bsk, #164: 35 % = 1344x756) has its motion and depth at the render size, in render
     * pixels: used as they are. Only a motion image larger than the ring keeps #157's 2560x1440 under PSSR. */
    if (g_mv_pssr && (*w > FG_RW || *h > FG_RH))
    {
        static uint32_t seen_w = 0, seen_h = 0;
        if ((*w != seen_w || *h != seen_h) && (*w != FG_RW || *h != FG_RH))
            flog("/data/ps5-fg/logs/ps5-worker.txt", "mvfg: PSSR's motion texture is %ux%u; frame generation keeps %ux%u (PSSR)\n",
                 *w, *h, FG_RW, FG_RH);
        seen_w = *w;
        seen_h = *h;
        *w = FG_RW;
        *h = FG_RH;
    }
    const bool ok = *w >= 256u && *w <= FG_RW && *h >= 144u && *h <= FG_RH;
    if (*w != g_fg_rw || *h != g_fg_rh)
    {
        g_fg_size_changes++;
        if (ok)
            flog("/data/ps5-fg/logs/ps5-worker.txt", "mvfg: render size %ux%u (motion x %.3f to 4K)\n", *w, *h, (double)FG_OW / *w);
        else
            flog("/data/ps5-fg/logs/ps5-worker.txt", "mvfg: render size %ux%u is outside 256x144..%ux%u: real frames only\n", *w, *h,
                 FG_RW, FG_RH);
        g_fg_rw = *w;
        g_fg_rh = *h;
    }
    return ok;
}

static void fg_set_size(fg_push &pc, uint32_t w, uint32_t h)
{
    pc.rw = w;
    pc.rh = h;
    pc.s = (float)FG_OW / (float)w;
}

/* the game's motion vectors that pass 0 (MOTION) / FSR3's motion prep (which 0 / 1) flagged: NaN / Inf replaced by
 * the game's own no-motion value (tag 9 / 10), finite but longer than the render is wide - the sky's -10000 marker
 * among them - left as the game wrote them, only counted (tag 11 / 12). Logged per 300 frames when there were any (and
 * once when there were none). */
static void fg_bad_count(int which, const char *who)
{
    if (!g_fg_tags_cpu || ++g_fg_bad_frames[which] < 300u)
        return;
    g_fg_bad_frames[which] = 0;
    ps5vk_flush_cpu_cache((const void *)&g_fg_tags_cpu[9], 12); /* the counters 9..11 only */
    const uint32_t now = g_fg_tags_cpu[9 + which], n = now - g_fg_bad_seen[which];
    const uint32_t lnow = g_fg_tags_cpu[11], ln = lnow - g_fg_long_seen;
    g_fg_bad_seen[which] = now;
    g_fg_long_seen = lnow;
    if (n == 0 && ln == 0 && g_fg_bad_said[which])
        return;
    g_fg_bad_said[which] = true;
    const double read = 300.0 * (which == 0 ? (double)g_fg_rw * g_fg_rh : 1280.0 * 720.0 * 4.0);
    flog("/data/ps5-fg/logs/ps5-worker.txt",
         "%s: motion vectors in the last 300 frames: NaN/Inf replaced by the game's no-motion value %u (%.4f %%); too "
         "long (left as the game wrote them) %u (%.4f %%) - render %ux%u\n",
         who, n, read > 0.0 ? 100.0 * n / read : 0.0, ln, read > 0.0 ? 100.0 * ln / read : 0.0, g_fg_rw, g_fg_rh);
}

/* pass 0 (the snapshot of frame seq+1) at the live render size, remembered for its slot; false: no usable size */
/* the block being recorded runs right after its own frame (the loop's early timing, early.inc), not after the next
 * one: set by the loop around the generators' record calls (MOTION and FSR3 read it) */
static volatile bool g_gen_early = false;

/* frame `frame`'s motion + depth into its slot, at its live size: as fg_snap (which takes frame seq+1), for any frame.
 * Pass 0 writes slot pc.seq+1, so it is dispatched with pc.seq = frame - 1; pc keeps its seq otherwise. */
static bool fg_snap_at(VkCommandBuffer cmd, const uint32_t words[3][8], uint64_t frame, fg_push &pc)
{
    uint32_t w = 0, h = 0;
    if (!fg_render_size(words, &w, &h))
        return false;
    const uint32_t sl = (uint32_t)(frame % 3u);
    g_fg_slot_w[sl] = w;
    g_fg_slot_h[sl] = h;
    g_fg_slot_seq[sl] = frame;
    fg_set_size(pc, w, h);
    const uint32_t seq = pc.seq;
    pc.seq = (uint32_t)(frame - 1u);
    fg_dispatch(cmd, 0, g_fg_set_snap, pc, w, h);
    pc.seq = seq;
    fg_bad_count(0, "mvfg");
    return true;
}

/* did the game run its upscaler (new motion) since the last call, and did it start a camera cut? bit 0 = no new motion
 * lately (a menu), bit 1 = a cut. The early timing's flip hook asks this once a frame, after the frame's upscaler call
 * (early.inc): the block is built a frame earlier, before either is known. The late timing's generators work it out
 * themselves when they record. */
static uint32_t fg_hook_flags(void)
{
    const uint64_t calls = g_mv_calls;
    const uint64_t new_calls = calls - g_fg_calls_seen;
    g_fg_calls_seen = calls;
    g_fg_call_hist[new_calls < 3 ? new_calls : 3]++;
    g_fg_zero_run = new_calls ? 0u : g_fg_zero_run + 1u;
    const bool stale = g_fg_stale_on && g_fg_zero_run >= FG_STALE_RUN;
    g_fg_stale_blocks += stale;
    const uint64_t cuts = g_mv_cuts;
    const bool cut = g_fg_cut_on && cuts != g_fg_cuts_seen && new_calls != 0;
    g_fg_cuts_seen = cuts;
    g_fg_cut_blocks += cut;
    return (stale ? 1u : 0u) | (cut ? 2u : 0u);
}

static bool fg_snap(VkCommandBuffer cmd, const uint32_t words[3][8], uint64_t seq, fg_push &pc)
{
    uint32_t w = 0, h = 0;
    if (!fg_render_size(words, &w, &h))
        return false;
    const uint32_t sl = (uint32_t)((seq + 1u) % 3u);
    g_fg_slot_w[sl] = w;
    g_fg_slot_h[sl] = h;
    g_fg_slot_seq[sl] = seq + 1u;
    fg_set_size(pc, w, h);
    fg_dispatch(cmd, 0, g_fg_set_snap, pc, w, h);
    fg_bad_count(0, "mvfg");
    return true;
}

/* for the passes that read slot seq (and slot seq-1's depth): that slot's size into pc. False while slot seq-1 holds
 * another size - right after a render size change, until the ring holds the new size only (real frames meanwhile). */
static bool fg_gen_size(uint64_t seq, fg_push &pc)
{
    const uint32_t j = (uint32_t)(seq % 3u), p = (uint32_t)((seq + 2u) % 3u);
    if (g_fg_slot_seq[j] != seq ||
        (g_fg_slot_seq[p] == seq - 1u && (g_fg_slot_w[p] != g_fg_slot_w[j] || g_fg_slot_h[p] != g_fg_slot_h[j])))
    {
        g_fg_size_holds++;
        return false;
    }
    fg_set_size(pc, g_fg_slot_w[j], g_fg_slot_h[j]);
    return true;
}

/* the real frame written through as each generated one (copy mode: mvfg.comp pass 6, hud_mask bit 3); the sharpened
 * one when this block sharpened it once (post_rcas.inc), so it matches the real frame presented beside it */
static void fg_copy_real(VkCommandBuffer cmd, uint64_t seq, uint32_t gens, uint64_t count, uint32_t target)
{
    fg_push pc = {};
    pc.seq = (uint32_t)seq;
    pc.ntimes = gens;
    pc.hud_mask = 8u; /* bit 3: copy the real frame */
    for (uint32_t g = 0; g < gens; g++)
    {
        pc.t = 0.5f;
        pc.half_ = g;
        fg_dispatch(cmd, 6, fg_resolve_set((uint32_t)(count % 3), g, target & 1u), pc, FG_OW, FG_OH);
    }
}

/* UI motion's tile passes (mvfg.comp PASS 12 on MOTION's snapshot, PASS 13 on FSR3's vectors; #163's 11 / 12), before the resolves:
 * half_ 0 each tile's state and motion, half_ 1 the lists the resolves read (pc: seq, ntimes, t0, t1) */
static void mvfg_uimo_tiles(VkCommandBuffer cmd, int pass, VkDescriptorSet set, fg_push pc)
{
    pc.half_ = 0;
    fg_dispatch(cmd, pass, set, pc, 120u, 68u);
    pc.half_ = 1;
    fg_dispatch(cmd, pass, set, pc, 120u, 68u);
    g_fg_uimo_blocks++;
}

/* the Guard (mvfg.comp pass 8) on this block's generated frames, after the generator wrote them - LSFG's
 * (lsfg_guard_record) or MOTION's resolves (mvfg_record): the player from the real frame inside her outline. MOTION:
 * SDR only; LSFG (hdr_ok): HDR too, with head fix and exact UI masks. /data/ps5-fg/switches/noguard turns it off. */
static void guard_dispatch(VkCommandBuffer cmd, fg_push pc, uint32_t r, uint32_t gens, uint32_t target, const char *who,
                           bool hdr_ok, int gpass)
{
    if (!g_fg_guard_on || (g_fg_hdr && !hdr_ok) || gens < 1 || gens > 2)
        return;
    const uint32_t tgt = target & 1u;
    pc.half_ = 0;
    fg_dispatch(cmd, gpass, g_fg_set_resolve[r][0][tgt], pc, 1, 1);
    if (!FG_PROF(2))
    {
        pc.half_ = 1;
        fg_dispatch(cmd, gpass, g_fg_set_resolve[r][0][tgt], pc, (pc.rw + 7u) / 8u, (pc.rh + 7u) / 8u);
        pc.half_ = 2;
        fg_dispatch(cmd, gpass, g_fg_set_resolve[r][0][tgt], pc, (pc.rw + 7u) / 8u, (pc.rh + 7u) / 8u);
    }
    /* v0.8: the per-pixel tests once per render pixel and block (the keys buffer's second half), not once per 4K
     * pixel and generated frame */
    if (!FG_PROF(1))
    {
        pc.half_ = 4;
        fg_dispatch(cmd, gpass, g_fg_set_resolve[r][0][tgt], pc, pc.rw, pc.rh);
    }
    for (uint32_t g = 0; g < gens; g++)
    {
        if (FG_PROF(0) || (FG_PROF(9) && g != 0))
            continue;
        pc.half_ = 3;
        pc.t = g == 0 ? pc.t0 : pc.t1;
        fg_dispatch(cmd, gpass, fg_resolve_set(r, g, tgt), pc, FG_OW, FG_OH); /* her pixels from the frame the resolve read */
    }
    if (++g_fg_guard_blocks == 1)
        flog("/data/ps5-fg/logs/ps5-worker.txt", "Guard: first block recorded (%s, frame %u, ring %u, %u generated, %s%s)\n",
             who, pc.seq, r, gens, g_fg_hdr ? "HDR" : "SDR",
             g_fg_hdr ? ((pc.hud_mask & 4096u) ? ", UI masks" : ", no UI masks yet: compass box only") : "");
}

/* phase 2, shared by mvfg_record and fsr3_record: frame seq+1's UI mask (pass 11; #138's 10) - recorded LAST in a block that
 * generates (the game's UI for seq+1 is still being drawn at the block's start: uimask run 3) - and the self-check of
 * B's mask (pass 7 half_ 2) on a resolve set whose frames are A and B. The raw words go on mvview's colour view just
 * before the dispatch; they are taken when it is recorded. */
static void mvfg_uimask_pass(VkCommandBuffer cmd, uint64_t seq)
{
    fg_push pc = {};
    pc.seq = (uint32_t)seq;
    ps5vk_ps5_set_raw_view(g_mv_views[2], g_mv_ui_words);
    fg_dispatch(cmd, 11, g_fg_set_uimask, pc, FG_MW, FG_OH);
    if (g_fg_uim_passes++ == 0)
        flog("/data/ps5-fg/logs/ps5-worker.txt", "uimask: the mask pass runs (block %llu, at the block's end)\n",
             (unsigned long long)seq);
}
static void mvfg_uimask_check(VkCommandBuffer cmd, uint64_t seq, VkDescriptorSet resolve_set, bool sw_hdr, bool hdr_out)
{
    fg_push pc = {};
    pc.seq = (uint32_t)seq;
    pc.half_ = 2;
    /* bit 1: fetch() unpacks 2:10:10:10 itself (not when FSR3's hardware 10-bit views do it); bit 11: HDR output (the
     * brightness correlation's PQ-shaped curve) */
    pc.hud_mask = (sw_hdr ? 2u : 0u) | (hdr_out ? 2048u : 0u);
    fg_dispatch(cmd, 7, resolve_set, pc, 1, 1);
    g_fg_uim_check_blocks++;
    g_fg_uim_rec[seq & 63u] = seq + 1;
}

/* the worker, in place of LSFG's Record: true when this block writes `gens` generated frames into output set target */
/* ---- the early snapshot (2026-12-02) ----
 * The game's motion image is only sure to hold motion while its upscaler reads it. Read at the frame's end (pass 0 in
 * the chain, as before) it was noise whenever the game ran the base console's graphics configuration on a Pro with
 * PSSR (VI-Patch's "PS5 preset on PS5 Pro": the hardware-tier answer at eboot+0x38e6ab0) - the game reuses that
 * memory after PSSR - and every generated frame was covered in specks. So pass 0 for frame f now runs right before
 * PSSR's own commands, in the game's command stream:
 *   the game's PSSR wrapper (eboot+0x43875a0) asks libScePsml_mfsr2 how many words its dispatch needs (import
 *   ZLL31lzzxr4, GOT eboot+0xa3eb360), reserves them in its AGC command buffer and has the library write them there
 *   (import lrJwpLjKXRc, GOT eboot+0xa3eb368: ctx, {words *, count}, parameters), then moves the write pointer on.
 *   es_size_hook adds our block's words to the count; es_write_hook copies our block to the start of the span and
 *   hands the library the rest. Our block is one dispatch built ahead by the worker (es_build, frame f+2 when frame
 *   f is published: recorded and run in the same order as the chains, as the in-stream barriers need).
 * The write hook is installed before the size hook, so a size is never raised without the words being written. A
 * block not ready in time: no snapshot, that frame's tag does not match and it is shown without generated frames.
 * While early snapshots arrive the chain's own pass 0 only sets the tag's flags (pc.stale bit 2); when they stop
 * (a menu, the other upscaler) it copies again as before. /data/ps5-fg/switches/noearlysnap (live) turns it off. */
#define ES_GOT_SIZE (GAME_BASE + 0xa3eb360ull)
#define ES_GOT_WRITE (GAME_BASE + 0xa3eb368ull)
#define ES_RING 8
#define ES_MAX_WORDS 4096u
enum
{
    ES_NONE = 0,
    ES_READY = 1,
    ES_TAKEN = 2
};
struct es_slot
{
    volatile int state;
    uint64_t frame;
    uint32_t words;
    uint32_t buf[ES_MAX_WORDS];
};
struct es_span
{
    uint32_t *ptr;
    uint32_t words;
};
typedef uint64_t (*es_fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static es_slot g_es_slots[ES_RING];
static VkCommandBuffer g_es_cmds[ES_RING] = {};
static bool g_es_cmds_ok = false, g_es_hooked = false;
static volatile uint64_t g_es_next_frame = 0; /* the frame the game is recording (the flip hook: its last frame + 1) */
static volatile uint64_t g_es_last_hit = 0;   /* the last frame whose snapshot went into the game's stream */
static volatile uint64_t g_es_hits = 0, g_es_misses = 0;
static uint64_t g_es_built = 0, g_es_build_fails = 0, g_es_early_blocks = 0;
static uint64_t g_es_orig_size = 0, g_es_orig_write = 0;
static es_slot *volatile g_es_pending = nullptr;
static volatile uint32_t *g_es_marker = nullptr;

/* the game's render thread, inside its PSSR wrapper: memory only. All six integer registers are forwarded as they
 * came (as mv_apply_hook does), and the library is called before anything of ours runs. */
static uint64_t es_size_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    const uint64_t rc = ((es_fn6)g_es_orig_size)(a, b, c, d, e, f);
    uint32_t *const out = (uint32_t *)(uintptr_t)b;
    g_es_pending = nullptr;
    if ((uint32_t)rc == 0 && out != nullptr && g_es_on)
    {
        const uint64_t fr = g_es_next_frame;
        es_slot &s = g_es_slots[fr % ES_RING];
        int ready = ES_READY;
        if (fr != 0 && s.frame == fr &&
            __atomic_compare_exchange_n(&s.state, &ready, ES_TAKEN, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        {
            *out += s.words;
            g_es_pending = &s;
        }
        else
            g_es_misses++;
    }
    return rc;
}
static uint64_t es_write_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    es_slot *const s = g_es_pending;
    es_span *const span = (es_span *)(uintptr_t)b;
    g_es_pending = nullptr;
    if (s == nullptr || span == nullptr || span->ptr == nullptr || span->words <= s->words)
        return ((es_fn6)g_es_orig_write)(a, b, c, d, e, f);
    /* our block first in the span, the library's words after it: the library writes its part, then ours is copied */
    uint32_t *const ours = span->ptr;
    es_span rest = {span->ptr + s->words, span->words - s->words};
    const uint64_t rc = ((es_fn6)g_es_orig_write)(a, (uint64_t)(uintptr_t)&rest, c, d, e, f);
    if ((uint32_t)rc == 0) /* else the wrapper does not move its write pointer: nothing of the span is run */
    {
        memcpy(ours, s->buf, (size_t)s->words * sizeof(uint32_t));
        g_es_hits++;
        g_es_last_hit = s->frame;
    }
    return rc;
}
/* 2026-12-03: THE EARLY SNAPSHOT WITH THE GAME'S OWN UPSCALER (on with TAA mode, /data/ps5-fg/switches/patch-ps5-preset-taa,
 * or by itself with /data/ps5-fg/switches/earlysnap-taa; read once at start).
 * With the base-PS5 configuration on a Pro and TAA in place of PSSR ("PS5 preset with TAA": the PSSR path flashes
 * where bright sky shows through foliage, TAA does not) the motion image is reused after the upscaler, as it was
 * with PSSR: by the flip the generators read junk (PS5 Pro 11.60, fast pans: 11x the real frames' stray pixels in
 * the generated ones at 1440p, 15-32x at 1080p, 34x at 720p; about 1x with PSSR and its early snapshot). There is
 * no library call to ride on here, so the block goes into the render thread's command buffer directly, right
 * after the game's own apply has recorded the upscaler (mv_apply_hook): the thread's context is [fs:0 - 0x28], its
 * command buffer at +0x12610 (bottom, top, up, down, the out-of-space callback and its argument, words held back at
 * +0x30) - the same struct and the same steps as the game's PSSR wrapper (eboot+0x43875a0): room for the words, or
 * the callback, then the words at `up` and `up` moved on; and the context's "state changed outside" byte (+0x12124),
 * which the game sets itself around PSSR's commands. No room, or anything not readable: no snapshot that frame. */
/* (where: after the apply. Before it was tried and closed the game at the first frame; the junk seen at 720p came
 * from a second live size change in one session, not from the place - one change from the launch size is clean) */
static bool g_es_fb = false;
static volatile uint64_t g_es_fb_noroom = 0, g_es_fb_unread = 0;
static void es_fallback_insert(void)
{
    if (!g_es_fb || !g_es_on)
        return;
    const uint64_t fr = g_es_next_frame;
    es_slot &s = g_es_slots[fr % ES_RING];
    int ready = ES_READY;
    if (fr == 0 || s.frame != fr ||
        !__atomic_compare_exchange_n(&s.state, &ready, ES_TAKEN, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        g_es_misses++;
        return;
    }
    const uint64_t fs = dcbp_fs();
    if (!dcbp_readable(fs - 0x28, 8))
    {
        g_es_misses++;
        g_es_fb_unread++;
        return;
    }
    const uint64_t ctx = *(const volatile uint64_t *)(uintptr_t)(fs - 0x28);
    const uint64_t cb = ctx + 0x12610ull;
    if (!dcbp_readable(cb, 0x38) || !dcbp_readable(ctx + 0x12124ull, 1))
    {
        g_es_misses++;
        return;
    }
    volatile uint64_t *const up = (volatile uint64_t *)(uintptr_t)(cb + 0x10);
    const volatile uint64_t *const down = (const volatile uint64_t *)(uintptr_t)(cb + 0x18);
    const uint32_t held = *(const volatile uint32_t *)(uintptr_t)(cb + 0x30);
    const uint64_t need = s.words;
    uint64_t room = (*down > *up && ((*down - *up) >> 2) > held) ? ((*down - *up) >> 2) - held : 0;
    if (room < need)
    {
        const uint64_t fn = *(const volatile uint64_t *)(uintptr_t)(cb + 0x20);
        if (mv_plausible(fn) && (uint64_t)held + need <= 0xffffffffull)
        {
            typedef uint64_t (*grow_fn)(uint64_t, uint64_t, uint64_t);
            ((grow_fn)fn)(cb, (uint64_t)held + need, *(const volatile uint64_t *)(uintptr_t)(cb + 0x28));
            room = (*down > *up && ((*down - *up) >> 2) > held) ? ((*down - *up) >> 2) - held : 0;
        }
    }
    if (room < need || !dcbp_readable(*up, need * 4u))
    {
        g_es_misses++;
        g_es_fb_noroom++;
        return;
    }
    memcpy((void *)(uintptr_t)*up, s.buf, (size_t)need * sizeof(uint32_t));
    *up = *up + need * 4u;
    *(volatile uint8_t *)(uintptr_t)(ctx + 0x12124ull) = 1;
    g_es_hits++;
    g_es_last_hit = s.frame;
}
/* the worker thread, once: both GOT slots must already point into a system library (PSSR has run) */
static void es_install(void)
{
    const char *const L = "/data/ps5-fg/logs/ps5-worker.txt";
    {
        const uint64_t act = *(volatile uint64_t *)(uintptr_t)MV_ACTIVE_ADDR;
        const bool fb = mv_plausible(act) && *(volatile uint64_t *)(uintptr_t)act == MV_VT_FALLBACK;
        if (fb && (sw_on("/data/ps5-fg/switches/earlysnap-taa") || sw_on("/data/ps5-fg/switches/patch-ps5-preset-taa")))
        {
            g_es_fb = true;
            g_es_hooked = true;
            flog(L, "early snapshot: with the game's own upscaler (TAA mode or /data/ps5-fg/switches/earlysnap-taa): the block goes into the render "
                    "thread's command buffer after the upscaler's apply\n");
            return;
        }
    }
    const uint64_t a = *(volatile uint64_t *)(uintptr_t)ES_GOT_SIZE, b = *(volatile uint64_t *)(uintptr_t)ES_GOT_WRITE;
    const uint64_t active = *(volatile uint64_t *)(uintptr_t)MV_ACTIVE_ADDR;
    const bool pssr = mv_plausible(active) && *(volatile uint64_t *)(uintptr_t)active == MV_VT_PSSR;
    if (!pssr || a < 0x800000000ull || b < 0x800000000ull || a == b)
    {
        flog(L, "early snapshot: not hooked (%s; the PSSR library's slots hold %#llx, %#llx)\n",
             pssr ? "slots not bound to a system library" : "the active upscaler is not PSSR", (unsigned long long)a,
             (unsigned long long)b);
        return;
    }
    g_es_orig_size = a;
    g_es_orig_write = b;
    const uint64_t page = ES_GOT_SIZE & ~0x3fffull;
    if (mprotect((void *)(uintptr_t)page, 0x4000, 0x3) != 0)
    {
        flog(L, "early snapshot: mprotect refused the GOT page - not hooked\n");
        return;
    }
    *(volatile uint64_t *)(uintptr_t)ES_GOT_WRITE = (uint64_t)(uintptr_t)&es_write_hook; /* first: see above */
    *(volatile uint64_t *)(uintptr_t)ES_GOT_SIZE = (uint64_t)(uintptr_t)&es_size_hook;
    const int back = mprotect((void *)(uintptr_t)page, 0x4000, 0x1);
    g_es_hooked = true;
    flog(L, "early snapshot: hooked the PSSR library's size query (%#llx) and command write (%#llx); RELRO back rc %d\n",
         (unsigned long long)a, (unsigned long long)b, back);
}
/* is frame seq+1's snapshot expected early? (one arrived for one of the last frames) */
static bool es_early(uint64_t seq)
{
    const uint64_t hit = g_es_last_hit;
    return g_es_on && g_es_hooked && hit != 0 && hit + 4 >= seq + 1;
}
/* pass 0 for `frame` alone, for the early block */
static bool es_record(VkCommandBuffer cmd, uint64_t frame)
{
    uint32_t words[3][8];
    uint64_t in[22];
    if (!g_fg_ready || !mv_snapshot(words, in))
        return false;
    /* the live render size (#157's reader: any size up to FG_RW x FG_RH), kept for the slot this snapshot fills - the
     * block of frame - 1 then reads it there (fg_gen_size), as after fg_snap */
    uint32_t w = 0, h = 0;
    if (!fg_render_size(words, &w, &h))
        return false;
    ps5vk_ps5_set_raw_view(g_mv_views[0], words[0]);
    ps5vk_ps5_set_raw_view(g_mv_views[1], words[1]);
    fg_push pc = {};
    pc.seq = (uint32_t)(frame - 1u);
    const uint32_t sl = (uint32_t)(frame % 3u);
    g_fg_slot_w[sl] = w;
    g_fg_slot_h[sl] = h;
    g_fg_slot_seq[sl] = frame;
    fg_set_size(pc, w, h);
    fg_dispatch(cmd, 0, g_fg_set_snap, pc, w, h);
    return true;
}

static bool mvfg_record(VkCommandBuffer cmd, uint64_t seq, uint32_t gens, uint32_t target)
{
    const uint64_t count = g_backend->Advance();
    if (g_fg_copy)
    {
        /* generation blocked (10-bit buffers without the opt-in, or the detector has not voted yet): our display
         * buffers are still presented, so write the real frame through instead of leaving them stale */
        fg_copy_real(cmd, seq, gens, count, target);
        g_fg_gen_blocks++;
        return true;
    }
    uint32_t words[3][8];
    uint64_t in[22];
    if (!mv_snapshot(words, in))
    {
        g_fg_last_seq = ~0ull;
        return false;
    }
    ps5vk_ps5_set_raw_view(g_mv_views[0], words[0]);
    ps5vk_ps5_set_raw_view(g_mv_views[1], words[1]);
    if (gens < 1 || gens > 2)
        gens = 1;
    fg_push pc = {};
    pc.seq = (uint32_t)seq;
    pc.ntimes = gens;
    pc.t0 = gens == 2 ? 1.0f / 3.0f : 0.5f;
    pc.t1 = 2.0f / 3.0f;
    /* bit 1 = the display buffers are 10-bit (HDR): the input images hold packed 2:10:10:10 words;
     * bit 2 = the money, the status bars and the vehicle popup, each held while it is seen on screen (mvfg.comp);
     * bit 4 = the minimap and compass boxes always on (/data/ps5-fg/switches/hudalways; off by default): their check is skipped */
    /* the element boxes (bit 2) only where the game's UI mark cannot do their job: 10-bit buffers, or the UI-over rule
     * switched off. With 8-bit buffers every UI pixel is known by its mark (mvfg.comp, the UI over the generated
     * world), and the boxes showed as rectangles in fast pans (owner, console, 2026-12-02). */
    const bool boxes = g_fg_hud_extra && (g_fg_hdr || g_fg_no_uiover);
    pc.hud_mask = (g_fg_hud_mask ? 1u : 0u) | (g_fg_hdr ? 2u : 0u) | (boxes ? 4u : 0u) | (g_fg_hud_always ? 16u : 0u) |
                  (g_fg_test_nofill ? 64u : 0u) | (g_fg_test_lite ? 128u : 0u) | (g_fg_test_novis ? 256u : 0u) |
                  (g_fg_no_uiover ? 8192u : 0u) /* bit 13 (#164 had 9; #138 uses 9 for its masks) */ | (g_fg_blend2 ? 32u : 0u) |
                  (g_fg_shadow_edge ? 65536u : 0u) /* bit 16: TEST 5H / 5J, the shadow's edge (r5) */ |
                  (g_fg_no_shadowhold ? 131072u : 0u) /* bit 17: no r18 (one visible sample) */ |
                  (g_fg_no_still_mean ? 262144u : 0u) /* bit 18: no still-pixel mean / r5 blend where the UI is known */ |
                  (g_fg_no_fillfix ? 524288u : 0u) /* bit 19: no fill_fix (#182); 14 = Guard head fix, 15 = ARC_HUD (FSR3) */ |
                  (g_fg_no_temporal ? 1048576u : 0u) /* bit 20: no temporal check (r17; was 16 before TEST 5J took it) */ |
                  (g_fg_no_exitfix ? 2097152u : 0u) /* bit 21: no exit-band fix (TEST 5O) */ |
                  (g_fg_exit_debug ? 4194304u : 0u) /* bit 22: the exit band tinted (TEST 5O) */ |
                  (g_fg_no_edgetol ? 16777216u : 0u) /* bit 24: no edge tolerance for B's sample (TEST 5Q2) */ |
                  (g_fg_no_seamfeather ? 33554432u : 0u) /* bit 25: the exit band's seam not feathered (TEST 5Q3) */ |
                  (g_fg_no_bandgain ? 67108864u : 0u) /* bit 26: the exit band's brightness not matched (TEST 5Q5) */ |
                  (g_fg_no_minimapring ? 134217728u : 0u) /* bit 27: r17/r18 skip nearhud's whole corner (23 unused; 24-26: TEST 5Q5) */;
    /* did the game run its upscaler (new motion) since the last block? The early timing's hook answers it instead
     * (fg_hook_flags) and does not run the block of a menu or a cut frame at all (early.inc) */
    if (!g_gen_early)
    {
        const uint64_t calls = g_mv_calls;
        const uint64_t new_calls = calls - g_fg_calls_seen;
        g_fg_calls_seen = calls;
        g_fg_call_hist[new_calls < 3 ? new_calls : 3]++;
        g_fg_zero_run = new_calls ? 0u : g_fg_zero_run + 1u;
        const bool stale = g_fg_stale_on && g_fg_zero_run >= FG_STALE_RUN;
        g_fg_stale_blocks += stale;
        const uint64_t cuts = g_mv_cuts;
        const bool cut = g_fg_cut_on && cuts != g_fg_cuts_seen && new_calls != 0;
        g_fg_cuts_seen = cuts;
        g_fg_cut_blocks += cut;
        pc.stale = (stale ? 1u : 0u) | (cut ? 2u : 0u);
    }
    /* phase 2: frame seq+1's UI mask - recorded LAST in the block (mask_tail below). uimask run 3: at the block's start
     * the masks were nearly empty (0-8 grid points where run 2's captures give 100-200): the block joins the game's
     * stream right after frame seq+1's label, with no wait for the game's last draws, so its UI was still being drawn.
     * At the block's end (mvview's place, uicap run 2: 3 of 3 exact) the resolves have given it milliseconds. A block
     * that only snapshots (after a gap) is too short: no mask then (its tag stays old: that frame falls back to the HUD
     * rules). The raw words go on mvview's colour view just before the dispatch; they are taken when it is recorded. */
    /* as #138 has it (owner, 2026-12-03: "merge the pr the way it was intended"): MOTION and FSR3 read the masks while the
     * menu's UI masks row is ON (the default); OFF (/data/ps5-fg/switches/nouimask) leaves MOTION on bsk's HUD rules (#164) */
    const bool uim = mvfg_uimask_can();
    if (uim && g_fg_uimask_on)
        pc.hud_mask |= 512u; /* bit 9: the exact UI masks (the shader still checks both slots' tags) */
    if (uim && g_fg_uimask_debug)
        pc.hud_mask |= 1024u; /* bit 10: the debug tint */
    if (g_gen_early)
    {
        /* the early timing: the block runs right after frame seq, its motion and depth are this frame's own (into slot
         * seq), and so is the game's UI layer: frame seq's mask now, ahead of the check and the resolves that read it.
         * With the early snapshot hooked (a Pro with PSSR) it has already copied frame seq into its slot. */
        if (!(g_es_on && g_es_hooked) && !fg_snap_at(cmd, words, seq, pc))
        {
            g_fg_last_seq = ~0ull;
            return false;
        }
        if (uim)
            mvfg_uimask_pass(cmd, seq - 1u); /* writes slot seq (pass 11 takes pc.seq + 1) */
    }
    else if (es_early(seq))
    {
        pc.stale |= 4u; /* the early snapshot copied frame seq+1's motion + depth (es_record set its slot's size): only
                         * its tag's flags here (bsk, #164) */
        g_es_early_blocks++;
        fg_dispatch(cmd, 0, g_fg_set_snap, pc, 8, 8);
        pc.stale &= ~4u;
    }
    else if (!fg_snap(cmd, words, seq, pc)) /* frame seq+1's motion + depth into its slot, at its live size (#157) */
    {
        g_fg_last_seq = ~0ull;
        return false;
    }
    const bool can = g_fg_last_seq == seq - 1 && count >= 1;
    g_fg_last_seq = seq;
    g_fg_blocks++;
    if (!can)
        return false;
    if (!fg_gen_size(seq, pc))
    {
        fg_copy_real(cmd, seq, gens, count, target); /* the render size just changed: real frames */
        g_fg_gen_blocks++;
        return true;
    }
    if (!FG_PROF(5))
        fg_dispatch(cmd, 1, g_fg_set_prep, pc, pc.rw, pc.rh);
    if (!FG_PROF(4))
    {
        fg_dispatch(cmd, 2, g_fg_set_scatter, pc, pc.rw, pc.rh);
        fg_dispatch(cmd, 3, g_fg_set_scatter2, pc, pc.rw, pc.rh);
    }
    /* the pyramid over the live part of each level: pc.rw / rh = the finer level's size, the coarser is half of it */
    uint32_t lw[FG_LEVELS + 1], lh[FG_LEVELS + 1];
    lw[0] = pc.rw;
    lh[0] = pc.rh;
    for (int l = 1; l <= FG_LEVELS; l++)
    {
        lw[l] = (lw[l - 1] + 1u) / 2u;
        lh[l] = (lh[l - 1] + 1u) / 2u;
    }
    fg_push pl = pc;
    for (uint32_t h = 0; h < gens && !FG_PROF(3); h++)
    {
        for (int l = 0; l < FG_LEVELS; l++)
        {
            pl.rw = lw[l];
            pl.rh = lh[l];
            fg_dispatch(cmd, 4, g_fg_set_down[h][l], pl, lw[l + 1], lh[l + 1]);
        }
        for (int l = FG_LEVELS - 1; l >= 0; l--)
        {
            pl.rw = lw[l];
            pl.rh = lh[l];
            fg_dispatch(cmd, 5, g_fg_set_up[h][l], pl, lw[l], lh[l]);
        }
        /* pass 10 (bsk, #164): a hole A does not show with its filled motion takes the background's (mvfg.comp), at the
         * live size */
        pc.t = h == 0 ? pc.t0 : pc.t1;
        pc.half_ = h;
        if (!g_fg_test_nop8)
            fg_dispatch(cmd, 10, g_fg_set_hole[h], pc, pc.rw, pc.rh);
    }
    /* pass 7: one invocation on the first resolve's set (its frames A and B) -> tags.tag[3] for both resolves */
    if ((pc.hud_mask & 1u) && !FG_PROF(8))
    {
        /* twice: half_ 0 - one invocation: the votes' reset and, unless the boxes are always on (bit 4), the minimap /
         * compass check; half_ 1 - the HUD elements' votes, one grid point per invocation (FG_HUD_GROUPS groups) */
        pc.half_ = 0;
        fg_dispatch(cmd, 7, g_fg_set_resolve[count % 3][0][target & 1], pc, 1, 1);
        pc.half_ = 1;
        fg_dispatch(cmd, 7, g_fg_set_resolve[count % 3][0][target & 1], pc, FG_HUD_GROUPS * 8u, 8u);
    }
    /* phase 2: B's mask against B's UI mark / HDR brightness (pass 7 half_ 2; mvfg_after_chain reads them) */
    if (uim)
        mvfg_uimask_check(cmd, seq, g_fg_set_resolve[count % 3][0][target & 1], g_fg_hdr, g_fg_hdr);
    /* UI motion (PASS 12, #163's 11): per tile of B's UI, still or moving with the world, then the lists the resolves read - only
     * with the exact masks on (the shader checks both mask slots and frame j's vectors itself) */
    if ((pc.hud_mask & 512u) && g_fg_uimo_on && g_fg_set_uimo)
    {
        pc.hud_mask |= 4096u; /* bit 12 */
        mvfg_uimo_tiles(cmd, 12, g_fg_set_uimo, pc); /* #163's 11 */
    }
    if (g_fg_test_noresolve)
        pc.hud_mask |= 8u;
    for (uint32_t g = 0; g < gens; g++)
    {
        pc.t = g == 0 ? pc.t0 : pc.t1;
        pc.half_ = g;
        fg_dispatch(cmd, 6, fg_resolve_set((uint32_t)(count % 3), g, target & 1u), pc, FG_OW, FG_OH);
    }
    /* the Guard after the resolves (its scratch is the keys buffer: the resolves have read it, pass 1 clears it again) */
    if (!g_fg_test_noresolve)
        guard_dispatch(cmd, pc, (uint32_t)(count % 3), gens, target, "MOTION", false, 8);
    if (uim && !g_gen_early)
        mvfg_uimask_pass(cmd, seq); /* last: the game's UI for frame seq+1 is complete by now */
    g_fg_gen_blocks++;
    return true;
}

/* the LSFG Guard (mvfg.comp pass 8), recorded by the worker right after LSFG's own passes (loop_label_inline.inc):
 * MOTION's snapshot (pass 0: early snapshot or live fg_snap) every block, then - with the Guard on and LSFG's frames
 * written - its steps (including head fix, in SDR and HDR). In HDR these blocks also record the UI mask self-check and
 * pass 11 so the Guard leaves masked UI alone. */
static bool lsfg_hdr_hw(void); /* lsfg_hdr.inc (included after this file) */
static void lsfg_guard_record(VkCommandBuffer cmd, uint64_t seq, uint32_t gens, uint32_t target, bool generated)
{
    if (!g_fg_ready || !g_backend)
        return;
    uint32_t words[3][8];
    uint64_t in[22];
    if (!mv_snapshot(words, in))
        return;
    ps5vk_ps5_set_raw_view(g_mv_views[0], words[0]);
    ps5vk_ps5_set_raw_view(g_mv_views[1], words[1]);
    fg_push pc = {};
    pc.seq = (uint32_t)seq;
    const uint64_t calls = g_mv_calls;
    const uint64_t new_calls = calls - g_fg_calls_seen;
    g_fg_calls_seen = calls;
    g_fg_zero_run = new_calls ? 0u : g_fg_zero_run + 1u;
    const bool stale = g_fg_stale_on && g_fg_zero_run >= FG_STALE_RUN;
    const uint64_t cuts = g_mv_cuts;
    const bool cut = g_fg_cut_on && cuts != g_fg_cuts_seen && new_calls != 0;
    g_fg_cuts_seen = cuts;
    pc.stale = (stale ? 1u : 0u) | (cut ? 2u : 0u);
    if (es_early(seq))
    {
        pc.stale |= 4u;
        fg_dispatch(cmd, 0, g_fg_set_snap, pc, 8, 8);
        pc.stale &= ~4u;
    }
    else if (!fg_snap(cmd, words, seq, pc))
        return;
    if (!generated || g_backend->Count() == 0 || !fg_gen_size(seq, pc))
        return;
    pc.ntimes = gens;
    pc.t0 = gens == 2 ? 1.0f / 3.0f : 0.5f;
    pc.t1 = 2.0f / 3.0f;
    const uint32_t r = (uint32_t)((g_backend->Count() - 1) % 3);
    const bool uim = g_fg_guard_on && g_fg_hdr && gens >= 1 && gens <= 2 && mvfg_uimask_can();
    const bool sw10 = g_fg_hdr && !lsfg_hdr_hw();
    pc.hud_mask = (g_fg_headfix_on ? FG_GUARD_HEADFIX : 0u) | (sw10 ? 2u : 0u) | (g_fg_hdr ? 2048u : 0u) |
                  (uim && g_fg_uimask_on ? 4096u : 0u);
    if (uim)
        mvfg_uimask_check(cmd, seq, g_fg_set_resolve[r][0][target & 1], sw10, g_fg_hdr);
    guard_dispatch(cmd, pc, r, gens, target, "LSFG", true, 9); /* #153's LSFG Guard: mvfg.comp PASS 9 */
    if (uim)
        mvfg_uimask_pass(cmd, seq);
}

