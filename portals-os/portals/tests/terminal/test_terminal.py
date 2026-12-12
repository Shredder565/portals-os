"""Offscreen tests for Portals Terminal.

Run:  QT_QPA_PLATFORM=offscreen python3 -m pytest tests/terminal/test_terminal.py
 (or: QT_QPA_PLATFORM=offscreen python3 tests/terminal/test_terminal.py)
Needs PySide6 and pyte.  The widgets use the engine backend.py picks
(PORTALS_TERM_BACKEND=python|rust forces one; a Rust build is found on
PYTHONPATH as _portals_term).  The emulation tests run against every engine
that is available.  Uses a temporary home folder; real child processes
run on real pseudo-terminals.  Screenshots go to tests/terminal/screens/.
"""
import atexit
import json
import os
import shutil
import sys
import tempfile
import time

os.environ["QT_QPA_PLATFORM"] = os.environ.get("QT_QPA_PLATFORM") or "offscreen"
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))
SCREENS = os.path.join(HERE, "screens")
os.makedirs(SCREENS, exist_ok=True)

TMP = tempfile.mkdtemp(prefix="portals-terminal-test-")
atexit.register(shutil.rmtree, TMP, True)
HOME = os.path.join(TMP, "home")
os.makedirs(HOME)
os.environ.update({
    "HOME": HOME,
    "XDG_CONFIG_HOME": os.path.join(HOME, ".config"),
    "SHELL": "/bin/sh",
    "LANG": os.environ.get("LANG") or "C.UTF-8",
})
os.environ.pop("PROMPT_COMMAND", None)

from PySide6.QtCore import QEvent, QEventLoop, QPoint, QPointF, Qt, QTimer  # noqa: E402
from PySide6.QtGui import QColor, QGuiApplication, QWheelEvent  # noqa: E402
from PySide6.QtTest import QTest  # noqa: E402
from PySide6.QtWidgets import QApplication  # noqa: E402

app = QApplication.instance() or QApplication(["portals-terminal-test"])

from portals.terminal import app as tapp  # noqa: E402
from portals.terminal import config, keys  # noqa: E402
from portals.terminal import backend  # noqa: E402
from portals.terminal.widget import TerminalWidget  # noqa: E402

_open = []


