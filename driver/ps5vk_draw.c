/*
 * PS5 Vulkan driver - rendering and draws.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Milestone 5 Phase B7 (docs/M5_PHASE_B.md). A draw records the frame of the
 * test runner's b4-headless test, which the console rendered exactly (runs
 * pid 107 and 108):
 * 1. one indirect context register table: the colour target's 16 CB_COLOR0
 *    registers, 15 viewport, guard-band, scissor and target-mask registers,
 *    the 34 linked context records and both shaders' context registers;
 * 2. the linked uniform table;
 * 3. one SH register table with both shaders' SH registers;
 * 4. DRAW_INDEX_AUTO.
 * Submission ends the stream with the colour-buffer barrier and the
 * completion marker (ps5vk_queue.c).
 *
 * The CB_COLOR0 registers start from AGC's context defaults and are adjusted
 * as append_target_registers adjusts them (src/diagnostics.cpp, after
 * ProsperoLight's render_frame and ps5-opengl's append_target_state), with
 * COMP_SWAP_STD, which stores R, G, B, A bytes. The viewport follows Vulkan's
 * transform as RADV programs it, y scale +height/2, so clip y = -1 lands on
 * the target's first row. ProsperoLight's registers use -height/2, the OpenGL
 * orientation the M3 vertex probe read back; the full-target triangle covers
 * every pixel either way, and runner test b7-corner reads the orientation
 * back.
 *
 * Render passes and framebuffers are Mesa's common implementation over
 * vkCmdBeginRendering. Image layouts carry no state here, so pipeline
 * barriers record nothing; the colour-buffer barrier ends every submission.
 *
 * What the hardware has not rendered through this path is refused: recording
 * fails with VK_ERROR_UNKNOWN at vkEndCommandBuffer, and the reason is logged.
 * Only renderings into one colour attachment are accepted, a single-level
 * R8G8B8A8_UNORM or B8G8R8A8_UNORM image (swapchain images, Phase C1) --
 * 3840x2160, or with one sample any size up to the advertised framebuffer size
 * (ps5vk_attachment_size_supported) -- over its whole area that is loaded or not
 * cared about; only draws of one instance from vertex and instance 0, with a
 * viewport and scissor covering the target, and a pipeline whose state
 * ps5vk_pipeline.c accepts for drawing.
 *
 * Phase C4 adds the combined image-sampler descriptor: a set-0 binding whose
 * compiler metadata reads a 48-byte entry gets one, word for word as the
 * console's M3 texture canary and M4 render-to-texture test wrote it
 * (src/diagnostics.cpp, write_image_descriptor), built from the image its view
 * names and the sampler's word. Those canaries' images are the only ones a
 * descriptor accepts. A draw that samples a target an earlier draw in the same
 * command buffer rendered into carries the colour-buffer barrier before its
 * words (RELEASE_MEM event 45, the packet the M4 runner recorded) and splits
 * the submission there, with no copy at the split: the barrier flushes the
 * colour buffers, and the split's waited-for step boundary is what makes the
 * sample wait for the flush to drain (HARDWARE_FINDINGS.md; ps5vk_queue.c,
 * ps5vk_cmd_buffer_split).
 */

#include "ps5vk_private.h"

#include "vk_format.h"
#include "vk_framebuffer.h"
#include "vk_render_pass.h"

#include <assert.h>
#include <string.h>

/* CB_COLOR0_INFO fields (AMD's gfx103 register headers, which ps5-opengl's
 * third_party/opengnm carries): FORMAT bits 2-6 (V_028C70_COLOR_*), NUMBER_TYPE
 * bits 8-10 (V_028C70_NUMBER_*), COMP_SWAP bits 11-12 (V_028C70_SWAP_*),
 * SIMPLE_FLOAT bit 15, which CB_COLOR_INFO needs for a colour target's export
 * conversion and blending (Mesa sets it for every colour target). The format's
 * three values come from ps5vk_find_colour_format (driver/ps5vk_image.c). */
#define PS5VK_CB_FORMAT_MASK (UINT32_C(0x1f) << 2)
#define PS5VK_CB_FORMAT_SHIFT 2
#define PS5VK_CB_NUMBER_TYPE_MASK (UINT32_C(0x7) << 8)
#define PS5VK_CB_NUMBER_TYPE_SHIFT 8
#define PS5VK_CB_COMP_SWAP_MASK (UINT32_C(0x3) << 11)
#define PS5VK_CB_COMP_SWAP_SHIFT 11
/* The number-type-dependent bits, as Mesa's ac_build_cb_state sets them:
 * BLEND_CLAMP (bit 15) is set for the normalized and sRGB types and clear for
 * the integer ones, BLEND_BYPASS (bit 16) is set for the integer ones ("set
 * blend bypass according to docs if SINT/UINT"), and ROUND_MODE (bit 18) is set
 * for every type that is not normalized. SIMPLE_FLOAT (bit 17) stays whatever
 * AGC's default word carries, which is the state every frame before
 * V0-formats' colour targets ran with. */
#define PS5VK_CB_BLEND_CLAMP (UINT32_C(1) << 15)
#define PS5VK_CB_BLEND_BYPASS (UINT32_C(1) << 16)
#define PS5VK_CB_ROUND_MODE (UINT32_C(1) << 18)
#define PS5VK_CB_NUMBER_UNORM 0u
#define PS5VK_CB_NUMBER_SNORM 1u
#define PS5VK_CB_NUMBER_UINT 4u
#define PS5VK_CB_NUMBER_SINT 5u
#define PS5VK_CB_NUMBER_SRGB 6u
/* The size of every attachment the hardware rendered through this driver before
 * the target-size probe (M2-M4, B4, B5 and the C phases), which every recorded
 * golden's stream holds. The sizes a rendering may name are
 * ps5vk_attachment_size_supported's. */
#define PS5VK_RECORDED_TARGET_WIDTH 3840u
#define PS5VK_RECORDED_TARGET_HEIGHT 2160u
#define PS5VK_VIEWPORT_REGISTER_COUNT 15
/* CB_BLEND0_CONTROL (0x1e0) and CB_COLOR_CONTROL (0x202), the two registers a
 * blending draw adds to its colour target's: the word the pipeline's
 * colour-blend state becomes and colour control with RB+ off, which is what the
 * M4 blend canary and ps5-opengl's runtime write (docs/HARDWARE_FINDINGS.md). A
 * draw whose pipeline does not blend records neither, so every earlier draw's
 * words are unchanged. */
#define PS5VK_BLEND_REGISTER_COUNT 2
#define PS5VK_BLEND_CONTROL_REGISTER 0x1e0
/* pcsx2-vk (PS5VK_FULL_STATE): the CB_BLEND0_CONTROL word of a pipeline that
 * does not blend -- AGC's own default for the register (ENABLE clear), which
 * every draw ran with before the first blending draw of a run -- and the null
 * depth surface a draw without a depth attachment programs: DB_Z_INFO with
 * FORMAT Z_INVALID (NUM_SAMPLES the rendering's), DB_STENCIL_INFO with FORMAT
 * STENCIL_INVALID and DB_DEPTH_CONTROL 0, RADV's radv_emit_null_ds_state. */
#define PS5VK_BLEND_DISABLED_WORD 0x20010001u
#define PS5VK_Z_INFO_REGISTER 0x010
#define PS5VK_STENCIL_INFO_REGISTER 0x011
#define PS5VK_NULL_DEPTH_COUNT 3
/* CB_BLEND_RED/GREEN/BLUE/ALPHA (0x105 to 0x108): the four registers a
 * pipeline whose blend state reads the blend constants records, with the
 * constants' bits. A pipeline that does not leaves them at AGC's defaults. */
#define PS5VK_BLEND_CONSTANT_REGISTER 0x105
/* R1's rasterization registers, in the context table's own numbering (the
 * register database's MMIO address over four, minus 0xA000, which is what every
 * offset here is): PA_CL_CLIP_CNTL at 0x204, PA_SU_SC_MODE_CNTL at 0x205 and
 * polygon offset's block -- PA_SU_POLY_OFFSET_DB_FMT_CNTL at 0x2de through
 * PA_SU_POLY_OFFSET_BACK_OFFSET at 0x2e3, the six words ps5-opengl's runtime
 * writes in that order (src/platform/ps5_agc_native_runtime.c:3393) and the
 * ones a depth-biased pipeline's draw records (PS5_VULKAN_REQUESTS.md, R1). */
#define PS5VK_CLIP_CONTROL_REGISTER 0x204
#define PS5VK_RASTERIZER_REGISTER 0x205
#define PS5VK_CLIP_CONTROL_DISCARD (UINT32_C(1) << 22)
#define PS5VK_POLY_OFFSET_DB_FMT_REGISTER 0x2de
#define PS5VK_POLY_OFFSET_COUNT 6
/* The block's own two enables, in PA_SU_SC_MODE_CNTL (0x205): without them the
 * six words do nothing (ps5vk_pipeline.c, measured in Klog_Logs/r-depth-bias2.log
 * before they were set). */
#define PS5VK_RASTERIZER_POLY_OFFSET_FRONT (UINT32_C(1) << 11)
#define PS5VK_RASTERIZER_POLY_OFFSET_BACK (UINT32_C(1) << 12)
/* PA_SU_POLY_OFFSET_DB_FMT_CNTL for a 32-bit float depth attachment, which is
 * ps5-opengl's own word for GFX10 D32F: -23 in the low byte's signed
 * POLY_OFFSET_NEG_NUM_DB_BITS and POLY_OFFSET_DB_IS_FLOAT_FMT set
 * (src/gallium/ps5/ps5_screen.c:2151, "GFX10 D32F: -23 depth bits plus
 * floating-point format"). A UNORM depth attachment's word is not measured, so
 * a bias through one is refused by name rather than guessed at. */
#define PS5VK_POLY_OFFSET_DB_FMT_D32F 0x000001e9u
/* R8: the three words a line list's draw records, and no other draw does, in the
 * same numbering, sourced from the register database and RADV rather than
 * guessed:
 *   VGT_GS_OUT_PRIM_TYPE (0x29b) = LINESTRIP 1: what the NGG stage's primitives
 *     are rasterized as. The link writes this register among its context
 *     records (a triangle list's holds TRISTRIP 2, golden/c1-triangle); RADV
 *     derives it from the topology (radv_conv_prim_to_gs_out: a line list is
 *     LINESTRIP), and the draw writes it after the linked records, so the
 *     value holds whichever the link chose.
 *   PA_SU_LINE_CNTL (0x282) = 8: WIDTH is half the line's width in 12.4 fixed
 *     point, so 1.0 is 8 -- RADV's width * 8 and ps5-opengl's default
 *     point/line block (ps5_agc_native_runtime.c, runtime_point_line[2]).
 *   PA_SC_LINE_CNTL (0x2f7) = 0: RADV's word for Vulkan's default
 *     (non-rectangular) lines, no perpendicular end caps and no DX10 diamond
 *     test ("unnecessary with Vulkan", radv_cmd_buffer.c); strictLines is
 *     reported false, which is what allows it. */
#define PS5VK_GS_OUT_PRIM_TYPE_REGISTER 0x29b
#define PS5VK_GS_OUT_PRIM_LINESTRIP 1u
#define PS5VK_LINE_WIDTH_REGISTER 0x282
#define PS5VK_LINE_WIDTH_ONE 8u
#define PS5VK_LINE_CONTROL_REGISTER 0x2f7
#define PS5VK_LINE_CONTROL_NON_STRICT 0u
#define PS5VK_LINE_REGISTER_COUNT 3
#define PS5VK_BLEND_CONSTANT_COUNT 4
#define PS5VK_COLOR_CONTROL_REGISTER 0x202
#define PS5VK_COLOR_CONTROL_WORD 0x00cc0011u
/* DRAW_INDEX_AUTO's VGT_DRAW_INITIATOR: DI_SRC_SEL_AUTO_INDEX. */
#define PS5VK_DRAW_AUTO_INDEX 2
/* The SH offsets of the vertex and pixel user data (src/diagnostics.cpp and
 * the m3/m4 probes' recorded streams). */
#define PS5VK_VERTEX_USER_DATA_OFFSET 0x8c
#define PS5VK_PIXEL_USER_DATA_OFFSET 0x0c
/* One vertex-buffer table record, ps5-opengl's stride form: address low,
 * address high with the stride, the vertices a draw fetches, flags
 * (src/diagnostics.cpp, kVertexBufferFlags). */
#define PS5VK_VERTEX_RECORD_WORDS 4
#define PS5VK_VERTEX_BUFFER_FLAGS 0x5204u
/* A uniform-buffer descriptor in the recorded hardware-run form: address low,
 * address high with the element stride, element count, flags
 * (src/diagnostics.cpp, kUniformBufferFlags). */
#define PS5VK_UNIFORM_BUFFER_FLAGS (0xfacu | (77u << 12))
/* A texel buffer's word 3 is the view's own: the format entry's DST_SEL
 * selectors (the same field, and the same three-bit channel numbers, the image
 * descriptor's word 1 takes), the view's GFX10 format word in the FORMAT field
 * (S_008F0C_FORMAT_GFX10, the register database's combined numbering, which
 * this driver's fetch words already use) and RESOURCE_LEVEL, which is the bit
 * RADV's own texel-buffer descriptor sets on GFX10
 * (radv_make_texel_buffer_descriptor). ADD_TID_ENABLE is deliberately **not**
 * set: it makes the hardware add the thread's id to the element index -- it is
 * what a scratch buffer's descriptor uses -- and a fetch with it walks off the
 * end of a small view, which is what the first console run of the texel-buffer
 * probe measured (docs/M5_PHASE_C.md, blocker round 5). */
#define PS5VK_TEXEL_BUFFER_RESOURCE_LEVEL (UINT32_C(1) << 24)
#define PS5VK_TEXEL_BUFFER_FORMAT(word) (((word) & 0x7fu) << 12)
/* The 48-byte combined image-sampler descriptor, word for word as
 * src/diagnostics.cpp's write_image_descriptor writes it: the M3 texture
 * canary and the M4 render-to-texture test ran exactly these words. Word 0
 * holds the image address's high bits, word 1 the RGBA8 format, the low two
 * bits of its width and the address's top byte, word 2 the extent and the
 * resource level, word 3 the image kind (untiled texture storage, or a tiled
 * colour target), words 5, 8 and 9 the single level, clamp-to-edge addressing
 * and the LOD range, and word 10 the sampler's own word (ps5vk_image.c). The
 * words the canary leaves zero stay zero, word 4 included: it is the custom
 * row pitch of an untiled resource, which only an image whose width is not a
 * whole number of 256-byte rows needs (ps5vk_sampled_image). */
#define PS5VK_TEXTURE_RESOURCE_LEVEL UINT32_C(0x80000000)
/* Word 3's image kind: untiled texture storage, or a tiled colour target. Its
 * low twelve bits are the DST_SEL channel selectors, which come from the
 * format the view samples rather than from here (ps5vk_private.h,
 * PS5VK_FORMAT_SWIZZLE_RGBA). */
#define PS5VK_TEXTURE_2D_KIND UINT32_C(0x90000000)
#define PS5VK_TEXTURE_2D_TILED_KIND UINT32_C(0x91b00000)
/* SQ_IMG_RSRC_WORD3's TYPE (bits 28-31) for the layered views D1 adds: the
 * register database's SQ_RSRC_IMG_TYPE has 2D 9, CUBE 11 and 2D_ARRAY 13, and
 * SW_MODE 20-24 carries the same 64 KiB swizzle the tiled 2D kind does
 * (docs/HARDWARE_FINDINGS.md). */
#define PS5VK_TEXTURE_SWIZZLE UINT32_C(0x01b00000)
/* The same field for a depth surface the driver rendered into: SW_MODE 24,
 * 64KB_Z_X, the swizzle its DB_Z_INFO carries (ps5vk_depth_registers) and the
 * one ps5-opengl's depth target uses (HARDWARE_FINDINGS.md). A texture
 * descriptor names the surface's own swizzle, as RADV's does
 * (S_00A00C_SW_MODE(surf->u.gfx9.swizzle_mode)), so a rendered depth image is
 * sampled with 24 where a colour target is sampled with 27. Only the pcsx2-vk
 * runner case v0-depth-sample reads one back; until the console runs it this
 * is the register database's reading, not a measurement. */
#define PS5VK_TEXTURE_DEPTH_SWIZZLE UINT32_C(0x01800000)
#define PS5VK_TEXTURE_2D_ARRAY_KIND (UINT32_C(0xd) << 28)
#define PS5VK_TEXTURE_CUBE_KIND (UINT32_C(0xb) << 28)
#define PS5VK_TEXTURE_SINGLE_LEVEL UINT32_C(0x00400000)
#define PS5VK_TEXTURE_CLAMP_TO_EDGE (2u | (2u << 3) | (2u << 6))
#define PS5VK_TEXTURE_LOD_RANGE UINT32_C(0x00fff000)
/* M4's render-to-texture barrier, as the runner recorded it and the queue
 * writes it: RELEASE_MEM event 45 with control 12, which flushes and
 * invalidates the colour buffers so a draw that samples one this command
 * buffer rendered into sees what the render wrote (HARDWARE_FINDINGS.md;
 * ps5vk_queue.c has the queue's copy of the same packet). */
#define PS5VK_COLOUR_BARRIER_EVENT 45
#define PS5VK_COLOUR_BARRIER_CONTROL 12
/* The most words one draw records: three 5-word register-table loads, both
 * stages' user data at the 16-dword maximum and a 14-word indexed draw (the
 * index size, base, count and DRAW_INDEX_2 packets), which is more than
 * DRAW_INDEX_AUTO's 3. */
/* pcsx2-vk: + 8 for the breadcrumb RELEASE_MEM after the draw (PS5VK_BREADCRUMBS),
 * and the in-stream barrier's wait after its RELEASE_MEM, which takes the
 * barrier's 8 (PS5VK_GPU_BARRIER_WORDS). */
#define PS5VK_DRAW_MAX_WORDS                                                                     \
   (PS5VK_GPU_BARRIER_WORDS + 5 + 5 + 5 + 2 * (2 + PS5VK_MAX_USER_DATA) + 14 + 8)
/* pcsx2-vk (vk-285-58, reg_direct): the room for a draw's context records as
 * SET_CONTEXT_REG packets, three words a record at most. A draw whose records
 * need more loads them from its table. */
#define PS5VK_DRAW_DIRECT_WORDS 768u
/* The breadcrumb is the queue's completion marker packet (ps5vk_queue.c):
 * end-of-pipe event 40, written once everything before it has completed. */
#define PS5VK_BREADCRUMB_EVENT 40
#define PS5VK_BREADCRUMB_CONTROL 0x30c
/* AGC's context defaults: a pointer to block pointers at offset 0, the first
 * block's record count at 0x20 (the layout the test runner reads). */
#define PS5VK_DEFAULTS_COUNT_OFFSET 0x20

/* gfx103 context register offsets: (address - 0x28000) / 4, one row per register
 * and one column per colour attachment, in attachment order. Derived from
 * amdgfxregs.h's gfx103 rows -- the header carries gfx9, gfx10, gfx103, gfx11 and
 * gfx115 under the same names, and its generation comments are a small language
 * ("<= gfx9, >= gfx10" covers everything, which two earlier readings of it got
 * wrong) -- and validated: row 0 reproduces, dword for dword, the sixteen
 * entries this table carried when it held one target (0x318 .. 0x3b8).
 *
 * Two per-target strides, and they are not the same one:
 *   - the ten registers from CB_COLORi_BASE to CB_COLORi_DCC_BASE stride by **15**
 *     dwords (0x318, 0x327, 0x336, 0x345);
 *   - the six from CB_COLORi_BASE_EXT to CB_COLORi_ATTRIB3 stride by **1** dword,
 *     with the fields eight dwords apart (0x390 .. 0x393, 0x398 .. 0x39b, ...).
 * A table built as "target 0 plus one stride" would be right for one family and
 * silently wrong for the other: writing target 1's INFO 15 dwords off lands in
 * another register and produces a plausible picture with corrupted state, not an
 * error (docs/REQUESTS_RESPONSE.md, step 1). */
static const uint16_t ps5vk_target_offsets[PS5VK_TARGET_REGISTER_COUNT][PS5VK_MAX_COLOR_TARGETS] = {
   [0] = {0x318, 0x327, 0x336, 0x345},  /* CB_COLORi_BASE */
   [1] = {0x31b, 0x32a, 0x339, 0x348},  /* CB_COLORi_VIEW */
   [2] = {0x31c, 0x32b, 0x33a, 0x349},  /* CB_COLORi_INFO */
   [3] = {0x31d, 0x32c, 0x33b, 0x34a},  /* CB_COLORi_ATTRIB */
   [4] = {0x31e, 0x32d, 0x33c, 0x34b},  /* CB_COLORi_DCC_CONTROL */
   [5] = {0x31f, 0x32e, 0x33d, 0x34c},  /* CB_COLORi_CMASK */
   [6] = {0x321, 0x330, 0x33f, 0x34e},  /* CB_COLORi_FMASK */
   [7] = {0x323, 0x332, 0x341, 0x350},  /* CB_COLORi_CLEAR_WORD0 */
   [8] = {0x324, 0x333, 0x342, 0x351},  /* CB_COLORi_CLEAR_WORD1 */
   [9] = {0x325, 0x334, 0x343, 0x352},  /* CB_COLORi_DCC_BASE */
   [10] = {0x390, 0x391, 0x392, 0x393}, /* CB_COLORi_BASE_EXT */
   [11] = {0x398, 0x399, 0x39a, 0x39b}, /* CB_COLORi_CMASK_BASE_EXT */
   [12] = {0x3a0, 0x3a1, 0x3a2, 0x3a3}, /* CB_COLORi_FMASK_BASE_EXT */
   [13] = {0x3a8, 0x3a9, 0x3aa, 0x3ab}, /* CB_COLORi_DCC_BASE_EXT */
   [14] = {0x3b0, 0x3b1, 0x3b2, 0x3b3}, /* CB_COLORi_ATTRIB2 */
   [15] = {0x3b8, 0x3b9, 0x3ba, 0x3bb}, /* CB_COLORi_ATTRIB3 */
};
/* The AGC context default of a register, when AGC has one. */
static bool
ps5vk_default_register(uint16_t offset, uint32_t *value)
{
   const void *const defaults = sceAgcGetRegisterDefaults();
   if (!defaults)
      return false;
   const struct ps5vk_agc_register *const *blocks;
   uint32_t count;
   memcpy(&blocks, defaults, sizeof(blocks));
   memcpy(&count, (const uint8_t *)defaults + PS5VK_DEFAULTS_COUNT_OFFSET, sizeof(count));
   for (uint32_t index = 0; blocks && blocks[0] && index < count; index++) {
      if (blocks[0][index].offset == offset) {
         *value = blocks[0][index].value;
         return true;
      }
   }
   return false;
}

/* Target 0's sixteen defaults in ps5vk_target_offsets' row order; false when
 * one is missing. */
static bool
ps5vk_lookup_target_defaults(uint32_t *values)
{
   for (unsigned index = 0; index < PS5VK_TARGET_REGISTER_COUNT; index++) {
      if (!ps5vk_default_register(ps5vk_target_offsets[index][0], &values[index]))
         return false;
   }
   return true;
}

/* pcsx2-vk (vk-285-37): target 0's defaults, looked up once. Every rendering
 * used to look up all sixteen of them, one sceAgcGetRegisterDefaults call each,
 * and on the console that call is not free: it goes into libkernel and costs
 * about a microsecond. PCSX2 begins hundreds of renderings a frame, so the
 * lookups took 44% of its GS thread in Ratchet & Clank 3 at 6x (vk-285-36's GS
 * profile: 45 fps, about 2,100 draws a frame, the GPU busy 7.9 ms of it). AGC's
 * defaults are constants of the library for the life of the process, so the
 * first complete lookup answers every later one. ps5vk_CreateDevice makes it
 * once, right after sceAgcInit (ps5vk_draw_load_target_defaults), so every
 * command buffer is recorded after it. A lookup that finds a default missing
 * is not kept: each rendering then looks again, exactly as before. */
static bool ps5vk_target_defaults_found;
static uint32_t ps5vk_target_defaults[PS5VK_TARGET_REGISTER_COUNT];

void
ps5vk_draw_load_target_defaults(void)
{
   ps5vk_target_defaults_found = ps5vk_lookup_target_defaults(ps5vk_target_defaults);
   fprintf(stderr, "[ps5vk] colour target defaults: %s\n",
           ps5vk_target_defaults_found ? "looked up once"
                                       : "one missing; every rendering looks them up");
}

/* The 16 CB_COLOR0 registers as AGC's own context defaults hold them: what a
 * rendering with no colour attachment keeps, so a draw that writes no colour
 * still programs a target (vk_meta's depth clear is the pass that needs this).
 * False when a default is missing. */
