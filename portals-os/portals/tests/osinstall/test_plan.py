"""Unit tests for the Install Portals engine (no disks are touched).

Run:  python3 -m pytest tests/osinstall   (or: python3 tests/osinstall/test_plan.py)
"""
import json
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))

from portals.osinstall import plan as P  # noqa: E402
from portals.osinstall import steps as S  # noqa: E402
from portals.osinstall.actions import Cmd, Func, WriteFile  # noqa: E402
from portals.osinstall.disks import parse_lsblk  # noqa: E402
from portals.osinstall.runner import (ActionFailed, InstallError, plan_steps,  # noqa: E402
                                      plan_text, run_install)

T = P.TARGET


def make_plan(**kw):
    d = dict(disk="/dev/sda", firmware="uefi", timezone="Europe/Berlin", locale="de_DE.UTF-8",
             keyboard="de", hostname="alex-portals", full_name="Alex Smith", username="alex",
             password="s3cret", source=P.LIVE_SQUASHFS)
    d.update(kw)
    return P.Plan(**d)


class FakeProbe(S.PlanProbe):
    def uuid(self, dev):
        return {"/dev/sda1": "AAAA-1111", "/dev/sda2": "root-uuid-2",
                "/dev/sda3": "root-uuid-3", "/dev/nvme0n1p1": "EEEE-0001",
                "/dev/nvme0n1p2": "nvme-root"}[dev]


def argvs(plan, key, probe=None):
    step = next(s for s in S.STEPS if s.key == key)
    return [a.argv for a in step.actions(plan, probe or FakeProbe(plan)) if isinstance(a, Cmd)]


def writes(plan, key, probe=None):
    step = next(s for s in S.STEPS if s.key == key)
    return {a.path: a for a in step.actions(plan, probe or FakeProbe(plan))
            if isinstance(a, WriteFile)}


