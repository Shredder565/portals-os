#!/usr/bin/env python3
"""uac-test.py - the User Account Control prompt of Portals Core in QEMU.

The image's STARTUP.TXT makes a standard user (alice) and a second
administrator (boss), starts uacdemo.exe twice in the background - once with
the filtered administrator token, once as alice - and opens the desktop.
uacdemo asks for elevation (ShellExecuteEx "runas", and a program whose
manifest says requireAdministrator); the kernel's prompt appears on the secure
desktop and this script answers it with the PS/2 mouse and keyboard:

  1. Yes (mouse)                      -> elevated.exe runs with the full token
  2. No (mouse)                       -> ERROR_CANCELLED, nothing runs
  3. the manifest program, key Y      -> runs elevated
  4. standard user: wrong password    -> ERROR_LOGON_FAILURE
  5. standard user: boss + password   -> runs elevated as boss

Screenshots: OUT/uac-1-consent.png, uac-2-credentials.png, uac-3-after.png.
Uses the Serial / Monitor / Desktop classes of tests/gui/gui-test.py (--gui).
"""
import argparse, importlib.util, os, re, subprocess, sys, tempfile, time


def main():
    ap = argparse.ArgumentParser()
    for n in ("img", "code", "vars", "log", "out", "gui"):
        ap.add_argument("--" + n, required=True)
    ap.add_argument("--timeout", type=int, default=900)
    a = ap.parse_args()
    spec = importlib.util.spec_from_file_location("guitest", a.gui)
    g = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(g)

    tmp = tempfile.mkdtemp(prefix="portals-uac-")
    ser_path, mon_path = os.path.join(tmp, "serial.sock"), os.path.join(tmp, "monitor.sock")
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", "-smp", "2", *accel,
           "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
           "-drive", "if=pflash,format=raw,file=" + a.vars,
           "-drive", "format=raw,file=" + a.img, "-snapshot",
           "-net", "none", "-display", "none", "-no-reboot",
           "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_path, "-serial", "chardev:ser0",
           "-monitor", "unix:%s,server=on,wait=off" % mon_path]
    qemu = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    results = []
    deadline = time.time() + a.timeout

    def check(name, ok, detail=""):
        print("%s %s%s" % ("PASS" if ok else "FAIL", name, (" (" + detail + ")") if detail else ""), flush=True)
        results.append(bool(ok))
        return ok

    def left(t):
        return max(1, min(t, deadline - time.time()))

    PROMPT = (r"\[gui\] UAC: consent prompt for (\S+) on the secure desktop \(([^)]*)\) at (\d+),(\d+) (\d+)x(\d+) "
              r"yes=(\d+),(\d+) no=(\d+),(\d+) user=(\d+),(\d+) password=(\d+),(\d+)")
    try:
        ser = g.Serial(ser_path, a.log)
        mon = g.Monitor(mon_path)
        d = g.Desktop(mon, tmp, a.out)
        pos = 0

        def prompt(what, kind):
            nonlocal pos
            m, pos = ser.wait_re(PROMPT, left(240), pos)
            ok = m is not None and m.group(1) == what and kind in m.group(2)
            check("the prompt for %s appears on the secure desktop (%s)" % (what, kind), ok, m.group(0)[:70] if m and not ok else "")
            if not m:
                raise RuntimeError("no prompt")
            time.sleep(1.5)
            return [int(x) for x in m.groups()[2:]]

        def typed(text):
            names = {"#": "shift-3", "-": "minus", " ": "spc"}
            for ch in text:
                if ch.isalpha() and ch.isupper():
                    d.key("shift-" + ch.lower())
                else:
                    d.key(names.get(ch, ch))

        m, pos0 = ser.wait_re(r"\[gui\] desktop ready", left(300))
        if not check("the desktop starts", m is not None):
            raise RuntimeError("no desktop")
        check("accounts made at start-up (shell: users add / addadmin)", ser.text().count("The account was created.") == 2)
        time.sleep(2)
        d.home()
        d.move(200, 200)
        d.screenshot("uac-0-desktop")
        wall = d.pixel(20, 20)

        # 1. consent: Yes with the mouse
        bx, by, bw, bh, yx, yy, nx, ny, ux, uy, px, py = prompt("elevated.exe", "Yes/No")
        d.screenshot("uac-1-consent")
        dim = d.pixel(20, 20)
        check("the desktop behind the prompt is dimmed", sum(dim) < sum(wall) and max(dim) < 40, "%s -> %s" % (wall, dim))
        check("the prompt is drawn: title band, dialog face, Yes button", g.near(d.pixel(bx + bw // 2, by + 20), (0xE8, 0x73, 0x1A), 40) and
              g.near(d.pixel(bx + 12, by + bh - 80), (0xF6, 0xF1, 0xEC), 30) and g.near(d.pixel(yx - 40, yy), (0xE8, 0x73, 0x1A), 40),
              "%s %s %s" % (d.pixel(bx + bw // 2, by + 20), d.pixel(bx + 12, by + bh - 80), d.pixel(yx - 40, yy)))
        check("nothing ran before the answer", "tag=yes1" not in ser.text())
        d.click(yx, yy)
        m, _ = ser.wait_re(r"RESULT elevated tag=yes1 user=User elevated=1 type=2 il=0x3000", left(60), pos)
        check("Yes: the program runs with the full administrator token (High integrity)", m is not None)
        m, _ = ser.wait_re(r"uacdemo: step 1 ok=1 error=0 exit=0", left(30), pos)
        check("ShellExecuteEx(\"runas\") succeeded", m is not None)

        # 2. consent: No
        bx, by, bw, bh, yx, yy, nx, ny, ux, uy, px, py = prompt("elevated.exe", "Yes/No")
        d.click(nx, ny)
        m, _ = ser.wait_re(r"uacdemo: step 2 ok=0 error=1223", left(60), pos)
        check("No: ShellExecuteEx fails with ERROR_CANCELLED", m is not None)
        check("No: the program did not run", "tag=no1" not in ser.text())

        # 3. a program whose manifest asks for an administrator; answered with the keyboard
        prompt("needadmin.exe", "Yes/No")
        d.key("y")
        m, _ = ser.wait_re(r"RESULT elevated tag=manifest1 user=User elevated=1", left(60), pos)
        check("requestedExecutionLevel=requireAdministrator: prompt, then elevated (key Y)", m is not None)
        m, _ = ser.wait_re(r"uacdemo: step 3 ok=1", left(30), pos)
        for _ in range(12):                                # until the desktop is drawn again (a busy host is slow)
            time.sleep(1)
            d.screenshot("uac-3-after")
            if g.near(d.pixel(20, 20), wall, 12):
                break
        check("the desktop is back after the prompt", g.near(d.pixel(20, 20), wall, 12), "%s" % (d.pixel(20, 20),))

        # 4. a standard user: an administrator's name and password; first a wrong one
        bx, by, bw, bh, yx, yy, nx, ny, ux, uy, px, py = prompt("elevated.exe", "administrator credentials")
        typed("boss")
        d.key("tab")
        typed("guess")
        time.sleep(0.5)
        d.screenshot("uac-2-credentials")
        check("the credential prompt shows the name and hides the password", g.near(d.pixel(bx + bw // 2, by + 20), (0xE8, 0x73, 0x1A), 40) and
              g.near(d.pixel(ux + 150, uy), (0xFF, 0xFF, 0xFF), 10))
        d.key("ret")
        m, _ = ser.wait_re(r"uacdemo: step 4 ok=0 error=1326", left(60), pos)
        check("a wrong password: ERROR_LOGON_FAILURE, nothing runs", m is not None and "tag=cred1" not in ser.text())

        # 5. the right one (the fields picked with the mouse)
        bx, by, bw, bh, yx, yy, nx, ny, ux, uy, px, py = prompt("elevated.exe", "administrator credentials")
        d.click(ux, uy)
        typed("boss")
        d.click(px, py)
        typed("Boss#2026")
        d.click(yx, yy)
        m, _ = ser.wait_re(r"RESULT elevated tag=cred2 user=boss elevated=1 type=2 il=0x3000", left(60), pos)
        check("the right password: the program runs elevated as that administrator", m is not None)
        m, _ = ser.wait_re(r"RESULT uacdemo done", left(30), pos)
        check("the password never reaches the log", "Boss#2026" not in ser.text().split("desktop ready")[-1])
        log = ser.text()
        check("the kernel logged each decision ([security] elevation: ...)", log.count("[security] elevation:") == 5 and "refused" in log and "logon failed" in log)
    except Exception as e:
        check("UAC test run", False, str(e))
    finally:
        try:
            mon.cmd("quit")
        except Exception:
            pass
        try:
            qemu.wait(timeout=10)
        except Exception:
            qemu.kill()
    n = len(results)
    print("== UAC: %d of %d checks passed (screenshots in %s)" % (sum(results), n, a.out))
    sys.exit(0 if results and all(results) else 1)


if __name__ == "__main__":
    main()
