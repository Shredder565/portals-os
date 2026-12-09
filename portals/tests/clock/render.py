#!/usr/bin/env python3
"""Offscreen render + interaction test for the org.portals.clock plasmoid.

Loads the applet's real contents/ui/main.qml through TestHost.qml (a fake
panel). Mocks:
  * QML file mocks in ./mocks: Kirigami, PlasmaComponents3, PlasmaCore.Types,
    PlasmaExtras.Representation, Plasma5Support.DataSource ("time" engine
    driven by mockClock), org.kde.plasma.workspace.calendar Calendar and a
    minimal org.kde.plasma.plasmoid (PlasmoidItem: compact in place, full
    representation in a popup while expanded).
  * Python-registered org.kde.notificationmanager: Notifications (a list
    model with libnotificationmanager's role names / enums, grouping
    GroupApplicationsFlat like the real one), Settings (shared store, as all
    instances read notificationmanagerrc) and the Server singleton.

Checks clock text, calendar, notification list, close / "Clear all" and the
Do-not-disturb switch, and writes screens/button.png, flyout.png (3 fake
notifications) and flyout-empty.png.

Usage:  python3 tests/clock/render.py        (needs PySide6)
Exit status is non-zero if a check fails or QML reported warnings/errors.
"""
import os
import re
import sys
import tempfile
import warnings
import xml.etree.ElementTree as ET
from enum import IntEnum

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
os.environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")
warnings.filterwarnings("ignore", category=DeprecationWarning)

from PySide6.QtCore import (QAbstractListModel, QByteArray, QDate, QDateTime, QEnum, QEventLoop, QModelIndex,
                            QObject, QPoint, QPointF, QRect, QTime, Property, Qt, QTimer, QUrl, QtMsgType, Signal,
                            Slot, qInstallMessageHandler)
from PySide6.QtGui import QGuiApplication, QIcon
from PySide6.QtQml import QQmlPropertyMap, qmlRegisterSingletonInstance, qmlRegisterType
from PySide6.QtQuick import QQuickView
from PySide6.QtTest import QTest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
PKG = os.path.join(ROOT, "share", "plasma", "plasmoids", "org.portals.clock")
SCREENS = os.path.join(HERE, "screens")
MOCKS = os.path.join(HERE, "mocks")

NOW = QDateTime(QDate(2026, 12, 9), QTime(14, 32))

messages = []
failures = []
CALLS = []
INSTANCES = {}


def handler(mode, context, message):
    kind = {QtMsgType.QtDebugMsg: "debug", QtMsgType.QtInfoMsg: "info",
            QtMsgType.QtWarningMsg: "warning", QtMsgType.QtCriticalMsg: "critical",
            QtMsgType.QtFatalMsg: "fatal"}.get(mode, "other")
    where = f" ({context.file}:{context.line})" if context.file else ""
    messages.append((kind, message + where))
    print(f"[qml {kind}] {message}{where}", flush=True)


def log_call(*entry):
    CALLS.append(entry)
    print("  backend call:", entry, flush=True)


def called(name):
    return [c for c in CALLS if c[0] == name]


class I18n(QObject):
    """Stand-in for KLocalizedContext (i18n/i18nc/i18np/i18ncp)."""

    @staticmethod
    def _sub(text, args):
        for i, a in enumerate(args, 1):
            text = text.replace(f"%{i}", str(a))
        return text

    @Slot(str, result=str)
    @Slot(str, "QVariant", result=str)
    @Slot(str, "QVariant", "QVariant", result=str)
    def i18n(self, t, *args):
        return self._sub(t, args)

    @Slot(str, str, result=str)
    @Slot(str, str, "QVariant", result=str)
    @Slot(str, str, "QVariant", "QVariant", result=str)
    def i18nc(self, ctx, t, *args):
        return self._sub(t, args)

    @Slot(str, str, "QVariant", result=str)
    def i18np(self, one, many, n):
        return self._sub(one if n == 1 else many, [n])

    @Slot(str, str, str, "QVariant", result=str)
    def i18ncp(self, ctx, one, many, n):
        return self._sub(one if n == 1 else many, [n])


