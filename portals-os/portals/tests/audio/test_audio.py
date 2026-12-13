#!/usr/bin/python3
"""Unit tests for the Python side of Portals sound (no sound service needed).

    python3 portals/tests/audio/test_audio.py      (or: python3 -m pytest portals/tests/audio)
"""
import io
import os
import socket
import struct
import sys
import tempfile
import threading
import unittest

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(TOP, "lib"))

from portals.audio import cli, control, pulse  # noqa: E402

# The same golden bytes as audio/tests/test_units.c (checked there against
# libpulse's own encoder), minus the types this client never writes.
GOLDEN = (b"L\x12\x34\x56\x78" b"tab\x00" b"N" b"10" b"B\x07"
          b"v\x02\x00\x01\x00\x00\x00\x00\x80\x00" b"x\x00\x00\x00\x03xyz"
          b"Ptmedia.name\x00L\x00\x00\x00\x02x\x00\x00\x00\x02Q\x00N")


class TagstructTest(unittest.TestCase):
    def test_writer_golden(self):
        w = (pulse.Writer().u32(0x12345678).string("ab").string(None).boolean(True).boolean(False)
             .u8(7).cvolume([0x10000, 0x8000]).arbitrary(b"xyz").proplist({"media.name": "Q"}))
        self.assertEqual(w.bytes(), GOLDEN)

    def test_reader(self):
        data = (GOLDEN + b"R\x01\x02\x03\x04\x05\x06\x07\x08" + b"r" + b"\xff" * 7 + b"\xfe"
                + b"U\x00\x00\x00\x00\x00\x0f\x42\x40" + b"a\x03\x02\x00\x00\xac\x44" + b"m\x02\x01\x02"
                + b"T\x00\x00\x00\x05\x00\x00\x00\x07" + b"V\x00\x01\x00\x00" + b"fB\x01PN")
        r = pulse.Reader(data)
        self.assertEqual(r.u32(), 0x12345678)
        self.assertEqual(r.string(), "ab")
        self.assertIsNone(r.string())
        self.assertEqual((r.boolean(), r.boolean()), (True, False))
        self.assertEqual(r.u8(), 7)
        self.assertEqual(r.cvolume(), [0x10000, 0x8000])
        self.assertEqual(r.arbitrary(), b"xyz")
        self.assertEqual(r.proplist(), {"media.name": "Q"})
        self.assertEqual(r.u64(), 0x0102030405060708)
        self.assertEqual(r.s64(), -2)
        self.assertEqual(r.usec(), 1000000)
        self.assertEqual(r.sample_spec(), {"format": 3, "channels": 2, "rate": 44100})
        self.assertEqual(r.channel_map(), [1, 2])
        self.assertAlmostEqual(r.timeval(), 5.000007)
        self.assertEqual(r.volume(), 0x10000)
        self.assertEqual(r.format_info(), {"encoding": 1, "props": {}})
        self.assertTrue(r.eof())

    def test_reader_errors(self):
        with self.assertRaises(pulse.PulseError):
            pulse.Reader(b"t").u32()
        with self.assertRaises(pulse.PulseError):
            pulse.Reader(b"L\x00").u32()

    def test_packet(self):
        self.assertEqual(pulse.packet(b"abc"),
                         b"\x00\x00\x00\x03\xff\xff\xff\xff\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00abc")

    def test_socket_path(self):
        old = dict(os.environ)
        try:
            os.environ["PULSE_SERVER"] = "unix:/x/y"
            self.assertEqual(pulse.socket_path(), "/x/y")
            os.environ.pop("PULSE_SERVER")
            os.environ["XDG_RUNTIME_DIR"] = "/run/user/5"
            self.assertEqual(pulse.socket_path(), "/run/user/5/pulse/native")
        finally:
            os.environ.clear()
            os.environ.update(old)


def sink_reply(tag, sinks, version=35):
    """A GET_SINK_INFO_LIST reply as a server sends it."""
    w = pulse.Writer().u32(pulse.CMD_REPLY).u32(tag)
    for i, (name, desc, vol, mute) in enumerate(sinks):
        w.u32(i).string(name).string(desc)
        w.b += b"a\x05\x02\x00\x00\xbb\x80" + b"m\x02\x01\x02"
        w.u32(pulse.INVALID).cvolume([vol, vol]).boolean(mute).u32(i).string(name + ".monitor")
        w.b += b"U" + struct.pack(">Q", 0)
        w.string("drv").u32(0x22).proplist({"device.description": desc})
        w.b += b"U" + struct.pack(">Q", 30000) + b"V" + struct.pack(">I", 0x10000)
        w.u32(2).u32(65537).u32(pulse.INVALID)
        w.u32(1).string("analog-output-headphones").string("Headphones").u32(9900).u32(2).string(None).u32(0)
        w.string("analog-output-headphones")
        w.u8(1)
        w.b += b"f" + b"B\x01" + b"PN"
    return w.bytes()


