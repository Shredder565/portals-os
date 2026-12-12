"""ZIP and tar archives in Portals Files, like Windows Explorer: "Compress to
ZIP file" and "Extract all". Pure Python (zipfile, tarfile): no archive
program needed.

ArchiveOperation has the FileOperation interface (run() in a worker thread,
progress(done, total, name) in bytes, cancel(), errors, created), so the
Files job dialogs drive it the same way.
"""
import os
import tarfile
import threading
import time
import zipfile

TAR_SUFFIXES = (".tar", ".tar.gz", ".tgz", ".tar.xz", ".txz", ".tar.bz2", ".tbz2", ".tar.zst")
ZIP_SUFFIXES = (".zip",)


def archive_kind(path):
    """'zip', 'tar' or None, by name (and for .zip also by content)."""
    low = path.lower()
    if low.endswith(ZIP_SUFFIXES):
        return "zip"
    if low.endswith(TAR_SUFFIXES) and not low.endswith(".tar.zst"):
        return "tar"
    return None


def stem(path):
    name = os.path.basename(path)
    low = name.lower()
    for suffix in sorted(TAR_SUFFIXES + ZIP_SUFFIXES, key=len, reverse=True):
        if low.endswith(suffix):
            return name[:-len(suffix)] or name
    return os.path.splitext(name)[0] or name


def unique_path(path):
    """path, or "name (2).ext", "name (3).ext"... if it exists."""
    if not os.path.lexists(path):
        return path
    base, ext = os.path.splitext(path)
    if os.path.isdir(path):
        base, ext = path, ""
    n = 2
    while os.path.lexists(f"{base} ({n}){ext}"):
        n += 1
    return f"{base} ({n}){ext}"


def zip_name_for(sources):
    """Where "Compress to ZIP file" writes: beside the first item, named after
    it (one item) or after the folder (several), like Windows."""
    first = sources[0]
    folder = os.path.dirname(first)
    name = os.path.basename(first.rstrip("/")) if len(sources) == 1 else os.path.basename(folder)
    if len(sources) == 1 and os.path.isfile(first):
        name = os.path.splitext(name)[0] or name
    return unique_path(os.path.join(folder, (name or "Archive") + ".zip"))


class Cancelled(Exception):
    pass


def _inside(root, target):
    root = os.path.realpath(root)
    target = os.path.realpath(target)
    return target == root or target.startswith(root + os.sep)


