"""Quick Settings backend without Plasma: Wi-Fi, Bluetooth, airplane mode,
volume, brightness, battery, power mode, Do not disturb.

It has the flat API of the org.portals.quicksettings widget's Backend.qml
(same property and function names), so QuickSettingsView.qml and
PanelButton.qml are used as they are. Instead of Plasma's QML models it
reads sysfs and asks the usual command-line tools, asynchronously
(QProcess), only while it matters (flyout open) plus a slow poll for the
taskbar icons:

  Wi-Fi        nmcli (NetworkManager)
  airplane     rfkill state in /sys/class/rfkill, `rfkill block|unblock all`
  volume       wpctl (WirePlumber), or `portals audio` once the Portals sound
               service is on; sound outputs: pactl (either service)
  brightness   /sys/class/backlight + logind Session.SetBrightness (busctl)
  Bluetooth    `portals bt` (portals-bluetooth) when it runs, else bluetoothctl (BlueZ)
  battery      /sys/class/power_supply
  power mode   powerprofilesctl (power-profiles-daemon)

Parsing and command building are plain functions (tested in tests/shell).
"""
import glob
import os
import shutil

from PySide6.QtCore import (QAbstractListModel, QByteArray, QModelIndex, QObject, QProcess, Property,
                            Qt, QTimer, Signal, Slot)

from ..bt.frontend import quick_status as bt_quick_status
from ..bt.api import socket_path as bt_socket

# Connection states (plasma-nm Enums::ConnectionStatus) and our types
STATE_UNKNOWN, STATE_ACTIVATING, STATE_ACTIVATED, STATE_DEACTIVATING, STATE_DEACTIVATED = range(5)
TYPE_WIRED, TYPE_WIRELESS = 13, 14
SEC_NONE, SEC_WEP, SEC_WPA_PSK, SEC_WPA2_PSK, SEC_SAE, SEC_ENTERPRISE = 0, 1, 2, 3, 4, 5


# ----------------------------------------------------------- pure helpers

def split_terse(line):
    """nmcli -t fields: ':' separated, '\\:' and '\\\\' escaped."""
    out, cur, i = [], [], 0
    while i < len(line):
        c = line[i]
        if c == "\\" and i + 1 < len(line):
            cur.append(line[i + 1])
            i += 2
            continue
        if c == ":":
            out.append("".join(cur))
            cur = []
        else:
            cur.append(c)
        i += 1
    out.append("".join(cur))
    return out


def security_type(sec):
    s = sec.upper()
    if not s or s == "--":
        return SEC_NONE
    if "802.1X" in s or "EAP" in s:
        return SEC_ENTERPRISE
    if "SAE" in s or "WPA3" in s:
        return SEC_SAE
    if "WPA2" in s or "RSN" in s:
        return SEC_WPA2_PSK
    if "WPA" in s:
        return SEC_WPA_PSK
    if "WEP" in s:
        return SEC_WEP
    return SEC_WPA2_PSK


def signal_icon(signal):
    for limit, name in ((80, "100"), (55, "75"), (30, "50"), (5, "25")):
        if signal >= limit:
            return f"network-wireless-connected-{name}"
    return "network-wireless-connected-00"


def parse_wifi_list(text, known=None):
    """`nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY device wifi list` -> rows
    (strongest per SSID; hidden networks skipped; the connected one first)."""
    known = known or {}
    best = {}
    for line in text.splitlines():
        if not line.strip():
            continue
        f = split_terse(line)
        if len(f) < 4:
            continue
        in_use, ssid, sig, sec = f[0], f[1], f[2], f[3]
        if not ssid:
            continue
        try:
            signal = int(sig)
        except ValueError:
            signal = 0
        row = {"ItemUniqueName": ssid, "Signal": signal, "SecurityType": security_type(sec),
               "Type": TYPE_WIRELESS, "Uuid": known.get(ssid, ""),
               "ConnectionState": STATE_ACTIVATED if in_use.strip() == "*" else STATE_DEACTIVATED,
               "ConnectionIcon": signal_icon(signal), "ConnectionPath": known.get(ssid, ""),
               "DevicePath": "", "SpecificPath": ssid}
        old = best.get(ssid)
        if old is None or row["ConnectionState"] == STATE_ACTIVATED or \
                (old["ConnectionState"] != STATE_ACTIVATED and signal > old["Signal"]):
            best[ssid] = row
    rows = list(best.values())
    rows.sort(key=lambda r: (r["ConnectionState"] != STATE_ACTIVATED, not r["Uuid"], -r["Signal"],
                             r["ItemUniqueName"].casefold()))
    return rows


