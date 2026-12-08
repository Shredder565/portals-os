"""Install Portals: the window that installs Portals from the live session.

Modelled on Windows 11 setup: one question per page, Back / Next at the bottom
right, the steps listed on the left. The work is done by portals.osinstall in
a worker thread; this file only collects the answers into a Plan.

v1 erases one whole disk (no dual boot, no manual partitioning).
"""
import glob
import locale as _locale
import os
import subprocess
import sys

from PySide6.QtCore import QSize, Qt, QThread, Signal
from PySide6.QtGui import QIcon, QPalette
from PySide6.QtWidgets import (QCheckBox, QComboBox, QFormLayout, QFrame, QHBoxLayout, QLabel,
                               QLineEdit, QListWidget, QListWidgetItem, QMainWindow,
                               QMessageBox, QPlainTextEdit, QProgressBar, QPushButton,
                               QSizePolicy, QStackedWidget, QToolButton, QVBoxLayout, QWidget)

from . import ui
from .osinstall import disks as D
from .osinstall import plan as P
from .osinstall.runner import InstallError, run_install

WARNING_TEXT = ("Portals is in early development and not meant to be used. "
                "Installing erases the chosen disk.")
LOGO_PATHS = ["/usr/share/portals/theme/start.svg",
              os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           "..", "..", "share", "theme", "start.svg")]

LANGUAGES = [  # (locale, name shown, default keyboard layout)
    ("en_US.UTF-8", "English (United States)", "us"),
    ("en_GB.UTF-8", "English (United Kingdom)", "gb"),
    ("de_DE.UTF-8", "Deutsch (Deutschland)", "de"),
    ("de_AT.UTF-8", "Deutsch (Österreich)", "at"),
    ("de_CH.UTF-8", "Deutsch (Schweiz)", "ch"),
    ("fr_FR.UTF-8", "Français (France)", "fr"),
    ("fr_CA.UTF-8", "Français (Canada)", "ca"),
    ("es_ES.UTF-8", "Español (España)", "es"),
    ("es_MX.UTF-8", "Español (México)", "latam"),
    ("it_IT.UTF-8", "Italiano", "it"),
    ("pt_BR.UTF-8", "Português (Brasil)", "br"),
    ("pt_PT.UTF-8", "Português (Portugal)", "pt"),
    ("nl_NL.UTF-8", "Nederlands", "us"),
    ("pl_PL.UTF-8", "Polski", "pl"),
    ("cs_CZ.UTF-8", "Čeština", "cz"),
    ("sv_SE.UTF-8", "Svenska", "se"),
    ("da_DK.UTF-8", "Dansk", "dk"),
    ("nb_NO.UTF-8", "Norsk bokmål", "no"),
    ("fi_FI.UTF-8", "Suomi", "fi"),
    ("tr_TR.UTF-8", "Türkçe", "tr"),
    ("ru_RU.UTF-8", "Русский", "ru"),
    ("uk_UA.UTF-8", "Українська", "ua"),
    ("ja_JP.UTF-8", "日本語", "jp"),
    ("zh_CN.UTF-8", "中文 (简体)", "cn"),
    ("ko_KR.UTF-8", "한국어", "kr"),
]

KEYBOARDS = [
    ("us", "English (US)"), ("gb", "English (UK)"), ("de", "German"), ("at", "German (Austria)"),
    ("ch", "Swiss"), ("fr", "French"), ("be", "Belgian"), ("ca", "Canadian (French)"),
    ("es", "Spanish"), ("latam", "Spanish (Latin American)"), ("it", "Italian"),
    ("br", "Portuguese (Brazil)"), ("pt", "Portuguese"), ("nl", "Dutch"), ("pl", "Polish"),
    ("cz", "Czech"), ("se", "Swedish"), ("dk", "Danish"), ("no", "Norwegian"),
    ("fi", "Finnish"), ("tr", "Turkish"), ("ru", "Russian"), ("ua", "Ukrainian"),
    ("jp", "Japanese"), ("cn", "Chinese"), ("kr", "Korean"),
]

STEP_NAMES = ["Welcome", "Language", "Time zone", "Disk", "Account", "Summary", "Install"]


# ---------------------------------------------------------------- helpers ---

def current_locale():
    lang = os.environ.get("LANG") or ""
    if not lang:
        try:
            lang = _locale.setlocale(_locale.LC_CTYPE, None) or ""
        except _locale.Error:
            lang = ""
    base = lang.split(".")[0]
    for loc, _name, _kb in LANGUAGES:
        if loc.split(".")[0] == base:
            return loc
    return "en_US.UTF-8"


def current_keyboard(path="/etc/default/keyboard"):
    try:
        with open(path) as f:
            for line in f:
                if line.startswith("XKBLAYOUT="):
                    val = line.split("=", 1)[1].strip().strip('"').split(",")[0]
                    if val:
                        return val
    except OSError:
        pass
    return None


