"""Portals Files: the main window (tabs, address bar, command bar, navigation
pane, status bar) and main().

Layout and keys follow Windows 11 File Explorer; the look is the system Qt
style with small touches (see portals.ui). Slow work (copying, searching,
counting folder sizes, reading the Trash) runs in worker threads.
"""
import os
import sys

from PySide6.QtCore import QDir, QFileSystemWatcher, QMimeData, QMimeDatabase, QSize, QStandardPaths, Qt, QTimer, QUrl
from PySide6.QtGui import QAction, QActionGroup, QFont, QIcon, QKeySequence, QPalette
from PySide6.QtWidgets import (QApplication, QFrame, QHBoxLayout, QLabel, QLineEdit, QMainWindow,
                               QMenu, QMessageBox, QSplitter, QStackedWidget, QStatusBar, QTabBar,
                               QToolBar, QToolButton, QVBoxLayout, QWidget, QWidgetAction)

from .. import core, ui
from . import archive, config, drives, ops
from .dialogs import DriveLetterDialog, PropertiesDialog
from .jobs import JobController
from .tab import FolderTab, icon_for_location
from .widgets import (THISPC, TRASH, AddressBar, NavPane, drive_icon, icon, is_special,
                      local_paths, set_button_icon)

APP_NAME = "Files"
DESKTOP_ID = "portals-files"
USAGE = """usage: portals files [PATH ...]

Open the Files window. Each PATH (folder, file, file:// URL or Windows path
such as "C:\\Users" or "%APPDATA%") opens in its own tab; for a file, its
folder is shown with the file selected.
"""

SORT_COLUMNS = [(0, "Name"), (3, "Date modified"), (2, "Type"), (1, "Size")]
VIEW_MODES = [("large", "Large icons", "view-list-icons"), ("small", "Small icons", "view-list-text"),
              ("list", "List", "view-list-text"), ("details", "Details", "view-list-details")]
SPECIAL_NAMES = {"this pc": THISPC, "thispc:": THISPC, "computer": THISPC, "thispc": THISPC,
                 "trash": TRASH, "trash:": TRASH, "trash:/": TRASH, "trash:///": TRASH,
                 "recycle bin": TRASH}


# --------------------------------------------- dialogs (tests replace these) ---

def show_error(parent, title, text):
    QMessageBox.warning(parent, title, text)


def ask_yes_no(parent, title, text, yes="Yes", no="No"):
    box = QMessageBox(parent)
    box.setIcon(QMessageBox.Icon.Question)
    box.setWindowTitle(title)
    box.setText(text)
    yes_btn = box.addButton(yes, QMessageBox.ButtonRole.AcceptRole)
    box.addButton(no, QMessageBox.ButtonRole.RejectRole)
    box.setDefaultButton(yes_btn)
    box.exec()
    return box.clickedButton() is yes_btn


def ask_drive_letter(parent, drive, letters):
    """The new letter for drive, or None when cancelled."""
    dlg = DriveLetterDialog(drive, letters, parent)
    return dlg.letter() if dlg.exec() == DriveLetterDialog.DialogCode.Accepted else None


def _bold(action):
    f = QFont(action.font())
    f.setBold(True)
    action.setFont(f)
    return action


# ------------------------------------------------------------------ window ---

