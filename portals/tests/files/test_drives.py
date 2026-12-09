"""Offscreen tests for drive letters and Windows-style paths in Portals Files.

Run:  QT_QPA_PLATFORM=offscreen python3 -m pytest tests/files/test_drives.py
 (or: QT_QPA_PLATFORM=offscreen python3 tests/files/test_drives.py)
Uses the temporary home and fakes of test_files.py; the mount table is a fake
(drives.provider), eject commands are recorded instead of run.
Screenshots: thispc-letters.png, address-windows.png, change-letter.png.
"""
import json
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_files as tf  # noqa: E402  (sets up HOME, Qt app, fakes)

from PySide6.QtCore import QPoint, Qt  # noqa: E402
from PySide6.QtWidgets import QApplication  # noqa: E402

from portals.files import app as fapp, config, drives  # noqa: E402
from portals.files.dialogs import DriveLetterDialog  # noqa: E402
from portals.files.widgets import THISPC  # noqa: E402

GiB = tf.GiB
HOME, DOCS, TMP = tf.HOME, tf.DOCS, tf.TMP
DATA = os.path.join(TMP, "mnt", "data")            # internal second disk
GAMES = os.path.join(TMP, "mnt", "games")          # internal third disk
USB = os.path.join(TMP, "media", "neil", "KINGSTON")
SD = os.path.join(TMP, "media", "neil", "SDCARD")
for d in (DATA, GAMES, USB, SD, os.path.join(DATA, "Photos", "2026")):
    os.makedirs(d, exist_ok=True)
# the fake disks live in the temporary folder (/tmp/...), which is a system folder
drives.SYSTEM_DIRS = tuple(d for d in drives.SYSTEM_DIRS if not (TMP + "/").startswith(d + "/"))

ROOT = dict(tf.VOLUMES[0])
V_DATA = {"device": "/dev/sda1", "root": DATA, "fstype": "ntfs3", "uuid": "AAAA-DATA",
          "label": "Data", "total": 931 * GiB, "free": 512 * GiB, "removable": False}
V_GAMES = {"device": "/dev/sdb1", "root": GAMES, "fstype": "ext4", "uuid": "BBBB-GAMES",
           "label": "", "total": 238 * GiB, "free": 12 * GiB, "removable": False}
V_USB = {"device": "/dev/sdc1", "root": USB, "fstype": "vfat", "uuid": "1234-USB",
         "label": "KINGSTON", "total": 29 * GiB, "free": 20 * GiB, "removable": True}
V_SD = {"device": "/dev/mmcblk0p1", "root": SD, "fstype": "exfat", "uuid": "5678-SD",
        "label": "", "total": 59 * GiB, "free": 58 * GiB, "removable": True}
# things that must not become drives
NOISE = [
    {"device": "/dev/nvme0n1p2", "root": "/home", "fstype": "btrfs", "uuid": "root-uuid"},
    {"device": "/dev/nvme0n1p1", "root": "/boot/efi", "fstype": "vfat", "uuid": "EFI"},
    {"device": "/dev/loop3", "root": os.path.join(TMP, "snapimg"), "fstype": "squashfs"},
    {"device": "tmpfs", "root": "/run/user/1000", "fstype": "tmpfs"},
    {"device": "/dev/sda1", "root": os.path.join(DATA, "Photos"), "fstype": "ntfs3",
     "uuid": "AAAA-DATA", "label": "Data"},                     # bind mount: same device
    {"device": "/dev/nvme0n1p3", "root": "/var", "fstype": "ext4", "uuid": "VAR"},
]


def set_volumes(*vols):
    tf.VOLUMES[:] = [ROOT] + [dict(v) for v in vols]


def table(*vols, saved=None):
    set_volumes(*vols)
    drives.provider = lambda: [dict(v) for v in tf.VOLUMES]
    t = drives.DriveTable({} if saved is None else saved)
    t.refresh()
    return t


def letters(t):
    return {d["root"]: d["letter"] for d in t.drives}


# ------------------------------------------------------------- pure logic ---

