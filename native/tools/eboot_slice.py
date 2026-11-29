"""eslice.py <va_hex> <len_hex> <out.bin>: copy eboot code bytes at a VA (read-only)"""
import struct, sys
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)
data = open(localcfg.require("eboot"), "rb").read()
phoff, = struct.unpack_from("<Q", data, 0x20); phnum, = struct.unpack_from("<H", data, 0x38)
va, n = int(sys.argv[1], 16), int(sys.argv[2], 16)
for i in range(phnum):
    t, f, off, pva, _, fsz, msz, _ = struct.unpack_from("<IIQQQQQQ", data, phoff + i * 56)
    if t == 1 and pva <= va < pva + fsz:
        open(sys.argv[3], "wb").write(data[off + va - pva: off + va - pva + n]); break
else:
    sys.exit("va not in a file-backed segment")