def list_timezones(root="/usr/share/zoneinfo"):
    zones = set()
    try:
        import zoneinfo
        zones = set(zoneinfo.available_timezones())
    except Exception:  # noqa: BLE001
        zones = set()
    if not zones and os.path.isdir(root):
        for path in glob.glob(os.path.join(root, "*", "**"), recursive=True):
            if os.path.isfile(path):
                zones.add(os.path.relpath(path, root))
    out = sorted(z for z in zones if "/" in z and z.split("/")[0] in
                 ("Africa", "America", "Antarctica", "Asia", "Atlantic", "Australia",
                  "Europe", "Indian", "Pacific"))
    return out + ["Etc/UTC"]


def current_timezone():
    try:
        with open("/etc/timezone") as f:
            tz = f.read().strip()
            if tz:
                return tz
    except OSError:
        pass
    try:
        link = os.readlink("/etc/localtime")
        if "zoneinfo/" in link:
            return link.split("zoneinfo/", 1)[1]
    except OSError:
        pass
    return "Etc/UTC"


def disk_size(n):
    """Disk sizes the way the box says them (decimal): 500 GB, 2 TB."""
    n = float(n or 0)
    for unit in ("bytes", "KB", "MB", "GB", "TB"):
        if n < 1000 or unit == "TB":
            return f"{n:.0f} {unit}" if n >= 10 or unit == "bytes" else f"{n:.1f} {unit}"
        n /= 1000
    return ""


def logo_icon():
    for p in LOGO_PATHS:
        if os.path.isfile(p):
            icon = QIcon(p)
            if not icon.isNull():
                return icon
    return ui.themed_icon("portals", "system-software-install")


class WarningCard(ui._PaletteStyled, QFrame):
    """A tinted panel for warnings: red-ish ("danger") or amber ("caution")."""

    COLORS = {"danger": (196, 43, 28), "caution": (202, 129, 0)}

    def __init__(self, text, kind="danger", parent=None):
        super().__init__(parent)
        self.kind = kind
        self.setObjectName("portalsWarning")
        lay = QHBoxLayout(self)
        lay.setContentsMargins(16, 12, 16, 12)
        lay.setSpacing(12)
        pix = ui.themed_icon("dialog-warning", "emblem-important").pixmap(24, 24)
        if not pix.isNull():
            icon = QLabel()
            icon.setPixmap(pix)
            icon.setAlignment(Qt.AlignmentFlag.AlignTop)
            lay.addWidget(icon)
        self.label = QLabel(text)
        self.label.setWordWrap(True)
        self.label.setTextFormat(Qt.TextFormat.RichText)
        lay.addWidget(self.label, 1)
        self._restyle()

    def setText(self, text):
        self.label.setText(text)

    def _sheet(self):
        r, g, b = self.COLORS[self.kind]
        return ("QFrame#portalsWarning { background-color: rgba(%d,%d,%d,28);"
                " border: 1px solid rgba(%d,%d,%d,150); border-radius: 8px; }"
                % (r, g, b, r, g, b))


class ErrorLabel(ui._PaletteStyled, QLabel):
    def _sheet(self):
        return "color: #c42b1c;"


def error_label():
    lbl = ErrorLabel()
    lbl.setWordWrap(True)
    lbl._restyle()
    return lbl


# ------------------------------------------------------------------ pages ---

class Page(QWidget):
    title = ""
    subtitle = ""
    changed = Signal()

    def __init__(self):
        super().__init__()
        self.lay = QVBoxLayout(self)
        self.lay.setContentsMargins(40, 32, 40, 16)
        self.lay.setSpacing(12)
        if self.title:
            self.lay.addWidget(ui.heading(self.title, 1.7))
        if self.subtitle:
            self.lay.addWidget(ui.muted_label(self.subtitle))
            self.lay.addSpacing(8)

    def valid(self):
        return True

    def entered(self):
        """Called each time the page is shown."""


class WelcomePage(Page):
    def __init__(self, firmware):
        super().__init__()
        top = QHBoxLayout()
        logo = QLabel()
        logo.setPixmap(logo_icon().pixmap(QSize(88, 88)))
        logo.setFixedSize(96, 96)
        top.addWidget(logo, 0, Qt.AlignmentFlag.AlignTop)
        texts = QVBoxLayout()
        texts.setSpacing(6)
        texts.addWidget(ui.heading("Install Portals", 2.0))
        texts.addWidget(ui.muted_label("This puts Portals on this computer's disk, so it starts "
                                       "without the USB stick or DVD."))
        top.addLayout(texts, 1)
        top.setSpacing(20)
        self.lay.addLayout(top)
        self.lay.addSpacing(12)
        self.warning = WarningCard(f"<b>{WARNING_TEXT}</b>", "caution")
        self.lay.addWidget(self.warning)

        card = ui.Card()
        v = QVBoxLayout(card)
        v.setContentsMargins(18, 14, 18, 14)
        v.setSpacing(8)
        v.addWidget(ui.heading("Before you start", 1.1))
        for line in ("Portals uses one whole disk. Everything on that disk is erased.",
                     "Installing next to Windows or another system (dual boot) and choosing "
                     "partitions yourself are not available in this version.",
                     "Back up anything you want to keep. Plug in the power cable on a laptop.",
                     f"This computer started in {firmware_name(firmware)} mode; Portals "
                     "will start the same way."):
            lbl = QLabel("•  " + line)
            lbl.setWordWrap(True)
            v.addWidget(lbl)
        self.lay.addWidget(card)
        self.lay.addStretch(1)


