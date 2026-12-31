"""Offscreen tests for Portals Files.

Run:  QT_QPA_PLATFORM=offscreen python3 -m pytest tests/files/test_files.py
 (or: QT_QPA_PLATFORM=offscreen python3 tests/files/test_files.py)
Works on a temporary home folder; `gio` is replaced by a fake script on PATH.
Screenshots (1100x700) are written to tests/files/screens/.
"""
import atexit
import json
import os
import shutil
import sys
import tempfile
import time

os.environ["QT_QPA_PLATFORM"] = os.environ.get("QT_QPA_PLATFORM") or "offscreen"
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))
SCREENS = os.path.join(HERE, "screens")
os.makedirs(SCREENS, exist_ok=True)

TMP = tempfile.mkdtemp(prefix="portals-files-test-")
atexit.register(shutil.rmtree, TMP, True)
HOME = os.path.join(TMP, "home")
FAKEBIN = os.path.join(TMP, "bin")
GIO_LOG = os.path.join(TMP, "gio.log")
os.makedirs(HOME)
os.makedirs(FAKEBIN)
os.environ.update({
    "HOME": HOME,
    "XDG_CONFIG_HOME": os.path.join(HOME, ".config"),
    "XDG_DATA_HOME": os.path.join(HOME, ".local", "share"),
    "XDG_CACHE_HOME": os.path.join(HOME, ".cache"),
    "FAKE_GIO_LOG": GIO_LOG,
    "PATH": FAKEBIN + os.pathsep + os.environ.get("PATH", ""),
})

FAKE_GIO = r'''#!%s
import datetime, os, shutil, sys, urllib.parse
with open(os.environ["FAKE_GIO_LOG"], "a") as f:
    f.write(" ".join(sys.argv[1:]) + "\n")
a = sys.argv[1:]
if a[:1] == ["trash"]:
    rest = a[1:]
    if "--help" in rest:
        print("Usage: gio trash [OPTION...] [LOCATION...]\n  -f, --force\n  --empty")
        sys.exit(0)
    if "--empty" in rest:
        sys.exit(0)
    if rest[:1] == ["--"]:
        rest = rest[1:]
    trash = os.path.join(os.environ["XDG_DATA_HOME"], "Trash")
    os.makedirs(os.path.join(trash, "files"), exist_ok=True)
    os.makedirs(os.path.join(trash, "info"), exist_ok=True)
    for p in rest:
        name = os.path.basename(p)
        n = 1
        while os.path.lexists(os.path.join(trash, "files", name)):
            n += 1
            name = "%%s.%%d" %% (os.path.basename(p), n)
        shutil.move(p, os.path.join(trash, "files", name))
        with open(os.path.join(trash, "info", name + ".trashinfo"), "w") as f:
            f.write("[Trash Info]\nPath=%%s\nDeletionDate=%%s\n" %% (
                urllib.parse.quote(os.path.abspath(p)),
                datetime.datetime.now().isoformat(timespec="seconds")))
    sys.exit(0)
if a[:1] == ["mime"]:
    print("Default application for “%%s”: fake-editor.desktop" %% a[1])
    print("Registered applications:\n\tfake-editor.desktop\n\tmissing.desktop")
    print("Recommended applications:\n\tfake-editor.desktop")
sys.exit(0)
''' % sys.executable
with open(os.path.join(FAKEBIN, "gio"), "w") as f:
    f.write(FAKE_GIO)
os.chmod(os.path.join(FAKEBIN, "gio"), 0o755)

from PySide6.QtCore import QMimeData, QPoint, QPointF, Qt, QUrl  # noqa: E402
from PySide6.QtGui import QDropEvent, QIcon, QImage, QPainter, QColor  # noqa: E402
from PySide6.QtTest import QTest  # noqa: E402
from PySide6.QtWidgets import QAbstractItemView, QApplication, QLineEdit  # noqa: E402

app = QApplication.instance() or QApplication(["test"])
# pip PySide6 does not look in /usr/share/icons; use a real theme when one exists
QIcon.setThemeSearchPaths(QIcon.themeSearchPaths() + ["/usr/share/icons"])
for theme in ("breeze", "Adwaita"):
    if os.path.isdir(os.path.join("/usr/share/icons", theme)):
        QIcon.setThemeName(theme)
        break

from portals import core  # noqa: E402
from portals.files import app as fapp, config, drives, jobs, ops  # noqa: E402
from portals.files.widgets import THISPC, TRASH  # noqa: E402

