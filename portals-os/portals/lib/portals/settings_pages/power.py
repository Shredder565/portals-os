"""System > Power & battery: battery level, power mode (power-profiles-daemon)
and when to turn off the screen and go to sleep (PowerDevil's powerdevilrc).

PowerDevil (Plasma 6) keeps one profile per power state, as nested groups:
  [AC][Display]            TurnOffDisplayWhenIdle (bool), TurnOffDisplayIdleTimeoutSec
  [AC][SuspendAndShutdown] AutoSuspendAction (0 = do nothing, 1 = sleep),
                           AutoSuspendIdleTimeoutSec
and the same under [Battery]. After writing, PowerDevil is asked to reload
(org.kde.Solid.PowerManagement.refreshStatus), as its settings module does."""
import os

from PySide6.QtCore import QSize
from PySide6.QtWidgets import QComboBox, QHBoxLayout, QVBoxLayout

from .. import ui
from . import backend
from .common import Page, icon_label

POWER_SUPPLY = "/sys/class/power_supply"
MODES = [("power-saver", "Best power efficiency"), ("balanced", "Balanced"),
         ("performance", "Best performance")]
TIMEOUTS = [60, 120, 180, 300, 600, 900, 1200, 1500, 1800, 2700, 3600, 7200, 10800, 14400,
            18000, 0]
# PowerDevil's own defaults (seconds; 0 = never)
DEFAULTS = {("AC", "screen"): 600, ("AC", "sleep"): 900,
            ("Battery", "screen"): 300, ("Battery", "sleep"): 600}


def timeout_label(sec):
    if not sec:
        return "Never"
    if sec < 3600:
        m = sec // 60
        return f"{m} minute{'s' if m != 1 else ''}"
    h = sec // 3600
    return f"{h} hour{'s' if h != 1 else ''}"


def read_battery(base=None):
    """{percent, status, plugged} of the first battery, or None."""
    base = base or POWER_SUPPLY
    try:
        names = sorted(os.listdir(base))
    except OSError:
        return None

    def rd(name, key):
        try:
            with open(os.path.join(base, name, key)) as f:
                return f.read().strip()
        except OSError:
            return ""
    plugged = None
    bat = None
    for n in names:
        kind = rd(n, "type")
        if kind == "Mains":
            plugged = (plugged or False) or rd(n, "online") == "1"
        elif kind == "Battery" and bat is None and rd(n, "scope") != "Device":
            try:
                pct = int(rd(n, "capacity"))
            except ValueError:
                continue
            bat = {"percent": pct, "status": rd(n, "status")}
    if bat is None:
        return None
    if plugged is None:
        plugged = bat["status"] in ("Charging", "Full", "Not charging")
    bat["plugged"] = plugged
    return bat


def parse_profiles(text):
    """powerprofilesctl list -> (available, active)."""
    avail, active = [], None
    for line in text.splitlines():
        s = line.strip()
        if s.endswith(":") and " " not in s.lstrip("* ").rstrip(":"):
            name = s.lstrip("* ").rstrip(":")
            avail.append(name)
            if s.startswith("*"):
                active = name
    return avail, active


def read_timeouts():
    out = {}
    for prof in ("AC", "Battery"):
        on = backend.kread_bool("powerdevilrc", [prof, "Display"], "TurnOffDisplayWhenIdle", True)
        sec = backend.kread_int("powerdevilrc", [prof, "Display"], "TurnOffDisplayIdleTimeoutSec",
                                DEFAULTS[(prof, "screen")])
        out[(prof, "screen")] = sec if on else 0
        act = backend.kread_int("powerdevilrc", [prof, "SuspendAndShutdown"],
                                "AutoSuspendAction", 1)
        sec = backend.kread_int("powerdevilrc", [prof, "SuspendAndShutdown"],
                                "AutoSuspendIdleTimeoutSec", DEFAULTS[(prof, "sleep")])
        out[(prof, "sleep")] = sec if act == 1 else 0
    return out


def read_state():
    st = {"battery": read_battery(), "profiles": None, "profile": None, "timeouts": None,
          "errors": []}
    if backend.which("powerprofilesctl"):
        r = backend.run(["powerprofilesctl", "list"], timeout=10)
        if r.ok:
            st["profiles"], st["profile"] = parse_profiles(r.out)
            if not st["profile"]:
                st["profile"] = backend.out(["powerprofilesctl", "get"]).strip()
        else:
            st["errors"].append("The power mode service isn't running.")
    if backend.which("kwriteconfig6"):
        st["timeouts"] = read_timeouts()
    return st


def set_profile(name):
    backend.out(["powerprofilesctl", "set", name])


def set_timeout(prof, what, sec):
    if what == "screen":
        backend.kwrite("powerdevilrc", [prof, "Display"], "TurnOffDisplayWhenIdle", bool(sec))
        if sec:
            backend.kwrite("powerdevilrc", [prof, "Display"], "TurnOffDisplayIdleTimeoutSec", sec)
    else:
        backend.kwrite("powerdevilrc", [prof, "SuspendAndShutdown"], "AutoSuspendAction",
                       1 if sec else 0)
        if sec:
            backend.kwrite("powerdevilrc", [prof, "SuspendAndShutdown"],
                           "AutoSuspendIdleTimeoutSec", sec)
    try:
        backend.dbus_call("org.kde.Solid.PowerManagement", "/org/kde/Solid/PowerManagement",
                          "org.kde.Solid.PowerManagement", "refreshStatus")
    except backend.CommandError:
        pass        # PowerDevil not running: it reads the file when it starts


