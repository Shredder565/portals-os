#!/usr/bin/env python3
"""QEMU + OVMF tests of the Portals Boot Manager (run by bootmgr/test.sh).

The test ESP is made by the real Linux side (portals.boot.bootmgr sync) from
a fake installed system (portals/tests/bootmgr/fakesys.py): three Portals
kernels, two snapshots, GRUB and Portals Core (package portals-core). Every
"vmlinuz" (and the fake Portals Core) is out/fakekernel.efi (plus a tag, so
the copies differ), which prints its command line and initrd and powers off.
Each scenario boots its own copy of the disk image. real_core boots the real
Portals Core (core/out, made by core/build.sh) from the menu.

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

PORTALS_OPTS = "quiet splash loglevel=3 rd.udev.log_level=3 vt.global_cursor_default=0 nouveau.config=NvGspRm=1"
BASE_OPTS = f"root=UUID={ROOT_UUID} ro rootflags=subvol=@ {PORTALS_OPTS}"
UP, DOWN, ENTER = b"\x1b[A", b"\x1b[B", b"\r"
TIMEOUT = int(os.environ.get("TIMEOUT", "120"))
CORE_OUT = os.environ.get("REAL_CORE", os.path.join(TOP, "core", "out"))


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


def tree_mib(top, cluster=4096):
    """MiB a FAT volume needs for the files under top: whole clusters, folders, the FATs and a quarter to spare."""
    need = 0
    for dirpath, dirs, names in os.walk(top):
        need += cluster * (1 + len(dirs) + (len(names) * 96) // cluster)
        for name in names:
            need += -(-os.path.getsize(os.path.join(dirpath, name)) // cluster) * cluster
    return need * 5 // 4 // (1024 * 1024) + 8


def make_fat_disk(work, esp, name, size_mib=64):
    """size_mib: at least this; more when the files need it."""
    size_mib = max(size_mib, tree_mib(esp))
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
    # package portals-core: "Portals Core (preview)" in "Choose an option"
    fs.add_core(efi=fake + b"\0TAG core\0", apps={"hello.exe": b"MZ hello"})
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


def t_core_alone(s):
    """entries.conf of Portals Core's own setup program: no Linux entry, the app is the default and starts at once."""
    s.disk.write("\\EFI\\Portals\\entries.conf", "default portals-core\nmenu-timeout 5\nentry portals-core\n  title Portals\n"
                 "  kind app\n  path \\EFI\\PortalsCore\\BOOTX64.EFI\n")
    s.vm.start()
    s.vm.wait_for("FAKEKERNEL entry=portals-core", TIMEOUT)
    s.vm.wait_exit(30)
    assert "Choose an option" not in s.vm.text, "the menu was shown"
    assert s.state() is None, "an app was counted as a start-up to confirm"
    return "the only system starts without a menu"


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


def windows_disk(s):
    """A second disk with a Windows on it (its boot manager is a stand-in) and entries.conf as next to it."""
    top = os.path.join(os.path.dirname(s.disk.path), s.name + "-win")
    boot = os.path.join(top, "EFI", "Microsoft", "Boot")
    os.makedirs(boot, exist_ok=True)
    with open(os.path.join(OUT, "fakekernel.efi"), "rb") as f, open(os.path.join(boot, "bootmgfw.efi"), "wb") as g:
        g.write(f.read())
    img = make_fat_disk(os.path.dirname(s.disk.path), top, s.name + "-windows")
    s.vm.extra = ["-drive", f"format=raw,file={img}"]
    return img


def conf_with(s, **kw):
    text = s.disk.read("\\EFI\\Portals\\entries.conf")
    for k, v in kw.items():
        text = re.sub(rf"(?m)^{k.replace('_', '-')} .*$", f"{k.replace('_', '-')} {v}", text)
    s.disk.write("\\EFI\\Portals\\entries.conf", text)


