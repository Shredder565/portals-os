"""Lossless reader/writer for Wine's registry files (system.reg, user.reg, userdef.reg).

The format follows Wine's own code, not guesswork:

* wine/server/registry.c  save_all_subkeys(), save_subkeys(), dump_path(),
  dump_value() for writing; load_keys(), load_key(), load_key_option(),
  load_value(), get_data_type(), parse_hex() for reading;
* wine/server/unicode.c   dump_strW() / parse_strW() for string escaping.

Summary of the format::

    WINE REGISTRY Version 2
    ;; All keys relative to \\\\Machine
    <blank>
    #arch=win64
    <blank>
    [Software\\\\Wine\\\\Drivers] 1700000000        (seconds since 1970)
    #time=1da1234567890ab                       (FILETIME, %x%08x)
    #class="..."  /  #link                      (optional key options)
    "Name"="string"                             (REG_SZ)
    "Name"=str(2):"%PATH%"                       (REG_EXPAND_SZ, type in hex)
    "Name"=str(7):"one\\0two\\0"                  (REG_MULTI_SZ)
    "Name"=dword:0000002a                       (REG_DWORD, 4 bytes)
    "Name"=hex:01,02,...                        (REG_BINARY)
    "Name"=hex(b):2a,00,00,00,00,00,00,00       (any other type, type in hex)
    @="default value"

Keys are written depth first with subkeys sorted case-insensitively; a key that
has subkeys but no values is not written (it exists implicitly). Values are
sorted case-insensitively too. Strings are UTF-16 inside Wine; characters above
127 are written as \\x escapes (\\x%04x if a hex digit follows), control
characters as C or octal escapes, and the quote characters and the backslash
are backslash-escaped. Long hex data wraps after 76 columns with "\\" and two
spaces of indent.

Untouched keys are written back exactly as they were read (same bytes, same
comments, same timestamps). Changed keys are re-rendered exactly like Wine's
dump code would render them, with a fresh timestamp (what Wine does on change).
"""
import os
import re
import struct
import time

HEADER = "WINE REGISTRY Version 2"

REG_NONE = 0
REG_SZ = 1
REG_EXPAND_SZ = 2
REG_BINARY = 3
REG_DWORD = 4
REG_DWORD_BIG_ENDIAN = 5
REG_LINK = 6
REG_MULTI_SZ = 7
REG_RESOURCE_LIST = 8
REG_FULL_RESOURCE_DESCRIPTOR = 9
REG_RESOURCE_REQUIREMENTS_LIST = 10
REG_QWORD = 11

TYPE_NAMES = {
    REG_NONE: "REG_NONE", REG_SZ: "REG_SZ", REG_EXPAND_SZ: "REG_EXPAND_SZ",
    REG_BINARY: "REG_BINARY", REG_DWORD: "REG_DWORD",
    REG_DWORD_BIG_ENDIAN: "REG_DWORD_BIG_ENDIAN", REG_LINK: "REG_LINK",
    REG_MULTI_SZ: "REG_MULTI_SZ", REG_RESOURCE_LIST: "REG_RESOURCE_LIST",
    REG_FULL_RESOURCE_DESCRIPTOR: "REG_FULL_RESOURCE_DESCRIPTOR",
    REG_RESOURCE_REQUIREMENTS_LIST: "REG_RESOURCE_REQUIREMENTS_LIST",
    REG_QWORD: "REG_QWORD",
}

TICKS_PER_SEC = 10_000_000
TICKS_1601_TO_1970 = 86400 * (369 * 365 + 89) * TICKS_PER_SEC

_WS = " \t\n\v\f\r"           # C isspace()
_HEX = "0123456789abcdefABCDEF"
_C_ESCAPES = ".......abtnvfr.............e...."   # dump_strW's table for chars < 32


class RegFormatError(ValueError):
    pass


# ------------------------------------------------------------- UTF-16 units ---

def str_to_units(s):
    b = s.encode("utf-16-le", "surrogatepass")
    return list(struct.unpack(f"<{len(b) // 2}H", b))


