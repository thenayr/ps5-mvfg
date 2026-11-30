"""Send a gta6-fg payload to the console's ELF loader and show what it prints, live. The log is also saved in
./logs next to this script (and on the console as /data/gta6-fg-loader.txt).

usage: python send_payload.py <console-ip> <payload.elf> [--port 9021] [--wait 300]
"""
import argparse, os, socket, sys, time

ap = argparse.ArgumentParser()
ap.add_argument("host", help="your console's IP address")
ap.add_argument("elf")
ap.add_argument("--port", type=int, default=9021, help="the ELF loader's port (default 9021)")
ap.add_argument("--wait", type=float, default=300.0, help="seconds of silence before giving up")
a = ap.parse_args()

data = open(a.elf, "rb").read()
logs = os.path.join(os.path.dirname(os.path.abspath(__file__)), "logs")
os.makedirs(logs, exist_ok=True)
out = os.path.join(logs, "%s-%s.txt" % (os.path.splitext(os.path.basename(a.elf))[0], time.strftime("%Y%m%d-%H%M%S")))

s = socket.create_connection((a.host, a.port), timeout=10)
s.sendall(data)
s.shutdown(socket.SHUT_WR)
s.settimeout(a.wait)
print("sent %s (%d bytes). Now launch GTA VI if it is not starting already (it stays running for later launches)." % (a.elf, len(data)))
buf = b""
try:
    while True:
        chunk = s.recv(65536)
        if not chunk:
            break
        buf += chunk
        sys.stdout.write(chunk.decode("utf-8", "replace"))
        sys.stdout.flush()
        if b"gta6-fg: done" in buf or b"fwprobe: done" in buf:
            break
except socket.timeout:
    print("\n(no output for %d s)" % a.wait)
except OSError as e:
    print("\n(connection closed by the console: %s - the payload may still be running; see /data/gta6-fg-loader.txt)" % e)
s.close()
open(out, "wb").write(buf)
print("\nsaved %s" % out)
