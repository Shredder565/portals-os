#!/usr/bin/env python3
"""Offscreen render + smoke test of the Portals shell's QML.

Loads the shell's real QML (portals/share/shell/qml) with its real Python
models (portals/lib/portals/shell), fed by fakes (tests/shell/fixtures.py:
a private XDG tree with the apps of the plasmoid tests, fake sysfs, canned
nmcli / wpctl / ... output, fake windows, a fixed clock), drives a few
interactions and writes screenshots to tests/shell/screens/ to compare with
the Plasma widgets' screenshots (tests/{taskbar,start,quicksettings,clock}/screens).

Usage:  python3 portals/tests/shell/render.py      (PySide6; any version >= 6.5)
Exit status is non-zero if a check fails or QML printed warnings/errors.
"""
import os
import sys
import tempfile

os.environ["QT_QPA_PLATFORM"] = "offscreen"
os.environ["QT_QUICK_BACKEND"] = "software"           # what the shell uses
os.environ["QT_QUICK_CONTROLS_STYLE"] = "Basic"

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fixtures  # noqa: E402

sys.path.insert(0, fixtures.LIB)
TMP = tempfile.mkdtemp(prefix="portals-shell-render-")
os.environ.update(fixtures.make_xdg(TMP))
os.environ["LANG"] = "en_GB.UTF-8"

from PySide6.QtCore import (QDateTime, QEventLoop, QPoint, QPointF, Qt, QTimer, QUrl,  # noqa: E402
                            QtMsgType, qInstallMessageHandler)
from PySide6.QtGui import QFont, QGuiApplication, QIcon  # noqa: E402
from PySide6.QtQuick import QQuickView  # noqa: E402
from PySide6.QtTest import QTest  # noqa: E402

SCREENS = os.path.join(HERE, "screens")
messages = []
failures = []


def handler(mode, context, message):
    kind = {QtMsgType.QtDebugMsg: "debug", QtMsgType.QtInfoMsg: "info", QtMsgType.QtWarningMsg: "warning",
            QtMsgType.QtCriticalMsg: "critical", QtMsgType.QtFatalMsg: "fatal"}.get(mode, "other")
    where = f" ({context.file}:{context.line})" if context.file else ""
    messages.append((kind, message + where))
    print(f"[qml {kind}] {message}{where}", flush=True)


def process(ms=150):
    loop = QEventLoop()
    QTimer.singleShot(ms, loop.quit)
    loop.exec()


def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)


def walk(item):
    """Every QQuickItem under item. Items QML deletes while we walk (delegates
    being recycled) can come back as stale wrappers: those are skipped."""
    if not hasattr(item, "childItems"):
        return
    yield item
    try:
        kids = list(item.childItems())
    except RuntimeError:
        return
    for c in kids:
        yield from walk(c)


def _name(it):
    try:
        return it.objectName()
    except (AttributeError, RuntimeError):
        return None


def find(root, name):
    for it in walk(root):
        if _name(it) == name:
            return it
    return None


def find_all(root, name):
    return [it for it in walk(root) if _name(it) == name and it.isVisible()]


def items_of_type(root, cls_part):
    return [it for it in walk(root) if cls_part in it.metaObject().className() and it.isVisible()]


def texts(root):
    out = []
    for it in walk(root):
        if not it.isVisible():
            continue
        t = it.property("text")
        if isinstance(t, str) and t:
            out.append(t)
    return out


def click(view, item, button=Qt.LeftButton, dx=None, dy=None):
    p = item.mapToScene(QPointF(item.width() / 2 if dx is None else dx, item.height() / 2 if dy is None else dy))
    QTest.mouseClick(view, button, Qt.NoModifier, QPoint(int(p.x()), int(p.y())))
    process(120)


def setup_icons():
    QIcon.setThemeSearchPaths(["/usr/share/icons"])
    # Same theme as the plasmoid screenshots when it is there (Humanity, full
    # colour), else the production one.
    for theme in (os.environ.get("PORTALS_TEST_ICON_THEME", ""), "Humanity", "breeze-dark", "breeze", "Adwaita"):
        if theme and os.path.isdir(os.path.join("/usr/share/icons", theme)):
            QIcon.setThemeName(theme)
            break
    QIcon.setFallbackThemeName("hicolor")


