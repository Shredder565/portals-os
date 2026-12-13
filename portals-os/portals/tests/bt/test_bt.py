#!/usr/bin/python3
"""Tests for portals-bluetooth (no Bluetooth hardware, no root, temp dirs only).

The kernel is replaced by fakes (btfakes.py) that speak the real wire formats:
management frames, ATT, SDP, uhid events. Tests that need the real kernel
(AF_BLUETOOTH, /dev/vhci, /dev/uhid) run only where it has them.

    python3 portals/tests/bt/test_bt.py      (or: python3 -m pytest portals/tests/bt)
"""
import configparser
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

import btfakes as fakes  # noqa: E402
from btfakes import ADAPTER, FakeKernel, FakeRemote, wait_for  # noqa: E402
from portals.bt import (api, att, bluez, classic, cli, config, daemon, devclass,  # noqa: E402
                        frontend, hogp, mgmt, store, uhid)
from portals.net import rfkill  # noqa: E402

H = bytes.fromhex
MOUSE = "C4:11:22:33:44:55"         # LE, static random address
KEYB = "00:1F:20:AA:BB:CC"          # classic keyboard
PHONE_RPA = "4B:01:02:03:04:05"     # resolvable private address
PHONE_ID = "F0:99:88:77:66:55"      # its identity (static)
HEADSET = "00:22:33:44:55:66"


# ================================================================== mgmt ===

class MgmtTest(unittest.TestCase):
    def test_command_frames(self):
        self.assertEqual(mgmt.frame(mgmt.SET_POWERED, 0, mgmt.u8(1)), H("05000000010001"))
        self.assertEqual(mgmt.frame(mgmt.READ_INDEX_LIST, mgmt.INDEX_NONE), H("0300ffff0000"))
        self.assertEqual(mgmt.pair_device("00:11:22:33:44:55", 1, mgmt.IO_KEYBOARD_DISPLAY),
                         H("554433221100" "01" "04"))
        self.assertEqual(mgmt.unpair_device("00:11:22:33:44:55", 0), H("554433221100" "00" "01"))
        self.assertEqual(mgmt.add_device(MOUSE, 2, mgmt.ACTION_AUTO_CONNECT),
                         H("5544332211c4" "02" "02"))
        self.assertEqual(mgmt.set_discoverable(True, 180), H("01b400"))
        self.assertEqual(mgmt.passkey_reply("00:11:22:33:44:55", 0, 123456),
                         H("554433221100" "00" "40e20100"))
        self.assertEqual(mgmt.pin_code_reply("00:11:22:33:44:55", 0, "0000"),
                         H("554433221100" "00" "04") + b"0000" + bytes(12))
        name = mgmt.set_local_name("Portals PC", "Portals")
        self.assertEqual(len(name), 260)
        self.assertEqual(name[:11], b"Portals PC\0")
        self.assertEqual(name[249:257], b"Portals\0")

    def test_load_keys(self):
        key = "000102030405060708090A0B0C0D0E0F"
        self.assertEqual(
            mgmt.load_link_keys([{"address": "00:11:22:33:44:55", "key": key, "type": 4,
                                  "pin_length": 0}]),
            H("00" "0100" "554433221100" "00" "04") + H(key) + H("00"))
        ltk = mgmt.load_ltks([{"address": MOUSE, "atype": 2, "type": 2, "central": False,
                               "enc_size": 16, "ediv": 0x1234, "rand": 0x0102030405060708,
                               "key": key}])
        self.assertEqual(ltk, H("0100" "5544332211c4" "02" "02" "00" "10" "3412"
                                "0807060504030201") + H(key))
        self.assertEqual(len(ltk), 2 + 36)
        irk = mgmt.load_irks([{"address": MOUSE, "atype": 2, "key": key}])
        self.assertEqual(irk, H("0100" "554433" "2211c4" "02") + H(key))

    def test_events(self):
        eir = H("020106" "03031218" "0319c203" "0609") + b"Mouse"
        ev = mgmt.frame(mgmt.EV_DEVICE_FOUND, 0, mgmt.addr_bytes(MOUSE) + H("02" "c4" "00000000")
                        + struct.pack("<H", len(eir)) + eir)
        code, index, p = mgmt.parse(ev)
        found = mgmt.parse_event(code, p)
        self.assertEqual((code, index), (mgmt.EV_DEVICE_FOUND, 0))
        self.assertEqual(found["address"], MOUSE)
        self.assertEqual((found["atype"], found["rssi"]), (2, -60))
        self.assertEqual(found["eir"], {"uuids": ["1812"], "appearance": 0x03C2, "name": "Mouse"})
        conf = mgmt.parse_event(mgmt.EV_USER_CONFIRM_REQUEST,
                                H("554433221100" "00" "00" "40e20100"))
        self.assertEqual(conf, {"address": "00:11:22:33:44:55", "atype": 0,
                                "confirm_hint": False, "passkey": 123456})
        done = mgmt.parse_event(mgmt.EV_CMD_COMPLETE, H("1900" "05" "554433221100" "01"))
        self.assertEqual((done["opcode"], done["status"]), (mgmt.PAIR_DEVICE, 5))
        ltk = mgmt.parse_event(mgmt.EV_NEW_LONG_TERM_KEY,
                               H("01" "554433" "2211c4" "02" "03" "00" "10" "0000"
                                 "0000000000000000") + bytes(range(16)))
        self.assertEqual(ltk["key"], {"type": 3, "central": False, "enc_size": 16, "ediv": 0,
                                      "rand": 0, "key": bytes(range(16)).hex().upper()})
        irk = mgmt.parse_event(mgmt.EV_NEW_IRK, H("01" "050403020101") +
                               mgmt.IRK.pack(mgmt.addr_bytes(PHONE_ID), 2, bytes(16)))
        self.assertEqual((irk["rpa"], irk["address"], irk["atype"]),
                         ("01:01:02:03:04:05", PHONE_ID, 2))
        self.assertEqual(mgmt.parse_index_list(H("0200" "0000" "0100")), [0, 1])
        self.assertEqual(mgmt.settings_names(0x281), ["powered", "br/edr", "le"])

    def test_eir(self):
        e = mgmt.parse_eir(H("0d09") + b"Keyboard K38" + H("040d400525") + H("030312ff") +
                           H("1107") + bytes(range(16)) + H("00"))
        self.assertEqual(e["name"], "Keyboard K38")
        self.assertEqual(e["class"], 0x250540)
        self.assertEqual(e["uuids"][0], "ff12")
        self.assertEqual(e["uuids"][1], "0f0e0d0c-0b0a-0908-0706-050403020100")
        self.assertEqual(mgmt.parse_eir(H("05ff")), {"uuids": []})      # truncated: ignored

    def test_replies_matched_in_order(self):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.addCleanup(a.close)
        self.addCleanup(b.close)
        a.setblocking(False)
        events, got = [], []
        m = mgmt.Mgmt(a, lambda *e: events.append(e))
        m.send(mgmt.SET_POWERED, 0, b"\x01", lambda s, d: got.append(("power", s, d)))
        m.send(mgmt.PAIR_DEVICE, 0, b"x" * 8, lambda s, d: got.append(("pair", s)))
        m.send(mgmt.SET_LE, 0, b"\x01", lambda s, d: got.append(("le", s)))
        self.assertEqual(b.recv(64), H("05000000010001"))
        b.send(mgmt.frame(mgmt.EV_CMD_COMPLETE, 0, H("0d00" "00" "00020000")))
        b.send(mgmt.frame(mgmt.EV_DISCOVERING, 0, H("0701")))
        b.send(mgmt.frame(mgmt.EV_CMD_COMPLETE, 0, H("0500" "00" "01020000")))
        b.send(mgmt.frame(mgmt.EV_CMD_COMPLETE, 0, H("1900" "04" "554433221100" "00")))
        b.send(b"\x01")                    # garbage is dropped
        m.read()
        self.assertEqual(got, [("le", 0), ("power", 0, H("01020000")), ("pair", 4)])
        self.assertEqual(events, [(mgmt.EV_DISCOVERING, 0, {"types": 7, "discovering": True})])
        self.assertEqual(m.pending, [])

    def test_addresses(self):
        self.assertTrue(mgmt.valid_addr("aa:bb:cc:dd:ee:ff"))
        for bad in ("aa:bb:cc:dd:ee", "aa:bb:cc:dd:ee:fg", "+a:bb:cc:dd:ee:ff", None, 5):
            self.assertFalse(mgmt.valid_addr(bad))
        self.assertEqual(mgmt.addr_str(mgmt.addr_bytes(MOUSE)), MOUSE)


