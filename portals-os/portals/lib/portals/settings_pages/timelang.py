"""Time & language: date and time, time zone, set time automatically (systemd's
timedatectl, which asks for permission itself through polkit), the taskbar
clock's 12/24-hour format, display language and regional format.

The clock format is stored in the Portals clock's own settings (key
"timeFormat" in its General group: "" = as the region, "12" or "24"), written
through plasmashell's scripting interface so the clock follows at once.
Language and regional format are per user, in plasma-localerc (as Plasma's
Region & Language module does); they apply after signing in again."""
import datetime
import os

from PySide6.QtCore import QDateTime, QLocale, Qt, QTimer
from PySide6.QtWidgets import QComboBox, QCompleter, QDateTimeEdit, QPushButton

from .. import ui
from . import backend
from .common import Page, ToggleSwitch

CLOCK_PLASMOID = "org.portals.clock"
CLOCK_FORMATS = [("", "As in my region"), ("24", "24-hour (13:45)"), ("12", "12-hour (1:45 PM)")]

_READ_CLOCK = ('var r = "";panels().forEach(function (p) {p.widgets("%s").forEach(function (w) {'
               'w.currentConfigGroup = ["General"]; r = String(w.readConfig("timeFormat", ""));'
               '});});print("timeFormat=" + r);' % CLOCK_PLASMOID)
_WRITE_CLOCK = ('var n = 0;panels().forEach(function (p) {p.widgets("%s").forEach(function (w) {'
                'w.currentConfigGroup = ["General"]; w.writeConfig("timeFormat", "%%s"); n++;'
                '});});print("clocks=" + n);' % CLOCK_PLASMOID)


def parse_keyvals(text):
    d = {}
    for line in text.splitlines():
        k, sep, v = line.partition("=")
        if sep:
            d[k.strip()] = v.strip()
    return d


def parse_localectl(text):
    for line in text.splitlines():
        if "System Locale:" in line:
            for part in line.split(":", 1)[1].split():
                k, _, v = part.partition("=")
                if k == "LANG":
                    return v
    return ""


def locale_label(name):
    if not name or name in ("C", "POSIX", "C.UTF-8"):
        return "English (default)"
    loc = QLocale(name.split(".")[0].split("@")[0])
    lang = loc.nativeLanguageName() or QLocale.languageToString(loc.language())
    terr = loc.nativeTerritoryName() if hasattr(loc, "nativeTerritoryName") else ""
    return f"{lang} ({terr})" if terr else lang


def _plasmashell(script):
    data = backend.dbus_call("org.kde.plasmashell", "/PlasmaShell", "org.kde.PlasmaShell",
                             "evaluateScript", "s", script, timeout=10)
    return str(data[0]) if data else ""


def read_clock_format():
    """'' / '12' / '24', or None when the desktop shell can't be asked."""
    try:
        res = _plasmashell(_READ_CLOCK)
    except backend.CommandError:
        return None
    for line in res.splitlines():
        if line.startswith("timeFormat="):
            v = line.split("=", 1)[1].strip()
            return v if v in ("12", "24") else ""
    return ""


def set_clock_format(value):
    try:
        _plasmashell(_WRITE_CLOCK % value)
    except backend.CommandError as e:
        raise backend.CommandError("The clock format can only be changed while the Portals "
                                   f"desktop is running ({e}).") from None


def read_state(with_lists=True):
    st = {"error": "", "timezone": "", "ntp": None, "can_ntp": False, "synced": False}
    if backend.which("timedatectl"):
        try:
            d = parse_keyvals(backend.out(["timedatectl", "show"], timeout=10))
            st.update(timezone=d.get("Timezone", ""), ntp=d.get("NTP") == "yes",
                      can_ntp=d.get("CanNTP") == "yes", synced=d.get("NTPSynchronized") == "yes")
        except backend.CommandError as e:
            st["error"] = f"Couldn't read the time settings: {e}"
        if with_lists:
            r = backend.run(["timedatectl", "list-timezones"], timeout=15)
            st["zones"] = [z for z in r.out.split() if z] if r.ok else []
    else:
        st["error"] = "Time settings aren't available: timedatectl is not installed."
    st["clock"] = read_clock_format()
    st["system_lang"] = ""
    if backend.which("localectl"):
        r = backend.run(["localectl", "status"], timeout=10)
        if r.ok:
            st["system_lang"] = parse_localectl(r.out)
        if with_lists:
            r = backend.run(["localectl", "list-locales"], timeout=10)
            st["locales"] = [x for x in r.out.split() if x] if r.ok else []
    env_lang = os.environ.get("LANG", "") or st["system_lang"]
    st["language"] = backend.kread("plasma-localerc", "Translations", "LANGUAGE", "") \
        if backend.which("kreadconfig6") else ""
    st["format"] = backend.kread("plasma-localerc", "Formats", "LANG", "") \
        if backend.which("kreadconfig6") else ""
    st["env_lang"] = env_lang
    return st


