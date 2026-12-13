"""Stand-ins for the kernel and for Bluetooth devices, for the tests of
portals-bluetooth (no Bluetooth hardware, no root needed):

  FakeController  the kernel's management API on a socketpair: answers mgmt
                  commands with the frames the kernel sends (one adapter,
                  hci0), finds FakeRemote devices, pairs them
  GattServer      a device's ATT server (HID mouse+keyboard database)
  SdpServer       a classic device's SDP server (HID + Device ID records)
  FakeKernel      the daemon's Kernel object: mgmt socket, ATT/L2CAP
                  connections to the fakes, HIDP calls, uhid socketpairs
"""
import socket
import struct
import threading
import time

from portals.bt import att, classic, mgmt, uhid

ADAPTER = "00:1A:7D:DA:71:13"
SUPPORTED = (mgmt.S_POWERED | mgmt.S_CONNECTABLE | mgmt.S_DISCOVERABLE | mgmt.S_BONDABLE |
             mgmt.S_SSP | mgmt.S_BREDR | mgmt.S_LE | mgmt.S_SECURE_CONN)
SETTING_BITS = {mgmt.SET_POWERED: mgmt.S_POWERED, mgmt.SET_CONNECTABLE: mgmt.S_CONNECTABLE,
                mgmt.SET_DISCOVERABLE: mgmt.S_DISCOVERABLE, mgmt.SET_BONDABLE: mgmt.S_BONDABLE,
                mgmt.SET_SSP: mgmt.S_SSP, mgmt.SET_LE: mgmt.S_LE,
                mgmt.SET_SECURE_CONN: mgmt.S_SECURE_CONN}

# A mouse (report 1) + keyboard (report 2, LED output report 2, feature report 3)
REPORT_MAP = bytes.fromhex(
    # mouse, report 1: 3 buttons, X/Y/wheel (16 bit)
    "05010902a1010901a10085010509190129031500250195037501810295017505810105010930"
    "0931093816018126ff7f75109503810 6c0c0"
    # keyboard, report 2: modifiers, LED output report, 6 keys
    "05010906a101850205071 9e029e715002501750195088102950575010508190129059102"
    "950175039103950675081500 26ff000507190 02aff008100c0"
    # vendor feature report 3
    "0600ff0901a101850309021500 26ff0075089501b102c0".replace(" ", ""))
PNP = bytes.fromhex("026d041440" "0100")  # USB vendor source, 046d:4014 v0001
LTK_KEY = "0123456789ABCDEF0123456789ABCDEF"


def de(kind, value):
    """Encode an SDP data element (for the fake SDP records)."""
    if kind == "uint8":
        return bytes([0x08, value])
    if kind == "uint16":
        return b"\x09" + struct.pack(">H", value)
    if kind == "uuid16":
        return b"\x19" + struct.pack(">H", value)
    if kind == "uint32":
        return b"\x0a" + struct.pack(">I", value)
    if kind == "text":
        return bytes([0x25, len(value)]) + value
    if kind == "seq":
        body = b"".join(value)
        return (bytes([0x35, len(body)]) if len(body) < 256 else
                b"\x36" + struct.pack(">H", len(body))) + body


def hid_record(descriptor, handle=0x10000):
    return de("seq", [de("uint16", 0x0000), de("uint32", handle),
                      de("uint16", 0x0001), de("seq", [de("uuid16", classic.UUID_HID)]),
                      de("uint16", 0x0201), de("uint16", 0x0111),
                      de("uint16", 0x0202), de("uint8", 0x40),
                      de("uint16", 0x0203), de("uint8", 0x21),
                      de("uint16", 0x0206), de("seq", [de("seq", [de("uint8", 0x22),
                                                                  de("text", descriptor)])])])


def did_record(handle=0x10001):
    return de("seq", [de("uint16", 0x0000), de("uint32", handle),
                      de("uint16", 0x0001), de("seq", [de("uuid16", classic.UUID_DEVICE_ID)]),
                      de("uint16", 0x0201), de("uint16", 0x05AC),
                      de("uint16", 0x0202), de("uint16", 0x0255),
                      de("uint16", 0x0203), de("uint16", 0x0100),
                      de("uint16", 0x0205), de("uint16", 0x0002)])


