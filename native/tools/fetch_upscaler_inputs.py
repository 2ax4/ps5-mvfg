"""Fetch M4b's dumps of the game's upscaler inputs (/data/ps5-fg/captures/ps5-up-tex0..2.bin, the first 256 KiB of each texture, and
/data/ps5-fg/captures/ps5-up-capture.txt) over FTP and print what the values look like:
  tex0 colour (RGBA16F), tex1 depth (32-bit float), tex2 motion vectors (RG16F) - all 2560x1440, tiled.
Statistics do not depend on the tiling. Also writes a picture of tex2's first four 64 KiB tiles (128x128 texels each,
64KB_R_X like the display images, detile_frames.py's mapping) as motion magnitude.
usage: python -I fetch_upscaler_inputs.py [--host <console-ip>]
"""
import argparse
import ftplib
import io
import os
import time
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

import numpy as np
from PIL import Image

ap = argparse.ArgumentParser()
ap.add_argument("--host", default=None, help="the console's address (default: PS5_HOST or native/tools/local.json)")
a = ap.parse_args()
a.host = localcfg.require_host(a.host)

out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "m4b", "runs",
                   "inputs-" + time.strftime("%Y%m%d-%H%M%S"))
os.makedirs(out, exist_ok=True)
f = ftplib.FTP()
f.connect(a.host, 2121, timeout=60)
f.login()
f.set_pasv(True)
blobs = {}
for name in ("ps5-up-tex0.bin", "ps5-up-tex1.bin", "ps5-up-tex2.bin", "ps5-up-capture.txt"):
    buf = io.BytesIO()
    f.retrbinary("RETR /data/ps5-fg/captures/" + name, buf.write)
    blobs[name] = buf.getvalue()
    open(os.path.join(out, name), "wb").write(blobs[name])
f.quit()


def pct(x, qs=(0, 1, 5, 25, 50, 75, 95, 99, 100)):
    x = x[np.isfinite(x)]
    return " ".join(f"p{q}={np.percentile(x, q):.4g}" for q in qs) if x.size else "no finite values"


c = np.frombuffer(blobs["ps5-up-tex0.bin"], dtype=np.float16).astype(np.float32).reshape(-1, 4)
print(f"tex0 colour RGBA16F, {len(c)} texels: R {pct(c[:, 0])}\n   G {pct(c[:, 1])}\n   B {pct(c[:, 2])}\n   A {pct(c[:, 3])}")
d = np.frombuffer(blobs["ps5-up-tex1.bin"], dtype=np.float32)
print(f"tex1 depth F32, {len(d)} texels: {pct(d)} | exactly 0: {np.mean(d == 0):.3f}, exactly 1: {np.mean(d == 1):.3f}")
mv = np.frombuffer(blobs["ps5-up-tex2.bin"], dtype=np.float16).astype(np.float32).reshape(-1, 2)
mag = np.hypot(mv[:, 0], mv[:, 1])
print(f"tex2 motion RG16F, {len(mv)} texels: x {pct(mv[:, 0])}\n   y {pct(mv[:, 1])}\n   |mv| {pct(mag)} | "
      f"exactly zero: {np.mean(mag == 0):.3f}")
print(f"   |mv| in pixels if the vectors are in UV (x*2560, y*1440): median "
      f"{np.median(np.hypot(mv[:, 0] * 2560, mv[:, 1] * 1440)):.2f}")


def detile4_x(x):
    x &= 127
    return ((x << 2) & 0x0C) ^ ((x << 5) & 0x380) ^ ((x << 4) & 0x400) ^ ((x << 6) & 0x800) ^ ((x << 9) & 0xA000)


def detile4_y(y):
    y &= 127
    return ((y << 4) & 0x70) ^ ((y << 5) & 0xF00) ^ ((y << 9) & 0x1000) ^ ((y << 8) & 0x4000)


dx = np.array([detile4_x(x) for x in range(128)])
dy = np.array([detile4_y(y) for y in range(128)])
tile_index = (dx[None, :] ^ dy[:, None]) >> 2  # texel index inside a 64 KiB tile, (128, 128)
strip = np.concatenate([mag[t * 16384:(t + 1) * 16384][tile_index] for t in range(4)], axis=1)  # 128 x 512
scale = np.percentile(strip[np.isfinite(strip)], 99) or 1.0
img = np.clip(strip / scale * 255.0, 0, 255).astype(np.uint8)
Image.fromarray(img, "L").resize((1024, 256), Image.NEAREST).save(os.path.join(out, "tex2-motion-top-left.png"))
print(f"wrote {out}")