def test_letter_order_and_filtering():
    t = table(V_USB, V_GAMES, V_DATA, *NOISE)
    assert [d["letter"] for d in t.drives] == ["C", "D", "E", "F"]
    assert letters(t) == {"/": "C", DATA: "D", GAMES: "E", USB: "F"}
    labels = [d["label"] for d in t.drives]
    assert labels == ["Local Disk (C:)", "Data (D:)", "Local Disk (E:)", "KINGSTON (F:)"]
    assert [d["removable"] for d in t.drives] == [False, False, False, True]
    assert t.saved == {"uuid:AAAA-DATA": "D", "uuid:BBBB-GAMES": "E", "uuid:1234-USB": "F"}
    # an unnamed SD card is a "USB Drive"; without uuid the key is device + label
    t = table(dict(V_SD, uuid=""))
    assert t.drives[1]["label"] == "USB Drive (D:)"
    assert t.drives[1]["key"] == "dev:/dev/mmcblk0p1|"
    # the system disk is C: even when the mount table doesn't list it
    drives.provider = lambda: [dict(V_DATA)]
    t = drives.DriveTable({})
    t.refresh()
    assert letters(t)["/"] == "C" and letters(t)[DATA] == "D"


def test_letters_stable_across_replug():
    saved = {}
    t = table(V_DATA, V_USB, saved=saved)
    assert letters(t)[USB] == "E"
    # unplug the stick, plug in an SD card: E: stays reserved for the stick
    set_volumes(V_DATA, V_SD)
    assert t.refresh() is True
    assert letters(t)[SD] == "F" and USB not in letters(t)
    # both come back, in the other order: each keeps its letter
    set_volumes(V_SD, V_USB, V_DATA)
    t.refresh()
    assert letters(t) == {"/": "C", DATA: "D", USB: "E", SD: "F"}
    # a new window reading the saved settings sees the same letters
    t2 = drives.DriveTable(json.loads(json.dumps(saved)))
    t2.refresh()
    assert letters(t2) == letters(t)
    # nothing changed -> refresh reports no change
    assert t.refresh() is False


def test_reserved_letters_reused_when_full():
    saved = {f"uuid:old{i}": L for i, L in enumerate(drives.AUTO_LETTERS)}   # D..Z remembered
    t = table(V_USB, saved=saved)
    assert letters(t)[USB] == "D"                   # the first absent drive's letter is reused
    assert "uuid:old0" not in saved and saved["uuid:1234-USB"] == "D"


def test_change_letter_persists():
    saved = {}
    t = table(V_DATA, V_USB, saved=saved)
    usb = t.by_root(USB)
    free = t.free_letters(usb)
    assert "C" not in free and "D" not in free and "E" in free and "A" in free
    t.set_letter(usb, "u")
    assert letters(t)[USB] == "U" and saved["uuid:1234-USB"] == "U"
    assert t.by_root(USB)["label"] == "KINGSTON (U:)"
    try:
        t.set_letter(t.by_root(DATA), "U")          # taken by the stick
        raise AssertionError("taken letter accepted")
    except ValueError:
        pass
    try:
        t.set_letter(t.by_root("/"), "S")           # the system disk stays C:
        raise AssertionError("C: changed")
    except ValueError:
        pass
    # replug: U again
    set_volumes(V_DATA)
    t.refresh()
    set_volumes(V_DATA, V_USB)
    t.refresh()
    assert letters(t)[USB] == "U"
    # settings file round trip keeps only sane letters
    conf = config.load()
    conf["drives"] = dict(saved, bad="CD", worse=3)
    config.save(conf)
    assert config.load()["drives"] == saved


