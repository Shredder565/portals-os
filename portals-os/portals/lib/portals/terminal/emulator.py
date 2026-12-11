"""The terminal state: a pyte screen with scrollback, the alternate screen and
the xterm bits pyte lacks, plus the byte-level input filter.

Nothing here imports Qt, so it can be tested on its own.

Coordinates: the screen has ``lines`` rows; above it ``history`` keeps up to
``HISTORY`` older rows (oldest first).  A row is a dict {column: pyte Char}
(sparse: a missing column is a blank cell).
"""
import codecs
import collections
import re

import pyte
from pyte import graphics as g
from pyte import modes as mo
from pyte.screens import Char, Margins, StaticDefaultDict

HISTORY = 10000

# DEC private modes (pyte stores private mode N as N << 5)
DECCKM = 1 << 5            # application cursor keys
MOUSE_X10 = 9 << 5
MOUSE_NORMAL = 1000 << 5
MOUSE_BUTTON = 1002 << 5
MOUSE_ANY = 1003 << 5
MOUSE_SGR = 1006 << 5
BRACKETED_PASTE = 2004 << 5
ALT_SCREEN_MODES = (47, 1047, 1049)
MOUSE_MODES = (MOUSE_X10, MOUSE_NORMAL, MOUSE_BUTTON, MOUSE_ANY)

BLANK = Char(" ")

# CSI sequences with a <, = or > intermediate (secondary DA, modifyOtherKeys,
# kitty keyboard ...): pyte would misread "CSI > 4;1 m" as SGR bold+underline.
_PRIVATE_CSI = re.compile(r"\x1b\[([<=>])([0-9;:]*)([ -/]*)([@-~])")
# SGR with colon sub-parameters or underline colour (58), which pyte misparses.
_SGR = re.compile(r"\x1b\[([0-9;:]*)m")
# OSC 7 (current directory, file://host/path).
_OSC7 = re.compile(r"\x1b\]7;([^\x07\x1b]*)(?:\x07|\x1b\\)")
# An escape sequence cut off at the end of a chunk (kept for the next chunk).
_PARTIAL = re.compile(r"\x1b(?:\[[0-?]*[ -/]*)?$")


def _fix_sgr(match):
    body = match.group(1)
    if ":" not in body and "58" not in body and "59" not in body:
        return match.group(0)
    out = []
    parts = body.split(";")
    i = 0
    while i < len(parts):
        p = parts[i]
        if ":" in p:
            sub = p.split(":")
            head = sub[0]
            if head in ("38", "48") and len(sub) >= 3:
                if sub[1] == "2":
                    rgb = [x or "0" for x in sub[2:]][-3:]
                    if len(rgb) == 3:
                        out += [head, "2"] + rgb
                elif sub[1] == "5":
                    out += [head, "5", sub[2] or "0"]
            elif head == "4":           # curly/dotted underline -> underline
                out.append("24" if sub[1:2] == ["0"] else "4")
            # 58:... (underline colour) and anything else: dropped
            i += 1
            continue
        if p in ("58",):                # 58;5;n or 58;2;r;g;b: skip it all
            kind = parts[i + 1] if i + 1 < len(parts) else ""
            i += 3 if kind == "5" else 5 if kind == "2" else 1
            continue
        if p == "59":
            i += 1
            continue
        out.append(p)
        i += 1
    return "\x1b[" + ";".join(out) + "m"


