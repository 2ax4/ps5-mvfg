"""dcb_sizes.py - in one dcbprobe frame dump (a manual dump: probe 9 copies every link's descriptor tables, compute
shaders' too), compare each image's size and tiling as it is WRITTEN (colour targets CB0..7: CB_COLORn_ATTRIB2 /
ATTRIB3; the depth target: DB_DEPTH_SIZE_XY / DB_Z_INFO) with how later passes READ it (T# descriptors in the tables
their user data points at). Built for the GAME TAA L3+R3 garbage (2026-12-03): after a live render-size change, some
pass reads or writes an image with the launch size or tiling. Read-only, PC side.

usage: python -I dcb_sizes.py ps5-dcb.bin ps5-dcb.txt [--sizes] [--all]

Prints:
  - every read whose base was last written with another size or tiling (the stale side is the one whose size is not
    the render size in use), grouped by (base, written layout, read layout), with the passes' shaders;
  - bases read with two layouts in one frame and never written in it;
  - with --sizes, how often each image size appears as a target and as a read (2560x1440 at a 1080 render stands out).
Registers (gfx10.3, offsets in their space as the dump's tables hold them): CB_COLORn_BASE 0x318 + 15n, INFO 0x31c +
15n, BASE_EXT 0x390 + n, ATTRIB2 0x3b0 + n (MIP0_HEIGHT[13:0] / MIP0_WIDTH[27:14], size - 1), ATTRIB3 0x3b8 + n
(COLOR_SW_MODE[18:14]); CB_TARGET_MASK 0x8e; DB_DEPTH_SIZE_XY 0x7 (X_MAX[13:0], Y_MAX[29:16]), DB_Z_INFO 0x10
(FORMAT[1:0], SW_MODE[8:4]), DB_Z_READ_BASE 0x12 / _HI 0x1a, DB_Z_WRITE_BASE 0x14 / _HI 0x1c; SH user data PS 0xc..0x2b,
compute 0x240..0x24f. T#: base >> 8 in dwords 0-1, FORMAT d1[28:20], WIDTH d1[31:30] + d2[11:0] (- 1), HEIGHT d2[27:14]
(- 1), SW_MODE d3[24:20], TYPE d3[31:28] (9 2D, 10 3D, 13 2D array).
"""
import argparse
import collections
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dcb_probe_decode import Walker, records, words  # noqa: E402

CB_BASE, CB_INFO, CB_BASE_EXT, CB_ATTRIB2, CB_ATTRIB3, CB_TARGET_MASK = 0x318, 0x31c, 0x390, 0x3b0, 0x3b8, 0x8e
DB_SIZE_XY, DB_Z_INFO, DB_Z_READ_BASE, DB_Z_READ_BASE_HI, DB_Z_WRITE_BASE, DB_Z_WRITE_BASE_HI = 0x7, 0x10, 0x12, 0x1a, 0x14, 0x1c
PS_UD = range(0xc, 0x2c)
CS_UD = range(0x240, 0x250)
PS_LO, PS_HI, CS_LO, CS_HI = 0x8, 0x9, 0x20c, 0x20d
T_TYPES = {9: "2D", 10: "3D", 13: "2Darr"}


