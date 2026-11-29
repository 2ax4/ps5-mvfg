import os, socket, sys, threading, time

host = os.environ.get("PS5_HOST") or sys.exit("set PS5_HOST to the console's address")
port = 3232
duration = float(sys.argv[1]) if len(sys.argv) > 1 else 20.0

try:
    k = socket.create_connection((host, port), timeout=5)
    k.settimeout(1.0)
except OSError as e:
    print(f"klog unreachable: {e}")
    sys.exit(1)

buf = b""
end = time.time() + duration
interesting = ("signal", "sigsegv", "sigill", "sigtrap", "sigbus", "segv", "trap", "fault", "core", "terminated",
               "eboot", "crash", "panic", "general protection", "protection fault", "kill")
while time.time() < end:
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
        low = s.lower()
        if any(kw in low for kw in interesting):
            print(s)
k.close()
