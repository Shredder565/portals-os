"""Shared fakes for the shell tests: a private XDG tree with the apps of the
plasmoid tests (tests/start/mocks/.../FakeApps.js), fake sysfs, canned
command output for Quick Settings, and a fixed clock."""
import os
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))       # portals/
LIB = os.path.join(ROOT, "lib")
QML = os.path.join(ROOT, "share", "shell", "qml")

# desktop id, Name, Icon, GenericName (same as FakeApps.js)
APPS = [
    ("org.kde.ark.desktop", "Ark", "ark", "Archiving Tool"),
    ("portals-files.desktop", "Files", "system-file-manager", "File Manager"),
    ("org.kde.dolphin.desktop", "Dolphin", "system-file-manager", "File Manager"),
    ("portals-terminal.desktop", "Terminal", "utilities-terminal", "Terminal"),
    ("portals-dimensions.desktop", "Dimensions", "portals-dimensions", "Web Browser"),
    ("org.kde.discover.desktop", "Discover", "plasmadiscover", "Software Center"),
    ("org.kde.elisa.desktop", "Elisa", "multimedia-audio-player", "Music Player"),
    ("firefox-esr.desktop", "Firefox ESR", "firefox-esr", "Web Browser"),
    ("org.kde.gwenview.desktop", "Gwenview", "gwenview", "Image Viewer"),
    ("org.kde.kate.desktop", "Kate", "accessories-text-editor", "Advanced Text Editor"),
    ("org.kde.kcalc.desktop", "KCalc", "accessories-calculator", "Scientific Calculator"),
    ("org.kde.konsole.desktop", "Konsole", "utilities-terminal", "Terminal"),
    ("libreoffice-calc.desktop", "LibreOffice Calc", "libreoffice-calc", "Spreadsheet"),
    ("libreoffice-writer.desktop", "LibreOffice Writer", "libreoffice-writer", "Word Processor"),
    ("org.kde.okular.desktop", "Okular", "okular", "Document Viewer"),
    ("portals-apps.desktop", "Portals Apps", "system-software-install", "Get apps for Portals"),
    ("portals-settings.desktop", "Portals Settings", "preferences-desktop", "Portals personalization"),
    ("org.kde.spectacle.desktop", "Spectacle", "applets-screenshooter", "Screenshot Capture Utility"),
    ("systemsettings.desktop", "System Settings", "preferences-system", "Configure your system"),
    ("thunderbird.desktop", "Thunderbird", "thunderbird", "Mail Client"),
    ("vlc.desktop", "VLC media player", "vlc", "Media Player"),
]

EXTRA = {
    # hidden from menus / other desktops: must not show up
    "hidden-tool.desktop": "[Desktop Entry]\nType=Application\nName=Hidden Tool\nExec=true\nNoDisplay=true\n",
    "gnome-only.desktop": "[Desktop Entry]\nType=Application\nName=Gnome Only\nExec=true\nOnlyShowIn=GNOME;\n",
}


def make_xdg(base=None):
    """XDG data/config dirs with the fake apps; returns env dict."""
    base = base or tempfile.mkdtemp(prefix="portals-shell-test-")
    data = os.path.join(base, "data")
    apps = os.path.join(data, "applications")
    os.makedirs(apps, exist_ok=True)
    for did, name, icon, generic in APPS:
        exe = did[:-8].split(".")[-1]
        with open(os.path.join(apps, did), "w") as f:
            f.write(f"[Desktop Entry]\nType=Application\nName={name}\nGenericName={generic}\n"
                    f"Icon={icon}\nExec={exe} %U\nCategories=Utility;\n")
    for fn, text in EXTRA.items():
        with open(os.path.join(apps, fn), "w") as f:
            f.write(text)
    cfg = os.path.join(base, "config")
    os.makedirs(cfg, exist_ok=True)
    write_recent(os.path.join(base, "home-data"), os.path.join(base, "Documents"))
    return {"XDG_DATA_HOME": os.path.join(base, "home-data"), "XDG_DATA_DIRS": data,
            "XDG_CONFIG_HOME": cfg, "XDG_CACHE_HOME": os.path.join(base, "cache"),
            "XDG_CURRENT_DESKTOP": "Portals:KDE", "HOME": base, "PATH": os.environ.get("PATH", "")}


RECENT = [("Budget 2026.ods", 1, "application/vnd.oasis.opendocument.spreadsheet"),
          ("Trip to Lisbon.odt", 3, "application/vnd.oasis.opendocument.text"),
          ("IMG_2041.jpg", 2, "image/jpeg"), ("Portals notes.md", 8, "text/markdown"),
          ("invoice-0423.pdf", 9, "application/pdf"), ("Autumn wallpaper.png", 12, "image/png"),
          ("old.txt", 30, "text/plain")]