static bool
ps5vk_default_target_registers(struct ps5vk_agc_register *records, uint32_t target)
{
   assert(target < PS5VK_MAX_COLOR_TARGETS);
   /* AGC's default set describes the **first** colour target: it does not carry
    * CB_COLOR1..3's copies of these registers, and it is not required to -- the
    * console's set happened to answer for them, the host model's does not, and
    * either could change. A field's default belongs to the *field*, not to the
    * target: CB_COLORi_INFO's bits that say "no compression" mean the same thing
    * for every i. So every row starts from target 0's defaults and takes only its
    * own offsets from the table, which is what makes a rendering into the second,
    * third or fourth attachment program the same register shapes as the first
    * (R7 step 1b; before this, target 1's uncomputed fields -- CB_COLOR1_BASE_EXT
    * among them -- kept values no target wrote, and the console's clear reached
    * attachment 0 while attachment 1 stayed at zero). */
   uint32_t looked_up[PS5VK_TARGET_REGISTER_COUNT];
   const uint32_t *first = ps5vk_target_defaults;
   if (!ps5vk_target_defaults_found) {
      if (!ps5vk_lookup_target_defaults(looked_up))
         return false;
      first = looked_up;
   }
   for (unsigned index = 0; index < PS5VK_TARGET_REGISTER_COUNT; index++) {
      records[index] = (struct ps5vk_agc_register){
         .offset = ps5vk_target_offsets[index][target], .value = first[index]};
   }
   return true;
}

/* The 16 DB_* registers of a depth target, as ps5-opengl's hardware-run
 * append_depth_target_state writes them and the M4 step 1 canary ran them
 * (HARDWARE_FINDINGS.md): D32F in 64 KiB tiles (DB_Z_INFO 0x80000183), stencil
 * disabled (DB_STENCIL_INFO 0x20000180), the Z read and write bases low
 * (address >> 8) and high (address >> 40), depth view 0 (DB_DEPTH_VIEW) and the
 * target size (DB_DEPTH_SIZE_XY). The clear registers stay zero: a depth clear
 * is a draw, not a fast clear here.
 *
 * A stencil-bearing format turns the stencil half on (round 12): DB_STENCIL_INFO
 * FORMAT is STENCIL_8 (1) and its bases are the stencil plane's own, one byte a
 * texel in the same 64 KiB Z_X swizzle (ps5vk_image_stencil_plane). Its SW_MODE
 * is the depth surface's own 24 and TILE_STENCIL_DISABLE (bit 29) stays set, the
 * word ps5-opengl's runtime programs for the separate stencil buffer its
 * validated depth/stencil path binds; RADV's own combined-plane path leaves that
 * bit clear and is the candidate to fall back on if the console refuses this
 * one. D24_UNORM_S8_UINT's depth word is Z_24 (2) where D32F's is Z_32_FLOAT
 * (3); D32_SFLOAT_S8_UINT keeps D32F's measured word unchanged. */
static void
ps5vk_depth_registers(uint64_t address, uint64_t stencil_address, VkExtent2D extent,
                      VkSampleCountFlagBits samples, VkFormat format,
                      struct ps5vk_agc_register *records)
{
   const uint32_t low = (uint32_t)(address >> 8);
   const uint32_t high = (uint32_t)(address >> 40);
   const bool stencil = vk_format_has_stencil(format) && stencil_address != 0;
   /* Zero for every depth-only format, which is what the console's own recorded
    * depth frames carry (golden/c5-depth): a format without a stencil plane must
    * record exactly the words it recorded before the stencil half existed. */
   const uint32_t stencil_low = stencil ? (uint32_t)(stencil_address >> 8) : 0;
   const uint32_t stencil_high = stencil ? (uint32_t)(stencil_address >> 40) : 0;
   /* DB_Z_INFO: the word the console measured for D32_SFLOAT (0x80000183) with
    * its FORMAT field (bits 0-3) changed for another depth format -- the
    * register database's ZFormat has Z_16 = 1, Z_24 = 2 and Z_32_FLOAT = 3, so
    * a D16 target's word is 0x80000181 and a D24S8 target's 0x80000182 -- and
    * NUM_SAMPLES (bits 2-3, the sample count's log2) set for a four-sample
    * target (docs/HARDWARE_FINDINGS.md, C8's depth half; round 14's groundwork).
    */
   const uint32_t z_format = format == VK_FORMAT_D16_UNORM   ? 1u
                             : format == VK_FORMAT_D24_UNORM_S8_UINT ? 2u
                                                                     : 3u;
   const uint32_t z_info = (0x80000180u | z_format) |
                           (samples == VK_SAMPLE_COUNT_4_BIT ? (2u << 2) : 0u);
   const struct ps5vk_agc_register depth[PS5VK_DEPTH_REGISTER_COUNT] = {
      {0x010, 0, z_info}, /* DB_Z_INFO */
      {0x011, 0, stencil ? 0x20000181u : 0x20000180u}, /* DB_STENCIL_INFO */
      {0x012, 0, low},                                 /* DB_Z_READ_BASE */
      {0x013, 0, stencil_low},                         /* DB_STENCIL_READ_BASE */
      {0x014, 0, low},                                 /* DB_Z_WRITE_BASE */
      {0x015, 0, stencil_low},                         /* DB_STENCIL_WRITE_BASE */
      {0x01a, 0, high},                                /* DB_Z_READ_BASE_HI */
      {0x01b, 0, stencil_high},                        /* DB_STENCIL_READ_BASE_HI */
      {0x01c, 0, high},                                /* DB_Z_WRITE_BASE_HI */
      {0x01d, 0, stencil_high},                        /* DB_STENCIL_WRITE_BASE_HI */
      {0x01e, 0, 0},           /* DB_HTILE_DATA_BASE_HI */
      {0x002, 0, 0},           /* DB_DEPTH_VIEW */
      {0x005, 0, 0},           /* DB_HTILE_DATA_BASE */
      {0x007, 0, (extent.width - 1u) | ((extent.height - 1u) << 16)}, /* DB_DEPTH_SIZE_XY */
      {0x00b, 0, 0},           /* DB_DEPTH_CLEAR */
      {0x00a, 0, 0},           /* DB_STENCIL_CLEAR */
   };
   memcpy(records, depth, sizeof(depth));
}

/* The draw's DB_DEPTH_CONTROL word from the pipeline's depth and stencil state:
 * Z_ENABLE (bit 1), Z_WRITE_ENABLE (bit 2) and ZFUNC (bits 4-6), which is what
 * the M4 step 1 canary recorded at both ends (0x16 LESS, 0x76 ALWAYS;
 * HARDWARE_FINDINGS.md), plus -- round 12 -- STENCIL_ENABLE (bit 0),
 * BACKFACE_ENABLE (bit 7, which makes the back face read the register's own
 * back-face stencil state) and the two faces' STENCILFUNC (bits 8-10 and
 * 20-22). Vulkan's compare op order is the register's, the same way its depth
 * compare's is, so both functions are the enum's own value. RADV's emission is
 * the reference (radv_emit_depth_stencil_state). */
static uint32_t
ps5vk_depth_control(const struct vk_dynamic_graphics_state *dynamic, bool stencil_bound)
{
   const bool stencil = stencil_bound && dynamic->ds.stencil.test_enable;
   /* Not one stencil bit when the attachment has no stencil plane: Vulkan
    * ignores the stencil test there, and a word that kept the reference's
    * compare function would program a test nothing carries the plane for. */
   const uint32_t stencil_bits =
      stencil ? (UINT32_C(1) << 0) | (UINT32_C(1) << 7) |
                   ((uint32_t)dynamic->ds.stencil.front.op.compare << 8) |
                   ((uint32_t)dynamic->ds.stencil.back.op.compare << 20)
              : 0;
   return stencil_bits | (dynamic->ds.depth.test_enable ? UINT32_C(1) << 1 : 0) |
          (dynamic->ds.depth.write_enable ? UINT32_C(1) << 2 : 0) |
          ((uint32_t)dynamic->ds.depth.compare_op << 4);
}

/* A VkStencilOp as DB_STENCIL_CONTROL's four-bit operation field. Vulkan's
 * order is not the register's: REPLACE is the register's STENCIL_REPLACE_TEST
 * (3), the operations that clamp are 5 and 6 and the ones that wrap are 8 and
 * 9, which is RADV's own table (radv_translate_stencil_op). */
static uint32_t
ps5vk_stencil_op(VkStencilOp op)
{
   switch (op) {
   case VK_STENCIL_OP_KEEP: return 0;                 /* STENCIL_KEEP */
   case VK_STENCIL_OP_ZERO: return 1;                 /* STENCIL_ZERO */
   case VK_STENCIL_OP_REPLACE: return 3;              /* STENCIL_REPLACE_TEST */
   case VK_STENCIL_OP_INCREMENT_AND_CLAMP: return 5;  /* STENCIL_ADD_CLAMP */
   case VK_STENCIL_OP_DECREMENT_AND_CLAMP: return 6;  /* STENCIL_SUB_CLAMP */
   case VK_STENCIL_OP_INVERT: return 7;               /* STENCIL_INVERT */
   case VK_STENCIL_OP_INCREMENT_AND_WRAP: return 8;   /* STENCIL_ADD_WRAP */
   case VK_STENCIL_OP_DECREMENT_AND_WRAP: return 9;   /* STENCIL_SUB_WRAP */
   default: return 0;
   }
}

/* One face's DB_STENCILREFMASK word: the reference (bits 0-7), the compare mask
 * (8-15), the write mask (16-23) and the operation value (24-31). RADV writes
 * the op value 1, which only the STENCIL_REPLACE_OP operation reads and this
 * driver never programs, so every face's word is that constant. */
static uint32_t
ps5vk_stencil_refmask(const struct vk_stencil_test_face_state *face)
{
   return (uint32_t)face->reference | ((uint32_t)face->compare_mask << 8) |
          ((uint32_t)face->write_mask << 16) | (UINT32_C(1) << 24);
}

/* The three stencil registers a draw whose pipeline tests stencil adds beside
 * the depth target's: the six face operations in DB_STENCIL_CONTROL and the two
 * faces' reference words. A pipeline that does not test stencil programs none of
 * them, exactly as RADV's emission does not. */
static void
ps5vk_stencil_registers(const struct vk_dynamic_graphics_state *dynamic,
                        struct ps5vk_agc_register *records)
{
   const struct vk_stencil_test_face_state *const front = &dynamic->ds.stencil.front;
   const struct vk_stencil_test_face_state *const back = &dynamic->ds.stencil.back;
   const uint32_t control = ps5vk_stencil_op(front->op.fail) |
                            (ps5vk_stencil_op(front->op.pass) << 4) |
                            (ps5vk_stencil_op(front->op.depth_fail) << 8) |
                            (ps5vk_stencil_op(back->op.fail) << 12) |
                            (ps5vk_stencil_op(back->op.pass) << 16) |
                            (ps5vk_stencil_op(back->op.depth_fail) << 20);
   records[0] = (struct ps5vk_agc_register){.offset = PS5VK_STENCIL_CONTROL_REGISTER,
                                           .value = control};
   records[1] = (struct ps5vk_agc_register){.offset = PS5VK_STENCIL_REFMASK_REGISTER,
                                           .value = ps5vk_stencil_refmask(front)};
   records[2] = (struct ps5vk_agc_register){.offset = PS5VK_STENCIL_REFMASK_BF_REGISTER,
                                           .value = ps5vk_stencil_refmask(back)};
}

/* The CB_COLOR0 registers of a colour target at address, from AGC's defaults
 * adjusted as the test runner adjusts them; false when a default is missing. */
static bool
ps5vk_target_registers(uint64_t address, VkExtent2D extent,
                       const struct ps5vk_colour_format *colour, VkSampleCountFlagBits samples,
                       struct ps5vk_agc_register *records, uint32_t target)
{
   if (!ps5vk_default_target_registers(records, target))
      return false;
   records[0].value = (uint32_t)(address >> 8);
   records[1].value &= 0xfc001fffu;
   /* CB_COLOR0_INFO: the format's data format, number type and component order,
    * with the three bits the number type decides. AGC's default word carries
    * the rest (the endianness, the fast-clear, compression and SIMPLE_FLOAT
    * bits) and those bits are cleared rather than inherited where a probe
    * showed the default wrong. */
   const bool normalised = colour->cb_number_type == PS5VK_CB_NUMBER_UNORM ||
                           colour->cb_number_type == PS5VK_CB_NUMBER_SNORM ||
                           colour->cb_number_type == PS5VK_CB_NUMBER_SRGB;
   const bool integer = colour->cb_number_type == PS5VK_CB_NUMBER_UINT ||
                        colour->cb_number_type == PS5VK_CB_NUMBER_SINT;
   records[2].value =
      (records[2].value &
       ~(PS5VK_CB_FORMAT_MASK | PS5VK_CB_NUMBER_TYPE_MASK | PS5VK_CB_COMP_SWAP_MASK |
         PS5VK_CB_BLEND_CLAMP | PS5VK_CB_BLEND_BYPASS | PS5VK_CB_ROUND_MODE | 0x10000000u |
         0x10000u | 0x40000u | 0x4000u)) |
      (colour->cb_format << PS5VK_CB_FORMAT_SHIFT) |
      (colour->cb_number_type << PS5VK_CB_NUMBER_TYPE_SHIFT) |
      (colour->cb_comp_swap << PS5VK_CB_COMP_SWAP_SHIFT) |
      (normalised ? PS5VK_CB_BLEND_CLAMP : 0u) | (integer ? PS5VK_CB_BLEND_BYPASS : 0u) |
      (normalised ? 0u : PS5VK_CB_ROUND_MODE);
   /* CB_COLOR0_ATTRIB's sample count and fragments per pixel (bits 12-14 and
    * 15-16, the register database's NUM_SAMPLES and NUM_FRAGMENTS): a
    * four-sample target takes the 4x encoding, and a one-sample target the
    * AGC default the M2-M4 frames ran. */
   const uint32_t sample_bits = samples == VK_SAMPLE_COUNT_4_BIT ? (2u | (2u << 3)) : 0u;
   /* The fields are cleared before they are set: a second clear here emptied
    * them again, so every four-sample target was programmed as a one-sample one
    * and the console wrote one word a texel whatever the frame did
    * (docs/M5_PHASE_C.md, C8). */
   records[3].value = (records[3].value & ~(0x7000u | 0x38000u)) | (sample_bits << 12);
   records[4].value = (records[4].value & ~(0x60u | 0x0cu | 0x00100200u | 0x80000u)) | 0x48u;
   records[5].value = 0;
   records[6].value = 0;
   records[9].value = 0;
   /* BASE_EXT's BASE_256B is the address's bits 40-47, eight bits: the half
    * CB_COLORi_BASE's 32 bits cannot hold (the depth target programs the same
    * split as DB_Z_READ_BASE_HIGH). It is per target because it is per address,
    * and this write was already per target -- an earlier round mistook it for the
    * cause of attachment 1 staying zero and added a duplicate; the cause was the
    * write masks below (R7 step 1b, corrected). */
   records[10].value = (records[10].value & 0xffffff00u) | ((uint32_t)(address >> 40) & 0xffu);
   records[11].value &= 0xffffff00u;
   records[12].value &= 0xffffff00u;
   records[13].value &= 0xffffff00u;
   records[14].value = (extent.height - 1u) | ((extent.width - 1u) << 14);
   records[15].value =
      (records[15].value & ~(0x1fffu | 0x7c000u | 0x03000000u | 0x44000000u)) | 0x6c000u |
      0x01000000u | 0x44000000u;
   return true;
}

/* gfx103 context register offsets: (address - 0x28000) / 4, the same scheme as
 * ps5vk_target_offsets. */
#define PS5VK_REG_DB_EQAA 0x201            /* 0x28804 */
#define PS5VK_REG_PA_SC_MODE_CNTL_0 0x292  /* 0x28a48 */
#define PS5VK_REG_PA_SC_CENTROID_PRIORITY_0 0x2f5 /* 0x28bd4 */
#define PS5VK_REG_PA_SC_CENTROID_PRIORITY_1 0x2f6
#define PS5VK_REG_PA_SC_AA_CONFIG 0x2f8     /* 0x28be0 */
#define PS5VK_REG_PA_SC_AA_SAMPLE_LOCS_X0Y0 0x2fe /* 0x28bf8 */
#define PS5VK_REG_PA_SC_AA_SAMPLE_LOCS_X1Y0 0x300 /* 0x28c08 */
#define PS5VK_REG_PA_SC_AA_SAMPLE_LOCS_X0Y1 0x302 /* 0x28c18 */
#define PS5VK_REG_PA_SC_AA_SAMPLE_LOCS_X1Y1 0x304 /* 0x28c28 */
#define PS5VK_REG_PA_SC_AA_MASK_X0Y0_X1Y0 0x30e /* 0x28c38 */
#define PS5VK_REG_PA_SC_AA_MASK_X0Y1_X1Y1 0x30f /* 0x28c3c */

/* The four standard four-sample locations, packed as the sample-location
 * registers hold them: the nibble pairs of (-2, -6), (6, -2), (-6, 2), (2, 6)
 * sixteenths of a pixel, which is Vulkan's standard 4x pattern (0.375, 0.125),
 * (0.875, 0.375), (0.125, 0.625), (0.625, 0.875) about the pixel centre. */
#define PS5VK_SAMPLE_LOCATIONS_4X UINT32_C(0x622ae6ae)

/* The rasterizer registers a four-sample draw adds: the sample count is what
 * decides whether the rasterizer covers one sample of a pixel or four, and the
 * CB_COLOR0_ATTRIB encoding alone leaves it at one -- which is what the console
 * measured before this (one word a texel in the four-sample target's storage,
 * docs/M5_PHASE_C.md, C8). The values are the ones radv programs for gfx10 with
 * the standard sample locations (radv_emit_default_sample_locations,
 * radv_emit_aa_state): MSAA_NUM_SAMPLES and MSAA_EXPOSED_SAMPLES are the sample
 * count's log2, MAX_SAMPLE_DIST is the pattern's own distance, the coverage
 * masks are full, PA_SC_MODE_CNTL_0 enables the rasterizer's MSAA, and DB_EQAA
 * carries the sample counts with no depth buffer (z_samples = 4) and one
 * fragment a pixel (PS_ITER_SAMPLES = log2(1) = 0). They are written out
 * rather than derived from AGC's defaults because the PC's replay only carries
 * the colour target's defaults, and both sides have to record the same table
 * (tools/golden.py, register_defaults). */
static void
ps5vk_multisample_registers(VkSampleCountFlagBits samples, uint32_t *count,
                            struct ps5vk_agc_register *records)
{
   *count = 0;
   if (samples != VK_SAMPLE_COUNT_4_BIT)
      return;
   const struct ps5vk_agc_register values[PS5VK_MULTISAMPLE_REGISTER_COUNT] = {
      /* PA_SC_AA_CONFIG: MSAA_NUM_SAMPLES (bits 0-2) and MSAA_EXPOSED_SAMPLES
       * (bits 20-22) are log2(4) = 2, MAX_SAMPLE_DIST (bits 13-16) is 6. */
      {PS5VK_REG_PA_SC_AA_CONFIG, 0, 2u | (6u << 13) | (2u << 20)},
      /* PA_SC_MODE_CNTL_0: MSAA_ENABLE (bit 0), the per-tile RB alternation and
       * the viewport scissor (bit 1), which every draw of this driver runs
       * with. */
      {PS5VK_REG_PA_SC_MODE_CNTL_0, 0, 0x23u},
      /* DB_EQAA: MAX_ANCHOR_SAMPLES (bits 0-2), MASK_EXPORT_NUM_SAMPLES (8-10)
       * and ALPHA_TO_MASK_NUM_SAMPLES (12-14) are log2(4), PS_ITER_SAMPLES
       * (4-6) is 0, and the quality bits are set. */
      {PS5VK_REG_DB_EQAA, 0,
       2u | (2u << 8) | (2u << 12) | (1u << 16) | (1u << 17) | (1u << 20)},
      {PS5VK_REG_PA_SC_AA_SAMPLE_LOCS_X0Y0, 0, PS5VK_SAMPLE_LOCATIONS_4X},
      {PS5VK_REG_PA_SC_AA_SAMPLE_LOCS_X1Y0, 0, PS5VK_SAMPLE_LOCATIONS_4X},
      {PS5VK_REG_PA_SC_AA_SAMPLE_LOCS_X0Y1, 0, PS5VK_SAMPLE_LOCATIONS_4X},
      {PS5VK_REG_PA_SC_AA_SAMPLE_LOCS_X1Y1, 0, PS5VK_SAMPLE_LOCATIONS_4X},
      /* The centroid priorities of the four-sample pattern: sample 0's
       * distance first, as radv's centroid_priority_4x is. */
      {PS5VK_REG_PA_SC_CENTROID_PRIORITY_0, 0, 0x32103210u},
      {PS5VK_REG_PA_SC_CENTROID_PRIORITY_1, 0, 0x32103210u},
      {PS5VK_REG_PA_SC_AA_MASK_X0Y0_X1Y0, 0, 0xffffffffu},
      {PS5VK_REG_PA_SC_AA_MASK_X0Y1_X1Y1, 0, 0xffffffffu},
   };
   memcpy(records, values, sizeof(values));
   *count = PS5VK_MULTISAMPLE_REGISTER_COUNT;
}

static uint32_t
ps5vk_float_bits(float value)
{
   uint32_t bits;
   memcpy(&bits, &value, sizeof(bits));
   return bits;
}

/* Viewport, guard-band, scissor and target-mask registers: Vulkan's viewport
 * transform, ProsperoLight's guard band of 1, the scissor with the window
 * offset disabled, and every channel of target 0. */
static void
ps5vk_viewport_registers(const VkViewport *viewport, const VkRect2D *scissor,
                         struct ps5vk_agc_register *records)
{
   const uint32_t left = (uint32_t)scissor->offset.x;
   const uint32_t top = (uint32_t)scissor->offset.y;
   const struct ps5vk_agc_register values[PS5VK_VIEWPORT_REGISTER_COUNT] = {
      {0x10f, 0, ps5vk_float_bits(viewport->width * 0.5f)},                    /* PA_CL_VPORT_XSCALE */
      {0x110, 0, ps5vk_float_bits(viewport->x + viewport->width * 0.5f)},      /* PA_CL_VPORT_XOFFSET */
      {0x111, 0, ps5vk_float_bits(viewport->height * 0.5f)},                   /* PA_CL_VPORT_YSCALE */
      {0x112, 0, ps5vk_float_bits(viewport->y + viewport->height * 0.5f)},     /* PA_CL_VPORT_YOFFSET */
      {0x113, 0, ps5vk_float_bits(viewport->maxDepth - viewport->minDepth)},   /* PA_CL_VPORT_ZSCALE */
      {0x114, 0, ps5vk_float_bits(viewport->minDepth)},                        /* PA_CL_VPORT_ZOFFSET */
      {0x0b4, 0, ps5vk_float_bits(MIN2(viewport->minDepth, viewport->maxDepth))}, /* PA_SC_VPORT_ZMIN_0 */
      {0x0b5, 0, ps5vk_float_bits(MAX2(viewport->minDepth, viewport->maxDepth))}, /* PA_SC_VPORT_ZMAX_0 */
      {0x2fa, 0, ps5vk_float_bits(1.0f)},                                      /* PA_CL_GB_VERT_CLIP_ADJ */
      {0x2fb, 0, ps5vk_float_bits(1.0f)},                                      /* PA_CL_GB_VERT_DISC_ADJ */
      {0x2fc, 0, ps5vk_float_bits(1.0f)},                                      /* PA_CL_GB_HORZ_CLIP_ADJ */
      {0x2fd, 0, ps5vk_float_bits(1.0f)},                                      /* PA_CL_GB_HORZ_DISC_ADJ */
      {0x090, 0, 0x80000000u | left | (top << 16)},                            /* PA_SC_GENERIC_SCISSOR_TL */
      {0x091, 0, (left + scissor->extent.width) | ((top + scissor->extent.height) << 16)}, /* PA_SC_GENERIC_SCISSOR_BR */
      {0x08e, 0, 0xfu},                                                        /* CB_TARGET_MASK */
   };
   memcpy(records, values, sizeof(values));
}

/* Records that the command buffer renders into the image at address: once per
 * image, however many renderings name it. The list is what a later sample is
 * ordered against (ps5vk_sampled_image) and what every submission step evicts
 * from the CPU's caches before it runs and after it completes
 * (ps5vk_queue_flush_targets), so an entry per rendering made both cost as many
 * times the image's size as the command buffer had render passes into it --
 * PCSX2 renders dozens of passes a frame into a handful of targets (pcsx2-vk).
 * False, with the command buffer's error recorded, when there is no memory for
 * a new entry. */
static bool
ps5vk_cmd_buffer_track_target(struct ps5vk_cmd_buffer *cmd_buffer,
                              const struct ps5vk_render_target *rendered)
{
   if (cmd_buffer->rendering_target_count < ARRAY_SIZE(cmd_buffer->rendering_targets))
      cmd_buffer->rendering_targets[cmd_buffer->rendering_target_count++] = rendered->address;
   /* pcsx2-vk (vk-285-120): through the targets' index. */
   struct ps5vk_render_target *const known =
      ps5vk_cmd_buffer_find_target(cmd_buffer, rendered->address);
   if (known != NULL) {
      known->unflushed = true;
      return true;
   }
   struct ps5vk_render_target *const target =
      util_dynarray_grow(&cmd_buffer->targets, struct ps5vk_render_target, 1);
   if (!target) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY,
                              "no memory to track a rendered target");
      return false;
   }
   *target = *rendered;
   target->unflushed = true;
   return true;
}

