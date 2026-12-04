#!/usr/bin/env python3
"""decode_hang_step.py - read a ps5vk hang dump (.bin from /data/ps5-fg/logs/ps5-hang.bin) and decode the
hung step: each dispatch's program address, workgroup, grid, RSRC words, and every descriptor
in the tables its user data points at (GFX10 image T#, buffer V#, sampler S#).

With the per-dispatch split driver (patch_driver_dispatchsplit.py) the hung step holds exactly
one dispatch, so this names the pass that never completes and what it binds.
Usage: python3 -I decode_hang_step.py hang.bin [--words N]   (N table dwords per pointer, default 64)
"""
import struct
import sys

IMG_FORMATS = {22: "32_FLOAT", 56: "8_8_8_8_UNORM", 57: "8_8_8_8_SNORM", 64: "8_8_8_8_SRGB",
               20: "16_FLOAT", 1: "8_UNORM", 71: "16_16_16_16_FLOAT", 77: "32_32_32_32_FLOAT",
               13: "16_UNORM", 36: "16_16_FLOAT", 35: "16_16_UNORM", 46: "32_32_FLOAT"}
SW_MODES = {0: "LINEAR", 4: "4KB_Z", 5: "4KB_S", 6: "4KB_D", 7: "4KB_R", 8: "64KB_Z", 9: "64KB_S",
            10: "64KB_D", 11: "64KB_R", 20: "4KB_Z_X", 21: "4KB_S_X", 22: "4KB_D_X", 23: "4KB_R_X",
            24: "64KB_Z_X", 25: "64KB_S_X", 26: "64KB_D_X", 27: "64KB_R_X"}
CLAMP = {0: "WRAP", 1: "MIRROR", 2: "CLAMP_LAST", 3: "MIRROR_ONCE_LAST", 4: "CLAMP_HALF_BORDER",
         5: "MIRROR_ONCE_HALF_BORDER", 6: "CLAMP_BORDER", 7: "MIRROR_ONCE_BORDER"}
BORDER = {0: "TRANS_BLACK", 1: "OPAQUE_BLACK", 2: "OPAQUE_WHITE", 3: "REGISTER"}


def records(data):
    hdr = struct.Struct("<IIQQ")
    off = 0
    while off + hdr.size <= len(data):
        kind, index, addr, n = hdr.unpack_from(data, off)
        off += hdr.size
        yield kind, index, addr, data[off:off + n]
        off += n


def dispatches(w):
    """walk the PM4 words; yield one dict per DISPATCH_DIRECT with the SH state before it"""
    state = {}
    i = 0
    while i < len(w):
        h = w[i]
        if (h >> 30) != 3:
            i += 1
            continue
        op = (h >> 8) & 0xff
        count = ((h >> 16) & 0x3fff) + 1
        body = w[i + 1:i + 1 + count]
        if op == 0x76 and body:
            reg = body[0]
            for k, v in enumerate(body[1:]):
                state[reg + k] = v
        elif op == 0x15:
            d = dict(state)
            d["grid"] = tuple(body[:3])
            d["initiator"] = body[3] if len(body) > 3 else 0
            yield d
        i += 1 + count