class Snaps(list):
    """the walker's event list; each append also snapshots the registers this tool needs"""

    def __init__(self, wk):
        super().__init__()
        self.wk, self.snaps = wk, []

    def append(self, ev):
        super().append(ev)
        c, s = self.wk.ctx, self.wk.sh
        if ev[0] == "draw":
            mask = c.get(CB_TARGET_MASK, 0xffffffff)
            cbs = []
            for n in range(8):
                if not (mask >> (4 * n)) & 0xf:
                    continue
                info = c.get(CB_INFO + 15 * n, 0)
                lo = c.get(CB_BASE + 15 * n, 0)
                if not lo or not (info >> 2) & 0x1f:  # no base / FORMAT 0 (COLOR_INVALID): not bound
                    continue
                base = (lo | (c.get(CB_BASE_EXT + n, 0) & 0xff) << 32) << 8
                a2, a3 = c.get(CB_ATTRIB2 + n, 0), c.get(CB_ATTRIB3 + n, 0)
                cbs.append((base, ((a2 >> 14) & 0x3fff) + 1, (a2 & 0x3fff) + 1, (a3 >> 14) & 0x1f, f"cb{n} fmt {(info >> 2) & 0x1f}"))
            zi = c.get(DB_Z_INFO, 0)
            if zi & 3:
                xy = c.get(DB_SIZE_XY, 0)
                for lo_r, hi_r, what in ((DB_Z_WRITE_BASE, DB_Z_WRITE_BASE_HI, "depth"),):
                    lo = c.get(lo_r, 0)
                    if lo:
                        base = (lo | (c.get(hi_r, 0) & 0xff) << 32) << 8
                        cbs.append((base, (xy & 0x3fff) + 1, ((xy >> 16) & 0x3fff) + 1, (zi >> 4) & 0x1f, f"{what} fmt {zi & 3}"))
            ud = tuple(s.get(r) for r in PS_UD)
        else:
            cbs = []
            ud = tuple(s.get(r) for r in CS_UD)
        self.snaps.append((cbs, ud))


def tsharps(b):
    out = []
    for o in range(0, len(b) - 31, 16):  # tables mix 16-byte V# and 32-byte T#: T# start on 16 bytes
        d = struct.unpack_from("<8I", b, o)
        typ = d[3] >> 28
        if typ not in T_TYPES:
            continue
        base = ((d[1] & 0xff) << 32 | d[0]) << 8
        if not 0x100000000 <= base < 0x1000000000000:  # 48-bit: the texture pool lives at 0x800_0000_0000 and up
            continue
        w = ((d[1] >> 30) | ((d[2] & 0xfff) << 2)) + 1
        h = ((d[2] >> 14) & 0x3fff) + 1
        if w > 8192 or h > 8192:  # a buffer descriptor read as a T#
            continue
        out.append((base, w, h, (d[3] >> 20) & 0x1f, f"T# {T_TYPES[typ]} fmt {(d[1] >> 20) & 0x1ff}", o))
    return out


