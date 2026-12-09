use crate::term::*;

fn emu(cols: usize, rows: usize) -> Emulator {
    Emulator::new(cols, rows, 100)
}

fn screen_text(e: &Emulator, y: usize) -> String {
    let t = &e.term;
    t.row_text(t.history_len() + y, 0, t.cols)
}

fn cell(e: &Emulator, y: usize, x: usize) -> Cell {
    e.term.screen_row(y).cell(x)
}

#[test]
fn prints_and_wraps() {
    let mut e = emu(5, 3);
    e.feed(b"abcdefg");
    assert_eq!(screen_text(&e, 0), "abcde");
    assert_eq!(screen_text(&e, 1), "fg   ");
    assert_eq!((e.term.x, e.term.y), (2, 1));
}

#[test]
fn pending_wrap_then_cr_lf_does_not_add_blank_line() {
    let mut e = emu(5, 3);
    e.feed(b"abcde\r\nx");
    assert_eq!(screen_text(&e, 0), "abcde");
    assert_eq!(screen_text(&e, 1), "x    ");
}

#[test]
fn no_autowrap_overwrites_last_column() {
    let mut e = emu(5, 2);
    e.feed(b"\x1b[?7labcdefg");
    assert_eq!(screen_text(&e, 0), "abcdg");
    assert_eq!(screen_text(&e, 1), "     ");
}

#[test]
fn cursor_moves() {
    let mut e = emu(10, 5);
    e.feed(b"\x1b[3;4H");
    assert_eq!((e.term.x, e.term.y), (3, 2));
    e.feed(b"\x1b[A\x1b[2C");
    assert_eq!((e.term.x, e.term.y), (5, 1));
    e.feed(b"\x1b[10B\x1b[20D");
    assert_eq!((e.term.x, e.term.y), (0, 4));
    e.feed(b"\x1b[7G\x1b[2d");
    assert_eq!((e.term.x, e.term.y), (6, 1));
    e.feed(b"\x1b[H");
    assert_eq!((e.term.x, e.term.y), (0, 0));
    e.feed(b"\tX");
    assert_eq!(screen_text(&e, 0), "        X ");
    e.feed(b"\x1b[Z\x1b[ZY");
    assert_eq!(screen_text(&e, 0), "Y       X ");
}

#[test]
fn sgr_colours_and_flags() {
    let mut e = emu(20, 2);
    e.feed(b"\x1b[1;31mA\x1b[0;38;5;196mB\x1b[48;2;10;20;30mC\x1b[0m\x1b[38:2::1:2:3mD\x1b[4;7;9;3mE\x1b[24;27mF\x1b[0m\x1b[94mG");
    let a = cell(&e, 0, 0);
    assert_eq!((a.fg, a.flags & BOLD), (1, BOLD));
    assert_eq!(cell(&e, 0, 1).fg, 196);
    assert_eq!(cell(&e, 0, 2).bg, RGB_FLAG | 0x0a141e);
    assert_eq!(cell(&e, 0, 3).fg, RGB_FLAG | 0x010203);
    let ef = cell(&e, 0, 4).flags & VISUAL;
    assert_eq!(ef, UNDERLINE | REVERSE | STRIKE | ITALIC);
    assert_eq!(cell(&e, 0, 5).flags & VISUAL, STRIKE | ITALIC);
    assert_eq!(cell(&e, 0, 6).fg, 12);
}

#[test]
fn private_csi_is_not_sgr() {
    let mut e = emu(10, 2);
    e.feed(b"\x1b[>4;1ma");
    assert_eq!(cell(&e, 0, 0).flags & VISUAL, 0);
    e.feed(b"\x1b[>c");
    assert_eq!(e.term.take_replies(), b"\x1b[>0;10;1c");
}

#[test]
fn split_escape_and_utf8_across_feeds() {
    let mut e = emu(10, 2);
    let s = "é€😀".as_bytes();
    e.feed(b"a\x1b[3");
    e.feed(b"2mb");
    for b in s {
        e.feed(&[*b]);
    }
    assert_eq!(cell(&e, 0, 1).fg, 2);
    assert_eq!(screen_text(&e, 0), "abé€😀    ");
}

#[test]
fn wide_chars() {
    let mut e = emu(6, 2);
    e.feed("日本x".as_bytes());
    assert_eq!(e.term.x, 5);
    assert!(cell(&e, 0, 0).flags & WIDE != 0);
    assert!(cell(&e, 0, 1).flags & STUB != 0);
    assert_eq!(screen_text(&e, 0), "日本x ");
    // a wide char that does not fit moves to the next row
    e.feed("語".as_bytes());
    assert_eq!(screen_text(&e, 1), "語    ");
    // overwriting half of a wide character blanks the other half
    e.feed(b"\x1b[1;2HZ");
    assert_eq!(screen_text(&e, 0), " Z本x ");
    let runs = e.term.row_runs(e.term.history_len() + 1);
    assert_eq!(runs, vec![(0, 2, "語".to_string(), -1, -1, 0)]);
}