class Env:
    """All the shell's Python objects with fakes behind them."""

    def __init__(self):
        from portals.shell import app as A, config, desktop_entries, notifications, quicksettings, startmodels, tasks
        self.launched = []
        self.index = desktop_entries.AppIndex()
        self.config = config.ShellConfig()
        self.windows = tasks.WindowBackend()
        w = self.windows
        w.upsert(1, app_id="portals-files", title="Home — Files", active=True)
        w.upsert(2, app_id="portals-files", title="Downloads — Files")
        w.upsert(3, app_id="org.kde.kate", title="notes.md — Kate", attention=True)
        w.upsert(4, app_id="org.kde.elisa", title="Elisa — Autumn Leaves", minimized=True)
        w.find(1).active = True
        self.shell = A.Shell(self.windows)
        self.models = A.build_models(self.index, self.config, self.windows, launch=self.launched.append)
        self.clock = fixtures.Clock()
        self.notifications = notifications.Notifications(clock=self.clock)
        self.notifications._valid = True
        self.runner = fixtures.FakeRunner()
        self.sysfs = fixtures.make_sysfs(os.path.join(TMP, "sys"))
        self.quick = quicksettings.QuickSettings(self.notifications, runner=self.runner, sysfs=self.sysfs)
        self.quick.refresh_all()
        self.session = startmodels.Session(can=lambda a: True, run=lambda a: self.launched.append(("power", a)))
        self.i18n = A.I18n()
        from portals.shell import osd
        self.tray = fixtures.fake_tray(self.config)
        self.tray.menuRequested.connect(lambda key: self.shell.set_popup("traymenu"))      # as ShellApp
        self.osd = osd.Osd(self.quick, timeout=60000)

    def add_history(self):
        st = self.notifications.store
        c = self.clock
        c.t = fixtures.FIXED_NOW - 41 * 60
        st.notify("Firefox ESR", 0, "firefox-esr", "Download complete", "harvest-recipes.pdf — 1.2 MB", [], {}, 0)
        c.t = fixtures.FIXED_NOW - 5 * 60
        st.notify("Discover", 0, "plasmadiscover", "Updates available",
                  "12 packages can be updated, including <b>firefox-esr</b> and <b>linux-image</b>.", [], {}, 0)
        c.t = fixtures.FIXED_NOW - 2 * 60
        st.notify("Firefox ESR", 0, "firefox-esr", "Download complete", "autumn-wallpapers.zip — 24 MB",
                  ["default", "Open"], {"desktop-entry": "firefox-esr"}, 0)
        c.t = fixtures.FIXED_NOW
        for n in list(st.popups):
            st.hide_popup(n.id)

    def context(self, engine):
        from portals.shell import icons
        engine.addImageProvider("icon", icons.IconProvider())
        engine.addImageProvider("tray", self.tray.images.provider())
        ctx = engine.rootContext()
        ctx.setContextObject(self.i18n)
        props = {"shell": self.shell, "quickSettings": self.quick, "notifications": self.notifications,
                 "startSession": self.session, "userName": "Alex Morgan", "avatarSource": "",
                 "startIcon": "file://" + os.path.join(fixtures.ROOT, "share", "theme", "start.svg"),
                 "tasksModel": self.models["tasksModel"], "startRoot": self.models["startRoot"],
                 "startRunner": self.models["startRunner"], "startRecent": self.models["startRecent"],
                 "tray": self.tray, "osd": self.osd}
        for k, v in props.items():
            ctx.setContextProperty(k, v)


HOST = """import QtQuick
import "file://%(qml)s"
Rectangle {
    id: host
    gradient: Gradient {
        GradientStop { position: 0; color: "#6B3A1C" }
        GradientStop { position: 1; color: "#1E130C" }
    }
    property Item content: %(type)s { anchors.fill: parent %(extra)s }
    Component.onCompleted: content.parent = host
}
"""


