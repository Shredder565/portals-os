"""ip6peer.py - a tiny IPv6 network in user space for net-test.py.

QEMU connects a second NIC of the guest to it (-netdev socket,udp=...: raw
Ethernet frames in UDP datagrams), so the IPv6 test needs no IPv6 on the
host (many CI machines and containers have none). On that link it is:

  - the router fe80::1: router advertisements (M and O flags, prefix
    fd01::/64 with L+A, MTU 1400, RDNSS fd01::3, DNSSL portals.test),
    answers router solicitations; a DHCPv6 server (Solicit/Advertise/
    Request/Reply with IA_NA fd01::d:1, Information-request, Renew);
  - the host fd01::2: ICMPv6 echo, a UDP echo server (port 7; reassembles
    fragments, fragments its answer at 1280), an HTTP server (port 80:
    /test.bin, /test.bin.crc, /mss = the MSS of the guest's SYN, POST
    /upload answers the CRC-32 of the body). Every packet from the guest
    bigger than 1280 bytes gets "packet too big" (MTU 1280) and is dropped:
    path MTU discovery must work;
  - the DNS server fd01::3 (same names as net-test.py's server);
  - neighbour discovery both ways: it answers solicitations for its
    addresses and resolves the guest's addresses itself (multicast
    solicitations to the solicited-node group: the NIC's multicast filter
    must let them in).

Standard library only. Peer(files, dns_answer).start() -> (port to give QEMU);
.stop(); .stats (counters for the report).
"""
import ipaddress, random, socket, struct, threading, time, zlib

MAC = bytes.fromhex("525400aabb01")
LL = ipaddress.IPv6Address("fe80::1").packed
HOST = ipaddress.IPv6Address("fd01::2").packed
DNS = ipaddress.IPv6Address("fd01::3").packed
PREFIX = ipaddress.IPv6Address("fd01::").packed
DHCP_ADDR = ipaddress.IPv6Address("fd01::d:1").packed
ALL_NODES = ipaddress.IPv6Address("ff02::1").packed
LINK_MTU = 1400
PATH_MTU = 1280
MINE = (LL, HOST, DNS)


def csum(data):
    if len(data) & 1:
        data += b"\0"
    s = sum(memoryview(data).cast("H"))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    s = ~s & 0xFFFF
    return struct.pack("=H", s)                  # native-order sum: store as it is


def pseudo(src, dst, length, nh):
    return src + dst + struct.pack(">IxxxB", length, nh)


def mcast_mac(a):
    return b"\x33\x33" + a[12:16]


def solicited(a):
    return bytes.fromhex("ff0200000000000000000001ff") + a[13:16]


