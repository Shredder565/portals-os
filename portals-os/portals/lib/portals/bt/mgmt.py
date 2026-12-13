"""The kernel's Bluetooth Management API (BlueZ doc/mgmt-api.txt).

A socket of family AF_BLUETOOTH, protocol BTPROTO_HCI, bound to the
HCI_CHANNEL_CONTROL channel. Every message is one datagram:

    opcode or event code (u16) | controller index (u16) | length (u16) | params

All numbers are little-endian; addresses are 6 bytes, reversed (as on air).
Commands are answered by a Command Complete or Command Status event that
names the command's opcode; replies are matched to requests in order.
"""
import ctypes
import os
import re
import socket
import struct

AF_BLUETOOTH = 31
BTPROTO_HCI = 1
HCI_CHANNEL_CONTROL = 3
INDEX_NONE = 0xFFFF
HEADER = struct.Struct("<HHH")

# Commands
READ_VERSION = 0x0001
READ_INDEX_LIST = 0x0003
READ_INFO = 0x0004
SET_POWERED = 0x0005
SET_DISCOVERABLE = 0x0006
SET_CONNECTABLE = 0x0007
SET_BONDABLE = 0x0009
SET_SSP = 0x000B
SET_LE = 0x000D
SET_DEV_CLASS = 0x000E
SET_LOCAL_NAME = 0x000F
LOAD_LINK_KEYS = 0x0012
LOAD_LONG_TERM_KEYS = 0x0013
DISCONNECT = 0x0014
PIN_CODE_REPLY = 0x0016
PIN_CODE_NEG_REPLY = 0x0017
SET_IO_CAPABILITY = 0x0018
PAIR_DEVICE = 0x0019
CANCEL_PAIR_DEVICE = 0x001A
UNPAIR_DEVICE = 0x001B
USER_CONFIRM_REPLY = 0x001C
USER_CONFIRM_NEG_REPLY = 0x001D
USER_PASSKEY_REPLY = 0x001E
USER_PASSKEY_NEG_REPLY = 0x001F
START_DISCOVERY = 0x0023
STOP_DISCOVERY = 0x0024
CONFIRM_NAME = 0x0025
SET_SECURE_CONN = 0x002D
LOAD_IRKS = 0x0030
ADD_DEVICE = 0x0033
REMOVE_DEVICE = 0x0034

# Events
EV_CMD_COMPLETE = 0x0001
EV_CMD_STATUS = 0x0002
EV_INDEX_ADDED = 0x0004
EV_INDEX_REMOVED = 0x0005
EV_NEW_SETTINGS = 0x0006
EV_LOCAL_NAME_CHANGED = 0x0008
EV_NEW_LINK_KEY = 0x0009
EV_NEW_LONG_TERM_KEY = 0x000A
EV_DEVICE_CONNECTED = 0x000B
EV_DEVICE_DISCONNECTED = 0x000C
EV_CONNECT_FAILED = 0x000D
EV_PIN_CODE_REQUEST = 0x000E
EV_USER_CONFIRM_REQUEST = 0x000F
EV_USER_PASSKEY_REQUEST = 0x0010
EV_AUTH_FAILED = 0x0011
EV_DEVICE_FOUND = 0x0012
EV_DISCOVERING = 0x0013
EV_DEVICE_UNPAIRED = 0x0016
EV_PASSKEY_NOTIFY = 0x0017
EV_NEW_IRK = 0x0018

# Current/supported settings bits
SETTINGS = ("powered", "connectable", "fast-connectable", "discoverable", "bondable",
            "link-security", "ssp", "br/edr", "hs", "le", "advertising", "secure-conn",
            "debug-keys", "privacy", "configuration", "static-address", "phy", "wbs")
S_POWERED, S_CONNECTABLE, S_DISCOVERABLE, S_BONDABLE = 1 << 0, 1 << 1, 1 << 3, 1 << 4
S_SSP, S_BREDR, S_LE, S_SECURE_CONN = 1 << 6, 1 << 7, 1 << 9, 1 << 11

# Address types
BDADDR_BREDR, BDADDR_LE_PUBLIC, BDADDR_LE_RANDOM = 0, 1, 2
ADDR_TYPES = {BDADDR_BREDR: "bredr", BDADDR_LE_PUBLIC: "le-public", BDADDR_LE_RANDOM: "le-random"}
SCAN_BREDR, SCAN_LE = 0x01, 0x06

