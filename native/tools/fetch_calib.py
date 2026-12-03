"""MVFG phase 1 (MVFG-DESIGN.md, HANDOFF item 48): fetch the calibration capture (mvcalib.inc) and work out the game's
motion-vector convention from it.

Fetches /data/ps5-framegen-logs/ps5-cal-index.txt and the files it lists - per slot i (the chain recorded for frame
seq_i):
  ps5-cal-mv-i-seq.bin     W x H x (uint32 half2 motion, uint32 float depth), exact; W x H = the index's "size WxH"
                           (the render size; 2560x1440 for captures without it)
  ps5-cal-frame-i-seq.raw  frame seq_i as shown, 3840x2176 in 64KB_R_X tiles: RGBA8, or 2:10:10:10 PQ words where the
                           index says "hdr 1" (unpacked as 10-bit / 4, so 0-255 like SDR)
into native/m3b3/runs/calib-<stamp>/ (kept: phase 2's prototype works on them), then tests, by backward-warping the
previous final frame onto the next one with the vectors (F_cur(p) ~ F_prev(p + s * m(p / S)), S = 3840 / W):
  - the pairing: the slot's vectors belong to frame seq_i + 1 (expected: the chain runs at the next flip) or seq_i;
  - the signs of x and y, and the scale (render px -> 4K px would be S: 1.5 at 1440p);
  - whether adding the frame-to-frame change of the candidate jitter floats (+0x50/+0x54) helps;
and reports each against the no-warp error, plus depth as metres (reversed-Z, near 0.05) and the frames' floats.
usage: python -I fetch_calib.py [--host <console-ip>] [--dir existing-run-dir]
"""
import argparse
from collections import Counter
import ftplib
import io
import os
import re
import struct
import time
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

import numpy as np
from PIL import Image

ap = argparse.ArgumentParser()
ap.add_argument("--host", default=None, help="the console's address (default: PS5_HOST or native/tools/local.json)")
ap.add_argument("--dir", help="analyse an already fetched run instead of fetching")
a = ap.parse_args()
if not a.dir:  # an already fetched run needs no console
    a.host = localcfg.require_host(a.host)

W4, H4, H4A = 3840, 2160, 2176
base = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "m3b3", "runs")
out = a.dir or os.path.join(base, "calib-" + time.strftime("%Y%m%d-%H%M%S"))
os.makedirs(out, exist_ok=True)

if not a.dir:
    f = ftplib.FTP()
    f.connect(a.host, 2121, timeout=120)
    f.login()
    f.set_pasv(True)
    idx = io.BytesIO()
    f.retrbinary("RETR /data/ps5-framegen-logs/ps5-cal-index.txt", idx.write)
    open(os.path.join(out, "index.txt"), "wb").write(idx.getvalue())
    for m in re.finditer(r"^(\d+) seq (\d+) ", idx.getvalue().decode(errors="replace"), re.M):
        for name in (f"ps5-cal-mv-{m.group(1)}-{m.group(2)}.bin", f"ps5-cal-frame-{m.group(1)}-{m.group(2)}.raw"):
            with open(os.path.join(out, name), "wb") as fh:
                f.retrbinary("RETR /data/ps5-framegen-logs/" + name, fh.write)
            print("fetched", name)
    f.quit()

index = open(os.path.join(out, "index.txt"), errors="replace").read()
slots = []
for line in index.splitlines():
    m = re.match(r"^(\d+) seq (\d+) ran (\d)", line)
    if not m:
        continue
    flips = []
    for fm in re.finditer(r"flip (\d+) calls (\d+) tsc (\d+) in\+0x28\.\.0x5f((?: [0-9a-f]{16}){7})", line):
        qw = [int(x, 16) for x in fm.group(4).split()]
        raw = b"".join(struct.pack("<Q", q) for q in qw)  # in+0x28 .. +0x5f
        flips.append({"n": int(fm.group(1)), "calls": int(fm.group(2)), "tsc": int(fm.group(3)), "raw": raw,
                      "f": struct.unpack("<14f", raw)})
    sz = re.search(r" size (\d+)x(\d+)", line)
    hd = re.search(r" hdr (\d)", line)
    slots.append({"i": int(m.group(1)), "seq": int(m.group(2)), "ran": int(m.group(3)), "flips": flips,
                  "w": int(sz.group(1)) if sz else 2560, "h": int(sz.group(2)) if sz else 1440,
                  "hdr": bool(hd and hd.group(1) == "1")})