def test_windows_paths_to_linux():
    t = table(V_DATA, V_USB)
    env = {"XDG_CONFIG_HOME": os.path.join(HOME, ".config"), "USER": "neil",
           "TMPDIR": "/var/tmp", "FOO": "/srv/foo"}
    L = lambda text: drives.to_linux(text, t, HOME, env)  # noqa: E731
    assert L("C:\\") == "/"
    assert L("c:") == "/"
    assert L("C:\\Users\\neil\\Documents") == "/Users/neil/Documents"
    assert L("C:/usr/share") == "/usr/share"
    assert L("c:\\usr\\\\share\\") == "/usr/share"
    assert L("C:usr") == "/usr"
    assert L("\\usr\\share") == "/usr/share"
    assert L('"C:\\usr\\share"') == "/usr/share"          # pasted from "Copy as path"
    assert L("D:") == DATA and L("d:\\") == DATA
    assert L("D:\\Photos\\2026") == os.path.join(DATA, "Photos", "2026")
    assert L("e:/") == USB
    assert L("Q:\\nothing") is None                        # no such drive
    assert L("%USERPROFILE%") == HOME
    assert L("%userprofile%\\Documents") == DOCS
    assert L("%APPDATA%") == os.path.join(HOME, ".config")
    assert L("%LocalAppData%") == os.path.join(HOME, ".local", "share")
    assert L("%TEMP%") == "/var/tmp"
    assert L("%HOMEDRIVE%%HOMEPATH%") == HOME
    assert L("%SystemDrive%\\") == "/"
    assert L("%FOO%\\bar") == "/srv/foo/bar"               # any Linux variable
    assert drives.expand_vars("%WINDIR%", t, HOME, env) == "%WINDIR%"
    # not Windows paths: left to the normal Linux handling
    for text in ("/usr/share", "~/Documents", "Documents", "file:///tmp", "This PC"):
        assert L(text) is None, text


def test_linux_paths_to_windows():
    t = table(V_DATA, V_USB)
    W = lambda p: drives.to_windows(p, t)  # noqa: E731
    assert W("/") == "C:\\"
    assert W("/home/neil/Documents") == "C:\\home\\neil\\Documents"
    assert W(DATA) == "D:\\"
    assert W(os.path.join(DATA, "Photos", "2026")) == "D:\\Photos\\2026"
    assert W(USB + "/a b.txt") == "E:\\a b.txt"
    assert W(DATA + "x") == "C:" + (DATA + "x").replace("/", "\\")     # not inside D:
    assert W("relative") is None
    assert drives.quote("C:\\a b") == '"C:\\a b"'
    # round trip
    for p in ("/", "/usr/share", os.path.join(DATA, "Photos"), USB):
        assert drives.to_linux(W(p), t, HOME) == p


def test_system_provider_reads_mount_table():
    mounts = os.path.join(TMP, "mounts")
    with open(mounts, "w") as f:
        f.write("/dev/vda / ext4 rw 0 0\n"
                "proc /proc proc rw 0 0\n"
                "/dev/vda /home ext4 rw 0 0\n"
                f"/dev/zz9 {DATA.replace(' ', chr(92) + '040')} ext4 rw 0 0\n"
                f"/dev/zz8 {USB} vfat rw 0 0\n"
                "/dev/loop0 /snap/core/1 squashfs ro 0 0\n"
                "/dev/zz7 /boot/efi vfat rw 0 0\n"
                "server:/x /net nfs rw 0 0\n")
    old = drives.REMOVABLE_DIRS
    drives.REMOVABLE_DIRS = (os.path.join(TMP, "media") + "/",)   # stands in for /media/
    try:
        vols = drives.system_volumes(mounts)
    finally:
        drives.REMOVABLE_DIRS = old
    roots = [v["root"] for v in vols]
    assert roots == ["/", DATA, USB], roots
    assert [v["removable"] for v in vols] == [False, False, True]   # /media -> removable
    assert all(v["total"] > 0 for v in vols)
    assert drives.parse_mounts("/dev/sdb1 /media/My\\040Stick vfat rw 0 0")[0][1] == \
        "/media/My Stick"