class PartitionTests(unittest.TestCase):
    def test_partition_paths(self):
        self.assertEqual(P.partition_path("/dev/sda", 1), "/dev/sda1")
        self.assertEqual(P.partition_path("/dev/nvme0n1", 2), "/dev/nvme0n1p2")
        self.assertEqual(P.partition_path("/dev/mmcblk0", 1), "/dev/mmcblk0p1")
        p = make_plan(disk="/dev/vda", firmware="bios")
        self.assertEqual((p.bios_grub_part, p.efi_part, p.root_part),
                         ("/dev/vda1", "/dev/vda2", "/dev/vda3"))
        p = make_plan(disk="/dev/nvme0n1")
        self.assertEqual((p.bios_grub_part, p.efi_part, p.root_part),
                         (None, "/dev/nvme0n1p1", "/dev/nvme0n1p2"))

    def test_uefi_commands(self):
        p = make_plan()
        cmds = argvs(p, "partition")
        self.assertEqual(cmds[0], ["parted", "-s", "-a", "optimal", "/dev/sda", "--",
                                   "mklabel", "gpt",
                                   "mkpart", "EFI", "fat32", "1MiB", "513MiB",
                                   "set", "1", "esp", "on",
                                   "mkpart", "Portals", "btrfs", "513MiB", "100%"])
        self.assertNotIn("bios_grub", cmds[0])
        self.assertEqual(argvs(p, "format"),
                         [["mkfs.fat", "-F", "32", "-n", "EFI", "/dev/sda1"],
                          ["mkfs.btrfs", "-f", "-L", "Portals", "/dev/sda2"]])
        boot = argvs(p, "bootloader")
        base = ["chroot", T, "grub-install", "--target=x86_64-efi", "--efi-directory=/boot/efi",
                "--bootloader-id=portals", "--uefi-secure-boot"]
        self.assertEqual(boot[0], base)
        self.assertEqual(boot[1], base + ["--removable", "--no-nvram"])
        self.assertEqual(boot[2], ["chroot", T, "update-initramfs", "-u", "-k", "all"])
        self.assertEqual(boot[3], ["chroot", T, "update-grub"])
        self.assertEqual(boot[4], ["chroot", T, "portals", "boot", "install-bootmgr",
                                   "--if-possible"])
        mounts = argvs(p, "chroot")
        self.assertIn(["mount", "-t", "efivarfs", "efivarfs", T + "/sys/firmware/efi/efivars"],
                      mounts)
        for src in ("/dev", "/run"):
            self.assertIn(["mount", "--bind", src, T + src], mounts)

    def test_bios_commands(self):
        p = make_plan(firmware="bios")
        part = argvs(p, "partition")[0]
        self.assertEqual(part[8:16], ["mkpart", "biosgrub", "1MiB", "2MiB",
                                      "set", "1", "bios_grub", "on"])
        self.assertIn("esp", part)
        self.assertEqual(part[-4:], ["Portals", "btrfs", "514MiB", "100%"])
        self.assertEqual(argvs(p, "format")[1][-1], "/dev/sda3")
        boot = argvs(p, "bootloader")
        self.assertEqual(boot[0], ["chroot", T, "grub-install", "--target=i386-pc", "/dev/sda"])
        self.assertFalse(any("x86_64-efi" in " ".join(c) for c in boot))
        self.assertFalse(any("efivarfs" in c for c in argvs(p, "chroot")))

    def test_subvolumes_and_mounts(self):
        p = make_plan()
        sub = argvs(p, "subvolumes")
        for name in ("@", "@home", "@capsules", "@snapshots"):
            self.assertIn(["btrfs", "subvolume", "create", f"{T}/{name}"], sub)
        m = argvs(p, "mount")
        self.assertEqual(m[0], ["mount", "-t", "btrfs", "-o", "subvol=/@,compress=zstd:1,noatime",
                                "/dev/sda2", T])
        self.assertIn(["mount", "-t", "btrfs", "-o",
                       "subvol=/@capsules,compress=zstd:1,noatime", "/dev/sda2",
                       T + "/var/lib/portals/capsules"], m)
        self.assertEqual(m[-1], ["mount", "-t", "vfat", "-o", "umask=0077", "/dev/sda1",
                                 T + "/boot/efi"])

    def test_copy_from_squashfs_file_and_dir(self):
        p = make_plan()
        c = argvs(p, "copy")
        self.assertEqual(c[1], ["mount", "-t", "squashfs", "-o", "loop,ro", P.LIVE_SQUASHFS,
                                P.SOURCE_MNT])
        rsync = c[2]
        self.assertEqual(rsync[0], "rsync")
        self.assertEqual(rsync[-2:], [P.SOURCE_MNT + "/", T + "/"])
        for ex in ("/proc/*", "/sys/*", "/dev/*", "/run/*", "/tmp/*", "/mnt/*", "/media/*"):
            self.assertIn(f"--exclude={ex}", rsync)
        with tempfile.TemporaryDirectory() as d:
            c = argvs(make_plan(source=d), "copy")
            self.assertEqual(c[0][-2:], [d + "/", T + "/"])
            self.assertFalse(any(x[:2] == ["mount", "-t"] for x in c))
        # The live-boot rootfs path counts as a directory even when it is absent here.
        self.assertEqual(argvs(make_plan(source=P.LIVE_ROOTFS), "copy")[0][0], "rsync")

    def test_prepare_unmounts_and_wipes(self):
        p = make_plan()

        class Busy(FakeProbe):
            def mounted(self, disk):
                return ["/media/alex/Data", "[SWAP]"]

            def partitions(self, disk):
                return ["/dev/sda1", "/dev/sda2"]
        c = argvs(p, "prepare", Busy(p))
        self.assertEqual(c, [["umount", "-R", T], ["umount", "/media/alex/Data"],
                             ["wipefs", "-a", "-f", "/dev/sda1"],
                             ["wipefs", "-a", "-f", "/dev/sda2"],
                             ["wipefs", "-a", "-f", "/dev/sda"]])

    def test_live_packages_removed(self):
        p = make_plan()

        class Pk(FakeProbe):
            def installed_packages(self):
                return {"live-boot", "live-config", "calamares", "calamares-settings-debian",
                        "plasma-desktop", "user-setup"}
        c = argvs(p, "packages", Pk(p))
        self.assertEqual(c[0], ["chroot", T, "apt-get", "purge", "-y", "calamares",
                                "calamares-settings-debian", "live-boot", "live-config"])
        self.assertEqual(c[-1], ["rm", "-f", T + S.INSTALLER_DESKTOP])

    def test_missing_kernel_copied_from_medium(self):
        p = make_plan()

        class NoKernel(FakeProbe):
            def kernels_in_boot(self):
                return []

            def kernel_versions(self):
                return ["6.12.9-amd64"]
        c = argvs(p, "bootloader", NoKernel(p))
        self.assertEqual(c[0], ["cp", S.LIVE_KERNEL, T + "/boot/vmlinuz-6.12.9-amd64"])
        self.assertIn(["chroot", T, "update-initramfs", "-c", "-k", "all"], c)


