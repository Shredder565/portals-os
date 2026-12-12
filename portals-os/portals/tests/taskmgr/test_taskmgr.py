"""Offscreen tests for Portals Task Manager.

Run:  QT_QPA_PLATFORM=offscreen python3 -m pytest tests/taskmgr/test_taskmgr.py
 (or: QT_QPA_PLATFORM=offscreen python3 tests/taskmgr/test_taskmgr.py)
The data layer runs against a fake /proc and /sys (fakeproc.py); the window
gets a recording Actions object, so nothing is ever killed or started.
Screenshots (1100x720) are written to tests/taskmgr/screens/.
"""
import atexit
import json
import math
import os
import shutil
import sys
import tempfile

os.environ["QT_QPA_PLATFORM"] = os.environ.get("QT_QPA_PLATFORM") or "offscreen"
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))
sys.path.insert(0, HERE)
SCREENS = os.path.join(HERE, "screens")
os.makedirs(SCREENS, exist_ok=True)

TMP = tempfile.mkdtemp(prefix="portals-taskmgr-test-")
atexit.register(shutil.rmtree, TMP, True)
HOME = os.path.join(TMP, "home")
os.makedirs(HOME)
os.environ.update({
    "HOME": HOME,
    "XDG_CONFIG_HOME": os.path.join(HOME, ".config"),
    "XDG_DATA_HOME": os.path.join(HOME, ".local", "share"),
    "XDG_CONFIG_DIRS": os.path.join(TMP, "etc-xdg"),
})

from fakeproc import Clock, FakeProc, populate, tick, write_desktop  # noqa: E402

from portals.taskmgr import perf, procs, services, startup  # noqa: E402
from portals.taskmgr.sampler import Sampler  # noqa: E402

UID = 1000
_n = [0]


def fresh(name=None):
    _n[0] += 1
    root = os.path.join(TMP, name or f"fake{_n[0]}")
    fp = FakeProc(root)
    caps, apps = populate(fp, os.path.join(root, "capsules"), UID)
    return fp, caps, apps


def make_sampler(fp, caps, apps, clock):
    s = Sampler(fp.proc, fp.sys, capsules_fn=lambda: caps,
                index_fn=lambda: procs.desktop_index([apps]), my_uid=UID, clock=clock)
    s.procs._users.update({0: "root", UID: "user"})
    return s


# ------------------------------------------------------------ data layer ---

def test_parse_stat_with_odd_comm():
    st = procs.parse_stat("42 (a) b (c)) S 1 42 42 0 -1 0 0 0 0 0 7 3 0 0 20 5 4 0 99 0 12 0")
    assert st["comm"] == "a) b (c)" and st["state"] == "S" and st["ppid"] == 1
    assert (st["utime"], st["stime"], st["nice"], st["threads"], st["starttime"]) == (7, 3, 5, 4, 99)


def test_app_key():
    assert procs.app_key(["/usr/bin/python3", "/usr/bin/portals", "files"]) == "portals files"
    assert procs.app_key(["portals", "files", "%U"]) == "portals files"
    assert procs.app_key(["env", "FOO=1", "/usr/bin/konsole"]) == "konsole"
    assert procs.app_key(["flatpak", "run", "--branch=stable", "org.gimp.GIMP"]) == "org.gimp.gimp"


def test_grouping_by_wineprefix_and_desktop():
    fp, caps, apps = fresh()
    clock = Clock()
    s = make_sampler(fp, caps, apps, clock)
    s.sample()
    tick(fp, clock)
    out = s.sample()
    groups = {g["name"]: g for g in out["groups"]}
    npp = groups["Notepad++"]
    assert npp["section"] == procs.SECTION_WINDOWS and npp["capsule"] == "notepadpp"
    assert sorted(npp["pids"]) == [1300, 1301, 1302]
    # trailing slash in WINEPREFIX still finds the capsule
    assert groups["7-Zip File Manager"]["pids"] == [1400]
    ff = groups["Firefox ESR"]
    assert ff["section"] == procs.SECTION_APPS and sorted(ff["pids"]) == [1000, 1010, 1011]
    assert groups["Files"]["pids"] == [1100]
    assert sorted(groups["Konsole"]["pids"]) == [1200, 1201]      # child shell grouped
    # NoDisplay plasmashell, pipewire: background; root's: system; kernel threads: gone
    assert groups["plasmashell"]["section"] == procs.SECTION_BACKGROUND
    assert groups["pipewire"]["section"] == procs.SECTION_BACKGROUND
    assert groups["NetworkManager"]["section"] == procs.SECTION_SYSTEM
    assert "kthreadd" not in groups and "kworker/0:1" not in groups
    # friendly .exe names
    p = next(p for p in out["procs"] if p["pid"] == 1301)
    assert procs.display_name(p) == "notepad++.exe"
    assert procs.process_location(p) == os.path.join(caps[0]["path"], "drive_c",
                                                     "Program Files/Notepad++/notepad++.exe")
    files_p = next(p for p in out["procs"] if p["pid"] == 1100)
    assert procs.process_location(files_p) == "/usr/bin/portals"


