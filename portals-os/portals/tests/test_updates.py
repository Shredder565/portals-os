#!/usr/bin/python3
"""Tests for Windows Update-style updates (portals.updates).

    python3 portals/tests/test_updates.py

No network, no root: GitHub, apt, snapper, btrfs, systemctl and notify-send are
fakes, and the "system" is a temporary folder.
"""
import contextlib
import datetime
import glob
import hashlib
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
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(TOP, "lib"))

from portals import update as U  # noqa: E402
from portals.updates import agent, aptstage, base, client, notify, rollback  # noqa: E402

NOW = datetime.datetime(2026, 12, 9, 12, 0, tzinfo=datetime.timezone.utc)
SHIPPED = "20261201T000000Z"


def asset(name, url=None):
    return {"name": name, "size": 1 << 20, "digest": "",
            "browser_download_url": url or f"https://example.invalid/{name}"}


def manifest_release(n, snapshot=None, min_portals="", raw=None):
    url = f"https://example.invalid/base-{n}/base.json"
    MANIFESTS[url] = raw if raw is not None else json.dumps(
        {"snapshot": snapshot, "min_portals": min_portals}).encode()
    return {"tag_name": f"base-{n}", "assets": [asset("base.json", url)]}


MANIFESTS = {}

SIM_UPGRADE = """Reading package lists...
Inst libc6 [2.41-12] (2.41-13 Debian:13.3/stable [amd64])
Inst linux-image-6.17.2+deb13-amd64 (6.17.2-1~bpo13+1 Debian Backports:trixie-backports [amd64])
Conf libc6 (2.41-13 Debian:13.3/stable [amd64])
"""
SIM_INSTALL = """Inst portals [0.3.0] (0.4.0 local-deb [all])
Inst python3-foo (1.0-1 Debian:13.3/stable [all])
"""


class FakeSystem:
    """The system, as far as portals.updates.agent can see it."""

    def __init__(self, test):
        self.t = test
        self.calls = []
        self.releases_list = []
        self.offline = False
        self.fail = set()          # e.g. {"apt-install", "snapper"}
        self.installed = {"portals": "0.3.0"}
        self.target_active = True
        self.root_fs = ("/dev/vda2[/@]", "btrfs")
        self.snaps_src = "/dev/vda2[/@snapshots]"
        self.now_value = NOW

    # -- agent.System interface
    def releases(self):
        if self.offline:
            raise OSError("network is unreachable")
        return json.loads(json.dumps(self.releases_list))

    def fetch(self, a):
        return MANIFESTS[a["browser_download_url"]]

    def download(self, kind, a, cache):
        path = os.path.join(cache, kind, a["name"])
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write("deb")
        self.calls.append(("download", a["name"]))
        return path

    def dpkg_version(self, pkg):
        return self.installed.get(pkg, "")

    def now(self):
        return self.now_value

    def is_root(self):
        return True

    def is_live(self):
        return False

    def run(self, argv, env=None):
        self.calls.append(tuple(argv))
        prog = argv[0]
        if prog == "apt-get":
            args = [x for x in argv[1:] if not x.startswith(("Dir::", "APT::", "Dpkg::"))
                    and x != "-o"]
            if env:
                self.t.assertEqual(env.get("DEBIAN_FRONTEND"), "noninteractive")
            if "-s" in args:
                return 0, SIM_UPGRADE if "upgrade" in args else SIM_INSTALL
            if "--no-download" in args:
                return (100, "") if "apt-install" in self.fail else (0, "")
            if "-d" in args:
                return (100, "") if "apt-download" in self.fail else (0, "")
            return 0, ""
        if prog == "snapper":
            if "snapper" in self.fail:
                return 1, ""
            return 0, "42\n" if "pre" in argv else ""
        if prog == "findmnt":
            if argv[-1] == "/":
                return 0, " ".join(self.root_fs) + "\n"
            return 0, self.snaps_src + "\n"
        if prog == "btrfs" and argv[1:3] == ["subvolume", "snapshot"]:
            if "btrfs" in self.fail:
                return 1, ""
            shutil.copytree(argv[3], argv[4], symlinks=True)
            return 0, ""
        if prog == "btrfs" and argv[1:3] == ["subvolume", "delete"]:
            shutil.rmtree(argv[3])
            return 0, ""
        if prog == "systemctl":
            if argv[1:2] == ["get-default"]:
                return 0, "graphical.target\n"
            if argv[1:2] == ["is-active"]:
                return (0 if self.target_active else 3), ""
            return 0, ""
        return 0, ""

    def ran(self, *prefix):
        return [c for c in self.calls if c[:len(prefix)] == prefix]

    def apt_calls(self, *words):
        return [c for c in self.calls if c[0] == "apt-get" and all(w in c for w in words)]


