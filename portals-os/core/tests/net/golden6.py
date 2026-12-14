#!/usr/bin/env python3
"""golden6.py - the expected bytes of test_ipv6.c, computed independently
of the C stack (struct, hashlib, ipaddress). Run it to see them; the
strings are pasted into test_ipv6.c.
"""
import hashlib, ipaddress, struct

MAC = bytes.fromhex("525400123456")
PEER_MAC = bytes.fromhex("020000000099")
SECRET = bytes(range(16))                    # test_ipv6.c sets ip6_secret to 00 01 .. 0f


def a6(s):
    return ipaddress.IPv6Address(s).packed


def csum(b):
    if len(b) & 1:
        b += b"\0"
    s = sum(struct.unpack("!%dH" % (len(b) // 2), b))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return ~s & 0xFFFF


def icmp6(src, dst, typ, code, body):
    m = struct.pack(">BBH", typ, code, 0) + body
    c = csum(src + dst + struct.pack(">IxxxB", len(m), 58) + m)
    return m[:2] + struct.pack(">H", c) + m[4:]


def ip6(src, dst, nh, payload, hlim):
    return struct.pack(">IHBB", 0x60000000, len(payload), nh, hlim) + src + dst + payload


def eth(dst, src, payload):
    return dst + src + b"\x86\xdd" + payload


def mmac(a):
    return b"\x33\x33" + a[12:]


def sn(a):
    return a6("ff02::1:ff00:0")[:13] + a[13:]


def udp6(src, dst, sport, dport, data):
    u = struct.pack(">HHHH", sport, dport, 8 + len(data), 0) + data
    c = csum(src + dst + struct.pack(">IxxxB", len(u), 17) + u) or 0xFFFF
    return u[:6] + struct.pack(">H", c) + u[8:]


LL = a6("fe80::5054:ff:fe12:3456")
out = {}
# DAD neighbour solicitation for the EUI-64 link-local address (from ::)
out["dad_ns"] = eth(mmac(sn(LL)), MAC, ip6(bytes(16), sn(LL), 58, icmp6(bytes(16), sn(LL), 135, 0, bytes(4) + LL), 255))
# MLDv2 report from ::, CHANGE_TO_EXCLUDE {} for the solicited-node group (hop-by-hop router alert)
mld = struct.pack(">HH", 0, 1) + struct.pack(">BBH", 4, 0, 0) + sn(LL)
mld = icmp6(bytes(16), a6("ff02::16"), 143, 0, mld)
hbh = bytes([58, 0, 5, 2, 0, 0, 1, 0])
out["mld"] = eth(mmac(a6("ff02::16")), MAC, ip6(bytes(16), a6("ff02::16"), 0, hbh + mld, 1))
# router solicitation from the link-local address, source link-layer option
out["rs"] = eth(mmac(a6("ff02::2")), MAC, ip6(LL, a6("ff02::2"), 58, icmp6(LL, a6("ff02::2"), 133, 0, bytes(4) + b"\x01\x01" + MAC), 255))
# neighbour advertisement answering fe80::99's solicitation (S + O, target link-layer address)
PEER_LL = a6("fe80::99")
out["na"] = eth(PEER_MAC, MAC, ip6(LL, PEER_LL, 58, icmp6(LL, PEER_LL, 136, 0, b"\x60\0\0\0" + LL + b"\x02\x01" + MAC), 255))
# SLAAC (EUI-64): 2001:db8:1::5054:ff:fe12:3456; address resolution for 2001:db8:1::99 from it
G = a6("2001:db8:1::5054:ff:fe12:3456")
N = a6("2001:db8:1::99")
out["ns_resolve"] = eth(mmac(sn(N)), MAC, ip6(G, sn(N), 58, icmp6(G, sn(N), 135, 0, bytes(4) + N + b"\x01\x01" + MAC), 255))
# the UDP datagram that waited for it
out["udp6"] = eth(PEER_MAC, MAC, ip6(G, N, 17, udp6(G, N, 1234, 5678, b"hello6"), 64))
# RFC 7217 interface ids: SHA-256(prefix(8) | MAC | DAD_Counter | secret)[:8]
for name, prefix, counter in (("iid_ll", a6("fe80::")[:8], 0), ("iid_g0", a6("2001:db8:1::")[:8], 0),
                              ("iid_g1", a6("2001:db8:1::")[:8], 1)):
    out[name] = hashlib.sha256(prefix + MAC + bytes([counter]) + SECRET).digest()[:8]
out["sha_abc"] = hashlib.sha256(b"abc").digest()
# DHCPv6: DUID-LL, DUID-LLT (time 0x2A2B2C2D), Solicit / Information-request / Request
duid_ll = struct.pack(">HH", 3, 1) + MAC
out["duid_llt"] = struct.pack(">HHI", 1, 1, 0x2A2B2C2D) + MAC


def opt(code, data):
    return struct.pack(">HH", code, len(data)) + data


ORO = opt(6, struct.pack(">HH", 23, 24))
out["solicit"] = bytes([1, 0x12, 0x34, 0x56]) + opt(1, duid_ll) + opt(8, b"\0\x64") + opt(3, struct.pack(">III", 0x00123456, 0, 0)) + ORO
out["info_req"] = bytes([11, 0xAB, 0xCD, 0xEF]) + opt(1, duid_ll) + opt(8, b"\0\0") + ORO
server_id = struct.pack(">HH", 3, 1) + PEER_MAC
iaaddr = opt(5, a6("2001:db8:1::d:1") + struct.pack(">II", 0, 0))
out["request"] = bytes([3, 0x12, 0x34, 0x57]) + opt(1, duid_ll) + opt(2, server_id) + opt(8, b"\0\0") + \
    opt(3, struct.pack(">III", 0x00123456, 0, 0) + iaaddr) + ORO
# DNS AAAA question
out["aaaa_query"] = struct.pack(">HHHHHH", 0x1234, 0x0100, 1, 0, 0, 0) + b"\x04ipv6\x07example\x03com\x00" + struct.pack(">HH", 28, 1)
# ICMPv6 echo request checksum example (RFC 4443 over the pseudo header)
out["echo"] = icmp6(a6("2001:db8::1"), a6("2001:db8::2"), 128, 0, struct.pack(">HH", 0x1234, 1) + b"abcd")

for k, v in out.items():
    print('#define G_%s "%s"' % (k.upper(), v.hex()))