class TermScreen(pyte.Screen):
    """pyte.Screen + scrollback, alternate screen, title/bell flags and
    a few more CSI functions."""

    def __init__(self, columns, lines, history=HISTORY):
        self.history = collections.deque(maxlen=history)
        self.history_dropped = 0     # rows dropped from the front of history so far
        self.history_added = 0       # rows added (reset by the view after reading)
        self.alt = None              # main-screen buffer while the alternate screen is shown
        self.respond = None          # callable(str): answers to the program (DSR, DA)
        self.title_changed = False
        self.bell_count = 0
        self.cwd_url = ""
        self._last_char = " "
        super().__init__(columns, lines)

    # -------------------------------------------------------- helpers ---
    def _new_buffer(self):
        return collections.defaultdict(lambda: StaticDefaultDict(self.default_char))

    def has_mode(self, mode):
        return mode in self.mode

    @property
    def in_alt_screen(self):
        return self.alt is not None

    def mouse_mode(self):
        for m in (MOUSE_ANY, MOUSE_BUTTON, MOUSE_NORMAL, MOUSE_X10):
            if m in self.mode:
                return m
        return 0

    def _push_history(self, row):
        if len(self.history) == self.history.maxlen:
            self.history_dropped += 1
        self.history.append(row if row is not None else {})
        self.history_added += 1

    def clear_history(self):
        self.history_dropped += len(self.history)
        self.history.clear()

    # ------------------------------------------------------ overrides ---
    def reset(self):
        self.alt = None
        super().reset()

    def write_process_input(self, data):
        if self.respond is not None:
            self.respond(data)

    def set_title(self, param):
        if param.startswith(";"):        # OSC 2x, 1x ... misread by pyte
            return
        self.title = param
        self.title_changed = True

    def set_icon_name(self, param):
        pass

    def bell(self, *args):
        self.bell_count += 1

    def draw(self, data):
        super().draw(data)
        if data:
            self._last_char = data[-1]

    def debug(self, *args, **kwargs):
        pass

    def index(self):
        top, bottom = self.margins or Margins(0, self.lines - 1)
        if self.cursor.y == bottom and top == 0 and self.alt is None:
            self._push_history(self.buffer.get(0))
        super().index()

    def erase_in_display(self, how=0, *args, **kwargs):
        if how == 3:                    # xterm: erase the scrollback only
            self.clear_history()
            return
        super().erase_in_display(how, *args, **kwargs)

    def set_margins(self, top=None, bottom=None, *args, **kwargs):
        if kwargs.get("private"):       # CSI ? r (restore DEC modes): ignore
            return
        # "CSI r" with no numbers resets the region; older pyte (Debian's 0.8.0)
        # passes 0 instead of nothing, which would leave the old region in place.
        if not top and not bottom:
            top = bottom = None
        super().set_margins(top, bottom)

    def set_mode(self, *modes, **kwargs):
        if kwargs.get("private"):
            rest = []
            for m in modes:
                if m in ALT_SCREEN_MODES:
                    self._enter_alt(m)
                elif m != 3:            # DECCOLM (132 columns): not supported
                    rest.append(m)
            modes = rest
        if modes:
            super().set_mode(*modes, **kwargs)

    def reset_mode(self, *modes, **kwargs):
        if kwargs.get("private"):
            rest = []
            for m in modes:
                if m in ALT_SCREEN_MODES:
                    self._leave_alt(m)
                elif m != 3:
                    rest.append(m)
            modes = rest
        if modes:
            super().reset_mode(*modes, **kwargs)

    def _enter_alt(self, mode):
        if self.alt is not None:
            return
        if mode == 1049:
            self.save_cursor()
        self.alt = self.buffer
        self.buffer = self._new_buffer()
        self.dirty.update(range(self.lines))

    def _leave_alt(self, mode):
        if self.alt is None:
            return
        self.buffer = self.alt
        self.alt = None
        # rows that no longer fit after a resize in the alternate screen
        for y in [y for y in self.buffer if y >= self.lines]:
            del self.buffer[y]
        if mode == 1049:
            self.restore_cursor()
        self.dirty.update(range(self.lines))

    # extra CSI functions --------------------------------------------------
    def scroll_up(self, count=None, *args, **kwargs):
        top, bottom = self.margins or Margins(0, self.lines - 1)
        count = max(1, min(count or 1, bottom - top + 1))
        for y in range(top, bottom + 1):
            src = y + count
            if src <= bottom and src in self.buffer:
                self.buffer[y] = self.buffer[src]
            else:
                self.buffer.pop(y, None)
        self.dirty.update(range(self.lines))

    def scroll_down(self, count=None, *args, **kwargs):
        if args or kwargs:              # CSI ... T with 5 params: mouse tracking, ignore
            return
        top, bottom = self.margins or Margins(0, self.lines - 1)
        count = max(1, min(count or 1, bottom - top + 1))
        for y in range(bottom, top - 1, -1):
            src = y - count
            if src >= top and src in self.buffer:
                self.buffer[y] = self.buffer[src]
            else:
                self.buffer.pop(y, None)
        self.dirty.update(range(self.lines))

    def repeat_last(self, count=None, *args, **kwargs):
        self.draw(self._last_char * max(1, min(count or 1, 65535)))

    def back_tab(self, count=None, *args, **kwargs):
        for _ in range(max(1, count or 1)):
            stops = [s for s in self.tabstops if s < self.cursor.x]
            self.cursor.x = max(stops) if stops else 0

    def save_cursor_csi(self, *args, **kwargs):
        if not args or args == (0,):
            self.save_cursor()

    def restore_cursor_csi(self, *args, **kwargs):
        if kwargs.get("private"):       # CSI ? u: kitty keyboard query, ignore
            return
        self.restore_cursor()

    def window_ops(self, *args, **kwargs):
        if args[:1] == (18,):           # report text area size in characters
            self.write_process_input("\x1b[8;%d;%dt" % (self.lines, self.columns))

    # ---------------------------------------------------------- resize ---
    def resize(self, lines=None, columns=None):
        lines = lines or self.lines
        columns = columns or self.columns
        if lines == self.lines and columns == self.columns:
            return
        alt = self.alt is not None
        if lines < self.lines:
            # Keep the cursor row visible: move the top rows into the history.
            shift = max(0, self.cursor.y - (lines - 1))
            rows = dict(self.buffer)
            self.buffer.clear()
            for y in range(shift):
                if not alt:
                    self._push_history(rows.get(y))
            for y, row in rows.items():
                if shift <= y < shift + lines:
                    self.buffer[y - shift] = row
            self.cursor.y -= shift
        elif lines > self.lines and not alt and self.history:
            # Bring rows back from the history (like most terminals do).
            n = min(lines - self.lines, len(self.history))
            rows = dict(self.buffer)
            self.buffer.clear()
            for y, row in rows.items():
                self.buffer[y + n] = row
            for y in range(n - 1, -1, -1):
                row = self.history.pop()
                if row:
                    line = StaticDefaultDict(self.default_char)
                    line.update(row)
                    self.buffer[y] = line
            self.cursor.y += n
        if columns < self.columns:
            for row in self.buffer.values():
                for x in [x for x in row if x >= columns]:
                    del row[x]
        self.lines, self.columns = lines, columns
        self.margins = None
        self.tabstops = set(range(8, columns, 8))
        self.cursor.x = min(self.cursor.x, columns)
        self.cursor.y = max(0, min(self.cursor.y, lines - 1))
        self.dirty.update(range(lines))

    # ------------------------------------------------------------ rows ---
    def total_rows(self):
        return len(self.history) + self.lines

    def row(self, index):
        """Row by index in history + screen (0 = oldest history row)."""
        h = len(self.history)
        if index < h:
            return self.history[index]
        return self.buffer.get(index - h) or {}

    def row_text(self, index, start=0, end=None):
        row = self.row(index)
        end = self.columns if end is None else end
        out = []
        for x in range(start, end):
            c = row.get(x)
            if c is None:
                out.append(" ")
            elif c.data:                # "" is the stub after a wide character
                out.append(c.data)
        return "".join(out)

    # ------------------------------------- engine-neutral interface (backend.py) ---
    def take_dirty(self):
        d = set(self.dirty)
        self.dirty.clear()
        return d

    def take_history_added(self):
        n, self.history_added = self.history_added, 0
        return n

    def take_title(self):
        if not self.title_changed:
            return None
        self.title_changed = False
        return self.title

    def cell(self, index, x):
        row = self.row(index)
        c = row.get(x, BLANK)
        flags = _flags(c)
        if c.data == "":
            flags |= _STUB
        elif x + 1 < self.columns and (row.get(x + 1, BLANK).data == ""):
            flags |= _WIDE
        return _Cell(c.data, color_value(c.fg), color_value(c.bg), flags)

    def cursor_cell(self):
        row = self.buffer.get(self.cursor.y) if self.cursor.y in self.buffer else {}
        x = min(self.cursor.x, self.columns - 1)
        c = row.get(x, BLANK)
        wide = x + 1 < self.columns and row.get(x + 1, BLANK).data == ""
        return c.data, _flags(c), wide

    def row_runs(self, index):
        """[(x0, x1, text, fg, bg, flags)] like the Rust engine: equal-looking
        cells grouped, wide/combined characters alone, invisible runs left out."""
        row = self.row(index)
        if not row:
            return []
        cols = self.columns
        runs = []
        get = row.get
        cur = None                      # [x0, key, chars]
        x = 0
        while x < cols:
            c = get(x, BLANK)
            d = c.data
            if d == "":                 # stub after a wide character
                x += 1
                continue
            key = c[1:8]
            wide = x + 1 < cols and get(x + 1, BLANK).data == ""
            if wide or len(d) != 1:
                if cur:
                    runs.append((cur[0], x, cur[1], cur[2]))
                    cur = None
                w = 2 if wide else 1
                runs.append((x, x + w, key, [d]))
                x += w
                continue
            if cur is None or cur[1] != key:
                if cur:
                    runs.append((cur[0], x, cur[1], cur[2]))
                cur = [x, key, [d]]
            else:
                cur[2].append(d)
            x += 1
        if cur:
            runs.append((cur[0], x, cur[1], cur[2]))
        out = []
        for x0, x1, key, chars in runs:
            fg, bg, bold, italics, underscore, strike, reverse = key
            text = "".join(chars)
            if bg == "default" and not (reverse or underscore or strike) and not text.strip():
                continue
            flags = ((BOLD_F if bold else 0) | (ITALIC_F if italics else 0)
                     | (UNDERLINE_F if underscore else 0) | (STRIKE_F if strike else 0)
                     | (REVERSE_F if reverse else 0))
            out.append((x0, x1, text, color_value(fg), color_value(bg), flags))
        return out