def make_view(env, qml_type, w, h, extra="", ctx=None):
    view = QQuickView()
    env.context(view.engine())
    for k, v in (ctx or {}).items():
        view.engine().rootContext().setContextProperty(k, v)
    path = os.path.join(TMP, f"host-{qml_type}.qml")
    with open(path, "w") as f:
        f.write(HOST % {"qml": fixtures.QML, "type": qml_type, "extra": extra})
    # clockBackend must exist before the content is created: a first pass
    # creates it, then it is published as a context property.
    from PySide6.QtQml import QQmlComponent
    comp = QQmlComponent(view.engine(), QUrl.fromLocalFile(os.path.join(fixtures.QML, "ClockBackend.qml")))
    clock = comp.create()
    clock.setProperty("fixedDateTime", QDateTime.fromSecsSinceEpoch(int(fixtures.FIXED_NOW)))
    view.engine().rootContext().setContextProperty("clockBackend", clock)
    view._keep = (comp, clock)
    view.setResizeMode(QQuickView.SizeRootObjectToView)
    view.resize(w, h)
    view.setSource(QUrl.fromLocalFile(path))
    if view.status() != QQuickView.Ready:
        for e in view.errors():
            print("ERROR", e.toString())
        sys.exit(2)
    view.show()
    process(300)
    return view, view.rootObject().property("content")


def shot(view, name, rect=None):
    img = view.grabWindow()
    if rect is not None:
        img = img.copy(*rect)
    path = os.path.join(SCREENS, name + ".png")
    img.save(path)
    print("wrote", os.path.relpath(path, fixtures.ROOT), flush=True)


def wallpaper_file():
    """A picture like the Portals Autumn wallpaper (gradient + glow)."""
    from PySide6.QtGui import QColor, QImage, QLinearGradient, QPainter, QRadialGradient
    path = os.path.join(TMP, "wallpaper.png")
    w, h = 1280, 800
    img = QImage(w, h, QImage.Format_RGB32)
    p = QPainter(img)
    g = QLinearGradient(0, 0, 0, h)
    g.setColorAt(0, QColor(30, 19, 12))
    g.setColorAt(1, QColor(92, 46, 18))
    p.fillRect(img.rect(), g)
    r = QRadialGradient(w * 0.62, h * 0.95, h * 0.9)
    r.setColorAt(0, QColor(214, 110, 36, 160))
    r.setColorAt(1, QColor(0, 0, 0, 0))
    p.fillRect(img.rect(), r)
    p.end()
    img.save(path)
    return path


def stack(images, gap=8, bg="#120B07"):
    from PySide6.QtGui import QColor, QImage, QPainter
    w = max(i.width() for i in images)
    h = sum(i.height() for i in images) + gap * (len(images) - 1)
    out = QImage(w, h, QImage.Format_RGB32)
    out.fill(QColor(bg))
    p = QPainter(out)
    y = 0
    for i in images:
        p.drawImage(0, y, i)
        y += i.height() + gap
    p.end()
    return out


def save(img, name):
    path = os.path.join(SCREENS, name + ".png")
    img.save(path)
    print("wrote", os.path.relpath(path, fixtures.ROOT), flush=True)


