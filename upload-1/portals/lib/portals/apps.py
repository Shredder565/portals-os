"""Portals Apps: the list of installed Windows programs (one capsule each).

Modelled on the Windows 11 "Installed apps" page: search, sort, one card per
program with a "..." menu (Open, Open files location, Repair, Uninstall).
All behaviour goes through portals.core.
"""
import os
import sys

from PySide6.QtCore import QFileSystemWatcher, QSize, Qt, QTimer
from PySide6.QtGui import QColor, QFont, QIcon, QPainter, QPalette, QPixmap
from PySide6.QtWidgets import (QComboBox, QFileDialog, QHBoxLayout, QLabel, QLineEdit,
                               QMainWindow, QMenu, QMessageBox, QScrollArea, QSizePolicy,
                               QToolButton, QVBoxLayout, QWidget)

from . import core, ui

ICON_SIZE = 40
SORTS = [("name", "Name"), ("date", "Date installed"), ("size", "Size")]
EMPTY_TEXT = ("No Windows programs yet.\n"
              "Double-click a .exe or .msi installer, or use Install a Windows program…")


def capsule_titles(cap):
    titles = [a.get("title") or "" for a in cap.get("apps") or []]
    titles = [t for t in titles if t]
    return titles or [cap.get("name", "")]


def capsule_display_name(cap):
    return capsule_titles(cap)[0]


def letter_icon(text, palette, size=ICON_SIZE):
    """Generic icon: rounded tile with the program's first letter."""
    pm = QPixmap(size * 2, size * 2)
    pm.setDevicePixelRatio(2.0)
    pm.fill(Qt.GlobalColor.transparent)
    p = QPainter(pm)
    p.setRenderHint(QPainter.RenderHint.Antialiasing)
    bg = QColor(palette.color(QPalette.ColorRole.Highlight))
    bg.setAlpha(46)
    p.setBrush(bg)
    p.setPen(Qt.PenStyle.NoPen)
    p.drawRoundedRect(0, 0, size, size, 9, 9)
    f = QFont()
    f.setPixelSize(int(size * 0.48))
    f.setBold(True)
    p.setFont(f)
    p.setPen(palette.color(QPalette.ColorRole.Highlight))
    p.drawText(0, 0, size, size, Qt.AlignmentFlag.AlignCenter, (text or "?")[:1].upper())
    p.end()
    return pm


def capsule_pixmap(cap, palette, size=ICON_SIZE):
    for a in cap.get("apps") or []:
        path = a.get("icon") or ""
        if path and os.path.isfile(path):
            icon = QIcon(path)
            if not icon.isNull():
                return icon.pixmap(QSize(size, size))
    return letter_icon(capsule_display_name(cap), palette, size)