# =================================================================== ATT ===

def gatt_pair(**kw):
    a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    srv = fakes.GattServer(b, **kw)
    srv.start()
    return a, srv


class AttTest(unittest.TestCase):
    def test_pdus(self):
        self.assertEqual(att.read_by_group_type(1, 0xFFFF), H("100100ffff0028"))
        self.assertEqual(att.read_by_type(0x10, 0x20), H("08100020000328"))
        self.assertEqual(att.find_info(5, 7), H("0405000700"))
        self.assertEqual(att.read_blob(0x0d, 22), H("0c0d001600"))
        self.assertEqual(att.write_req(0x10, b"\x01\x00"), H("1210000100"))
        self.assertEqual(att.write_cmd(0x17, b"\x02"), H("52170002"))
        self.assertEqual(att.mtu_req(517), H("020502"))
        self.assertEqual(att.parse_group_rsp(H("1106" "01000500" "0018" "06000900" "0a18")),
                         [(1, 5, "1800"), (6, 9, "180a")])
        self.assertEqual(att.parse_find_info_rsp(H("0501" "10000229" "11000829")),
                         [(0x10, "2902"), (0x11, "2908")])
        self.assertEqual(att.parse_char_decl(7, H("1a" "0800" "4d2a")),
                         {"decl": 7, "props": 0x1A, "handle": 8, "uuid": "2a4d"})
        u = bytes.fromhex("fb349b5f80000080001000004d2a0000")
        self.assertEqual(att.uuid_str(u), "2a4d")
        e = att.parse_error(H("01" "0a" "0d00" "05"))
        self.assertEqual((e.code, e.opcode, e.handle), (att.E_AUTHENTICATION, 0x0A, 0x0D))

    def test_client_discovery_and_long_read(self):
        sock, srv = gatt_pair()
        self.addCleanup(sock.close)
        self.addCleanup(srv.drop)
        c = att.Client(sock, timeout=5)
        self.assertEqual(c.exchange_mtu(), 23)          # the device asked for 64 meanwhile
        svcs = c.services()
        self.assertEqual([u for _, _, u in svcs], ["1800", "180a", "1812"])
        chars = c.characteristics(svcs[2][0], svcs[2][1])
        self.assertEqual([ch["uuid"] for ch in chars], ["2a4a", "2a4e", "2a4b"] + ["2a4d"] * 4)
        rmap = next(ch for ch in chars if ch["uuid"] == "2a4b")
        self.assertEqual(c.read_long(rmap["handle"]), fakes.REPORT_MAP)   # 140 bytes, MTU 23
        with self.assertRaises(att.AttError):
            c.request(att.read_by_type(0x200, 0x300))

    def test_client_answers_device_requests(self):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.addCleanup(a.close)
        self.addCleanup(b.close)
        c = att.Client(a, timeout=2)
        b.send(H("1001" "00ffff" "0028"))                  # device discovers our services
        b.send(H("1b" "1000" "0102"))                      # a notification
        b.send(H("0b" "41"))                               # then the read response
        self.assertEqual(c.request(att.read(0x20)), H("0b41"))
        self.assertEqual(b.recv(10), att.read(0x20))
        self.assertEqual(b.recv(10), att.error_rsp(0x10, 1, att.E_NOT_FOUND))
        self.assertEqual(c.queue, [(0x10, H("0102"))])


# ================================================================== uhid ===

class UhidTest(unittest.TestCase):
    def test_create2_and_input2(self):
        ev = uhid.create2(name="Mouse", phys="00:1a:7d:da:71:13", uniq="c4:11:22:33:44:55",
                          descriptor=b"\x05\x01", vendor=0x046D, product=0x4014, version=1,
                          country=0x21)
        self.assertEqual(len(ev), uhid.EVENT_SIZE)
        self.assertEqual(ev[:4], H("0b000000"))
        self.assertEqual(ev[4:10], b"Mouse\0")
        self.assertEqual(ev[132:150], b"00:1a:7d:da:71:13\0")
        self.assertEqual(ev[196:214], b"c4:11:22:33:44:55\0")
        self.assertEqual(ev[260:280], H("0200" "0500" "6d040000" "14400000" "01000000"
                                        "21000000"))
        self.assertEqual(ev[280:283], H("050100"))
        self.assertEqual(uhid.input2(b"\x01\x02"), H("0c000000" "0200" "0102"))
        self.assertEqual(uhid.get_report_reply(7, 0, b"\x03"), H("0a000000" "07000000" "0000"
                                                                  "0100" "03"))
        self.assertEqual(uhid.set_report_reply(9, 5), H("0e000000" "09000000" "0500"))

    def test_parse_events(self):
        out = uhid.parse(fakes.uhid_output(b"\x02\x01"))
        self.assertEqual(out, {"type": uhid.OUTPUT, "data": b"\x02\x01",
                               "rtype": uhid.OUTPUT_REPORT})
        self.assertEqual(uhid.parse(fakes.uhid_get_report(3, 4)),
                         {"type": uhid.GET_REPORT, "id": 3, "rnum": 4, "rtype": 0})
        sr = struct.pack("<IIBBH", uhid.SET_REPORT, 5, 3, 0, 2) + b"\x03\x09"
        self.assertEqual(uhid.parse(sr)["data"], b"\x03\x09")
        self.assertEqual(uhid.parse(H("02000000"))["type"], uhid.START)


# ================================================================== HOGP ===

