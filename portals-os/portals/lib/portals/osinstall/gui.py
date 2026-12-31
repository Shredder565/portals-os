"""Install Portals window: a Qt Quick (QML) front end over the install engine.

The QML lives in share/osinstall/qml (installed to /usr/share/portals/osinstall/qml).
`Installer` below is the only thing the QML talks to: it holds every answer,
checks them with the Plan's own validation, runs the install in a worker
thread and forwards progress and log lines. The QML never sees anything it
should not keep (the password is only passed in, never read back out).

Screens (Installer.screen):
  0 Welcome  1 Region ("Does this look right?")  2 Disk  3 Account
  4 Review  5 Installing  6 Done  7 Failed
"""
import os
import subprocess
import sys
import time

from PySide6.QtCore import (Property, QBuffer, QEvent, QIODevice, QObject, QPointF, QRectF,
                            QStringListModel, Qt, QThread, QTimer, QUrl, Signal, Slot)
from PySide6.QtGui import (QBrush, QColor, QConicalGradient, QFont, QFontDatabase, QGuiApplication,
                           QIcon, QImage, QPainter, QRadialGradient)
from PySide6.QtQml import QQmlApplicationEngine
from PySide6.QtQuick import QQuickImageProvider

from . import choices as C
from .choices import reduced_motion  # noqa: F401 (part of this module's API)
from . import plan as P
from .runner import InstallError, run_install

WELCOME, REGION, DISK, ACCOUNT, REVIEW, INSTALLING, DONE, FAILED = range(8)
SCREEN_NAMES = ["welcome", "region", "disk", "account", "review", "installing", "done", "failed"]

HERE = os.path.dirname(os.path.abspath(__file__))
QML_DIRS = ["/usr/share/portals/osinstall/qml",
            os.path.normpath(os.path.join(HERE, "..", "..", "..", "share", "osinstall", "qml"))]
FONT_CHOICES = ("Geist", "Inter", "Noto Sans")
AVATAR_COLORS = ["#E8792B", "#F2B45A", "#D9826B", "#C7A27A", "#E6C7A3", "#B98A5E"]
LOG_LIMIT = 5000


def qml_dir():
    """The repository copy when running from a checkout, else the installed one."""
    here = QML_DIRS[1]
    if os.path.isfile(os.path.join(here, "Main.qml")) and not HERE.startswith("/usr/"):
        return here
    for d in QML_DIRS:
        if os.path.isfile(os.path.join(d, "Main.qml")):
            return d
    return QML_DIRS[0]


def pick_font(families=None):
    fams = set(families if families is not None else QFontDatabase.families())
    for f in FONT_CHOICES:
        if f in fams:
            return f
    return QGuiApplication.font().family() if QGuiApplication.instance() else "sans-serif"


# ---------------------------------------------------------------- pictures ---

def _color(spec):
    """'e8792b' or 'e8792b4d' (with alpha) -> QColor."""
    spec = spec.strip("#")
    c = QColor("#" + spec[:6])
    if len(spec) == 8:
        c.setAlpha(int(spec[6:], 16))
    return c


def avatar_image(color, initial="", size=256, font_family=""):
    """The round account picture: a warm radial gradient (as the design) with
    the initial in the middle."""
    img = QImage(size, size, QImage.Format.Format_ARGB32_Premultiplied)
    img.fill(Qt.GlobalColor.transparent)
    p = QPainter(img)
    p.setRenderHint(QPainter.RenderHint.Antialiasing)
    # CSS radial-gradient(circle at 30% 30%, #FFE3C4, color 70%)
    centre = QPointF(size * 0.3, size * 0.3)
    g = QRadialGradient(centre, size * 0.99)
    g.setColorAt(0.0, QColor("#FFE3C4"))
    g.setColorAt(0.70, QColor(color))
    g.setColorAt(1.0, QColor(color))
    p.setBrush(QBrush(g))
    p.setPen(Qt.PenStyle.NoPen)
    p.drawEllipse(QRectF(0, 0, size, size))
    if initial:
        f = QFont(font_family or "sans-serif")
        f.setPixelSize(int(size * 0.375))
        f.setWeight(QFont.Weight.Bold)
        p.setFont(f)
        p.setPen(QColor("#1A0F08"))
        p.drawText(QRectF(0, 0, size, size), int(Qt.AlignmentFlag.AlignCenter), initial)
    p.end()
    return img


