"""Notifications: an org.freedesktop.Notifications server (spec 1.2) for
the toasts and the notification centre.

Only used when no other notification server has the name (on Plasma,
plasmashell has it and keeps showing its own popups): at start the shell
asks the session bus, and takes the name only if it is free; if the owner
goes away later, the shell takes over.

The D-Bus side is a QDBusVirtualObject (PySide6.QtDBus): every call
arrives as a QDBusMessage, so out-parameters (GetServerInformation) and
a{sv} hints need no adaptor classes. The bookkeeping (ids, replaces_id,
expiry, close reasons, history, grouping, Do not disturb) is in
NotificationStore, which has no D-Bus at all (tested in tests/shell).
"""
import time

from PySide6.QtCore import (QAbstractListModel, QByteArray, QDateTime, QModelIndex, QObject, Property, Qt,
                            QTimer, Signal, Slot)

SERVICE = "org.freedesktop.Notifications"
PATH = "/org/freedesktop/Notifications"
IFACE = "org.freedesktop.Notifications"

# NotificationClosed reasons
EXPIRED, DISMISSED, CLOSED_BY_CALL, UNDEFINED = 1, 2, 3, 4
URGENCY_LOW, URGENCY_NORMAL, URGENCY_CRITICAL = 0, 1, 2

DEFAULT_TIMEOUT_MS = 6000
MAX_HISTORY = 50

INTROSPECTION = """<interface name="org.freedesktop.Notifications">
  <method name="GetCapabilities"><arg type="as" direction="out"/></method>
  <method name="Notify">
    <arg name="app_name" type="s" direction="in"/><arg name="replaces_id" type="u" direction="in"/>
    <arg name="app_icon" type="s" direction="in"/><arg name="summary" type="s" direction="in"/>
    <arg name="body" type="s" direction="in"/><arg name="actions" type="as" direction="in"/>
    <arg name="hints" type="a{sv}" direction="in"/><arg name="expire_timeout" type="i" direction="in"/>
    <arg name="id" type="u" direction="out"/>
  </method>
  <method name="CloseNotification"><arg name="id" type="u" direction="in"/></method>
  <method name="GetServerInformation">
    <arg name="name" type="s" direction="out"/><arg name="vendor" type="s" direction="out"/>
    <arg name="version" type="s" direction="out"/><arg name="spec_version" type="s" direction="out"/>
  </method>
  <signal name="NotificationClosed"><arg name="id" type="u"/><arg name="reason" type="u"/></signal>
  <signal name="ActionInvoked"><arg name="id" type="u"/><arg name="action_key" type="s"/></signal>
  <signal name="ActivationToken"><arg name="id" type="u"/><arg name="activation_token" type="s"/></signal>
</interface>
"""

CAPABILITIES = ["body", "body-markup", "body-hyperlinks", "actions", "icon-static", "persistence"]


def _hint(hints, *names, default=None):
    for n in names:
        if n in hints:
            return hints[n]
    return default


def sanitize_body(body):
    """Keep the markup the spec allows (b i u a img→dropped), escape the rest
    for QML's StyledText."""
    import re
    allowed = {"b", "i", "u", "a", "br"}

    def tag(m):
        name = m.group(2).lower()
        if name in allowed:
            return m.group(0)
        return ""
    text = re.sub(r"<(/?)([a-zA-Z]+)[^>]*>", tag, body)
    # stray "<" or "&" that are not markup: escape
    text = re.sub(r"&(?![a-zA-Z]+;|#\d+;)", "&amp;", text)
    text = re.sub(r"<(?!/?(b|i|u|a|br)\b)", "&lt;", text)
    return text.replace("\n", "<br/>")


class Notification:
    __slots__ = ("id", "app_name", "app_icon", "summary", "body", "actions", "hints", "timeout",
                 "created", "updated", "urgency", "desktop_entry", "image", "expired", "resident", "transient")

    def as_row(self):
        return {"notificationId": self.id, "applicationName": self.app_name,
                "applicationIconName": self.app_icon or self.desktop_entry or "", "summary": self.summary,
                "body": self.body, "iconName": self.app_icon if self.image == "" else "",
                "image": self.image, "created": self.created, "updated": self.updated,
                "urgency": self.urgency, "closable": True,
                "hasDefaultAction": "default" in self.actions[::2],
                "actionNames": self.actions[::2], "actionLabels": self.actions[1::2],
                "isGroup": False, "isInGroup": False, "desktopEntry": self.desktop_entry}


