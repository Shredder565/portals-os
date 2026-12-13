"""portals-netd for the Settings network page: the same functions and the
same state shape as its nmcli code (settings_pages/network.py), so the page
only has to pick one. Used when the daemon's socket exists.

All functions block (the page calls them from worker threads)."""
import os

from . import api
from .config import SOCKET


class NetdError(Exception):
    """str() is shown to the user."""


def available(path=None):
    """portals-netd runs and manages the network."""
    path = path or os.environ.get("PORTALS_NETD_SOCKET") or SOCKET
    if not os.path.exists(path):
        return False
    try:
        return bool(api.call({"cmd": "status"}, path=path, timeout=5).get("managing"))
    except (OSError, ValueError):
        return False


def _call(req, timeout=60.0):
    try:
        r = api.call(req, path=os.environ.get("PORTALS_NETD_SOCKET") or None, timeout=timeout)
    except OSError as e:
        raise NetdError(f"Couldn't reach the network service: {e.strerror or e}") from None
    if not r.get("ok"):
        raise NetdError(r.get("error") or "The network service refused.")
    return r


STATE_NAMES = {"connected": "connected", "limited": "connected (limited)",
               "connecting": "connecting", "unavailable": "unavailable",
               "disconnected": "disconnected", "unmanaged": "unmanaged"}


def _device(ln):
    w = ln.get("wifi") or {}
    name = w.get("ssid") or (w.get("connecting") if ln["state"] == "connecting" else "")
    if ln["type"] == "ethernet" and ln["state"] in ("connected", "limited", "connecting"):
        name = "Ethernet" if ln["state"] != "limited" else "Ethernet (no internet)"
    return {"device": ln["name"], "type": ln["type"], "connection": name or "",
            "state": STATE_NAMES.get(ln["state"], ln["state"])}


def to_page_state(st, networks=(), saved=()):
    """portals-netd status (+ Wi-Fi list, saved SSIDs) -> network.read_state() shape."""
    devices = [_device(ln) for ln in st["links"] if ln["type"] in ("ethernet", "wifi")]
    out = {"devices": devices, "wifi_on": bool(st["wifi_on"]), "airplane": bool(st["airplane"]),
           "networks": [{"ssid": n["ssid"], "signal": n["signal"], "security": n["security"],
                         "in_use": bool(n.get("in_use"))} for n in networks],
           "saved": list(saved), "details": {}, "backend": "portals-netd"}
    out["wifi"] = next((d for d in devices if d["type"] == "wifi"), None)
    out["ethernet"] = next((d for d in devices if d["type"] == "ethernet"), None)
    for ln in st["links"]:
        if ln["state"] in ("connected", "limited"):
            det = {"IP4.ADDRESS": ln["ipv4"], "IP6.ADDRESS": ln["ipv6"],
                   "IP4.GATEWAY": [ln["gateway"]] if ln.get("gateway") else [],
                   "IP4.DNS": [d for d in ln.get("dns", []) if ":" not in d]}
            out["details"][ln["name"]] = {k: v for k, v in det.items() if v}
    return out


def read_state(rescan=False):
    st = _call({"cmd": "status"}, timeout=10)
    nets = []
    wifi = next((ln for ln in st["links"] if ln["type"] == "wifi"), None)
    if wifi and st["wifi_on"]:
        nets = _call({"cmd": "wifi.list", "rescan": bool(rescan)}, timeout=20)["networks"]
    saved = [c["ssid"] for c in _call({"cmd": "saved"}, timeout=10)["saved"]]
    return to_page_state(st, nets, saved)


def set_wifi(on):
    _call({"cmd": "wifi.radio", "on": bool(on)})


def set_airplane(on):
    _call({"cmd": "airplane", "on": bool(on)})


def disconnect(device=None):
    _call({"cmd": "wifi.disconnect", "iface": device})


def connect(ssid, password=None, security="", iface=None):
    if "802.1X" in security:
        raise NetdError("This network needs a user name and certificate (WPA Enterprise), "
                        "which isn't supported here yet.")
    if "WEP" in security and "WPA" not in security:
        raise NetdError("WEP networks aren't supported.")
    req = {"cmd": "wifi.connect", "ssid": ssid, "iface": iface}
    if password is not None:
        req["password"] = password
    _call(req, timeout=60)


def forget(ssid):
    _call({"cmd": "wifi.forget", "ssid": ssid})
