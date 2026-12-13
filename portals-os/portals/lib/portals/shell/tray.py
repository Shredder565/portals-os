"""The system tray: StatusNotifierItem host (+ watcher) and dbusmenu.

  * org.kde.StatusNotifierWatcher is served by the shell only if nobody owns
    it yet (in a Plasma session kded6 does); otherwise the shell registers as
    a host with the running watcher. If that watcher goes away, the shell
    takes over.
  * Items (org.kde.StatusNotifierItem, also the org.freedesktop name some
    libraries use): Id, Title, Status, IconName / IconPixmap, AttentionIcon*,
    IconThemePath, ToolTip, ItemIsMenu, Menu. They are re-read when the item
    signals a change (NewIcon, NewToolTip, NewStatus, ...).
  * Left click -> Activate (an item that is only a menu, or has no Activate,
    gets its menu), middle -> SecondaryActivate, right -> its dbusmenu
    (com.canonical.dbusmenu: AboutToShow + GetLayout; a click sends
    Event(id, "clicked")), or ContextMenu when it has no menu; wheel -> Scroll.
  * Icons shown in the taskbar vs. in the overflow flyout (^, Windows 11:
    "hidden icons"): config tray.shown lists the item Ids shown in the
    taskbar; everything else is in the flyout, items that need attention
    are always shown, Passive items are hidden.

All D-Bus traffic goes through dbuswire (plain Python; see there why not
QtDBus) on a connection of its own, read via a QSocketNotifier.
"""
import array
import glob
import html
import os
import re
import sys

from PySide6.QtCore import (QAbstractListModel, QByteArray, QModelIndex, QObject, Property, Qt, QTimer,
                            Signal, Slot)

from . import dbuswire as W

WATCHER = "org.kde.StatusNotifierWatcher"
WATCHER_PATH = "/StatusNotifierWatcher"
ITEM_IFACES = ("org.kde.StatusNotifierItem", "org.freedesktop.StatusNotifierItem")
MENU_IFACE = "com.canonical.dbusmenu"

WATCHER_XML = """<!DOCTYPE node PUBLIC "-//freedesktop//DTD D-BUS Object Introspection 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd">
<node>
 <interface name="org.kde.StatusNotifierWatcher">
  <method name="RegisterStatusNotifierItem"><arg name="service" type="s" direction="in"/></method>
  <method name="RegisterStatusNotifierHost"><arg name="service" type="s" direction="in"/></method>
  <property name="RegisteredStatusNotifierItems" type="as" access="read"/>
  <property name="IsStatusNotifierHostRegistered" type="b" access="read"/>
  <property name="ProtocolVersion" type="i" access="read"/>
  <signal name="StatusNotifierItemRegistered"><arg type="s"/></signal>
  <signal name="StatusNotifierItemUnregistered"><arg type="s"/></signal>
  <signal name="StatusNotifierHostRegistered"/>
  <signal name="StatusNotifierHostUnregistered"/>
 </interface>
 <interface name="org.freedesktop.DBus.Properties">
  <method name="Get"><arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="v" direction="out"/></method>
  <method name="GetAll"><arg type="s" direction="in"/><arg type="a{sv}" direction="out"/></method>
 </interface>
 <interface name="org.freedesktop.DBus.Introspectable">
  <method name="Introspect"><arg type="s" direction="out"/></method>
 </interface>
</node>
"""


def split_item(key):
    """'service/path' or 'service' (path /StatusNotifierItem) -> (service, path)."""
    i = key.find("/")
    if i < 0:
        return key, "/StatusNotifierItem"
    return key[:i], key[i:]


