"""A small D-Bus connection in plain Python (the wire protocol, no libdbus).

Why not PySide6.QtDBus: the tray protocols (StatusNotifierItem, dbusmenu)
use nested structures - IconPixmap a(iiay), ToolTip (sa(iiay)ss), GetLayout
(u(ia{sv}av)) - that PySide6 can neither send nor reliably unpack (Python
values inside QDBusArgument are not registered D-Bus types). The wire format
is simple, so this module marshals every D-Bus type itself; like toplevels.py
it is driven by the shell's event loop (QSocketNotifier on fileno() ->
dispatch()). It is also used by the tests' fake tray apps.

Values: y n q i u x t -> int, b -> bool, d -> float, s o g -> str,
ay -> bytes, a{..} -> dict, a.. -> list, (..) -> tuple, v -> the plain value
when reading; Variant(sig, value) when writing (plain str/int/bool/bytes/
list-of-str are guessed).
"""
import os
import select
import socket
import struct
import time
from urllib.parse import unquote

METHOD_CALL, METHOD_RETURN, ERROR, SIGNAL = 1, 2, 3, 4
NO_REPLY_EXPECTED = 1

BUS_NAME, BUS_PATH, BUS_IFACE = "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus"
PROPS_IFACE = "org.freedesktop.DBus.Properties"
INTROSPECT_IFACE = "org.freedesktop.DBus.Introspectable"

# RequestName flags / replies
DO_NOT_QUEUE = 4
PRIMARY_OWNER, IN_QUEUE, EXISTS, ALREADY_OWNER = 1, 2, 3, 4


class DBusError(Exception):
    def __init__(self, name, message=""):
        super().__init__(f"{name}: {message}" if message else name)
        self.name = name
        self.message = message


class Variant:
    __slots__ = ("sig", "value")

    def __init__(self, sig, value):
        self.sig, self.value = sig, value

    def __repr__(self):
        return f"Variant({self.sig!r}, {self.value!r})"


def guess(v):
    if isinstance(v, Variant):
        return v
    if isinstance(v, bool):
        return Variant("b", v)
    if isinstance(v, int):
        return Variant("i", v)
    if isinstance(v, float):
        return Variant("d", v)
    if isinstance(v, str):
        return Variant("s", v)
    if isinstance(v, (bytes, bytearray)):
        return Variant("ay", bytes(v))
    if isinstance(v, (list, tuple)) and all(isinstance(x, str) for x in v):
        return Variant("as", list(v))
    if isinstance(v, dict):
        return Variant("a{sv}", v)
    raise TypeError(f"cannot guess a D-Bus type for {v!r}")


# ------------------------------------------------------------- signatures

ALIGN = {"y": 1, "b": 4, "n": 2, "q": 2, "i": 4, "u": 4, "x": 8, "t": 8, "d": 8, "s": 4, "o": 4, "g": 1,
         "a": 4, "(": 8, "{": 8, "v": 1, "h": 4}
FMT = {"y": "B", "b": "I", "n": "h", "q": "H", "i": "i", "u": "I", "x": "q", "t": "Q", "d": "d", "h": "I"}


def _end(sig, i):
    c = sig[i]
    if c == "a":
        return _end(sig, i + 1)
    if c in "({":
        close = ")" if c == "(" else "}"
        i += 1
        while sig[i] != close:
            i = _end(sig, i)
        return i + 1
    if c not in ALIGN:
        raise ValueError(f"bad signature {sig!r}")
    return i + 1


def split_signature(sig):
    out, i = [], 0
    while i < len(sig):
        j = _end(sig, i)
        out.append(sig[i:j])
        i = j
    return out


class _Writer:
    def __init__(self, endian="<"):
        self.b = bytearray()
        self.e = endian

    def pad(self, n):
        self.b += b"\0" * ((-len(self.b)) % n)

    def write(self, t, v):
        c = t[0]
        self.pad(ALIGN[c])
        if c in FMT:
            self.b += struct.pack(self.e + FMT[c], (1 if v else 0) if c == "b" else v)
        elif c in "so":
            d = str(v).encode("utf-8")
            self.b += struct.pack(self.e + "I", len(d)) + d + b"\0"
        elif c == "g":
            d = str(v).encode("ascii")
            self.b += bytes([len(d)]) + d + b"\0"
        elif c == "v":
            v = guess(v)
            self.write("g", v.sig)
            self.write(v.sig, v.value)
        elif c == "a":
            et = t[1:]
            at = len(self.b)
            self.b += b"\0\0\0\0"
            self.pad(ALIGN[et[0]])
            start = len(self.b)
            if et == "y":
                self.b += bytes(v)
            elif et[0] == "{":
                kt, vt = split_signature(et[1:-1])
                for k, x in (v.items() if isinstance(v, dict) else v):
                    self.pad(8)
                    self.write(kt, k)
                    self.write(vt, x)
            else:
                for x in v:
                    self.write(et, x)
            struct.pack_into(self.e + "I", self.b, at, len(self.b) - start)
        elif c == "(":
            types = split_signature(t[1:-1])
            if len(types) != len(v):
                raise ValueError(f"struct {t} needs {len(types)} values, got {len(v)}")
            for st, x in zip(types, v):
                self.write(st, x)
        else:
            raise ValueError(f"cannot write type {t!r}")


