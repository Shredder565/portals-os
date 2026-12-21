#!/usr/bin/env python3
"""Offscreen render + smoke test for the org.portals.start plasmoid.

Loads contents/ui/MenuView.qml (the fullRepresentation content) through
TestHost.qml with mock KDE QML modules from ./mocks, drives a few
interactions and writes screenshots to ./screens/.

Usage:  python3 tests/start/render.py        (needs PySide6)
Exit status is non-zero if a check fails or QML reported warnings/errors.
"""
import os
import sys
import xml.etree.ElementTree as ET

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
os.environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")

from PySide6.QtCore import QPointF, QObject, QMetaObject, Q_ARG, Q_RETURN_ARG, Qt, QUrl, Slot, QtMsgType, qInstallMessageHandler, QTimer, QEventLoop
from PySide6.QtGui import QGuiApplication, QIcon
from PySide6.QtQuick import QQuickView, QQuickItem
from PySide6.QtTest import QTest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
PKG = os.path.join(ROOT, "share", "plasma", "plasmoids", "org.portals.start")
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
    """Stand-in for KLocalizedContext (i18n/i18nc/i18np as context functions)."""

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
    themes = ["Humanity", "Adwaita", "hicolor"]
    idx = {}
    for theme in themes:
        base = os.path.join("/usr/share/icons", theme)
        found = {}
        for dirpath, _, files in os.walk(base):
            for f in files:
                stem, ext = os.path.splitext(f)
                if ext not in (".svg", ".png"):
                    continue
                # prefer PNGs: some theme SVGs trip QtSvg warnings that are
                # not related to the code under test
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
    aliases = {"system-file-manager": "folder", "utilities-terminal": "terminal",
               "plasmadiscover": "system-software-install", "gwenview": "image-viewer",
               "okular": "x-office-document", "applets-screenshooter": "applets-screenshooter",
               "firefox-esr": "firefox", "go-next-symbolic": "go-next", "go-previous-symbolic": "go-previous",
               "search": "edit-find"}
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


def call(obj, name, *args):
    """Invoke a QML (JS) function on obj; all params/return are QVariant."""
    qargs = [Q_ARG("QVariant", a) for a in args]
    return QMetaObject.invokeMethod(obj, name, Qt.DirectConnection, Q_RETURN_ARG("QVariant"), *qargs)


def walk(item):
    """Depth-first walk over the visual item tree."""
    yield item
    for child in item.childItems():
        yield from walk(child)