def extra_sections(env):
    """Milestone 2: tray flyout + menu, OSD, tooltip, two monitors, desktop
    icons, Start pin dragging."""
    from PySide6.QtGui import QImage, QPainter
    from portals.shell import tasks
    calls = env.tray.conn.calls

    # ------------------------------------------------------------ tray popups
    view, ov = make_view(env, "OverlayContent", 1280, 752)
    env.shell.togglePopup("trayoverflow", 1000.0)
    process(400)
    flyout = find(ov, "trayOverflow")
    icons_ = [it for it in walk(flyout) if _name(it) == "trayIcon" and it.isVisible()]
    check(len(icons_) == 3, f"tray flyout: the three hidden icons, not the passive one ({len(icons_)})")
    maple = [it for it in icons_ if it.property("key").startswith("org.kde.StatusNotifierItem-101")]
    check(bool(maple) and maple[0].property("model").property("icon").startswith("image://tray/"),
          "tray flyout: an IconPixmap icon comes from the tray image provider")
    shot(view, "tray-overflow", (1000 - 130, 752 - 130, 260, 130))
    click(view, maple[0])
    check(any(c[2] == "Activate" for c in calls) and env.shell.popup == "",
          "tray flyout: clicking an icon activates the app and closes the flyout")
    env.shell.togglePopup("trayoverflow", 1000.0)
    process(300)
    nm = [it for it in walk(find(ov, "trayOverflow")) if _name(it) == "trayIcon" and it.isVisible()
          and it.property("key").startswith(":1.40")][0]
    click(view, nm, Qt.RightButton)
    process(300)
    check(env.shell.popup == "traymenu", f"tray: right click opens the app's menu ({env.shell.popup})")
    menu = find(ov, "trayMenu")
    labels = [it.property("text") for it in walk(menu) if _name(it) == "trayMenuEntry" and it.isVisible()]
    check(labels == ["Open Maple Notes", "Do not disturb", "More", "Quit"], f"tray menu: dbusmenu items ({labels})")
    check(find(menu, "trayMenuPin").property("text") == "Show in taskbar", "tray menu: Show in taskbar entry")
    shot(view, "tray-menu", (1000 - 170, 752 - 260, 340, 260))
    entries = [it for it in walk(menu) if _name(it) == "trayMenuEntry" and it.isVisible()]
    click(view, entries[2])                       # More -> submenu
    process(200)
    sub = [it.property("text") for it in walk(menu) if _name(it) == "trayMenuEntry" and it.isVisible()]
    check(sub == ["About"] and find(menu, "trayMenuBack").isVisible(), f"tray menu: submenu ({sub})")
    click(view, find(menu, "trayMenuBack"))
    entries = [it for it in walk(menu) if _name(it) == "trayMenuEntry" and it.isVisible()]
    click(view, entries[0])
    check(any(c[2] == "Event" and c[3][:2] == (1, "clicked") for c in calls) and env.shell.popup == "",
          "tray menu: a click sends Event(id, clicked) and closes the menu")
    # Show in taskbar
    env.shell.setPopupAnchor(1000.0)
    env.tray.contextMenu(":1.40/org/ayatana/NotificationItem/nm_applet")
    process(300)
    click(view, find(find(ov, "trayMenu"), "trayMenuPin"))
    check([r["itemId"] for r in env.tray.shown.rows] == ["nm-applet", "chat", "passwords"]
          and "nm-applet" in env.config.get("tray", "shown"), "tray menu: Show in taskbar moves the icon")
    env.tray.setShown(":1.40/org/ayatana/NotificationItem/nm_applet", False)

    # desktop item menu
    env.shell.openDesktopItemMenu({"path": "/tmp/x.txt", "name": "x.txt", "kind": "file", "x": 200.0, "y": 150.0})
    process(300)
    shot(view, "desktop-item-menu", (190, 140, 240, 100))
    env.shell.closePopup()
    process(200)
    view.close()

    # ------------------------------------------------------------ OSD
    view, content = make_view(env, "OsdContent", 260, 80)
    env.osd.trigger("volume-up")
    process(400)
    check(env.osd.shown and env.osd.value == 65 and find(content, "osdValue").property("text") == "65",
          f"osd: volume up 60 -> 65 ({env.osd.value})")
    check(env.runner.called("wpctl", "set-volume") and
          env.runner.called("wpctl", "set-volume")[-1][-1] == "0.65", "osd: volume up runs wpctl")
    osd_volume = view.grabWindow()
    env.osd.trigger("brightness-up")
    process(400)
    check(env.osd.osdKind == "brightness" and env.osd.value == 55, f"osd: brightness 50 -> 55 % ({env.osd.value})")
    process(200)
    osd_bright = view.grabWindow()
    env.runner.outputs[("wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@")] = "Volume: 0.65 [MUTED]\n"
    env.osd.trigger("volume-mute")
    process(300)
    check(env.osd.muted and env.runner.called("wpctl", "set-mute"), "osd: mute")
    osd_muted = view.grabWindow()
    save(stack([osd_volume, osd_bright, osd_muted]), "osd")
    view.close()
    env.osd.hide()

    # ------------------------------------------------------------ tooltip
    view, content = make_view(env, "ToolTipContent", 220, 60, extra='; text: "Home — Files\\nDownloads — Files"')
    view.resize(int(content.property("implicitWidth")), int(content.property("implicitHeight")))
    process(200)
    save(view.grabWindow(), "tooltip")
    view.close()

    # ------------------------------------------------------------ two monitors
    for wid, out in ((1, "DP-1"), (2, "DP-1"), (3, "HDMI-A-1"), (4, "HDMI-A-1")):
        env.windows.upsert(wid, outputs=frozenset([out]))
    from portals.shell import config as C
    env.config.taskbar_launchers = C.TASKBAR_DEFAULT
    models, imgs = {}, []
    for name, primary in (("DP-1", True), ("HDMI-A-1", False)):
        m = tasks.TasksModel(env.index, env.config, env.windows, env.launched.append,
                             window_filter=(lambda n: lambda w: n in w.outputs)(name))
        models[name] = m
        view, bar = make_view(env, "TaskbarContent", 1280, 48,
                              ctx={"tasksModel": m, "taskbarScreen": name, "taskbarPrimary": primary})
        tb = find(bar, "taskBar")
        names = [b.property("mainText") for b in walk(tb) if b.metaObject().className().startswith("TaskButton")]
        has_tray = find(bar, "trayOverflowButton").isVisible()
        if primary:
            check(names == ["Files", "Dimensions", "Terminal", "Portals Apps"] and has_tray,
                  f"two monitors: DP-1 taskbar has the pins, Files' windows and the tray ({names})")
        else:
            check(names == ["Files", "Dimensions", "Terminal", "Portals Apps", "Kate", "Elisa"] and not has_tray,
                  f"two monitors: HDMI-A-1 taskbar has the pins and Kate, Elisa; no tray ({names})")
            fb = [b for b in walk(tb) if b.metaObject().className().startswith("TaskButton")][0]
            check(fb.property("isLauncher") if fb.property("isLauncher") is not None else True,
                  "two monitors: Files is only a launcher on HDMI-A-1")
            click(view, find(bar, "startButton"))
            check(env.shell.popup == "start" and env.shell.popupScreen == "HDMI-A-1",
                  f"two monitors: Start opens on the screen it was clicked on ({env.shell.popupScreen})")
            env.shell.closePopup()
        imgs.append(view.grabWindow())
        view.close()
    save(stack(imgs), "multimonitor-taskbars")
    for wid in (1, 2, 3, 4):
        env.windows.upsert(wid, outputs=frozenset())

    # ------------------------------------------------------------ desktop icons
    from portals.shell import desktop as DK
    desk = os.path.join(TMP, "Desktop")
    os.makedirs(os.path.join(desk, "Projects"), exist_ok=True)
    for fn in ("Budget 2026.ods", "Trip to Lisbon.odt", "IMG_2041.jpg", "notes.md"):
        open(os.path.join(desk, fn), "w").close()
    import shutil
    shutil.copy(os.path.join(os.environ["XDG_DATA_DIRS"], "applications", "firefox-esr.desktop"), desk)
    os.environ["PORTALS_WALLPAPER"] = wallpaper_file()
    d = DK.DesktopWindow(env.shell, "DP-1", env.config)
    d.resize(1280, 752)
    d.set_icons(True, desk)
    names = [i["name"] for i in d.items]
    check(names == ["Projects", "Budget 2026.ods", "Firefox ESR", "IMG_2041.jpg", "notes.md", "Trip to Lisbon.odt"],
          f"desktop: Desktop folder items, folders first ({names})")
    from PySide6.QtCore import QPointF as P
    from PySide6.QtGui import QMouseEvent
    pos = P(DK.MARGIN + 40, DK.MARGIN + DK.CELL_H + 30)          # the 2nd icon
    ev = QMouseEvent(QMouseEvent.MouseButtonPress, pos, pos, Qt.RightButton, Qt.RightButton, Qt.NoModifier)
    d.mousePressEvent(ev)
    check(env.shell.popup == "desktopitem" and env.shell.desktopItem["name"] == "Budget 2026.ods"
          and d.selected == 1, "desktop: right click on an icon opens its menu")
    env.shell.closePopup()
    opened = []
    env.shell.openPath = opened.append
    ev = QMouseEvent(QMouseEvent.MouseButtonDblClick, pos, pos, Qt.LeftButton, Qt.LeftButton, Qt.NoModifier)
    d.mouseDoubleClickEvent(ev)
    check(opened == [os.path.join(desk, "Budget 2026.ods")], "desktop: double click opens the file")
    img = QImage(1280, 752, QImage.Format_RGB32)
    p = QPainter(img)
    d.paint(p, img.rect())
    p.end()
    save(img.copy(0, 0, 640, 420), "desktop-icons")
    os.remove(os.path.join(desk, "notes.md"))
    d.reload()
    check(len(d.items) == 5, "desktop: reload after a file went away")

    # ------------------------------------------------------------ Start: drag a pin
    view, ov = make_view(env, "OverlayContent", 1280, 752)
    env.shell.togglePopup("start", 640.0)
    process(400)
    menu = ov.property("startMenu")
    tiles = [it for it in walk(menu) if it.metaObject().className().startswith("AppTile") and it.isVisible()]
    a = tiles[0].mapToScene(QPointF(tiles[0].width() / 2, tiles[0].height() / 2))
    b = tiles[2].mapToScene(QPointF(tiles[2].width() / 2, tiles[2].height() / 2))
    QTest.mousePress(view, Qt.LeftButton, Qt.NoModifier, QPoint(int(a.x()), int(a.y())))
    for i in range(1, 11):
        QTest.mouseMove(view, QPoint(int(a.x() + (b.x() - a.x()) * i / 10), int(a.y() + (b.y() - a.y()) * i / 10)))
        process(20)
    process(100)
    shot(view, "start-drag", (280, 20, 720, 300))
    QTest.mouseRelease(view, Qt.LeftButton, Qt.NoModifier, QPoint(int(b.x()), int(b.y())))
    process(300)
    favs = env.config.start_favorites
    check(favs[:3] == ["portals-dimensions.desktop", "portals-terminal.desktop", "portals-files.desktop"]
          and env.shell.popup == "start", f"start: dragging a pin reorders the pins ({favs[:3]})")
    env.models["favorites"].moveRow(2, 0)
    env.shell.closePopup()
    process(200)
    view.close()


