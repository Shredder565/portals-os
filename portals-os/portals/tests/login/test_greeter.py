#!/usr/bin/python3
"""The portals-login greeter, offscreen, with a fake daemon connection.

    python3 portals/tests/login/test_greeter.py
    PYTHONPATH=/tmp/ps68t python3 portals/tests/login/test_greeter.py   (Debian's PySide6 6.8)

Drives the real QML (share/login/greeter/Main.qml) through its states and
writes screenshots to tests/login/screens/: lock, password, error,
user list, new password (expired), power menu, larger text, and the
plain-widget fallback form. Fails on any QML warning.
"""
import base64
import io
import os
import sys
import tempfile
import unittest

os.environ["QT_QPA_PLATFORM"] = "offscreen"
os.environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")
sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(TOP, "lib"))
SCREENS = os.path.join(HERE, "screens")

from PIL import Image, ImageDraw, ImageFilter  # noqa: E402
from PySide6.QtCore import QObject, QPoint, Qt, QtMsgType, qInstallMessageHandler  # noqa: E402
from PySide6.QtTest import QTest  # noqa: E402
from PySide6.QtWidgets import QApplication  # noqa: E402

from portals.login import config as config_mod  # noqa: E402
from portals.login import greeter  # noqa: E402

MESSAGES = []


def _handler(mode, _ctx, text):
    if mode in (QtMsgType.QtWarningMsg, QtMsgType.QtCriticalMsg, QtMsgType.QtFatalMsg):
        MESSAGES.append(text)
    print(f"[qt] {text}", file=sys.stderr)


def make_wallpaper(path):
    w, h = 1920, 1080
    img = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(img)
    top, mid, bot = (58, 34, 20), (196, 92, 24), (30, 20, 12)
    for y in range(h):
        t = y / (h - 1)
        if t < 0.6:
            k = t / 0.6
            c = tuple(int(top[i] + (mid[i] - top[i]) * k) for i in range(3))
        else:
            k = (t - 0.6) / 0.4
            c = tuple(int(mid[i] + (bot[i] - mid[i]) * k) for i in range(3))
        d.line([(0, y), (w, y)], fill=c)
    d.ellipse((1250, 380, 1550, 680), fill=(245, 170, 80))
    d.polygon([(0, 760), (400, 640), (800, 720), (1300, 620), (1920, 740), (1920, 1080), (0, 1080)],
              fill=(52, 30, 18))
    for i, x in enumerate(range(80, 1920, 160)):
        hh = 140 + (i * 37) % 90
        d.polygon([(x, 1000 - hh), (x - 45, 1000), (x + 45, 1000)], fill=(36, 22, 13))
    img.filter(ImageFilter.GaussianBlur(1.2)).save(path)


def face_png():
    face = Image.new("RGB", (256, 256), (90, 120, 110))
    fd = ImageDraw.Draw(face)
    fd.ellipse((78, 40, 178, 140), fill=(240, 205, 170))
    fd.ellipse((30, 150, 226, 330), fill=(60, 80, 140))
    out = io.BytesIO()
    face.save(out, "PNG")
    return out.getvalue()


def find_item(item, name):
    """Search the visual item tree (popup contents are not QObject children)."""
    if item.objectName() == name:
        return item
    for c in item.childItems():
        hit = find_item(c, name)
        if hit is not None:
            return hit
    return None


class FakeTransport:
    """Stands in for the daemon socket; answers hello like the daemon."""

    def __init__(self, hello):
        self.hello = hello
        self.sent = []
        self.on_message = lambda m: None
        self.on_connected = lambda ok: None

    def start(self):
        self.on_connected(True)

    def send(self, msg):
        self.sent.append(msg)
        if msg["type"] == "hello":
            self.on_message(dict(self.hello))
        return True

    def deliver(self, msg):
        self.on_message(msg)


def hello(users, last="maria", notice=""):
    return {"type": "hello", "users": users, "last_user": last,
            "sessions": [{"id": "plasma", "name": "Plasma (Wayland)"}], "session": "plasma",
            "hostname": "portals-test", "can": {"poweroff": True, "reboot": True, "suspend": True},
            "notice": notice}