def png_bytes(img):
    buf = QBuffer()
    buf.open(QIODevice.OpenModeFlag.WriteOnly)
    img.save(buf, "PNG")
    return bytes(buf.data())


def _box_blur(vals, w, h, r):
    """Three passes of a box blur (close to a Gaussian) over a w*h list of 0..255."""
    if r < 1:
        return vals
    for _ in range(3):
        for horiz in (True, False):
            out = [0] * (w * h)
            n_outer, n_inner = (h, w) if horiz else (w, h)
            for o in range(n_outer):
                idx = (lambda i, o=o: o * w + i) if horiz else (lambda i, o=o: i * w + o)
                line = [vals[idx(i)] for i in range(n_inner)]
                acc = 0
                win = 2 * r + 1
                pref = [0]
                for v in line:
                    acc += v
                    pref.append(acc)
                for i in range(n_inner):
                    lo, hi = max(0, i - r), min(n_inner, i + r + 1)
                    out[idx(i)] = (pref[hi] - pref[lo]) // win
            vals = out
    return vals


def blurred(img, blur):
    """`img` blurred by about `blur` pixels (CSS blur radius). Works on a small
    copy (so it stays fast in pure Python) and scales the result back up."""
    w, h = img.width(), img.height()
    if blur < 1:
        return img
    k = max(1.0, blur / 6.0)
    sw, sh = max(1, int(w / k)), max(1, int(h / k))
    small = img.scaled(sw, sh, Qt.AspectRatioMode.IgnoreAspectRatio,
                       Qt.TransformationMode.SmoothTransformation)
    small = small.convertToFormat(QImage.Format.Format_ARGB32_Premultiplied)
    bpl = small.bytesPerLine()
    raw = bytes(small.constBits())[:bpl * sh]
    chans = [[0] * (sw * sh) for _ in range(4)]
    for y in range(sh):
        row = raw[y * bpl:y * bpl + sw * 4]
        base = y * sw
        for x in range(sw):
            for c in range(4):
                chans[c][base + x] = row[x * 4 + c]
    r = max(1, int(round(blur / k / 2)))
    chans = [_box_blur(ch, sw, sh, r) for ch in chans]
    out = bytearray(sw * sh * 4)
    for i in range(sw * sh):
        for c in range(4):
            out[i * 4 + c] = chans[c][i]
    res = QImage(bytes(out), sw, sh, sw * 4, QImage.Format.Format_ARGB32_Premultiplied).copy()
    return res.scaled(w, h, Qt.AspectRatioMode.IgnoreAspectRatio,
                      Qt.TransformationMode.SmoothTransformation)