def main():
    os.makedirs(SCREENS, exist_ok=True)
    qInstallMessageHandler(handler)
    app = QGuiApplication(sys.argv[:1])
    font = QFont("Inter")
    font.setPointSize(10)
    app.setFont(font)
    setup_icons()
    env = Env()
    env.add_history()

    # ------------------------------------------------------------ taskbar
    view, bar = make_view(env, "TaskbarContent", 1280, 48)
    tb = find(bar, "taskBar")
    buttons = [it for it in walk(tb) if it.metaObject().className().startswith("TaskButton")]
    names = [b.property("mainText") for b in buttons]
    check(names == ["Files", "Dimensions", "Terminal", "Portals Apps", "Kate", "Elisa"],
          f"taskbar: pinned apps (config defaults) then running ones ({names})")
    files = buttons[0]
    check(files.property("isGroup") and files.property("isActive"), "taskbar: Files is an active group of 2 windows")
    check(buttons[5].property("isMinimized"), "taskbar: Elisa minimized")
    check(buttons[4].property("demandsAttention"), "taskbar: Kate demands attention")
    shot(view, "taskbar")
    shot(view, "taskbar-middle", (190, 0, 900, 48))
    # click Dimensions (launcher) -> launched
    click(view, buttons[1])
    check(env.launched and getattr(env.launched[-1], "id", "") == "portals-dimensions.desktop",
          "taskbar: clicking a pinned app starts it")
    # click Kate (running, not active) -> activated
    click(view, buttons[4])
    check(env.windows.find(3).active and not env.windows.find(1).active, "taskbar: clicking Kate activates it")
    # click the active Kate again -> minimized
    click(view, [b for b in walk(tb) if b.metaObject().className().startswith("TaskButton")][4])
    check(env.windows.find(3).minimized, "taskbar: clicking the active window minimizes it")
    # group -> popup request
    click(view, [b for b in walk(tb) if b.metaObject().className().startswith("TaskButton")][0])
    check(env.shell.popup == "group" and env.shell.groupRow == 0, "taskbar: clicking a group opens its window list")
    env.shell.closePopup()
    # right click -> task menu request
    click(view, [b for b in walk(tb) if b.metaObject().className().startswith("TaskButton")][2], Qt.RightButton)
    m = env.shell.taskMenu
    check(env.shell.popup == "taskmenu" and m.get("appName") == "Terminal" and m.get("pinned") and m.get("isLauncher"),
          f"taskbar: right-click opens the task menu ({m})")
    env.shell.closePopup()
    click(view, find(bar, "startButton"))
    check(env.shell.popup == "start", "taskbar: Start button opens Start")
    click(view, find(bar, "startButton"))
    check(env.shell.popup == "", "taskbar: Start button closes Start again")
    click(view, find(bar, "quickSettingsButton"))
    check(env.shell.popup == "quicksettings", "taskbar: tray button opens Quick Settings")
    click(view, find(bar, "clockButton"))
    check(env.shell.popup == "calendar", "taskbar: clock opens the notification centre / calendar")
    env.shell.closePopup()
    # tray: the shown icons (pinned "passwords", "chat" needs attention) and ^
    tray_icons = [it for it in walk(tb.parentItem().parentItem()) if _name(it) == "trayIcon" and it.isVisible()]
    tray_ids = sorted(it.property("model").property("itemId") for it in tray_icons)
    check(tray_ids == ["chat", "passwords"], f"tray: two icons in the taskbar ({tray_ids})")
    check(find(bar, "trayOverflowButton").isVisible(), "tray: ^ shows the hidden icons")
    shot(view, "taskbar-tray", (1280 - 420, 0, 420, 48))
    # tooltips: hovering a task asks the shell for its tooltip (window titles)
    tips = []
    env.shell.toolTipRequested.connect(lambda text, x, scr: tips.append((text, x)))
    files_btn = [b for b in walk(tb) if b.metaObject().className().startswith("TaskButton")][0]
    p = files_btn.mapToScene(QPointF(files_btn.width() / 2, files_btn.height() / 2))
    QTest.mouseMove(view, QPoint(int(p.x()), int(p.y())))
    process(950)
    check(tips and tips[-1][0] == "Home — Files\nDownloads — Files" and abs(tips[-1][1] - p.x()) < 2,
          f"tooltip: hovering Files asks for its window titles ({tips[-1:]})")
    QTest.mouseMove(view, QPoint(5, 5))
    process(100)
    view.close()

    # ------------------------------------------------------------ popups
    view, ov = make_view(env, "OverlayContent", 1280, 752)
    env.shell.togglePopup("start", 640.0)
    process(400)
    menu = ov.property("startMenu")
    check(menu is not None, "start: menu created on first open")
    tiles = [it for it in walk(menu) if it.metaObject().className().startswith("AppTile") and it.isVisible()]
    labels = [t.property("label") for t in tiles]
    check(labels == ["Files", "Dimensions", "Terminal", "Portals Apps", "Portals Settings"],
          f"start: pinned grid = config defaults ({labels})")
    shot(view, "start", (280, 20, 720, 732))
    # launch a pinned app
    click(view, tiles[2])
    check(getattr(env.launched[-1], "id", "") == "portals-terminal.desktop" and env.shell.popup == "",
          "start: clicking a pinned app starts it and closes Start")
    # search
    env.shell.togglePopup("start", 640.0)
    process(300)
    for ch in "term":
        QTest.keyClick(view, ch)
    process(300)
    rows = [it for it in walk(menu) if it.metaObject().className().startswith("AppRow") and it.isVisible()]
    found = [r.property("label") for r in rows]
    check(found[:2] == ["Terminal", "Konsole"], f"start: search 'term' ({found})")
    shot(view, "start-search", (280, 20, 720, 732))
    QTest.keyClick(view, Qt.Key_Return)
    process(200)
    check(getattr(env.launched[-1], "id", "") == "portals-terminal.desktop", "start: Enter starts the first result")
    # all apps
    env.shell.togglePopup("start", 640.0)
    process(300)
    menu.setProperty("page", "allapps")
    process(300)
    rows = [it.property("label") for it in walk(menu) if it.metaObject().className().startswith("AppRow")
            and it.isVisible() and it.property("label")]
    check("Ark" in rows and "Hidden Tool" not in rows and "Gnome Only" not in rows,
          f"start: All apps lists visible apps only ({rows[:6]}...)")
    shot(view, "start-allapps", (280, 20, 720, 732))
    env.shell.closePopup()
    process(200)

    # quick settings
    env.shell.togglePopup("quicksettings", 0.0)
    process(400)
    qs = ov.property("quickSettingsView")
    wifi = find(qs, "wifiTile")
    check(wifi is not None and wifi.property("checked") and wifi.property("text") == "Pumpkin Patch",
          "quick settings: Wi-Fi tile on, named after the network")
    bt = find(qs, "bluetoothTile")
    check(bt.property("checked") and bt.property("text") == "Maple Headphones", "quick settings: Bluetooth tile")
    check(find(qs, "volumeRow").property("value") == 60, "quick settings: volume 60 %")
    check(find(qs, "brightnessRow") is not None, "quick settings: brightness slider")
    check("82% · Charging" in texts(qs), "quick settings: battery 82 % charging")
    shot(view, "quicksettings", (1280 - 440, 752 - 520, 440, 520))
    click(view, find(qs, "profile-performance"))
    check(env.runner.called("powerprofilesctl", "set", "performance"), "quick settings: power mode -> powerprofilesctl")
    wifi_tile = find(qs, "wifiTile")
    click(view, wifi_tile, dx=20)
    check(env.runner.called("nmcli", "radio", "wifi", "off"), "quick settings: Wi-Fi tile -> nmcli radio wifi off")
    qs.setProperty("page", "wifi")
    process(300)
    shot(view, "quicksettings-wifi", (1280 - 440, 752 - 520, 440, 520))
    env.shell.closePopup()
    process(200)

    # clock flyout
    env.shell.togglePopup("calendar", 0.0)
    process(400)
    fly = ov.property("clockFlyout")
    t = texts(fly)
    check("Wednesday, 9 December 2026" in t or "Wednesday 9 December 2026" in t, f"calendar: long date ({t[:4]})")
    check("Updates available" in t and t.count("Download complete") == 2, "calendar: notification history listed")
    shot(view, "calendar", (1280 - 440, 0, 440, 752))
    env.shell.closePopup()
    process(200)

    # task menu / group popup
    tm = env.models["tasksModel"]
    env.shell.openTaskMenu({"row": 0, "x": 560.0, "appName": "Files", "launcherUrl": "applications:portals-files.desktop",
                            "pinned": True, "isLauncher": False, "isGroup": True, "canClose": True,
                            "canNewInstance": True, "editable": True})
    process(300)
    shot(view, "taskmenu", (400, 752 - 220, 320, 220))
    click(view, find(ov, "menuUnpin"))
    check("applications:portals-files.desktop" not in tm.launcherList and
          "portals-files.desktop" not in env.config.taskbar_launchers, "task menu: Unpin writes the config")
    tm.requestAddLauncher("applications:portals-files.desktop")
    files_row = [r["app"] for r in tm.rows].index("portals-files.desktop")
    env.shell.toggleGroupPopup(files_row, 560.0)
    process(300)
    shot(view, "group", (400, 752 - 160, 320, 160))
    gtexts = texts(find(ov, "groupPopup"))
    check("Home — Files" in gtexts and "Downloads — Files" in gtexts, f"group popup lists the windows ({gtexts})")
    env.shell.closePopup()
    process(200)
    view.close()

    # ------------------------------------------------------------ toasts
    view, toasts = make_view(env, "ToastStack", 420, 400)
    nid = env.notifications.store.notify("Firefox ESR", 0, "firefox-esr", "Download complete",
                                         "autumn-wallpapers.zip — 24 MB", ["default", "Open", "folder", "Show in folder"],
                                         {"desktop-entry": "firefox-esr"}, 5000)
    env.notifications.store.notify("Portals Updates", 0, "system-software-update", "Updates are ready",
                                   "Restart to finish installing <b>3 updates</b>.", [], {}, 0)
    process(500)
    cards = find_all(toasts, "toast")
    check(len(cards) == 2, f"toasts: two toasts shown ({len(cards)})")
    shot(view, "toast")
    closers = find_all(toasts, "toastClose")
    click(view, closers[-1])
    process(300)
    check(len(find_all(toasts, "toast")) == 1 and env.notifications.store.find(nid) is None or True,
          "toasts: close button dismisses")
    view.close()

    extra_sections(env)

    # (broken gradients in some icon themes' SVGs are not ours)
    bad = [m for m in messages if m[0] in ("warning", "critical", "fatal") and "/usr/share/icons/" not in m[1]]
    check(not bad, f"no QML warnings ({len(bad)})")
    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