class HogpTest(unittest.TestCase):
    def test_report_ids(self):
        self.assertTrue(hogp.uses_report_ids(fakes.REPORT_MAP))
        boot_mouse = H("05010902a1010901a100050919012903150025019503750181029501750581010501"
                       "093009311581257f750895028106c0c0")
        self.assertFalse(hogp.uses_report_ids(boot_mouse))
        self.assertFalse(hogp.uses_report_ids(H("fe0285aabb")))       # inside a long item

    def test_session_report_map_passthrough(self):
        sock, srv = gatt_pair()
        peers, events = [], []
        self.addCleanup(lambda: [p.close() for p in peers])

        def open_uhid():
            a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            peers.append(b)
            return uhid.Device(a.detach())
        s = hogp.Session(lambda: sock, open_uhid, "Portals Mouse", "00:1a:7d:da:71:13",
                         "c4:11:22:33:44:55", lambda k, d: events.append((k, d)))
        t = threading.Thread(target=s.run, daemon=True)
        t.start()
        self.assertTrue(wait_for(lambda: events))
        self.assertEqual(events[0], ("ready", {"services": 1, "vendor": 0x046D,
                                               "product": 0x4014}))
        peer = peers[0]
        create = fakes.read_uhid(peer)
        self.assertEqual(struct.unpack_from("<I", create)[0], uhid.CREATE2)
        rd_size, bus, vendor, product = struct.unpack_from("<HHII", create, 260)
        self.assertEqual((bus, vendor, product), (uhid.BUS_BLUETOOTH, 0x046D, 0x4014))
        self.assertEqual(create[280:280 + rd_size], fakes.REPORT_MAP)
        self.assertEqual(create[4:17], b"Portals Mouse")
        # notifications on (both input reports), report protocol mode
        cccds = [h for h, t, _ in srv.db if t == 0x2902]
        self.assertEqual(sorted((op, h, v) for op, h, v in srv.writes if h in cccds),
                         [(att.WRITE_REQ, h, b"\x01\x00") for h in cccds])
        mode = srv.handle_of(0x2A4E)
        self.assertIn((att.WRITE_CMD, mode, b"\x01"), srv.writes)
        # input: a mouse movement, a key press -> uhid with the report IDs
        mouse_h, kbd_h = [h for h, t, _ in srv.db if t == 0x2A4D][:2]
        srv.notify(mouse_h, H("01" "0500" "fbff" "0000"))
        srv.notify(kbd_h, H("0000040000000000"))
        self.assertEqual(fakes.read_uhid(peer), uhid.input2(H("01" "01" "0500fbff0000")))
        self.assertEqual(fakes.read_uhid(peer), uhid.input2(H("02" "0000040000000000")))
        # kernel -> device: Caps Lock LED (output report 2), feature report 3
        led_h = [h for h, t, _ in srv.db if t == 0x2A4D][2]
        peer.send(fakes.uhid_output(b"\x02\x02"))
        self.assertTrue(wait_for(lambda: (att.WRITE_CMD, led_h, b"\x02") in srv.writes))
        peer.send(fakes.uhid_get_report(11, 3))
        self.assertEqual(fakes.read_uhid(peer), uhid.get_report_reply(11, 0, b"\x03\x05"))
        peer.send(struct.pack("<IIBBH", uhid.SET_REPORT, 12, 3, uhid.FEATURE_REPORT, 2) +
                  b"\x03\x07")
        self.assertEqual(fakes.read_uhid(peer), uhid.set_report_reply(12, 0))
        feat_h = [h for h, t, _ in srv.db if t == 0x2A4D][3]
        self.assertEqual(srv.value(feat_h), b"\x07")
        # the device goes away -> uhid destroyed, "ended"
        srv.drop()
        t.join(5)
        self.assertFalse(t.is_alive())
        self.assertEqual(events[-1][0], "ended")
        self.assertEqual(fakes.read_uhid(peer)[:4], uhid.destroy())

    def test_not_hid(self):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        srv = fakes.GattServer(b, ask_mtu=False)
        srv.db = []
        srv.add_service(0x180F, [(0x2A19, att.PROP_READ, b"\x64")])     # battery only
        srv.start()
        events = []
        s = hogp.Session(lambda: a, None, "x", "p", "u", lambda k, d: events.append(k))
        s.run()
        srv.drop()
        self.assertEqual(events, ["not-hid", "ended"])


# =============================================================== classic ===

class ClassicTest(unittest.TestCase):
    def test_sdp_request_golden(self):
        self.assertEqual(classic.search_attr_request(1, classic.UUID_HID),
                         H("06" "0001" "000f" "350319" "1124" "ffff" "35050a" "0000ffff" "00"))
        self.assertEqual(classic.search_attr_request(2, 0x1200, H("0200 28".replace(" ", ""))),
                         H("06" "0002" "0012" "350319" "1200" "ffff" "35050a" "0000ffff"
                           "03" "020028"))

    def test_query_with_continuation(self):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.addCleanup(a.close)
        self.addCleanup(b.close)
        self.addCleanup(b.shutdown, socket.SHUT_RDWR)
        fakes.SdpServer(b, [(classic.UUID_HID, fakes.hid_record(fakes.REPORT_MAP)),
                            (classic.UUID_DEVICE_ID, fakes.did_record())], chunk=17).start()
        hid = classic.query(a, classic.UUID_HID)
        did = classic.query(a, classic.UUID_DEVICE_ID)
        self.assertEqual(len(hid), 1)
        self.assertEqual(hid[0][1], fakes.hid_record(fakes.REPORT_MAP))
        info = classic.hid_info([r for r, _ in hid], [r for r, _ in did])
        self.assertEqual(info, {"descriptor": fakes.REPORT_MAP.hex(), "parser": 0x0111,
                                "subclass": 0x40, "country": 0x21, "vendor": 0x05AC,
                                "product": 0x0255, "version": 0x0100, "vendor_source": 2})
        self.assertIsNone(classic.hid_info([r for r, _ in did]))

    def test_connadd_layout(self):
        info = {"descriptor": "0501", "parser": 0x0111, "subclass": 0x40, "country": 0,
                "vendor": 0x05AC, "product": 0x0255, "version": 0x0100}
        req, buf = classic.connadd_request(7, 8, info, "Keyboard")
        import ctypes
        self.assertEqual(len(req), ctypes.sizeof(classic.ConnAddReq))
        r = classic.ConnAddReq.from_buffer_copy(req)
        self.assertEqual((r.ctrl_sock, r.intr_sock, r.parser, r.rd_size), (7, 8, 0x0111, 2))
        self.assertEqual(ctypes.string_at(r.rd_data, 2), b"\x05\x01")
        self.assertEqual((r.vendor, r.product, r.flags, r.name), (0x05AC, 0x0255, 0, b"Keyboard"))
        if ctypes.sizeof(ctypes.c_void_p) == 8:
            self.assertEqual(len(req), 168)


# ============================================================ store/bluez ===

class StoreTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)

    def test_private_files(self):
        root = os.path.join(self.tmp, "bt")
        st = store.Store(root)
        st.save(ADAPTER, {"address": MOUSE, "ltks": [{"key": fakes.LTK_KEY}]})
        st.save_settings(ADAPTER, {"powered": False})
        for d in (root, os.path.join(root, ADAPTER), os.path.join(root, ADAPTER, MOUSE)):
            self.assertEqual(stat.S_IMODE(os.stat(d).st_mode), 0o700, d)
        for f in (os.path.join(root, ADAPTER, MOUSE, "info.json"),
                  os.path.join(root, ADAPTER, "settings.json")):
            self.assertEqual(stat.S_IMODE(os.stat(f).st_mode), 0o600, f)
        self.assertEqual(st.devices(ADAPTER)[MOUSE]["ltks"][0]["key"], fakes.LTK_KEY)
        self.assertEqual(st.settings(ADAPTER), {"powered": False})
        self.assertEqual(os.listdir(os.path.join(root, ADAPTER, MOUSE)), ["info.json"])
        st.remove(ADAPTER, MOUSE)
        self.assertEqual(st.devices(ADAPTER), {})
        self.assertTrue(st.stamp(ADAPTER, "x"))
        self.assertFalse(st.stamp(ADAPTER, "x"))
        with self.assertRaises(ValueError):
            st.save(ADAPTER, {"address": "../../etc"})

    def test_key_lists_filter_bad_keys(self):
        good = fakes.LTK_KEY
        bonds = {
            MOUSE: {"ltks": [{"atype": 2, "key": good, "type": 2, "central": False,
                              "enc_size": 16, "ediv": 0, "rand": 0}],
                    "irk": {"atype": 2, "key": good}},
            "4B:00:00:00:00:01": {"ltks": [{"atype": 2, "key": good, "type": 2,
                                            "central": False, "enc_size": 16, "ediv": 0,
                                            "rand": 0}]},           # not a static address
            KEYB: {"link_key": {"key": good, "type": 4, "pin_length": 0}},
            HEADSET: {"link_key": {"key": "zz", "type": 4}},
        }
        lks, ltks, irks = daemon.key_lists(bonds)
        self.assertEqual([k["address"] for k in lks], [KEYB])
        self.assertEqual([k["address"] for k in ltks], [MOUSE])
        self.assertEqual([k["address"] for k in irks], [MOUSE])


def write_bluez_tree(root):
    """A /var/lib/bluetooth with an LE mouse, a classic keyboard (with its SDP
    cache) and a device that was seen but never paired."""
    a = os.path.join(root, ADAPTER)
    os.makedirs(os.path.join(a, MOUSE))
    os.makedirs(os.path.join(a, KEYB))
    os.makedirs(os.path.join(a, HEADSET))
    os.makedirs(os.path.join(a, "cache"))
    with open(os.path.join(a, MOUSE, "info"), "w") as f:
        f.write(f"""[General]
Name=MX Anywhere 3
Appearance=0x03c2
AddressType=static
SupportedTechnologies=LE;
Trusted=true
Blocked=false
Services=00001800-0000-1000-8000-00805f9b34fb;00001812-0000-1000-8000-00805f9b34fb;

[IdentityResolvingKey]
Key=00112233445566778899AABBCCDDEEFF

[LongTermKey]
Key={fakes.LTK_KEY}
Authenticated=2
EncSize=16
EDiv=0
Rand=0

[PeripheralLongTermKey]
Key=FFEEDDCCBBAA99887766554433221100
Authenticated=0
EncSize=16
EDiv=4660
Rand=72623859790382856
""")
    with open(os.path.join(a, KEYB, "info"), "w") as f:
        f.write("""[General]
Name=Apple Wireless Keyboard
Class=0x002540
SupportedTechnologies=BR/EDR;
Trusted=true
Services=00001124-0000-1000-8000-00805f9b34fb;00001200-0000-1000-8000-00805f9b34fb;

[LinkKey]
Key=0102030405060708090A0B0C0D0E0F10
Type=4
PINLength=0
""")
    with open(os.path.join(a, "cache", KEYB), "w") as f:
        f.write("[General]\nName=Apple Wireless Keyboard\n\n[ServiceRecords]\n"
                f"0x00010000={fakes.hid_record(fakes.REPORT_MAP).hex().upper()}\n"
                f"0x00010001={fakes.did_record().hex().upper()}\n")
    with open(os.path.join(a, HEADSET, "info"), "w") as f:
        f.write("[General]\nName=Seen only\nClass=0x240404\n")


class BluezTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)
        self.bluez = os.path.join(self.tmp, "bluetooth")
        write_bluez_tree(self.bluez)
        self.st = store.Store(os.path.join(self.tmp, "bt"))

    def test_import(self):
        got = bluez.import_bonds(self.st, ADAPTER, self.bluez)
        self.assertEqual(sorted(got), sorted([MOUSE, KEYB]))
        devs = self.st.devices(ADAPTER)
        m, k = devs[MOUSE], devs[KEYB]
        self.assertEqual((m["atype"], m["hid"], m["name"], m["appearance"]),
                         (2, "le", "MX Anywhere 3", 0x03C2))
        self.assertEqual(m["irk"], {"atype": 2, "key": "00112233445566778899AABBCCDDEEFF"})
        self.assertEqual(sorted((x["central"], x["type"], x["ediv"], x["rand"]) for x in m["ltks"]),
                         [(False, 0, 4660, 72623859790382856), (True, 2, 0, 0)])
        self.assertEqual((k["atype"], k["hid"], k["class"]), (0, "classic", 0x002540))
        self.assertEqual(k["link_key"], {"key": "0102030405060708090A0B0C0D0E0F10", "type": 4,
                                         "pin_length": 0})
        self.assertEqual(k["hid_info"]["descriptor"], fakes.REPORT_MAP.hex())
        self.assertEqual(k["hid_info"]["vendor"], 0x05AC)
        self.assertEqual(sorted(k["sdp"]), ["0x00010000", "0x00010001"])
        # a second import changes nothing
        self.assertEqual(bluez.import_bonds(self.st, ADAPTER, self.bluez), [])

    def test_export_round_trip(self):
        bluez.import_bonds(self.st, ADAPTER, self.bluez)
        out = os.path.join(self.tmp, "bluez2")
        self.assertEqual(len(bluez.export_bonds(self.st, out)), 2)
        for addr in (MOUSE, KEYB):
            info = os.path.join(out, ADAPTER, addr, "info")
            self.assertEqual(stat.S_IMODE(os.stat(info).st_mode), 0o600)
            again = bluez.read_device(os.path.join(out, ADAPTER), addr)
            orig = self.st.get(ADAPTER, addr)
            for key in ("atype", "link_key", "irk", "hid", "hid_info", "class", "name"):
                self.assertEqual(again.get(key), orig.get(key), (addr, key))
            self.assertEqual(sorted(again["ltks"], key=lambda x: x["central"]),
                             sorted(orig["ltks"], key=lambda x: x["central"]))
        cp = configparser.ConfigParser()
        cp.read(os.path.join(out, ADAPTER, MOUSE, "info"))
        self.assertEqual(cp["General"]["AddressType"], "static")
        self.assertEqual(bluez.export_bonds(self.st, out), [])    # never overwrites


class DevclassTest(unittest.TestCase):
    def test_icons(self):
        self.assertEqual(devclass.icon(0x002540), "input-keyboard")
        self.assertEqual(devclass.icon(0x002580), "input-mouse")
        self.assertEqual(devclass.icon(0x240404), "audio-headset")
        self.assertEqual(devclass.icon(0x240418), "audio-headphones")
        self.assertEqual(devclass.icon(0x240414), "audio-card")
        self.assertEqual(devclass.icon(0x5a020c), "phone")
        self.assertEqual(devclass.icon(0x002508), "input-gaming")
        self.assertEqual(devclass.icon(0, 0x03C2), "input-mouse")
        self.assertEqual(devclass.icon(0, 0x03C1), "input-keyboard")
        self.assertEqual(devclass.icon(0, 0x0941), "audio-headphones")
        self.assertEqual(devclass.icon(), "")
        self.assertTrue(devclass.pin_0000(0x240404) and devclass.pin_0000(0x002580))
        self.assertFalse(devclass.pin_0000(0x002540))


