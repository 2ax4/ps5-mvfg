"""Watch an in-game LSFG bring-up over FTP until it finishes, errors or stalls, then save + print the results.

Stops when /data/ps5-fg/logs/ps5-lsfg-ok.txt appears (success), /data/ps5-fg/logs/ps5-lsfg-err.txt changes (failure), the
driver/compiler trace /data/ps5-fg/logs/ps5-lsfg-dbg.txt stops growing for --stall seconds, or --max seconds pass.
Read-only on the console. Saves the files into native/m3b3/runs/<label>-<name>.
usage: python -I watch_bringup.py <label> [--stall 90] [--max 600] [--host <console-ip>]
"""
import argparse
import ftplib
import io
import os
import time
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

ap = argparse.ArgumentParser()
ap.add_argument("label")
ap.add_argument("--stall", type=float, default=90.0)
ap.add_argument("--max", type=float, default=600.0)
ap.add_argument("--host", default=None, help="the console's address (default: PS5_HOST or native/tools/local.json)")
ap.add_argument("--until", choices=("marker", "armed"), default="marker",
                help="armed: after the marker, keep going until the frame loop writes /data/ps5-fg/logs/ps5-lsfg-run.txt")
a = ap.parse_args()
a.host = localcfg.require_host(a.host)
runs = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "m3b3", "runs")


def connect():
    f = ftplib.FTP()
    f.connect(a.host, 2121, timeout=20)
    f.login()
    f.set_pasv(True)
    return f


def size(f, path):
    """The file's size from the directory listing, None if absent (this server answers SIZE for a
    missing file, so SIZE can't tell absence)."""
    folder, name = path.rsplit("/", 1)
    lines = []
    try:
        f.retrlines("LIST " + folder, lines.append)
    except ftplib.all_errors:
        return None
    for line in lines:
        parts = line.split(None, 8)
        if len(parts) == 9 and parts[8] == name:
            return int(parts[4])
    return None


def mdtm(f, path):
    """A change signature for the file: its listing's size + date + time (this server answers MDTM with
    502, so the old MDTM check never saw an error file being rewritten)."""
    folder, name = path.rsplit("/", 1)
    lines = []
    try:
        f.retrlines("LIST " + folder, lines.append)
    except ftplib.all_errors:
        return None
    for line in lines:
        parts = line.split(None, 8)
        if len(parts) == 9 and parts[8] == name:
            return " ".join(parts[4:8])
    return None


def get(f, path):
    b = io.BytesIO()
    try:
        f.retrbinary("RETR " + path, b.write)
    except ftplib.all_errors:
        return None
    return b.getvalue()


f = connect()
err0 = mdtm(f, "/data/ps5-fg/logs/ps5-lsfg-err.txt")
t0 = time.time()
last_size, last_change, why = None, t0, "max time"
while time.time() - t0 < a.max:
    try:
        ok = size(f, "/data/ps5-fg/logs/ps5-lsfg-ok.txt")
        dbg = size(f, "/data/ps5-fg/logs/ps5-lsfg-dbg.txt")
        err = mdtm(f, "/data/ps5-fg/logs/ps5-lsfg-err.txt")
    except (ftplib.all_errors, OSError):
        f = connect()
        continue
    now = time.time()
    if dbg != last_size:
        last_size, last_change = dbg, now
        print(f"[{now - t0:5.0f}s] trace {dbg} bytes", flush=True)
    if ok is not None and a.until == "marker":
        why = "marker written (success)"
        break
    if ok is not None and a.until == "armed":
        if size(f, "/data/ps5-fg/logs/ps5-lsfg-run.txt"):
            why = "frame loop counters written (armed)"
            break
        last_change = now  # after the marker the warm-up writes no trace: only --max ends the wait
    if err != err0:
        why = "error file rewritten (failure)"
        break
    if now - last_change > a.stall:
        why = f"trace stalled for {a.stall:.0f} s"
        break
    time.sleep(10)

print(f"STOP: {why} after {time.time() - t0:.0f} s")
os.makedirs(runs, exist_ok=True)
for name in ("ps5-lsfg-ok.txt", "ps5-lsfg-err.txt", "ps5-lsfg-step.txt", "ps5-devmem.txt", "ps5-worker.txt",
             "ps5-chain.txt", "ps5-lsfg-run.txt", "ps5-timing.txt", "ps5-lsfg-dbg.txt"):
    data = get(f, "/data/ps5-fg/logs/" + name)
    if data is None:
        print(f"===== {name}: (absent)")
        continue
    open(os.path.join(runs, f"{a.label}-{name}"), "wb").write(data)
    text = data.decode("utf-8", "replace")
    if name == "ps5-lsfg-dbg.txt":
        lines = text.splitlines()
        print(f"===== {name}: {len(lines)} lines, pipelines started (e1) {sum(x.startswith('e1') for x in lines)}, "
              f"compiled (c7) {sum(x.startswith('c7') for x in lines)}")
        print("\n".join(lines[-20:]))
    else:
        print(f"===== {name}\n{text[-1500:]}")
f.quit()
