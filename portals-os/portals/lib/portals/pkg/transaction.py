"""Install, upgrade and remove packages as one all-or-nothing transaction.

    1. check     every new path: not owned by dpkg (unless the package takes that
                 Debian package over), not owned by another ppkg package, not an
                 unowned file (unless identical). Nothing is touched before this.
    2. snapshot  Snapper "pre" snapshot of / (refused without one on a real system)
    3. stage     every new file is unpacked next to its target as
                 .ppkg-new.<name>.<txid>, checked against its sha256
    4. journal   journal.json lists every change and its backup, fsynced
    5. commit    old file -> hard link .ppkg-old.<name>.<txid>, then rename(new, target):
                 each path flips atomically and never goes missing
    6. database  installed/<name>.json records, old versions kept in the journal
    7. actions   declarative actions (actions.py), triggers once at the end
    8. clean     backups and journal deleted, Snapper "post" snapshot

Any failure in 3-7 puts every file and record back from the journal (rollback).
A crash is rolled back the same way by the next portals pkg command (recover()).
If that is not enough (a crash inside dpkg's handover), the pre snapshot is
there: `portals boot restore N`.
"""
import hashlib
import json
import os
import posixpath
import secrets

from . import actions as A
from . import archive, db as DB, dpkgdb


class TransactionError(RuntimeError):
    def __init__(self, problems):
        self.problems = [problems] if isinstance(problems, str) else list(problems)
        super().__init__("; ".join(self.problems))


def _sibling(path, tag, txid):
    d, b = os.path.split(path)
    return os.path.join(d, f".ppkg-{tag}.{b}.{txid}")


def _sha(path):
    try:
        return archive.sha256_file(path)
    except OSError:
        return None