def t_windows_choose(s):
    """Windows on the computer: every start asks; the second line starts it."""
    windows_disk(s)
    conf_with(s, choice_timeout=60)
    s.vm.start()
    s.vm.wait_for("Turn off your PC")
    t = s.vm.text
    order = [t.find(x) for x in ("Choose an operating system", "Start Portals", "Start Windows", "Portals Core (preview)", "More options")]
    assert -1 not in order and order == sorted(order), order
    s.vm.wait_for("Continuing in", 10)            # drawn last
    time.sleep(1)
    s.keys(DOWN, ENTER)
    s.vm.wait_for("FAKEKERNEL shutdown", TIMEOUT)
    assert "FAKEKERNEL entry=windows" in s.vm.text and "FAKEKERNEL cmdline=[]" in s.vm.text
    s.vm.wait_exit(30)
    assert s.state() is None, "starting Windows must not be counted as a start of Portals"
    return "Portals, Windows, Portals Core, More options; Windows started from its own disk"


def t_windows_timeout(s):
    """Nobody chooses: Portals starts."""
    windows_disk(s)
    conf_with(s, choice_timeout=3)
    s.vm.start()
    s.vm.wait_for("Choose an operating system")
    s.expect_boot("portals-6.12.2-portals")
    return "Portals after the countdown"


def t_windows_default(s):
    """default = windows in /etc/portals/bootmgr.conf"""
    windows_disk(s)
    conf_with(s, choice_timeout=3, default="windows")
    s.vm.start()
    s.vm.wait_for("FAKEKERNEL shutdown", TIMEOUT)
    assert "Choose an operating system" in s.vm.text and "FAKEKERNEL entry=windows" in s.vm.text
    return "Windows after the countdown"


def t_windows_more(s):
    """More options: the menu there always was, Windows in it."""
    windows_disk(s)
    conf_with(s, choice_timeout=60)
    s.vm.start()
    s.vm.wait_for("Turn off your PC")
    time.sleep(1)
    s.keys(DOWN, DOWN, DOWN, ENTER)
    s.vm.wait_for("Choose an option")
    s.vm.wait_for("Start the Windows on this computer")
    time.sleep(1)
    s.keys(ENTER)
    s.expect_boot("portals-6.12.2-portals")
    return "Choose an option, Continue"


def t_windows_firmware(s):
    """windows-start firmware (BitLocker): restarts with BootNext, the firmware starts Windows; the next start asks again."""
    if not shutil.which("virt-fw-vars"):
        return None
    windows_disk(s)
    conf_with(s, choice_timeout=60, windows_start="firmware")
    vars_ = os.path.join(os.path.dirname(s.disk.path), s.name + ".pre.fd")
    sh("virt-fw-vars", "-i", qemu.OVMF_VARS, "-o", vars_ + "1", "--append-boot-filepath", "\\EFI\\BOOT\\BOOTX64.EFI")
    sh("virt-fw-vars", "-i", vars_ + "1", "-o", vars_, "--append-boot-filepath", "\\EFI\\Microsoft\\Boot\\bootmgfw.efi")
    s.vm.vars_from = vars_
    s.vm.no_reboot = False
    s.vm.start()
    s.vm.wait_for("Turn off your PC")
    time.sleep(1)
    s.keys(DOWN, ENTER)
    s.vm.wait_for("Restarting into Windows")
    s.vm.wait_for("FAKEKERNEL shutdown", TIMEOUT)
    assert "FAKEKERNEL entry=windows" not in s.vm.text, "started from the menu, not by the firmware"
    return "BootNext; the firmware started bootmgfw.efi itself"


