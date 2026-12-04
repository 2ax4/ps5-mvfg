"""Collect the ps5-fg logs from the console (FTP, read-only) into a zip next to this script, to send back with your
report. It takes the payload's report bundle (/data/ps5-fg/report.zip), the text logs in /data/ps5-fg/logs, your
settings file and the list of switches that are on; nothing on the console is changed.
(A console still on the layout from before 2026-12-04 - /data/ps5-framegen-logs, /data/ps5-fg-<name> - is read too.)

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


def entries(path):
    lines = []
    try:
        f.retrlines("LIST " + path, lines.append)
    except ftplib.all_errors:
        return []
    return [(l[0], l.split()[-1]) for l in lines if l.strip() and not l.split()[-1].startswith(".")]


def get(path):
    b = io.BytesIO()
    try:
        f.retrbinary("RETR " + path, b.write)
    except ftplib.all_errors as e:
        print("skipped", path, e)
        return None
    if b.tell() > 20 * 1024 * 1024:
        print("skipped", path, "(over 20 MB)")
        return None
    return b.getvalue()


flags = sorted(n for t, n in entries("/data/ps5-fg/switches") if t == "d")
old = entries("/data")
flags += sorted(n[len("ps5-fg-"):] + " (old place)" for t, n in old if t == "d" and n.startswith("ps5-fg-"))
files = [("/data/ps5-fg/" + n, n) for n in ("report.zip", "report-prev.zip", "settings.txt")]
files += [("/data/ps5-fg/logs/" + n, "logs/" + n) for t, n in entries("/data/ps5-fg/logs") if t != "d" and n.endswith(".txt")]
files += [("/data/ps5-framegen-logs/" + n, "old-logs/" + n) for t, n in entries("/data/ps5-framegen-logs")
          if t != "d" and n.endswith(".txt")]
here = os.path.dirname(os.path.abspath(__file__))
zpath = os.path.join(here, "ps5-fg-logs-%s.zip" % time.strftime("%Y%m%d-%H%M%S"))
with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("switches.txt", "switches on: " + (" ".join(flags) or "(none)") + "\n")
    for path, name in files:
        data = get(path)
        if data is None:
            continue
        z.writestr(name, data)
        print("got", name, len(data), "bytes")
    sent = os.path.join(here, "logs")
    if os.path.isdir(sent):
        for n in sorted(os.listdir(sent)):
            z.write(os.path.join(sent, n), "pc-" + n)
f.quit()
print("saved", zpath)
