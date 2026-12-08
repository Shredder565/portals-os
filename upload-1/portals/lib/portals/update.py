"""portals update: keep Portals and its Windows app runtime up to date.

Both are published as GitHub releases of Shredder565/portals-os:
  portals-N   Portals itself      (asset portals_<version>_all.deb)
  runtime-N   the Windows runtime (assets portals-runtime-*.deb)

This finds the newest of each, downloads the packages, checks them against the
checksums GitHub records, and installs them with apt. It runs a minute after
boot and then daily from portals-update.timer; also by hand:

    portals update --check          say whether updates exist (no root needed)
    portals update --check --json   the same, as JSON (used by Portals Settings)
    sudo portals update             install the updates
    sudo portals update --system    ... and then update the rest of the system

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
TAG_RE = {"portals": re.compile(r"portals-(\d+)"), "runtime": re.compile(r"runtime-(\d+)")}
ASSET_RE = {"portals": re.compile(r"portals_[^_/]+_all\.deb"),
            "runtime": re.compile(r"portals-runtime-[^/]*\.deb")}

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
    out = {"checked": state.get("checked", ""),
           "portals": state.get("portals") or "",
           "runtime": state.get("runtime") or "",
           "available": {"portals": None, "runtime": None}}
    avail = state.get("available")
    if isinstance(avail, dict):
        out["available"].update({k: avail.get(k) for k in KINDS})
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


def download(kind, asset):
    cache = os.path.join(CACHE, kind)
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


def clean_cache(kind, keep):
    cache = os.path.join(CACHE, kind)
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
    for kind in KINDS:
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


def main(argv=None):
    global quiet
    p = argparse.ArgumentParser(prog="portals update", description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--check", action="store_true", help="only say whether updates exist")
    p.add_argument("--json", action="store_true", help="print the result as JSON")
    p.add_argument("--system", action="store_true",
                   help="afterwards also run apt-get update and apt-get upgrade")
    p.add_argument("--force", action="store_true", help="install even in the live session")
    a = p.parse_args(sys.argv[1:] if argv is None else argv)
    quiet = a.json

    def finish(state, code=0, error=None):
        if a.json:
            out = dict(state)
            if error:
                out["error"] = error
            print(json.dumps(out, indent=2))
        return code

    state = load_state()
    if not a.check and not is_root():
        msg = "installing updates needs administrator rights: run  sudo portals update"
        if a.json:
            return finish(state, 1, msg)
        print(f"portals update: {msg}", file=sys.stderr)
        return 1
    live = is_live() and not a.force
    if live and not a.check:
        log("live session: skipped (install Portals first, or use --force)")
        return finish(state)

    try:
        releases = fetch_releases()
        if not isinstance(releases, list):
            raise ValueError("unexpected answer from GitHub")
    except Exception as e:  # offline, rate limited, repo unreachable
        log(f"could not reach GitHub ({e}); will try again later")
        return finish(state, 0, f"could not reach GitHub: {e}")

    todo = check(state, releases)
    for kind in KINDS:
        if state["available"][kind]:
            log(f"{kind}: update available: {state['available'][kind]} "
                f"(installed: {state[kind] or 'none'})")
        elif state[kind]:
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


if __name__ == "__main__":
    sys.exit(main())
