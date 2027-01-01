"""The Portals shell process: taskbar, Start, Quick Settings, clock and
notification centre, toasts, system tray, volume/brightness display and the
desktop, in one PySide6 / Qt Quick process with one QML engine.

Surfaces (wlr-layer-shell through LayerShellQt, see layershell.py):

  desktop    per screen: background layer, all edges, ignores exclusive
             zones; wallpaper per screen, ~/Desktop icons on the primary one
  taskbar    per screen (config taskbar.screens: "all" = Windows' default,
             or "primary"): top layer, bottom/left/right, exclusive zone =
             its height (48); a window's button is on the taskbar of the
             screen the window is on (config taskbar.windows); the tray is
             on the primary taskbar
  popups     top layer, all edges (= the work area), keyboard exclusive,
             mapped only while Start / Quick Settings / the clock flyout /
             a task menu / the tray flyout or menu is open, on the screen
             that was clicked; a click outside closes it
  toasts     overlay layer, bottom-right of the primary screen, no keyboard
  tooltip    overlay layer, bottom, moved under the hovered button
  osd        overlay layer, bottom centre (portals shell --osd ...)

Screens come and go (hotplug): surfaces are made / dropped per QScreen.

Without layer-shell (no LayerShellQt, X11, or a compositor without the
protocol) the same windows are frameless toplevels placed with
setGeometry(), which only works on X11 - a documented fallback.

Window list: wlr-foreign-toplevel (wlroots compositors, the Portals
compositor) or org_kde_plasma_window_management (KWin), see toplevels.py.
KWin hands the latter only to trusted clients: run the shell with
KWIN_WAYLAND_NO_PERMISSION_CHECKS=1 in its environment, or install a
.desktop file whose Exec is the executable KWin sees (/proc/PID/exe: the
Python interpreter, e.g. /usr/bin/python3.13) with
X-KDE-Wayland-Interfaces=org_kde_plasma_window_management.

Compositor key bindings the shell expects:

  Super                  portals shell --toggle start
  Super+A                portals shell --toggle quicksettings
  Super+N                portals shell --toggle calendar
  XF86AudioRaiseVolume   portals shell --osd volume-up
  XF86AudioLowerVolume   portals shell --osd volume-down
  XF86AudioMute          portals shell --osd volume-mute
  XF86MonBrightnessUp    portals shell --osd brightness-up
  XF86MonBrightnessDown  portals shell --osd brightness-down
"""
import os
import shlex
import signal
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def share_dir():
    env = os.environ.get("PORTALS_SHELL_SHARE")
    if env:
        return env
    dev = os.path.normpath(os.path.join(HERE, "..", "..", "..", "share", "shell"))
    if os.path.isdir(os.path.join(dev, "qml")):
        return dev
    return "/usr/share/portals/shell"


def start_icon():
    for p in (os.path.normpath(os.path.join(share_dir(), "..", "theme", "start.svg")),
              "/usr/share/portals/theme/start.svg"):
        if os.path.isfile(p):
            return "file://" + p
    return ""


def icon_theme(env=None):
    """The icon theme: [Icons] Theme in kdeglobals (Portals sets breeze), else
    breeze if installed, else whatever Qt found."""
    import re
    env = os.environ if env is None else env
    cfg = os.path.join(env.get("XDG_CONFIG_HOME") or os.path.join(env.get("HOME", ""), ".config"), "kdeglobals")
    for path in (cfg, "/etc/xdg/kdeglobals"):
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                m = re.search(r"^\[Icons\][^\[]*?^Theme=(.+)$", f.read(), re.M | re.S)
            if m:
                return _dark_variant(m.group(1).strip())
        except OSError:
            pass
    for name in ("breeze-dark", "breeze", "Adwaita"):
        for base in ("/usr/share/icons", os.path.expanduser("~/.local/share/icons")):
            if os.path.isdir(os.path.join(base, name)):
                return name
    return ""


def _dark_variant(theme):
    """The shell is dark: Breeze -> Breeze Dark (light symbolic glyphs), as
    Plasma's dark panel does with its own colours."""
    if theme == "breeze":
        for base in ("/usr/share/icons", os.path.expanduser("~/.local/share/icons")):
            if os.path.isdir(os.path.join(base, "breeze-dark")):
                return "breeze-dark"
    return theme


def setup_icons():
    from PySide6.QtGui import QIcon
    paths = list(QIcon.themeSearchPaths())
    for p in (os.path.expanduser("~/.local/share/icons"), "/usr/local/share/icons", "/usr/share/icons"):
        if os.path.isdir(p) and p not in paths:
            paths.append(p)
    QIcon.setThemeSearchPaths(paths)
    theme = icon_theme()
    if theme and QIcon.themeName() in ("", "hicolor"):
        QIcon.setThemeName(theme)
    if not QIcon.fallbackThemeName():
        QIcon.setFallbackThemeName("hicolor")


