"""The sign-in screen (runs as the portals-login system user, inside the
greeter compositor). It only shows things and forwards what is typed: the
password goes straight to the root daemon over the Unix socket, which does
all checking and starts the session.

    portals-login greeter        (normally started by the compositor)

The QML (share/login/greeter/Main.qml) is our SDDM theme's design; this
module provides the same context objects SDDM gives a theme (sddm,
userModel, sessionModel, keyboard, config). If the QML cannot be loaded at
all, a plain widget form is shown instead so signing in still works.
Exit status 0 = a user signed in (the daemon then starts the session).
"""
import base64
import glob
import os
import sys
import tempfile
import warnings

warnings.filterwarnings("ignore", category=DeprecationWarning)

from . import config as config_mod  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_THEME = os.path.normpath(os.path.join(HERE, "..", "..", "..", "share", "login", "greeter"))
SUCCESS_EXIT_DELAY_MS = 800


def prepare_env(environ=os.environ):
    """Qt settings that must be set before QGuiApplication exists."""
    if environ.get("WAYLAND_DISPLAY") and not environ.get("QT_QPA_PLATFORM"):
        environ["QT_QPA_PLATFORM"] = "wayland"
    environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")
    environ.setdefault("QT_WAYLAND_DISABLE_WINDOWDECORATION", "1")
    cfg_mode = str(config_mod.load_config().get("greeter_software_render", "auto")).lower()
    if "QT_QUICK_BACKEND" not in environ:
        if cfg_mode in ("yes", "true", "1") or (cfg_mode == "auto" and not glob.glob("/dev/dri/renderD*")
                                                and environ.get("QT_QPA_PLATFORM") != "offscreen"):
            environ["QT_QUICK_BACKEND"] = "software"


def read_keyboard_layouts(path="/etc/default/keyboard"):
    """[(short, long)] from Debian's keyboard settings."""
    layouts, variants = ["us"], []
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                k, _, v = line.strip().partition("=")
                v = v.strip().strip('"')
                if k == "XKBLAYOUT" and v:
                    layouts = [x for x in v.split(",") if x]
                elif k == "XKBVARIANT":
                    variants = v.split(",")
    except OSError:
        pass
    out = []
    for i, lay in enumerate(layouts):
        var = variants[i] if i < len(variants) else ""
        out.append((lay, f"{lay} ({var})" if var else lay))
    return out


def caps_lock_on():
    for p in glob.glob("/sys/class/leds/*::capslock/brightness"):
        try:
            with open(p) as f:
                if f.read().strip() not in ("", "0"):
                    return True
        except OSError:
            continue
    return False


