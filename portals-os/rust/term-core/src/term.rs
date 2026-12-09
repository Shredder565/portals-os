//! The terminal state: grid, cursor, scroll region, modes, alternate screen and
//! scrollback, driven by the `vte` parser (see `Term::feed`).
//!
//! Coordinates follow the Python engine (`emulator.py`): the screen has `rows`
//! rows; above it the history keeps up to `history_max` older rows, oldest
//! first.  "Combined" row indexes count history rows first, then screen rows.

use std::collections::VecDeque;

use unicode_width::UnicodeWidthChar;

/// Colour value shared with Python: -1 = default, 0..=255 = palette index,
/// `RGB_FLAG | 0xRRGGBB` = true colour.
pub const DEFAULT_COLOR: i32 = -1;
pub const RGB_FLAG: i32 = 0x0100_0000;

// Cell flags (the low byte is what the renderer sees).
pub const BOLD: u16 = 1;
pub const ITALIC: u16 = 2;
pub const UNDERLINE: u16 = 4;
pub const STRIKE: u16 = 8;
pub const REVERSE: u16 = 16;
pub const DIM: u16 = 32;
pub const BLINK: u16 = 64;
pub const CONCEAL: u16 = 128;
pub const VISUAL: u16 = 0xff;
pub const WIDE: u16 = 256; // first cell of a double-width character
pub const STUB: u16 = 512; // second cell of a double-width character

// Modes (bit mask returned by `modes()`).
pub const M_APP_CURSOR: u32 = 1; // DECCKM ?1
pub const M_ORIGIN: u32 = 1 << 1; // DECOM ?6
pub const M_AUTOWRAP: u32 = 1 << 2; // DECAWM ?7
pub const M_CURSOR_VISIBLE: u32 = 1 << 3; // DECTCEM ?25
pub const M_MOUSE_X10: u32 = 1 << 4; // ?9
pub const M_MOUSE_NORMAL: u32 = 1 << 5; // ?1000
pub const M_MOUSE_BUTTON: u32 = 1 << 6; // ?1002
pub const M_MOUSE_ANY: u32 = 1 << 7; // ?1003
pub const M_MOUSE_SGR: u32 = 1 << 8; // ?1006
pub const M_BRACKETED_PASTE: u32 = 1 << 9; // ?2004
pub const M_INSERT: u32 = 1 << 10; // IRM 4
pub const M_LNM: u32 = 1 << 11; // LNM 20
pub const M_APP_KEYPAD: u32 = 1 << 12; // ESC =
pub const M_FOCUS: u32 = 1 << 13; // ?1004
pub const M_ALT_SCREEN: u32 = 1 << 14; // read only: the alternate screen is shown

const DEFAULT_MODES: u32 = M_AUTOWRAP | M_CURSOR_VISIBLE;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Cell {
    pub ch: char,
    pub fg: i32,
    pub bg: i32,
    pub flags: u16,
}

impl Cell {
    pub const BLANK: Cell = Cell { ch: ' ', fg: DEFAULT_COLOR, bg: DEFAULT_COLOR, flags: 0 };

    #[inline]
    fn blank_with_bg(bg: i32) -> Cell {
        Cell { bg, ..Cell::BLANK }
    }
}

/// One row.  History rows are trimmed (missing cells are blank); screen rows
/// always have exactly `cols` cells.  `extra` holds combining characters
/// (rare): (column, the marks that follow the base character).
#[derive(Clone, Default, Debug)]
pub struct Row {
    pub cells: Vec<Cell>,
    pub extra: Vec<(u16, String)>,
}

impl Row {
    fn blank(cols: usize, bg: i32) -> Row {
        Row { cells: vec![Cell::blank_with_bg(bg); cols], extra: Vec::new() }
    }

    fn reset(&mut self, cols: usize, bg: i32) {
        self.cells.clear();
        self.cells.resize(cols, Cell::blank_with_bg(bg));
        self.extra.clear();
    }

    #[inline]
    pub fn cell(&self, x: usize) -> Cell {
        self.cells.get(x).copied().unwrap_or(Cell::BLANK)
    }

    fn extra_at(&self, x: usize) -> Option<&str> {
        if self.extra.is_empty() {
            return None;
        }
        self.extra.iter().find(|(c, _)| *c as usize == x).map(|(_, s)| s.as_str())
    }

    fn clear_extra_range(&mut self, a: usize, b: usize) {
        if !self.extra.is_empty() {
            self.extra.retain(|(c, _)| (*c as usize) < a || (*c as usize) >= b);
        }
    }

    /// Text of one cell: "" for the second half of a wide character.
    pub fn cell_text(&self, x: usize) -> String {
        let c = self.cell(x);
        if c.flags & STUB != 0 {
            return String::new();
        }
        let mut s = String::new();
        s.push(c.ch);
        if let Some(e) = self.extra_at(x) {
            s.push_str(e);
        }
        s
    }

    /// Drop trailing default blank cells (for history rows).
    fn trim(&mut self) {
        let mut n = self.cells.len();
        while n > 0 && self.cells[n - 1] == Cell::BLANK {
            n -= 1;
        }
        self.cells.truncate(n);
        self.extra.retain(|(c, _)| (*c as usize) < n);
        if self.cells.capacity() > 2 * n + 16 {
            self.cells.shrink_to(n);
        }
    }
}

/// A run of cells with the same look: (x0, x1, text, fg, bg, flags).
pub type Run = (u16, u16, String, i32, i32, u16);

