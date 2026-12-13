"""Offscreen GUI tests for Portals Apps and Portals Settings.

Run:  QT_QPA_PLATFORM=offscreen python3 tests/test_gui.py
 (or: python3 -m pytest tests/test_gui.py)
Screenshots are written to tests/screens/.
"""
import os
import sys
import tempfile
import time

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib"))
SCREENS = os.path.join(HERE, "screens")
os.makedirs(SCREENS, exist_ok=True)

from PySide6.QtCore import QCoreApplication, QSize  # noqa: E402
from PySide6.QtWidgets import QApplication, QLabel, QMessageBox  # noqa: E402

from portals import apps, core, settings  # noqa: E402

app = QApplication.instance() or QApplication(["test"])
SIZE = QSize(1000, 680)
CALLS = []

FAKE_CAPS = [
    {"name": "npp", "path": "/fake/capsules/npp", "bundle": "2027.1",
     "created": "2026-12-07T20:00:00+00:00", "installer": "npp.8.7.Installer.x64.exe",
     "apps": [{"title": "Notepad++", "target": "C:\\Program Files\\Notepad++\\notepad++.exe",
               "entry": "/fake/apps/portals-npp-notepad.desktop",
               "icon": "/nonexistent/portals-npp-notepad.png"}],
     "size_bytes": None},
    {"name": "office", "path": "/fake/capsules/office", "bundle": "2027.1",
     "created": "2026-11-02T09:30:00+00:00", "installer": "LibreOfficeLegacy.msi",
     "apps": [{"title": "Writer 2003", "target": "C:\\Office\\writer.exe",
               "entry": "/fake/apps/portals-office-writer.desktop", "icon": ""},
              {"title": "Calc 2003", "target": "C:\\Office\\calc.exe",
               "entry": "/fake/apps/portals-office-calc.desktop", "icon": ""}],
     "size_bytes": None},
    {"name": "7zip", "path": "/fake/capsules/7zip", "bundle": "2026.4",
     "created": "2026-12-01T12:00:00+00:00", "installer": "7z2408-x64.exe",
     "apps": [{"title": "7-Zip File Manager", "target": "C:\\Program Files\\7-Zip\\7zFM.exe",
               "entry": "/fake/apps/portals-7zip-7zfm.desktop", "icon": ""}],
     "size_bytes": None},
]
SIZES = {"/fake/capsules/npp": 812_000_000, "/fake/capsules/office": 2_400_000_000,
         "/fake/capsules/7zip": 640_000_000}


def make_fakes(caps):
    state = {"caps": [dict(c, apps=list(c["apps"])) for c in caps]}

    def uninstall(name):
        CALLS.append(("uninstall", name))
        state["caps"] = [c for c in state["caps"] if c["name"] != name]
        return True, f"removed {name}"

    return {
        "capsules_root": lambda: "/nonexistent/capsules",
        "list_capsules": lambda: [dict(c) for c in state["caps"]],
        "capsule_size": lambda p: SIZES.get(p, 0),
        "launch_app": lambda e: CALLS.append(("launch", e)),
        "install_file": lambda p: CALLS.append(("install", p)),
        "uninstall": uninstall,
        "repair": lambda n: (True, "repaired"),
        "open_folder": lambda p: CALLS.append(("open_folder", p)),
        "read_theme": lambda: {"MODE": "auto", "LIGHT_FROM": "07:30", "DARK_FROM": "19:15"},
        "write_theme": lambda mode, light_from=None, dark_from=None:
            CALLS.append(("write_theme", mode, light_from, dark_from)),
        "update_state": lambda: {"checked": "2026-12-08T08:12:00+00:00", "portals": "v0.2.0",
                                 "runtime": "2027.1",
                                 "available": {"portals": None, "runtime": None}},
        "check_updates": lambda: {"checked": "2026-12-08T10:00:00+00:00", "portals": "v0.2.0",
                                  "runtime": "2027.1",
                                  "available": {"portals": "v0.2.1", "runtime": "2027.2"}},
        "install_updates": lambda: CALLS.append(("install_updates",)),
        "default_app": lambda mime: {"x-scheme-handler/https": "firefox-esr.desktop",
                                     "text/plain": "org.kde.kate.desktop",
                                     "image/png": "org.kde.gwenview.desktop"}.get(mime, ""),
        "set_default_app": lambda mime, did: CALLS.append(("set_default", mime, did)),
    }


