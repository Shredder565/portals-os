#!/usr/bin/python3
"""Unit tests for portals-netd (no root, no network changes, temp dirs only).

    python3 portals/tests/net/test_net.py      (or: python3 -m pytest portals/tests/net)
"""
import io
import json
import os
import shutil
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(TOP, "lib"))
sys.path.insert(0, HERE)

from fake_wpa import FakeWpa  # noqa: E402
from portals.net import (api, cli, config, dhcp, frontend, netlink, resolv, rfkill,  # noqa: E402
                         store, wifi, wpa)
from portals.net.loop import Loop  # noqa: E402

H = bytes.fromhex


# ================================================================ netlink ===

class FakeNlSock:
    """Captures what Netlink sends; answers every request with an ACK."""

    def __init__(self, replies=None):
        self.sent = []
        self.replies = replies

    def send(self, data):
        self.sent.append(data)
        return len(data)

    def recv(self, _n, *_flags):
        seq = struct.unpack_from("=I", self.sent[-1], 8)[0]
        if self.replies:
            return self.replies.pop(0)
        return netlink.message(netlink.NLMSG_ERROR, 0, seq,
                               struct.pack("=i", 0) + self.sent[-1][:16])


def fake_netlink(replies=None):
    nl = netlink.Netlink.__new__(netlink.Netlink)
    nl.sock, nl.seq = FakeNlSock(replies), 0
    return nl


class NetlinkTest(unittest.TestCase):
    def test_add_address_golden(self):
        nl = fake_netlink()
        nl.add_address(3, "192.168.1.10", 24, "192.168.1.255", valid=3600, preferred=3600)
        want = (H("44000000" "1400" "0505" "01000000" "00000000")     # nlmsghdr
                + H("02180000" "03000000")                             # ifaddrmsg
                + H("08000200" "c0a8010a")                             # IFA_LOCAL
                + H("08000100" "c0a8010a")                             # IFA_ADDRESS
                + H("08000400" "c0a801ff")                             # IFA_BROADCAST
                + H("14000600" "100e0000" "100e0000" "00000000" "00000000"))  # IFA_CACHEINFO
        self.assertEqual(nl.sock.sent[0], want)

    def test_route_and_link_golden(self):
        nl = fake_netlink()
        nl.add_route(2, gateway="192.168.1.1", metric=100)
        want = (H("34000000" "1800" "0505" "01000000" "00000000")
                + H("02000000" "fe100001" "00000000")   # rtmsg: inet, main, dhcp, universe, unicast
                + H("08000500" "c0a80101")              # RTA_GATEWAY
                + H("08000400" "02000000")              # RTA_OIF
                + H("08000600" "64000000"))             # RTA_PRIORITY 100
        self.assertEqual(nl.sock.sent[0], want)
        nl.set_link(2, up=True, mtu=1400)
        want = (H("28000000" "1000" "0500" "02000000" "00000000")
                + H("00000000" "02000000" "01000000" "01000000")     # ifinfomsg up/change
                + H("08000400" "78050000"))                          # IFLA_MTU
        self.assertEqual(nl.sock.sent[1], want)

    def test_parse_link_golden(self):
        payload = (H("00000100" "02000000" "41000100" "00000000")
                   + H("09000300" "65746830" "00000000")     # IFLA_IFNAME eth0
                   + H("08000400" "dc050000")                # IFLA_MTU 1500
                   + H("0a000100" "525400123456" "0000")     # IFLA_ADDRESS
                   + H("05001000" "06000000"))               # IFLA_OPERSTATE up
        link = netlink.parse_link(payload)
        self.assertEqual(link, {"index": 2, "type": 1, "flags": 0x10041, "name": "eth0",
                                "mac": "52:54:00:12:34:56", "mtu": 1500, "operstate": 6,
                                "up": True, "carrier": True})

    def test_parse_route_addr_rdnss_golden(self):
        r = netlink.parse_route(H("02000000" "fe100001" "00000000" "08000500" "c0a80101"
                                  "08000400" "02000000" "08000600" "64000000"))
        self.assertEqual((r["dst"], r["gateway"], r["oif"], r["metric"], r["protocol"]),
                         ("default", "192.168.1.1", 2, 100, 16))
        a = netlink.parse_addr(H("02180000" "03000000" "08000200" "c0a8010a"
                                 "14000600" "100e0000" "200e0000" "00000000" "00000000"))
        self.assertEqual((a["address"], a["prefixlen"], a["index"], a["preferred"], a["valid"]),
                         ("192.168.1.10", 24, 3, 3600, 3616))
        idx, servers = netlink.parse_rdnss(
            H("0a001800" "02000000" "86000000" "00000000")
            + H("19030000" "00000258" "20010db8000000000000000000000053"))
        self.assertEqual((idx, servers), (2, [("2001:db8::53", 600)]))

    def test_split_and_errors(self):
        two = (netlink.message(netlink.RTM_NEWLINK, 2, 7, b"\0" * 16)
               + netlink.message(netlink.NLMSG_DONE, 2, 7, b"\0\0\0\0"))
        self.assertEqual([m[0] for m in netlink.split_messages(two)],
                         [netlink.RTM_NEWLINK, netlink.NLMSG_DONE])
        nl = fake_netlink([netlink.message(netlink.NLMSG_ERROR, 0, 1, struct.pack("=i", -17)
                                           + b"\0" * 16)])
        with self.assertRaises(netlink.NetlinkError) as e:
            nl.add_route(2, gateway="10.0.0.1")
        self.assertEqual(e.exception.errno, 17)

    def test_real_dump_unprivileged(self):
        """Reading links needs no privileges."""
        nl = netlink.Netlink()
        try:
            names = [ln["name"] for ln in nl.links()]
        finally:
            nl.close()
        self.assertIn("lo", names)


# =================================================================== dhcp ===

MAC = "52:54:00:12:34:56"