class Conn:
    """One TCP connection to the HTTP server: in-order receive, go-back-N send."""
    def __init__(self, peer, src, sport, dst, dport, isn, mss):
        self.peer, self.src, self.sport, self.dst, self.dport = peer, src, sport, dst, dport
        self.iss = random.getrandbits(32)
        self.snd_una = self.snd_nxt = self.snd_max = (self.iss + 1) & 0xFFFFFFFF
        self.rcv_nxt = (isn + 1) & 0xFFFFFFFF
        self.guest_mss = mss
        self.mss = min(mss, LINK_MTU - 60)
        self.win = 65535
        self.req = b""
        self.out = b""                           # the whole response; byte i has sequence number iss + 1 + i
        self.fin_queued = self.fin_rcvd = False
        self.last_progress = time.time()
        self.dupacks = 0
        self.done = False

    def off(self, seq):
        return (seq - self.iss - 1) & 0xFFFFFFFF

    def seg(self, flags, seq, payload=b"", opts=b""):
        hl = 20 + len(opts)
        h = struct.pack(">HHIIBBHHH", self.dport, self.sport, seq, self.rcv_nxt, (hl // 4) << 4, flags, 65535, 0, 0) + opts
        pkt = h + payload
        c = csum(pseudo(self.dst, self.src, len(pkt), 6) + pkt)
        pkt = pkt[:16] + c + pkt[18:]
        self.peer.send_ip6(self.dst, self.src, 6, pkt)

    def pump(self):
        while True:
            off = self.off(self.snd_nxt)
            room = min(self.win, 65535) - ((self.snd_nxt - self.snd_una) & 0xFFFFFFFF)
            if off < len(self.out):
                n = min(self.mss, len(self.out) - off, room)
                if n <= 0:
                    return
                self.seg(0x18, self.snd_nxt, self.out[off:off + n])
                self.snd_nxt = (self.snd_nxt + n) & 0xFFFFFFFF
            elif self.fin_queued and off == len(self.out):
                self.seg(0x11, self.snd_nxt)
                self.snd_nxt = (self.snd_nxt + 1) & 0xFFFFFFFF
            else:
                return
            if self.off(self.snd_nxt) > self.off(self.snd_max):
                self.snd_max = self.snd_nxt

    def tick(self, now):
        if self.snd_una != self.snd_max and now - self.last_progress > 0.3:
            self.snd_nxt = self.snd_una                       # go back N
            self.last_progress = now
            self.peer.stats["tcp_retransmits"] += 1
            self.pump()

    def respond(self, body, ctype="application/octet-stream", status=b"200 OK"):
        self.out = b"HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" % (
            status, ctype.encode(), len(body)) + body
        self.fin_queued = True
        self.pump()

    def request(self):
        head, _, body = self.req.partition(b"\r\n\r\n")
        line = head.split(b"\r\n")[0].split()
        if len(line) < 2:
            return
        method, path = line[0], line[1].decode()
        if method == b"POST":
            length = 0
            for h in head.split(b"\r\n")[1:]:
                if h.lower().startswith(b"content-length:"):
                    length = int(h.split(b":")[1])
            if len(body) < length:
                return                                         # more to come
            self.peer.stats["upload_bytes"] = len(body)
            self.respond(b"%08x" % zlib.crc32(body[:length]), "text/plain")
        elif path == "/mss":
            self.respond(str(self.guest_mss).encode(), "text/plain")
        elif path in self.peer.files:
            self.peer.stats["http_gets"] += 1
            self.respond(self.peer.files[path])
        else:
            self.respond(b"", status=b"404 Not Found")

    def input(self, seq, ack, flags, win, data):
        if flags & 0x04:                                       # RST
            self.done = True
            return
        if flags & 0x10:
            acked = (ack - self.snd_una) & 0xFFFFFFFF
            if 0 < acked <= ((self.snd_max - self.snd_una) & 0xFFFFFFFF):
                self.snd_una = ack
                if self.off(self.snd_nxt) < self.off(self.snd_una):
                    self.snd_nxt = self.snd_una
                self.last_progress = time.time()
                self.dupacks = 0
            elif acked == 0 and not data and self.snd_una != self.snd_max:
                self.dupacks += 1
                if self.dupacks == 3:                          # fast retransmit
                    off = self.off(self.snd_una)
                    if off < len(self.out):
                        self.seg(0x18, self.snd_una, self.out[off:off + self.mss])
            self.win = win
        if data or flags & 0x01:
            if seq == self.rcv_nxt:
                self.rcv_nxt = (self.rcv_nxt + len(data)) & 0xFFFFFFFF
                self.req += data
                if flags & 0x01:
                    self.rcv_nxt = (self.rcv_nxt + 1) & 0xFFFFFFFF
                    self.fin_rcvd = True
                if not self.out and b"\r\n\r\n" in self.req:
                    self.request()
            self.seg(0x10, self.snd_nxt)                       # ACK (a duplicate one if out of order)
        self.pump()
        if self.fin_rcvd and self.fin_queued and self.off(self.snd_una) == len(self.out) + 1:
            self.done = True


class Peer:
    def __init__(self, files, dns_answer, log=None):
        self.files, self.dns_answer, self.log = files, dns_answer, log
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
        self.qemu_port = None                                  # QEMU's localaddr port (we send there)
        self.neigh = {}                                        # guest IPv6 address -> MAC
        self.pending = {}                                      # address -> [packets], first NS time, tries
        self.conns = {}
        self.frags = {}
        self.stats = {"ns_answered_by_guest": 0, "ra_sent": 0, "dhcp": [], "tcp_retransmits": 0, "ptb_sent": 0,
                      "upload_bytes": 0, "http_gets": 0, "guest_mss": [], "dns_queries": 0, "frames_in": 0}
        self.running = False
        self.next_ra = 0

    def port(self):
        return self.sock.getsockname()[1]

    def start(self, qemu_port):
        self.qemu_port = qemu_port
        self.running = True
        self.thread = threading.Thread(target=self.loop, daemon=True)
        self.thread.start()

    def stop(self):
        self.running = False
        self.thread.join(2)
        self.sock.close()

    # ---- frames out ---------------------------------------------------------------------
    def send_frame(self, dst_mac, payload, etype=0x86DD):
        try:
            self.sock.sendto(dst_mac + MAC + struct.pack(">H", etype) + payload, ("127.0.0.1", self.qemu_port))
        except OSError:
            pass

    def ip6(self, src, dst, nh, payload, hlim=64):
        return struct.pack(">IHBB", 0x60000000, len(payload), nh, hlim) + src + dst + payload

    def send_ip6(self, src, dst, nh, payload, hlim=64):
        pkt = self.ip6(src, dst, nh, payload, hlim)
        if len(pkt) > PATH_MTU and nh != 44:                   # we fragment at 1280
            return self.fragment(src, dst, nh, payload, hlim)
        self.xmit(dst, pkt)

    def fragment(self, src, dst, nh, payload, hlim):
        ident = random.getrandbits(32)
        chunk = (PATH_MTU - 48) & ~7
        for off in range(0, len(payload), chunk):
            part = payload[off:off + chunk]
            more = 1 if off + chunk < len(payload) else 0
            fh = struct.pack(">BBHI", nh, 0, off | more, ident)
            self.xmit(dst, self.ip6(src, dst, 44, fh + part, hlim))

    def xmit(self, dst, pkt):
        if dst[0] == 0xFF:
            return self.send_frame(mcast_mac(dst), pkt)
        mac = self.neigh.get(dst)
        if mac:
            return self.send_frame(mac, pkt)
        p = self.pending.setdefault(dst, [[], 0, 0])
        p[0].append(pkt)
        if not p[1]:
            self.solicit(dst)
            p[1], p[2] = time.time(), 1

    def icmp6(self, src, dst, typ, code, body, hlim=64):
        msg = struct.pack(">BBH", typ, code, 0) + body
        msg = msg[:2] + csum(pseudo(src, dst, len(msg), 58) + msg) + msg[4:]
        self.send_ip6(src, dst, 58, msg, hlim)

    def solicit(self, target):
        src = LL if target[:2] == b"\xfe\x80" else HOST
        self.icmp6(src, solicited(target), 135, 0, b"\0" * 4 + target + b"\x01\x01" + MAC, 255)

    def send_ra(self):
        self.stats["ra_sent"] += 1
        body = struct.pack(">BBHII", 64, 0xC0, 1800, 0, 0)                     # M + O
        body += b"\x01\x01" + MAC
        body += struct.pack(">BBI", 5, 1, 0)[:4] + struct.pack(">I", LINK_MTU)  # MTU
        body += struct.pack(">BBBBIII", 3, 4, 64, 0xC0, 86400, 14400, 0) + PREFIX
        body += struct.pack(">BBHI", 25, 3, 0, 600) + DNS                       # RDNSS
        dom = b"\x07portals\x04test\x00"
        dom += b"\0" * ((8 - (len(dom) + 8) % 8) % 8)
        body += struct.pack(">BBHI", 31, (8 + len(dom)) // 8, 0, 600) + dom      # DNSSL
        self.icmp6(LL, ALL_NODES, 134, 0, body, 255)

    # ---- frames in -----------------------------------------------------------------------
    def loop(self):
        while self.running:
            now = time.time()
            if now >= self.next_ra:
                self.send_ra()
                self.next_ra = now + 3
            for dst, p in list(self.pending.items()):
                if p[1] and now - p[1] > 1:
                    if p[2] >= 3:
                        del self.pending[dst]
                    else:
                        self.solicit(dst)
                        p[1], p[2] = now, p[2] + 1
            for k, c in list(self.conns.items()):
                c.tick(now)
                if c.done:
                    del self.conns[k]
            self.sock.settimeout(0.02)
            try:
                frame, _ = self.sock.recvfrom(65536)
            except socket.timeout:
                continue
            except OSError:
                return
            self.stats["frames_in"] += 1
            try:
                self.frame(frame)
            except Exception as e:  # noqa: BLE001 - a bad frame must not end the peer
                if self.log:
                    self.log("peer: %r" % e)

    def frame(self, f):
        if len(f) < 54 or f[12:14] != b"\x86\xdd":
            return
        if f[0:6] != MAC and not (f[0] & 1):
            return
        ip = f[14:]
        plen = struct.unpack(">H", ip[4:6])[0]
        ip = ip[:40 + plen]
        src, dst, nh, hlim = ip[8:24], ip[24:40], ip[6], ip[7]
        smac = f[6:12]
        if len(ip) > PATH_MTU and dst in MINE:                  # a router with a smaller MTU on the way
            self.stats["ptb_sent"] += 1
            if src not in self.neigh:
                self.neigh[src] = smac
            self.icmp6(LL if src[:2] == b"\xfe\x80" else HOST, src, 2, 0, struct.pack(">I", PATH_MTU) + ip[:PATH_MTU - 48])
            return
        payload = ip[40:]
        if nh == 44:
            return self.reassemble(src, dst, payload, ip)
        self.deliver(src, dst, nh, hlim, payload, smac)

    def reassemble(self, src, dst, fp, ip):
        nh, _, offm, ident = struct.unpack(">BBHI", fp[:8])
        key = (src, dst, ident)
        e = self.frags.setdefault(key, {"parts": {}, "total": None, "nh": nh})
        e["parts"][offm & ~7] = fp[8:]
        if not offm & 1:
            e["total"] = (offm & ~7) + len(fp) - 8
        if e["total"] is None:
            return
        data, off = b"", 0
        while off < e["total"]:
            part = e["parts"].get(off)
            if part is None:
                return
            data += part
            off += len(part)
        del self.frags[key]
        self.deliver(src, dst, e["nh"], 64, data, None)

    def deliver(self, src, dst, nh, hlim, p, smac):
        if nh == 58:
            return self.icmp_in(src, dst, hlim, p, smac)
        if nh == 17 and len(p) >= 8:
            sport, dport = struct.unpack(">HH", p[:4])
            data = p[8:]
            if dport == 547:
                return self.dhcp(src, data)
            if dport == 53 and dst in MINE:
                self.stats["dns_queries"] += 1
                ans = self.dns_answer(data)
                if ans:
                    self.udp(dst, src, 53, sport, ans)
            elif dport == 7 and dst in MINE:
                self.udp(dst, src, 7, sport, data)
            return
        if nh == 6 and dst in MINE and len(p) >= 20:
            return self.tcp_in(src, dst, p)

    def udp(self, src, dst, sport, dport, data):
        u = struct.pack(">HHHH", sport, dport, 8 + len(data), 0) + data
        u = u[:6] + csum(pseudo(src, dst, len(u), 17) + u) + u[8:]
        self.send_ip6(src, dst, 17, u)

    def icmp_in(self, src, dst, hlim, p, smac):
        typ = p[0]
        if typ == 133:                                          # RS
            self.send_ra()
        elif typ == 135 and hlim == 255:                        # NS
            target = p[8:24]
            if src != bytes(16) and len(p) >= 32 and p[24] == 1:
                self.neigh[src] = p[26:32]
            if target in MINE and src != bytes(16):
                self.icmp6(target, src, 136, 0, struct.pack(">I", 0xE0000000) + target + b"\x02\x01" + MAC, 255)
        elif typ == 136 and hlim == 255:                        # NA
            target = p[8:24]
            mac = p[26:32] if len(p) >= 32 and p[24] == 2 else smac
            if target in self.pending:
                self.stats["ns_answered_by_guest"] += 1
            self.neigh[target] = mac
            for pkt in self.pending.pop(target, [[]])[0]:
                self.send_frame(mac, pkt)
        elif typ == 128 and dst in MINE:                        # echo
            self.icmp6(dst, src, 129, 0, p[4:])

    # ---- DHCPv6 server -----------------------------------------------------------------------
    def dhcp(self, src, m):
        if len(m) < 4:
            return
        typ, xid = m[0], m[1:4]
        opts, i = {}, 4
        while i + 4 <= len(m):
            code, n = struct.unpack(">HH", m[i:i + 4])
            opts.setdefault(code, m[i + 4:i + 4 + n])
            i += 4 + n
        if 1 not in opts:
            return
        self.stats["dhcp"].append(typ)
        def opt(code, data):
            return struct.pack(">HH", code, len(data)) + data
        server_id = struct.pack(">HH", 3, 1) + MAC
        out = opt(1, opts[1]) + opt(2, server_id)
        out += opt(23, DNS) + opt(24, b"\x07portals\x04test\x00")
        if typ in (1, 3, 5, 6) and 3 in opts:                  # IA_NA: give fd01::d:1
            iaid = opts[3][:4]
            ia = iaid + struct.pack(">II", 1800, 2880) + opt(5, DHCP_ADDR + struct.pack(">II", 3600, 7200))
            out += opt(3, ia)
        if typ == 1:
            out += opt(7, b"\x00")
            rtyp = 2                                            # Advertise
        elif typ in (3, 5, 6, 11):
            rtyp = 7                                            # Reply
        elif typ in (8, 9):
            rtyp, out = 7, opt(1, opts[1]) + opt(2, server_id) + opt(13, b"\x00\x00")
        else:
            return
        self.udp(LL, src, 547, 546, bytes([rtyp]) + xid + out)

    # ---- TCP (server only) ---------------------------------------------------------------------
    def tcp_in(self, src, dst, p):
        if csum(pseudo(src, dst, len(p), 6) + p) != b"\0\0":
            return
        sport, dport, seq, ack, off, flags, win = struct.unpack(">HHIIBBH", p[:16])
        hl = (off >> 4) * 4
        data = p[hl:]
        key = (src, sport, dport)
        c = self.conns.get(key)
        if flags & 0x02 and not flags & 0x10:                   # SYN
            if dport != 80:
                return self.rst(src, dst, sport, dport, seq + 1)
            mss = 536
            o = 20
            while o < hl:
                k = p[o]
                if k == 0:
                    break
                if k == 1:
                    o += 1
                    continue
                if k == 2:
                    mss = struct.unpack(">H", p[o + 2:o + 4])[0]
                o += p[o + 1]
            c = self.conns[key] = Conn(self, src, sport, dst, dport, seq, mss)
            self.stats["guest_mss"].append(mss)
            c.seg(0x12, c.iss, opts=struct.pack(">BBH", 2, 4, LINK_MTU - 60))
            return
        if not c:
            if not flags & 0x04:
                self.rst(src, dst, sport, dport, seq + len(data))
            return
        c.input(seq, ack, flags, win, data)

    def rst(self, src, dst, sport, dport, ackno):
        h = struct.pack(">HHIIBBHHH", dport, sport, 0, ackno & 0xFFFFFFFF, 5 << 4, 0x14, 0, 0, 0)
        h = h[:16] + csum(pseudo(dst, src, len(h), 6) + h) + h[18:]
        self.send_ip6(dst, src, 6, h)