class Transaction:
    def __init__(self, root, db=None, dpkg=None, snapshotter=None, executor=None,
                 log=print, force_overwrite=False, handover_runner=None):
        self.root = root
        self.db = db or DB.Db(root)
        self.dpkg = dpkg or dpkgdb.DpkgDb(root)
        self.snapshotter = snapshotter
        self.executor = executor
        self.log = log
        self.force_overwrite = force_overwrite
        self.handover_runner = handover_runner
        self.txid = secrets.token_hex(4)
        self.snapshot = None

    def p(self, rel):
        return os.path.join(self.root, rel)

    # =========================================================== check ===
    def check(self, installs, removes):
        problems = []
        replacing = {doc["name"] for doc, _ in installs} | set(removes)
        ppkg_owner = {p: n for p, n in self.db.file_owners().items() if n not in replacing}
        own_old = {}
        for doc, _ in installs:
            old = self.db.get(doc["name"])
            for f in (old or {}).get("files", []):
                own_old[f["path"]] = f
        for name in removes:
            if not self.db.get(name):
                problems.append(f"{name} is not installed")
        new_owner = {}
        for doc, _ in installs:
            name = doc["name"]
            config = set(doc.get("config", []))
            debs = set(doc.get("replaces_deb", []))
            for f in doc["files"]:
                rel = f["path"]
                full = self.p(rel)
                exists = os.path.lexists(full)
                is_dir = os.path.isdir(full) and not os.path.islink(full)
                if f["type"] == "dir":
                    if exists and not is_dir:
                        problems.append(f"{name}: /{rel} should be a folder but is a file")
                    continue
                if rel in new_owner:
                    problems.append(f"{name} and {new_owner[rel]} both contain /{rel}")
                    continue
                new_owner[rel] = name
                if rel in ppkg_owner:
                    problems.append(f"{name}: /{rel} belongs to the package {ppkg_owner[rel]}")
                    continue
                if is_dir:
                    problems.append(f"{name}: /{rel} is a folder on this system")
                    continue
                downer = self.dpkg.owner(rel)
                if downer:
                    if downer.split(" ")[0] not in debs:
                        problems.append(f"{name}: /{rel} belongs to the Debian package {downer}")
                    continue
                if exists and rel not in own_old and rel not in config and not self.force_overwrite:
                    same = (f["type"] == "file" and not os.path.islink(full)
                            and _sha(full) == f["sha256"]) or \
                           (f["type"] == "link" and os.path.islink(full)
                            and os.readlink(full) == f["target"])
                    if not same:
                        problems.append(f"{name}: /{rel} already exists and belongs to no package "
                                        f"(move it away, or use --force-overwrite)")
        if problems:
            raise TransactionError(problems)

    # ========================================================= recover ===
    def recover(self):
        """Roll back a transaction a crash left behind. True if there was one."""
        try:
            with open(self.db.journal) as f:
                j = json.load(f)
        except FileNotFoundError:
            return False
        except ValueError:
            self.log("warning: the transaction journal is damaged; removing it")
            os.unlink(self.db.journal)
            return False
        if j.get("state") == "done":
            self._cleanup(j)
        else:
            self.log(f"rolling back the interrupted transaction {j.get('txid')}")
            self._rollback(j)
        return True

    def _write_journal(self, j):
        DB.atomic_write(self.db.journal, json.dumps(j, indent=1))

    def _cleanup(self, j):
        for op in j.get("ops", []):
            for k in ("backup", "tmp"):
                if op.get(k) and os.path.lexists(op[k]):
                    os.unlink(op[k])
        for d in j.get("rmdirs", []):
            try:
                os.rmdir(d)
            except OSError:
                pass   # not empty (user files): left alone
        if os.path.exists(self.db.journal):
            os.unlink(self.db.journal)

    def _rollback(self, j):
        errors = []
        committing = j.get("state") == "committing"
        for op in reversed(j.get("ops", [])):
            try:
                path, tmp, backup = op["path"], op.get("tmp"), op.get("backup")
                if op["kind"] == "put":
                    # every temp file exists before "committing"; one that is gone
                    # since then was renamed into place
                    placed = op.get("placed") or (committing and tmp and not os.path.lexists(tmp))
                    if tmp and os.path.lexists(tmp):
                        os.unlink(tmp)
                    if backup and os.path.lexists(backup):
                        os.replace(backup, path)
                    elif placed and os.path.lexists(path):
                        os.unlink(path)
                elif op["kind"] == "remove":
                    if backup and os.path.lexists(backup) and not os.path.lexists(path):
                        os.rename(backup, path)
                elif op["kind"] == "mkdir":
                    try:
                        os.rmdir(path)
                    except OSError:
                        pass
            except OSError as e:
                errors.append(f"{op.get('path')}: {e}")
        for name, raw in (j.get("db_before") or {}).items():
            self.db.put_raw(name, raw.encode() if isinstance(raw, str) else None)
        if os.path.exists(self.db.journal):
            os.unlink(self.db.journal)
        if errors:
            snap = j.get("snapshot")
            raise TransactionError(
                ["rollback could not restore: " + "; ".join(errors[:5])]
                + ([f"restore the snapshot taken before: sudo portals boot restore {snap}"] if snap else []))

    # ============================================================= run ===
    def run(self, installs, removes=(), description="", reasons=None):
        """installs: [(manifest, path to .ppkg)], removes: [name]. Returns the snapshot number."""
        reasons = reasons or {}
        self.recover()
        removes = [r for r in removes if r not in {d["name"] for d, _ in installs}]
        self.check(installs, removes)
        if self.snapshotter is not None:
            self.snapshot = self.snapshotter.pre(description or "portals pkg")
            self.log(f"snapshot {self.snapshot} taken" if self.snapshot else "no snapshot taken")

        j = {"txid": self.txid, "state": "staging", "snapshot": self.snapshot, "ops": [],
             "db_before": {}}
        names = [d["name"] for d, _ in installs] + list(removes)
        for n in names:
            raw = self.db.raw(n)
            j["db_before"][n] = raw.decode() if raw is not None else None
        self._write_journal(j)
        try:
            self._stage(installs, j)
            self._write_journal(j)
            self._handover(installs, j)
            pre_cmds, post_cmds, triggers = self._action_plan(installs, removes)
            if pre_cmds and self.executor:
                self.executor.run(pre_cmds)
            j["state"] = "committing"
            self._write_journal(j)
            self._commit(installs, removes, j)
            self._write_journal(j)
            os.sync()
            for doc, path in installs:
                info = {"txid": self.txid, "reason": reasons.get(doc["name"], "explicit"),
                        "from": os.path.basename(path), "snapshot": self.snapshot}
                old = self.db.get(doc["name"])
                if old and "reason" not in reasons:
                    info["reason"] = old.get("installed", {}).get("reason", "explicit")
                self.db.put(doc, info)
            for n in removes:
                self.db.delete(n)
            if self.executor:
                self.executor.run(post_cmds, triggers)
        except BaseException as e:
            self.log(f"failed ({e}); undoing the changes")
            self._rollback(j)
            self.db._cache = None
            if self.executor and not isinstance(e, KeyboardInterrupt):
                try:
                    _, _, trig = self._action_plan(installs, removes)
                    self.executor.run([], trig)
                except Exception as e2:  # noqa: BLE001
                    self.log(f"warning: re-running triggers after the rollback failed: {e2}")
            if isinstance(e, TransactionError):
                raise
            raise TransactionError(str(e)) from e
        j["state"] = "done"
        self._write_journal(j)
        self._cleanup(j)
        if self.snapshotter is not None and self.snapshot:
            self.snapshotter.post(self.snapshot, description or "portals pkg")
        return self.snapshot

    # ------------------------------------------------------------ steps ---
    def _ensure_dir(self, path, j):
        """Create missing system folders (/etc, /usr/lib ... in a fresh root)."""
        missing = []
        while not os.path.isdir(path):
            if os.path.lexists(path) or os.path.realpath(path) == os.path.realpath(self.root):
                raise TransactionError(f"{path} is missing or not a folder")
            missing.append(path)
            path = os.path.dirname(path)
        for d in reversed(missing):
            os.mkdir(d, 0o755)
            os.chmod(d, 0o755)
            j["ops"].append({"kind": "mkdir", "path": d})

    def _stage(self, installs, j):
        own_uid = os.geteuid() == 0
        for doc, path in installs:
            old = self.db.get(doc["name"]) or {}
            old_files = {f["path"]: f for f in old.get("files", [])}
            config = set(doc.get("config", []))
            for e, ti, fobj in archive.Archive(path).members():
                full = self.p(e["path"])
                if e["type"] == "dir":
                    if not os.path.isdir(full):
                        self._ensure_dir(os.path.dirname(full), j)
                        os.mkdir(full)
                        os.chmod(full, int(e["mode"], 8))
                        j["ops"].append({"kind": "mkdir", "path": full})
                    continue
                target = full
                if e["path"] in config and os.path.lexists(full):
                    oldf = old_files.get(e["path"])
                    disk = _sha(full)
                    if disk != e["sha256"] and (oldf is None or disk != oldf.get("sha256")):
                        target = full + ".ppkg-new"     # the user changed it: keep theirs
                        self.log(f"keeping your /{e['path']}; the new version is in "
                                 f"/{e['path']}.ppkg-new")
                tmp = _sibling(target, "new", self.txid)
                op = {"kind": "put", "path": target, "tmp": tmp, "backup": None, "placed": False,
                      "new_sha": e.get("sha256")}
                j["ops"].append(op)
                self._ensure_dir(os.path.dirname(target), j)
                if e["type"] == "link":
                    os.symlink(e["target"], tmp)
                else:
                    h = hashlib.sha256()
                    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
                    with os.fdopen(fd, "wb") as out:
                        for b in iter(lambda: fobj.read(archive.CHUNK), b""):
                            h.update(b)
                            out.write(b)
                        if h.hexdigest() != e["sha256"]:
                            raise TransactionError(f"{path}: /{e['path']} is damaged (checksum)")
                        if own_uid:
                            os.fchown(out.fileno(), 0, 0)
                        os.fchmod(out.fileno(), int(e["mode"], 8))
        os.sync()

    def _handover(self, installs, j):
        have = self.dpkg.installed()
        for doc, _ in installs:
            for deb in doc.get("replaces_deb", []):
                if deb in have and not have[deb].endswith("+ppkg"):
                    self.log(f"handing the Debian package {deb} over to portals pkg")
                    j["handover"] = j.get("handover", []) + [deb]
                    self._write_journal(j)
                    dpkgdb.handover(deb, doc["version"], self.root, self.handover_runner)
                    self.dpkg.invalidate()

    def _action_plan(self, installs, removes):
        pre, post, triggers = [], [], set()
        for doc, _ in installs:
            old = self.db.get(doc["name"]) or {}
            old_acts = old.get("actions", [])
            new_keys = {A.key(a) for a in doc.get("actions", [])}
            gone = [a for a in old_acts if A.key(a) not in new_keys]
            for a in gone:
                if a["type"] == "trigger":
                    triggers.add(a["name"])
                else:
                    pre += A.remove_commands(a)
            cmds, trig = A.plan([], doc.get("actions", []))
            post += cmds
            triggers |= trig
        for n in removes:
            old = self.db.get(n) or {}
            cmds, trig = A.plan(old.get("actions", []), [], removing=True)
            pre += cmds
            triggers |= trig
        return pre, post, triggers

    def _commit(self, installs, removes, j):
        # Backup names go into the journal first (one write); a backup that is
        # named but does not exist yet is simply skipped by the rollback.
        puts = [op for op in j["ops"] if op["kind"] == "put"]
        for op in puts:
            if os.path.lexists(op["path"]):
                op["backup"] = _sibling(op["path"], "old", self.txid)
        self._write_journal(j)
        for op in puts:
            if op["backup"]:
                os.link(op["path"], op["backup"], follow_symlinks=False)
            os.replace(op["tmp"], op["path"])
            op["placed"] = True
        # files of the old versions that the new versions no longer have
        new_paths = {}
        for doc, _ in installs:
            for f in doc["files"]:
                new_paths[f["path"]] = f
        gone = []
        for doc, _ in installs:
            old = self.db.get(doc["name"]) or {}
            gone += [f for f in old.get("files", []) if f["path"] not in new_paths]
        for n in removes:
            gone += (self.db.get(n) or {}).get("files", [])
        configs = set()
        for n in [d["name"] for d, _ in installs] + list(removes):
            configs |= set((self.db.get(n) or {}).get("config", []))
        files = [f for f in gone if f["type"] != "dir"]
        dirs = [f for f in gone if f["type"] == "dir"]
        rm_ops = []
        for f in files:
            full = self.p(f["path"])
            if not os.path.lexists(full):
                continue
            if f["path"] in configs and _sha(full) != f.get("sha256"):
                self.log(f"keeping your changed /{f['path']}")
                continue
            rm_ops.append({"kind": "remove", "path": full, "backup": _sibling(full, "old", self.txid)})
        j["ops"] += rm_ops
        self._write_journal(j)
        for op in rm_ops:
            os.rename(op["path"], op["backup"])
        still_used = set()
        removing = {d["name"] for d, _ in installs} | set(removes)
        for path, users in self.db.dir_users().items():
            if users - removing:
                still_used.add(path)
        for path in new_paths:
            if new_paths[path]["type"] == "dir":
                still_used.add(path)
        # Folders go after the backups inside them are deleted (_cleanup).
        j["rmdirs"] = [self.p(f["path"]) for f in sorted(dirs, key=lambda f: f["path"], reverse=True)
                       if f["path"] not in still_used and not self.dpkg.owner(f["path"])]