RELEASES = [
    {"tag_name": "portals-10", "assets": [asset("portals_0.4.0_all.deb")]},
    {"tag_name": "runtime-5", "assets": [asset("portals-runtime-wine-11.0-2_wine-11.0-2_amd64.deb")]},
    {"tag_name": "kernel-3", "assets": [asset("linux-image-6.17.2-portals_6.17.2-1_amd64.deb")]},
]


class Base(unittest.TestCase):
    def setUp(self):
        # The tested Debian base is on by default (CI publishes base-N with
        # every ISO that passes); kept explicit here.
        self.saved_default = dict(agent.DEFAULT_SETTINGS)
        agent.DEFAULT_SETTINGS["use_base"] = True
        self.tmp = tempfile.mkdtemp()
        self.root = os.path.join(self.tmp, "root")
        self.paths = agent.Paths(self.root)
        os.makedirs(os.path.dirname(self.paths.base_default))
        with open(self.paths.base_default, "w") as f:
            f.write(SHIPPED + "\n")
        os.makedirs(self.paths.sources_dir)
        with open(os.path.join(self.paths.sources_dir, "debian.sources"), "w") as f:
            f.write("Types: deb\nURIs: http://deb.debian.org/debian\n")
        self.sx = FakeSystem(self)
        self.sx.releases_list = RELEASES + [manifest_release(7, "20261208T000000Z", "0.3.0"),
                                            manifest_release(6, "20261120T000000Z")]
        self.saved_dpkg = U.dpkg_version
        U.dpkg_version = self.sx.dpkg_version
        self.logs = []
        self.ag = agent.Agent(self.sx, self.paths, log=self.logs.append)

    def tearDown(self):
        agent.DEFAULT_SETTINGS.clear()
        agent.DEFAULT_SETTINGS.update(self.saved_default)
        U.dpkg_version = self.saved_dpkg
        shutil.rmtree(self.tmp)

    def state(self):
        with open(self.paths.state) as f:
            return json.load(f)

    def edit_state(self, **kw):
        st = self.ag.load()
        st.update(kw)
        self.ag.save(st)


# ------------------------------------------------------------------ base ---

