"""Generate menu_font.h for the in-game menu (menu_draw.h): proportional glyph atlases of DejaVu Sans / Sans Bold at the
sizes the menu uses, two pre-drawn images (the sparkle's glow, the X logo) and the colour tables for HDR output.

Glyphs are 4-bit coverage, each one cropped to its ink box with its offset from the pen (PIL's 'la' anchor: left,
ascender) and its advance. DejaVu fonts: Bitstream Vera license + public-domain DejaVu changes, see
third_party/dejavu-fonts/LICENSE (the notice must stay with the font data). Run where PIL and the fonts exist (WSL):
    python3 native/m3b3/gen_menu_font.py [fonts-dir]
"""
import math
import os
import sys

from PIL import Image, ImageDraw, ImageFilter, ImageFont

FONTS = sys.argv[1] if len(sys.argv) > 1 else '/usr/share/fonts/truetype/dejavu'
REG, BOLD = os.path.join(FONTS, 'DejaVuSans.ttf'), os.path.join(FONTS, 'DejaVuSans-Bold.ttf')
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'menu_font.h')

ASCII = ''.join(chr(c) for c in range(32, 127))
CAPS = ' ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789'
ICONS = ('⚡✦▣☰✂◉☀≋✕'  # the main page's icons
         '⚙◷↻≈◈▤▦←'      # overlay & patches, and that page's
         '⇥⊗★✚')                                       # skip intro, close fix, preset, save preset
# (enum name, ttf, px, characters) - the order is the MF_* enum in the header
FACES = [
    ('MF_TITLE', BOLD, 86, CAPS + '-'),  # '-': the title is PS5-MVFG (V0.10 menu styles)
    ('MF_SUB', BOLD, 30, CAPS + '-.·&'),
    ('MF_STAT', BOLD, 26, CAPS + '-./°%'),
    ('MF_ROW', REG, 42, ASCII + '’'),
    ('MF_ROWB', BOLD, 42, ASCII + '’'),
    ('MF_PILL', BOLD, 30, CAPS + '%×-.°→'),
    ('MF_ICON', REG, 46, ICONS),
    ('MF_CHEV', BOLD, 56, '›'),
    ('MF_SPARK', REG, 92, '✦'),
    ('MF_HELP', REG, 27, ASCII + '’×·→'),
    ('MF_FOOT', BOLD, 24, CAPS + '+@_-.○'),
]

