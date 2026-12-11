"""Portals Task Manager: the window and its pages.

Layout follows Windows 11 Task Manager: a header with the title and a search
box, a navigation list on the left (Processes, Performance, App history,
Startup apps, Users, Details, Services) and per-page command buttons. The
sampling (reading /proc) runs in a worker thread once a second; the views keep
selection, expansion and scroll position across refreshes.
"""
import os
import sys
import time

from PySide6.QtCore import QItemSelectionModel, QModelIndex, QSize, Qt, QTimer
from PySide6.QtGui import QAction, QFont, QKeySequence, QPalette
from PySide6.QtWidgets import (QAbstractItemView, QApplication, QFrame, QGridLayout, QHBoxLayout,
                               QHeaderView, QInputDialog, QLabel, QLineEdit, QListWidget,
                               QListWidgetItem, QMainWindow, QMenu, QMessageBox, QPushButton,
                               QScrollArea, QSizePolicy, QStackedWidget, QTableView, QTreeView,
                               QVBoxLayout, QWidget)

from .. import ui
from . import actions as A
from . import procs as P
from . import services as S
from . import startup as ST
from .graph import CompositionBar, LineGraph
from .models import (KEY_ROLE, LEFT, RIGHT, HeatDelegate, ProcessTreeModel, TableModel, fmt_bits,
                     fmt_cpu_time, fmt_mem, fmt_pct, fmt_rate, icon_for)
from .sampler import Sampler

APP_NAME = "Task Manager"
DESKTOP_ID = "portals-taskmgr"
USAGE = """usage: portals taskmgr [--page NAME]

Open Task Manager. NAME: processes, performance, history, startup, users,
details, services.
"""


# --------------------------------------------- dialogs (tests replace these) ---

def ask_yes_no(parent, title, text, yes="Yes", no="Cancel"):
    box = QMessageBox(parent)
    box.setIcon(QMessageBox.Icon.Warning)
    box.setWindowTitle(title)
    box.setText(text)
    yes_btn = box.addButton(yes, QMessageBox.ButtonRole.AcceptRole)
    box.addButton(no, QMessageBox.ButtonRole.RejectRole)
    box.setDefaultButton(yes_btn)
    box.exec()
    return box.clickedButton() is yes_btn


def show_error(parent, title, text):
    QMessageBox.warning(parent, title, text)


def ask_text(parent, title, label):
    text, ok = QInputDialog.getText(parent, title, label)
    return text if ok else None


# ---------------------------------------------------------------- helpers ---

def fmt_uptime(s):
    s = int(s)
    return f"{s // 86400}:{s // 3600 % 24:02d}:{s // 60 % 60:02d}:{s % 60:02d}"


def fmt_size(n):
    return ui.human_size(n) if n else "—"


def scaled_font(widget, scale, bold=False):
    f = QFont(widget.font())
    if f.pointSizeF() > 0:
        f.setPointSizeF(f.pointSizeF() * scale)
    f.setBold(bold)
    return f


class Stat(QWidget):
    """Muted caption above a large value (the Windows stats block)."""

    def __init__(self, caption, big=True, parent=None):
        super().__init__(parent)
        lay = QVBoxLayout(self)
        lay.setContentsMargins(0, 0, 12, 4)
        lay.setSpacing(0)
        self.caption = ui.muted_label(caption)
        self.caption.setWordWrap(False)
        self.value = QLabel("—")
        if big:
            self.value.setFont(scaled_font(self.value, 1.45))
        lay.addWidget(self.caption)
        lay.addWidget(self.value)

    def set(self, text):
        if self.value.text() != text:
            self.value.setText(text)