class PortalsBase(Base):
    def test_sources(self):
        text = base.render_sources("20261208T000000Z")
        self.assertIn("URIs: https://snapshot.debian.org/archive/debian/20261208T000000Z/", text)
        self.assertIn("URIs: https://snapshot.debian.org/archive/debian-security/20261208T000000Z/",
                      text)
        self.assertEqual(text.count("Check-Valid-Until: no"), 2)
        self.assertIn("Suites: trixie trixie-updates trixie-backports", text)
        live = base.render_sources(None)
        self.assertIn("https://deb.debian.org/debian/", live)
        self.assertNotIn("snapshot", live.split("\n", 2)[2])
        with self.assertRaises(AssertionError):
            base.render_sources("yesterday")

    def test_pin_only_to_published_manifest(self):
        fetch = self.sx.fetch
        rels = self.sx.releases_list
        self.assertEqual(base.choose(SHIPPED, rels, fetch, "0.3.0")["snapshot"],
                         "20261208T000000Z")
        # Not newer than the pin: stay (never backwards).
        self.assertIsNone(base.choose("20261208T000000Z", rels, fetch, "0.3.0"))
        self.assertIsNone(base.choose("20261231T000000Z", rels, fetch, "0.3.0"))
        # No base-N releases at all: stay.
        self.assertIsNone(base.choose(SHIPPED, RELEASES, fetch, "0.3.0"))
        # Drafts and broken manifests are not "published".
        bad = [dict(manifest_release(9, "20261209T000000Z"), draft=True),
               manifest_release(8, raw=b"{not json"),
               manifest_release(10, raw=b'{"snapshot": "../../etc"}')] + rels
        self.assertEqual(base.choose(SHIPPED, bad, fetch, "0.3.0")["tag"], "base-7")

    def test_min_portals_and_blocked(self):
        rels = [manifest_release(7, "20261208T000000Z", "0.5.0"),
                manifest_release(6, "20261205T000000Z")]
        got = base.choose(SHIPPED, rels, self.sx.fetch, "0.4.0")
        self.assertEqual(got["snapshot"], "20261205T000000Z")   # 7 needs a newer Portals
        self.assertEqual(base.choose(SHIPPED, rels, self.sx.fetch, "0.10.0")["tag"], "base-7")
        self.assertIsNone(base.choose(SHIPPED, rels, self.sx.fetch, "0.4.0",
                                      blocked="20261205T000000Z"))

    def test_check_counts_pending_portals_version(self):
        # base-7 needs Portals 0.4.0; 0.3.0 is installed but portals-10 (0.4.0) comes along.
        self.sx.releases_list = RELEASES + [manifest_release(7, "20261208T000000Z", "0.4.0")]
        st = self.ag.load()
        todo, target = self.ag.check(st, self.sx.releases_list)
        self.assertIn("portals", todo)
        self.assertEqual(target["snapshot"], "20261208T000000Z")
        self.assertEqual(st["base"], {"use_base": True, "snapshot": SHIPPED,
                                      "available": "20261208T000000Z"})
        self.assertEqual(st["available"]["kernel"], "kernel-3")

    def test_write_sources_disables_stock_debian(self):
        lst = self.paths.sources_list
        with open(lst, "w") as f:
            f.write("deb http://deb.debian.org/debian trixie main\n"
                    "deb [signed-by=/x.gpg] https://fasttrack.debian.net/debian-fasttrack/ "
                    "trixie-fasttrack main\n")
        base.write_sources(self.paths.sources_dir, lst, SHIPPED)
        with open(lst) as f:
            text = f.read()
        self.assertIn("# disabled by portals update: deb http://deb.debian.org", text)
        self.assertIn("\ndeb [signed-by=/x.gpg] https://fasttrack", text)
        self.assertFalse(os.path.exists(os.path.join(self.paths.sources_dir, "debian.sources")))
        out = os.path.join(self.paths.sources_dir, "portals-base.sources")
        self.assertEqual(os.stat(out).st_mode & 0o777, 0o644)

    def test_opt_out(self):
        self.assertEqual(self.ag.set_base(False), 0)
        with open(os.path.join(self.paths.sources_dir, "portals-base.sources")) as f:
            self.assertIn("deb.debian.org", f.read())
        self.assertFalse(self.state()["settings"]["use_base"])
        self.assertEqual(self.ag.download(), 0)
        with open(os.path.join(self.paths.stage, "sources.list.d", "portals.sources")) as f:
            self.assertNotIn("snapshot.debian.org", f.read())
        st = self.state()
        self.assertNotIn("base", [i["kind"] for i in st["pending"]["items"]])
        self.assertIsNone(st["base"]["available"])
        # And back on: the pin is used again.
        self.assertEqual(self.ag.set_base(True), 0)
        with open(os.path.join(self.paths.sources_dir, "portals-base.sources")) as f:
            self.assertIn(f"snapshot.debian.org/archive/debian/{SHIPPED}/", f.read())
        self.assertIsNone(self.state()["pending"], "downloaded for other sources: dropped")


# ---------------------------------------------------------- download ---