class FilesTests(unittest.TestCase):
    def test_fstab(self):
        p = make_plan()
        fstab = writes(p, "configure")[T + "/etc/fstab"].content
        lines = [ln for ln in fstab.splitlines() if not ln.startswith("#")]
        self.assertEqual(lines, [
            "UUID=root-uuid-2  /  btrfs  subvol=/@,compress=zstd:1,noatime  0  0",
            "UUID=root-uuid-2  /home  btrfs  subvol=/@home,compress=zstd:1,noatime  0  0",
            "UUID=root-uuid-2  /var/lib/portals/capsules  btrfs  "
            "subvol=/@capsules,compress=zstd:1,noatime  0  0",
            "UUID=root-uuid-2  /.snapshots  btrfs  subvol=/@snapshots,compress=zstd:1,noatime"
            "  0  0",
            "UUID=AAAA-1111  /boot/efi  vfat  umask=0077  0  1"])
        fstab_bios = writes(make_plan(firmware="bios"), "configure")[T + "/etc/fstab"].content
        self.assertIn("UUID=root-uuid-3  /  btrfs", fstab_bios)

    def test_system_files(self):
        p = make_plan()
        w = writes(p, "configure")
        self.assertEqual(w[T + "/etc/hostname"].content, "alex-portals\n")
        self.assertIn("127.0.1.1\talex-portals", w[T + "/etc/hosts"].content)
        self.assertEqual(w[T + "/etc/default/locale"].content, "LANG=de_DE.UTF-8\n")
        self.assertEqual(w[T + "/etc/timezone"].content, "Europe/Berlin\n")
        self.assertIn('XKBLAYOUT="de"', w[T + "/etc/default/keyboard"].content)
        self.assertIn(["ln", "-sfn", "/usr/share/zoneinfo/Europe/Berlin", T + "/etc/localtime"],
                      argvs(p, "configure"))
        self.assertIn(["chroot", T, "locale-gen"], argvs(p, "configure"))

    def test_enable_locales(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "locale.gen")
            with open(path, "w") as f:
                f.write("# de_DE.UTF-8 UTF-8\n# en_US.UTF-8 UTF-8\n# fr_FR.UTF-8 UTF-8\n")
            S.enable_locales(path, ["de_DE.UTF-8 UTF-8", "en_US.UTF-8 UTF-8", "xx_YY.UTF-8 UTF-8"])
            with open(path) as f:
                self.assertEqual(f.read().splitlines(),
                                 ["de_DE.UTF-8 UTF-8", "en_US.UTF-8 UTF-8",
                                  "# fr_FR.UTF-8 UTF-8", "xx_YY.UTF-8 UTF-8"])