def golden_ack(xid=0x12345678, mtype=5, yiaddr="c0a8010a"):
    return (H("02010600") + struct.pack("!I", xid) + H("00008000") + H("00000000")
            + H(yiaddr) + H("c0a80101") + H("00000000") + H("525400123456") + b"\0" * 10
            + b"\0" * 192 + H("63825363")
            + bytes([53, 1, mtype]) + H("3604c0a80101")        # 54 server id
            + H("330400015180")                               # 51 lease 86400
            + H("3a040000a8c0")                               # 58 T1 43200
            + H("3b0400012750")                               # 59 T2 75600
            + H("0104ffffff00")                               # 1 mask
            + H("0304c0a80101")                               # 3 router
            + H("0608c0a8010108080808")                       # 6 dns
            + H("0f08") + b"home.lan"                         # 15 domain
            + H("ff"))


class DhcpPacketTest(unittest.TestCase):
    def test_discover_golden(self):
        pkt = dhcp.build(dhcp.DISCOVER, 0x12345678, MAC,
                         options=dhcp.request_options(MAC, hostname="pc"))
        want = (H("01010600" "12345678" "0000" "8000") + b"\0" * 16
                + H("525400123456") + b"\0" * 10 + b"\0" * 192 + H("63825363")
                + H("350101")                         # 53 DISCOVER
                + H("3d0701525400123456")             # 61 client id
                + H("390205dc")                       # 57 max size 1500
                + H("0c02") + b"pc"                   # 12 hostname
                + H("370b0103060f1a1c33363a3b79")     # 55 parameter list
                + H("ff"))
        self.assertEqual(pkt, want.ljust(300, b"\0"))

    def test_request_golden(self):
        pkt = dhcp.build(dhcp.REQUEST, 1, MAC, options=dhcp.request_options(
            MAC, requested="192.168.1.10", server="192.168.1.1"))
        opts = pkt[240:]
        self.assertTrue(opts.startswith(H("350103" "3d0701525400123456" "3204c0a8010a"
                                          "3604c0a80101")))

    def test_parse_ack_options(self):
        msg = dhcp.parse(golden_ack())
        self.assertEqual((msg["op"], msg["type"], msg["xid"], msg["chaddr"], msg["yiaddr"]),
                         (2, dhcp.ACK, 0x12345678, MAC, "192.168.1.10"))
        lease = dhcp.lease_from(msg)
        self.assertEqual(lease, {"address": "192.168.1.10", "prefixlen": 24,
                                 "routers": ["192.168.1.1"], "dns": ["192.168.1.1", "8.8.8.8"],
                                 "domain": "home.lan", "broadcast": "", "server": "192.168.1.1",
                                 "lease_time": 86400, "t1": 43200, "t2": 75600, "mtu": 0,
                                 "routes": []})

    def test_lease_defaults_and_routes(self):
        pkt = bytearray(golden_ack())
        msg = dhcp.parse(bytes(pkt))
        del msg["options"][58], msg["options"][59], msg["options"][1]
        msg["options"][121] = H("18c0a802" "c0a80101" "00" "c0a801fe")
        lease = dhcp.lease_from(msg)
        self.assertEqual((lease["t1"], lease["t2"], lease["prefixlen"]), (43200, 75600, 24))
        self.assertEqual(lease["routes"], [("192.168.2.0", 24, "192.168.1.1"),
                                           ("0.0.0.0", 0, "192.168.1.254")])
        self.assertIsNone(dhcp.parse(b"\x02" * 300))   # no magic cookie

    def test_split_long_options_and_join(self):
        pkt = dhcp.build(dhcp.REQUEST, 1, MAC, options=[(119, b"x" * 300)])
        self.assertEqual(dhcp.parse_options(pkt[240:])[119], b"x" * 300)

    def test_ip_udp_headers(self):
        payload = b"hello dhcp"
        pkt = dhcp.ip_udp(payload)
        self.assertEqual(pkt[:20], H("45100026" "00000000" "4011" "7ab8" "00000000" "ffffffff"))
        self.assertEqual(dhcp.checksum(pkt[:20]), 0)
        self.assertEqual(pkt[20:26], H("00440043" "0012"))
        pseudo = pkt[12:20] + struct.pack("!BBH", 0, 17, 18)
        self.assertEqual(dhcp.checksum(pseudo + pkt[20:]), 0)
        reply = dhcp.ip_udp(payload, sport=67, dport=68)
        self.assertEqual(dhcp.udp_payload(reply), payload)
        self.assertIsNone(dhcp.udp_payload(pkt))       # to port 67, not ours

    def test_bpf_program_shape(self):
        self.assertEqual(len(dhcp.BPF), 9)
        for i, (code, jt, jf, _k) in enumerate(dhcp.BPF):
            if code & 0x07 == 0x05:   # jumps stay inside the program
                self.assertLess(i + 1 + max(jt, jf), len(dhcp.BPF))


class FakeClock:
    def __init__(self):
        self.t = 1000.0

    def __call__(self):
        return self.t


