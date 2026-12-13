//! Talking to the running splash: small files in /run/portals-splash/.
//!
//!     message   the text to show (up to two lines)
//!     progress  0-100: an update is being installed ("Working on updates N%")
//!     quit      present: stop ("retain" inside: leave the picture and the
//!               console in graphics mode for the program that comes next)
//!     pid       the running splash
//!     boot-done the start-up splash has finished (it does not come back in
//!               this boot, e.g. when someone isolates graphical.target)
//!
//! Every file is written whole and renamed into place, which also changes the
//! folder's modification time: the splash looks at that once a frame (one
//! stat) and only reads the files when it changed.
use crate::scene::State;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::time::SystemTime;

pub const DEFAULT_DIR: &str = "/run/portals-splash";
pub const MAX_LINES: usize = 2;
pub const MAX_CHARS: usize = 120;

pub fn dir() -> PathBuf {
    std::env::var_os("PORTALS_SPLASH_RUN").map(PathBuf::from).unwrap_or_else(|| DEFAULT_DIR.into())
}

/// Message text as given on the command line or read from the file: a
/// literal "\n" or a newline starts the second line; control characters
/// go, lines are trimmed and cut, empty lines dropped. Empty: no message.
pub fn parse_message(raw: &str) -> Vec<String> {
    raw.replace("\\n", "\n")
        .split('\n')
        .map(|l| {
            let clean: String =
                l.chars().map(|c| if c.is_control() { ' ' } else { c }).collect();
            let t = clean.trim();
            let mut s: String = t.chars().take(MAX_CHARS).collect();
            if t.chars().count() > MAX_CHARS {
                s.pop();
                s.push('\u{2026}');
            }
            s
        })
        .filter(|l| !l.is_empty())
        .take(MAX_LINES)
        .collect()
}

/// "30", "30%", " 42.6 " -> percent 0-100; "", "none", "off", negative -> no progress.
pub fn parse_progress(raw: &str) -> Option<u8> {
    let t = raw.trim().trim_end_matches('%').trim();
    let v: f64 = t.parse().ok()?;
    if !v.is_finite() || v < 0.0 {
        return None;
    }
    Some(v.min(100.0).round() as u8)
}

pub fn write(dir: &Path, name: &str, content: &str) -> io::Result<()> {
    fs::create_dir_all(dir)?;
    let tmp = dir.join(format!(".{name}.{}", std::process::id()));
    fs::write(&tmp, content)?;
    fs::rename(&tmp, dir.join(name)).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        e
    })
}

pub fn remove(dir: &Path, name: &str) {
    let _ = fs::remove_file(dir.join(name));
}

pub fn read(dir: &Path, name: &str) -> Option<String> {
    fs::read_to_string(dir.join(name)).ok()
}

/// The folder's modification time (changes with every write).
pub fn stamp(dir: &Path) -> Option<SystemTime> {
    fs::metadata(dir).and_then(|m| m.modified()).ok()
}

/// Message and progress from the files into `state`. True if it changed.
pub fn load(dir: &Path, state: &mut State) -> bool {
    let message = read(dir, "message").map(|s| parse_message(&s)).unwrap_or_default();
    let progress = read(dir, "progress").and_then(|s| parse_progress(&s));
    let changed = message != state.message || progress != state.progress;
    state.message = message;
    state.progress = progress;
    changed
}

/// None: keep going; Some(retain): stop.
pub fn quit_requested(dir: &Path) -> Option<bool> {
    read(dir, "quit").map(|s| s.trim() == "retain")
}

/// The pid of the running splash, if one is running.
pub fn running(dir: &Path) -> Option<i32> {
    let pid: i32 = read(dir, "pid")?.trim().parse().ok()?;
    if pid == std::process::id() as i32 || !crate::sys::alive(pid) {
        return None;
    }
    // a recycled pid belongs to some other program
    match fs::read_to_string(format!("/proc/{pid}/comm")) {
        Ok(comm) if !comm.trim().starts_with("portals-splash") => None,
        _ => Some(pid),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::scene::Mode;

    #[test]
    fn messages() {
        assert_eq!(parse_message("Hello"), vec!["Hello"]);
        assert_eq!(parse_message("  a \\n b  "), vec!["a", "b"]);
        assert_eq!(parse_message("a\nb\nc"), vec!["a", "b"]);
        assert_eq!(parse_message("\n\nx\n"), vec!["x"]);
        assert!(parse_message("").is_empty());
        assert!(parse_message("   \n ").is_empty());
        assert_eq!(parse_message("a\x1b[31mb\tc"), vec!["a [31mb c"]);
        let long = "x".repeat(500);
        let m = parse_message(&long);
        assert_eq!(m[0].chars().count(), MAX_CHARS);
        assert!(m[0].ends_with('\u{2026}'));
        assert_eq!(parse_message("Don’t"), vec!["Don’t"]);
    }

    #[test]
    fn progress() {
        assert_eq!(parse_progress("30"), Some(30));
        assert_eq!(parse_progress(" 30% \n"), Some(30));
        assert_eq!(parse_progress("42.6"), Some(43));
        assert_eq!(parse_progress("250"), Some(100));
        assert_eq!(parse_progress("0"), Some(0));
        assert_eq!(parse_progress("-1"), None);
        assert_eq!(parse_progress(""), None);
        assert_eq!(parse_progress("none"), None);
        assert_eq!(parse_progress("NaN"), None);
    }

    #[test]
    fn files_round_trip() {
        let d = std::env::temp_dir().join(format!("portals-splash-ctl-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        let mut s = State::new(Mode::Boot);
        assert!(!load(&d, &mut s));
        write(&d, "progress", "55").unwrap();
        write(&d, "message", "One\\nTwo").unwrap();
        assert!(load(&d, &mut s));
        assert_eq!(s.progress, Some(55));
        assert_eq!(s.message, vec!["One", "Two"]);
        assert!(!load(&d, &mut s), "nothing new");
        assert_eq!(quit_requested(&d), None);
        write(&d, "quit", "retain\n").unwrap();
        assert_eq!(quit_requested(&d), Some(true));
        write(&d, "quit", "").unwrap();
        assert_eq!(quit_requested(&d), Some(false));
        // no stray temporary files
        let names: Vec<_> = fs::read_dir(&d).unwrap().map(|e| e.unwrap().file_name()).collect();
        assert_eq!(names.len(), 3, "{names:?}");
        write(&d, "pid", &std::process::id().to_string()).unwrap();
        assert_eq!(running(&d), None, "ourselves");
        write(&d, "pid", "999999999").unwrap();
        assert_eq!(running(&d), None);
        fs::remove_dir_all(&d).unwrap();
    }
}
