"""Portals Settings, modelled on Windows 11 Settings: a left navigation of
categories (System, Bluetooth & devices, Network & internet, Personalization,
Apps, Accounts, Time & language, Portals Update); categories open sub-pages
with a breadcrumb ("System  ›  Display").

The pages that replace KDE System Settings live in portals.settings_pages and
work through command-line backends (kscreen-doctor, wpctl, nmcli,
bluetoothctl, powerprofilesctl, timedatectl, kwriteconfig6, busctl) behind an
injectable runner; Portals' own pages go through portals.core.
"""
import configparser
import os
import platform
import sys

from PySide6.QtCore import QProcess, QSize, Qt, QTime
from PySide6.QtWidgets import (QButtonGroup, QCheckBox, QComboBox, QFormLayout, QFrame,
                               QGridLayout,
                               QHBoxLayout, QLabel, QListWidget, QListWidgetItem,
                               QMainWindow, QMessageBox, QPushButton, QRadioButton,
                               QScrollArea, QSizePolicy, QStackedWidget, QTimeEdit,
                               QVBoxLayout, QWidget)

from . import core, ui
from .settings_pages import (AccountsPage, BluetoothPage, DisplayPage, MousePage,
                             NetworkPage, PowerPage, SoundPage, SystemPage,
                             TimeLanguagePage)
from .settings_pages.common import Page
from .updates import client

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


# ------------------------------------------------------------ Appearance ---

class AppearancePage(Page):
    MODES = [("light", "Light", "Always use light colors."),
             ("dark", "Dark", "Always use dark colors."),
             ("auto", "Automatic (time of day)", "Light during the day, dark in the evening.")]

    def __init__(self):
        super().__init__("Personalization", "Choose how Portals and your programs look.")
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
        super().__init__("Apps")
        self.section("Windows apps")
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
        g = self.group()
        self.link(g, "Default apps", "Choose which program opens each kind of file or link",
                  lambda: self.navigate("defaults"),
                  icon=("preferences-desktop-default-applications", "applications-all"))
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

KIND_NAMES = {"portals": "Portals", "runtime": "Windows app runtime", "kernel": "Linux kernel",
              "core": "Portals Core (preview)", "base": "Tested Debian base"}
HISTORY_WORDS = {"installed": "Installed", "rolled_back": "Rolled back", "failed": "Failed"}


def update_status(state, paused=None):
    """(headline, detail) for the Updates page, Windows-style."""
    state = state or {}
    if state.get("error"):
        return "Couldn't check for updates", str(state["error"])
    phase = state.get("phase") or "idle"
    pending = state.get("pending") or {}
    if phase == "downloading":
        return "Downloading updates…", "You can keep working. You'll be told when they're ready."
    if phase == "installing":
        return "Installing updates…", "Don't turn off your computer."
    if phase in ("ready", "scheduled") and pending.get("items"):
        if phase == "scheduled":
            return ("Updates will be installed when you restart",
                    "Restart your computer to finish installing.")
        return ("Updates are ready to install",
                "Restart your computer to install them. Your files and programs stay as they are.")
    avail = {k: v for k, v in (state.get("available") or {}).items() if v}
    if (state.get("base") or {}).get("available"):
        avail["base"] = state["base"]["available"]
    if paused:
        return ("Updates are paused",
                f"Updates will resume on {ui.human_date(paused.isoformat())}.")
    if avail:
        return ("Updates are available",
                "They will be downloaded in the background, or download them now.")
    if state.get("checked"):
        return "You're up to date", f"Last checked: {ui.human_datetime(state['checked'])}"
    return "Updates have not been checked yet", "Portals checks every day by itself."


def update_items(state):
    """Lines (title, detail) for what is downloaded, or else what is available."""
    state = state or {}
    pending = state.get("pending") or {}
    if state.get("phase") in ("ready", "scheduled", "installing") and pending.get("items"):
        out = []
        for it in pending["items"]:
            detail = {"portals": "Portals itself", "runtime": "Runs your Windows programs",
                      "kernel": "Hardware support", "core": "Our own OS, in the start menu", "base": "Debian, as tested by Portals"
                      }.get(it.get("kind"), "")
            if it.get("kind") == "apt":
                names = [p["name"] for p in it.get("packages", [])]
                detail = ", ".join(names[:4]) + (f" and {len(names) - 4} more" if len(names) > 4
                                                 else "")
            out.append((it.get("title", ""), detail))
        return out
    out = [(f"{KIND_NAMES.get(k, k)} {v}", "Not downloaded yet")
           for k, v in (state.get("available") or {}).items() if v]
    b = (state.get("base") or {}).get("available")
    if b:
        out.append((f"{KIND_NAMES['base']} {b[:4]}-{b[4:6]}-{b[6:8]}", "Not downloaded yet"))
    return out


