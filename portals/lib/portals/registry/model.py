"""The registry of one capsule as Windows programs see it, plus the things the
Registry Editor and Portals Apps need around it:

* CapsuleRegistry: HKEY_LOCAL_MACHINE (system.reg), HKEY_CURRENT_USER
  (user.reg), HKEY_USERS (.Default = userdef.reg, <SID> = user.reg) and
  HKEY_CLASSES_ROOT (HKCU\\Software\\Classes over HKLM\\Software\\Classes).
* Safe saving: every change is journalled; saving re-reads the file if Wine
  rewrote it meanwhile and replays the journal, keeps a .bak copy and replaces
  the file atomically.
* wineserver_running(): is a wineserver using this capsule right now?
* export_reg() / import_reg(): Windows .reg files (REGEDIT4 and
  "Windows Registry Editor Version 5.00"), ported from Wine's
  programs/regedit/regproc.c.
* find(): search key names, value names and string data.
* uninstall_entries() / program_info(): the Uninstall keys, for Portals Apps.
"""
import datetime
import fcntl
import json
import os
import re
import struct
import subprocess
import time

from . import parser as P
from .parser import (REG_BINARY, REG_DWORD, REG_EXPAND_SZ, REG_MULTI_SZ,
                     REG_SZ, RegFile, RegFormatError, norm_path)

HKCR = "HKEY_CLASSES_ROOT"
HKCU = "HKEY_CURRENT_USER"
HKLM = "HKEY_LOCAL_MACHINE"
HKU = "HKEY_USERS"
ROOTS = [HKCR, HKCU, HKLM, HKU]
ALIASES = {"HKCR": HKCR, "HKCU": HKCU, "HKLM": HKLM, "HKU": HKU}
CLASSES = ("Software", "Classes")
DEFAULT_SID = "S-1-5-21-0-0-0-1000"
HIVE_FILES = {"system": "system.reg", "user": "user.reg", "userdef": "userdef.reg"}


class ReadOnlyError(PermissionError):
    pass


def split_full(full):
    """'HKLM\\Software\\Wine' -> ('HKEY_LOCAL_MACHINE', ('Software', 'Wine'))."""
    parts = [p for p in full.replace("/", "\\").split("\\") if p]
    if parts and parts[0].lower() == "computer":
        parts = parts[1:]
    if not parts:
        raise KeyError("empty key path")
    head = parts[0].upper()
    root = ALIASES.get(head, head)
    if root not in ROOTS:
        raise KeyError(f"unknown root key {parts[0]}")
    return root, tuple(parts[1:])


def join_full(root, path):
    return "\\".join((root,) + tuple(path))


# --------------------------------------------------------------------- hive ---

def _file_stamp(path):
    try:
        st = os.stat(path)
        return (st.st_mtime_ns, st.st_size, st.st_ino)
    except OSError:
        return None


class Hive:
    """One registry file with a journal of the changes made to it."""

    def __init__(self, path, kind):
        self.path = path
        self.kind = kind
        self.ops = []
        self.load()

    def load(self):
        self.reg = RegFile.load(self.path)
        self.stamp = _file_stamp(self.path)

    @property
    def dirty(self):
        return bool(self.ops)

    def changed_on_disk(self):
        return _file_stamp(self.path) != self.stamp

    def apply(self, op, *args):
        res = getattr(self.reg, op)(*args)
        if res is not False:
            self.ops.append((op, args))
        return res

    def discard(self):
        self.ops = []
        self.load()

    def save(self):
        """Write the changes. If the file changed on disk (Wine saved it), the
        changes are replayed on top of the new contents first."""
        if not self.ops:
            return False
        if self.changed_on_disk():
            fresh = RegFile.load(self.path)
            for op, args in self.ops:
                try:
                    getattr(fresh, op)(*args)
                except (KeyError, FileExistsError, ValueError):
                    pass
            self.reg = fresh
        P.atomic_write(self.path, self.reg.to_bytes(), backup=True)
        self.ops = []
        self.stamp = _file_stamp(self.path)
        return True


