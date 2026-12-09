"""The Portals base: Debian trixie frozen at a tested snapshot.debian.org timestamp.

The package ships the timestamp the ISO was tested with in
/usr/share/portals/base-snapshot. The pin in use is kept in
/var/lib/portals/base-snapshot and only ever moves forward, and only to a
timestamp that Portals' release channel has published as tested:

    GitHub release  base-N   (N grows by one per tested base)
    asset           base.json
        {"snapshot": "20261201T000000Z",   # snapshot.debian.org timestamp
         "min_portals": "0.3.0",           # oldest Portals package that may use it
         "notes": "optional text"}

CI publishes base-N after the ISO built from that snapshot passed its tests.
Opting out ("use_base": false) switches apt to the live Debian mirrors.
"""
import json
import os
import re

SNAP_RE = re.compile(r"\d{8}T\d{6}Z")
TAG_RE = re.compile(r"base-(\d+)")
MANIFEST = "base.json"
SOURCES_NAME = "portals-base.sources"
KEYRING = "/usr/share/keyrings/debian-archive-keyring.gpg"
COMPONENTS = "main contrib non-free non-free-firmware"
SUITES = "trixie trixie-updates trixie-backports"   # the kernel comes from backports
SECURITY_SUITES = "trixie-security"
SNAPSHOT_URL = "https://snapshot.debian.org/archive"
LIVE_URL = "https://deb.debian.org/debian"
LIVE_SECURITY_URL = "https://security.debian.org/debian-security"
HEADER = "# Managed by `portals update` (Settings > Updates). Local changes are overwritten.\n"


def valid_snapshot(text):
    return bool(SNAP_RE.fullmatch(text or ""))


def pretty(snapshot):
    """20261201T000000Z -> 2026-12-01"""
    return f"{snapshot[:4]}-{snapshot[4:6]}-{snapshot[6:8]}" if valid_snapshot(snapshot) else ""


def version_key(v):
    """Rough Debian-ish version order, enough for Portals' own x.y.z versions."""
    return tuple(int(x) for x in re.findall(r"\d+", v or ""))


def read_pin(pin_path, default_path):
    """The timestamp apt uses now: the moved-forward pin, else the one shipped."""
    for path in (pin_path, default_path):
        try:
            with open(path) as f:
                text = f.read().strip()
        except OSError:
            continue
        if valid_snapshot(text):
            return text
    return ""


def write_pin(pin_path, snapshot):
    assert valid_snapshot(snapshot), snapshot
    os.makedirs(os.path.dirname(pin_path), exist_ok=True)
    tmp = pin_path + ".tmp"
    with open(tmp, "w") as f:
        f.write(snapshot + "\n")
    os.chmod(tmp, 0o644)
    os.replace(tmp, pin_path)


def manifest_releases(releases):
    """base-N releases that carry base.json, newest (highest N) first."""
    out = []
    for r in releases or []:
        m = TAG_RE.fullmatch(r.get("tag_name") or "")
        if not m or r.get("draft") or r.get("prerelease"):
            continue
        asset = next((a for a in r.get("assets", []) if a.get("name") == MANIFEST), None)
        if asset:
            out.append((int(m.group(1)), r["tag_name"], asset))
    out.sort(key=lambda x: x[0], reverse=True)
    return out


def parse_manifest(data):
    """A checked manifest dict, or None when it is not a usable manifest."""
    try:
        doc = json.loads(data) if isinstance(data, (bytes, str)) else data
    except ValueError:
        return None
    if not isinstance(doc, dict) or not valid_snapshot(doc.get("snapshot")):
        return None
    mp = doc.get("min_portals") or ""
    if not isinstance(mp, str):
        return None
    return {"snapshot": doc["snapshot"], "min_portals": mp, "notes": str(doc.get("notes") or "")}


def choose(current, releases, fetch, portals_version, blocked="", limit=5):
    """The newest published, usable base newer than `current`, or None.

    fetch(asset) -> bytes of base.json. Manifests that are malformed, older than
    the current pin, blocked (a rollback undid them), or that need a newer Portals
    than `portals_version` are skipped; the pin never moves backwards."""
    for _n, tag, asset in manifest_releases(releases)[:limit]:
        try:
            man = parse_manifest(fetch(asset))
        except Exception:  # noqa: BLE001 - unreachable asset: try an older one
            man = None
        if not man:
            continue
        if current and man["snapshot"] <= current:
            return None  # newest usable is not newer: nothing to do
        if blocked and man["snapshot"] <= blocked:
            continue
        if man["min_portals"] and version_key(portals_version) < version_key(man["min_portals"]):
            continue
        return dict(man, tag=tag)
    return None


def render_sources(snapshot=None):
    """deb822 text for /etc/apt/sources.list.d/portals-base.sources.

    snapshot=None (opted out): the live Debian mirrors."""
    def stanza(uri, suites, extra=""):
        return (f"Types: deb\nURIs: {uri}\nSuites: {suites}\nComponents: {COMPONENTS}\n"
                f"Signed-By: {KEYRING}\n{extra}")
    if snapshot:
        assert valid_snapshot(snapshot), snapshot
        return (HEADER + f"# Portals base: Debian as it was at {snapshot} (tested by Portals).\n"
                + stanza(f"{SNAPSHOT_URL}/debian/{snapshot}/", SUITES, "Check-Valid-Until: no\n")
                + "\n"
                + stanza(f"{SNAPSHOT_URL}/debian-security/{snapshot}/", SECURITY_SUITES,
                         "Check-Valid-Until: no\n"))
    return (HEADER + "# Live Debian mirrors (the tested Portals base is turned off).\n"
            + stanza(LIVE_URL + "/", SUITES) + "\n" + stanza(LIVE_SECURITY_URL + "/", SECURITY_SUITES))


DEBIAN_HOSTS = re.compile(r"(deb|security|ftp\.[a-z]+|httpredir)\.debian\.org|snapshot\.debian\.org")


def write_sources(sources_dir, sources_list, snapshot):
    """Install our sources file and switch off the stock Debian entries that
    would otherwise pull packages newer than the pin. Third-party sources are
    left alone. Returns the path written."""
    os.makedirs(sources_dir, exist_ok=True)
    path = os.path.join(sources_dir, SOURCES_NAME)
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        f.write(render_sources(snapshot))
    os.chmod(tmp, 0o644)
    os.replace(tmp, path)
    stock = os.path.join(sources_dir, "debian.sources")
    if os.path.exists(stock):
        os.replace(stock, stock + ".portals-disabled")
    try:
        with open(sources_list) as f:
            lines = f.readlines()
    except OSError:
        lines = []
    changed = False
    for i, line in enumerate(lines):
        s = line.strip()
        if s.startswith(("deb ", "deb-src ")) and DEBIAN_HOSTS.search(s):
            lines[i] = "# disabled by portals update: " + line
            changed = True
    if changed:
        with open(sources_list, "w") as f:
            f.writelines(lines)
    return path
