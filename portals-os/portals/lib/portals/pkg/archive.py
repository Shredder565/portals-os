"""The .ppkg file: a tar.xz archive.

    .ppkg/manifest.json     always the first member (manifest.py)
    usr/...                 the files, in path order, owner root:root,
    etc/...                 mtime = SOURCE_DATE_EPOCH

xz, not zstd: Python's standard library has lzma but no zstd before 3.14
(Debian 13 has 3.13), and the package manager must work with python3 alone.
A plain `tar -xJf x.ppkg` unpacks it. Built the same way twice from the same
tree, the bytes are identical (sorted members, fixed owners and times, the
GNU tar format, no compression timestamps).
"""
import hashlib
import io
import os
import stat
import tarfile

from . import manifest as M

MANIFEST_NAME = ".ppkg/manifest.json"
MAX_MANIFEST = 16 << 20
CHUNK = 1 << 20


class ArchiveError(ValueError):
    pass


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(CHUNK), b""):
            h.update(b)
    return h.hexdigest()


def scan_tree(destdir):
    """Manifest file entries for everything under DESTDIR (sorted)."""
    entries = []
    for top, dirs, files in os.walk(destdir):
        dirs.sort()
        for name in sorted(dirs + files):
            full = os.path.join(top, name)
            rel = os.path.relpath(full, destdir).replace(os.sep, "/")
            st = os.lstat(full)
            if stat.S_ISLNK(st.st_mode):
                entries.append({"path": rel, "type": "link", "target": os.readlink(full)})
            elif stat.S_ISDIR(st.st_mode):
                entries.append({"path": rel, "type": "dir", "mode": "%04o" % (st.st_mode & 0o7777)})
            elif stat.S_ISREG(st.st_mode):
                entries.append({"path": rel, "type": "file", "mode": "%04o" % (st.st_mode & 0o7777),
                                "size": st.st_size, "sha256": sha256_file(full)})
            else:
                raise ArchiveError(f"{rel}: device files, sockets and pipes cannot be packaged")
    # os.walk lists dirs before descending; dedupe in case of symlinked dirs
    seen, out = set(), []
    for e in sorted(entries, key=lambda e: e["path"]):
        if e["path"] not in seen:
            seen.add(e["path"])
            out.append(e)
    return out


def _info(name, mtime, mode, kind, size=0, target=""):
    ti = tarfile.TarInfo(name)
    ti.mtime = mtime
    ti.uid = ti.gid = 0
    ti.uname = ti.gname = "root"
    ti.mode = mode
    ti.type = kind
    ti.size = size
    ti.linkname = target
    return ti


def write(destdir, doc, out_path, mtime=0):
    """Write OUT_PATH from DESTDIR and the (complete, validated) manifest DOC."""
    doc = M.validate(doc)
    data = M.dumps(doc).encode()
    tmp = out_path + ".tmp"
    with open(tmp, "wb") as raw:
        with tarfile.open(fileobj=raw, mode="w:xz", format=tarfile.GNU_FORMAT, preset=6) as tar:
            tar.addfile(_info(MANIFEST_NAME, mtime, 0o644, tarfile.REGTYPE, len(data)), io.BytesIO(data))
            for e in doc["files"]:
                src = os.path.join(destdir, e["path"])
                if e["type"] == "dir":
                    tar.addfile(_info(e["path"], mtime, int(e["mode"], 8), tarfile.DIRTYPE))
                elif e["type"] == "link":
                    tar.addfile(_info(e["path"], mtime, 0o777, tarfile.SYMTYPE, target=e["target"]))
                else:
                    with open(src, "rb") as f:
                        tar.addfile(_info(e["path"], mtime, int(e["mode"], 8), tarfile.REGTYPE,
                                          e["size"]), f)
    os.replace(tmp, out_path)
    return out_path


class Archive:
    """Read a .ppkg: the manifest first, then stream the members."""

    def __init__(self, path):
        self.path = path
        self._manifest = None

    def manifest(self):
        if self._manifest is None:
            try:
                with tarfile.open(self.path, mode="r:xz") as tar:
                    first = tar.next()
                    if first is None or first.name != MANIFEST_NAME or not first.isreg() \
                            or first.size > MAX_MANIFEST:
                        raise ArchiveError(f"{self.path}: not a .ppkg (no {MANIFEST_NAME} first)")
                    self._manifest = M.loads(tar.extractfile(first).read())
            except (tarfile.TarError, EOFError, OSError) as e:
                if isinstance(e, FileNotFoundError):
                    raise
                raise ArchiveError(f"{self.path}: damaged package ({e})") from None
        return self._manifest

    def members(self):
        """Yield (entry, tarinfo, fileobj-or-None) for every payload member,
        checked against the manifest (type, link target). The caller checks
        file contents against entry['sha256'] while copying."""
        doc = self.manifest()
        want = {e["path"]: e for e in doc["files"]}
        seen = set()
        try:
            with tarfile.open(self.path, mode="r:xz") as tar:
                for i, ti in enumerate(tar):
                    if i == 0:
                        if ti.name != MANIFEST_NAME:
                            raise ArchiveError(f"{self.path}: not a .ppkg")
                        continue
                    e = want.get(ti.name)
                    if e is None or ti.name in seen:
                        raise ArchiveError(f"{self.path}: member {ti.name!r} is not in the manifest")
                    seen.add(ti.name)
                    if e["type"] == "file" and ti.isreg() and ti.size == e["size"]:
                        yield e, ti, tar.extractfile(ti)
                    elif e["type"] == "dir" and ti.isdir():
                        yield e, ti, None
                    elif e["type"] == "link" and ti.issym() and ti.linkname == e["target"]:
                        yield e, ti, None
                    else:
                        raise ArchiveError(f"{self.path}: member {ti.name!r} does not match the manifest")
        except (tarfile.TarError, EOFError) as e:
            raise ArchiveError(f"{self.path}: damaged package ({e})") from None
        missing = set(want) - seen
        if missing:
            raise ArchiveError(f"{self.path}: missing members: {', '.join(sorted(missing)[:5])}")