/* pcsx2-vk: the current rendering's images, marked unflushed again: a draw into
 * them after a split writes them in the new step (ps5vk_cmd_buffer_split). */
static void
ps5vk_cmd_buffer_mark_rendering(struct ps5vk_cmd_buffer *cmd_buffer)
{
   /* pcsx2-vk (vk-285-120): through the targets' index. An image is listed
    * once (ps5vk_cmd_buffer_track_target); only a query pool's counters can be
    * listed twice, and they are never a rendering's. */
   for (uint32_t at = 0; at < cmd_buffer->rendering_target_count; at++) {
      struct ps5vk_render_target *const target =
         ps5vk_cmd_buffer_find_target(cmd_buffer, cmd_buffer->rendering_targets[at]);
      if (target != NULL)
         target->unflushed = true;
   }
}

/* The scissor a draw programs: the dynamic state's, clamped to the smallest
 * bound attachment (cmd_buffer->target_extent). Vulkan produces no fragment
 * outside the framebuffer, but AGC leaves the screen, window and viewport
 * scissors at 16384x16384 (docs/HARDWARE_FINDINGS.md), so with an attachment
 * smaller than a draw's viewport or scissor -- a static full-display viewport
 * over a 640x448 target, say -- the generic scissor is the only thing between
 * the draw and the memory after the attachment's tiles. RADV bounds the same
 * thing with PA_SC_SCREEN_SCISSOR_BR, the smallest attachment's extent
 * (radv_cmd_buffer.c, screen_scissor); clamping the generic scissor instead
 * adds no register to the draw's table and leaves nothing a later draw into
 * another target would have to restore, because every draw records this one.
 * A rendering whose bound is the recorded 3840x2160 keeps its scissor exactly,
 * which is what every golden captured -- vk_meta's clears draw with a 4096x4096
 * scissor over it, and every probe draw lies inside it -- so no recorded stream
 * changes; clamping those too, and re-capturing, is a follow-up. */
static VkRect2D
ps5vk_draw_scissor(const struct ps5vk_cmd_buffer *cmd_buffer, const VkRect2D *scissor)
{
   const VkExtent2D bound = cmd_buffer->target_extent;
   if (bound.width == PS5VK_RECORDED_TARGET_WIDTH && bound.height == PS5VK_RECORDED_TARGET_HEIGHT)
      return *scissor;
   /* Vulkan keeps a scissor's offset non-negative and its end inside int32. */
   const uint64_t x = (uint64_t)MAX2(scissor->offset.x, 0);
   const uint64_t y = (uint64_t)MAX2(scissor->offset.y, 0);
   const uint32_t left = (uint32_t)MIN2(x, (uint64_t)bound.width);
   const uint32_t top = (uint32_t)MIN2(y, (uint64_t)bound.height);
   const uint32_t right = (uint32_t)MIN2(x + scissor->extent.width, (uint64_t)bound.width);
   const uint32_t bottom = (uint32_t)MIN2(y + scissor->extent.height, (uint64_t)bound.height);
   return (VkRect2D){{(int32_t)left, (int32_t)top}, {right - left, bottom - top}};
}

/* Keeps the state a meta operation replaces: vk_meta binds its own pipeline,
 * vertex buffers and descriptor sets and pushes its own constants and sets its
 * own viewport and scissor, and the application's have to survive the
 * operation (vk_meta_save in Mesa's vk_meta.c). */
static void
ps5vk_meta_save(struct ps5vk_cmd_buffer *cmd_buffer, struct ps5vk_meta_saved_state *saved)
{
   saved->pipeline = cmd_buffer->pipeline;
   saved->dynamic = cmd_buffer->vk.dynamic_graphics_state;
   memcpy(saved->vertex_buffers, cmd_buffer->vertex_buffers, sizeof(saved->vertex_buffers));
   memcpy(saved->descriptor_sets, cmd_buffer->descriptor_sets, sizeof(saved->descriptor_sets));
   memcpy(saved->descriptor_set_offsets, cmd_buffer->descriptor_set_offsets,
          sizeof(saved->descriptor_set_offsets));
   memcpy(saved->push_constants, cmd_buffer->push_constants, sizeof(saved->push_constants));
}

static void
ps5vk_meta_restore(struct ps5vk_cmd_buffer *cmd_buffer, const struct ps5vk_meta_saved_state *saved)
{
   cmd_buffer->pipeline = saved->pipeline;
   cmd_buffer->vk.dynamic_graphics_state = saved->dynamic;
   memcpy(cmd_buffer->vertex_buffers, saved->vertex_buffers, sizeof(cmd_buffer->vertex_buffers));
   memcpy(cmd_buffer->descriptor_sets, saved->descriptor_sets, sizeof(cmd_buffer->descriptor_sets));
   memcpy(cmd_buffer->descriptor_set_offsets, saved->descriptor_set_offsets,
          sizeof(cmd_buffer->descriptor_set_offsets));
   memcpy(cmd_buffer->push_constants, saved->push_constants, sizeof(cmd_buffer->push_constants));
}

/* Whether an attachment of this size, sample count and aspect is one this
 * driver renders into. 3840x2160 is, whatever the rest: it is the size every
 * earlier attachment had. A one-sample colour attachment may also be any size
 * from 1x1 up to the framebuffer size the device advertises
 * (VkPhysicalDeviceLimits.maxFramebufferWidth and maxFramebufferHeight, read
 * from the physical device that reports them, as the attachment count below
 * is, so the check cannot drift from what the device says): nothing in its
 * programming assumes 3840x2160 -- CB_COLORi_ATTRIB2's MIP0_WIDTH/MIP0_HEIGHT
 * take the attachment's own size minus one (ps5vk_target_registers), GFX10 has
 * no pitch register because the hardware pads a 64 KiB-swizzled surface's rows
 * to whole tiles itself, the storage is the image's own tile grid padded the
 * same way (ps5vk_image_storage), which the sampled-image descriptor and the
 * CPU copies already walk for any size (ps5vk_tiled_texel_offset), and the
 * draw's scissor is clamped to the attachment (ps5vk_draw_scissor). The
 * runner's v0-target-size case renders such targets on the console
 * (src/diagnostics.cpp). A one-sample D32_SFLOAT depth attachment -- depth_format
 * -- may be any such size too: DB_DEPTH_SIZE_XY takes the attachment's own size
 * the same way (ps5vk_depth_registers), its storage is its own 128x128 grid
 * (ps5vk_tiled_depth_offset), and the same case reads one back at another size.
 *
 * A one-sample D32_SFLOAT_S8_UINT is allowed at any such size as well, because
 * PCSX2's GSDeviceVK renders its scene into a D32S8 depth target at the internal
 * (upscaled) resolution, not a fixed one. Its depth plane is D32F's -- the same
 * DB_DEPTH_SIZE_XY and 128x128 grid v0-target-size proved -- and its stencil
 * plane is placed beside it from the surface's own tile count for any size
 * (ps5vk_image_stencil_plane's tile arithmetic; the plane and its DB_STENCIL
 * registers are vk_c5_stencil's, proved at the recorded size). The one thing no
 * run has yet read back is a stencil plane at *another* size, so this size for
 * D32S8 is the addrlib layout's reading, confirmed on the console only for the
 * depth plane (pcsx2-vk v0-depth-sample renders and samples one); the stencil
 * plane at another size is owed its own read, as de1730d's SW_MODE 24 was.
 *
 * Every other depth format, and a four-sample attachment of either kind, keeps
 * the one size until a probe of its own renders another: a D16 tile is not the
 * D32 one, and no run has read one back at another size yet. depth_format is
 * VK_FORMAT_UNDEFINED for a colour attachment. */
bool
ps5vk_attachment_size_supported(const struct ps5vk_device *device, VkExtent2D extent,
                                VkSampleCountFlagBits samples, VkFormat depth_format)
{
   if (extent.width == PS5VK_RECORDED_TARGET_WIDTH && extent.height == PS5VK_RECORDED_TARGET_HEIGHT)
      return true;
   if (samples != VK_SAMPLE_COUNT_1_BIT ||
       (depth_format != VK_FORMAT_UNDEFINED && depth_format != VK_FORMAT_D32_SFLOAT &&
        depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT))
      return false;
   const struct vk_properties *const properties = &device->vk.physical->properties;
   return extent.width >= 1u && extent.height >= 1u &&
          extent.width <= properties->maxFramebufferWidth &&
          extent.height <= properties->maxFramebufferHeight;
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdBeginRendering(VkCommandBuffer commandBuffer, const VkRenderingInfo *pRenderingInfo)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   const VkRenderingInfo *const info = pRenderingInfo;
   cmd_buffer->rendering = false;
   cmd_buffer->rendering_target_count = 0;
   if (vk_command_buffer_has_error(&cmd_buffer->vk))
      return;

   /* Mesa's render passes set LOCAL_READ_CONCURRENT_ACCESS_CONTROL, which
    * describes concurrent input-attachment access and changes nothing
    * without input attachments. */
   const VkRenderingFlags flags =
      info->flags & ~(VkRenderingFlags)VK_RENDERING_LOCAL_READ_CONCURRENT_ACCESS_CONTROL_BIT_KHR;
   if (flags != 0) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "rendering flags 0x%x are not supported yet", (unsigned)flags);
      return;
   }
   if (info->layerCount != 1 || info->viewMask != 0) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "rendering %u layers with view mask 0x%x is not supported yet",
                              info->layerCount, info->viewMask);
      return;
   }
   /* The depth attachment, when the rendering has one: one depth image of a size
    * ps5vk_attachment_size_supported allows, tiled like a colour attachment
    * (Phase C5, the M4 step 1 canary's layout). Its registers carry its own size
    * (depth_size), not the colour attachment's: Vulkan lets the two differ as
    * long as each covers the render area, and DB_DEPTH_SIZE_XY is what the depth
    * block walks its own tile grid by. bound is the smallest extent among the
    * bound attachments, colour and depth: no fragment may land past it
    * (ps5vk_draw_scissor). */
   VkExtent2D bound = {UINT32_MAX, UINT32_MAX};
   VkExtent2D depth_size = {0, 0};
   void *depth_address = NULL;
   /* A stencil-bearing depth attachment's stencil plane, or zero: the plane the
    * depth registers enable DB_STENCIL_INFO for (ps5vk_depth_registers). */
   uint64_t stencil_address = 0;
   const struct ps5vk_image *depth_attachment_image = NULL;
   VkFormat depth_format = VK_FORMAT_UNDEFINED;
   VkSampleCountFlagBits depth_samples = VK_SAMPLE_COUNT_1_BIT;
   if (info->pDepthAttachment && info->pDepthAttachment->imageView != VK_NULL_HANDLE) {
      const VkRenderingAttachmentInfo *const depth_attachment = info->pDepthAttachment;
      if (depth_attachment->resolveMode != VK_RESOLVE_MODE_NONE) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "resolving a depth attachment is not supported yet");
         return;
      }
      VK_FROM_HANDLE(vk_image_view, depth_view, depth_attachment->imageView);
      struct ps5vk_image *const depth_image =
         container_of(depth_view->image, struct ps5vk_image, vk);
      const VkExtent2D depth_extent = {depth_image->vk.extent.width,
                                       depth_image->vk.extent.height};
      /* A four-sample depth attachment is C8's depth half: DB_Z_INFO's
       * NUM_SAMPLES carries the count and the storage gains the sample planes
       * the map below places (docs/HARDWARE_FINDINGS.md). */
      if ((depth_view->format != VK_FORMAT_D32_SFLOAT &&
           depth_view->format != VK_FORMAT_D16_UNORM &&
           depth_view->format != VK_FORMAT_D24_UNORM_S8_UINT &&
           depth_view->format != VK_FORMAT_D32_SFLOAT_S8_UINT) ||
          depth_view->view_type != VK_IMAGE_VIEW_TYPE_2D ||
          depth_image->vk.mip_levels != 1 || depth_image->vk.array_layers != 1 ||
          (depth_image->vk.samples != VK_SAMPLE_COUNT_1_BIT &&
           depth_image->vk.samples != VK_SAMPLE_COUNT_4_BIT) ||
          depth_image->storage != PS5VK_IMAGE_STORAGE_TILES ||
          !ps5vk_attachment_size_supported(device, depth_extent, depth_image->vk.samples,
                                           depth_view->format) ||
          /* A stencil-bearing attachment must have the plane the image placed
           * for it: a format that has one and a shape that did not derive one is
           * a refusal, not a draw into whatever follows the depth surface. */
          (vk_format_has_stencil(depth_view->format) &&
           (depth_image->stencil_offset == 0 || depth_image->vk.samples != VK_SAMPLE_COUNT_1_BIT))) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "depth attachments other than a single-level 3840x2160 "
                                 "D32_SFLOAT, D16_UNORM, D24_UNORM_S8_UINT or "
                                 "D32_SFLOAT_S8_UINT image, one or four samples, or a "
                                 "one-sample D32_SFLOAT or D32_SFLOAT_S8_UINT one of at most "
                                 "%ux%u, are not supported yet (this one is %ux%u)",
                                 device->vk.physical->properties.maxFramebufferWidth,
                                 device->vk.physical->properties.maxFramebufferHeight,
                                 depth_extent.width, depth_extent.height);
         return;
      }
      depth_samples = depth_image->vk.samples;
      assert(depth_image->address != 0);
      depth_address = (void *)(uintptr_t)depth_image->address;
      stencil_address = depth_image->address + depth_image->stencil_offset;
      depth_attachment_image = depth_image;
      depth_format = depth_view->format;
      depth_size = depth_extent;
      bound = depth_extent;
   }
   /* The stencil attachment of a combined depth/stencil rendering: the same
    * image the depth attachment names, which is what Vulkan asks of an image
    * whose format carries both aspects. Any other stencil image is a refusal by
    * name -- a separate stencil-only image would need a second plane layout and
    * a second attachment binding, which nothing has measured. */
   if (info->pStencilAttachment != NULL &&
       info->pStencilAttachment->imageView != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(vk_image_view, stencil_view, info->pStencilAttachment->imageView);
      struct ps5vk_image *const stencil_image =
         container_of(stencil_view->image, struct ps5vk_image, vk);
      if (depth_attachment_image == NULL || stencil_image != depth_attachment_image ||
          stencil_view->view_type != VK_IMAGE_VIEW_TYPE_2D ||
          info->pStencilAttachment->resolveMode != VK_RESOLVE_MODE_NONE) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "a stencil attachment other than the depth attachment's own "
                                 "combined image is not supported yet");
         return;
      }
   }
   /* The attachments this device binds are the ones it advertises. The number is
    * read from the physical device that reports it rather than from the constant
    * that sizes the tables, so the refusal cannot drift from what the device
    * says (VkPhysicalDeviceLimits.maxColorAttachments). */
   const uint32_t advertised_targets = device->vk.physical->properties.maxColorAttachments;
   /* The per-attachment rows are programmed (ps5vk_target_offsets, the loop
    * below), but a rendering into more than one colour attachment does not land
    * its writes past the first yet: the console probe v0-mrt reads attachment 0's
    * value and zero in the others, with the clear colour unreached too, so the
    * registers -- not the export -- are where the second attachment stops. Two
    * hypotheses were tested and refuted on the way (the colour-export word, and
    * AGC's per-target defaults for the fields the driver does not compute); the
    * evidence and the next shape are in docs/M5_PHASE_C.md, step 1b. Until the
    * writes land, a rendering that asks for several attachments is refused by
    * name rather than drawn wrong: a picture with one attachment's data in all of
    * them is exactly the failure a probe must not accept silently. */
   if (info->colorAttachmentCount > 1) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "a rendering into %u colour attachments: the per-attachment "
                              "registers are programmed but writes past the first do not land "
                              "yet, and this driver refuses them rather than draw a wrong "
                              "picture (the probe is v0-mrt; docs/M5_PHASE_C.md, R7 step 1b)",
                              info->colorAttachmentCount);
      return;
   }
   if (info->colorAttachmentCount > advertised_targets) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "a rendering into %u colour attachments, more than the %u this "
                              "device advertises (VkPhysicalDeviceLimits.maxColorAttachments; "
                              "PS5VK_MAX_COLOR_TARGETS, ps5vk_private.h)",
                              info->colorAttachmentCount, advertised_targets);
      return;
   }
   /* A rendering may have no colour attachment at all when it has a depth one:
    * vk_meta's depth clear is exactly that pass (Phase C5). It keeps AGC's
    * default colour registers, which nothing writes through. */
   const bool has_colour = info->colorAttachmentCount > 0 &&
                           info->pColorAttachments[0].imageView != VK_NULL_HANDLE;
   if (!has_colour && depth_address == NULL) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "a rendering needs a colour or a depth attachment");
      return;
   }
   /* Every colour attachment the rendering declares, in attachment order: each
    * one's own image, format, address and size, its own row of target registers,
    * and its own entry in the target list the submission flushes. The sample
    * count is the one attachment 0's image has -- the render pass's sample count
    * is the pipeline's -- and an attachment that disagrees is refused by name
    * rather than programmed into another's registers. The size is each image's
    * own: Vulkan only asks every attachment to cover the render area, and
    * CB_COLORi_ATTRIB2 is what the colour block walks that target's tile grid
    * by. Each one narrows the rendering's bound. */
   const uint32_t colour_count = has_colour ? info->colorAttachmentCount : 0u;
   VkSampleCountFlagBits target_samples = VK_SAMPLE_COUNT_1_BIT;
   if (colour_count == 0) {
      /* Nothing writes colour, but every draw's table still programs a target:
       * AGC's own defaults, which the M2-M4 frames ran with. */
      if (!ps5vk_default_target_registers(cmd_buffer->target_registers[0], 0)) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "AGC's context defaults lack a colour target register");
         return;
      }
      cmd_buffer->colour_attachment_count = 1;
      cmd_buffer->multisample_count = 0;
   }
   for (uint32_t at = 0; at < colour_count; at++) {
      const VkRenderingAttachmentInfo *const attachment = &info->pColorAttachments[at];
      VK_FROM_HANDLE(vk_image_view, view, attachment->imageView);
      struct ps5vk_image *const image =
         view != NULL ? container_of(view->image, struct ps5vk_image, vk) : NULL;
      const struct ps5vk_colour_format *const format =
         view != NULL ? ps5vk_find_colour_format(view->format) : NULL;
      if (view == NULL || image == NULL || format == NULL ||
          view->view_type != VK_IMAGE_VIEW_TYPE_2D || image->vk.mip_levels != 1 ||
          image->vk.array_layers != 1 ||
          (image->vk.samples != VK_SAMPLE_COUNT_1_BIT &&
           image->vk.samples != VK_SAMPLE_COUNT_4_BIT) ||
          image->storage != PS5VK_IMAGE_STORAGE_TILES ||
          !ps5vk_attachment_size_supported(
             device, (VkExtent2D){image->vk.extent.width, image->vk.extent.height},
             image->vk.samples, VK_FORMAT_UNDEFINED)) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "colour attachment %u is not a one-mip one-layer tiled 2D view "
                                 "this driver has a colour format word for, 3840x2160 or, with "
                                 "one sample, at most %ux%u (this one is %ux%u)",
                                 at, device->vk.physical->properties.maxFramebufferWidth,
                                 device->vk.physical->properties.maxFramebufferHeight,
                                 image != NULL ? image->vk.extent.width : 0u,
                                 image != NULL ? image->vk.extent.height : 0u);
         return;
      }
      const VkExtent2D attachment_size = {image->vk.extent.width, image->vk.extent.height};
      bound.width = MIN2(bound.width, attachment_size.width);
      bound.height = MIN2(bound.height, attachment_size.height);
      if (at == 0) {
         target_samples = image->vk.samples;
         ps5vk_multisample_registers(image->vk.samples, &cmd_buffer->multisample_count,
                                     cmd_buffer->multisample_registers);
      } else if (image->vk.samples != target_samples) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "colour attachment %u has %u samples where attachment 0 has "
                                 "%u; a rendering's attachments share one sample count",
                                 at, (unsigned)image->vk.samples, (unsigned)target_samples);
         return;
      }
      /* Valid usage: the attachment's image is bound; swapchain images are bound
       * from their creation. */
      assert(image->address != 0);
      if (!ps5vk_target_registers(image->address, attachment_size, format, image->vk.samples,
                                  cmd_buffer->target_registers[at], at)) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "AGC's context defaults lack a colour target register");
         return;
      }
      const struct ps5vk_render_target colour_target = {
         .address = (void *)(uintptr_t)image->address,
         .bytes = (size_t)image->size,
         .video = image->video,
         .buffer_index = image->buffer_index,
      };
      if (!ps5vk_cmd_buffer_track_target(cmd_buffer, &colour_target))
         return;
      /* pcsx2-vk: with the late display wait (ps5vk_private.h,
       * late_display_wait), the wait for a swapchain buffer goes here, in
       * front of the rendering's first word, instead of at the submission's
       * start. */
      if (image->video >= 0 && device->late_display_wait &&
          !ps5vk_cmd_buffer_display_wait(cmd_buffer, image->video, image->buffer_index))
         return;
   }
   if (colour_count != 0) {
      cmd_buffer->colour_attachment_count = colour_count;
      /* What the debug API reports to the probe's host half (ps5vk_debug.h):
       * each attachment's CB_COLORi_BASE word, which is what says the rows were
       * filled from the attachments rather than from one of them. */
      device->target_attachment_count = colour_count;
      for (uint32_t at = 0; at < colour_count; at++) {
         device->target_base_offsets[at] = cmd_buffer->target_registers[at][0].offset;
         device->target_base_values[at] = cmd_buffer->target_registers[at][0].value;
      }
   }
   /* pcsx2-vk: the depth attachment joins the rendered targets, so a later draw
    * that samples it -- PCSX2 reads its depth buffer back as a texture -- is
    * ordered behind this rendering (ps5vk_sampled_image, ps5vk_cmd_buffer_split)
    * and the queue evicts its CPU cache lines as it does a colour target's. */
   if (depth_attachment_image != NULL) {
      const struct ps5vk_render_target depth_target = {
         .address = depth_address,
         .bytes = (size_t)depth_attachment_image->size,
         .video = -1,
         .depth = true,
      };
      if (!ps5vk_cmd_buffer_track_target(cmd_buffer, &depth_target))
         return;
   }
   cmd_buffer->depth_bound = depth_address != NULL;
   cmd_buffer->depth_format = cmd_buffer->depth_bound ? depth_format : VK_FORMAT_UNDEFINED;
   cmd_buffer->stencil_bound = cmd_buffer->depth_bound &&
                               vk_format_has_stencil(depth_format) && stencil_address != 0;
   if (cmd_buffer->depth_bound)
      ps5vk_depth_registers((uint64_t)(uintptr_t)depth_address, stencil_address, depth_size,
                            depth_samples, depth_format, cmd_buffer->depth_registers);
   cmd_buffer->target_extent = bound;
   cmd_buffer->rendering = true;

   /* The attachment descriptions a later vkCmdClearAttachments clears, and the
    * depth format vk_meta's clear draws into. */
   cmd_buffer->render = (struct vk_meta_rendering_info){
      .view_mask = info->viewMask,
      .samples = 1,
      .color_attachment_count = info->colorAttachmentCount,
      .depth_attachment_format = depth_format,
   };
   for (uint32_t i = 0; i < info->colorAttachmentCount; i++) {
      const VkRenderingAttachmentInfo *const color = &info->pColorAttachments[i];
      if (color->imageView == VK_NULL_HANDLE)
         continue;
      VK_FROM_HANDLE(vk_image_view, color_view, color->imageView);
      cmd_buffer->render.color_attachment_formats[i] = color_view->format;
      cmd_buffer->render.color_attachment_write_masks[i] =
         VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
         VK_COLOR_COMPONENT_A_BIT;
   }

   /* A clear is a vk_meta draw of this rendering's attachment, recorded like
    * any other draw but with vk_meta's pipeline, vertex buffer and push
    * constants. The application's state around it is its own. */
   const VkRenderingAttachmentInfo *const first_colour =
      has_colour ? &info->pColorAttachments[0] : NULL;
   if ((first_colour != NULL && first_colour->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) ||
       (info->pDepthAttachment != NULL &&
        info->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)) {
      struct ps5vk_meta_saved_state saved;
      ps5vk_meta_save(cmd_buffer, &saved);
      /* WORKAROUND(R3): Mesa's vk_meta_clear unwraps a stencil attachment's
       * clear value with `.depthStencil.depth` where the value it wants is the
       * `.stencil` member (src/vulkan/runtime/vk_meta_clear.c, the
       * clear_att[clear_count].clearValue.depthStencil.stencil assignment), so
       * a render pass that clears a combined depth-stencil attachment with
       * depth 1.0 and stencil 0 leaves the stencil plane holding the depth
       * clear's own byte. Measured on the console: with depth 1.0 no byte of
       * the plane's first tile is 0, and with depth 0.5 every byte is
       * (PS5_VULKAN_REQUESTS.md R3, Klog_Logs/r3-stencil-clear-before.log). The
       * copy below carries the stencil's own value in the member vk_meta reads;
       * the depth attachment's copy is untouched, so the depth clear still
       * takes the depth. Retire this when that line takes `.stencil`. */
      const VkRenderingAttachmentInfo *corrected_stencil = NULL;
      VkRenderingAttachmentInfo stencil;
      VkRenderingInfo corrected;
      if (info->pStencilAttachment != NULL) {
         stencil = *info->pStencilAttachment;
         stencil.clearValue.depthStencil.depth = stencil.clearValue.depthStencil.stencil;
         corrected = *info;
         corrected.pStencilAttachment = &stencil;
         corrected_stencil = &stencil;
      }
      vk_meta_clear_rendering(&device->meta, &cmd_buffer->vk,
                              corrected_stencil != NULL ? &corrected : info);
      ps5vk_meta_restore(cmd_buffer, &saved);
   }
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdEndRendering(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   /* Depth/stencil state belongs to this rendering's attachment. Colour-only
    * draws omit its register block, so explicitly disable it before leaving a
    * depth rendering, including at command-buffer/submission boundaries. */
   if (cmd_buffer->depth_bound && !vk_command_buffer_has_error(&cmd_buffer->vk)) {
      struct ps5vk_agc_register *const reset =
         ps5vk_cmd_buffer_table(cmd_buffer, sizeof(*reset), 8);
      if (reset != NULL) {
         *reset = (struct ps5vk_agc_register){.offset = PS5VK_DEPTH_CONTROL_REGISTER, .value = 0};
         ps5vk_cmd_buffer_flush_table(cmd_buffer, reset, sizeof(*reset));
         uint32_t words[8];
         struct ps5vk_agc_command_buffer command = {
            .bottom = words, .top = words + 8, .up = words, .down = words + 8,
            .callback = (uintptr_t)ps5vk_agc_out_of_space,
         };
         if (!sceAgcDcbSetCxRegistersIndirect(&command, reset, 1)) {
            ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                    "the AGC helper did not encode the depth-state reset");
         } else {
            const uint32_t count = (uint32_t)(command.up - command.bottom);
            uint32_t *const recorded = util_dynarray_grow(&cmd_buffer->words, uint32_t, count);
            if (recorded != NULL)
               memcpy(recorded, words, count * sizeof(*words));
            else
               ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY,
                                       "no memory for the depth-state reset");
         }
      }
      /* pcsx2-vk: with full state (ps5vk_private.h) a depth rendering ends the
       * submission step it is in: the queue submits it, flushes the colour
       * block and waits for it, so the next rendering -- a colour-only pass
       * after a frame's depth-tested, depth-exporting draws, say -- starts on
       * a GPU with no depth work in flight. Both console hangs of pcsx2-vk's
       * HW renderer (vk-285-14/15) were a colour-only clear recorded right
       * behind thousands of such draws in one step; the frames before them
       * ran the same clear in a fresh step. */
      struct ps5vk_device *const device =
         container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
      if (device->full_state && !vk_command_buffer_has_error(&cmd_buffer->vk)) {
         /* pcsx2-vk (vk-285-56): the same drain inside the step, with the
          * in-stream colour barrier (ps5vk_private.h, depth_gpu_wait); 0 --
          * the barrier off, or a split already standing here -- splits. */
         const uint32_t value =
            device->depth_gpu_wait ? ps5vk_cmd_buffer_gpu_barrier(cmd_buffer) : 0;
         uint32_t *const words =
            value != 0 ? util_dynarray_grow(&cmd_buffer->words, uint32_t, PS5VK_GPU_BARRIER_WORDS)
                       : NULL;
         if (words != NULL) {
            ps5vk_encode_gpu_barrier(words, (uint64_t)(uintptr_t)device->gpu_fence.address, value,
                                     device->barrier_poll, device->barrier_me);
            device->depth_barriers++;
            /* pcsx2-vk (vk-285-61): a traced recording's timestamp behind it. */
            if (cmd_buffer->trace_started &&
                PS5VK_TRACE_FIRST_BARRIER + cmd_buffer->trace_barriers < PS5VK_TRACE_SLOTS) {
               uint32_t *const stamp =
                  util_dynarray_grow(&cmd_buffer->words, uint32_t, PS5VK_TRACE_WORDS);
               if (stamp != NULL)
                  ps5vk_encode_trace_timestamp(stamp, device->gpu_fence.address,
                                               PS5VK_TRACE_FIRST_BARRIER +
                                                  cmd_buffer->trace_barriers++);
            }
         } else {
            (void)ps5vk_cmd_buffer_split(cmd_buffer, false, PS5VK_SPLIT_DEPTH_END);
         }
      }
   }
   cmd_buffer->depth_bound = false;
   cmd_buffer->stencil_bound = false;
   cmd_buffer->rendering = false;
   cmd_buffer->rendering_target_count = 0;
}