class TermStream(pyte.Stream):
    """pyte.Stream that never stops on a handler error and knows a few more
    CSI functions."""

    csi = dict(pyte.Stream.csi)
    csi.update({"S": "scroll_up", "T": "scroll_down", "b": "repeat_last", "Z": "back_tab",
                "s": "save_cursor_csi", "u": "restore_cursor_csi", "t": "window_ops"})
    events = pyte.Stream.events | frozenset(csi.values())

    def feed(self, data):
        if not hasattr(self, "_send_to_parser"):
            # Older pyte (e.g. Debian's) lacks the internals the fast loop below
            # uses; its own feed() works, just without the per-handler guard.
            try:
                return pyte.Stream.feed(self, data)
            except Exception:  # noqa: BLE001 - a bad sequence must not kill the terminal
                return None
        send = self._send_to_parser
        draw = self.listener.draw
        match_text = self._text_pattern.match
        taking = self._taking_plain_text
        length = len(data)
        offset = 0
        while offset < length:
            if taking:
                m = match_text(data, offset)
                if m:
                    start, offset = m.span()
                    draw(data[start:offset])
                else:
                    taking = False
            else:
                try:
                    taking = send(data[offset])
                except Exception:  # noqa: BLE001 - a bad sequence must not stop the terminal
                    taking = self._taking_plain_text
                offset += 1
        self._taking_plain_text = taking


