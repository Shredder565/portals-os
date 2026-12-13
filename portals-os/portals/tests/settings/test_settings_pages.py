"""Offscreen tests for the Settings pages that replace KDE System Settings.

Every backend (kscreen-doctor, wpctl, nmcli, bluetoothctl, powerprofilesctl,
timedatectl, localectl, busctl, kwriteconfig6, passwd, pkexec) is faked with
tests/settings/fakes.FakeRunner; one test runs real fake programs on PATH
through the real runner (including passwd on a pseudo-terminal).

Run:  QT_QPA_PLATFORM=offscreen python3 -m pytest tests/settings
 (or: python3 tests/settings/test_settings_pages.py)
Screenshots are written to tests/settings/screens/.
"""
import json
import os
import stat
import sys
import tempfile
import time
import unittest

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))
SCREENS = os.path.join(HERE, "screens")
os.makedirs(SCREENS, exist_ok=True)

from PySide6.QtCore import QCoreApplication, QSize, QTime  # noqa: E402
from PySide6.QtGui import QColor, QImage  # noqa: E402
from PySide6.QtWidgets import QApplication  # noqa: E402

from fakes import FakeRunner, busctl_json  # noqa: E402
from portals import settings  # noqa: E402
from portals.settings_pages import (accounts, backend, display, mouse, network,  # noqa: E402
                                    power, sound)

app = QApplication.instance() or QApplication(["test"])
SIZE = QSize(1000, 720)
REAL_RUNNER = backend.RUNNER