def ud_ptrs(ud):
    ptrs = []
    for j in range(len(ud) - 1):
        if ud[j] is not None and ud[j + 1] is not None:
            q = (ud[j + 1] & 0xffff) << 32 | ud[j]
            if 0x1000000000 <= q < 0x1100000000 and q not in ptrs:
                ptrs.append(q)
    return ptrs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("bin")
    ap.add_argument("txt")
    ap.add_argument("--sizes", action="store_true", help="a histogram of the sizes written and read")
    ap.add_argument("--all", action="store_true", help="every mismatch line, not the first 80 groups")
    a = ap.parse_args()
    txt = open(a.txt, encoding="utf-8", errors="replace").read()
    up = re.search(r"up before (0x[0-9a-f]+) after (0x[0-9a-f]+)", txt)
    up0, up1 = (int(up.group(1), 16), int(up.group(2), 16)) if up else (0, 0)
    nup = re.search(r"next apply 1: cb 0x[0-9a-f]+ up before (0x[0-9a-f]+) after (0x[0-9a-f]+)", txt)
    nup0, nup1 = (int(nup.group(1), 16), int(nup.group(2), 16)) if nup else (0, 0)
    for line in txt.splitlines():
        if "descriptor-table copies" in line or "chain walk:" in line or line.startswith("captured "):
            print(line)

    tables, calls, links, subs, flip, udmem = {}, {}, [], [], None, {}
    for kind, index, addr, b in records(open(a.bin, "rb").read()):
        if kind == 1:
            subs.append((index, addr, words(b)))
        elif kind == 2:
            tables[addr] = b
        elif kind == 3:
            calls[addr] = words(b)
        elif kind == 4:
            flip = (addr, words(b))
        elif kind == 7:
            links.append((index >> 16, index & 0xffff, addr, words(b)))
        elif kind == 8:
            udmem[addr] = b
    if links:
        inside = lambda x: x and any(ad <= x < ad + 4 * len(w) for _, _, ad, w in links)
        r0, r1 = (nup0, nup1) if inside(nup0) else ((up0, up1) if inside(up0) else (0, 0))
        up0, up1, nup0, nup1 = r0, r1, 0, 0
    wk = Walker(tables, calls, True, up0, up1, nup0, nup1)
    wk.events = Snaps(wk)
    if links:
        for kk, li, ad, w in sorted(links):
            wk.walk(w, ad, f"k{kk}.{li}")
    else:
        for k, ad, w in subs:
            wk.walk(w, ad, f"s{k}")
    if flip:
        wk.walk(flip[1], flip[0], "flip")
    evs, snaps = list(wk.events), wk.events.snaps
    print(f"\n{len(evs)} draws / dispatches; {len(udmem)} descriptor tables in the dump")

    last_write = {}   # base -> (w, h, sw, what, event)
    reads_nowrite = collections.defaultdict(set)  # base -> {(w, h, sw)} read before / without a write in the frame
    groups = collections.OrderedDict()
    hist_w, hist_r = collections.Counter(), collections.Counter()
    no_table = 0
    for i, (ev, (cbs, ud)) in enumerate(zip(evs, snaps)):
        kind, where, pos, op, _b, _info, _mask, prog, phase = ev
        for base, w, h, sw, what in cbs:
            last_write[base] = (w, h, sw, what, i)
            hist_w[(w, h)] += 1
        for q in ud_ptrs(ud):
            b = udmem.get(q)
            if b is None:
                no_table += 1
                continue
            for base, w, h, sw, what, off in tsharps(b):
                hist_r[(w, h)] += 1
                lw = last_write.get(base)
                if lw is None:
                    reads_nowrite[base].add((w, h, sw))
                    continue
                if (lw[0], lw[1]) != (w, h) or lw[2] != sw:
                    key = (base, lw[:3], (w, h, sw))
                    g = groups.setdefault(key, {"n": 0, "first": (i, where, pos, kind, prog, phase, what, q, off),
                                                "writer": lw, "progs": collections.Counter()})
                    g["n"] += 1
                    g["progs"][prog] += 1
    print(f"tables not in the dump for {no_table} pointer(s)")

    print(f"\nreads of an image with ANOTHER size / tiling than it was last written with: {len(groups)} group(s)")
    for k, (key, g) in enumerate(groups.items()):
        if k >= 80 and not a.all:
            print(f"   ... {len(groups) - 80} more (--all)")
            break
        base, (ww, wh, wsw), (rw, rh, rsw) = key
        i, where, pos, kind, prog, phase, what, q, off = g["first"]
        lw = g["writer"]
        wev = evs[lw[4]]
        print(f"  {base:#x}: written {ww}x{wh} sw {wsw} ({lw[3]}, event {lw[4]} {wev[1]}@{wev[2]} prog {wev[7]:#x}) "
              f"-> read {rw}x{rh} sw {rsw} ({what}) x{g['n']}, first event {i} {kind} {where}@{pos} [{phase}] "
              f"prog {prog:#x} table {q:#x}+{off}; readers " + ", ".join(f"{p:#x}x{n}" for p, n in g["progs"].most_common(4)))

    multi = {b: s for b, s in reads_nowrite.items() if len({(w, h) for w, h, _ in s}) > 1 or len({sw for *_, sw in s}) > 1}
    print(f"\nbases read with more than one layout and not written in this frame (before the read): {len(multi)}")
    for b, s in list(multi.items())[:40]:
        print(f"  {b:#x}: " + "; ".join(f"{w}x{h} sw {sw}" for w, h, sw in sorted(s)))

    if a.sizes:
        print("\nsizes written (colour / depth targets):")
        for (w, h), n in sorted(hist_w.items(), key=lambda x: -x[1])[:40]:
            print(f"  {w}x{h}: {n}")
        print("sizes read (T#):")
        for (w, h), n in sorted(hist_r.items(), key=lambda x: -x[1])[:40]:
            print(f"  {w}x{h}: {n}")


if __name__ == "__main__":
    main()
