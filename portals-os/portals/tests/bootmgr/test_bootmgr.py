#!/usr/bin/python3
"""Tests for the Portals Boot Manager's Linux side (portals/lib/portals/boot/bootmgr.py).

    python3 portals/tests/bootmgr/test_bootmgr.py

Everything runs against a fake system in a temporary folder (fakesys.py):
fake /boot, fstab, /proc/cmdline, efivars, ESP folder, snapshot folder, and
fake efibootmgr/findmnt/lsblk/systemctl first on PATH. No root needed; the
real machine is never touched.
"""
import contextlib
import configparser
import io
import json
import os
import py_compile
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import fakesys  # noqa: E402
from fakesys import FakeSystem, ROOT_UUID  # noqa: E402
from portals.boot import bootmgr  # noqa: E402

PORTALS_OPTS = "quiet splash loglevel=3 rd.udev.log_level=3 vt.global_cursor_default=0 nouveau.config=NvGspRm=1"
BASE_OPTS = f"root=UUID={ROOT_UUID} ro rootflags=subvol=@ {PORTALS_OPTS}"
GIB = 1024 ** 3


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="portals-bootmgr-")
        self.addCleanup(shutil.rmtree, self.tmp)
        self.fs = FakeSystem(self.tmp)
        self.sys = self.fs.system()
        self.logged = []

    def log(self, m):
        self.logged.append(m)

    def standard(self):
        fs = self.fs
        fs.add_kernel("6.12.2-portals")
        fs.add_kernel("6.12.1-portals")
        fs.add_kernel("6.12.0-portals")
        fs.add_kernel("6.12.9-amd64")      # Debian's: after the Portals kernels
        # snapshot 12 has the installed 6.12.1 kernel (same file: shared copy),
        # snapshot 11 an older build that is not installed any more
        fs.add_snapshot(12, "pre", "apt", "2026-12-01 10:00:00", kernel="6.12.1-portals")
        fs.add_snapshot(11, "single", "weekly", "2026-11-20 08:30:00", kernel="6.11.5-portals")
        fs.add_snapshot(10, "post", "", "2026-11-19 08:30:00")           # no kernel: skipped
        fs.add_snapshot(0, "single", "current")                          # 0: never listed

    def conf(self):
        with open(self.sys.esp_path("entries.conf")) as f:
            return bootmgr.parse_entries_conf(f.read())


class TestSettings(Base):
    def test_from_portals_grub_defaults(self):
        s = bootmgr.read_settings(self.sys)
        self.assertEqual(s.cmdline_default, PORTALS_OPTS)
        self.assertEqual(s.fail_timeout, 30)      # GRUB_RECORDFAIL_TIMEOUT
        self.assertEqual(s.snapshots, 8)          # GRUB_PORTALS_SNAPSHOTS
        self.assertTrue(s.safe_mode)              # GRUB_DISABLE_RECOVERY=false
        self.assertEqual((s.tries, s.keywait, s.color, s.menu_timeout), (2, 300, "brown", 0))

    def test_own_file_overrides(self):
        self.fs.write("/etc/portals/bootmgr.conf",
                      "# comment\ntries = 3\nkeywait=1000\ncolor = blue\nprevious = 0\n"
                      "snapshots = 2\nmenu-timeout = 10\noptions = mitigations=auto\nsafe_mode = no\n"
                      "color = pink\n")
        s = bootmgr.read_settings(self.sys)
        self.assertEqual((s.tries, s.keywait, s.color, s.previous, s.snapshots, s.menu_timeout),
                         (3, 1000, "blue", 0, 2, 10))
        self.assertEqual(s.extra_options, "mitigations=auto")
        self.assertFalse(s.safe_mode)

    def test_shell_vars_skip_commands(self):
        self.fs.write("/etc/default/grub", 'GRUB_CMDLINE_LINUX="a=1 b"\nGRUB_DISTRIBUTOR=`lsb_release -i`\n'
                      "GRUB_TIMEOUT=$(echo 5)\n")
        s = bootmgr.read_settings(self.sys)
        self.assertEqual(s.cmdline_linux, "a=1 b")


