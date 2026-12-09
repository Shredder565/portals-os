"""Widgets of Portals Files: icons, address bar, navigation pane, This PC page,
the file views and the model proxy."""
import math
import os

from PySide6.QtCore import (QDir, QEvent, QFileInfo, QMimeDatabase, QModelIndex, QRect, QSize,
                            QPoint, QSortFilterProxyModel, Qt, QTimer, Signal)
from PySide6.QtGui import QColor, QDrag, QFont, QIcon, QPainter, QPalette, QPen
from PySide6.QtWidgets import (QAbstractItemView, QApplication, QCompleter, QFileIconProvider,
                               QFileSystemModel,
                               QFrame, QGridLayout, QHBoxLayout, QLabel, QLineEdit, QListView,
                               QMenu, QProgressBar, QScrollArea, QSizePolicy, QStyle,
                               QStyledItemDelegate, QToolButton, QTreeView, QTreeWidget,
                               QTreeWidgetItem, QVBoxLayout, QWidget)

from .. import ui

THISPC = "thispc:"
TRASH = "trash:"
LOC_ROLE = Qt.ItemDataRole.UserRole + 20
SEP_ROLE = Qt.ItemDataRole.UserRole + 21
PATH_ROLE = Qt.ItemDataRole.UserRole + 1          # QFileSystemModel.FilePathRole
SORT_ROLE = Qt.ItemDataRole.UserRole + 30

_SP = QStyle.StandardPixmap
_STD = {
    "go-previous": _SP.SP_ArrowBack, "go-next": _SP.SP_ArrowForward, "go-up": _SP.SP_ArrowUp,
    "view-refresh": _SP.SP_BrowserReload, "folder": _SP.SP_DirIcon,
    "user-home": _SP.SP_DirHomeIcon, "user-trash": _SP.SP_TrashIcon,
    "edit-delete": _SP.SP_TrashIcon, "drive-harddisk": _SP.SP_DriveHDIcon,
    "drive-removable-media": _SP.SP_DriveFDIcon, "computer": _SP.SP_ComputerIcon,
    "folder-new": _SP.SP_FileDialogNewFolder, "document-new": _SP.SP_FileIcon,
    "text-x-generic": _SP.SP_FileIcon, "view-list-details": _SP.SP_FileDialogDetailedView,
    "view-list-icons": _SP.SP_FileDialogListView, "document-properties": _SP.SP_FileDialogInfoView,
}
_icon_cache = {}


def icon(*names):
    """Theme icon (tries NAME and NAME-symbolic for each name), else a Qt standard icon."""
    key = names
    if key in _icon_cache:
        return _icon_cache[key]
    result = QIcon()
    for n in names:
        for cand in (n, n + "-symbolic"):
            ic = QIcon.fromTheme(cand)
            if not ic.isNull():
                result = ic
                break
        if not result.isNull():
            break
    if result.isNull():
        for n in names:
            if n in _STD:
                result = QApplication.style().standardIcon(_STD[n])
                break
    _icon_cache[key] = result
    return result


class IconProvider(QFileIconProvider):
    """QFileIconProvider with fallbacks for icon themes that lack the usual
    full-colour names (tries mime icon names, generic names, -symbolic)."""

    def __init__(self):
        super().__init__()
        self._mimedb = QMimeDatabase()
        self._by_mime = {}

    def icon(self, arg):
        ic = super().icon(arg)
        if not ic.isNull() or not isinstance(arg, QFileInfo):
            return ic
        if arg.isDir():
            return icon("folder", "inode-directory")
        mt = self._mimedb.mimeTypeForFile(arg, QMimeDatabase.MatchMode.MatchExtension)
        name = mt.name()
        if name not in self._by_mime:
            self._by_mime[name] = icon(mt.iconName(), mt.genericIconName(), "text-x-generic")
        return self._by_mime[name]


_provider = None


def icon_provider():
    global _provider
    if _provider is None:
        _provider = IconProvider()
    return _provider


def set_button_icon(btn, ic, text):
    """Icon-only button with tooltip; falls back to text when no icon exists."""
    btn.setToolTip(text)
    btn.setAccessibleName(text)
    if ic.isNull():
        btn.setText(text)
        btn.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonTextOnly)
    else:
        btn.setIcon(ic)
        btn.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonIconOnly)


def human_kb(n):
    """Explorer-style size column: '0 KB', '1 KB', '12,345 KB'."""
    return f"{math.ceil(n / 1024):,} KB"


def is_special(loc):
    return loc in (THISPC, TRASH)