def build(app, transport, theme_dir=None, cfg=None, size=None):
    """Create the Qt objects; returns a Greeter (QML) or FallbackGreeter."""
    from PySide6.QtCore import (QAbstractListModel, QByteArray, QModelIndex, QObject, Qt,
                                QTimer, QUrl, Property, Signal, Slot)
    from PySide6.QtQuick import QQuickView

    cfg = cfg or config_mod.load_config()

    class ListModel(QAbstractListModel):
        countChanged = Signal()
        lastIndexChanged = Signal()

        def __init__(self, roles, parent):
            super().__init__(parent)
            self._roles = {Qt.UserRole + 1 + i: r for i, r in enumerate(roles)}
            self._rows = []
            self._last = 0

        def rowCount(self, parent=QModelIndex()):
            return 0 if parent.isValid() else len(self._rows)

        def data(self, index, role=Qt.DisplayRole):
            if not index.isValid() or not 0 <= index.row() < len(self._rows):
                return None
            if role == Qt.DisplayRole:
                role = Qt.UserRole + 1
            name = self._roles.get(role)
            return self._rows[index.row()].get(name) if name else None

        def roleNames(self):
            return {k: QByteArray(v.encode()) for k, v in self._roles.items()}

        def set_rows(self, rows, last):
            changed = last != self._last
            self.beginResetModel()
            self._rows = rows
            self._last = last
            self.endResetModel()
            self.countChanged.emit()
            if changed:
                self.lastIndexChanged.emit()

        def row(self, i):
            return self._rows[i] if 0 <= i < len(self._rows) else None

        count = Property(int, lambda self: len(self._rows), notify=countChanged)
        lastIndex = Property(int, lambda self: self._last, notify=lastIndexChanged)

    class Layout(QObject):
        def __init__(self, short, long, parent):
            super().__init__(parent)
            self._s, self._l = short, long

        shortName = Property(str, lambda self: self._s, constant=True)
        longName = Property(str, lambda self: self._l, constant=True)

    class Keyboard(QObject):
        capsLockChanged = Signal()
        currentLayoutChanged = Signal()

        def __init__(self, parent):
            super().__init__(parent)
            self._layouts = [Layout(a, b, self) for a, b in read_keyboard_layouts()]
            self._current = 0
            self._caps = caps_lock_on()
            self._timer = QTimer(self)
            self._timer.setInterval(400)
            self._timer.timeout.connect(self._poll)
            self._timer.start()

        def _poll(self):
            v = caps_lock_on()
            if v != self._caps:
                self._caps = v
                self.capsLockChanged.emit()

        def _set_cur(self, v):
            if v == self._current or not 0 <= v < len(self._layouts):
                return
            self._current = v
            self.currentLayoutChanged.emit()
            try:  # best effort: ask KWin (greeter compositor) to switch too
                from PySide6.QtDBus import QDBusConnection, QDBusInterface
                iface = QDBusInterface("org.kde.keyboard", "/Layouts", "org.kde.KeyboardLayouts",
                                       QDBusConnection.sessionBus(), self)
                if iface.isValid():
                    iface.call("setLayout", v)
            except Exception:  # noqa: BLE001
                pass

        capsLock = Property(bool, lambda self: self._caps, notify=capsLockChanged)
        numLock = Property(bool, lambda self: False, constant=True)
        layouts = Property("QVariantList", lambda self: self._layouts, constant=True)
        currentLayout = Property(int, lambda self: self._current, _set_cur, notify=currentLayoutChanged)

    class Backend(QObject):
        """The ``sddm`` object of the QML: talks to the daemon."""
        loginFailed = Signal(str)
        loginSucceeded = Signal()
        promptRequested = Signal(str, bool)
        infoMessage = Signal(str, bool)
        capsChanged = Signal()
        connectedChanged = Signal()

        def __init__(self, transport, parent):
            super().__init__(parent)
            self.t = transport
            self.users = ListModel(["name", "realName", "icon", "needsPassword"], self)
            self.sessions = ListModel(["name", "file", "comment"], self)
            self._can = {}
            self._host = ""
            self._connected = False
            self._icon_dir = tempfile.mkdtemp(prefix="portals-greeter-",
                                              dir=os.environ.get("XDG_RUNTIME_DIR") or None)
            self.session_ids = []
            self.succeeded = False
            self.events = []  # for tests: what happened, in order (never passwords)
            transport.on_message = self.on_message
            transport.on_connected = self.on_connected

        # -- from the daemon
        def on_connected(self, ok):
            if ok != self._connected:
                self._connected = ok
                self.connectedChanged.emit()
            if ok:
                self.t.send({"type": "hello"})

        def on_message(self, msg):
            t = msg.get("type")
            self.events.append(t)
            if t == "hello":
                self.apply_hello(msg)
            elif t == "failed":
                self.loginFailed.emit(str(msg.get("text", "")))
            elif t == "success":
                self.succeeded = True
                self.loginSucceeded.emit()
                QTimer.singleShot(SUCCESS_EXIT_DELAY_MS, lambda: app.exit(0))
            elif t == "prompt":
                self.promptRequested.emit(str(msg.get("text", "")), bool(msg.get("echo")))
            elif t == "message":
                self.infoMessage.emit(str(msg.get("text", "")), msg.get("kind") == "error")
            elif t == "power" and not msg.get("ok"):
                self.infoMessage.emit("That isn't possible right now.", True)

        def apply_hello(self, msg):
            rows = []
            for i, u in enumerate(msg.get("users") or []):
                icon = ""
                if u.get("icon"):
                    try:
                        path = os.path.join(self._icon_dir, f"face-{i}")
                        with open(path, "wb") as f:
                            f.write(base64.b64decode(u["icon"]))
                        icon = QUrl.fromLocalFile(path).toString()
                    except (OSError, ValueError):
                        icon = ""
                rows.append({"name": u.get("name", ""), "realName": u.get("real_name", ""),
                             "icon": icon, "needsPassword": True})
            names = [r["name"] for r in rows]
            last = names.index(msg["last_user"]) if msg.get("last_user") in names else 0
            self.users.set_rows(rows, last)
            sess = msg.get("sessions") or []
            self.session_ids = [s.get("id", "") for s in sess]
            srows = [{"name": s.get("name", ""), "file": s.get("id", "") + ".desktop", "comment": ""}
                     for s in sess]
            want = msg.get("session") or ""
            self.sessions.set_rows(srows, self.session_ids.index(want) if want in self.session_ids else 0)
            self._can = dict(msg.get("can") or {})
            self._host = str(msg.get("hostname", ""))
            self.capsChanged.emit()
            if msg.get("notice"):
                self.infoMessage.emit(str(msg["notice"]), True)

        # -- from the QML
        @Slot(str, str, int)
        def login(self, user, password, session_index):
            sid = self.session_ids[session_index] if 0 <= session_index < len(self.session_ids) else ""
            if not self.t.send({"type": "login", "user": user, "password": password, "session": sid}):
                self.loginFailed.emit("The sign-in service is not available. Try again in a moment.")

        @Slot(str)
        def respond(self, text):
            if not self.t.send({"type": "response", "text": text}):
                self.loginFailed.emit("The sign-in service is not available. Try again in a moment.")

        @Slot()
        def cancel(self):
            self.t.send({"type": "cancel"})

        @Slot(str)
        def power(self, action):
            self.t.send({"type": "power", "action": action})

        @Slot()
        def reboot(self):
            self.power("reboot")

        @Slot()
        def powerOff(self):
            self.power("poweroff")

        @Slot()
        def suspend(self):
            self.power("suspend")

        canReboot = Property(bool, lambda self: bool(self._can.get("reboot")), notify=capsChanged)
        canPowerOff = Property(bool, lambda self: bool(self._can.get("poweroff")), notify=capsChanged)
        canSuspend = Property(bool, lambda self: bool(self._can.get("suspend")), notify=capsChanged)
        canHibernate = Property(bool, lambda self: False, constant=True)
        canHybridSleep = Property(bool, lambda self: False, constant=True)
        hostName = Property(str, lambda self: self._host, notify=capsChanged)
        connected = Property(bool, lambda self: self._connected, notify=connectedChanged)

    holder = QObject(app)
    backend = Backend(transport, holder)
    keyboard = Keyboard(holder)

    theme = theme_dir or str(cfg.get("theme") or "")
    if not os.path.isfile(os.path.join(theme, "Main.qml")):
        theme = REPO_THEME
    tc = {}
    try:
        import configparser
        cp = configparser.ConfigParser(interpolation=None)
        cp.read(os.path.join(theme, "theme.conf"))
        if cp.has_section("General"):
            tc = dict(cp["General"])
    except Exception:  # noqa: BLE001
        tc = {}
    conf = {"background": tc.get("background", ""), "accent": tc.get("accent", "#E8731A"),
            "font": tc.get("font", ""), "clock24h": tc.get("clock24h", "true")}
    for key in ("background", "accent", "clock24h"):
        if cfg.get(key):
            conf[key] = str(cfg[key])
    if conf["background"] and not os.path.isabs(conf["background"]):
        conf["background"] = os.path.join(theme, conf["background"])

    view = QQuickView()
    view.setResizeMode(QQuickView.SizeRootObjectToView)
    view.setColor(Qt.black)
    ctx = view.rootContext()
    ctx.setContextProperty("sddm", backend)
    ctx.setContextProperty("userModel", backend.users)
    ctx.setContextProperty("sessionModel", backend.sessions)
    ctx.setContextProperty("keyboard", keyboard)
    ctx.setContextProperty("config", conf)
    view.setSource(QUrl.fromLocalFile(os.path.join(theme, "Main.qml")))
    if view.status() != QQuickView.Ready or view.rootObject() is None:
        errs = "; ".join(e.toString() for e in view.errors())
        print(f"portals-login greeter: QML failed ({errs}); using the simple form", file=sys.stderr)
        view.deleteLater()
        return FallbackGreeter(app, backend)
    if size:
        view.resize(*size)
    return Greeter(app, view, backend, keyboard)