class FakeRemote:
    def __init__(self, address, atype, name, method="just-works", passkey=0, cls=0,
                 appearance=0, uuids=(), identity=None, kind="le-hid"):
        self.address, self.atype, self.name = address, atype, name
        self.method, self.passkey = method, passkey
        self.cls, self.appearance, self.uuids = cls, appearance, list(uuids)
        self.identity = identity            # (address, atype) behind a private address
        self.kind = kind

    def eir(self):
        out = b""
        if self.atype:
            out += b"\x02\x01\x06"
        if self.uuids:
            body = b"".join(struct.pack("<H", u) for u in self.uuids)
            out += bytes([len(body) + 1, 0x03]) + body
        if self.appearance:
            out += b"\x03\x19" + struct.pack("<H", self.appearance)
        if self.cls:
            out += b"\x04\x0d" + self.cls.to_bytes(3, "little")
        name = self.name.encode()
        return out + bytes([len(name) + 1, 0x09]) + name


class FakeController(threading.Thread):
    """The kernel end of a management socket (one adapter: index 0)."""

    def __init__(self, sock, remotes=(), discovery_time=0.3):
        super().__init__(daemon=True)
        self.sock = sock
        self.remotes = {r.address: r for r in remotes}
        self.settings = mgmt.S_BREDR | mgmt.S_SSP
        self.discovery_time = discovery_time
        self.commands = []              # (opcode, params) in order
        self.loaded = {}                # opcode -> params of the LOAD_* commands
        self.auto = {}                  # address -> action (Add Device)
        self.pairing = None             # (remote, waiting for opcode)
        self.discovering = 0
        self.running = True
        self.index = 0

    # ---- sending
    def event(self, code, params=b""):
        self.sock.send(mgmt.frame(code, 0, params))

    def complete(self, op, status=0, data=b""):
        """Replies carry the index of their command (0xFFFF for global ones)."""
        self.sock.send(mgmt.frame(mgmt.EV_CMD_COMPLETE, self.index,
                                  struct.pack("<HB", op, status) + data))

    def settings_reply(self, op):
        self.complete(op, 0, struct.pack("<I", self.settings))

    # ---- the device events of a remote
    def found(self, r, rssi=-50):
        eir = r.eir()
        flags = mgmt.FOUND_CONFIRM_NAME if r.atype == 0 else 0
        self.event(mgmt.EV_DEVICE_FOUND, mgmt.address(r.address, r.atype) +
                   struct.pack("<bIH", rssi, flags, len(eir)) + eir)

    def connected(self, address, atype, eir=b""):
        self.event(mgmt.EV_DEVICE_CONNECTED, mgmt.address(address, atype) +
                   struct.pack("<IH", 0, len(eir)) + eir)

    def run(self):
        while self.running:
            try:
                data = self.sock.recv(4096)
            except OSError:
                return
            if not data:
                return
            op, index, params = mgmt.parse(data)
            self.commands.append((op, params))
            self.index = index
            try:
                self.handle(op, index, params)
            except OSError:
                return

    def handle(self, op, index, p):
        if op == mgmt.READ_INDEX_LIST:
            self.complete(op, 0, struct.pack("<HH", 1, 0))
        elif op == mgmt.READ_INFO:
            self.complete(op, 0, mgmt.INFO.pack(mgmt.addr_bytes(ADAPTER), 9, 2, SUPPORTED,
                                                self.settings, b"\0\0\0",
                                                b"old-name".ljust(249, b"\0"), b"\0" * 11))
        elif op in SETTING_BITS:
            bit = SETTING_BITS[op]
            self.settings = self.settings | bit if p[0] else self.settings & ~bit
            self.settings_reply(op)
        elif op in (mgmt.SET_IO_CAPABILITY, mgmt.LOAD_LINK_KEYS, mgmt.LOAD_LONG_TERM_KEYS,
                    mgmt.LOAD_IRKS):
            self.loaded[op] = p
            self.complete(op)
        elif op == mgmt.SET_LOCAL_NAME:
            self.complete(op, 0, p)
        elif op == mgmt.SET_DEV_CLASS:
            self.complete(op, 0, bytes([p[1], p[0], 0]))
        elif op in (mgmt.ADD_DEVICE, mgmt.REMOVE_DEVICE):
            addr = mgmt.addr_str(p[:6])
            if op == mgmt.ADD_DEVICE:
                self.auto[addr] = p[7]
            else:
                self.auto.pop(addr, None)
            self.complete(op, 0, p[:7])
        elif op == mgmt.START_DISCOVERY:
            if not self.settings & mgmt.S_POWERED:
                self.complete(op, 0x0F, p[:1])
                return
            if self.discovering:
                self.complete(op, mgmt.BUSY, p[:1])
                return
            self.discovering = p[0]
            self.complete(op, 0, p[:1])
            self.event(mgmt.EV_DISCOVERING, bytes([p[0], 1]))
            for r in self.remotes.values():
                self.found(r)
            threading.Timer(self.discovery_time, self._discovery_ended, (p[0],)).start()
        elif op == mgmt.STOP_DISCOVERY:
            self.complete(op, 0, p[:1])
            if self.discovering:
                self.discovering = 0
                self.event(mgmt.EV_DISCOVERING, bytes([p[0], 0]))
        elif op == mgmt.CONFIRM_NAME:
            self.complete(op, 0, p[:7])
        elif op == mgmt.PAIR_DEVICE:
            self._pair(p)
        elif op in (mgmt.USER_CONFIRM_REPLY, mgmt.USER_CONFIRM_NEG_REPLY,
                    mgmt.USER_PASSKEY_REPLY, mgmt.USER_PASSKEY_NEG_REPLY,
                    mgmt.PIN_CODE_REPLY, mgmt.PIN_CODE_NEG_REPLY):
            self.complete(op, 0, p[:7])
            self._answer(op, p)
        elif op == mgmt.CANCEL_PAIR_DEVICE:
            self.complete(op, 0, p[:7])
            if self.pairing:
                self._pair_done(0x10)
        elif op == mgmt.UNPAIR_DEVICE:
            self.complete(op, 0, p[:7])
        elif op == mgmt.DISCONNECT:
            self.complete(op, 0, p[:7])
        else:
            self.complete(op, 0x01)

    def _discovery_ended(self, kinds):
        if self.discovering:
            self.discovering = 0
            try:
                self.event(mgmt.EV_DISCOVERING, bytes([kinds, 0]))
            except OSError:
                pass

    # ---- pairing
    def _pair(self, p):
        addr, atype = mgmt.addr_str(p[:6]), p[6]
        r = self.remotes.get(addr)
        if r is None or r.method == "absent":
            self.complete(mgmt.PAIR_DEVICE, 0x04, p[:7])
            return
        self.pairing = (r, p[:7])
        a = mgmt.address(addr, atype)
        if r.method == "just-works":
            self.event(mgmt.EV_USER_CONFIRM_REQUEST, a + struct.pack("<BI", 1, 0))
        elif r.method == "numeric":
            self.event(mgmt.EV_USER_CONFIRM_REQUEST, a + struct.pack("<BI", 0, r.passkey))
        elif r.method == "passkey":
            self.event(mgmt.EV_USER_PASSKEY_REQUEST, a)
        elif r.method == "display":
            self.event(mgmt.EV_PASSKEY_NOTIFY, a + struct.pack("<IB", r.passkey, 0))
            self._keys_and_finish()
        elif r.method == "pin":
            self.event(mgmt.EV_PIN_CODE_REQUEST, a + b"\x00")

    def _answer(self, op, p):
        if not self.pairing:
            return
        r, _a = self.pairing
        ok = False
        if op == mgmt.USER_CONFIRM_REPLY:
            ok = True
        elif op == mgmt.USER_PASSKEY_REPLY:
            ok = struct.unpack_from("<I", p, 7)[0] == r.passkey
        elif op == mgmt.PIN_CODE_REPLY:
            ok = p[8:8 + p[7]] == str(r.passkey).encode()
        if ok:
            self._keys_and_finish()
        else:
            self._pair_done(0x05)

    def _keys_and_finish(self):
        r, a = self.pairing
        addr, atype = r.address, r.atype
        if r.identity:
            irk = bytes(range(16))
            self.event(mgmt.EV_NEW_IRK, b"\x01" + mgmt.addr_bytes(addr) +
                       mgmt.IRK.pack(mgmt.addr_bytes(r.identity[0]), r.identity[1], irk))
            addr, atype = r.identity
        if atype:
            ltk = mgmt.LTK.pack(mgmt.addr_bytes(addr), atype, 0x02, 0, 16, 0, b"\0" * 8,
                                bytes.fromhex(LTK_KEY))
            self.event(mgmt.EV_NEW_LONG_TERM_KEY, b"\x01" + ltk)
        else:
            lk = mgmt.LINK_KEY.pack(mgmt.addr_bytes(addr), 0, 0x04, bytes(range(16)), 0)
            self.event(mgmt.EV_NEW_LINK_KEY, b"\x01" + lk)
        self.connected(addr, atype)
        self._pair_done(0)

    def _pair_done(self, status):
        _r, a = self.pairing
        self.pairing = None
        self.complete(mgmt.PAIR_DEVICE, status, a)

    def close(self):
        self.running = False
        self.sock.close()