def eject_button(on_click, size=24):
    """Small flat eject button used in the navigation pane and on drive tiles."""
    b = QToolButton()
    b.setAutoRaise(True)
    b.setIconSize(QSize(16, 16))
    set_button_icon(b, icon("media-eject"), "Eject")
    if b.icon().isNull():
        b.setText("\u23cf")
    b.setFixedSize(size, size)
    b.setCursor(Qt.CursorShape.PointingHandCursor)
    b.clicked.connect(lambda _=False: on_click())
    return b


# ------------------------------------------------------------ address bar ---

class AddressBar(ui._PaletteStyled, QFrame):
    """Breadcrumbs that turn into a text field when the empty area is clicked."""

    navigate = Signal(str)          # a location or a path typed by the user

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setObjectName("addressBar")
        self.setFixedHeight(32)
        self.setCursor(Qt.CursorShape.IBeamCursor)
        self._text = ""
        self._segments = []
        lay = QHBoxLayout(self)
        lay.setContentsMargins(6, 1, 4, 1)
        lay.setSpacing(2)
        self.icon_label = QLabel()
        self.icon_label.setFixedSize(20, 20)
        lay.addWidget(self.icon_label)
        self.crumbs = QWidget()
        self.crumbs.setCursor(Qt.CursorShape.ArrowCursor)
        self.crumb_lay = QHBoxLayout(self.crumbs)
        self.crumb_lay.setContentsMargins(0, 0, 0, 0)
        self.crumb_lay.setSpacing(0)
        lay.addWidget(self.crumbs, 0)
        self.filler = QWidget()
        self.filler.setSizePolicy(QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Preferred)
        lay.addWidget(self.filler, 1)
        self.edit = QLineEdit()
        self.edit.setFrame(False)
        self.edit.setAccessibleName("Address")
        self.edit.hide()
        self.edit.installEventFilter(self)
        self.edit.returnPressed.connect(self._commit)
        lay.addWidget(self.edit, 1)
        comp_model = QFileSystemModel(self)
        comp_model.setFilter(QDir.Filter.AllDirs | QDir.Filter.NoDotAndDotDot)
        comp_model.setRootPath("")
        self.completer = QCompleter(comp_model, self)
        self.completer.setCompletionMode(QCompleter.CompletionMode.PopupCompletion)
        self.edit.setCompleter(self.completer)
        self._restyle()

    def _sheet(self):
        pal = ui.app_palette()
        return ("QFrame#addressBar { background: %s; border: 1px solid %s; border-radius: 5px; }"
                "QFrame#addressBar QToolButton { padding: 2px 4px; }"
                % (pal.color(QPalette.ColorRole.Base).name(),
                   pal.color(QPalette.ColorRole.Mid).name()))

    def editing(self):
        return self.edit.isVisible()

    def set_location(self, segments, text, ic):
        """segments: [(label, location)]; text: shown when typing."""
        self._segments, self._text = list(segments), text
        self.icon_label.setPixmap(ic.pixmap(QSize(18, 18)) if not ic.isNull() else QIcon().pixmap(1))
        if self.editing():
            self.stop_edit()
        self._rebuild()

    def _rebuild(self):
        while self.crumb_lay.count():
            w = self.crumb_lay.takeAt(0).widget()
            if w:
                w.hide()
                w.deleteLater()
        self.overflow = QToolButton()
        self.overflow.setText("«")
        self.overflow.setAutoRaise(True)
        self.overflow.setToolTip("Earlier locations")
        self.overflow.setPopupMode(QToolButton.ToolButtonPopupMode.InstantPopup)
        self.overflow.setStyleSheet("QToolButton::menu-indicator { image: none; width: 0; }")
        self.overflow.setMenu(QMenu(self.overflow))
        self.crumb_lay.addWidget(self.overflow)
        self._pairs = []
        for i, (label, loc) in enumerate(self._segments):
            btn = QToolButton()
            btn.setText(label)
            btn.setAutoRaise(True)
            btn.setAccessibleName(label)
            btn.clicked.connect(lambda _=False, l=loc: self.navigate.emit(l) if l else None)
            chev = None
            if loc and not is_special(loc) and os.path.isdir(loc):
                chev = QToolButton()
                chev.setText("›")
                chev.setAutoRaise(True)
                chev.setToolTip(f"Folders in {label}")
                chev.setPopupMode(QToolButton.ToolButtonPopupMode.InstantPopup)
                chev.setStyleSheet("QToolButton::menu-indicator { image: none; width: 0; }")
                menu = QMenu(chev)
                menu.aboutToShow.connect(lambda m=menu, l=loc: self._fill_subfolders(m, l))
                chev.setMenu(menu)
            elif i < len(self._segments) - 1:
                chev = QLabel(" › ")
            self.crumb_lay.addWidget(btn)
            if chev is not None:
                self.crumb_lay.addWidget(chev)
            self._pairs.append((btn, chev, label, loc))
        QTimer.singleShot(0, self._fit)

    def _fill_subfolders(self, menu, loc):
        menu.clear()
        try:
            names = sorted((e.name for e in os.scandir(loc)
                            if e.is_dir() and not e.name.startswith(".")), key=str.lower)
        except OSError:
            names = []
        for name in names[:300]:
            act = menu.addAction(icon("folder"), name)
            act.triggered.connect(lambda _=False, p=os.path.join(loc, name): self.navigate.emit(p))
        if not names:
            menu.addAction("No folders").setEnabled(False)

    def _fit(self):
        if not getattr(self, "_pairs", None):
            return
        avail = self.width() - self.icon_label.width() - 30
        used = 0
        hidden = []
        for btn, chev, label, loc in reversed(self._pairs):
            w = btn.sizeHint().width() + (chev.sizeHint().width() if chev else 0)
            visible = used + w <= avail or used == 0
            btn.setVisible(visible)
            if chev:
                chev.setVisible(visible)
            if visible:
                used += w
            else:
                hidden.append((label, loc))
        menu = self.overflow.menu()
        menu.clear()
        for label, loc in hidden:
            act = menu.addAction(label)
            act.triggered.connect(lambda _=False, l=loc: self.navigate.emit(l) if l else None)
        self.overflow.setVisible(bool(hidden))

    def resizeEvent(self, ev):
        super().resizeEvent(ev)
        self._fit()

    def mousePressEvent(self, ev):
        if not self.editing():
            self.start_edit()
        super().mousePressEvent(ev)

    def start_edit(self):
        self.crumbs.hide()
        self.filler.hide()
        self.edit.setText(self._text)
        self.edit.show()
        self.edit.setFocus(Qt.FocusReason.ShortcutFocusReason)
        self.edit.selectAll()

    def stop_edit(self):
        self.edit.hide()
        self.crumbs.show()
        self.filler.show()

    def _commit(self):
        text = self.edit.text().strip()
        if self.completer.popup().isVisible():
            self.completer.popup().hide()
        self.stop_edit()
        if text:
            self.navigate.emit(text)

    def eventFilter(self, obj, ev):
        if obj is self.edit:
            if ev.type() == QEvent.Type.KeyPress and ev.key() == Qt.Key.Key_Escape:
                self.stop_edit()
                return True
            if ev.type() == QEvent.Type.FocusOut and not self.completer.popup().isVisible():
                QTimer.singleShot(0, self.stop_edit)
        return super().eventFilter(obj, ev)


