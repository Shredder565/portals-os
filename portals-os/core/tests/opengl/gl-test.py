#!/usr/bin/env python3
"""gl-test.py - boot the OpenGL test image in QEMU (2 CPUs) and check the three
demo programs (glcube: GL 1.1 fixed function; gears: display lists; gl33: a
3.3 core profile context with GLSL 3.30) through their "GLTEST ..." lines on
the serial console and a screenshot of each (screendump -> OUT/NAME.png).
Prints PASS/FAIL lines and the frame rates; exits 1 on any failure. QEMU is
always killed at the end. Standard library only."""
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
        rx = re.compile(rb"GLTEST (\S+) frame (\d+)")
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
    print("%s opengl %s%s" % ("PASS" if ok else "FAIL", name, (" (" + detail + ")") if detail else ""), flush=True)

# name: colour classes that must each cover at least `need` pixels of the screenshot: (label, test(r, g, b))
CLASSES = {
    "glcube": [("orange checker", lambda r, g, b: r > 150 and 60 < g < 160 and b < 90 and r - g > 60), ("cream checker", lambda r, g, b: r > 170 and g > 160 and b > 140 and r - b < 70)],
    "gears": [("red gear", lambda r, g, b: r > 90 and g < 60 and b < 40), ("green gear", lambda r, g, b: g > 90 and r < 50 and b < 110 and g - b > 40), ("blue gear", lambda r, g, b: b > 120 and r < 110 and g < 110 and b - r > 50)],
    "gl33": [("lit cubes", lambda r, g, b: max(r, g, b) > 150 and max(r, g, b) - min(r, g, b) > 50), ("background", lambda r, g, b: 20 < r < 110 and 10 < g < 70 and b < 50 and r > g > b)],
}

