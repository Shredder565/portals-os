#!/usr/bin/env python3
"""usb-test.py - boot Portals Core in QEMU (OVMF, q35 WITHOUT the PS/2
controller) with one kind of USB host controller (--mode) and USB devices
only, and use them:

  xhci       qemu-xhci: usb-kbd (1), usb-mouse (2), usb-hub (3) with a
             usb-tablet (3.1) and a second usb-storage (3.2) behind it,
             usb-storage (4, an MBR stick with a FAT32 partition; QEMU puts
             it on a USB 3 port).
  ehci-uhci  ich9-usb-ehci1 with three ich9-usb-uhci companions in the same
             PCI slot (as on Intel chipsets): the same devices, but keyboard,
             mouse and tablet are USB 1.1 (usb_version=1) and the hub is
             full-speed, so EHCI hands them to the UHCI companions; the
             sticks are high-speed (EHCI), stick 2 behind the hub full-speed.
  ehci       usb-ehci alone (no companions): only high-speed devices -
             keyboard, mouse, tablet (QEMU's are USB 2.0) and both sticks on
             root ports 1..5 (QEMU has no high-speed hub).
  uhci       piix3-usb-uhci (2 ports): a hub on port 1 with keyboard (1.1),
             mouse (1.2), tablet (1.3), stick 2 (1.4); the stick on port 2.
  ohci       pci-ohci (3 ports): keyboard (1), a hub (2) with mouse (2.1),
             tablet (2.2), stick 2 (2.3); the stick on port 3.

The desktop keeps the shell, so QEMU is ended with the monitor's quit.

Checks: the serial log lists every device; text typed on the USB keyboard
(monitor "sendkey") runs a program in the shell; both sticks are mounted
(D:, E:) and a known file's CRC matches; a file is written to D:;
hot-unplug and re-plug (device_del / device_add) of the keyboard and of
the stick; the desktop ("desktop", typed on the USB keyboard) follows the
tablet (QMP input-send-event, absolute) and the mouse (monitor mouse_move,
relative): screenshots before/after, the changed area must be at the
expected place. Prints PASS/FAIL lines; exit code 1 on any failure. QEMU is
always killed at the end. Standard library only.
"""
import argparse, json, os, re, shlex, socket, struct, subprocess, sys, tempfile, threading, time, zlib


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


def settle(text, pos):
    """The guest's log arrives character by character: once something was found, let its line end
    (or, for a prompt, let it stay quiet for a moment) before anybody reads the rest of the line."""
    size, quiet, end = -1, time.time(), time.time() + 2
    while time.time() < end:
        t = text()
        if "\n" in t[pos:] or (len(t) == size and time.time() - quiet > 0.25):
            return
        if len(t) != size:
            size, quiet = len(t), time.time()
        time.sleep(0.02)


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
        end = time.time() + timeout
        rx = re.compile(pattern)
        while time.time() < end:
            m = rx.search(self.text(), start)
            if m:
                settle(self.text, m.end())
                m = rx.search(self.text(), start) or m
                return m
            time.sleep(0.1)
        return None

    def send(self, s):
        for ch in s.encode():
            self.sock.sendall(bytes([ch]))
            time.sleep(0.01)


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
        return data.decode("utf-8", "replace")

    def cmd(self, c):
        self.sock.sendall(c.encode() + b"\n")
        return self._read_prompt()


class QMP:
    def __init__(self, path):
        self.f = connect(path).makefile("rw")
        json.loads(self.f.readline())                 # greeting
        self.cmd("qmp_capabilities")

    def cmd(self, name, **args):
        self.f.write(json.dumps({"execute": name, "arguments": args} if args else {"execute": name}) + "\n")
        self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if "return" in r or "error" in r:
                return r


KEYNAMES = {" ": "spc", ",": "comma", ".": "dot", "/": "slash", "-": "minus", "=": "equal",
            ";": "semicolon", "'": "apostrophe", "\n": "ret", "\\": "backslash", ":": "shift-semicolon"}
SHIFTED = {"!": "1", "@": "2", "#": "3", "$": "4", "%": "5", "^": "6", "&": "7", "*": "8",
           "(": "9", ")": "0", "_": "minus", "+": "equal", '"': "apostrophe", "<": "comma", ">": "dot", "?": "slash"}


def type_keys(mon, text):
    for ch in text:
        if ch.isalpha() and ch.isupper():
            key = "shift-" + ch.lower()
        elif ch in SHIFTED:
            key = "shift-" + KEYNAMES.get(SHIFTED[ch], SHIFTED[ch])
        else:
            key = KEYNAMES.get(ch, ch)
        mon.cmd("sendkey %s 40" % key)
        time.sleep(0.06)


