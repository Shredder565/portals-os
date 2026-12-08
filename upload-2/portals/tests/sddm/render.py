#!/usr/bin/env python3
"""Offscreen render harness for the Portals SDDM theme.

Loads share/sddm/themes/portals/Main.qml in a QQuickView with mock SDDM
context objects (sddm, userModel, sessionModel, keyboard, config), drives the
UI through its states and writes screenshots to tests/sddm/screens/.

    pip install --break-system-packages PySide6 pillow
    python3 tests/sddm/render.py            # exits non-zero on QML warnings/failures

Screens: lock.png, signin.png, signin-error.png, signin-multi-user.png,
plus lock-fallback.png (missing wallpaper -> gradient).
"""
import os
import sys
import warnings

warnings.filterwarnings("ignore", category=DeprecationWarning)  # PySide6 QQmlPropertyMap ctor

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
os.environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")

from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter
from PySide6.QtCore import (QAbstractListModel, QByteArray, QModelIndex, QObject, QPoint, Qt,
                            QUrl, Property, Signal, Slot, qInstallMessageHandler, QtMsgType)
from PySide6.QtGui import QGuiApplication
from PySide6.QtQml import QQmlPropertyMap
from PySide6.QtQuick import QQuickItem, QQuickView
from PySide6.QtTest import QTest

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
THEME = REPO / "share" / "sddm" / "themes" / "portals"
SCREENS = HERE / "screens"
GEN = HERE / "generated"

MESSAGES = []


def msg_handler(mode, ctx, text):
    kind = {QtMsgType.QtDebugMsg: "debug", QtMsgType.QtInfoMsg: "info",
            QtMsgType.QtWarningMsg: "warning", QtMsgType.QtCriticalMsg: "critical",
            QtMsgType.QtFatalMsg: "fatal"}.get(mode, str(mode))
    MESSAGES.append((kind, text))
    print(f"[qt {kind}] {text}", file=sys.stderr)


# --------------------------------------------------------------- test assets
def make_assets():
    GEN.mkdir(parents=True, exist_ok=True)
    SCREENS.mkdir(parents=True, exist_ok=True)
    w, h = 1920, 1080
    img = Image.new("RGB", (w, h))
    px = img.load()
    top, mid, bot = (58, 34, 20), (196, 92, 24), (30, 20, 12)
    for y in range(h):
        t = y / (h - 1)
        if t < 0.6:
            k = t / 0.6
            c = tuple(int(top[i] + (mid[i] - top[i]) * k) for i in range(3))
        else:
            k = (t - 0.6) / 0.4
            c = tuple(int(mid[i] + (bot[i] - mid[i]) * k) for i in range(3))
        for x in range(w):
            px[x, y] = c
    d = ImageDraw.Draw(img)
    d.ellipse((1250, 380, 1550, 680), fill=(245, 170, 80))           # low sun
    d.polygon([(0, 760), (400, 640), (800, 720), (1300, 620), (1920, 740), (1920, 1080), (0, 1080)],
              fill=(52, 30, 18))                                     # hills
    for i, x in enumerate(range(80, 1920, 160)):                     # trees
        hh = 140 + (i * 37) % 90
        d.polygon([(x, 1000 - hh), (x - 45, 1000), (x + 45, 1000)], fill=(36, 22, 13))
    img = img.filter(ImageFilter.GaussianBlur(1.2))
    img.save(GEN / "wallpaper.png")

    face = Image.new("RGB", (256, 256), (90, 120, 110))
    fd = ImageDraw.Draw(face)
    fd.ellipse((78, 40, 178, 140), fill=(240, 205, 170))
    fd.ellipse((30, 150, 226, 330), fill=(60, 80, 140))
    face.save(GEN / "face-alex.png")


# ------------------------------------------------------------------- mocks
class MockSddm(QObject):
    loginSucceeded = Signal()
    loginFailed = Signal()
    informationMessage = Signal(str)

    def __init__(self):
        super().__init__()
        self.calls = []

    def _true(self):
        return True

    canReboot = Property(bool, _true, constant=True)
    canPowerOff = Property(bool, _true, constant=True)
    canSuspend = Property(bool, _true, constant=True)
    canHibernate = Property(bool, lambda self: False, constant=True)
    canHybridSleep = Property(bool, lambda self: False, constant=True)
    hostName = Property(str, lambda self: "portals-test", constant=True)

    @Slot(str, str, int)
    def login(self, user, password, session):
        self.calls.append(("login", user, password, session))
        if password == "pass":
            self.loginSucceeded.emit()
        else:
            self.loginFailed.emit()

    @Slot()
    def reboot(self):
        self.calls.append(("reboot",))

    @Slot()
    def powerOff(self):
        self.calls.append(("powerOff",))

    @Slot()
    def suspend(self):
        self.calls.append(("suspend",))