class NotificationStore(QObject):
    """Ids, popups (toasts) and history; emits what the D-Bus side sends."""
    popupsChanged = Signal()
    historyChanged = Signal()
    closed = Signal(int, int)             # id, reason  -> NotificationClosed
    actionInvoked = Signal(int, str)      # id, key     -> ActionInvoked
    dndChanged = Signal()

    def __init__(self, parent=None, clock=time.time):
        super().__init__(parent)
        self._next = 1
        self.clock = clock
        self.popups = []        # [Notification] shown as toasts (newest last)
        self.history = []       # [Notification] in the centre (newest first)
        self.dnd = False
        self.timers = {}

    def notify(self, app_name, replaces_id, app_icon, summary, body, actions, hints, timeout):
        hints = dict(hints or {})
        n = None
        if replaces_id:
            n = self.find(replaces_id)
        now = self.clock()
        if n is None:
            n = Notification()
            n.id = replaces_id if replaces_id and replaces_id < self._next else self._next
            if n.id == self._next:
                self._next += 1
            n.created = now
            n.updated = 0
            fresh = True
        else:
            n.updated = now
            fresh = False
        n.app_name = app_name or ""
        n.summary = summary or ""
        n.body = sanitize_body(body or "")
        n.actions = [str(a) for a in (actions or [])]
        n.hints = hints
        urgency = _hint(hints, "urgency", default=URGENCY_NORMAL)
        try:
            n.urgency = int(urgency if not isinstance(urgency, (bytes, bytearray)) else urgency[0])
        except (TypeError, ValueError):
            n.urgency = URGENCY_NORMAL
        n.desktop_entry = str(_hint(hints, "desktop-entry", default="") or "")
        n.image = str(_hint(hints, "image-path", "image_path", default="") or "")
        if n.image.startswith("/"):
            n.image = "file://" + n.image
        n.app_icon = app_icon or ""
        if n.app_icon.startswith("/"):
            n.app_icon = "file://" + n.app_icon
        n.resident = bool(_hint(hints, "resident", default=False))
        n.transient = bool(_hint(hints, "transient", default=False))
        if timeout is None or timeout < 0:
            timeout = DEFAULT_TIMEOUT_MS
        n.timeout = 0 if n.urgency == URGENCY_CRITICAL else timeout
        n.expired = False
        if fresh:
            if not n.transient:
                self.history.insert(0, n)
                del self.history[MAX_HISTORY:]
        if not self.dnd or n.urgency == URGENCY_CRITICAL:
            if n not in self.popups:
                self.popups.append(n)
                del self.popups[:-3]
            self._arm(n)
        self.popupsChanged.emit()
        self.historyChanged.emit()
        return n.id

    def find(self, nid):
        for n in self.popups + self.history:
            if n.id == nid:
                return n
        return None

    def _arm(self, n):
        t = self.timers.pop(n.id, None)
        if t:
            t.stop()
        if n.timeout > 0:
            t = QTimer(self, singleShot=True, interval=n.timeout)
            t.timeout.connect(lambda nid=n.id: self.expire(nid))
            t.start()
            self.timers[n.id] = t

    def expire(self, nid):
        """Toast timed out: hidden, stays in the centre (spec: reason 1)."""
        self.timers.pop(nid, None)
        n = self.find(nid)
        if n is None:
            return
        n.expired = True
        if n in self.popups:
            self.popups.remove(n)
            self.popupsChanged.emit()
        if n not in self.history:
            self.closed.emit(nid, EXPIRED)

    def close(self, nid, reason):
        n = self.find(nid)
        if n is None:
            return False
        t = self.timers.pop(nid, None)
        if t:
            t.stop()
        if n in self.popups:
            self.popups.remove(n)
            self.popupsChanged.emit()
        if n in self.history:
            self.history.remove(n)
            self.historyChanged.emit()
        self.closed.emit(nid, reason)
        return True

    def hide_popup(self, nid):
        n = self.find(nid)
        if n is not None and n in self.popups:
            self.popups.remove(n)
            t = self.timers.pop(nid, None)
            if t:
                t.stop()
            self.popupsChanged.emit()

    def invoke(self, nid, key="default"):
        n = self.find(nid)
        if n is None or key not in n.actions[::2]:
            return False
        self.actionInvoked.emit(nid, key)
        if not n.resident:
            self.close(nid, DISMISSED)
        return True

    def clear_all(self):
        for n in list(self.history):
            self.close(n.id, DISMISSED)

    def set_dnd(self, on):
        if bool(on) != self.dnd:
            self.dnd = bool(on)
            if self.dnd:
                for n in list(self.popups):
                    if n.urgency != URGENCY_CRITICAL:
                        self.hide_popup(n.id)
            self.dndChanged.emit()


def grouped_rows(history):
    """History rows, GroupApplicationsFlat like Plasma: an app with more than
    one notification gets a header row, its notifications follow with
    isInGroup (newest app first)."""
    order, by_app = [], {}
    for n in history:
        key = n.app_name or n.desktop_entry
        if key not in by_app:
            by_app[key] = []
            order.append(key)
        by_app[key].append(n)
    rows = []
    for key in order:
        items = by_app[key]
        if len(items) > 1:
            first = items[0]
            rows.append({"notificationId": -1, "isGroup": True, "isInGroup": False,
                         "applicationName": first.app_name, "applicationIconName": first.app_icon or first.desktop_entry,
                         "summary": "", "body": "", "iconName": "", "image": "", "created": first.created,
                         "updated": 0, "closable": True, "groupKey": key, "hasDefaultAction": False})
            for n in items:
                r = n.as_row()
                r["isInGroup"] = True
                rows.append(r)
        else:
            rows.append(items[0].as_row())
    return rows