/* Image layouts carry no state, and the colour-buffer barrier ends every
 * submission (ps5vk_queue.c), so barriers record nothing. */
VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdPipelineBarrier2(VkCommandBuffer commandBuffer, const VkDependencyInfo *pDependencyInfo)
{
   (void)commandBuffer;
   (void)pDependencyInfo;
}

/* pcsx2-vk (vk-285-86): the pipeline's dynamic state into the command buffer, for exactly the groups
 * ps5vk_pipeline_dynamic_state can set, with vk_dynamic_graphics_state_copy's semantics (a group set in
 * the source is copied member by member, and marked set, and dirty when it changed).
 * vk_dynamic_graphics_state_copy tests every group Mesa has, which was ~2.7% of PCSX2's GS thread in
 * Shadow of the Colossus (~1,300 binds a frame). A source with any other group set takes the generic
 * copy, and PS5VK_FULL_STATE_COPY=1 always does. Needs proper testing. */
#define PS5VK_SET_DYN_VALUE(dst, STATE, member, value)                    \
   do {                                                                   \
      if (!BITSET_TEST((dst)->set, MESA_VK_DYNAMIC_##STATE) ||            \
          (dst)->member != (value)) {                                     \
         (dst)->member = (value);                                         \
         BITSET_SET((dst)->set, MESA_VK_DYNAMIC_##STATE);                 \
         BITSET_SET((dst)->dirty, MESA_VK_DYNAMIC_##STATE);               \
      }                                                                   \
   } while (0)
#define PS5VK_SET_DYN_ARRAY(dst, STATE, member, count, from)                            \
   do {                                                                                 \
      const size_t bytes_ = sizeof(*(dst)->member) * (count);                           \
      if (!BITSET_TEST((dst)->set, MESA_VK_DYNAMIC_##STATE) ||                          \
          memcmp((dst)->member, (from), bytes_) != 0) {                                 \
         memcpy((dst)->member, (from), bytes_);                                         \
         BITSET_SET((dst)->set, MESA_VK_DYNAMIC_##STATE);                               \
         BITSET_SET((dst)->dirty, MESA_VK_DYNAMIC_##STATE);                             \
      }                                                                                 \
   } while (0)
#define PS5VK_COPY_IF_SET(STATE, member)                                  \
   do {                                                                   \
      if (BITSET_TEST(src->set, MESA_VK_DYNAMIC_##STATE))                 \
         PS5VK_SET_DYN_VALUE(dst, STATE, member, src->member);            \
   } while (0)

static void
ps5vk_bind_dynamic_state(struct vk_dynamic_graphics_state *dst,
                         const struct vk_dynamic_graphics_state *src, bool full_copy)
{
   static const enum mesa_vk_dynamic_graphics_state handled[] = {
      MESA_VK_DYNAMIC_VP_VIEWPORT_COUNT,       MESA_VK_DYNAMIC_VP_VIEWPORTS,
      MESA_VK_DYNAMIC_VP_SCISSOR_COUNT,        MESA_VK_DYNAMIC_VP_SCISSORS,
      MESA_VK_DYNAMIC_CB_BLEND_CONSTANTS,      MESA_VK_DYNAMIC_RS_DEPTH_BIAS_ENABLE,
      MESA_VK_DYNAMIC_RS_DEPTH_BIAS_FACTORS,   MESA_VK_DYNAMIC_DS_DEPTH_TEST_ENABLE,
      MESA_VK_DYNAMIC_DS_DEPTH_WRITE_ENABLE,   MESA_VK_DYNAMIC_DS_DEPTH_COMPARE_OP,
      MESA_VK_DYNAMIC_DS_STENCIL_TEST_ENABLE,  MESA_VK_DYNAMIC_DS_STENCIL_OP,
      MESA_VK_DYNAMIC_DS_STENCIL_COMPARE_MASK, MESA_VK_DYNAMIC_DS_STENCIL_WRITE_MASK,
      MESA_VK_DYNAMIC_DS_STENCIL_REFERENCE,
   };
   bool other = full_copy;
   if (!other) {
      BITSET_DECLARE(rest, MESA_VK_DYNAMIC_GRAPHICS_STATE_ENUM_MAX);
      memcpy(rest, src->set, sizeof(rest));
      for (unsigned i = 0; i < ARRAY_SIZE(handled); i++)
         BITSET_CLEAR(rest, handled[i]);
      other = !BITSET_IS_EMPTY(rest);
   }
   if (other) {
      vk_dynamic_graphics_state_copy(dst, src);
      return;
   }
   PS5VK_COPY_IF_SET(VP_VIEWPORT_COUNT, vp.viewport_count);
   if (BITSET_TEST(src->set, MESA_VK_DYNAMIC_VP_VIEWPORTS))
      PS5VK_SET_DYN_ARRAY(dst, VP_VIEWPORTS, vp.viewports, src->vp.viewport_count, src->vp.viewports);
   PS5VK_COPY_IF_SET(VP_SCISSOR_COUNT, vp.scissor_count);
   if (BITSET_TEST(src->set, MESA_VK_DYNAMIC_VP_SCISSORS))
      PS5VK_SET_DYN_ARRAY(dst, VP_SCISSORS, vp.scissors, src->vp.scissor_count, src->vp.scissors);
   PS5VK_COPY_IF_SET(RS_DEPTH_BIAS_ENABLE, rs.depth_bias.enable);
   PS5VK_COPY_IF_SET(RS_DEPTH_BIAS_FACTORS, rs.depth_bias.constant_factor);
   PS5VK_COPY_IF_SET(RS_DEPTH_BIAS_FACTORS, rs.depth_bias.clamp);
   PS5VK_COPY_IF_SET(RS_DEPTH_BIAS_FACTORS, rs.depth_bias.slope_factor);
   PS5VK_COPY_IF_SET(RS_DEPTH_BIAS_FACTORS, rs.depth_bias.representation);
   PS5VK_COPY_IF_SET(RS_DEPTH_BIAS_FACTORS, rs.depth_bias.exact);
   PS5VK_COPY_IF_SET(DS_DEPTH_TEST_ENABLE, ds.depth.test_enable);
   PS5VK_COPY_IF_SET(DS_DEPTH_WRITE_ENABLE, ds.depth.write_enable);
   PS5VK_COPY_IF_SET(DS_DEPTH_COMPARE_OP, ds.depth.compare_op);
   PS5VK_COPY_IF_SET(DS_STENCIL_TEST_ENABLE, ds.stencil.test_enable);
   if (BITSET_TEST(src->set, MESA_VK_DYNAMIC_DS_STENCIL_OP)) {
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_OP, ds.stencil.front.op.fail, src->ds.stencil.front.op.fail);
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_OP, ds.stencil.front.op.pass, src->ds.stencil.front.op.pass);
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_OP, ds.stencil.front.op.depth_fail, src->ds.stencil.front.op.depth_fail);
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_OP, ds.stencil.front.op.compare, src->ds.stencil.front.op.compare);
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_OP, ds.stencil.back.op.fail, src->ds.stencil.back.op.fail);
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_OP, ds.stencil.back.op.pass, src->ds.stencil.back.op.pass);
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_OP, ds.stencil.back.op.depth_fail, src->ds.stencil.back.op.depth_fail);
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_OP, ds.stencil.back.op.compare, src->ds.stencil.back.op.compare);
   }
   if (BITSET_TEST(src->set, MESA_VK_DYNAMIC_DS_STENCIL_COMPARE_MASK)) {
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_COMPARE_MASK, ds.stencil.front.compare_mask, src->ds.stencil.front.compare_mask);
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_COMPARE_MASK, ds.stencil.back.compare_mask, src->ds.stencil.back.compare_mask);
   }
   if (BITSET_TEST(src->set, MESA_VK_DYNAMIC_DS_STENCIL_WRITE_MASK)) {
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_WRITE_MASK, ds.stencil.front.write_mask, src->ds.stencil.front.write_mask);
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_WRITE_MASK, ds.stencil.back.write_mask, src->ds.stencil.back.write_mask);
   }
   if (BITSET_TEST(src->set, MESA_VK_DYNAMIC_DS_STENCIL_REFERENCE)) {
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_REFERENCE, ds.stencil.front.reference, src->ds.stencil.front.reference);
      PS5VK_SET_DYN_VALUE(dst, DS_STENCIL_REFERENCE, ds.stencil.back.reference, src->ds.stencil.back.reference);
   }
   if (BITSET_TEST(src->set, MESA_VK_DYNAMIC_CB_BLEND_CONSTANTS))
      PS5VK_SET_DYN_ARRAY(dst, CB_BLEND_CONSTANTS, cb.blend_constants, 4, src->cb.blend_constants);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdBindPipeline(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint,
                      VkPipeline _pipeline)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   VK_FROM_HANDLE(ps5vk_pipeline, pipeline, _pipeline);
   /* A compute pipeline has no graphics state to bind: vkCmdDispatch reads it
    * from the command buffer (Phase D2, ps5vk_compute.c). */
   if (pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE) {
      cmd_buffer->compute_pipeline = pipeline;
      return;
   }
   assert(pipelineBindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS);
   cmd_buffer->pipeline = pipeline;
   /* The viewport and scissor the pipeline declares statically; what it
    * declares dynamic stays as vkCmdSetViewport and vkCmdSetScissor left it. */
   struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   ps5vk_bind_dynamic_state(&cmd_buffer->vk.dynamic_graphics_state, &pipeline->dynamic,
                            device->full_state_copy);
}

/* An indexed draw's arguments, or NULL for a non-indexed one. */
struct ps5vk_indexed_draw {
   uint32_t index_count;
   uint32_t first_index;
   int32_t vertex_offset;
};

/* What the 48 bytes of a combined image-sampler descriptor need from the image
 * its view names: the address, the extent and whether the storage is the tiled
 * kind of an attachment, plus the sampler's word. */
/* pcsx2-vk: a view's component mapping composed into DST_SEL (word 3, three bits
 * a component from bit 0: SQ_SEL_0 is 0, SQ_SEL_1 is 1, the fetched X to W are 4
 * to 7). The format's own selectors already carry Vulkan's fill-in rule for the
 * channels it lacks (R8's are X, 0, 0, 1), so each component the mapping names
 * takes that selector, and ZERO and ONE take the constants -- RADV's composition
 * of a view swizzle with the format's (radv_compose_swizzle). The identity
 * mapping returns the format's selectors unchanged, which is every descriptor
 * this driver built before. */
static uint32_t
ps5vk_compose_dst_sel(uint32_t format_sel, const VkComponentMapping *mapping)
{
   const VkComponentSwizzle components[4] = {mapping->r, mapping->g, mapping->b, mapping->a};
   uint32_t composed = 0;
   for (unsigned component = 0; component < 4; component++) {
      uint32_t select;
      switch (components[component]) {
      case VK_COMPONENT_SWIZZLE_ZERO:
         select = 0; /* SQ_SEL_0 */
         break;
      case VK_COMPONENT_SWIZZLE_ONE:
         select = 1; /* SQ_SEL_1 */
         break;
      case VK_COMPONENT_SWIZZLE_R:
         select = format_sel & 7u;
         break;
      case VK_COMPONENT_SWIZZLE_G:
         select = (format_sel >> 3) & 7u;
         break;
      case VK_COMPONENT_SWIZZLE_B:
         select = (format_sel >> 6) & 7u;
         break;
      case VK_COMPONENT_SWIZZLE_A:
         select = (format_sel >> 9) & 7u;
         break;
      default:
         /* IDENTITY, which the runtime has already resolved for a view. */
         select = (format_sel >> (3 * component)) & 7u;
         break;
      }
      composed |= select << (3 * component);
   }
   return composed;
}

struct ps5vk_sampled_image {
   uint64_t address;
   VkExtent2D extent;
   /* The image's IMG_DATA_FORMAT, which the descriptor's FORMAT field carries
    * (V0-formats: one per format, ps5vk_image.c's table). */
   uint32_t format_word;
   uint32_t pitch_texels;
   /* A tiled image with a depth aspect: its descriptor names the depth
    * surface's Z_X swizzle rather than the colour one (PS5VK_TEXTURE_DEPTH_SWIZZLE). */
   bool depth;
   /* The format's DST_SEL channel selectors, which word 3's low twelve bits
    * carry: they are what fills a format's missing channels with zero and one
    * the way Vulkan's fetch rule says, since the hardware aliases them
    * (ps5vk_private.h, PS5VK_FORMAT_SWIZZLE_R001). */
   uint32_t dst_sel;
   uint32_t sampler_word;
   /* Word 8 of the combined image-sampler descriptor: the sampler's three
    * address modes (R2, ps5vk_image.c). */
   uint32_t address_word;
   /* Word 11: the sampler's border colour (R57, ps5vk_image.c). */
   uint32_t border_word;
   /* The levels the view names (Phase C7): the first and the last, which the
    * descriptor carries so the hardware reads a mip chain. A single-level view
    * is 0 and 0, the words every earlier descriptor held. */
   uint32_t base_mip_level;
   uint32_t last_mip_level;
   /* The image's own last level, which word 5's MAX_MIP field carries: it is
    * the length of the chain the hardware walks, and ps5-opengl writes the
    * image's last level there rather than the view's (Phase C7). A single-level
    * image leaves MAX_MIP zero, which is every descriptor before C7. */
   uint32_t image_last_mip_level;
   /* The view's layers (D1): base_layer is word 4's BASE_ARRAY field and
    * layer_count - 1 its DEPTH field, and the kind the view asks for is word
    * 3's TYPE -- a 2D array (13) or a cube (11) rather than the 2D (9) every
    * earlier descriptor wrote. All three are the register database's own field
    * positions (docs/HARDWARE_FINDINGS.md); a single-layer view leaves them at
    * zero and its descriptor is the one before this step, word for word. */
   uint32_t base_layer;
   uint32_t layer_count;
   bool array;
   bool cube;
   /* Word 9: the sampler's LOD range, which only a multi-level view writes;
    * the single-level path keeps the canary's own word. */
   uint32_t lod_word;
   bool tiled;
   /* Whether the image is one this command buffer rendered into, and so needs
    * the colour barrier in the words before the draw that samples it (the
    * recorded packet is ps5vk_queue.c's, M4's render-to-texture barrier) --
    * PS5VK_RENDERED_COLOUR -- or, for a depth attachment, the depth flush in
    * front of the split (PS5VK_RENDERED_DEPTH, pcsx2-vk). */
   uint32_t rendered;
};

/* pcsx2-vk: the sample-split notes (ps5vk_private.h), and the first two dozen
 * in full on stderr, when the queue profile is on. */
static void
ps5vk_note_sample_split(struct ps5vk_cmd_buffer *cmd_buffer, const struct ps5vk_image *image,
                        const struct ps5vk_render_target *target, uint32_t set, uint32_t binding,
                        uint32_t type)
{
   struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   if (!device->queue.profile.enabled)
      return;
   bool current = false;
   for (uint32_t at = 0; at < cmd_buffer->rendering_target_count; at++) {
      if ((uint64_t)(uintptr_t)cmd_buffer->rendering_targets[at] == image->address)
         current = true;
   }
   /* The pixel stage's code address names the pipeline (its stage mapping). */
   const struct ps5vk_pipeline *const pipeline = cmd_buffer->pipeline;
   const uint32_t pixel_code =
      pipeline != NULL && pipeline->shaders.stage.address != NULL
         ? (uint32_t)((uint64_t)(uintptr_t)pipeline->shaders.stage.address >> 12)
         : 0u;
   uint32_t *const logged = current ? &device->sample_split_current_logged : &device->sample_split_logged;
   if (*logged < 12) {
      (*logged)++;
      fprintf(stderr,
              "[ps5vk] sample split: set %u binding %u type %u image 0x%" PRIx64 " %ux%u fmt %u %" PRIu64
              " B (storage %u) matches target 0x%" PRIx64 " %zu B%s%s; rendering %u target(s); "
              "pipeline stage 0x%x000\n",
              set, binding, type, image->address, image->vk.extent.width, image->vk.extent.height,
              (unsigned)image->vk.format, (uint64_t)image->size, (unsigned)image->storage,
              (uint64_t)(uintptr_t)target->address, target->bytes, target->depth ? " (depth)" : "",
              current ? ", an attachment of this rendering" : "", cmd_buffer->rendering_target_count,
              pixel_code);
   }
   for (uint32_t n = 0; n < device->sample_split_note_count; n++) {
      struct ps5vk_sample_split_note *const note = &device->sample_split_notes[n];
      if (note->width == image->vk.extent.width && note->height == image->vk.extent.height &&
          note->format == (uint32_t)image->vk.format && note->image_bytes == image->size &&
          note->target_bytes == target->bytes && note->current == current && note->set == set &&
          note->binding == binding && note->type == type) {
         note->count++;
         return;
      }
   }
   if (device->sample_split_note_count < ARRAY_SIZE(device->sample_split_notes)) {
      device->sample_split_notes[device->sample_split_note_count++] = (struct ps5vk_sample_split_note){
         .width = image->vk.extent.width,
         .height = image->vk.extent.height,
         .format = (uint32_t)image->vk.format,
         .count = 1,
         .image_bytes = image->size,
         .target_bytes = target->bytes,
         .current = current,
         .set = set,
         .binding = binding,
         .type = type,
         .pixel_code = pixel_code,
      };
   }
}

/* The image and sampler a combined image sampler binding samples, or false
 * with the recording refused by name: the 2D views of the formats
 * ps5vk_image.c's table carries a descriptor format word and swizzle for, from
 * the M3 texture canary's R8G8B8A8_UNORM on (docs/M5_REFERENCE.md, C4 and
 * V0-formats). */