# IO capabilities
IO_DISPLAY_ONLY, IO_DISPLAY_YESNO, IO_KEYBOARD_ONLY, IO_NO_IO, IO_KEYBOARD_DISPLAY = range(5)

# Add Device actions
ACTION_SCAN, ACTION_ALLOW, ACTION_AUTO_CONNECT = 0, 1, 2

# Device Found flags
FOUND_CONFIRM_NAME, FOUND_LEGACY_PAIRING, FOUND_NOT_CONNECTABLE = 1, 2, 4

STATUS = {0x00: "Success", 0x01: "Unknown command", 0x02: "Not connected", 0x03: "Failed",
          0x04: "Connect failed", 0x05: "Authentication failed", 0x06: "Not paired",
          0x07: "No resources", 0x08: "Timeout", 0x09: "Already connected", 0x0A: "Busy",
          0x0B: "Rejected", 0x0C: "Not supported", 0x0D: "Invalid parameters",
          0x0E: "Disconnected", 0x0F: "Not powered", 0x10: "Cancelled", 0x11: "Invalid index",
          0x12: "Blocked by a radio switch", 0x13: "Already paired", 0x14: "Permission denied"}
SUCCESS, NOT_CONNECTED, NOT_PAIRED, BUSY, RFKILLED, ALREADY_PAIRED = 0, 2, 6, 0x0A, 0x12, 0x13

LINK_KEY = struct.Struct("<6sBB16sB")              # address, type, key type, value, pin len
LTK = struct.Struct("<6sBBBBH8s16s")               # address, type, key type, central,
#                                                    enc size, ediv, rand, value
IRK = struct.Struct("<6sB16s")                     # address, type, value
INFO = struct.Struct("<6sBHII3s249s11s")


# --------------------------------------------------------------- addresses ---

ADDR_RE = re.compile(r"^[0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5}$")


def addr_bytes(addr):
    """'AA:BB:CC:DD:EE:FF' -> 6 bytes as sent to the kernel (reversed)."""
    parts = addr.split(":")
    if len(parts) != 6:
        raise ValueError(f"bad Bluetooth address {addr!r}")
    return bytes(int(p, 16) for p in reversed(parts))


def addr_str(b):
    return ":".join(f"{x:02X}" for x in reversed(b[:6]))


def valid_addr(addr):
    return isinstance(addr, str) and bool(ADDR_RE.match(addr))


def address(addr, atype):
    return addr_bytes(addr) + bytes([atype])


# --------------------------------------------------------------- framing -----

def frame(code, index, params=b""):
    return HEADER.pack(code, index, len(params)) + params


def parse(data):
    """(code, index, params) of one message; ValueError when short."""
    if len(data) < HEADER.size:
        raise ValueError("short mgmt message")
    code, index, n = HEADER.unpack_from(data)
    params = data[HEADER.size:HEADER.size + n]
    if len(params) != n:
        raise ValueError("truncated mgmt message")
    return code, index, params


def settings_names(bits):
    return [n for i, n in enumerate(SETTINGS) if bits & (1 << i)]


# ------------------------------------------------------- command parameters ---

def u8(v):
    return bytes([1 if v is True else 0 if v is False else v])


def set_discoverable(on, timeout=0):
    return struct.pack("<BH", 1 if on else 0, timeout)


def set_local_name(name, short=""):
    n = name.encode()[:248]
    s = short.encode()[:10]
    return n.ljust(249, b"\0") + s.ljust(11, b"\0")


def load_link_keys(keys, debug=False):
    """keys: [{address, key (hex), type, pin_length}] (BR/EDR)."""
    body = b"".join(LINK_KEY.pack(addr_bytes(k["address"]), BDADDR_BREDR, k["type"],
                                  bytes.fromhex(k["key"]), k.get("pin_length", 0))
                    for k in keys)
    return struct.pack("<BH", 1 if debug else 0, len(keys)) + body


def load_ltks(keys):
    """keys: [{address, atype, type, central, enc_size, ediv, rand, key}]."""
    body = b"".join(LTK.pack(addr_bytes(k["address"]), k["atype"], k["type"],
                             1 if k["central"] else 0, k["enc_size"], k["ediv"],
                             struct.pack("<Q", k["rand"]), bytes.fromhex(k["key"]))
                    for k in keys)
    return struct.pack("<H", len(keys)) + body


