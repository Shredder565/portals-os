"""A compact rtnetlink (NETLINK_ROUTE) client: links, addresses, routes.

Messages are built and parsed with struct; no third-party code. Two kinds of
socket: Netlink() for requests (one at a time, waits for the kernel's
answer) and Netlink(groups=...) for events (link up/down/carrier, address
changes, RA options such as RDNSS), read when select() says so.
"""
import ipaddress
import os
import socket
import struct

# message types
NLMSG_NOOP, NLMSG_ERROR, NLMSG_DONE = 1, 2, 3
RTM_NEWLINK, RTM_DELLINK, RTM_GETLINK, RTM_SETLINK = 16, 17, 18, 19
RTM_NEWADDR, RTM_DELADDR, RTM_GETADDR = 20, 21, 22
RTM_NEWROUTE, RTM_DELROUTE, RTM_GETROUTE = 24, 25, 26
RTM_NEWNDUSEROPT = 68
# flags
NLM_F_REQUEST, NLM_F_MULTI, NLM_F_ACK = 0x1, 0x2, 0x4
NLM_F_DUMP = 0x300
NLM_F_REPLACE, NLM_F_EXCL, NLM_F_CREATE = 0x100, 0x200, 0x400
# multicast groups (bit masks for bind)
RTMGRP_LINK = 0x1
RTMGRP_IPV4_IFADDR = 0x10
RTMGRP_IPV6_IFADDR = 0x100
RTMGRP_ND_USEROPT = 1 << (20 - 1)   # RTNLGRP_ND_USEROPT
# link attributes
IFLA_ADDRESS, IFLA_IFNAME, IFLA_MTU, IFLA_OPERSTATE = 1, 3, 4, 16
IFLA_LINKINFO, IFLA_NET_NS_PID = 18, 19
IFLA_INFO_KIND, IFLA_INFO_DATA = 1, 2
VETH_INFO_PEER = 1
# address attributes
IFA_ADDRESS, IFA_LOCAL, IFA_LABEL, IFA_BROADCAST, IFA_CACHEINFO, IFA_FLAGS = 1, 2, 3, 4, 6, 8
IFA_F_PERMANENT = 0x80
# route attributes
RTA_DST, RTA_OIF, RTA_GATEWAY, RTA_PRIORITY, RTA_PREFSRC, RTA_TABLE = 1, 4, 5, 6, 7, 15
RT_TABLE_MAIN = 254
RTPROT_DHCP = 16
RT_SCOPE_UNIVERSE, RT_SCOPE_LINK = 0, 253
RTN_UNICAST = 1
# link flags
IFF_UP, IFF_LOOPBACK, IFF_RUNNING, IFF_LOWER_UP = 0x1, 0x8, 0x40, 0x10000
ARPHRD_ETHER = 1
INFINITY = 0xFFFFFFFF

NLMSGHDR = struct.Struct("=IHHII")
IFINFOMSG = struct.Struct("=BxHiII")
IFADDRMSG = struct.Struct("=BBBBI")
RTMSG = struct.Struct("=BBBBBBBBI")
NDUSEROPTMSG = struct.Struct("=BxHiBBxxxxxx")
RTATTR = struct.Struct("=HH")
CACHEINFO = struct.Struct("=IIII")


class NetlinkError(OSError):
    pass


def _align(n):
    return (n + 3) & ~3


# ---------------------------------------------------------------- building ---

def attr(kind, data):
    """One rtattr: data is bytes, a str (NUL-terminated) or an int (u32)."""
    if isinstance(data, str):
        data = data.encode() + b"\0"
    elif isinstance(data, int):
        data = struct.pack("=I", data)
    raw = RTATTR.pack(RTATTR.size + len(data), kind) + data
    return raw + b"\0" * (_align(len(raw)) - len(raw))


def message(kind, flags, seq, body, pid=0):
    return NLMSGHDR.pack(NLMSGHDR.size + len(body), kind, flags, seq, pid) + body


def ifinfo(index=0, flags=0, change=0, family=socket.AF_UNSPEC, kind=0):
    return IFINFOMSG.pack(family, kind, index, flags, change)


def ifaddr(index, prefixlen, family=socket.AF_INET, flags=0, scope=RT_SCOPE_UNIVERSE):
    return IFADDRMSG.pack(family, prefixlen, flags, scope, index)


def rtmsg(family=socket.AF_INET, dst_len=0, table=RT_TABLE_MAIN, protocol=RTPROT_DHCP,
          scope=RT_SCOPE_UNIVERSE, kind=RTN_UNICAST):
    return RTMSG.pack(family, dst_len, 0, 0, table, protocol, scope, kind, 0)


def ip_bytes(addr):
    return ipaddress.ip_address(addr).packed


# ----------------------------------------------------------------- parsing ---

def parse_attrs(data, offset=0):
    """{type: bytes}; the nested flag (0x8000) and byte-order flag are masked."""
    out = {}
    while offset + RTATTR.size <= len(data):
        length, kind = RTATTR.unpack_from(data, offset)
        if length < RTATTR.size:
            break
        out[kind & 0x3FFF] = data[offset + RTATTR.size:offset + length]
        offset += _align(length)
    return out