def wait_until(cond, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        QCoreApplication.processEvents()
        if cond():
            return True
        time.sleep(0.01)
    QCoreApplication.processEvents()
    return cond()


def settle(n=10):
    for _ in range(n):
        QCoreApplication.processEvents()
        time.sleep(0.005)


def shot(widget, name, height=None):
    widget.resize(QSize(SIZE.width(), height or SIZE.height()))
    widget.show()
    settle()
    path = os.path.join(SCREENS, name)
    assert widget.grab().save(path), path
    return path


def open_page(key, runner):
    backend.RUNNER = runner
    w = settings.SettingsWindow(key)
    w.resize(SIZE)
    w.show()
    p = w.pages[settings.page_key(key)]
    assert wait_until(lambda: getattr(p, "loaded", True)), f"{key} did not load"
    settle()
    return w, p


def done(w):
    w.close()
    w.deleteLater()
    settle()
    backend.RUNNER = REAL_RUNNER


# ------------------------------------------------------------------ window ---

def test_navigation_and_command_line_names():
    backend.RUNNER = FakeRunner()
    w = settings.SettingsWindow()
    try:
        assert [w.nav.item(i).text() for i in range(w.nav.count())] == [
            "System", "Bluetooth & devices", "Network & internet", "Personalization", "Apps",
            "Accounts", "Time & language", "Portals Update"]
        assert w.current_key() == "system"
        for word, key in (("display", "display"), ("sound", "sound"), ("network", "network"),
                          ("wifi", "network"), ("bluetooth", "bluetooth"), ("power", "power"),
                          ("accounts", "accounts"), ("time", "time"), ("mouse", "mouse"),
                          ("keyboard", "mouse"), ("updates", "updates"), ("nonsense", None)):
            assert settings.page_key(word) == key, word
        # Sub-pages select their category and show a breadcrumb back to it.
        p = w.show_page("display")
        assert w.nav.currentRow() == 0 and w.current_key() == "display"
        assert "System" in p.title_label.text() and "Display" in p.title_label.text()
        p.title_label.linkActivated.emit("system")
        assert w.current_key() == "system"
        w.pages["system"].links["sound"].clicked.emit()
        assert w.current_key() == "sound"
        w.show_page("mouse")
        assert w.nav.currentRow() == 1
        w.nav.setCurrentRow(2)
        assert w.current_key() == "network"
        w.show_page("system")
        shot(w, "system.png")
    finally:
        done(w)


# ----------------------------------------------------------------- display ---

KSCREEN = {"outputs": [
    {"id": 1, "name": "eDP-1", "connected": True, "enabled": True, "currentModeId": "1",
     "preferredModes": ["1"], "priority": 1, "rotation": 1, "scale": 1.25,
     "modes": [{"id": "1", "name": "1920x1080@60", "refreshRate": 60.0,
                "size": {"width": 1920, "height": 1080}},
               {"id": "2", "name": "1920x1080@48", "refreshRate": 48.0,
                "size": {"width": 1920, "height": 1080}},
               {"id": "3", "name": "1280x720@60", "refreshRate": 59.94,
                "size": {"width": 1280, "height": 720}}]},
    {"id": 2, "name": "HDMI-A-1", "connected": True, "enabled": True, "currentModeId": "11",
     "preferredModes": ["11"], "priority": 2, "rotation": 1, "scale": 1.0,
     "modes": [{"id": "11", "name": "2560x1440@144", "refreshRate": 143.97,
                "size": {"width": 2560, "height": 1440}},
               {"id": "12", "name": "2560x1440@60", "refreshRate": 59.95,
                "size": {"width": 2560, "height": 1440}}]},
    {"id": 3, "name": "DP-2", "connected": False, "enabled": False, "modes": []}]}


def display_runner():
    import json
    return FakeRunner(have={"kscreen-doctor", "kwriteconfig6", "kreadconfig6", "busctl"},
                      answers={"kscreen-doctor -j": json.dumps(KSCREEN),
                               "busctl --user -j get-property org.kde.KWin":
                                   busctl_json("b", True)},
                      kconfig={("kwinrc", ("NightColor",), "Active"): "true",
                               ("kwinrc", ("NightColor",), "NightTemperature"): "4000"})


def test_display_parse():
    import json
    outs = display.parse_outputs(json.dumps(KSCREEN))
    assert [o["name"] for o in outs] == ["eDP-1", "HDMI-A-1"]
    assert display.resolutions(outs[0]) == [(1920, 1080), (1280, 720)]
    assert display.rates(outs[0], 1920, 1080) == [60, 48]
    assert display.rates(outs[1], 2560, 1440) == [144, 60]
    assert display.pick_mode(outs[0], 1280, 720, 60.0) == "3"
    assert display.strength_to_kelvin(0) == 6500 and display.strength_to_kelvin(100) == 2000
    assert display.kelvin_to_strength(display.strength_to_kelvin(44)) == 44


def test_display_page():
    r = display_runner()
    w, p = open_page("display", r)
    try:
        assert p.output_combo.count() == 2 and p.pick_group.parentWidget().isVisibleTo(p)
        assert p.resolution.currentText() == "1920 × 1080 (Recommended)"
        assert [p.rate.itemText(i) for i in range(p.rate.count())] == ["60 Hz", "48 Hz"]
        assert p.scale.currentText() == "125%" and p.rotation.currentText() == "Landscape"
        assert p.night_toggle.isChecked() and p.strength.value() == 56
        assert "on now" in p.night_row.desc.text()
        shot(w, "display.png", 900)

        # Resolution: applied, then reverted when not kept.
        p.confirm_keep = lambda: False
        p.resolution.setCurrentIndex(1)
        p.resolution.activated.emit(1)
        assert wait_until(lambda: r.has("kscreen-doctor", "output.eDP-1.mode.1")
                          and r.has("kscreen-doctor", "output.eDP-1.mode.3"))
        assert r.find("kscreen-doctor", "output.eDP-1.mode.3")
        assert wait_until(lambda: "Reverted" in p.notice.text())
        # Orientation, kept.
        p.confirm_keep = lambda: True
        p.rotation.setCurrentIndex(1)
        p.rotation.activated.emit(1)
        assert wait_until(lambda: r.has("kscreen-doctor", "output.eDP-1.rotation.left"))
        assert not r.has("kscreen-doctor", "output.eDP-1.rotation.normal")
        # Scale and refresh rate
        p.scale.setCurrentIndex(2)
        p.scale.activated.emit(2)
        assert wait_until(lambda: r.has("kscreen-doctor", "output.eDP-1.scale.1.5"))
        assert wait_until(lambda: p.loaded and p.rate.count() == 2)
        p.rate.setCurrentIndex(1)
        p.rate.activated.emit(1)
        assert wait_until(lambda: r.has("kscreen-doctor", "output.eDP-1.mode.2"))
        # The second display
        p.output_combo.setCurrentIndex(1)
        p.output_combo.activated.emit(1)
        assert p.resolution.currentText() == "2560 × 1440 (Recommended)"
        assert p.rate.currentText() == "144 Hz" and p.scale.currentText() == "100%"

        # Night light
        p.night_toggle.click()
        assert wait_until(lambda: r.kconfig.get(("kwinrc", ("NightColor",), "Active")) == "false")
        assert r.find("busctl", "--user", "-j", "call", "--", "org.kde.KWin", "/KWin", "org.kde.KWin",
                      "reconfigure")
        assert wait_until(lambda: not p.night_toggle.isChecked() and not p.strength.isEnabled())
        p.night_toggle.click()
        assert wait_until(lambda: p.strength.isEnabled())
        idx = p.schedule.findData("Timings")
        p.schedule.setCurrentIndex(idx)
        p.turn_on.setTime(QTime(20, 30))
        p.schedule.activated.emit(idx)
        kc = r.kconfig
        assert wait_until(lambda: kc.get(("kwinrc", ("NightColor",), "Mode")) == "Timings")
        assert kc[("kwinrc", ("NightColor",), "EveningBeginFixed")] == "2030"
        assert kc[("kwinrc", ("NightColor",), "MorningBeginFixed")] == "0600"
        assert wait_until(lambda: p.times.isVisibleTo(p))
        p.strength.setValue(100)
        ok = wait_until(lambda: kc.get(("kwinrc", ("NightColor",), "NightTemperature"))
                          == "2000")
        assert ok
        # Reading the settings never writes them back.
        assert len(r.find("kwriteconfig6", "--file", "kwinrc", "--group", "NightColor", "--key",
                          "NightTemperature")) == 1
    finally:
        done(w)


def test_display_without_backends():
    w, p = open_page("display", FakeRunner())
    try:
        assert "kscreen-doctor is not installed" in p.notice.text()
        assert not p.layout_group.parentWidget().isVisibleTo(p)
        assert not p.night_group.parentWidget().isVisibleTo(p)
        shot(w, "display-missing.png")
    finally:
        done(w)


# ------------------------------------------------------------------- sound ---

WPCTL_STATUS = """PipeWire 'pipewire-0' [1.4.2, alex@portals, cookie:123]
 └─ Clients:
        31. WirePlumber                         [1.4.2, alex@portals, pid:1201]

Audio
 ├─ Devices:
 │      45. Built-in Audio                      [alsa]
 │      46. WH-1000XM4                          [bluez5]
 │
 ├─ Sinks:
 │      52. Built-in Audio Analog Stereo        [vol: 1.00]
 │  *   58. WH-1000XM4                          [vol: 0.40]
 │
 ├─ Sources:
 │  *   53. Built-in Audio Analog Stereo        [vol: 0.80 MUTED]
 │
 ├─ Filters:
 │
 └─ Streams:
        70. Firefox
             71. output_FL       > WH-1000XM4:playback_FL	[active]

Video
 ├─ Devices:
 │      40. Integrated Camera                   [v4l2]
 ├─ Sources:
 │  *   60. Integrated Camera (V4L2)
 └─ Streams:

Settings
 └─ Default Configured Devices:
         0. Audio/Sink    bluez_output.38_18_4C_12_34_56.1
"""


def sound_runner():
    return FakeRunner(have={"wpctl"}, answers={
        "wpctl status": WPCTL_STATUS,
        ("wpctl", "get-volume", sound.SINK): "Volume: 0.40\n",
        ("wpctl", "get-volume", sound.SOURCE): "Volume: 0.80 [MUTED]\n"})


def test_sound_parse():
    st = sound.parse_status(WPCTL_STATUS)
    assert [(n["id"], n["name"], n["default"]) for n in st["sinks"]] == [
        ("52", "Built-in Audio Analog Stereo", False), ("58", "WH-1000XM4", True)]
    assert st["sources"] == [{"id": "53", "name": "Built-in Audio Analog Stereo",
                              "default": True, "volume": 0.8, "muted": True}]
    assert sound.parse_volume("Volume: 0.40 [MUTED]") == (0.4, True)


def test_sound_page():
    r = sound_runner()
    w, p = open_page("sound", r)
    try:
        out, inp = p.output, p.input
        assert out.devices.currentText() == "WH-1000XM4" and out.devices.count() == 2
        assert out.slider.value() == 40 and out.value.text() == "40"
        assert not out.mute.isChecked() and inp.mute.isChecked()
        assert inp.devices.currentText() == "Built-in Audio Analog Stereo"
        shot(w, "sound.png")
        out.devices.setCurrentIndex(0)
        out.devices.activated.emit(0)
        assert wait_until(lambda: r.has("wpctl", "set-default", "52"))
        assert not r.find("wpctl", "set-volume")    # refreshing does not send the volume
        out.slider.setValue(70)
        assert wait_until(lambda: r.has("wpctl", "set-volume", sound.SINK, "0.70"))
        out.mute.click()
        assert wait_until(lambda: r.has("wpctl", "set-mute", sound.SINK, "1"))
        inp.mute.click()
        assert wait_until(lambda: r.has("wpctl", "set-mute", sound.SOURCE, "0"))
    finally:
        done(w)


def test_sound_without_pipewire():
    w, p = open_page("sound", FakeRunner())
    try:
        assert "wpctl" in p.notice.text() and p.notice.error
        assert not p.output.group.parentWidget().isVisibleTo(p)
    finally:
        done(w)


# ----------------------------------------------------------------- network ---

class NetState:
    def __init__(self):
        self.wifi = "enabled"
        self.wwan = "enabled"
        self.secrets = []

    def runner(self):
        def radio(argv, _in):
            return f"{self.wifi}:{self.wwan}\n"

        def set_radio(argv, _in):
            which, word = argv[2], argv[3]
            val = "enabled" if word == "on" else "disabled"
            if which in ("wifi", "all"):
                self.wifi = val
            if which == "all":
                self.wwan = val
            return ""

        def up(argv, _in):
            path = argv[argv.index("passwd-file") + 1]
            with open(path) as f:
                self.secrets.append(f.read())
            assert stat.S_IMODE(os.stat(path).st_mode) == 0o600
            if "wrong" in self.secrets[-1]:
                return (4, "", "Error: Connection activation failed: Secrets were required, "
                               "but not provided.\n")
            return "Connection successfully activated\n"

        return FakeRunner(have={"nmcli", "bluetoothctl"}, answers={
            "nmcli -t -f DEVICE,TYPE,STATE,CONNECTION device":
                "wlan0:wifi:connected:Home\nenp3s0:ethernet:unavailable:\n"
                "lo:loopback:connected (externally):lo\n",
            "nmcli -t -f WIFI,WWAN radio": radio,
            "nmcli radio": set_radio,
            "nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY device wifi list":
                "*:Home:82:WPA2\n :Home:40:WPA2\n :Cafe\\:Guest:55:WPA1 WPA2\n"
                " :Library:30:\n ::20:WPA2\n :Office:64:WPA2 802.1X\n",
            "nmcli -t -f NAME,TYPE connection show":
                "Home:802-11-wireless\nWired connection 1:802-3-ethernet\n",
            "nmcli -t -f IP4.ADDRESS,IP4.GATEWAY,IP4.DNS,IP6.ADDRESS device show wlan0":
                "IP4.ADDRESS[1]:192.168.1.23/24\nIP4.GATEWAY:192.168.1.1\n"
                "IP4.DNS[1]:192.168.1.1\nIP6.ADDRESS[1]:fe80\\:\\:1/64\n",
            "nmcli connection add":
                "Connection 'x' (0b9e5a6c-1111-2222-3333-444455556666) successfully added.\n",
            "nmcli --wait 30 connection up": up,
            "bluetoothctl power off": "Changing power off succeeded\n",
        })


def test_network_parse():
    nets = network.parse_wifi(" :A\\:B:50:WPA2\n*:Home:30:\n :A\\:B:70:WPA2\n ::90:WPA2\n")
    assert [(n["ssid"], n["signal"], n["in_use"]) for n in nets] == [
        ("Home", 30, True), ("A:B", 70, False)]
    assert backend.nm_split("a\\:b:c\\\\d:") == ["a:b", "c\\d", ""]


def test_network_page():
    ns = NetState()
    r = ns.runner()
    w, p = open_page("network", r)
    try:
        assert p.headline.text() == "Home" and p.status_text.text() == "Connected, secured"
        props = " ".join(p.props.itemAt(i).widget().text() for i in range(p.props.count()))
        assert "192.168.1.23/24" in props and "fe80::1/64" in props
        assert list(p.net_rows) == ["Home", "Office", "Cafe:Guest", "Library"]
        assert p.net_rows["Home"].button.text() == "Disconnect"
        assert "Secured" in p.net_rows["Cafe:Guest"].desc.text()
        assert p.net_rows["Library"].desc.text() == "Open"
        assert p.ethernet_row.desc.text() == "Network cable unplugged"
        assert p.wifi_toggle.isChecked() and not p.airplane.isChecked()
        shot(w, "network.png", 980)

        # A new secured network: our dialog, then the password via passwd-file only.
        asked = []
        p.ask_password = lambda ssid: asked.append(ssid) or "s3cret pass"
        p.net_rows["Cafe:Guest"].button.click()
        assert wait_until(lambda: "Connected to Cafe:Guest." in p.notice.text())
        assert asked == ["Cafe:Guest"]
        add = r.find("nmcli", "connection", "add")[0]
        assert add == ["nmcli", "connection", "add", "type", "wifi", "con-name", "Cafe:Guest",
                       "ifname", "wlan0", "ssid", "Cafe:Guest", "wifi-sec.key-mgmt", "wpa-psk"]
        up = r.find("nmcli", "--wait", "30", "connection", "up")[0]
        assert up[5:7] == ["uuid", "0b9e5a6c-1111-2222-3333-444455556666"]
        assert ns.secrets == ["802-11-wireless-security.psk:s3cret pass\n"]
        assert not os.path.exists(up[-1])                       # temp file removed
        assert "s3cret" not in r.all_args()                     # never on a command line
        # Wrong password: the new profile is removed again and the user is told.
        p.ask_password = lambda ssid: "wrong-one"
        p.connect({"ssid": "Cafe:Guest", "security": "WPA2", "signal": 50, "in_use": False})
        assert wait_until(lambda: "Check the password" in p.notice.text())
        assert r.find("nmcli", "connection", "delete", "uuid")
        assert p.notice.error
        # Open network: no password asked.
        asked.clear()
        p.ask_password = lambda ssid: asked.append(ssid) or "x"
        p.net_rows["Library"].button.click()
        assert wait_until(lambda: r.find("nmcli", "--wait", "30", "device", "wifi", "connect",
                                         "Library"))
        assert asked == []
        # Saved network: no password either.
        p.connect({"ssid": "Home", "security": "WPA2", "signal": 82, "in_use": False})
        assert wait_until(lambda: r.find("nmcli", "--wait", "30", "device", "wifi", "connect",
                                         "Home"))
        assert asked == []
        # Enterprise networks are refused politely.
        assert not p.connect({"ssid": "Office", "security": "WPA2 802.1X", "signal": 64,
                              "in_use": False})
        assert "Enterprise" in p.notice.text()
        # Disconnect
        p.net_rows["Home"].button.click()
        assert wait_until(lambda: r.has("nmcli", "device", "disconnect", "wlan0"))
        # Wi-Fi off hides the list
        p.wifi_toggle.click()
        assert wait_until(lambda: r.has("nmcli", "radio", "wifi", "off"))
        assert wait_until(lambda: not p.nets.parentWidget().isVisibleTo(p))
        assert p.wifi_row.desc.text() == "Off"
        # Airplane mode turns everything off, Bluetooth too.
        p.airplane.click()
        assert wait_until(lambda: r.has("nmcli", "radio", "all", "off"))
        assert wait_until(lambda: p.airplane.isChecked())
        assert r.has("bluetoothctl", "power", "off")
        shot(w, "network-airplane.png")
        p.airplane.click()
        assert wait_until(lambda: r.has("nmcli", "radio", "all", "on"))
        assert wait_until(lambda: not p.airplane.isChecked() and p.wifi_toggle.isChecked())
    finally:
        done(w)


def test_network_without_nmcli():
    w, p = open_page("network", FakeRunner())
    try:
        assert "nmcli" in p.notice.text() and p.headline.text() == "Not connected"
        assert not p.main_group.parentWidget().isVisibleTo(p)
    finally:
        done(w)


# --------------------------------------------------------------- bluetooth ---

BT_PAIRED = "Device 38:18:4C:12:34:56 WH-1000XM4\nDevice DC:2C:26:AA:BB:CC MX Master 3\n"


def bt_runner(powered=True):
    state = {"powered": powered, "paired": BT_PAIRED}

    def show(_a, _i):
        return ("Controller 00:1A:7D:DA:71:13 (public)\n\tName: portals\n\tAlias: portals-pc\n"
                f"\tPowered: {'yes' if state['powered'] else 'no'}\n\tDiscoverable: no\n")

    def power(argv, _i):
        state["powered"] = argv[2] == "on"
        return f"Changing power {argv[2]} succeeded\n"

    def pair(argv, _i):
        state["paired"] += f"Device {argv[-1]} JBL Flip 5\n"
        return f"Attempting to pair with {argv[-1]}\nPairing successful\n"

    def remove(argv, _i):
        state["paired"] = "".join(ln + "\n" for ln in state["paired"].splitlines()
                                  if argv[-1] not in ln)
        return "Device has been removed\n"

    return FakeRunner(have={"bluetoothctl"}, answers={
        "bluetoothctl show": show,
        "bluetoothctl power": power,
        "bluetoothctl devices Paired": lambda a, i: state["paired"],
        "bluetoothctl devices": lambda a, i: state["paired"] +
            "Device 11:22:33:44:55:66 JBL Flip 5\nDevice 77:88:99:AA:BB:CC 77-88-99-AA-BB-CC\n",
        "bluetoothctl info 38:18:4C:12:34:56":
            "Device 38:18:4C:12:34:56 (public)\n\tName: WH-1000XM4\n\tAlias: WH-1000XM4\n"
            "\tIcon: audio-headset\n\tPaired: yes\n\tConnected: yes\n",
        "bluetoothctl info DC:2C:26:AA:BB:CC":
            "Device DC:2C:26:AA:BB:CC (random)\n\tName: MX Master 3\n\tAlias: MX Master 3\n"
            "\tIcon: input-mouse\n\tPaired: yes\n\tConnected: no\n",
        "bluetoothctl info 11:22:33:44:55:66":
            "Device 11:22:33:44:55:66\n\tIcon: audio-card\n\tPaired: yes\n\tConnected: yes\n",
        "bluetoothctl --timeout 10 scan on": "Discovery started\n",
        "bluetoothctl --timeout 30 pair": pair,
        "bluetoothctl connect DC:2C:26:AA:BB:CC":
            (1, "Attempting to connect to DC:2C:26:AA:BB:CC\n"
                "Failed to connect: org.bluez.Error.Failed br-connection-page-timeout\n"),
        "bluetoothctl connect": "Connection successful\n",
        "bluetoothctl remove": remove,
    }), state


def test_bluetooth_page():
    r, state = bt_runner()
    w, p = open_page("bluetooth", r)
    try:
        assert p.toggle.isChecked() and "portals-pc" in p.bt_row.desc.text()
        assert list(p.device_rows) == ["38:18:4C:12:34:56", "DC:2C:26:AA:BB:CC"]
        head = p.device_rows["38:18:4C:12:34:56"]
        assert head.desc.text() == "Headset · Connected"
        assert head.connect_btn.text() == "Disconnect"
        assert p.device_rows["DC:2C:26:AA:BB:CC"].desc.text() == "Mouse · Paired"
        # Find and pair a new device (unnamed devices are not offered).
        p.add_btn.click()
        assert wait_until(lambda: p.found_rows)
        assert list(p.found_rows) == ["11:22:33:44:55:66"]
        shot(w, "bluetooth.png", 880)
        p.found_rows["11:22:33:44:55:66"].pair_btn.click()
        assert wait_until(lambda: "JBL Flip 5 is paired." in p.notice.text())
        assert r.has("bluetoothctl", "--timeout", "30", "pair", "11:22:33:44:55:66")
        assert r.has("bluetoothctl", "trust", "11:22:33:44:55:66")
        assert wait_until(lambda: "11:22:33:44:55:66" in p.device_rows)
        assert not p.found_rows
        # Connect failure is reported; remove works.
        p.device_rows["DC:2C:26:AA:BB:CC"].connect_btn.click()
        assert wait_until(lambda: "Couldn't connect" in p.notice.text() and p.notice.error)
        p.device_rows["DC:2C:26:AA:BB:CC"].remove_btn.click()
        assert wait_until(lambda: "DC:2C:26:AA:BB:CC" not in p.device_rows)
        # Off
        p.toggle.click()
        assert wait_until(lambda: r.has("bluetoothctl", "power", "off"))
        assert wait_until(lambda: p.bt_row.desc.text() == "Off" and not p.add_row.isVisibleTo(p))
    finally:
        done(w)


def test_bluetooth_no_adapter():
    r = FakeRunner(have={"bluetoothctl"}, answers={
        "bluetoothctl show": (1, "No default controller available\n")})
    w, p = open_page("bluetooth", r)
    try:
        assert p.notice.text() == "No Bluetooth adapter found."
        assert not p.toggle.isVisibleTo(p) and not p.add_row.isVisibleTo(p)
        shot(w, "bluetooth-none.png")
        from portals.settings_pages.common import LinkRow
        link = [x for x in p.findChildren(LinkRow)][0]
        link.clicked.emit()
        assert w.current_key() == "mouse"
    finally:
        done(w)


# ------------------------------------------------------------------- power ---

PROFILES = """  performance:
    CpuDriver:\tintel_pstate
    PlatformDriver:\tplatform_profile
    Degraded:   no

* balanced:
    CpuDriver:\tintel_pstate
    PlatformDriver:\tplatform_profile

  power-saver:
    CpuDriver:\tintel_pstate
    PlatformDriver:\tplatform_profile
"""


def fake_sys(percent=76, status="Discharging", online="0"):
    d = tempfile.mkdtemp()
    for name, files in (("BAT0", {"type": "Battery", "capacity": str(percent),
                                  "status": status}),
                        ("AC", {"type": "Mains", "online": online}),
                        ("hidpp_battery_0", {"type": "Battery", "scope": "Device",
                                             "capacity": "10", "status": "Discharging"})):
        os.makedirs(os.path.join(d, name))
        for k, v in files.items():
            with open(os.path.join(d, name, k), "w") as f:
                f.write(v + "\n")
    return d


def test_power_page():
    saved = power.POWER_SUPPLY
    power.POWER_SUPPLY = fake_sys()
    r = FakeRunner(have={"powerprofilesctl", "kwriteconfig6", "kreadconfig6", "busctl"},
                   answers={"powerprofilesctl list": PROFILES},
                   kconfig={("powerdevilrc", ("AC", "SuspendAndShutdown"),
                             "AutoSuspendAction"): "0"})
    w, p = open_page("power", r)
    try:
        assert p.battery_card.isVisibleTo(p) and p.bat_pct.text() == "76%"
        assert p.bat_status.text() == "On battery"
        assert [p.mode.itemText(i) for i in range(p.mode.count())] == [
            "Best power efficiency", "Balanced", "Best performance"]
        assert p.mode.currentText() == "Balanced"
        c = {k: v[0] for k, v in p.combos.items()}
        assert c[("AC", "screen")].currentText() == "10 minutes"
        assert c[("AC", "sleep")].currentText() == "Never"
        assert c[("Battery", "screen")].currentText() == "5 minutes"
        assert c[("Battery", "sleep")].currentText() == "10 minutes"
        shot(w, "power.png")
        p.mode.setCurrentIndex(2)
        p.mode.activated.emit(2)
        assert wait_until(lambda: r.has("powerprofilesctl", "set", "performance"))
        combo = c[("AC", "sleep")]
        combo.setCurrentIndex(combo.findData(1800))
        combo.activated.emit(combo.currentIndex())
        kc = r.kconfig
        assert wait_until(lambda: kc.get(("powerdevilrc", ("AC", "SuspendAndShutdown"),
                                          "AutoSuspendIdleTimeoutSec")) == "1800")
        assert kc[("powerdevilrc", ("AC", "SuspendAndShutdown"), "AutoSuspendAction")] == "1"
        assert wait_until(lambda: r.find("busctl", "--user", "-j", "call", "--",
                                         "org.kde.Solid.PowerManagement"))
        combo = c[("Battery", "screen")]
        combo.setCurrentIndex(combo.findData(0))
        combo.activated.emit(combo.currentIndex())
        assert wait_until(lambda: kc.get(("powerdevilrc", ("Battery", "Display"),
                                          "TurnOffDisplayWhenIdle")) == "false")
        assert wait_until(lambda: c[("Battery", "screen")].currentText() == "Never")
    finally:
        power.POWER_SUPPLY = saved
        done(w)


def test_power_desktop_pc_without_services():
    saved = power.POWER_SUPPLY
    power.POWER_SUPPLY = "/nonexistent"
    w, p = open_page("power", FakeRunner())
    try:
        assert not p.battery_card.isVisibleTo(p)
        assert not p.mode.isEnabled() and "power-profiles-daemon" in p.mode_row.desc.text()
        assert "kwriteconfig6" in p.notice.text()
        assert not p.combos[("Battery", "screen")][1].isVisibleTo(p)
        shot(w, "power-desktop.png")
    finally:
        power.POWER_SUPPLY = saved
        done(w)


# ---------------------------------------------------------------- accounts ---

def accounts_runner():
    uid = os.getuid()
    other = 1003 if uid == 1001 else 1001    # GitHub's runner user is uid 1001
    passwd = (f"alex:x:{uid}:{uid}:Alex Morgan,,,:/home/alex:/bin/bash\n"
              f"jane:x:{other}:{other}:Jane Doe,,,:/home/jane:/bin/bash\n"
              "nobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin\n"
              "sddm:x:999:999::/var/lib/sddm:/bin/false\n"
              "svc:x:1002:1002:Service:/srv:/usr/sbin/nologin\n")
    return FakeRunner(have={"getent", "id", "passwd", "pkexec", "busctl"}, answers={
        "getent passwd": passwd, "id -nG alex": "alex sudo users\n"})


def test_accounts_page():
    saved = accounts.HOME
    accounts.HOME = tempfile.mkdtemp()
    r = accounts_runner()
    w, p = open_page("accounts", r)
    try:
        assert p.name.text() == "Alex Morgan" and p.login.text() == "alex"
        assert p.kind.text() == "Administrator"
        assert list(p.user_rows) == ["jane"]
        shot(w, "accounts.png")
        # Change password: our dialog's values go to passwd on a terminal, not argv.
        p.ask_change = lambda: {"current": "old-pw", "new": "N3w-pw!", "again": "N3w-pw!"}
        assert p.change_password()
        assert wait_until(lambda: "Your password was changed" in p.notice.text())
        assert r.conversations == [(["passwd"], ["old-pw", "N3w-pw!", "N3w-pw!"])]
        r.converse_answer = backend.Result(
            1, "Current password: \npasswd: Authentication token manipulation error\n"
               "passwd: password unchanged\n")
        p.change_password()
        assert wait_until(lambda: p.notice.text() == "The current password is incorrect.")
        assert p.notice.error
        assert p.ask_change() and "old-pw" not in r.all_args()
        # Add a user: name and login as arguments, the password only on stdin.
        p.ask_new_user = lambda: {"name": "Sam Lee", "login": "sam", "password": "pw-sam",
                                  "admin": True}
        assert p.add_user()
        assert wait_until(lambda: r.find("pkexec", "sh"))
        call = r.find("pkexec", "sh")[0]
        assert call[:3] == ["pkexec", "sh", "-c"] and call[4:] == ["sh", "Sam Lee", "sam", "1"]
        assert "adduser --disabled-password" in call[3] and "chpasswd" in call[3]
        assert r.inputs[r.calls.index(call)] == "sam:pw-sam\n"
        assert "pw-sam" not in r.all_args()
        assert wait_until(lambda: "Sam Lee can now sign in" in p.notice.text())
        # Remove a user (after confirmation)
        p.confirm_remove = lambda u: False
        assert not p.remove_user({"login": "jane", "name": "Jane Doe"})
        p.confirm_remove = lambda u: True
        p.user_rows["jane"].remove_btn.click()
        assert wait_until(lambda: r.has("pkexec", "deluser", "--remove-home", "jane"))
        # Picture: cropped to a square and saved as ~/.face (+ .face.icon link)
        img = QImage(400, 300, QImage.Format.Format_RGB32)
        img.fill(QColor("#2a7"))
        src = os.path.join(accounts.HOME, "me.png")
        img.save(src)
        p.pick_file = lambda: src
        assert p.choose_picture()
        face = os.path.join(accounts.HOME, ".face")
        assert QImage(face).size() == QSize(256, 256)
        assert os.readlink(face + ".icon") == ".face"
        assert wait_until(lambda: r.find("busctl", "--system", "-j", "call", "--",
                                         "org.freedesktop.Accounts"))
        p.pick_file = lambda: os.path.join(accounts.HOME, "nothing.png")
        assert not p.choose_picture() and "isn't a picture" in p.notice.text()
    finally:
        accounts.HOME = saved
        done(w)


def test_passwd_messages():
    assert accounts.passwd_message("New password: \nBAD PASSWORD: The password is shorter "
                                   "than 8 characters\nNew password: ") == \
        "That password is too easy to guess: The password is shorter than 8 characters"
    assert accounts.passwd_message("passwd: Authentication token manipulation error") == \
        "The current password is incorrect."


# -------------------------------------------------------------------- time ---

def time_runner():
    clock = {"fmt": "24"}

    def evaluate(argv, _i):
        script = argv[-1]
        if "writeConfig" in script:
            clock["fmt"] = script.split('writeConfig("timeFormat", "')[1].split('"')[0]
            return busctl_json("s", ["clocks=1\n"])
        return busctl_json("s", [f"timeFormat={clock['fmt']}\n"])

    ntp = {"on": "yes"}

    def show(_a, _i):
        return ("Timezone=Europe/Berlin\nLocalRTC=no\nCanNTP=yes\n"
                f"NTP={ntp['on']}\nNTPSynchronized={ntp['on']}\n")

    def set_ntp(argv, _i):
        ntp["on"] = "yes" if argv[-1] == "true" else "no"
        return ""

    r = FakeRunner(have={"timedatectl", "localectl", "busctl", "kwriteconfig6", "kreadconfig6"},
                   answers={
                       "timedatectl show": show,
                       "timedatectl set-ntp": set_ntp,
                       "timedatectl list-timezones":
                           "America/New_York\nAsia/Tokyo\nEurope/Berlin\nEurope/London\nUTC\n",
                       "localectl status": "System Locale: LANG=en_US.UTF-8\n"
                                           "    VC Keymap: (unset)\n",
                       "localectl list-locales": "C.UTF-8\nde_DE.UTF-8\nen_US.UTF-8\n",
                       ("busctl", "--user", "-j", "call", "--", "org.kde.plasmashell"): evaluate,
                   })
    return r, clock


def test_time_page():
    r, clock = time_runner()
    w, p = open_page("time", r)
    try:
        assert p.ntp.isChecked() and "Synchronized" in p.ntp_row.desc.text()
        assert not p.manual_row.isVisibleTo(p)
        assert p.zone.currentText() == "Europe/Berlin" and p.zone.count() == 5
        assert p.clock_fmt.currentData() == "24"
        assert ":" in p.clock.text() and "Europe/Berlin" in p.date.text()
        assert p.language.count() == 3
        shot(w, "time.png", 820)
        # Time zone
        i = p.zone.findText("Asia/Tokyo")
        p.zone.setCurrentIndex(i)
        p.zone.activated.emit(i)
        assert wait_until(lambda: r.has("timedatectl", "set-timezone", "Asia/Tokyo"))
        # Lists are read once only.
        assert wait_until(lambda: p.loaded and not p.notice.error)
        assert len(r.find("timedatectl", "list-timezones")) == 1
        # Automatic time off: manual setting appears.
        p.ntp.click()
        assert wait_until(lambda: r.has("timedatectl", "set-ntp", "false"))
        assert wait_until(lambda: p.manual_row.isVisibleTo(p) and not p.ntp.isChecked())
        p.manual_btn.click()
        assert wait_until(lambda: r.find("timedatectl", "set-time"))
        assert len(r.find("timedatectl", "set-time")[0][2]) == 19
        # 12-hour clock in the taskbar
        i = p.clock_fmt.findData("12")
        p.clock_fmt.setCurrentIndex(i)
        p.clock_fmt.activated.emit(i)
        assert wait_until(lambda: clock["fmt"] == "12")
        assert wait_until(lambda: p.clock.text().endswith(("AM", "PM")))
        # Language
        i = p.language.findData("de_DE.UTF-8")
        p.language.setCurrentIndex(i)
        p.language.activated.emit(i)
        assert wait_until(lambda: r.kconfig.get(("plasma-localerc", ("Translations",),
                                                 "LANGUAGE")) == "de_DE")
        assert wait_until(lambda: "Sign out" in p.notice.text())
    finally:
        done(w)


def test_time_without_desktop():
    r = FakeRunner(have={"timedatectl"}, answers={
        "timedatectl show": "Timezone=UTC\nCanNTP=no\nNTP=no\n",
        "timedatectl list-timezones": "UTC\n"})
    w, p = open_page("time", r)
    try:
        assert not p.clock_fmt.isEnabled() and "Portals desktop" in p.clock_row.desc.text()
        assert not p.ntp.isEnabled()
        assert not p.notice.error
    finally:
        done(w)


# ------------------------------------------------------------------- mouse ---

def _dev(name, pointer=True, touchpad=False, keyboard=False, accel=0.2, left=False,
         natural=False):
    v = lambda t, d: {"type": t, "data": d}  # noqa: E731
    return busctl_json("a{sv}", [{
        "name": v("s", name), "pointer": v("b", pointer), "touchpad": v("b", touchpad),
        "keyboard": v("b", keyboard), "pointerAcceleration": v("d", accel),
        "leftHanded": v("b", left), "naturalScroll": v("b", natural),
        "supportsLeftHanded": v("b", pointer), "supportsNaturalScroll": v("b", pointer),
        "supportsPointerAcceleration": v("b", pointer)}])


def mouse_runner():
    base = ("busctl", "--user", "-j", "call", "--", "org.kde.KWin")
    return FakeRunner(have={"busctl", "kwriteconfig6", "kreadconfig6"}, answers={
        ("busctl", "--user", "-j", "get-property", "org.kde.KWin", mouse.DEV_PATH):
            busctl_json("as", ["event2", "event3", "event5"]),
        base + (f"{mouse.DEV_PATH}/event2",): _dev("AT Keyboard", pointer=False, keyboard=True),
        base + (f"{mouse.DEV_PATH}/event3",): _dev("Logitech MX Master 3", natural=True),
        base + (f"{mouse.DEV_PATH}/event5",): _dev("Touchpad", touchpad=True, accel=0.0),
    }, kconfig={("kcminputrc", ("Keyboard",), "RepeatDelay"): "400"})


def test_mouse_page():
    r = mouse_runner()
    w, p = open_page("mouse", r)
    try:
        assert [d["sysName"] for d in p.state["mice"]] == ["event3"]
        assert p.primary.currentText() == "Left" and p.speed.value() == 2
        assert p.scroll.currentText() == "Down motion scrolls up"
        assert p.delay.value() == 6 and p.rate.value() == 25
        assert "Bluetooth" in p.title_label.text()
        shot(w, "mouse.png")
        dev = f"{mouse.DEV_PATH}/event3"
        p.speed.setValue(-5)
        assert wait_until(lambda: r.has("busctl", "--user", "set-property", "--", "org.kde.KWin", dev,
                                        mouse.DEV_IFACE, "pointerAcceleration", "d", "-0.50"))
        p.primary.setCurrentIndex(1)
        p.primary.activated.emit(1)
        assert wait_until(lambda: r.has("busctl", "--user", "set-property", "--", "org.kde.KWin", dev,
                                        mouse.DEV_IFACE, "leftHanded", "b", "true"))
        p.scroll.setCurrentIndex(0)
        p.scroll.activated.emit(0)
        assert wait_until(lambda: r.has("busctl", "--user", "set-property", "--", "org.kde.KWin", dev,
                                        mouse.DEV_IFACE, "naturalScroll", "b", "false"))
        assert not any("event5" in " ".join(c) for c in r.find("busctl", "--user",
                                                                "set-property"))
        p.delay.setValue(8)
        assert wait_until(lambda: r.kconfig.get(("kcminputrc", ("Keyboard",), "RepeatDelay"))
                          == "200")
        p.rate.setValue(40)
        assert wait_until(lambda: r.kconfig.get(("kcminputrc", ("Keyboard",), "RepeatRate"))
                          == "40")
        assert r.find("busctl", "--user", "-j", "call", "--", "org.kde.KWin", "/KWin")
    finally:
        done(w)


def test_mouse_without_kwin():
    r = FakeRunner(have={"busctl"}, answers={
        ("busctl", "--user", "-j", "get-property"): (1, "", "Failed to get property: "
                                                            "The name is not activatable\n")})
    w, p = open_page("mouse", r)
    try:
        assert "Portals desktop is running" in p.notice.text()
        assert not p.speed.isEnabled() and not p.kb_group.parentWidget().isVisibleTo(p)
    finally:
        done(w)


# ------------------------------------------------ real runner, fake programs ---

FAKE_WPCTL = """#!/bin/sh
echo "$@" >> "$FAKE_LOG"
case "$1" in
  status) cat "$FAKE_STATUS" ;;
  get-volume) echo "Volume: 0.55" ;;
  set-volume) [ "$3" = "0.30" ] || exit 1 ;;
esac
"""

FAKE_PASSWD = """#!/usr/bin/env python3
import getpass, sys
print("Changing password for alex.")
cur = getpass.getpass("Current password: ")
if cur != "old secret":
    print("passwd: Authentication token manipulation error")
    print("passwd: password unchanged")
    sys.exit(10)
while True:
    new = getpass.getpass("New password: ")
    if len(new) < 6:
        print("BAD PASSWORD: The password is shorter than 6 characters")
        continue
    again = getpass.getpass("Retype new password: ")
    if again != new:
        print("Sorry, passwords do not match.")
        sys.exit(10)
    break
open(sys.argv[1] if len(sys.argv) > 1 else "/dev/null", "w").write(new)
print("passwd: password updated successfully")
"""


def test_real_runner_with_fake_programs():
    tmp = tempfile.mkdtemp()
    bindir = os.path.join(tmp, "bin")
    os.makedirs(bindir)
    for name, body in (("wpctl", FAKE_WPCTL), ("passwd", FAKE_PASSWD)):
        path = os.path.join(bindir, name)
        with open(path, "w") as f:
            f.write(body)
        os.chmod(path, 0o755)
    log = os.path.join(tmp, "log")
    status = os.path.join(tmp, "status")
    with open(status, "w") as f:
        f.write(WPCTL_STATUS)
    saved = {k: os.environ.get(k) for k in ("PATH", "FAKE_LOG", "FAKE_STATUS")}
    os.environ.update(PATH=bindir + os.pathsep + os.environ.get("PATH", ""), FAKE_LOG=log,
                      FAKE_STATUS=status)
    backend.RUNNER = backend.Runner()
    try:
        st = sound.read_state()
        assert [n["id"] for n in st["sinks"]] == ["52", "58"] and st["out"] == (0.55, False)
        sound.set_volume(sound.SINK, 0.3)
        try:
            sound.set_volume(sound.SINK, 0.9)
            raise AssertionError("expected a failure")
        except backend.CommandError:
            pass
        with open(log) as f:
            assert "set-volume @DEFAULT_AUDIO_SINK@ 0.30" in f.read()
        # passwd on a pseudo-terminal: right answers, a refused password, a wrong one.
        res = backend.converse(["passwd"], ["old secret", "brand new", "brand new"], timeout=20)
        assert res.ok, res
        assert "updated successfully" in res.out and "brand new" not in res.out
        assert accounts.change_password("old secret", "longer pw")
        try:
            accounts.change_password("old secret", "short")
            raise AssertionError("expected a failure")
        except backend.CommandError as e:
            assert "too easy to guess" in str(e) and "short" not in str(e).split(":")[0]
        try:
            accounts.change_password("not it", "whatever1")
            raise AssertionError("expected a failure")
        except backend.CommandError as e:
            assert str(e) == "The current password is incorrect."
        try:
            backend.run(["no-such-program-here"])
            raise AssertionError("expected Missing")
        except backend.Missing as e:
            assert "not installed" in str(e)
    finally:
        backend.RUNNER = REAL_RUNNER
        for k, v in saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v


def test_toggle_switch_click_and_paint():
    from portals.settings_pages.common import ToggleSwitch
    t = ToggleSwitch(name="Test")
    seen = []
    t.clicked.connect(lambda c: seen.append(c))
    t.setChecked(True)
    assert seen == [] and t.text_now() == "On"
    t.click()
    assert seen == [False] and not t.isChecked()
    t.resize(t.sizeHint())
    assert not t.grab().isNull()
    t.deleteLater()


def main():
    tests = [v for k, v in globals().items() if k.startswith("test_")]
    failed = 0
    for t in tests:
        try:
            t()
            print(f"PASS {t.__name__}")
        except Exception:  # noqa: BLE001
            failed += 1
            import traceback
            traceback.print_exc()
            print(f"FAIL {t.__name__}")
    print(f"{len(tests) - failed}/{len(tests)} passed; screenshots in {SCREENS}")
    return 1 if failed else 0


class PortalsCompositorDisplay(unittest.TestCase):
    """Display page under the Portals compositor: wlr-randr + compositor.conf."""

    SAMPLE = json.dumps([{
        "name": "Virtual-1", "enabled": True, "transform": "90", "scale": 1.25,
        "modes": [{"width": 1920, "height": 1080, "refresh": 60.0, "preferred": True, "current": True},
                  {"width": 1280, "height": 720, "refresh": 59.94, "preferred": False, "current": False}]}])

    def test_parse(self):
        from portals.settings_pages import display as d
        o = d.parse_wlr_outputs(self.SAMPLE)[0]
        self.assertEqual(o["name"], "Virtual-1")
        self.assertEqual(o["current"], "1920x1080@60.000")
        self.assertEqual(o["preferred"], ["1920x1080@60.000"])
        self.assertEqual(o["rotation"], 2)
        self.assertEqual(d.resolutions(o), [(1920, 1080), (1280, 720)])

    def test_output_commands(self):
        from portals.settings_pages import display as d
        self.assertEqual(d.wlr_output_command("V", "mode", "1280x720@59.940"),
                         ["wlr-randr", "--output", "V", "--mode", "1280x720@59.940Hz"])
        self.assertEqual(d.wlr_output_command("V", "rotation", "right")[-1], "270")
        self.assertEqual(d.wlr_output_command("V", "scale", "1.5")[-2:], ["--scale", "1.5"])

    def test_night(self):
        from portals.settings_pages import display as d
        conf = {"night_light": "schedule", "night_light_temperature": "4000",
                "night_light_from": "20:30", "night_light_to": "06:15"}
        st = d.wlr_night_state(conf)
        self.assertEqual((st["active"], st["mode"], st["temp"], st["evening"], st["morning"]),
                         (True, "Timings", 4000, "2030", "0615"))
        cmds = d.wlr_night_commands({"active": False}, conf)
        self.assertEqual(cmds, [["portals-compositor", "config", "set", "night_light", "off"]])
        cmds = d.wlr_night_commands({"mode": "Constant", "evening": "1900"}, conf)
        self.assertIn(["portals-compositor", "config", "set", "night_light", "on"], cmds)
        self.assertIn(["portals-compositor", "config", "set", "night_light_from", "19:00"], cmds)



if __name__ == "__main__":
    sys.exit(main())
