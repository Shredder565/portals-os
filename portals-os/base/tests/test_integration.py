#!/usr/bin/python3
"""End to end: build the real `portals` package from this repository, publish it
in a signed local repository, install it into a fake root with `portals pkg
--root`, upgrade it, remove it, and check nothing is left behind. Then the
same for a third-party program built from upstream source.

    python3 base/tests/test_integration.py

The first part needs dpkg-deb (dpkg-dev) and openssl, no network, no root.
The third-party part needs the source tarball (network, or a cached copy) and
a Debian-like build root:
    PPKG_BUILD_ROOT=/srv/base-root   build inside that root with buildroot.sh (needs root)
    PPKG_THIRD_PARTY=host            build directly on this machine (CI: debian:trixie)
Without either it is skipped (it runs in CI, base/build-base.yml).
"""
import functools
import http.server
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
TOP = os.path.dirname(os.path.dirname(HERE))
LIB = os.path.join(TOP, "portals", "lib")
TOOLS = os.path.join(TOP, "base", "tools")
sys.path.insert(0, LIB)

from portals.pkg import archive  # noqa: E402

DEB_DEPS = ["python3", "icoutils", "python3-pil", "libnotify-bin", "desktop-file-utils", "xdg-utils",
            "policykit-1", "python3-pyside6.qtwidgets", "python3-pyside6.qtgui",
            "python3-pyside6.qtcore", "python3-pyside6.qtsvg", "libglib2.0-bin", "xdg-user-dirs",
            "python3-pyte", "python3-psutil", "btrfs-progs", "snapper", "python3-pyside6.qtqml",
            "python3-pyside6.qtquick", "python3-pyside6.qtnetwork", "qml6-module-qtquick",
            "qml6-module-qtquick-controls", "qml6-module-qtquick-templates",
            "qml6-module-qtqml-workerscript", "libpam0g", "libpam-systemd", "util-linux", "openssl",
            "libc6", "libtinfo6", "libncursesw6", "zlib1g", "liblzma5", "liblz4-1"]


def fake_debian(root):
    """A root with a dpkg database saying the Debian dependencies are installed."""
    info = os.path.join(root, "var/lib/dpkg/info")
    os.makedirs(info)
    status = []
    for n in DEB_DEPS:
        ver = "3.13.5-1" if n == "python3" else "2.41-12" if n == "libc6" else "1.0-1"
        status.append(f"Package: {n}\nStatus: install ok installed\nVersion: {ver}\n")
        with open(os.path.join(info, f"{n}.list"), "w") as f:
            f.write("/.\n/usr\n/usr/share\n/usr/share/doc\n")
    with open(os.path.join(root, "var/lib/dpkg/status"), "w") as f:
        f.write("\n".join(status))
    os.makedirs(os.path.join(root, "usr/bin"))
    os.symlink("usr/bin", os.path.join(root, "bin"))


def pkg(*args, root):
    env = dict(os.environ, PYTHONPATH=LIB, PYTHONDONTWRITEBYTECODE="1",
               no_proxy="127.0.0.1,localhost", NO_PROXY="127.0.0.1,localhost")
    r = subprocess.run([sys.executable, "-m", "portals.pkg", *args, "--root", root],
                       capture_output=True, text=True, env=env)
    return r.returncode, r.stdout + r.stderr


def tool(*args):
    r = subprocess.run([sys.executable, *args], capture_output=True, text=True,
                       env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
    if r.returncode != 0:
        raise AssertionError(f"{args} failed:\n{r.stdout}\n{r.stderr}")
    return r.stdout


def all_files(root):
    out = set()
    for top, _dirs, files in os.walk(root):
        for f in files:
            out.add(os.path.relpath(os.path.join(top, f), root))
    for top, dirs, _files in os.walk(root):
        for d in dirs:
            p = os.path.join(top, d)
            if os.path.islink(p):
                out.add(os.path.relpath(p, root))
    return out


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a):
        pass


