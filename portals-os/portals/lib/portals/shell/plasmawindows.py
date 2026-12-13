"""The window list on KWin: org_kde_plasma_window_management (+ the
org_kde_plasma_window objects), from plasma-wayland-protocols'
plasma-window-management.xml, in the same plain-Python style as toplevels.py
(which owns the connection and hands the events of these interfaces here).

Used when the compositor advertises org_kde_plasma_window_management and not
zwlr_foreign_toplevel_manager_v1. Version 16 is bound at most: newer ones
only add events this client has no use for (client_geometry, mapped,
resource_class) or replace the stacking order events.

Windows: the manager announces each one (window_with_uuid since version 13,
else window with an internal id), the client asks for an object
(get_window_by_uuid / get_window) and gets its title, app id, state flags,
themed icon name, geometry and parent, then initial_state; after that every
change comes as its own event. unmapped = the window is gone (the client
destroys the object). Requests: set_state(flags, state) for activate /
minimize / maximize, close, and show_desktop on the manager.

KWin hands this interface only to trusted clients: either the session sets
KWIN_WAYLAND_NO_PERMISSION_CHECKS=1, or a .desktop file whose Exec is the
shell's executable lists it in X-KDE-Wayland-Interfaces (see app.py).
"""
from .toplevels import (STATE_ACTIVATED, STATE_FULLSCREEN, STATE_MAXIMIZED, STATE_MINIMIZED, Toplevel, enc_string,
                        enc_uint, message)

MANAGER = "org_kde_plasma_window_management"
WINDOW = "org_kde_plasma_window"
MAX_VERSION = 16

# org_kde_plasma_window_management.state
ACTIVE, MINIMIZED, MAXIMIZED, FULLSCREEN = 0x1, 0x2, 0x4, 0x8
KEEP_ABOVE, KEEP_BELOW, ON_ALL_DESKTOPS, DEMANDS_ATTENTION = 0x10, 0x20, 0x40, 0x80
CLOSEABLE, MINIMIZABLE, MAXIMIZABLE, FULLSCREENABLE = 0x100, 0x200, 0x400, 0x800
SKIP_TASKBAR = 0x1000

# manager requests / events
_M_SHOW_DESKTOP, _M_GET_WINDOW, _M_GET_WINDOW_BY_UUID = 0, 1, 2
_E_SHOW_DESKTOP_CHANGED, _E_WINDOW, _E_STACKING, _E_STACKING_UUID, _E_WINDOW_WITH_UUID = 0, 1, 2, 3, 4
# window requests
_W_SET_STATE, _W_CLOSE, _W_DESTROY = 0, 4, 7

_FLAG_STATES = ((ACTIVE, STATE_ACTIVATED), (MINIMIZED, STATE_MINIMIZED), (MAXIMIZED, STATE_MAXIMIZED),
                (FULLSCREEN, STATE_FULLSCREEN))


def states_from_flags(flags):
    return {s for f, s in _FLAG_STATES if flags & f}


class PlasmaWindowProtocol:
    def __init__(self, client):
        self.c = client
        self.version = client.manager_version
        self.showing_desktop = False
        self.flags = {}                  # window object id -> raw state flags

    # ---- requests
    def _req(self, t, opcode, payload=b""):
        tid = t.id if isinstance(t, Toplevel) else int(t)
        if tid in self.c.toplevels:
            self.c._send(message(tid, opcode, payload))
            self.c.flush()

    def _set_state(self, t, flag, on):
        self._req(t, _W_SET_STATE, enc_uint(flag) + enc_uint(flag if on else 0))

    def activate(self, t):
        self._set_state(t, ACTIVE, True)

    def set_minimized(self, t, minimized=True):
        self._set_state(t, MINIMIZED, minimized)

    def set_maximized(self, t, maximized=True):
        self._set_state(t, MAXIMIZED, maximized)

    def close(self, t):
        self._req(t, _W_CLOSE)

    def show_desktop(self, show):
        self.c._send(message(self.c.manager, _M_SHOW_DESKTOP, enc_uint(1 if show else 0)))
        self.c.flush()
        return True

    # ---- events
    def event(self, iface, obj, opcode, r):
        if iface == MANAGER:
            self._manager_event(opcode, r)
        else:
            t = self.c.toplevels.get(obj)
            if t is not None:
                self._window_event(t, opcode, r)

    def _new_window(self, opcode, payload, uuid=""):
        oid = self.c._new_id(WINDOW)
        t = Toplevel(oid)
        t.uuid = uuid
        self.c.toplevels[oid] = t
        self.c._send(message(self.c.manager, opcode, enc_uint(oid) + payload))
        self.c.flush()

    def _manager_event(self, opcode, r):
        if opcode == _E_SHOW_DESKTOP_CHANGED:
            self.showing_desktop = bool(r.uint())
        elif opcode == _E_WINDOW:
            internal = r.uint()
            if self.version < 13:             # else window_with_uuid follows
                self._new_window(_M_GET_WINDOW, enc_uint(internal))
        elif opcode == _E_WINDOW_WITH_UUID:
            r.uint()
            uuid = r.string() or ""
            if not any(t.uuid == uuid for t in self.c.toplevels.values()):
                self._new_window(_M_GET_WINDOW_BY_UUID, enc_string(uuid), uuid)
        # stacking order events: not used

    def _changed(self, t):
        if t.ready:
            self.c.on_changed(t)

    def _window_event(self, t, opcode, r):
        if opcode == 0:                        # title_changed
            t.title = r.string() or ""
        elif opcode == 1:                      # app_id_changed
            t.app_id = r.string() or ""
        elif opcode == 2:                      # state_changed
            flags = r.uint()
            self.flags[t.id] = flags
            t.states = states_from_flags(flags)
            t.attention = bool(flags & DEMANDS_ATTENTION)
            t.skip_taskbar = bool(flags & SKIP_TASKBAR)
        elif opcode == 4:                      # themed_icon_name_changed
            t.icon = r.string() or ""
        elif opcode == 5:                      # unmapped
            self.c.toplevels.pop(t.id, None)
            self.flags.pop(t.id, None)
            if self.version >= 4:
                self.c._send(message(t.id, _W_DESTROY))
                self.c.flush()
            if t.ready:
                self.c.on_closed(t)
            return
        elif opcode == 6:                      # initial_state
            t.ready = True
        elif opcode == 7:                      # parent_window(object or 0)
            t.parent = r.uint()
        elif opcode == 8:                      # geometry(x, y, width, height)
            x, y = r.int(), r.int()
            w, h = r.uint(), r.uint()
            t.geometry = (x, y, w, h)
        elif opcode == 10:                     # pid_changed
            t.pid = r.uint()
        else:
            return                             # virtual desktops, activities, icon data, menus...
        if self.version < 4 and opcode in (0, 1):
            t.ready = True                     # no initial_state before version 4
        self._changed(t)