class Download(Base):
    def test_download_makes_ready_without_installing(self):
        self.assertEqual(self.ag.download(scheduled=True), 0)
        st = self.state()
        self.assertEqual(st["phase"], "ready")
        kinds = [i["kind"] for i in st["pending"]["items"]]
        self.assertEqual(kinds, ["portals", "runtime", "kernel", "base", "apt"])
        apt_item = st["pending"]["items"][-1]
        self.assertEqual([p["name"] for p in apt_item["packages"]],
                         ["libc6", "linux-image-6.17.2+deb13-amd64", "python3-foo"])
        self.assertEqual(st["pending"]["snapshot"], "20261208T000000Z")
        self.assertEqual(st["notify"], {"id": st["pending"]["id"], "kind": "ready"})
        # Downloaded (apt -d), nothing installed, the system's apt sources untouched.
        self.assertTrue(self.sx.apt_calls("-d", "--with-new-pkgs", "upgrade"))
        self.assertTrue(self.sx.apt_calls("-d", "install"))
        self.assertFalse(self.sx.apt_calls("--no-download"))
        self.assertFalse(self.sx.ran("snapper"))
        self.assertFalse(os.path.exists(os.path.join(self.paths.sources_dir,
                                                     "portals-base.sources")))
        self.assertFalse(os.path.exists(self.paths.base_pin))
        with open(os.path.join(self.paths.stage, "sources.list.d", "portals.sources")) as f:
            self.assertIn("/20261208T000000Z/", f.read())
        # Every apt call uses the private stage, never the system's lists.
        for c in self.sx.apt_calls():
            self.assertIn(f"Dir::State::Lists={self.paths.stage}/lists", c)
        self.assertEqual(os.stat(self.paths.state).st_mode & 0o777, 0o644)
        # Same downloads again: same id (no second notification).
        pid = st["pending"]["id"]
        self.edit_state(phase="idle")
        self.ag.download()
        self.assertEqual(self.state()["pending"]["id"], pid)

    def test_up_to_date(self):
        self.sx.releases_list = []
        self.sx.run = lambda argv, env=None: (0, "")
        self.ag.stage.run = self.sx.run
        self.assertEqual(self.ag.download(), 0)
        st = self.state()
        self.assertEqual(st["phase"], "idle")
        self.assertIsNone(st["pending"])

    def test_offline(self):
        self.sx.offline = True
        self.assertEqual(self.ag.download(), 0)
        self.assertIn("could not reach GitHub", self.state()["last_error"])

    def test_download_failure(self):
        self.sx.fail.add("apt-download")
        self.assertEqual(self.ag.download(), 1)
        st = self.state()
        self.assertEqual(st["phase"], "idle")
        self.assertIn("download failed", st["last_error"])

    def test_pause(self):
        self.ag.set_pause(7)
        until = self.state()["settings"]["paused_until"]
        self.assertTrue(until.startswith("2026-12-16"))
        self.assertTrue(client.paused_until(self.state(), NOW))
        self.assertEqual(self.ag.download(scheduled=True), 0)
        self.assertFalse(self.sx.calls, "the timer does nothing while paused")
        self.assertIn("paused", self.logs[-1])
        # "Check for updates" by hand still works, and the pause ends by itself.
        self.ag.download(scheduled=False)
        self.assertEqual(self.state()["phase"], "ready")
        self.edit_state(phase="idle")
        self.sx.now_value = NOW + datetime.timedelta(days=8)
        self.assertFalse(client.paused_until(self.state(), self.sx.now_value))
        self.sx.calls.clear()
        self.ag.download(scheduled=True)
        self.assertTrue(self.sx.calls)
        self.ag.set_pause(0)
        self.assertEqual(self.state()["settings"]["paused_until"], "")

    def test_blocked_after_rollback(self):
        self.edit_state(blocked={"portals": "portals-10", "base": "20261208T000000Z"})
        self.ag.download()
        kinds = [i["kind"] for i in self.state()["pending"]["items"]]
        self.assertNotIn("portals", kinds)
        self.assertNotIn("base", kinds)   # base-7 blocked, base-6 older than the pin
        self.sx.releases_list.append({"tag_name": "portals-11",
                                      "assets": [asset("portals_0.4.1_all.deb")]})
        self.edit_state(phase="idle")
        self.ag.download()
        self.assertIn("Portals portals-11",
                      [i["title"] for i in self.state()["pending"]["items"]])


# ----------------------------------------------------- offline install ---