#[derive(Clone, Copy, Debug, Default)]
struct Saved {
    x: usize,
    y: usize,
    pen: Pen,
    origin: bool,
    autowrap: bool,
    charsets: [bool; 2],
    gl: usize,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Pen {
    fg: i32,
    bg: i32,
    flags: u16,
}

impl Default for Pen {
    fn default() -> Pen {
        Pen { fg: DEFAULT_COLOR, bg: DEFAULT_COLOR, flags: 0 }
    }
}

pub struct Term {
    pub cols: usize,
    pub rows: usize,
    grid: Vec<Row>,
    /// The main screen while the alternate screen is shown.
    main: Option<Vec<Row>>,
    history: VecDeque<Row>,
    history_max: usize,
    pub history_dropped: u64,
    pub history_added: u64,
    pub x: usize,
    pub y: usize,
    wrap_pending: bool,
    pen: Pen,
    saved: [Option<Saved>; 2], // [main, alternate]
    top: usize,
    bottom: usize,
    tabs: Vec<bool>,
    pub modes: u32,
    charsets: [bool; 2], // true = DEC special graphics
    gl: usize,
    pub title: String,
    pub title_changed: bool,
    pub cwd_url: String,
    pub bell_count: u64,
    dirty: Vec<bool>,
    all_dirty: bool,
    pub replies: Vec<u8>,
    last_char: char,
}

fn default_tabs(cols: usize) -> Vec<bool> {
    (0..cols).map(|i| i > 0 && i % 8 == 0).collect()
}

impl Term {
    pub fn new(cols: usize, rows: usize, history: usize) -> Term {
        let cols = cols.max(1);
        let rows = rows.max(1);
        Term {
            cols,
            rows,
            grid: (0..rows).map(|_| Row::blank(cols, DEFAULT_COLOR)).collect(),
            main: None,
            history: VecDeque::new(),
            history_max: history,
            history_dropped: 0,
            history_added: 0,
            x: 0,
            y: 0,
            wrap_pending: false,
            pen: Pen::default(),
            saved: [None, None],
            top: 0,
            bottom: rows - 1,
            tabs: default_tabs(cols),
            modes: DEFAULT_MODES,
            charsets: [false, false],
            gl: 0,
            title: String::new(),
            title_changed: false,
            cwd_url: String::new(),
            bell_count: 0,
            dirty: vec![true; rows],
            all_dirty: true,
            replies: Vec::new(),
            last_char: ' ',
        }
    }

    // ------------------------------------------------------------ queries ---

    pub fn in_alt_screen(&self) -> bool {
        self.main.is_some()
    }

    pub fn history_len(&self) -> usize {
        self.history.len()
    }

    pub fn total_rows(&self) -> usize {
        self.history.len() + self.rows
    }

    /// Row by combined index (0 = oldest history row).
    pub fn row(&self, index: usize) -> Option<&Row> {
        let h = self.history.len();
        if index < h {
            self.history.get(index)
        } else {
            self.grid.get(index - h)
        }
    }

    pub fn screen_row(&self, y: usize) -> &Row {
        &self.grid[y]
    }

    pub fn row_text(&self, index: usize, start: usize, end: usize) -> String {
        let end = end.min(self.cols);
        let mut out = String::with_capacity(end.saturating_sub(start));
        let row = match self.row(index) {
            Some(r) => r,
            None => {
                out.extend(std::iter::repeat(' ').take(end.saturating_sub(start)));
                return out;
            }
        };
        for x in start..end {
            let c = row.cell(x);
            if c.flags & STUB != 0 {
                continue;
            }
            out.push(c.ch);
            if let Some(e) = row.extra_at(x) {
                out.push_str(e);
            }
        }
        out
    }

    /// Runs of equal-looking cells, without runs that paint nothing (blank
    /// text on the default background, no reverse/underline/strike).
    /// Double-width characters and characters with combining marks get a run
    /// of their own, so `text` has exactly one char per cell in other runs.
    pub fn row_runs(&self, index: usize) -> Vec<Run> {
        let mut runs: Vec<Run> = Vec::new();
        let row = match self.row(index) {
            Some(r) => r,
            None => return runs,
        };
        let cols = self.cols;
        let mut x = 0;
        let mut cur: Option<(usize, Cell, String, bool)> = None; // x0, look, text, all blank
        let flush = |cur: &mut Option<(usize, Cell, String, bool)>, x1: usize, runs: &mut Vec<Run>| {
            if let Some((x0, look, text, blank)) = cur.take() {
                let flags = look.flags & VISUAL;
                if !(blank && look.bg == DEFAULT_COLOR && flags & (REVERSE | UNDERLINE | STRIKE) == 0) {
                    runs.push((x0 as u16, x1 as u16, text, look.fg, look.bg, flags));
                }
            }
        };
        while x < cols {
            // history rows are trimmed: the missing cells are blanks
            let c = row.cell(x);
            if c.flags & STUB != 0 {
                // orphan stub (its head was overwritten): paint as a blank
                x += 1;
                continue;
            }
            let special = c.flags & WIDE != 0 || row.extra_at(x).is_some();
            if special {
                flush(&mut cur, x, &mut runs);
                let w = if c.flags & WIDE != 0 { 2 } else { 1 };
                let text = row.cell_text(x);
                let x1 = (x + w).min(cols);
                cur = Some((x, c, text, false));
                flush(&mut cur, x1, &mut runs);
                x = x1;
                continue;
            }
            let same = match &cur {
                Some((_, look, _, _)) => look.fg == c.fg && look.bg == c.bg && (look.flags & VISUAL) == (c.flags & VISUAL),
                None => false,
            };
            if !same {
                flush(&mut cur, x, &mut runs);
                cur = Some((x, c, String::with_capacity(16), true));
            }
            if let Some((_, _, text, blank)) = cur.as_mut() {
                text.push(c.ch);
                if c.ch != ' ' {
                    *blank = false;
                }
            }
            x += 1;
        }
        flush(&mut cur, x, &mut runs);
        runs
    }