static bool
ps5vk_sampled_image(struct ps5vk_cmd_buffer *cmd_buffer, uint32_t set, uint32_t binding,
                    const struct ps5vk_descriptor_buffer *written,
                    struct ps5vk_sampled_image *sampled)
{
   /* A storage image's write names a view and no sampler: its descriptor is the
    * image's words alone, so a missing sampler is only the combined image
    * sampler's refusal (driver/ps5vk_descriptor_set.c records both types). */
   const bool needs_sampler = written->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   if (written->view == VK_NULL_HANDLE || (needs_sampler && written->sampler == VK_NULL_HANDLE)) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u: a %s write names no %s", (unsigned)set, binding,
                              needs_sampler ? "combined image sampler" : "storage image",
                              written->view == VK_NULL_HANDLE ? "image view" : "sampler");
      return false;
   }
   VK_FROM_HANDLE(vk_image_view, view, written->view);
   VK_FROM_HANDLE(ps5vk_sampler, sampler, written->sampler);
   if (view == NULL || (needs_sampler && sampler == NULL)) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u names a %s this driver did not create", (unsigned)set, binding,
                              view == NULL ? "image view" : "sampler");
      return false;
   }
   /* The view's format must be one the table carries a descriptor format word
    * for, which V0-formats grew from R8G8B8A8_UNORM to the sampled families
    * below it (ps5vk_image.c); the check further down names the refusal. The
    * kind a view may name is the 2D one every earlier canary used, a 2D array
    * (D1's layers) and a cube (six layers of a cube-compatible image), which
    * word 3's TYPE field carries (docs/HARDWARE_FINDINGS.md). */
   if (view->view_type != VK_IMAGE_VIEW_TYPE_2D &&
       view->view_type != VK_IMAGE_VIEW_TYPE_2D_ARRAY &&
       view->view_type != VK_IMAGE_VIEW_TYPE_CUBE) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u samples a view that is not 2D, a 2D array or a "
                              "cube; those are the kinds the console's canaries and D1's arrays "
                              "sampled (docs/M5_REFERENCE.md)", (unsigned)set, binding);
      return false;
   }
   struct ps5vk_image *const image = container_of(view->image, struct ps5vk_image, vk);
   /* Valid usage: the view names an image, of the format it is created with. */
   assert(image != NULL && image->vk.format == view->format);
   if (image->address == 0) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u samples an image with no GPU address: it has to "
                              "be bound to memory", (unsigned)set, binding);
      return false;
   }
   /* Valid usage: the view names levels the image has. The descriptor carries
    * the first and last of them (Phase C7), and the hardware walks the chain
    * from the image's base address, whose per-level layout ps5vk_image.c sizes
    * by ps5-opengl's rules. */
   assert(view->level_count != 0 && view->base_mip_level + view->level_count <= image->vk.mip_levels);
   /* The view's layers (D1): the descriptor names the first and the count, and
    * the image's slices are consecutive chains of the shape the oracle table
    * covers (ps5vk_image_layer_bytes), so no new storage rule is involved. */
   if (view->base_array_layer + view->layer_count > image->vk.array_layers) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u samples %u layers from layer %u of a %u-layer "
                              "image", (unsigned)set, binding, view->layer_count, view->base_array_layer,
                              image->vk.array_layers);
      return false;
   }
   if (view->layer_count > 1 && ps5vk_image_layer_bytes(image) == 0) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u samples %u array layers of an image whose slice "
                              "placement no measurement covers; the oracle's table holds the "
                              "shapes D1 is written for (tools/check-mip-layout.sh)",
                              (unsigned)set, binding, view->layer_count);
      return false;
   }
   if (image->vk.samples != VK_SAMPLE_COUNT_1_BIT) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u samples a %u-sample image; 4x sampling is C8 "
                              "(docs/M5_REFERENCE.md)", (unsigned)set, binding, (unsigned)image->vk.samples);
      return false;
   }
   /* Vulkan applies a view's component mapping to what a shader reads through
    * a combined image sampler. pcsx2-vk composes it into the descriptor's
    * DST_SEL selectors below (ps5vk_compose_dst_sel) instead of refusing it:
    * PCSX2 samples its paletted UNorm8 textures through (ZERO, ZERO, ZERO, R).
    * The runtime resolves VK_COMPONENT_SWIZZLE_IDENTITY to R, G, B and A whatever
    * the format is, and Vulkan requires the identity mapping for every other use
    * this driver has of a view -- framebuffer attachments, storage images and
    * input attachments -- so composing here changes nothing for them. */
   const bool tiled = image->storage == PS5VK_IMAGE_STORAGE_TILES;
   /* A depth/stencil image samples its depth plane, which sits at the image's
    * address with the one-byte stencil plane after it (ps5vk_image_stencil_plane):
    * a view that names the stencil aspect would need that plane's own descriptor,
    * and a row-stored depth/stencil image has no measured layout, so both are
    * refused by name (pcsx2-vk: PCSX2 samples the depth aspect of the depth
    * attachment it rendered). */
   if (image->has_stencil &&
       ((view->aspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 || !tiled)) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u samples %s of a depth/stencil image; only the "
                              "depth aspect of a depth attachment has a descriptor path "
                              "(pcsx2-vk, v0-depth-sample)", (unsigned)set, binding,
                              (view->aspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0
                                 ? "the stencil aspect" : "a row-stored plane");
      return false;
   }
   /* Row storage aligns bytes, not texels. Word 4 can encode a custom
    * pitch for a non-array 2D image; arrays use that field for layers. R18
    * measures reverse-order mip placement with this pitch supplied.
    * pcsx2-vk (vk-285-120): the pitch from the image's creation
    * (ps5vk_image_cache_format), not from a format lookup per sample. */
   const uint32_t pitch_texels = image->row_pitch_texels;
   const bool padded = !tiled && pitch_texels != image->vk.extent.width;
   if (padded && (view->view_type != VK_IMAGE_VIEW_TYPE_2D || image->vk.array_layers != 1 ||
                  pitch_texels > 0x4000)) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u needs a padded texture pitch of %u texels; "
                              "image %ux%ux%u format %u mips %u layers %u view %u name %s; "
                              "only single-layer 2D images up to 16384 texels "
                              "have custom-pitch descriptor probes (C4, R18)",
                              (unsigned)set, binding, pitch_texels,
                              image->vk.extent.width, image->vk.extent.height, image->vk.extent.depth,
                              (unsigned)image->vk.format, image->vk.mip_levels, image->vk.array_layers,
                              (unsigned)view->view_type,
                              image->vk.base.object_name ? image->vk.base.object_name : "(unnamed)");
      return false;
   }
   /* Sampling a target this command buffer rendered into needs both the
    * colour barrier between the render and the sample (HARDWARE_FINDINGS.md,
    * event 45) and a wait for that barrier's flush: the packet alone leaves the
    * image's most recently written rows unflushed when the sample's first
    * fetches run (docs/M5_PHASE_C.md, C4), so the draw that samples it carries
    * the packet and splits the submission (ps5vk_cmd_draw,
    * ps5vk_cmd_buffer_split). What the queue writes ends a submission, which
    * orders a render in an earlier submission and nothing else. */
   uint32_t rendered = 0;
   /* pcsx2-vk (vk-285-120): the image's entry through the targets' index, not
    * a walk of every target the command buffer rendered for every image every
    * draw samples. An image is listed once (ps5vk_cmd_buffer_track_target). */
   struct ps5vk_render_target *const target =
      ps5vk_cmd_buffer_find_target(cmd_buffer, (const void *)(uintptr_t)image->address);
   if (target != NULL && target->unflushed) {
      rendered |= target->depth ? PS5VK_RENDERED_DEPTH : PS5VK_RENDERED_COLOUR;
      ps5vk_note_sample_split(cmd_buffer, image, target, set, binding, (uint32_t)written->type);
   }
   /* The descriptor drops the address's low byte, which images keep zero:
    * ps5vk_image.c aligns them to it. */
   assert((image->address & 0xffu) == 0);
   /* pcsx2-vk (vk-285-120): looked up at the image's creation. */
   const struct ps5vk_format *const entry = image->format_entry;
   if (entry == NULL || entry->image_format == 0 || entry->dst_sel == 0) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u samples a format %u image, whose descriptor "
                              "format word and channel selectors no probe has recorded "
                              "(docs/M5_REFERENCE.md, V0-formats)",
                              (unsigned)set, binding, (unsigned)image->vk.format);
      return false;
   }
   sampled->address = image->address;
   sampled->extent = (VkExtent2D){image->vk.extent.width, image->vk.extent.height};
   sampled->format_word = entry->image_format << 20;
   sampled->pitch_texels = !tiled && view->view_type == VK_IMAGE_VIEW_TYPE_2D &&
                           image->vk.array_layers == 1 && (padded || image->vk.mip_levels > 1)
                              ? pitch_texels : 0;
   sampled->dst_sel = ps5vk_compose_dst_sel(entry->dst_sel, &view->swizzle);
   sampled->depth = tiled && image->has_depth;
   /* Only a combined image sampler carries a sampler's words; a storage image's
    * 32 bytes leave them out (ps5vk_write_image_descriptor). */
   sampled->sampler_word = needs_sampler ? sampler->word : 0;
   sampled->lod_word = needs_sampler ? sampler->lod_word : 0;
   sampled->address_word = needs_sampler ? sampler->address_word : PS5VK_TEXTURE_CLAMP_TO_EDGE;
   sampled->border_word = needs_sampler ? sampler->border_word : 0;
   sampled->base_layer = view->base_array_layer;
   sampled->layer_count = view->layer_count;
   sampled->array = view->layer_count > 1;
   sampled->cube = view->layer_count == 6 &&
                   (image->vk.create_flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0;
   sampled->base_mip_level = view->base_mip_level;
   sampled->last_mip_level = view->base_mip_level + view->level_count - 1;
   sampled->image_last_mip_level = image->vk.mip_levels - 1;
   sampled->tiled = tiled;
   sampled->rendered = rendered;
   /* pcsx2-vk: the draw's sampled images, for the write-after-read drain
    * (ps5vk_private.h, sampled_images): once each, and a count past the
    * scratch's size when there are more. */
   if (cmd_buffer->draw_sampled_count <= PS5VK_DRAW_SAMPLED_MAX) {
      bool known = false;
      for (uint32_t at = 0; at < MIN2(cmd_buffer->draw_sampled_count, PS5VK_DRAW_SAMPLED_MAX); at++)
         known = known || cmd_buffer->draw_sampled[at] == image->address;
      if (!known) {
         if (cmd_buffer->draw_sampled_count < PS5VK_DRAW_SAMPLED_MAX)
            cmd_buffer->draw_sampled[cmd_buffer->draw_sampled_count] = image->address;
         cmd_buffer->draw_sampled_count++;
      }
   }
   return true;
}

/* R10: the entry an input-attachment binding reads, built from the subpass the
 * command buffer is inside rather than from an application's write -- Vulkan
 * forbids a descriptor write of VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, so the
 * application never has one (driver/ps5vk_pipeline.c records which bindings
 * each stage reads that way, from the shader's own InputAttachmentIndex,
 * DescriptorSet and Binding decorations).
 *
 * Nothing here is a new read path: the entry is the same 32-byte image
 * descriptor a storage image gets, and ps5vk_sampled_image builds it from the
 * attachment's view. What the entry then does differently follows from the
 * machinery that was already there -- subpass 0 rendered into that image in
 * this command buffer, so the draw that reads it carries the colour-buffer
 * barrier and splits the submission, which is what makes subpass 1's fetch see
 * subpass 0's writes (ps5vk_sampled_image's rendered_here, HARDWARE_FINDINGS.md
 * event 45).
 *
 * Returns the entry, NULL when this binding is not an input attachment (the
 * application's own write is then what fills it), or NULL with *refused set
 * when it is one and the subpass cannot supply it: a sentence rather than a
 * wrong picture. */
static const struct ps5vk_descriptor_buffer *
ps5vk_input_attachment_descriptor(struct ps5vk_cmd_buffer *cmd_buffer,
                                  const struct ps5vk_pipeline *pipeline, uint32_t stage,
                                  const PsbcDescriptorBinding *binding, bool *refused,
                                  struct ps5vk_descriptor_buffer *out)
{
   const struct ps5vk_input_attachment *declared = NULL;
   for (uint32_t at = 0; at < pipeline->input_attachment_count; at++) {
      if (pipeline->input_attachments[at].stage == stage &&
          pipeline->input_attachments[at].set == binding->set &&
          pipeline->input_attachments[at].binding == binding->binding) {
         declared = &pipeline->input_attachments[at];
         break;
      }
   }
   if (declared == NULL)
      return NULL;
   if (binding->array_size != 1) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "input attachment arrays need a subpass-index probe (R10)");
      *refused = true;
      return NULL;
   }
   const struct vk_render_pass *const pass = cmd_buffer->vk.render_pass;
   const struct vk_framebuffer *const framebuffer = cmd_buffer->vk.framebuffer;
   if (pass == NULL || framebuffer == NULL ||
       cmd_buffer->vk.subpass_idx >= pass->subpass_count) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u is an input attachment the shader reads and the "
                              "draw is not inside a render pass subpass; an input attachment is "
                              "read from the subpass that names it (docs/M5_PHASE_C.md, R10)",
                              (unsigned)binding->set, (unsigned)binding->binding);
      *refused = true;
      return NULL;
   }
   const struct vk_subpass *const subpass = &pass->subpasses[cmd_buffer->vk.subpass_idx];
   if (declared->index >= subpass->input_count) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u reads input attachment %u and the subpass the "
                              "draw is in declares %u of them; the shader's own "
                              "InputAttachmentIndex is what has to name one of its subpass's input "
                              "attachments (docs/M5_PHASE_C.md, R10)",
                              (unsigned)binding->set, (unsigned)binding->binding, declared->index,
                              subpass->input_count);
      *refused = true;
      return NULL;
   }
   const uint32_t attachment = subpass->input_attachments[declared->index].attachment;
   if (attachment == VK_ATTACHMENT_UNUSED || attachment >= framebuffer->attachment_count) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "set %u binding %u reads input attachment %u, which is "
                              "VK_ATTACHMENT_UNUSED or past the framebuffer's %u attachments "
                              "(docs/M5_PHASE_C.md, R10)",
                              (unsigned)binding->set, (unsigned)binding->binding, declared->index,
                              framebuffer->attachment_count);
      *refused = true;
      return NULL;
   }
   *out = (struct ps5vk_descriptor_buffer){
      .type = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
      .view = framebuffer->attachments[attachment],
   };
   return out;
}

/* The 48 bytes of a combined image sampler, as write_image_descriptor writes
 * them (src/diagnostics.cpp), with word 4 also carrying a custom row pitch. */
static void
ps5vk_write_image_descriptor(uint32_t *descriptor, const struct ps5vk_sampled_image *sampled)
{
   memset(descriptor, 0, PS5VK_COMBINED_IMAGE_SAMPLER_DESCRIPTOR_BYTES);
   descriptor[0] = (uint32_t)(sampled->address >> 8);
   descriptor[1] = sampled->format_word | (((sampled->extent.width - 1u) & 3u) << 30) |
                   (uint32_t)(sampled->address >> 40);
   descriptor[2] = ((sampled->extent.width - 1u) >> 2) |
                   ((sampled->extent.height - 1u) << 14) | PS5VK_TEXTURE_RESOURCE_LEVEL;
   /* Word 3's bits 12-15 are the view's first level and bits 16-19 its last
    * (ps5-opengl's texture descriptor), and word 5's bits 4-7 the image's own
    * last level: that field is the chain the hardware walks, so a view of one
    * level of a five-level image still writes 4 there (Phase C7). A single-level
    * image leaves every level field zero, which is every descriptor before C7
    * word for word. The low twelve bits are the format's own DST_SEL, so a
    * one-, two- or three-channel format fetches with Vulkan's fill-in rule
    * (V0-formats; ps5vk_private.h, PS5VK_FORMAT_SWIZZLE_R001). */
   /* Word 3's TYPE (bits 28-31): a view of more than one layer is a 2D array,
    * one of six cube-compatible layers is a cube (the register database's
    * SQ_RSRC_IMG_TYPE, docs/HARDWARE_FINDINGS.md). */
   /* A tiled image's SW_MODE: the colour target's 64KB_R_X, or a depth
    * surface's 64KB_Z_X (PS5VK_TEXTURE_DEPTH_SWIZZLE). PS5VK_TEXTURE_2D_TILED_KIND
    * is the 2D kind with the colour swizzle, so every colour descriptor keeps
    * its words. */
   const uint32_t swizzle = !sampled->tiled ? 0
                            : sampled->depth ? PS5VK_TEXTURE_DEPTH_SWIZZLE
                                             : PS5VK_TEXTURE_SWIZZLE;
   const uint32_t kind = sampled->cube    ? (PS5VK_TEXTURE_CUBE_KIND | swizzle)
                         : sampled->array ? (PS5VK_TEXTURE_2D_ARRAY_KIND | swizzle)
                                          : (PS5VK_TEXTURE_2D_KIND | swizzle);
   descriptor[3] = kind | sampled->dst_sel | (sampled->base_mip_level << 12) |
                   (sampled->last_mip_level << 16);
   /* Word 4 carries the layers (D1): DEPTH, the count minus one, at bits 0-12
    * and BASE_ARRAY, the first layer, at bits 16-28 -- the register database's
    * SQ_IMG_RSRC_WORD4 fields. A single-layer view writes word 4 as zero, which
    * is every descriptor before this step. */
   descriptor[4] = (sampled->layer_count > 0 ? (sampled->layer_count - 1u) & 0x1fffu : 0u) |
                   ((sampled->base_layer & 0x1fffu) << 16);
   /* GFX10.3 custom linear pitch: DEPTH and PITCH_MSB form bits 0-13.
    * Only the guarded non-array 2D case uses this instead of layer fields. */
   if (sampled->pitch_texels != 0)
      descriptor[4] = sampled->pitch_texels - 1;
   descriptor[5] = PS5VK_TEXTURE_SINGLE_LEVEL | (sampled->image_last_mip_level << 4);
   descriptor[8] = sampled->address_word;
   descriptor[9] = sampled->image_last_mip_level == 0 ? PS5VK_TEXTURE_LOD_RANGE : sampled->lod_word;
   descriptor[10] = sampled->sampler_word;
   descriptor[11] = sampled->border_word;
}

/* the game (raw image views): views whose image descriptor is the caller's 8 words (patch_driver_gta6rawview.py) - the
 * module samples the game's compressed render targets through the game's own descriptors. */
#define PS5VK_GTA6_RAW_VIEWS 8
static struct {
   VkImageView view;
   uint32_t words[8];
} ps5vk_gta6_raw_views[PS5VK_GTA6_RAW_VIEWS];

void
ps5vk_gta6_set_raw_view(VkImageView view, const uint32_t *words)
{
   if (view == VK_NULL_HANDLE)
      return;
   int slot = -1;
   for (int i = 0; i < PS5VK_GTA6_RAW_VIEWS; i++)
      if (ps5vk_gta6_raw_views[i].view == view) {
         slot = i;
         break;
      }
   if (words == NULL) {
      if (slot >= 0)
         ps5vk_gta6_raw_views[slot].view = VK_NULL_HANDLE;
      return;
   }
   for (int i = 0; slot < 0 && i < PS5VK_GTA6_RAW_VIEWS; i++)
      if (ps5vk_gta6_raw_views[i].view == VK_NULL_HANDLE)
         slot = i;
   if (slot < 0)
      return;
   memcpy(ps5vk_gta6_raw_views[slot].words, words, sizeof(ps5vk_gta6_raw_views[slot].words));
   ps5vk_gta6_raw_views[slot].view = view;
}

static const uint32_t *
ps5vk_gta6_raw_words(VkImageView view)
{
   if (view == VK_NULL_HANDLE)
      return NULL;
   for (int i = 0; i < PS5VK_GTA6_RAW_VIEWS; i++)
      if (ps5vk_gta6_raw_views[i].view == view)
         return ps5vk_gta6_raw_views[i].words;
   return NULL;
}

/* Shared by draws and dispatches: the compiler's per-set table ABI and push
 * constant pointers have the same layout in every shader stage. */
