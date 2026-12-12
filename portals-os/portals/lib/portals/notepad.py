"""Portals Notepad: a plain text editor laid out like Windows 11 Notepad.

  portals notepad [FILE...]

Opens each file in its own tab. Status bar: line and column, characters,
zoom, line endings (Windows CRLF or Unix LF, kept as the file had them) and
encoding (UTF-8; files that are not UTF-8 open as Windows-1252, like Notepad).
"""
import os
import sys

from PySide6.QtCore import QSize, Qt
from PySide6.QtGui import QAction, QFont, QFontDatabase, QKeySequence, QTextCursor, QTextDocument
from PySide6.QtWidgets import (QCheckBox, QDialog, QDialogButtonBox, QFileDialog, QFontDialog,
                               QGridLayout, QInputDialog, QLabel, QLineEdit, QMainWindow,
                               QMessageBox, QPlainTextEdit, QPushButton, QStatusBar, QTabWidget,
                               QToolButton)

from . import ui

APP_NAME = "Notepad"
DESKTOP_ID = "portals-notepad"
UNTITLED = "Untitled"
ZOOM_STEPS = (10, 25, 50, 75, 90, 100, 110, 125, 150, 175, 200, 250, 300, 400, 500)


# ------------------------------------------------------------------ files ---

def read_text(path):
    """(text, encoding, newline) of a file. Text uses \\n inside the editor."""
    with open(path, "rb") as f:
        data = f.read()
    encoding = "utf-8"
    if data.startswith(b"\xef\xbb\xbf"):
        encoding, data = "utf-8-sig", data[3:]
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        encoding = "cp1252"
        text = data.decode("cp1252", errors="replace")
    newline = "\r\n" if "\r\n" in text else "\n"
    return text.replace("\r\n", "\n").replace("\r", "\n"), encoding, newline


def write_text(path, text, encoding="utf-8", newline="\n"):
    data = text.replace("\n", newline).encode(encoding, errors="replace")
    tmp = path + ".portals-save"
    with open(tmp, "wb") as f:
        f.write(data)
    try:
        os.chmod(tmp, os.stat(path).st_mode & 0o7777)
    except OSError:
        pass
    os.replace(tmp, path)


def encoding_label(encoding):
    return {"utf-8": "UTF-8", "utf-8-sig": "UTF-8 with BOM", "cp1252": "ANSI"}.get(encoding, encoding)


# ------------------------------------------------------------------- tabs ---

class Page(QPlainTextEdit):
    def __init__(self, path=None, parent=None):
        super().__init__(parent)
        self.path = None
        self.encoding = "utf-8"
        self.newline = "\r\n"            # new files: Windows line endings, like Notepad
        self.setFrameShape(QPlainTextEdit.Shape.NoFrame)
        self.setTabStopDistance(4 * self.fontMetrics().horizontalAdvance(" "))
        if path:
            self.load(path)

    def load(self, path):
        text, self.encoding, self.newline = read_text(path)
        self.setPlainText(text)
        self.path = os.path.abspath(path)
        self.document().setModified(False)

    def save(self, path=None):
        path = os.path.abspath(path or self.path)
        write_text(path, self.toPlainText(), self.encoding, self.newline)
        self.path = path
        self.document().setModified(False)

    def title(self):
        name = os.path.basename(self.path) if self.path else UNTITLED
        return ("• " if self.document().isModified() else "") + name


# ------------------------------------------------------------ find dialog ---

class FindDialog(QDialog):
    def __init__(self, win, replace=False):
        super().__init__(win)
        self.win = win
        self.setWindowTitle("Replace" if replace else "Find")
        g = QGridLayout(self)
        self.find = QLineEdit()
        self.replace = QLineEdit()
        self.case = QCheckBox("Match case")
        g.addWidget(QLabel("Find:"), 0, 0)
        g.addWidget(self.find, 0, 1)
        if replace:
            g.addWidget(QLabel("Replace with:"), 1, 0)
            g.addWidget(self.replace, 1, 1)
        g.addWidget(self.case, 2, 1)
        buttons = QDialogButtonBox()
        nxt = QPushButton("Find next")
        nxt.setDefault(True)
        nxt.clicked.connect(lambda: self.win.find_next(self.find.text(), self.case.isChecked()))
        buttons.addButton(nxt, QDialogButtonBox.ButtonRole.ActionRole)
        if replace:
            one = QPushButton("Replace")
            one.clicked.connect(lambda: self.win.replace_one(
                self.find.text(), self.replace.text(), self.case.isChecked()))
            every = QPushButton("Replace all")
            every.clicked.connect(lambda: self.win.replace_all(
                self.find.text(), self.replace.text(), self.case.isChecked()))
            buttons.addButton(one, QDialogButtonBox.ButtonRole.ActionRole)
            buttons.addButton(every, QDialogButtonBox.ButtonRole.ActionRole)
        buttons.addButton(QDialogButtonBox.StandardButton.Close)
        buttons.rejected.connect(self.close)
        g.addWidget(buttons, 3, 0, 1, 2)


