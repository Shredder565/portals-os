#!/usr/bin/python3
"""Integration tests for the Portals sound service (portals-audiod) with
real PulseAudio clients: pactl, paplay, parecord, pacat, aplay through the
ALSA pulse plugin, mpv and libpulse-simple (by ctypes). No sound card is
needed: the daemon writes its output to a WAV file and its test input is a
1 kHz sine.

    PORTALS_AUDIOD=audio/build/portals-audiod python3 portals/tests/audio/test_integration.py

Needs pulseaudio-utils; aplay (alsa-utils + libasound2-plugins), mpv and
sox are used when installed. Prints the measured latency, CPU and memory.
"""
import ctypes
import io
import math
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import wave

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
REPO = os.path.dirname(TOP)
sys.path.insert(0, os.path.join(TOP, "lib"))

from portals.audio import cli, control, pulse  # noqa: E402


def daemon_path():
    for p in (os.environ.get("PORTALS_AUDIOD"), os.path.join(REPO, "audio", "build", "portals-audiod"),
              shutil.which("portals-audiod")):
        if p and os.access(p, os.X_OK):
            return p
    return None


DAEMON = daemon_path()
HAVE_PACTL = bool(shutil.which("pactl") and shutil.which("paplay"))


# ---------------------------------------------------------------- signals ---

def write_wav(path, rate, channels, tones, seconds, amp):
    """16-bit WAV; tones: frequencies, one per channel (or one for all)."""
    n = int(rate * seconds)
    frames = bytearray()
    for i in range(n):
        for c in range(channels):
            hz = tones[c] if len(tones) > 1 else tones[0]
            v = int(round(amp * 32767 * math.sin(2 * math.pi * hz * i / rate)))
            frames += struct.pack("<h", v)
    with wave.open(path, "wb") as w:
        w.setnchannels(channels)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(bytes(frames))


def read_wav(path):
    """-> (rate, [channel samples as floats])"""
    with wave.open(path, "rb") as w:
        rate, ch, width, n = w.getframerate(), w.getnchannels(), w.getsampwidth(), w.getnframes()
        data = w.readframes(n)
    assert width == 2, width
    vals = struct.unpack(f"<{len(data) // 2}h", data)
    return rate, [[v / 32768.0 for v in vals[c::ch]] for c in range(ch)]


def active(x, threshold=0.01):
    """The part of x that isn't silence."""
    idx = [i for i, v in enumerate(x) if abs(v) > threshold]
    return x[idx[0]:idx[-1] + 1] if idx else []


def tone_level(x, hz, rate):
    """Amplitude of a sine at hz (least squares on cos/sin)."""
    n = len(x)
    if n < 10:
        return 0.0
    c = s = cc = ss = cs = 0.0
    for i, v in enumerate(x):
        w = 2 * math.pi * hz * i / rate
        a, b = math.cos(w), math.sin(w)
        c += v * a
        s += v * b
        cc += a * a
        ss += b * b
        cs += a * b
    det = cc * ss - cs * cs
    if abs(det) < 1e-9:
        return 0.0
    ka = (c * ss - s * cs) / det
    kb = (s * cc - c * cs) / det
    return math.hypot(ka, kb)


def zero_cross_hz(x, rate):
    z = sum(1 for a, b in zip(x, x[1:]) if a < 0 <= b)
    return z * rate / max(len(x), 1)


