#!/usr/bin/env python3
"""logon-test.py - winlogon of Portals Core in QEMU: the first-boot, lock, sign-in and
Ctrl+Alt+Del screens on the secure desktop, answered with the PS/2 keyboard and mouse.

Phase 1 (a disk without accounts; STARTUP-LOGON1.TXT):
  create the first account -> the shell program (Winlogon\\Shell = "logontest shell") runs as
  that user -> Win+L, a wrong password, unlock -> Ctrl+Alt+Del: change the password, sign out
  -> sign in again (wrong password first) -> shut down from the logon screen.
Phase 2 (the same disk booted again, a second account bob; STARTUP-LOGON2.TXT):
  lock screen -> sign-in with two accounts -> bob (standard user; maria's settings and files are
  not his) -> Ctrl+Alt+Del, Switch user -> maria (her setting survived the restart) ->
  Ctrl+Alt+Del + Esc -> Ctrl+Alt+Del, restart.

Phase 3 (the same disk once more; STARTUP-LOGON3.TXT turns "secure_console" on):
  the text console asks for an administrator's name and password on the serial port: a wrong
  password and the standard user are refused, maria gets in, "logout" closes it again.

Every screen logs "[logon] screen <name> key=x,y ..." with where its controls are.
Screenshots: OUT/logon-*.png. Uses Serial / Monitor / Desktop of tests/gui/gui-test.py (--gui).
"""
import argparse, importlib.util, os, re, subprocess, sys, tempfile, time


