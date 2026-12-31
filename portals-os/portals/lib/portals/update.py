"""portals update: keep Portals up to date, the way Windows Update does.

Portals' own parts are GitHub releases of Shredder565/portals-os:
  portals-N   Portals itself      (asset portals_<version>_all.deb)
  runtime-N   the Windows runtime (assets portals-runtime-*.deb)
  kernel-N    a Linux kernel      (assets linux-*.deb; optional)
  core-N      Portals Core, our own OS, for the start menu (asset portals-core_*.deb; optional)
  base-N      a tested Debian snapshot.debian.org timestamp (asset base.json)

Debian itself comes from "the Portals base": snapshot.debian.org frozen at a
timestamp Portals has tested (Settings can switch to the live mirrors).

In the background (portals-update.timer, 10 minutes after boot and daily)
everything is downloaded but nothing installed; you are told "Updates are
ready - restart to install". Installing happens while the computer restarts
(systemd offline update), after a Snapper snapshot; if the update fails, or
the computer does not start properly afterwards, that snapshot is put back.

    portals update --check [--json]   say whether updates exist (no root needed)
    portals update --status [--json]  what is downloaded / scheduled / happened
    sudo portals update --download    download everything, install at restart
    sudo portals update --restart-install [--poweroff] [--no-reboot]
                                      restart now and install while restarting
    sudo portals update --cancel      do not install at the next restart
    sudo portals update --install-now [--system]
                                      install Portals' packages right now (tests,
                                      CI); --system also runs apt-get upgrade.
                                      This is also what plain `portals update` does.
    sudo portals update --pause DAYS | --resume | --base on|off

In the live session nothing is installed unless --force is given. Without a
network connection it says so and exits normally.
"""
import argparse
import datetime
import hashlib
import json
import os
import re
import subprocess
import sys
import urllib.request

REPO = "Shredder565/portals-os"
API = f"https://api.github.com/repos/{REPO}/releases?per_page=50"
CACHE = "/var/cache/portals"
STATE = "/var/lib/portals/update-state.json"
LEGACY_STAMP = "/var/lib/portals/runtime-release"

KINDS = ("portals", "runtime")
OPTIONAL_KINDS = ("kernel", "core", "term-core")   # only listed once such a release exists
TAG_RE = {"portals": re.compile(r"portals-(\d+)"), "runtime": re.compile(r"runtime-(\d+)"),
          "kernel": re.compile(r"kernel-(\d+)"), "core": re.compile(r"core-(\d+)"), "term-core": re.compile(r"term-core-(\d+)")}
ASSET_RE = {"portals": re.compile(r"portals_[^_/]+_all\.deb"),
            "runtime": re.compile(r"portals-runtime-[^/]*\.deb"),
            "kernel": re.compile(r"linux-[^_/]+_[^_/]+_[^_/]+\.deb"),
            "core": re.compile(r"portals-core_[^_/]+_amd64\.deb"),
            "term-core": re.compile(r"portals-(term-core|launch|splash)_[^_/]+_amd64\.deb")}

quiet = False


def log(msg):
    if not quiet:
        print(f"portals update: {msg}", flush=True)


# ------------------------------------------------------------------ GitHub ---

def get(url, accept="application/vnd.github+json"):
    req = urllib.request.Request(url, headers={"Accept": accept, "User-Agent": "portals-update"})
    return urllib.request.urlopen(req, timeout=60)


def fetch_releases():
    """All releases of the repository (newest first, as GitHub lists them)."""
    with get(API) as r:
        return json.load(r)


def tag_number(kind, tag):
    m = TAG_RE[kind].fullmatch(tag or "")
    return int(m.group(1)) if m else -1


def assets_of(kind, release):
    return [a for a in release.get("assets", []) if ASSET_RE[kind].fullmatch(a.get("name", ""))]


def newest_release(releases, kind):
    """Newest non-draft release of this kind that has its packages attached."""
    rels = [r for r in releases
            if not r.get("draft") and tag_number(kind, r.get("tag_name")) >= 0 and assets_of(kind, r)]
    return max(rels, key=lambda r: tag_number(kind, r["tag_name"]), default=None)