def verify(root, rec):
    """[(path, problem)] for one installed record."""
    out = []
    config = set(rec.get("config", []))
    for f in rec.get("files", []):
        full = os.path.join(root, f["path"])
        if not os.path.lexists(full):
            out.append((f["path"], "missing"))
            continue
        if f["type"] == "dir":
            if not os.path.isdir(full):
                out.append((f["path"], "not a folder"))
        elif f["type"] == "link":
            if not os.path.islink(full) or os.readlink(full) != f["target"]:
                out.append((f["path"], "link changed"))
        else:
            if os.path.islink(full) or not os.path.isfile(full):
                out.append((f["path"], "not a file"))
                continue
            if _sha(full) != f["sha256"]:
                out.append((f["path"], "changed (configuration)" if f["path"] in config
                            else "changed"))
            elif (os.lstat(full).st_mode & 0o7777) != int(f["mode"], 8):
                out.append((f["path"], "mode changed"))
    return out


def owner_of(root, path, dbobj, dpkg):
    """('ppkg' | 'deb' | None, package) for an absolute or relative path."""
    rel = posixpath.normpath(dpkg.canonical(path))
    for n, rec in dbobj.all().items():
        if any(f["path"] == rel for f in rec.get("files", [])):
            return "ppkg", n
    d = dpkg.owner(rel)
    if d:
        return "deb", d
    return None, None
