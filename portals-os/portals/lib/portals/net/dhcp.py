"""DHCPv4 client (RFC 2131): packets, the lease state machine, and the
raw-socket transport.

The state machine (Client) does no I/O and reads no clock itself: it gets a
clock function and a send function, and the daemon calls tick() at
client.deadline and on_packet() for every DHCP reply. That keeps it testable
with a fake clock.

Transport: before we have an address, packets go out through an AF_PACKET
socket with our own IP/UDP headers (broadcast); renew and release go as
plain UDP unicast to the server. Replies are read from the packet socket in
every state (a classic BPF filter passes only UDP to port 68).
"""
import ctypes
import ipaddress
import random
import socket
import struct

BOOTREQUEST, BOOTREPLY = 1, 2
MAGIC = b"\x63\x82\x53\x63"
DISCOVER, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE, INFORM = range(1, 9)
TYPE_NAMES = {1: "DISCOVER", 2: "OFFER", 3: "REQUEST", 4: "DECLINE", 5: "ACK", 6: "NAK",
              7: "RELEASE", 8: "INFORM"}
# options
O_MASK, O_ROUTER, O_DNS, O_HOSTNAME, O_DOMAIN, O_MTU, O_BROADCAST = 1, 3, 6, 12, 15, 26, 28
O_REQ_IP, O_LEASE, O_TYPE, O_SERVER, O_PARAMS, O_MAXSIZE = 50, 51, 53, 54, 55, 57
O_T1, O_T2, O_CLIENT_ID, O_ROUTES = 58, 59, 61, 121
PARAMS = bytes([O_MASK, O_ROUTER, O_DNS, O_DOMAIN, O_MTU, O_BROADCAST, O_LEASE, O_SERVER,
                O_T1, O_T2, O_ROUTES])
HEADER = struct.Struct("!BBBBIHH4s4s4s4s16s64s128s")   # 236 bytes, then MAGIC
CLIENT_PORT, SERVER_PORT = 68, 67
ZERO = "0.0.0.0"
INFINITE = 0xFFFFFFFF


def _ip(b):
    return str(ipaddress.IPv4Address(b))


def _ipb(s):
    return ipaddress.IPv4Address(s or ZERO).packed


def mac_bytes(mac):
    return bytes(int(x, 16) for x in mac.split(":"))


# ------------------------------------------------------------------ packets ---

def build(mtype, xid, mac, ciaddr=ZERO, options=(), secs=0, broadcast=True):
    """A BOOTREQUEST; options is [(code, bytes)] (53 comes first, 255 last)."""
    hw = mac_bytes(mac)
    head = HEADER.pack(BOOTREQUEST, 1, len(hw), 0, xid, min(secs, 0xFFFF),
                       0x8000 if broadcast else 0, _ipb(ciaddr), _ipb(ZERO), _ipb(ZERO),
                       _ipb(ZERO), hw.ljust(16, b"\0"), b"\0" * 64, b"\0" * 128)
    opts = bytes([O_TYPE, 1, mtype])
    for code, val in options:
        for i in range(0, max(len(val), 1), 255):   # long values split (RFC 3396)
            chunk = val[i:i + 255]
            opts += bytes([code, len(chunk)]) + chunk
    pkt = head + MAGIC + opts + b"\xff"
    return pkt.ljust(300, b"\0")   # BOOTP minimum


def request_options(mac, hostname=None, requested=None, server=None):
    opts = [(O_CLIENT_ID, b"\x01" + mac_bytes(mac))]
    if requested:
        opts.append((O_REQ_IP, _ipb(requested)))
    if server:
        opts.append((O_SERVER, _ipb(server)))
    opts.append((O_MAXSIZE, struct.pack("!H", 1500)))
    if hostname:
        opts.append((O_HOSTNAME, hostname.encode()[:63]))
    opts.append((O_PARAMS, PARAMS))
    return opts


def parse_options(data):
    """{code: bytes}; repeated codes are joined (RFC 3396)."""
    opts, i = {}, 0
    while i < len(data):
        code = data[i]
        if code == 255:
            break
        if code == 0:
            i += 1
            continue
        if i + 1 >= len(data):
            break
        n = data[i + 1]
        opts[code] = opts.get(code, b"") + data[i + 2:i + 2 + n]
        i += 2 + n
    return opts


def parse(pkt):
    """A DHCP message as a dict, or None if it isn't one."""
    if len(pkt) < HEADER.size + 4 or pkt[HEADER.size:HEADER.size + 4] != MAGIC:
        return None
    (op, _ht, hlen, _hops, xid, secs, flags, ci, yi, si, gi, chaddr, _sn,
     _f) = HEADER.unpack_from(pkt)
    opts = parse_options(pkt[HEADER.size + 4:])
    if O_TYPE not in opts or not opts[O_TYPE]:
        return None
    return {"op": op, "xid": xid, "secs": secs, "flags": flags, "ciaddr": _ip(ci),
            "yiaddr": _ip(yi), "siaddr": _ip(si), "giaddr": _ip(gi),
            "chaddr": ":".join(f"{b:02x}" for b in chaddr[:min(hlen, 16)]),
            "type": opts[O_TYPE][0], "options": opts}