class TestRoot(Base):
    def test_from_installer_fstab(self):
        info = bootmgr.root_info(self.sys)
        self.assertEqual(info.root, f"UUID={ROOT_UUID}")
        self.assertEqual(info.subvol, "@")
        self.assertEqual(info.snapshots_subvol, "@snapshots")
        self.assertEqual(info.options(), [f"root=UUID={ROOT_UUID}", "ro", "rootflags=subvol=@"])

    def test_from_cmdline_without_fstab(self):
        os.remove(self.fs.p("/etc/fstab"))
        info = bootmgr.root_info(self.sys)
        self.assertEqual((info.root, info.subvol), (f"UUID={ROOT_UUID}", "@"))

    def test_nothing(self):
        os.remove(self.fs.p("/etc/fstab"))
        self.fs.write("/proc/cmdline", "quiet\n")
        with self.assertRaises(bootmgr.BootMgrError):
            bootmgr.root_info(self.sys)


class TestKernels(Base):
    def test_order(self):
        self.standard()
        self.fs.add_kernel("6.12.10-portals")
        os.remove(self.fs.p("/boot/initrd.img-6.12.0-portals"))   # no initrd: not startable
        vers = [k.version for k in bootmgr.find_kernels(self.fs.p("/boot"))]
        self.assertEqual(vers, ["6.12.10-portals", "6.12.2-portals", "6.12.1-portals", "6.12.9-amd64"])


class TestPlan(Base):
    def test_entries(self):
        self.standard()
        plan = bootmgr.plan_sync(self.sys, free=GIB)
        ids = [e.id for e in plan.entries]
        self.assertEqual(ids, ["portals-6.12.2-portals", "safe-6.12.2-portals", "portals-6.12.1-portals",
                               "portals-6.12.0-portals", "snapshot-12", "snapshot-11", "grub"])
        self.assertEqual(plan.default, "portals-6.12.2-portals")
        e = {x.id: x for x in plan.entries}
        main = e["portals-6.12.2-portals"]
        self.assertEqual((main.kind, main.title), ("portals", "Portals"))
        self.assertEqual(main.options, BASE_OPTS)
        self.assertRegex(main.kernel, r"^\\EFI\\Portals\\kernels\\6\.12\.2-portals-[0-9a-f]{8}\\vmlinuz$")
        self.assertEqual(main.initrd, [main.kernel.replace("vmlinuz", "initrd.img")])
        self.assertEqual(e["portals-6.12.1-portals"].kind, "previous")
        self.assertEqual(e["portals-6.12.1-portals"].title, "Portals with kernel 6.12.1-portals")
        self.assertEqual(e["safe-6.12.2-portals"].options,
                         f"root=UUID={ROOT_UUID} ro rootflags=subvol=@ single dis_ucode_ldr")
        # snapshots: same parameters as /etc/grub.d/42_portals_snapshots
        s12 = e["snapshot-12"]
        self.assertEqual(s12.kind, "snapshot")
        self.assertEqual(s12.title, "Snapshot 12: before apt (2026-12-01 10:00 UTC)")
        self.assertEqual(s12.options, f"root=UUID={ROOT_UUID} ro {PORTALS_OPTS} "
                         "rootflags=subvol=@snapshots/12/snapshot portals.snapshot=12")
        self.assertEqual(s12.kernel, e["portals-6.12.1-portals"].kernel)   # same file: shared
        self.assertIn("6.11.5-portals-", e["snapshot-11"].kernel)
        self.assertEqual(e["grub"].kind, "efi")
        self.assertEqual(e["grub"].kernel, "\\EFI\\portals\\shimx64.efi")
        self.assertEqual(len(plan.copies), 2 * 4)    # 3 installed + 1 snapshot kernel folders

    def test_conf_round_trip(self):
        self.standard()
        plan = bootmgr.plan_sync(self.sys, free=GIB)
        g, entries = bootmgr.parse_entries_conf(plan.conf)
        self.assertEqual(g, {"default": "portals-6.12.2-portals", "menu-timeout": "0",
                             "fail-timeout": "30", "tries": "2", "keywait": "300", "color": "brown", "look": "graphic", "windows": "auto",
                             "choice-timeout": "10", "windows-start": "direct"})
        self.assertEqual([x["id"] for x in entries], [x.id for x in plan.entries])
        self.assertEqual(entries[0]["options"], BASE_OPTS)
        self.assertTrue(all(len(x["options"]) < 1024 for x in entries if "options" in x))   # C limit

    def test_snapshot_limit_and_no_snapshots(self):
        self.standard()
        self.fs.write("/etc/portals/bootmgr.conf", "snapshots = 1\nprevious = 1\nsafe_mode = no\n")
        ids = [e.id for e in bootmgr.plan_sync(self.sys, free=GIB).entries]
        self.assertEqual(ids, ["portals-6.12.2-portals", "portals-6.12.1-portals", "snapshot-12", "grub"])
        shutil.rmtree(self.fs.snapdir)
        ids = [e.id for e in bootmgr.plan_sync(self.sys, free=GIB).entries]
        self.assertNotIn("snapshot-12", ids)

    def test_no_kernel(self):
        with self.assertRaises(bootmgr.BootMgrError):
            bootmgr.plan_sync(self.sys, free=GIB)

    def test_space(self):
        self.standard()
        big = b"x" * (3 * 1024 * 1024)
        self.fs.add_kernel("6.12.2-portals", initrd=big)
        self.fs.add_kernel("6.11.5-portals", initrd=big,
                           where=os.path.join(self.fs.snapdir, "11", "snapshot", "boot"))
        # room for the default kernel only (+ margin)
        plan = bootmgr.plan_sync(self.sys, free=bootmgr.MARGIN + len(big) + 4096)
        ids = [e.id for e in plan.entries]
        self.assertEqual(ids, ["portals-6.12.2-portals", "safe-6.12.2-portals", "portals-6.12.1-portals",
                               "portals-6.12.0-portals", "snapshot-12", "grub"])
        self.assertTrue(any("snapshot-11" in n or "Snapshot 11" in n for n in plan.notes))
        with self.assertRaisesRegex(bootmgr.BootMgrError, "Not enough space"):
            bootmgr.plan_sync(self.sys, free=bootmgr.MARGIN + 1024)

    def test_no_grub(self):
        shutil.rmtree(os.path.join(self.fs.esp, "EFI", "portals"))
        self.fs.add_kernel("6.12.2-portals")
        ids = [e.id for e in bootmgr.plan_sync(self.sys, free=GIB).entries]
        self.assertNotIn("grub", ids)