class Harness:
    """A Client wired to a fake clock; sent packets and callbacks recorded."""

    def __init__(self):
        import random
        self.clock = FakeClock()
        self.sent, self.bound, self.lost = [], [], []
        self.c = dhcp.Client(MAC, self.clock, self.send,
                             lambda lease, renewed: self.bound.append((dict(lease), renewed)),
                             lambda lease: self.lost.append(lease), hostname="pc",
                             rng=random.Random(1))

    def send(self, pkt, unicast_to=None, src=None):
        self.sent.append((dhcp.parse(pkt), unicast_to, src))

    def last(self):
        return self.sent[-1]

    def reply(self, mtype, yiaddr="c0a8010a", lease=86400):
        raw = bytearray(golden_ack(self.c.xid, mtype, yiaddr))
        if lease != 86400:
            i = raw.index(H("330400015180"))
            raw[i + 2:i + 6] = struct.pack("!I", lease)
            j = raw.index(H("3a040000a8c0"))
            raw[j + 2:j + 6] = struct.pack("!I", lease // 2)
            k = raw.index(H("3b0400012750"))
            raw[k + 2:k + 6] = struct.pack("!I", lease * 7 // 8)
        return self.c.on_packet(dhcp.parse(bytes(raw)))

    def advance(self, to):
        self.clock.t = to
        self.c.tick()


class DhcpStateTest(unittest.TestCase):
    def test_full_cycle_renew_rebind_expire(self):
        h = Harness()
        h.c.start()
        msg, uni, _ = h.last()
        self.assertEqual((msg["type"], uni, h.c.state), (dhcp.DISCOVER, None, dhcp.SELECTING))
        self.assertTrue(h.reply(dhcp.OFFER))
        msg, uni, _ = h.last()
        self.assertEqual((msg["type"], h.c.state), (dhcp.REQUEST, dhcp.REQUESTING))
        self.assertEqual(dhcp._ip(msg["options"][dhcp.O_SERVER]), "192.168.1.1")
        self.assertEqual(dhcp._ip(msg["options"][dhcp.O_REQ_IP]), "192.168.1.10")
        self.assertTrue(h.reply(dhcp.ACK, lease=1000))
        self.assertEqual(h.c.state, dhcp.BOUND)
        lease, renewed = h.bound[-1]
        self.assertFalse(renewed)
        self.assertEqual((lease["t1_at"], lease["t2_at"], lease["expiry"]), (1500, 1875, 2000))
        self.assertEqual(h.c.deadline, 1500)
        # T1: unicast REQUEST to the server with ciaddr, no 50/54
        n = len(h.sent)
        h.advance(1499)
        self.assertEqual(len(h.sent), n)
        h.advance(1500)
        msg, uni, src = h.last()
        self.assertEqual((h.c.state, msg["type"], uni, src, msg["ciaddr"]),
                         (dhcp.RENEWING, dhcp.REQUEST, "192.168.1.1", "192.168.1.10",
                          "192.168.1.10"))
        self.assertNotIn(dhcp.O_SERVER, msg["options"])
        self.assertNotIn(dhcp.O_REQ_IP, msg["options"])
        self.assertEqual(h.c.deadline, 1500 + 187.5)   # half the way to T2
        h.reply(dhcp.ACK, lease=1000)
        self.assertEqual((h.c.state, h.bound[-1][1]), (dhcp.BOUND, True))
        # No answers: renew retries, then rebind (broadcast) at T2, expire at the end
        h.advance(2000)   # new T1 = 1500 + 500
        self.assertEqual(h.c.state, dhcp.RENEWING)
        h.advance(2375)   # new T2
        msg, uni, src = h.last()
        self.assertEqual((h.c.state, uni, src), (dhcp.REBINDING, None, "192.168.1.10"))
        retries = 0
        while h.c.state == dhcp.REBINDING and retries < 50:
            h.advance(h.c.deadline)
            retries += 1
        self.assertEqual(len(h.lost), 1)
        self.assertEqual((h.c.state, h.last()[0]["type"]), (dhcp.SELECTING, dhcp.DISCOVER))

    def test_retransmit_backoff_and_wrong_xid(self):
        h = Harness()
        h.c.start()
        waits = []
        for _ in range(6):
            before = h.clock.t
            h.advance(h.c.deadline)
            waits.append(round(h.clock.t - before))
        for got, want in zip(waits, [4, 8, 16, 32, 64, 64]):   # +-1 s jitter
            self.assertLessEqual(abs(got - want), 1)
        xid = h.c.xid
        self.assertTrue(all(s[0]["xid"] == xid for s in h.sent))   # same transaction
        h.c.xid ^= 1
        bad = h.c.on_packet(dhcp.parse(golden_ack(xid, dhcp.OFFER)))
        self.assertFalse(bad)

    def test_nak_restarts(self):
        h = Harness()
        h.c.start()
        h.reply(dhcp.OFFER)
        h.reply(dhcp.NAK, yiaddr="00000000")
        self.assertEqual(h.c.state, dhcp.INIT)
        h.advance(h.c.deadline)
        self.assertEqual(h.last()[0]["type"], dhcp.DISCOVER)

    def test_init_reboot_and_fallback(self):
        h = Harness()
        saved = {"address": "192.168.1.10", "prefixlen": 24, "server": "192.168.1.1",
                 "expiry": 5000, "bound": True}
        h.c.start(saved)
        msg = h.last()[0]
        self.assertEqual((h.c.state, msg["type"]), (dhcp.REBOOTING, dhcp.REQUEST))
        self.assertEqual(dhcp._ip(msg["options"][dhcp.O_REQ_IP]), "192.168.1.10")
        self.assertNotIn(dhcp.O_SERVER, msg["options"])
        for _ in range(3):
            h.advance(h.c.deadline)
        self.assertEqual((h.c.state, h.last()[0]["type"]), (dhcp.SELECTING, dhcp.DISCOVER))
        self.assertEqual(h.lost, [])    # never applied, nothing to take away
        # expired saved lease: straight to DISCOVER
        h2 = Harness()
        h2.c.start(dict(saved, expiry=900))
        self.assertEqual(h2.c.state, dhcp.SELECTING)

    def test_release(self):
        h = Harness()
        h.c.start()
        h.reply(dhcp.OFFER)
        h.reply(dhcp.ACK)
        h.c.release()
        msg, uni, src = h.last()
        self.assertEqual((msg["type"], uni, msg["ciaddr"], h.c.state),
                         (dhcp.RELEASE, "192.168.1.1", "192.168.1.10", dhcp.STOPPED))
        self.assertEqual(dhcp._ip(msg["options"][dhcp.O_SERVER]), "192.168.1.1")


# ================================================================= resolv ===

class ResolvTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)

    def test_render_and_write(self):
        text = resolv.render(["10.0.0.1", "10.0.0.1", "8.8.8.8", "1.1.1.1", "9.9.9.9"],
                             ["home.lan", "", "home.lan"])
        self.assertEqual(text, resolv.HEADER + "search home.lan\nnameserver 10.0.0.1\n"
                         "nameserver 8.8.8.8\nnameserver 1.1.1.1\n")
        path = os.path.join(self.tmp, "resolv.conf")
        os.symlink("/run/NetworkManager/resolv.conf", path)
        self.assertTrue(resolv.write(path, ["10.0.0.1"]))
        self.assertFalse(os.path.islink(path))
        self.assertFalse(resolv.write(path, ["10.0.0.1"]))    # unchanged: not rewritten
        self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o644)
        with open(path) as f:
            self.assertIn("nameserver 10.0.0.1", f.read())

    def test_resolved_calls(self):
        calls = resolv.resolved_argv(3, ["10.0.0.1", "2001:db8::53"], ["home.lan"])
        self.assertEqual(calls[0][6:], ["SetLinkDNS", "ia(iay)", "3", "2",
                                        "2", "4", "10", "0", "0", "1",
                                        "10", "16", "32", "1", "13", "184"] + ["0"] * 11 + ["83"])
        self.assertEqual(calls[1][-6:], ["SetLinkDomains", "ia(sb)", "3", "1", "home.lan",
                                         "false"])
        ran = []
        self.assertTrue(resolv.resolved_set(3, ["10.0.0.1"], [], run=lambda a, **k: ran.append(a)
                                            or subprocess.CompletedProcess(a, 0)))
        self.assertEqual(len(ran), 3)