    /// (text, flags, wide) of the cell under the cursor.
    pub fn cursor_cell(&self) -> (String, u16, bool) {
        let x = self.x.min(self.cols - 1);
        let row = &self.grid[self.y];
        let c = row.cell(x);
        (row.cell_text(x), c.flags & VISUAL, c.flags & WIDE != 0)
    }

    pub fn take_dirty(&mut self) -> Vec<usize> {
        let out: Vec<usize> = if self.all_dirty {
            (0..self.rows).collect()
        } else {
            self.dirty.iter().enumerate().filter(|(_, d)| **d).map(|(i, _)| i).collect()
        };
        self.all_dirty = false;
        for d in self.dirty.iter_mut() {
            *d = false;
        }
        out
    }

    pub fn take_replies(&mut self) -> Vec<u8> {
        std::mem::take(&mut self.replies)
    }

    pub fn mark_all_dirty(&mut self) {
        self.all_dirty = true;
    }

    #[inline]
    fn touch(&mut self, y: usize) {
        if let Some(d) = self.dirty.get_mut(y) {
            *d = true;
        }
    }

    fn touch_range(&mut self, a: usize, b: usize) {
        for y in a..=b.min(self.rows - 1) {
            self.dirty[y] = true;
        }
    }

    #[inline]
    fn has(&self, m: u32) -> bool {
        self.modes & m != 0
    }

    // ---------------------------------------------------------- history ---

    fn push_history(&mut self, mut row: Row) {
        if self.history_max == 0 {
            return;
        }
        row.trim();
        if self.history.len() >= self.history_max {
            self.history.pop_front();
            self.history_dropped += 1;
        }
        self.history.push_back(row);
        self.history_added += 1;
    }

    pub fn clear_history(&mut self) {
        self.history_dropped += self.history.len() as u64;
        self.history.clear();
    }

    // ------------------------------------------------------- scrolling ---

    /// Scroll rows top..=bottom up by n; rows leaving the top of a full-height
    /// region of the main screen go into the history.
    fn scroll_up_region(&mut self, top: usize, bottom: usize, n: usize, keep: bool) {
        let n = n.min(bottom - top + 1);
        if n == 0 {
            return;
        }
        let bg = self.pen.bg;
        let cols = self.cols;
        if keep && top == 0 && self.main.is_none() && self.history_max > 0 {
            for i in 0..n {
                let mut fresh = if self.history.len() >= self.history_max {
                    // reuse the allocation of the row about to be dropped
                    let mut r = self.history.pop_front().unwrap();
                    self.history_dropped += 1;
                    r.reset(cols, bg);
                    r
                } else {
                    Row::blank(cols, bg)
                };
                std::mem::swap(&mut fresh, &mut self.grid[top + i]);
                self.push_history(fresh);
            }
        } else {
            for i in 0..n {
                self.grid[top + i].reset(cols, bg);
            }
        }
        self.grid[top..=bottom].rotate_left(n);
        self.touch_range(top, bottom);
    }

    fn scroll_down_region(&mut self, top: usize, bottom: usize, n: usize) {
        let n = n.min(bottom - top + 1);
        if n == 0 {
            return;
        }
        let bg = self.pen.bg;
        let cols = self.cols;
        for i in 0..n {
            self.grid[bottom - i].reset(cols, bg);
        }
        self.grid[top..=bottom].rotate_right(n);
        self.touch_range(top, bottom);
    }

    fn index(&mut self) {
        self.wrap_pending = false;
        if self.y == self.bottom {
            let (t, b) = (self.top, self.bottom);
            self.scroll_up_region(t, b, 1, true);
        } else if self.y + 1 < self.rows {
            self.y += 1;
        }
    }

    fn reverse_index(&mut self) {
        self.wrap_pending = false;
        if self.y == self.top {
            let (t, b) = (self.top, self.bottom);
            self.scroll_down_region(t, b, 1);
        } else if self.y > 0 {
            self.y -= 1;
        }
    }

    fn linefeed(&mut self) {
        self.index();
        if self.has(M_LNM) {
            self.x = 0;
        }
    }

    // ---------------------------------------------------------- drawing ---