def setup_environment(gl=False):
    """Before QGuiApplication: light defaults (software Qt Quick: no GPU
    driver mapped into the shell; plain Basic controls)."""
    if not gl:
        os.environ.setdefault("QT_QUICK_BACKEND", "software")
    os.environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")
    os.environ.setdefault("QT_WAYLAND_DISABLE_WINDOWDECORATION", "1")
    # no xdg-desktop-portal is needed (nor running early in the session)
    os.environ.setdefault("QT_LOGGING_RULES", "qt.qpa.services.warning=false")
    # LayerShellQt is used per window (Window::get); never for all windows.
    if os.environ.get("QT_WAYLAND_SHELL_INTEGRATION") == "layer-shell":
        del os.environ["QT_WAYLAND_SHELL_INTEGRATION"]


from PySide6.QtCore import (QFileSystemWatcher, QObject, QProcess, Property, QTimer, QUrl, Signal,  # noqa: E402
                            Slot)


class I18n(QObject):
    """i18n(), i18nc(), i18np(), i18ncp() for the QML copied from the Plasma
    widgets (KLocalizedContext). No translations yet: %1.. are filled in."""

    @staticmethod
    def _sub(text, args):
        for i, a in enumerate(args, 1):
            text = text.replace(f"%{i}", str(a))
        return text

    @Slot(str, result=str)
    @Slot(str, "QVariant", result=str)
    @Slot(str, "QVariant", "QVariant", result=str)
    @Slot(str, "QVariant", "QVariant", "QVariant", result=str)
    def i18n(self, t, *args):
        return self._sub(t, args)

    @Slot(str, str, result=str)
    @Slot(str, str, "QVariant", result=str)
    @Slot(str, str, "QVariant", "QVariant", result=str)
    def i18nc(self, ctx, t, *args):
        return self._sub(t, args)

    @Slot(str, str, "QVariant", result=str)
    @Slot(str, str, "QVariant", "QVariant", result=str)
    def i18np(self, one, many, n, *args):
        return self._sub(one if n == 1 else many, (n,) + args)

    @Slot(str, str, str, "QVariant", result=str)
    def i18ncp(self, ctx, one, many, n):
        return self._sub(one if n == 1 else many, (n,))


class Shell(QObject):
    """State shared by the shell's QML (`shell` context property).

    Several screens: every taskbar and desktop tells which screen a click
    was on (setActiveScreen); a popup opens on that screen (popupScreen) and
    works with that taskbar's tasks (popupTasks)."""
    popupChanged = Signal()
    taskMenuChanged = Signal()
    toolTipRequested = Signal(str, float, str)       # text, x on the taskbar, screen name
    toolTipHidden = Signal()

    def __init__(self, windows, launcher=None, parent=None):
        super().__init__(parent)
        self._popup = ""
        self._x = 0.0
        self._y = 0.0
        self._group = -1
        self._menu = {}
        self._item = {}
        self._bar = 48
        self.windows = windows            # tasks.WindowBackend
        self.launcher = launcher
        self._desktop_shown = []          # windows minimized by "show desktop"
        self.layer_shell = False
        self.active_screen = ""           # where the pointer last clicked (taskbar, desktop)
        self._popup_screen = ""
        self.tasks_for = None             # fn(screen name) -> TasksModel of that taskbar

    def _get_popup(self):
        return self._popup

    def _popup_tasks(self):
        return self.tasks_for(self._popup_screen) if self.tasks_for else None

    popup = Property(str, _get_popup, notify=popupChanged)
    popupX = Property(float, lambda self: self._x, notify=popupChanged)
    popupY = Property(float, lambda self: self._y, notify=popupChanged)
    popupScreen = Property(str, lambda self: self._popup_screen, notify=popupChanged)
    popupTasks = Property(QObject, _popup_tasks, notify=popupChanged)
    groupRow = Property(int, lambda self: self._group if self._popup == "group" else -1, notify=popupChanged)
    taskMenu = Property("QVariantMap", lambda self: self._menu, notify=taskMenuChanged)
    barHeight = Property(int, lambda self: self._bar, constant=True)

    def set_popup(self, name, x=None, group=-1):
        if x is not None:
            self._x = float(x)
        self._group = group
        moved = bool(name) and self._popup_screen != self.active_screen
        if name:
            self._popup_screen = self.active_screen
        if name != self._popup or x is not None or moved:
            self._popup = name
            self.popupChanged.emit()

    @Slot(str)
    def setActiveScreen(self, name):
        self.active_screen = name or ""

    @Slot(float)
    def setPopupAnchor(self, x):
        self._x = float(x)

    @Slot(str, float)
    @Slot(str)
    def togglePopup(self, name, x=0.0):
        same_screen = not self.active_screen or self.active_screen == self._popup_screen
        self.set_popup("" if self._popup == name and same_screen else name, x)

    @Slot()
    def closePopup(self):
        if self._popup:
            self.set_popup("")

    @Slot(int, float)
    def toggleGroupPopup(self, row, x):
        if self._popup == "group" and self._group == row:
            self.set_popup("")
        else:
            self.set_popup("group", x, row)

    @Slot("QVariantMap")
    def openTaskMenu(self, info):
        self._menu = dict(info)
        self.taskMenuChanged.emit()
        self.set_popup("taskmenu", info.get("x", 0), info.get("row", -1))

    @Slot(float, float)
    def openDesktopMenu(self, x, y):
        self._y = float(y)
        self.set_popup("desktop", x)

    desktopItem = Property("QVariantMap", lambda self: self._item, notify=taskMenuChanged)

    @Slot("QVariantMap")
    def openDesktopItemMenu(self, info):
        self._item = dict(info)
        self._y = float(info.get("y", 0))
        self.taskMenuChanged.emit()
        self.set_popup("desktopitem", info.get("x", 0))

    @Slot(str)
    def openPath(self, path):
        from .. import core
        cmd = core.open_command(path)
        QProcess.startDetached(cmd[0], cmd[1:])

    @Slot(str)
    def trashPath(self, path):
        from .desktop import trash_command
        argv = trash_command(path)
        QProcess.startDetached(argv[0], argv[1:])

    @Slot(str, float)
    @Slot(str, float, str)
    def showToolTip(self, text, x, screen=""):
        if text and not self._popup:
            self.toolTipRequested.emit(text, float(x), screen or self.active_screen)

    @Slot()
    def hideToolTip(self):
        self.toolTipHidden.emit()

    @Slot()
    def showDesktop(self):
        self.closePopup()
        if self.windows.toggle_show_desktop():
            return                        # the compositor does it (KWin)
        visible = [w.wid for w in self.windows.windows if not w.minimized]
        if visible:
            self._desktop_shown = visible
            for wid in visible:
                self.windows.set_minimized(wid, True)
        else:
            for wid in self._desktop_shown:
                self.windows.activate(wid)
            self._desktop_shown = []

    @Slot(str)
    def run(self, command):
        argv = shlex.split(command)
        if argv:
            QProcess.startDetached(argv[0], argv[1:])


