"""Dimensions: the browser window (BrowserForm.cs on Windows): a Windows 11 style
tab strip and toolbar in the Portals Autumn colours, one QWebEngineView per
tab, the HTTPS upgrade, the Shields and Downloads panels."""
import os
import time

from PySide6.QtCore import QEvent, QPoint, QSize, Qt, QTimer, QUrl, Signal
from PySide6.QtGui import QAction, QColor, QDesktopServices, QKeySequence, QPalette
from PySide6.QtWidgets import (QApplication, QFrame, QHBoxLayout, QLabel, QLineEdit, QMainWindow,
                               QMenu, QMessageBox, QProgressBar, QPushButton, QSizePolicy,
                               QStackedWidget, QTabBar, QToolButton, QVBoxLayout, QWidget)
from PySide6.QtWebEngineCore import QWebEngineLoadingInfo, QWebEngineNewWindowRequest, QWebEnginePage
from PySide6.QtWebEngineWidgets import QWebEngineView

from .. import core, ui
from . import extensions as ext_mod
from . import icons, logic
from .engine import BlockInterceptor

LS = QWebEnginePage.LifecycleState

# ------------------------------------------------------------------ colours ---

LIGHT = {
    "strip": "#e9d7c0", "bar": "#f6eee3", "field": "#fffaf3", "field_border": "#dcc6a8",
    "fg": "#3b2717", "muted": "#7a5c43", "accent": "#e8731a", "accent_fg": "#ffffff",
    "page": "#fffaf3", "card": "#fffaf3", "card_border": "#e2cdb1",
}
DARK = {
    "strip": "#1f150e", "bar": "#2b1d14", "field": "#22170f", "field_border": "#4a3322",
    "fg": "#f3e6d6", "muted": "#b79c82", "accent": "#f28c38", "accent_fg": "#1e140c",
    "page": "#22170f", "card": "#2b1d14", "card_border": "#4a3322",
}


def theme_for(private=False):
    if private:
        return DARK
    win = QApplication.palette().color(QPalette.ColorRole.Window)
    return DARK if win.lightness() < 128 else LIGHT


# ------------------------------------------- dialogs (tests replace these) ---

def ask_insecure(parent, host, filename=""):
    """A page, or with `filename` a file, whose server has no HTTPS."""
    if filename:
        box = QMessageBox(parent)
        box.setIcon(QMessageBox.Icon.Warning)
        box.setWindowTitle(logic.APP_NAME)
        box.setText(f"Download {filename} without encryption?")
        box.setInformativeText(f"{host} offers this file only over an unencrypted connection, so somebody on the way could have "
                               "changed it. Download it only if you trust this site and your network.")
        yes = box.addButton("Download anyway", QMessageBox.ButtonRole.AcceptRole)
        no = box.addButton("Cancel", QMessageBox.ButtonRole.RejectRole)
        box.setDefaultButton(no)
        box.exec()
        return box.clickedButton() is yes
    box = QMessageBox(parent)
    box.setIcon(QMessageBox.Icon.Warning)
    box.setWindowTitle(logic.APP_NAME)
    box.setText(f"{host} could not be loaded over a secure connection (HTTPS).\n\n"
                "Load it over insecure HTTP instead?")
    yes = box.addButton("Load insecure page", QMessageBox.ButtonRole.AcceptRole)
    no = box.addButton("Cancel", QMessageBox.ButtonRole.RejectRole)
    box.setDefaultButton(no)
    box.exec()
    return box.clickedButton() is yes


PERMISSION_TEXT = {
    "MediaAudioCapture": "use your microphone",
    "MediaVideoCapture": "use your camera",
    "MediaAudioVideoCapture": "use your camera and microphone",
    "DesktopVideoCapture": "share your screen",
    "DesktopAudioVideoCapture": "share your screen and its sound",
    "MouseLock": "hide and lock your mouse pointer",
    "Geolocation": "know your location",
    "ClipboardReadWrite": "read and change your clipboard",
    "LocalFontsAccess": "see the fonts installed on this computer",
}


def ask_install(parent, name):
    box = QMessageBox(parent)
    box.setIcon(QMessageBox.Icon.Question)
    box.setWindowTitle(logic.APP_NAME)
    box.setText(f"Install {name} with Portals?")
    box.setInformativeText("It is a Windows program. Install only programs from people you trust.")
    yes = box.addButton("Install", QMessageBox.ButtonRole.AcceptRole)
    box.addButton("Cancel", QMessageBox.ButtonRole.RejectRole)
    box.setDefaultButton(yes)
    box.exec()
    return box.clickedButton() is yes


def ask_permission(parent, host, what):
    box = QMessageBox(parent)
    box.setIcon(QMessageBox.Icon.Question)
    box.setWindowTitle(logic.APP_NAME)
    box.setText(f"Allow {host} to {what}?")
    allow = box.addButton("Allow", QMessageBox.ButtonRole.AcceptRole)
    block = box.addButton("Block", QMessageBox.ButtonRole.RejectRole)
    box.setDefaultButton(block)
    box.exec()
    return box.clickedButton() is allow


# --------------------------------------------------------------------- page ---

class Page(QWebEnginePage):
    def __init__(self, profile, tab, parent=None):
        super().__init__(profile, parent)
        self.tab = tab

    def acceptNavigationRequest(self, url, nav_type, is_main_frame):
        if is_main_frame:
            return self.tab.navigation_starting(url, nav_type)
        return True

    def createWindow(self, _type):
        return None          # new windows go through newWindowRequested only

    def javaScriptConsoleMessage(self, level, message, line, source):
        if ext_mod.GUARD_MESSAGE in message:
            return           # a content script skipping a page it isn't for
        if os.environ.get("DIMENSIONS_JS_CONSOLE"):
            super().javaScriptConsoleMessage(level, message, line, source)


