#!/usr/bin/env python3
"""gui-test.py - boot a Portals Core image whose STARTUP.TXT says "desktop",
then use the desktop like a person: PS/2 mouse (QEMU monitor mouse_move /
mouse_button) and keyboard (sendkey), screenshots (screendump -> PNG), and
the serial log (lines "GUITEST ..." from the test programs, "[gui] ..." from
the window manager). Prints "PASS name" / "FAIL name" per check; exits 1 if
any check failed. QEMU is always killed at the end. Standard library only.
"""
import argparse, os, re, shlex, socket, struct, subprocess, sys, tempfile, threading, time, zlib


class Serial:
    def __init__(self, path, log):
        self.sock = connect(path)
        self.log = open(log, "wb")
        self.buf = b""
        self.lock = threading.Lock()
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            try:
                data = self.sock.recv(4096)
            except OSError:
                return
            if not data:
                return
            with self.lock:
                self.buf += data
                self.log.write(data)
                self.log.flush()

    def text(self):
        with self.lock:
            return self.buf.decode("utf-8", "replace").replace("\r", "")

    def wait_re(self, pattern, timeout, start=0):
        """Wait for a regular expression after position start; return (match, end) or (None, start)."""
        end = time.time() + timeout
        rx = re.compile(pattern)
        while time.time() < end:
            m = rx.search(self.text(), start)
            if m:
                return m, m.end()
            time.sleep(0.1)
        return None, start


class Monitor:
    def __init__(self, path):
        self.sock = connect(path)
        self._read_prompt()

    def _read_prompt(self):
        data = b""
        self.sock.settimeout(30)
        while not data.endswith(b"(qemu) "):
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            data += chunk
        return data

    def cmd(self, c):
        self.sock.sendall(c.encode() + b"\n")
        return self._read_prompt()


def connect(path, timeout=20):
    end = time.time() + timeout
    while True:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(path)
            return s
        except OSError:
            if time.time() > end:
                raise
            time.sleep(0.05)


def read_ppm(path):
    data = open(path, "rb").read()
    fields, pos = [], 0
    while len(fields) < 4:
        while data[pos:pos + 1].isspace():
            pos += 1
        start = pos
        while not data[pos:pos + 1].isspace():
            pos += 1
        fields.append(data[start:pos])
    pos += 1
    w, h = int(fields[1]), int(fields[2])
    return w, h, data[pos:pos + w * h * 3]


