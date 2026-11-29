import struct, sys, collections
e = open(sys.argv[1], 'rb').read()
def u16(o): return struct.unpack_from('<H', e, o)[0]
def u32(o): return struct.unpack_from('<I', e, o)[0]
def u64(o): return struct.unpack_from('<Q', e, o)[0]
e_phoff = u64(0x20); e_phentsize = u16(0x36); e_phnum = u16(0x38)
phdrs = []
for i in range(e_phnum):
    o = e_phoff + i*e_phentsize
    phdrs.append((u32(o), u32(o+4), u64(o+8), u64(o+16), u64(o+32), u64(o+40)))
def v2off(v):
    for (t, fl, off, va, fs, ms) in phdrs:
        if t == 1 and va <= v < va + fs:
            return off + (v - va)
    return None
dyn = next(p for p in phdrs if p[0] == 2)
_, _, d_off, d_va, d_fs, _ = dyn
rela = relasz = 0
i = 0
while i < d_fs:
    tag = struct.unpack_from('<q', e, d_off + i)[0]
    val = u64(d_off + i + 8)
    if tag == 7: rela = val
    if tag == 8: relasz = val
    if tag == 0: break
    i += 16
types = collections.Counter()
for k in range(relasz // 24):
    o = v2off(rela) + k*24
    r_info = u64(o + 8)
    typ = r_info & 0xffffffff
    types[typ] += 1
names = {8:'R_X86_64_RELATIVE', 6:'R_X86_64_GLOB_DAT', 7:'R_X86_64_JUMP_SLOT', 1:'R_X86_64_64',
         5:'R_X86_64_COPY', 37:'R_X86_64_IRELATIVE', 2:'R_X86_64_PC32', 4:'R_X86_64_PLT32'}
for t, c in sorted(types.items()):
    print(f"  type {t:3d} ({names.get(t,'?')}): {c}")
print("total", relasz // 24)
