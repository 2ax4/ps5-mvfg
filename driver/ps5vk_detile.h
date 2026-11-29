/* PS5 Vulkan driver - the RGBA8 tiled-to-linear copy a readback needs.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * pcsx2-vk (vk-285-113). PCSX2 reads a render target back to the CPU whenever a
 * game reads its own frame buffer or a GS local-to-host transfer needs texels
 * the GPU drew -- Guitar Hero II and III, OutRun 2006, and every game with a
 * post effect the emulated GS does on the CPU side. vkCmdCopyImageToBuffer is a
 * CPU copy at a submission split here (ps5vk_queue.c), and its walk was the
 * generic one: two address computations, a memcpy call and four cache flushes
 * for every sixteen bytes. A tester's Guitar Hero II spent 8 to 21 ms a frame
 * in it (the v112 logs, 2026-09-29), which is the frame.
 *
 * The four-byte one-sample colour map (ps5vk_tiled_texel_offset, 128x128 texels
 * a 64 KiB tile) is a swizzle that is linear over the bits of x and y: the
 * offset of a texel is the XOR of what its x contributes and what its y does.
 * Its low bits keep four texels of a row (bits 2 and 3 are x0 and x1) and four
 * rows (bits 4 and 5 are y0 and y1) in one 64-byte line, and bit 6 (y2) makes
 * eight rows one 128-byte block. So a copy reads one whole 128-byte block for
 * every four texels across and eight rows down -- eight sixteen-byte moves from
 * one address -- instead of computing an address a sixteen-byte run.
 *
 * Header only, so driver/tests/detile_host_test.c builds it on a PC and checks
 * it against the map itself. Nothing here flushes a cache: the caller does
 * (ps5vk_queue.c, ps5vk_flush_cpu_cache_tile4 in ps5vk_direct_memory.c).
 */

#ifndef PS5VK_DETILE_H
#define PS5VK_DETILE_H

#include <emmintrin.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The tile: 128x128 four-byte texels in 0x10000 bytes, in row-major order in the
 * image (the tile of texel (x, y) is (y / 128) * tiles_per_row + x / 128). */
#define PS5VK_DETILE4_TILE_BYTES UINT32_C(0x10000)

/* The measured four-byte map ps5vk_tiled_texel_offset (ps5vk_image.c) holds as
 * one equation, split by the coordinate each term reads: the two halves of a
 * texel's place inside its tile, which combine by XOR. Both take the texel's
 * coordinate as it is in the image; only its place in the tile counts. */
static inline uint32_t
ps5vk_detile4_x(uint32_t x)
{
   x &= 127u;
   return ((x << 2) & 0x0cu) ^ ((x << 5) & 0x380u) ^ ((x << 4) & 0x400u) ^ ((x << 6) & 0x800u) ^
          ((x << 9) & 0xa000u);
}

static inline uint32_t
ps5vk_detile4_y(uint32_t y)
{
   y &= 127u;
   return ((y << 4) & 0x70u) ^ ((y << 5) & 0xf00u) ^ ((y << 9) & 0x1000u) ^ ((y << 8) & 0x4000u);
}

/* The texels of one row that a whole group of four does not cover: [x_begin,
 * x_end) of the row whose y half of the offset is y_part, to row_dst, which
 * holds the row's texel xa. */
static inline void
ps5vk_detile4_texels(const uint8_t *tile, uint32_t y_part, uint32_t x_begin, uint32_t x_end,
                     uint32_t xa, uint8_t *row_dst)
{
   for (uint32_t x = x_begin; x < x_end; x++)
      memcpy(row_dst + (uint64_t)(x - xa) * 4u, tile + (ps5vk_detile4_x(x) ^ y_part), 4);
}

/* The bytes of a rectangle of one tile, at texel coordinates local to the tile
 * ([xa, xb) by [ya, yb), inside 0..128), to dst, which holds texel (xa, ya);
 * dst_pitch bytes apart per row, in any alignment. Whole groups of four texels
 * move as one sixteen-byte load and store, and where eight rows of them are
 * there, as one 128-byte block; the texels short of a group at either end of a
 * row, and the rows short of a block, take the same steps one at a time. Reads
 * no byte outside the rectangle's own groups and blocks. */