# ------------------------------------------------------------ the registry ---

class CapsuleRegistry:
    def __init__(self, cap_path, name="", title=""):
        self.cap_path = cap_path
        self.name = name or os.path.basename(cap_path.rstrip("/"))
        self.title = title or self.name
        self.read_only = False
        self._hives = {}

    def hive(self, kind):
        if kind not in self._hives:
            path = os.path.join(self.cap_path, HIVE_FILES[kind])
            try:
                self._hives[kind] = Hive(path, kind)
            except (OSError, RegFormatError):
                self._hives[kind] = None
        return self._hives[kind]

    def available(self):
        return self.hive("system") is not None or self.hive("user") is not None

    def hives(self):
        return [h for h in (self._hives.get(k) for k in HIVE_FILES) if h is not None]

    def dirty_hives(self):
        return [h for h in self.hives() if h.dirty]

    @property
    def user_sid(self):
        h = self.hive("user")
        if h is not None:
            base = h.reg.base.strip("\\").split("\\")
            if len(base) >= 2 and base[0].lower() == "user":
                return base[-1]
        return DEFAULT_SID

    def roots(self):
        out = []
        if self.hive("system") is not None:
            out.append(HKCR)
        if self.hive("user") is not None:
            out.append(HKCU)
        if self.hive("system") is not None:
            out.append(HKLM)
        if self.hive("user") is not None or self.hive("userdef") is not None:
            out.append(HKU)
        return out

    # layers: list of (hive, path) a key is read from, highest priority first
    def layers(self, root, path):
        path = norm_path(path)
        if root == HKLM:
            h = self.hive("system")
            return [(h, path)] if h else []
        if root == HKCU:
            h = self.hive("user")
            return [(h, path)] if h else []
        if root == HKCR:
            return [(h, CLASSES + path) for h in (self.hive("user"), self.hive("system")) if h]
        if root == HKU:
            if not path:
                return []
            if path[0].lower() == ".default":
                h = self.hive("userdef")
                return [(h, path[1:])] if h else []
            if path[0].lower() == self.user_sid.lower():
                h = self.hive("user")
                return [(h, path[1:])] if h else []
            return []
        raise KeyError(root)

    def _resolve(self, full_or_root, path=None):
        if path is None:
            return split_full(full_or_root)
        return full_or_root, norm_path(path)

    def has_key(self, root, path=None):
        root, path = self._resolve(root, path)
        if not path:
            return root in self.roots()
        if root == HKU and len(path) == 1:
            return path[0].lower() in (".default", self.user_sid.lower()) and bool(
                self.layers(root, path))
        return any(h.reg.has_key(p) for h, p in self.layers(root, path))

    def subkeys(self, root, path=None):
        root, path = self._resolve(root, path)
        if root == HKU and not path:
            out = []
            if self.hive("userdef"):
                out.append(".DEFAULT")
            if self.hive("user"):
                out.append(self.user_sid)
            return out
        seen = {}
        for h, p in self.layers(root, path):
            for k in h.reg.subkeys(p):
                seen.setdefault(k.lower(), k)
        return [seen[k] for k in sorted(seen)]

    def has_subkeys(self, root, path=None):
        root, path = self._resolve(root, path)
        if root == HKU and not path:
            return True
        return any(h.reg._children.get(P._order(p)) for h, p in self.layers(root, path))

    def values(self, root, path=None):
        root, path = self._resolve(root, path)
        merged = {}
        order = []
        for h, p in self.layers(root, path):
            for v in h.reg.values(p):
                if v.name.lower() not in merged:
                    merged[v.name.lower()] = v
                    order.append(v.name.lower())
        return [merged[k] for k in sorted(order)]

    def get(self, root, path, name=""):
        for v in self.values(root, path):
            if v.name.lower() == name.lower():
                return v
        return None

    def key_time(self, root, path=None):
        root, path = self._resolve(root, path)
        for h, p in self.layers(root, path):
            t = h.reg.key_time(p)
            if t:
                return t
        return None

    def display_path(self, root, path):
        """The key path with the spelling stored in the file."""
        path = norm_path(path)
        for h, p in self.layers(root, path):
            if h.reg.has_key(p):
                off = len(p) - len(path)
                name = h.reg.key_name(p)
                return name[off:] if off >= 0 else path[:-off] + name
        return path

    # -------------------------------------------------------------- writes ---

    def _target(self, root, path, for_create=False):
        if self.read_only:
            raise ReadOnlyError("the Registry Editor is in read-only mode")
        layers = self.layers(root, path)
        if not layers:
            raise KeyError(join_full(root, path))
        if root == HKCR and len(layers) > 1:
            user, system = layers[0], layers[1]
            if user[0].reg.has_key(user[1]):
                return user
            if for_create and path and user[0].reg.has_key(user[1][:-1]) and \
                    not system[0].reg.has_key(system[1][:-1]):
                return user
            return system
        return layers[0]

    def set_value(self, root, path, name, vtype, data):
        root, path = norm_root(root), norm_path(path)
        if not path and root in (HKU,):
            raise KeyError("cannot set values here")
        h, p = self._target(root, path)
        return h.apply("set_value", p, name, vtype, bytes(data))

    def delete_value(self, root, path, name):
        h, p = self._target(norm_root(root), norm_path(path))
        return h.apply("delete_value", p, name)

    def rename_value(self, root, path, old, new):
        h, p = self._target(norm_root(root), norm_path(path))
        return h.apply("rename_value", p, old, new)

    def create_key(self, root, path):
        root, path = norm_root(root), norm_path(path)
        if not path or (root == HKU and len(path) == 1):
            raise KeyError("cannot create a key here")
        h, p = self._target(root, path, for_create=True)
        return h.apply("create_key", p)

    def delete_key(self, root, path):
        root, path = norm_root(root), norm_path(path)
        if not path or (root == HKU and len(path) == 1):
            raise KeyError("cannot delete a root key")
        self._target(root, path)   # read-only check
        done = False
        for h, p in self.layers(root, path):
            if h.reg.has_key(p):
                done = h.apply("delete_key", p) or done
        return done

    def rename_key(self, root, path, new_name):
        root, path = norm_root(root), norm_path(path)
        if not path or (root == HKU and len(path) == 1):
            raise KeyError("cannot rename a root key")
        h, p = self._target(root, path)
        if not h.reg.has_key(p):
            raise KeyError(join_full(root, path))
        h.apply("rename_key", p, new_name)
        return path[:-1] + (new_name,)

    def discard(self):
        for h in self.hives():
            if h.dirty:
                h.discard()

    def reload(self):
        self._hives = {}


