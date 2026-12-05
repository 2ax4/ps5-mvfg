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

NAMES = ["ps5-lsfg-run.txt", "ps5-lsfg-agc.txt", "ps5-lsfg-err.txt", "ps5-probe.txt", "ps5-probe-img.txt",
         "ps5-golden.txt", "ps5-replica.txt", "ps5-chain.txt", "ps5-worker.txt", "ps5-timing.txt",
         "ps5-hang.txt", "ps5-hang.bin", "ps5-isa.txt", "ps5-isa-all.txt"]
SHOW = {"ps5-lsfg-run.txt", "ps5-lsfg-agc.txt", "ps5-replica.txt", "ps5-chain.txt", "ps5-worker.txt",
        "ps5-timing.txt"}

f = ftplib.FTP()
f.connect(host, 2121, timeout=20)
f.login()
f.set_pasv(True)
for name in NAMES:
    buf = io.BytesIO()
    try:
        f.retrbinary("RETR /data/ps5-fg/logs/" + name, buf.write)
    except ftplib.all_errors as e:
        print(f"{name}: not fetched ({e})")
        continue
    out = os.path.join(runs, f"{label}-{name.replace('ps5-', '')}")
    with open(out, "wb") as fh:
        fh.write(buf.getvalue())
    print(f"{name}: {len(buf.getvalue())} bytes -> {os.path.relpath(out)}")
    if name in SHOW:
        print(buf.getvalue().decode("utf-8", "replace"))
f.quit()