# ================================================================= rfkill ===

class RfkillTest(unittest.TestCase):
    def test_event_bytes_and_state(self):
        self.assertEqual(rfkill.change_all(rfkill.TYPE_WLAN, True), H("00000000" "01030100"))
        self.assertEqual(rfkill.change_all(rfkill.TYPE_ALL, False), H("00000000" "00030000"))
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp)
        for n, (typ, soft, hard) in {"rfkill0": ("wlan", 0, 0),
                                     "rfkill1": ("bluetooth", 1, 0)}.items():
            os.makedirs(os.path.join(tmp, n))
            for k, v in (("type", typ), ("soft", soft), ("hard", hard), ("name", "phy")):
                with open(os.path.join(tmp, n, k), "w") as f:
                    f.write(f"{v}\n")
        sw = rfkill.read_switches(tmp)
        self.assertEqual(rfkill.summary(sw), {"wifi_on": True, "wifi_hw": True,
                                              "airplane": False})
        with open(os.path.join(tmp, "rfkill0", "soft"), "w") as f:
            f.write("1\n")
        self.assertEqual(rfkill.summary(rfkill.read_switches(tmp)),
                         {"wifi_on": False, "wifi_hw": True, "airplane": True})
        dev = os.path.join(tmp, "dev")
        open(dev, "wb").close()
        rfkill.set_airplane(dev, True)
        with open(dev, "rb") as f:
            self.assertEqual(f.read(), H("00000000" "00030100"))


# ================================================================== store ===

NM_FILES = {
    "Home.nmconnection": "[connection]\nid=Home\nuuid=1\ntype=wifi\nautoconnect-priority=5\n"
                         "[wifi]\nmode=infrastructure\nssid=Home\n"
                         "[wifi-security]\nkey-mgmt=wpa-psk\npsk=correct horse\n",
    "Old.nmconnection": "[connection]\nid=Old\ntype=802-11-wireless\n"
                        "[802-11-wireless]\nssid=79;108;100;\nhidden=true\n"
                        "[802-11-wireless-security]\nkey-mgmt=sae\npsk=wpa3secret\n",
    "Cafe.nmconnection": "[connection]\nid=Cafe\ntype=wifi\nautoconnect=false\n"
                         "[wifi]\nssid=Cafe Free\n",
    "Corp.nmconnection": "[connection]\nid=Corp\ntype=wifi\n[wifi]\nssid=Corp\n"
                         "[wifi-security]\nkey-mgmt=wpa-eap\n[802-1x]\neap=peap\n",
    "Agent.nmconnection": "[connection]\nid=A\ntype=wifi\n[wifi]\nssid=Agent\n"
                          "[wifi-security]\nkey-mgmt=wpa-psk\npsk-flags=1\n",
    "Wep.nmconnection": "[connection]\nid=W\ntype=wifi\n[wifi]\nssid=Wep\n"
                        "[wifi-security]\nkey-mgmt=none\nwep-key0=abcde\n",
    "Wired.nmconnection": "[connection]\nid=Wired\ntype=ethernet\n",
}


class StoreTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)
        self.store = store.Store(os.path.join(self.tmp, "connections"))

    def test_save_modes_priority_forget(self):
        a = self.store.save("Home", "wpa", "password1")
        b = self.store.save("Café \"x\" ünïcode", "wpa", "password2")
        self.assertEqual((a["priority"], b["priority"]), (1, 2))
        self.assertEqual(stat.S_IMODE(os.stat(self.store.folder).st_mode), 0o700)
        for c in (a, b):
            self.assertEqual(stat.S_IMODE(os.stat(c["path"]).st_mode), 0o600)
        self.assertEqual([c["ssid"] for c in self.store.all()], ["Café \"x\" ünïcode", "Home"])
        self.assertEqual(self.store.get("Home")["psk"], "password1")
        with self.assertRaises(ValueError):
            self.store.save("Bad", "wpa", "short")
        self.assertTrue(self.store.forget("Home"))
        self.assertFalse(self.store.forget("Home"))

    def test_import_networkmanager(self):
        nm = os.path.join(self.tmp, "nm")
        os.makedirs(nm)
        for name, text in NM_FILES.items():
            with open(os.path.join(nm, name), "w") as f:
                f.write(text)
        stamp = os.path.join(self.tmp, "state", "nm-imported")
        added = store.import_networkmanager(self.store, nm, stamp)
        self.assertEqual(sorted(added), ["Cafe Free", "Home", "Old"])
        home, old, cafe = (self.store.get(s) for s in ("Home", "Old", "Cafe Free"))
        self.assertEqual((home["security"], home["psk"], home["priority"]),
                         ("wpa", "correct horse", 5))
        self.assertEqual((old["psk"], old["hidden"]), ("wpa3secret", True))
        self.assertEqual((cafe["security"], cafe["autoconnect"]), ("open", False))
        self.assertEqual(stat.S_IMODE(os.stat(home["path"]).st_mode), 0o600)
        self.assertEqual(store.import_networkmanager(self.store, nm, stamp), [])   # once