def norm_root(root):
    r = ALIASES.get(root.upper(), root.upper())
    if r not in ROOTS:
        raise KeyError(root)
    return r


# ------------------------------------------------------- running programs ---

STOP_COMMAND = ["portals", "run", "--capsule", "{name}", "wineserver", "-k"]


def server_dir(prefix):
    """Where wineserver keeps its socket and lock for this prefix
    (server/request.c create_server_dir(): /tmp/.wine-UID/server-DEV-INODE)."""
    st = os.stat(prefix)
    return "/tmp/.wine-%u/server-%x-%x" % (os.getuid(), st.st_dev, st.st_ino)


_FLOCK = "hhqqi4x"   # struct flock on 64-bit Linux: type, whence, start, len, pid


def lock_owner(prefix):
    """PID of the wineserver holding the prefix's lock (fcntl F_GETLK, which
    only asks and never takes the lock), 0 if none, None if unknown."""
    try:
        lock = os.path.join(server_dir(prefix), "lock")
        fd = os.open(lock, os.O_RDONLY)
    except FileNotFoundError:
        return 0
    except OSError:
        return None
    try:
        req = struct.pack(_FLOCK, fcntl.F_WRLCK, os.SEEK_SET, 0, 1, 0)
        res = fcntl.fcntl(fd, fcntl.F_GETLK, req)
        l_type, _w, _s, _l, pid = struct.unpack(_FLOCK, res)
        return 0 if l_type == fcntl.F_UNLCK else (pid or -1)
    except (OSError, struct.error):
        return None
    finally:
        os.close(fd)