class ListModel(QAbstractListModel):
    def __init__(self, roles, rows, last_index=0):
        super().__init__()
        self._roles = {Qt.UserRole + 1 + i: r for i, r in enumerate(roles)}
        self._rows = rows
        self._last = last_index

    def rowCount(self, parent=QModelIndex()):
        return 0 if parent.isValid() else len(self._rows)

    def data(self, index, role=Qt.DisplayRole):
        if not index.isValid():
            return None
        row = self._rows[index.row()]
        if role == Qt.DisplayRole:
            role = Qt.UserRole + 1
        name = self._roles.get(role)
        return row.get(name) if name else None

    def roleNames(self):
        return {k: QByteArray(v.encode()) for k, v in self._roles.items()}

    def _count(self):
        return len(self._rows)

    def _last_index(self):
        return self._last

    count = Property(int, _count, constant=True)
    lastIndex = Property(int, _last_index, constant=True)


class MockUserModel(ListModel):
    def __init__(self, rows, last_index=0):
        super().__init__(["name", "realName", "homeDir", "icon", "needsPassword"], rows, last_index)

    def _last_user(self):
        return self._rows[self._last]["name"] if self._rows else ""

    lastUser = Property(str, _last_user, constant=True)
    disableAvatarsThreshold = Property(int, lambda self: 7, constant=True)
    containsAllUsers = Property(bool, lambda self: True, constant=True)


class MockSessionModel(ListModel):
    def __init__(self, rows, last_index=0):
        super().__init__(["name", "file", "comment"], rows, last_index)


class MockLayout(QObject):
    def __init__(self, short, long):
        super().__init__()
        self._s, self._l = short, long

    shortName = Property(str, lambda self: self._s, constant=True)
    longName = Property(str, lambda self: self._l, constant=True)


class MockKeyboard(QObject):
    capsLockChanged = Signal()
    currentLayoutChanged = Signal()

    def __init__(self, caps=False):
        super().__init__()
        self._caps = caps
        self._layouts = [MockLayout("us", "English (US)"), MockLayout("de", "German")]
        self._current = 0

    def _get_caps(self):
        return self._caps

    def _set_caps(self, v):
        if v != self._caps:
            self._caps = v
            self.capsLockChanged.emit()

    def _get_cur(self):
        return self._current

    def _set_cur(self, v):
        if v != self._current:
            self._current = v
            self.currentLayoutChanged.emit()

    capsLock = Property(bool, _get_caps, _set_caps, notify=capsLockChanged)
    numLock = Property(bool, lambda self: False, constant=True)
    layouts = Property("QVariantList", lambda self: self._layouts, constant=True)
    currentLayout = Property(int, _get_cur, _set_cur, notify=currentLayoutChanged)


USERS_1 = [dict(name="maria", realName="Maria Lindqvist", homeDir="/home/maria",
                icon="/usr/share/sddm/faces/.face.icon", needsPassword=True)]
USERS_3 = [
    dict(name="maria", realName="Maria Lindqvist", homeDir="/home/maria",
         icon="/usr/share/sddm/faces/.face.icon", needsPassword=True),
    None,  # filled with generated face path in main()
    dict(name="guest", realName="", homeDir="/home/guest", icon="", needsPassword=False),
]
SESSIONS = [dict(name="Plasma (Wayland)", file="plasma.desktop", comment=""),
            dict(name="Plasma (X11)", file="plasmax11.desktop", comment="")]


# ----------------------------------------------------------------- harness
class Run:
    def __init__(self, users, last_index=0, background=None, caps=False):
        self.sddm = MockSddm()
        self.users = MockUserModel(users, last_index)
        self.sessions = MockSessionModel(SESSIONS, 0)
        self.keyboard = MockKeyboard(caps)
        self.config = QQmlPropertyMap()
        self.config.insert("background", background if background is not None else str(GEN / "wallpaper.png"))
        self.config.insert("accent", "#E8731A")
        self.config.insert("font", "")
        self.config.insert("clock24h", "true")

        self.view = QQuickView()
        self.view.setResizeMode(QQuickView.SizeRootObjectToView)
        self.view.setColor(Qt.black)
        self.view.engine().warnings.connect(
            lambda ws: [MESSAGES.append(("qml-warning", w.toString())) for w in ws])
        ctx = self.view.rootContext()
        for name, obj in (("sddm", self.sddm), ("userModel", self.users), ("sessionModel", self.sessions),
                          ("keyboard", self.keyboard), ("config", self.config)):
            ctx.setContextProperty(name, obj)
        self.view.resize(1920, 1080)
        self.view.setSource(QUrl.fromLocalFile(str(THEME / "Main.qml")))
        if self.view.status() != QQuickView.Ready:
            for e in self.view.errors():
                MESSAGES.append(("qml-error", e.toString()))
            raise SystemExit("Main.qml failed to load:\n" + "\n".join(e.toString() for e in self.view.errors()))
        self.view.show()
        self.view.requestActivate()
        QTest.qWait(600)
        self.root = self.view.rootObject()

    def child(self, name):
        return self.root.findChild(QObject, name)

    def shot(self, name):
        QTest.qWait(50)
        img = self.view.grabWindow()
        path = SCREENS / name
        img.save(str(path))
        print(f"saved {path.relative_to(REPO)}  ({img.width()}x{img.height()})")

    def call(self, fn, *args):
        # QML functions take QVariant args; invoke via the meta-object.
        from PySide6.QtCore import QMetaObject, Q_ARG
        QMetaObject.invokeMethod(self.root, fn, *[Q_ARG("QVariant", a) for a in args])

    def close(self):
        self.view.close()
        self.view.deleteLater()
        QTest.qWait(50)


