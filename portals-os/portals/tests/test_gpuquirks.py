"""portals.gpuquirks and its shell twins pick the software pointer on the right drivers."""
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib"))
from portals import gpuquirks  # noqa: E402

GEN = os.path.join(HERE, "..", "share", "systemd", "user-environment-generators", "60-portals-cursor")


def fake_sys(root, drivers):
    for i, drv in enumerate(drivers):
        d = os.path.join(root, "sys", "bus", "pci", "drivers", drv)
        os.makedirs(d, exist_ok=True)
        dev = os.path.join(root, "sys", "devices", f"card{i}")
        os.makedirs(dev, exist_ok=True)
        os.symlink(d, os.path.join(dev, "driver"))
        cls = os.path.join(root, "sys", "class", "drm", f"card{i}")
        os.makedirs(cls, exist_ok=True)
        os.symlink(dev, os.path.join(cls, "device"))


class GpuQuirks(unittest.TestCase):
    def check(self, drivers, want):
        with tempfile.TemporaryDirectory() as root:
            fake_sys(root, drivers)
            self.assertEqual(gpuquirks.drm_drivers(root), drivers)
            self.assertEqual(gpuquirks.sw_cursor_needed(root, {}), want, drivers)
            self.assertEqual(gpuquirks.cursor_env(root, {}), {"KWIN_FORCE_SW_CURSOR": "1"} if want else {})
            self.assertFalse(gpuquirks.sw_cursor_needed(root, {"PORTALS_HW_CURSOR": "1"}))

    def test_drivers(self):
        self.check(["nouveau"], True)
        self.check(["simple-framebuffer"], True)
        self.check(["i915"], False)
        self.check(["amdgpu"], False)
        self.check(["i915", "nouveau"], True)       # hybrid laptop with an NVIDIA card
        self.check([], False)

    def test_generator_script_matches(self):
        # the shell generator reads the real /sys; just make sure it runs and prints valid lines
        r = subprocess.run(["sh", GEN], capture_output=True, text=True, check=True)
        for line in r.stdout.splitlines():
            self.assertEqual(line, "KWIN_FORCE_SW_CURSOR=1")


if __name__ == "__main__":
    unittest.main()
