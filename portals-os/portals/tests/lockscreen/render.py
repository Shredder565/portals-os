#!/usr/bin/env python3
"""Offscreen render + behaviour test for the Portals lock screen.

Loads share/plasma/look-and-feel/org.portals.autumn.desktop/contents/lockscreen/
LockScreen.qml in a QQuickView the way kscreenlocker_greet does (Plasma 6.3,
greeter/greeterapp.cpp): context properties authenticator, kscreenlocker_userName,
kscreenlocker_userImage, config, wallpaper (+ wallpaper item re-parented to the
root at z -1000), i18nd() via the context object, and mock org.kde.* QML modules
from ./mocks. Drives the UI and writes screenshots to ./screens/.

    pip install --break-system-packages PySide6 pillow
    python3 tests/lockscreen/render.py      # non-zero exit on failed checks / QML warnings

Screens: lock.png, unlock.png, error.png, nopassword.png, lock-fallback.png
"""
import os
import sys
import warnings

warnings.filterwarnings("ignore", category=DeprecationWarning)  # PySide6 QQmlPropertyMap ctor

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
os.environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")

from pathlib import Path

import shiboken6
from PIL import Image, ImageDraw, ImageFilter
from PySide6.QtCore import (QByteArray, QObject, QPoint, Qt, QTimer, QUrl, Property, Signal, Slot,
                            QtMsgType, qInstallMessageHandler)
from PySide6.QtGui import QGuiApplication
from PySide6.QtQml import QQmlComponent, QQmlPropertyMap
from PySide6.QtQuick import QQuickItem, QQuickView
from PySide6.QtTest import QTest

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
PKG = REPO / "share" / "plasma" / "look-and-feel" / "org.portals.autumn.desktop" / "contents" / "lockscreen"
SCREENS = HERE / "screens"
MOCKS = HERE / "mocks"
GEN = Path(os.environ.get("TMPDIR", "/tmp")) / "portals-lockscreen-test"

MESSAGES = []
FAILURES = []


def msg_handler(mode, ctx, text):
    kind = {QtMsgType.QtDebugMsg: "debug", QtMsgType.QtInfoMsg: "info",
            QtMsgType.QtWarningMsg: "warning", QtMsgType.QtCriticalMsg: "critical",
            QtMsgType.QtFatalMsg: "fatal"}.get(mode, str(mode))
    MESSAGES.append((kind, text))
    print(f"[qt {kind}] {text}", file=sys.stderr)


def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what)
    if not cond:
        FAILURES.append(what)


# --------------------------------------------------------------- test assets
def make_assets():
    GEN.mkdir(parents=True, exist_ok=True)
    SCREENS.mkdir(parents=True, exist_ok=True)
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
    img.filter(ImageFilter.GaussianBlur(1.2)).save(GEN / "wallpaper.png")
    # second, cooler image so the fallback run is visibly different
    img.transpose(Image.FLIP_LEFT_RIGHT).save(GEN / "fallback.png")

    face = Image.new("RGB", (256, 256), (90, 120, 110))
    fd = ImageDraw.Draw(face)
    fd.ellipse((78, 40, 178, 140), fill=(240, 205, 170))
    fd.ellipse((30, 150, 226, 330), fill=(60, 80, 140))
    face.save(GEN / "face.png")


# ------------------------------------------------------------------- mocks
class I18n(QObject):
    """Stand-in for KLocalizedQmlContext (i18nd / i18ndc context functions)."""

    @staticmethod
    def _sub(text, args):
        for i, a in enumerate(args, 1):
            text = text.replace(f"%{i}", str(a))
        return text

    @Slot(str, str, result=str)
    @Slot(str, str, "QVariant", result=str)
    def i18nd(self, domain, text, *args):
        return self._sub(text, args)

    @Slot(str, str, str, result=str)
    def i18ndc(self, domain, ctx, text):
        return text

    @Slot(str, result=str)
    def i18n(self, text):
        return text


