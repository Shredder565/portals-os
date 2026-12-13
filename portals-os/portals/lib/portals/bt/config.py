"""Settings of portals-bluetooth: /etc/portals/bt/bt.conf (INI, section [bt]).

Every path the daemon touches is a setting too, so tests can run it in a
temporary folder."""
import configparser
import sys

CONFIG = "/etc/portals/bt/bt.conf"
SOCKET = "/run/portals/bt.sock"

DEFAULTS = {
    # The name other devices see; empty = this computer's host name.
    "name": "",
    # Turn Bluetooth on at start unless it was turned off (or a radio switch is off).
    "auto_enable": "yes",
    # Seconds a "make discoverable" request lasts (0 = until turned off).
    "discoverable_timeout": "180",
    # Seconds a pairing question (confirm the code, type the passkey) waits for an answer.
    "confirm_timeout": "30",
    # Take over devices paired with BlueZ (once per adapter).
    "import_bluez": "yes",
    # Status only while BlueZ's bluetoothd runs.
    "bluetoothd_check": "yes",
    # Who may change things (besides root and the user at the screen).
    "allow_groups": "",
    # paths
    "socket": SOCKET,
    "state_dir": "/var/lib/portals/bt",
    "bluez_dir": "/var/lib/bluetooth",
    "rfkill_dev": "/dev/rfkill",
    "rfkill_sys": "/sys/class/rfkill",
    "uhid_dev": "/dev/uhid",
}


class Config:
    def __init__(self, values=None):
        self.v = dict(DEFAULTS)
        self.v.update(values or {})

    @classmethod
    def load(cls, path=CONFIG):
        cp = configparser.ConfigParser(interpolation=None, strict=False)
        try:
            cp.read(path)
        except configparser.Error as e:
            print(f"portals-bluetooth: {path}: {e} (using defaults)", file=sys.stderr)
            cp = configparser.ConfigParser()
        return cls(dict(cp["bt"]) if cp.has_section("bt") else {})

    def __getattr__(self, name):
        try:
            return self.v[name]
        except KeyError:
            raise AttributeError(name) from None

    def flag(self, name):
        return str(self.v.get(name, "")).strip().lower() in ("1", "yes", "true", "on")

    def int(self, name):
        try:
            return int(self.v[name])
        except (KeyError, ValueError):
            return int(DEFAULTS.get(name, 0))

    def list(self, name):
        return str(self.v.get(name, "")).split()