sizes = {(s["w"], s["h"]) for s in slots}
if len(sizes) != 1:
    sys.exit(f"the slots' render sizes differ ({sorted(sizes)}): the render size changed during the capture - run it again")
WR, HR = sizes.pop()
S = W4 / WR  # render px -> 4K px (1.5 at 2560x1440)
print(f"{len(slots)} slots: seqs {[s['seq'] for s in slots]}, render {WR}x{HR} (x{S:.4g} to 4K), "
      f"{'10-bit HDR' if any(s['hdr'] for s in slots) else '8-bit SDR'} frames")


# ---- detile (detile_frames.py's mapping) ----
def detile4_x(x):
    x &= 127
    return ((x << 2) & 0x0C) ^ ((x << 5) & 0x380) ^ ((x << 4) & 0x400) ^ ((x << 6) & 0x800) ^ ((x << 9) & 0xA000)


def detile4_y(y):
    y &= 127
    return ((y << 4) & 0x70) ^ ((y << 5) & 0xF00) ^ ((y << 9) & 0x1000) ^ ((y << 8) & 0x4000)


xs, ys = np.arange(W4, dtype=np.int64), np.arange(H4, dtype=np.int64)
dx = np.array([detile4_x(int(x)) for x in range(128)], dtype=np.int64)[xs & 127]
dy = np.array([detile4_y(int(y)) for y in range(128)], dtype=np.int64)[ys & 127]
INDEX = ((ys >> 7)[:, None] * (W4 // 128) * 65536 + (xs >> 7)[None, :] * 65536 + (dx[None, :] ^ dy[:, None])) >> 2

frames, mvs, depths = {}, {}, {}
for s in slots:
    raw = open(os.path.join(out, f"ps5-cal-frame-{s['i']}-{s['seq']}.raw"), "rb").read()
    words = np.frombuffer(raw, dtype=np.uint32)[INDEX]
    if s["hdr"]:  # 2:10:10:10 PQ: r bits 0..9, g 10..19, b 20..29 (fi_resolve.comp decode_px), / 4 -> 0..255
        img = np.stack([(words >> sh) & 1023 for sh in (0, 10, 20)], axis=-1)
        img = np.clip(np.rint(img / 4.0), 0, 255).astype(np.uint8)
    else:
        img = words.view(np.uint8).reshape(H4, W4, 4)[..., :3]
    frames[s["seq"]] = img
    Image.fromarray(np.ascontiguousarray(img)).resize((W4 // 2, H4 // 2), Image.LANCZOS).save(
        os.path.join(out, f"frame-{s['i']}-{s['seq']}.png"))
    mv = np.frombuffer(open(os.path.join(out, f"ps5-cal-mv-{s['i']}-{s['seq']}.bin"), "rb").read(),
                       dtype=np.uint32).reshape(HR, WR, 2)
    mvs[s["seq"]] = np.frombuffer(mv[..., 0].tobytes(), dtype=np.float16).astype(np.float32).reshape(HR, WR, 2)
    depths[s["seq"]] = mv[..., 1].copy().view(np.float32)

lum = {k: (v[..., 0] * 0.2126 + v[..., 1] * 0.7152 + v[..., 2] * 0.0722).astype(np.float32) for k, v in frames.items()}
# a slot the GPU never filled (item 48: slot 0 came back all zero) has no vectors to test: leave it out
empty = {k for k in mvs if not np.any(mvs[k]) and not np.any(depths[k])}
for k in sorted(empty):
    print(f"slot seq {k}: motion and depth ALL ZERO - left out of the vector tests")
slots_mv = [s for s in slots if s["seq"] not in empty]
# every flip's input floats, from all slots (a pair's two frames are usually in different slots' records)
flips_all = {}
for s in slots:
    for fl in s["flips"]:
        if fl["n"]:
            flips_all[fl["n"]] = fl

# ---- the warp test, on a grid (every 3rd 4K pixel), away from the borders (the HUD sits near them) ----
gy, gx = np.mgrid[96:H4 - 96:3, 160:W4 - 160:3]
gyr, gxr = np.clip((gy / S).astype(np.int64), 0, HR - 1), np.clip((gx / S).astype(np.int64), 0, WR - 1)


def sample(L, x, y):
    """bilinear sample of a luma image at float positions; NaN outside"""
    ok = (x >= 0) & (y >= 0) & (x <= W4 - 2) & (y <= H4 - 2)
    x0, y0 = np.clip(np.floor(x).astype(np.int64), 0, W4 - 2), np.clip(np.floor(y).astype(np.int64), 0, H4 - 2)
    fx, fy = x - x0, y - y0
    v = (L[y0, x0] * (1 - fx) * (1 - fy) + L[y0, x0 + 1] * fx * (1 - fy) + L[y0 + 1, x0] * (1 - fx) * fy +
         L[y0 + 1, x0 + 1] * fx * fy)
    return np.where(ok, v, np.nan)


def warp_error(prev, cur, mv, sx, sy, scale, jx=0.0, jy=0.0):
    m = mv[gyr, gxr]
    v = sample(lum[prev], gx + sx * scale * m[..., 0] + jx, gy + sy * scale * m[..., 1] + jy)
    d = np.abs(v - lum[cur][gy, gx])
    return float(np.nanmean(d)), float(np.mean(np.isfinite(v)))


report = []


def say(s=""):
    print(s)
    report.append(s)


seqs = sorted(frames)
say("== pairing / sign / scale (mean |luma error|, 0-255; lower is better) ==")
results = []
for s in slots_mv:
    for hyp, owner in (("H1 vectors = frame seq+1", s["seq"] + 1), ("H0 vectors = frame seq", s["seq"])):
        prev, cur = owner - 1, owner
        if prev not in frames or cur not in frames:
            continue
        base_err, _ = warp_error(prev, cur, mvs[s["seq"]], 0, 0, 0)
        best = None
        for sx in (1, -1):
            for sy in (1, -1):
                for scale in (1.0, S):
                    e, cov = warp_error(prev, cur, mvs[s["seq"]], sx, sy, scale)
                    if best is None or e < best[0]:
                        best = (e, sx, sy, scale, cov)
        results.append((hyp, s["seq"], prev, cur, base_err, best))
        say(f"slot {s['i']} seq {s['seq']} {hyp}: frames {prev}->{cur}: no warp {base_err:.2f} | best {best[0]:.2f} "
            f"(sx {best[1]:+d} sy {best[2]:+d} scale {best[3]}, {best[4] * 100:.0f}% inside)")

h1 = [r for r in results if r[0].startswith("H1")]
h0 = [r for r in results if r[0].startswith("H0")]
gain = lambda rs: np.mean([r[4] - r[5][0] for r in rs]) if rs else float("nan")
say(f"mean improvement over no warp: H1 {gain(h1):.2f}, H0 {gain(h0):.2f}")
win = h1 if gain(h1) >= gain(h0) else h0
sx, sy = Counter((r[5][1], r[5][2]) for r in win).most_common(1)[0][0]  # the signs most pairs chose
say(f"pairing: {win[0][0]}; signs sx {sx:+d} sy {sy:+d}")

say("\n== scale sweep with that pairing and those signs ==")
r0 = win[0]
for scale in np.round(np.arange(0.5, 3.01, 0.125), 3):
    e = np.mean([warp_error(r[2], r[3], mvs[r[1]], sx, sy, scale)[0] for r in win])
    say(f"  scale {scale:5.3f}: {e:.2f}")

say("\n== per pair, with that pairing: error by horizontal band (a torn frame shows one band far worse) ==")
for r in win:
    m = mvs[r[1]][gyr, gxr]
    v = sample(lum[r[2]], gx + sx * S * m[..., 0], gy + sy * S * m[..., 1])
    d = np.abs(v - lum[r[3]][gy, gx])
    bands = np.array_split(np.arange(d.shape[0]), 6)
    say(f"  frames {r[2]}->{r[3]} (vectors of slot seq {r[1]}): " + " ".join(f"{np.nanmean(d[b]):5.1f}" for b in bands))

say(f"\n== jitter: add the change of in+0x50/+0x54 between the two frames (x {S:.4g} to 4K px), either sign ==")
for r in win:
    # in+0x28.. as floats: index 10 = +0x50, 11 = +0x54
    if r[2] in flips_all and r[3] in flips_all:
        fa, fb = flips_all[r[2]]["f"], flips_all[r[3]]["f"]
        djx, djy = (fb[10] - fa[10]) * S, (fb[11] - fa[11]) * S
        e0 = warp_error(r[2], r[3], mvs[r[1]], sx, sy, S)[0]
        ep = warp_error(r[2], r[3], mvs[r[1]], sx, sy, S, djx, djy)[0]
        em = warp_error(r[2], r[3], mvs[r[1]], sx, sy, S, -djx, -djy)[0]
        say(f"  frames {r[2]}->{r[3]}: jitter change ({djx:+.3f}, {djy:+.3f}) 4K px: without {e0:.3f}, +{ep:.3f}, -{em:.3f}")
    else:
        say(f"  frames {r[2]}->{r[3]}: no input floats for both frames")

say("\n== depth (reversed-Z; metres = 0.05 / d, assuming an infinite far plane) ==")
for k in seqs:
    d = depths[k][::4, ::4]
    pos = d[d > 0]
    if pos.size == 0:
        say(f"  slot seq {k}: no positive depth (empty slot)")
        continue
    say(f"  slot seq {k}: d p5 {np.percentile(pos, 5):.5f} p50 {np.percentile(pos, 50):.5f} p95 {np.percentile(pos, 95):.5f}"
        f" | metres p5 {0.05 / np.percentile(pos, 95):.1f} p50 {0.05 / np.percentile(pos, 50):.1f}"
        f" p95 {0.05 / np.percentile(pos, 5):.1f} | sky (0) {np.mean(d == 0) * 100:.1f}%")

say("\n== input floats per flip (in+0x28..0x5f) ==")
for n in sorted(flips_all):
    fl = flips_all[n]
    say(f"  flip {n} calls {fl['calls']}: " + " ".join(f"{v:.6g}" for v in fl["f"]) + f" | bytes +0x3c..0x3f "
        f"{fl['raw'][0x14:0x18].hex()}")

# ---- pictures for the best pairing: previous, current, warped previous, and the errors, at the centre ----
r = win[len(win) // 2]
prev, cur, mv = r[2], r[3], mvs[r[1]]
yy, xx = np.mgrid[0:H4, 0:W4]
m = mv[np.clip((yy / S).astype(np.int64), 0, HR - 1), np.clip((xx / S).astype(np.int64), 0, WR - 1)]
wx, wy = np.clip(np.rint(xx + sx * S * m[..., 0]).astype(np.int64), 0, W4 - 1), np.clip(
    np.rint(yy + sy * S * m[..., 1]).astype(np.int64), 0, H4 - 1)
warped = frames[prev][wy, wx]
crop = (slice(H4 // 2 - 540, H4 // 2 + 540), slice(W4 // 2 - 960, W4 // 2 + 960))
for name, img in (("prev", frames[prev]), ("cur", frames[cur]), ("warped-prev", warped),
                  ("err-nowarp", np.abs(frames[cur].astype(np.int16) - frames[prev]).astype(np.uint8)),
                  ("err-warp", np.abs(frames[cur].astype(np.int16) - warped).astype(np.uint8))):
    Image.fromarray(np.ascontiguousarray(img[crop])).save(os.path.join(out, f"check-{name}.png"))
open(os.path.join(out, "report.txt"), "w").write("\n".join(report) + "\n")
print(f"wrote {out}")
