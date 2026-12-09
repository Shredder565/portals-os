"""One tab of Portals Files: a location with its own history and views."""
import datetime
import os

import shiboken6

from PySide6.QtCore import QDir, QFileInfo, QItemSelectionModel, QModelIndex, Qt, QTimer, Signal
from PySide6.QtGui import QStandardItem, QStandardItemModel
from PySide6.QtWidgets import QFileSystemModel, QStackedWidget

from .. import ui
from . import ops
from .jobs import SearchThread
from .widgets import (PATH_ROLE, SORT_ROLE, THISPC, TRASH, DetailsView, FsProxy, IconView,
                      ResultsView, ThisPCPage, human_kb, icon, icon_provider)

PAGE_DETAILS, PAGE_ICONS, PAGE_RESULTS, PAGE_TRASH, PAGE_PC = range(5)
COLUMN_KEYS = {0: "name", 1: "size", 2: "type", 3: "date"}

_icon_by_ext = {}
_stopping = set()


def file_icon(path, is_dir):
    """Icon for search/trash rows, cached by extension (QFileIconProvider is slowish)."""
    if is_dir:
        key = "/"
    else:
        key = os.path.splitext(path)[1].lower() or os.path.basename(path)
    ic = _icon_by_ext.get(key)
    if ic is None:
        ic = icon_provider().icon(QFileInfo(path))
        _icon_by_ext[key] = ic
    return ic


def _fmt_time(ts):
    if ts is None:
        return ""
    dt = ts if isinstance(ts, datetime.datetime) else datetime.datetime.fromtimestamp(ts)
    return f"{dt.day} {dt.strftime('%b %Y, %H:%M')}"


def _row(cells):
    """cells: [(text, sort_value)] -> list of QStandardItem."""
    items = []
    for text, sort in cells:
        it = QStandardItem(text)
        it.setEditable(False)
        it.setData(sort, SORT_ROLE)
        items.append(it)
    return items