class Tab:
    """One tab: its view and page, the blocked count of the current page and
    the HTTPS-upgrade bookkeeping."""

    def __init__(self, win, profile):
        self.win = win
        self.browser = win.browser
        self.view = QWebEngineView(win.stack)
        self.page = Page(profile, self, self.view)
        self.view.setPage(self.page)
        self.page.setBackgroundColor(QColor(win.theme["page"]))
        self.interceptor = BlockInterceptor(self.browser, self._blocked, self.page)
        self.page.setUrlRequestInterceptor(self.interceptor)
        self.bridge = self.browser.make_bridge(self.page)
        self.top_host = ""
        self.blocked = 0
        self.blocked_hosts = {}
        self.popups_blocked = 0
        self.upgraded_from = None       # the http:// address we replaced
        self.upgrade_to = None          # ... by this https:// one
        self.hidden_since = None
        self.loading = False
        self.crashed = False

    # ---------------------------------------------------------- navigation ---
    def navigation_starting(self, url, nav_type):
        s = url.toString()
        target = logic.upgrade_target(s, self.browser.http_allowed)
        if nav_type == QWebEnginePage.NavigationType.NavigationTypeFormSubmitted:
            target = None       # loading it again would drop the form's data
        if target is not None:
            if (nav_type == QWebEnginePage.NavigationType.NavigationTypeRedirect
                    and self.upgrade_to and logic.host_of(self.upgrade_to) == url.host().lower()):
                # the https site sends us back to http: don't loop, ask
                self.upgrade_to = None
                QTimer.singleShot(0, lambda: self.win.offer_insecure(self, s))
                return False
            self.upgraded_from = s
            self.upgrade_to = target
            QTimer.singleShot(0, lambda: self.load(target))
            return False
        self.top_host = url.host().lower()
        self.blocked = 0
        self.blocked_hosts = {}
        self.win.tab_changed(self)
        return True

    def load(self, url):
        q = QUrl(url) if isinstance(url, str) else url
        if not q.isValid() or q.scheme() == "":
            q = QUrl(logic.search_url(url if isinstance(url, str) else q.toString()))
        self.page.load(q)

    def loading_changed(self, info):
        st = info.status()
        self.loading = st == QWebEngineLoadingInfo.LoadStatus.LoadStartedStatus
        u = info.url()
        if (self.upgrade_to and u.scheme() == "https"
                and u.host().lower() == logic.host_of(self.upgrade_to)):
            if st == QWebEngineLoadingInfo.LoadStatus.LoadFailedStatus and not info.isDownload():
                if info.errorCode() == -3:          # net::ERR_ABORTED: cancelled, not a failure
                    self.upgrade_to = self.upgraded_from = None
                else:
                    frm = self.upgraded_from
                    self.upgrade_to = self.upgraded_from = None
                    if frm:
                        QTimer.singleShot(0, lambda: self.win.offer_insecure(self, frm))
            elif st in (QWebEngineLoadingInfo.LoadStatus.LoadSucceededStatus,
                        QWebEngineLoadingInfo.LoadStatus.LoadStoppedStatus):
                self.upgrade_to = self.upgraded_from = None
        self.win.tab_changed(self)

    def _blocked(self, host):
        self.blocked += 1
        h = host.lower()
        self.blocked_hosts[h] = self.blocked_hosts.get(h, 0) + 1
        self.win.tab_blocked(self)

    def url(self):
        return self.page.url().toString()


# ---------------------------------------------------------------- widgets ---

class AddressBar(QLineEdit):
    escaped = Signal()

    def focusInEvent(self, ev):
        super().focusInEvent(ev)
        QTimer.singleShot(0, self.selectAll)

    def keyPressEvent(self, ev):
        if ev.key() == Qt.Key.Key_Escape:
            self.escaped.emit()
            return
        super().keyPressEvent(ev)


class Panel(QFrame):
    """A flyout under a toolbar button (Shields, Downloads)."""

    def __init__(self, win, title):
        super().__init__(win, Qt.WindowType.Popup | Qt.WindowType.FramelessWindowHint)
        self.win = win
        self.setAttribute(Qt.WidgetAttribute.WA_TranslucentBackground)
        self.setObjectName("dimPanel")
        t = win.theme
        self.setStyleSheet(
            "QFrame#dimPanelCard { background: %s; border: 1px solid %s; border-radius: 8px; }"
            "QFrame#dimPanelCard QLabel { color: %s; background: transparent; }"
            "QLabel#muted { color: %s; }"
            "QLabel#big { font-size: 26pt; font-weight: 600; color: %s; }"
            "QPushButton#link { border: none; color: %s; text-align: left; padding: 2px 0; background: transparent; }"
            "QPushButton#link:hover { text-decoration: underline; }"
            "QFrame#row { background: transparent; border: none; border-radius: 6px; }"
            "QProgressBar { border: none; background: %s; border-radius: 2px; max-height: 4px; }"
            "QProgressBar::chunk { background: %s; border-radius: 2px; }"
            "QPushButton#primary { background: %s; color: %s; border: none; border-radius: 6px;"
            "  padding: 7px 14px; font-weight: 600; }"
            "QPushButton#primary:hover { background: %s; }"
            "QPushButton#primary:disabled { background: %s; color: %s; }"
            % (t["card"], t["card_border"], t["fg"], t["muted"], t["accent"], t["accent"],
               t["field_border"], t["accent"], t["accent"], t["accent_fg"],
               QColor(t["accent"]).lighter(110).name(), t["field_border"], t["muted"]))
        outer = QVBoxLayout(self)
        outer.setContentsMargins(0, 0, 0, 0)
        # the rounded card is a child: a translucent top-level window does not
        # paint its own style-sheet background
        self.card = QFrame(self)
        self.card.setObjectName("dimPanelCard")
        outer.addWidget(self.card)
        self.lay = QVBoxLayout(self.card)
        self.lay.setContentsMargins(16, 14, 16, 14)
        self.lay.setSpacing(8)
        head = QLabel(title, self.card)
        f = head.font()
        f.setPointSizeF(max(f.pointSizeF(), 9) * 1.15)
        f.setBold(True)
        head.setFont(f)
        self.lay.addWidget(head)
        self.setMinimumWidth(320)

    def muted(self, text):
        lbl = QLabel(text, self)
        lbl.setObjectName("muted")
        lbl.setWordWrap(True)
        return lbl

    def show_under(self, button):
        self.adjustSize()
        g = button.mapToGlobal(QPoint(button.width(), button.height() + 4))
        self.move(g.x() - self.width(), g.y())
        self.show()


