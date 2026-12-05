"""FSR3 replay: capture an A/B pair on the console (motion + depth of both real frames and both final frames), then run
the console's own FSR3 shaders (native/m3b3/fsr3/*.comp) on it on the PC - lavapipe in Docker - as often as needed,
with any edit to fi_resolve.comp, and look at the generated frame. README.md next to this file has the whole workflow.

  python -I native/tools/replay/replay.py capture <name>     arm /data/ps5-fg/switches/replay now, wait, fetch, prepare
  python -I native/tools/replay/replay.py build              docker image (once) + shaders + host from the live sources
  python -I native/tools/replay/replay.py run <name> [--flags 40000] [--not 0] [--tint] [--tag x] [--crop x0,y0,w,h]
  python -I native/tools/replay/replay.py list               captured sets

Runs go to native/m3b3/runs/replay-<name>/ (gitignored): in/ (the shader inputs), A.png B.png, gen-<tag>.png,
strip-<tag>.png (A | G | B, half size), crop-<tag>.png, and with --tint branch-<tag>.png + the per-branch shares.
The console is reached through the PS5Upload engine's MCP server (http://127.0.0.1:19113/mcp, running on this PC);
the console address comes from PS5_HOST or native/tools/local.json.
"""
import argparse
import json
import os
import subprocess
import sys
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import localcfg  # noqa: E402

import numpy as np  # noqa: E402
from PIL import Image  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
RUNS = os.path.join(REPO, "native", "m3b3", "runs")
LOGS = "/data/ps5-fg/logs"
W4, H4 = 3840, 2160
MCP = "http://127.0.0.1:19113/mcp"


# ---------------------------------------------------------------- console (PS5Upload MCP)
class Console:
    def __init__(self):
        self.host = localcfg.require_host(None)
        self.sid = None
        self._post({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                    "params": {"protocolVersion": "2025-03-26", "capabilities": {},
                               "clientInfo": {"name": "replay", "version": "1"}}})
        self._post({"jsonrpc": "2.0", "method": "notifications/initialized"})

    def _post(self, body):
        h = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"}
        if self.sid:
            h["Mcp-Session-Id"] = self.sid
        r = urllib.request.urlopen(urllib.request.Request(MCP, json.dumps(body).encode(), h), timeout=300)
        txt = r.read().decode("utf-8", "replace")
        self.sid = r.headers.get("Mcp-Session-Id") or self.sid
        for line in txt.splitlines():
            if line.startswith("data:"):
                txt = line[5:].strip()
        return txt

    def call(self, tool, **args):
        if tool != "jobs_wait":
            args.setdefault("console", self.host)
        txt = self._post({"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": tool, "arguments": args}})
        d = json.loads(txt)
        if "error" in d:
            raise RuntimeError(f"{tool}: {d['error']}")
        out = "".join(c.get("text", "") for c in d.get("result", {}).get("content", []))
        try:
            return json.loads(out)
        except ValueError:
            return out

    def read(self, path):
        off, parts = 0, []
        while True:
            d = self.call("files_read", path=path, offset=off)
            if not isinstance(d, dict) or not d.get("text"):
                break
            parts.append(d["text"])
            off += len(d["text"].encode("utf-8"))
            if off >= d.get("size", 0):
                break
        return "".join(parts)

    def download(self, src, dest_dir):
        self.call("files_download", src_path=src, kind="file", dest_dir=dest_dir)


# ---------------------------------------------------------------- frames
def _dtx(x):
    x &= 127
    return ((x << 2) & 0x0C) ^ ((x << 5) & 0x380) ^ ((x << 4) & 0x400) ^ ((x << 6) & 0x800) ^ ((x << 9) & 0xA000)


def _dty(y):
    y &= 127
    return ((y << 4) & 0x70) ^ ((y << 5) & 0xF00) ^ ((y << 9) & 0x1000) ^ ((y << 8) & 0x4000)