ONE = [{"name": "maria", "real_name": "Maria Lindqvist", "icon": ""}]
THREE = [{"name": "maria", "real_name": "Maria Lindqvist", "icon": ""},
         {"name": "alex", "real_name": "Alex Moreau", "icon": base64.b64encode(face_png()).decode()},
         {"name": "guest", "real_name": "", "icon": ""}]


class GreeterUI(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        qInstallMessageHandler(_handler)
        cls.app = QApplication.instance() or QApplication([sys.argv[0]])
        cls.tmp = tempfile.mkdtemp(prefix="greeter-test-")
        cls.wall = os.path.join(cls.tmp, "wall.png")
        make_wallpaper(cls.wall)
        os.makedirs(SCREENS, exist_ok=True)

    def open(self, users, **kw):
        cfg = config_mod.parse_config(f"background = {self.wall}\n")
        tr = FakeTransport(hello(users, **kw))
        g = greeter.build(self.app, tr, cfg=cfg, size=(1920, 1080))
        self.assertIsInstance(g, greeter.Greeter, "QML loaded")
        g.show(full=False)
        tr.start()
        QTest.qWait(700)
        self.addCleanup(lambda: (g.view.close(), g.view.deleteLater(), QTest.qWait(50)))
        return g, tr

    def child(self, g, name):
        return g.root.findChild(QObject, name)

    def shot(self, g, name):
        QTest.qWait(80)
        img = g.view.grabWindow()
        img.save(os.path.join(SCREENS, name))
        self.assertEqual((img.width(), img.height()), (1920, 1080))

    def type(self, g, text):
        for ch in text:
            QTest.keyClick(g.view, ch)

    def test_1_lock_password_error_success(self):
        g, tr = self.open(ONE)
        self.assertTrue(g.root.property("locked"))
        self.shot(g, "lock.png")
        QTest.keyClick(g.view, Qt.Key_Space)
        QTest.qWait(900)
        self.assertFalse(g.root.property("locked"))
        pw = self.child(g, "passwordField")
        self.assertTrue(pw.property("activeFocus"))
        self.shot(g, "password.png")
        self.type(g, "wrong")
        QTest.keyClick(g.view, Qt.Key_Return)
        login = [m for m in tr.sent if m["type"] == "login"][-1]
        self.assertEqual((login["user"], login["password"], login["session"]), ("maria", "wrong", "plasma"))
        self.assertTrue(g.root.property("busy"))
        tr.deliver({"type": "failed", "text": "That password is incorrect. Try again."})
        QTest.qWait(600)
        self.assertEqual(self.child(g, "errorText").property("text"), "That password is incorrect. Try again.")
        self.assertEqual(pw.property("text"), "")
        self.shot(g, "error.png")
        self.type(g, "secret")
        QTest.keyClick(g.view, Qt.Key_Return)
        tr.deliver({"type": "success"})
        QTest.qWait(200)
        self.assertTrue(g.backend.succeeded)
        self.assertTrue(g.root.property("welcome"))
        self.shot(g, "welcome.png")

    def test_2_user_list(self):
        g, tr = self.open(THREE, last="alex")
        QTest.mouseClick(g.view, Qt.LeftButton, Qt.NoModifier, QPoint(960, 540))
        QTest.qWait(900)
        self.assertEqual(g.root.property("currentUserName"), "alex")
        self.child(g, "passwordField").setProperty("text", "secret")
        QTest.qWait(400)
        self.shot(g, "user-list.png")
        # pick Maria from the list (bottom-left, first row)
        QTest.mouseClick(g.view, Qt.LeftButton, Qt.NoModifier, QPoint(120, 1080 - 24 - 3 * 56 - 8 + 28))
        QTest.qWait(300)
        self.assertEqual(g.root.property("currentUserName"), "maria")

    def test_3_expired_password(self):
        g, tr = self.open(ONE)
        QTest.keyClick(g.view, Qt.Key_Return)
        QTest.qWait(900)
        self.type(g, "old")
        QTest.keyClick(g.view, Qt.Key_Return)
        tr.deliver({"type": "message", "kind": "info", "text": "Your password has expired. Choose a new one."})
        tr.deliver({"type": "prompt", "echo": False, "text": "New password: "})
        QTest.qWait(300)
        pw = self.child(g, "passwordField")
        self.assertEqual(pw.property("placeholderText"), "New password: ")
        self.assertFalse(g.root.property("busy"))
        self.shot(g, "new-password.png")
        self.type(g, "n3w")
        QTest.keyClick(g.view, Qt.Key_Return)
        self.assertEqual(tr.sent[-1], {"type": "response", "text": "n3w"})
        tr.deliver({"type": "prompt", "echo": False, "text": "Retype new password: "})
        QTest.qWait(100)
        QTest.keyClick(g.view, Qt.Key_Escape)  # changes their mind
        QTest.qWait(200)
        self.assertEqual(tr.sent[-1], {"type": "cancel"})
        self.assertTrue(g.root.property("locked"))
        tr.deliver({"type": "failed", "text": "Signing in was cancelled."})
        QTest.qWait(100)
        self.assertTrue(g.root.property("locked"), "a late failure keeps the lock view")
        QTest.keyClick(g.view, Qt.Key_Space)   # keys still unlock (focus not stolen)
        QTest.qWait(700)
        self.assertFalse(g.root.property("locked"))
        self.assertEqual(self.child(g, "passwordField").property("placeholderText"), "Password")

    def test_4_power_menu_and_larger_text(self):
        g, tr = self.open(ONE)
        QTest.keyClick(g.view, Qt.Key_Return)
        QTest.qWait(900)
        btn = self.child(g, "powerButton")
        p = btn.mapToScene(btn.boundingRect().center()).toPoint()
        QTest.mouseClick(g.view, Qt.LeftButton, Qt.NoModifier, p)
        QTest.qWait(300)
        self.shot(g, "power-menu.png")
        item = find_item(g.view.contentItem(), "sleepItem")  # popups live in the overlay
        self.assertIsNotNone(item)
        ip = item.mapToScene(item.boundingRect().center()).toPoint()
        QTest.mouseClick(g.view, Qt.LeftButton, Qt.NoModifier, ip)
        QTest.qWait(100)
        self.assertEqual(tr.sent[-1], {"type": "power", "action": "suspend"})
        a11y = self.child(g, "a11yButton")
        QTest.mouseClick(g.view, Qt.LeftButton, Qt.NoModifier, a11y.mapToScene(a11y.boundingRect().center()).toPoint())
        QTest.qWait(600)
        self.assertAlmostEqual(g.root.property("a11yScale"), 1.3)
        self.shot(g, "larger-text.png")

    def test_5_notice_and_no_users(self):
        g, tr = self.open([], last="", notice="Couldn't start your session.")
        QTest.qWait(600)
        self.assertFalse(g.root.property("locked"))  # an error unlocks so it is seen
        self.assertTrue(self.child(g, "userField").property("visible"))
        self.shot(g, "notice-manual-user.png")

    def test_6_fallback_form(self):
        bad = os.path.join(self.tmp, "badtheme")
        os.makedirs(bad, exist_ok=True)
        with open(os.path.join(bad, "Main.qml"), "w") as f:
            f.write("import QtQuick\nThisIsNotAType {}\n")
        tr = FakeTransport(hello(THREE, last="alex"))
        cfg = config_mod.parse_config("")
        n = len(MESSAGES)
        g = greeter.build(self.app, tr, theme_dir=bad, cfg=cfg)
        del MESSAGES[n:]  # the failure is expected here
        self.assertIsInstance(g, greeter.FallbackGreeter)
        g.win.resize(1024, 640)
        g.show(full=False)
        tr.start()
        QTest.qWait(200)
        self.assertEqual(g.user.currentText(), "alex")
        g.password.setText("pw")
        g.submit()
        self.assertEqual(tr.sent[-1]["type"], "login")
        self.assertEqual(tr.sent[-1]["user"], "alex")
        g.win.grab().save(os.path.join(SCREENS, "fallback-form.png"))
        g.win.close()

    @classmethod
    def tearDownClass(cls):
        bad = [m for m in MESSAGES if "propagateSizeHints" not in m]
        if bad:
            raise AssertionError("Qt warnings:\n" + "\n".join(bad))


if __name__ == "__main__":
    import PySide6
    print("PySide6", PySide6.__version__, file=sys.stderr)
    unittest.main(verbosity=2)
