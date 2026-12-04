"""Print the 40->120 loop's live counters (/data/ps5-fg/logs/ps5-lsfg-run.txt) and the latest timing line, over FTP (read-only).

usage: python -I fg_status.py [--host <console-ip>]
"""
import argparse
import ftplib
import io
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

ap = argparse.ArgumentParser()
ap.add_argument("--host", default=None, help="the console's address (default: PS5_HOST or native/tools/local.json)")
a = ap.parse_args()
a.host = localcfg.require_host(a.host)

f = ftplib.FTP()
f.connect(a.host, 2121, timeout=30)
f.login()
f.set_pasv(True)
for name in ("ps5-lsfg-run.txt", "ps5-timing.txt"):
    buf = io.BytesIO()
    try:
        f.retrbinary("RETR /data/ps5-fg/logs/" + name, buf.write)
    except ftplib.all_errors as e:
        print(f"{name}: {e}")
        continue
    lines = buf.getvalue().decode("utf-8", "replace").splitlines()
    print(f"===== {name}")
    print("\n".join(lines if name.endswith("run.txt") else lines[-2:]))
f.quit()
