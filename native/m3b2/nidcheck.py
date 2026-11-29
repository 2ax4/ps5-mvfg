import hashlib, base64
suffix = bytes([0x51,0x8d,0x64,0xa6,0x35,0xde,0xd8,0xc1,0xe6,0xb0,0x39,0xb1,0xc3,0xe5,0x52,0x30])
def nid(name):
    d = hashlib.sha1(name.encode() + suffix).digest()
    v = d[:8][::-1]
    b = base64.b64encode(v).decode()[:11].replace('/', '-')
    return b
for n in ["open", "write", "close", "sceKernelOpen", "sceKernelWrite", "sceKernelClose", "scePthreadCreate"]:
    print(n, "->", nid(n))