class Watcher:
    """org.kde.StatusNotifierWatcher on a dbuswire.Connection."""

    def __init__(self, conn):
        self.conn = conn
        self.items = []
        self.hosts = []
        self.owner = False
        self._sub = None

    def start(self):
        try:
            r = self.conn.request_name(WATCHER)
        except W.DBusError:
            return False
        if r not in (W.PRIMARY_OWNER, W.ALREADY_OWNER):
            return False
        self.owner = True
        self.conn.export(WATCHER_PATH, self._call)
        self._sub = self.conn.subscribe(self._owner_changed, sender=W.BUS_NAME, interface=W.BUS_IFACE,
                                        member="NameOwnerChanged", sender_id=W.BUS_NAME)
        return True

    def stop(self):
        if self.owner:
            self.conn.unexport(WATCHER_PATH)
            self.conn.release_name(WATCHER)
            if self._sub:
                self.conn.unsubscribe(self._sub)
            self.owner = False

    def _props(self):
        return {"RegisteredStatusNotifierItems": W.Variant("as", list(self.items)),
                "IsStatusNotifierHostRegistered": W.Variant("b", bool(self.hosts)),
                "ProtocolVersion": W.Variant("i", 0)}

    def _call(self, msg):
        m, iface = msg.member, msg.interface
        if iface in (WATCHER, None) and m == "RegisterStatusNotifierItem":
            arg = msg.body[0] if msg.body else ""
            if arg.startswith("/"):
                key = msg.sender + arg
            else:
                key = arg + "/StatusNotifierItem"
            if key not in self.items:
                self.items.append(key)
                self.conn.emit(WATCHER_PATH, WATCHER, "StatusNotifierItemRegistered", "s", [key])
            return None
        if iface in (WATCHER, None) and m == "RegisterStatusNotifierHost":
            name = msg.body[0] if msg.body else msg.sender
            if name not in self.hosts:
                self.hosts.append(name)
                self.conn.emit(WATCHER_PATH, WATCHER, "StatusNotifierHostRegistered")
            return None
        if iface == W.PROPS_IFACE and m == "GetAll":
            return "a{sv}", [self._props() if msg.body[0] in (WATCHER, "") else {}]
        if iface == W.PROPS_IFACE and m == "Get":
            p = self._props().get(msg.body[1])
            if p is None:
                raise W.DBusError("org.freedesktop.DBus.Error.UnknownProperty", msg.body[1])
            return "v", [p]
        if iface == W.INTROSPECT_IFACE and m == "Introspect":
            return "s", [WATCHER_XML]
        raise W.unknown_method(msg)

    def _owner_changed(self, msg):
        name, _old, new = msg.body
        if new:
            return
        for key in [k for k in self.items if split_item(k)[0] == name]:
            self.items.remove(key)
            self.conn.emit(WATCHER_PATH, WATCHER, "StatusNotifierItemUnregistered", "s", [key])
        if name in self.hosts:
            self.hosts.remove(name)
            self.conn.emit(WATCHER_PATH, WATCHER, "StatusNotifierHostUnregistered")


# ------------------------------------------------------------------ helpers

def plain_text(s):
    """Tooltip markup -> text."""
    s = re.sub(r"<br\s*/?>", "\n", s or "", flags=re.I)
    return html.unescape(re.sub(r"<[^>]+>", "", s)).strip()


def mnemonic(label):
    """dbusmenu labels mark access keys with '_' ('__' is a literal one)."""
    return re.sub(r"_(.)|_$", lambda m: m.group(1) or "", label or "")


def best_pixmap(pixmaps, want=32):
    """[(w, h, ARGB32 network order bytes)] -> the one to use (smallest >= want, else the biggest)."""
    good = [p for p in pixmaps or [] if len(p) == 3 and p[0] > 0 and p[1] > 0 and len(p[2]) >= p[0] * p[1] * 4]
    if not good:
        return None
    big = [p for p in good if p[0] >= want]
    return min(big, key=lambda p: p[0]) if big else max(good, key=lambda p: p[0])


def pixmap_image(pixmap):
    """SNI pixmap (network byte order ARGB32) -> QImage."""
    from PySide6.QtGui import QImage
    w, h, data = pixmap
    a = array.array("I")
    a.frombytes(bytes(data[:w * h * 4]))
    if sys.byteorder == "little":
        a.byteswap()
    return QImage(a.tobytes(), w, h, w * 4, QImage.Format_ARGB32).copy()


def theme_path_icon(name, theme_path):
    """An icon file named `name` under an item's IconThemePath."""
    if not name or not theme_path:
        return ""
    for ext in ("png", "svg", "xpm"):
        p = os.path.join(theme_path, f"{name}.{ext}")
        if os.path.isfile(p):
            return p
    best = ""
    for p in glob.glob(os.path.join(glob.escape(theme_path), "**", name + ".*"), recursive=True)[:20]:
        if p.endswith((".png", ".svg")) and (not best or os.path.getsize(p) > os.path.getsize(best)):
            best = p
    return best


