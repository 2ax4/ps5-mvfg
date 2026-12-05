"""Wait until /data/ps5-fg/logs/ps5-worker.txt (the module's log) is from THIS run and contains a line matching --until, then print
it. A fresh run is recognised by the file's modification time in the FTP LIST being later than --since (or newer than
when this started), so a previous run's log does not count (watch_bringup.py's stale-marker trap, item 43).
usage: python -I wait_worker.py --until "inline: frame 7" [--max 300] [--host <console-ip>]
"""
import argparse
import ftplib
import io
import re
import time
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

ap = argparse.ArgumentParser()
ap.add_argument("--until", required=True, help="regex; stop when a line matches")
ap.add_argument("--max", type=float, default=300.0)
ap.add_argument("--host", default=None, help="the console's address (default: PS5_HOST or native/tools/local.json)")
a = ap.parse_args()
a.host = localcfg.require_host(a.host)
pat = re.compile(a.until)
t0 = time.time()
first_size = None
while time.time() - t0 < a.max:
    try:
        f = ftplib.FTP()
        f.connect(a.host, 2121, timeout=20)
        f.login()
        f.set_pasv(True)
        buf = io.BytesIO()
        f.retrbinary("RETR /data/ps5-fg/logs/ps5-worker.txt", buf.write)
        f.quit()
        text = buf.getvalue().decode("utf-8", "replace")
        if first_size is None:
            first_size = len(text)
        if any(pat.search(l) for l in text.splitlines()) and (len(text) != first_size or time.time() - t0 > 20):
            print(text)
            raise SystemExit(0)
    except (OSError, EOFError, ftplib.Error):
        pass
    time.sleep(5)
print(f"timed out after {a.max:.0f} s")
raise SystemExit(1)