# ---------------------------------------------------------- navigation pane ---

def drive_icon(d):
    if d.get("optical"):
        return icon("drive-optical", "media-optical", "drive-removable-media", "drive-harddisk")
    if d.get("removable"):
        return icon("drive-removable-media-usb", "drive-removable-media", "drive-harddisk")
    return icon("drive-harddisk")


class NavDelegate(QStyledItemDelegate):
    def sizeHint(self, option, index):
        s = super().sizeHint(option, index)
        if index.data(SEP_ROLE):
            return QSize(s.width(), 9)
        return QSize(s.width(), max(s.height(), 20) + 10)

    def paint(self, painter, option, index):
        if index.data(SEP_ROLE):
            c = QColor(ui.app_palette().color(QPalette.ColorRole.Mid))
            c.setAlpha(110)
            painter.setPen(QPen(c, 1))
            y = option.rect.center().y()
            painter.drawLine(option.rect.left() + 8, y, option.rect.right() - 8, y)
            return
        super().paint(painter, option, index)


class NavPane(QTreeWidget):
    location_clicked = Signal(str)
    dropped = Signal(list, str, object)     # paths, target folder, Qt.DropAction
    eject_requested = Signal(str)           # drive root
    context_requested = Signal(str, QPoint)  # location, global position

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setHeaderHidden(True)
        self.setColumnCount(2)              # name | eject button of removable drives
        hdr = self.header()
        hdr.setStretchLastSection(False)
        hdr.setSectionResizeMode(0, hdr.ResizeMode.Stretch)
        hdr.setSectionResizeMode(1, hdr.ResizeMode.Fixed)
        hdr.resizeSection(1, 28)
        self.setContextMenuPolicy(Qt.ContextMenuPolicy.CustomContextMenu)
        self.customContextMenuRequested.connect(self._context)
        self.eject_buttons = {}
        self.setFrameShape(QFrame.Shape.NoFrame)
        self.setIndentation(14)
        self.setIconSize(QSize(18, 18))
        self.setItemDelegate(NavDelegate(self))
        self.setAcceptDrops(True)
        self.viewport().setAcceptDrops(True)
        self.setAccessibleName("Navigation pane")
        self.setEditTriggers(QAbstractItemView.EditTrigger.NoEditTriggers)
        self.itemClicked.connect(self._clicked)
        self.itemActivated.connect(self._clicked)
        self.programs_item = None
        self.pc_item = None
        self.setAutoFillBackground(False)
        pal = self.palette()
        pal.setColor(QPalette.ColorRole.Base, pal.color(QPalette.ColorRole.Window))
        self.setPalette(pal)

    def _clicked(self, item, _col=0):
        loc = item.data(0, LOC_ROLE)
        if loc:
            self.location_clicked.emit(loc)

    def _context(self, pos):
        it = self.itemAt(pos)
        loc = it.data(0, LOC_ROLE) if it else None
        if loc:
            self.context_requested.emit(loc, self.viewport().mapToGlobal(pos))

    def _item(self, parent, label, ic, loc, tip=None, span=True):
        it = QTreeWidgetItem([label])
        it.setIcon(0, ic)
        it.setData(0, LOC_ROLE, loc)
        it.setToolTip(0, tip or (loc if loc and not is_special(loc) else label))
        if parent is None:
            self.addTopLevelItem(it)
        else:
            parent.addChild(it)
        it.setFirstColumnSpanned(span)
        return it

    def _sep(self):
        it = QTreeWidgetItem([""])
        it.setData(0, SEP_ROLE, True)
        it.setFlags(Qt.ItemFlag.NoItemFlags)
        self.addTopLevelItem(it)
        it.setFirstColumnSpanned(True)

    def rebuild(self, home, places, capsules, drive_list):
        """places: [(label, path, icon)]; capsules: [(label, path, tooltip)];
        drive_list: drive dicts of drives.DriveTable."""
        prog_open = self.programs_item.isExpanded() if self.programs_item else True
        pc_open = self.pc_item.isExpanded() if self.pc_item else True
        self.clear()
        self._item(None, "Home", icon("user-home", "folder"), home)
        self._sep()
        for label, path, ic in places:
            self._item(None, label, ic, path)
        self._sep()
        self.programs_item = self._item(None, "Windows programs",
                                        icon("wine", "applications-other", "folder"), None,
                                        "Programs installed with Portals")
        self.programs_item.setFlags(Qt.ItemFlag.ItemIsEnabled)
        if not capsules:
            empty = self._item(self.programs_item, "None installed yet", QIcon(), None)
            empty.setFlags(Qt.ItemFlag.NoItemFlags)
        for label, path, tip in capsules:
            self._item(self.programs_item, label, icon("drive-harddisk", "folder"), path, tip)
        self.programs_item.setExpanded(prog_open)
        self.pc_item = self._item(None, "This PC", icon("computer", "drive-harddisk"), THISPC)
        self.eject_buttons = {}
        for d in drive_list:
            it = self._item(self.pc_item, d["label"], drive_icon(d), d["root"],
                            span=not d["removable"])
            if d["removable"]:
                b = eject_button(lambda r=d["root"]: self.eject_requested.emit(r), 22)
                b.setToolTip(f"Eject {d['label']}")
                self.setItemWidget(it, 1, b)
                self.eject_buttons[d["root"]] = b
        self.pc_item.setExpanded(pc_open)
        self._sep()
        self._item(None, "Trash", icon("user-trash"), TRASH)

    def select_location(self, loc):
        self.blockSignals(True)
        try:
            self.clearSelection()
            self.setCurrentItem(None)
            stack = [self.topLevelItem(i) for i in range(self.topLevelItemCount())]
            while stack:
                it = stack.pop(0)
                if it.data(0, LOC_ROLE) == loc:
                    self.setCurrentItem(it)
                    return
                stack.extend(it.child(i) for i in range(it.childCount()))
        finally:
            self.blockSignals(False)

    # drops onto places
    def _target(self, pos):
        it = self.itemAt(pos)
        loc = it.data(0, LOC_ROLE) if it else None
        if loc and not is_special(loc) and os.path.isdir(loc):
            return loc
        return None

    def dragEnterEvent(self, ev):
        if local_paths(ev.mimeData()):
            ev.acceptProposedAction()
        else:
            ev.ignore()

    def dragMoveEvent(self, ev):
        target = self._target(ev.position().toPoint())
        paths = local_paths(ev.mimeData())
        if target and paths:
            ev.setDropAction(drop_action(ev, paths, target))
            ev.accept()
        else:
            ev.ignore()

    def dropEvent(self, ev):
        target = self._target(ev.position().toPoint())
        paths = local_paths(ev.mimeData())
        if target and paths:
            action = drop_action(ev, paths, target)
            ev.setDropAction(action)
            ev.accept()
            self.dropped.emit(paths, target, action)
        else:
            ev.ignore()