def prefix_processes(prefix, proc="/proc"):
    """PIDs of processes using this prefix: anything with WINEPREFIX=prefix in
    its environment, or a wineserver whose working folder is the server dir."""
    want = os.path.realpath(prefix)
    try:
        sdir = server_dir(prefix)
    except OSError:
        sdir = None
    me = os.getpid()
    out = []
    try:
        pids = [p for p in os.listdir(proc) if p.isdigit()]
    except OSError:
        return out
    for pid in pids:
        if int(pid) == me:
            continue
        base = os.path.join(proc, pid)
        try:
            with open(os.path.join(base, "environ"), "rb") as f:
                env = f.read().split(b"\0")
        except OSError:
            env = []
        hit = False
        for item in env:
            if item.startswith(b"WINEPREFIX="):
                val = item[11:].decode("utf-8", "replace").rstrip("/")
                if val and os.path.realpath(val) == want:
                    hit = True
                break
        if not hit and sdir:
            try:
                with open(os.path.join(base, "comm")) as f:
                    comm = f.read().strip()
                if comm.startswith("wineserver") and os.readlink(os.path.join(base, "cwd")) == sdir:
                    hit = True
            except OSError:
                pass
        if hit:
            out.append(int(pid))
    return sorted(out)


def wineserver_running(prefix):
    """PIDs keeping this capsule's registry open (empty list = safe to save)."""
    pids = set()
    owner = lock_owner(prefix)
    if owner:
        pids.add(owner)
    pids.update(prefix_processes(prefix))
    return sorted(pids)


def stop_command(name, cap_path=None):
    """Command that stops the capsule's wineserver (and so its programs).

    Uses the capsule's own runtime wineserver when it can be found; otherwise
    `portals run --capsule NAME wineserver -k`."""
    if cap_path:
        try:
            with open(os.path.join(cap_path, "capsule.json")) as f:
                bundle = json.load(f).get("bundle", "")
            from .. import run as _run
            server = os.path.join(_run.RUNTIMES, bundle, "bin", "wineserver")
            if bundle and os.path.exists(server):
                return [server, "-k"], {"WINEPREFIX": cap_path}
        except (OSError, ValueError, ImportError):
            pass
    return [a.replace("{name}", name) for a in STOP_COMMAND], {}


def stop_wineserver(name, cap_path, timeout=15.0):
    """Close the capsule's programs; True once nothing uses the prefix."""
    cmd, extra = stop_command(name, cap_path)
    env = dict(os.environ, **extra)
    try:
        subprocess.run(cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       timeout=timeout)
    except (OSError, subprocess.SubprocessError):
        pass
    end = time.time() + timeout
    while time.time() < end:
        if not wineserver_running(cap_path):
            return True
        time.sleep(0.2)
    return not wineserver_running(cap_path)


# ---------------------------------------------------------- .reg export ---

REGEDIT4 = "REGEDIT4"
REGEDIT5 = "Windows Registry Editor Version 5.00"
MAX_HEX_CHARS = 77


def _reg_escape(s):
    """REGPROC_escape_string(): stops at the first NUL."""
    s = s.split("\0", 1)[0]
    return (s.replace("\\", "\\\\").replace('"', '\\"').replace("\r", "\\r")
            .replace("\n", "\\n"))


