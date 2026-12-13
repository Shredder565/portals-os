"""The taskbar's model: pinned apps and open windows, grouped by app.

Same roles and invokables as Plasma's TaskManager.TasksModel as the
org.portals.taskbar widget sets it up (icontasks: manual sort, grouped by
application, launchers in place, running pinned apps take their
launcher's slot), so TaskBar.qml / TaskButton.qml / GroupPopup.qml work
unchanged. Windows come from a WindowBackend (toplevels.py on wlroots
compositors; FakeWindows in tests).
"""
from PySide6.QtCore import (QAbstractItemModel, QByteArray, QModelIndex, QObject, Property, Qt,
                            QUrl, Signal, Slot)

ROLE_NAMES = ["AppId", "AppName", "GenericName", "LauncherUrl", "LauncherUrlWithoutIcon", "WinIdList",
              "MimeType", "MimeData", "IsWindow", "IsStartup", "IsLauncher", "HasLauncher", "IsGroupParent",
              "ChildCount", "IsGroupable", "IsActive", "IsClosable", "IsMovable", "IsResizable",
              "IsMaximizable", "IsMaximized", "IsMinimizable", "IsMinimized", "IsKeepAbove", "IsKeepBelow",
              "IsFullScreenable", "IsFullScreen", "IsShadeable", "IsShaded", "IsVirtualDesktopsChangeable",
              "VirtualDesktops", "IsOnAllVirtualDesktops", "Geometry", "ScreenGeometry", "Activities",
              "IsDemandingAttention", "SkipTaskbar", "SkipPager", "AppPid", "StackingOrder", "LastActivated",
              "ApplicationMenuServiceName", "ApplicationMenuObjectPath", "IsHidden", "CanLaunchNewInstance"]
ROLES = {name: int(Qt.UserRole) + 1 + i for i, name in enumerate(ROLE_NAMES)}
ROLE_BY_ID = {v: k for k, v in ROLES.items()}


class Window:
    __slots__ = ("wid", "app_id", "title", "active", "minimized", "attention", "maximized", "outputs", "icon",
                 "skip")

    def __init__(self, wid, app_id="", title="", active=False, minimized=False, attention=False):
        self.wid, self.app_id, self.title = wid, app_id, title
        self.active, self.minimized, self.attention = active, minimized, attention
        self.maximized = False
        self.outputs = frozenset()     # names of the screens it is on (empty: unknown)
        self.icon = ""                 # icon name from the compositor (KWin), if any
        self.skip = False              # skip-taskbar (KWin)


def screen_for_rect(rect, screens):
    """The screen (name) a window rectangle (x, y, w, h) is mostly on;
    screens = [(name, (x, y, w, h))]."""
    if not rect:
        return None
    x, y, w, h = rect
    best, area = None, 0
    for name, (sx, sy, sw, sh) in screens:
        ix = max(0, min(x + w, sx + sw) - max(x, sx))
        iy = max(0, min(y + h, sy + sh) - max(y, sy))
        if ix * iy > area:
            best, area = name, ix * iy
    if best is None:
        cx, cy = x + w // 2, y + h // 2
        for name, (sx, sy, sw, sh) in screens:
            if sx <= cx < sx + sw and sy <= cy < sy + sh:
                return name
    return best


def qt_screens():
    from PySide6.QtGui import QGuiApplication
    out = []
    for s in QGuiApplication.screens():
        g = s.geometry()
        out.append((s.name(), (g.x(), g.y(), g.width(), g.height())))
    return out