def patch_core(caps):
    for k, v in make_fakes(caps).items():
        setattr(core, k, v)


def wait_until(cond, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        QCoreApplication.processEvents()
        if cond():
            return True
        time.sleep(0.01)
    QCoreApplication.processEvents()
    return cond()


def shot(widget, name):
    widget.resize(SIZE)
    widget.show()
    for _ in range(5):
        QCoreApplication.processEvents()
    path = os.path.join(SCREENS, name)
    assert widget.grab().save(path), path
    return path


# ---------------------------------------------------------------- tests ---

def test_apps_list_sort_search_and_screens():
    patch_core(FAKE_CAPS)
    w = apps.AppsWindow()
    assert w.windowTitle() == "Portals Apps"
    assert wait_until(lambda: all(c["size_bytes"] for c in w.capsules)), "sizes not computed"
    assert "GB" in w.rows["office"].detail.text()
    assert "Installed 7 Dec 2026" in w.rows["npp"].detail.text() or \
        "Installed 8 Dec 2026" in w.rows["npp"].detail.text()  # local time zone
    # Sort
    assert w.visible_names() == ["7zip", "npp", "office"]           # by name
    w.sort.setCurrentIndex(1)
    assert w.visible_names() == ["npp", "7zip", "office"]           # newest first
    w.sort.setCurrentIndex(2)
    assert w.visible_names() == ["office", "npp", "7zip"]           # biggest first
    w.sort.setCurrentIndex(0)
    shot(w, "apps.png")
    # Search: title, second app title, capsule name
    w.search.setText("notepad")
    assert w.visible_names() == ["npp"]
    w.search.setText("calc")
    assert w.visible_names() == ["office"]
    w.search.setText("7zip")
    assert w.visible_names() == ["7zip"]
    w.search.setText("nothing-matches")
    assert w.visible_names() == [] and w.no_match.isVisible()
    shot(w, "apps-nomatch.png")
    w.search.setText("")
    # Menu: two-app capsule has an Open submenu
    assert len(w.rows["office"].open_actions) == 2
    w.rows["office"].open_actions[1].trigger()
    assert CALLS[-1] == ("launch", "/fake/apps/portals-office-calc.desktop")
    w.open_location(w.capsules[0])
    assert CALLS[-1][0] == "open_folder"
    w.install("/tmp/setup.exe")
    assert CALLS[-1] == ("install", "/tmp/setup.exe")
    w.close()


def test_uninstall_flow():
    patch_core(FAKE_CAPS)
    w = apps.AppsWindow()
    asked = []
    orig_q, orig_i, orig_w = QMessageBox.question, QMessageBox.information, QMessageBox.warning
    QMessageBox.question = staticmethod(
        lambda parent, title, text, *a, **k: asked.append(text) or QMessageBox.StandardButton.Yes)
    QMessageBox.information = staticmethod(lambda *a, **k: asked.append("info"))
    QMessageBox.warning = staticmethod(lambda *a, **k: asked.append("warn"))
    try:
        cap = next(c for c in w.capsules if c["name"] == "npp")
        assert w.uninstall(cap)
        assert asked[0] == "Uninstall Notepad++? This removes the program and its settings."
        assert wait_until(lambda: "npp" not in w.rows)
        assert ("uninstall", "npp") in CALLS
        assert "info" in asked
        assert sorted(w.rows) == ["7zip", "office"]
        # Cancel does nothing
        QMessageBox.question = staticmethod(lambda *a, **k: QMessageBox.StandardButton.Cancel)
        n = len(CALLS)
        assert not w.uninstall(w.capsules[0])
        assert len(CALLS) == n
    finally:
        QMessageBox.question, QMessageBox.information, QMessageBox.warning = \
            orig_q, orig_i, orig_w
    w.close()


INFOS = {
    "/fake/capsules/npp": {
        "display_name": "Notepad++ (64-bit x64)", "publisher": "Notepad++ Team",
        "version": "8.7", "size_bytes": 4_771_840, "install_date": "2026-12-07",
        "uninstall_string": '"C:\\Program Files\\Notepad++\\uninstall.exe"', "modify_path": "",
        "registry_path": "HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows\\CurrentVersion\\"
                         "Uninstall\\Notepad++"},
    "/fake/capsules/office": {
        "display_name": "Legacy Office 2003", "publisher": "Legacy Office Corp",
        "version": "11.0.5614", "size_bytes": 412_000_000, "install_date": "2026-11-02",
        "uninstall_string": "MsiExec.exe /X{90110409-6000-11D3-8CFE-0150048383C9}",
        "modify_path": "MsiExec.exe /I{90110409-6000-11D3-8CFE-0150048383C9}",
        "registry_path": "HKEY_LOCAL_MACHINE\\Software\\Wow6432Node\\Microsoft\\Windows\\"
                         "CurrentVersion\\Uninstall\\{90110409-6000-11D3-8CFE-0150048383C9}"},
}


def test_programs_and_features():
    patch_core(FAKE_CAPS)
    saved = {k: getattr(apps, k) for k in ("read_program_info", "run_in_capsule",
                                           "wait_until_closed", "open_regedit",
                                           "programs_remaining")}
    remaining = {"npp": ["Notepad++"], "office": []}
    apps.read_program_info = lambda cap: dict(INFOS.get(cap["path"], {}))
    apps.run_in_capsule = lambda name, argv: CALLS.append(("run", name, argv)) or (True, "")
    apps.wait_until_closed = lambda path, timeout=0: True
    apps.open_regedit = lambda name, key=None: CALLS.append(("regedit", name, key))
    apps.programs_remaining = lambda cap: remaining[cap["name"]]
    orig_q, orig_i, orig_w = QMessageBox.question, QMessageBox.information, QMessageBox.warning
    asked = []
    QMessageBox.question = staticmethod(
        lambda parent, title, text, *a, **k: asked.append(text) or QMessageBox.StandardButton.Yes)
    QMessageBox.information = staticmethod(lambda *a, **k: None)
    QMessageBox.warning = staticmethod(lambda *a, **k: asked.append(("warn",) + a[1:]))
    try:
        w = apps.AppsWindow()
        assert wait_until(lambda: len(w.infos) == 3 and all(c["size_bytes"] for c in w.capsules))
        # Cards: publisher and version from the registry, its size estimate and date.
        npp = w.rows["npp"]
        assert npp.meta.text() == "Notepad++ Team · Version 8.7" and npp.meta.isVisibleTo(npp)
        assert "4.6 MB" in npp.detail.text() and "774 MB on disk" in npp.detail.text()
        assert "Installed 7 Dec 2026" in npp.detail.text()
        assert not w.rows["7zip"].meta.isVisibleTo(w.rows["7zip"])
        assert "610 MB" in w.rows["7zip"].detail.text()
        # Menu items follow what the registry offers.
        assert not npp.modify_action.isEnabled() and npp.uninstaller_action.isEnabled()
        office = w.rows["office"]
        assert office.modify_action.isEnabled() and office.uninstaller_action.isEnabled()
        assert not w.rows["7zip"].uninstaller_action.isEnabled()
        assert [a.text() for a in office.menu.actions() if a.text()][-5:] == [
            "Modify", "Run the program's own uninstaller", "Open in Registry Editor",
            "Repair", "Uninstall"]
        shot(w, "apps-programs.png")
        # Search also finds the publisher.
        w.search.setText("office corp")
        assert w.visible_names() == ["office"]
        w.search.setText("")

        # Details view (Programs and Features)
        w.set_view("details")
        assert w.details.isVisibleTo(w) and not w.scroll.isVisibleTo(w)
        assert [w.details.headerItem().text(i) for i in range(5)] == \
            ["Name", "Publisher", "Installed On", "Size", "Version"]
        assert w.details_names() == ["7zip", "npp", "office"]
        row = w.details.topLevelItem(2)
        assert [row.text(i) for i in range(5)] == \
            ["Writer 2003", "Legacy Office Corp", "2 Nov 2026", "393 MB", "11.0.5614"]
        w.sort_details(3, descending=True)                      # size
        assert w.details_names() == ["7zip", "office", "npp"]
        w.sort_details(2)                                       # installed on
        assert w.details_names() == ["office", "7zip", "npp"]
        w.sort_details(1)                                       # publisher
        assert w.details_names()[1:] == ["office", "npp"]
        w.search.setText("notepad")
        assert w.details_names() == ["npp"]
        w.search.setText("")
        w.sort_details(0)
        w.details.setCurrentItem(w.details.topLevelItem(1))
        shot(w, "apps-details.png")

        # Actions
        office_cap = next(c for c in w.capsules if c["name"] == "office")
        npp_cap = next(c for c in w.capsules if c["name"] == "npp")
        w.open_in_regedit(npp_cap)
        assert CALLS[-1] == ("regedit", "npp", INFOS["/fake/capsules/npp"]["registry_path"])
        assert w.modify(office_cap)
        assert wait_until(lambda: CALLS[-1] == (
            "run", "office", ["MsiExec.exe", "/I{90110409-6000-11D3-8CFE-0150048383C9}"]))
        assert not w.modify(npp_cap)                             # no ModifyPath
        # The program's own uninstaller; something is left, so nothing else is asked.
        assert w.run_uninstaller(npp_cap)
        assert wait_until(lambda: CALLS[-1] == (
            "run", "npp", ["C:\\Program Files\\Notepad++\\uninstall.exe"]))
        assert wait_until(lambda: not w.rows["npp"].status.isVisibleTo(w.rows["npp"]))
        assert not asked and "npp" in w.rows
        # Nothing left after the uninstaller: offer to remove the capsule too.
        assert w.run_uninstaller(office_cap)
        assert wait_until(lambda: "office" not in w.rows, 8)
        assert asked and asked[0].startswith("Writer 2003 has been uninstalled.")
        assert ("uninstall", "office") in CALLS
        w.set_view("tiles")
        assert w.scroll.isVisibleTo(w) and not w.details.isVisibleTo(w)
        w.close()
    finally:
        QMessageBox.question, QMessageBox.information, QMessageBox.warning = \
            orig_q, orig_i, orig_w
        for k, v in saved.items():
            setattr(apps, k, v)


def test_programs_remaining():
    tmp = tempfile.mkdtemp()
    exe = os.path.join(tmp, "drive_c", "Program Files", "App", "app.exe")
    os.makedirs(os.path.dirname(exe))
    open(exe, "wb").close()
    entry = os.path.join(tmp, "portals-x-app.desktop")
    open(entry, "w").close()
    cap = {"path": tmp, "apps": [
        {"title": "App", "target": "C:\\PROGRAM FILES\\App\\APP.EXE", "entry": entry},
        {"title": "Gone", "target": "C:\\Program Files\\App\\gone.exe", "entry": entry},
        {"title": "No entry", "target": "", "entry": os.path.join(tmp, "missing.desktop")}]}
    assert apps.programs_remaining(cap) == ["App"]
    os.remove(exe)
    assert apps.programs_remaining(cap) == []


def test_apps_empty():
    patch_core([])
    w = apps.AppsWindow()
    assert w.empty.isVisibleTo(w) and not w.scroll.isVisibleTo(w)
    assert "No Windows programs yet" in w.empty.text()
    shot(w, "apps-empty.png")
    w.close()


def test_settings_pages():
    patch_core(FAKE_CAPS)
    tmp = tempfile.mkdtemp()
    appdir = os.path.join(tmp, "applications")
    os.makedirs(appdir)
    entries = {
        "firefox-esr.desktop": ("Firefox ESR", "x-scheme-handler/https;text/html;"),
        "chromium.desktop": ("Chromium", "x-scheme-handler/https;"),
        "org.kde.kate.desktop": ("Kate", "text/plain;"),
        "org.kde.gwenview.desktop": ("Gwenview", "image/png;image/jpeg;"),
        "portals-install.desktop": ("Install Windows program",
                                    "application/x-ms-dos-executable;application/x-msi;"),
        "hidden.desktop": ("Hidden thing", "text/plain;"),
    }
    for fn, (name, mimes) in entries.items():
        with open(os.path.join(appdir, fn), "w") as f:
            f.write(f"[Desktop Entry]\nType=Application\nName={name}\nExec=x\nMimeType={mimes}\n"
                    + ("NoDisplay=true\n" if fn == "hidden.desktop" else ""))
    settings.application_dirs = lambda: [appdir]

    w = settings.SettingsWindow()
    assert w.windowTitle() == "Portals Settings"
    assert [w.nav.item(i).text() for i in range(w.nav.count())] == \
        ["System", "Bluetooth & devices", "Network & internet", "Personalization", "Apps",
         "Accounts", "Time & language", "Portals Update"]
    # More pages (Display, Sound, ...) are tested in tests/settings/.

    # Appearance
    p = w.show_page("appearance")
    assert p.mode() == "auto" and p.times.isVisibleTo(p)
    assert p.light_from.time().toString("HH:mm") == "07:30"
    shot(w, "settings-appearance.png")
    from PySide6.QtCore import QTime
    p.light_from.setTime(QTime(6, 45))
    p.dark_from.setTime(QTime(20, 5))
    assert p.save()
    assert CALLS[-1] == ("write_theme", "auto", "06:45", "20:05")
    p.radios["dark"].setChecked(True)
    assert not p.times.isVisibleTo(p)
    p.save()
    assert CALLS[-1] == ("write_theme", "dark", None, None)

    # Windows apps
    p = w.show_page("apps")
    assert "3 Windows programs installed" in p.count.text()
    shot(w, "settings-apps.png")

    # Updates
    from portals.updates import client
    for name in ("restart_install", "download", "pause", "resume", "set_base"):
        setattr(client, name, lambda *a, _n=name: CALLS.append((_n,) + a))
    p = w.show_page("updates")
    assert p.headline.text() == "You're up to date", p.headline.text()
    assert not p.restart_btn.isVisibleTo(p) and not p.download_btn.isVisibleTo(p)
    assert p.vals["portals"].text() == "v0.2.0"
    p.check()
    assert wait_until(lambda: p.download_btn.isVisibleTo(p))
    assert p.headline.text() == "Updates are available"
    items = " ".join(lbl.text() for i in range(p.items.count())
                     for lbl in p.items.itemAt(i).widget().findChildren(QLabel))
    assert "v0.2.1" in items and "2027.2" in items, items
    # Downloaded in the background: ready to install at restart.
    ready = {"checked": "2026-12-08T10:00:00+00:00", "portals": "v0.2.0", "runtime": "2027.1",
             "phase": "ready", "available": {"portals": "portals-10", "runtime": None},
             "base": {"use_base": True, "snapshot": "20261201T000000Z",
                      "available": "20261208T000000Z"},
             "settings": {"use_base": True, "paused_until": ""},
             "pending": {"id": "abc", "items": [
                 {"kind": "portals", "tag": "portals-10", "title": "Portals portals-10"},
                 {"kind": "base", "to": "20261208T000000Z",
                  "title": "Tested Debian base of 2026-12-08"},
                 {"kind": "apt", "title": "23 Debian package updates",
                  "packages": [{"name": n} for n in ("libc6", "mesa", "openssl", "plasma",
                                                     "kwin", "sddm")]}]},
             "history": [
                 {"at": "2026-12-01T09:00:00+00:00", "status": "rolled_back",
                  "items": ["Linux kernel kernel-3"],
                  "message": "The computer did not start properly after the update. "
                             "Portals went back to how it was before."},
                 {"at": "2026-11-20T09:00:00+00:00", "status": "installed",
                  "items": ["Portals portals-9", "12 Debian package updates"]}]}
    core.update_state = lambda: ready   # what the page re-reads after the download
    p.download()
    assert wait_until(lambda: p.headline.text() == "Updates are ready to install")
    assert ("download",) in CALLS
    assert p.restart_btn.isVisibleTo(p) and not p.download_btn.isVisibleTo(p)
    assert p.base_box.isChecked()
    assert "2026-12-01" in p.vals["base"].text()
    assert p.history.count() == 2
    shot(w, "settings-updates.png")
    p.restart()
    assert CALLS[-1] == ("restart_install",)
    p.toggle_pause()
    assert wait_until(lambda: CALLS[-1] == ("pause", 7))
    p.toggle_base(False)
    assert wait_until(lambda: CALLS[-1] == ("set_base", False))
    paused = dict(ready, phase="idle", pending=None, available={},
                  base={"use_base": False, "snapshot": "20261201T000000Z"},
                  settings={"use_base": False, "paused_until": "2099-01-01T00:00:00+00:00"})
    p.show_state(paused)
    assert p.headline.text() == "Updates are paused" and p.pause_btn.text() == "Resume updates"
    assert not p.base_box.isChecked() and p.vals["base"].text() == "Live Debian mirrors"
    p.toggle_pause()
    assert wait_until(lambda: CALLS[-1] == ("resume",))
    core.check_updates = lambda: {"error": "network unreachable"}
    p.check()
    assert wait_until(lambda: "network unreachable" in p.result.text())
    assert p.headline.text() == "Couldn't check for updates"
    assert p.check_btn.isEnabled()
    # Already downloaded updates can still be installed after a failed check.
    assert p.restart_btn.isVisibleTo(p) == (p.state.get("phase") == "ready")

    # Default apps
    p = w.show_page("defaults")
    assert wait_until(lambda: p.loaded)
    web = p.combos["x-scheme-handler/https"]
    assert web.currentText() == "Firefox ESR"
    assert [web.itemText(i) for i in range(web.count())] == ["Chromium", "Firefox ESR"]
    txt = p.combos["text/plain"]
    assert [txt.itemText(i) for i in range(txt.count())] == ["Kate"]  # hidden skipped
    inst = p.combos["application/x-ms-dos-executable"]
    assert inst.itemText(0) == "No default set"
    web.activated.emit(0)
    assert CALLS[-1] == ("set_default", "x-scheme-handler/https", "chromium.desktop")
    shot(w, "settings-defaults.png")

    # About
    p = w.show_page("about")
    assert p.values["Version"].startswith("Portals 0.2 (in early development")
    shot(w, "settings-about.png")
    w.close()


def main():
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    failed = 0
    for t in tests:
        try:
            t()
            print(f"PASS {t.__name__}")
        except Exception:  # noqa: BLE001
            failed += 1
            import traceback
            traceback.print_exc()
            print(f"FAIL {t.__name__}")
    print(f"{len(tests) - failed}/{len(tests)} passed; screenshots in {SCREENS}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