DOCS = os.path.join(HOME, "Documents")
DOWN = os.path.join(HOME, "Downloads")
CAPS = os.path.join(TMP, "capsules")
CALLS = []
ANSWERS = {"yes_no": True, "conflict": ("keep", False)}
SIZE = (1100, 700)
# the mount table seen by Files (drives.provider); test_drives.py adds disks here
GiB = 1024 ** 3
VOLUMES = [{"device": "/dev/nvme0n1p2", "root": "/", "fstype": "ext4", "uuid": "root-uuid",
            "label": "", "total": 476 * GiB, "free": 301 * GiB, "removable": False}]


def win(path):
    """Expected Windows form of a path on the system disk (C: is /)."""
    return "C:" + path.replace("/", "\\")


def build_tree():
    for d in ("Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos"):
        os.makedirs(os.path.join(HOME, d), exist_ok=True)
    os.makedirs(os.path.join(DOCS, "Projects", "deep", "nested"), exist_ok=True)
    os.makedirs(os.path.join(DOCS, "Invoices 2026"), exist_ok=True)
    os.makedirs(os.path.join(DOCS, "Recipes"), exist_ok=True)
    files = {
        "report.txt": "quarterly report\n" * 200,
        "notes.md": "# notes\n",
        "budget.csv": "a,b\n1,2\n" * 900,
        "letter.odt": "x" * 23000,
        "Projects/plan.txt": "plan",
        "Projects/deep/nested/needle-file.txt": "found me",
        "Recipes/needle and thread.txt": "sewing",
        ".hidden.txt": "secret",
    }
    for rel, content in files.items():
        with open(os.path.join(DOCS, rel), "w") as f:
            f.write(content)
    img = QImage(64, 48, QImage.Format.Format_RGB32)
    img.fill(QColor("#e8a33d"))
    img.save(os.path.join(DOCS, "holiday.png"))
    with open(os.path.join(DOWN, "setup.exe"), "wb") as f:
        f.write(b"MZ" + b"\0" * 4096)
    with open(os.path.join(DOWN, "tool.msi"), "wb") as f:
        f.write(b"\xd0\xcf" + b"\0" * 1024)
    drive = os.path.join(CAPS, "npp", "drive_c", "Program Files", "Notepad++")
    os.makedirs(drive, exist_ok=True)
    with open(os.path.join(drive, "notepad++.exe"), "wb") as f:
        f.write(b"MZ")
    apps = os.path.join(os.environ["XDG_DATA_HOME"], "applications")
    os.makedirs(apps, exist_ok=True)
    with open(os.path.join(apps, "fake-editor.desktop"), "w") as f:
        f.write("[Desktop Entry]\nType=Application\nName=Fake Editor\nExec=true %f\n"
                "Icon=accessories-text-editor\n")


build_tree()
def _ask_yes_no(parent, title, text, yes="Yes", no="No"):
    CALLS.append(("ask", title, text))
    return ANSWERS["yes_no"]


def patch():
    """Fakes for the parts that would start programs or ask questions. Applied
    for every window, so other test modules in the same run can't undo them."""
    core.capsules_root = lambda: CAPS
    core.list_capsules = lambda: [{"name": "npp", "path": os.path.join(CAPS, "npp"),
                                   "bundle": "2027.1", "created": "", "installer": "npp.exe",
                                   "apps": [{"title": "Notepad++"}], "size_bytes": None}]
    core.install_file = lambda path: CALLS.append(("install", path))
    fapp.show_error = lambda parent, title, text: CALLS.append(("error", text))
    fapp.ask_yes_no = _ask_yes_no
    jobs.ask_conflict = lambda parent, src, dst: (CALLS.append(("conflict", src, dst)),
                                                  ANSWERS["conflict"])[1]
    ops.open_path = lambda path: CALLS.append(("open", path))
    drives.provider = lambda: [dict(v) for v in VOLUMES]


# ----------------------------------------------------------------- helpers ---

# CI machines are slower: stretch the short fixed waits there.
SLOW = 5 if os.environ.get("CI") else 1


def pump(ms=30):
    end = time.monotonic() + ms * SLOW / 1000
    while time.monotonic() < end:
        app.processEvents()
        time.sleep(0.005)