class WindowBackend(QObject):
    """Interface + in-memory implementation (used by tests and as the
    no-window-list fallback). `changed(structural)` after every update."""
    changed = Signal(bool)

    def __init__(self, parent=None):
        super().__init__(parent)
        self.windows = []        # [Window] in stacking/creation order
        self.available = False

    def find(self, wid):
        for w in self.windows:
            if w.wid == wid:
                return w
        return None

    # requests (the compositor answers with state changes)
    def activate(self, wid):
        for w in self.windows:
            w.active = w.wid == wid
            if w.active:
                w.minimized = False
        self.changed.emit(False)

    def set_minimized(self, wid, minimized):
        w = self.find(wid)
        if w:
            w.minimized = minimized
            if minimized:
                w.active = False
            self.changed.emit(False)

    def close(self, wid):
        self.windows = [w for w in self.windows if w.wid != wid]
        self.changed.emit(True)

    def set_maximized(self, wid, maximized):
        w = self.find(wid)
        if w:
            w.maximized = maximized
            self.changed.emit(False)

    def show_desktop(self, show):
        """True if the compositor shows the desktop itself (KWin); else the
        shell minimizes the windows."""
        return False

    def toggle_show_desktop(self):
        return False

    # used by backends / tests
    def upsert(self, wid, **kw):
        w = self.find(wid)
        structural = w is None
        if w is None:
            w = Window(wid)
            self.windows.append(w)
        for k in ("app_id", "outputs", "skip"):
            if k in kw and kw[k] != getattr(w, k):
                structural = True
        if kw.get("active"):
            for o in self.windows:
                o.active = False
        for k, v in kw.items():
            setattr(w, k, v)
        self.changed.emit(structural)

    def remove(self, wid):
        if self.find(wid):
            self.windows = [w for w in self.windows if w.wid != wid]
            self.changed.emit(True)


class ForeignToplevelBackend(WindowBackend):
    """Windows from wlr-foreign-toplevel-management or, on KWin,
    org_kde_plasma_window_management (toplevels.py / plasmawindows.py), read
    when the Wayland socket is readable (QSocketNotifier).

    The screens a window is on: wl_output names from output_enter/leave
    (wlr), or the screen its geometry is on (KDE)."""

    def __init__(self, parent=None, client=None, screens=None):
        super().__init__(parent)
        from PySide6.QtCore import QSocketNotifier
        from . import toplevels
        self.client = client or toplevels.ForeignToplevelClient()
        self.screens = screens or qt_screens
        self.client.on_changed = self._on_changed
        self.client.on_closed = lambda t: self.remove(t.id)
        self.client.on_ready = self._on_ready
        self.client.on_finished = self._on_finished
        self.client.on_outputs = self.update_outputs
        self.notifier = QSocketNotifier(self.client.fileno(), QSocketNotifier.Read, self)
        self.notifier.activated.connect(self._readable)

    @property
    def protocol(self):
        return self.client.protocol

    def _outputs(self, t):
        if self.client.protocol == "kde":
            name = screen_for_rect(t.geometry, self.screens())
            return frozenset([name]) if name else frozenset()
        return frozenset(self.client.output_names(t))

    def update_outputs(self):
        """Monitors changed (hotplug, new names): recompute every window's."""
        changed = False
        for w in self.windows:
            t = self.client.toplevels.get(w.wid)
            if t is not None:
                o = self._outputs(t)
                if o != w.outputs:
                    w.outputs = o
                    changed = True
        if changed:
            self.changed.emit(True)

    def _readable(self, *args):
        if not self.client.dispatch():
            self.notifier.setEnabled(False)

    def _on_ready(self, ok):
        self.available = ok

    def _on_finished(self):
        self.available = False
        self.notifier.setEnabled(False)

    def _on_changed(self, t):
        self.upsert(t.id, app_id=t.app_id, title=t.title, active=t.active, minimized=t.minimized,
                    maximized=t.maximized, attention=t.attention, icon=t.icon, skip=t.skip_taskbar,
                    outputs=self._outputs(t))

    def set_maximized(self, wid, maximized):
        self.client.set_maximized(wid, maximized)

    def show_desktop(self, show):
        return self.client.show_desktop(show)

    def toggle_show_desktop(self):
        kde = self.client.kde
        return bool(kde) and self.client.show_desktop(not kde.showing_desktop)

    def activate(self, wid):
        w = self.find(wid)
        if w and w.minimized:
            self.client.set_minimized(wid, False)
        self.client.activate(wid)

    def set_minimized(self, wid, minimized):
        self.client.set_minimized(wid, minimized)

    def close(self, wid):
        self.client.close(wid)