class CapsuleRow(ui.Card):
    """One installed program."""

    def __init__(self, window, cap):
        super().__init__()
        self.window_ = window
        self.cap = cap
        self.setSizePolicy(QSizePolicy.Policy.Preferred, QSizePolicy.Policy.Fixed)

        lay = QHBoxLayout(self)
        lay.setContentsMargins(14, 10, 8, 10)
        lay.setSpacing(14)

        self.icon = QLabel()
        self.icon.setFixedSize(ICON_SIZE, ICON_SIZE)
        self.icon.setPixmap(capsule_pixmap(cap, ui.app_palette()))
        lay.addWidget(self.icon)

        text = QVBoxLayout()
        text.setSpacing(2)
        titles = capsule_titles(cap)
        self.title = QLabel(titles[0])
        f = QFont(self.title.font())
        f.setBold(True)
        self.title.setFont(f)
        text.addWidget(self.title)
        if len(titles) > 1:
            self.also = ui.muted_label("Also includes " + ", ".join(titles[1:]))
            text.addWidget(self.also)
        self.detail = ui.muted_label()
        text.addWidget(self.detail)
        lay.addLayout(text, 1)

        self.status = ui.muted_label()
        self.status.setWordWrap(False)
        self.status.hide()
        lay.addWidget(self.status)

        self.menu_btn = QToolButton()
        self.menu_btn.setText("…")
        icon = QIcon.fromTheme("overflow-menu")
        if not icon.isNull():
            self.menu_btn.setIcon(icon)
            self.menu_btn.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonIconOnly)
        self.menu_btn.setAutoRaise(True)
        mf = QFont(self.menu_btn.font())
        mf.setBold(True)
        if mf.pointSizeF() > 0:
            mf.setPointSizeF(mf.pointSizeF() * 1.3)
        self.menu_btn.setFont(mf)
        self.menu_btn.setFixedSize(34, 30)
        self.menu_btn.setToolTip("More options")
        self.menu_btn.setAccessibleName(f"More options for {titles[0]}")
        self.menu_btn.setPopupMode(QToolButton.ToolButtonPopupMode.InstantPopup)
        self.menu_btn.setStyleSheet("QToolButton::menu-indicator { image: none; width: 0; }")
        self.menu = self._build_menu()
        self.menu_btn.setMenu(self.menu)
        lay.addWidget(self.menu_btn, 0, Qt.AlignmentFlag.AlignVCenter)

        tip = [f"Capsule: {cap.get('name', '')}"]
        if cap.get("installer"):
            tip.append(f"Installer: {cap['installer']}")
        if cap.get("bundle"):
            tip.append(f"Runtime: {cap['bundle']}")
        self.setToolTip("\n".join(tip))
        self.update_detail()

    def _build_menu(self):
        m = QMenu(self)
        apps = [a for a in self.cap.get("apps") or [] if a.get("entry")]
        if len(apps) > 1:
            sub = m.addMenu(ui.themed_icon("document-open", "system-run"), "Open")
            self.open_actions = []
            for a in apps:
                act = sub.addAction(a.get("title") or a["entry"])
                act.triggered.connect(lambda _=False, e=a["entry"]: self.window_.launch(e))
                self.open_actions.append(act)
        else:
            act = m.addAction(ui.themed_icon("document-open", "system-run"), "Open")
            act.setEnabled(bool(apps))
            if apps:
                act.triggered.connect(lambda _=False, e=apps[0]["entry"]: self.window_.launch(e))
            self.open_actions = [act]
        m.addAction(ui.themed_icon("folder-open", "folder"), "Open files location",
                    lambda: self.window_.open_location(self.cap))
        m.addSeparator()
        m.addAction(ui.themed_icon("tools-wizard", "configure"), "Repair",
                    lambda: self.window_.repair(self.cap))
        m.addAction(ui.themed_icon("edit-delete", "user-trash"), "Uninstall",
                    lambda: self.window_.uninstall(self.cap))
        return m

    def update_detail(self):
        parts = []
        date = ui.human_date(self.cap.get("created"))
        if date:
            parts.append(f"Installed {date}")
        size = self.cap.get("size_bytes")
        parts.append(ui.human_size(size) if size is not None else "Calculating size…")
        self.detail.setText(" · ".join(parts))

    def set_busy(self, text):
        self.status.setText(text or "")
        self.status.setVisible(bool(text))
        self.menu_btn.setEnabled(not text)

    def matches(self, query):
        if not query:
            return True
        q = query.casefold()
        hay = capsule_titles(self.cap) + [self.cap.get("name", "")]
        return any(q in h.casefold() for h in hay)


