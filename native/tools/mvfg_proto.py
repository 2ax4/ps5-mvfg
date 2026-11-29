"""MVFG phase 2 (MVFG-DESIGN.md): an offline prototype of the motion-vector frame generator, judged against the truth.

Takes a calibration run (fetch_calib.py's dir: final 4K frames + the game's motion/depth per frame) and rebuilds frame
k from frames k-1 (A, t=0) and k+1 (B, t=1) at t=0.5, then compares with the real frame k. That spans two frame
intervals (~50 ms), harder than the real use (t = 1/3, 2/3 within one).

Convention (phase 1, HANDOFF item 48): F_k(p) = F_{k-1}(p + 1.5 m_k(p/1.5)), m in render px (2560x1440), current ->
previous; depth reversed-Z, metres = 0.05 / d. B -> A motion: M(x) = m_{k+1}(x) + m_k(x + m_{k+1}(x)).

Methods compared:
  blend   (A + B) / 2
  naive   A at p + t*1.5*M(p), B at p - (1-t)*1.5*M(p), averaged - B's vector used where p is (ghosts at edges)
  mvfg    MVFG-DESIGN.md option B: depth-aware dilation of M; scatter B's texels to time t (the nearest wins) ->
          the motion field AT time t; holes (uncovered areas) filled with the farthest neighbouring motion (a
          pyramid fill); per output pixel the two sources, blended where the point is visible in both, else the one
          frame it is visible in (A's depth checked at the A position); static pixels (HUD) kept.
Writes native/m3b3/runs/proto-<stamp>/: report.txt, crops (truth, blend, naive, mvfg, error maps) and a sheet.
usage: python -I mvfg_proto.py [calib run dir] [--t 0.5]
"""
import argparse
import glob
import os
import re
import time

import numpy as np
from PIL import Image, ImageDraw

ap = argparse.ArgumentParser()
ap.add_argument("run", nargs="?")
ap.add_argument("--t", type=float, default=0.5)
ap.add_argument("--bad", type=int, nargs="*", default=[], help="frames to leave out (calib-20261128-173957: 904, torn)")
ap.add_argument("--splat", type=int, choices=(1, 2), default=2, help="scatter footprint: 1 texel or 2x2")
ap.add_argument("--crop", help="the crops' centre in 4K pixels, 'x,y' (default: the biggest depth step near the centre)")
ap.add_argument("--only", type=int, nargs="*", default=[], help="rebuild only these frames")
ap.add_argument("--vis2", default="", help="also require z_A < z_point * F + O metres, 'F,O' (empty = off)")
ap.add_argument("--vis", default="0.9,0.15",
                help="A-visibility: visible when z_A > z_point * F - O metres, 'F,O' (0.9,0.15 = phase 3's first build)")
ap.add_argument("--consistency", type=int, choices=(0, 1, 2), default=0,
                help="1: per pixel, the warped pair or the same-place pair, whichever agrees better (HUD overlays); "
                     "2: the same, strict (same place barely changed AND the warped pair clearly disagrees)")
a = ap.parse_args()
base = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "m3b3", "runs")
run = a.run or sorted(glob.glob(os.path.join(base, "calib-*")))[-1]
out = os.path.join(base, "proto-" + time.strftime("%Y%m%d-%H%M%S"))
os.makedirs(out, exist_ok=True)
W4, H4, WR, HR, S = 3840, 2160, 2560, 1440, 1.5
NEAR = 0.05
report = []


def say(s=""):
    print(s)
    report.append(s)


# ---------------- loading (fetch_calib.py's formats) ----------------
def detile4_x(x):
    x &= 127
    return ((x << 2) & 0x0C) ^ ((x << 5) & 0x380) ^ ((x << 4) & 0x400) ^ ((x << 6) & 0x800) ^ ((x << 9) & 0xA000)


def detile4_y(y):
    y &= 127
    return ((y << 4) & 0x70) ^ ((y << 5) & 0xF00) ^ ((y << 9) & 0x1000) ^ ((y << 8) & 0x4000)