@unittest.skipUnless(shutil.which("dpkg-deb") and shutil.which("openssl"), "needs dpkg-deb and openssl")
class PortalsPackage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="ppkg-it-")
        cls.www = os.path.join(cls.tmp, "www")
        os.makedirs(cls.www)
        httpd = socketserver.ThreadingTCPServer(("127.0.0.1", 0),
                                                functools.partial(Quiet, directory=cls.www))
        cls.httpd = httpd
        threading.Thread(target=httpd.serve_forever, daemon=True).start()
        cls.url = f"http://127.0.0.1:{httpd.server_address[1]}"
        cls.priv = os.path.join(cls.tmp, "throwaway.key")      # a test-only key
        cls.pub = os.path.join(cls.tmp, "throwaway.pem")
        tool(os.path.join(TOOLS, "repo.py"), "keygen", cls.priv, cls.pub)

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()
        cls.httpd.server_close()
        shutil.rmtree(cls.tmp)

    def build(self, version, out):
        tool(os.path.join(TOOLS, "build.py"), os.path.join(TOP, "base/recipes/portals"),
             "--out", out, "--version", version, "--source-date-epoch", "1765497600")
        return os.path.join(out, f"portals_{version}_all.ppkg")

    def publish(self, serial, files, prev=None):
        d = os.path.join(self.www, f"repo-{serial}")
        args = [os.path.join(TOOLS, "repo.py"), "index", "--serial", str(serial), "--out", d]
        if prev:
            args += ["--previous", os.path.join(self.www, f"repo-{prev}", "index.json"),
                     "--previous-tag", f"repo-{prev}"]
        tool(*args, *files)
        tool(os.path.join(TOOLS, "repo.py"), "sign", "--key", self.priv, d)
        tool(os.path.join(TOOLS, "repo.py"), "verify", "--pubkey", self.pub, d)
        return f"{self.url}/repo-{serial}/"

    def test_build_install_upgrade_remove(self):
        # 1. build twice: identical
        a = self.build("0.3.1", os.path.join(self.tmp, "b1"))
        b = self.build("0.3.1", os.path.join(self.tmp, "b2"))
        self.assertEqual(archive.sha256_file(a), archive.sha256_file(b))
        doc = archive.Archive(a).manifest()
        paths = {f["path"] for f in doc["files"]}
        for p in ("usr/bin/portals", "usr/lib/portals/portals/cli.py",
                  "usr/lib/portals/portals/pkg/cli.py", "usr/lib/portals/portals/_version.py",
                  "usr/lib/systemd/system/portals-update.timer", "etc/pam.d/portals-login"):
            self.assertIn(p, paths)
        self.assertNotIn("usr/bin/portals-run", paths)      # an alternative now

        # 2. publish in a signed repository, install from it into a fake root
        root = os.path.join(self.tmp, "root")
        os.makedirs(root)
        fake_debian(root)
        before = all_files(root)
        src = self.publish(1, [a])
        rc, out = pkg("refresh", "--source", src, "--key", self.pub, root=root)
        self.assertEqual(rc, 0, out)
        self.assertIn("package index 1: 1 packages", out)
        rc, out = pkg("install", "portals", "--source", src, "--key", self.pub, root=root)
        self.assertEqual(rc, 0, out)
        rc, out = pkg("verify", root=root)
        self.assertEqual((rc, out.strip()), (0, "portals: ok"))
        with open(os.path.join(root, "usr/lib/portals/portals/_version.py")) as f:
            self.assertIn('"0.3.1"', f.read())
        self.assertTrue(os.access(os.path.join(root, "usr/bin/portals"), os.X_OK))
        rc, out = pkg("owns", "/usr/lib/portals/portals/pkg/transaction.py", root=root)
        self.assertIn("portals (Portals package)", out)
        with open(os.path.join(root, "var/lib/portals/pkg/deferred.json")) as f:
            deferred = json.load(f)
        self.assertIn([["update-alternatives", "--install", "/usr/bin/portals-run", "portals-run",
                        "/usr/bin/portals", "10"], False], deferred["cmds"])
        self.assertIn("systemd-reload", deferred["triggers"])
        # the files are exactly the ones the .deb would install (minus portals-run)
        deb_dir = os.path.join(self.tmp, "deb")
        subprocess.run(["sh", os.path.join(TOP, "portals/build-deb.sh"), deb_dir, "0.3.1"],
                       check=True, capture_output=True)
        listing = subprocess.run(["dpkg-deb", "-c", os.path.join(deb_dir, "portals_0.3.1_all.deb")],
                                 capture_output=True, text=True, check=True).stdout
        deb_files = {line.split()[5][2:].split(" -> ")[0] for line in listing.splitlines()
                     if not line.startswith("d")}
        self.assertEqual(deb_files - paths, {"usr/bin/portals-run"})

        # 3. the user changes a configuration file; upgrade through repo-2
        pam = os.path.join(root, "etc/pam.d/portals-login")
        with open(pam, "a") as f:
            f.write("# local change\n")
        c = self.build("0.3.2", os.path.join(self.tmp, "b3"))
        src2 = self.publish(2, [c], prev=1)
        rc, out = pkg("upgrade", "--source", src2, "--key", self.pub, root=root)
        self.assertEqual(rc, 0, out)
        self.assertIn("upgrading portals 0.3.1 -> 0.3.2", out)
        with open(os.path.join(root, "usr/lib/portals/portals/_version.py")) as f:
            self.assertIn('"0.3.2"', f.read())
        with open(pam) as f:
            self.assertIn("# local change", f.read())
        rc, out = pkg("verify", root=root)
        self.assertEqual(rc, 0, out)
        self.assertIn("/etc/pam.d/portals-login changed (configuration)", out)
        rc, out = pkg("list", "--json", root=root)
        self.assertEqual(json.loads(out)["portals"]["version"], "0.3.2")
        # an index with a lower serial is refused afterwards (rollback attack)
        rc, out = pkg("refresh", "--source", src, "--key", self.pub, root=root)
        self.assertEqual(rc, 1)
        self.assertIn("older than the one already seen", out)

        # 4. remove: only the changed config file and the package database stay
        rc, out = pkg("remove", "portals", root=root)
        self.assertEqual(rc, 0, out)
        left = all_files(root) - before
        left = {p for p in left if not p.startswith("var/lib/portals/pkg/")}
        # (like dpkg's .dpkg-dist: the offered new version of the changed file stays too)
        self.assertEqual(left, {"etc/pam.d/portals-login", "etc/pam.d/portals-login.ppkg-new"})
        self.assertFalse(os.path.exists(os.path.join(root, "usr/lib/portals")))
        self.assertFalse(os.path.exists(os.path.join(root, "usr/share/portals")))
        rc, out = pkg("list", root=root)
        self.assertEqual(out.strip(), "no Portals packages installed")