class AccountTests(unittest.TestCase):
    def test_username_derivation(self):
        self.assertEqual(P.derive_username("Alex Smith"), "alex")
        self.assertEqual(P.derive_username("  Zoë van der Berg"), "zoe")
        self.assertEqual(P.derive_username("José-María"), "jose-maria")
        self.assertEqual(P.derive_username("O'Brien"), "obrien")
        self.assertEqual(P.derive_username("42 Douglas"), "u42")
        self.assertEqual(P.derive_username("Root"), "root1")
        self.assertEqual(P.derive_username("Portals"), "portals1")
        self.assertEqual(P.derive_username(""), "")
        self.assertEqual(P.derive_username("李"), "")
        self.assertEqual(P.derive_hostname("alex"), "alex-portals")
        self.assertEqual(P.derive_hostname(""), "portals-pc")

    def test_password(self):
        p = make_plan()
        c = argvs(p, "user")
        self.assertEqual(c[0], ["chroot", T, "useradd", "-m", "-s", "/bin/bash", "-U",
                                "-c", "Alex Smith", "-G",
                                "sudo,adm,audio,video,netdev,plugdev,lpadmin", "alex"])
        step = next(s for s in S.STEPS if s.key == "user")
        chp = [a for a in step.actions(p, FakeProbe(p)) if isinstance(a, Cmd)][1]
        self.assertEqual(chp.argv, ["chroot", T, "chpasswd"])
        self.assertEqual(chp.input, "alex:s3cret\n")
        self.assertNotIn("s3cret", chp.render())
        self.assertNotIn("s3cret", plan_text(p))
        self.assertNotIn("s3cret", repr(p))
        self.assertNotIn(T + "/etc/sudoers.d/portals-nopasswd", writes(p, "user"))

    def test_no_password(self):
        p = make_plan(password="", no_password=True)
        self.assertEqual(p.problems(), [])
        c = argvs(p, "user")
        self.assertIn(["chroot", T, "passwd", "-d", "alex"], c)
        self.assertFalse(any("chpasswd" in x for x in c))
        sudo = writes(p, "user")[T + "/etc/sudoers.d/portals-nopasswd"]
        self.assertEqual(sudo.mode, 0o440)
        self.assertIn("alex ALL=(ALL:ALL) NOPASSWD: ALL", sudo.content)
        # an empty password is only allowed with the box ticked
        self.assertTrue(any("password" in x.lower()
                            for x in make_plan(password="").problems()))
        self.assertTrue(make_plan(no_password=True).problems())  # box ticked + a password

    def test_groups_filtered_and_autologin(self):
        p = make_plan(autologin=True, keyboard="us")

        class NoLp(FakeProbe):
            def target_groups(self):
                return {"sudo", "adm", "audio", "video", "netdev", "plugdev"}
        c = argvs(p, "user", NoLp(p))
        self.assertIn("sudo,adm,audio,video,netdev,plugdev", c[0])
        w = writes(p, "user")
        conf = w[T + "/etc/sddm.conf.d/50-portals-autologin.conf"].content
        self.assertIn("[Autologin]\nUser=alex\n", conf)
        self.assertNotIn(T + "/home/alex/.config/kxkbrc", w)
        self.assertIn(T + "/home/alex/.config/kxkbrc", writes(make_plan(), "user"))

    def test_validation(self):
        self.assertEqual(make_plan().problems(), [])
        bad = make_plan(username="Alex", hostname="-x-", timezone="../etc", disk="")
        text = "\n".join(bad.problems())
        for word in ("user name", "computer name", "time zone", "disk"):
            self.assertIn(word, text.lower())
        self.assertIn("reserved", "\n".join(make_plan(username="root").problems()))
        with self.assertRaises(P.PlanError):
            make_plan(full_name="a:b").check()