class MockLog(QObject):
    @Slot(str, str)
    def add(self, engine, source):
        log_call("connectSource", engine, source)


class MockClock(QObject):
    nowChanged = Signal()

    def __init__(self):
        super().__init__()
        self._now = NOW

    def set_now(self, dt):
        self._now = dt
        self.nowChanged.emit()

    now = Property(QDateTime, lambda self: self._now, notify=nowChanged)


# --- org.kde.notificationmanager ---------------------------------------------

UR = int(Qt.UserRole)


class Notifications(QAbstractListModel):
    """Mock of NotificationManager::Notifications (libnotificationmanager
    notifications.h): same enums, the properties the applets set, and the
    Q_INVOKABLEs close / expire / clear / invokeDefaultAction / configure.
    All instances share STORE (the real ones share the server's list)."""

    @QEnum
    class Roles(IntEnum):
        SummaryRole = 0          # Qt::DisplayRole
        ImageRole = 1            # Qt::DecorationRole
        IdRole = UR + 1
        IsGroupRole = UR + 2
        GroupChildrenCountRole = UR + 3
        ExpandedGroupChildrenCountRole = UR + 4
        IsGroupExpandedRole = UR + 5
        IsInGroupRole = UR + 6
        TypeRole = UR + 7
        CreatedRole = UR + 8
        UpdatedRole = UR + 9
        BodyRole = UR + 10
        IconNameRole = UR + 11
        DesktopEntryRole = UR + 12
        NotifyRcNameRole = UR + 13
        ApplicationNameRole = UR + 14
        ApplicationIconNameRole = UR + 15
        OriginNameRole = UR + 16
        JobStateRole = UR + 17
        PercentageRole = UR + 18
        JobErrorRole = UR + 19
        SuspendableRole = UR + 20
        KillableRole = UR + 21
        JobDetailsRole = UR + 22
        ActionNamesRole = UR + 23
        ActionLabelsRole = UR + 24
        HasDefaultActionRole = UR + 25
        DefaultActionLabelRole = UR + 26
        UrlsRole = UR + 27
        UrgencyRole = UR + 28
        TimeoutRole = UR + 29
        ConfigurableRole = UR + 30
        ConfigureActionLabelRole = UR + 31
        ClosableRole = UR + 32
        ExpiredRole = UR + 33
        DismissedRole = UR + 34
        ReadRole = UR + 35

    @QEnum
    class Type(IntEnum):
        NoType = 0
        NotificationType = 1
        JobType = 2

    @QEnum
    class Urgency(IntEnum):
        LowUrgency = 1
        NormalUrgency = 2
        CriticalUrgency = 4

    @QEnum
    class ClearFlag(IntEnum):
        ClearExpired = 2

    @QEnum
    class JobState(IntEnum):
        JobStateStopped = 0
        JobStateRunning = 1
        JobStateSuspended = 2

    @QEnum
    class SortMode(IntEnum):
        SortByDate = 0
        SortByTypeAndUrgency = 1

    @QEnum
    class GroupMode(IntEnum):
        GroupDisabled = 0
        GroupApplicationsFlat = 1

    @QEnum
    class InvokeBehavior(IntEnum):
        None_ = 0
        Close = 1

    countChanged = Signal()
    unreadNotificationsCountChanged = Signal()
    expiredNotificationsCountChanged = Signal()
    activeNotificationsCountChanged = Signal()
    activeJobsCountChanged = Signal()
    lastReadChanged = Signal()
    settingsChanged = Signal()

    STORE = []           # list of notification dicts
    LAST_READ = QDateTime()
    MODELS = []

    def __init__(self, parent=None):
        super().__init__(parent)
        self.rows = []
        self._props = {"showExpired": False, "showDismissed": False, "showJobs": False, "sortMode": 0,
                       "groupMode": 0, "groupLimit": 0, "expandUnread": False, "urgencies": 6,
                       "blacklistedDesktopEntries": [], "blacklistedNotifyRcNames": [], "limit": 0}
        Notifications.MODELS.append(self)
        INSTANCES["Notifications"] = self
        self.rebuild()

    # -- properties
    def _prop(name, typ, notify=settingsChanged):
        def getter(self):
            return self._props[name]

        def setter(self, value):
            if self._props[name] != value:
                self._props[name] = value
                self.rebuild()
                self.settingsChanged.emit()
        return Property(typ, getter, setter, notify=notify)

    showExpired = _prop("showExpired", bool)
    showDismissed = _prop("showDismissed", bool)
    showJobs = _prop("showJobs", bool)
    sortMode = _prop("sortMode", int)
    groupMode = _prop("groupMode", int)
    groupLimit = _prop("groupLimit", int)
    expandUnread = _prop("expandUnread", bool)
    urgencies = _prop("urgencies", int)
    limit = _prop("limit", int)
    blacklistedDesktopEntries = _prop("blacklistedDesktopEntries", "QStringList")
    blacklistedNotifyRcNames = _prop("blacklistedNotifyRcNames", "QStringList")
    del _prop

    count = Property(int, lambda self: len(self.rows), notify=countChanged)
    expiredNotificationsCount = Property(int, lambda self: sum(1 for n in self.STORE if n["expired"]),
                                         notify=expiredNotificationsCountChanged)
    activeNotificationsCount = Property(int, lambda self: sum(1 for n in self.STORE if not n["expired"]),
                                        notify=activeNotificationsCountChanged)
    activeJobsCount = Property(int, lambda self: 0, notify=activeJobsCountChanged)
    jobsPercentage = Property(int, lambda self: 0, notify=activeJobsCountChanged)

    def _unread(self):
        lr = Notifications.LAST_READ
        return sum(1 for n in self.STORE if not n.get("read") and (not lr.isValid() or n["created"] > lr))

    unreadNotificationsCount = Property(int, _unread, notify=unreadNotificationsCountChanged)

    def _set_last_read(self, value):
        if not isinstance(value, QDateTime) or not value.isValid():
            value = MOCK_CLOCK._now
        log_call("Notifications.lastRead", value.toString(Qt.ISODate))
        Notifications.LAST_READ = value
        for m in Notifications.MODELS:
            m.lastReadChanged.emit()
            m.unreadNotificationsCountChanged.emit()

    def _reset_last_read(self):
        self._set_last_read(None)

    lastRead = Property(QDateTime, lambda self: Notifications.LAST_READ, _set_last_read,
                        freset=_reset_last_read, notify=lastReadChanged)

    # -- model
    def roleNames(self):
        names = {int(Qt.AccessibleDescriptionRole): QByteArray(b"accessibleDescription")}
        for r in Notifications.Roles:
            key = r.name[0].lower() + r.name[1:-4]   # FooRole -> foo (Utils::roleNames)
            names[int(r.value)] = QByteArray(key.encode())
        return names

    def rowCount(self, parent=QModelIndex()):
        return 0 if parent.isValid() else len(self.rows)

    def data(self, index, role=Qt.DisplayRole):
        if not index.isValid() or index.row() >= len(self.rows):
            return None
        return self.rows[index.row()].get(int(role))

    def rebuild(self):
        """GroupApplicationsFlat + SortByDate: a group row followed by its
        children for apps with >1 notification, newest first."""
        visible = [n for n in self.STORE if self._props["showExpired"] or not n["expired"]]
        by_app = {}
        for n in visible:
            by_app.setdefault(n["app"], []).append(n)
        blocks = []
        for app, items in by_app.items():
            items.sort(key=lambda n: n["created"].toMSecsSinceEpoch(), reverse=True)
            blocks.append((items[0]["created"].toMSecsSinceEpoch(), app, items))
        blocks.sort(key=lambda b: b[0], reverse=True)
        R = Notifications.Roles
        rows = []
        grouping = self._props["groupMode"] == 1
        for _, app, items in blocks:
            group = grouping and len(items) > 1
            if group:
                head = items[0]
                rows.append({int(R.IsGroupRole): True, int(R.GroupChildrenCountRole): len(items),
                             int(R.ApplicationNameRole): head["appName"],
                             int(R.ApplicationIconNameRole): head["appIcon"], int(R.CreatedRole): head["created"],
                             int(R.TypeRole): 1, int(R.ClosableRole): False, int(R.IsInGroupRole): False,
                             int(R.IsGroupExpandedRole): True, "app": app})
            for n in items:
                rows.append({
                    int(R.IdRole): n["id"], int(R.SummaryRole): n["summary"], int(R.BodyRole): n["body"],
                    int(R.ImageRole): None, int(R.IconNameRole): n.get("icon", ""),
                    int(R.ApplicationNameRole): n["appName"], int(R.ApplicationIconNameRole): n["appIcon"],
                    int(R.DesktopEntryRole): n["app"], int(R.CreatedRole): n["created"],
                    int(R.UpdatedRole): QDateTime(), int(R.TypeRole): 1, int(R.IsGroupRole): False,
                    int(R.IsInGroupRole): group, int(R.ClosableRole): True, int(R.ExpiredRole): n["expired"],
                    int(R.DismissedRole): False, int(R.ConfigurableRole): True,
                    int(R.HasDefaultActionRole): n.get("defaultAction", False),
                    int(R.UrgencyRole): 2, int(R.ReadRole): False, "id": n["id"]})
        old = len(self.rows)
        self.beginResetModel()
        self.rows = rows
        self.endResetModel()
        if old != len(rows):
            self.countChanged.emit()
        self.expiredNotificationsCountChanged.emit()
        self.activeNotificationsCountChanged.emit()
        self.unreadNotificationsCountChanged.emit()

    @staticmethod
    def changed():
        for m in Notifications.MODELS:
            m.rebuild()

    # -- invokables
    @Slot(int)
    def clear(self, flags):
        log_call("Notifications.clear", flags)
        if flags & int(Notifications.ClearFlag.ClearExpired):
            Notifications.STORE[:] = [n for n in Notifications.STORE if not n["expired"]]
        Notifications.changed()

    @Slot(QModelIndex)
    def close(self, index):
        if not index.isValid() or index.row() >= len(self.rows):
            return
        row = self.rows[index.row()]
        if row.get(int(Notifications.Roles.IsGroupRole)):
            log_call("Notifications.close", "group:" + row["app"])
            Notifications.STORE[:] = [n for n in Notifications.STORE if n["app"] != row["app"]]
        else:
            log_call("Notifications.close", row["id"])
            Notifications.STORE[:] = [n for n in Notifications.STORE if n["id"] != row["id"]]
        Notifications.changed()

    @Slot(QModelIndex)
    def expire(self, index):
        log_call("Notifications.expire", index.row())

    @Slot(QModelIndex)
    @Slot(QModelIndex, int)
    def invokeDefaultAction(self, index, behavior=0):
        log_call("Notifications.invokeDefaultAction", self.rows[index.row()].get("id"))

    @Slot(QModelIndex)
    def configure(self, index):
        log_call("Notifications.configure", index.row())

    @Slot()
    def collapseAllGroups(self):
        pass


