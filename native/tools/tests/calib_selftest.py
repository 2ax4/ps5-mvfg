"""Self-test for fetch_calib.py: builds a synthetic calibration run with a KNOWN convention and checks the tool finds
it. Frames 100..102 (tiled like the console's), each the previous one moved by a known 4K-pixel shift; the vectors in
slot seq belong to frame seq+1 (H1), stored as render pixels pointing from the current frame to the previous one
(F_cur(p) = F_prev(p + 1.5 * m)). Expected: H1, sx +1, sy +1, the scale sweep's minimum at 1.5.
usage: python -I tests/calib_selftest.py <empty dir>
"""
import os
import struct
import subprocess
import sys

import numpy as np

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
W4, H4, H4A, WR, HR = 3840, 2160, 2176, 2560, 1440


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

rng = np.random.default_rng(1)
big = rng.integers(0, 255, size=(H4 // 8 + 40, W4 // 8 + 40, 3), dtype=np.uint8)
big = np.kron(big, np.ones((8, 8, 1), dtype=np.uint8))  # 8x8 blocks: something to align on
shifts = {100: (0, 0), 101: (24, -12), 102: (48, -24)}  # frame k's content = base moved right/up by the shift


def frame(k):
    sx, sy = shifts[k]
    return big[160 - sy:160 - sy + H4, 160 - sx:160 - sx + W4]


def tile(img):
    rgba = np.zeros((H4, W4, 4), dtype=np.uint8)
    rgba[..., :3] = img
    raw = np.zeros(W4 * H4A, dtype=np.uint32)
    raw[INDEX.ravel()] = rgba.reshape(-1, 4).view(np.uint32).ravel()
    return raw.tobytes()


def qw(vals):
    return " ".join(f"{q:016x}" for q in struct.unpack("<7Q", struct.pack("<14f", *vals)))


lines = []
for i, seq in enumerate((100, 101, 102)):
    open(os.path.join(out, f"gta6-cal-frame-{i}-{seq}.raw"), "wb").write(tile(frame(seq)))
    nxt = seq + 1
    if nxt in shifts:  # H1: slot seq holds frame seq+1's vectors: cur = nxt, prev = seq
        ddx = (shifts[nxt][0] - shifts[seq][0]) / 1.5
        ddy = (shifts[nxt][1] - shifts[seq][1]) / 1.5
    else:
        ddx = ddy = 0.0
    m = np.zeros((HR, WR, 2), dtype=np.float16)
    m[..., 0], m[..., 1] = -ddx, -ddy  # F_cur(p) = F_prev(p - shift) = F_prev(p + 1.5 m)
    d = np.full((HR, WR), 0.01, dtype=np.float32)
    packed = np.zeros((HR, WR, 2), dtype=np.uint32)
    packed[..., 0] = m.view(np.uint32).reshape(HR, WR)
    packed[..., 1] = d.view(np.uint32)
    open(os.path.join(out, f"gta6-cal-mv-{i}-{seq}.bin"), "wb").write(packed.tobytes())
    fl = lambda n: [0, 0, 0, 0, 25.0, 0, 0.05, 10000, 0.57, 0, 0.1 * (n % 3), -0.1 * (n % 2), 0, 0]
    lines.append(f"{i} seq {seq} ran 1 | motion 0 0 0 0 0 0 0 0 | depth 0 0 0 0 0 0 0 0 | flip {seq} calls {seq} tsc 1 "
                 f"in+0x28..0x5f {qw(fl(seq))} | flip {seq + 1} calls {seq + 1} tsc 2 in+0x28..0x5f {qw(fl(seq + 1))}")
open(os.path.join(out, "index.txt"), "w").write("\n".join(lines) + "\n")
tool = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fetch_calib.py")
r = subprocess.run([sys.executable, "-I", tool, "--dir", out], capture_output=True, text=True)
print(r.stdout[-3500:], r.stderr[-2000:])
rep = open(os.path.join(out, "report.txt")).read()
ok = "pairing: H1" in rep and "sx +1 sy +1" in rep
sweep = [l for l in rep.splitlines() if l.strip().startswith("scale ")]
best = min(sweep, key=lambda l: float(l.split(":")[1]))
ok = ok and "1.500" in best
print("SELFTEST", "PASS" if ok else "FAIL", "| best scale line:", best.strip())
