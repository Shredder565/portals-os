#!/usr/bin/env python3
"""Integration test: the shell on a real (headless) wlroots compositor.

Starts sway with the headless backend (no GPU, no input devices) in a
private XDG_RUNTIME_DIR and a private D-Bus session bus, runs
`python3 -m portals.shell` with the fake apps of tests/shell/fixtures.py,
opens a test window (foot, else a tiny PySide6 window) and checks:

  * with LayerShellQt: the taskbar is a layer surface at the bottom with an
    exclusive zone - sway tiles the test window above it (no overlap);
    without LayerShellQt (e.g. a pip PySide6 whose Qt differs from the
    system's) the documented fallback: plain windows
  * the taskbar's window list (wlr-foreign-toplevel) has the test window
  * a notification sent over D-Bus becomes a toast
  * Start opens (org.portals.Shell.TogglePopup)
  * a tray app (StatusNotifierItem, fixtures.FakeTrayApp) shows up; the
    shell serves org.kde.StatusNotifierWatcher
  * `portals shell --osd volume-up` shows the volume display
  * a second monitor (swaymsg create_output): it gets a desktop and a
    taskbar, a window there is on its taskbar only, Start opens there, the
    window moved back is on the first taskbar, unplugging removes the taskbar
  * the shell's memory (VmRSS)

Screenshots (grim) go to tests/shell/screens/wayland-*.png.

    python3 portals/tests/shell/test_wayland.py     (needs sway, grim, dbus-daemon)
Exit status 0 = pass, 77 = skipped (tools missing).
"""
import glob
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fixtures  # noqa: E402

SCREENS = os.path.join(HERE, "screens")
W, H, BAR = 1280, 800, 48
W2, H2 = 1024, 768

TRAY_APP = r"""
import sys
sys.path[:0] = sys.argv[1:3]
from PySide6.QtCore import QCoreApplication
import fixtures
app = QCoreApplication(sys.argv[:1])
import os
a = fixtures.FakeTrayApp(os.environ["DBUS_SESSION_BUS_ADDRESS"])
a.register()
app.exec()
"""

FAKE_WPCTL = "#!/bin/sh\ncase \"$1\" in get-volume) echo 'Volume: 0.40';; esac\nexit 0\n"

TEST_WINDOW = r"""
import sys
from PySide6.QtGui import QGuiApplication, QRasterWindow, QPainter, QColor
app = QGuiApplication(sys.argv)
app.setDesktopFileName("org.kde.kate")
class Win(QRasterWindow):
    def paintEvent(self, e):
        p = QPainter(self); p.fillRect(self.rect(), QColor("#F3E6D6"))
        p.setPen(QColor("#2B1D14")); p.drawText(20, 30, "notes.md — Kate (test window)"); p.end()
    def resizeEvent(self, e):
        self.update()
w = Win(); w.setTitle("notes.md — Kate"); w.resize(400, 300); w.show()
app.exec()
"""

failures = []
procs = []


def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)


def start(argv, env, **kw):
    p = subprocess.Popen(argv, env=env, start_new_session=True, **kw)
    procs.append(p)
    return p


def stop_all():
    for p in reversed(procs):
        if p.poll() is None:
            try:
                os.killpg(p.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
    for p in reversed(procs):
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()


def wait_for(fn, timeout=15.0, step=0.2):
    end = time.time() + timeout
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return None


def swaymsg(env, *args):
    r = subprocess.run(["swaymsg", "-r", *args], env=env, capture_output=True, text=True, timeout=10)
    return json.loads(r.stdout) if r.returncode == 0 and r.stdout.strip() else None


def views(tree):
    out = []

    def walk(n):
        if n.get("type") in ("con", "floating_con") and (n.get("app_id") or n.get("name")) and not n.get("nodes"):
            out.append(n)
        for c in n.get("nodes", []) + n.get("floating_nodes", []):
            walk(c)
    walk(tree)
    return out


def shell_call(env, method, *args):
    cmd = ["gdbus", "call", "--session", "-d", "org.portals.Shell", "-o", "/org/portals/Shell",
           "-m", "org.portals.Shell." + method, *args]
    r = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=10)
    return r.stdout.strip() if r.returncode == 0 else None


