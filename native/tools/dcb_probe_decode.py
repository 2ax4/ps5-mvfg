"""dcb_probe_decode.py - decode dcbprobe's dump of what the game submitted for one frame (native/m3b3/dcbprobe.inc):
the frame as passes (consecutive draws into one colour target), which of them draw into a display buffer, and where the
upscaler sits - to tell whether the UI is drawn straight into the display buffer after the scene (a UI-free copy
before the first UI draw works) or composited from its own target by one pass. Read-only, PC side.

usage: python -I dcb_probe_decode.py ps5-dcb.bin ps5-dcb.txt [--draws] [--all-passes] [--table-count pairs|dwords]

The dump (ps5vk's hang-dump sections: u32 kind, u32 index, u64 address, u64 bytes, then the bytes): kind 1 a submitted
command buffer (index = submission number, in order), kind 2 a register table a table-load packet points at (index =
its opcode; records u16 register, u16 pad, u32 value - ps5vk_private.h struct ps5vk_agc_register), kind 3 a buffer an
INDIRECT_BUFFER packet calls or chains to, kind 4 the flip's own buffer. Registers are offsets in their space, as AGC's
tables hold them: context CB_COLOR0_BASE 0x318 (ps5vk_draw.c), CB_COLOR0_INFO 0x31c, CB_COLOR0_BASE_EXT 0x390,
CB_TARGET_MASK 0x8e; SH SPI_SHADER_PGM_LO_PS 0x8 / HI 0x9; compute COMPUTE_PGM_LO 0x20c / HI 0x20d (SH space).
"""
import argparse
import collections
import re
import struct

DRAWS = {0x27: "DRAW_INDEX_2", 0x2d: "DRAW_INDEX_AUTO", 0x35: "DRAW_INDEX_OFFSET_2", 0x24: "DRAW_INDIRECT",
         0x25: "DRAW_INDEX_INDIRECT", 0x2c: "DRAW_INDIRECT_MULTI", 0x38: "DRAW_INDEX_INDIRECT_MULTI",
         0x2a: "DRAW_INDEX_MULTI_AUTO", 0x2e: "DRAW_INDEX_IMMD?"}
TABLE_LOADS = {0x9f: "ctx", 0x63: "sh", 0x64: "uc"}  # opcode -> register space (checked by the histogram below)
CALLS = (0x3f, 0x33)
CB0_BASE, CB0_INFO, CB0_BASE_EXT, CB_TARGET_MASK = 0x318, 0x31c, 0x390, 0x8e
PS_LO, PS_HI, CS_LO, CS_HI = 0x8, 0x9, 0x20c, 0x20d


def records(data):
    hdr = struct.Struct("<IIQQ")
    off = 0
    while off + hdr.size <= len(data):
        kind, index, addr, n = hdr.unpack_from(data, off)
        off += hdr.size
        yield kind, index, addr, data[off:off + n]
        off += n


def words(b):
    return struct.unpack_from(f"<{len(b) // 4}I", b)


def table_regs(b):
    for i in range(0, len(b) - 7, 8):
        reg, _pad, val = struct.unpack_from("<HHI", b, i)
        yield reg, val


