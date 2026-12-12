//! portals-run, fast path.
//!
//! Starting a Windows app from the Start menu runs
//! `portals-run --capsule NAME -- PROGRAM ARGS...`. The Python version of
//! portals-run spends most of its time starting Python. This program does
//! the same job (find the capsule, set up Wine's environment, hand over to
//! Wine) in about a millisecond and leaves no process behind.
//!
//! Anything it does not handle itself (creating capsules, menu entries,
//! listings, errors) goes to the Python version: `portals run ARGS...`.
//! It must stay in step with portals/lib/portals/run.py (Capsule.env, run).

use std::env;
use std::ffi::{CString, OsStr, OsString};
use std::fs;
use std::os::unix::ffi::{OsStrExt, OsStringExt};
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;

const SYSTEM_CAPSULES: &str = "/var/lib/portals/capsules";
const DEFAULT_RUNTIMES: &str = "/usr/lib/portals/runtimes";
const D3D_OVERRIDES: &str = "d3d8,d3d9,d3d10core,d3d11,dxgi,d3d12,d3d12core=n,b";
const NO_WINE_MENUS: &str = "winemenubuilder.exe=d";
const PYTHON_PORTALS: &str = "/usr/bin/portals";

extern "C" {
    fn access(path: *const std::os::raw::c_char, mode: i32) -> i32;
    fn getuid() -> u32;
}
const W_OK: i32 = 2;

fn writable(p: &str) -> bool {
    let c = CString::new(p).unwrap();
    unsafe { access(c.as_ptr(), W_OK) == 0 }
}

/// The fast-path request: `--capsule NAME [--] PROGRAM ARGS...`.
#[derive(Debug, PartialEq)]
pub struct Request {
    pub capsule: String,
    pub program: OsString,
    pub args: Vec<OsString>,
}

pub fn parse(argv: &[OsString]) -> Option<Request> {
    let mut i: usize;
    let capsule = match argv.first()?.to_str()? {
        "--capsule" => {
            i = 2;
            argv.get(1)?.to_str()?.to_string()
        }
        s if s.starts_with("--capsule=") => {
            i = 1;
            s["--capsule=".len()..].to_string()
        }
        _ => return None,
    };
    if !valid_name(&capsule) {
        return None;
    }
    if argv.get(i).map(|a| a == "--").unwrap_or(false) {
        i += 1;
    } else if argv.get(i)?.as_bytes().first() == Some(&b'-') {
        return None; // another option: the Python version handles it
    }
    let program = argv.get(i)?.clone();
    if program.is_empty() {
        return None;
    }
    let mut args: Vec<OsString> = argv[i + 1..].to_vec();
    if args.first().map(|a| a == "--").unwrap_or(false) {
        args.remove(0);
    }
    Some(Request { capsule, program, args })
}

pub fn valid_name(name: &str) -> bool {
    !name.is_empty() && name.bytes().all(|b| b.is_ascii_alphanumeric() || b"._-".contains(&b))
}

fn capsules_root() -> PathBuf {
    if let Some(p) = env::var_os("PORTALS_CAPSULES") {
        return PathBuf::from(p);
    }
    let user = env::var("USER").unwrap_or_else(|_| unsafe { getuid() }.to_string());
    let user_dir = Path::new(SYSTEM_CAPSULES).join(&user);
    if writable(SYSTEM_CAPSULES) || user_dir.is_dir() {
        return user_dir;
    }
    let home = env::var_os("HOME").map(PathBuf::from).unwrap_or_else(|| PathBuf::from("/"));
    home.join(".local/share/portals/capsules")
}

/// The "bundle" string of capsule.json (written by run.py with json.dump).
pub fn bundle_of(json: &str) -> Option<String> {
    let at = json.find("\"bundle\"")? + "\"bundle\"".len();
    let rest = json[at..].trim_start().strip_prefix(':')?.trim_start().strip_prefix('"')?;
    let mut out = String::new();
    let mut chars = rest.chars();
    loop {
        match chars.next()? {
            '"' => break,
            '\\' => return None, // bundle ids have no escapes; let Python deal with it
            c => out.push(c),
        }
    }
    if valid_name(&out) { Some(out) } else { None }
}

/// Linux paths of existing files become Windows paths on drive Z:.
pub fn to_windows_path(arg: &OsStr) -> OsString {
    let b = arg.as_bytes();
    if b.first() == Some(&b'/') && Path::new(arg).exists() {
        let mut out = b"Z:".to_vec();
        out.extend(b.iter().map(|&c| if c == b'/' { b'\\' } else { c }));
        return OsString::from_vec(out);
    }
    arg.to_os_string()
}

pub struct Launch {
    pub exe: PathBuf,
    pub argv: Vec<OsString>,
    pub env: Vec<(OsString, OsString)>,
}