def write_recent(data_home, docs, now=None):
    """recently-used.xbel like GTK/Qt apps write it (newest first in Start)."""
    from urllib.parse import quote
    now = time.time() if now is None else now
    os.makedirs(docs, exist_ok=True)
    os.makedirs(data_home, exist_ok=True)
    marks = []
    for name, days, mime in RECENT:
        p = os.path.join(docs, name)
        open(p, "w").close()
        stamp = time.strftime("%Y-%m-%dT%H:%M:%S.000000Z", time.gmtime(now - days * 86400 + 3600))
        marks.append(f'  <bookmark href="file://{quote(p)}" added="{stamp}" modified="{stamp}" visited="{stamp}">\n'
                     f'    <info><metadata owner="http://freedesktop.org"><mime:mime-type type="{mime}"/>'
                     f'</metadata></info>\n  </bookmark>')
    marks.append('  <bookmark href="file:///nonexistent/gone.txt" added="2026-01-01T00:00:00Z" '
                 'modified="2026-01-01T00:00:00Z" visited="2026-01-01T00:00:00Z"/>')
    with open(os.path.join(data_home, "recently-used.xbel"), "w") as f:
        f.write('<?xml version="1.0" encoding="UTF-8"?>\n<xbel version="1.0" '
                'xmlns:bookmark="http://www.freedesktop.org/standards/desktop-bookmarks" '
                'xmlns:mime="http://www.freedesktop.org/standards/shared-mime-info">\n' + "\n".join(marks) + "\n</xbel>\n")


def make_sysfs(base):
    """Battery 82 % charging on mains, one backlight at 50 %, Wi-Fi and
    Bluetooth radios (not blocked)."""
    def w(path, text):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text + "\n")
    ps = os.path.join(base, "power_supply")
    w(os.path.join(ps, "AC", "type"), "Mains")
    w(os.path.join(ps, "AC", "online"), "1")
    w(os.path.join(ps, "BAT0", "type"), "Battery")
    w(os.path.join(ps, "BAT0", "capacity"), "82")
    w(os.path.join(ps, "BAT0", "status"), "Charging")
    bl = os.path.join(base, "backlight")
    w(os.path.join(bl, "intel_backlight", "brightness"), "50")
    w(os.path.join(bl, "intel_backlight", "max_brightness"), "100")
    rf = os.path.join(base, "rfkill")
    w(os.path.join(rf, "rfkill0", "type"), "wlan")
    w(os.path.join(rf, "rfkill0", "soft"), "0")
    w(os.path.join(rf, "rfkill1", "type"), "bluetooth")
    w(os.path.join(rf, "rfkill1", "soft"), "0")
    return {"power": ps, "backlight": bl, "rfkill": rf}


SINKS_JSON = ('[{"index": 47, "name": "alsa_output.speakers", "description": "Speakers", "state": "RUNNING"},'
              ' {"index": 52, "name": "bluez_output.maple", "description": "Maple Headphones", "state": "IDLE"}]')

OUTPUTS = {
    ("nmcli", "-t", "-f", "WIFI-HW,WIFI", "radio"): "enabled:enabled\n",
    ("nmcli", "-t", "-f", "DEVICE,TYPE,STATE,CONNECTION", "device"):
        "wlan0:wifi:connected:Pumpkin Patch\nlo:loopback:connected (externally):lo\n",
    ("nmcli", "-t", "-f", "NAME,UUID,TYPE", "connection", "show"):
        "Pumpkin Patch:0b1c-uuid:802-11-wireless\nWired connection 1:77aa:802-3-ethernet\n",
    ("nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY", "device", "wifi", "list", "--rescan", "no"):
        "*:Pumpkin Patch:92:WPA2\n :Maple Street:64:WPA2\n :Cider House Guest:40:\n :Harvest\\:5G:30:WPA3\n"
        " :Pumpkin Patch:50:WPA2\n",
    ("wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"): "Volume: 0.60\n",
    ("pactl", "get-default-sink"): "alsa_output.speakers\n",
    ("pactl", "-f", "json", "list", "sinks"): SINKS_JSON,
    ("bluetoothctl", "show"): "Controller AA:BB:CC:DD:EE:FF Portals [default]\n\tPowered: yes\n",
    ("bluetoothctl", "devices", "Connected"): "Device 11:22:33:44:55:66 Maple Headphones\n",
    ("powerprofilesctl", "list"): "  performance:\n    Driver:     platform_profile\n    Degraded:   no\n\n"
                                  "* balanced:\n    Driver:     platform_profile\n\n"
                                  "  power-saver:\n    Driver:     platform_profile\n",
}