def split_messages(data):
    """[(type, flags, seq, payload)] from one recv()."""
    out, off = [], 0
    while off + NLMSGHDR.size <= len(data):
        length, kind, flags, seq, _pid = NLMSGHDR.unpack_from(data, off)
        if length < NLMSGHDR.size:
            break
        out.append((kind, flags, seq, data[off + NLMSGHDR.size:off + length]))
        off += _align(length)
    return out


def _str(b):
    return b.split(b"\0", 1)[0].decode(errors="replace")


def _mac(b):
    return ":".join(f"{x:02x}" for x in b)


def parse_link(payload):
    family, kind, index, flags, _change = IFINFOMSG.unpack_from(payload)
    a = parse_attrs(payload, IFINFOMSG.size)
    link = {"index": index, "type": kind, "flags": flags,
            "name": _str(a.get(IFLA_IFNAME, b"")),
            "mac": _mac(a[IFLA_ADDRESS]) if IFLA_ADDRESS in a else "",
            "mtu": struct.unpack("=I", a[IFLA_MTU])[0] if IFLA_MTU in a else 0,
            "operstate": a[IFLA_OPERSTATE][0] if IFLA_OPERSTATE in a else 0}
    link["up"] = bool(flags & IFF_UP)
    link["carrier"] = bool(flags & IFF_LOWER_UP)
    if IFLA_LINKINFO in a:
        info = parse_attrs(a[IFLA_LINKINFO])
        link["kind"] = _str(info.get(IFLA_INFO_KIND, b""))
    return link


def parse_addr(payload):
    family, prefixlen, flags, scope, index = IFADDRMSG.unpack_from(payload)
    a = parse_attrs(payload, IFADDRMSG.size)
    raw = a.get(IFA_LOCAL) or a.get(IFA_ADDRESS) or b""
    out = {"index": index, "family": family, "prefixlen": prefixlen, "scope": scope,
           "address": str(ipaddress.ip_address(raw)) if raw else "",
           "flags": struct.unpack("=I", a[IFA_FLAGS])[0] if IFA_FLAGS in a else flags}
    if IFA_CACHEINFO in a:
        pref, valid, _c, _t = CACHEINFO.unpack_from(a[IFA_CACHEINFO])
        out["preferred"], out["valid"] = pref, valid
    return out


def parse_route(payload):
    family, dst_len, _s, _tos, table, proto, scope, kind, _f = RTMSG.unpack_from(payload)
    a = parse_attrs(payload, RTMSG.size)

    def ip(k):
        return str(ipaddress.ip_address(a[k])) if k in a else ""
    if RTA_TABLE in a:
        table = struct.unpack("=I", a[RTA_TABLE])[0]
    return {"family": family, "dst": ip(RTA_DST) or ("default" if dst_len == 0 else ""),
            "dst_len": dst_len, "gateway": ip(RTA_GATEWAY), "table": table, "protocol": proto,
            "scope": scope, "type": kind,
            "oif": struct.unpack("=i", a[RTA_OIF])[0] if RTA_OIF in a else 0,
            "metric": struct.unpack("=I", a[RTA_PRIORITY])[0] if RTA_PRIORITY in a else 0}


def parse_rdnss(payload):
    """RTM_NEWNDUSEROPT -> (ifindex, [(address, lifetime)]) for RDNSS (25)."""
    family, opts_len, index, icmp_type, _code = NDUSEROPTMSG.unpack_from(payload)
    opts = payload[NDUSEROPTMSG.size:NDUSEROPTMSG.size + opts_len]
    servers, off = [], 0
    while off + 8 <= len(opts):
        otype, olen = opts[off], opts[off + 1] * 8
        if olen == 0:
            break
        if otype == 25 and olen >= 24:
            lifetime = struct.unpack_from("!I", opts, off + 4)[0]
            for p in range(off + 8, off + olen - 15, 16):
                servers.append((str(ipaddress.IPv6Address(opts[p:p + 16])), lifetime))
        off += olen
    return index, servers


# ------------------------------------------------------------------ socket ---

