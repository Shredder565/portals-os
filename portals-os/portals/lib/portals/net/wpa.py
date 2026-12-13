"""wpa_supplicant's control interface (a Unix datagram socket per
interface): commands, unsolicited events, and parsers for their output.

Milestone 1 lets wpa_supplicant do the 802.11 association and the WPA2/WPA3
handshake; everything else (which network, when, DHCP, DNS) is ours.
Passwords only ever travel over this root-only socket, never in argv."""
import itertools
import os
import re
import socket

_counter = itertools.count()


class WpaError(Exception):
    pass


def decode_ssid(text):
    """Undo wpa_supplicant's printf_encode (\\xNN, \\\\, \\", \\n ...)."""
    out, i = bytearray(), 0
    esc = {"n": 10, "r": 13, "t": 9, "e": 27, "\\": 92, '"': 34}
    while i < len(text):
        c = text[i]
        if c == "\\" and i + 1 < len(text):
            n = text[i + 1]
            if n == "x" and re.fullmatch(r"[0-9a-fA-F]{2}", text[i + 2:i + 4]):
                out.append(int(text[i + 2:i + 4], 16))
                i += 4
                continue
            if n in esc:
                out.append(esc[n])
                i += 2
                continue
        out += c.encode()
        i += 1
    return bytes(out).decode("utf-8", "replace")


def security_of(flags):
    """Scan flags -> the security text the Settings page shows."""
    if "EAP" in flags:
        return "WPA2 802.1X"
    sae, psk = "SAE" in flags, "PSK" in flags
    if sae and psk:
        return "WPA2 WPA3"
    if sae:
        return "WPA3"
    if psk:
        return "WPA2" if ("WPA2" in flags or "RSN" in flags) else "WPA1"
    if "WEP" in flags:
        return "WEP"
    if "OWE" in flags:
        return "OWE"
    return ""


def store_security(security):
    """Scan security text -> the store's kind (None: not supported)."""
    if "802.1X" in security or security == "WEP":
        return None
    if security == "OWE":
        return "owe"
    return "wpa" if security else "open"


def signal_percent(dbm):
    return max(0, min(100, int(round((dbm + 90) * 100 / 60))))


def parse_scan_results(text):
    """SCAN_RESULTS -> networks, one per SSID (strongest BSS), best first.
    Hidden networks (empty SSID) are left out."""
    best = {}
    for line in text.splitlines()[1:]:
        f = line.split("\t")
        if len(f) < 5:
            continue
        ssid = decode_ssid(f[4])
        if not ssid or ssid.strip("\0") == "":
            continue
        try:
            freq, level = int(f[1]), int(f[2])
        except ValueError:
            continue
        if level > 0:   # some drivers report quality 0..100 instead of dBm
            level = level - 110 if level <= 100 else -90
        n = {"ssid": ssid, "bssid": f[0], "frequency": freq, "signal": signal_percent(level),
             "dbm": level, "security": security_of(f[3])}
        old = best.get(ssid)
        if old is None or n["signal"] > old["signal"]:
            best[ssid] = n
    return sorted(best.values(), key=lambda n: (-n["signal"], n["ssid"].casefold()))


def parse_kv(text):
    """STATUS / SIGNAL_POLL -> dict."""
    out = {}
    for line in text.splitlines():
        k, sep, v = line.partition("=")
        if sep:
            out[k] = v
    return out


def parse_list_networks(text):
    """LIST_NETWORKS -> [{id, ssid, flags}]."""
    out = []
    for line in text.splitlines()[1:]:
        f = line.split("\t")
        if len(f) >= 2 and f[0].isdigit():
            out.append({"id": int(f[0]), "ssid": decode_ssid(f[1]),
                        "flags": f[3] if len(f) > 3 else ""})
    return out


