#!/usr/bin/python3
"""Tests for the portals command, its package and its update/theme logic.

    python3 portals/tests/test_cli.py

No network and no root needed (GitHub is faked; nothing outside temp folders
is written).
"""
import contextlib
import datetime
import glob
import io
import json
import os
import py_compile
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
os.environ["PYTHONDONTWRITEBYTECODE"] = "1"

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(HERE)
BIN = os.path.join(TOP, "bin", "portals")
LIB = os.path.join(TOP, "lib")
sys.path.insert(0, LIB)

from portals import theme, update  # noqa: E402


def sh(*cmd, env=None, check=True):
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
    if check and r.returncode != 0:
        raise AssertionError(f"{cmd} failed ({r.returncode}):\n{r.stdout}\n{r.stderr}")
    return r


class Package(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        sh("sh", os.path.join(TOP, "build-deb.sh"), cls.tmp, "9.8.7")
        cls.deb = os.path.join(cls.tmp, "portals_9.8.7_all.deb")
        cls.contents = sh("dpkg-deb", "-c", cls.deb).stdout
        cls.info = sh("dpkg-deb", "-I", cls.deb).stdout

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp)

    def test_files(self):
        for path in [
            "./usr/bin/portals",
            "./usr/lib/portals/portals/cli.py",
            "./usr/lib/portals/portals/run.py",
            "./usr/lib/portals/portals/install.py",
            "./usr/lib/portals/portals/update.py",
            "./usr/lib/portals/portals/theme.py",
            "./usr/lib/portals/portals/core.py",
            "./usr/lib/portals/portals/_version.py",
            "./usr/share/applications/portals-install.desktop",
            "./usr/share/applications/mimeapps.list",
            "./usr/share/color-schemes/PortalsAutumnLight.colors",
            "./usr/share/color-schemes/PortalsAutumnDark.colors",
            "./usr/share/portals/theme/make-wallpaper.py",
            "./usr/share/portals/theme/start.svg",
            "./usr/share/plasma/look-and-feel/org.portals.autumn.desktop/metadata.json",
            "./usr/share/plasma/look-and-feel/org.portals.autumn.desktop/contents/layouts/"
            "org.kde.plasma.desktop-layout.js",
            "./usr/lib/systemd/system/portals-update.service",
            "./usr/lib/systemd/system/portals-update.timer",
            "./usr/lib/systemd/user/portals-theme.service",
            "./usr/lib/systemd/user/portals-theme.timer",
            "./usr/share/portals/profiles/",
            "./var/lib/portals/capsules/",
            "./usr/bin/dimensions",
            "./usr/lib/portals/portals/dimensions/filters.py",
            "./usr/lib/portals/portals/dimensions/window.py",
            "./usr/share/applications/portals-dimensions.desktop",
            "./usr/share/icons/hicolor/scalable/apps/portals-dimensions.svg",
            "./usr/share/portals/dimensions/extensions/sponsor-skipper/manifest.json",
            "./usr/share/portals/dimensions/extensions/sponsor-skipper/skip.js",
            "./usr/share/portals/dimensions/extensions/no-super-chat/manifest.json",
            "./usr/share/portals/dimensions/extensions/no-super-chat/hide.css",
        ]:
            self.assertIn(f" {path}\n", self.contents + "\n", path)
        for py in glob.glob(os.path.join(LIB, "portals", "*.py")):
            self.assertIn(f"./usr/lib/portals/portals/{os.path.basename(py)}\n", self.contents)
        for desktop in glob.glob(os.path.join(TOP, "share", "applications", "*.desktop")):
            self.assertIn(f"./usr/share/applications/{os.path.basename(desktop)}\n", self.contents)
        self.assertIn("./usr/bin/portals-run -> portals", self.contents)
        self.assertIn("./usr/bin/portals-install -> portals", self.contents)
        self.assertNotIn("__pycache__", self.contents)
        self.assertRegex(self.contents, r"-rwxr-xr-x root/root .* \./usr/bin/portals\n")
        self.assertRegex(self.contents, r"-rwxr-xr-x root/root .* \./usr/bin/dimensions\n")
        if os.path.isdir(os.path.join(TOP, "share", "sddm", "themes")):
            self.assertIn("./usr/share/sddm/themes/", self.contents)

    def test_control(self):
        for line in ["Package: portals", "Version: 9.8.7", "Architecture: all",
                     "Replaces: portals-run (<< 0.2)", "Breaks: portals-run (<< 0.2)",
                     "Provides: portals-run", "python3-pyside6.qtwidgets",
                     "policykit-1 | pkexec", "Recommends: vulkan-tools, portals-splash, portals-term-core, portals-launch",
                     "python3-pyside6.qtwebenginecore", "python3-pyside6.qtwebenginewidgets",
                     "python3-pyside6.qtwebchannel"]:
            self.assertIn(line, self.info)
        for script in ("postinst", "prerm", "postrm", "triggers"):
            self.assertIn(script, self.info)

    def test_maintainer_scripts(self):
        d = os.path.join(self.tmp, "ctl")
        sh("dpkg-deb", "-e", self.deb, d)
        with open(os.path.join(d, "postinst")) as f:
            post = f.read()
        for needle in ["chmod 1777 /var/lib/portals/capsules", "update-desktop-database",
                       "make-wallpaper.py", "dpkg-divert", "20-portals-theme.conf",
                       "systemctl --global enable portals-theme.timer",
                       "systemctl enable portals-update.timer", "portals-runtime-update.timer",
                       "VERSION='9.8.7'", "--install /usr/bin/x-www-browser x-www-browser", "/usr/bin/dimensions 80"]:
            self.assertIn(needle, post)
        if shutil.which("shellcheck"):
            for script in ("postinst", "prerm", "postrm"):
                sh("shellcheck", "-s", "sh", os.path.join(d, script))
        sh("dpkg-deb", "-x", self.deb, os.path.join(self.tmp, "root"))
        ver = os.path.join(self.tmp, "root", "usr", "lib", "portals", "portals", "_version.py")
        with open(ver) as f:
            self.assertEqual(f.read().strip(), 'VERSION = "9.8.7"')


