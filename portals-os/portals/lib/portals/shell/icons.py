"""The "icon" QML image provider: image://icon/NAME?color=#rrggbb&fallback=NAME

Theme icons through QIcon.fromTheme (the user's icon theme, Breeze on
Portals), with a few Portals fallbacks for names a theme may lack; absolute
paths work too. With `color`, the icon is drawn as a mask in that colour
(what Kirigami.Icon does for isMask / symbolic icons).
"""
import os
from urllib.parse import parse_qs, unquote

from PySide6.QtCore import QSize, Qt
from PySide6.QtGui import QColor, QIcon, QImage, QPainter
from PySide6.QtQuick import QQuickImageProvider

# name -> alternatives tried in order (Breeze names in our QML; the
# alternatives are GNOME/Adwaita names, so other icon themes work too)
ALIASES = {
    "system-file-manager": ["folder", "inode-directory"],
    "utilities-terminal": ["terminal", "org.gnome.Terminal", "konsole"],
    "firefox-esr": ["firefox", "web-browser", "internet-web-browser"],
    "portals-dimensions": ["web-browser", "internet-web-browser"],
    "portals-apps": ["system-software-install", "plasmadiscover", "applications-other"],
    "portals-settings": ["preferences-system", "preferences-desktop", "systemsettings"],
    "search": ["edit-find-symbolic", "system-search-symbolic", "edit-find", "system-search"],
    "start-here-kde-symbolic": ["start-here", "start-here-symbolic"],
    "network-wireless-on": ["network-wireless-signal-excellent-symbolic", "network-wireless"],
    "network-wireless-off": ["network-wireless-disabled-symbolic", "network-wireless-offline-symbolic"],
    "network-wireless-acquiring": ["network-wireless-acquiring-symbolic"],
    "network-wireless-disconnected": ["network-wireless-offline-symbolic", "network-wireless-disabled-symbolic"],
    "network-wireless-connected-100": ["network-wireless-signal-excellent-symbolic"],
    "network-wireless-connected-75": ["network-wireless-signal-good-symbolic"],
    "network-wireless-connected-50": ["network-wireless-signal-ok-symbolic"],
    "network-wireless-connected-25": ["network-wireless-signal-weak-symbolic"],
    "network-wireless-connected-00": ["network-wireless-signal-none-symbolic"],
    "network-wired-activated": ["network-wired-symbolic"],
    "network-disconnect": ["network-offline-symbolic", "network-wired-disconnected-symbolic"],
    "network-unavailable": ["network-offline-symbolic"],
    "network-flightmode-on": ["airplane-mode-symbolic", "airplane-mode"],
    "network-flightmode-off": ["airplane-mode-disabled-symbolic", "airplane-mode-symbolic"],
    "network-bluetooth-activated": ["bluetooth-active-symbolic", "bluetooth-active", "bluetooth"],
    "network-bluetooth-inactive": ["bluetooth-disabled-symbolic", "bluetooth-disabled"],
    "notifications": ["preferences-system-notifications-symbolic", "preferences-system-notifications"],
    "notifications-disabled": ["notifications-disabled-symbolic", "notification-disabled-symbolic"],
    "redshift-status-on": ["night-light-symbolic"],
    "redshift-status-off": ["night-light-disabled-symbolic"],
    "video-display-brightness": ["display-brightness-symbolic", "display-brightness"],
    "battery-profile-powersave": ["power-profile-power-saver-symbolic"],
    "speedometer": ["power-profile-balanced-symbolic"],
    "battery-profile-performance": ["power-profile-performance-symbolic"],
    "configure": ["emblem-system-symbolic", "preferences-system-symbolic"],
    "window-pin": ["view-pin-symbolic", "pin-symbolic"],
    "window-unpin": ["view-pin-symbolic", "pin-symbolic"],
    "window-new": ["window-new-symbolic", "tab-new-symbolic"],
    "window-close": ["window-close-symbolic"],
    "go-next-symbolic": ["go-next"],
    "go-next": ["go-next-symbolic", "pan-end-symbolic"],
    "go-previous": ["go-previous-symbolic", "pan-start-symbolic"],
    "go-up": ["go-up-symbolic", "pan-up-symbolic"],
    "checkmark": ["object-select-symbolic", "emblem-ok-symbolic", "dialog-ok"],
    "document-open": ["document-open-symbolic", "folder-open-symbolic"],
    "edit-delete": ["edit-delete-symbolic", "user-trash-symbolic"],
    "go-previous-symbolic": ["go-previous"],
    "system-shutdown": ["system-shutdown-symbolic", "application-exit"],
    "application-x-executable": ["application-x-executable-symbolic", "unknown"],
}
for _v in ("muted", "low", "medium", "high"):
    ALIASES[f"audio-volume-{_v}"] = [f"audio-volume-{_v}-symbolic"]
