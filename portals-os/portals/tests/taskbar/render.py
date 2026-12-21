#!/usr/bin/env python3
"""Offscreen render + interaction test for the org.portals.taskbar plasmoid.

Loads contents/ui/TaskBar.qml (the applet's visible content) through
TestHost.qml with mock KDE QML modules from ./mocks and a Python
MockTasksModel standing in for TaskManager.TasksModel (a real
QAbstractItemModel tree, so makeModelIndex()/rowCount()/data() and the
DelegateModel rootIndex used by the group popup work as with the real
model). Drives clicks / menus / drag and writes screenshots to ./screens/.

Usage:  python3 tests/taskbar/render.py        (needs PySide6)
Exit status is non-zero if a check fails or QML reported warnings/errors.
"""
import os
import sys
import xml.etree.ElementTree as ET

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
os.environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")

from PySide6.QtCore import (QAbstractItemModel, QByteArray, QEventLoop, QModelIndex, QObject, QPoint, QPointF,
                            Property, Qt, QTimer, QUrl, QtMsgType, Signal, Slot, qInstallMessageHandler)
from PySide6.QtGui import QGuiApplication, QIcon
from PySide6.QtQuick import QQuickView
from PySide6.QtTest import QTest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
PKG = os.path.join(ROOT, "share", "plasma", "plasmoids", "org.portals.taskbar")
SCREENS = os.path.join(HERE, "screens")
MOCKS = os.path.join(HERE, "mocks")

messages = []   # (kind, text)
failures = []


def handler(mode, context, message):
    kind = {QtMsgType.QtDebugMsg: "debug", QtMsgType.QtInfoMsg: "info",
            QtMsgType.QtWarningMsg: "warning", QtMsgType.QtCriticalMsg: "critical",
            QtMsgType.QtFatalMsg: "fatal"}.get(mode, "other")
    where = f" ({context.file}:{context.line})" if context.file else ""
    messages.append((kind, message + where))
    print(f"[qml {kind}] {message}{where}", flush=True)


class I18n(QObject):
    """Stand-in for KLocalizedContext (i18n/i18nc as context functions)."""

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
    def i18nc(self, ctx, t, *args):
        return self._sub(t, args)


# --- TaskManager.TasksModel stand-in -----------------------------------------

ROLE_NAMES = ["AppId", "AppName", "GenericName", "LauncherUrl", "LauncherUrlWithoutIcon", "WinIdList",
              "MimeType", "MimeData", "IsWindow", "IsStartup", "IsLauncher", "HasLauncher", "IsGroupParent",
              "ChildCount", "IsGroupable", "IsActive", "IsClosable", "IsMovable", "IsResizable", "IsMaximizable",
              "IsMaximized", "IsMinimizable", "IsMinimized", "IsKeepAbove", "IsKeepBelow", "IsFullScreenable",
              "IsFullScreen", "IsShadeable", "IsShaded", "IsVirtualDesktopsChangeable", "VirtualDesktops",
              "IsOnAllVirtualDesktops", "Geometry", "ScreenGeometry", "Activities", "IsDemandingAttention",
              "SkipTaskbar", "SkipPager", "AppPid", "StackingOrder", "LastActivated",
              "ApplicationMenuServiceName", "ApplicationMenuObjectPath", "IsHidden", "CanLaunchNewInstance"]
ROLES = {name: int(Qt.UserRole) + 1 + i for i, name in enumerate(ROLE_NAMES)}
ROLE_BY_ID = {v: k for k, v in ROLES.items()}


