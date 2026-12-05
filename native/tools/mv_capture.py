"""Trigger one of mvview.inc's captures over FTP: make its flag directory, wait until the module logs that it is over
(polled), then remove the directory so the next mkdir re-arms it.
  default         /data/ps5-fg/switches/mv-capture (10 half-res motion/depth/luma captures; "mvview: capture done|cancelled")
  --calib         /data/ps5-fg/switches/mv-calib (phase 1: 5 consecutive full-res frames; "mvcalib: saved|giving up|unavailable")
usage: python -I mv_capture.py [--calib] [--host <console-ip>] [--max 60]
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
ap.add_argument("--host", default=None, help="the console's address (default: PS5_HOST or native/tools/local.json)")
ap.add_argument("--max", type=float, default=60.0)
ap.add_argument("--calib", action="store_true")
a = ap.parse_args()
a.host = localcfg.require_host(a.host)
flag = "/data/ps5-fg/switches/mv-calib" if a.calib else "/data/ps5-fg/switches/mv-capture"
prefix = "mvcalib:" if a.calib else "mvview:"
done_re = re.compile(r"mvcalib: (saved|try \d+ incomplete .* giving up|buffer .* unavailable)" if a.calib
                     else r"mvview: capture (done|cancelled)")


def connect():
    f = ftplib.FTP()
    f.connect(a.host, 2121, timeout=20)
    f.login()
    f.set_pasv(True)
    return f


def worker_lines():
    f = connect()
    buf = io.BytesIO()
    f.retrbinary("RETR /data/ps5-fg/logs/ps5-worker.txt", buf.write)
    f.quit()
    return [l for l in buf.getvalue().decode("utf-8", "replace").splitlines() if l.startswith(prefix)]


before = len(worker_lines())
f = connect()
try:
    f.mkd(flag)
except ftplib.error_perm as e:
    print(f"mkd: {e}")
f.quit()
t0 = time.time()
print(f"{flag} set at {time.strftime('%H:%M:%S')}")
done = ""
while time.time() - t0 < a.max:
    time.sleep(1.0)
    try:
        lines = worker_lines()
    except (OSError, EOFError, ftplib.Error):
        continue
    new = lines[before:]
    end = [l for l in new if done_re.search(l)]
    if end:
        done = end[-1]
        print("\n".join(new[-12:]))
        break
f = connect()
try:
    f.rmd(flag)
except ftplib.error_perm as e:
    print(f"rmd: {e}")
f.quit()
print(done or f"not over within {a.max:.0f} s")