THIRD_PARTY = os.environ.get("PPKG_THIRD_PARTY", "")
BUILD_ROOT = os.environ.get("PPKG_BUILD_ROOT", "")


@unittest.skipUnless(THIRD_PARTY == "host" or (BUILD_ROOT and os.geteuid() == 0),
                     "set PPKG_BUILD_ROOT=DIR (root) or PPKG_THIRD_PARTY=host; runs in CI")
class ThirdParty(unittest.TestCase):
    def test_zstd_from_source(self):
        tmp = tempfile.mkdtemp(prefix="ppkg-it3-")
        try:
            out = os.path.join(tmp, "out")
            recipe = os.path.join(TOP, "base/recipes/zstd")
            if BUILD_ROOT:
                for d in (os.path.join(tmp, "o1"), os.path.join(tmp, "o2")):
                    subprocess.run(["sh", os.path.join(TOOLS, "buildroot.sh"), "build", BUILD_ROOT,
                                    recipe, d], check=True, capture_output=True)
            else:
                for d in (os.path.join(tmp, "o1"), os.path.join(tmp, "o2")):
                    tool(os.path.join(TOOLS, "build.py"), recipe, "--out", d)
            a = os.path.join(tmp, "o1", "zstd_1.5.7-1_amd64.ppkg")
            b = os.path.join(tmp, "o2", "zstd_1.5.7-1_amd64.ppkg")
            self.assertEqual(archive.sha256_file(a), archive.sha256_file(b))
            doc = archive.Archive(a).manifest()
            self.assertIn("deb:libc6", doc["depends"])
            self.assertEqual(doc["build"]["source_sha256"],
                             "0c092ef267edce57ba7f3f2645c861f72eaf5e76273c6c3632869423464b90a5")
            root = os.path.join(tmp, "root")
            os.makedirs(root)
            fake_debian(root)
            os.makedirs(out)
            rc, o = pkg("install", a, root=root)
            self.assertEqual(rc, 0, o)
            self.assertEqual(pkg("verify", "zstd", root=root)[0], 0)
            self.assertTrue(os.access(os.path.join(root, "usr/bin/zstd"), os.X_OK))
            self.assertEqual(os.readlink(os.path.join(root, "usr/bin/unzstd")), "zstd")
            rc, o = pkg("remove", "zstd", root=root)
            self.assertEqual(rc, 0, o)
            self.assertFalse(os.path.exists(os.path.join(root, "usr/bin/zstd")))
        finally:
            shutil.rmtree(tmp)


if __name__ == "__main__":
    unittest.main(verbosity=2)
