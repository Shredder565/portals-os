#!/usr/bin/env python3
"""Offscreen render + interaction test for the org.portals.quicksettings plasmoid.

Loads the applet's real contents/ui/main.qml through TestHost.qml (a fake
panel). Mocks:
  * QML file mocks in ./mocks: Kirigami, PlasmaComponents3, PlasmaCore.Types,
    PlasmaExtras.Representation, Plasma5Support.DataSource and a minimal
    org.kde.plasma.plasmoid (PlasmoidItem shows the compact representation
    in place and the full one in a popup when expanded).
  * Python-registered mock types (below) for every upstream backend module
    Backend.qml imports, with the same type / property / slot names as the
    Plasma 6.3 sources: org.kde.plasma.networkmanagement,
    org.kde.plasma.private.volume, org.kde.plasma.private.battery,
    org.kde.plasma.private.batterymonitor,
    org.kde.plasma.private.brightnesscontrolplugin, org.kde.bluezqt,
    org.kde.notificationmanager. Every backend call is logged in CALLS.

Drives clicks / sliders, checks the mocks saw the right calls and writes
screenshots to ./screens/ (button.png, flyout.png, wifi-list.png).

Usage:  python3 tests/quicksettings/render.py        (needs PySide6)
Exit status is non-zero if a check fails or QML reported warnings/errors.
"""
import os
import re
import sys
import tempfile
import warnings
import xml.etree.ElementTree as ET
from enum import IntEnum

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
os.environ.setdefault("QT_QUICK_CONTROLS_STYLE", "Basic")
warnings.filterwarnings("ignore", category=DeprecationWarning)

from PySide6.QtCore import (QAbstractListModel, QByteArray, QDateTime, QEnum, QEventLoop, QModelIndex, QObject,
                            QPoint, QPointF, QRect, Property, Qt, QTimer, QUrl, QtMsgType, Signal, Slot,
                            qInstallMessageHandler)
from PySide6.QtGui import QGuiApplication, QIcon
from PySide6.QtQml import (QQmlPropertyMap, qmlRegisterSingletonInstance, qmlRegisterType,
                           qmlRegisterUncreatableType)
from PySide6.QtQuick import QQuickView
from PySide6.QtTest import QTest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
PKG = os.path.join(ROOT, "share", "plasma", "plasmoids", "org.portals.quicksettings")
SCREENS = os.path.join(HERE, "screens")
MOCKS = os.path.join(HERE, "mocks")

messages = []   # (kind, text)
failures = []
CALLS = []      # (name, args...) of every mocked backend call
INSTANCES = {}  # type name -> last QML-created instance


def handler(mode, context, message):
    kind = {QtMsgType.QtDebugMsg: "debug", QtMsgType.QtInfoMsg: "info",
            QtMsgType.QtWarningMsg: "warning", QtMsgType.QtCriticalMsg: "critical",
            QtMsgType.QtFatalMsg: "fatal"}.get(mode, "other")
    where = f" ({context.file}:{context.line})" if context.file else ""
    messages.append((kind, message + where))
    print(f"[qml {kind}] {message}{where}", flush=True)


def log_call(*entry):
    CALLS.append(entry)
    print("  backend call:", entry, flush=True)


def called(name):
    return [c for c in CALLS if c[0] == name]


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

    @Slot(str, str, "QVariant", result=str)
    def i18np(self, one, many, n):
        return self._sub(one if n == 1 else many, [n])


class MockLog(QObject):
    """`mockLog` context object: DataSource mock reports connectSource() here."""

    @Slot(str, str)
    def add(self, engine, source):
        log_call("connectSource", engine, source)


class MockClock(QObject):
    nowChanged = Signal()

    def __init__(self):
        super().__init__()
        self._now = QDateTime.currentDateTime()

    now = Property(QDateTime, lambda self: self._now, notify=nowChanged)


# --- tiny helper: QObject classes with notifying properties ------------------

def qobject_type(name, props, base=QObject):
    """Build a QObject subclass with Property(type) + <prop>Changed signals.
    props: {name: (type, default)}; instances get attributes _<name>."""
    ns = {}
    for prop in props:
        ns[prop + "Changed"] = Signal()

    def make(prop, typ):
        def getter(self):
            return getattr(self, "_" + prop)

        def setter(self, value):
            if getattr(self, "_" + prop) != value:
                setattr(self, "_" + prop, value)
                getattr(self, prop + "Changed").emit()
                self.on_set(prop, value)
        return Property(typ, getter, setter, notify=ns[prop + "Changed"])

    for prop, (typ, _) in props.items():
        ns[prop] = make(prop, typ)

    def __init__(self, parent=None):
        base.__init__(self, parent)
        for prop, (_, default) in props.items():
            setattr(self, "_" + prop, list(default) if isinstance(default, list) else default)
        INSTANCES[name] = self
        self.init()

    ns["__init__"] = __init__
    ns["init"] = lambda self: None
    ns["on_set"] = lambda self, prop, value: None
    ns["put"] = lambda self, prop, value: getattr(type(self), prop).fset(self, value)
    return type(name, (base,), ns)


class RoleListModel(QAbstractListModel):
    """List model over a list of dicts; ROLES = [role names]."""
    ROLES = []

    def __init__(self, parent=None, rows=None):
        super().__init__(parent)
        self.rows = rows if rows is not None else []

    def roleNames(self):
        return {int(Qt.UserRole) + 1 + i: QByteArray(r.encode()) for i, r in enumerate(self.ROLES)}

    def rowCount(self, parent=QModelIndex()):
        return 0 if parent.isValid() else len(self.rows)

    def data(self, index, role=Qt.DisplayRole):
        if not index.isValid() or index.row() >= len(self.rows):
            return None
        r = int(role) - int(Qt.UserRole) - 1
        if 0 <= r < len(self.ROLES):
            return self.rows[index.row()].get(self.ROLES[r])
        if int(role) == int(Qt.DisplayRole) and self.ROLES:
            return self.rows[index.row()].get(self.ROLES[0])
        return None

    def changed_all(self):
        if self.rows:
            self.dataChanged.emit(self.index(0), self.index(len(self.rows) - 1))


# --- org.kde.plasma.networkmanagement ----------------------------------------