# ==================================================================== api ===

class ApiTest(unittest.TestCase):
    def test_denied_without_session(self):
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp)
        from portals.net.loop import Loop
        loop = Loop()
        path = os.path.join(tmp, "bt.sock")
        seen = []
        srv = api.Server(loop, path, lambda c, req, reply: (seen.append(req["cmd"]),
                                                            reply({"ok": True})),
                         api.Policy(session_check=lambda uid: False),
                         cred=lambda s: (1234, 4321, 4321))
        self.addCleanup(srv.close)
        self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o666)
        t = threading.Thread(target=lambda: [loop.run_once(0.05) for _ in range(40)])
        t.start()
        r1 = api.call({"cmd": "status"}, path=path, timeout=5)
        r2 = api.call({"cmd": "pair", "address": MOUSE}, path=path, timeout=5)
        r3 = api.call({"cmd": "format-disk"}, path=path, timeout=5)
        t.join()
        self.assertTrue(r1["ok"])
        self.assertEqual(r2["code"], "denied")
        self.assertEqual(r3["code"], "unknown")
        self.assertEqual(seen, ["status"])

    def test_policy(self):
        p = api.Policy(session_check=lambda uid: uid == 1000)
        self.assertTrue(p.may_change(0))
        self.assertTrue(p.may_change(1000))
        self.assertFalse(p.may_change(1001))
        self.assertTrue(api.WRITE_COMMANDS.isdisjoint(api.READ_COMMANDS))
        self.assertIn("pair.reply", api.WRITE_COMMANDS)


# ================================================================= daemon ===

def remotes():
    return [FakeRemote(MOUSE, 2, "MX Anywhere 3", appearance=0x03C2, uuids=[0x1812]),
            FakeRemote(KEYB, 0, "Apple Keyboard", method="numeric", passkey=654321,
                       cls=0x002540),
            FakeRemote(HEADSET, 0, "Headphones", method="pin", passkey="0000", cls=0x240418),
            FakeRemote(PHONE_RPA, 2, "Pixel", method="passkey", passkey=111222,
                       identity=(PHONE_ID, 2)),
            FakeRemote("00:00:00:00:00:99", 0, "", cls=0x5a020c)]


class Running:
    """portals-bluetooth on the fake kernel, its loop in a thread."""

    def __init__(self, test, tmp=None, rems=None, extra=None):
        self.tmp = tmp or tempfile.mkdtemp()
        test.addCleanup(shutil.rmtree, self.tmp, True)
        os.makedirs(os.path.join(self.tmp, "rfkill", "rfkill0"), exist_ok=True)
        for k, v in (("type", "bluetooth"), ("soft", "0"), ("hard", "0"), ("name", "hci0")):
            with open(os.path.join(self.tmp, "rfkill", "rfkill0", k), "w") as f:
                f.write(v + "\n")
        self.path = os.path.join(self.tmp, "bt.sock")
        values = {"socket": self.path, "state_dir": os.path.join(self.tmp, "state"),
                  "bluez_dir": os.path.join(self.tmp, "bluetooth"),
                  "rfkill_dev": os.path.join(self.tmp, "no-rfkill"),
                  "rfkill_sys": os.path.join(self.tmp, "rfkill"),
                  "bluetoothd_check": "no", "name": "Portals Test", "confirm_timeout": "2"}
        values.update(extra or {})
        self.cfg = config.Config(values)
        self.kernel = FakeKernel(remotes() if rems is None else rems)
        self.d = daemon.Daemon(self.cfg, kernel=self.kernel)
        self.d.policy = api.Policy(session_check=lambda uid: True)
        self.d.start()
        self.thread = threading.Thread(target=self.d.loop.run, daemon=True)
        self.thread.start()
        os.environ["PORTALS_BT_SOCKET"] = self.path
        test.addCleanup(self.stop)
        assert wait_for(lambda: self.status()["powered"]), self.status()

    def call(self, req, timeout=10):
        return api.call(req, path=self.path, timeout=timeout)

    def status(self):
        return self.call({"cmd": "status"})

    def device(self, addr):
        return next((d for d in self.status()["devices"] if d["address"] == addr), None)

    def stop(self):
        if self.thread.is_alive():
            self.d.loop.stop()
            self.thread.join(5)
            self.d.stop()
            self.kernel.close()
        os.environ.pop("PORTALS_BT_SOCKET", None)