bool
ps5vk_cmd_buffer_shader_resources(struct ps5vk_cmd_buffer *cmd_buffer,
                                  const struct ps5vk_pipeline *pipeline,
                                  const PsbcShaderMetadata *const *metadata,
                                  const VkShaderStageFlags *stage_bits, uint32_t stage_count,
                                  uint32_t user_data[][PS5VK_MAX_USER_DATA], uint32_t *rendered)
{
   struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   for (uint32_t s = 0; s < stage_count; s++) {
      if (metadata[s]->user_sgpr_count > PS5VK_MAX_USER_DATA ||
          metadata[s]->descriptor_binding_count > PSBC_MAX_DESCRIPTOR_BINDINGS) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "shader resource metadata exceeds the driver budget");
         return false;
      }
   }
   /* The set-0 descriptor table of a stage holds every binding its metadata
    * names, each at the offset the compiler reads it from: push constants, as
    * a driver-owned uniform buffer at the reserved binding (docs/M5_PHASE_C.md,
    * C1b question 1), and the application's uniform buffers, from the set
    * vkCmdBindDescriptorSets bound (C3). A stage that reads both gets one
    * table holding both, and the table is per stage and per draw. */
   uint8_t *push_constant_block = NULL;
   uint32_t push_constant_bytes = 0;
   if (pipeline->push_constant_bytes != 0) {
      push_constant_bytes =
         (uint32_t)ALIGN_POT(pipeline->push_constant_bytes, PS5VK_UNIFORM_BUFFER_DESCRIPTOR_BYTES);
      push_constant_block =
         ps5vk_cmd_buffer_table(cmd_buffer, push_constant_bytes, PS5VK_BUFFER_ALIGNMENT);
      if (!push_constant_block)
         return false;
      memcpy(push_constant_block, cmd_buffer->push_constants, pipeline->push_constant_bytes);
      ps5vk_cmd_buffer_flush_table(cmd_buffer, push_constant_block, push_constant_bytes);
      /* What the debug API hands a probe (ps5vk_debug.h): the last draw's
       * upload, so a test can assert the bytes a stage reads instead of
       * inferring them from pixels (R9). */
      device->push_constant_block = push_constant_block;
      device->push_constant_bytes = pipeline->push_constant_bytes;
      device->push_constant_user_data_dword = UINT32_MAX;
   }

   /* R9: an application's push constants reach the stage through a user-data
    * dword the *compiler* names -- a pointer to the data, because the standalone
    * path passes no inline mask (tooling/psbc/patch-push-constant-location.py).
    * Until that field existed the driver wrote nothing there and the shader read
    * an unwritten SGPR: the silent zero v0-push-constant measured. The words are
    * the block built above, and the two forms that cannot be programmed are
    * refused by name rather than left to read garbage. */
   if (getenv("PS5VK_PUSH_TRACE") != NULL)
      for (uint32_t s = 0; s < stage_count; s++)
         fprintf(stderr,
                 "[ps5vk] stage %u push: valid=%d dword=%u count=%u inline=%d(%u) sgprs=%u\n", s,
                 (int)metadata[s]->push_constant_valid,
                 metadata[s]->push_constant_user_data_dword,
                 metadata[s]->push_constant_dword_count,
                 (int)metadata[s]->push_constant_inline,
                 metadata[s]->push_constant_inline_count, metadata[s]->user_sgpr_count);
   for (uint32_t s = 0; s < stage_count; s++) {
      const PsbcShaderMetadata *const stage_metadata = metadata[s];
      if (!stage_metadata->push_constant_valid ||
          (pipeline->push_constant_stages & stage_bits[s]) == 0)
         continue;
      if (stage_metadata->push_constant_inline) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "stage %u reads %u push-constant dwords the compiler inlined into "
                                 "user SGPRs; this driver programs the pointer form only "
                                 "(tooling/psbc/patch-push-constant-location.py, R9)",
                                 s, stage_metadata->push_constant_inline_count);
         return false;
      }
      const uint32_t count = stage_metadata->push_constant_dword_count;
      const uint32_t at = stage_metadata->push_constant_user_data_dword;
      if (push_constant_block == NULL || (count != 1 && count != 2) ||
          at + count > PS5VK_MAX_USER_DATA) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "stage %u reads its push constants from %u user-data dwords at "
                                 "dword %u, and this driver writes a one- or two-dword address "
                                 "inside the %u it programs "
                                 "(tooling/psbc/patch-push-constant-location.py, R9)",
                                 s, count, at, PS5VK_MAX_USER_DATA);
         return false;
      }
      /* The pointer, in the form the compiler declared it: one dword in the
       * 32-bit-pointer ABI this driver compiles for (PS5VK_ADDRESS_HIGH_WORD is
       * the half ACO already knows), two when the ABI asks for a full 64-bit
       * address. Same convention as the vertex-buffer table's dword. */
      user_data[s][at] = (uint32_t)(uintptr_t)push_constant_block;
      if (count == 2)
         user_data[s][at + 1] = (uint32_t)((uintptr_t)push_constant_block >> 32);
      device->push_constant_user_data_dword = at;
      device->push_constant_user_data_stage = s;
      device->push_constant_user_data_low = user_data[s][at];
      device->push_constant_user_data_high = count == 2 ? user_data[s][at + 1] : 0;
   }
   /* R7: the tables this draw builds replace the last draw's in the debug API
    * (ps5vk_debug_descriptor_tables), so a probe reads the frame's last one. */
   device->descriptor_table_count = 0;
   /* Whether this draw samples an image the command buffer rendered into
    * earlier: the colour barrier then has to sit in the words before it
    * (HARDWARE_FINDINGS.md, event 45; ps5vk_sampled_image), and for a depth
    * image the depth flush in front of the split (pcsx2-vk). */
   *rendered = 0;
   /* pcsx2-vk: this draw's own samples (ps5vk_sampled_image). */
   cmd_buffer->draw_sampled_count = 0;
   for (uint32_t s = 0; s < stage_count; s++) {
      const PsbcShaderMetadata *const stage_metadata = metadata[s];
      if (stage_metadata->descriptor_binding_count == 0)
         continue;
      /* One table per set the stage reads, each sized from that set's own
       * bindings: the compiler builds one layout per set index and the offsets
       * inside a table start at zero in every set
       * (tooling/psbc/patch-descriptor-sets.py, docs/M5_PHASE_C.md R7). A
       * binding outside the sets this driver advertises would be dropped by
       * this loop rather than refused, so it is refused here instead. */
      for (uint32_t b = 0; b < stage_metadata->descriptor_binding_count; b++) {
         if (stage_metadata->descriptor_bindings[b].set >= PS5VK_DESCRIPTOR_SET_COUNT) {
            ps5vk_cmd_buffer_refuse(
               cmd_buffer, VK_ERROR_UNKNOWN,
               "the stage reads set %u binding %u; more than the %u sets this driver advertises "
               "(VkPhysicalDeviceLimits.maxBoundDescriptorSets; PS5VK_DESCRIPTOR_SET_COUNT, "
               "ps5vk_private.h)",
               (unsigned)stage_metadata->descriptor_bindings[b].set,
               (unsigned)stage_metadata->descriptor_bindings[b].binding,
               (unsigned)PS5VK_DESCRIPTOR_SET_COUNT);
            return false;
         }
      }
      for (uint32_t set = 0; set < PS5VK_DESCRIPTOR_SET_COUNT; set++) {
         if (!stage_metadata->descriptor_sets_valid[set])
            continue;
         if (stage_metadata->descriptor_sets_user_data_dword[set] >= stage_metadata->user_sgpr_count) {
            ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                    "the stage reads set %u and the metadata the shader was "
                                    "compiled with names no user-data dword for its pointer",
                                    (unsigned)set);
            return false;
         }
         /* Every binding is checked before its table exists: what the compiler
          * reads, where it reads it, and what the application put there. The
          * table reaches past the last binding's end, its offset plus one entry
          * for each descriptor the binding holds. */
         size_t table_bytes = 0;
         for (uint32_t b = 0; b < stage_metadata->descriptor_binding_count; b++) {
            const PsbcDescriptorBinding *const binding = &stage_metadata->descriptor_bindings[b];
            if (binding->set != set)
               continue;
            /* Every binding's entry counts towards the table before any of the
             * checks below can skip it: the table's size and the pointer the
             * stage's user data gets are what the shader's own reads are sized
             * against. */
            table_bytes =
               MAX2(table_bytes, (size_t)binding->offset +
                                    (size_t)binding->array_size * binding->stride);
            if (binding->stride == 0) {
               ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                       "set %u binding %u: descriptor type %d has no proven table "
                                       "entry, and a runner probe names the step that proves one "
                                       "(docs/M5_REFERENCE.md)",
                                       (unsigned)binding->set, (unsigned)binding->binding,
                                       (unsigned)binding->type);
               return false;
            }
            /* Two bindings at one table entry would overwrite each other: the
             * compiler places the reserved push-constant binding at the start of
             * the table, where an application's first binding also begins. */
            for (uint32_t p = 0; p < b; p++) {
               if (stage_metadata->descriptor_bindings[p].set != binding->set)
                  continue;
               if (stage_metadata->descriptor_bindings[p].offset == binding->offset) {
                  ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                          "the stage reads binding %u and binding %u from table "
                                          "entry %u; the reserved push-constant binding and an "
                                          "application binding cannot share one "
                                          "(docs/M5_REFERENCE.md, C3)",
                                          (unsigned)stage_metadata->descriptor_bindings[p].binding,
                                          (unsigned)binding->binding, binding->offset);
                  return false;
               }
            }
            if (binding->binding == PS5VK_PUSH_CONSTANT_BINDING &&
                (pipeline->push_constant_stages & stage_bits[s]))
               continue;
            for (uint32_t element = 0; element < binding->array_size; element++) {
               /* R10: an input attachment comes from the subpass, everything
                * else from the application's write. */
               struct ps5vk_descriptor_buffer attachment = {0};
               bool refused_attachment = false;
               const struct ps5vk_descriptor_buffer *written = ps5vk_input_attachment_descriptor(
                  cmd_buffer, pipeline, s, binding, &refused_attachment, &attachment);
               if (refused_attachment)
                  return false;
               if (written == NULL)
                  written = ps5vk_cmd_buffer_descriptor(cmd_buffer, binding->set, binding->binding, element);
               if (written == NULL) {
                  ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                          "set %u binding %u element %u is not bound or holds no write; the "
                                          "application has to bind and update it "
                                          "(docs/M5_REFERENCE.md, C3)",
                                          (unsigned)set, (unsigned)binding->binding, element);
                  return false;
               }
               if (binding->stride == PS5VK_COMBINED_IMAGE_SAMPLER_DESCRIPTOR_BYTES ||
                   binding->stride == PS5VK_STORAGE_IMAGE_DESCRIPTOR_BYTES) {
                  /* The compiler reads one 48-byte entry per combined image
                   * sampler and one 32-byte entry per storage image: the same
                   * image descriptor, with a sampler after it for the first. */
                  /* The entry's shape comes from the stride and the types that
                   * fill it are the ones with that shape: a 48-byte entry is a
                   * combined image sampler, a bare sampled image or a bare sampler
                   * -- the last two carry one half each, the image's entry and the
                   * sampler's entry of the same texture instruction (R2) -- and a
                   * 32-byte one a storage or an input image. */
                  const bool entry_48 =
                     binding->stride == PS5VK_COMBINED_IMAGE_SAMPLER_DESCRIPTOR_BYTES;
                  const VkDescriptorType wanted =
                     entry_48 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                              : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                  const bool shape_matches =
                     entry_48 ? (written->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                                 written->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                                 written->type == VK_DESCRIPTOR_TYPE_SAMPLER)
                              : (written->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                                 written->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT);
                  if (!shape_matches) {
                     ps5vk_cmd_buffer_refuse(
                        cmd_buffer, VK_ERROR_UNKNOWN,
                        "set %u binding %u: the compiler reads a %u-byte %s entry and the write is "
                        "descriptor type %d",
                        (unsigned)set, (unsigned)binding->binding, (unsigned)binding->stride,
                        wanted == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? "storage image" : "combined image "
                                                                                    "sampler",
                        (unsigned)written->type);
                     return false;
                  }
                  /* A bare sampler names no view: its entry is the sampler's
                   * three words and nothing else, written below. */
                  if (written->type != VK_DESCRIPTOR_TYPE_SAMPLER) {
                     struct ps5vk_sampled_image sampled;
                     if (!ps5vk_sampled_image(cmd_buffer, set, binding->binding, written,
                                             &sampled))
                        return false;
                     *rendered |= sampled.rendered;
                  }
               } else if (binding->stride == PS5VK_UNIFORM_BUFFER_DESCRIPTOR_BYTES ||
                          binding->stride == PS5VK_TEXEL_BUFFER_DESCRIPTOR_BYTES) {
                  const bool texel_buffer =
                     written->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                     written->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
                  if (written->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
                      written->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC &&
                      written->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && !texel_buffer) {
                     ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                             "set %u binding %u: the compiler reads a 16-byte buffer "
                                             "entry and the write is descriptor type %d",
                                             (unsigned)set, (unsigned)binding->binding, (unsigned)written->type);
                     return false;
                  }
                  /* A texel buffer's entry is the same 16 bytes, and its own words
                   * are the writer's below: the checks it skips are the uniform
                   * buffer's address and range, not this loop's accounting, which
                   * has already counted the entry (a `continue` here would leave
                   * the table's size at zero, and the entry would be written past
                   * the end of what the draw reserved for it). */
                  if (texel_buffer)
                     continue;
                  if (written->address == 0) {
                     ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                             "set %u binding %u names a buffer with no GPU address: it "
                                             "has to be bound to memory",
                                             (unsigned)set, (unsigned)binding->binding);
                     return false;
                  }
                  if (written->size == 0 ||
                      ((written->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                        written->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) &&
                       written->size % binding->stride != 0)) {
                     ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                             "set %u binding %u covers %" PRIu64 " bytes, not a whole "
                                             "number of %u-byte elements", (unsigned)set, (unsigned)binding->binding,
                                             written->size, binding->stride);
                     return false;
                  }
               } else {
                  ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                          "set %u binding %u: the compiler reads %u-byte entries, which "
                                          "no descriptor type this driver records fills "
                                          "(docs/M5_REFERENCE.md)",
                                          (unsigned)set, (unsigned)binding->binding, binding->stride);
                  return false;
               }
            }
         }
         if (table_bytes > PS5VK_TABLE_CHUNK_BYTES) {
            ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                    "set %u: the table reaches %zu bytes, past the %" PRIu64
                                    " one chunk holds", (unsigned)set, table_bytes,
                                    (uint64_t)PS5VK_TABLE_CHUNK_BYTES);
            return false;
         }
         const size_t allocated = ALIGN_POT(table_bytes, PS5VK_BUFFER_ALIGNMENT);
         uint32_t *const table = ps5vk_cmd_buffer_table(cmd_buffer, allocated, PS5VK_BUFFER_ALIGNMENT);
         if (!table)
            return false;
         memset(table, 0, allocated);
         for (uint32_t b = 0; b < stage_metadata->descriptor_binding_count; b++) {
            const PsbcDescriptorBinding *const binding = &stage_metadata->descriptor_bindings[b];
            if (binding->set != set)
               continue;
            uint32_t *descriptor = table + binding->offset / sizeof(uint32_t);
            if (binding->binding == PS5VK_PUSH_CONSTANT_BINDING &&
                (pipeline->push_constant_stages & stage_bits[s])) {
               /* The reserved binding's descriptor, exactly as the C1b path
                * wrote it: the draw's push-constant bytes, one 16-byte entry. */
               descriptor[0] = (uint32_t)(uintptr_t)push_constant_block;
               descriptor[1] = (uint32_t)((uintptr_t)push_constant_block >> 32) |
                               (PS5VK_UNIFORM_BUFFER_DESCRIPTOR_BYTES << 16);
               descriptor[2] = push_constant_bytes / PS5VK_UNIFORM_BUFFER_DESCRIPTOR_BYTES;
               descriptor[3] = PS5VK_UNIFORM_BUFFER_FLAGS;
               device->push_constant_descriptor = descriptor;
               continue;
            }
            for (uint32_t element = 0; element < binding->array_size; element++) {
               descriptor = table + (binding->offset + element * binding->stride) / sizeof(uint32_t);
               struct ps5vk_descriptor_buffer attachment = {0};
               bool refused_attachment = false;
               const struct ps5vk_descriptor_buffer *written = ps5vk_input_attachment_descriptor(
                  cmd_buffer, pipeline, s, binding, &refused_attachment, &attachment);
               if (refused_attachment)
                  return false;
               if (written == NULL)
                  written = ps5vk_cmd_buffer_descriptor(cmd_buffer, binding->set, binding->binding, element);
               assert(written != NULL); /* Validated above. */
               struct ps5vk_sampled_image sampled;
               if ((binding->stride == PS5VK_STORAGE_IMAGE_DESCRIPTOR_BYTES ||
                    binding->stride == PS5VK_COMBINED_IMAGE_SAMPLER_DESCRIPTOR_BYTES) &&
                   written->type != VK_DESCRIPTOR_TYPE_SAMPLER &&
                   !ps5vk_sampled_image(cmd_buffer, set, binding->binding, written, &sampled))
                  return false;
               /* The application's binding: a combined image sampler's 48 bytes, or
                * the uniform buffer's entry in the stride form the hardware ran: the
                * address, its high word with the element stride, the elements the
                * range covers and the flags (src/diagnostics.cpp,
                * kUniformBufferFlags). */
               if (binding->stride == PS5VK_STORAGE_IMAGE_DESCRIPTOR_BYTES) {
                  /* A storage image's 32 bytes are the combined sampler's first
                   * eight: the image descriptor without the sampler's three words.
                   * The kind, levels and layer fields are the sampled path's, and the
                   * format's DST_SEL is what supplies Vulkan's fill-in rule for the
                   * channels a format does not have (ps5vk_write_image_descriptor). */
                  uint32_t image_descriptor[PS5VK_COMBINED_IMAGE_SAMPLER_DESCRIPTOR_BYTES / 4];
                  ps5vk_write_image_descriptor(image_descriptor, &sampled);
                  memcpy(descriptor, image_descriptor, PS5VK_STORAGE_IMAGE_DESCRIPTOR_BYTES);
                  { /* the game (raw image views) */
                     const uint32_t *raw = ps5vk_gta6_raw_words(written->view);
                     if (raw)
                        memcpy(descriptor, raw, 32);
                  }
                  continue;
               }
               if (binding->stride == PS5VK_COMBINED_IMAGE_SAMPLER_DESCRIPTOR_BYTES) {
                  /* A bare sampler's entry is the sampler half alone: the words the
                   * image descriptor leaves at 8, 9 and 10, with the image half zero
                   * because the paired SAMPLED_IMAGE binding's entry carries it. The
                   * instruction reads each half from its own binding, which is what
                   * makes the separated form fetch what the combined form fetches
                   * (R2 of the port's requests). */
                  if (written->type == VK_DESCRIPTOR_TYPE_SAMPLER) {
                     VK_FROM_HANDLE(ps5vk_sampler, sampler, written->sampler);
                     memset(descriptor, 0, PS5VK_COMBINED_IMAGE_SAMPLER_DESCRIPTOR_BYTES);
                     descriptor[8] = sampler->address_word;
                     descriptor[9] = sampler->lod_word;
                     descriptor[10] = sampler->word;
                     descriptor[11] = sampler->border_word;
                     continue;
                  }
                  ps5vk_write_image_descriptor(descriptor, &sampled);
                  { /* the game (raw image views): the image half only; the sampler words 8-11 stay ps5vk's */
                     const uint32_t *raw = ps5vk_gta6_raw_words(written->view);
                     if (raw)
                        memcpy(descriptor, raw, 32);
                  }
                  continue;
               }
               if (written->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                   written->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
                  /* A texel buffer's V#: the view's buffer as elements of the view's
                   * format, the format entry's channel selectors and format word in
                   * word 3 (docs/BLOCKERS.md, the descriptor types). */
                  VK_FROM_HANDLE(ps5vk_buffer_view, view, written->buffer_view);
                  const struct ps5vk_format *const texel = view ? ps5vk_find_format(view->format) : NULL;
                  if (view == NULL || texel == NULL || texel->image_format == 0 ||
                      view->buffer->vk.device_address == 0) {
                     ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                             "set %u binding %u names a texel buffer view with no buffer, "
                                             "address or recorded format word",
                                             (unsigned)set, (unsigned)binding->binding);
                     return false;
                  }
                  const uint32_t texel_bytes = vk_format_get_blocksize(view->format);
                  const uint64_t address = view->buffer->vk.device_address + view->offset;
                  descriptor[0] = (uint32_t)address;
                  descriptor[1] = (uint32_t)(address >> 32) | (texel_bytes << 16);
                  descriptor[2] = texel_bytes != 0 ? (uint32_t)(view->range / texel_bytes) : 0u;
                  descriptor[3] = texel->dst_sel | PS5VK_TEXEL_BUFFER_FORMAT(texel->image_format) |
                                  PS5VK_TEXEL_BUFFER_RESOURCE_LEVEL;
                  continue;
               }
               if (written->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
                  descriptor[0] = (uint32_t)written->address;
                  descriptor[1] = (uint32_t)(written->address >> 32);
                  descriptor[2] = (uint32_t)written->size;
                  /* The byte-addressed storage-buffer form proven by c0/D2. */
                  descriptor[3] = UINT32_C(0x31016fac);
                  continue;
               }
               /* A dynamic uniform buffer's address is the application's offset into
                * the bound range (VkBindDescriptorSetsInfo.pDynamicOffsets, D1). The
                * bound range itself does not change, so the record count does not
                * either. */
               uint64_t address = written->address;
               if (written->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                  const struct ps5vk_descriptor_set_layout *layout =
                     cmd_buffer->descriptor_sets[binding->set]->layout;
                  const uint32_t dynamic_index = layout->bindings[binding->binding].dynamic_index + element;
                  assert(dynamic_index < PS5VK_DYNAMIC_UNIFORM_COUNT);
                  address += cmd_buffer->descriptor_set_offsets[binding->set][dynamic_index];
               }
               descriptor[0] = (uint32_t)address;
               descriptor[1] = (uint32_t)(address >> 32) | (binding->stride << 16);
               descriptor[2] = (uint32_t)(written->size / binding->stride);
               descriptor[3] = PS5VK_UNIFORM_BUFFER_FLAGS;
            }
         }
         ps5vk_cmd_buffer_flush_table(cmd_buffer, table, allocated);
         const uint32_t dword = stage_metadata->descriptor_sets_user_data_dword[set];
         user_data[s][dword] = (uint32_t)(uintptr_t)table;
         /* What the debug API hands a probe: this set's table, the dword its
          * pointer went to and the pointer itself, so a caller asserts both
          * sets' tables instead of inferring them from pixels (R7). */
         if (device->descriptor_table_count < ARRAY_SIZE(device->descriptor_tables)) {
            device->descriptor_tables[device->descriptor_table_count++] = (ps5vk_debug_table){
               .stage = s,
               .set = set,
               .user_data_dword = dword,
               .address_low = user_data[s][dword],
               .address_high = 0,
               .words = table,
               .bytes = allocated,
            };
         }
      }
   }

   return true;
}

/* pcsx2-vk (vk-285-58, reg_cache): the shadow keeps as many uniform records as
 * a link writes. */
static_assert(PS5VK_REG_SHADOW_UNIFORMS == PS5VK_STAGE_UNIFORM_RECORDS,
              "the register shadow keeps one link's uniform records");

/* pcsx2-vk (vk-285-58, reg_cache): leaves out of a register table every record
 * that would not change what the registers hold once the table has run: one a
 * later record of the same table overrides -- the viewport block's colour
 * masks and a pipeline's own, say -- and one whose register the shadow already
 * holds at that value. The records kept move to the table's end in their own
 * order, and the return value is the first of them (count when none is left).
 * Every kept record's value becomes the shadow's. A register past the shadow
 * is always kept. */
static uint32_t
ps5vk_reg_filter(struct ps5vk_agc_register *table, uint32_t count, uint32_t *values,
                 uint64_t *known, uint32_t *stamps, uint32_t stamp)
{
   uint32_t first = count;
   for (uint32_t i = count; i-- > 0;) {
      const struct ps5vk_agc_register record = table[i];
      const uint32_t offset = record.offset;
      if (offset < PS5VK_REG_SHADOW_COUNT) {
         if (stamps[offset] == stamp)
            continue;
         stamps[offset] = stamp;
         const uint64_t bit = UINT64_C(1) << (offset & 63u);
         if ((known[offset >> 6] & bit) != 0 && values[offset] == record.value)
            continue;
         known[offset >> 6] |= bit;
         values[offset] = record.value;
      }
      table[--first] = record;
   }
   return first;
}

/* pcsx2-vk (vk-285-58, reg_direct): orders a filtered table's records by
 * register, so neighbours share a packet. Only a table with one record per
 * register is reordered: two writes of one register keep their order. */
static void
ps5vk_reg_sort(struct ps5vk_agc_register *table, uint32_t count)
{
   for (uint32_t i = 1; i < count; i++) {
      const struct ps5vk_agc_register record = table[i];
      uint32_t j = i;
      while (j > 0 && table[j - 1].offset > record.offset) {
         table[j] = table[j - 1];
         j--;
      }
      table[j] = record;
   }
}

/* pcsx2-vk (vk-285-58, reg_direct): context records as SET_CONTEXT_REG
 * packets (PM4 type 3, opcode 0x69: the register offset, then the values of
 * that register and the ones after it), a run of neighbouring registers to a
 * packet. Returns the word after the last packet, or NULL -- nothing written
 * past limit -- when they do not fit. */
#define PS5VK_SET_CONTEXT_REG_HEADER UINT32_C(0xc0006900)
#define PS5VK_DIRECT_RUN_MAX 64u
static uint32_t *
ps5vk_reg_emit_context(uint32_t *out, const uint32_t *limit, const struct ps5vk_agc_register *records,
                       uint32_t count)
{
   uint32_t i = 0;
   while (i < count) {
      uint32_t run = 1;
      while (i + run < count && run < PS5VK_DIRECT_RUN_MAX &&
             records[i + run].offset == records[i].offset + run)
         run++;
      if (out + 2 + run > limit)
         return NULL;
      out[0] = PS5VK_SET_CONTEXT_REG_HEADER | (run << 16);
      out[1] = records[i].offset;
      for (uint32_t k = 0; k < run; k++)
         out[2 + k] = records[i + k].value;
      out += 2 + run;
      i += run;
   }
   return out;
}

/* Records one draw, indexed or not: the three register tables, both stages'
 * user data and the draw packet. An indexed draw's index state is the index
 * buffer the application bound (ps5vk_CmdBindIndexBuffer3KHR); a non-indexed
 * one is the recorded frames' DRAW_INDEX_AUTO. */
