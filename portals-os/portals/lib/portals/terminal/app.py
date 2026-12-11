"""Terminal: the main window (tab strip like Windows Terminal, one
TerminalWidget per tab), the settings dialog and main()."""
import argparse
import os
import sys

from PySide6.QtCore import QPointF, QSize, Qt, QTimer
from PySide6.QtGui import QAction, QColor, QFont, QIcon, QKeySequence, QPainter, QPen, QPixmap
from PySide6.QtWidgets import (QCheckBox, QComboBox, QDialog, QDialogButtonBox,
                               QFontComboBox, QFormLayout, QHBoxLayout, QMainWindow, QMenu,
                               QMessageBox, QSpinBox, QStackedWidget, QTabBar, QToolButton,
                               QVBoxLayout, QWidget)

from .. import ui
from . import config, ptyproc
from .widget import TerminalWidget, pick_font_family

APP_NAME = "Terminal"
DESKTOP_ID = "portals-terminal"


# --------------------------------------------- dialogs (tests replace these) ---

def ask_yes_no(parent, title, text, yes="Close", no="Cancel"):
    box = QMessageBox(parent)
    box.setIcon(QMessageBox.Icon.Question)
    box.setWindowTitle(title)
    box.setText(text)
    yes_btn = box.addButton(yes, QMessageBox.ButtonRole.AcceptRole)
    no_btn = box.addButton(no, QMessageBox.ButtonRole.RejectRole)
    box.setDefaultButton(no_btn)
    box.exec()
    return box.clickedButton() is yes_btn


def _chevron_icon(color):
    pm = QPixmap(24, 24)
    pm.fill(Qt.GlobalColor.transparent)
    p = QPainter(pm)
    p.setRenderHint(QPainter.RenderHint.Antialiasing)
    pen = QPen(color, 2.4)
    pen.setCapStyle(Qt.PenCapStyle.RoundCap)
    pen.setJoinStyle(Qt.PenJoinStyle.RoundJoin)
    p.setPen(pen)
    p.drawPolyline([QPointF(5, 9), QPointF(12, 16), QPointF(19, 9)])
    p.end()
    return QIcon(pm)


def _strip_colors(scheme):
    bg = QColor(scheme["background"])
    fg = QColor(scheme["foreground"])
    dark = bg.lightness() < 128
    strip = bg.darker(135) if dark else bg.darker(106)
    hover = QColor(fg)
    hover.setAlpha(28)
    muted = QColor(fg)
    muted.setAlpha(165)
    return bg, fg, strip, hover, muted


# ------------------------------------------------------------- settings ---