def middle(x, seconds, rate):
    """A window of `seconds` from the middle of x."""
    n = int(seconds * rate)
    start = max(0, (len(x) - n) // 2)
    return x[start:start + n]


# ----------------------------------------------------------------- daemon ---

class Daemon:
    def __init__(self, tmp, *args):
        self.tmp = tmp
        self.rt = os.path.join(tmp, "rt")
        os.makedirs(self.rt, mode=0o700, exist_ok=True)
        self.out = os.path.join(tmp, "out.wav")
        self.log = open(os.path.join(tmp, "daemon.log"), "wb")
        self.env = dict(os.environ, XDG_RUNTIME_DIR=self.rt, HOME=tmp,
                        XDG_STATE_HOME=os.path.join(tmp, "state"), XDG_CONFIG_HOME=os.path.join(tmp, "cfg"))
        self.env.pop("PULSE_SERVER", None)
        argv = [DAEMON, "--backend", "file", "--sink-file", self.out, "--source", "sine:1000",
                "--idle-suspend-ms", "300", *args]
        self.proc = subprocess.Popen(argv, env=self.env, stdout=self.log, stderr=subprocess.STDOUT)
        sock = os.path.join(self.rt, "pulse", "native")
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.02)
        self.sock = sock

    def run(self, *argv, timeout=20, check=True, **kw):
        r = subprocess.run(argv, env=self.env, capture_output=True, text=True, timeout=timeout, **kw)
        if check and r.returncode:
            raise AssertionError(f"{argv} failed: {r.returncode} {r.stderr}")
        return r

    def popen(self, *argv, capture=False):
        out = subprocess.PIPE if capture else subprocess.DEVNULL
        return subprocess.Popen(argv, env=self.env, stdout=out, stderr=out, text=True)

    def wait_suspended(self, timeout=5):
        """Until the output has been closed (and out.wav finished)."""
        end = time.time() + timeout
        while time.time() < end:
            r = self.run("pactl", "list", "sinks", "short", check=False)
            if "SUSPENDED" in r.stdout:
                return True
            time.sleep(0.1)
        return False

    def output(self):
        self.assertSuspended = self.wait_suspended()
        return read_wav(self.out)

    def stop(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.log.close()

    def stats(self):
        with open(f"/proc/{self.proc.pid}/stat") as f:
            fields = f.read().rsplit(")", 1)[1].split()
        ticks = int(fields[11]) + int(fields[12])
        rss = 0
        with open(f"/proc/{self.proc.pid}/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    rss = int(line.split()[1])
        return ticks / os.sysconf("SC_CLK_TCK"), rss


@unittest.skipUnless(DAEMON and HAVE_PACTL, "needs portals-audiod and pulseaudio-utils")
class Integration(unittest.TestCase):
    report = []

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="portals-audio-")
        cls.d = Daemon(cls.tmp)
        cls.wav440 = os.path.join(cls.tmp, "a440.wav")
        write_wav(cls.wav440, 44100, 2, [440], 1.0, 0.5)
        cls.wav1k = os.path.join(cls.tmp, "b1000.wav")
        write_wav(cls.wav1k, 48000, 1, [1000], 1.0, 0.3)
        cls.wav660 = os.path.join(cls.tmp, "c660.wav")
        write_wav(cls.wav660, 22050, 1, [660], 1.0, 0.3)

    @classmethod
    def tearDownClass(cls):
        cls.d.stop()
        if os.environ.get("KEEP"):
            print("kept", cls.tmp)
        else:
            shutil.rmtree(cls.tmp, ignore_errors=True)
        if cls.report:
            print("\n" + "\n".join(cls.report))

    def setUp(self):
        self.assertIsNone(self.d.proc.poll(), "the daemon died")
        self.d.wait_suspended()

    def tearDown(self):
        self.assertIsNone(self.d.proc.poll(), "the daemon died")

    def play(self, path, *extra):
        self.d.run("paplay", *extra, path)
        return self.d.output()

    # -- the server --
    def test_info(self):
        r = self.d.run("pactl", "info")
        self.assertIn("Server Name: PulseAudio (on Portals audio", r.stdout)
        self.assertIn("Default Sink: file_output", r.stdout)
        self.assertIn("Default Source: test_input", r.stdout)
        r = self.d.run("pactl", "list", "sinks")
        self.assertIn("Name: file_output", r.stdout)
        self.assertIn("Monitor Source: file_output.monitor", r.stdout)
        r = self.d.run("pactl", "list")   # everything, incl. modules, cards, samples
        self.assertIn("Sink #0", r.stdout)
        r = self.d.run("pactl", "-f", "json", "list", "sinks")
        self.assertIn('"name":"file_output"', r.stdout.replace(" ", ""))

    # -- playback --
    def test_paplay_sine(self):
        rate, ch = self.play(self.wav440)
        self.assertEqual(rate, 48000)
        x = active(ch[0])
        self.assertAlmostEqual(len(x) / rate, 1.0, delta=0.05)
        mid = middle(x, 0.5, rate)
        self.assertAlmostEqual(zero_cross_hz(mid, rate), 440, delta=3)
        self.assertAlmostEqual(tone_level(mid, 440, rate), 0.5, delta=0.01)
        self.assertAlmostEqual(tone_level(middle(active(ch[1]), 0.5, rate), 440, rate), 0.5, delta=0.01)

    def test_two_streams_mix(self):
        p1 = self.d.popen("paplay", self.wav1k)
        p2 = self.d.popen("paplay", self.wav660)
        self.assertEqual(p1.wait(10), 0)
        self.assertEqual(p2.wait(10), 0)
        rate, ch = self.d.output()
        mid = middle(active(ch[0]), 0.4, rate)
        a, b = tone_level(mid, 1000, rate), tone_level(mid, 660, rate)
        self.report.append(f"mix: 1000 Hz at {a:.3f}, 660 Hz at {b:.3f} (both sent at 0.300)")
        self.assertAlmostEqual(a, 0.3, delta=0.01)
        self.assertAlmostEqual(b, 0.3, delta=0.01)

    def test_volume_and_mute(self):
        self.d.run("pactl", "set-sink-volume", "@DEFAULT_SINK@", "50%")
        try:
            r = self.d.run("pactl", "get-sink-volume", "@DEFAULT_SINK@")
            self.assertIn("50%", r.stdout)
            rate, ch = self.play(self.wav440)
            level = tone_level(middle(active(ch[0], 0.002), 0.5, rate), 440, rate)
            self.assertAlmostEqual(level, 0.5 * 0.125, delta=0.003)   # cubic: 50% = -18 dB
            self.d.run("pactl", "set-sink-mute", "@DEFAULT_SINK@", "1")
            self.assertIn("yes", self.d.run("pactl", "get-sink-mute", "@DEFAULT_SINK@").stdout)
            rate, ch = self.play(self.wav440)
            self.assertLess(max(abs(v) for v in ch[0]), 0.001)
        finally:
            self.d.run("pactl", "set-sink-mute", "@DEFAULT_SINK@", "0")
            self.d.run("pactl", "set-sink-volume", "@DEFAULT_SINK@", "100%")

    def test_formats(self):
        """pacat with other formats and rates (raw data on stdin)."""
        rate = 22050
        n = rate // 2
        data = b"".join(struct.pack("<f", 0.4 * math.sin(2 * math.pi * 500 * i / rate)) for i in range(n))
        with open(self._raw(data), "rb") as f:
            self.d.run("pacat", "--format=float32le", f"--rate={rate}", "--channels=1", stdin=f)
        out_rate, ch = self.d.output()
        mid = middle(active(ch[0]), 0.3, out_rate)
        self.assertAlmostEqual(tone_level(mid, 500, out_rate), 0.4, delta=0.01)
        data = bytes(128 + int(100 * math.sin(2 * math.pi * 300 * i / 8000)) for i in range(4000))
        with open(self._raw(data), "rb") as f:
            self.d.run("pacat", "--format=u8", "--rate=8000", "--channels=1", stdin=f)
        out_rate, ch = self.d.output()
        mid = middle(active(ch[0]), 0.3, out_rate)
        self.assertAlmostEqual(tone_level(mid, 300, out_rate), 100 / 128, delta=0.02)

    def _raw(self, data):
        p = os.path.join(self.tmp, "raw.bin")
        with open(p, "wb") as f:
            f.write(data)
        return p

    def test_killed_client(self):
        """A player killed mid-song doesn't hurt the server."""
        long_wav = os.path.join(self.tmp, "long.wav")
        write_wav(long_wav, 48000, 1, [200], 3.0, 0.2)
        p = self.d.popen("paplay", long_wav)
        time.sleep(0.5)
        p.kill()
        p.wait()
        self.assertIn("file_output", self.d.run("pactl", "list", "sinks", "short").stdout)
        self.assertEqual(self.d.run("pactl", "list", "sink-inputs", "short").stdout.strip(), "")

    def test_pactl_more(self):
        """Per-stream volume, moving, killing, and the parts we don't have."""
        long_wav = os.path.join(self.tmp, "more.wav")
        write_wav(long_wav, 48000, 1, [300], 2.0, 0.2)
        p = self.d.popen("paplay", long_wav)
        try:
            idx = None
            for _ in range(50):
                out = self.d.run("pactl", "list", "sink-inputs", "short").stdout.split()
                if out:
                    idx = out[0]
                    break
                time.sleep(0.05)
            self.assertIsNotNone(idx)
            self.d.run("pactl", "set-sink-input-volume", idx, "30%")
            self.d.run("pactl", "set-sink-input-mute", idx, "1")
            r = self.d.run("pactl", "list", "sink-inputs")
            self.assertIn("30%", r.stdout)
            self.assertIn("Mute: yes", r.stdout)
            self.assertIn('application.name = "paplay"', r.stdout)
            self.assertIn("Corked: no", r.stdout)
            self.d.run("pactl", "move-sink-input", idx, "file_output")
            self.assertIn("Client #", self.d.run("pactl", "list", "clients").stdout)
            self.d.run("pactl", "suspend-sink", "file_output", "0")
            self.d.run("pactl", "stat")
            self.assertEqual(self.d.run("pactl", "list", "cards").stdout.strip(), "")
            r = self.d.run("pactl", "load-module", "module-null-sink", check=False)
            self.assertNotEqual(r.returncode, 0)
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()
        self.d.run("pactl", "set-default-sink", "file_output")
        self.d.run("pactl", "set-default-source", "test_input")
        r = self.d.run("pactl", "set-default-sink", "nope", check=False)
        self.assertNotEqual(r.returncode, 0)

    # -- events --
    def test_subscribe(self):
        p = self.d.popen("pactl", "subscribe", capture=True)
        try:
            time.sleep(0.3)
            self.d.run("pactl", "set-sink-volume", "@DEFAULT_SINK@", "90%")
            self.d.run("paplay", self.wav1k)
            time.sleep(0.3)
        finally:
            self.d.run("pactl", "set-sink-volume", "@DEFAULT_SINK@", "100%")
            p.terminate()
            out = p.communicate(timeout=5)[0]
        self.assertIn("Event 'change' on sink #0", out)
        self.assertIn("Event 'new' on sink-input", out)
        self.assertIn("Event 'remove' on sink-input", out)
        self.assertIn("Event 'new' on client", out)

    # -- recording --
    def test_parecord(self):
        path = os.path.join(self.tmp, "rec.wav")
        p = self.d.popen("parecord", "--device=test_input", "--rate=16000", "--channels=1",
                         "--format=s16le", "--file-format=wav", path)
        time.sleep(1.2)
        p.send_signal(signal.SIGINT)
        p.wait(5)
        rate, ch = read_wav(path)
        self.assertEqual(rate, 16000)
        self.assertGreater(len(ch[0]), 12000)
        mid = middle(ch[0], 0.5, rate)
        self.assertAlmostEqual(zero_cross_hz(mid, rate), 1000, delta=5)
        self.assertAlmostEqual(tone_level(mid, 1000, rate), 0.5, delta=0.01)

    def test_monitor(self):
        """Recording what's playing (the output's monitor)."""
        path = os.path.join(self.tmp, "mon.wav")
        long_wav = os.path.join(self.tmp, "mon-src.wav")
        write_wav(long_wav, 48000, 2, [880], 2.0, 0.4)
        rec = self.d.popen("parecord", "--device=@DEFAULT_MONITOR@", "--file-format=wav", path)
        time.sleep(0.3)
        self.d.run("paplay", long_wav)
        rec.send_signal(signal.SIGINT)
        rec.wait(5)
        rate, ch = read_wav(path)
        mid = middle(active(ch[0]), 1.0, rate)
        self.assertAlmostEqual(tone_level(mid, 880, rate), 0.4, delta=0.01)

    # -- other client libraries --
    @unittest.skipUnless(shutil.which("aplay"), "needs aplay")
    def test_alsa_pulse_plugin(self):
        r = self.d.run("aplay", "-q", "-D", "pulse", self.wav440, check=False)
        if "Unknown PCM pulse" in r.stderr:
            self.skipTest("the ALSA pulse plugin (libasound2-plugins) isn't installed")
        self.assertEqual(r.returncode, 0, r.stderr)
        rate, ch = self.d.output()
        mid = middle(active(ch[0]), 0.5, rate)
        self.assertAlmostEqual(tone_level(mid, 440, rate), 0.5, delta=0.01)
        # and with our ALSA default (what `portals audio use portals` installs)
        conf = os.path.join(REPO, "audio", "alsa", "99-portals-audio.conf")
        if os.path.exists(conf):
            asoundrc = os.path.join(self.tmp, "asoundrc")
            with open(conf) as src, open(asoundrc, "w") as f:
                f.write("</usr/share/alsa/alsa.conf>\n" + src.read())
            env = dict(self.d.env, ALSA_CONFIG_PATH=asoundrc)
            r = subprocess.run(["aplay", "-q", self.wav1k], env=env, capture_output=True, text=True,
                               timeout=20)
            self.assertEqual(r.returncode, 0, r.stderr)
            rate, ch = self.d.output()
            self.assertAlmostEqual(tone_level(middle(active(ch[0]), 0.5, rate), 1000, rate), 0.3, delta=0.01)

    @unittest.skipUnless(shutil.which("mpv"), "needs mpv")
    def test_mpv(self):
        r = self.d.run("mpv", "--ao=pulse", "--no-video", "--really-quiet", "--no-config", self.wav660,
                       check=False, timeout=30)
        self.assertEqual(r.returncode, 0, r.stderr)
        rate, ch = self.d.output()
        mid = middle(active(ch[0]), 0.5, rate)
        self.assertAlmostEqual(tone_level(mid, 660, rate), 0.3, delta=0.015)

    def test_latency_libpulse_simple(self):
        """A low-latency client (libpulse-simple, tlength 20 ms) and the
        latency libpulse reports for it."""
        try:
            lib = ctypes.CDLL("libpulse-simple.so.0")
        except OSError:
            self.skipTest("no libpulse-simple")

        class SS(ctypes.Structure):
            _fields_ = [("format", ctypes.c_int), ("rate", ctypes.c_uint32), ("channels", ctypes.c_uint8)]

        class Attr(ctypes.Structure):
            _fields_ = [(n, ctypes.c_uint32) for n in ("maxlength", "tlength", "prebuf", "minreq", "fragsize")]

        old = os.environ.get("XDG_RUNTIME_DIR")
        os.environ["XDG_RUNTIME_DIR"] = self.d.rt
        try:
            ss = SS(3, 48000, 2)   # s16le
            attr = Attr(0xFFFFFFFF, 48000 * 4 * 20 // 1000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF)
            err = ctypes.c_int(0)
            lib.pa_simple_new.restype = ctypes.c_void_p
            lib.pa_simple_get_latency.restype = ctypes.c_uint64
            lib.pa_simple_get_latency.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int)]
            lib.pa_simple_write.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t,
                                            ctypes.POINTER(ctypes.c_int)]
            lib.pa_simple_drain.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int)]
            lib.pa_simple_free.argtypes = [ctypes.c_void_p]
            s = lib.pa_simple_new(None, b"latency-test", 1, None, b"test", ctypes.byref(ss), None,
                                  ctypes.byref(attr), ctypes.byref(err))
            self.assertTrue(s, f"pa_simple_new failed: {err.value}")
            chunk = b"".join(struct.pack("<hh", v, v) for v in
                             (int(8000 * math.sin(2 * math.pi * 400 * i / 48000)) for i in range(480)))
            # 400 Hz: whole cycles per 10 ms chunk, so the chunks join up
            lat = []
            for i in range(100):   # one second in 10 ms writes
                self.assertEqual(lib.pa_simple_write(s, chunk, len(chunk), ctypes.byref(err)), 0)
                if i > 20:
                    lat.append(lib.pa_simple_get_latency(s, ctypes.byref(err)) / 1000.0)
            lib.pa_simple_drain(s, ctypes.byref(err))
            lib.pa_simple_free(s)
        finally:
            if old is None:
                os.environ.pop("XDG_RUNTIME_DIR")
            else:
                os.environ["XDG_RUNTIME_DIR"] = old
        avg = sum(lat) / len(lat)
        self.report.append(f"latency (libpulse, tlength 20 ms): average {avg:.1f} ms, "
                           f"max {max(lat):.1f} ms (device buffer 30 ms)")
        self.assertLess(avg, 80)
        rate, ch = self.d.output()
        mid = middle(active(ch[0], 0.05), 0.5, rate)
        self.assertAlmostEqual(tone_level(mid, 400, rate), 8000 / 32768, delta=0.01)
        # no gaps: a 10 ms underrun would show as a run of zeros
        x = active(ch[0], 0.05)
        runs, cur = 0, 0
        for v in x:
            cur = cur + 1 if abs(v) < 1e-4 else 0
            runs = max(runs, cur)
        self.assertLess(runs, 48, "a gap in the audio")

    def test_libpulse_client(self):
        """libpulse used like Firefox, Wine, GStreamer and pavucontrol do
        (audio/tests/pulse_client.c, built when libpulse-dev is installed)."""
        exe = os.path.join(os.path.dirname(DAEMON), "pulse-client")
        if not os.access(exe, os.X_OK):
            self.skipTest("pulse-client not built (needs libpulse-dev)")
        r = self.d.run(exe, check=False, timeout=30)
        self.report.append("libpulse client: " + " | ".join(r.stdout.strip().splitlines()))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    # -- our own control --
    def test_portals_audio_cli(self):
        old = os.environ.get("XDG_RUNTIME_DIR")
        os.environ["XDG_RUNTIME_DIR"] = self.d.rt
        try:
            out = io.StringIO()
            self.assertEqual(cli.main(["status"], out), 0)
            self.assertIn("Sound service: PulseAudio (on Portals audio", out.getvalue())
            self.assertIn("(portals)", out.getvalue())
            out = io.StringIO()
            self.assertEqual(cli.main(["volume", "40"], out), 0)
            self.assertEqual(self.d.run("pactl", "get-sink-volume", "@DEFAULT_SINK@").stdout.count("40%"), 2)
            out = io.StringIO()
            cli.main(["volume", "+5"], out)
            self.assertEqual(out.getvalue().strip(), "45%")
            out = io.StringIO()
            cli.main(["mute"], out)
            self.assertEqual(out.getvalue().strip(), "muted")
            out = io.StringIO()
            cli.main(["get-volume"], out)
            self.assertEqual(out.getvalue().strip(), "Volume: 0.45 [MUTED]")
            cli.main(["mute", "off"], io.StringIO())
            out = io.StringIO()
            cli.main(["devices"], out)
            self.assertIn("* ", out.getvalue())
            self.assertIn("file_output", out.getvalue())
            self.assertEqual(cli.main(["default", "Test tone"], io.StringIO()), 0)
            self.assertEqual(cli.main(["default", "no such thing"], io.StringIO()), 1)
            # the Settings helpers
            st = control.read_state()
            self.assertEqual(st["sinks"][0]["id"], "file_output")
            self.assertEqual(st["out"], (0.45, False))
            control.set_volume(control.SINK, 0.7)
            control.set_mute(control.SOURCE, True)
            st = control.read_state()
            self.assertEqual(st["out"][0], 0.7)
            self.assertTrue(st["in"][1])
            control.set_mute(control.SOURCE, False)
            # events through our client
            with pulse.Connection() as c:
                c.subscribe()
                control.set_volume(control.SINK, 1.0)
                seen = []
                for _ in range(10):
                    ev = c.wait_event(2)
                    seen.append(ev)
                    if ev is None or ev["facility"] == "sink":
                        break
                self.assertIn({"facility": "sink", "type": "change", "index": 0}, seen)
        finally:
            control.set_volume(control.SINK, 1.0)
            if old is None:
                os.environ.pop("XDG_RUNTIME_DIR")
            else:
                os.environ["XDG_RUNTIME_DIR"] = old

    # -- costs --
    def test_zz_idle_cost(self):
        self.d.wait_suspended()
        time.sleep(0.5)
        t0, rss = self.d.stats()
        time.sleep(3)
        t1, rss = self.d.stats()
        idle = (t1 - t0) / 3 * 100
        long_wav = os.path.join(self.tmp, "cpu.wav")
        write_wav(long_wav, 44100, 2, [440], 3.0, 0.3)
        p = self.d.popen("paplay", long_wav)
        time.sleep(0.5)
        a, _ = self.d.stats()
        time.sleep(2)
        b, rss_play = self.d.stats()
        p.wait(10)
        busy = (b - a) / 2 * 100
        self.report.append(f"idle: {idle:.2f}% CPU, {rss} KiB RSS; playing a 44.1 kHz stream "
                           f"(resampled): {busy:.2f}% CPU, {rss_play} KiB RSS")
        self.assertLess(idle, 0.5)
        self.assertLess(rss, 16 * 1024)


