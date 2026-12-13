"""Open windows for the taskbar: a tiny Wayland client for
wlr-foreign-toplevel-management-unstable-v1 in plain Python.

The protocol carries no file descriptors, so the Wayland wire format (a
Unix socket with little 32-bit-word messages) is all that is needed; no
libwayland binding, no compiled helper. It uses its own connection to the
compositor, next to Qt's. Supported by wlroots compositors (sway, labwc,
Wayfire, river, the Portals compositor) and by Mir/Hyprland. KWin offers
org_kde_plasma_window_management instead: used when the compositor has
that and not wlr-foreign-toplevel (plasmawindows.py). The client also binds
the wl_outputs (version 4: their names) so a window's monitors are known.

Standalone (debugging; prints one JSON object per event):

    python3 -m portals.shell.toplevels
"""
import json
import os
import socket
import struct
import sys

MANAGER_IFACE = "zwlr_foreign_toplevel_manager_v1"
MANAGER_VERSION = 3
KDE_MANAGER_IFACE = "org_kde_plasma_window_management"

# zwlr_foreign_toplevel_handle_v1.state values
STATE_MAXIMIZED, STATE_MINIMIZED, STATE_ACTIVATED, STATE_FULLSCREEN = 0, 1, 2, 3

# request opcodes of zwlr_foreign_toplevel_handle_v1
_SET_MAXIMIZED, _UNSET_MAXIMIZED, _SET_MINIMIZED, _UNSET_MINIMIZED, _ACTIVATE, _CLOSE, \
    _SET_RECTANGLE, _DESTROY, _SET_FULLSCREEN, _UNSET_FULLSCREEN = range(10)


def socket_path(env=None):
    env = os.environ if env is None else env
    name = env.get("WAYLAND_DISPLAY") or "wayland-0"
    if os.path.isabs(name):
        return name
    run = env.get("XDG_RUNTIME_DIR")
    if not run:
        raise OSError("XDG_RUNTIME_DIR is not set")
    return os.path.join(run, name)


# ----------------------------------------------------------- wire encoding

def _pad(n):
    return (n + 3) & ~3


def enc_uint(v):
    return struct.pack("<I", v & 0xFFFFFFFF)


def enc_int(v):
    return struct.pack("<i", v)


def enc_string(s):
    if s is None:
        return enc_uint(0)
    b = s.encode("utf-8") + b"\0"
    return enc_uint(len(b)) + b + b"\0" * (_pad(len(b)) - len(b))


def enc_array(b):
    return enc_uint(len(b)) + b + b"\0" * (_pad(len(b)) - len(b))


def message(obj, opcode, payload=b""):
    size = 8 + len(payload)
    return struct.pack("<II", obj, (size << 16) | opcode) + payload


class _Reader:
    def __init__(self, data):
        self.d = data
        self.i = 0

    def uint(self):
        v = struct.unpack_from("<I", self.d, self.i)[0]
        self.i += 4
        return v

    def int(self):
        v = struct.unpack_from("<i", self.d, self.i)[0]
        self.i += 4
        return v

    def string(self):
        n = self.uint()
        if n == 0:
            return None
        s = self.d[self.i:self.i + n - 1].decode("utf-8", "replace")
        self.i += _pad(n)
        return s

    def array(self):
        n = self.uint()
        b = self.d[self.i:self.i + n]
        self.i += _pad(n)
        return b


# ------------------------------------------------------------------ client

