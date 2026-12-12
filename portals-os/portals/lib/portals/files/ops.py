"""File operations for Portals Files.

Plain Python (no Qt): copy/move/delete/trash, search, the Trash folder and
launching programs. The window runs the slow parts in worker threads.
"""
import collections
import datetime
import errno
import fnmatch
import grp
import os
import pwd
import shutil
import stat
import subprocess
import threading
import time
import urllib.parse

CHUNK = 1024 * 1024
INSTALLER_SUFFIXES = (".exe", ".msi")


class Cancelled(Exception):
    pass


# ------------------------------------------------------------------ names ---

def validate_name(name):
    """Return an error message, or None if `name` can be a file name."""
    if not name or not name.strip():
        return "Type a name."
    if "/" in name or "\0" in name:
        return "A file name can't contain the character /"
    if name in (".", ".."):
        return "This name is reserved."
    if len(name.encode("utf-8", "surrogateescape")) > 255:
        return "The name is too long."
    return None


def _split(name, is_dir):
    if is_dir:
        return name, ""
    base, ext = os.path.splitext(name)
    return base, ext


def keep_both_name(directory, name, is_dir=False):
    """'report.txt' -> 'report (2).txt' (first free number)."""
    base, ext = _split(name, is_dir)
    n = 2
    while True:
        cand = f"{base} ({n}){ext}"
        if not os.path.lexists(os.path.join(directory, cand)):
            return cand
        n += 1


def copy_name(directory, name, is_dir=False):
    """Name for a copy pasted into the same folder: 'a - Copy.txt', 'a - Copy (2).txt'."""
    base, ext = _split(name, is_dir)
    cand = f"{base} - Copy{ext}"
    n = 2
    while os.path.lexists(os.path.join(directory, cand)):
        cand = f"{base} - Copy ({n}){ext}"
        n += 1
    return cand


def new_item_name(directory, name, is_dir=False):
    if not os.path.lexists(os.path.join(directory, name)):
        return name
    return keep_both_name(directory, name, is_dir)


def is_installer(path):
    return path.lower().endswith(INSTALLER_SUFFIXES) and os.path.isfile(path)


def tree_size(path, cancel=None):
    """(bytes, files, folders) below path (symlinks not followed)."""
    total = files = folders = 0
    try:
        st = os.lstat(path)
    except OSError:
        return 0, 0, 0
    if not stat.S_ISDIR(st.st_mode):
        return st.st_size, 1, 0
    stack = [path]
    while stack:
        if cancel is not None and cancel.is_set():
            raise Cancelled()
        d = stack.pop()
        try:
            it = os.scandir(d)
        except OSError:
            continue
        with it:
            for e in it:
                try:
                    if e.is_dir(follow_symlinks=False):
                        folders += 1
                        stack.append(e.path)
                    else:
                        files += 1
                        total += e.stat(follow_symlinks=False).st_size
                except OSError:
                    pass
    return total, files, folders


def _same_or_inside(path, folder):
    path = os.path.realpath(path)
    folder = os.path.realpath(folder)
    return path == folder or path.startswith(folder.rstrip("/") + "/")


# -------------------------------------------------------------- operations ---

