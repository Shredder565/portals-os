"""Portals Apps: the list of installed Windows programs (one capsule each).

Modelled on the Windows 11 "Installed apps" page and the classic Control Panel
"Programs and Features": search, sort, one card per program (or a details
table with Name, Publisher, Installed On, Size, Version) and a "..." menu
(Open, Open files location, Modify, Run the program's own uninstaller, Open in
Registry Editor, Repair, Uninstall).

Publisher, version, install date and size come from the Uninstall keys in the
capsule's registry (portals.registry.model.program_info). Everything else goes
through portals.core.
"""
import os
import subprocess
import sys
import time

from PySide6.QtCore import QFileSystemWatcher, QSize, Qt, QTimer
from PySide6.QtGui import QColor, QFont, QIcon, QPainter, QPalette, QPixmap
from PySide6.QtWidgets import (QAbstractItemView, QButtonGroup, QComboBox, QFileDialog,
                               QHBoxLayout, QHeaderView, QLabel, QLineEdit, QMainWindow,
                               QMenu, QMessageBox, QScrollArea, QSizePolicy, QToolButton,
                               QTreeWidget, QTreeWidgetItem, QVBoxLayout, QWidget)

from . import core, ui
from .registry import model as regmodel

ICON_SIZE = 40
SORTS = [("name", "Name"), ("date", "Date installed"), ("size", "Size")]
EMPTY_TEXT = ("No Windows programs yet.\n"
              "Double-click a .exe or .msi installer, or use Install a Windows program…")


DETAIL_COLUMNS = ["Name", "Publisher", "Installed On", "Size", "Version"]
SORT_ROLE = Qt.ItemDataRole.UserRole + 7


# ---------------------------------------------- registry and program helpers ---
# Module-level so tests (and other front ends) can replace them.

def read_program_info(cap):
    """Publisher/version/date/size/uninstall commands from the capsule registry."""
    return regmodel.program_info(cap["path"], capsule_titles(cap))


def run_in_capsule(name, argv):
    """Run a Windows command line in the capsule and wait for it. Returns (ok, message)."""
    r = subprocess.run(["portals", "run", "--capsule", name, "--", *argv],
                       capture_output=True, text=True)
    msg = (r.stderr or r.stdout).strip().splitlines()
    return r.returncode == 0, (msg[-1] if msg else "")


def wait_until_closed(cap_path, timeout=3600):
    """Wait until no program of the capsule runs (installers often hand over to
    a copy of themselves, so the first process ending is not the end)."""
    end = time.time() + timeout
    time.sleep(1.0)
    while time.time() < end:
        try:
            if not regmodel.wineserver_running(cap_path):
                return True
        except Exception:  # noqa: BLE001
            return True
        time.sleep(1.0)
    return False


def run_and_wait(name, cap_path, argv):
    ok, msg = run_in_capsule(name, argv)
    wait_until_closed(cap_path)
    return ok, msg


