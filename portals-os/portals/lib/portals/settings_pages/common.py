"""Building blocks for Settings pages, in the Windows 11 Settings style:
a heading (with a breadcrumb on sub-pages), groups of rounded rows with a
title, a description and a control on the right, toggle switches, link rows
with a chevron, and a notice bar for messages."""
from PySide6.QtCore import QRectF, QSize, Qt, QTimer, Signal
from PySide6.QtGui import QColor, QPainter, QPalette
from PySide6.QtWidgets import (QAbstractButton, QDialog, QDialogButtonBox, QFormLayout,
                               QHBoxLayout, QLabel, QLineEdit, QSizePolicy, QVBoxLayout,
                               QWidget)

from .. import ui

try:
    from shiboken6 import isValid as _is_valid
except ImportError:  # pragma: no cover
    def _is_valid(_obj):
        return True


class Page(QWidget):
    """Heading + vertical stack of cards, with comfortable margins."""

    def __init__(self, title, subtitle=""):
        super().__init__()
        self.title = title
        self.lay = QVBoxLayout(self)
        self.lay.setContentsMargins(32, 24, 32, 24)
        self.lay.setSpacing(12)
        self.title_label = ui.heading(title, parent=self)
        self.title_label.setTextFormat(Qt.TextFormat.RichText)
        self.title_label.linkActivated.connect(self._crumb_clicked)
        self.lay.addWidget(self.title_label)
        if subtitle:
            sub = ui.muted_label(subtitle, self)
            self.lay.addWidget(sub)
        self.lay.addSpacing(6)
        self.crumb = None
        self.navigate = lambda _key: None      # set by the window: open another page

    # ----- breadcrumb ("System  ›  Display"), set by the window
    def set_crumb(self, parent_key, parent_label, on_click):
        self.crumb = (parent_key, on_click)
        muted = ui.css_color(ui.muted_color())
        self.title_label.setText(
            f'<a href="{parent_key}" style="color:{muted}; text-decoration:none">'
            f'{_esc(parent_label)}</a>&nbsp;&nbsp;›&nbsp;&nbsp;{_esc(self.title)}')

    def _crumb_clicked(self, key):
        if self.crumb:
            self.crumb[1](key)

    # ----- cards (old style) and grouped rows (new style)
    def card(self):
        c = ui.Card(self)
        v = QVBoxLayout(c)
        v.setContentsMargins(18, 14, 18, 14)
        v.setSpacing(10)
        self.lay.addWidget(c)
        return c, v

    def section(self, text):
        lbl = ui.heading(text, 1.05, parent=self)
        lbl.setContentsMargins(2, 8, 0, 0)
        self.lay.addWidget(lbl)
        return lbl

    def group(self, layout=None):
        """A column of rows spaced like Windows 11 (rows almost touching)."""
        box = QWidget(self)
        v = QVBoxLayout(box)
        v.setContentsMargins(0, 0, 0, 0)
        v.setSpacing(3)
        (layout or self.lay).addWidget(box)
        return v

    def row(self, group, title, desc="", *controls, icon=None):
        r = SettingRow(title, desc, icon=icon)
        for c in controls:
            r.add(c)
        group.addWidget(r)
        return r

    def link(self, group, title, desc, on_click, icon=None):
        r = LinkRow(title, desc, icon=icon)
        r.clicked.connect(on_click)
        group.addWidget(r)
        return r

    def finish(self):
        self.lay.addStretch(1)

    # ----- messages
    def notice_bar(self):
        self.notice = Notice(self)
        self.lay.addWidget(self.notice)
        return self.notice

    def say(self, text, error=False):
        """Show a message (about something the user did)."""
        if getattr(self, "notice", None) is not None:
            self.notice.show_text(text, error)
            self.notice.from_state = False

    def status(self, text, error=False):
        """Show (or, with "", clear) a message about the page's current state,
        e.g. a missing backend. Clearing leaves the user's own messages alone."""
        n = getattr(self, "notice", None)
        if n is None or (not text and not n.from_state):
            return
        n.show_text(text, error)
        n.from_state = bool(text)

    # ----- background work
    def alive(self):
        return _is_valid(self)

    def background(self, fn, *args, done=None, failed=None):
        """ui.run_async, but callbacks are dropped once the page is gone and
        errors go to the notice bar by default."""
        def _done(v):
            if self.alive() and done:
                done(v)

        def _failed(m):
            if not self.alive():
                return
            if failed:
                failed(m)
            else:
                self.say(m, error=True)
        return ui.run_async(fn, *args, on_done=_done, on_error=_failed)

    def act(self, fn, *args, ok=None, busy=None, **kwargs):
        """Run a change in the background (fn(*args, **kwargs)), then refresh
        the page; errors go to the notice bar."""
        if busy:
            self.say(busy)

        def done(_v):
            self.say(ok or "")
            self.refresh()

        def failed(m):
            self.say(m, error=True)
            self.refresh()
        if kwargs:
            return self.background(lambda: fn(*args, **kwargs), done=done, failed=failed)
        return self.background(fn, *args, done=done, failed=failed)

    def refresh(self):
        pass


