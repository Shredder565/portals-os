"""A tiny DHCP server for the tests (written independently of
portals.net.dhcp: its own struct layouts, so the two check each other).

    DhcpServer(ifname, server_ip, pool_ip, lease_time).serve(log)

One address (pool_ip) for whoever asks; DISCOVER -> OFFER, REQUEST -> ACK
(or NAK for another address), RELEASE is logged. Each message received is
logged as a JSON line: {type, ciaddr, requested, server_id, dst, broadcast}.
"""
import json
import socket
import struct

OPTS = {1: "mask", 3: "router", 6: "dns", 15: "domain", 51: "lease", 53: "type",
        54: "server", 58: "t1", 59: "t2"}


def _options(data):
    out, i = {}, 0
    while i < len(data) and data[i] != 255:
        if data[i] == 0:
            i += 1
            continue
        out[data[i]] = data[i + 2:i + 2 + data[i + 1]]
        i += 2 + data[i + 1]
    return out


class DhcpServer:
    def __init__(self, ifname, server_ip, pool_ip, lease_time=3600, dns="10.77.0.53",
                 domain="test.lan", mtu=None):
        self.server_ip, self.pool_ip = server_ip, pool_ip
        self.lease_time, self.dns, self.domain, self.mtu = lease_time, dns, domain, mtu
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, ifname.encode())
        s.bind(("0.0.0.0", 67))
        self.sock = s

    def reply(self, req, mtype):
        op, htype, hlen, hops, xid, secs, flags = struct.unpack_from("!BBBBIHH", req)
        chaddr = req[28:44]
        yi = socket.inet_aton(self.pool_ip) if mtype != 6 else b"\0" * 4
        head = struct.pack("!BBBBIHH", 2, htype, hlen, 0, xid, 0, flags)
        head += req[12:16] + yi + socket.inet_aton(self.server_ip) + b"\0" * 4 + chaddr
        head += b"\0" * 192 + b"\x63\x82\x53\x63"
        o = bytes([53, 1, mtype, 54, 4]) + socket.inet_aton(self.server_ip)
        if mtype != 6:
            lt = self.lease_time
            o += bytes([51, 4]) + struct.pack("!I", lt)
            o += bytes([58, 4]) + struct.pack("!I", lt // 2)
            o += bytes([59, 4]) + struct.pack("!I", lt * 7 // 8)
            o += bytes([1, 4]) + socket.inet_aton("255.255.255.0")
            o += bytes([3, 4]) + socket.inet_aton(self.server_ip)
            o += bytes([6, 4]) + socket.inet_aton(self.dns)
            o += bytes([15, len(self.domain)]) + self.domain.encode()
            if self.mtu:
                o += bytes([26, 2]) + struct.pack("!H", self.mtu)
        return head + o + b"\xff"

    def handle(self, data, src):
        if len(data) < 240 or data[0] != 1:
            return None
        opts = _options(data[240:])
        mtype = opts.get(53, b"\0")[0]
        ciaddr = socket.inet_ntoa(data[12:16])
        req_ip = socket.inet_ntoa(opts[50]) if 50 in opts else ""
        entry = {"type": mtype, "ciaddr": ciaddr, "requested": req_ip,
                 "server_id": socket.inet_ntoa(opts[54]) if 54 in opts else "",
                 "src": src[0], "broadcast_flag": bool(data[10] & 0x80),
                 "client_id": opts.get(61, b"").hex(), "hostname": opts.get(12, b"").decode(),
                 "params": list(opts.get(55, b""))}
        answer = None
        if mtype == 1:
            answer = 2
        elif mtype == 3:
            if 54 in opts and socket.inet_ntoa(opts[54]) != self.server_ip:
                answer = None    # chose another server
            elif (req_ip or ciaddr) == self.pool_ip:
                answer = 5
            else:
                answer = 6
        if answer:
            dst = ciaddr if ciaddr != "0.0.0.0" else "255.255.255.255"
            self.sock.sendto(self.reply(data, answer), (dst, 68))
            entry["answer"] = answer
        return entry

    def serve(self, log, stop=lambda: False):
        self.sock.settimeout(0.2)
        while not stop():
            try:
                data, src = self.sock.recvfrom(4096)
            except socket.timeout:
                continue
            except InterruptedError:
                continue
            entry = self.handle(data, src)
            if entry:
                log.write(json.dumps(entry) + "\n")
                log.flush()