def parse_connections(text):
    """`nmcli -t -f NAME,UUID,TYPE connection show` -> {wifi name: uuid}."""
    out = {}
    for line in text.splitlines():
        f = split_terse(line)
        if len(f) >= 3 and f[2] in ("802-11-wireless", "wifi"):
            out[f[0]] = f[1]
    return out


def parse_devices(text):
    """`nmcli -t -f DEVICE,TYPE,STATE,CONNECTION device` -> [dict]."""
    out = []
    for line in text.splitlines():
        f = split_terse(line)
        if len(f) >= 4:
            out.append({"device": f[0], "type": f[1], "state": f[2], "connection": f[3]})
    return out


def parse_radio(text):
    """`nmcli -t -f WIFI-HW,WIFI radio` -> (hw enabled, sw enabled)."""
    f = split_terse(text.strip().splitlines()[0]) if text.strip() else []
    hw = len(f) > 0 and f[0] == "enabled"
    sw = len(f) > 1 and f[1] == "enabled"
    return hw, sw


def network_summary(devices, wifi_signal=None):
    """(icon name, status text) for the taskbar from the device list."""
    for d in devices:
        if d["type"] == "ethernet" and d["state"].startswith("connected"):
            return "network-wired-activated", d["connection"] or "Ethernet"
    for d in devices:
        if d["type"] == "wifi" and d["state"].startswith("connected"):
            icon = signal_icon(wifi_signal) if wifi_signal is not None else "network-wireless-connected-100"
            return icon, d["connection"]
    for d in devices:
        if d["state"].startswith("connecting"):
            return "network-wireless-acquiring" if d["type"] == "wifi" else "network-wired-activated", "Connecting…"
    if any(d["type"] == "wifi" for d in devices):
        return "network-wireless-disconnected", ""
    return "network-disconnect", ""


def parse_wpctl_volume(text):
    """'Volume: 0.60 [MUTED]' -> (60, True); None if no sink."""
    t = text.strip()
    if not t.startswith("Volume:"):
        return None
    parts = t.split()
    try:
        vol = round(float(parts[1]) * 100)
    except (IndexError, ValueError):
        return None
    return vol, "[MUTED]" in t


def volume_icon(percent, muted):
    # plasma-pa AudioIcon.forVolume
    if muted or percent <= 0:
        return "audio-volume-muted"
    if percent <= 25:
        return "audio-volume-low"
    if percent <= 75:
        return "audio-volume-medium"
    return "audio-volume-high"


def portals_sound():
    """The Portals sound service is on (`sudo portals audio use portals`)."""
    from ..audio import portals_sound as on
    return on()