def t_core(s):
    """Choose an option -> "Portals Core (preview)": an EFI application, no command line."""
    s.disk.write("\\EFI\\Portals\\oneshot", "x\n")
    s.vm.start()
    s.vm.wait_for("Turn off your PC")
    t = s.vm.text
    assert "Portals Core (preview)" in t, "no Portals Core line in the menu"
    # Continue, Previous, Restore, Safe mode, Portals Core, Other boot menu, Firmware, Turn off
    order = [t.find(x) for x in ("Safe mode", "Portals Core (preview)", "Other boot menu")]
    assert order == sorted(order), order
    time.sleep(1)
    s.keys(DOWN, DOWN, DOWN, DOWN, ENTER)
    s.vm.wait_for("FAKEKERNEL shutdown", TIMEOUT)
    t = s.vm.text
    assert "FAKEKERNEL cmdline=[]" in t, "an EFI application must get no command line"
    assert "FAKEKERNEL entry=portals-core" in t
    assert "FAKEKERNEL initrd=" not in t
    s.vm.wait_exit(30)
    assert s.state() is None, "starting Portals Core must not be counted"
    assert s.disk.read("\\PORTALS\\APPS\\hello.exe") == "MZ hello"
    return "menu line shown; \\EFI\\PortalsCore\\BOOTX64.EFI started with no command line; not counted"


def build_real_core(work):
    """ESP made by the Linux side with the real Portals Core installed (core/out)."""
    core = os.path.join(work, "core-pkg")         # /usr/lib/portals/core as the package has it
    os.makedirs(os.path.join(core, "apps"))
    os.makedirs(os.path.join(core, "system"))
    shutil.copy(os.path.join(CORE_OUT, "BOOTX64.EFI"), core)
    # what the portals-core package (core/build-core.yml) installs: programs and command files, the system folder with certs.pem, the fonts
    for sub, kinds in (("apps", (".exe", ".dll", ".cmd")), ("system", (".exe", ".dll", ".pem")), ("fonts", None)):
        src = os.path.join(CORE_OUT, sub)
        os.makedirs(os.path.join(core, sub), exist_ok=True)
        for name in sorted(os.listdir(src)) if os.path.isdir(src) else []:
            if kinds is None or name.lower().endswith(kinds):
                shutil.copy(os.path.join(src, name), os.path.join(core, sub))
    shutil.copy(os.path.join(TOP, "core", "tests", "STARTUP.TXT"), os.path.join(core, "STARTUP.TXT"))
    fs = FakeSystem(os.path.join(work, "corefake"))
    with open(os.path.join(OUT, "fakekernel.efi"), "rb") as f:
        fs.add_kernel("6.12.2-portals", vmlinuz=f.read(), initrd=b"INITRD\n")
    fs.write("/etc/portals/bootmgr.conf", "safe_mode = no\nsnapshots = 0\n")
    system = fs.system(core_dir=core)
    plan = bootmgr.sync(system, log=lambda m: None, free=1 << 30)
    install_bootmgr_files(system, fs.esp)
    return make_fat_disk(work, fs.esp, "realcore", 64), plan


def picture(s, name):
    """The screen as (width, height, RGB bytes)."""
    path = os.path.join(os.path.dirname(s.disk.path), f"{s.name}-{name}.ppm")
    s.vm.monitor(f"screendump {path}")
    size = -1
    while not os.path.exists(path) or os.path.getsize(path) != size:
        size = os.path.getsize(path) if os.path.exists(path) else -1
        time.sleep(0.5)
    with open(path, "rb") as f:
        m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", d := f.read())
    return int(m[1]), int(m[2]), d[m.end():]