def _ips(b):
    return [_ip(b[i:i + 4]) for i in range(0, len(b) - 3, 4)]


def _u32(b, default=None):
    return struct.unpack("!I", b[:4])[0] if b and len(b) >= 4 else default


def parse_routes(b):
    """Option 121 (RFC 3442) -> [(dst, prefixlen, gateway)]."""
    out, i = [], 0
    while i < len(b):
        width = b[i]
        n = (width + 7) // 8
        if width > 32 or i + 1 + n + 4 > len(b):
            break
        dst = b[i + 1:i + 1 + n].ljust(4, b"\0")
        gw = b[i + 1 + n:i + 5 + n]
        out.append((_ip(dst), width, _ip(gw)))
        i += 5 + n
    return out


def classful_prefix(addr):
    first = int(addr.split(".")[0])
    return 8 if first < 128 else 16 if first < 192 else 24


def lease_from(msg):
    """The lease an ACK grants (times in seconds, relative)."""
    o = msg["options"]
    addr = msg["yiaddr"]
    if O_MASK in o and len(o[O_MASK]) == 4:
        prefix = ipaddress.IPv4Network(f"0.0.0.0/{_ip(o[O_MASK])}").prefixlen
    else:
        prefix = classful_prefix(addr)
    lease_time = _u32(o.get(O_LEASE), INFINITE)
    t1 = _u32(o.get(O_T1))
    t2 = _u32(o.get(O_T2))
    if lease_time != INFINITE:
        t1 = t1 if t1 and t1 < lease_time else lease_time // 2
        t2 = t2 if t2 and t1 < t2 < lease_time else lease_time * 7 // 8
    mtu = struct.unpack("!H", o[O_MTU][:2])[0] if len(o.get(O_MTU, b"")) >= 2 else 0
    return {"address": addr, "prefixlen": prefix,
            "routers": _ips(o.get(O_ROUTER, b"")), "dns": _ips(o.get(O_DNS, b"")),
            "domain": o.get(O_DOMAIN, b"").rstrip(b"\0").decode("ascii", "replace"),
            "broadcast": _ip(o[O_BROADCAST]) if len(o.get(O_BROADCAST, b"")) == 4 else "",
            "server": _ip(o[O_SERVER]) if len(o.get(O_SERVER, b"")) == 4 else msg["siaddr"],
            "lease_time": lease_time, "t1": t1, "t2": t2,
            "mtu": mtu if mtu >= 576 else 0,
            "routes": parse_routes(o.get(O_ROUTES, b""))}


# ----------------------------------------------------------- state machine ---

INIT, SELECTING, REQUESTING, BOUND, RENEWING, REBINDING, REBOOTING, STOPPED = (
    "init", "selecting", "requesting", "bound", "renewing", "rebinding", "rebooting",
    "stopped")


