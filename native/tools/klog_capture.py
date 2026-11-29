"""Read the PS5's klog stream (port 3232) and save every line to a file.
usage: python -I klog_capture.py <seconds> <outfile>"""
import socket, sys, time
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

secs = float(sys.argv[1])
out = sys.argv[2]
s = socket.create_connection((localcfg.require_host(), 3232), timeout=5)
s.settimeout(1.0)
buf = b""
end = time.time() + secs
while time.time() < end:
    try:
        chunk = s.recv(65536)
    except socket.timeout:
        continue
    except OSError:
        break
    if not chunk:
        break
    buf += chunk
s.close()
open(out, "wb").write(buf)
print(f"klog: {len(buf)} bytes in {secs}s -> {out}")
