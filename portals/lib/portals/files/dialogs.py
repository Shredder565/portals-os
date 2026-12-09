"""Properties dialog of Portals Files (folder sizes are counted in a worker)."""
import datetime
import os
import threading

from PySide6.QtCore import QFileInfo, QMimeDatabase, QSize, Qt
from PySide6.QtWidgets import (QComboBox, QDialog, QDialogButtonBox, QFormLayout, QFrame,
                               QHBoxLayout, QLabel, QLineEdit, QVBoxLayout)

from .. import ui
from . import ops
from .tab import file_icon
from .widgets import drive_icon

_mimedb = None


def type_name(path):
    global _mimedb
    if os.path.islink(path) and not os.path.exists(path):
        return "Broken link"
    if os.path.isdir(path):
        return "File folder"
    if _mimedb is None:
        _mimedb = QMimeDatabase()
    mt = _mimedb.mimeTypeForFile(path)
    comment = mt.comment() or mt.name()
    ext = os.path.splitext(path)[1]
    comment = comment[:1].upper() + comment[1:]
    return f"{comment} ({ext})" if ext else comment


def size_text(n):
    return f"{ui.human_size(n)} ({n:,} bytes)" if n >= 1024 else f"{n:,} bytes"


def _when(ts):
    dt = datetime.datetime.fromtimestamp(ts)
    return f"{dt.day} {dt.strftime('%B %Y, %H:%M:%S')}"


def _line():
    f = QFrame()
    f.setFrameShape(QFrame.Shape.HLine)
    f.setFrameShadow(QFrame.Shadow.Sunken)
    return f


class PropertiesDialog(QDialog):
    def __init__(self, paths, parent=None, show_path=None):
        """show_path: Linux path -> text to show (e.g. the Windows form)."""
        super().__init__(parent)
        self.paths = list(paths)
        show_path = show_path or (lambda p: p)
        self.cancel = threading.Event()
        single = len(self.paths) == 1
        first = self.paths[0]
        name = os.path.basename(first.rstrip("/")) or first
        self.setWindowTitle(f"{name} Properties" if single else f"{len(self.paths)} items Properties")
        self.setMinimumWidth(440)
        lay = QVBoxLayout(self)
        lay.setContentsMargins(18, 16, 18, 14)
        lay.setSpacing(10)

        top = QHBoxLayout()
        top.setSpacing(14)
        ic = QLabel()
        ic.setPixmap(file_icon(first, os.path.isdir(first)).pixmap(QSize(40, 40)))
        ic.setFixedSize(44, 44)
        top.addWidget(ic)
        self.name_edit = QLineEdit(name if single else f"{len(self.paths)} items")
        self.name_edit.setReadOnly(True)
        top.addWidget(self.name_edit, 1)
        lay.addLayout(top)
        lay.addWidget(_line())

        form = QFormLayout()
        form.setHorizontalSpacing(18)
        form.setVerticalSpacing(8)
        form.setLabelAlignment(Qt.AlignmentFlag.AlignLeft)
        self.form = form
        self.fields = {}
        lay.addLayout(form)

        def add(label, text):
            lbl = QLabel(text)
            lbl.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
            lbl.setWordWrap(True)
            form.addRow(label + ":", lbl)
            self.fields[label] = lbl
            return lbl

        any_dir = any(os.path.isdir(p) and not os.path.islink(p) for p in self.paths)
        if single:
            add("Type", type_name(first))
            if os.path.islink(first):
                add("Link to", os.readlink(first))
        else:
            kinds = {type_name(p) for p in self.paths}
            add("Type", kinds.pop() if len(kinds) == 1 else "Multiple types")
        add("Location", show_path(os.path.dirname(first.rstrip("/")) or "/"))
        self.size_label = add("Size", "Calculating…" if any_dir else "")
        if any_dir:
            self.contains_label = add("Contains", "Calculating…")
        else:
            self.contains_label = None
            total = 0
            for p in self.paths:
                try:
                    total += os.lstat(p).st_size
                except OSError:
                    pass
            self.size_label.setText(size_text(total))
        if single:
            try:
                st = os.lstat(first)
                info = QFileInfo(first)
                born = info.birthTime()
                form.addRow(_line())
                if born.isValid():
                    add("Created", _when(born.toSecsSinceEpoch()))
                add("Modified", _when(st.st_mtime))
                add("Accessed", _when(st.st_atime))
                form.addRow(_line())
                for label, text in ops.permission_rows(first):
                    add(label, text)
            except OSError as e:
                add("Error", e.strerror or str(e))

        buttons = QDialogButtonBox(QDialogButtonBox.StandardButton.Ok)
        buttons.accepted.connect(self.accept)
        lay.addStretch(1)
        lay.addWidget(buttons)
        self.finished.connect(lambda _r: self.cancel.set())
        if any_dir:
            ui.run_async(self._count, on_done=self._counted, on_error=lambda m: None)

    def _count(self):
        total = files = folders = 0
        for p in self.paths:
            b, f, d = ops.tree_size(p, self.cancel)
            total += b
            files += f
            folders += d
            if os.path.isdir(p) and not os.path.islink(p) and len(self.paths) > 1:
                folders += 1
        return total, files, folders

    def _counted(self, res):
        total, files, folders = res
        try:
            self.size_label.setText(size_text(total))
            if self.contains_label is not None:
                self.contains_label.setText(f"{files:,} files, {folders:,} folders")
        except RuntimeError:        # dialog already gone
            pass


class DriveLetterDialog(QDialog):
    """Change drive letter: pick one of the free letters."""

    def __init__(self, drive, letters, parent=None):
        super().__init__(parent)
        self.setWindowTitle("Change drive letter")
        self.setMinimumWidth(400)
        lay = QVBoxLayout(self)
        lay.setContentsMargins(18, 16, 18, 14)
        lay.setSpacing(12)
        top = QHBoxLayout()
        top.setSpacing(14)
        ic = QLabel()
        ic.setPixmap(drive_icon(drive).pixmap(QSize(40, 40)))
        ic.setFixedSize(44, 44)
        top.addWidget(ic, 0, Qt.AlignmentFlag.AlignTop)
        text = QLabel(f"Choose a new drive letter for <b>{drive['label']}</b>.")
        text.setWordWrap(True)
        top.addWidget(text, 1)
        lay.addLayout(top)
        row = QHBoxLayout()
        row.addWidget(QLabel("Drive letter:"))
        self.combo = QComboBox()
        self.combo.setAccessibleName("Drive letter")
        for L in letters:
            self.combo.addItem(f"{L}:", L)
        if drive.get("letter") in letters:
            self.combo.setCurrentIndex(letters.index(drive["letter"]))
        self.combo.setMinimumWidth(90)
        row.addWidget(self.combo)
        row.addStretch(1)
        lay.addLayout(row)
        lay.addWidget(ui.muted_label(
            "Windows programs and shortcuts that use the old letter may stop finding "
            "files on this drive. The drive keeps its new letter whenever it is "
            "connected."))
        buttons = QDialogButtonBox(QDialogButtonBox.StandardButton.Ok |
                                   QDialogButtonBox.StandardButton.Cancel)
        buttons.accepted.connect(self.accept)
        buttons.rejected.connect(self.reject)
        lay.addWidget(buttons)

    def letter(self):
        return self.combo.currentData()
