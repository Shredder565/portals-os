#!/usr/bin/env python3
"""player-test.py --qemu "ARGS..." --log SERIAL --shot PNG --timeout S

Runs QEMU (the media boot 2 image: STARTUP-MEDIA2.TXT starts mplay.exe, which
opens the desktop by itself) with a monitor socket, watches the serial log,
and when the player logs "SNAPSHOT" takes a screendump (PNG, with Pillow).
The timecode squares of the frame on screen are read from the screenshot
too ("SCREEN timecode=N" is printed). Then waits until Portals powers off.
"""
import argparse, os, re, shlex, socket, subprocess, sys, tempfile, time
from PIL import Image

ap = argparse.ArgumentParser()
ap.add_argument("--qemu", required=True)
ap.add_argument("--log", required=True)
ap.add_argument("--shot", required=True)
ap.add_argument("--timeout", type=float, default=600)
a = ap.parse_args()

tmp = tempfile.mkdtemp(prefix="mplay")
mon_path = os.path.join(tmp, "mon")
cmd = ["qemu-system-x86_64"] + shlex.split(a.qemu) + ["-serial", "file:" + a.log, "-monitor", "unix:%s,server,nowait" % mon_path]
q = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def connect(path, timeout=30):
    end = time.time() + timeout
    while True:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(path)
            return s
        except OSError:
            if time.time() > end or q.poll() is not None:
                raise
            time.sleep(0.05)


def hmp(sock, c):
    sock.sendall(c.encode() + b"\n")
    data = b""
    sock.settimeout(30)
    while not data.endswith(b"(qemu) "):
        chunk = sock.recv(4096)
        if not chunk:
            break
        data += chunk
    return data


rc = 1
try:
    mon = connect(mon_path)
    hmp(mon, "")
    start, shot = time.time(), False
    while q.poll() is None and time.time() - start < a.timeout:
        txt = open(a.log, "rb").read().decode("utf-8", "replace") if os.path.exists(a.log) else ""
        if not shot and "SNAPSHOT" in txt:
            # five screendumps 150 ms apart: the first is kept; each one's timecode is compared
            # with the last frame the player had shown (its log) just before the dump
            lags = []
            for k in range(5):
                txt = open(a.log, "rb").read().decode("utf-8", "replace")
                shown = re.findall(r"SYNC frame=(\d+)", txt)
                ppm = os.path.join(tmp, "s%d.ppm" % k)
                hmp(mon, "screendump " + ppm)
                for _ in range(50):
                    if os.path.exists(ppm) and os.path.getsize(ppm) > 1000:
                        break
                    time.sleep(0.05)
                time.sleep(0.1)
                im = Image.open(ppm).convert("RGB")
                if k == 0:
                    im.save(a.shot)
                w = re.search(r"WINDOW client=(-?\d+),(-?\d+) size=(\d+)x(\d+)", txt)
                if w and shown:      # the timecode squares at the bottom of the player's client area, as the screen shows them
                    x0, y0, W, H = map(int, w.groups())
                    tc = sum(1 << b for b in range(16) if sum(im.getpixel((x0 + 16 * b + 8, y0 + H - 8))) / 3 > 128)
                    lags.append(int(shown[-1]) - tc)
                    print("SCREEN timecode=%d last_shown=%s" % (tc, shown[-1]))
                time.sleep(0.15)
            shot = True
            if lags:
                print("SCREEN lag frames=%s" % ",".join(map(str, lags)))
        time.sleep(0.2)
    rc = 0 if q.poll() is not None else 2
finally:
    if q.poll() is None:
        q.kill()
    q.wait()
sys.exit(rc)
