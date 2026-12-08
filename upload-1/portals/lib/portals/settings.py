"""Portals Settings: Appearance, Windows apps, Updates, Default apps, About.

Modelled on Windows 11 Settings (left navigation, one page per topic).
All behaviour goes through portals.core.
"""
import configparser
import os
import platform
import sys

from PySide6.QtCore import QProcess, QSize, Qt, QTime
from PySide6.QtWidgets import (QButtonGroup, QComboBox, QFormLayout, QFrame, QGridLayout,
                               QHBoxLayout, QLabel, QListWidget, QListWidgetItem,
                               QMainWindow, QMessageBox, QPushButton, QRadioButton,
                               QScrollArea, QSizePolicy, QStackedWidget, QTimeEdit,
                               QVBoxLayout, QWidget)

from . import core, ui

VERSION = "0.2"
RUNTIMES_DIR = "/opt/portals/runtimes"
OS_RELEASE = "/etc/os-release"

DEFAULT_KINDS = [
    ("Web browser", "x-scheme-handler/https", "web-browser"),
    ("Text files", "text/plain", "text-plain"),
    ("Images", "image/png", "image-x-generic"),
    ("Windows installers", "application/x-ms-dos-executable", "application-x-ms-dos-executable"),
]


# ---------------------------------------------------------------- helpers ---

def application_dirs():
    data_home = os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    dirs = [data_home] + (os.environ.get("XDG_DATA_DIRS") or
                          "/usr/local/share:/usr/share").split(":")
    out = []
    for d in dirs + ["/usr/share"]:
        p = os.path.join(d, "applications")
        if d and p not in out:
            out.append(p)
    return out


def scan_desktop_apps(dirs=None):
    """{desktop_id: {"name", "icon", "mimes"}} for visible .desktop files.

    Earlier directories win (user entries override system ones), as in XDG."""
    apps = {}
    for base in dirs if dirs is not None else application_dirs():
        if not os.path.isdir(base):
            continue
        for dirpath, _dirs, files in os.walk(base):
            for fn in files:
                if not fn.endswith(".desktop"):
                    continue
                path = os.path.join(dirpath, fn)
                did = os.path.relpath(path, base).replace(os.sep, "-")
                if did in apps:
                    continue
                cp = configparser.RawConfigParser(strict=False, interpolation=None)
                cp.optionxform = str
                try:
                    cp.read(path, encoding="utf-8")
                    sec = cp["Desktop Entry"]
                except (KeyError, configparser.Error, UnicodeDecodeError, OSError):
                    continue
                hidden = (sec.get("NoDisplay", "false").lower() == "true"
                          or sec.get("Hidden", "false").lower() == "true")
                mimes = [m for m in sec.get("MimeType", "").split(";") if m]
                apps[did] = {"name": sec.get("Name", did[:-8]), "icon": sec.get("Icon", ""),
                             "mimes": mimes, "hidden": hidden}
    return apps


def apps_for_mime(apps, mime):
    return sorted(((did, a) for did, a in apps.items()
                   if mime in a["mimes"] and not a["hidden"]),
                  key=lambda x: x[1]["name"].casefold())


def os_pretty_name(path=OS_RELEASE):
    try:
        with open(path) as f:
            for line in f:
                if line.startswith("PRETTY_NAME="):
                    return line.split("=", 1)[1].strip().strip('"').strip("'")
    except OSError:
        pass
    return "Unknown"


def runtime_bundles(path=RUNTIMES_DIR):
    try:
        return sorted(n for n in os.listdir(path) if not n.startswith("."))
    except OSError:
        return []


def page_scroll(widget):
    sa = QScrollArea()
    sa.setWidgetResizable(True)
    sa.setFrameShape(QFrame.Shape.NoFrame)
    sa.setWidget(widget)
    return sa


