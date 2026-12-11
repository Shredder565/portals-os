"""Registry Editor: browse and edit the Windows registry of Portals capsules.

Looks and works like Windows regedit: a tree on the left (Computer, then one
entry per installed program, then HKEY_CLASSES_ROOT, HKEY_CURRENT_USER,
HKEY_LOCAL_MACHINE and HKEY_USERS), the values of the selected key on the
right, and the key's path in the address bar.

Every change is written straight away (like regedit), but only when no program
of that capsule is running: wineserver keeps the registry in memory and would
overwrite (or be confused by) a file changed under it. If one is running the
editor offers to close the program first. Files are replaced atomically and the
previous version is kept as system.reg.bak / user.reg.bak.

  portals regedit [CAPSULE] [--key KEY] [--read-only]
"""
import argparse
import json
import os
import sys

from PySide6.QtCore import Qt
from PySide6.QtGui import QAction, QFontDatabase, QKeySequence
from PySide6.QtWidgets import (QAbstractItemView, QApplication, QButtonGroup, QCheckBox,
                               QDialog, QDialogButtonBox, QFileDialog, QFormLayout,
                               QGroupBox, QHBoxLayout, QHeaderView, QInputDialog, QLabel,
                               QLineEdit, QMainWindow, QMenu, QMessageBox, QPlainTextEdit,
                               QRadioButton, QSplitter, QTableWidget,
                               QTableWidgetItem, QTreeWidget, QTreeWidgetItem, QVBoxLayout,
                               QWidget)

from .. import core, ui
from . import model
from .model import HKLM, HKU, ReadOnlyError
from .parser import (REG_BINARY, REG_DWORD, REG_DWORD_BIG_ENDIAN, REG_EXPAND_SZ,
                     REG_MULTI_SZ, REG_QWORD, REG_SZ, decode_value, encode_value,
                     format_data)

COMPUTER = "Computer"
ROLE = Qt.ItemDataRole.UserRole + 1
NEW_VALUE_TYPES = [(REG_SZ, "String Value"), (REG_BINARY, "Binary Value"),
                   (REG_DWORD, "DWORD (32-bit) Value"), (REG_QWORD, "QWORD (64-bit) Value"),
                   (REG_MULTI_SZ, "Multi-String Value"),
                   (REG_EXPAND_SZ, "Expandable String Value")]
FAVORITES_FILE = os.path.join(os.environ.get("XDG_CONFIG_HOME", os.path.expanduser("~/.config")),
                              "portals-regedit.json")


def capsule_title(cap):
    titles = [a.get("title") for a in cap.get("apps") or [] if a.get("title")]
    return titles[0] if titles else cap.get("name", "")


class Node:
    """What a tree item stands for."""
    __slots__ = ("cap", "root", "path", "loaded")

    def __init__(self, cap=None, root=None, path=()):
        self.cap, self.root, self.path, self.loaded = cap, root, tuple(path), False

    @property
    def is_key(self):
        return self.root is not None


# ---------------------------------------------------------------- dialogs ---

def mono_font():
    return QFontDatabase.systemFont(QFontDatabase.SystemFont.FixedFont)


class ValueDialog(QDialog):
    """Common part of the Edit dialogs: value name (read-only) and buttons."""

    def __init__(self, title, name, parent=None):
        super().__init__(parent)
        self.setWindowTitle(title)
        self.lay = QVBoxLayout(self)
        self.lay.setSpacing(6)
        self.lay.addWidget(QLabel("Value name:"))
        self.name_edit = QLineEdit(name or "(Default)")
        self.name_edit.setReadOnly(True)
        self.lay.addWidget(self.name_edit)
        self.lay.addWidget(QLabel("Value data:"))
        self.error = QLabel()
        self.error.setStyleSheet("color: #c42b1c;")
        self.error.hide()

    def finish(self):
        self.lay.addWidget(self.error)
        self.buttons = QDialogButtonBox(QDialogButtonBox.StandardButton.Ok |
                                        QDialogButtonBox.StandardButton.Cancel)
        self.buttons.accepted.connect(self._accept)
        self.buttons.rejected.connect(self.reject)
        self.lay.addWidget(self.buttons)

    def _accept(self):
        try:
            self.data()
        except ValueError as e:
            self.error.setText(str(e))
            self.error.show()
            return
        self.accept()

    def data(self):
        raise NotImplementedError


class StringDialog(ValueDialog):
    def __init__(self, name, vtype, data, parent=None):
        super().__init__("Edit String" if vtype != REG_EXPAND_SZ else "Edit Expandable String",
                         name, parent)
        self.vtype = vtype
        v = decode_value(vtype, data) if data else ""
        self.edit = QLineEdit(v if isinstance(v, str) else "")
        self.lay.addWidget(self.edit)
        self.finish()
        self.resize(460, self.sizeHint().height())

    def data(self):
        return encode_value(self.vtype, self.edit.text())


class MultiStringDialog(ValueDialog):
    def __init__(self, name, data, parent=None):
        super().__init__("Edit Multi-String", name, parent)
        v = decode_value(REG_MULTI_SZ, data) if data else []
        self.edit = QPlainTextEdit("\n".join(v))
        self.lay.addWidget(self.edit)
        self.finish()
        self.resize(460, 340)

    def data(self):
        lines = self.edit.toPlainText().split("\n")
        while lines and lines[-1] == "":
            lines.pop()
        if any(x == "" for x in lines):
            raise ValueError("Multi-string values cannot contain empty lines.")
        return encode_value(REG_MULTI_SZ, lines)