FAILURES = []


def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what)
    if not cond:
        FAILURES.append(what)


def main():
    qInstallMessageHandler(msg_handler)
    app = QGuiApplication(sys.argv)
    make_assets()
    USERS_3[1] = dict(name="alex", realName="Alex Moreau", homeDir="/home/alex",
                      icon=str(GEN / "face-alex.png"), needsPassword=True)

    # ---- single user: lock -> sign-in -> wrong password -> right password
    r = Run(USERS_1)
    print("scene graph API:", r.view.rendererInterface().graphicsApi().name,
          "(Software => MultiEffect blur/mask replaced by the theme's fallbacks)")
    check(r.root.property("locked") is True, "starts on lock view")
    r.shot("lock.png")

    QTest.keyClick(r.view, Qt.Key_Space)
    QTest.qWait(900)
    check(r.root.property("locked") is False, "key press unlocks to sign-in view")
    pw = r.child("passwordField")
    check(pw is not None and pw.property("activeFocus"), "password field has focus after unlock")
    r.shot("signin.png")

    for ch in "wrong":
        QTest.keyClick(r.view, ch)
    check(pw.property("text") == "wrong", "typing goes into password field")
    QTest.keyClick(r.view, Qt.Key_Return)
    QTest.qWait(700)
    check(r.sddm.calls[-1] == ("login", "maria", "wrong", 0), "Enter calls sddm.login(user, pw, session)")
    err = r.child("errorText")
    check(err.property("text") == "That password is incorrect. Try again.", "error message shown")
    check(pw.property("text") == "" and pw.property("activeFocus"), "field cleared and refocused")
    r.shot("signin-error.png")

    # passwordless: submit with empty password must still call login
    pw.setProperty("text", "")
    r.call("submit")
    QTest.qWait(100)
    check(r.sddm.calls[-1] == ("login", "maria", "", 0), "empty password still submits")

    pw.setProperty("text", "pass")
    r.call("submit")
    QTest.qWait(100)
    check(r.sddm.calls[-1][2] == "pass" and r.root.property("busy") is False, "correct password -> loginSucceeded")

    QTest.keyClick(r.view, Qt.Key_Escape)
    QTest.qWait(100)
    check(r.root.property("locked") is True, "Escape returns to lock view")
    r.close()

    # ---- three users, caps lock on, select the user with a picture
    r = Run(USERS_3, last_index=0, caps=True)
    QTest.mouseClick(r.view, Qt.LeftButton, Qt.NoModifier, QPoint(960, 540))
    QTest.qWait(900)
    check(r.root.property("locked") is False, "click unlocks")
    r.call("selectUser", 1)
    QTest.qWait(400)
    check(r.root.property("currentUserName") == "alex", "user switch via list")
    r.child("passwordField").setProperty("text", "secret")
    QTest.qWait(100)
    r.shot("signin-multi-user.png")
    r.call("submit")
    QTest.qWait(100)
    check(r.sddm.calls[-1][1] == "alex", "login uses selected user")
    r.close()

    # ---- missing wallpaper -> gradient fallback
    r = Run(USERS_1, background="/nonexistent/wallpaper.png")
    r.shot("lock-fallback.png")
    r.close()

    # Missing-file warning in the fallback run is expected; anything else is not.
    problems = [m for m in MESSAGES
                if m[0] in ("warning", "critical", "fatal", "qml-warning", "qml-error")
                and "/nonexistent/wallpaper.png" not in m[1]]
    print("\n--- Qt/QML messages ---")
    for kind, text in MESSAGES:
        print(f"{kind}: {text}")
    if not MESSAGES:
        print("(none)")
    print(f"\n{len(FAILURES)} check(s) failed, {len(problems)} unexpected warning(s)")
    return 1 if FAILURES or problems else 0


if __name__ == "__main__":
    sys.exit(main())
