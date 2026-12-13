"""portals-bluetooth: the Portals Bluetooth service (root).

    controller  the kernel's management API (mgmt.py): power, discovery,
                pairing, keys, connections; one adapter (the first)
    bonds       store.py, root-only; BlueZ's bonds are imported once
    LE HID      hogp.py: GATT over ATT -> /dev/uhid, one thread per device;
                bonded devices reconnect by themselves (kernel auto-connect)
    classic HID classic.py: SDP once, then L2CAP 17/19 -> the kernel's HIDP
    radio       rfkill (portals.net.rfkill), Airplane mode as portals-netd sees it
    API         /run/portals/bt.sock (api.py): `portals bt`, Settings, Quick Settings

While BlueZ's bluetoothd runs, nothing is changed: the daemon only reports.
"""
import os
import signal
import socket
import sys
import threading

from ..net import rfkill
from ..net.loop import Loop
from . import api, bluez, classic, devclass, hogp, mgmt, sockets, store
from .config import CONFIG, Config

SEEN_FOR = 180.0          # seconds a found (unpaired) device stays listed
INCOMING_WAIT = 10.0      # seconds between a device's HID control and interrupt channels
MAX_FAILURES = 3          # HID connections that fail in a row before auto-connect stops

PAIR_ERRORS = {
    0x05: "Pairing failed. Check the code and try again.",
    0x04: "The device didn't answer. Make sure it's turned on and ready to pair.",
    0x08: "The device didn't answer. Make sure it's turned on and ready to pair.",
    0x0B: "The device refused to pair.", 0x10: "Pairing was cancelled.",
    0x0F: "Bluetooth is turned off.", 0x0A: "Bluetooth is busy. Try again in a moment.",
    0x12: "Bluetooth is turned off by a radio switch.",
}
SETTING_COMMANDS = {mgmt.SET_POWERED, mgmt.SET_DISCOVERABLE, mgmt.SET_CONNECTABLE,
                    mgmt.SET_BONDABLE, mgmt.SET_SSP, mgmt.SET_LE, mgmt.SET_SECURE_CONN}
AGENT_COMMANDS = {
    "confirm": (mgmt.USER_CONFIRM_REPLY, mgmt.USER_CONFIRM_NEG_REPLY),
    "passkey": (mgmt.USER_PASSKEY_REPLY, mgmt.USER_PASSKEY_NEG_REPLY),
    "pin": (mgmt.PIN_CODE_REPLY, mgmt.PIN_CODE_NEG_REPLY),
}


def log(*a):
    print("portals-bluetooth:", *a, file=sys.stderr, flush=True)


def process_running(name, proc="/proc"):
    try:
        pids = [p for p in os.listdir(proc) if p.isdigit()]
    except OSError:
        return False
    for p in pids:
        try:
            with open(os.path.join(proc, p, "comm")) as f:
                if f.read().strip() == name:
                    return True
        except OSError:
            continue
    return False


def sd_notify(text):
    path = os.environ.get("NOTIFY_SOCKET")
    if not path:
        return
    if path.startswith("@"):
        path = "\0" + path[1:]
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM | socket.SOCK_CLOEXEC)
    try:
        s.sendto(text.encode(), path)
    except OSError:
        pass
    finally:
        s.close()


def full_uuid(u):
    return f"0000{u}-0000-1000-8000-00805f9b34fb" if len(u) == 4 else u


def computer_name(machine_info="/etc/machine-info"):
    try:
        with open(machine_info) as f:
            for line in f:
                if line.startswith("PRETTY_HOSTNAME="):
                    name = line.split("=", 1)[1].strip().strip("\"'")
                    if name:
                        return name
    except OSError:
        pass
    return socket.gethostname()


def key_lists(bonds):
    """Stored bonds -> (link keys, LTKs, IRKs) the kernel will accept (one bad
    key would make it refuse the whole list)."""
    def hex32(k):
        return isinstance(k, str) and len(k) == 32 and all(c in "0123456789abcdefABCDEF"
                                                           for c in k)

    def le_ok(addr, atype):
        return atype == 1 or (atype == 2 and int(addr[:2], 16) & 0xC0 == 0xC0)
    lks, ltks, irks = [], [], []
    for addr, b in sorted(bonds.items()):
        lk = b.get("link_key")
        if lk and hex32(lk.get("key")) and 0 <= lk.get("type", 99) <= 8:
            lks.append(dict(lk, address=addr))
        for k in b.get("ltks") or []:
            if hex32(k.get("key")) and le_ok(addr, k.get("atype")) and 0 <= k.get("type", 9) <= 4:
                ltks.append(dict(k, address=addr))
        irk = b.get("irk")
        if irk and hex32(irk.get("key")) and le_ok(addr, irk.get("atype")):
            irks.append(dict(irk, address=addr))
    return lks, ltks, irks