class _Reader:
    def __init__(self, data, endian="<", offset=0):
        self.d = data
        self.e = endian
        self.i = offset

    def pad(self, n):
        self.i += (-self.i) % n

    def read(self, t):
        c = t[0]
        self.pad(ALIGN[c])
        if c in FMT:
            fmt = self.e + FMT[c]
            v = struct.unpack_from(fmt, self.d, self.i)[0]
            self.i += struct.calcsize(fmt)
            return bool(v) if c == "b" else v
        if c in "so":
            n = struct.unpack_from(self.e + "I", self.d, self.i)[0]
            s = bytes(self.d[self.i + 4:self.i + 4 + n]).decode("utf-8", "replace")
            self.i += 4 + n + 1
            return s
        if c == "g":
            n = self.d[self.i]
            s = bytes(self.d[self.i + 1:self.i + 1 + n]).decode("ascii", "replace")
            self.i += 1 + n + 1
            return s
        if c == "v":
            sig = self.read("g")
            return self.read(sig)
        if c == "a":
            n = struct.unpack_from(self.e + "I", self.d, self.i)[0]
            self.i += 4
            et = t[1:]
            self.pad(ALIGN[et[0]])
            end = self.i + n
            if et == "y":
                v = bytes(self.d[self.i:end])
                self.i = end
                return v
            if et[0] == "{":
                kt, vt = split_signature(et[1:-1])
                out = {}
                while self.i < end:
                    self.pad(8)
                    k = self.read(kt)
                    out[k] = self.read(vt)
                return out
            out = []
            while self.i < end:
                out.append(self.read(et))
            return out
        if c == "(":
            return tuple(self.read(st) for st in split_signature(t[1:-1]))
        raise ValueError(f"cannot read type {t!r}")


def marshal(sig, args, endian="<"):
    w = _Writer(endian)
    types = split_signature(sig)
    if len(types) != len(args):
        raise ValueError(f"signature {sig!r} needs {len(types)} arguments, got {len(args)}")
    for t, a in zip(types, args):
        w.write(t, a)
    return bytes(w.b)


def unmarshal(sig, data, endian="<"):
    r = _Reader(data, endian)
    return [r.read(t) for t in split_signature(sig)]


# ---------------------------------------------------------------- messages

_FIELDS = {1: ("path", "o"), 2: ("interface", "s"), 3: ("member", "s"), 4: ("error_name", "s"),
           5: ("reply_serial", "u"), 6: ("destination", "s"), 7: ("sender", "s"), 8: ("signature", "g"),
           9: ("unix_fds", "u")}
_FIELD_CODES = {name: (code, t) for code, (name, t) in _FIELDS.items()}


class Message:
    __slots__ = ("type", "flags", "serial", "path", "interface", "member", "error_name", "reply_serial",
                 "destination", "sender", "signature", "unix_fds", "body")

    def __init__(self, type_, **kw):
        self.type = type_
        self.flags = 0
        self.serial = 0
        for name, _ in _FIELDS.values():
            setattr(self, name, None)
        self.signature = ""
        self.body = []
        for k, v in kw.items():
            setattr(self, k, v)

    def encode(self, serial):
        self.serial = serial
        body = marshal(self.signature or "", list(self.body))
        fields = []
        for name, (code, t) in _FIELD_CODES.items():
            v = getattr(self, name)
            if v is not None and v != "" and name != "unix_fds":
                fields.append((code, Variant(t, v)))
        w = _Writer("<")
        for t, v in (("y", ord("l")), ("y", self.type), ("y", self.flags), ("y", 1), ("u", len(body)),
                     ("u", serial), ("a(yv)", fields)):
            w.write(t, v)
        w.pad(8)
        return bytes(w.b) + body

    def __repr__(self):
        return (f"<Message type={self.type} {self.sender}->{self.destination} {self.path} "
                f"{self.interface}.{self.member} {self.signature} {self.body!r}>")


def parse_message(buf):
    """(Message, bytes used) or (None, 0) if `buf` holds no full message yet."""
    if len(buf) < 16:
        return None, 0
    endian = "<" if buf[0:1] == b"l" else ">"
    body_len, serial, fields_len = struct.unpack_from(endian + "III", buf, 4)
    header_end = 16 + fields_len
    header_end += (-header_end) % 8
    total = header_end + body_len
    if len(buf) < total:
        return None, 0
    m = Message(buf[1])
    m.flags = buf[2]
    m.serial = serial
    r = _Reader(buf, endian, 12)
    for code, value in r.read("a(yv)"):
        f = _FIELDS.get(code)
        if f:
            setattr(m, f[0], value)
    m.signature = m.signature or ""
    m.body = unmarshal(m.signature, buf[header_end:total], endian) if m.signature else []
    return m, total


