#!/bin/bash
# pull the embedded module (vk.bin) out of a built m3b3c payload, by its _binary_vk_bin_start/_end symbols
set -euo pipefail
B=~/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin
ELF="$1"; OUT="$2"
$B/llvm-nm "$ELF" | grep -E '_binary_(vk|lossless)_bin_(start|end)' || { echo "no blob symbols"; exit 1; }
python3 - "$ELF" "$OUT" <<'PY'
import struct, subprocess, sys, hashlib
elf, out = sys.argv[1], sys.argv[2]
nm = subprocess.run([__import__('os').path.expanduser('~/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin/llvm-nm'), elf], capture_output=True, text=True).stdout
sym = {l.split()[2]: int(l.split()[0], 16) for l in nm.splitlines() if len(l.split()) == 3}
s, e = sym['_binary_vk_bin_start'], sym['_binary_vk_bin_end']
b = open(elf, 'rb').read()
phoff, = struct.unpack_from('<Q', b, 0x20); phnum, = struct.unpack_from('<H', b, 0x38)
for i in range(phnum):
    t, f, off, va, pa, fs, ms, al = struct.unpack_from('<IIQQQQQQ', b, phoff + i * 56)
    if t == 1 and va <= s and e <= va + fs:
        blob = b[off + s - va: off + e - va]
        open(out, 'wb').write(blob)
        print('module %d bytes sha256 %s' % (len(blob), hashlib.sha256(blob).hexdigest()[:8]))
        break
else:
    sys.exit('blob not in a file-backed segment')
PY
