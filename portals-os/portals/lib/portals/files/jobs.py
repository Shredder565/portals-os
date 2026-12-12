"""Worker threads for Portals Files: file operations (with progress and
conflict questions) and folder search. The UI thread never waits on them."""
import datetime
import os
import threading

from PySide6.QtCore import QThread, QTimer, Qt, Signal
from PySide6.QtWidgets import (QCheckBox, QDialog, QHBoxLayout, QLabel, QProgressBar,
                               QPushButton, QVBoxLayout)

from .. import ui
from . import ops

VERBS = {"copy": ("Copying", "to"), "move": ("Moving", "to"),
         "delete": ("Deleting", "from"), "trash": ("Moving to Trash", "from"),
         "compress": ("Compressing", "to"), "extract": ("Extracting", "to")}


class JobThread(QThread):
    progressed = Signal(object, object, str)
    conflict = Signal(str, str)

    def __init__(self, op, parent=None):
        super().__init__(parent)
        self.op = op
        op.ask = self._ask
        op.progress = lambda d, t, n: self.progressed.emit(d, t, n)
        self._event = threading.Event()
        self._answer = ("skip", False)

    def _ask(self, src, dst):
        self._event.clear()
        self.conflict.emit(src, dst)
        while not self._event.wait(0.2):
            if self.op.cancel_event.is_set():
                return ("cancel", False)
        return self._answer

    def answer(self, choice, for_all):
        self._answer = (choice, for_all)
        self._event.set()

    def run(self):
        self.op.run()


class SearchThread(QThread):
    found = Signal(int, list)          # generation, [(path, is_dir, size, mtime)]
    finished_search = Signal(int, int, bool)

    def __init__(self, gen, root, query, show_hidden, parent=None):
        super().__init__(parent)
        self.gen, self.root, self.query, self.show_hidden = gen, root, query, show_hidden
        self.cancel_event = threading.Event()

    def cancel(self):
        self.cancel_event.set()

    def run(self):
        count, done = ops.search(self.root, self.query, self.show_hidden, self.cancel_event,
                                 lambda batch: self.found.emit(self.gen, batch))
        self.finished_search.emit(self.gen, count, done and not self.cancel_event.is_set())


# ----------------------------------------------------------------- dialogs ---

def _describe(path):
    try:
        st = os.stat(path)
    except OSError:
        return ""
    when = datetime.datetime.fromtimestamp(st.st_mtime)
    when = f"{when.day} {when.strftime('%b %Y, %H:%M')}"
    if os.path.isdir(path):
        return f"Folder · modified {when}"
    return f"{ui.human_size(st.st_size)} · modified {when}"


class ConflictDialog(QDialog):
    """Replace / Skip / Keep both, with 'Do this for all conflicts'."""

    def __init__(self, src, dst, parent=None):
        super().__init__(parent)
        self.setWindowTitle("Replace or skip files")
        self.choice = "cancel"
        lay = QVBoxLayout(self)
        lay.setContentsMargins(20, 18, 20, 16)
        lay.setSpacing(8)
        lay.addWidget(ui.heading("Replace or skip files", 1.25))
        name = os.path.basename(dst)
        kind = "folder" if os.path.isdir(dst) else "file"
        msg = QLabel(f"The destination already has a {kind} named “{name}”.")
        msg.setWordWrap(True)
        lay.addWidget(msg)
        lay.addWidget(ui.muted_label("New: " + _describe(src)))
        lay.addWidget(ui.muted_label("Existing: " + _describe(dst)))
        lay.addSpacing(6)
        self.replace_btn = ui.primary_button("Replace the file")
        self.skip_btn = QPushButton("Skip this file")
        self.keep_btn = QPushButton("Keep both files")
        for btn, choice in ((self.replace_btn, "replace"), (self.skip_btn, "skip"),
                            (self.keep_btn, "keep")):
            btn.clicked.connect(lambda _=False, c=choice: self._pick(c))
            lay.addWidget(btn)
        bottom = QHBoxLayout()
        self.all_box = QCheckBox("Do this for all conflicts")
        bottom.addWidget(self.all_box, 1)
        cancel = QPushButton("Cancel")
        cancel.clicked.connect(self.reject)
        bottom.addWidget(cancel)
        lay.addLayout(bottom)
        self.setMinimumWidth(420)

    def _pick(self, choice):
        self.choice = choice
        self.accept()