#[test]
fn combining_marks_stay_in_the_cell() {
    let mut e = emu(6, 1);
    e.feed("e\u{301}x".as_bytes());
    assert_eq!(screen_text(&e, 0), "e\u{301}x    ");
    assert_eq!(e.term.x, 2);
}

#[test]
fn scroll_region_and_history() {
    let mut e = emu(4, 4);
    e.feed(b"1\r\n2\r\n3\r\n4");
    e.feed(b"\x1b[2;3r"); // region rows 2..3, cursor home
    assert_eq!((e.term.x, e.term.y), (0, 0));
    e.feed(b"\x1b[3;1H\nX");
    assert_eq!(e.term.history_len(), 0, "a partial region never feeds the history");
    assert_eq!(screen_text(&e, 0), "1   ");
    assert_eq!(screen_text(&e, 1), "3   ");
    assert_eq!(screen_text(&e, 2), "X   ");
    assert_eq!(screen_text(&e, 3), "4   ");
    e.feed(b"\x1b[2;1H\x1bM"); // reverse index at the top of the region
    assert_eq!(screen_text(&e, 1), "    ");
    assert_eq!(screen_text(&e, 2), "3   ");
    e.feed(b"\x1b[r\x1b[4;1H\n\n");
    assert_eq!(e.term.history_len(), 2);
    assert_eq!(e.term.row_text(0, 0, 4), "1   ");
    assert_eq!(e.term.take_history_added_for_test(), 2);
}

#[test]
fn insert_delete_lines_and_chars() {
    let mut e = emu(6, 4);
    e.feed(b"aaaaaa\r\nbbbbbb\r\ncccccc\r\ndddddd");
    e.feed(b"\x1b[2;1H\x1b[L");
    assert_eq!(screen_text(&e, 1), "      ");
    assert_eq!(screen_text(&e, 2), "bbbbbb");
    assert_eq!(screen_text(&e, 3), "cccccc");
    e.feed(b"\x1b[2M");
    assert_eq!(screen_text(&e, 1), "cccccc");
    assert_eq!(screen_text(&e, 2), "      ");
    e.feed(b"\x1b[1;1Habcdef\x1b[1;2H\x1b[2P");
    assert_eq!(screen_text(&e, 0), "adef  ");
    e.feed(b"\x1b[2@");
    assert_eq!(screen_text(&e, 0), "a  def");
    e.feed(b"\x1b[4hXY\x1b[4l");
    assert_eq!(screen_text(&e, 0), "aXY  d");
    e.feed(b"\x1b[1;1H\x1b[3X");
    assert_eq!(screen_text(&e, 0), "     d");
}

#[test]
fn erase_modes() {
    let mut e = emu(4, 3);
    e.feed(b"aaaa\r\nbbbb\r\ncccc\x1b[2;3H\x1b[K");
    assert_eq!(screen_text(&e, 1), "bb  ");
    e.feed(b"\x1b[1K");
    assert_eq!(screen_text(&e, 1), "    ");
    e.feed(b"\x1b[1J");
    assert_eq!(screen_text(&e, 0), "    ");
    assert_eq!(screen_text(&e, 2), "cccc");
    e.feed(b"\x1b[J");
    assert_eq!(screen_text(&e, 2), "    ");
    e.feed(b"\x1b[1;1Hzz\x1b[2J");
    assert_eq!(screen_text(&e, 0), "    ");
    e.feed(b"\x1b#8");
    assert_eq!(screen_text(&e, 2), "EEEE");
}

#[test]
fn alt_screen_restores_main_and_cursor() {
    for mode in [b"1049".as_slice(), b"1047", b"47"] {
        let mut e = emu(10, 3);
        e.feed(b"main text\r\n");
        let mut on = b"\x1b[?".to_vec();
        on.extend_from_slice(mode);
        let mut off = on.clone();
        on.push(b'h');
        off.push(b'l');
        e.feed(&on);
        assert!(e.term.in_alt_screen());
        e.feed(b"\x1b[2J\x1b[Hfull\r\n\r\n\r\n\r\n");
        assert_eq!(e.term.history_len(), 0, "the alt screen never feeds the history");
        assert_eq!(screen_text(&e, 0).trim_end(), "");
        e.feed(&off);
        assert!(!e.term.in_alt_screen());
        assert_eq!(screen_text(&e, 0), "main text ");
        if mode == b"1049" {
            assert_eq!((e.term.x, e.term.y), (0, 1));
        }
    }
}