class Greeter:
    def __init__(self, app, view, backend, keyboard):
        self.app, self.view, self.backend, self.keyboard = app, view, backend, keyboard
        self.root = view.rootObject()

    def show(self, full=True):
        (self.view.showFullScreen if full else self.view.show)()
        self.view.requestActivate()


class FallbackGreeter:
    """Plain widgets: user, password, sign in, shut down, restart."""

    def __init__(self, app, backend):
        from PySide6.QtWidgets import (QComboBox, QHBoxLayout, QLabel, QLineEdit, QPushButton,
                                       QVBoxLayout, QWidget)
        self.app, self.backend, self.view, self.root = app, backend, None, None
        self.win = QWidget(None)
        self.win.setStyleSheet("QWidget { background: #2B1D14; color: #F3E6D6; font-size: 15px; }"
                               "QLineEdit, QComboBox { background: #3A281B; border: 1px solid #6b5444;"
                               " border-radius: 5px; padding: 6px; }"
                               "QPushButton { background: #3A281B; border-radius: 5px; padding: 6px 14px; }"
                               "QPushButton#primary { background: #E8731A; color: white; }")
        outer = QVBoxLayout(self.win)
        outer.addStretch(1)
        box = QWidget(self.win)
        box.setFixedWidth(360)
        lay = QVBoxLayout(box)
        self.user = QComboBox(box)
        self.user.setEditable(True)
        self.password = QLineEdit(box)
        self.password.setEchoMode(QLineEdit.Password)
        self.password.setPlaceholderText("Password")
        self.status = QLabel("", box)
        self.status.setWordWrap(True)
        go = QPushButton("Sign in", box)
        go.setObjectName("primary")
        title = QLabel("Sign in to Portals", box)
        for w in (title, self.user, self.password, go, self.status):
            lay.addWidget(w)
        row = QHBoxLayout()
        from PySide6.QtCore import Qt
        outer.addWidget(box, 0, Qt.AlignmentFlag.AlignHCenter)
        outer.addStretch(1)
        for label, action in (("Shut down", "poweroff"), ("Restart", "reboot")):
            b = QPushButton(label, self.win)
            b.clicked.connect(lambda _=False, a=action: backend.power(a))
            row.addWidget(b)
        row.addStretch(1)
        outer.addLayout(row)
        self.prompting = False
        go.clicked.connect(self.submit)
        self.password.returnPressed.connect(self.submit)
        backend.users.modelReset.connect(self.fill_users)
        backend.loginFailed.connect(lambda m: self.show_status(m or "That password is incorrect."))
        backend.loginSucceeded.connect(lambda: self.show_status("Welcome"))
        backend.infoMessage.connect(lambda m, _e: self.show_status(m))
        backend.promptRequested.connect(self.on_prompt)
        self.fill_users()

    def fill_users(self):
        self.user.clear()
        for i in range(self.backend.users.rowCount()):
            self.user.addItem(self.backend.users.row(i)["name"])
        self.user.setCurrentIndex(self.backend.users.lastIndex)

    def show_status(self, text):
        self.status.setText(text)
        self.prompting = False
        self.password.setPlaceholderText("Password")

    def on_prompt(self, text, echo):
        from PySide6.QtWidgets import QLineEdit
        self.prompting = True
        self.password.clear()
        self.password.setPlaceholderText(text)
        self.password.setEchoMode(QLineEdit.Normal if echo else QLineEdit.Password)

    def submit(self):
        text = self.password.text()
        self.password.clear()
        if self.prompting:
            self.backend.respond(text)
        else:
            self.backend.login(self.user.currentText(), text, 0)
        self.status.setText("Signing in…")

    def show(self, full=True):
        (self.win.showFullScreen if full else self.win.show)()


