"""ATT (the Attribute Protocol on L2CAP channel 4 of an LE link) and the
small GATT client HID needs: discover services, characteristics and
descriptors, read (long) values, write, and receive notifications.

The client is blocking and meant for one thread per connection: a request
waits for its answer; notifications that arrive meanwhile are queued, and
requests the device sends to us (MTU exchange, service discovery of our
own, empty, database) are answered on the spot.
"""
import select
import struct
import time

DEFAULT_MTU = 23
OUR_MTU = 517

ERROR = 0x01
MTU_REQ, MTU_RSP = 0x02, 0x03
FIND_INFO_REQ, FIND_INFO_RSP = 0x04, 0x05
READ_BY_TYPE_REQ, READ_BY_TYPE_RSP = 0x08, 0x09
READ_REQ, READ_RSP = 0x0A, 0x0B
READ_BLOB_REQ, READ_BLOB_RSP = 0x0C, 0x0D
READ_BY_GROUP_REQ, READ_BY_GROUP_RSP = 0x10, 0x11
WRITE_REQ, WRITE_RSP = 0x12, 0x13
NOTIFY, INDICATE, CONFIRM = 0x1B, 0x1D, 0x1E
WRITE_CMD = 0x52
PEER_REQUESTS = {0x02, 0x04, 0x06, 0x08, 0x0A, 0x0C, 0x0E, 0x10, 0x12, 0x16, 0x18, 0x20}

E_INVALID_HANDLE, E_READ_NOT_PERMITTED, E_AUTHENTICATION = 0x01, 0x02, 0x05
E_NOT_SUPPORTED, E_NOT_FOUND, E_NOT_LONG, E_ENCRYPTION = 0x06, 0x0A, 0x0B, 0x0F

PRIMARY_SERVICE, CHARACTERISTIC = 0x2800, 0x2803
PROP_READ, PROP_WRITE_CMD, PROP_WRITE, PROP_NOTIFY, PROP_INDICATE = 0x02, 0x04, 0x08, 0x10, 0x20
BASE_UUID_TAIL = "-0000-1000-8000-00805f9b34fb"


class AttError(Exception):
    def __init__(self, code, opcode=0, handle=0):
        self.code, self.opcode, self.handle = code, opcode, handle
        super().__init__(f"ATT error 0x{code:02x} (request 0x{opcode:02x}, handle 0x{handle:04x})")


class Closed(OSError):
    pass


# ------------------------------------------------------------------- PDUs ---

def uuid_str(b):
    """2- or 16-byte little-endian UUID -> '2a4d' or the 128-bit form
    (shortened to 4 hex digits when it is on the Bluetooth base)."""
    if len(b) == 2:
        return f"{int.from_bytes(b, 'little'):04x}"
    h = b[::-1].hex()
    u = f"{h[:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:]}"
    if u.endswith(BASE_UUID_TAIL) and u.startswith("0000"):
        return u[4:8]
    return u


def mtu_req(mtu):
    return struct.pack("<BH", MTU_REQ, mtu)


def read_by_group_type(start, end, uuid16=PRIMARY_SERVICE):
    return struct.pack("<BHHH", READ_BY_GROUP_REQ, start, end, uuid16)


def read_by_type(start, end, uuid16=CHARACTERISTIC):
    return struct.pack("<BHHH", READ_BY_TYPE_REQ, start, end, uuid16)


def find_info(start, end):
    return struct.pack("<BHH", FIND_INFO_REQ, start, end)


def read(handle):
    return struct.pack("<BH", READ_REQ, handle)


def read_blob(handle, offset):
    return struct.pack("<BHH", READ_BLOB_REQ, handle, offset)


def write_req(handle, value):
    return struct.pack("<BH", WRITE_REQ, handle) + bytes(value)


def write_cmd(handle, value):
    return struct.pack("<BH", WRITE_CMD, handle) + bytes(value)


def error_rsp(opcode, handle, code):
    return struct.pack("<BBHB", ERROR, opcode, handle, code)


def parse_error(pdu):
    _op, req, handle, code = struct.unpack_from("<BBHB", pdu)
    return AttError(code, req, handle)


def parse_group_rsp(pdu):
    """Read By Group Type response -> [(start, end, uuid)]."""
    n, out = pdu[1], []
    for i in range(2, len(pdu) - n + 1, n):
        start, end = struct.unpack_from("<HH", pdu, i)
        out.append((start, end, uuid_str(pdu[i + 4:i + n])))
    return out


def parse_type_rsp(pdu):
    """Read By Type response -> [(handle, value)]."""
    n, out = pdu[1], []
    for i in range(2, len(pdu) - n + 1, n):
        out.append((struct.unpack_from("<H", pdu, i)[0], pdu[i + 2:i + n]))
    return out