def export_value(name, vtype, data, unicode=True):
    """export_data() from regproc.c; returns the line(s) without the final CRLF."""
    if name:
        head = '"' + _reg_escape(name) + '"='
    else:
        head = "@="
    line_len = len(head)
    if vtype == REG_SZ:
        n = len(data) // 2 - 1 if data else 0
        s = P._utf16(data)[:max(n, 0)]
        return head + '"' + _reg_escape(s) + '"'
    if vtype == REG_DWORD and len(data) == 4:
        return head + "dword:%08x" % struct.unpack("<I", data)[0]
    tag = "hex:" if vtype == REG_BINARY else "hex(%x):" % vtype
    line_len += len(tag)
    out = [head, tag]
    if not unicode and vtype in (REG_EXPAND_SZ, REG_MULTI_SZ):
        data = P._utf16(data).encode("cp1252", "replace")
    size = len(data)
    for i, b in enumerate(data):
        out.append("%02x" % b)
        if i == size - 1:
            break
        out.append(",")
        line_len += 3
        if line_len >= MAX_HEX_CHARS:
            out.append("\\\r\n  ")
            line_len = 2
    return "".join(out)


def export_reg(reg, full, unicode=True):
    """Export a key and everything under it as a Windows .reg file (bytes)."""
    root, path = split_full(full)
    if not reg.has_key(root, path):
        raise KeyError(full)
    path = reg.display_path(root, path)
    out = [(REGEDIT5 if unicode else REGEDIT4) + "\r\n"]

    def walk(p):
        out.append("\r\n[" + join_full(root, p) + "]\r\n")
        for v in reg.values(root, p):
            out.append(export_value(v.name, v.type, v.data, unicode) + "\r\n")
        for k in reg.subkeys(root, p):
            walk(p + (k,))

    walk(path)
    out.append("\r\n")
    text = "".join(out)
    if unicode:
        return b"\xff\xfe" + text.encode("utf-16-le", "surrogatepass")
    return text.encode("cp1252", "replace")


# ---------------------------------------------------------- .reg import ---

def _reg_unescape(s, pos):
    """REGPROC_unescape_string(): returns (string, rest) or None."""
    out = []
    i = pos
    while i < len(s):
        c = s[i]
        if c == "\\":
            i += 1
            if i >= len(s):
                return None
            e = s[i]
            if e == "n":
                out.append("\n")
            elif e == "r":
                out.append("\r")
            elif e == "0":
                return None
            else:
                out.append(e)
        elif c == '"':
            return "".join(out), s[i + 1:]
        else:
            out.append(c)
        i += 1
    return None


def decode_reg_text(data):
    """Bytes of a .reg file -> (text, unicode?)."""
    if data[:2] == b"\xff\xfe":
        return data[2:].decode("utf-16-le", "replace"), True
    if data[:3] == b"\xef\xbb\xbf":
        return data[3:].decode("utf-8", "replace"), True
    try:
        return data.decode("utf-8"), not data.lstrip().startswith(b"REGEDIT4")
    except UnicodeDecodeError:
        return data.decode("cp1252", "replace"), False