# ==================================================================== wpa ===

class WpaParseTest(unittest.TestCase):
    def test_scan_results(self):
        from fake_wpa import SCAN
        nets = wpa.parse_scan_results(SCAN)
        self.assertEqual([(n["ssid"], n["signal"], n["security"]) for n in nets], [
            ("Home", 75, "WPA2"), ("Mixed", 67, "WPA2 WPA3"), ("Corp", 58, "WPA2 802.1X"),
            ("Cafe Free", 50, ""), ("New’s WPA3", 17, "WPA3")])
        self.assertEqual(nets[0]["bssid"], "aa:aa:aa:aa:aa:01")   # the strongest BSS

    def test_decode_and_settings(self):
        self.assertEqual(wpa.decode_ssid(r'a\"b\\c\x41\xe2\x80\x99'), 'a"b\\cA’')
        s = dict(wpa.network_settings({"ssid": "Home", "security": "wpa", "psk": 'pa"ss word',
                                       "priority": 3}))
        self.assertEqual(s, {"ssid": "486f6d65", "key_mgmt": "WPA-PSK WPA-PSK-SHA256 SAE",
                             "psk": '"pa"ss word"', "ieee80211w": "1", "priority": "3"})
        s = dict(wpa.network_settings({"ssid": "x", "security": "open", "hidden": True}))
        self.assertEqual((s["key_mgmt"], s["scan_ssid"]), ("NONE", "1"))
        s = dict(wpa.network_settings({"ssid": "x", "psk": "AB" * 32}))
        self.assertEqual((s["key_mgmt"], s["psk"]), ("WPA-PSK WPA-PSK-SHA256", "ab" * 32))
        self.assertEqual(wpa.parse_event('<3>CTRL-EVENT-SSID-TEMP-DISABLED id=0 ssid="My Net" '
                                         'auth_failures=1 duration=10 reason=WRONG_KEY')[1],
                         {"id": "0", "ssid": "My Net", "auth_failures": "1", "duration": "10",
                          "reason": "WRONG_KEY"})


class FakeDaemon:
    def __init__(self, tmp):
        self.cfg = config.Config({"run_dir": os.path.join(tmp, "run")})
        self.loop = Loop()
        self.store = store.Store(os.path.join(tmp, "connections"))
        self.connected, self.disconnected = [], []

    def changed(self):
        pass

    def wifi_connected(self, dev):
        self.connected.append(dev.ssid)

    def wifi_disconnected(self, dev, user=False):
        self.disconnected.append(user)


class WifiDeviceTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)
        self.d = FakeDaemon(self.tmp)
        self.d.store.save("Saved", "wpa", "savedpass1", priority=4)
        self.fake = FakeWpa(os.path.join(self.tmp, "run", "wpa"),
                            passwords={"Home": "rightpass", "Saved": "savedpass1"},
                            scan=__import__("fake_wpa").SCAN
                            + "aa:aa:aa:aa:aa:09\t2412\t-65\t[WPA2-PSK-CCMP][ESS]\tSaved\n")
        self.addCleanup(self.fake.close)
        self.dev = wifi.WifiDevice(self.d, "wlan0", spawn=False)
        self.dev.start()
        self.addCleanup(self.dev.stop)

    def pump(self, cond, timeout=3):
        end = time.monotonic() + timeout
        while time.monotonic() < end and not cond():
            self.d.loop.run_once(0.05)
        return cond()

    def connect(self, ssid, pw):
        out = []
        self.dev.connect(ssid, pw, False, out.append)
        self.assertTrue(self.pump(lambda: out))
        return out[0]

    def test_sync_scan_connect_wrong_password_forget(self):
        self.assertEqual([bytes.fromhex(n["ssid"]).decode() for n in self.fake.networks.values()],
                         ["Saved"])           # saved networks handed over, enabled
        self.assertFalse(next(iter(self.fake.networks.values()))["disabled"])
        got = []
        self.dev.scan(got.append, force=True)
        self.assertTrue(self.pump(lambda: got))
        nets = {n["ssid"]: n for n in got[0]}
        self.assertEqual(nets["Home"]["security"], "WPA2")
        self.assertTrue(nets["Saved"]["saved"])
        # Wrong password: the 4-way handshake failure fails the request, nothing saved
        r = self.connect("Home", "wrongpass")
        self.assertEqual((r["ok"], r["code"]), (False, "wrong_password"))
        self.assertIn("Check the password", r["error"])
        self.assertIsNone(self.d.store.get("Home"))
        self.assertEqual(sorted(bytes.fromhex(n["ssid"]).decode()
                                for n in self.fake.networks.values()), ["Saved"])
        # Right password: connected, saved (root-only file), others re-enabled
        r = self.connect("Home", "rightpass")
        self.assertEqual(r, {"ok": True, "ssid": "Home"})
        saved = self.d.store.get("Home")
        self.assertEqual((saved["psk"], saved["priority"]), ("rightpass", 5))
        self.assertEqual(stat.S_IMODE(os.stat(saved["path"]).st_mode), 0o600)
        self.assertEqual(self.d.connected[-1], "Home")
        self.assertEqual(self.dev.status()["ssid"], "Home")
        self.assertEqual(self.dev.status()["signal"], 70)    # SIGNAL_POLL -48 dBm
        self.assertTrue(all(not n["disabled"] for n in self.fake.networks.values()))
        self.assertTrue(any(n["in_use"] for n in self.dev.networks() if n["ssid"] == "Home"))
        self.assertEqual(self.connect("Home", None), {"ok": True, "ssid": "Home"})  # already on
        # Saved network without a password
        r = self.connect("Saved", None)
        self.assertTrue(r["ok"])
        # Unknown secured network without password; enterprise refused
        self.assertEqual(self.connect("Mixed", None)["code"], "need_password")
        self.assertEqual(self.connect("Corp", "whatever1")["code"], "unsupported")
        self.assertEqual(self.connect("Home", "short")["code"], "bad_password")
        # Open network
        self.assertTrue(self.connect("Cafe Free", None)["ok"])
        self.assertEqual(self.d.store.get("Cafe Free")["security"], "open")
        # Forget the connected one: removed from wpa_supplicant and disk
        self.assertTrue(self.dev.forget("Cafe Free"))
        self.assertIsNone(self.d.store.get("Cafe Free"))
        self.assertTrue(self.pump(lambda: self.dev.ssid == ""))
        # User disconnect
        self.connect("Home", None)
        self.dev.disconnect()
        self.assertEqual(self.d.disconnected[-1], True)
        self.assertIn("DISCONNECT", self.fake.commands)
        self.assertFalse(any("rightpass" in c for c in self.fake.commands[:2]))

    def test_saved_password_changed(self):
        self.fake.passwords["Saved"] = "newpass12"
        r = self.connect("Saved", None)
        self.assertEqual(r["code"], "wrong_password")
        self.assertRegex(r["error"], r"password.*required")   # Settings asks again