def units_to_str(units):
    return struct.pack(f"<{len(units)}H", *units).decode("utf-16-le", "surrogatepass")


def escape(s, specials='""'):
    """dump_strW(): escape a string the way wineserver writes it."""
    units = str_to_units(s)
    out = []
    n = len(units)
    for i, c in enumerate(units):
        nxt = units[i + 1] if i + 1 < n else None
        if c > 127:
            if nxt is not None and nxt < 128 and chr(nxt) in _HEX:
                out.append("\\x%04x" % c)
            else:
                out.append("\\x%x" % c)
        elif c < 32:
            if _C_ESCAPES[c] != ".":
                out.append("\\" + _C_ESCAPES[c])
            elif nxt is not None and 0x30 <= nxt <= 0x37:
                out.append("\\%03o" % c)
            else:
                out.append("\\%o" % c)
        else:
            ch = chr(c)
            if ch == "\\" or ch in specials:
                out.append("\\")
            out.append(ch)
    return "".join(out)


_SIMPLE = {"a": 7, "b": 8, "e": 27, "f": 12, "n": 10, "r": 13, "t": 9, "v": 11}


def unescape(text, pos, endchar):
    """parse_strW(): decode text[pos:] up to an unescaped endchar.

    Returns (string, index just after endchar) or None if endchar is missing."""
    units = []
    n = len(text)
    p = pos
    while p < n and text[p] != endchar:
        ch = text[p]
        if ch == "\\":
            p += 1
            if p >= n:
                break
            e = text[p]
            if e in _SIMPLE:
                units.append(_SIMPLE[e])
                p += 1
                continue
            if e == "x":
                p += 1
                if p < n and text[p] in _HEX:
                    v = 0
                    for _ in range(4):
                        if p < n and text[p] in _HEX:
                            v = v * 16 + int(text[p], 16)
                            p += 1
                        else:
                            break
                    units.append(v & 0xFFFF)
                else:
                    units.append(ord("x"))
                continue
            if "0" <= e <= "7":
                v = ord(e) - 48
                p += 1
                for _ in range(2):
                    if p < n and "0" <= text[p] <= "7":
                        v = v * 8 + ord(text[p]) - 48
                        p += 1
                units.append(v & 0xFFFF)
                continue
            ch = e   # unrecognised escape: the character itself
        o = ord(ch)
        p += 1
        if o < 0x80:
            units.append(o)
        elif 0xDC80 <= o <= 0xDCFF:
            pass       # undecodable byte (surrogateescape): Wine ignores invalid UTF-8
        else:
            units.extend(str_to_units(ch))
    if p >= n:
        return None
    return units_to_str(units), p + 1


# --------------------------------------------------------------- value data ---

def string_bytes(s):
    return (s + "\0").encode("utf-16-le", "surrogatepass")


def multi_bytes(items):
    return ("".join(x + "\0" for x in items) + "\0").encode("utf-16-le", "surrogatepass") \
        if items else "\0".encode("utf-16-le")


def _utf16(data):
    if len(data) % 2:
        data = data[:-1]
    return data.decode("utf-16-le", "surrogatepass")


def decode_value(vtype, data):
    """Registry bytes -> Python value (str, list of str, int or bytes)."""
    if vtype in (REG_SZ, REG_EXPAND_SZ, REG_LINK):
        return _utf16(data).split("\0", 1)[0]
    if vtype == REG_MULTI_SZ:
        items = _utf16(data).split("\0")
        while items and items[-1] == "":
            items.pop()
        return items
    if vtype == REG_DWORD and len(data) == 4:
        return struct.unpack("<I", data)[0]
    if vtype == REG_DWORD_BIG_ENDIAN and len(data) == 4:
        return struct.unpack(">I", data)[0]
    if vtype == REG_QWORD and len(data) == 8:
        return struct.unpack("<Q", data)[0]
    return bytes(data)


