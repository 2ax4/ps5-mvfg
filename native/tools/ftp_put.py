"""Upload a file to the PS5's ftpsrv (port 2121). Handles its quirks: DELE answers 226 (ftplib raises), STOR no truncate.
usage: python -I ftp_put.py <local> <remote-dir> <remote-name> [--host <console-ip>]
"""
import ftplib, os, socket, sys
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

local, rdir, rname = sys.argv[1], sys.argv[2], sys.argv[3]
host = sys.argv[sys.argv.index("--host") + 1] if "--host" in sys.argv else localcfg.require_host()

f = ftplib.FTP()
f.connect(host, 2121, timeout=15)
f.login()
f.set_pasv(False)  # the PS5 ftpsrv wants active-mode data connections here
f.cwd(rdir)
# delete any existing file first (STOR does not truncate); DELE answers 226 -> ftplib raises, ignore
try:
    f.delete(rname)
except ftplib.all_errors:
    pass
with open(local, "rb") as fh:
    try:
        f.storbinary("STOR " + rname, fh)
    except ftplib.all_errors as e:
        print("STOR note:", e)
# verify via SIZE
try:
    size = f.size(rname)
except ftplib.all_errors:
    size = None
local_size = os.path.getsize(local)
print(f"uploaded {local} -> {rdir}/{rname}: local {local_size} bytes, remote SIZE {size}")
f.quit()