class Device:
    def __init__(self, address, atype):
        self.address, self.atype = address, atype
        self.name, self.cls, self.appearance, self.uuids = "", 0, 0, []
        self.rssi = self.seen = None
        self.legacy = False
        self.bond = None          # the stored info dict once paired
        self.connected = False
        self.hid_state = ""       # "" | "connecting" | "connected"
        self.failures = 0         # HID connections in a row that failed

    @property
    def paired(self):
        return self.bond is not None

    @property
    def hid(self):
        return (self.bond or {}).get("hid")

    def update(self, eir):
        self.name = eir.get("name") or self.name
        self.cls = eir.get("class") or self.cls
        self.appearance = eir.get("appearance") or self.appearance
        for u in eir.get("uuids", []):
            if u not in self.uuids:
                self.uuids.append(u)

    def status(self):
        icon = devclass.icon(self.cls, self.appearance)
        return {"address": self.address, "type": mgmt.ADDR_TYPES.get(self.atype, "?"),
                "name": self.name, "icon": icon, "kind": devclass.KINDS.get(icon, ""),
                "class": self.cls, "appearance": self.appearance, "paired": self.paired,
                "connected": self.connected, "hid": self.hid, "hid_state": self.hid_state,
                "rssi": self.rssi, "legacy": self.legacy}


class Adapter:
    def __init__(self, index, info):
        self.index = index
        self.address = info["address"]
        self.name = info["name"]
        self.supported = info["supported"]
        self.settings = info["settings"]
        self.discovering = False

    def has(self, bit):
        return bool(self.settings & bit)