def launch_entry(entry, uris=(), action=None):
    from . import desktop_entries
    try:
        desktop_entries.launch(entry, uris, action)
    except (OSError, ValueError) as e:
        print(f"portals-shell: could not start {entry.id}: {e}", file=sys.stderr)


def build_models(index, config, windows, launch=launch_entry, parent=None):
    """All the Python objects the QML gets (also used by the render tests)."""
    from . import startmodels, tasks
    tasks_model = tasks.TasksModel(index, config, windows, launch, parent)
    fav = startmodels.FavoritesModel(index, config, parent)
    allapps = startmodels.AllAppsModel(index, parent)
    runner = startmodels.RunnerModel(index, parent)
    for m in (fav, allapps, runner):
        m.pinned_in_taskbar = tasks_model.is_pinned
    fav.reload()
    allapps.reload()
    root = startmodels.RootModel(fav, allapps, parent)
    recent = startmodels.RecentModel(parent)

    def on_trigger(row, action_id):
        kind = row.get("_kind")
        if action_id == "addToTaskManager" and kind == "app":
            tasks_model.requestAddLauncher("applications:" + row["_entry"].id)
            fav.reload()
            allapps.reload()
            return False
        if kind == "app":
            launch(row["_entry"])
            return True
        if kind == "settings":
            QProcess.startDetached("portals", ["settings", row["_page"]])
            return True
        if kind == "file":
            from .. import core
            cmd = core.open_command(row["_path"])
            QProcess.startDetached(cmd[0], cmd[1:])
            return True
        return False
    for m in (fav, allapps, runner.matches, recent):
        m.on_trigger = on_trigger
    tasks_model.launcherListChanged.connect(lambda: (fav.reload(), allapps.reload()))
    return {"tasksModel": tasks_model, "startRoot": root, "startRunner": runner, "startRecent": recent,
            "favorites": fav, "allApps": allapps}


def trim_memory():
    import gc
    gc.collect()
    try:
        import ctypes
        ctypes.CDLL("libc.so.6").malloc_trim(0)
    except (OSError, AttributeError):
        pass


class ScreenSurfaces:
    """What the shell shows on one screen: the desktop and (unless the
    taskbar is on the primary screen only) a taskbar with its own tasks
    model, in a QML context of its own (tasksModel, taskbarScreen,
    taskbarPrimary)."""
    __slots__ = ("screen", "name", "desktop", "taskbar", "model", "ctx")

    def __init__(self, screen, name):
        self.screen, self.name = screen, name
        self.desktop = self.taskbar = self.model = self.ctx = None


def place(window, screen):
    """Put a window (not shown) on a screen. Qt picks a window's screen from
    its position among the virtual siblings (all Wayland outputs) when the
    platform window is made, so the position has to be on that screen too;
    LayerShellQt then makes the layer surface on that output."""
    if screen is not None:
        window.setScreen(screen)
        window.setPosition(screen.geometry().topLeft())


def screen_name(screen, i=0):
    return (screen.name() if screen is not None else "") or f"screen-{i}"