# -------------------------------------------------------------- connection

def _connect(address):
    last = None
    for addr in address.split(";"):
        if not addr.startswith("unix:"):
            continue
        params = dict(kv.split("=", 1) for kv in addr[5:].split(",") if "=" in kv)
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
        try:
            if "path" in params:
                s.connect(unquote(params["path"]))
            elif "abstract" in params:
                s.connect("\0" + unquote(params["abstract"]))
            else:
                s.close()
                continue
            return s
        except OSError as e:
            s.close()
            last = e
    raise OSError(f"cannot connect to D-Bus at {address!r}: {last}")


def session_address(env=None):
    env = os.environ if env is None else env
    addr = env.get("DBUS_SESSION_BUS_ADDRESS")
    if addr:
        return addr
    run = env.get("XDG_RUNTIME_DIR")
    if run and os.path.exists(os.path.join(run, "bus")):
        return "unix:path=" + os.path.join(run, "bus")
    raise OSError("no session bus (DBUS_SESSION_BUS_ADDRESS is not set)")


class Connection:
    """One bus connection. Asynchronous calls with callbacks, a blocking
    call_sync() for start-up, exported object handlers and signal
    subscriptions. Call dispatch() when fileno() is readable."""

    def __init__(self, address=None, sock=None, timeout=5.0):
        self.sock = sock or _connect(address or session_address())
        self._auth(timeout)
        self.sock.setblocking(False)
        self._buf = b""
        self._out = b""
        self._serial = 0
        self._pending = {}            # serial -> (callback, errback)
        self._handlers = {}           # path -> fn(msg) -> (sig, args) | None
        self._subs = []               # [(filter dict, fn(msg))]
        self.closed = False
        self.on_closed = lambda: None
        self.unique_name = self.call_sync(BUS_NAME, BUS_PATH, BUS_IFACE, "Hello")[0]

    # ---- setup
    def _auth(self, timeout):
        s = self.sock
        s.settimeout(timeout)
        uid = str(os.getuid()).encode().hex().encode()
        s.sendall(b"\0AUTH EXTERNAL " + uid + b"\r\n")
        line = b""
        while not line.endswith(b"\r\n"):
            chunk = s.recv(256)
            if not chunk:
                raise OSError("D-Bus authentication: connection closed")
            line += chunk
        if not line.startswith(b"OK"):
            raise OSError(f"D-Bus authentication failed: {line.strip().decode(errors='replace')}")
        s.sendall(b"BEGIN\r\n")

    def fileno(self):
        return self.sock.fileno()

    def close(self):
        if not self.closed:
            self.closed = True
            try:
                self.sock.close()
            except OSError:
                pass
            for cb, eb in list(self._pending.values()):
                if eb:
                    eb(DBusError("org.freedesktop.DBus.Error.Disconnected", "connection closed"))
            self._pending.clear()
            self.on_closed()

    # ---- sending
    def send(self, msg):
        if self.closed:
            return 0
        self._serial += 1
        self._out += msg.encode(self._serial)
        self.flush()
        return self._serial

    def flush(self):
        while self._out and not self.closed:
            try:
                n = self.sock.send(self._out)
            except BlockingIOError:
                select.select([], [self.sock], [], 1.0)
                continue
            except OSError:
                self.close()
                return
            self._out = self._out[n:]

    def call(self, destination, path, interface, member, signature="", args=(), callback=None, errback=None):
        msg = Message(METHOD_CALL, destination=destination, path=path, interface=interface, member=member,
                      signature=signature, body=list(args))
        if callback is None and errback is None:
            msg.flags |= NO_REPLY_EXPECTED
        serial = self.send(msg)
        if serial and (callback or errback):
            self._pending[serial] = (callback, errback)
        elif not serial and errback:
            errback(DBusError("org.freedesktop.DBus.Error.Disconnected", "connection closed"))
        return serial

    def call_sync(self, destination, path, interface, member, signature="", args=(), timeout=5.0):
        result = {}
        self.call(destination, path, interface, member, signature, args,
                  lambda body: result.setdefault("ok", body), lambda err: result.setdefault("err", err))
        end = time.monotonic() + timeout
        while not result and not self.closed:
            left = end - time.monotonic()
            if left <= 0:
                break
            if select.select([self.sock], [], [], left)[0]:
                self.dispatch()
        if "err" in result:
            raise result["err"]
        if "ok" not in result:
            raise DBusError("org.freedesktop.DBus.Error.NoReply", f"{member}: no reply")
        return result["ok"]

    def emit(self, path, interface, member, signature="", args=(), destination=None):
        self.send(Message(SIGNAL, path=path, interface=interface, member=member, signature=signature,
                          body=list(args), destination=destination))

    def reply(self, call, signature="", args=()):
        if call.flags & NO_REPLY_EXPECTED:
            return
        self.send(Message(METHOD_RETURN, reply_serial=call.serial, destination=call.sender,
                          signature=signature, body=list(args)))

    def error(self, call, name, text=""):
        if call.flags & NO_REPLY_EXPECTED:
            return
        self.send(Message(ERROR, reply_serial=call.serial, destination=call.sender, error_name=name,
                          signature="s", body=[text]))

    # ---- bus helpers
    def request_name(self, name, flags=DO_NOT_QUEUE):
        return self.call_sync(BUS_NAME, BUS_PATH, BUS_IFACE, "RequestName", "su", [name, flags])[0]

    def release_name(self, name):
        self.call(BUS_NAME, BUS_PATH, BUS_IFACE, "ReleaseName", "s", [name])

    def name_owner(self, name):
        try:
            return self.call_sync(BUS_NAME, BUS_PATH, BUS_IFACE, "GetNameOwner", "s", [name], timeout=2)[0]
        except DBusError:
            return ""

    def add_match(self, **rule):
        text = ",".join(f"{k}='{v}'" for k, v in rule.items() if v)
        self.call(BUS_NAME, BUS_PATH, BUS_IFACE, "AddMatch", "s", [text])
        return text

    def remove_match(self, text):
        self.call(BUS_NAME, BUS_PATH, BUS_IFACE, "RemoveMatch", "s", [text])

    def subscribe(self, fn, sender=None, interface=None, member=None, path=None, match=True, sender_id=None):
        """Call fn(msg) for signals matching; `sender` is used for the bus
        match rule, `sender_id` (a unique name) for filtering here (signals
        carry the unique name of their sender). Returns a token for
        unsubscribe()."""
        rule = self.add_match(type="signal", sender=sender, interface=interface, member=member,
                              path=path) if match else None
        flt = {"sender": sender_id if sender_id is not None else (sender if sender and sender.startswith(":")
                                                                  else None),
               "interface": interface, "member": member, "path": path}
        token = (flt, fn, rule)
        self._subs.append(token)
        return token

    def unsubscribe(self, token):
        if token in self._subs:
            self._subs.remove(token)
            if token[2]:
                self.remove_match(token[2])

    def export(self, path, handler):
        """handler(msg) -> (signature, args) | None (empty reply); raise
        DBusError to answer with an error."""
        self._handlers[path] = handler

    def unexport(self, path):
        self._handlers.pop(path, None)

    # ---- receiving
    def dispatch(self):
        if self.closed:
            return False
        while True:
            try:
                chunk = self.sock.recv(65536)
            except BlockingIOError:
                break
            except OSError:
                self.close()
                return False
            if not chunk:
                self.close()
                return False
            self._buf += chunk
            if len(chunk) < 65536:
                break
        while True:
            msg, used = parse_message(self._buf)
            if msg is None:
                break
            self._buf = self._buf[used:]
            self._handle(msg)
        return not self.closed

    def _handle(self, msg):
        if msg.type in (METHOD_RETURN, ERROR):
            cb, eb = self._pending.pop(msg.reply_serial, (None, None))
            if msg.type == METHOD_RETURN:
                if cb:
                    cb(msg.body)
            elif eb:
                eb(DBusError(msg.error_name or "", msg.body[0] if msg.body and isinstance(msg.body[0], str)
                             else ""))
        elif msg.type == SIGNAL:
            for flt, fn, _ in list(self._subs):
                if all(v is None or getattr(msg, k) == v for k, v in flt.items()):
                    fn(msg)
        elif msg.type == METHOD_CALL:
            if msg.interface == "org.freedesktop.DBus.Peer":
                if msg.member == "Ping":
                    self.reply(msg)
                else:
                    self.reply(msg, "s", ["0"])
                return
            handler = self._handlers.get(msg.path)
            if handler is None:
                self.error(msg, "org.freedesktop.DBus.Error.UnknownObject", f"no object at {msg.path}")
                return
            try:
                r = handler(msg)
            except DBusError as e:
                self.error(msg, e.name, e.message)
                return
            except Exception as e:          # a bug in a handler must not kill the connection
                self.error(msg, "org.freedesktop.DBus.Error.Failed", str(e))
                return
            sig, args = r if r else ("", ())
            self.reply(msg, sig, args)


def unknown_method(msg):
    return DBusError("org.freedesktop.DBus.Error.UnknownMethod",
                     f"no method {msg.interface}.{msg.member} at {msg.path}")