def parse_reg(data):
    """Parse a Windows .reg file into operations:
    ("key", full) ("delkey", full) ("set", full, name, type, bytes) ("delval", full, name)."""
    text, unicode = decode_reg_text(data) if isinstance(data, bytes) else (data, True)
    lines = re.split(r"\r\n|\n|\r", text)
    head = lines[0].strip(" \t") if lines else ""
    if head == REGEDIT4:
        unicode = False
    elif head == REGEDIT5:
        unicode = True
    else:
        raise ValueError("not a registry file (it must start with REGEDIT4 or "
                         "'Windows Registry Editor Version 5.00')")
    ops = []
    key = None
    i = 1
    while i < len(lines):
        line = lines[i]
        i += 1
        p = line.lstrip(" \t")
        if not p or p[0] in ";#":
            continue
        if p[0] == "[":
            end = p.rfind("]")
            if end < 0:
                key = None
                continue
            name = p[1:end]
            if name.startswith("-"):
                ops.append(("delkey", name[1:]))
                key = None
            else:
                key = name
                ops.append(("key", name))
            continue
        if key is None or p[0] not in '@"':
            continue
        if p[0] == "@":
            vname, rest = "", p[1:]
        else:
            r = _reg_unescape(p, 1)
            if r is None:
                continue
            vname, rest = r
        rest = rest.lstrip(" \t")
        if not rest.startswith("="):
            continue
        rest = rest[1:].strip(" \t")
        if rest.startswith("-"):
            ops.append(("delval", key, vname))
            continue
        if rest.startswith('"'):
            r = _reg_unescape(rest, 1)
            if r is None or (r[1].strip(" \t") and not r[1].strip(" \t").startswith(";")):
                continue
            ops.append(("set", key, vname, REG_SZ, P.string_bytes(r[0])))
            continue
        if rest.startswith("dword:"):
            m = re.fullmatch(r"[ \t]*([0-9a-fA-F]{1,8})[ \t]*(;.*)?", rest[6:])
            if m:
                ops.append(("set", key, vname, REG_DWORD,
                            struct.pack("<I", int(m.group(1), 16))))
            continue
        if rest.startswith("hex:"):
            vtype, rest = REG_BINARY, rest[4:]
        elif rest.startswith("hex("):
            m = re.match(r"hex\(([0-9a-fA-F]+)\):", rest)
            if not m:
                continue
            vtype, rest = int(m.group(1), 16), rest[m.end():]
        else:
            continue
        buf = bytearray()
        ok = True
        while True:
            body = rest.split(";", 1)[0].strip(" \t")
            cont = body.endswith("\\")
            if cont:
                body = body[:-1]
            for tok in [t.strip(" \t") for t in body.split(",")]:
                if not tok:
                    continue
                if not re.fullmatch(r"[0-9a-fA-F]{1,2}", tok):
                    ok = False
                    break
                buf.append(int(tok, 16))
            if not ok or not cont:
                break
            # skip blank/comment lines, then continue with the next hex line
            while i < len(lines) and (not lines[i].strip(" \t") or
                                      lines[i].strip(" \t").startswith(";")):
                i += 1
            if i >= len(lines):
                break
            rest = lines[i].strip(" \t")
            i += 1
        if not ok:
            continue
        data = bytes(buf)
        if vtype in (REG_SZ, REG_EXPAND_SZ, REG_MULTI_SZ) and data:
            # prepare_hex_string_data(): REGEDIT4 strings are ANSI bytes
            if unicode:
                if len(data) % 2:
                    data += b"\0"
                if data[-2:] != b"\0\0":
                    data += b"\0\0"
            else:
                if data[-1:] != b"\0":
                    data += b"\0"
                data = data.decode("cp1252", "replace").encode("utf-16-le")
        ops.append(("set", key, vname, vtype, data))
    return ops


def import_reg(reg, data):
    """Apply a .reg file to a CapsuleRegistry. Returns (changes, errors)."""
    changes, errors = 0, []
    for op in parse_reg(data):
        try:
            root, path = split_full(op[1])
            if op[0] == "key":
                if not reg.has_key(root, path):
                    reg.create_key(root, path)
                    changes += 1
            elif op[0] == "delkey":
                if reg.has_key(root, path) and path:
                    reg.delete_key(root, path)
                    changes += 1
            elif op[0] == "set":
                if not reg.has_key(root, path):
                    reg.create_key(root, path)
                if reg.set_value(root, path, op[2], op[3], op[4]) is not False:
                    changes += 1
            elif op[0] == "delval":
                if reg.delete_value(root, path, op[2]):
                    changes += 1
        except ReadOnlyError:
            raise
        except (KeyError, ValueError, FileExistsError) as e:
            errors.append(f"{op[1]}: {e}")
    return changes, errors


# ------------------------------------------------------------------- find ---

FIND_ROOTS = [HKCU, HKLM, HKU]