def type_text(window, text):
    for ch in text:
        QTest.keyClick(window, ch)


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
    favorites = [f for f in (defaults.get("favorites") or "").split(",") if f]

    view = QQuickView()
    engine = view.engine()
    engine.addImportPath(MOCKS)
    i18n = I18n()
    ctx = engine.rootContext()
    ctx.setContextObject(i18n)
    ctx.setContextProperty("configFavorites", favorites)
    ctx.setContextProperty("mockIconPaths", icon_index())
    view.setResizeMode(QQuickView.SizeViewToRootObject)
    view.setSource(QUrl.fromLocalFile(os.path.join(HERE, "TestHost.qml")))
    if view.status() != QQuickView.Ready:
        for e in view.errors():
            print("ERROR", e.toString())
        sys.exit(2)
    view.show()
    view.requestActivate()
    process(400)

    host = view.rootObject()
    menu = host.property("menu")
    favs = host.property("favoritesObj")

    def shot(name):
        process(350)  # let opacity behaviours settle
        img = view.grabWindow()
        path = os.path.join(SCREENS, name)
        img.save(path)
        print("saved", path, img.width(), "x", img.height())

    # --- pinned
    check(favs.property("count") == len(favorites) == 5,
          f"pinned grid shows the 5 default favorites from main.xml ({favs.property('count')})")
    check(menu.property("page") == "pinned", "starts on the Pinned page")
    check(menu.property("appsModel") is not None, "found KICKER_ALL_MODEL via rootModel.modelForRow()")
    shot("pinned.png")

    # --- all apps
    menu.setProperty("page", "allapps")
    shot("allapps.png")
    QTest.keyClick(view, Qt.Key_Escape)
    process()
    check(menu.property("page") == "pinned", "Esc on All apps goes back to Pinned")

    # --- search: typing while focus is elsewhere must go to the search field
    menu.setProperty("page", "allapps")
    process()
    QTest.keyClick(view, Qt.Key_Tab)  # move focus off the search field
    QTest.keyClick(view, Qt.Key_Tab)
    process()
    type_text(view, "o")
    process()
    check(menu.property("searchText") == "o", f"typing anywhere focuses search (text={menu.property('searchText')!r})")
    QTest.keyClick(view, Qt.Key_Backspace)
    type_text(view, "fi")
    process()
    sm = menu.property("searchModel")
    check(sm is not None and sm.property("count") > 0, "search shows RunnerModel results")
    shot("search.png")

    before = host.property("closeRequests")
    QTest.keyClick(view, Qt.Key_Return)
    process()
    log = sm.property("triggerLog").toVariant() if hasattr(sm.property("triggerLog"), "toVariant") else sm.property("triggerLog")
    check(bool(log) and log[-1]["row"] == 0, f"Enter triggers the first result ({log[-1] if log else None})")
    check(host.property("closeRequests") == before + 1, "launching requests the popup to close")

    QTest.keyClick(view, Qt.Key_Escape)
    process()
    check(menu.property("searchText") == "", "Esc clears the search")
    QTest.keyClick(view, Qt.Key_Escape)
    process()
    QTest.keyClick(view, Qt.Key_Escape)
    process()
    check(host.property("closeRequests") == before + 2, "Esc on an empty Pinned page closes the menu")

    # --- context menu on the first pinned tile + power menu (extra screenshots)
    menu.setProperty("page", "pinned")
    process()
    first = None
    for item in walk(menu):
        if item.metaObject().className().startswith("AppTile") and item.property("label") == "Files":
            first = item
            break
    check(first is not None, "found the Files tile")
    if first is not None:
        pos = first.mapToScene(QPointF(first.property("width") / 2, first.property("height") / 2))
        QTest.mouseClick(view, Qt.RightButton, Qt.NoModifier, pos.toPoint())
        shot("context.png")
        QTest.keyClick(view, Qt.Key_Escape)
        process()
        # click "Unpin from Start" = first menu item, via keyboard on a fresh popup
        QTest.mouseClick(view, Qt.RightButton, Qt.NoModifier, pos.toPoint())
        process()
        QTest.keyClick(view, Qt.Key_Down)
        QTest.keyClick(view, Qt.Key_Return)
        process()
        check(not call(favs, "isFavorite", "portals-files.desktop") and favs.property("count") == len(favorites) - 1,
              "context menu 'Unpin from Start' removes the pin")

    power = None
    for item in walk(menu):
        if item.property("text") == "Power" and item.metaObject().className().startswith("ToolButton"):
            power = item
    check(power is not None, "found the power button")
    if power is not None:
        pos = power.mapToScene(QPointF(power.property("width") / 2, power.property("height") / 2))
        QTest.mouseClick(view, Qt.LeftButton, Qt.NoModifier, pos.toPoint())
        shot("power.png")
        before = host.property("closeRequests")
        QTest.keyClick(view, Qt.Key_Down)    # -> "Lock"
        QTest.keyClick(view, Qt.Key_Return)
        process()
        session = host.property("sessionObj")
        check(session.property("lastAction") == "lock" and host.property("closeRequests") == before + 1,
              f"power menu 'Lock' calls SessionManagement.lock() ({session.property('lastAction')!r})")

    env_noise = ("QFont::setPixelSize", "/usr/share/icons/")  # QtSvg + icon-theme files, not our QML
    noisy = [m for k, m in messages if k in ("warning", "critical", "fatal")
             and not any(n in m for n in env_noise)]
    print(f"\n{len(noisy)} QML warning(s)/error(s)")
    for m in noisy:
        print("  ", m)
    print(f"{len(failures)} failed check(s)")
    sys.exit(1 if failures or noisy else 0)


if __name__ == "__main__":
    main()