class DaemonTest(unittest.TestCase):
    def test_start_configures_adapter(self):
        r = Running(self)
        st = r.status()
        self.assertTrue(st["managing"])
        self.assertEqual(st["adapter"]["address"], ADAPTER)
        self.assertEqual(st["adapter"]["name"], "Portals Test")
        for s in ("powered", "connectable", "bondable", "ssp", "le", "secure-conn"):
            self.assertIn(s, st["adapter"]["settings"])
        ops = [op for op, _ in r.kernel.ctl.commands]
        self.assertLess(ops.index(mgmt.LOAD_LONG_TERM_KEYS), ops.index(mgmt.SET_POWERED))
        self.assertIn((mgmt.SET_IO_CAPABILITY, b"\x04"), r.kernel.ctl.commands)
        self.assertEqual(r.kernel.ctl.loaded[mgmt.LOAD_LINK_KEYS], H("000000"))

    def test_scan_pair_le_mouse_and_reconnect(self):
        r = Running(self)
        found = r.call({"cmd": "scan", "seconds": 1})
        names = {d["address"]: d for d in found["devices"]}
        self.assertEqual(names[MOUSE]["icon"], "input-mouse")
        self.assertEqual(names[KEYB]["kind"], "Keyboard")
        self.assertIn(KEYB, [mgmt.addr_str(p[:6]) for op, p in r.kernel.ctl.commands
                             if op == mgmt.CONFIRM_NAME])
        reply = api.pair(MOUSE, ask=lambda m: self.fail(f"asked {m}"), path=r.path, timeout=10)
        self.assertTrue(reply["ok"], reply)
        self.assertTrue(wait_for(lambda: r.device(MOUSE)["hid_state"] == "connected"))
        dev = r.device(MOUSE)
        self.assertEqual((dev["paired"], dev["connected"], dev["hid"]), (True, True, "le"))
        self.assertEqual(r.kernel.ctl.auto.get(MOUSE), mgmt.ACTION_AUTO_CONNECT)
        peer = r.kernel.uhid_peers[0]
        create = fakes.read_uhid(peer)
        self.assertEqual(create[280:280 + len(fakes.REPORT_MAP)], fakes.REPORT_MAP)
        srv = r.kernel.gatt[MOUSE]
        srv.notify(srv.handle_of(0x2A4D), H("01000100ff0000"))
        self.assertEqual(fakes.read_uhid(peer), uhid.input2(H("01" "01000100ff0000")))
        info = r.d.store.get(ADAPTER, MOUSE)
        self.assertEqual(info["ltks"][0]["key"], fakes.LTK_KEY)
        self.assertEqual(info["hid"], "le")
        # the mouse sleeps and comes back: the kernel connects it, we take over again
        srv.drop()
        self.assertTrue(wait_for(lambda: r.device(MOUSE)["hid_state"] == ""))
        self.assertEqual(fakes.read_uhid(peer)[:4], uhid.destroy())
        r.kernel.ctl.connected(MOUSE, 2)
        self.assertTrue(wait_for(lambda: r.device(MOUSE)["hid_state"] == "connected"))
        self.assertEqual(len(r.kernel.uhid_peers), 2)
        # disconnect: no auto-connect until asked again
        self.assertTrue(r.call({"cmd": "disconnect", "address": MOUSE})["ok"])
        self.assertNotIn(MOUSE, r.kernel.ctl.auto)
        self.assertFalse(r.device(MOUSE)["connected"])
        self.assertTrue(r.call({"cmd": "connect", "address": MOUSE})["ok"])
        self.assertEqual(r.kernel.ctl.auto.get(MOUSE), mgmt.ACTION_AUTO_CONNECT)
        # restart: the keys are given to the kernel again
        r.stop()
        r2 = Running(self, tmp=r.tmp)
        ltks = r2.kernel.ctl.loaded[mgmt.LOAD_LONG_TERM_KEYS]
        self.assertEqual(ltks[:2], H("0100"))
        self.assertEqual(mgmt.addr_str(ltks[2:8]), MOUSE)
        self.assertEqual(ltks[-16:], H(fakes.LTK_KEY))
        self.assertEqual(r2.kernel.ctl.auto.get(MOUSE), mgmt.ACTION_AUTO_CONNECT)
        # unpair: keys and files gone
        self.assertTrue(r2.call({"cmd": "unpair", "address": MOUSE})["ok"])
        self.assertIsNone(r2.d.store.get(ADAPTER, MOUSE))
        self.assertIn((mgmt.UNPAIR_DEVICE, mgmt.unpair_device(MOUSE, 2)), r2.kernel.ctl.commands)
        self.assertNotIn(MOUSE, r2.kernel.ctl.auto)

    def test_numeric_comparison_and_classic_hid(self):
        r = Running(self)
        r.call({"cmd": "scan", "seconds": 1})
        asked = []

        def ask(msg):
            asked.append(msg)
            return msg["passkey"] == 654321
        reply = api.pair(KEYB, ask=ask, path=r.path, timeout=10)
        self.assertTrue(reply["ok"], reply)
        self.assertEqual([(m["kind"], m["passkey"], m["name"]) for m in asked],
                         [("confirm", 654321, "Apple Keyboard")])
        self.assertTrue(wait_for(lambda: r.device(KEYB)["hid_state"] == "connected"))
        self.assertEqual(r.kernel.l2cap, [(KEYB, 1), (KEYB, 17), (KEYB, 19)])
        info, name, _c, _i = r.kernel.hidp[0]
        self.assertEqual((info["descriptor"], info["vendor"], name),
                         (fakes.REPORT_MAP.hex(), 0x05AC, "Apple Keyboard"))
        bond = r.d.store.get(ADAPTER, KEYB)
        self.assertEqual((bond["hid"], bond["link_key"]["type"]), ("classic", 4))
        self.assertEqual(r.kernel.ctl.auto.get(KEYB), mgmt.ACTION_ALLOW)
        # later the keyboard connects to us (control, then interrupt channel)
        r.kernel.incoming(17, KEYB)
        r.kernel.incoming(19, KEYB)
        self.assertTrue(wait_for(lambda: len(r.kernel.hidp) == 2))
        # an unknown device's connection is refused
        r.kernel.incoming(17, "00:00:00:00:00:99")
        r.kernel.incoming(19, "00:00:00:00:00:99")
        time.sleep(0.2)
        self.assertEqual(len(r.kernel.hidp), 2)
        # connect again by hand: SDP is not repeated
        self.assertTrue(r.call({"cmd": "connect", "address": KEYB})["ok"])
        self.assertEqual([p for _, p in r.kernel.l2cap].count(1), 1)

    def test_rejected_and_wrong_codes(self):
        r = Running(self)
        r.call({"cmd": "scan", "seconds": 1})
        reply = api.pair(KEYB, ask=lambda m: False, path=r.path, timeout=10)
        self.assertEqual(reply["code"], "pair_failed")
        self.assertIn("Check the code", reply["error"])
        self.assertFalse(r.device(KEYB)["paired"])
        # the phone shows a code; we type a wrong one, then the right one
        r.call({"cmd": "scan", "seconds": 1})
        bad = api.pair(PHONE_RPA, ask=lambda m: {"passkey": 1}, path=r.path, timeout=10)
        self.assertFalse(bad["ok"])
        good = api.pair(PHONE_RPA, ask=lambda m: {"passkey": 111222}, path=r.path, timeout=10)
        self.assertTrue(good["ok"], good)
        # paired under its identity address, with its IRK
        self.assertIsNone(r.device(PHONE_RPA))
        self.assertTrue(r.device(PHONE_ID)["paired"])
        self.assertEqual(r.d.store.get(ADAPTER, PHONE_ID)["irk"]["key"],
                         bytes(range(16)).hex().upper())

    def test_no_answer_times_out_and_pin_autopair(self):
        r = Running(self)
        r.call({"cmd": "scan", "seconds": 1})
        events = []
        c = api.Connection(r.path, timeout=10)
        self.addCleanup(c.close)
        reply = c.request({"cmd": "pair", "address": KEYB}, on_event=events.append)
        self.assertFalse(reply["ok"])
        self.assertEqual([e["event"] for e in events], ["pair.request", "pair.timeout"])
        # headphones: the old fixed PIN, no questions; paired, audio not yet
        reply = api.pair(HEADSET, ask=lambda m: self.fail("asked"), path=r.path, timeout=10)
        self.assertTrue(reply["ok"], reply)
        dev = r.device(HEADSET)
        self.assertEqual((dev["paired"], dev["icon"]), (True, "audio-headphones"))
        self.assertEqual(r.call({"cmd": "connect", "address": HEADSET})["code"], "not_supported")
        self.assertEqual(frontend.to_page_state(r.status())["devices"][0]["icon"],
                         "audio-headphones")

    def test_incoming_pairing_needs_an_agent(self):
        r = Running(self)
        ctl = r.kernel.ctl
        ctl.event(mgmt.EV_USER_CONFIRM_REQUEST, mgmt.address(KEYB, 0) + struct.pack("<BI", 0, 5))
        self.assertTrue(wait_for(lambda: any(op == mgmt.USER_CONFIRM_NEG_REPLY
                                             for op, _ in ctl.commands)))
        agent = api.Connection(r.path, timeout=10)
        self.addCleanup(agent.close)
        agent.request({"cmd": "agent"})
        ctl.event(mgmt.EV_USER_CONFIRM_REQUEST, mgmt.address(KEYB, 0) + struct.pack("<BI", 0, 7))
        msg = agent.read()
        while msg.get("event") != "pair.request":
            msg = agent.read()
        self.assertEqual((msg["kind"], msg["passkey"]), ("confirm", 7))
        agent.send({"cmd": "pair.reply", "address": KEYB, "accept": True})
        self.assertTrue(wait_for(lambda: any(op == mgmt.USER_CONFIRM_REPLY
                                             for op, _ in ctl.commands)))

    def test_power_and_rfkill(self):
        r = Running(self)
        blocks = []
        orig = rfkill.set_block
        rfkill.set_block = lambda dev, kind, block: blocks.append((kind, block))
        self.addCleanup(setattr, rfkill, "set_block", orig)
        self.assertTrue(r.call({"cmd": "power", "on": False})["ok"])
        self.assertFalse(r.status()["powered"])
        self.assertEqual(r.d.store.settings(ADAPTER), {"powered": False})
        self.assertEqual(r.call({"cmd": "scan", "seconds": 1})["code"], "off")
        with open(os.path.join(r.tmp, "rfkill", "rfkill0", "soft"), "w") as f:
            f.write("1\n")
        st = r.status()
        self.assertTrue(st["rfkill"]["soft"] and st["airplane"])
        self.assertTrue(r.call({"cmd": "power", "on": True})["ok"])
        self.assertEqual(blocks, [(rfkill.TYPE_BLUETOOTH, False)])
        self.assertTrue(r.status()["powered"])
        with open(os.path.join(r.tmp, "rfkill", "rfkill0", "hard"), "w") as f:
            f.write("1\n")
        self.assertEqual(r.call({"cmd": "power", "on": True})["code"], "rfkill")

    def test_bluez_import_at_start(self):
        tmp = tempfile.mkdtemp()
        write_bluez_tree(os.path.join(tmp, "bluetooth"))
        r = Running(self, tmp=tmp)
        st = r.status()
        paired = {d["address"]: d for d in st["devices"] if d["paired"]}
        self.assertEqual(sorted(paired), sorted([MOUSE, KEYB]))
        self.assertEqual(paired[KEYB]["icon"], "input-keyboard")
        lk = r.kernel.ctl.loaded[mgmt.LOAD_LINK_KEYS]
        self.assertEqual(lk[:3], H("000100"))
        self.assertEqual(mgmt.addr_str(lk[3:9]), KEYB)
        self.assertEqual(r.kernel.ctl.loaded[mgmt.LOAD_IRKS][:2], H("0100"))
        self.assertEqual(r.kernel.ctl.loaded[mgmt.LOAD_LONG_TERM_KEYS][:2], H("0200"))
        self.assertEqual(r.kernel.ctl.auto, {MOUSE: 2, KEYB: 1})

    def test_reconnect_gives_up_after_failures(self):
        tmp = tempfile.mkdtemp()
        write_bluez_tree(os.path.join(tmp, "bluetooth"))
        r = Running(self, tmp=tmp)
        r.kernel.fail_att = True               # e.g. the mouse was reset and forgot us
        for n in range(daemon.MAX_FAILURES):
            r.kernel.ctl.connected(MOUSE, 2)
            self.assertTrue(wait_for(lambda: r.d.devices[MOUSE].failures == n + 1))
        self.assertTrue(wait_for(lambda: MOUSE not in r.kernel.ctl.auto))
        r.kernel.fail_att = False
        self.assertTrue(r.call({"cmd": "connect", "address": MOUSE})["ok"])
        self.assertEqual(r.kernel.ctl.auto.get(MOUSE), mgmt.ACTION_AUTO_CONNECT)
        self.assertEqual(r.d.devices[MOUSE].failures, 0)

    def test_status_only_while_bluetoothd_runs(self):
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp)
        os.makedirs(os.path.join(tmp, "proc", "42"))
        with open(os.path.join(tmp, "proc", "42", "comm"), "w") as f:
            f.write("bluetoothd\n")
        self.assertTrue(daemon.process_running("bluetoothd", os.path.join(tmp, "proc")))
        self.assertFalse(daemon.process_running("NetworkManager", os.path.join(tmp, "proc")))
        orig = daemon.process_running
        daemon.process_running = lambda name, proc="/proc": True
        self.addCleanup(setattr, daemon, "process_running", orig)
        cfg = config.Config({"socket": os.path.join(tmp, "bt.sock"),
                             "state_dir": os.path.join(tmp, "state"),
                             "rfkill_dev": os.path.join(tmp, "x"),
                             "rfkill_sys": os.path.join(tmp, "rfkill")})
        k = FakeKernel([])
        self.addCleanup(k.close)
        d = daemon.Daemon(cfg, kernel=k)
        d.policy = api.Policy(session_check=lambda uid: True)
        d.start()
        self.addCleanup(d.stop)
        t = threading.Thread(target=lambda: [d.loop.run_once(0.05) for _ in range(20)])
        t.start()
        st = api.call({"cmd": "status"}, path=cfg.socket, timeout=5)
        off = api.call({"cmd": "power", "on": False}, path=cfg.socket, timeout=5)
        t.join()
        self.assertEqual((st["managing"], st["reason"]), (False, "BlueZ (bluetoothd) is running"))
        self.assertEqual(off["code"], "not_managing")
        self.assertEqual(k.ctl.commands, [])            # the kernel was not touched

    def test_bad_requests(self):
        r = Running(self)
        self.assertEqual(r.call({"cmd": "pair", "address": "nope"})["code"], "bad_request")
        self.assertEqual(r.call({"cmd": "connect", "address": MOUSE})["code"], "not_found")
        self.assertEqual(r.call({"cmd": "pair.reply", "address": MOUSE})["code"], "not_found")