    #[inline]
    fn put_char(&mut self, mut c: char) {
        if self.charsets[self.gl] {
            c = dec_graphics(c);
        }
        let width = if (c as u32) < 0x7f {
            1
        } else {
            match c.width() {
                Some(w) => w,
                None => return,
            }
        };
        if width == 0 {
            self.add_combining(c);
            return;
        }
        if self.wrap_pending {
            if self.has(M_AUTOWRAP) {
                self.x = 0;
                self.index();
            }
            self.wrap_pending = false;
        }
        let cols = self.cols;
        if width == 2 && self.x + 1 >= cols {
            if cols < 2 {
                return;
            }
            if self.has(M_AUTOWRAP) {
                let y = self.y;
                self.clear_wide_at(y, self.x);
                self.grid[y].cells[self.x] = Cell::blank_with_bg(self.pen.bg);
                self.x = 0;
                self.index();
            } else {
                self.x = cols - 2;
            }
        }
        let y = self.y;
        let x = self.x;
        if self.has(M_INSERT) {
            self.insert_blank(width);
        }
        self.clear_wide_at(y, x);
        if width == 2 {
            self.clear_wide_at(y, x + 1);
        }
        let pen = self.pen;
        let row = &mut self.grid[y];
        if !row.extra.is_empty() {
            row.clear_extra_range(x, x + width);
        }
        row.cells[x] = Cell { ch: c, fg: pen.fg, bg: pen.bg, flags: pen.flags | if width == 2 { WIDE } else { 0 } };
        if width == 2 {
            row.cells[x + 1] = Cell { ch: ' ', fg: pen.fg, bg: pen.bg, flags: pen.flags | STUB };
        }
        self.dirty[y] = true;
        self.last_char = c;
        if x + width >= cols {
            self.x = cols - 1;
            self.wrap_pending = true;
        } else {
            self.x = x + width;
        }
    }

    /// Writing over half of a wide character blanks the other half.
    #[inline]
    fn clear_wide_at(&mut self, y: usize, x: usize) {
        let cols = self.cols;
        if x >= cols {
            return;
        }
        let row = &mut self.grid[y];
        let f = row.cells[x].flags;
        if f & STUB != 0 && x > 0 {
            row.cells[x - 1].flags &= !WIDE;
            row.cells[x - 1].ch = ' ';
            row.cells[x].flags &= !STUB;
        } else if f & WIDE != 0 && x + 1 < cols {
            row.cells[x + 1].flags &= !STUB;
            row.cells[x + 1].ch = ' ';
            row.cells[x].flags &= !WIDE;
        }
    }

    fn add_combining(&mut self, c: char) {
        let y = self.y;
        let mut x = if self.wrap_pending { self.x } else if self.x > 0 { self.x - 1 } else { return };
        let row = &mut self.grid[y];
        if row.cells[x].flags & STUB != 0 && x > 0 {
            x -= 1;
        }
        if let Some((_, s)) = row.extra.iter_mut().find(|(col, _)| *col as usize == x) {
            if s.len() < 32 {
                s.push(c);
            }
        } else {
            row.extra.push((x as u16, c.to_string()));
        }
        self.dirty[y] = true;
    }

    fn insert_blank(&mut self, n: usize) {
        let (y, x, cols) = (self.y, self.x, self.cols);
        let n = n.min(cols - x);
        let bg = self.pen.bg;
        self.clear_wide_at(y, x);
        let row = &mut self.grid[y];
        row.cells[x..].rotate_right(n);
        for c in &mut row.cells[x..x + n] {
            *c = Cell::blank_with_bg(bg);
        }
        if !row.extra.is_empty() {
            row.extra.retain(|(c, _)| (*c as usize) < x || (*c as usize) + n < cols);
            for (c, _) in row.extra.iter_mut() {
                if *c as usize >= x {
                    *c += n as u16;
                }
            }
        }
        // a wide character cut at the right edge
        if row.cells[cols - 1].flags & WIDE != 0 {
            row.cells[cols - 1] = Cell::blank_with_bg(bg);
        }
        self.dirty[y] = true;
    }

    fn delete_chars(&mut self, n: usize) {
        let (y, x, cols) = (self.y, self.x, self.cols);
        let n = n.min(cols - x);
        let bg = self.pen.bg;
        self.clear_wide_at(y, x);
        if x + n < cols {
            self.clear_wide_at(y, x + n);
        }
        let row = &mut self.grid[y];
        row.cells[x..].rotate_left(n);
        for c in &mut row.cells[cols - n..] {
            *c = Cell::blank_with_bg(bg);
        }
        if !row.extra.is_empty() {
            row.extra.retain(|(c, _)| (*c as usize) < x || (*c as usize) >= x + n);
            for (c, _) in row.extra.iter_mut() {
                if *c as usize >= x + n {
                    *c -= n as u16;
                }
            }
        }
        self.dirty[y] = true;
    }

    fn erase_cells(&mut self, y: usize, a: usize, b: usize) {
        let b = b.min(self.cols);
        if a >= b {
            return;
        }
        self.clear_wide_at(y, a);
        self.clear_wide_at(y, b - 1);
        let bg = self.pen.bg;
        let row = &mut self.grid[y];
        for c in &mut row.cells[a..b] {
            *c = Cell::blank_with_bg(bg);
        }
        row.clear_extra_range(a, b);
        self.dirty[y] = true;
    }

    fn erase_in_display(&mut self, how: u16) {
        let (cols, rows) = (self.cols, self.rows);
        match how {
            0 => {
                let (x, y) = (self.x, self.y);
                self.erase_cells(y, x, cols);
                for r in y + 1..rows {
                    self.erase_cells(r, 0, cols);
                }
            }
            1 => {
                let (x, y) = (self.x, self.y);
                for r in 0..y {
                    self.erase_cells(r, 0, cols);
                }
                self.erase_cells(y, 0, x + 1);
            }
            2 => {
                for r in 0..rows {
                    self.erase_cells(r, 0, cols);
                }
            }
            3 => self.clear_history(),
            _ => {}
        }
    }