class Offline(Base):
    def ready(self):
        self.assertEqual(self.ag.download(), 0)
        self.sx.calls.clear()
        self.assertEqual(self.ag.schedule(), 0)
        link = self.paths.system_update
        self.assertTrue(os.path.islink(link))
        self.assertEqual(os.readlink(link), "/var/lib/portals/offline-update")
        self.assertEqual(self.sx.calls[-1], ("systemctl", "reboot"))
        self.assertEqual(self.state()["phase"], "scheduled")
        self.sx.calls.clear()

    def make_btrfs(self):
        """The Btrfs top level as the rollback will see it once mounted."""
        top = self.paths.top
        cur = os.path.join(top, "@", "var", "lib", "portals")
        snap = os.path.join(top, "@snapshots", "42", "snapshot", "var", "lib", "portals")
        for d in (cur, snap):
            os.makedirs(d)
        with open(os.path.join(cur, "update-state.json"), "w") as f:
            json.dump({"marker": "broken"}, f)
        with open(os.path.join(snap, "update-state.json"), "w") as f:
            json.dump({"marker": "before", "phase": "scheduled", "pending": {"id": "x"},
                       "history": [{"at": "old", "status": "installed", "items": []}]}, f)
        os.symlink("/var/lib/portals/offline-update",
                   os.path.join(top, "@snapshots", "42", "snapshot", "system-update"))
        return top

    def test_schedule_needs_downloads(self):
        self.assertEqual(self.ag.schedule(), 1)
        self.assertFalse(os.path.lexists(self.paths.system_update))

    def test_cancel(self):
        self.ready()
        self.ag.cancel()
        self.assertFalse(os.path.lexists(self.paths.system_update))
        self.assertEqual(self.state()["phase"], "ready")

    def test_poweroff_no_reboot(self):
        self.ag.download()
        self.sx.calls.clear()
        self.ag.schedule(reboot=False, poweroff=True)
        self.assertFalse(self.sx.ran("systemctl"))
        self.assertEqual(self.state()["pending"]["after"], "poweroff")
        self.ag.offline_install()
        self.assertEqual(self.sx.calls[-1], ("systemctl", "--no-block", "poweroff"))

    def test_success(self):
        self.ready()
        self.assertEqual(self.ag.offline_install(), 0)
        self.assertFalse(os.path.lexists(self.paths.system_update))
        snap = self.sx.ran("snapper")
        self.assertIn("pre", snap[0])
        self.assertIn("post", snap[1])
        self.assertIn("42", snap[1])
        installs = self.sx.apt_calls("--no-download")
        self.assertEqual(len(installs), 2)
        self.assertIn("Dpkg::Options::=--force-confold", installs[0])
        self.assertTrue(any(a.endswith("portals_0.4.0_all.deb") for a in installs[1]))
        self.assertLess(self.sx.calls.index(snap[0]), self.sx.calls.index(installs[0]))
        st = self.state()
        self.assertEqual((st["phase"], st["pending"]), ("idle", None))
        self.assertEqual((st["portals"], st["runtime"], st["kernel"]),
                         ("portals-10", "runtime-5", "kernel-3"))
        self.assertEqual(st["history"][0]["status"], "installed")
        with open(self.paths.base_pin) as f:
            self.assertEqual(f.read().strip(), "20261208T000000Z")
        with open(os.path.join(self.paths.sources_dir, "portals-base.sources")) as f:
            self.assertIn("/20261208T000000Z/", f.read())
        with open(self.paths.boot_check) as f:
            check = json.load(f)
        self.assertEqual((check["pre"], check["phase"], check["boots"]), (42, "installed", 0))
        self.assertEqual(self.sx.calls[-1], ("systemctl", "--no-block", "reboot"))
        self.assertFalse(self.sx.ran("btrfs"))

    def test_splash_progress(self):
        self.ready()
        self.ag.offline_install()
        splash = [c for c in self.sx.calls if c[0] == "portals-splash"]
        self.assertEqual(splash[0], ("portals-splash", "--progress", "0"))
        self.assertEqual(splash[-1], ("portals-splash", "--progress", "100"))
        self.assertEqual(self.sx.calls[-1], ("systemctl", "--no-block", "reboot"))

    def test_splash_on_failure(self):
        self.ready()
        self.make_btrfs()
        self.sx.fail.add("apt-install")
        self.ag.offline_install()
        messages = [c for c in self.sx.calls if c[:2] == ("portals-splash", "--message")]
        self.assertEqual(len(messages), 1)
        self.assertIn("Undoing changes", messages[0][2])

    def test_not_our_link(self):
        os.symlink("/var/lib/packagekit/prepared-update", self.paths.system_update)
        self.assertEqual(self.ag.offline_install(), 0)
        self.assertTrue(os.path.lexists(self.paths.system_update))
        self.assertFalse(self.sx.calls)

    def test_no_snapshot_no_install(self):
        self.ready()
        self.sx.fail.add("snapper")
        self.ag.offline_install()
        self.assertFalse(self.sx.apt_calls("--no-download"))
        st = self.state()
        self.assertEqual(st["phase"], "ready")
        self.assertEqual(st["history"][0]["status"], "failed")
        self.assertFalse(os.path.lexists(self.paths.system_update))
        self.assertEqual(self.sx.calls[-1], ("systemctl", "--no-block", "reboot"))

    def test_failure_rolls_back(self):
        self.ready()
        top = self.make_btrfs()
        self.sx.fail.add("apt-install")
        self.assertEqual(self.ag.offline_install(), 0)
        self.assertIn(("mount", "-t", "btrfs", "-o", "subvolid=5", "/dev/vda2", top),
                      self.sx.calls)
        self.assertIn(("btrfs", "subvolume", "snapshot",
                       os.path.join(top, "@snapshots/42/snapshot"), os.path.join(top, "@")),
                      self.sx.calls)
        olds = glob.glob(os.path.join(top, "@.rollback-*"))
        self.assertEqual(len(olds), 1, "the broken root is kept")
        with open(os.path.join(olds[0], "var/lib/portals/update-state.json")) as f:
            self.assertEqual(json.load(f)["marker"], "broken")
        with open(os.path.join(top, "@", "var/lib/portals/update-state.json")) as f:
            new = json.load(f)
        self.assertEqual(new["marker"], "before")
        self.assertEqual(new["history"][0]["status"], "rolled_back")
        self.assertEqual(new["notify"]["kind"], "rolled_back")
        self.assertEqual((new["phase"], new["pending"]), ("idle", None))
        self.assertEqual(new["blocked"]["portals"], "portals-10")
        self.assertEqual(new["blocked"]["base"], "20261208T000000Z")
        self.assertFalse(os.path.lexists(os.path.join(top, "@", "system-update")))
        self.assertEqual(self.sx.calls[-1], ("systemctl", "--no-block", "reboot"))
        self.assertIn(("umount", top), self.sx.calls)
        # Nothing was "committed" on the broken side.
        self.assertFalse(os.path.exists(self.paths.base_pin))

    def test_rollback_impossible_repairs(self):
        self.ready()
        self.sx.root_fs = ("/dev/vda2", "ext4")
        self.sx.fail.add("apt-install")
        self.ag.offline_install()
        self.assertTrue(self.sx.ran("dpkg", "--configure", "-a"))
        st = self.state()
        self.assertEqual(st["history"][0]["status"], "failed")
        self.assertIn("snapshot 42", st["history"][0]["message"])
        self.assertEqual(st["notify"]["kind"], "failed")
        self.assertEqual(self.sx.calls[-1], ("systemctl", "--no-block", "reboot"))

    def test_snapshot_copy_fails_keeps_root(self):
        self.ready()
        top = self.make_btrfs()
        self.sx.fail.update({"apt-install", "btrfs"})
        self.ag.offline_install()
        with open(os.path.join(top, "@", "var/lib/portals/update-state.json")) as f:
            self.assertEqual(json.load(f)["marker"], "broken", "@ renamed back")
        self.assertFalse(glob.glob(os.path.join(top, "@.rollback-*")))

    # ------------------------------------------------------ boot health ---
    def installed(self):
        self.ready()
        self.ag.offline_install()
        self.sx.calls.clear()
        return self.make_btrfs()

    def test_boot_confirmed(self):
        self.installed()
        self.assertEqual(self.ag.boot_check("boot"), 0)
        self.assertEqual(self.ag.read_check()["boots"], 1)
        self.assertEqual(self.ag.boot_check("confirm"), 0)
        self.assertIsNone(self.ag.read_check())
        self.assertEqual(self.ag.boot_check("deadline"), 0)
        self.assertFalse(self.sx.ran("btrfs"))

    def test_deadline_rolls_back(self):
        top = self.installed()
        self.sx.target_active = False
        self.ag.boot_check("boot")
        self.assertEqual(self.ag.boot_check("confirm"), 0)   # not there yet: wait
        self.assertEqual(self.ag.boot_check("deadline"), 2)
        with open(os.path.join(top, "@", "var/lib/portals/update-state.json")) as f:
            new = json.load(f)
        self.assertEqual(new["history"][0]["status"], "rolled_back")
        self.assertIn("did not start properly", new["history"][0]["message"])
        self.assertIn("Portals", new["history"][0]["items"][0])
        self.assertEqual(new["history"][1]["status"], "installed")
        self.assertEqual(self.sx.calls[-1], ("systemctl", "--no-block", "reboot"))

    def test_too_many_boots_rolls_back(self):
        self.installed()
        self.assertEqual(self.ag.boot_check("boot"), 0)
        self.assertEqual(self.ag.boot_check("boot"), 0)
        self.assertEqual(self.ag.boot_check("boot"), 2)

    def test_decisions(self):
        d = rollback.boot_decision
        self.assertEqual(d(None, "boot", False), "none")
        self.assertEqual(d({"phase": "installing", "pre": 1}, "boot", False), "rollback")
        c = {"phase": "installed", "pre": 1, "boots": 0}
        self.assertEqual([d(c, "boot", False) for _ in range(3)], ["wait", "wait", "rollback"])
        self.assertEqual(d({"phase": "installed"}, "confirm", True), "ok")
        self.assertEqual(d({"phase": "installed"}, "confirm", False), "wait")
        self.assertEqual(d({"phase": "installed"}, "deadline", True), "ok")
        self.assertEqual(d({"phase": "installed"}, "deadline", False), "rollback")

    def test_rollback_plan_refuses_other_layouts(self):
        run = self.sx.run
        self.assertEqual(rollback.plan(run, 42)["snapshot"], "@snapshots/42/snapshot")
        self.sx.root_fs = ("/dev/vda2[/@/.snapshots/1/snapshot]", "btrfs")
        with self.assertRaises(rollback.RollbackError):
            rollback.plan(run, 42)
        self.sx.root_fs = ("/dev/vda2[/@]", "btrfs")
        self.sx.snaps_src = "/dev/vdb1[/@snapshots]"
        with self.assertRaises(rollback.RollbackError):
            rollback.plan(run, 42)


