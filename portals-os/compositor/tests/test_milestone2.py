#!/usr/bin/env python3
"""Milestone 2 tests for portals-compositor (run by test_compositor.py).

Lock screen (ext-session-lock, portals-lock with a fake libpam, the
"locked" cover when the locker dies, logind signals over a private D-Bus),
idle (ext-idle-notify timings, screen off, lock after, idle-inhibit),
display settings (wlr-output-management through wlr-randr and the control
socket, saved to compositor.conf), gamma / night light, pointer constraints
and relative motion, keyboard-shortcuts-inhibit, virtual keyboard/pointer.
Screenshots of the lock screen go to tests/screens/.
"""
import os
import shutil
import subprocess
import sys
import threading
import time

if hasattr(sys.modules.get("__main__"), "Session"):
    tc = sys.modules["__main__"]
else:  # run on its own
    import test_compositor as tc

Session, Fail, check, near, rss_kb = tc.Session, tc.Fail, tc.check, tc.near, tc.rss_kb
W, H, PANEL, T = tc.W, tc.H, tc.PANEL, tc.T
COVER = "#1A110B"


class Lines:
    """A client whose output lines are collected in the background."""

    def __init__(self, s, *args):
        self.proc = s.client(*args)
        self.lines = []
        self.thread = threading.Thread(target=self._read, daemon=True)
        self.thread.start()

    def _read(self):
        for line in self.proc.stdout:
            self.lines.append(line.rstrip("\n"))

    def wait_for(self, prefix, timeout=5.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            for line in self.lines:
                if line.startswith(prefix):
                    return line
            if self.proc.poll() is not None and not self.thread.is_alive():
                break
            time.sleep(0.03)
        raise Fail("no '%s' from %s; got %s" % (prefix, self.proc.args[1:], self.lines))

    def has(self, prefix):
        return any(line.startswith(prefix) for line in self.lines)


def outputs(s):
    res = {}
    for line in s.msg("outputs").splitlines():
        if "\t" in line:
            d = dict(kv.split("=", 1) for kv in line.split("\t"))
            res[d["name"]] = d
    return res


def lockstate(s):
    return s.msg("lockstate").splitlines()[0]


def wait_state(s, want, timeout=6.0):
    s.wait("lock state %s" % want, lambda: lockstate(s) == want, timeout)


def find_procs(needle):
    return tc.find_procs(needle)


# ------------------------------------------------------------------ lock --

def lock_test(build):
    print("lock screen (ext-session-lock)")
    client = os.path.join(build, "pc-test-client")
    lock = os.path.join(build, "lockscreen", "portals-lock")
    pamlog = "/tmp/pc-lock-pam-%d.log" % os.getpid()
    if os.path.exists(pamlog):
        os.unlink(pamlog)
    # portals-lock is started by the compositor and inherits this environment:
    # the real PAM code runs against the fake libpam
    s = Session(build, "lock_command = %s\nlock_restart = no\n"
                "screen_off_after = 0\nlock_after = 0\n" % lock, name="lock", env={
                    "LD_LIBRARY_PATH": os.path.join(build, "tests", "fakepam"),
                    "PORTALS_FAKEPAM_PASSWORD": "hunter2",
                    "PORTALS_FAKEPAM_LOG": pamlog,
                })
    report = {}
    try:
        s.client("panel", "--height", str(PANEL))
        s.wait("taskbar", lambda: "usable=0,0,%d,%d" % (W, H - PANEL) in s.msg("outputs"))
        win = s.client("window", "--title", "Secret document", "--size", "640x400",
                       "--color", "3f5a6b")
        w = s.wait("window", lambda: s.window("Secret document"))
        inside = (w["x"] + 300, w["y"] + 200)
        on_panel = (W // 2 + 100, H - PANEL // 2)

        locker = Lines(s, "lock", "--color", "3a2a20")
        locker.wait_for("locked")
        check(lockstate(s) == "locked", "a lock client locks the session")
        p = s.shot("11-lock-protocol.png", inside, on_panel, (5, 5))
        check(all(near(c, "#3A2A20") for c in p.values()),
              "the screenshot shows only the lock surface (window, taskbar hidden): %s" % p)
        r = subprocess.run([client, "lock"], env=s.env, capture_output=True, text=True,
                           timeout=10)
        check("finished" in r.stdout and "locked" not in r.stdout.replace("finished", ""),
              "a second lock client is refused")
        check(s.msg("key", "super+d").startswith("not-handled"), "shortcuts are off while locked")
        check(s.window("Secret document")["minimized"] == 0, "... and did nothing to the desktop")

        locker.proc.kill()
        locker.proc.wait(timeout=5)
        wait_state(s, "locked-no-locker")
        print("  ok  the lock client was killed: the session stays locked")
        p = s.shot("12-locker-died.png", inside, on_panel, (5, 5), (W - 5, H - 5))
        check(all(near(c, COVER) for c in p.values()),
              "a solid locked screen, nothing of the desktop: %s" % p)

        # a click brings the real lock screen (lock_command) back
        s.msg("click", "100", "100")
        wait_state(s, "locked")
        print("  ok  a click starts the lock screen (portals-lock) again")
        time.sleep(0.4)
        pids = find_procs(lock)  # the program (and the sh -c that started it)
        if pids:
            report["lock_rss_kb"] = max(rss_kb(p) for p in pids)
        report["locked_comp_rss_kb"] = rss_kb(s.comp.pid)
        p = s.shot("13-lock-screen.png", inside, (W // 2, 20))
        check(not near(p[inside], "#3F5A6B", 20), "the lock screen covers the window")
        s.run_client("vkbd", "key", "space")
        time.sleep(0.3)
        s.shot("14-lock-password.png")
        s.run_client("vkbd", "type", "wrong\n")
        s.wait("wrong password checked", lambda: os.path.exists(pamlog) and
               "result=fail" in open(pamlog).read(), timeout=8)
        time.sleep(1.8)  # the minimum delay after a wrong password
        check(lockstate(s) == "locked", "a wrong password keeps it locked")
        s.shot("15-lock-wrong-password.png")
        s.run_client("vkbd", "type", "hunter2\n")
        wait_state(s, "unlocked", timeout=8)
        log = open(pamlog).read()
        check("start service=portals-lock" in log and "result=ok" in log,
              "the right password unlocks, through PAM service portals-lock")
        p = s.shot("16-unlocked.png", inside)
        check(near(p[inside], "#3F5A6B"), "the desktop is back after unlocking")
        s.wait("lock screen exited", lambda: not find_procs(lock))
        print("  ok  portals-lock exits after unlocking")

        # Win+L locks too
        check(s.msg("key", "super+l").startswith("handled"), "Win+L locks")
        wait_state(s, "locked")
        time.sleep(0.6)  # the lock screen maps its surfaces
        s.run_client("vkbd", "type", "hunter2\n")
        wait_state(s, "unlocked", timeout=8)
        print("  ok  ... and the password unlocks again")
        win.terminate()
    finally:
        s.stop()
        if os.path.exists(pamlog):
            os.unlink(pamlog)
    return report


def pam_unit_test(build):
    print("PAM code of portals-lock (fake libpam; test seam)")
    tool = os.path.join(build, "lockscreen", "pc-lock-auth-test")
    fake = os.path.join(build, "tests", "fakepam")
    env = dict(os.environ, LD_LIBRARY_PATH=fake, PORTALS_FAKEPAM_PASSWORD="s3cret")
    env.pop("PORTALS_LOCK_TEST_PASSWORD", None)
    log = "/tmp/pc-fakepam-%d.log" % os.getpid()
    env["PORTALS_FAKEPAM_LOG"] = log
    try:
        r = subprocess.run([tool, "alice"], input="s3cret\n", env=env, capture_output=True,
                           text=True, timeout=10)
        check(r.returncode == 0 and r.stdout.strip() == "ok", "the right password: ok")
        r = subprocess.run([tool, "alice"], input="nope\n", env=env, capture_output=True,
                           text=True, timeout=10)
        check(r.returncode == 1 and r.stdout.startswith("wrong"), "a wrong one: %s" % r.stdout.strip())
        text = open(log).read()
        check("start service=portals-lock user=alice" in text and "setcred" in text,
              "service portals-lock, the user, credentials refreshed on success")
        env2 = dict(os.environ, PORTALS_LOCK_TEST_PASSWORD="abc")
        r = subprocess.run([tool, "bob"], input="abc\n", env=env2, capture_output=True,
                           text=True, timeout=10)
        check(r.stdout.strip() == "ok", "test builds: PORTALS_LOCK_TEST_PASSWORD replaces PAM")
    finally:
        if os.path.exists(log):
            os.unlink(log)


def logind_test(build):
    print("logind: loginctl lock-session, unlock, before suspend (private D-Bus)")
    if not shutil.which("dbus-daemon") or not shutil.which("gdbus"):
        print("  skip dbus-daemon or gdbus not installed")
        return
    bus = subprocess.Popen(["dbus-daemon", "--session", "--nofork", "--print-address=1"],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    addr = bus.stdout.readline().strip()
    client = os.path.join(build, "pc-test-client")
    s = None
    try:
        s = Session(build, "lock_command = %s lock --color 503020\nlock_restart = no\n"
                    "screen_off_after = 0\nlock_after = 0\n" % client, name="logind", env={
                        "DBUS_SESSION_BUS_ADDRESS": addr,
                        "PORTALS_COMPOSITOR_LOGIND_BUS": "session",
                        "PORTALS_COMPOSITOR_LOGIND_SESSION": "/org/freedesktop/login1/session/test",
                    })

        def emit(path, signal, *args):
            subprocess.run(["gdbus", "emit", "--session", "--object-path", path, "--signal",
                            signal] + list(args), env=s.env, check=True, timeout=10,
                           capture_output=True)
        emit("/org/freedesktop/login1/session/test", "org.freedesktop.login1.Session.Lock")
        wait_state(s, "locked")
        check(True, "Session.Lock (loginctl lock-session) locks and starts the lock screen")
        emit("/org/freedesktop/login1/session/test", "org.freedesktop.login1.Session.Unlock")
        time.sleep(0.3)
        check(lockstate(s) == "locked", "Session.Unlock does not end a lock the lock screen holds")
        for pid in find_procs("503020"):
            os.kill(pid, 9)
        wait_state(s, "locked-no-locker")
        emit("/org/freedesktop/login1/session/test", "org.freedesktop.login1.Session.Unlock")
        wait_state(s, "unlocked")
        print("  ok  ... but ends one nobody shows (the lock screen died)")
        emit("/org/freedesktop/login1", "org.freedesktop.login1.Manager.PrepareForSleep", "true")
        wait_state(s, "locked")
        print("  ok  PrepareForSleep(true) locks before suspend")
        check("about to suspend" in s.read_log(), "the compositor saw the suspend")
        s.stop()
        rc, s = s.exit_status, None
        check(rc == 0, "the compositor ends cleanly while locked (status %s)" % rc)
    finally:
        if s:
            for pid in find_procs("503020"):
                try:
                    os.kill(pid, 9)
                except OSError:
                    pass
            s.stop()
        bus.terminate()
        bus.wait(timeout=5)


# ------------------------------------------------------------------ idle --

def idle_test(build):
    print("idle: ext-idle-notify, screen off, lock after, idle-inhibit")
    client = os.path.join(build, "pc-test-client")
    s = Session(build, "screen_off_after = 2s\nlock_after = 3s\nlocked_screen_off_after = 1s\n"
                "lock_command = %s lock --color 402818\nlock_restart = no\n" % client,
                name="idle")
    try:
        watch = Lines(s, "idle", "--timeout-ms", "600")
        watch.wait_for("watching")
        idled = int(watch.wait_for("idled", timeout=3).split()[1])
        check(550 <= idled <= 1200, "ext-idle-notify: idle after %d ms (asked 600)" % idled)
        s.msg("pointer", "200", "200")
        resumed = watch.wait_for("resumed", timeout=3)
        check(True, "... and resumed on input (%s ms)" % resumed.split()[1])
        watch.proc.terminate()

        v = Lines(s, "window", "--title", "Video", "--inhibit-idle")
        v.wait_for("idle inhibited")
        s.wait("video window", lambda: s.window("Video"))
        s.msg("pointer", "210", "210")
        time.sleep(3.6)
        o = outputs(s)["HEADLESS-1"]
        check(o["power"] == "1" and lockstate(s) == "unlocked",
              "idle-inhibit (a video) keeps the screen on and unlocked")
        v.proc.terminate()
        v.proc.wait(timeout=5)
        t0 = time.time()
        s.wait("screen off", lambda: outputs(s)["HEADLESS-1"]["power"] == "0", timeout=4)
        off = time.time() - t0
        check(1.5 <= off <= 3.0, "the screen turns off %.1fs after the video ended (2s)" % off)
        wait_state(s, "locked", timeout=3)
        on = time.time() - t0
        check(2.5 <= on <= 4.0, "the session locks after %.1fs (3s)" % on)
        s.msg("pointer", "300", "300")
        s.wait("screen on", lambda: outputs(s)["HEADLESS-1"]["power"] == "1", timeout=2)
        print("  ok  input turns the screen back on (to the lock screen)")
        t1 = time.time()
        s.wait("locked screen off", lambda: outputs(s)["HEADLESS-1"]["power"] == "0", timeout=3)
        check(time.time() - t1 <= 2.0, "the lock screen turns the screen off after 1s")
    finally:
        for pid in find_procs("402818"):
            os.kill(pid, 9)
        s.stop()


# -------------------------------------------------------------- displays --

def display_test(build):
    print("display settings (wlr-output-management), gamma, night light")
    s = Session(build, "night_light = schedule\nnight_light_from = 21:00\n"
                "night_light_to = 07:00\n",
                name="display", outputs=2)
    try:
        randr = shutil.which("wlr-randr")
        conf = os.path.join(s.tmp, "config", "portals", "compositor.conf")
        if randr:
            r = subprocess.run([randr], env=s.env, capture_output=True, text=True, timeout=10)
            check("HEADLESS-1" in r.stdout and "HEADLESS-2" in r.stdout,
                  "wlr-randr lists both screens")
            r = subprocess.run([randr, "--output", "HEADLESS-1", "--custom-mode", "1600x900",
                                "--scale", "1.25"], env=s.env, capture_output=True, text=True,
                               timeout=10)
            check(r.returncode == 0, "wlr-randr changes mode and scale (%s)" % r.stderr.strip())
            o = outputs(s)["HEADLESS-1"]
            check(o["mode"] == "1600x900" and o["scale"] == "1.25" and o["w"] == "1280",
                  "screen 1 is 1600x900 at 125%% (%s)" % o)
            r = subprocess.run([randr, "--output", "HEADLESS-2", "--off"], env=s.env,
                               capture_output=True, text=True, timeout=10)
            o = outputs(s)
            check(o["HEADLESS-2"]["enabled"] == "0", "wlr-randr turns screen 2 off")
            r = subprocess.run([randr, "--output", "HEADLESS-2", "--on", "--pos", "0,900",
                                "--transform", "90"],
                               env=s.env, capture_output=True, text=True, timeout=10)
            o = outputs(s)["HEADLESS-2"]
            check(o["enabled"] == "1" and o["y"] == "900" and o["transform"] == "1",
                  "... and on again, below screen 1, rotated (%s)" % o)
        else:
            print("  skip wlr-randr not installed; using the control socket")
            s.msg("output", "HEADLESS-1", "mode", "1600x900")
            s.msg("output", "HEADLESS-1", "scale", "1.25")
        s.msg("output", "HEADLESS-1", "scale", "1.5")
        check(outputs(s)["HEADLESS-1"]["scale"] == "1.50", "msg output NAME scale works too")
        r = s.msg("output", "HEADLESS-1", "disable", check=False)
        if randr:
            check("error" not in r, "a screen can be turned off while another is on")
            s.msg("output", "HEADLESS-1", "enable")
        text = open(conf).read() if os.path.exists(conf) else ""
        check("output.HEADLESS-1.mode = 1600x900" in text and "output.HEADLESS-1.scale = 1.5" in text,
              "changes are saved to ~/.config/portals/compositor.conf")
        r = subprocess.run([os.path.join(build, "pc-test-client"), "gamma"], env=s.env,
                           capture_output=True, text=True, timeout=10)
        check(r.returncode == 0 and ("accepted" in r.stdout or "no gamma ramps" in r.stdout),
              "wlr-gamma-control answers (%s)" % r.stdout.strip())
        temps = {t: int(s.msg("nightlight", t).split("=")[1].split()[0])
                 for t in ("12:00", "21:15", "23:00", "03:00", "06:45", "07:00")}
        check(temps["12:00"] == 6500 and temps["23:00"] == 4500 and temps["03:00"] == 4500 and
              temps["07:00"] == 6500 and 4500 < temps["21:15"] < 6500 and
              4500 < temps["06:45"] < 6500,
              "night light schedule 21:00-07:00 with fades: %s" % temps)
        comp = os.path.join(build, "portals-compositor")
        env = dict(s.env, PORTALS_COMPOSITOR_PID=str(s.comp.pid))
        r = subprocess.run([comp, "config", "set", "night_light_temperature", "3800"], env=env,
                           capture_output=True, text=True, timeout=10)
        if r.returncode != 0:
            raise Fail("config set: %s %s" % (r.stdout, r.stderr))
        s.wait("night light re-read", lambda: "3800" in s.msg("nightlight", "23:00"))
        check("night_light_temperature = 3800" in open(conf).read(),
              "'portals-compositor config set night_light_temperature 3800' saves it and "
              "the running compositor takes it")
        r = subprocess.run([comp, "config", "set", "night_light", "purple"], env=env,
                           capture_output=True, text=True, timeout=10)
        check(r.returncode == 2, "a bad value is refused")
        text = open(conf).read()
    finally:
        s.stop()
    # the saved lines are read back at the next start
    saved = "\n".join(l for l in text.splitlines() if l.startswith("output.HEADLESS-1."))
    s = Session(build, saved, name="display2", outputs=1)
    try:
        o = outputs(s)["HEADLESS-1"]
        check(o["mode"] == "1600x900" and o["scale"] == "1.50",
              "the saved display settings apply at the next start (%s)" % saved.replace("\n", "; "))
    finally:
        s.stop()


# ----------------------------------------------------------- games input --

def games_test(build):
    print("games: pointer lock/confine, relative motion, shortcuts inhibit")
    client = os.path.join(build, "pc-test-client")
    s = Session(build, "lock_command = %s lock --unlock-after-ms 300\n"
                "screen_off_after = 0\nlock_after = 0\n" % client, name="games")
    try:
        g = Lines(s, "window", "--title", "Game", "--size", "600x400", "--lock-pointer")
        w = s.wait("game window", lambda: s.window("Game"))
        cx, cy = w["x"] + 300, w["y"] + 200
        s.msg("pointer", str(cx), str(cy))
        g.wait_for("pointer locked")
        print("  ok  the game locks the pointer when it gets it")
        s.run_client("vpointer", "50", "30")
        g.wait_for("relative 50 30")
        cur = dict(kv.split("=") for kv in s.msg("cursor").split()[0:2])
        check((int(cur["x"]), int(cur["y"])) == (cx, cy),
              "the pointer stays put while the game reads relative motion (50,30)")
        g.proc.terminate()
        g.proc.wait(timeout=5)
        s.wait("game closed", lambda: not s.window("Game"))

        c = Lines(s, "window", "--title", "Confined", "--size", "600x400", "--confine-pointer")
        w = s.wait("confined window", lambda: s.window("Confined"))
        s.msg("pointer", str(w["x"] + 300), str(w["y"] + 200))
        c.wait_for("pointer confined")
        s.run_client("vpointer", "-2000", "0", "--steps", "4")
        cur = dict(kv.split("=") for kv in s.msg("cursor").split()[0:2])
        check(w["x"] <= int(cur["x"]) < w["x"] + 600,
              "a confined pointer stays inside the window (x=%s, window %d..%d)" %
              (cur["x"], w["x"], w["x"] + 600))
        c.proc.terminate()
        c.proc.wait(timeout=5)
        s.wait("closed", lambda: not s.window("Confined"))

        k = Lines(s, "window", "--title", "VM", "--inhibit-shortcuts")
        s.wait("vm window", lambda: s.window("VM"))
        k.wait_for("inhibit active")
        s.run_client("vkbd", "key", "super+d")
        time.sleep(0.2)
        check(s.window("VM")["minimized"] == 0, "Win+D goes to the program holding the shortcuts")
        check(s.msg("key", "super+d").startswith("not-handled"), "... also from the control socket")
        check(s.msg("key", "super+l").startswith("handled"), "Win+L still locks")
        wait_state(s, "unlocked", timeout=5)
        k.proc.terminate()
        k.proc.wait(timeout=5)
        s.wait("closed", lambda: not s.window("VM"))
        n = s.client("window", "--title", "Normal")
        s.wait("normal window", lambda: s.window("Normal"))
        s.run_client("vkbd", "key", "super+d")
        s.wait("Win+D minimises", lambda: s.window("Normal")["minimized"] == 1)
        print("  ok  without the inhibitor Win+D (virtual keyboard) shows the desktop")
        n.terminate()
    finally:
        s.stop()


def globals_test(build):
    print("protocols offered")
    info = shutil.which("wayland-info")
    if not info:
        print("  skip wayland-info not installed")
        return
    s = Session(build, "", name="globals")
    try:
        r = subprocess.run([info], env=s.env, capture_output=True, text=True, timeout=10)
        want = ["ext_session_lock_manager_v1", "ext_idle_notifier_v1", "zwlr_output_manager_v1",
                "zwlr_output_power_manager_v1", "zwlr_gamma_control_manager_v1",
                "zwp_pointer_constraints_v1", "zwp_relative_pointer_manager_v1",
                "zwp_keyboard_shortcuts_inhibit_manager_v1", "zwp_text_input_manager_v3",
                "zwp_input_method_manager_v2", "zwp_pointer_gestures_v1",
                "wp_tearing_control_manager_v1", "zxdg_exporter_v2", "zxdg_importer_v2",
                "zwlr_virtual_pointer_manager_v1", "zwp_virtual_keyboard_manager_v1"]
        missing = [x for x in want if x not in r.stdout]
        check(not missing, "all milestone-2 protocols are offered (missing: %s)" % missing)
    finally:
        s.stop()


TESTS = (pam_unit_test, lock_test, logind_test, idle_test, display_test, games_test,
         globals_test)

if __name__ == "__main__":
    build = os.path.abspath(sys.argv[1])
    os.makedirs(tc.SCREENS, exist_ok=True)
    only = sys.argv[2:]
    rc = 0
    for t in TESTS:
        if only and t.__name__ not in only:
            continue
        try:
            print(t(build) or "")
        except Fail as e:
            print("FAIL: %s" % e)
            rc = 1
            break
    sys.exit(rc)