def smaps(pid):
    """{mapping: rss kB} for the biggest kinds (diagnostics)."""
    import collections
    import re
    agg, cur = collections.Counter(), None
    try:
        for line in open(f"/proc/{pid}/smaps"):
            if re.match(r"^[0-9a-f]+-[0-9a-f]+ ", line):
                parts = line.split()
                name = parts[5] if len(parts) > 5 else "[anon]"
                cur = "[libs]" if ".so" in name else name
            elif line.startswith("Rss:"):
                agg[cur] += int(line.split()[1])
    except OSError:
        pass
    return ", ".join(f"{k} {v / 1024:.1f}" for k, v in agg.most_common(5))


def rss_kb(pid):
    try:
        with open(f"/proc/{pid}/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


WALLPAPER = r"""
import os, sys
from PySide6.QtGui import QGuiApplication, QImage, QPainter, QLinearGradient, QRadialGradient, QColor
app = QGuiApplication(["x", "-platform", "offscreen"])
w, h = 1920, 1080
img = QImage(w, h, QImage.Format_RGB32)
p = QPainter(img)
g = QLinearGradient(0, 0, 0, h); g.setColorAt(0, QColor(30, 19, 12)); g.setColorAt(1, QColor(92, 46, 18))
p.fillRect(img.rect(), g)
r = QRadialGradient(w * 0.62, h * 0.95, h * 0.9); r.setColorAt(0, QColor(214, 110, 36, 160)); r.setColorAt(1, QColor(0, 0, 0, 0))
p.fillRect(img.rect(), r)
p.end()
d = os.path.join(sys.argv[1], "contents", "images_dark"); os.makedirs(d, exist_ok=True)
img.save(os.path.join(d, f"{w}x{h}.png"))
"""


def make_wallpaper(dest, env):
    """A small wallpaper package shaped like /usr/share/wallpapers/PortalsAutumn."""
    e = dict(env)
    e.pop("QT_QPA_PLATFORM", None)
    subprocess.run([sys.executable, "-c", WALLPAPER, dest], env=dict(e, QT_QPA_PLATFORM="offscreen"), check=True)
    return dest


def main():
    missing = [t for t in ("sway", "swaymsg", "grim", "dbus-daemon", "gdbus") if not shutil.which(t)]
    # optional: foot (test window), wtype (virtual keyboard)
    if missing:
        print("SKIP: missing " + ", ".join(missing))
        return 77
    os.makedirs(SCREENS, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="portals-shell-wl-")
    run = os.path.join(tmp, "run")
    os.makedirs(run, mode=0o700)
    cfg = os.path.join(tmp, "sway.cfg")
    with open(cfg, "w") as f:
        f.write(f"output HEADLESS-1 resolution {W}x{H} position 0 0\n"
                f"output HEADLESS-2 resolution {W2}x{H2} position {W} 0\ndefault_border none\n"
                "xwayland disable\nfocus_follows_mouse no\n")
    env = dict(os.environ)
    for k in ("WAYLAND_DISPLAY", "DISPLAY", "SWAYSOCK", "QT_QPA_PLATFORM", "QT_QUICK_BACKEND"):
        env.pop(k, None)
    env.update(fixtures.make_xdg(os.path.join(tmp, "home")))
    env.update(XDG_RUNTIME_DIR=run, WLR_BACKENDS="headless", WLR_RENDERER="pixman", WLR_LIBINPUT_NO_DEVICES="1",
               LANG=env.get("LANG", "C.UTF-8") or "C.UTF-8")
    try:
        start(["sway", "-c", cfg], env, stdout=subprocess.DEVNULL, stderr=open(os.path.join(tmp, "sway.log"), "w"))
        sock = wait_for(lambda: glob.glob(os.path.join(run, "wayland-*[0-9]")))
        ipc = wait_for(lambda: glob.glob(os.path.join(run, "sway-ipc.*.sock")))
        if not sock or not ipc:
            print("FAIL: sway did not start\n" + open(os.path.join(tmp, "sway.log")).read()[-2000:])
            return 1
        env.update(WAYLAND_DISPLAY=os.path.basename(sock[0]), SWAYSOCK=ipc[0], QT_QPA_PLATFORM="wayland")
        bus = start(["dbus-daemon", "--session", "--nofork", "--print-address=1", "--nopidfile"], env,
                    stdout=subprocess.PIPE, text=True)
        env["DBUS_SESSION_BUS_ADDRESS"] = bus.stdout.readline().strip()
        env["PYTHONPATH"] = os.pathsep.join([fixtures.LIB] + ([os.environ["PYTHONPATH"]]
                                                              if os.environ.get("PYTHONPATH") else []))
        env["PORTALS_WALLPAPER"] = make_wallpaper(os.path.join(tmp, "wallpaper"), env)
        # a wpctl that answers (no PipeWire here): the volume display has a value
        fake_bin = os.path.join(tmp, "bin")
        os.makedirs(fake_bin)
        with open(os.path.join(fake_bin, "wpctl"), "w") as f:
            f.write(FAKE_WPCTL)
        os.chmod(os.path.join(fake_bin, "wpctl"), 0o755)
        env["PATH"] = fake_bin + os.pathsep + env.get("PATH", "/usr/bin:/bin")
        log = os.path.join(tmp, "shell.log")
        shell = start([sys.executable, "-m", "portals.shell"], env, stdout=subprocess.DEVNULL,
                      stderr=open(log, "w"))
        status = wait_for(lambda: shell_call(env, "Status"), 30)
        time.sleep(5)          # the shell trims its memory 4 s after start
        print(f"shell VmRSS idle: {rss_kb(shell.pid) / 1024:.1f} MB ({smaps(shell.pid)})", flush=True)
        check(status is not None, f"shell started and answers on D-Bus ({status})")
        if status is None:
            print(open(log).read()[-3000:])
            return 1
        layer = "layer-shell=yes" in status
        print("mode:", "layer-shell" if layer else "fallback (plain windows)", flush=True)
        prefix = "wayland-" if layer else "wayland-fallback-"
        check("window-list=yes" in status, "wlr-foreign-toplevel window list available")
        check("notifications=yes" in status, "shell serves org.freedesktop.Notifications")

        if shutil.which("foot"):
            start(["foot", "-a", "org.kde.kate", "-T", "notes.md — Kate", "-o", "colors.background=f3e6d6",
                   "-o", "colors.foreground=2b1d14"], env, stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
        else:
            start([sys.executable, "-c", TEST_WINDOW], env, stderr=subprocess.DEVNULL)
        kate = wait_for(lambda: [v for v in views(swaymsg(env, "-t", "get_tree") or {})
                                 if v.get("name") == "notes.md — Kate"])
        check(bool(kate), "test window mapped")
        time.sleep(1.0)
        tree = swaymsg(env, "-t", "get_tree")
        all_views = views(tree)
        kate = [v for v in all_views if v.get("name") == "notes.md — Kate"]
        if layer:
            r = kate[0]["rect"]
            check(r["y"] + r["height"] <= H - BAR, f"layer-shell: tiled window stays above the taskbar's "
                                                   f"exclusive zone (window {r}, bar {BAR}px)")
            check(len(all_views) == 1, f"layer-shell: the shell's surfaces are not toplevels "
                                       f"({[v.get('name') for v in all_views]})")
        else:
            check(any(v.get("name") == "Portals taskbar" for v in all_views),
                  "fallback: the taskbar is a plain toplevel (no LayerShellQt for this PySide6)")
        wins = wait_for(lambda: "notes.md" in (shell_call(env, "Windows") or "") and shell_call(env, "Windows"))
        check(bool(wins), f"taskbar window list has the test window ({wins})")
        # float the test window so the wallpaper shows in the screenshots
        subprocess.run(["swaymsg", '[title="notes.md — Kate"] floating enable, resize set 520 360, '
                        "move position 120 90"], env=env, capture_output=True, timeout=10)
        time.sleep(0.8)
        subprocess.run(["grim", os.path.join(SCREENS, prefix + "desktop.png")], env=env, timeout=20)

        # a notification -> toast
        r = subprocess.run(["gdbus", "call", "--session", "-d", "org.freedesktop.Notifications", "-o",
                            "/org/freedesktop/Notifications", "-m", "org.freedesktop.Notifications.Notify",
                            "Firefox ESR", "uint32 0", "firefox-esr", "Download complete",
                            "autumn-wallpapers.zip — 24 MB", "[]", "{}", "int32 8000"],
                           env=env, capture_output=True, text=True, timeout=10)
        check(r.stdout.strip() == "(uint32 1,)", f"Notify over D-Bus returns an id ({r.stdout.strip()})")
        time.sleep(1.0)
        subprocess.run(["grim", os.path.join(SCREENS, prefix + "toast.png")], env=env, timeout=20)

        shell_call(env, "TogglePopup", "start")
        time.sleep(1.2)
        check(shell_call(env, "Popup") == "('start',)", "Start opened")
        if shutil.which("wtype"):
            # a virtual keyboard (headless sway has none): type into Start
            # (a fresh virtual keyboard's very first key can arrive before the
            # client has its keymap: send a modifier first, like a real
            # keyboard that is already there)
            subprocess.run(["wtype", "-M", "shift", "-m", "shift", "-s", "400", "term"], env=env, timeout=10)
            time.sleep(0.8)
            st = shell_call(env, "Status") or ""
            check("search=term" in st, f"Start gets the keys at once: typing searches ({st})")
            subprocess.run(["grim", os.path.join(SCREENS, prefix + "start-search.png")], env=env, timeout=20)
            subprocess.run(["wtype", "-k", "Escape"], env=env, timeout=10)
            time.sleep(0.5)
        else:
            print("(no wtype: keyboard focus not checked)")
        subprocess.run(["grim", os.path.join(SCREENS, prefix + "start.png")], env=env, timeout=20)
        kb = rss_kb(shell.pid)
        print(f"shell VmRSS with Start open: {kb / 1024:.1f} MB ({smaps(shell.pid)})", flush=True)
        shell_call(env, "TogglePopup", "start")
        time.sleep(4)
        kb = rss_kb(shell.pid)
        print(f"shell VmRSS after closing Start: {kb / 1024:.1f} MB ({smaps(shell.pid)})", flush=True)
        check(0 < kb < 160 * 1024, "shell memory below 160 MB")
        shell_call(env, "TogglePopup", "quicksettings")
        time.sleep(1.0)
        check(shell_call(env, "Popup") == "('quicksettings',)", "Quick Settings opened (popup surface made again)")
        subprocess.run(["grim", os.path.join(SCREENS, prefix + "quicksettings.png")], env=env, timeout=20)
        if layer:
            check(len(views(swaymsg(env, "-t", "get_tree"))) == 1, "re-opened popup layer is still a layer surface")
        shell_call(env, "TogglePopup", "quicksettings")
        time.sleep(0.5)
        # ---- system tray
        start([sys.executable, "-c", TRAY_APP, HERE, fixtures.LIB], env, stderr=subprocess.DEVNULL)
        tray = wait_for(lambda: "maple-notes" in (shell_call(env, "Tray") or "") and shell_call(env, "Tray"))
        check(bool(tray), f"tray: the StatusNotifierItem app is listed ({tray})")
        check("tray-watcher=yes" in (shell_call(env, "Status") or ""), "tray: the shell serves the watcher")

        # ---- volume display
        r = subprocess.run([sys.executable, "-m", "portals.shell", "--osd", "volume-up"], env=env,
                           capture_output=True, text=True, timeout=10)
        time.sleep(0.4)
        st = shell_call(env, "Status") or ""
        check(r.returncode == 0 and "osd=volume" in st, f"--osd volume-up shows the volume display ({st})")
        subprocess.run(["grim", os.path.join(SCREENS, prefix + "osd.png")], env=env, timeout=20)

        # ---- a second monitor
        subprocess.run(["swaymsg", "create_output"], env=env, capture_output=True, timeout=10)
        bars = wait_for(lambda: "HEADLESS-2" in (shell_call(env, "Taskbars") or "") and shell_call(env, "Taskbars"))
        check(bool(bars), f"hotplug: the new monitor gets a taskbar ({bars})")
        subprocess.run(["swaymsg", "focus output HEADLESS-2"], env=env, capture_output=True, timeout=10)
        title2 = "Elisa — test window"
        if shutil.which("foot"):
            start(["foot", "-a", "org.kde.elisa", "-T", title2, "-o", "colors.background=f3e6d6",
                   "-o", "colors.foreground=2b1d14"], env, stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
        else:
            start([sys.executable, "-c", TEST_WINDOW.replace("notes.md — Kate", title2)
                   .replace("org.kde.kate", "org.kde.elisa")], env, stderr=subprocess.DEVNULL)

        def lines():
            out = shell_call(env, "Taskbars") or ""
            return {ln.split("\\t")[0].strip("([' "): ln for ln in out.split("', '")}
        ok = wait_for(lambda: title2 in lines().get("HEADLESS-2", "") and title2 not in lines().get("HEADLESS-1", ""))
        check(bool(ok), f"multi-monitor: the window on HEADLESS-2 is on that taskbar only ({lines()})")
        time.sleep(0.8)
        if layer:
            v = [x for x in views(swaymsg(env, "-t", "get_tree") or {}) if x.get("name") == title2]
            r2 = v[0]["rect"] if v else {}
            check(bool(v) and r2["x"] >= W and r2["y"] + r2["height"] <= H2 - BAR,
                  f"multi-monitor: the second taskbar reserves its space too ({r2})")
        shell_call(env, "SetActiveScreen", "HEADLESS-2")
        shell_call(env, "TogglePopup", "start")
        time.sleep(1.2)
        st = shell_call(env, "Status") or ""
        check("popup-screen=HEADLESS-2" in st and shell_call(env, "Popup") == "('start',)",
              f"multi-monitor: Start opens on the monitor it was asked for ({st})")
        subprocess.run(["grim", os.path.join(SCREENS, prefix + "multimonitor.png")], env=env, timeout=20)
        shell_call(env, "TogglePopup", "start")
        time.sleep(0.5)
        # the (floating) Kate window moved to the second monitor follows to its
        # taskbar (output_leave / output_enter). (sway does not send them for a
        # tiled window moved under a floating one: not tested that way)
        subprocess.run(["swaymsg", '[title="notes.md — Kate"] move container to output HEADLESS-2'], env=env,
                       capture_output=True, timeout=10)
        ok = wait_for(lambda: "notes.md" in lines().get("HEADLESS-2", "") and "notes.md" not in
                      lines().get("HEADLESS-1", ""))
        check(bool(ok), f"multi-monitor: a window moved to HEADLESS-2 follows to that taskbar ({lines()})")
        kb = rss_kb(shell.pid)
        print(f"shell VmRSS with two monitors + tray: {kb / 1024:.1f} MB ({smaps(shell.pid)})", flush=True)
        subprocess.run(["swaymsg", "output HEADLESS-2 unplug"], env=env, capture_output=True, timeout=10)
        ok = wait_for(lambda: "taskbars=HEADLESS-1," not in (shell_call(env, "Status") or "x")
                      and "taskbars=HEADLESS-1" in (shell_call(env, "Status") or ""))
        check(bool(ok), f"hotplug: unplugging removes that taskbar ({shell_call(env, 'Status')})")
        time.sleep(4)
        kb = rss_kb(shell.pid)
        print(f"shell VmRSS idle at the end: {kb / 1024:.1f} MB", flush=True)
        check(0 < kb < 160 * 1024, "shell memory below 160 MB at the end")

        check(shell.poll() is None, "shell still running")
        bad = [line for line in open(log).read().splitlines()
               if ("Error" in line or "Traceback" in line or "warning" in line.lower()) and "libEGL" not in line
               and "MESA" not in line and "ZINK" not in line]
        check(not bad, f"no errors in the shell's log ({bad[:5]})")
    finally:
        stop_all()
        shutil.rmtree(tmp, ignore_errors=True)
    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
