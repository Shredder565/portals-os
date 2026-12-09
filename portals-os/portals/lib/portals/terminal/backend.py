"""The terminal screen engine: the Rust core when it is installed, otherwise
the pure-Python pyte engine (emulator.py).

The Rust core is the extension module ``_portals_term`` from the
``portals-term-core`` package (installed next to this file).  Both engines
give the widget the same screen interface (see ``RustScreen`` and
``emulator.TermScreen``):

  lines, columns, cursor (.x .y .hidden), history (len()), history_dropped,
  title, mode (pyte-numbered modes), in_alt_screen, mouse_mode(), respond,
  resize(lines, columns), total_rows(), row_text(i, start, end),
  row_runs(i) -> [(x0, x1, text, fg, bg, flags)], cell(i, x), cursor_cell(),
  take_dirty(), take_history_added(), take_title()

Row indexes count the history first (0 = oldest history row), then the
screen.  Colours are ints: -1 default, 0-255 palette, RGB_FLAG | 0xRRGGBB.

PORTALS_TERM_BACKEND=python|rust forces one engine (rust fails loudly when
the module is missing).  ``python3 -m portals.terminal.backend`` prints which
engine is used.
"""
import collections
import os
import sys

ENV = "PORTALS_TERM_BACKEND"
HISTORY = 10000

# DEC private modes are numbered like pyte does (mode N -> N << 5).
DECCKM = 1 << 5            # application cursor keys
DECOM = 6 << 5
DECAWM = 7 << 5
DECTCEM = 25 << 5
MOUSE_X10 = 9 << 5
MOUSE_NORMAL = 1000 << 5
MOUSE_BUTTON = 1002 << 5
MOUSE_ANY = 1003 << 5
MOUSE_FOCUS = 1004 << 5
MOUSE_SGR = 1006 << 5
BRACKETED_PASTE = 2004 << 5
IRM = 4
LNM = 20
MOUSE_MODES = (MOUSE_X10, MOUSE_NORMAL, MOUSE_BUTTON, MOUSE_ANY)

DEFAULT_COLOR = -1
RGB_FLAG = 0x1000000
BOLD, ITALIC, UNDERLINE, STRIKE, REVERSE, DIM, BLINK, CONCEAL = 1, 2, 4, 8, 16, 32, 64, 128
WIDE, STUB = 256, 512


def _xterm_palette():
    base = ["000000", "800000", "008000", "808000", "000080", "800080", "008080", "c0c0c0",
            "808080", "ff0000", "00ff00", "ffff00", "0000ff", "ff00ff", "00ffff", "ffffff"]
    steps = (0, 95, 135, 175, 215, 255)
    cube = ["%02x%02x%02x" % (steps[r], steps[g], steps[b])
            for r in range(6) for g in range(6) for b in range(6)]
    grey = ["%02x%02x%02x" % ((8 + 10 * i,) * 3) for i in range(24)]
    return base + cube + grey


XTERM_256 = _xterm_palette()


def color_hex(value):
    """'rrggbb' of a colour value (palette entries as xterm draws them), or
    'default'."""
    if value is None or value < 0:
        return "default"
    if value < 256:
        return XTERM_256[value]
    return "%06x" % (value & 0xFFFFFF)


# ---------------------------------------------------------------- the Rust core ---

_native = None
_native_error = None


def load_native():
    """The _portals_term module, or None."""
    global _native, _native_error
    if _native is not None or _native_error is not None:
        return _native
    try:
        from . import _portals_term as mod          # installed by portals-term-core
    except ImportError as e:
        try:
            import _portals_term as mod              # a build on PYTHONPATH (tests, CI)
        except ImportError:
            _native_error = e
            return None
    _native = mod
    return mod


Cursor = collections.namedtuple("Cursor", "x y hidden")
Cell = collections.namedtuple("Cell", "data fg bg flags")

_MODE_BITS = (                  # (Rust bit name, pyte-numbered mode)
    ("M_APP_CURSOR", DECCKM), ("M_ORIGIN", DECOM), ("M_AUTOWRAP", DECAWM),
    ("M_CURSOR_VISIBLE", DECTCEM), ("M_MOUSE_X10", MOUSE_X10), ("M_MOUSE_NORMAL", MOUSE_NORMAL),
    ("M_MOUSE_BUTTON", MOUSE_BUTTON), ("M_MOUSE_ANY", MOUSE_ANY), ("M_MOUSE_SGR", MOUSE_SGR),
    ("M_BRACKETED_PASTE", BRACKETED_PASTE), ("M_INSERT", IRM), ("M_LNM", LNM),
    ("M_FOCUS", MOUSE_FOCUS),
)


class _HistoryView:
    """len() of the scrollback, like the deque of the pyte engine."""
    __slots__ = ("_t",)

    def __init__(self, t):
        self._t = t

    def __len__(self):
        return self._t.history_len

    def __bool__(self):
        return self._t.history_len > 0


