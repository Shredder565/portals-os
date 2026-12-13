#!/usr/bin/python3
"""Tests for portals pkg (the Portals package manager).

    python3 portals/tests/pkg/test_pkg.py

No root, no network beyond 127.0.0.1: fake roots in temp folders, a fake dpkg
database, a fake snapshotter and fake action runner, a throwaway signing key
made with openssl, and a local HTTP server.
"""
import contextlib
import functools
import http.server
import io
import json
import os
import shutil
import socketserver
import subprocess
import sys
import tempfile
import threading
import unittest

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
LIB = os.path.join(os.path.dirname(os.path.dirname(HERE)), "lib")
sys.path.insert(0, LIB)

from portals.pkg import (actions as A, archive, cli, db as DB, dpkgdb, guard,  # noqa: E402
                         manager as Mg, manifest as M, repo as R, resolve, sign,
                         transaction as T, updates, version as V)


# ------------------------------------------------------------------ helpers ---
def make_tree(base, files):
    """files: {relpath: bytes | ('link', target) | ('mode', bytes, mode)}"""
    os.makedirs(base, exist_ok=True)
    for rel, content in files.items():
        p = os.path.join(base, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        if isinstance(content, tuple) and content[0] == "link":
            os.symlink(content[1], p)
        elif isinstance(content, tuple) and content[0] == "mode":
            with open(p, "wb") as f:
                f.write(content[1])
            os.chmod(p, content[2])
        else:
            with open(p, "wb") as f:
                f.write(content)
            os.chmod(p, 0o644)
    for top, dirs, _f in os.walk(base):
        for d in dirs:
            os.chmod(os.path.join(top, d), 0o755)


def build_pkg(tmp, name, version, files, out=None, **meta):
    tree = os.path.join(tmp, f"tree-{name}-{version}")
    shutil.rmtree(tree, ignore_errors=True)
    make_tree(tree, files)
    entries = [e for e in archive.scan_tree(tree)
               if not (e["type"] == "dir" and e["path"] in ("usr", "etc", "var", "var/lib", "opt"))]
    doc = {"format": 1, "name": name, "version": version, "arch": meta.pop("arch", "amd64"),
           "files": entries}
    doc.update(meta)
    out = out or tmp
    path = os.path.join(out, M.file_name(doc))
    archive.write(tree, doc, path, mtime=1700000000)
    return path


def fake_dpkg(root, packages):
    """packages: {name: (version, [paths])}; also makes /bin -> usr/bin (merged /usr)."""
    info = os.path.join(root, "var/lib/dpkg/info")
    os.makedirs(info, exist_ok=True)
    status = []
    for name, (ver, paths) in packages.items():
        with open(os.path.join(info, f"{name}.list"), "w") as f:
            f.write("/.\n" + "".join(p + "\n" for p in paths))
        status.append(f"Package: {name}\nStatus: install ok installed\nVersion: {ver}\n")
    with open(os.path.join(root, "var/lib/dpkg/status"), "w") as f:
        f.write("\n".join(status))
    os.makedirs(os.path.join(root, "usr/bin"), exist_ok=True)
    if not os.path.lexists(os.path.join(root, "bin")):
        os.symlink("usr/bin", os.path.join(root, "bin"))


class FakeSnap:
    def __init__(self, fail=False):
        self.calls = []
        self.fail = fail

    def pre(self, d):
        if self.fail:
            from portals.pkg.snapshot import SnapshotError
            raise SnapshotError("no snapper")
        self.calls.append(("pre", d))
        return 41

    def post(self, n, d):
        self.calls.append(("post", n))


class FakeExec(A.Executor):
    def __init__(self, root, fail_on=None):
        self.cmds = []
        self.fail_on = fail_on
        super().__init__(root, log=lambda m: None, runner=self.fake)

    def fake(self, argv):
        self.cmds.append(list(argv))
        if self.fail_on and argv[0] == self.fail_on:
            return 1, "boom"
        if argv[:2] == ["getent", "passwd"]:
            return 2, ""
        return 0, ""


def quiet(*_a):
    pass


# =================================================================== tests ===
class Version(unittest.TestCase):
    def test_order(self):
        seq = ["0.9", "1.0~rc1", "1.0", "1.0-1", "1.0-2", "1.0+b1", "1.0.1", "1.10", "1:0.1"]
        for a, b in zip(seq, seq[1:]):
            self.assertLess(V.compare(a, b), 0, (a, b))
            self.assertGreater(V.compare(b, a), 0, (a, b))
        self.assertEqual(V.compare("1.0-0", "1.0"), 0)
        self.assertTrue(V.satisfies("2.34", ">=", "2.34"))
        self.assertTrue(V.satisfies("2.3", "<<", "2.34"))

    def test_valid(self):
        self.assertTrue(V.valid("668-1"))
        self.assertTrue(V.valid("1:2.0~rc1+dfsg-3"))
        self.assertFalse(V.valid(""))
        self.assertFalse(V.valid("abc"))


class Manifest(unittest.TestCase):
    def base(self, **kw):
        d = {"format": 1, "name": "x", "version": "1.0", "arch": "amd64",
             "files": [{"path": "usr/bin", "type": "dir", "mode": "0755"},
                       {"path": "usr/bin/x", "type": "file", "mode": "0755", "size": 1,
                        "sha256": "a" * 64}]}
        d.update(kw)
        return d

    def test_valid(self):
        m = M.validate(self.base(depends=["deb:libc6 (>= 2.34)", "y | deb:z"]))
        self.assertEqual(m["depends"][0], "deb:libc6 (>= 2.34)")
        self.assertEqual(M.parse_depends("y (>= 1) | deb:z"),
                         [("ppkg", "y", ">=", "1"), ("deb", "z", None, None)])
        self.assertEqual(M.file_name(dict(m, version="1:2.0~rc1+x")), "x_1.2.0.rc1.x_amd64.ppkg")
        self.assertEqual(M.loads(M.dumps(m)), m)

    def test_rejects(self):
        bad = [
            {"format": 2},
            {"name": "Bad Name"},
            {"version": "abc"},
            {"arch": "i386"},
            {"files": [{"path": "/usr/bin/x", "type": "dir"}]},
            {"files": [{"path": "usr/../etc/shadow", "type": "dir"}]},
            {"files": [{"path": "var/lib/dpkg/status", "type": "file", "size": 1, "sha256": "a" * 64}]},
            {"files": [{"path": "boot/vmlinuz", "type": "file", "size": 1, "sha256": "a" * 64}]},
            {"files": [{"path": "usr/bin/x", "type": "file", "size": 1, "sha256": "a" * 64}]},  # no parent
            {"files": [{"path": "usr/x", "type": "fifo"}]},
            {"files": [{"path": "usr/x", "type": "file", "size": 1, "sha256": "zz"}]},
            {"files": [{"path": "usr/x", "type": "file", "size": 1, "sha256": "a" * 64, "mode": "6777"}]},
            {"depends": ["x (>> )"]},
            {"depends": ["deb:Bad"]},
            {"provides": ["deb:y"]},
            {"config": ["usr/bin/x"]},
            {"actions": [{"type": "shell", "run": "rm -rf /"}]},
            {"actions": [{"type": "hook", "run": ["/usr/bin/x"]}]},      # not origin portals
            {"actions": [{"type": "trigger", "name": "whatever"}]},
            {"actions": [{"type": "systemd-enable", "units": ["x; rm -rf /"]}]},
            {"actions": [{"type": "dir", "path": "/usr/x"}]},
        ]
        for b in bad:
            with self.assertRaises(M.ManifestError, msg=b):
                M.validate(self.base(**b))

    def test_hook_own_only(self):
        m = M.validate(self.base(origin="portals",
                                 actions=[{"type": "hook", "run": ["/usr/bin/x", "--setup"]}]))
        self.assertEqual(m["actions"][0]["on"], "install")
        with self.assertRaises(M.ManifestError):
            M.validate(self.base(origin="portals", actions=[{"type": "hook", "run": ["/bin/sh", "-c", "x"]}]))


class Archive(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_roundtrip_and_reproducible(self):
        files = {"usr/bin/hello": ("mode", b"#!/bin/sh\necho hi\n", 0o755),
                 "usr/share/doc/hello/README": b"hello\n", "usr/bin/hi": ("link", "hello")}
        a = build_pkg(self.tmp, "hello", "1.0", files)
        os.makedirs(os.path.join(self.tmp, "again"))
        b = build_pkg(self.tmp, "hello", "1.0", files, out=os.path.join(self.tmp, "again"))
        self.assertEqual(archive.sha256_file(a), archive.sha256_file(b))
        ar = archive.Archive(a)
        self.assertEqual(ar.manifest()["name"], "hello")
        seen = {e["path"]: e["type"] for e, _ti, _f in ar.members()}
        self.assertEqual(seen["usr/bin/hi"], "link")
        self.assertEqual(seen["usr/share/doc/hello"], "dir")
        out = subprocess.run(["tar", "-tJvf", a], capture_output=True, text=True).stdout
        self.assertIn(".ppkg/manifest.json", out.splitlines()[0])
        self.assertIn("root/root", out)

    def test_extra_member_rejected(self):
        import tarfile
        p = build_pkg(self.tmp, "hello", "1.0", {"usr/bin/hello": b"x"})
        with tarfile.open(p, "r:xz") as t:
            members = [(m, t.extractfile(m).read() if m.isreg() else None) for m in t.getmembers()]
        evil = os.path.join(self.tmp, "evil.ppkg")
        with tarfile.open(evil, "w:xz") as t:
            for m, data in members:
                t.addfile(m, io.BytesIO(data) if data is not None else None)
            ti = tarfile.TarInfo("etc/cron.d/evil")
            ti.size = 1
            t.addfile(ti, io.BytesIO(b"x"))
        with self.assertRaises(archive.ArchiveError):
            list(archive.Archive(evil).members())


class Resolver(unittest.TestCase):
    def e(self, name, ver, **kw):
        d = {"name": name, "version": ver, "arch": "amd64", "depends": [], "provides": [],
             "conflicts": []}
        d.update(kw)
        return d

    def test_chain_and_order(self):
        avail = [self.e("a", "1", depends=["b (>= 2)", "deb:libc6"]),
                 self.e("b", "1"), self.e("b", "2", depends=["c | d"]), self.e("d", "1")]
        order = resolve.resolve(["a"], avail, {}, {"libc6": "2.41"})
        self.assertEqual([(x["name"], x["version"]) for x in order], [("d", "1"), ("b", "2"), ("a", "1")])

    def test_missing_deb(self):
        with self.assertRaises(resolve.ResolveError) as cm:
            resolve.resolve(["a"], [self.e("a", "1", depends=["deb:libfoo1"])], {}, {})
        self.assertIn("sudo apt install libfoo1", str(cm.exception))

    def test_missing_and_conflict(self):
        with self.assertRaises(resolve.ResolveError):
            resolve.resolve(["a"], [self.e("a", "1", depends=["nothere"])], {}, {})
        installed = {"old": self.e("old", "1")}
        with self.assertRaises(resolve.ResolveError) as cm:
            resolve.resolve(["new"], [self.e("new", "1", conflicts=["old"])], installed, {})
        self.assertIn("conflicts", str(cm.exception))
        with self.assertRaises(resolve.ResolveError):
            resolve.resolve(["new"], [self.e("new", "1", conflicts=["deb:old"])], {}, {"old": "1"})

    def test_provides_and_installed(self):
        avail = [self.e("app", "1", depends=["pager"]), self.e("less", "1", provides=["pager"])]
        self.assertEqual([x["name"] for x in resolve.resolve(["app"], avail, {}, {})], ["less", "app"])
        inst = {"less": self.e("less", "1", provides=["pager"])}
        self.assertEqual([x["name"] for x in resolve.resolve(["app"], avail, inst, {})], ["app"])
        self.assertEqual(resolve.resolve(["less"], avail, inst, {}), [])

    def test_upgrade_breaking_installed(self):
        inst = {"lib": self.e("lib", "1"), "app": self.e("app", "1", depends=["lib (<< 2)"])}
        avail = [self.e("lib", "2")]
        reqs = resolve.upgrades(avail, inst)
        self.assertEqual(reqs, ["lib (= 2)"])
        with self.assertRaises(resolve.ResolveError) as cm:
            resolve.resolve(reqs, avail, inst, {})
        self.assertIn("app (installed) would break", str(cm.exception))

    def test_removal_blockers(self):
        inst = {"lib": self.e("lib", "1"), "app": self.e("app", "1", depends=["lib"])}
        self.assertTrue(resolve.removal_blockers(["lib"], inst, {}))
        self.assertFalse(resolve.removal_blockers(["app", "lib"], inst, {}))


class Dpkg(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp()
        fake_dpkg(self.root, {"coreutils": ("9.7-3", ["/bin", "/bin/ls", "/usr/share/doc/coreutils"]),
                              "bash": ("5.2-1", ["/usr/bin/bash"])})
        with open(os.path.join(self.root, "var/lib/dpkg/diversions"), "w") as f:
            f.write("/usr/bin/x\n/usr/bin/x.distrib\nfoo\n")

    def tearDown(self):
        shutil.rmtree(self.root)

    def test_owner_merged_usr(self):
        d = dpkgdb.DpkgDb(self.root)
        self.assertEqual(d.owner("usr/bin/ls"), "coreutils")     # listed as /bin/ls
        self.assertEqual(d.owner("/bin/bash"), "bash")
        self.assertEqual(d.owner("usr/bin/x.distrib"), "foo (diversion)")
        self.assertIsNone(d.owner("usr/bin/less"))
        self.assertEqual(d.installed()["bash"], "5.2-1")

    def test_handover_commands(self):
        calls = []

        def run(argv, input=None):
            calls.append(argv)
            if argv[0] == "dpkg-deb":
                os.makedirs(os.path.dirname(argv[-1]), exist_ok=True)
                with open(os.path.join(argv[-2], "DEBIAN/control")) as f:
                    calls.append(f.read())
            return 0
        dpkgdb.handover("portals", "0.3.0", self.root, run)
        self.assertEqual(calls[0][0], "dpkg-deb")
        self.assertIn("Version: 0.3.0+ppkg", calls[1])
        self.assertEqual(calls[2][:3], ["dpkg", "--force-confold", f"--root={self.root}"])
        self.assertEqual(calls[3], ["dpkg", f"--root={self.root}", "--set-selections"])


class Transactions(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.root = os.path.join(self.tmp, "root")
        os.makedirs(self.root)
        fake_dpkg(self.root, {"coreutils": ("9.7", ["/usr/bin", "/bin/ls", "/usr/share", "/usr/share/doc"]),
                              "libc6": ("2.41", ["/usr/lib/x86_64-linux-gnu/libc.so.6"]),
                              "portals": ("0.2.0", ["/usr/bin/portals"])})
        with open(os.path.join(self.root, "usr/bin/ls"), "w") as f:
            f.write("ls")
        self.snap = FakeSnap()
        self.ex = FakeExec(self.root)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def mgr(self, **kw):
        kw.setdefault("snapshotter", self.snap)
        kw.setdefault("executor", self.ex)
        return Mg.Manager(self.root, log=quiet, keys=[], **kw)

    def hello(self, ver, extra=None, **meta):
        files = {"usr/bin/hello": ("mode", f"hello {ver}\n".encode(), 0o755),
                 "usr/share/doc/hello/README": b"readme\n",
                 "etc/hello.conf": f"conf {ver}\n".encode()}
        files.update(extra or {})
        meta.setdefault("depends", ["deb:libc6 (>= 2.34)"])
        meta.setdefault("config", ["etc/hello.conf"])
        meta.setdefault("actions", [{"type": "systemd-enable", "units": ["hello.service"]},
                                    {"type": "trigger", "name": "ldconfig"}])
        return build_pkg(self.tmp, "hello", ver, files, **meta)

    def read(self, rel):
        with open(os.path.join(self.root, rel)) as f:
            return f.read()

    def test_install_upgrade_remove(self):
        m = self.mgr()
        m.install([self.hello("1.0")])
        self.assertEqual(self.read("usr/bin/hello"), "hello 1.0\n")
        self.assertEqual(os.stat(os.path.join(self.root, "usr/bin/hello")).st_mode & 0o777, 0o755)
        self.assertEqual(self.snap.calls[0][0], "pre")
        self.assertIn(["systemctl", "enable", "hello.service"], self.ex.cmds)
        self.assertIn(["ldconfig"], self.ex.cmds)
        self.assertEqual(T.verify(self.root, m.db.get("hello")), [])
        self.assertEqual(m.db.get("hello")["installed"]["reason"], "explicit")
        # the user edits the configuration file; upgrade keeps it
        with open(os.path.join(self.root, "etc/hello.conf"), "w") as f:
            f.write("mine\n")
        self.ex.cmds.clear()
        m.install([self.hello("2.0", extra={"usr/bin/hello2": b"2"},
                              actions=[{"type": "trigger", "name": "ldconfig"}])])
        self.assertEqual(self.read("usr/bin/hello"), "hello 2.0\n")
        self.assertEqual(self.read("etc/hello.conf"), "mine\n")
        self.assertEqual(self.read("etc/hello.conf.ppkg-new"), "conf 2.0\n")
        self.assertIn(["systemctl", "disable", "hello.service"], self.ex.cmds)   # action gone
        self.assertEqual(m.db.get("hello")["version"], "2.0")
        self.assertEqual([p for p, _w in T.verify(self.root, m.db.get("hello"))], ["etc/hello.conf"])
        # no stray temp or backup files
        leftovers = [f for _t, _d, fs in os.walk(self.root) for f in fs if f.startswith(".ppkg-")]
        self.assertEqual(leftovers, [])
        self.assertFalse(os.path.exists(m.db.journal))
        # remove: package files gone, user-changed config kept, shared folders kept
        m.remove(["hello"])
        self.assertFalse(os.path.exists(os.path.join(self.root, "usr/bin/hello")))
        self.assertFalse(os.path.exists(os.path.join(self.root, "usr/share/doc/hello")))
        self.assertTrue(os.path.isdir(os.path.join(self.root, "usr/share/doc")))
        self.assertTrue(os.path.isdir(os.path.join(self.root, "usr/bin")))
        self.assertEqual(self.read("etc/hello.conf"), "mine\n")
        self.assertIsNone(m.db.get("hello"))

    def test_upgrade_removes_dropped_files(self):
        m = self.mgr()
        m.install([self.hello("1.0", extra={"usr/share/hello/old.txt": b"old"})])
        m.install([self.hello("2.0")])
        self.assertFalse(os.path.exists(os.path.join(self.root, "usr/share/hello")))

    def test_dpkg_conflict(self):
        p = build_pkg(self.tmp, "evil", "1", {"usr/bin/ls": b"not ls"})
        with self.assertRaises(Mg.PkgError) as cm:
            self.mgr().install([p])
        self.assertIn("belongs to the Debian package coreutils", str(cm.exception))
        self.assertEqual(self.read("usr/bin/ls"), "ls")
        self.assertEqual(self.snap.calls, [])   # refused before any snapshot

    def test_ppkg_conflict_and_unowned(self):
        m = self.mgr()
        m.install([self.hello("1.0")])
        p = build_pkg(self.tmp, "other", "1", {"usr/bin/hello": b"x"})
        with self.assertRaises(Mg.PkgError) as cm:
            m.install([p])
        self.assertIn("belongs to the package hello", str(cm.exception))
        with open(os.path.join(self.root, "usr/bin/stray"), "w") as f:
            f.write("stray")
        p = build_pkg(self.tmp, "stray", "1", {"usr/bin/stray": b"different"})
        with self.assertRaises(Mg.PkgError) as cm:
            m.install([p])
        self.assertIn("belongs to no package", str(cm.exception))
        same = build_pkg(self.tmp, "stray", "2", {"usr/bin/stray": b"stray"})
        m.install([same])    # identical content: adopted
        self.assertEqual(m.db.get("stray")["version"], "2")
        m2 = self.mgr(force_overwrite=True)
        p = build_pkg(self.tmp, "stray", "3", {"usr/bin/stray": b"different"})
        m2.install([p])
        self.assertEqual(self.read("usr/bin/stray"), "different")

    def test_rollback_on_action_failure(self):
        m = self.mgr()
        m.install([self.hello("1.0")])
        before = {r: self.read(r) for r in ("usr/bin/hello", "etc/hello.conf")}
        ex = FakeExec(self.root, fail_on="update-alternatives")
        m = self.mgr(executor=ex)
        p = self.hello("2.0", extra={"usr/bin/new": b"new"},
                       actions=[{"type": "alternative", "name": "hello", "link": "/usr/bin/hi",
                                 "path": "/usr/bin/hello", "priority": 5}])
        with self.assertRaises(Mg.PkgError):
            m.install([p])
        self.assertEqual({r: self.read(r) for r in before}, before)
        self.assertFalse(os.path.exists(os.path.join(self.root, "usr/bin/new")))
        self.assertEqual(m.db.get("hello")["version"], "1.0")
        leftovers = [f for _t, _d, fs in os.walk(self.root) for f in fs if f.startswith(".ppkg-")]
        self.assertEqual(leftovers, [])
        self.assertFalse(os.path.exists(m.db.journal))

    def test_rollback_on_damaged_payload(self):
        m = self.mgr()
        m.install([self.hello("1.0")])
        p = self.hello("2.0")
        # corrupt one file's bytes inside the archive: rebuild with a lying manifest
        doc = archive.Archive(p).manifest()
        for f in doc["files"]:
            if f["path"] == "usr/bin/hello":
                f["sha256"] = "0" * 64
        tree = os.path.join(self.tmp, "tree-hello-2.0")
        bad = os.path.join(self.tmp, "bad.ppkg")
        archive.write(tree, doc, bad)
        with self.assertRaises(Mg.PkgError) as cm:
            m.install([bad])
        self.assertIn("damaged", str(cm.exception))
        self.assertEqual(self.read("usr/bin/hello"), "hello 1.0\n")

    def test_crash_recovery(self):
        """A transaction killed half-way through the commit is undone next time."""
        m = self.mgr()
        m.install([self.hello("1.0")])
        p = self.hello("2.0", extra={"usr/bin/new": b"new"})
        tx = m.transaction()
        doc = archive.Archive(p).manifest()
        orig = tx._commit

        def crash(installs, removes, j):
            # place the first two files, then "lose power"
            puts = [op for op in j["ops"] if op["kind"] == "put"]
            j["ops"] = [op for op in j["ops"] if op["kind"] != "put"] + puts
            for op in puts[:2]:
                if os.path.lexists(op["path"]):
                    op["backup"] = T._sibling(op["path"], "old", tx.txid)
                    tx._write_journal(j)
                    os.link(op["path"], op["backup"], follow_symlinks=False)
                os.replace(op["tmp"], op["path"])
            raise SystemExit("power cut")
        tx._commit = crash
        tx._rollback = lambda j: None   # the process died: no in-process rollback
        with self.assertRaises(BaseException):
            tx.run([(doc, p)])
        self.assertTrue(os.path.exists(m.db.journal))
        tx._commit = orig
        self.assertTrue(self.mgr().recover())
        self.assertEqual(self.read("usr/bin/hello"), "hello 1.0\n")
        self.assertFalse(os.path.exists(os.path.join(self.root, "usr/bin/new")))
        leftovers = [f for _t, _d, fs in os.walk(self.root) for f in fs if f.startswith(".ppkg-")]
        self.assertEqual(leftovers, [])
        self.assertEqual(T.verify(self.root, self.mgr().db.get("hello")), [])

    def test_snapshot_required(self):
        m = self.mgr(snapshotter=FakeSnap(fail=True))
        with self.assertRaises(Exception):
            m.install([self.hello("1.0")])
        self.assertFalse(os.path.exists(os.path.join(self.root, "usr/bin/hello")))
        # the real root without a Snapper configuration is refused unless --no-snapshot
        from portals.pkg import snapshot as S
        saved = S.default
        S.default = lambda root: None
        try:
            with self.assertRaises(Mg.PkgError):
                Mg.Manager("/", log=quiet, keys=[]).snapshotter()
            self.assertIsInstance(Mg.Manager("/", log=quiet, keys=[], no_snapshot=True).snapshotter(),
                                  S.NoSnapshot)
        finally:
            S.default = saved

    def test_handover(self):
        calls = []
        m = self.mgr(handover_runner=lambda argv, input=None: calls.append(argv) or 0)
        p = build_pkg(self.tmp, "portals", "0.3.0", {"usr/bin/portals": b"new portals"},
                      replaces_deb=["portals"])
        m.install([p])
        self.assertEqual(self.read("usr/bin/portals"), "new portals")
        self.assertTrue(any(c[0] == "dpkg" for c in calls))

    def test_deferred_actions(self):
        m = self.mgr(executor=None, defer_actions=True)
        m.install([self.hello("1.0")])
        d = json.load(open(m.db.deferred))
        self.assertIn([["systemctl", "enable", "hello.service"], True], d["cmds"])
        self.assertEqual(d["triggers"], ["ldconfig"])
        ex = FakeExec(self.root)
        self.assertEqual(A.Deferred(m.db.deferred).replay(ex), 2)
        self.assertIn(["ldconfig"], ex.cmds)
        self.assertFalse(os.path.exists(m.db.deferred))

    def test_internal_actions(self):
        ex = FakeExec(self.root)
        os.makedirs(os.path.join(self.root, "usr/share/x"))
        with open(os.path.join(self.root, "usr/share/x/default.conf"), "w") as f:
            f.write("default")
        a1 = {"type": "dir", "path": "/var/lib/x/data", "mode": "1777", "owner": "root", "group": "root"}
        a2 = {"type": "default-config", "path": "/etc/x/x.conf", "from": "/usr/share/x/default.conf"}
        a3 = {"type": "sysuser", "name": "xuser", "home": "/var/lib/x", "shell": "/usr/sbin/nologin",
              "comment": "x", "groups": ["video"]}
        cmds = A.install_commands(a1) + A.install_commands(a2) + A.install_commands(a3)
        ex.run(cmds)
        self.assertEqual(os.stat(os.path.join(self.root, "var/lib/x/data")).st_mode & 0o7777, 0o1777)
        self.assertEqual(self.read("etc/x/x.conf"), "default")
        with open(os.path.join(self.root, "etc/x/x.conf"), "w") as f:
            f.write("mine")
        ex.run(A.install_commands(a2))
        self.assertEqual(self.read("etc/x/x.conf"), "mine")
        self.assertTrue(any(c[0] == "useradd" and c[-1] == "xuser" for c in ex.cmds))


class Snapper(unittest.TestCase):
    def test_pre_post_with_boot_snapshots(self):
        from portals.pkg import snapshot as S
        tmp = tempfile.mkdtemp()
        try:
            os.makedirs(os.path.join(tmp, "42", "snapshot"))
            with open(os.path.join(tmp, "42", "info.xml"), "w") as f:
                f.write("<snapshot><type>pre</type><num>42</num><date>2026-12-12 10:00:00</date>"
                        "<description>before portals pkg</description></snapshot>")
            calls = []

            def run(argv):
                calls.append(argv)
                return (0, "42\n") if "pre" in argv else (0, "")
            s = S.Snapper(run, tmp)
            self.assertEqual(s.pre("portals pkg install x"), 42)
            s.post(42, "portals pkg install x")
            self.assertIn("--pre-number", calls[1])
            with self.assertRaises(S.SnapshotError):      # snapper said 43, it is not there
                S.Snapper(lambda argv: (0, "43\n"), tmp).pre("x")
            with self.assertRaises(S.SnapshotError):
                S.Snapper(lambda argv: (1, "no"), tmp).pre("x")
        finally:
            shutil.rmtree(tmp)


class Signatures(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.priv, cls.pub = os.path.join(cls.tmp, "k.pem"), os.path.join(cls.tmp, "k.pub.pem")
        sign.generate(cls.priv, cls.pub)          # throwaway key, only for this test
        cls.priv2, cls.pub2 = os.path.join(cls.tmp, "k2.pem"), os.path.join(cls.tmp, "k2.pub.pem")
        sign.generate(cls.priv2, cls.pub2)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp)

    def test_sign_verify(self):
        sig = sign.sign(b"index", self.priv)
        self.assertEqual(len(sig), 64)
        self.assertEqual(sign.verify(b"index", sig, [self.pub2, self.pub]), self.pub)
        with self.assertRaises(sign.SignatureError):
            sign.verify(b"index!", sig, [self.pub])
        with self.assertRaises(sign.SignatureError):
            sign.verify(b"index", sig, [self.pub2])
        with self.assertRaises(sign.SignatureError):
            sign.verify(b"index", sig, [])

    def test_trusted_keys(self):
        root = os.path.join(self.tmp, "root")
        os.makedirs(os.path.join(root, "usr/share/portals/pkg/keys"))
        shutil.copy(self.pub, os.path.join(root, "usr/share/portals/pkg/keys/repo.pem"))
        with open(os.path.join(root, "usr/share/portals/pkg/keys/placeholder.pem"), "w") as f:
            f.write("# no key yet\n")
        self.assertEqual([os.path.basename(k) for k in sign.trusted_keys(root)], ["repo.pem"])


class RangeHandler(http.server.SimpleHTTPRequestHandler):
    """Static files with Range support; can drop connections and count hits."""
    hits = []
    cut_once = set()

    def log_message(self, *a):
        pass

    def do_GET(self):
        RangeHandler.hits.append((self.path, self.headers.get("Range")))
        path = self.translate_path(self.path)
        if not os.path.isfile(path):
            self.send_error(404)
            return
        with open(path, "rb") as f:
            data = f.read()
        start = 0
        rng = self.headers.get("Range")
        if rng and rng.startswith("bytes="):
            start = int(rng[6:].split("-")[0])
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {start}-{len(data) - 1}/{len(data)}")
        else:
            self.send_response(200)
        body = data[start:]
        if self.path in RangeHandler.cut_once and not rng:
            RangeHandler.cut_once.discard(self.path)
            body = body[:len(body) // 2]          # the connection drops half-way
            self.send_header("Content-Length", str(len(data) - start))
            self.end_headers()
            self.wfile.write(body)
            self.wfile.flush()
            self.connection.shutdown(2)
            return
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class Repo(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.www = os.path.join(cls.tmp, "www")
        os.makedirs(cls.www)
        cls.priv, cls.pub = os.path.join(cls.tmp, "k.pem"), os.path.join(cls.tmp, "k.pub.pem")
        sign.generate(cls.priv, cls.pub)
        handler = functools.partial(RangeHandler, directory=cls.www)
        socketserver.TCPServer.allow_reuse_address = True
        cls.httpd = socketserver.ThreadingTCPServer(("127.0.0.1", 0), handler)
        cls.port = cls.httpd.server_address[1]
        cls.thread = threading.Thread(target=cls.httpd.serve_forever, daemon=True)
        cls.thread.start()
        cls.url = f"http://127.0.0.1:{cls.port}"
        os.environ["no_proxy"] = os.environ["NO_PROXY"] = "127.0.0.1,localhost"

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()
        cls.httpd.server_close()
        shutil.rmtree(cls.tmp)

    def publish(self, tag, pkgs, serial, prev=None, sign_with=None):
        d = os.path.join(self.www, tag)
        os.makedirs(d, exist_ok=True)
        entries = list(prev or [])
        for p in pkgs:
            shutil.copy(p, d)
            entries.append(R.entry_for(os.path.join(d, os.path.basename(p)),
                                       archive.Archive(p).manifest()))
        data = R.make_index(entries, serial, "2026-12-12T00:00:00Z")
        with open(os.path.join(d, "index.json"), "wb") as f:
            f.write(data)
        with open(os.path.join(d, "index.json.sig"), "wb") as f:
            f.write(sign.sign(data, sign_with or self.priv))
        return entries

    def setUp(self):
        self.root = tempfile.mkdtemp(dir=self.tmp)
        fake_dpkg(self.root, {"libc6": ("2.41", [])})
        RangeHandler.hits.clear()

    def client(self, sources, **kw):
        return R.Client(self.root, sources=sources, keys=[self.pub], log=quiet, **kw)

    def test_refresh_mirror_fallback_and_install(self):
        pk = os.path.join(self.tmp, "pk1")
        os.makedirs(pk, exist_ok=True)
        a = build_pkg(pk, "liba", "1.0", {"usr/lib/liba.so": b"a" * 5000})
        b = build_pkg(pk, "app", "1.0", {"usr/bin/app": b"app"}, depends=["liba", "deb:libc6"])
        self.publish("repo-1", [a, b], 1)
        c = self.client([f"{self.url}/nothere/", f"{self.url}/repo-1/"])
        doc = c.refresh()
        self.assertEqual(doc["serial"], 1)
        self.assertEqual(c.index()["serial"], 1)
        m = Mg.Manager(self.root, log=quiet, keys=[self.pub], snapshotter=FakeSnap(),
                       executor=FakeExec(self.root), sources=[f"{self.url}/repo-1/"])
        m.install(["app"])
        self.assertEqual(sorted(m.db.all()), ["app", "liba"])
        self.assertEqual(m.db.get("liba")["installed"]["reason"], "dependency")

    def test_bad_signature_and_rollback_serial(self):
        pk = os.path.join(self.tmp, "pk2")
        os.makedirs(pk, exist_ok=True)
        a = build_pkg(pk, "liba", "1.0", {"usr/lib/liba.so": b"a"})
        evil_priv, evil_pub = os.path.join(self.tmp, "e.pem"), os.path.join(self.tmp, "e.pub")
        sign.generate(evil_priv, evil_pub)
        self.publish("evil", [a], 9, sign_with=evil_priv)
        with self.assertRaises(R.RepoError):
            self.client([f"{self.url}/evil/"]).refresh()
        self.publish("r5", [a], 5)
        self.publish("r3", [a], 3)
        self.client([f"{self.url}/r5/"]).refresh()
        with self.assertRaises(R.RepoError) as cm:
            self.client([f"{self.url}/r3/"]).refresh()
        self.assertIn("older", str(cm.exception))

    def test_resume_and_checksum(self):
        pk = os.path.join(self.tmp, "pk3")
        os.makedirs(pk, exist_ok=True)
        big = build_pkg(pk, "big", "1.0", {"usr/share/big/data": os.urandom(300000)})
        self.publish("repo-7", [big], 7)
        c = self.client([f"{self.url}/repo-7/"])
        c.refresh()
        e = c.index()["packages"][0]
        RangeHandler.cut_once.add(f"/repo-7/{e['file']}")
        with self.assertRaises(R.RepoError):
            c.fetch(e)            # first try is cut off half-way ...
        part = os.path.join(c.db.cache, e["file"] + ".part")
        self.assertTrue(0 < os.path.getsize(part) < e["size"])
        path = c.fetch(e)         # ... the second resumes with a Range request
        self.assertEqual(archive.sha256_file(path), e["sha256"])
        self.assertTrue(any(r and r.startswith("bytes=") for _p, r in RangeHandler.hits))
        # tampered file in the cache is noticed and fetched again
        with open(path, "r+b") as f:
            f.write(b"XX")
        self.assertEqual(archive.sha256_file(c.fetch(e)), e["sha256"])

    def test_relative_urls_and_github(self):
        pk = os.path.join(self.tmp, "pk4")
        os.makedirs(pk, exist_ok=True)
        a = build_pkg(pk, "liba", "1.0", {"usr/lib/liba.so": b"a"})
        prev = self.publish("gh/repo-1", [a], 1)
        carried = [dict(prev[0], url="../repo-1/" + prev[0]["file"])]
        b = build_pkg(pk, "libb", "1.0", {"usr/lib/libb.so": b"b"})
        self.publish("gh/repo-2", [b], 2, prev=carried)
        rels = [{"tag_name": t, "assets": [{"name": "index.json"}, {"name": "index.json.sig"}]}
                for t in ("repo-1", "repo-2")] + [{"tag_name": "portals-9", "assets": []}]
        base = R.github_base("github:o/r", rels)
        self.assertTrue(base.endswith("/releases/download/repo-2/"))
        c = self.client([f"{self.url}/gh/repo-2/"])
        c.refresh()
        e = next(x for x in c.index()["packages"] if x["name"] == "liba")
        self.assertEqual(archive.sha256_file(c.fetch(e)), e["sha256"])
        self.assertIn("/gh/repo-1/", RangeHandler.hits[-1][0])


class Guard(unittest.TestCase):
    def test_guard(self):
        tmp = tempfile.mkdtemp()
        try:
            root = os.path.join(tmp, "root")
            os.makedirs(root)
            fake_dpkg(root, {})
            m = Mg.Manager(root, log=quiet, keys=[], snapshotter=FakeSnap(), executor=FakeExec(root))
            m.install([build_pkg(tmp, "hello", "1", {"usr/bin/hello": b"x"})])
            lists = {"/c/hello-deb.deb": ["./usr/bin/hello", "./usr/share/doc/x"],
                     "/c/fine.deb": ["./usr/bin/other"], "/c/merged.deb": ["./bin/hello"]}
            self.assertEqual(guard.check(["/c/fine.deb"], root, lists.get), [])
            self.assertEqual(guard.check(["/c/merged.deb"], root, lists.get),
                             [("/c/merged.deb", "usr/bin/hello", "hello")])
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                rc = guard.main(["--apt"], root, io.StringIO("/c/fine.deb\n/c/hello-deb.deb\n"), lists.get)
            self.assertEqual(rc, 1)
            self.assertIn("portals pkg remove hello", err.getvalue())
        finally:
            shutil.rmtree(tmp)


class Cli(unittest.TestCase):
    def test_cli_root_install_files_owns_verify_remove(self):
        tmp = tempfile.mkdtemp()
        try:
            root = os.path.join(tmp, "root")
            os.makedirs(root)
            fake_dpkg(root, {"coreutils": ("9", ["/bin/ls"])})
            p = build_pkg(tmp, "hello", "1.0", {"usr/bin/hello": ("mode", b"hi", 0o755)},
                          actions=[{"type": "trigger", "name": "ldconfig"}])

            def run(*args):
                out = io.StringIO()
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                    rc = cli.main(list(args) + ["--root", root])
                return rc, out.getvalue()
            self.assertEqual(run("install", p)[0], 0)
            rc, out = run("list", "--json")
            self.assertEqual(json.loads(out)["hello"]["version"], "1.0")
            self.assertIn("/usr/bin/hello", run("files", "hello")[1])
            self.assertIn("hello (Portals package)", run("owns", "/usr/bin/hello")[1])
            self.assertIn("coreutils (Debian package)", run("owns", "/bin/ls")[1])
            self.assertEqual(run("verify")[0], 0)
            with open(os.path.join(root, "usr/bin/hello"), "w") as f:
                f.write("changed")
            rc, out = run("verify")
            self.assertEqual(rc, 1)
            self.assertIn("/usr/bin/hello changed", out)
            self.assertTrue(os.path.exists(os.path.join(root, DB.DB_DIR, "deferred.json")))
            self.assertEqual(run("remove", "hello")[0], 0)
            self.assertEqual(run("list")[1].strip(), "no Portals packages installed")
            self.assertEqual(run("bogus")[0], 2)
        finally:
            shutil.rmtree(tmp)


class UpdatesHook(unittest.TestCase):
    def test_download_and_install(self):
        tmp = tempfile.mkdtemp()
        try:
            root = os.path.join(tmp, "root")
            os.makedirs(root)
            fake_dpkg(root, {})
            m = Mg.Manager(root, log=quiet, keys=[], snapshotter=FakeSnap(), executor=FakeExec(root))
            self.assertIsNone(updates.download(root, quiet, manager=m))   # nothing installed
            m.install([build_pkg(tmp, "portals", "1", {"usr/bin/portals": b"1"})])
            self.assertEqual(updates.handed_over(root), {"portals"})
            new = build_pkg(tmp, "portals", "2", {"usr/bin/portals": b"2"})
            entry = R.entry_for(new, archive.Archive(new).manifest())

            class FakeClient:
                def refresh(self):
                    pass

                def index(self):
                    return {"packages": [entry]}

                def fetch(self, e):
                    return new
            m.client = FakeClient()
            item = updates.download(root, quiet, manager=m)
            self.assertEqual(item["packages"], [{"name": "portals", "from": "1", "to": "2"}])
            self.assertTrue(updates.install(root, item, quiet, manager=m))
            with open(os.path.join(root, "usr/bin/portals")) as f:
                self.assertEqual(f.read(), "2")
        finally:
            shutil.rmtree(tmp)


if __name__ == "__main__":
    unittest.main(verbosity=2)