class SchemePreview(QWidget):
    """A few lines of fake terminal output in the chosen colours."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.scheme = config.SCHEMES[config.DEFAULT_SCHEME]
        self.family = pick_font_family()
        self.size_pt = config.DEFAULT_FONT_SIZE
        self.setMinimumSize(360, 130)

    def set_values(self, scheme, family, size_pt):
        self.scheme, self.family, self.size_pt = scheme, family, size_pt
        self.update()

    def paintEvent(self, _ev):
        p = QPainter(self)
        p.setRenderHint(QPainter.RenderHint.Antialiasing)
        s = self.scheme
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(QColor(s["background"]))
        p.drawRoundedRect(self.rect().adjusted(0, 0, -1, -1), 6, 6)
        f = QFont(self.family)
        f.setPointSizeF(self.size_pt)
        p.setFont(f)
        fm = p.fontMetrics()
        a = [QColor(c) for c in s["ansi"]]
        fg = QColor(s["foreground"])
        lines = [
            [("user@portals", a[10]), (":", fg), ("~/projects", a[12]), ("$ ", fg), ("ls --color", fg)],
            [("docs  ", a[12]), ("build.sh  ", a[10]), ("photo.png  ", a[13]), ("notes.txt", fg)],
            [("error: ", a[9]), ("warning: ", a[11]), ("ok ", a[2]), ("info", a[6])],
            [("user@portals", a[10]), (":", fg), ("~/projects", a[12]), ("$ ", fg)],
        ]
        y = 10 + fm.ascent()
        for line in lines:
            x = 12.0
            for text, color in line:
                p.setPen(color)
                p.drawText(QPointF(x, y), text)
                x += fm.horizontalAdvance(text)
            y += fm.lineSpacing()
        # cursor block after the last prompt
        p.fillRect(int(x), int(y - fm.lineSpacing() - fm.ascent() + fm.ascent() * 0.0 + 2),
                   max(2, fm.horizontalAdvance("M")), fm.height(), QColor(s["cursor"]))
        p.end()


class SettingsDialog(QDialog):
    def __init__(self, conf, parent=None):
        super().__init__(parent)
        self.setWindowTitle("Terminal Settings")
        self.setModal(True)
        lay = QVBoxLayout(self)
        lay.setContentsMargins(18, 16, 18, 14)
        lay.setSpacing(12)
        lay.addWidget(ui.heading("Settings", 1.3))
        form = QFormLayout()
        form.setHorizontalSpacing(14)
        form.setVerticalSpacing(10)
        self.scheme = QComboBox()
        self.scheme.addItems(list(config.SCHEMES))
        self.scheme.setCurrentText(conf.get("scheme", config.DEFAULT_SCHEME))
        form.addRow("Colour scheme", self.scheme)
        self.font_family = QFontComboBox()
        self.font_family.setFontFilters(QFontComboBox.FontFilter.MonospacedFonts)
        self.font_family.setCurrentFont(QFont(pick_font_family(conf.get("font_family", ""))))
        form.addRow("Font", self.font_family)
        self.font_size = QSpinBox()
        self.font_size.setRange(6, 40)
        self.font_size.setSuffix(" pt")
        self.font_size.setValue(int(conf.get("font_size", config.DEFAULT_FONT_SIZE)))
        form.addRow("Font size", self.font_size)
        self.blink = QCheckBox("Blinking cursor")
        self.blink.setChecked(bool(conf.get("cursor_blink", True)))
        form.addRow("", self.blink)
        lay.addLayout(form)
        self.preview = SchemePreview()
        lay.addWidget(self.preview)
        lay.addWidget(ui.muted_label("Saved in ~/.config/portals-terminal.json. "
                                     "Ctrl+Plus and Ctrl+Minus change the size for this window only."))
        buttons = QDialogButtonBox()
        ok = ui.primary_button("Save")
        buttons.addButton(ok, QDialogButtonBox.ButtonRole.AcceptRole)
        buttons.addButton(QDialogButtonBox.StandardButton.Cancel)
        buttons.accepted.connect(self.accept)
        buttons.rejected.connect(self.reject)
        lay.addWidget(buttons)
        for sig in (self.scheme.currentTextChanged, self.font_family.currentFontChanged,
                    self.font_size.valueChanged):
            sig.connect(self._update_preview)
        self._update_preview()

    def _update_preview(self, *_):
        v = self.values()
        self.preview.set_values(config.SCHEMES[v["scheme"]], pick_font_family(v["font_family"]),
                                v["font_size"])

    def values(self):
        return {"scheme": self.scheme.currentText(),
                "font_family": self.font_family.currentFont().family(),
                "font_size": self.font_size.value(),
                "cursor_blink": self.blink.isChecked()}


# --------------------------------------------------------------- window ---

class TerminalWindow(QMainWindow):
    def __init__(self, command=None, cwd=None, title=None):
        super().__init__()
        self.conf = config.load()
        self.font_size = self.conf["font_size"]
        self.fixed_title = title
        self.setWindowTitle(APP_NAME)
        self.resize(*self.conf["window"])

        central = QWidget()
        central.setObjectName("termCentral")
        v = QVBoxLayout(central)
        v.setContentsMargins(0, 0, 0, 0)
        v.setSpacing(0)
        self.strip = QWidget()
        self.strip.setObjectName("tabStrip")
        h = QHBoxLayout(self.strip)
        h.setContentsMargins(6, 6, 6, 0)
        h.setSpacing(2)
        self.tabbar = QTabBar()
        self.tabbar.setObjectName("termTabs")
        self.tabbar.setMovable(True)
        self.tabbar.setExpanding(False)
        self.tabbar.setDocumentMode(True)
        self.tabbar.setDrawBase(False)
        self.tabbar.setElideMode(Qt.TextElideMode.ElideRight)
        self.tabbar.setUsesScrollButtons(True)
        self.tabbar.setFocusPolicy(Qt.FocusPolicy.NoFocus)
        self.tabbar.currentChanged.connect(self._on_current_changed)
        self.tabbar.tabMoved.connect(self._on_tab_moved)
        self.tabbar.tabBarClicked.connect(lambda _i: QTimer.singleShot(0, self._focus_current))
        h.addWidget(self.tabbar)
        self.new_btn = QToolButton()
        self.new_btn.setObjectName("stripButton")
        self.new_btn.setText("+")
        self.new_btn.setToolTip("New tab (Ctrl+Shift+T)")
        self.new_btn.setAutoRaise(True)
        self.new_btn.setFocusPolicy(Qt.FocusPolicy.NoFocus)
        self.new_btn.clicked.connect(lambda: self.new_tab())
        h.addWidget(self.new_btn)
        self.menu_btn = QToolButton()
        self.menu_btn.setObjectName("stripButton")
        self.menu_btn.setIconSize(QSize(12, 12))
        self.menu_btn.setToolTip("More")
        self.menu_btn.setAutoRaise(True)
        self.menu_btn.setFocusPolicy(Qt.FocusPolicy.NoFocus)
        self.menu_btn.setPopupMode(QToolButton.ToolButtonPopupMode.InstantPopup)
        h.addWidget(self.menu_btn)
        h.addStretch(1)
        v.addWidget(self.strip)
        self.stack = QStackedWidget()
        v.addWidget(self.stack, 1)
        self.setCentralWidget(central)

        self._build_actions()
        m = QMenu(self)
        for key in ("new_tab", "new_window", None, "settings", None, "about"):
            if key is None:
                m.addSeparator()
            else:
                m.addAction(self.actions_[key])
        self.menu_btn.setMenu(m)
        self._apply_strip_style()

        self._title_timer = QTimer(self)
        self._title_timer.setInterval(1000)
        self._title_timer.timeout.connect(self.refresh_titles)
        self._title_timer.start()
        self._reap_timer = QTimer(self)
        self._reap_timer.setInterval(2000)
        self._reap_timer.timeout.connect(ptyproc.reap_orphans)
        self._reap_timer.start()

        self.new_tab(command=command, cwd=cwd)

    # ------------------------------------------------------------ actions ---
    def _build_actions(self):
        self.actions_ = {}

        def add(key, text, shortcuts, slot, icon=None):
            a = QAction(text, self)
            if icon:
                a.setIcon(ui.themed_icon(*icon))
            if shortcuts:
                a.setShortcuts([QKeySequence(s) for s in shortcuts])
                a.setShortcutContext(Qt.ShortcutContext.WindowShortcut)
            a.triggered.connect(lambda _c=False: slot())
            self.addAction(a)
            self.actions_[key] = a
            return a

        add("new_tab", "New tab", ["Ctrl+Shift+T"], self.new_tab, ("tab-new", "list-add"))
        add("close_tab", "Close tab", ["Ctrl+Shift+W"], self.close_current_tab, ("tab-close", "window-close"))
        add("new_window", "New window", ["Ctrl+Shift+N"], self.new_window, ("window-new", "window"))
        add("copy", "Copy", ["Ctrl+Shift+C", "Ctrl+Insert"], self.copy, ("edit-copy", "edit-copy"))
        add("paste", "Paste", ["Ctrl+Shift+V"], self.paste, ("edit-paste", "edit-paste"))
        add("select_all", "Select all", ["Ctrl+Shift+A"], self.select_all, ("edit-select-all", "edit-select-all"))
        add("zoom_in", "Larger text", ["Ctrl++", "Ctrl+=", "Ctrl+Shift+="], lambda: self.zoom(1),
            ("zoom-in", "zoom-in"))
        add("zoom_out", "Smaller text", ["Ctrl+-", "Ctrl+Shift+_"], lambda: self.zoom(-1), ("zoom-out", "zoom-out"))
        add("zoom_reset", "Reset text size", ["Ctrl+0"], lambda: self.zoom(0), ("zoom-original", "zoom-original"))
        add("settings", "Settings", ["Ctrl+,"], self.open_settings, ("configure", "preferences-system"))
        add("next_tab", "Next tab", ["Ctrl+Tab"], lambda: self._cycle(1))
        add("prev_tab", "Previous tab", ["Ctrl+Shift+Tab", "Ctrl+Shift+Backtab"], lambda: self._cycle(-1))
        add("about", "About Terminal", [], self.about, ("help-about", "help-about"))
        for n in range(1, 10):
            add(f"tab_{n}", f"Tab {n}", [f"Ctrl+Alt+{n}"], lambda n=n: self.set_current_index(n - 1))

    def _apply_strip_style(self):
        bg, fg, strip, hover, muted = _strip_colors(config.SCHEMES[self.conf["scheme"]])
        rgba = ui.css_color
        self.menu_btn.setIcon(_chevron_icon(fg))
        self.centralWidget().setStyleSheet(
            "QWidget#termCentral { background: %s; }"
            "QWidget#tabStrip { background: %s; }"
            "QTabBar#termTabs { background: transparent; border: none; }"
            "QTabBar#termTabs::tab { background: transparent; color: %s; border: none;"
            "  border-top-left-radius: 7px; border-top-right-radius: 7px;"
            "  padding: 7px 8px 7px 12px; margin-right: 2px; min-width: 110px; max-width: 230px; }"
            "QTabBar#termTabs::tab:selected { background: %s; color: %s; }"
            "QTabBar#termTabs::tab:hover:!selected { background: %s; }"
            "QToolButton#stripButton { color: %s; border: none; border-radius: 5px;"
            "  padding: 2px 8px; font-size: 13pt; min-width: 22px; }"
            "QToolButton#stripButton::menu-indicator { image: none; width: 0; }"
            "QToolButton#stripButton:hover { background: %s; }"
            "QToolButton#tabClose { color: %s; border: none; border-radius: 4px; padding: 0px;"
            "  min-width: 18px; max-width: 18px; min-height: 18px; max-height: 18px; }"
            "QToolButton#tabClose:hover { background: %s; color: %s; }"
            % (bg.name(), strip.name(), rgba(muted), bg.name(), fg.name(), rgba(hover),
               fg.name(), rgba(hover), rgba(muted), rgba(hover), fg.name()))

    # --------------------------------------------------------------- tabs ---
    def terminals(self):
        return [self.stack.widget(i) for i in range(self.stack.count())]

    def current(self):
        return self.stack.currentWidget()

    def new_tab(self, command=None, cwd=None):
        if cwd is None:
            cur = self.current()
            cwd = cur.current_dir() if cur is not None else None
        term = TerminalWidget(self.conf, argv=command, cwd=cwd, font_size=self.font_size)
        term.titleChanged.connect(lambda _t, w=term: self._update_tab(w))
        term.finished.connect(lambda status, w=term: self._on_finished(w, status))
        term.closeRequested.connect(lambda w=term: self._remove_tab(w))
        term.menuRequested.connect(lambda pos, w=term: self._context_menu(w, pos))
        self.stack.addWidget(term)
        i = self.tabbar.addTab(ui.themed_icon("utilities-terminal", "terminal"), "Terminal")
        # Parented now: some PySide6 versions (Debian's 6.8) don't hand the
        # button to the tab bar in setTabButton, and would delete it with the
        # Python variable, leaving the tab bar a dangling pointer (crash).
        close = QToolButton(self.tabbar)
        close.setObjectName("tabClose")
        close.setText("✕")
        close.setToolTip("Close tab (Ctrl+Shift+W)")
        close.setAutoRaise(True)
        close.setFocusPolicy(Qt.FocusPolicy.NoFocus)
        close.clicked.connect(lambda _c=False, w=term: self.close_tab(w))
        self.tabbar.setTabButton(i, QTabBar.ButtonPosition.RightSide, close)
        self.tabbar.setCurrentIndex(i)
        self.stack.setCurrentWidget(term)
        if self.isVisible():
            term.start()
        term.setFocus()
        self._update_tab(term)
        return term

    def set_current_index(self, i):
        if 0 <= i < self.tabbar.count():
            self.tabbar.setCurrentIndex(i)

    def _cycle(self, d):
        n = self.tabbar.count()
        if n > 1:
            self.tabbar.setCurrentIndex((self.tabbar.currentIndex() + d) % n)

    def _on_current_changed(self, i):
        if 0 <= i < self.stack.count():
            self.stack.setCurrentIndex(i)
            self._focus_current()

    def _focus_current(self):
        w = self.current()
        if w is not None:
            w.setFocus()

    def _on_tab_moved(self, frm, to):
        w = self.stack.widget(frm)
        self.stack.removeWidget(w)
        self.stack.insertWidget(to, w)
        self.stack.setCurrentIndex(self.tabbar.currentIndex())

    def _update_tab(self, term):
        i = self.stack.indexOf(term)
        if i < 0:
            return
        title = self.fixed_title or term.display_title()
        if self.tabbar.tabText(i) != title:
            self.tabbar.setTabText(i, title)
            self.tabbar.setTabToolTip(i, title)

    def refresh_titles(self):
        for t in self.terminals():
            self._update_tab(t)

    def close_tab(self, term, confirm=True):
        if term is None or self.stack.indexOf(term) < 0:
            return False
        if confirm and term.has_running_job():
            name = term.running_job_name() or "a program"
            if not ask_yes_no(self, "Close tab?",
                              f"“{name}” is still running in this tab.\n"
                              "Closing the tab will stop it."):
                return False
        self._remove_tab(term)
        return True

    def close_current_tab(self):
        return self.close_tab(self.current())

    def _remove_tab(self, term):
        i = self.stack.indexOf(term)
        if i < 0:
            return
        term.close_process()
        self.tabbar.removeTab(i)
        self.stack.removeWidget(term)
        term.deleteLater()
        if self.stack.count() == 0:
            self._closing_all = True
            self.close()
        else:
            self.stack.setCurrentIndex(self.tabbar.currentIndex())
            self._focus_current()

    def _on_finished(self, term, status):
        if status == 0 or getattr(self, "_closing_all", False):
            self._remove_tab(term)
        else:
            term.show_exit_message(status)

    # ------------------------------------------------------------- editing ---
    def copy(self):
        w = self.current()
        if w is not None:
            w.copy()

    def paste(self):
        w = self.current()
        if w is not None:
            w.paste()

    def select_all(self):
        w = self.current()
        if w is not None:
            w.select_all()

    def zoom(self, step):
        size = self.conf["font_size"] if step == 0 else max(6, min(40, self.font_size + step))
        self.font_size = size
        for t in self.terminals():
            t.set_font_size(size)

    def _context_menu(self, term, pos):
        m = QMenu(self)
        self.actions_["copy"].setEnabled(term.has_selection())
        for key in ("copy", "paste", "select_all", None, "new_tab", "settings"):
            if key is None:
                m.addSeparator()
            else:
                m.addAction(self.actions_[key])
        m.aboutToHide.connect(lambda: self.actions_["copy"].setEnabled(True))
        m.popup(pos)
        return m

    # ------------------------------------------------------------ settings ---
    def open_settings(self):
        dlg = SettingsDialog(self.conf, self)
        if dlg.exec() == QDialog.DialogCode.Accepted:
            self.apply_settings(dlg.values())

    def apply_settings(self, values):
        conf = config.load()
        conf.update(values)
        config.save(conf)
        for w in _windows:
            w.reload_settings(conf)
        if self not in _windows:
            self.reload_settings(conf)

    def reload_settings(self, conf):
        self.conf = dict(conf)
        self.font_size = conf["font_size"]
        self._apply_strip_style()
        for t in self.terminals():
            t.apply_settings(self.conf, self.font_size)

    def new_window(self):
        cur = self.current()
        win = TerminalWindow(cwd=cur.current_dir() if cur is not None else None)
        win.show()
        _windows.append(win)
        return win

    def about(self):
        QMessageBox.about(self, "About Terminal",
                          "<b>Terminal</b><p>The Portals terminal: tabs, 256 colours and "
                          "true colour, mouse selection and a 10,000-line scrollback.</p>"
                          "<p>Ctrl+Shift+T new tab · Ctrl+Shift+W close tab<br>"
                          "Ctrl+Shift+C / Ctrl+Shift+V copy / paste · Shift+PgUp/PgDn scroll"
                          "</p>")

    # ------------------------------------------------------------- window ---
    def showEvent(self, ev):
        super().showEvent(ev)
        for t in self.terminals():
            if t.proc is None:
                QTimer.singleShot(0, t.start)

    def closeEvent(self, ev):
        if not getattr(self, "_closing_all", False):
            running = [t for t in self.terminals() if t.has_running_job()]
            if running:
                names = ", ".join(sorted({t.running_job_name() for t in running if t.running_job_name()}))
                n = len(running)
                text = (f"{n} tab{'s' if n > 1 else ''} still "
                        f"{'have' if n > 1 else 'has'} a running program"
                        + (f" ({names})" if names else "") + ".\nClosing the window will stop "
                        + ("them." if n > 1 else "it."))
                if not ask_yes_no(self, "Close Terminal?", text, yes="Close all"):
                    ev.ignore()
                    return
        self._closing_all = True
        for t in self.terminals():
            t.close_process()
        try:
            conf = config.load()
            if not self.isMaximized() and not self.isFullScreen():
                conf["window"] = [self.width(), self.height()]
                config.save(conf)
        except Exception:  # noqa: BLE001 - never block closing
            pass
        if self in _windows:
            _windows.remove(self)
        ev.accept()


_windows = []


def parse_args(argv):
    p = argparse.ArgumentParser(
        prog="portals terminal",
        description="Open the Terminal window (tabs: Ctrl+Shift+T, copy/paste: Ctrl+Shift+C/V).")
    p.add_argument("--workdir", "-w", "--working-directory", dest="workdir", metavar="DIR",
                   help="start in this folder (default: the current folder)")
    p.add_argument("-T", "--title", help="fixed tab title")
    p.add_argument("-e", "--command", "-x", nargs=argparse.REMAINDER, dest="command", metavar="CMD",
                   help="run CMD with its arguments instead of your shell (must be last)")
    a = p.parse_args(argv)
    if a.command is not None and not a.command:
        p.error("-e needs a command")
    return a


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    a = parse_args(args)
    cwd = a.workdir
    if cwd:
        cwd = os.path.abspath(os.path.expanduser(cwd))
        if not os.path.isdir(cwd):
            print(f"portals terminal: no such folder: {a.workdir}", file=sys.stderr)
            return 2
    else:
        try:
            cwd = os.getcwd()
        except OSError:
            cwd = os.path.expanduser("~")
    command = ptyproc.command_from_args(a.command) if a.command else None
    app = ui.make_app(sys.argv[:1], APP_NAME, DESKTOP_ID, "utilities-terminal", "terminal")
    win = TerminalWindow(command=command, cwd=cwd, title=a.title)
    win.show()
    _windows.append(win)
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