def encode_value(vtype, value):
    """Python value -> registry bytes."""
    if isinstance(value, (bytes, bytearray)):
        return bytes(value)
    if vtype in (REG_SZ, REG_EXPAND_SZ, REG_LINK):
        return string_bytes(str(value))
    if vtype == REG_MULTI_SZ:
        if isinstance(value, str):
            value = value.split("\n")
        return multi_bytes([str(x) for x in value])
    if vtype == REG_DWORD:
        return struct.pack("<I", int(value) & 0xFFFFFFFF)
    if vtype == REG_DWORD_BIG_ENDIAN:
        return struct.pack(">I", int(value) & 0xFFFFFFFF)
    if vtype == REG_QWORD:
        return struct.pack("<Q", int(value) & 0xFFFFFFFFFFFFFFFF)
    raise TypeError(f"cannot encode {value!r} as type {vtype}")


def format_data(vtype, data):
    """Text for the Data column, like Windows regedit."""
    v = decode_value(vtype, data)
    if vtype in (REG_DWORD, REG_DWORD_BIG_ENDIAN) and isinstance(v, int):
        return f"0x{v:08x} ({v})"
    if vtype == REG_QWORD and isinstance(v, int):
        return f"0x{v:016x} ({v})"
    if isinstance(v, str):
        return v
    if isinstance(v, list):
        return " ".join(v)
    if not v:
        return "(zero-length binary value)"
    return " ".join(f"{b:02x}" for b in v)


# -------------------------------------------------------------- wine values ---

def dump_value(name, vtype, data):
    """dump_value() from registry.c: one value as Wine writes it (with newline)."""
    if name:
        head = '"' + escape(name, '""') + '"='
    else:
        head = "@="
    count = len(head)
    if vtype in (REG_SZ, REG_EXPAND_SZ, REG_MULTI_SZ):
        if len(data) >= 2 and len(data) % 2 == 0 and data[-2:] == b"\0\0":
            tag = "" if vtype == REG_SZ else "str(%x):" % vtype
            return head + tag + '"' + escape(_utf16(data[:-2]), '""') + '"\n'
    elif vtype == REG_DWORD and len(data) == 4:
        return head + "dword:%08x\n" % struct.unpack("<I", data)[0]
    tag = "hex:" if vtype == REG_BINARY else "hex(%x):" % vtype
    count += len(tag)
    parts = [head, tag]
    last = len(data) - 1
    for i, b in enumerate(data):
        parts.append("%02x" % b)
        count += 2
        if i < last:
            parts.append(",")
            count += 1
            if count > 76:
                parts.append("\\\n  ")
                count = 2
    parts.append("\n")
    return "".join(parts)


def _skip_ws(s, p):
    while p < len(s) and s[p] in _WS:
        p += 1
    return p


_DATA_TAGS = [('"', REG_SZ, "s"), ('str:"', REG_SZ, "s"), ('str(2):"', REG_EXPAND_SZ, "s"),
              ('str(7):"', REG_MULTI_SZ, "s"), ("hex:", REG_BINARY, "h"),
              ("dword:", REG_DWORD, "d"), ("hex(", -1, "h")]


def _parse_hex(s, p, out):
    """parse_hex(): comma separated bytes. Returns new position or -1."""
    n = len(s)
    while p < n and s[p] in _HEX:
        q = p
        if s[q] == "0" and q + 1 < n and s[q + 1] in "xX":   # strtoul accepts 0x
            q += 2
        e = q
        while e < n and s[e] in _HEX:
            e += 1
        digits = s[q:e]
        val = int(digits, 16) if digits else 0
        if val > 0xFF:
            return -1
        out.append(val)
        p = _skip_ws(s, e)
        if p < n and s[p] == ",":
            p += 1
        p = _skip_ws(s, p)
    return p


