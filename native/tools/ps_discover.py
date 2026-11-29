"""Ask a PS5 for its firmware over Remote Play discovery (UDP 9302): one SRCH packet, the console's own reply.
Sends nothing to the jailbreak (no payload, no FTP); works whenever the console is on and Remote Play is enabled.
usage: python -I ps_discover.py [host]      (default: PS5_HOST or native/tools/local.json)
The Pro on 11.40 answers system-version:11400005 -> "firmware 11.40". The host-id line is left out."""
import socket
import sys
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

host = sys.argv[1] if len(sys.argv) > 1 else localcfg.require_host()
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(3.0)
s.sendto(b"SRCH * HTTP/1.1\ndevice-discovery-protocol-version:00030010\n", (host, 9302))
try:
    data, _ = s.recvfrom(4096)
except socket.timeout:
    sys.exit(f"{host}: no answer on UDP 9302 (console off / in rest mode, or Remote Play disabled)")
finally:
    s.close()

version = None
for line in data.decode("utf-8", "replace").splitlines():
    if line.lower().startswith("host-id:"):
        continue
    print(line)
    if line.lower().startswith("system-version:"):
        version = line.split(":", 1)[1].strip()
if version and version.isdigit():
    v = version.zfill(8)
    print(f"\nfirmware {int(v[0:2])}.{v[2:4]} (system-version {version})")
else:
    print("\nno system-version in the reply")
