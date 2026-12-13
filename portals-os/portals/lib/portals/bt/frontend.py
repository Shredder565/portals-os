"""portals-bluetooth for the Settings Bluetooth page and Quick Settings: the
same functions and state shape as their bluetoothctl code
(settings_pages/bluetooth.py), so the page only has to pick one. Used when
the daemon's socket exists and it runs Bluetooth.

All functions block (the page calls them from worker threads)."""
import json
import os

from . import api


class BtError(Exception):
    """str() is shown to the user."""


def available(path=None):
    """portals-bluetooth runs and manages Bluetooth."""
    if not os.path.exists(api.socket_path(path)):
        return False
    try:
        return bool(api.call({"cmd": "status"}, path=path, timeout=5).get("managing"))
    except (OSError, ValueError):
        return False


def _call(req, timeout=60.0):
    try:
        r = api.call(req, timeout=timeout)
    except OSError as e:
        raise BtError(f"Couldn't reach the Bluetooth service: {e.strerror or e}") from None
    if not r.get("ok"):
        raise BtError(r.get("error") or "The Bluetooth service refused.")
    return r


def to_page_state(st):
    """portals-bluetooth status -> bluetooth.read_state() shape."""
    a = st.get("adapter")
    if not a:
        return {"adapter": None, "backend": "portals-bluetooth"}
    return {"adapter": {"mac": a["address"], "name": a["name"]}, "powered": bool(st["powered"]),
            "devices": [{"mac": d["address"], "name": d["name"] or d["address"],
                         "connected": bool(d["connected"]), "icon": d.get("icon", "")}
                        for d in st["devices"] if d["paired"]],
            "backend": "portals-bluetooth"}


def read_state():
    return to_page_state(_call({"cmd": "status"}, timeout=10))


def set_power(on):
    _call({"cmd": "power", "on": bool(on)})


def set_discoverable(on):
    _call({"cmd": "discoverable", "on": bool(on)})


def scan(seconds=10):
    """Look for devices; returns the discovered (unpaired, named) ones."""
    r = _call({"cmd": "scan", "seconds": int(seconds)}, timeout=seconds + 30)
    return [{"mac": d["address"], "name": d["name"]} for d in r["devices"]
            if d["name"] and not d["paired"]]


def pair(mac, ask=None):
    """ask(event) answers pairing questions (see api.pair); ask.GuiAsker()
    shows windows."""
    try:
        r = api.pair(mac, ask, timeout=120)
    except OSError as e:
        raise BtError(f"Couldn't reach the Bluetooth service: {e.strerror or e}") from None
    if not r.get("ok"):
        raise BtError(r.get("error") or "Couldn't pair.")


def connect(mac):
    _call({"cmd": "connect", "address": mac}, timeout=60)


def disconnect(mac):
    _call({"cmd": "disconnect", "address": mac}, timeout=20)


def remove(mac):
    _call({"cmd": "unpair", "address": mac}, timeout=20)


# ------------------------------------------------------------ Quick Settings ---

def quick_status(text):
    """`portals bt status --json` output -> (adapter present, powered,
    names of connected devices); None when the daemon isn't running."""
    try:
        st = json.loads(text.strip().splitlines()[-1])
    except (ValueError, IndexError):
        return None
    if not st.get("running") or not st.get("managing"):
        return None
    names = [d["name"] or d["address"] for d in st.get("devices", [])
             if d.get("paired") and d.get("connected")]
    return bool(st.get("adapter")), bool(st.get("powered")), names