# ----------------------------------------------------------------- window ---

class NotepadWindow(QMainWindow):
    def __init__(self, files=()):
        super().__init__()
        self.resize(900, 620)
        self.zoom = 100
        self.base_font = QFontDatabase.systemFont(QFontDatabase.SystemFont.FixedFont)
        self.base_font.setPointSizeF(11)
        self.wrap = True
        self.tabs = QTabWidget()
        self.tabs.setDocumentMode(True)
        self.tabs.setTabsClosable(True)
        self.tabs.setMovable(True)
        self.tabs.tabCloseRequested.connect(lambda i: self.close_tab(i))
        self.tabs.currentChanged.connect(lambda _i: self.refresh())
        plus = QToolButton(self.tabs)          # parented: see ui.submenu on PySide 6.8
        plus.setText("+")
        plus.setToolTip("New tab (Ctrl+T)")
        plus.setAutoRaise(True)
        plus.clicked.connect(lambda: self.new_tab())
        self.tabs.setCornerWidget(plus, Qt.Corner.TopRightCorner)
        self.setCentralWidget(self.tabs)
        self.status = QStatusBar()
        self.pos_label, self.chars_label = QLabel(), QLabel()
        self.zoom_label, self.eol_label, self.enc_label = QLabel(), QLabel(), QLabel()
        for w in (self.pos_label, self.chars_label):
            self.status.addWidget(w)
        for w in (self.zoom_label, self.eol_label, self.enc_label):
            self.status.addPermanentWidget(w)
        self.setStatusBar(self.status)
        self._build_menus()
        self.find_text, self.find_case = "", False
        for path in files:
            self.open_path(path)
        if not self.tabs.count():
            self.new_tab()

    # -- menus
    def _act(self, menu, text, keys, slot, checkable=False):
        a = QAction(text, self)
        if keys:
            a.setShortcuts([QKeySequence(k) for k in keys])
        a.setCheckable(checkable)
        a.triggered.connect(slot)
        menu.addAction(a)
        return a

    def _build_menus(self):
        mb = self.menuBar()
        f = ui.submenu(mb, "&File")
        self._act(f, "New tab", ["Ctrl+T"], lambda: self.new_tab())
        self._act(f, "New window", ["Ctrl+Shift+N"], self.new_window)
        self._act(f, "Open...", ["Ctrl+O"], self.open_dialog)
        self._act(f, "Save", ["Ctrl+S"], lambda: self.save())
        self._act(f, "Save as...", ["Ctrl+Shift+S"], lambda: self.save(ask=True))
        f.addSeparator()
        self._act(f, "Close tab", ["Ctrl+W"], lambda: self.close_tab(self.tabs.currentIndex()))
        self._act(f, "Exit", [], self.close)
        e = ui.submenu(mb, "&Edit")
        self._act(e, "Undo", ["Ctrl+Z"], lambda: self.page().undo())
        self._act(e, "Redo", ["Ctrl+Y"], lambda: self.page().redo())
        e.addSeparator()
        self._act(e, "Cut", ["Ctrl+X"], lambda: self.page().cut())
        self._act(e, "Copy", ["Ctrl+C"], lambda: self.page().copy())
        self._act(e, "Paste", ["Ctrl+V"], lambda: self.page().paste())
        e.addSeparator()
        self._act(e, "Find...", ["Ctrl+F"], lambda: self.find_dialog(False))
        self._act(e, "Find next", ["F3"], lambda: self.find_next(self.find_text, self.find_case))
        self._act(e, "Replace...", ["Ctrl+H"], lambda: self.find_dialog(True))
        self._act(e, "Go to...", ["Ctrl+G"], self.go_to)
        e.addSeparator()
        self._act(e, "Select all", ["Ctrl+A"], lambda: self.page().selectAll())
        self._act(e, "Time/Date", ["F5"], self.insert_time)
        self._act(e, "Font...", [], self.choose_font)
        v = ui.submenu(mb, "&View")
        self._act(v, "Zoom in", ["Ctrl++", "Ctrl+="], lambda: self.set_zoom(+1))
        self._act(v, "Zoom out", ["Ctrl+-"], lambda: self.set_zoom(-1))
        self._act(v, "Restore default zoom", ["Ctrl+0"], lambda: self.set_zoom(0))
        self.wrap_action = self._act(v, "Word wrap", [], self.toggle_wrap, checkable=True)
        self.wrap_action.setChecked(self.wrap)

    # -- tabs
    def page(self):
        return self.tabs.currentWidget()

    def pages(self):
        return [self.tabs.widget(i) for i in range(self.tabs.count())]

    def new_tab(self, path=None):
        p = Page(path)
        p.setFont(self.scaled_font())
        p.setLineWrapMode(QPlainTextEdit.LineWrapMode.WidgetWidth if self.wrap
                          else QPlainTextEdit.LineWrapMode.NoWrap)
        p.cursorPositionChanged.connect(self.refresh)
        p.textChanged.connect(self.refresh)
        p.document().modificationChanged.connect(lambda _m: self.refresh())
        i = self.tabs.addTab(p, p.title())
        self.tabs.setCurrentIndex(i)
        p.setFocus()
        self.refresh()
        return p

    def open_path(self, path):
        for i, p in enumerate(self.pages()):
            if p.path == os.path.abspath(path):
                self.tabs.setCurrentIndex(i)
                return p
        cur = self.page()
        reuse = (cur is not None and cur.path is None and not cur.document().isModified()
                 and not cur.toPlainText())
        try:
            if reuse:
                cur.load(path)
                self.refresh()
                return cur
            if not os.path.exists(path):      # `notepad new.txt` starts a new file there
                p = self.new_tab()
                p.path = os.path.abspath(path)
                self.refresh()
                return p
            return self.new_tab(path)
        except OSError as e:
            QMessageBox.warning(self, APP_NAME, f"Couldn't open “{path}”:\n{e.strerror or e}")
            return None

    def open_dialog(self):
        paths, _ = QFileDialog.getOpenFileNames(self, "Open", self._dir(),
                                                "Text documents (*.txt);;All files (*)")
        for path in paths:
            self.open_path(path)

    def _dir(self):
        p = self.page()
        return os.path.dirname(p.path) if p and p.path else os.path.expanduser("~/Documents")

    def save(self, page=None, ask=False):
        page = page or self.page()
        path = page.path
        if ask or not path:
            start = path or os.path.join(self._dir(), "Untitled.txt")
            path, _ = QFileDialog.getSaveFileName(self, "Save as", start,
                                                  "Text documents (*.txt);;All files (*)")
            if not path:
                return False
        try:
            page.save(path)
        except OSError as e:
            QMessageBox.warning(self, APP_NAME, f"Couldn't save “{path}”:\n{e.strerror or e}")
            return False
        self.refresh()
        return True

    def confirm_close(self, page):
        """True when the page may close (saved, discarded, or nothing to save)."""
        if not page.document().isModified():
            return True
        name = os.path.basename(page.path) if page.path else UNTITLED
        box = QMessageBox(self)
        box.setWindowTitle(APP_NAME)
        box.setText(f"Do you want to save changes to {name}?")
        save = box.addButton("Save", QMessageBox.ButtonRole.AcceptRole)
        dont = box.addButton("Don't save", QMessageBox.ButtonRole.DestructiveRole)
        box.addButton("Cancel", QMessageBox.ButtonRole.RejectRole)
        box.setDefaultButton(save)
        box.exec()
        if box.clickedButton() is save:
            return self.save(page)
        return box.clickedButton() is dont

    def close_tab(self, i):
        page = self.tabs.widget(i)
        if page is None or not self.confirm_close(page):
            return False
        self.tabs.removeTab(i)
        page.deleteLater()
        if not self.tabs.count():
            self.close()
        return True

    def closeEvent(self, ev):
        for p in self.pages():
            self.tabs.setCurrentWidget(p)
            if not self.confirm_close(p):
                ev.ignore()
                return
        ev.accept()

    def new_window(self):
        w = NotepadWindow()
        w.show()
        _windows.append(w)

    # -- edit
    def find_dialog(self, replace):
        d = FindDialog(self, replace)
        sel = self.page().textCursor().selectedText()
        d.find.setText(sel or self.find_text)
        d.case.setChecked(self.find_case)
        d.show()
        self._find_dialog = d

    def _flags(self, case):
        return QTextDocument.FindFlag.FindCaseSensitively if case else QTextDocument.FindFlag(0)

    def find_next(self, text, case=False):
        self.find_text, self.find_case = text, case
        if not text:
            return False
        p = self.page()
        if p.find(text, self._flags(case)):
            return True
        c = p.textCursor()                  # wrap around to the top
        c.movePosition(QTextCursor.MoveOperation.Start)
        p.setTextCursor(c)
        return p.find(text, self._flags(case))

    def replace_one(self, text, new, case=False):
        p = self.page()
        sel = p.textCursor().selectedText()
        if sel and (sel == text if case else sel.lower() == text.lower()):
            p.textCursor().insertText(new)
        return self.find_next(text, case)

    def replace_all(self, text, new, case=False):
        if not text:
            return 0
        p = self.page()
        c = p.textCursor()
        c.beginEditBlock()                  # one undo step, like Notepad
        c.movePosition(QTextCursor.MoveOperation.Start)
        p.setTextCursor(c)
        n = 0
        while p.find(text, self._flags(case)):
            p.textCursor().insertText(new)
            n += 1
        c.endEditBlock()
        return n

    def go_to(self):
        p = self.page()
        n, ok = QInputDialog.getInt(self, "Go to line", "Line number:",
                                    p.textCursor().blockNumber() + 1, 1, p.blockCount())
        if ok:
            self.go_to_line(n)

    def go_to_line(self, n):
        p = self.page()
        block = p.document().findBlockByNumber(max(0, n - 1))
        c = p.textCursor()
        c.setPosition(block.position())
        p.setTextCursor(c)

    def insert_time(self):
        import datetime
        self.page().insertPlainText(datetime.datetime.now().strftime("%H:%M %d/%m/%Y"))

    # -- view
    def scaled_font(self):
        f = QFont(self.base_font)
        f.setPointSizeF(self.base_font.pointSizeF() * self.zoom / 100)
        return f

    def set_zoom(self, step):
        if step == 0:
            self.zoom = 100
        else:
            i = min(range(len(ZOOM_STEPS)), key=lambda k: abs(ZOOM_STEPS[k] - self.zoom))
            self.zoom = ZOOM_STEPS[max(0, min(len(ZOOM_STEPS) - 1, i + step))]
        for p in self.pages():
            p.setFont(self.scaled_font())
        self.refresh()

    def choose_font(self):
        ok, font = QFontDialog.getFont(self.base_font, self)
        if ok:
            self.base_font = font
            self.apply_font()

    def apply_font(self):
        for p in self.pages():
            p.setFont(self.scaled_font())
        self.refresh()

    def toggle_wrap(self):
        self.wrap = self.wrap_action.isChecked()
        mode = (QPlainTextEdit.LineWrapMode.WidgetWidth if self.wrap
                else QPlainTextEdit.LineWrapMode.NoWrap)
        for p in self.pages():
            p.setLineWrapMode(mode)

    # -- status
    def refresh(self):
        p = self.page()
        if p is None:
            return
        for i, q in enumerate(self.pages()):
            self.tabs.setTabText(i, q.title())
            self.tabs.setTabToolTip(i, q.path or UNTITLED)
        c = p.textCursor()
        self.pos_label.setText(f"Ln {c.blockNumber() + 1}, Col {c.positionInBlock() + 1}")
        self.chars_label.setText(f"{len(p.toPlainText()):,} characters")
        self.zoom_label.setText(f"{self.zoom}%")
        self.eol_label.setText("Windows (CRLF)" if p.newline == "\r\n" else "Unix (LF)")
        self.enc_label.setText(encoding_label(p.encoding))
        name = os.path.basename(p.path) if p.path else UNTITLED
        mark = "*" if p.document().isModified() else ""
        self.setWindowTitle(f"{mark}{name} - {APP_NAME}")

    def sizeHint(self):
        return QSize(900, 620)


_windows = []

USAGE = __doc__


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    if args and args[0] in ("-h", "--help"):
        print(USAGE.strip())
        return 0
    app = ui.make_app(sys.argv[:1], APP_NAME, DESKTOP_ID, "accessories-text-editor", "text-x-generic")
    win = NotepadWindow([a for a in args if not a.startswith("-")])
    win.show()
    _windows.append(win)
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