def test_cpu_percent_from_two_samples():
    fp, caps, apps = fresh()
    clock = Clock()
    s = make_sampler(fp, caps, apps, clock)
    first = s.sample()
    assert all(p["cpu"] == 0.0 for p in first["procs"])
    tick(fp, clock)        # 200 jiffies total over 2 cpus; firefox got 12
    out = s.sample()
    by = {p["pid"]: p for p in out["procs"]}
    assert math.isclose(by[1000]["cpu"], 12 * 100 / 200)
    assert math.isclose(by[1010]["cpu"], 4.5)
    g = next(g for g in out["groups"] if g["name"] == "Firefox ESR")
    assert math.isclose(g["cpu"], (12 + 9 + 3) / 2)
    # whole machine: 65 busy of 200
    assert math.isclose(out["system"]["cpu"], 32.5)
    assert [round(c) for c in out["system"]["cpus"]] == [40, 25]
    # per-process disk from /proc/<pid>/io (bytes per second)
    assert math.isclose(by[1000]["disk"], 3_800_000)
    assert by[1]["disk"] is None                       # io not readable
    # app history adds CPU seconds
    h = {x["name"]: x for x in out["history"]}
    assert math.isclose(h["Firefox ESR"]["cpu_time"], 0.24)


def test_disk_and_network_speed_deltas():
    fp = FakeProc(os.path.join(TMP, "disks"))
    fp.add_disk("nvme0n1", 1000, 2000, 100, model="Fast SSD")
    fp.add_disk("nvme0n1p1", 1000, 2000, 100, whole=False)
    fp.add_disk("loop0", 5, 5, 5)
    fp.add_disk("sda", 0, 0, 0, rotational="1")
    fp.add_net("wlp2s0", 1000, 500, wireless=True)
    fp.add_net("lo", 0, 0, physical=False)
    fp.add_net("veth1", 0, 0, physical=False)
    clock = Clock()
    ss = perf.SystemSampler(fp.proc, fp.sys, clock=clock)
    a = ss.sample()
    assert [d["name"] for d in a["disks"]] == ["nvme0n1", "sda"]
    assert a["disks"][0]["read"] == 0.0
    clock.t += 2.0
    fp.disks["nvme0n1"] = [1000 + 4096, 2000 + 2048, 600]
    fp.write_disks()
    fp.nets["wlp2s0"] = [1000 + 2_000_000, 500 + 100_000]
    fp.write_nets()
    b = ss.sample()
    d = b["disks"][0]
    assert d["read"] == 4096 * 512 / 2 == 1024 * 1024
    assert d["write"] == 512 * 1024
    assert math.isclose(d["active"], 25.0)
    assert d["model"] == "Fast SSD" and d["type"] == "SSD (NVMe)"
    assert b["disks"][1]["type"] == "HDD"
    assert [n["name"] for n in b["nets"]] == ["wlp2s0"]
    n = b["nets"][0]
    assert n["kind"] == "Wi-Fi" and n["recv"] == 1_000_000 and n["send"] == 50_000
    assert b["memory"]["used"] == (16303480 - 9800000) * 1024
    assert b["cpuinfo"]["model"].startswith("Fake CPU") and b["cpuinfo"]["cores"] == 2
    assert math.isclose(b["speed_ghz"], 3.0)


