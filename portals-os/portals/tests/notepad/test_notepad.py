"""Offscreen tests for Portals Notepad.

Run:  QT_QPA_PLATFORM=offscreen python3 -m pytest tests/notepad
"""
import os
import sys
import tempfile

os.environ["QT_QPA_PLATFORM"] = os.environ.get("QT_QPA_PLATFORM") or "offscreen"
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))
SCREENS = os.path.join(HERE, "screens")
os.makedirs(SCREENS, exist_ok=True)

from PySide6.QtWidgets import QApplication, QMessageBox  # noqa: E402

app = QApplication.instance() or QApplication(["portals-notepad-test"])

from portals import notepad  # noqa: E402

TMP = tempfile.mkdtemp(prefix="portals-notepad-test-")


def write(name, data):
    p = os.path.join(TMP, name)
    with open(p, "wb") as f:
        f.write(data)
    return p


def test_read_and_write_keep_the_file_as_it_was():
    p = write("crlf.txt", b"one\r\ntwo\r\n")
    text, enc, nl = notepad.read_text(p)
    assert (text, enc, nl) == ("one\ntwo\n", "utf-8", "\r\n")
    notepad.write_text(p, text + "three", enc, nl)
    assert open(p, "rb").read() == b"one\r\ntwo\r\nthree"
    p = write("ansi.txt", "caf\xe9\n".encode("cp1252"))
    text, enc, nl = notepad.read_text(p)
    assert (text, enc, nl) == ("caf\xe9\n", "cp1252", "\n")
    p = write("bom.txt", b"\xef\xbb\xbfhi")
    assert notepad.read_text(p)[:2] == ("hi", "utf-8-sig")


def test_window_tabs_status_and_save():
    a = write("a.txt", b"hello\r\nworld\r\n")
    win = notepad.NotepadWindow([a])
    win.show()
    app.processEvents()
    assert win.tabs.count() == 1
    assert win.windowTitle() == "a.txt - Notepad"
    assert win.eol_label.text() == "Windows (CRLF)"
    assert win.enc_label.text() == "UTF-8"
    win.go_to_line(2)
    assert win.pos_label.text() == "Ln 2, Col 1"
    win.page().insertPlainText("big ")
    app.processEvents()
    assert win.windowTitle().startswith("*")
    assert win.save()
    assert open(a, "rb").read() == b"hello\r\nbig world\r\n"
    assert not win.windowTitle().startswith("*")
    p2 = win.new_tab()
    assert win.tabs.count() == 2 and p2.path is None
    win.open_path(a)                       # already open: switches to it
    assert win.tabs.count() == 2 and win.page().path == os.path.abspath(a)
    win.set_zoom(+1)
    assert win.zoom_label.text() == "110%"
    win.set_zoom(0)
    assert win.zoom_label.text() == "100%"
    win.grab().save(os.path.join(SCREENS, "notepad.png"))
    win.close()


def test_find_replace_and_unsaved_prompt():
    win = notepad.NotepadWindow()
    p = win.page()
    p.setPlainText("Cat cat CAT")
    assert win.find_next("cat")
    assert win.find_next("cat", case=True)
    assert p.textCursor().selectedText() == "cat"
    assert win.replace_all("cat", "dog") == 3
    assert p.toPlainText() == "dog dog dog"
    p.undo()                               # Replace all is one undo step
    assert p.toPlainText() == "Cat cat CAT"
    assert not p.document().isModified()   # undone back to the loaded text: nothing to save
    p.insertPlainText("!")
    # unsaved: "Don't save" closes, "Cancel" keeps it open
    answers = []

    def fake_exec(box):
        want = answers.pop(0)
        for b in box.buttons():
            if b.text() == want:
                box._clicked = b
        return 0
    orig_exec, orig_clicked = QMessageBox.exec, QMessageBox.clickedButton
    QMessageBox.exec = fake_exec
    QMessageBox.clickedButton = lambda box: box._clicked
    try:
        answers.append("Cancel")
        assert not win.close_tab(0)
        assert win.tabs.count() == 1
        answers.append("Don't save")
        assert win.close_tab(0)
    finally:
        QMessageBox.exec, QMessageBox.clickedButton = orig_exec, orig_clicked


def test_new_file_name_from_command_line():
    path = os.path.join(TMP, "new.txt")
    win = notepad.NotepadWindow([path])
    assert win.page().path == path and not os.path.exists(path)
    win.page().setPlainText("x")
    assert win.save()
    assert open(path, "rb").read() == b"x"
    win.close()
