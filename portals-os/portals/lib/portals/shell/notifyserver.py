"""D-Bus side of the notification server (PySide6.QtDBus).

An exported QObject with typed slots and signals: QtDBus derives the D-Bus
signatures from them (Notify(s u s s s as a{sv} i) -> u, signals with
uint32 arguments), which is what libnotify and the other clients check.
GetServerInformation has four out-arguments, so it takes the
QDBusMessage and replies itself.

The name is requested with DontQueue: if another server (plasmashell,
dunst, mako ...) owns it, the shell stays passive and watches it, and takes
over when that server goes away.
"""
from PySide6.QtCore import ClassInfo, QObject, Signal, Slot
from PySide6.QtDBus import (QDBusConnection, QDBusConnectionInterface, QDBusMessage, QDBusServiceWatcher)

from . import notifications as N


def hints_to_dict(h):
    """a{sv} hints -> plain Python values (structures such as image-data are
    left out: they arrive as QDBusArgument)."""
    out = {}
    try:
        items = dict(h).items()
    except (TypeError, ValueError):
        return out
    for k, v in items:
        if hasattr(v, "variant"):          # QDBusVariant
            v = v.variant()
        if isinstance(v, (str, int, float, bool, bytes, bytearray)):
            out[str(k)] = v
    return out


def registered(reply):
    """registerService() reply -> True if we got the name (PySide6 hands the
    enum back as a plain int)."""
    if not reply.isValid():
        return False
    v = reply.value()
    want = QDBusConnectionInterface.ServiceRegistered
    return v == want or getattr(v, "value", v) == getattr(want, "value", want)


@ClassInfo({"D-Bus Interface": N.IFACE})
class _Exported(QObject):
    NotificationClosed = Signal("uint", "uint")
    ActionInvoked = Signal("uint", str)

    def __init__(self, server):
        super().__init__(server)
        self.server = server

    @Slot(result="QStringList")
    def GetCapabilities(self):
        return list(N.CAPABILITIES)

    @Slot(QDBusMessage)
    def GetServerInformation(self, msg):
        msg.setDelayedReply(True)
        reply = msg.createReply()
        reply.setArguments(["Portals", "Portals", "1.0", "1.2"])
        self.server.bus.send(reply)

    @Slot(str, "uint", str, str, str, "QStringList", "QVariantMap", int, result="uint")
    def Notify(self, app_name, replaces_id, app_icon, summary, body, actions, hints, expire_timeout):
        return self.server.store.notify(app_name, int(replaces_id), app_icon, summary, body,
                                        list(actions or []), hints_to_dict(hints), int(expire_timeout))

    @Slot("uint")
    def CloseNotification(self, nid):
        self.server.store.close(int(nid), N.CLOSED_BY_CALL)


class DBusServer(QObject):
    validChanged = Signal(bool)

    def __init__(self, store, bus=None, parent=None):
        super().__init__(parent)
        self.store = store
        self.bus = bus if bus is not None else QDBusConnection.sessionBus()
        self.obj = _Exported(self)
        self.owner = False
        self.watcher = None
        store.closed.connect(lambda nid, reason: self.owner and self.obj.NotificationClosed.emit(nid, reason))
        store.actionInvoked.connect(lambda nid, key: self.owner and self.obj.ActionInvoked.emit(nid, key))

    def start(self):
        if not self.bus.isConnected():
            return False
        self.watcher = QDBusServiceWatcher(N.SERVICE, self.bus, QDBusServiceWatcher.WatchForUnregistration, self)
        self.watcher.serviceUnregistered.connect(lambda name: self.try_own())
        return self.try_own()

    def other_owner(self):
        reg = self.bus.interface().isServiceRegistered(N.SERVICE)
        return reg.isValid() and bool(reg.value())

    def try_own(self):
        if self.owner:
            return True
        if self.other_owner():
            return False                  # e.g. plasmashell: it shows the notifications
        if not self.bus.registerObject(N.PATH, self.obj, QDBusConnection.ExportAllSlots |
                                       QDBusConnection.ExportAllSignals):
            return False
        r = self.bus.interface().registerService(N.SERVICE, QDBusConnectionInterface.DontQueueService,
                                                 QDBusConnectionInterface.DontAllowReplacement)
        if not registered(r):
            self.bus.unregisterObject(N.PATH)
            return False
        self.owner = True
        self.validChanged.emit(True)
        return True

    def stop(self):
        if self.owner:
            self.bus.unregisterService(N.SERVICE)
            self.bus.unregisterObject(N.PATH)
            self.owner = False
            self.validChanged.emit(False)
