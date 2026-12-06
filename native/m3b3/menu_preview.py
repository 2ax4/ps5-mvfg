"""Preview the in-game menu with its console code (menu_draw.h via menu_preview.cpp) over a real frame, in SDR and in
HDR (the frame is PQ-encoded, run through the menu's HDR path, decoded back for the PNG). Run in WSL (needs g++, PIL,
numpy):
    python3 native/m3b3/menu_preview.py <frame.png> <out-prefix> [selected-row] [values, a digit an item (IT_*)] [page 0-5]
        [the output the game runs at: 0 1440p, 1 4K]
        [the render the game launched with: 0 1440p, 1 1080p, -1 no Render resolution row]
Writes <out-prefix>-sdr.png, -hdr.png (1920 x 1080) and -sdr-crop.png, -hdr-crop.png (the menu at full size).
MD_DEFS (environment) adds compiler definitions, e.g. MD_DEFS='-DMD_VERSION="V0.9"' for pictures without the TEST label;
MD_PRO=1 / MD_PRO_TAA=1 draw a PS5 Pro's Upscaling page (menu_preview.cpp); MD_THEME=<n> the menu's style n (menu_draw.h
MD_THEME_NAMES: 0 CLASSIC .. 10 RACING; default 1, REFINED, as a new install)."""
import os
import subprocess
import sys

import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = '/tmp/menu_preview'
FW, FH = 3840, 2176
RX, RY, RW, RH = 2560, 512, 1024, 1152

src, prefix = sys.argv[1], sys.argv[2]
sel = sys.argv[3] if len(sys.argv) > 3 else '1'
vals = sys.argv[4] if len(sys.argv) > 4 else '0021100000000010000000'  # the defaults: Output 1440p, Upscaler OFF (= main)
page = sys.argv[5] if len(sys.argv) > 5 else '0'
out_now = sys.argv[6] if len(sys.argv) > 6 else '-1'
render_top = sys.argv[7] if len(sys.argv) > 7 else '0'

subprocess.run(['g++', '-std=c++20', '-O2', '-mavx2', '-Wall', '-Wextra', *os.environ.get('MD_DEFS', '').split(), '-o',
                BIN, os.path.join(HERE, 'menu_preview.cpp')], check=True)

img = Image.open(src).convert('RGB')
if img.size != (3840, 2160):
    img = img.resize((3840, 2160), Image.BICUBIC)
rgb = np.zeros((FH, FW, 3), np.float64)
rgb[:2160] = np.asarray(img, np.float64) / 255.0

M709_2020 = np.array([[0.6274, 0.3293, 0.0433], [0.0691, 0.9195, 0.0114], [0.0164, 0.0880, 0.8956]])
m1, m2, c1, c2, c3 = 0.1593017578125, 78.84375, 0.8359375, 18.8515625, 18.6875
WHITE = 203.0


def to_lin(v):
    return np.where(v <= 0.04045, v / 12.92, ((v + 0.055) / 1.055) ** 2.4)


def to_srgb(v):
    v = np.clip(v, 0, 1)
    return np.where(v <= 0.0031308, v * 12.92, 1.055 * v ** (1 / 2.4) - 0.055)


def pq_enc(nits):
    y = np.clip(nits / 10000.0, 0, 1) ** m1
    return ((c1 + c2 * y) / (1 + c3 * y)) ** m2


def pq_dec(code):
    e = np.clip(code, 0, 1) ** (1 / m2)
    return (np.maximum(e - c1, 0) / (c2 - c3 * e)) ** (1 / m1) * 10000.0


for hdr in (0, 1):
    if hdr:
        lin2020 = to_lin(rgb) @ M709_2020.T
        q = np.round(pq_enc(lin2020 * WHITE) * 1023).astype(np.uint32)
        raw = (q[..., 0] | (q[..., 1] << 10) | (q[..., 2] << 20) | (3 << 30)).astype('<u4')
    else:
        q = np.round(rgb * 255).astype(np.uint32)
        raw = (q[..., 0] | (q[..., 1] << 8) | (q[..., 2] << 16) | (255 << 24)).astype('<u4')
    raw.tofile('/tmp/menu_in.raw')
    r = subprocess.run([BIN, sel, str(hdr), vals, '/tmp/menu_in.raw', '/tmp/menu_out.raw', page, out_now,
                        render_top], check=True,
                       capture_output=True, text=True)
    print('HDR' if hdr else 'SDR', r.stdout.strip())
    o = np.fromfile('/tmp/menu_out.raw', '<u4').reshape(FH, FW)
    if hdr:
        code = np.stack([(o >> s) & 1023 for s in (0, 10, 20)], -1) / 1023.0
        lin709 = (pq_dec(code) / WHITE) @ np.linalg.inv(M709_2020).T
        out = to_srgb(lin709)
    else:
        out = np.stack([(o >> s) & 255 for s in (0, 8, 16)], -1) / 255.0
    pic = Image.fromarray(np.clip(np.round(out[:2160] * 255), 0, 255).astype(np.uint8))
    tag = 'hdr' if hdr else 'sdr'
    pic.resize((1920, 1080), Image.LANCZOS).save(f'{prefix}-{tag}.png')
    pic.crop((RX - 120, RY - 80, RX + RW + 120, RY + RH + 80)).save(f'{prefix}-{tag}-crop.png')
    pic.crop((0, 0, 900, 640)).save(f'{prefix}-{tag}-stats.png')  # the stats overlay, top left
print('wrote', prefix + '-{sdr,hdr}{,-crop}.png')