class UpdatesPage(Page):
    def __init__(self):
        super().__init__("Portals Update", "Updates download by themselves and are "
                                           "installed when you restart.")
        # Status card: icon, headline, detail, main button.
        card, v = self.card()
        top = QHBoxLayout()
        top.setSpacing(16)
        self.icon = QLabel()
        qi = ui.themed_icon("system-software-update", "view-refresh")
        if not qi.isNull():
            self.icon.setPixmap(qi.pixmap(QSize(48, 48)))
            self.icon.setFixedSize(52, 52)
            top.addWidget(self.icon, 0, Qt.AlignmentFlag.AlignTop)
        indent = 68 if not qi.isNull() else 0
        text = QVBoxLayout()
        text.setSpacing(2)
        self.headline = ui.heading("", 1.25)
        self.headline.setWordWrap(True)
        text.addWidget(self.headline)
        self.result = ui.muted_label()
        self.result.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
        text.addWidget(self.result)
        top.addLayout(text, 1)
        btns = QVBoxLayout()
        btns.setSpacing(6)
        self.restart_btn = ui.primary_button("Restart now")
        self.restart_btn.clicked.connect(self.restart)
        self.download_btn = ui.primary_button("Download now")
        self.download_btn.clicked.connect(self.download)
        self.check_btn = QPushButton("Check for updates")
        self.check_btn.setIcon(ui.themed_icon("view-refresh", "system-software-update"))
        self.check_btn.clicked.connect(self.check)
        for b in (self.restart_btn, self.download_btn, self.check_btn):
            b.setMinimumWidth(170)
            btns.addWidget(b)
        btns.addStretch(1)
        top.addLayout(btns)
        v.addLayout(top)
        self.items_box = QWidget()
        self.items = QVBoxLayout(self.items_box)
        self.items.setContentsMargins(indent, 4, 0, 0)
        self.items.setSpacing(6)
        v.addWidget(self.items_box)

        # Options
        self.lay.addWidget(ui.heading("More options", 1.05))
        card, v = self.card()
        row, self.pause_desc = self._option(v, "Pause updates", "")
        self.pause_btn = QPushButton("Pause for 1 week")
        self.pause_btn.clicked.connect(self.toggle_pause)
        row.addWidget(self.pause_btn)
        v.addWidget(self._line())
        row, self.base_desc = self._option(
            v, "Use the tested Portals base (recommended)",
            "Debian updates arrive after Portals has tested them together. "
            "Turn off to get them from Debian as soon as they are published.")
        self.base_box = QCheckBox()
        self.base_box.setAccessibleName("Use the tested Portals base")
        self.base_box.clicked.connect(self.toggle_base)
        row.addWidget(self.base_box)

        # Installed versions
        card, v = self.card()
        grid = QGridLayout()
        grid.setHorizontalSpacing(20)
        grid.setVerticalSpacing(6)
        self.vals = {}
        for i, (key, label) in enumerate([("portals", "Portals version"),
                                          ("runtime", "Windows runtime"),
                                          ("base", "Debian base")]):
            grid.addWidget(ui.muted_label(label), i, 0)
            val = QLabel()
            val.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
            grid.addWidget(val, i, 1)
            self.vals[key] = val
        grid.setColumnStretch(1, 1)
        v.addLayout(grid)

        # History
        self.lay.addWidget(ui.heading("Update history", 1.05))
        card, self.history = self.card()
        self.finish()

        try:
            state = core.update_state()
        except Exception:  # noqa: BLE001
            state = {}
        self.show_state(state)

    @staticmethod
    def _line():
        line = QFrame()
        line.setFrameShape(QFrame.Shape.HLine)
        line.setFrameShadow(QFrame.Shadow.Sunken)
        return line

    @staticmethod
    def _option(v, title, desc):
        row = QHBoxLayout()
        row.setSpacing(16)
        text = QVBoxLayout()
        text.setSpacing(0)
        text.addWidget(QLabel(title))
        d = ui.muted_label(desc)
        text.addWidget(d)
        row.addLayout(text, 1)
        v.addLayout(row)
        return row, d

    @staticmethod
    def available(state):
        av = (state or {}).get("available") or {}
        return {k: v for k, v in av.items() if v}

    def show_state(self, state):
        state = state or {}
        if state.get("error") and getattr(self, "state", None):
            merged = dict(self.state)
            merged["error"] = state["error"]
            state = merged
        self.state = state
        paused = client.paused_until(state)
        head, detail = update_status(state, paused)
        self.headline.setText(head)
        self.result.setText(detail)

        while self.items.count():
            w = self.items.takeAt(0).widget()
            if w:
                w.deleteLater()
        if not state.get("error"):
            for title, sub in update_items(state):
                box = QWidget()
                col = QVBoxLayout(box)
                col.setContentsMargins(0, 0, 0, 0)
                col.setSpacing(0)
                lbl = QLabel(f"<b>{title}</b>")
                lbl.setWordWrap(True)
                col.addWidget(lbl)
                if sub:
                    col.addWidget(ui.muted_label(sub))
                box.setToolTip(sub)
                self.items.addWidget(box)
        self.items_box.setVisible(self.items.count() > 0)

        ready = state.get("phase") == "ready" and bool((state.get("pending") or {}).get("items"))
        avail = bool(self.available(state) or (state.get("base") or {}).get("available"))
        busy = state.get("phase") in ("downloading", "installing")
        self.restart_btn.setVisible(ready)
        self.download_btn.setVisible(avail and not ready and not busy
                                     and state.get("phase") != "scheduled")
        self.check_btn.setEnabled(not busy)

        settings_ = client.settings_of(state)
        self.pause_btn.setText("Resume updates" if paused else "Pause for 1 week")
        self.pause_desc.setText(f"Paused until {ui.human_date(paused.isoformat())}." if paused
                                else "Stop downloading updates for a week.")
        self.base_box.setChecked(bool(settings_.get("use_base", True)))
        snap = (state.get("base") or {}).get("snapshot") or ""
        for k in ("portals", "runtime"):
            if state.get(k) or not self.vals[k].text():
                self.vals[k].setText(state.get(k) or "Unknown")
        if not settings_.get("use_base", True):
            self.vals["base"].setText("Live Debian mirrors")
        elif snap or not self.vals["base"].text():
            self.vals["base"].setText(f"Tested snapshot of {snap[:4]}-{snap[4:6]}-{snap[6:8]}"
                                      if snap else "Unknown")
        self.show_history(state.get("history") or [])

    def show_history(self, history):
        while self.history.count():
            w = self.history.takeAt(0).widget()
            if w:
                w.deleteLater()
        if not history:
            self.history.addWidget(ui.muted_label("No updates have been installed yet."))
            return
        for h in history[:10]:
            word = HISTORY_WORDS.get(h.get("status"), h.get("status") or "")
            text = QLabel(f"<b>{word}</b> — " + (", ".join(h.get("items") or []) or "updates"))
            text.setWordWrap(True)
            box = QWidget()
            col = QVBoxLayout(box)
            col.setContentsMargins(0, 0, 0, 0)
            col.setSpacing(0)
            top = QHBoxLayout()
            top.addWidget(text, 1)
            top.addWidget(ui.muted_label(ui.human_datetime(h.get("at") or "")), 0)
            col.addLayout(top)
            if h.get("message"):
                col.addWidget(ui.muted_label(h["message"]))
            self.history.addWidget(box)

    # ------------------------------------------------------------ actions ---
    def _after(self, proc_fn):
        """Run a pkexec action in the background, then re-read the state."""
        def work():
            p = proc_fn()
            if hasattr(p, "wait"):
                p.wait()
            return core.update_state()
        ui.run_async(work, on_done=self.show_state,
                     on_error=lambda m: QMessageBox.warning(self, "Updates", m))

    def check(self):
        self.check_btn.setEnabled(False)
        self.download_btn.setVisible(False)
        self.headline.setText("Checking for updates…")
        self.result.setText("")

        def done(state):
            self.check_btn.setEnabled(True)
            self.show_state(state if isinstance(state, dict) else {"error": str(state)})

        def failed(msg):
            self.check_btn.setEnabled(True)
            self.show_state({"error": msg})

        ui.run_async(core.check_updates, on_done=done, on_error=failed)

    def download(self):
        self.download_btn.setVisible(False)
        self.headline.setText("Downloading updates…")
        self.result.setText("You will be asked for your password.")
        self._after(client.download)

    def restart(self):
        try:
            client.restart_install()
        except Exception as e:  # noqa: BLE001
            QMessageBox.warning(self, "Could not restart", str(e))
            return
        self.restart_btn.setEnabled(False)
        self.headline.setText("Restarting to install updates…")
        self.result.setText("You will be asked for your password.")

    def toggle_pause(self):
        if client.paused_until(self.state):
            self._after(client.resume)
        else:
            self._after(lambda: client.pause(7))

    def toggle_base(self, on):
        self._after(lambda: client.set_base(on))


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

