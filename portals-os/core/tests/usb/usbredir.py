"""usbredir.py - a USB device in Python for QEMU's "-device usb-redir": QEMU connects to a socket and speaks the usbredir
protocol (0.7), we answer as the device would. The guest sees ordinary USB traffic on whatever controller the
usb-redir device sits on, so drivers for devices QEMU cannot emulate run unchanged.

    class Pad(Device): ...        # descriptors, control(), out(), iso_out(), iso_in()
    dev = Pad(path); dev.plug()   # path: the chardev's listening socket;  dev.unplug() pulls it out
"""
import socket
import struct
import threading
import time

HELLO, CONNECT, DISCONNECT, RESET, IFINFO, EPINFO, SETCFG, GETCFG, CFGST, SETALT, GETALT, ALTST = range(12)
ISO_START, ISO_STOP, ISO_ST, INT_START, INT_STOP, INT_ST = range(12, 18)
CANCEL = 21
CONTROL, BULK, ISO, INTR = 100, 101, 102, 103
CAPS = 1 << 1 | 1 << 4 | 1 << 5 | 1 << 6           # device version, ep_info max packet size, 64-bit ids, 32-bit bulk length (xHCI wants them)
LOW, FULL, HIGH = 0, 1, 2


def ep_index(addr):
    return (addr & 15) | (16 if addr & 0x80 else 0)


