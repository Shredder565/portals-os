#!/usr/bin/env python3
"""gpu-test.py - display driver tests of Portals Core in QEMU (OVMF, no KVM).

Boots an image whose STARTUP.TXT runs "displays" and "mode", checks the
driver's lines on the serial log, then (over the serial shell) starts
display.exe (tests/gpu/display.c), which brings the desktop up, and:
  - switches modes at runtime with the shell command "mode"
    (1024x768 -> 1280x800 -> 1920x1080), a screenshot after each;
  - changes the mode in display.exe (radio button + Apply, mouse) and
    presses "Keep changes" in the keep/revert dialog; then lets a second
    change revert by itself after 15 s;
  - re-lays out a maximised window ("display max") on mode changes;
  - hardware cursor (when the adapter has one): pointer moves flush 0 pixels;
  - performance: "gfxbench" (full-screen redraw, clock update) and the idle
    statistics (Ctrl+Alt+P) with nothing changing and with the clock running.
Uses the QEMU helpers of tests/gui/gui-test.py. Prints PASS/FAIL lines;
exits 1 if any failed. QEMU is always killed at the end.
"""
import argparse, importlib.util, os, re, shlex, subprocess, sys, tempfile, time

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("guitest", os.path.join(here, "..", "gui", "gui-test.py"))
gt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gt)

ADAPTERS = {   # name: (QEMU options, display name prefix, can change modes, hardware cursor in QEMU)
    "virtio": ("-vga none -device virtio-gpu-pci", "virtio-gpu0", True, True),
    "std":    ("-vga std", "bochs0", True, False),
    "vmware": ("-vga vmware", "vmsvga0", True, False),
    "gop":    ("-vga none -device ramfb", "gop0", False, False),
}