class FakeRunner:
    """Quick Settings command runner: canned output, records every call."""

    def __init__(self, outputs=None):
        self.outputs = dict(OUTPUTS if outputs is None else outputs)
        self.calls = []

    def have(self, tool):
        return True

    def run(self, argv, callback=None, key=None, stdin=None):
        self.calls.append((tuple(argv), stdin))
        out = self.outputs.get(tuple(argv))
        if callback:
            callback(0 if out is not None else 1, out or "")

    def called(self, *prefix):
        return [c for c, _ in self.calls if c[:len(prefix)] == prefix]


# Wednesday 9 December 2026, 14:32 (the plasmoid screenshots' date)
FIXED_NOW = time.mktime((2026, 12, 9, 14, 32, 0, 0, 0, -1))


class Clock:
    def __init__(self, t=FIXED_NOW):
        self.t = t

    def __call__(self):
        return self.t


# ------------------------------------------------------------------ tray

class FakeTrayApp:
    """A StatusNotifierItem with a dbusmenu, like an app using
    KStatusNotifierItem / libayatana-appindicator would export, on its own
    dbuswire connection. `calls` records what the shell asked for."""

    MENU = (0, {"children-display": "submenu"}, [
        (1, {"label": "_Open Maple Notes"}, []),
        (2, {"label": "Do not disturb", "toggle-type": "checkmark", "toggle-state": 1}, []),
        (3, {"type": "separator"}, []),
        (4, {"label": "More", "children-display": "submenu"}, [
            (5, {"label": "About"}, []),
            (6, {"label": "Hidden", "visible": False}, []),
        ]),
        (7, {"label": "Quit", "icon-name": "application-exit"}, []),
    ])

    def __init__(self, address, name=None, item_id="maple-notes", pixmap=True, menu=True, iface=None):
        from portals.shell import dbuswire as W
        self.W = W
        self.conn = W.Connection(address)
        self.iface = iface or "org.kde.StatusNotifierItem"
        self.name = name or f"org.kde.StatusNotifierItem-{os.getpid()}-{id(self) % 1000}"
        self.conn.request_name(self.name)
        self.calls = []
        red = bytes([255, 200, 40, 30]) * (22 * 22)          # ARGB, network order
        self.props = {"Category": "ApplicationStatus", "Id": item_id, "Title": "Maple Notes",
                      "Status": "Active", "IconName": "" if pixmap else "accessories-text-editor",
                      "IconPixmap": [(22, 22, red)] if pixmap else [], "IconThemePath": "",
                      "ToolTip": ("", [], "Maple Notes", "3 notes <b>unsaved</b>"),
                      "ItemIsMenu": False, "Menu": "/MenuBar" if menu else "/", "WindowId": 0}
        self.conn.export("/StatusNotifierItem", self._item)
        self.conn.export("/MenuBar", self._menu)
        from PySide6.QtCore import QSocketNotifier
        self.notifier = QSocketNotifier(self.conn.fileno(), QSocketNotifier.Read)
        self.notifier.activated.connect(lambda *a: self.conn.dispatch())

    def _sig(self, k):
        return {"IconPixmap": "a(iiay)", "ToolTip": "(sa(iiay)ss)", "ItemIsMenu": "b", "WindowId": "i",
                "Menu": "o"}.get(k, "s")

    def _item(self, msg):
        W = self.W
        if msg.interface == W.PROPS_IFACE and msg.member == "GetAll":
            if msg.body[0] != self.iface:
                raise W.DBusError("org.freedesktop.DBus.Error.UnknownInterface", msg.body[0])
            return "a{sv}", [{k: W.Variant(self._sig(k), v) for k, v in self.props.items()}]
        if msg.interface == self.iface:
            self.calls.append((msg.member, tuple(msg.body)))
            return None
        raise W.unknown_method(msg)

    def _menu(self, msg):
        W = self.W
        if msg.member == "GetLayout":
            def enc(node):
                nid, props, kids = node
                return (nid, {k: W.guess(v) for k, v in props.items()},
                        [W.Variant("(ia{sv}av)", enc(k)) for k in kids])
            return "u(ia{sv}av)", [7, enc(self.MENU)]
        if msg.member == "AboutToShow":
            self.calls.append(("AboutToShow", tuple(msg.body)))
            return "b", [False]
        if msg.member == "Event":
            self.calls.append(("Event", tuple(msg.body[:2])))
            return None
        raise W.unknown_method(msg)

    def register(self, watcher_name="org.kde.StatusNotifierWatcher"):
        self.conn.call(watcher_name, "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
                       "RegisterStatusNotifierItem", "s", [self.name], callback=lambda b: None,
                       errback=lambda e: self.calls.append(("register-error", str(e))))

    def set_prop(self, key, value, signal):
        self.props[key] = value
        self.conn.emit("/StatusNotifierItem", self.iface, signal)

    def quit(self):
        self.notifier.setEnabled(False)
        self.conn.close()


