"""The package manager as a library: what `portals pkg` and `portals update` call."""
import os

from . import actions as A
from . import archive, db as DB, dpkgdb, repo as R, resolve, snapshot as S
from . import manifest as M
from . import transaction as T


class PkgError(RuntimeError):
    pass


class Manager:
    def __init__(self, root="/", log=print, no_snapshot=False, defer_actions=None,
                 sources=None, keys=None, force_overwrite=False, executor=None,
                 snapshotter=None, handover_runner=None, releases=None, arch="amd64"):
        self.root = root
        self.log = log
        self.db = DB.Db(root)
        self.dpkg = dpkgdb.DpkgDb(root)
        self.client = R.Client(root, self.db, sources=sources, keys=keys, log=log, releases=releases)
        self.no_snapshot = no_snapshot
        self.defer = (root not in ("/", "")) if defer_actions is None else defer_actions
        self.force_overwrite = force_overwrite
        self._executor = executor
        self._snapshotter = snapshotter
        self.handover_runner = handover_runner
        self.arch = arch

    # ---------------------------------------------------------- pieces ---
    def executor(self):
        if self._executor is not None:
            return self._executor
        if self.defer:
            return A.Deferred(self.db.deferred, self.log)
        return A.Executor(self.root, self.log)

    def snapshotter(self):
        if self._snapshotter is not None:
            return self._snapshotter
        if self.no_snapshot or self.root not in ("/", ""):
            return S.NoSnapshot()
        snap = S.default(self.root)
        if snap is None:
            raise PkgError("this system has no Snapper configuration for /, so no snapshot can be "
                           "taken first; use --no-snapshot to go ahead without one")
        return snap

    def transaction(self):
        return T.Transaction(self.root, self.db, self.dpkg, self.snapshotter(), self.executor(),
                             log=self.log, force_overwrite=self.force_overwrite,
                             handover_runner=self.handover_runner)

    def available(self):
        idx = self.client.index()
        return idx["packages"] if idx else []

    # -------------------------------------------------------- commands ---
    def install(self, targets, reinstall=False, description=None):
        """targets: package names / relations, or paths to .ppkg files."""
        local, names = [], []
        for t in targets:
            if t.endswith(".ppkg") and os.path.exists(t):
                doc = archive.Archive(t).manifest()
                e = dict(doc, _local=os.path.abspath(t))
                local.append(e)
            else:
                names.append(t)
        avail = self.available() if names or any(e.get("depends") for e in local) else []
        avail = [a for a in avail if a["name"] not in {e["name"] for e in local}] + local
        try:
            order = resolve.resolve(local + names, avail, self.db.all(), self.dpkg.installed(),
                                    self.arch, reinstall=reinstall)
        except resolve.ResolveError as e:
            raise PkgError("\n".join(e.problems)) from None
        if not order:
            self.log("nothing to do")
            return [], None
        requested = {e["name"] for e in local}
        for n in names:
            requested.add(M.parse_relation(n)[1])
        return self._apply(order, [], requested,
                           description or "portals pkg install " + " ".join(sorted(requested)))

    def _apply(self, order, removes, requested, description):
        installs = []
        for e in order:
            path = e.get("_local") or self.client.fetch(e)
            doc = archive.Archive(path).manifest()
            if (doc["name"], doc["version"], doc["arch"]) != (e["name"], e["version"], e["arch"]):
                raise PkgError(f"{path} is {doc['name']} {doc['version']}, the index said "
                               f"{e['name']} {e['version']}")
            installs.append((doc, path))
        reasons = {d["name"]: ("explicit" if d["name"] in requested else "dependency")
                   for d, _ in installs if not self.db.get(d["name"]) or d["name"] in requested}
        for d, _ in installs:
            old = self.db.get(d["name"])
            self.log(f"{'upgrading' if old else 'installing'} {d['name']} "
                     f"{(old['version'] + ' -> ') if old else ''}{d['version']}")
        for n in removes:
            self.log(f"removing {n}")
        try:
            snap = self.transaction().run(installs, removes, description, reasons)
        except T.TransactionError as e:
            raise PkgError("\n".join(e.problems)) from None
        return [d["name"] for d, _ in installs] + list(removes), snap

    def remove(self, names, description=None):
        blockers = resolve.removal_blockers(names, self.db.all(), self.dpkg.installed())
        if blockers:
            raise PkgError("still needed: " + "; ".join(blockers))
        missing = [n for n in names if not self.db.get(n)]
        if missing:
            raise PkgError("not installed: " + " ".join(missing))
        return self._apply([], list(names), set(), description or "portals pkg remove " + " ".join(names))

    def plan_upgrade(self):
        reqs = resolve.upgrades(self.available(), self.db.all(), self.arch)
        if not reqs:
            return []
        try:
            return resolve.resolve(reqs, self.available(), self.db.all(), self.dpkg.installed(),
                                   self.arch)
        except resolve.ResolveError as e:
            raise PkgError("\n".join(e.problems)) from None

    def upgrade(self, description=None):
        order = self.plan_upgrade()
        if not order:
            self.log("all Portals packages are up to date")
            return [], None
        return self._apply(order, [], set(), description or "portals pkg upgrade")

    def run_deferred(self):
        d = A.Deferred(self.db.deferred, self.log)
        return d.replay(A.Executor(self.root, self.log))

    def recover(self):
        return T.Transaction(self.root, self.db, self.dpkg, None, None, log=self.log).recover()