class TestSync(Base):
    def test_copy_then_nothing_then_update(self):
        self.standard()
        plan = bootmgr.sync(self.sys, log=self.log, free=GIB)
        for c in plan.copies:
            with open(c.src, "rb") as a, open(self.sys.esp_path(c.rel), "rb") as b:
                self.assertEqual(a.read(), b.read())
        g, entries = self.conf()
        self.assertEqual(g["default"], "portals-6.12.2-portals")
        # the ESP folder is GRUB's EFI/portals (FAT ignores case): no second folder
        self.assertEqual(sorted(os.listdir(os.path.join(self.fs.esp, "EFI"))), ["BOOT", "portals"])
        manifest = bootmgr.read_manifest(self.sys)
        self.assertEqual(len(manifest), 8)

        self.logged.clear()
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        self.assertFalse([m for m in self.logged if m.startswith("copying")])

        # new initrd for the default kernel: only that file is copied again
        self.fs.add_kernel("6.12.2-portals", initrd=b"INITRD new\n")
        self.logged.clear()
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        copied = [m for m in self.logged if m.startswith("copying")]
        self.assertEqual(len(copied), 1)
        self.assertIn("initrd.img-6.12.2-portals", copied[0])

        # a new kernel: it becomes the default, the oldest goes away
        self.fs.add_kernel("6.12.3-portals")
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        g, entries = self.conf()
        self.assertEqual(g["default"], "portals-6.12.3-portals")
        folders = os.listdir(self.sys.esp_path("kernels"))
        self.assertFalse([f for f in folders if f.startswith("6.12.0-portals")])
        self.assertTrue([f for f in folders if f.startswith("6.12.3-portals")])
        for e in entries:
            for f in [e["kernel"]] + e["initrd"]:
                path = bootmgr.ci_join(self.fs.esp, *f.strip("\\").split("\\"))
                self.assertTrue(os.path.isfile(path), f)

    def test_new_binary_is_copied(self):
        self.standard()
        self.fs.esp_write("EFI/portals/portalsboot.efi", b"MZ old")
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        with open(self.sys.esp_path("portalsboot.efi"), "rb") as f:
            self.assertEqual(f.read(), b"MZ fake portalsboot.efi")
        self.logged.clear()
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        self.assertFalse([m for m in self.logged if m.startswith("updating")])

    def test_dry_run_changes_nothing(self):
        self.standard()
        before = self.fs.tree(self.fs.esp)
        bootmgr.sync(self.sys, dry_run=True, log=self.log, free=GIB)
        self.assertEqual(before, self.fs.tree(self.fs.esp))
        self.assertTrue(any(m.startswith("would copy") for m in self.logged))
        self.assertTrue(any("| default portals-6.12.2-portals" in m for m in self.logged))

    def test_cli_if_installed_and_snapshot_boot(self):
        self.standard()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(bootmgr.main(["sync-bootmgr", "--if-installed"], self.sys), 0)
        self.assertFalse(os.path.exists(self.sys.esp_path("entries.conf")))
        self.fs.esp_write("EFI/portals/portalsboot.efi", b"MZ")
        self.fs.write("/proc/cmdline", "root=UUID=x rootflags=subvol=@snapshots/12/snapshot portals.snapshot=12\n")
        with contextlib.redirect_stdout(out):
            self.assertEqual(bootmgr.main(["sync-bootmgr", "--if-installed"], self.sys), 0)
        self.assertFalse(os.path.exists(self.sys.esp_path("entries.conf")))
        self.assertIn("started from a snapshot", out.getvalue())