# ==================================================================== api ===

class ApiTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)
        self.path = os.path.join(self.tmp, "netd.sock")
        self.loop = Loop()
        self.uid = 1000
        self.sessions = {1000: True, 1001: False}
        self.policy = api.Policy(session_check=lambda uid: self.sessions.get(uid, False))
        self.pending = []

        def handler(client, req, reply):
            if req["cmd"] == "wifi.connect":
                self.pending.append(reply)      # deferred
            elif req["cmd"] in ("status", "watch"):
                reply({"ok": True, "state": "connected", "uid": client.uid})
            else:
                reply({"ok": True})
        self.server = api.Server(self.loop, self.path, handler, self.policy,
                                 cred=lambda s: (1, self.uid, self.uid))
        self.thread = threading.Thread(target=self.loop.run, daemon=True)
        self.thread.start()
        self.addCleanup(self.stop)

    def stop(self):
        self.loop.stop()
        self.thread.join(2)
        self.server.close()

    def call(self, req):
        return api.call(req, path=self.path, timeout=5)

    def test_protocol_and_permissions(self):
        self.assertEqual(stat.S_IMODE(os.stat(self.path).st_mode), 0o666)
        self.assertEqual(self.call({"cmd": "status", "id": 7}),
                         {"ok": True, "state": "connected", "uid": 1000, "id": 7})
        self.assertEqual(self.call({"cmd": "nope"})["code"], "unknown")
        self.assertEqual(self.call({"cmd": "airplane", "on": True}), {"ok": True})
        self.uid = 1001     # signed in remotely / not at the screen
        self.assertEqual(self.call({"cmd": "status"})["ok"], True)    # reading is fine
        r = self.call({"cmd": "wifi.forget", "ssid": "x"})
        self.assertEqual((r["ok"], r["code"]), (False, "denied"))
        self.uid = 0
        self.assertTrue(self.call({"cmd": "wifi.forget", "ssid": "x"})["ok"])
        s = socket.socket(socket.AF_UNIX)
        s.connect(self.path)
        s.sendall(b"not json\n")
        self.assertEqual(json.loads(s.recv(4096))["code"], "bad_request")
        s.close()

    def test_deferred_reply_and_watch(self):
        out = []
        t = threading.Thread(target=lambda: out.append(self.call(
            {"cmd": "wifi.connect", "ssid": "Home"})))
        t.start()
        end = time.monotonic() + 3
        while not self.pending and time.monotonic() < end:
            time.sleep(0.01)
        self.loop.call_soon_threadsafe(lambda: self.pending[0]({"ok": True, "ssid": "Home"}))
        t.join(3)
        self.assertEqual(out, [{"ok": True, "ssid": "Home"}])
        w = api.watch(self.path, timeout=3)
        self.assertEqual(next(w)["state"], "connected")
        self.loop.call_soon_threadsafe(lambda: self.server.broadcast({"event": "status",
                                                                      "state": "connecting"}))
        self.assertEqual(next(w), {"event": "status", "state": "connecting"})
        w.close()

    def test_loginctl_check(self):
        def run(argv, **_k):
            if argv[1] == "show-user":
                return subprocess.CompletedProcess(argv, 0, "c2 7\n", "")
            props = {"c2": "Active=no\nRemote=no\nClass=user\n",
                     "7": "Active=yes\nRemote=no\nClass=user\n"}[argv[2]]
            return subprocess.CompletedProcess(argv, 0, props, "")
        self.assertTrue(api.loginctl_active_local(1000, run=run))

        def remote(argv, **_k):
            if argv[1] == "show-user":
                return subprocess.CompletedProcess(argv, 0, "3\n", "")
            return subprocess.CompletedProcess(argv, 0, "Active=yes\nRemote=yes\n", "")
        self.assertFalse(api.loginctl_active_local(1000, run=remote))
        self.assertFalse(api.loginctl_active_local(
            1000, run=lambda a, **k: subprocess.CompletedProcess(a, 1, "", "no user")))


# ==================================================================== cli ===

