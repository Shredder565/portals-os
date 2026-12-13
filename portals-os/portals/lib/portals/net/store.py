"""Saved Wi-Fi networks: one root-only file per network in
/etc/portals/net/connections/ (folder 700, files 600), plus the one-time
import of NetworkManager's Wi-Fi connections.

    [wifi]
    ssid = Home
    security = wpa          (wpa = WPA2/WPA3 personal, open, owe)
    psk = the password
    priority = 3            (higher is tried first)
    autoconnect = yes
    hidden = no
"""
import configparser
import hashlib
import os
import re

SECURITIES = ("open", "wpa", "owe")


def _name(ssid):
    slug = re.sub(r"[^A-Za-z0-9_-]+", "_", ssid).strip("_")[:32] or "wifi"
    return f"{slug}-{hashlib.sha1(ssid.encode()).hexdigest()[:8]}.conf"


def valid_password(psk):
    """WPA passphrase (8..63 printable ASCII) or a raw 64-hex key."""
    if psk is None:
        return False
    if re.fullmatch(r"[0-9a-fA-F]{64}", psk):
        return True
    return 8 <= len(psk) <= 63 and all(32 <= ord(c) < 127 for c in psk)


class Store:
    def __init__(self, folder):
        self.folder = folder

    def _ensure(self):
        os.makedirs(self.folder, mode=0o700, exist_ok=True)
        os.chmod(self.folder, 0o700)

    def all(self):
        """[dict] sorted by priority (highest first), then SSID."""
        out = []
        try:
            names = sorted(os.listdir(self.folder))
        except OSError:
            return out
        for n in names:
            if not n.endswith(".conf"):
                continue
            c = self._read(os.path.join(self.folder, n))
            if c:
                out.append(c)
        return sorted(out, key=lambda c: (-c["priority"], c["ssid"].casefold()))

    @staticmethod
    def _read(path):
        cp = configparser.ConfigParser(interpolation=None)
        try:
            cp.read(path, encoding="utf-8")
        except (configparser.Error, OSError, UnicodeDecodeError):
            return None
        if not cp.has_section("wifi") or not cp["wifi"].get("ssid"):
            return None
        s = cp["wifi"]
        sec = s.get("security", "wpa")
        try:
            prio = int(s.get("priority", "0"))
        except ValueError:
            prio = 0
        return {"ssid": s["ssid"], "security": sec if sec in SECURITIES else "wpa",
                "psk": s.get("psk", ""), "priority": prio,
                "autoconnect": s.get("autoconnect", "yes").lower() not in ("no", "false", "0"),
                "hidden": s.get("hidden", "no").lower() in ("yes", "true", "1"),
                "imported": s.get("imported", ""), "path": path}

    def get(self, ssid):
        return next((c for c in self.all() if c["ssid"] == ssid), None)

    def save(self, ssid, security="wpa", psk="", priority=None, autoconnect=True,
             hidden=False, imported=""):
        if "\n" in ssid or "\r" in ssid:
            raise ValueError("bad network name")
        if security == "wpa" and not valid_password(psk):
            raise ValueError("The password must be 8 to 63 characters.")
        self._ensure()
        if priority is None:   # newest network first, like Windows
            priority = max([c["priority"] for c in self.all()] + [0]) + 1
        cp = configparser.ConfigParser(interpolation=None)
        cp["wifi"] = {"ssid": ssid, "security": security, "priority": str(priority),
                      "autoconnect": "yes" if autoconnect else "no",
                      "hidden": "yes" if hidden else "no"}
        if psk:
            cp["wifi"]["psk"] = psk
        if imported:
            cp["wifi"]["imported"] = imported
        path = os.path.join(self.folder, _name(ssid))
        tmp = path + ".tmp"
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_CLOEXEC, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            cp.write(f)
        os.chmod(tmp, 0o600)
        os.replace(tmp, path)
        return self._read(path)

    def forget(self, ssid):
        c = self.get(ssid)
        if not c:
            return False
        os.unlink(c["path"])
        return True


# ------------------------------------------------------- NetworkManager ---

def _nm_ssid(value):
    """NetworkManager writes SSIDs as text or (older) as '72;111;109;101;'."""
    if re.fullmatch(r"(\d{1,3};)+\d{0,3}", value):
        try:
            return bytes(int(x) for x in value.split(";") if x).decode("utf-8")
        except (ValueError, UnicodeDecodeError):
            return None
    return value


def parse_nmconnection(text):
    """A saved Wi-Fi network (store fields) from a .nmconnection, else None
    (not Wi-Fi, enterprise/WEP, or the password isn't stored in the file)."""
    cp = configparser.ConfigParser(interpolation=None, strict=False)
    try:
        cp.read_string(text)
    except configparser.Error:
        return None
    con = cp["connection"] if cp.has_section("connection") else {}
    if con.get("type") not in ("wifi", "802-11-wireless"):
        return None
    wifi = next((cp[s] for s in ("wifi", "802-11-wireless") if cp.has_section(s)), None)
    if wifi is None or wifi.get("mode", "infrastructure") != "infrastructure":
        return None
    ssid = _nm_ssid(wifi.get("ssid", ""))
    if not ssid:
        return None
    sec = next((cp[s] for s in ("wifi-security", "802-11-wireless-security")
                if cp.has_section(s)), None)
    km = (sec.get("key-mgmt", "none") if sec else "none").lower()
    psk = ""
    if km in ("wpa-psk", "sae"):
        psk = sec.get("psk", "")
        if not valid_password(psk):
            return None   # agent-owned secret or broken
        security = "wpa"
    elif km == "owe":
        security = "owe"
    elif km == "none" and not (sec and any(k.startswith("wep-key") for k in sec)):
        security = "open"
    else:
        return None
    try:
        prio = int(con.get("autoconnect-priority", "0"))
    except ValueError:
        prio = 0
    return {"ssid": ssid, "security": security, "psk": psk, "priority": max(prio, 0),
            "autoconnect": con.get("autoconnect", "true").lower() not in ("false", "no", "0"),
            "hidden": wifi.get("hidden", "false").lower() in ("true", "yes", "1")}


def import_networkmanager(store, nm_dir, stamp):
    """Copy NetworkManager's Wi-Fi networks into store, once (stamp file).
    Networks already saved are kept as they are. Returns the SSIDs added."""
    if os.path.exists(stamp):
        return []
    added = []
    try:
        names = sorted(os.listdir(nm_dir))
    except OSError:
        names = []
    for n in names:
        if not n.endswith(".nmconnection"):
            continue
        try:
            with open(os.path.join(nm_dir, n), encoding="utf-8") as f:
                c = parse_nmconnection(f.read())
        except (OSError, UnicodeDecodeError):
            continue
        if c and store.get(c["ssid"]) is None:
            try:
                store.save(imported="networkmanager", **c)
                added.append(c["ssid"])
            except ValueError:
                pass
    os.makedirs(os.path.dirname(stamp), exist_ok=True)
    with open(stamp, "w") as f:
        f.write("\n".join(added) + ("\n" if added else ""))
    return added