def test_gpu_amd_and_intel():
    root = os.path.join(TMP, "gpu")
    amd = os.path.join(root, "class", "drm", "card0", "device")
    os.makedirs(amd)
    for f, v in (("vendor", "0x1002"), ("gpu_busy_percent", "37"),
                 ("mem_info_vram_used", "1073741824"), ("mem_info_vram_total", "8589934592")):
        with open(os.path.join(amd, f), "w") as fh:
            fh.write(v + "\n")
    intel = os.path.join(root, "class", "drm", "card1")
    os.makedirs(os.path.join(intel, "device"))
    for f, v in (("gt_act_freq_mhz", "600"), ("gt_max_freq_mhz", "1200")):
        with open(os.path.join(intel, f), "w") as fh:
            fh.write(v)
    os.makedirs(os.path.join(root, "class", "drm", "card2", "device"))   # nothing useful: hidden
    g = perf.gpu_cards(root)
    assert [x["card"] for x in g] == ["card0", "card1"]
    assert g[0]["vendor"] == "AMD" and g[0]["busy"] == 37 and g[0]["vram_total"] == 8 << 30
    assert g[1]["busy"] == 50.0 and g[1]["freq_mhz"] == 600


def test_startup_enable_disable():
    udir = os.path.join(os.environ["XDG_CONFIG_HOME"], "autostart")
    sdir = os.path.join(os.environ["XDG_CONFIG_DIRS"], "autostart")
    write_desktop(sdir, "nextcloud.desktop", Type="Application", Name="Nextcloud", Exec="nextcloud")
    write_desktop(sdir, "gnome-only.desktop", Type="Application", Name="GNOME thing",
                  Exec="x", OnlyShowIn="GNOME;")
    write_desktop(sdir, "kde-hidden.desktop", Type="Application", Name="Off by default",
                  Exec="y", Hidden="true")
    write_desktop(udir, "mine.desktop", Type="Application", Name="My script", Exec="sh -c true",
                  **{"X-GNOME-Autostart-enabled": "false"})
    items = {i["name"]: i for i in startup.list_startup()}
    assert set(items) == {"Nextcloud", "Off by default", "My script"}
    assert items["Nextcloud"]["enabled"] and not items["Off by default"]["enabled"]
    assert not items["My script"]["enabled"]
    path = startup.set_enabled(items["Nextcloud"], False)
    assert path == os.path.join(udir, "nextcloud.desktop")
    assert "Hidden=true" in open(path).read()
    assert "Hidden" not in open(os.path.join(sdir, "nextcloud.desktop")).read()  # system untouched
    items = {i["name"]: i for i in startup.list_startup()}
    assert not items["Nextcloud"]["enabled"] and items["Nextcloud"]["user"] == path
    startup.set_enabled(items["Nextcloud"], True)
    startup.set_enabled(items["Off by default"], True)
    startup.set_enabled(items["My script"], True)
    items = {i["name"]: i for i in startup.list_startup()}
    assert all(i["enabled"] for i in items.values())
    assert "Exec=sh -c true" in open(os.path.join(udir, "mine.desktop")).read()
    for f in ("nextcloud.desktop", "kde-hidden.desktop", "mine.desktop"):
        os.remove(os.path.join(udir, f))
    for f in ("nextcloud.desktop", "kde-hidden.desktop", "gnome-only.desktop"):
        os.remove(os.path.join(sdir, f))


SYSTEMCTL_JSON = json.dumps([
    {"unit": "NetworkManager.service", "load": "loaded", "active": "active", "sub": "running",
     "description": "Network Manager"},
    {"unit": "bluetooth.service", "load": "loaded", "active": "inactive", "sub": "dead",
     "description": "Bluetooth service"},
    {"unit": "cups.service", "load": "loaded", "active": "failed", "sub": "failed",
     "description": "CUPS Scheduler"},
    {"unit": "foo.service", "load": "not-found", "active": "inactive", "sub": "dead",
     "description": "foo.service"},
])
UNIT_FILES_JSON = json.dumps([
    {"unit_file": "NetworkManager.service", "state": "enabled", "preset": "enabled"},
    {"unit_file": "bluetooth.service", "state": "enabled", "preset": "enabled"},
    {"unit_file": "cups.service", "state": "enabled", "preset": "enabled"},
    {"unit_file": "ssh.service", "state": "disabled", "preset": "enabled"},
    {"unit_file": "getty@.service", "state": "enabled", "preset": "enabled"},
])
SYSTEMCTL_PLAIN = """\
  NetworkManager.service   loaded    active   running Network Manager
● cups.service             loaded    failed   failed  CUPS Scheduler
  bluetooth.service        loaded    inactive dead    Bluetooth service
"""