class NMEnums(QObject):
    @QEnum
    class ConnectionStatus(IntEnum):
        UnknownState = 0
        Activating = 1
        Activated = 2
        Deactivating = 3
        Deactivated = 4

    @QEnum
    class ConnectionType(IntEnum):
        UnknownConnectionType = 0
        Adsl = 1
        Bluetooth = 2
        Bond = 3
        Bridge = 4
        Cdma = 5
        Gsm = 6
        Infiniband = 7
        OLPCMesh = 8
        Pppoe = 9
        Vlan = 10
        Vpn = 11
        Wimax = 12
        Wired = 13
        Wireless = 14

    @QEnum
    class SecurityType(IntEnum):
        UnknownSecurity = -1
        NoneSecurity = 0
        StaticWep = 1
        DynamicWep = 2
        Leap = 3
        WpaPsk = 4
        WpaEap = 5
        Wpa2Psk = 6
        Wpa2Eap = 7
        SAE = 8
        Wpa3SuiteB192 = 9
        OWE = 10


NM_ROLES = ["ItemUniqueName", "Name", "Ssid", "ConnectionIcon", "ConnectionPath", "ConnectionState", "DevicePath",
            "DeviceState", "SpecificPath", "SecurityType", "SecurityTypeString", "Signal", "Type", "Uuid",
            "LastUsed", "Section", "Duplicate", "Uni"]
NETWORKS = []   # shared rows (the real NetworkModel is one D-Bus backed list)