_xs, _ys = np.arange(W4), np.arange(H4)
_IDX = (((_ys >> 7)[:, None] * (W4 // 128) * 65536 + (_xs >> 7)[None, :] * 65536 +
         (np.array([_dtx(x) for x in range(128)])[_xs & 127][None, :] ^
          np.array([_dty(y) for y in range(128)])[_ys & 127][:, None])) >> 2)


def detile(raw):
    """a console frame (3840x2176, 64KB_R_X tiles, 4 B a pixel) -> 2160 x 3840 uint32 words"""
    return np.frombuffer(raw, dtype=np.uint32)[_IDX]


_PQ = (2610 / 16384, 2523 / 4096 * 128, 3424 / 4096, 2413 / 4096 * 32, 2392 / 4096 * 32)
_M2020 = np.array([[1.6605, -0.5876, -0.0728], [-0.1246, 1.1329, -0.0083], [-0.0182, -0.1006, 1.1187]], np.float32)


def to_rgb(words, hdr):
    """uint32 words -> 8-bit sRGB for viewing: 10-bit PQ BT.2020 tone-mapped like the TV (203 nits = paper white), or
    RGBA8 as is"""
    if not hdr:
        return np.stack([((words >> s) & 255).astype(np.uint8) for s in (0, 8, 16)], -1)
    m1, m2, c1, c2, c3 = _PQ
    e = np.stack([((words >> s) & 1023).astype(np.float32) / 1023.0 for s in (0, 10, 20)], -1)
    p = np.power(e, 1 / m2)
    lin = np.clip((10000.0 * np.power(np.maximum(p - c1, 0) / (c2 - c3 * p), 1 / m1)) @ _M2020.T, 0, None) / 203.0
    lin = lin / (1.0 + lin / 4.0) * 1.25
    s = np.where(lin <= 0.0031308, 12.92 * lin, 1.055 * np.power(np.clip(lin, 0, 1), 1 / 2.4) - 0.055)
    return (np.clip(s, 0, 1) * 255 + 0.5).astype(np.uint8)


# ---------------------------------------------------------------- the debug tint (fi_resolve.comp dbg_col)
TINT = {0: (128, 128, 128), 1: (255, 255, 255), 2: (0, 255, 0), 3: (0, 255, 255), 4: (0, 0, 255), 5: (255, 255, 0),
        6: (255, 128, 0), 7: (255, 0, 255), 8: (128, 0, 255), 9: (255, 128, 192), 10: (255, 0, 0), 11: (128, 0, 0),
        12: (160, 0, 160), 13: (128, 192, 255), 14: (255, 255, 160)}
NAMES = {0: "still", 1: "minimap", 2: "A+B blend", 3: "shadow hold", 4: "OF fusion", 5: "ramp/snap", 6: "A only",
         7: "A held", 8: "B only", 9: "B held", 10: "neither:B", 11: "neither:A", 12: "neither held", 13: "HUD",
         14: "shadow moved"}


def branch_ids(words, hdr):
    """the branch-ID output (resolve flags bit 11 + bit 19): red = branch * 16, green = 255 on a hole"""
    if hdr:
        r, g = (words & 1023) / 4.0, ((words >> 10) & 1023) / 4.0
    else:
        r, g = (words & 255).astype(np.float32), ((words >> 8) & 255).astype(np.float32)
    return np.rint(r / 16.0).astype(np.int16), g > 127.0


# ---------------------------------------------------------------- commands
def run_dir(name):
    return os.path.join(RUNS, "replay-" + name)


def cmd_capture(a):
    d = run_dir(a.name)
    os.makedirs(d, exist_ok=True)
    con = Console()
    before = con.read(f"{LOGS}/ps5-worker.txt").count("mvcalib: saved")
    con.call("files_mkdir", path="/data/ps5-fg/switches/replay")
    print("armed", time.strftime("%H:%M:%S"), flush=True)
    try:
        for _ in range(90):
            log = con.read(f"{LOGS}/ps5-worker.txt")
            if log.count("mvcalib: saved") > before:
                break
            if "giving up" in log.split("mvcalib: armed")[-1]:
                sys.exit("capture gave up (see ps5-worker.txt: the frames did not come in sequence)")
            time.sleep(1)
        else:
            sys.exit("no capture in 90 s (is the build one with /data/ps5-fg/switches/replay, and FSR3 on?)")
    finally:
        con.call("files_delete", path="/data/ps5-fg/switches/replay")
    index = con.read(f"{LOGS}/ps5-cal-index.txt")
    open(os.path.join(d, "index.txt"), "w").write(index)
    rows = [ln.split() for ln in index.splitlines() if " seq " in ln]
    for r in rows:
        for f in (f"ps5-cal-mv-{r[0]}-{r[2]}.bin", f"ps5-cal-frame-{r[0]}-{r[2]}.raw"):
            if os.path.exists(os.path.join(d, f)):
                os.remove(os.path.join(d, f))
            con.download(f"{LOGS}/{f}", d)
    # the downloads are jobs: wait for the files to be whole
    want = {f"ps5-cal-frame-{r[0]}-{r[2]}.raw": None for r in rows}
    for _ in range(120):
        if all(os.path.exists(os.path.join(d, f)) and os.path.getsize(os.path.join(d, f)) >= 3840 * 2176 * 4 for f in want):
            break
        time.sleep(1)
    time.sleep(2)
    prepare(d)


def prepare(d):
    """the index + files of a capture -> in/ (linear, what replay.cpp reads) + A.png / B.png"""
    rows = []
    for ln in open(os.path.join(d, "index.txt")).read().splitlines():
        t = ln.split()
        if len(t) > 12 and t[1] == "seq":
            info = dict(zip(t[3:12:2], t[4:13:2]))  # ran, size, hdr, frame
            rows.append((int(t[0]), int(t[2]), info))
    if len(rows) < 2 or "frame" not in rows[0][2]:
        sys.exit("not a replay capture (needs 2 slots and the index's 'frame' field: /data/ps5-fg/switches/replay, build CAL13+)")
    (sa, qa, ia), (sb, qb, ib) = rows[0], rows[1]
    fa, fb = int(ia["frame"]), int(ib["frame"])
    if fb != fa + 1 or fa != qa + 1:
        sys.exit(f"slots do not pair: frames {fa}, {fb}, vectors recorded at {qa}, {qb}")
    hdr = int(ia["hdr"])
    os.makedirs(os.path.join(d, "in"), exist_ok=True)
    sizes = []
    for tag, s, q, info in (("A", sa, qa, ia), ("B", sb, qb, ib)):
        w, h = map(int, info["size"].split("x"))
        sizes += [w, h]
        mv = np.fromfile(os.path.join(d, f"ps5-cal-mv-{s}-{q}.bin"), np.uint32)
        if mv.size != w * h * 2:
            sys.exit(f"slot {s}: {mv.size // 2} texels, index says {w}x{h}")
        mv[0::2].tofile(os.path.join(d, "in", f"{tag}.mv"))
        mv[1::2].tofile(os.path.join(d, "in", f"{tag}.depth"))
        words = detile(open(os.path.join(d, f"ps5-cal-frame-{s}-{q}.raw"), "rb").read())
        np.ascontiguousarray(words).tofile(os.path.join(d, "in", f"{tag}.words"))
        Image.fromarray(to_rgb(words, hdr)).save(os.path.join(d, f"{tag}.png"))
    open(os.path.join(d, "in", "params.txt"), "w").write(f"{sizes[0]} {sizes[1]} {sizes[2]} {sizes[3]} {fa} {hdr}\n")
    print(f"prepared {d}: frames {fa} -> {fb}, render {sizes[0]}x{sizes[1]}, hdr {hdr}")


def docker(*cmd):
    return subprocess.run(["docker", "run", "--rm", "-v", f"{REPO}:/work", "-w", "/work", "ps5-mvfg-replay", *cmd],
                          capture_output=True, text=True)


def cmd_build(a):
    if subprocess.run(["docker", "image", "inspect", "ps5-mvfg-replay"], capture_output=True).returncode != 0:
        subprocess.run(["docker", "build", "-t", "ps5-mvfg-replay", HERE], check=True)
    r = docker("bash", "-c", "tr -d '\\r' < native/tools/replay/build.sh > /tmp/b.sh && bash /tmp/b.sh")
    sys.stdout.write(r.stdout + r.stderr)
    if r.returncode:
        sys.exit(r.returncode)


def cmd_run(a):
    d = run_dir(a.name)
    if not os.path.exists(os.path.join(d, "in", "params.txt")):
        prepare(d)
    if not a.no_build:
        cmd_build(a)
    hdr = int(open(os.path.join(d, "in", "params.txt")).read().split()[5])
    flags = int(a.flags, 16)
    tag = a.tag or f"{flags:x}"
    rel = os.path.relpath(d, REPO).replace(os.sep, "/")
    t0 = time.time()
    runs = [(flags, f"gen-{tag}.raw")] + ([(flags | 0x80800, f"ids-{tag}.raw")] if a.tint else [])
    for fl, outname in runs:
        r = docker("native/tools/replay/build/replay", f"{rel}/in", "native/tools/replay/build", f"{rel}/{outname}",
                   f"{fl:x}", a.not_flags)
        sys.stdout.write(r.stderr)
        if r.returncode:
            sys.exit(r.returncode)
    print(f"replayed in {time.time() - t0:.0f} s")
    G = np.fromfile(os.path.join(d, f"gen-{tag}.raw"), np.uint32).reshape(H4, W4)
    S = [np.asarray(Image.open(os.path.join(d, "A.png"))), to_rgb(G, hdr), np.asarray(Image.open(os.path.join(d, "B.png")))]
    Image.fromarray(S[1]).save(os.path.join(d, f"gen-{tag}.png"))
    gap = lambda h: np.full((h, 8, 3), 255, np.uint8)  # noqa: E731
    strip = np.concatenate([S[0], gap(H4), S[1], gap(H4), S[2]], 1)
    Image.fromarray(strip).resize((strip.shape[1] // 2, H4 // 2), Image.LANCZOS).save(os.path.join(d, f"strip-{tag}.png"))
    if a.crop:
        x0, y0, w, h = map(int, a.crop.split(","))
        c = np.concatenate([S[0][y0:y0 + h, x0:x0 + w], gap(h), S[1][y0:y0 + h, x0:x0 + w], gap(h),
                            S[2][y0:y0 + h, x0:x0 + w]], 1)
        Image.fromarray(c).save(os.path.join(d, f"crop-{tag}.png"))
    if a.tint:
        best, hole = branch_ids(np.fromfile(os.path.join(d, f"ids-{tag}.raw"), np.uint32).reshape(H4, W4), hdr)
        img = np.zeros((H4, W4, 3), np.uint8)
        for b, c in TINT.items():
            img[best == b] = c
        stripe = ((_xs[None, :] + _ys[:, None]) & 8) != 0
        img[hole & stripe] //= 2
        over = (S[1].astype(np.uint16) + img) // 2  # the generated frame under the tint, as on the console
        Image.fromarray(img).resize((W4 // 2, H4 // 2), Image.NEAREST).save(os.path.join(d, f"branch-{tag}.png"))
        Image.fromarray(over.astype(np.uint8)).resize((W4 // 2, H4 // 2), Image.LANCZOS).save(
            os.path.join(d, f"tint-{tag}.png"))
        np.save(os.path.join(d, f"ids-{tag}.npy"), best)
        parts = sorted(((np.mean(best == b), b) for b in TINT), reverse=True)
        print("branches: " + ", ".join(f"{NAMES[b]} {p * 100:.1f}%" for p, b in parts if p > 0.001) +
              f" | holes {hole.mean() * 100:.1f}%")
    print("wrote", os.path.join(d, f"strip-{tag}.png"))


def cmd_list(a):
    for n in sorted(os.listdir(RUNS)):
        if n.startswith("replay-"):
            p = os.path.join(RUNS, n, "in", "params.txt")
            print(n[7:], open(p).read().strip() if os.path.exists(p) else "(not prepared)")


ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
sp = ap.add_subparsers(dest="cmd", required=True)
p = sp.add_parser("capture")
p.add_argument("name")
p.set_defaults(fn=cmd_capture)
p = sp.add_parser("build")
p.set_defaults(fn=cmd_build)
p = sp.add_parser("run")
p.add_argument("name")
p.add_argument("--flags", default="0", help="hex, OR'd into the resolve's flags: 40000 = fill_fix (bit 18), "
               "20000 = shadow_move (bit 17)")
p.add_argument("--not", dest="not_flags", default="0", help="hex, cleared from the resolve's flags")
p.add_argument("--tint", action="store_true", help="also the exact branch per pixel (bits 11 + 19): branch-<tag>.png, "
               "tint-<tag>.png (over the frame), ids-<tag>.npy, and each branch's share")
p.add_argument("--tag", help="output name (default: the flags in hex)")
p.add_argument("--crop", help="x0,y0,w,h in 4K px: a full-size A | G | B crop")
p.add_argument("--no-build", action="store_true", help="skip recompiling the shaders")
p.set_defaults(fn=cmd_run)
p = sp.add_parser("list")
p.set_defaults(fn=cmd_list)
a = ap.parse_args()
a.fn(a)