BROWN_TOP = (0x1A, 0x11, 0x0B)
TASKBAR = (0x22, 0x17, 0x0F)
TITLE = (0x33, 0x23, 0x1A)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--code", required=True)
    ap.add_argument("--vars", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--adapter", required=True, choices=sorted(ADAPTERS))
    ap.add_argument("--timeout", type=int, default=900)
    ap.add_argument("--extra", default="")
    a = ap.parse_args()
    qopts, dname, modeset, hwcur = ADAPTERS[a.adapter]
    out = os.path.join(a.out, a.adapter)
    os.makedirs(out, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="portals-gpu-")
    ser_path, mon_path = os.path.join(tmp, "serial.sock"), os.path.join(tmp, "monitor.sock")
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", *shlex.split(qopts), *shlex.split(a.extra),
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
    tag = "[%s] " % a.adapter

    def check(name, ok, detail=""):
        print("%s %s%s%s" % ("PASS" if ok else "FAIL", tag, name, (" (" + detail + ")") if detail else ""), flush=True)
        results.append(ok)
        return ok

    def left():
        return max(1, deadline - time.time())

    try:
        ser = gt.Serial(ser_path, os.path.join(out, "serial.log"))
        mon = gt.Monitor(mon_path)
        d = gt.Desktop(mon, tmp, out)

        def shell(line, wait=None, timeout=30, start=None):
            p0 = len(ser.text()) if start is None else start
            for ch in (line + "\r").encode():          # one byte at a time, like tools/qemu-test.py
                ser.sock.sendall(bytes([ch]))
                time.sleep(0.01)
            if wait:
                m, _ = ser.wait_re(wait, min(timeout, left()), p0)
                return m
            time.sleep(0.5)
            return None

        def last(pattern, start=0):
            ms = list(re.finditer(pattern, ser.text()[start:]))
            return ms[-1] if ms else None

        def shot(name, W, H):
            w, h, px = d.screenshot(name)
            return w == W and h == H

        def desktop_checks(name, W, H):
            ok_size = shot(name, W, H)
            w, h, _ = d.shot
            check("%s: screen is %dx%d" % (name, W, H), ok_size, "screendump %dx%d" % (w, h))
            if not ok_size:
                return
            check("%s: brown wallpaper and taskbar" % name,
                  gt.near(d.pixel(20, 20), BROWN_TOP, 30) and gt.near(d.pixel(10, H - 10), TASKBAR, 40)
                  and d.pixel(20, H - 70)[0] > d.pixel(20, 20)[0], "%s %s" % (d.pixel(20, 20), d.pixel(10, H - 10)))

        # ---- boot: the driver, its modes, the shell commands
        m, _ = ser.wait_re(r"Type \"help\" for commands", min(300, left()))
        if not check("boots to the shell", m is not None):
            raise RuntimeError("no shell")
        log = ser.text()
        mm = re.search(r"\[gpu\] %s: (.*)" % re.escape(dname), log) if dname != "gop0" else re.search(r"gop0.*: UEFI GOP", log)
        check("driver %s found the adapter" % dname, mm is not None, mm.group(0)[:150] if mm else "")
        mm = re.search(r"%s modes: ([0-9x ]+);" % re.escape(dname), log)
        modes = mm.group(1).split() if mm else []
        if modeset:
            check("modes listed (1024x768, 1280x800, 1920x1080 among them)",
                  all(x in modes for x in ("1024x768", "1280x800", "1920x1080")), " ".join(modes))
        else:
            check("fixed firmware mode listed", len(modes) == 1, " ".join(modes))
        check("\"displays\" shell command", re.search(r"%s \(primary\): " % re.escape(dname), log) is not None)
        if a.adapter == "virtio":
            check("virtio-gpu: EDID read (QEMU Monitor)", "monitor \"QEMU Monitor\"" in log)
            check("virtio-gpu: text console moved onto it (no firmware framebuffer)", "console now on virtio-gpu0" in log)
            shot("00-console", 1280, 800)
            check("virtio-gpu: console text visible", any(sum(d.pixel(x, 8)) > 400 for x in range(0, 200)))
        if a.adapter == "std":
            check("bochs: EDID read from the MMIO BAR", "EDID yes (monitor \"QEMU Monitor\")" in log)

        # ---- the desktop, started by display.exe from the shell
        p0 = len(ser.text())
        shell("start display")
        m, _ = ser.wait_re(r"GUITEST display ready", min(120, left()), p0)
        md, _ = ser.wait_re(r"\[gui\] desktop on: (\d+)x(\d+)", 5, p0)
        if not check("display.exe starts the desktop", m is not None and md is not None):
            raise RuntimeError("no desktop")
        W, H = int(md.group(1)), int(md.group(2))
        mi = re.search(r"\[gui\] display (\S+): .*", ser.text()[p0:])
        check("desktop uses %s" % dname, mi is not None and mi.group(1) == dname, mi.group(0) if mi else "")
        mm = re.search(r"GUITEST display modes=(\d+) list=([0-9x ]+) current=(\d+)x(\d+)@(\d+) cx=(\d+) cy=(\d+)", ser.text()[p0:])
        check("EnumDisplaySettingsW lists the modes, GetSystemMetrics = current", mm is not None and int(mm.group(6)) == W
              and int(mm.group(7)) == H and int(mm.group(1)) == len(modes), mm.group(0) if mm else "")
        mm = re.search(r"GUITEST display device name=\[(.*?)\] string=\[(.*?)\] flags=(\w+)", ser.text()[p0:])
        check("EnumDisplayDevicesW: \\\\.\\DISPLAY1, primary", mm is not None and mm.group(1) == "\\\\.\\DISPLAY1" and int(mm.group(3), 16) & 4,
              mm.group(0) if mm else "")
        time.sleep(2)
        d.home()
        d.move(W - 40, H // 2)
        desktop_checks("01-desktop-%dx%d" % (W, H), W, H)

        # ---- hardware cursor: moving the pointer flushes nothing
        stats_re = r"\[gui\] stats: (\d+) frames, (\d+) Kpixels composed, compose (\d+) ms, GUI threads busy (\d+) ms.*?; (\d+) pixels flushed, (\d+) cursor moves, (\w+) cursor"

        def stats():
            p = len(ser.text())
            d.key("ctrl-alt-p")
            m, _ = ser.wait_re(stats_re, 10, p)
            return m

        def wiggle():
            for i in range(12):
                d._rel(37 if i % 2 else -37, 23 if i % 4 < 2 else -23)
            time.sleep(0.5)

        if hwcur:
            s1 = stats(); wiggle(); s2 = stats()
            ok = s1 and s2 and s2.group(7) == "hardware"
            if ok:
                dp, dm = int(s2.group(5)) - int(s1.group(5)), int(s2.group(6)) - int(s1.group(6))
                check("hardware cursor: 12 pointer moves flush 0 pixels", dp == 0 and dm >= 6, "%d pixels flushed, %d cursor commands" % (dp, dm))
            else:
                check("hardware cursor in use", False, s2.group(0) if s2 else "no stats")
        shell("mode cursor sw", r"mode: software cursor")
        time.sleep(1)
        s1 = stats(); wiggle(); s2 = stats()
        if s1 and s2:
            dp = int(s2.group(5)) - int(s1.group(5))
            check("software cursor: the same moves are composed and flushed", dp > 0 and s2.group(7) == "software", "%d pixels flushed" % dp)
        d.home()

        def wait_mode(w, h, p0, timeout=40):
            m1, _ = ser.wait_re(r"\[gui\] display mode %dx%d@\d+ on %s .* in (\d+) ms" % (w, h, re.escape(dname)), timeout, p0)
            m2, _ = ser.wait_re(r"GUITEST display WM_DISPLAYCHANGE %dx%d bpp=32 window at (-?\d+),(-?\d+)" % (w, h), 20, p0)
            return m1, m2

        if not modeset:
            p0 = len(ser.text())
            m = shell("mode 1024x768", r"mode: 1024x768 (.*)")
            check("fixed-mode display refuses 1024x768", m is not None and "not a mode" in m.group(1), m.group(0) if m else "")
        else:
            # ---- 1. shell command "mode": 1024x768 -> 1280x800 -> 1920x1080
            for (w, h) in ((1024, 768), (1280, 800), (1920, 1080)):
                p0 = len(ser.text())
                shell("mode %dx%d" % (w, h))
                m1, m2 = wait_mode(w, h, p0)
                check("mode %dx%d (shell): driver set it, WM_DISPLAYCHANGE delivered" % (w, h), m1 is not None and m2 is not None,
                      (m1.group(0)[6:] if m1 else "no mode line") + ("" if m2 else "; no WM_DISPLAYCHANGE"))
                time.sleep(2)
                W, H = w, h
                d.home()
                d.move(W - 40, H // 2)
                desktop_checks("02-mode-%dx%d" % (w, h), W, H)
                if m2:
                    wx, wy = int(m2.group(1)), int(m2.group(2))
                    check("mode %dx%d: settings window drawn on screen (title bar)" % (w, h),
                          0 <= wx and wx + 576 <= W and gt.near(d.pixel(wx + 300, wy + 16), TITLE, 25), "%d,%d %s" % (wx, wy, d.pixel(wx + 300, wy + 16)))
                mt, _ = ser.wait_re(r"\[gui\] desktop re-laid out: \d+x\d+ -> %dx%d, work area %dx%d" % (w, h, w, h - 48), 2, p0)
                check("mode %dx%d: taskbar and work area re-laid out (work area %dx%d)" % (w, h, w, h - 48), mt is not None)

            # ---- 2. display.exe: radio button + Apply, then "Keep changes"
            def pos(pattern, p0=0):
                m = last(pattern, p0)
                return (int(m.group(1)), int(m.group(2))) if m else None
            p0 = len(ser.text())
            b = pos(r"GUITEST display mode-button 1280x800 at (\d+),(\d+)")
            ab = pos(r"GUITEST display apply-button at (\d+),(\d+)")
            if b and ab:
                d.click(*b)
                m, _ = ser.wait_re(r"GUITEST display selected 1280x800", 15, p0)
                check("display.exe: radio button 1280x800 selected (mouse)", m is not None)
                d.click(*ab)
                m, _ = ser.wait_re(r"GUITEST display changed 1920x1080 -> 1280x800 result=(-?\d+) cx=(\d+) cy=(\d+)", 30, p0)
                check("ChangeDisplaySettingsExW 1920x1080 -> 1280x800 (GetSystemMetrics follows)",
                      m is not None and m.group(1) == "0" and m.group(2) == "1280" and m.group(3) == "800", m.group(0) if m else "")
                mk, _ = ser.wait_re(r"GUITEST display keep-dialog open keep at (\d+),(\d+) revert at (\d+),(\d+) seconds=15", 20, p0)
                W, H = 1280, 800
                time.sleep(2)
                d.home()
                d.move(W - 40, 40)
                desktop_checks("03-keep-dialog-1280x800", W, H)
                if check("keep/revert dialog shown (15 s countdown)", mk is not None):
                    kx, ky = int(mk.group(1)), int(mk.group(2))
                    check("keep dialog drawn (default button)", gt.near(d.pixel(kx, ky - 12), (0xE8, 0x73, 0x1A), 60) or
                          gt.near(d.pixel(kx - 50, ky), (0xE8, 0x73, 0x1A), 60) or d.pixel(kx, ky)[0] > 150, str(d.pixel(kx, ky)))
                    d.click(kx, ky)
                    m, _ = ser.wait_re(r"GUITEST display kept 1280x800", 20, p0)
                    check("\"Keep changes\" keeps 1280x800", m is not None)
            else:
                check("display.exe reported its buttons", False)

            # ---- 3. a change that is not confirmed reverts after 15 s
            p0 = len(ser.text())
            time.sleep(1)
            b = pos(r"GUITEST display mode-button 1024x768 at (\d+),(\d+)")
            ab = pos(r"GUITEST display apply-button at (\d+),(\d+)")
            if b and ab:
                d.home()
                d.click(*b)
                d.click(*ab)
                m, _ = ser.wait_re(r"GUITEST display changed 1280x800 -> 1024x768 result=0 cx=1024 cy=768", 30, p0)
                check("ChangeDisplaySettingsExW 1280x800 -> 1024x768", m is not None)
                time.sleep(2)
                desktop_checks("04-unconfirmed-1024x768", 1024, 768)
                m, _ = ser.wait_re(r"GUITEST display reverted to 1280x800 \(timeout\) result=0 cx=1280 cy=800", 25, p0)
                check("no answer for 15 s: reverted to 1280x800", m is not None)
                time.sleep(2)
                W, H = 1280, 800
                d.home()
                d.move(W - 40, 40)
                desktop_checks("05-reverted-1280x800", W, H)

            # ---- 4. a maximised window follows the mode changes
            p0 = len(ser.text())
            shell("start display max")
            m, _ = ser.wait_re(r"GUITEST display max-window size (\d+)x(\d+) maximized=1", 60, p0)
            check("maximised window at 1280x800 (client 1278x719)", m is not None and m.group(1) == "1278" and m.group(2) == "719",
                  m.group(0) if m else "")
            for (w, h) in ((1024, 768), (1920, 1080), (1280, 800)):
                p0 = len(ser.text())
                shell("mode %dx%d" % (w, h))
                ser.wait_re(r"\[gui\] display mode %dx%d" % (w, h), 40, p0)
                m, _ = ser.wait_re(r"GUITEST display max-window size %dx%d maximized=1" % (w - 2, h - 81), 20, p0)
                check("mode %dx%d: maximised window resized to the new work area (WM_SIZE %dx%d)" % (w, h, w - 2, h - 81), m is not None)
                time.sleep(2.5)
                d.home()
                d.move(w // 2, h - 100)
                if shot("06-maximised-%dx%d" % (w, h), w, h):
                    check("mode %dx%d: maximised window drawn edge to edge, taskbar below" % (w, h),
                          gt.near(d.pixel(w - 200, 16), TITLE, 25) and gt.near(d.pixel(w - 30, h // 2), (0x3C, 0x6E, 0x91), 20)
                          and gt.near(d.pixel(10, h - 10), TASKBAR, 40), "%s %s" % (d.pixel(w - 200, 16), d.pixel(w - 30, h // 2)))
                else:
                    check("mode %dx%d screenshot size" % (w, h), False)

        # ---- 5. performance
        for (w, h) in ((1920, 1080), (1280, 800)) if modeset else ((W, H),):
            p0 = len(ser.text())
            if modeset:
                shell("mode %dx%d" % (w, h), r"\[gui\] display mode %dx%d" % (w, h), 40)
                time.sleep(1.5)
            m = shell("gfxbench 60", r"\[gui\] gfxbench .*", 240, p0)
            check("gfxbench %dx%d" % (w, h), m is not None, m.group(0)[6:] if m else "")
        time.sleep(3)
        s1 = stats(); time.sleep(5); s2 = stats()
        if s1 and s2:
            fr, kp, busy = int(s2.group(1)) - int(s1.group(1)), int(s2.group(2)) - int(s1.group(2)), int(s2.group(4)) - int(s1.group(4))
            check("idle: nothing changes, nothing composed (<= 1 frame in 5 s: the minute may turn)", fr <= 1 and busy < 50,
                  "%d frames, %d Kpixels, %d ms busy in 5 s" % (fr, kp, busy))
        p0 = len(ser.text())
        shell("start gclock")
        m, _ = ser.wait_re(r"GUITEST clock tick 2", 60, p0)
        time.sleep(1)
        s1 = stats(); time.sleep(5); s2 = stats()
        if m and s1 and s2:
            fr, kp, busy = int(s2.group(1)) - int(s1.group(1)), int(s2.group(2)) - int(s1.group(2)), int(s2.group(4)) - int(s1.group(4))
            check("clock only: about one small frame a second", 3 <= fr <= 12 and kp < 600,
                  "%d frames, %d Kpixels, %d ms of GUI work in 5 s" % (fr, kp, busy))
        shot("07-final", W, H)

        # ---- 6. the last window closes at 1920x1080: the console gets its own mode back
        if modeset:
            p0 = len(ser.text())
            shell("mode 1920x1080", r"\[gui\] display mode 1920x1080", 40, p0)
        p0 = len(ser.text())
        shell("ps")
        time.sleep(1.5)
        pids = re.findall(r"^\s+(\d+)\s+\d+\s+\d+\s+\d+\s+(?:display|gclock)\.exe", ser.text()[p0:], re.M)
        for pid in pids:
            shell("kill " + pid)
            time.sleep(1)
        m, _ = ser.wait_re(r"\[gui\] desktop off, back to the console", 30, p0)
        check("all windows closed (%d programs ended): the desktop gives the screen back" % len(pids), m is not None)
        if modeset:
            mb = re.search(r"\[gui\] display %s back to the console's (\d+)x(\d+)" % re.escape(dname), ser.text()[p0:])
            check("the firmware's mode is set again for the text console", mb is not None, mb.group(0) if mb else "")
        shell("ver")
        time.sleep(1.5)
        cw, ch = (1280, 800) if a.adapter != "gop" else (W, H)
        ok = shot("08-console-again", cw, ch)
        check("text console back on screen (%dx%d, text drawn)" % (cw, ch),
              ok and gt.near(d.pixel(cw - 4, ch - 4), (0x2A, 0x1C, 0x14), 12) and
              any(sum(d.pixel(x, y)) > 500 for y in range(0, ch, 4) for x in range(0, 300, 2)),
              "screendump %dx%d" % (d.shot[0], d.shot[1]))
        p0 = len(ser.text())
        shell("shutdown")
        try:
            rc = qemu.wait(timeout=min(60, left()))
            check("shutdown powers off", rc == 0)
        except subprocess.TimeoutExpired:
            check("shutdown powers off", False)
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
    print("== %s: %d passed, %d failed" % (a.adapter, results.count(True), results.count(False)))
    return 0 if results and all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