def test_eject_commands():
    calls = []

    def run(cmd, **kw):
        calls.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, "", "")

    old = drives.run, drives.which
    try:
        drives.run = run
        drives.which = lambda name: "/usr/bin/" + name
        t = table(V_USB)
        ok, msg = drives.eject(t.by_root(USB))
        assert ok and "safely removed" in msg
        assert calls == [["udisksctl", "unmount", "--no-user-interaction", "-b", "/dev/sdc1"],
                         ["udisksctl", "power-off", "--no-user-interaction", "-b", "/dev/sdc1"]]
        # no udisksctl: gio mount -e
        calls.clear()
        drives.which = lambda name: None if name == "udisksctl" else "/usr/bin/" + name
        ok, _ = drives.eject(t.by_root(USB))
        assert ok and calls == [["gio", "mount", "-e", USB]]
        # failure is reported
        calls.clear()
        drives.run = lambda cmd, **kw: (calls.append(cmd),
                                        subprocess.CompletedProcess(cmd, 1, "", "device busy"))[1]
        ok, msg = drives.eject(t.by_root(USB))
        assert not ok and "device busy" in msg
    finally:
        drives.run, drives.which = old


# --------------------------------------------------------------- the window ---

def window(path=DOCS, *vols, fresh=True):
    """A Files window seeing vols; fresh: forget remembered drive letters first."""
    set_volumes(*vols)
    if fresh:
        conf = config.load()
        conf["drives"] = {}
        config.save(conf)
    w = tf.window(path)
    return w


def test_window_this_pc_letters_and_eject():
    ejected = []
    old = drives.eject
    drives.eject = lambda d: (ejected.append(d["root"]), (True, f"{d['label']} can now be "
                                                                "safely removed."))[1]
    try:
        w = window(DOCS, V_DATA, V_USB, *NOISE)
        tab = w.current_tab()
        nav = [w.nav.pc_item.child(i).text(0) for i in range(w.nav.pc_item.childCount())]
        assert nav == ["Local Disk (C:)", "Data (D:)", "KINGSTON (E:)"]
        assert list(w.nav.eject_buttons) == [USB]
        w.save_conf()
        assert json.load(open(config.path()))["drives"] == {"uuid:AAAA-DATA": "D",
                                                            "uuid:1234-USB": "E"}
        w.nav.location_clicked.emit(THISPC)
        tiles = {t.location: t for t in tab.pc.tiles}
        assert hasattr(tiles[USB], "eject_button") and not hasattr(tiles["/"], "eject_button")
        cap = os.path.join(tf.CAPS, "npp", "drive_c")
        assert any(lbl.text() == "Notepad++ (C:)" for lbl in tiles[cap].findChildren(fapp.QLabel))
        tf.pump(120)
        tf.shot(w, "thispc-letters.png")
        # the drive menu
        menu = w.build_location_menu(USB)
        texts = [a.text() for a in menu.actions() if a.text()]
        assert "Change drive letter…" in texts and "Eject" in texts
        menu = w.build_location_menu("/")
        cl = [a for a in menu.actions() if a.text() == "Change drive letter…"][0]
        assert not cl.isEnabled() and "Eject" not in [a.text() for a in menu.actions()]
        # eject from a tab showing the stick: tab moves to This PC, the stick goes away
        tab.navigate(USB)
        assert tab.location == USB and tab.parent_location() == THISPC
        set_volumes(V_DATA)
        tiles_btn = w.nav.eject_buttons[USB]
        tiles_btn.click()
        tf.wait(lambda: ejected == [USB], what="eject called")
        tf.wait(lambda: USB not in [d["root"] for d in w.drive_table.drives], what="stick gone")
        assert tab.location == THISPC
        assert "safely removed" in w.status_label.text()
        assert [t.location for t in tab.pc.tiles].count(USB) == 0
        tf.close(w)
    finally:
        drives.eject = old