def parse_value(text, more=None):
    """load_value(): parse one value whose line (left-stripped, no newline) is text.

    more() returns the next line (for hex continuation) or None.
    Returns (name, type, data, ok). ok is False for malformed data, which Wine
    loads as an empty REG_NONE value. Raises RegFormatError if even the name is bad."""
    if text.startswith("@"):
        name, p = "", 1
    else:
        r = unescape(text, 1, '"')
        if r is None:
            raise RegFormatError("Malformed value name")
        name, p = r
    p = _skip_ws(text, p)
    if p >= len(text) or text[p] != "=":
        raise RegFormatError("Malformed value name")
    p = _skip_ws(text, p + 1)
    rest = text[p:]
    for tag, vtype, kind in _DATA_TAGS:
        if not rest.startswith(tag):
            continue
        p += len(tag)
        if vtype == -1:
            m = re.match(r"\s*[+-]?(?:0[xX])?([0-9a-fA-F]+)\):", text[p:])
            if not m:
                return name, REG_NONE, b"", False
            vtype = int(m.group(1), 16) & 0xFFFFFFFF
            p += m.end()
        if kind == "s":
            r = unescape(text, p, '"')
            if r is None:
                return name, REG_NONE, b"", False
            return name, vtype, string_bytes(r[0]), True
        if kind == "d":
            m = re.match(r"[\s]*([+-]?)(?:0[xX])?([0-9a-fA-F]*)", text[p:])
            v = int(m.group(2), 16) if m.group(2) else 0
            if m.group(1) == "-":
                v = -v
            return name, vtype, struct.pack("<I", v & 0xFFFFFFFF), True
        out = []
        line = text
        while True:
            p = _parse_hex(line, p, out)
            if p < 0:
                return name, REG_NONE, b"", False
            p = _skip_ws(line, p)
            if p >= len(line):
                break
            if line[p] != "\\":
                return name, REG_NONE, b"", False
            nxt = more() if more else None
            if nxt is None:
                return name, REG_NONE, b"", False
            line = nxt.rstrip("\r\n")
            p = _skip_ws(line, 0)
        return name, vtype, bytes(out), True
    return name, REG_NONE, b"", False


# ---------------------------------------------------------------- file model ---

def split_lines(text):
    """Split keeping the line ends; only '\\n' ends a line (like fgets)."""
    lines = text.split("\n")
    out = [ln + "\n" for ln in lines[:-1]]
    if lines[-1]:
        out.append(lines[-1])
    return out


def now_filetime():
    return int(time.time() * TICKS_PER_SEC) + TICKS_1601_TO_1970


def filetime_to_unix(ft):
    return (ft - TICKS_1601_TO_1970) / TICKS_PER_SEC


class Value:
    __slots__ = ("name", "type", "data", "raw", "ok")

    def __init__(self, name, vtype, data, raw=None, ok=True):
        self.name, self.type, self.data, self.raw, self.ok = name, vtype, bytes(data), raw, ok

    @property
    def value(self):
        return decode_value(self.type, self.data)

    @property
    def type_name(self):
        return TYPE_NAMES.get(self.type, "REG_0x%x" % self.type)

    def render(self):
        return split_lines(dump_value(self.name, self.type, self.data))

    def __repr__(self):
        return f"Value({self.name!r}, {self.type_name}, {self.value!r})"


class Section:
    """One [key] block of the file."""

    def __init__(self, path=None):
        self.path = path            # tuple of names, () = the file's base key, None = malformed
        self.stamp = None           # seconds after the name
        self.modif = None           # #time= FILETIME
        self.options = []           # other "#..." lines (#class, #link), raw
        self.values = []
        self.raw = None             # original lines (header + body) or None
        self.trailing = []          # blank / comment lines after the body
        self.dirty = False

    def touch(self):
        self.dirty = True
        self.modif = now_filetime()
        self.stamp = (self.modif - TICKS_1601_TO_1970) // TICKS_PER_SEC

    def find(self, name):
        low = name.lower()
        for i, v in enumerate(self.values):
            if v.name.lower() == low:
                return i
        return -1

    def header_line(self):
        name = "\\\\".join(escape(c, "[]") for c in self.path)
        return "[" + name + "]" + ("" if self.stamp is None else " %u" % self.stamp) + "\n"

    def render(self):
        if not self.dirty and self.raw is not None:
            return list(self.raw)
        lines = [self.header_line()]
        if self.modif is not None:
            lines.append("#time=%x%08x\n" % (self.modif >> 32, self.modif & 0xFFFFFFFF))
        lines.extend(self.options)
        for v in self.values:
            lines.extend(v.raw if v.raw is not None else v.render())
        return lines


