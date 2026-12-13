"""The package manifest (.ppkg/manifest.json): what a package is and holds.

    {
      "format": 1,
      "name": "less", "version": "668-1", "arch": "amd64",
      "summary": "...", "license": "...", "homepage": "...", "origin": "portals",
      "depends":   ["deb:libc6 (>= 2.34)", "portals-base-files", "a | deb:b"],
      "provides":  ["pager"],
      "conflicts": ["more-pager (<< 2)"],
      "replaces_deb": ["portals"],       # dpkg packages this one takes over
      "config":    ["etc/x.conf"],      # kept when changed by the user
      "files": [
        {"path": "usr/bin/less", "type": "file", "mode": "0755", "size": 1, "sha256": "..."},
        {"path": "usr/share/doc/less", "type": "dir", "mode": "0755"},
        {"path": "usr/bin/more", "type": "link", "target": "less"}
      ],
      "actions": [{"type": "trigger", "name": "ldconfig"}, ...],   # see actions.py
      "build": {"recipe": "less", "source_sha256": "...", "source_date_epoch": 0}
    }

Dependencies on Debian packages carry the "deb:" prefix: while Debian still
provides most of the system, ppkg packages depend on it explicitly.
"""
import json
import posixpath
import re

from . import actions, version

FORMAT = 1
NAME_RE = re.compile(r"[a-z0-9][a-z0-9+.-]{0,62}")
ARCHES = ("amd64", "all")
SHA_RE = re.compile(r"[0-9a-f]{64}")
# Where packages may put files. Never into dpkg's or our own database.
ALLOWED_TOP = ("usr/", "etc/", "opt/", "var/lib/", "var/cache/")
FORBIDDEN = ("var/lib/dpkg/", "var/lib/portals/pkg/", "var/lib/apt/", "usr/local/")
REL_RE = re.compile(r"\s*([a-z0-9][a-z0-9+.:-]*)\s*(?:\(\s*(<<|<=|=|>=|>>)\s*([^\s)]+)\s*\))?\s*")


class ManifestError(ValueError):
    pass


def parse_relation(text):
    """'deb:libc6 (>= 2.34)' -> ('deb', 'libc6', '>=', '2.34'); one alternative."""
    m = REL_RE.fullmatch(text or "")
    if not m:
        raise ManifestError(f"bad relation: {text!r}")
    name, op, ver = m.groups()
    ns = "ppkg"
    if name.startswith("deb:"):
        ns, name = "deb", name[4:]
    if ":" in name or not NAME_RE.fullmatch(name):
        raise ManifestError(f"bad package name in relation: {text!r}")
    if ver is not None and not version.valid(ver):
        raise ManifestError(f"bad version in relation: {text!r}")
    return ns, name, op, ver


def parse_depends(text):
    """'a (>= 1) | deb:b' -> [alternatives...]"""
    return [parse_relation(alt) for alt in text.split("|")]


def norm_path(p):
    """Relative, normalised, inside the allowed trees; raises ManifestError."""
    if not isinstance(p, str) or not p or p.startswith("/") or "\0" in p or "\n" in p:
        raise ManifestError(f"bad path: {p!r}")
    n = posixpath.normpath(p)
    if n != p or n.startswith("..") or "/../" in f"/{n}/":
        raise ManifestError(f"path not normalised: {p!r}")
    if n.endswith((".ppkg-new", ".ppkg-old")) or "/.ppkg-" in "/" + n:
        raise ManifestError(f"reserved file name: {p!r}")
    probe = n + "/"
    if not probe.startswith(ALLOWED_TOP) or probe.startswith(FORBIDDEN):
        raise ManifestError(f"path outside the allowed trees ({', '.join(ALLOWED_TOP)}): {p!r}")
    return n


def _mode(m, default):
    if m is None:
        return default
    if not isinstance(m, str) or not re.fullmatch(r"0?[0-7]{3,4}", m):
        raise ManifestError(f"bad mode {m!r}")
    v = int(m, 8)
    if v & 0o7000 and v & 0o2:
        raise ManifestError(f"set-id file writable by everyone: {m}")
    return v


