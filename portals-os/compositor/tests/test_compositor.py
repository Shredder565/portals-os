#!/usr/bin/env python3
"""End-to-end tests for portals-compositor on a virtual (headless) screen.

    python3 tests/test_compositor.py BUILD_DIR

BUILD_DIR holds portals-compositor and pc-test-client (meson build dir).
Needs only the Python standard library. Starts the compositor with a
1280x800 virtual screen, a stand-in taskbar (layer shell, 48px exclusive
zone) and test windows, drives it through its control socket and the
taskbar protocol, and saves screenshots to tests/screens/. Xwayland is tested
when Xwayland and xeyes (x11-apps) are installed. Everything started is
stopped at the end, also on failure.
"""
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SCREENS = os.path.join(HERE, "screens")
W, H, PANEL = 1280, 800, 48
T = 32  # title bar height

DARK = {"bar": "#33231A", "bar_inactive": "#2B1D14", "close": "#C42B1C"}


class Fail(Exception):
    pass


class Session:
    def __init__(self, build, extra_conf="", name="main", outputs=1, autostart=False, env=None):
        self.build = build
        self.procs = []
        self.tmp = tempfile.mkdtemp(prefix="pc-test-")
        os.chmod(self.tmp, 0o700)
        conf = os.path.join(self.tmp, "test.conf")
        with open(conf, "w") as f:
            f.write("output.HEADLESS-1.mode = %dx%d\nautostart =\n%s\n" % (W, H, extra_conf))
        self.ctl = os.path.join(self.tmp, "control")
        self.env = dict(os.environ)
        self.env.update({
            "XDG_RUNTIME_DIR": self.tmp,
            "WLR_BACKENDS": "headless",
            "WLR_RENDERER": "pixman",
            "WLR_HEADLESS_OUTPUTS": str(outputs),
            "WLR_LIBINPUT_NO_DEVICES": "1",
            "HOME": self.tmp,
            "XDG_CONFIG_HOME": os.path.join(self.tmp, "config"),
            "PORTALS_COMPOSITOR_CONTROL": self.ctl,
        })
        self.env.pop("WAYLAND_DISPLAY", None)
        self.env.pop("DISPLAY", None)
        self.env.update(env or {})
        self.log = open(os.path.join(self.tmp, "compositor-%s.log" % name), "w+")
        argv = [os.path.join(build, "portals-compositor"), "--config", conf]
        if not autostart:
            argv.append("--no-autostart")
        self.comp = subprocess.Popen(
            argv,
            env=self.env, stdout=self.log, stderr=subprocess.STDOUT)
        deadline = time.time() + 10
        while time.time() < deadline:
            if os.path.exists(self.ctl) and self.msg("ping", check=False).startswith("pong"):
                break
            if self.comp.poll() is not None:
                raise Fail("compositor exited at start:\n" + self.read_log())
            time.sleep(0.05)
        else:
            raise Fail("compositor did not start:\n" + self.read_log())
        sock = [n for n in os.listdir(self.tmp) if n.startswith("wayland-") and not n.endswith(".lock")]
        self.env["WAYLAND_DISPLAY"] = sock[0]
        # Xwayland's display (lazy start)
        log = self.read_log()
        if "DISPLAY=:" in log:
            self.env["DISPLAY"] = ":" + log.split("DISPLAY=:")[1].split()[0]

    def read_log(self):
        self.log.flush()
        self.log.seek(0)
        return self.log.read()

    def msg(self, *args, check=True):
        r = subprocess.run([os.path.join(self.build, "portals-compositor"), "msg"] + list(args),
                           env=self.env, capture_output=True, text=True, timeout=10)
        if check and r.returncode != 0:
            raise Fail("msg %s failed: %s %s" % (" ".join(args), r.stdout, r.stderr))
        return r.stdout

    def client(self, *args):
        p = subprocess.Popen([os.path.join(self.build, "pc-test-client")] + list(args),
                             env=self.env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             text=True)
        self.procs.append(p)
        return p

    def run_client(self, *args):
        r = subprocess.run([os.path.join(self.build, "pc-test-client")] + list(args),
                           env=self.env, capture_output=True, text=True, timeout=20)
        if r.returncode != 0:
            raise Fail("pc-test-client %s: %s %s" % (" ".join(args), r.stdout, r.stderr))
        return r.stdout

    def spawn(self, argv):
        p = subprocess.Popen(argv, env=self.env, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
        self.procs.append(p)
        return p

    def windows(self):
        out = []
        for line in self.msg("windows").splitlines():
            if "\t" not in line:
                continue
            d = dict(kv.split("=", 1) for kv in line.split("\t"))
            for k in ("x", "y", "w", "h", "focused", "maximized", "minimized", "ssd", "x11",
                      "fullscreen"):
                d[k] = int(d[k])
            out.append(d)
        return out

    def window(self, title):
        for w in self.windows():
            if w["title"] == title:
                return w
        return None

    def wait(self, what, cond, timeout=5.0):
        deadline = time.time() + timeout
        last = None
        while time.time() < deadline:
            try:
                last = cond()
                if last:
                    return last
            except (KeyError, TypeError):
                pass
            time.sleep(0.05)
        raise Fail("timed out waiting for %s; windows: %s" % (what, self.msg("windows")))

    def toplevels(self, *args):
        out = {}
        for line in self.run_client("toplevels", *args).splitlines():
            d = dict(kv.split("=", 1) for kv in line.split("\t"))
            out[d["title"]] = d
        return out

    def shot(self, name, *probes):
        path = os.path.join(SCREENS, name)
        args = ["shot", path]
        for p in probes:
            args += ["--probe", "%d,%d" % p]
        time.sleep(0.15)  # let the last frame land
        out = self.run_client(*args)
        res = {}
        for line in out.splitlines():
            if line.startswith("probe "):
                xy, color = line[6:].split()
                res[tuple(int(v) for v in xy.split(","))] = color
        return res

    def stop(self):
        for p in self.procs:
            if p.poll() is None:
                p.terminate()
        for p in self.procs:
            try:
                p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
        if self.comp.poll() is None:
            self.comp.send_signal(signal.SIGTERM)
            try:
                self.comp.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.comp.kill()
                self.comp.wait()
        self.exit_status = self.comp.returncode
        self.log.close()
        shutil.rmtree(self.tmp, ignore_errors=True)


def check(cond, what):
    if not cond:
        raise Fail(what)
    print("  ok  " + what)


def near(color, want, tol=6):
    a = [int(color[i:i + 2], 16) for i in (1, 3, 5)]
    b = [int(want[i:i + 2], 16) for i in (1, 3, 5)]
    return all(abs(x - y) <= tol for x, y in zip(a, b))


def rss_kb(pid):
    with open("/proc/%d/status" % pid) as f:
        for line in f:
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    return -1


def cpu_ticks(pid):
    with open("/proc/%d/stat" % pid) as f:
        fields = f.read().rsplit(")", 1)[1].split()
    return int(fields[11]) + int(fields[12])  # utime + stime


def main_tests(s):
    report = {}
    pid = s.comp.pid
    time.sleep(0.3)
    report["rss_start_kb"] = rss_kb(pid)

    print("screens and the taskbar (layer shell)")
    out = s.msg("outputs")
    check("w=%d\th=%d" % (W, H) in out, "virtual screen is %dx%d" % (W, H))
    panel = s.client("panel", "--height", str(PANEL))
    s.wait("taskbar exclusive zone",
           lambda: "usable=0,0,%d,%d" % (W, H - PANEL) in s.msg("outputs"))
    print("  ok  taskbar reserves %dpx at the bottom" % PANEL)

    print("windows open centred, then cascaded")
    a = s.client("window", "--title", "Alpha", "--size", "640x400", "--color", "6b4a35")
    wa = s.wait("Alpha maps", lambda: s.window("Alpha"))
    usable_h = H - PANEL
    cx, cy = (W - 640) // 2, T + (usable_h - T - 400) // 2
    check((wa["x"], wa["y"], wa["w"], wa["h"]) == (cx, cy, 640, 400),
          "Alpha is centred at %d,%d (got %d,%d %dx%d)" % (cx, cy, wa["x"], wa["y"], wa["w"], wa["h"]))
    check(wa["ssd"] == 1 and wa["focused"] == 1, "Alpha has our title bar and focus")
    b = s.client("window", "--title", "Beta", "--size", "640x400", "--color", "3f5a6b")
    wb = s.wait("Beta maps", lambda: s.window("Beta"))
    check((wb["x"], wb["y"]) == (cx + 32, cy + 32), "Beta is cascaded to %d,%d" % (cx + 32, cy + 32))
    check(s.window("Beta")["focused"] == 1 and s.window("Alpha")["focused"] == 0,
          "the new window has focus")
    p = s.shot("01-two-windows.png", (wb["x"] + 300, wb["y"] - T // 2),
               (wa["x"] + 300, wa["y"] - T // 2), (wb["x"] + 300, wb["y"] + 100))
    check(near(p[(wb["x"] + 300, wb["y"] - T // 2)], DARK["bar"]),
          "active title bar is Portals brown %s (got %s)" % (DARK["bar"], p[(wb["x"] + 300, wb["y"] - T // 2)]))
    check(near(p[(wa["x"] + 300, wa["y"] - T // 2)], DARK["bar_inactive"]),
          "inactive title bar is darker %s" % DARK["bar_inactive"])
    check(near(p[(wb["x"] + 300, wb["y"] + 100)], "#3F5A6B"), "client content is drawn under the title bar")

    print("taskbar window list (wlr-foreign-toplevel-management)")
    tl = s.toplevels("list")
    check(set(tl) >= {"Alpha", "Beta"}, "both windows are listed")
    check(tl["Beta"]["activated"] == "1" and tl["Alpha"]["activated"] == "0", "Beta is the active one")
    tl = s.toplevels("activate", "Alpha")
    s.wait("Alpha focused", lambda: s.window("Alpha")["focused"] == 1)
    check(s.toplevels("list")["Alpha"]["activated"] == "1", "activate brings Alpha to the front")
    s.toplevels("minimize", "Alpha")
    s.wait("Alpha minimised", lambda: s.window("Alpha")["minimized"] == 1)
    check(s.window("Beta")["focused"] == 1, "minimize hides Alpha and focuses Beta")
    s.toplevels("activate", "Alpha")
    s.wait("Alpha back", lambda: s.window("Alpha")["minimized"] == 0 and s.window("Alpha")["focused"] == 1)
    print("  ok  activate brings a minimised window back")
    s.toplevels("maximize", "Alpha")
    wa = s.wait("Alpha maximised", lambda: s.window("Alpha")["maximized"] == 1 and
                s.window("Alpha")["h"] == usable_h - T and s.window("Alpha"))
    check((wa["x"], wa["y"], wa["w"], wa["h"]) == (0, T, W, usable_h - T),
          "maximised fills the screen above the taskbar (%d,%d %dx%d)" % (wa["x"], wa["y"], wa["w"], wa["h"]))
    check(wa["y"] + wa["h"] <= H - PANEL, "maximised window avoids the exclusive zone")
    p = s.shot("02-maximized.png", (W // 2, T // 2), (10, H - 10), (W - 23, T // 2))
    check(near(p[(W // 2, T // 2)], DARK["bar"]), "maximised title bar at the top of the screen")
    check(near(p[(10, H - 10)], "#2B1D14"), "taskbar stays visible")
    s.toplevels("unmaximize", "Alpha")
    wa = s.wait("Alpha restored", lambda: s.window("Alpha")["maximized"] == 0 and
                s.window("Alpha")["w"] == 640 and s.window("Alpha"))
    check((wa["x"], wa["y"]) == (cx, cy), "unmaximize restores the old place")

    print("Aero Snap with Win+arrows")
    s.msg("key", "super+Left")
    wa = s.wait("snap left", lambda: s.window("Alpha")["w"] == W // 2 and s.window("Alpha"))
    check((wa["x"], wa["y"], wa["w"], wa["h"], wa["snap"]) == (0, T, W // 2, usable_h - T, "left"),
          "Win+Left snaps to the left half")
    s.shot("03-snap-left.png")
    s.msg("key", "super+Right")
    s.wait("restore", lambda: s.window("Alpha")["snap"] == "none" and s.window("Alpha")["w"] == 640)
    print("  ok  Win+Right from the left half restores")
    s.msg("key", "super+Right")
    wa = s.wait("snap right", lambda: s.window("Alpha")["snap"] == "right" and
                s.window("Alpha")["w"] == W // 2 and s.window("Alpha"))
    check(wa["x"] == W // 2, "Win+Right snaps to the right half")
    s.msg("key", "super+Up")
    s.wait("maximise", lambda: s.window("Alpha")["maximized"] == 1 and s.window("Alpha")["w"] == W)
    print("  ok  Win+Up maximises")
    s.msg("key", "super+Down")
    s.wait("restore", lambda: s.window("Alpha")["maximized"] == 0 and s.window("Alpha")["w"] == 640)
    print("  ok  Win+Down restores")
    s.msg("key", "super+Down")
    s.wait("minimise", lambda: s.window("Alpha")["minimized"] == 1)
    print("  ok  Win+Down again minimises")
    s.toplevels("activate", "Alpha")
    s.wait("Alpha back", lambda: s.window("Alpha")["focused"] == 1)

    print("Alt+Tab, Win+D, Alt+F4")
    s.msg("keyhold", "alt+Tab")
    s.shot("04-alt-tab.png")
    s.msg("keyrelease")
    s.wait("Beta focused", lambda: s.window("Beta")["focused"] == 1)
    print("  ok  Alt+Tab switches to the previous window (list shown while Alt is held)")
    s.msg("key", "alt+Tab")
    s.wait("Alpha focused", lambda: s.window("Alpha")["focused"] == 1)
    print("  ok  Alt+Tab again switches back")
    s.msg("key", "super+d")
    s.wait("desktop", lambda: all(w["minimized"] for w in s.windows()))
    print("  ok  Win+D minimises everything")
    s.msg("key", "super+d")
    s.wait("windows back", lambda: not any(w["minimized"] for w in s.windows()) and
           s.window("Alpha")["focused"] == 1)
    print("  ok  Win+D again brings them back, same window in front")

    print("mouse: drag, snap by dragging, double-click, resize, buttons")
    wa = s.window("Alpha")
    tx, ty = wa["x"] + 200, wa["y"] - T // 2
    s.msg("drag", str(tx), str(ty), str(tx + 50), str(ty + 30))
    wa2 = s.window("Alpha")
    check((wa2["x"], wa2["y"]) == (wa["x"] + 50, wa["y"] + 30), "dragging the title bar moves the window")
    tx, ty = wa2["x"] + 200, wa2["y"] - T // 2
    s.msg("pointer", str(tx), str(ty))
    s.msg("button", "press")
    s.msg("pointer", "300", "300")
    s.msg("pointer", "0", "300")
    s.shot("05-snap-preview.png")
    s.msg("button", "release")
    s.wait("drag snap", lambda: s.window("Alpha")["snap"] == "left" and s.window("Alpha")["w"] == W // 2)
    print("  ok  dragging to the left edge snaps (preview shown while dragging)")
    wa = s.window("Alpha")
    s.msg("drag", str(wa["x"] + 200), str(wa["y"] - T // 2), "600", "200")
    s.wait("unsnap by drag", lambda: s.window("Alpha")["snap"] == "none" and s.window("Alpha")["w"] == 640)
    print("  ok  dragging a snapped window off restores its size")
    wa = s.window("Alpha")
    s.msg("dblclick", str(wa["x"] + 200), str(wa["y"] - T // 2))
    s.wait("dblclick maximise", lambda: s.window("Alpha")["maximized"] == 1)
    s.msg("dblclick", str(W // 2), str(T // 2))
    s.wait("dblclick restore", lambda: s.window("Alpha")["maximized"] == 0 and s.window("Alpha")["w"] == 640)
    print("  ok  double-click on the title bar maximises and restores")
    wa = s.window("Alpha")
    ex, ey = wa["x"] + wa["w"] + 3, wa["y"] + wa["h"] // 2
    s.msg("drag", str(ex), str(ey), str(ex + 100), str(ey))
    s.wait("resize", lambda: s.window("Alpha")["w"] == 740)
    print("  ok  dragging the right edge resizes (640 -> 740)")
    wa = s.window("Alpha")
    ex, ey = wa["x"] - 3, wa["y"] + wa["h"] // 2
    s.msg("drag", str(ex), str(ey), str(ex + 100), str(ey))
    wa2 = s.wait("resize left", lambda: s.window("Alpha")["w"] == 640 and s.window("Alpha"))
    check(wa2["x"] == wa["x"] + 100 and wa2["x"] + wa2["w"] == wa["x"] + wa["w"],
          "dragging the left edge resizes and keeps the right edge still")
    wa = s.window("Alpha")
    s.msg("click", str(wa["x"] + wa["w"] - 3 * 46 + 23), str(wa["y"] - T // 2))
    s.wait("min button", lambda: s.window("Alpha")["minimized"] == 1)
    print("  ok  the minimise button minimises")
    s.toplevels("activate", "Alpha")
    s.wait("Alpha back", lambda: s.window("Alpha")["focused"] == 1)
    wa = s.window("Alpha")
    s.msg("click", str(wa["x"] + wa["w"] - 2 * 46 + 23), str(wa["y"] - T // 2))
    s.wait("max button", lambda: s.window("Alpha")["maximized"] == 1)
    p = s.shot("06-maximized-restore-glyph.png")
    s.msg("click", str(W - 46 - 23), str(T // 2))
    s.wait("restore button", lambda: s.window("Alpha")["maximized"] == 0)
    print("  ok  the maximise button maximises and restores")
    wa = s.window("Alpha")
    close_x, close_y = wa["x"] + wa["w"] - 23, wa["y"] - T // 2
    s.msg("pointer", str(close_x), str(close_y))
    p = s.shot("07-hover-close.png", (close_x - 15, close_y))
    check(near(p[(close_x - 15, close_y)], DARK["close"]), "close button turns red under the pointer")
    s.msg("click", str(close_x), str(close_y))
    out, _ = a.communicate(timeout=5)
    check("closed" in out, "the close button asks the window to close")
    s.wait("Alpha gone", lambda: s.window("Alpha") is None)

    s.msg("key", "alt+F4")
    out, _ = b.communicate(timeout=5)
    check("closed" in out, "Alt+F4 closes the focused window")
    s.wait("Beta gone", lambda: s.window("Beta") is None)

    c = s.client("window", "--title", "Gamma")
    s.wait("Gamma", lambda: s.window("Gamma"))
    s.toplevels("close", "Gamma")
    out, _ = c.communicate(timeout=5)
    check("closed" in out, "the taskbar can close a window")

    print("client-side decorations")
    d = s.client("window", "--title", "Delta (own title bar)", "--csd", "--size", "900x560",
                 "--color", "5a6b3f")
    wd = s.wait("Delta", lambda: s.window("Delta (own title bar)"))
    check(wd["ssd"] == 0, "a client that draws its own title bar gets none from us")
    s.wait("Delta centred", lambda: s.window("Delta (own title bar)")["y"] == (usable_h - 560) // 2)
    print("  ok  ... and is centred without room for ours")
    e = s.client("window", "--title", "Portals Settings", "--size", "480x300", "--color", "2b1d14")
    s.wait("Epsilon", lambda: s.window("Portals Settings"))
    s.shot("08-csd-and-ssd.png")
    for p_ in (d, e):
        p_.terminate()
        p_.wait(timeout=5)
    s.wait("all closed", lambda: not s.windows())

    print("Xwayland")
    xeyes = shutil.which("xeyes") or shutil.which("xclock")
    if not (shutil.which("Xwayland") and xeyes and s.env.get("DISPLAY")):
        print("  skip Xwayland or xeyes/xclock not installed")
        report["xwayland"] = "skipped"
    else:
        x = s.spawn([xeyes, "-geometry", "300x200"])
        wx = s.wait("X11 window", lambda: next((w for w in s.windows() if w["x11"]), None), timeout=20)
        check(wx["ssd"] == 1, "an X11 window (%s) maps with our title bar" % os.path.basename(xeyes))
        check(wx["w"] == 300 and wx["h"] == 200, "X11 window has the size it asked for")
        s.msg("key", "super+Up")
        s.wait("X11 maximised", lambda: next(w for w in s.windows() if w["x11"])["w"] == W)
        print("  ok  Win+Up maximises the X11 window")
        s.msg("key", "super+Down")
        s.wait("X11 restored", lambda: next(w for w in s.windows() if w["x11"])["w"] == 300)
        s.shot("09-xwayland.png")
        tl = s.toplevels("list")
        check(any(t["app_id"].lower() in ("xeyes", "xclock") for t in tl.values()),
              "the X11 window is in the taskbar list")
        s.msg("key", "alt+F4")
        x.wait(timeout=5)
        s.wait("X11 closed", lambda: not s.windows())
        print("  ok  Alt+F4 closes the X11 window")
        report["xwayland"] = "ok"

    print("resources")
    time.sleep(0.5)
    t0 = cpu_ticks(pid)
    time.sleep(3)
    t1 = cpu_ticks(pid)
    report["rss_idle_kb"] = rss_kb(pid)
    report["cpu_idle_pct"] = (t1 - t0) / os.sysconf("SC_CLK_TCK") / 3 * 100
    check(report["cpu_idle_pct"] < 5, "idle CPU %.1f%%" % report["cpu_idle_pct"])
    print("  ..  RSS at start %d KiB, after the tests (idle, taskbar only) %d KiB" %
          (report["rss_start_kb"], report["rss_idle_kb"]))
    panel.terminate()
    return report


def light_theme_test(build):
    print("light theme")
    s = Session(build, "theme = light", name="light")
    try:
        s.client("panel", "--color", "E9D7C0")
        w = s.client("window", "--title", "Light theme", "--color", "f0e4d4")
        s.wait("window", lambda: s.window("Light theme"))
        s.client("window", "--title", "Inactive window", "--color", "d9c3a5")
        s.wait("window 2", lambda: s.window("Inactive window"))
        wa = s.window("Inactive window")
        p = s.shot("10-light-theme.png", (wa["x"] + 300, wa["y"] - T // 2))
        check(near(p[(wa["x"] + 300, wa["y"] - T // 2)], "#E9D7C0"), "light title bar #E9D7C0")
        w.terminate()
    finally:
        s.stop()


def find_procs(needle):
    found = []
    for pid in os.listdir("/proc"):
        if pid.isdigit():
            try:
                with open("/proc/%s/cmdline" % pid, "rb") as f:
                    if needle.encode() in f.read():
                        found.append(int(pid))
            except OSError:
                pass
    return found


def autostart_test(build):
    print("autostart, shell fallback, clean exit")
    client = os.path.join(build, "pc-test-client")
    conf = ("shell = sh -c 'exit 3'\n"
            "terminal = %s window --title Fallback-terminal\n"
            "autostart = touch \"$XDG_RUNTIME_DIR/autostart-ran\"\n" % client)
    s = Session(build, conf, name="autostart", autostart=True)
    try:
        s.wait("fallback terminal", lambda: s.window("Fallback-terminal"))
        print("  ok  a shell that fails at once is replaced by the terminal")
        s.wait("autostart line", lambda: os.path.exists(os.path.join(s.tmp, "autostart-ran")))
        print("  ok  autostart lines run")
        check(find_procs("Fallback-terminal"), "the terminal runs")
        s.comp.send_signal(signal.SIGTERM)
        rc = s.comp.wait(timeout=10)
        check(rc == 0, "SIGTERM ends the compositor cleanly (status %d)" % rc)
        time.sleep(0.3)
        check(not find_procs("Fallback-terminal"), "programs it started are ended with it")
    finally:
        s.stop()


def multi_output_test(build):
    print("two screens")
    s = Session(build, "output.HEADLESS-2.scale = 2", name="two", outputs=2)
    try:
        outs = {}
        for line in s.msg("outputs").splitlines():
            if "\t" in line:
                d = dict(kv.split("=", 1) for kv in line.split("\t"))
                outs[d["name"]] = d
        o1, o2 = outs["HEADLESS-1"], outs["HEADLESS-2"]
        check(o2["scale"] == "2.00" and o2["w"] == "640", "screen 2 has scale 2 from compositor.conf")
        left, right = (o1, o2) if int(o1["x"]) == 0 else (o2, o1)
        check(int(left["x"]) == 0 and int(right["x"]) == int(left["w"]) and right["y"] == "0",
              "screens are placed side by side, left to right")
        s2x = int(o2["x"])
        s.msg("pointer", str(s2x + 300), "200")
        s.client("window", "--title", "On screen 2", "--size", "300x200")
        w = s.wait("window", lambda: s.window("On screen 2"))
        check(s2x <= w["x"] < s2x + 640, "a new window opens on the screen with the pointer (x=%d)" % w["x"])
        s.msg("key", "super+Up")
        w = s.wait("max", lambda: s.window("On screen 2")["maximized"] == 1 and s.window("On screen 2"))
        check((w["x"], w["w"]) == (s2x, 640), "maximise fills screen 2")
    finally:
        s.stop()


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    build = os.path.abspath(sys.argv[1])
    os.makedirs(SCREENS, exist_ok=True)
    s = Session(build)
    ok = False
    try:
        report = main_tests(s)
        ok = True
    except Fail as e:
        print("FAIL: %s" % e)
        print("---- compositor log ----")
        print(s.read_log()[-4000:])
    finally:
        rc = s.comp.poll()
        s.stop()
    if ok and rc is not None:
        print("FAIL: the compositor exited during the tests (status %s)" % rc)
        ok = False
    if ok and s.exit_status != 0:
        print("FAIL: the compositor did not shut down cleanly (status %s)" % s.exit_status)
        ok = False
    import test_milestone2  # lock screen, idle, displays, games input (milestone 2)
    for extra in (light_theme_test, multi_output_test, autostart_test) + test_milestone2.TESTS:
        if not ok:
            break
        try:
            r = extra(build)
            if isinstance(r, dict):
                report.update(r)
        except Fail as e:
            print("FAIL: %s" % e)
            ok = False
    if ok:
        print("RESULT: all compositor tests passed; RSS idle %d KiB, CPU idle %.1f%%, Xwayland %s" %
              (report["rss_idle_kb"], report["cpu_idle_pct"], report["xwayland"]))
        if "lock_rss_kb" in report:
            print("        locked: compositor %d KiB, portals-lock %d KiB" %
                  (report["locked_comp_rss_kb"], report["lock_rss_kb"]))
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
