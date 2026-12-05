"""Fetch the frame capture (loop_label_inline.inc, /data/ps5-fg/captures/ps5-cap-*.raw) over FTP, detile it, and write PNGs.

The images are the display layout: RGBA8 in ps5vk's 64KB_R_X tiles - 128x128 texels a 64 KiB tile, tiles in row-major
order (30 a row for 3840 wide, 17 rows for 2176 high), a texel's offset inside its tile = x-part XOR y-part
(ps5vk_detile.h, ps5vk_detile4_x / _y). Writes, into native/m3b3/runs/capture-<stamp>/:
  NN-<seq>-<kind>.png     half size (1920x1080)
  NN-<seq>-<kind>-crop.png the full-resolution centre (1280x720), where the player is
  sheet.png               the sequence in display order, small, labelled
usage: python -I detile_frames.py [--host <console-ip>] [--keep-raw] [--bgra]
"""
import argparse
import ftplib
import io
import os
import re
import time
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

import numpy as np
from PIL import Image, ImageDraw

ap = argparse.ArgumentParser()
ap.add_argument("--host", default=None, help="the console's address (default: PS5_HOST or native/tools/local.json)")
ap.add_argument("--keep-raw", action="store_true")
ap.add_argument("--bgra", action="store_true", help="the bytes are B,G,R,A rather than R,G,B,A")
a = ap.parse_args()
a.host = localcfg.require_host(a.host)

W, H_ALLOC, H = 3840, 2176, 2160
TILES_PER_ROW = W // 128


def detile4_x(x):
    x &= 127
    return ((x << 2) & 0x0C) ^ ((x << 5) & 0x380) ^ ((x << 4) & 0x400) ^ ((x << 6) & 0x800) ^ ((x << 9) & 0xA000)


def detile4_y(y):
    y &= 127
    return ((y << 4) & 0x70) ^ ((y << 5) & 0xF00) ^ ((y << 9) & 0x1000) ^ ((y << 8) & 0x4000)


xs = np.arange(W, dtype=np.int64)
ys = np.arange(H, dtype=np.int64)
dx = np.array([detile4_x(int(x)) for x in range(128)], dtype=np.int64)[xs & 127]
dy = np.array([detile4_y(int(y)) for y in range(128)], dtype=np.int64)[ys & 127]
tile_x = (xs >> 7) * 65536
tile_y = (ys >> 7) * TILES_PER_ROW * 65536
INDEX = (tile_y[:, None] + tile_x[None, :] + (dx[None, :] ^ dy[:, None])) >> 2  # texel index, (H, W)


def detile(raw):
    texels = np.frombuffer(raw, dtype=np.uint32)
    img = texels[INDEX].view(np.uint8).reshape(H, W, 4)
    if a.bgra:
        img = img[:, :, [2, 1, 0, 3]]
    return Image.fromarray(np.ascontiguousarray(img[:, :, :3]), "RGB")


out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "m3b3", "runs",
                   "capture-" + time.strftime("%Y%m%d-%H%M%S"))
os.makedirs(out, exist_ok=True)
f = ftplib.FTP()
f.connect(a.host, 2121, timeout=60)
f.login()
f.set_pasv(True)
lines = []
f.retrlines("LIST /data/ps5-fg/captures", lines.append)
names = sorted(p[8] for p in (l.split(None, 8) for l in lines) if len(p) == 9 and re.match(r"ps5-cap-\d+-\d+-\w+\.raw$", p[8]))
idx = io.BytesIO()
f.retrbinary("RETR /data/ps5-fg/captures/ps5-cap-index.txt", idx.write)
open(os.path.join(out, "index.txt"), "wb").write(idx.getvalue())
print(idx.getvalue().decode())
sheet_items = []
for name in names:
    buf = io.BytesIO()
    f.retrbinary("RETR /data/ps5-fg/captures/" + name, buf.write)
    raw = buf.getvalue()
    stem = name[len("ps5-cap-"):-4]
    if len(raw) < W * H_ALLOC * 4:
        print(f"{name}: {len(raw)} bytes, short - skipped")
        continue
    if a.keep_raw:
        open(os.path.join(out, stem + ".raw"), "wb").write(raw)
    img = detile(raw)
    img.resize((W // 2, H // 2), Image.LANCZOS).save(os.path.join(out, stem + ".png"))
    img.crop((W // 2 - 640, H // 2 - 360, W // 2 + 640, H // 2 + 360)).save(os.path.join(out, stem + "-crop.png"))
    sheet_items.append((stem, img.resize((640, 360), Image.LANCZOS)))
    print(f"{name}: detiled")
f.quit()
if sheet_items:
    cols = 3
    rows = (len(sheet_items) + cols - 1) // cols
    sheet = Image.new("RGB", (cols * 640, rows * 380), (0, 0, 0))
    draw = ImageDraw.Draw(sheet)
    for i, (stem, thumb) in enumerate(sheet_items):
        x, y = (i % cols) * 640, (i // cols) * 380
        sheet.paste(thumb, (x, y + 20))
        draw.text((x + 6, y + 4), stem, fill=(255, 255, 0))
    sheet.save(os.path.join(out, "sheet.png"))
print(f"wrote {out}")