def open_regedit(name, key=None):
    """Open the Registry Editor on a capsule (and key)."""
    lib = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    env = dict(os.environ)
    env["PYTHONPATH"] = lib + (os.pathsep + env["PYTHONPATH"] if env.get("PYTHONPATH") else "")
    args = [sys.executable, "-m", "portals.registry.editor", name]
    if key:
        args += ["--key", key]
    return subprocess.Popen(args, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def programs_remaining(cap):
    """Start menu programs of the capsule that are still there after its own
    uninstaller ran (entry file present and, if known, its .exe too)."""
    left = []
    for a in cap.get("apps") or []:
        entry = a.get("entry") or ""
        if entry and not os.path.exists(entry):
            continue
        target = a.get("target") or ""
        if target:
            unix = regmodel.windows_to_unix(cap.get("path", ""), target)
            if unix and not regmodel._exists_ci(unix):
                continue
        left.append(a.get("title") or entry)
    return left


def info_date(cap, info):
    """ISO date to show as 'Installed on' (registry InstallDate, else capsule date)."""
    return (info or {}).get("install_date") or cap.get("created") or ""


def info_size(cap, info):
    """Size to show: the program's own estimate, else the capsule on disk."""
    est = (info or {}).get("size_bytes")
    return est if est else cap.get("size_bytes")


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
        self.meta = ui.muted_label()
        self.meta.hide()
        text.addWidget(self.meta)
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
            sub = ui.submenu(m, ui.themed_icon("document-open", "system-run"), "Open")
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
        self.modify_action = m.addAction(ui.themed_icon("configure", "preferences-system"),
                                         "Modify", lambda: self.window_.modify(self.cap))
        self.uninstaller_action = m.addAction(
            ui.themed_icon("run-build-clean", "edit-clear"), "Run the program's own uninstaller",
            lambda: self.window_.run_uninstaller(self.cap))
        self.regedit_action = m.addAction(
            ui.themed_icon("portals-regedit", "preferences-system"), "Open in Registry Editor",
            lambda: self.window_.open_in_regedit(self.cap))
        m.addSeparator()
        m.addAction(ui.themed_icon("tools-wizard", "configure"), "Repair",
                    lambda: self.window_.repair(self.cap))
        m.addAction(ui.themed_icon("edit-delete", "user-trash"), "Uninstall",
                    lambda: self.window_.uninstall(self.cap))
        self.update_menu()
        return m

    @property
    def info(self):
        return self.window_.infos.get(self.cap.get("path"), {})

    def update_menu(self):
        info = self.info
        self.modify_action.setEnabled(bool(info.get("modify_path")))
        self.uninstaller_action.setEnabled(bool(info.get("uninstall_string")))
        self.modify_action.setToolTip(info.get("modify_path", ""))
        self.uninstaller_action.setToolTip(info.get("uninstall_string", ""))

    def update_detail(self):
        info = self.info
        meta = [x for x in (info.get("publisher"),
                            f"Version {info['version']}" if info.get("version") else "") if x]
        self.meta.setText(" · ".join(meta))
        self.meta.setVisible(bool(meta))
        parts = []
        date = ui.human_date(info_date(self.cap, info))
        if date:
            parts.append(f"Installed {date}")
        est, disk = info.get("size_bytes"), self.cap.get("size_bytes")
        if est:
            parts.append(ui.human_size(est))
            if disk is not None:
                parts.append(f"{ui.human_size(disk)} on disk")
        else:
            parts.append(ui.human_size(disk) if disk is not None else "Calculating size…")
        self.detail.setText(" · ".join(parts))
        if hasattr(self, "modify_action"):
            self.update_menu()

    def set_busy(self, text):
        self.status.setText(text or "")
        self.status.setVisible(bool(text))
        self.menu_btn.setEnabled(not text)

    def matches(self, query):
        if not query:
            return True
        q = query.casefold()
        hay = capsule_titles(self.cap) + [self.cap.get("name", ""),
                                          self.info.get("publisher", ""),
                                          self.info.get("display_name", "")]
        return any(q in h.casefold() for h in hay if h)


class SortItem(QTreeWidgetItem):
    """Details-table row that sorts by SORT_ROLE (dates, sizes) when present."""

    def __lt__(self, other):
        col = self.treeWidget().sortColumn() if self.treeWidget() else 0
        a, b = self.data(col, SORT_ROLE), other.data(col, SORT_ROLE)
        if a is not None and b is not None:
            return a < b
        return self.text(col).casefold() < other.text(col).casefold()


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
        self.infos = {}      # path -> program_info() dict, survives refreshes
        self._reading = set()
        self.view_mode = "tiles"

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
        bar.addSpacing(6)
        self.view_group = QButtonGroup(self)
        self.view_buttons = {}
        for mode, label, icons in (("tiles", "Tiles", ("view-list-details", "view-list-text")),
                                   ("details", "Details", ("view-list-tree", "view-form-table"))):
            b = QToolButton()
            b.setCheckable(True)
            b.setAutoRaise(True)
            b.setText(label)
            b.setToolTip(f"Show programs as {label.lower()}")
            b.setAccessibleName(f"{label} view")
            icon = ui.themed_icon(*icons)
            if not icon.isNull():
                b.setIcon(icon)
                b.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonTextBesideIcon)
            b.clicked.connect(lambda _=False, m=mode: self.set_view(m))
            self.view_group.addButton(b)
            self.view_buttons[mode] = b
            bar.addWidget(b)
        self.view_buttons["tiles"].setChecked(True)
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

        # Programs and Features style table.
        self.details = QTreeWidget()
        self.details.setColumnCount(len(DETAIL_COLUMNS))
        self.details.setHeaderLabels(DETAIL_COLUMNS)
        self.details.setRootIsDecorated(False)
        self.details.setUniformRowHeights(True)
        self.details.setAlternatingRowColors(True)
        self.details.setSortingEnabled(True)
        self.details.setSelectionMode(QAbstractItemView.SelectionMode.SingleSelection)
        self.details.setIconSize(QSize(20, 20))
        self.details.setContextMenuPolicy(Qt.ContextMenuPolicy.CustomContextMenu)
        self.details.customContextMenuRequested.connect(self._details_menu)
        self.details.itemDoubleClicked.connect(self._details_open)
        self.details.setStyleSheet("QTreeView::item { padding: 3px 8px 3px 4px; }")
        hh = self.details.header()
        hh.setStretchLastSection(False)
        hh.setSectionResizeMode(0, QHeaderView.ResizeMode.Stretch)
        for col, width in ((1, 200), (2, 110), (3, 90), (4, 120)):
            hh.setSectionResizeMode(col, QHeaderView.ResizeMode.Interactive)
            self.details.setColumnWidth(col, width)
        self.details.headerItem().setTextAlignment(
            3, Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
        self.details.sortByColumn(0, Qt.SortOrder.AscendingOrder)
        self.details.hide()
        outer.addWidget(self.details, 1)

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
            if cap.get("path") not in self.infos:
                self._read_info(cap)
        self.apply_view()

    def _read_info(self, cap, force=False):
        path = cap.get("path")
        if not path or (path in self._reading and not force):
            return
        self._reading.add(path)

        def done(info, path=path):
            self._reading.discard(path)
            self.infos[path] = info or {}
            for c in self.capsules:
                if c.get("path") == path:
                    row = self.rows.get(c["name"])
                    if row is not None:
                        row.update_detail()
            self.apply_view()

        def failed(_msg, path=path):
            self._reading.discard(path)
            self.infos[path] = {}

        ui.run_async(read_program_info, dict(cap), on_done=done, on_error=failed)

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
            if self.sort.currentData() == "size" or self.view_mode == "details":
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

        self._fill_details(query)
        has = bool(self.capsules)
        self.scroll.setVisible(has and self.view_mode == "tiles")
        self.details.setVisible(has and self.view_mode == "details")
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

    # ---------------------------------------------------------- details ---

    def set_view(self, mode):
        """'tiles' (cards) or 'details' (Programs and Features table)."""
        self.view_mode = mode
        self.view_buttons[mode].setChecked(True)
        self.apply_view()

    def _fill_details(self, query):
        t = self.details
        col, order = t.header().sortIndicatorSection(), t.header().sortIndicatorOrder()
        t.setSortingEnabled(False)
        t.clear()
        pal = ui.app_palette()
        for cap in self.capsules:
            row = self.rows.get(cap["name"])
            if row is None or not row.matches(query):
                continue
            info = self.infos.get(cap.get("path"), {})
            size = info_size(cap, info)
            date = info_date(cap, info)
            it = SortItem([capsule_display_name(cap), info.get("publisher", ""),
                           ui.human_date(date), ui.human_size(size) if size else "",
                           info.get("version", "")])
            it.setIcon(0, self._row_icon(cap, pal))
            it.setData(0, Qt.ItemDataRole.UserRole, cap["name"])
            it.setData(2, SORT_ROLE, (date or "")[:10])
            it.setData(3, SORT_ROLE, size or 0)
            it.setTextAlignment(3, Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
            tip = [x for x in (info.get("display_name"), info.get("registry_path"),
                               f"Capsule: {cap['name']}") if x]
            it.setToolTip(0, "\n".join(tip))
            t.addTopLevelItem(it)
        t.setSortingEnabled(True)
        t.sortByColumn(col, order)

    @staticmethod
    def _row_icon(cap, pal):
        """Icon that stays visible on the selection colour too."""
        icon = QIcon(capsule_pixmap(cap, pal, 20))
        sel = QPalette(pal)
        sel.setColor(QPalette.ColorRole.Highlight, pal.color(QPalette.ColorRole.HighlightedText))
        icon.addPixmap(capsule_pixmap(cap, sel, 20), QIcon.Mode.Selected)
        return icon

    def details_names(self):
        """Capsule names in details-table order (for tests and accessibility)."""
        return [self.details.topLevelItem(i).data(0, Qt.ItemDataRole.UserRole)
                for i in range(self.details.topLevelItemCount())]

    def sort_details(self, column, descending=False):
        self.details.sortByColumn(column, Qt.SortOrder.DescendingOrder if descending
                                  else Qt.SortOrder.AscendingOrder)

    def _details_cap(self, item):
        if item is None:
            return None
        name = item.data(0, Qt.ItemDataRole.UserRole)
        return next((c for c in self.capsules if c["name"] == name), None)

    def _details_menu(self, pos):
        cap = self._details_cap(self.details.itemAt(pos))
        row = self.rows.get(cap["name"]) if cap else None
        if row is not None:
            row.update_menu()
            row.menu.exec(self.details.viewport().mapToGlobal(pos))

    def _details_open(self, item, _col=0):
        cap = self._details_cap(item)
        apps = [a for a in (cap or {}).get("apps") or [] if a.get("entry")]
        if apps:
            self.launch(apps[0]["entry"])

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

    def _info(self, cap):
        return self.infos.get(cap.get("path"), {})

    def modify(self, cap):
        """Run the program's ModifyPath (its own change/repair setup)."""
        cmd = self._info(cap).get("modify_path")
        if not cmd:
            return False
        argv = regmodel.split_command(cmd, cap.get("path"))
        name = capsule_display_name(cap)
        row = self.rows.get(cap["name"])
        if row:
            row.set_busy("Running setup…")

        def done(res):
            if row:
                row.set_busy("")
            ok, msg = res
            if not ok and msg:
                self._error("Modify", f"{name}'s setup reported a problem.\n\n{msg}")
            self._read_info(cap, force=True)

        def failed(msg):
            if row:
                row.set_busy("")
            self._error("Modify", msg)

        ui.run_async(run_and_wait, cap["name"], cap.get("path"), argv,
                     on_done=done, on_error=failed)
        return True

    def run_uninstaller(self, cap):
        """Run the program's UninstallString; afterwards offer to remove the
        capsule if none of its Start menu programs are left."""
        cmd = self._info(cap).get("uninstall_string")
        if not cmd:
            return False
        argv = regmodel.split_command(cmd, cap.get("path"))
        row = self.rows.get(cap["name"])
        if row:
            row.set_busy("Running the uninstaller…")

        def done(_res):
            if row:
                row.set_busy("")
            self.after_uninstaller(cap)

        def failed(msg):
            if row:
                row.set_busy("")
            self._error("Uninstaller", msg)

        ui.run_async(run_and_wait, cap["name"], cap.get("path"), argv,
                     on_done=done, on_error=failed)
        return True

    def after_uninstaller(self, cap):
        name = capsule_display_name(cap)
        if programs_remaining(cap):
            self._read_info(cap, force=True)
            return False
        size = cap.get("size_bytes")
        extra = f" (it still uses {ui.human_size(size)})" if size else ""
        answer = QMessageBox.question(
            self, "Remove leftovers",
            f"{name} has been uninstalled. Remove what is left of it too{extra}? "
            "This deletes its settings and files.",
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
            QMessageBox.StandardButton.Yes)
        if answer == QMessageBox.StandardButton.Yes:
            return self._remove(cap)
        self._read_info(cap, force=True)
        return False

    def open_in_regedit(self, cap):
        try:
            open_regedit(cap["name"], self._info(cap).get("registry_path"))
        except Exception as e:  # noqa: BLE001
            self._error("Could not open the Registry Editor", str(e))

    def uninstall(self, cap):
        name = capsule_display_name(cap)
        answer = QMessageBox.question(
            self, "Uninstall",
            f"Uninstall {name}? This removes the program and its settings.",
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.Cancel,
            QMessageBox.StandardButton.Cancel)
        if answer != QMessageBox.StandardButton.Yes:
            return False
        return self._remove(cap)

    def _remove(self, cap):
        """Remove the whole capsule (no questions)."""
        name = capsule_display_name(cap)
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