class AppsWindow(QMainWindow):
    def __init__(self):
        super().__init__()
        self.setWindowTitle("Portals Apps")
        self.setWindowIcon(ui.themed_icon("portals-apps", "applications-other"))
        self.resize(1000, 680)
        self.capsules = []
        self.rows = {}
        self.sizes = {}      # path -> bytes, survives refreshes
        self._sizing = set()

        central = QWidget()
        self.setCentralWidget(central)
        outer = QVBoxLayout(central)
        outer.setContentsMargins(28, 22, 28, 16)
        outer.setSpacing(12)

        top = QHBoxLayout()
        top.addWidget(ui.heading("Installed apps"))
        top.addStretch(1)
        self.install_btn = ui.primary_button("Install a Windows program…")
        self.install_btn.setIcon(ui.themed_icon("list-add", "document-open"))
        self.install_btn.clicked.connect(self.choose_installer)
        top.addWidget(self.install_btn)
        outer.addLayout(top)

        bar = QHBoxLayout()
        bar.setSpacing(10)
        self.search = QLineEdit()
        self.search.setPlaceholderText("Search apps")
        self.search.setClearButtonEnabled(True)
        self.search.addAction(ui.themed_icon("search", "edit-find"),
                              QLineEdit.ActionPosition.LeadingPosition)
        self.search.setMaximumWidth(380)
        self.search.setMinimumWidth(240)
        self.search.textChanged.connect(self.apply_view)
        bar.addWidget(self.search)
        bar.addStretch(1)
        bar.addWidget(QLabel("Sort by:"))
        self.sort = QComboBox()
        for key, label in SORTS:
            self.sort.addItem(label, key)
        self.sort.currentIndexChanged.connect(self.apply_view)
        bar.addWidget(self.sort)
        outer.addLayout(bar)

        self.count = ui.muted_label()
        outer.addWidget(self.count)

        self.scroll = QScrollArea()
        self.scroll.setWidgetResizable(True)
        self.scroll.setFrameShape(QScrollArea.Shape.NoFrame)
        self.list_host = QWidget()
        self.list_host.setAutoFillBackground(False)
        self.list_layout = QVBoxLayout(self.list_host)
        self.list_layout.setContentsMargins(0, 0, 4, 0)
        self.list_layout.setSpacing(6)
        self.list_layout.addStretch(1)
        self.scroll.setWidget(self.list_host)
        self.scroll.viewport().setAutoFillBackground(False)
        outer.addWidget(self.scroll, 1)

        self.empty = QLabel(EMPTY_TEXT)
        self.empty.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.empty.setWordWrap(True)
        self.empty.setStyleSheet(f"color: {ui.css_color(ui.muted_color(self.empty))};"
                                 " padding: 60px 40px;")
        f = QFont(self.empty.font())
        f.setPointSizeF(max(f.pointSizeF(), 9) * 1.15)
        self.empty.setFont(f)
        outer.addWidget(self.empty, 1)

        self.no_match = ui.muted_label("No programs match your search.")
        self.no_match.setAlignment(Qt.AlignmentFlag.AlignCenter)

        # Refresh when capsules appear or disappear.
        self.watcher = QFileSystemWatcher(self)
        self._refresh_timer = QTimer(self, singleShot=True, interval=600)
        self._refresh_timer.timeout.connect(self.refresh)
        self.watcher.directoryChanged.connect(lambda _p: self._refresh_timer.start())
        self._watch_root()

        self.refresh()

    # ------------------------------------------------------------- data ---

    def _watch_root(self):
        try:
            root = core.capsules_root()
        except Exception:  # noqa: BLE001
            return
        if root and os.path.isdir(root) and root not in self.watcher.directories():
            self.watcher.addPath(root)

    def refresh(self):
        self._watch_root()
        try:
            caps = core.list_capsules()
        except Exception as e:  # noqa: BLE001
            caps = []
            self.count.setText(f"Could not read installed programs: {e}")
        self.capsules = caps
        for row in self.rows.values():
            row.setParent(None)
            row.deleteLater()
        self.rows = {}
        for cap in caps:
            if cap.get("size_bytes") is None and cap.get("path") in self.sizes:
                cap["size_bytes"] = self.sizes[cap["path"]]
            row = CapsuleRow(self, cap)
            self.rows[cap["name"]] = row
            if cap.get("size_bytes") is None:
                self._compute_size(cap)
        self.apply_view()

    def _compute_size(self, cap):
        path = cap.get("path")
        if not path or path in self._sizing:
            return
        self._sizing.add(path)

        def done(n, path=path):
            self._sizing.discard(path)
            self.sizes[path] = n
            for c in self.capsules:
                if c.get("path") == path:
                    c["size_bytes"] = n
                    row = self.rows.get(c["name"])
                    if row is not None:
                        row.update_detail()
            if self.sort.currentData() == "size":
                self.apply_view()

        def failed(_msg, path=path):
            self._sizing.discard(path)

        ui.run_async(core.capsule_size, path, on_done=done, on_error=failed)

    def sorted_capsules(self):
        key = self.sort.currentData()
        caps = list(self.capsules)
        if key == "date":
            caps.sort(key=lambda c: c.get("created") or "", reverse=True)
        elif key == "size":
            caps.sort(key=lambda c: (c.get("size_bytes") is None, -(c.get("size_bytes") or 0),
                                     capsule_display_name(c).casefold()))
        else:
            caps.sort(key=lambda c: capsule_display_name(c).casefold())
        return caps

    def visible_names(self):
        """Capsule names in display order (for tests and accessibility)."""
        return [c["name"] for c in self.sorted_capsules()
                if self.rows[c["name"]].matches(self.search.text().strip())]

    def apply_view(self):
        query = self.search.text().strip()
        lay = self.list_layout
        # Take everything out, then put rows back in order.
        while lay.count():
            lay.takeAt(0)
        self.no_match.setParent(None)
        shown = 0
        for cap in self.sorted_capsules():
            row = self.rows[cap["name"]]
            ok = row.matches(query)
            if ok:
                lay.addWidget(row)
                row.setParent(self.list_host)
                row.show()
                shown += 1
            else:
                row.hide()
        if self.capsules and not shown:
            lay.addWidget(self.no_match)
            self.no_match.setParent(self.list_host)
            self.no_match.show()
        lay.addStretch(1)

        has = bool(self.capsules)
        self.scroll.setVisible(has)
        self.empty.setVisible(not has)
        self.search.setEnabled(has)
        self.sort.setEnabled(has)
        total = len(self.capsules)
        if has:
            word = "program" if total == 1 else "programs"
            self.count.setText(f"{total} Windows {word} installed" if shown == total
                               else f"Showing {shown} of {total} {word}")
        elif not self.count.text().startswith("Could not"):
            self.count.setText("")
        self.count.setVisible(bool(self.count.text()))

    # ---------------------------------------------------------- actions ---

    def _error(self, title, msg):
        QMessageBox.warning(self, title, msg)

    def choose_installer(self):
        path, _ = QFileDialog.getOpenFileName(
            self, "Install a Windows program", os.path.expanduser("~/Downloads")
            if os.path.isdir(os.path.expanduser("~/Downloads")) else os.path.expanduser("~"),
            "Windows installers (*.exe *.msi *.EXE *.MSI);;All files (*)")
        if path:
            self.install(path)

    def install(self, path):
        try:
            core.install_file(path)
        except Exception as e:  # noqa: BLE001
            self._error("Could not start the installer", str(e))
            return False
        self.count.setText(f"Installing {os.path.basename(path)}… "
                           "It will appear here when it is done.")
        self.count.show()
        return True

    def launch(self, entry):
        try:
            core.launch_app(entry)
        except Exception as e:  # noqa: BLE001
            self._error("Could not open the program", str(e))

    def open_location(self, cap):
        try:
            core.open_folder(cap["path"])
        except Exception as e:  # noqa: BLE001
            self._error("Could not open the folder", str(e))

    def repair(self, cap):
        name = capsule_display_name(cap)
        row = self.rows.get(cap["name"])
        if row:
            row.set_busy("Repairing…")

        def done(res):
            ok, msg = res
            if row:
                row.set_busy("")
            if ok:
                QMessageBox.information(self, "Repair finished", f"{name} was repaired.")
            else:
                self._error("Repair failed", f"{name} could not be repaired.\n\n{msg}")

        def failed(msg):
            if row:
                row.set_busy("")
            self._error("Repair failed", msg)

        ui.run_async(core.repair, cap["name"], on_done=done, on_error=failed)

    def uninstall(self, cap):
        name = capsule_display_name(cap)
        answer = QMessageBox.question(
            self, "Uninstall",
            f"Uninstall {name}? This removes the program and its settings.",
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.Cancel,
            QMessageBox.StandardButton.Cancel)
        if answer != QMessageBox.StandardButton.Yes:
            return False
        row = self.rows.get(cap["name"])
        if row:
            row.set_busy("Uninstalling…")

        def done(res):
            ok, msg = res
            if ok:
                QMessageBox.information(self, "Uninstalled", f"{name} was uninstalled.")
            else:
                self._error("Uninstall failed",
                            f"{name} could not be uninstalled.\n\n{msg or 'Unknown error'}")
            self.refresh()

        def failed(msg):
            self._error("Uninstall failed", msg)
            self.refresh()

        ui.run_async(core.uninstall, cap["name"], on_done=done, on_error=failed)
        return True


def main(argv=None):
    app = ui.make_app(argv, "Portals Apps", "portals-apps", "portals-apps",
                      "applications-other")
    win = AppsWindow()
    win.show()
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