def wait(cond, timeout=6.0, what="condition"):
    end = time.monotonic() + timeout * SLOW
    while time.monotonic() < end:
        app.processEvents()
        if cond():
            return True
        time.sleep(0.01)
    raise AssertionError(f"timed out waiting for {what}")


def names(tab):
    root = tab.details.rootIndex()
    return sorted(tab.proxy.index(r, 0, root).data() for r in range(tab.proxy.rowCount(root)))


def window(path=DOCS):
    patch()
    CALLS.clear()
    w = fapp.FilesWindow([path])
    w.resize(*SIZE)
    w.show()
    tab = w.current_tab()
    wait(lambda: tab.loaded, what="folder loaded")
    pump(80)
    return w


def close(w):
    w.close()
    w.deleteLater()
    pump(20)


def select(tab, *paths):
    tab.select_paths([os.path.join(tab.current_dir(), p) for p in paths])
    wait(lambda: len(tab.selected_paths()) == len(paths), what=f"selection {paths}")
    pump(80)        # status bar and actions follow the selection after a short delay


def wait_jobs(w):
    wait(lambda: not w.jobs, what="file job")
    pump(50)


def shot(w, name, overlay=None, at=None):
    pix = w.grab()
    if overlay is not None:
        p = QPainter(pix)
        op = overlay.grab()
        if at is None:
            at = QPoint((pix.width() - op.width()) // 2, (pix.height() - op.height()) // 2)
        p.drawPixmap(at, op)
        p.end()
    assert (pix.width(), pix.height()) == SIZE, (pix.width(), pix.height())
    pix.save(os.path.join(SCREENS, name))


# ------------------------------------------------------------------- tests ---

def test_names_and_ops():
    d = tempfile.mkdtemp(dir=TMP)
    open(os.path.join(d, "a.txt"), "w").close()
    assert ops.keep_both_name(d, "a.txt") == "a (2).txt"
    assert ops.copy_name(d, "a.txt") == "a - Copy.txt"
    open(os.path.join(d, "a - Copy.txt"), "w").close()
    assert ops.copy_name(d, "a.txt") == "a - Copy (2).txt"
    assert ops.new_item_name(d, "New folder", True) == "New folder"
    assert ops.validate_name("") and ops.validate_name("a/b") and ops.validate_name("..")
    assert ops.validate_name("ok name.txt") is None
    # merging folders asks only for the conflicting file
    src = os.path.join(d, "src", "box")
    dst = os.path.join(d, "dst")
    os.makedirs(src)
    os.makedirs(os.path.join(dst, "box"))
    for p, t in ((os.path.join(src, "one"), "new"), (os.path.join(src, "two"), "2"),
                 (os.path.join(dst, "box", "one"), "old")):
        with open(p, "w") as f:
            f.write(t)
    asked = []
    op = ops.FileOperation("copy", [src], dst,
                           ask=lambda s, t: (asked.append(t), ("replace", False))[1])
    op.run()
    assert asked == [os.path.join(dst, "box", "one")] and not op.errors
    assert open(os.path.join(dst, "box", "one")).read() == "new"
    assert os.path.isfile(os.path.join(dst, "box", "two"))
    # a folder can't be copied into itself
    op = ops.FileOperation("copy", [os.path.join(d, "src")], src).run()
    assert op.errors


def test_navigation_back_forward_up():
    w = window(DOCS)
    tab = w.current_tab()
    assert "report.txt" in names(tab) and "Projects" in names(tab)
    assert w.windowTitle() == "Documents - Files"
    tab.navigate(os.path.join(DOCS, "Projects"))
    wait(lambda: tab.loaded and "plan.txt" in names(tab), what="Projects")
    tab.go_back()
    assert tab.location == DOCS
    tab.go_forward()
    assert tab.location == os.path.join(DOCS, "Projects")
    w.actions_["up"].trigger()
    assert tab.location == DOCS
    wait(lambda: tab.selected_paths() == [os.path.join(DOCS, "Projects")], what="child selected")
    # double click on a folder navigates
    idx = tab.proxy_index(os.path.join(DOCS, "Recipes"))
    tab._double_clicked(idx)
    assert tab.location == os.path.join(DOCS, "Recipes")
    # up from / goes to This PC
    tab.navigate("/")
    assert tab.parent_location() == THISPC
    close(w)


def test_breadcrumb_typing():
    w = window(DOCS)
    tab = w.current_tab()
    labels = [s[0] for s in w.segments(tab)]
    assert labels == ["Home", "Documents"]
    w.actions_["address"].trigger()
    assert w.address.editing() and w.address.edit.text() == win(DOCS)
    w.address.edit.setText("~/Downloads")
    QTest.keyClick(w.address.edit, Qt.Key.Key_Return)
    assert tab.location == DOWN and not w.address.editing()
    # click the "Home" crumb
    btn = [p[0] for p in w.address._pairs if p[2] == "Home"][0]
    btn.click()
    assert tab.location == HOME
    # unknown path -> error, file path -> its folder with the file selected
    w.go_typed("/no/such/folder")
    assert CALLS and CALLS[-1][0] == "error"
    w.go_typed(os.path.join(DOCS, "notes.md"))
    assert tab.location == DOCS
    wait(lambda: tab.selected_paths() == [os.path.join(DOCS, "notes.md")], what="file selected")
    # capsule folders show as a C: drive
    tab.navigate(os.path.join(CAPS, "npp", "drive_c", "Program Files"))
    assert [s[0] for s in w.segments(tab)] == ["This PC", "Notepad++", "C:", "Program Files"]
    w.go_typed("This PC")
    assert tab.location == THISPC
    close(w)


def _editor(view):
    eds = [e for e in view.viewport().findChildren(QLineEdit) if e.isVisible()]
    return eds[0] if eds else None


def test_new_folder_and_rename():
    work = os.path.join(DOCS, "work")
    os.makedirs(work, exist_ok=True)
    w = window(work)
    tab = w.current_tab()
    w.actions_["new_folder"].trigger()
    assert os.path.isdir(os.path.join(work, "New folder"))
    wait(lambda: tab.details.state() == QAbstractItemView.State.EditingState, what="editor")
    ed = _editor(tab.details)
    ed.setText("Alpha")
    QTest.keyClick(ed, Qt.Key.Key_Return)
    wait(lambda: os.path.isdir(os.path.join(work, "Alpha")), what="renamed to Alpha")
    # second new folder gets a number
    os.mkdir(os.path.join(work, "New folder"))
    path = w.new_folder()
    assert path.endswith("New folder (2)")
    wait(lambda: tab.details.state() == QAbstractItemView.State.EditingState, what="editor 2")
    QTest.keyClick(_editor(tab.details), Qt.Key.Key_Escape)
    # new text document; the editor selects the name without extension
    w.actions_["new_text"].trigger()
    wait(lambda: tab.details.state() == QAbstractItemView.State.EditingState, what="editor 3")
    pump(30)
    ed = _editor(tab.details)
    assert ed.selectedText() == "New Text Document"
    QTest.keyClick(ed, Qt.Key.Key_Escape)
    # F2 rename of a selected item
    select(tab, "Alpha")
    w.actions_["rename"].trigger()
    wait(lambda: _editor(tab.details) is not None, what="F2 editor")
    ed = _editor(tab.details)
    ed.setText("Beta")
    QTest.keyClick(ed, Qt.Key.Key_Return)
    wait(lambda: os.path.isdir(os.path.join(work, "Beta")), what="renamed to Beta")
    # renaming onto an existing name is refused
    select(tab, "Beta")
    w.actions_["rename"].trigger()
    wait(lambda: _editor(tab.details) is not None, what="F2 editor 2")
    ed = _editor(tab.details)
    ed.setText("New folder")
    QTest.keyClick(ed, Qt.Key.Key_Return)
    pump(50)
    assert os.path.isdir(os.path.join(work, "Beta"))
    assert any(c[0] == "error" and "already" in c[1] for c in CALLS)
    close(w)
    shutil.rmtree(work)


def test_copy_paste_cut_and_conflicts():
    dst = os.path.join(HOME, "Desktop")
    w = window(DOCS)
    tab = w.current_tab()
    select(tab, "report.txt")
    w.actions_["copy"].trigger()
    assert w.clipboard_paths() == ([os.path.join(DOCS, "report.txt")], False)
    tab.navigate(dst)
    wait(lambda: tab.loaded, what="Desktop")
    assert w.actions_["paste"].isEnabled()
    w.actions_["paste"].trigger()
    wait_jobs(w)
    assert os.path.isfile(os.path.join(dst, "report.txt"))
    wait(lambda: tab.selected_paths() == [os.path.join(dst, "report.txt")], what="pasted selected")
    # paste again: conflict -> Keep both
    ANSWERS["conflict"] = ("keep", False)
    w.paste()
    wait_jobs(w)
    assert any(c[0] == "conflict" for c in CALLS)
    assert os.path.isfile(os.path.join(dst, "report (2).txt"))
    # conflict -> Skip leaves things alone
    n = len(os.listdir(dst))
    ANSWERS["conflict"] = ("skip", True)
    w.paste()
    wait_jobs(w)
    assert len(os.listdir(dst)) == n
    # paste into the same folder makes "- Copy"
    tab.navigate(DOCS)
    w.paste()
    wait_jobs(w)
    assert os.path.isfile(os.path.join(DOCS, "report - Copy.txt"))
    os.unlink(os.path.join(DOCS, "report - Copy.txt"))
    # cut + paste moves, then clears the clipboard
    wait(lambda: "report - Copy.txt" not in names(tab), what="model update")
    select(tab, "notes.md")
    w.actions_["cut"].trigger()
    assert w.clipboard_paths()[1] is True
    tab.navigate(dst)
    w.actions_["paste"].trigger()
    wait_jobs(w)
    assert os.path.isfile(os.path.join(dst, "notes.md"))
    assert not os.path.exists(os.path.join(DOCS, "notes.md"))
    assert w.clipboard_paths()[0] == []
    shutil.move(os.path.join(dst, "notes.md"), os.path.join(DOCS, "notes.md"))
    # drag and drop with Ctrl copies
    tab.navigate(dst)
    wait(lambda: tab.loaded, what="Desktop again")
    mime = QMimeData()
    mime.setUrls([QUrl.fromLocalFile(os.path.join(DOCS, "budget.csv"))])
    vp = tab.details.viewport()
    ev = QDropEvent(QPointF(vp.width() - 5, vp.height() - 5),
                    Qt.DropAction.CopyAction | Qt.DropAction.MoveAction, mime,
                    Qt.MouseButton.NoButton, Qt.KeyboardModifier.ControlModifier)
    tab.details.dropEvent(ev)
    wait_jobs(w)
    assert os.path.isfile(os.path.join(dst, "budget.csv"))
    assert os.path.isfile(os.path.join(DOCS, "budget.csv"))
    close(w)
    for n in os.listdir(dst):
        os.unlink(os.path.join(dst, n))


def test_delete_to_trash_and_restore():
    victim = os.path.join(DOCS, "old draft.txt")
    with open(victim, "w") as f:
        f.write("draft")
    open(GIO_LOG, "w").close()
    w = window(DOCS)
    tab = w.current_tab()
    wait(lambda: "old draft.txt" in names(tab), what="victim listed")
    select(tab, "old draft.txt")
    w.actions_["delete"].trigger()
    wait_jobs(w)
    assert not os.path.exists(victim)
    assert f"trash -- {victim}" in open(GIO_LOG).read()
    assert not [c for c in CALLS if c[0] == "ask"]          # no question for the Trash
    wait(lambda: "old draft.txt" not in names(tab), what="victim gone")
    # the Trash view lists it and can restore it
    w.nav.location_clicked.emit(TRASH)
    assert tab.mode == "trash"
    wait(lambda: tab.trash_model.rowCount() == 1, what="trash listing")
    assert tab.trash_model.item(0, 0).text() == "old draft.txt"
    assert tab.trash_model.item(0, 1).text() == DOCS
    tab.trash.selectAll()
    pump(60)
    assert w.actions_["restore"].isEnabled() and w.restore_btn.isVisible()
    w.actions_["restore"].trigger()
    wait(lambda: os.path.exists(victim), what="restored")
    wait(lambda: tab.trash_model.rowCount() == 0, what="trash empty")
    # Shift+Delete asks; "No" keeps the file, "Yes" deletes it for good
    tab.navigate(DOCS)
    wait(lambda: "old draft.txt" in names(tab), what="victim back")
    pump(300)                                               # the folder may be read once more, which drops a selection
    select(tab, "old draft.txt")
    ANSWERS["yes_no"] = False
    w.actions_["delete_perm"].trigger()
    wait(lambda: CALLS and CALLS[-1][0] == "ask", what="asked before deleting for good")
    pump(50)
    assert os.path.exists(victim)
    ANSWERS["yes_no"] = True
    w.actions_["delete_perm"].trigger()
    wait_jobs(w)
    assert not os.path.exists(victim)
    assert open(GIO_LOG).read().count("trash -- " + victim) == 1
    close(w)


def test_search_finds_nested_file():
    w = window(DOCS)
    tab = w.current_tab()
    assert w.search_box.placeholderText() == "Search Documents"
    w.actions_["search"].trigger()
    QTest.keyClicks(w.search_box, "needle")
    wait(lambda: tab.searching and tab.search_done, what="search finished")
    pump(80)
    paths = sorted(tab.results_model.item(r, 0).data(Qt.ItemDataRole.UserRole + 1)
                   for r in range(tab.results_model.rowCount()))
    assert paths == [os.path.join(DOCS, "Projects", "deep", "nested", "needle-file.txt"),
                     os.path.join(DOCS, "Recipes", "needle and thread.txt")]
    assert w.address._segments[-1][0] == "Search results in Documents"
    assert w.status_label.text().startswith("2 items")
    # wildcards
    w.search_box.setText("*.csv")
    w._search_now()
    wait(lambda: tab.search_done, what="wildcard search")
    assert tab.results_model.rowCount() == 1
    w.search_box.setText("needle")
    w._search_now()
    wait(lambda: tab.search_done and tab.results_model.rowCount() == 2, what="search again")
    tab.results.selectionModel().select(
        tab.results_model.index(0, 0),
        tab.results.selectionModel().SelectionFlag.Select |
        tab.results.selectionModel().SelectionFlag.Rows)
    pump(60)
    shot(w, "search.png")
    # Esc cancels and returns to the folder
    QTest.keyClick(w.search_box, Qt.Key.Key_Escape)
    assert not tab.searching and w.search_box.text() == ""
    assert tab.currentWidget() is tab.details
    close(w)


def test_hidden_toggle():
    w = window(DOCS)
    tab = w.current_tab()
    assert ".hidden.txt" not in names(tab)
    w.actions_["hidden"].trigger()
    wait(lambda: ".hidden.txt" in names(tab), what="hidden shown")
    assert json.load(open(config.path()))["show_hidden"] is True or w.save_conf() is None
    w.actions_["hidden"].trigger()
    wait(lambda: ".hidden.txt" not in names(tab), what="hidden hidden")
    close(w)


def test_view_switching_and_screens():
    w = window(DOCS)
    tab = w.current_tab()
    for mode, page in (("large", tab.icons), ("small", tab.icons), ("list", tab.icons),
                       ("details", tab.details)):
        w.actions_["view_" + mode].trigger()
        assert tab.currentWidget() is page and w.conf["view"] == mode
    w.actions_["view_large"].trigger()
    assert tab.icons.viewMode() == tab.icons.ViewMode.IconMode
    select(tab, "holiday.png")
    pump(100)
    shot(w, "icons.png")
    w.actions_["view_details"].trigger()
    select(tab, "report.txt", "budget.csv")
    pump(100)
    assert "2 items selected" in w.status_label.text()
    shot(w, "details.png")
    close(w)


def test_exe_double_click_installs():
    w = window(DOWN)
    tab = w.current_tab()
    wait(lambda: "setup.exe" in names(tab), what="setup.exe")
    exe = os.path.join(DOWN, "setup.exe")
    ANSWERS["yes_no"] = True
    tab._double_clicked(tab.proxy_index(exe))
    assert ("install", exe) in CALLS
    assert any(c[0] == "ask" and c[1] == "Install with Portals?" for c in CALLS)
    CALLS.clear()
    ANSWERS["yes_no"] = False
    select(tab, "tool.msi")
    QTest.keyClick(tab.details, Qt.Key.Key_Return)
    assert CALLS and CALLS[0][0] == "ask" and not [c for c in CALLS if c[0] == "install"]
    ANSWERS["yes_no"] = True
    # other files go to gio open
    CALLS.clear()
    w.open_paths([os.path.join(DOCS, "report.txt")])
    assert CALLS == [("open", os.path.join(DOCS, "report.txt"))]
    close(w)


def test_tabs_open_close():
    w = window(DOCS)
    w.actions_["new_tab"].trigger()
    assert len(w.tabs) == 2 and w.tabbar.count() == 2
    assert w.current_tab().location == HOME
    w.current_tab().navigate(DOWN)
    assert w.tabbar.tabText(1) == "Downloads"
    w.tabbar.setCurrentIndex(0)
    assert w.windowTitle() == "Documents - Files"
    assert w.address._text == win(DOCS)
    w.tabbar.setCurrentIndex(1)
    w.actions_["close_tab"].trigger()
    assert len(w.tabs) == 1 and w.current_tab().location == DOCS
    close(w)


def test_context_menu_and_properties():
    w = window(DOCS)
    tab = w.current_tab()
    select(tab, "report.txt")
    view = tab.details
    rect = view.visualRect(tab.proxy_index(os.path.join(DOCS, "report.txt")))
    pos = rect.center()
    menu = w.build_context_menu(tab, view, pos)
    texts = [a.text() for a in menu.actions() if a.text()]
    for t in ("Open", "Open with", "Cut", "Copy", "Copy as path", "Rename", "Delete",
              "Properties"):
        assert t in texts, (t, texts)
    ow = [a.menu() for a in menu.actions() if a.text() == "Open with"][0]
    w._fill_open_with(ow, os.path.join(DOCS, "report.txt"))
    assert [a.text() for a in ow.actions()] == ["Fake Editor"]
    gpos = view.viewport().mapTo(w, pos)
    menu.popup(view.viewport().mapToGlobal(pos))
    pump(150)
    shot(w, "context.png", menu, QPoint(gpos.x(), gpos.y()))
    menu.close()
    # empty area menu
    bg = w.build_context_menu(tab, view, QPoint(view.viewport().width() - 4,
                                                view.viewport().height() - 4))
    assert "New" in [a.text() for a in bg.actions()]
    # copy as path
    select(tab, "report.txt")
    w.actions_["copy_path"].trigger()
    assert QApplication.clipboard().text() == '"%s"' % win(os.path.join(DOCS, "report.txt"))
    # properties of a folder: size counted in a worker
    tab.navigate(HOME)
    wait(lambda: tab.loaded, what="home")
    select(tab, "Documents")
    dlg = w.properties()
    assert dlg.fields["Type"].text() == "File folder"
    wait(lambda: "bytes" in dlg.size_label.text(), what="folder size")
    assert "files" in dlg.contains_label.text()
    assert "Read and write" in dlg.fields[[k for k in dlg.fields if k.startswith("Owner")][0]].text()
    pump(100)
    shot(w, "properties.png", dlg)
    dlg.close()
    close(w)


def test_this_pc():
    w = window(DOCS)
    tab = w.current_tab()
    w.nav.location_clicked.emit(THISPC)
    assert tab.mode == "thispc" and tab.currentWidget() is tab.pc
    roots = [t.location for t in tab.pc.tiles]
    assert "/" in roots and os.path.join(CAPS, "npp", "drive_c") in roots
    assert not w.search_box.isEnabled()
    labels = [w.nav.pc_item.child(i).text(0) for i in range(w.nav.pc_item.childCount())]
    assert labels[0] == "Local Disk (C:)"
    caps = [w.nav.programs_item.child(i).text(0) for i in range(w.nav.programs_item.childCount())]
    assert caps == ["Notepad++"]
    pump(100)
    shot(w, "thispc.png")
    # clicking the capsule opens its C: drive
    w.nav.location_clicked.emit(os.path.join(CAPS, "npp", "drive_c"))
    assert tab.location == os.path.join(CAPS, "npp", "drive_c")
    close(w)


def test_settings_persisted():
    w = window(DOCS)
    tab = w.current_tab()
    w.set_view("list")
    tab.details.setColumnWidth(0, 411)
    tab.details.sortByColumn(1, Qt.SortOrder.DescendingOrder)
    close(w)
    data = json.load(open(config.path()))
    assert data["view"] == "list"
    assert data["columns"]["name"] == 411
    assert data["sort"] == [1, True]
    assert data["window"] == list(SIZE)
    w2 = window(DOCS)
    t2 = w2.current_tab()
    assert t2.view_mode == "list" and t2.currentWidget() is t2.icons
    assert t2.details.columnWidth(0) == 411
    assert w2.actions_["view_list"].isChecked()
    w2.set_view("details")
    close(w2)


def test_main_help(capsys=None):
    assert fapp.main(["--help"]) == 0


if __name__ == "__main__":
    failed = 0
    for name, fn in list(globals().items()):
        if name.startswith("test_") and callable(fn):
            try:
                fn()
                print(f"ok   {name}")
            except Exception:  # noqa: BLE001
                failed += 1
                import traceback
                traceback.print_exc()
                print(f"FAIL {name}")
    sys.exit(1 if failed else 0)