def load_irks(keys):
    """keys: [{address, atype, key}]."""
    body = b"".join(IRK.pack(addr_bytes(k["address"]), k["atype"], bytes.fromhex(k["key"]))
                    for k in keys)
    return struct.pack("<H", len(keys)) + body


def pin_code_reply(addr, atype, pin):
    p = pin.encode()[:16]
    return address(addr, atype) + bytes([len(p)]) + p.ljust(16, b"\0")


def passkey_reply(addr, atype, passkey):
    return address(addr, atype) + struct.pack("<I", passkey)


def pair_device(addr, atype, io=IO_KEYBOARD_DISPLAY):
    return address(addr, atype) + bytes([io])


def unpair_device(addr, atype, disconnect=True):
    return address(addr, atype) + bytes([1 if disconnect else 0])


def add_device(addr, atype, action):
    return address(addr, atype) + bytes([action])


def confirm_name(addr, atype, known):
    return address(addr, atype) + bytes([1 if known else 0])


# ----------------------------------------------------------- reply parsing ---

def parse_index_list(p):
    n = struct.unpack_from("<H", p)[0]
    return list(struct.unpack_from(f"<{n}H", p, 2))


def parse_info(p):
    a, version, manuf, supported, current, cls, name, short = INFO.unpack_from(p)
    return {"address": addr_str(a), "version": version, "manufacturer": manuf,
            "supported": supported, "settings": current,
            "class": int.from_bytes(cls, "little"), "name": cstr(name), "short_name": cstr(short)}


def cstr(b):
    return b.split(b"\0", 1)[0].decode("utf-8", "replace")


def parse_addr(p, off=0):
    return addr_str(p[off:off + 6]), p[off + 6]


def parse_event(code, p):
    """The parameters of an event as a dict (unknown events: {})."""
    if code in (EV_CMD_COMPLETE, EV_CMD_STATUS):
        op, status = struct.unpack_from("<HB", p)
        return {"opcode": op, "status": status, "data": p[3:]}
    if code == EV_NEW_SETTINGS:
        return {"settings": struct.unpack_from("<I", p)[0]}
    if code == EV_LOCAL_NAME_CHANGED:
        return {"name": cstr(p[:249])}
    if code in (EV_DEVICE_FOUND, EV_DEVICE_CONNECTED):
        a, t = parse_addr(p)
        if code == EV_DEVICE_FOUND:
            rssi, flags, n = struct.unpack_from("<bIH", p, 7)
            return {"address": a, "atype": t, "rssi": rssi, "flags": flags,
                    "eir": parse_eir(p[14:14 + n])}
        flags, n = struct.unpack_from("<IH", p, 7)
        return {"address": a, "atype": t, "flags": flags, "eir": parse_eir(p[13:13 + n])}
    if code in (EV_DEVICE_DISCONNECTED, EV_CONNECT_FAILED, EV_AUTH_FAILED):
        a, t = parse_addr(p)
        return {"address": a, "atype": t, "reason": p[7] if len(p) > 7 else 0}
    if code in (EV_USER_PASSKEY_REQUEST, EV_DEVICE_UNPAIRED):
        a, t = parse_addr(p)
        return {"address": a, "atype": t}
    if code == EV_PIN_CODE_REQUEST:
        a, t = parse_addr(p)
        return {"address": a, "atype": t, "secure": bool(p[7])}
    if code == EV_USER_CONFIRM_REQUEST:
        a, t = parse_addr(p)
        hint, value = struct.unpack_from("<BI", p, 7)
        return {"address": a, "atype": t, "confirm_hint": bool(hint), "passkey": value}
    if code == EV_PASSKEY_NOTIFY:
        a, t = parse_addr(p)
        value, entered = struct.unpack_from("<IB", p, 7)
        return {"address": a, "atype": t, "passkey": value, "entered": entered}
    if code == EV_DISCOVERING:
        return {"types": p[0], "discovering": bool(p[1])}
    if code == EV_NEW_LINK_KEY:
        a, t, kt, val, pin = LINK_KEY.unpack_from(p, 1)
        return {"store": bool(p[0]), "address": addr_str(a), "atype": t,
                "key": {"type": kt, "key": val.hex().upper(), "pin_length": pin}}
    if code == EV_NEW_LONG_TERM_KEY:
        a, t, kt, central, size, ediv, rand, val = LTK.unpack_from(p, 1)
        return {"store": bool(p[0]), "address": addr_str(a), "atype": t,
                "key": {"type": kt, "central": bool(central), "enc_size": size, "ediv": ediv,
                        "rand": struct.unpack("<Q", rand)[0], "key": val.hex().upper()}}
    if code == EV_NEW_IRK:
        rpa = addr_str(p[1:7])
        a, t, val = IRK.unpack_from(p, 7)
        return {"store": bool(p[0]), "rpa": rpa, "address": addr_str(a), "atype": t,
                "key": val.hex().upper()}
    if code in (EV_INDEX_ADDED, EV_INDEX_REMOVED):
        return {}
    return {}