class Terminal:
    """Bytes in, screen state out (the pyte engine; see backend.py)."""
    backend = "python"

    def __init__(self, columns=80, lines=24, history=HISTORY):
        self.screen = TermScreen(columns, lines, history)
        self.stream = TermStream(self.screen)
        self._decoder = codecs.getincrementaldecoder("utf-8")("replace")
        self._pending = ""

    def feed(self, data):
        text = self._pending + self._decoder.decode(data)
        self._pending = ""
        if "\x1b" in text:
            m = _PARTIAL.search(text, max(0, len(text) - 64))
            if m:
                self._pending = text[m.start():]
                text = text[:m.start()]
            if "\x1b[" in text:
                if "\x1b[<" in text or "\x1b[=" in text or "\x1b[>" in text:
                    text = _PRIVATE_CSI.sub(self._private_csi, text)
                if ":" in text or "58" in text or "59" in text:
                    text = _SGR.sub(_fix_sgr, text)
            if "\x1b]7;" in text:
                for m in _OSC7.finditer(text):
                    self.screen.cwd_url = m.group(1)
                text = _OSC7.sub("", text)
        if text:
            self.stream.feed(text)

    def _private_csi(self, m):
        intro, params, _inter, final = m.groups()
        if intro == ">" and final == "c" and params in ("", "0"):
            self.screen.write_process_input("\x1b[>0;10;1c")   # secondary DA
        return ""


# ------------------------------------------------------------------ colours ---

ANSI_NAMES = ["black", "red", "green", "brown", "blue", "magenta", "cyan", "white"]
COLOR_INDEX = {name: i for i, name in enumerate(ANSI_NAMES)}
COLOR_INDEX.update({"bright" + name: i + 8 for i, name in enumerate(ANSI_NAMES)})
# pyte turns 38;5;0-15 into xterm hex values; map them back to the scheme colours.
for _i in range(16):
    COLOR_INDEX.setdefault(g.FG_BG_256[_i], _i)
del _i

# Engine-neutral colour values and flags (see backend.py).
BOLD_F, ITALIC_F, UNDERLINE_F, STRIKE_F, REVERSE_F = 1, 2, 4, 8, 16
_WIDE, _STUB = 256, 512
_Cell = collections.namedtuple("Cell", "data fg bg flags")
_COLOR_VALUES = {"default": -1}


def color_value(name):
    """pyte colour name -> int: -1 default, 0-15 the scheme colours, else
    0x1000000 | 0xRRGGBB."""
    v = _COLOR_VALUES.get(name)
    if v is None:
        i = COLOR_INDEX.get(name)
        if i is not None:
            v = i
        else:
            try:
                v = 0x1000000 | int(name, 16) if len(name) == 6 else -1
            except ValueError:
                v = -1
        _COLOR_VALUES[name] = v
    return v


def _flags(c):
    return ((BOLD_F if c.bold else 0) | (ITALIC_F if c.italics else 0)
            | (UNDERLINE_F if c.underscore else 0) | (STRIKE_F if c.strikethrough else 0)
            | (REVERSE_F if c.reverse else 0))


__all__ =["Terminal", "TermScreen", "TermStream", "COLOR_INDEX", "HISTORY", "DECCKM",
           "MOUSE_X10", "MOUSE_NORMAL", "MOUSE_BUTTON", "MOUSE_ANY", "MOUSE_SGR",
           "BRACKETED_PASTE", "MOUSE_MODES", "BLANK", "mo"]