class LsblkTests(unittest.TestCase):
    LSBLK = {"blockdevices": [
        {"name": "loop0", "path": "/dev/loop0", "size": 3000000000, "model": None,
         "type": "loop", "rm": False, "tran": None, "mountpoint": "/run/live/rootfs/x"},
        {"name": "sda", "path": "/dev/sda", "size": 512110190592, "model": "Samsung SSD 870",
         "type": "disk", "rm": False, "tran": "sata", "mountpoint": None,
         "children": [{"name": "sda1", "path": "/dev/sda1", "size": 500000000000,
                       "type": "part", "rm": False, "mountpoint": None}]},
        {"name": "sdb", "path": "/dev/sdb", "size": 32000000000, "model": "SanDisk Ultra",
         "type": "disk", "rm": True, "tran": "usb", "mountpoint": None,
         "children": [{"name": "sdb1", "path": "/dev/sdb1", "size": 4000000000,
                       "type": "part", "rm": True, "mountpoint": "/run/live/medium"}]},
        {"name": "nvme0n1", "path": "/dev/nvme0n1", "size": "1000204886016",
         "model": "WD Blue SN580 ", "type": "disk", "rm": "0", "tran": "nvme",
         "mountpoint": None, "children": [
             {"name": "nvme0n1p1", "path": "/dev/nvme0n1p1", "size": 1000000000,
              "type": "part", "mountpoint": "/media/user/Data"}]},
        {"name": "sdc", "path": "/dev/sdc", "size": 8000000000, "model": "Tiny",
         "type": "disk", "rm": True, "tran": "usb", "mountpoint": None},
        {"name": "sr0", "path": "/dev/sr0", "size": 4000000000, "model": "DVD",
         "type": "rom", "rm": True, "tran": "sata", "mountpoint": None},
        {"name": "zram0", "path": "/dev/zram0", "size": 4000000000, "model": None,
         "type": "disk", "rm": False, "tran": None, "mountpoint": "[SWAP]"},
    ]}

    def test_parse(self):
        disks = parse_lsblk(json.dumps(self.LSBLK))
        self.assertEqual([d.name for d in disks], ["sda", "nvme0n1", "sdc"])
        sda, nvme, sdc = disks
        self.assertTrue(sda.usable)
        self.assertEqual((sda.size, sda.model, sda.tran), (512110190592, "Samsung SSD 870", "sata"))
        self.assertEqual(sda.label, "Samsung SSD 870 (SATA)")
        self.assertFalse(nvme.usable)
        self.assertIn("/media/user/Data", nvme.reason)
        self.assertEqual(nvme.size, 1000204886016)
        self.assertEqual(nvme.model, "WD Blue SN580")
        self.assertFalse(sdc.usable)
        self.assertIn("too small", sdc.reason)
        self.assertTrue(sdc.removable)

    def test_live_medium_by_device(self):
        data = json.loads(json.dumps(self.LSBLK))
        data["blockdevices"][2]["children"][0]["mountpoint"] = None   # not visible as mount
        names = [d.name for d in parse_lsblk(data)]
        self.assertIn("sdb", names)
        names = [d.name for d in parse_lsblk(data, live_devices=["/dev/sdb1"])]
        self.assertNotIn("sdb", names)
        # an isohybrid stick mounted as the whole device
        names = [d.name for d in parse_lsblk(data, live_devices=["/dev/sda"])]
        self.assertNotIn("sda", names)


class FakeExecutor:
    def __init__(self, fail_at=None):
        self.fail_at = fail_at   # (step title, substring of the action) or None
        self.ran = []
        self.current = None

    def run(self, action, log, progress):
        self.ran.append(action.render())
        if self.fail_at and self.fail_at in action.render():
            raise ActionFailed(f"{action.render().split()[0]} exited with code 1: boom")
        if isinstance(action, Cmd) and action.progress:
            progress(0.5)
            progress(1.0)
        return 0