def audio_command(what):
    """get-volume (wpctl's output format either way), unmute, toggle-mute."""
    if portals_sound():
        return {"get-volume": ["portals", "audio", "get-volume"],
                "unmute": ["portals", "audio", "mute", "off"],
                "toggle-mute": ["portals", "audio", "mute", "toggle"]}[what]
    return {"get-volume": ["wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"],
            "unmute": ["wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "0"],
            "toggle-mute": ["wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "toggle"]}[what]


def volume_command(percent):
    p = max(0, min(100, int(round(percent))))
    if portals_sound():
        return ["portals", "audio", "volume", str(p)]
    return ["wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", f"{p / 100:.2f}"]


def parse_pactl_sinks(json_text, default_name=""):
    import json
    try:
        data = json.loads(json_text)
    except ValueError:
        return []
    rows = []
    for s in data if isinstance(data, list) else []:
        name = s.get("name", "")
        if name == "auto_null" or s.get("state") == "UNAVAILABLE":
            continue
        rows.append({"Index": s.get("index", 0), "Name": name, "Description": s.get("description", name),
                     "PulseObject": {"default": name == default_name, "name": name}})
    return rows


def parse_bluetooth_show(text):
    """`bluetoothctl show` -> (controller present, powered)."""
    present = "Controller " in text
    powered = any(line.strip() == "Powered: yes" for line in text.splitlines())
    return present, powered


def parse_bluetooth_devices(text):
    """`bluetoothctl devices Connected` -> names."""
    names = []
    for line in text.splitlines():
        p = line.strip().split(" ", 2)
        if len(p) == 3 and p[0] == "Device":
            names.append(p[2])
    return names


def parse_power_profiles(text):
    """`powerprofilesctl list` -> (profiles, active)."""
    profiles, active = [], ""
    for line in text.splitlines():
        s = line.rstrip()
        if s.endswith(":") and not s.startswith("    "):
            star = s.lstrip().startswith("*")
            name = s.lstrip("* ").rstrip(":").strip()
            if name and " " not in name:
                profiles.append(name)
                if star:
                    active = name
    return profiles, active


def battery_state(power_dir="/sys/class/power_supply"):
    """dict(has, percent, plugged, charging, full) from sysfs."""
    def rd(p):
        try:
            with open(p) as f:
                return f.read().strip()
        except OSError:
            return ""
    caps, statuses, plugged = [], [], False
    for sup in sorted(glob.glob(os.path.join(power_dir, "*"))):
        kind = rd(os.path.join(sup, "type"))
        if kind == "Mains" and rd(os.path.join(sup, "online")) == "1":
            plugged = True
        if kind == "Battery" and rd(os.path.join(sup, "scope")) != "Device":
            c = rd(os.path.join(sup, "capacity"))
            if c.isdigit():
                caps.append(int(c))
                statuses.append(rd(os.path.join(sup, "status")))
    if not caps:
        return {"has": False, "percent": 0, "plugged": plugged, "charging": False, "full": False}
    charging = any(s == "Charging" for s in statuses)
    full = all(s in ("Full", "Not charging") for s in statuses) and plugged
    return {"has": True, "percent": round(sum(caps) / len(caps)), "plugged": plugged or charging,
            "charging": charging, "full": full}


def battery_icon(percent, plugged):
    steps = [(95, "100"), (85, "090"), (75, "080"), (65, "070"), (55, "060"),
             (45, "050"), (35, "040"), (25, "030"), (15, "020"), (6, "010")]
    level = "000"
    for m, name in steps:
        if percent >= m:
            level = name
            break
    return "battery-" + level + ("-charging" if plugged else "")


def backlights(base="/sys/class/backlight"):
    rows = []
    for d in sorted(glob.glob(os.path.join(base, "*"))):
        try:
            with open(os.path.join(d, "brightness")) as f:
                cur = int(f.read().strip())
            with open(os.path.join(d, "max_brightness")) as f:
                mx = int(f.read().strip())
        except (OSError, ValueError):
            continue
        rows.append({"displayName": os.path.basename(d), "label": "Built-in display",
                     "isInternal": True, "brightness": cur, "maxBrightness": mx})
    return rows


def brightness_command(name, value):
    return ["busctl", "call", "--system", "org.freedesktop.login1", "/org/freedesktop/login1/session/auto",
            "org.freedesktop.login1.Session", "SetBrightness", "ssu", "backlight", name, str(int(value))]


def rfkill_state(base="/sys/class/rfkill"):
    """(any rfkill device, all soft-blocked, bluetooth device present)."""
    devs = glob.glob(os.path.join(base, "rfkill*"))
    if not devs:
        return False, False, False
    blocked, bt = [], False
    for d in devs:
        try:
            with open(os.path.join(d, "soft")) as f:
                blocked.append(f.read().strip() == "1")
            with open(os.path.join(d, "type")) as f:
                bt |= f.read().strip() == "bluetooth"
        except OSError:
            continue
    return True, bool(blocked) and all(blocked), bt


# ---------------------------------------------------------------- Qt parts

def plain(v):
    """A JS object from QML (QJSValue) or a QVariantMap -> dict."""
    if hasattr(v, "toVariant"):
        v = v.toVariant()
    return v if isinstance(v, dict) else {}


class RowModel(QAbstractListModel):
    countChanged = Signal()

    def __init__(self, roles, parent=None):
        super().__init__(parent)
        self._roles = {int(Qt.UserRole) + 1 + i: r for i, r in enumerate(roles)}
        self._rows = []

    def roleNames(self):
        return {k: QByteArray(v.encode()) for k, v in self._roles.items()}

    def rowCount(self, parent=QModelIndex()):
        return 0 if parent.isValid() else len(self._rows)

    def data(self, index, role=Qt.DisplayRole):
        if not index.isValid() or index.row() >= len(self._rows):
            return None
        return self._rows[index.row()].get(self._roles.get(int(role), ""))

    def set_rows(self, rows):
        if rows == self._rows:
            return
        if len(rows) == len(self._rows) and rows:
            self._rows = rows
            self.dataChanged.emit(self.index(0, 0), self.index(len(rows) - 1, 0))
            return
        self.beginResetModel()
        self._rows = list(rows)
        self.endResetModel()
        self.countChanged.emit()

    count = Property(int, lambda self: len(self._rows), notify=countChanged)


class VolumeConfig(QObject):
    volumeStep = Property(int, lambda self: 5, constant=True)
    audioFeedback = Property(bool, lambda self: False, constant=True)


class Runner(QObject):
    """Starts commands with QProcess; callback(exit code, stdout)."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self._busy = set()

    def have(self, tool):
        return shutil.which(tool) is not None

    def run(self, argv, callback=None, key=None, stdin=None):
        if key is not None and key in self._busy:
            return
        if not self.have(argv[0]):
            if callback:
                callback(127, "")
            return
        p = QProcess(self)
        p.setProcessChannelMode(QProcess.SeparateChannels)
        if key is not None:
            self._busy.add(key)

        def done(code, _status, p=p):
            out = bytes(p.readAllStandardOutput()).decode("utf-8", "replace")
            if key is not None:
                self._busy.discard(key)
            p.deleteLater()
            if callback:
                callback(code, out)
        p.finished.connect(done)
        p.start(argv[0], argv[1:])
        if stdin is not None:
            p.write(stdin.encode())
            p.closeWriteChannel()


class QuickSettings(QObject):
    changed = Signal()
    expandedChanged = Signal()
    scanningChanged = Signal()

    def __init__(self, notifications=None, runner=None, sysfs=None, parent=None):
        super().__init__(parent)
        self.runner = runner or Runner(self)
        self.sysfs = sysfs or {"power": "/sys/class/power_supply", "backlight": "/sys/class/backlight",
                               "rfkill": "/sys/class/rfkill"}
        self.notifications = notifications
        self._expanded = False
        self._scanning = False
        self.s = {"wifiAvailable": False, "wifiHw": False, "wifiEnabled": False, "networkIcon": "network-disconnect",
                  "networkStatusText": "", "activeWifiName": "", "airplaneAvailable": False, "airplane": False,
                  "hasSink": False, "volume": 0, "muted": True, "btAvailable": False, "btOn": False,
                  "btStatus": "", "battery": battery_state(self.sysfs["power"]), "profiles": [],
                  "profile": "", "brightness": []}
        self._known = {}
        self._wifi_signal = None
        self.networks = RowModel(["ItemUniqueName", "Signal", "SecurityType", "Type", "Uuid", "ConnectionState",
                                  "ConnectionIcon", "ConnectionPath", "DevicePath", "SpecificPath"], self)
        self.sinks = RowModel(["Index", "Name", "Description", "PulseObject"], self)
        self.displays = RowModel(["displayName", "label", "isInternal", "brightness", "maxBrightness"], self)
        self._volume_config = VolumeConfig(self)
        self._pending_brightness = {}
        self._brightness_timer = QTimer(self, singleShot=True, interval=60)
        self._brightness_timer.timeout.connect(self._flush_brightness)
        self._pending_volume = None
        self._volume_timer = QTimer(self, singleShot=True, interval=40)
        self._volume_timer.timeout.connect(self._flush_volume)
        self.poll = QTimer(self, interval=30000)
        self.poll.timeout.connect(self.refresh_panel)
        self.fast = QTimer(self, interval=3000)
        self.fast.timeout.connect(self.refresh_all)
        self.scan_timer = QTimer(self, interval=10200)
        self.scan_timer.timeout.connect(self.requestScan)
        if notifications is not None:
            notifications.dndChanged.connect(self.changed)

    def start(self):
        self.refresh_all()
        self.poll.start()

    # ---- refresh
    def _set(self, **kw):
        dirty = False
        for k, v in kw.items():
            if self.s.get(k) != v:
                self.s[k] = v
                dirty = True
        if dirty:
            self.changed.emit()

    @Slot()
    def refresh_panel(self):
        self._refresh_network()
        self._refresh_volume()
        self._set(battery=battery_state(self.sysfs["power"]))

    @Slot()
    def refresh_all(self):
        self.refresh_panel()
        self._refresh_rfkill()
        self._refresh_bluetooth()
        self._refresh_profiles()
        self.displays.set_rows(backlights(self.sysfs["backlight"]))
        self._set(brightness=[r["displayName"] for r in self.displays._rows])
        if self._expanded:
            self._refresh_wifi_list()
            self._refresh_sinks()

    def _refresh_network(self):
        def radio(code, out):
            if code == 0:
                hw, sw = parse_radio(out)
                self._set(wifiHw=hw, wifiEnabled=sw and hw)

        def devices(code, out):
            if code != 0:
                self._set(wifiAvailable=False, networkIcon="network-disconnect", networkStatusText="")
                return
            devs = parse_devices(out)
            icon, text = network_summary(devs, self._wifi_signal)
            wifi = [d for d in devs if d["type"] == "wifi"]
            active = next((d["connection"] for d in wifi if d["state"].startswith("connected")), "")
            self._set(wifiAvailable=bool(wifi), networkIcon=icon, networkStatusText=text, activeWifiName=active)
        self.runner.run(["nmcli", "-t", "-f", "WIFI-HW,WIFI", "radio"], radio, key="radio")
        self.runner.run(["nmcli", "-t", "-f", "DEVICE,TYPE,STATE,CONNECTION", "device"], devices, key="devices")

    def _refresh_wifi_list(self):
        def conns(code, out):
            if code == 0:
                self._known = parse_connections(out)
            self.runner.run(["nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY", "device", "wifi", "list",
                             "--rescan", "no"], wifi, key="wifilist")

        def wifi(code, out):
            if code != 0:
                return
            rows = parse_wifi_list(out, self._known)
            self.networks.set_rows(rows)
            act = next((r for r in rows if r["ConnectionState"] == STATE_ACTIVATED), None)
            self._wifi_signal = act["Signal"] if act else None
        self.runner.run(["nmcli", "-t", "-f", "NAME,UUID,TYPE", "connection", "show"], conns, key="conns")

    def _refresh_volume(self):
        def got(code, out):
            v = parse_wpctl_volume(out) if code == 0 else None
            if v is None:
                self._set(hasSink=False)
            else:
                self._set(hasSink=True, volume=v[0], muted=v[1])
        self.runner.run(audio_command("get-volume"), got, key="volume")

    def _refresh_sinks(self):
        def default(code, out):
            name = out.strip() if code == 0 else ""
            self.runner.run(["pactl", "-f", "json", "list", "sinks"],
                            lambda c, o: self.sinks.set_rows(parse_pactl_sinks(o, name) if c == 0 else []),
                            key="sinks")
        self.runner.run(["pactl", "get-default-sink"], default, key="defsink")

    def _refresh_rfkill(self):
        present, blocked, bt = rfkill_state(self.sysfs["rfkill"])
        self._set(airplaneAvailable=present, airplane=blocked, btAvailable=bt or self.s["btAvailable"])

    def _refresh_bluetooth(self):
        if os.path.exists(bt_socket()):
            def portals_bt(code, out):
                st = bt_quick_status(out) if code == 0 else None
                if st is None:
                    self._set(btAvailable=rfkill_state(self.sysfs["rfkill"])[2], btOn=False,
                              btStatus="")
                    return
                present, powered, names = st
                self._set(btAvailable=present or rfkill_state(self.sysfs["rfkill"])[2],
                          btOn=powered, btStatus=self._bt_text(names) if powered else "")
            self.runner.run(["portals", "bt", "status", "--json"], portals_bt, key="btshow")
            return

        def show(code, out):
            present, powered = parse_bluetooth_show(out) if code == 0 else (False, False)
            self._set(btAvailable=present or rfkill_state(self.sysfs["rfkill"])[2], btOn=powered)
            if powered:
                self.runner.run(["bluetoothctl", "devices", "Connected"],
                                lambda c, o: self._set(btStatus=self._bt_text(parse_bluetooth_devices(o)
                                                                              if c == 0 else [])),
                                key="btdev")
            else:
                self._set(btStatus="")
        self.runner.run(["bluetoothctl", "show"], show, key="btshow")

    @staticmethod
    def _bt_text(names):
        if not names:
            return ""
        return names[0] if len(names) == 1 else f"{len(names)} devices"

    def _refresh_profiles(self):
        def got(code, out):
            profiles, active = parse_power_profiles(out) if code == 0 else ([], "")
            self._set(profiles=profiles, profile=active)
        self.runner.run(["powerprofilesctl", "list"], got, key="profiles")

    # ---- properties (names of Backend.qml)
    def _get_expanded(self):
        return self._expanded

    def _set_expanded(self, v):
        if v != self._expanded:
            self._expanded = v
            self.expandedChanged.emit()
            if v:
                self.refresh_all()
                self.fast.start()
            else:
                self.fast.stop()
                self._set_scanning(False)

    def _get_scanning(self):
        return self._scanning

    def _set_scanning(self, v):
        if v != self._scanning:
            self._scanning = v
            self.scanningChanged.emit()
            if v and self.s["wifiEnabled"]:
                self.requestScan()
                self.scan_timer.start()
            else:
                self.scan_timer.stop()

    expanded = Property(bool, _get_expanded, _set_expanded, notify=expandedChanged)
    scanning = Property(bool, _get_scanning, _set_scanning, notify=scanningChanged)

    networkModel = Property(QObject, lambda self: self.networks, constant=True)
    sinkFilterModel = Property(QObject, lambda self: self.sinks, constant=True)
    volumeConfig = Property(QObject, lambda self: self._volume_config, constant=True)
    brightnessDisplays = Property(QObject, lambda self: self.displays, constant=True)

    airplaneModeAvailable = Property(bool, lambda self: self.s["airplaneAvailable"], notify=changed)
    airplaneMode = Property(bool, lambda self: self.s["airplane"], notify=changed)
    wifiAvailable = Property(bool, lambda self: self.s["wifiAvailable"], notify=changed)
    wifiSwitchable = Property(bool, lambda self: self.s["wifiHw"] and not self.s["airplane"], notify=changed)
    wifiEnabled = Property(bool, lambda self: self.s["wifiEnabled"], notify=changed)
    networkIcon = Property(str, lambda self: self.s["networkIcon"] + "-symbolic", notify=changed)
    networkStatusText = Property(str, lambda self: self.s["networkStatusText"], notify=changed)
    activeWifiName = Property(str, lambda self: self.s["activeWifiName"], notify=changed)

    hasSink = Property(bool, lambda self: self.s["hasSink"], notify=changed)
    volumePercent = Property(int, lambda self: self.s["volume"] if self.s["hasSink"] else 0, notify=changed)
    muted = Property(bool, lambda self: self.s["muted"] if self.s["hasSink"] else True, notify=changed)
    volumeIcon = Property(str, lambda self: volume_icon(self.s["volume"], self.s["muted"] or not self.s["hasSink"]),
                          notify=changed)
    sinkName = Property(str, lambda self: "", notify=changed)

    hasBattery = Property(bool, lambda self: self.s["battery"]["has"], notify=changed)
    batteryPercent = Property(int, lambda self: self.s["battery"]["percent"], notify=changed)
    pluggedIn = Property(bool, lambda self: self.s["battery"]["plugged"], notify=changed)
    charging = Property(bool, lambda self: self.s["battery"]["charging"], notify=changed)
    fullyCharged = Property(bool, lambda self: self.s["battery"]["full"], notify=changed)
    remainingMsec = Property(float, lambda self: 0.0, notify=changed)
    batteryIcon = Property(str, lambda self: battery_icon(self.s["battery"]["percent"], self.s["battery"]["plugged"]),
                           notify=changed)

    powerProfilesAvailable = Property(bool, lambda self: len(self.s["profiles"]) > 0, notify=changed)
    powerProfiles = Property("QVariantList", lambda self: self.s["profiles"], notify=changed)
    activePowerProfile = Property(str, lambda self: self.s["profile"], notify=changed)

    brightnessAvailable = Property(bool, lambda self: len(self.s["brightness"]) > 0, notify=changed)
    nightLightAvailable = Property(bool, lambda self: False, constant=True)
    nightLightConfigured = Property(bool, lambda self: False, constant=True)
    nightLightOn = Property(bool, lambda self: False, constant=True)

    bluetoothAvailable = Property(bool, lambda self: self.s["btAvailable"], notify=changed)
    bluetoothOn = Property(bool, lambda self: self.s["btOn"], notify=changed)
    bluetoothStatusText = Property(str, lambda self: self.s["btStatus"], notify=changed)

    dndAvailable = Property(bool, lambda self: bool(self.notifications and self.notifications.serverValid),
                            notify=changed)
    dndOn = Property(bool, lambda self: bool(self.notifications and self.notifications.dndOn), notify=changed)
    dndClock = Property(float, lambda self: 0.0, notify=changed)

    # ---- actions
    @Slot(bool)
    def setWifiEnabled(self, enable):
        self._set(wifiEnabled=bool(enable))
        self.runner.run(["nmcli", "radio", "wifi", "on" if enable else "off"], lambda c, o: self.refresh_all())

    @Slot(bool)
    def setAirplaneMode(self, enable):
        self._set(airplane=bool(enable))
        self.runner.run(["rfkill", "block" if enable else "unblock", "all"], lambda c, o: self.refresh_all())

    @Slot()
    def requestScan(self):
        self.runner.run(["nmcli", "device", "wifi", "rescan"], lambda c, o: self._refresh_wifi_list(), key="scan")

    @Slot("QVariant", result=bool)
    def needsPassword(self, item):
        item = plain(item)
        sec = item.get("SecurityType", 0)
        return not item.get("Uuid") and item.get("Type") == TYPE_WIRELESS and \
            sec in (SEC_WEP, SEC_WPA_PSK, SEC_WPA2_PSK, SEC_SAE)

    @Slot(int, result=bool)
    def isWireless(self, t):
        return t == TYPE_WIRELESS

    @Slot("QVariant", result=bool)
    def isConnected(self, item):
        return plain(item).get("ConnectionState") in (STATE_ACTIVATED, STATE_ACTIVATING)

    @staticmethod
    def connect_command(item, password=""):
        """(argv, stdin) for joining a network; the password goes through
        stdin (nmcli --ask), never on the command line."""
        if item.get("Uuid"):
            return ["nmcli", "connection", "up", "uuid", item["Uuid"]], None
        ssid = item.get("SpecificPath") or item.get("ItemUniqueName", "")
        if password:
            return ["nmcli", "--ask", "device", "wifi", "connect", ssid], password + "\n"
        return ["nmcli", "device", "wifi", "connect", ssid], None

    @Slot("QVariant", str)
    def connectNetwork(self, item, password=""):
        argv, stdin = self.connect_command(plain(item), password)
        self.runner.run(argv, lambda c, o: self.refresh_all(), stdin=stdin)

    @Slot("QVariant")
    def disconnectNetwork(self, item):
        item = plain(item)
        if item.get("Uuid"):
            argv = ["nmcli", "connection", "down", "uuid", item["Uuid"]]
        else:
            argv = ["nmcli", "connection", "down", "id", item.get("ItemUniqueName", "")]
        self.runner.run(argv, lambda c, o: self.refresh_all())

    @Slot()
    def updateActiveWifi(self):
        pass

    @Slot(float)
    @Slot(int)
    def setVolumePercent(self, percent):
        target = max(0, min(100, int(round(percent))))
        if not self.s["hasSink"]:
            return
        self._set(volume=target, muted=False if target > 0 else self.s["muted"])
        self._pending_volume = target
        self._volume_timer.start()

    def _flush_volume(self):
        if self._pending_volume is None:
            return
        target, self._pending_volume = self._pending_volume, None
        self.runner.run(volume_command(target))
        if target > 0:
            self.runner.run(audio_command("unmute"))

    @Slot()
    def playVolumeFeedback(self):
        pass

    @Slot()
    def toggleMute(self):
        self._set(muted=not self.s["muted"])
        self.runner.run(audio_command("toggle-mute"), lambda c, o: self._refresh_volume())

    @Slot("QVariant")
    def setDefaultSink(self, obj):
        name = plain(obj).get("name")
        if name:
            self.runner.run(["pactl", "set-default-sink", name],
                            lambda c, o: (self._refresh_sinks(), self._refresh_volume()))

    @Slot(str)
    def setPowerProfile(self, profile):
        if profile and profile != self.s["profile"]:
            self._set(profile=profile)
            self.runner.run(["powerprofilesctl", "set", profile], lambda c, o: self._refresh_profiles())

    @Slot(str, int)
    def setBrightness(self, name, value):
        self._pending_brightness[name] = value
        rows = [dict(r, brightness=value) if r["displayName"] == name else r for r in self.displays._rows]
        self.displays._rows = rows
        self._brightness_timer.start()

    def _flush_brightness(self):
        pending, self._pending_brightness = self._pending_brightness, {}
        for name, value in pending.items():
            self.runner.run(brightness_command(name, value))

    @Slot()
    def toggleNightLight(self):
        self.run("portals settings display")

    @Slot(bool)
    def setBluetoothEnabled(self, enable):
        self._set(btOn=bool(enable))
        if os.path.exists(bt_socket()):   # portals-bluetooth unblocks the radio itself
            self.runner.run(["portals", "bt", "on" if enable else "off"], lambda c, o: self._refresh_bluetooth())
            return
        if enable and rfkill_state(self.sysfs["rfkill"])[1]:
            self.runner.run(["rfkill", "unblock", "bluetooth"])
        self.runner.run(["bluetoothctl", "power", "on" if enable else "off"], lambda c, o: self._refresh_bluetooth())

    @Slot(bool)
    def setDnd(self, enable):
        if self.notifications is not None:
            self.notifications.setDnd(enable)

    @Slot(str)
    def run(self, command):
        import shlex
        argv = shlex.split(command)
        if argv:
            QProcess.startDetached(argv[0], argv[1:])

    @Slot()
    def openSettings(self):
        self.run("portals settings")