def parse_layout(node):
    """dbusmenu GetLayout node (id, props, children) -> dict."""
    nid, props, children = node
    kids = [parse_layout(c) for c in children if isinstance(c, tuple) and len(c) == 3]
    return {"id": int(nid), "label": mnemonic(props.get("label", "")),
            "enabled": bool(props.get("enabled", True)), "visible": bool(props.get("visible", True)),
            "separator": props.get("type", "standard") == "separator",
            "toggleType": props.get("toggle-type", ""), "checked": props.get("toggle-state", 0) == 1,
            "iconName": props.get("icon-name", ""),
            "hasSubmenu": props.get("children-display", "") == "submenu" or bool(kids), "children": kids}


# -------------------------------------------------------------------- models

ROLES = ["key", "itemId", "title", "icon", "toolTip", "status", "hasMenu", "shown"]
ROLE_IDS = {name: int(Qt.UserRole) + 1 + i for i, name in enumerate(ROLES)}


class TrayListModel(QAbstractListModel):
    countChanged = Signal()

    def __init__(self, parent=None):
        super().__init__(parent)
        self.rows = []

    def roleNames(self):
        return {rid: QByteArray(name.encode()) for name, rid in ROLE_IDS.items()}

    def rowCount(self, parent=QModelIndex()):
        return 0 if parent.isValid() else len(self.rows)

    def data(self, index, role=Qt.DisplayRole):
        if not index.isValid() or not 0 <= index.row() < len(self.rows):
            return None
        r = self.rows[index.row()]
        if int(role) == int(Qt.DisplayRole):
            return r["title"]
        for name, rid in ROLE_IDS.items():
            if rid == int(role):
                return r.get(name)
        return None

    def set_rows(self, rows):
        if rows == self.rows:
            return
        if [r["key"] for r in rows] == [r["key"] for r in self.rows]:
            self.rows = rows
            if rows:
                self.dataChanged.emit(self.index(0, 0), self.index(len(rows) - 1, 0))
            return
        self.beginResetModel()
        self.rows = rows
        self.endResetModel()
        self.countChanged.emit()

    count = Property(int, lambda self: len(self.rows), notify=countChanged)


class _Item:
    __slots__ = ("key", "service", "path", "owner", "iface", "props", "n", "rev", "sub", "ready")

    def __init__(self, key, n):
        self.key = key
        self.service, self.path = split_item(key)
        self.owner = self.service if self.service.startswith(":") else ""
        self.iface = ITEM_IFACES[0]
        self.props = {}
        self.n = n
        self.rev = 0
        self.sub = None
        self.ready = False


class TrayMenu(QObject):
    """The dbusmenu of one item, one level at a time (submenus replace the
    list, with a way back) for the shell's popup layer."""
    changed = Signal()

    def __init__(self, host):
        super().__init__(host)
        self.host = host
        self._root = None
        self._stack = []           # submenu ids
        self._service = self._path = ""
        self._key = ""
        self._sub = None
        self.loading = False

    def _node(self):
        node = self._root
        for sid in self._stack:
            node = next((c for c in node["children"] if c["id"] == sid), None) if node else None
        return node

    def _items(self):
        node = self._node()
        if not node:
            return []
        out = []
        for c in node["children"]:
            if not c["visible"]:
                continue
            if c["separator"] and (not out or out[-1]["separator"]):
                continue
            out.append({k: v for k, v in c.items() if k != "children"})
        while out and out[-1]["separator"]:
            out.pop()
        return out

    items = Property("QVariantList", _items, notify=changed)
    title = Property(str, lambda self: (self._node() or {}).get("label", "") if self._stack else "", notify=changed)
    canGoBack = Property(bool, lambda self: bool(self._stack), notify=changed)
    itemKey = Property(str, lambda self: self._key, notify=changed)
    busy = Property(bool, lambda self: self.loading, notify=changed)

    def load(self, key, service, path):
        conn = self.host.conn
        self.close()
        self._key, self._service, self._path = key, service, path
        self._root, self._stack, self.loading = None, [], True
        self.changed.emit()
        owner = self.host.owner_of(key)
        self._sub = conn.subscribe(lambda m: self._reload(), sender=service, interface=MENU_IFACE,
                                   member="LayoutUpdated", path=path, sender_id=owner or None)
        conn.call(service, path, MENU_IFACE, "AboutToShow", "i", [0], callback=lambda b: None,
                  errback=lambda e: None)
        self._event(0, "opened")
        self._reload()

    def _reload(self):
        key = self._key
        self.host.conn.call(self._service, self._path, MENU_IFACE, "GetLayout", "iias", [0, -1, []],
                            callback=lambda body: self._got(key, body), errback=lambda e: self._failed(key, e))

    def _got(self, key, body):
        if key != self._key:
            return
        try:
            self._root = parse_layout(body[1])
        except (TypeError, ValueError, IndexError):
            self._root = None
        self.loading = False
        # a submenu that went away: back to the top
        if self._stack and self._node() is None:
            self._stack = []
        self.changed.emit()

    def _failed(self, key, err):
        if key == self._key:
            print(f"portals-shell: tray menu of {key}: {err}", file=sys.stderr)
            self.loading = False
            self.changed.emit()

    def _event(self, nid, what):
        self.host.conn.call(self._service, self._path, MENU_IFACE, "Event", "isvu",
                            [nid, what, W.Variant("i", 0), 0])

    @Slot(int)
    def trigger(self, nid):
        node = self._node()
        item = next((c for c in (node or {}).get("children", []) if c["id"] == nid), None)
        if item and item["hasSubmenu"]:
            self.host.conn.call(self._service, self._path, MENU_IFACE, "AboutToShow", "i", [nid],
                                callback=lambda b: b and b[0] and self._reload(), errback=lambda e: None)
            self._stack.append(nid)
            self.changed.emit()
            return
        self._event(nid, "clicked")

    @Slot()
    def back(self):
        if self._stack:
            self._stack.pop()
            self.changed.emit()

    @Slot()
    def close(self):
        if self._key:
            self._event(0, "closed")
        if self._sub:
            self.host.conn.unsubscribe(self._sub)
            self._sub = None
        self._key = ""


