"""Set or clear one of the module's live flag directories on the console (/data/gta6-fg-<name>), or list them.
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
f.retrlines("LIST /data", lines.append)
present = sorted(l.split()[-1] for l in lines if l.strip() and l.split()[-1].startswith("gta6-fg-") and l.startswith("d"))
if args[0] == "list":
    print("flags:", " ".join(p[len("gta6-fg-"):] for p in present) or "(none)")
else:
    name = "gta6-fg-" + args[1]
    if args[0] == "set":
        print(f"{name}: already set" if name in present else f.sendcmd("MKD /data/" + name))
    else:
        print(f.sendcmd("RMD /data/" + name) if name in present else f"{name}: was not set")
f.quit()
