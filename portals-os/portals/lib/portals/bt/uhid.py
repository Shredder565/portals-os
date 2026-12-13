"""/dev/uhid: HID devices implemented in user space (linux/uhid.h).

We write UHID_CREATE2 (name, ids, report descriptor), then UHID_INPUT2 for
every input report; the kernel's HID drivers (hid-generic, hid-logitech,
hid-apple, ...) turn them into input events. The kernel writes back
OUTPUT (keyboard LEDs), GET_REPORT and SET_REPORT requests.
"""
import os
import struct

DESTROY, START, STOP, OPEN, CLOSE, OUTPUT = 1, 2, 3, 4, 5, 6
GET_REPORT, GET_REPORT_REPLY, CREATE2, INPUT2, SET_REPORT, SET_REPORT_REPLY = 9, 10, 11, 12, 13, 14
FEATURE_REPORT, OUTPUT_REPORT, INPUT_REPORT = 0, 1, 2
DATA_MAX = 4096
EVENT_SIZE = 4 + 4372          # sizeof(struct uhid_event): the CREATE2 request is the largest
BUS_BLUETOOTH = 0x05
CREATE2_HEAD = struct.Struct("<I128s64s64sHHIIII")


def create2(name, phys, uniq, descriptor, vendor=0, product=0, version=0, country=0,
            bus=BUS_BLUETOOTH):
    if len(descriptor) > DATA_MAX:
        raise ValueError("report descriptor too large")
    head = CREATE2_HEAD.pack(CREATE2, name.encode()[:127], phys.encode()[:63],
                             uniq.encode()[:63], len(descriptor), bus, vendor, product,
                             version, country)
    return (head + descriptor).ljust(EVENT_SIZE, b"\0")


def input2(data):
    return struct.pack("<IH", INPUT2, len(data)) + bytes(data[:DATA_MAX])


def destroy():
    return struct.pack("<I", DESTROY)


def get_report_reply(rid, err, data=b""):
    return struct.pack("<IIHH", GET_REPORT_REPLY, rid, err, len(data)) + bytes(data)


def set_report_reply(rid, err):
    return struct.pack("<IIH", SET_REPORT_REPLY, rid, err)


def parse(ev):
    """An event read from /dev/uhid -> dict(type, ...)."""
    t = struct.unpack_from("<I", ev)[0]
    if t == OUTPUT:
        size, rtype = struct.unpack_from("<HB", ev, 4 + DATA_MAX)
        return {"type": t, "data": ev[4:4 + min(size, DATA_MAX)], "rtype": rtype}
    if t == GET_REPORT:
        rid, rnum, rtype = struct.unpack_from("<IBB", ev, 4)
        return {"type": t, "id": rid, "rnum": rnum, "rtype": rtype}
    if t == SET_REPORT:
        rid, rnum, rtype, size = struct.unpack_from("<IBBH", ev, 4)
        return {"type": t, "id": rid, "rnum": rnum, "rtype": rtype,
                "data": ev[12:12 + min(size, DATA_MAX)]}
    return {"type": t}


class Device:
    """One opened /dev/uhid file = one HID device."""

    def __init__(self, fd):
        self.fd = fd
        self.created = False

    @classmethod
    def open(cls, path="/dev/uhid"):
        return cls(os.open(path, os.O_RDWR | os.O_CLOEXEC))

    def fileno(self):
        return self.fd

    def write(self, ev):
        os.write(self.fd, ev)

    def create(self, **kw):
        self.write(create2(**kw))
        self.created = True

    def input(self, data):
        self.write(input2(data))

    def read(self):
        return parse(os.read(self.fd, EVENT_SIZE))

    def close(self):
        if self.fd is None:
            return
        try:
            if self.created:
                self.write(destroy())
        except OSError:
            pass
        os.close(self.fd)
        self.fd = None