pub fn plan(req: &Request) -> Option<Launch> {
    let cap = capsules_root().join(&req.capsule);
    let meta = fs::read_to_string(cap.join("capsule.json")).ok()?;
    let bundle = bundle_of(&meta)?;
    let runtimes = env::var_os("PORTALS_RUNTIMES").unwrap_or_else(|| DEFAULT_RUNTIMES.into());
    let bindir = Path::new(&runtimes).join(&bundle).join("bin");
    let wine = bindir.join("wine");
    if !wine.exists() {
        return None; // the Python version explains what is missing
    }
    let mut overrides = format!("{D3D_OVERRIDES};{NO_WINE_MENUS}");
    if let Some(user) = env::var_os("WINEDLLOVERRIDES") {
        overrides.push(';');
        overrides.push_str(&user.to_string_lossy());
    }
    let mut path = bindir.clone().into_os_string();
    path.push(":");
    path.push(env::var_os("PATH").unwrap_or_else(|| "/usr/bin:/bin".into()));
    let mut envs = vec![
        ("WINEPREFIX".into(), cap.into_os_string()),
        ("WINEDLLOVERRIDES".into(), overrides.into()),
        ("PATH".into(), path),
    ];
    if env::var_os("WINEDEBUG").is_none() {
        envs.push(("WINEDEBUG".into(), "-all".into()));
    }
    if req.program == "wineserver" {
        let server = bindir.join("wineserver");
        let mut argv = vec![server.clone().into_os_string()];
        argv.extend(req.args.iter().cloned());
        return Some(Launch { exe: server, argv, env: envs });
    }
    let mut argv = vec![wine.clone().into_os_string(), req.program.clone()];
    argv.extend(req.args.iter().map(|a| to_windows_path(a)));
    Some(Launch { exe: wine, argv, env: envs })
}

fn fallback(argv: Vec<OsString>) -> ! {
    let err = Command::new(PYTHON_PORTALS).arg("run").args(argv).exec();
    eprintln!("portals-run: cannot start {PYTHON_PORTALS}: {err}");
    std::process::exit(127);
}

fn main() {
    let argv: Vec<OsString> = env::args_os().skip(1).collect();
    let Some(launch) = parse(&argv).and_then(|r| plan(&r)) else { fallback(argv) };
    if env::var_os("PORTALS_LAUNCH_DRY_RUN").is_some() {
        for (k, v) in &launch.env {
            println!("env {}={}", k.to_string_lossy(), v.to_string_lossy());
        }
        for a in &launch.argv {
            println!("arg {}", a.to_string_lossy());
        }
        return;
    }
    let mut cmd = Command::new(&launch.exe);
    cmd.arg0(&launch.argv[0]).args(&launch.argv[1..]);
    for (k, v) in &launch.env {
        cmd.env(k, v);
    }
    let err = cmd.exec();
    eprintln!("portals-run: cannot start {}: {err}", launch.exe.display());
    std::process::exit(126);
}

#[cfg(test)]
mod tests {
    use super::*;

    fn v(a: &[&str]) -> Vec<OsString> {
        a.iter().map(OsString::from).collect()
    }

    #[test]
    fn parses_menu_entries() {
        let r = parse(&v(&["--capsule", "notepad-pp", "--", "C:\\npp\\notepad++.exe", "/tmp"])).unwrap();
        assert_eq!(r.capsule, "notepad-pp");
        assert_eq!(r.program, "C:\\npp\\notepad++.exe");
        assert_eq!(r.args, v(&["/tmp"]));
        let r = parse(&v(&["--capsule=a", "winecfg"])).unwrap();
        assert_eq!((r.capsule.as_str(), r.args.len()), ("a", 0));
        let r = parse(&v(&["--capsule", "a", "wineserver", "--", "-k"])).unwrap();
        assert_eq!(r.args, v(&["-k"]));
    }

    #[test]
    fn leaves_the_rest_to_python() {
        for a in [&["--list"][..], &["--capsule", "a", "--init"], &["--capsule", "a", "--path"],
                  &["--capsule", "a", "--bundle", "x", "app.exe"], &["--capsule", "../x", "a.exe"],
                  &["--capsule", "a"], &["--capsule", "a", "--"], &["app.exe"], &[]] {
            assert!(parse(&v(a)).is_none(), "{a:?}");
        }
    }

    #[test]
    fn reads_the_bundle() {
        let j = "{\n  \"name\": \"a\",\n  \"bundle\": \"wine-11.0-2\",\n  \"graphics\": \"dxvk\"\n}";
        assert_eq!(bundle_of(j).as_deref(), Some("wine-11.0-2"));
        assert_eq!(bundle_of("{\"bundle\":\"../evil\"}"), None);
        assert_eq!(bundle_of("{}"), None);
    }

    #[test]
    fn windows_paths() {
        assert_eq!(to_windows_path(OsStr::new("/tmp")), "Z:\\tmp");
        assert_eq!(to_windows_path(OsStr::new("/no/such/file-xyz")), "/no/such/file-xyz");
        assert_eq!(to_windows_path(OsStr::new("-k")), "-k");
    }
}
