"""The desktop surface of one screen: the wallpaper and the ~/Desktop icons,
drawn by a plain QRasterWindow.

No Qt Quick scene for a picture and a few icons: the scaled wallpaper
(wallpaper.py, per screen: config desktop.wallpapers) is decoded when the
surface needs painting and dropped again, so it costs only the surface's own
buffer. Icons (primary screen only, like Windows; config desktop.icons) are
laid out top-down in columns; click selects, double-click (or Enter) opens,
right-click opens the item menu (Open, Delete -> trash) in the popup layer;
right-click elsewhere the desktop menu (Personalize, Display settings,
Terminal), left-click elsewhere closes popups.
"""
import os
import re

from PySide6.QtCore import QFileSystemWatcher, QRectF, QSize, Qt, QTimer
from PySide6.QtGui import QColor, QFont, QFontMetrics, QImage, QPainter, QRasterWindow, QTextOption

from . import wallpaper

BACKGROUND = QColor("#1E130C")
CELL_W, CELL_H, ICON = 92, 100, 44
MARGIN = 10


def desktop_dir(env=None):
    """XDG_DESKTOP_DIR from ~/.config/user-dirs.dirs, else ~/Desktop."""
    env = os.environ if env is None else env
    home = env.get("HOME") or os.path.expanduser("~")
    cfg = os.path.join(env.get("XDG_CONFIG_HOME") or os.path.join(home, ".config"), "user-dirs.dirs")
    try:
        with open(cfg, encoding="utf-8") as f:
            m = re.search(r'^XDG_DESKTOP_DIR="(.*)"', f.read(), re.M)
        if m:
            return m.group(1).replace("$HOME", home)
    except OSError:
        pass
    return os.path.join(home, "Desktop")


def list_items(folder, index=None):
    """Desktop items: [{"name", "path", "icon", "kind": app|folder|file, "entry"}],
    folders first, then by name (Windows' "sort by name")."""
    from PySide6.QtCore import QMimeDatabase
    try:
        names = os.listdir(folder)
    except OSError:
        return []
    db = QMimeDatabase()
    out = []
    for n in names:
        if n.startswith("."):
            continue
        p = os.path.join(folder, n)
        item = {"name": n, "path": p, "icon": "text-x-generic", "kind": "file", "entry": None}
        if os.path.isdir(p):
            item.update(icon="folder", kind="folder")
        elif n.endswith(".desktop"):
            from . import desktop_entries
            try:
                e = desktop_entries.load_entry(n, p, desktop_entries._locale_variants())
            except (OSError, ValueError):
                e = None
            if e is not None:
                item.update(name=e.name or n[:-8], icon=e.icon or "application-x-executable", kind="app", entry=e)
        else:
            item["icon"] = db.mimeTypeForFile(p).iconName() or "text-x-generic"
        out.append(item)
    out.sort(key=lambda i: (i["kind"] != "folder", i["name"].casefold()))
    return out


