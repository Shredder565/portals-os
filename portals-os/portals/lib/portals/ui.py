"""Small Qt helpers shared by Portals Apps and Portals Settings.

The windows use the system Qt style (Breeze with the Portals colour scheme);
only a few touches are added here: accent-coloured primary buttons, rounded
cards and muted secondary text, all derived from the current palette.
"""
import datetime
import sys

from PySide6.QtCore import QEvent, QObject, QRunnable, Qt, QThreadPool, Signal
from PySide6.QtGui import QFont, QIcon, QPalette
from PySide6.QtWidgets import QApplication, QFrame, QLabel, QMenu, QPushButton


def themed_icon(name, fallback):
    icon = QIcon.fromTheme(name)
    if icon.isNull():
        icon = QIcon.fromTheme(fallback)
    return icon


def make_app(argv, app_name, desktop_name, icon_name, icon_fallback):
    app = QApplication.instance()
    if app is None:
        app = QApplication(list(argv if argv is not None else sys.argv))
    app.setApplicationName(app_name)
    app.setApplicationDisplayName(app_name)
    app.setDesktopFileName(desktop_name)
    app.setWindowIcon(themed_icon(icon_name, icon_fallback))
    return app


# ----------------------------------------------------------------- widgets ---

def app_palette():
    """The palette of the colour scheme (not altered by our own stylesheets)."""
    return QApplication.palette()


def muted_color(_widget=None):
    pal = app_palette()
    c = pal.color(QPalette.ColorRole.PlaceholderText)
    if not c.isValid() or c == pal.color(QPalette.ColorRole.WindowText):
        c = pal.color(QPalette.ColorGroup.Disabled, QPalette.ColorRole.WindowText)
    return c


def css_color(c):
    return f"rgba({c.red()},{c.green()},{c.blue()},{c.alpha()})"


class _PaletteStyled:
    """Mixin: rebuild a tiny stylesheet from the palette whenever it changes
    (so the light/dark switch is followed without restarting the window)."""

    def _sheet(self):
        raise NotImplementedError

    _restyling = False

    def _restyle(self):
        if self._restyling:
            return
        self._restyling = True
        try:
            sheet = self._sheet()
            if sheet != self.styleSheet():
                self.setStyleSheet(sheet)
        finally:
            self._restyling = False

    def changeEvent(self, ev):
        super().changeEvent(ev)
        if ev.type() in (QEvent.Type.PaletteChange, QEvent.Type.ApplicationPaletteChange):
            self._restyle()


class MutedLabel(_PaletteStyled, QLabel):
    def _sheet(self):
        return f"color: {css_color(muted_color(self))};"


def muted_label(text="", parent=None):
    lbl = MutedLabel(text, parent)
    lbl._restyle()
    lbl.setWordWrap(True)
    return lbl


def heading(text, scale=1.6, bold=True, parent=None):
    lbl = QLabel(text, parent)
    f = QFont(lbl.font())
    if f.pointSizeF() > 0:
        f.setPointSizeF(f.pointSizeF() * scale)
    else:
        f.setPixelSize(int(f.pixelSize() * scale))
    f.setBold(bold)
    lbl.setFont(f)
    return lbl


class PrimaryButton(_PaletteStyled, QPushButton):
    """Accent-coloured push button (uses the palette Highlight colour)."""

    def _sheet(self):
        pal = app_palette()
        hi = pal.color(QPalette.ColorGroup.Active, QPalette.ColorRole.Highlight)
        fg = pal.color(QPalette.ColorGroup.Active, QPalette.ColorRole.HighlightedText)
        return ("QPushButton { background-color: %s; color: %s; border: 1px solid %s;"
                " border-radius: 5px; padding: 6px 14px; }"
                "QPushButton:hover { background-color: %s; }"
                "QPushButton:pressed { background-color: %s; }"
                "QPushButton:disabled { background-color: %s; color: %s; border-color: %s; }"
                % (hi.name(), fg.name(), hi.darker(115).name(), hi.lighter(110).name(),
                   hi.darker(115).name(), pal.color(QPalette.ColorRole.Button).name(),
                   css_color(muted_color(self)), pal.color(QPalette.ColorRole.Mid).name()))