class Toplevel:
    __slots__ = ("id", "title", "app_id", "states", "parent", "outputs", "_pending", "ready", "geometry",
                 "icon", "attention", "skip_taskbar", "pid", "uuid")

    def __init__(self, oid):
        self.id = oid
        self.title = ""
        self.app_id = ""
        self.states = set()
        self.parent = 0
        self.outputs = set()          # wl_output object ids (wlr), see ForeignToplevelClient.output_names()
        self._pending = {}
        self.ready = False
        self.geometry = None          # (x, y, w, h) in the global space (KDE only)
        self.icon = ""                # themed icon name (KDE only)
        self.attention = False
        self.skip_taskbar = False
        self.pid = 0
        self.uuid = ""

    @property
    def active(self):
        return STATE_ACTIVATED in self.states

    @property
    def minimized(self):
        return STATE_MINIMIZED in self.states

    @property
    def maximized(self):
        return STATE_MAXIMIZED in self.states

    @property
    def fullscreen(self):
        return STATE_FULLSCREEN in self.states

    def as_dict(self):
        return {"id": self.id, "title": self.title, "app_id": self.app_id, "active": self.active,
                "minimized": self.minimized, "maximized": self.maximized,
                "fullscreen": self.fullscreen, "parent": self.parent}


class ProtocolError(RuntimeError):
    pass


class Output:
    __slots__ = ("id", "global_name", "name", "x", "y", "width", "height", "version")

    def __init__(self, oid, global_name, version):
        self.id, self.global_name, self.version = oid, global_name, version
        self.name, self.x, self.y, self.width, self.height = "", 0, 0, 0, 0


