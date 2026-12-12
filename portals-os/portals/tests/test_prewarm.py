"""Tests for portals prewarm (no real Wine: a stand-in records what it was asked)."""
import json
import os
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib"))

from portals import prewarm, run  # noqa: E402


class Prewarm(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.caps = os.path.join(self.tmp, "caps")
        self.rt = os.path.join(self.tmp, "rt")
        self.log = os.path.join(self.tmp, "log")
        bindir = os.path.join(self.rt, "wine-test-1", "bin")
        os.makedirs(bindir)
        for tool in ("wine", "wineserver"):
            p = os.path.join(bindir, tool)
            with open(p, "w") as f:
                f.write(f'#!/bin/sh\necho "{tool} $* prefix=$WINEPREFIX" >> "{self.log}"\n')
            os.chmod(p, 0o755)
        self.saved = (dict(os.environ), run.RUNTIMES)
        os.environ.update(PORTALS_CAPSULES=self.caps, XDG_CONFIG_HOME=os.path.join(self.tmp, "cfg"))
        run.RUNTIMES = self.rt
        now = time.time()
        for name, age_days in (("old", 30), ("recent", 1), ("newest", 0.1), ("middle", 3)):
            d = os.path.join(self.caps, name)
            os.makedirs(d)
            with open(os.path.join(d, "capsule.json"), "w") as f:
                json.dump({"name": name, "bundle": "wine-test-1"}, f)
            reg = os.path.join(d, "user.reg")
            open(reg, "w").close()
            t = now - age_days * 86400
            for p in (reg, os.path.join(d, "capsule.json")):
                os.utime(p, (t, t))
        os.makedirs(os.path.join(self.caps, "half-made"))   # no capsule.json: ignored

    def tearDown(self):
        os.environ.clear()
        os.environ.update(self.saved[0])
        run.RUNTIMES = self.saved[1]

    def test_picks_most_recent(self):
        self.assertEqual(prewarm.recent_capsules(self.caps), ["newest", "recent"])
        self.assertEqual(prewarm.recent_capsules(self.caps, limit=10), ["newest", "recent", "middle"])
        self.assertEqual(prewarm.recent_capsules(os.path.join(self.tmp, "none")), [])

    def test_warm_starts_server_then_empty_command(self):
        self.assertTrue(prewarm.warm("newest"))
        with open(self.log) as f:
            lines = f.read().splitlines()
        prefix = os.path.join(self.caps, "newest")
        self.assertEqual(lines, [f"wineserver -p{prewarm.PERSIST_SECONDS} prefix={prefix}",
                                 f"wine cmd /c exit prefix={prefix}"])
        self.assertFalse(prewarm.warm("missing"))

    def test_main_dry_run_and_off(self):
        self.assertEqual(prewarm.main(["--dry-run"]), 0)
        self.assertFalse(os.path.exists(self.log))
        prewarm.main(["--off"])
        self.assertFalse(prewarm.enabled())
        self.assertEqual(prewarm.main([]), 0)
        self.assertFalse(os.path.exists(self.log))
        prewarm.main(["--on"])
        self.assertTrue(prewarm.enabled())
        self.assertEqual(prewarm.main(["--bogus"]), 2)

    def test_battery(self):
        ps = os.path.join(self.tmp, "ps")
        for name, kind, online in (("AC", "Mains", "0"), ("BAT0", "Battery", None)):
            os.makedirs(os.path.join(ps, name))
            with open(os.path.join(ps, name, "type"), "w") as f:
                f.write(kind + "\n")
            if online is not None:
                with open(os.path.join(ps, name, "online"), "w") as f:
                    f.write(online + "\n")
        self.assertTrue(prewarm.on_battery(ps))
        with open(os.path.join(ps, "AC", "online"), "w") as f:
            f.write("1\n")
        self.assertFalse(prewarm.on_battery(ps))
        self.assertFalse(prewarm.on_battery(os.path.join(self.tmp, "desktop-pc")))  # no supplies

    def test_units(self):
        unit = os.path.join(HERE, "..", "share", "systemd", "user")
        with open(os.path.join(unit, "portals-prewarm.service")) as f:
            svc = f.read()
        self.assertIn("ExecStart=/usr/bin/portals prewarm", svc)
        self.assertIn("IOSchedulingClass=idle", svc)
        with open(os.path.join(unit, "portals-prewarm.timer")) as f:
            self.assertIn("WantedBy=graphical-session.target", f.read())


if __name__ == "__main__":
    unittest.main()
