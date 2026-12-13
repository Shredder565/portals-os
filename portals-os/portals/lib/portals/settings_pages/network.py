"""Network & internet: connection status, Wi-Fi (on/off, networks, connect,
disconnect), Ethernet and Airplane mode, through portals-netd when it runs
(portals.net.frontend), else NetworkManager's nmcli.

Wi-Fi passwords are typed into our own dialog and handed to nmcli in a private
temporary file (passwd-file), never on the command line, never logged."""
import os
import re

from PySide6.QtCore import QSize, Qt
from PySide6.QtWidgets import QFormLayout, QHBoxLayout, QLabel, QPushButton, QVBoxLayout

from .. import ui
from ..net import frontend as netd
from . import backend
from .common import PasswordDialog, Page, ToggleSwitch, clear_layout, icon_label

WIFI_TYPES = ("wifi", "802-11-wireless")
NEEDS_SECRET = re.compile(r"secrets were required|no secrets|psk.*missing|password.*(required|"
                          r"missing)|802-11-wireless-security", re.I)


def parse_devices(text):
    out = []
    for line in text.splitlines():
        f = backend.nm_split(line)
        if len(f) >= 4 and f[0]:
            out.append({"device": f[0], "type": f[1], "state": f[2], "connection": f[3]})
    return out


def parse_wifi(text):
    """nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY dev wifi list -> networks,
    one per SSID (the one in use, else the strongest), best first."""
    nets = {}
    for line in text.splitlines():
        f = backend.nm_split(line)
        if len(f) < 4 or not f[1]:
            continue
        sec = "" if f[3] in ("", "--") else f[3].strip()
        try:
            signal = int(f[2])
        except ValueError:
            signal = 0
        n = {"ssid": f[1], "signal": signal, "security": sec, "in_use": f[0].strip() == "*"}
        old = nets.get(n["ssid"])
        if old is None or (n["in_use"], n["signal"]) > (old["in_use"], old["signal"]):
            nets[n["ssid"]] = n
    return sorted(nets.values(), key=lambda n: (not n["in_use"], -n["signal"],
                                                n["ssid"].casefold()))


def parse_details(text):
    d = {}
    for line in text.splitlines():
        f = backend.nm_split(line)
        if len(f) < 2 or not f[1]:
            continue
        key = f[0].split("[")[0]
        d.setdefault(key, []).append(f[1])
    return d


def signal_icon(signal, secured=False):
    lvl = ("excellent" if signal >= 75 else "good" if signal >= 50 else "ok" if signal >= 25
           else "weak")
    return (f"network-wireless-signal-{lvl}" + ("-secure" if secured else ""),
            f"network-wireless-signal-{lvl}")


def bars(signal):
    n = 4 if signal >= 75 else 3 if signal >= 50 else 2 if signal >= 25 else 1
    return "▂▄▆█"[:n]


def read_state(rescan=False):
    if netd.available():
        return netd.read_state(rescan)
    if not backend.which("nmcli"):
        return {"error": "Network settings aren't available: NetworkManager (nmcli) is not "
                         "installed."}
    try:
        devices = parse_devices(backend.out(
            ["nmcli", "-t", "-f", "DEVICE,TYPE,STATE,CONNECTION", "device"], timeout=15))
    except backend.CommandError as e:
        return {"error": f"Couldn't reach NetworkManager: {e}"}
    radio = backend.nm_split(backend.out(["nmcli", "-t", "-f", "WIFI,WWAN", "radio"]).strip())
    wifi_on = radio[0] == "enabled"
    wwan_on = len(radio) > 1 and radio[1] == "enabled"
    st = {"devices": devices, "wifi_on": wifi_on, "airplane": not wifi_on and not wwan_on,
          "networks": [], "saved": [], "details": {}}
    st["wifi"] = next((d for d in devices if d["type"] in WIFI_TYPES), None)
    st["ethernet"] = next((d for d in devices if d["type"] == "ethernet"), None)
    if st["wifi"] and wifi_on:
        r = backend.run(["nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY", "device", "wifi",
                         "list", "--rescan", "yes" if rescan else "auto"], timeout=40)
        if r.ok:
            st["networks"] = parse_wifi(r.out)
    r = backend.run(["nmcli", "-t", "-f", "NAME,TYPE", "connection", "show"], timeout=15)
    if r.ok:
        st["saved"] = [f[0] for f in map(backend.nm_split, r.out.splitlines())
                       if len(f) >= 2 and f[1] in WIFI_TYPES]
    for d in devices:
        if d["state"].startswith("connected") and d["type"] in WIFI_TYPES + ("ethernet",):
            r = backend.run(["nmcli", "-t", "-f", "IP4.ADDRESS,IP4.GATEWAY,IP4.DNS,IP6.ADDRESS",
                             "device", "show", d["device"]], timeout=15)
            if r.ok:
                st["details"][d["device"]] = parse_details(r.out)
    return st


