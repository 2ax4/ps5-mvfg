"""Collect the ps5-fg logs from the console (FTP, read-only) into a zip next to this script, to send back with your
report. It takes the text logs in /data (ps5-*.txt) and lists the settings; nothing on the console is changed.

usage: python collect_logs.py <console-ip> [--port 2121]
"""
import ftplib, io, os, sys, time, zipfile

if len(sys.argv) < 2:
    sys.exit(__doc__)
host = sys.argv[1]
port = int(sys.argv[sys.argv.index("--port") + 1]) if "--port" in sys.argv else 2121
f = ftplib.FTP()
f.connect(host, port, timeout=20)
f.login()
f.set_pasv(True)
lines = []
f.retrlines("LIST /data", lines.append)
entries = [(l[0], l.split()[-1], l.split()) for l in lines if l.strip()]
flags = sorted(n[len("ps5-fg-"):] for t, n, _ in entries if t == "d" and n.startswith("ps5-fg-"))
logs = [n for t, n, _ in entries if t != "d" and n.startswith("ps5-") and n.endswith(".txt")]
here = os.path.dirname(os.path.abspath(__file__))
zpath = os.path.join(here, "ps5-fg-logs-%s.zip" % time.strftime("%Y%m%d-%H%M%S"))
with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("settings.txt", "settings: " + (" ".join(flags) or "(none)") + "\n")
    for n in logs:
        b = io.BytesIO()
        try:
            f.retrbinary("RETR /data/" + n, b.write)
        except ftplib.all_errors as e:
            print("skipped", n, e)
            continue
        if b.tell() > 20 * 1024 * 1024:
            print("skipped", n, "(over 20 MB)")
            continue
        z.writestr(n, b.getvalue())
        print("got", n, b.tell(), "bytes")
    sent = os.path.join(here, "logs")
    if os.path.isdir(sent):
        for n in sorted(os.listdir(sent)):
            z.write(os.path.join(sent, n), "pc-" + n)
f.quit()
print("saved", zpath)