class TestCore(Base):
    """Portals Core (package portals-core) on the ESP: entry kind app."""
    def setUp(self):
        super().setUp()
        self.standard()
        self.fs.esp_write("EFI/portals/portalsboot.efi", b"MZ fake portalsboot.efi")   # installed

    def esp(self, *parts):
        return bootmgr.ci_join(self.fs.esp, *parts)

    def run_main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = bootmgr.main(list(argv), self.sys)
        return rc, out.getvalue(), err.getvalue()

    def test_not_installed(self):
        plan = bootmgr.sync(self.sys, log=self.log, free=GIB)
        self.assertNotIn("app", [e.kind for e in plan.entries])
        self.assertFalse(os.path.exists(self.esp("PORTALS")))
        self.assertFalse(os.path.exists(self.esp("EFI", "PortalsCore")))

    def test_installed(self):
        self.fs.add_core(apps={"hello.exe": b"MZ hello", "tdll.dll": b"MZ tdll"})
        plan = bootmgr.sync(self.sys, log=self.log, free=GIB)
        ids = [e.id for e in plan.entries]
        self.assertEqual(ids[-2:], ["portals-core", "grub"])          # after the snapshots, before GRUB
        self.assertEqual(plan.default, "portals-6.12.2-portals")      # never the default
        g, entries = self.conf()
        core = next(e for e in entries if e["id"] == "portals-core")
        self.assertEqual(core, {"id": "portals-core", "kind": "app", "title": "Portals Core (preview)",
                                "path": "\\EFI\\PortalsCore\\BOOTX64.EFI", "initrd": []})
        self.assertIn("\nentry portals-core\nkind app\ntitle Portals Core (preview)\n"
                      "path \\EFI\\PortalsCore\\BOOTX64.EFI\n", plan.conf)
        want = {("EFI", "PortalsCore", "BOOTX64.EFI"): b"MZ fake Portals Core",
                ("PORTALS", "APPS", "hello.exe"): b"MZ hello", ("PORTALS", "APPS", "tdll.dll"): b"MZ tdll",
                ("PORTALS", "SYSTEM", "sysdll.dll"): b"MZ sysdll", ("PORTALS", "STARTUP.TXT"): b"ver\n"}
        for parts, data in want.items():
            with open(os.path.join(self.fs.esp, *parts), "rb") as f:
                self.assertEqual(f.read(), data, parts)
        manifest = bootmgr.read_manifest(self.sys)
        self.assertIn("/EFI/PortalsCore/BOOTX64.EFI", manifest)
        self.assertIn("/PORTALS/APPS/hello.exe", manifest)
        # nothing to do the second time
        self.logged.clear()
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        self.assertFalse([m for m in self.logged if m.startswith(("copying", "removing"))], self.logged)

    def test_update_and_dropped_app(self):
        self.fs.add_core(apps={"hello.exe": b"MZ hello", "old.exe": b"MZ old"})
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        os.remove(os.path.join(self.fs.core_dir, "apps", "old.exe"))
        with open(os.path.join(self.fs.core_dir, "BOOTX64.EFI"), "wb") as f:
            f.write(b"MZ new core")
        self.logged.clear()
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        copied = [m for m in self.logged if m.startswith("copying")]
        self.assertEqual(len(copied), 1)
        self.assertIn("\\EFI\\PortalsCore\\BOOTX64.EFI", copied[0])
        self.assertFalse(os.path.exists(self.esp("PORTALS", "APPS", "old.exe")))
        self.assertTrue(os.path.exists(self.esp("PORTALS", "APPS", "hello.exe")))
        self.assertNotIn("/PORTALS/APPS/old.exe", bootmgr.read_manifest(self.sys))

    def test_removed(self):
        self.fs.add_core()
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        self.fs.esp_write("PORTALS/CONFIG/SYSTEM", b"regf")               # written by Core itself
        self.fs.esp_write("Users/User/Desktop/x.txt", b"x")
        # prerm of portals-core: the package files are still there
        rc, out, err = self.run_main("sync-bootmgr", "--if-installed", "--no-core", "--dry-run")
        self.assertEqual(rc, 0, err)
        self.assertIn("would remove \\EFI\\PortalsCore and \\PORTALS", out)
        self.assertTrue(os.path.exists(self.esp("EFI", "PortalsCore", "BOOTX64.EFI")))
        rc, out, err = self.run_main("sync-bootmgr", "--if-installed", "--no-core", "--quiet")
        self.assertEqual(rc, 0, err)
        self.assertFalse(os.path.exists(self.esp("EFI", "PortalsCore")))
        self.assertFalse(os.path.exists(self.esp("PORTALS")))
        self.assertFalse(os.path.exists(self.esp("Users")))
        g, entries = self.conf()
        self.assertNotIn("portals-core", [e["id"] for e in entries])
        self.assertFalse([k for k in bootmgr.read_manifest(self.sys) if k.startswith("/")])
        # installed again, then the package is gone (no prerm ran): the next sync cleans up
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        self.assertTrue(os.path.exists(self.esp("PORTALS", "APPS", "hello.exe")))
        self.fs.remove_core_package()
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        self.assertFalse(os.path.exists(self.esp("PORTALS")))
        self.assertFalse(os.path.exists(self.esp("EFI", "PortalsCore")))

    def test_foreign_portals_folder_kept(self):
        """A \\PORTALS folder we did not put there (no manifest entries) is left alone."""
        self.fs.esp_write("PORTALS/APPS/mine.exe", b"MZ mine")
        self.fs.esp_write("Users/Someone/x", b"x")
        bootmgr.sync(self.sys, log=self.log, free=GIB, core=False)
        self.assertTrue(os.path.exists(self.esp("PORTALS", "APPS", "mine.exe")))
        self.fs.add_core()
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        bootmgr.sync(self.sys, log=self.log, free=GIB, core=False)
        self.assertTrue(os.path.exists(self.esp("Users", "Someone", "x")))   # not only Core's profile

    def test_space(self):
        self.fs.add_core(apps={"big.exe": b"x" * (2 * 1024 * 1024)})
        plan = bootmgr.plan_sync(self.sys, free=GIB)
        kernels = sum(c.size for c in plan.copies if not c.rel.startswith("/"))
        plan = bootmgr.plan_sync(self.sys, free=bootmgr.MARGIN + kernels + 1024 * 1024)
        self.assertNotIn("portals-core", [e.id for e in plan.entries])
        self.assertIn("snapshot-11", [e.id for e in plan.entries])     # kernels come first
        self.assertTrue(any("Portals Core (preview)" in n for n in plan.notes), plan.notes)
        self.assertFalse([c for c in plan.copies if c.rel.startswith("/")])

    def test_uninstall_bootmgr_removes_core(self):
        self.fs.add_core()
        bootmgr.sync(self.sys, log=self.log, free=GIB)
        self.sys.run = bootmgr._run
        with self.fs.path():
            bootmgr.apply(bootmgr.plan_uninstall(self.sys), self.sys, log=self.log)
        self.assertFalse(os.path.exists(self.esp("PORTALS")))
        self.assertFalse(os.path.exists(self.esp("EFI", "PortalsCore")))

    def test_package_scripts(self):
        """core/build-core.yml packs portals-core with these maintainer scripts."""
        yml = os.path.join(fakesys.TOP, "..", "core", "build-core.yml")
        with open(yml) as f:
            text = f.read()
        for name in ("postinst", "prerm"):
            m = re.search(r'cat > "\$root/DEBIAN/%s" <<\'EOF\'\n(.*?)\n\s*EOF\n' % name, text, re.S)
            self.assertTrue(m, f"no {name} in build-core.yml")
            script = textwrap.dedent(m.group(1))
            self.assertTrue(script.startswith("#!/bin/sh"), name)
            if shutil.which("shellcheck"):
                with tempfile.NamedTemporaryFile("w", suffix=".sh") as f:
                    f.write(script)
                    f.flush()
                    r = subprocess.run(["shellcheck", "-s", "sh", f.name], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stdout)
            if name == "postinst":
                self.assertIn("python3 -m portals.boot.bootmgr sync-bootmgr --if-installed --quiet", script)
            else:
                self.assertIn("sync-bootmgr --if-installed --no-core --quiet", script)
        self.assertIn("/usr/lib/portals/core", text)


