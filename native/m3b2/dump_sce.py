#!/usr/bin/env python3
# dump a PS5 SCE module (no section headers) - program headers, dynamic, symbols, relocations.
import struct, sys

e = open(sys.argv[1], 'rb').read()

def u16(o): return struct.unpack_from('<H', e, o)[0]
def u32(o): return struct.unpack_from('<I', e, o)[0]
def u64(o): return struct.unpack_from('<Q', e, o)[0]

# ELF header
assert e[:4] == b'\x7fELF' and e[4] == 2, "not ELF64"
e_phoff = u64(0x20); e_phentsize = u16(0x36); e_phnum = u16(0x38)
entry = u64(0x18)
print(f"entry 0x{entry:x}, phnum {e_phnum}")

phdrs = []
for i in range(e_phnum):
    o = e_phoff + i*e_phentsize
    p_type = u32(o); p_flags = u32(o+4); p_offset = u64(o+8)
    p_vaddr = u64(o+16); p_filesz = u64(o+32); p_memsz = u64(o+40)
    phdrs.append((p_type, p_flags, p_offset, p_vaddr, p_filesz, p_memsz))
    print(f"  PH[{i}] type 0x{p_type:x} flg {p_flags} off 0x{p_offset:x} vaddr 0x{p_vaddr:x} fsz 0x{p_filesz:x} msz 0x{p_memsz:x}")

# find PT_DYNAMIC (type 2) and PT_LOAD (type 1)
dyn = next((p for p in phdrs if p[0] == 2), None)
assert dyn, "no PT_DYNAMIC"
_, _, d_off, d_vaddr, d_filesz, _ = dyn
print(f"PT_DYNAMIC at file 0x{d_off:x} vaddr 0x{d_vaddr:x} size {d_filesz}")

# parse dynamic entries
tags = {}
order = []
i = 0
while i < d_filesz:
    tag = struct.unpack_from('<q', e, d_off + i)[0]
    val = u64(d_off + i + 8)
    order.append((tag, val))
    if tag == 0: break
    i += 16
    tags[tag] = tags.get(tag, []) + [val]

def tagname(t):
    n = {1:'NEEDED',2:'PLTRELSZ',3:'PLTGOT',5:'STRTAB',6:'SYMTAB',7:'RELA',8:'RELASZ',9:'RELAENT',
         10:'STRSZ',11:'SYMENT',12:'INIT',13:'FINI',23:'JMPREL',0x6ffffff9:'RELACOUNT',
         0x61000045:'SCE_NEEDED_MODULE',0x61000049:'SCE_IMPORT_LIB',0x61000019:'SCE_IMPORT_LIB_ATTR',
         0x61000043:'SCE_MODULE_INFO',0x61000011:'SCE_MODULE_ATTR',0x61000041:'SCE_ORIG_FILENAME',
         0x6100003f:'SCE_SYMTABSZ',0x6100003d:'SCE_HASHSZ'}
    return n.get(t, hex(t))

strtab = tags.get(5,[0])[0]; strsz = tags.get(10,[0])[0]
symtab = tags.get(6,[0])[0]; syment = tags.get(11,[24])[0]
rela = tags.get(7,[0])[0]; relasz = tags.get(8,[0])[0]
jmprel = tags.get(23,[0])[0]; pltrelsz = tags.get(2,[0])[0]
relacount = tags.get(0x6ffffff9,[0])[0]

def v2off(v):
    # map vaddr -> file offset via a LOAD segment containing it
    for p in phdrs:
        if p[0] == 1 and p[3] <= v < p[3] + p[5]:
            return p[2] + (v - p[3])
    return None

def s(o):
    if o >= strsz: return "<OOB>"
    return e[strtab + o:strtab + strsz].split(b'\0')[0].decode('utf-8','replace')

print(f"\n== dynamic (order) ==")
for tag, val in order:
    extra = ''
    if tag == 1: extra = f' -> "{s(val)}"'
    if tag in (0x61000045, 0x61000049): extra = f' name_off 0x{val&0xffffffff:x} id {(val>>48)&0xffff}'
    print(f"  {tagname(tag):20s} 0x{val:x}{extra}")

# symbols
print(f"\n== dynsym (symtab 0x{symtab:x}, syment {syment}) ==")
n_sym = (strsz - 0) # placeholder; compute from rela instead later
# count symbols: min over relocation sym indices
maxidx = 0
if rela and relasz:
    for k in range(relasz // 24):
        r_off = u64(v2off(rela) + k*24); r_info = u64(v2off(rela) + k*24 + 8); r_add = struct.unpack_from('<q', e, v2off(rela)+k*24+16)[0]
        idx = (r_info >> 32) & 0xffffffff
        maxidx = max(maxidx, idx)
for idx in range(maxidx + 2):
    o = symtab + idx*syment
    st_name = u32(o); st_info = e[o+4]; st_other = e[o+5]; st_shndx = u16(o+6); st_value = u64(o+8)
    nm = s(st_name) if st_name else ''
    print(f"  sym[{idx}] name '{nm}' value 0x{st_value:x} info 0x{st_info:02x}")

# relocations
print(f"\n== RELA (rela 0x{rela:x} sz {relasz}, relacount {relacount}) ==")
if rela and relasz:
    for k in range(relasz // 24):
        r_off = u64(v2off(rela) + k*24); r_info = u64(v2off(rela) + k*24 + 8); r_add = struct.unpack_from('<q', e, v2off(rela)+k*24+16)[0]
        typ = r_info & 0xffffffff; idx = (r_info >> 32) & 0xffffffff
        nm = ''
        if typ == 8:
            nm = f'RELATIVE -> 0x{r_add:x}'
        elif idx <= maxidx:
            o = symtab + idx*syment
            nm = 'sym[' + s(u32(o)) + ']'
        print(f"  rel[{k}] off 0x{r_off:x} type {typ} sym {idx} add 0x{r_add:x} {nm}")

print(f"\n== JMPREL (jmprel 0x{jmprel:x} sz {pltrelsz}) ==")
if jmprel and pltrelsz:
    for k in range(pltrelsz // 24):
        r_off = u64(v2off(jmprel) + k*24); r_info = u64(v2off(jmprel) + k*24 + 8); r_add = struct.unpack_from('<q', e, v2off(jmprel)+k*24+16)[0]
        typ = r_info & 0xffffffff; idx = (r_info >> 32) & 0xffffffff
        print(f"  jmprel[{k}] off 0x{r_off:x} type {typ} sym {idx} add 0x{r_add:x}")