def validate(doc):
    """Check a manifest dict; returns a normalised copy or raises ManifestError."""
    if not isinstance(doc, dict):
        raise ManifestError("manifest is not an object")
    if doc.get("format") != FORMAT:
        raise ManifestError(f"unknown manifest format {doc.get('format')!r}")
    name = doc.get("name")
    if not isinstance(name, str) or not NAME_RE.fullmatch(name):
        raise ManifestError(f"bad package name {name!r}")
    if not version.valid(doc.get("version")):
        raise ManifestError(f"bad version {doc.get('version')!r}")
    if doc.get("arch") not in ARCHES:
        raise ManifestError(f"bad arch {doc.get('arch')!r} (one of {', '.join(ARCHES)})")
    out = {"format": FORMAT, "name": name, "version": doc["version"], "arch": doc["arch"]}
    for k in ("summary", "license", "homepage", "origin"):
        v = doc.get(k, "")
        if not isinstance(v, str):
            raise ManifestError(f"{k} must be text")
        out[k] = v
    for k in ("depends", "provides", "conflicts", "replaces_deb", "config"):
        v = doc.get(k, [])
        if not isinstance(v, list) or not all(isinstance(x, str) for x in v):
            raise ManifestError(f"{k} must be a list of strings")
        out[k] = list(v)
    for d in out["depends"]:
        parse_depends(d)
    for c in out["conflicts"]:
        parse_relation(c)
    for p in out["provides"]:
        ns, _n, op, _v = parse_relation(p)
        if ns != "ppkg" or op not in (None, "="):
            raise ManifestError(f"provides must be 'name' or 'name (= version)': {p!r}")
    for r in out["replaces_deb"]:
        if not NAME_RE.fullmatch(r):
            raise ManifestError(f"bad replaces_deb entry {r!r}")

    files, seen = [], set()
    for f in doc.get("files", []):
        if not isinstance(f, dict):
            raise ManifestError("file entry is not an object")
        path = norm_path(f.get("path"))
        if path in seen:
            raise ManifestError(f"duplicate path {path}")
        seen.add(path)
        t = f.get("type")
        if t == "file":
            if not SHA_RE.fullmatch(f.get("sha256") or ""):
                raise ManifestError(f"{path}: bad sha256")
            size = f.get("size")
            if not isinstance(size, int) or size < 0:
                raise ManifestError(f"{path}: bad size")
            files.append({"path": path, "type": t, "mode": "%04o" % _mode(f.get("mode"), 0o644),
                          "size": size, "sha256": f["sha256"]})
        elif t == "dir":
            files.append({"path": path, "type": t, "mode": "%04o" % _mode(f.get("mode"), 0o755)})
        elif t == "link":
            target = f.get("target")
            if not isinstance(target, str) or not target or "\0" in target:
                raise ManifestError(f"{path}: bad link target")
            files.append({"path": path, "type": t, "target": target})
        else:
            raise ManifestError(f"{path}: unknown type {t!r}")
    # every parent of a file must be listed as dir or be a top-level tree
    dirs = {f["path"] for f in files if f["type"] == "dir"}
    for f in files:
        parent = posixpath.dirname(f["path"])
        while parent and (parent + "/") not in ALLOWED_TOP and parent not in ("var",):
            if parent not in dirs and parent not in seen:
                raise ManifestError(f"{f['path']}: parent folder {parent} is not listed")
            if parent in seen and parent not in dirs:
                raise ManifestError(f"{f['path']}: parent {parent} is not a folder")
            parent = posixpath.dirname(parent)
    out["files"] = sorted(files, key=lambda f: f["path"])
    for c in out["config"]:
        n = norm_path(c)
        if not n.startswith("etc/"):
            raise ManifestError(f"config files must be under etc/: {c}")
        if not any(f["path"] == n and f["type"] == "file" for f in files):
            raise ManifestError(f"config file {c} is not a file of the package")
    acts = doc.get("actions", [])
    if not isinstance(acts, list):
        raise ManifestError("actions must be a list")
    try:
        out["actions"] = [actions.validate(a, out) for a in acts]
    except actions.ActionError as e:
        raise ManifestError(str(e)) from None
    b = doc.get("build", {})
    if not isinstance(b, dict):
        raise ManifestError("build must be an object")
    out["build"] = b
    return out


def loads(data):
    try:
        doc = json.loads(data)
    except ValueError as e:
        raise ManifestError(f"manifest is not JSON: {e}") from None
    return validate(doc)


def dumps(doc):
    """Canonical JSON (sorted keys, no spaces that vary): byte-identical rebuilds."""
    return json.dumps(doc, sort_keys=True, indent=1, ensure_ascii=False) + "\n"


def file_name(doc):
    """Release-asset-safe file name: name_version_arch.ppkg (GitHub renames ~ + :)."""
    safe = re.sub(r"[^A-Za-z0-9._-]", ".", doc["version"])
    return f"{doc['name']}_{safe}_{doc['arch']}.ppkg"
