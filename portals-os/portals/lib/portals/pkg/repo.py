"""The Portals package repository: static files, a signed index, many mirrors.

Layout (one GitHub release per repository serial N, tag repo-N):

    repo-N/index.json        the package list (format below)
    repo-N/index.json.sig    raw Ed25519 signature of index.json (sign.py)
    repo-N/<name>_<ver>_<arch>.ppkg   only packages new in N; the index points
                             to older ones with relative URLs ("../repo-3/x.ppkg")

    {"format": 1, "origin": "portals-base", "serial": 7,
     "generated": "2026-12-12T00:00:00Z", "valid_until": "",   # optional expiry
     "packages": [{"name", "version", "arch", "summary", "depends", "provides",
                   "conflicts", "replaces_deb", "origin", "size", "sha256",
                   "file", "url"}]}

Sources (/etc/portals/pkg/sources.json, else the default) are tried in order:
    "github:OWNER/REPO"      newest repo-N release found with the GitHub API
    "https://host/path/"     a mirror: a copy of the release tree with latest/
                             holding the newest index (path/latest/index.json)
The index must verify with a trusted key and its serial may never go down
(a mirror cannot hand out an old index with known-bad packages).
Downloads resume (.part + HTTP Range) and move to the next source on failure;
every file is checked against the size and sha256 in the signed index.
"""
import datetime
import hashlib
import http.client
import json
import os
import re
import urllib.error
import urllib.parse
import urllib.request

from . import db as DB
from . import manifest as M
from . import sign

FORMAT = 1
DEFAULT_SOURCES = ["github:Shredder565/portals-os"]
SOURCES_FILE = "etc/portals/pkg/sources.json"
TAG_RE = re.compile(r"repo-(\d+)")
INDEX_KEYS = ("name", "version", "arch", "summary", "depends", "provides", "conflicts",
              "replaces_deb", "origin", "size", "sha256", "file", "url")
UA = "portals-pkg"


class RepoError(RuntimeError):
    pass


# ------------------------------------------------------------------ index ---
def make_index(entries, serial, generated, valid_until=""):
    pk = sorted((dict((k, e[k]) for k in INDEX_KEYS if k in e) for e in entries),
                key=lambda e: (e["name"], e["arch"]))
    doc = {"format": FORMAT, "origin": "portals-base", "serial": int(serial),
           "generated": generated, "valid_until": valid_until, "packages": pk}
    check_index(doc, check_expiry=False)
    return (json.dumps(doc, indent=1, sort_keys=True) + "\n").encode()


def entry_for(path, manifest_doc, url=None):
    """Index entry of a built .ppkg file."""
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    e = {k: manifest_doc.get(k) for k in INDEX_KEYS if k in manifest_doc}
    e.update(size=os.path.getsize(path), sha256=h.hexdigest(), file=os.path.basename(path),
             url=url or os.path.basename(path))
    return e


def check_index(doc, check_expiry=True):
    if not isinstance(doc, dict) or doc.get("format") != FORMAT:
        raise RepoError("unknown index format")
    if not isinstance(doc.get("serial"), int) or doc["serial"] < 0:
        raise RepoError("bad index serial")
    if not isinstance(doc.get("packages"), list):
        raise RepoError("index has no package list")
    seen = set()
    for e in doc["packages"]:
        stub = {"format": M.FORMAT, "files": []}
        stub.update({k: e.get(k) for k in ("name", "version", "arch", "summary", "depends",
                                          "provides", "conflicts", "replaces_deb", "origin")
                     if e.get(k) is not None})
        try:
            M.validate(stub)
        except M.ManifestError as ex:
            raise RepoError(f"bad index entry {e.get('name')!r}: {ex}") from None
        if not isinstance(e.get("size"), int) or not M.SHA_RE.fullmatch(e.get("sha256") or ""):
            raise RepoError(f"{e['name']}: bad size or sha256 in the index")
        url = e.get("url") or ""
        if not url or urllib.parse.urlsplit(url).scheme not in ("", "https", "http") \
                or not re.fullmatch(r"[A-Za-z0-9._+~-]+\.ppkg", e.get("file") or ""):
            raise RepoError(f"{e['name']}: bad file name or URL in the index")
        k = (e["name"], e["arch"])
        if k in seen:
            raise RepoError(f"{e['name']} is in the index twice")
        seen.add(k)
    vu = doc.get("valid_until") or ""
    if vu and check_expiry:
        try:
            until = datetime.datetime.fromisoformat(vu.replace("Z", "+00:00"))
        except ValueError:
            raise RepoError("bad valid_until in the index") from None
        if until.tzinfo is None:
            until = until.replace(tzinfo=datetime.timezone.utc)
        if until < datetime.datetime.now(datetime.timezone.utc):
            raise RepoError(f"the index expired on {vu} (a mirror serving an old copy?)")
    return doc