class ShellApp(QObject):
    def __init__(self, app, use_layer_shell=True, notifications=True, qml_dir=None, tray=True):
        super().__init__()
        from PySide6.QtQml import QQmlComponent, QQmlEngine
        from . import (config as cfg, desktop_entries, icons, layershell, notifications as notif, osd as osd_mod,
                       quicksettings, startmodels, tasks, tray as tray_mod)
        self.app = app
        setup_icons()
        self.qml_dir = qml_dir or os.path.join(share_dir(), "qml")
        self.index = desktop_entries.AppIndex()
        self.config = cfg.ShellConfig()

        # windows of other apps
        self.windows = tasks.WindowBackend(self)
        if app.platformName().startswith("wayland"):
            try:
                self.windows = tasks.ForeignToplevelBackend(self)
            except OSError as e:
                print(f"portals-shell: no window list ({e})", file=sys.stderr)

        self.surfaces = []                # [ScreenSurfaces]
        self.shell = Shell(self.windows, parent=self)
        self.shell.tasks_for = self.tasks_for
        self.models = build_models(self.index, self.config, self.windows, parent=self)
        self.notifications = notif.Notifications(self)
        self.quick = quicksettings.QuickSettings(self.notifications, parent=self)
        self.osd = osd_mod.Osd(self.quick, parent=self)
        self.tray = tray_mod.Tray(self.config, parent=self)
        self.session = startmodels.Session(self)
        name, face = startmodels.user_info()
        self.i18n = I18n(self)

        self.engine = QQmlEngine(self)
        self.engine.addImageProvider("icon", icons.IconProvider())
        self.engine.addImageProvider("tray", self.tray.images.provider())
        ctx = self.engine.rootContext()
        ctx.setContextObject(self.i18n)
        props = {"shell": self.shell, "quickSettings": self.quick, "notifications": self.notifications,
                 "startSession": self.session, "userName": name, "avatarSource": face,
                 "startIcon": start_icon(), "tray": self.tray, "osd": self.osd}
        props.update({k: v for k, v in self.models.items() if k in
                      ("tasksModel", "startRoot", "startRunner", "startRecent", "favorites")})
        for k, v in props.items():
            ctx.setContextProperty(k, v)

        self._components = {}

        def create(fname, context_name=None, context=None):
            comp = self._components.get(fname)
            if comp is None:
                comp = QQmlComponent(self.engine, QUrl.fromLocalFile(os.path.join(self.qml_dir, fname)))
                self._components[fname] = comp
            obj = comp.create(context) if context is not None else comp.create()
            if obj is None:
                for e in comp.errors():
                    print(f"portals-shell: {e.toString()}", file=sys.stderr)
                raise RuntimeError(f"could not load {fname}")
            if context_name:
                ctx.setContextProperty(context_name, obj)
            return obj
        self.create = create

        self.clock_backend = create("ClockBackend.qml", "clockBackend")
        self.overlay = create("OverlayWindow.qml")
        self.toasts = create("ToastWindow.qml")
        self.tooltip = None               # created on first use
        self.osd_window = None

        # surfaces
        self.layer = use_layer_shell and layershell.available()
        self.shell.layer_shell = self.layer
        if use_layer_shell and not self.layer:
            print(f"portals-shell: no layer-shell, using plain windows ({layershell.reason()})", file=sys.stderr)
        if self.layer:
            self._overlay_layer()
            layershell.apply(self.toasts, layer="overlay", anchors=("bottom", "right"),
                             exclusive_zone=0, keyboard="none", scope="portals-notifications")
        else:
            from PySide6.QtCore import Qt
            for w in (self.overlay, self.toasts):
                w.setFlags(w.flags() | Qt.WindowStaysOnTopHint)
            self.toasts.heightChanged.connect(self._place_toasts)
        self.sync_screens()
        self._place_toasts()
        self.screen_timer = QTimer(self, singleShot=True, interval=300)
        self.screen_timer.timeout.connect(self.sync_screens)
        app.screenAdded.connect(lambda s: self.screen_timer.start())
        app.screenRemoved.connect(self._screen_removed)
        app.primaryScreenChanged.connect(lambda s: self.screen_timer.start())

        self.shell.popupChanged.connect(self._popup_changed)
        self.shell.toolTipRequested.connect(self._show_tooltip)
        self.shell.toolTipHidden.connect(self._hide_tooltip)
        self.notifications.popupModel.countChanged.connect(self._toasts_changed)
        self.overlay.activeChanged.connect(self._overlay_active)
        self.osd.shownChanged.connect(self._osd_changed)
        self.tray.menuRequested.connect(lambda key: self.shell.set_popup("traymenu"))
        self._last_popup = ""

        if notifications:
            if self.notifications.start():
                print("portals-shell: serving org.freedesktop.Notifications", file=sys.stderr)
            else:
                print("portals-shell: another notification server is running; not showing toasts",
                      file=sys.stderr)
        self.quick.start()
        if tray:
            self.tray.start()

        # Give memory freed after start-up / after a popup closed back to the
        # system (glibc keeps freed heap otherwise; "start light").
        self.trim_timer = QTimer(self, singleShot=True, interval=2000)
        self.trim_timer.timeout.connect(trim_memory)
        QTimer.singleShot(4000, trim_memory)

        # new / removed apps: reload the index (debounced)
        self.watcher = QFileSystemWatcher([d for d in self.index.app_dirs() if os.path.isdir(d)], self)
        self.reload_timer = QTimer(self, singleShot=True, interval=1500)
        self.watcher.directoryChanged.connect(lambda _p: self.reload_timer.start())
        self.reload_timer.timeout.connect(self.reload_apps)
        # Start's "Recommended": recently-used.xbel changes
        recent = os.path.join(os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share"),
                              "recently-used.xbel")
        if os.path.exists(recent):
            self.watcher.addPath(recent)
        self.watcher.fileChanged.connect(self._recent_changed)

    # ---------------------------------------------------------------- screens
    def tasks_for(self, name):
        for s in self.surfaces:
            if s.name == name and s.model is not None:
                return s.model
        for s in self.surfaces:
            if s.model is not None:
                return s.model
        return self.models["tasksModel"]

    def _taskbar_names(self):
        return {s.name for s in self.surfaces if s.taskbar is not None}

    def primary_name(self):
        return screen_name(self.app.primaryScreen())

    def _window_filter(self, name):
        def accept(w):
            bars = self._taskbar_names()
            if self.config.taskbar_windows == "all" or len(bars) <= 1:
                return True
            on = w.outputs & bars
            if on:
                return name in on
            # not on any screen with a taskbar (yet): the primary taskbar
            primary = self.primary_name()
            return name == (primary if primary in bars else sorted(bars)[0])
        return accept

    def sync_screens(self):
        """Desktop on every screen, taskbar on every screen or the primary one
        (config taskbar.screens); called again on hotplug."""
        screens = [s for s in self.app.screens() if s is not None]
        primary = self.app.primaryScreen()
        bars = screens if self.config.taskbar_screens == "all" else [primary]
        keep = []
        for i, scr in enumerate(screens):
            name = screen_name(scr, i)
            surf = next((x for x in self.surfaces if x.screen is scr), None)
            if surf is None:
                surf = ScreenSurfaces(scr, name)
                self._make_desktop(surf)
            surf.name = name
            if scr in bars and surf.taskbar is None:
                self._make_taskbar(surf)
            elif scr not in bars and surf.taskbar is not None:
                self._drop_taskbar(surf)
            want_icons = scr is primary and self.config.desktop_icons
            if want_icons != bool(surf.desktop.folder):
                surf.desktop.set_icons(want_icons)
            if surf.ctx is not None:
                surf.ctx.setContextProperty("taskbarPrimary", scr is primary)
                surf.ctx.setContextProperty("taskbarScreen", name)
            keep.append(surf)
        for surf in self.surfaces:
            if surf not in keep:
                self._drop(surf)
        self.surfaces = keep
        for surf in self.surfaces:
            if surf.model is not None:
                surf.model.refilter()
        if self.toasts.screen() is not primary and primary is not None:
            visible = self.toasts.isVisible()
            self.toasts.hide()
            place(self.toasts, primary)
            if visible:
                self.toasts.show()
        if self.windows.__class__.__name__ == "ForeignToplevelBackend":
            self.windows.update_outputs()

    def _screen_removed(self, screen):
        for surf in [x for x in self.surfaces if x.screen is screen]:
            self._drop(surf)
            self.surfaces.remove(surf)
        self.screen_timer.start()

    def _make_desktop(self, surf):
        from . import layershell
        from .desktop import DesktopWindow
        d = DesktopWindow(self.shell, surf.name, self.config)
        place(d, surf.screen)
        if self.layer:
            layershell.apply(d, layer="background", anchors=("top", "bottom", "left", "right"),
                             exclusive_zone=-1, keyboard="none", scope="portals-desktop")
        else:
            from PySide6.QtCore import Qt
            d.setGeometry(surf.screen.geometry())
            d.setFlags(d.flags() | Qt.WindowStaysOnBottomHint)
        d.show()
        surf.desktop = d

    def _make_taskbar(self, surf):
        from PySide6.QtQml import QQmlContext
        from . import layershell, tasks
        model = tasks.TasksModel(self.index, self.config, self.windows, launch_entry, self,
                                 window_filter=self._window_filter(surf.name))
        model.launcherListChanged.connect(lambda m=model: self._launchers_changed(m))
        ctx = QQmlContext(self.engine.rootContext(), self)
        ctx.setContextProperty("tasksModel", model)
        ctx.setContextProperty("taskbarScreen", surf.name)
        ctx.setContextProperty("taskbarPrimary", surf.screen is self.app.primaryScreen())
        bar = self.create("TaskbarWindow.qml", context=ctx)
        place(bar, surf.screen)
        h = self.shell.barHeight
        if self.layer:
            layershell.apply(bar, layer="top", anchors=("bottom", "left", "right"), exclusive_zone=h,
                             keyboard="none", scope="portals-taskbar")
        else:
            from PySide6.QtCore import QRect, Qt
            g = surf.screen.geometry()
            bar.setGeometry(QRect(g.x(), g.bottom() - h + 1, g.width(), h))
            bar.setFlags(bar.flags() | Qt.WindowStaysOnTopHint)
        bar.show()
        surf.taskbar, surf.model, surf.ctx = bar, model, ctx

    def _launchers_changed(self, source):
        for m in [self.models["tasksModel"]] + [s.model for s in self.surfaces if s.model is not None]:
            if m is not source:
                m.reload_launchers()

    def _drop_taskbar(self, surf):
        import shiboken6
        if surf.taskbar is not None and shiboken6.isValid(surf.taskbar):
            surf.taskbar.hide()
            surf.taskbar.deleteLater()
        for o in (surf.model, surf.ctx):
            if o is not None and shiboken6.isValid(o):
                o.deleteLater()
        surf.taskbar = surf.model = surf.ctx = None

    def _drop(self, surf):
        import shiboken6
        self._drop_taskbar(surf)
        if surf.desktop is not None and shiboken6.isValid(surf.desktop):
            surf.desktop.hide()
            surf.desktop.deleteLater()
        surf.desktop = None

    def screen_by_name(self, name):
        for s in self.surfaces:
            if s.name == name:
                return s.screen
        return self.app.primaryScreen()

    def _move_to(self, window, screen):
        """Put a (hidden) window on a screen; a layer surface is made on that
        output when it is shown again."""
        if screen is not None and window.screen() is not screen:
            window.hide()
            place(window, screen)

    # ---------------------------------------------------------------- toasts
    def _place_toasts(self, *_):
        if self.layer:
            return
        screen = self.app.primaryScreen()
        if screen is None:
            return
        g = screen.geometry()
        self.toasts.setPosition(g.right() - self.toasts.width() + 1,
                                g.bottom() - self.shell.barHeight - self.toasts.height() + 1)

    def _overlay_layer(self):
        from . import layershell
        # Keyboard: "exclusive" while mapped. The popup layer covers the whole
        # work area, so it is modal anyway (a click outside closes it), and
        # Start must get the keys at once (type to search). With "on-demand"
        # sway does not focus the surface when it maps. PORTALS_SHELL_POPUP_KEYBOARD
        # =on-demand switches back.
        kb = os.environ.get("PORTALS_SHELL_POPUP_KEYBOARD", "exclusive")
        layershell.apply(self.overlay, layer="top", anchors=("top", "bottom", "left", "right"),
                         exclusive_zone=0, keyboard=kb if kb in ("exclusive", "on-demand") else "exclusive",
                         scope="portals-popups")

    def _popup_changed(self):
        popup = self.shell.popup
        if self._last_popup == "traymenu" and popup != "traymenu":
            self.tray.menu.close()
        self._last_popup = popup
        if popup:
            self._hide_tooltip()
            screen = self.screen_by_name(self.shell.popupScreen)
            if screen is not None and self.overlay.screen() is not screen:
                self._move_to(self.overlay, screen)
            if not self.layer and screen is not None:
                from PySide6.QtCore import QRect
                g = screen.geometry()
                self.overlay.setGeometry(QRect(g.x(), g.y(), g.width(), g.height() - self.shell.barHeight))
            if not self.overlay.isVisible():
                self.overlay.show()
            self.overlay.requestActivate()
            # toasts would cover the popup (overlay layer): out of the way
            # while it is open; they are still in the notification centre
            self.toasts.hide()
        elif self.overlay.isVisible():
            # let the close animation finish
            QTimer.singleShot(130, self._hide_overlay)

    def _hide_overlay(self):
        if not self.shell.popup:
            self.overlay.hide()
            self._toasts_changed()
            self.trim_timer.start()

    def _overlay_active(self):
        # Focus went to another window (e.g. the user clicked a window on
        # another output or the compositor switched focus): close.
        if not self.overlay.isActive() and self.shell.popup and not self.layer:
            self.shell.closePopup()

    def _toasts_changed(self):
        if self.notifications.popupModel.rowCount() > 0 and not self.shell.popup:
            if not self.toasts.isVisible():
                self.toasts.show()
        else:
            QTimer.singleShot(250, lambda: self.notifications.popupModel.rowCount() or self.toasts.hide())

    # --------------------------------------------------------------- tooltips
    def _show_tooltip(self, text, x, screen_name_):
        from . import layershell
        if self.tooltip is None:
            self.tooltip = self.create("ToolTipWindow.qml")
            if self.layer:
                layershell.apply(self.tooltip, layer="overlay", anchors=("bottom", "left"), exclusive_zone=0,
                                 keyboard="none", scope="portals-tooltip")
        tip = self.tooltip
        tip.setProperty("text", text)
        screen = self.screen_by_name(screen_name_)
        self._move_to(tip, screen)
        g = screen.geometry() if screen is not None else None
        width = int(tip.width())
        left = int(max(4, min((g.width() if g else 1280) - width - 4, x - width / 2)))
        if self.layer:
            layershell.set_margins(tip, (left, 0, 0, 8))
        elif g is not None:
            tip.setPosition(g.x() + left, g.bottom() - self.shell.barHeight - tip.height() - 7)
        if not tip.isVisible():
            tip.show()

    def _hide_tooltip(self):
        if self.tooltip is not None and self.tooltip.isVisible():
            self.tooltip.hide()

    # -------------------------------------------------------------------- OSD
    def _osd_changed(self):
        from . import layershell
        if self.osd.shown:
            if self.osd_window is None:
                self.osd_window = self.create("OsdWindow.qml")
                if self.layer:
                    layershell.apply(self.osd_window, layer="overlay", anchors=("bottom",), exclusive_zone=0,
                                     keyboard="none", margins=(0, 0, 0, 24), scope="portals-osd")
            w = self.osd_window
            screen = self.screen_by_name(self.shell.active_screen) if self.shell.active_screen else \
                self.app.primaryScreen()
            self._move_to(w, screen)
            if not self.layer and screen is not None:
                g = screen.geometry()
                w.setPosition(g.x() + (g.width() - w.width()) // 2,
                              g.bottom() - self.shell.barHeight - w.height() - 23)
            if not w.isVisible():
                w.show()
        elif self.osd_window is not None:
            QTimer.singleShot(220, lambda: self.osd.shown or self.osd_window.hide())

    def shutdown(self):
        """QML first, then the Python objects it points at (no errors at exit)."""
        import shiboken6
        if self.notifications.server is not None:
            self.notifications.server.stop()
        self.tray.stop()
        windows = [s.taskbar for s in self.surfaces]
        windows += [self.toasts, self.overlay, self.tooltip, self.osd_window, self.clock_backend]
        for w in windows:
            if w is not None and shiboken6.isValid(w):
                w.hide() if hasattr(w, "hide") else None
                shiboken6.delete(w)
        shiboken6.delete(self.engine)
        for s in self.surfaces:
            if s.desktop is not None:
                s.desktop.hide()

    def _recent_changed(self, path):
        if path.endswith("recently-used.xbel"):
            # apps replace the file: watch the new one
            if os.path.exists(path) and path not in self.watcher.files():
                self.watcher.addPath(path)
            self.models["startRecent"].reload()

    @Slot()
    def reload_apps(self):
        self.index.reload()
        for m in [self.models["tasksModel"]] + [s.model for s in self.surfaces if s.model is not None]:
            m.reloadApps()
        self.models["favorites"].reload()
        self.models["allApps"].reload()