# ------------------------------------------------------------------- GATT ---

class GattServer(threading.Thread):
    """A HID-over-GATT device's attribute database, served over ATT."""

    def __init__(self, sock, mtu=23, ask_mtu=True):
        super().__init__(daemon=True)
        self.sock, self.mtu, self.ask_mtu = sock, mtu, ask_mtu
        self.writes = []         # (opcode, handle, value)
        self.db = []             # (handle, type uuid16, value)
        self.add_service(0x1800, [(0x2A00, att.PROP_READ, b"Portals Mouse")])
        self.add_service(0x180A, [(0x2A50, att.PROP_READ, PNP)])
        self.add_service(0x1812, [
            (0x2A4A, att.PROP_READ, b"\x11\x01\x21\x02"),
            (0x2A4E, att.PROP_READ | att.PROP_WRITE_CMD, b"\x01"),
            (0x2A4B, att.PROP_READ, REPORT_MAP),
            (0x2A4D, att.PROP_READ | att.PROP_NOTIFY, b"\0\0\0\0", [(0x2902, b"\0\0"),
                                                                     (0x2908, b"\x01\x01")]),
            (0x2A4D, att.PROP_READ | att.PROP_NOTIFY, b"\0" * 8, [(0x2902, b"\0\0"),
                                                                  (0x2908, b"\x02\x01")]),
            (0x2A4D, att.PROP_READ | att.PROP_WRITE | att.PROP_WRITE_CMD, b"\0",
             [(0x2908, b"\x02\x02")]),
            (0x2A4D, att.PROP_READ | att.PROP_WRITE, b"\x05", [(0x2908, b"\x03\x03")]),
        ])

    def add_service(self, uuid, chars):
        h = len(self.db) + 1
        self.db.append((h, 0x2800, struct.pack("<H", uuid)))
        for c in chars:
            ctype, props, value = c[:3]
            h = len(self.db) + 1
            self.db.append((h, 0x2803, struct.pack("<BHH", props, h + 1, ctype)))
            self.db.append((h + 1, ctype, value))
            for dtype, dval in (c[3] if len(c) > 3 else []):
                self.db.append((len(self.db) + 1, dtype, dval))

    def handle_of(self, ctype, n=0):
        return [h for h, t, _ in self.db if t == ctype][n]

    def value(self, handle):
        return self.db[handle - 1][2]

    def set_value(self, handle, value):
        h, t, _ = self.db[handle - 1]
        self.db[handle - 1] = (h, t, bytes(value))

    def services(self):
        starts = [i for i, (_, t, _) in enumerate(self.db) if t == 0x2800]
        out = []
        for k, i in enumerate(starts):
            end = starts[k + 1] if k + 1 < len(starts) else len(self.db)
            out.append((self.db[i][0], self.db[end - 1][0], self.db[i][2]))
        return out

    def drop(self):
        """The device goes away (switched off, out of range)."""
        self.sock.shutdown(socket.SHUT_RDWR)
        self.sock.close()

    def notify(self, handle, value):
        self.sock.send(struct.pack("<BH", att.NOTIFY, handle) + value)

    def err(self, op, handle, code):
        self.sock.send(att.error_rsp(op, handle, code))

    def run(self):
        if self.ask_mtu:     # devices ask too; the client must answer mid-request
            self.sock.send(struct.pack("<BH", att.MTU_REQ, 64))
        while True:
            try:
                pdu = self.sock.recv(1024)
            except OSError:
                return
            if not pdu:
                return
            try:
                self.handle(pdu)
            except OSError:
                return

    def handle(self, pdu):
        op = pdu[0]
        room = self.mtu - 2
        if op == att.MTU_RSP:
            return
        if op == att.MTU_REQ:
            self.sock.send(struct.pack("<BH", att.MTU_RSP, self.mtu))
        elif op == att.READ_BY_GROUP_REQ:
            start, end, t = struct.unpack_from("<HHH", pdu, 1)
            items = [s for s in self.services() if start <= s[0] <= end]
            if not items:
                return self.err(op, start, att.E_NOT_FOUND)
            body = b"".join(struct.pack("<HH", s, e) + u for s, e, u in items[:room // 6])
            self.sock.send(bytes([att.READ_BY_GROUP_RSP, 6]) + body)
        elif op == att.READ_BY_TYPE_REQ:
            start, end, t = struct.unpack_from("<HHH", pdu, 1)
            items = [(h, v) for h, ty, v in self.db if start <= h <= end and ty == t]
            if not items:
                return self.err(op, start, att.E_NOT_FOUND)
            n = 2 + len(items[0][1])
            same = [x for x in items if len(x[1]) == n - 2][:room // n]
            self.sock.send(bytes([att.READ_BY_TYPE_RSP, n]) +
                           b"".join(struct.pack("<H", h) + v for h, v in same))
        elif op == att.FIND_INFO_REQ:
            start, end = struct.unpack_from("<HH", pdu, 1)
            items = [(h, t) for h, t, _ in self.db if start <= h <= end]
            if not items:
                return self.err(op, start, att.E_NOT_FOUND)
            self.sock.send(bytes([att.FIND_INFO_RSP, 1]) +
                           b"".join(struct.pack("<HH", h, t) for h, t in items[:room // 4]))
        elif op == att.READ_REQ:
            h = struct.unpack_from("<H", pdu, 1)[0]
            self.sock.send(bytes([att.READ_RSP]) + self.value(h)[:self.mtu - 1])
        elif op == att.READ_BLOB_REQ:
            h, off = struct.unpack_from("<HH", pdu, 1)
            v = self.value(h)
            if off > len(v):
                return self.err(op, h, 0x07)
            self.sock.send(bytes([att.READ_BLOB_RSP]) + v[off:off + self.mtu - 1])
        elif op in (att.WRITE_REQ, att.WRITE_CMD):
            h = struct.unpack_from("<H", pdu, 1)[0]
            self.writes.append((op, h, pdu[3:]))
            self.set_value(h, pdu[3:])
            if op == att.WRITE_REQ:
                self.sock.send(bytes([att.WRITE_RSP]))
        elif op & 0x40 == 0:
            self.err(op, 0, att.E_NOT_SUPPORTED)


class SdpServer(threading.Thread):
    """Answers Service Search Attribute requests, a few bytes at a time
    (so the client must follow continuation states)."""

    def __init__(self, sock, records, chunk=40):
        super().__init__(daemon=True)
        self.sock, self.records, self.chunk = sock, records, chunk

    def run(self):
        while True:
            try:
                pdu = self.sock.recv(1024)
            except OSError:
                return
            if not pdu:
                return
            tid = struct.unpack_from(">H", pdu, 1)[0]
            uuid = struct.unpack_from(">H", pdu, 8)[0]
            cont = pdu[20:20 + pdu[19]]        # after pattern, max bytes, attribute list
            off = int.from_bytes(cont, "big") if cont else 0
            recs = [r for u, r in self.records if u == uuid]
            body = b"".join(recs)
            data = (bytes([0x35, len(body)]) if len(body) < 256 else
                    b"\x36" + struct.pack(">H", len(body))) + body
            part = data[off:off + self.chunk]
            nxt = off + len(part)
            cstate = b"\x02" + struct.pack(">H", nxt) if nxt < len(data) else b"\x00"
            params = struct.pack(">H", len(part)) + part + cstate
            self.sock.send(struct.pack(">BHH", classic.SEARCH_ATTR_RSP, tid, len(params)) +
                           params)


# ----------------------------------------------------------------- kernel ---

class FakeKernel:
    """The daemon's Kernel: everything as socketpairs to the fakes above."""

    def __init__(self, remotes=()):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        a.setblocking(False)
        self.mgmt_sock = a
        self.ctl = FakeController(b, remotes)
        self.ctl.start()
        self.gatt = {}               # address -> GattServer
        self.uhid_peers = []         # test ends of uhid devices
        self.hidp = []               # (address, info, name) of HIDPCONNADD calls
        self.l2cap = []              # (address, psm) connections made
        self.sdp_records = [(classic.UUID_HID, hid_record(REPORT_MAP)),
                            (classic.UUID_DEVICE_ID, did_record())]
        self.listeners = {}
        self.pending = {}            # psm -> [(socket, address)] incoming
        self.fail_att = False

    def open_mgmt(self):
        return self.mgmt_sock

    def att_connect(self, addr, atype, timeout=30.0):
        if self.fail_att:
            raise OSError(111, "Connection refused")
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        srv = GattServer(b)
        self.gatt[addr] = srv
        srv.start()
        return a

    def l2cap_connect(self, addr, psm, timeout=20.0):
        self.l2cap.append((addr, psm))
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        if psm == classic.PSM_SDP:
            SdpServer(b, self.sdp_records).start()
        else:
            self.keep = getattr(self, "keep", []) + [b]
        return a

    def l2cap_listen(self, psm):
        r, w = socket.socketpair()
        self.listeners[psm] = (r, w)
        return r

    def incoming(self, psm, addr):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.keep = getattr(self, "keep", []) + [b]
        self.pending.setdefault(psm, []).append((a, addr))
        self.listeners[psm][1].send(b"x")

    def accept(self, lsock):
        lsock.recv(1)
        psm = next(p for p, (r, _w) in self.listeners.items() if r is lsock)
        return self.pending[psm].pop(0)

    def hidp_add(self, ctrl, intr, info, name):
        self.hidp.append((info, name, ctrl.fileno() >= 0, intr.fileno() >= 0))

    def open_uhid(self):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.uhid_peers.append(b)
        return uhid.Device(a.detach())

    def close(self):
        self.ctl.close()
        socks = [self.mgmt_sock] + [g.sock for g in self.gatt.values()] + self.uhid_peers
        socks += getattr(self, "keep", []) + [s for pair in self.listeners.values() for s in pair]
        socks += [s for items in self.pending.values() for s, _a in items]
        for s in socks:
            try:
                s.close()
            except OSError:
                pass


def wait_for(cond, timeout=5.0, step=0.01):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        v = cond()
        if v:
            return v
        time.sleep(step)
    return cond()


def read_uhid(peer, timeout=5.0):
    peer.settimeout(timeout)
    return peer.recv(uhid.EVENT_SIZE + 16)


def uhid_output(data, rtype=uhid.OUTPUT_REPORT):
    ev = struct.pack("<I", uhid.OUTPUT) + bytes(data).ljust(uhid.DATA_MAX, b"\0")
    return ev + struct.pack("<HB", len(data), rtype)


def uhid_get_report(rid, rnum, rtype=uhid.FEATURE_REPORT):
    return struct.pack("<IIBB", uhid.GET_REPORT, rid, rnum, rtype)