class TrayImages:
    """Pixmap icons of the items, for the "tray" image provider."""

    def __init__(self):
        self.images = {}

    def provider(self):
        from PySide6.QtGui import QImage
        from PySide6.QtQuick import QQuickImageProvider
        images = self.images

        class Provider(QQuickImageProvider):
            def __init__(self):
                super().__init__(QQuickImageProvider.Image)

            def requestImage(self, id_, size, requested):
                img = images.get(id_.split("/")[0])
                if img is None:
                    img = QImage(1, 1, QImage.Format_ARGB32_Premultiplied)
                    img.fill(0)
                elif requested.width() > 0 and requested.height() > 0:
                    img = img.scaled(requested, Qt.KeepAspectRatio, Qt.SmoothTransformation)
                if size is not None:
                    try:
                        size.setWidth(img.width())
                        size.setHeight(img.height())
                    except AttributeError:
                        pass
                return img
        return Provider()


class Tray(QObject):
    """The host: items for the taskbar (shownModel) and the overflow flyout
    (hiddenModel); `menu` is the open dbusmenu."""
    availableChanged = Signal()
    menuRequested = Signal(str)        # item key: open the menu popup

    def __init__(self, config=None, conn=None, parent=None, has_theme_icon=None):
        super().__init__(parent)
        self.config = config
        self.conn = conn
        self.items = {}
        self.order = []
        self._n = 0
        self.watcher = None
        self.available = False
        self.images = TrayImages()
        self.shown = TrayListModel(self)
        self.hidden = TrayListModel(self)
        self._menu = TrayMenu(self)
        self._dirty = set()
        self._timer = QTimer(self, singleShot=True, interval=60)
        self._timer.timeout.connect(self._refresh_dirty)
        self._notifier = None
        self._has_theme_icon = has_theme_icon
        self.host_name = f"org.kde.StatusNotifierHost-{os.getpid()}"

    shownModel = Property(QObject, lambda self: self.shown, constant=True)
    hiddenModel = Property(QObject, lambda self: self.hidden, constant=True)
    menu = Property(QObject, lambda self: self._menu, constant=True)
    isAvailable = Property(bool, lambda self: self.available, notify=availableChanged)

    # ---- start-up
    def start(self, address=None):
        try:
            if self.conn is None:
                self.conn = W.Connection(address)
        except (OSError, W.DBusError) as e:
            print(f"portals-shell: no system tray ({e})", file=sys.stderr)
            return False
        from PySide6.QtCore import QSocketNotifier
        self._notifier = QSocketNotifier(self.conn.fileno(), QSocketNotifier.Read, self)
        self._notifier.activated.connect(self._readable)
        self.conn.on_closed = self._lost
        try:
            self.conn.request_name(self.host_name)
        except W.DBusError:
            pass
        c = self.conn
        c.subscribe(self._watcher_signal, sender=WATCHER, interface=WATCHER)
        c.subscribe(self._name_owner_changed, sender=W.BUS_NAME, interface=W.BUS_IFACE,
                    member="NameOwnerChanged", sender_id=W.BUS_NAME)
        self._connect_watcher()
        self.available = True
        self.availableChanged.emit()
        return True

    def stop(self):
        if self.conn and not self.conn.closed:
            if self.watcher:
                self.watcher.stop()
            self.conn.close()

    def _readable(self, *args):
        if self.conn and not self.conn.dispatch() and self._notifier:
            self._notifier.setEnabled(False)

    def _lost(self):
        if self._notifier:
            self._notifier.setEnabled(False)
        self.available = False
        self.availableChanged.emit()

    def _connect_watcher(self):
        if self.watcher is None or not self.watcher.owner:
            w = Watcher(self.conn)
            if w.start():
                self.watcher = w
        if self.watcher and self.watcher.owner:
            # our own watcher: register ourselves (in-process) and take its items
            if self.host_name not in self.watcher.hosts:
                self.watcher.hosts.append(self.host_name)
            for key in list(self.watcher.items):
                self._add(key)
            return
        self.conn.call(WATCHER, WATCHER_PATH, WATCHER, "RegisterStatusNotifierHost", "s", [self.host_name],
                       callback=lambda b: None, errback=lambda e: None)
        self.conn.call(WATCHER, WATCHER_PATH, W.PROPS_IFACE, "Get", "ss",
                       [WATCHER, "RegisteredStatusNotifierItems"],
                       callback=lambda body: [self._add(k) for k in (body[0] if body else [])],
                       errback=lambda e: print(f"portals-shell: tray watcher: {e}", file=sys.stderr))

    def _watcher_signal(self, msg):
        if self.watcher and self.watcher.owner and msg.sender != self.conn.unique_name:
            return            # another (stale) watcher's signals
        if msg.member == "StatusNotifierItemRegistered" and msg.body:
            self._add(msg.body[0])
        elif msg.member == "StatusNotifierItemUnregistered" and msg.body:
            self._remove(msg.body[0])

    def _name_owner_changed(self, msg):
        name, _old, new = msg.body
        if name == WATCHER and not new and not (self.watcher and self.watcher.owner):
            # the watcher went away: serve it ourselves (its items re-register)
            QTimer.singleShot(0, self._connect_watcher)
            return
        if not new:
            for item in [i for i in self.items.values() if i.service == name or i.owner == name]:
                self._remove(item.key)

    # ---- items
    def owner_of(self, key):
        item = self.items.get(key)
        return item.owner if item else ""

    def _add(self, key):
        if key in self.items:
            return
        self._n += 1
        item = _Item(key, self._n)
        self.items[key] = item
        self.order.append(key)
        if not item.owner:
            self.conn.call(W.BUS_NAME, W.BUS_PATH, W.BUS_IFACE, "GetNameOwner", "s", [item.service],
                           callback=lambda body: self._got_owner(item, body[0]),
                           errback=lambda e: self._remove(key))
        else:
            self._subscribe(item)
            self._fetch(item)

    def _got_owner(self, item, owner):
        if self.items.get(item.key) is item:
            item.owner = owner
            self._subscribe(item)
            self._fetch(item)

    def _subscribe(self, item):
        def changed(msg, item=item):
            if msg.member.startswith("New"):
                self._dirty.add(item.key)
                self._timer.start()
        item.sub = self.conn.subscribe(changed, sender=item.service, path=item.path, sender_id=item.owner)

    def _fetch(self, item, iface_index=0):
        iface = ITEM_IFACES[iface_index]

        def ok(body):
            if self.items.get(item.key) is not item:
                return
            item.iface = iface
            item.props = body[0] if body else {}
            item.ready = True
            item.rev += 1
            self._update_icon(item)
            self._rebuild()

        def failed(err):
            if self.items.get(item.key) is not item:
                return
            if iface_index + 1 < len(ITEM_IFACES) and not item.ready:
                self._fetch(item, iface_index + 1)
            elif not item.ready:
                print(f"portals-shell: tray item {item.key}: {err}", file=sys.stderr)
                self._remove(item.key)
        self.conn.call(item.service, item.path, W.PROPS_IFACE, "GetAll", "s", [iface], callback=ok,
                       errback=failed)

    def _refresh_dirty(self):
        keys, self._dirty = self._dirty, set()
        for k in keys:
            if k in self.items:
                self._fetch(self.items[k], ITEM_IFACES.index(self.items[k].iface))

    def _remove(self, key):
        item = self.items.pop(key, None)
        if item is None:
            return
        self.order.remove(key)
        if item.sub:
            self.conn.unsubscribe(item.sub)
        self.images.images.pop(str(item.n), None)
        if self._menu.itemKey == key:
            self._menu.close()
        self._rebuild()

    def _theme_has(self, name):
        if self._has_theme_icon is not None:
            return self._has_theme_icon(name)
        from PySide6.QtGui import QIcon
        return QIcon.hasThemeIcon(name)

    def _update_icon(self, item):
        p = item.props
        attention = p.get("Status") == "NeedsAttention"
        name = (attention and p.get("AttentionIconName")) or p.get("IconName") or ""
        pix = (attention and p.get("AttentionIconPixmap")) or p.get("IconPixmap") or []
        icon = ""
        if name:
            path = theme_path_icon(name, p.get("IconThemePath", ""))
            if path:
                icon = "file://" + path
            elif os.path.isabs(name):
                icon = "file://" + name
            elif self._theme_has(name) or not pix:
                icon = name
        if not icon:
            best = best_pixmap(pix)
            if best is not None:
                self.images.images[str(item.n)] = pixmap_image(best)
                icon = f"image://tray/{item.n}/{item.rev}"
        item.props["_icon"] = icon

    def _shown_ids(self):
        return list(self.config.get("tray", "shown", []) or []) if self.config is not None else []

    def row(self, item):
        p = item.props
        tip = p.get("ToolTip")
        title = p.get("Title") or p.get("Id") or ""
        text = ""
        if isinstance(tip, tuple) and len(tip) == 4:
            title = tip[2] or title
            text = plain_text(tip[3])
        tooltip = title + ("\n" + text if text and text != title else "")
        status = p.get("Status", "Active")
        item_id = p.get("Id") or item.key
        return {"key": item.key, "itemId": item_id, "title": title, "icon": p.get("_icon", ""),
                "toolTip": tooltip, "status": status, "hasMenu": bool(p.get("Menu")) and p.get("Menu") != "/",
                "shown": status == "NeedsAttention" or item_id in self._shown_ids()}

    def _rebuild(self):
        rows = [self.row(self.items[k]) for k in self.order if self.items[k].ready]
        rows = [r for r in rows if r["status"] != "Passive"]
        self.shown.set_rows([r for r in rows if r["shown"]])
        self.hidden.set_rows([r for r in rows if not r["shown"]])

    # ---- actions (QML)
    def _call_item(self, key, member, sig, args, errback=None):
        item = self.items.get(key)
        if item is None:
            return False
        self.conn.call(item.service, item.path, item.iface, member, sig, args, callback=lambda b: None,
                       errback=errback or (lambda e: None))
        return True

    @Slot(str)
    def activate(self, key):
        item = self.items.get(key)
        if item is None:
            return
        if item.props.get("ItemIsMenu") and self.row(item)["hasMenu"]:
            self.contextMenu(key)
            return

        def failed(err):
            if self.row(item)["hasMenu"]:
                self.contextMenu(key)
        self._call_item(key, "Activate", "ii", [0, 0], failed)

    @Slot(str)
    def secondaryActivate(self, key):
        self._call_item(key, "SecondaryActivate", "ii", [0, 0])

    @Slot(str, result=bool)
    def contextMenu(self, key):
        """True if the item's menu is opened by the shell (menuRequested)."""
        item = self.items.get(key)
        if item is None:
            return False
        if self.row(item)["hasMenu"]:
            self._menu.load(key, item.service, item.props["Menu"])
            self.menuRequested.emit(key)
            return True
        self._call_item(key, "ContextMenu", "ii", [0, 0])
        return False

    @Slot(str, int, bool)
    def scroll(self, key, delta, horizontal=False):
        self._call_item(key, "Scroll", "is", [int(delta), "horizontal" if horizontal else "vertical"])

    @Slot(str, bool)
    def setShown(self, key, shown):
        item = self.items.get(key)
        if item is None or self.config is None:
            return
        item_id = item.props.get("Id") or key
        ids = [i for i in self._shown_ids() if i != item_id]
        if shown:
            ids.append(item_id)
        self.config.set("tray", "shown", ids)
        self._rebuild()

    @Slot(str, result=bool)
    def isShown(self, key):
        item = self.items.get(key)
        return bool(item) and (item.props.get("Id") or key) in self._shown_ids()
