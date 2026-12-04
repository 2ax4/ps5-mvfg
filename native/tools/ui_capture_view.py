"""ui_capture_view.py - turn the UI-layer capture (/data/ps5-fg/captures/ps5-ui-NN-<seq>.bin, mvview.inc's /data/ps5-fg/switches/ui-capture) and the
real frames captured with it (/data/ps5-fg/captures/ps5-cap-NN-<seq>-real.raw) into pictures, check the composite formula and rebuild
the UI-free scene. Read-only, PC side; works on files already copied to a folder.

usage: python -I ui_capture_view.py <folder with ps5-ui-*.bin and ps5-cap-*-real.raw> [--bgra]

The game blends its UI layer (3840x2160 RGBA8, premultiplied) onto the display buffer with ONE, ONE_MINUS_SRC_ALPHA:
    display = ui.rgb + scene * (1 - ui.a)
so where the layer is opaque (a ~ 1) the display shows ui.rgb exactly, and elsewhere the scene comes back as
    scene = (display - ui.rgb) / (1 - ui.a)
Each UI capture is scored against each real frame on its opaque texels (mean |display - ui.rgb|, 0..255): the matching
frame scores near 0, which also confirms the formula. Writes into <folder>/ui-view/:
    ui-NN-<seq>.png         the UI layer over a checkerboard (its transparency visible)
    ui-NN-<seq>-alpha.png   its alpha
    real-<seq>.png          the real frame at the same 1280x720 grid (every 3rd texel)
    uifree-NN-<seq>.png     the rebuilt UI-free scene for the best-matching real frame (magenta: a >= 0.9, no scene)
The UI capture is every 3rd texel of the 4K layer (1280x720 float4: r, g, b, a in 0..1)."""
import argparse
import glob
import os
import re

import numpy as np
from PIL import Image

ap = argparse.ArgumentParser()
ap.add_argument("folder")
ap.add_argument("--bgra", action="store_true", help="the display bytes are B,G,R,A rather than R,G,B,A")
a = ap.parse_args()

W, H, H_ALLOC = 3840, 2160, 2176
OW, OH = 1280, 720


def detile4_x(x):
    x &= 127
    return ((x << 2) & 0x0C) ^ ((x << 5) & 0x380) ^ ((x << 4) & 0x400) ^ ((x << 6) & 0x800) ^ ((x << 9) & 0xA000)


def detile4_y(y):
    y &= 127
    return ((y << 4) & 0x70) ^ ((y << 5) & 0xF00) ^ ((y << 9) & 0x1000) ^ ((y << 8) & 0x4000)


# the display layout (64KB_R_X, detile_frames.py), sampled at every 3rd texel: the UI capture's grid
xs = np.arange(0, W, 3, dtype=np.int64)[:OW]
ys = np.arange(0, H, 3, dtype=np.int64)[:OH]
dx = np.array([detile4_x(x) for x in range(128)], dtype=np.int64)[xs & 127]
dy = np.array([detile4_y(y) for y in range(128)], dtype=np.int64)[ys & 127]
INDEX = (((ys >> 7) * (W // 128) * 65536)[:, None] + ((xs >> 7) * 65536)[None, :] + (dx[None, :] ^ dy[:, None])) >> 2


def real_frame(path):
    texels = np.frombuffer(open(path, "rb").read(), dtype=np.uint32)
    img = texels[INDEX].view(np.uint8).reshape(OH, OW, 4).astype(np.float32)
    if a.bgra:
        img = img[:, :, [2, 1, 0, 3]]
    return img[:, :, :3]


def save(arr, path):
    Image.fromarray(np.clip(arr, 0, 255).astype(np.uint8), "RGB").save(path)


out = os.path.join(a.folder, "ui-view")
os.makedirs(out, exist_ok=True)
uis = []
for p in sorted(glob.glob(os.path.join(a.folder, "ps5-ui-*.bin"))):
    m = re.search(r"ps5-ui-(\d+)-(\d+)\.bin$", p)
    f = np.fromfile(p, dtype=np.float32)
    if f.size != OW * OH * 4:
        print(f"{p}: {f.size * 4} bytes, not a 1280x720 float4 capture - skipped")
        continue
    uis.append((int(m.group(1)), int(m.group(2)), f.reshape(OH, OW, 4)))
reals = []
for p in sorted(glob.glob(os.path.join(a.folder, "ps5-cap-*-real.raw"))):
    m = re.search(r"ps5-cap-(\d+)-(\d+)-real\.raw$", p)
    reals.append((int(m.group(2)), real_frame(p)))
print(f"{len(uis)} UI captures, {len(reals)} real frames")

checker = ((np.indices((OH, OW)) // 16).sum(axis=0) % 2 * 60 + 100).astype(np.float32)[:, :, None]
for n, seq, u in uis:
    rgb, al = u[:, :, :3] * 255.0, u[:, :, 3:4]
    save(rgb + checker * (1.0 - al), os.path.join(out, f"ui-{n:02d}-{seq}.png"))
    save(np.repeat(al * 255.0, 3, axis=2), os.path.join(out, f"ui-{n:02d}-{seq}-alpha.png"))
    print(f"ui {n:02d} seq {seq}: alpha > 0.01 on {100.0 * (al > 0.01).mean():.1f}% of the grid, >= 0.99 on "
          f"{100.0 * (al >= 0.99).mean():.1f}%; premultiplied check (rgb <= a): "
          f"{100.0 * (u[:, :, :3] <= al + 1.5 / 255).all(axis=2).mean():.1f}% of texels")
for seq, r in reals:
    save(r, os.path.join(out, f"real-{seq}.png"))

if uis and reals:
    # an animated part (a flashing minimap) swamps a mean: the share of exact texels tells the matching frame apart
    print("\nscore: % of the UI's opaque texels where |display - ui.rgb| <= 1/255 (the matching frame ~100%), "
          "and the mean error (0..255):")
    print("           " + " ".join(f"{'real ' + str(seq):>14}" for seq, _ in reals))
    for n, seq, u in uis:
        opaque = u[:, :, 3] >= 0.99
        scores, cells = [], []
        for _, r in reals:
            if not opaque.any():
                scores.append(float("nan"))
                cells.append("n/a")
                continue
            d = np.abs(r - u[:, :, :3] * 255.0).max(axis=2)[opaque]
            exact = 100.0 * float((d <= 1.0).mean())
            scores.append(100.0 - exact)
            cells.append(f"{exact:5.1f}% {d.mean():6.2f}")
        print(f"ui {n:02d} {seq:>6} " + " ".join(f"{c:>14}" for c in cells))
        best = int(np.nanargmin(scores)) if not all(np.isnan(scores)) else 0
        rseq, r = reals[best]
        al = u[:, :, 3:4]
        scene = (r - u[:, :, :3] * 255.0) / np.maximum(1.0 - al, 1e-3)
        scene = np.where(al >= 0.9, np.array([255.0, 0.0, 255.0], dtype=np.float32), scene)
        save(scene, os.path.join(out, f"uifree-{n:02d}-{seq}.png"))
        # where the UI is partly see-through, the rebuilt scene should look like its surroundings (no UI shapes)
        part = (al[:, :, 0] > 0.05) & (al[:, :, 0] < 0.9)
        print(f"   -> best: real {rseq} ({100.0 - scores[best]:.1f}% exact); rebuilt on {100.0 * part.mean():.1f}% see-through texels; "
              f"out-of-range (<0 or >255) there: {100.0 * ((scene < -2) | (scene > 257)).any(axis=2)[part].mean():.1f}%")
print(f"\nimages in {out}")
