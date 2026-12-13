#!/usr/bin/env python3
"""QEMU + OVMF tests of the Portals Boot Manager (run by bootmgr/test.sh).

The test ESP is made by the real Linux side (portals.boot.bootmgr sync) from
a fake installed system (portals/tests/bootmgr/fakesys.py): three Portals
kernels, two snapshots, GRUB. Every "vmlinuz" is out/fakekernel.efi (plus a
tag, so the copies differ), which prints its command line and initrd and
powers off. Each scenario boots its own copy of the disk image.

Prints PASS/FAIL per scenario; exit status 1 on any failure.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
BOOTMGR = os.path.dirname(HERE)
OUT = os.path.join(BOOTMGR, "out")
TOP = os.path.dirname(BOOTMGR)
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(TOP, "portals", "tests", "bootmgr"))

import qemu  # noqa: E402
from fakesys import FakeSystem, ROOT_UUID  # noqa: E402
from portals.boot import bootmgr  # noqa: E402

PORTALS_OPTS = "quiet splash loglevel=3 rd.udev.log_level=3 vt.global_cursor_default=0"
BASE_OPTS = f"root=UUID={ROOT_UUID} ro rootflags=subvol=@ {PORTALS_OPTS}"
UP, DOWN, ENTER = b"\x1b[A", b"\x1b[B", b"\r"
TIMEOUT = int(os.environ.get("TIMEOUT", "120"))


def sh(*argv, **kw):
    return subprocess.run(argv, check=True, capture_output=True, **kw)


class Disk:
    """The test ESP as a GPT disk image; mtools work on the partition at 1 MiB."""
    def __init__(self, path):
        self.path = path
        self.part = f"{path}@@1M"

    def read(self, dos_path):
        r = subprocess.run(["mtype", "-i", self.part, "::" + dos_path.replace("\\", "/")],
                           capture_output=True, text=True)
        return r.stdout if r.returncode == 0 else None

    def write(self, dos_path, text):
        with tempfile.NamedTemporaryFile("w", delete=False) as f:
            f.write(text)
        sh("mcopy", "-o", "-i", self.part, f.name, "::" + dos_path.replace("\\", "/"))
        os.remove(f.name)

    def delete(self, dos_path):
        sh("mdel", "-i", self.part, "::" + dos_path.replace("\\", "/"))


def make_fat_disk(work, esp, name, size_mib=64):
    fat = os.path.join(work, f"{name}.fat")
    with open(fat, "wb") as f:
        f.truncate(size_mib * 1024 * 1024)
    sh("mformat", "-i", fat, "-F", "-v", "EFI", "::")
    for entry_name in os.listdir(esp):
        sh("mcopy", "-s", "-i", fat, os.path.join(esp, entry_name), "::/")
    disk = os.path.join(work, f"{name}.img")
    sh(sys.executable, os.path.join(BOOTMGR, "tools", "mkgpt.py"), disk, fat)
    os.remove(fat)
    return disk


def install_bootmgr_files(system, esp):
    """The boot manager: installed path and the removable-media path firmware starts here."""
    shutil.copy(os.path.join(OUT, "portalsboot.efi"), system.esp_path("portalsboot.efi"))
    boot = os.path.join(esp, "EFI", "BOOT")
    os.makedirs(boot, exist_ok=True)
    shutil.copy(os.path.join(OUT, "portalsboot.efi"), os.path.join(boot, "BOOTX64.EFI"))


def build_esp(work):
    """Fake system -> bootmgr.sync -> ESP folder -> FAT -> GPT disk. Returns (disk, plan)."""
    fs = FakeSystem(os.path.join(work, "fake"))
    with open(os.path.join(OUT, "fakekernel.efi"), "rb") as f:
        fake = f.read()
    for v in ("6.12.2-portals", "6.12.1-portals", "6.12.0-portals"):
        fs.add_kernel(v, vmlinuz=fake + f"\0TAG {v}\0".encode(), initrd=f"INITRD {v}\n".encode())
    fs.add_snapshot(12, "pre", "apt", "2026-12-01 10:00:00", kernel="6.12.1-portals",
                    vmlinuz=fake + b"\0TAG 6.12.1-portals\0", initrd=b"INITRD 6.12.1-portals\n")
    fs.add_snapshot(11, "single", "weekly", "2026-11-20 08:30:00", kernel="6.11.5-portals",
                    vmlinuz=fake + b"\0TAG 6.11.5-portals\0", initrd=b"INITRD 6.11.5-portals (snapshot 11)\n")
    # Slow emulated machine: look for held keys longer; short fail countdown.
    fs.write("/etc/portals/bootmgr.conf", "keywait = 1500\nfail_timeout = 3\n")
    system = fs.system()
    plan = bootmgr.sync(system, log=lambda m: None, free=1 << 30)
    install_bootmgr_files(system, fs.esp)
    disk = make_fat_disk(work, fs.esp, "base")
    return disk, plan


def entry(plan, id_):
    return next(e for e in plan.entries if e.id == id_)


def cmdline_of(e):
    return " ".join([e.options] + [f"initrd={i}" for i in e.initrd]).strip()


class Scenario:
    def __init__(self, work, base, plan, name):
        self.name = name
        self.plan = plan
        self.disk = Disk(os.path.join(work, f"{name}.img"))
        shutil.copy(base, self.disk.path)
        self.vm = qemu.VM(self.disk.path, work, name)

    def expect_boot(self, id_):
        e = entry(self.plan, id_)
        self.vm.wait_for("FAKEKERNEL shutdown", TIMEOUT)
        t = self.vm.text
        line = f"FAKEKERNEL cmdline=[{cmdline_of(e)}]"
        assert line in t, f"expected {line!r}"
        for i in e.initrd:
            m = re.search(r"FAKEKERNEL initrd=" + re.escape(i) + r" size=\d+ data=(.*)", t)
            assert m, f"initrd {i} not read by the kernel"
            assert "MISSING" not in m.group(0), m.group(0)
        assert f"FAKEKERNEL entry={id_}" in t, f"PortalsBootEntry is not {id_}"
        return e

    def keys(self, *seq, pause=0.4):
        for k in seq:
            self.vm.send(k)
            time.sleep(pause)

    def state(self):
        text = self.disk.read("\\EFI\\Portals\\state")
        if text is None:
            return None
        st = {}
        for line in text.splitlines():
            k, _, v = line.partition("=")
            if not k.startswith("#"):
                st[k] = v
        return st


def until(vm, needle, action, every=0.15, timeout=TIMEOUT):
    """Repeat action() (a held key) until needle appears."""
    end = time.time() + timeout
    while time.time() < end:
        if needle in vm.text:
            return
        if vm.proc.poll() is not None:
            break
        action()
        time.sleep(every)
    raise qemu.Timeout(f"{needle!r} did not appear while holding the key")


# ------------------------------------------------------------- scenarios ---
def t_default(s):
    """No key: the default entry starts at once with the right command line."""
    s.vm.start()
    s.expect_boot("portals-6.12.2-portals")
    s.vm.wait_exit(30)
    assert "Choose an option" not in s.vm.text, "the menu was shown"
    e = entry(s.plan, "portals-6.12.2-portals")
    assert re.search(r"data=INITRD 6\.12\.2-portals", s.vm.text)
    assert f"initrd={e.initrd[0]}" in s.vm.text
    st = s.state()
    assert st and st["tries"] == "1" and st["last"] == "portals-6.12.2-portals", st
    return f"cmdline=[{cmdline_of(e)}]"


def t_space_held(s):
    """Space held while starting: menu; Enter = Continue."""
    s.vm.start()
    until(s.vm, "Choose an option", lambda: s.vm.send(b" "))
    s.vm.wait_for("Turn off your PC")
    assert "FAKEKERNEL" not in s.vm.text
    time.sleep(1)
    s.keys(ENTER)
    s.expect_boot("portals-6.12.2-portals")
    s.vm.wait_exit(30)
    return "menu shown, Continue started the default"


def t_f8_previous(s):
    """F8 on the PS/2 keyboard (QEMU monitor sendkey): Previous version of Portals."""
    s.vm.start()
    until(s.vm, "Choose an option", lambda: s.vm.sendkey("f8"), every=0.1)
    s.vm.wait_for("Turn off your PC")
    time.sleep(1)
    s.vm.sendkey("down")
    s.vm.sendkey("ret")
    s.vm.wait_for("Use an earlier kernel")
    assert "Portals with kernel 6.12.1-portals" in s.vm.text
    assert "Portals with kernel 6.12.0-portals" in s.vm.text
    s.vm.sendkey("ret")
    s.expect_boot("portals-6.12.1-portals")
    s.vm.wait_exit(30)
    return "previous kernel 6.12.1-portals started"


def t_shift_held(s):
    """Shift held (PS/2, QEMU monitor): menu, where the firmware reports Shift alone."""
    s.vm.start()
    until(s.vm, "Choose an option", lambda: s.vm.sendkey("shift"), every=0.1)
    s.vm.wait_for("Turn off your PC")
    time.sleep(1)
    s.vm.sendkey("ret")
    s.expect_boot("portals-6.12.2-portals")
    s.vm.wait_exit(30)
    return "menu shown for Shift alone"


def t_oneshot_snapshot(s):
    """\\EFI\\Portals\\oneshot: menu once (file removed); start snapshot 12."""
    s.disk.write("\\EFI\\Portals\\oneshot", "show the boot menu at the next start\n")
    s.vm.start()
    s.vm.wait_for("Turn off your PC")
    time.sleep(1)
    s.keys(DOWN, DOWN, ENTER)
    s.vm.wait_for("sudo portals boot restore NUMBER")
    assert "Snapshot 12: before apt (2026-12-01 10:00 UTC)" in s.vm.text
    assert "Snapshot 11: weekly (2026-11-20 08:30 UTC)" in s.vm.text
    s.keys(ENTER)
    e = s.expect_boot("snapshot-12")
    s.vm.wait_exit(30)
    assert "rootflags=subvol=@snapshots/12/snapshot portals.snapshot=12" in e.options
    assert s.disk.read("\\EFI\\Portals\\oneshot") is None, "oneshot was not removed"
    assert s.state() is None, "a snapshot start must not be counted"
    return "snapshot 12 started; oneshot removed; not counted"


def t_snapshot_own_kernel(s):
    """Snapshot 11 has its own (older) kernel copied to the ESP."""
    s.disk.write("\\EFI\\Portals\\oneshot", "x\n")
    s.vm.start()
    s.vm.wait_for("Turn off your PC")
    time.sleep(1)
    s.keys(DOWN, DOWN, ENTER)
    s.vm.wait_for("sudo portals boot restore NUMBER")
    time.sleep(0.5)
    s.keys(DOWN, ENTER)
    s.expect_boot("snapshot-11")
    s.vm.wait_exit(30)
    assert "data=INITRD 6.11.5-portals (snapshot 11)" in s.vm.text
    return "snapshot 11 started with its own kernel 6.11.5-portals"


def t_failed_once(s):
    """Last start-up not confirmed (tries=1): menu with countdown, then the default."""
    s.disk.write("\\EFI\\Portals\\state", "tries=1\nlast=portals-6.12.2-portals\ngood=portals-6.12.1-portals\n")
    s.vm.start()
    s.vm.wait_for("Portals didn't start correctly last time.")
    s.vm.wait_for("Continuing in 1 second")
    s.expect_boot("portals-6.12.2-portals")
    s.vm.wait_exit(30)
    assert s.state()["tries"] == "2"
    return "menu + countdown, then the default (tries=2 now)"


def t_failed_twice(s):
    """tries=2 (= tries in entries.conf): the last entry that worked starts by itself."""
    s.disk.write("\\EFI\\Portals\\state", "tries=2\nlast=portals-6.12.2-portals\ngood=portals-6.12.1-portals\n")
    s.vm.start()
    s.vm.wait_for("It will start the last version that worked")
    s.vm.wait_for("Continuing in 1 second")
    assert "Start Portals with kernel 6.12.1-portals" in s.vm.text, "Continue is not the fallback"
    s.expect_boot("portals-6.12.1-portals")
    s.vm.wait_exit(30)
    st = s.state()
    assert st["tries"] == "3" and st["last"] == "portals-6.12.1-portals" and \
        st["good"] == "portals-6.12.1-portals", st
    return "fell back to the last good entry portals-6.12.1-portals"


def t_failed_no_good(s):
    """tries=2 and no known good entry: the newest previous kernel."""
    s.disk.write("\\EFI\\Portals\\state", "tries=5\nlast=portals-6.12.2-portals\ngood=\n")
    s.vm.start()
    s.vm.wait_for("It will start the last version that worked")
    s.expect_boot("portals-6.12.1-portals")
    s.vm.wait_exit(30)
    return "fell back to the newest previous kernel"


def t_missing_kernel(s):
    """Default kernel missing: error above the menu; Turn off works."""
    e = entry(s.plan, "portals-6.12.2-portals")
    s.disk.delete(e.kernel)
    s.vm.start()
    s.vm.wait_for("Choose an option")
    s.vm.wait_for("Turn off your PC")
    t = s.vm.text
    assert "is missing" in t and "Portals could not start" in t, "no error message"
    time.sleep(1)
    s.keys(UP, ENTER)                      # Up from Continue wraps to Turn off
    s.vm.wait_for("Turning off")
    rc = s.vm.wait_exit(30)
    assert "FAKEKERNEL" not in s.vm.text
    return f"error shown, menu, turned off (QEMU exit {rc})"


def t_kernel_returns(s):
    """A kernel that returns an error: message and menu again; then a previous kernel."""
    conf = s.disk.read("\\EFI\\Portals\\entries.conf")
    e = entry(s.plan, "portals-6.12.2-portals")
    conf = conf.replace(f"options {e.options}\n", f"options {e.options} fakekernel.return\n", 1)
    s.disk.write("\\EFI\\Portals\\entries.conf", conf)
    s.vm.start()
    s.vm.wait_for("FAKEKERNEL returning an error")
    s.vm.wait_for("stopped: the file is not a program this computer can start")
    s.vm.wait_for("Turn off your PC")
    time.sleep(1)
    s.keys(DOWN, ENTER)
    s.vm.wait_for("Use an earlier kernel")
    time.sleep(0.5)
    s.keys(ENTER)
    s.expect_boot("portals-6.12.1-portals")
    s.vm.wait_exit(30)
    return "error shown, previous kernel started from the menu"


def t_no_conf(s):
    """entries.conf missing: error, GRUB offered as \"Other boot menu\"."""
    s.disk.delete("\\EFI\\Portals\\entries.conf")
    s.vm.start()
    s.vm.wait_for("is missing or empty")
    s.vm.wait_for("Turn off your PC")
    assert "Other boot menu" in s.vm.text
    time.sleep(1)
    s.keys(UP, ENTER)
    s.vm.wait_for("Turning off")
    s.vm.wait_exit(30)
    return "error shown, GRUB offered, turned off"