class Page(QWidget):
    """Heading + vertical stack of cards, with comfortable margins."""

    def __init__(self, title, subtitle=""):
        super().__init__()
        self.lay = QVBoxLayout(self)
        self.lay.setContentsMargins(32, 24, 32, 24)
        self.lay.setSpacing(12)
        self.lay.addWidget(ui.heading(title))
        if subtitle:
            sub = ui.muted_label(subtitle)
            self.lay.addWidget(sub)
        self.lay.addSpacing(6)

    def card(self):
        c = ui.Card()
        v = QVBoxLayout(c)
        v.setContentsMargins(18, 14, 18, 14)
        v.setSpacing(10)
        self.lay.addWidget(c)
        return c, v

    def finish(self):
        self.lay.addStretch(1)


# ------------------------------------------------------------ Appearance ---

class AppearancePage(Page):
    MODES = [("light", "Light", "Always use light colors."),
             ("dark", "Dark", "Always use dark colors."),
             ("auto", "Automatic (time of day)", "Light during the day, dark in the evening.")]

    def __init__(self):
        super().__init__("Appearance", "Choose how Portals and your programs look.")
        card, v = self.card()
        v.addWidget(ui.heading("Color mode", 1.1))
        self.group = QButtonGroup(self)
        self.radios = {}
        for key, label, desc in self.MODES:
            rb = QRadioButton(label)
            self.group.addButton(rb)
            self.radios[key] = rb
            row = QVBoxLayout()
            row.setSpacing(0)
            row.addWidget(rb)
            d = ui.muted_label(desc)
            d.setContentsMargins(26, 0, 0, 4)
            row.addWidget(d)
            v.addLayout(row)
            rb.toggled.connect(self._mode_changed)

        self.times = QWidget()
        form = QFormLayout(self.times)
        form.setContentsMargins(26, 4, 0, 0)
        form.setHorizontalSpacing(14)
        self.light_from = QTimeEdit()
        self.dark_from = QTimeEdit()
        for te in (self.light_from, self.dark_from):
            te.setDisplayFormat("HH:mm")
            te.setMinimumWidth(110)
        form.addRow("Light from", self.light_from)
        form.addRow("Dark from", self.dark_from)
        form.setFieldGrowthPolicy(QFormLayout.FieldGrowthPolicy.FieldsStayAtSizeHint)
        v.addWidget(self.times)

        btns = QHBoxLayout()
        self.status = ui.muted_label()
        btns.addWidget(self.status, 1)
        self.save_btn = ui.primary_button("Save")
        self.save_btn.clicked.connect(self.save)
        btns.addWidget(self.save_btn)
        self.lay.addLayout(btns)
        self.finish()
        self.load()

    @staticmethod
    def _time(text, fallback):
        t = QTime.fromString(text or "", "HH:mm")
        if not t.isValid():
            t = QTime.fromString(text or "", "H:mm")
        return t if t.isValid() else QTime.fromString(fallback, "HH:mm")

    def load(self):
        try:
            conf = core.read_theme()
        except Exception:  # noqa: BLE001
            conf = dict(core.THEME_DEFAULTS)
        mode = conf.get("MODE", "auto")
        self.radios.get(mode, self.radios["auto"]).setChecked(True)
        self.light_from.setTime(self._time(conf.get("LIGHT_FROM"), "07:00"))
        self.dark_from.setTime(self._time(conf.get("DARK_FROM"), "19:00"))
        self._mode_changed()

    def mode(self):
        for key, rb in self.radios.items():
            if rb.isChecked():
                return key
        return "auto"

    def _mode_changed(self, *_):
        self.times.setVisible(self.mode() == "auto")
        self.status.setText("")

    def save(self):
        mode = self.mode()
        try:
            if mode == "auto":
                core.write_theme(mode, self.light_from.time().toString("HH:mm"),
                                 self.dark_from.time().toString("HH:mm"))
            else:
                core.write_theme(mode, None, None)
        except Exception as e:  # noqa: BLE001
            QMessageBox.warning(self, "Could not save", str(e))
            return False
        self.status.setText("Saved. The new look is applied now.")
        return True


# ---------------------------------------------------------- Windows apps ---