def find(reg, text, start=None, keys=True, values=True, data=True, whole=False):
    """Yield (root, path, value_name or None) for each match, depth first,
    starting after `start` (root, path) when given. Like regedit, HKCR is not
    searched twice (it is part of HKLM/HKCU)."""
    needle = text.casefold()

    def hit(s):
        s = s.casefold()
        return s == needle if whole else needle in s

    started = start is None
    start_key = None
    if start is not None:
        if start[0] in FIND_ROOTS:
            start_key = (start[0], P._order(norm_path(start[1])))
        else:
            started = True

    def walk(root, path):
        nonlocal started
        if not started:
            if (root, P._order(path)) == start_key:
                started = True          # search starts after the selected key
        elif keys and path and hit(path[-1]):
            yield root, path, None
        if started:
            for v in reg.values(root, path):
                if values and v.name and hit(v.name):
                    yield root, path, v.name
                elif data and v.type in (REG_SZ, REG_EXPAND_SZ, REG_MULTI_SZ):
                    val = v.value
                    items = val if isinstance(val, list) else [val]
                    if any(hit(x) for x in items):
                        yield root, path, v.name
        subs = reg.subkeys(root, path)
        if root == HKU and not path:
            subs = [k for k in subs if k.lower() == ".default"]   # <SID> is HKCU
        for k in subs:
            yield from walk(root, path + (k,))

    for r in FIND_ROOTS:
        if r in reg.roots():
            yield from walk(r, ())


# --------------------------------------------------------------- uninstall ---

UNINSTALL_KEYS = [
    ("system", HKLM, ("Software", "Microsoft", "Windows", "CurrentVersion", "Uninstall")),
    ("system", HKLM, ("Software", "Wow6432Node", "Microsoft", "Windows", "CurrentVersion",
                      "Uninstall")),
    ("user", HKCU, ("Software", "Microsoft", "Windows", "CurrentVersion", "Uninstall")),
]
WINE_PUBLISHERS = {"wine", "the wine project", "winehq", "codeweavers"}
WINE_NAMES = ("wine mono", "wine gecko")


def _scan(path, needle):
    """Parse only the sections whose name contains needle (fast for big files)."""
    with open(path, "rb") as f:
        text = f.read().decode("utf-8", "surrogateescape")
    lines = P.split_lines(text)
    if not lines or lines[0].rstrip("\r\n") != P.HEADER:
        raise RegFormatError(path)
    out = []
    i, n = 0, len(lines)
    while i < n:
        if lines[i].startswith("[") and needle in lines[i].lower():
            j = i + 1
            while j < n and not lines[j].startswith("["):
                j += 1
            out.append(P._parse_section(lines[i:j]))
            i = j
        else:
            i += 1
    return out


def parse_install_date(s):
    s = (s or "").strip()
    for fmt in ("%Y%m%d", "%Y-%m-%d", "%m/%d/%Y", "%d.%m.%Y", "%Y/%m/%d"):
        try:
            return datetime.datetime.strptime(s, fmt).date().isoformat()
        except ValueError:
            pass
    return ""


def uninstall_entries(cap_path):
    """Programs listed in the capsule's Uninstall keys (like Programs and Features)."""
    entries = []
    for kind, root, base in UNINSTALL_KEYS:
        f = os.path.join(cap_path, HIVE_FILES[kind])
        if not os.path.exists(f):
            continue
        try:
            sections = _scan(f, "\\\\uninstall\\\\")
        except (OSError, RegFormatError):
            continue
        low = P._order(base)
        for sec in sections:
            if sec.path is None or len(sec.path) != len(base) + 1 or \
                    P._order(sec.path[:len(base)]) != low:
                continue
            vals = {v.name.lower(): v.value for v in sec.values}

            def s(name):
                v = vals.get(name.lower())
                return v if isinstance(v, str) else ""

            def dw(name):
                v = vals.get(name.lower())
                return v if isinstance(v, int) else None

            name = s("DisplayName")
            if not name or dw("SystemComponent") == 1 or s("ParentKeyName"):
                continue
            size_kb = dw("EstimatedSize")
            publisher = s("Publisher")
            entries.append({
                "key": sec.path[-1],
                "registry_path": join_full(root, sec.path),
                "display_name": name,
                "publisher": publisher,
                "version": s("DisplayVersion"),
                "size_bytes": size_kb * 1024 if size_kb else None,
                "install_date": parse_install_date(s("InstallDate")),
                "icon": s("DisplayIcon"),
                "uninstall_string": s("UninstallString"),
                "quiet_uninstall_string": s("QuietUninstallString"),
                "modify_path": "" if dw("NoModify") == 1 else s("ModifyPath"),
                "install_location": s("InstallLocation"),
                "wow64": "wow6432node" in low,
                "is_wine": publisher.lower() in WINE_PUBLISHERS or
                name.lower().startswith(WINE_NAMES),
            })
    return entries