def parse_find_info_rsp(pdu):
    """Find Information response -> [(handle, uuid)]."""
    size = 4 if pdu[1] == 1 else 18
    return [(struct.unpack_from("<H", pdu, i)[0], uuid_str(pdu[i + 2:i + size]))
            for i in range(2, len(pdu) - size + 1, size)]


def parse_char_decl(handle, value):
    """Characteristic declaration -> dict(decl, props, handle, uuid)."""
    props, vh = struct.unpack_from("<BH", value)
    return {"decl": handle, "props": props, "handle": vh, "uuid": uuid_str(value[3:])}


# ----------------------------------------------------------------- client ---

class Client:
    def __init__(self, sock, timeout=30.0):
        self.sock = sock
        self.timeout = timeout
        self.mtu = DEFAULT_MTU
        self.queue = []          # (handle, value) notifications waiting

    def fileno(self):
        return self.sock.fileno()

    def send(self, pdu):
        self.sock.send(pdu)

    def recv(self, timeout):
        r, _, _ = select.select([self.sock], [], [], timeout)
        if not r:
            return None
        try:
            pdu = self.sock.recv(1024)
        except (ConnectionError, OSError) as e:
            raise Closed(getattr(e, "errno", 0), "the device disconnected") from None
        if not pdu:
            raise Closed(0, "the device disconnected")
        return pdu

    def incoming(self, pdu):
        """Something the device sent on its own. Returns (handle, value) for a
        notification/indication, else None."""
        op = pdu[0]
        if op in (NOTIFY, INDICATE) and len(pdu) >= 3:
            if op == INDICATE:
                self.send(bytes([CONFIRM]))
            return struct.unpack_from("<H", pdu, 1)[0], pdu[3:]
        if op == MTU_REQ and len(pdu) >= 3:
            self.send(struct.pack("<BH", MTU_RSP, OUR_MTU))
            self.mtu = max(DEFAULT_MTU, min(OUR_MTU, struct.unpack_from("<H", pdu, 1)[0]))
        elif op in PEER_REQUESTS:   # our database is empty
            handle = struct.unpack_from("<H", pdu, 1)[0] if len(pdu) >= 3 else 0
            code = E_NOT_FOUND if op in (0x04, 0x06, 0x08, 0x10) else E_NOT_SUPPORTED
            self.send(error_rsp(op, handle, code))
        return None

    def request(self, pdu, timeout=None):
        """Send a request; the response PDU (AttError for an error response)."""
        self.send(pdu)
        want = pdu[0] + 1
        left = self.timeout if timeout is None else timeout
        end = time.monotonic() + left
        while True:
            rsp = self.recv(max(0.0, end - time.monotonic()))
            if rsp is None:
                raise TimeoutError("the device did not answer")
            if rsp[0] == want:
                return rsp
            if rsp[0] == ERROR and len(rsp) >= 5 and rsp[1] == pdu[0]:
                raise parse_error(rsp)
            note = self.incoming(rsp)
            if note:
                self.queue.append(note)

    # ---- GATT procedures
    def exchange_mtu(self):
        try:
            rsp = self.request(mtu_req(OUR_MTU))
            self.mtu = max(DEFAULT_MTU, min(OUR_MTU, struct.unpack_from("<H", rsp, 1)[0]))
        except AttError:
            pass
        return self.mtu

    def _all(self, make, parse_rsp, start, end):
        out = []
        while start <= end:
            try:
                items = parse_rsp(self.request(make(start, end)))
            except AttError as e:
                if e.code == E_NOT_FOUND:
                    break
                raise
            if not items:
                break
            out += items
            last = items[-1][1] if make is read_by_group_type else items[-1][0]
            if last >= end or last < start:
                break
            start = last + 1
        return out

    def services(self):
        return self._all(read_by_group_type, parse_group_rsp, 1, 0xFFFF)

    def characteristics(self, start, end):
        return [parse_char_decl(h, v) for h, v in
                self._all(read_by_type, parse_type_rsp, start, end) if len(v) >= 5]

    def descriptors(self, start, end):
        return self._all(find_info, parse_find_info_rsp, start, end)

    def read(self, handle):
        return self.request(read(handle))[1:]

    def read_long(self, handle, limit=8192):
        value = self.read(handle)
        while len(value) >= self.mtu - 1 and len(value) < limit:
            try:
                part = self.request(read_blob(handle, len(value)))[1:]
            except AttError as e:
                if e.code in (E_NOT_LONG, 0x07):   # 0x07: invalid offset = the end
                    break
                raise
            if not part:
                break
            value += part
            if len(part) < self.mtu - 1:
                break
        return value

    def write(self, handle, value):
        self.request(write_req(handle, value))

    def write_command(self, handle, value):
        self.send(write_cmd(handle, value))