class SettingsStore(QObject):
    settingsChanged = Signal()

    def __init__(self):
        super().__init__()
        self.until = QDateTime()
        self.by_app = False
        self.mirrored = False


STORE = None
MOCK_CLOCK = None


class NotificationSettings(QObject):
    settingsChanged = Signal()
    notificationsInhibitedByApplicationChanged = Signal()
    notificationInhibitionApplicationsChanged = Signal()
    screensMirroredChanged = Signal()
    liveChanged = Signal()
    dirtyChanged = Signal()

    def __init__(self, parent=None):
        super().__init__(parent)
        STORE.settingsChanged.connect(self.settingsChanged)
        STORE.settingsChanged.connect(self.screensMirroredChanged)
        STORE.settingsChanged.connect(self.notificationsInhibitedByApplicationChanged)

    def _set_until(self, value):
        value = value if isinstance(value, QDateTime) else QDateTime()
        log_call("Settings.notificationsInhibitedUntil", value.toString(Qt.ISODate) if value.isValid() else "invalid")
        STORE.until = value
        STORE.settingsChanged.emit()

    def _reset_until(self):
        log_call("Settings.notificationsInhibitedUntil", "reset")
        STORE.until = QDateTime()
        STORE.settingsChanged.emit()

    notificationsInhibitedUntil = Property(QDateTime, lambda self: STORE.until, _set_until, freset=_reset_until,
                                           notify=settingsChanged)
    notificationsInhibitedByApplication = Property(bool, lambda self: STORE.by_app,
                                                   notify=notificationsInhibitedByApplicationChanged)
    notificationInhibitionApplications = Property("QStringList", lambda self: [],
                                                  notify=notificationInhibitionApplicationsChanged)
    notificationInhibitionReasons = Property("QStringList", lambda self: [],
                                             notify=notificationInhibitionApplicationsChanged)
    inhibitNotificationsWhenScreensMirrored = Property(bool, lambda self: True, notify=settingsChanged)

    def _set_mirrored(self, value):
        STORE.mirrored = value
        STORE.settingsChanged.emit()

    screensMirrored = Property(bool, lambda self: STORE.mirrored, _set_mirrored, notify=screensMirroredChanged)
    historyBlacklistedApplications = Property("QStringList", lambda self: [], notify=settingsChanged)
    historyBlacklistedServices = Property("QStringList", lambda self: [], notify=settingsChanged)
    lowPriorityHistory = Property(bool, lambda self: False, notify=settingsChanged)
    jobsInNotifications = Property(bool, lambda self: True, notify=settingsChanged)
    live = Property(bool, lambda self: True, notify=liveChanged)
    dirty = Property(bool, lambda self: False, notify=dirtyChanged)

    @Slot()
    def save(self):
        log_call("Settings.save")

    @Slot()
    def revokeApplicationInhibitions(self):
        log_call("Settings.revokeApplicationInhibitions")
        STORE.by_app = False
        STORE.settingsChanged.emit()


