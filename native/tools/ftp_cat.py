"""Print a text file from the console's /data over FTP (read-only), optionally only lines matching a regex or the last N.
usage: python -I ftp_cat.py gta6-worker.txt [--grep REGEX] [--tail N] [--host <console-ip>]
"""
import argparse
import ftplib
import io
import re
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

ap = argparse.ArgumentParser()
ap.add_argument("name")
ap.add_argument("--grep")
ap.add_argument("--tail", type=int, default=0)
ap.add_argument("--host", default=None, help="the console's address (default: PS5_HOST or native/tools/local.json)")
a = ap.parse_args()
a.host = localcfg.require_host(a.host)
f = ftplib.FTP()
f.connect(a.host, 2121, timeout=30)
f.login()
f.set_pasv(True)
buf = io.BytesIO()
f.retrbinary("RETR /data/" + a.name.lstrip("/").replace("data/", ""), buf.write)
f.quit()
lines = buf.getvalue().decode("utf-8", "replace").splitlines()
if a.grep:
    lines = [l for l in lines if re.search(a.grep, l)]
if a.tail:
    lines = lines[-a.tail:]
print("\n".join(lines))
