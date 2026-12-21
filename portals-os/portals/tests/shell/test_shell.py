"""Unit tests for the Portals shell (portals/lib/portals/shell).

    python3 portals/tests/shell/test_shell.py         (offscreen; PySide6 >= 6.5)

The D-Bus tests start a private dbus-daemon (skipped if there is none).
"""
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import xml.etree.ElementTree as ET

os.environ["QT_QPA_PLATFORM"] = "offscreen"
os.environ.setdefault("QT_QUICK_BACKEND", "software")
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fixtures  # noqa: E402

sys.path.insert(0, fixtures.LIB)

from PySide6.QtCore import QEventLoop, Qt, QTimer  # noqa: E402
from PySide6.QtGui import QGuiApplication  # noqa: E402

from portals.shell import config, desktop_entries as D, power, quicksettings as Q, toplevels  # noqa: E402

APP = QGuiApplication.instance() or QGuiApplication([sys.argv[0]])


def spin(ms=50):
    loop = QEventLoop()
    QTimer.singleShot(ms, loop.quit)
    loop.exec()


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


# ---------------------------------------------------------------- desktop files

class DesktopFiles(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.home = os.path.join(self.tmp, "home")
        self.sys = os.path.join(self.tmp, "sys")
        self.env = {"XDG_DATA_HOME": self.home, "XDG_DATA_DIRS": self.sys, "XDG_CURRENT_DESKTOP": "Portals:KDE",
                    "LANG": "de_DE.UTF-8", "PATH": "/usr/bin:/bin", "HOME": self.tmp}

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def app(self, base, rel, body):
        write(os.path.join(base, "applications", rel), "[Desktop Entry]\nType=Application\n" + body)

    def test_escapes_and_lists(self):
        self.assertEqual(D.unescape(r"a\sb\nc\\d\x"), "a b\nc\\d\\x")
        self.assertEqual(D.split_list(r"a;b\;c;;d;"), ["a", "b;c", "d"])

    def test_index_rules(self):
        self.app(self.sys, "editor.desktop", "Name=Editor\nName[de]=Bearbeiter\nGenericName=Text Editor\n"
                 "Keywords=notes;write;\nExec=editor %F\nIcon=accessories-text-editor\n")
        self.app(self.sys, "kde/konsole.desktop", "Name=Konsole\nExec=konsole\n")
        self.app(self.sys, "masked.desktop", "Name=Masked\nExec=masked\n")
        self.app(self.home, "masked.desktop", "Name=Masked\nExec=masked\nHidden=true\n")
        self.app(self.sys, "nodisplay.desktop", "Name=Helper\nExec=helper\nNoDisplay=true\n")
        self.app(self.sys, "gnome.desktop", "Name=Gnome Thing\nExec=g\nOnlyShowIn=GNOME;\n")
        self.app(self.sys, "notkde.desktop", "Name=Not KDE\nExec=n\nNotShowIn=KDE;\n")
        self.app(self.sys, "kdeonly.desktop", "Name=KDE Thing\nExec=k\nOnlyShowIn=KDE;\n")
        self.app(self.sys, "tryexec.desktop", "Name=Missing\nExec=nope\nTryExec=/nonexistent/nope\n")
        write(os.path.join(self.sys, "applications", "url.desktop"), "[Desktop Entry]\nType=Link\nName=Web\nURL=x\n")
        idx = D.AppIndex(env=self.env)
        names = [e.name for e in idx.visible()]
        self.assertEqual(names, ["Bearbeiter", "KDE Thing", "Konsole"])
        self.assertIsNotNone(idx.get("kde-konsole.desktop"), "sub-folder ids use '-'")
        self.assertIsNone(idx.get("masked.desktop"), "Hidden=true in a higher dir hides the id")
        self.assertIsNotNone(idx.get("nodisplay"), "NoDisplay apps still resolve (taskbar)")
        self.assertIsNotNone(idx.get("applications:editor.desktop"))
        self.assertEqual(idx.get("editor").keywords, ["notes", "write"])

    def test_search_ranking(self):
        for did, name, generic, kw in [("a", "Firefox ESR", "Web Browser", "internet;"),
                                       ("b", "Thunderbird", "Mail Client", "email;"),
                                       ("c", "Web Tool", "Utility", ""),
                                       ("d", "Archive", "File Archiver", "zip;")]:
            self.app(self.sys, did + ".desktop", f"Name={name}\nGenericName={generic}\nKeywords={kw}\nExec={did}\n")
        idx = D.AppIndex(env=dict(self.env, LANG="C"))
        self.assertEqual([e.name for e in idx.search("web")], ["Web Tool", "Firefox ESR"])
        self.assertEqual([e.name for e in idx.search("fire")], ["Firefox ESR"])
        self.assertEqual([e.name for e in idx.search("zip")], ["Archive"])
        self.assertEqual([e.name for e in idx.search("mail")], ["Thunderbird"])
        self.assertEqual(idx.search("   "), [])

    def test_app_id_mapping(self):
        self.app(self.sys, "org.mozilla.firefox.desktop", "Name=Firefox\nExec=firefox\nStartupWMClass=firefox-esr\n")
        self.app(self.sys, "org.kde.kate.desktop", "Name=Kate\nExec=kate -b %U\n")
        self.app(self.sys, "portals-files.desktop", "Name=Files\nExec=portals files\n")
        idx = D.AppIndex(env=self.env)
        self.assertEqual(idx.for_app_id("firefox-esr").name, "Firefox")
        self.assertEqual(idx.for_app_id("kate").name, "Kate")
        self.assertEqual(idx.for_app_id("org.kde.kate").name, "Kate")
        self.assertEqual(idx.for_app_id("portals-files").name, "Files")
        self.assertIsNone(idx.for_app_id("unknown-app"))

    def test_exec_parsing(self):
        self.assertEqual(D.parse_exec('foo "a b" c\\\\sd'), ["foo", "a b", "csd"])
        self.assertEqual(D.parse_exec(r'sh -c "echo \"hi\" \$HOME"'), ["sh", "-c", 'echo "hi" $HOME'])
        self.assertEqual(D.parse_exec(r"wine C:\\\\Program\sFiles\\\\x.exe"), ["wine", r"C:\Program", r"Files\x.exe"])
        with self.assertRaises(D.ExecError):
            D.parse_exec('foo "bar')

    def test_field_codes(self):
        self.app(self.sys, "e.desktop", "Name=Editor\nExec=editor --name=%c %i %U --log=%%x %d %k\nIcon=ed\n")
        e = D.AppIndex(env=self.env).get("e")
        argv = D.expand_exec(e, ["/tmp/a b.txt", "https://example.org/x"])
        self.assertEqual(argv[:4], ["editor", "--name=Editor", "--icon", "ed"])
        self.assertEqual(argv[4:6], ["file:///tmp/a%20b.txt", "https://example.org/x"])
        self.assertEqual(argv[6], "--log=%x")
        self.assertEqual(argv[7], e.path)                # %k; %d dropped
        e.exec = "viewer %f"
        self.assertEqual(D.expand_exec(e, ["file:///tmp/a%20b.txt"]), ["viewer", "/tmp/a b.txt"])
        self.assertEqual(D.expand_exec(e, []), ["viewer"])
        e.exec = "multi %F"
        self.assertEqual(D.expand_exec(e, ["/x", "/y"]), ["multi", "/x", "/y"])

    def test_launch_command(self):
        self.app(self.sys, "t.desktop", "Name=Top\nExec=htop\nTerminal=true\nPath=/tmp\n"
                 "Actions=new;\n\n[Desktop Action new]\nName=New\nExec=htop --new\n")
        e = D.AppIndex(env=self.env).get("t")
        env = dict(self.env, PORTALS_TERMINAL="sh", XDG_RUNTIME_DIR="")
        argv, cwd = D.launch_command(e, env=env)
        self.assertEqual(argv, ["sh", "-e", "htop"])
        self.assertEqual(cwd, "/tmp")
        argv, _ = D.launch_command(e, action="new", env=env)
        self.assertEqual(argv[-2:], ["htop", "--new"])
        # systemd scope when a user manager is there
        run = os.path.join(self.tmp, "run")
        os.makedirs(os.path.join(run, "systemd"))
        fake_bin = os.path.join(self.tmp, "bin")
        write(os.path.join(fake_bin, "systemd-run"), "#!/bin/sh\n")
        os.chmod(os.path.join(fake_bin, "systemd-run"), 0o755)
        argv, _ = D.launch_command(e, env=dict(env, XDG_RUNTIME_DIR=run, PATH=fake_bin + ":/bin"))
        self.assertEqual(argv[:4], ["systemd-run", "--user", "--scope", "--quiet"])
        self.assertTrue(any(a.startswith("--unit=app-portals-t-") for a in argv))
        self.assertEqual(argv[argv.index("--") + 1:], ["sh", "-e", "htop"])

    def test_launch_uses_new_session(self):
        self.app(self.sys, "p.desktop", "Name=P\nExec=prog %u\n")
        e = D.AppIndex(env=self.env).get("p")
        seen = {}

        def popen(argv, **kw):
            seen.update(kw, argv=argv)
            return object()
        D.launch(e, ["/tmp/x"], env=dict(self.env, XDG_RUNTIME_DIR="", DESKTOP_STARTUP_ID="old"), popen=popen)
        self.assertEqual(seen["argv"], ["prog", "file:///tmp/x"])
        self.assertTrue(seen["start_new_session"])
        self.assertNotIn("DESKTOP_STARTUP_ID", seen["env"])
        self.assertEqual(seen["env"]["GIO_LAUNCHED_DESKTOP_FILE"], e.path)


# ---------------------------------------------------------------- config

def kcfg_default(path, name):
    ns = {"k": "http://www.kde.org/standards/kcfg/1.0"}
    for e in ET.parse(path).getroot().iter("{http://www.kde.org/standards/kcfg/1.0}entry"):
        if e.get("name") == name:
            return e.find("k:default", ns).text
    return None


class Config(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.env = {"XDG_CONFIG_HOME": self.tmp, "HOME": self.tmp}

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_defaults_match_the_plasma_widgets(self):
        base = os.path.join(fixtures.ROOT, "share", "plasma", "plasmoids")
        tb = kcfg_default(os.path.join(base, "org.portals.taskbar", "contents", "config", "main.xml"), "launchers")
        st = kcfg_default(os.path.join(base, "org.portals.start", "contents", "config", "main.xml"), "favorites")
        self.assertEqual(config.TASKBAR_DEFAULT, [config.normalize_id(x) for x in tb.split(",")])
        self.assertEqual(config.START_DEFAULT, [config.normalize_id(x) for x in st.split(",")])
        self.assertEqual(config.TASKBAR_DEFAULT, ["portals-files.desktop", "portals-dimensions.desktop",
                                                  "portals-terminal.desktop", "portals-apps.desktop"])

    def test_save_load_and_normalize(self):
        c = config.ShellConfig(env=self.env)
        self.assertEqual(c.taskbar_launchers, config.TASKBAR_DEFAULT)
        c.taskbar_launchers = ["applications:a.desktop", "b", "a.desktop", "file:///usr/share/applications/c.desktop"]
        c2 = config.ShellConfig(env=self.env)
        self.assertEqual(c2.taskbar_launchers, ["a.desktop", "b.desktop", "c.desktop"])
        self.assertEqual(c2.start_favorites, config.START_DEFAULT)

    def test_imports_plasma_taskbar_pins(self):
        write(os.path.join(self.tmp, "plasma-org.kde.plasma.desktop-appletsrc"),
              "[Containments][2][Applets][5]\nplugin=org.portals.taskbar\n\n"
              "[Containments][2][Applets][5][Configuration][General]\n"
              "launchers=applications:portals-files.desktop,applications:org.kde.kate.desktop\n")
        c = config.ShellConfig(env=self.env)
        self.assertEqual(c.taskbar_launchers, ["portals-files.desktop", "org.kde.kate.desktop"])


# ---------------------------------------------------------------- wayland client

class FakeCompositor:
    """Server end of a socketpair speaking just enough Wayland."""

    def __init__(self, sock):
        self.sock = sock
        self.buf = b""

    def send(self, obj, opcode, payload=b""):
        self.sock.sendall(toplevels.message(obj, opcode, payload))

    def requests(self):
        self.sock.setblocking(False)
        try:
            while True:
                chunk = self.sock.recv(65536)
                if not chunk:
                    break
                self.buf += chunk
        except BlockingIOError:
            pass
        out = []
        while len(self.buf) >= 8:
            obj, word = struct.unpack_from("<II", self.buf)
            size = word >> 16
            out.append((obj, word & 0xFFFF, self.buf[8:size]))
            self.buf = self.buf[size:]
        return out


def state_array(*states):
    return toplevels.enc_array(b"".join(struct.pack("<I", s) for s in states))


class ForeignToplevel(unittest.TestCase):
    def setUp(self):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv = FakeCompositor(b)
        self.client = toplevels.ForeignToplevelClient(sock=a)
        self.events = []
        self.client.on_changed = lambda t: self.events.append(("changed", t.as_dict()))
        self.client.on_closed = lambda t: self.events.append(("closed", t.id))
        self.client.on_ready = lambda ok: self.events.append(("ready", ok))

    def handshake(self):
        reqs = self.srv.requests()
        self.assertEqual(reqs[0][:2], (1, 1))          # wl_display.get_registry
        registry = struct.unpack("<I", reqs[0][2])[0]
        self.assertEqual(reqs[1][:2], (1, 0))          # wl_display.sync
        callback = struct.unpack("<I", reqs[1][2])[0]
        enc = toplevels
        self.srv.send(registry, 0, enc.enc_uint(7) + enc.enc_string("wl_seat") + enc.enc_uint(8))
        self.srv.send(registry, 0, enc.enc_uint(9) + enc.enc_string("zwlr_foreign_toplevel_manager_v1") +
                      enc.enc_uint(3))
        self.srv.send(callback, 0, enc.enc_uint(0))
        self.client.dispatch()
        binds = [r for r in self.srv.requests() if r[0] == registry]
        self.assertEqual(len(binds), 2)
        return registry

    def test_protocol(self):
        self.handshake()
        self.assertEqual(self.events, [("ready", True)])
        mgr, seat = self.client.manager, self.client.seat
        self.assertTrue(mgr and seat)
        enc = toplevels
        h = 0xFF000001
        self.srv.send(mgr, 0, enc.enc_uint(h))                       # toplevel
        self.srv.send(h, 0, enc.enc_string("notes.md — Kate"))      # title
        self.srv.send(h, 1, enc.enc_string("org.kde.kate"))          # app_id
        self.srv.send(h, 4, state_array(toplevels.STATE_ACTIVATED, toplevels.STATE_MAXIMIZED))
        self.client.dispatch()
        self.assertEqual(self.events[1:], [], "nothing before done")
        self.srv.send(h, 5)                                          # done
        self.client.dispatch()
        kind, info = self.events[-1]
        self.assertEqual((kind, info["title"], info["app_id"], info["active"], info["maximized"]),
                         ("changed", "notes.md — Kate", "org.kde.kate", True, True))
        # requests
        self.client.activate(h)
        self.client.set_minimized(h, True)
        self.client.set_minimized(h, False)
        self.client.close(h)
        reqs = self.srv.requests()
        self.assertEqual([(o, op) for o, op, _ in reqs], [(h, 4), (h, 2), (h, 3), (h, 5)])
        self.assertEqual(struct.unpack("<I", reqs[0][2])[0], seat)
        # closed -> client destroys the handle
        self.srv.send(h, 6)
        self.client.dispatch()
        self.assertEqual(self.events[-1], ("closed", h))
        self.assertEqual(self.srv.requests()[-1][:2], (h, 7))

    def test_split_messages_and_no_protocol(self):
        reqs = self.srv.requests()
        cb = struct.unpack("<I", reqs[1][2])[0]
        data = toplevels.message(cb, 0, toplevels.enc_uint(0))
        self.client.feed(data[:5])
        self.assertEqual(self.events, [])
        self.client.feed(data[5:])
        self.assertEqual(self.events, [("ready", False)])

    def test_model_with_real_client(self):
        from portals.shell import tasks
        self.handshake()
        backend = tasks.ForeignToplevelBackend(client=self.client)
        idx = D.AppIndex(dirs=[], desktops=[])
        cfg = config.ShellConfig(path=os.path.join(tempfile.mkdtemp(), "s.json"))
        model = tasks.TasksModel(idx, cfg, backend)
        enc = toplevels
        for h, title, app in [(0xFF000001, "a", "foot"), (0xFF000002, "b", "foot")]:
            self.srv.send(self.client.manager, 0, enc.enc_uint(h))
            self.srv.send(h, 0, enc.enc_string(title))
            self.srv.send(h, 1, enc.enc_string(app))
            self.srv.send(h, 4, state_array())
            self.srv.send(h, 5)
        self.client.dispatch()
        self.assertEqual(model.rowCount(), 1)
        top = model.index(0, 0)
        self.assertTrue(model.data(top, tasks.ROLES["IsGroupParent"]))
        self.assertEqual(model.rowCount(top), 2)
        model.requestToggleMinimized(model.makeModelIndex(0, 1))
        reqs = self.srv.requests()
        self.assertEqual((reqs[-1][0], reqs[-1][1]), (0xFF000002, 2))


class Handshake:
    """Registry globals + first sync for a client on a FakeCompositor."""

    def handshake(self, globals_):
        reqs = self.srv.requests()
        registry = struct.unpack("<I", reqs[0][2])[0]
        callback = struct.unpack("<I", reqs[1][2])[0]
        enc = toplevels
        for name, (iface, version) in enumerate(globals_, 1):
            self.srv.send(registry, 0, enc.enc_uint(name) + enc.enc_string(iface) + enc.enc_uint(version))
        self.srv.send(callback, 0, enc.enc_uint(0))
        self.client.dispatch()
        binds = {}
        for obj, op, body in self.srv.requests():
            if obj == registry and op == 0:
                r = toplevels._Reader(body)
                name, iface, version, oid = r.uint(), r.string(), r.uint(), r.uint()
                binds[iface] = (oid, version)
        self.registry = registry
        return binds


class OutputsAndSelection(Handshake, unittest.TestCase):
    def setUp(self):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv = FakeCompositor(b)
        self.client = toplevels.ForeignToplevelClient(sock=a)

    def test_wlr_preferred_and_outputs(self):
        from portals.shell import tasks
        binds = self.handshake([("wl_seat", 7), ("org_kde_plasma_window_management", 16),
                                ("zwlr_foreign_toplevel_manager_v1", 3), ("wl_output", 4), ("wl_output", 4)])
        self.assertEqual(self.client.protocol, "wlr")
        self.assertNotIn("org_kde_plasma_window_management", binds, "wlr-foreign-toplevel wins")
        enc = toplevels
        out1, out2 = sorted(oid for oid, o in self.client.outputs.items())
        for oid, name in ((out1, "DP-1"), (out2, "HDMI-A-1")):
            self.srv.send(oid, 4, enc.enc_string(name))
            self.srv.send(oid, 2)
        backend = tasks.ForeignToplevelBackend(client=self.client)
        idx = D.AppIndex(dirs=[], desktops=[])
        cfg = config.ShellConfig(path=os.path.join(tempfile.mkdtemp(), "s.json"))
        on_dp = tasks.TasksModel(idx, cfg, backend)
        on_dp.window_filter = lambda w: "DP-1" in w.outputs
        on_hdmi = tasks.TasksModel(idx, cfg, backend)
        on_hdmi.window_filter = lambda w: "HDMI-A-1" in w.outputs
        h = 0xFF000001
        self.srv.send(self.client.manager, 0, enc.enc_uint(h))
        self.srv.send(h, 0, enc.enc_string("Kate"))
        self.srv.send(h, 1, enc.enc_string("org.kde.kate"))
        self.srv.send(h, 2, enc.enc_uint(out2))              # output_enter
        self.srv.send(h, 4, state_array())
        self.srv.send(h, 5)
        self.client.dispatch()
        self.assertEqual(backend.find(h).outputs, {"HDMI-A-1"})
        self.assertEqual((on_dp.rowCount(), on_hdmi.rowCount()), (0, 1))
        # moved to the other monitor
        self.srv.send(h, 3, enc.enc_uint(out2))
        self.srv.send(h, 2, enc.enc_uint(out1))
        self.srv.send(h, 5)
        self.client.dispatch()
        self.assertEqual((on_dp.rowCount(), on_hdmi.rowCount()), (1, 0))
        # DP-1 unplugged: the window is on no known output any more
        self.srv.send(self.registry, 1, enc.enc_uint(4))     # global_remove (4th global: first wl_output)
        self.client.dispatch()
        self.assertEqual(backend.find(h).outputs, frozenset())
        self.assertIn((out1, 0), [(o, op) for o, op, _ in self.srv.requests()], "wl_output.release")

    def test_plasma_window_management(self):
        from portals.shell import plasmawindows as P, tasks
        binds = self.handshake([("wl_seat", 7), ("org_kde_plasma_window_management", 18)])
        self.assertEqual(self.client.protocol, "kde")
        mgr, version = binds["org_kde_plasma_window_management"]
        self.assertEqual((mgr, version), (self.client.manager, 16), "bound at version 16")
        events = []
        screens = [("DP-1", (0, 0, 1280, 800)), ("HDMI-A-1", (1280, 0, 1920, 1080))]
        backend = tasks.ForeignToplevelBackend(client=self.client, screens=lambda: screens)
        self.client.on_changed, chained = (lambda t: (events.append(t.as_dict()), chained(t))), self.client.on_changed
        enc = toplevels
        self.srv.send(mgr, 1, enc.enc_uint(41))                                  # window (ignored >= 13)
        self.srv.send(mgr, 4, enc.enc_uint(41) + enc.enc_string("uuid-kate"))   # window_with_uuid
        self.client.dispatch()
        reqs = self.srv.requests()
        self.assertEqual([(o, op) for o, op, _ in reqs], [(mgr, 2)], "get_window_by_uuid only")
        r = toplevels._Reader(reqs[0][2])
        wid, uuid = r.uint(), r.string()
        self.assertEqual(uuid, "uuid-kate")
        self.srv.send(wid, 0, enc.enc_string("notes.md — Kate"))
        self.srv.send(wid, 1, enc.enc_string("org.kde.kate"))
        self.srv.send(wid, 2, enc.enc_uint(P.ACTIVE | P.MAXIMIZED | P.CLOSEABLE | P.DEMANDS_ATTENTION))
        self.srv.send(wid, 4, enc.enc_string("kate"))
        self.srv.send(wid, 8, enc.enc_int(1400) + enc.enc_int(100) + enc.enc_uint(800) + enc.enc_uint(600))
        self.client.dispatch()
        self.assertEqual(events, [], "nothing before initial_state")
        self.srv.send(wid, 6)                                                    # initial_state
        self.client.dispatch()
        self.assertEqual(events[-1]["title"], "notes.md — Kate")
        self.assertTrue(events[-1]["active"] and events[-1]["maximized"])
        w = backend.find(wid)
        self.assertEqual((w.app_id, w.icon, w.attention, w.outputs), ("org.kde.kate", "kate", True,
                                                                      frozenset(["HDMI-A-1"])))
        # later changes come one by one
        self.srv.send(wid, 2, enc.enc_uint(P.MINIMIZED))
        self.client.dispatch()
        self.assertTrue(backend.find(wid).minimized and not backend.find(wid).active)
        # requests
        backend.activate(wid)                 # minimized: unminimize, then activate
        backend.set_minimized(wid, True)
        backend.set_maximized(wid, False)
        backend.close(wid)
        self.assertTrue(backend.show_desktop(True))
        got = [(o, op, struct.unpack("<" + "I" * (len(b) // 4), b)) for o, op, b in self.srv.requests()]
        self.assertEqual(got, [(wid, 0, (P.MINIMIZED, 0)), (wid, 0, (P.ACTIVE, P.ACTIVE)),
                               (wid, 0, (P.MINIMIZED, P.MINIMIZED)), (wid, 0, (P.MAXIMIZED, 0)), (wid, 4, ()),
                               (mgr, 0, (1,))])
        # skip-taskbar windows (plasmashell's own) are not listed
        idx = D.AppIndex(dirs=[], desktops=[])
        model = tasks.TasksModel(idx, config.ShellConfig(path=os.path.join(tempfile.mkdtemp(), "s.json")), backend)
        self.assertEqual(model.rowCount(), 1)
        self.assertEqual(model.data(model.index(0, 0), Qt.DecorationRole), "kate", "icon from the compositor")
        self.srv.send(mgr, 4, enc.enc_uint(42) + enc.enc_string("uuid-panel"))
        self.client.dispatch()
        pid = [struct.unpack_from("<I", b)[0] for o, op, b in self.srv.requests() if op == 2][0]
        self.srv.send(pid, 1, enc.enc_string("org.kde.plasmashell"))
        self.srv.send(pid, 2, enc.enc_uint(P.SKIP_TASKBAR))
        self.srv.send(pid, 6)
        self.client.dispatch()
        self.assertEqual(model.rowCount(), 1)
        # unmapped: gone, object destroyed
        self.srv.send(wid, 5)
        self.client.dispatch()
        self.assertIsNone(backend.find(wid))
        self.assertIn((wid, 7), [(o, op) for o, op, _ in self.srv.requests()])

    def test_plasma_old_version_uses_internal_ids(self):
        binds = self.handshake([("org_kde_plasma_window_management", 10)])
        mgr = binds["org_kde_plasma_window_management"][0]
        self.srv.send(mgr, 1, toplevels.enc_uint(7))
        self.client.dispatch()
        reqs = self.srv.requests()
        self.assertEqual([(o, op) for o, op, _ in reqs], [(mgr, 1)])
        self.assertEqual(struct.unpack("<II", reqs[0][2])[1], 7)

    def test_screen_for_rect(self):
        from portals.shell import tasks
        screens = [("A", (0, 0, 1000, 800)), ("B", (1000, 0, 1000, 800))]
        self.assertEqual(tasks.screen_for_rect((900, 10, 400, 300), screens), "B")
        self.assertEqual(tasks.screen_for_rect((100, 10, 400, 300), screens), "A")
        self.assertIsNone(tasks.screen_for_rect((5000, 10, 4, 3), screens))
        self.assertIsNone(tasks.screen_for_rect(None, screens))


# ---------------------------------------------------------------- tasks model

class Tasks(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        os.environ.update(fixtures.make_xdg(self.tmp))
        from portals.shell import tasks
        self.tasks = tasks
        self.idx = D.AppIndex()
        self.cfg = config.ShellConfig()
        self.wb = tasks.WindowBackend()
        self.launched = []
        self.model = tasks.TasksModel(self.idx, self.cfg, self.wb, self.launched.append)

    def rows(self):
        m = self.model
        return [(m.data(m.index(r, 0), Qt.DisplayRole), m.data(m.index(r, 0), self.tasks.ROLES["IsLauncher"]))
                for r in range(m.rowCount())]

    def test_pins_windows_groups(self):
        self.assertEqual([r[0] for r in self.rows()], ["Files", "Dimensions", "Terminal", "Portals Apps"])
        self.wb.upsert(1, app_id="portals-dimensions", title="Portals — Dimensions", active=True)
        self.wb.upsert(2, app_id="org.kde.kate", title="notes.md — Kate")
        self.wb.upsert(3, app_id="weird", title="Weird")
        self.assertEqual(self.rows(), [("Files", True), ("Portals — Dimensions", False), ("Terminal", True),
                                       ("Portals Apps", True), ("notes.md — Kate", False), ("Weird", False)])
        m = self.model
        r = m.index(1, 0)
        self.assertTrue(m.data(r, self.tasks.ROLES["IsActive"]))
        self.assertTrue(m.data(r, self.tasks.ROLES["HasLauncher"]))
        self.assertEqual(m.data(m.index(5, 0), Qt.DecorationRole), "weird")
        # launcher click starts the app; window click activates
        m.requestActivate(m.makeModelIndex(0))
        self.assertEqual(self.launched[-1].id, "portals-files.desktop")
        m.requestActivate(m.makeModelIndex(4))
        self.assertTrue(self.wb.find(2).active and not self.wb.find(1).active)
        m.requestToggleMinimized(m.makeModelIndex(4))
        self.assertTrue(self.wb.find(2).minimized)
        m.requestClose(m.makeModelIndex(5))
        self.assertIsNone(self.wb.find(3))

    def test_pin_unpin_move(self):
        m = self.model
        self.wb.upsert(2, app_id="org.kde.kate", title="Kate")
        self.assertTrue(m.requestAddLauncher("applications:org.kde.kate.desktop"))
        self.assertIn("org.kde.kate.desktop", config.ShellConfig().taskbar_launchers)
        self.assertTrue(m.requestRemoveLauncher(m.launcherList[0]))
        self.assertNotIn("portals-files.desktop", config.ShellConfig().taskbar_launchers)
        self.assertTrue(m.move(0, 1))
        m.syncLaunchers()
        self.assertEqual(config.ShellConfig().taskbar_launchers[:2], ["portals-terminal.desktop",
                                                                      "portals-dimensions.desktop"])

    def test_missing_pinned_app_hidden(self):
        self.cfg.taskbar_launchers = ["nothere.desktop", "portals-files.desktop"]
        model = self.tasks.TasksModel(self.idx, self.cfg, self.wb)
        self.assertEqual(model.rowCount(), 1)


# ---------------------------------------------------------------- start models

class Start(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        os.environ.update(fixtures.make_xdg(self.tmp))

    def test_models(self):
        from portals.shell import app as A, tasks
        idx, cfg, wb = D.AppIndex(), config.ShellConfig(), tasks.WindowBackend()
        launched = []
        m = A.build_models(idx, cfg, wb, launch=launched.append)
        fav = m["favorites"]
        self.assertEqual([fav.data(fav.index(i, 0)) for i in range(fav.rowCount())],
                         ["Files", "Dimensions", "Terminal", "Portals Apps", "Portals Settings"])
        fav.removeFavorite("portals-dimensions.desktop")
        fav.addFavorite("org.kde.kate.desktop", 0)
        self.assertEqual(config.ShellConfig().start_favorites[:2], ["org.kde.kate.desktop", "portals-files.desktop"])
        self.assertTrue(fav.trigger(0, "", None))
        self.assertEqual(launched[-1].id, "org.kde.kate.desktop")
        allapps = m["startRoot"].modelForRow(1)
        self.assertEqual(allapps.description, "KICKER_ALL_MODEL")
        names = [allapps.data(allapps.index(i, 0)) for i in range(allapps.rowCount())]
        self.assertNotIn("Hidden Tool", names)
        self.assertNotIn("Gnome Only", names)
        # pin to taskbar from Start
        kate = names.index("Kate")
        roles = {v.data().decode(): k for k, v in allapps.roleNames().items()}
        acts = allapps.data(allapps.index(kate, 0), roles["actionList"])
        self.assertEqual(acts[0]["actionId"], "addToTaskManager")
        allapps.trigger(kate, "addToTaskManager", None)
        self.assertIn("org.kde.kate.desktop", config.ShellConfig().taskbar_launchers)
        # search: apps then settings pages
        runner = m["startRunner"]
        runner.query = "blue"
        res = runner.modelForRow(0)
        self.assertIn("Bluetooth & devices", [res.data(res.index(i, 0)) for i in range(res.rowCount())])
        runner.query = ""
        self.assertEqual(runner.count, 0)

    def test_recent_and_session(self):
        from portals.shell import startmodels as S
        files = S.recent_files(os.path.join(os.environ["XDG_DATA_HOME"], "recently-used.xbel"))
        self.assertEqual([os.path.basename(p) for p, _, _ in files][:3],
                         ["Budget 2026.ods", "IMG_2041.jpg", "Trip to Lisbon.odt"])
        self.assertEqual(len(files), 6)
        now = time.mktime((2026, 12, 9, 14, 0, 0, 0, 0, -1))
        self.assertEqual(S.relative_day(now - 86400, now)[:9], "Yesterday")
        self.assertEqual(S.relative_day(now - 10 * 86400, now), "Last week")
        actions = []
        s = S.Session(can=lambda a: a != "hibernate", run=actions.append)
        self.assertTrue(s.canShutdown and not s.canHibernate)
        s.suspend()
        s.requestReboot()
        self.assertEqual(actions, ["suspend", "reboot"])


# ---------------------------------------------------------------- power

class Power(unittest.TestCase):
    def test_commands(self):
        self.assertEqual(power.command("suspend"), ["systemctl", "suspend"])
        self.assertEqual(power.command("shutdown"), ["systemctl", "poweroff"])
        self.assertEqual(power.command("reboot"), ["systemctl", "reboot"])
        self.assertEqual(power.command("lock", {"XDG_SESSION_ID": "3"}), ["loginctl", "lock-session", "3"])
        self.assertEqual(power.command("logout", {"XDG_SESSION_ID": "3"}), ["loginctl", "terminate-session", "3"])
        self.assertEqual(power.can_command("reboot")[-1], "CanReboot")
        self.assertTrue(power.parse_can('s "yes"'))
        self.assertTrue(power.parse_can('s "challenge"'))
        self.assertFalse(power.parse_can('s "na"'))
        with self.assertRaises(ValueError):
            power.command("explode")


# ---------------------------------------------------------------- quick settings

class QuickSettings(unittest.TestCase):
    def test_parsers(self):
        self.assertEqual(Q.split_terse(r"a\:b:c\\d:"), ["a:b", "c\\d", ""])
        rows = Q.parse_wifi_list(fixtures.OUTPUTS[("nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY", "device",
                                                   "wifi", "list", "--rescan", "no")], {"Pumpkin Patch": "u1"})
        self.assertEqual([r["ItemUniqueName"] for r in rows], ["Pumpkin Patch", "Maple Street", "Cider House Guest",
                                                               "Harvest:5G"])
        self.assertEqual(rows[0]["ConnectionState"], Q.STATE_ACTIVATED)
        self.assertEqual(rows[0]["Signal"], 92)
        self.assertEqual(rows[2]["SecurityType"], Q.SEC_NONE)
        self.assertEqual(rows[3]["SecurityType"], Q.SEC_SAE)
        self.assertEqual(Q.parse_wpctl_volume("Volume: 0.35 [MUTED]"), (35, True))
        self.assertIsNone(Q.parse_wpctl_volume("Translate ID error"))
        self.assertEqual(Q.volume_command(150), ["wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", "1.00"])
        self.assertEqual(Q.parse_power_profiles(fixtures.OUTPUTS[("powerprofilesctl", "list")]),
                         (["performance", "balanced", "power-saver"], "balanced"))
        self.assertEqual(Q.parse_bluetooth_show(fixtures.OUTPUTS[("bluetoothctl", "show")]), (True, True))
        self.assertEqual(Q.parse_bluetooth_devices("Device 11:22 Maple Headphones\n"), ["Maple Headphones"])
        sinks = Q.parse_pactl_sinks(fixtures.SINKS_JSON, "bluez_output.maple")
        self.assertEqual([(s["Description"], s["PulseObject"]["default"]) for s in sinks],
                         [("Speakers", False), ("Maple Headphones", True)])
        devs = Q.parse_devices("eth0:ethernet:connected:Wired 1\nwlan0:wifi:disconnected:\n")
        self.assertEqual(Q.network_summary(devs), ("network-wired-activated", "Wired 1"))
        self.assertEqual(Q.network_summary(devs[1:]), ("network-wireless-disconnected", ""))
        self.assertEqual(Q.battery_icon(82, True), "battery-080-charging")
        self.assertEqual(Q.brightness_command("intel_backlight", 40)[-3:], ["backlight", "intel_backlight", "40"])

    def test_backend(self):
        tmp = tempfile.mkdtemp()
        sysfs = fixtures.make_sysfs(tmp)
        r = fixtures.FakeRunner()
        q = Q.QuickSettings(runner=r, sysfs=sysfs)
        q.refresh_all()
        self.assertTrue(q.wifiEnabled and q.wifiAvailable)
        self.assertEqual(q.activeWifiName, "Pumpkin Patch")
        self.assertEqual(q.networkIcon, "network-wireless-connected-100-symbolic")
        self.assertEqual((q.volumePercent, q.muted, q.volumeIcon), (60, False, "audio-volume-medium"))
        self.assertEqual((q.hasBattery, q.batteryPercent, q.charging), (True, 82, True))
        self.assertTrue(q.bluetoothOn)
        self.assertEqual(q.bluetoothStatusText, "Maple Headphones")
        self.assertEqual(q.activePowerProfile, "balanced")
        self.assertTrue(q.brightnessAvailable and q.airplaneModeAvailable and not q.airplaneMode)
        q.expanded = True
        self.assertEqual(q.networkModel.rowCount(), 4)
        self.assertEqual(q.sinkFilterModel.rowCount(), 2)
        # volume changes are coalesced
        for v in (10, 20, 30):
            q.setVolumePercent(v)
        spin(120)
        self.assertEqual(r.called("wpctl", "set-volume"), [("wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", "0.30")])
        q.setAirplaneMode(True)
        self.assertTrue(r.called("rfkill", "block", "all"))
        q.setBluetoothEnabled(False)
        self.assertTrue(r.called("bluetoothctl", "power", "off"))
        q.setBrightness("intel_backlight", 70)
        spin(150)
        self.assertTrue(r.called("busctl", "call", "--system"))
        # new network with password: password through stdin, not argv
        argv, stdin = Q.QuickSettings.connect_command({"ItemUniqueName": "Maple Street", "SpecificPath": "Maple Street",
                                                        "Type": Q.TYPE_WIRELESS, "SecurityType": Q.SEC_WPA2_PSK},
                                                       "s3cret")
        self.assertEqual(argv, ["nmcli", "--ask", "device", "wifi", "connect", "Maple Street"])
        self.assertEqual(stdin, "s3cret\n")
        self.assertEqual(Q.QuickSettings.connect_command({"Uuid": "u1"})[0], ["nmcli", "connection", "up", "uuid", "u1"])
        self.assertTrue(q.needsPassword({"Type": Q.TYPE_WIRELESS, "SecurityType": Q.SEC_WPA2_PSK, "Uuid": ""}))
        self.assertFalse(q.needsPassword({"Type": Q.TYPE_WIRELESS, "SecurityType": Q.SEC_NONE, "Uuid": ""}))


# ---------------------------------------------------------------- notifications

class Notifications(unittest.TestCase):
    def setUp(self):
        from portals.shell import notifications as N
        self.N = N
        self.clock = fixtures.Clock()
        self.n = N.Notifications(clock=self.clock)
        self.st = self.n.store
        self.closed = []
        self.actions = []
        self.st.closed.connect(lambda i, r: self.closed.append((i, r)))
        self.st.actionInvoked.connect(lambda i, k: self.actions.append((i, k)))

    def test_ids_replace_expire(self):
        N = self.N
        a = self.st.notify("App", 0, "", "One", "body", [], {}, 50)
        b = self.st.notify("App", 0, "", "Two", "", [], {}, -1)
        self.assertEqual((a, b), (1, 2))
        self.assertEqual(self.st.notify("App", a, "", "One again", "", [], {}, 50), a)
        self.assertEqual(self.st.find(a).summary, "One again")
        self.assertEqual(len(self.st.history), 2)
        spin(150)
        self.assertNotIn(self.st.find(a), self.st.popups, "expired toast hidden")
        self.assertIn(self.st.find(a), self.st.history, "but kept in the centre")
        self.assertTrue(self.st.close(b, N.CLOSED_BY_CALL))
        self.assertIn((b, N.CLOSED_BY_CALL), self.closed)
        self.assertFalse(self.st.close(999, N.CLOSED_BY_CALL))

    def test_actions_dnd_critical_transient(self):
        N = self.N
        a = self.st.notify("Firefox", 0, "firefox", "Download", "x", ["default", "Open"], {}, 0)
        self.assertTrue(self.st.invoke(a))
        self.assertEqual(self.actions, [(a, "default")])
        self.assertIn((a, N.DISMISSED), self.closed)
        self.n.setDnd(True)
        quiet = self.st.notify("Mail", 0, "", "New mail", "", [], {"urgency": 1}, 0)
        loud = self.st.notify("Battery", 0, "", "Battery low", "", [], {"urgency": 2}, 0)
        self.assertEqual([p.id for p in self.st.popups], [loud])
        self.assertIn(quiet, [h.id for h in self.st.history])
        self.st.notify("OSD", 0, "", "Volume", "", [], {"transient": True}, 0)
        self.assertNotIn("Volume", [h.summary for h in self.st.history])
        self.assertTrue(self.n.dndOn)

    def test_grouping_and_markup(self):
        for summary in ("a", "b"):
            self.st.notify("Firefox ESR", 0, "firefox-esr", summary, "", [], {}, 0)
        self.st.notify("Discover", 0, "plasmadiscover", "c", "Use <b>x</b> & <script>y</script> <3", [], {}, 0)
        rows = self.N.grouped_rows(self.st.history)
        self.assertEqual([(r["isGroup"], r["isInGroup"], r["summary"]) for r in rows],
                         [(False, False, "c"), (True, False, ""), (False, True, "b"), (False, True, "a")])
        self.assertEqual(rows[0]["body"], "Use <b>x</b> &amp; y &lt;3")
        self.assertEqual(self.n.unreadCount, 0)          # created "now" == last read
        self.clock.t += 60
        self.st.notify("X", 0, "", "later", "", [], {}, 0)
        self.assertEqual(self.n.unreadCount, 1)
        self.n.markAllRead()
        self.assertEqual(self.n.unreadCount, 0)
        self.n.historyModelObj.reload()
        self.n.closeNotification(2)                      # the Firefox group header
        self.assertEqual([h.summary for h in self.st.history], ["later", "c"])
        self.n.clearAll()
        self.assertEqual(self.st.history, [])


def dbus_daemon():
    exe = shutil.which("dbus-daemon")
    if not exe:
        return None, None
    p = subprocess.Popen([exe, "--session", "--nofork", "--print-address=1", "--nopidfile"],
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    addr = p.stdout.readline().strip()
    return p, addr


@unittest.skipUnless(shutil.which("dbus-daemon"), "needs dbus-daemon")
class NotificationsDBus(unittest.TestCase):
    def setUp(self):
        self.proc, self.addr = dbus_daemon()
        from PySide6.QtDBus import QDBusConnection
        self.QDBusConnection = QDBusConnection
        self.bus = QDBusConnection.connectToBus(self.addr, "shell-test-server")
        self.client = QDBusConnection.connectToBus(self.addr, "shell-test-client")

    def tearDown(self):
        self.QDBusConnection.disconnectFromBus("shell-test-server")
        self.QDBusConnection.disconnectFromBus("shell-test-client")
        self.proc.terminate()
        self.proc.wait()

    def call(self, method, *args):
        from PySide6.QtDBus import QDBus, QDBusMessage
        m = QDBusMessage.createMethodCall("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                                          "org.freedesktop.Notifications", method)
        m.setArguments(list(args))
        return self.client.call(m, QDBus.BlockWithGui, 3000)

    def gdbus(self, method, *args):
        from portals.shell import notifications as N
        env = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=self.addr)
        p = subprocess.Popen(["gdbus", "call", "--session", "-d", N.SERVICE, "-o", N.PATH, "-m",
                              N.IFACE + "." + method, *args], env=env, stdout=subprocess.PIPE, text=True)
        for _ in range(60):
            spin(50)
            if p.poll() is not None:
                break
        return p.stdout.read().strip()

    def test_server(self):
        from portals.shell import notifications as N
        n = N.Notifications()
        self.assertTrue(n.start(self.bus))
        self.assertTrue(n.serverValid)
        info = self.call("GetServerInformation")
        self.assertEqual(info.arguments(), ["Portals", "Portals", "1.0", "1.2"])
        self.assertEqual(info.signature(), "ssss")
        self.assertIn("actions", self.call("GetCapabilities").arguments()[0])
        # Notify via gdbus/notify-send semantics: typed arguments
        if shutil.which("gdbus"):
            out = self.gdbus("Notify", "Firefox", "uint32 0", "firefox", "Download complete", "done",
                             '["default", "Open"]', '{"urgency": <byte 2>, "desktop-entry": <"firefox">}', "5000")
            self.assertEqual(out, "(uint32 1,)")
            got = n.store.find(1)
            self.assertEqual((got.summary, got.urgency, got.desktop_entry, got.timeout), ("Download complete", 2,
                                                                                          "firefox", 0))
        # closing from the client emits NotificationClosed(id, 3)
        signals = []

        from PySide6.QtCore import QObject, Slot

        class Sink(QObject):
            @Slot("uint", "uint")
            def closed(self, i, r):
                signals.append((i, r))
        sink = Sink()
        from PySide6.QtCore import SLOT
        self.assertTrue(self.client.connect("", N.PATH, N.IFACE, "NotificationClosed", sink,
                                            SLOT("closed(uint,uint)")))
        nid = n.store.notify("App", 0, "", "Hi", "", [], {}, 0)
        if shutil.which("gdbus"):
            # (a uint32 argument; PySide6 would send a Python int as int32)
            self.gdbus("CloseNotification", f"uint32 {nid}")
        else:
            n.store.close(nid, N.CLOSED_BY_CALL)
        spin(200)
        self.assertIn((nid, N.CLOSED_BY_CALL), signals)
        n.server.stop()

    def test_stays_passive_when_another_server_runs(self):
        from portals.shell import notifications as N
        from PySide6.QtDBus import QDBusConnectionInterface
        other = self.client.interface().registerService(N.SERVICE, QDBusConnectionInterface.DontQueueService,
                                                         QDBusConnectionInterface.DontAllowReplacement)
        self.assertTrue(other.isValid())
        n = N.Notifications()
        self.assertFalse(n.start(self.bus))
        self.assertFalse(n.serverValid)
        # the other server quits: we take over
        self.client.interface().unregisterService(N.SERVICE)
        for _ in range(40):
            spin(50)
            if n.serverValid:
                break
        self.assertTrue(n.serverValid)
        n.server.stop()


# ---------------------------------------------------------------- system tray

def spin_until(fn, ms=3000):
    for _ in range(ms // 25):
        if fn():
            return True
        spin(25)
    return bool(fn())


class DBusWire(unittest.TestCase):
    def test_marshal_roundtrip(self):
        from portals.shell import dbuswire as W
        sig = "(u(ia{sv}av))a(iiay)ybnqixtdsog"
        v = [(3, (0, {"label": "x", "enabled": True}, [W.Variant("(ia{sv}av)", (1, {"label": "_Open"}, []))])),
             [(2, 1, b"\xff\x00\x00\x01" * 2)], 7, True, -2, 3, -4, 2 ** 40, 2 ** 63, 0.5, "héllo", "/a/b", "a{sv}"]
        out = W.unmarshal(sig, W.marshal(sig, v))
        self.assertEqual(out[0], (3, (0, {"label": "x", "enabled": True}, [(1, {"label": "_Open"}, [])])))
        self.assertEqual(out[1:], v[1:])
        self.assertEqual(W.unmarshal("ai", W.marshal("ai", [[]])), [[]])
        m = W.Message(W.SIGNAL, path="/p", interface="a.b", member="C", signature="as", body=[["x", "y"]])
        parsed, used = W.parse_message(m.encode(5) + b"tail")
        self.assertEqual((parsed.serial, parsed.member, parsed.body, used), (5, "C", [["x", "y"]], len(m.encode(5))))
        self.assertEqual(W.parse_message(m.encode(5)[:-1]), (None, 0))

    def test_helpers(self):
        from portals.shell import tray
        self.assertEqual(tray.mnemonic("_Open Maple__Notes_"), "Open Maple_Notes")
        self.assertEqual(tray.split_item(":1.4/org/ayatana/NotificationItem/x"),
                         (":1.4", "/org/ayatana/NotificationItem/x"))
        self.assertEqual(tray.split_item("org.kde.StatusNotifierItem-1-1"),
                         ("org.kde.StatusNotifierItem-1-1", "/StatusNotifierItem"))
        self.assertEqual(tray.plain_text("a<br/>b &amp; <b>c</b>"), "a\nb & c")
        self.assertEqual(tray.best_pixmap([(16, 16, b"\0" * 1024), (48, 48, b"\0" * 9216), (32, 32, b"x")])[0], 48)
        img = tray.pixmap_image((1, 1, bytes([0x80, 0x10, 0x20, 0x30])))
        self.assertEqual(hex(img.pixel(0, 0)), "0x80102030")


@unittest.skipUnless(shutil.which("dbus-daemon"), "needs dbus-daemon")
class TrayDBus(unittest.TestCase):
    def setUp(self):
        self.proc, self.addr = dbus_daemon()
        self.tmp = tempfile.mkdtemp()
        self.apps = []

    def tearDown(self):
        for a in self.apps:
            a.quit()
        if getattr(self, "host", None):
            self.host.stop()
        self.proc.terminate()
        self.proc.wait()
        self.proc.stdout.close()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def app(self, **kw):
        a = fixtures.FakeTrayApp(self.addr, **kw)
        self.apps.append(a)
        return a

    def make_host(self):
        from portals.shell import tray
        cfg = config.ShellConfig(path=os.path.join(self.tmp, "shell.json"))
        self.host = tray.Tray(cfg, has_theme_icon=lambda n: n == "accessories-text-editor")
        self.assertTrue(self.host.start(self.addr))
        return self.host

    def rows(self, model):
        return [dict(r) for r in model.rows]

    def test_watcher_host_icons_menu(self):
        from portals.shell import dbuswire as W
        host = self.make_host()
        self.assertTrue(host.watcher.owner, "nobody owned org.kde.StatusNotifierWatcher: the shell serves it")
        a = self.app()
        a.register()
        self.assertTrue(spin_until(lambda: host.hidden.rowCount() == 1), "item appears (in the ^ flyout)")
        r = host.hidden.rows[0]
        self.assertEqual((r["itemId"], r["title"], r["toolTip"]), ("maple-notes", "Maple Notes",
                                                                   "Maple Notes\n3 notes unsaved"))
        self.assertTrue(r["icon"].startswith("image://tray/"), r["icon"])
        img = host.images.images[r["icon"].split("/")[3]]
        self.assertEqual((img.width(), hex(img.pixel(3, 3))), (22, "0xffc8281e"))
        # the watcher's properties, as other hosts / apps see them
        other = W.Connection(self.addr)
        res = []
        other.call("org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", W.PROPS_IFACE, "GetAll", "s",
                   ["org.kde.StatusNotifierWatcher"], callback=res.append)
        self.assertTrue(spin_until(lambda: other.dispatch() and res))
        self.assertEqual(res[0][0]["RegisteredStatusNotifierItems"], [a.name + "/StatusNotifierItem"])
        self.assertTrue(res[0][0]["IsStatusNotifierHostRegistered"])
        other.close()
        # clicks
        key = r["key"]
        host.activate(key)
        host.secondaryActivate(key)
        host.scroll(key, 120, False)
        self.assertTrue(spin_until(lambda: len(a.calls) >= 3))
        self.assertEqual(a.calls[:3], [("Activate", (0, 0)), ("SecondaryActivate", (0, 0)),
                                       ("Scroll", (120, "vertical"))])
        # right click: the dbusmenu
        opened = []
        host.menuRequested.connect(opened.append)
        self.assertTrue(host.contextMenu(key))
        self.assertEqual(opened, [key])
        menu = host.menu
        self.assertTrue(spin_until(lambda: menu.items))
        self.assertEqual([(i["label"], i["separator"], i["hasSubmenu"]) for i in menu.items],
                         [("Open Maple Notes", False, False), ("Do not disturb", False, False), ("", True, False),
                          ("More", False, True), ("Quit", False, False)])
        self.assertTrue(menu.items[1]["checked"] and menu.items[1]["toggleType"] == "checkmark")
        menu.trigger(4)                                     # submenu
        self.assertEqual(([i["label"] for i in menu.items], menu.title, menu.canGoBack), (["About"], "More", True))
        menu.back()
        menu.trigger(1)
        self.assertTrue(spin_until(lambda: ("Event", (1, "clicked")) in a.calls))
        self.assertIn(("AboutToShow", (0,)), a.calls)
        self.assertIn(("Event", (0, "opened")), a.calls)
        menu.close()
        # icon change -> re-read
        a.set_prop("IconName", "accessories-text-editor", "NewIcon")
        self.assertTrue(spin_until(lambda: host.hidden.rows and host.hidden.rows[0]["icon"] == "accessories-text-editor"))
        # needs attention: always in the taskbar; passive: hidden
        a.set_prop("Status", "NeedsAttention", "NewStatus")
        self.assertTrue(spin_until(lambda: host.shown.rowCount() == 1 and host.hidden.rowCount() == 0))
        a.set_prop("Status", "Passive", "NewStatus")
        self.assertTrue(spin_until(lambda: host.shown.rowCount() == 0 and host.hidden.rowCount() == 0))
        a.set_prop("Status", "Active", "NewStatus")
        self.assertTrue(spin_until(lambda: host.hidden.rowCount() == 1))
        # pin to the taskbar (config by Id)
        host.setShown(key, True)
        self.assertEqual((host.shown.rowCount(), host.hidden.rowCount()), (1, 0))
        self.assertEqual(config.ShellConfig(path=os.path.join(self.tmp, "shell.json")).get("tray", "shown"),
                         ["maple-notes"])
        # the app quits -> gone
        a.quit()
        self.apps.remove(a)
        self.assertTrue(spin_until(lambda: host.shown.rowCount() == 0))

    def test_existing_watcher_and_ayatana_paths(self):
        from portals.shell import dbuswire as W, tray
        # someone else (kded) serves the watcher and already has an item
        kded = W.Connection(self.addr)
        w = tray.Watcher(kded)
        self.assertTrue(w.start())
        from PySide6.QtCore import QSocketNotifier
        n = QSocketNotifier(kded.fileno(), QSocketNotifier.Read)
        n.activated.connect(lambda *x: kded.dispatch())
        first = self.app(item_id="first", pixmap=False, iface="org.freedesktop.StatusNotifierItem")
        first.register()
        self.assertTrue(spin_until(lambda: len(w.items) == 1))
        host = self.make_host()
        self.assertFalse(host.watcher and host.watcher.owner)
        self.assertTrue(spin_until(lambda: host.hidden.rowCount() == 1), "items of the running watcher")
        self.assertEqual(host.hidden.rows[0]["icon"], "accessories-text-editor")
        self.assertTrue(spin_until(lambda: host.host_name in w.hosts), "registered as a host")
        # an item registered by object path (libayatana-appindicator style)
        second = self.app(item_id="second", menu=False)
        second.conn.export("/org/ayatana/NotificationItem/second", second._item)
        second.conn.call("org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher",
                         "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem", "s",
                         ["/org/ayatana/NotificationItem/second"], callback=lambda b: None)
        self.assertTrue(spin_until(lambda: host.hidden.rowCount() == 2))
        key = host.hidden.rows[1]["key"]
        self.assertTrue(key.startswith(":") and key.endswith("/org/ayatana/NotificationItem/second"))
        self.assertFalse(host.contextMenu(key), "no dbusmenu: ContextMenu is called instead")
        self.assertTrue(spin_until(lambda: ("ContextMenu", (0, 0)) in second.calls))
        # the watcher goes away: the shell takes over and items re-register
        n.setEnabled(False)
        kded.close()
        self.assertTrue(spin_until(lambda: host.watcher is not None and host.watcher.owner), "took over the watcher")
        first.register()
        self.assertTrue(spin_until(lambda: first.name + "/StatusNotifierItem" in host.watcher.items))


# ---------------------------------------------------------------- milestone 2 bits

class ScreensOsdDesktop(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        os.environ.update(fixtures.make_xdg(self.tmp))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_config_screens_wallpapers(self):
        c = config.ShellConfig()
        self.assertEqual((c.taskbar_screens, c.taskbar_windows, c.desktop_icons), ("all", "screen", True))
        c.set("taskbar", "screens", "primary")
        c.set("desktop", "wallpapers", {"HDMI-A-1": "/pics/hdmi.jpg"})
        c.set("desktop", "wallpaper", "/pics/default.jpg")
        c2 = config.ShellConfig()
        self.assertEqual(c2.taskbar_screens, "primary")
        self.assertEqual((c2.wallpaper_for("HDMI-A-1"), c2.wallpaper_for("DP-1")), ("/pics/hdmi.jpg",
                                                                                   "/pics/default.jpg"))
        c2.set("taskbar", "screens", "bogus")
        self.assertEqual(c2.taskbar_screens, "all")

    def test_popup_follows_the_clicked_screen(self):
        from portals.shell import app as A, tasks
        s = A.Shell(tasks.WindowBackend())
        models = {"DP-1": object(), "HDMI-A-1": object()}
        s.tasks_for = lambda name: models.get(name)
        changes = []
        s.popupChanged.connect(lambda: changes.append((s.popup, s.popupScreen)))
        s.setActiveScreen("DP-1")
        s.togglePopup("start", 100.0)
        self.assertEqual((s.popup, s.popupScreen), ("start", "DP-1"))
        self.assertIs(s.popupTasks, models["DP-1"])
        # Start clicked on the other monitor: it moves there (does not close)
        s.setActiveScreen("HDMI-A-1")
        s.togglePopup("start", 100.0)
        self.assertEqual((s.popup, s.popupScreen), ("start", "HDMI-A-1"))
        self.assertIs(s.popupTasks, models["HDMI-A-1"])
        s.togglePopup("start", 100.0)
        self.assertEqual(s.popup, "")
        tips = []
        s.toolTipRequested.connect(lambda *a: tips.append(a))
        s.showToolTip("Kate", 300.0, "HDMI-A-1")
        s.togglePopup("calendar")
        s.showToolTip("hidden while a popup is open", 1.0)
        self.assertEqual(tips, [("Kate", 300.0, "HDMI-A-1")])

    def test_window_filter_and_launcher_sync(self):
        from portals.shell import tasks
        idx, cfg, wb = D.AppIndex(), config.ShellConfig(), tasks.WindowBackend()
        a = tasks.TasksModel(idx, cfg, wb, window_filter=lambda w: "A" in w.outputs or not w.outputs)
        b = tasks.TasksModel(idx, cfg, wb, window_filter=lambda w: "B" in w.outputs)
        a.launcherListChanged.connect(b.reload_launchers)
        wb.upsert(1, app_id="org.kde.kate", title="Kate", outputs=frozenset(["B"]))
        wb.upsert(2, app_id="org.kde.elisa", title="Elisa")
        names = lambda m: [m.data(m.index(r, 0), Qt.DisplayRole) for r in range(m.rowCount())]  # noqa: E731
        self.assertEqual(names(a)[4:], ["Elisa"])
        self.assertEqual(names(b)[4:], ["Kate"])
        wb.upsert(1, outputs=frozenset(["A"]))          # dragged to the other monitor
        self.assertEqual(names(a)[4:], ["Elisa", "Kate"])
        self.assertEqual(names(b)[4:], [])
        a.requestRemoveLauncher("applications:portals-files.desktop")
        self.assertEqual(b.launcherList, a.launcherList, "pins are the same on every taskbar")
        # maximize (wlr/KDE request through the backend)
        a.requestToggleMaximized(a.makeModelIndex(4))
        self.assertTrue(wb.find(1).maximized)
        self.assertTrue(a.data(a.index(4, 0), tasks.ROLES["IsMaximized"]))

    def test_osd(self):
        from portals.shell import osd
        r = fixtures.FakeRunner()
        q = Q.QuickSettings(runner=r, sysfs=fixtures.make_sysfs(self.tmp))
        q.refresh_all()
        o = osd.Osd(q, timeout=100)
        o.trigger("volume-down")
        self.assertTrue(o.shown)
        self.assertEqual((o.osdKind, o.value, o.icon), ("volume", 55, "audio-volume-medium"))
        spin(80)
        self.assertEqual(r.called("wpctl", "set-volume")[-1][-1], "0.55")
        o.trigger("brightness-down")
        self.assertEqual((o.osdKind, o.value, o.icon), ("brightness", 45, "video-display-brightness"))
        spin(100)
        self.assertEqual(r.called("busctl")[-1][-1], "45")
        spin(150)
        self.assertFalse(o.shown, "hides by itself")
        o.trigger("nonsense")
        self.assertFalse(o.shown)

    def test_desktop_items_and_layout(self):
        from portals.shell import desktop as DK
        desk = os.path.join(self.tmp, "Bureau")
        write(os.path.join(self.tmp, "config", "user-dirs.dirs"), 'XDG_DESKTOP_DIR="$HOME/Bureau"\n')
        self.assertEqual(DK.desktop_dir(), desk)
        os.makedirs(os.path.join(desk, "zeta"))
        write(os.path.join(desk, "a.txt"), "x")
        write(os.path.join(desk, ".hidden"), "x")
        write(os.path.join(desk, "kate.desktop"), "[Desktop Entry]\nType=Application\nName=Kate\nIcon=kate\nExec=kate\n")
        items = DK.list_items(desk)
        got = [(i["name"], i["kind"], i["icon"]) for i in items]
        # a .txt is text-plain where the system's MIME database is found, else the generic text icon
        self.assertIn(got[1][2], ("text-plain", "text-x-generic"))
        self.assertEqual([g[:2] for g in got], [("zeta", "folder"), ("a.txt", "file"), ("Kate", "app")])
        self.assertEqual((got[0][2], got[2][2]), ("folder", "kate"))
        self.assertEqual(DK.layout(5, 2 * DK.CELL_H + 2 * DK.MARGIN),
                         [(10, 10), (10, 10 + DK.CELL_H), (10 + DK.CELL_W, 10), (10 + DK.CELL_W, 10 + DK.CELL_H),
                          (10 + 2 * DK.CELL_W, 10)])
        self.assertEqual(DK.trash_command("/x/a b"), ["gio", "trash", "--", "/x/a b"])

    def test_wallpaper_cache_per_size(self):
        from PySide6.QtGui import QColor, QImage
        from portals.shell import wallpaper
        src = os.path.join(self.tmp, "pic.png")
        img = QImage(400, 300, QImage.Format_RGB32)
        img.fill(QColor("#6B3A1C"))
        img.save(src)
        a = wallpaper.scaled(200, 150, src, dark=True)
        b = wallpaper.scaled(100, 50, src, dark=True)
        self.assertTrue(os.path.exists(a[7:]) and os.path.exists(b[7:]), "one copy per screen size")
        self.assertEqual(wallpaper.scaled(200, 150, src, dark=True), a)


# ---------------------------------------------------------------- misc

class Misc(unittest.TestCase):
    def test_layershell_offscreen_falls_back(self):
        from portals.shell import layershell
        self.assertEqual(layershell.anchor_flags(("bottom", "left", "right")), 2 | 4 | 8)
        from PySide6.QtGui import QWindow
        self.assertFalse(layershell.apply(QWindow()))
        self.assertIn("not a Wayland session", layershell.reason())

    def test_wallpaper_pick_and_cache(self):
        from PySide6.QtGui import QColor, QImage
        from portals.shell import wallpaper
        tmp = tempfile.mkdtemp()
        for folder, size in (("images", (400, 225)), ("images_dark", (400, 225)), ("images_dark", (160, 90))):
            d = os.path.join(tmp, "pkg", "contents", folder)
            os.makedirs(d, exist_ok=True)
            img = QImage(size[0], size[1], QImage.Format_RGB32)
            img.fill(QColor("#6B3A1C"))
            img.save(os.path.join(d, f"{size[0]}x{size[1]}.png"))
        self.assertTrue(wallpaper.source_image(os.path.join(tmp, "pkg"), dark=True).endswith("images_dark/400x225.png"))
        env = {"XDG_CACHE_HOME": os.path.join(tmp, "cache"), "HOME": tmp, "XDG_CONFIG_HOME": tmp}
        url = wallpaper.scaled(200, 100, os.path.join(tmp, "pkg"), dark=False, env=env)
        self.assertTrue(url.startswith("file://" + os.path.join(tmp, "cache")))
        self.assertEqual(QImage(url[7:]).width(), 200)
        self.assertTrue(wallpaper.dark_scheme(env), "no kdeglobals: dark")
        write(os.path.join(tmp, "kdeglobals"), "[General]\nColorScheme=PortalsAutumnLight\n")
        self.assertFalse(wallpaper.dark_scheme(env))

    def test_i18n_and_shell_state(self):
        from portals.shell import app as A, tasks
        i = A.I18n()
        self.assertEqual(i.i18n("%1 of %2", 3, 4), "3 of 4")
        self.assertEqual(i.i18np("%1 device", "%1 devices", 2), "2 devices")
        wb = tasks.WindowBackend()
        wb.upsert(1, app_id="a", title="A")
        wb.upsert(2, app_id="b", title="B", minimized=True)
        s = A.Shell(wb)
        s.togglePopup("start", 10.0)
        self.assertEqual(s.popup, "start")
        s.togglePopup("start", 10.0)
        self.assertEqual(s.popup, "")
        s.toggleGroupPopup(3, 5.0)
        self.assertEqual((s.popup, s.groupRow), ("group", 3))
        s.showDesktop()
        self.assertTrue(wb.find(1).minimized and s.popup == "")
        s.showDesktop()
        self.assertFalse(wb.find(1).minimized)
        self.assertTrue(wb.find(2).minimized, "only the windows it minimized come back")

    def test_icon_lookup_order(self):
        from portals.shell import icons
        c = icons.candidates("network-wireless-on", mask=True)
        self.assertTrue(c[0].endswith("-symbolic"))
        self.assertIn("network-wireless-signal-excellent-symbolic", c)
        self.assertEqual(icons.candidates("firefox-esr", "application-x-executable")[-3:],
                         ["application-x-executable", "application-x-executable-symbolic", "unknown"])


if __name__ == "__main__":
    unittest.main(verbosity=1)