def set_wifi(on):
    if netd.available():
        return netd.set_wifi(on)
    backend.out(["nmcli", "radio", "wifi", "on" if on else "off"])


def set_airplane(on):
    if netd.available():
        return netd.set_airplane(on)
    backend.out(["nmcli", "radio", "all", "off" if on else "on"])
    if on and backend.which("bluetoothctl"):
        try:
            backend.run(["bluetoothctl", "power", "off"], timeout=10)
        except backend.CommandError:
            pass


def disconnect(device):
    if netd.available():
        return netd.disconnect(device)
    backend.out(["nmcli", "device", "disconnect", device])


def _nice(msg):
    if NEEDS_SECRET.search(msg or ""):
        return "Couldn't connect. Check the password and try again."
    return f"Couldn't connect: {msg}"


def connect(ssid, password=None, security="", iface=None):
    """Connect to ssid. Without a password nmcli reuses a saved network (or
    joins an open one). With one, a profile is added and brought up with the
    password in a passwd-file; the profile is removed again if that fails."""
    if netd.available():
        return netd.connect(ssid, password, security, iface)
    dev = ["ifname", iface] if iface else []
    if password is None:
        r = backend.run(["nmcli", "--wait", "30", "device", "wifi", "connect", ssid] + dev,
                        timeout=45)
        if not r.ok:
            raise backend.CommandError(r.message())
        return
    if "802.1X" in security:
        raise backend.CommandError("This network needs a user name and certificate "
                                   "(WPA Enterprise), which isn't supported here yet.")
    if "WEP" in security and "WPA" not in security:
        raise backend.CommandError("WEP networks aren't supported.")
    mgmt = "sae" if "WPA3" in security and "WPA2" not in security else "wpa-psk"
    added = backend.out(["nmcli", "connection", "add", "type", "wifi", "con-name", ssid] + dev +
                        ["ssid", ssid, "wifi-sec.key-mgmt", mgmt], timeout=20)
    m = re.search(r"\(([0-9a-fA-F-]{36})\)", added)
    ref = ["uuid", m.group(1)] if m else ["id", ssid]
    path = backend.secret_file(f"802-11-wireless-security.psk:{password}\n")
    try:
        r = backend.run(["nmcli", "--wait", "30", "connection", "up"] + ref +
                        ["passwd-file", path], timeout=45)
    finally:
        try:
            os.unlink(path)
        except OSError:
            pass
    if not r.ok:
        backend.run(["nmcli", "connection", "delete"] + ref, timeout=20)
        raise backend.CommandError(_nice(r.message()))


