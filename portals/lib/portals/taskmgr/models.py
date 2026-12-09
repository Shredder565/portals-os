"""Item models for Task Manager.

Both models keep their own sorting (Windows-style: sections stay in place and
rows sort inside them) and are refreshed with a model reset; the views restore
selection, expansion and scroll position by key, so a 1 s refresh does not jump.
"""
import os

from PySide6.QtCore import QAbstractItemModel, QAbstractTableModel, QModelIndex, Qt
from PySide6.QtGui import QColor, QFont, QIcon, QPalette
from PySide6.QtWidgets import QApplication, QStyledItemDelegate, QStyle

from . import procs as P

KEY_ROLE = Qt.ItemDataRole.UserRole + 1
HEAT_ROLE = Qt.ItemDataRole.UserRole + 2
KIND_ROLE = Qt.ItemDataRole.UserRole + 3
RIGHT = Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter
LEFT = Qt.AlignmentFlag.AlignLeft | Qt.AlignmentFlag.AlignVCenter


def fmt_mem(n):
    if n is None:
        return ""
    mb = n / (1024 * 1024)
    if mb >= 1024 * 10:
        return f"{mb / 1024:.1f} GB"
    return f"{mb:,.1f} MB"


def fmt_rate_mb(n):
    if n is None:
        return "—"
    return f"{n / (1024 * 1024):.1f} MB/s"


def fmt_rate(n):
    """Bytes/s -> Windows-like 'Kbps/Mbps' for network, 'KB/s' for disks."""
    if n is None:
        return "—"
    if n < 1024:
        return f"{n:.0f} B/s"
    if n < 1024 * 1024:
        return f"{n / 1024:.1f} KB/s"
    return f"{n / (1024 * 1024):.1f} MB/s"


def fmt_bits(n):
    bits = (n or 0) * 8
    if bits < 1000:
        return f"{bits:.0f} bps"
    if bits < 1e6:
        return f"{bits / 1e3:.1f} Kbps"
    if bits < 1e9:
        return f"{bits / 1e6:.1f} Mbps"
    return f"{bits / 1e9:.2f} Gbps"


def fmt_pct(v):
    return f"{v:.1f}%" if v is not None else ""


def fmt_cpu_time(s):
    s = int(s)
    return f"{s // 3600}:{s // 60 % 60:02d}:{s % 60:02d}"


def heat_color(frac):
    """Pumpkin heat-map tint: the palette Highlight mixed into Base."""
    pal = QApplication.palette()
    base = pal.color(QPalette.ColorRole.Base)
    hi = pal.color(QPalette.ColorGroup.Active, QPalette.ColorRole.Highlight)
    t = 0.10 + 0.55 * max(0.0, min(1.0, frac))
    return QColor(round(base.red() + (hi.red() - base.red()) * t),
                  round(base.green() + (hi.green() - base.green()) * t),
                  round(base.blue() + (hi.blue() - base.blue()) * t))


def icon_for(name, fallback="application-x-executable"):
    if name and os.path.isabs(name) and os.path.exists(name):
        return QIcon(name)
    ic = QIcon.fromTheme(name) if name else QIcon()
    if ic.isNull():
        ic = QIcon.fromTheme(fallback)
    return ic


class HeatDelegate(QStyledItemDelegate):
    """Fills cells that carry HEAT_ROLE with the tint before the normal paint,
    so the tint shows under every style (some ignore BackgroundRole)."""

    def paint(self, painter, option, index):
        heat = index.data(HEAT_ROLE)
        if heat is not None and not (option.state & QStyle.StateFlag.State_Selected):
            painter.fillRect(option.rect, heat_color(heat))
        super().paint(painter, option, index)

    def sizeHint(self, option, index):
        sz = super().sizeHint(option, index)
        sz.setHeight(max(sz.height(), option.fontMetrics.height() + 12))
        return sz


# ------------------------------------------------------------ process tree ---

PROC_COLUMNS = ["Name", "Status", "CPU", "Memory", "Disk", "Network"]


class _Node:
    __slots__ = ("kind", "data", "parent", "children", "row", "key")

    def __init__(self, kind, data, parent, key):
        self.kind, self.data, self.parent, self.key = kind, data, parent, key
        self.children = []
        self.row = 0