# ------------------------------------------------------------------- state ---

def now_iso():
    return datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0).isoformat()


def load_state():
    state = {}
    try:
        with open(STATE) as f:
            state = json.load(f)
        if not isinstance(state, dict):
            state = {}
    except (OSError, ValueError):
        pass
    out = dict(state)  # keep what the background updater records (pending, history, ...)
    out.update({"checked": state.get("checked", ""),
                "portals": state.get("portals") or "",
                "runtime": state.get("runtime") or "",
                "available": {"portals": None, "runtime": None}})
    avail = state.get("available")
    kinds = KINDS + tuple(k for k in OPTIONAL_KINDS
                          if state.get(k) or (isinstance(avail, dict) and k in avail))
    if isinstance(avail, dict):
        out["available"].update({k: avail.get(k) for k in kinds})
    if not out["runtime"]:
        # Older Portals recorded the runtime release in a separate file.
        try:
            with open(LEGACY_STAMP) as f:
                out["runtime"] = f.read().strip()
        except OSError:
            pass
    return out


def save_state(state):
    os.makedirs(os.path.dirname(STATE), exist_ok=True)
    tmp = STATE + ".tmp"
    with open(tmp, "w") as f:
        json.dump(state, f, indent=2)
        f.write("\n")
    os.chmod(tmp, 0o644)  # readable by everyone: Settings, the Start menu, notifications
    os.replace(tmp, STATE)
    if state.get("runtime"):
        with open(LEGACY_STAMP, "w") as f:
            f.write(state["runtime"] + "\n")


# ---------------------------------------------------------------- packages ---

def dpkg_version(package):
    """Installed version of a package, or "" if it is not installed."""
    try:
        r = subprocess.run(["dpkg-query", "-W", "-f", "${db:Status-Status} ${Version}", package],
                           capture_output=True, text=True)
    except OSError:
        return ""
    status, _, version = r.stdout.strip().partition(" ")
    return version if r.returncode == 0 and status == "installed" else ""


def already_installed(kind, release):
    """True if every package of this release is installed at exactly its version
    (for example the Portals package that came with the ISO)."""
    assets = assets_of(kind, release)
    for a in assets:
        parts = a["name"][:-len(".deb")].split("_")
        if len(parts) != 3 or dpkg_version(parts[0]) != parts[1]:
            return False
    return bool(assets)


def is_root():
    return os.geteuid() == 0


def is_live():
    try:
        with open("/proc/cmdline") as f:
            return "boot=live" in f.read().split()
    except OSError:
        return False


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def download(kind, asset, cache=None):
    cache = os.path.join(cache or CACHE, kind)
    os.makedirs(cache, exist_ok=True)
    path = os.path.join(cache, asset["name"])
    want = (asset.get("digest") or "").removeprefix("sha256:")
    if os.path.exists(path) and want and sha256(path) == want:
        return path
    log(f"downloading {asset['name']} ({asset.get('size', 0) // (1024 * 1024)} MB)")
    tmp = path + ".part"
    with get(asset["browser_download_url"], accept="application/octet-stream") as r, open(tmp, "wb") as f:
        while chunk := r.read(1 << 20):
            f.write(chunk)
    if want and sha256(tmp) != want:
        os.unlink(tmp)
        raise RuntimeError(f"checksum mismatch for {asset['name']}, not installing")
    os.replace(tmp, path)
    return path


def clean_cache(kind, keep, cache=None):
    cache = os.path.join(cache or CACHE, kind)
    try:
        names = os.listdir(cache)
    except OSError:
        return
    for name in names:
        path = os.path.join(cache, name)
        if path not in keep and os.path.isfile(path):
            os.unlink(path)


def apt(*args):
    env = dict(os.environ, DEBIAN_FRONTEND="noninteractive")
    return subprocess.run(["apt-get", *args], env=env).returncode


# -------------------------------------------------------------------- main ---

