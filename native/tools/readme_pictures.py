"""The README's pictures in docs/readme/: the in-game menu's four pages (menu-pages.png) and the stats overlay
(overlay.png), drawn by the console's own menu code (native/m3b3/menu_preview.py) over a plain dark frame - no game
picture in them - and composed on the background of the social preview (native/tools/social_preview.py).
    python3 native/tools/readme_pictures.py      (WSL / Linux: g++, PIL, numpy, DejaVu fonts)"""
import os
import subprocess

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
OUT = os.path.join(REPO, 'docs', 'readme')
VERSION = os.environ.get('MVFG_VERSION', 'V0.9')  # the menu's title line, without a TEST label
BG = '/tmp/readme-bg.png'
FONTS = '/usr/share/fonts/truetype/dejavu/'
BOLD = FONTS + 'DejaVuSans-Bold.ttf'
MAG, VIO, CYAN = (255, 47, 214), (150, 90, 255), (46, 230, 255)
os.makedirs(OUT, exist_ok=True)

# the items in IT_* order (native/m3b3/menu_draw.h), for the values string: one digit an item
IT = ['PRESET', 'MODE', 'GEN', 'RCAS', 'COLOR', 'TUNING', 'PATCHES', 'HUD', 'UIMASK', 'SCENE', 'GUARD', 'FLOW',
      'LSFGHDR', 'SAVE', 'OVERLAY', 'BLUR', 'SKIPINTRO', 'WEATHER', 'RES', 'AUTO', 'XML', 'OUTPUT', 'RENDER', 'UPSCALE',
      'UPSCALER', 'ANTILAG', 'TAAMODE', 'ULKEEP', 'LODBIAS', 'FOV']


def values(**kw):
    v = ['0'] * len(IT)
    for k, d in kw.items():
        v[IT.index(k)] = str(d)
    return ''.join(v)


# a player's usual state: AUTO preset, 40 -> 120, MOTION, sharpening LOW, stats overlay on, blur off, skip intro and
# weather on, Field of view 120 %, a Pro in its TAA mode at a 720p render with texture detail AUTO, kept after restart
STATE = dict(RCAS=1, OVERLAY=1, BLUR=1, SKIPINTRO=1, WEATHER=1, FOV=2, TAAMODE=1, UPSCALER=1, RENDER=2, LODBIAS=1,
             ULKEEP=1)
# (label, page for menu_preview, selected row, extra environment)
PAGES = [('MAIN', 0, 2, {}), ('TUNING', 1, 3, {}), ('UPSCALING', 5, 2, {'MD_PRO': '1', 'MD_PRO_TAA': '1'}),
         ('GAME PATCHES', 2, 4, {})]

# a plain dark 4K frame (the menu's glow lands on it; it is taken out again below)
fy, fx = np.mgrid[0:2160, 0:3840].astype(np.float32)
fg = np.exp(-(((fx - 3070) / 900) ** 2 + ((fy - 1080) / 700) ** 2))
Image.fromarray(np.stack([8 + 10 * fg, 8 + 4 * fg, 18 + 22 * fg], -1).clip(0, 255).astype(np.uint8)).save(BG)
under_full = np.asarray(Image.open(BG).convert('RGB'), np.float32)

# menu_preview.py's crop is the 4K frame's (2440, 432)-(3704, 1744); the menu's region sits at (120, 80) in it and the
# panel 34 px inside that with a 46 px corner (menu_draw.h MD_W / MD_H / MD_INSET / MD_RAD) - as social_preview.py
CROP = (2440, 432, 3704, 1744)
SEL = (118, 78, 1146, 1234)
PANEL = (154, 114, 1110, 1198)


def background(w, h):
    """night navy with a magenta glow top left, cyan bottom right and violet in the middle (social_preview.py)"""
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    bg = np.zeros((h, w, 3), np.float32)
    bg[:] = (9, 9, 20)
    for (cx, cy, sx, sy, col, k) in [(0.1 * w, 0.05 * h, 0.4 * w, 0.45 * h, MAG, 0.20),
                                     (0.92 * w, h, 0.45 * w, 0.5 * h, CYAN, 0.14),
                                     (0.5 * w, 0.5 * h, 0.3 * w, 0.4 * h, VIO, 0.12)]:
        g = np.exp(-(((x - cx) / sx) ** 2 + ((y - cy) / sy) ** 2))[..., None]
        bg += g * np.array(col, np.float32) * k
    return bg