class SocketTransport:
    """QLocalSocket to the daemon, reconnecting every second while down."""

    def __init__(self, path, parent):
        from PySide6.QtCore import QTimer
        from PySide6.QtNetwork import QLocalSocket
        self.path = path
        self.sock = QLocalSocket(parent)
        self.buf = bytearray()
        self.on_message = lambda msg: None
        self.on_connected = lambda ok: None
        self.sock.connected.connect(lambda: self.on_connected(True))
        self.sock.disconnected.connect(self._lost)
        self.sock.readyRead.connect(self._read)
        self.sock.errorOccurred.connect(lambda _e: self._lost())
        self.timer = QTimer(parent)
        self.timer.setInterval(1000)
        self.timer.timeout.connect(self._try)

    def start(self):
        self._try()
        self.timer.start()

    def _try(self):
        from PySide6.QtNetwork import QLocalSocket
        if self.sock.state() == QLocalSocket.LocalSocketState.UnconnectedState:
            self.sock.connectToServer(self.path)

    def _lost(self):
        self.buf.clear()
        self.on_connected(False)

    def _read(self):
        from . import protocol
        self.buf += bytes(self.sock.readAll().data())
        if len(self.buf) > protocol.MAX_LINE_TO_GREETER:
            self.buf.clear()
            self.sock.abort()
            return
        while b"\n" in self.buf:
            i = self.buf.index(b"\n")
            line = bytes(self.buf[:i])
            del self.buf[:i + 1]
            try:
                msg = protocol.decode(line)
            except protocol.ProtocolError:
                continue
            self.on_message(msg)

    def send(self, msg):
        from PySide6.QtNetwork import QLocalSocket
        from . import protocol
        if self.sock.state() != QLocalSocket.LocalSocketState.ConnectedState:
            return False
        data = protocol.encode(msg)
        ok = self.sock.write(data) == len(data)
        self.sock.flush()
        return ok


def main(argv=None):
    prepare_env()
    from PySide6.QtWidgets import QApplication
    from . import testmode
    app = QApplication(list(sys.argv if argv is None else argv))
    app.setApplicationName("Portals sign-in")
    app.setDesktopFileName("portals-login-greeter")
    cfg = config_mod.load_config()
    path = os.environ.get("PORTALS_LOGIN_SOCKET") or cfg.socket
    transport = SocketTransport(path, app)
    g = build(app, transport, cfg=cfg)
    driver = os.environ.get("PORTALS_LOGIN_TEST_DRIVER")
    if driver and testmode.active():
        import importlib.util
        spec = importlib.util.spec_from_file_location("portals_login_test_driver", driver)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        mod.install(g)
    g.show(full=os.environ.get("QT_QPA_PLATFORM") != "offscreen")
    transport.start()
    rc = app.exec()
    return 0 if g.backend.succeeded else (rc or 1)


if __name__ == "__main__":
    sys.exit(main())
