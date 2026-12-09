//! Python bindings: `_portals_term.Terminal`.
//!
//! Rows are returned as compact data (runs of equal-looking cells, or plain
//! text) so the renderer never creates one Python object per cell.

use pyo3::prelude::*;
use pyo3::types::PyBytes;

use crate::term::{self, Emulator};

#[pyclass(module = "_portals_term")]
pub struct Terminal {
    emu: Emulator,
}

#[pymethods]
impl Terminal {
    #[new]
    #[pyo3(signature = (cols=80, rows=24, history=10000))]
    fn new(cols: usize, rows: usize, history: usize) -> Self {
        Terminal { emu: Emulator::new(cols, rows, history) }
    }

    /// Feed raw bytes from the program (split UTF-8 and escape sequences are
    /// kept for the next call).
    fn feed(&mut self, py: Python<'_>, data: &[u8]) {
        let emu = &mut self.emu;
        if data.len() > 4096 {
            py.detach(|| emu.feed(data));
        } else {
            emu.feed(data);
        }
    }

    fn resize(&mut self, cols: usize, rows: usize) {
        self.emu.term.resize(cols, rows);
    }

    #[getter]
    fn cols(&self) -> usize {
        self.emu.term.cols
    }

    #[getter]
    fn rows(&self) -> usize {
        self.emu.term.rows
    }

    /// (x, y, visible)
    fn cursor(&self) -> (usize, usize, bool) {
        let t = &self.emu.term;
        (t.x, t.y, t.modes & term::M_CURSOR_VISIBLE != 0)
    }

    /// (text, flags, wide) of the cell under the cursor.
    fn cursor_cell(&self) -> (String, u16, bool) {
        self.emu.term.cursor_cell()
    }

    #[getter]
    fn modes(&self) -> u32 {
        self.emu.term.modes
    }

    #[getter]
    fn in_alt_screen(&self) -> bool {
        self.emu.term.in_alt_screen()
    }

    #[getter]
    fn title(&self) -> String {
        self.emu.term.title.clone()
    }

    /// The new title if it changed since the last call, else None.
    fn take_title(&mut self) -> Option<String> {
        let t = &mut self.emu.term;
        if t.title_changed {
            t.title_changed = false;
            Some(t.title.clone())
        } else {
            None
        }
    }

    #[getter]
    fn cwd_url(&self) -> String {
        self.emu.term.cwd_url.clone()
    }

    #[getter]
    fn bell_count(&self) -> u64 {
        self.emu.term.bell_count
    }

    #[getter]
    fn history_len(&self) -> usize {
        self.emu.term.history_len()
    }

    #[getter]
    fn history_dropped(&self) -> u64 {
        self.emu.term.history_dropped
    }

    /// Rows added to the history since the last call.
    fn take_history_added(&mut self) -> u64 {
        std::mem::take(&mut self.emu.term.history_added)
    }

    fn clear_history(&mut self) {
        self.emu.term.clear_history();
    }

    fn total_rows(&self) -> usize {
        self.emu.term.total_rows()
    }

    /// Text of a row by combined index (0 = oldest history row); the second
    /// half of a wide character adds nothing.
    #[pyo3(signature = (index, start=0, end=None))]
    fn row_text(&self, index: usize, start: usize, end: Option<usize>) -> String {
        let t = &self.emu.term;
        t.row_text(index, start, end.unwrap_or(t.cols))
    }

    /// Runs [(x0, x1, text, fg, bg, flags)] of a row by combined index.
    fn row_runs(&self, index: usize) -> Vec<term::Run> {
        self.emu.term.row_runs(index)
    }

    /// Runs of several rows at once (combined indexes start..end).
    fn rows_runs(&self, start: usize, end: usize) -> Vec<Vec<term::Run>> {
        (start..end).map(|i| self.emu.term.row_runs(i)).collect()
    }

    /// (text, fg, bg, flags) of one cell; text is "" for the second half of a
    /// wide character.  Flags include WIDE (256) and STUB (512).
    fn cell(&self, index: usize, x: usize) -> (String, i32, i32, u16) {
        match self.emu.term.row(index) {
            Some(r) => {
                let c = r.cell(x);
                (r.cell_text(x), c.fg, c.bg, c.flags)
            }
            None => (" ".to_string(), term::DEFAULT_COLOR, term::DEFAULT_COLOR, 0),
        }
    }

    /// Screen rows changed since the last call.
    fn take_dirty(&mut self) -> Vec<usize> {
        self.emu.term.take_dirty()
    }

    fn mark_all_dirty(&mut self) {
        self.emu.term.mark_all_dirty();
    }

    /// Bytes the terminal must send back to the program (DSR/DA answers).
    fn take_replies<'py>(&mut self, py: Python<'py>) -> Bound<'py, PyBytes> {
        PyBytes::new(py, &self.emu.term.take_replies())
    }
}

#[pymodule]
fn _portals_term(m: &Bound<'_, PyModule>) -> PyResult<()> {
    m.add_class::<Terminal>()?;
    m.add("VERSION", env!("CARGO_PKG_VERSION"))?;
    m.add("DEFAULT_COLOR", term::DEFAULT_COLOR)?;
    m.add("RGB_FLAG", term::RGB_FLAG)?;
    for (name, v) in [
        ("BOLD", term::BOLD),
        ("ITALIC", term::ITALIC),
        ("UNDERLINE", term::UNDERLINE),
        ("STRIKE", term::STRIKE),
        ("REVERSE", term::REVERSE),
        ("DIM", term::DIM),
        ("BLINK", term::BLINK),
        ("CONCEAL", term::CONCEAL),
        ("WIDE", term::WIDE),
        ("STUB", term::STUB),
    ] {
        m.add(name, v)?;
    }
    for (name, v) in [
        ("M_APP_CURSOR", term::M_APP_CURSOR),
        ("M_ORIGIN", term::M_ORIGIN),
        ("M_AUTOWRAP", term::M_AUTOWRAP),
        ("M_CURSOR_VISIBLE", term::M_CURSOR_VISIBLE),
        ("M_MOUSE_X10", term::M_MOUSE_X10),
        ("M_MOUSE_NORMAL", term::M_MOUSE_NORMAL),
        ("M_MOUSE_BUTTON", term::M_MOUSE_BUTTON),
        ("M_MOUSE_ANY", term::M_MOUSE_ANY),
        ("M_MOUSE_SGR", term::M_MOUSE_SGR),
        ("M_BRACKETED_PASTE", term::M_BRACKETED_PASTE),
        ("M_INSERT", term::M_INSERT),
        ("M_LNM", term::M_LNM),
        ("M_APP_KEYPAD", term::M_APP_KEYPAD),
        ("M_FOCUS", term::M_FOCUS),
        ("M_ALT_SCREEN", term::M_ALT_SCREEN),
    ] {
        m.add(name, v)?;
    }
    Ok(())
}