class FileOperation:
    """Copy, move, delete or trash `sources`. Call run() in a worker thread.

    ask(src, dst) -> (choice, for_all) with choice in "replace", "skip",
    "keep", "cancel"; progress(done, total, name) where done/total are bytes
    for copies and item counts otherwise (total 0 = unknown)."""

    KINDS = ("copy", "move", "delete", "trash")

    def __init__(self, kind, sources, dest=None, ask=None, progress=None):
        assert kind in self.KINDS
        self.kind = kind
        self.sources = [os.path.abspath(s) for s in sources]
        self.dest = os.path.abspath(dest) if dest else None
        self.ask = ask or (lambda src, dst: ("skip", True))
        self.progress = progress or (lambda done, total, name: None)
        self.cancel_event = threading.Event()
        self.errors = []
        self.created = []
        self.cancelled = False
        self._for_all = None
        self._done = 0
        self._total = 0
        self._last_emit = 0.0

    def cancel(self):
        self.cancel_event.set()

    def _check(self):
        if self.cancel_event.is_set():
            raise Cancelled()

    def _tick(self, amount, name, force=False):
        self._done += amount
        now = time.monotonic()
        if force or now - self._last_emit > 0.08:
            self._last_emit = now
            self.progress(self._done, self._total, name)

    def run(self):
        try:
            if self.kind in ("copy", "move"):
                self._run_transfer()
            elif self.kind == "delete":
                self._run_delete()
            else:
                self._run_trash()
        except Cancelled:
            self.cancelled = True
        return self

    # copy / move
    def _needs_copy(self, src):
        if self.kind == "copy":
            return True
        try:
            return os.lstat(src).st_dev != os.stat(self.dest).st_dev
        except OSError:
            return True

    def _run_transfer(self):
        if not os.path.isdir(self.dest):
            self.errors.append(f"{self.dest}: folder not found")
            return
        for src in self.sources:
            if self._needs_copy(src):
                self._total += tree_size(src, self.cancel_event)[0]
        self.progress(0, self._total, "")
        for src in self.sources:
            self._check()
            name = os.path.basename(src.rstrip("/")) or src
            try:
                if not os.path.lexists(src):
                    raise FileNotFoundError(errno.ENOENT, "not found")
                self._transfer(src, self.dest, top=True)
            except Cancelled:
                raise
            except OSError as e:
                self.errors.append(f"{name}: {e.strerror or e}")
        self.progress(self._done, self._total, "")

    def _transfer(self, src, dest_dir, top=False):
        move = self.kind == "move"
        name = os.path.basename(src)
        src_is_dir = os.path.isdir(src) and not os.path.islink(src)
        dst = os.path.join(dest_dir, name)
        if os.path.realpath(os.path.dirname(src)) == os.path.realpath(dest_dir):
            if move:
                return                      # moving into the folder it is already in
            dst = os.path.join(dest_dir, copy_name(dest_dir, name, src_is_dir))
        if src_is_dir and _same_or_inside(dest_dir, src):
            raise OSError(errno.EINVAL, "the destination folder is inside the source folder")
        if os.path.lexists(dst):
            dst_is_dir = os.path.isdir(dst) and not os.path.islink(dst)
            if src_is_dir and dst_is_dir:
                # merge folders like Explorer does; conflicts inside are asked one by one
                for child in sorted(os.listdir(src)):
                    self._check()
                    try:
                        self._transfer(os.path.join(src, child), dst)
                    except Cancelled:
                        raise
                    except OSError as e:
                        self.errors.append(f"{child}: {e.strerror or e}")
                if move:
                    try:
                        os.rmdir(src)
                    except OSError:
                        pass
                if top:
                    self.created.append(dst)
                return
            choice = self._ask(src, dst)
            if choice == "cancel":
                raise Cancelled()
            if choice == "skip":
                if self._needs_copy(src):
                    self._tick(tree_size(src)[0], name)
                return
            if choice == "keep":
                dst = os.path.join(dest_dir, keep_both_name(dest_dir, name, src_is_dir))
            else:  # replace
                if dst_is_dir:
                    shutil.rmtree(dst)
                else:
                    os.unlink(dst)
        if move:
            try:
                os.rename(src, dst)
                if top:
                    self.created.append(dst)
                self._tick(0, name)
                return
            except OSError as e:
                if e.errno != errno.EXDEV:
                    raise
            self._copy_any(src, dst)
            if src_is_dir:
                shutil.rmtree(src)
            else:
                os.unlink(src)
        else:
            self._copy_any(src, dst)
        if top:
            self.created.append(dst)

    def _ask(self, src, dst):
        if self._for_all:
            return self._for_all
        choice, for_all = self.ask(src, dst)
        if for_all and choice != "cancel":
            self._for_all = choice
        return choice

    def _copy_any(self, src, dst):
        self._check()
        st = os.lstat(src)
        if stat.S_ISLNK(st.st_mode):
            os.symlink(os.readlink(src), dst)
        elif stat.S_ISDIR(st.st_mode):
            os.mkdir(dst)
            for child in sorted(os.listdir(src)):
                try:
                    self._copy_any(os.path.join(src, child), os.path.join(dst, child))
                except Cancelled:
                    raise
                except OSError as e:
                    self.errors.append(f"{child}: {e.strerror or e}")
            try:
                shutil.copystat(src, dst)
            except OSError:
                pass
        elif stat.S_ISREG(st.st_mode):
            self._copy_file(src, dst)
        else:
            self.errors.append(f"{os.path.basename(src)}: special files can't be copied")

    def _copy_file(self, src, dst):
        name = os.path.basename(src)
        try:
            with open(src, "rb") as fi, open(dst, "xb") as fo:
                while True:
                    if self.cancel_event.is_set():
                        raise Cancelled()
                    buf = fi.read(CHUNK)
                    if not buf:
                        break
                    fo.write(buf)
                    self._tick(len(buf), name)
        except (Cancelled, OSError):
            try:
                os.unlink(dst)
            except OSError:
                pass
            raise
        try:
            shutil.copystat(src, dst)
        except OSError:
            pass

    # delete
    def _run_delete(self):
        self._total = len(self.sources)
        for src in self.sources:
            self._check()
            name = os.path.basename(src)
            self.progress(self._done, self._total, name)
            try:
                if os.path.isdir(src) and not os.path.islink(src):
                    shutil.rmtree(src)
                else:
                    os.unlink(src)
            except OSError as e:
                self.errors.append(f"{name}: {e.strerror or e}")
            self._tick(1, name, force=True)

    def _run_trash(self):
        self._total = len(self.sources)
        for src in self.sources:
            self._check()
            name = os.path.basename(src)
            self.progress(self._done, self._total, name)
            try:
                r = subprocess.run(["gio", "trash", "--", src], capture_output=True, text=True)
            except OSError as e:
                self.errors.append(f"{name}: can't move to Trash ({e.strerror})")
            else:
                if r.returncode != 0:
                    msg = (r.stderr or r.stdout).strip().splitlines()
                    self.errors.append(f"{name}: " + (msg[-1] if msg else "can't move to Trash"))
            self._tick(1, name, force=True)