STATUS = {"ok": True, "version": 1, "managing": True, "reason": "", "state": "connected",
          "connectivity": "unknown", "wifi_on": True, "wifi_hw": True, "airplane": False,
          "dns": ["192.168.1.1"],
          "links": [{"name": "enp1s0", "index": 2, "type": "ethernet", "mac": MAC,
                     "managed": True, "up": True, "carrier": False, "mtu": 1500,
                     "state": "unavailable", "ipv4": [], "ipv6": [], "gateway": "", "dns": [],
                     "domain": ""},
                    {"name": "wlan0", "index": 3, "type": "wifi", "mac": MAC, "managed": True,
                     "up": True, "carrier": True, "mtu": 1500, "state": "connected",
                     "ipv4": ["192.168.1.10/24"], "ipv6": ["fe80::1/64"],
                     "gateway": "192.168.1.1", "dns": ["192.168.1.1"], "domain": "home.lan",
                     "dhcp": {"state": "bound", "server": "192.168.1.1", "expires_in": 3500},
                     "wifi": {"wpa_state": "COMPLETED", "ssid": "Home", "bssid": "", "signal": 80,
                              "security": "WPA2", "connecting": "", "error": ""}}]}
NETS = [{"ssid": "Home", "signal": 80, "security": "WPA2", "in_use": True, "saved": True},
        {"ssid": "Cafe", "signal": 30, "security": "", "in_use": False, "saved": False}]


class FakeNetd:
    """A real api.Server with canned answers (for the CLI and Settings)."""

    def __init__(self, tmp):
        self.path = os.path.join(tmp, "netd.sock")
        self.requests = []
        self.loop = Loop()
        self.server = api.Server(self.loop, self.path, self.handle,
                                 api.Policy(session_check=lambda uid: True))
        self.thread = threading.Thread(target=self.loop.run, daemon=True)
        self.thread.start()

    def handle(self, client, req, reply):
        self.requests.append(req)
        cmd = req["cmd"]
        if cmd in ("status", "watch"):
            reply(STATUS)
        elif cmd == "wifi.list":
            reply({"ok": True, "networks": NETS})
        elif cmd == "saved":
            reply({"ok": True, "saved": [{"ssid": "Home", "security": "wpa", "priority": 1,
                                          "autoconnect": True, "hidden": False}]})
        elif cmd == "wifi.connect":
            if req.get("password") == "rightpass" or req["ssid"] == "Cafe":
                reply({"ok": True, "ssid": req["ssid"]})
            else:
                reply({"ok": False, "code": "wrong_password",
                       "error": "Couldn't connect. Check the password and try again."})
        else:
            reply({"ok": True})

    def close(self):
        self.loop.stop()
        self.thread.join(2)
        self.server.close()


class CliTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)
        self.netd = FakeNetd(self.tmp)
        self.addCleanup(self.netd.close)
        os.environ["PORTALS_NETD_SOCKET"] = self.netd.path
        self.addCleanup(os.environ.pop, "PORTALS_NETD_SOCKET", None)

    def run_cli(self, *argv, stdin=""):
        out = io.StringIO()
        rc = cli.main(list(argv), out=out, stdin=io.StringIO(stdin))
        return rc, out.getvalue()

    def test_status_text_and_json(self):
        rc, text = self.run_cli("status")
        self.assertEqual(rc, 0)
        self.assertEqual(text, (
            "State: connected (portals-netd)\n"
            "Wi-Fi: on    Airplane mode: off\n"
            "DNS: 192.168.1.1\n"
            "\n"
            "enp1s0    ethernet  unavailable\n"
            "\n"
            "wlan0     wifi      connected  “Home” 80%\n"
            "          IPv4 192.168.1.10/24  gateway 192.168.1.1\n"
            "          IPv6 fe80::1/64\n"
            "          DHCP from 192.168.1.1, bound, lease 3500s left\n"))
        rc, text = self.run_cli("status", "--json")
        st = json.loads(text)
        self.assertEqual((st["running"], st["state"], len(st["digest"])), (True, "connected", 16))
        # long-poll: a different known digest returns at once
        rc, text = self.run_cli("status", "--json", "--wait-change", "5", "--known", "x")
        self.assertEqual(json.loads(text)["digest"], st["digest"])

    def test_wifi_commands(self):
        rc, text = self.run_cli("wifi", "list", "--rescan")
        self.assertEqual(text, "IN-USE SIGNAL    SECURITY     SSID\n"
                               "*      ▂▄▆█  80% WPA2         Home\n"
                               "       ▂▄    30% open         Cafe\n")
        self.assertEqual(self.netd.requests[-1], {"cmd": "wifi.list", "rescan": True})
        rc, text = self.run_cli("wifi", "connect", "Home", "--password-stdin", stdin="rightpass\n")
        self.assertEqual((rc, text), (0, "Connected to Home.\n"))
        self.assertEqual(self.netd.requests[-1]["password"], "rightpass")
        rc, _ = self.run_cli("wifi", "connect", "Home", "--password-stdin", stdin="bad\n")
        self.assertEqual(rc, 1)
        self.assertEqual(self.run_cli("wifi", "forget", "Home"), (0, "Forgot Home.\n"))
        self.assertEqual(self.run_cli("airplane", "on")[0], 0)
        self.assertEqual(self.netd.requests[-1], {"cmd": "airplane", "on": True})
        self.assertEqual(self.run_cli("wifi", "off")[0], 0)
        self.assertEqual(self.netd.requests[-1], {"cmd": "wifi.radio", "on": False})
        self.assertEqual(self.run_cli("wifi", "saved"), (0, "Home\twpa\tpriority 1\n"))

    def test_ask_password_window(self):
        asked = []

        def ask(ssid, again=False):
            asked.append((ssid, again))
            return "wrong1234" if len(asked) == 1 else "rightpass"
        orig = cli.ask_password_gui
        cli.ask_password_gui = ask
        self.addCleanup(setattr, cli, "ask_password_gui", orig)
        rc, text = self.run_cli("wifi", "connect", "Home", "--ask-password")
        self.assertEqual((rc, text), (0, "Connected to Home.\n"))
        self.assertEqual(asked, [("Home", False), ("Home", True)])
        cli.ask_password_gui = lambda ssid, again=False: None      # cancelled
        self.assertEqual(self.run_cli("wifi", "connect", "Home", "--ask-password")[0], 1)

    def test_no_daemon_and_use_plan(self):
        os.environ["PORTALS_NETD_SOCKET"] = os.path.join(self.tmp, "missing.sock")
        rc, text = self.run_cli("status", "--json")
        self.assertEqual((rc, json.loads(text)["running"]), (3, False))
        self.assertEqual(self.run_cli("wifi", "list")[0], 3)
        rc, text = self.run_cli("use", "portals", "--dry-run")
        self.assertEqual(rc, 0)
        self.assertIn("$ systemctl mask NetworkManager.service\n", text)
        self.assertEqual(cli.switch_plan("networkmanager", running=False), [
            ["systemctl", "disable", "portals-netd.service"],
            ["systemctl", "unmask", "NetworkManager.service"],
            ["systemctl", "enable", "NetworkManager.service",
             "NetworkManager-wait-online.service"]])
        self.assertEqual(cli.switch_plan("portals", running=True)[-1],
                         ["systemctl", "restart", "portals-netd.service"])
        self.assertEqual(self.run_cli("use", "bogus")[0], 2)

    def test_frontend_for_settings(self):
        self.assertTrue(frontend.available(self.netd.path))
        st = frontend.read_state(rescan=True)
        self.assertEqual(st["wifi"], {"device": "wlan0", "type": "wifi", "connection": "Home",
                                      "state": "connected"})
        self.assertEqual(st["ethernet"]["state"], "unavailable")   # "cable unplugged"
        self.assertEqual(st["networks"][0], {"ssid": "Home", "signal": 80, "security": "WPA2",
                                             "in_use": True})
        self.assertEqual(st["saved"], ["Home"])
        self.assertEqual(st["details"]["wlan0"]["IP4.ADDRESS"], ["192.168.1.10/24"])
        self.assertEqual((st["wifi_on"], st["airplane"]), (True, False))
        frontend.connect("Cafe")
        with self.assertRaisesRegex(frontend.NetdError, "Check the password"):
            frontend.connect("Home", "nope")
        with self.assertRaisesRegex(frontend.NetdError, "Enterprise"):
            frontend.connect("Corp", "x", "WPA2 802.1X")
        frontend.set_airplane(True)
        self.assertEqual(self.netd.requests[-1], {"cmd": "airplane", "on": True})
        self.assertFalse(frontend.available(os.path.join(self.tmp, "none.sock")))