static void
ps5vk_cmd_draw(struct ps5vk_cmd_buffer *cmd_buffer, uint32_t vertex_count, uint32_t instance_count,
               uint32_t first_vertex, uint32_t first_instance,
               const struct ps5vk_indexed_draw *indexed)
{
   struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   struct ps5vk_pipeline *const pipeline = cmd_buffer->pipeline;
   if (vk_command_buffer_has_error(&cmd_buffer->vk) || instance_count == 0 ||
       (indexed != NULL ? indexed->index_count == 0 : vertex_count == 0))
      return;
   /* Valid usage: inside a rendering, with a graphics pipeline bound. */
   assert(cmd_buffer->rendering && pipeline);

   if (pipeline->draw_refusal) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN, "%s", pipeline->draw_refusal);
      return;
   }
   if (first_instance != 0) {
      /* A first vertex, indexed or not, is the base vertex the vertex stage's
       * user data carries: DRAW_INDEX_AUTO numbers a non-indexed draw's
       * vertices from zero exactly as an index buffer's values are numbered,
       * and the compiled stage adds the base to both (Phase C2's probe,
       * src/diagnostics.cpp run_vulkan_base_vertex_frames; the non-indexed
       * case is v0-first-vertex). A first instance still needs its own probe:
       * nothing recorded sets it. */
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "a first instance needs a runner probe (docs/M5_REFERENCE.md, C2)");
      return;
   }
   /* The viewport and scissor of the draw, which vkCmdBindPipeline took from
    * the pipeline and vkCmdSetViewport and vkCmdSetScissor may have replaced.
    * One of each fills the viewport registers; vk_meta's clears use the power
    * of two above their rectangles (4096x4096 over a 3840x2160 target,
    * vk_meta_draw_rects.c's setup_viewport_scissor), which clips nothing, and
    * the rectangles -- the render area -- are what bound the pixels they write,
    * whatever the target's size. */
   const struct vk_dynamic_graphics_state *const dynamic = &cmd_buffer->vk.dynamic_graphics_state;
   if (dynamic->vp.viewport_count != 1 || dynamic->vp.scissor_count != 1) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "draws need exactly one viewport and scissor; %u viewports and %u "
                              "scissors are set",
                              dynamic->vp.viewport_count, dynamic->vp.scissor_count);
      return;
   }
   /* R1's depth bias through R8's dynamic state: the pipeline's three factors
    * reach the command buffer through vkCmdBindPipeline unless it declares
    * VK_DYNAMIC_STATE_DEPTH_BIAS, where vkCmdSetDepthBias is the only source
    * (ps5vk_pipeline_dynamic_state fills the state the bind copies). Two things
    * are refused by name rather than guessed at, and the static and the dynamic
    * form refuse exactly the same state:
    *
    *   - a non-zero depthBiasClamp. Vulkan clamps the bias o to
    *     +-depthBiasClamp, this hardware's PA_SU_POLY_OFFSET_CLAMP (0x2df)
    *     measured inert on the D32 float path -- a 2e-5 clamp left a 0.00049
    *     pull intact and changed no pixel of a ramp
    *     (Klog_Logs/r-depth-bias5.log) -- and capping the bias in the driver
    *     instead would be a wrong depth reported as a success, which is the
    *     failure mode both request documents exist to remove. The clamp needs a
    *     console run that shows the register moving a biased depth.
    *   - a depth attachment whose format has no measured DB_FMT_CNTL word: the
    *     block's first word is the format's, and only the D32 float word is
    *     measured (ps5-opengl's 0x1e9).
    *
    * A rendering with no depth attachment makes the bias inert, which is what
    * Vulkan says, and records no word at all. */
   const bool depth_bias = dynamic->rs.depth_bias.enable;
   if (depth_bias && dynamic->rs.depth_bias.clamp != 0.0f) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "drawing with a depth bias clamped to %g: the clamp needs a runner "
                              "probe, because this hardware's PA_SU_POLY_OFFSET_CLAMP (0x2df) "
                              "measured inert on the D32 float path and capping the bias in the "
                              "driver would report a wrong depth as a success "
                              "(PS5_VULKAN_REQUESTSv2.md, the clamp decision)",
                              (double)dynamic->rs.depth_bias.clamp);
      return;
   }
   if (depth_bias && cmd_buffer->depth_bound && cmd_buffer->depth_format != VK_FORMAT_D32_SFLOAT &&
       cmd_buffer->depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "drawing with a depth bias through a depth attachment of format %d: "
                              "the six PA_SU_POLY_OFFSET_* words are ps5-opengl's D32 float block "
                              "(PA_SU_POLY_OFFSET_DB_FMT_CNTL 0x1e9), and another depth format's "
                              "word is not measured and needs its own probe "
                              "(PS5_VULKAN_REQUESTS.md, R1)",
                              (int)cmd_buffer->depth_format);
      return;
   }
   /* The three words the block records, from the factors the dynamic state
    * holds, in ps5-opengl's own encoding (its src/gallium/ps5/ps5_screen.c:2149
    * block: the clamp and the constant factor as float bits, the slope factor
    * times sixteen). The back pair mirrors the front's, and the clamp word is
    * always zero here because a non-zero clamp was refused above. */
   float bias_clamp = dynamic->rs.depth_bias.clamp;
   const float bias_scale = dynamic->rs.depth_bias.slope_factor * 16.0f;
   const float bias_offset = dynamic->rs.depth_bias.constant_factor;
   uint32_t bias_clamp_word = 0;
   uint32_t bias_scale_word = 0;
   uint32_t bias_offset_word = 0;
   memcpy(&bias_clamp_word, &bias_clamp, sizeof(bias_clamp));
   memcpy(&bias_scale_word, &bias_scale, sizeof(bias_scale));
   memcpy(&bias_offset_word, &bias_offset, sizeof(bias_offset));
   /* The block's own two enables in the rasterizer word: without
    * PA_SU_SC_MODE_CNTL's POLY_OFFSET_FRONT_ENABLE (bit 11) and
    * POLY_OFFSET_BACK_ENABLE (bit 12) the six words do nothing at all, which is
    * measured (Klog_Logs/r-depth-bias2.log). They are the draw's because the
    * enable can arrive through vkCmdSetDepthBias as well as the pipeline. */
   const uint32_t rasterizer_word =
      pipeline->rasterizer_word |
      (depth_bias ? (PS5VK_RASTERIZER_POLY_OFFSET_FRONT | PS5VK_RASTERIZER_POLY_OFFSET_BACK) : 0u);
   const VkResult prepared = ps5vk_pipeline_prepare_shaders(device, pipeline);
   if (prepared != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd_buffer->vk, prepared);
      return;
   }

   const struct ps5vk_pipeline_shaders *const shaders = &pipeline->shaders;
   const struct ps5vk_shader_tables *const vertex = &shaders->tables[PS5VK_PIPELINE_STAGE_VERTEX];
   const struct ps5vk_shader_tables *const pixel = &shaders->tables[PS5VK_PIPELINE_STAGE_PIXEL];
   const uint8_t *const stage = shaders->stage.address;
   const PsbcShaderMetadata *const metadata[PS5VK_PIPELINE_STAGE_COUNT] = {
      &pipeline->stages[PS5VK_PIPELINE_STAGE_VERTEX].metadata,
      &pipeline->stages[PS5VK_PIPELINE_STAGE_PIXEL].metadata,
   };

   /* The user data each stage is programmed with before this draw. A shader
    * object's register tables hold no user-data registers, so a stage that
    * left them alone would read the previous draw's (HARDWARE_FINDINGS.md,
    * pid 117): the meta clear's vertex-buffer table would become the next
    * triangle's base vertex. */
   uint32_t user_data[PS5VK_PIPELINE_STAGE_COUNT][PS5VK_MAX_USER_DATA] = {{0}};
   uint32_t user_data_count[PS5VK_PIPELINE_STAGE_COUNT] = {0};

   /* The vertex-buffer table: one 16-byte record per binding the pipeline's
    * vertex input uses, naming the buffer vkCmdBindVertexBuffers bound and
    * the vertices this draw fetches. */
   uint32_t binding_count = 0;
   for (uint32_t binding = 0; binding < PS5VK_MAX_VERTEX_BINDINGS; binding++) {
      if (pipeline->vertex_bindings[binding].used)
         binding_count = binding + 1;
   }
   device->draw_vertex_record_count = binding_count;
   memset(device->draw_vertex_records, 0, sizeof(device->draw_vertex_records));
   device->draw_base_vertex_dword = UINT32_MAX;
   device->draw_base_vertex = 0;
   if (binding_count != 0) {
      const size_t table_bytes = binding_count * PS5VK_VERTEX_RECORD_WORDS * sizeof(uint32_t);
      uint32_t *const table =
         ps5vk_cmd_buffer_table(cmd_buffer, table_bytes, PS5VK_BUFFER_ALIGNMENT);
      if (!table)
         return;
      memset(table, 0, table_bytes);
      for (uint32_t binding = 0; binding < binding_count; binding++) {
         if (!pipeline->vertex_bindings[binding].used)
            continue;
         const struct ps5vk_vertex_buffer *const bound = &cmd_buffer->vertex_buffers[binding];
         if (bound->address == 0) {
            ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN, "vertex binding %u is not bound",
                                    binding);
            return;
         }
         uint32_t *const record = table + binding * PS5VK_VERTEX_RECORD_WORDS;
         record[0] = (uint32_t)bound->address;
         record[1] =
            (uint32_t)(bound->address >> 32) | (pipeline->vertex_bindings[binding].stride << 16);
         /* An indexed draw's table holds the records the bound buffer has,
          * not its index count; without a stride there is none to count, and
          * the draw's own count stays. A non-indexed draw fetches its first
          * vertex through its last, so a nonzero first vertex widens the
          * record to cover them; the value at first vertex zero is compared
          * against golden frames and must not change. */
         const uint32_t stride = pipeline->vertex_bindings[binding].stride;
         record[2] = stride == 0 ? vertex_count
                     : indexed != NULL
                        ? (uint32_t)MIN2(bound->size / stride, UINT32_MAX)
                     : first_vertex == 0
                        ? vertex_count
                        : (uint32_t)MIN2((uint64_t)first_vertex + vertex_count, UINT32_MAX);
         device->draw_vertex_records[binding] = record[2];
         record[3] = PS5VK_VERTEX_BUFFER_FLAGS;
      }
      ps5vk_cmd_buffer_flush_table(cmd_buffer, table, table_bytes);
      if (!metadata[PS5VK_PIPELINE_STAGE_VERTEX]->vertex_buffer_table_valid ||
          metadata[PS5VK_PIPELINE_STAGE_VERTEX]->vertex_buffer_table_user_data_dword >=
             PS5VK_MAX_USER_DATA) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "the vertex stage does not name its vertex-buffer table");
         return;
      }
      user_data[PS5VK_PIPELINE_STAGE_VERTEX]
               [metadata[PS5VK_PIPELINE_STAGE_VERTEX]->vertex_buffer_table_user_data_dword] =
         (uint32_t)(uintptr_t)table;
   }
   /* The base vertex and the LDS layout the vertex stage's ABI reads even when
    * it reads no buffer: the corner draws write them with no table at all. */
   if (metadata[PS5VK_PIPELINE_STAGE_VERTEX]->base_vertex_valid) {
      const uint32_t dword = metadata[PS5VK_PIPELINE_STAGE_VERTEX]->base_vertex_user_data_dword;
      user_data[PS5VK_PIPELINE_STAGE_VERTEX][dword] =
         indexed != NULL ? (uint32_t)indexed->vertex_offset : first_vertex;
      device->draw_base_vertex_dword = dword;
      device->draw_base_vertex = user_data[PS5VK_PIPELINE_STAGE_VERTEX][dword];
   }
   if (metadata[PS5VK_PIPELINE_STAGE_VERTEX]->ngg_lds_layout_valid)
      user_data[PS5VK_PIPELINE_STAGE_VERTEX]
               [metadata[PS5VK_PIPELINE_STAGE_VERTEX]->ngg_lds_layout_user_data_dword] =
         metadata[PS5VK_PIPELINE_STAGE_VERTEX]->ngg_lds_layout;

   const VkShaderStageFlags stage_bits[PS5VK_PIPELINE_STAGE_COUNT] = {
      VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
   uint32_t rendered = 0;
   if (!ps5vk_cmd_buffer_shader_resources(cmd_buffer, pipeline, metadata, stage_bits,
                                          PS5VK_PIPELINE_STAGE_COUNT, user_data, &rendered))
      return;
   const bool colour_barrier = (rendered & PS5VK_RENDERED_COLOUR) != 0;
   /* pcsx2-vk (PS5VK_WAR_BARRIER): whether this draw renders into an image a
    * draw since the GPU last drained sampled. Its colour or depth writes could
    * otherwise land before that draw's texture fetches have read the image
    * (ps5vk_private.h, sampled_images), so it drains first, as a draw that
    * samples a rendered image does below. */
   bool war = false;
   if (device->war_barrier && !device->war_off) {
      for (uint32_t at = 0; at < cmd_buffer->rendering_target_count && !war; at++)
         war = ps5vk_cmd_buffer_sampled_earlier(
            cmd_buffer, (uint64_t)(uintptr_t)cmd_buffer->rendering_targets[at]);
   }

   /* How many dwords each stage is programmed with: the compiler's count. */
   for (uint32_t s = 0; s < PS5VK_PIPELINE_STAGE_COUNT; s++) {
      if (metadata[s]->user_sgpr_count > PS5VK_MAX_USER_DATA) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "the stage reads %u user-data dwords, more than the %u this driver "
                                 "programs",
                                 metadata[s]->user_sgpr_count, PS5VK_MAX_USER_DATA);
         return;
      }
      user_data_count[s] = metadata[s]->user_sgpr_count;
   }

   /* The depth registers and the depth-control word join the table only when the
    * rendering has a depth attachment, so every draw without one records exactly
    * the words it recorded before Phase C5 (Phase C5). */
   /* pcsx2-vk: with full state (ps5vk_private.h) a draw without one programs
    * the null depth surface instead, so no earlier rendering's depth target
    * stays bound under a colour-only rendering. */
   const bool full_state = device->full_state;
   const uint32_t depth_count =
      cmd_buffer->depth_bound ? PS5VK_DEPTH_REGISTER_COUNT + 1u
      : full_state            ? PS5VK_NULL_DEPTH_COUNT
                              : 0u;
   /* A draw whose pipeline tests stencil adds the three stencil state registers
    * right after the depth control word. A pipeline that does not test stencil
    * records exactly the words it recorded before round 12, and the words are
    * the bound attachment's own: a stencil test with no stencil plane bound is
    * what the pipeline's validation refuses before a draw is recorded. */
   const uint32_t stencil_count = cmd_buffer->stencil_bound && dynamic->ds.stencil.test_enable
                                     ? PS5VK_STENCIL_REGISTER_COUNT
                                     : 0u;
   /* A pipeline that writes no colour zeroes the masks after every other record
    * has set them: the linked context and the viewport registers carry RGBA
    * (Phase C5; vk_meta's depth clear is the pipeline that asks for none). */
   /* CB_TARGET_MASK (0x08e) and CB_SHADER_MASK (0x08f) carry one *per-target*
    * nibble each: TARGETn_ENABLE and OUTPUTn_ENABLE, four bits at 4n
    * (R_028238/R_02823C). The viewport block below programs 0xf, which enables
    * target 0's RGBA and nothing for the other targets -- the single-attachment
    * default -- so a rendering into more than one attachment has to override both
    * words with every attachment's own mask. Programming attachment 0's mask for a
    * two-attachment rendering masks the second target's writes off in hardware
    * whatever its address is, which is what the console read as attachment 1
    * holding zero through both the draw and vk_meta's clear (that clear is a draw
    * through these registers too). The vkQuake port project named the register.
    * zero mask_count means the default word already says it.
    *
    * pcsx2-vk: CB_TARGET_MASK takes the pipeline's write masks as they stand --
    * any channels, per attachment -- and CB_SHADER_MASK the components the pixel
    * stage exports for the targets those masks enable (pipeline->cb_shader_mask),
    * not the masks themselves: a blend may read a source alpha whose write is
    * masked off. For every mask drawn before -- none, or whole RGBA targets --
    * the two words are the ones they always were. */
   const uint32_t mask_count = pipeline->colour_write_mask == 0xfu ? 0u : 2u;
   /* A four-sample rendering's rasterizer registers come right after the colour
    * target's, so a one-sample draw records exactly the words it recorded before
    * Phase C8. */
   const uint32_t msaa_count = cmd_buffer->multisample_count;
   /* A blending pipeline's CB_BLEND0_CONTROL and CB_COLOR_CONTROL go at the end
    * of the table, after the write masks, and CB_BLEND_RED/GREEN/BLUE/ALPHA
    * follow when its state reads the blend constants: every draw that does not
    * blend, and every blending draw whose factors are not constants, records
    * exactly the words it recorded before. */
   const uint32_t blend_constant_count =
      pipeline->blend_uses_constants ? PS5VK_BLEND_CONSTANT_COUNT : 0u;
   /* pcsx2-vk: with full state every draw records the two words, a pipeline
    * that does not blend with blending off, so it no longer blends with the
    * previous blending draw's factors (ps5vk_private.h). */
   const bool blend_recorded = pipeline->blend_control != 0 || full_state;
   const uint32_t blend_count = (blend_recorded ? PS5VK_BLEND_REGISTER_COUNT : 0u) +
                                blend_constant_count;
   /* R1's rasterization words go behind everything else, and only the state a
    * pipeline asks for: a draw that culls nothing, discards nothing and biases
    * nothing records exactly the words it recorded before R1. A depth-biased
    * pipeline's six PA_SU_POLY_OFFSET_* words follow, in the block's own order
    * (the format word, then the clamp, the front scale and offset and the back
    * pair), and only when the rendering bound a depth attachment: with none the
    * bias is inert and the words would be the only thing asking for a depth
    * format the draw does not have. */
   const uint32_t depth_bias_count =
      depth_bias && cmd_buffer->depth_bound ? PS5VK_POLY_OFFSET_COUNT : 0u;
   const uint32_t line_count = pipeline->line_rasterizer ? PS5VK_LINE_REGISTER_COUNT : 0u;
   /* A line's rasterizer word is recorded even when it is 0: the pipeline
    * cleared its cull bits (ps5vk_pipeline.c), and a table without the word
    * would leave an earlier culling draw's in the register. */
   const bool rasterizer_recorded =
      rasterizer_word != 0 || pipeline->line_rasterizer || full_state;
   const uint32_t raster_count = (rasterizer_recorded ? 1u : 0u) +
                                 (pipeline->discard_rasterizer ? 1u : 0u) + depth_bias_count +
                                 line_count;
   /* One row of target registers per colour attachment the rendering declared:
    * together with the copy below, this is the arithmetic R6's heap corruption
    * lived in, so the reservation and the copy read the same number
    * (cmd_buffer->colour_attachment_count, set by begin-rendering). */
   const uint32_t target_words =
      cmd_buffer->colour_attachment_count * PS5VK_TARGET_REGISTER_COUNT;
   const uint32_t fixed = target_words + msaa_count + depth_count + stencil_count +
                          PS5VK_VIEWPORT_REGISTER_COUNT;
   const uint32_t cx_count = fixed + PS5VK_STAGE_CONTEXT_RECORDS + vertex->cx_count +
                             pixel->cx_count + mask_count + blend_count + raster_count;
   const uint32_t sh_count = vertex->sh_count + pixel->sh_count;
   struct ps5vk_agc_register *const cx =
      ps5vk_cmd_buffer_table(cmd_buffer, cx_count * sizeof(*cx), 8);
   struct ps5vk_agc_register *const sh =
      cx ? ps5vk_cmd_buffer_table(cmd_buffer, sh_count * sizeof(*sh), 8) : NULL;
   if (!cx || !sh)
      return;

   /* One attachment's row: `fixed` reserves PS5VK_TARGET_REGISTER_COUNT records
    * above, and the memcpy's size has to be the row's, not the table's -- with a
    * row per target, sizeof(cmd_buffer->target_registers) is four rows and would
    * write three of them past what this stream reserved (the arithmetic R6's heap
    * corruption lived in). The draw's loop over the rendering's attachments is
    * what multiplies the reservation and this copy together. */
   memcpy(cx, cmd_buffer->target_registers, target_words * sizeof(*cx));
   if (msaa_count != 0)
      memcpy(cx + target_words, cmd_buffer->multisample_registers, msaa_count * sizeof(*cx));
   if (cmd_buffer->depth_bound) {
      memcpy(cx + target_words + msaa_count, cmd_buffer->depth_registers,
             sizeof(cmd_buffer->depth_registers));
      cx[target_words + msaa_count + PS5VK_DEPTH_REGISTER_COUNT] =
         (struct ps5vk_agc_register){.offset = PS5VK_DEPTH_CONTROL_REGISTER,
                                     .value = ps5vk_depth_control(dynamic,
                                                                  cmd_buffer->stencil_bound)};
      if (stencil_count != 0)
         ps5vk_stencil_registers(dynamic, cx + target_words + msaa_count + depth_count);
   } else if (full_state) {
      /* pcsx2-vk: the null depth surface (PS5VK_NULL_DEPTH_COUNT records).
       * NUM_SAMPLES follows the rendering's sample count, as RADV keeps it. */
      struct ps5vk_agc_register *const null_depth = cx + target_words + msaa_count;
      null_depth[0] = (struct ps5vk_agc_register){
         .offset = PS5VK_Z_INFO_REGISTER,
         .value = cmd_buffer->multisample_count != 0 ? (2u << 2) : 0u};
      null_depth[1] = (struct ps5vk_agc_register){.offset = PS5VK_STENCIL_INFO_REGISTER, .value = 0};
      null_depth[2] = (struct ps5vk_agc_register){.offset = PS5VK_DEPTH_CONTROL_REGISTER, .value = 0};
   }
   const VkRect2D scissor = ps5vk_draw_scissor(cmd_buffer, &dynamic->vp.scissors[0]);
   ps5vk_viewport_registers(&dynamic->vp.viewports[0], &scissor,
                            cx + target_words + msaa_count + depth_count + stencil_count);
   memcpy(cx + fixed, stage + shaders->context_offset,
          PS5VK_STAGE_CONTEXT_RECORDS * sizeof(*cx));
   memcpy(cx + fixed + PS5VK_STAGE_CONTEXT_RECORDS, vertex->cx, vertex->cx_count * sizeof(*cx));
   memcpy(cx + fixed + PS5VK_STAGE_CONTEXT_RECORDS + vertex->cx_count, pixel->cx,
          pixel->cx_count * sizeof(*cx));
   if (mask_count != 0) {
      struct ps5vk_agc_register *const masks =
         cx + fixed + PS5VK_STAGE_CONTEXT_RECORDS + vertex->cx_count + pixel->cx_count;
      masks[0] = (struct ps5vk_agc_register){.offset = 0x08e,
                                             .value = pipeline->colour_write_mask};
      masks[1] = (struct ps5vk_agc_register){.offset = 0x08f,
                                             .value = pipeline->cb_shader_mask};
   }
   if (blend_count != 0) {
      struct ps5vk_agc_register *const blend =
         cx + fixed + PS5VK_STAGE_CONTEXT_RECORDS + vertex->cx_count + pixel->cx_count + mask_count;
      blend[0] = (struct ps5vk_agc_register){
         .offset = PS5VK_BLEND_CONTROL_REGISTER,
         .value = pipeline->blend_control != 0 ? pipeline->blend_control
                                               : PS5VK_BLEND_DISABLED_WORD};
      blend[1] = (struct ps5vk_agc_register){.offset = PS5VK_COLOR_CONTROL_REGISTER,
                                             .value = PS5VK_COLOR_CONTROL_WORD};
      /* The command buffer's blend constants, as the registers hold them (the
       * float's bits): the bound pipeline's own, or vkCmdSetBlendConstants'
       * for a pipeline that declares them dynamic (ps5vk_pipeline.c,
       * ps5vk_pipeline_dynamic_state). */
      for (uint32_t index = 0; index < blend_constant_count; index++) {
         uint32_t bits = 0;
         memcpy(&bits, &dynamic->cb.blend_constants[index], sizeof(bits));
         blend[PS5VK_BLEND_REGISTER_COUNT + index] =
            (struct ps5vk_agc_register){.offset = (uint16_t)(PS5VK_BLEND_CONSTANT_REGISTER + index),
                                        .value = bits};
      }
   }
   if (raster_count != 0) {
      struct ps5vk_agc_register *raster =
         cx + fixed + PS5VK_STAGE_CONTEXT_RECORDS + vertex->cx_count + pixel->cx_count +
         mask_count + blend_count;
      if (rasterizer_recorded)
         *raster++ = (struct ps5vk_agc_register){.offset = PS5VK_RASTERIZER_REGISTER,
                                                 .value = rasterizer_word};
      if (pipeline->discard_rasterizer)
         *raster++ = (struct ps5vk_agc_register){.offset = PS5VK_CLIP_CONTROL_REGISTER,
                                                 .value = PS5VK_CLIP_CONTROL_DISCARD};
      if (depth_bias_count != 0) {
         /* Vulkan's one bias is the front face's and the back face's alike, as
          * ps5-opengl's block writes it: the back pair mirrors the front's. */
         const uint32_t words[PS5VK_POLY_OFFSET_COUNT] = {
            PS5VK_POLY_OFFSET_DB_FMT_D32F,
            bias_clamp_word,
            bias_scale_word,
            bias_offset_word,
            bias_scale_word,
            bias_offset_word,
         };
         for (uint32_t index = 0; index < PS5VK_POLY_OFFSET_COUNT; index++)
            *raster++ = (struct ps5vk_agc_register){
               .offset = (uint16_t)(PS5VK_POLY_OFFSET_DB_FMT_REGISTER + index),
               .value = words[index]};
      }
      if (line_count != 0) {
         *raster++ = (struct ps5vk_agc_register){.offset = PS5VK_GS_OUT_PRIM_TYPE_REGISTER,
                                                 .value = PS5VK_GS_OUT_PRIM_LINESTRIP};
         *raster++ = (struct ps5vk_agc_register){.offset = PS5VK_LINE_WIDTH_REGISTER,
                                                 .value = PS5VK_LINE_WIDTH_ONE};
         *raster++ = (struct ps5vk_agc_register){.offset = PS5VK_LINE_CONTROL_REGISTER,
                                                 .value = PS5VK_LINE_CONTROL_NON_STRICT};
      }
   }
   memcpy(sh, vertex->sh, vertex->sh_count * sizeof(*sh));
   memcpy(sh + vertex->sh_count, pixel->sh, pixel->sh_count * sizeof(*sh));
   /* pcsx2-vk (vk-285-58): the two tables are flushed once the draw has decided
    * which of their records it loads (reg_cache, below). */

   /* Vulkan 1.0's robustBufferAccess (V0-robust): a draw whose count reaches
    * past the bound index buffer fetches no index outside it, so the count is
    * clamped to the indices the binding covers. Every frame before that probe
    * draws inside its bound, where the clamp changes nothing. */
   const uint32_t index_bytes = cmd_buffer->index_buffer.type == VK_INDEX_TYPE_UINT32
                                   ? sizeof(uint32_t) : sizeof(uint16_t);
   uint32_t draw_count = indexed != NULL ? indexed->index_count : vertex_count;
   if (indexed != NULL && cmd_buffer->index_buffer.size != 0) {
      const uint64_t bound = cmd_buffer->index_buffer.size / index_bytes;
      const uint64_t covers =
         bound > indexed->first_index ? bound - indexed->first_index : 0;
      if (draw_count > covers)
         draw_count = (uint32_t)covers;
   }
   /* A count the bound covers none of draws nothing. */
   if (draw_count == 0)
      return;
   /* An indexed draw names the index buffer the application bound; a binding
    * that never happened leaves address 0. Core UINT16 and UINT32 indices
    * use their own element width for bounds, offsets and the size packet. */
   if (indexed != NULL) {
      if (cmd_buffer->index_buffer.address == 0) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "an indexed draw needs an index buffer");
         return;
      }
      if (cmd_buffer->index_buffer.type != VK_INDEX_TYPE_UINT16 &&
          cmd_buffer->index_buffer.type != VK_INDEX_TYPE_UINT32) {
         ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                                 "index type %u is not a supported UINT16 or UINT32 type",
                                 (unsigned)cmd_buffer->index_buffer.type);
         return;
      }
   }

   /* pcsx2-vk (vk-285-58): room for the context records as direct packets
    * (reg_direct) on top of the packets every draw records. */
   uint32_t words[PS5VK_DRAW_MAX_WORDS + PS5VK_DRAW_DIRECT_WORDS];
   struct ps5vk_agc_command_buffer command = {
      .bottom = words,
      .top = words + ARRAY_SIZE(words),
      .up = words,
      .down = words + ARRAY_SIZE(words),
      .callback = (uintptr_t)ps5vk_agc_out_of_space,
   };
   /* A draw that samples a target an earlier draw in this command buffer
    * rendered into splits the submission where it starts, so the queue submits
    * the words before it, waits for the step's colour flush to complete, and
    * only then runs this draw (ps5vk_cmd_buffer_split, ps5vk_queue.c): the
    * barrier below flushes the colour buffers, but a flush is not a wait, and
    * without the wait the draws behind it fetch the image's most recently
    * written rows before they have drained (docs/M5_PHASE_C.md, C4). */
   /* pcsx2-vk: a depth image sampled after this command buffer rendered it
    * splits the same way, with the depth block's caches flushed in front of the
    * split (ps5vk_cmd_buffer_split): the queue's end-of-step barrier is the
    * colour one. */
   /* pcsx2-vk: a colour image alone can take the in-stream barrier instead of
    * the split (PS5VK_GPU_BARRIER_*, ps5vk_cmd_buffer_gpu_barrier): the draw's
    * words start with a RELEASE_MEM that writes a fence value once the colour
    * flush has completed and a wait for it, in place of the barrier packet. */
   /* pcsx2-vk (vk-285-70): a depth image takes the in-stream barrier too, with
    * the event that flushes the depth block (ps5vk_private.h, depth_sample_gpu). */
   uint32_t gpu_barrier = 0;
   bool depth_barrier = false;
   if (rendered != 0 || war) {
      if ((rendered & PS5VK_RENDERED_DEPTH) == 0)
         gpu_barrier = ps5vk_cmd_buffer_gpu_barrier(cmd_buffer);
      else if ((gpu_barrier = ps5vk_cmd_buffer_gpu_barrier_depth(cmd_buffer)) != 0)
         depth_barrier = true;
      if (gpu_barrier == 0 &&
          !ps5vk_cmd_buffer_split(cmd_buffer, (rendered & PS5VK_RENDERED_DEPTH) != 0,
                                  (rendered & PS5VK_RENDERED_DEPTH) != 0 ? PS5VK_SPLIT_SAMPLE_DEPTH
                                  : rendered != 0                        ? PS5VK_SPLIT_SAMPLE_COLOUR
                                                                         : PS5VK_SPLIT_WAR))
         return;
      if (rendered == 0)
         device->war_drains++;
      ps5vk_cmd_buffer_mark_rendering(cmd_buffer);
   }
   /* pcsx2-vk: this draw's samples join the write-after-read list after the
    * drain in front of it (ps5vk_private.h, sampled_images). */
   ps5vk_cmd_buffer_note_draw_samples(cmd_buffer);
   /* pcsx2-vk (vk-285-61): the GPU trace's start, at a traced recording's
    * first draw. */
   if (!cmd_buffer->trace_started && device->gpu_trace_on && device->gpu_fence.address != NULL) {
      ps5vk_encode_trace_timestamp(command.up, device->gpu_fence.address, PS5VK_TRACE_START);
      command.up += PS5VK_TRACE_WORDS;
      cmd_buffer->trace_started = true;
   }
   if (gpu_barrier != 0) {
      assert(colour_barrier || war || depth_barrier);
      if (depth_barrier)
         ps5vk_encode_gpu_barrier_event(command.up, (uint64_t)(uintptr_t)device->gpu_fence.address,
                                        gpu_barrier, device->barrier_poll, device->barrier_me,
                                        PS5VK_CACHE_FLUSH_AND_INV_TS_EVENT);
      else
         ps5vk_encode_gpu_barrier(command.up, (uint64_t)(uintptr_t)device->gpu_fence.address,
                                  gpu_barrier, device->barrier_poll, device->barrier_me);
      command.up += PS5VK_GPU_BARRIER_WORDS;
      /* pcsx2-vk (vk-285-61): and when each barrier's wait passed. */
      if (cmd_buffer->trace_started &&
          PS5VK_TRACE_FIRST_BARRIER + cmd_buffer->trace_barriers < PS5VK_TRACE_SLOTS) {
         ps5vk_encode_trace_timestamp(command.up, device->gpu_fence.address,
                                      PS5VK_TRACE_FIRST_BARRIER + cmd_buffer->trace_barriers++);
         command.up += PS5VK_TRACE_WORDS;
      }
   }
   /* pcsx2-vk (vk-285-58, reg_cache): the records this draw loads. With the
    * cache on, a record that leaves its register as this recording last
    * programmed it stays out of the load, and a load with nothing left in it
    * is not recorded. The shadow is only good for words that follow the last
    * draw that updated it directly: anything recorded in between -- a split
    * or a copy (a new step, which the queue submits as a DCB of its own), a
    * depth reset, a display wait, a dispatch, a query -- leaves every register
    * unknown again. */
   const struct ps5vk_agc_register *const uniforms =
      (const struct ps5vk_agc_register *)(stage + shaders->uniform_offset);
   struct ps5vk_reg_shadow *const shadow = &cmd_buffer->reg_shadow;
   const bool reg_cache = device->reg_cache;
   const bool reg_direct = device->reg_direct;
   struct ps5vk_agc_register *cx_load = cx;
   uint32_t cx_load_count = cx_count;
   const struct ps5vk_agc_register *sh_load = sh;
   uint32_t sh_load_count = sh_count;
   bool uc_load = true;
   if (reg_cache) {
      const uint32_t words_now =
         (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t);
      const uint32_t copies_now =
         util_dynarray_num_elements(&cmd_buffer->copies, struct ps5vk_memory_copy);
      if (words_now != shadow->words_end || copies_now != shadow->copies_end)
         ps5vk_reg_shadow_forget(shadow);
      if (++shadow->stamp == 0) {
         memset(shadow->cx_stamp, 0, sizeof(shadow->cx_stamp));
         memset(shadow->sh_stamp, 0, sizeof(shadow->sh_stamp));
         shadow->stamp = 1;
      }
      const uint32_t cx_first = ps5vk_reg_filter(cx, cx_count, shadow->cx, shadow->cx_known,
                                                 shadow->cx_stamp, shadow->stamp);
      cx_load = cx + cx_first;
      cx_load_count = cx_count - cx_first;
      const uint32_t sh_first = ps5vk_reg_filter(sh, sh_count, shadow->sh, shadow->sh_known,
                                                 shadow->sh_stamp, shadow->stamp);
      sh_load = sh + sh_first;
      sh_load_count = sh_count - sh_first;
      if (shadow->uc_known && memcmp(shadow->uc, uniforms, sizeof(shadow->uc)) == 0) {
         uc_load = false;
      } else {
         memcpy(shadow->uc, uniforms, sizeof(shadow->uc));
         shadow->uc_known = true;
      }
   }
   device->reg_draws++;
   device->reg_cx_in += cx_count;
   device->reg_sh_in += sh_count;
   device->reg_uc_in += PS5VK_STAGE_UNIFORM_RECORDS;
   /* The order the recorded streams use: the three register tables, both
    * stages' user data, then the draw. */
   bool encoded =
      !colour_barrier || gpu_barrier != 0 ||
      sceAgcCbReleaseMem(&command, PS5VK_COLOUR_BARRIER_EVENT, PS5VK_COLOUR_BARRIER_CONTROL, 1,
                         0, NULL, 0, 0, 0, 1, 0, 0) != NULL;
   /* pcsx2-vk (vk-285-58, reg_direct): the context records in the draw's own
    * words, where the load would stand, ordered by register so neighbours
    * share a packet (a stable sort: two records of one register keep their
    * order). A table too long for the room left loads as before. */
   if (encoded && reg_direct && cx_load_count != 0) {
      ps5vk_reg_sort(cx_load, cx_load_count);
      uint32_t *const end = ps5vk_reg_emit_context(command.up, command.down - PS5VK_DRAW_MAX_WORDS,
                                                   cx_load, cx_load_count);
      if (end != NULL) {
         device->reg_direct_words += (uint64_t)(end - command.up);
         device->reg_cx_out += cx_load_count;
         command.up = end;
         cx_load_count = 0;
      }
   }
   if (encoded && cx_load_count != 0) {
      ps5vk_cmd_buffer_flush_table(cmd_buffer, cx_load, cx_load_count * sizeof(*cx_load));
      encoded = sceAgcDcbSetCxRegistersIndirect(&command, cx_load, cx_load_count) != NULL;
      device->reg_cx_out += cx_load_count;
      device->reg_loads++;
   }
   if (encoded && uc_load) {
      encoded = sceAgcDcbSetUcRegistersIndirect(&command, uniforms, PS5VK_STAGE_UNIFORM_RECORDS) !=
                NULL;
      device->reg_uc_out += PS5VK_STAGE_UNIFORM_RECORDS;
      device->reg_loads++;
   }
   if (encoded && sh_load_count != 0) {
      ps5vk_cmd_buffer_flush_table(cmd_buffer, sh_load, sh_load_count * sizeof(*sh_load));
      encoded = sceAgcDcbSetShRegistersIndirect(&command, sh_load, sh_load_count) != NULL;
      device->reg_sh_out += sh_load_count;
      device->reg_loads++;
   }
   for (uint32_t s = 0; encoded && s < PS5VK_PIPELINE_STAGE_COUNT; s++) {
      if (user_data_count[s] == 0)
         continue;
      const uint32_t offset = s == PS5VK_PIPELINE_STAGE_VERTEX ? PS5VK_VERTEX_USER_DATA_OFFSET
                                                               : PS5VK_PIXEL_USER_DATA_OFFSET;
      encoded = sceAgcCbSetShRegisterRangeDirect(&command, offset, user_data[s],
                                                 user_data_count[s]) != NULL;
      /* pcsx2-vk (vk-285-58): the user data are SH registers too, and the
       * shadow holds what they are now. */
      if (reg_cache) {
         for (uint32_t i = 0; i < user_data_count[s]; i++) {
            const uint32_t at = offset + i;
            if (at >= PS5VK_REG_SHADOW_COUNT)
               break;
            shadow->sh[at] = user_data[s][i];
            shadow->sh_known[at >> 6] |= UINT64_C(1) << (at & 63u);
         }
      }
   }
   /* An instanced draw asks the hardware for the count with the AGC library's
    * own packet and puts it back to one after the draw, which is what
    * ps5-opengl's runtime does around one (ps5_agc_set_instances, Phase C2's
    * instancing probe). The count has to be the packet immediately before the
    * draw, because it is the draw that reads it: a count programmed earlier is
    * overwritten by the reset the draw before it left behind, which is what
    * console run 17 did -- three instances asked for, one drawn
    * (docs/M5_PHASE_C.md). */
   if (instance_count != 1 && encoded &&
       sceAgcDcbSetNumInstances(&command, instance_count) == NULL)
      encoded = false;
   if (indexed == NULL) {
      encoded = encoded && sceAgcDcbDrawIndexAuto(&command, draw_count, PS5VK_DRAW_AUTO_INDEX);
   } else {
      /* firstIndex is in elements, while INDEX_BASE names a byte address. */
      const uint64_t index_address =
         cmd_buffer->index_buffer.address + (uint64_t)indexed->first_index * index_bytes;
      /* Each draw writes its index size: another recording may have used a
       * different width. Then INDEX_BASE, INDEX_BUFFER_SIZE and DRAW_INDEX_2
       * (golden/runner/m3-vertex-1.json). */
      encoded = encoded &&
                sceAgcDcbSetIndexSize(&command, index_bytes == 4 ? 1 : 0, 0) != NULL &&
                sceAgcDcbSetIndexBuffer(&command, (void *)(uintptr_t)index_address) != NULL &&
                sceAgcDcbSetIndexCount(&command, draw_count) != NULL &&
                sceAgcDcbDrawIndex(&command, draw_count,
                                   (void *)(uintptr_t)index_address, 0) != NULL;
   }
   /* The draw has read the count; the next draw runs one instance unless it
    * asks for its own. */
   if (instance_count != 1 && encoded && sceAgcDcbSetNumInstances(&command, 1) == NULL)
      encoded = false;
   /* pcsx2-vk: the GPU breadcrumb (ps5vk_private.h): this draw's serial lands in
    * the device's breadcrumb word once the draw has completed. */
   if (encoded && device->breadcrumbs.address != NULL && device->breadcrumbs_on) {
      const uint32_t serial = ++device->breadcrumb_serial;
      encoded = sceAgcCbReleaseMem(&command, PS5VK_BREADCRUMB_EVENT, PS5VK_BREADCRUMB_CONTROL, 0, 0,
                                   device->breadcrumbs.address, 1, serial, 0, 0, 0, 0) != NULL;
   }
   const uint32_t draw_words =
      encoded ? (uint32_t)(command.up - command.bottom) : 0;
   if (!encoded || draw_words > ARRAY_SIZE(words)) {
      ps5vk_reg_shadow_forget(shadow);
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "the AGC helpers did not encode the draw in %u words",
                              (unsigned)ARRAY_SIZE(words));
      return;
   }
   uint32_t *const recorded = util_dynarray_grow(&cmd_buffer->words, uint32_t, draw_words);
   if (!recorded) {
      ps5vk_reg_shadow_forget(shadow);
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_OUT_OF_HOST_MEMORY, "no memory for a draw");
      return;
   }
   memcpy(recorded, words, draw_words * sizeof(*words));
   /* pcsx2-vk (vk-285-58, reg_cache): the shadow now holds what the registers
    * hold after this draw's words. */
   if (reg_cache) {
      shadow->words_end = (uint32_t)util_dynarray_num_elements(&cmd_buffer->words, uint32_t);
      shadow->copies_end = util_dynarray_num_elements(&cmd_buffer->copies, struct ps5vk_memory_copy);
   }
}

