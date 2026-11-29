import itertools
want = {0x19ba74bf:"34a",0x5dd25185:"350",0xfe319e4d:"348",0x61a824a0:"352",0x49cbcc0a:"356",0x8151bd71:"354",
        0x3ae52223:"358",0x65ac3df4:"35c",0x974e3738:"35a",0xfb653826:"35e",0x942230f4:"360",0xb42b10ef:"362",
        0x0ec22e09:"364",0x84723d23:"366"}
def joaat(s, lower):
    h = 0
    for c in s.encode():
        if lower and 65 <= c <= 90: c += 32
        h = (h + c) & 0xffffffff; h = (h + (h << 10)) & 0xffffffff; h ^= h >> 6
    h = (h + (h << 3)) & 0xffffffff; h ^= h >> 11; h = (h + (h << 15)) & 0xffffffff
    return h
bases = """color colour input inputcolor inputcolour scenecolor scene depth inputdepth scenedepth motion motionvector
motionvectors velocity inputmotion inputvelocity reactive reactivemask transparency transparencymask
transparencyandcomposition transparencyandcompositionmask composition exposure inputexposure autoexposure
history prevhistory previoushistory historycolor historycolour output outputcolor upscaled lock locks lockstatus
lumahistory luma dilateddepth dilatedmotion dilatedvelocity previousdepth prevdepth reconstructedprevdepth
newlocks lanczoslut lut spdcounter mip sharpen rcas preparedinputcolor prepared current prev previous
jitter mask stencil sky hud ui bloom particles alpha coverage feedback accum accumulation result dest src
source target temporal taa linear lineardepth sceneDepth""".split()
pre = ["", "g", "g_", "t", "tex", "s", "m", "r_", "rw_", "u_", "in", "out", "fsr", "fsr_", "fsr2", "g_fsr", "upscale", "upscaler"]
suf = ["", "tex", "texture", "map", "buffer", "sampler", "mask", "rt", "_tex", "_texture", "texture2d", "srv", "uav", "image", "img", "s", "0", "1"]
hits = {}
for p, b, s in itertools.product(pre, bases, suf):
    for name in {p + b + s, (p + b[:1].upper() + b[1:] + s[:1].upper() + s[1:])}:
        for lower in (True, False):
            h = joaat(name, lower)
            if h in want: hits.setdefault(want[h], set()).add(name)
for k in sorted(hits): print(k, sorted(hits[k])[:6])
print(len(hits), "of", len(want))