class TestState(Base):
    def setUp(self):
        super().setUp()
        self.fs.esp_write("EFI/portals/portalsboot.efi", b"MZ")
        self.fs.esp_write("EFI/portals/state", b"# x\ntries=2\nlast=portals-6.12.2-portals\ngood=portals-6.12.1-portals\n")

    def test_confirm(self):
        self.fs.write_efivar("PortalsBootEntry", bootmgr.VENDOR_GUID,
                             "portals-6.12.2-portals\0".encode("utf-16-le"))
        self.assertTrue(bootmgr.confirm_boot(self.sys, log=self.log))
        self.assertEqual(bootmgr.read_state(self.sys),
                         {"tries": 0, "last": "portals-6.12.2-portals", "good": "portals-6.12.2-portals"})

    def test_not_ours_or_snapshot(self):
        self.assertFalse(bootmgr.confirm_boot(self.sys, log=self.log))       # no variable
        self.fs.write_efivar("PortalsBootEntry", bootmgr.VENDOR_GUID, "snapshot-12\0".encode("utf-16-le"))
        self.fs.write("/proc/cmdline", "root=UUID=x portals.snapshot=12\n")
        self.assertFalse(bootmgr.confirm_boot(self.sys, log=self.log))
        self.assertEqual(bootmgr.read_state(self.sys)["tries"], 2)

    def test_menu_next_boot(self):
        self.assertEqual(bootmgr.main(["--menu-next-boot", "-q"], self.sys), 0)
        self.assertTrue(os.path.isfile(self.sys.esp_path("oneshot")))
        os.remove(self.sys.esp_path("portalsboot.efi"))
        os.remove(self.sys.esp_path("oneshot"))
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            self.assertEqual(bootmgr.main(["--menu-next-boot"], self.sys), 1)
        self.assertIn("not installed", err.getvalue())

    def test_status(self):
        st = bootmgr.status(self.sys)
        self.assertTrue(st["installed"])
        self.assertEqual(st["state"]["good"], "portals-6.12.1-portals")


