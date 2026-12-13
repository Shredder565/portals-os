"""The status + control API: JSON lines on the Unix socket /run/portals/netd.sock.

Request:  {"cmd": "status"}            one JSON object per line
Reply:    {"ok": true, ...} or {"ok": false, "error": "...", "code": "..."}
"watch" replies with the status, then sends {"event": "status", ...} lines
whenever something changes, until the client disconnects.

Anyone may read (status, wifi.list, saved, watch). Changing things (connect,
disconnect, forget, radio, airplane) needs root, the user signed in at the
screen (an active local logind session), or a group in allow_groups:
like Windows, where the signed-in user joins Wi-Fi without an admin.
"""
import grp
import json
import os
import pwd
import socket
import struct
import subprocess
import time

MAX_LINE = 64 * 1024
MAX_CLIENTS = 64
READ_COMMANDS = {"status", "wifi.list", "saved", "watch", "ping"}
WRITE_COMMANDS = {"wifi.connect", "wifi.disconnect", "wifi.forget", "wifi.radio", "airplane",
                  "link.dhcp-renew"}


def peer_cred(sock):
    """(pid, uid, gid) of the process at the other end of a Unix socket."""
    data = sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i"))
    return struct.unpack("3i", data)


def loginctl_active_local(uid, run=subprocess.run):
    """True when uid has an active, local (not remote) logind session:
    the person at the screen."""
    try:
        r = run(["loginctl", "show-user", str(uid), "-p", "Sessions", "--value"],
                capture_output=True, text=True, timeout=3, check=False)
        if r.returncode != 0:
            return False
        for sid in r.stdout.split():
            s = run(["loginctl", "show-session", sid, "-p", "Active", "-p", "Remote", "-p",
                     "Class"], capture_output=True, text=True, timeout=3, check=False)
            props = dict(line.split("=", 1) for line in s.stdout.splitlines() if "=" in line)
            if (props.get("Active") == "yes" and props.get("Remote") != "yes"
                    and props.get("Class", "user") == "user"):
                return True
    except (OSError, subprocess.TimeoutExpired):
        return False
    return False


class Policy:
    """May this peer change network settings? Answers are cached briefly."""

    def __init__(self, allow_groups=(), session_check=loginctl_active_local, clock=time.monotonic):
        self.allow_groups = list(allow_groups)
        self.session_check = session_check
        self.clock = clock
        self.cache = {}

    def _in_groups(self, uid):
        try:
            name = pwd.getpwuid(uid).pw_name
            gid = pwd.getpwuid(uid).pw_gid
        except KeyError:
            return False
        for g in self.allow_groups:
            try:
                gr = grp.getgrnam(g)
            except KeyError:
                continue
            if name in gr.gr_mem or gr.gr_gid == gid:
                return True
        return False

    def may_change(self, uid):
        if uid == 0:
            return True
        hit = self.cache.get(uid)
        now = self.clock()
        if hit and now - hit[1] < 5:
            return hit[0]
        ok = bool(self.session_check(uid)) or self._in_groups(uid)
        self.cache[uid] = (ok, now)
        return ok


class Client:
    def __init__(self, sock, cred):
        self.sock = sock
        self.pid, self.uid, self.gid = cred
        self.buf = b""
        self.out = b""
        self.watching = False
        self.closed = False


class Server:
    """handler(client, request, reply) is called per request; reply(dict) may be
    called later (deferred). Messages are written without blocking."""

    def __init__(self, loop, path, handler, policy, cred=peer_cred):
        self.loop, self.path, self.handler, self.policy = loop, path, handler, policy
        self.cred = cred
        self.clients = {}
        os.makedirs(os.path.dirname(path), mode=0o755, exist_ok=True)
        try:
            os.unlink(path)
        except FileNotFoundError:
            pass
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
        old = os.umask(0o111)
        try:
            self.sock.bind(path)
        finally:
            os.umask(old)
        os.chmod(path, 0o666)
        self.sock.listen(16)
        self.sock.setblocking(False)
        loop.add_reader(self.sock, self._accept)

    def close(self):
        for c in list(self.clients.values()):
            self._drop(c)
        self.loop.remove_reader(self.sock)
        self.sock.close()
        try:
            os.unlink(self.path)
        except OSError:
            pass

    def _accept(self):
        try:
            s, _ = self.sock.accept()
        except (BlockingIOError, InterruptedError):
            return
        if len(self.clients) >= MAX_CLIENTS:
            s.close()
            return
        s.setblocking(False)
        try:
            cred = self.cred(s)
        except OSError:
            s.close()
            return
        c = Client(s, cred)
        self.clients[s.fileno()] = c
        self.loop.add_reader(s, lambda c=c: self._read(c))

    def _drop(self, c):
        if c.closed:
            return
        c.closed = True
        self.loop.remove_reader(c.sock)
        self.clients.pop(c.sock.fileno(), None)
        c.sock.close()

    def _read(self, c):
        try:
            data = c.sock.recv(65536)
        except (BlockingIOError, InterruptedError):
            return
        except OSError:
            data = b""
        if not data:
            self._drop(c)
            return
        c.buf += data
        if len(c.buf) > MAX_LINE and b"\n" not in c.buf:
            self.send(c, {"ok": False, "error": "request too long", "code": "bad_request"})
            self._drop(c)
            return
        while b"\n" in c.buf and not c.closed:
            line, c.buf = c.buf.split(b"\n", 1)
            if line.strip():
                self._request(c, line)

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
                            "administrator) can change network settings."})
            return
        if cmd == "watch":
            c.watching = True
        self.handler(c, req, reply)

    def send(self, c, msg):
        if c.closed:
            return
        c.out += json.dumps(msg, separators=(",", ":")).encode() + b"\n"
        self._flush(c)

    def _flush(self, c):
        try:
            while c.out:
                n = c.sock.send(c.out)
                c.out = c.out[n:]
        except (BlockingIOError, InterruptedError):
            if len(c.out) > 1 << 20:   # a reader that never reads
                self._drop(c)
        except OSError:
            self._drop(c)

    def broadcast(self, msg):
        for c in list(self.clients.values()):
            if c.watching:
                self.send(c, msg)


# ------------------------------------------------------------------ client ---

class DaemonUnavailable(OSError):
    pass


def call(request, path=None, timeout=60.0):
    """One request to the daemon; returns the reply dict."""
    from .config import SOCKET
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
    s.settimeout(timeout)
    try:
        try:
            s.connect(path or SOCKET)
        except OSError as e:
            raise DaemonUnavailable(e.errno, "portals-netd is not running") from None
        s.sendall(json.dumps(request).encode() + b"\n")
        buf = b""
        while b"\n" not in buf:
            data = s.recv(65536)
            if not data:
                raise DaemonUnavailable(0, "portals-netd closed the connection")
            buf += data
        return json.loads(buf.split(b"\n", 1)[0])
    finally:
        s.close()


def watch(path=None, timeout=None):
    """Generator of status dicts: the current one, then one per change."""
    from .config import SOCKET
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
    s.settimeout(timeout)
    try:
        s.connect(path or SOCKET)
    except OSError as e:
        s.close()
        raise DaemonUnavailable(e.errno, "portals-netd is not running") from None
    try:
        s.sendall(b'{"cmd":"watch"}\n')
        buf = b""
        while True:
            try:
                data = s.recv(65536)
            except socket.timeout:
                return
            if not data:
                return
            buf += data
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                yield json.loads(line)
    finally:
        s.close()