class NetworkPage(Page):
    def __init__(self):
        super().__init__("Network & internet")
        self.notice_bar()
        self.state = None
        self.ask_password = self._ask_password

        # Status card
        card, v = self.card()
        top = QHBoxLayout()
        top.setSpacing(16)
        self.status_icon = icon_label("network-wired", "network-workgroup", 48, card)
        top.addWidget(self.status_icon, 0, Qt.AlignmentFlag.AlignTop)
        col = QVBoxLayout()
        col.setSpacing(2)
        self.headline = ui.heading("", 1.3, parent=card)
        col.addWidget(self.headline)
        self.status_text = ui.muted_label("", card)
        col.addWidget(self.status_text)
        top.addLayout(col, 1)
        v.addLayout(top)
        self.props = QFormLayout()
        self.props.setHorizontalSpacing(24)
        self.props.setContentsMargins(64, 0, 0, 0)
        v.addLayout(self.props)

        g = self.main_group = self.group()
        self.wifi_toggle = ToggleSwitch(name="Wi-Fi")
        self.wifi_toggle.clicked.connect(lambda on: self.act(set_wifi, on))
        self.rescan_btn = QPushButton("Refresh")
        self.rescan_btn.setIcon(ui.themed_icon("view-refresh", "reload"))
        self.rescan_btn.clicked.connect(lambda: self.refresh(rescan=True))
        self.wifi_row = self.row(g, "Wi-Fi", "", self.rescan_btn, self.wifi_toggle,
                                 icon=("network-wireless", "network-wireless-signal-excellent"))
        self.nets = self.group(g)
        self.ethernet_row = self.row(g, "Ethernet", "", icon=("network-wired",
                                                              "network-workgroup"))
        self.airplane = ToggleSwitch(name="Airplane mode")
        self.airplane.clicked.connect(lambda on: self.act(set_airplane, on))
        self.airplane_row = self.row(g, "Airplane mode", "Stop all wireless communication",
                                     self.airplane, icon=("network-flightmode-on",
                                                          "airplane-mode"))
        self.finish()
        self.net_rows = {}
        self.loaded = False

    def _ask_password(self, ssid):
        vals = PasswordDialog(self, "Connect to Wi-Fi", f"Enter the network security key "
                              f"for “{ssid}”.", [("Network security key", "password")],
                              ok_text="Connect").ask()
        return vals["password"] if vals else None

    # ------------------------------------------------------------ reading ---
    def refresh(self, rescan=False):
        self.rescan_btn.setEnabled(False)

        def done(st):
            self.rescan_btn.setEnabled(True)
            self.fill(st)

        def failed(m):
            self.rescan_btn.setEnabled(True)
            self.say(m, error=True)
        self.background(read_state, rescan, done=done, failed=failed)

    def fill(self, st):
        self.state = st
        self.loaded = True
        if st.get("error"):
            self.status(st["error"], error=True)
            self.headline.setText("Not connected")
            self.status_text.setText("")
            self.main_group.parentWidget().setVisible(False)
            return
        self.main_group.parentWidget().setVisible(True)
        self.status("")
        wifi, eth = st.get("wifi"), st.get("ethernet")
        # Status card: the first connected device (Ethernet before Wi-Fi).
        conn = next((d for d in (eth, wifi) if d and d["state"].startswith("connected")), None)
        clear_layout(self.props)
        if conn:
            is_wifi = conn["type"] in WIFI_TYPES
            name = conn["connection"] or ("Wi-Fi" if is_wifi else "Ethernet")
            net = next((n for n in st["networks"] if n["in_use"]), None) if is_wifi else None
            self.headline.setText(name)
            self.status_text.setText("Connected" + (", secured" if net and net["security"]
                                                    else ""))
            icon = signal_icon(net["signal"], False) if net else (
                ("network-wireless", "network-wireless") if is_wifi else
                ("network-wired-activated", "network-wired"))
            det = st["details"].get(conn["device"], {})
            for label, key in (("IPv4 address", "IP4.ADDRESS"), ("Gateway", "IP4.GATEWAY"),
                               ("DNS servers", "IP4.DNS"), ("IPv6 address", "IP6.ADDRESS")):
                if det.get(key):
                    val = QLabel(", ".join(det[key]))
                    val.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
                    self.props.addRow(ui.muted_label(label), val)
        else:
            self.headline.setText("Not connected")
            self.status_text.setText("You aren't connected to any network.")
            icon = ("network-offline", "network-disconnect")
        qi = ui.themed_icon(*icon)
        if not qi.isNull():
            self.status_icon.setPixmap(qi.pixmap(QSize(48, 48)))

        # Wi-Fi
        self.wifi_row.setVisible(wifi is not None)
        self.wifi_toggle.setChecked(st["wifi_on"])
        self.rescan_btn.setVisible(st["wifi_on"])
        if wifi is None:
            pass
        elif not st["wifi_on"]:
            self.wifi_row.set_desc("Off")
        elif wifi["state"].startswith("connected"):
            self.wifi_row.set_desc(f"Connected to {wifi['connection']}")
        else:
            self.wifi_row.set_desc("Not connected" if st["networks"] else "No networks found")
        clear_layout(self.nets)
        self.net_rows = {}
        if wifi is not None and st["wifi_on"]:
            for n in st["networks"][:30]:
                self._net_row(n, wifi)
        self.nets.parentWidget().setVisible(bool(self.net_rows))

        # Ethernet
        self.ethernet_row.setVisible(eth is not None)
        if eth is not None:
            s = eth["state"]
            self.ethernet_row.set_desc(
                "Connected" if s.startswith("connected") else
                "Network cable unplugged" if s == "unavailable" else
                "Connecting…" if s.startswith("connecting") else "Not connected")
        self.airplane.setChecked(st["airplane"])
        self.airplane_row.set_desc("On — Wi-Fi and Bluetooth are off" if st["airplane"] else
                                   "Stop all wireless communication")

    def _net_row(self, n, wifi):
        sec = n["security"]
        desc = ("Secured" if sec else "Open") + (" · Connected" if n["in_use"] else "")
        if n["ssid"] in self.state["saved"] and not n["in_use"]:
            desc += " · Saved"
        r = self.row(self.nets, n["ssid"], desc, icon=signal_icon(n["signal"], bool(sec)))
        r.setToolTip(f"Signal {n['signal']}%" + (f" · {sec}" if sec else ""))
        if r.icon.pixmap().isNull():
            r.icon.setText(bars(n["signal"]))
            r.icon.show()
        if n["in_use"]:
            b = QPushButton("Disconnect", r)
            b.clicked.connect(lambda: self.act(disconnect, wifi["device"],
                                               busy="Disconnecting…"))
        else:
            b = ui.primary_button("Connect", r)
            b.clicked.connect(lambda _=False, n=n: self.connect(n))
        b.setMinimumWidth(110)
        r.add(b)
        r.button = b
        self.net_rows[n["ssid"]] = r

    # ------------------------------------------------------------ actions ---
    def connect(self, n):
        sec = n["security"]
        if "802.1X" in sec:
            self.say("This network needs a user name and certificate (WPA Enterprise), "
                     "which isn't supported here yet.", error=True)
            return False
        pw = None
        if sec and n["ssid"] not in self.state.get("saved", []):
            pw = self.ask_password(n["ssid"])
            if not pw:
                return False
        self._connect(n, pw)
        return True

    def _connect(self, n, pw):
        ssid, sec = n["ssid"], n["security"]
        iface = (self.state.get("wifi") or {}).get("device")
        self.say(f"Connecting to {ssid}…")

        def done(_v):
            self.say(f"Connected to {ssid}.")
            self.refresh()

        def failed(m):
            if pw is None and sec and NEEDS_SECRET.search(m):
                again = self.ask_password(ssid)
                if again:
                    self._connect(n, again)
                    return
            self.say(m if m.startswith("Couldn't") else _nice(m), error=True)
            self.refresh()
        self.background(connect, ssid, pw, sec, iface, done=done, failed=failed)
