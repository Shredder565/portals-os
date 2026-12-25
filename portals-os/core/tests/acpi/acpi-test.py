#!/usr/bin/env python3
"""acpi-test.py - boot Portals Core in QEMU with the fake laptop power devices
of asl/fakebat.asl (-acpitable) and test the ACPI driver end to end.

COM1 is the Portals console; COM2 is the "I/O region the test can change":
the battery, AC adapter, lid and thermal zone methods of the SSDT read their
state from that UART, and \\_PTS writes to it (see fakebat.asl).

  --scenario q35   AML of QEMU's q35 DSDT + our SSDT; `power`; AC unplugged
                   (noticed by polling); the Win32 API (pwrstat.exe); the
                   battery in the taskbar tray (screenshots) and
                   WM_POWERBROADCAST in a window (pwrwin.exe); an event: PCI
                   hot-plug -> SCI -> GPE 1 -> QEMU's \\_GPE._E01 -> Notify ->
                   power devices re-read at once (polling switched off); lid
                   close -> display off (black screenshot) and back; standby
                   and wake by a key; low battery; `acpi test` (every object
                   and method of the namespace), `acpi prt`, `acpi dump`
                   (tables saved for the host sweep); system_powerdown ->
                   orderly shutdown through \\_PTS(5) and S5.
  --scenario pc    the same tables on the i440fx machine (interrupt link
                   devices in _PRT, an e1000 on a legacy interrupt); `acpi
                   test`, `acpi dump`; critical temperature -> shutdown.

Prints PASS/FAIL lines; exit code 1 on any failure. QEMU is always killed at
the end (only the process this script started). Standard library only.
"""
import argparse, json, os, re, shlex, socket, struct, subprocess, sys, tempfile, threading, time, zlib


def connect(path, timeout=30):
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

    def pos(self):
        return len(self.text())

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


def screendump(mon, tmp, png):
    ppm = os.path.join(tmp, "s.ppm")
    if os.path.exists(ppm):
        os.unlink(ppm)
    mon.cmd("screendump " + ppm)
    for _ in range(100):
        if os.path.exists(ppm) and os.path.getsize(ppm) > 0:
            time.sleep(0.3)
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