def decode_table(d, base_index, n):
    out = []
    i = base_index
    end = min(len(d), base_index + n)
    while i < end:
        q = d[i:i + 8] + [0] * max(0, 8 - len(d[i:i + 8]))
        t = q[3] >> 28
        if q[0] and 8 <= t <= 15:
            addr = (q[0] << 8) | ((q[1] & 0xff) << 40)
            width = (((q[2] & 0x3fff) << 2) | (q[1] >> 30)) + 1
            height = ((q[2] >> 14) & 0xffff) + 1
            fmt = (q[1] >> 20) & 0x1ff
            sw = (q[3] >> 20) & 0x1f
            levels = f"{(q[3] >> 12) & 0xf}..{(q[3] >> 16) & 0xf}"
            out.append(f"  +{(i - base_index) * 4:#05x} T# image  base {addr:#x}  {width}x{height}  "
                       f"{IMG_FORMATS.get(fmt, fmt)}  sw {SW_MODES.get(sw, sw)}  type {t}  mips {levels}  "
                       f"[{' '.join('%08x' % x for x in q)}]")
            i += 8
            continue
        q4 = q[:4]
        if q4[0] and (q4[3] >> 30) == 0 and (q4[3] & 0xfff) in (0xfac, 0x204, 0x688, 0xfa8) and q4[2]:
            addr = q4[0] | ((q4[1] & 0xffff) << 32)
            stride = (q4[1] >> 16) & 0x3fff
            out.append(f"  +{(i - base_index) * 4:#05x} V# buffer base {addr:#x}  stride {stride}  "
                       f"records {q4[2]}  [{' '.join('%08x' % x for x in q4)}]")
            i += 4
            continue
        if (q4[1] & 0xfff000) and q4[0] < 0x10000:
            cx, cy, cz = q4[0] & 7, (q4[0] >> 3) & 7, (q4[0] >> 6) & 7
            mag, mn, mip = (q4[2] >> 20) & 3, (q4[2] >> 22) & 3, (q4[2] >> 26) & 3
            out.append(f"  +{(i - base_index) * 4:#05x} S# sampler clamp {CLAMP[cx]}/{CLAMP[cy]}/{CLAMP[cz]}  "
                       f"mag {mag} min {mn} mip {mip}  border {BORDER[q4[3] >> 30]}  "
                       f"[{' '.join('%08x' % x for x in q4)}]")
            i += 4
            continue
        i += 4 if any(q4) else 4
    return out


def main():
    path = sys.argv[1]
    n = int(sys.argv[sys.argv.index("--words") + 1]) if "--words" in sys.argv else 64
    recs = list(records(open(path, "rb").read()))
    step = [r for r in recs if r[0] == 1]
    chunks = [r for r in recs if r[0] == 2]
    if not step:
        sys.exit("no step words in the dump")
    _, hung, addr, blob = step[0]
    w = list(struct.unpack_from(f"<{len(blob) // 4}I", blob))
    ds = list(dispatches(w))
    print(f"hung step index {hung}: {len(w)} words at {addr:#x}, {len(ds)} dispatch(es); "
          f"{len(chunks)} table chunk(s)")
    for k, d in enumerate(ds):
        pgm = ((d.get(0x20c, 0) << 8) | (d.get(0x20d, 0) << 40))
        rsrc1, rsrc2 = d.get(0x212, 0), d.get(0x213, 0)
        user_sgprs = (rsrc2 >> 1) & 0x1f
        lds = ((rsrc2 >> 15) & 0x1ff) * 512
        threads = (d.get(0x207, 0), d.get(0x208, 0), d.get(0x209, 0))
        print(f"dispatch {k}: PGM {pgm:#x}  threads {threads[0]}x{threads[1]}x{threads[2]}  "
              f"grid {d['grid'][0]}x{d['grid'][1]}x{d['grid'][2]}  rsrc1 {rsrc1:08x} "
              f"({'WGP' if rsrc1 & (1 << 29) else 'CU'} mode, {((rsrc1 & 0x3f) + 1) * 8} VGPRs)  "
              f"rsrc2 {rsrc2:08x} ({user_sgprs} user SGPRs, LDS {lds} B)  initiator {d['initiator']:04x}")
        ud = [d.get(0x240 + j, 0) for j in range(user_sgprs)]
        print("  user data: " + " ".join("%08x" % u for u in ud))
        for j, u in enumerate(ud):
            if u == 0:
                continue
            ptr = (2 << 32) | u
            for _, _, caddr, cblob in chunks:
                if caddr <= ptr < caddr + len(cblob):
                    dwords = list(struct.unpack_from(f"<{len(cblob) // 4}I", cblob))
                    print(f" table at user data {j} -> {ptr:#x}:")
                    for line in decode_table(dwords, (ptr - caddr) // 4, n):
                        print(line)
                    break
            else:
                print(f"  user data {j} = {u:#010x}: not a pointer into a dumped table chunk")


if __name__ == "__main__":
    main()