def _order(path):
    return tuple(c.lower() for c in path)


def norm_path(path):
    if path is None:
        return ()
    if isinstance(path, str):
        return tuple(p for p in path.split("\\") if p)
    return tuple(path)


def _parse_section(lines):
    hdr = lines[0].rstrip("\r\n")
    p = _skip_ws(hdr, 0)
    sec = Section()
    r = unescape(hdr, p + 1, "]")
    if r is not None:
        name, end = r
        sec.path = tuple(c for c in name.split("\\") if c)
        m = re.match(r"\s*(\d+)", hdr[end:])
        if m:
            sec.stamp = int(m.group(1))
    last = 0            # index of the last header/value/option line
    j = 1
    n = len(lines)
    while j < n:
        text = lines[j].rstrip("\r\n")
        t = text[_skip_ws(text, 0):]
        c = t[:1]
        start = j
        if c in ('@', '"') and sec.path is not None:
            def more():
                nonlocal j
                if j + 1 < n and not lines[j + 1].lstrip(_WS).startswith("["):
                    j += 1
                    return lines[j]
                return None
            try:
                name, vtype, data, ok = parse_value(t, more)
            except RegFormatError:
                pass        # Wine skips a value whose name it cannot read
            else:
                sec.values.append(Value(name, vtype, data, raw=lines[start:j + 1], ok=ok))
                last = j
        elif c == "#":
            if t.startswith("#time="):
                m = re.match(r"[0-9a-fA-F]*", t[6:])
                sec.modif = int(m.group(0), 16) if m.group(0) else 0
            else:
                sec.options.append(lines[j] if lines[j].endswith("\n") else lines[j] + "\n")
            last = j
        j += 1
    # blank/comment lines after the body stay with the section
    sec.raw = lines[:last + 1]
    sec.trailing = lines[last + 1:]
    return sec


def _tail_blanks(lines):
    n = 0
    for ln in reversed(lines):
        if ln.strip(_WS) != "" or not ln.endswith("\n"):
            break
        n += 1
    return n