EFIBOOTMGR_V17 = """BootCurrent: 0001
Timeout: 0 seconds
BootOrder: 0001,0000
Boot0000* UiApp	FvVol(7cb8bdc9-f8eb-4f34-aaea-3ee4af6516a1)/FvFile(462caa21-7614-4503-836e-8ab6f4662331)
Boot0001* portals	HD(1,GPT,0b7e4f2a-aaaa,0x800,0x100000)/File(\\EFI\\portals\\shimx64.efi)
"""
EFIBOOTMGR_V18 = """BootCurrent: 0003
Timeout: 1 seconds
BootOrder: 0003,0001,0000
Boot0000* UiApp  FvVol(7cb8bdc9-f8eb-4f34-aaea-3ee4af6516a1)/FvFile(462caa21-7614-4503-836e-8ab6f4662331)
Boot0001* portals	HD(1,GPT,0b7e4f2a-aaaa,0x800,0x100000)/\\EFI\\portals\\shimx64.efi
      dp: 04 01 2a 00 01 00 00 00 00 08 00 00
Boot0003* Portals Boot Manager	HD(1,GPT,0b7e4f2a-aaaa,0x800,0x100000)/\\EFI\\Portals\\portalsboot.efi
"""


class TestEfibootmgr(Base):
    def test_parse(self):
        order, e = bootmgr.parse_efibootmgr(EFIBOOTMGR_V17)
        self.assertEqual(order, ["0001", "0000"])
        self.assertEqual(e["0001"].label, "portals")
        self.assertTrue(bootmgr._is_grub(e["0001"]))
        order, e = bootmgr.parse_efibootmgr(EFIBOOTMGR_V18)
        self.assertEqual(order, ["0003", "0001", "0000"])
        self.assertEqual(e["0000"].label, "UiApp")
        self.assertTrue(bootmgr._is_ours(e["0003"]))
        self.assertFalse(bootmgr._is_ours(e["0001"]))