glyphs, bits = [], bytearray()
fonts = []
for name, ttf, px, chars in FACES:
    font = ImageFont.truetype(ttf, px)
    first = len(glyphs)
    for ch in sorted(set(chars)):
        # draw with a margin, then crop to the ink (getbbox's horizontal extent is the advance box, not the ink)
        x0, y0, x1, y1 = font.getbbox(ch, anchor='la')
        pad = px // 2
        big_ = Image.new('L', (max(x1 - x0, 1) + 2 * pad, max(y1 - y0, 1) + 2 * pad), 0)
        ImageDraw.Draw(big_).text((pad - x0, pad - y0), ch, font=font, fill=255, anchor='la')
        ink = big_.point(lambda v: 255 if v >= 9 else 0).getbbox()  # coverage below 9/255 is 0 at 4 bits
        off = len(bits)
        w = h = 0
        if ink:
            img = big_.crop(ink)
            w, h = img.size
            x0, y0 = x0 - pad + ink[0], y0 - pad + ink[1]
            px4 = [min(15, (v + 8) // 17) for v in img.tobytes()]
            if len(px4) & 1:
                px4.append(0)
            bits += bytes(px4[i] | (px4[i + 1] << 4) for i in range(0, len(px4), 2))
        glyphs.append((ord(ch), w, h, x0, y0, font.getlength(ch), off))
    fonts.append((name, first, len(glyphs) - first, px))

# the sparkle's glow: the glyph blurred (radius 14), relative to the glyph's pen position
spark = ImageFont.truetype(REG, 92)
x0, y0, x1, y1 = spark.getbbox('✦', anchor='la')
M = 56
gl = Image.new('L', (x1 - x0 + 2 * M, y1 - y0 + 2 * M), 0)
ImageDraw.Draw(gl).text((M - x0, M - y0), '✦', font=spark, fill=255, anchor='la')
gl = gl.filter(ImageFilter.GaussianBlur(14))
bb = gl.point(lambda v: 255 if v > 0 else 0).getbbox()
gl = gl.crop(bb)
glow = (gl.width, gl.height, x0 - M + bb[0], y0 - M + bb[1], gl.tobytes())

# the X logo (a 26 px box): a wide outlined stroke top-left -> bottom-right and a thin one the other way, drawn 4x and
# downsampled; its image starts one pixel up and left of the box
XS = 26
big = Image.new('L', (XS * 4 + 8, XS * 4 + 8), 0)
dr = ImageDraw.Draw(big)
S = XS * 4
P = lambda pts: [(4 + u * S, 4 + v * S) for u, v in pts]
dr.polygon(P([(0.0, 0.0), (0.30, 0.0), (1.0, 1.0), (0.70, 1.0)]), fill=255)
dr.polygon(P([(0.115, 0.07), (0.27, 0.07), (0.885, 0.93), (0.73, 0.93)]), fill=0)
dr.polygon(P([(0.885, 0.0), (0.97, 0.0), (0.585, 0.44), (0.545, 0.385)]), fill=255)
dr.polygon(P([(0.455, 0.56), (0.415, 0.615), (0.115, 1.0), (0.03, 1.0)]), fill=255)
xl = big.resize((XS + 2, XS + 2), Image.LANCZOS)
xlogo = (xl.width, xl.height, -1, -1, xl.tobytes())

# colour tables for HDR output: sRGB code -> linear, and linear BT.2020 (1.0 = 203 cd/m2, the BT.2408 reference
# white) -> 10-bit PQ code, indexed by sqrt(linear) * 4095 (finer steps near black)
srgb_lin = [(c / 255) / 12.92 if c / 255 <= 0.04045 else ((c / 255 + 0.055) / 1.055) ** 2.4 for c in range(256)]
m1, m2, c1, c2, c3 = 0.1593017578125, 78.84375, 0.8359375, 18.8515625, 18.6875


def pq(y):
    yp = y ** m1
    return ((c1 + c2 * yp) / (1 + c3 * yp)) ** m2


pq_lut = [round(pq(((i / 4095) ** 2) * 203 / 10000) * 1023) for i in range(4096)]


def arr(vals, per=24):
    vals = list(vals)
    return ',\n'.join('  ' + ','.join(str(v) for v in vals[i:i + per]) for i in range(0, len(vals), per))


with open(OUT, 'w', newline='\n') as f:
    f.write('/* generated by gen_menu_font.py - do not edit. Glyph data rasterized from DejaVu Sans and DejaVu Sans Bold\n'
            ' * (Copyright (c) 2003 by Bitstream, Inc. All Rights Reserved. Bitstream Vera is a trademark of Bitstream,\n'
            ' * Inc. DejaVu changes are in public domain.) - license: third_party/dejavu-fonts/LICENSE. */\n')
    f.write('#pragma once\n#include <stdint.h>\n\n')
    f.write('enum\n{\n' + ''.join(f'    {n},\n' for n, *_ in fonts) + '    MF_COUNT\n};\n')
    f.write('struct mf_glyph\n{\n    uint32_t cp;\n    int16_t w, h, xoff, yoff; /* ink box, from the pen (left, ascender) */\n'
            '    float adv;\n    uint32_t off; /* into g_mf_bits: w * h 4-bit values, low nibble first */\n};\n')
    f.write('struct mf_font\n{\n    uint16_t first, count, px;\n};\n')
    f.write('struct mf_image\n{\n    int16_t w, h, xoff, yoff;\n    const uint8_t *a; /* 8-bit coverage */\n};\n\n')
    f.write('static const mf_font g_mf_fonts[MF_COUNT] = {\n' +
            ''.join(f'    {{{a}, {c}, {p}}}, /* {n} */\n' for n, a, c, p in fonts) + '};\n')
    f.write(f'static const mf_glyph g_mf_glyphs[{len(glyphs)}] = {{\n')
    for cp, w, h, xo, yo, adv, off in glyphs:
        f.write(f'    {{0x{cp:x}, {w}, {h}, {xo}, {yo}, {adv:.4f}f, {off}}},\n')
    f.write('};\n')
    f.write(f'static const uint8_t g_mf_bits[{len(bits)}] = {{\n{arr(bits, 32)}\n}};\n')
    for nm, (w, h, xo, yo, data) in (('glow', glow), ('xlogo', xlogo)):
        f.write(f'static const uint8_t g_mf_{nm}_a[{len(data)}] = {{\n{arr(data, 32)}\n}};\n')
        f.write(f'static const mf_image g_mf_{nm} = {{{w}, {h}, {xo}, {yo}, g_mf_{nm}_a}};\n')
    f.write(f'#define MF_XLOGO_BOX {XS}\n')
    f.write('static const float g_mf_srgb_lin[256] = {\n' + arr((f'{v:.7f}f' for v in srgb_lin), 8) + '\n};\n')
    f.write('static const uint16_t g_mf_pq[4096] = {\n' + arr(pq_lut, 32) + '\n};\n')
print('wrote', OUT, len(glyphs), 'glyphs,', len(bits), 'bytes of 4-bit coverage, glow', glow[:4], 'x logo', xlogo[:4])