def wifi(name, signal, security, uuid="", state=4, path=None):
    level = min(100, (signal // 20) * 20 + (20 if signal % 20 >= 10 else 0))
    locked = "-locked" if security > 0 else ""
    return {"ItemUniqueName": name, "Name": name, "Ssid": name, "Signal": signal,
            "ConnectionIcon": f"network-wireless-{level}{locked}", "ConnectionPath": path or (f"/conn/{name}" if uuid else ""),
            "ConnectionState": state, "DevicePath": "/dev/wlan0", "DeviceState": "", "SpecificPath": f"/ap/{name}",
            "SecurityType": security, "SecurityTypeString": "WPA2" if security > 0 else "", "Type": 14,
            "Uuid": uuid, "LastUsed": "", "Section": "", "Duplicate": False, "Uni": ""}


class NetworkModel(RoleListModel):
    ROLES = NM_ROLES

    def __init__(self, parent=None):
        super().__init__(parent, [])


class AppletProxyModel(RoleListModel):
    ROLES = NM_ROLES
    sourceModelChanged = Signal()

    def __init__(self, parent=None):
        super().__init__(parent, NETWORKS)
        self._source = None
        INSTANCES["AppletProxyModel"] = self

    def _get_source(self):
        return self._source

    def _set_source(self, model):
        self._source = model
        self.sourceModelChanged.emit()

    sourceModel = Property(QObject, _get_source, _set_source, notify=sourceModelChanged)

    def reset(self):
        self.beginResetModel()
        self.endResetModel()


def nm_refresh():
    """Recompute status/icon from the network rows (what NM would report)."""
    ec = INSTANCES.get("EnabledConnections")
    conf = NM_CONFIGURATION
    active = [n for n in NETWORKS if n["ConnectionState"] == 2]
    icon_obj = INSTANCES.get("ConnectionIcon")
    status = INSTANCES.get("NetworkStatus")
    wireless = ec._wirelessEnabled if ec else True
    if conf._airplaneModeEnabled:
        icon = "network-flightmode-on"
    elif not wireless:
        icon = "network-unavailable"
    elif active:
        icon = active[0]["ConnectionIcon"].replace("-locked", "")
    else:
        icon = "network-wireless-available"
    if icon_obj:
        icon_obj.put("connectionIcon", icon)
    if status:
        status.put("activeConnections", f"Connected to {active[0]['Name']}" if active and wireless else "")
    model = INSTANCES.get("AppletProxyModel")
    if model:
        model.changed_all()


EnabledConnectionsBase = qobject_type("EnabledConnections", {
    "networkingEnabled": (bool, True), "wirelessEnabled": (bool, True), "wirelessHwEnabled": (bool, True),
    "wwanEnabled": (bool, False), "wwanHwEnabled": (bool, False)})
AvailableDevicesBase = qobject_type("AvailableDevices", {
    "wiredDeviceAvailable": (bool, False), "wirelessDeviceAvailable": (bool, True),
    "modemDeviceAvailable": (bool, False), "bluetoothDeviceAvailable": (bool, True)})
NetworkStatusBase = qobject_type("NetworkStatus", {
    "activeConnections": (str, ""), "networkCheckUrl": (QUrl, QUrl()), "connectivity": (int, 4)})
ConnectionIconBase = qobject_type("ConnectionIcon", {
    "connecting": (bool, False), "connectionIcon": (str, "network-wireless-available"),
    "connectionTooltipIcon": (str, ""), "connectivity": (int, 4)})
NMConfigurationBase = qobject_type("Configuration", {
    "airplaneModeEnabled": (bool, False), "manageVirtualConnections": (bool, False),
    "hotspotConnectionPath": (str, "")})
HandlerBase = qobject_type("Handler", {"hotspotSupported": (bool, False), "scanning": (bool, False)})


class EnabledConnections(EnabledConnectionsBase):
    def init(self):
        nm_refresh()


class AvailableDevices(AvailableDevicesBase):
    pass


class NetworkStatus(NetworkStatusBase):
    def init(self):
        nm_refresh()


class ConnectionIcon(ConnectionIconBase):
    def init(self):
        nm_refresh()


class Handler(HandlerBase):
    def _set_state(self, row, state):
        row["ConnectionState"] = state
        nm_refresh()

    @Slot(bool)
    def enableWireless(self, enable):
        log_call("enableWireless", enable)
        INSTANCES["EnabledConnections"].put("wirelessEnabled", enable)
        nm_refresh()

    @Slot(bool)
    def enableAirplaneMode(self, enable):
        log_call("enableAirplaneMode", enable)
        # NM: rfkill wireless + wwan, bluedevil: block bluetooth
        INSTANCES["EnabledConnections"].put("wirelessEnabled", not enable)
        nm_refresh()

    @Slot(bool)
    def enableWwan(self, enable):
        log_call("enableWwan", enable)

    @Slot()
    def requestScan(self):
        log_call("requestScan")

    @Slot(str, str, str)
    def activateConnection(self, connection, device, specific):
        log_call("activateConnection", connection, device, specific)
        for n in NETWORKS:
            if n["ConnectionState"] == 2:
                n["ConnectionState"] = 4
            if n["ConnectionPath"] == connection and n["SpecificPath"] == specific:
                n["ConnectionState"] = 2
        nm_refresh()

    @Slot(str, str)
    @Slot(str, str, str)
    def addAndActivateConnection(self, device, specific, password=""):
        log_call("addAndActivateConnection", device, specific, password)
        for n in NETWORKS:
            if n["ConnectionState"] == 2:
                n["ConnectionState"] = 4
            if n["SpecificPath"] == specific:
                n["ConnectionState"] = 2
                n["Uuid"] = "new-uuid"
                n["ConnectionPath"] = "/conn/new"
        nm_refresh()

    @Slot(str, str)
    def deactivateConnection(self, connection, device):
        log_call("deactivateConnection", connection, device)
        for n in NETWORKS:
            if n["ConnectionPath"] == connection:
                n["ConnectionState"] = 4
        nm_refresh()


class NMConfiguration(NMConfigurationBase):
    def on_set(self, prop, value):
        log_call("Configuration." + prop, value)
        nm_refresh()


NM_CONFIGURATION = None


# --- org.kde.plasma.private.volume -------------------------------------------

NORMAL_VOLUME = 65536


class Sink(qobject_type("Sink", {
        "volume": (int, NORMAL_VOLUME), "muted": (bool, False), "index": (int, 0), "name": (str, ""),
        "description": (str, ""), "default": (bool, False), "virtualDevice": (bool, False)})):
    def on_set(self, prop, value):
        log_call("sink." + prop, self._name, value)
        if prop == "default" and value:
            for s in SINKS:
                if s is not self and s._default:
                    s.put("default", False)
            PREFERRED.put("sink", self)
        for m in (INSTANCES.get("SinkModel"), INSTANCES.get("PulseObjectFilterModel")):
            if m:
                m.changed_all()


SINKS = []
SINK_ROLES = ["Description", "PulseObject", "Name", "Index", "Volume", "Muted", "Default", "VirtualDevice"]


def sink_rows():
    return [{"Description": s._description, "PulseObject": s, "Name": s._name, "Index": s._index,
             "Volume": s._volume, "Muted": s._muted, "Default": s._default, "VirtualDevice": False} for s in SINKS]


class SinkModel(RoleListModel):
    ROLES = SINK_ROLES

    def __init__(self, parent=None):
        super().__init__(parent, sink_rows())
        INSTANCES[type(self).__name__] = self

    def changed_all(self):
        self.rows[:] = sink_rows()
        super().changed_all()


class PulseObjectFilterModel(SinkModel):
    countChanged = Signal()
    dummy = Signal()

    def __init__(self, parent=None):
        super().__init__(parent)
        INSTANCES["PulseObjectFilterModel"] = self
        self._src = None
        self._filters = []
        self._inactive = False
        self._virtual = False

    count = Property(int, lambda self: len(self.rows), notify=countChanged)
    sourceModel = Property(QObject, lambda self: self._src, lambda self, v: setattr(self, "_src", v), notify=dummy)
    filters = Property("QVariantList", lambda self: self._filters, lambda self, v: setattr(self, "_filters", v),
                       notify=dummy)
    filterOutInactiveDevices = Property(bool, lambda self: self._inactive,
                                        lambda self, v: setattr(self, "_inactive", v), notify=dummy)
    filterVirtualDevices = Property(bool, lambda self: self._virtual,
                                    lambda self, v: setattr(self, "_virtual", v), notify=dummy)


class PreferredDevice(qobject_type("PreferredDevice", {"sink": (QObject, None), "source": (QObject, None)})):
    pass


class PulseAudioSingleton(QObject):
    NormalVolume = Property(int, lambda self: NORMAL_VOLUME, constant=True)
    MinimalVolume = Property(int, lambda self: 0, constant=True)
    MaximalVolume = Property(int, lambda self: int(NORMAL_VOLUME * 1.5), constant=True)


class AudioIcon(QObject):
    @Slot(int, bool, str, result=str)
    def forVolume(self, percent, muted, prefix):
        # plasma-pa src/audioicon.cpp
        prefix = prefix or "audio-volume"
        if percent <= 0 or muted:
            return prefix + "-muted-symbolic"
        if percent <= 25:
            return prefix + "-low-symbolic"
        if percent <= 75:
            return prefix + "-medium-symbolic"
        return prefix + "-high-symbolic"


class GlobalConfig(qobject_type("GlobalConfig", {
        "audioFeedback": (bool, True), "volumeStep": (int, 5), "globalMute": (bool, False)})):
    pass


class VolumeFeedback(QObject):
    @Slot(int)
    def play(self, index):
        log_call("VolumeFeedback.play", index)


PREFERRED = None


# --- org.kde.plasma.private.battery / batterymonitor --------------------------

BatteryControlBase = qobject_type("BatteryControlModel", {
    "hasCumulative": (bool, True), "hasBatteries": (bool, True), "pluggedIn": (bool, True),
    "hasInternalBatteries": (bool, True), "state": (int, 1), "chargeStopThreshold": (int, 100),
    "remainingMsec": (float, 0.0), "smoothedRemainingMsec": (float, 3600000.0), "percent": (int, 82)},
    base=QAbstractListModel)


class BatteryControlModelMock(BatteryControlBase):
    def rowCount(self, parent=QModelIndex()):
        return 0

    def data(self, index, role=Qt.DisplayRole):
        return None


class PowerProfilesControl(qobject_type("PowerProfilesControl", {
        "isPowerProfileDaemonInstalled": (bool, True), "profiles": ("QStringList", ["power-saver", "balanced", "performance"]),
        "configuredProfile": (str, "balanced"), "activeProfile": (str, "balanced"), "profileError": (str, ""),
        "inhibitionReason": (str, ""), "degradationReason": (str, ""), "profileHolds": ("QVariantList", []),
        "isSilent": (bool, False), "isTlpInstalled": (bool, False)})):
    @Slot(str)
    def setProfile(self, profile):
        log_call("setProfile", profile)
        self.put("activeProfile", profile)


# --- org.kde.plasma.private.brightnesscontrolplugin ---------------------------

class DisplayModel(RoleListModel):
    ROLES = ["displayName", "label", "isInternal", "brightness", "maxBrightness"]


class ScreenBrightnessControl(qobject_type("ScreenBrightnessControl", {
        "isBrightnessAvailable": (bool, True), "isSilent": (bool, False)})):
    def init(self):
        self._displays = DisplayModel(self, [{"displayName": "eDP-1", "label": "Built-in Screen", "isInternal": True,
                                              "brightness": 12000, "maxBrightness": 24000}])

    displays = Property(QObject, lambda self: self._displays, constant=True)

    @Slot(str, int)
    def setBrightness(self, display_name, value):
        log_call("setBrightness", display_name, value)
        for r in self._displays.rows:
            if r["displayName"] == display_name:
                r["brightness"] = value
        self._displays.changed_all()


class NightLightControl(qobject_type("NightLightControl", {
        "available": (bool, True), "enabled": (bool, True), "running": (bool, False), "inhibited": (bool, True),
        "inhibitedFromApplet": (bool, True), "mode": (int, 0), "daylight": (bool, False),
        "currentTemperature": (int, 6500), "targetTemperature": (int, 4500),
        "currentTransitionEndTime": (float, 0.0), "scheduledTransitionStartTime": (float, 0.0)})):
    @Slot()
    def toggleInhibition(self):
        log_call("toggleInhibition")
        running = not self._running
        self.put("running", running)
        self.put("inhibited", not running)
        self.put("inhibitedFromApplet", not running)
        self.put("currentTemperature", 4500 if running else 6500)


# --- org.kde.bluezqt -------------------------------------------------------------

class BtAdapter(qobject_type("Adapter", {"powered": (bool, True), "name": (str, "hci0")})):
    def on_set(self, prop, value):
        log_call("adapter." + prop, value)
        BT_MANAGER.update()


class BtDevice(qobject_type("Device", {"name": (str, ""), "connected": (bool, True)})):
    pass


class BtManager(qobject_type("Manager", {
        "bluetoothBlocked": (bool, False), "bluetoothOperational": (bool, True), "operational": (bool, True),
        "adapters": ("QVariantList", []), "connectedDevices": ("QVariantList", [])})):
    def on_set(self, prop, value):
        if prop == "bluetoothBlocked":
            log_call("Manager.bluetoothBlocked", value)
            self.update()

    def update(self):
        on = not self._bluetoothBlocked and any(a._powered for a in self._adapters)
        type(self).bluetoothOperational.fset(self, on)
        type(self).connectedDevices.fset(self, list(self.devices) if on else [])


BT_MANAGER = None


# --- org.kde.notificationmanager ---------------------------------------------

class NotificationServer(qobject_type("Server", {"valid": (bool, True), "inhibited": (bool, False)})):
    pass


class NMSettingsStore(QObject):
    """Shared settings (all Settings instances read the same notificationmanagerrc)."""
    settingsChanged = Signal()

    def __init__(self):
        super().__init__()
        self.until = QDateTime()
        self.by_app = False
        self.mirrored = False
        self.saves = 0


SETTINGS_STORE = None


class NotificationSettings(QObject):
    settingsChanged = Signal()
    notificationsInhibitedByApplicationChanged = Signal()
    notificationInhibitionApplicationsChanged = Signal()
    screensMirroredChanged = Signal()
    liveChanged = Signal()
    dirtyChanged = Signal()

    def __init__(self, parent=None):
        super().__init__(parent)
        SETTINGS_STORE.settingsChanged.connect(self.settingsChanged)
        SETTINGS_STORE.settingsChanged.connect(self.screensMirroredChanged)
        SETTINGS_STORE.settingsChanged.connect(self.notificationsInhibitedByApplicationChanged)
        INSTANCES["Settings"] = self

    def _get_until(self):
        return SETTINGS_STORE.until

    def _set_until(self, value):
        value = value if isinstance(value, QDateTime) else QDateTime()
        log_call("Settings.notificationsInhibitedUntil", value.toString(Qt.ISODate) if value.isValid() else "invalid")
        SETTINGS_STORE.until = value
        SETTINGS_STORE.settingsChanged.emit()

    def _reset_until(self):
        log_call("Settings.notificationsInhibitedUntil", "reset")
        SETTINGS_STORE.until = QDateTime()
        SETTINGS_STORE.settingsChanged.emit()

    notificationsInhibitedUntil = Property(QDateTime, _get_until, _set_until, freset=_reset_until,
                                           notify=settingsChanged)
    notificationsInhibitedByApplication = Property(bool, lambda self: SETTINGS_STORE.by_app,
                                                   notify=notificationsInhibitedByApplicationChanged)
    notificationInhibitionApplications = Property("QStringList", lambda self: [],
                                                  notify=notificationInhibitionApplicationsChanged)
    notificationInhibitionReasons = Property("QStringList", lambda self: [],
                                             notify=notificationInhibitionApplicationsChanged)
    inhibitNotificationsWhenScreensMirrored = Property(bool, lambda self: True, notify=settingsChanged)

    def _set_mirrored(self, value):
        SETTINGS_STORE.mirrored = value
        SETTINGS_STORE.settingsChanged.emit()

    screensMirrored = Property(bool, lambda self: SETTINGS_STORE.mirrored, _set_mirrored,
                               notify=screensMirroredChanged)
    historyBlacklistedApplications = Property("QStringList", lambda self: [], notify=settingsChanged)
    historyBlacklistedServices = Property("QStringList", lambda self: [], notify=settingsChanged)
    lowPriorityHistory = Property(bool, lambda self: False, notify=settingsChanged)
    jobsInNotifications = Property(bool, lambda self: True, notify=settingsChanged)
    live = Property(bool, lambda self: True, notify=liveChanged)
    dirty = Property(bool, lambda self: False, notify=dirtyChanged)

    @Slot()
    def save(self):
        SETTINGS_STORE.saves += 1
        log_call("Settings.save")

    @Slot()
    def revokeApplicationInhibitions(self):
        log_call("Settings.revokeApplicationInhibitions")
        SETTINGS_STORE.by_app = False
        SETTINGS_STORE.settingsChanged.emit()


# --- registration ------------------------------------------------------------

def register_mocks():
    global NM_CONFIGURATION, PREFERRED, BT_MANAGER, SETTINGS_STORE
    uri = "org.kde.plasma.networkmanagement"
    qmlRegisterUncreatableType(NMEnums, uri, 0, 2, "Enums", "enums only")
    for cls, name in [(Handler, "Handler"), (EnabledConnections, "EnabledConnections"),
                      (AvailableDevices, "AvailableDevices"), (NetworkStatus, "NetworkStatus"),
                      (ConnectionIcon, "ConnectionIcon"), (NetworkModel, "NetworkModel"),
                      (AppletProxyModel, "AppletProxyModel")]:
        qmlRegisterType(cls, uri, 0, 2, name)
    NM_CONFIGURATION = NMConfiguration()
    qmlRegisterSingletonInstance(NMConfiguration, uri, 0, 2, "Configuration", NM_CONFIGURATION)

    uri = "org.kde.plasma.private.volume"
    SINKS[:] = [Sink(), Sink()]
    for i, (name, desc) in enumerate([("alsa_output.pci-0000_00_1f.3.analog-stereo", "Built-in Audio Analog Stereo"),
                                      ("bluez_output.headphones", "Maple Headphones")]):
        s = SINKS[i]
        s._name, s._description, s._index = name, desc, 40 + i
        s._volume = int(NORMAL_VOLUME * 0.6)
        s._default = i == 0
    PREFERRED = PreferredDevice()
    PREFERRED._sink = SINKS[0]
    for cls, name in [(SinkModel, "SinkModel"), (PulseObjectFilterModel, "PulseObjectFilterModel"),
                      (GlobalConfig, "GlobalConfig"), (VolumeFeedback, "VolumeFeedback")]:
        qmlRegisterType(cls, uri, 0, 1, name)
    qmlRegisterSingletonInstance(PreferredDevice, uri, 0, 1, "PreferredDevice", PREFERRED)
    qmlRegisterSingletonInstance(PulseAudioSingleton, uri, 0, 1, "PulseAudio", PulseAudioSingleton(app_obj))
    qmlRegisterSingletonInstance(AudioIcon, uri, 0, 1, "AudioIcon", AudioIcon(app_obj))

    qmlRegisterType(BatteryControlModelMock, "org.kde.plasma.private.battery", 1, 0, "BatteryControlModel")
    qmlRegisterType(PowerProfilesControl, "org.kde.plasma.private.batterymonitor", 1, 0, "PowerProfilesControl")
    qmlRegisterType(ScreenBrightnessControl, "org.kde.plasma.private.brightnesscontrolplugin", 1, 0,
                    "ScreenBrightnessControl")
    qmlRegisterType(NightLightControl, "org.kde.plasma.private.brightnesscontrolplugin", 1, 0, "NightLightControl")

    BT_MANAGER = BtManager()
    adapter = BtAdapter()
    BT_MANAGER.devices = [BtDevice()]
    BT_MANAGER.devices[0]._name = "Maple Headphones"
    BT_MANAGER._adapters = [adapter]
    BT_MANAGER.update()
    qmlRegisterSingletonInstance(BtManager, "org.kde.bluezqt", 1, 0, "Manager", BT_MANAGER)

    SETTINGS_STORE = NMSettingsStore()
    qmlRegisterType(NotificationSettings, "org.kde.notificationmanager", 1, 0, "Settings")
    qmlRegisterSingletonInstance(NotificationServer, "org.kde.notificationmanager", 1, 0, "Server",
                                 NotificationServer())

    NETWORKS[:] = [
        wifi("Pumpkin Patch", 82, 6, uuid="uuid-pumpkin", state=2),
        {**wifi("Wired connection 1", 0, 0, uuid="uuid-wired"), "Type": 13, "ConnectionIcon": "network-wired"},
        wifi("Maple Street 5G", 64, 6),
        wifi("Cider Café", 45, 0),
        wifi("Harvest Moon", 30, 8, uuid="uuid-harvest", path="/conn/harvest"),
        wifi("Acorn-Guest", 18, 4),
    ]


app_obj = None


# --- helpers -----------------------------------------------------------------

def config_defaults():
    ns = {"k": "http://www.kde.org/standards/kcfg/1.0"}
    tree = ET.parse(os.path.join(PKG, "contents", "config", "main.xml"))
    out = {}
    for e in tree.getroot().iter("{http://www.kde.org/standards/kcfg/1.0}entry"):
        d = e.find("k:default", ns)
        text = d.text if d is not None else None
        if e.get("type") == "Bool":
            text = (text or "").strip().lower() == "true"
        out[e.get("name")] = text
    return out


SYMBOLIC_ALIASES = {
    # Breeze / plasma-nm / plasma-pa / powerdevil names -> Adwaita symbolic stems
    "network-wireless-on": "network-wireless-signal-excellent",
    "network-wireless-off": "network-wireless-disabled",
    "network-wireless-available": "network-wireless-signal-none",
    "network-wireless-100": "network-wireless-signal-excellent",
    "network-wireless-80": "network-wireless-signal-excellent",
    "network-wireless-60": "network-wireless-signal-good",
    "network-wireless-40": "network-wireless-signal-ok",
    "network-wireless-20": "network-wireless-signal-weak",
    "network-wireless-0": "network-wireless-signal-none",
    "network-wired": "network-wired",
    "network-wired-activated": "network-wired",
    "network-unavailable": "network-offline",
    "network-flightmode-on": "airplane-mode",
    "network-flightmode-off": "airplane-mode",
    "network-bluetooth-activated": "bluetooth-active",
    "network-bluetooth-inactive": "bluetooth-disabled",
    "notifications": "preferences-system-notifications",
    "notifications-disabled": "notifications-disabled",
    "redshift-status-on": "night-light",
    "redshift-status-off": "night-light-disabled",
    "video-display-brightness": "display-brightness",
    "battery-profile-powersave": "power-profile-power-saver",
    "speedometer": "power-profile-balanced",
    "battery-profile-performance": "power-profile-performance",
    "battery-missing": "battery-missing",
    "configure": "emblem-system",
    "go-next": "go-next", "go-previous": "go-previous", "go-up": "go-up", "go-down": "go-down",
    "window-close": "window-close",
}
for _lvl in ["0", "10", "20", "30", "40", "50", "60", "70", "80", "90"]:
    SYMBOLIC_ALIASES[f"battery-{int(_lvl):03d}"] = f"battery-level-{_lvl}"
    SYMBOLIC_ALIASES[f"battery-{int(_lvl):03d}-charging"] = f"battery-level-{_lvl}-charging"
SYMBOLIC_ALIASES["battery-100"] = "battery-level-100"
SYMBOLIC_ALIASES["battery-100-charging"] = "battery-level-100-charged"
for _v in ["muted", "low", "medium", "high"]:
    SYMBOLIC_ALIASES[f"audio-volume-{_v}"] = f"audio-volume-{_v}"
for _lvl in ["100", "80", "60", "40", "20", "0"]:
    SYMBOLIC_ALIASES[f"network-wireless-{_lvl}-locked"] = SYMBOLIC_ALIASES[f"network-wireless-{_lvl}"]


def icon_index(tmpdir, color="#F3E6D6"):
    """Map icon names -> file. Full-colour icons from local themes; Breeze
    symbolic names -> Adwaita symbolic SVGs recoloured for the dark theme."""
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
                if stem not in found or score > found[stem][0]:
                    found[stem] = (score, os.path.join(dirpath, f))
        for stem, (_, path) in found.items():
            idx.setdefault(stem, path)
    symbolic = {}
    for dirpath, _, files in os.walk("/usr/share/icons/Adwaita/symbolic"):
        for f in files:
            if f.endswith("-symbolic.svg"):
                symbolic.setdefault(f[:-len("-symbolic.svg")], os.path.join(dirpath, f))

    def recolor(stem):
        src = symbolic.get(stem)
        if not src:
            return None
        dst = os.path.join(tmpdir, stem + "-symbolic.svg")
        if not os.path.exists(dst):
            svg = open(src, encoding="utf-8").read()
            svg = re.sub(r"#[0-9a-fA-F]{6}\b|#[0-9a-fA-F]{3}\b", color, svg)
            svg = re.sub(r"<svg\b", f'<svg fill="{color}"', svg, count=1)
            open(dst, "w", encoding="utf-8").write(svg)
        return dst

    for name, stem in SYMBOLIC_ALIASES.items():
        path = recolor(stem)
        if path:
            idx[name] = path
            idx[name + "-symbolic"] = path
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
    global app_obj
    os.makedirs(SCREENS, exist_ok=True)
    qInstallMessageHandler(handler)
    app = QGuiApplication(sys.argv)
    app_obj = app
    QIcon.setThemeSearchPaths(["/usr/share/icons"])
    QIcon.setThemeName("Humanity")
    register_mocks()

    tmp = tempfile.TemporaryDirectory(prefix="qs-icons-")
    defaults = config_defaults()
    check(defaults.get("settingsCommand") == "portals settings", f"main.xml default settingsCommand ({defaults})")
    config = QQmlPropertyMap(app)
    for k, v in defaults.items():
        config.insert(k, v)

    view = QQuickView()
    engine = view.engine()
    engine.addImportPath(MOCKS)
    i18n = I18n()
    log = MockLog()
    clock = MockClock()
    ctx = engine.rootContext()
    ctx.setContextObject(i18n)
    ctx.setContextProperty("mockIconPaths", icon_index(tmp.name))
    ctx.setContextProperty("mockConfig", config)
    ctx.setContextProperty("mockLog", log)
    ctx.setContextProperty("mockClock", clock)
    view.setResizeMode(QQuickView.SizeRootObjectToView)
    view.resize(900, 720)
    view.setSource(QUrl.fromLocalFile(os.path.join(HERE, "TestHost.qml")))
    if view.status() != QQuickView.Ready:
        for e in view.errors():
            print("ERROR", e.toString())
        sys.exit(2)
    view.show()
    view.requestActivate()
    process(400)

    host = view.rootObject()
    applet = host.property("applet")
    check(applet is not None, "main.qml loaded as the PlasmoidItem")
    if applet is None:
        sys.exit(2)
    backend = host.property("backend")
    button = applet.property("compactRepresentationItem")

    def center(item):
        return item.mapToScene(QPointF(item.width() / 2, item.height() / 2)).toPoint()

    def click_at(pt, btn=Qt.LeftButton):
        QTest.mouseClick(view, btn, Qt.NoModifier, pt)
        process(220)

    def click(item, btn=Qt.LeftButton):
        click_at(center(item), btn)

    def find(name, root=None):
        for i in walk(root or view.contentItem()):
            if i.objectName() == name and i.isVisible():
                return i
        return None

    def find_all(cls_prefix, root=None):
        return [i for i in walk(root or view.contentItem())
                if i.metaObject().className().startswith(cls_prefix) and i.isVisible()]

    def shot(name, rect=None):
        process(400)
        img = view.grabWindow()
        if rect is not None:
            img = img.copy(rect)
        path = os.path.join(SCREENS, name)
        img.save(path)
        print("saved", path, img.width(), "x", img.height())

    def button_rect(margin=6):
        tl = button.mapToScene(QPointF(0, 0)).toPoint()
        return QRect(tl.x() - margin, tl.y() - margin, int(button.width()) + 2 * margin,
                     int(button.height()) + 2 * margin)

    def flyout_rect():
        full = applet.property("fullRepresentationItem")
        tl = full.mapToScene(QPointF(0, 0)).toPoint()
        btl = button.mapToScene(QPointF(0, 0)).toPoint()
        left = tl.x() - 30
        top = tl.y() - 30
        right = max(tl.x() + int(full.width()), btl.x() + int(button.width())) + 20
        bottom = btl.y() + int(button.height()) + 8
        return QRect(left, top, right - left, bottom - top)

    # --- panel button
    icons = {n: find(n, button) for n in ("networkIcon", "volumeIcon", "batteryIcon")}
    check(all(icons.values()), f"panel button shows network, volume and battery icons ({list(icons)})")
    if all(icons.values()):
        srcs = {n: str(i.property("source")) for n, i in icons.items()}
        check(srcs["networkIcon"] == "network-wireless-80-symbolic"
              and srcs["volumeIcon"] == "audio-volume-medium-symbolic"
              and srcs["batteryIcon"] == "battery-080-charging",
              f"panel icons follow the backends ({srcs})")
    # a bigger, nicer crop of the panel corner for the screenshot
    panel_rect = QRect(view.width() - 330, view.height() - 64, 330, 64)
    shot("button.png", panel_rect)

    # --- open the flyout
    click(button)
    check(applet.property("expanded") is True, "clicking the panel button expands the applet")
    flyout = applet.property("fullRepresentationItem")
    check(flyout is not None and flyout.isVisible(), "flyout is shown")
    process(300)

    tiles = {n: find(n) for n in ("wifiTile", "bluetoothTile", "airplaneTile", "dndTile", "nightLightTile")}
    check(all(tiles.values()), f"all five tiles are visible ({[n for n, t in tiles.items() if not t]} missing)")
    check(tiles["wifiTile"] and tiles["wifiTile"].property("text") == "Pumpkin Patch"
          and tiles["wifiTile"].property("checked"), "Wi-Fi tile is on and shows the connected network name")
    check(tiles["bluetoothTile"] and tiles["bluetoothTile"].property("text") == "Maple Headphones",
          "Bluetooth tile shows the connected device")
    check(find("brightnessRow") is not None, "brightness slider shown (a backlight exists)")
    check(find("powerModeRow") is not None, "power mode row shown (power-profiles-daemon present)")
    battery_label = find("batteryLabel")
    check(battery_label is not None and battery_label.property("text") == "82% · Charging",
          f"battery percentage in the footer ({battery_label.property('text') if battery_label else None})")
    shot("flyout.png", flyout_rect())

    def tile_toggle(tile):
        # the toggle area is the left part for split tiles
        w = tile.width() * (0.3 if tile.property("hasDetails") else 0.5)
        click_at(tile.mapToScene(QPointF(w, 20)).toPoint())

    # --- Wi-Fi tile
    CALLS.clear()
    tile_toggle(tiles["wifiTile"])
    check(called("enableWireless") == [("enableWireless", False)], f"Wi-Fi tile -> Handler.enableWireless(false) ({CALLS})")
    check(not tiles["wifiTile"].property("checked"), "Wi-Fi tile now off")
    tile_toggle(tiles["wifiTile"])
    check(called("enableWireless")[-1:] == [("enableWireless", True)] and tiles["wifiTile"].property("checked"),
          "Wi-Fi tile back on")

    # --- Bluetooth tile (bluedevil setBluetoothEnabled)
    CALLS.clear()
    tile_toggle(tiles["bluetoothTile"])
    check(("Manager.bluetoothBlocked", True) in CALLS and ("adapter.powered", False) in CALLS,
          f"Bluetooth tile -> Manager.bluetoothBlocked=true + adapter.powered=false ({CALLS})")
    check(not tiles["bluetoothTile"].property("checked") and tiles["bluetoothTile"].property("text") == "Bluetooth",
          "Bluetooth tile off")
    tile_toggle(tiles["bluetoothTile"])
    check(BT_MANAGER._bluetoothOperational and tiles["bluetoothTile"].property("checked"), "Bluetooth back on")

    # --- Airplane mode
    CALLS.clear()
    tile_toggle(tiles["airplaneTile"])
    check(("enableAirplaneMode", True) in CALLS and ("Configuration.airplaneModeEnabled", True) in CALLS,
          f"Airplane tile -> Handler.enableAirplaneMode(true) + Configuration.airplaneModeEnabled ({CALLS})")
    check(tiles["airplaneTile"].property("checked") and not tiles["wifiTile"].property("enabled"),
          "airplane mode on; Wi-Fi tile disabled")
    tile_toggle(tiles["airplaneTile"])
    check(not NM_CONFIGURATION._airplaneModeEnabled and ("enableAirplaneMode", False) in CALLS, "airplane mode off")
    # NM turned wireless off with airplane mode; switch it back on for the rest
    if not INSTANCES["EnabledConnections"]._wirelessEnabled:
        tile_toggle(tiles["wifiTile"])

    # --- Do not disturb
    CALLS.clear()
    tile_toggle(tiles["dndTile"])
    until = SETTINGS_STORE.until
    days = QDateTime.currentDateTime().daysTo(until) if until.isValid() else 0
    check(days >= 364 and ("Settings.save",) in CALLS, f"DND tile -> notificationsInhibitedUntil ≈ +1 year, saved ({days} days)")
    check(tiles["dndTile"].property("checked"), "DND tile on")
    tile_toggle(tiles["dndTile"])
    check(not SETTINGS_STORE.until.isValid() and ("Settings.revokeApplicationInhibitions",) in CALLS
          and not tiles["dndTile"].property("checked"), f"DND off -> inhibition revoked ({CALLS[-4:]})")

    # --- Night light
    CALLS.clear()
    tile_toggle(tiles["nightLightTile"])
    check(called("toggleInhibition") == [("toggleInhibition",)] and tiles["nightLightTile"].property("checked"),
          "Night light tile -> NightLightControl.toggleInhibition(), now on")

    # --- volume slider + mute
    volume_row = find("volumeRow")
    slider = find("slider", volume_row)
    CALLS.clear()
    pt = slider.mapToScene(QPointF(slider.width() * 0.25, slider.height() / 2)).toPoint()
    click_at(pt)
    vol = SINKS[0]._volume / NORMAL_VOLUME * 100
    check(18 <= vol <= 32 and any(c[0] == "sink.volume" for c in CALLS),
          f"clicking 25% on the volume slider sets the sink volume ({vol:.0f}%)")
    check(("VolumeFeedback.play", 40) in CALLS, "volume feedback sound played on release (audioFeedback on)")
    mute_btn = find("iconButton", volume_row)
    click(mute_btn)
    check(SINKS[0]._muted and ("sink.muted", SINKS[0]._name, True) in CALLS, "mute button mutes the sink")
    check(find("volumeIcon", button).property("source") == "audio-volume-muted-symbolic", "panel shows muted icon")
    click(mute_btn)
    check(not SINKS[0]._muted, "mute button unmutes again")

    # --- brightness slider
    brow = find("brightnessRow")
    bslider = find("slider", brow)
    CALLS.clear()
    click_at(bslider.mapToScene(QPointF(bslider.width() * 0.8, bslider.height() / 2)).toPoint())
    sb = called("setBrightness")
    check(bool(sb) and sb[-1][1] == "eDP-1" and 0.7 * 24000 <= sb[-1][2] <= 0.9 * 24000,
          f"brightness slider -> ScreenBrightnessControl.setBrightness(eDP-1, ~80%) ({sb})")

    # --- power profile
    CALLS.clear()
    click(find("profile-performance"))
    check(called("setProfile") == [("setProfile", "performance")], f"power mode -> setProfile(performance) ({CALLS})")
    check(find("profile-performance").property("active"), "Performance segment highlighted")
    click(find("profile-balanced"))

    # --- settings gear
    CALLS.clear()
    click(find("settingsButton"))
    check(("connectSource", "executable", "portals settings") in CALLS, f"gear runs `portals settings` ({CALLS})")
    # settingsCommand from the config is honoured
    config.insert("settingsCommand", "portals settings --page network")
    CALLS.clear()
    click(find("settingsButton"))
    check(("connectSource", "executable", "portals settings --page network") in CALLS, "gear honours settingsCommand config")
    config.insert("settingsCommand", defaults["settingsCommand"])

    # --- sound output page
    details = find("detailsButton", volume_row)
    check(details is not None, "volume row offers an output chooser (2 output devices)")
    if details:
        click(details)
        sink_item = find("sink-41")
        check(sink_item is not None, "output page lists the headphones")
        if sink_item:
            CALLS.clear()
            click(sink_item)
            check(("sink.default", SINKS[1]._name, True) in CALLS and PREFERRED._sink is SINKS[1],
                  f"choosing an output sets PulseObject.default ({CALLS[:2]})")
            click(find("backButton"))
            SINKS[0].put("default", True)   # back to the speakers

    # --- Wi-Fi page
    wifi_tile = find("wifiTile")
    click_at(wifi_tile.mapToScene(QPointF(wifi_tile.width() * 0.85, 20)).toPoint())
    check(flyout.property("contentItem").property("page") == "wifi", "chevron on the Wi-Fi tile opens the network list")
    process(300)
    check(("requestScan",) in CALLS, "opening the list requests a scan")
    rows = [i for i in walk(view.contentItem()) if i.metaObject().className().startswith("NetworkItem") and i.isVisible()]
    names = [r.property("name") for r in rows]
    check(names == ["Pumpkin Patch", "Maple Street 5G", "Cider Café", "Harvest Moon", "Acorn-Guest"],
          f"only Wi-Fi networks listed, wired row hidden ({names})")

    def row(name):
        for r in walk(view.contentItem()):
            if r.metaObject().className().startswith("NetworkItem") and r.isVisible() and r.property("name") == name:
                return r
        return None

    def row_button(r):
        for i in walk(r):
            if i.metaObject().className().startswith("Button") and i.isVisible():
                return i
        return None

    # new secured network: select -> Connect -> password -> Next
    click_at(row("Maple Street 5G").mapToScene(QPointF(60, 18)).toPoint())
    click(row_button(row("Maple Street 5G")))
    field = None
    for i in walk(row("Maple Street 5G")):
        if i.metaObject().className().startswith("TextField") and i.isVisible():
            field = i
    check(field is not None, "a new WPA2 network asks for the security key")
    if field:
        click(field)
        for ch in "applecider":
            QTest.keyClick(view, ch)
        process(150)
        shot("wifi-list.png", flyout_rect())
        CALLS.clear()
        click(row_button(row("Maple Street 5G")))
        check(called("addAndActivateConnection") == [("addAndActivateConnection", "/dev/wlan0", "/ap/Maple Street 5G", "applecider")],
              f"Next -> Handler.addAndActivateConnection(device, ap, password) ({CALLS})")
        check(row("Maple Street 5G").property("connected"), "Maple Street 5G now connected")

    # known network -> activateConnection
    CALLS.clear()
    click_at(row("Harvest Moon").mapToScene(QPointF(60, 18)).toPoint())
    click(row_button(row("Harvest Moon")))
    check(called("activateConnection") == [("activateConnection", "/conn/harvest", "/dev/wlan0", "/ap/Harvest Moon")],
          f"known network -> Handler.activateConnection ({CALLS})")
    # connected network -> Disconnect
    CALLS.clear()
    btn = row_button(row("Harvest Moon"))
    check(btn is not None and btn.property("text") == "Disconnect", "connected network offers Disconnect")
    if btn:
        click(btn)
        check(called("deactivateConnection") == [("deactivateConnection", "/conn/harvest", "/dev/wlan0")],
              f"Disconnect -> Handler.deactivateConnection ({CALLS})")

    # switch in the header
    CALLS.clear()
    click(find("wifiSwitch"))
    check(called("enableWireless") == [("enableWireless", False)], "Wi-Fi page switch -> enableWireless(false)")
    click(find("wifiSwitch"))
    click(find("backButton"))
    check(flyout.property("contentItem").property("page") == "main", "back button returns to the tiles")

    # --- no backlight -> no brightness slider
    INSTANCES["ScreenBrightnessControl"].put("isBrightnessAvailable", False)
    process(200)
    check(find("brightnessRow") is None, "no brightness slider without a backlight")
    INSTANCES["PowerProfilesControl"].put("isPowerProfileDaemonInstalled", False)
    NightLightControl_obj = INSTANCES["NightLightControl"]
    NightLightControl_obj.put("available", False)
    process(200)
    check(find("powerModeRow") is None and find("nightLightTile") is None,
          "power mode and night light hidden when unavailable")

    # --- close the flyout with another click on the button
    click(button)
    check(applet.property("expanded") is False, "second click on the button closes the flyout")

    env_noise = ("QFont::setPixelSize", "/usr/share/icons/")
    noisy = [m for k, m in messages if k in ("warning", "critical", "fatal")
             and not any(n in m for n in env_noise)]
    print(f"\n{len(noisy)} QML warning(s)/error(s)")
    for m in noisy:
        print("  ", m)
    print(f"{len(failures)} failed check(s)")
    for f in failures:
        print("   FAILED:", f)
    # tear down the scene before Python's GC runs, so no bindings re-run on
    # half-destroyed mock objects
    view.setSource(QUrl())
    del view
    sys.exit(1 if failures or noisy else 0)


if __name__ == "__main__":
    main()