# ------------------------------------------------------------------ window ---

class BrowserWindow(QMainWindow):
    FREEZE_AFTER = 5 * 60          # seconds hidden before a tab is frozen
    DISCARD_AFTER = 30 * 60        # ... and discarded (reloads when shown again)

    def __init__(self, browser, private=False):
        super().__init__()
        self.setAttribute(Qt.WidgetAttribute.WA_DeleteOnClose)
        self.browser = browser
        self.private = private
        self.profile = browser.private_profile(browser) if private else browser.profile()
        self.theme = theme_for(private)
        self.tabs = []
        self.panel = None
        self.setWindowIcon(icons.app_icon())
        self.resize(1200, 800)
        self._build()
        self._build_actions()
        self.apply_style()
        self.browser.downloads.added.connect(self._download_added)
        self.browser.downloads.changed.connect(self._downloads_changed)
        self.browser.engineChanged.connect(self.update_shield)
        self._trim = QTimer(self)
        self._trim.setInterval(15000)
        self._trim.timeout.connect(self.trim_tabs)
        self._trim.start()
        self.update_title()
        windows.append(self)

    # ------------------------------------------------------------- layout ---
    def _build(self):
        central = QWidget(self)
        central.setObjectName("dimCentral")
        v = QVBoxLayout(central)
        v.setContentsMargins(0, 0, 0, 0)
        v.setSpacing(0)

        self.strip = QWidget(central)
        self.strip.setObjectName("dimStrip")
        h = QHBoxLayout(self.strip)
        h.setContentsMargins(8, 7, 8, 0)
        h.setSpacing(4)
        if self.private:
            badge = QLabel("Private", self.strip)
            badge.setObjectName("privateBadge")
            badge.setToolTip("Nothing from this window is kept after it closes")
            h.addWidget(badge)
        self.tabbar = QTabBar(self.strip)
        self.tabbar.setObjectName("dimTabs")
        self.tabbar.setMovable(True)
        self.tabbar.setExpanding(False)
        self.tabbar.setDocumentMode(True)
        self.tabbar.setDrawBase(False)
        self.tabbar.setElideMode(Qt.TextElideMode.ElideRight)
        self.tabbar.setUsesScrollButtons(True)
        self.tabbar.setFocusPolicy(Qt.FocusPolicy.NoFocus)
        self.tabbar.setIconSize(QSize(16, 16))
        self.tabbar.currentChanged.connect(self._on_current_changed)
        self.tabbar.tabMoved.connect(self._on_tab_moved)
        self.tabbar.installEventFilter(self)
        h.addWidget(self.tabbar)
        self.new_btn = self._tool(self.strip, "stripButton", "New tab (Ctrl+T)", lambda: self.new_tab(focus_address=True))
        h.addWidget(self.new_btn)
        h.addStretch(1)
        v.addWidget(self.strip)

        self.bar = QWidget(central)
        self.bar.setObjectName("dimBar")
        b = QHBoxLayout(self.bar)
        b.setContentsMargins(8, 5, 8, 6)
        b.setSpacing(2)
        self.back_btn = self._tool(self.bar, "barButton", "Back (Alt+Left)", self.back)
        self.fwd_btn = self._tool(self.bar, "barButton", "Forward (Alt+Right)", self.forward)
        self.reload_btn = self._tool(self.bar, "barButton", "Reload (Ctrl+R)", self.reload_or_stop)
        for w in (self.back_btn, self.fwd_btn, self.reload_btn):
            b.addWidget(w)
        b.addSpacing(6)
        self.address = AddressBar(self.bar)
        self.address.setObjectName("dimAddress")
        self.address.setPlaceholderText("Search or enter web address")
        self.address.setClearButtonEnabled(False)
        self.address.returnPressed.connect(lambda: self.go(self.address.text()))
        self.address.escaped.connect(self._address_escape)
        self.address.setSizePolicy(QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Fixed)
        self.addr_icon = self.address.addAction(icons.globe(QColor(self.theme["muted"])),
                                                QLineEdit.ActionPosition.LeadingPosition)
        b.addWidget(self.address, 1)
        b.addSpacing(6)
        self.shield_btn = self._tool(self.bar, "shieldButton", "Shields", self.show_shields)
        self.shield_btn.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonTextBesideIcon)
        b.addWidget(self.shield_btn)
        self.dl_btn = self._tool(self.bar, "barButton", "Downloads (Ctrl+J)", self.show_downloads)
        self.dl_btn.setVisible(bool(self.browser.downloads.items))
        b.addWidget(self.dl_btn)
        self.menu_btn = self._tool(self.bar, "barButton", "Settings and more", None)
        self.menu_btn.setPopupMode(QToolButton.ToolButtonPopupMode.InstantPopup)
        b.addWidget(self.menu_btn)
        v.addWidget(self.bar)

        self.line = QFrame(central)
        self.line.setObjectName("dimLine")
        self.line.setFixedHeight(1)
        v.addWidget(self.line)
        self.stack = QStackedWidget(central)
        v.addWidget(self.stack, 1)
        self.setCentralWidget(central)

    def _tool(self, parent, name, tip, slot):
        t = QToolButton(parent)
        t.setObjectName(name)
        t.setToolTip(tip)
        t.setAutoRaise(True)
        t.setFocusPolicy(Qt.FocusPolicy.NoFocus)
        t.setIconSize(QSize(20, 20))
        if slot is not None:
            t.clicked.connect(lambda _c=False: slot())
        return t

    def _build_actions(self):
        self.actions_ = {}

        def add(key, text, keys, slot):
            a = QAction(text, self)
            if keys:
                a.setShortcuts([QKeySequence(k) for k in keys])
                a.setShortcutContext(Qt.ShortcutContext.WindowShortcut)
            a.triggered.connect(lambda _c=False: slot())
            self.addAction(a)
            self.actions_[key] = a
            return a

        add("new_tab", "New tab", ["Ctrl+T"], lambda: self.new_tab(focus_address=True))
        add("new_window", "New window", ["Ctrl+N"], lambda: open_window(self.browser))
        add("new_private", "New private window", ["Ctrl+Shift+N"], lambda: open_window(self.browser, private=True))
        add("close_tab", "Close tab", ["Ctrl+W", "Ctrl+F4"], lambda: self.close_tab(self.current()))
        add("address", "Address bar", ["Ctrl+L", "Alt+D", "F6"], self.focus_address)
        add("next_tab", "Next tab", ["Ctrl+Tab", "Ctrl+PgDown"], lambda: self.cycle(1))
        add("prev_tab", "Previous tab", ["Ctrl+Shift+Tab", "Ctrl+Shift+Backtab", "Ctrl+PgUp"], lambda: self.cycle(-1))
        add("reload", "Reload", ["Ctrl+R", "F5"], self.reload)
        add("back", "Back", ["Alt+Left"], self.back)
        add("forward", "Forward", ["Alt+Right"], self.forward)
        add("downloads", "Downloads", ["Ctrl+J"], self.show_downloads)
        add("zoom_in", "Zoom in", ["Ctrl++", "Ctrl+="], lambda: self.zoom(1))
        add("zoom_out", "Zoom out", ["Ctrl+-"], lambda: self.zoom(-1))
        add("zoom_reset", "Reset zoom", ["Ctrl+0"], lambda: self.zoom(0))
        add("fullscreen", "Full screen", ["F11"], self.toggle_fullscreen)
        add("about", "About Dimensions", [], self.about)
        for n in range(1, 9):
            add(f"tab_{n}", f"Tab {n}", [f"Ctrl+{n}"], lambda n=n: self.set_current_index(n - 1))
        add("last_tab", "Last tab", ["Ctrl+9"], lambda: self.set_current_index(self.tabbar.count() - 1))

        m = QMenu(self)
        for key in ("new_tab", "new_window", "new_private", None, "downloads"):
            if key is None:
                m.addSeparator()
            else:
                m.addAction(self.actions_[key])
        self.ext_menu = ui.submenu(m, "Extensions")
        self.ext_menu.aboutToShow.connect(self._fill_extensions)
        zm = ui.submenu(m, "Zoom")
        for key in ("zoom_in", "zoom_out", "zoom_reset"):
            zm.addAction(self.actions_[key])
        m.addAction(self.actions_["fullscreen"])
        m.addSeparator()
        m.addAction(self.actions_["about"])
        self.menu = m
        self.menu_btn.setMenu(m)

    def apply_style(self):
        t = self.theme
        fg = QColor(t["fg"])
        hover = QColor(fg)
        hover.setAlpha(26)
        press = QColor(fg)
        press.setAlpha(40)
        rgba = ui.css_color
        self.back_btn.setIcon(icons.back(fg))
        self.fwd_btn.setIcon(icons.forward(fg))
        self.new_btn.setIcon(icons.plus(fg))
        self.dl_btn.setIcon(icons.download(fg))
        self.menu_btn.setIcon(icons.more(fg))
        self._update_reload_icon()
        self.centralWidget().setStyleSheet(
            "QWidget#dimCentral { background: %(bar)s; }"
            "QWidget#dimStrip { background: %(strip)s; }"
            "QWidget#dimBar { background: %(bar)s; }"
            "QFrame#dimLine { background: %(field_border)s; }"
            "QLabel#privateBadge { background: %(accent)s; color: %(accent_fg)s; border-radius: 6px;"
            "  padding: 2px 9px; margin: 0 4px 5px 0; font-weight: 600; }"
            "QTabBar#dimTabs { background: transparent; border: none; }"
            "QTabBar#dimTabs::tab { background: transparent; color: %(muted)s; border: none;"
            "  border-top-left-radius: 8px; border-top-right-radius: 8px;"
            "  padding: 7px 6px 8px 10px; margin-right: 1px; min-width: 150px; max-width: 240px; }"
            "QTabBar#dimTabs::tab:selected { background: %(bar)s; color: %(fg)s; }"
            "QTabBar#dimTabs::tab:hover:!selected { background: %(hover)s; }"
            "QToolButton#stripButton { border: none; border-radius: 6px; padding: 4px; margin-bottom: 4px; }"
            "QToolButton#stripButton:hover, QToolButton#barButton:hover, QToolButton#shieldButton:hover"
            "  { background: %(hover)s; }"
            "QToolButton#barButton:pressed, QToolButton#shieldButton:pressed { background: %(press)s; }"
            "QToolButton#barButton { border: none; border-radius: 6px; padding: 5px; }"
            "QToolButton#barButton:disabled { background: transparent; }"
            "QToolButton#barButton::menu-indicator { image: none; width: 0; }"
            "QToolButton#shieldButton { border: none; border-radius: 6px; padding: 5px 8px 5px 6px;"
            "  color: %(fg)s; }"
            "QToolButton#tabClose { border: none; border-radius: 4px; padding: 0; background: transparent;"
            "  min-width: 18px; max-width: 18px; min-height: 18px; max-height: 18px; }"
            "QToolButton#tabClose:hover { background: %(hover)s; }"
            "QLineEdit#dimAddress { background: %(field)s; color: %(fg)s; border: 1px solid %(field_border)s;"
            "  border-radius: 15px; padding: 5px 12px 5px 6px; selection-background-color: %(accent)s;"
            "  selection-color: %(accent_fg)s; min-height: 20px; }"
            "QLineEdit#dimAddress:focus { border: 2px solid %(accent)s; padding: 4px 11px 4px 5px; }"
            % dict(t, hover=rgba(hover), press=rgba(press)))
        for i in range(self.tabbar.count()):
            btn = self.tabbar.tabButton(i, QTabBar.ButtonPosition.RightSide)
            if btn is not None:
                btn.setIcon(icons.close(fg))
        for tab in self.tabs:
            tab.page.setBackgroundColor(QColor(t["page"]))
        self.update_shield()

    def changeEvent(self, ev):
        super().changeEvent(ev)
        if ev.type() in (QEvent.Type.ApplicationPaletteChange, QEvent.Type.PaletteChange) \
                and not self.private:
            new = theme_for(False)
            if new is not self.theme:
                self.theme = new
                self.apply_style()

    # --------------------------------------------------------------- tabs ---
    def current(self):
        i = self.tabbar.currentIndex()
        return self.tabs[i] if 0 <= i < len(self.tabs) else None

    def new_tab(self, url=None, background=False, focus_address=False):
        tab = Tab(self, self.profile)
        p = tab.page
        p.titleChanged.connect(lambda _t, t=tab: self._update_tab(t))
        p.iconChanged.connect(lambda _i, t=tab: self._update_tab(t))
        p.urlChanged.connect(lambda _u, t=tab: self.tab_changed(t))
        p.loadingChanged.connect(tab.loading_changed)
        p.newWindowRequested.connect(lambda req, t=tab: self._new_window_requested(t, req))
        p.fullScreenRequested.connect(self._fullscreen_requested)
        p.renderProcessTerminated.connect(lambda status, _code, t=tab: self._crashed(t, status))
        if hasattr(p, "permissionRequested"):
            p.permissionRequested.connect(lambda perm, t=tab: self._permission(t, perm))
        else:  # Qt < 6.8
            p.featurePermissionRequested.connect(lambda u, f, t=tab: self._feature_permission(t, u, f))
        idx = self.tabbar.currentIndex() + 1 if (background and self.tabs) else len(self.tabs)
        self.tabs.insert(idx, tab)
        self.stack.insertWidget(idx, tab.view)
        self.tabbar.insertTab(idx, icons.globe(QColor(self.theme["muted"])), "New tab")
        # Parented now: Debian's PySide6 6.8 doesn't hand the button to the tab
        # bar in setTabButton and would delete it with the Python variable.
        close = QToolButton(self.tabbar)
        close.setObjectName("tabClose")
        close.setIcon(icons.close(QColor(self.theme["fg"])))
        close.setIconSize(QSize(12, 12))
        close.setToolTip("Close tab (Ctrl+W)")
        close.setAutoRaise(True)
        close.setFocusPolicy(Qt.FocusPolicy.NoFocus)
        close.clicked.connect(lambda _c=False, t=tab: self.close_tab(t))
        self.tabbar.setTabButton(idx, QTabBar.ButtonPosition.RightSide, close)
        if not background:
            self.tabbar.setCurrentIndex(idx)
            self.stack.setCurrentIndex(idx)
        else:
            tab.hidden_since = time.monotonic()
        if url:
            tab.load(url)
        if focus_address and not background:
            self.focus_address()
        elif not background:
            tab.view.setFocus()
        self._update_tab(tab)
        self.update_chrome()
        return tab

    def close_tab(self, tab):
        if tab is None or tab not in self.tabs:
            return
        i = self.tabs.index(tab)
        self.tabs.pop(i)
        self.tabbar.removeTab(i)
        self.stack.removeWidget(tab.view)
        tab.page.setUrlRequestInterceptor(None)
        tab.view.deleteLater()
        if not self.tabs:
            self.close()
            return
        self.stack.setCurrentIndex(self.tabbar.currentIndex())
        self.update_chrome()

    def set_current_index(self, i):
        if 0 <= i < self.tabbar.count():
            self.tabbar.setCurrentIndex(i)

    def cycle(self, d):
        n = self.tabbar.count()
        if n > 1:
            self.tabbar.setCurrentIndex((self.tabbar.currentIndex() + d) % n)

    def _on_current_changed(self, i):
        if not (0 <= i < len(self.tabs)):
            return
        now = time.monotonic()
        for j, t in enumerate(self.tabs):
            if j == i:
                t.hidden_since = None
                if t.page.lifecycleState() != LS.Active:
                    t.page.setLifecycleState(LS.Active)
            elif t.hidden_since is None:
                t.hidden_since = now
        self.stack.setCurrentIndex(i)
        self.update_chrome()

    def _on_tab_moved(self, frm, to):
        tab = self.tabs.pop(frm)
        self.tabs.insert(to, tab)
        self.stack.removeWidget(tab.view)
        self.stack.insertWidget(to, tab.view)
        self.stack.setCurrentIndex(self.tabbar.currentIndex())

    def eventFilter(self, obj, ev):
        if obj is self.tabbar and ev.type() == QEvent.Type.MouseButtonRelease \
                and ev.button() == Qt.MouseButton.MiddleButton:
            i = self.tabbar.tabAt(ev.position().toPoint())
            if 0 <= i < len(self.tabs):
                self.close_tab(self.tabs[i])
                return True
        return super().eventFilter(obj, ev)

    def trim_tabs(self, now=None):
        """Ask the engine to free memory of tabs hidden for a while
        (the Windows version sets a low memory target for every background tab)."""
        now = time.monotonic() if now is None else now
        for t in self.tabs:
            if t is self.current() or t.hidden_since is None:
                continue
            hidden = now - t.hidden_since
            page = t.page
            state, rec = page.lifecycleState(), page.recommendedState()
            if hidden >= self.DISCARD_AFTER and rec == LS.Discarded and state != LS.Discarded:
                page.setLifecycleState(LS.Discarded)
            elif hidden >= self.FREEZE_AFTER and state == LS.Active and rec in (LS.Frozen, LS.Discarded):
                page.setLifecycleState(LS.Frozen)

    def _update_tab(self, tab):
        if tab not in self.tabs:
            return
        i = self.tabs.index(tab)
        title = tab.page.title()
        url = tab.page.url()
        if url.isEmpty() or url.toString() == "about:blank":
            title = "New tab"
        elif not title:
            title = url.toDisplayString()
        if tab.crashed:
            title = "Page crashed - reload"
        self.tabbar.setTabText(i, logic.shorten(title, 60))
        self.tabbar.setTabToolTip(i, title)
        icon = tab.page.icon()
        self.tabbar.setTabIcon(i, icon if not icon.isNull() else icons.globe(QColor(self.theme["muted"])))
        if tab is self.current():
            self.update_title()

    def update_title(self):
        tab = self.current()
        name = logic.APP_NAME + (" (Private)" if self.private else "")
        title = tab.page.title() if tab else ""
        if title and title != "about:blank":
            self.setWindowTitle(f"{title} - {name}")
        else:
            self.setWindowTitle(name)

    # --------------------------------------------------------- navigation ---
    def go(self, text):
        tab = self.current()
        if tab is None:
            tab = self.new_tab()
        url = logic.address_to_url(text)
        if url is None:
            return
        tab.load(url)
        tab.view.setFocus()

    def focus_address(self):
        self.address.setFocus(Qt.FocusReason.ShortcutFocusReason)
        self.address.selectAll()

    def _address_escape(self):
        self.update_chrome(force_address=True)
        tab = self.current()
        if tab:
            tab.view.setFocus()

    def back(self):
        t = self.current()
        if t:
            t.view.back()

    def forward(self):
        t = self.current()
        if t:
            t.view.forward()

    def reload(self):
        t = self.current()
        if t:
            t.crashed = False
            t.view.reload()

    def reload_or_stop(self):
        t = self.current()
        if t and t.loading:
            t.view.stop()
        else:
            self.reload()

    def zoom(self, step):
        t = self.current()
        if not t:
            return
        steps = [0.25, 0.33, 0.5, 0.67, 0.75, 0.8, 0.9, 1.0, 1.1, 1.25, 1.5, 1.75, 2.0, 2.5, 3.0, 4.0, 5.0]
        z = t.view.zoomFactor()
        if step == 0:
            t.view.setZoomFactor(1.0)
        elif step > 0:
            t.view.setZoomFactor(next((s for s in steps if s > z + 0.001), steps[-1]))
        else:
            t.view.setZoomFactor(next((s for s in reversed(steps) if s < z - 0.001), steps[0]))

    def offer_insecure(self, tab, http_url):
        if tab not in self.tabs:
            return
        host = logic.host_of(http_url)
        filename = logic.download_name(http_url)
        before = tab.page.history().backItem() if tab.page.url().toString() == logic.upgrade_target(http_url) else None
        ok = ask_insecure(self, host, filename)
        if filename and before is not None and before.isValid():
            tab.page.triggerAction(QWebEnginePage.WebAction.Back)       # the page with the link, not an error page
        if not ok:
            return
        if filename:
            tab.page.download(QUrl(http_url))
            return
        self.browser.http_allowed.add(host)
        tab.load(http_url)

    def _new_window_requested(self, tab, req):
        if not req.isUserInitiated():
            tab.popups_blocked += 1        # a pop-up the user didn't click for
            return
        bg = req.destination() == QWebEngineNewWindowRequest.DestinationType.InNewBackgroundTab
        new = self.new_tab(background=bg)
        req.openIn(new.page)

    def _fullscreen_requested(self, req):
        req.accept()
        on = req.toggleOn()
        self.strip.setVisible(not on)
        self.bar.setVisible(not on)
        self.line.setVisible(not on)
        if on:
            self._was_maximized = self.isMaximized()
            self.showFullScreen()
        elif getattr(self, "_was_maximized", False):
            self.showMaximized()
        else:
            self.showNormal()

    def toggle_fullscreen(self):
        if self.isFullScreen():
            t = self.current()
            if t is not None and not self.bar.isVisible():     # the page asked for full screen
                t.page.triggerAction(QWebEnginePage.WebAction.ExitFullScreen)
            self.strip.setVisible(True)
            self.bar.setVisible(True)
            self.line.setVisible(True)
            self.showNormal()
        else:
            self.showFullScreen()

    def _crashed(self, tab, status):
        if status == QWebEnginePage.RenderProcessTerminationStatus.NormalTerminationStatus:
            return
        tab.crashed = True
        self._update_tab(tab)

    def _permission(self, tab, perm):
        kind = perm.permissionType().name
        host = perm.origin().host() or perm.origin().toString()
        what = PERMISSION_TEXT.get(kind)
        if what is None:              # notifications (nowhere to show them) and anything new
            perm.deny()
            return
        if ask_permission(self, host, what):
            perm.grant()
        else:
            perm.deny()

    def _feature_permission(self, tab, url, feature):
        what = PERMISSION_TEXT.get(getattr(feature, "name", ""))
        policy = QWebEnginePage.PermissionPolicy
        if what and ask_permission(self, url.host(), what):
            tab.page.setFeaturePermission(url, feature, policy.PermissionGrantedByUser)
        else:
            tab.page.setFeaturePermission(url, feature, policy.PermissionDeniedByUser)

    # ------------------------------------------------------------- chrome ---
    def tab_changed(self, tab):
        self._update_tab(tab)
        if tab is self.current():
            self.update_chrome()

    def tab_blocked(self, tab):
        if tab is self.current():
            self.update_shield()

    def update_chrome(self, force_address=False):
        tab = self.current()
        h = tab.page.history() if tab else None
        self.back_btn.setEnabled(bool(h and h.canGoBack()))
        self.fwd_btn.setEnabled(bool(h and h.canGoForward()))
        if force_address or not self.address.hasFocus():
            u = tab.page.url() if tab else QUrl()
            s = u.toDisplayString() if u.isValid() else ""
            self.address.setText("" if s in ("about:blank",) else s)
            self.address.setCursorPosition(0)
        scheme = tab.page.url().scheme() if tab else ""
        muted = QColor(self.theme["muted"])
        if scheme == "https":
            self.addr_icon.setIcon(icons.lock(muted))
            self.addr_icon.setToolTip("Connection is secure")
        elif scheme == "http":
            self.addr_icon.setIcon(icons.info(muted))
            self.addr_icon.setToolTip("Not secure: this page is loaded over plain HTTP")
        else:
            self.addr_icon.setIcon(icons.globe(muted))
            self.addr_icon.setToolTip("")
        self._update_reload_icon()
        self.update_shield()
        self.update_title()

    def _update_reload_icon(self):
        t = self.current()
        fg = QColor(self.theme["fg"])
        if t and t.loading:
            self.reload_btn.setIcon(icons.stop(fg))
            self.reload_btn.setToolTip("Stop (Esc)")
        else:
            self.reload_btn.setIcon(icons.reload(fg))
            self.reload_btn.setToolTip("Reload (Ctrl+R)")

    def shields_on(self, tab=None):
        tab = tab or self.current()
        return not (tab and self.browser.shields.is_off(tab.top_host))

    def update_shield(self):
        tab = self.current()
        on = self.shields_on(tab)
        fg = QColor(self.theme["fg"])
        if on:
            fill = QColor(self.theme["accent"])
            fill.setAlpha(70)
            self.shield_btn.setIcon(icons.shield(QColor(self.theme["accent"]), fill))
            n = tab.blocked if tab else 0
            self.shield_btn.setText(str(n))
            self.shield_btn.setToolTip(f"Shields on · {n} blocked on this page")
        else:
            self.shield_btn.setIcon(icons.shield(fg, off=True))
            self.shield_btn.setText("Off")
            self.shield_btn.setToolTip("Shields off for this site")
        if isinstance(self.panel, ShieldsPanel) and self.panel.isVisible():
            self.panel.refresh()

    def toggle_shields(self):
        tab = self.current()
        if tab is None or not tab.top_host:
            return
        self.browser.shields.toggle(tab.top_host)
        tab.view.reload()
        self.update_shield()

    def _close_panel(self):
        if self.panel is not None:
            try:
                self.panel.close()
                self.panel.deleteLater()
            except RuntimeError:          # already deleted
                pass
            self.panel = None

    def show_shields(self):
        self._close_panel()
        self.panel = ShieldsPanel(self)
        self.panel.show_under(self.shield_btn)
        return self.panel

    def show_downloads(self):
        self.dl_btn.setVisible(True)
        self._close_panel()
        self.panel = DownloadsPanel(self)
        self.panel.show_under(self.dl_btn)
        return self.panel

    def open_download(self, path):
        if path.lower().endswith(core.INSTALLER_SUFFIXES):
            if ask_install(self, os.path.basename(path)):
                core.install_file(path)
            return
        QDesktopServices.openUrl(QUrl.fromLocalFile(path))

    def _download_added(self, _req):
        self.dl_btn.setVisible(True)
        if self.isActiveWindow():
            QTimer.singleShot(0, self.show_downloads)

    def _downloads_changed(self):
        if isinstance(self.panel, DownloadsPanel) and self.panel.isVisible():
            self.panel.refresh()

    def _fill_extensions(self):
        m = self.ext_menu
        m.clear()
        if not self.browser.all_extensions:
            a = m.addAction("No extensions")
            a.setEnabled(False)
        active = {e.id for e in self.browser.extensions}
        for e in self.browser.all_extensions:
            a = m.addAction(e.name)
            a.setCheckable(True)
            a.setChecked(e.id in active)
            a.setToolTip(e.description)
            a.toggled.connect(lambda on, i=e.id: self._set_extension(i, on))
        m.addSeparator()
        a = m.addAction("Open extensions folder")
        a.triggered.connect(self._open_ext_folder)

    def _set_extension(self, ext_id, on):
        self.browser.set_extension_enabled(ext_id, on)
        dis = self.browser.disabled_extensions()
        self.browser.extensions = [e for e in self.browser.all_extensions if e.id not in dis]
        profiles = {w.profile for w in windows}
        for p in profiles:
            p.scripts().clear()
            self.browser._install_scripts(p)

    def _open_ext_folder(self):
        d = os.path.join(self.browser.data_dir, "extensions")
        os.makedirs(d, exist_ok=True)
        QDesktopServices.openUrl(QUrl.fromLocalFile(d))

    def about(self):
        n = self.browser.engine.count
        QMessageBox.about(
            self, "About Dimensions",
            "<b>Dimensions</b><p>The Portals web browser: tabs, its own ad and tracker "
            "blocker (EasyList and EasyPrivacy, %s rules), HTTPS first, Global Privacy "
            "Control, no third-party cookies and private windows.</p>"
            "<p>Ctrl+T new tab · Ctrl+W close tab · Ctrl+L address bar · Ctrl+Tab next tab · "
            "Ctrl+Shift+N private window · Ctrl+J downloads</p>"
            "<p>Your data: %s</p>" % (f"{n:,}", self.browser.data_dir))

    # ------------------------------------------------------------- window ---
    def closeEvent(self, ev):
        self._close_panel()
        for t in self.tabs:
            t.page.setUrlRequestInterceptor(None)
            t.view.deleteLater()
        self.tabs = []
        if self.private:
            # after the pages (deleteLater runs in order): an off-the-record
            # profile must outlive its pages
            self.profile.deleteLater()
        if self in windows:
            windows.remove(self)
        super().closeEvent(ev)


