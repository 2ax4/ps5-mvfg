"""Turn the game's frame generation on or off while the game runs, or show its state.
The module (native/m3b3, loop_label.inc) checks for the directory /data/ps5-fg/switches/off twice a second:
present = off (the game flips its own frames again, 30 fps), absent = on (real + generated, 60).
FTP can create and remove directories on the Pro's server (STOR is refused there).

usage: python -I native/tools/fg_toggle.py off | on | status [--host <console-ip>]
"""
import ftplib
import io
import sys
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

FLAG = "/data/ps5-fg/switches/off"
args = [a for a in sys.argv[1:] if not a.startswith("--")]
cmd = args[0] if args else "status"
host = sys.argv[sys.argv.index("--host") + 1] if "--host" in sys.argv else localcfg.require_host()

f = ftplib.FTP()
f.connect(host, 2121, timeout=15)
f.login()
f.set_pasv(True)


def flag_present():
    lines = []
    f.retrlines("LIST /data/ps5-fg/switches", lines.append)
    return any(l.split()[-1] == "off" for l in lines if l.strip())


if cmd == "off":
    if flag_present():
        print("already off (the flag is there)")
    else:
        print(f.sendcmd("MKD " + FLAG))
        print("frame generation: OFF within ~0.5 s")
elif cmd == "on":
    if not flag_present():
        print("already on (no flag)")
    else:
        print(f.sendcmd("RMD " + FLAG))
        print("frame generation: ON within ~0.5 s (unless it stopped for good after an error)")
elif cmd == "status":
    print("flag:", "present (off)" if flag_present() else "absent (on)")
    buf = io.BytesIO()
    try:
        f.retrbinary("RETR /data/ps5-fg/logs/ps5-lsfg-run.txt", buf.write)
        print(buf.getvalue().decode("utf-8", "replace").strip())
    except ftplib.all_errors as e:
        print("no counters yet:", e)
else:
    sys.exit(__doc__)
f.quit()