class Client:
    """One interface's DHCPv4 client.

    send(packet, unicast_to=None, src=None): broadcast if unicast_to is None.
    on_bound(lease, renewed), on_lost(lease): called on changes.
    A lease dict has the lease_from() keys plus "expiry", "t1_at", "t2_at"
    (clock() times; None for infinite leases)."""

    def __init__(self, mac, clock, send, on_bound, on_lost, hostname=None, rng=None):
        self.mac, self.clock, self.send = mac, clock, send
        self.on_bound, self.on_lost = on_bound, on_lost
        self.hostname = hostname
        self.rng = rng or random.Random()
        self.state = STOPPED
        self.lease = None
        self.offer = None
        self.xid = 0
        self.deadline = None
        self.tries = 0
        self.started = 0.0

    # -- public
    def start(self, lease=None):
        """Begin; with a still-valid saved lease, ask for it again (INIT-REBOOT)."""
        now = self.clock()
        if lease and (lease.get("expiry") is None or lease["expiry"] > now + 2):
            self.lease = dict(lease, bound=False)   # not applied until ACKed
            self._new_xid(now)
            self.state = REBOOTING
            self._send_request()
        else:
            self._discover()

    def stop(self):
        self.state, self.deadline = STOPPED, None

    def release(self):
        """Give the address back (unicast to the server), then stop."""
        if self.lease and self.state in (BOUND, RENEWING, REBINDING):
            opts = request_options(self.mac, server=self.lease["server"])
            opts = [o for o in opts if o[0] in (O_CLIENT_ID, O_SERVER)]
            self._new_xid(self.clock())
            self.send(build(RELEASE, self.xid, self.mac, self.lease["address"], opts,
                            broadcast=False),
                      unicast_to=self.lease["server"], src=self.lease["address"])
        self.lease = None
        self.stop()

    def renew_now(self):
        """After a roam or resume: check the lease now (INIT-REBOOT)."""
        if self.lease and self.state in (BOUND, RENEWING, REBINDING):
            self._new_xid(self.clock())
            self.state = REBOOTING
            self._send_request()

    def tick(self):
        now = self.clock()
        if self.deadline is None or now < self.deadline:
            return
        st = self.state
        if st in (INIT, SELECTING):
            if st == INIT:
                self._discover()
            else:
                self._send_discover()
        elif st == REQUESTING:
            if self.tries >= 4:
                self._discover()
            else:
                self._send_request()
        elif st == REBOOTING:
            if self.tries >= 3:
                old, self.lease = self.lease, None
                if old and old.get("bound"):
                    self.on_lost(old)
                self._discover()
            else:
                self._send_request()
        elif st == BOUND:
            self.state = RENEWING
            self.tries = 0
            self._new_xid(now)
            self._send_request()
        elif st in (RENEWING, REBINDING):
            ls = self.lease
            if ls["expiry"] is not None and now >= ls["expiry"]:
                self.lease = None
                self.on_lost(ls)
                self._discover()
                return
            if st == RENEWING and now >= ls["t2_at"]:
                self.state = REBINDING
                self._new_xid(now)
            self._send_request()

    def on_packet(self, msg):
        """A parsed DHCP reply (from parse())."""
        if (msg is None or msg["op"] != BOOTREPLY or msg["xid"] != self.xid
                or msg["chaddr"] != self.mac.lower() or self.state == STOPPED):
            return False
        t = msg["type"]
        if self.state == SELECTING and t == OFFER and msg["yiaddr"] != ZERO:
            self.offer = lease_from(msg)
            self.state, self.tries = REQUESTING, 0
            self._send_request()
            return True
        if self.state in (REQUESTING, REBOOTING, RENEWING, REBINDING):
            if t == ACK and msg["yiaddr"] != ZERO:
                self._bound(lease_from(msg))
                return True
            if t == NAK:
                old = self.lease
                self.lease = self.offer = None
                if old and old.get("bound"):
                    self.on_lost(old)
                self.state = INIT
                self.deadline = self.clock() + 1 + self.rng.random()
                return True
        return False

    # -- internals
    def _new_xid(self, now):
        self.xid = self.rng.getrandbits(32)
        self.started = now
        self.tries = 0

    def _discover(self):
        self.state = SELECTING
        self.offer = None
        self._new_xid(self.clock())
        self._send_discover()

    def _backoff(self):
        base = min(4 * 2 ** self.tries, 64)
        return base + self.rng.uniform(-1, 1)

    def _send_discover(self):
        now = self.clock()
        opts = request_options(self.mac, self.hostname,
                               requested=self.lease["address"] if self.lease else None)
        self.send(build(DISCOVER, self.xid, self.mac, options=opts,
                        secs=int(now - self.started)))
        self.deadline = now + self._backoff()
        self.tries += 1

    def _send_request(self):
        now = self.clock()
        secs = int(now - self.started)
        st = self.state
        if st == REQUESTING:
            o = self.offer
            opts = request_options(self.mac, self.hostname, o["address"], o["server"])
            self.send(build(REQUEST, self.xid, self.mac, options=opts, secs=secs))
            self.deadline = now + self._backoff()
        elif st == REBOOTING:
            opts = request_options(self.mac, self.hostname, self.lease["address"])
            self.send(build(REQUEST, self.xid, self.mac, options=opts, secs=secs))
            self.deadline = now + self._backoff()
        else:   # RENEWING (unicast) / REBINDING (broadcast): ciaddr, no 50/54
            ls = self.lease
            opts = request_options(self.mac, self.hostname)
            pkt = build(REQUEST, self.xid, self.mac, ls["address"], opts, secs=secs,
                        broadcast=False)
            if st == RENEWING:
                self.send(pkt, unicast_to=ls["server"], src=ls["address"])
                end = ls["t2_at"]
            else:
                self.send(pkt, src=ls["address"])
                end = ls["expiry"]
            self.deadline = min(end, now + max((end - now) / 2, 1.0))
        self.tries += 1

    def _bound(self, lease):
        now = self.clock()
        renewed = bool(self.lease and self.lease.get("bound")
                       and self.lease["address"] == lease["address"])
        finite = lease["lease_time"] != INFINITE
        lease["bound"] = True
        lease["expiry"] = now + lease["lease_time"] if finite else None
        lease["t1_at"] = now + lease["t1"] if finite else None
        lease["t2_at"] = now + lease["t2"] if finite else None
        old = self.lease
        if old and old.get("bound") and old["address"] != lease["address"]:
            self.on_lost(old)
        self.lease, self.offer = lease, None
        self.state, self.tries = BOUND, 0
        self.deadline = lease["t1_at"]
        self.on_bound(lease, renewed)


