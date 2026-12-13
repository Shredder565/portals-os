"""Bluetooth & devices: Bluetooth on/off, paired devices (connect, disconnect,
remove), finding and pairing new devices, and a link to Mouse & keyboard.

Through portals-bluetooth (portals.bt.frontend) when it runs Bluetooth,
else BlueZ's bluetoothctl."""
import re

from PySide6.QtWidgets import QPushButton

from .. import ui
from ..bt import frontend as btd
from . import backend
from .common import Page, ToggleSwitch, clear_layout

MAC = re.compile(r"^Device\s+([0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5})\s*(.*)$")
FAILED = re.compile(r"failed|error|not available|not ready|blocked|no default controller",
                    re.I)
ICONS = {"audio-headset": ("audio-headset", "Headset"), "audio-headphones":
         ("audio-headphones", "Headphones"), "audio-card": ("audio-speakers", "Speaker"),
         "input-mouse": ("input-mouse", "Mouse"), "input-keyboard": ("input-keyboard",
                                                                     "Keyboard"),
         "input-gaming": ("input-gaming", "Game controller"), "phone": ("smartphone", "Phone"),
         "computer": ("computer", "Computer"), "input-tablet": ("input-tablet", "Pen")}


def parse_devices(text):
    out = []
    for line in text.splitlines():
        m = MAC.match(line.strip())
        if m:
            mac = m.group(1).upper()
            name = m.group(2).strip()
            out.append({"mac": mac, "name": name or mac})
    return out


def parse_info(text):
    info = {}
    for line in text.splitlines():
        k, sep, v = line.strip().partition(": ")
        if sep and k and k not in info:
            info[k] = v.strip()
    return info


def unnamed(dev):
    return dev["name"].replace("-", ":").upper() == dev["mac"]


def _bt(args, timeout=15):
    r = backend.run(["bluetoothctl"] + args, timeout=timeout)
    text = (r.out + "\n" + r.err).strip()
    return r, text


def _check(args, timeout=15, what="Bluetooth"):
    r, text = _bt(args, timeout)
    if not r.ok or FAILED.search(text):
        lines = [ln for ln in text.splitlines() if FAILED.search(ln)] or [r.message()]
        raise backend.CommandError(f"{what}: {lines[-1].strip()}")
    return text


def read_state():
    if btd.available():
        return btd.read_state()
    if not backend.which("bluetoothctl"):
        return {"error": "Bluetooth isn't available: BlueZ (bluetoothctl) is not installed.",
                "adapter": None}
    try:
        r, text = _bt(["show"], timeout=8)
    except backend.CommandError:
        return {"error": "The Bluetooth service isn't running.", "adapter": None}
    m = re.search(r"Controller\s+([0-9A-Fa-f:]{17})", text)
    if not m or "No default controller" in text:
        return {"adapter": None}
    info = parse_info(text)
    st = {"adapter": {"mac": m.group(1), "name": info.get("Alias") or info.get("Name", "")},
          "powered": info.get("Powered") == "yes", "devices": []}
    _r, text = _bt(["devices", "Paired"])
    for d in parse_devices(text):
        _r, itext = _bt(["info", d["mac"]], timeout=8)
        i = parse_info(itext)
        if i.get("Paired", "yes") != "yes":
            continue
        d.update(connected=i.get("Connected") == "yes", icon=i.get("Icon", ""),
                 name=i.get("Alias") or d["name"])
        st["devices"].append(d)
    return st


def set_power(on):
    if btd.available():
        return btd.set_power(on)
    word = "on" if on else "off"
    r, text = _bt(["power", word])
    if (not r.ok or FAILED.search(text)) and on and "lock" in text.lower() and \
            backend.which("rfkill"):
        backend.run(["rfkill", "unblock", "bluetooth"])
        r, text = _bt(["power", word])
    if not r.ok or FAILED.search(text):
        raise backend.CommandError(f"Couldn't turn Bluetooth {word}.")


def scan(seconds=10):
    """Look for devices; returns the discovered (unpaired, named) ones."""
    if btd.available():
        return btd.scan(seconds)
    _bt(["--timeout", str(seconds), "scan", "on"], timeout=seconds + 10)
    _r, text = _bt(["devices"])
    _r, ptext = _bt(["devices", "Paired"])
    paired = {d["mac"] for d in parse_devices(ptext)}
    return [d for d in parse_devices(text) if d["mac"] not in paired and not unnamed(d)]


def pair(mac, ask=None):
    """ask(question) answers code comparisons and passkeys (portals-bluetooth;
    bt.ask.GuiAsker shows windows)."""
    if btd.available():
        return btd.pair(mac, ask)
    _check(["--timeout", "30", "pair", mac], timeout=45, what="Couldn't pair")
    _bt(["trust", mac])
    try:
        _check(["connect", mac], timeout=30, what="Paired, but couldn't connect")
    except backend.CommandError:
        pass


def connect(mac):
    if btd.available():
        return btd.connect(mac)
    _check(["connect", mac], timeout=30, what="Couldn't connect")


def disconnect(mac):
    if btd.available():
        return btd.disconnect(mac)
    _check(["disconnect", mac], timeout=20, what="Couldn't disconnect")


def remove(mac):
    if btd.available():
        return btd.remove(mac)
    _check(["remove", mac], timeout=20, what="Couldn't remove the device")