class MockAuthenticator(QObject):
    """Mirrors PamAuthenticators (kscreenlocker greeter/pamauthenticators.h)."""
    busyChanged = Signal()
    promptChanged = Signal()
    promptForSecretChanged = Signal()
    infoMessageChanged = Signal()
    errorMessageChanged = Signal()
    succeeded = Signal()
    failed = Signal(int, QObject)
    noninteractiveError = Signal(int, QObject)
    noninteractiveInfo = Signal(int, QObject)
    authenticatorTypesChanged = Signal()
    stateChanged = Signal()
    hadPromptChanged = Signal()

    def __init__(self, password="pass", types=0):
        super().__init__()
        self.password = password       # None => passwordless account (PAM succeeds w/o prompt)
        self.calls = []
        self._busy = False
        self._state = 0
        self._hadPrompt = False
        self._unlocked = False
        self._types = types
        self._prompt = ""
        self._secret = ""
        self._info = ""
        self._error = ""

    def _set_busy(self, b):
        if b != self._busy:
            self._busy = b
            self.busyChanged.emit()

    busy = Property(bool, lambda s: s._busy, notify=busyChanged)
    prompt = Property(str, lambda s: s._prompt, notify=promptChanged)
    promptForSecret = Property(str, lambda s: s._secret, notify=promptForSecretChanged)
    infoMessage = Property(str, lambda s: s._info, notify=infoMessageChanged)
    errorMessage = Property(str, lambda s: s._error, notify=errorMessageChanged)
    unlocked = Property(bool, lambda s: s._unlocked, notify=succeeded)
    authenticatorTypes = Property(int, lambda s: s._types, notify=authenticatorTypesChanged)
    state = Property(int, lambda s: s._state, notify=stateChanged)
    hadPrompt = Property(bool, lambda s: s._hadPrompt, notify=hadPromptChanged)

    @Slot()
    def startAuthenticating(self):
        self.calls.append(("startAuthenticating",))
        if self._state == 1:
            return
        self._state = 1
        self.stateChanged.emit()
        if self.password is None:
            # pam_unix with an empty password / nopasswdlogin: success without a prompt
            QTimer.singleShot(50, self._succeed)
        else:
            QTimer.singleShot(20, self._ask)

    def _ask(self):
        if not self._hadPrompt:
            self._hadPrompt = True
            self.hadPromptChanged.emit()
        self._secret = "Password: "
        self.promptForSecretChanged.emit()

    def _succeed(self):
        self._unlocked = True
        self.succeeded.emit()

    @Slot()
    def stopAuthenticating(self):
        self.calls.append(("stopAuthenticating",))
        self._state = 0
        self.stateChanged.emit()

    @Slot(QByteArray)
    def respond(self, response):
        pw = bytes(response).decode()
        self.calls.append(("respond", pw))
        self._set_busy(True)

        def finish():
            self._set_busy(False)
            if pw == self.password:
                self._succeed()
            else:
                self._state = 0
                self.stateChanged.emit()
                self.failed.emit(0, self)
        QTimer.singleShot(150, finish)

    @Slot()
    def cancel(self):
        self.calls.append(("cancel",))

    def last(self, name):
        return [c for c in self.calls if c[0] == name]


class MockSession(QObject):
    changed = Signal()

    def __init__(self, can_switch=True):
        super().__init__()
        self._can = can_switch
        self.calls = []

    canSwitchUser = Property(bool, lambda s: s._can, notify=changed)

    @Slot(str)
    def record(self, what):
        self.calls.append(what)


class MockKeys(QObject):
    capsLockChanged = Signal()

    def __init__(self, caps=False, layouts=None):
        super().__init__()
        self._caps = caps
        self._layouts = layouts or []

    def _set_caps(self, v):
        if v != self._caps:
            self._caps = v
            self.capsLockChanged.emit()

    capsLock = Property(bool, lambda s: s._caps, _set_caps, notify=capsLockChanged)
    layouts = Property("QVariantList", lambda s: s._layouts, constant=True)


LAYOUTS = [{"shortName": "us", "displayName": "", "longName": "English (US)"},
           {"shortName": "de", "displayName": "", "longName": "German"}]