class RegFile:
    """A whole Wine registry file. Paths are tuples or backslash strings,
    relative to the file's base key (e.g. ("Software", "Wine"))."""

    def __init__(self, base="\\\\Machine", arch=None):
        self.header = [HEADER + "\n", f";; All keys relative to {base}\n", "\n"]
        if arch:
            self.header += [f"#arch={arch}\n"]
        self.sections = []
        self._reindex()

    # ------------------------------------------------------------ parsing ---

    @classmethod
    def parse(cls, text):
        self = cls.__new__(cls)
        lines = split_lines(text)
        if not lines or lines[0].rstrip("\r\n") != HEADER:
            raise RegFormatError("not a Wine registry file (missing 'WINE REGISTRY Version 2')")
        i = 1
        while i < len(lines) and not lines[i].lstrip(_WS).startswith("["):
            i += 1
        self.header = lines[:i]
        self.sections = []
        while i < len(lines):
            j = i + 1
            while j < len(lines) and not lines[j].lstrip(_WS).startswith("["):
                j += 1
            self.sections.append(_parse_section(lines[i:j]))
            i = j
        self._tail_blanks = _tail_blanks(lines)
        self._reindex()
        return self

    @classmethod
    def from_bytes(cls, data):
        return cls.parse(data.decode("utf-8", "surrogateescape"))

    @classmethod
    def load(cls, path):
        with open(path, "rb") as f:
            return cls.from_bytes(f.read())

    def dumps(self):
        out = list(self.header)
        secs = self.sections
        for i, sec in enumerate(secs):
            if self._implicit(i):
                continue
            if out and not out[-1].endswith("\n"):
                out[-1] += "\n"
            if out and out[-1].strip() != "":
                out.append("\n")
            out.extend(sec.render())
            out.extend(sec.trailing)
        # Deleting the last key can leave its neighbour's blank separator at the
        # end; keep only as many trailing blank lines as the file had.
        keep = getattr(self, "_tail_blanks", 0)
        while _tail_blanks(out) > keep:
            out.pop()
        return "".join(out)

    def to_bytes(self):
        return self.dumps().encode("utf-8", "surrogateescape")

    def _implicit(self, i):
        """Wine does not write a key that has subkeys but no values/options."""
        sec = self.sections[i]
        if sec.path is None or sec.values or sec.options or not sec.dirty:
            return False
        for nxt in self.sections[i + 1:]:
            if nxt.path is None:
                continue
            return len(nxt.path) > len(sec.path) and _order(nxt.path[:len(sec.path)]) == \
                _order(sec.path)
        return False

    @property
    def base(self):
        for ln in self.header:
            if ln.startswith(";; All keys relative to "):
                return ln[len(";; All keys relative to "):].rstrip("\r\n").replace("\\\\", "\\")
        return ""

    @property
    def arch(self):
        for ln in self.header:
            if ln.startswith("#arch="):
                return ln[6:].strip()
        return ""

    # -------------------------------------------------------------- index ---

    def _reindex(self):
        self._index = {}
        self._children = {(): {}}
        for sec in self.sections:
            if sec.path is None:
                continue
            low = _order(sec.path)
            self._index.setdefault(low, sec)
            for k in range(len(sec.path)):
                parent = low[:k]
                kids = self._children.setdefault(parent, {})
                kids.setdefault(low[k], sec.path[k])
            self._children.setdefault(low, {})

    def has_key(self, path):
        return _order(norm_path(path)) in self._children

    def subkeys(self, path=()):
        kids = self._children.get(_order(norm_path(path)), {})
        return [kids[k] for k in sorted(kids)]

    def key_name(self, path):
        """The stored spelling of a key path (case as in the file)."""
        path = norm_path(path)
        out = []
        for k in range(len(path)):
            kids = self._children.get(_order(path[:k]), {})
            out.append(kids.get(path[k].lower(), path[k]))
        return tuple(out)

    def section(self, path):
        return self._index.get(_order(norm_path(path)))

    def values(self, path=()):
        sec = self.section(path)
        return list(sec.values) if sec else []

    def get(self, path, name=""):
        sec = self.section(path)
        if not sec:
            return None
        i = sec.find(name)
        return sec.values[i] if i >= 0 else None

    def get_value(self, path, name="", default=None):
        v = self.get(path, name)
        return v.value if v is not None else default

    def key_time(self, path):
        sec = self.section(path)
        if sec is None:
            return None
        if sec.modif:
            return filetime_to_unix(sec.modif)
        return float(sec.stamp) if sec.stamp is not None else None

    def walk(self, path=()):
        """Yield every key path at or below path, depth first, sorted."""
        path = self.key_name(norm_path(path))
        yield path
        for k in self.subkeys(path):
            yield from self.walk(path + (k,))

    # ------------------------------------------------------------ editing ---

    def _insert_sorted(self, sec):
        order = _order(sec.path)
        for i, s in enumerate(self.sections):
            if s.path is not None and _order(s.path) > order:
                self.sections.insert(i, sec)
                return
        self.sections.append(sec)

    def _ensure_section(self, path):
        sec = self.section(path)
        if sec is None:
            sec = Section(self.key_name(path))
            sec.touch()
            self._insert_sorted(sec)
            self._reindex()
        return sec

    def set_value(self, path, name, vtype, data):
        path = norm_path(path)
        data = bytes(data)
        sec = self._ensure_section(path)
        i = sec.find(name)
        if i >= 0:
            old = sec.values[i]
            if old.type == vtype and old.data == data and old.ok:
                return False
            sec.values[i] = Value(old.name, vtype, data)
        else:
            low = name.lower()
            k = 0
            while k < len(sec.values) and sec.values[k].name.lower() < low:
                k += 1
            sec.values.insert(k, Value(name, vtype, data))
        sec.touch()
        return True

    def delete_value(self, path, name):
        sec = self.section(path)
        if sec is None:
            return False
        i = sec.find(name)
        if i < 0:
            return False
        del sec.values[i]
        sec.touch()
        return True

    def rename_value(self, path, old, new):
        sec = self.section(path)
        if sec is None or sec.find(old) < 0:
            raise KeyError(old)
        if old.lower() != new.lower() and sec.find(new) >= 0:
            raise FileExistsError(new)
        v = sec.values[sec.find(old)]
        self.delete_value(path, old)
        self.set_value(path, new, v.type, v.data)

    def create_key(self, path):
        path = norm_path(path)
        if not path or self.has_key(path):
            return False
        self._ensure_section(path)
        return True

    def _subtree(self, path):
        low = _order(path)
        n = len(low)
        return [s for s in self.sections
                if s.path is not None and len(s.path) >= n and _order(s.path[:n]) == low]

    def delete_key(self, path):
        path = norm_path(path)
        if not path or not self.has_key(path):
            return False
        doomed = set(map(id, self._subtree(path)))
        self.sections = [s for s in self.sections if id(s) not in doomed]
        self._reindex()
        parent = path[:-1]
        if parent:
            psec = self.section(parent)
            if psec is not None:
                psec.touch()
            elif not self.subkeys(parent):
                # The parent existed only through this key; keep it (Wine would
                # now write it as an empty key).
                self._ensure_section(parent)
        return True

    def rename_key(self, path, new_name):
        path = norm_path(path)
        if not path or not self.has_key(path):
            raise KeyError("\\".join(path))
        if "\\" in new_name or not new_name:
            raise ValueError("invalid key name")
        if "wow6432node" in (new_name.lower(), path[-1].lower()):
            raise ValueError("Wow6432Node cannot be renamed")   # as in Wine
        new_path = path[:-1] + (new_name,)
        if new_name.lower() != path[-1].lower() and self.has_key(new_path):
            raise FileExistsError(new_name)
        moved = self._subtree(path)
        ids = set(map(id, moved))
        self.sections = [s for s in self.sections if id(s) not in ids]
        n = len(path)
        for s in moved:
            s.path = new_path + s.path[n:]
            s.dirty = True
            if len(s.path) == n:
                s.touch()
        self._reindex()
        for s in moved:
            self._insert_sorted(s)
        self._reindex()
        return new_path


def atomic_write(path, data, backup=True):
    """Write data to path atomically (temp file + rename) and keep path.bak.

    Like wineserver's save_branch(), a file that is not a regular file or has
    several hard links is rewritten in place instead of replaced."""
    real = os.path.realpath(path)
    st = None
    try:
        st = os.stat(real)
    except FileNotFoundError:
        pass
    if backup and st is not None:
        bak = path + ".bak"
        with open(real, "rb") as src:
            old = src.read()
        tmpb = bak + ".tmp"
        with open(tmpb, "wb") as f:
            f.write(old)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmpb, bak)
    if st is not None and (not os.path.isfile(real) or st.st_nlink > 1):
        with open(real, "r+b") as f:
            f.truncate(0)
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        return
    d = os.path.dirname(real) or "."
    tmp = os.path.join(d, ".%s.%d.tmp" % (os.path.basename(real), os.getpid()))
    with open(tmp, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    if st is not None:
        try:
            os.chmod(tmp, st.st_mode & 0o7777)
        except OSError:
            pass
    os.replace(tmp, real)
    try:
        fd = os.open(d, os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    except OSError:
        pass