def firmware_name(fw):
    return "UEFI" if fw == "uefi" else "BIOS (legacy)"


class LanguagePage(Page):
    title = "Language and keyboard"
    subtitle = "Choose the language of Portals and the layout of your keyboard."

    def __init__(self):
        super().__init__()
        card = ui.Card()
        form = QFormLayout(card)
        form.setContentsMargins(18, 16, 18, 16)
        form.setHorizontalSpacing(18)
        form.setVerticalSpacing(12)
        self.lang = QComboBox()
        for loc, name, kb in LANGUAGES:
            self.lang.addItem(name, (loc, kb))
        self.kb = QComboBox()
        for code, name in KEYBOARDS:
            self.kb.addItem(name, code)
        for c in (self.lang, self.kb):
            c.setMinimumWidth(320)
            c.setMaxVisibleItems(14)
        form.addRow("Language", self.lang)
        form.addRow("Keyboard layout", self.kb)
        self.test = QLineEdit()
        self.test.setPlaceholderText("Type here to try your keyboard")
        form.addRow("", self.test)
        self.lay.addWidget(card)
        note = ui.muted_label("The keyboard layout is used by the installed system. "
                              "More languages and layouts can be added later in System Settings.")
        self.lay.addWidget(note)
        self.lay.addStretch(1)

        self._kb_touched = False
        loc = current_locale()
        self.lang.setCurrentIndex(max(0, [x[0] for x in LANGUAGES].index(loc)))
        kb = current_keyboard() or dict((x[0], x[2]) for x in LANGUAGES)[loc]
        self.set_keyboard(kb)
        self.lang.currentIndexChanged.connect(self._lang_changed)
        self.kb.activated.connect(self._kb_activated)

    def set_keyboard(self, code):
        i = self.kb.findData(code)
        if i < 0:
            self.kb.addItem(code, code)
            i = self.kb.count() - 1
        self.kb.setCurrentIndex(i)

    def _kb_activated(self, _i):
        self._kb_touched = True

    def _lang_changed(self, _i):
        if not self._kb_touched:
            self.set_keyboard(self.lang.currentData()[1])

    def locale(self):
        return self.lang.currentData()[0]

    def keyboard(self):
        return self.kb.currentData()


class TimezonePage(Page):
    title = "Time zone"
    subtitle = "Where are you? This sets the clock."

    def __init__(self, zones=None):
        super().__init__()
        self.search = QLineEdit()
        self.search.setPlaceholderText("Search for a city or region")
        self.search.setClearButtonEnabled(True)
        self.lay.addWidget(self.search)
        self.list = QListWidget()
        self.list.setUniformItemSizes(True)
        for z in zones if zones is not None else list_timezones():
            it = QListWidgetItem(z.replace("_", " ").replace("/", "  /  "))
            it.setData(Qt.ItemDataRole.UserRole, z)
            self.list.addItem(it)
        self.lay.addWidget(self.list, 1)
        self.chosen = ui.muted_label()
        self.lay.addWidget(self.chosen)
        self.search.textChanged.connect(self._filter)
        self.list.currentItemChanged.connect(self._picked)
        self.select(current_timezone())

    def select(self, tz):
        for i in range(self.list.count()):
            it = self.list.item(i)
            if it.data(Qt.ItemDataRole.UserRole) == tz:
                self.list.setCurrentItem(it)
                self.list.scrollToItem(it, QListWidget.ScrollHint.PositionAtCenter)
                return True
        if tz != "Etc/UTC":
            return self.select("Etc/UTC")
        return False

    def _filter(self, text):
        words = text.casefold().replace("/", " ").split()
        first = None
        for i in range(self.list.count()):
            it = self.list.item(i)
            hay = it.data(Qt.ItemDataRole.UserRole).casefold().replace("_", " ")
            hide = not all(w in hay for w in words)
            it.setHidden(hide)
            if not hide and first is None:
                first = it
        cur = self.list.currentItem()
        if (cur is None or cur.isHidden()) and first is not None:
            self.list.setCurrentItem(first)

    def _picked(self, cur, _prev):
        self.chosen.setText(f"Selected: {self.timezone()}" if cur else "No time zone selected")
        self.changed.emit()

    def timezone(self):
        it = self.list.currentItem()
        return it.data(Qt.ItemDataRole.UserRole) if it and not it.isHidden() else None

    def valid(self):
        return bool(self.timezone())