class FakeServer:
    """Answers AUTH, SET_CLIENT_NAME, server info and sink lists; records
    everything else (as (command, payload))."""

    def __init__(self, path, sinks):
        self.sinks = sinks
        self.seen = []
        self.srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv.bind(path)
        self.srv.listen(4)
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def serve(self):
        while True:
            try:
                conn, _ = self.srv.accept()
            except OSError:
                return
            threading.Thread(target=self.client, args=(conn,), daemon=True).start()

    def client(self, conn):
        buf = b""
        while True:
            chunk = conn.recv(65536)
            if not chunk:
                return
            buf += chunk
            while len(buf) >= 20 and len(buf) >= 20 + struct.unpack(">I", buf[:4])[0]:
                n = struct.unpack(">I", buf[:4])[0]
                body, buf = buf[20:20 + n], buf[20 + n:]
                r = pulse.Reader(body)
                cmd, tag = r.u32(), r.u32()
                self.seen.append((cmd, body[10:]))
                w = pulse.Writer().u32(pulse.CMD_REPLY).u32(tag)
                if cmd == pulse.CMD_AUTH:
                    w.u32(35)
                elif cmd == pulse.CMD_SET_CLIENT_NAME:
                    w.u32(7)
                elif cmd == pulse.CMD_GET_SERVER_INFO:
                    w.string("PulseAudio (on PipeWire 1.4.2)").string("15.0.0").string("u").string("h")
                    w.b += b"a\x05\x02\x00\x00\xbb\x80"
                    w.string(self.sinks[0][0]).string("mic").u32(1)
                    w.b += b"m\x02\x01\x02"
                elif cmd == pulse.CMD_GET_SINK_INFO_LIST:
                    conn.sendall(pulse.packet(sink_reply(tag, self.sinks)))
                    continue
                elif cmd == pulse.CMD_GET_SINK_INFO:
                    conn.sendall(pulse.packet(sink_reply(tag, self.sinks[:1])))
                    continue
                elif cmd == pulse.CMD_GET_SOURCE_INFO_LIST:
                    pass   # no inputs
                elif cmd == 999:
                    w = pulse.Writer().u32(pulse.CMD_ERROR).u32(tag).u32(5)
                conn.sendall(pulse.packet(w.bytes()))

    def close(self):
        self.srv.close()


class ClientTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.path = os.path.join(self.tmp, "native")
        self.server = FakeServer(self.path, [("alsa_output.pci-x.analog-stereo", "Speakers", 0x9999, False),
                                             ("alsa_output.usb-y.analog-stereo", "USB Headset", 0x10000, True)])
        self.old = os.environ.get("PULSE_SERVER")
        os.environ["PULSE_SERVER"] = "unix:" + self.path

    def tearDown(self):
        self.server.close()
        if self.old is None:
            os.environ.pop("PULSE_SERVER", None)
        else:
            os.environ["PULSE_SERVER"] = self.old

    def test_connect_and_list(self):
        with pulse.Connection() as c:
            info = c.server_info()
            self.assertEqual(info["default_sink_name"], "alsa_output.pci-x.analog-stereo")
            sinks = c.sinks()
        self.assertEqual([s["description"] for s in sinks], ["Speakers", "USB Headset"])
        self.assertEqual(sinks[0]["active_port"], "analog-output-headphones")
        self.assertEqual(sinks[0]["ports"][0]["available"], "yes")
        self.assertEqual(sinks[1]["mute"], True)
        self.assertAlmostEqual(sinks[0]["percent"], 0x9999 / 0x10000)
        cmds = [c for c, _ in self.server.seen]
        self.assertEqual(cmds[:2], [pulse.CMD_AUTH, pulse.CMD_SET_CLIENT_NAME])
        # AUTH: version 35 and a 256-byte cookie
        auth = self.server.seen[0][1]
        self.assertEqual(auth[:5], b"L\x00\x00\x00\x23")
        self.assertEqual(auth[5:10], b"x\x00\x00\x01\x00")

    def test_set_volume_bytes(self):
        with pulse.Connection() as c:
            c.set_sink_volume("@DEFAULT_SINK@", 0.6, channels=2)
            c.set_sink_mute("@DEFAULT_SINK@", True)
            c.set_default_sink("alsa_output.usb-y.analog-stereo")
        seen = dict(self.server.seen)
        self.assertEqual(seen[pulse.CMD_SET_SINK_VOLUME],
                         b"L\xff\xff\xff\xfft@DEFAULT_SINK@\x00v\x02\x00\x00\x99\x9a\x00\x00\x99\x9a")
        self.assertEqual(seen[pulse.CMD_SET_SINK_MUTE], b"L\xff\xff\xff\xfft@DEFAULT_SINK@\x001")
        self.assertEqual(seen[pulse.CMD_SET_DEFAULT_SINK], b"talsa_output.usb-y.analog-stereo\x00")

    def test_error(self):
        with pulse.Connection() as c:
            with self.assertRaises(pulse.PulseError) as e:
                c.call(999)
            self.assertEqual(e.exception.code, 5)

    def test_cli_status_with_pipewire(self):
        out = io.StringIO()
        self.assertEqual(cli.main(["status"], out), 0)
        self.assertIn("(pipewire)", out.getvalue())
        self.assertIn("Output: Speakers, Headphones - 60%, suspended", out.getvalue())
        self.assertIn("Input: none", out.getvalue())

    def test_settings_state(self):
        st = control.read_state()
        self.assertEqual(st["sinks"][0], {"id": "alsa_output.pci-x.analog-stereo", "name": "Speakers",
                                          "default": True, "volume": 0.6, "muted": False})
        self.assertEqual(st["out"], (0.6, False))
        self.assertEqual(st["in"], (None, False))
        self.assertEqual(st["sources"], [])

    def test_no_server(self):
        os.environ["PULSE_SERVER"] = "unix:" + os.path.join(self.tmp, "nothing")
        self.assertIn("error", control.read_state())
        out = io.StringIO()
        self.assertEqual(cli.main(["status", "--json"], out), cli.EXIT_NO_SERVICE)
        self.assertIn('"running": false', out.getvalue())