# ----------------------------------------------------------------- harness
class Run:
    def __init__(self, password="pass", with_wallpaper=True, fallback=None, user_image=None,
                 can_switch=True, caps=False, layouts=None, suspend=False, types=0):
        self.auth = MockAuthenticator(password, types)
        self.session = MockSession(can_switch)
        self.keystate = MockKeys(caps, layouts)
        self.i18n = I18n()
        self.quits = 0
        self.config = QQmlPropertyMap()
        self.config.insert("alwaysShowClock", True)

        self.view = QQuickView()
        eng = self.view.engine()
        eng.addImportPath(str(MOCKS))
        eng.warnings.connect(lambda ws: [MESSAGES.append(("qml-warning", w.toString())) for w in ws])
        eng.quit.connect(self._on_quit)
        self.view.setResizeMode(QQuickView.SizeRootObjectToView)
        self.view.setColor(Qt.black)
        self.view.resize(1920, 1080)
        ctx = self.view.rootContext()
        ctx.setContextObject(self.i18n)
        ctx.setContextProperty("authenticator", self.auth)
        ctx.setContextProperty("kscreenlocker_userName", "Maria Lindqvist")
        ctx.setContextProperty("kscreenlocker_userImage", user_image if user_image is not None else "")
        ctx.setContextProperty("org_kde_plasma_screenlocker_greeter_interfaceVersion", 2)
        ctx.setContextProperty("defaultToSwitchUser", False)
        ctx.setContextProperty("config", self.config)
        ctx.setContextProperty("mockSession", self.session)
        ctx.setContextProperty("mockKeys", self.keystate)

        self.wallpaper = None
        if with_wallpaper:
            comp = QQmlComponent(eng, QUrl.fromLocalFile(str(HERE / "MockWallpaper.qml")))
            self.wallpaper = comp.createWithInitialProperties(
                {"image": QUrl.fromLocalFile(str(GEN / "wallpaper.png"))}, ctx)
            if self.wallpaper is None:
                raise SystemExit("MockWallpaper.qml: " + "\n".join(e.toString() for e in comp.errors()))
            ctx.setContextProperty("wallpaper", self.wallpaper)
            ctx.setContextProperty("wallpaperIntegration", self.wallpaper)

        if fallback is not None:
            self.view.setInitialProperties({"fallbackWallpaper": fallback})
        self.view.setSource(QUrl.fromLocalFile(str(PKG / "LockScreen.qml")))
        if self.view.status() != QQuickView.Ready:
            for e in self.view.errors():
                MESSAGES.append(("qml-error", e.toString()))
            raise SystemExit("LockScreen.qml failed to load:\n" + "\n".join(e.toString() for e in self.view.errors()))
        self.root = self.view.rootObject()

        # greeterapp.cpp: setWallpaperItemProperties() + magic properties
        if self.wallpaper is not None:
            self.wallpaper.setParentItem(self.root)
            self.wallpaper.setZ(-1000)
            self.wallpaper.setProperty("anchors.fill", None)
            self.wallpaper.setWidth(self.root.width())
            self.wallpaper.setHeight(self.root.height())
        self.root.setProperty("locked", True)
        self.root.setProperty("suspendToRamSupported", suspend)
        self.root.setProperty("suspendToDiskSupported", False)
        self.suspends = 0
        self.root.suspendToRam.connect(self._on_suspend)

        self.view.show()
        self.view.requestActivate()
        QTest.qWait(700)

    def _on_quit(self):
        self.quits += 1

    def _on_suspend(self):
        self.suspends += 1

    def child(self, name):
        return self.root.findChild(QObject, name)

    def visible(self, name):
        o = self.child(name)
        return o is not None and bool(o.property("visible")) and o.property("opacity") > 0.5

    def shot(self, name):
        QTest.qWait(50)
        img = self.view.grabWindow()
        path = SCREENS / name
        img.save(str(path))
        print(f"saved {path.relative_to(REPO)}  ({img.width()}x{img.height()})")

    def keys(self, text):
        for ch in text:
            QTest.keyClick(self.view, ch)

    def close(self):
        # Destroy the view (and its QML) before the mock context objects go away.
        self.view.close()
        shiboken6.delete(self.view)
        if self.wallpaper is not None and shiboken6.isValid(self.wallpaper):
            shiboken6.delete(self.wallpaper)
        QTest.qWait(50)