def menu_page(prefix, page, sel, env):
    subprocess.run(['python3', os.path.join(REPO, 'native', 'm3b3', 'menu_preview.py'), BG, prefix, str(sel),
                    values(**STATE), str(page)], check=True, stdout=subprocess.DEVNULL,
                   env=dict(os.environ, MD_DEFS='-DMD_VERSION="%s"' % VERSION, **env))


def place_menu(canvas, crop_png, x, y, h):
    """the panel (and its glow, as what it adds to the frame) at (x, y), h pixels tall"""
    crop = np.asarray(Image.open(crop_png).convert('RGB').crop(SEL), np.float32)
    under = np.asarray(Image.fromarray(under_full.astype(np.uint8)).crop(CROP).crop(SEL), np.float32)
    w = round(crop.shape[1] * h / crop.shape[0])

    def small(a):
        return np.asarray(Image.fromarray(a.clip(0, 255).astype(np.uint8)).resize((w, h), Image.LANCZOS), np.float32)

    panel = Image.new('L', (SEL[2] - SEL[0], SEL[3] - SEL[1]), 0)
    ImageDraw.Draw(panel).rounded_rectangle((PANEL[0] - SEL[0] + 1, PANEL[1] - SEL[1] + 1, PANEL[2] - SEL[0] - 1,
                                             PANEL[3] - SEL[1] - 1), 45, fill=255)
    pm = np.asarray(panel.resize((w, h), Image.LANCZOS), np.float32)[..., None] / 255.0
    region = canvas[y:y + h, x:x + w]
    canvas[y:y + h, x:x + w] = (region + small(np.clip(crop - under, 0, 255))) * (1 - pm) + small(crop) * pm
    return w


def spaced(d, xy, text, font, fill, sp=3):
    x, y = xy
    for ch in text:
        d.text((x, y), ch, font=font, fill=fill)
        x += d.textlength(ch, font=font) + sp
    return x


def spaced_w(d, text, font, sp=3):
    return sum(d.textlength(ch, font=font) + sp for ch in text) - sp


# 1. the four pages, two by two, each with its name under it
for i, (label, page, sel, env) in enumerate(PAGES):
    menu_page('/tmp/readme-page%d' % i, page, sel, env)
H_MENU, GAP, TOP, LAB = 700, 48, 40, 64
w_menu = round((SEL[2] - SEL[0]) * H_MENU / (SEL[3] - SEL[1]))
W = 2 * w_menu + 3 * GAP
H = TOP + 2 * (H_MENU + LAB) + GAP
canvas = background(W, H)
for i in range(4):
    cx, cy = GAP + (i % 2) * (w_menu + GAP), TOP + (i // 2) * (H_MENU + LAB + GAP // 2)
    place_menu(canvas, '/tmp/readme-page%d-sdr-crop.png' % i, cx, cy, H_MENU)
img = Image.fromarray(canvas.clip(0, 255).astype(np.uint8))
d = ImageDraw.Draw(img)
f_lab = ImageFont.truetype(BOLD, 30)
for i, (label, *_) in enumerate(PAGES):
    cx, cy = GAP + (i % 2) * (w_menu + GAP), TOP + (i // 2) * (H_MENU + LAB + GAP // 2)
    tw = spaced_w(d, label, f_lab)
    spaced(d, (cx + (w_menu - tw) / 2, cy + H_MENU + 2), label, f_lab, (200, 206, 225))
img.save(os.path.join(OUT, 'menu-pages.png'), optimize=True)
print('wrote menu-pages.png', img.size)

# 2. the stats overlay (top left of the frame), on the same background
stats = np.asarray(Image.open('/tmp/readme-page0-sdr-stats.png').convert('RGB'), np.float32)
sx, sy = 420, 206  # its text ends inside this (the MS_W x MS_H canvas at the top left of the 4K frame)
stats, base = stats[:sy, :sx], under_full[:sy, :sx]
add = np.clip(stats - base, 0, 255)  # the text and its shadow: what the overlay changed
dark = np.clip(base - stats, 0, 255)
PAD = 26
canvas = background(sx + 2 * PAD, sy + 2 * PAD) * 0.85
reg = canvas[PAD:PAD + sy, PAD:PAD + sx]
canvas[PAD:PAD + sy, PAD:PAD + sx] = np.clip(reg - dark + add, 0, 255)
img = Image.fromarray(canvas.clip(0, 255).astype(np.uint8))
img.save(os.path.join(OUT, 'overlay.png'), optimize=True)
print('wrote overlay.png', img.size)