# --------------------------------------------------------------- transport ---

def checksum(data):
    if len(data) % 2:
        data += b"\0"
    s = sum(struct.unpack(f"!{len(data) // 2}H", data))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return ~s & 0xFFFF


def ip_udp(payload, src=ZERO, dst="255.255.255.255", sport=CLIENT_PORT, dport=SERVER_PORT):
    """payload wrapped in IPv4 + UDP headers (for the packet socket)."""
    s, d = _ipb(src), _ipb(dst)
    ulen = 8 + len(payload)
    pseudo = s + d + struct.pack("!BBH", 0, socket.IPPROTO_UDP, ulen)
    udp = struct.pack("!HHHH", sport, dport, ulen, 0) + payload
    csum = checksum(pseudo + udp) or 0xFFFF
    udp = udp[:6] + struct.pack("!H", csum) + udp[8:]
    hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0x10, 20 + ulen, 0, 0, 64, socket.IPPROTO_UDP,
                      0, s, d)
    hdr = hdr[:10] + struct.pack("!H", checksum(hdr)) + hdr[12:]
    return hdr + udp


def udp_payload(packet, dport=CLIENT_PORT):
    """The UDP payload of an IPv4 packet to dport, else None."""
    if len(packet) < 28 or packet[0] >> 4 != 4 or packet[9] != socket.IPPROTO_UDP:
        return None
    ihl = (packet[0] & 0xF) * 4
    total = struct.unpack_from("!H", packet, 2)[0]
    if struct.unpack_from("!H", packet, 6)[0] & 0x3FFF:   # fragment
        return None
    if len(packet) < ihl + 8 or total > len(packet):
        return None
    _sp, dp, ulen = struct.unpack_from("!HHH", packet, ihl)
    if dp != dport or ulen < 8:
        return None
    return packet[ihl + 8:ihl + ulen]


ETH_P_IP = 0x0800
SO_ATTACH_FILTER = 26
# UDP to port 68, not a fragment (offsets from the IP header: SOCK_DGRAM)
BPF = [(0x30, 0, 0, 9), (0x15, 0, 6, 17), (0x28, 0, 0, 6), (0x45, 4, 0, 0x1FFF),
       (0xB1, 0, 0, 0), (0x48, 0, 0, 2), (0x15, 0, 1, CLIENT_PORT), (0x06, 0, 0, 0x40000),
       (0x06, 0, 0, 0)]


class Transport:
    """Sockets for one interface. fileno() is the packet socket to select on."""

    def __init__(self, ifname):
        self.ifname = ifname
        self.pkt = socket.socket(socket.AF_PACKET, socket.SOCK_DGRAM | socket.SOCK_CLOEXEC,
                                 socket.htons(ETH_P_IP))
        prog = b"".join(struct.pack("=HBBI", *ins) for ins in BPF)
        self._prog = ctypes.create_string_buffer(prog)
        fprog = struct.pack("HL", len(BPF), ctypes.addressof(self._prog))
        self.pkt.setsockopt(socket.SOL_SOCKET, SO_ATTACH_FILTER, fprog)
        self.pkt.bind((ifname, ETH_P_IP))
        self.pkt.setblocking(False)
        self.udp = None

    def fileno(self):
        return self.pkt.fileno()

    def _udp(self):
        if self.udp is None:
            u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM | socket.SOCK_CLOEXEC)
            u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            u.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, self.ifname.encode())
            u.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            u.bind(("0.0.0.0", CLIENT_PORT))
            u.setblocking(False)
            self.udp = u
        return self.udp

    def send(self, payload, unicast_to=None, src=None):
        if unicast_to:
            self._udp().sendto(payload, (unicast_to, SERVER_PORT))
        else:
            self.pkt.sendto(ip_udp(payload, src or ZERO),
                            (self.ifname, ETH_P_IP, 0, 0, b"\xff" * 6))

    def receive(self):
        """Parsed DHCP messages waiting on the sockets."""
        out = []
        while True:
            try:
                data = self.pkt.recv(4096)
            except (BlockingIOError, InterruptedError):
                break
            payload = udp_payload(data)
            if payload:
                out.append(parse(payload))
        if self.udp is not None:   # drain: the same replies arrive on the packet socket
            try:
                while self.udp.recv(4096):
                    pass
            except OSError:
                pass
        return [m for m in out if m]

    def close(self):
        self.pkt.close()
        if self.udp is not None:
            self.udp.close()
