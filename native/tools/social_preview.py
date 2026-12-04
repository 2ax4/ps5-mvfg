"""The repo's social preview, docs/social-preview.png (1280 x 640): the project's name, what it does, and the real
in-game menu - drawn by the console's own menu code (native/m3b3/menu_preview.py) over a plain dark frame, so no game
picture is in it - in the menu's own look (DejaVu Sans, magenta / violet / cyan). GitHub shows it for links to the repo
once it is uploaded under Settings > General > Social preview.
    python3 native/tools/social_preview.py [out.png]      (WSL / Linux: g++, PIL, numpy, DejaVu fonts)"""
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

import os
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO, 'docs', 'social-preview.png')
MENU_BG, MENU = '/tmp/social-bg.png', '/tmp/social-menu-sdr-crop.png'

VERSION = os.environ.get('MVFG_VERSION', 'V0.9')  # the menu's title line, without a TEST label

# 1. a plain dark 4K frame with a soft violet glow where the menu sits, and the main page drawn over it
fy, fx = np.mgrid[0:2160, 0:3840].astype(np.float32)
fg = np.exp(-(((fx - 3070) / 900) ** 2 + ((fy - 1080) / 700) ** 2))
frame = np.stack([8 + 10 * fg, 8 + 4 * fg, 18 + 22 * fg], -1).clip(0, 255).astype(np.uint8)
Image.fromarray(frame).save(MENU_BG)
# row 2 (Generator) selected; values in IT_* order: Preset AUTO, Mode 40->120, Generator MOTION, Sharpness LOW,
# Color & contrast OFF, the rest default
subprocess.run(['python3', os.path.join(REPO, 'native', 'm3b3', 'menu_preview.py'), MENU_BG, '/tmp/social-menu', '2',
                '00010', '0'], check=True, stdout=subprocess.DEVNULL,
               env=dict(os.environ, MD_DEFS='-DMD_VERSION="%s"' % VERSION))
W, H = 1280, 640
FONTS = '/usr/share/fonts/truetype/dejavu/'
BOLD, REG = FONTS + 'DejaVuSans-Bold.ttf', FONTS + 'DejaVuSans.ttf'
MAG, VIO, CYAN = (255, 47, 214), (150, 90, 255), (46, 230, 255)

# background: night navy with a magenta glow top-left, cyan bottom-right, violet behind the menu
y, x = np.mgrid[0:H, 0:W].astype(np.float32)
bg = np.zeros((H, W, 3), np.float32)
bg[:] = (9, 9, 20)
for (cx, cy, sx, sy, col, k) in [(140, 60, 520, 300, MAG, 0.22), (1180, 640, 560, 330, CYAN, 0.16),
                                 (1010, 320, 330, 330, VIO, 0.20)]:
    g = np.exp(-(((x - cx) / sx) ** 2 + ((y - cy) / sy) ** 2))[..., None]
    bg += g * np.array(col, np.float32) * k
img = Image.fromarray(bg.clip(0, 255).astype(np.uint8)).convert('RGBA')

# the menu: menu_preview.py's crop is the 4K frame's (2440, 432)-(3704, 1744) (its RX/RY/RW/RH with 120 / 80 around);
# the menu's 1024 x 1152 region sits at (120, 80) in it and the panel MD_INSET (34) inside that, with a 46 px corner
# (menu_draw.h MD_W / MD_H / MD_INSET / MD_RAD). Outside the panel only the menu's glow is carried over (the crop minus
# the frame it was drawn on), so it lands on this background without a box around it.
CROP = (2440, 432, 3704, 1744)
SEL = (118, 78, 1146, 1234)  # the menu's region (panel and glow), within the crop
PANEL = (154, 114, 1110, 1198)
crop = np.asarray(Image.open(MENU).convert('RGB').crop(SEL), np.float32)
under = np.asarray(Image.open(MENU_BG).convert('RGB').resize((3840, 2160)).crop(CROP).crop(SEL), np.float32)
panel = Image.new('L', (SEL[2] - SEL[0], SEL[3] - SEL[1]), 0)
ImageDraw.Draw(panel).rounded_rectangle((PANEL[0] - SEL[0] + 1, PANEL[1] - SEL[1] + 1, PANEL[2] - SEL[0] - 1,
                                         PANEL[3] - SEL[1] - 1), 45, fill=255)
