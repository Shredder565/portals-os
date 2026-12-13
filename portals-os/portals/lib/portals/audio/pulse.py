"""A small client for the PulseAudio native protocol, enough to control
volumes, mutes and default devices without pactl or wpctl.

It talks to whatever answers at $XDG_RUNTIME_DIR/pulse/native: the Portals
sound service (portals-audiod) or PipeWire's pipewire-pulse, so Settings and
Quick Settings work with either.

    with Connection() as c:
        c.server_info()["default_sink_name"]
        c.sinks()                       # [{index, name, description, volume, mute, ...}]
        c.set_sink_volume("@DEFAULT_SINK@", 0.6)
        c.set_sink_mute("@DEFAULT_SINK@", True)
        c.set_default_sink(name)

Values are tagged and big-endian ("tagstruct"): 'L' u32, 't' string,
'N' null string, '1'/'0' bool, 'B' u8, 'R' u64, 'r' s64, 'U' usec,
'T' timeval, 'a' sample spec, 'm' channel map, 'v' cvolume, 'V' volume,
'x' arbitrary, 'P' proplist, 'f' format info. A packet is a 20-byte header
(length, channel, offset hi, offset lo, flags) and the payload.
"""
import os
import socket
import struct
import time

PROTOCOL_VERSION = 35
NORM = 0x10000
INVALID = 0xFFFFFFFF
CONTROL = 0xFFFFFFFF

CMD_ERROR, CMD_REPLY = 0, 2
CMD_AUTH, CMD_SET_CLIENT_NAME = 8, 9
CMD_GET_SERVER_INFO, CMD_GET_SINK_INFO, CMD_GET_SINK_INFO_LIST = 20, 21, 22
CMD_GET_SOURCE_INFO, CMD_GET_SOURCE_INFO_LIST = 23, 24
CMD_GET_SINK_INPUT_INFO_LIST = 30
CMD_SUBSCRIBE = 35
CMD_SET_SINK_VOLUME, CMD_SET_SINK_INPUT_VOLUME, CMD_SET_SOURCE_VOLUME = 36, 37, 38
CMD_SET_SINK_MUTE, CMD_SET_SOURCE_MUTE = 39, 40
CMD_SET_DEFAULT_SINK, CMD_SET_DEFAULT_SOURCE = 44, 45
CMD_SUBSCRIBE_EVENT = 66
CMD_SET_SINK_INPUT_MUTE = 69

ERRORS = {1: "access denied", 2: "unknown command", 3: "invalid argument",
          5: "no such entity", 7: "protocol error", 8: "timeout", 19: "not supported",
          23: "not implemented"}
STATES = {0: "running", 1: "idle", 2: "suspended"}
FACILITIES = {0: "sink", 1: "source", 2: "sink-input", 3: "source-output", 4: "module",
              5: "client", 6: "sample-cache", 7: "server", 9: "card"}
EVENT_TYPES = {0x00: "new", 0x10: "change", 0x20: "remove"}


class PulseError(Exception):
    def __init__(self, message, code=None):
        super().__init__(message)
        self.code = code


def socket_path():
    """Where libpulse would connect: $PULSE_SERVER (unix: only) or the
    user's runtime folder."""
    server = os.environ.get("PULSE_SERVER", "")
    for part in server.split():
        if part.startswith("unix:"):
            return part[5:]
        if part.startswith("/"):
            return part
    rt = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    return os.path.join(rt, "pulse", "native")


# --------------------------------------------------------------- tagstruct ---

class Writer:
    def __init__(self):
        self.b = bytearray()

    def u32(self, v):
        self.b += b"L" + struct.pack(">I", v & 0xFFFFFFFF)
        return self

    def u8(self, v):
        self.b += b"B" + struct.pack(">B", v)
        return self

    def boolean(self, v):
        self.b += b"1" if v else b"0"
        return self

    def string(self, s):
        if s is None:
            self.b += b"N"
        else:
            self.b += b"t" + s.encode() + b"\0"
        return self

    def arbitrary(self, data):
        self.b += b"x" + struct.pack(">I", len(data)) + data
        return self

    def cvolume(self, values):
        self.b += b"v" + struct.pack(">B", len(values))
        for v in values:
            self.b += struct.pack(">I", v)
        return self

    def proplist(self, props):
        self.b += b"P"
        for k, v in props.items():
            data = v.encode() + b"\0" if isinstance(v, str) else bytes(v)
            self.string(k).u32(len(data)).arbitrary(data)
        self.string(None)
        return self

    def bytes(self):
        return bytes(self.b)