class FilesWindow(QMainWindow):
    def __init__(self, paths=None):
        super().__init__()
        self.conf = config.load()
        self.jobs = []
        self.tabs = []
        self.home = QDir.homePath()
        self._capsules = []
        self._extended = False
        self.setWindowTitle(APP_NAME)
        self.resize(*self.conf["window"])

        self._save_timer = QTimer(self)
        self._save_timer.setSingleShot(True)
        self._save_timer.setInterval(600)
        self._save_timer.timeout.connect(self.save_conf)
        self.drive_table = drives.DriveTable(self.conf["drives"])
        self.refresh_drives()

        self._load_places()
        self._load_capsules()
        self._build_actions()
        self._build_ui()

        self._drive_timer = QTimer(self)
        self._drive_timer.setInterval(4000)
        self._drive_timer.timeout.connect(self._poll_drives)
        self._drive_timer.start()
        self._watch = QFileSystemWatcher(self)
        root = core.capsules_root()
        if os.path.isdir(root):
            self._watch.addPath(root)
        self._watch.directoryChanged.connect(lambda _p: QTimer.singleShot(500, self.reload_capsules))
        QApplication.clipboard().dataChanged.connect(self.update_actions)

        opened = False
        for p in paths or []:
            opened = self.open_argument(p) or opened
        if not opened:
            self.new_tab(self.home)
        self.current_tab().focus_view()

    # ------------------------------------------------------------ places ---
    def _load_places(self):
        SL = QStandardPaths.StandardLocation
        self.places = []
        for label, loc, names in (("Desktop", SL.DesktopLocation, ("user-desktop",)),
                                  ("Downloads", SL.DownloadLocation, ("folder-download",)),
                                  ("Documents", SL.DocumentsLocation, ("folder-documents",)),
                                  ("Pictures", SL.PicturesLocation, ("folder-pictures",)),
                                  ("Music", SL.MusicLocation, ("folder-music",)),
                                  ("Videos", SL.MoviesLocation, ("folder-videos",))):
            path = QStandardPaths.writableLocation(loc)
            if path and os.path.normpath(path) != os.path.normpath(self.home):
                # A new account may not have these yet; create them like Windows does.
                try:
                    os.makedirs(path, exist_ok=True)
                except OSError:
                    pass
                self.places.append((label, os.path.normpath(path), icon(*names, "folder")))

    def _load_capsules(self):
        try:
            caps = core.list_capsules()
        except Exception:  # noqa: BLE001 - a broken capsule must not stop the window
            caps = []
        out = []
        for c in caps:
            titles = [a.get("title") for a in c.get("apps") or [] if a.get("title")]
            label = titles[0] if titles else c.get("name", "")
            drive = os.path.join(c["path"], "drive_c")
            if not os.path.isdir(drive):
                drive = c["path"]
            tip = "C: drive" + (f" · runtime {c['bundle']}" if c.get("bundle") else "")
            out.append((label, os.path.normpath(drive), tip))
        out.sort(key=lambda t: t[0].lower())
        self._capsules = out

    def reload_capsules(self):
        self._load_capsules()
        self.rebuild_nav()

    def capsule_entries(self):
        return list(self._capsules)

    def refresh_drives(self):
        """Re-read the mount table; True when the drives changed."""
        try:
            changed = self.drive_table.refresh()
        except Exception:  # noqa: BLE001 - an odd mount table must not stop the window
            changed = False
        if changed:
            self.save_conf_later()
        return changed

    def drive_list(self, refresh=True):
        if refresh:
            self.refresh_drives()
        out = []
        for d in self.drive_table.drives:
            d = dict(d)
            d["tip"] = (self.display_path(d["root"]) + ("" if d["root"] == "/" else
                        f"  ·  {d['root']}")) if self.windows_paths() else d["root"]
            out.append(d)
        return out

    def is_drive_root(self, path):
        return path != "/" and self.drive_table.by_root(path) is not None

    def _poll_drives(self):
        if self.refresh_drives():
            self.drives_changed()

    def drives_changed(self):
        """Letters or drives changed: update the pane, This PC pages, addresses."""
        self.rebuild_nav(refresh=False)
        for t in self.tabs:
            if t.location == THISPC:
                t.pc.rebuild(self.drive_list(refresh=False), self.capsule_entries())
            elif t.current_dir() and not os.path.isdir(t.current_dir()):
                t.navigate(THISPC)
            self._tab_changed(t)

    def rebuild_nav(self, refresh=True):
        self.nav.rebuild(self.home, self.places, self._capsules, self.drive_list(refresh))
        tab = self.current_tab()
        if tab:
            self.nav.select_location(tab.location)

    def place_icon(self, path):
        if path == self.home:
            return icon("user-home", "folder")
        for _label, p, ic in self.places:
            if p == path:
                return ic
        for _label, p, _tip in self._capsules:
            if p == path:
                return icon("drive-harddisk", "folder")
        d = self.drive_table.by_root(path)
        if d is not None:
            return drive_icon(d)
        return icon("folder")

    def display_name(self, path):
        if path == self.home:
            return "Home"
        for label, p, _ic in self.places:
            if p == path:
                return label
        for label, p, _tip in self._capsules:
            if p == path:
                return f"{label} (C:)"
        d = self.drive_table.by_root(path)
        if d is not None:
            return d["label"]
        return os.path.basename(path.rstrip("/")) or path

    # ------------------------------------------------------ path display ---
    def windows_paths(self):
        return bool(self.conf.get("windows_paths", True))

    def windows_path(self, path):
        """Linux path -> "C:\\home\\neil" (or the path itself when no drive holds it)."""
        return drives.to_windows(path, self.drive_table) or path

    def display_path(self, path):
        """How a folder path is shown and copied: Windows form when the setting is on."""
        if not path or is_special(path):
            return path
        return self.windows_path(path) if self.windows_paths() else path

    def linux_path(self, text):
        """Typed text (Windows or Linux form, ~, $VARS, file:// URL) -> absolute
        normalised Linux path, or None for an unknown drive letter."""
        text = text.strip()
        if text.startswith("file:"):
            return os.path.normpath(QUrl(text).toLocalFile())
        if drives.looks_windows(text):
            return drives.to_linux(text, self.drive_table, self.home)
        text = os.path.expandvars(os.path.expanduser(text))
        if not os.path.isabs(text):
            tab = self.current_tab() if self.tabs else None
            base = (tab.current_dir() if tab else None) or self.home
            text = os.path.join(base, text)
        text = os.path.normpath(text)
        if text.startswith("//"):
            text = "/" + text.lstrip("/")
        return text

    def segments(self, tab):
        loc = tab.location
        if loc == THISPC:
            segs = [("This PC", THISPC)]
        elif loc == TRASH:
            segs = [("Trash", TRASH)]
        else:
            base, rel = None, ""
            for label, p, _tip in self._capsules:
                if loc == p or loc.startswith(p + "/"):
                    base = [("This PC", THISPC)]
                    if os.path.basename(p) == "drive_c":
                        base += [(label, os.path.dirname(p)), ("C:", p)]
                    else:
                        base += [(f"{label} (C:)", p)]
                    rel = os.path.relpath(loc, p)
                    break
            if base is None and (loc == self.home or loc.startswith(self.home + "/")):
                base, rel = [("Home", self.home)], os.path.relpath(loc, self.home)
            if base is None:
                drive, rel = self.drive_table.for_path(loc)
                if drive is None:
                    base, rel = [("This PC", THISPC), ("/", "/")], loc.lstrip("/")
                else:
                    base = [("This PC", THISPC), (drive["label"], drive["root"])]
            segs = base
            acc = base[-1][1]
            for part in ([] if rel in (".", "") else rel.split("/")):
                acc = os.path.join(acc, part)
                segs.append((part, acc))
        if tab.searching:
            segs.append((f"Search results in {self.display_name(loc)}", None))
        return segs

    # ---------------------------------------------------------- actions ---
    def _act(self, key, text, icon_names=(), shortcut=None, slot=None, checkable=False, tip=None):
        a = QAction(text, self)
        if icon_names:
            a.setIcon(icon(*icon_names))
        if shortcut:
            seqs = shortcut if isinstance(shortcut, (list, tuple)) else [shortcut]
            a.setShortcuts([QKeySequence(s) for s in seqs])
            a.setShortcutContext(Qt.ShortcutContext.WindowShortcut)
        if checkable:
            a.setCheckable(True)
            if slot:
                a.toggled.connect(slot)
        elif slot:
            a.triggered.connect(lambda _=False: slot())
        a.setToolTip(tip or (text + (f" ({QKeySequence(seqs[0]).toString()})" if shortcut else "")))
        self.addAction(a)
        self.actions_[key] = a
        return a

    def _build_actions(self):
        self.actions_ = {}
        A = self._act
        A("back", "Back", ("go-previous",), ["Alt+Left", "Backspace"], lambda: self.current_tab().go_back())
        A("forward", "Forward", ("go-next",), "Alt+Right", lambda: self.current_tab().go_forward())
        A("up", "Up to parent folder", ("go-up",), "Alt+Up", lambda: self.current_tab().go_up())
        A("refresh", "Refresh", ("view-refresh",), ["F5", "Ctrl+R"], self.refresh)
        A("address", "Edit address", (), ["Ctrl+L", "Alt+D", "F4"], self.focus_address)
        A("search", "Search", (), ["Ctrl+F", "Ctrl+E", "F3"], self.focus_search)
        A("new_tab", "New tab", ("tab-new",), "Ctrl+T", lambda: self.new_tab(self.home))
        A("close_tab", "Close tab", ("tab-close", "window-close"), "Ctrl+W",
          lambda: self.close_tab(self.tabbar.currentIndex()))
        A("next_tab", "Next tab", (), "Ctrl+Tab", lambda: self._cycle_tab(1))
        A("prev_tab", "Previous tab", (), "Ctrl+Shift+Tab", lambda: self._cycle_tab(-1))
        A("new_window", "New window", ("window-new",), "Ctrl+N", self.new_window)
        A("new_folder", "Folder", ("folder-new",), "Ctrl+Shift+N", self.new_folder)
        A("new_text", "Text document", ("text-x-generic", "document-new"), None, self.new_text_document)
        A("cut", "Cut", ("edit-cut",), "Ctrl+X", lambda: self.copy_to_clipboard(cut=True))
        A("copy", "Copy", ("edit-copy",), "Ctrl+C", lambda: self.copy_to_clipboard(cut=False))
        A("paste", "Paste", ("edit-paste",), "Ctrl+V", self.paste)
        A("rename", "Rename", ("edit-rename", "edit-select-text"), "F2", self.rename)
        A("delete", "Delete", ("edit-delete",), "Delete", lambda: self.delete_selected(False))
        A("delete_perm", "Delete permanently", ("edit-delete-shred", "edit-delete"), "Shift+Delete",
          lambda: self.delete_selected(True))
        A("select_all", "Select all", ("edit-select-all",), "Ctrl+A",
          lambda: self.current_tab().select_all())
        A("select_none", "Select none", (), None,
          lambda: self.current_tab().current_view().clearSelection())
        A("properties", "Properties", ("document-properties",), "Alt+Return", self.properties)
        A("terminal", "Open in Terminal", ("utilities-terminal",), "Ctrl+Alt+T", self.open_terminal)
        A("copy_path", "Copy as path", ("edit-copy-path", "edit-copy"), "Ctrl+Shift+C", self.copy_as_path)
        A("copy_linux_path", "Copy as Linux path", ("edit-copy-path", "edit-copy"), None,
          lambda: self.copy_as_path(linux=True))
        A("windows_paths", "Windows-style paths", (), None, self.set_windows_paths,
          checkable=True, tip="Show and copy paths as C:\\home\\you (Linux folders inside)")
        self.actions_["windows_paths"].setChecked(self.windows_paths())
        A("hidden", "Hidden items", ("view-hidden",), "Ctrl+H", self.set_show_hidden, checkable=True)
        self.actions_["hidden"].setChecked(self.conf["show_hidden"])
        A("restore", "Restore", ("edit-undo", "view-refresh"), None, self.restore_selected)
        A("empty_trash", "Empty Trash", ("trash-empty", "edit-delete"), None, self.empty_trash)
        self.view_group = QActionGroup(self)
        for key, label, ic in VIEW_MODES:
            sc = {"large": "Ctrl+Shift+2", "small": "Ctrl+Shift+3", "list": "Ctrl+Shift+5",
                  "details": "Ctrl+Shift+6"}[key]
            a = A("view_" + key, label, (ic,), sc, lambda k=key: self.set_view(k))
            a.setCheckable(True)
            self.view_group.addAction(a)
        self.actions_["view_" + self.conf["view"]].setChecked(True)

    # --------------------------------------------------------------- UI ---
    def _tool_button(self, key, size=34):
        b = QToolButton()
        b.setAutoRaise(True)
        b.setDefaultAction(self.actions_[key])
        b.setIconSize(QSize(18, 18))
        a = self.actions_[key]
        set_button_icon(b, a.icon(), a.text())
        if a.icon().isNull():
            b.setFixedHeight(size - 2)
        else:
            b.setFixedSize(size, size - 2)
        b.setToolTip(a.toolTip())
        return b

    def _build_ui(self):
        central = QWidget()
        outer = QVBoxLayout(central)
        outer.setContentsMargins(0, 0, 0, 0)
        outer.setSpacing(0)

        # tabs
        tabrow = QHBoxLayout()
        tabrow.setContentsMargins(6, 6, 6, 0)
        tabrow.setSpacing(2)
        self.tabbar = QTabBar()
        self.tabbar.setDocumentMode(True)
        self.tabbar.setTabsClosable(True)
        self.tabbar.setMovable(True)
        self.tabbar.setExpanding(False)
        self.tabbar.setElideMode(Qt.TextElideMode.ElideRight)
        self.tabbar.setUsesScrollButtons(True)
        self.tabbar.setStyleSheet("QTabBar::tab { min-width: 150px; max-width: 240px; "
                                  "padding: 6px 8px; }")
        self.tabbar.currentChanged.connect(self._tab_switched)
        self.tabbar.tabCloseRequested.connect(self.close_tab)
        self.tabbar.tabMoved.connect(lambda a, b: self.tabs.insert(b, self.tabs.pop(a)))
        tabrow.addWidget(self.tabbar)
        plus = QToolButton()
        plus.setAutoRaise(True)
        plus.setDefaultAction(self.actions_["new_tab"])
        plus.setText("+")
        plus.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonTextOnly)
        plus.setFixedSize(30, 28)
        tabrow.addWidget(plus)
        tabrow.addStretch(1)
        outer.addLayout(tabrow)

        # address row
        addr = QHBoxLayout()
        addr.setContentsMargins(8, 6, 8, 6)
        addr.setSpacing(4)
        for key in ("back", "forward", "up", "refresh"):
            addr.addWidget(self._tool_button(key))
        addr.addSpacing(4)
        self.address = AddressBar()
        self.address.navigate.connect(self.go_typed)
        addr.addWidget(self.address, 1)
        addr.addSpacing(4)
        self.search_box = QLineEdit()
        self.search_box.setFixedHeight(32)
        self.search_box.setMinimumWidth(240)
        self.search_box.setMaximumWidth(300)
        self.search_box.setClearButtonEnabled(True)
        self.search_box.setAccessibleName("Search")
        sic = icon("system-search", "edit-find")
        if not sic.isNull():
            self.search_box.addAction(sic, QLineEdit.ActionPosition.LeadingPosition)
        self.search_box.textEdited.connect(self._search_edited)
        self.search_box.returnPressed.connect(self._search_now)
        self.search_box.installEventFilter(self)
        self._search_timer = QTimer(self)
        self._search_timer.setSingleShot(True)
        self._search_timer.setInterval(300)
        self._search_timer.timeout.connect(self._search_now)
        addr.addWidget(self.search_box)
        outer.addLayout(addr)

        # command bar
        bar = QToolBar("Command bar")
        bar.setMovable(False)
        bar.setFloatable(False)
        bar.setIconSize(QSize(18, 18))
        bar.setContentsMargins(4, 0, 4, 0)
        bar.setStyleSheet("QToolBar { border: none; spacing: 2px; padding: 2px 6px; }"
                          "QToolButton { padding: 4px 6px; }")
        self.commandbar = bar
        self.new_btn = self._menu_button("New", ("list-add", "document-new"), self._new_menu())
        bar.addWidget(self.new_btn)
        bar.addSeparator()
        self.cmd_buttons = {}
        for key in ("cut", "copy", "paste", "rename", "delete"):
            b = self._tool_button(key, 36)
            self.cmd_buttons[key] = b
            bar.addWidget(b)
        bar.addSeparator()
        self.sort_menu = QMenu(self)
        self.sort_menu.aboutToShow.connect(self._fill_sort_menu)
        self.sort_btn = self._menu_button("Sort", ("view-sort", "view-sort-ascending"), self.sort_menu)
        bar.addWidget(self.sort_btn)
        self.view_menu = self._make_view_menu()
        self.view_btn = self._menu_button("View", ("view-list-details", "view-grid"), self.view_menu)
        bar.addWidget(self.view_btn)
        self.trash_sep = bar.addSeparator()
        self.restore_btn = self._action_button("restore")
        self.empty_btn = self._action_button("empty_trash")
        self.trash_actions = [bar.addWidget(self.restore_btn), bar.addWidget(self.empty_btn)]
        bar.addSeparator()
        more = QMenu(self)
        for key in ("select_all", "select_none"):
            more.addAction(self.actions_[key])
        more.addSeparator()
        more.addAction(self.actions_["hidden"])
        more.addAction(self.actions_["windows_paths"])
        more.addSeparator()
        for key in ("copy_path", "terminal", "new_window", "properties"):
            more.addAction(self.actions_[key])
        self.more_menu = more
        self.more_btn = QToolButton()
        self.more_btn.setAutoRaise(True)
        self.more_btn.setMenu(more)
        self.more_btn.setPopupMode(QToolButton.ToolButtonPopupMode.InstantPopup)
        self.more_btn.setStyleSheet("QToolButton::menu-indicator { image: none; width: 0; }")
        set_button_icon(self.more_btn, icon("overflow-menu", "view-more-horizontal", "view-more"),
                        "See more")
        if self.more_btn.icon().isNull():
            self.more_btn.setText("…")
        self.more_btn.setFixedSize(36, 32)
        bar.addWidget(self.more_btn)
        outer.addWidget(bar)
        line = QFrame()
        line.setFrameShape(QFrame.Shape.HLine)
        line.setFrameShadow(QFrame.Shadow.Plain)
        line.setFixedHeight(1)
        mid = ui.app_palette().color(QPalette.ColorRole.Mid)
        line.setStyleSheet(f"color: {mid.name()}; background: {mid.name()}; border: none;")
        outer.addWidget(line)

        # navigation pane + tab pages
        self.splitter = QSplitter()
        self.splitter.setChildrenCollapsible(False)
        self.nav = NavPane()
        self.nav.setMinimumWidth(150)
        self.nav.location_clicked.connect(lambda loc: self.current_tab().navigate(loc))
        self.nav.dropped.connect(lambda paths, target, action: self.transfer(
            paths, target, move=action == Qt.DropAction.MoveAction))
        self.nav.eject_requested.connect(self.eject_drive)
        self.nav.context_requested.connect(self.show_location_menu)
        self.splitter.addWidget(self.nav)
        self.stack = QStackedWidget()
        self.splitter.addWidget(self.stack)
        self.splitter.setStretchFactor(1, 1)
        self.splitter.setSizes([self.conf["nav_width"], max(400, self.width() - self.conf["nav_width"])])
        self.splitter.splitterMoved.connect(lambda *_: self._nav_resized())
        outer.addWidget(self.splitter, 1)
        self.setCentralWidget(central)
        self.rebuild_nav()

        # status bar
        sb = QStatusBar()
        sb.setSizeGripEnabled(False)
        self.status_label = QLabel()
        self.status_label.setContentsMargins(8, 0, 0, 0)
        sb.addWidget(self.status_label, 1)
        for key in ("view_details", "view_large"):
            b = QToolButton()
            b.setAutoRaise(True)
            b.setDefaultAction(self.actions_[key])
            set_button_icon(b, self.actions_[key].icon(), self.actions_[key].text())
            b.setFixedSize(28, 24)
            sb.addPermanentWidget(b)
        self.setStatusBar(sb)

    def _menu_button(self, text, icon_names, menu):
        b = QToolButton()
        b.setText(text)
        b.setAccessibleName(text)
        ic = icon(*icon_names)
        if not ic.isNull():
            b.setIcon(ic)
            b.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonTextBesideIcon)
        else:
            b.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonTextOnly)
        b.setAutoRaise(True)
        b.setIconSize(QSize(18, 18))
        b.setMenu(menu)
        b.setPopupMode(QToolButton.ToolButtonPopupMode.InstantPopup)
        b.setFixedHeight(32)
        return b

    def _action_button(self, key):
        b = QToolButton()
        b.setAutoRaise(True)
        b.setDefaultAction(self.actions_[key])
        b.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonTextBesideIcon)
        b.setIconSize(QSize(18, 18))
        b.setFixedHeight(32)
        return b

    def _new_menu(self):
        m = QMenu(self)
        m.addAction(self.actions_["new_folder"])
        m.addAction(self.actions_["new_text"])
        return m

    def _make_view_menu(self):
        m = QMenu(self)
        for key, _label, _ic in VIEW_MODES:
            m.addAction(self.actions_["view_" + key])
        m.addSeparator()
        show = ui.submenu(m, "Show")
        show.addAction(self.actions_["hidden"])
        show.addAction(self.actions_["windows_paths"])
        return m

    def _fill_sort_menu(self, menu=None):
        m = menu or self.sort_menu
        m.clear()
        tab = self.current_tab()
        header = tab.details.header()
        cur, order = header.sortIndicatorSection(), header.sortIndicatorOrder()
        group = QActionGroup(m)
        for col, label in SORT_COLUMNS:
            a = m.addAction(label)
            a.setCheckable(True)
            a.setChecked(col == cur)
            group.addAction(a)
            a.triggered.connect(lambda _=False, c=col: self.sort_by(c, None))
        m.addSeparator()
        og = QActionGroup(m)
        for o, label in ((Qt.SortOrder.AscendingOrder, "Ascending"),
                         (Qt.SortOrder.DescendingOrder, "Descending")):
            a = m.addAction(label)
            a.setCheckable(True)
            a.setChecked(o == order)
            og.addAction(a)
            a.triggered.connect(lambda _=False, oo=o: self.sort_by(None, oo))
        for a in m.actions():
            a.setEnabled(tab.mode == "folder")

    def sort_by(self, column=None, order=None):
        tab = self.current_tab()
        header = tab.details.header()
        col = header.sortIndicatorSection() if column is None else column
        if order is None:
            order = header.sortIndicatorOrder() if column is None else (
                Qt.SortOrder.DescendingOrder if column in (1, 3) else Qt.SortOrder.AscendingOrder)
        tab.details.sortByColumn(col, order)

    # ------------------------------------------------------------- tabs ---
    def current_tab(self):
        i = self.tabbar.currentIndex()
        return self.tabs[i] if 0 <= i < len(self.tabs) else None

    def new_tab(self, loc=None, activate=True):
        tab = FolderTab(self, loc or self.home)
        tab.changed.connect(lambda t=tab: self._tab_changed(t))
        tab.status_changed.connect(lambda t=tab: self._update_status(t))
        self.stack.addWidget(tab)
        self.tabs.append(tab)
        i = self.tabbar.addTab(tab.title())
        self._tab_changed(tab)
        if activate:
            self.tabbar.setCurrentIndex(i)
            tab.focus_view()
        return tab

    def close_tab(self, index):
        if not 0 <= index < len(self.tabs):
            return
        if len(self.tabs) == 1:
            self.close()
            return
        tab = self.tabs.pop(index)
        tab.shutdown()
        self.tabbar.removeTab(index)
        self.stack.removeWidget(tab)
        tab.deleteLater()
        self._tab_switched(self.tabbar.currentIndex())

    def _cycle_tab(self, step):
        n = self.tabbar.count()
        if n:
            self.tabbar.setCurrentIndex((self.tabbar.currentIndex() + step) % n)

    def _tab_switched(self, index):
        tab = self.current_tab()
        if tab is None:
            return
        self.stack.setCurrentWidget(tab)
        self._sync_view_actions(tab)
        self._tab_changed(tab)

    def _tab_changed(self, tab):
        if tab not in self.tabs:
            return
        i = self.tabs.index(tab)
        self.tabbar.setTabText(i, tab.title())
        self.tabbar.setTabIcon(i, icon_for_location(self, tab.location))
        self.tabbar.setTabToolTip(i, self.display_path(tab.location)
                                  if not is_special(tab.location) else tab.title())
        if tab is not self.current_tab():
            return
        self.setWindowTitle(f"{tab.title()} - {APP_NAME}")
        self.address.set_location(self.segments(tab),
                                  self.display_path(tab.location)
                                  if not is_special(tab.location) else tab.title(),
                                  icon_for_location(self, tab.location))
        self.nav.select_location(tab.location)
        if self.search_box.text() != tab.search_text and not self.search_box.hasFocus():
            self.search_box.setText(tab.search_text)
        where = self.display_name(tab.location) if not is_special(tab.location) else tab.title()
        self.search_box.setPlaceholderText(f"Search {where}")
        self.search_box.setEnabled(tab.mode in ("folder", "search"))
        self._update_status(tab)

    def _sync_view_actions(self, tab):
        self.actions_["view_" + tab.view_mode].setChecked(True)

    # --------------------------------------------------------- location ---
    def resolve(self, loc):
        """Location string -> normalised folder path / THISPC / TRASH, or None."""
        if not loc:
            return None
        text = loc.strip()
        if text.lower() in SPECIAL_NAMES:
            return SPECIAL_NAMES[text.lower()]
        if text in (THISPC, TRASH):
            return text
        path = self.linux_path(text)
        return path if path and os.path.isdir(path) else None

    def go_typed(self, text):
        tab = self.current_tab()
        loc = self.resolve(text)
        if loc is not None:
            tab.navigate(loc)
            tab.focus_view()
            return True
        path = self.linux_path(text)
        if path and os.path.isfile(path):
            tab.navigate(os.path.dirname(path))
            tab.select_paths([path])
            tab.focus_view()
            return True
        show_error(self, APP_NAME, f"Files can't find “{text}”. Check the spelling and try again.")
        return False

    def open_argument(self, arg):
        path = self.linux_path(arg) or ""
        if os.path.isdir(path):
            self.new_tab(path)
            return True
        if os.path.isfile(path):
            tab = self.new_tab(os.path.dirname(path))
            tab.select_paths([path])
            return True
        loc = self.resolve(arg)
        if loc:
            self.new_tab(loc)
            return True
        return False

    def focus_address(self):
        self.address.start_edit()

    def focus_search(self):
        if self.search_box.isEnabled():
            self.search_box.setFocus(Qt.FocusReason.ShortcutFocusReason)
            self.search_box.selectAll()

    def refresh(self):
        self.current_tab().refresh()
        self.rebuild_nav()

    def new_window(self):
        tab = self.current_tab()
        w = FilesWindow([tab.current_dir() or self.home])
        w.show()
        _windows.append(w)

    # ----------------------------------------------------------- search ---
    def _search_edited(self, text):
        self._search_timer.start()

    def _search_now(self):
        self._search_timer.stop()
        tab = self.current_tab()
        text = self.search_box.text().strip()
        if text:
            if tab.mode in ("folder", "search"):
                tab.start_search(text)
        elif tab.searching:
            tab.stop_search()

    def cancel_search(self):
        self._search_timer.stop()
        self.search_box.clear()
        tab = self.current_tab()
        if tab.searching:
            tab.stop_search()
        tab.focus_view()

    def eventFilter(self, obj, ev):
        if obj is self.search_box and ev.type() == ev.Type.KeyPress:
            if ev.key() == Qt.Key.Key_Escape:
                self.cancel_search()
                return True
            if ev.key() == Qt.Key.Key_Down and self.current_tab().searching:
                self.current_tab().results.setFocus()
                return True
        return super().eventFilter(obj, ev)

    # ----------------------------------------------------------- status ---
    def _update_status(self, tab):
        if tab is not self.current_tab():
            return
        n = tab.item_count()
        parts = [f"{n:,} item" + ("s" if n != 1 else "")]
        if tab.searching and not tab.search_done:
            parts = [f"Searching… {n:,} found"]
        sel = tab.selected_paths()
        if sel:
            s = f"{len(sel):,} item" + ("s" if len(sel) != 1 else "") + " selected"
            size = tab.selection_size()
            if size is not None:
                s += f"  {ui.human_size(size)}"
            parts.append(s)
            if tab.mode == "search" and len(sel) == 1:
                parts.append("Location: " + self.display_path(os.path.dirname(sel[0])))
        self.status_label.setText("     |     ".join(parts))
        self.update_actions()

    def update_actions(self):
        tab = self.current_tab()
        if tab is None:
            return
        mode = tab.mode
        sel = tab.selected_paths()
        folder = mode == "folder"
        A = self.actions_
        A["back"].setEnabled(bool(tab.back_stack) or tab.searching)
        A["forward"].setEnabled(bool(tab.fwd_stack))
        A["up"].setEnabled(tab.parent_location() is not None)
        A["cut"].setEnabled(bool(sel) and mode in ("folder", "search"))
        A["copy"].setEnabled(bool(sel) and mode in ("folder", "search"))
        A["copy_path"].setEnabled(bool(sel) or tab.current_dir() is not None)
        A["copy_linux_path"].setEnabled(A["copy_path"].isEnabled())
        A["paste"].setEnabled(folder and bool(self.clipboard_paths()[0]))
        A["rename"].setEnabled(folder and len(sel) == 1)
        A["delete"].setEnabled(bool(sel) and mode in ("folder", "search", "trash"))
        A["delete_perm"].setEnabled(bool(sel) and mode in ("folder", "search", "trash"))
        for k in ("new_folder", "new_text"):
            A[k].setEnabled(folder)
        self.new_btn.setEnabled(folder)
        self.sort_btn.setEnabled(folder)
        A["terminal"].setEnabled(tab.current_dir() is not None)
        A["properties"].setEnabled(bool(sel) or tab.current_dir() is not None)
        A["restore"].setEnabled(mode == "trash" and bool(sel))
        A["empty_trash"].setEnabled(mode == "trash" and tab.trash_model.rowCount() > 0)
        A["select_all"].setEnabled(mode in ("folder", "search", "trash"))
        for a in self.trash_actions + [self.trash_sep]:
            a.setVisible(mode == "trash")

    # ----------------------------------------------------------- config ---
    def save_conf_later(self):
        self._save_timer.start()

    def save_conf(self):
        self._save_timer.stop()
        config.save(self.conf)

    def _nav_resized(self):
        self.conf["nav_width"] = self.splitter.sizes()[0]
        self.save_conf_later()

    def set_view(self, mode):
        self.conf["view"] = mode
        for t in self.tabs:
            t.set_view(mode)
        self.actions_["view_" + mode].setChecked(True)
        self.save_conf_later()
        self.update_actions()

    def set_show_hidden(self, on):
        if self.conf["show_hidden"] == bool(on):
            return
        self.conf["show_hidden"] = bool(on)
        for t in self.tabs:
            t.apply_hidden()
        self.save_conf_later()

    def set_windows_paths(self, on):
        if self.conf.get("windows_paths", True) == bool(on):
            return
        self.conf["windows_paths"] = bool(on)
        for t in self.tabs:
            self._tab_changed(t)
        self.rebuild_nav(refresh=False)
        self.save_conf_later()

    def closeEvent(self, ev):
        if self.jobs:
            if not ask_yes_no(self, APP_NAME, "Files is still working on a file operation.\n"
                              "Stop it and close the window?", "Stop and close", "Keep open"):
                ev.ignore()
                return
            for j in list(self.jobs):
                j.op.cancel()
                j.thread.wait(3000)
        for t in self.tabs:
            t.shutdown()
        if not self.isMaximized():
            self.conf["window"] = [self.width(), self.height()]
        self.conf["nav_width"] = self.splitter.sizes()[0] or self.conf["nav_width"]
        self.save_conf()
        super().closeEvent(ev)

    # --------------------------------------------------------- clipboard ---
    def make_mime(self, paths, cut=False):
        mime = QMimeData()
        urls = [QUrl.fromLocalFile(p) for p in paths]
        mime.setUrls(urls)
        mime.setText("\n".join(paths))
        gnome = ("cut" if cut else "copy") + "\n" + "\n".join(
            u.toString(QUrl.ComponentFormattingOption.FullyEncoded) for u in urls)
        mime.setData("x-special/gnome-copied-files", gnome.encode())
        mime.setData("application/x-kde-cutselection", b"1" if cut else b"0")
        return mime

    def clipboard_paths(self):
        mime = QApplication.clipboard().mimeData()
        paths = local_paths(mime)
        if not paths:
            return [], False
        cut = bytes(mime.data("application/x-kde-cutselection")).strip() == b"1" or \
            bytes(mime.data("x-special/gnome-copied-files")).startswith(b"cut")
        return paths, cut

    def copy_to_clipboard(self, cut=False):
        paths = self.current_tab().selected_paths()
        if paths and self.current_tab().mode in ("folder", "search"):
            QApplication.clipboard().setMimeData(self.make_mime(paths, cut))
            self.status_label.setText(f"{len(paths)} item{'s' if len(paths) != 1 else ''} "
                                      f"{'cut' if cut else 'copied'}")

    def path_text(self, paths, linux=False):
        """Text for "Copy as path": "C:\\home\\neil\\a.txt" (quoted, one per line)
        with Windows-style paths, else the plain Linux paths."""
        if linux or not self.windows_paths():
            return "\n".join(paths)
        return "\n".join(drives.quote(self.windows_path(p)) for p in paths)

    def copy_as_path(self, linux=False, paths=None):
        tab = self.current_tab()
        paths = paths or tab.selected_paths() or ([tab.current_dir()] if tab.current_dir() else [])
        if paths:
            QApplication.clipboard().setText(self.path_text(paths, linux))

    def paste(self, target=None):
        tab = self.current_tab()
        dest = target or tab.current_dir()
        paths, cut = self.clipboard_paths()
        if not dest or not paths:
            return
        self.transfer(paths, dest, move=cut, after=(lambda op: QApplication.clipboard().clear())
                      if cut else None)

    # -------------------------------------------------------- file jobs ---
    def transfer(self, paths, dest, move=False, after=None):
        op = ops.FileOperation("move" if move else "copy", paths, dest)

        def done(op):
            self._job_done(op)
            if op.created:
                for t in self.tabs:
                    if t.current_dir() == dest and t.mode == "folder":
                        t.select_paths(op.created)
            if after and not op.cancelled:
                after(op)

        JobController(self, op, done).start()
        return op

    def compress_paths(self, paths):
        """Windows' "Compress to ZIP file": a .zip beside the items, selected when done."""
        op = archive.ArchiveOperation("compress", paths)
        JobController(self, op, self._archive_done).start()
        return op

    def extract_archive(self, path):
        """Windows' "Extract all": into a new folder named after the archive."""
        op = archive.ArchiveOperation("extract", [path])
        JobController(self, op, self._archive_done).start()
        return op

    def _archive_done(self, op):
        self._job_done(op)
        if op.created and not op.cancelled:
            folder = os.path.dirname(op.created[0])
            for t in self.tabs:
                if t.mode == "folder" and t.current_dir() == folder:
                    t.select_paths(op.created)

    def _job_done(self, op):
        if op.errors:
            more = f"\n…and {len(op.errors) - 8} more" if len(op.errors) > 8 else ""
            show_error(self, APP_NAME, "Some items couldn't be processed:\n\n" +
                       "\n".join(op.errors[:8]) + more)
        self.update_actions()

    def delete_selected(self, permanent=False):
        tab = self.current_tab()
        if tab.mode == "trash":
            self.delete_from_trash()
            return
        paths = tab.selected_paths()
        if not paths or tab.mode not in ("folder", "search"):
            return
        if permanent:
            what = f"“{os.path.basename(paths[0])}”" if len(paths) == 1 else f"these {len(paths)} items"
            if not ask_yes_no(self, "Delete permanently",
                              f"Are you sure you want to permanently delete {what}?\n"
                              "This can't be undone.", "Delete", "Cancel"):
                return
        op = ops.FileOperation("delete" if permanent else "trash", paths)

        def done(op):
            self._job_done(op)
            if tab in self.tabs and tab.searching:
                tab.start_search(tab.search_text)

        JobController(self, op, done).start()
        return op

    def check_rename(self, index, new_name):
        old = index.data(Qt.ItemDataRole.UserRole + 1)
        err = ops.validate_name(new_name)
        if err:
            show_error(self, "Rename", err)
            return False
        target = os.path.join(os.path.dirname(old), new_name)
        if os.path.lexists(target) and os.path.normcase(target) != os.path.normcase(old):
            show_error(self, "Rename", f"There is already an item named “{new_name}” here.")
            return False
        return True

    def rename(self):
        self.current_tab().rename_selected()

    def _new_item(self, name, is_dir):
        tab = self.current_tab()
        d = tab.current_dir()
        if tab.mode != "folder" or not d:
            return None
        path = os.path.join(d, ops.new_item_name(d, name, is_dir))
        try:
            if is_dir:
                os.mkdir(path)
            else:
                with open(path, "x"):
                    pass
        except OSError as e:
            show_error(self, APP_NAME, f"Couldn't create “{os.path.basename(path)}”: {e.strerror}")
            return None
        tab.select_paths([path], edit=True)
        return path

    def new_folder(self):
        return self._new_item("New folder", True)

    def new_text_document(self):
        return self._new_item("New Text Document.txt", False)

    def open_terminal(self):
        d = self.current_tab().current_dir()
        sel = self.current_tab().selected_paths()
        if len(sel) == 1 and os.path.isdir(sel[0]):
            d = sel[0]
        if d:
            try:
                ops.open_terminal(d)
            except OSError as e:
                show_error(self, APP_NAME, f"Couldn't open a terminal: {e.strerror or e}")

    def properties(self, paths=None):
        tab = self.current_tab()
        paths = paths or tab.selected_paths() or ([tab.current_dir()] if tab.current_dir() else [])
        if not paths:
            return None
        dlg = PropertiesDialog(paths, self, show_path=self.display_path)
        dlg.setAttribute(Qt.WidgetAttribute.WA_DeleteOnClose)
        dlg.show()
        return dlg

    # ------------------------------------------------------------ trash ---
    def restore_selected(self):
        tab = self.current_tab()
        names = tab.selected_trash_names()
        if names:
            ui.run_async(ops.restore_from_trash, names,
                         on_done=lambda errs: self._trash_done(tab, errs))

    def delete_from_trash(self):
        tab = self.current_tab()
        names = tab.selected_trash_names()
        if not names:
            return
        what = "this item" if len(names) == 1 else f"these {len(names)} items"
        if ask_yes_no(self, "Delete permanently",
                      f"Are you sure you want to permanently delete {what}?", "Delete", "Cancel"):
            ui.run_async(ops.delete_from_trash, names,
                         on_done=lambda errs: self._trash_done(tab, errs))

    def empty_trash(self):
        tab = self.current_tab()
        if ask_yes_no(self, "Empty Trash", "Permanently delete everything in the Trash?",
                      "Empty Trash", "Cancel"):
            ui.run_async(ops.empty_trash, on_done=lambda errs: self._trash_done(tab, errs))

    def _trash_done(self, tab, errors):
        if errors:
            show_error(self, APP_NAME, "\n".join(errors[:10]))
        if tab in self.tabs and tab.mode == "trash":
            tab.load_trash()

    # ---------------------------------------------------------- opening ---
    def open_paths(self, paths, tab=None):
        tab = tab or self.current_tab()
        dirs = [p for p in paths if os.path.isdir(p)]
        files = [p for p in paths if not os.path.isdir(p)]
        if dirs:
            tab.navigate(dirs[0])
            for d in dirs[1:]:
                self.new_tab(d, activate=False)
        for f in files:
            if ops.is_installer(f):
                self.install(f)
            elif archive.archive_kind(f):
                if ask_yes_no(self, "Extract all",
                              f"Extract the files in “{os.path.basename(f)}” to a new folder "
                              f"“{archive.stem(f)}” next to it?", "Extract", "Cancel"):
                    self.extract_archive(f)
            else:
                try:
                    ops.open_path(f)
                except OSError as e:
                    show_error(self, APP_NAME, f"Couldn't open “{os.path.basename(f)}”: "
                                               f"{e.strerror or e}")

    def install(self, path):
        name = os.path.basename(path)
        if ask_yes_no(self, "Install with Portals?",
                      f"“{name}” is a Windows program installer.\n\n"
                      "Install it with Portals? It gets its own capsule and a Start menu entry.",
                      "Install", "Cancel"):
            try:
                core.install_file(path)
            except OSError as e:
                show_error(self, APP_NAME, f"Couldn't start the installer: {e.strerror or e}")

    def _fill_open_with(self, menu, path):
        menu.clear()
        mime = QMimeDatabase().mimeTypeForFile(path).name()
        apps = ops.apps_for_mime(mime)
        for _id, desktop, name, ic in apps:
            qi = QIcon(ic) if ic.startswith("/") else QIcon.fromTheme(ic)
            a = menu.addAction(qi, name)
            a.triggered.connect(lambda _=False, d=desktop: ops.launch_with(d, path))
        if not apps:
            menu.addAction("No programs found").setEnabled(False)

    # ---------------------------------------------------- context menus ---
    def show_context_menu(self, tab, view, pos):
        menu = self.build_context_menu(tab, view, pos)
        if menu is not None:
            menu.exec(view.viewport().mapToGlobal(pos))

    def build_context_menu(self, tab, view, pos, extended=None):
        """extended: Shift held (adds "Copy as Linux path"); None = ask Qt."""
        if extended is None:
            extended = bool(QApplication.keyboardModifiers() & Qt.KeyboardModifier.ShiftModifier)
        self._extended = extended
        idx = view.indexAt(pos)
        sm = view.selectionModel()
        if idx.isValid():
            if not sm.isSelected(idx):
                view.setCurrentIndex(idx)
        elif tab.mode != "trash":
            sm.clearSelection()
        paths = tab.selected_paths() if idx.isValid() else []
        self.update_actions()
        if tab.mode == "trash":
            return self._trash_menu(bool(paths))
        if paths:
            return self._item_menu(tab, paths)
        return self._background_menu(tab)

    def _icon_row(self, menu, keys):
        row = QWidget()
        lay = QHBoxLayout(row)
        lay.setContentsMargins(8, 4, 8, 4)
        lay.setSpacing(4)
        for key in keys:
            a = self.actions_[key]
            b = QToolButton()
            b.setAutoRaise(True)
            b.setIconSize(QSize(18, 18))
            b.setFixedSize(36, 32)
            set_button_icon(b, a.icon(), a.text())
            if b.toolButtonStyle() == Qt.ToolButtonStyle.ToolButtonTextOnly:
                b.setFixedSize(b.sizeHint().width() + 6, 32)
            b.setEnabled(a.isEnabled())
            b.clicked.connect(lambda _=False, act=a: (menu.close(), act.trigger()))
            lay.addWidget(b)
        lay.addStretch(1)
        wa = QWidgetAction(menu)
        wa.setDefaultWidget(row)
        menu.addAction(wa)
        menu.addSeparator()

    def _item_menu(self, tab, paths):
        m = QMenu(self)
        self._icon_row(m, ("cut", "copy", "rename", "delete"))
        single = paths[0] if len(paths) == 1 else None
        all_dirs = all(os.path.isdir(p) for p in paths)
        if single and ops.is_installer(single):
            _bold(m.addAction(icon("portals-install", "system-software-install", "run-install"),
                              "Install with Portals")).triggered.connect(
                lambda: self.install(single))
            m.addAction(icon("document-open"), "Open").triggered.connect(
                lambda: ops.open_path(single))
        else:
            _bold(m.addAction(icon("document-open", "folder-open"), "Open")).triggered.connect(
                lambda: self.open_paths(paths, tab))
        if all_dirs:
            m.addAction(icon("tab-new"), "Open in new tab").triggered.connect(
                lambda: [self.new_tab(p) for p in paths])
        if single and not os.path.isdir(single):
            ow = ui.submenu(m, "Open with")
            ow.aboutToShow.connect(lambda menu=ow: self._fill_open_with(menu, single))
            ow.addAction("…")
        if tab.mode == "search":
            m.addAction(icon("folder-open", "folder"), "Open file location").triggered.connect(
                lambda: self._open_location(tab, paths[0]))
        m.addSeparator()
        for key in ("cut", "copy"):
            m.addAction(self.actions_[key])
        if single and os.path.isdir(single) and self.clipboard_paths()[0]:
            m.addAction(icon("edit-paste"), "Paste into folder").triggered.connect(
                lambda: self.paste(single))
        m.addAction(self.actions_["copy_path"])
        if self._extended and self.windows_paths():
            m.addAction(self.actions_["copy_linux_path"])
        m.addSeparator()
        for key in ("rename", "delete"):
            m.addAction(self.actions_[key])
        if single and os.path.isdir(single):
            m.addAction(self.actions_["terminal"])
        m.addSeparator()
        if tab.mode in ("folder", "search"):
            if single and os.path.isfile(single) and archive.archive_kind(single):
                m.addAction(icon("archive-extract", "extract-archive"), "Extract all").triggered.connect(
                    lambda: self.extract_archive(single))
            m.addAction(icon("archive-insert", "application-zip"), "Compress to ZIP file").triggered.connect(
                lambda: self.compress_paths(paths))
            m.addSeparator()
        m.addAction(self.actions_["properties"])
        return m

    def _open_location(self, tab, path):
        self.cancel_search()
        tab.navigate(os.path.dirname(path))
        tab.select_paths([path])

    def _background_menu(self, tab):
        m = QMenu(self)
        view = ui.submenu(m, icon("view-list-details", "view-grid"), "View")
        for key, _label, _ic in VIEW_MODES:
            view.addAction(self.actions_["view_" + key])
        sort = ui.submenu(m, icon("view-sort", "view-sort-ascending"), "Sort by")
        sort.aboutToShow.connect(lambda s=sort: self._fill_sort_menu(s))
        self._fill_sort_menu(sort)
        m.addAction(self.actions_["refresh"])
        m.addSeparator()
        m.addAction(self.actions_["paste"])
        m.addSeparator()
        new = ui.submenu(m, icon("list-add", "document-new"), "New")
        new.addAction(self.actions_["new_folder"])
        new.addAction(self.actions_["new_text"])
        m.addSeparator()
        m.addAction(self.actions_["hidden"])
        m.addAction(self.actions_["terminal"])
        if self._extended:
            m.addAction(self.actions_["copy_path"])
            if self.windows_paths():
                m.addAction(self.actions_["copy_linux_path"])
        m.addSeparator()
        m.addAction(self.actions_["properties"])
        return m

    # ------------------------------------------------------------ drives ---
    def show_location_menu(self, loc, global_pos):
        menu = self.build_location_menu(loc)
        if menu is not None:
            menu.exec(global_pos)

    def build_location_menu(self, loc, extended=None):
        """Right-click menu of a place, drive or capsule (navigation pane, This PC)."""
        if extended is None:
            extended = bool(QApplication.keyboardModifiers() & Qt.KeyboardModifier.ShiftModifier)
        m = QMenu(self)
        _bold(m.addAction(icon("document-open", "folder-open"), "Open")).triggered.connect(
            lambda: self.current_tab().navigate(loc))
        m.addAction(icon("tab-new"), "Open in new tab").triggered.connect(
            lambda: self.new_tab(loc))
        if is_special(loc):
            return m
        drive = self.drive_table.by_root(loc)
        if drive is not None:
            m.addSeparator()
            a = m.addAction(icon("edit-rename", "document-edit"), "Change drive letter…")
            a.triggered.connect(lambda: self.change_drive_letter(loc))
            if loc == "/":
                a.setEnabled(False)
                a.setToolTip("The system disk is always C:")
            if drive["removable"]:
                m.addAction(icon("media-eject"), "Eject").triggered.connect(
                    lambda: self.eject_drive(loc))
        m.addSeparator()
        a = m.addAction(icon("edit-copy-path", "edit-copy"), "Copy as path")
        a.triggered.connect(lambda: self.copy_as_path(paths=[loc]))
        if extended and self.windows_paths():
            m.addAction(icon("edit-copy-path", "edit-copy"), "Copy as Linux path").triggered.connect(
                lambda: self.copy_as_path(linux=True, paths=[loc]))
        m.addAction(icon("utilities-terminal"), "Open in Terminal").triggered.connect(
            lambda: ops.open_terminal(loc))
        m.addSeparator()
        m.addAction(icon("document-properties"), "Properties").triggered.connect(
            lambda: self.properties([loc]))
        return m

    def change_drive_letter(self, root):
        drive = self.drive_table.by_root(root)
        if drive is None or root == "/":
            return None
        letters = self.drive_table.free_letters(drive)
        letter = ask_drive_letter(self, drive, letters)
        if not letter or letter == drive["letter"]:
            return None
        try:
            self.drive_table.set_letter(drive, letter)
        except ValueError as e:
            show_error(self, "Change drive letter", str(e))
            return None
        self.save_conf()
        self.drives_changed()
        return letter

    def eject_drive(self, root):
        drive = self.drive_table.by_root(root)
        if drive is None:
            return
        for t in self.tabs:             # don't keep the drive busy
            d = t.current_dir()
            if d and (d == root or d.startswith(root.rstrip("/") + "/")):
                t.navigate(THISPC)
        self.status_label.setText(f"Ejecting {drive['label']}…")
        ui.run_async(drives.eject, drive, on_done=self._ejected,
                     on_error=lambda msg: self._ejected((False, msg)))

    def _ejected(self, result):
        ok, msg = result
        if ok:
            self.status_label.setText(msg)
        else:
            show_error(self, APP_NAME, msg)
        if self.refresh_drives():
            self.drives_changed()

    def _trash_menu(self, has_selection):
        m = QMenu(self)
        if has_selection:
            m.addAction(self.actions_["restore"])
            m.addAction(self.actions_["delete"])
        else:
            m.addAction(self.actions_["empty_trash"])
            m.addAction(self.actions_["refresh"])
        return m


_windows = []


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    if args and args[0] in ("-h", "--help"):
        print(USAGE, end="")
        return 0
    app = ui.make_app(sys.argv[:1], APP_NAME, DESKTOP_ID, "system-file-manager", "folder")
    win = FilesWindow([a for a in args if not a.startswith("-")])
    win.show()
    _windows.append(win)
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