class NotificationServer(QObject):
    validChanged = Signal()
    valid = Property(bool, lambda self: True, notify=validChanged)


def fake_notifications():
    def n(i, app, app_name, app_icon, summary, body, minutes, expired, icon=""):
        return {"id": i, "app": app, "appName": app_name, "appIcon": app_icon, "summary": summary, "body": body,
                "created": NOW.addSecs(-60 * minutes), "expired": expired, "icon": icon, "defaultAction": True}
    return [
        n(101, "firefox-esr", "Firefox ESR", "firefox-esr", "Download complete",
          "autumn-wallpapers.zip — 24 MB", 2, False),
        n(102, "org.kde.discover", "Discover", "plasmadiscover", "Updates available",
          "12 packages can be updated, including <b>firefox-esr</b> and <b>linux-image</b>.", 5, False),
        n(103, "firefox-esr", "Firefox ESR", "firefox-esr", "Download complete",
          "harvest-recipes.pdf — 1.2 MB", 41, True),
    ]


def register_mocks(app):
    global STORE
    STORE = SettingsStore()
    uri = "org.kde.notificationmanager"
    qmlRegisterType(Notifications, uri, 1, 0, "Notifications")
    qmlRegisterType(NotificationSettings, uri, 1, 0, "Settings")
    qmlRegisterSingletonInstance(NotificationServer, uri, 1, 0, "Server", NotificationServer(app))