class TestInstall(Base):
    def setUp(self):
        super().setUp()
        self.standard()
        self.sys.run = bootmgr._run
        self.enter = self.fs.path()
        self.enter.__enter__()
        self.addCleanup(self.enter.__exit__, None, None, None)

    def run_main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = bootmgr.main(list(argv), self.sys)
        return rc, out.getvalue(), err.getvalue()

    def test_dry_run(self):
        before = (self.fs.tree(self.fs.esp), self.fs.tree(self.fs.root), self.fs.efi())
        rc, out, err = self.run_main("install-bootmgr", "--dry-run")
        self.assertEqual(rc, 0, err)
        self.assertIn("would run: efibootmgr --create --disk /dev/sda --part 1 --label "
                      "'Portals Boot Manager' --loader '\\EFI\\Portals\\portalsboot.efi'", out)
        self.assertIn("would copy", out)
        self.assertIn("would write", out)
        self.assertEqual(before, (self.fs.tree(self.fs.esp), self.fs.tree(self.fs.root), self.fs.efi()))
        self.assertEqual([c for c in self.fs.calls() if not c.endswith(" -v") and "findmnt" not in c
                          and "lsblk" not in c], [])

    def test_install_and_uninstall(self):
        rc, out, err = self.run_main("install-bootmgr")
        self.assertEqual(rc, 0, err)
        efi = self.fs.efi()
        ours = [n for n, e in efi["entries"].items() if e["label"] == "Portals Boot Manager"]
        self.assertEqual(len(ours), 1)
        self.assertEqual(efi["entries"][ours[0]]["disk"], "/dev/sda")
        self.assertEqual(efi["order"], [ours[0], "0001", "0000", "0002"])   # ours, GRUB, the rest
        self.assertTrue(os.path.isfile(self.sys.esp_path("portalsboot.efi")))
        self.assertTrue(os.path.isfile(self.sys.esp_path("entries.conf")))
        for h in bootmgr.HOOK_PATHS:
            self.assertTrue(os.access(self.fs.p(h), os.X_OK), h)
        for u in bootmgr.UNITS:
            self.assertTrue(os.path.isfile(self.fs.p(f"/etc/systemd/system/{u}")))
        self.assertIn("systemctl enable portals-bootmgr-ok.service portals-bootmgr-snapshots.path",
                      self.fs.calls())
        # GRUB untouched
        self.assertEqual(self.fs.tree(os.path.join(self.fs.esp, "EFI", "BOOT")),
                         {"BOOTX64.EFI": b"grub fallback shim"})
        self.assertTrue(os.path.isfile(os.path.join(self.fs.esp, "EFI", "portals", "grubx64.efi")))

        # again: no second firmware entry
        rc, out, err = self.run_main("install-bootmgr")
        self.assertEqual(rc, 0, err)
        efi = self.fs.efi()
        self.assertEqual(len([e for e in efi["entries"].values() if e["label"] == "Portals Boot Manager"]), 1)
        self.assertEqual(efi["order"][:2], [ours[0], "0001"])

        # switch back to GRUB
        rc, out, err = self.run_main("uninstall-bootmgr")
        self.assertEqual(rc, 0, err)
        efi = self.fs.efi()
        self.assertEqual(efi["order"], ["0001", "0000", "0002"])
        self.assertNotIn(ours[0], efi["entries"])
        left = sorted(os.listdir(os.path.join(self.fs.esp, "EFI", "portals")))
        self.assertEqual(left, ["grub.cfg", "grubx64.efi", "shimx64.efi"])
        for h in bootmgr.HOOK_PATHS:
            self.assertFalse(os.path.exists(self.fs.p(h)))
        self.assertIn("systemctl disable portals-bootmgr-ok.service portals-bootmgr-snapshots.path",
                      self.fs.calls())

    def test_duplicates_and_order_repair(self):
        st = self.fs.efi()
        for num in ("0005", "0006"):
            st["entries"][num] = {"label": "Portals Boot Manager",
                                  "path": "HD(1,GPT,x)/File(\\EFI\\Portals\\portalsboot.efi)"}
        st["order"] = ["0000", "0006", "0002", "0001", "0005"]
        with open(self.fs.state, "w") as f:
            json.dump(st, f)
        self.assertEqual(self.run_main("install-bootmgr")[0], 0)
        efi = self.fs.efi()
        self.assertEqual(efi["order"], ["0005", "0001", "0000", "0002"])
        self.assertNotIn("0006", efi["entries"])
        self.assertFalse([c for c in self.fs.calls() if "--create" in c])

    def test_fallback(self):
        self.assertEqual(self.run_main("install-bootmgr", "--fallback")[0], 0)
        boot = os.path.join(self.fs.esp, "EFI", "BOOT", "BOOTX64.EFI")
        with open(boot, "rb") as f:
            self.assertEqual(f.read(), b"MZ fake portalsboot.efi")
        self.assertEqual(self.run_main("uninstall-bootmgr")[0], 0)
        with open(boot, "rb") as f:
            self.assertEqual(f.read(), b"grub fallback shim")

    def test_refusals(self):
        self.fs.write_efivar("SecureBoot", bootmgr.GLOBAL_GUID, b"\x01")
        rc, out, err = self.run_main("install-bootmgr")
        self.assertEqual(rc, 1)
        self.assertIn("Secure Boot is on", err)
        rc, out, err = self.run_main("install-bootmgr", "--if-possible")
        self.assertEqual(rc, 0)
        self.assertIn("keeping GRUB", err)
        self.assertFalse(os.path.exists(self.sys.esp_path("portalsboot.efi")))
        self.assertEqual(self.run_main("install-bootmgr", "--force")[0], 0)

    def test_not_uefi(self):
        shutil.rmtree(self.fs.p("/sys/firmware"))
        rc, out, err = self.run_main("install-bootmgr")
        self.assertEqual(rc, 1)
        self.assertIn("not started with UEFI", err)

    def test_esp_not_mounted(self):
        with open(os.path.join(self.fs.bin, "findmnt"), "w") as f:
            f.write("#!/bin/sh\nexit 1\n")
        rc, out, err = self.run_main("install-bootmgr")
        self.assertEqual(rc, 1)
        self.assertIn("not mounted", err)

    def test_missing_binary(self):
        os.remove(self.fs.efi_binary)
        rc, out, err = self.run_main("install-bootmgr")
        self.assertEqual(rc, 1)
        self.assertIn("portals-bootmgr", err)


