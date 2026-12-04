"""Fetch the motion-vector view's captures (mvview.inc: /data/ps5-fg/captures/ps5-mv-NN-<seq>.bin + ps5-mv-index.txt) over FTP and
draw them. Each capture is 1280x720 float4 (every 2nd texel of the game's 2560x1440 targets, read on the GPU through
the game's own descriptors): x, y = the motion vector, z = depth, w = colour luma. Writes, into
native/m3b3/runs/mvview-<stamp>/:
  NN-<seq>-colour.png   the pre-upscale colour (luma, tone-mapped)
  NN-<seq>-depth.png    depth (log scale; reversed-Z: near = bright)
  NN-<seq>-motion.png   motion as flow colour: hue = direction, brightness = length (scaled to the 99th percentile)
  sheet.png             all of them, one row per capture
and prints each capture's statistics (which tell whether the vectors are in pixels or in UV units).
usage: python -I fetch_mvview.py [--host <console-ip>]
"""
import argparse
import colorsys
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
a = ap.parse_args()
a.host = localcfg.require_host(a.host)
W, H = 1280, 720

out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "m3b3", "runs", "mvview-" + time.strftime("%Y%m%d-%H%M%S"))
os.makedirs(out, exist_ok=True)
f = ftplib.FTP()
f.connect(a.host, 2121, timeout=60)
f.login()
f.set_pasv(True)
lines = []
f.retrlines("LIST /data/ps5-fg/captures", lines.append)
names = sorted(p[8] for p in (l.split(None, 8) for l in lines) if len(p) == 9 and re.match(r"ps5-mv-\d+-\d+\.bin$", p[8]))
idx = io.BytesIO()
f.retrbinary("RETR /data/ps5-fg/captures/ps5-mv-index.txt", idx.write)
# only this capture's files: the index lists them ("NN seq S ..."); older runs' files stay in /data/ps5-fg/captures
listed = {f"ps5-mv-{m.group(1)}-{m.group(2)}.bin" for m in re.finditer(r"^(\d+) seq (\d+) ", idx.getvalue().decode(errors="replace"), re.M)}
names = [n for n in names if n in listed]
open(os.path.join(out, "index.txt"), "wb").write(idx.getvalue())
print(idx.getvalue().decode(errors="replace"))
caps = []
for name in names:
    buf = io.BytesIO()
    f.retrbinary("RETR /data/ps5-fg/captures/" + name, buf.write)
    raw = buf.getvalue()
    if len(raw) != W * H * 16:
        print(f"{name}: {len(raw)} bytes, not {W * H * 16} - skipped")
        continue
    caps.append((name[len("ps5-mv-"):-4], np.frombuffer(raw, dtype=np.float32).reshape(H, W, 4)))
f.quit()


def pct(x, qs=(1, 5, 50, 95, 99)):
    x = x[np.isfinite(x)]
    return " ".join(f"p{q}={np.percentile(x, q):.4g}" for q in qs) if x.size else "no finite values"


def flow_rgb(mx, my, scale):
    ang = (np.arctan2(my, mx) / (2 * np.pi)) % 1.0
    val = np.clip(np.hypot(mx, my) / scale, 0, 1)
    h6 = ang * 6.0
    i = np.floor(h6).astype(int) % 6
    fr = h6 - np.floor(h6)
    p, q, t = np.zeros_like(val), val * (1 - fr), val * fr
    rgb = np.zeros(mx.shape + (3,), dtype=np.float32)
    for k, (r, g, b) in enumerate(((val, t, p), (q, val, p), (p, val, t), (p, q, val), (t, p, val), (val, p, q))):
        m = i == k
        rgb[m, 0], rgb[m, 1], rgb[m, 2] = r[m], g[m], b[m]
    return (np.nan_to_num(rgb) * 255).astype(np.uint8)


rows = []
for stem, img in caps:
    mx, my, d, luma = img[..., 0], img[..., 1], img[..., 2], img[..., 3]
    mag = np.hypot(mx, my)
    print(f"--- {stem}")
    print(f"  motion x {pct(mx)}\n  motion y {pct(my)}\n  |motion| {pct(mag)}  zero {np.mean(mag == 0):.3f}  "
          f"non-finite {np.mean(~np.isfinite(mag)):.4f}")
    print(f"  depth {pct(d)}  zero {np.mean(d == 0):.3f}\n  luma {pct(luma)}")
    lum = np.clip(np.nan_to_num(luma), 0, None)
    colour = (np.power(lum / (1 + lum), 1 / 2.2) * 255).astype(np.uint8)
    dd = np.nan_to_num(d)
    dpos = dd[dd > 0]
    lo, hi = (np.log(np.percentile(dpos, 1)), np.log(np.percentile(dpos, 99.5))) if dpos.size else (0.0, 1.0)
    depth = (np.clip((np.log(np.clip(dd, 1e-12, None)) - lo) / max(hi - lo, 1e-6), 0, 1) * 255).astype(np.uint8)
    finite = mag[np.isfinite(mag)]
    scale = float(np.percentile(finite, 99)) if finite.size else 1.0
    motion = flow_rgb(np.nan_to_num(mx), np.nan_to_num(my), scale or 1.0)
    Image.fromarray(colour, "L").save(os.path.join(out, f"{stem}-colour.png"))
    Image.fromarray(depth, "L").save(os.path.join(out, f"{stem}-depth.png"))
    Image.fromarray(motion, "RGB").save(os.path.join(out, f"{stem}-motion.png"))
    rows.append((stem, [Image.fromarray(colour, "L").convert("RGB"), Image.fromarray(depth, "L").convert("RGB"),
                        Image.fromarray(motion, "RGB")], scale))
if rows:
    tw, th = 640, 360
    sheet = Image.new("RGB", (3 * tw, len(rows) * (th + 20)), (0, 0, 0))
    draw = ImageDraw.Draw(sheet)
    for r, (stem, panels, scale) in enumerate(rows):
        for c, p in enumerate(panels):
            sheet.paste(p.resize((tw, th), Image.LANCZOS), (c * tw, r * (th + 20) + 20))
        draw.text((6, r * (th + 20) + 4), f"{stem}: colour | depth | motion (full brightness = {scale:.4g})", fill=(255, 255, 0))
    sheet.save(os.path.join(out, "sheet.png"))
print(f"wrote {out}")