class FolderTab(QStackedWidget):
    changed = Signal()              # location / mode changed
    status_changed = Signal()

    def __init__(self, window, location):
        super().__init__()
        self.window = window
        self.location = None
        self.back_stack, self.fwd_stack = [], []
        self.loaded = False
        self.searching = False
        self.search_text = ""
        self.search_done = True
        self._search_thread = None
        self._search_gen = 0
        self._pending_select = []
        self._pending_edit = False
        self.view_mode = window.conf["view"]

        self.proxy = FsProxy(self)
        self.proxy.rename_check = self.window.check_rename
        self.model = None
        self._make_model()

        self.details = DetailsView(self)
        self.details.setModel(self.proxy)
        self.icons = IconView(self)
        self.icons.setModel(self.proxy)
        self.icons.setSelectionModel(self.details.selectionModel())
        hdr = self.details.header()                   # Name, Date modified, Type, Size
        hdr.moveSection(hdr.visualIndex(3), 1)
        hdr.moveSection(hdr.visualIndex(2), 2)
        cols = window.conf["columns"]
        for c, key in COLUMN_KEYS.items():
            self.details.setColumnWidth(c, cols.get(key, 120))
        col, desc = window.conf["sort"]
        self.details.sortByColumn(col, Qt.SortOrder.DescendingOrder if desc
                                  else Qt.SortOrder.AscendingOrder)
        self.details.header().sectionResized.connect(self._column_resized)
        self.details.header().sortIndicatorChanged.connect(self._sort_changed)

        self.results_model = QStandardItemModel(0, 4, self)
        self.results_model.setHorizontalHeaderLabels(["Name", "Folder", "Date modified", "Size"])
        self.results_model.setSortRole(SORT_ROLE)
        self.results = ResultsView(self, "No items match your search.")
        self.results.setModel(self.results_model)
        for c, w in enumerate((280, 300, 170, 100)):
            self.results.setColumnWidth(c, w)

        self.trash_model = QStandardItemModel(0, 4, self)
        self.trash_model.setHorizontalHeaderLabels(["Name", "Original location", "Date deleted",
                                                    "Size"])
        self.trash_model.setSortRole(SORT_ROLE)
        self.trash = ResultsView(self, "Trash is empty.")
        self.trash.setModel(self.trash_model)
        for c, w in enumerate((280, 300, 170, 100)):
            self.trash.setColumnWidth(c, w)

        self.pc = ThisPCPage()
        self.pc.location_clicked.connect(self.navigate)
        self.pc.eject_requested.connect(self.window.eject_drive)
        self.pc.context_requested.connect(self.window.show_location_menu)

        for w in (self.details, self.icons, self.results, self.trash, self.pc):
            self.addWidget(w)
        for v in (self.details, self.icons, self.results, self.trash):
            v.doubleClicked.connect(self._double_clicked)
            v.customContextMenuRequested.connect(
                lambda pos, view=v: self.window.show_context_menu(self, view, pos))
        for sm in (self.details.selectionModel(), self.results.selectionModel(),
                   self.trash.selectionModel()):
            sm.selectionChanged.connect(self._emit_status)

        self._status_timer = QTimer(self)
        self._status_timer.setSingleShot(True)
        self._status_timer.setInterval(40)
        self._status_timer.timeout.connect(self.status_changed.emit)
        self.proxy.rowsInserted.connect(self._emit_status)
        self.proxy.rowsInserted.connect(
            lambda *a: self._pending_select and QTimer.singleShot(0, self._apply_pending))
        self.proxy.rowsRemoved.connect(self._emit_status)
        self.proxy.modelReset.connect(self._emit_status)
        self.proxy.layoutChanged.connect(self._emit_status)

        self.set_view(self.view_mode)
        self.navigate(location)

    # ----------------------------------------------------------- model ---
    def _make_model(self):
        old = self.model
        m = QFileSystemModel(self)
        m.setIconProvider(icon_provider())
        m.setReadOnly(False)
        m.setFilter(self._filter())
        m.directoryLoaded.connect(self._dir_loaded)
        m.fileRenamed.connect(self._file_renamed)
        self.model = m
        self.proxy.setSourceModel(m)
        if old is not None:
            old.deleteLater()

    def _filter(self):
        f = QDir.Filter.AllEntries | QDir.Filter.NoDotAndDotDot | QDir.Filter.AllDirs | \
            QDir.Filter.System
        if self.window.conf["show_hidden"]:
            f |= QDir.Filter.Hidden
        return f

    def apply_hidden(self):
        self.model.setFilter(self._filter())
        if self.searching:
            self.start_search(self.search_text)
        self._emit_status()

    def _dir_loaded(self, path):
        if self.location and os.path.normpath(path) == os.path.normpath(self.location):
            self.loaded = True
            self._apply_pending()
            self._emit_status()
            self.current_view().viewport().update()

    def _file_renamed(self, path, old, new):
        if os.path.normpath(path) == os.path.normpath(self.location or ""):
            self.select_paths([os.path.join(path, new)])

    def _column_resized(self, logical, _old, new):
        key = COLUMN_KEYS.get(logical)
        if key and new > 10:
            self.window.conf["columns"][key] = new
            self.window.save_conf_later()

    def _sort_changed(self, col, order):
        self.window.conf["sort"] = [col, order == Qt.SortOrder.DescendingOrder]
        self.window.save_conf_later()

    def _emit_status(self, *args):
        self._status_timer.start()

    # ------------------------------------------------------ navigation ---
    @property
    def mode(self):
        if self.location == THISPC:
            return "thispc"
        if self.location == TRASH:
            return "trash"
        return "search" if self.searching else "folder"

    def current_dir(self):
        if self.location in (THISPC, TRASH) or self.location is None:
            return None
        return self.location

    def navigate(self, loc, record=True):
        loc = self.window.resolve(loc)
        if loc is None:
            return False
        if self.searching:
            self.stop_search(update=False)
        if record and self.location is not None and loc != self.location:
            self.back_stack.append(self.location)
            self.fwd_stack.clear()
        self._show(loc)
        return True

    def _show(self, loc):
        self.location = loc
        self.loaded = False
        self._pending_select = []
        if loc == THISPC:
            self.pc.rebuild(self.window.drive_list(), self.window.capsule_entries())
            self.setCurrentIndex(PAGE_PC)
        elif loc == TRASH:
            self.load_trash()
            self.setCurrentIndex(PAGE_TRASH)
        else:
            self.model.setRootPath(loc)
            root = self.proxy.mapFromSource(self.model.index(loc))
            self.details.selectionModel().clear()
            self.details.setRootIndex(root)
            self.icons.setRootIndex(root)
            self.details.scrollToTop()
            self.icons.scrollToTop()
            self.setCurrentIndex(PAGE_DETAILS if self.view_mode == "details" else PAGE_ICONS)
            # a folder loaded before does not report directoryLoaded again
            QTimer.singleShot(400, lambda l=loc: self._mark_loaded(l))
        self.changed.emit()
        self._emit_status()

    def _mark_loaded(self, loc):
        if self.location == loc and not self.loaded:
            self._dir_loaded(loc)

    def go_back(self):
        if self.searching:
            self.window.cancel_search()
            return
        if self.back_stack:
            self.fwd_stack.append(self.location)
            self._show_existing(self.back_stack.pop())

    def go_forward(self):
        if self.fwd_stack:
            self.back_stack.append(self.location)
            self._show_existing(self.fwd_stack.pop())

    def _show_existing(self, loc):
        if self.searching:
            self.stop_search(update=False)
        if loc not in (THISPC, TRASH) and not os.path.isdir(loc):
            loc = self.window.home
        self._show(loc)

    def parent_location(self):
        d = self.current_dir()
        if d is None:
            return None
        if d == "/" or self.window.is_drive_root(d):
            return THISPC
        return os.path.dirname(d.rstrip("/")) or "/"

    def go_up(self):
        parent = self.parent_location()
        if parent:
            child = self.current_dir()
            self.navigate(parent)
            if child and parent != THISPC:
                self.select_paths([child])

    def refresh(self):
        if self.location == THISPC:
            self._show(THISPC)
        elif self.location == TRASH:
            self.load_trash()
        elif self.searching:
            self.start_search(self.search_text)
        else:
            keep = self.selected_paths()
            self._make_model()
            self._show(self.location)
            self.select_paths(keep)

    # ----------------------------------------------------------- views ---
    def set_view(self, mode):
        self.view_mode = mode
        if mode != "details":
            self.icons.set_mode(mode)
        if self.mode == "folder":
            self.setCurrentIndex(PAGE_DETAILS if mode == "details" else PAGE_ICONS)

    def current_view(self):
        return self.currentWidget() if self.currentIndex() != PAGE_PC else self.details

    def focus_view(self):
        self.current_view().setFocus()

    def selected_paths(self):
        m = self.mode
        if m == "folder":
            rows = self.details.selectionModel().selectedRows(0)
            return [self.model.filePath(self.proxy.mapToSource(i)) for i in rows]
        if m in ("search", "trash"):
            view = self.results if m == "search" else self.trash
            return [i.data(PATH_ROLE) for i in view.selectionModel().selectedRows(0)]
        return []

    def select_all(self):
        if self.mode != "thispc":
            self.current_view().selectAll()

    def proxy_index(self, path):
        sidx = self.model.index(path)
        return self.proxy.mapFromSource(sidx) if sidx.isValid() else QModelIndex()

    def select_paths(self, paths, edit=False):
        """Select items of the current folder (waits for them to show up)."""
        if self.mode != "folder" or not paths:
            return
        self._pending_select = list(paths)
        self._pending_edit = edit
        self._apply_pending()

    def _apply_pending(self):
        if not self._pending_select:
            return
        sm = self.details.selectionModel()
        # look the items up among the loaded rows: asking QFileSystemModel for a path
        # it has not listed yet makes it add, drop and re-add the row (closing editors)
        root = self.details.rootIndex()
        rows = {}
        want = set(self._pending_select)
        for r in range(self.proxy.rowCount(root)):
            idx = self.proxy.index(r, 0, root)
            p = idx.data(PATH_ROLE)
            if p in want:
                rows[p] = idx
        found = [rows[p] for p in self._pending_select if p in rows]
        if not found:
            return
        complete = len(found) == len(self._pending_select)
        sm.clearSelection()
        for idx in found:
            sm.select(idx, QItemSelectionModel.SelectionFlag.Select |
                      QItemSelectionModel.SelectionFlag.Rows)
        sm.setCurrentIndex(found[0], QItemSelectionModel.SelectionFlag.NoUpdate)
        view = self.current_view()
        view.scrollTo(found[0])
        if self._pending_edit:
            self._start_edit(view, found[0], 25)
            self._pending_edit = False
        if complete:
            self._pending_select = []

    def _start_edit(self, view, index, tries):
        # a brand-new item is editable only once the model knows its permissions
        if not index.isValid():
            return
        if view.state() == view.State.EditingState:
            if tries > 0:                       # wait for the open editor to close
                QTimer.singleShot(40, lambda: self._start_edit(view, index, tries - 1))
            return
        view.setFocus()
        view.setCurrentIndex(index)
        view.edit(index)
        if view.state() != view.State.EditingState and tries > 0:
            QTimer.singleShot(40, lambda: self._start_edit(view, index, tries - 1))

    def rename_selected(self):
        rows = self.details.selectionModel().selectedRows(0)
        if self.mode != "folder" or len(rows) != 1:
            return
        self._start_edit(self.current_view(), rows[0], 10)

    def _double_clicked(self, index):
        path = index.data(PATH_ROLE)
        if self.mode == "trash" or not path:
            return
        self.window.open_paths([path], tab=self)

    def open_selected(self):
        if self.mode in ("folder", "search"):
            paths = self.selected_paths()
            if paths:
                self.window.open_paths(paths, tab=self)

    # ----------------------------------------------------------- status ---
    def item_count(self):
        m = self.mode
        if m == "folder":
            return self.proxy.rowCount(self.details.rootIndex())
        if m == "search":
            return self.results_model.rowCount()
        if m == "trash":
            return self.trash_model.rowCount()
        return len(self.pc.tiles)

    def selection_size(self):
        total, any_file = 0, False
        for p in self.selected_paths():
            if os.path.isfile(p) and not os.path.islink(p):
                any_file = True
                try:
                    total += os.path.getsize(p)
                except OSError:
                    pass
        return total if any_file else None

    def title(self):
        if self.location == THISPC:
            return "This PC"
        if self.location == TRASH:
            return "Trash"
        if self.searching:
            return f"{self.search_text} - Search results"
        return self.window.display_name(self.location)

    # ----------------------------------------------------------- search ---
    def start_search(self, text):
        root = self.current_dir()
        if root is None:
            return
        self._cancel_search_thread()
        self.searching = True
        self.search_text = text
        self.search_done = False
        self._search_gen += 1
        self.results_model.removeRows(0, self.results_model.rowCount())
        self.results.show_empty = False
        self.results.sortByColumn(-1, Qt.SortOrder.AscendingOrder)
        self.setCurrentIndex(PAGE_RESULTS)
        self._search_root = root
        t = SearchThread(self._search_gen, root, text, self.window.conf["show_hidden"])
        t.found.connect(self._search_found)
        t.finished_search.connect(self._search_finished)
        self._search_thread = t
        t.start()
        self.changed.emit()
        self._emit_status()

    def _search_found(self, gen, batch):
        if gen != self._search_gen:
            return
        root = self._search_root
        for path, is_dir, size, mtime in batch:
            folder = os.path.dirname(path)
            rel = os.path.relpath(folder, root)
            name = os.path.basename(path)
            items = _row([(name, name.lower()),
                          (folder if rel == "." else rel, folder.lower()),
                          (_fmt_time(mtime), mtime),
                          ("" if is_dir else human_kb(size), -1 if is_dir else size)])
            items[0].setIcon(file_icon(path, is_dir))
            items[0].setData(path, PATH_ROLE)
            items[0].setToolTip(path)
            items[3].setTextAlignment(Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
            self.results_model.appendRow(items)
        self._emit_status()

    def _search_finished(self, gen, count, done):
        if gen != self._search_gen:
            return
        self.search_done = True
        self.results.show_empty = True
        self.results.viewport().update()
        self._emit_status()

    def _cancel_search_thread(self):
        t = self._search_thread
        if t is not None:
            t.cancel()
            t.found.disconnect()
            t.finished_search.disconnect()
            if t.isRunning():
                # keep the thread object alive until it has really stopped
                _stopping.add(t)
                t.finished.connect(lambda t=t: _stopping.discard(t))
            self._search_thread = None

    def stop_search(self, update=True):
        self._cancel_search_thread()
        self._search_gen += 1
        was = self.searching
        self.searching = False
        self.search_text = ""
        self.search_done = True
        self.results_model.removeRows(0, self.results_model.rowCount())
        if was and update and self.mode == "folder":
            self.setCurrentIndex(PAGE_DETAILS if self.view_mode == "details" else PAGE_ICONS)
            self.changed.emit()
            self._emit_status()

    # ------------------------------------------------------------ trash ---
    def load_trash(self):
        self.trash.show_empty = False
        ui.run_async(ops.list_trash, on_done=self._trash_loaded,
                     on_error=lambda m: self._trash_loaded([]))

    def _trash_loaded(self, items):
        if not shiboken6.isValid(self) or self.location != TRASH:   # closed or moved on
            return
        self.trash_model.removeRows(0, self.trash_model.rowCount())
        for t in items:
            ts = t["deleted"].timestamp() if t["deleted"] else 0
            name = os.path.basename(t["orig"]) or t["name"]
            row = _row([(name, name.lower()),
                        (os.path.dirname(t["orig"]), t["orig"].lower()),
                        (_fmt_time(t["deleted"]), ts),
                        ("" if t["is_dir"] else human_kb(t["size"]), t["size"])])
            row[0].setIcon(file_icon(t["path"], t["is_dir"]))
            row[0].setData(t["path"], PATH_ROLE)
            row[0].setData(t["name"], PATH_ROLE + 1)
            row[3].setTextAlignment(Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
            self.trash_model.appendRow(row)
        self.trash.show_empty = True
        self.loaded = True
        self.trash.viewport().update()
        self._emit_status()
        self.changed.emit()

    def selected_trash_names(self):
        return [i.data(PATH_ROLE + 1) for i in self.trash.selectionModel().selectedRows(0)]

    def shutdown(self):
        t = self._search_thread
        self._cancel_search_thread()
        if t is not None:
            t.wait(2000)


def icon_for_location(window, loc):
    if loc == THISPC:
        return icon("computer", "drive-harddisk")
    if loc == TRASH:
        return icon("user-trash")
    return window.place_icon(loc)