class DiskPage(Page):
    title = "Where do you want to install Portals?"
    subtitle = "Choose a disk. Portals uses all of it."

    def __init__(self, firmware, disk_provider):
        super().__init__()
        self.firmware = firmware
        self.disk_provider = disk_provider
        self.disks = []
        row = QHBoxLayout()
        self.fw_label = ui.muted_label(f"This computer starts in {firmware_name(firmware)} mode.")
        row.addWidget(self.fw_label, 1)
        self.refresh_btn = QPushButton(ui.themed_icon("view-refresh", "reload"), "Refresh")
        self.refresh_btn.clicked.connect(self.refresh)
        row.addWidget(self.refresh_btn)
        self.lay.addLayout(row)

        self.list = QListWidget()
        self.list.setIconSize(QSize(32, 32))
        self.list.setSpacing(2)
        self.list.setMinimumHeight(150)
        self.list.currentItemChanged.connect(self._picked)
        self.lay.addWidget(self.list, 1)
        self.empty = ui.muted_label("")
        self.empty.hide()
        self.lay.addWidget(self.empty)

        self.warning = WarningCard("")
        self.lay.addWidget(self.warning)
        self.confirm = QCheckBox()
        self.confirm.toggled.connect(lambda _c: self.changed.emit())
        self.lay.addWidget(self.confirm)
        self._update_texts()

    def entered(self):
        if not self.disks:
            self.refresh()

    def refresh(self):
        self.list.clear()
        try:
            self.disks = list(self.disk_provider())
            err = ""
        except Exception as e:  # noqa: BLE001 - shown to the user
            self.disks, err = [], str(e)
        for d in self.disks:
            text = f"{d.label}\n{d.path}  ·  {disk_size(d.size)}"
            if d.removable or d.tran == "usb":
                text += "  ·  removable"
            if not d.usable:
                text += f"  ·  cannot be used: {d.reason}"
            icon = ui.themed_icon("drive-removable-media" if d.removable or d.tran == "usb"
                                  else "drive-harddisk", "drive-harddisk")
            it = QListWidgetItem(icon, text)
            it.setData(Qt.ItemDataRole.UserRole, d.path)
            it.setSizeHint(QSize(0, 54))
            if not d.usable:
                it.setFlags(it.flags() & ~(Qt.ItemFlag.ItemIsEnabled | Qt.ItemFlag.ItemIsSelectable))
            self.list.addItem(it)
        usable = [i for i in range(self.list.count())
                  if self.list.item(i).flags() & Qt.ItemFlag.ItemIsEnabled]
        if err:
            self.empty.setText(f"Could not list the disks: {err}")
        elif not self.disks:
            self.empty.setText("No disk was found that Portals can be installed on. "
                               "(The USB stick or DVD Portals is running from is not shown.)")
        else:
            self.empty.setText("The USB stick or DVD Portals is running from is not shown.")
        self.empty.show()
        if len(usable) == 1:
            self.list.setCurrentRow(usable[0])
        self._update_texts()
        self.changed.emit()

    def disk(self):
        it = self.list.currentItem()
        if it is None or not (it.flags() & Qt.ItemFlag.ItemIsEnabled):
            return None
        path = it.data(Qt.ItemDataRole.UserRole)
        return next((d for d in self.disks if d.path == path), None)

    def _picked(self, _cur, _prev):
        self.confirm.setChecked(False)
        self._update_texts()
        self.changed.emit()

    def _update_texts(self):
        d = self.disk()
        name = f"{d.label} ({d.path}, {disk_size(d.size)})" if d else "the selected disk"
        self.warning.setText(
            f"<b>Everything on {name} will be erased</b>: all files, programs and any other "
            "operating system on it. Portals cannot be installed next to another system "
            "(dual boot) in this version.")
        self.confirm.setText(f"I understand that everything on {d.path if d else 'the disk'} "
                             "will be erased")
        self.confirm.setEnabled(d is not None)

    def valid(self):
        return self.disk() is not None and self.confirm.isChecked()


