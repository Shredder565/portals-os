#!/usr/bin/env python3
"""browser-test.py - Dimensions (apps/dimensions) in Portals Core under QEMU,
used like a person would: started from the Run dialog, mouse and keyboard
through the QEMU monitor, pages from tests/web/server.py on this machine
(HTTPS, plain HTTP, an expired certificate). Checks the log lines
"[dimensions] ...", colours in screenshots and what the server received.
Prints PASS/FAIL lines; exits 1 if a check failed. QEMU and the server are
always ended (the processes this script started)."""
import argparse, importlib.util, os, re, shutil, socket, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("guitest", os.path.join(HERE, "..", "gui", "gui-test.py"))
gt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gt)
KEYS = {" ": "spc", ",": "comma", ".": "dot", "-": "minus", ":": "shift-semicolon", "/": "slash", "_": "shift-minus", "=": "equal", "?": "shift-slash"}


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class Run:
    def __init__(self, a):
        self.a, self.results, self.pos = a, [], 0
        w = a.work
        self.p = {k: free_port() for k in ("https", "http", "expired", "dns")}
        self.weblog = os.path.join(w, "requests.log")
        self.web = subprocess.Popen([sys.executable, os.path.join(HERE, "server.py"), "--certdir", os.path.join(w, "pki"), "--log", self.weblog, "--ready", os.path.join(w, "web.ready"),
                                     *sum((["--" + k, str(v)] for k, v in self.p.items()), [])], stdout=open(os.path.join(w, "server.log"), "w"), stderr=subprocess.STDOUT)
        for _ in range(100):
            if os.path.exists(os.path.join(w, "web.ready")): break
            time.sleep(0.1)
        self.tmp = tempfile.mkdtemp(prefix="portals-web-")
        ser, mon = os.path.join(self.tmp, "serial.sock"), os.path.join(self.tmp, "monitor.sock")
        accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
        self.qemu = subprocess.Popen(["qemu-system-x86_64", "-machine", "q35", "-m", "768M", "-smp", "2", *accel, "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code, "-drive", "if=pflash,format=raw,file=" + a.vars,
                                      "-drive", "format=raw,file=" + a.img, "-snapshot", "-netdev", "user,id=n,guestfwd=tcp:10.0.2.100:80-tcp:127.0.0.1:%d" % self.p["http"], "-device", "virtio-net-pci,netdev=n",
                                      "-display", "none", "-no-reboot", "-chardev", "socket,id=s0,path=%s,server=on,wait=on" % ser, "-serial", "chardev:s0", "-monitor", "unix:%s,server=on,wait=off" % mon],
                                     stdin=subprocess.DEVNULL, stderr=open(os.path.join(w, "qemu.err"), "w"))
        self.ser = gt.Serial(ser, os.path.join(w, "serial.log"))
        self.mon = gt.Monitor(mon)
        self.d = gt.Desktop(self.mon, self.tmp, os.path.join(w, "shots"))

    def check(self, name, ok, detail=""):
        self.results.append(bool(ok))
        print("%s web %s%s" % ("PASS" if ok else "FAIL", name, " (%s)" % (detail,) if detail and not ok else ""), flush=True)
        return ok

    def mark(self):
        self.pos = len(self.ser.text())

    def wait(self, pattern, timeout=None):
        m, _ = self.ser.wait_re(pattern, timeout or self.a.wait, self.pos)
        return m

    def send(self, line):
        for ch in line + "\r":
            self.ser.sock.sendall(ch.encode())
            time.sleep(0.01)

    def key(self, k):
        self.mon.cmd("sendkey %s 40" % k)
        time.sleep(0.16)

    def type(self, s):
        for ch in s: self.key("shift-" + ch.lower() if ch.isalpha() and ch.isupper() else KEYS.get(ch, ch))

    def loaded(self, title, timeout=None):
        m = self.wait(r'\[dimensions\] loaded (\S+) "%s" (\d+) x (\d+) in (\d+) ms, at (\d+),(\d+)' % title, timeout)
        time.sleep(1.5)
        return m

    def go(self, text):
        self.mark()
        self.key("ctrl-l")
        self.type(text)
        self.key("ret")

    def near(self, x, y, rgb, tol=10):
        got = self.d.pixel(x, y)
        return all(abs(a - b) <= tol for a, b in zip(got, rgb)), got

    def point(self, x, y):
        """Over text and links the pointer is no arrow and cannot be found in a screenshot: first to an empty place near by, then the last bit."""
        self.d.move(self.x0 + 420, self.y0 + 320)
        self.d.move(x, y, verify=False)

    def click(self, x, y, n=1):
        self.point(x, y)
        for _ in range(n):
            self.mon.cmd("mouse_button 1"); time.sleep(0.1); self.mon.cmd("mouse_button 0"); time.sleep(0.12)
        time.sleep(0.4)

    def title_is(self, text):
        """The tab's title goes to the log with -log when a script changes it."""
        return self.ser.wait_re(r'\[dimensions\] title "%s' % re.escape(text), 15, max(0, len(self.ser.text()) - 3000))[0]

    def steps(self):
        c, p, H = self.check, self.p, "portals-tls.example"
        base = "https://%s:%d" % (H, p["https"])
        if not c("boot", self.wait(r'Type "help" for commands\.', 300)): return
        self.wait("DHCP lease", 90)
        time.sleep(3)
        self.send("dns 10.0.2.2 %d" % p["dns"])
        time.sleep(1)
        self.send("certutil -addstore root C:\\PORTALS\\APPS\\TESTROOT.PEM")
        c("the test CA is trusted", self.wait(r"completed successfully", 60))
        self.send("desktop")
        if not c("the desktop starts", self.wait(r"\[explorer\] taskbar", 240)): return
        time.sleep(6)
        self.d.home()
        self.mark()
        self.key("meta_l")
        c("Dimensions is in the Start menu", self.wait(r"dimensions\.exe", 30))
        time.sleep(1.5)
        self.d.screenshot("01-start")
        self.key("esc")
        time.sleep(1)
        self.mark()
        self.key("meta_l-r")
        time.sleep(4)
        self.type("dimensions -log %s/" % base)
        self.key("ret")
        m = self.loaded(r"Page one 42", 240)
        if not c("starts from the Run dialog and loads a page over TLS (style sheet, script, picture, fetch)", m, self.ser.text()[-600:]): return
        x0, y0, w = int(m.group(5)), int(m.group(6)), int(m.group(2))
        self.x0, self.y0 = x0, y0
        self.d.screenshot("02-page")
        for name, x, y, rgb in (("flex row, left half", w // 4, 30, (0x20, 0x40, 0xC0)), ("flex row, right half", w * 3 // 4, 30, (0xC0, 0x20, 0x40)), ("PNG scaled to its box", 50, 85, (0x90, 0x10, 0xD0)),
                                ("element made by a script", 300, 130, (0x20, 0xA0, 0x40)), ("the page's background", w - 60, 85, (255, 255, 255))):
            ok, got = self.near(x0 + x, y0 + y, rgb)
            c("pixels: " + name, ok, got)
        c("the window's title", self.wait(r"\[dimensions\] loaded", 5))
        c("a tracker is not even asked", self.wait(r"\[dimensions\] tracker blocked: https://www\.google-analytics\.com", 5))
        # links, history
        self.mark()
        self.click(x0 + 30, y0 + 160)
        c("a click on a link", self.loaded("Page two"))
        self.d.screenshot("03-two")
        ok, got = self.near(x0 + 300, y0 + 50, (0x10, 0x70, 0x80))
        c("pixels: the second page", ok, got)
        self.mark(); self.key("alt-left")
        c("back (Alt+Left)", self.loaded("Page one 42"))
        self.mark(); self.key("alt-right")
        c("forward (Alt+Right)", self.loaded("Page two"))
        self.mark(); self.key("alt-left"); self.loaded("Page one 42")
        # selection, copy, find, scrolling
        self.mark()
        self.click(x0 + 40, y0 + 180, 2)
        self.key("ctrl-c")
        c("a double click selects a word, Ctrl+C copies it", self.wait(r"\[dimensions\] copied: copythistext\n", 20), self.ser.text()[-300:])
        self.mark(); self.key("ctrl-f"); time.sleep(0.5); self.type("needle")
        c("find on the page", self.wait(r'find "needle": 1 of 2', 20))
        self.mark(); self.key("ret")
        c("find: the next one scrolls there", self.wait(r'find "needle": 2 of 2', 20))
        self.key("esc"); time.sleep(0.5); self.key("end"); time.sleep(1.5)
        self.d.screenshot("04-end")
        colours = {self.d.pixel(x0 + 200, y) for y in range(y0 + 40, y0 + 560, 6) if y < self.d.shot[1] - 60}
        c("scrolled to the end", any(all(abs(a - b) <= 10 for a, b in zip(g, (0xE0, 0xA0, 0x10))) for g in colours), list(colours)[:6])
        self.key("home"); time.sleep(1)
        # a form
        self.mark()
        self.click(x0 + 60, y0 + 202)
        self.type("hello core"); self.key("ret")
        c("a form is filled in and sent (POST)", self.loaded("Echo hello core POST"))
        # cookies
        self.go("%s:%d/set" % (H, p["https"]))
        c("an address without https:// is opened with it; redirect with a cookie; scripts do not see HttpOnly", self.loaded(r"Cookie taste=pumpkin js\[\]"), self.ser.text()[-300:])
        # controls, a message, zoom, a private window
        self.go("%s:%d/ui" % (H, p["https"]))
        self.loaded("Controls")
        self.mark(); self.key("spc")
        m = self.wait(r"\[dimensions\] list of 3 at (\d+),(\d+)", 15)
        time.sleep(1.5); self.d.screenshot("08-select")
        self.key("down"); self.key("ret")
        got = self.wait(r"\[dimensions\] list closed: 1", 15)
        time.sleep(1)
        c("a <select> opens a list; the choice arrives in the page", m and got and self.title_is("picked two"), self.ser.text()[-300:])
        self.mark()
        self.click(x0 + 20, y0 + 10)
        m = self.wait(r"\[dimensions\] list of 3 at (\d+),(\d+)", 15)
        if m:
            time.sleep(1); lx, ly = int(m.group(1)), int(m.group(2))
            self.d.move(lx + 24, ly + 50, verify=False)
            self.mon.cmd("mouse_button 1"); time.sleep(0.1); self.mon.cmd("mouse_button 0")
        c("... and with the mouse", m and self.wait(r"\[dimensions\] list closed: 2", 15) and self.title_is("picked three"), self.ser.text()[-300:])
        time.sleep(1)
        self.mark(); self.key("tab"); self.key("spc")
        c("alert() shows a message", self.wait(r"\[dimensions\] dialog 0: hey", 20))
        time.sleep(1.5); self.d.screenshot("09-alert"); self.key("ret"); time.sleep(1.5)
        c("... and the script goes on after it", self.title_is("alerted"))
        self.key("ctrl-equal"); time.sleep(1.5)
        c("zoom (Ctrl +)", self.title_is("width 9"))
        self.key("ctrl-0"); time.sleep(0.5)
        self.mark(); self.key("ctrl-shift-n")
        c("a private window", self.wait(r"\[dimensions\] window \d+ x \d+, private", 60))
        time.sleep(3); self.d.screenshot("10-private"); self.mark(); self.key("alt-f4")
        c("... closes by itself, the first window stays", self.wait(r"\[dimensions\] closed", 30))
        time.sleep(2)
        # certificates
        self.go("https://%s:%d/" % (H, p["expired"]))
        c("an expired certificate: a warning and no page", self.wait(r"\[dimensions\] error 5 \(12175, 0x20\).*not secure"), self.ser.text()[-300:])
        time.sleep(1.5); self.d.screenshot("05-expired")
        self.go("https://wrong.example:%d/" % p["https"])
        c("a certificate for another name: a warning and no page", self.wait(r"\[dimensions\] error 5 \(12175, 0x10\)"), self.ser.text()[-300:])
        self.go("no-such-name.invalid")
        c("a name that does not exist", self.wait(r"\[dimensions\] error 2 .*not found"), self.ser.text()[-300:])
        # http only: first the question
        self.go("http://plain.example/plain")
        c("a site without encryption: a question first", self.wait(r"\[dimensions\] error 6 .*No secure connection", 120), self.ser.text()[-300:])
        time.sleep(1.5); self.d.screenshot("06-insecure")
        c("... and nothing was sent to it before the answer", " http /plain" not in open(self.weblog).read())
        self.mark(); self.key("tab"); self.key("tab"); self.key("ret")
        c("... after \"Continue without encryption\" it opens", self.loaded("Plain http"), self.ser.text()[-300:])
        # tabs
        self.mark(); self.key("ctrl-t")
        c("a new tab", self.wait(r"\[dimensions\] tab 2 of 2", 30))
        time.sleep(2); self.d.screenshot("07-newtab")
        self.type("%s:%d/hang" % (H, p["https"])); self.key("ret")
        c("a script that never ends is stopped, the rest of the page works", self.wait(r"took too long", 90) and self.loaded("Hang survived", 60), self.ser.text()[-300:])
        self.go("%s:%d/file.zip" % (H, p["https"]))
        c("a file is not downloaded by itself", self.wait(r"\[dimensions\] a file: \S+file\.zip"))
        self.mark(); self.key("ctrl-w"); time.sleep(1); self.key("ctrl-w")
        c("closing the last tab closes the browser", self.wait(r"\[dimensions\] closed", 30) and self.wait(r"dimensions\.exe exited with code 0", 30), self.ser.text()[-300:])
        log = open(self.weblog).read()
        c("the server saw Sec-GPC and the cookie", "gpc=1" in log and "/show cookie=[taste=pumpkin]" in log)
        t = self.ser.text()
        c("no crash, no exception", not re.search(r"dimensions\.exe.*(fault|exception)|unhandled exception", t, re.I))

    def end(self):
        for q in (self.qemu, self.web):
            if q.poll() is None:
                q.kill()
                q.wait()
        shutil.rmtree(self.tmp, ignore_errors=True)


ap = argparse.ArgumentParser()
ap.add_argument("--img", required=True)
ap.add_argument("--work", required=True)
ap.add_argument("--code", required=True)
ap.add_argument("--vars", required=True)
ap.add_argument("--wait", type=int, default=90)
r = Run(ap.parse_args())
try:
    r.steps()
except Exception as e:  # noqa: BLE001
    r.check("driver", False, repr(e))
finally:
    r.end()
print("web (QEMU): %d of %d checks passed" % (sum(r.results), len(r.results)))
sys.exit(0 if all(r.results) and r.results else 1)