def _esc(text):
    return (text or "").replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


def clear_layout(layout):
    while layout.count():
        item = layout.takeAt(0)
        w = item.widget()
        if w is not None:
            w.hide()
            w.deleteLater()
        elif item.layout() is not None:
            clear_layout(item.layout())


def icon_label(name, fallback, size=24, parent=None):
    lbl = QLabel(parent)
    qi = ui.themed_icon(name, fallback)
    if not qi.isNull():
        lbl.setPixmap(qi.pixmap(QSize(size, size)))
    lbl.setFixedSize(size + 4, size + 4)
    lbl.setAlignment(Qt.AlignmentFlag.AlignCenter)
    return lbl


class SettingRow(ui.Card):
    """[icon]  Title / description  ..................  [controls]"""

    def __init__(self, title, desc="", icon=None, parent=None):
        super().__init__(parent)
        self.setMinimumHeight(62)
        h = QHBoxLayout(self)
        h.setContentsMargins(16, 10, 16, 10)
        h.setSpacing(14)
        if icon:
            name, fb = icon if isinstance(icon, tuple) else (icon, icon)
            self.icon = icon_label(name, fb, 22, self)
            # No such icon in the theme: no gap either.
            self.icon.setVisible(not self.icon.pixmap().isNull())
            h.addWidget(self.icon)
        text = QVBoxLayout()
        text.setSpacing(1)
        self.title_label = QLabel(title, self)
        self.title_label.setWordWrap(True)
        text.addWidget(self.title_label)
        self.desc = ui.muted_label(desc, self)
        self.desc.setVisible(bool(desc))
        text.addWidget(self.desc)
        h.addLayout(text, 1)
        self.controls = QHBoxLayout()
        self.controls.setSpacing(8)
        h.addLayout(self.controls)

    def add(self, w):
        if w.parent() is None:
            w.setParent(self)
        self.controls.addWidget(w, 0, Qt.AlignmentFlag.AlignVCenter)
        return w

    def set_desc(self, text):
        self.desc.setText(text)
        self.desc.setVisible(bool(text))


class LinkRow(SettingRow):
    """A row that opens a sub-page (chevron on the right)."""
    clicked = Signal()

    def __init__(self, title, desc="", icon=None, parent=None):
        super().__init__(title, desc, icon, parent)
        chev = QLabel("›", self)
        f = chev.font()
        f.setPointSizeF(max(f.pointSizeF(), 9) * 1.5)
        chev.setFont(f)
        self.add(chev)
        self.setCursor(Qt.CursorShape.PointingHandCursor)
        self.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
        self.setAccessibleName(title)

    def mouseReleaseEvent(self, ev):
        super().mouseReleaseEvent(ev)
        if ev.button() == Qt.MouseButton.LeftButton and self.rect().contains(
                ev.position().toPoint()):
            self.clicked.emit()

    def keyPressEvent(self, ev):
        if ev.key() in (Qt.Key.Key_Return, Qt.Key.Key_Enter, Qt.Key.Key_Space):
            self.clicked.emit()
        else:
            super().keyPressEvent(ev)


class ToggleSwitch(QAbstractButton):
    """Windows 11 toggle: 'On ( •)' / 'Off (• )'. Use clicked(bool) for user
    changes; setChecked() from code does not emit clicked."""

    def __init__(self, parent=None, name=""):
        super().__init__(parent)
        self.setCheckable(True)
        self.setCursor(Qt.CursorShape.PointingHandCursor)
        self.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
        self.setSizePolicy(QSizePolicy.Policy.Fixed, QSizePolicy.Policy.Fixed)
        if name:
            self.setAccessibleName(name)
        self.toggled.connect(lambda _on: self.update())

    def sizeHint(self):
        fm = self.fontMetrics()
        return QSize(fm.horizontalAdvance("Off") + 12 + 40, max(24, fm.height() + 6))

    def text_now(self):
        return "On" if self.isChecked() else "Off"

    def paintEvent(self, _ev):
        p = QPainter(self)
        p.setRenderHint(QPainter.RenderHint.Antialiasing)
        pal = ui.app_palette()
        enabled = self.isEnabled()
        fg = pal.color(QPalette.ColorGroup.Active if enabled else QPalette.ColorGroup.Disabled,
                       QPalette.ColorRole.WindowText)
        accent = pal.color(QPalette.ColorGroup.Active, QPalette.ColorRole.Highlight)
        w, h = 40, 20
        x = self.width() - w - 1
        y = (self.height() - h) / 2
        track = QRectF(x, y, w, h)
        p.setPen(fg)
        p.drawText(QRectF(0, 0, x - 10, self.height()),
                   int(Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter),
                   self.text_now())
        if self.isChecked():
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(accent if enabled else QColor(fg.red(), fg.green(), fg.blue(), 90))
            p.drawRoundedRect(track, h / 2, h / 2)
            knob = pal.color(QPalette.ColorRole.HighlightedText) if enabled else \
                pal.color(QPalette.ColorRole.Base)
            p.setBrush(knob)
            p.drawEllipse(QRectF(x + w - h + 4, y + 4, h - 8, h - 8))
        else:
            p.setPen(fg)
            p.setBrush(Qt.BrushStyle.NoBrush)
            p.drawRoundedRect(track.adjusted(0.5, 0.5, -0.5, -0.5), h / 2, h / 2)
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(fg)
            p.drawEllipse(QRectF(x + 5, y + 5, h - 10, h - 10))
        if self.hasFocus():
            p.setPen(fg)
            p.setBrush(Qt.BrushStyle.NoBrush)
            p.drawRoundedRect(track.adjusted(-2.5, -2.5, 2.5, 2.5), h / 2 + 2, h / 2 + 2)


