"""Settings of portals-netd: /etc/portals/net/netd.conf (INI, section [netd]).

Every path the daemon touches is a setting too, so tests can run it in a
temporary folder."""
import configparser
import fnmatch
import os

CONFIG = "/etc/portals/net/netd.conf"
SOCKET = "/run/portals/netd.sock"

DEFAULTS = {
    # Only these interfaces (space separated); empty = every physical
    # Ethernet and Wi-Fi interface.
    "interfaces": "",
    "ignore": "lo docker* veth* virbr* vnet* br-* tap* tun* wg* zt* vboxnet* lxc* podman*",
    # Leave the links alone while NetworkManager runs (status only).
    "networkmanager_check": "yes",
    # Captive portal / connectivity check: off when the URL is empty.
    "connectivity_url": "",
    "connectivity_expect": "",        # body text to expect; empty = HTTP 204
    "connectivity_interval": "300",
    "route_metric_ethernet": "100",
    "route_metric_wifi": "600",
    "send_hostname": "yes",
    "ipv6": "yes",
    "wpa_supplicant": "/usr/sbin/wpa_supplicant",
    "wpa_driver": "nl80211,wext",
    # Who may change things (besides root and the user at the screen).
    "allow_groups": "",
    # paths
    "socket": SOCKET,
    "run_dir": "/run/portals/netd",
    "state_dir": "/var/lib/portals/net",
    "connections_dir": "/etc/portals/net/connections",
    "resolv_conf": "/etc/resolv.conf",
    "nm_connections_dir": "/etc/NetworkManager/system-connections",
    "rfkill_dev": "/dev/rfkill",
    "rfkill_sys": "/sys/class/rfkill",
    "sys_net": "/sys/class/net",
    "proc_sys_net": "/proc/sys/net",
    "resolved_socket": "/run/systemd/resolve/io.systemd.Resolve",
    "udev_control": "/run/udev/control",
    "udev_data": "/run/udev/data",
}


class Config:
    def __init__(self, values=None):
        self.v = dict(DEFAULTS)
        self.v.update(values or {})

    @classmethod
    def load(cls, path=CONFIG):
        cp = configparser.ConfigParser(interpolation=None, strict=False)   # later lines win
        try:
            cp.read(path)
        except configparser.Error as e:
            import sys
            print(f"portals-netd: {path}: {e} (using defaults)", file=sys.stderr)
            cp = configparser.ConfigParser()
        return cls(dict(cp["netd"]) if cp.has_section("netd") else {})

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

    def wants(self, ifname):
        """True when ifname may be managed by name (kind checks come later)."""
        only = self.list("interfaces")
        if only:
            return ifname in only
        return not any(fnmatch.fnmatch(ifname, p) for p in self.list("ignore"))

    def path(self, name, *more):
        return os.path.join(self.v[name], *more)