mh = 560
mw = round(crop.shape[1] * mh / crop.shape[0])
mx, my = W - mw - 44, (H - mh) // 2


def small(a):
    return np.asarray(Image.fromarray(a.clip(0, 255).astype(np.uint8)).resize((mw, mh), Image.LANCZOS), np.float32)


glow = small(np.clip(crop - under, 0, 255))  # what the menu adds outside the panel (its glow only brightens)
body = small(crop)
pm = np.asarray(panel.resize((mw, mh), Image.LANCZOS), np.float32)[..., None] / 255.0
canvas = np.asarray(img.convert('RGB'), np.float32)
region = canvas[my:my + mh, mx:mx + mw]
canvas[my:my + mh, mx:mx + mw] = (region + glow) * (1 - pm) + body * pm
img = Image.fromarray(canvas.clip(0, 255).astype(np.uint8)).convert('RGBA')

d = ImageDraw.Draw(img)
L = 70


def gradient_text(pos, text, font, top, bottom):
    """text filled with a vertical gradient (the menu title's white -> pink), with a soft magenta glow"""
    mask = Image.new('L', img.size, 0)
    ImageDraw.Draw(mask).text(pos, text, font=font, fill=255)
    glow = Image.new('RGBA', img.size, MAG + (0,))
    glow.putalpha(mask.filter(ImageFilter.GaussianBlur(14)).point(lambda v: v * 0.55))
    img.alpha_composite(glow)
    x0, y0, x1, y1 = mask.getbbox()
    grad = np.zeros((img.height, img.width, 3), np.float32)
    t = np.clip((np.arange(img.height) - y0) / max(1, y1 - y0), 0, 1)[:, None, None]
    grad[:] = np.array(top, np.float32) * (1 - t) + np.array(bottom, np.float32) * t
    fill = Image.fromarray(grad.astype(np.uint8)).convert('RGBA')
    fill.putalpha(mask)
    img.alpha_composite(fill)


gradient_text((L - 4, 58), 'ps5-mvfg', ImageFont.truetype(BOLD, 104), (255, 255, 255), (255, 160, 232))
d.text((L, 196), 'Frame generation for PS5 and PS5 Pro', font=ImageFont.truetype(REG, 33), fill=(226, 230, 242))

# the frame rates, as the menu's status chips
f_stat = ImageFont.truetype(BOLD, 40)
x = L
for i, (txt, col) in enumerate([('30 → 60', CYAN), ('40 → 120 FPS', MAG)]):
    d.ellipse((x, 279, x + 16, 295), fill=col)
    d.text((x + 28, 263), txt, font=f_stat, fill=tuple(min(255, c + 60) for c in col))
    x += 28 + d.textlength(txt, font=f_stat) + 40

# feature pills, as the menu's value pills
f_pill = ImageFont.truetype(BOLD, 21)
pills = [['MOTION VECTORS', 'FSR3 · LSFG'], ['IN-GAME MENU', 'ANY FIRMWARE']]
py = 352
for row in pills:
    x = L
    for txt in row:
        tw = d.textlength(txt, font=f_pill) + 2 * (len(txt) - 1)
        w, h = tw + 52, 46
        glow = Image.new('RGBA', img.size, (0, 0, 0, 0))
        ImageDraw.Draw(glow).rounded_rectangle((x, py, x + w, py + h), h // 2, outline=CYAN + (200,), width=6)
        img.alpha_composite(glow.filter(ImageFilter.GaussianBlur(7)))
        d.rounded_rectangle((x, py, x + w, py + h), h // 2, fill=(18, 38, 58), outline=CYAN, width=2)
        cx = x + 26
        for ch in txt:  # letter spacing 2 px, as the menu's pills
            d.text((cx, py + 10), ch, font=f_pill, fill=(235, 252, 255))
            cx += d.textlength(ch, font=f_pill) + 2
        x += w + 18
    py += h + 18

d.line((L, 492, L + 560, 492), fill=(150, 90, 255), width=2)
d.text((L, 512), 'github.com/Swordpdf/ps5-mvfg', font=ImageFont.truetype(BOLD, 26), fill=(190, 196, 220))
d.text((L, 552), 'Open source · L1 + R1 + touchpad opens the menu', font=ImageFont.truetype(REG, 21),
       fill=(125, 132, 163))

img.convert('RGB').save(OUT, optimize=True)
print('wrote', OUT, img.size)