class CliTest(unittest.TestCase):
    def test_volume_arg(self):
        self.assertEqual(cli._volume_arg("40", 60), 40)
        self.assertEqual(cli._volume_arg("+5", 60), 65)
        self.assertEqual(cli._volume_arg("-70%", 60), 0)
        self.assertEqual(cli._volume_arg("400", 60), 150)
        with self.assertRaises(ValueError):
            cli._volume_arg("loud", 60)

    def test_find_device(self):
        devs = [{"index": 0, "name": "a.analog", "description": "Speakers (HDA Intel)"},
                {"index": 4, "name": "b.hdmi", "description": "HDMI 0 (HDA Intel)"}]
        self.assertEqual(cli.find_device(devs, "b.hdmi")["index"], 4)
        self.assertEqual(cli.find_device(devs, "4")["index"], 4)
        self.assertEqual(cli.find_device(devs, "speakers")["index"], 0)
        self.assertIsNone(cli.find_device(devs, "HDA"))      # ambiguous
        self.assertIsNone(cli.find_device(devs, "usb"))

    def test_switch_plan(self):
        plan = [" ".join(a) for a, _ in cli.switch_plan("portals", "alice")]
        self.assertIn("systemctl --global disable pipewire.socket pipewire.service pipewire-pulse.socket "
                      "pipewire-pulse.service wireplumber.service", plan)
        self.assertIn("systemctl --global mask pipewire-pulse.socket pipewire-pulse.service "
                      "wireplumber.service", plan)
        self.assertIn("systemctl --global enable portals-audio.socket", plan)
        self.assertIn("ln -sf /usr/share/portals/audio/99-portals-audio.conf "
                      "/etc/alsa/conf.d/99-portals-audio.conf", plan)
        self.assertIn("systemctl --user -M alice@ start portals-audio.socket", plan)
        back = [" ".join(a) for a, _ in cli.switch_plan("pipewire")]
        self.assertIn("systemctl --global disable portals-audio.socket portals-audio.service", back)
        self.assertIn("systemctl --global unmask pipewire-pulse.socket pipewire-pulse.service "
                      "wireplumber.service", back)
        self.assertIn("systemctl --global enable pipewire.socket pipewire-pulse.socket wireplumber.service",
                      back)
        self.assertIn("rm -f /etc/alsa/conf.d/99-portals-audio.conf", back)
        self.assertFalse(any("--user" in s for s in back))
        with self.assertRaises(ValueError):
            cli.switch_plan("jack")

    def test_use_dry_run(self):
        out = io.StringIO()
        self.assertEqual(cli.main(["use", "portals", "--dry-run"], out), 0)
        self.assertIn("$ systemctl --global enable portals-audio.socket", out.getvalue())
        self.assertEqual(cli.main(["use", "nothing"], io.StringIO()), 2)

    def test_help(self):
        out = io.StringIO()
        self.assertEqual(cli.main(["--help"], out), 0)
        self.assertIn("portals audio use portals|pipewire", out.getvalue())

    def test_units_and_conf(self):
        """The unit files and ALSA config the package ships."""
        repo = os.path.dirname(TOP)

        def read(*parts):
            with open(os.path.join(repo, "audio", *parts)) as f:
                return f.read()
        sock = read("systemd", "portals-audio.socket")
        self.assertIn("ListenStream=%t/pulse/native", sock)
        self.assertIn("Conflicts=pipewire-pulse.socket", sock)
        svc = read("systemd", "portals-audio.service")
        self.assertIn("ExecStart=/usr/bin/portals-audiod", svc)
        self.assertIn("Conflicts=pipewire-pulse.service", svc)
        conf = read("alsa", "99-portals-audio.conf")
        self.assertIn("pcm.!default", conf)
        self.assertIn("type pulse", conf)


if __name__ == "__main__":
    unittest.main(verbosity=2)