class NumberDialog(ValueDialog):
    """DWORD / QWORD with a Hexadecimal / Decimal base toggle."""

    def __init__(self, name, vtype, data, parent=None):
        self.bits = 64 if vtype == REG_QWORD else 32
        super().__init__(f"Edit {'QWORD (64-bit)' if self.bits == 64 else 'DWORD (32-bit)'} "
                         "Value", name, parent)
        self.vtype = vtype
        v = decode_value(vtype, data) if data else 0
        self._value = v if isinstance(v, int) else 0
        row = QHBoxLayout()
        self.edit = QLineEdit()
        self.edit.setFont(mono_font())
        col = QVBoxLayout()
        col.addWidget(self.edit)
        col.addStretch(1)
        row.addLayout(col, 1)
        box = QGroupBox("Base")
        bl = QVBoxLayout(box)
        self.hex_radio = QRadioButton("Hexadecimal")
        self.dec_radio = QRadioButton("Decimal")
        bl.addWidget(self.hex_radio)
        bl.addWidget(self.dec_radio)
        self.base_group = QButtonGroup(self)
        self.base_group.addButton(self.hex_radio)
        self.base_group.addButton(self.dec_radio)
        self.hex_radio.setChecked(True)
        row.addWidget(box)
        self.lay.addLayout(row)
        self.finish()
        self._base = 16
        self.edit.setText(f"{self._value:x}")
        self.hex_radio.toggled.connect(self._toggle)
        self.resize(440, self.sizeHint().height())

    @property
    def maximum(self):
        return (1 << self.bits) - 1

    def _parse(self, text, base):
        text = text.strip()
        if not text:
            return 0
        try:
            v = int(text, base)
        except ValueError:
            raise ValueError("Enter a %s number." % ("hexadecimal" if base == 16 else "decimal"))
        if v < 0 or v > self.maximum:
            raise ValueError(f"The number must be between 0 and {self.maximum}.")
        return v

    def _toggle(self, hex_on):
        new = 16 if hex_on else 10
        if new == self._base:
            return
        try:
            v = self._parse(self.edit.text(), self._base)
        except ValueError:
            v = 0
        self._base = new
        self.edit.setText(f"{v:x}" if new == 16 else str(v))

    def set_decimal(self, on=True):
        (self.dec_radio if on else self.hex_radio).setChecked(True)

    def value(self):
        return self._parse(self.edit.text(), self._base)

    def data(self):
        return encode_value(self.vtype, self.value())


class BinaryDialog(ValueDialog):
    def __init__(self, name, vtype, data, parent=None):
        super().__init__("Edit Binary Value", name, parent)
        self.vtype = vtype
        self.edit = QPlainTextEdit(self.format(data or b""))
        self.edit.setFont(mono_font())
        self.lay.addWidget(self.edit)
        hint = ui.muted_label("Hexadecimal bytes, for example: 01 a0 ff")
        self.lay.addWidget(hint)
        self.finish()
        self.resize(520, 340)

    @staticmethod
    def format(data):
        rows = [" ".join(f"{b:02x}" for b in data[i:i + 16]) for i in range(0, len(data), 16)]
        return "\n".join(rows)

    def data(self):
        text = self.edit.toPlainText().replace(",", " ")
        out = bytearray()
        for tok in text.split():
            if len(tok) % 2:
                raise ValueError(f"'{tok}' is not a whole number of bytes.")
            try:
                out += bytes.fromhex(tok)
            except ValueError:
                raise ValueError(f"'{tok}' is not hexadecimal.")
        return bytes(out)


def modify_dialog(name, vtype, data, parent=None, binary=False):
    if binary:
        return BinaryDialog(name, vtype, data, parent)
    if vtype in (REG_SZ, REG_EXPAND_SZ):
        return StringDialog(name, vtype, data, parent)
    if vtype == REG_MULTI_SZ:
        return MultiStringDialog(name, data, parent)
    if vtype in (REG_DWORD, REG_QWORD, REG_DWORD_BIG_ENDIAN) and len(data or b"") in (0, 4, 8):
        if vtype == REG_DWORD_BIG_ENDIAN:
            return BinaryDialog(name, vtype, data, parent)
        return NumberDialog(name, vtype, data, parent)
    return BinaryDialog(name, vtype, data, parent)


class FindDialog(QDialog):
    def __init__(self, parent=None, text=""):
        super().__init__(parent)
        self.setWindowTitle("Find")
        lay = QVBoxLayout(self)
        form = QFormLayout()
        self.text = QLineEdit(text)
        form.addRow("Find what:", self.text)
        lay.addLayout(form)
        box = QGroupBox("Look at")
        bl = QVBoxLayout(box)
        self.keys = QCheckBox("Keys")
        self.values = QCheckBox("Values")
        self.data = QCheckBox("Data")
        for c in (self.keys, self.values, self.data):
            c.setChecked(True)
            bl.addWidget(c)
        lay.addWidget(box)
        self.whole = QCheckBox("Match whole string only")
        lay.addWidget(self.whole)
        buttons = QDialogButtonBox()
        self.find_btn = buttons.addButton("Find Next", QDialogButtonBox.ButtonRole.AcceptRole)
        buttons.addButton(QDialogButtonBox.StandardButton.Cancel)
        buttons.accepted.connect(self.accept)
        buttons.rejected.connect(self.reject)
        lay.addWidget(buttons)

    def options(self):
        return dict(text=self.text.text(), keys=self.keys.isChecked(),
                    values=self.values.isChecked(), data=self.data.isChecked(),
                    whole=self.whole.isChecked())


# ----------------------------------------------------------------- window ---