for _lvl in ("000", "010", "020", "030", "040", "050", "060", "070", "080", "090", "100"):
    _n = str(int(_lvl))
    ALIASES[f"battery-{_lvl}"] = [f"battery-level-{_n}-symbolic"]
    ALIASES[f"battery-{_lvl}-charging"] = [f"battery-level-{_n}-charging-symbolic",
                                           "battery-level-100-charged-symbolic"]

# symbolic icons without an explicit colour get this one (KIconLoader does
# the same with the palette's text colour); set by the shell from its theme
SYMBOLIC_COLOR = "#F3E6D6"


def candidates(name, fallback="", mask=False):
    """Names to try for `name`, in order. For masks (monochrome), symbolic
    variants first."""
    base = name[: -len("-symbolic")] if name.endswith("-symbolic") else name
    out = [name, base + "-symbolic" if base == name else base]
    for n in list(out):
        out.extend(ALIASES.get(n, []))
    if mask:
        out = [n for n in out if n.endswith("-symbolic")] + [n for n in out if not n.endswith("-symbolic")]
    if fallback and not mask:
        out.append(fallback)
        out.extend(ALIASES.get(fallback, []))
    seen, res = set(), []
    for n in out:
        if n not in seen:
            seen.add(n)
            res.append(n)
    return res


def lookup(name, fallback="", mask=False):
    """(QIcon, theme name used) for a name/path; null QIcon if nothing found."""
    if not name:
        return QIcon(), ""
    if name.startswith("file://"):
        name = unquote(name[7:])
    if os.path.isabs(name):
        return (QIcon(name), "") if os.path.exists(name) else (QIcon(), "")
    for n in candidates(name, fallback, mask):
        if QIcon.hasThemeIcon(n):
            return QIcon.fromTheme(n), n
    return QIcon(), ""


def render(name, size, color=None, fallback=""):
    """QImage of the icon at `size` (QSize), recoloured if `color`."""
    icon, used = lookup(name, fallback, mask=color is not None)
    if icon.isNull():
        return QImage()
    pm = icon.pixmap(size)
    if pm.isNull():
        return QImage()
    img = pm.toImage().convertToFormat(QImage.Format_ARGB32_Premultiplied)
    if img.size() != size:
        img = img.scaled(size, Qt.KeepAspectRatio, Qt.SmoothTransformation)
    if color is None and used.endswith("-symbolic") and SYMBOLIC_COLOR:
        color = QColor(SYMBOLIC_COLOR)
    if color is not None:
        p = QPainter(img)
        p.setCompositionMode(QPainter.CompositionMode_SourceIn)
        p.fillRect(img.rect(), color)
        p.end()
    return img


class IconProvider(QQuickImageProvider):
    def __init__(self):
        super().__init__(QQuickImageProvider.Image)

    def requestImage(self, id_, size, requested):
        name, _, query = id_.partition("?")
        name = unquote(name)
        opts = {k: v[0] for k, v in parse_qs(query).items()}
        w = requested.width() if requested.width() > 0 else 64
        h = requested.height() if requested.height() > 0 else w
        color = QColor(opts["color"]) if opts.get("color") else None
        img = render(name, QSize(w, h), color, opts.get("fallback", ""))
        if img.isNull():
            img = QImage(1, 1, QImage.Format_ARGB32_Premultiplied)
            img.fill(Qt.transparent)
            # 1x1 transparent means "not found": QML checks the size
        if size is not None:
            try:
                size.setWidth(img.width())
                size.setHeight(img.height())
            except AttributeError:
                pass
        return img