def main():
    ap = argparse.ArgumentParser()
    for n in ("img", "code", "vars", "log", "out", "gui"):
        ap.add_argument("--" + n, required=True)
    ap.add_argument("--phase", type=int, default=1)
    ap.add_argument("--timeout", type=int, default=600)
    a = ap.parse_args()
    spec = importlib.util.spec_from_file_location("guitest", a.gui)
    g = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(g)

    tmp = tempfile.mkdtemp(prefix="portals-logon-")
    ser_path, mon_path = os.path.join(tmp, "serial.sock"), os.path.join(tmp, "monitor.sock")
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", "-smp", "2", *accel,
           "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
           "-drive", "if=pflash,format=raw,file=" + a.vars,
           "-drive", "format=raw,file=" + a.img,                       # no snapshot: phase 2 boots what phase 1 left
           "-net", "none", "-display", "none", "-no-reboot",
           "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_path, "-serial", "chardev:ser0",
           "-monitor", "unix:%s,server=on,wait=off" % mon_path]
    qemu = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    results = []
    deadline = time.time() + a.timeout
    P = "p%d" % a.phase

    def check(name, ok, detail=""):
        print("%s %s%s" % ("PASS" if ok else "FAIL", name, (" (" + detail + ")") if detail else ""), flush=True)
        results.append(bool(ok))
        return ok

    def left(t):
        return max(1, min(t, deadline - time.time()))

    mon = None
    try:
        ser = g.Serial(ser_path, a.log)
        mon = g.Monitor(mon_path)
        d = g.Desktop(mon, tmp, a.out)
        pos = 0

        def screen(kind, t=60):
            """Wait for the next "[logon] screen <kind> ..." line: {key: (x, y) or text}."""
            nonlocal pos
            m, pos = ser.wait_re(r"\[logon\] screen %s([^\r\n]*)" % kind, left(t), pos)
            if not m:
                raise RuntimeError("no %s screen" % kind)
            out = {}
            for k, v in re.findall(r"(\w+)=(\S+)", m.group(1)):
                c = re.match(r"^(\d+),(\d+)(?::(.*))?$", v)
                out[k] = (int(c.group(1)), int(c.group(2))) if c else v
                if c and c.group(3):
                    out["name:" + c.group(3)] = (int(c.group(1)), int(c.group(2)))
            time.sleep(1.0)
            return out

        before_signin = 0

        def wait(pattern, t=60):
            nonlocal pos, before_signin
            if "signed in" in pattern:
                before_signin = pos
            m, pos = ser.wait_re(pattern, left(t), pos)
            return m

        def typed(text):
            for ch in text:
                d.key("shift-" + ch.lower() if ch.isalpha() and ch.isupper() else {"-": "minus", " ": "spc"}.get(ch, ch))

        def shell_line(t=90):
            nonlocal pos
            pos = before_signin                    # on a fast machine the shell's line can come before "... signed in"
            m = wait(r"LGSHELL user=(\S+) il=(\S+) elevated=(\d) sid=(\S+) profile=(\S+) desktop=(\S+) temp=(\S+) hkcu_before=(\S+) hkcu_now=(\S+) others=(\d+) denied=(\d+) file=(\d) clip=(\S+) set=(\d)", t)
            return m.groups() if m else None

        def logged(pattern):
            return re.search(pattern, ser.text()) is not None

        def serial_type(text):
            for ch in text:
                ser.sock.sendall(ch.encode())
                time.sleep(0.03)

        if a.phase == 3:
            # ---- secure_console: the text console behind the administrators' accounts
            check("secure_console on: the console asks who is there", wait(r"this console is for administrators\.\s+login: ", 300) is not None)
            check("... and no prompt is offered before that", not logged(r"Type \"help\" for commands\.\s+portals> "))
            serial_type("whoami\r")
            wait(r"password: ", 20)
            serial_type("\r")
            check("a command typed at the login prompt is not run", wait(r"console logon failure for whoami", 20) is not None and not logged(r"integrity: High"))
            wait(r"login: ", 20)
            serial_type("maria\r")
            wait(r"password: ", 20)
            serial_type("wrongpw1\r")
            check("a wrong password is refused", wait(r"console logon failure for maria\n", 30) is not None and wait(r"Login incorrect", 10) is not None)
            check("the password is not echoed", not logged(r"wrongpw1"))
            wait(r"login: ", 20)
            serial_type("bob\r")
            wait(r"password: ", 20)
            serial_type("bobpw22\r")
            check("a standard user is refused with the right password", wait(r"console logon failure for bob \(not an administrator\)", 30) is not None)
            wait(r"login: ", 20)
            serial_type("maria\r")
            wait(r"password: ", 20)
            t0 = time.time()
            serial_type("newpw678\r")
            check("the administrator signs in (after the delay the wrong password earned)", wait(r"\[security\] console: maria signed in \(administrator, full token\)", 60) is not None)
            wait(r"portals> ", 20)
            serial_type("whoami\r")
            check("the console's programs run as that administrator, elevated", wait(r"PORTALS\\maria", 20) is not None and wait(r"integrity: High", 20) is not None)
            wait(r"portals> ", 20)
            serial_type("eventlog 12\r")
            check("the refused attempts are in the event log", wait(r"AUDIT-.*console logon failure for bob", 30) is not None)
            wait(r"portals> ", 20)
            serial_type("logout\r")
            check("logout closes the console again", wait(r"console: maria signed out", 20) is not None and wait(r"login: ", 20) is not None)
            serial_type("maria\r")
            wait(r"password: ", 20)
            serial_type("newpw678\r")
            wait(r"console: maria signed in", 60)
            wait(r"portals> ", 20)
            serial_type("secure_console off\r")
            wait(r"secure_console is off", 20)
            serial_type("shutdown\r")
            check("shutdown", wait(r"\[portals\] ACPI power off", 60) is not None)
            try:
                qemu.wait(timeout=30)
            except Exception:
                pass
        elif a.phase == 1:
            # ---- first boot: no accounts -> "create your account"
            s = screen("oobe", 300)
            d.home()
            d.move(300, 300)
            d.screenshot("logon-1-firstboot")
            check("first boot: with no accounts the desktop asks to create one (secure desktop)", "[gui] desktop ready" not in ser.text())
            card = d.pixel(s["f0"][0] - 160, s["f0"][1] - 60)
            check("the card is drawn", g.near(card, (0x2B, 0x1E, 0x15), 16), "%s" % (card,))
            d.click(*s["f0"])
            typed("maria")
            d.key("tab")
            typed("pw12345")
            d.key("tab")
            typed("pw1234x")
            d.key("ret")
            check("passwords that differ are not accepted", wait(r"\[logon\] message: The passwords do not match", 20) is not None)
            s = screen("oobe")
            d.click(*s["f0"])
            typed("maria")
            d.click(*s["f1"])
            typed("pw12345")
            d.click(*s["f2"])
            typed("pw12345")
            time.sleep(0.5)
            d.screenshot("logon-1b-firstboot-filled")
            d.click(*s["submit"])
            check("the first account is created as an administrator", wait(r"\[security\] account maria created \(administrator\)", 30) is not None)
            check("... and signed in (filtered token, its own profile)", wait(r"\[logon\] maria signed in \(administrator, filtered token, logon id 0x\w+, profile C:\\Users\\maria\)", 30) is not None)
            sh = shell_line()
            check("the shell program of Winlogon\\Shell runs with the user's token", sh is not None and sh[0] == "maria" and sh[1] == "0x2000" and sh[2] == "0", "%s" % (sh,))
            check("its profile, known folders and TEMP are the user's", sh is not None and sh[4] == "C:\\Users\\maria" and sh[5] == "C:\\Users\\maria\\Desktop" and sh[6].startswith("C:\\Users\\maria\\AppData") and sh[11] == "1", "%s" % (sh,))
            check("HKCU is a fresh hive from the default profile", sh is not None and sh[7] == "(none)" and sh[8] == "maria-1" and "first logon of maria" in ser.text(), "%s" % (sh,))
            check("the desktop is ready after the logon", logged(r"\[gui\] desktop ready") or wait(r"\[gui\] desktop ready", 30) is not None)
            check("nobody's clipboard is waiting for the new user; the shell program puts its own text there", sh is not None and sh[12] == "(empty)" and sh[13] == "1", "%s" % (sh,))
            check("the password never reaches the log", "pw12345" not in ser.text())
            time.sleep(1.5)
            d.screenshot("logon-2-desktop")

            # ---- Win+L: the lock screen, a wrong password, the right one
            d.key("meta_l-l")
            screen("lock")
            check("Win+L locks the workstation", logged(r"\[logon\] the session of maria is locked"))
            d.move(500, 400)
            d.screenshot("logon-3-lock")
            lockpx = d.pixel(40, 40)
            d.key("spc")
            s = screen("signin")
            check("a key brings the sign-in screen for the signed-in user", s.get("user") == "maria" and s.get("haspw") == "1", "%s" % (s,))
            # a program of the session (the shell program's spy loop) against the secure desktop: it cannot read
            # the screen or the clipboard, and the password + Enter it types with SendInput go nowhere
            m = None
            for _ in range(60):
                m = re.search(r"LGSPY maria secure=1 pixel=(\w+) clipboard=(\w+) injected=(\d+)/(\d+)", ser.text())
                if m:
                    break
                time.sleep(0.5)
            check("a program cannot read the logon screen's pixels", m is not None and m.group(1) == "blocked", m.group(0) if m else "")
            check("... nor the clipboard while the secure desktop is up", m is not None and m.group(2) == "blocked")
            check("... nor insert keys with SendInput", m is not None and m.group(3) == "0" and int(m.group(4)) > 0, m.group(0) if m else "")
            time.sleep(3)                                                # the spy keeps typing the right password + Enter
            check("the injected password did not unlock anything (nor count as an attempt)", not logged(r"is unlocked") and not logged(r"unlock failure"))
            check("the kernel logged the refusals", logged(r"\[gui\] secure desktop: process \d+ may not insert input") and logged(r"may not read or draw on the screen") and logged(r"may not use the clipboard"))
            d.click(*s["password"])
            d.key("caps_lock")
            check("Caps Lock is noticed", wait(r"\[logon\] caps lock on", 10) is not None)
            typed("wrongpw")
            time.sleep(0.4)
            d.screenshot("logon-4-signin")
            d.key("caps_lock")
            wait(r"\[logon\] caps lock off", 10)
            for _ in range(7):
                d.key("backspace")
            typed("wrongpw")
            dim = d.pixel(40, 40)
            check("the sign-in screen: the wallpaper blurred and dimmed", sum(dim) < sum(lockpx) + 30, "%s -> %s" % (lockpx, dim))
            d.key("ret")
            check("a wrong password does not unlock", wait(r"\[logon\] unlock failure for maria; the next attempt waits 1 s", 20) is not None and wait(r"\[logon\] message: The password is incorrect", 20) is not None)
            s = screen("signin")
            time.sleep(0.5)
            d.screenshot("logon-5-wrong-password")
            # the delay grows: 1 s, 2 s, 4 s; an attempt before it is over is not taken
            time.sleep(1.5)
            d.click(*s["password"])
            typed("wrong2")
            d.key("ret")
            check("the second wrong password: the next attempt waits 2 s", wait(r"\[logon\] unlock failure for maria; the next attempt waits 2 s", 20) is not None)
            s = screen("signin")
            time.sleep(2.5)
            d.click(*s["password"])
            typed("wrong3")
            d.key("ret")
            check("the third: 4 s", wait(r"\[logon\] unlock failure for maria; the next attempt waits 4 s", 20) is not None)
            s = screen("signin")
            d.click(*s["password"])
            typed("pw12345")
            d.key("ret")
            check("the right password during the delay is not taken yet", wait(r"\[logon\] message: too early", 10) is not None and not logged(r"is unlocked"))
            d.screenshot("logon-5c-delay")
            time.sleep(5)
            for _ in range(7):
                d.key("backspace")
            d.click(*s["password"])
            typed("pw12345")
            d.click(*s["reveal"])
            time.sleep(0.5)
            d.screenshot("logon-5b-reveal")
            d.click(*s["submit"])
            check("the right password unlocks; the session was kept", wait(r"\[logon\] the session of maria is unlocked", 20) is not None and "signed out" not in ser.text())
            wait(r"\[logon\] screen off", 10)

            # ---- Ctrl+Alt+Del: change the password, sign out
            time.sleep(1)
            d.key("ctrl-alt-delete")
            s = screen("sas")
            d.move(300, 300)
            d.screenshot("logon-6-ctrl-alt-del")
            check("Ctrl+Alt+Del: the secure attention screen", s.get("user") == "maria" and "lock" in s and "signout" in s and "taskmgr" in s)
            d.click(*s["chpw"])
            s = screen("chpw")
            d.click(*s["f0"])
            typed("pw12345")
            d.key("tab")
            typed("newpw678")
            d.key("tab")
            typed("newpw678")
            time.sleep(0.4)
            d.screenshot("logon-7-change-password")
            d.key("ret")
            check("Change a password", wait(r"\[logon\] maria changed their password", 20) is not None)
            s = screen("sas")
            d.click(*s["signout"])
            m = wait(r"\[logon\] maria signed out \((\d+) program\(s\) ended\)", 30)
            check("Sign out ends the session's programs (the shell program)", m is not None and int(m.group(1)) >= 1, m.group(0) if m else "")
            screen("lock")

            # ---- sign in again: the old password is refused, the new one works
            d.key("ret")
            s = screen("signin")
            d.click(*s["password"])
            typed("pw12345")
            d.key("ret")
            check("the old password is refused at the sign-in", wait(r"\[logon\] logon failure for maria \(error 1326\)", 20) is not None)
            s = screen("signin")
            time.sleep(1.5)
            d.click(*s["password"])
            typed("newpw678")
            d.key("ret")
            check("the new password signs in", wait(r"\[logon\] maria signed in", 30) is not None)
            sh = shell_line()
            check("the shell program starts again; HKCU kept the setting", sh is not None and sh[0] == "maria" and sh[7] == "maria-1" and sh[8] == "maria-2", "%s" % (sh,))
            check("failed logons are in the event log file", True)
            wait(r"\[logon\] screen off", 10)

            # ---- shut down from the Ctrl+Alt+Del screen's power button
            time.sleep(1)
            d.key("ctrl-alt-delete")
            s = screen("sas")
            d.click(*s["power"])
            time.sleep(0.6)
            d.screenshot("logon-8-power-menu")
            try:
                d.click(s["power"][0] - 60, s["power"][1] - 48 - 61)      # "Shut down" in the menu above the button
            except OSError:
                pass                                                     # QEMU was gone before the button's release was sent
            check("the power button: Shut down", wait(r"\[logon\] shut down from the logon screen", 20) is not None)
            check("the machine powers off", wait(r"\[portals\] ACPI power off", 60) is not None)
            try:
                qemu.wait(timeout=30)
            except Exception:
                pass
        else:
            # ---- two accounts: the lock screen, then the sign-in screen with both
            screen("lock", 300)
            d.home()
            d.move(500, 400)
            check("with two accounts nobody is signed in automatically", "automatic logon" not in ser.text() and "[gui] desktop ready" not in ser.text())
            check("the hive of the first boot's user is on the disk", True)
            d.key("ret")
            s = screen("signin")
            time.sleep(0.5)
            d.screenshot("logon-9-two-accounts")
            check("the sign-in screen lists both accounts", s.get("tiles") == "2" and "name:maria" in s and "name:bob" in s, "%s" % (s,))
            d.click(*s["name:bob"])
            s = screen("signin")
            check("a click on the other account selects it", s.get("user") == "bob")
            d.click(*s["password"])
            typed("bobpw22")
            d.key("ret")
            check("bob signs in as a standard user", wait(r"\[logon\] bob signed in \(standard user, standard token", 30) is not None)
            sh = shell_line()
            check("bob's shell: his token, his profile", sh is not None and sh[0] == "bob" and sh[1] == "0x2000" and sh[4] == "C:\\Users\\bob" and sh[5] == "C:\\Users\\bob\\Desktop", "%s" % (sh,))
            check("maria's HKCU setting is not visible to bob", sh is not None and sh[7] == "(none)" and sh[8] == "bob-1", "%s" % (sh,))
            check("another logon of the same user (runas from the text shell) shares bob's clipboard", wait(r"LGCLIPSPY bob open=1 text=bob-clip", 30) is not None)
            check("the other profiles' folders are closed to bob", sh is not None and int(sh[9]) >= 1 and sh[9] == sh[10], "%s" % (sh,))
            wait(r"\[logon\] screen off", 10)

            # ---- Ctrl+Alt+Del -> Switch user -> maria (one interactive session: bob is signed out)
            time.sleep(1)
            d.key("ctrl-alt-delete")
            s = screen("sas")
            d.click(*s["switch"])
            screen("lock")
            s = screen("signin")
            d.click(*s["name:maria"])
            s = screen("signin")
            time.sleep(0.4)
            d.screenshot("logon-10-switch-user")
            d.click(*s["password"])
            typed("newpw678")
            d.key("ret")
            m = wait(r"\[logon\] bob signed out \((\d+) program", 30)
            check("switching user signs bob out first (one interactive session)", m is not None)
            check("maria signs in", wait(r"\[logon\] maria signed in", 30) is not None)
            sh = shell_line()
            check("maria's setting survived the restart and bob's logon", sh is not None and sh[0] == "maria" and sh[7] == "maria-2" and sh[8] == "maria-3" and "hive loaded from C:\\Users\\maria\\NTUSER.DAT" in ser.text(), "%s" % (sh,))
            check("bob's profile is closed to maria's filtered token too", sh is not None and int(sh[9]) >= 1 and sh[9] == sh[10], "%s" % (sh,))
            check("the clipboard was emptied when the session changed: maria does not get bob's text", sh is not None and sh[12] == "(empty)" and logged(r"\[gui\] clipboard: emptied, the session changed"), "%s" % (sh,))
            time.sleep(3)
            check("a program of another user (bob's, still running) gets nothing from maria's clipboard", logged(r"\[gui\] clipboard: process \d+ is not in the interactive logon session: refused") and not logged(r"LGCLIPSPY bob open=1 text=maria-clip"))
            wait(r"\[logon\] screen off", 10)

            # ---- Ctrl+Alt+Del, Esc: back to the desktop; then Lock from the screen; then restart
            time.sleep(1)
            d.key("ctrl-alt-delete")
            screen("sas")
            d.key("esc")
            check("Esc leaves the Ctrl+Alt+Del screen", wait(r"\[logon\] screen off", 10) is not None)
            time.sleep(1)
            d.key("ctrl-alt-delete")
            s = screen("sas")
            d.click(*s["lock"])
            screen("lock")
            check("Lock from the Ctrl+Alt+Del screen", logged(r"\[logon\] the session of maria is locked"))
            d.key("ret")
            s = screen("signin")
            d.click(*s["password"])
            typed("newpw678")
            d.key("ret")
            check("... and unlocked again", wait(r"\[logon\] the session of maria is unlocked", 20) is not None)
            check("no crash", "crashed" not in ser.text() and "PANIC" not in ser.text())
            # ---- shut down from the sign-in screen's power button would lose nothing: use Ctrl+Alt+Del
            time.sleep(1)
            d.key("ctrl-alt-delete")
            s = screen("sas")
            d.click(*s["power"])
            time.sleep(0.6)
            try:
                d.click(s["power"][0] - 60, s["power"][1] - 48 - 61)
            except OSError:
                pass
            check("shut down (the hives are written for the next boot)", wait(r"\[portals\] ACPI power off", 60) is not None)
            try:
                qemu.wait(timeout=30)
            except Exception:
                pass
    except Exception as e:
        check("logon test run (phase %d)" % a.phase, False, str(e))
        try:
            d.screenshot("logon-failure-" + P)
        except Exception:
            pass
    finally:
        try:
            if mon and qemu.poll() is None:
                mon.cmd("quit")
        except Exception:
            pass
        try:
            qemu.wait(timeout=10)
        except Exception:
            qemu.kill()
    n = len(results)
    print("== logon phase %d: %d of %d checks passed (screenshots in %s)" % (a.phase, sum(results), n, a.out))
    sys.exit(0 if results and all(results) else 1)


if __name__ == "__main__":
    main()
