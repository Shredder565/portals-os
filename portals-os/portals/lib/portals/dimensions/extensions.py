"""Extensions: the part of Manifest V3 that Dimensions supports.

QtWebEngine (6.8 in Debian 13) has no WebExtension API, so Dimensions reads
manifest.json itself and injects content scripts with QWebEngineScript:

  content_scripts[].matches / exclude_matches     match patterns, checked
  content_scripts[].include_globs / exclude_globs  against each frame's URL
  content_scripts[].css / js                      injected in order
  content_scripts[].run_at                        document_start / _end / _idle
  content_scripts[].all_frames                    sub-frames too
  content_scripts[].world                         "ISOLATED" (default) / "MAIN"
  host_permissions                                fetch() from a content script
                                                  to these hosts goes through
                                                  Dimensions (no CORS / CSP)

Not supported (the extension still loads; those parts do nothing):
background service workers and pages, action / browser_action pop-ups,
options pages, the chrome.* / browser.* APIs (storage, runtime messaging,
tabs, webRequest, declarativeNetRequest, ...), web_accessible_resources,
match_about_blank / match_origin_as_fallback, __MSG_*__ localisation,
XMLHttpRequest through host_permissions (fetch only). All extensions share
one isolated world (Chrome gives each its own).

This module has no Qt; dimensions.engine turns ContentScript objects into
QWebEngineScripts.
"""
import json
import os
import re

RUN_AT = ("document_start", "document_end", "document_idle")
GUARD_MESSAGE = "dimensions: content script not for this page"


# ----------------------------------------------------------- match patterns ---

def _esc(s):
    """Escape for a regex that both Python re and JavaScript accept."""
    return "".join("\\" + c if c in ".^$*+?{}[]\\|()/-" else c for c in s)


def pattern_regex(pattern):
    """Chrome match pattern -> regex source over a URL without its #fragment
    (scheme://host[:port]/path?query), or None when the pattern is invalid."""
    if pattern == "<all_urls>":
        return r"^(?:https?|file)://.*$"
    m = re.match(r"^(\*|https?|wss?|file|ftp|urn)://([^/]*)(/.*)$", pattern)
    if not m:
        return None
    scheme, host, path = m.groups()
    out = ["^"]
    out.append("https?" if scheme == "*" else _esc(scheme))
    out.append("://")
    if scheme == "file":
        if host not in ("", "localhost"):
            return None
        out.append("(?:localhost)?")
    else:
        port = None
        if ":" in host and not host.endswith("]"):
            host, port = host.rsplit(":", 1)
            if port != "*" and not port.isdigit():
                return None
        if not host:
            return None
        if host == "*":
            out.append(r"[^/:?#]+")
        elif host.startswith("*."):
            rest = host[2:]
            if not rest or "*" in rest:
                return None
            out.append(r"(?:[^/:?#]+\.)?" + _esc(rest.lower()))
        else:
            if "*" in host:
                return None
            out.append(_esc(host.lower()))
        if port is None or port == "*":
            out.append(r"(?::[0-9]+)?")
        else:
            out.append(":" + port if port not in ("80", "443") else "(?::" + port + ")?")
    out.append("".join(".*" if c == "*" else _esc(c) for c in path))
    out.append("$")
    return "".join(out)


def glob_regex(glob):
    """include_globs / exclude_globs: * any run, ? one character, whole URL."""
    return "^" + "".join(".*" if c == "*" else "." if c == "?" else _esc(c) for c in glob) + "$"


def strip_fragment(url):
    return url.split("#", 1)[0]


def url_matches(url, matches, exclude_matches=(), include_globs=(), exclude_globs=()):
    """Python twin of the guard each injected content script runs."""
    u = strip_fragment(url)
    rx = [r for r in (pattern_regex(p) for p in matches) if r]
    if not any(re.search(r, u) for r in rx):
        return False
    for p in exclude_matches:
        r = pattern_regex(p)
        if r and re.search(r, u):
            return False
    if include_globs and not any(re.search(glob_regex(g), url) for g in include_globs):
        return False
    if any(re.search(glob_regex(g), url) for g in exclude_globs):
        return False
    return True


# ---------------------------------------------------------------- manifest ---