    fn erase_in_line(&mut self, how: u16) {
        let (x, y, cols) = (self.x, self.y, self.cols);
        match how {
            0 => self.erase_cells(y, x, cols),
            1 => self.erase_cells(y, 0, x + 1),
            2 => self.erase_cells(y, 0, cols),
            _ => {}
        }
    }

    fn insert_lines(&mut self, n: usize) {
        if self.y < self.top || self.y > self.bottom {
            return;
        }
        let (y, b) = (self.y, self.bottom);
        self.scroll_down_region(y, b, n);
        self.x = 0;
        self.wrap_pending = false;
    }

    fn delete_lines(&mut self, n: usize) {
        if self.y < self.top || self.y > self.bottom {
            return;
        }
        let (y, b) = (self.y, self.bottom);
        self.scroll_up_region(y, b, n, false);
        self.x = 0;
        self.wrap_pending = false;
    }

    // ----------------------------------------------------------- cursor ---

    fn goto(&mut self, x: usize, y: usize) {
        let (top, bottom) = if self.has(M_ORIGIN) { (self.top, self.bottom) } else { (0, self.rows - 1) };
        let y = if self.has(M_ORIGIN) { y + self.top } else { y };
        self.y = y.clamp(top, bottom);
        self.x = x.min(self.cols - 1);
        self.wrap_pending = false;
    }

    fn move_up(&mut self, n: usize) {
        let limit = if self.y >= self.top { self.top } else { 0 };
        self.y = self.y.saturating_sub(n).max(limit);
        self.wrap_pending = false;
    }

    fn move_down(&mut self, n: usize) {
        let limit = if self.y <= self.bottom { self.bottom } else { self.rows - 1 };
        self.y = (self.y + n).min(limit);
        self.wrap_pending = false;
    }

    fn set_x(&mut self, x: usize) {
        self.x = x.min(self.cols - 1);
        self.wrap_pending = false;
    }

    fn tab_forward(&mut self, n: usize) {
        for _ in 0..n {
            let mut x = self.x + 1;
            while x < self.cols && !self.tabs[x] {
                x += 1;
            }
            self.x = x.min(self.cols - 1);
        }
        self.wrap_pending = false;
    }

    fn tab_back(&mut self, n: usize) {
        for _ in 0..n {
            let mut x = self.x;
            while x > 0 {
                x -= 1;
                if self.tabs[x] {
                    break;
                }
            }
            self.x = x;
        }
        self.wrap_pending = false;
    }

    fn save_cursor(&mut self) {
        let slot = if self.main.is_some() { 1 } else { 0 };
        self.saved[slot] = Some(Saved {
            x: self.x,
            y: self.y,
            pen: self.pen,
            origin: self.has(M_ORIGIN),
            autowrap: self.has(M_AUTOWRAP),
            charsets: self.charsets,
            gl: self.gl,
        });
    }

    fn restore_cursor(&mut self) {
        let slot = if self.main.is_some() { 1 } else { 0 };
        match self.saved[slot] {
            Some(s) => {
                self.x = s.x.min(self.cols - 1);
                self.y = s.y.min(self.rows - 1);
                self.pen = s.pen;
                self.set_mode_bit(M_ORIGIN, s.origin);
                self.set_mode_bit(M_AUTOWRAP, s.autowrap);
                self.charsets = s.charsets;
                self.gl = s.gl;
            }
            None => {
                self.x = 0;
                self.y = 0;
                self.pen = Pen::default();
                self.set_mode_bit(M_ORIGIN, false);
            }
        }
        self.wrap_pending = false;
    }

    fn set_mode_bit(&mut self, m: u32, on: bool) {
        if on {
            self.modes |= m;
        } else {
            self.modes &= !m;
        }
    }

    // ----------------------------------------------------- alt screen ---

    fn enter_alt(&mut self, mode: u16) {
        if self.main.is_some() {
            return;
        }
        if mode == 1049 {
            self.save_cursor();
        }
        let blank: Vec<Row> = (0..self.rows).map(|_| Row::blank(self.cols, DEFAULT_COLOR)).collect();
        self.main = Some(std::mem::replace(&mut self.grid, blank));
        self.modes |= M_ALT_SCREEN;
        self.all_dirty = true;
    }

    fn leave_alt(&mut self, mode: u16) {
        let main = match self.main.take() {
            Some(m) => m,
            None => return,
        };
        self.grid = main;
        self.modes &= !M_ALT_SCREEN;
        if mode == 1049 {
            self.restore_cursor();
        }
        self.all_dirty = true;
    }

    // ----------------------------------------------------------- resize ---

    pub fn resize(&mut self, cols: usize, rows: usize) {
        let cols = cols.max(1);
        let rows = rows.max(1);
        if cols == self.cols && rows == self.rows {
            return;
        }
        let alt = self.main.is_some();
        if rows < self.rows {
            // Keep the cursor row visible: move the top rows into the history.
            let shift = self.y.saturating_sub(rows - 1);
            let moved: Vec<Row> = self.grid.drain(0..shift).collect();
            if !alt {
                for r in moved {
                    self.push_history(r);
                }
            }
            self.grid.truncate(rows);
            self.y -= shift;
        } else if rows > self.rows {
            if !alt && !self.history.is_empty() {
                // Bring rows back from the history (like most terminals do).
                let n = (rows - self.rows).min(self.history.len());
                for _ in 0..n {
                    let r = self.history.pop_back().unwrap();
                    self.grid.insert(0, r);
                }
                self.y += n;
            }
            while self.grid.len() < rows {
                self.grid.push(Row::blank(cols, DEFAULT_COLOR));
            }
        }
        for r in self.grid.iter_mut() {
            fit_row(r, cols);
        }
        if let Some(main) = self.main.as_mut() {
            main.truncate(rows);
            while main.len() < rows {
                main.push(Row::blank(cols, DEFAULT_COLOR));
            }
            for r in main.iter_mut() {
                fit_row(r, cols);
            }
        }
        self.cols = cols;
        self.rows = rows;
        self.top = 0;
        self.bottom = rows - 1;
        self.tabs = default_tabs(cols);
        self.x = self.x.min(cols - 1);
        self.y = self.y.min(rows - 1);
        self.wrap_pending = false;
        for s in self.saved.iter_mut().flatten() {
            s.x = s.x.min(cols - 1);
            s.y = s.y.min(rows - 1);
        }
        self.dirty = vec![true; rows];
        self.all_dirty = true;
    }

