#!/usr/bin/python3
"""Tests for the Portals base builder and repository tools (no network, no root).

    python3 base/tests/test_build.py
"""
import gzip
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))
TOOLS = os.path.join(TOP, "base", "tools")
sys.path.insert(0, os.path.join(TOP, "portals", "lib"))
sys.path.insert(0, TOOLS)

import build  # noqa: E402
import repo as repotool  # noqa: E402
from portals.pkg import archive, repo as R  # noqa: E402

HELLO_C = b"""#include <stdio.h>
int main(void) { puts("hello from a ppkg"); return 0; }
"""
MAKEFILE = b"""hello: hello.c
\t$(CC) $(CFLAGS) -o hello hello.c
install: hello
\tinstall -D -m 755 hello $(DESTDIR)/usr/bin/hello
\tinstall -D -m 644 hello.1 $(DESTDIR)/usr/share/man/man1/hello.1
\tln -s hello.1 $(DESTDIR)/usr/share/man/man1/hi.1
\tinstall -D -m 644 junk.txt $(DESTDIR)/usr/share/info/dir
"""


def source_tarball(path):
    """A tiny upstream-style source tarball, made the same way every time."""
    with tarfile.open(path, "w:gz", format=tarfile.GNU_FORMAT) as t:
        for name, data in (("hello-1.0/hello.c", HELLO_C), ("hello-1.0/Makefile", MAKEFILE),
                           ("hello-1.0/hello.1", b".TH HELLO 1\n"), ("hello-1.0/junk.txt", b"x")):
            ti = tarfile.TarInfo(name)
            ti.size = len(data)
            ti.mtime = 1700000000
            t.addfile(ti, io.BytesIO(data))
    return archive.sha256_file(path)