def fake_systemctl(json_ok=True):
    def run(args):
        if "list-unit-files" in args:
            return UNIT_FILES_JSON
        if "--output=json" in args:
            if not json_ok:
                return "Unknown output 'json'."
            return SYSTEMCTL_JSON
        return SYSTEMCTL_PLAIN
    return run


def test_services_parsing():
    rows = services.list_services(fake_systemctl())
    by = {r["name"]: r for r in rows}
    assert set(by) == {"NetworkManager", "bluetooth", "cups", "ssh"}
    assert by["NetworkManager"]["status"] == "Running" and by["NetworkManager"]["startup"] == "Enabled"
    assert by["bluetooth"]["status"] == "Stopped" and by["cups"]["status"] == "Failed"
    assert by["ssh"]["status"] == "Stopped" and by["ssh"]["startup"] == "Disabled"
    plain = {r["name"]: r for r in services.list_services(fake_systemctl(json_ok=False))}
    assert plain["cups"]["status"] == "Failed"
    assert plain["NetworkManager"]["description"] == "Network Manager"


def test_services_control_uses_pkexec():
    calls = []

    class R:
        returncode, stdout, stderr = 0, "", ""

    def run(args, **_kw):
        calls.append(args)
        return R()
    assert services.control("restart", "cups.service", run) == (True, "")
    assert calls == [["pkexec", "systemctl", "restart", "cups.service"]]


def test_descendants():
    ps = [{"pid": 1, "ppid": 0}, {"pid": 5, "ppid": 1}, {"pid": 6, "ppid": 5}, {"pid": 7, "ppid": 6},
          {"pid": 8, "ppid": 1}]
    assert sorted(procs.descendants(ps, 5)) == [5, 6, 7]


def test_real_killer_term_then_kill():
    import subprocess
    import time
    from portals.taskmgr.actions import Actions
    polite = subprocess.Popen(["sleep", "100"])
    stubborn = subprocess.Popen(["sh", "-c", "trap '' TERM; while :; do sleep 0.05; done"])
    time.sleep(0.2)
    t0 = time.monotonic()
    sent, errors = Actions().end_processes([polite.pid, stubborn.pid], grace=0.6)
    assert sorted(sent) == sorted([polite.pid, stubborn.pid]) and errors == []
    assert polite.wait(5) == -15                    # SIGTERM
    assert stubborn.wait(5) == -9                   # SIGKILL after the grace time
    assert time.monotonic() - t0 >= 0.5


# ------------------------------------------------------------------- GUI ---

from PySide6.QtCore import QThreadPool, Qt  # noqa: E402
from PySide6.QtGui import QColor, QPalette  # noqa: E402
from PySide6.QtWidgets import QApplication  # noqa: E402

from portals.taskmgr import app as tapp  # noqa: E402

# An error box would wait for a click forever. Machines without systemd (the
# Debian container in CI) can't list services, so record errors instead.
ERRORS = []
tapp.show_error = lambda _parent, title, text: ERRORS.append((title, text))

_app = QApplication.instance() or QApplication([])
pal = _app.palette()
pal.setColor(QPalette.ColorRole.Highlight, QColor(232, 115, 26))   # Portals Autumn pumpkin
pal.setColor(QPalette.ColorRole.HighlightedText, QColor(255, 255, 255))
_app.setPalette(pal)


class RecordingActions:
    grace = 5.0

    def __init__(self):
        self.calls = []

    def end_processes(self, pids, grace=None):
        self.calls.append(("end", sorted(pids)))
        return pids, []

    def end_capsule(self, capsule):
        self.calls.append(("capsule", capsule))
        return True, ""

    def set_priority(self, pid, nice):
        self.calls.append(("nice", pid, nice))
        return True, ""

    def open_location(self, path):
        self.calls.append(("open", path))
        return True

    def run_task(self, cmd):
        self.calls.append(("run", cmd))
        return True

    def service(self, action, unit):
        self.calls.append(("service", action, unit))
        return True, ""