def _bus_call(method, *args):
    """Call org.portals.Shell.METHOD on the running shell (CLI helpers)."""
    from PySide6.QtCore import QCoreApplication
    from PySide6.QtDBus import QDBusConnection, QDBusMessage
    _app = QCoreApplication.instance() or QCoreApplication([sys.argv[0]])  # noqa: F841
    msg = QDBusMessage.createMethodCall("org.portals.Shell", "/org/portals/Shell", "org.portals.Shell", method)
    msg.setArguments(list(args))
    reply = QDBusConnection.sessionBus().call(msg)
    if reply.type() == QDBusMessage.ErrorMessage:
        print(f"portals shell: {reply.errorMessage() or 'the shell is not running'}", file=sys.stderr)
        return 1
    return 0


def toggle(popup):
    """`portals shell --toggle start`: open/close a popup of the running shell
    (org.portals.Shell.TogglePopup on the session bus)."""
    return _bus_call("TogglePopup", popup)


def show_osd(action):
    """`portals shell --osd volume-up`: change the volume / brightness and show
    the on-screen display (for the compositor's media key bindings)."""
    return _bus_call("Osd", action)


def register_control(shell_app):
    """org.portals.Shell on the session bus: one shell per session, and a way
    for the compositor's key bindings (Super -> Start, media keys -> OSD) to
    reach it."""
    from PySide6.QtCore import ClassInfo
    from PySide6.QtDBus import QDBusConnection, QDBusConnectionInterface

    @ClassInfo({"D-Bus Interface": "org.portals.Shell"})
    class Control(QObject):
        @Slot(str)
        def TogglePopup(self, name):
            shell_app.shell.togglePopup(name, 0.0)

        @Slot(str)
        def SetActiveScreen(self, name):
            """Where the next popup opens (as if the pointer clicked there)."""
            shell_app.shell.setActiveScreen(name)

        @Slot(str)
        def Osd(self, action):
            shell_app.osd.trigger(action)

        @Slot()
        def ReloadApps(self):
            shell_app.reload_apps()

        @Slot(result=str)
        def Popup(self):
            return shell_app.shell.popup

        @Slot(result="QStringList")
        def Windows(self):
            """Titles of the windows the taskbar knows (diagnostics, tests)."""
            return [f"{w.app_id}\t{w.title}" for w in shell_app.windows.windows]

        @Slot(result="QStringList")
        def Taskbars(self):
            """One line per taskbar: screen, then the window titles on it."""
            out = []
            for s in shell_app.surfaces:
                if s.model is not None:
                    titles = [w["title"] for row in s.model.rows for w in row["wins"]]
                    out.append("\t".join([s.name] + titles))
            return out

        @Slot(result="QStringList")
        def Tray(self):
            return [f"{r['itemId']}\t{r['title']}\t{'shown' if r['shown'] else 'hidden'}"
                    for r in shell_app.tray.shown.rows + shell_app.tray.hidden.rows]

        @Slot(result="QStringList")
        def Status(self):
            w = shell_app.windows
            return [f"layer-shell={'yes' if shell_app.layer else 'no'}",
                    f"window-list={'yes' if w.available else 'no'}",
                    f"window-protocol={getattr(w, 'protocol', '') or 'none'}",
                    f"notifications={'yes' if shell_app.notifications.serverValid else 'no'}",
                    f"tray={'yes' if shell_app.tray.available else 'no'}",
                    f"tray-watcher={'yes' if shell_app.tray.watcher and shell_app.tray.watcher.owner else 'no'}",
                    f"screens={','.join(s.name for s in shell_app.surfaces)}",
                    f"taskbars={','.join(s.name for s in shell_app.surfaces if s.taskbar is not None)}",
                    f"popup-focus={'yes' if shell_app.overlay.isActive() else 'no'}",
                    f"popup-screen={shell_app.shell.popupScreen}",
                    f"osd={shell_app.osd.kind if shell_app.osd.shown else ''}",
                    f"search={shell_app.models['startRunner'].query}"]

    bus = QDBusConnection.sessionBus()
    if not bus.isConnected():
        return None
    ctl = Control(shell_app)
    r = bus.interface().registerService("org.portals.Shell", QDBusConnectionInterface.DontQueueService,
                                        QDBusConnectionInterface.DontAllowReplacement)
    from .notifyserver import registered
    if not registered(r):
        return False
    bus.registerObject("/org/portals/Shell", ctl, QDBusConnection.ExportAllSlots)
    shell_app._control = ctl
    return True