def program_info(cap_path, titles=()):
    """The Uninstall entry that best describes the capsule's program ({} if none)."""
    try:
        entries = [e for e in uninstall_entries(cap_path) if not e["is_wine"]]
    except OSError:
        return {}
    if not entries:
        return {}
    tl = [t.casefold() for t in titles if t]

    def score(e):
        n = e["display_name"].casefold()
        match = any(t in n or n in t for t in tl)
        return (match, bool(e["uninstall_string"]), e["size_bytes"] or 0)

    best = max(entries, key=score)
    return dict(best, others=[e for e in entries if e is not best])


# ------------------------------------------------------- windows commands ---

def windows_to_unix(cap_path, winpath):
    """C:\\Program Files\\x.exe -> <capsule>/drive_c/Program Files/x.exe."""
    p = (winpath or "").strip().strip('"')
    m = re.match(r"^([A-Za-z]):[\\/]?(.*)$", p)
    if not m:
        return ""
    drive, rest = m.group(1).lower(), m.group(2).replace("\\", "/")
    dev = os.path.join(cap_path, "dosdevices", drive + ":")
    if os.path.exists(dev):
        base = os.path.realpath(dev)
    elif drive == "c":
        base = os.path.join(cap_path, "drive_c")
    elif drive == "z":
        base = "/"
    else:
        return ""
    return os.path.join(base, rest)


def _exists_ci(path):
    """os.path.exists ignoring letter case (Windows paths in a Wine prefix)."""
    if os.path.exists(path):
        return True
    parts = path.split("/")
    cur = "/" if path.startswith("/") else "."
    for part in parts:
        if not part:
            continue
        try:
            names = {n.lower(): n for n in os.listdir(cur)}
        except OSError:
            return False
        if part.lower() not in names:
            return False
        cur = os.path.join(cur, names[part.lower()])
    return True


def windows_args(s):
    """Split a Windows command-line tail (CommandLineToArgvW, simplified)."""
    args, cur, quoted, has = [], [], False, False
    i = 0
    while i < len(s):
        c = s[i]
        if c == "\\":
            j = i
            while j < len(s) and s[j] == "\\":
                j += 1
            n = j - i
            if j < len(s) and s[j] == '"':
                cur.append("\\" * (n // 2))
                if n % 2:
                    cur.append('"')
                    i = j + 1
                else:
                    i = j
                has = True
                continue
            cur.append("\\" * n)
            i = j
            has = True
            continue
        if c == '"':
            quoted = not quoted
            has = True
        elif c in " \t" and not quoted:
            if has:
                args.append("".join(cur))
                cur, has = [], False
        else:
            cur.append(c)
            has = True
        i += 1
    if has:
        args.append("".join(cur))
    return args


def split_command(cmd, cap_path=None):
    """UninstallString/ModifyPath -> [program, args...] for `portals run`.

    Unquoted program paths with spaces are resolved the way CreateProcess does:
    the shortest prefix that names an existing file in the capsule wins."""
    cmd = (cmd or "").strip()
    if not cmd:
        return []
    if cmd.startswith('"'):
        end = cmd.find('"', 1)
        if end < 0:
            return [cmd[1:]]
        return [cmd[1:end]] + windows_args(cmd[end + 1:])
    tokens = cmd.split(" ")
    if cap_path:
        for i in range(1, len(tokens) + 1):
            cand = " ".join(tokens[:i])
            for c in (cand, cand + ".exe"):
                u = windows_to_unix(cap_path, c)
                if u and _exists_ci(u) and not os.path.isdir(u):
                    return [cand] + windows_args(" ".join(tokens[i:]))
    return [tokens[0]] + windows_args(" ".join(tokens[1:]))
