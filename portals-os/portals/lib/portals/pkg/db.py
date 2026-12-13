"""The ppkg database: /var/lib/portals/pkg (inside the root being managed).

    installed/<name>.json   the installed manifest + {"installed": {...}}
    journal.json            the transaction in progress (transaction.py)
    deferred.json           actions waiting for `portals pkg run-deferred`
    repo/                   the last verified repository index and its serial
    cache/                  downloaded .ppkg files
    lock                    flock()ed by every command that changes something

Every write is temp file + fsync + rename, so a crash leaves either the old
or the new record, never half of one.
"""
import fcntl
import json
import os

from . import manifest as M

DB_DIR = "var/lib/portals/pkg"


def atomic_write(path, data, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())
        f.flush()
        os.fsync(f.fileno())
    os.chmod(tmp, mode)
    os.replace(tmp, path)


class LockedError(RuntimeError):
    pass


class Db:
    def __init__(self, root="/"):
        self.root = root
        self.dir = os.path.join(root, DB_DIR)
        self.installed_dir = os.path.join(self.dir, "installed")
        self.journal = os.path.join(self.dir, "journal.json")
        self.deferred = os.path.join(self.dir, "deferred.json")
        self.repo_dir = os.path.join(self.dir, "repo")
        self.cache = os.path.join(self.dir, "cache")
        self._lock = None
        self._cache = None

    # ----------------------------------------------------------- lock ---
    def lock(self):
        os.makedirs(self.dir, exist_ok=True)
        fd = os.open(os.path.join(self.dir, "lock"), os.O_RDWR | os.O_CREAT, 0o644)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(fd)
            raise LockedError("another portals pkg command is running") from None
        self._lock = fd
        return self

    def unlock(self):
        if self._lock is not None:
            fcntl.flock(self._lock, fcntl.LOCK_UN)
            os.close(self._lock)
            self._lock = None

    def __enter__(self):
        return self.lock()

    def __exit__(self, *exc):
        self.unlock()

    # -------------------------------------------------------- records ---
    def path(self, name):
        return os.path.join(self.installed_dir, name + ".json")

    def all(self):
        """{name: record} of installed packages."""
        if self._cache is None:
            out = {}
            try:
                names = sorted(os.listdir(self.installed_dir))
            except OSError:
                names = []
            for n in names:
                if not n.endswith(".json"):
                    continue
                try:
                    with open(os.path.join(self.installed_dir, n), "rb") as f:
                        rec = json.load(f)
                    out[rec["name"]] = rec
                except (OSError, ValueError, KeyError):
                    continue
            self._cache = out
        return self._cache

    def get(self, name):
        return self.all().get(name)

    def raw(self, name):
        """Bytes of the record file, or None (the journal keeps these for rollback)."""
        try:
            with open(self.path(name), "rb") as f:
                return f.read()
        except FileNotFoundError:
            return None

    def put(self, doc, info):
        rec = dict(M.validate(doc), installed=info)
        atomic_write(self.path(doc["name"]), M.dumps(rec))
        self._cache = None

    def put_raw(self, name, data):
        if data is None:
            try:
                os.unlink(self.path(name))
            except FileNotFoundError:
                pass
        else:
            atomic_write(self.path(name), data)
        self._cache = None

    def delete(self, name):
        self.put_raw(name, None)

    # ----------------------------------------------------------- index ---
    def file_owners(self):
        """{path: package} for every file and link of installed packages
        (folders are shared and not listed)."""
        own = {}
        for name, rec in self.all().items():
            for f in rec.get("files", []):
                if f["type"] != "dir":
                    own[f["path"]] = name
        return own

    def dir_users(self):
        """{folder path: set(packages)}"""
        users = {}
        for name, rec in self.all().items():
            for f in rec.get("files", []):
                if f["type"] == "dir":
                    users.setdefault(f["path"], set()).add(name)
        return users