# ============================================================ cli/frontend ===

class CliTest(unittest.TestCase):
    def run_cli(self, *argv, stdin=""):
        out = io.StringIO()
        rc = cli.main(list(argv), out=out, stdin=io.StringIO(stdin))
        return rc, out.getvalue()

    def test_commands(self):
        r = Running(self)
        rc, text = self.run_cli("status")
        self.assertEqual(rc, 0)
        self.assertIn("Bluetooth: on", text)
        self.assertIn(ADAPTER, text)
        rc, text = self.run_cli("scan", "1")
        self.assertIn("MX Anywhere 3", text)
        rc, text = self.run_cli("pair", MOUSE.lower())
        self.assertEqual(rc, 0, text)
        rc, text = self.run_cli("pair", KEYB, "--yes")
        self.assertEqual(rc, 0, text)
        self.assertIn("Does Apple Keyboard show 654321? yes", text)
        rc, text = self.run_cli("status", "--json")
        st = json.loads(text)
        self.assertTrue(st["running"])
        self.assertEqual(sorted(d["address"] for d in st["devices"] if d["paired"]),
                         sorted([MOUSE, KEYB]))
        self.assertEqual(self.run_cli("list")[0], 0)
        self.assertEqual(self.run_cli("unpair", MOUSE)[0], 0)
        self.assertEqual(self.run_cli("off")[0], 0)
        self.assertFalse(r.status()["powered"])
        self.assertEqual(self.run_cli("on")[0], 0)
        self.assertEqual(self.run_cli("connect")[0], 2)

    def test_not_running(self):
        os.environ["PORTALS_BT_SOCKET"] = "/nonexistent/bt.sock"
        self.addCleanup(os.environ.pop, "PORTALS_BT_SOCKET", None)
        self.assertEqual(self.run_cli("status")[0], cli.EXIT_NO_DAEMON)
        rc, text = self.run_cli("status", "--json")
        self.assertEqual(json.loads(text)["running"], False)
        self.assertEqual(self.run_cli("on")[0], cli.EXIT_NO_DAEMON)
        self.assertFalse(frontend.available())

    def test_use_plans(self):
        self.assertEqual(cli.switch_plan("portals", running=True), [
            ["systemctl", "disable", "bluetooth.service"],
            ["systemctl", "mask", "bluetooth.service"],
            ["systemctl", "unmask", "portals-bluetooth.service"],
            ["systemctl", "enable", "portals-bluetooth.service"],
            ["systemctl", "restart", "portals-bluetooth.service"]])
        self.assertEqual(cli.switch_plan("bluez", running=False), [
            ["systemctl", "disable", "portals-bluetooth.service"],
            ["systemctl", "unmask", "bluetooth.service"],
            ["systemctl", "enable", "bluetooth.service"]])
        with self.assertRaises(ValueError):
            cli.switch_plan("windows")
        rc, text = self.run_cli("use", "bluez", "--dry-run")
        self.assertEqual(rc, 0)
        self.assertIn("$ systemctl unmask bluetooth.service", text)

    def test_hand_over(self):
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp)
        cfg = config.Config({"state_dir": os.path.join(tmp, "bt"),
                             "bluez_dir": os.path.join(tmp, "bluetooth")})
        write_bluez_tree(cfg.bluez_dir)
        st = store.Store(cfg.state_dir)
        st.stamp(ADAPTER, "bluez-imported")
        cli.hand_over("portals", cfg, io.StringIO())     # import again next start
        self.assertTrue(st.stamp(ADAPTER, "bluez-imported"))
        st.save(ADAPTER, {"address": PHONE_ID, "atype": 2, "name": "Pixel", "ltks": [
            {"atype": 2, "key": fakes.LTK_KEY, "type": 2, "central": False, "enc_size": 16,
             "ediv": 0, "rand": 0}]})
        out = io.StringIO()
        cli.hand_over("bluez", cfg, out)
        self.assertIn("Kept 1 paired device", out.getvalue())
        self.assertTrue(os.path.exists(os.path.join(cfg.bluez_dir, ADAPTER, PHONE_ID, "info")))


