"""Classic (BR/EDR) HID: what BlueZ's input plugin does.

  SDP    ask the device for its HID record (report descriptor, country,
         subclass) and its Device ID record (vendor, product), once, after
         pairing; the result is kept with the bond.
  HIDP   with the control (PSM 17) and interrupt (PSM 19) L2CAP channels
         connected, HIDPCONNADD hands both to the kernel's HIDP driver,
         which creates the HID device and does the rest.
"""
import ctypes
import struct

PSM_SDP, PSM_HID_CONTROL, PSM_HID_INTERRUPT = 1, 17, 19
UUID_HID, UUID_DEVICE_ID = 0x1124, 0x1200
HIDPCONNADD = 0x400448C8            # _IOW('H', 200, int)

SEARCH_ATTR_REQ, SEARCH_ATTR_RSP, SDP_ERROR = 0x06, 0x07, 0x01


class SdpError(Exception):
    pass


# -------------------------------------------------------- SDP data elements ---

def _size(desc, data, i):
    """(length, header size) of the data element whose descriptor is at i."""
    idx = desc & 7
    if idx < 5:
        return (1, 2, 4, 8, 16)[idx] if desc >> 3 else 0, 1
    n = (1, 2, 4)[idx - 5]
    return int.from_bytes(data[i + 1:i + 1 + n], "big"), 1 + n


def parse_element(data, i=0):
    """One data element at data[i] -> (value, next index). Integers and
    16/32-bit UUIDs become int, 128-bit UUIDs bytes, text bytes,
    sequences/alternatives lists."""
    desc = data[i]
    kind = desc >> 3
    n, head = _size(desc, data, i)
    start, end = i + head, i + head + n
    if end > len(data):
        raise SdpError("truncated SDP data")
    raw = data[start:end]
    if kind == 0:
        return None, end
    if kind == 1 or (kind == 3 and n in (2, 4)):
        return int.from_bytes(raw, "big"), end
    if kind == 2:
        return int.from_bytes(raw, "big", signed=True), end
    if kind == 5:
        return bool(raw[0]), end
    if kind in (6, 7):
        out, j = [], start
        while j < end:
            v, j = parse_element(data, j)
            out.append(v)
        return out, end
    return bytes(raw), end           # 128-bit UUID, text, URL


def as_record(value):
    """A record (a sequence of attribute id, value pairs) -> {id: value}."""
    return {value[k]: value[k + 1] for k in range(0, len(value) - 1, 2)}


def records(data):
    """Attribute lists (a sequence of records) -> [(record dict, record bytes)]."""
    desc = data[0]
    if desc >> 3 != 6:
        raise SdpError("SDP attribute lists are not a sequence")
    n, head = _size(desc, data, 0)
    out, i, end = [], head, min(len(data), head + n)
    while i < end:
        value, j = parse_element(data, i)
        if isinstance(value, list):
            out.append((as_record(value), bytes(data[i:j])))
        i = j
    return out


def search_attr_request(tid, uuid16, cont=b""):
    params = (bytes([0x35, 3, 0x19]) + struct.pack(">H", uuid16) +     # pattern: one UUID16
              struct.pack(">H", 0xFFFF) +                               # max attribute bytes
              bytes([0x35, 5, 0x0A]) + struct.pack(">I", 0x0000FFFF) +  # all attributes
              bytes([len(cont)]) + cont)
    return struct.pack(">BHH", SEARCH_ATTR_REQ, tid, len(params)) + params


def parse_search_attr_response(pdu):
    """-> (attribute list bytes, continuation state)."""
    pid, _tid, plen = struct.unpack_from(">BHH", pdu)
    if pid == SDP_ERROR:
        raise SdpError(f"SDP error {struct.unpack_from('>H', pdu, 5)[0]:#x}")
    if pid != SEARCH_ATTR_RSP or len(pdu) < 5 + plen:
        raise SdpError("bad SDP response")
    n = struct.unpack_from(">H", pdu, 5)[0]
    lists = pdu[7:7 + n]
    clen = pdu[7 + n]
    return lists, pdu[8 + n:8 + n + clen]


def query(sock, uuid16, limit=32):
    """Service Search Attribute over a connected (blocking) SDP socket
    -> [(record dict, record bytes)]."""
    data, cont = b"", b""
    for tid in range(1, limit + 1):
        sock.send(search_attr_request(tid, uuid16, cont))
        part, cont = parse_search_attr_response(sock.recv(4096))
        data += part
        if not cont:
            return records(data) if data else []
    raise SdpError("SDP response too long")


# -------------------------------------------------------------------- HID ---

def hid_info(hid_records, device_id_records=()):
    """The HID and Device ID records -> what HIDPCONNADD needs (JSON-able),
    or None when there is no HID record with a report descriptor."""
    for rec in hid_records:
        descriptor = b""
        for item in rec.get(0x0206) or []:
            if isinstance(item, list) and len(item) >= 2 and item[0] == 0x22:
                descriptor = item[1]
                break
        if not descriptor:
            continue
        info = {"descriptor": descriptor.hex(), "parser": rec.get(0x0201, 0x0111),
                "subclass": rec.get(0x0202, 0), "country": rec.get(0x0203, 0),
                "vendor": 0, "product": 0, "version": 0, "vendor_source": 0}
        for d in device_id_records:
            if 0x0201 in d:
                info.update(vendor=d.get(0x0201, 0), product=d.get(0x0202, 0),
                            version=d.get(0x0203, 0), vendor_source=d.get(0x0205, 0))
                break
        return info
    return None


class ConnAddReq(ctypes.Structure):     # struct hidp_connadd_req
    _fields_ = [("ctrl_sock", ctypes.c_int), ("intr_sock", ctypes.c_int),
                ("parser", ctypes.c_uint16), ("rd_size", ctypes.c_uint16),
                ("rd_data", ctypes.c_void_p), ("country", ctypes.c_uint8),
                ("subclass", ctypes.c_uint8), ("vendor", ctypes.c_uint16),
                ("product", ctypes.c_uint16), ("version", ctypes.c_uint16),
                ("flags", ctypes.c_uint32), ("idle_to", ctypes.c_uint32),
                ("name", ctypes.c_char * 128)]


def connadd_request(ctrl_fd, intr_fd, info, name):
    """(request bytes, descriptor buffer); keep the buffer alive until the
    ioctl returns (the request points into it)."""
    rd = bytes.fromhex(info["descriptor"])
    buf = ctypes.create_string_buffer(rd, len(rd))
    flags = 0    # the kernel accepts only VIRTUAL_CABLE_UNPLUG and BOOT_PROTOCOL_MODE here
    req = ConnAddReq(ctrl_fd, intr_fd, info.get("parser", 0x0111), len(rd),
                     ctypes.addressof(buf), info.get("country", 0), info.get("subclass", 0),
                     info.get("vendor", 0), info.get("product", 0), info.get("version", 0),
                     flags, 0, name.encode()[:127])
    return bytes(req), buf