class ProcessTreeModel(QAbstractItemModel):
    def __init__(self, parent=None):
        super().__init__(parent)
        self.root = _Node("root", None, None, "")
        self.groups = []
        self.filter = ""
        self.sort_col, self.sort_order = 2, Qt.SortOrder.DescendingOrder
        self.totals = {"cpu": 0.0, "mem": 0.0, "disk": 0.0, "net": 0.0}
        self.mem_total = 1
        self._icons = {}

    # -- data in --
    def set_groups(self, groups, mem_total=None):
        self.groups = groups
        if mem_total:
            self.mem_total = mem_total
        self._rebuild()

    def set_filter(self, text):
        self.filter = text.strip().lower()
        self._rebuild()

    def sort(self, column, order=Qt.SortOrder.AscendingOrder):
        self.sort_col, self.sort_order = column, order
        self._rebuild()

    def _sort_key(self, item):
        c = self.sort_col
        if c == 0:
            return (item["name"] if "name" in item else "").lower()
        if c == 1:
            return item.get("status", "")
        if c == 2:
            return item.get("cpu", 0.0)
        if c == 3:
            return item.get("mem", 0)
        if c == 4:
            return item.get("disk") or 0.0
        return 0

    def _match(self, g):
        f = self.filter
        if not f:
            return True
        if f in g["name"].lower():
            return True
        return any(f in P.display_name(p).lower() or f == str(p["pid"]) for p in g["procs"])

    def _rebuild(self):
        self.beginResetModel()
        root = _Node("root", None, None, "")
        rev = self.sort_order == Qt.SortOrder.DescendingOrder
        for sec in (P.SECTION_APPS, P.SECTION_WINDOWS, P.SECTION_BACKGROUND, P.SECTION_SYSTEM):
            gs = [g for g in self.groups if g["section"] == sec and self._match(g)]
            if not gs:
                continue
            sn = _Node("section", {"name": f"{P.SECTION_NAMES[sec]} ({len(gs)})", "section": sec},
                       root, f"section:{sec}")
            sn.row = len(root.children)
            root.children.append(sn)
            gs.sort(key=self._sort_key, reverse=rev)
            for g in gs:
                gn = _Node("group", g, sn, g["key"])
                gn.row = len(sn.children)
                sn.children.append(gn)
                if len(g["procs"]) > 1 or g["section"] == P.SECTION_WINDOWS:
                    for p in sorted(g["procs"], key=lambda p: self._sort_key(dict(p, name=P.display_name(p))),
                                    reverse=rev):
                        pn = _Node("proc", p, gn, f"pid:{p['pid']}:{g['key']}")
                        pn.row = len(gn.children)
                        gn.children.append(pn)
        self.root = root
        self.endResetModel()

    # -- lookup --
    def node(self, index):
        return index.internalPointer() if index.isValid() else self.root

    def index_for_key(self, key, parent=QModelIndex()):
        pn = self.node(parent)
        for n in pn.children:
            idx = self.createIndex(n.row, 0, n)
            if n.key == key:
                return idx
            if n.children:
                found = self.index_for_key(key, idx)
                if found.isValid():
                    return found
        return QModelIndex()

    def group_of(self, index):
        n = self.node(index)
        if n.kind == "group":
            return n.data
        if n.kind == "proc":
            return n.parent.data
        return None

    # -- Qt API --
    def index(self, row, column, parent=QModelIndex()):
        pn = self.node(parent)
        if 0 <= row < len(pn.children):
            return self.createIndex(row, column, pn.children[row])
        return QModelIndex()

    def parent(self, index):
        if not index.isValid():
            return QModelIndex()
        n = index.internalPointer()
        p = n.parent
        if p is None or p is self.root:
            return QModelIndex()
        return self.createIndex(p.row, 0, p)

    def rowCount(self, parent=QModelIndex()):
        if parent.isValid() and parent.column() != 0:
            return 0
        return len(self.node(parent).children)

    def columnCount(self, parent=QModelIndex()):
        return len(PROC_COLUMNS)

    def headerData(self, section, orientation, role=Qt.ItemDataRole.DisplayRole):
        if orientation != Qt.Orientation.Horizontal:
            return None
        if role == Qt.ItemDataRole.DisplayRole:
            t = self.totals
            tops = {2: f"{t['cpu']:.0f}%", 3: f"{t['mem']:.0f}%", 4: f"{t['disk']:.0f}%",
                    5: f"{t['net']:.0f}%"}
            return f"{tops.get(section, '')}\n{PROC_COLUMNS[section]}"
        if role == Qt.ItemDataRole.TextAlignmentRole:
            return int(RIGHT if section >= 2 else LEFT)
        return None

    def flags(self, index):
        n = self.node(index)
        if n.kind == "section":
            return Qt.ItemFlag.ItemIsEnabled
        return Qt.ItemFlag.ItemIsEnabled | Qt.ItemFlag.ItemIsSelectable

    def _icon(self, g):
        key = g["icon"] or ("wine" if g["section"] == P.SECTION_WINDOWS else "")
        if key not in self._icons:
            fb = "application-x-ms-dos-executable" if g["section"] == P.SECTION_WINDOWS else \
                "application-x-executable"
            self._icons[key] = icon_for(key, fb)
        return self._icons[key]

    def data(self, index, role=Qt.ItemDataRole.DisplayRole):
        if not index.isValid():
            return None
        n = index.internalPointer()
        c = index.column()
        if role == KEY_ROLE:
            return n.key
        if role == KIND_ROLE:
            return n.kind
        if n.kind == "section":
            if role == Qt.ItemDataRole.DisplayRole and c == 0:
                return n.data["name"]
            if role == Qt.ItemDataRole.FontRole:
                f = QFont(QApplication.font())
                f.setBold(True)
                return f
            return None
        d = n.data
        is_group = n.kind == "group"
        if role == Qt.ItemDataRole.DisplayRole:
            if c == 0:
                if is_group:
                    cnt = len(d["procs"])
                    return f"{d['name']} ({cnt})" if cnt > 1 else d["name"]
                return P.display_name(d)
            if c == 1:
                return d.get("status", "")
            if c == 2:
                return fmt_pct(d["cpu"])
            if c == 3:
                return fmt_mem(d["mem"])
            if c == 4:
                return fmt_rate_mb(d["disk"])
            if c == 5:
                return "—"
        if role == Qt.ItemDataRole.TextAlignmentRole:
            return int(RIGHT if c >= 2 else LEFT)
        if role == Qt.ItemDataRole.DecorationRole and c == 0 and is_group:
            return self._icon(d)
        if role == Qt.ItemDataRole.ToolTipRole and c == 0:
            if is_group:
                return "\n".join(f"{p['pid']}  {' '.join(p['cmdline'])[:120] or p['name']}"
                                 for p in d["procs"][:20])
            return " ".join(d.get("cmdline") or []) or d["name"]
        if role == HEAT_ROLE and c in (2, 3, 4, 5):
            if c == 2:
                return d["cpu"] / 50.0
            if c == 3:
                return d["mem"] / (self.mem_total * 0.25)
            if c == 4:
                return (d["disk"] or 0.0) / (20 * 1024 * 1024)
            return 0.0
        return None