# --- helpers -----------------------------------------------------------------

def config_defaults():
    ns = {"k": "http://www.kde.org/standards/kcfg/1.0"}
    tree = ET.parse(os.path.join(PKG, "contents", "config", "main.xml"))
    out = {}
    for e in tree.getroot().iter("{http://www.kde.org/standards/kcfg/1.0}entry"):
        d = e.find("k:default", ns)
        text = d.text if d is not None else None
        if e.get("type") == "Bool":
            text = (text or "").strip().lower() == "true"
        out[e.get("name")] = text
    return out


SYMBOLIC_ALIASES = {
    "notifications": "preferences-system-notifications",
    "notifications-disabled": "notifications-disabled",
    "preferences-desktop-notification": "preferences-system-notifications",
    "go-next": "go-next", "go-previous": "go-previous", "go-up": "go-up", "go-down": "go-down",
    "window-close": "window-close",
}
COLOR_ALIASES = {"firefox-esr": "browser", "plasmadiscover": "system-software-update"}


def icon_index(tmpdir, color="#F3E6D6"):
    idx = {}
    for theme in ["Humanity", "Adwaita", "hicolor"]:
        found = {}
        for dirpath, _, files in os.walk(os.path.join("/usr/share/icons", theme)):
            for f in files:
                stem, ext = os.path.splitext(f)
                if ext not in (".svg", ".png"):
                    continue
                score = 0 if ext == ".svg" else 1000
                for part in dirpath.split(os.sep):
                    num = part.split("x")[0].split("@")[0]
                    if num.isdigit():
                        score += min(int(num), 256)
                if "symbolic" in dirpath:
                    score -= 2000
                if stem not in found or score > found[stem][0]:
                    found[stem] = (score, os.path.join(dirpath, f))
        for stem, (_, path) in found.items():
            idx.setdefault(stem, path)
    for name, target in COLOR_ALIASES.items():
        if target in idx:
            idx[name] = idx[target]
    symbolic = {}
    for dirpath, _, files in os.walk("/usr/share/icons/Adwaita/symbolic"):
        for f in files:
            if f.endswith("-symbolic.svg"):
                symbolic.setdefault(f[:-len("-symbolic.svg")], os.path.join(dirpath, f))
    for name, stem in SYMBOLIC_ALIASES.items():
        src = symbolic.get(stem)
        if not src:
            continue
        dst = os.path.join(tmpdir, stem + "-symbolic.svg")
        if not os.path.exists(dst):
            svg = open(src, encoding="utf-8").read()
            svg = re.sub(r"#[0-9a-fA-F]{6}\b|#[0-9a-fA-F]{3}\b", color, svg)
            svg = re.sub(r"<svg\b", f'<svg fill="{color}"', svg, count=1)
            open(dst, "w", encoding="utf-8").write(svg)
        idx[name] = dst
        idx[name + "-symbolic"] = dst
    return idx