class AccountPage(Page):
    title = "Create your account"
    subtitle = "This is the account you sign in with. It can install updates and programs."

    def __init__(self):
        super().__init__()
        card = ui.Card()
        form = QFormLayout(card)
        form.setContentsMargins(18, 16, 18, 16)
        form.setHorizontalSpacing(18)
        form.setVerticalSpacing(10)
        self.name = QLineEdit()
        self.name.setPlaceholderText("e.g. Alex Smith")
        self.user = QLineEdit()
        self.pw = QLineEdit()
        self.pw2 = QLineEdit()
        for w in (self.pw, self.pw2):
            w.setEchoMode(QLineEdit.EchoMode.Password)
        self.show_pw = QCheckBox("Show password")
        self.no_pw = QCheckBox("No password (test machines only)")
        self.no_pw_note = ui.muted_label("Anyone can sign in and run commands as administrator "
                                         "without a password. Only use this on test machines.")
        self.no_pw_note.hide()
        self.host = QLineEdit()
        self.autologin = QCheckBox("Sign in automatically")
        for w in (self.name, self.user, self.pw, self.pw2, self.host):
            w.setMinimumWidth(320)
        form.addRow("Your name", self.name)
        form.addRow("User name", self.user)
        form.addRow("Password", self.pw)
        form.addRow("Confirm password", self.pw2)
        form.addRow("", self.show_pw)
        form.addRow("", self.no_pw)
        form.addRow("", self.no_pw_note)
        form.addRow("Computer name", self.host)
        form.addRow("", self.autologin)
        self.lay.addWidget(card)
        self.error = error_label()
        self.lay.addWidget(self.error)
        self.lay.addStretch(1)

        self._user_touched = self._host_touched = self._edited = False
        self.host.setText("portals-pc")
        self.name.textEdited.connect(self._name_edited)
        self.user.textEdited.connect(self._user_edited)
        self.host.textEdited.connect(self._host_edited)
        for w in (self.pw, self.pw2):
            w.textEdited.connect(self._any_edit)
        self.show_pw.toggled.connect(self._show)
        self.no_pw.toggled.connect(self._no_pw)
        self.autologin.toggled.connect(self._any_edit)

    def _any_edit(self, *_a):
        self._edited = True
        self._validate()

    def _name_edited(self, text):
        if not self._user_touched:
            self.user.setText(P.derive_username(text))
            if not self._host_touched:
                self.host.setText(P.derive_hostname(self.user.text()))
        self._any_edit()

    def _user_edited(self, text):
        self._user_touched = bool(text)
        if not self._host_touched:
            self.host.setText(P.derive_hostname(text))
        self._any_edit()

    def _host_edited(self, text):
        self._host_touched = bool(text)
        self._any_edit()

    def _show(self, on):
        mode = QLineEdit.EchoMode.Normal if on else QLineEdit.EchoMode.Password
        self.pw.setEchoMode(mode)
        self.pw2.setEchoMode(mode)

    def _no_pw(self, on):
        if on:
            self.pw.clear()
            self.pw2.clear()
        for w in (self.pw, self.pw2, self.show_pw):
            w.setEnabled(not on)
        self.no_pw_note.setVisible(on)
        self._any_edit()

    def problems(self):
        probe = P.Plan(disk="/dev/null", full_name=self.name.text().strip(),
                       username=self.user.text().strip(), hostname=self.host.text().strip(),
                       password=self.pw.text(), no_password=self.no_pw.isChecked())
        out = probe.problems()
        if not self.no_pw.isChecked() and self.pw.text() and self.pw.text() != self.pw2.text():
            out.append("The passwords do not match.")
        return out

    def _validate(self):
        probs = self.problems()
        self.error.setText(probs[0] if probs and self._edited else "")
        self.changed.emit()

    def valid(self):
        return not self.problems()


class SummaryPage(Page):
    title = "Ready to install"
    subtitle = "Check your choices. Select Install to start; this cannot be undone."

    def __init__(self):
        super().__init__()
        card = ui.Card()
        self.form = QFormLayout(card)
        self.form.setContentsMargins(18, 16, 18, 16)
        self.form.setHorizontalSpacing(24)
        self.form.setVerticalSpacing(8)
        self.lay.addWidget(card)
        self.warning = WarningCard("")
        self.lay.addWidget(self.warning)
        self.lay.addStretch(1)

    def show_plan(self, plan, disk_label, lang_name, kb_name):
        while self.form.rowCount():
            self.form.removeRow(0)
        rows = [("Disk (will be erased)", f"{disk_label}"),
                ("Boot mode", firmware_name(plan.firmware)),
                ("Language", lang_name), ("Keyboard", kb_name),
                ("Time zone", plan.timezone),
                ("Name", plan.full_name or "—"), ("User name", plan.username),
                ("Password", "None (test machine; administrator without password)"
                 if plan.no_password else "Set"),
                ("Sign in automatically", "Yes" if plan.autologin else "No"),
                ("Computer name", plan.hostname)]
        for k, val in rows:
            lbl = QLabel(val)
            lbl.setWordWrap(True)
            self.form.addRow(ui.muted_label(k), lbl)
        self.warning.setText(f"<b>Everything on {disk_label} will be erased.</b> "
                             "Portals is in early development and not meant to be used.")