# (key, navigation label, icon, fallback icon, page factory, parent key)
# Pages without a parent are the categories in the navigation.
PAGES = [
    ("system", "System", "preferences-system", "computer",
     lambda: SystemPage(os_pretty_name()), None),
    ("display", "Display", "video-display", "computer", DisplayPage, "system"),
    ("sound", "Sound", "audio-speakers", "audio-card", SoundPage, "system"),
    ("power", "Power & battery", "battery-good", "preferences-system-power", PowerPage,
     "system"),
    ("about", "About", "help-about", "dialog-information", AboutPage, "system"),
    ("bluetooth", "Bluetooth & devices", "preferences-system-bluetooth", "bluetooth",
     BluetoothPage, None),
    ("mouse", "Mouse & keyboard", "input-mouse", "preferences-desktop-mouse", MousePage,
     "bluetooth"),
    ("network", "Network & internet", "preferences-system-network", "network-wireless",
     NetworkPage, None),
    ("appearance", "Personalization", "preferences-desktop-theme", "preferences-desktop",
     AppearancePage, None),
    ("apps", "Apps", "portals-apps", "applications-other", WindowsAppsPage, None),
    ("defaults", "Default apps", "preferences-desktop-default-applications",
     "applications-all", DefaultAppsPage, "apps"),
    ("accounts", "Accounts", "system-users", "user-identity", AccountsPage, None),
    ("time", "Time & language", "preferences-system-time", "clock", TimeLanguagePage, None),
    ("updates", "Portals Update", "system-software-update", "view-refresh", UpdatesPage, None),
]
# Other names accepted on the command line (portals settings wifi, ...)
ALIASES = {"wifi": "network", "wi-fi": "network", "internet": "network",
           "ethernet": "network", "airplane": "network", "keyboard": "mouse",
           "devices": "bluetooth", "nightlight": "display", "night-light": "display",
           "screen": "display", "volume": "sound", "audio": "sound", "battery": "power",
           "sleep": "power", "personalization": "appearance", "colors": "appearance",
           "users": "accounts", "account": "accounts", "date": "time", "datetime": "time",
           "language": "time", "region": "time", "update": "updates",
           "default-apps": "defaults", "installed-apps": "apps"}