class ArchiveOperation:
    KINDS = ("compress", "extract")

    def __init__(self, kind, sources, dest=None, ask=None, progress=None):
        assert kind in self.KINDS
        self.kind = kind
        self.sources = [os.path.abspath(s) for s in sources]
        if kind == "compress":
            self.dest = os.path.abspath(dest) if dest else zip_name_for(self.sources)
        else:
            src = self.sources[0]
            self.dest = os.path.abspath(dest) if dest else unique_path(
                os.path.join(os.path.dirname(src), stem(src)))
        self.ask = ask or (lambda src, dst: ("skip", True))
        self.progress = progress or (lambda done, total, name: None)
        self.cancel_event = threading.Event()
        self.errors = []
        self.created = []
        self.cancelled = False
        self._done = 0
        self._total = 0
        self._last = 0.0

    def cancel(self):
        self.cancel_event.set()

    def _tick(self, amount, name, force=False):
        if self.cancel_event.is_set():
            raise Cancelled()
        self._done += amount
        now = time.monotonic()
        if force or now - self._last > 0.08:
            self._last = now
            self.progress(self._done, self._total, name)

    def run(self):
        try:
            if self.kind == "compress":
                self._compress()
            else:
                self._extract()
        except Cancelled:
            self.cancelled = True
            self._remove_partial()
        except (OSError, zipfile.BadZipFile, tarfile.TarError, RuntimeError) as e:
            self.errors.append(f"{os.path.basename(self.sources[0])}: {getattr(e, 'strerror', None) or e}")
            self._remove_partial()
        return self

    def _remove_partial(self):
        try:
            if self.kind == "compress" and os.path.isfile(self.dest):
                os.remove(self.dest)
            elif self.kind == "extract" and os.path.isdir(self.dest):
                import shutil
                shutil.rmtree(self.dest, ignore_errors=True)
        except OSError:
            pass
        self.created = []

    # -- compress
    def _entries(self):
        """(path on disk, name in the zip) for every file and folder."""
        out = []
        for src in self.sources:
            top = os.path.basename(src.rstrip("/"))
            if os.path.isdir(src) and not os.path.islink(src):
                out.append((src, top + "/"))
                for dirpath, dirnames, filenames in os.walk(src):
                    dirnames.sort()
                    rel = os.path.relpath(dirpath, os.path.dirname(src))
                    for d in dirnames:
                        out.append((os.path.join(dirpath, d), os.path.join(rel, d) + "/"))
                    for f in sorted(filenames):
                        out.append((os.path.join(dirpath, f), os.path.join(rel, f)))
            else:
                out.append((src, top))
        return out

    def _compress(self):
        entries = self._entries()
        for path, arc in entries:
            if not arc.endswith("/") and os.path.isfile(path):
                self._total += os.path.getsize(path)
        tmp = self.dest + ".part"
        try:
            with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
                for path, arc in entries:
                    if arc.endswith("/"):
                        z.write(path, arc)
                        continue
                    if not os.path.isfile(path):
                        self.errors.append(f"{arc}: special files can't be compressed")
                        continue
                    info = zipfile.ZipInfo.from_file(path, arc)
                    info.compress_type = zipfile.ZIP_DEFLATED
                    with open(path, "rb") as src, z.open(info, "w") as dst:
                        while True:
                            buf = src.read(1 << 20)
                            if not buf:
                                break
                            dst.write(buf)
                            self._tick(len(buf), arc)
            os.replace(tmp, self.dest)
        finally:
            if os.path.exists(tmp):
                os.remove(tmp)
        self.created = [self.dest]
        self._tick(0, os.path.basename(self.dest), force=True)

    # -- extract
    def _extract(self):
        src = self.sources[0]
        kind = archive_kind(src)
        if kind is None and zipfile.is_zipfile(src):
            kind = "zip"
        if kind is None:
            raise RuntimeError("not a ZIP or tar archive")
        os.makedirs(self.dest)
        self.created = [self.dest]
        if kind == "zip":
            self._extract_zip(src)
        else:
            self._extract_tar(src)
        self._tick(0, os.path.basename(src), force=True)

    def _extract_zip(self, src):
        with zipfile.ZipFile(src) as z:
            infos = z.infolist()
            self._total = sum(i.file_size for i in infos)
            for info in infos:
                target = os.path.join(self.dest, info.filename)
                if not _inside(self.dest, target):
                    self.errors.append(f"{info.filename}: skipped (points outside the folder)")
                    continue
                if info.is_dir():
                    os.makedirs(target, exist_ok=True)
                    continue
                os.makedirs(os.path.dirname(target), exist_ok=True)
                with z.open(info) as fin, open(target, "wb") as fout:
                    while True:
                        buf = fin.read(1 << 20)
                        if not buf:
                            break
                        fout.write(buf)
                        self._tick(len(buf), info.filename)
                mode = (info.external_attr >> 16) & 0o777
                if mode & 0o100:
                    os.chmod(target, 0o755)

    def _extract_tar(self, src):
        with tarfile.open(src) as t:
            members = t.getmembers()
            self._total = sum(m.size for m in members if m.isfile())
            for m in members:
                try:
                    t.extract(m, self.dest, filter="data")
                except (tarfile.FilterError, OSError) as e:
                    self.errors.append(f"{m.name}: skipped ({e})")
                    continue
                self._tick(m.size if m.isfile() else 0, m.name)