_xs, _ys = np.arange(W4, dtype=np.int64), np.arange(H4, dtype=np.int64)
_dx = np.array([detile4_x(int(x)) for x in range(128)], dtype=np.int64)[_xs & 127]
_dy = np.array([detile4_y(int(y)) for y in range(128)], dtype=np.int64)[_ys & 127]
INDEX = ((_ys >> 7)[:, None] * (W4 // 128) * 65536 + (_xs >> 7)[None, :] * 65536 + (_dx[None, :] ^ _dy[:, None])) >> 2

frames, mvs, depths = {}, {}, {}
for p in glob.glob(os.path.join(run, "gta6-cal-frame-*.raw")):
    seq = int(re.search(r"-(\d+)\.raw$", p).group(1))
    frames[seq] = np.fromfile(p, dtype=np.uint32)[INDEX].view(np.uint8).reshape(H4, W4, 4)[..., :3].astype(np.float32)
for p in glob.glob(os.path.join(run, "gta6-cal-mv-*.bin")):
    seq = int(re.search(r"-(\d+)\.bin$", p).group(1))
    raw = np.fromfile(p, dtype=np.uint32).reshape(HR, WR, 2)
    if not raw.any():
        continue  # an empty slot (item 48)
    mvs[seq] = np.frombuffer(raw[..., 0].tobytes(), dtype=np.float16).astype(np.float32).reshape(HR, WR, 2)
    depths[seq] = raw[..., 1].copy().view(np.float32)
say(f"run {run}\nframes {sorted(frames)}  vectors+depth {sorted(mvs)}")


# ---------------- helpers ----------------
def bilinear(img, x, y):
    """img (H, W, C) sampled at float pixel positions (clamped)"""
    H, W = img.shape[:2]
    x = np.clip(x, 0, W - 1.001)
    y = np.clip(y, 0, H - 1.001)
    x0, y0 = np.floor(x).astype(np.int64), np.floor(y).astype(np.int64)
    fx, fy = (x - x0)[..., None], (y - y0)[..., None]
    return (img[y0, x0] * (1 - fx) * (1 - fy) + img[y0, x0 + 1] * fx * (1 - fy) + img[y0 + 1, x0] * (1 - fx) * fy +
            img[y0 + 1, x0 + 1] * fx * fy)


def nearest(img, x, y):
    H, W = img.shape[:2]
    return img[np.clip(np.rint(y).astype(np.int64), 0, H - 1), np.clip(np.rint(x).astype(np.int64), 0, W - 1)]


def metres(d):
    return np.where(d > 0, NEAR / np.maximum(d, 1e-12), 1e5)  # sky (0) = very far


yr, xr = np.mgrid[0:HR, 0:WR].astype(np.float32)
y4, x4 = np.mgrid[0:H4, 0:W4].astype(np.float32)


def compose_motion(k):
    """B = k+1 -> A = k-1 motion at B's texels, render px"""
    mB, mk = mvs[k + 1], mvs[k]
    return mB + bilinear(mk, xr + mB[..., 0], yr + mB[..., 1])


def dilate_nearest(M, D):
    """each texel takes the motion of the nearest-depth (largest reversed-Z) texel in its 3x3"""
    best_d, best_m = D.copy(), M.copy()
    for oy in (-1, 0, 1):
        for ox in (-1, 0, 1):
            if ox == 0 and oy == 0:
                continue
            d = np.roll(np.roll(D, oy, 0), ox, 1)
            m = np.roll(np.roll(M, oy, 0), ox, 1)
            take = d > best_d
            best_d = np.where(take, d, best_d)
            best_m = np.where(take[..., None], m, best_m)
    return best_m, best_d


def pyramid_fill(M, D, valid):
    """fill invalid texels with the FARTHEST valid motion around them (coarse-to-fine), so an uncovered area takes
    the background's motion, not the occluder's"""
    levels = [(M, D, valid)]
    while levels[-1][2].mean() < 1.0 and min(levels[-1][0].shape[:2]) > 4:
        m, d, v = levels[-1]
        h, w = (m.shape[0] // 2) * 2, (m.shape[1] // 2) * 2
        m, d, v = m[:h, :w], d[:h, :w], v[:h, :w]
        # per 2x2 block: among the valid children, the one with the SMALLEST reversed-Z depth (farthest)
        dd = np.where(v, d, np.inf).reshape(h // 2, 2, w // 2, 2).transpose(0, 2, 1, 3).reshape(h // 2, w // 2, 4)
        mm = m.reshape(h // 2, 2, w // 2, 2, 2).transpose(0, 2, 1, 3, 4).reshape(h // 2, w // 2, 4, 2)
        idx = np.argmin(dd, axis=2)
        vv = np.isfinite(np.take_along_axis(dd, idx[..., None], 2)[..., 0])
        levels.append((np.take_along_axis(mm, idx[..., None, None], 2)[:, :, 0],
                       np.where(vv, np.take_along_axis(dd, idx[..., None], 2)[..., 0], 0), vv))
    for i in range(len(levels) - 2, -1, -1):
        m, d, v = levels[i]
        pm, pd, pv = levels[i + 1]
        up_m = np.repeat(np.repeat(pm, 2, 0), 2, 1)
        up_d = np.repeat(np.repeat(pd, 2, 0), 2, 1)
        up_v = np.repeat(np.repeat(pv, 2, 0), 2, 1)
        H, W = m.shape[:2]
        up_m = np.pad(up_m, ((0, H - up_m.shape[0]), (0, W - up_m.shape[1]), (0, 0)), mode="edge")
        up_d = np.pad(up_d, ((0, H - up_d.shape[0]), (0, W - up_d.shape[1])), mode="edge")
        up_v = np.pad(up_v, ((0, H - up_v.shape[0]), (0, W - up_v.shape[1])), mode="edge")
        fill = ~v & up_v
        levels[i] = (np.where(fill[..., None], up_m, m), np.where(fill, up_d, d), v | fill)
    return levels[0]


def scatter_to_t(M, D, t):
    """B's texels moved to their position at time t (x + (1 - t) M); the nearest wins each target texel.
    --splat 1: each texel to its rounded target; --splat 2: to the 2x2 texels around its exact target, which closes
    the one-texel cracks a stretching motion field leaves (cracks otherwise get the hole fill's coarse blocks)"""
    fx = xr + (1 - t) * M[..., 0]
    fy = yr + (1 - t) * M[..., 1]
    if a.splat == 1:
        offs = [(np.rint(fx), np.rint(fy))]
    else:
        x0, y0 = np.floor(fx), np.floor(fy)
        offs = [(x0, y0), (x0 + 1, y0), (x0, y0 + 1), (x0 + 1, y0 + 1)]
    Mt = np.zeros((HR * WR, 2), dtype=np.float32)
    Dt = np.zeros(HR * WR, dtype=np.float32)
    hit = np.zeros(HR * WR, dtype=bool)
    tx = np.concatenate([o[0].astype(np.int64).ravel() for o in offs])
    ty = np.concatenate([o[1].astype(np.int64).ravel() for o in offs])
    dd = np.tile(D.ravel(), len(offs))
    mm = np.tile(M.reshape(-1, 2), (len(offs), 1))
    ok = (tx >= 0) & (tx < WR) & (ty >= 0) & (ty < HR)
    order = np.argsort(dd[ok], kind="stable")  # far first, near last: the last write wins
    tgt = (ty[ok] * WR + tx[ok])[order]
    Mt[tgt] = mm[ok][order]
    Dt[tgt] = dd[ok][order]
    hit[tgt] = True
    return Mt.reshape(HR, WR, 2), Dt.reshape(HR, WR), hit.reshape(HR, WR)


def to4k(field):
    return field[np.clip((y4 / S).astype(np.int64), 0, HR - 1), np.clip((x4 / S).astype(np.int64), 0, WR - 1)]


def interpolate(k, t):
    A, B = frames[k - 1], frames[k + 1]
    M = compose_motion(k)
    DB = depths[k + 1]
    Md, Dd = dilate_nearest(M, DB)
    Mt, Dt, hit = scatter_to_t(Md, Dd, t)
    holes = ~hit
    Mt, Dt, _ = pyramid_fill(Mt, Dt, hit)
    # per 4K pixel
    m4, d4, h4 = to4k(Mt), to4k(Dt), to4k(holes)
    qAx, qAy = x4 + t * S * m4[..., 0], y4 + t * S * m4[..., 1]
    qBx, qBy = x4 - (1 - t) * S * m4[..., 0], y4 - (1 - t) * S * m4[..., 1]
    cA, cB = bilinear(A, qAx, qAy), bilinear(B, qBx, qBy)
    z_point = metres(d4)
    visA = np.ones((H4, W4), dtype=bool)
    if (k - 1) in depths:  # is the point hidden in A by something nearer?
        zA = metres(nearest(depths[k - 1], qAx / S, qAy / S))
        vf, vo = (float(v) for v in a.vis.split(","))
        visA = zA > z_point * vf - vo
        if a.vis2:
            # two-sided: A shows something much FARTHER than the point at qA -> the point was not there (wrong vector
            # near an occluder, or an overlay like a shadow) -> do not trust A
            hf, ho = (float(v) for v in a.vis2.split(","))
            visA &= zA < z_point * hf + ho
    inA = (qAx >= 0) & (qAx <= W4 - 1) & (qAy >= 0) & (qAy <= H4 - 1)
    inB = (qBx >= 0) & (qBx <= W4 - 1) & (qBy >= 0) & (qBy <= H4 - 1)
    visA &= inA
    # covered texels are visible in B (they came from it); holes are what B hides -> A (if it shows them)
    visB = ~h4 & inB
    wA = np.where(visA & visB, 1 - t, np.where(visA, 1.0, np.where(visB, 0.0, 1 - t)))
    out = cA * wA[..., None] + cB * (1 - wA)[..., None]
    # the HUD: identical in A and B at the same place while the scene moves under it -> keep it in place
    static = (np.abs(A - B).max(axis=2) < 3) & (np.hypot(m4[..., 0], m4[..., 1]) * S > 2)
    out = np.where(static[..., None], (A + B) / 2, out)
    # --consistency: where both warped samples are valid, use the pair that agrees better - the warped one (the world)
    # or A and B at the same place (overlays the vectors do not describe: the minimap's moving map, HUD markers)
    unwarped = np.zeros((H4, W4), dtype=bool)
    if a.consistency:
        dw = np.abs(cA - cB).max(axis=2)
        du = np.abs(A - B).max(axis=2)
        if a.consistency == 1:
            unwarped = visA & visB & (du < 0.6 * dw) & (du < 64)
        else:  # strict: the same place barely changed AND the warped pair clearly disagrees
            unwarped = visA & visB & (du < 0.25 * dw) & (du < 24) & (dw > 48)
        out = np.where(unwarped[..., None], A * (1 - t) + B * t, out)
    stats = {"holes %": holes.mean() * 100, "A-hidden %": (~visA).mean() * 100, "static %": static.mean() * 100,
             "unwarped %": unwarped.mean() * 100}
    global DEBUG
    # debug picture: red = hole (no B texel landed), green = visible in A, blue = motion length (0..64 px)
    DEBUG = np.stack([h4 * 255.0, visA * 255.0, np.clip(np.hypot(m4[..., 0], m4[..., 1]) * S * 4, 0, 255)], axis=2)
    return out, stats, M


def naive(k, t):
    A, B = frames[k - 1], frames[k + 1]
    m4 = to4k(compose_motion(k))
    cA = bilinear(A, x4 + t * S * m4[..., 0], y4 + t * S * m4[..., 1])
    cB = bilinear(B, x4 - (1 - t) * S * m4[..., 0], y4 - (1 - t) * S * m4[..., 1])
    return cA * (1 - t) + cB * t


def luma(img):
    return img[..., 0] * 0.2126 + img[..., 1] * 0.7152 + img[..., 2] * 0.0722


def edge_band(k, width_px=48):
    """4K pixels within width of a big depth step in frame k (the character's outline etc.) - where the aura lives"""
    if k not in depths:
        return None
    z = np.log(metres(depths[k]))
    gx_ = np.abs(np.diff(z, axis=1, append=z[:, -1:]))
    gy_ = np.abs(np.diff(z, axis=0, append=z[-1:, :]))
    e = (gx_ > 0.5) | (gy_ > 0.5)
    r = int(width_px / S)
    band = e.copy()
    for _ in range(r):
        band = band | np.roll(band, 1, 0) | np.roll(band, -1, 0) | np.roll(band, 1, 1) | np.roll(band, -1, 1)
    return to4k(band)


# ---------------- run ----------------
inner = (slice(96, H4 - 96), slice(160, W4 - 160))
sheet_rows = []
for k in sorted(frames):
    if (k - 1) not in frames or (k + 1) not in frames or k not in mvs or (k + 1) not in mvs:
        continue
    if {k - 1, k, k + 1} & set(a.bad):
        say(f"\n(frame {k}: skipped - uses a frame marked bad)")
        continue
    if a.only and k not in a.only:
        continue
    say(f"\n== frame {k} from {k - 1} and {k + 1} at t={a.t} ==")
    truth = frames[k]
    t0 = time.time()
    res = {"blend": (frames[k - 1] + frames[k + 1]) / 2, "naive": naive(k, a.t)}
    mv_out, stats, M = interpolate(k, a.t)
    res["mvfg"] = mv_out
    say(f"  mvfg: {time.time() - t0:.1f} s on the PC; " + ", ".join(f"{n} {v:.2f}" for n, v in stats.items()) +
        f"; |B->A motion| p50 {np.median(np.hypot(M[..., 0], M[..., 1])) * S:.0f} 4K px")
    band = edge_band(k)
    for name, img in res.items():
        err = np.abs(luma(img) - luma(truth))
        line = f"  {name:6s}: mean |error| {err[inner].mean():6.2f}"
        if band is not None:
            line += f" | near depth edges {err[inner][band[inner]].mean():6.2f} ({band[inner].mean() * 100:.0f}% of pixels)"
        mse = np.mean((img[inner] - truth[inner]) ** 2)
        line += f" | PSNR {10 * np.log10(255 ** 2 / max(mse, 1e-9)):5.2f} dB"
        say(line)
    # crops: around the biggest depth step near the centre (the character)
    cy, cx = H4 // 2, W4 // 2
    if band is not None:
        ys_, xs_ = np.nonzero(band[H4 // 4:3 * H4 // 4, W4 // 4:3 * W4 // 4])
        if ys_.size:
            cy, cx = int(np.median(ys_)) + H4 // 4, int(np.median(xs_)) + W4 // 4
    if a.crop:
        cx, cy = (int(v) for v in a.crop.split(","))
    cy, cx = min(max(cy, 360), H4 - 360), min(max(cx, 640), W4 - 640)
    crop = (slice(cy - 360, cy + 360), slice(cx - 640, cx + 640))
    tiles = [("truth", truth)] + [(n, res[n]) for n in ("blend", "naive", "mvfg")]
    tiles += [(f"|{n} - truth|", np.abs(res[n] - truth) * 2) for n in ("mvfg",)]
    tiles += [("debug: R hole, G visible in A, B |motion|", DEBUG)]
    for n, img in tiles:
        Image.fromarray(np.clip(img[crop], 0, 255).astype(np.uint8)).save(
            os.path.join(out, f"{k}-{n.strip('|').replace(' - truth', '-err')}.png"))
    sheet_rows.append((k, tiles, crop))

if sheet_rows:
    tw, th = 640, 360
    sheet = Image.new("RGB", (3 * tw, len(sheet_rows) * 2 * (th + 20)), (0, 0, 0))
    dr = ImageDraw.Draw(sheet)
    for r, (k, tiles, crop) in enumerate(sheet_rows):
        for i, (n, img) in enumerate(tiles):
            x, y = (i % 3) * tw, (r * 2 + i // 3) * (th + 20)
            sheet.paste(Image.fromarray(np.clip(img[crop], 0, 255).astype(np.uint8)).resize((tw, th)), (x, y + 20))
            dr.text((x + 6, y + 4), f"frame {k}: {n}", fill=(255, 255, 0))
    sheet.save(os.path.join(out, "sheet.png"))
open(os.path.join(out, "report.txt"), "w").write("\n".join(report) + "\n")
print(f"wrote {out}")