class EffectsProvider(QQuickImageProvider):
    """image://fx/... pictures the design draws with CSS gradients and shadows,
    painted at the size the QML asks for (crisp at any scale, no shaders, so it
    also works with the software renderer):

      glow/<colour+alpha>/<mid stop alpha>      radial glow (fades out at 70 %)
      ring                                      the soft conic ring behind the logo
      avatar/<colour>                           an avatar circle without the initial
      shadow/<colour+alpha>/<radius>/<blur>     soft shadow of a rounded rectangle
    """

    def __init__(self):
        super().__init__(QQuickImageProvider.ImageType.Image)

    def requestImage(self, ident, size, requested):  # noqa: N802 - Qt API
        w = requested.width() if requested.width() > 0 else 256
        h = requested.height() if requested.height() > 0 else w
        w, h = max(2, min(w, 4096)), max(2, min(h, 4096))
        parts = ident.split("?")[0].split("/")
        kind = parts[0]
        try:
            if kind == "glow":
                img = self._glow(w, h, parts[1:])
            elif kind == "ring":
                img = self._ring(w, h)
            elif kind == "avatar":
                img = avatar_image("#" + parts[1], "", min(w, h))
            elif kind == "shadow":
                img = self._shadow(w, h, parts[1:])
            else:
                img = QImage(w, h, QImage.Format.Format_ARGB32_Premultiplied)
                img.fill(Qt.GlobalColor.transparent)
        except (IndexError, ValueError):
            img = QImage(w, h, QImage.Format.Format_ARGB32_Premultiplied)
            img.fill(Qt.GlobalColor.transparent)
        if size is not None:
            try:
                size.setWidth(img.width())
                size.setHeight(img.height())
            except AttributeError:
                pass
        return img

    @staticmethod
    def _canvas(w, h):
        img = QImage(w, h, QImage.Format.Format_ARGB32_Premultiplied)
        img.fill(Qt.GlobalColor.transparent)
        p = QPainter(img)
        p.setRenderHint(QPainter.RenderHint.Antialiasing)
        p.setPen(Qt.PenStyle.NoPen)
        return img, p

    def _glow(self, w, h, args):
        inner = _color(args[0])
        mid = QColor(inner)
        mid.setAlpha(int(args[1], 16) if len(args) > 1 else inner.alpha() // 3)
        clear = QColor(inner)
        clear.setAlpha(0)
        img, p = self._canvas(w, h)
        # CSS radial-gradient(circle, ...) reaches the farthest corner (r * sqrt 2);
        # the element itself is a circle (border-radius 50%).
        g = QRadialGradient(QPointF(w / 2, h / 2), min(w, h) / 2 * 1.41421356)
        g.setColorAt(0.0, inner)
        if len(args) > 1:
            g.setColorAt(0.38, mid)
        g.setColorAt(0.70, clear)
        g.setColorAt(1.0, clear)
        p.setBrush(QBrush(g))
        p.drawEllipse(QRectF(0, 0, w, h))
        p.end()
        return img

    def _ring(self, w, h):
        # conic-gradient(from 0deg, accent 0 at 0deg, accent .85 at 120deg,
        # #FFC48F .9 at 160deg, accent 0 at 260deg), clockwise from the top;
        # QConicalGradient runs counter-clockwise from its start angle.
        img, p = self._canvas(w, h)
        g = QConicalGradient(QPointF(w / 2, h / 2), 90)
        a = QColor(232, 121, 43, 0)
        g.setColorAt(0.0, a)
        g.setColorAt((360 - 260) / 360, a)
        g.setColorAt((360 - 160) / 360, QColor(255, 196, 143, 230))
        g.setColorAt((360 - 120) / 360, QColor(232, 121, 43, 217))
        g.setColorAt(1.0, a)
        p.setBrush(QBrush(g))
        pad = w * 0.06
        p.drawEllipse(QRectF(pad, pad, w - 2 * pad, h - 2 * pad))
        p.end()
        return blurred(img, w * 6 / 160)

    def _shadow(self, w, h, args):
        """A rounded rectangle `blur` pixels inside the picture on every side,
        blurred; with "cut", the element's own area (moved up by dy) is left
        clear, as CSS draws outer shadows only outside the element."""
        color = _color(args[0])
        radius = float(args[1]) if len(args) > 1 else 14.0
        blur = float(args[2]) if len(args) > 2 else 30.0
        dy = float(args[3]) if len(args) > 3 else 0.0
        cut = len(args) > 4 and args[4] == "cut"
        img, p = self._canvas(w, h)
        p.setBrush(color)
        p.drawRoundedRect(QRectF(blur, blur, max(1.0, w - 2 * blur), max(1.0, h - 2 * blur)),
                          radius, radius)
        p.end()
        img = blurred(img, blur)
        if cut:
            p = QPainter(img)
            p.setRenderHint(QPainter.RenderHint.Antialiasing)
            p.setCompositionMode(QPainter.CompositionMode.CompositionMode_Clear)
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(QColor(0, 0, 0))
            p.drawRoundedRect(QRectF(blur, blur - dy, max(1.0, w - 2 * blur),
                                     max(1.0, h - 2 * blur)), radius, radius)
            p.end()
        return img


# ------------------------------------------------------------------ worker ---

class InstallThread(QThread):
    progress = Signal(float, str)
    log_line = Signal(str)
    failed = Signal(str, str, str)       # title, message, step title
    succeeded = Signal()

    def __init__(self, plan, run_fn, parent=None):
        super().__init__(parent)
        self.plan, self.run_fn = plan, run_fn

    def run(self):
        try:
            self.run_fn(self.plan, on_progress=lambda f, t: self.progress.emit(float(f), t),
                        on_log=self.log_line.emit)
        except InstallError as e:
            self.failed.emit(f"Step {e.step_no}, “{e.step_title}”, failed",
                             str(e.message), str(e.step_title))
        except Exception as e:  # noqa: BLE001 - shown to the user
            self.failed.emit("The installation failed", str(e) or repr(e), "")
        else:
            self.succeeded.emit()


# ------------------------------------------------------------------ bridge ---

class FocusWatcher(QObject):
    """Focus rings only while the keyboard is used: on after Tab or an arrow
    key, off again with the next mouse click."""
    KEYS = {Qt.Key.Key_Tab, Qt.Key.Key_Backtab, Qt.Key.Key_Up, Qt.Key.Key_Down,
            Qt.Key.Key_Left, Qt.Key.Key_Right}

    def __init__(self, installer):
        super().__init__(installer)
        self.installer = installer

    def eventFilter(self, obj, ev):  # noqa: N802 - Qt API
        t = ev.type()
        if t == QEvent.Type.KeyPress and ev.key() in self.KEYS:
            self.installer.set_keyboard_focus(True)
        elif t == QEvent.Type.MouseButtonPress:
            self.installer.set_keyboard_focus(False)
        return False


def _p(kind, attr, notify):
    return Property(kind, lambda self: getattr(self, attr), notify=notify)


class Installer(QObject):
    """Everything the QML shows and every action it can take."""

    changed = Signal()            # answers, screen, validation
    progressChanged = Signal()    # install progress, stage, time left
    disksChanged = Signal()
    toast = Signal(str)           # a short message (e.g. "please wait")

    HOLD_MS = 1000

    def __init__(self, disk_provider=None, run_fn=None, firmware=None, reboot_fn=None,
                 quit_fn=None, zones=None, languages=None, keyboards=None, source=None,
                 motion=None, font=None, clock=time.monotonic, parent=None):
        super().__init__(parent)
        self.disk_provider = disk_provider
        self.run_fn = run_fn or run_install
        self.firmware = firmware or P.detect_firmware()
        self.reboot_fn = reboot_fn or (lambda: subprocess.Popen(["systemctl", "reboot"]))
        self.quit_fn = quit_fn
        self.source = source or P.detect_source()
        self.clock = clock
        self._motion = (not reduced_motion()) if motion is None else bool(motion)
        self._font = font or pick_font()
        self._screen = WELCOME
        self._kbd = False
        self._direction = 1

        self.languages = languages if languages is not None else C.list_languages()
        self.keyboards = keyboards if keyboards is not None else C.list_keyboards()
        self.zones = zones if zones is not None else C.list_timezones()
        self.locale = C.current_locale(self.languages)
        kb = C.current_keyboard()
        self.keyboard = kb if kb in {k for k, _ in self.keyboards} else \
            C.default_keyboard_for(self.locale)
        self._kb_touched = False
        tz = C.current_timezone()
        self.timezone = tz if tz in self.zones else "Etc/UTC"

        self.disks, self._disk_error, self.disk_path = [], "", ""
        self._disks_loaded = False
        self.erase_confirmed = ""     # the disk path the user held the button for

        self._avatar = 0
        self.full_name = ""
        self.password = ""
        self.password2 = ""
        self.username = ""
        self.hostname = "portals-pc"
        self._user_touched = self._host_touched = False
        self.no_password = False
        self.autologin = False
        self._tried = False
        self._errors = {}

        self._progress, self._stage, self._eta = 0.0, "", ""
        self._t0 = None
        self.installing = False
        self.thread = None
        self.plan_used = None
        self._fail_title = self._fail_message = ""
        self.log_lines = []
        self._log_model = QStringListModel(self)
        self._eta_timer = QTimer(self)
        self._eta_timer.setInterval(5000)
        self._eta_timer.timeout.connect(self._update_eta)

    # ---------------------------------------------------------- plain values
    screen = _p(int, "_screen", changed)
    direction = _p(int, "_direction", changed)
    motion = _p(bool, "_motion", changed)
    fontFamily = _p(str, "_font", changed)
    avatar = _p(int, "_avatar", changed)
    fullName = _p(str, "full_name", changed)
    userName = _p(str, "username", changed)
    hostName = _p(str, "hostname", changed)
    noPassword = _p(bool, "no_password", changed)
    autoLogin = _p(bool, "autologin", changed)
    diskPath = _p(str, "disk_path", changed)
    diskError = _p(str, "_disk_error", disksChanged)
    progress = _p(float, "_progress", progressChanged)
    stage = _p(str, "_stage", progressChanged)
    eta = _p(str, "_eta", progressChanged)
    failTitle = _p(str, "_fail_title", changed)
    failMessage = _p(str, "_fail_message", changed)
    busy = _p(bool, "installing", changed)
    keyboardFocus = _p(bool, "_kbd", changed)

    def set_keyboard_focus(self, on):
        if on != self._kbd:
            self._kbd = on
            self.changed.emit()

    @Property(int, constant=True)
    def holdMs(self):
        return self.HOLD_MS

    @Property(str, constant=True)
    def screenNames(self):
        return ",".join(SCREEN_NAMES)

    @Property("QVariantList", constant=True)
    def avatarColors(self):
        return list(AVATAR_COLORS)

    @Property(QObject, constant=True)
    def logModel(self):
        return self._log_model

    @Property(str, constant=True)
    def logPath(self):
        return P.LOG_PATH

    @Property(str, notify=changed)
    def languageName(self):
        return next((n for c, n, _k in self.languages if c == self.locale), self.locale)

    @Property(str, notify=changed)
    def keyboardName(self):
        return next((n for c, n in self.keyboards if c == self.keyboard), self.keyboard)

    @Property(str, notify=changed)
    def timezoneName(self):
        if self.timezone == "Etc/UTC":
            return "UTC (Coordinated Universal Time)"
        city, region = C.zone_parts(self.timezone)
        off = C.utc_offset(self.timezone)
        return f"{city}, {region}" + (f" ({off})" if off else "")

    @Property(str, notify=changed)
    def initial(self):
        name = self.full_name.strip()
        return name[0].upper() if name else ""

    @Property(str, notify=changed)
    def firstName(self):
        parts = self.full_name.split()
        return parts[0] if parts else "friend"

    @Property(str, notify=changed)
    def firmwareName(self):
        return C.firmware_name(self.firmware)

    @Property("QVariantMap", notify=changed)
    def errors(self):
        return dict(self._errors)

    @Property(bool, notify=changed)
    def eraseConfirmed(self):
        return bool(self.disk_path) and self.erase_confirmed == self.disk_path

    # ---------------------------------------------------------------- disks
    @Property("QVariantList", notify=disksChanged)
    def diskList(self):
        out = []
        for d in self.disks:
            item = C.describe_disk(d)
            item["selected"] = d.key == self.disk_path
            out.append(item)
        return out

    @Property(str, notify=changed)
    def diskTitle(self):
        d = self.selected_disk()
        return f"{C.disk_name(d)} ({C.disk_size(d.size)})" if d else ""

    @Property(str, notify=changed)
    def diskNotice(self):
        return C.disk_notice(self.selected_disk(), self.disks, self.firmware)

    @Property(str, notify=changed)
    def holdText(self):
        d = self.selected_disk()
        return "Hold to continue" if d and d.mode == "alongside" else "Hold to erase and continue"

    def selected_disk(self):
        return next((d for d in self.disks if d.key == self.disk_path and d.usable), None)

    @Slot()
    def refreshDisks(self):
        try:
            provider = self.disk_provider
            if provider is None:
                from .disks import list_disks as provider
            from .disks import offers
            self.disks, self._disk_error = offers(provider(), self.firmware), ""
        except Exception as e:  # noqa: BLE001 - shown to the user
            self.disks, self._disk_error = [], str(e) or e.__class__.__name__
        self._disks_loaded = True
        usable = [d for d in self.disks if d.usable]
        if not any(d.key == self.disk_path for d in usable):
            beside = [d for d in usable if d.mode == "alongside"]
            self.disk_path = beside[0].key if len(beside) == 1 else usable[0].key if len(usable) == 1 else ""
            self.erase_confirmed = ""
        self.disksChanged.emit()
        self.changed.emit()

    @Slot(str)
    def selectDisk(self, path):
        d = next((x for x in self.disks if x.key == path), None)
        if d is None or not d.usable or path == self.disk_path:
            return
        self.disk_path = path
        self.erase_confirmed = ""
        self.disksChanged.emit()
        self.changed.emit()

    @Slot(result=bool)
    def confirmErase(self):
        """Called when the hold-to-erase button was held all the way."""
        if self._screen != DISK or self.selected_disk() is None:
            return False
        self.erase_confirmed = self.disk_path
        self.changed.emit()
        return True

    # -------------------------------------------------------------- choices
    @Slot(str, str, result="QVariantList")
    def choices(self, kind, query=""):
        """Rows for a picker: [{code, title, detail, selected}] matching query."""
        words = query.casefold().replace("/", " ").replace("_", " ").split()
        rows = []
        if kind == "language":
            for code, name, _kb in self.languages:
                rows.append({"code": code, "title": name, "detail": code.split(".")[0],
                             "selected": code == self.locale})
        elif kind == "keyboard":
            for code, name in self.keyboards:
                rows.append({"code": code, "title": name, "detail": code,
                             "selected": code == self.keyboard})
        elif kind == "timezone":
            for z in self.zones:
                city, region = C.zone_parts(z)
                rows.append({"code": z, "title": city, "detail": f"{region} · {C.utc_offset(z)}"
                             if z != "Etc/UTC" else "UTC",
                             "selected": z == self.timezone})
        if words:
            rows = [r for r in rows
                    if all(w in f"{r['title']} {r['detail']} {r['code']}".casefold()
                           .replace("_", " ").replace("/", " ") for w in words)]
        return rows

    @Slot(str, str)
    def choose(self, kind, code):
        if kind == "language" and any(c == code for c, _n, _k in self.languages):
            self.locale = code
            if not self._kb_touched:
                kb = C.default_keyboard_for(code)
                if kb in {k for k, _ in self.keyboards}:
                    self.keyboard = kb
        elif kind == "keyboard" and any(c == code for c, _n in self.keyboards):
            self.keyboard = code
            self._kb_touched = True
        elif kind == "timezone" and code in self.zones:
            self.timezone = code
        else:
            return
        self.changed.emit()

    # -------------------------------------------------------------- account
    @Slot(int)
    def setAvatar(self, i):
        if 0 <= i < len(AVATAR_COLORS):
            self._avatar = i
            self.changed.emit()

    @Slot(str)
    def setFullName(self, text):
        self.full_name = text
        if not self._user_touched:
            self.username = P.derive_username(text)
            if not self._host_touched:
                self.hostname = P.derive_hostname(self.username)
        self._revalidate()

    @Slot(str)
    def setUserName(self, text):
        self.username = text.strip()
        self._user_touched = bool(text)
        if not self._user_touched:
            self.username = P.derive_username(self.full_name)
        if not self._host_touched:
            self.hostname = P.derive_hostname(self.username)
        self._revalidate()

    @Slot(str)
    def setHostName(self, text):
        self.hostname = text.strip()
        self._host_touched = bool(text)
        if not self._host_touched:
            self.hostname = P.derive_hostname(self.username)
        self._revalidate()

    @Slot(str)
    def setPassword(self, text):
        self.password = text
        self._revalidate()

    @Slot(str)
    def setPassword2(self, text):
        self.password2 = text
        self._revalidate()

    @Slot(bool)
    def setNoPassword(self, on):
        self.no_password = bool(on)
        if on:
            self.password = self.password2 = ""
        self._revalidate()

    @Slot(bool)
    def setAutoLogin(self, on):
        self.autologin = bool(on)
        self.changed.emit()

    def account_errors(self):
        """{field: message} for the account screen; empty when it is fine.
        Fields: name, password, password2, other."""
        errs = {}
        name = self.full_name.strip()
        if not name:
            errs["name"] = "Enter your name."
        probe = P.Plan(disk="/dev/null", full_name=name, username=self.username,
                       hostname=self.hostname, password=self.password,
                       no_password=self.no_password)
        for msg in probe.problems():
            low = msg.lower()
            if "your name" in low:
                errs.setdefault("name", msg)
            elif "password" in low:
                if not self.no_password and not self.password:
                    errs.setdefault("password", "Enter a password.")
                else:
                    errs.setdefault("password", msg)
            elif "user name" in low:
                if name and "name" not in errs:
                    errs.setdefault("other", msg.replace("The user name", "The sign-in name")
                                    + " Change it under More options.")
            else:
                errs.setdefault("other", msg + " Change it under More options."
                                if "computer name" in low else msg)
        if (not self.no_password and self.password and "password" not in errs
                and self.password != self.password2):
            errs["password2"] = "The passwords don't match."
        return errs

    def _revalidate(self):
        self._errors = self.account_errors() if self._tried else {}
        self.changed.emit()

    # -------------------------------------------------------------- review
    @Property("QVariantList", notify=changed)
    def reviewRows(self):
        d = self.selected_disk()
        city = C.zone_parts(self.timezone)[0] if self.timezone != "Etc/UTC" else "UTC"
        start = ("UEFI · Portals Boot Manager" if self.firmware == "uefi"
                 else "BIOS (legacy) · GRUB")
        rows = [
            {"k": "Install on", "v": ("No drive chosen" if not d else
                                      f"{C.disk_size(d.free_size)} free space of {C.disk_name(d)}" if d.mode == "alongside"
                                      else f"{C.disk_name(d)} ({C.disk_size(d.size)}) · erased")},
            *([{"k": "Stays", "v": f"{C.keeps(d)}, with all files"}] if d and d.mode == "alongside" else []),
            {"k": "Account", "v": f"{self.full_name.strip() or 'You'} ({self.username})"},
        ]
        if self.no_password or self.autologin:   # only when not the usual
            rows.append({"k": "Sign-in", "v": " · ".join(
                x for x in ("no password (test machine)" if self.no_password else "",
                            "automatic" if self.autologin else "") if x).capitalize()})
        rows += [
            {"k": "Language and region", "v": f"{self.languageName} · {city}"},
            {"k": "Keyboard", "v": self.keyboardName},
            {"k": "Start-up", "v": start},
        ]
        return rows

    # ----------------------------------------------------------- navigation
    def _go(self, idx):
        self._direction = 1 if idx >= self._screen else -1
        self._screen = idx
        if idx == DISK and not self._disks_loaded:
            self.refreshDisks()
        self.changed.emit()

    @Slot(int)
    def goTo(self, idx):
        """Jump to an earlier screen (or anywhere, for tests and the error screen)."""
        if self.installing or not (0 <= idx < len(SCREEN_NAMES)):
            return
        self._go(idx)

    @Slot(result=bool)
    def goNext(self):
        s = self._screen
        if self.installing:
            return False
        if s == WELCOME:
            self._go(REGION)
        elif s == REGION:
            self._go(DISK)
        elif s == DISK:
            if not self.eraseConfirmed:
                return False
            self._go(ACCOUNT)
        elif s == ACCOUNT:
            self._tried = True
            self._errors = self.account_errors()
            if self._errors:
                self.changed.emit()
                return False
            self._go(REVIEW)
        elif s == REVIEW:
            return self.start()
        elif s == FAILED:
            self._go(REVIEW)
        else:
            return False
        return True

    @Slot()
    def goBack(self):
        s = self._screen
        if s in (REGION, DISK, ACCOUNT, REVIEW):
            if s in (DISK, ACCOUNT):
                self.erase_confirmed = ""   # erasing is agreed to again each time
            self._go(s - 1)

    # -------------------------------------------------------------- install
    def plan(self):
        d = self.selected_disk()
        beside = d is not None and d.mode == "alongside"
        where = {"mode": "alongside", "free_start": d.free_start, "free_size": d.free_size, "first_part": d.next_part} if beside else {}
        # a Windows that stays, on this disk or another one
        stays = any("Windows" in x.systems and (beside or d is None or x.path != d.path) for x in self.disks)
        return P.Plan(disk=d.path if d else "", **where, windows=stays, firmware=self.firmware, timezone=self.timezone,
                      locale=self.locale, keyboard=self.keyboard, hostname=self.hostname,
                      full_name=self.full_name.strip(), username=self.username,
                      password="" if self.no_password else self.password,
                      no_password=self.no_password, autologin=self.autologin,
                      picture=self.picture_png(), source=self.source)

    def picture_png(self):
        try:
            return png_bytes(avatar_image(AVATAR_COLORS[self._avatar], self.initial,
                                          256, self._font))
        except Exception:  # noqa: BLE001 - the picture is optional
            return b""

    @Slot(result=bool)
    def start(self):
        if self.installing or not self.eraseConfirmed or self.account_errors():
            return False
        plan = self.plan()
        probs = plan.problems()
        if probs:
            self._fail_title = "Some answers need another look"
            self._fail_message = "\n".join(probs)
            self._go(FAILED)
            return False
        self.plan_used = plan
        self.installing = True
        self._progress, self._stage, self._eta = 0.0, "Getting ready", "Estimating time left"
        self._t0 = self.clock()
        self.log_lines = []
        self._log_model.setStringList([])
        self._go(INSTALLING)
        self.progressChanged.emit()
        self.thread = InstallThread(plan, self.run_fn, self)
        self.thread.progress.connect(self.on_progress)
        self.thread.log_line.connect(self.add_log)
        self.thread.failed.connect(self._failed)
        self.thread.succeeded.connect(self._succeeded)
        self.thread.start()
        self._eta_timer.start()
        return True

    @Slot(float, str)
    def on_progress(self, frac, title):
        self._progress = max(0.0, min(1.0, float(frac)))
        if title and title != "Done":
            self._stage = title
        self._update_eta()

    def _update_eta(self):
        if not self.installing or self._t0 is None:
            return
        elapsed = self.clock() - self._t0
        f = self._progress
        if f >= 0.999:
            self._eta = "Almost done"
        elif f < 0.03 or elapsed < 10:
            self._eta = "Estimating time left"
        else:
            left = elapsed * (1 - f) / f
            mins = int(left // 60 + (1 if left % 60 >= 20 else 0))
            if mins < 1:
                self._eta = "Less than a minute left"
            else:
                self._eta = f"About {mins} minute{'s' if mins != 1 else ''} left"
        self.progressChanged.emit()

    @Slot(str)
    def add_log(self, line):
        self.log_lines.append(line)
        m = self._log_model
        n = m.rowCount()
        if n >= LOG_LIMIT:
            m.removeRows(0, n - LOG_LIMIT + 1)
            n = m.rowCount()
        m.insertRows(n, 1)
        m.setData(m.index(n), line)

    def _finish_thread(self):
        self.installing = False
        self._eta_timer.stop()

    def _failed(self, title, message, _step):
        self._finish_thread()
        self._fail_title = title
        self._fail_message = message
        self._go(FAILED)

    def _succeeded(self):
        self._finish_thread()
        self._progress = 1.0
        self.progressChanged.emit()
        self._go(DONE)

    @Slot()
    def loadFullLog(self):
        """The whole log file (the live view only has what was streamed)."""
        path = self.plan_used.log_path if self.plan_used else P.LOG_PATH
        try:
            with open(path, errors="replace") as f:
                lines = f.read().splitlines()
        except OSError:
            return
        if lines:
            self._log_model.setStringList(lines[-LOG_LIMIT:])

    # ---------------------------------------------------------------- leave
    @Slot()
    def restart(self):
        try:
            self.reboot_fn()
        except Exception as e:  # noqa: BLE001
            self.toast.emit(f"Could not restart: {e}")

    @Slot()
    def quit(self):
        if self.installing:
            self.toast.emit("Portals is being installed. Please wait until it is done.")
            return
        if self.quit_fn:
            self.quit_fn()
        else:
            QGuiApplication.quit()

    @Slot(result=bool)
    def canClose(self):
        if self.installing:
            self.toast.emit("Portals is being installed. Please wait until it is done.")
            return False
        return True


# -------------------------------------------------------------------- window ---

def load(installer, engine=None, qml=None):
    """Load Main.qml with `installer` as its backend; returns (engine, window)."""
    engine = engine or QQmlApplicationEngine()
    engine.addImageProvider("fx", EffectsProvider())
    engine.rootContext().setContextProperty("installer", installer)
    app = QGuiApplication.instance()
    if app is not None and not getattr(installer, "_watcher", None):
        installer._watcher = FocusWatcher(installer)
        app.installEventFilter(installer._watcher)
    path = os.path.join(qml or qml_dir(), "Main.qml")
    engine.load(QUrl.fromLocalFile(path))
    roots = engine.rootObjects()
    if not roots:
        raise RuntimeError(f"could not load {path}")
    return engine, roots[0]


def prepare_env(environ=os.environ):
    """Qt settings that must be set before QGuiApplication exists."""
    if environ.get("WAYLAND_DISPLAY") and not environ.get("QT_QPA_PLATFORM"):
        environ["QT_QPA_PLATFORM"] = "wayland"
    if "QT_QUICK_BACKEND" not in environ:
        import glob
        if not glob.glob("/dev/dri/renderD*") and environ.get("QT_QPA_PLATFORM") != "offscreen":
            environ["QT_QUICK_BACKEND"] = "software"


def run(argv=None):
    prepare_env()
    app = QGuiApplication.instance() or QGuiApplication(["portals-os-install", *(argv or [])])
    app.setApplicationName("Install Portals")
    app.setApplicationDisplayName("Install Portals")
    app.setDesktopFileName("portals-os-install")
    icon = "/usr/share/portals/theme/start.svg"
    if os.path.isfile(icon):
        app.setWindowIcon(QIcon(icon))
    installer = Installer()
    engine, _win = load(installer)
    app._portals_keep = (engine, installer)
    return app.exec()


if __name__ == "__main__":
    sys.exit(run(sys.argv[1:]))