class Netlink:
    """A NETLINK_ROUTE socket. groups=0: requests; else an event listener."""

    def __init__(self, groups=0):
        self.sock = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW | socket.SOCK_CLOEXEC,
                                  socket.NETLINK_ROUTE)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        self.sock.bind((0, groups))
        self.seq = 0

    def fileno(self):
        return self.sock.fileno()

    def close(self):
        self.sock.close()

    def request(self, kind, flags, body):
        """Send a request; returns the reply payloads [(type, payload)].
        NetlinkError (with errno) when the kernel refuses."""
        self.seq += 1
        seq = self.seq
        self.sock.send(message(kind, flags | NLM_F_REQUEST | NLM_F_ACK, seq, body))
        out = []
        while True:
            data = self.sock.recv(1 << 16)
            for mtype, _fl, mseq, payload in split_messages(data):
                if mseq != seq:
                    continue
                if mtype == NLMSG_DONE:
                    return out
                if mtype == NLMSG_ERROR:
                    err = struct.unpack_from("=i", payload)[0]
                    if err:
                        raise NetlinkError(-err, os.strerror(-err))
                    return out
                out.append((mtype, payload))

    def read_events(self):
        """[(type, payload)] of everything waiting (call when readable)."""
        try:
            data = self.sock.recv(1 << 16, socket.MSG_DONTWAIT)
        except BlockingIOError:
            return []
        return [(t, p) for t, _f, _s, p in split_messages(data)
                if t not in (NLMSG_NOOP, NLMSG_DONE, NLMSG_ERROR)]

    # -- dumps
    def links(self):
        return [parse_link(p) for t, p in self.request(RTM_GETLINK, NLM_F_DUMP, ifinfo())
                if t == RTM_NEWLINK]

    def addresses(self, family=socket.AF_UNSPEC):
        body = IFADDRMSG.pack(family, 0, 0, 0, 0)
        out = [parse_addr(p) for t, p in self.request(RTM_GETADDR, NLM_F_DUMP, body)
               if t == RTM_NEWADDR]
        return [a for a in out if family in (socket.AF_UNSPEC, a["family"])]

    def routes(self, family=socket.AF_INET):
        body = RTMSG.pack(family, 0, 0, 0, 0, 0, 0, 0, 0)
        out = [parse_route(p) for t, p in self.request(RTM_GETROUTE, NLM_F_DUMP, body)
               if t == RTM_NEWROUTE]
        return [r for r in out if r["family"] == family]   # (a kernel without IPv6 answers v4)

    # -- changes
    def set_link(self, index, up=None, mtu=None):
        flags = change = 0
        if up is not None:
            change, flags = IFF_UP, IFF_UP if up else 0
        body = ifinfo(index, flags, change)
        if mtu:
            body += attr(IFLA_MTU, mtu)
        self.request(RTM_NEWLINK, 0, body)

    def add_address(self, index, address, prefixlen, broadcast=None, valid=INFINITY,
                    preferred=INFINITY, replace=True):
        ip = ipaddress.ip_address(address)
        fam = socket.AF_INET if ip.version == 4 else socket.AF_INET6
        body = ifaddr(index, prefixlen, fam) + attr(IFA_LOCAL, ip.packed) + attr(IFA_ADDRESS,
                                                                                   ip.packed)
        if broadcast:
            body += attr(IFA_BROADCAST, ip_bytes(broadcast))
        if valid != INFINITY:
            body += attr(IFA_CACHEINFO, CACHEINFO.pack(preferred, valid, 0, 0))
        flags = NLM_F_CREATE | (NLM_F_REPLACE if replace else NLM_F_EXCL)
        self.request(RTM_NEWADDR, flags, body)

    def del_address(self, index, address, prefixlen):
        ip = ipaddress.ip_address(address)
        fam = socket.AF_INET if ip.version == 4 else socket.AF_INET6
        self.request(RTM_DELADDR, 0, ifaddr(index, prefixlen, fam) + attr(IFA_LOCAL, ip.packed))

    @staticmethod
    def route_body(index, dst="0.0.0.0", dst_len=0, gateway=None, metric=0, src=None,
                   protocol=RTPROT_DHCP):
        scope = RT_SCOPE_UNIVERSE if gateway else RT_SCOPE_LINK
        body = rtmsg(socket.AF_INET, dst_len, protocol=protocol, scope=scope)
        if dst_len:
            body += attr(RTA_DST, ip_bytes(dst))
        if gateway:
            body += attr(RTA_GATEWAY, ip_bytes(gateway))
        body += attr(RTA_OIF, index)
        if metric:
            body += attr(RTA_PRIORITY, metric)
        if src:
            body += attr(RTA_PREFSRC, ip_bytes(src))
        return body

    def add_route(self, index, dst="0.0.0.0", dst_len=0, gateway=None, metric=0, src=None):
        self.request(RTM_NEWROUTE, NLM_F_CREATE | NLM_F_REPLACE,
                     self.route_body(index, dst, dst_len, gateway, metric, src))

    def del_route(self, index, dst="0.0.0.0", dst_len=0, gateway=None, metric=0):
        self.request(RTM_DELROUTE, 0, self.route_body(index, dst, dst_len, gateway, metric))

    # -- for tests (veth pairs in network namespaces)
    def add_veth(self, name, peer):
        peer_info = ifinfo() + attr(IFLA_IFNAME, peer)
        data = attr(VETH_INFO_PEER | 0x8000, peer_info)
        info = attr(IFLA_INFO_KIND, "veth") + attr(IFLA_INFO_DATA | 0x8000, data)
        body = ifinfo() + attr(IFLA_IFNAME, name) + attr(IFLA_LINKINFO | 0x8000, info)
        self.request(RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, body)

    def move_to_netns(self, index, pid):
        self.request(RTM_NEWLINK, 0, ifinfo(index) + attr(IFLA_NET_NS_PID, pid))

    def index_of(self, name):
        return socket.if_nametoindex(name)