# ----------------------------------------------------------------- client ---
def _get(url, headers=None, timeout=60):
    req = urllib.request.Request(url, headers=dict({"User-Agent": UA}, **(headers or {})))
    return urllib.request.urlopen(req, timeout=timeout)


def github_base(spec, releases=None):
    """'github:OWNER/REPO' -> download URL folder of the newest repo-N release."""
    owner_repo = spec[len("github:"):]
    if releases is None:
        with _get(f"https://api.github.com/repos/{owner_repo}/releases?per_page=100",
                  {"Accept": "application/vnd.github+json"}) as r:
            releases = json.load(r)
    best = None
    for rel in releases or []:
        m = TAG_RE.fullmatch(rel.get("tag_name") or "")
        if not m or rel.get("draft"):
            continue
        names = {a.get("name") for a in rel.get("assets", [])}
        if {"index.json", "index.json.sig"} <= names and (best is None or int(m.group(1)) > best[0]):
            best = (int(m.group(1)), rel["tag_name"])
    if not best:
        raise RepoError(f"{owner_repo} has no repo-N release with a signed index yet")
    return f"https://github.com/{owner_repo}/releases/download/{best[1]}/"


class Client:
    def __init__(self, root="/", db=None, sources=None, keys=None, log=print, releases=None):
        self.root = root
        self.db = db or DB.Db(root)
        self.sources = sources or self._configured_sources()
        self.keys = keys if keys is not None else sign.trusted_keys(root)
        self.log = log
        self.releases = releases   # tests: fake GitHub release list

    def _configured_sources(self):
        try:
            with open(os.path.join(self.root, SOURCES_FILE)) as f:
                s = json.load(f).get("sources")
            if isinstance(s, list) and s and all(isinstance(x, str) for x in s):
                return s
        except (OSError, ValueError, AttributeError):
            pass
        return list(DEFAULT_SOURCES)

    def base_of(self, source):
        if source.startswith("github:"):
            return github_base(source, self.releases)
        base = source if source.endswith("/") else source + "/"
        return base

    # ------------------------------------------------------------ index ---
    def stored_serial(self):
        try:
            with open(os.path.join(self.db.repo_dir, "serial")) as f:
                return int(f.read().strip())
        except (OSError, ValueError):
            return -1

    def refresh(self):
        """Fetch, verify and store the newest index from the first source that works."""
        errors = []
        for src in self.sources:
            try:
                base = self.base_of(src)
                with _get(base + "index.json") as r:
                    data = r.read(64 << 20)
                with _get(base + "index.json.sig") as r:
                    sig = r.read(4096)
                sign.verify(data, sig, self.keys)
                doc = check_index(json.loads(data))
            except (OSError, ValueError, urllib.error.URLError, http.client.HTTPException,
                    RepoError, sign.SignatureError) as e:
                errors.append(f"{src}: {e}")
                self.log(f"warning: {src}: {e}")
                continue
            if doc["serial"] < self.stored_serial():
                errors.append(f"{src}: index serial {doc['serial']} is older than the one "
                              f"already seen ({self.stored_serial()})")
                continue
            DB.atomic_write(os.path.join(self.db.repo_dir, "index.json"), data)
            DB.atomic_write(os.path.join(self.db.repo_dir, "index.json.sig"), sig)
            DB.atomic_write(os.path.join(self.db.repo_dir, "base"), base + "\n")
            DB.atomic_write(os.path.join(self.db.repo_dir, "serial"), f"{doc['serial']}\n")
            return doc
        raise RepoError("no package source could be used: " + "; ".join(errors))

    def index(self):
        """The stored index, verified again (None before the first refresh)."""
        try:
            with open(os.path.join(self.db.repo_dir, "index.json"), "rb") as f:
                data = f.read()
            with open(os.path.join(self.db.repo_dir, "index.json.sig"), "rb") as f:
                sig = f.read()
        except OSError:
            return None
        sign.verify(data, sig, self.keys)
        return check_index(json.loads(data))

    def stored_base(self):
        try:
            with open(os.path.join(self.db.repo_dir, "base")) as f:
                return f.read().strip()
        except OSError:
            return ""

    # --------------------------------------------------------- download ---
    def urls(self, entry):
        bases = []
        stored = self.stored_base()
        if stored:
            bases.append(stored)
        for src in self.sources:
            try:
                b = self.base_of(src)
            except (OSError, RepoError, ValueError, urllib.error.URLError):
                continue
            if b not in bases:
                bases.append(b)
        return [urllib.parse.urljoin(b + "index.json", entry["url"]) for b in bases]

    def fetch(self, entry, cache=None):
        """Path of the verified .ppkg for ENTRY (downloaded or already cached)."""
        cache = cache or self.db.cache
        os.makedirs(cache, exist_ok=True)
        dest = os.path.join(cache, entry["file"])
        if os.path.exists(dest) and self._ok(dest, entry):
            return dest
        errors = []
        for url in self.urls(entry):
            try:
                self._download(url, dest + ".part", entry["size"])
            except (OSError, urllib.error.URLError, http.client.HTTPException, RepoError) as e:
                errors.append(f"{url}: {e}")
                self.log(f"warning: {url}: {e}; trying the next source")
                continue
            if self._ok(dest + ".part", entry):
                os.replace(dest + ".part", dest)
                return dest
            os.unlink(dest + ".part")   # wrong bytes: start over from the next source
            errors.append(f"{url}: checksum mismatch")
        raise RepoError(f"could not download {entry['file']}: " + "; ".join(errors))

    @staticmethod
    def _ok(path, entry):
        if os.path.getsize(path) != entry["size"]:
            return False
        h = hashlib.sha256()
        with open(path, "rb") as f:
            for b in iter(lambda: f.read(1 << 20), b""):
                h.update(b)
        return h.hexdigest() == entry["sha256"]

    @staticmethod
    def _download(url, part, size):
        have = os.path.getsize(part) if os.path.exists(part) else 0
        if have > size:
            os.unlink(part)
            have = 0
        if have == size:
            return
        headers = {"Range": f"bytes={have}-"} if have else {}
        try:
            r = _get(url, headers)
        except urllib.error.HTTPError as e:
            if e.code == 416 and have:
                os.unlink(part)   # server does not like our range: start again
                r = _get(url)
                have = 0
            else:
                raise
        with r:
            status = getattr(r, "status", 200)
            mode = "ab" if (have and status == 206) else "wb"
            with open(part, mode) as f:
                while True:
                    b = r.read(1 << 16)
                    if not b:
                        break
                    f.write(b)
                    if f.tell() > size:
                        raise RepoError("server sent more than the index says")
                if f.tell() < size:
                    raise RepoError(f"connection closed after {f.tell()} of {size} bytes "
                                    "(the next try resumes)")