static inline void
ps5vk_detile4_tile(const uint8_t *tile, uint32_t xa, uint32_t xb, uint32_t ya, uint32_t yb,
                   uint8_t *dst, uint64_t dst_pitch)
{
   if (xa >= xb || ya >= yb)
      return;
   uint16_t group[32];
   for (uint32_t g = 0; g < 32; g++)
      group[g] = (uint16_t)ps5vk_detile4_x(g * 4u);
   /* The whole groups of four texels of a row, [first_group, end_group), and the
    * texels either side of them; a row inside one group has no whole one and is
    * all head. */
   const uint32_t first_group = (xa + 3u) >> 2;
   const uint32_t end_group = xb >> 2;
   const bool groups = first_group < end_group;
   const uint32_t head_end = groups ? first_group * 4u : xb;
   const uint32_t tail_begin = groups ? end_group * 4u : xb;
   /* The rows a whole eight-row block covers, [block_first, block_end), where the
    * rectangle has groups to move by blocks. */
   const uint32_t block_first = (ya + 7u) & ~7u;
   const uint32_t block_end = yb & ~7u;
   const bool blocks = groups && block_first < block_end;

   uint32_t y = ya;
   while (y < yb) {
      if (blocks && y == block_first) {
         for (; y < block_end; y += 8u) {
            /* Eight rows of one group are 128 contiguous bytes: the y bits 2..0 of
             * the offset order them, and y is a multiple of eight. */
            const uint32_t y_part = ps5vk_detile4_y(y);
            uint8_t *const first_row = dst + (uint64_t)(y - ya) * dst_pitch;
            for (uint32_t row = 0; row < 8u; row++) {
               uint8_t *const row_dst = first_row + (uint64_t)row * dst_pitch;
               ps5vk_detile4_texels(tile, y_part ^ (row << 4), xa, head_end, xa, row_dst);
               ps5vk_detile4_texels(tile, y_part ^ (row << 4), tail_begin, xb, xa, row_dst);
            }
            for (uint32_t g = first_group; g < end_group; g++) {
               const uint8_t *const from = tile + (group[g] ^ y_part);
               uint8_t *const to = first_row + (uint64_t)(g * 4u - xa) * 4u;
               const __m128i t0 = _mm_loadu_si128((const __m128i *)(const void *)(from));
               const __m128i t1 = _mm_loadu_si128((const __m128i *)(const void *)(from + 16));
               const __m128i t2 = _mm_loadu_si128((const __m128i *)(const void *)(from + 32));
               const __m128i t3 = _mm_loadu_si128((const __m128i *)(const void *)(from + 48));
               const __m128i t4 = _mm_loadu_si128((const __m128i *)(const void *)(from + 64));
               const __m128i t5 = _mm_loadu_si128((const __m128i *)(const void *)(from + 80));
               const __m128i t6 = _mm_loadu_si128((const __m128i *)(const void *)(from + 96));
               const __m128i t7 = _mm_loadu_si128((const __m128i *)(const void *)(from + 112));
               _mm_storeu_si128((__m128i *)(void *)(to), t0);
               _mm_storeu_si128((__m128i *)(void *)(to + dst_pitch), t1);
               _mm_storeu_si128((__m128i *)(void *)(to + 2u * dst_pitch), t2);
               _mm_storeu_si128((__m128i *)(void *)(to + 3u * dst_pitch), t3);
               _mm_storeu_si128((__m128i *)(void *)(to + 4u * dst_pitch), t4);
               _mm_storeu_si128((__m128i *)(void *)(to + 5u * dst_pitch), t5);
               _mm_storeu_si128((__m128i *)(void *)(to + 6u * dst_pitch), t6);
               _mm_storeu_si128((__m128i *)(void *)(to + 7u * dst_pitch), t7);
            }
         }
         continue;
      }
      /* One row: the texels before the first whole group, the groups, and the
       * texels after the last. */
      const uint32_t y_part = ps5vk_detile4_y(y);
      uint8_t *const row_dst = dst + (uint64_t)(y - ya) * dst_pitch;
      ps5vk_detile4_texels(tile, y_part, xa, head_end, xa, row_dst);
      for (uint32_t g = first_group; g < end_group; g++) {
         const __m128i t =
            _mm_loadu_si128((const __m128i *)(const void *)(tile + (group[g] ^ y_part)));
         _mm_storeu_si128((__m128i *)(void *)(row_dst + (uint64_t)(g * 4u - xa) * 4u), t);
      }
      ps5vk_detile4_texels(tile, y_part, tail_begin, xb, xa, row_dst);
      y++;
   }
}