class NotificationModel(QAbstractListModel):
    """Rows for NotificationCard.qml (roles of libnotificationmanager)."""
    countChanged = Signal()
    ROLES = ["notificationId", "applicationName", "applicationIconName", "summary", "body", "iconName", "image",
             "created", "updated", "urgency", "closable", "hasDefaultAction", "isGroup", "isInGroup",
             "actionNames", "actionLabels", "desktopEntry", "groupKey"]

    def __init__(self, store, popups=False, parent=None):
        super().__init__(parent)
        self.store = store
        self.popups = popups
        self._rows = []
        self._ids = {int(Qt.UserRole) + 1 + i: r for i, r in enumerate(self.ROLES)}
        (store.popupsChanged if popups else store.historyChanged).connect(self.reload)
        self.reload()

    def roleNames(self):
        return {k: QByteArray(v.encode()) for k, v in self._ids.items()}

    def rowCount(self, parent=QModelIndex()):
        return 0 if parent.isValid() else len(self._rows)

    def data(self, index, role=Qt.DisplayRole):
        if not index.isValid() or index.row() >= len(self._rows):
            return None
        name = self._ids.get(int(role))
        v = self._rows[index.row()].get(name)
        if name in ("created", "updated"):
            return QDateTime.fromMSecsSinceEpoch(int(v * 1000)) if v else QDateTime()
        return v

    @Slot()
    def reload(self):
        rows = [n.as_row() for n in reversed(self.store.popups)] if self.popups else grouped_rows(self.store.history)
        self.beginResetModel()
        self._rows = rows
        self.endResetModel()
        self.countChanged.emit()

    def row(self, i):
        return self._rows[i] if 0 <= i < len(self._rows) else None

    count = Property(int, lambda self: len(self._rows), notify=countChanged)


class Notifications(QObject):
    """What the QML sees: popups + history models, DND, unread count, and
    the D-Bus server (start())."""
    changed = Signal()
    dndChanged = Signal()

    def __init__(self, parent=None, clock=time.time):
        super().__init__(parent)
        self.store = NotificationStore(self, clock)
        self.popupModel = NotificationModel(self.store, True, self)
        self.historyModelObj = NotificationModel(self.store, False, self)
        self._valid = False
        self._last_read = clock()
        self.clock = clock
        self.server = None
        self.store.historyChanged.connect(self.changed)
        self.store.dndChanged.connect(self.dndChanged)
        self.store.dndChanged.connect(self.changed)

    def start(self, bus=None):
        """Take org.freedesktop.Notifications if free; True if we serve it."""
        from .notifyserver import DBusServer
        self.server = DBusServer(self.store, bus, self)
        self.server.validChanged.connect(self._server_valid)
        return self.server.start()

    def _server_valid(self, ok):
        if ok != self._valid:
            self._valid = ok
            self.changed.emit()

    # ---- ClockBackend / Quick Settings API
    serverValid = Property(bool, lambda self: self._valid, notify=changed)
    count = Property(int, lambda self: len(self.store.history), notify=changed)
    unreadCount = Property(int, lambda self: min(99, sum(1 for n in self.store.history
                                                            if max(n.created, n.updated) > self._last_read)),
                           notify=changed)
    dndOn = Property(bool, lambda self: self.store.dnd, notify=dndChanged)
    historyModel = Property(QObject, lambda self: self.historyModelObj, constant=True)
    popups = Property(QObject, lambda self: self.popupModel, constant=True)

    @Slot(bool)
    def setDnd(self, on):
        self.store.set_dnd(on)

    @Slot()
    def clearAll(self):
        self.store.clear_all()

    @Slot(int)
    def closeNotification(self, row):
        r = self.historyModelObj.row(row)
        if r is None:
            return
        if r.get("isGroup"):
            for n in [n for n in self.store.history if (n.app_name or n.desktop_entry) == r.get("groupKey")]:
                self.store.close(n.id, DISMISSED)
        else:
            self.store.close(r["notificationId"], DISMISSED)

    @Slot(int)
    def activateNotification(self, row):
        r = self.historyModelObj.row(row)
        if r and not r.get("isGroup"):
            self.store.invoke(r["notificationId"], "default")

    @Slot(int)
    def closePopup(self, nid):
        self.store.close(nid, DISMISSED)

    @Slot(int)
    def hidePopup(self, nid):
        self.store.hide_popup(nid)

    @Slot(int, str)
    def invokeAction(self, nid, key):
        self.store.invoke(nid, key)

    @Slot()
    def markAllRead(self):
        self._last_read = self.clock()
        self.changed.emit()

    @Slot(str, str, str, result=int)
    def notifyLocal(self, app, summary, body):
        """For the shell itself (and tests)."""
        return self.store.notify(app, 0, "", summary, body, [], {}, -1)