class MockTasksModel(QAbstractItemModel):
    """Behaves like TasksModel with groupMode=GroupApplications, sortMode=SortManual,
    separateLaunchers, launchInPlace and hideActivatedLaunchers (icontasks setup):
    pinned launchers first (a running pinned app replaces its launcher), then
    running unpinned apps; an app with >1 window becomes a group parent."""

    launcherListChanged = Signal()
    countChanged = Signal()

    def __init__(self, apps, windows, launchers):
        super().__init__()
        self.apps = apps              # appId -> dict(name, icon, url)
        self.windows = windows        # list of dict(wid, app, title, active, minimized, attention)
        self._launchers = list(launchers)
        self.unpinned_order = []      # appIds of running unpinned apps, in order
        self.calls = []               # (method, row, childRow / url)
        self.rows = []
        self._rebuild()

    # -- structure
    def _app_for_url(self, url):
        for app_id, a in self.apps.items():
            if a["url"] == url:
                return app_id
        return None

    def _rebuild(self):
        rows = []
        pinned_apps = [self._app_for_url(u) for u in self._launchers]
        for url, app_id in zip(self._launchers, pinned_apps):
            wins = [w for w in self.windows if w["app"] == app_id]
            rows.append({"app": app_id, "url": url, "wins": wins, "pinned": True})
        running = []
        for w in self.windows:
            if w["app"] not in pinned_apps and w["app"] not in running:
                running.append(w["app"])
        self.unpinned_order = [a for a in self.unpinned_order if a in running] + \
            [a for a in running if a not in self.unpinned_order]
        for app_id in self.unpinned_order:
            rows.append({"app": app_id, "url": self.apps[app_id]["url"],
                         "wins": [w for w in self.windows if w["app"] == app_id], "pinned": False})
        self.rows = rows

    def _reset(self):
        self.beginResetModel()
        self._rebuild()
        self.endResetModel()
        self.countChanged.emit()

    def _refresh(self):
        self._rebuild()
        if self.rows:
            self.dataChanged.emit(self.index(0, 0), self.index(len(self.rows) - 1, 0))
            for r, row in enumerate(self.rows):
                if len(row["wins"]) > 1:
                    p = self.index(r, 0)
                    self.dataChanged.emit(self.index(0, 0, p), self.index(len(row["wins"]) - 1, 0, p))

    # -- QAbstractItemModel
    def roleNames(self):
        names = {int(Qt.DisplayRole): QByteArray(b"display"), int(Qt.DecorationRole): QByteArray(b"decoration")}
        for name, rid in ROLES.items():
            names[rid] = QByteArray(name.encode())
        return names

    def index(self, row, column=0, parent=QModelIndex()):
        if column != 0 or row < 0:
            return QModelIndex()
        if not parent.isValid():
            return self.createIndex(row, 0, 0) if row < len(self.rows) else QModelIndex()
        prow = parent.row()
        if parent.internalId() == 0 and prow < len(self.rows) and len(self.rows[prow]["wins"]) > 1 \
                and row < len(self.rows[prow]["wins"]):
            return self.createIndex(row, 0, prow + 1)
        return QModelIndex()

    def parent(self, index=QModelIndex()):
        if not index.isValid() or index.internalId() == 0:
            return QModelIndex()
        return self.createIndex(index.internalId() - 1, 0, 0)

    def rowCount(self, parent=QModelIndex()):
        if not parent.isValid():
            return len(self.rows)
        if parent.internalId() == 0 and parent.row() < len(self.rows):
            n = len(self.rows[parent.row()]["wins"])
            return n if n > 1 else 0
        return 0

    def columnCount(self, parent=QModelIndex()):
        return 1

    def _resolve(self, index):
        """-> (row dict, window dict or None for parent rows)"""
        if not index.isValid():
            return None, None
        if index.internalId() == 0:
            return self.rows[index.row()], None
        row = self.rows[index.internalId() - 1]
        return row, row["wins"][index.row()]

    def data(self, index, role=Qt.DisplayRole):
        row, win = self._resolve(index)
        if row is None:
            return None
        app = self.apps[row["app"]]
        wins = [win] if win else row["wins"]
        launcher = not wins
        group = win is None and len(wins) > 1
        role = int(role)
        if role == int(Qt.DisplayRole):
            return app["name"] if launcher or group else wins[0]["title"]
        if role == int(Qt.DecorationRole):
            return app["icon"]
        name = ROLE_BY_ID.get(role)
        url = QUrl(row["url"])
        values = {
            "AppId": row["app"], "AppName": app["name"], "GenericName": app.get("generic", ""),
            "LauncherUrl": url, "LauncherUrlWithoutIcon": url,
            "WinIdList": [w["wid"] for w in wins],
            "IsWindow": not launcher, "IsStartup": False, "IsLauncher": launcher,
            "HasLauncher": row["pinned"], "IsGroupParent": group,
            "ChildCount": len(wins) if group else 0, "IsGroupable": True,
            "IsActive": any(w["active"] for w in wins),
            "IsClosable": not launcher, "IsMinimizable": not launcher,
            "IsMinimized": bool(wins) and all(w["minimized"] for w in wins),
            "IsDemandingAttention": any(w["attention"] for w in wins),
            "CanLaunchNewInstance": True,
        }
        return values.get(name)

    # -- TasksModel properties
    def _get_launchers(self):
        return self._launchers

    def _set_launchers(self, value):
        value = list(value)
        if value != self._launchers:
            self._launchers = value
            self._reset()
            self.launcherListChanged.emit()

    launcherList = Property("QStringList", _get_launchers, _set_launchers, notify=launcherListChanged)
    count = Property(int, lambda self: len(self.rows), notify=countChanged)
    sortMode = Property(int, lambda self: 1, constant=True)       # SortManual
    groupMode = Property(int, lambda self: 1, constant=True)      # GroupApplications
    anyTaskDemandsAttention = Property(bool, lambda self: any(w["attention"] for w in self.windows),
                                       notify=countChanged)

    # -- TasksModel invokables
    @Slot(int, result=QModelIndex)
    @Slot(int, int, result=QModelIndex)
    def makeModelIndex(self, row, child_row=-1):
        parent = self.index(row, 0)
        return parent if child_row < 0 else self.index(child_row, 0, parent)

    def _log(self, name, index):
        if index.isValid() and index.internalId() != 0:
            entry = (name, index.internalId() - 1, index.row())
        else:
            entry = (name, index.row(), -1)
        self.calls.append(entry)
        print("  model call:", entry, flush=True)

    def _wins(self, index):
        row, win = self._resolve(index)
        return [] if row is None else ([win] if win else row["wins"])

    @Slot(QModelIndex)
    def requestActivate(self, index):
        self._log("requestActivate", index)
        wins = self._wins(index)
        if wins:
            for w in self.windows:
                w["active"] = False
            wins[0]["active"] = True
            wins[0]["minimized"] = False
            wins[0]["attention"] = False
            self._refresh()

    @Slot(QModelIndex)
    def requestNewInstance(self, index):
        self._log("requestNewInstance", index)

    @Slot(QModelIndex)
    def requestToggleMinimized(self, index):
        self._log("requestToggleMinimized", index)
        for w in self._wins(index):
            w["minimized"] = not w["minimized"]
            if w["minimized"]:
                w["active"] = False
        self._refresh()

    @Slot(QModelIndex)
    def requestClose(self, index):
        self._log("requestClose", index)
        doomed = {id(w) for w in self._wins(index)}
        self.windows = [w for w in self.windows if id(w) not in doomed]
        self._reset()

    @Slot(QUrl, result=bool)
    def requestAddLauncher(self, url):
        self.calls.append(("requestAddLauncher", url.toString(), -1))
        if url.toString() in self._launchers:
            return False
        self._set_launchers(self._launchers + [url.toString()])
        return True

    @Slot(QUrl, result=bool)
    def requestRemoveLauncher(self, url):
        self.calls.append(("requestRemoveLauncher", url.toString(), -1))
        if url.toString() not in self._launchers:
            return False
        # an unpinned running app stays, at the front of the running ones
        app_id = self._app_for_url(url.toString())
        if any(w["app"] == app_id for w in self.windows):
            self.unpinned_order.insert(0, app_id)
        self._set_launchers([u for u in self._launchers if u != url.toString()])
        return True

    @Slot(QUrl, result=int)
    def launcherPosition(self, url):
        try:
            return self._launchers.index(url.toString())
        except ValueError:
            return -1

    @Slot(int, int, result=bool)
    def move(self, row, new_pos):
        self.calls.append(("move", row, new_pos))
        if row == new_pos or not (0 <= row < len(self.rows)) or not (0 <= new_pos < len(self.rows)):
            return False
        dest = new_pos + 1 if new_pos > row else new_pos
        if not self.beginMoveRows(QModelIndex(), row, row, QModelIndex(), dest):
            return False
        self.rows.insert(new_pos, self.rows.pop(row))
        self.endMoveRows()
        return True

    @Slot()
    def syncLaunchers(self):
        self.calls.append(("syncLaunchers", -1, -1))
        order = [r["url"] for r in self.rows if r["pinned"]]
        if order != self._launchers:
            self._launchers = order
            self.launcherListChanged.emit()

    def called(self, name):
        return [c for c in self.calls if c[0] == name]