def page_key(arg):
    """The page key for a command-line word, or None."""
    a = (arg or "").strip().lower()
    a = ALIASES.get(a, a)
    return a if a in [p[0] for p in PAGES] else None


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
        side.setFixedWidth(240)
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

        self.keys = []          # every page, in stack order
        self.nav_keys = []      # the categories, in navigation order
        self.pages = {}
        self._classes = {}
        self._labels = {}
        self._parents = {}
        for key, label, icon, fb, cls, parent in PAGES:
            if parent is None:
                item = QListWidgetItem(ui.themed_icon(icon, fb), label, self.nav)
                item.setSizeHint(QSize(0, 36))
                self.nav_keys.append(key)
            self.keys.append(key)
            self._classes[key] = cls
            self._labels[key] = label
            self._parents[key] = parent
            holder = QWidget()
            QVBoxLayout(holder).setContentsMargins(0, 0, 0, 0)
            self.stack.addWidget(holder)
        self.nav.currentRowChanged.connect(self._show_row)
        self.show_page(page_key(page) or "system")

    def page(self, key):
        """The page widget for key, built on first use."""
        if key not in self.pages:
            idx = self.keys.index(key)
            w = self._classes[key]()
            self.pages[key] = w
            if isinstance(w, Page):
                w.navigate = self.show_page
                parent = self._parents.get(key)
                if parent:
                    w.set_crumb(parent, self._labels[parent], self.show_page)
            self.stack.widget(idx).layout().addWidget(page_scroll(w))
        return self.pages[key]

    def _show_row(self, row):
        if row < 0 or row >= len(self.nav_keys):
            return
        self.show_page(self.nav_keys[row])

    def show_page(self, key):
        key = page_key(key) or key
        w = self.page(key)
        self.stack.setCurrentIndex(self.keys.index(key))
        cat = self._parents.get(key) or key
        row = self.nav_keys.index(cat)
        if self.nav.currentRow() != row:
            self.nav.blockSignals(True)
            self.nav.setCurrentRow(row)
            self.nav.blockSignals(False)
        refresh = getattr(w, "refresh", None)
        if callable(refresh):
            refresh()
        return w

    def current_key(self):
        return self.keys[self.stack.currentIndex()]


def main(argv=None):
    argv = list(argv if argv is not None else sys.argv)
    app = ui.make_app(argv, "Portals Settings", "portals-settings", "portals-settings",
                      "preferences-system")
    page = next((page_key(a) for a in argv[1:] if page_key(a)), None)
    win = SettingsWindow(page)
    win.show()
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