def main():
    qInstallMessageHandler(msg_handler)
    app = QGuiApplication(sys.argv)
    make_assets()

    # ---- password account, configured wallpaper item -------------------------
    r = Run(password="pass", layouts=LAYOUTS)
    print("scene graph API:", r.view.rendererInterface().graphicsApi().name)
    root = r.root
    for p in ("viewVisible", "suspendToRamSupported", "suspendToDiskSupported", "notification"):
        check(root.metaObject().indexOfProperty(p) >= 0, f"root exposes magic property {p}")
    check(root.metaObject().indexOfSignal("suspendToRam()") >= 0, "root exposes suspendToRam() signal")
    check(r.visible("lockView") and not r.visible("signInView"), "starts on lock view")
    check(r.child("hint").property("text") == "Press a key or click to unlock", "unlock hint shown")
    check(r.auth.last("startAuthenticating") == [], "no PAM conversation before the UI wakes (as upstream)")
    r.shot("lock.png")

    QTest.keyClick(r.view, Qt.Key_Space)
    QTest.qWait(900)
    pw = r.child("passwordField")
    check(r.visible("signInView") and not r.visible("lockView"), "key press reveals sign-in view")
    check(pw is not None and pw.property("visible") and pw.property("activeFocus"), "password field visible and focused")
    check(len(r.auth.last("startAuthenticating")) >= 1, "wake calls authenticator.startAuthenticating()")
    check(r.visible("switchUserButton"), "Switch user shown when SessionManagement.canSwitchUser")
    check(r.visible("layoutButton"), "layout switcher shown with 2 layouts")
    check(not r.visible("sleepButton"), "Sleep hidden when suspendToRamSupported is false")
    check(r.child("userNameText").property("text") == "Maria Lindqvist", "user name from kscreenlocker_userName")
    r.shot("unlock.png")

    r.keys("wrong")
    check(pw.property("text") == "wrong", "typing goes into the password field")
    QTest.keyClick(r.view, Qt.Key_Return)
    QTest.qWait(60)
    check(r.auth.last("respond") == [("respond", "wrong")], "Enter calls authenticator.respond(password)")
    check(r.child("errorText").property("text") == "Unlocking…", "busy text while PAM works")
    QTest.qWait(500)
    check(r.child("errorText").property("text") == "That password is incorrect. Try again.", "failed(0) shows error")
    check(pw.property("text") == "", "failed(0) clears the field")
    check(not pw.property("enabled"), "field disabled during 3 s grace lock (as upstream)")
    r.shot("error.png")
    n_start = len(r.auth.last("startAuthenticating"))
    QTest.qWait(3200)
    check(pw.property("enabled") and pw.property("activeFocus"), "field re-enabled and focused after grace")
    check(len(r.auth.last("startAuthenticating")) > n_start, "startAuthenticating() again after grace")
    check(r.child("errorText").property("text") == "That password is incorrect. Try again.", "error stays until typing")
    r.keys("p")
    check(r.child("errorText").property("visible") is False, "typing clears the error")

    # non-interactive failure must be ignored by the password UI
    r.auth.failed.emit(1, r.auth)
    QTest.qWait(50)
    check(r.child("errorText").property("visible") is False, "failed(kind != 0) ignored")

    # Caps Lock
    r.view.rootContext().contextProperty("mockKeys").setProperty("capsLock", True)
    QTest.qWait(50)
    check(r.child("capsLockText").property("visible") is True, "Caps Lock warning shown")
    r.view.rootContext().contextProperty("mockKeys").setProperty("capsLock", False)

    # PAM info message -> notification line
    r.auth._info = "You have 1 failed login attempt"
    r.auth.infoMessageChanged.emit()
    QTest.qWait(50)
    check("failed login attempt" in r.child("notificationText").property("text"), "PAM info message shown")

    # correct password -> Qt.quit()
    pw.setProperty("text", "")
    r.keys("pass")
    QTest.keyClick(r.view, Qt.Key_Return)
    QTest.qWait(400)
    check(r.auth.last("respond")[-1] == ("respond", "pass"), "second attempt responds with new password")
    check(r.quits == 1, "succeeded (hadPrompt) -> Qt.quit()")

    # Escape returns to the lock view and clears the field
    QTest.keyClick(r.view, Qt.Key_Escape)
    QTest.qWait(900)
    check(r.visible("lockView") and not r.visible("signInView"), "Escape returns to lock view")
    check(pw.property("text") == "", "Escape clears the password")
    # typing on the lock view keeps the first character
    QTest.keyClick(r.view, "x")
    QTest.qWait(600)
    check(r.visible("signInView") and pw.property("text") == "x", "first typed character is kept")
    r.close()

    # ---- passwordless account, mouse click, avatar picture ------------------------
    r = Run(password=None, user_image=str(GEN / "face.png"), can_switch=False, suspend=True,
            types=1)
    QTest.mouseClick(r.view, Qt.LeftButton, Qt.NoModifier, QPoint(960, 540))
    QTest.qWait(900)
    check(r.visible("signInView"), "click reveals sign-in view")
    nop = r.child("noPasswordUnlock")
    check(nop is not None and nop.property("visible"), "passwordless: NoPasswordUnlock shown")
    check(r.child("unlockButton") is not None and r.child("unlockButton").property("activeFocus"),
          "passwordless: Unlock button focused")
    check(not r.visible("switchUserButton"), "Switch user hidden when canSwitchUser is false")
    check(r.visible("sleepButton"), "Sleep shown when suspendToRamSupported")
    r.shot("nopassword.png")
    QTest.keyClick(r.view, Qt.Key_Return)
    QTest.qWait(100)
    check(r.quits == 1, "passwordless: Enter on Unlock -> Qt.quit()")
    check(r.auth.last("respond") == [], "passwordless: no respond() call")
    QTest.mouseClick(r.view, Qt.LeftButton, Qt.NoModifier,
                     r.child("sleepButton").mapToScene(r.child("sleepButton").boundingRect().center()).toPoint())
    QTest.qWait(50)
    check(r.suspends == 1, "Sleep button emits suspendToRam()")
    r.close()

    # ---- no wallpaper item from the greeter -> fallback image ----------------------
    r = Run(with_wallpaper=False, fallback=QUrl.fromLocalFile(str(GEN / "fallback.png")))
    r.shot("lock-fallback.png")
    QTest.keyClick(r.view, Qt.Key_Space)
    QTest.qWait(900)
    r.shot("unlock-fallback.png")
    r.close()

    # ---- nothing at all -> brown gradient (missing-file warning expected) ----------
    r = Run(with_wallpaper=False, fallback=QUrl.fromLocalFile("/nonexistent/wallpaper.png"))
    r.shot("lock-gradient.png")
    r.close()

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