def layout(count, height, cell_h=CELL_H, cell_w=CELL_W, margin=MARGIN):
    """Top-left of each icon cell: columns top to bottom, left to right."""
    rows = max(1, int((height - 2 * margin) // cell_h))
    return [(margin + (i // rows) * cell_w, margin + (i % rows) * cell_h) for i in range(count)]


class DesktopWindow(QRasterWindow):
    def __init__(self, shell, name="", config=None, parent=None):
        super().__init__(parent)
        self.shell = shell
        self.name = name
        self.config = config
        self.setTitle("Portals desktop")
        self.setFlags(Qt.FramelessWindowHint | Qt.WindowDoesNotAcceptFocus)
        self.url = ""
        self.items = []
        self.selected = -1
        self._icons = {}
        self._watcher = None
        self.folder = ""

    # ---- wallpaper
    def wallpaper_file(self):
        package = self.config.wallpaper_for(self.name) if self.config is not None else ""
        url = wallpaper.scaled(self.width(), self.height(), package or None)
        self.url = url
        return url[7:] if url.startswith("file://") else url

    # ---- icons
    def set_icons(self, on, folder=None):
        """Show the Desktop folder's items (the primary screen's desktop)."""
        if not on:
            self.items, self.folder = [], ""
            if self._watcher:
                self._watcher.deleteLater()
                self._watcher = None
            self.update()
            return
        self.folder = folder or desktop_dir()
        if self._watcher is None:
            self._watcher = QFileSystemWatcher(self)
            self._timer = QTimer(self, singleShot=True, interval=300)
            self._timer.timeout.connect(self.reload)
            self._watcher.directoryChanged.connect(lambda _p: self._timer.start())
        if os.path.isdir(self.folder) and self.folder not in self._watcher.directories():
            self._watcher.addPath(self.folder)
        self.reload()

    def reload(self):
        if not self.folder:
            return
        self.items = list_items(self.folder)
        self._icons = {k: v for k, v in self._icons.items() if any(i["icon"] == k for i in self.items)}
        self.selected = -1
        self.update()

    def _icon(self, name):
        img = self._icons.get(name)
        if img is None:
            from . import icons
            img = icons.render(name, QSize(ICON * 2, ICON * 2), fallback="text-x-generic")
            self._icons[name] = img
        return img

    def item_at(self, pos):
        for i, (x, y) in enumerate(layout(len(self.items), self.height())):
            if x <= pos.x() < x + CELL_W - 4 and y <= pos.y() < y + CELL_H - 4:
                return i
        return -1

    def paintEvent(self, event):
        p = QPainter(self)
        self.paint(p, event.rect())
        p.end()

    def paint(self, p, rect):
        """Wallpaper + icons (also used by the render tests on a QImage)."""
        p.fillRect(rect, BACKGROUND)
        path = self.wallpaper_file() if self.width() > 0 else ""
        if path:
            img = QImage(path)
            if not img.isNull():
                # cover: centre-crop the (already roughly screen-sized) picture
                src = img.rect()
                scale = max(self.width() / src.width(), self.height() / src.height())
                w, h = self.width() / scale, self.height() / scale
                p.setRenderHint(QPainter.SmoothPixmapTransform)
                p.drawImage(QRectF(0, 0, self.width(), self.height()),
                            img, QRectF((src.width() - w) / 2, (src.height() - h) / 2, w, h))
        if self.items:
            self.paint_icons(p)

    def paint_icons(self, p):
        p.setRenderHint(QPainter.Antialiasing)
        p.setRenderHint(QPainter.SmoothPixmapTransform)
        font = QFont()
        font.setPointSizeF(9)
        p.setFont(font)
        fm = QFontMetrics(font)
        opt = QTextOption(Qt.AlignHCenter | Qt.AlignTop)
        opt.setWrapMode(QTextOption.WrapAtWordBoundaryOrAnywhere)
        for i, (x, y) in enumerate(layout(len(self.items), self.height())):
            it = self.items[i]
            cell = QRectF(x, y, CELL_W - 4, CELL_H - 4)
            if i == self.selected:
                p.setPen(QColor(255, 255, 255, 70))
                p.setBrush(QColor(232, 115, 26, 70))          # the highlight colour, translucent
                p.drawRoundedRect(cell, 4, 4)
            img = self._icon(it["icon"])
            if not img.isNull():
                p.drawImage(QRectF(x + (CELL_W - 4 - ICON) / 2, y + 6, ICON, ICON), img)
            text = it["name"]
            rect = QRectF(x + 3, y + ICON + 10, CELL_W - 10, fm.height() * 2 + 2)
            # two lines at most, elided
            if fm.horizontalAdvance(text) > rect.width() * 2 - 8:
                text = fm.elidedText(text, Qt.ElideRight, int(rect.width() * 2 - 8))
            p.setPen(QColor(0, 0, 0, 170))
            p.drawText(rect.translated(1, 1), text, opt)
            p.setPen(QColor("#FFFFFF"))
            p.drawText(rect, text, opt)

    # ---- input
    def mousePressEvent(self, event):
        pos = event.position()
        self.shell.setActiveScreen(self.name)
        i = self.item_at(pos)
        if i != self.selected:
            self.selected = i
            self.update()
        if event.button() == Qt.RightButton:
            if i >= 0:
                it = self.items[i]
                self.shell.openDesktopItemMenu({"path": it["path"], "name": it["name"], "kind": it["kind"],
                                                "x": pos.x(), "y": pos.y()})
            else:
                self.shell.openDesktopMenu(pos.x(), pos.y())
        else:
            self.shell.closePopup()

    def mouseDoubleClickEvent(self, event):
        if event.button() == Qt.LeftButton:
            i = self.item_at(event.position())
            if i >= 0:
                self.open_item(i)

    def open_item(self, i):
        it = self.items[i]
        if it["entry"] is not None:
            from .app import launch_entry
            launch_entry(it["entry"])
        else:
            self.shell.openPath(it["path"])


def trash_command(path):
    return ["gio", "trash", "--", path]