class PowerPage(Page):
    def __init__(self):
        super().__init__("Power & battery")
        self.notice_bar()
        self.state = None
        self._filling = False
        # Battery card
        self.battery_card, v = self.card()
        h = QHBoxLayout()
        h.setSpacing(16)
        self.bat_icon = icon_label("battery-good", "battery", 48, self.battery_card)
        h.addWidget(self.bat_icon)
        col = QVBoxLayout()
        col.setSpacing(0)
        self.bat_pct = ui.heading("", 1.8, parent=self.battery_card)
        col.addWidget(self.bat_pct)
        self.bat_status = ui.muted_label("", self.battery_card)
        col.addWidget(self.bat_status)
        h.addLayout(col, 1)
        v.addLayout(h)
        self.battery_card.hide()

        self.section("Power")
        g = self.group()
        self.mode = QComboBox()
        self.mode.setMinimumWidth(220)
        self.mode.activated.connect(self.choose_mode)
        self.mode_row = self.row(g, "Power mode", "Optimize your device based on power use and "
                                 "performance", self.mode, icon=("speedometer",
                                                                 "preferences-system-power"))
        self.sleep_title = self.section("Screen and sleep")
        g = self.sleep_group = self.group()
        self.combos = {}
        for prof, when in (("Battery", "On battery power"), ("AC", "When plugged in")):
            for what, text, icon in (("screen", "turn off my screen after", "video-display"),
                                     ("sleep", "put my device to sleep after", "system-suspend")):
                c = QComboBox()
                c.setMinimumWidth(160)
                for sec in TIMEOUTS:
                    c.addItem(timeout_label(sec), sec)
                c.activated.connect(lambda _i, p=prof, w=what, c=c: self.choose_timeout(p, w, c))
                r = self.row(g, f"{when}, {text}", "", c, icon=(icon, "preferences-system-power"))
                self.combos[(prof, what)] = (c, r)
        self.finish()
        self.loaded = False

    def refresh(self):
        self.background(read_state, done=self.fill)

    def fill(self, st):
        self.state = st
        self._filling = True
        try:
            bat = st.get("battery")
            self.battery_card.setVisible(bat is not None)
            if bat:
                p = bat["percent"]
                self.bat_pct.setText(f"{p}%")
                status = {"Charging": "Charging", "Full": "Fully charged",
                          "Not charging": "Plugged in, not charging"}.get(
                              bat["status"], "Plugged in" if bat["plugged"] else "On battery")
                self.bat_status.setText(status)
                lvl = ("100" if p >= 95 else "080" if p >= 70 else "060" if p >= 50 else
                       "040" if p >= 30 else "020" if p >= 10 else "000")
                qi = ui.themed_icon(f"battery-{lvl}" + ("-charging" if bat["plugged"] else ""),
                                    "battery")
                if not qi.isNull():
                    self.bat_icon.setPixmap(qi.pixmap(QSize(48, 48)))
            self.mode.clear()
            if st.get("profiles"):
                for key, label in MODES:
                    if key in st["profiles"]:
                        self.mode.addItem(label, key)
                self.mode.setCurrentIndex(max(0, self.mode.findData(st.get("profile"))))
                self.mode.setEnabled(True)
                self.mode_row.set_desc("Optimize your device based on power use and "
                                       "performance")
            else:
                self.mode.addItem("Balanced")
                self.mode.setEnabled(False)
                self.mode_row.set_desc("Power modes aren't available: power-profiles-daemon "
                                       "isn't installed or running.")
            t = st.get("timeouts")
            self.sleep_title.setVisible(True)
            for (prof, what), (c, r) in self.combos.items():
                r.setVisible(prof == "AC" or bat is not None)
                c.setEnabled(t is not None)
                if t is None:
                    continue
                sec = t[(prof, what)]
                idx = c.findData(sec)
                if idx < 0:
                    while c.count() > len(TIMEOUTS):
                        c.removeItem(c.count() - 1)
                    c.addItem(timeout_label(sec) if sec % 60 == 0 or not sec else f"{sec} seconds",
                              sec)
                    idx = c.count() - 1
                c.setCurrentIndex(idx)
            if t is None:
                self.status("Screen and sleep settings aren't available: kwriteconfig6 is not "
                         "installed.")
            elif st.get("errors"):
                self.status(" ".join(st["errors"]))
            else:
                self.status("")
        finally:
            self._filling = False
        self.loaded = True

    def choose_mode(self, idx):
        key = self.mode.itemData(idx)
        if key and not self._filling:
            self.act(set_profile, key)

    def choose_timeout(self, prof, what, combo):
        if not self._filling:
            self.act(set_timeout, prof, what, combo.currentData())