class WindowsAppsPage(Page):
    def __init__(self):
        super().__init__("Windows apps")
        card, v = self.card()
        v.addWidget(ui.muted_label(
            "Each Windows program runs in its own capsule, separate from the rest of "
            "the system. To install one, double-click its .exe or .msi installer. "
            "Use Portals Apps to open, repair or uninstall programs."))
        row = QHBoxLayout()
        self.count = QLabel()
        row.addWidget(self.count, 1)
        self.open_btn = ui.primary_button("Open Portals Apps")
        self.open_btn.setIcon(ui.themed_icon("portals-apps", "applications-other"))
        self.open_btn.clicked.connect(self.open_apps)
        row.addWidget(self.open_btn)
        v.addLayout(row)
        self.finish()
        self.load()

    def load(self):
        try:
            n = len(core.list_capsules())
        except Exception:  # noqa: BLE001
            self.count.setText("Could not read installed programs.")
            return
        self.count.setText("No Windows programs installed yet." if n == 0 else
                           f"{n} Windows program{'s' if n != 1 else ''} installed.")

    def open_apps(self):
        ok = QProcess.startDetached("portals", ["apps"])
        if isinstance(ok, tuple):
            ok = ok[0]
        if not ok:
            QMessageBox.warning(self, "Could not open Portals Apps",
                                "The portals command was not found.")


# --------------------------------------------------------------- Updates ---

class UpdatesPage(Page):
    def __init__(self):
        super().__init__("Updates", "Portals and the Windows runtime are updated together.")
        card, v = self.card()
        grid = QGridLayout()
        grid.setHorizontalSpacing(20)
        grid.setVerticalSpacing(6)
        self.vals = {}
        for i, (key, label) in enumerate([("checked", "Last checked"),
                                          ("portals", "Portals version"),
                                          ("runtime", "Windows runtime")]):
            grid.addWidget(ui.muted_label(label), i, 0)
            val = QLabel()
            val.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
            grid.addWidget(val, i, 1)
            self.vals[key] = val
        grid.setColumnStretch(1, 1)
        v.addLayout(grid)

        card2, v2 = self.card()
        self.result = QLabel()
        self.result.setWordWrap(True)
        self.result.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
        v2.addWidget(self.result)
        btns = QHBoxLayout()
        btns.addStretch(1)
        self.check_btn = QPushButton("Check for updates")
        self.check_btn.setIcon(ui.themed_icon("view-refresh", "system-software-update"))
        self.check_btn.clicked.connect(self.check)
        btns.addWidget(self.check_btn)
        self.install_btn = ui.primary_button("Install updates")
        self.install_btn.clicked.connect(self.install)
        btns.addWidget(self.install_btn)
        v2.addLayout(btns)
        self.finish()

        try:
            state = core.update_state()
        except Exception:  # noqa: BLE001
            state = {}
        self.show_state(state, fresh=False)

    @staticmethod
    def available(state):
        av = (state or {}).get("available") or {}
        return {k: v for k, v in av.items() if v}

    def show_state(self, state, fresh=True):
        state = state or {}
        self.state = state
        if state.get("error"):
            self.result.setText(f"Could not check for updates: {state['error']}")
            self.install_btn.setEnabled(False)
            return
        if state.get("checked"):
            self.vals["checked"].setText(ui.human_datetime(state["checked"]))
        elif not self.vals["checked"].text():
            self.vals["checked"].setText("Never")
        for k in ("portals", "runtime"):
            if state.get(k) or not self.vals[k].text():
                self.vals[k].setText(state.get(k) or "Unknown")
        av = self.available(state)
        if av:
            names = {"portals": "Portals", "runtime": "Windows runtime"}
            lines = [f"• {names.get(k, k)} {v}" for k, v in av.items()]
            self.result.setText("Updates are available:\n" + "\n".join(lines))
        elif state.get("checked"):
            self.result.setText("You're up to date." if fresh else
                                "You were up to date at the last check.")
        else:
            self.result.setText("Updates have not been checked yet.")
        self.install_btn.setEnabled(bool(av))

    def check(self):
        self.check_btn.setEnabled(False)
        self.install_btn.setEnabled(False)
        self.result.setText("Checking for updates…")

        def done(state):
            self.check_btn.setEnabled(True)
            self.show_state(state if isinstance(state, dict) else {"error": str(state)})

        def failed(msg):
            self.check_btn.setEnabled(True)
            self.show_state({"error": msg})

        ui.run_async(core.check_updates, on_done=done, on_error=failed)

    def install(self):
        try:
            core.install_updates()
        except Exception as e:  # noqa: BLE001
            QMessageBox.warning(self, "Could not install updates", str(e))
            return
        self.install_btn.setEnabled(False)
        self.result.setText("Installing updates… You will be asked for your password. "
                            "Restart the computer when it is done.")