class ContentScript:
    def __init__(self, ext, index, entry):
        self.ext = ext
        self.index = index
        self.matches = [p for p in entry.get("matches") or [] if isinstance(p, str)]
        self.exclude_matches = [p for p in entry.get("exclude_matches") or [] if isinstance(p, str)]
        self.include_globs = [p for p in entry.get("include_globs") or [] if isinstance(p, str)]
        self.exclude_globs = [p for p in entry.get("exclude_globs") or [] if isinstance(p, str)]
        self.css = [p for p in entry.get("css") or [] if isinstance(p, str)]
        self.js = [p for p in entry.get("js") or [] if isinstance(p, str)]
        run_at = entry.get("run_at") or "document_idle"
        self.run_at = run_at if run_at in RUN_AT else "document_idle"
        self.all_frames = bool(entry.get("all_frames", False))
        self.world = "MAIN" if str(entry.get("world", "")).upper() == "MAIN" else "ISOLATED"

    def matches_url(self, url):
        return url_matches(url, self.matches, self.exclude_matches,
                           self.include_globs, self.exclude_globs)

    def guard_js(self):
        """A statement that stops the script unless this frame's URL matches.
        A top-level throw (rather than a wrapper function) keeps the script's
        own top-level declarations global, as in Chrome."""
        inc = [r for r in (pattern_regex(p) for p in self.matches) if r]
        exc = [r for r in (pattern_regex(p) for p in self.exclude_matches) if r]
        ig = [glob_regex(g) for g in self.include_globs]
        eg = [glob_regex(g) for g in self.exclude_globs]

        def arr(rs):
            return "[" + ",".join("new RegExp(%s)" % json.dumps(r) for r in rs) + "]"
        return ("if(!(function(h){var u=h.split('#')[0],t=function(a,s){return a.some(function(r){return r.test(s)})};"
                "return t(%s,u)&&!t(%s,u)&&(%s||t(%s,h))&&!t(%s,h)})(location.href))throw %s;\n"
                % (arr(inc), arr(exc), "true" if not ig else "false", arr(ig), arr(eg),
                   json.dumps(GUARD_MESSAGE)))


def _read_text(path):
    with open(path, encoding="utf-8-sig") as f:
        return f.read()


def _inside(root, rel):
    p = os.path.realpath(os.path.join(root, rel))
    r = os.path.realpath(root)
    return p if (p == r or p.startswith(r + os.sep)) else None


class Extension:
    def __init__(self, path, manifest):
        self.path = path
        self.id = os.path.basename(os.path.normpath(path))
        self.manifest = manifest
        self.name = str(manifest.get("name") or self.id)
        self.version = str(manifest.get("version") or "")
        self.description = str(manifest.get("description") or "")
        self.manifest_version = manifest.get("manifest_version")
        hp = list(manifest.get("host_permissions") or [])
        if self.manifest_version == 2:   # MV2 put host permissions into "permissions"
            hp += [p for p in manifest.get("permissions") or [] if isinstance(p, str) and "://" in p]
        self.host_permissions = [p for p in hp if isinstance(p, str) and pattern_regex(p)]
        self.content_scripts = [ContentScript(self, i, e)
                                for i, e in enumerate(manifest.get("content_scripts") or [])
                                if isinstance(e, dict)]
        self.unsupported = [k for k in ("background", "action", "browser_action", "page_action",
                                        "options_page", "options_ui", "declarative_net_request",
                                        "web_accessible_resources", "chrome_url_overrides")
                            if k in manifest]

    def file_text(self, rel):
        p = _inside(self.path, rel)
        if p is None:
            raise OSError(f"{rel}: outside the extension folder")
        return _read_text(p)

    def __repr__(self):
        return f"Extension({self.id!r}, {self.name!r})"


def load(path):
    """Extension in folder path, or None (no or broken manifest.json)."""
    try:
        manifest = json.loads(_read_text(os.path.join(path, "manifest.json")))
    except (OSError, ValueError):
        return None
    if not isinstance(manifest, dict):
        return None
    return Extension(path, manifest)


def discover(roots, disabled=()):
    """Every <root>/<name>/manifest.json; a folder in a later root replaces
    one of the same name in an earlier root (user folder over system)."""
    found = {}
    for root in roots:
        try:
            names = sorted(os.listdir(root))
        except OSError:
            continue
        for name in names:
            d = os.path.join(root, name)
            if not os.path.isfile(os.path.join(d, "manifest.json")):
                continue
            ext = load(d)
            if ext is not None:
                found[name] = ext
    return [e for n, e in sorted(found.items()) if n not in set(disabled)]


def host_allowed(extensions, url):
    """May a content script fetch url through Dimensions (host_permissions)?"""
    u = strip_fragment(url)
    if not u.lower().startswith(("https://", "http://")):
        return False
    for ext in extensions:
        for p in ext.host_permissions:
            r = pattern_regex(p)
            if r and re.search(r, u):
                return True
    return False
