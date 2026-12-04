"""Live A/B of the 40->120 loop's modes (loop_label_multi.inc's switches), over FTP.

For each mode: set its flag directories in /data (MKD/RMD - the same mechanism as fg_toggle.py), wait for the
module's twice-a-second poll + a settle time, then read /data/ps5-fg/logs/ps5-lsfg-run.txt at the start and end of a window
and report real fps, generated frames/s and frames on screen/s from the counter deltas (the module's own clock,
elapsed_ms). The flags are put back as they were found at the end (so nosuspend stays on).

usage: python -I fg_measure.py [modes...] [--window 15] [--settle 4] [--host <console-ip>]
modes: gens2 (default, no flags), gens1, gens0, gate (gens2 + the gate)
"""
import argparse
import ftplib
import io
import re
import time
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

FLAGS = {"gens2": [], "gens1": ["gens1"], "gens0": ["gens0"], "gate": ["gate"],
         "nosuspend": ["nosuspend"], "nobarrier": ["nobarrier"],
         "nosusp+nobar": ["nosuspend", "nobarrier"]}
ALL = sorted({f for fl in FLAGS.values() for f in fl})

ap = argparse.ArgumentParser()
ap.add_argument("modes", nargs="*", default=["gens2", "gens0", "gens1", "gate"])
ap.add_argument("--window", type=float, default=15.0)
ap.add_argument("--settle", type=float, default=4.0)
ap.add_argument("--host", default=None, help="the console's address (default: PS5_HOST or native/tools/local.json)")
a = ap.parse_args()
a.host = localcfg.require_host(a.host)


def connect():
    f = ftplib.FTP()
    f.connect(a.host, 2121, timeout=20)
    f.login()
    f.set_pasv(True)
    return f


def present(f):
    names = set()
    lines = []
    f.retrlines("LIST /data/ps5-fg/switches", lines.append)
    for line in lines:
        parts = line.split(None, 8)
        if len(parts) == 9:
            names.add(parts[8])
    return names


def set_flags(f, want):
    have = present(f)
    for flag in ALL:
        if flag in want and flag not in have:
            f.mkd("/data/ps5-fg/switches/" + flag)
        elif flag not in want and flag in have:
            f.rmd("/data/ps5-fg/switches/" + flag)


def counters(f):
    b = io.BytesIO()
    f.retrbinary("RETR /data/ps5-fg/logs/ps5-lsfg-run.txt", b.write)
    text = b.getvalue().decode("utf-8", "replace")
    first = text.splitlines()[0] if text else ""
    vals = {k: int(v) for k, v in re.findall(r"\b(flips|ok|hook|elapsed_ms)=(\d+)", first)}
    m = re.search(r"real_flips (\d+)", text)
    vals["real"] = int(m.group(1)) if m else 0
    m = re.search(r"made by gens: 0:(\d+) 1:(\d+) 2:(\d+)", text)
    if m:
        vals["g0"], vals["g1"], vals["g2"] = (int(x) for x in m.groups())
    return vals, text


f = connect()
results = []
initial = sorted(present(f) & set(ALL))  # restored at the end (e.g. ps5-fg-nosuspend stays on)
try:
    for mode in a.modes:
        set_flags(f, FLAGS[mode])
        time.sleep(a.settle)
        c0, _ = counters(f)
        time.sleep(a.window)
        c1, text1 = counters(f)
        dt = (c1.get("elapsed_ms", 0) - c0.get("elapsed_ms", 0)) / 1000.0
        if dt <= 0:
            print(f"{mode}: no new counters in the window (the loop may be stopped)")
            continue
        game = (c1["hook"] - c0["hook"]) / dt
        gen = (c1["ok"] - c0["ok"]) / dt
        real = (c1["real"] - c0["real"]) / dt
        results.append((mode, game, gen, real + gen, dt))
        print(f"{mode:6s}: game {game:5.1f} fps, generated {gen:5.1f}/s, on screen {real + gen:6.1f}/s "
              f"(window {dt:.1f} s)", flush=True)
finally:
    set_flags(f, initial)
    f.quit()
print(f"flags restored to what they were: {', '.join(initial) if initial else 'none'}")