def settle():
    for _ in range(5):
        QThreadPool.globalInstance().waitForDone(5000)
        _app.processEvents()


def window(page="processes"):
    fp, caps, apps = fresh()
    clock = Clock()
    s = make_sampler(fp, caps, apps, clock)
    w = tapp.TaskManagerWindow(sampler=s, actions=RecordingActions(), start=False, page=page)
    w.resize(1100, 720)
    w.show()
    w.apply_sample(s.sample())
    tick(fp, clock)
    w.apply_sample(s.sample())
    w._fake = (fp, clock, s)
    settle()
    return w


def shot(w, name):
    _app.processEvents()
    w.grab().save(os.path.join(SCREENS, name))


def find_row(w, text):
    pg = w.page("processes")
    m = pg.model
    for r in range(m.rowCount()):
        sec = m.index(r, 0)
        for g in range(m.rowCount(sec)):
            gi = m.index(g, 0, sec)
            if gi.data().startswith(text):
                return gi
    return None


def test_every_page_builds():
    w = window()
    for key, _cls in tapp.PAGES:
        w.set_page(key)
        settle()
        assert w.stack.currentWidget() is w.page(key)
    assert tapp.main(["--help"]) == 0
    w.close()


def test_processes_sections_and_heat():
    w = window()
    m = w.page("processes").model
    secs = [m.index(r, 0).data() for r in range(m.rowCount())]
    assert secs == ["Apps (3)", "Windows programs (2)", "Background processes (5)",
                    "System processes (3)"], secs
    ff = find_row(w, "Firefox ESR")
    assert ff.data() == "Firefox ESR (3)"
    assert ff.siblingAtColumn(2).data() == "12.0%"
    from portals.taskmgr.models import HEAT_ROLE
    assert math.isclose(ff.siblingAtColumn(2).data(HEAT_ROLE), 12.0 / 50)
    assert ff.siblingAtColumn(1).data(HEAT_ROLE) is None
    assert "CPU" in m.headerData(2, Qt.Orientation.Horizontal)
    w.close()


def test_end_task_asks_then_kills():
    w = window()
    pg = w.page("processes")
    asked = []
    orig = tapp.ask_yes_no
    try:
        tapp.ask_yes_no = lambda *a, **k: asked.append(a[2]) or False
        pg.view.setCurrentIndex(find_row(w, "Firefox ESR"))
        pg.end_task()
        settle()
        assert asked and "Firefox ESR" in asked[0]
        assert w.actions.calls == []                                      # cancelled
        tapp.ask_yes_no = lambda *a, **k: True
        pg.end_task()
        settle()
        assert w.actions.calls == [("end", [1000, 1010, 1011])]
        # a Windows program ends its whole capsule through wineserver -k
        pg.view.setCurrentIndex(find_row(w, "Notepad++"))
        assert pg.end_btn.isEnabled()
        pg.end_task()
        settle()
        assert w.actions.calls[-1] == ("capsule", "notepadpp")
        # details: end process tree
        w.set_page("details")
        d = w.page("details")
        d.select_pid(1200)
        d.end_tree()
        settle()
        assert w.actions.calls[-1] == ("end", [1200, 1201])
        d.set_priority(10)
        assert w.actions.calls[-1] == ("nice", 1200, 10)
    finally:
        tapp.ask_yes_no = orig
    w.close()


def test_search_filters():
    w = window()
    pg = w.page("processes")
    w.search.setText("notepad")
    m = pg.model
    secs = [m.index(r, 0).data() for r in range(m.rowCount())]
    assert secs == ["Windows programs (1)"]
    w.search.setText("1201")       # PID finds the Konsole group
    assert find_row(w, "Konsole") is not None
    w.search.setText("")
    w.set_page("details")
    w.search.setText("firefox")
    d = w.page("details")
    assert sorted(r["pid"] for r in d.model.rows) == [1000, 1010, 1011]
    w.search.setText("")
    w.close()