# ---------------------------------------------------------- Default apps ---

class DefaultAppsPage(Page):
    def __init__(self):
        super().__init__("Default apps", "Choose which program opens each kind of file or link.")
        card, v = self.card()
        grid = QGridLayout()
        grid.setHorizontalSpacing(18)
        grid.setVerticalSpacing(14)
        self.combos = {}
        for i, (label, mime, icon) in enumerate(DEFAULT_KINDS):
            qi = ui.themed_icon(icon, "application-x-executable")
            if not qi.isNull():
                ic = QLabel()
                ic.setPixmap(qi.pixmap(QSize(24, 24)))
                ic.setFixedWidth(26)
                grid.addWidget(ic, i, 0)
            text = QVBoxLayout()
            text.setSpacing(0)
            text.addWidget(QLabel(label))
            text.addWidget(ui.muted_label(mime))
            grid.addLayout(text, i, 1)
            combo = QComboBox()
            combo.setMinimumWidth(280)
            combo.setSizeAdjustPolicy(QComboBox.SizeAdjustPolicy.AdjustToContents)
            combo.addItem("Loading…")
            combo.setEnabled(False)
            combo.activated.connect(lambda idx, m=mime, c=combo: self.choose(m, c, idx))
            grid.addWidget(combo, i, 2)
            self.combos[mime] = combo
        grid.setColumnStretch(1, 1)
        v.addLayout(grid)
        self.status = ui.muted_label()
        self.lay.addWidget(self.status)
        self.finish()
        self.loaded = False
        self.load()

    @staticmethod
    def _gather():
        apps = scan_desktop_apps()
        defaults = {}
        for _label, mime, _icon in DEFAULT_KINDS:
            try:
                defaults[mime] = core.default_app(mime)
            except Exception:  # noqa: BLE001
                defaults[mime] = ""
        return apps, defaults

    def load(self):
        ui.run_async(self._gather, on_done=self.fill,
                     on_error=lambda m: self.status.setText(f"Could not read defaults: {m}"))

    def fill(self, res):
        apps, defaults = res
        for _label, mime, _icon in DEFAULT_KINDS:
            combo = self.combos[mime]
            combo.clear()
            cur = defaults.get(mime, "")
            choices = apps_for_mime(apps, mime)
            if cur and cur not in dict(choices):
                a = apps.get(cur)
                choices.insert(0, (cur, a or {"name": cur[:-8] if cur.endswith(".desktop")
                                               else cur, "icon": ""}))
            if not cur:
                combo.addItem("No default set", "")
            for did, a in choices:
                combo.addItem(ui.themed_icon(a.get("icon") or "", "application-x-executable"),
                              a["name"], did)
            idx = combo.findData(cur) if cur else 0
            combo.setCurrentIndex(max(idx, 0))
            combo.setEnabled(bool(choices))
            if not choices:
                combo.clear()
                combo.addItem("No programs can open this")
        self.loaded = True

    def choose(self, mime, combo, idx):
        did = combo.itemData(idx)
        if not did:
            return
        try:
            core.set_default_app(mime, did)
        except Exception as e:  # noqa: BLE001
            QMessageBox.warning(self, "Could not change the default", str(e))
            return
        self.status.setText(f"{combo.itemText(idx)} now opens {mime}.")


# ----------------------------------------------------------------- About ---

