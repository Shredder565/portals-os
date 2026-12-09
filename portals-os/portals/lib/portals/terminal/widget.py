"""TerminalWidget: one terminal (a pty child + pyte screen), painted with
QPainter.  Output is read in small slices with a time budget so floods
(`yes`, `cat bigfile`) never block the UI, and painting is throttled to
about 60 frames per second (only the rows that changed are repainted)."""
import itertools
import math
import os
import time

from PySide6.QtCore import QPointF, QRect, QRectF, QSocketNotifier, Qt, QTimer, Signal
from PySide6.QtGui import QColor, QFont, QFontDatabase, QFontMetricsF, QGuiApplication, QPainter, QPen
from PySide6.QtWidgets import QApplication, QScrollBar, QWidget

from . import config
from .backend import (BOLD, BRACKETED_PASTE, DECCKM, ITALIC, MOUSE_ANY, MOUSE_BUTTON, MOUSE_SGR,
                      MOUSE_X10, REVERSE, STRIKE, UNDERLINE, XTERM_256, make_terminal)
from .keys import key_to_bytes
from .ptyproc import PtyProcess, child_env, shell_command

READ_CHUNK = 4096
SLICE_SECONDS = 0.010           # output processing per event-loop turn
FRAME_MS = 16                   # at most ~60 repaints a second
WORD_DELIMITERS = set(" \t()[]{}<>'\"`|;,│")
PAD = 6


def pick_font_family(preferred=""):
    families = set(QFontDatabase.families())
    for fam in ((preferred,) if preferred else ()) + config.FONT_FAMILIES:
        if fam and fam in families:
            return fam
    return QFontDatabase.systemFont(QFontDatabase.SystemFont.FixedFont).family()