class InstallingPage(Page):
    title = "Installing Portals"

    def __init__(self):
        super().__init__()
        self.lay.setContentsMargins(40, 32, 40, 28)
        self.sub = ui.muted_label("This takes a few minutes. Keep the computer on.")
        self.lay.addWidget(self.sub)
        self.lay.addSpacing(16)
        self.step = QLabel("Starting…")
        self.lay.addWidget(self.step)
        self.bar = QProgressBar()
        self.bar.setRange(0, 1000)
        self.bar.setTextVisible(False)
        self.bar.setFixedHeight(10)
        self.lay.addWidget(self.bar)
        self.pct = ui.muted_label("0 %")
        self.lay.addWidget(self.pct)

        self.fail = WarningCard("")
        self.fail.hide()
        self.lay.addWidget(self.fail)
        fail_btns = QHBoxLayout()
        fail_btns.addStretch(1)
        self.show_log_btn = QPushButton(ui.themed_icon("text-x-log", "document-open"), "Show log")
        self.close_btn = QPushButton("Close")
        fail_btns.addWidget(self.show_log_btn)
        fail_btns.addWidget(self.close_btn)
        self.fail_btns = QWidget()
        self.fail_btns.setLayout(fail_btns)
        fail_btns.setContentsMargins(0, 0, 0, 0)
        self.fail_btns.hide()
        self.lay.addWidget(self.fail_btns)

        self.details_btn = QToolButton()
        self.details_btn.setText("Show details")
        self.details_btn.setCheckable(True)
        self.details_btn.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonTextBesideIcon)
        self.details_btn.setArrowType(Qt.ArrowType.RightArrow)
        self.details_btn.setAutoRaise(True)
        self.details_btn.toggled.connect(self.show_details)
        self.lay.addWidget(self.details_btn, 0, Qt.AlignmentFlag.AlignLeft)
        self.log = QPlainTextEdit()
        self.log.setReadOnly(True)
        self.log.setMaximumBlockCount(5000)
        self.log.setLineWrapMode(QPlainTextEdit.LineWrapMode.NoWrap)
        f = self.log.font()
        f.setFamily("monospace")
        f.setStyleHint(f.StyleHint.Monospace)
        self.log.setFont(f)
        self.log.hide()
        self.lay.addWidget(self.log, 1)
        self.spacer = QWidget()
        self.spacer.setSizePolicy(QSizePolicy.Policy.Preferred, QSizePolicy.Policy.Expanding)
        self.lay.addWidget(self.spacer, 1)

    def show_details(self, on):
        self.details_btn.setChecked(on)
        self.details_btn.setText("Hide details" if on else "Show details")
        self.details_btn.setArrowType(Qt.ArrowType.DownArrow if on else Qt.ArrowType.RightArrow)
        self.log.setVisible(on)
        self.spacer.setVisible(not on)

    def set_progress(self, frac, title):
        self.bar.setValue(int(frac * 1000))
        self.step.setText(title + "…" if title and title != "Done" else title)
        self.pct.setText(f"{int(frac * 100)} %")

    def add_log(self, line):
        self.log.appendPlainText(line)

    def set_failed(self, text):
        self.sub.setText("Portals was not installed. Nothing else on this computer was changed "
                         "except the chosen disk.")
        self.step.setText("Stopped at: " + self.step.text().rstrip("…"))
        self.fail.setText(text)
        self.fail.show()
        self.fail_btns.show()


class DonePage(Page):
    def __init__(self):
        super().__init__()
        self.lay.addStretch(1)
        logo = QLabel()
        logo.setPixmap(logo_icon().pixmap(QSize(80, 80)))
        logo.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.lay.addWidget(logo)
        h = ui.heading("Portals is installed", 1.9)
        h.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.lay.addWidget(h)
        sub = ui.muted_label("Restart the computer and remove the USB stick or DVD when the "
                             "screen goes dark. Portals then starts from the disk.")
        sub.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.lay.addWidget(sub)
        self.lay.addSpacing(16)
        row = QHBoxLayout()
        row.addStretch(1)
        self.close_btn = QPushButton("Keep trying Portals")
        self.restart_btn = ui.primary_button("Restart now")
        h = max(self.restart_btn.sizeHint().height(), self.close_btn.sizeHint().height(), 34)
        for b in (self.close_btn, self.restart_btn):
            b.setMinimumSize(160, h)
        row.addWidget(self.close_btn)
        row.addWidget(self.restart_btn)
        row.addStretch(1)
        self.lay.addLayout(row)
        self.lay.addStretch(2)


# ----------------------------------------------------------------- worker ---

class InstallThread(QThread):
    progress = Signal(float, str)
    log_line = Signal(str)
    failed = Signal(str)
    succeeded = Signal()

    def __init__(self, plan, run_fn):
        super().__init__()
        self.plan, self.run_fn = plan, run_fn

    def run(self):
        try:
            self.run_fn(self.plan, on_progress=lambda f, t: self.progress.emit(float(f), t),
                        on_log=self.log_line.emit)
        except InstallError as e:
            self.failed.emit(f"<b>Step {e.step_no}, “{e.step_title}”, failed.</b><br>"
                             f"{_html(e.message)}")
        except Exception as e:  # noqa: BLE001 - shown to the user
            self.failed.emit(f"<b>The installation failed.</b><br>{_html(str(e) or repr(e))}")
        else:
            self.succeeded.emit()