class RustScreen:
    """The screen interface of emulator.TermScreen over _portals_term.Terminal."""

    def __init__(self, native, columns, lines, history=HISTORY):
        self._mod = native
        self._t = native.Terminal(columns, lines, history)
        self.history = _HistoryView(self._t)
        self.respond = None
        self._mode_bits = [(getattr(native, name), mode) for name, mode in _MODE_BITS]
        self._mode_cache = {}
        self._fed = 0

    # size and cursor
    @property
    def lines(self):
        return self._t.rows

    @property
    def columns(self):
        return self._t.cols

    @property
    def cursor(self):
        x, y, visible = self._t.cursor()
        return Cursor(x, y, not visible)

    def cursor_cell(self):
        return self._t.cursor_cell()

    def resize(self, lines=None, columns=None):
        self._t.resize(columns or self._t.cols, lines or self._t.rows)

    # state
    @property
    def mode(self):
        bits = self._t.modes
        m = self._mode_cache.get(bits)
        if m is None:
            m = frozenset(mode for bit, mode in self._mode_bits if bits & bit)
            self._mode_cache[bits] = m
        return m

    def has_mode(self, mode):
        return mode in self.mode

    def mouse_mode(self):
        mode = self.mode
        for m in (MOUSE_ANY, MOUSE_BUTTON, MOUSE_NORMAL, MOUSE_X10):
            if m in mode:
                return m
        return 0

    @property
    def in_alt_screen(self):
        return self._t.in_alt_screen

    @property
    def title(self):
        return self._t.title

    @property
    def cwd_url(self):
        return self._t.cwd_url

    @property
    def bell_count(self):
        return self._t.bell_count

    @property
    def history_dropped(self):
        return self._t.history_dropped

    def take_history_added(self):
        return self._t.take_history_added()

    def take_dirty(self):
        return set(self._t.take_dirty())

    def take_title(self):
        return self._t.take_title()

    def clear_history(self):
        self._t.clear_history()

    # rows
    def total_rows(self):
        return self._t.total_rows()

    def row_text(self, index, start=0, end=None):
        return self._t.row_text(index, start, end)

    def row_runs(self, index):
        return self._t.row_runs(index)

    def cell(self, index, x):
        return Cell(*self._t.cell(index, x))

    # input
    def feed(self, data):
        t = self._t
        try:
            t.feed(data)
        except (KeyboardInterrupt, SystemExit):
            raise
        except BaseException as e:  # noqa: BLE001 - a Rust panic must not stop the terminal
            print(f"portals terminal: screen engine error: {e!r}", file=sys.stderr)
        replies = t.take_replies()
        if replies and self.respond is not None:
            self.respond(replies.decode("utf-8", "replace"))


class RustTerminal:
    """Bytes in, screen state out (the Rust engine)."""
    backend = "rust"

    def __init__(self, columns=80, lines=24, history=HISTORY, native=None):
        self.screen = RustScreen(native or load_native(), columns, lines, history)

    def feed(self, data):
        if isinstance(data, str):
            data = data.encode("utf-8")
        elif not isinstance(data, bytes):
            data = bytes(data)
        self.screen.feed(data)


# -------------------------------------------------------------------- selection ---

def available_backends():
    out = []
    if load_native() is not None:
        out.append("rust")
    try:
        import pyte  # noqa: F401
        out.append("python")
    except ImportError:
        pass
    return out


def choose(backend=None):
    """'rust' or 'python' (env PORTALS_TERM_BACKEND, else the Rust core when
    installed).  Raises ImportError when the forced engine is missing."""
    want = (backend or os.environ.get(ENV, "") or "auto").strip().lower()
    if want in ("python", "pyte", "py"):
        return "python"
    if want in ("rust", "native"):
        if load_native() is None:
            raise ImportError(f"{ENV}=rust but the Rust terminal core (_portals_term) is not "
                              f"installed: {_native_error}")
        return "rust"
    return "rust" if load_native() is not None else "python"


def make_terminal(columns=80, lines=24, history=HISTORY, backend=None):
    """A terminal object with .feed(bytes) and .screen."""
    if choose(backend) == "rust":
        return RustTerminal(columns, lines, history)
    from .emulator import Terminal
    return Terminal(columns, lines, history)


def describe():
    try:
        name = choose()
    except ImportError as e:
        return f"error: {e}"
    if name == "rust":
        mod = load_native()
        return f"rust (_portals_term {getattr(mod, 'VERSION', '?')}, {getattr(mod, '__file__', '?')})"
    import pyte
    return f"python (pyte {getattr(pyte, '__version__', '')})".replace(" )", ")")


if __name__ == "__main__":
    print("terminal engine:", describe())
    print("available:", ", ".join(available_backends()) or "none")