class AboutPage(Page):
    def __init__(self):
        super().__init__("About")
        card, v = self.card()
        top = QHBoxLayout()
        qi = ui.themed_icon("portals-settings", "preferences-system")
        if not qi.isNull():
            icon = QLabel()
            icon.setPixmap(qi.pixmap(QSize(48, 48)))
            top.addWidget(icon)
        top.addWidget(ui.heading(f"Portals {VERSION}", 1.3))
        top.addStretch(1)
        v.addLayout(top)
        v.addWidget(ui.muted_label("In early development — not meant to be used."))

        card2, v2 = self.card()
        form = QFormLayout()
        form.setHorizontalSpacing(24)
        form.setVerticalSpacing(8)
        bundles = runtime_bundles()
        self.values = {
            "Version": f"Portals {VERSION} (in early development — not meant to be used)",
            "Operating system": os_pretty_name(),
            "Kernel": platform.release(),
            "Windows runtimes": ", ".join(bundles) if bundles else "None installed",
        }
        for k, val in self.values.items():
            lbl = QLabel(val)
            lbl.setWordWrap(True)
            lbl.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
            form.addRow(ui.muted_label(k), lbl)
        v2.addLayout(form)
        self.finish()


# ---------------------------------------------------------------- window ---

PAGES = [("appearance", "Appearance", "preferences-desktop-theme", "preferences-desktop",
          AppearancePage),
         ("apps", "Windows apps", "portals-apps", "applications-other", WindowsAppsPage),
         ("updates", "Updates", "system-software-update", "view-refresh", UpdatesPage),
         ("defaults", "Default apps", "preferences-desktop-default-applications",
          "applications-all", DefaultAppsPage),
         ("about", "About", "help-about", "dialog-information", AboutPage)]


class SettingsWindow(QMainWindow):
    def __init__(self, page=None):
        super().__init__()
        self.setWindowTitle("Portals Settings")
        self.setWindowIcon(ui.themed_icon("portals-settings", "preferences-system"))
        self.resize(1000, 680)

        central = QWidget()
        self.setCentralWidget(central)
        h = QHBoxLayout(central)
        h.setContentsMargins(0, 0, 0, 0)
        h.setSpacing(0)

        side = QWidget()
        side.setFixedWidth(230)
        sv = QVBoxLayout(side)
        sv.setContentsMargins(12, 20, 8, 12)
        sv.setSpacing(12)
        title = ui.heading("Settings", 1.3)
        title.setContentsMargins(4, 0, 0, 0)
        sv.addWidget(title)
        self.nav = QListWidget()
        self.nav.setFrameShape(QFrame.Shape.NoFrame)
        self.nav.setIconSize(QSize(20, 20))
        self.nav.setSpacing(2)
        self.nav.setStyleSheet("QListWidget { background: transparent; }")
        self.nav.setSizePolicy(QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Expanding)
        sv.addWidget(self.nav, 1)
        h.addWidget(side)

        self.stack = QStackedWidget()
        h.addWidget(self.stack, 1)

        self.keys = []
        self.pages = {}
        self._classes = {}
        for key, label, icon, fb, cls in PAGES:
            item = QListWidgetItem(ui.themed_icon(icon, fb), label, self.nav)
            item.setSizeHint(QSize(0, 36))
            self.keys.append(key)
            self._classes[key] = cls
            holder = QWidget()
            QVBoxLayout(holder).setContentsMargins(0, 0, 0, 0)
            self.stack.addWidget(holder)
        self.nav.currentRowChanged.connect(self._show_row)
        self.show_page(page if page in self.keys else "appearance")

    def page(self, key):
        """The page widget for key, built on first use."""
        if key not in self.pages:
            idx = self.keys.index(key)
            w = self._classes[key]()
            self.pages[key] = w
            self.stack.widget(idx).layout().addWidget(page_scroll(w))
        return self.pages[key]

    def _show_row(self, row):
        if row < 0:
            return
        self.page(self.keys[row])
        self.stack.setCurrentIndex(row)

    def show_page(self, key):
        self.nav.setCurrentRow(self.keys.index(key))
        return self.page(key)


def main(argv=None):
    argv = list(argv if argv is not None else sys.argv)
    app = ui.make_app(argv, "Portals Settings", "portals-settings", "portals-settings",
                      "preferences-system")
    page = next((a for a in argv if a in [p[0] for p in PAGES]), None)
    win = SettingsWindow(page)
    win.show()
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