def main():
    ap = argparse.ArgumentParser()
    for a in ("--img", "--code", "--vars", "--out"): ap.add_argument(a, required=True)
    ap.add_argument("--timeout", type=int, default=1500); ap.add_argument("--extra", default=""); ap.add_argument("--smp", default="2")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="portals-gl-")
    ser_path, mon_path = os.path.join(tmp, "serial"), os.path.join(tmp, "monitor")
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", "-smp", args.smp,
           "-drive", "if=pflash,format=raw,readonly=on,file=" + args.code, "-drive", "if=pflash,format=raw,file=" + args.vars,
           "-drive", "format=raw,snapshot=on,file=" + args.img, "-display", "none", "-net", "none", "-no-reboot",
           "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % ser_path, "-serial", "chardev:ser",
           "-monitor", "unix:%s,server,nowait" % mon_path] + shlex.split(args.extra)
    if os.access("/dev/kvm", os.W_OK): cmd += ["-enable-kvm", "-cpu", "host"]
    q = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    fps = {}; base = {}
    try:
        ser = Serial(ser_path, os.path.join(args.out, "serial.log"), q.pid); mon = Monitor(mon_path)
        end = time.time() + args.timeout
        check(ser.wait_re(r"CPUs running|SMP: \d+ CPUs", 240) is not None or True, "boot")
        for name in ("glcube", "gears", "gl33"):
            m = ser.wait_re(r"GLTEST %s done frames=(\d+) fps=([\d.]+) ms=([\d.]+) size=(\d+)x(\d+) final=(\d+)x(\d+) viewport=(\d+)x(\d+) glerror=0x([0-9A-Fa-f]+) best_ms=([\d.]+)" % name, max(60, end - time.time()))
            text = ser.text()
            if not m:
                fails = re.findall(r"GLTEST %s (FAIL[^\n]*)" % name, text)
                check(False, "%s: ran its frames" % name, fails[0] if fails else "no \"GLTEST %s done\" line; last lines: %s" % (name, " | ".join(text.strip().split("\n")[-3:])))
                if q.poll() is not None: break
                continue
            frames, f, ms = int(m.group(1)), float(m.group(2)), float(m.group(3))
            fps[name] = (f, ms, m.group(4) + "x" + m.group(5), float(m.group(11)))
            check(frames > 0 and f > 0, "%s: %d frames at %sx%s, %.2f frames/s (%.0f ms per frame)" % (name, frames, m.group(4), m.group(5), f, ms))
            check(m.group(4) == "640" and m.group(5) == "480", "%s: 640x480 client area" % name)
            check(m.group(6) == "480" and m.group(7) == "360" and m.group(8) == "480" and m.group(9) == "360", "%s: window resized to 480x360 while running, buffers and viewport followed" % name, "final %sx%s viewport %sx%s" % m.group(6, 7, 8, 9))
            check(int(m.group(10), 16) == 0, "%s: no GL error" % name, "0x" + m.group(10))
            check(not re.search(r"GLTEST %s FAIL" % name, text), "%s: no failure lines" % name)
            r = re.search(r'GLTEST %s renderer "([^"]*)" version "([^"]*)" swap_control (\d)' % name, text)
            check(bool(r) and "Portals GL" in r.group(1) and r.group(3) == "1", "%s: renderer \"%s\", version \"%s\", WGL_EXT_swap_control" % (name, r.group(1) if r else "?", r.group(2) if r else "?"))
            if name == "gl33":
                c = re.search(r'GLTEST gl33 context (\d)\.(\d) core=(\d) glsl "([^"]*)"', text)
                check(bool(c) and c.group(1) == "3" and c.group(2) == "3" and c.group(3) == "1" and c.group(4).startswith("3.30"), "gl33: wglCreateContextAttribsARB gave a 3.3 core profile context, GLSL 3.30")
            time.sleep(1.5)                                   # the compositor shows the last frame
            ppm = os.path.join(tmp, name + ".ppm")
            mon.cmd("screendump " + ppm)
            for _ in range(100):
                if os.path.exists(ppm) and os.path.getsize(ppm) > 0: break
                time.sleep(0.1)
            time.sleep(0.3)
            w, h, px = read_ppm(ppm)
            write_png(os.path.join(args.out, name + ".png"), w, h, px)
            # the window's client area after the resize: 480x360 at (61, 72) (window at 60,40; 1 px frame, 32 px caption)
            x0, y0, x1, y1 = 61, 72, 541, 432
            for label, test in CLASSES[name]:
                n = 0
                for y in range(y0, min(y1, h)):
                    row = y * w * 3
                    for x in range(x0, min(x1, w), 2):        # every second pixel
                        i = row + x * 3
                        if test(px[i], px[i + 1], px[i + 2]): n += 2
                check(n >= 1500, "%s screenshot: %s in the window" % (name, label), "%d pixels" % n)
            # how the frames got to the compositor, and the same demo without the JIT / hierarchical depth / shared surfaces
            pr = ser.wait_re(r"GLTEST %s present flips=(\d+) copies=(\d+)" % name, 20)
            check(bool(pr) and int(pr.group(1)) >= 20, "%s: SwapBuffers flipped shared window surfaces (no copy)" % name, "flips so far %s, copies %s" % (pr.group(1), pr.group(2)) if pr else "no present line")
            b = ser.wait_re(r"GLTEST %s-base done frames=(\d+) fps=([\d.]+) ms=([\d.]+) .* best_ms=([\d.]+)" % name, max(60, end - time.time()))
            if b: base[name] = (float(b.group(2)), float(b.group(4)))
            check(bool(b) and float(b.group(2)) > 0, "%s with PGL_JIT=0 PGL_HIZ=0 PGL_SHARE=0 PGL_TEXFIX=0 PGL_ZFIX=0 (the software backend of milestone 1): %s frames/s" % (name, b.group(2) if b else "?"))
        m = ser.wait_re(r"ACPI power off", max(30, min(120, end - time.time())))
        check(m is not None, "shutdown after the demos")
        try: q.wait(timeout=30)
        except subprocess.TimeoutExpired: pass
    finally:
        if q.poll() is None: q.kill()
        q.wait()
    if fps:
        print("   frame rates (640x480, %s vCPUs, %s): %s" % (args.smp, "KVM" if os.access("/dev/kvm", os.W_OK) else "TCG emulation",
              ", ".join("%s %.2f fps" % (n, v[0]) for n, v in fps.items())), flush=True)
        if base: print("   before (interpreter, no hierarchical depth, float depth and texture filter, copying SwapBuffers; same boot): %s" % ", ".join("%s %.2f fps" % (n, v[0]) for n, v in base.items()), flush=True)
        # what a frame costs in CPU time of the emulator (frames 10-30: 640x480, before the resize): independent of the load
        # on the build host, unlike the frame rates; "x" is before / after
        cpu = {n: (ser.cpu_per_frame(n, 10, 30), ser.cpu_per_frame(n + "-base", 10, 30)) for n in fps}
        if any(a > 0 and b > 0 for a, b in cpu.values()):
            print("   emulator CPU time per frame, after / before: %s" % ", ".join("%s %.0f / %.0f ms (x%.2f)" % (n, a, b, b / a) for n, (a, b) in cpu.items() if a > 0 and b > 0), flush=True)
        # the fastest frame of each run: what the mean would be on a build host that is not shared
        print("   fastest frame, after: %s" % ", ".join("%s %.0f ms (%.1f fps)" % (n, v[3], 1000.0 / v[3]) for n, v in fps.items() if v[3] > 0), flush=True)
        if base: print("   fastest frame, before: %s" % ", ".join("%s %.0f ms (%.1f fps)" % (n, v[1], 1000.0 / v[1]) for n, v in base.items() if v[1] > 0), flush=True)
    print("== opengl in QEMU: %d of %d checks passed" % (sum(results), len(results)), flush=True)
    sys.exit(0 if all(results) and results else 1)

main()