def test_selection_survives_refresh():
    w = window()
    pg = w.page("processes")
    pg.view.setCurrentIndex(find_row(w, "Konsole"))
    pg.view.setExpanded(find_row(w, "Firefox ESR"), True)
    fp, clock, s = w._fake
    tick(fp, clock)
    w.apply_sample(s.sample())
    assert pg.selected_key() == "app:org.kde.konsole.desktop"
    assert pg.view.isExpanded(find_row(w, "Firefox ESR"))
    w.close()


def test_live_refresh_in_worker():
    """The real sampler on this machine, through the timer and worker thread."""
    import time
    w = tapp.TaskManagerWindow(actions=RecordingActions(), interval=300)
    t0 = time.monotonic()
    while time.monotonic() - t0 < 2.0:
        _app.processEvents()
        time.sleep(0.02)
    s = w.last_sample
    assert s and s["procs"] and s["system"]["memory"]["total"] > 0
    assert w.page("processes").model.rowCount() >= 1
    w.timer.stop()
    settle()
    w.close()
    t = time.monotonic()
    Sampler().sample()
    print(f"     one real sample took {1000 * (time.monotonic() - t):.0f} ms")


def test_run_new_task():
    w = window()
    orig = tapp.ask_text
    try:
        tapp.ask_text = lambda *a: "kcalc"
        w.run_new_task()
        assert w.actions.calls[-1] == ("run", "kcalc")
    finally:
        tapp.ask_text = orig
    w.close()


def test_services_page_confirms():
    w = window()
    sp = w.page("services")
    sp.lister = lambda: services.list_services(fake_systemctl())
    w.set_page("services")
    settle()
    r = sp.model.row_for_key("bluetooth.service")
    sp.view.selectRow(r)
    assert sp.start_btn.isEnabled() and not sp.stop_btn.isEnabled()
    orig = tapp.ask_yes_no
    try:
        tapp.ask_yes_no = lambda *a, **k: True
        sp.control("start")
        settle()
        assert w.actions.calls[-1] == ("service", "start", "bluetooth.service")
    finally:
        tapp.ask_yes_no = orig
    w.close()


def test_startup_page_toggle():
    sdir = os.path.join(os.environ["XDG_CONFIG_DIRS"], "autostart")
    write_desktop(sdir, "zz-toggle.desktop", Type="Application", Name="Zz Toggle", Exec="true")
    w = window("startup")
    sp = w.page("startup")
    settle()
    r = sp.model.row_for_key("zz-toggle.desktop")
    sp.view.selectRow(r)
    assert sp.toggle_btn.text() == "Disable"
    sp.toggle()
    assert sp.selected()["status"] == "Disabled" and sp.toggle_btn.text() == "Enable"
    sp.toggle()
    os.remove(os.path.join(sdir, "zz-toggle.desktop"))
    os.remove(os.path.join(os.environ["XDG_CONFIG_HOME"], "autostart", "zz-toggle.desktop"))
    w.close()


# ------------------------------------------------------------ screenshots ---

def _perf_window():
    """Performance page with 60 s of synthetic history on top of this machine's
    real CPU/memory/disk facts."""
    real = Sampler()
    real.sample()
    w = window("performance")
    fp, clock, s = w._fake
    base = s.sample()
    sysd = real.sample()["system"]
    ncpu = max(4, len(sysd["cpus"]))
    for i in range(61):
        x = dict(base)
        sd = dict(sysd)
        sd["cpu"] = 22 + 14 * math.sin(i / 6) + 8 * math.sin(i / 2.3)
        sd["cpus"] = [max(0, min(100, sd["cpu"] + 15 * math.sin(i / 3 + k))) for k in range(ncpu)]
        sd["cpuinfo"] = dict(sysd["cpuinfo"], logical=ncpu)
        m = dict(sysd["memory"])
        m["used"] = int(m["total"] * (0.42 + 0.03 * math.sin(i / 10)))
        m["available"] = m["total"] - m["used"]
        sd["memory"] = m
        sd["disks"] = [dict(d, active=max(0, 12 * math.sin(i / 4)), read=max(0, 4e6 * math.sin(i / 5)),
                            write=max(0, 2e6 * math.cos(i / 3))) for d in sysd["disks"][:1]]
        sd["nets"] = [dict(n, recv=max(0, 3e5 * math.sin(i / 4) + 2e5), send=4e4 + 2e4 * math.sin(i))
                      for n in sysd["nets"]]
        sd["processes"], sd["threads"] = 214, 1873
        x["system"] = sd
        w.apply_sample(x)
    return w