OSD_ACTIONS = ["volume", "volume-up", "volume-down", "volume-mute", "brightness", "brightness-up",
               "brightness-down"]


def main(argv=None):
    import argparse
    p = argparse.ArgumentParser(prog="portals shell", description="The Portals desktop shell (taskbar, Start, "
                                "Quick Settings, notifications, tray, desktop) for Wayland compositors with "
                                "wlr-layer-shell.")
    p.add_argument("--toggle", metavar="POPUP", choices=["start", "quicksettings", "calendar"],
                   help="open or close a popup of the running shell (for key bindings)")
    p.add_argument("--osd", metavar="ACTION", choices=OSD_ACTIONS,
                   help="show the volume / brightness display of the running shell, changing the value first "
                        "for the -up/-down/-mute actions (for media key bindings): " + ", ".join(OSD_ACTIONS))
    p.add_argument("--no-layer-shell", action="store_true", help="plain windows instead of layer surfaces")
    p.add_argument("--no-notifications", action="store_true", help="do not serve org.freedesktop.Notifications")
    p.add_argument("--no-tray", action="store_true", help="no system tray (StatusNotifierItem host)")
    p.add_argument("--gl", action="store_true", help="render with OpenGL instead of the (lighter) software renderer")
    a = p.parse_args(argv)
    if a.toggle:
        return toggle(a.toggle)
    if a.osd:
        return show_osd(a.osd)

    setup_environment(gl=a.gl)
    from PySide6.QtGui import QGuiApplication
    app = QGuiApplication(sys.argv[:1])
    app.setApplicationName("portals-shell")
    app.setDesktopFileName("portals-shell")
    app.setQuitOnLastWindowClosed(False)
    signal.signal(signal.SIGINT, lambda *_: app.quit())
    signal.signal(signal.SIGTERM, lambda *_: app.quit())
    # let Python see the signals while Qt's loop runs
    tick = QTimer(interval=500)
    tick.timeout.connect(lambda: None)
    tick.start()
    if already_running():
        print("portals-shell: a shell is already running in this session", file=sys.stderr)
        return 1
    shell = ShellApp(app, use_layer_shell=not a.no_layer_shell, notifications=not a.no_notifications,
                     tray=not a.no_tray)
    register_control(shell)
    rc = app.exec()
    shell.shutdown()
    # Skip interpreter teardown: Qt's and LayerShellQt's static objects would
    # be destroyed after the Wayland connection (a crash at exit otherwise).
    sys.stdout.flush()
    sys.stderr.flush()
    os._exit(rc)


def already_running():
    from PySide6.QtDBus import QDBusConnection
    bus = QDBusConnection.sessionBus()
    if not bus.isConnected():
        return False
    r = bus.interface().isServiceRegistered("org.portals.Shell")
    return r.isValid() and bool(r.value())