def ask_conflict(parent, src, dst):
    """Returns (choice, for_all). Tests replace this function."""
    dlg = ConflictDialog(src, dst, parent)
    dlg.exec()
    return dlg.choice, dlg.all_box.isChecked()


class ProgressDialog(QDialog):
    def __init__(self, title, text, parent=None):
        super().__init__(parent)
        self.setWindowTitle(title)
        self.setWindowFlag(Qt.WindowType.WindowContextHelpButtonHint, False)
        lay = QVBoxLayout(self)
        lay.setContentsMargins(18, 16, 18, 14)
        lay.addWidget(QLabel(text))
        self.bar = QProgressBar()
        self.bar.setRange(0, 0)
        self.bar.setTextVisible(False)
        self.bar.setFixedHeight(8)
        lay.addWidget(self.bar)
        self.name = ui.muted_label()
        self.name.setWordWrap(False)
        lay.addWidget(self.name)
        row = QHBoxLayout()
        row.addStretch(1)
        self.cancel_btn = QPushButton("Cancel")
        row.addWidget(self.cancel_btn)
        lay.addLayout(row)
        self.setMinimumWidth(420)

    def update_progress(self, done, total, name):
        if total:
            self.bar.setRange(0, 1000)
            self.bar.setValue(int(1000 * min(done, total) / total))
        if name:
            self.name.setText(name)


class JobController:
    """Starts a FileOperation in a JobThread and drives its dialogs."""

    SHOW_AFTER_MS = 400

    def __init__(self, window, op, on_done=None):
        self.window = window
        self.op = op
        self.on_done = on_done
        self.thread = JobThread(op)
        self.dialog = None
        verb, prep = VERBS[op.kind]
        n = len(op.sources)
        what = f"{n} items" if n != 1 else f"“{os.path.basename(op.sources[0])}”"
        where = (op.dest if op.kind in ("copy", "move", "compress", "extract")
                 else os.path.dirname(op.sources[0]))
        self.title = f"{verb} {n} item" + ("s" if n != 1 else "")
        self.text = f"{verb} {what} {prep} {os.path.basename(where) or where}"
        self._last = (0, 0, "")
        self.thread.progressed.connect(self._progress)
        self.thread.conflict.connect(self._conflict)
        self.thread.finished.connect(self._finished)
        self._timer = QTimer()
        self._timer.setSingleShot(True)
        self._timer.timeout.connect(self._show)

    def start(self):
        self.window.jobs.append(self)
        self.thread.start()
        self._timer.start(self.SHOW_AFTER_MS)

    def _show(self):
        if self.thread.isFinished() or self.dialog is not None:
            return
        self.dialog = ProgressDialog(self.title, self.text, self.window)
        self.dialog.cancel_btn.clicked.connect(self.op.cancel)
        self.dialog.rejected.connect(self.op.cancel)
        self.dialog.update_progress(*self._last)
        self.dialog.show()

    def _progress(self, done, total, name):
        self._last = (done, total, name)
        if self.dialog:
            self.dialog.update_progress(done, total, name)

    def _conflict(self, src, dst):
        self._timer.stop()
        choice, for_all = ask_conflict(self.dialog or self.window, src, dst)
        self.thread.answer(choice, for_all)

    def _finished(self):
        self._timer.stop()
        if self.dialog:
            self.dialog.hide()
            self.dialog.deleteLater()
            self.dialog = None
        if self in self.window.jobs:
            self.window.jobs.remove(self)
        if self.on_done:
            self.on_done(self.op)