# ------------------------------------------------------------------ search ---

def search(root, query, show_hidden, cancel, emit, limit=20000):
    """Walk `root` (breadth first) and emit(list of (path, is_dir, size, mtime))
    in batches for names matching `query` (substring, or * ? wildcards).
    Returns (count, finished)."""
    q = query.strip().lower()
    if any(c in q for c in "*?["):
        def match(n):
            return fnmatch.fnmatchcase(n.lower(), q)
    else:
        def match(n):
            return q in n.lower()
    queue = collections.deque([root])
    batch, count, last = [], 0, time.monotonic()
    while queue:
        if cancel.is_set():
            return count, False
        d = queue.popleft()
        try:
            it = os.scandir(d)
        except OSError:
            continue
        with it:
            for e in it:
                if not show_hidden and e.name.startswith("."):
                    continue
                try:
                    is_dir = e.is_dir(follow_symlinks=False)
                    if is_dir:
                        queue.append(e.path)
                    if match(e.name):
                        st = e.stat(follow_symlinks=False)
                        batch.append((e.path, is_dir, st.st_size, st.st_mtime))
                        count += 1
                except OSError:
                    continue
                if count >= limit:
                    emit(batch)
                    return count, True
        now = time.monotonic()
        if batch and (len(batch) >= 400 or now - last > 0.15):
            emit(batch)
            batch, last = [], now
    if batch:
        emit(batch)
    return count, True