# --- helpers -----------------------------------------------------------------

def config_defaults():
    ns = {"k": "http://www.kde.org/standards/kcfg/1.0"}
    tree = ET.parse(os.path.join(PKG, "contents", "config", "main.xml"))
    out = {}
    for e in tree.getroot().iter("{http://www.kde.org/standards/kcfg/1.0}entry"):
        d = e.find("k:default", ns)
        out[e.get("name")] = d.text if d is not None else None
    return out


def icon_index():
    """Map icon names -> file from locally installed themes (for nicer mock icons)."""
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
                if "symbolic" in dirpath and not stem.endswith("symbolic"):
                    score -= 2000
                if stem not in found or score > found[stem][0]:
                    found[stem] = (score, os.path.join(dirpath, f))
        for stem, (_, path) in found.items():
            idx.setdefault(stem, path)
    aliases = {"firefox-esr": "browser", "window-pin": "bookmark-new", "window-unpin": "list-remove",
               "portals-apps": "applications-other"}
    for name, target in aliases.items():
        if name not in idx and target in idx:
            idx[name] = idx[target]
    # the Dimensions icon ships with Portals (share/dimensions), not with the icon theme
    idx.setdefault("portals-dimensions", os.path.join(ROOT, "share", "dimensions", "portals-dimensions.svg"))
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
    os.makedirs(SCREENS, exist_ok=True)
    qInstallMessageHandler(handler)
    app = QGuiApplication(sys.argv)
    QIcon.setThemeSearchPaths(["/usr/share/icons"])
    QIcon.setThemeName("Humanity")
    QIcon.setFallbackThemeName("hicolor")

    defaults = config_defaults()
    default_launchers = [u for u in (defaults.get("launchers") or "").split(",") if u]
    check(default_launchers == ["applications:portals-files.desktop", "applications:portals-dimensions.desktop",
                                "applications:portals-terminal.desktop", "applications:portals-apps.desktop"],
          f"main.xml default launchers ({default_launchers})")

    apps = {
        "portals-files": {"name": "Files", "icon": "system-file-manager", "url": default_launchers[0]},
        "portals-dimensions": {"name": "Dimensions", "icon": "portals-dimensions", "url": default_launchers[1]},
        "portals-terminal": {"name": "Terminal", "icon": "utilities-terminal", "url": default_launchers[2]},
        "org.kde.kate": {"name": "Kate", "icon": "accessories-text-editor",
                         "url": "applications:org.kde.kate.desktop"},
        "org.kde.elisa": {"name": "Elisa", "icon": "audio-player", "url": "applications:org.kde.elisa.desktop"},
    }

    def win(wid, app_id, title, active=False, minimized=False, attention=False):
        return dict(wid=wid, app=app_id, title=title, active=active, minimized=minimized, attention=attention)

    windows = [
        win(1, "portals-files", "Home — Files", active=True),
        win(2, "portals-files", "Downloads — Files"),
        win(3, "org.kde.kate", "notes.md — Kate", attention=True),
        win(4, "org.kde.elisa", "Elisa — Autumn Leaves", minimized=True),
    ]
    model = MockTasksModel(apps, windows, default_launchers[:3])

    view = QQuickView()
    engine = view.engine()
    engine.addImportPath(MOCKS)
    i18n = I18n()
    ctx = engine.rootContext()
    ctx.setContextObject(i18n)
    ctx.setContextProperty("mockTasksModel", model)
    ctx.setContextProperty("mockIconPaths", icon_index())
    view.setResizeMode(QQuickView.SizeRootObjectToView)
    view.resize(900, 56)
    view.setSource(QUrl.fromLocalFile(os.path.join(HERE, "TestHost.qml")))
    if view.status() != QQuickView.Ready:
        for e in view.errors():
            print("ERROR", e.toString())
        sys.exit(2)
    view.show()
    process(400)

    host = view.rootObject()
    bar = host.property("bar")

    def tasks():
        out = [i for i in walk(bar) if i.metaObject().className().startswith("TaskButton")]
        return sorted(out, key=lambda t: t.property("index"))

    def task(name):
        for t in tasks():
            if t.property("mainText") == name:
                return t
        return None

    def center(item):
        return item.mapToScene(QPointF(item.width() / 2, item.height() / 2)).toPoint()

    def click(item, button=Qt.LeftButton):
        QTest.mouseClick(view, button, Qt.NoModifier, center(item))
        process(200)

    def shot(name):
        process(450)
        img = view.grabWindow()
        path = os.path.join(SCREENS, name)
        img.save(path)
        print("saved", path, img.width(), "x", img.height())

    def popup_items(text=None):
        found = []
        for i in walk(view.contentItem()):
            cls = i.metaObject().className()
            if cls.startswith("MenuItem") and i.isVisible() and (text is None or i.property("text") == text):
                found.append(i)
        return found

    def last_call():
        return model.calls[-1] if model.calls else None

    # --- layout
    names = [t.property("mainText") for t in tasks()]
    check(names == ["Files", "Dimensions", "Terminal", "Kate", "Elisa"],
          f"pinned launchers first, then running unpinned apps ({names})")
    dol = task("Files")
    check(dol.property("isGroup") and dol.property("isActive") and dol.property("pinned"),
          "Dolphin is a pinned, active group of 2 windows")
    check(task("Kate").property("demandsAttention") and task("Elisa").property("isMinimized"),
          "Kate demands attention, Elisa is minimized")
    check(not task("Dimensions").property("running"), "Dimensions is a launcher only (no pill)")
    check(abs(bar.property("iconSize") - round(56 * 0.56)) <= 1, f"icon size follows thickness ({bar.property('iconSize')})")
    shot("bar.png")

    # --- taller window for popups
    view.resize(900, 400)
    process(300)

    # hover tooltip with both window titles
    QTest.mouseMove(view, center(task("Files")))
    process(700)
    sub = task("Files").property("subText")
    check(sub == "Home — Files\nDownloads — Files", f"tooltip lists the group's window titles ({sub!r})")
    shot("hover.png")
    QTest.mouseMove(view, QPoint(20, 20))
    process(200)

    # --- group popup
    model.calls.clear()
    click(task("Files"))
    titles = []
    for i in walk(view.contentItem()):
        if i.metaObject().className().startswith("Label") and i.isVisible() and "Files" in (i.property("text") or ""):
            titles.append(i)
    check(len(titles) == 2 and bar.property("groupPopupOpen") and not model.calls, f"click group -> popup with 2 windows, no activation ({len(titles)})")
    shot("group.png")
    if titles:
        QTest.mouseClick(view, Qt.LeftButton, Qt.NoModifier,
                         titles[1].mapToScene(QPointF(titles[1].width() / 2, titles[1].height() / 2)).toPoint())
        process(250)
        check(last_call() and last_call() == ("requestActivate", 0, 1),
              f"popup row click -> requestActivate(child 1) ({last_call()})")
        check(not bar.property("groupPopupOpen"), "popup closes after choosing a window")

    # --- left click on an inactive window task -> requestActivate
    model.calls.clear()
    click(task("Kate"))
    check(last_call() and last_call()[:2] == ("requestActivate", 3), f"click inactive Kate -> requestActivate ({last_call()})")
    check(task("Kate").property("isActive") and not task("Kate").property("demandsAttention"), "Kate now active")
    # ... and again (now active) -> requestToggleMinimized
    model.calls.clear()
    click(task("Kate"))
    check(last_call() and last_call()[:2] == ("requestToggleMinimized", 3),
          f"click active Kate -> requestToggleMinimized ({last_call()})")
    # minimized Elisa -> toggle minimized + activate (as upstream tools.js)
    model.calls.clear()
    click(task("Elisa"))
    check([c[0] for c in model.calls] == ["requestToggleMinimized", "requestActivate"],
          f"click minimized Elisa -> unminimize + activate ({model.calls})")
    # launcher -> requestActivate (starts the app)
    model.calls.clear()
    click(task("Dimensions"))
    check(last_call() and last_call()[:2] == ("requestActivate", 1), f"click launcher -> requestActivate ({last_call()})")

    # --- middle click -> requestNewInstance
    model.calls.clear()
    click(task("Terminal"), Qt.MiddleButton)
    check(last_call() and last_call()[:2] == ("requestNewInstance", 2), f"middle-click -> requestNewInstance ({last_call()})")

    # --- context menu on Dolphin
    click(task("Files"), Qt.RightButton)
    shot("context.png")
    labels = [i.property("text") for i in popup_items()]
    check(labels == ["New window", "Unpin from taskbar", "Close all windows"], f"menu entries for a pinned group ({labels})")
    unpin = popup_items("Unpin from taskbar")
    if unpin:
        model.calls.clear()
        click(unpin[0])
        process(300)
        url = "applications:portals-files.desktop"
        check(model.called("requestRemoveLauncher") == [("requestRemoveLauncher", url, -1)],
              f"Unpin -> requestRemoveLauncher ({model.calls})")
        cfg = list(host.property("configLaunchers") or [])
        check(url not in model.launcherList and url not in cfg and len(cfg) == 2,
              f"Unpin updates launcherList and config ({cfg})")
        names = [t.property("mainText") for t in tasks()]
        check(names[:2] == ["Dimensions", "Terminal"] and "Files" in names[2:], f"Dolphin moved after pinned ({names})")
        check(not bar.property("contextMenuOpen"), "context menu closed")

    # Pin it back via the menu
    click(task("Files"), Qt.RightButton)
    pin = popup_items("Pin to taskbar")
    check(bool(pin), "unpinned app offers 'Pin to taskbar'")
    if pin:
        click(pin[0])
        process(300)
        check(list(host.property("configLaunchers"))[-1] == "applications:portals-files.desktop",
              "Pin appends to launchers config")

    # --- Close via context menu on Kate
    click(task("Kate"), Qt.RightButton)
    close = popup_items("Close window")
    check(bool(close), "single window menu has 'Close window'")
    if close:
        model.calls.clear()
        click(close[0])
        process(300)
        check(model.called("requestClose") == [("requestClose", 3, -1)], f"Close -> requestClose ({model.calls})")
        check(task("Kate") is None, "Kate is gone after close")

    # launcher menu has no close entry
    click(task("Terminal"), Qt.RightButton)
    labels = [i.property("text") for i in popup_items()]
    check(labels == ["New window", "Unpin from taskbar"], f"launcher menu entries ({labels})")
    QTest.keyClick(view, Qt.Key_Escape)
    process(250)

    # --- drag Konsole onto Dimensions -> reorder pinned launchers + config
    src, dst = center(task("Terminal")), center(task("Dimensions"))
    model.calls.clear()
    QTest.mousePress(view, Qt.LeftButton, Qt.NoModifier, src)
    for k in range(1, 11):
        QTest.mouseMove(view, QPoint(src.x() + (dst.x() - src.x()) * k // 10, src.y()))
        process(30)
    QTest.mouseRelease(view, Qt.LeftButton, Qt.NoModifier, dst)
    process(300)
    cfg = list(host.property("configLaunchers"))
    check(cfg[:2] == ["applications:portals-terminal.desktop", "applications:portals-dimensions.desktop"]
          and ("syncLaunchers", -1, -1) in model.calls,
          f"drag reorders pinned launchers and saves them ({cfg})")
    check(not model.called("requestActivate"), "drag does not activate")

    env_noise = ("QFont::setPixelSize", "/usr/share/icons/")
    noisy = [m for k, m in messages if k in ("warning", "critical", "fatal")
             and not any(n in m for n in env_noise)]
    print(f"\n{len(noisy)} QML warning(s)/error(s)")
    for m in noisy:
        print("  ", m)
    print(f"{len(failures)} failed check(s)")
    sys.exit(1 if failures or noisy else 0)


if __name__ == "__main__":
    main()
