#!/usr/bin/env python3
"""d3d-test.py - boot the Direct3D test image in QEMU (2 CPUs) and check the two demo programs (d3d9cube:
Direct3D 9, fixed-function vertex pipeline + a ps_2_0 pixel shader; d3d11cubes: Direct3D 11, a DXGI swap chain,
instanced cubes with constant buffers and a depth buffer) through their "D3DTEST ..." lines on the serial console
and a screenshot of each (screendump -> OUT/NAME.png). Prints PASS/FAIL lines and the frame rates; exits 1 on any
failure. QEMU is always killed at the end (only the process started here). Standard library only."""
import argparse, os, re, shlex, socket, struct, subprocess, sys, tempfile, threading, time, zlib

def connect(path, timeout=30):
    end = time.time() + timeout
    while True:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); s.connect(path); return s
        except OSError:
            if time.time() > end: raise
            time.sleep(0.05)

def cpu_seconds(pid):
    """user + system CPU time of a process (all its threads) so far"""
    try:
        f = open("/proc/%d/stat" % pid).read().rsplit(")", 1)[1].split()
        return (int(f[11]) + int(f[12])) / os.sysconf("SC_CLK_TCK")
    except (OSError, IndexError, ValueError): return 0.0

class Serial:
    def __init__(self, path, log, pid=0):
        self.sock = connect(path); self.log = open(log, "wb"); self.buf = b""; self.lock = threading.Lock()
        self.pid = pid; self.marks = {}; self.seen = 0      # marks: "NAME frame N" -> QEMU's CPU seconds when the line arrived
        threading.Thread(target=self._reader, daemon=True).start()
    def _reader(self):
        rx = re.compile(rb"D3DTEST (\S+) frame (\d+)")
        while True:
            try: data = self.sock.recv(4096)
            except OSError: return
            if not data: return
            with self.lock:
                self.buf += data; self.log.write(data); self.log.flush()
                for m in rx.finditer(self.buf, max(0, self.seen - 64)):
                    key = (m.group(1).decode(), int(m.group(2)))
                    if key not in self.marks: self.marks[key] = cpu_seconds(self.pid)
                self.seen = len(self.buf)
    def cpu_per_frame(self, name, a, b):
        """QEMU CPU milliseconds per frame between the lines "frame a" and "frame b" of a demo: the work a frame
        costs, whatever else the build host is doing (the frame rate itself depends on that)"""
        with self.lock: x, y = self.marks.get((name, a)), self.marks.get((name, b))
        return (y - x) * 1000.0 / (b - a) if x is not None and y is not None and y > x else 0.0
    def text(self):
        with self.lock: return self.buf.decode("utf-8", "replace").replace("\r", "")
    def wait_re(self, pattern, timeout):
        end = time.time() + timeout; rx = re.compile(pattern)
        while time.time() < end:
            m = rx.search(self.text())
            if m: return m
            time.sleep(0.2)
        return None

class Monitor:
    def __init__(self, path): self.sock = connect(path); self._prompt()
    def _prompt(self):
        data = b""; self.sock.settimeout(60)
        while not data.endswith(b"(qemu) "):
            chunk = self.sock.recv(4096)
            if not chunk: break
            data += chunk
        return data
    def cmd(self, c): self.sock.sendall(c.encode() + b"\n"); return self._prompt()

def read_ppm(path):
    data = open(path, "rb").read(); fields, pos = [], 0
    while len(fields) < 4:
        while data[pos:pos + 1].isspace(): pos += 1
        start = pos
        while not data[pos:pos + 1].isspace(): pos += 1
        fields.append(data[start:pos])
    pos += 1
    w, h = int(fields[1]), int(fields[2])
    return w, h, data[pos:pos + w * h * 3]

def write_png(png, w, h, px):
    raw = b"".join(b"\0" + px[y * w * 3:(y + 1) * w * 3] for y in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    open(png, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))

results = []
def check(ok, name, detail=""):
    results.append(ok)
    print("%s d3d %s%s" % ("PASS" if ok else "FAIL", name, (" (" + detail + ")") if detail else ""), flush=True)

