"""Send a payload ELF to the PS5's elfldr (port 9021) and capture what it prints.

Reads the elfldr socket (the payload's stdout, when elfldr hands it the socket) and the klog server (port 3232,
lines with the given tag) at the same time, prints both, and saves them under the ELF's folder in runs/.

usage: python -I send_elf.py <elf> [--host <console-ip>] [--tag m0a:] [--wait 40]
"""
import argparse, os, socket, sys, threading, time
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

ap = argparse.ArgumentParser()
ap.add_argument("elf")
ap.add_argument("--host", default=None, help="the console's address (default: PS5_HOST or native/tools/local.json)")
ap.add_argument("--tag", default="m0a:")
ap.add_argument("--wait", type=float, default=40.0, help="seconds of silence before giving up")
a = ap.parse_args()
a.host = localcfg.require_host(a.host)

data = open(a.elf, "rb").read()
runs = os.path.join(os.path.dirname(os.path.abspath(a.elf)), "runs")
os.makedirs(runs, exist_ok=True)
stamp = time.strftime("%Y%m%d-%H%M%S")
sock_lines, klog_lines, stop = [], [], threading.Event()


def klog_reader():
    try:
        k = socket.create_connection((a.host, 3232), timeout=5)
        k.settimeout(1.0)
    except OSError as e:
        klog_lines.append(f"(klog 3232 not reachable: {e})")
        return
    buf = b""
    while not stop.is_set():
        try:
            chunk = k.recv(65536)
        except socket.timeout:
            continue
        except OSError:
            break
        if not chunk:
            break
        buf += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            s = line.decode("utf-8", "replace")
            if a.tag in s:
                klog_lines.append(s)
    k.close()


t = threading.Thread(target=klog_reader, daemon=True)
t.start()
time.sleep(1.0)

s = socket.create_connection((a.host, 9021), timeout=10)
s.sendall(data)
s.shutdown(socket.SHUT_WR)
s.settimeout(a.wait)
buf = b""
try:
    while True:
        chunk = s.recv(65536)
        if not chunk:
            break
        buf += chunk
        if (a.tag.rstrip(":") + ": done").encode() in buf:
            time.sleep(1.0)
except socket.timeout:
    pass
except OSError as e:
    # the console resets an idle socket after ~2 min of payload silence (m3b3c's long module_start wait,
    # 2026-11-28 07:35): keep what arrived, note the drop, and still save the run
    buf += f"\n# (connection dropped by the console: {e}; the payload may still be running)\n".encode()
s.close()
sock_lines = buf.decode("utf-8", "replace").splitlines()
time.sleep(2.0)
stop.set()
t.join(timeout=3)

out = os.path.join(runs, f"{os.path.splitext(os.path.basename(a.elf))[0]}-{stamp}.txt")
with open(out, "w", encoding="utf-8") as f:
    f.write(f"# {a.elf} -> {a.host}:9021 at {stamp}, {len(data)} bytes\n# --- socket ({len(sock_lines)} lines)\n")
    f.write("\n".join(sock_lines) + "\n")
    f.write(f"# --- klog lines with '{a.tag}' ({len(klog_lines)})\n")
    f.write("\n".join(klog_lines) + "\n")
print(f"saved {out}: socket {len(sock_lines)} lines, klog {len(klog_lines)} lines")