class TasksModel(QAbstractItemModel):
    launcherListChanged = Signal()
    countChanged = Signal()

    def __init__(self, index, config, backend, launch=None, parent=None, window_filter=None):
        super().__init__(parent)
        self.apps_index = index       # desktop_entries.AppIndex (not "index": QAbstractItemModel.index)
        self.config = config          # config.ShellConfig
        self.backend = backend
        self.launch = launch or (lambda entry: None)
        self._launchers = ["applications:" + i for i in config.taskbar_launchers]
        self.window_filter = window_filter    # fn(Window) -> bool: this taskbar's screen
        self.unpinned_order = []
        self.rows = []
        self._apps = {}
        self._rebuild()
        backend.changed.connect(self._backend_changed)

    # ---- apps
    def app_key(self, app_id):
        e = self.apps_index.for_app_id(app_id)
        return e.id if e else "appid:" + (app_id or "unknown")

    def app(self, key):
        a = self._apps.get(key)
        if a is None:
            if key.startswith("appid:"):
                raw = key[len("appid:"):]
                a = {"name": raw, "icon": raw.lower(), "url": "", "entry": None, "generic": ""}
            else:
                e = self.apps_index.get(key)
                a = {"name": e.name if e else key, "icon": (e.icon if e else "") or "application-x-executable",
                     "url": "applications:" + key, "entry": e, "generic": e.generic_name if e else ""}
            self._apps[key] = a
        return a

    def _app_for_url(self, url):
        u = url[len("applications:"):] if url.startswith("applications:") else url
        return u or None

    # ---- structure
    def _windows(self):
        out = []
        for w in self.backend.windows:
            if w.app_id == "portals-shell" or w.skip:
                continue          # our own surfaces (only toplevels without layer-shell); skip-taskbar
            if self.window_filter is not None and not self.window_filter(w):
                continue
            key = self.app_key(w.app_id)
            if w.icon and key.startswith("appid:"):
                self.app(key)["icon"] = w.icon      # no .desktop file: the compositor's icon name
            out.append({"wid": w.wid, "app": key, "title": w.title or w.app_id, "active": w.active,
                        "minimized": w.minimized, "attention": w.attention, "maximized": w.maximized})
        return out

    def _rebuild(self):
        windows = self._windows()
        rows = []
        pinned_apps = [self._app_for_url(u) for u in self._launchers]
        for url, key in zip(self._launchers, pinned_apps):
            if self.apps_index.get(key) is None and not any(w["app"] == key for w in windows):
                continue          # pinned app that is not installed
            rows.append({"app": key, "url": url, "wins": [w for w in windows if w["app"] == key], "pinned": True})
        running = []
        for w in windows:
            if w["app"] not in pinned_apps and w["app"] not in running:
                running.append(w["app"])
        self.unpinned_order = [a for a in self.unpinned_order if a in running] + \
            [a for a in running if a not in self.unpinned_order]
        for key in self.unpinned_order:
            rows.append({"app": key, "url": self.app(key)["url"],
                         "wins": [w for w in windows if w["app"] == key], "pinned": False})
        self.rows = rows

    def _reset(self):
        self.beginResetModel()
        self._rebuild()
        self.endResetModel()
        self.countChanged.emit()

    def _refresh(self):
        old = [(r["app"], len(r["wins"]), r["pinned"]) for r in self.rows]
        self._rebuild()
        if old != [(r["app"], len(r["wins"]), r["pinned"]) for r in self.rows]:
            self.beginResetModel()
            self.endResetModel()
            self.countChanged.emit()
            return
        if self.rows:
            self.dataChanged.emit(self.index_(0), self.index_(len(self.rows) - 1))
            for r, row in enumerate(self.rows):
                if len(row["wins"]) > 1:
                    p = self.index_(r)
                    self.dataChanged.emit(self.index(0, 0, p), self.index(len(row["wins"]) - 1, 0, p))

    def _backend_changed(self, structural):
        if structural:
            self._reset()
        else:
            self._refresh()

    def index_(self, row):
        return self.index(row, 0)

    # ---- QAbstractItemModel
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
        if not index.isValid():
            return None, None
        if index.internalId() == 0:
            return (self.rows[index.row()], None) if index.row() < len(self.rows) else (None, None)
        pr = index.internalId() - 1
        if pr >= len(self.rows) or index.row() >= len(self.rows[pr]["wins"]):
            return None, None
        row = self.rows[pr]
        return row, row["wins"][index.row()]

    def data(self, index, role=Qt.DisplayRole):
        row, win = self._resolve(index)
        if row is None:
            return None
        app = self.app(row["app"])
        wins = [win] if win else row["wins"]
        launcher = not wins
        group = win is None and len(wins) > 1
        role = int(role)
        if role == int(Qt.DisplayRole):
            return app["name"] if launcher or group else wins[0]["title"]
        if role == int(Qt.DecorationRole):
            return app["icon"]
        name = ROLE_BY_ID.get(role)
        if name is None:
            return None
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
            "IsMaximizable": not launcher, "IsMaximized": bool(wins) and all(w["maximized"] for w in wins),
            "IsDemandingAttention": any(w["attention"] for w in wins),
            "CanLaunchNewInstance": app.get("entry") is not None,
        }
        return values.get(name)

    # ---- properties
    def _get_launchers(self):
        return self._launchers

    def _set_launchers(self, value):
        value = list(value)
        if value != self._launchers:
            self._launchers = value
            self.config.taskbar_launchers = [self._app_for_url(u) for u in value if self._app_for_url(u)]
            self._reset()
            self.launcherListChanged.emit()

    launcherList = Property("QStringList", _get_launchers, _set_launchers, notify=launcherListChanged)
    count = Property(int, lambda self: len(self.rows), notify=countChanged)
    sortMode = Property(int, lambda self: 1, constant=True)       # SortManual
    groupMode = Property(int, lambda self: 1, constant=True)      # GroupApplications
    anyTaskDemandsAttention = Property(bool, lambda self: any(w.attention for w in self.backend.windows),
                                       notify=countChanged)

    def is_pinned(self, desktop_id):
        return ("applications:" + desktop_id) in self._launchers

    # ---- invokables
    @Slot(int, result=QModelIndex)
    @Slot(int, int, result=QModelIndex)
    def makeModelIndex(self, row, child_row=-1):
        parent = self.index(row, 0)
        return parent if child_row < 0 else self.index(child_row, 0, parent)

    def _wins(self, index):
        row, win = self._resolve(index)
        return [] if row is None else ([win] if win else row["wins"])

    def _entry(self, index):
        row, _ = self._resolve(index)
        return self.app(row["app"]).get("entry") if row else None

    @Slot(QModelIndex)
    def requestActivate(self, index):
        wins = self._wins(index)
        if wins:
            # a group: the most recently active window (the first in our order)
            self.backend.activate(wins[0]["wid"])
            return
        e = self._entry(index)
        if e is not None:
            self.launch(e)

    @Slot(QModelIndex)
    def requestNewInstance(self, index):
        e = self._entry(index)
        if e is not None:
            self.launch(e)

    @Slot(QModelIndex)
    def requestToggleMinimized(self, index):
        for w in self._wins(index):
            if w["minimized"]:
                self.backend.activate(w["wid"])
            else:
                self.backend.set_minimized(w["wid"], True)

    @Slot(QModelIndex)
    def requestToggleMaximized(self, index):
        wins = self._wins(index)
        if len(wins) == 1:
            self.backend.set_maximized(wins[0]["wid"], not wins[0]["maximized"])

    @Slot(QModelIndex)
    def requestClose(self, index):
        for w in self._wins(index):
            self.backend.close(w["wid"])

    @Slot(QUrl, result=bool)
    @Slot(str, result=bool)
    def requestAddLauncher(self, url):
        u = url.toString() if isinstance(url, QUrl) else str(url)
        if not u.startswith("applications:"):
            u = "applications:" + u
        if u in self._launchers:
            return False
        self._set_launchers(self._launchers + [u])
        return True

    @Slot(QUrl, result=bool)
    @Slot(str, result=bool)
    def requestRemoveLauncher(self, url):
        u = url.toString() if isinstance(url, QUrl) else str(url)
        if u not in self._launchers:
            return False
        key = self._app_for_url(u)
        if any(w["app"] == key for w in self._windows()):
            self.unpinned_order.insert(0, key)
        self._set_launchers([x for x in self._launchers if x != u])
        return True

    @Slot(QUrl, result=int)
    def launcherPosition(self, url):
        try:
            return self._launchers.index(url.toString())
        except ValueError:
            return -1

    @Slot(int, int, result=bool)
    def move(self, row, new_pos):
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
        order = [r["url"] for r in self.rows if r["pinned"]]
        missing = [u for u in self._launchers if u not in order]
        order += missing
        if order != self._launchers:
            self._launchers = order
            self.config.taskbar_launchers = [self._app_for_url(u) for u in order]
            self.launcherListChanged.emit()

    def reload_launchers(self):
        """Another taskbar (screen) changed the pins: take them from the config."""
        new = ["applications:" + i for i in self.config.taskbar_launchers]
        if new != self._launchers:
            self._launchers = new
            self._reset()
            self.launcherListChanged.emit()

    def refilter(self):
        self._reset()

    @Slot()
    def reloadApps(self):
        self._apps.clear()
        self._reset()
