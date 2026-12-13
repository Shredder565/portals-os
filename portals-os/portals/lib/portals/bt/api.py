"""The status + control API: JSON lines on the Unix socket /run/portals/bt.sock.

Request:  {"cmd": "status", "id": 1}     one JSON object per line
Reply:    {"ok": true, ...} or {"ok": false, "error": "...", "code": "..."}
Events:   {"event": "status", ...}        to clients that sent "watch"
          {"event": "pair.request", "address": ..., "kind": "confirm" | "passkey"
           | "pin" | "display", "passkey": 123456}
                                           to the client pairing that device (or
                                           an "agent" client for pairings the
                                           device started); answer with
                                           {"cmd": "pair.reply", "address": ...,
                                            "accept": true, "passkey": N | "pin": "0000"}

Anyone may read (status, devices, watch). Changing things needs root, the
user signed in at the screen (an active local logind session), or a group in
allow_groups -- the same rule as portals-netd (portals.net.api.Policy).
"""
import json
import os
import socket

from ..net import api as netapi
Policy, peer_cred = netapi.Policy, netapi.peer_cred      # the same access rule
from .config import SOCKET

READ_COMMANDS = {"status", "devices", "watch", "ping"}
WRITE_COMMANDS = {"power", "discoverable", "scan", "pair", "pair.reply", "pair.cancel",
                  "unpair", "connect", "disconnect", "agent"}


class Server(netapi.Server):
    """portals-netd's server (non-blocking clients, SO_PEERCRED) with the
    Bluetooth commands."""

    def _request(self, c, line):
        try:
            req = json.loads(line)
            if not isinstance(req, dict) or not isinstance(req.get("cmd"), str):
                raise ValueError
        except ValueError:
            self.send(c, {"ok": False, "error": "bad request", "code": "bad_request"})
            return
        rid = req.get("id")

        def reply(msg):
            if rid is not None:
                msg = dict(msg, id=rid)
            self.send(c, msg)
        cmd = req["cmd"]
        if cmd not in READ_COMMANDS | WRITE_COMMANDS:
            reply({"ok": False, "error": f"unknown command {cmd}", "code": "unknown"})
            return
        if cmd in WRITE_COMMANDS and not self.policy.may_change(c.uid):
            reply({"ok": False, "code": "denied",
                   "error": "Only the person signed in at this computer (or an "
                            "administrator) can change Bluetooth settings."})
            return
        if cmd in ("watch", "agent"):
            c.watching = True
        self.handler(c, req, reply)


# ------------------------------------------------------------------ client ---

class DaemonUnavailable(OSError):
    pass


def socket_path(path=None):
    return path or os.environ.get("PORTALS_BT_SOCKET") or SOCKET


class Connection:
    """A client connection: requests, and the events that come meanwhile."""

    def __init__(self, path=None, timeout=60.0):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
        self.sock.settimeout(timeout)
        self.buf = b""
        self.seq = 0
        try:
            self.sock.connect(socket_path(path))
        except OSError as e:
            self.sock.close()
            raise DaemonUnavailable(e.errno, "portals-bluetooth is not running") from None

    def close(self):
        self.sock.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def send(self, req):
        self.seq += 1
        req = dict(req, id=self.seq)
        self.sock.sendall(json.dumps(req).encode() + b"\n")
        return self.seq

    def read(self):
        """The next message (reply or event); DaemonUnavailable at the end."""
        while b"\n" not in self.buf:
            try:
                data = self.sock.recv(65536)
            except socket.timeout:
                raise DaemonUnavailable(0, "portals-bluetooth did not answer") from None
            if not data:
                raise DaemonUnavailable(0, "portals-bluetooth closed the connection")
            self.buf += data
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def request(self, req, on_event=None):
        """Send req and wait for its reply; on_event(msg) gets events that
        arrive meanwhile (it may send requests of its own)."""
        rid = self.send(req)
        while True:
            msg = self.read()
            if msg.get("id") == rid and "event" not in msg:
                return msg
            if "event" in msg and on_event:
                on_event(msg)


def call(req, path=None, timeout=60.0):
    with Connection(path, timeout) as c:
        return c.request(req)


def watch(path=None, timeout=None):
    """Generator of status dicts: the current one, then one per change."""
    c = Connection(path, timeout)
    try:
        c.send({"cmd": "watch"})
        while True:
            try:
                yield c.read()
            except DaemonUnavailable:
                return
    finally:
        c.close()


def pair(addr, ask=None, path=None, timeout=120.0, conn=None):
    """Pair with addr, answering the daemon's questions with ask(event):
    None/False declines, True accepts, {"passkey": n} or {"pin": "..."} answers.
    ("display" events only inform; their answer is ignored.) -> the reply."""
    c = conn or Connection(path, timeout)

    def on_event(msg):
        if msg.get("event") != "pair.request":
            return
        ans = ask(msg) if ask else None
        if msg.get("kind") == "display":
            return
        req = {"cmd": "pair.reply", "address": msg["address"], "accept": bool(ans)}
        if isinstance(ans, dict):
            req.update(ans)
        c.send(req)
    try:
        return c.request({"cmd": "pair", "address": addr}, on_event)
    finally:
        if conn is None:
            c.close()