class TerminalWidget(QWidget):
    titleChanged = Signal(str)
    finished = Signal(int)              # exit status of the child
    closeRequested = Signal()           # Enter pressed after the child ended
    menuRequested = Signal(object)      # global QPoint
    selectionChanged = Signal()

    def __init__(self, conf=None, argv=None, cwd=None, parent=None, font_size=None, is_shell=None):
        super().__init__(parent)
        self.conf = dict(conf or config.load())
        self.argv = list(argv) if argv else shell_command()
        self.is_shell = (not argv) if is_shell is None else is_shell
        self.cwd = cwd or os.getcwd()
        self.term = make_terminal(80, 24)
        self.screen = self.term.screen
        self.screen.respond = lambda s: self.send(s.encode("utf-8"))
        self.proc = None
        self.exited = False
        self.exit_status = None
        self.scroll = 0                 # rows scrolled back into the history
        self.sel_start = self.sel_end = None   # (absolute row, column)
        self._sel_mode = "char"
        self._dragging = False
        self._last_dclick = 0.0
        self._wbuf = bytearray()
        self._wheel_accum = 0
        self._mouse_down_button = None
        self._last_cursor_row = None
        self._blink_on = True
        self._last_title = ""
        self._font_size = font_size or self.conf["font_size"]

        self.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
        self.setAttribute(Qt.WidgetAttribute.WA_OpaquePaintEvent)
        self.setAttribute(Qt.WidgetAttribute.WA_InputMethodEnabled)
        self.setCursor(Qt.CursorShape.IBeamCursor)
        self.setMinimumSize(120, 60)

        self.scrollbar = QScrollBar(Qt.Orientation.Vertical, self)
        self.scrollbar.setCursor(Qt.CursorShape.ArrowCursor)
        self.scrollbar.setRange(0, 0)
        self.scrollbar.valueChanged.connect(self._on_scrollbar)
        self.scrollbar.setFocusPolicy(Qt.FocusPolicy.NoFocus)

        self._pump_timer = QTimer(self)
        self._pump_timer.setSingleShot(True)
        self._pump_timer.setInterval(0)
        self._pump_timer.timeout.connect(self._pump)
        self._paint_timer = QTimer(self)
        self._paint_timer.setSingleShot(True)
        self._paint_timer.setInterval(FRAME_MS)
        self._paint_timer.timeout.connect(self._flush_paint)
        self._blink_timer = QTimer(self)
        self._blink_timer.setInterval(530)
        self._blink_timer.timeout.connect(self._blink)
        self._poll_timer = QTimer(self)
        self._poll_timer.setInterval(400)
        self._poll_timer.timeout.connect(self._poll_child)
        self._read_notifier = None
        self._write_notifier = None

        self.apply_settings(self.conf, self._font_size)

    # ------------------------------------------------------------ settings ---
    def apply_settings(self, conf, font_size=None):
        self.conf = dict(conf)
        if font_size:
            self._font_size = font_size
        scheme = config.SCHEMES.get(conf.get("scheme"), config.SCHEMES[config.DEFAULT_SCHEME])
        self.scheme = scheme
        self.c_bg = QColor(scheme["background"])
        self.c_fg = QColor(scheme["foreground"])
        self.c_cursor = QColor(scheme["cursor"])
        self.c_cursor_text = QColor(scheme["cursor_text"])
        self.c_sel = QColor(scheme["selection"])
        self.ansi = [QColor(c) for c in scheme["ansi"]]
        self._ccache = {}
        self._set_font(conf.get("font_family", ""), self._font_size)
        fg = self.c_fg
        self.scrollbar.setStyleSheet(
            "QScrollBar:vertical { background: %s; width: 10px; margin: 2px 1px 2px 1px; border: none; }"
            "QScrollBar::handle:vertical { background: rgba(%d,%d,%d,70); border-radius: 4px; min-height: 28px; }"
            "QScrollBar::handle:vertical:hover { background: rgba(%d,%d,%d,130); }"
            "QScrollBar::add-line, QScrollBar::sub-line { height: 0; border: none; background: none; }"
            "QScrollBar::add-page, QScrollBar::sub-page { background: none; }"
            % (self.c_bg.name(), fg.red(), fg.green(), fg.blue(), fg.red(), fg.green(), fg.blue()))
        if conf.get("cursor_blink", True) and self.hasFocus():
            self._blink_timer.start()
        elif not conf.get("cursor_blink", True):
            self._blink_timer.stop()
            self._blink_on = True
        self._layout()
        self.update()

    def _set_font(self, family, size):
        fam = pick_font_family(family)
        base = QFont(fam)
        base.setPointSizeF(size)
        base.setStyleHint(QFont.StyleHint.Monospace)
        base.setFixedPitch(True)
        base.setKerning(False)
        base.setHintingPreference(QFont.HintingPreference.PreferFullHinting)
        self.fonts = {}
        for bold, italic in itertools.product((False, True), (False, True)):
            f = QFont(base)
            f.setBold(bold)
            f.setItalic(italic)
            self.fonts[(bold, italic)] = f
        fm = QFontMetricsF(base)
        self.cw = max(1.0, fm.horizontalAdvance("M"))
        self.ch = max(1, math.ceil(fm.lineSpacing()))
        self.ascent = fm.ascent() + (self.ch - fm.height()) / 2
        self.font_family = fam
        self.setFont(base)

    @property
    def font_size(self):
        return self._font_size

    def set_font_size(self, size):
        size = max(6, min(40, size))
        if size != self._font_size:
            self._font_size = size
            self._set_font(self.conf.get("font_family", ""), size)
            self._layout()
            self.update()

    # --------------------------------------------------------------- process ---
    def start(self):
        if self.proc is not None:
            return
        self._layout()
        self.proc = PtyProcess(self.argv, cwd=self.cwd, env=child_env(),
                               rows=self.screen.lines, cols=self.screen.columns)
        self.proc.is_shell = self.is_shell
        self._read_notifier = QSocketNotifier(self.proc.fd, QSocketNotifier.Type.Read, self)
        self._read_notifier.activated.connect(self._on_readable)
        self._write_notifier = QSocketNotifier(self.proc.fd, QSocketNotifier.Type.Write, self)
        self._write_notifier.setEnabled(False)
        self._write_notifier.activated.connect(self._flush_write)
        self._poll_timer.start()

    def showEvent(self, ev):
        super().showEvent(ev)
        if self.proc is None:
            self.start()

    def close_process(self):
        self._poll_timer.stop()
        self._pump_timer.stop()
        for n in (self._read_notifier, self._write_notifier):
            if n is not None:
                n.setEnabled(False)
        if self.proc is not None:
            self.proc.close(kill=True)

    def has_running_job(self):
        return self.proc is not None and not self.exited and self.proc.has_running_job()

    def running_job_name(self):
        if self.proc is None:
            return ""
        return self.proc.process_name()

    def current_dir(self):
        if self.proc is not None and not self.exited:
            d = self.proc.cwd()
            if d:
                return d
        return self.cwd

    def _on_readable(self):
        self._read_notifier.setEnabled(False)
        self._pump()

    def _pump(self):
        proc = self.proc
        if proc is None or proc.fd < 0:
            return
        deadline = time.monotonic() + SLICE_SECONDS
        got = False
        while True:
            data = proc.read(READ_CHUNK)
            if data is None:
                self._read_notifier.setEnabled(True)
                break
            if not data:
                self._on_eof()
                break
            self.term.feed(data)
            got = True
            if time.monotonic() >= deadline:
                self._pump_timer.start()        # continue after other events
                break
        if got:
            self._after_output()

    def feed(self, data):
        """Show bytes as if the program had written them."""
        self.term.feed(data)
        self._after_output()

    def _after_output(self):
        s = self.screen
        added = s.take_history_added()
        if added:
            if self.scroll:
                self.scroll = min(self.scroll + added, len(s.history))
                self._full_repaint = True
        self._blink_on = True
        if not self._paint_timer.isActive():
            self._paint_timer.start()

    def _on_eof(self):
        if self._read_notifier is not None:
            self._read_notifier.setEnabled(False)
        self._poll_child(force_wait=True)

    def _poll_child(self, force_wait=False):
        proc = self.proc
        if proc is None or self.exited:
            return
        status = proc.poll()
        if status is None and force_wait:
            # the terminal closed: the child is ending; check again shortly
            QTimer.singleShot(30, self, self._poll_child_after_eof)
            return
        if status is None:
            return
        # drain what is left, then report
        for _ in range(256):
            data = proc.read(READ_CHUNK)
            if not data:
                break
            self.term.feed(data)
        self._after_output()
        self._finish(status)

    def _poll_child_after_eof(self):
        self._poll_child(force_wait=self.proc is not None and self.proc.poll() is None)

    def _finish(self, status):
        if self.exited:
            return
        self.exited = True
        self.exit_status = status
        self._poll_timer.stop()
        self._blink_timer.stop()
        for n in (self._read_notifier, self._write_notifier):
            if n is not None:
                n.setEnabled(False)
        if self.proc is not None:
            self.proc.close(kill=False)
        self.update()
        self.finished.emit(status)

    def show_exit_message(self, status):
        msg = (f"\r\n\x1b[0;2m[process exited with code {status}"
               " — press Enter to close this tab]\x1b[0m\r\n")
        self.feed(msg.encode())

    # ----------------------------------------------------------------- input ---
    def send(self, data):
        if self.proc is None or self.exited or not data:
            return
        self._wbuf += data
        self._flush_write()

    def _flush_write(self):
        if self.proc is None or self.proc.fd < 0:
            self._wbuf.clear()
            return
        while self._wbuf:
            n = self.proc.write(bytes(self._wbuf[:65536]))
            if n <= 0:
                break
            del self._wbuf[:n]
        if self._write_notifier is not None:
            self._write_notifier.setEnabled(bool(self._wbuf))

    def paste_text(self, text):
        if not text:
            return
        text = text.replace("\r\n", "\r").replace("\n", "\r")
        if BRACKETED_PASTE in self.screen.mode:
            text = "\x1b[200~" + text.replace("\x1b[201~", "") + "\x1b[201~"
        self.scroll_to_bottom()
        self.send(text.encode("utf-8", "replace"))

    def paste(self):
        self.paste_text(QGuiApplication.clipboard().text())

    def paste_selection(self):
        cb = QGuiApplication.clipboard()
        text = cb.text(cb.Mode.Selection) if cb.supportsSelection() else ""
        self.paste_text(text or cb.text())

    def event(self, ev):
        # Tab/Backtab must reach keyPressEvent instead of moving the focus
        if ev.type() == ev.Type.KeyPress and ev.key() in (Qt.Key.Key_Tab, Qt.Key.Key_Backtab):
            self.keyPressEvent(ev)
            return True
        return super().event(ev)

    def focusNextPrevChild(self, _next):
        return False

    def keyPressEvent(self, ev):
        key = ev.key()
        mods = ev.modifiers()
        shift = bool(mods & Qt.KeyboardModifier.ShiftModifier)
        ctrl = bool(mods & Qt.KeyboardModifier.ControlModifier)
        if self.exited:
            if key in (Qt.Key.Key_Return, Qt.Key.Key_Enter, Qt.Key.Key_Escape):
                self.closeRequested.emit()
            return
        if shift and not ctrl and key in (Qt.Key.Key_PageUp, Qt.Key.Key_PageDown):
            page = max(1, self.screen.lines - 1)
            self.scroll_by(page if key == Qt.Key.Key_PageUp else -page)
            return
        if shift and ctrl and key in (Qt.Key.Key_Home, Qt.Key.Key_End, Qt.Key.Key_Up, Qt.Key.Key_Down):
            if key == Qt.Key.Key_Home:
                self.scroll_to(len(self.screen.history))
            elif key == Qt.Key.Key_End:
                self.scroll_to_bottom()
            else:
                self.scroll_by(1 if key == Qt.Key.Key_Up else -1)
            return
        if ctrl and not shift and key == Qt.Key.Key_C and self.has_selection():
            self.copy()                 # like Windows Terminal: Ctrl+C copies a selection
            self.clear_selection()
            return
        if shift and key == Qt.Key.Key_Insert:
            self.paste()
            return
        data = key_to_bytes(key, mods, ev.text(), app_cursor=DECCKM in self.screen.mode)
        if data:
            self.scroll_to_bottom()
            if self.has_selection():
                self.clear_selection()
            self.send(data)
            self._blink_on = True
            if self._blink_timer.isActive():
                self._blink_timer.start()
            self._update_cursor()

    def inputMethodEvent(self, ev):
        if ev.commitString():
            self.send(ev.commitString().encode("utf-8"))
        ev.accept()

    def inputMethodQuery(self, query):
        if query == Qt.InputMethodQuery.ImCursorRectangle:
            return self._cursor_rect()
        return super().inputMethodQuery(query)

    # ----------------------------------------------------------- geometry ---
    def text_rect(self):
        return QRect(0, 0, self.width() - self.scrollbar.width(), self.height())

    def _layout(self):
        sbw = 12
        self.scrollbar.setGeometry(self.width() - sbw, 0, sbw, self.height())
        cols = max(2, int((self.width() - sbw - 2 * PAD) / self.cw))
        rows = max(1, int((self.height() - 2 * PAD) / self.ch))
        if (rows, cols) != (self.screen.lines, self.screen.columns):
            self.screen.resize(rows, cols)
            if self.proc is not None:
                self.proc.resize(rows, cols)
            self.scroll = min(self.scroll, len(self.screen.history))
        self._update_scrollbar()

    def resizeEvent(self, ev):
        super().resizeEvent(ev)
        self._layout()
        self.update()

    def grid_size(self):
        return self.screen.lines, self.screen.columns

    def _cell_at(self, pos, edge=False):
        """(view row, column) under a point; with edge=True the column is the
        nearest boundary between cells (for selections)."""
        fx = (pos.x() - PAD) / self.cw
        if edge:
            col = max(0, min(int(fx + 0.5), self.screen.columns))
        else:
            col = max(0, min(int(fx), self.screen.columns - 1))
        row = max(0, min(int((pos.y() - PAD) // self.ch), self.screen.lines - 1))
        return row, col

    def _row_rect(self, r0, r1=None):
        r1 = r0 if r1 is None else r1
        return QRect(0, PAD + r0 * self.ch, self.width() - self.scrollbar.width(),
                     (r1 - r0 + 1) * self.ch)

    def _cursor_rect(self):
        c = self.screen.cursor
        r = c.y + self.scroll
        x = min(c.x, self.screen.columns - 1)
        return QRect(int(PAD + x * self.cw), PAD + r * self.ch, math.ceil(self.cw), self.ch)

    # ---------------------------------------------------------- scrolling ---
    def scroll_to(self, n):
        n = max(0, min(int(n), len(self.screen.history)))
        if n != self.scroll:
            self.scroll = n
            self._update_scrollbar()
            self.update()

    def scroll_by(self, n):
        self.scroll_to(self.scroll + n)

    def scroll_to_bottom(self):
        self.scroll_to(0)

    def _update_scrollbar(self):
        h = len(self.screen.history)
        sb = self.scrollbar
        sb.blockSignals(True)
        sb.setRange(0, h)
        sb.setPageStep(self.screen.lines)
        sb.setValue(h - self.scroll)
        sb.blockSignals(False)
        sb.setVisible(h > 0)            # the space stays reserved (no column change)

    def _on_scrollbar(self, value):
        self.scroll_to(len(self.screen.history) - value)

    # ----------------------------------------------------------- painting ---
    _full_repaint = False

    def _flush_paint(self):
        s = self.screen
        dirty = s.take_dirty()
        rows = set()
        if self._full_repaint or (self.scroll and dirty):
            self._full_repaint = False
            self.update()
        elif dirty:
            rows = {y for y in dirty if 0 <= y < s.lines}
        cur = s.cursor.y + self.scroll
        if self._last_cursor_row is not None:
            rows.add(self._last_cursor_row)
        rows.add(cur)
        if len(rows) > s.lines // 2:
            self.update(self.text_rect())
        else:
            for r in sorted(rows):
                if 0 <= r < s.lines:
                    self.update(self._row_rect(r))
        self._update_scrollbar()
        title = s.take_title()
        if title is not None:
            self.titleChanged.emit(title)

    def _update_cursor(self):
        if not self._paint_timer.isActive():
            self._paint_timer.start()

    def _blink(self):
        self._blink_on = not self._blink_on
        r = self.screen.cursor.y + self.scroll
        if 0 <= r < self.screen.lines:
            self.update(self._row_rect(r))

    def focusInEvent(self, ev):
        super().focusInEvent(ev)
        self._blink_on = True
        if self.conf.get("cursor_blink", True) and not self.exited:
            self._blink_timer.start()
        self._update_cursor()

    def focusOutEvent(self, ev):
        super().focusOutEvent(ev)
        self._blink_timer.stop()
        self._blink_on = True
        self._update_cursor()

    def _color(self, value, fg, bold=False):
        """QColor of an engine colour value: -1 default, 0-255 palette
        (0-15 from the scheme), else 0x1000000 | 0xRRGGBB."""
        key = (value, fg, bold)
        c = self._ccache.get(key)
        if c is None:
            if value < 0:
                c = self.c_fg if fg else self.c_bg
            elif value < 16:
                i = value + 8 if (bold and fg and value < 8) else value
                c = self.ansi[i]        # bold text uses the bright colour
            elif value < 256:
                c = QColor("#" + XTERM_256[value])
            else:
                c = QColor("#%06x" % (value & 0xFFFFFF))
            self._ccache[key] = c
        return c

    def _selection_span(self):
        """(start, end) in absolute (row, col), ordered, or None."""
        if self.sel_start is None or self.sel_end is None or self.sel_start == self.sel_end:
            return None
        a, b = sorted((self.sel_start, self.sel_end))
        return a, b

    def paintEvent(self, ev):
        p = QPainter(self)
        rect = ev.rect()
        p.fillRect(rect, self.c_bg)
        s = self.screen
        ch, cw = self.ch, self.cw
        first = max(0, (rect.top() - PAD) // ch)
        last = min(s.lines - 1, (rect.bottom() - PAD) // ch)
        top = len(s.history) - self.scroll       # combined index of view row 0
        base_abs = s.history_dropped + top
        span = self._selection_span()
        cols = s.columns
        for r in range(first, last + 1):
            runs = s.row_runs(top + r)
            sel = None
            if span:
                a = base_abs + r
                (sr, sc), (er, ec) = span
                if sr <= a <= er:
                    sel = (sc if a == sr else 0, ec if a == er else cols)
            if runs or sel:
                self._paint_row(p, PAD + r * ch, runs, sel)
        # cursor
        cur = s.cursor
        cur_row = cur.y + self.scroll
        self._last_cursor_row = cur_row
        if (not cur.hidden and not self.exited and 0 <= cur_row < s.lines
                and first <= cur_row <= last):
            x = min(cur.x, cols - 1)
            text, flags, wide = s.cursor_cell()
            cr = QRectF(PAD + x * cw, PAD + cur_row * ch, cw * (2 if wide else 1), ch)
            if self.hasFocus():
                if self._blink_on:
                    p.fillRect(cr, self.c_cursor)
                    if text.strip():
                        p.setFont(self.fonts[(bool(flags & BOLD), bool(flags & ITALIC))])
                        p.setPen(self.c_cursor_text)
                        p.drawText(QPointF(cr.x(), cr.y() + self.ascent), text)
            else:
                p.setPen(QPen(self.c_cursor, 1))
                p.drawRect(cr.adjusted(0.5, 0.5, -0.5, -0.5))
        p.end()

    def _paint_row(self, p, y, runs, sel):
        """runs: [(x0, x1, text, fg, bg, flags)] from the engine; sel: the
        selected columns (start, end) of this row or None."""
        cw = self.cw
        ch = self.ch
        base = y + self.ascent
        color = self._color
        looks = []
        # backgrounds first, then the selection, then the text on top
        for x0, x1, text, fgv, bgv, flags in runs:
            fg = color(fgv, True, flags & BOLD)
            bg = color(bgv, False)
            if flags & REVERSE:
                fg, bg = bg, fg
                p.fillRect(round(PAD + x0 * cw), y, round(PAD + x1 * cw) - round(PAD + x0 * cw), ch, bg)
            elif bgv >= 0:
                p.fillRect(round(PAD + x0 * cw), y, round(PAD + x1 * cw) - round(PAD + x0 * cw), ch, bg)
            looks.append(fg)
        if sel:
            s0, s1 = sel
            p.fillRect(round(PAD + s0 * cw), y, round(PAD + s1 * cw) - round(PAD + s0 * cw), ch, self.c_sel)
        for (x0, x1, text, _fgv, _bgv, flags), fg in zip(runs, looks):
            under = flags & UNDERLINE
            strike = flags & STRIKE
            if not under and not strike and not text.strip():
                continue
            p.setPen(fg)
            p.setFont(self.fonts[(bool(flags & BOLD), bool(flags & ITALIC))])
            n = x1 - x0
            if len(text) != n:              # one wide or combined character
                p.drawText(QPointF(PAD + x0 * cw, base), text)
            elif text.isascii():
                p.drawText(QPointF(PAD + x0 * cw, base), text)
            else:
                for i, d in enumerate(text):
                    if d != " ":
                        p.drawText(QPointF(PAD + (x0 + i) * cw, base), d)
            if under or strike:
                px0 = round(PAD + x0 * cw)
                px1 = round(PAD + x1 * cw)
                if under:
                    uy = int(base + 2)
                    p.drawLine(px0, uy, px1 - 1, uy)
                if strike:
                    sy = int(y + ch / 2)
                    p.drawLine(px0, sy, px1 - 1, sy)

    # ---------------------------------------------------------- selection ---
    def has_selection(self):
        return self._selection_span() is not None

    def clear_selection(self):
        if self.sel_start is not None:
            self.sel_start = self.sel_end = None
            self.update()
            self.selectionChanged.emit()

    def _abs_row(self, view_row):
        s = self.screen
        return s.history_dropped + len(s.history) - self.scroll + view_row

    def select_all(self):
        s = self.screen
        self.sel_start = (s.history_dropped, 0)
        last = s.history_dropped + s.total_rows() - 1
        # up to the last row with text
        while last > s.history_dropped and not s.row_text(last - s.history_dropped).strip():
            last -= 1
        self.sel_end = (last, s.columns)
        self.update()
        self.selectionChanged.emit()

    def selected_text(self):
        span = self._selection_span()
        if not span:
            return ""
        s = self.screen
        (sr, sc), (er, ec) = span
        lines = []
        for a in range(sr, er + 1):
            i = a - s.history_dropped
            if i < 0 or i >= s.total_rows():
                continue
            c0 = sc if a == sr else 0
            c1 = ec if a == er else s.columns
            lines.append(s.row_text(i, c0, c1).rstrip())
        return "\n".join(lines)

    def copy(self):
        text = self.selected_text()
        if text:
            QGuiApplication.clipboard().setText(text)
        return text

    def _copy_to_primary(self):
        cb = QGuiApplication.clipboard()
        if cb.supportsSelection():
            text = self.selected_text()
            if text:
                cb.setText(text, cb.Mode.Selection)

    def _word_bounds(self, absrow, col):
        s = self.screen
        text = s.row_text(absrow - s.history_dropped)
        text = text.ljust(s.columns)
        if col >= len(text) or text[col] in WORD_DELIMITERS:
            return col, col + 1
        a = col
        while a > 0 and text[a - 1] not in WORD_DELIMITERS:
            a -= 1
        b = col
        while b < len(text) and text[b] not in WORD_DELIMITERS:
            b += 1
        return a, b

    def select_word_at(self, view_row, col):
        a = self._abs_row(view_row)
        c0, c1 = self._word_bounds(a, col)
        self.sel_start, self.sel_end = (a, c0), (a, c1)
        self._sel_mode = "word"
        self._word_anchor = (a, c0, c1)
        self.update()
        self.selectionChanged.emit()

    def select_line_at(self, view_row):
        a = self._abs_row(view_row)
        self.sel_start, self.sel_end = (a, 0), (a, self.screen.columns)
        self._sel_mode = "line"
        self._line_anchor = a
        self.update()
        self.selectionChanged.emit()

    # -------------------------------------------------------------- mouse ---
    def _mouse_reporting(self, ev):
        return (self.screen.mouse_mode() and not self.exited
                and not (ev.modifiers() & Qt.KeyboardModifier.ShiftModifier))

    def _send_mouse(self, button, ev, press=True, motion=False):
        row, col = self._cell_at(ev.position())
        mods = ev.modifiers()
        b = button
        if mods & Qt.KeyboardModifier.ShiftModifier:
            b += 4
        if mods & Qt.KeyboardModifier.AltModifier:
            b += 8
        if mods & Qt.KeyboardModifier.ControlModifier:
            b += 16
        if motion:
            b += 32
        if MOUSE_SGR in self.screen.mode:
            self.send(f"\x1b[<{b};{col + 1};{row + 1}{'M' if press else 'm'}".encode())
        else:
            if self.screen.mouse_mode() == MOUSE_X10 and (not press or motion):
                return
            if not press:
                b = (b & ~3) | 3
            if col > 222 or row > 222:
                return
            self.send(bytes([0x1b, 0x5b, 0x4d, 32 + b, 33 + col, 33 + row]))

    _BUTTONS = {Qt.MouseButton.LeftButton: 0, Qt.MouseButton.MiddleButton: 1,
                Qt.MouseButton.RightButton: 2}

    def mousePressEvent(self, ev):
        self.setFocus(Qt.FocusReason.MouseFocusReason)
        btn = ev.button()
        if self._mouse_reporting(ev) and btn in self._BUTTONS:
            self._mouse_down_button = self._BUTTONS[btn]
            self._send_mouse(self._mouse_down_button, ev, press=True)
            return
        if btn == Qt.MouseButton.MiddleButton:
            self.paste_selection()
            return
        if btn != Qt.MouseButton.LeftButton:
            return
        row, col = self._cell_at(ev.position())
        now = time.monotonic()
        if now - self._last_dclick < QApplication.doubleClickInterval() / 1000.0:
            self.select_line_at(row)
            self._dragging = True
            return
        if ev.modifiers() & Qt.KeyboardModifier.ShiftModifier and self.sel_start is not None:
            erow, ecol = self._cell_at(ev.position(), edge=True)
            self.sel_end = (self._abs_row(erow), ecol)
            self._dragging = True
            self.update()
            return
        erow, ecol = self._cell_at(ev.position(), edge=True)
        a = (self._abs_row(erow), ecol)
        had = self.has_selection()
        self.sel_start = self.sel_end = a
        self._sel_mode = "char"
        self._dragging = True
        if had:
            self.update()
            self.selectionChanged.emit()

    def mouseDoubleClickEvent(self, ev):
        if self._mouse_reporting(ev):
            self.mousePressEvent(ev)
            return
        if ev.button() != Qt.MouseButton.LeftButton:
            return
        row, col = self._cell_at(ev.position())
        self.select_word_at(row, col)
        self._last_dclick = time.monotonic()
        self._dragging = True

    def mouseMoveEvent(self, ev):
        if self._mouse_down_button is not None or (self._mouse_reporting(ev) and
                                                   self.screen.mouse_mode() == MOUSE_ANY):
            mode = self.screen.mouse_mode()
            if mode in (MOUSE_BUTTON, MOUSE_ANY):
                b = self._mouse_down_button if self._mouse_down_button is not None else 3
                self._send_mouse(b, ev, press=True, motion=True)
            return
        if not self._dragging:
            return
        y = ev.position().y()
        if y < 0:
            self.scroll_by(1)
        elif y > self.height():
            self.scroll_by(-1)
        row, col = self._cell_at(ev.position(), edge=True)
        a = self._abs_row(row)
        if self._sel_mode == "word":
            wa, w0, w1 = self._word_anchor
            c0, c1 = self._word_bounds(a, min(col, self.screen.columns - 1))
            if (a, col) < (wa, w0):
                self.sel_start, self.sel_end = (wa, w1), (a, c0)
            else:
                self.sel_start, self.sel_end = (wa, w0), (a, c1)
        elif self._sel_mode == "line":
            la = self._line_anchor
            if a < la:
                self.sel_start, self.sel_end = (la, self.screen.columns), (a, 0)
            else:
                self.sel_start, self.sel_end = (la, 0), (a, self.screen.columns)
        else:
            self.sel_end = (a, col)
        self.update()

    def mouseReleaseEvent(self, ev):
        if self._mouse_down_button is not None:
            self._send_mouse(self._mouse_down_button, ev, press=False)
            self._mouse_down_button = None
            return
        if self._dragging:
            self._dragging = False
            if self.has_selection():
                self._copy_to_primary()
            self.selectionChanged.emit()

    def wheelEvent(self, ev):
        dy = ev.angleDelta().y()
        if not dy:
            return
        self._wheel_accum += dy
        steps = int(self._wheel_accum / 120)
        if not steps:
            return
        self._wheel_accum -= steps * 120
        if self._mouse_reporting(ev):
            for _ in range(abs(steps)):
                self._send_mouse(64 if steps > 0 else 65, ev, press=True)
            return
        if self.screen.in_alt_screen and not (ev.modifiers() & Qt.KeyboardModifier.ShiftModifier):
            key = Qt.Key.Key_Up if steps > 0 else Qt.Key.Key_Down
            seq = key_to_bytes(key, Qt.KeyboardModifier.NoModifier, "",
                               app_cursor=DECCKM in self.screen.mode)
            self.send(seq * (3 * abs(steps)))
            return
        self.scroll_by(3 * steps)

    def contextMenuEvent(self, ev):
        if self.screen.mouse_mode() and not (ev.modifiers() & Qt.KeyboardModifier.ShiftModifier):
            return
        self.menuRequested.emit(ev.globalPos())

    # -------------------------------------------------------------- title ---
    def display_title(self):
        t = (self.screen.title or "").strip()
        if t:
            return t
        d = self.current_dir()
        home = os.path.expanduser("~")
        if d == home:
            return "~"
        if d.startswith(home + os.sep):
            return "~" + d[len(home):]
        return d or os.path.basename(self.argv[0])

    # ----------------------------------------------------------- testing ---
    def display_lines(self):
        """Screen text (no history), one string per row, trailing spaces kept."""
        s = self.screen
        return [s.row_text(len(s.history) + y) for y in range(s.lines)]

    def view_lines(self):
        """The rows shown now (scrolled back or not)."""
        s = self.screen
        top = len(s.history) - self.scroll
        return [s.row_text(top + r) for r in range(s.lines)]

    def all_text(self):
        s = self.screen
        return [s.row_text(i).rstrip() for i in range(s.total_rows())]