def _html(text):
    return (text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
            .replace("\n", "<br>"))


# ----------------------------------------------------------------- window ---

class StepList(QWidget):
    """The steps on the left: done ones ticked, the current one highlighted."""

    def __init__(self):
        super().__init__()
        v = QVBoxLayout(self)
        v.setContentsMargins(0, 0, 0, 0)
        v.setSpacing(4)
        self.labels = []
        for name in STEP_NAMES:
            lbl = QLabel()
            lbl.setTextFormat(Qt.TextFormat.RichText)
            lbl.setMinimumHeight(30)
            v.addWidget(lbl)
            self.labels.append((name, lbl))
        v.addStretch(1)
        self.set_current(0)

    def set_current(self, idx):
        pal = ui.app_palette()
        hi = pal.color(QPalette.ColorRole.Highlight).name()
        muted = ui.css_color(ui.muted_color())
        for i, (name, lbl) in enumerate(self.labels):
            if i < idx:
                lbl.setText(f"<span style='color:{hi}'>✓</span>&nbsp;&nbsp;{name}")
            elif i == idx:
                lbl.setText(f"<span style='color:{hi}'>●</span>&nbsp;&nbsp;<b>{name}</b>")
            else:
                lbl.setText(f"<span style='color:{muted}'>○&nbsp;&nbsp;{name}</span>")


class InstallerWindow(QMainWindow):
    def __init__(self, disk_provider=None, run_fn=None, firmware=None, reboot_fn=None,
                 zones=None, source=None):
        super().__init__()
        self.setWindowTitle("Install Portals")
        self.setWindowIcon(logo_icon())
        self.resize(1000, 700)
        self.firmware = firmware or P.detect_firmware()
        self.run_fn = run_fn or run_install
        self.reboot_fn = reboot_fn or (lambda: subprocess.Popen(["systemctl", "reboot"]))
        self.source = source or P.detect_source()
        self.thread = None
        self.installing = False

        central = QWidget()
        self.setCentralWidget(central)
        h = QHBoxLayout(central)
        h.setContentsMargins(0, 0, 0, 0)
        h.setSpacing(0)

        side = QWidget()
        side.setFixedWidth(220)
        sv = QVBoxLayout(side)
        sv.setContentsMargins(24, 28, 12, 20)
        sv.setSpacing(16)
        brand = QHBoxLayout()
        icon = QLabel()
        icon.setPixmap(logo_icon().pixmap(QSize(28, 28)))
        brand.addWidget(icon)
        brand.addWidget(ui.heading("Portals", 1.25))
        brand.addStretch(1)
        sv.addLayout(brand)
        sv.addSpacing(8)
        self.steps = StepList()
        sv.addWidget(self.steps, 1)
        sv.addWidget(ui.muted_label("Early development\nbuild"))
        h.addWidget(side)

        line = QFrame()
        line.setFrameShape(QFrame.Shape.VLine)
        line.setFrameShadow(QFrame.Shadow.Sunken)
        h.addWidget(line)

        right = QVBoxLayout()
        right.setContentsMargins(0, 0, 0, 0)
        right.setSpacing(0)
        self.stack = QStackedWidget()
        right.addWidget(self.stack, 1)
        bar = QHBoxLayout()
        bar.setContentsMargins(40, 12, 40, 24)
        bar.addStretch(1)
        self.back_btn = QPushButton("Back")
        self.next_btn = ui.primary_button("Next")
        bh = max(self.back_btn.sizeHint().height(), self.next_btn.sizeHint().height(), 32)
        for b in (self.back_btn, self.next_btn):
            b.setMinimumSize(110, bh)
        bar.addWidget(self.back_btn)
        bar.addWidget(self.next_btn)
        self.bar = QWidget()
        self.bar.setLayout(bar)
        right.addWidget(self.bar)
        h.addLayout(right, 1)

        self.welcome = WelcomePage(self.firmware)
        self.language = LanguagePage()
        self.timezone = TimezonePage(zones)
        self.disk = DiskPage(self.firmware, disk_provider or D.list_disks)
        self.account = AccountPage()
        self.summary = SummaryPage()
        self.installing_page = InstallingPage()
        self.done = DonePage()
        self.pages = [self.welcome, self.language, self.timezone, self.disk, self.account,
                      self.summary, self.installing_page, self.done]
        for p in self.pages:
            self.stack.addWidget(p)
            p.changed.connect(self._update_buttons)

        self.back_btn.clicked.connect(self.back)
        self.next_btn.clicked.connect(self.next)
        self.installing_page.show_log_btn.clicked.connect(self.show_log)
        self.installing_page.close_btn.clicked.connect(self.close)
        self.done.restart_btn.clicked.connect(self.restart)
        self.done.close_btn.clicked.connect(self.close)
        self.go(0)

    # ---------------------------------------------------------- navigation --
    def index(self):
        return self.stack.currentIndex()

    def go(self, idx):
        self.stack.setCurrentIndex(idx)
        page = self.pages[idx]
        page.entered()
        if page is self.summary:
            self.summary.show_plan(self.plan(), self._disk_label(),
                                   self.language.lang.currentText(),
                                   self.language.kb.currentText())
        self.steps.set_current(min(idx, len(STEP_NAMES) - 1) if page is not self.done
                               else len(STEP_NAMES))
        self.bar.setVisible(idx < self.pages.index(self.installing_page))
        self.back_btn.setVisible(idx > 0)
        self.next_btn.setText("Install" if page is self.summary else "Next")
        self._update_buttons()

    def _update_buttons(self):
        page = self.pages[self.index()]
        self.next_btn.setEnabled(page.valid())

    def back(self):
        if self.index() > 0:
            self.go(self.index() - 1)

    def next(self):
        page = self.pages[self.index()]
        if not page.valid():
            return
        if page is self.summary:
            self.start_install()
            return
        self.go(self.index() + 1)

    def _disk_label(self):
        d = self.disk.disk()
        return f"{d.label}, {d.path}, {disk_size(d.size)}" if d else "?"

    # -------------------------------------------------------------- install --
    def plan(self):
        d = self.disk.disk()
        a = self.account
        return P.Plan(disk=d.path if d else "", firmware=self.firmware,
                      timezone=self.timezone.timezone() or "Etc/UTC",
                      locale=self.language.locale(), keyboard=self.language.keyboard(),
                      hostname=a.host.text().strip(), full_name=a.name.text().strip(),
                      username=a.user.text().strip(),
                      password="" if a.no_pw.isChecked() else a.pw.text(),
                      no_password=a.no_pw.isChecked(), autologin=a.autologin.isChecked(),
                      source=self.source)

    def start_install(self):
        plan = self.plan()
        probs = plan.problems()
        if probs:
            QMessageBox.warning(self, "Install Portals", "\n".join(probs))
            return
        self.go(self.pages.index(self.installing_page))
        self.installing = True
        self.thread = InstallThread(plan, self.run_fn)
        self.thread.progress.connect(self.installing_page.set_progress)
        self.thread.log_line.connect(self.installing_page.add_log)
        self.thread.failed.connect(self._failed)
        self.thread.succeeded.connect(self._succeeded)
        self.thread.start()

    def _failed(self, text):
        self.installing = False
        self.installing_page.set_failed(
            text + f"<br><br>The full log is in {_html(self.plan().log_path)}.")
        self.installing_page.show_details(True)

    def _succeeded(self):
        self.installing = False
        self.go(self.pages.index(self.done))

    def show_log(self):
        """Show the whole log file (the details box only has what was streamed)."""
        path = self.plan().log_path
        try:
            with open(path, errors="replace") as f:
                text = f.read()
        except OSError:
            text = None
        if text:
            self.installing_page.log.setPlainText(text)
            sb = self.installing_page.log.verticalScrollBar()
            sb.setValue(sb.maximum())
        self.installing_page.show_details(True)

    def restart(self):
        try:
            self.reboot_fn()
        except Exception as e:  # noqa: BLE001
            QMessageBox.warning(self, "Install Portals", f"Could not restart: {e}")

    def closeEvent(self, ev):
        if self.installing:
            QMessageBox.information(self, "Install Portals",
                                    "Portals is being installed. Please wait until it is done.")
            ev.ignore()
            return
        super().closeEvent(ev)


