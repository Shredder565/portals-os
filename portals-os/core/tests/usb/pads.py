"""pads.py - game controllers for tests/usb/pad-test.py, on usbredir.py: a generic HID pad, an Xbox 360 pad with a cable, an Xbox
One pad (GIP), a DualShock 4 and a DualSense. They answer like the real ones as far as our drivers talk to them, and
keep what the guest sent (motors, start-up commands)."""
import re
import os
import struct
from usbredir import Device, devdesc, config, iface, endpoint

HERE = os.path.dirname(os.path.abspath(__file__))


def cdesc(name):
    t = open(os.path.join(HERE, "host", "pad_desc.h")).read()
    m = re.search(name + r"\[\] = \{(.*?)\}", t, re.S)
    return bytes(int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+|\b\d+\b", m.group(1)))


class HidPad(Device):
    ep_in, ep_out = 0x81, 0
    mps = 64

    def __init__(self, path):
        super().__init__(path)
        self.motors = None                      # (big, small)
        hid = struct.pack("<BBHBBBH", 9, 0x21, 0x0111, 0, 1, 0x22, len(self.rdesc))
        eps = endpoint(self.ep_in, 3, self.mps, 1) + (endpoint(self.ep_out, 3, self.mps, 1) if self.ep_out else b"")
        self.config = config(iface(0, 0, 2 if self.ep_out else 1, 3, 0, 0) + hid + eps, 1)

    def control(self, rt, req, value, index, length, data):
        if rt == 0x81 and req == 6 and value >> 8 == 0x22:
            return self.rdesc
        if rt == 0x21 and req in (0x0A, 0x0B):
            return b""
        if rt == 0x21 and req == 9:
            self.out(0, data)
            return b""
        return None

    def report(self, data):
        self.interrupt(self.ep_in, bytes(data))


class Generic(HidPad):
    device = devdesc(0x0079, 0x0006)
    strings = {1: "Portals tests", 2: "Generic USB Joystick"}
    rdesc = cdesc("desc_generic")

    def state(self, x=128, y=128, z=128, rz=128, hat=0, btn=0):
        self.report([x, y, z, rz, hat | (btn & 15) << 4, btn >> 4])


class DS4(HidPad):
    device = devdesc(0x054C, 0x09CC)
    strings = {1: "Sony Interactive Entertainment", 2: "Wireless Controller"}
    rdesc = cdesc("desc_ds4")
    ep_in, ep_out = 0x84, 0x03

    def out(self, ep, d):
        if len(d) >= 11 and d[0] == 5 and d[1] & 1:
            self.motors = (d[5], d[4])

    def state(self, lx=128, ly=128, rx=128, ry=128, hat=8, b0=0, b1=0, b2=0, l2=0, r2=0):
        r = bytearray(64)
        r[0:10] = bytes([1, lx, ly, rx, ry, hat | b0 << 4, b1, b2, l2, r2])
        r[30] = 0x1B
        self.report(r)


class DS5(HidPad):
    device = devdesc(0x054C, 0x0CE6)
    strings = {1: "Sony Interactive Entertainment", 2: "Wireless Controller"}
    rdesc = cdesc("desc_ds4")
    ep_in, ep_out = 0x84, 0x03

    def out(self, ep, d):
        if len(d) >= 47 and d[0] == 2 and d[1] & 1:
            self.motors = (d[4], d[3])

    def state(self, lx=128, ly=128, rx=128, ry=128, hat=8, b0=0, b1=0, b2=0, l2=0, r2=0):
        r = bytearray(64)
        r[0:11] = bytes([1, lx, ly, rx, ry, l2, r2, 0, hat | b0 << 4, b1, b2])
        r[53] = 0x08
        self.report(r)


class X360(Device):
    device = devdesc(0x045E, 0x028E, (0xFF, 0xFF, 0xFF), 8, ver=0x0114)
    strings = {1: "(c)Microsoft Corporation", 2: "Controller"}
    config = config(iface(0, 0, 2, 0xFF, 0x5D, 1) + bytes([17, 0x21, 0, 1, 1, 0x25, 0x81, 0x14, 0, 0, 0, 0, 0x13, 1, 8, 0, 0]) +
                    endpoint(0x81, 3, 32, 4) + endpoint(0x01, 3, 32, 8), 1)

    def __init__(self, path):
        super().__init__(path)
        self.motors, self.led = None, None

    def out(self, ep, d):
        if d[:3] == b"\x00\x08\x00":
            self.motors = (d[3], d[4])
        elif d[:2] == b"\x01\x03":
            self.led = d[2]

    def state(self, btn=0, lt=0, rt=0, lx=0, ly=0, rx=0, ry=0):
        self.interrupt(0x81, struct.pack("<BBHBBhhhh", 0, 20, btn, lt, rt, lx, ly, rx, ry) + b"\0" * 6)


class XOne(Device):
    device = devdesc(0x045E, 0x02EA, (0xFF, 0x47, 0xD0), 64, ver=0x0408)
    strings = {1: "Microsoft", 2: "Controller"}
    config = config(iface(0, 0, 2, 0xFF, 0x47, 0xD0) + endpoint(0x02, 3, 64, 4) + endpoint(0x82, 3, 64, 4) +
                    iface(1, 0, 0, 0xFF, 0x47, 0xD0) + iface(1, 1, 2, 0xFF, 0x47, 0xD0) + endpoint(0x03, 1, 228, 1) + endpoint(0x83, 1, 64, 1), 2)

    def __init__(self, path):
        super().__init__(path)
        self.on, self.motors, self.acks = False, None, []

    def out(self, ep, d):
        if d[0] == 5 and d[1] == 0x20:
            self.on = d[4] == 0
        elif d[0] == 9 and len(d) >= 13:
            self.motors = (d[8], d[9])
        elif d[0] == 1:
            self.acks.append((d[2], d[5]))

    def state(self, b0=0, b1=0, lt=0, rt=0, lx=0, ly=0, rx=0, ry=0):
        if self.on:                             # it sends nothing before the power-on command
            self.interrupt(0x82, struct.pack("<BBBBBBHHhhhh", 0x20, 0, 9, 14, b0, b1, lt, rt, lx, ly, rx, ry))

    def guide(self, down, seq):
        self.interrupt(0x82, bytes([7, 0x30, seq, 2, 1 if down else 0, 0x5B]))
