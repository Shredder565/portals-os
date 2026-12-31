"""mice.py - wireless mouse receivers for tests/usb/mouse-test.py, on usbredir.py. Their descriptors are written for the test, in
the ways real receivers differ: which report ID moves the pointer, what comes before it, and what the firmware left behind."""
import struct
from usbredir import Device, devdesc, config, iface, endpoint

KBD = bytes.fromhex("05010906a101050719e029e71500250175019508810295017508810195067508150025650507190029658100c0")


def mouse(rid, bits=16, wheel=True):
    """a mouse collection: 5 buttons, X, Y, wheel; report ID rid (0: none)"""
    d = "05010902a101" + ("85%02x" % rid if rid else "") + "0901a100" + "05091901290515002501950575018102" + "950175038101"
    d += {16: "050109300931160180 26ff7f75109502 8106", 12: "050109300931 1601f8 26ff07 750c 9502 8106", 8: "0501093009311581257f750895028106"}[bits]
    return bytes.fromhex((d + ("09381581257f750895018106" if wheel else "") + "c0c0").replace(" ", ""))


# an absolute pointer nobody uses, before the mouse (report ID 1)
ABS = bytes.fromhex("05010901a1018501" "0901a100" "05091901290315002501950375018102" "950175058101" "0501093009311500 26ff7f 751095028102 c0c0".replace(" ", ""))
CONSUMER = bytes.fromhex("050c0901a1018503" "1501 268c02 1901 2a8c02 7510 9502 8100 c0".replace(" ", ""))
VENDOR = bytes.fromhex("0600ff0901a1018510" "7508 9506 1500 26ff00 0901 8100 0901 9100 c0".replace(" ", ""))
# the buttons in a report of their own
SPLIT = bytes.fromhex("05010902a1010901a100" "8505" "05091901290515002501950575018102" "950175038101" "8506" "050109300931160180 26ff7f75109502 8106" "c0c0".replace(" ", ""))


class Receiver(Device):
    """interface 0: a boot keyboard, interface 1: the mouse (boot-capable)"""
    device = devdesc(0x1209, 0x0001, mps0=8)
    sub, proto = 1, 2
    stuck = False                      # stays in the boot protocol until told otherwise ("firmware left it so")
    deaf = False                       # ... and ignores being told

    def __init__(self, path):
        super().__init__(path)
        self.boot = self.stuck
        self.asked = []
        hid = lambda r: struct.pack("<BBHBBBH", 9, 0x21, 0x0111, 0, 1, 0x22, len(r))
        self.config = config(iface(0, 0, 1, 3, 1, 1) + hid(KBD) + endpoint(0x81, 3, 8, 8) + iface(1, 0, 1, 3, self.sub, self.proto) + hid(self.rdesc) + endpoint(0x82, 3, 20, 2), 2)

    def control(self, rt, req, value, index, length, data):
        if rt == 0x81 and req == 6 and value >> 8 == 0x22:
            return KBD if index == 0 else self.rdesc
        if rt == 0x21 and req == 0x0B and index == 1:
            self.asked.append(value)
            if not self.deaf:
                self.boot = value == 0
            return b""
        if rt == 0x21 and req in (9, 0x0A, 0x0B):
            return b""
        return None

    def move(self, dx, dy, btn=0):
        self.interrupt(0x82, struct.pack("<Bbb", btn, dx, dy) + b"\0" * 5 if self.boot else self.report(dx, dy, btn))

    def report(self, dx, dy, btn):
        return struct.pack("<BBhhb", self.rid, btn, dx, dy, 0)


class Plain(Receiver):
    strings = {1: "Portals tests", 2: "Receiver"}
    rid, rdesc = 2, mouse(2) + CONSUMER + VENDOR


class TwelveBit(Receiver):
    strings = {1: "Portals tests", 2: "Receiver 12 bit"}
    rid, rdesc = 2, mouse(2, 12) + CONSUMER

    def report(self, dx, dy, btn):
        v = (dx & 0xFFF) | (dy & 0xFFF) << 12
        return bytes([2, btn]) + v.to_bytes(3, "little") + b"\0"


class AbsFirst(Receiver):
    strings = {1: "Portals tests", 2: "Receiver with two pointers"}
    rid, rdesc = 2, ABS + mouse(2) + CONSUMER


class Split(Receiver):
    strings = {1: "Portals tests", 2: "Receiver, buttons apart"}
    rid, rdesc = 6, SPLIT

    def report(self, dx, dy, btn):
        if btn != getattr(self, "b", 0):
            self.b = btn
            self.interrupt(0x82, bytes([5, btn]))
        return struct.pack("<Bhh", 6, dx, dy)


class Stuck(Receiver):
    strings = {1: "Portals tests", 2: "Receiver the BIOS used"}
    rid, rdesc, stuck = 2, mouse(2) + CONSUMER, True


class Deaf(Stuck):
    strings = {1: "Portals tests", 2: "Receiver that does not listen"}
    deaf = True


ALL = [Plain, TwelveBit, AbsFirst, Split, Stuck, Deaf]