class TestFiles(unittest.TestCase):
    def test_units(self):
        for name, text in bootmgr.UNITS.items():
            cp = configparser.ConfigParser(strict=True, interpolation=None)
            cp.optionxform = str
            cp.read_string(text)
            self.assertIn("Unit", cp, name)
        ok = configparser.ConfigParser(interpolation=None)
        ok.optionxform = str
        ok.read_string(bootmgr.UNITS["portals-bootmgr-ok.service"])
        self.assertEqual(ok["Unit"]["ConditionKernelCommandLine"], "!portals.snapshot")
        self.assertIn("bootmgr-ok", ok["Service"]["ExecStart"])

    @unittest.skipUnless(shutil.which("shellcheck"), "shellcheck not installed")
    def test_hook_shellcheck(self):
        with tempfile.NamedTemporaryFile("w", suffix=".sh") as f:
            f.write(bootmgr.HOOK)
            f.flush()
            r = subprocess.run(["shellcheck", "-s", "sh", f.name], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)

    def test_hook_runs_sync(self):
        self.assertIn("python3 -m portals.boot.bootmgr sync-bootmgr --if-installed --quiet", bootmgr.HOOK)

    def test_py_compile(self):
        with tempfile.TemporaryDirectory() as d:
            for f in (bootmgr.__file__, fakesys.__file__):
                py_compile.compile(f, doraise=True, cfile=os.path.join(d, "x.pyc"))


if __name__ == "__main__":
    unittest.main()