class Reader:
    def __init__(self, data):
        self.d, self.i = data, 0

    def eof(self):
        return self.i >= len(self.d)

    def _tag(self, want):
        if self.i >= len(self.d):
            raise PulseError("short reply")
        t = self.d[self.i:self.i + 1]
        if t not in want:
            raise PulseError(f"expected {want!r} at {self.i}, got {t!r}")
        self.i += 1
        return t

    def _take(self, n):
        if self.i + n > len(self.d):
            raise PulseError("short reply")
        v = self.d[self.i:self.i + n]
        self.i += n
        return v

    def u32(self):
        self._tag((b"L",))
        return struct.unpack(">I", self._take(4))[0]

    def u8(self):
        self._tag((b"B",))
        return self._take(1)[0]

    def u64(self):
        self._tag((b"R",))
        return struct.unpack(">Q", self._take(8))[0]

    def s64(self):
        self._tag((b"r",))
        return struct.unpack(">q", self._take(8))[0]

    def usec(self):
        self._tag((b"U",))
        return struct.unpack(">Q", self._take(8))[0]

    def volume(self):
        self._tag((b"V",))
        return struct.unpack(">I", self._take(4))[0]

    def boolean(self):
        return self._tag((b"1", b"0")) == b"1"

    def string(self):
        if self._tag((b"t", b"N")) == b"N":
            return None
        end = self.d.index(b"\0", self.i)
        s = self.d[self.i:end].decode("utf-8", "replace")
        self.i = end + 1
        return s

    def timeval(self):
        self._tag((b"T",))
        sec, usec = struct.unpack(">II", self._take(8))
        return sec + usec / 1e6

    def sample_spec(self):
        self._tag((b"a",))
        fmt, ch = self._take(2)
        return {"format": fmt, "channels": ch, "rate": struct.unpack(">I", self._take(4))[0]}

    def channel_map(self):
        self._tag((b"m",))
        n = self._take(1)[0]
        return list(self._take(n))

    def cvolume(self):
        self._tag((b"v",))
        n = self._take(1)[0]
        return [struct.unpack(">I", self._take(4))[0] for _ in range(n)]

    def arbitrary(self):
        self._tag((b"x",))
        n = struct.unpack(">I", self._take(4))[0]
        return self._take(n)

    def proplist(self):
        self._tag((b"P",))
        props = {}
        while True:
            key = self.string()
            if key is None:
                return props
            n = self.u32()
            data = self.arbitrary()
            if len(data) != n:
                raise PulseError("bad proplist")
            props[key] = data[:-1].decode("utf-8", "replace") if data.endswith(b"\0") else data

    def format_info(self):
        self._tag((b"f",))
        return {"encoding": self.u8(), "props": self.proplist()}


def packet(payload, channel=CONTROL, offset=0, flags=0):
    return struct.pack(">IIIII", len(payload), channel, (offset >> 32) & 0xFFFFFFFF,
                       offset & 0xFFFFFFFF, flags) + payload


# -------------------------------------------------------------- connection ---

def _ports(r, version):
    ports = []
    for _ in range(r.u32()):
        p = {"name": r.string(), "description": r.string(), "priority": r.u32()}
        if version >= 24:
            p["available"] = {0: "unknown", 1: "no", 2: "yes"}.get(r.u32(), "unknown")
            if version >= 34:
                r.string()
                r.u32()
        ports.append(p)
    return ports, r.string()


def percent(volumes):
    """cvolume -> the loudest channel as a fraction (0.6 = 60%, pactl's %)."""
    return (max(volumes) / NORM) if volumes else 0.0