/* A rectangle of a one-sample four-byte tiled image, texels (x0, y0) and width x
 * height, to dst: tiles is the image's first tile, and the grid is tiles_per_row
 * tiles across (DIV_ROUND_UP(level_width, 128)). The tiles of the rectangle are
 * moved one at a time. */
static inline void
ps5vk_detile4_rect(const uint8_t *tiles, uint32_t tiles_per_row, uint32_t x0, uint32_t y0,
                   uint32_t width, uint32_t height, uint8_t *dst, uint64_t dst_pitch)
{
   if (width == 0 || height == 0)
      return;
   for (uint32_t tile_y = y0 >> 7; tile_y <= (y0 + height - 1u) >> 7; tile_y++) {
      const uint32_t ya = tile_y * 128u > y0 ? 0u : y0 - tile_y * 128u;
      const uint32_t yb =
         (y0 + height) - tile_y * 128u < 128u ? (y0 + height) - tile_y * 128u : 128u;
      for (uint32_t tile_x = x0 >> 7; tile_x <= (x0 + width - 1u) >> 7; tile_x++) {
         const uint32_t xa = tile_x * 128u > x0 ? 0u : x0 - tile_x * 128u;
         const uint32_t xb =
            (x0 + width) - tile_x * 128u < 128u ? (x0 + width) - tile_x * 128u : 128u;
         ps5vk_detile4_tile(tiles + ((uint64_t)tile_y * tiles_per_row + tile_x) *
                                       PS5VK_DETILE4_TILE_BYTES,
                            xa, xb, ya, yb,
                            dst + (uint64_t)(tile_y * 128u + ya - y0) * dst_pitch +
                               (uint64_t)(tile_x * 128u + xa - x0) * 4u,
                            dst_pitch);
      }
   }
}

/* The offset, from the tile's first byte, of the 64-byte line that holds the
 * texels of group gx (four across, from x = gx * 4) and band by (four down, from
 * y = by * 4). One line is a 4x4-texel block: the offset's low six bits are the
 * texel's own bytes, x0 x1 and y0 y1, and nothing else of x and y reaches them.
 * The lines a rectangle's texels live in are the lines of its groups and bands. */
static inline uint32_t
ps5vk_detile4_line(uint32_t gx, uint32_t by)
{
   return (ps5vk_detile4_x(gx * 4u) ^ ps5vk_detile4_y(by * 4u)) & ~UINT32_C(63);
}

/* Calls fn(context, offset) once for the offset of each line the rectangle
 * [xa, xb) by [ya, yb) of one tile (coordinates inside the tile) has a texel in:
 * a rectangle that is the whole tile in address order, any other by its groups
 * and bands. A cache flush of a rectangle's memory is this. */
typedef void (*ps5vk_detile4_line_fn)(void *context, uint32_t offset);

static inline void
ps5vk_detile4_lines(uint32_t xa, uint32_t xb, uint32_t ya, uint32_t yb,
                    ps5vk_detile4_line_fn fn, void *context)
{
   if (xa >= xb || ya >= yb)
      return;
   if (xa == 0 && xb == 128u && ya == 0 && yb == 128u) {
      for (uint32_t offset = 0; offset < PS5VK_DETILE4_TILE_BYTES; offset += 64u)
         fn(context, offset);
      return;
   }
   for (uint32_t band = ya >> 2; band < (yb + 3u) >> 2; band++)
      for (uint32_t group = xa >> 2; group < (xb + 3u) >> 2; group++)
         fn(context, ps5vk_detile4_line(group, band));
}

#endif /* PS5VK_DETILE_H */