class FrontendTest(unittest.TestCase):
    def test_settings_shape(self):
        Running(self)
        self.assertTrue(frontend.available())
        st = frontend.read_state()
        self.assertEqual(st["adapter"], {"mac": ADAPTER, "name": "Portals Test"})
        self.assertEqual((st["powered"], st["devices"]), (True, []))
        found = frontend.scan(1)
        self.assertIn({"mac": MOUSE, "name": "MX Anywhere 3"}, found)
        self.assertNotIn("00:00:00:00:00:99", [d["mac"] for d in found])   # no name
        frontend.pair(MOUSE)
        self.assertTrue(wait_for(lambda: frontend.read_state()["devices"][0]["connected"]))
        self.assertEqual(frontend.read_state()["devices"][0]["icon"], "input-mouse")
        with self.assertRaises(frontend.BtError):
            frontend.pair(KEYB)                       # a code to compare, nobody to ask
        frontend.disconnect(MOUSE)
        frontend.connect(MOUSE)
        frontend.remove(MOUSE)
        self.assertEqual(frontend.read_state()["devices"], [])
        frontend.set_power(False)
        self.assertFalse(frontend.read_state()["powered"])
        with self.assertRaises(frontend.BtError):
            frontend.scan(1)

    def test_quick_status(self):
        st = {"running": True, "managing": True, "adapter": {"address": ADAPTER},
              "powered": True, "devices": [
                  {"address": MOUSE, "name": "Mouse", "paired": True, "connected": True},
                  {"address": KEYB, "name": "", "paired": True, "connected": True},
                  {"address": HEADSET, "name": "Headset", "paired": True, "connected": False}]}
        self.assertEqual(frontend.quick_status(json.dumps(st)), (True, True, ["Mouse", KEYB]))
        self.assertIsNone(frontend.quick_status('{"running": false}'))
        self.assertIsNone(frontend.quick_status(""))


# ======================================================= system and kernel ===

class SystemTest(unittest.TestCase):
    def test_config_file_keys(self):
        cp = configparser.ConfigParser(interpolation=None)
        cp.read(os.path.join(TOP, "share", "bt", "bt.conf"))
        self.assertTrue(set(cp["bt"]) <= set(config.DEFAULTS))
        self.assertTrue(config.Config({"auto_enable": "no"}).flag("auto_enable") is False)

    def test_launcher_runs_from_source(self):
        r = subprocess.run([sys.executable, os.path.join(TOP, "share", "bt", "portals-bluetooth"),
                            "--bad"], capture_output=True, text=True, timeout=30,
                           env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
        self.assertEqual(r.returncode, 2)
        self.assertIn("usage: portals-bluetooth", r.stderr)

    @unittest.skipUnless(shutil.which("systemd-analyze"), "systemd-analyze not available")
    def test_systemd_analyze_verify(self):
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp)
        with open(os.path.join(TOP, "share", "bt", "portals-bluetooth.service")) as f:
            unit = f.read().replace("/usr/sbin/portals-bluetooth", "/bin/true")
        path = os.path.join(tmp, "portals-bluetooth.service")
        with open(path, "w") as f:
            f.write(unit)
        r = subprocess.run(["systemd-analyze", "verify", path], capture_output=True, text=True,
                           env=dict(os.environ, SYSTEMD_LOG_LEVEL="warning"))
        problems = [ln for ln in (r.stderr + r.stdout).splitlines()
                    if "portals-bluetooth" in ln and "Unit file is not in" not in ln]
        self.assertEqual(problems, [], r.stderr)


def kernel_has_bluetooth():
    try:
        socket.socket(mgmt.AF_BLUETOOTH, socket.SOCK_RAW, mgmt.BTPROTO_HCI).close()
        return True
    except OSError:
        return False


class KernelTest(unittest.TestCase):
    """The real kernel, where it has Bluetooth (CI containers usually don't)."""

    @unittest.skipUnless(kernel_has_bluetooth(), "no AF_BLUETOOTH in this kernel")
    def test_management_socket(self):
        try:
            s = mgmt.open_control()
        except PermissionError:
            self.skipTest("needs CAP_NET_ADMIN")
        self.addCleanup(s.close)
        s.setblocking(True)
        s.settimeout(5)
        s.send(mgmt.frame(mgmt.READ_VERSION, mgmt.INDEX_NONE))
        while True:
            code, _i, p = mgmt.parse(s.recv(4096))
            if code == mgmt.EV_CMD_COMPLETE:
                break
        ev = mgmt.parse_event(code, p)
        self.assertEqual((ev["opcode"], ev["status"]), (mgmt.READ_VERSION, 0))
        self.assertEqual(ev["data"][0], 1)          # mgmt version 1.x

    @unittest.skipUnless(os.path.exists("/dev/uhid"), "no /dev/uhid here")
    def test_uhid_device(self):
        try:
            dev = uhid.Device.open("/dev/uhid")
        except PermissionError:
            self.skipTest("needs root")
        self.addCleanup(dev.close)
        dev.create(name="portals-bt test", phys="test", uniq="", descriptor=fakes.REPORT_MAP)
        ev = dev.read()
        self.assertEqual(ev["type"], uhid.START)


if __name__ == "__main__":
    unittest.main(verbosity=2)