/* A non-indexed draw: the DRAW_INDEX_AUTO the recorded frames use. */
VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount,
              uint32_t firstVertex, uint32_t firstInstance)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   ps5vk_cmd_draw(cmd_buffer, vertexCount, instanceCount, firstVertex, firstInstance, NULL);
}

/* The base vertex is what the vertex stage's ABI reads (ps5vk_cmd_draw), so a
 * vertex offset other than 0 is refused there until a runner probe records
 * one (docs/M5_REFERENCE.md, C2). */
VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount, uint32_t instanceCount,
                     uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   const struct ps5vk_indexed_draw indexed = {indexCount, firstIndex, vertexOffset};
   ps5vk_cmd_draw(cmd_buffer, indexCount, instanceCount, (uint32_t)vertexOffset, firstInstance,
                  &indexed);
}

/* vkCmdBindIndexBuffer and vkCmdBindIndexBuffer2KHR reach this through the
 * runtime's common implementations, which turn the buffer, offset and size
 * into the address range the draw's INDEX_BASE packet needs; a NULL buffer
 * gives address 0, which ps5vk_cmd_draw refuses. */
VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdBindIndexBuffer3KHR(VkCommandBuffer commandBuffer, const VkBindIndexBuffer3InfoKHR *pInfo)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   if (vk_command_buffer_has_error(&cmd_buffer->vk))
      return;
   cmd_buffer->index_buffer.address = pInfo->addressRange.address;
   cmd_buffer->index_buffer.size = pInfo->addressRange.size;
   cmd_buffer->index_buffer.type = pInfo->indexType;
}

/* Mesa's vk_meta draws the colour clears this driver cannot encode itself
 * (docs/M5_PHASE_C.md, C1b). It builds its rectangle vertex buffer through the
 * driver: the buffer is created by vk_meta_create_buffer, and this gives it
 * the address and the mapping it writes the vertices into. The command
 * buffer's GPU-visible chunks already are CPU- and GPU-visible memory that
 * lives until the command buffer is reset, which is what a meta draw needs. */
static VkResult
ps5vk_meta_bind_map_buffer(struct vk_command_buffer *cmd, struct vk_meta_device *meta,
                           VkBuffer _buffer, void **map_out)
{
   struct ps5vk_cmd_buffer *const cmd_buffer =
      container_of(cmd, struct ps5vk_cmd_buffer, vk);
   VK_FROM_HANDLE(ps5vk_buffer, buffer, _buffer);
   (void)meta;

   void *const map =
      ps5vk_cmd_buffer_table(cmd_buffer, buffer->vk.size, PS5VK_BUFFER_ALIGNMENT);
   if (!map)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   buffer->vk.device_address = (uint64_t)(uintptr_t)map;
   assert(ps5vk_gpu_range_valid(buffer->vk.device_address, buffer->vk.size));
   *map_out = map;
   return VK_SUCCESS;
}

VkResult
ps5vk_meta_init(struct ps5vk_device *device)
{
   VkResult result = vk_meta_device_init(&device->vk, &device->meta);
   if (result != VK_SUCCESS)
      return result;
   /* The flags C1b question 2 settled: vk_meta supplies the rectangle vertex
    * shader and its vertex input, and this driver has no geometry stage, no
    * stencil export and no layered rendering to give it. */
   device->meta.use_rect_list_pipeline = true;
   device->meta.use_gs_for_layer = false;
   device->meta.use_stencil_export = false;
   device->meta.use_layered_rendering = false;
   device->meta.cmd_bind_map_buffer = ps5vk_meta_bind_map_buffer;
   /* Three quarters of a table chunk: vk_meta_draw_rects divides this by the
    * 72 bytes a rectangle's vertices need but writes 96, so a smaller limit
    * would let one batch outgrow the chunk it suballocates from. */
   device->meta.max_bind_map_buffer_size_B = PS5VK_TABLE_CHUNK_BYTES / 4 * 3;
   device->meta_initialized = true;
   return VK_SUCCESS;
}

void
ps5vk_meta_finish(struct ps5vk_device *device)
{
   if (!device->meta_initialized)
      return;
   vk_meta_device_finish(&device->vk, &device->meta);
   device->meta_initialized = false;
}

/* Mesa's common viewport and scissor commands write into the command buffer's
 * dynamic state, which the draw reads, so the driver adds nothing to them. */
VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdSetViewport(VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount,
                     const VkViewport *pViewports)
{
   vk_common_CmdSetViewport(commandBuffer, firstViewport, viewportCount, pViewports);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdSetScissor(VkCommandBuffer commandBuffer, uint32_t firstScissor, uint32_t scissorCount,
                    const VkRect2D *pScissors)
{
   vk_common_CmdSetScissor(commandBuffer, firstScissor, scissorCount, pScissors);
}

/* Records one binding of a vertex-buffer bind: the address a draw's
 * vertex-buffer table names, and the bytes of it that exist. */
static void
ps5vk_cmd_bind_vertex_buffer(struct ps5vk_cmd_buffer *cmd_buffer, uint32_t binding,
                             VkBuffer _buffer, VkDeviceSize offset, VkDeviceSize size)
{
   VK_FROM_HANDLE(ps5vk_buffer, buffer, _buffer);
   if (binding >= PS5VK_MAX_VERTEX_BINDINGS) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "vertex binding %u is beyond the %u this driver supports", binding,
                              PS5VK_MAX_VERTEX_BINDINGS);
      return;
   }
   if (!buffer) {
      cmd_buffer->vertex_buffers[binding] = (struct ps5vk_vertex_buffer){0};
      return;
   }
   assert(offset <= buffer->vk.size);
   const VkDeviceSize bytes =
      size == VK_WHOLE_SIZE ? buffer->vk.size - offset : MIN2(size, buffer->vk.size - offset);
   cmd_buffer->vertex_buffers[binding] =
      (struct ps5vk_vertex_buffer){buffer->vk.device_address + offset, bytes};
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdBindVertexBuffers(VkCommandBuffer commandBuffer, uint32_t firstBinding,
                           uint32_t bindingCount, const VkBuffer *pBuffers,
                           const VkDeviceSize *pOffsets)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   if (vk_command_buffer_has_error(&cmd_buffer->vk))
      return;
   for (uint32_t i = 0; i < bindingCount; i++)
      ps5vk_cmd_bind_vertex_buffer(cmd_buffer, firstBinding + i, pBuffers[i],
                                   pOffsets ? pOffsets[i] : 0, VK_WHOLE_SIZE);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdBindVertexBuffers2(VkCommandBuffer commandBuffer, uint32_t firstBinding,
                            uint32_t bindingCount, const VkBuffer *pBuffers,
                            const VkDeviceSize *pOffsets, const VkDeviceSize *pSizes,
                            const VkDeviceSize *pStrides)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   (void)pStrides;
   if (vk_command_buffer_has_error(&cmd_buffer->vk))
      return;
   for (uint32_t i = 0; i < bindingCount; i++)
      ps5vk_cmd_bind_vertex_buffer(cmd_buffer, firstBinding + i, pBuffers[i],
                                   pOffsets ? pOffsets[i] : 0,
                                   pSizes ? pSizes[i] : VK_WHOLE_SIZE);
}

/* Push constants are not a register write here: the draw copies these bytes
 * into a uniform buffer whose descriptor it puts in the set-0 table
 * (docs/M5_PHASE_C.md, C1b question 1). Recording them is therefore a memcpy,
 * and a stage that reads them is one the NIR rewrite gave the reserved
 * binding to. */
static void
ps5vk_cmd_push_constants(struct ps5vk_cmd_buffer *cmd_buffer, uint32_t offset, uint32_t size,
                         const void *values)
{
   if (vk_command_buffer_has_error(&cmd_buffer->vk) || size == 0)
      return;
   if (offset + size > PS5VK_MAX_PUSH_CONSTANT_BYTES) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "push constants at offset %u for %u bytes exceed the %u this driver "
                              "supports",
                              offset, size, PS5VK_MAX_PUSH_CONSTANT_BYTES);
      return;
   }
   memcpy(cmd_buffer->push_constants + offset, values, size);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdPushConstants(VkCommandBuffer commandBuffer, VkPipelineLayout layout,
                       VkShaderStageFlags stageFlags, uint32_t offset, uint32_t size,
                       const void *pValues)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   (void)layout;
   (void)stageFlags;
   ps5vk_cmd_push_constants(cmd_buffer, offset, size, pValues);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdPushConstants2(VkCommandBuffer commandBuffer,
                        const VkPushConstantsInfo *pPushConstantsInfo)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   ps5vk_cmd_push_constants(cmd_buffer, pPushConstantsInfo->offset, pPushConstantsInfo->size,
                            pPushConstantsInfo->pValues);
}

/* vkCmdClearAttachments clears arbitrary rectangles of the attachment a
 * rendering bound, which are the same vk_meta draw the load-op clear is
 * (vk_meta_clear_rendering). Only the application's own state has to survive
 * it. */
VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount,
                          const VkClearAttachment *pAttachments, uint32_t rectCount,
                          const VkClearRect *pRects)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   struct ps5vk_device *const device =
      container_of(cmd_buffer->vk.base.device, struct ps5vk_device, vk);
   if (vk_command_buffer_has_error(&cmd_buffer->vk) || rectCount == 0)
      return;
   /* Valid usage: inside a rendering. */
   assert(cmd_buffer->rendering);

   struct ps5vk_meta_saved_state saved;
   ps5vk_meta_save(cmd_buffer, &saved);
   vk_meta_clear_attachments(&cmd_buffer->vk, &device->meta, &cmd_buffer->render, attachmentCount,
                             pAttachments, rectCount, pRects);
   ps5vk_meta_restore(cmd_buffer, &saved);
}

/* ---------------- indirect draws (1.0's vkCmdDrawIndirect) ---------------- */

/* Whether this command buffer's own recorded work writes the bytes an indirect
 * draw reads its parameters from. The parameters are read when the draw is
 * recorded, which is what a CPU-side driver can do, and Vulkan says they are
 * read at execution time: a write this command buffer records would land after
 * the read, so such a draw is refused by name rather than recorded with stale
 * parameters. A write in an earlier submission has already run -- this driver's
 * submissions are synchronous -- and one recorded after the draw does not
 * affect it, so only the records made so far matter. */
bool
ps5vk_cmd_buffer_writes_range(const struct ps5vk_cmd_buffer *cmd_buffer, uint64_t address,
                              uint64_t bytes)
{
   util_dynarray_foreach (&cmd_buffer->copies, struct ps5vk_memory_copy, copy) {
      /* A blit or a clear writes an image, never a buffer's bytes. */
      if (copy->blit || copy->clear || copy->bytes == 0)
         continue;
      if (address < copy->destination + copy->bytes && copy->destination < address + bytes)
         return true;
   }
   return false;
}

/* The indirect draw's parameters, read from the buffer the application bound.
 * A buffer is host memory here, so the read is a memcpy; the two structures are
 * Vulkan's own (VkDrawIndirectCommand and VkDrawIndexedIndirectCommand). */
static void
ps5vk_cmd_draw_indirect(struct ps5vk_cmd_buffer *cmd_buffer, VkBuffer _buffer, VkDeviceSize offset,
                        uint32_t draw_count, uint32_t stride, bool indexed)
{
   VK_FROM_HANDLE(ps5vk_buffer, buffer, _buffer);
   const uint32_t command_bytes = indexed ? 20u : 16u;
   /* Vulkan ignores stride for a single draw (vkQuake passes zero).
    * Only a multi-draw array needs aligned, non-overlapping records. */
   assert(buffer != NULL);
   assert(draw_count <= 1 || ((stride % 4) == 0 && stride >= command_bytes));
   if (buffer->vk.device_address == 0) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "an indirect draw names a buffer with no GPU address: it has to be "
                              "bound to memory");
      return;
   }
   const VkDeviceSize last_offset = offset + (VkDeviceSize)(draw_count - 1u) * stride;
   assert(last_offset + command_bytes <= buffer->vk.size);
   const uint64_t first_address = buffer->vk.device_address + offset;
   if (ps5vk_cmd_buffer_writes_range(cmd_buffer, first_address,
                                     (uint64_t)(draw_count - 1u) * stride + command_bytes)) {
      ps5vk_cmd_buffer_refuse(cmd_buffer, VK_ERROR_UNKNOWN,
                              "an indirect draw whose parameters this command buffer writes; the "
                              "parameters are read when the draw is recorded, and a split-point "
                              "read is a later step (docs/M5_REFERENCE.md)");
      return;
   }
   ps5vk_flush_cpu_cache((const void *)(uintptr_t)first_address,
                         (size_t)((uint64_t)(draw_count - 1u) * stride + command_bytes));
   for (uint32_t draw = 0; draw < draw_count; draw++) {
      const uint8_t *const command =
         (const uint8_t *)(uintptr_t)(first_address + (uint64_t)draw * stride);
      if (indexed) {
         uint32_t fields[5] = {0};
         memcpy(fields, command, sizeof(fields));
         const struct ps5vk_indexed_draw indexed_draw = {fields[0], fields[2], (int32_t)fields[3]};
         ps5vk_cmd_draw(cmd_buffer, fields[0], fields[1], 0, fields[4], &indexed_draw);
      } else {
         uint32_t fields[4] = {0};
         memcpy(fields, command, sizeof(fields));
         ps5vk_cmd_draw(cmd_buffer, fields[0], fields[1], fields[2], fields[3], NULL);
      }
      /* A refusal ends the recording: the rest of the draws would be recorded
       * into a command buffer that has already failed. */
      if (vk_command_buffer_has_error(&cmd_buffer->vk))
         return;
   }
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdDrawIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                      uint32_t drawCount, uint32_t stride)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   if (vk_command_buffer_has_error(&cmd_buffer->vk) || drawCount == 0)
      return;
   ps5vk_cmd_draw_indirect(cmd_buffer, buffer, offset, drawCount, stride, false);
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_CmdDrawIndexedIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                             uint32_t drawCount, uint32_t stride)
{
   VK_FROM_HANDLE(ps5vk_cmd_buffer, cmd_buffer, commandBuffer);
   if (vk_command_buffer_has_error(&cmd_buffer->vk) || drawCount == 0)
      return;
   ps5vk_cmd_draw_indirect(cmd_buffer, buffer, offset, drawCount, stride, true);
}