@unittest.skipUnless(DAEMON and HAVE_PACTL, "needs portals-audiod and pulseaudio-utils")
class AlsaPaths(unittest.TestCase):
    """The daemon's ALSA side, without sound hardware."""

    def start(self, *args, asoundrc=None):
        tmp = tempfile.mkdtemp(prefix="portals-audio-alsa-")
        self.addCleanup(shutil.rmtree, tmp, True)
        if asoundrc:
            with open(os.path.join(tmp, ".asoundrc"), "w") as f:
                f.write(asoundrc)
        rt = os.path.join(tmp, "rt")
        os.makedirs(rt, mode=0o700)
        env = dict(os.environ, XDG_RUNTIME_DIR=rt, HOME=tmp, XDG_STATE_HOME=tmp, XDG_CONFIG_HOME=tmp)
        env.pop("PULSE_SERVER", None)
        log = open(os.path.join(tmp, "log"), "wb")
        self.addCleanup(log.close)
        p = subprocess.Popen([DAEMON, *args], env=env, stdout=log, stderr=subprocess.STDOUT)

        def stop():
            p.terminate()
            p.wait(5)
        self.addCleanup(stop)
        for _ in range(100):
            if os.path.exists(os.path.join(rt, "pulse", "native")):
                break
            time.sleep(0.02)
        return tmp, env

    @unittest.skipIf(os.path.exists("/dev/snd/controlC0"), "this machine has a sound card")
    def test_no_card_dummy_output(self):
        """No sound card: a "Dummy Output" that keeps time, so players work."""
        tmp, env = self.start("--idle-suspend-ms", "200")
        r = subprocess.run(["pactl", "list", "sinks"], env=env, capture_output=True, text=True, timeout=10)
        self.assertIn("Name: auto_null", r.stdout)
        self.assertIn("Description: Dummy Output", r.stdout)
        wav = os.path.join(tmp, "half.wav")
        write_wav(wav, 48000, 2, [440], 0.5, 0.3)
        t0 = time.monotonic()
        subprocess.run(["paplay", wav], env=env, check=True, timeout=10)
        took = time.monotonic() - t0
        self.assertGreater(took, 0.4, "played in real time, not instantly")
        self.assertLess(took, 1.5)

    def test_alsa_device(self):
        """The ALSA output code, on ALSA's file plugin (which doesn't keep
        time, so this checks the data, not the pacing)."""
        raw = "/tmp/portals-audio-alsa-test.raw"
        self.addCleanup(lambda: os.path.exists(raw) and os.unlink(raw))
        conf = ('pcm.testout {\n type file\n slave.pcm "null"\n file "%s"\n format "raw"\n}\n' % raw)
        tmp, env = self.start("--alsa-device", "testout", "--idle-suspend-ms", "0", asoundrc=conf)
        wav = os.path.join(tmp, "tone.wav")
        write_wav(wav, 48000, 2, [440], 0.5, 0.5)
        subprocess.run(["paplay", wav], env=env, check=True, timeout=10)
        time.sleep(0.3)
        r = subprocess.run(["pactl", "list", "sinks", "short"], env=env, capture_output=True, text=True,
                           timeout=10)
        self.assertIn("alsa_output.custom", r.stdout)
        with open(raw, "rb") as f:
            data = f.read(48000 * 8 * 4)
        vals = struct.unpack(f"<{len(data) // 4}f", data[:len(data) // 8 * 8])
        left = active(list(vals[0::2]))
        self.assertGreater(len(left), 20000)
        self.assertAlmostEqual(tone_level(middle(left, 0.2, 48000), 440, 48000), 0.5, delta=0.01)


if __name__ == "__main__":
    unittest.main(verbosity=2)