def parse_event(text):
    """'<3>CTRL-EVENT-...' -> (name, {key: value}, raw text)."""
    text = re.sub(r"^<\d+>", "", text.strip())
    name = text.split(" ", 1)[0]
    args = dict(re.findall(r'(\w+)=("[^"]*"|\S*)', text))
    args = {k: v[1:-1] if v.startswith('"') else v for k, v in args.items()}
    return name, args, text


WRONG_KEY = re.compile(r"reason=WRONG_KEY|4-Way Handshake failed|pre-shared key may be "
                       r"incorrect|reason=AUTH_FAILED", re.I)


def network_settings(conn):
    """SET_NETWORK pairs for a saved network (values already quoted/hex)."""
    ssid = conn["ssid"].encode().hex()
    out = [("ssid", ssid)]
    sec = conn.get("security", "wpa")
    psk = conn.get("psk", "")
    if sec == "open":
        out.append(("key_mgmt", "NONE"))
    elif sec == "owe":
        out += [("key_mgmt", "OWE"), ("ieee80211w", "2")]
    elif re.fullmatch(r"[0-9a-fA-F]{64}", psk):
        out += [("key_mgmt", "WPA-PSK WPA-PSK-SHA256"), ("psk", psk.lower()),
                ("ieee80211w", "1")]
    else:
        if any(c in psk for c in "\n\r\0"):
            raise WpaError("bad password")
        out += [("key_mgmt", "WPA-PSK WPA-PSK-SHA256 SAE"), ("psk", f'"{psk}"'),
                ("ieee80211w", "1")]
    if conn.get("hidden"):
        out.append(("scan_ssid", "1"))
    out.append(("priority", str(max(0, min(int(conn.get("priority", 0)), 1000)))))
    return out


class Control:
    """One connection to wpa_supplicant's control socket. Two of these are
    used per interface: one for commands, one ATTACHed for events."""

    def __init__(self, path, local_dir, timeout=3.0):
        self.path = path
        self.local = os.path.join(local_dir, f"ctrl-{os.getpid()}-{next(_counter)}")
        try:
            os.unlink(self.local)
        except FileNotFoundError:
            pass
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM | socket.SOCK_CLOEXEC)
        try:
            self.sock.bind(self.local)
            self.sock.connect(path)
        except OSError:
            self.close()
            raise
        self.sock.settimeout(timeout)
        self.events = []   # unsolicited messages received while waiting for a reply

    def fileno(self):
        return self.sock.fileno()

    def close(self):
        try:
            self.sock.close()
        finally:
            try:
                os.unlink(self.local)
            except OSError:
                pass

    def request(self, cmd):
        self.sock.send(cmd.encode())
        while True:
            try:
                data = self.sock.recv(65536).decode("utf-8", "replace")
            except socket.timeout:
                raise WpaError(f"wpa_supplicant did not answer {cmd.split()[0]}") from None
            if data.startswith("<"):
                self.events.append(data)
                continue
            return data

    def ok(self, cmd):
        r = self.request(cmd).strip()
        if r != "OK":
            raise WpaError(f"{cmd.split()[0]} failed: {r}")

    def attach(self):
        self.ok("ATTACH")

    def read_events(self):
        out, self.events = self.events, []
        timeout = self.sock.gettimeout()
        self.sock.setblocking(False)   # (a timeout socket would wait in recv)
        try:
            while True:
                out.append(self.sock.recv(65536).decode("utf-8", "replace"))
        except (BlockingIOError, InterruptedError):
            pass
        finally:
            self.sock.settimeout(timeout)
        return out

    # helpers
    def add_network(self, conn):
        nid = self.request("ADD_NETWORK").strip()
        if not nid.isdigit():
            raise WpaError("ADD_NETWORK failed")
        try:
            for k, v in network_settings(conn):
                self.ok(f"SET_NETWORK {nid} {k} {v}")
        except WpaError:
            self.request(f"REMOVE_NETWORK {nid}")
            raise
        return int(nid)