def screendump(mon, tmp, png):
    ppm = os.path.join(tmp, "s.ppm")
    if os.path.exists(ppm):
        os.unlink(ppm)
    mon.cmd("screendump " + ppm)
    for _ in range(100):
        if os.path.exists(ppm) and os.path.getsize(ppm) > 0:
            time.sleep(0.2)
            break
        time.sleep(0.1)
    data = open(ppm, "rb").read()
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
    pix = data[pos:pos + w * h * 3]
    raw = b"".join(b"\0" + pix[y * w * 3:(y + 1) * w * 3] for y in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(png, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
    return w, h, pix


def click(qmp, x, y, w=1280, h=800):
    """a click at (x, y) of the screen with a usb-tablet"""
    def ev(*e):
        qmp.cmd("input-send-event", events=list(e))
        time.sleep(0.15)
    ev({"type": "abs", "data": {"axis": "x", "value": (x * 32767 + w // 2) // w}}, {"type": "abs", "data": {"axis": "y", "value": (y * 32767 + h // 2) // h}})
    time.sleep(0.4)
    ev({"type": "btn", "data": {"button": "left", "down": True}})
    ev({"type": "btn", "data": {"button": "left", "down": False}})


def diff_box(a, b, w, h):
    """Bounding box of the pixels that differ between two screenshots (None if none)."""
    x0 = y0 = 1 << 30
    x1 = y1 = -1
    for y in range(h):
        ra, rb = a[y * w * 3:(y + 1) * w * 3], b[y * w * 3:(y + 1) * w * 3]
        if ra == rb:
            continue
        for x in range(w):
            if ra[x * 3:x * 3 + 3] != rb[x * 3:x * 3 + 3]:
                x0, x1, y0, y1 = min(x0, x), max(x1, x), min(y0, y), max(y1, y)
    return None if x1 < 0 else (x0, y0, x1, y1)


ICH9 = ["-device", "ich9-usb-ehci1,id=x,addr=1d.7,multifunction=on",
        "-device", "ich9-usb-uhci1,masterbus=x.0,firstport=0,addr=1d.0,multifunction=on",
        "-device", "ich9-usb-uhci2,masterbus=x.0,firstport=2,addr=1d.1,multifunction=on",
        "-device", "ich9-usb-uhci3,masterbus=x.0,firstport=4,addr=1d.2,multifunction=on"]
# controller devices, where each device goes (None = not in this mode), HID option, expected speeds, controllers
MODES = {
    "xhci": dict(ctrl=["-device", "qemu-xhci,id=x"], kbd="1", mouse="2", hub="3", tablet="3.1", stick2="3.2", stick="4",
                 hid="", stick_speed="SuperSpeed", stick2_speed="full-speed", hcs=[("xhci0", r"MSI-X")]),
    "ehci-uhci": dict(ctrl=ICH9, kbd="1", mouse="2", hub="3", tablet="3.1", stick2="3.2", stick="4", hid=",usb_version=1",
                      stick_speed="high-speed", stick2_speed="full-speed",
                      hcs=[("ehci0", r"EHCI 1\.00, 6 ports, 3 companion"), ("uhci0", r"UHCI"), ("uhci1", r"UHCI")]),
    "ehci": dict(ctrl=["-device", "usb-ehci,id=x"], kbd="1", mouse="2", hub=None, tablet="3", stick2="4", stick="5", hid="",
                 stick_speed="high-speed", stick2_speed="high-speed", hcs=[("ehci0", r"EHCI 1\.00, 6 ports, 0 companion")]),
    "uhci": dict(ctrl=["-device", "piix3-usb-uhci,id=x"], hub="1", kbd="1.1", mouse="1.2", tablet="1.3", stick2="1.4", stick="2",
                 hid="", stick_speed="full-speed", stick2_speed="full-speed", hcs=[("uhci0", r"UHCI, I/O \w+, 2 ports")]),
    "ohci": dict(ctrl=["-device", "pci-ohci,id=x"], kbd="1", hub="2", mouse="2.1", tablet="2.2", stick2="2.3", stick="3",
                 hid="", stick_speed="full-speed", stick2_speed="full-speed", hcs=[("ohci0", r"OHCI 1\.0, 3 ports")]),
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--code", required=True)
    ap.add_argument("--vars", required=True)
    ap.add_argument("--stick", required=True)
    ap.add_argument("--stick2", required=True)
    ap.add_argument("--crc", required=True, help="crc32 of KNOWN.BIN on the stick")
    ap.add_argument("--crc2", required=True, help="crc32 of SMALL.TXT on stick 2")
    ap.add_argument("--written-crc", required=True, help="crc32 of what 'usb write' writes")
    ap.add_argument("--log", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--extra", default="")
    ap.add_argument("--machine", default="q35,i8042=off", help="q35 keeps the PS/2 controller (sendkey then goes to the newest keyboard: USB)")
    ap.add_argument("--mode", default="xhci", choices=sorted(MODES))
    a = ap.parse_args()
    M = MODES[a.mode]
    bus, hid = "x.0", M["hid"]
    devs = []
    for what, dev in [("hub", "usb-hub"), ("kbd", "usb-kbd" + hid), ("mouse", "usb-mouse" + hid), ("tablet", "usb-tablet" + hid)]:
        if M[what]:
            devs += ["-device", "%s,bus=%s,port=%s,id=%s" % (dev, bus, M[what], what)]
    devs += ["-drive", "if=none,id=s2,format=raw,file=" + a.stick2,
             "-device", "usb-storage,bus=%s,port=%s,drive=s2,id=stick2" % (bus, M["stick2"]),
             "-drive", "if=none,id=s,format=raw,file=" + a.stick,
             "-device", "usb-storage,bus=%s,port=%s,drive=s,id=stick" % (bus, M["stick"])]

    tmp = tempfile.mkdtemp(prefix="portals-usb-")
    ser_p, mon_p, qmp_p = (os.path.join(tmp, n) for n in ("serial.sock", "monitor.sock", "qmp.sock"))
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    cmd = ["qemu-system-x86_64", "-machine", a.machine, "-m", "512M", *accel, *shlex.split(a.extra),
           "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
           "-drive", "if=pflash,format=raw,file=" + a.vars,
           "-drive", "format=raw,file=" + a.img, *M["ctrl"], *devs,
           "-net", "none", "-vga", "std", "-display", "none", "-no-reboot",
           "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_p, "-serial", "chardev:ser0",
           "-monitor", "unix:%s,server=on,wait=off" % mon_p,
           "-qmp", "unix:%s,server=on,wait=off" % qmp_p]
    err = open(os.path.join(tmp, "qemu.err"), "w+")
    qemu = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=err)
    deadline = time.time() + a.timeout
    failed = []

    def check(name, ok, detail=""):
        print("%s %s%s" % ("PASS" if ok else "FAIL", name, (" " + detail) if detail else ""), flush=True)
        if not ok:
            failed.append(name)
        return ok

    def left():
        return max(1, deadline - time.time())

    try:
        ser = Serial(ser_p, a.log)
        mon = Monitor(mon_p)
        qmp = QMP(qmp_p)
        if not check("boot: shell ready", ser.wait_re(r'Type "help" for commands', left()) is not None):
            raise RuntimeError("no shell")
        log = ser.text()
        for name, rx in M["hcs"]:
            check("%s controller found" % name, re.search(r"\[usb\] %s: .*%s" % (name, rx), log) is not None)
        if a.mode == "ehci-uhci":
            check("EHCI hands the USB 1.1 devices to the UHCI companions",
                  len(re.findall(r"full-speed device, handed to the companion", log)) >= 3)
        if "i8042=off" in a.machine:
            check("no PS/2 controller (q35,i8042=off)", "keyboard: no PS/2 controller" in log)
        hubbed = r"\d+\.\d" if M["hub"] else r"\d+"
        checks = [("keyboard", r"HID keyboard"), ("mouse", r"HID mouse, \d buttons, wheel"),
                  ("tablet" + (" behind the hub" if "." in M["tablet"] else ""),
                   r"device \d+ on port %s: .*Tablet.*\n.*HID tablet" % (hubbed if "." in M["tablet"] else r"\d+")),
                  ("stick (%s)" % M["stick_speed"], r"on port \d+: %s.*\n.*mass storage usb\d" % M["stick_speed"]),
                  ("stick 2" + (" behind the hub" if "." in M["stick2"] else "") + " (%s)" % M["stick2_speed"],
                   r"on port %s: %s.*\n.*mass storage usb\d" % (hubbed if "." in M["stick2"] else r"\d+", M["stick2_speed"]))]
        if M["hub"]:
            checks.append(("hub", r"hub with \d+ ports"))
        for what, rx in checks:
            check("enumerated: " + what, re.search(rx, log) is not None)
        m1 = re.search(r"\[portals\] (\w): is \S+ on usb(\d)p1", log)
        m2 = re.search(r"\[portals\] (\w): is \S+ on usb(\d)\n", log)
        d1 = m1.group(1) if m1 else "D"
        d2 = m2.group(1) if m2 else "E"
        check("stick mounted (MBR partition)", m1 is not None, "as %s:" % d1)
        check("stick 2 mounted (no partition table)", m2 is not None, "as %s:" % d2)

        pos = len(ser.text())
        ser.send("usb\r")
        m = ser.wait_re(r"interrupts\n(?:.*\n)+?portals> ", 30, pos)
        listing = ser.text()[pos:]
        print("   " + "\n   ".join(l for l in listing.splitlines() if l.strip() and not l.startswith("portals")))
        check("'usb' lists the devices", m is not None and "HID keyboard" in listing and "HID tablet" in listing
              and "mass storage" in listing and ("hub, " in listing or not M["hub"]))

        # files on the sticks
        pos = len(ser.text())
        ser.send("usb crc %s:\\KNOWN.BIN\r" % d1)
        m = ser.wait_re(r"usb crc: (?:.*crc32 ([0-9a-f]{8})|cannot open)", 60, pos)
        check("read: KNOWN.BIN on the stick has the right CRC", m is not None and m.group(1) == a.crc,
              "(%s, expected %s)" % (m.group(1) if m else "-", a.crc))
        pos = len(ser.text())
        ser.send("usb crc %s:\\SMALL.TXT\r" % d2)
        m = ser.wait_re(r"usb crc: (?:.*crc32 ([0-9a-f]{8})|cannot open)", 60, pos)
        check("read: SMALL.TXT on stick 2 has the right CRC", m is not None and m.group(1) == a.crc2)
        pos = len(ser.text())
        ser.send("usb write %s:\\WRITTEN.TXT Written by Portals over USB\r" % d1)
        m = ser.wait_re(r"usb write: .*: (-?\d+) bytes written", 60, pos)
        check("write: a file on the stick", m is not None and int(m.group(1)) > 0)
        time.sleep(0.5)

        # the USB keyboard runs a program
        ser.wait_re(r"portals> $", 10)
        pos = len(ser.text())
        type_keys(mon, "input usb\n")
        ok = ser.wait_re(r"Type a line: ", 60, pos) is not None
        if ok:
            type_keys(mon, "Hello, USB World!\n")
            ok = ser.wait_re(r"RESULT input usb line=\[Hello, USB World!\]", 60, pos) is not None
        check("USB keyboard: typed command runs (shift, punctuation)", ok)

        # hot-unplug / re-plug the keyboard
        pos = len(ser.text())
        mon.cmd("device_del kbd")
        check("keyboard unplugged at runtime", ser.wait_re(r"USB Keyboard\"\) disconnected", 30, pos) is not None)
        pos = len(ser.text())
        mon.cmd("device_add usb-kbd%s,bus=%s,port=%s,id=kbd" % (hid, bus, M["kbd"]))
        ok = ser.wait_re(r"HID keyboard", 30, pos) is not None
        check("keyboard plugged in again", ok)
        time.sleep(1)
        pos = len(ser.text())
        type_keys(mon, "input again\n")
        ok = ser.wait_re(r"Type a line: ", 60, pos) is not None
        if ok:
            type_keys(mon, "replugged\n")
            ok = ser.wait_re(r"RESULT input again line=\[replugged\]", 60, pos) is not None
        check("re-plugged keyboard types", ok)

        # hot-unplug / re-plug the stick
        pos = len(ser.text())
        mon.cmd("device_del stick")
        ok = ser.wait_re(r"%s: removed" % d1, 30, pos) is not None
        check("stick unplugged: drive %s: removed" % d1, ok)
        pos = len(ser.text())
        ser.send("usb crc %s:\\KNOWN.BIN\r" % d1)
        check("unplugged stick: %s: no longer opens" % d1, ser.wait_re(r"usb crc: cannot open", 20, pos) is not None)
        pos = len(ser.text())
        mon.cmd("drive_add 0 if=none,id=s3,format=raw,file=" + a.stick)
        mon.cmd("device_add usb-storage,bus=%s,port=%s,drive=s3,id=stick" % (bus, M["stick"]))
        m = ser.wait_re(r"\[portals\] (\w): is \S+ on usb\dp1", 60, pos)
        check("stick plugged in again and mounted", m is not None, "as %s:" % (m.group(1) if m else "-"))
        if m:
            d1 = m.group(1)
            time.sleep(0.5)
            pos = len(ser.text())
            ser.send("usb crc %s:\\KNOWN.BIN\r" % d1)
            m = ser.wait_re(r"usb crc: (?:.*crc32 ([0-9a-f]{8})|cannot open)", 60, pos)
            check("re-plugged stick: KNOWN.BIN CRC", m is not None and m.group(1) == a.crc)
            pos = len(ser.text())
            ser.send("usb crc %s:\\WRITTEN.TXT\r" % d1)
            m = ser.wait_re(r"usb crc: (?:.*crc32 ([0-9a-f]{8})|cannot open)", 60, pos)
            check("re-plugged stick: the file written before is there", m is not None and m.group(1) == a.written_crc)

        def irq_counts():
            ser.wait_re(r"portals> $", 10)
            pos = len(ser.text())
            ser.send("usb\r")
            ser.wait_re(r"interrupts\n(?:.*\n)+?portals> ", 30, pos)
            out = {}
            for name, _ in M["hcs"]:
                m = re.search(r"%s: .*; (\d+) interrupts" % name, ser.text()[pos:])
                out[name] = int(m.group(1)) if m else None
            return out
        c0 = irq_counts()
        for name, _ in M["hcs"]:
            check("interrupt-driven (%s interrupts counted)" % name, c0[name] is not None and c0[name] > 0,
                  "(%s interrupts)" % c0[name])
        time.sleep(3)
        c1 = irq_counts()
        for name, _ in M["hcs"]:
            ok = c0[name] is not None and c1[name] is not None and c1[name] - c0[name] <= 10
            check("idle: %s quiet (no polling interrupts)" % name, ok,
                  "(%s interrupts in 3 s)" % (c1[name] - c0[name] if ok or (c0[name] and c1[name]) else "?"))
        time.sleep(0.5)

        # the desktop: tablet (absolute) and mouse (relative)
        pos = len(ser.text())
        type_keys(mon, "desktop\n")
        if check("desktop started from the USB keyboard", ser.wait_re(r"\[gui\] desktop on", 120, pos) is not None):
            time.sleep(4)
            qmp.cmd("input-send-event", events=[{"type": "abs", "data": {"axis": "x", "value": 0x7FFF // 2}},
                                                {"type": "abs", "data": {"axis": "y", "value": 0x7FFF // 2}}])
            time.sleep(3)
            w, h, a0 = screendump(mon, tmp, os.path.join(a.out, "usb-%s-desktop-0.png" % a.mode))
            tx, ty = w // 4, h // 3
            qmp.cmd("input-send-event", events=[{"type": "abs", "data": {"axis": "x", "value": 0x7FFF * tx // w}},
                                                {"type": "abs", "data": {"axis": "y", "value": 0x7FFF * ty // h}}])
            time.sleep(3)
            _, _, a1 = screendump(mon, tmp, os.path.join(a.out, "usb-%s-tablet.png" % a.mode))
            box = diff_box(a0, a1, w, h - 48)   # not the taskbar: its clock may tick between the screenshots
            ok = box is not None and box[0] - 4 <= tx <= box[0] + 4 and box[1] - 4 <= ty <= box[1] + 4
            check("tablet: the pointer moved to (%d,%d)" % (tx, ty), ok, "(changed area %s)" % (box,))
            mon.cmd("mouse_move 60 40")
            time.sleep(3)
            _, _, a2 = screendump(mon, tmp, os.path.join(a.out, "usb-%s-mouse.png" % a.mode))
            box2 = diff_box(a1, a2, w, h - 48)
            ok = box2 is not None and abs(box2[2] - (tx + 60)) < 40 and box2[0] - 4 <= tx <= box2[0] + 4
            check("mouse: the pointer moved by (60,40)", ok, "(changed area %s)" % (box2,))

            pos = len(ser.text())
            mon.cmd("sendkey meta_l 60")
            check("USB keyboard on the desktop: the Windows key opens the Start menu",
                  ser.wait_re(r"\[gui\] start menu", 20, pos) is not None)
            time.sleep(1)
            screendump(mon, tmp, os.path.join(a.out, "usb-%s-startmenu.png" % a.mode))

        mon.cmd("quit")
        qemu.wait(timeout=30)
    except Exception as e:  # noqa: BLE001
        check("test driver", False, repr(e))
    finally:
        if qemu.poll() is None:
            qemu.kill()
            qemu.wait()
        err.seek(0)
        e = [l for l in err.read().splitlines() if "waiting for connection" not in l]
        if e:
            print("QEMU said:\n  " + "\n  ".join(e[-10:]), flush=True)
        err.close()
        for f in os.listdir(tmp):
            os.unlink(os.path.join(tmp, f))
        os.rmdir(tmp)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