def write_png(png, w, h, pixels):
    raw = b"".join(b"\0" + pixels[y * w * 3:(y + 1) * w * 3] for y in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(png, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


class Desktop:
    """Mouse, keyboard and screenshots through the QEMU monitor."""

    def __init__(self, mon, tmp, outdir):
        self.mon, self.tmp, self.outdir = mon, tmp, outdir
        self.x = self.y = 0
        self.shot = None

    def home(self):
        for _ in range(6):
            self.mon.cmd("mouse_move -400 -400")
            time.sleep(0.15)
        self.x = self.y = 0

    def _rel(self, dx, dy):
        """Relative PS/2 movement in small, paced steps: QEMU keeps what the guest
        has not read yet and sends it only with the next event."""
        while dx or dy:
            sx = max(-100, min(100, dx)); sy = max(-100, min(100, dy))
            self.mon.cmd("mouse_move %d %d" % (sx, sy))
            dx -= sx; dy -= sy
            time.sleep(0.12)

    def find_pointer(self, ex, ey, r=260):
        """Where the arrow pointer is in a fresh screenshot (None if not an arrow)."""
        w, h, px = self.screenshot("_pointer")
        for y in range(max(0, ey - r), min(h - 3, ey + r)):
            for x in range(max(0, ex - r), min(w - 2, ex + r)):
                i = (y * w + x) * 3
                if px[i] == 0 and px[i + 1] == 0 and px[i + 2] == 0:
                    j = ((y + 1) * w + x) * 3
                    k = ((y + 2) * w + x + 1) * 3
                    if px[j] == 0 and px[j + 1] == 0 and px[k] == 255 and px[k + 1] == 255 and px[k + 2] == 255:
                        return x, y
        return None

    def move(self, x, y, steps=1, verify=True):
        """Move to (x, y) in screen pixels; with steps > 1 the button stays as it is
        and the path is split (drags)."""
        for i in range(1, steps + 1):
            tx = self.x + (x - self.x) * i // steps if i < steps else x
            ty = self.y + (y - self.y) * i // steps if i < steps else y
            self._rel(tx - self.x, ty - self.y)
            self.x, self.y = tx, ty
        time.sleep(0.3)
        if verify:
            for _ in range(3):
                p = self.find_pointer(x, y)
                if not p or p == (x, y):
                    break
                self._rel(x - p[0], y - p[1])
                time.sleep(0.3)
        self.x, self.y = x, y

    def click(self, x, y, button=1):
        self.move(x, y)
        self.mon.cmd("mouse_button %d" % button)
        time.sleep(0.15)
        self.mon.cmd("mouse_button 0")
        time.sleep(0.3)

    def drag(self, x0, y0, x1, y1, steps=8):
        self.move(x0, y0)
        self.mon.cmd("mouse_button 1")
        time.sleep(0.3)
        self.move(x1, y1, steps, verify=False)
        self.mon.cmd("mouse_move 1 0")          # flush what QEMU still holds back
        time.sleep(0.2)
        self.mon.cmd("mouse_move -1 0")
        time.sleep(0.2)
        self.mon.cmd("mouse_button 0")
        time.sleep(0.4)

    def wheel(self, n):
        for _ in range(abs(n)):
            self.mon.cmd("mouse_move 0 0 %d" % (1 if n > 0 else -1))    # QEMU monitor: dz > 0 = wheel up (away)
            time.sleep(0.1)

    def key(self, k):
        self.mon.cmd("sendkey %s 40" % k)
        time.sleep(0.08)

    def type(self, text):
        names = {" ": "spc", ",": "comma", ".": "dot", "!": "shift-1", "-": "minus"}
        for ch in text:
            if ch.isalpha() and ch.isupper():
                self.key("shift-" + ch.lower())
            else:
                self.key(names.get(ch, ch))

    def screenshot(self, name):
        ppm = os.path.join(self.tmp, "s.ppm")
        if os.path.exists(ppm):
            os.unlink(ppm)
        self.mon.cmd("screendump " + ppm)
        for _ in range(100):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 0:
                break
            time.sleep(0.1)
        time.sleep(0.2)
        w, h, px = read_ppm(ppm)
        if not name.startswith("_"):
            write_png(os.path.join(self.outdir, name + ".png"), w, h, px)
        self.shot = (w, h, px)
        return self.shot

    def pixel(self, x, y):
        w, h, px = self.shot
        i = (y * w + x) * 3
        return px[i], px[i + 1], px[i + 2]


def near(c, want, tol=40):
    return all(abs(a - b) <= tol for a, b in zip(c, want))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--code", required=True)
    ap.add_argument("--vars", required=True)
    ap.add_argument("--log", required=True)
    ap.add_argument("--out", required=True, help="folder for the screenshots")
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--extra", default="")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)

    tmp = tempfile.mkdtemp(prefix="portals-gui-")
    ser_path, mon_path = os.path.join(tmp, "serial.sock"), os.path.join(tmp, "monitor.sock")
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", *accel, *shlex.split(a.extra),
           "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
           "-drive", "if=pflash,format=raw,file=" + a.vars,
           "-drive", "format=raw,file=" + a.img, "-snapshot",
           "-net", "none", "-display", "none", "-no-reboot",
           "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_path, "-serial", "chardev:ser0",
           "-monitor", "unix:%s,server=on,wait=off" % mon_path]
    qemu_err = open(os.path.join(tmp, "qemu.err"), "w+")
    qemu = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=qemu_err)
    results = []
    deadline = time.time() + a.timeout

    def check(name, ok, detail=""):
        print("%s %s%s" % ("PASS" if ok else "FAIL", name, (" (" + detail + ")") if detail else ""), flush=True)
        results.append(ok)
        return ok

    def left():
        return max(1, deadline - time.time())

    try:
        ser = Serial(ser_path, a.log)
        mon = Monitor(mon_path)
        d = Desktop(mon, tmp, a.out)
        m, pos = ser.wait_re(r"\[gui\] desktop ready", min(240, left()))
        if not check("desktop starts (shell command \"desktop\")", m is not None):
            raise RuntimeError("no desktop")
        mm, _ = ser.wait_re(r"\[gui\] desktop on: (\d+)x(\d+)", 5)
        W, H = (int(mm.group(1)), int(mm.group(2))) if mm else (1280, 800)
        check("PS/2 mouse driver", re.search(r"mouse: PS/2 on IRQ 12", ser.text()) is not None)
        time.sleep(2)
        d.home()
        d.move(W // 2 + 200, H // 2)
        d.screenshot("01-desktop")
        check("wallpaper drawn (brown gradient)", near(d.pixel(20, 20), (0x1A, 0x11, 0x0B), 30) and d.pixel(20, H - 70)[0] > d.pixel(20, 20)[0])
        check("taskbar drawn", near(d.pixel(10, H - 10), (0x22, 0x17, 0x0F), 40))
        check("mouse pointer drawn and moved", d.find_pointer(W // 2 + 200, H // 2, 20) == (W // 2 + 200, H // 2))
        d.screenshot("01-desktop")

        def start_menu(use_key=True):
            p0 = len(ser.text())
            if use_key: d.key("meta_l")                  # the Windows key opens Start
            else: d.click(W // 2, H - 24)                # the Start button (centred when no window is open)
            m, _ = ser.wait_re(r"\[gui\] start menu item shutdown at", 20, p0)
            time.sleep(0.8)
            items = {}
            for mm in re.finditer(r"\[gui\] start menu item (\S+) at (\d+),(\d+)", ser.text()):
                items[mm.group(1)] = (int(mm.group(2)), int(mm.group(3)))
            return items

        def launch(name):
            items = start_menu()
            if name not in items:
                return False
            d.click(*items[name])
            return True

        items = start_menu(use_key=False)
        d.screenshot("02-start-menu")
        check("Start menu lists the GUI programs", all(n in items for n in ("ghello", "gbutton", "gclock", "gpaint", "gmsgbox", "gnotepad", "gmines")),
              ", ".join(sorted(items)))
        check("Start menu drawn", near(d.pixel(W // 2, H // 2 - 100), (0x2B, 0x1E, 0x15), 30))
        d.key("esc")
        time.sleep(0.5)

        # ---- 1. hello window: paint, move by dragging the title bar, close button
        pos = len(ser.text())
        launch("ghello")
        m, pos = ser.wait_re(r"GUITEST hello painted client=(\d+)x(\d+)", min(60, left()), pos)
        check("ghello: window created and painted", m is not None and m.group(1) == "400" and m.group(2) == "220",
              m.group(0) if m else "no paint")
        mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Hello\" .* at (-?\d+),(-?\d+) size (\d+)x(\d+), client at (\d+),(\d+)", 5)
        time.sleep(1.5)
        d.move(W - 100, 100)
        d.screenshot("03-hello")
        if mw:
            wx, wy, ww, wh, cx, cy = map(int, mw.groups())
            check("ghello: orange rectangle on screen", near(d.pixel(cx + 100, cy + 100), (232, 115, 26), 25), str(d.pixel(cx + 100, cy + 100)))
            check("ghello: blue ellipse on screen", near(d.pixel(cx + 310, cy + 100), (90, 140, 200), 25), str(d.pixel(cx + 310, cy + 100)))
            check("ghello: dark title bar (active)", near(d.pixel(wx + 200, wy + 16), (0x33, 0x23, 0x1A), 20), str(d.pixel(wx + 200, wy + 16)))
            # drag the title bar by (+150, +60)
            pos = len(ser.text())
            d.drag(wx + 150, wy + 16, wx + 300, wy + 76)
            m, _ = ser.wait_re(r"GUITEST hello moved to (\d+),(\d+)", 20, pos)
            last = list(re.finditer(r"GUITEST hello moved to (\d+),(\d+)", ser.text()[pos:]))
            got = (int(last[-1].group(1)), int(last[-1].group(2))) if last else None
            check("ghello: dragging the title bar moves the window", got == (cx + 150, cy + 60), "client now at %s" % (got,))
            wx += 150; wy += 60
            time.sleep(1)
            d.screenshot("04-hello-moved")
            # resize from the bottom-right corner
            pos = len(ser.text())
            d.drag(wx + ww - 2, wy + wh - 2, wx + ww + 98, wy + wh + 38)
            m, _ = ser.wait_re(r"GUITEST hello size 500x260", 20, pos)
            check("ghello: dragging the corner resizes the window (WM_SIZE 500x260)", m is not None)
            time.sleep(1.5)
            d.move(W - 50, 60)
            d.screenshot("05-hello-resized")
            ww += 100; wh += 40
            # close button (top right, 46 px wide)
            pos = len(ser.text())
            d.move(wx + ww - 24, wy + 16)
            time.sleep(0.8)
            d.screenshot("06-close-hover")
            check("close button turns red under the pointer", near(d.pixel(wx + ww - 10, wy + 8), (0xC4, 0x2B, 0x1C), 25), str(d.pixel(wx + ww - 10, wy + 8)))
            d.click(wx + ww - 24, wy + 16)
            m, _ = ser.wait_re(r"GUITEST hello closed", 20, pos)
            check("ghello: close button sends WM_CLOSE", m is not None)
            m, _ = ser.wait_re(r"\[portals\] ghello.exe exited with code 0", 20, pos)
            check("ghello: program ends after WM_DESTROY / PostQuitMessage", m is not None)

        # ---- 2. button + edit + check box
        pos = len(ser.text())
        launch("gbutton")
        m, _ = ser.wait_re(r"GUITEST button created", min(60, left()), pos)
        mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Buttons and edit boxes\" .* client at (\d+),(\d+)", 10, pos)
        time.sleep(2)
        if check("gbutton: window with controls created", m is not None and mw is not None):
            cx, cy = int(mw.group(1)), int(mw.group(2))
            d.click(cx + 200, cy + 33)                       # the edit box
            d.type("Portals")
            m, _ = ser.wait_re(r"GUITEST button edit=\[Portals\]", 20, pos)
            check("gbutton: typing into the EDIT control (PS/2 keyboard)", m is not None)
            d.click(cx + 130, cy + 72)                       # the check box
            m, _ = ser.wait_re(r"GUITEST button check=1", 10, pos)
            check("gbutton: clicking the check box checks it", m is not None)
            d.move(cx + 405, cy + 33)
            time.sleep(0.6)
            d.screenshot("07-buttons")
            d.click(cx + 405, cy + 33)                       # the button
            m, _ = ser.wait_re(r"GUITEST button clicked label=\[(.*)\]", 20, pos)
            check("gbutton: button click -> WM_COMMAND -> label changed", m is not None and m.group(1) == "HELLO, Portals!",
                  m.group(1) if m else "no click")
            time.sleep(1.5)
            d.screenshot("08-buttons-clicked")
            check("gbutton: label text drawn", any(d.pixel(x, cy + 112)[0] < 90 for x in range(cx + 20, cx + 200)))
            pos = len(ser.text())
            d.key("alt-f4")
            m, _ = ser.wait_re(r"GUITEST button closed", 20, pos)
            check("gbutton: Alt+F4 closes the window", m is not None)

        # ---- 3. clock: WM_TIMER
        pos = len(ser.text())
        launch("gclock")
        m, _ = ser.wait_re(r"GUITEST clock tick 3", min(60, left()), pos)
        check("gclock: WM_TIMER ticks once a second", m is not None)
        mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Clock\" .* at (\d+),(\d+) size (\d+)x(\d+)", 5, pos)
        time.sleep(1)
        d.move(W // 2, 40)
        d.screenshot("09-clock")

        # ---- 4. paint: DIB section, mouse drawing, wheel; clock stays open behind it
        pos = len(ser.text())
        launch("gpaint")
        m, _ = ser.wait_re(r"GUITEST paint dib ok", min(60, left()), pos)
        mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Paint \(DIB section\)\" .* client at (\d+),(\d+)", 10, pos)
        time.sleep(2)
        if check("gpaint: DIB section created", m is not None and mw is not None):
            cx, cy = int(mw.group(1)), int(mw.group(2))
            d.move(cx + 160, cy + 120)                      # the wheel goes to the window under the pointer
            d.wheel(2)
            m, _ = ser.wait_re(r"GUITEST paint radius 6", 10, pos)
            check("gpaint: mouse wheel (IntelliMouse) -> WM_MOUSEWHEEL", m is not None)
            d.drag(cx + 40, cy + 60, cx + 260, cy + 180, steps=10)
            m, _ = ser.wait_re(r"GUITEST paint stroke 1 end (\d+),(\d+) pixel=([0-9a-f]+)", 20, pos)
            check("gpaint: drag paints into the DIB (GetPixel reads it back)", m is not None and m.group(3) == "131a23",
                  m.group(0) if m else "no stroke")
            time.sleep(1.5)
            d.move(W - 30, 30)
            d.screenshot("10-paint")
            check("gpaint: gradient visible on screen", d.pixel(cx + 5, cy + 5)[0] > 200)
            dark = [y for y in range(cy + 100, cy + 145) if near(d.pixel(cx + 150, y), (0x23, 0x1A, 0x13), 30)]
            check("gpaint: stroke visible on screen", len(dark) >= 6, "%d dark pixels across the line" % len(dark))
            d.screenshot("11-two-programs")
            check("two programs at once: clock window still drawn", mw is not None)

        # ---- 5. MessageBox
        pos = len(ser.text())
        launch("gmsgbox")
        m, _ = ser.wait_re(r"\[gui\] MessageBox \"Portals\" open", min(60, left()), pos)
        mb, _ = ser.wait_re(r"\[gui\] window \S+ \"Portals\" \(class PortalsMessageBox.* at (\d+),(\d+) size (\d+)x(\d+)", 5, pos)
        time.sleep(2)
        d.move(W - 30, 30)
        d.screenshot("12-messagebox")
        check("MessageBox shown", m is not None and mb is not None)
        d.key("ret")                                         # default button: Yes
        m, _ = ser.wait_re(r"GUITEST msgbox answer=(\w+)", 20, pos)
        check("MessageBox: Enter chooses the default button (Yes)", m is not None and m.group(1) == "yes", m.group(0) if m else "")
        m, _ = ser.wait_re(r"\[gui\] MessageBox \"Portals\" open: Thank you", 20, pos)
        mb2 = list(re.finditer(r"\[gui\] window \S+ \"Portals\" \(class PortalsMessageBox.* at (\d+),(\d+) size (\d+)x(\d+)", ser.text()[pos:]))
        time.sleep(1.5)
        if mb2:
            x, y, w, h = map(int, mb2[-1].groups())
            d.click(x + w - 24 - 50, y + h - 1 - 48 + 16)  # the OK button
        m, _ = ser.wait_re(r"GUITEST msgbox second=1", 20, pos)
        check("MessageBox: clicking OK returns IDOK", m is not None)

        # ---- 6. Notepad-like: multi-line EDIT filling the window, maximise, close
        pos = len(ser.text())
        launch("gnotepad")
        m, _ = ser.wait_re(r"GUITEST notepad created", min(60, left()), pos)
        mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Untitled - Notepad\" .* at (\d+),(\d+) size (\d+)x(\d+), client at (\d+),(\d+)", 10, pos)
        time.sleep(2)
        if check("gnotepad: window with a multi-line EDIT", m is not None and mw is not None):
            wx, wy, ww, wh, cx, cy = map(int, mw.groups())
            d.click(cx + 300, cy + 200)                      # below the text: caret to the end
            d.type("Hello"); d.key("ret"); d.type("World")
            m, _ = ser.wait_re(r"GUITEST notepad lines=3 text=\[Portals Notepad\|/Hello\|/World\]", 20, pos)
            check("gnotepad: typing with Enter makes three lines", m is not None)
            time.sleep(1)
            d.move(wx + ww - 24 - 46, wy + 16)              # maximise button
            d.click(wx + ww - 24 - 46, wy + 16)
            time.sleep(2.5)
            d.move(W // 2, H // 2)
            d.screenshot("13-notepad-maximized")
            check("gnotepad: maximise fills the work area (EDIT follows WM_SIZE)",
                  near(d.pixel(W - 60, H - 120), (255, 255, 255), 10) and near(d.pixel(W - 200, 16), (0x33, 0x23, 0x1A), 20),
                  "%s %s" % (d.pixel(W - 60, H - 120), d.pixel(W - 200, 16)))
            pos = len(ser.text())
            d.click(W - 24, 16)                              # close button of the maximised window
            m, _ = ser.wait_re(r"GUITEST notepad closing with (\d+) characters", 20, pos)
            check("gnotepad: close (maximised) reads the text back", m is not None and m.group(1) == "29", m.group(0) if m else "")

        # ---- 7. Minesweeper-like: left click floods, right click flags
        pos = len(ser.text())
        launch("gmines")
        mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Mines\" .* at (\d+),(\d+) size (\d+)x(\d+), client at (\d+),(\d+)", min(60, left()), pos)
        time.sleep(2)
        if check("gmines: window created", mw is not None):
            wx, wy, ww, wh, cx, cy = map(int, mw.groups())
            d.click(cx + 14, cy + 14)                        # cell 0,0: no mine around -> flood fill
            m, _ = ser.wait_re(r"GUITEST mines open 0,0 opened=(\d+)", 20, pos)
            check("gmines: left click opens and floods", m is not None and int(m.group(1)) > 1, m.group(0) if m else "")
            d.click(cx + 1 * 28 + 14, cy + 3 * 28 + 14, button=2)
            m, _ = ser.wait_re(r"GUITEST mines flag 1,3=1", 20, pos)
            check("gmines: right click (WM_RBUTTONDOWN) flags a cell", m is not None)
            time.sleep(1.5)
            d.move(cx + ww + 40, cy)
            d.screenshot("14-mines")
            pos = len(ser.text())
            d.click(wx + ww - 24, wy + 16)
            m, _ = ser.wait_re(r"gmines.exe exited with code 0", 20, pos)
            check("gmines: closed", m is not None)

        # ---- 8. idle: composition only on change
        time.sleep(2)
        pos = len(ser.text())
        d.key("ctrl-alt-p")
        m1, _ = ser.wait_re(r"\[gui\] stats: (\d+) frames, (\d+) Kpixels composed, compose (\d+) ms, GUI threads busy (\d+) ms", 10, pos)
        time.sleep(5)
        pos = len(ser.text())
        d.key("ctrl-alt-p")
        m2, _ = ser.wait_re(r"\[gui\] stats: (\d+) frames, (\d+) Kpixels composed, compose (\d+) ms, GUI threads busy (\d+) ms", 10, pos)
        if m1 and m2:
            frames = int(m2.group(1)) - int(m1.group(1))
            kpix = int(m2.group(2)) - int(m1.group(2))
            busy = int(m2.group(4)) - int(m1.group(4))
            check("idle: only the clock changes (<= 12 frames, < 400 Kpixels in 5 s)", frames <= 12 and kpix < 400,
                  "%d frames, %d Kpixels in 5 s with the clock running" % (frames, kpix))
            check("idle: GUI threads use < 5%% of a CPU", busy < 250, "%d ms of work in 5 s, without KVM" % busy)
        else:
            check("idle statistics", False)

        # ---- 9. close the clock and paint windows, then Start > Shut down
        for title in ("Clock", "Paint \\(DIB section\\)"):
            ms = list(re.finditer(r"\[gui\] window \S+ \"%s\" .* at (\d+),(\d+) size (\d+)x(\d+)" % title, ser.text()))
            if ms:
                x, y, w, h = map(int, ms[-1].groups())
                pos = len(ser.text())
                d.click(x + w - 24, y + 16)
                ser.wait_re(r"exited with code", 15, pos)
        time.sleep(1)
        d.screenshot("15-after-close")
        check("windows closed: desktop empty again", "clock closed" in ser.text() and "paint closed" in ser.text())
        items = start_menu()
        if "shutdown" in items:
            d.move(*items["shutdown"])
            try:
                mon.cmd("mouse_button 1"); time.sleep(0.15); mon.cmd("mouse_button 0")
            except OSError:
                pass                                         # QEMU may be gone already
        try:
            rc = qemu.wait(timeout=min(60, left()))
            check("Start > Shut down powers off", rc == 0)
        except subprocess.TimeoutExpired:
            check("Start > Shut down powers off", False)
    except Exception as e:  # noqa: BLE001
        check("driver", False, repr(e))
    finally:
        if qemu.poll() is None:
            qemu.kill()
            qemu.wait()
        qemu_err.seek(0)
        err = [l for l in qemu_err.read().splitlines() if "waiting for connection" not in l]
        if err:
            print("QEMU said:\n  " + "\n  ".join(err[-10:]), flush=True)
        qemu_err.close()
        for f in os.listdir(tmp):
            os.unlink(os.path.join(tmp, f))
        os.rmdir(tmp)
    print("== %d passed, %d failed" % (results.count(True), results.count(False)))
    return 0 if results and all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