class RegistryEditor(QMainWindow):
    def __init__(self, capsules=None, read_only=False):
        super().__init__()
        self.setWindowIcon(ui.themed_icon("portals-regedit", "preferences-system"))
        self.resize(1040, 680)
        self.read_only = read_only
        self._own_caps = capsules is None
        self.capsules = capsules if capsules is not None else self._list_capsules()
        self.regs = {}
        self._finder = None
        self._find_opts = None
        self.favorites = self._load_favorites()

        central = QWidget()
        self.setCentralWidget(central)
        outer = QVBoxLayout(central)
        outer.setContentsMargins(6, 6, 6, 0)
        outer.setSpacing(6)

        bar = QHBoxLayout()
        self.address = QLineEdit()
        self.address.setAccessibleName("Address")
        self.address.setPlaceholderText("Type a key path, for example "
                                        "Computer\\Notepad++\\HKEY_LOCAL_MACHINE\\Software")
        self.address.returnPressed.connect(self._address_entered)
        bar.addWidget(self.address, 1)
        self.ro_box = QCheckBox("Read-only")
        self.ro_box.setToolTip("Look without changing anything")
        bar.addWidget(self.ro_box)
        outer.addLayout(bar)

        self.split = QSplitter(Qt.Orientation.Horizontal)
        self.tree = QTreeWidget()
        self.tree.setHeaderHidden(True)
        self.tree.setUniformRowHeights(True)
        self.tree.setContextMenuPolicy(Qt.ContextMenuPolicy.CustomContextMenu)
        self.tree.customContextMenuRequested.connect(self._tree_menu)
        self.tree.itemExpanded.connect(self._populate)
        self.tree.currentItemChanged.connect(lambda cur, _prev: self._show_key(cur))
        self.split.addWidget(self.tree)

        self.table = QTableWidget(0, 3)
        self.table.setHorizontalHeaderLabels(["Name", "Type", "Data"])
        self.table.verticalHeader().hide()
        self.table.setShowGrid(False)
        self.table.setSelectionBehavior(QAbstractItemView.SelectionBehavior.SelectRows)
        self.table.setEditTriggers(QAbstractItemView.EditTrigger.NoEditTriggers)
        self.table.setWordWrap(False)
        self.table.verticalHeader().setDefaultSectionSize(
            self.table.fontMetrics().height() + 8)
        hh = self.table.horizontalHeader()
        hh.setHighlightSections(False)
        hh.setDefaultAlignment(Qt.AlignmentFlag.AlignLeft | Qt.AlignmentFlag.AlignVCenter)
        hh.setSectionResizeMode(QHeaderView.ResizeMode.Interactive)
        hh.setStretchLastSection(True)
        self.table.setColumnWidth(0, 220)
        self.table.setColumnWidth(1, 150)
        self.table.setContextMenuPolicy(Qt.ContextMenuPolicy.CustomContextMenu)
        self.table.customContextMenuRequested.connect(self._table_menu)
        self.table.itemDoubleClicked.connect(lambda _it: self.modify_value())
        self.split.addWidget(self.table)
        self.split.setStretchFactor(0, 2)
        self.split.setStretchFactor(1, 3)
        self.split.setSizes([360, 680])
        outer.addWidget(self.split, 1)

        self.status = QLabel()
        self.statusBar().addWidget(self.status, 1)

        self._build_actions()
        self._build_menus()
        self.ro_box.toggled.connect(self.set_read_only)
        self.ro_box.setChecked(read_only)

        self.computer = QTreeWidgetItem(self.tree, [COMPUTER])
        self.computer.setIcon(0, ui.themed_icon("computer", "system"))
        self.computer.setData(0, ROLE, Node())
        self.computer.setChildIndicatorPolicy(QTreeWidgetItem.ChildIndicatorPolicy.ShowIndicator)
        self.computer.setExpanded(True)
        self.tree.setCurrentItem(self.computer)
        self._update_title()

    # ----------------------------------------------------------- setup ---

    @staticmethod
    def _list_capsules():
        try:
            return core.list_capsules()
        except Exception:  # noqa: BLE001
            return []

    def _build_actions(self):
        A = {}

        def act(key, text, slot, shortcut=None, icon=None):
            a = QAction(text, self)
            if icon:
                a.setIcon(ui.themed_icon(*icon))
            if shortcut:
                a.setShortcut(QKeySequence(shortcut))
            a.triggered.connect(lambda _=False: slot())
            A[key] = a
            self.addAction(a)
            return a

        act("import", "&Import…", self.import_file, None, ("document-import", "document-open"))
        act("export", "&Export…", self.export_key, None, ("document-export", "document-save-as"))
        act("quit", "E&xit", self.close, QKeySequence.StandardKey.Quit)
        act("new_key", "&Key", self.new_key, None, ("folder-new", "folder"))
        for vtype, label in NEW_VALUE_TYPES:
            act(f"new_{vtype}", label, lambda t=vtype: self.new_value(t))
        act("modify", "&Modify…", self.modify_value, "Return")
        act("modify_binary", "Modify &Binary Data…", lambda: self.modify_value(binary=True))
        act("delete", "&Delete", self.delete_selected, QKeySequence.StandardKey.Delete,
            ("edit-delete", "user-trash"))
        act("rename", "&Rename", self.rename_selected, "F2")
        act("copy_name", "&Copy Key Name", self.copy_key_name)
        act("find", "&Find…", self.find_dialog, QKeySequence.StandardKey.Find,
            ("edit-find", "search"))
        act("find_next", "Find Ne&xt", self.find_next, "F3")
        act("address", "Address Bar", self.focus_address, "Ctrl+L")
        act("refresh", "&Refresh", self.refresh, "F5", ("view-refresh", "reload"))
        act("add_fav", "&Add to Favorites…", self.add_favorite)
        act("remove_fav", "&Remove Favorite…", self.remove_favorite)
        ro = A["read_only"] = QAction("Read-only mode", self, checkable=True)
        ro.toggled.connect(lambda on: self.ro_box.setChecked(on))
        A["modify"].setShortcutContext(Qt.ShortcutContext.WidgetShortcut)
        self.table.addAction(A["modify"])
        self.actions_ = A

    def _new_menu(self, parent):
        m = ui.submenu(parent, "&New")
        m.addAction(self.actions_["new_key"])
        m.addSeparator()
        for vtype, _label in NEW_VALUE_TYPES:
            m.addAction(self.actions_[f"new_{vtype}"])
        return m

    def _build_menus(self):
        A = self.actions_
        mb = self.menuBar()
        f = ui.submenu(mb, "&File")
        f.addAction(A["import"])
        f.addAction(A["export"])
        f.addSeparator()
        f.addAction(A["quit"])
        e = ui.submenu(mb, "&Edit")
        e.addAction(A["modify"])
        e.addAction(A["modify_binary"])
        e.addSeparator()
        self._new_menu(e)
        e.addSeparator()
        e.addAction(A["delete"])
        e.addAction(A["rename"])
        e.addSeparator()
        e.addAction(A["copy_name"])
        e.addSeparator()
        e.addAction(A["find"])
        e.addAction(A["find_next"])
        v = ui.submenu(mb, "&View")
        v.addAction(A["address"])
        v.addAction(A["read_only"])
        v.addSeparator()
        v.addAction(A["refresh"])
        self.fav_menu = ui.submenu(mb, "F&avorites")
        self.fav_menu.aboutToShow.connect(self._fill_favorites)
        self._fill_favorites()

    def _update_title(self):
        self.setWindowTitle("Registry Editor" + (" (read-only)" if self.read_only else ""))

    def set_read_only(self, on):
        self.read_only = bool(on)
        for reg in self.regs.values():
            reg.read_only = self.read_only
        if self.actions_["read_only"].isChecked() != self.read_only:
            self.actions_["read_only"].setChecked(self.read_only)
        self._update_title()
        self._update_actions()

    # ------------------------------------------------------------ data ---

    def cap_by_name(self, name):
        for c in self.capsules:
            if c["name"] == name:
                return c
        return None

    def title_of(self, cap):
        t = capsule_title(cap)
        same = [c for c in self.capsules if capsule_title(c) == t]
        return t if len(same) <= 1 else f"{t} ({cap['name']})"

    def registry(self, name):
        if name not in self.regs:
            cap = self.cap_by_name(name)
            reg = model.CapsuleRegistry(cap["path"], name, self.title_of(cap))
            reg.read_only = self.read_only
            self.regs[name] = reg
        return self.regs[name]

    def current_node(self):
        it = self.tree.currentItem()
        return it.data(0, ROLE) if it is not None else None

    def current_key(self):
        """(registry, root, path) of the selected key, or None."""
        n = self.current_node()
        if n is None or not n.is_key:
            return None
        return self.registry(n.cap), n.root, n.path

    # ------------------------------------------------------------ tree ---

    def _add_item(self, parent, text, node, icon, has_children):
        it = QTreeWidgetItem(parent, [text])
        it.setData(0, ROLE, node)
        it.setIcon(0, icon)
        it.setChildIndicatorPolicy(
            QTreeWidgetItem.ChildIndicatorPolicy.ShowIndicator if has_children else
            QTreeWidgetItem.ChildIndicatorPolicy.DontShowIndicator)
        return it

    def _populate(self, item):
        node = item.data(0, ROLE)
        if node is None or node.loaded:
            return
        node.loaded = True
        folder = ui.themed_icon("folder", "inode-directory")
        if node.cap is None:      # Computer
            caps = sorted(self.capsules, key=lambda c: self.title_of(c).casefold())
            for cap in caps:
                self._add_item(item, self.title_of(cap), Node(cap["name"]),
                               ui.themed_icon("application-x-ms-dos-executable",
                                              "application-x-executable"), True)
            if not caps:
                empty = QTreeWidgetItem(item, ["(no Windows programs installed)"])
                empty.setFlags(Qt.ItemFlag.NoItemFlags)
        elif node.root is None:   # a capsule
            reg = self.registry(node.cap)
            if not reg.available():
                empty = QTreeWidgetItem(item, ["(no registry files in this capsule)"])
                empty.setFlags(Qt.ItemFlag.NoItemFlags)
            for root in reg.roots():
                self._add_item(item, root, Node(node.cap, root, ()), folder,
                               reg.has_subkeys(root, ()))
        else:
            reg = self.registry(node.cap)
            for k in reg.subkeys(node.root, node.path):
                p = node.path + (k,)
                self._add_item(item, k, Node(node.cap, node.root, p), folder,
                               reg.has_subkeys(node.root, p))
        if item.childCount() == 0:
            item.setChildIndicatorPolicy(QTreeWidgetItem.ChildIndicatorPolicy.DontShowIndicator)

    def _child(self, item, text):
        self._populate(item)
        low = text.casefold()
        for i in range(item.childCount()):
            c = item.child(i)
            n = c.data(0, ROLE)
            names = {c.text(0).casefold()}
            if n is not None and n.cap and n.root is None:
                names.add(n.cap.casefold())
            if n is not None and n.root and not n.path:
                for alias, full in model.ALIASES.items():
                    if full == n.root:
                        names.add(alias.casefold())
            if low in names:
                return c
        return None

    def address_of(self, node):
        if node is None or node.cap is None:
            return COMPUTER
        parts = [COMPUTER, self.title_of(self.cap_by_name(node.cap))]
        if node.root:
            reg = self.registry(node.cap)
            parts.append(node.root)
            parts.extend(reg.display_path(node.root, node.path))
        return "\\".join(parts)

    def select_path(self, text):
        """Go to 'Computer\\Program\\HKEY_...\\Key' (Computer\\ and the program are
        optional when a program is already selected). Returns True if found."""
        parts = [p for p in text.strip().replace("/", "\\").split("\\") if p]
        if parts and parts[0].casefold() == COMPUTER.casefold():
            parts = parts[1:]
        item = self.computer
        if parts and parts[0].upper() in list(model.ALIASES) + model.ROOTS:
            n = self.current_node()
            cap = n.cap if n is not None and n.cap else (
                self.capsules[0]["name"] if len(self.capsules) == 1 else None)
            if cap is None:
                return False
            parts = [self.title_of(self.cap_by_name(cap))] + parts
        for part in parts:
            nxt = self._child(item, part)
            if nxt is None:
                return False
            item.setExpanded(True)
            item = nxt
        self.tree.setCurrentItem(item)
        self.tree.scrollToItem(item)
        return True

    def _address_entered(self):
        text = self.address.text()
        if not self.select_path(text):
            self.status.setText(f"Cannot find the key {text}")
            QApplication.beep()

    def focus_address(self):
        self.address.setFocus()
        self.address.selectAll()

    # ---------------------------------------------------------- values ---

    def _show_key(self, item):
        node = item.data(0, ROLE) if item is not None else None
        self.address.setText(self.address_of(node))
        self.table.setRowCount(0)
        self._update_actions()
        if node is None or not node.is_key:
            self.status.setText(self.address_of(node))
            if node is not None and node.cap:
                self._check_running(node.cap)
            return
        reg = self.registry(node.cap)
        values = reg.values(node.root, node.path)
        rows = []
        if not any(v.name == "" for v in values) and not (node.root == HKU and not node.path):
            rows.append(("", None))
        rows += [(v.name, v) for v in values]
        rows.sort(key=lambda r: (r[0] != "", r[0].casefold()))
        self.table.setRowCount(len(rows))
        str_icon = ui.themed_icon("text-plain", "text-x-generic")
        bin_icon = ui.themed_icon("application-octet-stream", "unknown")
        for r, (name, v) in enumerate(rows):
            it = QTableWidgetItem("(Default)" if name == "" else name)
            it.setData(ROLE, name)
            is_str = v is None or v.type in (REG_SZ, REG_EXPAND_SZ, REG_MULTI_SZ)
            it.setIcon(str_icon if is_str else bin_icon)
            self.table.setItem(r, 0, it)
            self.table.setItem(r, 1, QTableWidgetItem(v.type_name if v else "REG_SZ"))
            data = format_data(v.type, v.data) if v else "(value not set)"
            if len(data) > 400:
                data = data[:400] + "…"
            data = "".join(" " if ord(c) < 32 else c for c in data)
            self.table.setItem(r, 2, QTableWidgetItem(data))
        self.status.setText(self.address_of(node))
        self._check_running(node.cap)

    def _check_running(self, cap):
        reg = self.registry(cap)
        try:
            running = model.wineserver_running(reg.cap_path)
        except Exception:  # noqa: BLE001
            running = []
        if running:
            self.status.setText(self.status.text() + "   —   This program is running; what "
                                "you see may be up to 30 seconds old, and saving changes "
                                "needs it closed.")

    def selected_value_names(self):
        rows = sorted({i.row() for i in self.table.selectedIndexes()})
        out = []
        for r in rows:
            it = self.table.item(r, 0)
            if it is not None:
                out.append(it.data(ROLE))
        return out

    def select_value(self, name):
        for r in range(self.table.rowCount()):
            it = self.table.item(r, 0)
            if it is not None and it.data(ROLE).casefold() == name.casefold():
                self.table.selectRow(r)
                self.table.setCurrentCell(r, 0)
                self.table.scrollToItem(it)
                return True
        return False

    def _update_actions(self):
        n = self.current_node()
        key = n is not None and n.is_key
        editable = key and not self.read_only and not (n.root == HKU and len(n.path) < 1)
        A = self.actions_
        A["new_key"].setEnabled(editable)
        for vtype, _l in NEW_VALUE_TYPES:
            A[f"new_{vtype}"].setEnabled(editable)
        A["modify"].setEnabled(editable)
        A["modify_binary"].setEnabled(editable)
        A["delete"].setEnabled(editable)
        A["rename"].setEnabled(editable)
        A["export"].setEnabled(key)
        A["import"].setEnabled(n is not None and n.cap is not None and not self.read_only)
        A["copy_name"].setEnabled(key)
        A["add_fav"].setEnabled(key)

    # --------------------------------------------------------- editing ---

    def ask_running(self, reg, pids):
        """Ask what to do when the capsule's programs are running.
        Returns "close" or "cancel"."""
        box = QMessageBox(self)
        box.setIcon(QMessageBox.Icon.Warning)
        box.setWindowTitle("Program is running")
        box.setText(f"{reg.title} is running.")
        box.setInformativeText(
            "Windows programs keep their registry open while they run, so the change "
            "can only be saved after the program is closed. Closing it now ends every "
            "program in this capsule; unsaved work in them is lost.")
        close = box.addButton("Close the program and save", QMessageBox.ButtonRole.AcceptRole)
        box.addButton(QMessageBox.StandardButton.Cancel)
        box.exec()
        return "close" if box.clickedButton() is close else "cancel"

    def save(self, reg):
        """Write the registry files that changed. Returns True when saved."""
        if not reg.dirty_hives():
            return True
        pids = model.wineserver_running(reg.cap_path)
        if pids:
            if self.ask_running(reg, pids) != "close":
                reg.discard()
                self.status.setText("The change was not saved.")
                return False
            QApplication.setOverrideCursor(Qt.CursorShape.WaitCursor)
            try:
                stopped = model.stop_wineserver(reg.name, reg.cap_path)
            finally:
                QApplication.restoreOverrideCursor()
            if not stopped:
                reg.discard()
                self.error("Could not close the program",
                           f"{reg.title} is still running, so the change was not saved.")
                return False
        try:
            for h in reg.dirty_hives():
                h.save()
        except OSError as e:
            reg.discard()
            self.error("Could not save the registry", str(e))
            return False
        return True

    def error(self, title, text):
        QMessageBox.warning(self, title, text)

    def _commit(self, reg, fn, select=None, value=None):
        """Apply fn() (a change to reg), save, and refresh the view."""
        if self.read_only or reg.read_only:
            self.error("Read-only mode", "Turn off read-only mode to make changes.")
            return False
        try:
            fn()
        except ReadOnlyError as e:
            self.error("Read-only mode", str(e))
            return False
        except FileExistsError as e:
            reg.discard()
            self.error("Cannot rename", f"The name {e} is already in use. Type another name.")
            return False
        except (KeyError, ValueError) as e:
            reg.discard()
            self.error("Registry Editor", f"The change could not be made: {e}")
            return False
        ok = self.save(reg)
        self.reload_tree(select)
        if value is not None:
            self.select_value(value)
        return ok

    def reload_tree(self, select=None):
        """Rebuild the tree (keeping expansion where possible) and select a path."""
        target = select or self.address.text()
        expanded = set()

        def collect(item):
            for i in range(item.childCount()):
                c = item.child(i)
                if c.isExpanded():
                    expanded.add(self.address_of(c.data(0, ROLE)).casefold())
                    collect(c)

        collect(self.computer)
        self.tree.blockSignals(True)
        self.computer.takeChildren()
        node = self.computer.data(0, ROLE)
        node.loaded = False
        self.tree.blockSignals(False)
        self._populate(self.computer)
        self.computer.setExpanded(True)
        for path in sorted(expanded, key=len):
            self.select_path(path)
            it = self.tree.currentItem()
            if it is not None:
                it.setExpanded(True)
        if not self.select_path(target):
            # Go to the nearest existing parent.
            parts = target.split("\\")
            while parts and not self.select_path("\\".join(parts)):
                parts.pop()
        self._show_key(self.tree.currentItem())

    def refresh(self):
        for reg in self.regs.values():
            if not reg.dirty_hives():
                reg.reload()
        if self._own_caps:
            self.capsules = self._list_capsules()
        self.reload_tree()

    def _unique(self, existing, stem):
        low = {e.casefold() for e in existing}
        n = 1
        while f"{stem} #{n}".casefold() in low:
            n += 1
        return f"{stem} #{n}"

    def new_key(self, name=None):
        cur = self.current_key()
        if not cur:
            return False
        reg, root, path = cur
        if name is None:
            default = self._unique(reg.subkeys(root, path), "New Key")
            name, ok = QInputDialog.getText(self, "New Key", "Key name:", text=default)
            if not ok or not name.strip():
                return False
        name = name.strip()
        if "\\" in name:
            self.error("New Key", "A key name cannot contain a backslash (\\).")
            return False
        if reg.has_key(root, path + (name,)):
            self.error("New Key", f"The key {name} already exists.")
            return False
        node = self.current_node()
        addr = self.address_of(node) + "\\" + name
        return self._commit(reg, lambda: reg.create_key(root, path + (name,)), select=addr)

    def new_value(self, vtype, name=None, data=None):
        cur = self.current_key()
        if not cur:
            return False
        reg, root, path = cur
        if name is None:
            default = self._unique([v.name for v in reg.values(root, path)], "New Value")
            name, ok = QInputDialog.getText(self, "New Value", "Value name:", text=default)
            if not ok:
                return False
        if reg.get(root, path, name) is not None:
            self.error("New Value", f"A value named {name or '(Default)'} already exists.")
            return False
        if data is None:
            empty = {REG_SZ: "", REG_EXPAND_SZ: "", REG_MULTI_SZ: [], REG_DWORD: 0,
                     REG_QWORD: 0}.get(vtype, b"")
            data = encode_value(vtype, empty)
            dlg = modify_dialog(name, vtype, data, self)
            if dlg.exec() != QDialog.DialogCode.Accepted:
                return False
            data = dlg.data()
        return self._commit(reg, lambda: reg.set_value(root, path, name, vtype, data),
                            value=name)

    def modify_value(self, name=None, data=None, binary=False):
        cur = self.current_key()
        if not cur or self.read_only:
            return False
        reg, root, path = cur
        if name is None:
            names = self.selected_value_names()
            if not names:
                return False
            name = names[0]
        v = reg.get(root, path, name)
        vtype = v.type if v is not None else REG_SZ
        if data is None:
            dlg = modify_dialog(name, vtype, v.data if v is not None else b"", self, binary)
            if dlg.exec() != QDialog.DialogCode.Accepted:
                return False
            data = dlg.data()
        elif not isinstance(data, (bytes, bytearray)):
            data = encode_value(vtype, data)
        return self._commit(reg, lambda: reg.set_value(root, path, name, vtype, data),
                            value=name)

    def rename_selected(self, new=None):
        if self.table.hasFocus() and self.selected_value_names():
            return self.rename_value(self.selected_value_names()[0], new)
        return self.rename_key(new)

    def rename_key(self, new=None):
        cur = self.current_key()
        if not cur or not cur[2]:
            return False
        reg, root, path = cur
        if root == HKU and len(path) < 2:
            return False
        if new is None:
            new, ok = QInputDialog.getText(self, "Rename Key", "New name:", text=path[-1])
            if not ok or not new.strip() or new == path[-1]:
                return False
        new = new.strip()
        node = self.current_node()
        parent = self.address_of(node).rsplit("\\", 1)[0]
        return self._commit(reg, lambda: reg.rename_key(root, path, new),
                            select=parent + "\\" + new)

    def rename_value(self, old, new=None):
        cur = self.current_key()
        if not cur or old == "":
            return False
        reg, root, path = cur
        if new is None:
            new, ok = QInputDialog.getText(self, "Rename Value", "New name:", text=old)
            if not ok or new == old:
                return False
        if reg.get(root, path, old) is None:
            return False
        return self._commit(reg, lambda: reg.rename_value(root, path, old, new), value=new)

    def delete_selected(self, confirm=True):
        if self.table.hasFocus() and self.selected_value_names():
            return self.delete_values(self.selected_value_names(), confirm)
        return self.delete_key(confirm)

    def confirm(self, title, text):
        return QMessageBox.question(
            self, title, text, QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
            QMessageBox.StandardButton.No) == QMessageBox.StandardButton.Yes

    def delete_key(self, confirm=True):
        cur = self.current_key()
        if not cur or not cur[2]:
            return False
        reg, root, path = cur
        if root == HKU and len(path) < 2:
            return False
        if confirm and not self.confirm(
                "Confirm Key Delete",
                f"Are you sure you want to permanently delete the key {path[-1]} and all of "
                "its subkeys?\n\nDeleting registry keys can stop the program from working."):
            return False
        parent = self.address_of(self.current_node()).rsplit("\\", 1)[0]
        return self._commit(reg, lambda: reg.delete_key(root, path), select=parent)

    def delete_values(self, names, confirm=True):
        cur = self.current_key()
        if not cur:
            return False
        reg, root, path = cur
        names = [n for n in names if reg.get(root, path, n) is not None]
        if not names:
            return False
        if confirm and not self.confirm(
                "Confirm Value Delete",
                ("Deleting certain registry values could make the program stop working. "
                 f"Are you sure you want to permanently delete {'this value' if len(names) == 1 else 'these values'}?")):
            return False

        def go():
            for n in names:
                reg.delete_value(root, path, n)
        return self._commit(reg, go)

    def copy_key_name(self):
        cur = self.current_key()
        if cur:
            reg, root, path = cur
            QApplication.clipboard().setText(model.join_full(root, reg.display_path(root, path)))

    # --------------------------------------------------- import/export ---

    def export_key(self, filename=None, unicode=True):
        cur = self.current_key()
        if not cur:
            return False
        reg, root, path = cur
        if filename is None:
            base = (path[-1] if path else root).replace(" ", "_")
            filename, flt = QFileDialog.getSaveFileName(
                self, "Export Registry File", os.path.join(os.path.expanduser("~"), base + ".reg"),
                "Registration Files (*.reg);;Win9x/NT4 Registration Files (*.reg)")
            if not filename:
                return False
            unicode = not flt.startswith("Win9x")
        try:
            data = model.export_reg(reg, model.join_full(root, path), unicode=unicode)
            with open(filename, "wb") as f:
                f.write(data)
        except (OSError, KeyError) as e:
            self.error("Export failed", str(e))
            return False
        self.status.setText(f"Exported {model.join_full(root, path)} to {filename}")
        return True

    def import_file(self, filename=None):
        n = self.current_node()
        if n is None or n.cap is None:
            self.error("Import", "First select the program whose registry to import into.")
            return False
        reg = self.registry(n.cap)
        if filename is None:
            filename, _ = QFileDialog.getOpenFileName(
                self, "Import Registry File", os.path.expanduser("~"),
                "Registration Files (*.reg);;All files (*)")
            if not filename:
                return False
        try:
            with open(filename, "rb") as f:
                data = f.read()
            model.parse_reg(data)
        except (OSError, ValueError) as e:
            self.error("Import failed", f"Cannot import {os.path.basename(filename)}: {e}")
            return False
        result = {}

        def go():
            result["r"] = model.import_reg(reg, data)
        ok = self._commit(reg, go)
        if ok:
            changes, errors = result.get("r", (0, []))
            msg = (f"The keys and values in {os.path.basename(filename)} were added to "
                   f"{reg.title}.")
            if errors:
                msg += "\n\nSome entries could not be imported:\n" + "\n".join(errors[:10])
            self.status.setText(msg.split("\n")[0])
            if errors:
                self.error("Import", msg)
        return ok

    # ------------------------------------------------------------ find ---

    def find_dialog(self):
        dlg = FindDialog(self, (self._find_opts or {}).get("text", ""))
        if dlg.exec() != QDialog.DialogCode.Accepted or not dlg.text.text():
            return False
        return self.find(**dlg.options())

    def find(self, text, keys=True, values=True, data=True, whole=False):
        n = self.current_node()
        cap = n.cap if n is not None and n.cap else None
        caps = [c["name"] for c in sorted(self.capsules, key=lambda c: self.title_of(c).casefold())]
        if cap:
            caps = caps[caps.index(cap):] if cap in caps else caps
        start = (n.root, n.path) if n is not None and n.is_key else None
        self._find_opts = dict(text=text, keys=keys, values=values, data=data, whole=whole)

        def gen():
            first = True
            for name in caps:
                reg = self.registry(name)
                if not reg.available():
                    continue
                for hit in model.find(reg, text, start if first else None,
                                      keys, values, data, whole):
                    yield name, hit
                first = False
        self._finder = gen()
        return self.find_next()

    def find_next(self):
        if self._finder is None:
            if self._find_opts:
                return self.find(**self._find_opts)
            return self.find_dialog()
        QApplication.setOverrideCursor(Qt.CursorShape.WaitCursor)
        try:
            res = next(self._finder, None)
        finally:
            QApplication.restoreOverrideCursor()
        if res is None:
            self._finder = None
            QMessageBox.information(self, "Registry Editor", "Finished searching through the "
                                    "registry.")
            return False
        name, (root, path, value) = res
        node = Node(name, root, path)
        self.select_path(self.address_of(node))
        if value is not None:
            self.select_value(value)
        return True

    # ------------------------------------------------------- favorites ---

    def _load_favorites(self):
        try:
            with open(FAVORITES_FILE) as f:
                return dict(json.load(f).get("favorites", {}))
        except (OSError, ValueError, AttributeError):
            return {}

    def _save_favorites(self):
        try:
            os.makedirs(os.path.dirname(FAVORITES_FILE), exist_ok=True)
            with open(FAVORITES_FILE, "w") as f:
                json.dump({"favorites": self.favorites}, f, indent=2)
        except OSError:
            pass

    def _fill_favorites(self):
        m = self.fav_menu
        m.clear()
        m.addAction(self.actions_["add_fav"])
        m.addAction(self.actions_["remove_fav"])
        if self.favorites:
            m.addSeparator()
        for name, addr in sorted(self.favorites.items()):
            a = m.addAction(name)
            a.setToolTip(addr)
            a.triggered.connect(lambda _=False, p=addr: self.select_path(p))
        self.actions_["remove_fav"].setEnabled(bool(self.favorites))

    def add_favorite(self, name=None):
        n = self.current_node()
        if n is None or not n.is_key:
            return False
        if name is None:
            default = n.path[-1] if n.path else n.root
            name, ok = QInputDialog.getText(self, "Add to Favorites", "Favorite name:",
                                            text=default)
            if not ok or not name:
                return False
        self.favorites[name] = self.address_of(n)
        self._save_favorites()
        self._fill_favorites()
        return True

    def remove_favorite(self, name=None):
        if name is None:
            if not self.favorites:
                return False
            name, ok = QInputDialog.getItem(self, "Remove Favorites", "Favorite:",
                                            sorted(self.favorites), 0, False)
            if not ok:
                return False
        self.favorites.pop(name, None)
        self._save_favorites()
        self._fill_favorites()
        return True

    # ---------------------------------------------------------- menus ---

    def _tree_menu(self, pos):
        it = self.tree.itemAt(pos)
        if it is not None:
            self.tree.setCurrentItem(it)
        n = self.current_node()
        m = QMenu(self)
        if it is not None:
            m.addAction("Collapse" if it.isExpanded() else "Expand",
                        lambda: it.setExpanded(not it.isExpanded()))
        if n is not None and n.is_key:
            self._new_menu(m)
            m.addSeparator()
            m.addAction(self.actions_["find"])
            m.addSeparator()
            m.addAction(self.actions_["delete"])
            m.addAction(self.actions_["rename"])
            m.addSeparator()
            m.addAction(self.actions_["export"])
            m.addSeparator()
            m.addAction(self.actions_["copy_name"])
        elif n is not None and n.cap:
            m.addAction(self.actions_["import"])
        m.exec(self.tree.viewport().mapToGlobal(pos))

    def _table_menu(self, pos):
        it = self.table.itemAt(pos)
        m = QMenu(self)
        if it is not None:
            self.table.setFocus()
            m.addAction(self.actions_["modify"])
            m.addAction(self.actions_["modify_binary"])
            m.addSeparator()
            m.addAction(self.actions_["delete"])
            m.addAction(self.actions_["rename"])
        else:
            self._new_menu(m)
        m.exec(self.table.viewport().mapToGlobal(pos))