class ForeignToplevelClient:
    """Event-driven window list client. Call dispatch() when the socket is
    readable (fileno()); set the on_* callbacks first.

    Speaks zwlr_foreign_toplevel_manager_v1 (wlroots, Mir, Hyprland) or, when
    the compositor has only that, org_kde_plasma_window_management (KWin;
    plasmawindows.py). `protocol` says which ("wlr", "kde" or "").

      on_changed(toplevel)   a window appeared or changed (after "done")
      on_closed(toplevel)    a window went away
      on_finished()          the compositor stopped sending (or unsupported)
      on_ready(supported)    after the first roundtrip: is a protocol there?
      on_outputs()           monitors came or went or were renamed
    """

    def __init__(self, sock=None, path=None, allow_kde=True):
        if sock is None:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
            sock.connect(path or socket_path())
        self.sock = sock
        self.sock.setblocking(False)
        self._buf = b""
        self._out = b""
        self._next_id = 2               # 1 is wl_display
        self._objects = {1: "wl_display"}
        self.registry = self._new_id("wl_registry")
        self.manager = 0
        self.manager_version = 0
        self.protocol = ""
        self.allow_kde = allow_kde
        self.kde = None                 # plasmawindows.PlasmaWindowProtocol
        self.seat = 0
        self.toplevels = {}
        self.outputs = {}               # wl_output object id -> Output
        self._globals = {}              # interface -> (name, version), for the managers
        self.supported = None
        self.closed = False
        self.on_changed = lambda t: None
        self.on_closed = lambda t: None
        self.on_finished = lambda: None
        self.on_ready = lambda supported: None
        self.on_outputs = lambda: None
        self._send(message(1, 1, enc_uint(self.registry)))          # get_registry
        self._sync_cb = self._new_id("wl_callback")
        self._send(message(1, 0, enc_uint(self._sync_cb)))          # sync
        self.flush()

    def fileno(self):
        return self.sock.fileno()

    def _new_id(self, iface):
        oid = self._next_id
        self._next_id += 1
        self._objects[oid] = iface
        return oid

    def _send(self, data):
        self._out += data

    def flush(self):
        while self._out and not self.closed:
            try:
                n = self.sock.send(self._out)
            except BlockingIOError:
                return
            except OSError:
                self._lost()
                return
            self._out = self._out[n:]

    def output_names(self, t):
        """Names of the monitors a window is on (wl_output.name, e.g. "DP-1")."""
        return {self.outputs[o].name for o in t.outputs if o in self.outputs and self.outputs[o].name}

    # ---- requests
    def _handle_request(self, t, opcode, payload=b""):
        tid = t.id if isinstance(t, Toplevel) else int(t)
        if tid in self.toplevels:
            self._send(message(tid, opcode, payload))
            self.flush()

    def activate(self, t):
        if self.kde:
            return self.kde.activate(t)
        if self.seat:
            self._handle_request(t, _ACTIVATE, enc_uint(self.seat))

    def set_minimized(self, t, minimized=True):
        if self.kde:
            return self.kde.set_minimized(t, minimized)
        self._handle_request(t, _SET_MINIMIZED if minimized else _UNSET_MINIMIZED)

    def set_maximized(self, t, maximized=True):
        if self.kde:
            return self.kde.set_maximized(t, maximized)
        self._handle_request(t, _SET_MAXIMIZED if maximized else _UNSET_MAXIMIZED)

    def close(self, t):
        if self.kde:
            return self.kde.close(t)
        self._handle_request(t, _CLOSE)

    def show_desktop(self, show):
        """True if the compositor does it (KDE); else the caller minimizes."""
        return bool(self.kde and self.kde.show_desktop(show))

    def disconnect(self):
        if not self.closed:
            self.closed = True
            try:
                self.sock.close()
            except OSError:
                pass

    # ---- events
    def dispatch(self):
        """Read what is there and handle complete messages. False when the
        connection is gone."""
        if self.closed:
            return False
        while True:
            try:
                chunk = self.sock.recv(65536)
            except BlockingIOError:
                break
            except OSError:
                self._lost()
                return False
            if not chunk:
                self._lost()
                return False
            self._buf += chunk
            if len(chunk) < 65536:
                break
        self.feed(b"")
        self.flush()
        return not self.closed

    def feed(self, data):
        """Handle raw bytes from the compositor (dispatch() uses this; tests too)."""
        self._buf += data
        while len(self._buf) >= 8:
            obj, word = struct.unpack_from("<II", self._buf, 0)
            size, opcode = word >> 16, word & 0xFFFF
            if size < 8:
                raise ProtocolError(f"bad message size {size}")
            if len(self._buf) < size:
                break
            body, self._buf = self._buf[8:size], self._buf[size:]
            self._event(obj, opcode, _Reader(body))

    def _lost(self):
        if not self.closed:
            self.disconnect()
            self.on_finished()

    def _event(self, obj, opcode, r):
        iface = self._objects.get(obj)
        if obj >= 0xFF000000 and obj in self.toplevels:
            iface = "handle"
        if iface == "wl_display":
            if opcode == 0:               # error(object, code, message)
                oid, code, msg = r.uint(), r.uint(), r.string()
                print(f"portals-shell: wayland error on object {oid} ({code}): {msg}", file=sys.stderr)
                self._lost()
            elif opcode == 1:             # delete_id
                self._objects.pop(r.uint(), None)
        elif iface == "wl_registry":
            if opcode == 0:
                name, interface, version = r.uint(), r.string(), r.uint()
                if interface in (MANAGER_IFACE, KDE_MANAGER_IFACE):
                    self._globals[interface] = (name, version)
                    if self.supported is not None and not self.manager:
                        self._bind_manager()          # appeared later
                elif interface == "wl_seat" and not self.seat:
                    self.seat = self._bind(name, interface, 1)
                elif interface == "wl_output":
                    v = min(version, 4)
                    oid = self._bind(name, interface, v)
                    self.outputs[oid] = Output(oid, name, v)
            elif opcode == 1:             # global_remove
                name = r.uint()
                for oid, o in list(self.outputs.items()):
                    if o.global_name == name:
                        del self.outputs[oid]
                        if o.version >= 3:
                            self._send(message(oid, 0))           # wl_output.release
                        for t in self.toplevels.values():
                            t.outputs.discard(oid)
                        self.on_outputs()
        elif iface == "wl_callback":
            if obj == self._sync_cb:
                self._sync_cb = 0
                self._bind_manager()
                self.supported = bool(self.manager)
                self.on_ready(self.supported)
                if not self.manager:
                    self.on_finished()
        elif iface == "wl_output":
            self._output_event(self.outputs.get(obj), opcode, r)
        elif iface == MANAGER_IFACE:
            if opcode == 0:               # toplevel(new_id)
                hid = r.uint()
                self.toplevels[hid] = Toplevel(hid)
            elif opcode == 1:             # finished
                self.manager = 0
                self.on_finished()
        elif iface == "handle":
            self._handle_event(self.toplevels[obj], opcode, r)
        elif self.kde is not None and iface in (KDE_MANAGER_IFACE, "org_kde_plasma_window"):
            self.kde.event(iface, obj, opcode, r)
        # anything else (wl_seat capabilities/name, ...) is skipped

    def _bind_manager(self):
        if self.manager:
            return
        if MANAGER_IFACE in self._globals:
            name, version = self._globals[MANAGER_IFACE]
            self.manager_version = min(version, MANAGER_VERSION)
            self.manager = self._bind(name, MANAGER_IFACE, self.manager_version)
            self.protocol = "wlr"
        elif KDE_MANAGER_IFACE in self._globals and self.allow_kde:
            from .plasmawindows import PlasmaWindowProtocol, MAX_VERSION
            name, version = self._globals[KDE_MANAGER_IFACE]
            self.manager_version = min(version, MAX_VERSION)
            self.manager = self._bind(name, KDE_MANAGER_IFACE, self.manager_version)
            self.protocol = "kde"
            self.kde = PlasmaWindowProtocol(self)
        self.flush()

    def _output_event(self, o, opcode, r):
        if o is None:
            return
        if opcode == 0:                   # geometry
            o.x, o.y = r.int(), r.int()
        elif opcode == 1:                 # mode(flags, width, height, refresh)
            flags, w, h = r.uint(), r.int(), r.int()
            if flags & 1:                 # current
                o.width, o.height = w, h
        elif opcode == 2:                 # done
            self.on_outputs()
        elif opcode == 4:                 # name (v4)
            o.name = r.string() or ""

    def _bind(self, name, interface, version):
        oid = self._new_id(interface)
        self._send(message(self.registry, 0, enc_uint(name) + enc_string(interface) +
                           enc_uint(version) + enc_uint(oid)))
        return oid

    def _handle_event(self, t, opcode, r):
        p = t._pending
        if opcode == 0:
            p["title"] = r.string() or ""
        elif opcode == 1:
            p["app_id"] = r.string() or ""
        elif opcode == 2:
            t.outputs.add(r.uint())
        elif opcode == 3:
            t.outputs.discard(r.uint())
        elif opcode == 4:
            raw = r.array()
            p["states"] = {struct.unpack_from("<I", raw, i)[0] for i in range(0, len(raw) - len(raw) % 4, 4)}
        elif opcode == 5:                 # done
            for k, v in p.items():
                setattr(t, k, v)
            p.clear()
            t.ready = True
            self.on_changed(t)
        elif opcode == 6:                 # closed
            self.toplevels.pop(t.id, None)
            self._send(message(t.id, _DESTROY))
            self.flush()
            if t.ready:
                self.on_closed(t)
        elif opcode == 7:
            t.parent = r.uint()


def main():
    try:
        c = ForeignToplevelClient()
    except OSError as e:
        print(json.dumps({"event": "error", "message": str(e)}), flush=True)
        return 1
    import select
    c.on_ready = lambda ok: print(json.dumps({"event": "ready", "supported": ok}), flush=True)
    c.on_changed = lambda t: print(json.dumps({"event": "changed", "protocol": c.protocol, **t.as_dict(),
                                               "outputs": sorted(c.output_names(t)) or None,
                                               "geometry": t.geometry}), flush=True)
    c.on_closed = lambda t: print(json.dumps({"event": "closed", "id": t.id}), flush=True)
    c.on_finished = lambda: print(json.dumps({"event": "finished"}), flush=True)
    while not c.closed:
        select.select([c], [], [])
        if not c.dispatch():
            break
    return 0


if __name__ == "__main__":
    sys.exit(main())