# ------------------------------------------------------------ notify ---

class Notify(unittest.TestCase):
    READY = {"phase": "ready", "pending": {"id": "abc"}, "notify": {"id": "abc", "kind": "ready"}}

    def test_decide(self):
        d = notify.decide
        self.assertIsNone(d({}, {}, NOW))
        self.assertEqual(d(self.READY, {}, NOW)[0], "ready")
        self.assertIn("restart to install", d(self.READY, {}, NOW)[1])
        shown = {"id": "abc", "at": NOW.isoformat()}
        self.assertIsNone(d(self.READY, shown, NOW + datetime.timedelta(hours=2)))
        self.assertEqual(d(self.READY, shown, NOW + datetime.timedelta(hours=25))[0], "ready")
        # Installed meanwhile: no "ready" any more.
        self.assertIsNone(d(dict(self.READY, phase="idle"), {}, NOW))
        rb = {"notify": {"id": "rollback-1", "kind": "rolled_back"}}
        what = d(rb, shown, NOW)
        self.assertEqual(what[2], "An update failed and Portals went back to how it was.")
        self.assertIsNone(d(rb, {"id": "rollback-1", "at": "x"}, NOW + datetime.timedelta(days=9)))

    def test_main_and_send(self):
        with tempfile.TemporaryDirectory() as d:
            state = os.path.join(d, "state.json")
            with open(state, "w") as f:
                json.dump(self.READY, f)
            os.environ["XDG_STATE_HOME"] = os.path.join(d, "xdg")
            shown = []
            notify.main(state, sender=lambda *a: shown.append(a), now=NOW)
            notify.main(state, sender=lambda *a: shown.append(a), now=NOW)
            self.assertEqual(len(shown), 1)
            with open(notify.stamp_path()) as f:
                self.assertEqual(json.load(f)["id"], "abc")
            del os.environ["XDG_STATE_HOME"]

        calls, started = [], []

        def run(argv, **kw):
            calls.append(argv)
            return subprocess.CompletedProcess(argv, 0, "open\n")
        saved = shutil.which
        notify.shutil.which = lambda name: "/usr/bin/" + name
        try:
            self.assertTrue(notify.send("rolled_back", "T", "B", run=run,
                                        popen=lambda a, **k: started.append(a)))
        finally:
            notify.shutil.which = saved
        self.assertEqual(calls[0][0], "notify-send")
        self.assertIn("--urgency=critical", calls[0])
        self.assertEqual(started[0][-3:], ["portals", "settings", "updates"])


