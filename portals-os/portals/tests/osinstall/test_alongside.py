"""Portals next to Windows: finding the unused space, what the user is offered and told, and (as root, on a loop device
that looks like a Windows disk) that not one byte outside that space changes.

Run:  sudo python3 -m pytest tests/osinstall/test_alongside.py -v
"""
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))
sys.path.insert(0, HERE)

from portals.osinstall import choices as C  # noqa: E402
from portals.osinstall import disks as D  # noqa: E402
from portals.osinstall import plan as P  # noqa: E402
from portals.osinstall import steps as S  # noqa: E402
from portals.osinstall.runner import InstallError, plan_text, run_install  # noqa: E402
import test_loop  # noqa: E402

GB = 1000 ** 3
MIB = 1024 ** 2


def table(parts, label="gpt", sector=512, size=500 * GB):
    return {"partitiontable": {"label": label, "unit": "sectors", "sectorsize": sector, "firstlba": 34 if sector == 512 else 6,
                               "lastlba": size // sector - 34,
                               "partitions": [{"node": f"/dev/nvme0n1p{n}", "start": a, "size": b, "type": "x"} for n, a, b in parts]}}


class FreeSpace(unittest.TestCase):
    def test_between_windows_and_recovery(self):
        # EFI, MSR, C: (300 GB), 100 GB unused, recovery at the end
        s = 2048
        parts = [(1, s, 204800), (2, 206848, 32768), (3, 239616, 300 * GB // 512),
                 (4, (500 * GB - 700 * MIB) // 512 // s * s, 600 * MIB // 512)]
        start, size, number = D.free_space(json.dumps(table(parts)))
        self.assertEqual(number, 5)
        self.assertEqual((start % MIB, size % MIB), (0, 0))
        self.assertGreaterEqual(start, (239616 + 300 * GB // 512) * 512)
        self.assertLessEqual(start + size, parts[3][1] * 512)
        self.assertGreater(size, 195 * GB)

    def test_none(self):
        self.assertEqual(D.free_space(table([], label="dos")), (0, 0, 0))
        self.assertEqual(D.free_space({}), (0, 0, 0))
        full = table([(1, 34, 500 * GB // 512 - 67)])
        self.assertEqual(D.free_space(full)[1], 0)

    def test_4k_sectors_and_order(self):
        # partitions out of order, numbers with a gap, 4096-byte sectors
        start, size, number = D.free_space(table([(7, 256 + 51200, 1000), (2, 256, 51200)], sector=4096))
        self.assertEqual(number, 8)
        self.assertEqual(start, -(-(256 + 51200 + 1000) * 4096 // MIB) * MIB)
        self.assertLessEqual(start + size, 500 * GB - 33 * 4096)

    def test_numbers(self):
        self.assertEqual([D.part_number(x) for x in ("/dev/sda3", "/dev/nvme0n1p12", "/dev/loop0p1", "")], [3, 12, 1, 0])


def disk(**kw):
    base = dict(name="nvme0n1", path="/dev/nvme0n1", size=500 * GB, model="WD Blue", tran="nvme", parts=4, used=400 * GB,
                systems=["Windows"], pttype="gpt", free_start=300 * GB, free_size=100 * GB, next_part=5)
    base.update(kw)
    return D.Disk(**base)


class Offers(unittest.TestCase):
    def test_offers(self):
        both = D.offers([disk()])
        self.assertEqual([(d.mode, d.key) for d in both], [("alongside", "/dev/nvme0n1#free"), ("erase", "/dev/nvme0n1")])
        for not_offered in (disk(free_size=10 * GB), disk(pttype="dos"), disk(usable=False), disk(parts=0)):
            self.assertEqual([d.mode for d in D.offers([not_offered])], ["erase"])
        self.assertEqual([d.mode for d in D.offers([disk()], "bios")], ["erase"])

    def test_words(self):
        beside, erase = D.offers([disk()])
        card = C.describe_disk(beside)
        self.assertEqual((card["path"], card["name"], card["kind"], card["size"]),
                         ("/dev/nvme0n1#free", "Next to Windows", "WD Blue", "100 GB free"))
        self.assertIn("stay", C.disk_notice(beside, [beside, erase]))
        self.assertNotIn("erased", C.disk_notice(beside, [beside, erase]))
        self.assertIn("including <b>Windows</b>", C.disk_notice(erase, [beside, erase]))
        self.assertNotIn("Shrink", C.disk_notice(erase, [beside, erase]))
        full = disk(free_size=0)
        self.assertIn("Shrink Volume", C.disk_notice(None, [full]))
        self.assertIn("UEFI", C.disk_notice(None, [full], "bios"))
        self.assertNotIn("Shrink", C.disk_notice(None, [disk(systems=[], free_size=0)]))

    def test_plan(self):
        p = P.Plan(disk="/dev/nvme0n1", mode="alongside", free_start=300 * GB, free_size=100 * GB, first_part=5,
                   username="ann", password="x", windows=True)
        self.assertEqual((p.efi_part, p.root_part), ("/dev/nvme0n1p5", "/dev/nvme0n1p6"))
        self.assertEqual(p.problems(), [])
        text = plan_text(p)
        self.assertNotIn("mklabel", text)
        self.assertIn("LOCAL", text)
        for word in ("mkfs", "wipefs"):
            for line in text.splitlines():
                if word in line:
                    self.assertRegex(line, r"nvme0n1p[56]\b")
        for line in text.splitlines():             # nothing of the other systems is unmounted either
            if line.startswith("umount"):
                self.assertIn("/run/portals-install", line)
        for bad in ({"firmware": "bios"}, {"free_size": GB}, {"first_part": 1}, {"mode": "x"}):
            q = P.Plan(**{**dict(disk="/dev/sda", mode="alongside", free_start=GB, free_size=100 * GB, first_part=5,
                                 username="ann", password="x"), **bad})
            self.assertTrue(q.problems(), bad)


@unittest.skipUnless(test_loop._can_loop() and shutil.which("sfdisk") and shutil.which("mkntfs"), "needs root, loop devices, sfdisk, ntfs-3g")
class NextToWindows(unittest.TestCase):
    """A 6 GB disk as Windows Setup makes it, with 3 GB unused before the recovery partition."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="portals-beside-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.img = os.path.join(self.tmp, "disk.img")
        with open(self.img, "wb") as f:
            f.truncate(6 * 1024 * MIB)
        script = ('label: gpt\nstart=1MiB, size=100MiB, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name="EFI system partition", '
                  'attrs="GUID:63"\nstart=101MiB, size=16MiB, type=E3C9E316-0B5C-4DB8-817D-F92DF00215AE, '
                  'name="Microsoft reserved partition", attrs="GUID:63"\nstart=117MiB, size=2000MiB, '
                  'type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name="Basic data partition"\nstart=5400MiB, size=600MiB, '
                  'type=DE94BBA4-06D1-4D40-A16A-BFD50179D6AC, attrs="RequiredPartition GUID:63"\n')
        subprocess.run(["sfdisk", self.img], input=script, text=True, check=True, capture_output=True)
        self.dev = test_loop.sh("losetup", "-f", "-P", "--show", self.img).strip()
        self.addCleanup(subprocess.run, ["losetup", "-d", self.dev], capture_output=True)
        subprocess.run(["partx", "-u", self.dev], capture_output=True)
        for n, label in ((3, "Windows"), (4, "Recovery")):
            subprocess.run(["mkntfs", "-Q", "-q", "-L", label, f"{self.dev}p{n}"], check=True, capture_output=True)
        subprocess.run(["mkfs.fat", "-F", "32", "-n", "SYSTEM", f"{self.dev}p1"], check=True, capture_output=True)
        with open("/dev/urandom", "rb") as r, open(os.path.join(self.tmp, "photo"), "wb") as f:
            f.write(r.read(3 * MIB))
        subprocess.run(["ntfscp", "-q", f"{self.dev}p3", os.path.join(self.tmp, "photo"), "photo.jpg"], check=True, capture_output=True)
        # what an old Linux left in the unused space must not matter
        with open(self.img, "r+b") as f:
            f.seek(2200 * MIB)
            f.write(b"old data" * 100000)
        self.src = os.path.join(self.tmp, "src")
        for d in ("etc", "usr/bin", "home", "boot", "var/lib/portals/capsules", "etc/snapper/configs"):
            os.makedirs(os.path.join(self.src, d))
        with open(os.path.join(self.src, "etc/os-release"), "w") as f:
            f.write("Portals test\n")
        self.target = os.path.join(self.tmp, "target")
        self.addCleanup(subprocess.run, ["umount", "-R", self.target], capture_output=True)

    def ranges(self):
        """checksums of every partition that was there, and of the partition entries of the first four"""
        subprocess.run(["sync"])
        out = []
        with open(self.img, "rb") as f:
            for start, size in ((1, 100), (101, 16), (117, 2000), (5400, 600)):
                f.seek(start * MIB)
                h = hashlib.sha256()
                for _ in range(size):
                    h.update(f.read(MIB))
                out.append(h.hexdigest())
            f.seek(1024)
            out.append(f.read(512))
        return out

    def plan(self, **kw):
        t = D.read_table(self.dev)
        start, size, number = D.free_space(t)
        self.assertEqual(number, 5)
        self.assertEqual((start, size), (2117 * MIB, 3283 * MIB))
        return P.Plan(**{**dict(disk=self.dev, mode="alongside", free_start=start, free_size=size, first_part=number, windows=True,
                                username="tester", password="pw", source=self.src, target=self.target,
                                log_path=os.path.join(self.tmp, "log")), **kw})

    def run_steps(self, plan):
        steps = [s for s in S.STEPS if s.key in test_loop.KEYS + ["finish"]]
        if not test_loop.kernel_has_vfat():
            steps = [S.Step(s.key, s.title, s.weight, lambda pl, pr, b=s.build: [
                a for a in b(pl, pr) if "vfat" not in getattr(a, "argv", ())]) for s in steps]
        run_install(plan, steps=steps, check=False)        # (the disk is smaller than a real one may be)

    def test_install(self):
        before = self.ranges()
        plan = self.plan()
        self.run_steps(plan)
        self.assertEqual(self.ranges(), before, "a Windows partition changed")
        t = S._parts_of(D.read_table(self.dev))
        self.assertEqual(sorted(t), [1, 2, 3, 4, 5, 6])
        self.assertEqual((t[5][0], t[5][1], t[5][4]), (str(2117 * 2048), str(512 * 2048), "Portals EFI"))
        self.assertEqual((t[6][0], t[6][4]), (str(2629 * 2048), "Portals"))
        blk = lambda n, k: test_loop.sh("blkid", "-p", "-s", k, "-o", "value", f"{self.dev}p{n}").strip()  # noqa: E731
        self.assertEqual([blk(n, "TYPE") for n in (1, 3, 4, 5, 6)], ["vfat", "ntfs", "ntfs", "vfat", "btrfs"])
        self.assertEqual(blk(6, "LABEL"), "Portals")
        photo = subprocess.run(["ntfscat", f"{self.dev}p3", "photo.jpg"], capture_output=True, check=True).stdout
        with open(os.path.join(self.tmp, "photo"), "rb") as f:
            self.assertEqual(photo, f.read())
        # and Portals really is there
        os.makedirs(self.target, exist_ok=True)
        test_loop.sh("mount", "-t", "btrfs", "-o", "subvol=/@", plan.root_part, self.target)
        self.assertTrue(os.path.isfile(os.path.join(self.target, "etc/os-release")))
        self.assertTrue(os.path.isfile(os.path.join(self.target, "var/log/portals-partitions-before.txt")))
        # no unused space is left: it is not offered a second time
        self.assertLess(D.free_space(D.read_table(self.dev))[1], 200 * MIB)

    def test_disk_changed_meanwhile(self):
        plan = self.plan()
        subprocess.run(["sfdisk", "--append", "--no-reread", self.dev], input="start=3000MiB, size=100MiB\n", text=True,
                       check=True, capture_output=True)
        before = self.ranges()
        with open(self.img, "rb") as f:
            head = f.read(MIB)
        with self.assertRaisesRegex(InstallError, "Nothing was changed"):
            self.run_steps(plan)
        self.assertEqual(self.ranges(), before)
        with open(self.img, "rb") as f:
            self.assertEqual(f.read(MIB), head)

    def test_wrong_result_is_put_back(self):
        """If the partitioning tool ever did something else than asked, the old table comes back and nothing is formatted."""
        before = self.ranges()
        old = S._parts_of(D.read_table(self.dev))
        plan = self.plan()
        real = S._partition_alongside

        def wrong(pl):
            acts = real(pl)
            acts[0].input = acts[0].input.replace("size=512MiB", "size=300MiB")
            return acts
        with mock.patch.object(S, "_partition_alongside", wrong):
            with self.assertRaisesRegex(InstallError, "put back"):
                self.run_steps(plan)
        self.assertEqual(self.ranges(), before)
        self.assertEqual(S._parts_of(D.read_table(self.dev)), old)


if __name__ == "__main__":
    unittest.main()