def t_firmware(s):
    """UEFI Firmware Settings: OsIndications + reset; OVMF opens its setup pages."""
    s.vm.no_reboot = False
    s.disk.write("\\EFI\\Portals\\oneshot", "x\n")
    s.vm.start()
    s.vm.wait_for("Turn off your PC")
    time.sleep(1)
    s.keys(UP, UP, ENTER)
    s.vm.wait_for("Restarting into the UEFI firmware settings")
    s.vm.wait_for("Device Manager", TIMEOUT)    # OVMF's front page after the reset
    s.vm.kill()
    return "restarted into the OVMF setup front page"


def build_real(work, vmlinuz):
    """ESP with a real Linux kernel (EFI stub) and a one-program initramfs."""
    init = os.path.join(work, "init")
    sh("gcc", "-static", "-Os", "-o", init, os.path.join(HERE, "realinit.c"))
    root = os.path.join(work, "initramfs")
    os.makedirs(os.path.join(root, "proc"), exist_ok=True)
    os.makedirs(os.path.join(root, "dev"), exist_ok=True)
    shutil.copy(init, os.path.join(root, "init"))
    cpio = subprocess.run("find . | cpio -o -H newc --quiet", shell=True, cwd=root,
                          check=True, capture_output=True).stdout
    fs = FakeSystem(os.path.join(work, "realfake"))
    with open(vmlinuz, "rb") as f:
        fs.add_kernel("6.99.0-portals", vmlinuz=f.read(), initrd=cpio)
    fs.write("/etc/portals/bootmgr.conf", "options = console=ttyS0 panic=-1\nsafe_mode = no\n")
    system = fs.system()
    plan = bootmgr.sync(system, log=lambda m: None, free=1 << 30)
    install_bootmgr_files(system, fs.esp)
    return make_fat_disk(work, fs.esp, "real", 96), plan