class Notice(ui.Card):
    """A one-line message bar (info or error) at the top of a page."""

    def __init__(self, parent=None):
        super().__init__(parent)
        h = QHBoxLayout(self)
        h.setContentsMargins(14, 8, 14, 8)
        self.icon = QLabel(self)
        h.addWidget(self.icon)
        self.label = QLabel(self)
        self.label.setWordWrap(True)
        self.label.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
        h.addWidget(self.label, 1)
        self.error = False
        self.from_state = False
        self.hide()

    def show_text(self, text, error=False):
        self.error = bool(error and text)
        self.label.setText(text or "")
        self.label.setStyleSheet("color: #c42b1c;" if self.error else "")
        qi =ui.themed_icon("dialog-error" if error else "dialog-information",
                            "emblem-important" if error else "help-about")
        if not qi.isNull():
            self.icon.setPixmap(qi.pixmap(QSize(16, 16)))
        self.icon.setVisible(not qi.isNull())
        self.setVisible(bool(text))

    def text(self):
        return "" if self.isHidden() else self.label.text()


class Debounce:
    """Call fn(value) once the value has stopped changing for ms."""

    def __init__(self, parent, fn, ms=300):
        self.fn, self.value = fn, None
        self.timer = QTimer(parent)
        self.timer.setSingleShot(True)
        self.timer.setInterval(ms)
        self.timer.timeout.connect(self.fire)

    def __call__(self, value):
        self.value = value
        self.timer.start()

    def fire(self):
        self.timer.stop()
        self.fn(self.value)


class PasswordDialog(QDialog):
    """Asks for one or more secrets (never logged). fields: [(label, key)]."""

    def __init__(self, parent, title, text, fields, confirm=None, ok_text="OK"):
        super().__init__(parent)
        self.setWindowTitle(title)
        self.setModal(True)
        v = QVBoxLayout(self)
        v.setSpacing(12)
        if text:
            lbl = QLabel(text, self)
            lbl.setWordWrap(True)
            v.addWidget(lbl)
        form = QFormLayout()
        self.edits = {}
        for label, key in fields:
            e = QLineEdit(self)
            e.setEchoMode(QLineEdit.EchoMode.Password)
            e.setMinimumWidth(260)
            e.textChanged.connect(self._check)
            form.addRow(label, e)
            self.edits[key] = e
        v.addLayout(form)
        self.confirm = confirm      # (key, key_again): must match
        self.error = ui.muted_label("", self)
        v.addWidget(self.error)
        self.buttons = QDialogButtonBox(QDialogButtonBox.StandardButton.Ok |
                                        QDialogButtonBox.StandardButton.Cancel, self)
        self.buttons.button(QDialogButtonBox.StandardButton.Ok).setText(ok_text)
        self.buttons.accepted.connect(self.accept)
        self.buttons.rejected.connect(self.reject)
        v.addWidget(self.buttons)
        self._check()

    def values(self):
        return {k: e.text() for k, e in self.edits.items()}

    def _check(self, *_):
        vals = self.values()
        ok = all(vals.values()) if len(vals) > 1 else True
        msg = ""
        if self.confirm and vals[self.confirm[0]] and vals[self.confirm[1]] and \
                vals[self.confirm[0]] != vals[self.confirm[1]]:
            ok, msg = False, "The passwords don't match."
        self.error.setText(msg)
        self.buttons.button(QDialogButtonBox.StandardButton.Ok).setEnabled(ok)

    def ask(self):
        """The values, or None when cancelled."""
        return self.values() if self.exec() == QDialog.DialogCode.Accepted else None