class InfoGrid(QWidget):
    """Right-hand 'Base speed: ...' list of static facts."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.grid = QGridLayout(self)
        self.grid.setContentsMargins(0, 0, 0, 0)
        self.grid.setHorizontalSpacing(16)
        self.grid.setVerticalSpacing(2)
        self.values = {}

    def set(self, key, value):
        if key not in self.values:
            row = len(self.values)
            self.grid.addWidget(ui.muted_label(key + ":"), row, 0)
            lbl = QLabel()
            self.grid.addWidget(lbl, row, 1)
            self.values[key] = lbl
        self.values[key].setText(str(value))


def command_button(text, icon_name=None, primary=False):
    b = ui.primary_button(text) if primary else QPushButton(text)
    if icon_name:
        b.setIcon(ui.themed_icon(icon_name, "system-run"))
    return b


# ----------------------------------------------------------------- pages ---

class Page(QWidget):
    title = ""
    icon = "utilities-system-monitor"

    def __init__(self, win):
        super().__init__()
        self.win = win
        outer = QVBoxLayout(self)
        outer.setContentsMargins(20, 8, 20, 12)
        outer.setSpacing(10)
        bar = QHBoxLayout()
        bar.setSpacing(6)
        self.heading = ui.heading(self.title, 1.35)
        bar.addWidget(self.heading)
        bar.addStretch(1)
        self.bar = bar
        outer.addLayout(bar)
        self.body = QVBoxLayout()
        self.body.setSpacing(8)
        outer.addLayout(self.body, 1)

    def add_command(self, button):
        self.bar.addWidget(button)
        return button

    def apply_sample(self, s):
        pass

    def set_filter(self, text):
        pass

    def activated(self):
        pass


def _setup_view(view):
    view.setSelectionBehavior(QAbstractItemView.SelectionBehavior.SelectRows)
    view.setSelectionMode(QAbstractItemView.SelectionMode.SingleSelection)
    view.setSortingEnabled(True)
    view.setContextMenuPolicy(Qt.ContextMenuPolicy.CustomContextMenu)
    view.setItemDelegate(HeatDelegate(view))
    view.setFrameShape(QFrame.Shape.NoFrame)
    view.setEditTriggers(QAbstractItemView.EditTrigger.NoEditTriggers)
    view.header().setHighlightSections(False) if isinstance(view, QTreeView) else \
        view.horizontalHeader().setHighlightSections(False)


class TablePage(Page):
    """A page with a flat sortable table that keeps its selection across reloads."""

    def make_table(self, model, sort_col=0, order=Qt.SortOrder.AscendingOrder):
        self.model = model
        self.view = QTableView()
        self.view.setModel(model)
        _setup_view(self.view)
        self.view.verticalHeader().hide()
        self.view.setShowGrid(False)
        self.view.setWordWrap(False)
        self.view.verticalHeader().setDefaultSectionSize(self.view.fontMetrics().height() + 10)
        hh = self.view.horizontalHeader()
        hh.setSectionsMovable(True)
        hh.setStretchLastSection(True)
        hh.setDefaultAlignment(LEFT)
        self.view.sortByColumn(sort_col, order)
        self.view.customContextMenuRequested.connect(self.context_menu)
        self.view.selectionModel().selectionChanged.connect(lambda *_: self.update_buttons())
        self.body.addWidget(self.view, 1)

    def selected(self):
        idx = self.view.currentIndex()
        if not idx.isValid() or not self.view.selectionModel().isRowSelected(idx.row(), QModelIndex()):
            return None
        return self.model.rows[idx.row()]

    def set_rows(self, rows):
        cur = self.selected()
        key = cur.get(self.model.key) if cur else None
        sb = self.view.verticalScrollBar().value()
        self.model.set_rows(rows)
        if key is not None:
            r = self.model.row_for_key(key)
            if r >= 0:
                self.view.selectionModel().setCurrentIndex(
                    self.model.index(r, 0),
                    QItemSelectionModel.SelectionFlag.ClearAndSelect | QItemSelectionModel.SelectionFlag.Rows)
        self.view.verticalScrollBar().setValue(sb)
        self.update_buttons()

    def set_filter(self, text):
        self.model.filter = text.strip().lower()
        self.set_rows(self.model.all_rows)

    def context_menu(self, pos):
        pass

    def update_buttons(self):
        pass


# --------------------------------------------------------------- processes ---

class ProcessesPage(Page):
    title = "Processes"
    icon = "view-list-tree"

    def __init__(self, win):
        super().__init__(win)
        self.add_command(command_button("Run new task", "system-run")).clicked.connect(win.run_new_task)
        self.end_btn = self.add_command(command_button("End task", "process-stop"))
        self.end_btn.clicked.connect(self.end_task)
        self.model = ProcessTreeModel(self)
        self.view = QTreeView()
        self.view.setModel(self.model)
        _setup_view(self.view)
        self.view.setUniformRowHeights(True)
        self.view.setAnimated(False)
        self.view.setAllColumnsShowFocus(True)
        hh = self.view.header()
        hh.setStretchLastSection(False)
        hh.setSectionResizeMode(0, QHeaderView.ResizeMode.Stretch)
        for c, w in ((1, 120), (2, 80), (3, 100), (4, 90), (5, 90)):
            hh.setSectionResizeMode(c, QHeaderView.ResizeMode.Interactive)
            hh.resizeSection(c, w)
        hh.setSortIndicator(2, Qt.SortOrder.DescendingOrder)
        self.view.sortByColumn(2, Qt.SortOrder.DescendingOrder)
        self.view.customContextMenuRequested.connect(self.context_menu)
        self.view.doubleClicked.connect(self._toggle)
        self.view.selectionModel().selectionChanged.connect(lambda *_: self.update_buttons())
        self.body.addWidget(self.view, 1)
        self.expanded = set()
        self.view.expanded.connect(lambda i: self.expanded.add(i.data(KEY_ROLE)))
        self.view.collapsed.connect(lambda i: self.expanded.discard(i.data(KEY_ROLE)))
        self.update_buttons()

    def _toggle(self, idx):
        idx = idx.siblingAtColumn(0)
        if self.model.rowCount(idx):
            self.view.setExpanded(idx, not self.view.isExpanded(idx))

    def selected_key(self):
        idx = self.view.currentIndex()
        if idx.isValid() and self.view.selectionModel().isSelected(idx):
            return idx.siblingAtColumn(0).data(KEY_ROLE)
        return None

    def _refresh(self, fn):
        key = self.selected_key()
        sb = self.view.verticalScrollBar().value()
        expanded = set(self.expanded)
        fn()
        self.view.blockSignals(True)
        root = QModelIndex()
        for r in range(self.model.rowCount(root)):
            sec = self.model.index(r, 0, root)
            self.view.setFirstColumnSpanned(r, root, True)
            self.view.setExpanded(sec, sec.data(KEY_ROLE) not in self.win.collapsed_sections)
            for g in range(self.model.rowCount(sec)):
                gi = self.model.index(g, 0, sec)
                if gi.data(KEY_ROLE) in expanded:
                    self.view.setExpanded(gi, True)
        self.view.blockSignals(False)
        self.expanded = expanded
        if key:
            idx = self.model.index_for_key(key)
            if idx.isValid():
                self.view.selectionModel().setCurrentIndex(
                    idx, QItemSelectionModel.SelectionFlag.ClearAndSelect | QItemSelectionModel.SelectionFlag.Rows)
        self.view.verticalScrollBar().setValue(sb)
        self.update_buttons()

    def apply_sample(self, s):
        sysd = s["system"]
        mem = sysd["memory"]
        t = self.model.totals
        t["cpu"] = sysd["cpu"]
        t["mem"] = 100.0 * mem["used"] / mem["total"] if mem["total"] else 0.0
        t["disk"] = max((d["active"] for d in sysd["disks"]), default=0.0)
        t["net"] = 0.0
        self._refresh(lambda: self.model.set_groups(s["groups"], mem["total"]))

    def set_filter(self, text):
        self._refresh(lambda: self.model.set_filter(text))

    def current_target(self):
        """(kind, group, proc) for the selection, or None."""
        idx = self.view.currentIndex()
        if not idx.isValid() or not self.view.selectionModel().isSelected(idx):
            return None
        n = self.model.node(idx)
        if n.kind == "group":
            return ("group", n.data, None)
        if n.kind == "proc":
            return ("proc", n.parent.data, n.data)
        return None

    def update_buttons(self):
        self.end_btn.setEnabled(self.current_target() is not None)

    def end_task(self):
        t = self.current_target()
        if not t:
            return
        kind, g, p = t
        if kind == "proc":
            self.win.end_pids([p["pid"]], P.display_name(p))
        elif g.get("capsule"):
            self.win.end_capsule(g["capsule"], g["name"], g["pids"])
        else:
            self.win.end_pids(g["pids"], g["name"])

    def context_menu(self, pos):
        t = self.current_target()
        if not t:
            return
        kind, g, p = t
        m = QMenu(self)
        m.addAction(ui.themed_icon("process-stop", "edit-delete"), "End task", self.end_task)
        if kind == "group" and g.get("capsule"):
            m.addAction("End all processes in this group",
                        lambda: self.win.end_pids(g["pids"], g["name"]))
        target = p or (g["procs"][0] if g["procs"] else None)
        loc = P.process_location(target) if target else ""
        a = m.addAction(ui.themed_icon("folder-open", "folder"), "Open file location",
                        lambda: self.win.actions.open_location(loc))
        a.setEnabled(bool(loc))
        if target:
            m.addAction("Go to details", lambda: self.win.go_details(target["pid"]))
        m.exec(self.view.viewport().mapToGlobal(pos))


# ------------------------------------------------------------- performance ---

class DeviceItem(QWidget):
    """Left-hand entry on the Performance page: sparkline + name + value."""

    def __init__(self, title, maximum=100.0):
        super().__init__()
        lay = QHBoxLayout(self)
        lay.setContentsMargins(6, 6, 6, 6)
        lay.setSpacing(10)
        self.graph = LineGraph(maximum, mini=True)
        lay.addWidget(self.graph)
        col = QVBoxLayout()
        col.setSpacing(0)
        self.name = QLabel(title)
        self.name.setFont(scaled_font(self.name, 1.1))
        self.sub = ui.muted_label("")
        self.sub.setWordWrap(False)
        self.sub2 = ui.muted_label("")
        self.sub2.setWordWrap(False)
        col.addWidget(self.name)
        col.addWidget(self.sub)
        col.addWidget(self.sub2)
        col.addStretch(1)
        lay.addLayout(col, 1)

    def set(self, sub, sub2=""):
        self.sub.setText(sub)
        self.sub2.setText(sub2)
        self.sub2.setVisible(bool(sub2))


class DetailPanel(QWidget):
    """Right-hand panel: big title, model on the right, graph(s), stats."""

    def __init__(self, title, model=""):
        super().__init__()
        self.lay = QVBoxLayout(self)
        self.lay.setContentsMargins(0, 0, 0, 0)
        self.lay.setSpacing(6)
        top = QHBoxLayout()
        self.title = ui.heading(title, 1.9, bold=False)
        self.model_lbl = QLabel(model)
        self.model_lbl.setFont(scaled_font(self.model_lbl, 1.15))
        top.addWidget(self.title)
        top.addStretch(1)
        top.addWidget(self.model_lbl, 0, Qt.AlignmentFlag.AlignBottom)
        self.lay.addLayout(top)
        self.stats_row = QHBoxLayout()
        self.stats_grid = QGridLayout()
        self.stats_grid.setHorizontalSpacing(6)
        self.stats_grid.setVerticalSpacing(6)
        self.info = InfoGrid()
        self.stats_row.addLayout(self.stats_grid, 3)
        self.stats_row.addSpacing(16)
        self.stats_row.addWidget(self.info, 2, Qt.AlignmentFlag.AlignTop)

    def add_graph(self, graph, top_left, top_right="", bottom_left="60 seconds", bottom_right="0",
                  stretch=3):
        graph.top_left, graph.top_right = top_left, top_right
        graph.bottom_left, graph.bottom_right = bottom_left, bottom_right
        self.lay.addWidget(graph, stretch)
        return graph

    def finish(self):
        self.lay.addLayout(self.stats_row)

    def add_stat(self, caption, row, col, big=True):
        s = Stat(caption, big)
        self.stats_grid.addWidget(s, row, col)
        return s


class CpuPanel(DetailPanel):
    def __init__(self):
        super().__init__("CPU")
        self.graph = self.add_graph(LineGraph(100.0), "% Utilization over 60 seconds", "100%")
        self.cores_box = QWidget()
        self.cores_grid = QGridLayout(self.cores_box)
        self.cores_grid.setContentsMargins(0, 0, 0, 0)
        self.cores_grid.setSpacing(4)
        self.cores = []
        self.lay.addWidget(self.cores_box, 3)
        self.cores_box.hide()
        opt = QHBoxLayout()
        self.per_core = QPushButton("Show logical processors")
        self.per_core.setCheckable(True)
        self.per_core.toggled.connect(self.set_per_core)
        opt.addStretch(1)
        opt.addWidget(self.per_core)
        self.lay.addLayout(opt)
        self.util = self.add_stat("Utilization", 0, 0)
        self.speed = self.add_stat("Speed", 0, 1)
        self.procs = self.add_stat("Processes", 1, 0)
        self.threads = self.add_stat("Threads", 1, 1)
        self.uptime = self.add_stat("Up time", 2, 0)
        self.finish()

    def set_per_core(self, on):
        self.graph.setVisible(not on)
        self.cores_box.setVisible(on)
        self.per_core.setText("Show overall utilization" if on else "Show logical processors")

    def update_sample(self, s):
        self.graph.push(s["cpu"])
        n = len(s["cpus"])
        if len(self.cores) != n:
            for g in self.cores:
                g.setParent(None)
                g.deleteLater()
            self.cores = []
            cols = max(1, int(n ** 0.5 + 0.999))
            for i in range(n):
                g = LineGraph(100.0, labels=False)
                g.setMinimumSize(40, 30)
                self.cores_grid.addWidget(g, i // cols, i % cols)
                self.cores.append(g)
        for g, v in zip(self.cores, s["cpus"]):
            g.push(v)
        ci = s["cpuinfo"]
        self.model_lbl.setText(ci.get("model") or "")
        self.util.set(f"{s['cpu']:.0f}%")
        self.speed.set(f"{s['speed_ghz']:.2f} GHz" if s.get("speed_ghz") else "—")
        self.procs.set(str(s.get("processes", "—")))
        self.threads.set(str(s.get("threads", "—")))
        self.uptime.set(fmt_uptime(s["uptime"]))
        if ci.get("base_ghz"):
            self.info.set("Base speed", f"{ci['base_ghz']:.2f} GHz")
        self.info.set("Sockets", ci.get("sockets") or 1)
        if ci.get("cores"):
            self.info.set("Cores", ci["cores"])
        self.info.set("Logical processors", ci.get("logical", n))


class MemoryPanel(DetailPanel):
    def __init__(self):
        super().__init__("Memory")
        self.graph = self.add_graph(LineGraph(100.0), "Memory usage", "")
        self.lay.addWidget(ui.muted_label("Memory composition"))
        self.bar = CompositionBar()
        self.lay.addWidget(self.bar)
        self.inuse = self.add_stat("In use", 0, 0)
        self.avail = self.add_stat("Available", 0, 1)
        self.committed = self.add_stat("Committed", 1, 0)
        self.cached = self.add_stat("Cached", 1, 1)
        self.swap = self.add_stat("Swap in use", 2, 0)
        self.zram = self.add_stat("Compressed (zram)", 2, 1)
        self.finish()

    def update_sample(self, s):
        m = s["memory"]
        tot = m["total"] or 1
        self.graph.push(100.0 * m["used"] / tot)
        self.graph.top_right = ui.human_size(tot)
        self.model_lbl.setText(f"{ui.human_size(tot)}")
        self.bar.set_parts([(m["used"] / tot, 170), (min(m["cached"], m["available"]) / tot, 70)])
        self.inuse.set(ui.human_size(m["used"]))
        self.avail.set(ui.human_size(m["available"]))
        self.committed.set(f"{ui.human_size(m['committed'])} / {ui.human_size(m['commit_limit'])}")
        self.cached.set(ui.human_size(m["cached"]))
        self.swap.set(f"{ui.human_size(m['swap_used'])} / {ui.human_size(m['swap_total'])}"
                      if m["swap_total"] else "No swap")
        z = s.get("zram") or []
        if z:
            orig = sum(x["orig"] for x in z)
            compr = sum(x["compr"] for x in z)
            self.zram.set(f"{ui.human_size(orig)} → {ui.human_size(compr)}" if orig else "0 bytes")
        else:
            self.zram.set("Off")
        self.info.set("Total", ui.human_size(tot))
        self.info.set("Shared", ui.human_size(m["shmem"]))
        self.info.set("Free", ui.human_size(m["free"]))


class DiskPanel(DetailPanel):
    def __init__(self, title, name):
        super().__init__(title)
        self.name = name
        self.active = self.add_graph(LineGraph(100.0), "Active time", "100%", stretch=3)
        self.rate = self.add_graph(LineGraph(None), "Disk transfer rate", "", stretch=2)
        self.a = self.add_stat("Active time", 0, 0)
        self.r = self.add_stat("Read speed", 1, 0)
        self.w = self.add_stat("Write speed", 1, 1)
        self.finish()

    def update_sample(self, d):
        self.active.push(d["active"])
        self.rate.push(d["read"], d["write"])
        self.rate.top_right = fmt_rate(self.rate.scale())
        self.model_lbl.setText(d.get("model") or d["name"])
        self.a.set(f"{d['active']:.0f}%")
        self.r.set(fmt_rate(d["read"]))
        self.w.set(fmt_rate(d["write"]))
        self.info.set("Capacity", fmt_size(d.get("size")))
        self.info.set("Type", d.get("type") or "—")
        self.info.set("Device", "/dev/" + d["name"])


class NetPanel(DetailPanel):
    def __init__(self, title, name):
        super().__init__(title)
        self.name = name
        self.graph = self.add_graph(LineGraph(None), "Throughput", "")
        self.s = self.add_stat("Send", 0, 0)
        self.r = self.add_stat("Receive", 0, 1)
        self.finish()

    def update_sample(self, d):
        self.graph.push(d["recv"], d["send"])
        self.graph.top_right = fmt_bits(self.graph.scale())
        self.model_lbl.setText(d["name"])
        self.s.set(fmt_bits(d["send"]))
        self.r.set(fmt_bits(d["recv"]))
        self.info.set("Adapter name", d["name"])
        self.info.set("Connection type", d["kind"])


class GpuPanel(DetailPanel):
    def __init__(self, title, card):
        super().__init__(title)
        self.card = card
        self.graph = self.add_graph(LineGraph(100.0), "Utilization", "100%")
        self.u = self.add_stat("Utilization", 0, 0)
        self.m = self.add_stat("Dedicated memory", 0, 1)
        self.finish()

    def update_sample(self, g):
        self.graph.push(g.get("busy", 0.0))
        self.model_lbl.setText(f"{g.get('vendor', '')} ({g['card']})")
        if "freq_mhz" in g:
            self.graph.top_left = "Clock speed (% of maximum)"
            self.u.caption.setText("Clock speed")
            self.u.set(f"{g['freq_mhz']} MHz")
            self.m.set(f"max {g['max_mhz']} MHz")
        else:
            self.u.set(f"{g.get('busy', 0):.0f}%")
            if g.get("vram_total"):
                self.m.set(f"{ui.human_size(g.get('vram_used', 0))} / {ui.human_size(g['vram_total'])}")


class PerformancePage(Page):
    title = "Performance"
    icon = "office-chart-area"

    def __init__(self, win):
        super().__init__(win)
        self.add_command(command_button("Run new task", "system-run")).clicked.connect(win.run_new_task)
        row = QHBoxLayout()
        row.setSpacing(16)
        self.devices = QListWidget()
        self.devices.setFixedWidth(250)
        self.devices.setFrameShape(QFrame.Shape.NoFrame)
        self.devices.setVerticalScrollMode(QAbstractItemView.ScrollMode.ScrollPerPixel)
        self.stack = QStackedWidget()
        row.addWidget(self.devices)
        row.addWidget(self.stack, 1)
        self.body.addLayout(row, 1)
        self.items = {}     # key -> (DeviceItem, panel)
        self.devices.currentRowChanged.connect(self.stack.setCurrentIndex)
        self.cpu = self._add("cpu", "CPU", CpuPanel())
        self.mem = self._add("mem", "Memory", MemoryPanel())
        self.devices.setCurrentRow(0)

    def _add(self, key, title, panel, maximum=100.0):
        item = DeviceItem(title, maximum)
        li = QListWidgetItem()
        li.setSizeHint(QSize(240, 64))
        li.setData(KEY_ROLE, key)
        self.devices.addItem(li)
        self.devices.setItemWidget(li, item)
        self.stack.addWidget(panel)
        self.items[key] = (item, panel)
        return item, panel

    def select(self, key):
        for i in range(self.devices.count()):
            if self.devices.item(i).data(KEY_ROLE) == key:
                self.devices.setCurrentRow(i)

    def apply_sample(self, s):
        sysd = s["system"]
        item, panel = self.cpu
        panel.update_sample(sysd)
        item.graph.push(sysd["cpu"])
        item.set(f"{sysd['cpu']:.0f}%" + (f"  {sysd['speed_ghz']:.2f} GHz" if sysd.get("speed_ghz") else ""))
        item, panel = self.mem
        m = sysd["memory"]
        panel.update_sample(sysd)
        item.graph.push(100.0 * m["used"] / (m["total"] or 1))
        item.set(f"{ui.human_size(m['used'])}/{ui.human_size(m['total'])} "
                 f"({100.0 * m['used'] / (m['total'] or 1):.0f}%)")
        for i, d in enumerate(sysd["disks"]):
            key = "disk:" + d["name"]
            if key not in self.items:
                self._add(key, f"Disk {i} ({d['name']})", DiskPanel(f"Disk {i}", d["name"]))
            item, panel = self.items[key]
            panel.update_sample(d)
            item.graph.push(d["active"])
            item.set(d.get("type") or "Disk", f"{d['active']:.0f}%")
        for d in sysd["nets"]:
            key = "net:" + d["name"]
            if key not in self.items:
                self._add(key, d["kind"], NetPanel(d["kind"], d["name"]), None)
            item, panel = self.items[key]
            panel.update_sample(d)
            item.graph.push(d["recv"], d["send"])
            item.set(d["name"], f"S: {fmt_bits(d['send'])}  R: {fmt_bits(d['recv'])}")
        for i, g in enumerate(sysd.get("gpus") or []):
            key = "gpu:" + g["card"]
            if key not in self.items:
                self._add(key, f"GPU {i}", GpuPanel(f"GPU {i}", g["card"]))
            item, panel = self.items[key]
            panel.update_sample(g)
            item.graph.push(g.get("busy", 0.0))
            item.set(g.get("vendor", ""), f"{g.get('busy', 0):.0f}%")


# ------------------------------------------------------------- app history ---

class HistoryPage(TablePage):
    title = "App history"
    icon = "view-history"

    def __init__(self, win):
        super().__init__(win)
        self.body.addWidget(ui.muted_label(
            "CPU time used by each app since Task Manager was opened."))
        self.make_table(TableModel([("Name", "name", None, LEFT),
                                    ("CPU time", "cpu_time", fmt_cpu_time, RIGHT)], key="key"),
                        1, Qt.SortOrder.DescendingOrder)
        self.view.horizontalHeader().resizeSection(0, 360)

    def apply_sample(self, s):
        rows = []
        for h in s.get("history") or []:
            r = dict(h)
            r["_icon"] = icon_for(h.get("icon"), "application-x-executable")
            rows.append(r)
        self.set_rows(rows)


# ----------------------------------------------------------------- startup ---

class StartupPage(TablePage):
    title = "Startup apps"
    icon = "system-reboot"

    def __init__(self, win):
        super().__init__(win)
        self.toggle_btn = self.add_command(command_button("Disable"))
        self.toggle_btn.clicked.connect(self.toggle)
        self.make_table(TableModel([("Name", "name", None, LEFT), ("Status", "status", None, LEFT),
                                    ("Startup impact", "impact", None, LEFT),
                                    ("Command", "command", None, LEFT)], key="id",
                                   search_keys=["name", "command"]))
        hh = self.view.horizontalHeader()
        hh.resizeSection(0, 280)
        hh.resizeSection(1, 110)
        hh.resizeSection(2, 130)
        self.view.doubleClicked.connect(lambda _i: self.toggle())
        self.loaded = False
        self.update_buttons()

    def activated(self):
        if not self.loaded:
            self.reload()

    def reload(self):
        self.loaded = True
        ui.run_async(ST.list_startup, on_done=self.show_items,
                     on_error=lambda m: show_error(self, APP_NAME, m))

    def show_items(self, items):
        rows = []
        for it in items:
            r = dict(it)
            r["status"] = "Enabled" if it["enabled"] else "Disabled"
            r["_icon"] = icon_for(it.get("icon"), "application-x-executable")
            rows.append(r)
        self.set_rows(rows)

    def update_buttons(self):
        r = self.selected()
        self.toggle_btn.setEnabled(r is not None)
        self.toggle_btn.setText("Enable" if r and not r["enabled"] else "Disable")

    def toggle(self):
        r = self.selected()
        if not r:
            return
        try:
            ST.set_enabled(r, not r["enabled"])
        except OSError as e:
            show_error(self, APP_NAME, f"Could not change {r['name']}: {e}")
            return
        self.show_items(ST.list_startup())

    def context_menu(self, pos):
        r = self.selected()
        if not r:
            return
        m = QMenu(self)
        m.addAction("Enable" if not r["enabled"] else "Disable", self.toggle)
        m.addAction("Open file location", lambda: self.win.actions.open_location(r["file"]))
        m.exec(self.view.viewport().mapToGlobal(pos))


# ------------------------------------------------------------------- users ---

class UsersPage(TablePage):
    title = "Users"
    icon = "system-users"

    def __init__(self, win):
        super().__init__(win)
        self.make_table(TableModel([("User", "name", None, LEFT), ("Status", "status", None, LEFT),
                                    ("Sessions", "sessions", None, LEFT),
                                    ("CPU", "cpu", fmt_pct, RIGHT), ("Memory", "mem", fmt_mem, RIGHT),
                                    ("Processes", "count", None, RIGHT)], key="name",
                                   heat={"cpu": lambda v: v / 50.0}))
        self.view.horizontalHeader().resizeSection(0, 220)
        self.logged = []
        self._t = 0

    def apply_sample(self, s):
        if time.monotonic() - self._t > 10:
            self._t = time.monotonic()
            ui.run_async(A.logged_in_users, on_done=lambda u: setattr(self, "logged", u))
        names = {u["name"] for u in self.logged}
        uid = getattr(self.win.sampler, "my_uid", os.getuid())
        me = next((p["user"] for p in s["procs"] if p["uid"] == uid), None)
        if me:
            names.add(me)
        rows = {}
        for n in names:
            rows[n] = {"name": n, "status": "Active", "cpu": 0.0, "mem": 0, "count": 0,
                       "sessions": ", ".join(sorted({u["terminal"] for u in self.logged
                                                     if u["name"] == n and u["terminal"]}))}
        for p in s["procs"]:
            r = rows.get(p["user"])
            if r:
                r["cpu"] += p["cpu"]
                r["mem"] += p["mem"]
                r["count"] += 1
        self.set_rows(list(rows.values()))


# ----------------------------------------------------------------- details ---

class DetailsPage(TablePage):
    title = "Details"
    icon = "view-list-details"

    def __init__(self, win):
        super().__init__(win)
        self.end_btn = self.add_command(command_button("End task", "process-stop"))
        self.end_btn.clicked.connect(self.end_task)
        self.tree_btn = self.add_command(command_button("End process tree"))
        self.tree_btn.clicked.connect(self.end_tree)
        self.prio_btn = self.add_command(command_button("Set priority"))
        menu = QMenu(self.prio_btn)
        for name, nice in A.PRIORITIES:
            menu.addAction(name, lambda n=nice: self.set_priority(n))
        self.prio_btn.setMenu(menu)
        self.make_table(TableModel([
            ("Name", "dname", None, LEFT), ("PID", "pid", None, RIGHT),
            ("Status", "status", None, LEFT), ("User name", "user", None, LEFT),
            ("CPU", "cpu", fmt_pct, RIGHT), ("Memory (private)", "mem", fmt_mem, RIGHT),
            ("Threads", "threads", None, RIGHT), ("Priority", "priority", None, LEFT),
            ("Command line", "cmd", None, LEFT)], key="pid",
            search_keys=["dname", "pid", "user", "cmd"],
            heat={"cpu": lambda v: v / 50.0}), 4, Qt.SortOrder.DescendingOrder)
        hh = self.view.horizontalHeader()
        for c, w in ((0, 170), (1, 64), (2, 80), (3, 90), (4, 64), (5, 120), (6, 64), (7, 96)):
            hh.resizeSection(c, w)
        self.procs = []
        self.update_buttons()

    def apply_sample(self, s):
        self.procs = s["procs"]
        rows = []
        for p in s["procs"]:
            if p.get("kernel"):
                continue
            r = dict(p)
            r["dname"] = P.display_name(p)
            r["status"] = p["status"] or "Running"
            r["priority"] = A.priority_name(p["nice"])
            r["cmd"] = " ".join(p["cmdline"])
            rows.append(r)
        self.set_rows(rows)

    def update_buttons(self):
        on = self.selected() is not None
        for b in (self.end_btn, self.tree_btn, self.prio_btn):
            b.setEnabled(on)

    def select_pid(self, pid):
        r = self.model.row_for_key(pid)
        if r >= 0:
            self.view.selectionModel().setCurrentIndex(
                self.model.index(r, 0),
                QItemSelectionModel.SelectionFlag.ClearAndSelect | QItemSelectionModel.SelectionFlag.Rows)
            self.view.scrollTo(self.model.index(r, 0))

    def end_task(self):
        r = self.selected()
        if r:
            self.win.end_pids([r["pid"]], r["dname"])

    def end_tree(self):
        r = self.selected()
        if r:
            pids = P.descendants(self.procs, r["pid"])
            self.win.end_pids(pids, r["dname"], tree=True)

    def set_priority(self, nice):
        r = self.selected()
        if not r:
            return
        ok, msg = self.win.actions.set_priority(r["pid"], nice)
        if not ok:
            show_error(self, APP_NAME, f"Could not change the priority of {r['dname']}.\n{msg}")

    def context_menu(self, pos):
        r = self.selected()
        if not r:
            return
        m = QMenu(self)
        m.addAction("End task", self.end_task)
        m.addAction("End process tree", self.end_tree)
        pm = ui.submenu(m, "Set priority")
        for name, nice in A.PRIORITIES:
            a = pm.addAction(name, lambda n=nice: self.set_priority(n))
            a.setCheckable(True)
            a.setChecked(name == r["priority"])
        loc = P.process_location(r)
        a = m.addAction("Open file location", lambda: self.win.actions.open_location(loc))
        a.setEnabled(bool(loc))
        m.exec(self.view.viewport().mapToGlobal(pos))


# ---------------------------------------------------------------- services ---

class ServicesPage(TablePage):
    title = "Services"
    icon = "preferences-system-services"

    def __init__(self, win):
        super().__init__(win)
        self.start_btn = self.add_command(command_button("Start", "media-playback-start"))
        self.stop_btn = self.add_command(command_button("Stop", "media-playback-stop"))
        self.restart_btn = self.add_command(command_button("Restart", "view-refresh"))
        self.start_btn.clicked.connect(lambda: self.control("start"))
        self.stop_btn.clicked.connect(lambda: self.control("stop"))
        self.restart_btn.clicked.connect(lambda: self.control("restart"))
        self.make_table(TableModel([("Name", "name", None, LEFT),
                                    ("Description", "description", None, LEFT),
                                    ("Status", "status", None, LEFT),
                                    ("Startup type", "startup", None, LEFT)], key="unit"))
        hh = self.view.horizontalHeader()
        hh.resizeSection(0, 230)
        hh.resizeSection(1, 380)
        hh.resizeSection(2, 100)
        self.loaded = False
        self.lister = S.list_services
        self.update_buttons()

    def activated(self):
        if not self.loaded:
            self.reload()

    def reload(self):
        self.loaded = True
        ui.run_async(self.lister, on_done=self.set_rows,
                     on_error=lambda m: show_error(self, APP_NAME, f"Could not list services: {m}"))

    def update_buttons(self):
        r = self.selected()
        running = bool(r) and r["active"] in ("active", "activating", "reloading")
        self.start_btn.setEnabled(bool(r) and not running)
        self.stop_btn.setEnabled(running)
        self.restart_btn.setEnabled(running)

    def control(self, action):
        r = self.selected()
        if not r:
            return
        verb = {"start": "Start", "stop": "Stop", "restart": "Restart"}[action]
        if not ask_yes_no(self, APP_NAME, f"{verb} the service “{r['name']}”?\n\n"
                          "You will be asked for an administrator password.", yes=verb):
            return

        def done(res):
            ok, msg = res
            if not ok:
                show_error(self, APP_NAME, f"Could not {action} {r['name']}.\n{msg}")
            self.reload()
        ui.run_async(self.win.actions.service, action, r["unit"], on_done=done,
                     on_error=lambda m: show_error(self, APP_NAME, m))

    def context_menu(self, pos):
        r = self.selected()
        if not r:
            return
        m = QMenu(self)
        for action in ("start", "stop", "restart"):
            btn = getattr(self, action + "_btn")
            a = m.addAction(action.capitalize(), lambda x=action: self.control(x))
            a.setEnabled(btn.isEnabled())
        m.addSeparator()
        m.addAction("Refresh", self.reload)
        m.exec(self.view.viewport().mapToGlobal(pos))


# ------------------------------------------------------------------ window ---

PAGES = [("processes", ProcessesPage), ("performance", PerformancePage), ("history", HistoryPage),
         ("startup", StartupPage), ("users", UsersPage), ("details", DetailsPage),
         ("services", ServicesPage)]


class TaskManagerWindow(QMainWindow):
    def __init__(self, sampler=None, actions=None, interval=1000, start=True, page="processes"):
        super().__init__()
        self.sampler = sampler or Sampler()
        self.actions = actions or A.Actions()
        self.collapsed_sections = set()
        self.last_sample = None
        self._busy = False
        self.setWindowTitle(APP_NAME)
        self.resize(1100, 720)

        central = QWidget()
        root = QVBoxLayout(central)
        root.setContentsMargins(0, 0, 0, 0)
        root.setSpacing(0)
        header = QHBoxLayout()
        header.setContentsMargins(14, 10, 14, 6)
        logo = QLabel()
        logo.setPixmap(ui.themed_icon("utilities-system-monitor", "computer").pixmap(20, 20))
        header.addWidget(logo)
        title = QLabel(APP_NAME)
        title.setFont(scaled_font(title, 1.0, bold=False))
        header.addWidget(title)
        header.addStretch(1)
        self.search = QLineEdit()
        self.search.setPlaceholderText("Type a name, publisher, or PID to search")
        self.search.setClearButtonEnabled(True)
        self.search.addAction(ui.themed_icon("edit-find", "search"), QLineEdit.ActionPosition.LeadingPosition)
        self.search.setMinimumWidth(380)
        self.search.setMaximumWidth(520)
        self.search.textChanged.connect(self.set_filter)
        header.addWidget(self.search, 2)
        header.addStretch(1)
        root.addLayout(header)

        row = QHBoxLayout()
        row.setSpacing(0)
        self.nav = QListWidget()
        self.nav.setFixedWidth(200)
        self.nav.setFrameShape(QFrame.Shape.NoFrame)
        self.nav.setIconSize(QSize(20, 20))
        self.nav.setSpacing(2)
        pal = self.nav.palette()
        pal.setColor(QPalette.ColorRole.Base, pal.color(QPalette.ColorRole.Window))
        self.nav.setPalette(pal)
        self.stack = QStackedWidget()
        self.pages = {}
        for key, cls in PAGES:
            pg = cls(self)
            self.pages[key] = pg
            self.stack.addWidget(pg)
            it = QListWidgetItem(ui.themed_icon(pg.icon, "utilities-system-monitor"), pg.title)
            it.setSizeHint(QSize(180, 36))
            self.nav.addItem(it)
        self.nav.currentRowChanged.connect(self._page_changed)
        row.addWidget(self.nav)
        sep = QFrame()
        sep.setFrameShape(QFrame.Shape.VLine)
        sep.setFrameShadow(QFrame.Shadow.Plain)
        sep.setStyleSheet(f"color: {ui.css_color(ui.app_palette().color(QPalette.ColorRole.Mid))};")
        row.addWidget(sep)
        row.addWidget(self.stack, 1)
        root.addLayout(row, 1)
        self.setCentralWidget(central)

        for seq, fn in ((QKeySequence.StandardKey.Find, self.search.setFocus),
                        (QKeySequence(Qt.Key.Key_Delete), self.end_current),
                        (QKeySequence(Qt.Key.Key_F5), self.refresh)):
            act = QAction(self)
            act.setShortcut(seq)
            act.triggered.connect(fn)
            self.addAction(act)

        self.set_page(page)
        self.timer = QTimer(self)
        self.timer.setInterval(interval)
        self.timer.timeout.connect(self.refresh)
        if start:
            self.refresh()
            self.timer.start()

    # -- pages --
    def set_page(self, key):
        keys = [k for k, _c in PAGES]
        if key in keys:
            self.nav.setCurrentRow(keys.index(key))

    def page(self, key):
        return self.pages[key]

    def _page_changed(self, row):
        self.stack.setCurrentIndex(row)
        pg = self.stack.currentWidget()
        pg.activated()
        self._apply_pending()
        pg.set_filter(self.search.text())

    def set_filter(self, text):
        self.stack.currentWidget().set_filter(text)

    def go_details(self, pid):
        self.set_page("details")
        self.pages["details"].select_pid(pid)

    # -- sampling --
    def refresh(self):
        if self._busy:
            return
        self._busy = True

        def failed(msg):
            self._busy = False
            print(f"portals taskmgr: sampling failed: {msg}", file=sys.stderr)
        ui.run_async(self.sampler.sample, on_done=self.apply_sample, on_error=failed)

    def apply_sample(self, s):
        self._busy = False
        self.last_sample = s
        for pg in self.pages.values():
            if pg is self.stack.currentWidget() or isinstance(pg, PerformancePage):
                pg.apply_sample(s)
                pg._pending = None
            else:
                pg._pending = s

    def _apply_pending(self):
        pg = self.stack.currentWidget()
        s = getattr(pg, "_pending", None)
        if s is not None:
            pg._pending = None
            pg.apply_sample(s)

    # -- actions --
    def end_current(self):
        pg = self.stack.currentWidget()
        if hasattr(pg, "end_task"):
            pg.end_task()

    def end_pids(self, pids, name, tree=False):
        n = len(pids)
        what = f"{name}" + (f" and {n - 1} other processes" if n > 1 else "")
        text = (f"Do you want to end {'the process tree of ' if tree else ''}“{name}”?\n\n"
                f"This closes {what}. Unsaved work will be lost. Anything still running "
                f"after {int(self.actions.grace)} seconds is forced to stop.")
        if not ask_yes_no(self, "End task", text, yes="End task" if not tree else "End process tree"):
            return False

        def done(res):
            _sent, errors = res
            if errors:
                show_error(self, APP_NAME, f"Some processes of {name} could not be ended:\n"
                           + "\n".join(errors[:10]))
            self.refresh()
        ui.run_async(self.actions.end_processes, list(pids), on_done=done,
                     on_error=lambda m: show_error(self, APP_NAME, m))
        return True

    def end_capsule(self, capsule, name, pids):
        text = (f"Do you want to end “{name}”?\n\nThis stops every Windows program running "
                f"in its capsule ({capsule}). Unsaved work will be lost.")
        if not ask_yes_no(self, "End task", text, yes="End task"):
            return False

        def done(res):
            ok, msg = res
            if not ok:
                # wineserver -k failed: fall back to signals
                ui.run_async(self.actions.end_processes, list(pids), on_done=lambda _r: self.refresh())
            else:
                self.refresh()
        ui.run_async(self.actions.end_capsule, capsule, on_done=done,
                     on_error=lambda m: show_error(self, APP_NAME, m))
        return True

    def run_new_task(self):
        cmd = ask_text(self, "Run new task", "Type the name of a program or command to open:")
        if cmd and cmd.strip():
            try:
                self.actions.run_task(cmd.strip())
            except OSError as e:
                show_error(self, APP_NAME, f"Could not run {cmd}: {e}")


_windows = []


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    if args and args[0] in ("-h", "--help"):
        print(USAGE, end="")
        return 0
    page = "processes"
    if "--page" in args:
        i = args.index("--page")
        if i + 1 < len(args):
            page = args[i + 1]
    app = ui.make_app(sys.argv[:1], APP_NAME, DESKTOP_ID, "utilities-system-monitor", "computer")
    win = TaskManagerWindow(page=page)
    win.show()
    _windows.append(win)
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