    fn reset(&mut self) {
        let (cols, rows) = (self.cols, self.rows);
        self.main = None;
        self.grid = (0..rows).map(|_| Row::blank(cols, DEFAULT_COLOR)).collect();
        self.x = 0;
        self.y = 0;
        self.wrap_pending = false;
        self.pen = Pen::default();
        self.saved = [None, None];
        self.top = 0;
        self.bottom = rows - 1;
        self.tabs = default_tabs(cols);
        self.modes = DEFAULT_MODES;
        self.charsets = [false, false];
        self.gl = 0;
        self.all_dirty = true;
    }

    // ------------------------------------------------------------- SGR ---

    fn sgr(&mut self, params: &vte::Params) {
        if params.is_empty() {
            self.pen = Pen::default();
            return;
        }
        let mut it = params.iter();
        while let Some(p) = it.next() {
            let pen = &mut self.pen;
            match p[0] {
                0 => *pen = Pen::default(),
                1 => pen.flags |= BOLD,
                2 => pen.flags |= DIM,
                3 => pen.flags |= ITALIC,
                4 => {
                    if p.len() > 1 && p[1] == 0 {
                        pen.flags &= !UNDERLINE
                    } else {
                        pen.flags |= UNDERLINE
                    }
                }
                5 | 6 => pen.flags |= BLINK,
                7 => pen.flags |= REVERSE,
                8 => pen.flags |= CONCEAL,
                9 => pen.flags |= STRIKE,
                21 => pen.flags |= UNDERLINE,
                22 => pen.flags &= !(BOLD | DIM),
                23 => pen.flags &= !ITALIC,
                24 => pen.flags &= !UNDERLINE,
                25 => pen.flags &= !BLINK,
                27 => pen.flags &= !REVERSE,
                28 => pen.flags &= !CONCEAL,
                29 => pen.flags &= !STRIKE,
                n @ 30..=37 => pen.fg = (n - 30) as i32,
                39 => pen.fg = DEFAULT_COLOR,
                n @ 40..=47 => pen.bg = (n - 40) as i32,
                49 => pen.bg = DEFAULT_COLOR,
                n @ 90..=97 => pen.fg = (n - 90 + 8) as i32,
                n @ 100..=107 => pen.bg = (n - 100 + 8) as i32,
                n @ (38 | 48 | 58) => {
                    let color = if p.len() > 1 { colon_color(p) } else { semicolon_color(&mut it) };
                    if let Some(c) = color {
                        if n == 38 {
                            pen.fg = c
                        } else if n == 48 {
                            pen.bg = c
                        }
                    }
                }
                _ => {}
            }
        }
    }

    // ------------------------------------------------------------ modes ---

    fn set_private_modes(&mut self, params: &vte::Params, on: bool) {
        for p in params.iter() {
            let m = p[0];
            match m {
                1 => self.set_mode_bit(M_APP_CURSOR, on),
                6 => {
                    self.set_mode_bit(M_ORIGIN, on);
                    self.goto(0, 0);
                }
                7 => self.set_mode_bit(M_AUTOWRAP, on),
                9 => self.set_mode_bit(M_MOUSE_X10, on),
                25 => {
                    self.set_mode_bit(M_CURSOR_VISIBLE, on);
                    self.touch(self.y);
                }
                1000 => self.set_mode_bit(M_MOUSE_NORMAL, on),
                1002 => self.set_mode_bit(M_MOUSE_BUTTON, on),
                1003 => self.set_mode_bit(M_MOUSE_ANY, on),
                1004 => self.set_mode_bit(M_FOCUS, on),
                1006 => self.set_mode_bit(M_MOUSE_SGR, on),
                2004 => self.set_mode_bit(M_BRACKETED_PASTE, on),
                1048 => {
                    if on {
                        self.save_cursor()
                    } else {
                        self.restore_cursor()
                    }
                }
                47 | 1047 | 1049 => {
                    if on {
                        self.enter_alt(m)
                    } else {
                        self.leave_alt(m)
                    }
                }
                _ => {}
            }
        }
    }

    fn set_ansi_modes(&mut self, params: &vte::Params, on: bool) {
        for p in params.iter() {
            match p[0] {
                4 => self.set_mode_bit(M_INSERT, on),
                20 => self.set_mode_bit(M_LNM, on),
                _ => {}
            }
        }
    }