def process(ms=150):
    loop = QEventLoop()
    QTimer.singleShot(ms, loop.quit)
    loop.exec()


def walk(item):
    yield item
    for child in item.childItems():
        yield from walk(child)


def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)


def main():
    global MOCK_CLOCK
    os.makedirs(SCREENS, exist_ok=True)
    qInstallMessageHandler(handler)
    app = QGuiApplication(sys.argv)
    QIcon.setThemeSearchPaths(["/usr/share/icons"])
    QIcon.setThemeName("Humanity")
    register_mocks(app)
    Notifications.STORE[:] = fake_notifications()
    Notifications.LAST_READ = NOW.addSecs(-3600)

    tmp = tempfile.TemporaryDirectory(prefix="clock-icons-")
    defaults = config_defaults()
    check(defaults.get("showDate") is True and defaults.get("showSeconds") is False,
          f"main.xml defaults ({defaults})")
    config = QQmlPropertyMap(app)
    for k, v in defaults.items():
        config.insert(k, v)

    view = QQuickView()
    engine = view.engine()
    engine.addImportPath(MOCKS)
    i18n = I18n()
    log = MockLog()
    MOCK_CLOCK = MockClock()
    ctx = engine.rootContext()
    ctx.setContextObject(i18n)
    ctx.setContextProperty("mockIconPaths", icon_index(tmp.name))
    ctx.setContextProperty("mockConfig", config)
    ctx.setContextProperty("mockLog", log)
    ctx.setContextProperty("mockClock", MOCK_CLOCK)
    view.setResizeMode(QQuickView.SizeRootObjectToView)
    view.resize(900, 940)
    view.setSource(QUrl.fromLocalFile(os.path.join(HERE, "TestHost.qml")))
    if view.status() != QQuickView.Ready:
        for e in view.errors():
            print("ERROR", e.toString())
        sys.exit(2)
    view.show()
    view.requestActivate()
    process(400)

    host = view.rootObject()
    applet = host.property("applet")
    check(applet is not None, "main.qml loaded as the PlasmoidItem")
    if applet is None:
        sys.exit(2)
    backend = host.property("backend")
    button = applet.property("compactRepresentationItem")

    def center(item):
        return item.mapToScene(QPointF(item.width() / 2, item.height() / 2)).toPoint()

    def click_at(pt, btn=Qt.LeftButton):
        QTest.mouseClick(view, btn, Qt.NoModifier, pt)
        process(250)

    def click(item, btn=Qt.LeftButton):
        click_at(center(item), btn)

    def find(name, root=None):
        for i in walk(root or view.contentItem()):
            if i.objectName() == name and i.isVisible():
                return i
        return None

    def shot(name, rect=None):
        process(450)
        img = view.grabWindow()
        if rect is not None:
            img = img.copy(rect)
        path = os.path.join(SCREENS, name)
        img.save(path)
        print("saved", path, img.width(), "x", img.height())

    def flyout_rect():
        full = applet.property("fullRepresentationItem")
        tl = full.mapToScene(QPointF(0, 0)).toPoint()
        btl = button.mapToScene(QPointF(0, 0)).toPoint()
        left = tl.x() - 30
        top = tl.y() - 30
        right = view.width()
        bottom = btl.y() + int(button.height())
        return QRect(left, top, right - left, bottom - top)

    def cards():
        return [i for i in walk(view.contentItem())
                if i.metaObject().className().startswith("NotificationCard") and i.isVisible()]

    # --- panel button
    time_label, date_label = find("timeLabel", button), find("dateLabel", button)
    check(time_label is not None and date_label is not None, "two-line clock: time and date labels")
    if time_label and date_label:
        t, d = time_label.property("text"), date_label.property("text")
        check(("14:32" in t or "2:32" in t) and ("2026" in d or "26" in d) and "9" in d,
              f"clock shows the mocked time and date ({t!r} / {d!r})")
    badge = find("statusBadge", button)
    check(badge is not None and backend.property("unreadCount") == 3, f"unread badge shows 3 ({backend.property('unreadCount')})")
    shot("button.png", QRect(view.width() - 260, view.height() - 64, 260, 64))

    # --- flyout with 3 notifications
    click(button)
    check(applet.property("expanded") is True, "clicking the clock opens the flyout")
    process(400)
    rows = cards()
    kinds = [("group" if c.property("isGroup") else ("child" if c.property("inGroup") else "single")) for c in rows]
    check(kinds == ["group", "child", "child", "single"],
          f"history grouped like GroupApplicationsFlat: Firefox group (2) then Discover ({kinds})")
    month = find("monthTitle")
    today = find("todayCell")
    check(today is not None, "today is highlighted in the month grid")
    longdate = find("longDate")
    check(longdate is not None and "2026" in longdate.property("text"), f"long date header ({longdate.property('text') if longdate else None})")
    shot("flyout.png", flyout_rect())

    # --- month navigation
    cal_title = lambda: [c for c in walk(month) if c.metaObject().className().startswith("Label")][0].property("text")
    first_title = cal_title()
    click(find("nextMonth"))
    second_title = cal_title()
    check(first_title != second_title and "2027" in second_title, f"next month ({first_title} -> {second_title})")
    check(find("todayCell") is None, "no today highlight in January")
    click(find("monthTitle"))
    check(cal_title() == first_title and find("todayCell") is not None, "clicking the month title returns to today")

    # --- close one notification (hover shows the close button)
    discover = [c for c in cards() if not c.property("isGroup") and not c.property("inGroup")][0]
    QTest.mouseMove(view, center(discover))
    process(250)
    close_btn = find("closeNotification", discover)
    check(close_btn is not None, "hovering a card shows its close button")
    if close_btn:
        CALLS.clear()
        click(close_btn)
        process(300)
        check(called("Notifications.close") == [("Notifications.close", 102)],
              f"close button -> Notifications.close(index) ({CALLS})")
        check(len(cards()) == 3, f"Discover notification removed ({len(cards())} rows left)")
    Notifications.STORE[:] = fake_notifications()
    Notifications.changed()
    process(300)

    # --- DND switch
    dnd = find("dndSwitch")
    CALLS.clear()
    click(dnd)
    days = QDateTime.currentDateTime().daysTo(STORE.until) if STORE.until.isValid() else 0
    check(days >= 364 and ("Settings.save",) in CALLS and dnd.property("checked"),
          f"DND switch -> Settings.notificationsInhibitedUntil ≈ +1 year, saved ({days} days)")
    check(backend.property("dndOn") is True, "backend reports DND on")
    click(dnd)
    check(not STORE.until.isValid() and ("Settings.revokeApplicationInhibitions",) in CALLS
          and not dnd.property("checked"), "DND switch off -> inhibitions revoked")

    # an application inhibition (e.g. a presentation) also shows as DND
    STORE.by_app = True
    STORE.settingsChanged.emit()
    process(150)
    check(find("dndSwitch").property("checked"), "app-requested inhibition shows DND on (Globals.qml logic)")
    click(find("dndSwitch"))
    check(not STORE.by_app and not find("dndSwitch").property("checked"), "switching off revokes app inhibitions")

    # --- Clear all
    CALLS.clear()
    click(find("clearAll"))
    process(400)
    check(("Notifications.clear", 2) in CALLS, f"Clear all -> Notifications.clear(ClearExpired) ({CALLS})")
    check(not Notifications.STORE and backend.property("count") == 0,
          f"Clear all also closes the non-expired notifications ({len(Notifications.STORE)} left)")
    check(find("emptyState") is not None and find("clearAll") is None, "empty state shown, Clear all hidden")
    shot("flyout-empty.png", flyout_rect())

    # --- closing marks everything read
    Notifications.STORE[:] = fake_notifications()
    Notifications.changed()
    process(200)
    CALLS.clear()
    click(button)
    check(applet.property("expanded") is False, "second click closes the flyout")
    check(bool(called("Notifications.lastRead")), f"closing the flyout resets lastRead (mark as read) ({CALLS})")

    # --- seconds option
    config.insert("showSeconds", True)
    MOCK_CLOCK.set_now(NOW.addSecs(7))
    process(200)
    t = find("timeLabel", button).property("text")
    check(t.count(":") == 2, f"showSeconds shows seconds ({t!r})")

    env_noise = ("QFont::setPixelSize", "/usr/share/icons/")
    noisy = [m for k, m in messages if k in ("warning", "critical", "fatal")
             and not any(n in m for n in env_noise)]
    print(f"\n{len(noisy)} QML warning(s)/error(s)")
    for m in noisy:
        print("  ", m)
    print(f"{len(failures)} failed check(s)")
    for f in failures:
        print("   FAILED:", f)
    view.setSource(QUrl())
    del view
    sys.exit(1 if failures or noisy else 0)


if __name__ == "__main__":
    main()