def check(state, releases):
    """Fill state["available"] from the release list. Returns {kind: release} to install."""
    todo = {}
    kinds = KINDS + tuple(k for k in OPTIONAL_KINDS
                          if state.get(k) or newest_release(releases, k))
    for kind in kinds:
        state.setdefault(kind, "")
        rel = newest_release(releases, kind)
        state["available"][kind] = None
        if not rel:
            continue
        tag = rel["tag_name"]
        if state[kind] == tag:
            continue
        if tag_number(kind, tag) <= tag_number(kind, state[kind]):
            continue  # what is installed is as new or newer (e.g. a release was withdrawn)
        if already_installed(kind, rel):
            state[kind] = tag
            continue
        state["available"][kind] = tag
        todo[kind] = rel
    state["checked"] = now_iso()
    return todo


LOCK = "/run/portals-update.lock"
_lock_file = None


def take_lock(path=None):
    """One background update at a time (timer vs. Settings). Held until exit."""
    global _lock_file
    import fcntl
    try:
        _lock_file = open(path or LOCK, "w")
        fcntl.flock(_lock_file, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        return False
    return True


def build_parser():
    p = argparse.ArgumentParser(prog="portals update", description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--check", action="store_true", help="only say whether updates exist")
    p.add_argument("--json", action="store_true", help="print the result as JSON")
    p.add_argument("--status", action="store_true",
                   help="show what is downloaded, scheduled and what happened (no network)")
    p.add_argument("--download", action="store_true",
                   help="download everything; install at the next restart")
    p.add_argument("--scheduled", action="store_true",
                   help="(with --download) run from the timer: obey a pause")
    p.add_argument("--restart-install", action="store_true",
                   help="restart now and install the downloaded updates while restarting")
    p.add_argument("--poweroff", action="store_true",
                   help="(with --restart-install) shut down instead of starting again")
    p.add_argument("--no-reboot", action="store_true",
                   help="(with --restart-install) only schedule; restart some other way")
    p.add_argument("--cancel", action="store_true", help="do not install at the next restart")
    p.add_argument("--install-now", action="store_true",
                   help="install Portals' own updates right now (default without options)")
    p.add_argument("--system", action="store_true",
                   help="(with --install-now) also run apt-get update and apt-get upgrade")
    p.add_argument("--pause", type=int, metavar="DAYS",
                   help="pause background updates for DAYS days")
    p.add_argument("--resume", action="store_true", help="resume background updates")
    p.add_argument("--base", choices=("on", "off"),
                   help="use the tested Portals base (on) or the live Debian mirrors (off)")
    p.add_argument("--offline-install", action="store_true", help=argparse.SUPPRESS)
    p.add_argument("--boot-check", choices=("boot", "confirm", "deadline"), help=argparse.SUPPRESS)
    p.add_argument("--notify", action="store_true", help=argparse.SUPPRESS)
    p.add_argument("--force", action="store_true", help="work even in the live session")
    return p


def main(argv=None):
    global quiet
    a = build_parser().parse_args(sys.argv[1:] if argv is None else argv)
    quiet = a.json

    def finish(state, code=0, error=None):
        if a.json:
            out = dict(state)
            if error:
                out["error"] = error
            print(json.dumps(out, indent=2))
        return code

    if a.notify:                       # as the desktop user (portals-update-notify.service)
        from .updates import notify
        return notify.main()
    if a.status:
        from .updates import agent
        state = agent.Agent(log=log).status()
        if a.json:
            print(json.dumps(state, indent=2))
        else:
            print(describe(state))
        return 0

    background = (a.download or a.restart_install or a.cancel or a.offline_install
                  or a.boot_check or a.pause is not None or a.resume or a.base)
    state = load_state()
    if not a.check and not is_root():
        what = "changing updates" if background else "installing updates"
        msg = f"{what} needs administrator rights: run  sudo portals update"
        if a.json:
            return finish(state, 1, msg)
        print(f"portals update: {msg}", file=sys.stderr)
        return 1
    live = is_live() and not a.force
    if live and not a.check:
        log("live session: skipped (install Portals first, or use --force)")
        return finish(state)

    if background:
        from .updates import agent
        if not (a.offline_install or a.boot_check) and not take_lock():
            log("another `portals update` is running; try again in a moment")
            return 1
        ag = agent.Agent(log=log)
        if a.offline_install:
            return ag.offline_install()
        if a.boot_check:
            return ag.boot_check(a.boot_check)
        if a.pause is not None:
            return ag.set_pause(a.pause)
        if a.resume:
            return ag.set_pause(0)
        if a.base:
            return ag.set_base(a.base == "on")
        if a.cancel:
            return ag.cancel()
        if a.download:
            code = ag.download(scheduled=a.scheduled)
            return finish(ag.status(), code) if a.json else code
        return ag.schedule(reboot=not a.no_reboot, poweroff=a.poweroff)

    try:
        releases = fetch_releases()
        if not isinstance(releases, list):
            raise ValueError("unexpected answer from GitHub")
    except Exception as e:  # offline, rate limited, repo unreachable
        log(f"could not reach GitHub ({e}); will try again later")
        return finish(state, 0, f"could not reach GitHub: {e}")

    if a.check:
        from .updates import agent
        try:
            todo, _target = agent.Agent(log=log).check(state, releases)
        except Exception as e:  # noqa: BLE001 - base manifest trouble must not hide the rest
            log(f"could not check the tested Debian base ({e})")
            todo = check(state, releases)
    else:
        todo = check(state, releases)
    for kind, tag in state["available"].items():
        if tag:
            log(f"{kind}: update available: {tag} (installed: {state.get(kind) or 'none'})")
        elif state.get(kind):
            log(f"{kind}: up to date ({state[kind]})")
        else:
            log(f"{kind}: nothing published yet")

    if a.check:
        if is_root():
            save_state(state)
        return finish(state)

    code = 0
    if todo:
        try:
            paths = {kind: [download(kind, x) for x in assets_of(kind, rel)]
                     for kind, rel in todo.items()}
        except Exception as e:
            log(f"download failed ({e}); will try again later")
            save_state(state)
            return finish(state, 1, f"download failed: {e}")
        log("installing " + ", ".join(rel["tag_name"] for rel in todo.values()))
        if apt("install", "-y", *[x for v in paths.values() for x in v]) == 0:
            for kind, rel in todo.items():
                state[kind] = rel["tag_name"]
                state["available"][kind] = None
                clean_cache(kind, paths[kind])
                log(f"installed {rel['tag_name']}")
        else:
            log("apt-get could not install the updates")
            code = 1
    save_state(state)

    if a.system:
        log("updating the rest of the system")
        if apt("update") != 0 or apt("-y", "upgrade") != 0:
            code = 1
    return finish(state, code)


def describe(state):
    """Human-readable --status."""
    phase = state.get("phase") or "idle"
    lines = [{"idle": "You're up to date." if not (state.get("available") or {}) or
              not any((state.get("available") or {}).values()) else "Updates are available.",
              "downloading": "Downloading updates...",
              "ready": "Updates are ready: restart to install.",
              "scheduled": "Updates will be installed at the next restart.",
              "installing": "Installing updates..."}.get(phase, phase)]
    for item in (state.get("pending") or {}).get("items", []):
        lines.append(f"  - {item.get('title')}")
    b = state.get("base") or {}
    if b.get("use_base"):
        lines.append(f"Debian: tested Portals base {b.get('snapshot') or '(not set)'}")
    else:
        lines.append("Debian: live mirrors (tested Portals base turned off)")
    if state.get("paused"):
        lines.append(f"Paused until {state['settings']['paused_until']}")
    if state.get("checked"):
        lines.append(f"Last checked: {state['checked']}")
    for h in (state.get("history") or [])[:5]:
        lines.append(f"{h.get('at')}  {h.get('status')}: {', '.join(h.get('items') or [])}"
                     + (f" - {h['message']}" if h.get("message") else ""))
    return "\n".join(lines)


if __name__ == "__main__":
    sys.exit(main())