# --------------------------------------------------------- CLI / misc ---

class Cli(unittest.TestCase):
    def main(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = U.main(list(args))
        return code, out.getvalue(), err.getvalue()

    def setUp(self):
        self.saved = (U.is_root, U.is_live)
        U.is_root, U.is_live = (lambda: False), (lambda: False)

    def tearDown(self):
        U.is_root, U.is_live = self.saved

    def test_needs_root(self):
        for args in (["--download"], ["--restart-install"], ["--pause", "7"], ["--base", "off"]):
            code, _, err = self.main(*args)
            self.assertEqual(code, 1, args)
            self.assertIn("administrator", err)

    def test_status_without_root(self):
        code, out, _ = self.main("--status", "--json")
        self.assertEqual(code, 0)
        st = json.loads(out)
        for key in ("phase", "pending", "history", "settings", "base", "paused"):
            self.assertIn(key, st)
        code, out, _ = self.main("--status")
        self.assertEqual(code, 0)
        self.assertIn("Debian:", out)

    def test_help_lists_commands(self):
        text = U.build_parser().format_help()
        for flag in ("--check", "--download", "--install-now", "--restart-install", "--status",
                     "--pause", "--base"):
            self.assertIn(flag, text)


class Misc(unittest.TestCase):
    def test_parse_simulation(self):
        self.assertEqual(aptstage.parse_simulation(SIM_UPGRADE),
                         [{"name": "libc6", "from": "2.41-12", "to": "2.41-13"},
                          {"name": "linux-image-6.17.2+deb13-amd64", "from": "",
                           "to": "6.17.2-1~bpo13+1"}])

    def test_client(self):
        self.assertTrue(client.updates_pending(Notify.READY))
        self.assertFalse(client.updates_pending({"phase": "idle"}))
        self.assertTrue(client.settings_of({})["use_base"])  # on: CI publishes tested bases
        self.assertIsNone(client.paused_until({"settings": {"paused_until": "garbage"}}))

    def test_shipped_snapshot(self):
        with open(os.path.join(TOP, "share", "apt", "base-snapshot")) as f:
            self.assertTrue(base.valid_snapshot(f.read().strip()))

    def test_units(self):
        sysd = os.path.join(TOP, "share", "systemd")
        with open(os.path.join(sysd, "system", "portals-offline-update.service")) as f:
            unit = f.read()
        for needle in ("DefaultDependencies=no", "ConditionPathExists=/system-update",
                       "WantedBy=system-update.target", "Before=shutdown.target system-update.target",
                       "After=sysinit.target", "--offline-install", "FailureAction=reboot"):
            self.assertIn(needle, unit)
        with open(os.path.join(sysd, "system", "portals-update.service")) as f:
            self.assertIn("--download --scheduled", f.read())
        with open(os.path.join(sysd, "system", "portals-update.timer")) as f:
            timer = f.read()
        self.assertIn("OnBootSec=10min", timer)
        self.assertIn("OnUnitActiveSec=1d", timer)
        with open(os.path.join(sysd, "user", "portals-update-notify.path")) as f:
            self.assertIn("PathChanged=/var/lib/portals/update-state.json", f.read())
        if shutil.which("systemd-analyze"):
            r = subprocess.run(["systemd-analyze", "verify", "--man=no",
                                *glob.glob(os.path.join(sysd, "system", "portals-*"))],
                               capture_output=True, text=True)
            bad = [ln for ln in r.stderr.splitlines() if "/usr/bin/portals" not in ln]
            self.assertEqual(bad, [])

    def test_py_compile(self):
        files = glob.glob(os.path.join(TOP, "lib", "portals", "updates", "*.py")) + \
            [os.path.join(TOP, "lib", "portals", "update.py"),
             os.path.join(TOP, "lib", "portals", "settings.py")]
        with tempfile.TemporaryDirectory() as d:
            for i, f in enumerate(files):
                py_compile.compile(f, cfile=os.path.join(d, f"{i}.pyc"), doraise=True)

    def test_manifest_digest(self):
        data = b'{"snapshot": "20261208T000000Z"}'
        a = asset("base.json")
        a["digest"] = "sha256:" + hashlib.sha256(b"other").hexdigest()

        class Resp(io.BytesIO):
            def __enter__(self):
                return self

            def __exit__(self, *x):
                self.close()
        saved = U.get
        U.get = lambda url, accept=None: Resp(data)
        try:
            with self.assertRaises(RuntimeError):
                agent.System().fetch(a)
            a["digest"] = "sha256:" + hashlib.sha256(data).hexdigest()
            self.assertEqual(agent.System().fetch(a), data)
        finally:
            U.get = saved


if __name__ == "__main__":
    unittest.main(verbosity=2)