# ------------------------------------------------------------------- trash ---

def trash_dir():
    base = os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    return os.path.join(base, "Trash")


def _read_trashinfo(path):
    info = {}
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                if "=" in line:
                    k, v = line.rstrip("\n").split("=", 1)
                    info[k.strip()] = v.strip()
    except OSError:
        pass
    return info


def list_trash():
    """Items in the user's Trash: dicts name, path, orig, deleted (datetime|None),
    is_dir, size (bytes; folders total)."""
    root = trash_dir()
    files = os.path.join(root, "files")
    out = []
    try:
        names = os.listdir(files)
    except OSError:
        return out
    for name in names:
        path = os.path.join(files, name)
        info = _read_trashinfo(os.path.join(root, "info", name + ".trashinfo"))
        orig = urllib.parse.unquote(info.get("Path", "")) or name
        deleted = None
        try:
            deleted = datetime.datetime.fromisoformat(info.get("DeletionDate", ""))
        except ValueError:
            pass
        is_dir = os.path.isdir(path) and not os.path.islink(path)
        size = tree_size(path)[0]
        out.append({"name": name, "path": path, "orig": orig, "deleted": deleted,
                    "is_dir": is_dir, "size": size})
    out.sort(key=lambda t: t["deleted"] or datetime.datetime.min, reverse=True)
    return out


_restore_support = None


def gio_can_restore():
    global _restore_support
    if _restore_support is None:
        try:
            r = subprocess.run(["gio", "trash", "--help"], capture_output=True, text=True,
                               timeout=5)
            _restore_support = "--restore" in (r.stdout + r.stderr)
        except (OSError, subprocess.SubprocessError):
            _restore_support = False
    return _restore_support


def restore_from_trash(names):
    """Put trashed items back where they came from. Returns list of errors."""
    errors = []
    root = trash_dir()
    for name in names:
        if gio_can_restore():
            r = subprocess.run(["gio", "trash", "--restore",
                                "trash:///" + urllib.parse.quote(name)],
                               capture_output=True, text=True)
            if r.returncode == 0:
                continue
        src = os.path.join(root, "files", name)
        infofile = os.path.join(root, "info", name + ".trashinfo")
        orig = urllib.parse.unquote(_read_trashinfo(infofile).get("Path", ""))
        if not orig.startswith("/"):
            errors.append(f"{name}: original location unknown")
            continue
        try:
            os.makedirs(os.path.dirname(orig), exist_ok=True)
            if os.path.lexists(orig):
                orig = os.path.join(os.path.dirname(orig),
                                    keep_both_name(os.path.dirname(orig), os.path.basename(orig),
                                                   os.path.isdir(src)))
            shutil.move(src, orig)
            os.unlink(infofile)
        except OSError as e:
            errors.append(f"{name}: {e.strerror or e}")
    return errors


def delete_from_trash(names):
    errors = []
    root = trash_dir()
    for name in names:
        path = os.path.join(root, "files", name)
        try:
            if os.path.isdir(path) and not os.path.islink(path):
                shutil.rmtree(path)
            elif os.path.lexists(path):
                os.unlink(path)
        except OSError as e:
            errors.append(f"{name}: {e.strerror or e}")
            continue
        try:
            os.unlink(os.path.join(root, "info", name + ".trashinfo"))
        except OSError:
            pass
    return errors


def empty_trash():
    try:
        r = subprocess.run(["gio", "trash", "--empty"], capture_output=True, text=True)
        if r.returncode == 0 and not os.listdir(os.path.join(trash_dir(), "files")):
            return []
    except OSError:
        pass
    try:
        names = os.listdir(os.path.join(trash_dir(), "files"))
    except OSError:
        return []
    return delete_from_trash(names)


# ---------------------------------------------------------------- launching ---