def t_real_kernel(s):
    """A real Linux kernel (EFI stub): command line and initrd= reach Linux."""
    vmlinuz = os.environ.get("REAL_KERNEL", "")
    if not vmlinuz:
        return None
    disk, plan = build_real(s.vm.workdir, vmlinuz)
    s.vm.disk, s.plan = disk, plan
    s.vm.memory = "512M"
    s.vm.start()
    s.vm.wait_for("PORTALS-INIT initramfs from the boot manager is running", 600)
    e = entry(plan, "portals-6.99.0-portals")
    m = re.search(r"PORTALS-INIT cmdline=\[(.*)\]", s.vm.text)
    assert m and m.group(1) == cmdline_of(e), f"Linux got {m and m.group(1)!r}"
    s.vm.wait_exit(60)
    return f"Linux {os.path.basename(vmlinuz)} started with /proc/cmdline=[{m.group(1)}]"


SCENARIOS = [t_default, t_space_held, t_f8_previous, t_shift_held, t_oneshot_snapshot, t_snapshot_own_kernel,
             t_failed_once, t_failed_twice, t_failed_no_good, t_missing_kernel, t_kernel_returns,
             t_no_conf, t_firmware, t_real_kernel]


def main():
    only = sys.argv[1:]
    for f in ("portalsboot.efi", "fakekernel.efi"):
        if not os.path.isfile(os.path.join(OUT, f)):
            print(f"run_tests.py: {OUT}/{f} missing, run bootmgr/build.sh first")
            return 1
    work = os.path.join(OUT, "test")
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    base, plan = build_esp(work)
    print(f"== test ESP: {len(plan.entries)} entries, default {plan.default}")
    failed = 0
    for fn in SCENARIOS:
        name = fn.__name__[2:]
        if only and name not in only:
            continue
        s = Scenario(work, base, plan, name)
        start = time.time()
        try:
            detail = fn(s)
            if detail is None:
                print(f"SKIP {name}: set REAL_KERNEL=/path/to/vmlinuz to run it")
                continue
            print(f"PASS {name} ({time.time() - start:.1f}s): {detail}")
        except Exception as e:  # noqa: BLE001
            failed += 1
            print(f"FAIL {name}: {e}")
            if not isinstance(e, (AssertionError, qemu.Timeout)):
                traceback.print_exc()
            print("---- serial (last 1500 chars) ----")
            print(s.vm.text[-1500:])
            print("----")
        finally:
            s.vm.kill()
            s.vm.log()
            for img in (s.disk.path, s.vm.disk, s.vm.vars):   # keep only the serial logs
                if os.path.exists(img) and img != base:
                    os.remove(img)
    print("== all QEMU tests passed" if not failed else f"== {failed} QEMU test(s) FAILED")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