# ------------------------------------------------------------------- main ---

def main(argv=None):
    argv = list(sys.argv if argv is None else argv)
    p = argparse.ArgumentParser(prog="portals regedit",
                                description="Registry Editor for Windows programs.")
    p.add_argument("capsule", nargs="?", help="open this program's registry (capsule name)")
    p.add_argument("--key", help="key to show, e.g. HKEY_LOCAL_MACHINE\\Software")
    p.add_argument("--read-only", action="store_true", help="look without changing anything")
    a, qt_args = p.parse_known_args(argv[1:])
    app = ui.make_app([argv[0] if argv else "portals-regedit"] + qt_args, "Registry Editor",
                      "portals-regedit", "portals-regedit", "preferences-system")
    win = RegistryEditor(read_only=a.read_only)
    if a.capsule:
        cap = win.cap_by_name(a.capsule) or next(
            (c for c in win.capsules if capsule_title(c).casefold() == a.capsule.casefold()), None)
        if cap is None:
            print(f"portals regedit: no installed program called {a.capsule}", file=sys.stderr)
        else:
            title = win.title_of(cap)
            target = f"{COMPUTER}\\{title}\\" + (a.key or HKLM)
            if not win.select_path(target):
                win.select_path(f"{COMPUTER}\\{title}")
            it = win.tree.currentItem()
            if it is not None:
                it.setExpanded(True)
    win.show()
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())