# ------------------------------------------------------------------- panels ---

class ShieldsPanel(Panel):
    def __init__(self, win):
        super().__init__(win, "Shields")
        self.body = QWidget(self)
        self.body_lay = QVBoxLayout(self.body)
        self.body_lay.setContentsMargins(0, 0, 0, 0)
        self.body_lay.setSpacing(6)
        self.lay.addWidget(self.body)
        self.toggle = QPushButton("", self)
        self.toggle.setObjectName("primary")
        self.toggle.setCursor(Qt.CursorShape.PointingHandCursor)
        self.toggle.clicked.connect(self._toggle)
        self.lay.addWidget(self.toggle)
        self.foot = self.muted("")
        self.lay.addWidget(self.foot)
        self.refresh()

    def _toggle(self):
        self.win.toggle_shields()
        self.refresh()

    def refresh(self):
        while self.body_lay.count():
            w = self.body_lay.takeAt(0).widget()
            if w is not None:
                w.deleteLater()
        tab = self.win.current()
        host = tab.top_host if tab else ""
        on = self.win.shields_on(tab)
        site = QLabel(("Shields are <b>on</b> for " if on else "Shields are <b>off</b> for ")
                      + (host or "this page"), self.body)
        site.setTextFormat(Qt.TextFormat.RichText)
        self.body_lay.addWidget(site)
        if on:
            row = QWidget(self.body)
            rl = QHBoxLayout(row)
            rl.setContentsMargins(0, 2, 0, 2)
            big = QLabel(str(tab.blocked if tab else 0), row)
            big.setObjectName("big")
            rl.addWidget(big)
            rl.addWidget(self.muted("ads and trackers blocked on this page"), 1)
            self.body_lay.addWidget(row)
            if tab and tab.blocked_hosts:
                top = sorted(tab.blocked_hosts.items(), key=lambda kv: (-kv[1], kv[0]))[:5]
                for h, c in top:
                    lbl = QLabel(f"{h}  ·  {c}", self.body)
                    lbl.setObjectName("muted")
                    self.body_lay.addWidget(lbl)
            if tab and tab.popups_blocked:
                self.body_lay.addWidget(self.muted(f"{tab.popups_blocked} pop-up(s) blocked"))
        else:
            self.body_lay.addWidget(self.muted("Ads and trackers are allowed on this site."))
        self.toggle.setText("Turn off for this site" if on else "Turn on for this site")
        self.toggle.setEnabled(bool(host))
        n = self.win.browser.engine.count
        self.foot.setText(f"Blocking with EasyList and EasyPrivacy · {n:,} rules\n"
                          "HTTPS first · Global Privacy Control · no third-party cookies")
        self.adjustSize()