    fn reply(&mut self, s: &str) {
        self.replies.extend_from_slice(s.as_bytes());
    }
}

fn fit_row(r: &mut Row, cols: usize) {
    if r.cells.len() > cols {
        r.cells.truncate(cols);
        if let Some(last) = r.cells.last_mut() {
            if last.flags & WIDE != 0 {
                *last = Cell::BLANK;
            }
        }
        r.extra.retain(|(c, _)| (*c as usize) < cols);
    } else {
        r.cells.resize(cols, Cell::BLANK);
    }
}

fn colon_color(p: &[u16]) -> Option<i32> {
    match p.get(1) {
        Some(5) => p.get(2).map(|&i| (i & 0xff) as i32),
        Some(2) => {
            // 38:2:r:g:b or 38:2:colourspace:r:g:b
            if p.len() < 5 {
                return None;
            }
            let rgb = &p[p.len() - 3..];
            Some(RGB_FLAG | ((rgb[0] as i32 & 0xff) << 16) | ((rgb[1] as i32 & 0xff) << 8) | (rgb[2] as i32 & 0xff))
        }
        _ => None,
    }
}

fn semicolon_color(it: &mut vte::ParamsIter<'_>) -> Option<i32> {
    match it.next().map(|p| p[0]) {
        Some(5) => it.next().map(|p| (p[0] & 0xff) as i32),
        Some(2) => {
            let r = it.next()?[0] as i32 & 0xff;
            let g = it.next()?[0] as i32 & 0xff;
            let b = it.next()?[0] as i32 & 0xff;
            Some(RGB_FLAG | (r << 16) | (g << 8) | b)
        }
        _ => None,
    }
}

/// DEC special graphics (ESC ( 0): line drawing.
fn dec_graphics(c: char) -> char {
    match c {
        '`' => '◆',
        'a' => '▒',
        'b' => '␉',
        'c' => '␌',
        'd' => '␍',
        'e' => '␊',
        'f' => '°',
        'g' => '±',
        'h' => '␤',
        'i' => '␋',
        'j' => '┘',
        'k' => '┐',
        'l' => '┌',
        'm' => '└',
        'n' => '┼',
        'o' => '⎺',
        'p' => '⎻',
        'q' => '─',
        'r' => '⎼',
        's' => '⎽',
        't' => '├',
        'u' => '┤',
        'v' => '┴',
        'w' => '┬',
        'x' => '│',
        'y' => '≤',
        'z' => '≥',
        '{' => 'π',
        '|' => '≠',
        '}' => '£',
        '~' => '·',
        _ => c,
    }
}

#[inline]
fn arg(params: &vte::Params, i: usize, default: u16) -> u16 {
    match params.iter().nth(i) {
        Some(p) if p[0] != 0 => p[0],
        _ => default,
    }
}

#[inline]
fn arg0(params: &vte::Params, i: usize) -> u16 {
    params.iter().nth(i).map(|p| p[0]).unwrap_or(0)
}

impl vte::Perform for Term {
    #[inline]
    fn print(&mut self, c: char) {
        self.put_char(c);
    }

    fn execute(&mut self, byte: u8) {
        match byte {
            0x07 => self.bell_count += 1,
            0x08 => {
                if self.x > 0 && !self.wrap_pending {
                    self.x -= 1;
                } else if self.wrap_pending {
                    // pending wrap at the last column: BS goes back one from there
                    self.x = self.cols.saturating_sub(2).min(self.x);
                }
                self.wrap_pending = false;
            }
            0x09 => self.tab_forward(1),
            0x0a..=0x0c => self.linefeed(),
            0x0d => {
                self.x = 0;
                self.wrap_pending = false;
            }
            0x0e => self.gl = 1,
            0x0f => self.gl = 0,
            0x84 => self.index(),
            0x85 => {
                self.x = 0;
                self.index();
            }
            0x88 => self.tabs[self.x] = true,
            0x8d => self.reverse_index(),
            _ => {}
        }
    }

    fn osc_dispatch(&mut self, params: &[&[u8]], _bell_terminated: bool) {
        let which = match params.first() {
            Some(p) => *p,
            None => return,
        };
        let rest = || -> String {
            let joined: Vec<u8> = params[1..].join(&b';');
            String::from_utf8_lossy(&joined).into_owned()
        };
        match which {
            b"0" | b"2" => {
                let t = rest();
                self.title = t;
                self.title_changed = true;
            }
            b"7" => self.cwd_url = rest(),
            _ => {}
        }
    }

