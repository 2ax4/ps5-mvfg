"""Download a file from the PS5 ftpsrv (port 2121) and print its contents (text) or hex (binary).
usage: python -I ftp_get.py <remote-path> [--host <console-ip>]
"""
import ftplib, io, sys
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

remote = sys.argv[1]
host = sys.argv[sys.argv.index("--host") + 1] if "--host" in sys.argv else localcfg.require_host()

f = ftplib.FTP()
f.connect(host, 2121, timeout=15)
f.login()
f.set_pasv(False)
buf = io.BytesIO()
try:
    f.retrbinary("RETR " + remote, buf.write)
except ftplib.all_errors as e:
    print("RETR failed:", e)
    f.quit()
    sys.exit(1)
f.quit()
data = buf.getvalue()
print(f"--- {remote} ({len(data)} bytes) ---")
print(data.decode("utf-8", "replace"))