class Builder(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        src = os.path.join(self.tmp, "hello-1.0.tar.gz")
        sha = source_tarball(src)
        self.recipe = os.path.join(self.tmp, "recipes", "hello")
        os.makedirs(self.recipe)
        with open(os.path.join(self.recipe, "recipe.toml"), "w") as f:
            f.write(f"""
[package]
name = "hello"
version = "1.0-1"
arch = "amd64"
summary = "test program"
depends = ["deb:libc6"]
source_date_epoch = 1700000000

[source]
url = "file:///nonexistent/hello-1.0.tar.gz"
mirrors = ["file://{src}"]
sha256 = "{sha}"

[build]
env = {{ CFLAGS = "-O2 -g0 -ffile-prefix-map=/tmp/ppkg-build-hello=/build" }}
steps = ["make", 'make install DESTDIR="$DESTDIR"', 'test "$PPKG_VERSION" = 1.0-1']

[files]
exclude = ["usr/share/info", "usr/share/info/*"]

[[actions]]
type = "trigger"
name = "ldconfig"
""")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_reproducible_and_contents(self):
        sources = os.path.join(self.tmp, "sources")
        a = build.build(self.recipe, os.path.join(self.tmp, "a"), sources=sources)
        b = build.build(self.recipe, os.path.join(self.tmp, "b"), sources=sources)
        self.assertEqual(archive.sha256_file(a), archive.sha256_file(b))
        self.assertEqual(os.path.basename(a), "hello_1.0-1_amd64.ppkg")
        doc = archive.Archive(a).manifest()
        paths = {f["path"]: f for f in doc["files"]}
        self.assertIn("usr/bin/hello", paths)
        self.assertEqual(paths["usr/bin/hello"]["mode"], "0755")
        self.assertIn("usr/share/man/man1/hello.1.gz", paths)          # man pages compressed
        self.assertEqual(paths["usr/share/man/man1/hi.1.gz"]["target"], "hello.1.gz")
        self.assertNotIn("usr/share/info/dir", paths)                    # excluded
        self.assertNotIn("usr", paths)                                   # system folders not owned
        self.assertEqual(doc["build"]["source_date_epoch"], 1700000000)
        self.assertEqual(doc["actions"], [{"type": "trigger", "name": "ldconfig"}])
        # the man page inside is a reproducible gzip (mtime 0)
        for e, _ti, f in archive.Archive(a).members():
            if e["path"] == "usr/share/man/man1/hello.1.gz":
                data = f.read()
                self.assertEqual(data[4:8], b"\0\0\0\0")
                self.assertEqual(gzip.decompress(data), b".TH HELLO 1\n")
        # a different SOURCE_DATE_EPOCH changes the archive (times are in it)
        c = build.build(self.recipe, os.path.join(self.tmp, "c"), sources=sources, sde=1700000001)
        self.assertNotEqual(archive.sha256_file(a), archive.sha256_file(c))

    def test_bad_recipes(self):
        bad = os.path.join(self.tmp, "bad")
        os.makedirs(bad)
        for text in ('[package]\nname="x"\n',
                     '[package]\nname="x"\nversion="1"\narch="all"\n[source]\nurl="http://x"\n'
                     '[build]\nsteps=["true"]\n',
                     '[package]\nname="x"\nversion="1"\narch="all"\n[source]\nrepo=["portals"]\n'):
            with open(os.path.join(bad, "recipe.toml"), "w") as f:
                f.write(text)
            with self.assertRaises(build.BuildError):
                build.load_recipe(bad)

    def test_wrong_checksum(self):
        with open(os.path.join(self.recipe, "recipe.toml")) as f:
            text = f.read()
        with open(os.path.join(self.recipe, "recipe.toml"), "w") as f:
            f.write(text.replace(text.split('sha256 = "')[1][:64], "0" * 64))
        with self.assertRaises(build.BuildError):
            build.build(self.recipe, os.path.join(self.tmp, "x"), sources=os.path.join(self.tmp, "s2"))

    def test_all_recipes_parse(self):
        rdir = os.path.join(TOP, "base", "recipes")
        names = sorted(os.listdir(rdir))
        for own in ("portals", "portals-term-core", "portals-launch", "portals-splash",
                    "portals-bootmgr", "portals-compositor", "portals-core"):
            self.assertIn(own, names)
        for n in names:
            r = build.load_recipe(os.path.join(rdir, n))
            self.assertEqual(r["package"]["name"], n)
            # actions must be valid manifest actions
            from portals.pkg import manifest as M
            stub = {"format": 1, "name": n, "version": r["package"]["version"],
                    "arch": r["package"]["arch"], "origin": r["package"].get("origin", ""),
                    "depends": r["package"].get("depends", []), "files": [],
                    "actions": [a for a in r.get("actions", []) if a["type"] not in
                                ("hook", "default-config")]}
            M.validate(stub)


class RepoTools(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.priv = os.path.join(self.tmp, "throwaway.pem")
        self.pub = os.path.join(self.tmp, "throwaway.pub.pem")
        self.assertEqual(repotool.main(["keygen", self.priv, self.pub]), 0)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def pkg(self, name, ver, data):
        tree = os.path.join(self.tmp, f"t-{name}-{ver}")
        os.makedirs(os.path.join(tree, "usr/share", name))
        with open(os.path.join(tree, "usr/share", name, "f"), "wb") as f:
            f.write(data)
        files = [e for e in archive.scan_tree(tree) if e["path"] not in ("usr",)]
        doc = {"format": 1, "name": name, "version": ver, "arch": "all", "files": files}
        out = os.path.join(self.tmp, f"{name}_{ver}_all.ppkg")
        archive.write(tree, doc, out)
        return out

    def test_index_carry_sign_verify(self):
        r1 = os.path.join(self.tmp, "repo-1")
        a1, b1 = self.pkg("a", "1", b"a1"), self.pkg("b", "1", b"b1")
        self.assertEqual(repotool.main(["index", "--serial", "1", "--out", r1, a1, b1]), 0)
        self.assertEqual(repotool.main(["sign", "--key", self.priv, r1]), 0)
        self.assertEqual(repotool.main(["verify", "--pubkey", self.pub, r1]), 0)
        r2 = os.path.join(self.tmp, "repo-2")
        a2 = self.pkg("a", "2", b"a2")
        self.assertEqual(repotool.main(["index", "--serial", "2", "--out", r2,
                                        "--previous", os.path.join(r1, "index.json"),
                                        "--previous-tag", "repo-1", a2, b1]), 0)
        with open(os.path.join(r2, "index.json")) as f:
            idx = json.load(f)
        urls = {e["name"]: e["url"] for e in idx["packages"]}
        self.assertEqual(urls, {"a": "a_2_all.ppkg", "b": "../repo-1/b_1_all.ppkg"})
        with open(os.path.join(r2, "upload.txt")) as f:
            self.assertEqual(f.read(), "a_2_all.ppkg\n")
        # unsigned / tampered
        self.assertEqual(repotool.main(["sign", "--key", self.priv, r2]), 0)
        with open(os.path.join(r2, "index.json"), "ab") as f:
            f.write(b" ")
        self.assertEqual(repotool.main(["verify", "--pubkey", self.pub, r2]), 1)
        # an older version than published is refused
        a0 = self.pkg("a", "0.5", b"a0")
        self.assertEqual(repotool.main(["index", "--serial", "3", "--out", os.path.join(self.tmp, "r3"),
                                        "--previous", os.path.join(r1, "index.json"),
                                        "--previous-tag", "repo-1", a0]), 1)

    def test_expiry(self):
        r = os.path.join(self.tmp, "r")
        a = self.pkg("a", "1", b"a")
        self.assertEqual(repotool.main(["index", "--serial", "1", "--out", r, "--valid-days", "1",
                                        "--generated", "2020-01-01T00:00:00Z", a]), 0)
        with open(os.path.join(r, "index.json")) as f:
            with self.assertRaises(R.RepoError):
                R.check_index(json.load(f))


class Scripts(unittest.TestCase):
    def test_shell_syntax(self):
        for s in ("buildroot.sh",):
            subprocess.run(["sh", "-n", os.path.join(TOOLS, s)], check=True)

    def test_workflow_yaml(self):
        path = os.path.join(TOP, "base", "build-base.yml")
        with open(path) as f:
            text = f.read()
        self.assertIn("PORTALS_REPO_KEY", text)
        self.assertIn("WARNING: Portals is in early development and not meant to be used. "
                      "Test in a virtual machine only.", text)
        try:
            import yaml
        except ImportError:
            self.skipTest("python3-yaml not installed")
        doc = yaml.safe_load(text)
        self.assertIn("jobs", doc)


if __name__ == "__main__":
    unittest.main(verbosity=2)