def wait_until(cond, timeout=10.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        app.processEvents(QEventLoop.ProcessEventsFlag.AllEvents, 20)
        if cond():
            return True
        time.sleep(0.003)
    app.processEvents()
    return cond()


def pump(seconds):
    wait_until(lambda: False, seconds)


def term(cmd, size=(800, 420)):
    w = TerminalWidget(argv=["/bin/sh", "-c", cmd], cwd=HOME)
    w.resize(*size)
    w.show()
    _open.append(w)
    return w


def finished(w):
    return lambda: w.exited


def text(w):
    return "\n".join(w.all_text())


BACKENDS = backend.available_backends()
FORCED = os.environ.get(backend.ENV, "").strip().lower()


def Terminal(cols, rows, engine=None):  # noqa: N802 - the old emulator.Terminal(columns, lines)
    return backend.make_terminal(cols, rows, backend=engine)


def cells(screen, y):
    """The cells of screen row y (engine-neutral: data, fg, bg, flags)."""
    i = len(screen.history) + y
    return [screen.cell(i, x) for x in range(screen.columns)]


def teardown_module(_m=None):
    for w in _open:
        w.close_process()
        w.close()


# ------------------------------------------------------------------ basics ---

def test_red_hello_content_and_colour():
    w = term(r'printf "\033[31mred\033[0m hello\n"; sleep 0.2')
    assert wait_until(finished(w)), "child did not finish"
    assert w.exit_status == 0
    assert w.display_lines()[0].rstrip() == "red hello"
    row = cells(w.screen, 0)
    assert [row[x].fg for x in range(3)] == [1] * 3              # palette red
    assert row[4].fg == backend.DEFAULT_COLOR and row[4].data == "h"
    # the glyphs are painted in the scheme's red
    img = w.grab().toImage()
    red = QColor(config.SCHEMES["Portals Dark"]["ansi"][1])
    found = False
    for y in range(6, 6 + w.ch):
        for x in range(6, int(6 + 3 * w.cw)):
            c = img.pixelColor(x, y)
            if abs(c.red() - red.red()) < 40 and abs(c.green() - red.green()) < 40 and c.blue() < 120:
                found = True
                break
        if found:
            break
    assert found, "no red pixels where 'red' is painted"


def test_256_and_truecolor():
    w = term(r'printf "\033[38;5;196mA\033[48;5;21mB\033[0m\033[38;2;10;200;30mC\033[0m'
             r'\033[38:2::1:2:3mD\033[0m\033[1;34mE\033[0m\033[4mU\033[0m\n"; sleep 0.2')
    assert wait_until(finished(w))
    row = cells(w.screen, 0)
    hx = backend.color_hex
    assert w.display_lines()[0].startswith("ABCDEU")
    assert hx(row[0].fg) == "ff0000"
    assert hx(row[1].bg) == "0000ff"
    assert hx(row[2].fg) == "0ac81e"
    assert hx(row[3].fg) == "010203"       # colon form (ISO 8613-6)
    assert row[4].fg == 4 and row[4].flags & backend.BOLD
    assert row[5].flags & backend.UNDERLINE
    # bold blue is painted with the bright blue of the scheme
    assert w._color(4, True, True) == QColor(config.SCHEMES["Portals Dark"]["ansi"][12])
    assert w._color(backend.RGB_FLAG | 0x0ac81e, True) == QColor("#0ac81e")
    assert w._color(196, True) == QColor("#ff0000")


def test_resize_propagates_to_pty():
    w = term("sleep 0.6; stty size; sleep 0.3", size=(800, 420))
    wait_until(lambda: w.proc is not None, 2)
    w.resize(560, 300)
    rows, cols = w.grid_size()
    assert (rows, cols) != (0, 0)
    assert wait_until(finished(w))
    assert f"{rows} {cols}" in text(w), text(w)


def test_paste_goes_to_pty():
    w = term('read line; echo "got:$line"; sleep 0.2')
    pump(0.3)
    w.paste_text("hello paste\n")
    assert wait_until(finished(w))
    assert "got:hello paste" in text(w)
    # clipboard paste path
    w2 = term('read line; echo "clip:$line"; sleep 0.2')
    pump(0.3)
    QGuiApplication.clipboard().setText("from clipboard\n")
    w2.paste()
    assert wait_until(finished(w2))
    assert "clip:from clipboard" in text(w2)


def test_bracketed_paste_wraps_text():
    w = TerminalWidget(argv=["/bin/true"])
    sent = []
    w.send = sent.append
    w.feed(b"\x1b[?2004h")
    w.paste_text("a\nb")
    assert b"".join(sent) == b"\x1b[200~a\rb\x1b[201~"
    sent.clear()
    w.feed(b"\x1b[?2004l")
    w.paste_text("x")
    assert b"".join(sent) == b"x"


def test_scrollback_after_seq_3000():
    w = term("seq 1 3000; sleep 0.2")
    assert wait_until(finished(w), 20)
    s = w.screen
    assert len(s.history) >= 3000 - s.lines
    lines = w.all_text()
    assert "1" in lines[:3] and "3000" in lines
    w.scroll_to(len(s.history))
    pump(0.05)
    assert w.view_lines()[0].strip() == "1"
    assert w.scrollbar.value() == 0
    w.scroll_to_bottom()
    # mouse wheel scrolls back 3 rows per notch
    ev = QWheelEvent(QPointF(50, 50), QPointF(w.mapToGlobal(QPoint(50, 50))), QPoint(0, 0), QPoint(0, 120),
                     Qt.MouseButton.NoButton, Qt.KeyboardModifier.NoModifier, Qt.ScrollPhase.NoScrollPhase,
                     False)
    QApplication.sendEvent(w, ev)
    assert w.scroll == 3
    # Shift+PgUp scrolls a page
    w.exited = False                  # keys are ignored after exit; test the mapping only
    QTest.keyClick(w, Qt.Key.Key_PageUp, Qt.KeyboardModifier.ShiftModifier)
    assert w.scroll == 3 + s.lines - 1


def test_performance_seq_200000_stays_responsive():
    w = term("seq 1 200000")
    ticks = []
    timer = QTimer()
    timer.setInterval(10)
    timer.timeout.connect(lambda: ticks.append(time.monotonic()))
    timer.start()
    start = time.monotonic()
    worst = 0.0
    end = start + 90
    while not w.exited and time.monotonic() < end:
        t0 = time.monotonic()
        app.processEvents(QEventLoop.ProcessEventsFlag.AllEvents, 50)
        worst = max(worst, time.monotonic() - t0)
        time.sleep(0.001)
    timer.stop()
    elapsed = time.monotonic() - start
    assert w.exited, "seq 1 200000 did not finish in 90 s"
    assert "200000" in w.all_text()[-w.screen.lines - 2:]
    gaps = [b - a for a, b in zip(ticks, ticks[1:])]
    max_gap = max(gaps) if gaps else 0
    print(f"\n  seq 1 200000: {elapsed:.1f}s, longest event-loop turn {worst * 1000:.0f} ms, "
          f"longest timer gap {max_gap * 1000:.0f} ms, {len(ticks)} ticks")
    assert worst < 0.25 and max_gap < 0.3, (worst, max_gap)


def test_yes_flood_can_be_interrupted():
    w = term("yes")
    pump(1.0)
    assert not w.exited
    t0 = time.monotonic()
    QTest.keyClick(w, Qt.Key.Key_C, Qt.KeyboardModifier.ControlModifier)
    assert time.monotonic() - t0 < 0.5
    assert wait_until(finished(w), 10), "Ctrl+C did not stop yes"
    assert w.exit_status != 0
    assert "y" in w.display_lines()[0]


# --------------------------------------------------------------- emulation ---

def test_engine_selection():
    w = TerminalWidget(argv=["/bin/true"])
    if FORCED in ("rust", "python"):
        assert w.term.backend == FORCED, (w.term.backend, FORCED)
    else:
        assert w.term.backend == ("rust" if "rust" in BACKENDS else "python")
    assert backend.choose("python") == "python"
    for name in BACKENDS:
        assert Terminal(10, 2, name).backend == name
    print(f"\n  engine: {backend.describe()}; available: {BACKENDS}")


def test_alternate_screen_restores_main():
    for engine in BACKENDS:
        t = Terminal(20, 5, engine)
        t.feed(b"main text\r\n")
        t.feed(b"\x1b[?1049h\x1b[2J\x1b[Hfull screen app")
        assert t.screen.in_alt_screen
        assert t.screen.row_text(len(t.screen.history)).startswith("full screen app")
        t.feed(b"\x1b[?1049l")
        assert not t.screen.in_alt_screen, engine
        assert t.screen.row_text(len(t.screen.history)).startswith("main text"), engine


def test_private_csi_and_split_sequences():
    for engine in BACKENDS:
        t = Terminal(20, 3, engine)
        t.feed(b"\x1b[>4;1m")             # modifyOtherKeys: must not turn on bold
        t.feed(b"a\x1b[3")
        t.feed(b"2mb\x1b[0m")              # split SGR
        row = cells(t.screen, 0)
        assert not row[0].flags & (backend.BOLD | backend.UNDERLINE), engine
        assert row[1].fg == 2 and row[1].data == "b", engine
        t.feed(b"\x1b[2b")                 # REP: repeat 'b' twice
        assert t.screen.row_text(len(t.screen.history)).startswith("abbb"), engine


def test_utf8_split_wide_chars_and_replies():
    for engine in BACKENDS:
        t = Terminal(10, 3, engine)
        answers = []
        t.screen.respond = answers.append
        for b in "é日本😀x".encode():
            t.feed(bytes([b]))              # every byte in its own chunk
        s = t.screen
        assert s.row_text(len(s.history)) == "é日本😀x  ", (engine, s.row_text(len(s.history)))
        assert s.cursor.x == 8, engine
        row = cells(s, 0)
        assert row[1].data == "日" and row[1].flags & backend.WIDE, engine
        assert row[2].data == "" and row[2].flags & backend.STUB, engine
        runs = s.row_runs(len(s.history))
        assert (1, 3, "日", -1, -1, 0) in runs, (engine, runs)
        t.feed(b"\x1b[2;3H\x1b[6n\x1b[>c\x1b[18t")
        # (the pyte engine answers the secondary DA first: it is handled before parsing)
        assert sorted("".join(answers).split("\x1b")) == sorted(
            "\x1b[2;3R\x1b[>0;10;1c\x1b[8;3;10t".split("\x1b")), (engine, answers)


def test_scroll_region_history_and_resize():
    for engine in BACKENDS:
        t = Terminal(10, 4, engine)
        s = t.screen
        t.feed(b"1\r\n2\r\n3\r\n4\x1b[2;3r\x1b[3;1H\nX")
        assert len(s.history) == 0, engine
        assert [s.row_text(i).rstrip() for i in range(4)] == ["1", "3", "X", "4"], engine
        t.feed(b"\x1b[r\x1b[4;1H\n\n")
        assert len(s.history) == 2 and s.take_history_added() == 2, engine
        assert s.row_text(0).rstrip() == "1", engine
        s.resize(2, 10)                 # (lines, columns) like pyte
        assert (s.lines, s.columns) == (2, 10), engine
        assert len(s.history) == 4 and s.cursor.y == 1, engine
        s.resize(6, 5)
        assert len(s.history) == 0 and s.cursor.y == 5, engine
        assert s.row_text(0) == "1    ", engine
        t.feed(b"\x1b]2;Hello\x07")
        assert s.take_title() == "Hello" and s.take_title() is None, engine
        assert s.take_dirty() and not s.take_dirty(), engine


PARITY_CORPUS = [
    b"plain text\r\nsecond line\r\n",
    b"\x1b[1;31mbold red\x1b[0m \x1b[4;32munder\x1b[24m\x1b[0m \x1b[7mrev\x1b[27m\r\n",
    b"\x1b[38;5;123mpal\x1b[48;2;1;2;3mtc\x1b[0m\x1b[3mit\x1b[23m\x1b[9mst\x1b[0m\r\n",
    b"tab\there\tx\r\n\x1b[5;5Hpos\x1b[2Aup\x1b[3Cfwd\x1b[1Gcol1",
    b"\x1b[10;1H" + b"".join(b"line %d\r\n" % i for i in range(30)),
    # (xterm homes the cursor on CSI r, pyte does not: position it afterwards)
    b"\x1b[3;8r\x1b[5;1Hregion\x1b[8;1H\n\n\nend\x1b[r\x1b[12;1H",
    b"\x1b[2;1H\x1b[2L\x1b[4;1H\x1b[M\x1b[1;3H\x1b[2P\x1b[1;1H\x1b[3@",
    b"\x1b[6;4H\x1b[K\x1b[7;4H\x1b[1K\x1b[8;1Hxxxxxxxx\x1b[8;3H\x1b[2X",
    b"\x1b[?1049h\x1b[Halt screen\x1b[?1049l after",
    "\r\nunicode: é ü 日本語 ok\r\n".encode(),
    b"wrap " + b"0123456789" * 5 + b"\r\n",
    b"\x1b7\x1b[1;1Hsaved\x1b8restored\x1b[s\x1b[2;2H\x1b[u!",
]


def test_engines_agree():
    if len(BACKENDS) < 2:
        print("\n  (only one engine available: parity not checked)")
        return
    terms = {e: Terminal(32, 12, e) for e in BACKENDS}
    for chunk in PARITY_CORPUS:
        for t in terms.values():
            t.feed(chunk)
        py, rs = terms["python"].screen, terms["rust"].screen
        assert len(py.history) == len(rs.history), chunk
        assert (py.cursor.x, py.cursor.y) == (rs.cursor.x, rs.cursor.y), chunk
        for i in range(py.total_rows()):
            assert py.row_text(i) == rs.row_text(i), (chunk, i, py.row_text(i), rs.row_text(i))
            assert py.row_runs(i) == rs.row_runs(i) or [
                (a, b, t, backend.color_hex(f), backend.color_hex(g), fl)
                for a, b, t, f, g, fl in py.row_runs(i)] == [
                (a, b, t, backend.color_hex(f), backend.color_hex(g), fl)
                for a, b, t, f, g, fl in rs.row_runs(i)], (chunk, i, py.row_runs(i), rs.row_runs(i))


def test_keyboard_mapping():
    K, M = Qt.Key, Qt.KeyboardModifier
    kb = keys.key_to_bytes
    assert kb(K.Key_Up, M.NoModifier) == b"\x1b[A"
    assert kb(K.Key_Up, M.NoModifier, app_cursor=True) == b"\x1bOA"
    assert kb(K.Key_Up, M.ControlModifier) == b"\x1b[1;5A"
    assert kb(K.Key_Home, M.NoModifier) == b"\x1b[H"
    assert kb(K.Key_End, M.NoModifier, app_cursor=True) == b"\x1bOF"
    assert kb(K.Key_PageUp, M.NoModifier) == b"\x1b[5~"
    assert kb(K.Key_Delete, M.ShiftModifier) == b"\x1b[3;2~"
    assert kb(K.Key_F1, M.NoModifier) == b"\x1bOP"
    assert kb(K.Key_F5, M.NoModifier) == b"\x1b[15~"
    assert kb(K.Key_F12, M.ControlModifier) == b"\x1b[24;5~"
    assert kb(K.Key_C, M.ControlModifier, "\x03") == b"\x03"
    assert kb(K.Key_A, M.ControlModifier, "") == b"\x01"
    assert kb(K.Key_X, M.AltModifier, "x") == b"\x1bx"
    assert kb(K.Key_Backspace, M.NoModifier, "\x08") == b"\x7f"
    assert kb(K.Key_Return, M.NoModifier, "\r") == b"\r"
    assert kb(K.Key_Tab, M.NoModifier, "\t") == b"\t"
    assert kb(K.Key_Backtab, M.ShiftModifier, "") == b"\x1b[Z"
    assert kb(K.Key_Space, M.ControlModifier, "") == b"\x00"
    assert kb(K.Key_E, M.NoModifier, "é") == "é".encode()
    assert kb(K.Key_Shift, M.ShiftModifier, "") is None


def test_keys_reach_pty_via_widget():
    w = term("stty -echo; read line; echo \"typed:$line\"; sleep 0.2")
    pump(0.3)
    QTest.keyClicks(w, "abc")
    QTest.keyClick(w, Qt.Key.Key_Tab)       # must not move the focus away
    QTest.keyClick(w, Qt.Key.Key_Return)
    assert wait_until(finished(w))
    assert "typed:abc" in text(w)


def test_selection_word_line_and_copy():
    w = TerminalWidget(argv=["/bin/true"])
    w.resize(600, 300)
    w.feed(b"hello /usr/share/doc world\r\nsecond line here\r\n")
    w.select_word_at(0, 9)
    assert w.selected_text() == "/usr/share/doc"
    w.select_line_at(1)
    assert w.selected_text() == "second line here"
    w.copy()
    assert QGuiApplication.clipboard().text() == "second line here"
    w.select_all()
    assert w.selected_text() == "hello /usr/share/doc world\nsecond line here"
    w.clear_selection()
    assert not w.has_selection()
    # drag with the mouse over "hello"
    y = int(6 + w.ch / 2)
    QTest.mousePress(w, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier, QPoint(7, y))
    QTest.mouseMove(w, QPoint(int(6 + 5 * w.cw) + 1, y))
    QTest.mouseRelease(w, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier,
                       QPoint(int(6 + 5 * w.cw) + 1, y))
    assert w.selected_text() == "hello"


def test_mouse_reporting_sgr():
    w = TerminalWidget(argv=["/bin/true"])
    w.resize(600, 300)
    sent = []
    w.send = sent.append
    w.feed(b"\x1b[?1000h\x1b[?1006h")
    pos = QPoint(int(6 + 4.5 * w.cw), int(6 + 2.5 * w.ch))
    QTest.mousePress(w, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier, pos)
    QTest.mouseRelease(w, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier, pos)
    assert sent[0] == b"\x1b[<0;5;3M" and sent[1] == b"\x1b[<0;5;3m", sent
    sent.clear()
    w.feed(b"\x1b[?1006l")
    QTest.mousePress(w, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier, pos)
    assert sent[0] == bytes([27, 91, 77, 32, 33 + 4, 33 + 2])
    # Shift bypasses reporting and selects
    sent.clear()
    QTest.mouseRelease(w, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier, pos)
    w.feed(b"\x1b[?1000l")
    assert not w.screen.mouse_mode()


# ---------------------------------------------------------------- window ---

def make_window(**kw):
    win = tapp.TerminalWindow(**kw)
    win.resize(1000, 600)
    win.show()
    _open.extend([])
    return win


def test_tabs_open_close_and_confirm():
    os.environ["SHELL"] = "/bin/sh"
    win = make_window(cwd=HOME)
    assert win.windowTitle() == "Terminal"
    assert win.tabbar.count() == 1
    first = win.current()
    assert wait_until(lambda: first.proc is not None, 3)
    QTest.keyClick(first, Qt.Key.Key_T, Qt.KeyboardModifier.ControlModifier | Qt.KeyboardModifier.ShiftModifier)
    assert win.tabbar.count() == 2
    second = win.current()
    assert second is not first
    win.new_tab()
    assert win.tabbar.count() == 3
    win.set_current_index(0)
    assert win.current() is first
    # a running program asks before closing
    second.send(b"sleep 30\r")
    assert wait_until(second.has_running_job, 5)
    asked = []
    tapp.ask_yes_no = lambda *a, **k: asked.append(a) or False
    assert not win.close_tab(second)
    assert win.tabbar.count() == 3 and asked
    tapp.ask_yes_no = lambda *a, **k: True
    assert win.close_tab(second)
    assert win.tabbar.count() == 2
    # Ctrl+Shift+W closes the current tab (an idle shell: no question)
    asked.clear()
    tapp.ask_yes_no = lambda *a, **k: asked.append(a) or False
    win.set_current_index(1)
    third = win.current()
    # wait until its shell is up and idle (slow CI machines are still starting
    # it, and the shell runs short jobs while it starts); if a start-up job was
    # still running at the key press, the tab asks (answered "no") and stays,
    # so try again
    for _attempt in range(3):
        assert wait_until(lambda: third.proc is not None and not third.has_running_job(), 10)
        pump(0.3)
        asked.clear()
        QTest.keyClick(third, Qt.Key.Key_W,
                       Qt.KeyboardModifier.ControlModifier | Qt.KeyboardModifier.ShiftModifier)
        if wait_until(lambda: win.tabbar.count() == 1, 5):
            break
    assert win.tabbar.count() == 1, (win.tabbar.count(), asked)
    assert not asked
    # `exit` in the last tab closes the window
    first.send(b"exit\r")
    assert wait_until(lambda: not win.isVisible(), 5)
    tapp.ask_yes_no = lambda *a, **k: True


def test_title_from_osc_and_cwd():
    win = make_window(cwd=HOME)
    t = win.current()
    assert wait_until(lambda: t.proc is not None, 3)
    pump(0.3)
    win.refresh_titles()
    assert win.tabbar.tabText(0) == "~"
    t.send(b"printf '\\033]0;My Title\\007'\r")
    assert wait_until(lambda: win.tabbar.tabText(0) == "My Title", 5), win.tabbar.tabText(0)
    t.send(b"printf '\\033]2;Second\\033\\\\'\r")
    assert wait_until(lambda: win.tabbar.tabText(0) == "Second", 5), win.tabbar.tabText(0)
    win.close()


def test_failed_command_keeps_tab_with_message():
    win = make_window(command=["/bin/sh", "-c", "echo boom; exit 3"], cwd=HOME)
    t = win.current()
    assert wait_until(lambda: t.exited, 5)
    pump(0.1)
    assert "exited with code 3" in text(t)
    assert win.tabbar.count() == 1
    QTest.keyClick(t, Qt.Key.Key_Return)
    assert wait_until(lambda: not win.isVisible(), 3)


def test_zoom_and_settings_saved():
    win = make_window(cwd=HOME)
    t = win.current()
    size0 = t.font_size
    cols0 = t.grid_size()[1]
    win.zoom(2)
    assert t.font_size == size0 + 2 and t.grid_size()[1] < cols0
    win.zoom(0)
    assert t.font_size == config.load()["font_size"]
    win.apply_settings({"scheme": "Portals Light", "font_size": 13, "cursor_blink": False})
    with open(config.config_path()) as f:
        saved = json.load(f)
    assert saved["scheme"] == "Portals Light" and saved["font_size"] == 13
    assert t.c_bg == QColor(config.SCHEMES["Portals Light"]["background"])
    assert t.font_size == 13
    win.apply_settings({"scheme": "Portals Dark", "font_size": 11, "cursor_blink": True})
    win.close()


def test_cli_args():
    a = tapp.parse_args(["--workdir", "/tmp", "-e", "htop", "-d", "5"])
    assert a.workdir == "/tmp" and a.command == ["htop", "-d", "5"]
    from portals.terminal import ptyproc
    assert ptyproc.command_from_args(["echo hi there"]) == ["/bin/sh", "-c", "echo hi there"]
    assert ptyproc.command_from_args(["ls", "-l"]) == ["ls", "-l"]


# ------------------------------------------------------------- screenshots ---

def _demo_dir():
    d = os.path.join(HOME, "projects")
    os.makedirs(d, exist_ok=True)
    for sub in ("docs", "src", "music"):
        os.makedirs(os.path.join(d, sub), exist_ok=True)
    for name in ("notes.txt", "README.md", "photo.png", "song.mp3", "backup.tar.gz", "setup.deb"):
        with open(os.path.join(d, name), "w") as f:
            f.write("x" * 100)
    script = os.path.join(d, "build.sh")
    with open(script, "w") as f:
        f.write("#!/bin/sh\n")
    os.chmod(script, 0o755)
    if not os.path.exists(os.path.join(d, "latest")):
        os.symlink("notes.txt", os.path.join(d, "latest"))
    return d


def _show_cursor(win):
    """Offscreen windows blink like real ones: freeze the cursor on."""
    t = win.current()
    QTest.mouseMove(t, QPoint(t.width() // 2, t.height() - 20))   # no hover on the tab strip
    for i in range(win.tabbar.count()):
        btn = win.tabbar.tabButton(i, win.tabbar.ButtonPosition.RightSide)
        QApplication.sendEvent(btn, QEvent(QEvent.Type.Leave))
        btn.setAttribute(Qt.WidgetAttribute.WA_UnderMouse, False)
    t._blink_timer.stop()
    t._blink_on = True
    t.update()
    pump(0.05)


def _bash_window(cmds, cwd):
    os.environ["SHELL"] = "/bin/bash"
    os.environ["PS1"] = ("\\[\\e[1;32m\\]alex@portals\\[\\e[0m\\]:\\[\\e[1;34m\\]\\w\\[\\e[0m\\]$ ")
    win = tapp.TerminalWindow(command=["/bin/bash", "--norc", "--noprofile", "-i"], cwd=cwd)
    win.resize(1000, 600)
    win.show()
    win.activateWindow()
    t = win.current()
    wait_until(lambda: t.proc is not None, 3)
    pump(0.4)
    for c in cmds:
        t.send(c.encode() + b"\r")
        pump(0.35)
    t.setFocus()
    pump(0.3)
    return win


def test_screenshot_main():
    d = _demo_dir()
    win = _bash_window(['eval "$(dircolors -b)"; clear',
                        "ls -l --color=auto --time-style=+%b\\ %d",
                        "ls --color=auto -A",
                        "for i in $(seq 16 51); do printf '\\e[48;5;%sm  ' $i; done; printf '\\e[0m\\n'",
                        "printf '\\e[1mbold\\e[0m \\e[3mitalic\\e[0m \\e[4munderline\\e[0m "
                        "\\e[7mreverse\\e[0m \\e[38;2;232;115;26mtruecolor pumpkin\\e[0m\\n'"], d)
    t = win.current()
    win.refresh_titles()
    _show_cursor(win)
    assert "alex@portals" in text(t)
    win.grab().save(os.path.join(SCREENS, "main.png"))
    win._closing_all = True
    win.close()


def test_screenshot_tabs():
    d = _demo_dir()
    win = _bash_window(["printf '\\e]0;alex@portals: ~/projects\\a'"], d)
    t2 = win.new_tab(command=["/bin/bash", "--norc", "--noprofile", "-i"], cwd=HOME)
    wait_until(lambda: t2.proc is not None, 3)
    pump(0.4)
    t3 = win.new_tab(command=["/bin/bash", "--norc", "--noprofile", "-i"], cwd="/usr/share")
    wait_until(lambda: t3.proc is not None, 3)
    pump(0.4)
    t3.send(b"printf '\\e]0;System monitor\\a'\r")
    pump(0.2)
    t2.send(b"printf '\\e]0;apt install\\a'; clear\r")
    pump(0.2)
    win.set_current_index(1)
    t2.send(b"for c in 31 32 33 34 35 36; do printf '\\e[1;%sm%-12s\\e[0m' $c \"colour $c\"; done; echo\r")
    t2.send(b"printf 'Reading package lists... \\e[32mDone\\e[0m\\nBuilding dependency tree... "
            b"\\e[32mDone\\e[0m\\n\\e[33mW:\\e[0m 1 package can be upgraded.\\n'\r")
    pump(0.6)
    win.refresh_titles()
    _show_cursor(win)
    assert win.tabbar.count() == 3
    assert win.tabbar.tabText(2) == "System monitor"
    win.grab().save(os.path.join(SCREENS, "tabs.png"))
    win._closing_all = True
    win.close()


def test_screenshot_settings():
    dlg = tapp.SettingsDialog(config.load())
    dlg.resize(460, 420)
    dlg.show()
    pump(0.2)
    assert dlg.values()["scheme"] in config.SCHEMES
    dlg.grab().save(os.path.join(SCREENS, "settings.png"))
    dlg.scheme.setCurrentText("Portals Light")
    pump(0.1)
    dlg.grab().save(os.path.join(SCREENS, "settings-light.png"))
    dlg.close()


if __name__ == "__main__":
    tests = [(k, v) for k, v in sorted(globals().items(), key=lambda kv: kv[1].__code__.co_firstlineno
                                       if callable(kv[1]) and hasattr(kv[1], "__code__") else 0)
             if k.startswith("test_") and callable(v)]
    failed = 0
    for name, fn in tests:
        t0 = time.monotonic()
        try:
            fn()
            print(f"ok    {name} ({time.monotonic() - t0:.1f}s)")
        except Exception as e:  # noqa: BLE001
            failed += 1
            import traceback
            traceback.print_exc()
            print(f"FAIL  {name}: {e}")
    teardown_module()
    print(f"{len(tests) - failed}/{len(tests)} passed")
    sys.exit(1 if failed else 0)