# name: colour classes that must each cover at least `need` pixels of the window's client area: (label, test(r, g, b), need)
CLASSES = {
    "d3d9cube": [("orange checker", lambda r, g, b: r > 110 and 40 < g < 160 and b < 90 and r - g > 45, 4000), ("cream checker", lambda r, g, b: r > 130 and g > 120 and b > 100 and r - b < 80, 4000),
                 ("background", lambda r, g, b: 15 < r < 40 and 8 < g < 30 and b < 25, 50000)],
    "d3d11cubes": [("coloured cubes", lambda r, g, b: max(r, g, b) > 60 and max(r, g, b) - min(r, g, b) > 30, 12000), ("background", lambda r, g, b: r < 30 and 12 < g < 40 and 20 < b < 50 and b > r, 50000),
                   ("at least four hues", None, 4)],
}

def main():
    ap = argparse.ArgumentParser()
    for a in ("--img", "--code", "--vars", "--out"): ap.add_argument(a, required=True)
    ap.add_argument("--timeout", type=int, default=1500); ap.add_argument("--extra", default=""); ap.add_argument("--smp", default="2")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="portals-d3d-")
    ser_path, mon_path = os.path.join(tmp, "serial"), os.path.join(tmp, "monitor")
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", "-smp", args.smp,
           "-drive", "if=pflash,format=raw,readonly=on,file=" + args.code, "-drive", "if=pflash,format=raw,file=" + args.vars,
           "-drive", "format=raw,snapshot=on,file=" + args.img, "-display", "none", "-net", "none", "-no-reboot",
           "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % ser_path, "-serial", "chardev:ser",
           "-monitor", "unix:%s,server,nowait" % mon_path] + shlex.split(args.extra)
    if os.access("/dev/kvm", os.W_OK): cmd += ["-enable-kvm", "-cpu", "host"]
    q = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    fps = {}
    try:
        ser = Serial(ser_path, os.path.join(args.out, "serial.log"), q.pid); mon = Monitor(mon_path)
        end = time.time() + args.timeout
        for name in ("d3d9cube", "d3d11cubes"):
            m = ser.wait_re(r"D3DTEST %s done frames=(\d+) fps=([\d.]+) ms=([\d.]+) size=(\d+)x(\d+) best_ms=([\d.]+)" % name, max(60, end - time.time()))
            text = ser.text()
            if not m:
                fails = re.findall(r"D3DTEST %s (FAIL[^\n]*)" % name, text)
                check(False, "%s: ran its frames" % name, fails[0] if fails else "no \"D3DTEST %s done\" line; last lines: %s" % (name, " | ".join(text.strip().split("\n")[-3:])))
                if q.poll() is not None: break
                continue
            frames, f, ms = int(m.group(1)), float(m.group(2)), float(m.group(3))
            fps[name] = (f, float(m.group(6)))
            check(frames > 0 and f > 0, "%s: %d frames at %sx%s, %.2f frames/s (%.0f ms per frame)" % (name, frames, m.group(4), m.group(5), f, ms))
            check(m.group(4) == "640" and m.group(5) == "480", "%s: 640x480 client area" % name)
            check(not re.search(r"D3DTEST %s FAIL" % name, text), "%s: no failure lines" % name)
            if name == "d3d9cube":
                a = re.search(r'D3DTEST d3d9cube adapter "([^"]*)" modes=(\d+) display=(\d+)x(\d+) vs=(\d)\.(\d) ps=(\d)\.(\d)', text)
                check(bool(a) and "Portals" in a.group(1) and int(a.group(2)) >= 1 and a.group(5) == "3" and a.group(7) == "3",
                      "d3d9cube: adapter \"%s\", %s display modes, the display is %sx%s, shader model %s" % ((a.group(1), a.group(2), a.group(3), a.group(4), a.group(7) + "." + a.group(8)) if a else ("?",) * 5))
                d = re.search(r"D3DTEST d3d9cube device backbuffer=(\d+)x(\d+)", text)
                check(bool(d) and d.group(1) == "640" and d.group(2) == "480", "d3d9cube: CreateDevice gave a 640x480 back buffer from the window")
            else:
                d = re.search(r'D3DTEST d3d11cubes device level=0x([0-9a-f]+) adapter "([^"]*)" backbuffer=(\d+)x(\d+)', text)
                check(bool(d) and d.group(1) == "b000" and "Portals" in d.group(2) and d.group(3) == "640" and d.group(4) == "480",
                      "d3d11cubes: D3D11CreateDeviceAndSwapChain: feature level 11_0, adapter \"%s\", 640x480 back buffer" % (d.group(2) if d else "?"))
            pr = ser.wait_re(r"D3DTEST %s present flips=(\d+) copies=(\d+)" % name, 20)
            check(bool(pr) and int(pr.group(1)) >= 20, "%s: Present flipped shared window surfaces (no copy)" % name, "flips so far %s, copies %s" % (pr.group(1), pr.group(2)) if pr else "no present line")
            time.sleep(1.5)                                   # the compositor shows the last frame
            ppm = os.path.join(tmp, name + ".ppm")
            mon.cmd("screendump " + ppm)
            for _ in range(100):
                if os.path.exists(ppm) and os.path.getsize(ppm) > 0: break
                time.sleep(0.1)
            time.sleep(0.3)
            w, h, px = read_ppm(ppm)
            write_png(os.path.join(args.out, name + ".png"), w, h, px)
            # the window's client area: 640x480 at (61, 72) (window at 60,40; 1 px frame, 32 px caption)
            x0, y0, x1, y1 = 61, 72, 701, 552
            hues = set()
            for label, test, need in CLASSES[name]:
                if test is None:
                    check(len(hues) >= need, "%s screenshot: %s" % (name, label), "%d found" % len(hues))
                    continue
                n = 0
                for y in range(y0, min(y1, h)):
                    row = y * w * 3
                    for x in range(x0, min(x1, w), 2):        # every second pixel
                        i = row + x * 3
                        r, g, b = px[i], px[i + 1], px[i + 2]
                        if test(r, g, b):
                            n += 2
                            if label == "coloured cubes" and max(r, g, b) > 110:      # which channels dominate: a coarse hue
                                mx = max(r, g, b)
                                hues.add((r > mx * 0.75, g > mx * 0.75, b > mx * 0.75))
                check(n >= need, "%s screenshot: %s in the window" % (name, label), "%d pixels" % n)
            ex = ser.wait_re(r"D3DTEST %s exit refs=(\d+)" % name, max(30, min(60, end - time.time())))
            pk = re.search(r"D3DTEST %s present (ok|FAILED)" % name, ser.text())
            check(bool(ex) and ex.group(1) == "0" and bool(pk) and pk.group(1) == "ok", "%s: every Present succeeded; the device was destroyed by its last Release" % name, "refs left %s" % (ex.group(1) if ex else "?"))
        m = ser.wait_re(r"ACPI power off", max(30, min(120, end - time.time())))
        check(m is not None, "shutdown after the demos")
        try: q.wait(timeout=30)
        except subprocess.TimeoutExpired: pass
    finally:
        if q.poll() is None: q.kill()
        q.wait()
    if fps:
        print("   frame rates (640x480, %s vCPUs, %s): %s" % (args.smp, "KVM" if os.access("/dev/kvm", os.W_OK) else "TCG emulation", ", ".join("%s %.2f fps (fastest frame %.0f ms)" % (n, v[0], v[1]) for n, v in fps.items())), flush=True)
        cpu = {n: ser.cpu_per_frame(n, 10, 40) for n in fps}
        if any(v > 0 for v in cpu.values()): print("   emulator CPU time per frame (independent of the load on the build host): %s" % ", ".join("%s %.0f ms" % (n, v) for n, v in cpu.items() if v > 0), flush=True)
    print("== d3d in QEMU: %d of %d checks passed" % (sum(results), len(results)), flush=True)
    sys.exit(0 if all(results) and results else 1)

main()