class Command(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.caps = os.path.join(self.tmp, "capsules")
        cap = os.path.join(self.caps, "notepad")
        os.makedirs(cap)
        with open(os.path.join(cap, "capsule.json"), "w") as f:
            json.dump({"bundle": "wine-11.0-1", "created": "2026-01-02T03:04:05",
                       "installer": {"file": "npp.exe"},
                       "apps": [{"title": "Notepad++", "target": "C:\\npp.exe",
                                 "entry": "/x.desktop", "icon": "/x.png"}]}, f)
        wine = os.path.join(self.tmp, "runtimes", "wine-11.0-1", "bin")
        os.makedirs(wine)
        open(os.path.join(wine, "wine"), "w").close()
        self.env = dict(os.environ, PORTALS_CAPSULES=self.caps,
                        PORTALS_RUNTIMES=os.path.join(self.tmp, "runtimes"))

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_help(self):
        out = sh(BIN, "--help", env=self.env).stdout
        for cmd in ("install", "uninstall", "list", "run", "apps", "settings", "update",
                    "theme", "version"):
            self.assertIn(f"portals {cmd}", out)
        r = sh(BIN, env=self.env, check=False)
        self.assertEqual(r.returncode, 2)
        r = sh(BIN, "nonsense", env=self.env, check=False)
        self.assertEqual(r.returncode, 2)
        self.assertIn("unknown command", r.stderr)

    def test_version(self):
        self.assertRegex(sh(BIN, "version", env=self.env).stdout, r"^portals \S+\n$")

    def test_list(self):
        caps = json.loads(sh(BIN, "list", "--json", env=self.env).stdout)
        self.assertEqual([c["name"] for c in caps], ["notepad"])
        self.assertEqual(caps[0]["bundle"], "wine-11.0-1")
        self.assertEqual(caps[0]["apps"][0]["title"], "Notepad++")
        out = sh(BIN, "list", env=self.env).stdout
        self.assertIn("wine-11.0-1", out)
        self.assertIn("notepad", out)
        self.assertIn("Notepad++", out)

    def test_old_names(self):
        link = os.path.join(self.tmp, "portals-run")
        os.symlink(BIN, link)
        out = sh(link, "--list", env=self.env).stdout
        self.assertIn("capsules: notepad", out)
        self.assertIn("bundles: wine-11.0-1", out)
        out = sh(BIN, "run", "--capsule", "notepad", "--path", env=self.env).stdout
        self.assertEqual(out.strip(), os.path.join(self.caps, "notepad"))
        link = os.path.join(self.tmp, "portals-install")
        os.symlink(BIN, link)
        r = sh(link, "--help", env=self.env)
        self.assertIn("portals-install", r.stdout)

    def test_install_usage(self):
        r = sh(BIN, "install", env=self.env, check=False)
        self.assertEqual(r.returncode, 2)
        self.assertIn("--silent", r.stdout)
        r = sh(BIN, "uninstall", env=self.env, check=False)
        self.assertEqual(r.returncode, 2)


class Theme(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        fake = os.path.join(self.tmp, "bin")
        os.makedirs(fake)
        self.log = os.path.join(self.tmp, "applied")
        self.current = os.path.join(self.tmp, "current")
        with open(os.path.join(fake, "kreadconfig6"), "w") as f:
            f.write(f'#!/bin/sh\ncat "{self.current}"\n')
        with open(os.path.join(fake, "plasma-apply-colorscheme"), "w") as f:
            f.write(f'#!/bin/sh\necho "$1" >> "{self.log}"\n')
        for name in os.listdir(fake):
            os.chmod(os.path.join(fake, name), 0o755)
        self.saved = {k: os.environ.get(k) for k in ("PATH", "XDG_CONFIG_HOME")}
        os.environ["PATH"] = fake + os.pathsep + os.environ["PATH"]
        os.environ["XDG_CONFIG_HOME"] = self.tmp

    def tearDown(self):
        for k, v in self.saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        shutil.rmtree(self.tmp)

    def run_at(self, hhmm, current, conf=None):
        with open(self.current, "w") as f:
            f.write(current + "\n")
        path = os.path.join(self.tmp, "portals-theme.conf")
        if conf is None:
            if os.path.exists(path):
                os.remove(path)
        else:
            with open(path, "w") as f:
                f.write(conf)
        if os.path.exists(self.log):
            os.remove(self.log)
        h, m = map(int, hhmm.split(":"))
        code = theme.main([], now=datetime.datetime(2026, 10, 1, h, m))
        self.assertEqual(code, 0)
        try:
            with open(self.log) as f:
                return f.read().strip() or None
        except OSError:
            return None

    def test_auto(self):
        self.assertEqual(self.run_at("12:00", ""), "PortalsAutumnLight")
        self.assertEqual(self.run_at("07:00", "PortalsAutumnDark"), "PortalsAutumnLight")
        self.assertEqual(self.run_at("06:59", "PortalsAutumnLight"), "PortalsAutumnDark")
        self.assertEqual(self.run_at("19:00", "PortalsAutumnLight"), "PortalsAutumnDark")
        self.assertIsNone(self.run_at("23:00", "PortalsAutumnDark"))
        self.assertIsNone(self.run_at("12:00", "PortalsAutumnLight"))

    def test_user_scheme_left_alone(self):
        self.assertIsNone(self.run_at("12:00", "BreezeDark"))
        self.assertIsNone(self.run_at("12:00", "BreezeDark", "MODE=light\n"))

    def test_settings(self):
        self.assertEqual(self.run_at("12:00", "", "MODE=dark\n"), "PortalsAutumnDark")
        self.assertEqual(self.run_at("23:00", "PortalsAutumnDark", "MODE=light\n"),
                         "PortalsAutumnLight")
        conf = "# times\nMODE=auto\nLIGHT_FROM=09:30\nDARK_FROM='17:00'\n"
        self.assertEqual(self.run_at("09:00", "", conf), "PortalsAutumnDark")
        self.assertEqual(self.run_at("09:30", "", conf), "PortalsAutumnLight")
        self.assertEqual(self.run_at("17:00", "PortalsAutumnLight", conf), "PortalsAutumnDark")
        # Broken times fall back to the defaults.
        self.assertEqual(self.run_at("12:00", "", "LIGHT_FROM=soon\nDARK_FROM=\n"),
                         "PortalsAutumnLight")

    def test_decide(self):
        self.assertIsNone(theme.decide("Breeze", "PortalsAutumnDark"))
        self.assertEqual(theme.decide("", "PortalsAutumnDark"), "PortalsAutumnDark")


def asset(name, digest="sha256:00"):
    return {"name": name, "size": 1 << 20, "digest": digest,
            "browser_download_url": f"https://example.invalid/{name}"}


RELEASES = [
    {"tag_name": "iso-99", "assets": [asset("portals-amd64.hybrid.iso")]},
    {"tag_name": "portals-11", "draft": True, "assets": [asset("portals_0.5.0_all.deb")]},
    {"tag_name": "portals-12", "assets": []},  # still uploading
    {"tag_name": "portals-10", "assets": [asset("portals_0.4.0_all.deb")]},
    {"tag_name": "portals-9", "assets": [asset("portals_0.3.0_all.deb")]},
    {"tag_name": "runtime-5", "assets": [asset("portals-runtime-wine-11.0-2_wine-11.0-2_amd64.deb"),
                                         asset("bundle.lock")]},
    {"tag_name": "runtime-12", "draft": True, "assets": [asset("portals-runtime-x_x_amd64.deb")]},
    {"tag_name": "runtime-4", "assets": [asset("portals-runtime-wine-11.0-1_wine-11.0-1_amd64.deb")]},
]


class Update(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.saved = {k: getattr(update, k) for k in
                      ("STATE", "LEGACY_STAMP", "CACHE", "fetch_releases", "is_root", "is_live",
                       "dpkg_version", "download", "apt")}
        update.STATE = os.path.join(self.tmp, "lib", "update-state.json")
        update.LEGACY_STAMP = os.path.join(self.tmp, "lib", "runtime-release")
        update.CACHE = os.path.join(self.tmp, "cache")
        update.fetch_releases = lambda: json.loads(json.dumps(RELEASES))
        update.is_root = lambda: False
        update.is_live = lambda: False
        self.installed = {}
        update.dpkg_version = lambda pkg: self.installed.get(pkg, "")
        self.apt_calls = []
        update.apt = lambda *a: self.apt_calls.append(a) or 0
        update.download = lambda kind, a: os.path.join(update.CACHE, kind, a["name"])

    def tearDown(self):
        for k, v in self.saved.items():
            setattr(update, k, v)
        shutil.rmtree(self.tmp)

    def main(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = update.main(list(args))
        return code, out.getvalue(), err.getvalue()

    def check_json(self):
        code, out, _ = self.main("--check", "--json")
        self.assertEqual(code, 0)
        return json.loads(out)

    def test_newest(self):
        self.assertEqual(update.newest_release(RELEASES, "portals")["tag_name"], "portals-10")
        self.assertEqual(update.newest_release(RELEASES, "runtime")["tag_name"], "runtime-5")
        self.assertIsNone(update.newest_release([], "runtime"))
        self.assertEqual([a["name"] for a in update.assets_of("runtime", RELEASES[5])],
                         ["portals-runtime-wine-11.0-2_wine-11.0-2_amd64.deb"])

    def test_check_without_root(self):
        state = self.check_json()
        self.assertEqual(state["available"], {"portals": "portals-10", "runtime": "runtime-5"})
        self.assertEqual(state["portals"], "")
        self.assertTrue(state["checked"])
        self.assertNotIn("error", state)
        self.assertFalse(os.path.exists(update.STATE), "must not write state without root")

    def test_legacy_stamp(self):
        os.makedirs(os.path.dirname(update.LEGACY_STAMP))
        with open(update.LEGACY_STAMP, "w") as f:
            f.write("runtime-5\n")
        state = self.check_json()
        self.assertEqual(state["runtime"], "runtime-5")
        self.assertEqual(state["available"]["runtime"], None)
        with open(update.LEGACY_STAMP, "w") as f:
            f.write("runtime-4\n")
        self.assertEqual(self.check_json()["available"]["runtime"], "runtime-5")

    def test_state_file(self):
        os.makedirs(os.path.dirname(update.STATE))
        with open(update.STATE, "w") as f:
            json.dump({"checked": "x", "portals": "portals-10", "runtime": "runtime-9",
                       "available": {"portals": "portals-10", "runtime": None}}, f)
        state = self.check_json()
        self.assertEqual(state["available"], {"portals": None, "runtime": None})
        self.assertEqual(state["runtime"], "runtime-9")

    def test_installed_from_iso(self):
        self.installed["portals"] = "0.4.0"
        state = self.check_json()
        self.assertEqual(state["portals"], "portals-10")
        self.assertIsNone(state["available"]["portals"])

    def test_offline(self):
        def boom():
            raise OSError("network is unreachable")
        update.fetch_releases = boom
        code, out, _ = self.main("--check", "--json")
        self.assertEqual(code, 0)
        self.assertIn("network is unreachable", json.loads(out)["error"])
        code, out, _ = self.main("--check")
        self.assertEqual(code, 0)
        self.assertIn("could not reach GitHub", out)

    def test_install_needs_root(self):
        code, _, err = self.main()
        self.assertEqual(code, 1)
        self.assertIn("sudo portals update", err)
        self.assertEqual(self.apt_calls, [])

    def test_install_as_root(self):
        update.is_root = lambda: True
        code, out, _ = self.main("--system")
        self.assertEqual(code, 0, out)
        install = self.apt_calls[0]
        self.assertEqual(install[:2], ("install", "-y"))
        self.assertEqual(sorted(os.path.basename(p) for p in install[2:]),
                         ["portals-runtime-wine-11.0-2_wine-11.0-2_amd64.deb",
                          "portals_0.4.0_all.deb"])
        self.assertEqual(self.apt_calls[1:], [("update",), ("-y", "upgrade")])
        with open(update.STATE) as f:
            state = json.load(f)
        self.assertEqual(state["portals"], "portals-10")
        self.assertEqual(state["runtime"], "runtime-5")
        self.assertEqual(state["available"], {"portals": None, "runtime": None})
        with open(update.LEGACY_STAMP) as f:
            self.assertEqual(f.read().strip(), "runtime-5")
        # Second run: nothing to do, no apt-get install, no system upgrade.
        self.apt_calls.clear()
        code, out, _ = self.main()
        self.assertEqual(code, 0)
        self.assertEqual(self.apt_calls, [])
        self.assertIn("up to date (portals-10)", out)

    def test_root_check_writes_state(self):
        update.is_root = lambda: True
        self.check_json()
        with open(update.STATE) as f:
            self.assertEqual(json.load(f)["available"]["runtime"], "runtime-5")
        self.assertEqual(self.apt_calls, [])

    def test_live_session(self):
        update.is_root = lambda: True
        update.is_live = lambda: True
        code, out, _ = self.main()
        self.assertEqual(code, 0)
        self.assertIn("live session", out)
        self.assertEqual(self.apt_calls, [])
        self.main("--force")
        self.assertTrue(self.apt_calls)

    def test_checksum(self):
        update.download = self.saved["download"]
        data = b"package"
        import hashlib
        good = "sha256:" + hashlib.sha256(data).hexdigest()

        class Resp(io.BytesIO):
            def __enter__(self):
                return self

            def __exit__(self, *a):
                self.close()
        saved_get = update.get
        update.get = lambda url, accept=None: Resp(data)
        try:
            path = update.download("runtime", asset("portals-runtime-a_1_amd64.deb", good))
            with open(path, "rb") as f:
                self.assertEqual(f.read(), data)
            with self.assertRaises(RuntimeError):
                update.download("runtime", asset("portals-runtime-b_1_amd64.deb", "sha256:bad"))
            self.assertFalse(os.path.exists(os.path.join(update.CACHE, "runtime",
                                                         "portals-runtime-b_1_amd64.deb.part")))
        finally:
            update.get = saved_get


class Lint(unittest.TestCase):
    def test_shellcheck(self):
        if not shutil.which("shellcheck"):
            self.skipTest("shellcheck not installed")
        sh("shellcheck", "-s", "sh", os.path.join(TOP, "build-deb.sh"))

    def test_py_compile(self):
        files = [BIN] + glob.glob(os.path.join(TOP, "**", "*.py"), recursive=True)
        with tempfile.TemporaryDirectory() as d:
            for i, f in enumerate(files):
                py_compile.compile(f, cfile=os.path.join(d, f"{i}.pyc"), doraise=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