def primary_button(text, parent=None):
    btn = PrimaryButton(text, parent)
    btn._restyle()
    btn.setCursor(Qt.CursorShape.PointingHandCursor)
    return btn


class Card(_PaletteStyled, QFrame):
    """A rounded, slightly raised panel used for list rows and settings groups."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setObjectName("portalsCard")
        self._restyle()

    def _sheet(self):
        pal = app_palette()
        border = pal.color(QPalette.ColorRole.Mid)
        border.setAlpha(90)
        return ("QFrame#portalsCard { background-color: %s; border: 1px solid %s;"
                " border-radius: 8px; }"
                % (pal.color(QPalette.ColorRole.Base).name(), css_color(border)))


# ------------------------------------------------------------------ worker ---

class _Signals(QObject):
    done = Signal(object)
    failed = Signal(str)


class Task(QRunnable):
    """Run fn(*args) on the global thread pool; emit done(result) or failed(msg)."""

    def __init__(self, fn, *args):
        super().__init__()
        self.fn, self.args = fn, args
        self.signals = _Signals()
        self.setAutoDelete(True)

    def run(self):
        try:
            res = self.fn(*self.args)
        except Exception as e:  # noqa: BLE001 - shown to the user
            self.signals.failed.emit(str(e) or e.__class__.__name__)
        else:
            self.signals.done.emit(res)


_alive = set()


def run_async(fn, *args, on_done=None, on_error=None):
    """Start fn(*args) in a worker thread; callbacks run in the GUI thread."""
    task = Task(fn, *args)
    sig = task.signals
    _alive.add(sig)

    def _finish(cb, value):
        _alive.discard(sig)
        if cb:
            cb(value)

    sig.done.connect(lambda r: _finish(on_done, r), Qt.ConnectionType.QueuedConnection)
    sig.failed.connect(lambda m: _finish(on_error, m), Qt.ConnectionType.QueuedConnection)
    QThreadPool.globalInstance().start(task)
    return task


# ---------------------------------------------------------------- formats ---

def human_size(n):
    if n is None:
        return ""
    size = float(n)
    for unit in ("bytes", "KB", "MB", "GB", "TB"):
        if size < 1024 or unit == "TB":
            if unit == "bytes":
                return f"{int(size)} bytes"
            return f"{size:.1f} {unit}" if size < 100 else f"{size:.0f} {unit}"
        size /= 1024
    return ""


def parse_iso(text):
    if not text:
        return None
    try:
        return datetime.datetime.fromisoformat(text.replace("Z", "+00:00"))
    except ValueError:
        return None


def human_date(text):
    dt = parse_iso(text)
    if dt is None:
        return text or ""
    if dt.tzinfo is not None:
        dt = dt.astimezone()
    return f"{dt.day} {dt.strftime('%b %Y')}"


def human_datetime(text):
    dt = parse_iso(text)
    if dt is None:
        return text or ""
    if dt.tzinfo is not None:
        dt = dt.astimezone()
    return f"{dt.day} {dt.strftime('%b %Y, %H:%M')}"


def submenu(parent, *args):
    """parent.addMenu(title) / addMenu(icon, title), but the new menu belongs
    to ``parent``.  Debian's PySide6 (6.8.2) leaves a menu made by addMenu(text)
    owned by Python, so it is deleted (and vanishes, or crashes) as soon as the
    caller's variable goes away."""
    if len(args) == 2:
        m = QMenu(args[1], parent)
        m.setIcon(args[0])
    else:
        m = QMenu(args[0], parent)
    parent.addMenu(m)
    return m