def test_screens():
    w = window()
    pg = w.page("processes")
    pg.view.setExpanded(find_row(w, "Notepad++"), True)
    pg.view.setCurrentIndex(find_row(w, "Firefox ESR"))
    shot(w, "processes.png")
    w.close()

    w = _perf_window()
    w.page("performance").select("cpu")
    shot(w, "performance-cpu.png")
    w.page("performance").cpu[1].per_core.setChecked(True)
    shot(w, "performance-cpu-cores.png")
    w.page("performance").select("mem")
    shot(w, "performance-memory.png")
    w.close()

    sdir = os.path.join(os.environ["XDG_CONFIG_DIRS"], "autostart")
    for f, name, ex, icon in (("org.kde.discover.notifier.desktop", "Discover Notifier",
                               "/usr/lib/x86_64-linux-gnu/libexec/DiscoverNotifier", "plasmadiscover"),
                              ("nextcloud.desktop", "Nextcloud", "nextcloud --background", "Nextcloud"),
                              ("org.kde.kdeconnect.daemon.desktop", "KDE Connect",
                               "/usr/bin/kdeconnectd", "kdeconnect"),
                              ("portals-theme.desktop", "Portals light/dark switch", "portals theme",
                               "preferences-desktop-theme"),
                              ("xdg-user-dirs.desktop", "User folders update", "xdg-user-dirs-update",
                               "")):
        write_desktop(sdir, f, Type="Application", Name=name, Exec=ex, Icon=icon)
    write_desktop(os.path.join(os.environ["XDG_CONFIG_HOME"], "autostart"), "nextcloud.desktop",
                  Type="Application", Name="Nextcloud", Exec="nextcloud --background", Hidden="true")
    w = window("startup")
    settle()
    st = w.page("startup")
    st.view.selectRow(st.model.row_for_key("nextcloud.desktop"))
    shot(w, "startup.png")
    w.close()

    w = window("details")
    w.page("details").select_pid(1000)
    shot(w, "details.png")
    w.close()

    w = window()
    sp = w.page("services")
    sp.lister = lambda: services.merge(services.parse_units_json(json.dumps([
        {"unit": u + ".service", "load": "loaded", "active": a, "sub": "running" if a == "active" else "dead",
         "description": d} for u, a, d in (
            ("NetworkManager", "active", "Network Manager"), ("bluetooth", "active", "Bluetooth service"),
            ("cups", "inactive", "CUPS Scheduler"), ("dbus", "active", "D-Bus System Message Bus"),
            ("polkit", "active", "Authorization Manager"), ("sddm", "active", "Simple Desktop Display Manager"),
            ("snapper-timeline", "inactive", "Timeline of Snapper Snapshots"),
            ("systemd-journald", "active", "Journal Service"), ("systemd-logind", "active", "User Login Management"),
            ("systemd-udevd", "active", "Rule-based Manager for Device Events and Files"),
            ("upower", "active", "Daemon for power management"), ("ssh", "failed", "OpenBSD Secure Shell server"),
            ("portals-update", "inactive", "Portals updates"), ("plymouth-quit", "inactive", "Terminate Plymouth Boot Screen"),
        )])), {"NetworkManager.service": "enabled", "bluetooth.service": "enabled", "cups.service": "disabled",
               "dbus.service": "static", "ssh.service": "enabled", "portals-update.service": "static"})
    w.set_page("services")
    settle()
    sp.view.selectRow(sp.model.row_for_key("cups.service"))
    shot(w, "services.png")
    w.close()

    w = window("history")
    shot(w, "history.png")
    w.set_page("users")
    settle()
    shot(w, "users.png")
    w.close()


if __name__ == "__main__":
    failed = 0
    for name, fn in list(globals().items()):
        if name.startswith("test_") and callable(fn):
            try:
                fn()
                print(f"ok   {name}")
            except Exception:  # noqa: BLE001
                failed += 1
                import traceback
                traceback.print_exc()
                print(f"FAIL {name}")
    sys.exit(1 if failed else 0)
