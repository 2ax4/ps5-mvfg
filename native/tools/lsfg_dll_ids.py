"""List the SPIR-V compute shaders in Lossless.dll's RCDATA resources, with each one's descriptor bindings.

Used to check which resource ids hold the LSFG 3.1 quality set (lsfg-vk's ids 255..279) and the performance set
(280..302) as native SPIR-V (the port reads id + 49), by matching each module's bindings against the layouts the passes
declare. usage: python -I lsfg_dll_ids.py [path\\to\\Lossless.dll] [first_id] [last_id]
"""
import struct
import sys
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

path = sys.argv[1] if len(sys.argv) > 1 else localcfg.require("lossless_dll")
first = int(sys.argv[2]) if len(sys.argv) > 2 else 250
last = int(sys.argv[3]) if len(sys.argv) > 3 else 360
data = open(path, "rb").read()


def u16(o):
    return struct.unpack_from("<H", data, o)[0]


def u32(o):
    return struct.unpack_from("<I", data, o)[0]


pe = u32(0x3C)
nsec = u16(pe + 6)
opt_size = u16(pe + 20)
opt = pe + 24
magic = u16(opt)
ddir = opt + (96 if magic == 0x10B else 112)
rsrc_rva = u32(ddir + 2 * 8)
secs = []
for i in range(nsec):
    s = pe + 24 + opt_size + i * 40
    secs.append((u32(s + 12), u32(s + 8), u32(s + 20), u32(s + 16)))


def rva2off(rva):
    for va, vs, ra, rs in secs:
        if va <= rva < va + max(vs, rs):
            return ra + rva - va
    raise ValueError(hex(rva))


base = rva2off(rsrc_rva)


def entries(d):
    n = u16(d + 12) + u16(d + 14)
    for i in range(n):
        e = d + 16 + i * 8
        yield u32(e), u32(e + 4)


res = {}
for tname, tdata in entries(base):
    if tname & 0x80000000 or tname != 10 or not tdata & 0x80000000:
        continue
    for nname, ndata in entries(base + (tdata & 0x7FFFFFFF)):
        if nname & 0x80000000 or not ndata & 0x80000000:
            continue
        for lname, ldata in entries(base + (ndata & 0x7FFFFFFF)):
            if ldata & 0x80000000:
                continue
            leaf = base + ldata
            off = rva2off(u32(leaf))
            res[nname] = data[off:off + u32(leaf + 4)]
            break


def reflect(blob):
    words = struct.unpack_from("<%dI" % (len(blob) // 4), blob)
    if words[0] != 0x07230203:
        return None
    i = 5
    binding, dset, types, ptrs, consts, vars_, names = {}, {}, {}, {}, {}, [], {}
    fp16 = False
    while i < len(words):
        op = words[i] & 0xFFFF
        n = words[i] >> 16
        a = words[i + 1:i + n]
        if op == 17 and a[0] == 9:  # OpCapability Float16
            fp16 = True
        elif op == 71:  # OpDecorate
            if a[1] == 33:
                binding[a[0]] = a[2]
            elif a[1] == 34:
                dset[a[0]] = a[2]
        elif op == 26:
            types[a[0]] = ("sampler",)
        elif op == 25:  # OpTypeImage id sampledtype dim depth arrayed ms sampled format
            types[a[0]] = ("image", a[6], a[7])
        elif op == 27:
            types[a[0]] = ("sampledimage",)
        elif op == 30:
            types[a[0]] = ("struct",)
        elif op == 28:
            types[a[0]] = ("array", a[1], a[2])
        elif op == 43:
            consts[a[1]] = a[2] if len(a) > 2 else 0
        elif op == 32:
            ptrs[a[0]] = (a[1], a[2])
        elif op == 59:
            vars_.append((a[1], a[0], a[2]))
        i += n
    out = []
    for vid, tid, sc in vars_:
        if vid not in binding:
            continue
        pointee = ptrs[tid][1]
        count = 1
        t = types.get(pointee, ("?",))
        while t[0] == "array":
            count *= consts.get(t[2], 1)
            t = types.get(t[1], ("?",))
        if t[0] == "sampler":
            kind = "sampler"
        elif t[0] == "image":
            kind = "storage" if t[1] == 2 else "sampled"  # OpTypeImage's Sampled operand: 1 sampled, 2 storage
        elif t[0] == "struct":
            kind = "ubo"
        else:
            kind = t[0]
        out.append((dset.get(vid, 0), binding[vid], kind, count))
    out.sort()
    tally = {}
    for _, _, k, c in out:
        tally[k] = tally.get(k, 0) + c
    return tally, len(blob), fp16


for rid in range(first, last + 1):
    if rid not in res:
        continue
    r = reflect(res[rid])
    if r is None:
        print(f"{rid}: {len(res[rid])} bytes, not SPIR-V")
        continue
    tally, size, fp16 = r
    desc = " ".join(f"{k}={tally[k]}" for k in ("ubo", "sampler", "sampled", "storage") if k in tally)
    print(f"{rid}: {size:6d} bytes {'fp16' if fp16 else '    '} {desc}")