# ----------------------------------------------------------- This PC page ---

class Tile(ui.Card):
    clicked = Signal()
    menu_requested = Signal(QPoint)

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setCursor(Qt.CursorShape.PointingHandCursor)
        self.setFixedSize(300, 84)

    def mouseReleaseEvent(self, ev):
        if ev.button() == Qt.MouseButton.LeftButton and self.rect().contains(ev.position().toPoint()):
            self.clicked.emit()
        super().mouseReleaseEvent(ev)

    def contextMenuEvent(self, ev):
        self.menu_requested.emit(ev.globalPos())
        ev.accept()


class ThisPCPage(QScrollArea):
    location_clicked = Signal(str)
    eject_requested = Signal(str)
    context_requested = Signal(str, QPoint)

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setWidgetResizable(True)
        self.setFrameShape(QFrame.Shape.NoFrame)
        self.tiles = []

    def _columns(self):
        return max(1, (max(self.viewport().width(), 340) - 40) // 312)

    def resizeEvent(self, ev):
        super().resizeEvent(ev)
        if getattr(self, "_data", None) and self._columns() != self._cols:
            self.rebuild(*self._data)

    def rebuild(self, drive_list, capsules):
        self._data = (drive_list, capsules)
        self._cols = self._columns()
        body = QWidget()
        lay = QVBoxLayout(body)
        lay.setContentsMargins(20, 14, 20, 20)
        lay.setSpacing(10)
        self.tiles = []
        self._section(lay, f"Devices and drives ({len(drive_list)})",
                      [self._drive_tile(d) for d in drive_list])
        if capsules:
            self._section(lay, f"Windows programs ({len(capsules)})",
                          [self._capsule_tile(*c) for c in capsules])
        lay.addStretch(1)
        self.setWidget(body)

    def _section(self, lay, title, tiles):
        h = ui.heading(title, 1.1)
        lay.addWidget(h)
        grid = QGridLayout()
        grid.setHorizontalSpacing(12)
        grid.setVerticalSpacing(12)
        cols = self._cols
        for i, t in enumerate(tiles):
            grid.addWidget(t, i // cols, i % cols)
        grid.setColumnStretch(cols, 1)
        lay.addLayout(grid)
        lay.addSpacing(8)
        self.tiles.extend(tiles)

    def _tile(self, ic, title, loc):
        t = Tile()
        t.location = loc
        t.setToolTip(loc)
        row = QHBoxLayout(t)
        row.setContentsMargins(12, 10, 14, 10)
        row.setSpacing(12)
        il = QLabel()
        il.setPixmap(ic.pixmap(QSize(40, 40)))
        il.setFixedSize(42, 42)
        row.addWidget(il)
        col = QVBoxLayout()
        col.setSpacing(4)
        name = QLabel(title)
        f = QFont(name.font())
        f.setBold(True)
        name.setFont(f)
        col.addWidget(name)
        row.addLayout(col, 1)
        t.clicked.connect(lambda l=loc: self.location_clicked.emit(l))
        t.menu_requested.connect(lambda gp, l=loc: self.context_requested.emit(l, gp))
        t.row = row
        return t, col

    def _drive_tile(self, d):
        t, col = self._tile(drive_icon(d), d["label"], d["root"])
        if d.get("tip"):
            t.setToolTip(d["tip"])
        if d["removable"]:
            b = eject_button(lambda r=d["root"]: self.eject_requested.emit(r), 28)
            b.setToolTip(f"Eject {d['label']}")
            t.eject_button = b
            t.row.addWidget(b, 0, Qt.AlignmentFlag.AlignTop)
        bar = QProgressBar()
        bar.setTextVisible(False)
        bar.setFixedHeight(7)
        bar.setRange(0, 1000)
        used = d["total"] - d["free"]
        frac = used / d["total"] if d["total"] else 0
        bar.setValue(int(frac * 1000))
        pal = ui.app_palette()
        chunk = QColor("#d13438") if frac > 0.9 else pal.color(QPalette.ColorRole.Highlight)
        bar.setStyleSheet("QProgressBar { border: none; border-radius: 3px; background: %s; }"
                          "QProgressBar::chunk { border-radius: 3px; background: %s; }"
                          % (pal.color(QPalette.ColorRole.Midlight).darker(108).name(),
                             chunk.name()))
        bar.setAccessibleName(f"{int(frac * 100)}% used")
        col.addWidget(bar)
        col.addWidget(ui.muted_label(f"{ui.human_size(d['free'])} free of "
                                     f"{ui.human_size(d['total'])}"))
        return t

    def _capsule_tile(self, label, path, tip):
        t, col = self._tile(icon("drive-harddisk", "folder"), f"{label} (C:)", path)
        col.addWidget(ui.muted_label(tip))
        return t


# ------------------------------------------------------------------ model ---

class FsProxy(QSortFilterProxyModel):
    """Explorer column titles and formats over QFileSystemModel. Sorting is
    delegated to QFileSystemModel (fast, natural order, folders first)."""

    HEADERS = {0: "Name", 1: "Size", 2: "Type", 3: "Date modified"}

    def __init__(self, parent=None):
        super().__init__(parent)
        self.rename_check = None        # callable(index, new_name) -> bool
        self._sort = (0, Qt.SortOrder.AscendingOrder)

    def headerData(self, section, orientation, role=Qt.ItemDataRole.DisplayRole):
        if orientation == Qt.Orientation.Horizontal:
            if role == Qt.ItemDataRole.DisplayRole:
                return self.HEADERS.get(section, "")
            if role == Qt.ItemDataRole.TextAlignmentRole:
                return int(Qt.AlignmentFlag.AlignLeft | Qt.AlignmentFlag.AlignVCenter)
        return super().headerData(section, orientation, role)

    def data(self, index, role=Qt.ItemDataRole.DisplayRole):
        col = index.column()
        if col in (1, 3) and role == Qt.ItemDataRole.DisplayRole:
            src = self.sourceModel()
            sidx = self.mapToSource(index)
            if col == 1:
                return "" if src.isDir(sidx) else human_kb(src.size(sidx))
            dt = src.lastModified(sidx)
            return dt.toString("d MMM yyyy, HH:mm") if dt.isValid() else ""
        if col == 1 and role == Qt.ItemDataRole.TextAlignmentRole:
            return int(Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
        return super().data(index, role)

    def setData(self, index, value, role=Qt.ItemDataRole.EditRole):
        if index.column() == 0 and role == Qt.ItemDataRole.EditRole:
            if value == index.data():
                return False
            if self.rename_check and not self.rename_check(index, value):
                return False
        return super().setData(index, value, role)

    def sort(self, column, order=Qt.SortOrder.AscendingOrder):
        self._sort = (column, order)
        src = self.sourceModel()
        if src is not None:
            src.sort(column, order)


# ------------------------------------------------------------------ views ---

def local_paths(mime):
    if mime is None or not mime.hasUrls():
        return []
    return [u.toLocalFile() for u in mime.urls() if u.isLocalFile() and u.toLocalFile()]


def drop_action(ev, paths, target):
    mods = ev.modifiers()
    if mods & Qt.KeyboardModifier.ControlModifier:
        return Qt.DropAction.CopyAction
    if mods & Qt.KeyboardModifier.ShiftModifier:
        return Qt.DropAction.MoveAction
    try:
        same = os.lstat(paths[0]).st_dev == os.stat(target).st_dev
    except OSError:
        same = False
    return Qt.DropAction.MoveAction if same else Qt.DropAction.CopyAction


def drop_allowed(paths, target, action):
    for p in paths:
        p = p.rstrip("/")
        if target == p or target.startswith(p + "/"):
            return False            # into itself
    if action == Qt.DropAction.MoveAction and all(os.path.dirname(p.rstrip("/")) == target
                                                   for p in paths):
        return False                # already there
    return True


class ItemDelegate(QStyledItemDelegate):
    """Comfortable row height; rename selects the name without its extension."""

    def __init__(self, parent=None, extra=8):
        super().__init__(parent)
        self.extra = extra

    def sizeHint(self, option, index):
        s = super().sizeHint(option, index)
        if self.extra:
            s.setHeight(max(s.height(), 18) + self.extra)
        return s

    def setEditorData(self, editor, index):
        super().setEditorData(editor, index)
        if isinstance(editor, QLineEdit):
            text = editor.text()
            path = index.data(PATH_ROLE) or ""
            dot = text.rfind(".")
            if dot > 0 and not os.path.isdir(path):
                QTimer.singleShot(0, lambda: editor.setSelection(0, dot))


class _ViewMixin:
    """Drag and drop through our own file jobs, Enter opens, empty text."""

    empty_text = "This folder is empty."

    def _setup(self, host):
        self.host = host                # FolderTab
        self._hover = QModelIndex()
        self.setDragEnabled(True)
        self.setAcceptDrops(True)
        self.viewport().setAcceptDrops(True)
        self.setDropIndicatorShown(False)
        self.setDragDropMode(QAbstractItemView.DragDropMode.DragDrop)
        self.setSelectionMode(QAbstractItemView.SelectionMode.ExtendedSelection)
        self.setEditTriggers(QAbstractItemView.EditTrigger.SelectedClicked)
        self.setContextMenuPolicy(Qt.ContextMenuPolicy.CustomContextMenu)

    def startDrag(self, actions):
        paths = self.host.selected_paths()
        if not paths:
            return
        drag = QDrag(self)
        drag.setMimeData(self.host.window.make_mime(paths, cut=False))
        idx = self.currentIndex()
        ic = idx.data(Qt.ItemDataRole.DecorationRole) if idx.isValid() else None
        if isinstance(ic, QIcon):
            drag.setPixmap(ic.pixmap(QSize(48, 48)))
        drag.exec(Qt.DropAction.CopyAction | Qt.DropAction.MoveAction | Qt.DropAction.LinkAction,
                  Qt.DropAction.MoveAction)

    def _drop_target(self, pos):
        idx = self.indexAt(pos)
        if idx.isValid():
            path = idx.data(PATH_ROLE)
            if path and os.path.isdir(path):
                return idx.siblingAtColumn(0), path
        return QModelIndex(), self.host.current_dir()

    def dragEnterEvent(self, ev):
        if local_paths(ev.mimeData()) and self.host.current_dir():
            ev.acceptProposedAction()
        else:
            ev.ignore()

    def dragMoveEvent(self, ev):
        paths = local_paths(ev.mimeData())
        idx, target = self._drop_target(ev.position().toPoint())
        if paths and target:
            action = drop_action(ev, paths, target)
            if drop_allowed(paths, target, action):
                ev.setDropAction(action)
                ev.accept()
                self._set_hover(idx)
                return
        self._set_hover(QModelIndex())
        ev.ignore()

    def dragLeaveEvent(self, ev):
        self._set_hover(QModelIndex())
        super().dragLeaveEvent(ev)

    def dropEvent(self, ev):
        self._set_hover(QModelIndex())
        paths = local_paths(ev.mimeData())
        _idx, target = self._drop_target(ev.position().toPoint())
        if not (paths and target):
            ev.ignore()
            return
        action = drop_action(ev, paths, target)
        if not drop_allowed(paths, target, action):
            ev.ignore()
            return
        ev.setDropAction(action)
        ev.accept()
        self.host.window.transfer(paths, target, move=action == Qt.DropAction.MoveAction)

    def _set_hover(self, idx):
        if idx != self._hover:
            self._hover = QModelIndex(idx)
            self.viewport().update()

    def keyPressEvent(self, ev):
        if ev.key() in (Qt.Key.Key_Return, Qt.Key.Key_Enter) and self.state() != \
                QAbstractItemView.State.EditingState:
            self.host.open_selected()
            return
        super().keyPressEvent(ev)

    def paintEvent(self, ev):
        super().paintEvent(ev)
        model = self.model()
        p = None
        if model is not None and self.host.loaded and model.rowCount(self.rootIndex()) == 0:
            p = QPainter(self.viewport())
            p.setPen(ui.muted_color())
            r = self.viewport().rect().adjusted(0, 40, 0, 0)
            p.drawText(r, Qt.AlignmentFlag.AlignHCenter | Qt.AlignmentFlag.AlignTop,
                       self.empty_text)
        if self._hover.isValid():
            p = p or QPainter(self.viewport())
            c = QColor(ui.app_palette().color(QPalette.ColorRole.Highlight))
            p.setPen(QPen(c, 2))
            rect = self.visualRect(self._hover)
            if isinstance(self, QTreeView):
                rect = QRect(0, rect.top(), self.viewport().width(), rect.height())
            p.drawRoundedRect(rect.adjusted(1, 1, -2, -2), 4, 4)
        if p:
            p.end()


class DetailsView(_ViewMixin, QTreeView):
    def __init__(self, host, parent=None):
        super().__init__(parent)
        self._setup(host)
        self.setRootIsDecorated(False)
        self.setItemsExpandable(False)
        self.setUniformRowHeights(True)
        self.setSortingEnabled(True)
        self.setAllColumnsShowFocus(True)
        self.setFrameShape(QFrame.Shape.NoFrame)
        self.setItemDelegate(ItemDelegate(self))
        self.setExpandsOnDoubleClick(False)
        self.setIconSize(QSize(20, 20))
        self.header().setSectionsMovable(True)
        self.header().setStretchLastSection(False)
        self.header().setDefaultAlignment(Qt.AlignmentFlag.AlignLeft | Qt.AlignmentFlag.AlignVCenter)


class IconView(_ViewMixin, QListView):
    def __init__(self, host, parent=None):
        super().__init__(parent)
        self._setup(host)
        self.setFrameShape(QFrame.Shape.NoFrame)
        self.setMovement(QListView.Movement.Static)
        self.setResizeMode(QListView.ResizeMode.Adjust)
        self.setUniformItemSizes(True)
        self.setWordWrap(True)
        self.setItemDelegate(ItemDelegate(self, extra=0))
        self.set_mode("large")

    def set_mode(self, mode):
        if mode == "large":
            self.setViewMode(QListView.ViewMode.IconMode)
            self.setFlow(QListView.Flow.LeftToRight)
            self.setIconSize(QSize(64, 64))
            self.setGridSize(QSize(112, 112))
            self.setSpacing(4)
            self.setTextElideMode(Qt.TextElideMode.ElideRight)
        elif mode == "small":
            self.setViewMode(QListView.ViewMode.ListMode)
            self.setFlow(QListView.Flow.LeftToRight)
            self.setIconSize(QSize(20, 20))
            self.setGridSize(QSize(230, 30))
            self.setSpacing(0)
        else:  # list: columns, top to bottom
            self.setViewMode(QListView.ViewMode.ListMode)
            self.setFlow(QListView.Flow.TopToBottom)
            self.setIconSize(QSize(20, 20))
            self.setGridSize(QSize(250, 30))
            self.setSpacing(0)
        self.setWrapping(True)
        self.setMovement(QListView.Movement.Static)
        self.setResizeMode(QListView.ResizeMode.Adjust)


class ResultsView(QTreeView):
    """Search results and Trash: a plain list (QStandardItemModel)."""

    def __init__(self, host, empty_text, parent=None):
        super().__init__(parent)
        self.host = host
        self.empty_text = empty_text
        self.show_empty = False
        self.setRootIsDecorated(False)
        self.setUniformRowHeights(True)
        self.setSortingEnabled(True)
        self.setAllColumnsShowFocus(True)
        self.setFrameShape(QFrame.Shape.NoFrame)
        self.setItemDelegate(ItemDelegate(self))
        self.setIconSize(QSize(20, 20))
        self.setSelectionMode(QAbstractItemView.SelectionMode.ExtendedSelection)
        self.setEditTriggers(QAbstractItemView.EditTrigger.NoEditTriggers)
        self.setContextMenuPolicy(Qt.ContextMenuPolicy.CustomContextMenu)
        self.setDragEnabled(True)
        self.header().setStretchLastSection(False)

    def startDrag(self, actions):
        paths = self.host.selected_paths()
        if paths:
            drag = QDrag(self)
            drag.setMimeData(self.host.window.make_mime(paths, cut=False))
            drag.exec(Qt.DropAction.CopyAction | Qt.DropAction.MoveAction,
                      Qt.DropAction.CopyAction)

    def keyPressEvent(self, ev):
        if ev.key() in (Qt.Key.Key_Return, Qt.Key.Key_Enter):
            self.host.open_selected()
            return
        if ev.key() == Qt.Key.Key_Escape and self.host.searching:
            self.host.window.cancel_search()
            return
        super().keyPressEvent(ev)

    def paintEvent(self, ev):
        super().paintEvent(ev)
        if self.show_empty and self.model() is not None and self.model().rowCount() == 0:
            p = QPainter(self.viewport())
            p.setPen(ui.muted_color())
            p.drawText(self.viewport().rect().adjusted(0, 40, 0, 0),
                       Qt.AlignmentFlag.AlignHCenter | Qt.AlignmentFlag.AlignTop, self.empty_text)
            p.end()