# --------------------------------------------------------------------- EIR ---

def _uuids(data, size):
    out = []
    for i in range(0, len(data) - size + 1, size):
        v = data[i:i + size]
        out.append(f"{int.from_bytes(v, 'little'):04x}" if size == 2 else uuid128(v))
    return out


def uuid128(b):
    h = b[::-1].hex()
    return f"{h[:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:]}"


def parse_eir(data):
    """Extended inquiry response / advertising data -> {name, class, appearance, uuids}."""
    out = {"uuids": []}
    i = 0
    while i < len(data):
        n = data[i]
        if n == 0 or i + 1 + n > len(data):
            break
        t, v = data[i + 1], data[i + 2:i + 1 + n]
        if t in (0x08, 0x09) and (t == 0x09 or "name" not in out):
            out["name"] = v.decode("utf-8", "replace").rstrip("\0")
        elif t in (0x02, 0x03):
            out["uuids"] += _uuids(v, 2)
        elif t in (0x06, 0x07):
            out["uuids"] += _uuids(v, 16)
        elif t == 0x0D and len(v) == 3:
            out["class"] = int.from_bytes(v, "little")
        elif t == 0x19 and len(v) == 2:
            out["appearance"] = int.from_bytes(v, "little")
        i += 1 + n
    return out


# ------------------------------------------------------------------ socket ---

class _SockaddrHci(ctypes.Structure):
    _fields_ = [("family", ctypes.c_ushort), ("dev", ctypes.c_ushort),
                ("channel", ctypes.c_ushort)]


def open_control():
    """A non-blocking socket on the management channel (needs CAP_NET_ADMIN)."""
    s = socket.socket(AF_BLUETOOTH, socket.SOCK_RAW | socket.SOCK_CLOEXEC | socket.SOCK_NONBLOCK,
                      BTPROTO_HCI)
    addr = _SockaddrHci(AF_BLUETOOTH, INDEX_NONE, HCI_CHANNEL_CONTROL)
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.bind(s.fileno(), ctypes.byref(addr), ctypes.sizeof(addr)) != 0:
        e = ctypes.get_errno()
        s.close()
        raise OSError(e, os.strerror(e))
    return s


class Mgmt:
    """Requests and events over a management socket (one message per
    datagram). send(...) queues a request; cb(status, data) gets the reply.
    on_event(code, index, params dict) gets every other event."""

    def __init__(self, sock, on_event):
        self.sock = sock
        self.on_event = on_event
        self.pending = []      # [(opcode, index, cb)] in send order

    def fileno(self):
        return self.sock.fileno()

    def send(self, opcode, index, params=b"", cb=None):
        self.pending.append((opcode, index, cb))
        try:
            self.sock.send(frame(opcode, index, params))
        except OSError as e:
            self.pending.pop()
            if cb:
                cb(0x03, str(e).encode())

    def read(self):
        """Handle every waiting message (call when readable)."""
        while True:
            try:
                data = self.sock.recv(4096)
            except (BlockingIOError, InterruptedError):
                return
            if not data:
                return
            self.dispatch(data)

    def dispatch(self, data):
        try:
            code, index, params = parse(data)
            ev = parse_event(code, params)
        except (ValueError, struct.error):
            return
        if code in (EV_CMD_COMPLETE, EV_CMD_STATUS):
            for i, (op, idx, cb) in enumerate(self.pending):
                if op == ev["opcode"] and idx == index:
                    del self.pending[i]
                    if cb:
                        cb(ev["status"], ev["data"])
                    break
            return
        self.on_event(code, index, ev)

    def close(self):
        self.sock.close()
