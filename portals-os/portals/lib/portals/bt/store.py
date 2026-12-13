"""Paired devices, kept root-only:

    /var/lib/portals/bt/                 0700
        <adapter address>/               0700
            settings.json                0600  {"powered": true}
            <device address>/            0700
                info.json                0600  name, class, keys, HID details

info.json holds the keys the kernel needs again after every start (link
key, long-term keys, identity resolving key) and, for classic HID devices,
the report descriptor read once over SDP. Files are replaced atomically.
"""
import json
import os
import re
import shutil
import tempfile

ADDR = re.compile(r"^[0-9A-F]{2}(:[0-9A-F]{2}){5}$")


def private_dir(path):
    os.makedirs(path, mode=0o700, exist_ok=True)
    os.chmod(path, 0o700)


def write_json(path, data):
    d = os.path.dirname(path)
    private_dir(d)
    fd, tmp = tempfile.mkstemp(prefix=".tmp-", dir=d)
    try:
        with os.fdopen(fd, "w") as f:      # mkstemp: mode 0600
            json.dump(data, f, indent=1, sort_keys=True)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def read_json(path):
    try:
        with open(path) as f:
            data = json.load(f)
        return data if isinstance(data, dict) else None
    except (OSError, ValueError):
        return None


class Store:
    def __init__(self, root):
        self.root = root

    def _adapter(self, adapter):
        return os.path.join(self.root, adapter.upper())

    def devices(self, adapter):
        """{address: info} of the devices paired on this adapter."""
        out = {}
        try:
            names = sorted(os.listdir(self._adapter(adapter)))
        except OSError:
            return out
        for n in names:
            if ADDR.match(n):
                info = read_json(os.path.join(self._adapter(adapter), n, "info.json"))
                if info:
                    info["address"] = n
                    out[n] = info
        return out

    def get(self, adapter, addr):
        return read_json(os.path.join(self._adapter(adapter), addr.upper(), "info.json"))

    def save(self, adapter, info):
        addr = info["address"].upper()
        if not ADDR.match(addr):
            raise ValueError(f"bad address {addr!r}")
        private_dir(self.root)
        private_dir(self._adapter(adapter))
        write_json(os.path.join(self._adapter(adapter), addr, "info.json"), info)

    def remove(self, adapter, addr):
        path = os.path.join(self._adapter(adapter), addr.upper())
        if ADDR.match(addr.upper()) and os.path.isdir(path):
            shutil.rmtree(path, ignore_errors=True)

    def settings(self, adapter):
        return read_json(os.path.join(self._adapter(adapter), "settings.json")) or {}

    def save_settings(self, adapter, data):
        private_dir(self.root)
        write_json(os.path.join(self._adapter(adapter), "settings.json"), data)

    def stamp(self, adapter, name):
        """True the first time it is called for (adapter, name)."""
        path = os.path.join(self._adapter(adapter), "." + name)
        if os.path.exists(path):
            return False
        private_dir(self._adapter(adapter))
        with open(path, "w"):
            pass
        return True