def set_timezone(zone):
    backend.out(["timedatectl", "set-timezone", zone], timeout=120)


def set_ntp(on):
    backend.out(["timedatectl", "set-ntp", "true" if on else "false"], timeout=120)


def set_time(text):
    backend.out(["timedatectl", "set-time", text], timeout=120)


def set_language(locale_name):
    lang = locale_name.split(".")[0]
    backend.kwrite("plasma-localerc", "Translations", "LANGUAGE", lang)


def set_format(locale_name):
    backend.kwrite("plasma-localerc", "Formats", "LANG", locale_name)


def now_in(zone):
    try:
        from zoneinfo import ZoneInfo
        return datetime.datetime.now(ZoneInfo(zone)) if zone else datetime.datetime.now()
    except Exception:  # noqa: BLE001 - unknown zone
        return datetime.datetime.now()


def format_time(dt, fmt):
    if fmt == "12":
        return dt.strftime("%I:%M %p").lstrip("0")
    if fmt == "24":
        return dt.strftime("%H:%M")
    return QLocale.system().toString(dt.time(), QLocale.FormatType.ShortFormat)


class TimeLanguagePage(Page):
    def __init__(self):
        super().__init__("Time & language")
        self.notice_bar()
        self.state = None
        self._filling = False
        self.lists_loaded = False

        card, v = self.card()
        self.clock = ui.heading("", 2.2, parent=card)
        v.addWidget(self.clock)
        self.date = ui.muted_label("", card)
        v.addWidget(self.date)

        self.section("Date & time")
        g = self.group()
        self.ntp = ToggleSwitch(name="Set time automatically")
        self.ntp.clicked.connect(lambda on: self.act(set_ntp, on))
        self.ntp_row = self.row(g, "Set time automatically", "", self.ntp,
                                icon=("chronometer", "clock"))
        self.manual = QDateTimeEdit()
        self.manual.setDisplayFormat("yyyy-MM-dd HH:mm")
        self.manual.setCalendarPopup(True)
        self.manual_btn = QPushButton("Change")
        self.manual_btn.clicked.connect(self.apply_manual)
        self.manual_row = self.row(g, "Set the date and time manually", "", self.manual,
                                   self.manual_btn, icon=("view-calendar", "office-calendar"))
        self.zone = QComboBox()
        self.zone.setEditable(True)
        self.zone.setInsertPolicy(QComboBox.InsertPolicy.NoInsert)
        self.zone.setMinimumWidth(260)
        self.zone.setMaxVisibleItems(20)
        comp = self.zone.completer()
        if comp is not None:
            comp.setFilterMode(Qt.MatchFlag.MatchContains)
            comp.setCompletionMode(QCompleter.CompletionMode.PopupCompletion)
        self.zone.activated.connect(self.choose_zone)
        self.row(g, "Time zone", "", self.zone, icon=("preferences-system-time", "clock"))
        self.clock_fmt = QComboBox()
        for key, label in CLOCK_FORMATS:
            self.clock_fmt.addItem(label, key)
        self.clock_fmt.activated.connect(self.choose_clock)
        self.clock_row = self.row(g, "Time format in the taskbar", "", self.clock_fmt,
                                  icon=("clock", "preferences-system-time"))

        self.section("Language & region")
        g = self.group()
        self.language = QComboBox()
        self.language.setMinimumWidth(260)
        self.language.activated.connect(lambda i: self.choose_locale(self.language, set_language))
        self.row(g, "Portals display language", "Settings and other apps appear in this "
                 "language", self.language, icon=("preferences-desktop-locale",
                                                  "applications-education-language"))
        self.region = QComboBox()
        self.region.setMinimumWidth(260)
        self.region.activated.connect(lambda i: self.choose_locale(self.region, set_format))
        self.row(g, "Regional format", "Dates, times, numbers and currency are formatted for "
                 "this region", self.region, icon=("preferences-desktop-locale", "globe"))
        self.finish()

        self.ticker = QTimer(self)
        self.ticker.timeout.connect(self.tick)
        self.ticker.start(1000)
        self.loaded = False

    def refresh(self):
        self.background(read_state, not self.lists_loaded, done=self.fill)

    def tick(self):
        st = self.state or {}
        dt = now_in(st.get("timezone"))
        self.clock.setText(format_time(dt, st.get("clock") or ""))
        self.date.setText(QLocale.system().toString(dt.date(), QLocale.FormatType.LongFormat) +
                          (f" · {st['timezone']}" if st.get("timezone") else ""))

    def fill(self, st):
        if "zones" not in st and self.state:
            st["zones"] = self.state.get("zones", [])
            st["locales"] = self.state.get("locales", [])
        self.state = st
        self._filling = True
        try:
            if st.get("error"):
                self.status(st["error"], error=True)
            else:
                self.status("")
            ntp = st.get("ntp")
            self.ntp.setEnabled(ntp is not None and st.get("can_ntp", True))
            self.ntp.setChecked(bool(ntp))
            self.ntp_row.set_desc("Synchronized with an internet time server" if ntp and
                                  st.get("synced") else "Waiting to synchronize" if ntp else
                                  "" if st.get("can_ntp") or ntp is None else
                                  "No time synchronization service is installed")
            self.manual_row.setVisible(ntp is False)
            self.manual.setDateTime(QDateTime.currentDateTime())
            zones = st.get("zones") or []
            if zones and self.zone.count() != len(zones):
                self.zone.clear()
                self.zone.addItems(zones)
                self.lists_loaded = True
            idx = self.zone.findText(st.get("timezone", ""))
            if idx < 0 and st.get("timezone"):
                self.zone.addItem(st["timezone"])
                idx = self.zone.count() - 1
            self.zone.setCurrentIndex(idx)
            self.zone.setEnabled(bool(zones) and not st.get("error"))
            fmt = st.get("clock")
            self.clock_fmt.setEnabled(fmt is not None)
            self.clock_fmt.setCurrentIndex(max(0, self.clock_fmt.findData(fmt or "")))
            self.clock_row.set_desc("" if fmt is not None else
                                    "Available while the Portals desktop is running")
            locales = [x for x in st.get("locales") or [] if "utf8" in x.lower().replace("-", "")]
            cur_lang = st.get("language") or st.get("env_lang") or st.get("system_lang")
            cur_fmt = st.get("format") or st.get("env_lang") or st.get("system_lang")
            for combo, cur in ((self.language, cur_lang), (self.region, cur_fmt)):
                combo.clear()
                names = list(locales)
                match = next((n for n in names if n.split(".")[0] == (cur or "").split(".")[0]),
                             None)
                if match is None and cur:
                    names.insert(0, cur)
                    match = cur
                for n in names:
                    combo.addItem(locale_label(n), n)
                combo.setCurrentIndex(max(0, combo.findData(match)))
                combo.setEnabled(len(names) > 1 and backend.which("kwriteconfig6") is not None)
        finally:
            self._filling = False
        self.tick()
        self.loaded = True

    def choose_zone(self, idx):
        zone = self.zone.itemText(idx)
        if zone and not self._filling and zone != (self.state or {}).get("timezone"):
            self.act(set_timezone, zone, ok=f"Time zone changed to {zone}.")

    def choose_clock(self, idx):
        if not self._filling:
            self.act(set_clock_format, self.clock_fmt.itemData(idx))

    def apply_manual(self):
        text = self.manual.dateTime().toString("yyyy-MM-dd HH:mm:00")
        self.act(set_time, text, ok="The date and time were changed.")

    def choose_locale(self, combo, setter):
        if self._filling:
            return
        name = combo.currentData()
        if name:
            self.act(setter, name, ok="Sign out and back in to use the new setting.")