class Daemon:
    def __init__(self, cfg, loop=None, kernel=None):
        self.cfg = cfg
        self.loop = loop or Loop()
        self.kernel = kernel or sockets.Kernel(cfg.uhid_dev)
        self.store = store.Store(cfg.state_dir)
        self.policy = api.Policy(cfg.list("allow_groups"))
        self.managing, self.reason = False, ""
        self.mgmt = self.server = self.rf = None
        self.adapter = None
        self.prefs = {}
        self.devices = {}         # address -> Device
        self.alias = {}           # resolvable private address -> identity address
        self.sessions = {}        # address -> hogp.Session
        self.pairing = {}         # address -> {"client", "reply"}
        self.asking = {}          # address -> {"kind", "atype", "timer", "client"}
        self.scans = []           # pending scan replies
        self.scan_until = 0.0
        self.listeners = []
        self.incoming = {}        # address -> (control socket, timer)
        self._change_timer = None

    # ------------------------------------------------------------ start/stop ---
    def start(self):
        store.private_dir(self.cfg.state_dir)
        self.server = api.Server(self.loop, self.cfg.socket, self._handle, self.policy)
        try:
            self.rf = rfkill.Watch(self.cfg.rfkill_dev)
            self.loop.add_reader(self.rf, self._on_rfkill)
        except OSError:
            self.rf = None
        if self.cfg.flag("bluetoothd_check") and process_running("bluetoothd"):
            self.reason = "BlueZ (bluetoothd) is running"
            log("bluetoothd is running: status only (portals bt use portals)")
            self.loop.call_later(3, self._recheck)      # it may be stopping
        else:
            self._take_over()
        sd_notify("READY=1\nSTATUS=" + ("managing" if self.managing else self.reason))

    def _recheck(self):
        if not self.managing and not process_running("bluetoothd"):
            log("bluetoothd stopped: taking over")
            self._take_over()
        elif not self.managing:
            self.loop.call_later(30, self._recheck)

    def _take_over(self):
        try:
            self.mgmt = mgmt.Mgmt(self.kernel.open_mgmt(), self._event)
        except OSError as e:
            self.reason = f"no Bluetooth in the kernel ({e.strerror or e})"
            log(self.reason)
            return
        self.managing, self.reason = True, ""
        self.loop.add_reader(self.mgmt, self.mgmt.read)
        for psm in (classic.PSM_HID_CONTROL, classic.PSM_HID_INTERRUPT):
            try:
                s = self.kernel.l2cap_listen(psm)
            except OSError as e:
                log(f"can't listen for classic HID (PSM {psm}): {e.strerror or e}")
                continue
            self.listeners.append(s)
            self.loop.add_reader(s, lambda s=s, psm=psm: self._accept(s, psm))
        self._find_adapter()
        self.changed()

    def stop(self):
        for sess in list(self.sessions.values()):
            sess.stop()
        for s in self.listeners:
            self.loop.remove_reader(s)
            s.close()
        for ctrl, timer in self.incoming.values():
            timer.cancel()
            ctrl.close()
        if self.server:
            self.server.close()
        if self.mgmt:
            self.loop.remove_reader(self.mgmt)
            self.mgmt.close()
        if self.rf:
            self.loop.remove_reader(self.rf)
            self.rf.close()

    # ------------------------------------------------------------- adapter ---
    def _send(self, op, params=b"", cb=None):
        if not self.adapter:
            if cb:
                cb(0x11, b"")
            return

        a = self.adapter

        def done(status, data):
            # The kernel tells other sockets with New Settings; we get the reply.
            if status == 0 and op in SETTING_COMMANDS and len(data) >= 4 and self.adapter is a:
                a.settings = int.from_bytes(data[:4], "little")
                self.changed()
            if cb:
                cb(status, data)
            elif status:
                log(f"command 0x{op:04x} failed: {mgmt.STATUS.get(status, status)}")
        self.mgmt.send(op, a.index, params, done)

    def _find_adapter(self):
        def got(status, data):
            if status == 0 and not self.adapter:
                for index in mgmt.parse_index_list(data):
                    self._init_adapter(index)
                    break
        self.mgmt.send(mgmt.READ_INDEX_LIST, mgmt.INDEX_NONE, b"", got)

    def _init_adapter(self, index):
        def got(status, data):
            if status or self.adapter:
                return
            self.adapter = a = Adapter(index, mgmt.parse_info(data))
            log(f"adapter hci{index} {a.address}")
            self._load_bonds()
            self._configure()
            self.changed()
        self.mgmt.send(mgmt.READ_INFO, index, b"", got)

    def _load_bonds(self):
        a, cfg = self.adapter, self.cfg
        self.prefs = self.store.settings(a.address)
        if cfg.flag("import_bluez") and self.store.stamp(a.address, "bluez-imported"):
            got = bluez.import_bonds(self.store, a.address, cfg.bluez_dir)
            if got:
                log(f"took over {len(got)} device(s) paired with BlueZ")
        self.devices, self.alias = {}, {}
        for addr, info in self.store.devices(a.address).items():
            d = Device(addr, info.get("atype", 0))
            d.bond = info
            d.name = info.get("name", "")
            d.cls, d.appearance = info.get("class", 0), info.get("appearance", 0)
            d.uuids = list(info.get("uuids", []))
            self.devices[addr] = d

    def _configure(self):
        a = self.adapter
        sup = a.supported
        if sup & mgmt.S_SSP:
            self._send(mgmt.SET_SSP, mgmt.u8(1))
        if sup & mgmt.S_LE:
            self._send(mgmt.SET_LE, mgmt.u8(1))
        if sup & mgmt.S_SECURE_CONN:
            self._send(mgmt.SET_SECURE_CONN, mgmt.u8(1))
        self._send(mgmt.SET_BONDABLE, mgmt.u8(1))
        self._send(mgmt.SET_CONNECTABLE, mgmt.u8(1))
        self._send(mgmt.SET_IO_CAPABILITY, mgmt.u8(mgmt.IO_KEYBOARD_DISPLAY))
        name = self.cfg.name or computer_name()
        if name != a.name:
            def named(status, _data):
                if status == 0 and self.adapter is a:
                    a.name = name
            self._send(mgmt.SET_LOCAL_NAME, mgmt.set_local_name(name, name[:10]), named)
        if sup & mgmt.S_BREDR:
            self._send(mgmt.SET_DEV_CLASS, bytes([0x01, 0x04]))    # computer, desktop
        lks, ltks, irks = key_lists({d.address: d.bond for d in self.devices.values()
                                     if d.bond})
        self._send(mgmt.LOAD_IRKS, mgmt.load_irks(irks))
        self._send(mgmt.LOAD_LINK_KEYS, mgmt.load_link_keys(lks))
        self._send(mgmt.LOAD_LONG_TERM_KEYS, mgmt.load_ltks(ltks))
        for d in self.devices.values():
            self._auto_connect(d)
        self._apply_power(at_start=True)

    def _auto_connect(self, d):
        """Let a paired HID device come back by itself."""
        if d.hid == "le" and d.atype:
            self._send(mgmt.ADD_DEVICE, mgmt.add_device(d.address, d.atype,
                                                        mgmt.ACTION_AUTO_CONNECT))
        elif d.hid == "classic":
            self._send(mgmt.ADD_DEVICE, mgmt.add_device(d.address, 0, mgmt.ACTION_ALLOW))

    @property
    def powered(self):
        return bool(self.adapter and self.adapter.has(mgmt.S_POWERED))

    # --------------------------------------------------------------- radio ---
    def radio(self):
        switches = rfkill.read_switches(self.cfg.rfkill_sys)
        bt = [s for s in switches if s["type"] == "bluetooth"]
        return {"soft": any(s["soft"] for s in bt), "hard": any(s["hard"] for s in bt),
                "airplane": rfkill.summary(switches)["airplane"]}

    def _on_rfkill(self):
        self.rf.drain()
        self._apply_power()
        self.changed()

    def _apply_power(self, at_start=False):
        """On when wanted and no radio switch is off (the kernel turns the
        adapter off itself when a switch goes off); off at start when the
        user turned it off last time."""
        if not self.adapter:
            return
        r = self.radio()
        want = self.prefs.get("powered", self.cfg.flag("auto_enable"))
        if want and not (r["soft"] or r["hard"]) and not self.powered:
            self._send(mgmt.SET_POWERED, mgmt.u8(1))
        elif at_start and not want and self.powered:
            self._send(mgmt.SET_POWERED, mgmt.u8(0))

    # -------------------------------------------------------------- events ---
    def _device(self, addr, atype=0, create=True):
        addr = self.alias.get(addr, addr)
        d = self.devices.get(addr)
        if d is None and create:
            d = self.devices[addr] = Device(addr, atype)
        elif d is not None and not d.paired and d.atype == 0 and atype:
            pass                  # seen over BR/EDR too: pair over BR/EDR
        elif d is not None and not d.paired:
            d.atype = atype
        return d

    def _event(self, code, index, ev):
        if code == mgmt.EV_INDEX_ADDED:
            if not self.adapter:
                self._init_adapter(index)
            return
        if not self.adapter or index != self.adapter.index:
            return
        if code == mgmt.EV_INDEX_REMOVED:
            log(f"adapter hci{index} is gone")
            for s in list(self.sessions.values()):
                s.stop()
            self.adapter, self.devices = None, {}
            self._find_adapter()
        elif code == mgmt.EV_NEW_SETTINGS:
            self.adapter.settings = ev["settings"]
            if not self.powered:
                for d in self.devices.values():
                    d.connected = False
                    d.hid_state = "" if d.address not in self.sessions else d.hid_state
        elif code == mgmt.EV_LOCAL_NAME_CHANGED:
            self.adapter.name = ev["name"]
        elif code == mgmt.EV_DISCOVERING:
            self.adapter.discovering = ev["discovering"]
            if not ev["discovering"] and self.loop.clock() < self.scan_until - 1:
                self.loop.call_later(0.2, self._discover)
        elif code == mgmt.EV_DEVICE_FOUND:
            self._found(ev)
        elif code == mgmt.EV_DEVICE_CONNECTED:
            d = self._device(ev["address"], ev["atype"])
            d.update(ev["eir"])
            d.connected = True
            if d.hid == "le" and ev["atype"]:
                self._start_hogp(d)
        elif code in (mgmt.EV_DEVICE_DISCONNECTED, mgmt.EV_CONNECT_FAILED):
            d = self._device(ev["address"], create=False)
            if d and code == mgmt.EV_DEVICE_DISCONNECTED:
                d.connected = False
                if d.address not in self.sessions:
                    d.hid_state = ""
        elif code in (mgmt.EV_NEW_LINK_KEY, mgmt.EV_NEW_LONG_TERM_KEY, mgmt.EV_NEW_IRK):
            self._new_key(code, ev)
        elif code == mgmt.EV_DEVICE_UNPAIRED:
            d = self._device(ev["address"], create=False)
            if d and d.paired:
                self._forget(d)
        elif code == mgmt.EV_USER_CONFIRM_REQUEST:
            self._agent("confirm", ev)
        elif code == mgmt.EV_USER_PASSKEY_REQUEST:
            self._agent("passkey", ev)
        elif code == mgmt.EV_PIN_CODE_REQUEST:
            self._agent("pin", ev)
        elif code == mgmt.EV_PASSKEY_NOTIFY:
            self._agent("display", ev)
        elif code == mgmt.EV_AUTH_FAILED:
            log(f"{ev['address']}: authentication failed "
                f"({mgmt.STATUS.get(ev['reason'], ev['reason'])})")
        else:
            return
        self.changed()

    def _found(self, ev):
        d = self._device(ev["address"], ev["atype"])
        d.update(ev["eir"])
        d.rssi, d.seen = ev["rssi"], self.loop.clock()
        d.legacy = bool(ev["flags"] & mgmt.FOUND_LEGACY_PAIRING)
        if ev["flags"] & mgmt.FOUND_CONFIRM_NAME:
            self._send(mgmt.CONFIRM_NAME, mgmt.confirm_name(d.address, ev["atype"], bool(d.name)))

    def _new_key(self, code, ev):
        if code == mgmt.EV_NEW_IRK and ev["rpa"] != ev["address"]:
            self.alias[ev["rpa"]] = ev["address"]
            d = self.devices.pop(ev["rpa"], None)
            if d and ev["address"] not in self.devices:
                d.address, d.atype = ev["address"], ev["atype"]
                self.devices[d.address] = d
            for table in (self.pairing, self.asking):
                if ev["rpa"] in table:
                    table[ev["address"]] = table.pop(ev["rpa"])
        if not ev["store"]:
            return
        d = self._device(ev["address"], ev["atype"])
        b = self._bond(d)
        if code == mgmt.EV_NEW_LINK_KEY:
            b["link_key"] = ev["key"]
        elif code == mgmt.EV_NEW_LONG_TERM_KEY:
            k = dict(ev["key"], atype=ev["atype"])
            b["ltks"] = [x for x in b.get("ltks", []) if x["central"] != k["central"]] + [k]
        else:
            b["irk"] = {"atype": ev["atype"], "key": ev["key"]}
        self._save(d)

    def _bond(self, d):
        if d.bond is None:
            d.bond = {"address": d.address, "atype": d.atype, "ltks": []}
        return d.bond

    def _save(self, d):
        b = self._bond(d)
        b.update(address=d.address, atype=d.atype, name=d.name, appearance=d.appearance,
                 uuids=[full_uuid(u) for u in d.uuids])
        b["class"] = d.cls
        try:
            self.store.save(self.adapter.address, b)
        except OSError as e:
            log(f"can't save {d.address}: {e}")

    def _forget(self, d):
        s = self.sessions.pop(d.address, None)
        if s:
            s.stop()
        self.store.remove(self.adapter.address, d.address)
        d.bond = None
        d.hid_state = ""
        if d.seen is None or self.loop.clock() - d.seen > SEEN_FOR:
            self.devices.pop(d.address, None)

    # -------------------------------------------------------------- pairing ---
    def _agent(self, kind, ev):
        d = self._device(ev["address"], ev["atype"])
        addr, atype = d.address, ev["atype"]
        p = self.pairing.get(addr)
        if kind == "confirm" and ev["confirm_hint"] and p:      # "just works", we asked
            self._send(mgmt.USER_CONFIRM_REPLY, mgmt.address(addr, atype))
            return
        if kind == "pin" and p and devclass.pin_0000(d.cls) and not p.get("pin_tried"):
            p["pin_tried"] = True
            self._send(mgmt.PIN_CODE_REPLY, mgmt.pin_code_reply(addr, atype, "0000"))
            return
        client = p["client"] if p and not p["client"].closed else None
        client = client or next((c for c in self.server.clients.values()
                                 if getattr(c, "agent", False) and not c.closed), None)
        msg = {"event": "pair.request", "address": addr, "name": d.name or addr, "kind": kind,
               "icon": devclass.icon(d.cls, d.appearance)}
        if "passkey" in ev:
            msg["passkey"] = ev["passkey"]
        if kind == "confirm":
            msg["just_works"] = bool(ev["confirm_hint"])
        if kind == "display":
            if client:
                self.server.send(client, dict(msg, entered=ev.get("entered", 0)))
            return
        if client is None:
            log(f"{addr}: pairing request ({kind}) with nobody to ask: refused")
            self._send(AGENT_COMMANDS[kind][1], mgmt.address(addr, atype))
            return
        old = self.asking.pop(addr, None)
        if old:
            old["timer"].cancel()
        secs = self.cfg.int("confirm_timeout")
        self.asking[addr] = {"kind": kind, "atype": atype, "client": client,
                             "timer": self.loop.call_later(secs, lambda: self._no_answer(addr))}
        self.server.send(client, dict(msg, timeout=secs))

    def _no_answer(self, addr):
        a = self.asking.pop(addr, None)
        if a:
            self._send(AGENT_COMMANDS[a["kind"]][1], mgmt.address(addr, a["atype"]))
            self.server.send(a["client"], {"event": "pair.timeout", "address": addr})

    def _pair_reply(self, req, reply):
        addr = self.alias.get(req["address"], req["address"])
        a = self.asking.pop(addr, None)
        if not a:
            reply({"ok": False, "error": "Nothing is waiting for an answer.", "code": "not_found"})
            return
        a["timer"].cancel()
        ok_cmd, neg_cmd = AGENT_COMMANDS[a["kind"]]
        target = mgmt.address(addr, a["atype"])
        accept = bool(req.get("accept"))
        if accept and a["kind"] == "passkey":
            pk = req.get("passkey")
            if not isinstance(pk, int) or not 0 <= pk <= 999999:
                accept = False
            else:
                target = mgmt.passkey_reply(addr, a["atype"], pk)
        elif accept and a["kind"] == "pin":
            pin = req.get("pin")
            if not isinstance(pin, str) or not 1 <= len(pin.encode()) <= 16:
                accept = False
            else:
                target = mgmt.pin_code_reply(addr, a["atype"], pin)
        if accept:
            self._send(ok_cmd, target)
        else:
            self._send(neg_cmd, mgmt.address(addr, a["atype"]))
        reply({"ok": True})

    def _pair(self, client, d, reply):
        if d.paired:
            reply({"ok": True, "already": True})
            return
        if self.pairing:
            reply({"ok": False, "code": "busy",
                   "error": "Another device is being paired. Try again in a moment."})
            return
        addr = d.address
        self.pairing[addr] = {"client": client, "reply": reply}
        self._send(mgmt.PAIR_DEVICE, mgmt.pair_device(addr, d.atype),
                   lambda status, _data: self._paired(addr, status))

    def _paired(self, addr, status):
        addr = self.alias.get(addr, addr)
        p = self.pairing.pop(addr, None)
        a = self.asking.pop(addr, None)
        if a:
            a["timer"].cancel()
        d = self.devices.get(addr)
        ok = status in (mgmt.SUCCESS, mgmt.ALREADY_PAIRED) and d is not None
        if ok:
            self._save(d)
            log(f"paired {addr} ({d.name})")
            self._after_pair(d)
        else:
            log(f"pairing {addr} failed: {mgmt.STATUS.get(status, status)}")
        if p:
            p["reply"]({"ok": True} if ok else
                       {"ok": False, "code": "pair_failed",
                        "error": PAIR_ERRORS.get(status, "Couldn't pair: " +
                                                 mgmt.STATUS.get(status, str(status)))})
        self.changed()

    def _after_pair(self, d):
        if d.atype:
            self._start_hogp(d)             # finds out whether it is a HID device
        elif not devclass.is_audio(d.cls):
            self._classic(d)

    # ------------------------------------------------------------------ HID ---
    def _start_hogp(self, d, reply=None):
        addr, atype = d.address, d.atype
        if addr in self.sessions:
            if reply:
                reply({"ok": True})
            return

        def report(kind, detail):
            self.loop.call_soon_threadsafe(lambda: self._hogp_report(addr, sess, kind, detail))
        sess = hogp.Session(lambda: self.kernel.att_connect(addr, atype), self.kernel.open_uhid,
                            d.name or addr, self.adapter.address.lower(), addr.lower(), report)
        sess.replies = [reply] if reply else []
        self.sessions[addr] = sess
        d.hid_state = "connecting"
        threading.Thread(target=sess.run, name=f"hogp {addr}", daemon=True).start()
        self.changed()

    def _hogp_report(self, addr, sess, kind, detail):
        d = self.devices.get(addr)
        replies, sess.replies = sess.replies, []
        if kind == "ready":
            log(f"{addr}: HID ready ({detail['services']} HID service(s))")
            sess.ready = True
            if d:
                d.hid_state = "connected"
                d.failures = 0
                if d.paired and d.hid != "le":
                    self._bond(d)["hid"] = "le"
                    self._save(d)
                    self._auto_connect(d)
            msg = {"ok": True}
        elif kind == "not-hid":
            msg = {"ok": False, "code": "not_supported",
                   "error": "This kind of device can't be connected yet."}
            sess.stop()
        else:
            if self.sessions.get(addr) is sess:
                del self.sessions[addr]
                if d:
                    d.hid_state = ""
            if detail:
                log(f"{addr}: HID ended: {detail}")
            if d and detail and not getattr(sess, "ready", False):
                d.failures += 1
                if d.failures == MAX_FAILURES and d.atype:
                    # e.g. the device forgot us: stop reconnecting until asked
                    log(f"{addr}: giving up reconnecting; connect or pair it again")
                    self._send(mgmt.REMOVE_DEVICE, mgmt.address(addr, d.atype))
            msg = {"ok": False, "code": "connect_failed",
                   "error": f"Couldn't connect: {detail or 'the device went away'}"}
        for r in replies:
            r(msg)
        self.changed()

    def _spawn(self, fn, done):
        def run():
            try:
                result, err = fn(), None
            except Exception as e:      # reported to done()
                result, err = None, e
            self.loop.call_soon_threadsafe(lambda: done(result, err))
        threading.Thread(target=run, daemon=True).start()

    def _classic(self, d, reply=None):
        """SDP (once), then the HID control and interrupt channels -> HIDP."""
        addr, name, k = d.address, d.name or d.address, self.kernel
        known = (d.bond or {}).get("hid_info")

        def work():
            info, sdp = known, None
            if not info:
                s = k.l2cap_connect(addr, classic.PSM_SDP)
                try:
                    hid = classic.query(s, classic.UUID_HID)
                    try:
                        did = classic.query(s, classic.UUID_DEVICE_ID)
                    except (classic.SdpError, OSError):
                        did = []
                finally:
                    s.close()
                info = classic.hid_info([r for r, _ in hid], [r for r, _ in did])
                if not info:
                    return None, None
                sdp = {f"0x{r.get(0, 0x10000 + i):08x}": raw.hex().upper()
                       for i, (r, raw) in enumerate(hid + did)}
            ctrl = k.l2cap_connect(addr, classic.PSM_HID_CONTROL)
            try:
                intr = k.l2cap_connect(addr, classic.PSM_HID_INTERRUPT)
                try:
                    k.hidp_add(ctrl, intr, info, name)
                finally:
                    intr.close()
            finally:
                ctrl.close()
            return info, sdp

        def done(result, err):
            d.hid_state = "connected" if result and result[0] and not err else ""
            if err:
                msg = {"ok": False, "code": "connect_failed",
                       "error": f"Couldn't connect: {getattr(err, 'strerror', None) or err}"}
            elif not result or not result[0]:
                msg = {"ok": False, "code": "not_supported",
                       "error": "This kind of device can't be connected yet."}
            else:
                msg = {"ok": True}
                if d.paired and (d.hid != "classic" or result[1]):
                    b = self._bond(d)
                    b.update(hid="classic", hid_info=result[0])
                    if result[1]:
                        b["sdp"] = result[1]
                    self._save(d)
                    self._auto_connect(d)
            if err:
                log(f"{addr}: classic HID: {err}")
            if reply:
                reply(msg)
            self.changed()
        d.hid_state = "connecting"
        self._spawn(work, done)

    def _accept(self, lsock, psm):
        """A paired classic HID device connects to us (it was switched on)."""
        try:
            s, addr = self.kernel.accept(lsock)
        except OSError:
            return
        d = self.devices.get(addr)
        info = (d.bond or {}).get("hid_info") if d else None
        if not info:
            s.close()
            return
        old = self.incoming.pop(addr, None)
        if old:
            old[1].cancel()
            old[0].close()
        if psm == classic.PSM_HID_CONTROL:
            self.incoming[addr] = (s, self.loop.call_later(INCOMING_WAIT,
                                                           lambda: self._drop_incoming(addr)))
            return
        if not old:
            s.close()
            return
        try:
            self.kernel.hidp_add(old[0], s, info, d.name or addr)
            d.hid_state = "connected"
        except OSError as e:
            log(f"{addr}: HIDP: {e.strerror or e}")
        finally:
            old[0].close()
            s.close()
        self.changed()

    def _drop_incoming(self, addr):
        old = self.incoming.pop(addr, None)
        if old:
            old[0].close()

    # ------------------------------------------------------------ discovery ---
    def _discover(self):
        a = self.adapter
        if not a or a.discovering or not self.powered or self.loop.clock() >= self.scan_until:
            return
        kinds = (mgmt.SCAN_BREDR if a.has(mgmt.S_BREDR) else 0) | \
            (mgmt.SCAN_LE if a.has(mgmt.S_LE) else 0)
        self._send(mgmt.START_DISCOVERY, bytes([kinds or mgmt.SCAN_LE]),
                   lambda st, _d: None if st in (0, mgmt.BUSY) else log(
                       f"discovery: {mgmt.STATUS.get(st, st)}"))

    def _scan(self, seconds, reply):
        now = self.loop.clock()
        for addr, d in list(self.devices.items()):
            if not d.paired and not d.connected and d.seen and now - d.seen > SEEN_FOR:
                del self.devices[addr]
        self.scan_until = max(self.scan_until, now + seconds)
        self._discover()

        def finish():
            self.scans.remove(entry)
            found = [d.status() for d in self.devices.values()
                     if not d.paired and d.seen is not None and d.seen >= now]
            reply({"ok": True, "devices": sorted(found, key=lambda x: -(x["rssi"] or -127))})
            if not self.scans and self.adapter and self.adapter.discovering:
                self.scan_until = 0.0
                kinds = bytes([(mgmt.SCAN_BREDR if self.adapter.has(mgmt.S_BREDR) else 0) |
                               (mgmt.SCAN_LE if self.adapter.has(mgmt.S_LE) else 0)])
                self._send(mgmt.STOP_DISCOVERY, kinds, lambda st, _d: None)
        entry = self.loop.call_later(seconds, finish)
        self.scans.append(entry)

    # --------------------------------------------------------------- status ---
    def status(self):
        a = self.adapter
        now = self.loop.clock()
        devs = [d.status() for d in self.devices.values()
                if d.paired or d.connected or (d.seen is not None and now - d.seen < SEEN_FOR)]
        devs.sort(key=lambda x: (not x["paired"], (x["name"] or "~").lower(), x["address"]))
        r = self.radio()
        out = {"version": 1, "managing": self.managing, "reason": self.reason,
               "adapter": None, "powered": self.powered,
               "rfkill": {"soft": r["soft"], "hard": r["hard"]}, "airplane": r["airplane"],
               "devices": devs}
        if a:
            out["adapter"] = {"index": a.index, "address": a.address, "name": a.name,
                              "powered": self.powered, "discovering": a.discovering,
                              "discoverable": a.has(mgmt.S_DISCOVERABLE),
                              "settings": mgmt.settings_names(a.settings)}
        return out

    def changed(self):
        if self._change_timer is None and self.server:
            self._change_timer = self.loop.call_later(0.2, self._send_changes)

    def _send_changes(self):
        self._change_timer = None
        if any(c.watching for c in self.server.clients.values()):
            self.server.broadcast(dict(self.status(), event="status"))

    # ------------------------------------------------------------------ api ---
    def _handle(self, client, req, reply):
        cmd = req["cmd"]
        if cmd in ("status", "watch", "agent"):
            if cmd == "agent":
                client.agent = True
            reply(dict(self.status(), ok=True))
            return
        if cmd == "ping":
            reply({"ok": True})
            return
        if cmd == "devices":
            reply({"ok": True, "devices": self.status()["devices"]})
            return
        if not self.managing:
            reply({"ok": False, "code": "not_managing",
                   "error": "BlueZ manages Bluetooth on this computer "
                            "(switch with: sudo portals bt use portals)."})
            return
        if not self.adapter:
            reply({"ok": False, "code": "no_adapter", "error": "There is no Bluetooth adapter."})
            return
        if cmd == "power":
            return self._power(bool(req.get("on")), reply)
        if not self.powered:
            reply({"ok": False, "code": "off", "error": "Bluetooth is turned off."})
            return
        if cmd == "discoverable":
            on = bool(req.get("on"))
            secs = self.cfg.int("discoverable_timeout") if on else 0
            self._send(mgmt.SET_DISCOVERABLE, mgmt.set_discoverable(on, secs),
                       lambda st, _d: reply({"ok": True} if st == 0 else
                                            {"ok": False, "code": "failed",
                                             "error": mgmt.STATUS.get(st, str(st))}))
            return
        if cmd == "scan":
            try:
                secs = max(1, min(60, int(req.get("seconds", 10))))
            except (TypeError, ValueError):
                secs = 10
            return self._scan(secs, reply)
        addr = req.get("address")
        if not mgmt.valid_addr(addr):
            reply({"ok": False, "code": "bad_request", "error": "no or bad device address"})
            return
        addr = self.alias.get(addr.upper(), addr.upper())
        if cmd == "pair.reply":
            return self._pair_reply(dict(req, address=addr), reply)
        d = self.devices.get(addr)
        if d is None and cmd == "pair" and req.get("type") in ("bredr", "le-public", "le-random"):
            atype = {v: k for k, v in mgmt.ADDR_TYPES.items()}[req["type"]]
            d = self._device(addr, atype)
        if d is None:
            reply({"ok": False, "code": "not_found",
                   "error": f"{addr} isn't known. Search for devices first."})
            return
        if cmd == "pair":
            return self._pair(client, d, reply)
        if cmd == "pair.cancel":
            self._send(mgmt.CANCEL_PAIR_DEVICE, mgmt.address(addr, d.atype),
                       lambda st, _d: reply({"ok": True}))
            return
        if not d.paired:
            reply({"ok": False, "code": "not_paired", "error": f"{d.name or addr} isn't paired."})
            return
        if cmd == "unpair":
            return self._unpair(d, reply)
        if cmd == "connect":
            return self._connect(d, reply)
        if cmd == "disconnect":
            return self._disconnect(d, reply)

    def _power(self, on, reply):
        self.prefs["powered"] = on
        try:
            self.store.save_settings(self.adapter.address, self.prefs)
        except OSError as e:
            log(f"can't save settings: {e}")
        if on:
            r = self.radio()
            if r["hard"]:
                reply({"ok": False, "code": "rfkill",
                       "error": "Bluetooth is turned off by a switch on this computer."})
                return
            if r["soft"]:
                try:
                    rfkill.set_block(self.cfg.rfkill_dev, rfkill.TYPE_BLUETOOTH, False)
                except OSError as e:
                    reply({"ok": False, "code": "rfkill",
                           "error": f"Couldn't turn the radio on: {e.strerror}"})
                    return

        def done(status, _data):
            if status == 0:
                reply({"ok": True})
            else:
                reply({"ok": False, "code": "failed", "error": PAIR_ERRORS.get(
                    status, f"Couldn't turn Bluetooth {'on' if on else 'off'}.")})
            self.changed()
        self._send(mgmt.SET_POWERED, mgmt.u8(1 if on else 0), done)

    def _connect(self, d, reply):
        if d.atype:
            self._send(mgmt.ADD_DEVICE, mgmt.add_device(d.address, d.atype,
                                                        mgmt.ACTION_AUTO_CONNECT))
            return self._start_hogp(d, reply)
        if d.hid == "classic" or not devclass.is_audio(d.cls):
            return self._classic(d, reply)
        reply({"ok": False, "code": "not_supported",
               "error": "Headphones and speakers will work in a later Portals update. "
                        "The device is paired."})

    def _disconnect(self, d, reply):
        if d.atype:     # don't let the kernel connect it again right away
            self._send(mgmt.REMOVE_DEVICE, mgmt.address(d.address, d.atype))
        s = self.sessions.get(d.address)
        if s:
            s.stop()
        def done(status, _data):
            if status in (0, mgmt.NOT_CONNECTED):   # (the event goes to other sockets)
                d.connected = False
                if d.address not in self.sessions:
                    d.hid_state = ""
                reply({"ok": True})
            else:
                reply({"ok": False, "code": "failed",
                       "error": "Couldn't disconnect: " + mgmt.STATUS.get(status, str(status))})
            self.changed()
        self._send(mgmt.DISCONNECT, mgmt.address(d.address, d.atype), done)

    def _unpair(self, d, reply):
        types = {d.atype} | {k["atype"] for k in d.bond.get("ltks", [])}
        if d.bond.get("link_key"):
            types.add(0)
        types = sorted(types)

        def done(status, _data):
            if status not in (0, mgmt.NOT_PAIRED):
                reply({"ok": False, "code": "failed",
                       "error": "Couldn't remove the device: " + mgmt.STATUS.get(status, "")})
                return
            if d.atype:
                self._send(mgmt.REMOVE_DEVICE, mgmt.address(d.address, d.atype))
            if d.paired:
                self._forget(d)
            reply({"ok": True})
            self.changed()
        for t in types[:-1]:
            self._send(mgmt.UNPAIR_DEVICE, mgmt.unpair_device(d.address, t, True))
        self._send(mgmt.UNPAIR_DEVICE, mgmt.unpair_device(d.address, types[-1], True), done)


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    path = CONFIG
    if argv[:1] == ["--config"] and len(argv) == 2:
        path = argv[1]
    elif argv:
        print("usage: portals-bluetooth [--config FILE]", file=sys.stderr)
        return 2
    if os.geteuid() != 0:
        print("portals-bluetooth: must run as root", file=sys.stderr)
        return 1
    d = Daemon(Config.load(path))
    signal.signal(signal.SIGTERM, lambda *_: d.loop.stop())
    signal.signal(signal.SIGINT, lambda *_: d.loop.stop())
    signal.signal(signal.SIGPIPE, signal.SIG_IGN)
    try:
        d.start()
    except OSError as e:
        log("could not start:", e)
        return 1
    try:
        d.loop.run()
    finally:
        sd_notify("STOPPING=1")
        d.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