class RunnerTests(unittest.TestCase):
    def run_plan(self, fail_at=None, **kw):
        tmp = tempfile.mkdtemp()
        p = make_plan(log_path=os.path.join(tmp, "install.log"), **kw)
        ex = FakeExecutor(fail_at)
        prog, logs = [], []
        err = None
        try:
            run_install(p, probe=FakeProbe(p), executor=ex,
                        on_progress=lambda f, t: prog.append((f, t)), on_log=logs.append)
        except InstallError as e:
            err = e
        return p, ex, prog, logs, err

    def test_success(self):
        p, ex, prog, logs, err = self.run_plan()
        self.assertIsNone(err)
        self.assertEqual(prog[-1], (1.0, "Done"))
        fr = [f for f, _ in prog]
        self.assertEqual(fr, sorted(fr))   # never goes backwards
        self.assertEqual(ex.ran[-1], f"umount -R {T}")
        with open(p.log_path) as f:
            text = f.read()
        self.assertIn("finished successfully", text)
        self.assertNotIn("s3cret", text)
        # everything plan_text prints is what the runner ran
        printed = [a.render() for _s, acts in plan_steps(p, FakeProbe(p)) for a in acts]
        self.assertEqual(printed, ex.ran)

    def test_failure_names_the_step(self):
        p, ex, prog, logs, err = self.run_plan(fail_at="mkfs.btrfs")
        self.assertIsNotNone(err)
        self.assertEqual(err.step_no, 3)
        self.assertEqual(err.step_title, "Formatting")
        self.assertIn("boom", err.message)
        self.assertIn("Step 3 (Formatting) failed", str(err))
        self.assertFalse(any(r.startswith("mount -t btrfs") for r in ex.ran))  # stopped
        self.assertEqual(ex.ran[-1], f"umount -R {T}  || true")                 # cleaned up
        with open(p.log_path) as f:
            self.assertIn("!!! Step 3 (Formatting) failed", f.read())

    def test_failure_at_every_step(self):
        for no, step in enumerate(S.STEPS, 1):
            first = step.actions(make_plan(), FakeProbe(make_plan()))
            if not first:
                continue
            needle = first[-1].render()
            p, ex, prog, logs, err = self.run_plan(fail_at=needle)
            self.assertIsNotNone(err, step.title)
            # the needle may appear earlier (e.g. "umount -R" in prepare and finish)
            self.assertLessEqual(err.step_no, no)

    def test_func_errors_are_reported(self):
        p = make_plan(log_path=os.path.join(tempfile.mkdtemp(), "l.log"))

        def boom():
            raise S.StepFailed("no space left")
        steps = [S.Step("a", "First", 1, lambda pl, pr: [Cmd(["true"])]),
                 S.Step("b", "Second", 1, lambda pl, pr: [Func("explode", boom)])]
        from portals.osinstall.runner import RealExecutor

        class NoCleanup(RealExecutor):
            def _cmd(self, cmd, log, progress):
                return 0
        with self.assertRaises(InstallError) as cm:
            run_install(p, steps=steps, probe=FakeProbe(p), executor=NoCleanup())
        self.assertEqual((cm.exception.step_no, cm.exception.step_title), (2, "Second"))
        self.assertEqual(cm.exception.message, "no space left")

    def test_real_executor_reports_exit_code(self):
        from portals.osinstall.runner import RealExecutor
        lines, prog = [], []
        ex = RealExecutor()
        with self.assertRaises(ActionFailed) as cm:
            ex.run(Cmd(["sh", "-c", "echo first; echo 'it broke' >&2; exit 3"]),
                   lines.append, prog.append)
        self.assertIn("code 3", str(cm.exception))
        self.assertIn("it broke", str(cm.exception))
        ex.run(Cmd(["sh", "-c", "printf '10%%\\r50%%\\r100%%\\n'"], progress=True),
               lines.append, prog.append)
        self.assertEqual(prog, [0.1, 0.5, 1.0])
        ex.run(Cmd(["cat"], input="x:y\n"), lines.append, prog.append)
        self.assertIn("  x:y", lines)
        with tempfile.TemporaryDirectory() as d:
            ex.run(WriteFile(os.path.join(d, "a/b"), "hi\n", 0o600), lines.append, prog.append)
            self.assertEqual(os.stat(os.path.join(d, "a/b")).st_mode & 0o777, 0o600)

    def test_invalid_plan_rejected_before_anything_runs(self):
        ex = FakeExecutor()
        with self.assertRaises(P.PlanError):
            run_install(make_plan(password=""), probe=FakeProbe(make_plan()), executor=ex)
        self.assertEqual(ex.ran, [])

    def test_plan_cli(self):
        from portals.osinstall import cli
        import contextlib
        import io
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = cli.main(["--plan", "--disk", "/dev/vda", "--firmware", "bios",
                           "--full-name", "Test Person", "--no-password"])
        self.assertEqual(rc, 0)
        text = out.getvalue()
        self.assertIn("grub-install --target=i386-pc /dev/vda", text)
        self.assertIn("passwd -d test", text)
        self.assertIn("mkfs.btrfs -f -L Portals /dev/vda3", text)


if __name__ == "__main__":
    unittest.main()