# ------------------------------------------------------------- flat table ---

class TableModel(QAbstractTableModel):
    """Rows of dicts; columns: list of (title, key, formatter or None, align)."""

    def __init__(self, columns, key="id", search_keys=None, heat=None, parent=None):
        super().__init__(parent)
        self.columns = columns
        self.key = key
        self.search_keys = search_keys or [c[1] for c in columns]
        self.heat = heat or {}
        self.all_rows = []
        self.rows = []
        self.filter = ""
        self.sort_col, self.sort_order = 0, Qt.SortOrder.AscendingOrder

    def set_rows(self, rows):
        self.all_rows = rows
        self._rebuild()

    def set_filter(self, text):
        self.filter = text.strip().lower()
        self._rebuild()

    def sort(self, column, order=Qt.SortOrder.AscendingOrder):
        self.sort_col, self.sort_order = column, order
        self._rebuild()

    def _rebuild(self):
        self.beginResetModel()
        f = self.filter
        rows = [r for r in self.all_rows
                if not f or any(f in str(r.get(k, "")).lower() for k in self.search_keys)]
        k = self.columns[self.sort_col][1]

        def sk(r):
            v = r.get(k)
            if v is None:
                return (1, "")
            return (0, v.lower() if isinstance(v, str) else v)
        try:
            rows.sort(key=sk, reverse=self.sort_order == Qt.SortOrder.DescendingOrder)
        except TypeError:
            rows.sort(key=lambda r: str(r.get(k)))
        self.rows = rows
        self.endResetModel()

    def row_for_key(self, key):
        for i, r in enumerate(self.rows):
            if r.get(self.key) == key:
                return i
        return -1

    def rowCount(self, parent=QModelIndex()):
        return 0 if parent.isValid() else len(self.rows)

    def columnCount(self, parent=QModelIndex()):
        return 0 if parent.isValid() else len(self.columns)

    def headerData(self, section, orientation, role=Qt.ItemDataRole.DisplayRole):
        if orientation == Qt.Orientation.Horizontal:
            if role == Qt.ItemDataRole.DisplayRole:
                return self.columns[section][0]
            if role == Qt.ItemDataRole.TextAlignmentRole:
                return int(self.columns[section][3])
        return None

    def data(self, index, role=Qt.ItemDataRole.DisplayRole):
        if not index.isValid():
            return None
        r = self.rows[index.row()]
        title, k, fmt, align = self.columns[index.column()]
        if role == Qt.ItemDataRole.DisplayRole:
            v = r.get(k)
            return fmt(v) if fmt else ("" if v is None else str(v))
        if role == Qt.ItemDataRole.TextAlignmentRole:
            return int(align)
        if role == Qt.ItemDataRole.ToolTipRole:
            v = r.get(k)
            return fmt(v) if fmt else ("" if v is None else str(v))
        if role == Qt.ItemDataRole.DecorationRole and index.column() == 0 and r.get("_icon") is not None:
            return r["_icon"]
        if role == KEY_ROLE:
            return r.get(self.key)
        if role == HEAT_ROLE and k in self.heat:
            return self.heat[k](r.get(k) or 0)
        return None