class FakeBusConn:
    """dbuswire.Connection stand-in for the render tests: records calls,
    answers dbusmenu with FakeTrayApp.MENU."""

    def __init__(self):
        self.calls = []
        self.closed = False
        self.unique_name = ":1.1"

    def call(self, destination, path, interface, member, signature="", args=(), callback=None, errback=None):
        self.calls.append((destination, path, member, tuple(args)))
        if callback:
            callback({"GetLayout": [7, FakeTrayApp.MENU], "AboutToShow": [False]}.get(member, []))
        return len(self.calls)

    def subscribe(self, *a, **kw):
        return None

    def unsubscribe(self, token):
        pass

    def close(self):
        self.closed = True


def network_order_pixmap(img):
    """QImage -> (w, h, ARGB32 network byte order bytes) like SNI IconPixmap."""
    import array
    import sys
    from PySide6.QtGui import QImage
    img = img.convertToFormat(QImage.Format_ARGB32)
    a = array.array("I")
    a.frombytes(bytes(img.constBits())[:img.width() * img.height() * 4])
    if sys.byteorder == "little":
        a.byteswap()
    return (img.width(), img.height(), a.tobytes())


def maple_pixmap(size=22):
    from PySide6.QtCore import Qt
    from PySide6.QtGui import QColor, QImage, QPainter
    img = QImage(size, size, QImage.Format_ARGB32)
    img.fill(Qt.transparent)
    p = QPainter(img)
    p.setRenderHint(QPainter.Antialiasing)
    p.setBrush(QColor("#E8731A"))
    p.setPen(Qt.NoPen)
    p.drawEllipse(2, 2, size - 4, size - 4)
    p.setBrush(QColor("#FFF3E0"))
    p.drawRect(size // 2 - 1, 5, 3, size - 10)
    p.drawRect(6, size // 2 - 1, size - 12, 3)
    p.end()
    return network_order_pixmap(img)


# item key, properties (as GetAll returns them)
TRAY_ITEMS = [
    ("org.kde.StatusNotifierItem-101-1/StatusNotifierItem",
     {"Id": "maple-notes", "Title": "Maple Notes", "Status": "Active", "IconName": "",
      "ToolTip": ("", [], "Maple Notes", "3 notes unsaved"), "Menu": "/MenuBar"}),
    (":1.40/org/ayatana/NotificationItem/nm_applet",
     {"Id": "nm-applet", "Title": "Network", "Status": "Active", "IconName": "network-wireless",
      "ToolTip": ("", [], "Pumpkin Patch", "Connected"), "Menu": "/MenuBar"}),
    ("org.kde.StatusNotifierItem-102-1/StatusNotifierItem",
     {"Id": "chat", "Title": "Chat", "Status": "NeedsAttention", "IconName": "internet-mail",
      "AttentionIconName": "mail-unread", "Menu": "/MenuBar"}),
    ("org.kde.StatusNotifierItem-103-1/StatusNotifierItem",
     {"Id": "games", "Title": "Games", "Status": "Active", "IconName": "applications-games", "Menu": "/"}),
    ("org.kde.StatusNotifierItem-104-1/StatusNotifierItem",
     {"Id": "passwords", "Title": "Passwords", "Status": "Active", "IconName": "dialog-password",
      "Menu": "/MenuBar"}),
    ("org.kde.StatusNotifierItem-105-1/StatusNotifierItem",
     {"Id": "updates", "Title": "Updates", "Status": "Passive", "IconName": "system-software-update"}),
]


def fake_tray(config):
    """A tray.Tray with TRAY_ITEMS and no D-Bus; tray.shown = passwords."""
    from portals.shell import tray as T
    config.set("tray", "shown", ["passwords"])
    t = T.Tray(config, conn=FakeBusConn())
    for n, (key, props) in enumerate(TRAY_ITEMS, 1):
        item = T._Item(key, n)
        item.props = dict(props)
        if props["Id"] == "maple-notes":
            item.props["IconPixmap"] = [maple_pixmap(22), maple_pixmap(44)]
        item.ready = True
        t.items[key] = item
        t.order.append(key)
        t._update_icon(item)
    t._rebuild()
    t.available = True
    return t