#[test]
fn modes_and_replies() {
    let mut e = emu(10, 5);
    e.feed(b"\x1b[?1h\x1b[?25l\x1b[?2004h\x1b[?1000h\x1b[?1006h");
    let m = e.term.modes;
    assert!(m & M_APP_CURSOR != 0 && m & M_CURSOR_VISIBLE == 0 && m & M_BRACKETED_PASTE != 0);
    assert!(m & M_MOUSE_NORMAL != 0 && m & M_MOUSE_SGR != 0);
    e.feed(b"\x1b[?1l\x1b[?25h\x1b[?1000l");
    assert!(e.term.modes & (M_APP_CURSOR | M_MOUSE_NORMAL) == 0);
    e.feed(b"\x1b[2;3H\x1b[6n\x1b[5n\x1b[c\x1b[18t");
    assert_eq!(e.term.take_replies(), b"\x1b[2;3R\x1b[0n\x1b[?6c\x1b[8;5;10t");
    // origin mode: positions are relative to the region
    e.feed(b"\x1b[2;4r\x1b[?6h\x1b[1;1H");
    assert_eq!(e.term.y, 1);
    e.feed(b"\x1b[9;1H");
    assert_eq!(e.term.y, 3);
}

#[test]
fn osc_title_and_cwd() {
    let mut e = emu(10, 2);
    e.feed(b"\x1b]0;My Title\x07");
    assert_eq!(e.term.title, "My Title");
    e.feed(b"\x1b]2;Sec");
    e.feed(b"ond\x1b\\");
    assert_eq!(e.term.title, "Second");
    e.feed(b"\x1b]7;file://host/tmp\x07");
    assert_eq!(e.term.cwd_url, "file://host/tmp");
}

#[test]
fn repeat_and_dec_graphics() {
    let mut e = emu(10, 2);
    e.feed(b"ab\x1b[3b");
    assert_eq!(screen_text(&e, 0), "abbbb     ");
    e.feed(b"\r\n\x1b(0lqk\x1b(Bq");
    assert_eq!(screen_text(&e, 1), "┌─┐q      ");
}

#[test]
fn resize_keeps_cursor_row_and_restores_history() {
    let mut e = emu(10, 5);
    e.feed(b"1\r\n2\r\n3\r\n4\r\n5");
    e.term.resize(10, 3);
    assert_eq!(e.term.history_len(), 2);
    assert_eq!(screen_text(&e, 0), "3         ");
    assert_eq!(e.term.y, 2);
    e.term.resize(4, 5);
    assert_eq!(e.term.history_len(), 0);
    assert_eq!(screen_text(&e, 0), "1   ");
    assert_eq!(e.term.y, 4);
    assert_eq!((e.term.cols, e.term.rows), (4, 5));
}

#[test]
fn history_ring_is_bounded() {
    let mut e = Emulator::new(5, 2, 10);
    for i in 0..50 {
        e.feed(format!("{}\r\n", i).as_bytes());
    }
    assert_eq!(e.term.history_len(), 10);
    assert_eq!(e.term.history_dropped, 39);
    assert_eq!(e.term.row_text(9, 0, 5), "48   ");
    e.feed(b"\x1b[3J");
    assert_eq!(e.term.history_len(), 0);
    assert_eq!(e.term.history_dropped, 49);
}

#[test]
fn row_runs_group_and_skip_blank() {
    let mut e = emu(12, 1);
    e.feed(b"ab\x1b[31mcd\x1b[0m  \x1b[44m  \x1b[0m x");
    let runs = e.term.row_runs(0);
    assert_eq!(
        runs,
        vec![
            (0, 2, "ab".to_string(), -1, -1, 0),
            (2, 4, "cd".to_string(), 1, -1, 0),
            (6, 8, "  ".to_string(), -1, 4, 0),
            (8, 12, " x  ".to_string(), -1, -1, 0),
        ]
    );
}

#[test]
fn dirty_rows() {
    let mut e = emu(5, 4);
    e.term.take_dirty();
    e.feed(b"\x1b[3;1Hx");
    assert_eq!(e.term.take_dirty(), vec![2]);
    assert!(e.term.take_dirty().is_empty());
}

#[test]
fn garbage_never_panics() {
    let mut e = emu(7, 3);
    let mut seed: u32 = 12345;
    let mut buf = Vec::new();
    for _ in 0..200_000 {
        seed = seed.wrapping_mul(1103515245).wrapping_add(12345);
        let b = (seed >> 16) as u8;
        // bias towards escape sequences
        buf.push(if b % 7 == 0 { 0x1b } else if b % 5 == 0 { b'[' } else { b });
    }
    e.feed(&buf);
    e.term.resize(3, 1);
    e.feed(&buf[..5000]);
    e.term.resize(40, 10);
    e.feed(&buf[..5000]);
}

impl Term {
    fn take_history_added_for_test(&mut self) -> u64 {
        std::mem::take(&mut self.history_added)
    }
}