# ================================================================= daemon ===

class DaemonMonitorTest(unittest.TestCase):
    """With NetworkManager running, the daemon only reports (no privileges needed)."""

    def test_status_only_while_networkmanager_runs(self):
        from portals.net import daemon as dmod
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp)
        proc = os.path.join(tmp, "proc")
        for pid, comm in (("1", "systemd"), ("812", "NetworkManager"), ("self", "x")):
            os.makedirs(os.path.join(proc, pid))
            with open(os.path.join(proc, pid, "comm"), "w") as f:
                f.write(comm + "\n")
        self.assertTrue(dmod.networkmanager_running(proc))
        os.unlink(os.path.join(proc, "812", "comm"))
        self.assertFalse(dmod.networkmanager_running(proc))

        cfg = config.Config({k: os.path.join(tmp, k) for k in (
            "socket", "run_dir", "state_dir", "connections_dir", "resolv_conf",
            "nm_connections_dir", "rfkill_dev", "rfkill_sys", "resolved_socket")})
        orig = dmod.networkmanager_running
        dmod.networkmanager_running = lambda proc="/proc": True
        self.addCleanup(setattr, dmod, "networkmanager_running", orig)
        d = dmod.Daemon(cfg)
        d.start()
        self.addCleanup(d.stop)
        st = d.status()
        self.assertEqual((st["managing"], st["reason"]), (False, "NetworkManager is running"))
        self.assertTrue(all(not ln["managed"] for ln in st["links"]))
        out = []
        d._handle(None, {"cmd": "wifi.connect", "ssid": "Home", "password": "x" * 8}, out.append)
        self.assertEqual(out[-1]["code"], "not_managing")
        self.assertFalse(os.path.exists(cfg.resolv_conf))   # nothing written


# ================================================================= config ===

class ConfigUnitTest(unittest.TestCase):
    def test_wants_and_unit_file(self):
        c = config.Config()
        self.assertTrue(c.wants("enp3s0"))
        self.assertTrue(c.wants("wlan0"))
        self.assertFalse(c.wants("docker0"))
        self.assertFalse(c.wants("veth12ab"))
        self.assertTrue(config.Config({"interfaces": "veth0"}).wants("veth0"))
        self.assertFalse(config.Config({"interfaces": "veth0"}).wants("eth0"))
        cp = __import__("configparser").ConfigParser(interpolation=None)
        cp.read(os.path.join(TOP, "share", "net", "netd.conf"))
        self.assertTrue(set(cp["netd"]) <= set(config.DEFAULTS))

    @unittest.skipUnless(shutil.which("systemd-analyze"), "systemd-analyze not available")
    def test_systemd_analyze_verify(self):
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp)
        with open(os.path.join(TOP, "share", "net", "portals-netd.service")) as f:
            unit = f.read().replace("/usr/sbin/portals-netd", "/bin/true")
        path = os.path.join(tmp, "portals-netd.service")
        with open(path, "w") as f:
            f.write(unit)
        r = subprocess.run(["systemd-analyze", "verify", path], capture_output=True, text=True,
                           env=dict(os.environ, SYSTEMD_LOG_LEVEL="warning"))
        problems = [ln for ln in (r.stderr + r.stdout).splitlines()
                    if "portals-netd" in ln and "Unit file is not in" not in ln]
        self.assertEqual(problems, [], r.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
