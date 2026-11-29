"""wsearch.py <disp_hex>...: find 16-bit stores 'mov word ptr [reg + disp32], reg/imm' with the given disps in the eboot text"""
import re, struct, sys
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)
data = open(localcfg.require("eboot"), "rb").read()
phoff, = struct.unpack_from("<Q", data, 0x20); phnum, = struct.unpack_from("<H", data, 0x38)
phs = [struct.unpack_from("<IIQQQQQQ", data, phoff + i * 56) for i in range(phnum)]
t = next(p for p in phs if p[0] == 1 and p[1] & 1)
code = data[t[2]:t[2] + t[5]]
for d in sys.argv[1:]:
    disp = struct.pack("<I", int(d, 16))
    # 66 [41|45|44]? 89 modrm(mod=10) disp32
    for m in re.finditer(rb"\x66[\x40-\x4f]?\x89[\x80-\xbf]" + re.escape(disp), code):
        print(d, hex(t[3] + m.start()))
