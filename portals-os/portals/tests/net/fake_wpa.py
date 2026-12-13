"""A fake wpa_supplicant control socket for the tests: a Unix datagram
server at DIR/IFNAME speaking enough of the real protocol (commands and
"<3>CTRL-EVENT-..." events to ATTACHed clients).

passwords = {ssid: psk}: SELECT_NETWORK of a network whose psk matches (or
an open one) "connects"; a wrong psk produces the 4-way handshake failure
events wpa_supplicant 2.10 sends."""
import os
import socket
import threading
import time

SCAN = ("bssid / frequency / signal level / flags / ssid\n"
        "aa:aa:aa:aa:aa:01\t2412\t-45\t[WPA2-PSK-CCMP][ESS]\tHome\n"
        "aa:aa:aa:aa:aa:02\t5180\t-70\t[WPA2-PSK-CCMP][ESS]\tHome\n"
        "aa:aa:aa:aa:aa:03\t2437\t-60\t[ESS]\tCafe Free\n"
        "aa:aa:aa:aa:aa:04\t2462\t-80\t[RSN-SAE-CCMP][ESS]\tNew\\xe2\\x80\\x99s WPA3\n"
        "aa:aa:aa:aa:aa:05\t5200\t-55\t[WPA2-EAP-CCMP][ESS]\tCorp\n"
        "aa:aa:aa:aa:aa:06\t2412\t-50\t[WPA2-PSK+SAE-CCMP][ESS]\tMixed\n"
        "aa:aa:aa:aa:aa:07\t2412\t-40\t[ESS]\t\n")


class FakeWpa:
    def __init__(self, ctrl_dir, ifname="wlan0", passwords=None, scan=SCAN, autoconnect=False):
        os.makedirs(ctrl_dir, exist_ok=True)
        self.path = os.path.join(ctrl_dir, ifname)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sock.bind(self.path)
        self.sock.settimeout(0.1)
        self.passwords = dict(passwords or {})
        self.scan = scan
        self.networks = {}
        self.next_id = 0
        self.attached = set()
        self.commands = []
        self.state = "DISCONNECTED"
        self.current = None
        self.running = True
        self.autoconnect = autoconnect
        self.user_disconnected = False
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def close(self):
        self.running = False
        self.thread.join(2)
        self.sock.close()
        try:
            os.unlink(self.path)
        except OSError:
            pass

    def event(self, text):
        for peer in list(self.attached):
            try:
                self.sock.sendto(f"<3>{text}".encode(), peer)
            except OSError:
                self.attached.discard(peer)

    def _serve(self):
        while self.running:
            try:
                data, peer = self.sock.recvfrom(65536)
            except socket.timeout:
                continue
            except OSError:
                return
            cmd = data.decode()
            self.commands.append(cmd)
            reply = self.handle(cmd, peer)
            if reply is not None:
                self.sock.sendto(reply.encode(), peer)

    def ssid_of(self, nid):
        return bytes.fromhex(self.networks[nid]["ssid"]).decode()

    def handle(self, cmd, peer):
        w = cmd.split(" ", 3)
        c = w[0]
        if c == "PING":
            return "PONG\n"
        if c == "ATTACH":
            self.attached.add(peer)
            return "OK\n"
        if c == "SCAN":
            threading.Timer(0.05, self.event, ["CTRL-EVENT-SCAN-RESULTS "]).start()
            return "OK\n"
        if c == "SCAN_RESULTS":
            return self.scan
        if c == "ADD_NETWORK":
            nid = self.next_id
            self.next_id += 1
            self.networks[nid] = {"disabled": True}
            return f"{nid}\n"
        if c == "SET_NETWORK":
            nid = int(w[1])
            if nid not in self.networks:
                return "FAIL\n"
            if w[2] == "bgscan":
                return "FAIL\n"   # like a build without bgscan modules
            self.networks[nid][w[2]] = w[3]
            return "OK\n"
        if c == "REMOVE_NETWORK":
            if w[1] == "all":
                self.networks.clear()
            else:
                self.networks.pop(int(w[1]), None)
                if self.current == int(w[1]):
                    self._disconnect()
            return "OK\n"
        if c == "ENABLE_NETWORK":
            self.networks[int(w[1])]["disabled"] = False
            if self.autoconnect and self.state == "DISCONNECTED" and not self.user_disconnected:
                threading.Timer(0.05, self._try_connect, [int(w[1]), True]).start()
            return "OK\n"
        if c == "SELECT_NETWORK":
            nid = int(w[1])
            if nid not in self.networks:
                return "FAIL\n"
            for k, n in self.networks.items():
                n["disabled"] = k != nid
            self.user_disconnected = False
            threading.Timer(0.05, self._try_connect, [nid]).start()
            return "OK\n"
        if c == "DISCONNECT":
            self.user_disconnected = True
            self._disconnect()
            return "OK\n"
        if c in ("REASSOCIATE", "RECONNECT", "AUTOSCAN"):
            return "OK\n"
        if c == "STATUS":
            out = f"wpa_state={self.state}\n"
            if self.state == "COMPLETED":
                out += f"bssid=aa:aa:aa:aa:aa:01\nssid={self.ssid_of(self.current)}\n"
            return out
        if c == "SIGNAL_POLL":
            return "RSSI=-48\nLINKSPEED=300\nFREQUENCY=2412\n"
        if c == "LIST_NETWORKS":
            out = "network id / ssid / bssid / flags\n"
            for k, n in self.networks.items():
                out += f"{k}\t{bytes.fromhex(n['ssid']).decode()}\tany\t\n"
            return out
        return "UNKNOWN COMMAND\n"

    def _disconnect(self):
        if self.state == "COMPLETED":
            self.event("CTRL-EVENT-DISCONNECTED bssid=aa:aa:aa:aa:aa:01 reason=3 "
                       "locally_generated=1")
        self.state, self.current = "DISCONNECTED", None

    def _try_connect(self, nid, auto=False):
        n = self.networks.get(nid)
        if n is None or (auto and self.state != "DISCONNECTED"):
            return
        ssid = self.ssid_of(nid)
        psk = n.get("psk", "")
        psk = psk[1:-1] if psk.startswith('"') else psk
        if n.get("key_mgmt") == "NONE" or self.passwords.get(ssid) == psk:
            self.state, self.current = "COMPLETED", nid
            self.event(f"CTRL-EVENT-CONNECTED - Connection to aa:aa:aa:aa:aa:01 completed "
                       f"[id={nid} id_str=]")
        elif auto:
            return
        else:
            self.state = "4WAY_HANDSHAKE"
            time.sleep(0.02)
            self.event("WPA: 4-Way Handshake failed - pre-shared key may be incorrect")
            self.event(f'CTRL-EVENT-SSID-TEMP-DISABLED id={nid} ssid="{ssid}" '
                       f"auth_failures=1 duration=10 reason=WRONG_KEY")
            self.state = "DISCONNECTED"