def test_window_address_and_breadcrumbs():
    w = window(DOCS, V_DATA, V_USB)
    tab = w.current_tab()
    # Windows paths typed in the address bar
    for text, want in (("C:\\", "/"), ("d:", DATA), ("D:/Photos/2026", os.path.join(DATA, "Photos", "2026")),
                       ("%USERPROFILE%", HOME), ("%userprofile%\\Documents", DOCS),
                       ("%APPDATA%", os.path.join(HOME, ".config")),
                       ('"' + tf.win(DOCS) + '"', DOCS),
                       ("c:" + DOCS, DOCS)):
        os.makedirs(want, exist_ok=True)
        tf.CALLS.clear()
        assert w.go_typed(text), (text, tf.CALLS)
        assert tab.location == want, (text, tab.location)
    w.go_typed("Q:\\nowhere")
    assert tf.CALLS and tf.CALLS[-1][0] == "error"
    # a file typed the Windows way opens its folder with the file selected
    w.go_typed(tf.win(os.path.join(DOCS, "report.txt")))
    assert tab.location == DOCS
    tf.wait(lambda: tab.selected_paths() == [os.path.join(DOCS, "report.txt")], what="file sel")
    # breadcrumbs
    tab.navigate(os.path.join(DATA, "Photos", "2026"))
    assert [s[0] for s in w.segments(tab)] == ["This PC", "Data (D:)", "Photos", "2026"]
    assert w.address._text == "D:\\Photos\\2026"
    assert w.windowTitle() == "2026 - Files"
    tab.navigate("/usr/share")
    assert [s[:2] for s in w.segments(tab)][:3] == [("This PC", THISPC), ("Local Disk (C:)", "/"),
                                                     ("usr", "/usr")]
    assert w.address._text == "C:\\usr\\share"
    tab.navigate(DATA)
    assert w.display_name(DATA) == "Data (D:)" and w.tabbar.tabText(0) == "Data (D:)"
    tab.navigate(DOCS)
    assert [s[0] for s in w.segments(tab)] == ["Home", "Documents"]   # home keeps its names
    # status bar Location for a search hit
    w.search_box.setText("needle")
    w._search_now()
    tf.wait(lambda: tab.search_done and tab.results_model.rowCount() == 2, what="search")
    tab.results.selectionModel().select(
        tab.results_model.index(0, 0), tab.results.selectionModel().SelectionFlag.Select |
        tab.results.selectionModel().SelectionFlag.Rows)
    tf.pump(80)
    assert "Location: C:\\" in w.status_label.text()
    w.cancel_search()
    # screenshot: editing the address with a Windows path, on D:
    for n in ("beach.jpg", "harbour.jpg", "notes.txt"):
        open(os.path.join(DATA, "Photos", "2026", n), "w").close()
    tab.navigate(os.path.join(DATA, "Photos", "2026"))
    tf.wait(lambda: tab.loaded and tab.item_count() == 3, what="photos listed")
    tf.pump(60)
    w.focus_address()
    tf.pump(60)
    assert w.address.edit.text() == "D:\\Photos\\2026"
    tf.shot(w, "address-windows.png")
    w.address.stop_edit()
    # setting off: Linux paths everywhere, Windows paths still accepted
    w.actions_["windows_paths"].trigger()
    assert w.conf["windows_paths"] is False
    assert w.address._text == os.path.join(DATA, "Photos", "2026")
    w.go_typed("%USERPROFILE%\\Documents")
    assert tab.location == DOCS and w.address._text == DOCS
    w.save_conf()
    assert json.load(open(config.path()))["windows_paths"] is False
    w.actions_["windows_paths"].trigger()
    w.save_conf()
    tf.close(w)


