"""Fetch one run's result files from the Pro's /data over FTP (passive mode) into native/m3b3/runs/
as <label>-<name>, and print the short text ones.
usage: python -I fetch_results.py <label> [--host <console-ip>]
e.g.   python -I native/tools/fetch_results.py replica-20261127-2230
"""
import ftplib
import io
import os
import sys
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

label = sys.argv[1]
host = sys.argv[sys.argv.index("--host") + 1] if "--host" in sys.argv else localcfg.require_host()
runs = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "m3b3", "runs")
os.makedirs(runs, exist_ok=True)

NAMES = ["gta6-lsfg-run.txt", "gta6-lsfg-agc.txt", "gta6-lsfg-err.txt", "gta6-probe.txt", "gta6-probe-img.txt",
         "gta6-golden.txt", "gta6-replica.txt", "gta6-chain.txt", "gta6-worker.txt", "gta6-timing.txt",
         "gta6-hang.txt", "gta6-hang.bin", "gta6-isa.txt", "gta6-isa-all.txt"]
SHOW = {"gta6-lsfg-run.txt", "gta6-lsfg-agc.txt", "gta6-replica.txt", "gta6-chain.txt", "gta6-worker.txt",
        "gta6-timing.txt"}

f = ftplib.FTP()
f.connect(host, 2121, timeout=20)
f.login()
f.set_pasv(True)
for name in NAMES:
    buf = io.BytesIO()
    try:
        f.retrbinary("RETR /data/" + name, buf.write)
    except ftplib.all_errors as e:
        print(f"{name}: not fetched ({e})")
        continue
    out = os.path.join(runs, f"{label}-{name.replace('gta6-', '')}")
    with open(out, "wb") as fh:
        fh.write(buf.getvalue())
    print(f"{name}: {len(buf.getvalue())} bytes -> {os.path.relpath(out)}")
    if name in SHOW:
        print(buf.getvalue().decode("utf-8", "replace"))
f.quit()