class Device:
    speed = FULL
    device = b""           # device descriptor (18 bytes)
    config = b""           # configuration descriptor, everything
    strings = {}

    def __init__(self, path):
        self.path = path
        self.sock = None
        self.lock = threading.Lock()
        self.alts = {}
        self.cfg = 0
        self.isoid = 0
        self.streams = {}      # endpoint -> thread's stop event
        self.polled = set()
        self.waiting = {}            # endpoint -> the report the guest has not fetched because it does not listen yet
        self.log = []          # what the guest asked: (time, text)

    # ---- what a device overrides ----
    def control(self, rt, req, value, index, length, data):
        """class and vendor requests: bytes for IN, b"" for a good OUT, None = STALL"""
        return None

    def out(self, ep, data):
        pass

    def iso_out(self, ep, data):
        pass

    def iso_in(self, ep, n):
        """the next packet of an isochronous IN endpoint; n: packet number"""
        return b""

    def alt_changed(self, iface, alt):
        pass

    # ---- plumbing ----
    def note(self, t):
        self.log.append((time.time(), t))

    def send(self, typ, body, pid=0):
        with self.lock:
            if self.sock:
                try:
                    self.sock.sendall(struct.pack("<IIQ", typ, len(body), pid) + body)
                except OSError:
                    pass

    def plug(self):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        end = time.time() + 20
        while True:
            try:
                s.connect(self.path)
                break
            except OSError:
                if time.time() > end:
                    raise
                time.sleep(0.1)
        self.sock = s
        self.alts, self.cfg = {}, 0
        with self.lock:                             # the hello has a 32-bit id: the capabilities are not known yet
            s.sendall(struct.pack("<III", HELLO, 68, 0) + b"portals-test 1".ljust(64, b"\0") + struct.pack("<I", CAPS))
        threading.Thread(target=self._reader, args=(s,), daemon=True).start()

    def unplug(self):
        s, self.sock = self.sock, None
        for e in list(self.streams.values()):
            e.set()
        self.streams.clear()
        self.polled.clear()
        self.waiting.clear()
        if s:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            s.close()

    def parse(self):
        """interfaces and endpoints of the current alternate settings"""
        ifs, eps, o, cur = {}, {}, 0, None
        c = self.config
        while o + 2 <= len(c) and c[o] >= 2:
            if c[o + 1] == 4:
                num, alt = c[o + 2], c[o + 3]
                cur = num if self.alts.get(num, 0) == alt else None
                if cur is not None:
                    ifs[num] = (c[o + 5], c[o + 6], c[o + 7])
            elif c[o + 1] == 5 and cur is not None:
                eps[c[o + 2]] = (c[o + 3] & 3, c[o + 6], cur, (struct.unpack_from("<H", c, o + 4)[0]))
            o += c[o]
        return ifs, eps

    def info(self):
        ifs, eps = self.parse()
        if not self.cfg:
            eps = {}
        n = sorted(ifs)
        pad = lambda v: bytes(v).ljust(32, b"\0")
        self.send(IFINFO, struct.pack("<I", len(n)) + pad(n) + pad(ifs[i][0] for i in n) + pad(ifs[i][1] for i in n) + pad(ifs[i][2] for i in n))
        typ, iv, ifn, mps = bytearray(b"\xff" * 32), bytearray(32), bytearray(32), [0] * 32
        typ[0] = typ[16] = 0
        mps[0] = mps[16] = self.device[7]
        for a, (t, i, f, m) in eps.items():
            k = ep_index(a)
            typ[k], iv[k], ifn[k], mps[k] = t, i, f, m
        self.send(EPINFO, bytes(typ) + bytes(iv) + bytes(ifn) + struct.pack("<32H", *mps))

    def _recv(self, s, n):
        b = b""
        while len(b) < n:
            d = s.recv(n - len(b))
            if not d:
                raise OSError
            b += d
        return b

    def _reader(self, s):
        try:
            typ, ln, _ = struct.unpack("<III", self._recv(s, 12))
            self._recv(s, ln)
            self.info()
            d = self.device
            self.send(CONNECT, struct.pack("<BBBB", self.speed, d[4], d[5], d[6]) + d[8:10] + d[10:12] + d[12:14])
            while True:
                typ, ln, pid = struct.unpack("<IIQ", self._recv(s, 16))
                self._handle(typ, pid, self._recv(s, ln) if ln else b"")
        except OSError:
            pass

    def _handle(self, typ, pid, b):
        if typ == CONTROL:
            ep, req, rt, st, value, index, length = struct.unpack("<BBBBHHH", b[:10])
            r = self._control(rt, req, value, index, length, b[10:])
            ok = r is not None
            r = (r or b"")[:length]
            n = len(r) if rt & 0x80 else (length if ok else 0)
            self.send(CONTROL, struct.pack("<BBBBHHH", ep, req, rt, 0 if ok else 4, value, index, n) + (r if rt & 0x80 else b""), pid)
        elif typ == INTR:
            ep, st, n = struct.unpack("<BBH", b[:4])
            self.out(ep, b[4:])
            self.send(INTR, struct.pack("<BBH", ep, 0, n), pid)
        elif typ == BULK:
            ep, st, n, stream, _ = struct.unpack("<BBHIH", b[:10])
            self.send(BULK, struct.pack("<BBHIH", ep, 4, 0, stream, 0), pid)
        elif typ == ISO:
            self.iso_out(b[0], b[4:])
        elif typ == SETCFG:
            self.cfg = b[0]
            self.alts = {}
            self.info()
            self.send(CFGST, bytes([0, self.cfg]), pid)
        elif typ == GETCFG:
            self.send(CFGST, bytes([0, self.cfg]), pid)
        elif typ == SETALT:
            self.alts[b[0]] = b[1]
            self.note("alt %d %d" % (b[0], b[1]))
            self.alt_changed(b[0], b[1])
            self.info()
            self.send(ALTST, bytes([0, b[0], b[1]]), pid)
        elif typ == GETALT:
            self.send(ALTST, bytes([0, b[0], self.alts.get(b[0], 0)]), pid)
        elif typ == INT_START:
            self.polled.add(b[0])
            self.send(INT_ST, bytes([0, b[0]]), pid)
            if b[0] in self.waiting:
                self.interrupt(b[0], self.waiting.pop(b[0]))
        elif typ == INT_STOP:
            self.polled.discard(b[0])
            self.send(INT_ST, bytes([0, b[0]]), pid)
        elif typ == ISO_START:
            ep = b[0]
            if ep & 0x80 and ep not in self.streams:
                e = self.streams[ep] = threading.Event()
                threading.Thread(target=self._iso, args=(ep, e), daemon=True).start()
            self.send(ISO_ST, bytes([0, ep]), pid)
        elif typ == ISO_STOP:
            e = self.streams.pop(b[0], None)
            if e:
                e.set()
            self.send(ISO_ST, bytes([0, b[0]]), pid)
        elif typ == RESET:
            self.alts, self.cfg = {}, 0

    def _iso(self, ep, stop):
        iv = self.parse()[1].get(ep, (1, 1, 0, 0))[1]
        period = (2 ** (iv - 1)) / (8000 if self.speed == HIGH else 1000)
        t0, n = time.time(), 0
        while not stop.is_set():
            due = int((time.time() - t0) / period) + 1
            while n < due and not stop.is_set():
                p = self.iso_in(ep, n)
                self.send(ISO, struct.pack("<BBH", ep, 0, len(p)) + p, n)
                n += 1
            time.sleep(0.002)

    def _control(self, rt, req, value, index, length, data):
        if rt == 0x80 and req == 6:
            t, i = value >> 8, value & 255
            if t == 1:
                return self.device
            if t == 2:
                return self.config
            if t == 3:
                if i == 0:
                    return b"\x04\x03\x09\x04"
                s = self.strings.get(i)
                return bytes([2 + 2 * len(s), 3]) + s.encode("utf-16-le") if s else None
            return None
        if rt == 0x80 and req == 0:
            return b"\0\0"
        if rt in (0x00, 0x01, 0x02) and req in (1, 3):
            return b""
        r = self.control(rt, req, value, index, length, data)
        if r is None:
            self.note("stall %02x %02x %04x %04x" % (rt, req, value, index))
        return r

    def interrupt(self, ep, data):
        """a report on an interrupt-IN endpoint; a device keeps its latest one until the guest asks for it"""
        if ep not in self.polled:
            self.waiting[ep] = data
        else:
            self.send(INTR, struct.pack("<BBH", ep, 0, len(data)) + data, 1)


def devdesc(vid, pid, cls=(0, 0, 0), mps0=64, usb=0x0200, ver=0x0100, prod=2, manu=1):
    return struct.pack("<BBHBBBBHHHBBBB", 18, 1, usb, *cls, mps0, vid, pid, ver, manu, prod, 0, 1)


def config(body, nif, attr=0x80, power=250):
    return struct.pack("<BBHBBBBB", 9, 2, 9 + len(body), nif, 1, 0, attr, power) + body


def iface(num, alt, neps, cls, sub, proto):
    return bytes([9, 4, num, alt, neps, cls, sub, proto, 0])


def endpoint(addr, attr, mps, interval, extra=b""):
    return struct.pack("<BBBBHB", 7 + len(extra), 5, addr, attr, mps, interval) + extra