    fn csi_dispatch(&mut self, params: &vte::Params, intermediates: &[u8], ignore: bool, action: char) {
        if ignore {
            return;
        }
        match intermediates {
            [] => {}
            [b'?'] => {
                match action {
                    'h' => self.set_private_modes(params, true),
                    'l' => self.set_private_modes(params, false),
                    'J' => self.erase_in_display(arg0(params, 0)),
                    'K' => self.erase_in_line(arg0(params, 0)),
                    'n' if arg0(params, 0) == 6 => {
                        let y = if self.has(M_ORIGIN) { self.y.saturating_sub(self.top) } else { self.y };
                        let s = format!("\x1b[?{};{}R", y + 1, self.x + 1);
                        self.reply(&s);
                    }
                    _ => {} // ?r ?s (DEC mode save/restore), ?u (kitty keyboard query) ...
                }
                return;
            }
            [b'>'] => {
                if action == 'c' && arg0(params, 0) == 0 {
                    self.reply("\x1b[>0;10;1c"); // secondary DA
                }
                return;
            }
            [b'!'] if action == 'p' => {
                // DECSTR soft reset
                self.modes = (self.modes & (M_ALT_SCREEN | M_MOUSE_X10 | M_MOUSE_NORMAL | M_MOUSE_BUTTON | M_MOUSE_ANY | M_MOUSE_SGR | M_BRACKETED_PASTE | M_FOCUS))
                    | DEFAULT_MODES;
                self.pen = Pen::default();
                self.top = 0;
                self.bottom = self.rows - 1;
                self.charsets = [false, false];
                self.gl = 0;
                return;
            }
            _ => return, // CSI SP q (cursor style), CSI < / = ... and others
        }
        let n = || arg(params, 0, 1) as usize;
        match action {
            '@' => self.insert_blank(n()),
            'A' => self.move_up(n()),
            'B' | 'e' => self.move_down(n()),
            'C' | 'a' => {
                let x = self.x + n();
                self.set_x(x)
            }
            'D' => {
                let x = self.x.saturating_sub(n());
                self.set_x(x)
            }
            'E' => {
                self.move_down(n());
                self.x = 0;
            }
            'F' => {
                self.move_up(n());
                self.x = 0;
            }
            'G' | '`' => self.set_x(n() - 1),
            'H' | 'f' => {
                let row = arg(params, 0, 1) as usize - 1;
                let col = arg(params, 1, 1) as usize - 1;
                self.goto(col, row);
            }
            'I' => self.tab_forward(n()),
            'J' => self.erase_in_display(arg0(params, 0)),
            'K' => self.erase_in_line(arg0(params, 0)),
            'L' => self.insert_lines(n()),
            'M' => self.delete_lines(n()),
            'P' => self.delete_chars(n()),
            'S' => {
                let (t, b) = (self.top, self.bottom);
                self.scroll_up_region(t, b, n(), false);
            }
            'T' => {
                if params.len() <= 1 {
                    let (t, b) = (self.top, self.bottom);
                    self.scroll_down_region(t, b, n());
                }
            }
            'X' => {
                let (x, y) = (self.x, self.y);
                self.erase_cells(y, x, x + n());
            }
            'Z' => self.tab_back(n()),
            'b' => {
                let c = self.last_char;
                for _ in 0..n().min(65535) {
                    self.put_char(c);
                }
            }
            'c' => {
                if arg0(params, 0) == 0 {
                    self.reply("\x1b[?6c");
                }
            }
            'd' => {
                let row = n() - 1;
                let x = self.x;
                self.goto(x, row);
            }
            'g' => match arg0(params, 0) {
                0 => self.tabs[self.x] = false,
                3 => self.tabs.iter_mut().for_each(|t| *t = false),
                _ => {}
            },
            'h' => self.set_ansi_modes(params, true),
            'l' => self.set_ansi_modes(params, false),
            'm' => self.sgr(params),
            'n' => match arg0(params, 0) {
                5 => self.reply("\x1b[0n"),
                6 => {
                    let y = if self.has(M_ORIGIN) { self.y.saturating_sub(self.top) } else { self.y };
                    let s = format!("\x1b[{};{}R", y + 1, self.x + 1);
                    self.reply(&s);
                }
                _ => {}
            },
            'r' => {
                let top = arg(params, 0, 1) as usize - 1;
                let bottom = (arg(params, 1, self.rows as u16) as usize).min(self.rows) - 1;
                if top < bottom {
                    self.top = top;
                    self.bottom = bottom;
                    self.goto(0, 0);
                }
            }
            's' => {
                if arg0(params, 0) == 0 && params.len() <= 1 {
                    self.save_cursor();
                }
            }
            'u' => self.restore_cursor(),
            't' => {
                if arg0(params, 0) == 18 {
                    let s = format!("\x1b[8;{};{}t", self.rows, self.cols);
                    self.reply(&s);
                }
            }
            _ => {}
        }
    }

    fn esc_dispatch(&mut self, intermediates: &[u8], ignore: bool, byte: u8) {
        if ignore {
            return;
        }
        match (intermediates, byte) {
            ([], b'D') => self.index(),
            ([], b'E') => {
                self.x = 0;
                self.index();
            }
            ([], b'H') => self.tabs[self.x] = true,
            ([], b'M') => self.reverse_index(),
            ([], b'7') => self.save_cursor(),
            ([], b'8') => self.restore_cursor(),
            ([], b'c') => {
                self.reset();
            }
            ([], b'=') => self.modes |= M_APP_KEYPAD,
            ([], b'>') => self.modes &= !M_APP_KEYPAD,
            ([], b'Z') => self.reply("\x1b[?6c"),
            ([b'#'], b'8') => {
                for y in 0..self.rows {
                    for c in self.grid[y].cells.iter_mut() {
                        *c = Cell { ch: 'E', ..Cell::BLANK };
                    }
                    self.grid[y].extra.clear();
                }
                self.all_dirty = true;
            }
            ([b'('], c) => self.charsets[0] = c == b'0',
            ([b')'], c) => self.charsets[1] = c == b'0',
            _ => {}
        }
    }
}

/// The terminal plus its parser.
pub struct Emulator {
    parser: vte::Parser,
    pub term: Term,
}

impl Emulator {
    pub fn new(cols: usize, rows: usize, history: usize) -> Emulator {
        Emulator { parser: vte::Parser::new(), term: Term::new(cols, rows, history) }
    }

    /// Feed raw bytes; UTF-8 sequences and escape sequences may be split
    /// across calls.
    pub fn feed(&mut self, data: &[u8]) {
        self.parser.advance(&mut self.term, data);
    }
}