def _spawn(cmd, cwd=None):
    return subprocess.Popen(cmd, cwd=cwd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL, start_new_session=True)


def open_path(path):
    """Open a file or URI with its default program."""
    for cmd in (["gio", "open", path], ["xdg-open", path]):
        if shutil.which(cmd[0]):
            return _spawn(cmd)
    raise OSError(errno.ENOENT, "gio and xdg-open are not installed")


def open_terminal(directory):
    for cmd in (["portals-terminal", "--workdir", directory], ["x-terminal-emulator"],
                ["xterm"]):
        if shutil.which(cmd[0]):
            return _spawn(cmd, cwd=directory)
    raise OSError(errno.ENOENT, "no terminal program found")


def _app_dirs():
    dirs = [os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")]
    dirs += (os.environ.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share").split(":")
    return [os.path.join(d, "applications") for d in dirs if d]


def find_desktop_file(desktop_id):
    for d in _app_dirs():
        p = os.path.join(d, desktop_id)
        if os.path.isfile(p):
            return p
        # kde4-foo.desktop style ids map to subfolders
        if "-" in desktop_id:
            p = os.path.join(d, *desktop_id.split("-", 1))
            if os.path.isfile(p):
                return p
    return None


def read_desktop_entry(path):
    entry, in_main = {}, False
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if line.startswith("["):
                    in_main = line == "[Desktop Entry]"
                    continue
                if in_main and "=" in line:
                    k, v = line.split("=", 1)
                    entry.setdefault(k.strip(), v.strip())
    except OSError:
        pass
    return entry


def apps_for_mime(mime):
    """[(desktop_id, desktop_file, name, icon)] for `mime`, the default first."""
    try:
        r = subprocess.run(["gio", "mime", mime], capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return []
    ids, default = [], None
    for line in r.stdout.splitlines():
        if line.startswith("\t") or line.startswith("    "):
            ids.append(line.strip())
        elif line.lower().startswith("default application") and ":" in line:
            default = line.rsplit(":", 1)[1].strip()
    if default:
        ids.insert(0, default)
    out, seen = [], set()
    for did in ids:
        if not did or did in seen:
            continue
        seen.add(did)
        path = find_desktop_file(did)
        if not path:
            continue
        e = read_desktop_entry(path)
        if e.get("NoDisplay", "").lower() == "true" or e.get("Hidden", "").lower() == "true":
            continue
        out.append((did, path, e.get("Name") or did, e.get("Icon", "")))
    return out


def launch_with(desktop_file, path):
    return _spawn(["gio", "launch", desktop_file, path])


# -------------------------------------------------------------- properties ---

def _perm_words(mode, r, w):
    can_r, can_w = bool(mode & r), bool(mode & w)
    if can_r and can_w:
        return "Read and write"
    if can_r:
        return "Read only"
    if can_w:
        return "Write only"
    return "No access"


def permission_rows(path):
    """[(label, text)] describing who may do what with `path`."""
    st = os.lstat(path)
    try:
        owner = pwd.getpwuid(st.st_uid).pw_name
    except KeyError:
        owner = str(st.st_uid)
    try:
        group = grp.getgrgid(st.st_gid).gr_name
    except KeyError:
        group = str(st.st_gid)
    m = st.st_mode
    rows = [
        (f"Owner ({owner})", _perm_words(m, stat.S_IRUSR, stat.S_IWUSR)),
        (f"Group ({group})", _perm_words(m, stat.S_IRGRP, stat.S_IWGRP)),
        ("Others", _perm_words(m, stat.S_IROTH, stat.S_IWOTH)),
    ]
    if not stat.S_ISDIR(m) and m & (stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH):
        rows.append(("Program", "Allowed to run as a program"))
    rows.append(("Mode", f"{stat.filemode(m)} ({oct(stat.S_IMODE(m))[2:].zfill(4)})"))
    return rows