def orange_rows(pic):
    """Top and bottom of the selected row: lines with a long run of its border colour."""
    w, h, d = pic
    rows = []
    for y in range(h):
        line = d[y * w * 3:(y + 1) * w * 3]
        n = sum(1 for x in range(w // 3, w * 2 // 3) if line[x * 3] > 225 and 130 < line[x * 3 + 1] < 175 and line[x * 3 + 2] < 95)
        if n > w // 4:
            rows.append(y)
    return (rows[0], rows[-1]) if rows else None


def t_graphics(s):
    """The drawn menu: dark at the top, glowing at the bottom, a row in orange that moves; the list with snapshots fits."""
    windows_disk(s)
    conf_with(s, choice_timeout=60)
    s.vm.start()
    s.vm.wait_for("Continuing in")
    time.sleep(1)
    one = picture(s, "1")
    w, h, d = one
    assert w >= 640 and len(set(d[i:i + 3] for i in range(0, len(d), 3003))) > 60, "not the drawn menu"
    top, bottom = d[30:33], d[(h - 2) * w * 3 + w // 2 * 3:][:3]
    assert max(top) < 45 and bottom[0] > 100 > bottom[2], (tuple(top), tuple(bottom))
    a = orange_rows(one)
    s.keys(DOWN)
    time.sleep(1)
    b = orange_rows(picture(s, "2"))
    assert a and b and b[0] > a[1], (a, b)
    s.keys(DOWN, DOWN, ENTER)
    s.vm.wait_for("Choose an option")
    time.sleep(1)
    s.keys("\x1b[A" if isinstance(DOWN, str) else b"\x1b[A")         # up from the first: the last, "Turn off your PC"
    time.sleep(1)
    c = orange_rows(picture(s, "3"))
    assert c and c[1] < h * 0.9 and c[0] > h * 0.6, c
    s.keys(ENTER)
    s.vm.wait_for("Turning off")
    s.vm.wait_exit(30)
    return f"{w} x {h}, rows at {a[0]}, {b[0]} and {c[0]}"


def t_text_look(s):
    """look text in entries.conf: the firmware's letters."""
    windows_disk(s)
    conf_with(s, choice_timeout=60, look="text")
    s.vm.start()
    s.vm.wait_for("Continuing in")
    time.sleep(1)
    w, h, d = picture(s, "1")
    n = len(set(d[i:i + 3] for i in range(0, len(d), 3)))
    assert n < 10, f"{n} colours"
    s.keys(DOWN, ENTER)
    s.vm.wait_for("FAKEKERNEL entry=windows", TIMEOUT)
    return f"{n} colours"


def t_real_core(s):
    """The real Portals Core from the menu: banner, programs read from the ESP, its shell."""
    if not os.path.isfile(os.path.join(CORE_OUT, "BOOTX64.EFI")):
        return None
    disk, plan = build_real_core(s.vm.workdir)
    assert "portals-core" in [e.id for e in plan.entries]
    s.vm.disk, s.plan = disk, plan
    s.vm.memory = "1G"
    Disk(disk).write("\\EFI\\Portals\\oneshot", "x\n")
    s.vm.start()
    s.vm.wait_for("Turn off your PC")
    t = s.vm.text
    assert "Portals Core (preview)" in t
    time.sleep(1)
    # Continue, Restore from a snapshot, Portals Core, Other boot menu, Firmware, Turn off
    s.keys(DOWN, DOWN, ENTER)
    s.vm.wait_for("Core 0.", TIMEOUT)                         # the banner
    s.vm.wait_for("[portals] RAM disk:", TIMEOUT)
    m = re.search(r"\[portals\] RAM disk: (\d+) files", s.vm.text)
    assert m and int(m.group(1)) > 5, "Core did not read \\PORTALS\\APPS from the ESP"
    s.vm.wait_for("RESULT hello OK", TIMEOUT)                # \PORTALS\STARTUP.TXT ran hello.exe
    s.vm.wait_for("portals> ", TIMEOUT)                      # its shell
    time.sleep(1)
    s.vm.send(b"shutdown\r")
    rc = s.vm.wait_exit(60)
    return (f"Portals Core banner, RAM disk {m.group(1)} files from the ESP, STARTUP.TXT ran hello.exe, "
            f"shell prompt, shutdown (QEMU exit {rc})")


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
             t_no_conf, t_firmware, t_core, t_core_alone, t_windows_choose, t_windows_timeout, t_windows_default,
             t_windows_more, t_windows_firmware, t_graphics, t_text_look, t_real_core, t_real_kernel]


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
                print(f"SKIP {name}: " + ("run core/build.sh (or set REAL_CORE=dir with BOOTX64.EFI, apps/)"
                                          if name == "real_core" else "needs virt-fw-vars (pip install virt-firmware)"
                                          if name == "windows_firmware" else
                                          "set REAL_KERNEL=/path/to/vmlinuz to run it"))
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
