"""One Wi-Fi interface: our own wpa_supplicant child process, the saved
networks handed to it (it picks among them by priority and signal: the
auto-connect), scans, and connect / disconnect / forget for the API.

Connect replies are deferred: the API request is answered when
wpa_supplicant reports CONNECTED, a wrong password, or after a timeout.
"""
import os
import subprocess
import sys

from . import wpa

CONNECT_TIMEOUT = 35.0
SCAN_TIMEOUT = 10.0
SCAN_MAX_AGE = 30.0

WRONG_PASSWORD = "Couldn't connect. Check the password and try again."
SAVED_PASSWORD_REFUSED = ("The saved password wasn't accepted: a new password is required.")


def log(*a):
    print("portals-netd:", *a, file=sys.stderr, flush=True)


class WifiDevice:
    """daemon gives: loop, store, cfg, changed(), wifi_connected(dev),
    wifi_disconnected(dev, user)."""

    def __init__(self, daemon, ifname, spawn=True):
        self.d = daemon
        self.ifname = ifname
        self.ctrl_dir = os.path.join(daemon.cfg.run_dir, "wpa")
        self.spawn = spawn
        self.proc = None
        self.pidfd = None
        self.ctrl = self.mon = None
        self.wpa_state = "STARTING"
        self.ssid = ""
        self.bssid = ""
        self.signal = 0
        self.scan_results = []
        self.scan_time = None
        self.scan_waiters = []
        self.scan_timer = None
        self.ids = {}            # ssid -> wpa network id
        self.pending = None      # a connect waiting for its outcome
        self.error = ""
        self.restarts = 0
        self.attach_timer = None
        self.user_disconnected = False

    # ----------------------------------------------------------- lifecycle ---
    def start(self):
        os.makedirs(self.ctrl_dir, mode=0o700, exist_ok=True)
        if self.spawn:
            exe = self.d.cfg.wpa_supplicant
            if not os.access(exe, os.X_OK):
                self.error = "wpa_supplicant is not installed"
                self.wpa_state = "UNAVAILABLE"
                return
            conf = os.path.join(self.d.cfg.run_dir, f"wpa-{self.ifname}.conf")
            with open(conf, "w") as f:
                f.write(f"ctrl_interface={self.ctrl_dir}\nupdate_config=0\n")
            argv = [exe, "-i", self.ifname, "-D", self.d.cfg.wpa_driver, "-c", conf]
            try:
                self.proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL,
                                             stdout=subprocess.DEVNULL, close_fds=True)
            except OSError as e:
                self.error = f"could not start wpa_supplicant: {e}"
                self.wpa_state = "UNAVAILABLE"
                return
            try:
                self.pidfd = os.pidfd_open(self.proc.pid)
                self.d.loop.add_reader(self.pidfd, self._exited)
            except (AttributeError, OSError):
                self.pidfd = None
        self._attach_tries = 0
        self._try_attach()

    def _try_attach(self):
        self.attach_timer = None
        path = os.path.join(self.ctrl_dir, self.ifname)
        try:
            self.ctrl = wpa.Control(path, self.ctrl_dir)
            self.mon = wpa.Control(path, self.ctrl_dir)
            self.mon.attach()
        except (OSError, wpa.WpaError):
            for c in (self.ctrl, self.mon):
                if c:
                    c.close()
            self.ctrl = self.mon = None
            self._attach_tries += 1
            if self._attach_tries < 100:
                self.attach_timer = self.d.loop.call_later(0.1, self._try_attach)
            else:
                self.error = "wpa_supplicant did not start"
                self.wpa_state = "UNAVAILABLE"
                self.d.changed()
            return
        self.error = ""
        self.d.loop.add_reader(self.mon, self._on_readable)
        try:
            self.ctrl.request("AUTOSCAN exponential:3:300")
            self.sync_networks()
            self.refresh_status()
            self.ctrl.request("SCAN")
        except wpa.WpaError as e:
            log(self.ifname, e)
        self.d.changed()

    def _exited(self):
        self.d.loop.remove_reader(self.pidfd)
        os.close(self.pidfd)
        self.pidfd = None
        rc = self.proc.wait() if self.proc else None
        log(f"wpa_supplicant on {self.ifname} exited ({rc})")
        self._close_ctrl()
        self.proc = None
        self.wpa_state = "STARTING"
        self._fail_pending("Wi-Fi stopped unexpectedly.")
        self.restarts += 1
        if self.restarts <= 5:
            self.d.loop.call_later(min(2 ** self.restarts, 30), self.start)
        else:
            self.error = "wpa_supplicant keeps stopping"
            self.wpa_state = "UNAVAILABLE"
        self.d.changed()

    def _close_ctrl(self):
        if self.mon:
            self.d.loop.remove_reader(self.mon)
        for c in (self.ctrl, self.mon):
            if c:
                c.close()
        self.ctrl = self.mon = None

    def stop(self):
        if self.attach_timer:
            self.attach_timer.cancel()
        self._fail_pending("Wi-Fi stopped.")
        if self.ctrl and not self.spawn:
            try:
                self.ctrl.request("REMOVE_NETWORK all")
            except (OSError, wpa.WpaError):
                pass
        self._close_ctrl()
        if self.pidfd is not None:
            self.d.loop.remove_reader(self.pidfd)
            os.close(self.pidfd)
            self.pidfd = None
        if self.proc:
            self.proc.terminate()
            try:
                self.proc.wait(3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
            self.proc = None

    # ------------------------------------------------------------ networks ---
    def sync_networks(self):
        """Hand every saved network to wpa_supplicant (it auto-connects)."""
        c = self.ctrl
        c.request("REMOVE_NETWORK all")
        self.ids = {}
        for conn in self.d.store.all():
            try:
                nid = c.add_network(conn)
            except wpa.WpaError as e:
                log(f"skipping saved network: {e}")
                continue
            self.ids[conn["ssid"]] = nid
            c.request(f"SET_NETWORK {nid} bgscan \"simple:30:-70:3600\"")  # roaming; optional
            if conn["autoconnect"] and not self.user_disconnected:
                c.request(f"ENABLE_NETWORK {nid}")

    def refresh_status(self):
        st = wpa.parse_kv(self.ctrl.request("STATUS"))
        self.wpa_state = st.get("wpa_state", "UNKNOWN")
        if self.wpa_state == "COMPLETED":
            self.ssid = wpa.decode_ssid(st.get("ssid", ""))
            self.bssid = st.get("bssid", "")
            sig = wpa.parse_kv(self.ctrl.request("SIGNAL_POLL"))
            try:
                self.signal = wpa.signal_percent(int(sig["RSSI"]))
            except (KeyError, ValueError):   # some drivers can't: use the scan's value
                self.signal = next((n["signal"] for n in self.scan_results
                                    if n["bssid"] == self.bssid), self.signal)
        else:
            self.ssid, self.bssid = "", ""
        return st

    # -------------------------------------------------------------- events ---
    def _on_readable(self):
        if not self.mon:
            return
        for raw in self.mon.read_events():
            self.handle_event(raw)

    def handle_event(self, raw):
        name, args, text = wpa.parse_event(raw)
        if name == "CTRL-EVENT-SCAN-RESULTS":
            self._load_scan()
        elif name == "CTRL-EVENT-SCAN-FAILED":
            self._scan_done()
        elif name == "CTRL-EVENT-CONNECTED":
            self.restarts = 0
            self._status_safe()
            p = self.pending
            if p and self.ssid == p["ssid"]:
                self._connect_ok()
            self.d.wifi_connected(self)
        elif name == "CTRL-EVENT-DISCONNECTED":
            was = self.ssid
            self._status_safe()
            if was and not self.ssid:
                self.d.wifi_disconnected(self, user=False)
        elif name == "CTRL-EVENT-SSID-TEMP-DISABLED" or wpa.WRONG_KEY.search(text):
            p = self.pending
            if p and (args.get("ssid") in (None, p["ssid"])) and wpa.WRONG_KEY.search(text):
                self._connect_failed(SAVED_PASSWORD_REFUSED if p["password"] is None
                                     else WRONG_PASSWORD, "wrong_password")
        elif name == "CTRL-EVENT-NETWORK-NOT-FOUND":
            p = self.pending
            if p:
                p["not_found"] = p.get("not_found", 0) + 1
                if p["not_found"] >= 3:
                    self._connect_failed(f"Couldn't find the network “{p['ssid']}”.",
                                         "not_found")
        elif name in ("CTRL-EVENT-TERMINATING",):
            self.wpa_state = "STARTING"
        elif name.startswith("CTRL-EVENT-STATE-CHANGE") or "State:" in text:
            self._status_safe()
        self.d.changed()

    def _status_safe(self):
        try:
            self.refresh_status()
        except (OSError, wpa.WpaError):
            pass

    # --------------------------------------------------------------- scans ---
    def _load_scan(self):
        try:
            self.scan_results = wpa.parse_scan_results(self.ctrl.request("SCAN_RESULTS"))
            self.scan_time = self.d.loop.clock()
        except (OSError, wpa.WpaError):
            pass
        self._scan_done()

    def _scan_done(self):
        if self.scan_timer:
            self.scan_timer.cancel()
            self.scan_timer = None
        waiters, self.scan_waiters = self.scan_waiters, []
        for w in waiters:
            w(self.networks())

    def scan(self, done, force=False):
        """done(networks) after a fresh scan (or the cached list when recent)."""
        if not self.ctrl:
            done([])
            return
        now = self.d.loop.clock()
        if not force and self.scan_time is not None and now - self.scan_time < SCAN_MAX_AGE:
            done(self.networks())
            return
        self.scan_waiters.append(done)
        try:
            r = self.ctrl.request("SCAN").strip()
        except (OSError, wpa.WpaError):
            r = "FAIL"
        if r not in ("OK", "FAIL-BUSY"):
            self._scan_done()
            return
        if not self.scan_timer:
            self.scan_timer = self.d.loop.call_later(SCAN_TIMEOUT, self._scan_done)

    def networks(self):
        saved = {c["ssid"] for c in self.d.store.all()}
        out = []
        for n in self.scan_results:
            n = dict(n, in_use=bool(self.ssid) and n["ssid"] == self.ssid
                     and self.wpa_state == "COMPLETED", saved=n["ssid"] in saved)
            if n["in_use"] and self.signal:
                n["signal"] = self.signal
            out.append(n)
        return sorted(out, key=lambda n: (not n["in_use"], -n["signal"], n["ssid"].casefold()))

    # ------------------------------------------------------------- actions ---
    def connect(self, ssid, password, hidden, reply):
        """reply(result dict) later. password None = use the saved one / open."""
        if not self.ctrl:
            reply({"ok": False, "error": self.error or "Wi-Fi isn't ready yet.",
                   "code": "unavailable"})
            return
        self._fail_pending("Cancelled by a new connection.")
        saved = self.d.store.get(ssid)
        if password is None and saved and self.ssid == ssid and self.wpa_state == "COMPLETED":
            reply({"ok": True, "ssid": ssid})   # already there (no new CONNECTED event comes)
            return
        seen = next((n for n in self.scan_results if n["ssid"] == ssid), None)
        sec_text = seen["security"] if seen else ""
        kind = wpa.store_security(sec_text) if seen else None
        if seen and kind is None:
            reply({"ok": False, "code": "unsupported", "error":
                   "This network needs a user name and certificate (WPA Enterprise), which "
                   "isn't supported here yet." if "802.1X" in sec_text else
                   "WEP networks aren't supported."})
            return
        if password is None:
            if saved:
                new = None
            elif kind in ("open", "owe") or (hidden and seen is None):
                new = {"ssid": ssid, "security": kind or "open", "psk": "", "hidden": hidden}
            else:
                reply({"ok": False, "code": "need_password",
                       "error": "This network needs a password: a password is required."})
                return
        else:
            from .store import valid_password
            if not valid_password(password):
                reply({"ok": False, "code": "bad_password",
                       "error": "The password must be 8 to 63 characters."})
                return
            new = {"ssid": ssid, "security": kind if kind in ("wpa",) else "wpa",
                   "psk": password, "hidden": hidden or (seen is None)}
        try:
            if new is not None:
                prio = max([c["priority"] for c in self.d.store.all()] + [0]) + 1
                new["priority"] = prio
                old = self.ids.pop(ssid, None)
                if old is not None:
                    self.ctrl.request(f"REMOVE_NETWORK {old}")
                nid = self.ctrl.add_network(new)
                self.ids[ssid] = nid
            else:
                nid = self.ids.get(ssid)
                if nid is None:
                    self.sync_networks()
                    nid = self.ids[ssid]
            self.user_disconnected = False
            self.ctrl.ok(f"SELECT_NETWORK {nid}")
        except (OSError, wpa.WpaError, KeyError) as e:
            self._resync()
            reply({"ok": False, "error": f"Couldn't connect: {e}", "code": "failed"})
            return
        self.pending = {"ssid": ssid, "password": password, "new": new, "reply": reply,
                        "timer": self.d.loop.call_later(CONNECT_TIMEOUT, self._timeout)}
        self.d.changed()

    def _timeout(self):
        if self.pending:
            self.pending["timer"] = None
            self._connect_failed(f"Couldn't connect to “{self.pending['ssid']}”.", "timeout")

    def _connect_ok(self):
        p, self.pending = self.pending, None
        if p["timer"]:
            p["timer"].cancel()
        if p["new"] is not None:
            n = p["new"]
            try:
                self.d.store.save(n["ssid"], n["security"], n.get("psk", ""), n["priority"],
                                  True, bool(n.get("hidden")))
            except (OSError, ValueError) as e:
                log("could not save network:", e)
        self._enable_all()
        p["reply"]({"ok": True, "ssid": p["ssid"]})

    def _connect_failed(self, message, code):
        p, self.pending = self.pending, None
        if p["timer"]:
            p["timer"].cancel()
        self._resync()
        p["reply"]({"ok": False, "error": message, "code": code})

    def _fail_pending(self, message):
        if self.pending:
            self._connect_failed(message, "cancelled")

    def _resync(self):
        """Back to exactly the saved networks (drops a failed new one)."""
        if not self.ctrl:
            return
        try:
            self.ctrl.request("DISCONNECT")
            self.sync_networks()
            if not self.user_disconnected:
                self.ctrl.request("REASSOCIATE")
        except (OSError, wpa.WpaError) as e:
            log(self.ifname, e)

    def _enable_all(self):
        for conn in self.d.store.all():
            nid = self.ids.get(conn["ssid"])
            if nid is not None and conn["autoconnect"]:
                try:
                    self.ctrl.request(f"ENABLE_NETWORK {nid}")
                except (OSError, wpa.WpaError):
                    pass

    def disconnect(self):
        if self.ctrl:
            self._fail_pending("Disconnected.")
            self.user_disconnected = True
            self.d.wifi_disconnected(self, user=True)
            self.ctrl.request("DISCONNECT")
            self._status_safe()

    def forget(self, ssid):
        found = self.d.store.forget(ssid)
        nid = self.ids.pop(ssid, None)
        if nid is not None and self.ctrl:
            if self.ssid == ssid:
                self.d.wifi_disconnected(self, user=True)
            self.ctrl.request(f"REMOVE_NETWORK {nid}")
            self._status_safe()
        return found or nid is not None

    def status(self):
        return {"wpa_state": self.wpa_state, "ssid": self.ssid, "bssid": self.bssid,
                "signal": self.signal if self.ssid else 0,
                "security": next((n["security"] for n in self.scan_results
                                  if n["ssid"] == self.ssid), "") if self.ssid else "",
                "connecting": self.pending["ssid"] if self.pending else "",
                "error": self.error}
