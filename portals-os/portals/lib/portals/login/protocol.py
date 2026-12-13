"""JSON lines: one JSON object per line, used greeter <-> daemon (Unix
socket) and daemon <-> worker (pipes).

Every message is a dict with a "type". Lines are length-limited so a broken
or hostile peer cannot make the daemon buffer without end. Nothing here ever
logs message contents (they may hold passwords); ``describe`` gives a safe
summary for logs.
"""
import json
import os
import socket

MAX_LINE = 64 * 1024            # greeter -> daemon, worker <-> daemon
MAX_LINE_TO_GREETER = 16 << 20  # daemon -> greeter (hello carries pictures)

SECRET_KEYS = ("password", "text")

GREETER_TYPES = {"hello", "login", "response", "cancel", "power"}
POWER_ACTIONS = ("poweroff", "reboot", "suspend")


class ProtocolError(Exception):
    pass


def encode(msg):
    if not isinstance(msg, dict) or not isinstance(msg.get("type"), str):
        raise ProtocolError("message must be a dict with a type")
    return (json.dumps(msg, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8")


def decode(line):
    try:
        msg = json.loads(line.decode("utf-8") if isinstance(line, (bytes, bytearray)) else line)
    except (UnicodeDecodeError, ValueError) as e:
        raise ProtocolError(f"bad JSON: {e.__class__.__name__}") from None
    if not isinstance(msg, dict) or not isinstance(msg.get("type"), str):
        raise ProtocolError("message must be an object with a type")
    return msg


def describe(msg):
    """Log-safe summary: secrets replaced by their length."""
    out = {}
    for k, v in msg.items():
        if k in SECRET_KEYS and isinstance(v, str):
            out[k] = f"<{len(v)} chars>"
        elif isinstance(v, (str, int, float, bool)) or v is None:
            out[k] = v if not isinstance(v, str) or len(v) < 80 else v[:77] + "..."
        else:
            out[k] = f"<{type(v).__name__}>"
    return out


def _str(msg, key, limit=4096, empty_ok=True):
    v = msg.get(key, "")
    if not isinstance(v, str) or len(v) > limit or (not empty_ok and not v) or "\0" in v:
        raise ProtocolError(f"bad {key}")
    return v


def validate_greeter_message(msg):
    """Check a message from the (untrusted) greeter; return a clean copy."""
    t = msg.get("type")
    if t not in GREETER_TYPES:
        raise ProtocolError(f"unknown message type {t!r}")
    if t == "login":
        user = _str(msg, "user", 256, empty_ok=False)
        if user.startswith("-") or any(c in user for c in ":/\n\r\t "):
            raise ProtocolError("bad user")
        return {"type": t, "user": user, "password": _str(msg, "password", 4096),
                "session": _str(msg, "session", 256)}
    if t == "response":
        return {"type": t, "text": _str(msg, "text", 4096)}
    if t == "power":
        if msg.get("action") not in POWER_ACTIONS:
            raise ProtocolError("bad power action")
        return {"type": t, "action": msg["action"]}
    return {"type": t}


class LineBuffer:
    """Collects bytes, yields complete lines; raises on over-long lines."""

    def __init__(self, limit=MAX_LINE):
        self.buf = bytearray()
        self.limit = limit

    def feed(self, data):
        self.buf += data
        lines = []
        while True:
            i = self.buf.find(b"\n")
            if i < 0:
                break
            line = bytes(self.buf[:i])
            # best effort: do not leave password bytes in the buffer
            self.buf[:i + 1] = b"\0" * (i + 1)
            del self.buf[:i + 1]
            if line.strip():
                lines.append(line)
        if len(self.buf) > self.limit:
            self.wipe()
            raise ProtocolError("line too long")
        return lines

    def wipe(self):
        self.buf[:] = b"\0" * len(self.buf)
        self.buf.clear()


def send(sock_or_fd, msg, timeout=5.0):
    """Send one message; never blocks longer than ``timeout`` on a socket."""
    data = encode(msg)
    if isinstance(sock_or_fd, socket.socket):
        old = sock_or_fd.gettimeout()
        sock_or_fd.settimeout(timeout)
        try:
            sock_or_fd.sendall(data)
        finally:
            sock_or_fd.settimeout(old)
        return
    view = memoryview(data)
    while view:
        n = os.write(sock_or_fd, view)
        view = view[n:]


def peer_uid(sock):
    """uid of the process on the other end of a Unix socket (SO_PEERCRED)."""
    import struct
    creds = sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i"))
    _pid, uid, _gid = struct.unpack("3i", creds)
    return uid
