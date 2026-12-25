"""uacdev.py - USB sound devices for tests, on usbredir.py (QEMU's own usb-audio is a full-speed class 1.0 output only):

  Headset   full speed, class 1.0: stereo 16-bit playback (44.1 / 48 kHz, the endpoint's sampling frequency control, synchronous),
            mono 16-bit microphone at 16 / 48 kHz, volume and mute units
  Dac       high speed, class 2.0: asynchronous playback with an explicit feedback endpoint, 24-bit in 4 bytes, clock source
            44.1 / 48 / 96 kHz, and a stereo 24-bit microphone. Its crystal is off by `ppm`: it asks for that many
            more samples, and counts what it gets.

Played samples are kept (left channel, 16 bits); the microphones play a sine. Run as a program: C arrays of the
descriptors for the host tests."""
import math
import struct
import sys
import time
from usbredir import Device, devdesc, config, iface, endpoint, FULL, HIGH


def cs(sub, body):
    return bytes([3 + len(body), 0x24, sub]) + body


def le3(v):
    return struct.pack("<I", v)[:3]


class Sound(Device):
    def __init__(self, path=""):
        super().__init__(path)
        self.pcm = []                   # (time, [samples]) per packet
        self.rate_out = self.rate_in = 48000
        self.mute = None
        self.vol = {}
        self.phase = 0.0
        self.tone_in = 1000.0
        self.pkts = 0
        self.frames = 0
        self.on = False

    def sine(self, n, rate):
        out = []
        for _ in range(n):
            out.append(int(12000 * math.sin(self.phase)))
            self.phase += 2 * math.pi * self.tone_in / rate
        self.phase %= 2 * math.pi
        return out

    def heard(self, since=0.0):
        r = []
        for t, s in list(self.pcm):
            if t >= since:
                r += s
        return r


