"""Runs the disk steps for real on a 4 GB loop device (sparse file).

Needs root, losetup, parted, mkfs.fat, mkfs.btrfs and rsync; skipped otherwise.
Covers: wipe, GPT partitioning (UEFI and BIOS layouts), mkfs, subvolumes,
mounting with compress=zstd:1, copying a small fake system with rsync,
fstab by UUID, the snapper step and unmounting. Not covered: chroot steps
(locale-gen, apt, useradd, grub-install), which need a real Portals system.

Run:  sudo python3 -m pytest tests/osinstall/test_loop.py -v
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))

from portals.osinstall import plan as P  # noqa: E402
from portals.osinstall import steps as S  # noqa: E402
from portals.osinstall.actions import WriteFile  # noqa: E402
from portals.osinstall.runner import run_install  # noqa: E402

TOOLS = ["losetup", "parted", "mkfs.fat", "mkfs.btrfs", "btrfs", "rsync", "wipefs", "blkid"]
KEYS = ["prepare", "partition", "format", "subvolumes", "mount", "copy"]


def _can_loop():
    if os.geteuid() != 0 or any(shutil.which(t) is None for t in TOOLS):
        return False
    r = subprocess.run(["losetup", "-f"], capture_output=True)
    return r.returncode == 0


def kernel_has_vfat():
    if shutil.which("modprobe"):
        subprocess.run(["modprobe", "vfat"], capture_output=True)
    try:
        with open("/proc/filesystems") as f:
            return any(ln.split()[-1] == "vfat" for ln in f if ln.strip())
    except OSError:
        return False


def sh(*argv):
    return subprocess.run(argv, capture_output=True, text=True, check=True).stdout


@unittest.skipUnless(_can_loop(), "needs root and a free loop device")
class LoopInstall(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="portals-loop-")
        img = os.path.join(self.tmp, "disk.img")
        with open(img, "wb") as f:
            f.truncate(4 * 1024 ** 3)
        self.dev = sh("losetup", "-f", "-P", "--show", img).strip()
        # a tiny fake "live system"
        self.src = os.path.join(self.tmp, "src")
        for d in ("etc", "usr/bin", "proc/1", "home", "boot", "var/lib/portals/capsules",
                  "etc/snapper/configs"):
            os.makedirs(os.path.join(self.src, d), exist_ok=True)
        with open(os.path.join(self.src, "etc/os-release"), "w") as f:
            f.write('PRETTY_NAME="Portals test"\n')
        with open(os.path.join(self.src, "proc/1/junk"), "w") as f:
            f.write("must not be copied\n")
        with open(os.path.join(self.src, "etc/machine-id"), "w") as f:
            f.write("0123456789abcdef\n")
        self.target = os.path.join(self.tmp, "target")

    def tearDown(self):
        subprocess.run(["umount", "-R", self.target], capture_output=True)
        subprocess.run(["losetup", "-d", self.dev], capture_output=True)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def install(self, firmware):
        plan = P.Plan(disk=self.dev, firmware=firmware, username="tester", password="pw",
                      hostname="loop-test", source=self.src, target=self.target,
                      log_path=os.path.join(self.tmp, "install.log"))
        steps = [s for s in S.STEPS if s.key in KEYS]
        if not kernel_has_vfat():
            # Some sandboxes' kernels cannot mount FAT; skip only that one mount.
            def no_vfat(step):
                return S.Step(step.key, step.title, step.weight, lambda pl, pr: [
                    a for a in step.build(pl, pr) if "vfat" not in getattr(a, "argv", ())])
            steps = [no_vfat(s) if s.key == "mount" else s for s in steps]
        steps.append(S.Step("fstab", "fstab", 1, lambda pl, pr: [
            WriteFile(pl.t("/etc/fstab"),
                      S.fstab_text(pl, pr.uuid(pl.root_part), pr.uuid(pl.efi_part)))]))
        steps += [s for s in S.STEPS if s.key in ("snapper", "finish")]
        prog = []
        run_install(plan, steps=steps, on_progress=lambda f, t: prog.append(f))
        self.assertEqual(prog[-1], 1.0)
        return plan

    def check_common(self, plan):
        # unmounted at the end
        self.assertFalse(os.path.ismount(self.target))
        sh("mount", "-t", "btrfs", plan.root_part, self.target)
        try:
            subs = sh("btrfs", "subvolume", "list", self.target)
            for name in ("@", "@home", "@capsules", "@snapshots"):
                self.assertIn(f"path {name}\n", subs + "\n")
            root = os.path.join(self.target, "@")
            with open(os.path.join(root, "etc/os-release")) as f:
                self.assertIn("Portals test", f.read())
            self.assertEqual(os.listdir(os.path.join(root, "proc")), [])
            with open(os.path.join(root, "etc/machine-id")) as f:
                self.assertEqual(f.read(), "")
            with open(os.path.join(root, "etc/fstab")) as f:
                fstab = f.read()
            ruuid = sh("blkid", "-s", "UUID", "-o", "value", plan.root_part).strip()
            euuid = sh("blkid", "-s", "UUID", "-o", "value", plan.efi_part).strip()
            self.assertIn(f"UUID={ruuid}  /  btrfs  subvol=/@,compress=zstd:1,noatime", fstab)
            self.assertIn(f"UUID={euuid}  /boot/efi  vfat", fstab)
            with open(os.path.join(root, "etc/default/snapper")) as f:
                self.assertIn('SNAPPER_CONFIGS="root"', f.read())
            self.assertTrue(os.path.isfile(os.path.join(root, "etc/snapper/configs/root")))
            with open(os.path.join(root, "var/log/portals-install.log")) as f:
                self.assertIn("=== Step", f.read())
        finally:
            sh("umount", self.target)
        self.assertEqual(sh("blkid", "-s", "TYPE", "-o", "value", plan.efi_part).strip(), "vfat")
        self.assertEqual(sh("blkid", "-s", "LABEL", "-o", "value", plan.root_part).strip(),
                         "Portals")
        return sh("parted", "-s", "-m", self.dev, "unit", "MiB", "print")

    def test_uefi(self):
        plan = self.install("uefi")
        table = self.check_common(plan)
        self.assertIn(":gpt:", table)
        self.assertRegex(table, r"\n1:1\.00MiB:513MiB:512MiB:fat32:EFI:.*esp")
        self.assertRegex(table, r"\n2:513MiB:409[56]MiB:.*:btrfs:Portals:")

    def test_bios_then_reinstall(self):
        self.install("uefi")              # an existing install on the disk ...
        plan = self.install("bios")       # ... is wiped and replaced
        table = self.check_common(plan)
        self.assertRegex(table, r"\n1:1\.00MiB:2\.00MiB:1\.00MiB::biosgrub:bios_grub")
        self.assertRegex(table, r"\n2:2\.00MiB:514MiB:512MiB:fat32:EFI:.*esp")
        self.assertRegex(table, r"\n3:514MiB:409[56]MiB:.*:btrfs:Portals:")


if __name__ == "__main__":
    unittest.main()