class DownloadsPanel(Panel):
    def __init__(self, win):
        super().__init__(win, "Downloads")
        self.setMinimumWidth(380)
        self.body = QWidget(self)
        self.body_lay = QVBoxLayout(self.body)
        self.body_lay.setContentsMargins(0, 0, 0, 0)
        self.body_lay.setSpacing(4)
        self.lay.addWidget(self.body)
        folder = QPushButton("Open Downloads folder", self)
        folder.setObjectName("link")
        folder.setCursor(Qt.CursorShape.PointingHandCursor)
        folder.clicked.connect(self._open_folder)
        self.lay.addWidget(folder)
        self.refresh()

    def _open_folder(self):
        d = self.win.browser.download_dir or logic.downloads_dir()
        QDesktopServices.openUrl(QUrl.fromLocalFile(d))

    def refresh(self):
        while self.body_lay.count():
            w = self.body_lay.takeAt(0).widget()
            if w is not None:
                w.deleteLater()
        items = self.win.browser.downloads.items[:8]
        if not items:
            self.body_lay.addWidget(self.muted("No downloads yet"))
        for req in items:
            try:
                self.body_lay.addWidget(self._row(req))
            except RuntimeError:          # its private window just closed
                pass
        self.adjustSize()

    def _row(self, req):
        S = req.DownloadState
        row = QFrame(self.body)
        row.setObjectName("row")
        v = QVBoxLayout(row)
        v.setContentsMargins(0, 4, 0, 4)
        v.setSpacing(2)
        top = QHBoxLayout()
        top.setSpacing(14)
        name = QLabel(req.downloadFileName(), row)
        f = name.font()
        f.setBold(True)
        name.setFont(f)
        top.addWidget(name, 1)
        st = req.state()
        path = os.path.join(req.downloadDirectory(), req.downloadFileName())
        if st == S.DownloadCompleted:
            b = QPushButton("Open", row)
            b.setObjectName("link")
            b.clicked.connect(lambda _c=False, p=path: self.win.open_download(p))
            top.addWidget(b)
            b2 = QPushButton("Show in folder", row)
            b2.setObjectName("link")
            b2.clicked.connect(lambda _c=False, p=path: QDesktopServices.openUrl(
                QUrl.fromLocalFile(os.path.dirname(p))))
            top.addWidget(b2)
        elif st == S.DownloadInProgress:
            b = QPushButton("Cancel", row)
            b.setObjectName("link")
            b.clicked.connect(lambda _c=False, r=req: r.cancel())
            top.addWidget(b)
        v.addLayout(top)
        total, got = req.totalBytes(), req.receivedBytes()
        if st == S.DownloadInProgress:
            bar = QProgressBar(row)
            bar.setTextVisible(False)
            bar.setRange(0, 1000 if total > 0 else 0)
            if total > 0:
                bar.setValue(int(1000 * got / total))
            v.addWidget(bar)
            status = (f"{ui.human_size(got)} of {ui.human_size(total)}" if total > 0
                      else ui.human_size(got))
        elif st == S.DownloadCompleted:
            status = f"Done · {ui.human_size(got or total)}"
        elif st == S.DownloadCancelled:
            status = "Cancelled"
        elif st == S.DownloadInterrupted:
            status = "Failed: " + (req.interruptReasonString() or "interrupted")
        else:
            status = "Waiting"
        v.addWidget(self.muted(status))
        return row


windows = []


def open_window(browser, urls=(), private=False):
    win = BrowserWindow(browser, private=private)
    urls = list(urls) or [None]
    for i, u in enumerate(urls):
        win.new_tab(u, focus_address=(u is None and i == 0))
    if urls[0] is not None:
        win.set_current_index(0)
    win.show()
    if urls[0] is None:
        win.focus_address()
    return win