class Headset(Sound):
    speed = FULL
    device = devdesc(0x0D8C, 0x0014, mps0=8)
    strings = {1: "Portals tests", 2: "USB PnP Headset"}
    # 1 USB in -> 5 volume -> 2 headphones;  3 microphone -> 6 volume -> 4 USB out
    _u = (cs(2, struct.pack("<BHBBHBB", 1, 0x0101, 0, 2, 3, 0, 0)) + cs(3, struct.pack("<BHBBB", 2, 0x0302, 0, 5, 0)) +
          cs(2, struct.pack("<BHBBHBB", 3, 0x0402, 0, 1, 0, 0, 0)) + cs(3, struct.pack("<BHBBB", 4, 0x0101, 0, 6, 0)) +
          cs(6, bytes([5, 1, 1, 0x01, 0x02, 0x02, 0])) + cs(6, bytes([6, 3, 1, 0x03, 0x00, 0])))
    _ac = cs(1, struct.pack("<HHB", 0x0100, 10 + len(_u), 2) + bytes([1, 2])) + _u
    config = config(iface(0, 0, 0, 1, 1, 0) + _ac +
                    iface(1, 0, 0, 1, 2, 0) + iface(1, 1, 1, 1, 2, 0) + cs(1, bytes([1, 1, 1, 0])) +
                    cs(2, bytes([1, 2, 2, 16, 2]) + le3(44100) + le3(48000)) + endpoint(0x01, 0x0D, 192, 1, b"\0\0") + bytes([7, 0x25, 1, 1, 0, 0, 0]) +
                    iface(2, 0, 0, 1, 2, 0) + iface(2, 1, 1, 1, 2, 0) + cs(1, bytes([4, 1, 1, 0])) +
                    cs(2, bytes([1, 1, 2, 16, 2]) + le3(16000) + le3(48000)) + endpoint(0x82, 0x0D, 96, 1, b"\0\0") + bytes([7, 0x25, 1, 1, 0, 0, 0]), 3)

    def control(self, rt, req, value, index, length, data):
        if rt == 0x22 and req == 1 and value == 0x0100:
            r = data[0] | data[1] << 8 | data[2] << 16
            if index & 0x80:
                self.rate_in = r
            else:
                self.rate_out = r
            self.note("rate %02x %d" % (index, r))
            return b""
        unit, cs_ = index >> 8, value >> 8
        if rt == 0xA1 and cs_ == 2:
            return {0x81: struct.pack("<h", self.vol.get((unit, value & 255), -2560)), 0x82: struct.pack("<h", -9600), 0x83: struct.pack("<h", 0 if unit == 5 else 5888),
                    0x84: struct.pack("<h", 256)}.get(req)
        if rt == 0x21 and req == 1 and cs_ == 2:
            self.vol[(unit, value & 255)] = struct.unpack("<h", data)[0]
            return b""
        if rt == 0x21 and req == 1 and cs_ == 1:
            if unit == 5:
                self.mute = data[0]
            return b""
        return None

    def iso_out(self, ep, d):
        self.pkts += 1
        self.frames += len(d) // 4
        self.pcm.append((time.time(), list(struct.unpack("<%dh" % (len(d) // 2), d[:len(d) & ~1]))[0::2]))

    def iso_in(self, ep, n):
        k = (n + 1) * self.rate_in // 1000 - n * self.rate_in // 1000
        return struct.pack("<%dh" % k, *self.sine(k, self.rate_in))


class Dac(Sound):
    speed = HIGH
    device = devdesc(0x1235, 0x8210, cls=(0xEF, 2, 1))
    strings = {1: "Portals tests", 2: "Async Studio DAC"}
    # clock 10; 1 USB in -> 5 volume -> 2 speaker;  3 line -> 4 USB out
    _u = (cs(0x0A, bytes([10, 3, 7, 0, 0])) +
          cs(2, struct.pack("<BHBBBIBHB", 1, 0x0101, 0, 10, 2, 3, 0, 0, 0)) + cs(6, struct.pack("<BBIIIB", 5, 1, 0x3, 0xC, 0xC, 0)) +
          cs(3, struct.pack("<BHBBBHB", 2, 0x0301, 0, 5, 10, 0, 0)) +
          cs(2, struct.pack("<BHBBBIBHB", 3, 0x0201, 0, 10, 2, 3, 0, 0, 0)) + cs(3, struct.pack("<BHBBBHB", 4, 0x0101, 0, 3, 10, 0, 0)))
    _ac = cs(1, struct.pack("<HBHB", 0x0200, 8, 9 + len(_u), 0)) + _u
    config = config(bytes([8, 11, 0, 3, 1, 0, 0x20, 0]) + iface(0, 0, 0, 1, 1, 0x20) + _ac +
                    iface(1, 0, 0, 1, 2, 0x20) + iface(1, 1, 2, 1, 2, 0x20) + cs(1, struct.pack("<BBBIBIB", 1, 0, 1, 1, 2, 3, 0)) + cs(2, bytes([1, 4, 24])) +
                    endpoint(0x01, 0x05, 104, 1) + bytes([8, 0x25, 1, 0, 0, 0, 0, 0]) + endpoint(0x81, 0x11, 4, 4) +
                    iface(2, 0, 0, 1, 2, 0x20) + iface(2, 1, 1, 1, 2, 0x20) + cs(1, struct.pack("<BBBIBIB", 4, 0, 1, 1, 2, 3, 0)) + cs(2, bytes([1, 3, 24])) +
                    endpoint(0x82, 0x05, 312, 4) + bytes([8, 0x25, 1, 0, 0, 0, 0, 0]), 3)

    def __init__(self, path="", ppm=6000):
        super().__init__(path)
        self.ppm = ppm
        self.rate = 44100
        self.garbage = False            # feedback values that make no sense
        self.fb = 0

    def control(self, rt, req, value, index, length, data):
        unit, cs_ = index >> 8, value >> 8
        if unit == 10 and cs_ == 1:
            if rt == 0xA1 and req == 2:
                return struct.pack("<H", 3) + b"".join(struct.pack("<III", r, r, 0) for r in (44100, 48000, 96000))
            if rt == 0xA1 and req == 1:
                return struct.pack("<I", self.rate)
            if rt == 0x21 and req == 1:
                self.rate = struct.unpack("<I", data)[0]
                self.rate_in = self.rate_out = self.rate
                self.note("clock %d" % self.rate)
                return b""
        if unit == 5 and cs_ == 2:
            if rt == 0xA1 and req == 2:
                return struct.pack("<Hhhh", 1, -32512, 0, 256)
            if rt == 0x21:
                self.vol[(unit, value & 255)] = struct.unpack("<h", data)[0]
                return b""
        if unit == 5 and cs_ == 1 and rt == 0x21:
            self.mute = data[0]
            return b""
        return None

    def wanted(self):
        return self.rate * (1 + self.ppm / 1e6) / 8000

    def iso_out(self, ep, d):
        n = len(d) // 8
        self.pkts += 1
        self.frames += n
        self.pcm.append((time.time(), [v >> 16 for v in struct.unpack("<%di" % (2 * n), d[:8 * n])[0::2]]))

    def iso_in(self, ep, n):
        if ep == 0x81:
            self.fb += 1
            return struct.pack("<I", 0x12345678 if self.garbage else int(self.wanted() * 65536))
        k = (n + 1) * self.rate // 1000 - n * self.rate // 1000
        return b"".join(struct.pack("<i", v << 16)[1:] * 2 for v in self.sine(k, self.rate))


if __name__ == "__main__":
    for name, c in (("cfg_headset", Headset), ("cfg_dac", Dac)):
        print("static const unsigned char %s[] = { %s };" % (name, ", ".join("0x%02X" % b for b in c.config)))