class Walker:
    """walks packets as the GPU would: register state carried across buffers, calls / chains followed"""

    def __init__(self, tables, calls, pairs_count, up0, up1, nup0=0, nup1=0):
        self.tables, self.calls, self.pairs_count = tables, calls, pairs_count
        self.up0, self.up1, self.nup0, self.nup1 = up0, up1, nup0, nup1
        self.phase = "before the upscaler" if up0 else "?"
        self.ctx, self.sh, self.uc = {}, {}, {}
        self.events = []
        self.ud = []  # per event: the pixel shader's user data (SH 0xc .. 0x2b) at that draw
        self.ops = collections.Counter()
        self.table_hist = collections.defaultdict(collections.Counter)
        self.missing_tables = self.missing_calls = 0

    def apply_table(self, op, addr, count):
        b = self.tables.get(addr)
        if b is None:
            self.missing_tables += 1
            return
        space = {"ctx": self.ctx, "sh": self.sh, "uc": self.uc}[TABLE_LOADS[op]]
        recs = list(table_regs(b))
        for reading, n in (("pairs", count), ("dwords", count // 2)):
            for reg, _val in recs[:n]:
                for name, r in (("CB0_BASE", CB0_BASE), ("CB_TARGET_MASK", CB_TARGET_MASK), ("PS_LO", PS_LO),
                                ("CS_LO", CS_LO)):
                    if reg == r:
                        self.table_hist[(op, reading)][name] += 1
        for reg, val in recs[:count if self.pairs_count else count // 2]:
            space[reg] = val

    def cb0(self):
        base = (self.ctx.get(CB0_BASE, 0) | (self.ctx.get(CB0_BASE_EXT, 0) & 0xff) << 32) << 8
        return base, self.ctx.get(CB0_INFO, 0), self.ctx.get(CB_TARGET_MASK, 0xffffffff) & 0xf

    def walk(self, w, base_addr, where, depth=0):
        i = 0
        while i < len(w):
            addr = base_addr + 4 * i
            if self.up0 and self.phase in ("before the upscaler", "UPSCALER"):
                if self.up0 <= addr < self.up1:
                    self.phase = "UPSCALER"
                elif addr >= self.up1 and self.phase == "UPSCALER":
                    self.phase = "after the upscaler"
            # the next frame's upscaler (logged by the probe): what follows it belongs to the next frame
            if self.nup0 and self.phase in ("after the upscaler", "NEXT frame's upscaler"):
                if self.nup0 <= addr < max(self.nup1, self.nup0 + 4):
                    self.phase = "NEXT frame's upscaler"
                elif addr >= self.nup1 and self.phase == "NEXT frame's upscaler":
                    self.phase = "next frame"
            h = w[i]
            t = h >> 30
            size = 1 if (t == 2 or h == 0xffff1000) else ((h >> 16) & 0x3fff) + 2  # 0xffff1000: a one-word NOP
            if t == 1 or size > len(w) - i:
                self.ops["(stop: bad header)"] += 1
                return
            if t == 3:
                op = (h >> 8) & 0xff
                body = w[i + 1:i + size]
                self.ops[op] += 1
                if op in (0x69, 0x76, 0x79) and body:
                    space = {0x69: self.ctx, 0x76: self.sh, 0x79: self.uc}[op]
                    reg = body[0] & 0xffff
                    for k, v in enumerate(body[1:]):
                        space[reg + k] = v
                elif op in TABLE_LOADS and len(body) >= 4:
                    self.apply_table(op, (body[1] << 32) | (body[0] & ~3), body[3])
                elif op in CALLS and len(body) >= 3 and body[2] & (1 << 20) and where.startswith(("seg", "k")):
                    self.ops["(chain, not followed)"] += 1  # segments come in order; the probe does not copy chains
                elif op in CALLS and len(body) >= 3:
                    a = ((body[1] & 0xffff) << 32) | (body[0] & ~3)
                    cw = self.calls.get(a)
                    if cw is None:
                        self.missing_calls += 1
                    elif depth < 64:
                        self.walk(cw, a, f"{where}>{a:#x}" if depth < 3 else f"{where}>..", depth + 1)
                elif op in DRAWS:
                    base, info, mask = self.cb0()
                    ps = (self.sh.get(PS_LO, 0) | (self.sh.get(PS_HI, 0) & 0xff) << 32) << 8
                    self.events.append(("draw", where, i, op, base, info, mask, ps, self.phase))
                    self.ud.append(tuple(self.sh.get(r) for r in range(0xc, 0x2c)))
                elif op == 0x15:
                    cs = (self.sh.get(CS_LO, 0) | (self.sh.get(CS_HI, 0) & 0xff) << 32) << 8
                    self.events.append(("dispatch", where, i, op, 0, 0, 0, cs, self.phase))
                    self.ud.append(())
            i += size


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("bin")
    ap.add_argument("txt")
    ap.add_argument("--draws", action="store_true", help="every draw, not only the passes")
    ap.add_argument("--all-passes", action="store_true", help="every pass (default: the last 60 and display ones)")
    ap.add_argument("--table-count", choices=("pairs", "dwords"), default="pairs",
                    help="how a table load's count is read (see the 'table loads' lines: the reading with sensible "
                         "register hits is the real one)")
    a = ap.parse_args()
    txt = open(a.txt, encoding="utf-8", errors="replace").read()
    print(txt.rstrip())
    m = re.search(r"display buffers: game (0x[0-9a-f]+) (0x[0-9a-f]+); ours (0x[0-9a-f]+) (0x[0-9a-f]+) (0x[0-9a-f]+) "
                  r"(0x[0-9a-f]+)", txt)
    disp = {}
    if m:
        for k, name in enumerate(("game0", "game1", "ours0", "ours1", "ours2", "ours3")):
            disp[int(m.group(k + 1), 16)] = name
    up = re.search(r"up before (0x[0-9a-f]+) after (0x[0-9a-f]+)", txt)
    up0, up1 = (int(up.group(1), 16), int(up.group(2), 16)) if up else (0, 0)
    nup = re.search(r"next apply 1: cb 0x[0-9a-f]+ up before (0x[0-9a-f]+) after (0x[0-9a-f]+)", txt)
    nup0, nup1 = (int(nup.group(1), 16), int(nup.group(2), 16)) if nup else (0, 0)

    subs, tables, calls, flip, segs, region, links, udmem = [], {}, {}, None, [], None, [], {}
    for kind, index, addr, b in records(open(a.bin, "rb").read()):
        if kind == 1:
            subs.append((index, addr, words(b)))
        elif kind == 2:
            tables[addr] = b
        elif kind == 3:
            calls[addr] = words(b)
        elif kind == 4:
            flip = (addr, words(b))
        elif kind == 5:
            segs.append((index, addr, words(b)))
        elif kind == 6:
            region = (addr, words(b))
        elif kind == 7:
            links.append((index >> 16, index & 0xffff, addr, words(b)))
        elif kind == 8:
            udmem[addr] = b
    print(f"\ndump: {len(segs)} render-buffer segments ({sum(len(w) for _, _, w in segs)} words), {len(subs)} "
          f"submissions, region {'yes' if region else 'no'}, {len(tables)} tables, {len(calls)} called buffers, "
          f"flip buffer {'yes' if flip else 'no'}")
    vr = re.search(r"verified up to (0x[0-9a-f]+)", txt)
    region_ok_end = int(vr.group(1), 16) if vr else 0
    if up0:
        where_up = [f"submission {k}" for k, ad, w in subs if ad <= up0 < ad + 4 * len(w)]
        where_up += [f"segment {k}" for k, ad, w in segs if ad <= up0 < ad + 4 * len(w)]
        if region and region[0] <= up0 < region[0] + 4 * len(region[1]):
            where_up.append("the region")
        where_up += [f"called buffer {ad:#x}" for ad, w in calls.items() if ad <= up0 < ad + 4 * len(w)]
        print(f"the upscaler's words ({up0:#x}..{up1:#x}) are in: {', '.join(where_up) or 'NONE of the captured buffers'}")

    if links:
        # probe 6: the frame from its kick, link by link - the primary stream. The upscaler: whichever recorded range
        # lies in the links (frame N's apply, or the next one's)
        inside = lambda x: x and any(ad <= x < ad + 4 * len(w) for _, _, ad, w in links)
        r0, r1 = (nup0, nup1) if inside(nup0) else ((up0, up1) if inside(up0) else (0, 0))
        print(f"chain links: {len(links)} ({sum(len(w) for *_, w in links)} words) from "
              f"{len({k for k, *_ in links})} kick(s); the upscaler in them: "
              f"{'the next apply' if r0 == nup0 and r0 else ('the first apply' if r0 else 'NOT found')}")
        up0, up1, nup0, nup1 = r0, r1, 0, 0
        subs, segs, region = [], [], None  # the links replace them
    wk = Walker(tables, calls, a.table_count == "pairs", up0, up1, nup0, nup1)
    for kk, li, ad, w in sorted(links):
        wk.walk(w, ad, f"k{kk}.{li}")
    for k, ad, w in subs:
        wk.walk(w, ad, f"s{k}")
    for k, ad, w in segs:
        wk.walk(w, ad, f"seg{k}")
    if region and not segs:
        rw = region[1]
        if region_ok_end:
            n_ok = max(0, (region_ok_end - region[0]) // 4)
            print(f"region: words past {n_ok} were not seen being written in frame N - passes there are UNVERIFIED")
        wk.walk(rw, region[0], "region")
    if flip:
        wk.walk(flip[1], flip[0], "flip")
    print("packets:", ", ".join(f"{k:#04x}x{v}" if isinstance(k, int) else f"{k}x{v}"
                                for k, v in wk.ops.most_common(24)))
    print(f"table loads (opcode, count read as -> known registers seen; applied: {a.table_count}):")
    for (op, reading), c in sorted(wk.table_hist.items()):
        print(f"  {op:#04x} ({TABLE_LOADS[op]}) as {reading}: {dict(c)}")
    if wk.missing_tables or wk.missing_calls:
        print(f"not in the dump: {wk.missing_tables} table loads, {wk.missing_calls} calls")

    passes = []
    for evi, ev in enumerate(wk.events):
        kind, where, pos, op, base, info, mask, prog, phase = ev
        key = (kind, base if kind == "draw" else prog, where)
        if passes and passes[-1]["key"] == key:
            p = passes[-1]
        else:
            p = {"key": key, "kind": kind, "where": where, "first": pos, "n": 0, "progs": collections.Counter(),
                 "base": base, "info": info, "mask": mask, "phase": phase, "evs": []}
            passes.append(p)
        p["evs"].append(evi)
        p["n"] += 1
        p["last"] = pos
        p["progs"][prog] += 1
    print(f"\n{len(wk.events)} draws/dispatches in {len(passes)} passes")
    shown = set(range(max(0, len(passes) - 60), len(passes)))
    shown |= {k for k, p in enumerate(passes) if p["kind"] == "draw" and p["base"] in disp}
    def disp_mark(p):
        # a colour mask of 0 writes no colour: depth-only draws (shadows, prepass) that inherit the last colour target's
        # registers - not a display-buffer write (probe 8: the next frame's 294 depth draws carried the display buffer)
        if p["kind"] != "draw" or p["base"] not in disp:
            return ""
        return f" <== DISPLAY BUFFER {disp[p['base']]}" if p["mask"] else f" (stale target {disp[p['base']]}, mask 0: no colour)"

    if a.all_passes:
        shown = set(range(len(passes)))
    last = -1
    for k, p in enumerate(passes):
        if k not in shown:
            continue
        if k != last + 1:
            print(f"   ... {k - last - 1} passes not shown (--all-passes)")
        last = k
        progs = ", ".join(f"{pa:#x}x{n}" for pa, n in p["progs"].most_common(3))
        d = disp_mark(p)
        if p["kind"] == "draw":
            print(f"pass {k:4} [{p['phase']}] {p['n']:4} draws target {p['base']:#014x} info {p['info']:#010x} "
                  f"mask {p['mask']:x} {p['where']}@{p['first']}..{p['last']}{d} | PS {progs}")
        else:
            print(f"pass {k:4} [{p['phase']}] {p['n']:4} dispatches {p['where']}@{p['first']}..{p['last']} | CS {progs}")
    if a.draws:
        for ev in wk.events:
            kind, where, pos, op, base, info, mask, prog, phase = ev
            print(f"  {kind} {DRAWS.get(op, hex(op))} {where}@{pos} [{phase}] target {base:#x} prog {prog:#x}")

    # probe 8: the textures the display-buffer passes (and the 12 passes before the first) sample, from the descriptor
    # tables their pixel shader's user data points at (T#: base >> 8 in dwords 0-1, width / height in dwords 1-2)
    if udmem:
        names = dict((adr, nm) for adr, nm in disp.items())
        for p in passes:  # every draw target gets a name: what writes it
            if p["kind"] == "draw" and p["base"] not in names:
                names[p["base"]] = f"target of pass {passes.index(p)}"

        def tex(ptr):
            b = udmem.get(ptr)
            out = []
            if b is None:
                return ["(table not copied)"]
            for o in range(0, len(b) - 31, 16):  # tables mix 16-byte V# and 32-byte T#: T# start on 16 bytes
                d = struct.unpack_from("<8I", b, o)
                base = ((d[1] & 0xff) << 32 | d[0]) << 8
                if not (0xfb00000000 <= base < 0xfd00000000 or 0x1000000000 <= base < 0x1100000000):
                    continue
                w = ((d[1] >> 30) | ((d[2] & 0xfff) << 2)) + 1
                h = ((d[2] >> 14) & 0x3fff) + 1
                fmt = (d[1] >> 20) & 0x1ff
                if (d[3] >> 28) != 9:  # only 2D image descriptors (TYPE 9 = 2D): skips V#s read as T#
                    continue
                out.append(f"{base:#x} {w}x{h} fmt {fmt}" + (f" = {names[base]}" if base in names else ""))
            return out or ["(no image descriptors)"]

        ev_of = {}
        for idx, ev in enumerate(wk.events):
            ev_of.setdefault((ev[1], ev[2]), idx)
        first_d = next((k for k, p in enumerate(passes) if p["kind"] == "draw" and p["base"] in disp), None)
        pick = set()
        for k, p in enumerate(passes):
            if p["kind"] == "draw" and p["base"] in disp:
                pick.add(k)
        if first_d is not None:
            pick |= set(range(max(0, first_d - 12), first_d))
        print(f"\ntextures sampled ({len(udmem)} descriptor tables in the dump):")
        for k in sorted(pick):
            p = passes[k]
            if p["kind"] != "draw":
                continue
            ptrs = []  # every draw of the pass: a compose pass may switch tables between draws
            for idx in p["evs"]:
                ud = wk.ud[idx]
                for j in range(len(ud) - 1):
                    if ud[j] is not None and ud[j + 1] is not None:
                        q = (ud[j + 1] & 0xffff) << 32 | ud[j]
                        if 0x1000000000 <= q < 0x1100000000 and q not in ptrs:
                            ptrs.append(q)
            d = disp_mark(p)
            print(f"  pass {k} ({p['n']} draws into {p['base']:#x}{d}), first draw {p['where']}@{p['first']}:")
            for q in ptrs:
                print(f"     table {q:#x}: " + "; ".join(tex(q)))

    dpasses = [p for p in passes if p["kind"] == "draw" and p["base"] in disp and p["mask"] and not p["phase"].startswith(("NEXT",
                                                                                                          "next"))]
    # every captured word that holds a display buffer's address (>> 8 as in descriptors and CB_COLOR*_BASE, or the
    # byte address's low 32 bits): catches compute writes and texture descriptors, which the draw check cannot see
    keys = {}
    for adr, name in disp.items():
        keys[(adr >> 8) & 0xffffffff] = f"{name} >>8"
        keys[adr & 0xffffffff] = f"{name} low32"
    bufs = [(f"k{kk}.{li}", ad, w) for kk, li, ad, w in links]
    bufs += [(f"seg{k}", ad, w) for k, ad, w in segs] + [(f"s{k}", ad, w) for k, ad, w in subs]
    bufs += [(f"call {ad:#x}", ad, w) for ad, w in calls.items()]
    if region:
        bufs.append(("region", region[0], region[1]))
    if flip:
        bufs.append(("flip", flip[0], flip[1]))
    bufs += [(f"table {ad:#x}", ad, words(b)) for ad, b in tables.items()]
    hits = []
    for name, ad, w in bufs:
        starts = {}
        i = 0
        while i < len(w):  # packet boundaries, to say which packet a hit is in
            h = w[i]
            t = h >> 30
            size = 1 if (t == 2 or h == 0xffff1000) else ((h >> 16) & 0x3fff) + 2  # 0xffff1000: a one-word NOP
            if t == 1 or size > len(w) - i or name.startswith("table"):
                break
            for j in range(i, i + size):
                starts[j] = (i, (h >> 8) & 0xff if t == 3 else -1)
            i += size
        for j, v in enumerate(w):
            if v in keys and v not in (0, 0xffffffff):
                pk = starts.get(j)
                hits.append((name, j, keys[v], f"packet @{pk[0]} op {pk[1]:#04x}" if pk else "-"))
    print(f"\ndisplay-buffer address hits: {len(hits)}")
    for hname, j, what, pk in hits[:60]:
        print(f"  {hname} word {j}: {what} ({pk})")
    print("\nverdict:")
    if not dpasses:
        if any(not h[0].startswith(("flip", "table")) for h in hits):
            print("  no draw targets a display buffer, but the render stream references one (hits above): it is written "
                  "by a compute pass or read through a descriptor - follow those packets")
        else:
            print("  the render stream captured here never references a display buffer after the upscaler: the final "
                  "picture and the UI are likely recorded on another thread / context (or in a buffer not captured) - "
                  "NOT option A; the next probe must find that stream")
    else:
        total = sum(p["n"] for p in dpasses)
        first = passes.index(dpasses[0])
        print(f"  {len(dpasses)} pass(es) draw into a display buffer, {total} draws; the first is pass {first} "
              f"[{dpasses[0]['phase']}]")
        nbuf = len({p["base"] for p in dpasses})
        print(f"  ({nbuf} display buffer(s) written, {total / nbuf:.1f} draws each)")
        if total <= 2 * nbuf:
            print("  -> one compose draw: the UI likely comes from its own target (option A) - look at that pass's "
                  "textures next")
        else:
            print("  -> many draws into the display buffer: the UI is likely drawn straight into it after the scene "
                  "(option B). Where the UI-free copy goes: read the passes and dispatches just before the first "
                  "display-buffer draw - if the scene's last pass is a compute dispatch writing the buffer, the first "
                  "draw is already UI; if it is a full-screen draw, the copy goes after it")


if __name__ == "__main__":
    main()