def test_window_copy_as_path_and_properties():
    w = window(DOCS, V_DATA)
    tab = w.current_tab()
    tf.select(tab, "report.txt", "notes.md")
    w.actions_["copy_path"].trigger()
    clip = QApplication.clipboard().text()
    assert clip == '"%s"\n"%s"' % (tf.win(os.path.join(DOCS, "report.txt")),
                                    tf.win(os.path.join(DOCS, "notes.md")))
    w.actions_["copy_linux_path"].trigger()
    assert QApplication.clipboard().text() == "\n".join(
        [os.path.join(DOCS, "report.txt"), os.path.join(DOCS, "notes.md")])
    # Shift+right-click shows "Copy as Linux path"; a plain right-click doesn't
    view = tab.details
    pos = view.visualRect(tab.proxy_index(os.path.join(DOCS, "report.txt"))).center()
    plain = [a.text() for a in w.build_context_menu(tab, view, pos, extended=False).actions()]
    shift = [a.text() for a in w.build_context_menu(tab, view, pos, extended=True).actions()]
    assert "Copy as path" in plain and "Copy as Linux path" not in plain
    assert "Copy as Linux path" in shift
    # on a drive
    w.build_location_menu(DATA, extended=True)
    w.copy_as_path(paths=[os.path.join(DATA, "Photos")])
    assert QApplication.clipboard().text() == '"D:\\Photos"'
    # Properties: Location in Windows form
    tf.select(tab, "report.txt")
    dlg = w.properties()
    assert dlg.fields["Location"].text() == tf.win(DOCS)
    dlg.close()
    # setting off: plain Linux path, no extra menu entry
    w.set_windows_paths(False)
    w.actions_["copy_path"].trigger()
    assert QApplication.clipboard().text() == os.path.join(DOCS, "report.txt")
    shift = [a.text() for a in w.build_context_menu(tab, view, pos, extended=True).actions()]
    assert "Copy as Linux path" not in shift
    dlg = w.properties()
    assert dlg.fields["Location"].text() == DOCS
    dlg.close()
    w.set_windows_paths(True)
    tf.close(w)


def test_window_change_letter():
    asked = []
    old = fapp.ask_drive_letter
    fapp.ask_drive_letter = lambda parent, drive, free: (asked.append((drive["root"], free)), "M")[1]
    try:
        w = window(DOCS, V_DATA, V_USB)
        tab = w.current_tab()
        assert w.drive_table.by_root(USB)["letter"] == "E"
        tab.navigate(USB)
        assert w.address._text == "E:\\"
        w.change_drive_letter(USB)
        assert asked and asked[0][0] == USB and "E" in asked[0][1] and "D" not in asked[0][1]
        assert w.drive_table.by_root(USB)["letter"] == "M"
        assert w.address._text == "M:\\" and w.segments(tab)[1][0] == "KINGSTON (M:)"
        nav = [w.nav.pc_item.child(i).text(0) for i in range(w.nav.pc_item.childCount())]
        assert nav == ["Local Disk (C:)", "Data (D:)", "KINGSTON (M:)"]
        assert json.load(open(config.path()))["drives"]["uuid:1234-USB"] == "M"
        assert w.go_typed("m:\\") and tab.location == USB
        assert w.change_drive_letter("/") is None and len(asked) == 1     # C: can't change
        tf.close(w)
        # a new window (and a replugged stick) keeps M:
        w = window(DOCS, V_DATA, fresh=False)
        set_volumes(V_DATA, V_USB)
        w._poll_drives()
        assert w.drive_table.by_root(USB)["letter"] == "M"
        # the real dialog, for the screenshot
        drive = w.drive_table.by_root(USB)
        dlg = DriveLetterDialog(drive, w.drive_table.free_letters(drive), w)
        assert dlg.letter() == "M"
        dlg.combo.setCurrentIndex(dlg.combo.findData("K"))
        assert dlg.letter() == "K"
        w.nav.location_clicked.emit(THISPC)
        dlg.show()
        tf.pump(150)
        tf.shot(w, "change-letter.png", dlg)
        dlg.close()
        tf.close(w)
    finally:
        fapp.ask_drive_letter = old
        set_volumes()


def teardown_module(_mod=None):
    set_volumes()


if __name__ == "__main__":
    failed = 0
    for name, fn in list(globals().items()):
        if name.startswith("test_") and callable(fn) and fn.__module__ == __name__:
            try:
                fn()
                print(f"ok   {name}")
            except Exception:  # noqa: BLE001
                failed += 1
                import traceback
                traceback.print_exc()
                print(f"FAIL {name}")
    teardown_module()
    sys.exit(1 if failed else 0)
