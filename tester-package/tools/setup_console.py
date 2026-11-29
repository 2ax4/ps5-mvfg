"""One-time console setup for the gta6-fg tester builds, over the console's FTP server:
  - copies YOUR Lossless.dll (Lossless Scaling 3.2.2.0, from your Steam copy) to /data/gta6-lsfg/Lossless.dll
    (checked here first: other versions are refused - the payload checks it again),
  - sets the settings the 40->120 build expects (folders in /data): gta6-fg-mvfg (its own motion-vector frame
    generation; without it the 120 build runs Lossless Scaling), gta6-fg-nosuspend (a driver speed switch),
    gta6-fg-flow75 (Lossless Scaling's quality setting). The 30->60 build ignores them.

usage: python setup_console.py <console-ip> <path to Lossless.dll> [--port 2121]
       python setup_console.py <console-ip> --flags list | set NAME | clear NAME
       python setup_console.py <console-ip> --uninstall     (removes /data/gta6-* : the DLL, settings and logs)
"""
import ftplib, io, sys

DLL_SIZE, DLL_FNV = 7521280, 0xF472BFAC9B8E3813
FLAGS = ["mvfg", "nosuspend", "flow75"]

args = [x for x in sys.argv[1:]]
port = 2121
if "--port" in args:
    i = args.index("--port"); port = int(args[i + 1]); del args[i:i + 2]
if len(args) < 2:
    sys.exit(__doc__)
host = args[0]

def fnv(d):
    h = 0xCBF29CE484222325
    for b in d:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h

def connect():
    f = ftplib.FTP()
    f.connect(host, port, timeout=20)
    f.login()
    f.set_pasv(True)
    return f

def data_entries(f):
    lines = []
    f.retrlines("LIST /data", lines.append)
    return [(l[0], l.split()[-1]) for l in lines if l.strip()]

if args[1] == "--flags":
    f = connect()
    present = sorted(n for t, n in data_entries(f) if t == "d" and n.startswith("gta6-fg-"))
    if len(args) < 3 or args[2] == "list":
        print("settings:", " ".join(p[8:] for p in present) or "(none)")
    elif args[2] in ("set", "clear") and len(args) > 3:
        name = "gta6-fg-" + args[3]
        if args[2] == "set":
            print(name + ": already set" if name in present else f.sendcmd("MKD /data/" + name))
        else:
            print(f.sendcmd("RMD /data/" + name) if name in present else name + ": was not set")
    else:
        sys.exit(__doc__)
    f.quit()
    sys.exit(0)

if args[1] == "--uninstall":
    f = connect()
    for t, n in data_entries(f):
        if not n.startswith("gta6-"):
            continue
        path = "/data/" + n
        if t == "d":
            sub = []
            try:
                f.retrlines("LIST " + path, sub.append)
            except ftplib.error_perm:
                pass
            for l in sub:
                if l.strip() and l[0] != "d":
                    try:
                        f.delete(path + "/" + l.split()[-1])
                    except ftplib.error_perm:
                        pass
            f.sendcmd("RMD " + path)
        else:
            f.delete(path)
        print("removed", path)
    f.quit()
    sys.exit(0)

dll = open(args[1], "rb").read()
if len(dll) != DLL_SIZE or fnv(dll) != DLL_FNV:
    sys.exit("This Lossless.dll (%d bytes, id %016x) is not Lossless Scaling 3.2.2.0's (%d bytes, id %016x). "
             "Only that version is supported." % (len(dll), fnv(dll), DLL_SIZE, DLL_FNV))
print("Lossless.dll: Lossless Scaling 3.2.2.0 - OK")
f = connect()
names = [n for t, n in data_entries(f)]
if "gta6-lsfg" not in names:
    f.sendcmd("MKD /data/gta6-lsfg")
f.storbinary("STOR /data/gta6-lsfg/Lossless.dll", io.BytesIO(dll))
print("copied to /data/gta6-lsfg/Lossless.dll")
for fl in FLAGS:
    n = "gta6-fg-" + fl
    print(n + ": already set" if n in names else (f.sendcmd("MKD /data/" + n), n + ": set")[1])
f.quit()
print("done - see README.md for how to start it")