class BluetoothPage(Page):
    def __init__(self):
        super().__init__("Bluetooth & devices")
        self.notice_bar()
        self.state = None
        g = self.top = self.group()
        self.toggle = ToggleSwitch(name="Bluetooth")
        self.toggle.clicked.connect(lambda on: self.act(set_power, on))
        self.bt_row = self.row(g, "Bluetooth", "", self.toggle,
                               icon=("preferences-system-bluetooth", "bluetooth"))
        self.add_btn = QPushButton("Add device")
        self.add_btn.setIcon(ui.themed_icon("list-add", "bluetooth"))
        self.add_btn.clicked.connect(self.find_devices)
        self.add_row = self.row(g, "Devices", "Add a mouse, keyboard, headphones or other "
                                "device", self.add_btn, icon=("list-add", "bluetooth"))
        self.mine_title = self.section("Your devices")
        self.mine = self.group()
        self.found_title = self.section("Available devices")
        self.found = self.group()
        self.section("Other devices")
        g = self.group()
        self.link(g, "Mouse & keyboard", "Pointer speed, primary button, scrolling, "
                  "key repeat", lambda: self.navigate("mouse"),
                  icon=("input-mouse", "preferences-desktop-mouse"))
        self.finish()
        self.device_rows = {}
        self.found_rows = {}
        self.found_title.hide()
        self.found.parentWidget().hide()
        self.loaded = False
        self.asker = None

    def refresh(self):
        self.background(read_state, done=self.fill)

    def fill(self, st):
        self.state = st
        self.loaded = True
        ad = st.get("adapter")
        if st.get("error"):
            self.status(st["error"], error=True)
        elif ad is None:
            self.status("No Bluetooth adapter found.")
        else:
            self.status("")
        on = bool(ad) and st.get("powered", False)
        self.toggle.setVisible(ad is not None)
        self.toggle.setChecked(on)
        self.bt_row.set_desc("" if ad is None else
                             f"Discoverable as “{ad['name']}”" if on else "Off")
        self.add_row.setVisible(on)
        clear_layout(self.mine)
        self.device_rows = {}
        for d in st.get("devices") or []:
            self._device_row(d, on)
        has = bool(self.device_rows)
        self.mine_title.setVisible(has)
        self.mine.parentWidget().setVisible(has)
        if not on:
            self.found_title.hide()
            self.found.parentWidget().hide()

    def _device_row(self, d, on):
        icon, kind = ICONS.get(d.get("icon", ""), ("bluetooth", ""))
        status = "Connected" if d["connected"] else "Paired"
        r = self.row(self.mine, d["name"], " · ".join(x for x in (kind, status) if x),
                     icon=(icon, "bluetooth"))
        b = QPushButton("Disconnect" if d["connected"] else "Connect", r)
        b.setEnabled(on)
        mac = d["mac"]
        if d["connected"]:
            b.clicked.connect(lambda: self.act(disconnect, mac, busy="Disconnecting…"))
        else:
            b.clicked.connect(lambda: self.act(connect, mac, busy=f"Connecting to {d['name']}…"))
        rm = QPushButton("Remove device", r)
        rm.clicked.connect(lambda: self.act(remove, mac, ok=f"{d['name']} was removed."))
        r.add(b)
        r.add(rm)
        r.connect_btn, r.remove_btn = b, rm
        self.device_rows[mac] = r

    def find_devices(self):
        self.add_btn.setEnabled(False)
        self.say("Looking for devices… Make sure your device is turned on and discoverable.")

        def done(devs):
            self.add_btn.setEnabled(True)
            self.show_found(devs)

        def failed(m):
            self.add_btn.setEnabled(True)
            self.say(m, error=True)
        self.background(scan, done=done, failed=failed)

    def show_found(self, devs):
        clear_layout(self.found)
        self.found_rows = {}
        self.say("" if devs else "No new devices were found. Make sure your device is turned "
                 "on and discoverable, then try again.")
        for d in devs:
            r = self.row(self.found, d["name"], d["mac"], icon=("bluetooth", "network-bluetooth"))
            b = ui.primary_button("Pair", r)
            b.clicked.connect(lambda _=False, d=d: self.pair(d))
            r.add(b)
            r.pair_btn = b
            self.found_rows[d["mac"]] = r
        self.found_title.setVisible(bool(devs))
        self.found.parentWidget().setVisible(bool(devs))

    def pair(self, d):
        r = self.found_rows.get(d["mac"])
        if r is not None:
            r.pair_btn.setEnabled(False)

        def done(_v):
            self.say(f"{d['name']} is paired.")
            r2 = self.found_rows.pop(d["mac"], None)
            if r2 is not None:
                r2.hide()
                r2.deleteLater()
            if not self.found_rows:
                self.found_title.hide()
                self.found.parentWidget().hide()
            self.refresh()

        def failed(m):
            if r is not None and self.found_rows.get(d["mac"]) is r:
                r.pair_btn.setEnabled(True)
            self.say(m, error=True)
        self.say(f"Pairing with {d['name']}… Follow any instructions on the device.")
        if self.asker is None:
            from ..bt.ask import GuiAsker
            self.asker = GuiAsker(self)
        self.background(pair, d["mac"], self.asker, done=done, failed=failed)