class Connection:
    def __init__(self, path=None, timeout=5.0, name="Portals"):
        self.path = path or socket_path()
        self.timeout = timeout
        self.tag = 0
        self.events = []
        self.version = PROTOCOL_VERSION
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        try:
            self.sock.connect(self.path)
        except OSError as e:
            self.sock.close()
            raise PulseError(f"no sound service at {self.path}: {e.strerror or e}") from e
        self.buf = b""
        self._auth(name)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    # -- plumbing --
    def _send(self, cmd, body=b"", creds=False):
        tag = self.tag
        self.tag += 1
        data = packet(Writer().u32(cmd).u32(tag).bytes() + body)
        if creds and hasattr(socket, "SCM_CREDENTIALS"):
            cred = struct.pack("iII", os.getpid(), os.getuid(), os.getgid())
            self.sock.sendmsg([data], [(socket.SOL_SOCKET, socket.SCM_CREDENTIALS, cred)])
        else:
            self.sock.sendall(data)
        return tag

    def _packet(self, deadline):
        while True:
            if len(self.buf) >= 20:
                length, channel = struct.unpack(">II", self.buf[:8])
                if len(self.buf) >= 20 + length:
                    body = self.buf[20:20 + length]
                    self.buf = self.buf[20 + length:]
                    return channel, body
            left = deadline - time.monotonic()
            if left <= 0:
                raise PulseError("the sound service didn't answer", 8)
            self.sock.settimeout(left)
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                raise PulseError("the sound service didn't answer", 8) from None
            if not chunk:
                raise PulseError("the sound service closed the connection")
            self.buf += chunk

    def _wait(self, tag):
        deadline = time.monotonic() + self.timeout
        while True:
            channel, body = self._packet(deadline)
            if channel != CONTROL:
                continue
            r = Reader(body)
            cmd, t = r.u32(), r.u32()
            if cmd == CMD_SUBSCRIBE_EVENT:
                ev = r.u32()
                self.events.append(_event(ev, r.u32()))
                continue
            if t != tag:
                continue   # REQUEST, STARTED, ... for streams we don't have
            if cmd == CMD_ERROR:
                code = r.u32()
                raise PulseError(ERRORS.get(code, f"error {code}"), code)
            return r

    def call(self, cmd, body=b""):
        return self._wait(self._send(cmd, body))

    def _auth(self, name):
        cookie = b"\0" * 256
        for p in (os.path.expanduser("~/.config/pulse/cookie"), os.path.expanduser("~/.pulse-cookie")):
            try:
                with open(p, "rb") as f:
                    data = f.read(256)
                if len(data) == 256:
                    cookie = data
                    break
            except OSError:
                pass
        r = self._wait(self._send(CMD_AUTH, Writer().u32(PROTOCOL_VERSION).arbitrary(cookie).bytes(),
                                  creds=True))
        self.version = min(PROTOCOL_VERSION, r.u32() & 0xFFFF)
        props = {"application.name": name, "application.process.id": str(os.getpid()),
                 "application.process.binary": "portals"}
        self.call(CMD_SET_CLIENT_NAME, Writer().proplist(props).bytes())

    # -- information --
    def server_info(self):
        r = self.call(CMD_GET_SERVER_INFO)
        info = {"server_name": r.string(), "server_version": r.string(), "user_name": r.string(),
                "host_name": r.string(), "sample_spec": r.sample_spec(),
                "default_sink_name": r.string(), "default_source_name": r.string(),
                "cookie": r.u32()}
        return info

    def _device(self, r, source):
        d = {"index": r.u32(), "name": r.string(), "description": r.string(),
             "sample_spec": r.sample_spec(), "channel_map": r.channel_map(),
             "owner_module": r.u32(), "volume": r.cvolume(), "mute": r.boolean()}
        if source:
            d["monitor_of_sink"] = r.u32()
            d["monitor_of_sink_name"] = r.string()
        else:
            d["monitor_source"] = r.u32()
            d["monitor_source_name"] = r.string()
        d["latency"] = r.usec()
        d["driver"] = r.string()
        d["flags"] = r.u32()
        v = self.version
        if v >= 13:
            d["props"] = r.proplist()
            d["configured_latency"] = r.usec()
        if v >= 15:
            d["base_volume"] = r.volume()
            d["state"] = STATES.get(r.u32(), "unknown")
            d["n_volume_steps"] = r.u32()
            d["card"] = r.u32()
        if v >= 16:
            d["ports"], d["active_port"] = _ports(r, v)
        if v >= (22 if source else 21):
            d["formats"] = [r.format_info() for _ in range(r.u8())]
        d["percent"] = percent(d["volume"])
        return d

    def _list(self, cmd, source):
        r = self.call(cmd)
        out = []
        while not r.eof():
            out.append(self._device(r, source))
        return out

    def sinks(self):
        return self._list(CMD_GET_SINK_INFO_LIST, False)

    def sources(self):
        return self._list(CMD_GET_SOURCE_INFO_LIST, True)

    def sink(self, name="@DEFAULT_SINK@"):
        idx, nm = (name, None) if isinstance(name, int) else (INVALID, name)
        return self._device(self.call(CMD_GET_SINK_INFO, Writer().u32(idx).string(nm).bytes()), False)

    def source(self, name="@DEFAULT_SOURCE@"):
        idx, nm = (name, None) if isinstance(name, int) else (INVALID, name)
        return self._device(self.call(CMD_GET_SOURCE_INFO, Writer().u32(idx).string(nm).bytes()), True)

    def sink_inputs(self):
        r = self.call(CMD_GET_SINK_INPUT_INFO_LIST)
        out = []
        while not r.eof():
            s = {"index": r.u32(), "name": r.string(), "owner_module": r.u32(), "client": r.u32(),
                 "sink": r.u32(), "sample_spec": r.sample_spec(), "channel_map": r.channel_map(),
                 "volume": r.cvolume(), "buffer_usec": r.usec(), "sink_usec": r.usec(),
                 "resample_method": r.string(), "driver": r.string()}
            v = self.version
            if v >= 11:
                s["mute"] = r.boolean()
            if v >= 13:
                s["props"] = r.proplist()
            if v >= 19:
                s["corked"] = r.boolean()
            if v >= 20:
                s["has_volume"], s["volume_writable"] = r.boolean(), r.boolean()
            if v >= 21:
                s["format"] = r.format_info()
            s["percent"] = percent(s["volume"])
            out.append(s)
        return out

    # -- changes --
    @staticmethod
    def _target(name):
        return (name, None) if isinstance(name, int) else (INVALID, name)

    def set_sink_volume(self, name, value, channels=None):
        """value: a fraction (0.6 = 60%, the same scale as pactl and wpctl)."""
        if channels is None:
            channels = len(self.sink(name)["volume"]) or 2
        idx, nm = self._target(name)
        vol = [max(0, min(int(round(value * NORM)), 0x7FFFFFFF))] * channels
        self.call(CMD_SET_SINK_VOLUME, Writer().u32(idx).string(nm).cvolume(vol).bytes())

    def set_source_volume(self, name, value, channels=None):
        if channels is None:
            channels = len(self.source(name)["volume"]) or 2
        idx, nm = self._target(name)
        vol = [max(0, min(int(round(value * NORM)), 0x7FFFFFFF))] * channels
        self.call(CMD_SET_SOURCE_VOLUME, Writer().u32(idx).string(nm).cvolume(vol).bytes())

    def set_sink_mute(self, name, mute):
        idx, nm = self._target(name)
        self.call(CMD_SET_SINK_MUTE, Writer().u32(idx).string(nm).boolean(mute).bytes())

    def set_source_mute(self, name, mute):
        idx, nm = self._target(name)
        self.call(CMD_SET_SOURCE_MUTE, Writer().u32(idx).string(nm).boolean(mute).bytes())

    def set_default_sink(self, name):
        self.call(CMD_SET_DEFAULT_SINK, Writer().string(name).bytes())

    def set_default_source(self, name):
        self.call(CMD_SET_DEFAULT_SOURCE, Writer().string(name).bytes())

    def subscribe(self, mask=0x02FF):
        self.call(CMD_SUBSCRIBE, Writer().u32(mask).bytes())

    def wait_event(self, timeout=None):
        """The next subscription event ({facility, type, index}) or None."""
        if self.events:
            return self.events.pop(0)
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        try:
            while True:
                channel, body = self._packet(deadline)
                if channel != CONTROL:
                    continue
                r = Reader(body)
                if r.u32() == CMD_SUBSCRIBE_EVENT:
                    r.u32()
                    ev = r.u32()
                    return _event(ev, r.u32())
        except PulseError as e:
            if e.code == 8:
                return None
            raise


def _event(ev, index):
    return {"facility": FACILITIES.get(ev & 0x0F, str(ev & 0x0F)),
            "type": EVENT_TYPES.get(ev & 0x30, str(ev & 0x30)), "index": index}