# ------------------------------------------------------------------- main ---

PASS_ENV = ("DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "XDG_SESSION_TYPE",
            "XDG_CURRENT_DESKTOP", "KDE_FULL_SESSION", "KDE_SESSION_VERSION",
            "QT_QPA_PLATFORMTHEME", "QT_QPA_PLATFORM", "LANG", "LANGUAGE")


def relaunch_as_root():
    """Run this window again as root through pkexec (which drops the
    environment, so the display variables are passed explicitly)."""
    lib = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    env = [f"{k}={os.environ[k]}" for k in PASS_ENV if os.environ.get(k)]
    env.append(f"PYTHONPATH={lib}")
    argv = ["pkexec", "env", *env, sys.executable, "-m", "portals.installer_ui"]
    try:
        return subprocess.call(argv)
    except OSError as e:
        print(f"Install Portals needs administrator rights and pkexec failed: {e}",
              file=sys.stderr)
        return 1


def main(argv=None):
    """Open the Install Portals window. argv: extra arguments (unused for now)."""
    argv = list(argv if argv is not None else sys.argv[1:])
    if os.geteuid() != 0 and not os.environ.get("PORTALS_INSTALLER_NO_ROOT"):
        return relaunch_as_root()
    app = ui.make_app(["portals-os-install", *argv], "Install Portals", "portals-os-install",
                      "portals", "system-software-install")
    win = InstallerWindow()
    win.show()
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