def crop_png(w, h, pix, box, png, scale=4):
    """Save a magnified crop (x0, y0, x1, y1) of a screenshot."""
    x0, y0, x1, y1 = box
    rows = []
    for y in range(y0, y1):
        row = b"".join(pix[(y * w + x) * 3:(y * w + x) * 3 + 3] * scale for x in range(x0, x1))
        rows += [b"\0" + row] * scale
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(png, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", (x1 - x0) * scale, (y1 - y0) * scale, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(b"".join(rows), 6)) + chunk(b"IEND", b""))


def nonblack(pix):
    return sum(1 for i in range(0, len(pix), 3 * 97) if pix[i] > 24 or pix[i + 1] > 24 or pix[i + 2] > 24)


fails = 0


def check(ok, name, detail=""):
    global fails
    print(("PASS " if ok else "FAIL ") + name + ("" if ok or not detail else ": " + str(detail)), flush=True)
    if not ok:
        fails += 1
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--code", required=True)
    ap.add_argument("--vars", required=True)
    ap.add_argument("--ssdt", required=True)
    ap.add_argument("--log", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--scenario", default="q35", choices=["q35", "pc"])
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--extra", default="")
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="portals-acpi-")
    ser_p, com2_p, mon_p = (os.path.join(tmp, n) for n in ("serial", "com2", "mon"))
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    q35 = a.scenario == "q35"
    devs = ["-device", "pcie-root-port,id=rp1,chassis=1,addr=4", "-netdev", "user,id=n0", "-device", "e1000e,netdev=n0"] if q35 else \
           ["-netdev", "user,id=n0", "-device", "e1000,netdev=n0"]
    cmd = ["qemu-system-x86_64", "-machine", "q35" if q35 else "pc", "-m", "512M", *accel, *shlex.split(a.extra),
           "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code, "-drive", "if=pflash,format=raw,file=" + a.vars,
           "-drive", "format=raw,file=" + a.img, "-acpitable", "file=" + a.ssdt, *devs,
           "-chardev", "socket,id=c1,path=%s,server=on,wait=off" % ser_p, "-serial", "chardev:c1",
           "-chardev", "socket,id=c2,path=%s,server=on,wait=off" % com2_p, "-serial", "chardev:c2",
           "-monitor", "unix:%s,server,nowait" % mon_p, "-display", "none", "-no-reboot"]
    qemu = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    deadline = time.time() + a.timeout
    left = lambda cap: max(1, min(cap, deadline - time.time()))
    try:
        ser = Serial(ser_p, a.log)
        com2 = Serial(com2_p, os.path.join(a.out, "com2.log"))
        mon = Monitor(mon_p)
        S = a.scenario

        def shell(line, expect, timeout=60):
            p = ser.pos()
            ser.send(line + "\r")
            m = ser.wait_re(expect, left(timeout), p)
            return m, ser.text()[p:]

        boot = ser.wait_re(r'Type "help" for commands', left(240))
        if not check(boot is not None, "%s: Portals boots with the extra SSDT" % S, ser.text()[-600:]):
            return
        t = ser.text()
        m = re.search(r"\[acpi\] AML: DSDT \((\d+) bytes, rev (\d+)\) \+ (\d+) SSDT: (\d+) nodes, (\d+) methods, (\d+) devices, (\d+) load error", t)
        check(m is not None and int(m.group(3)) >= 1 and int(m.group(7)) == 0, "%s: DSDT and SSDT loaded into the namespace without errors" % S, m.group(0) if m else t[-400:])
        m = re.search(r"\[acpi\] ready in (\d+) ms: _INI ran for (\d+) device\(s\), (\d+) _PRT, SCI on GSI (\d+), (\d+) GPE method", t)
        check(m is not None and int(m.group(3)) >= 1 and "NOT connected" not in t, "%s: _INI, _PRT, SCI and GPE methods (%s)" % (S, m.group(0)[7:] if m else "?"))
        check("power devices: 1 battery, 1 AC adapter, 1 lid, 0 button(s), 1 thermal zone(s); fixed power button enabled" in t,
              "%s: battery, AC adapter, lid and thermal zone found" % S)

        m, out = shell("power", r"buttons: power.*\n")
        ok = m is not None and "Power: AC online, battery 83% idle, lid open" in out and '"PORTALS-BAT" serial 00042, LION (_BIX)' in out \
            and "40000 of 48000 mWh (design 50000)" in out and "123 cycles" in out and "thermal zone TZ00: 45.0 C, critical at 100 C" in out
        check(ok, "%s: `power` shows _BIX/_BST, _PSR, _LID, _TMP" % S, out)

        # every PCI interrupt pin routed by _PRT; the NIC (no MSI on e1000; INTx is the fallback) works
        m, out = shell("acpi prt", r"portals> $", 30)
        routed = re.findall(r"INT[A-D] -> GSI (\d+) \((level|edge), active (low|high)\)", out)
        check(len(routed) >= 2 and "no _PRT entry" not in out, "%s: `acpi prt`: %d PCI interrupt pins routed through _PRT%s" % (S, len(routed), "" if q35 else " link devices"), out)
        if q35:
            check(all(16 <= int(g) <= 23 for g, _, _ in routed), "q35: \\_PIC(1) took effect: _PRT gives I/O APIC inputs 16..23", routed)
        else:
            check(all(int(g) in (5, 9, 10, 11) for g, _, _ in routed), "pc: _PRT through LNKA..LNKD/_CRS gives the links' interrupts", routed)
            check(ser.wait_re(r"\[net\] eth0: (DHCP|address|link-local).*", left(60)) is not None, "pc: the e1000 on its _PRT-routed legacy interrupt works", ser.text()[-300:])

        # ---- AC unplugged: found by polling (2 s) ----
        p = ser.pos()
        com2.send("0A1S6000R36000C")
        m = ser.wait_re(r"\[power\] status: AC offline, battery 75% discharging \(6:00 left\), lid open", left(20), p)
        check(m is not None, "%s: AC unplugged + discharging noticed by polling" % S, ser.text()[p:])

        m, out = shell("pwrstat", r"\[portals\] pwrstat.exe exited with code (\d+)")
        check(m is not None and "RESULT pwrstat OK ac=0 flag=1 pct=75 life=21600 present=1 chg=0 dis=1 max=48000 rem=36000 rate=-6000 small=0xc0000023" in out,
              "%s: GetSystemPowerStatus and CallNtPowerInformation(SystemBatteryState)" % S, out)

        if q35:
            # ---- the desktop: tray icon, WM_POWERBROADCAST ----
            m, out = shell("start pwrwin", r"pwrwin: window up", 60)
            check(m is not None, "q35: a GUI program starts (the taskbar appears)", out)
            time.sleep(2.5)
            w, h, pix1 = screendump(mon, tmp, os.path.join(a.out, "tray-75-battery.png"))
            tray = (w - 260, h - 48, w, h)
            crop_png(w, h, pix1, tray, os.path.join(a.out, "tray-75-battery-crop.png"))

            # ---- an event: polling off, state changed, then a PCI hot-plug raises GPE 1 ----
            shell("power poll 3600000", r"polled every 3600000 ms")
            time.sleep(2.5)                                  # a poll that was already due
            p = ser.pos()
            com2.send("1A2S12000R24000C")
            time.sleep(5)
            quiet = "[power] status" not in ser.text()[p:]
            check(quiet, "q35: with polling off the change is not seen by itself", ser.text()[p:])
            r = mon.cmd("device_add virtio-rng-pci,id=hp0,bus=rp1")
            for _ in range(10):                              # wakes QEMU's main loop, which feeds the fake battery's UART
                mon.cmd("info status")
                time.sleep(0.1)
            m = ser.wait_re(r"\[power\] status: AC online, battery 50% charging \(2:00 to full\), lid open", left(20), p)
            check(m is not None, "q35: hot-plug -> SCI -> GPE 1 -> \\_GPE._E01 -> Notify(device check) -> power devices re-read", r + ser.text()[p:])
            if m is None:                                    # what does it see when asked? (an event that got lost, or a wrong reading)
                q = ser.pos()
                shell("power refresh", r"portals> ")
                time.sleep(2)
                print("   after \"power refresh\": " + ser.text()[q:].replace("=", ":"))
            m2 = re.search(r"\[acpi\] Notify\((\\[\w.]+), 0x1\)", ser.text()[p:])
            check(m2 is not None, "q35: the Notify from QEMU's AML reached the dispatcher (%s)" % (m2.group(1) if m2 else "?"))
            m = ser.wait_re(r"pwrwin: PBT_APMPOWERSTATUSCHANGE \(AC 1, battery 50%, flag 0x08\)", left(15), p)
            check(m is not None, "q35: the window got WM_POWERBROADCAST(PBT_APMPOWERSTATUSCHANGE) and reads the new status", ser.text()[p:])
            time.sleep(2)
            w, h, pix2 = screendump(mon, tmp, os.path.join(a.out, "tray-50-charging.png"))
            crop_png(w, h, pix2, tray, os.path.join(a.out, "tray-50-charging-crop.png"))
            x0, y0, x1, y1 = tray
            differs = any(pix1[(y * w + x0) * 3:(y * w + x1) * 3] != pix2[(y * w + x0) * 3:(y * w + x1) * 3] for y in range(y0, y1))
            check(differs, "q35: the battery in the tray changed with the charge (screenshots tray-*.png)")
            shell("acpi", r"table DSDT|portals> $", 20)
            shell("power poll 1000", r"polled every 1000 ms")

            # ---- lid ----
            p = ser.pos()
            com2.send("0L")
            m = ser.wait_re(r"\[power\] display off", left(20), p)
            time.sleep(1.5)
            w, h, off = screendump(mon, tmp, os.path.join(a.out, "lid-closed.png"))
            check(m is not None and nonblack(off) == 0, "q35: lid closed -> the display goes off (black screen)", "%d lit samples" % nonblack(off))
            p = ser.pos()
            com2.send("1L")
            m = ser.wait_re(r"\[power\] display on", left(20), p)
            time.sleep(2)
            w, h, on = screendump(mon, tmp, os.path.join(a.out, "lid-open.png"))
            check(m is not None and nonblack(on) > 1000, "q35: lid opened -> the desktop is back", "%d lit samples" % nonblack(on))
            m, out = shell("power lid nothing", r"lid close: do nothing")
            p = ser.pos()
            com2.send("0L")
            m = ser.wait_re(r"\[power\] lid: .*lid closed", left(20), p)
            time.sleep(1)
            check(m is not None and "display off" not in ser.text()[p:], "q35: `power lid nothing`: closing the lid leaves the display on", ser.text()[p:])
            com2.send("1L")
            ser.wait_re(r"\[power\] lid: .*lid open", left(20), p)

            # ---- standby: display off, a key wakes ----
            p = ser.pos()
            ser.send("power standby\r")
            m = ser.wait_re(r"\[power\] display off", left(20), p)
            time.sleep(1.5)
            w, h, off = screendump(mon, tmp, os.path.join(a.out, "standby.png"))
            check(m is not None and nonblack(off) == 0, "q35: standby turns the display off")
            p = ser.pos()
            mon.cmd("sendkey shift")
            m = ser.wait_re(r"\[power\] display on", left(20), p)
            check(m is not None, "q35: a key press ends standby", ser.text()[p:])

            # ---- battery low ----
            p = ser.pos()
            com2.send("0A1S3000R2000C")
            m = ser.wait_re(r"\[power\] status\+LOW: AC offline, battery 4% discharging", left(20), p)
            m2 = ser.wait_re(r"pwrwin: PBT_APMBATTERYLOW", left(10), p)
            check(m is not None and m2 is not None, "q35: low battery reported (PBT_APMBATTERYLOW)", ser.text()[p:])
            time.sleep(2)
            w, h, pix3 = screendump(mon, tmp, os.path.join(a.out, "tray-4-low.png"))
            crop_png(w, h, pix3, tray, os.path.join(a.out, "tray-4-low-crop.png"))
            com2.send("0P")
            m = ser.wait_re(r"\[power\] status: AC offline, no battery", left(20), p)
            check(m is not None, "q35: battery removed (_STA bit 4)", ser.text()[p:])
            com2.send("1P1A0S0R48000C")
            ser.wait_re(r"\[power\] status: AC online, battery 100% idle", left(20), p)

        # ---- the whole namespace evaluates ----
        m, out = shell("acpi test", r"\[acpi\] sweep: (\d+) objects and (\d+) methods evaluated \((\d+) skipped\), (\d+) failed; load errors (\d+), unknown opcodes (\d+), loop timeouts (\d+)", 120)
        ok = m is not None and int(m.group(1)) > 50 and int(m.group(2)) >= 5 and int(m.group(4)) == 0 and int(m.group(5)) == 0 and int(m.group(6)) == 0 and int(m.group(7)) == 0
        check(ok, "%s: `acpi test`: %s" % (S, m.group(0)[7:] if m else "no result"), out)
        m, out = shell("acpi eval \\_SB.BAT0._BST", r"Package\(4\)\n(.*\n){4}", 20)
        check(m is not None, "%s: `acpi eval` of a method" % S, out)

        # ---- the tables, for the host sweep ----
        p = ser.pos()
        ser.send("acpi dump\r")
        ser.wait_re(r"ACPIDUMP BEGIN DSDT \d+\n(ACPIDUMP [0-9a-f]+\n)+ACPIDUMP END", left(120), p)
        n = 0
        for m in re.finditer(r"ACPIDUMP BEGIN (\w{4}) (\d+)\n((?:ACPIDUMP [0-9a-f]+\n)+)ACPIDUMP END", ser.text()[p:]):
            data = bytes.fromhex("".join(l[9:] for l in m.group(3).splitlines()))
            if len(data) == int(m.group(2)) and sum(data) % 256 == 0:
                open(os.path.join(a.out, "%s-%s-%d.aml" % (S, m.group(1), n)), "wb").write(data)
                n += 1
        check(n >= 3, "%s: `acpi dump`: %d tables saved with good checksums" % (S, n))

        # ---- shutdown ----
        p = ser.pos()
        if q35:
            mon.cmd("system_powerdown")
            m = ser.wait_re(r"\[power\] power button: shutting down", left(30), p)
            check(m is not None, "q35: system_powerdown -> SCI -> fixed power button event", ser.text()[p:])
        else:
            com2.send("3800T")
            m = ser.wait_re(r"\[power\] critical temperature: shutting down", left(30), p)
            check(m is not None, "pc: critical temperature (107 C >= _CRT) -> shutdown", ser.text()[p:])
        m = ser.wait_re(r"\[portals\] ACPI power off \(S5 from the AML namespace: \\_PTS\(5\) done, SLP_TYP (\d+)/(\d+)", left(30), p)
        check(m is not None, "%s: orderly shutdown reaches S5 (%s)" % (S, m.group(0)[10:] if m else "?"), ser.text()[p:])
        try:
            qemu.wait(timeout=left(30))
            off = True
        except subprocess.TimeoutExpired:
            off = False
        check(off, "%s: QEMU powered off by itself" % S)
        time.sleep(0.3)
        check("PTS5" in com2.text(), "%s: \\_PTS(5) ran before the power went (seen on the host side of COM2)" % S, repr(com2.text()[-80:]))
    finally:
        if qemu.poll() is None:
            qemu.kill()
        err = qemu.stderr.read().decode("utf-8", "replace").strip()
        if err and fails:
            print("   qemu: " + err[:400])
    print("== ACPI %s: %s" % (a.scenario, "all passed" if not fails else "%d FAILED" % fails), flush=True)
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
