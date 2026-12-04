"""One-time console setup for the ps5-fg tester builds, over the console's FTP server:
  - copies YOUR Lossless.dll (Lossless Scaling 3.2.2.0, from your Steam copy) to /data/ps5-lsfg/Lossless.dll
    (checked here first: other versions are refused - the payload checks it again),
  - sets the settings the 40->120 build expects (folders in /data/ps5-fg/switches): mvfg (its own motion-vector frame
    generation; without it the 120 build runs Lossless Scaling), nosuspend (a driver speed switch), flow75 (Lossless
    Scaling's quality setting). The 30->60 build ignores them.

usage: python setup_console.py <console-ip> <path to Lossless.dll> [--port 2121]
       python setup_console.py <console-ip> --flags list | set NAME | clear NAME
       python setup_console.py <console-ip> --uninstall     (removes /data/ps5-fg, /data/ps5-lsfg and what older
                                                             versions of this project left in /data)
"""
import ftplib, io, re, sys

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

SW = "/data/ps5-fg/switches"


def entries(f, path):
    lines = []
    try:
        f.retrlines("LIST " + path, lines.append)
    except ftplib.all_errors:
        return []
    return [(l[0], l.split()[-1]) for l in lines if l.strip() and l.split()[-1] not in (".", "..")]


def make_dirs(f, *paths):  # each one if it is not there yet (an older install has none of them)
    for p in paths:
        try:
            f.mkd(p)
        except ftplib.all_errors:
            pass


def remove_tree(f, path):
    for t, n in entries(f, path):
        if t == "d":
            remove_tree(f, path + "/" + n)
        else:
            try:
                f.delete(path + "/" + n)
            except ftplib.all_errors:
                pass
    try:
        f.sendcmd("RMD " + path)
    except ftplib.all_errors:
        pass


if args[1] == "--flags":
    f = connect()
    make_dirs(f, "/data/ps5-fg", SW)
    present = sorted(n for t, n in entries(f, SW) if t == "d")
    if len(args) < 3 or args[2] == "list":
        print("settings:", " ".join(present) or "(none)")
    elif args[2] in ("set", "clear") and len(args) > 3:
        name = args[3]
        if args[2] == "set":
            print(name + ": already set" if name in present else f.sendcmd("MKD " + SW + "/" + name))
        else:
            print(f.sendcmd("RMD " + SW + "/" + name) if name in present else name + ": was not set")
    else:
        sys.exit(__doc__)
    f.quit()
    sys.exit(0)

if args[1] == "--uninstall":
    f = connect()
    # only names this project makes (other homebrew in /data may use ps5- names too)
    ours = re.compile(r"^(ps5-fg|ps5-fg-.+|ps5-framegen-logs|ps5-lsfg|ps5-lsfg-[a-z]+\.txt|ps5-worker\.txt|ps5-isa.*\.txt|"
                      r"ps5-heap\.txt|ps5-hang.*|ps5-devmem\.txt|ps5-fwprobe.*|ps5-(cap|mv|ui|uimo|up)-.+)$")
    for t, n in entries(f, "/data"):
        if not ours.match(n):
            continue
        path = "/data/" + n
        if t == "d":
            remove_tree(f, path)
        else:
            try:
                f.delete(path)
            except ftplib.all_errors:
                pass
        print("removed", path)
    f.quit()
    sys.exit(0)

dll = open(args[1], "rb").read()
if len(dll) != DLL_SIZE or fnv(dll) != DLL_FNV:
    sys.exit("This Lossless.dll (%d bytes, id %016x) is not Lossless Scaling 3.2.2.0's (%d bytes, id %016x). "
             "Only that version is supported." % (len(dll), fnv(dll), DLL_SIZE, DLL_FNV))
print("Lossless.dll: Lossless Scaling 3.2.2.0 - OK")
f = connect()
make_dirs(f, "/data/ps5-fg", "/data/ps5-lsfg", SW)
names = [n for t, n in entries(f, SW)]
f.storbinary("STOR /data/ps5-lsfg/Lossless.dll", io.BytesIO(dll))
print("copied to /data/ps5-lsfg/Lossless.dll")
for n in FLAGS:
    print(n + ": already set" if n in names else (f.sendcmd("MKD " + SW + "/" + n), n + ": set")[1])
f.quit()
print("done - see README.md for how to start it")
