"""Set or clear one of the module's live flag directories on the console (/data/ps5-fg/switches/<name>), or list them.
The module polls them twice a second (loop_label_inline.inc poll_live_switches): onecmd (item 50: back to one command
buffer), hidegens, gens0, gens1, gate, nosuspend, nobarrier, flow75/flow100 (read at start only), off (fg_toggle.py).
usage: python -I fg_flag.py set NAME | clear NAME | list [--host <console-ip>]
"""
import ftplib
import sys
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

args = [a for a in sys.argv[1:] if not a.startswith("--")]
host = sys.argv[sys.argv.index("--host") + 1] if "--host" in sys.argv else localcfg.require_host()
if not args or args[0] not in ("set", "clear", "list") or (args[0] != "list" and len(args) < 2):
    sys.exit(__doc__)
f = ftplib.FTP()
f.connect(host, 2121, timeout=15)
f.login()
f.set_pasv(True)
lines = []
for d in ("/data/ps5-fg", "/data/ps5-fg/switches"):  # an install from before the folder move has neither yet
    try:
        f.mkd(d)
    except ftplib.all_errors:
        pass
f.retrlines("LIST /data/ps5-fg/switches", lines.append)
present = sorted(l.split()[-1] for l in lines if l.strip() and l.startswith("d") and not l.split()[-1].startswith("."))
if args[0] == "list":
    print("flags:", " ".join(present) or "(none)")
else:
    name = args[1]
    if args[0] == "set":
        print(f"{name}: already set" if name in present else f.sendcmd("MKD /data/ps5-fg/switches/" + name))
    else:
        print(f.sendcmd("RMD /data/ps5-fg/switches/" + name) if name in present else f"{name}: was not set")
f.quit()
