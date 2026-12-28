#!/usr/bin/env python3
"""setup-test.py - portals-setup.exe in QEMU, used as a person does (clicks with a USB tablet): start from an installation
stick, pick the disk, read the confirmation, install; then start the disk without the stick, make the first account, start again.

  whole   an empty disk (--bus, --smp): install, first account, a second start that still has the account and a file
  windows a disk with ESP + MSR + NTFS ("Windows") and free space at the end: install there; every other partition
          byte for byte as before; the boot menu offers Windows; then repair (boot files destroyed, first GPT
          copy damaged) and remove, after which the old partition table is back
  refuse  no free space, too small, LVM, an MBR disk, the stick itself: what setup says and does not offer; a program that is
          not elevated gets nothing; a disk changed after the plan is not touched
  cut     the power goes at many moments of an installation next to "Windows": each time the disk has the old partition
          table or the complete new one, Windows' partitions are untouched, and what has the new table starts

  log     every write of one real installation next to "Windows" as the disk got it (QEMU's blklogwrites), replayed: the power
          goes after each of them, and also with what was not flushed lost

PASS/FAIL lines; exit 1 on a failure. Needs mkntfs / ntfs-3g / mtools / parted, OVMF."""
import argparse, hashlib, importlib.util, os, random, re, shutil, struct, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
CORE = os.path.dirname(os.path.dirname(HERE))
spec = importlib.util.spec_from_file_location("usb_test", os.path.join(CORE, "tests", "usb", "usb-test.py"))
sys.dont_write_bytecode = True
ut = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ut)
MB = 1 << 20
ESP_T = "28732ac11ff8d211ba4b00a0c93ec93b"
MSR_T = "16e3c9e35c0bb84d817df92df00215ae"
DATA_T = "a2a0d0ebe5b9334487c068b6b72699c7"
CORE_T = b"PORTALSCORE NTFS".hex()
bad = 0
scenario = ""


def ck(ok, what, more=""):
    global bad
    print("%s setup (%s): %s%s" % ("PASS" if ok else "FAIL", scenario, what, " (%s)" % more if more else ""), flush=True)
    if not ok:
        bad += 1
    return ok


# Mounting NTFS (FUSE) needs root; GitHub's machines run the tests as a user who may use sudo.
ROOT = [] if os.geteuid() == 0 else ["sudo", "-n"]
OWN = "uid=%d,gid=%d" % (os.getuid(), os.getgid())


def sh(*c, **k):
    r = subprocess.run(c, capture_output=True, text=True, **k)
    if r.returncode:
        raise RuntimeError("%s: %s%s" % (" ".join(c), r.stdout, r.stderr))
    return r.stdout


# ---- disk images ------------------------------------------------------------------------------
def gpt(path):
    """[(type hex, guid hex, first, last, name)] of the first valid copy as a firmware looks for it; None = no GPT"""
    import zlib
    size = os.path.getsize(path) // 512
    with open(path, "rb") as f:
        for at in (1, size - 1):
            f.seek(at * 512)
            h = f.read(512)
            if h[:8] != b"EFI PART" or zlib.crc32(h[:16] + b"\0\0\0\0" + h[20:92]) != struct.unpack_from("<I", h, 16)[0]:
                continue
            f.seek(struct.unpack_from("<Q", h, 72)[0] * 512)
            e = f.read(16384)
            if zlib.crc32(e) != struct.unpack_from("<I", h, 88)[0]:
                continue
            out = []
            for i in range(128):
                x = e[i * 128:i * 128 + 128]
                if x[:16] != bytes(16):
                    a, b = struct.unpack_from("<QQ", x, 32)
                    out.append((x[:16].hex(), x[16:32].hex(), a, b, x[56:].decode("utf-16-le").split("\0")[0]))
            return out
    return None


def digest(path, first, last):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        f.seek(first * 512)
        n = (last - first + 1) * 512
        while n:
            b = f.read(min(n, 8 * MB))
            if not b:
                break
            h.update(b)
            n -= len(b)
    return h.hexdigest()


def part_file(path, p, out):
    subprocess.run(["dd", "if=" + path, "of=" + out, "bs=1M", "skip=%d" % (p[2] // 2048), "count=%d" % ((p[3] - p[2] + 1) // 2048), "conv=sparse", "status=none"], check=True)
    return out


def windows_disk(path, tmp, free_mb):
    """what a Windows computer has: ESP (its boot manager is a small EFI program of ours), MSR, NTFS; free_mb at the end"""
    esp, nt = os.path.join(tmp, "we.img"), os.path.join(tmp, "wn.img")
    sh("truncate", "-s", "40M", esp)
    sh("mformat", "-i", esp, "-F", "-v", "SYSTEM", "::")
    sh("mmd", "-i", esp, "::/EFI", "::/EFI/Microsoft", "::/EFI/Microsoft/Boot", "::/EFI/Boot")
    fake = os.path.join(CORE, "..", "bootmgr", "out", "fakekernel.efi")
    sh("mcopy", "-i", esp, fake, "::/EFI/Microsoft/Boot/bootmgfw.efi")
    sh("mcopy", "-i", esp, fake, "::/EFI/Boot/bootx64.efi")
    sh("truncate", "-s", "80M", nt)
    sh("mkntfs", "-F", "-Q", "-q", "-L", "Windows", nt)
    m = os.path.join(tmp, "mnt")
    os.makedirs(m, exist_ok=True)
    sh(*ROOT, "ntfs-3g", "-o", OWN, nt, m)
    os.makedirs(m + "/Windows/System32")
    os.makedirs(m + "/Users/anna")
    with open(m + "/Windows/System32/kernel32.dll", "wb") as f:
        f.write(os.urandom(700000))
    with open(m + "/Users/anna/letter.txt", "w") as f:
        f.write("dear anna\n")
    sh(*ROOT, "umount", m)
    total = 1 + 40 + 16 + 80 + free_mb + 1
    if os.path.exists(path):
        os.unlink(path)
    sh("truncate", "-s", "%dM" % total, path)
    sh("parted", "-s", path, "mklabel", "gpt", "mkpart", "ESP", "fat32", "1MiB", "41MiB", "set", "1", "esp", "on",
       "mkpart", "msr", "41MiB", "57MiB", "set", "2", "msftres", "on", "mkpart", "basic", "ntfs", "57MiB", "137MiB", "set", "3", "msftdata", "on")
    sh("dd", "if=" + esp, "of=" + path, "bs=1M", "seek=1", "conv=notrunc", "status=none")
    sh("dd", "if=" + nt, "of=" + path, "bs=1M", "seek=57", "conv=notrunc", "status=none")
    os.unlink(esp)
    os.unlink(nt)
    return path


def empty_disk(path, mb):
    if os.path.exists(path):
        os.unlink(path)
    sh("truncate", "-s", "%dM" % mb, path)
    return path


# ---- the computer --------------------------------------------------------------------------------
class VM:
    def __init__(self, a, name, target=None, stick=None, bus="virtio", smp=2, nvram=None, extra_disks=(), mem="768M", log=None, disk_first=False):
        self.tmp = tempfile.mkdtemp(prefix="portals-setup-")
        self.name, self.out = name, a.out
        self.vars = nvram or os.path.join(self.tmp, "vars.fd")
        if not os.path.exists(self.vars):
            shutil.copy(a.vars, self.vars)
        accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
        p = self.tmp
        cmd = ["qemu-system-x86_64", "-name", "portals-setup-test", "-machine", "q35", "-m", mem, "-smp", str(smp), *accel,
               "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code, "-drive", "if=pflash,format=raw,file=" + self.vars,
               "-device", "qemu-xhci,id=x", "-device", "usb-tablet,bus=x.0,port=2", "-net", "none", "-vga", "std", "-display", "none", "-no-reboot",
               "-chardev", "socket,id=ser0,path=%s/ser,server=on,wait=on" % p, "-serial", "chardev:ser0",
               "-monitor", "unix:%s/mon,server=on,wait=off" % p, "-qmp", "unix:%s/qmp,server=on,wait=off" % p]
        for i, (img, b) in enumerate(([(target, bus)] if target else []) + list(extra_disks)):
            if log:
                cmd += ["-blockdev", "driver=file,filename=%s,node-name=f0" % img, "-blockdev", "driver=file,filename=%s,node-name=l0" % log,
                        "-blockdev", "driver=blklogwrites,node-name=d0,file=f0,log=l0,log-sector-size=512"]
            else:
                cmd += ["-drive", "if=none,id=d%d,format=raw,cache=writeback,file=%s" % (i, img)]
            cmd += [
                    "-device", {"virtio": "virtio-blk-pci", "ahci": "ide-hd,bus=ide.%d" % (i + 1), "nvme": "nvme"}[b] + ",drive=d%d,serial=DISK%d%s" % (i, i, ",bootindex=0" if disk_first and not i else "")]
        if stick:
            cmd += ["-drive", "if=none,id=st,format=raw,snapshot=on,file=" + stick, "-device", "usb-storage,bus=x.0,port=1,drive=st,removable=on,bootindex=0"]
        self.p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=open(os.path.join(a.out, "qemu-%s.err" % name), "w"))
        self.ser = ut.Serial(p + "/ser", os.path.join(a.out, "serial-%s.log" % name))
        self.mon = ut.Monitor(p + "/mon")
        self.qmp = ut.QMP(p + "/qmp")
        self.pos = 0

    def text(self):
        return self.ser.text()

    def wait(self, rx, t=60, from_start=False):
        """the next match after the last one"""
        t *= SLOW
        end, m = time.time() + t, None
        while not m and time.time() < end:
            gone = self.p.poll() is not None
            m = self.ser.wait_re(rx, min(3, t), 0 if from_start else self.pos)
            if gone:                               # nothing more will come
                break
        if m and not from_start:
            self.pos = m.end()
        return m

    def shot(self, name):
        ut.screendump(self.mon, self.tmp, os.path.join(self.out, name + ".png"))

    def click(self, x, y):
        ut.click(self.qmp, x, y)

    def keys(self, s):
        ut.type_keys(self.mon, s)

    def kill(self):
        """the power goes"""
        self.p.kill()
        self.p.wait()

    def off(self):
        """the power button"""
        self.qmp.cmd("system_powerdown")
        try:
            self.p.wait(60 * SLOW)
            return True
        except subprocess.TimeoutExpired:
            self.kill()
            return False

    def end(self):
        if self.p.poll() is None:
            self.kill()
        shutil.rmtree(self.tmp, ignore_errors=True)

    # -- the setup program
    def page(self, name, t=60):
        """wait for a page; its buttons {name: (x, y)}"""
        m = self.wait(r"(?s)\[setup\] page %s\n(.*?)\[setup\] page %s ready" % (name, name), t)
        if not m:
            raise RuntimeError("setup did not show the page %s: %s" % (name, self.text()[-1500:]))
        return {k: (int(x), int(y)) for k, x, y in re.findall(r"\[setup\] hit ([^\n]+?) at (\d+),(\d+)", m.group(1))}

    def press(self, hits, name, page, t=60):
        if name not in hits:
            raise RuntimeError("no button %s: %s" % (name, sorted(hits)))
        for k in range(3):                       # a click can be lost while the machine is busy
            mark = self.pos
            self.click(*hits[name])
            m = self.ser.wait_re(r"\[setup\] page %s\n" % page, (t if k == 2 else min(t, 15)) * SLOW, mark)
            if m:
                break
        return self.page(page, t)

    def setup(self, first=True):
        if first and not self.wait(r"\[explorer\] taskbar start at", 300):
            raise RuntimeError("no desktop: " + self.text()[-1500:])
        time.sleep(2)
        self.run("portals-setup")
        m = self.wait(r"UAC: consent prompt for (\S+) on the secure desktop [^\n]* yes=(\d+),(\d+)", 60)
        if not m:
            raise RuntimeError("no consent prompt: " + self.text()[-800:])
        time.sleep(1.5)
        self.click(int(m.group(2)), int(m.group(3)))
        return self.page("home", 60)

    def run(self, cmd):
        """Win+R"""
        self.mon.cmd("sendkey meta_l-r 60")
        if not self.wait(r'"Run" \(class', 30):
            raise RuntimeError("no Run dialog: " + self.text()[-800:])
        time.sleep(1.5)
        self.keys(cmd + "\n")


SLOW = 1


def choose(vm, disk, how):
    """home .. the confirmation page"""
    h = vm.setup()
    h = vm.press(h, "install", "disk", 60)
    d = [k for k in h if k.startswith("disk " + disk)]
    h = vm.press(h, d[0], "disk")
    h = vm.press(h, "next", "how")
    if how:
        h = vm.press(h, how, "how")
    return vm.press(h, "next", "confirm")


def go(vm, h, page="run"):
    h = vm.press(h, "tick", "confirm")
    if "go" not in h:                        # the click was repeated and took the tick away again
        h = vm.press(h, "tick", "confirm")
    return vm.press(h, "go", page)


def first_start(vm, who="anna"):
    """the first account, the desktop, a file; then off"""
    ck(vm.wait(r"\[portals\] installed on this computer's disk", 120) is not None, "the disk starts by itself")
    m = vm.wait(r"\[logon\] screen oobe([^\r\n]*)", 300)
    if not ck(m is not None, "the first start asks for an account"):
        return False
    s = {k: (int(x), int(y)) for k, x, y in re.findall(r"(\w+)=(\d+),(\d+)", m.group(1))}
    time.sleep(2)
    vm.shot("setup-%s-first-start" % scenario)
    for f, t in (("f0", who), ("f1", "pw12345"), ("f2", "pw12345")):
        vm.click(*s[f])
        vm.keys(t)
    vm.click(*s["submit"])
    ck(vm.wait(r"\[logon\] %s signed in \(administrator" % who, 60) is not None, "the first account is made and signed in")
    ck(vm.wait(r"\[explorer\] taskbar start at", 120) is not None, "the desktop is there")
    m = re.search(r"\[portals\] C: is \S+ on (\S+)", vm.text())
    ck(m is not None, "C: is the new NTFS partition", m.group(1) if m else "")
    time.sleep(3)
    vm.run("cmd /c echo %s's words> c:\\users\\%s\\mine.txt" % (who, who))
    time.sleep(6)
    return True


def second_start(vm, who="anna"):
    m = vm.wait(r"\[logon\] screen (lock|signin)", 200)
    ck(m is not None and "screen oobe" not in vm.text(), "the second start asks who signs in, not for a first account (accounts are kept)")
    if m and m.group(1) == "lock":
        time.sleep(1)
        vm.keys(" ")
    m = vm.ser.wait_re(r"\[logon\] screen signin ([^\n]*)", 30 * SLOW)
    s = {k: (int(x), int(y)) for k, x, y in re.findall(r"(\w+)=(\d+),(\d+)", m.group(1))} if m else {}
    time.sleep(1.5)
    vm.shot("setup-%s-second-start" % scenario)
    if "password" in s:
        vm.click(*s["password"])
        vm.keys("pw12345\n")
    ck(vm.wait(r"\[logon\] %s signed in" % who, 60) is not None and vm.wait(r"\[explorer\] taskbar start at", 120) is not None, "the password of the first start still works")
    time.sleep(3)
    vm.run("cmd /c copy c:\\users\\%s\\mine.txt c:\\users\\%s\\again.txt" % (who, who))
    time.sleep(6)


def check_core_disk(disk, tmp, parts=2):
    """the finished disk, looked at by other people's tools"""
    t = gpt(disk)
    ok = t is not None and len(t) == parts and t[-2][0] == ESP_T and t[-1][0] == CORE_T
    if not ck(ok, "the partition table has the two new partitions", str(t and [x[4] for x in t])):
        return
    e = part_file(disk, t[-2], os.path.join(tmp, "e.img"))
    r = subprocess.run(["fsck.fat", "-n", e], capture_output=True, text=True)
    ck(r.returncode == 0, "fsck.fat: the EFI system partition is clean", "" if not r.returncode else r.stdout[-300:])
    n = part_file(disk, t[-1], os.path.join(tmp, "n.img"))
    r = subprocess.run([sys.executable, os.path.join(CORE, "tests", "storage", "ntfscheck.py"), n, "--clean"], capture_output=True, text=True)
    ck(r.returncode == 0, "ntfscheck.py: the Portals partition is right and clean", r.stdout.strip()[-200:])
    r = subprocess.run(["ntfsfix", "-n", n], capture_output=True, text=True)
    ck(r.returncode == 0, "ntfsfix is content with it")
    m = os.path.join(tmp, "mnt")
    os.makedirs(m, exist_ok=True)
    if subprocess.run([*ROOT, "ntfs-3g", "-o", "ro," + OWN, n, m], capture_output=True).returncode == 0:
        try:
            miss = [f for f in ("PORTALS/STARTUP.TXT", "PORTALS/SYSTEM/core.efi", "PORTALS/SYSTEM/portalsboot.efi", "PORTALS/APPS/services.exe", "PORTALS/SETUP/old-partition-table.bak",
                                *(("PORTALS/SYSWOW64/portals32.dll",) if os.path.exists(os.path.join(CORE, "out", "syswow64", "portals32.dll")) else ()))
                    if not os.path.exists(os.path.join(m, f))]
            ck(not miss, "ntfs-3g mounts it and finds the files", str(miss) if miss else "")
            w = [open(os.path.join(m, "Users/anna", f)).read().strip() if os.path.exists(os.path.join(m, "Users/anna", f)) else None for f in ("mine.txt", "again.txt")]
            ck(w == ["anna's words"] * 2, "a file written in the first start was there in the second", "" if w[0] == w[1] else str(w))
        finally:
            sh(*ROOT, "umount", m)
    os.unlink(e)
    os.unlink(n)


# ---- scenarios --------------------------------------------------------------------------------------
def installed_twice(a, disk, bus, smp, nvram, tmp, parts):
    vm = VM(a, scenario + "-1", disk, None, bus, smp, nvram)
    try:
        if first_start(vm):
            ck(vm.off(), "shut down")
    finally:
        vm.end()
    vm = VM(a, scenario + "-2", disk, None, bus, smp, nvram)
    try:
        second_start(vm)
        ck(vm.off(), "shut down again")
    finally:
        vm.end()
    check_core_disk(disk, tmp, parts)


def t_whole(a, tmp):
    disk, nvram = empty_disk(os.path.join(tmp, "d.img"), 1200), os.path.join(tmp, "vars.fd")
    shutil.copy(a.vars, nvram)
    vm = VM(a, scenario + "-inst", disk, a.stick, a.bus, a.smp, nvram)
    try:
        h = vm.setup()
        vm.shot("setup-home")
        h = vm.press(h, "install", "disk")
        vm.shot("setup-disk")
        t = vm.text()
        ck(re.search(r"\[setup\] disk \S+: .*DISK0|\[setup\] disk vblk", t) is not None, "the disk is listed by name, size and contents", (re.findall(r"\[setup\] (disk [^\n]*MB[^\n]*)", t) or [""])[0])
        ck(re.search(r"\[setup\] disk \S+, whole: Portals is running from this disk", t) is not None and "disk usb" not in " ".join(h), "the stick itself is refused")
        d = [k for k in h if k.startswith("disk ")]
        ck(len(d) == 1, "one disk can be chosen", str(d))
        h = vm.press(h, d[0], "disk")
        h = vm.press(h, "next", "how")
        ck("free" not in h and "whole" in h, "no table: only the whole disk is offered")
        h = vm.press(h, "whole", "how")
        vm.shot("setup-how")
        h = vm.press(h, "next", "confirm")
        ck("go" not in h, "nothing can be started before the box is ticked")
        before = digest(disk, 0, 2047)
        h = vm.press(h, "tick", "confirm")
        vm.shot("setup-confirm")
        ck("go" in h and digest(disk, 0, 2047) == before, "the box unlocks the button; the disk is untouched")
        vm.press(h, "go", "run")
        t0 = time.time()
        time.sleep(1)
        vm.shot("setup-run")
        vm.page("done", 900)
        vm.shot("setup-done")
        ck("[setup] install DONE" in vm.text(), "installed", "%d s" % (time.time() - t0))
        ck("[setup] boot entry: written" in vm.text(), "a firmware boot entry was written")
        ck("STOPPED a write" not in vm.text(), "no write outside what was agreed")
        ck(vm.off(), "shut down")
    finally:
        vm.end()
    installed_twice(a, disk, a.bus, a.smp, nvram, tmp, 2)
    # a computer that knows nothing of it: no boot entry, \EFI\BOOT\BOOTX64.EFI
    vm = VM(a, scenario + "-fresh", disk, None, a.bus, a.smp)
    try:
        ck(vm.wait(r"\[portals\] installed on this computer's disk", 120) is not None, "it also starts in a computer without the boot entry")
    finally:
        vm.end()


def t_windows(a, tmp):
    disk, nvram = windows_disk(os.path.join(tmp, "d.img"), tmp, 1100), os.path.join(tmp, "vars.fd")
    shutil.copy(a.vars, nvram)
    old = gpt(disk)
    size = os.path.getsize(disk) // 512
    with open(disk, "rb") as f:
        head = f.read(512)
    sums = [digest(disk, p[2], p[3]) for p in old]
    full = [digest(disk, 0, 33), digest(disk, size - 33, size - 1)]
    kept = lambda: [digest(disk, p[2], p[3]) for p in old] == sums
    vm = VM(a, scenario + "-inst", disk, a.stick, a.bus, a.smp, nvram)
    try:
        h = choose(vm, "", "free")
        t = vm.text()
        ck(re.search(r"\[setup\] shown: KEPT: partition 3, Windows: its programs and files", t) is not None, "Windows is recognised", (re.findall(r"\[setup\] shown: KEPT[^\n]*", t) or [""])[0])
        ck("shown: ERASED" not in t, "nothing is listed as erased")
        vm.shot("setup-windows-confirm")
        go(vm, h)
        vm.page("done", 900)
        vm.shot("setup-windows-done")
        ck("[setup] install DONE" in vm.text() and "STOPPED a write" not in vm.text(), "installed into the free space")
        ck(vm.off(), "shut down")
    finally:
        vm.end()
    new = gpt(disk)
    ck(new[:3] == old and len(new) == 5, "the old partitions are in the new table as they were")
    ck(kept(), "every other partition is byte for byte as before")
    with open(disk, "rb") as f:
        ck(f.read(512) == head, "the protective MBR too")
    # the boot menu: Windows is offered
    vm = VM(a, scenario + "-menu", disk, None, a.bus, a.smp, nvram)
    try:
        ck(vm.wait(r"Choose an option", 120) is not None and vm.wait(r"Windows", 20) is not None, "the boot menu offers Windows")
        vm.ser.send("\x1b[B")
        time.sleep(1)
        vm.ser.send("\r")
        ck(vm.wait(r"(?i)fake", 40) is not None, "... and starts it")
    finally:
        vm.end()
    installed_twice(a, disk, a.bus, a.smp, nvram, tmp, 5)
    ck(kept(), "after two starts every other partition is still byte for byte as before")

    # repair: the kernel and the boot manager gone, the first copy of the table damaged, no boot entry
    esp = new[3]
    with open(disk, "r+b") as f:
        f.seek(512 + 60)
        b = f.read(1)
        f.seek(512 + 60)
        f.write(bytes([b[0] ^ 1]))
    off = "%s@@%d" % (disk, esp[2] * 512)
    sh("mdel", "-i", off, "::/EFI/BOOT/BOOTX64.EFI", "::/EFI/PortalsCore/BOOTX64.EFI", "::/EFI/PortalsCore/CORE.CFG")
    nvram = os.path.join(tmp, "vars2.fd")            # a firmware that has forgotten its boot entries
    shutil.copy(a.vars, nvram)
    vm = VM(a, scenario + "-repair", disk, a.stick, a.bus, a.smp, nvram)
    try:
        h = vm.press(vm.setup(), "repair", "disk")
        d = [k for k in h if k.startswith("disk ")]
        h = vm.press(h, d[0], "disk")
        h = vm.press(h, "next", "confirm")
        ck("shown: WRITTEN AGAIN: the damaged copy" in vm.text() and "shown: ERASED" not in vm.text(), "repair says what it will write; nothing is erased")
        go(vm, h)
        vm.page("done", 300)
        ck("[setup] repair DONE" in vm.text() and "partition table healed: 0" in vm.text(), "repair: the table's first copy and the boot files are back")
        ck(vm.off(), "shut down")
    finally:
        vm.end()
    ck(gpt(disk) == new and kept(), "repair changed no partition")
    vm = VM(a, scenario + "-repaired", disk, None, a.bus, a.smp, nvram)
    try:
        second_start(vm)
        vm.off()
    finally:
        vm.end()

    # the start-up partition's file system destroyed: formatted anew, after a confirmation of its own
    with open(disk, "r+b") as f:
        f.seek(esp[2] * 512)
        f.write(bytes(64 * 512))
    vm = VM(a, scenario + "-repair2", disk, a.stick, a.bus, a.smp, nvram)
    try:
        h = vm.press(vm.setup(), "repair", "disk")
        h = vm.press(h, [k for k in h if k.startswith("disk ")][0], "disk")
        h = vm.press(h, "next", "confirm")
        s = re.findall(r"\[setup\] shown: (ERASED[^\n]*)", vm.text())
        ck(len(s) == 1 and "Portals' EFI system partition" in s[0], "repair: an unreadable start-up partition is shown as what will be erased, alone", "; ".join(s))
        go(vm, h)
        vm.page("done", 300)
        ck("[setup] repair DONE" in vm.text() and "STOPPED a write" not in vm.text(), "it is formatted and filled")
        vm.off()
    finally:
        vm.end()
    ck(gpt(disk) == new and kept(), "no other partition changed")
    vm = VM(a, scenario + "-repaired2", disk, None, a.bus, a.smp, nvram)
    try:
        ck(vm.wait(r"\[portals\] installed on this computer's disk", 120) is not None and vm.wait(r"\[logon\] screen (lock|signin)", 300) is not None, "and Portals starts with its accounts")
        vm.off()
    finally:
        vm.end()

    # remove
    vm = VM(a, scenario + "-remove", disk, a.stick, a.bus, a.smp, nvram)
    try:
        # QEMU's firmware forgets entries it was not told about when the stick is to start first: have the entry written here
        h = vm.press(vm.setup(), "repair", "disk")
        h = vm.press(h, [k for k in h if k.startswith("disk ")][0], "disk")
        go(vm, vm.press(h, "next", "confirm"))
        h = vm.page("done", 300)
        vm.click(*h["close"])
        time.sleep(3)
        h = vm.press(vm.setup(False), "remove", "disk")
        d = [k for k in h if k.startswith("disk ")]
        h = vm.press(h, d[0], "disk")
        h = vm.press(h, "next", "confirm")
        vm.shot("setup-remove-confirm")
        s = re.findall(r"\[setup\] shown: (ERASED[^\n]*)", vm.text())
        ck(len(s) == 2 and "Portals" in s[0] and "Portals" in s[1], "remove: the page names Portals' two partitions, no other", "; ".join(s))
        go(vm, h)
        vm.page("done", 120)
        ck("[setup] remove DONE" in vm.text(), "removed")
        ck(re.search(r"\[setup\] 1 old firmware boot entry removed", vm.text()) is not None, "the firmware's boot entry is gone too")
        vm.off()
    finally:
        vm.end()
    ck([digest(disk, 0, 33), digest(disk, size - 33, size - 1)] == full, "the partition table is byte for byte the one before Portals")
    ck(kept(), "every other partition too")
    vm = VM(a, scenario + "-after", disk, None, a.bus, a.smp, nvram, disk_first=True)
    try:
        ck(vm.wait(r"FAKEKERNEL shutdown", 60) is not None and "\"Portals\"" not in vm.text(), "the computer starts Windows by itself again")
    finally:
        vm.end()


def t_refuse(a, tmp):
    full = windows_disk(os.path.join(tmp, "full.img"), tmp, 0)
    small = empty_disk(os.path.join(tmp, "small.img"), 300)
    lvm = empty_disk(os.path.join(tmp, "lvm.img"), 1000)
    sh("parted", "-s", lvm, "mklabel", "gpt", "mkpart", "pv", "1MiB", "500MiB", "set", "1", "lvm", "on")
    with open(lvm, "r+b") as f:
        f.seek(MB + 512)
        f.write(b"LABELONE" + bytes(16) + b"LVM2 001")
    mbr = empty_disk(os.path.join(tmp, "mbr.img"), 1000)
    sh("parted", "-s", mbr, "mklabel", "msdos", "mkpart", "primary", "ext4", "1MiB", "500MiB")
    all_ = [full, small, lvm, mbr]
    sums = [digest(p, 0, os.path.getsize(p) // 512 - 1) for p in all_]
    vm = VM(a, scenario, None, a.stick, extra_disks=[(p, "virtio") for p in all_], smp=a.smp)
    try:
        h = vm.press(vm.setup(), "install", "disk")
        t = vm.text()
        vm.shot("setup-refuse")
        name = dict(re.findall(r"\[setup\] disk (vblk\d): Virtual disk \(virtio\) +, (\d+) MB", t))
        by = {int(v): k for k, v in name.items()}
        F, S, L, M = [by.get(os.path.getsize(p) // MB) if p != lvm and p != mbr else None for p in all_]
        for n in name:
            if re.search(r"disk %s: .*GPT: .*LVM" % n, t):
                L = n
            if re.search(r"disk %s: .*MBR: " % n, t):
                M = n
        ck(all((F, S, L, M)), "all four disks are listed", str((F, S, L, M)))
        ck("There is no free space" in t and re.search(r"disk %s, free: There is no free space" % F, t) is not None, "no free space next to Windows: said, not offered")
        ck(re.search(r"disk %s, whole: The disk belongs together with other disks" % L, t) is not None, "an LVM disk may not be erased")
        ck(re.search(r"disk %s, free: The disk has an old \(MBR\)" % M, t) is not None, "free space of an MBR disk is not offered")
        # no free space: only "whole" on the next page
        h = vm.press(h, "disk " + F, "disk")
        h = vm.press(h, "next", "how")
        ck("free" not in h and "whole" in h, "with no free space only erasing the whole disk is left")
        h = vm.press(h, "back", "disk")
        h = vm.press(h, "disk " + S, "disk")
        h = vm.press(h, "next", "how")
        h = vm.press(h, "whole", "how")
        hf = vm.press(h, "next", "fail")
        ck("[setup] plan refused: 112" in vm.text(), "a disk that is too small: refused before anything is written")
        if "SUPROBE" in t:                           # run.sh put it into this stick's STARTUP.TXT
            ck("SUPROBE low info=5 disks=5 plan=5 format=5 commit=5 heal=5" in t, "a program that is not elevated gets nothing")
            m = re.search(r"SUPROBE rules ([^\n]*)", t)
            ck(m is not None and m.group(1) == "badid=87 noplan=87 lvm=1910 mbrfree=1910 stick=1910 twice=87 ok=0", "the kernel refuses by itself: wrong number, no plan, LVM, MBR free space, the stick, an outdated number, a commit without a format",
               m.group(1) if m else "no answer")
        # somebody else writes to the disk while the user is still reading the confirmation
        h = vm.press(hf, "again", "home")
        h = vm.press(h, "install", "disk")
        h = vm.press(h, "disk " + M, "disk")
        h = vm.press(h, "next", "how")
        h = vm.press(h, "whole", "how")
        h = vm.press(h, "next", "confirm")
        ck("shown: ERASED: partition 1" in vm.text(), "the confirmation names what is erased", (re.findall(r"shown: (ERASED[^\n]*)", vm.text()) or [""])[0])
        with open(mbr, "r+b") as f:
            f.seek(MB + 100)
            f.write(b"changed")
        sums[3] = digest(mbr, 0, os.path.getsize(mbr) // 512 - 1)
        go(vm, h, "fail")
        ck("not as it was when you confirmed" in vm.text(), "a disk that changed after the confirmation is not touched")
        vm.off()
    finally:
        vm.end()
    ck([digest(p, 0, os.path.getsize(p) // 512 - 1) for p in all_] == sums, "no disk was changed")


def t_log(a, tmp):
    base = windows_disk(os.path.join(tmp, "base.img"), tmp, 1000)
    old = gpt(base)
    disk, log = os.path.join(tmp, "d.img"), os.path.join(tmp, "log.img")
    sh("cp", "--sparse=always", base, disk)
    sh("truncate", "-s", "1500M", log)
    vm = VM(a, scenario, disk, a.stick, "virtio", a.smp, log=log)
    try:
        go(vm, choose(vm, "", "free"))
        vm.page("done", 900)
        vm.off()
    finally:
        vm.end()
    final = gpt(disk)
    size = os.path.getsize(disk) // 512
    # the log: super block (magic, version, entries, sector size), then per write a header sector and the data
    w = []
    with open(log, "rb") as f:
        magic, _, n, ss = struct.unpack("<QQQI", f.read(28))
        ck(magic == 0x6A736677736872 and ss == 512 and n > 100, "the disk's log has %d entries" % n)
        at = 512
        for _ in range(n):
            f.seek(at)
            lba, cnt, flags, dlen = struct.unpack("<QQQQ", f.read(32))
            at += 512
            w.append((lba, cnt, flags, at))
            if not flags & 4:
                at += cnt * 512
        real = [x for x in w if x[1]]
        lo, hi = old[-1][3] + 1, size - 33
        table = lambda x: x[0] + x[1] <= 34 or x[0] >= size - 33
        ck(all(table(x) or (x[0] >= lo and x[0] + x[1] <= hi) for x in real), "all %d writes went to free space or the partition table" % len(real))
        ck(all(x[0] >= 1 for x in real), "the protective MBR was never written")
        first = next(i for i, x in enumerate(w) if x[1] and table(x))
        ck(any(x[2] & 1 for x in w[max(0, first - 3):first + 1]) and not any(x[1] and not x[2] & 1 for x in w[first - 1:first]), "everything was flushed before the table's first write (write %d)" % first)
        img = os.path.join(tmp, "r.img")
        sh("cp", "--sparse=always", base, img)
        states, broken, cuts, pend, boot_at = [], 0, 0, [], None

        def state():
            t = gpt(img)
            return "old" if t == old else "new" if t == final else "BROKEN"
        with open(img, "r+b") as o:
            for i, x in enumerate(w):
                if x[2] & 1:
                    pend = []                      # flushed: these stay
                if not x[1]:
                    continue
                f.seek(x[3])
                d = f.read(x[1] * 512)
                o.seek(x[0] * 512)
                was = o.read(len(d))
                o.seek(x[0] * 512)
                o.write(d)
                o.flush()
                pend.append((x[0], was, d))
                if not table(x):
                    cuts += 1                      # nothing the table's state depends on
                    continue
                st = state()
                states.append(st)
                cuts += 1
                broken += st == "BROKEN"
                for q in pend[-6:]:                # this one of the writes since the last flush was lost
                    if q[0] + len(q[1]) // 512 > 34 and q[0] < size - 33:
                        continue
                    o.seek(q[0] * 512)
                    o.write(q[1])
                    o.flush()
                    cuts += 1
                    broken += state() == "BROKEN"
                    o.seek(q[0] * 512)
                    o.write(q[2])
                    o.flush()
                if st == "new" and boot_at is None:
                    boot_at = i
                    sh("cp", "--sparse=always", img, img + ".boot")
        ck(not broken and "old" in states and states[-1] == "new", "power cut after every write and with each unflushed one lost: %d cuts, always the old or the new table" % cuts, " ".join(states))
    ck([digest(img, p[2], p[3]) for p in old] == [digest(base, p[2], p[3]) for p in old], "Windows' partitions are byte for byte as before")
    os.unlink(img)
    sh("mdel", "-i", "%s.boot@@1M" % img, "::/EFI/Boot/bootx64.efi")
    vm = VM(a, scenario + "-start", img + ".boot", None, "virtio", a.smp)
    try:
        ck(vm.wait(r"\[portals\] installed on this computer's disk", 120) is not None and vm.wait(r"\[logon\] screen oobe", 300) is not None, "cut at the first write that makes the new table count: Portals starts")
    finally:
        vm.end()


def t_cut(a, tmp):
    base = windows_disk(os.path.join(tmp, "base.img"), tmp, 1000)
    old = gpt(base)
    sums = [digest(base, p[2], p[3]) for p in old]
    disk = os.path.join(tmp, "d.img")
    rnd = random.Random(a.seed)
    cp = lambda: (sh("cp", "--sparse=always", base, disk))
    # one machine is started once and kept at the confirmation page as a snapshot of nothing: each cut is a full run
    news = olds = 0
    marks = [r"\[setup\] formatting on", r"step: Copying Portals", r"step: Installing the boot manager", r"step: Writing the partition table", r"new partition table written", r"step: Telling the firmware"]
    for i in range(a.cuts):
        cp()
        vm = VM(a, "%s-%d" % (scenario, i), disk, a.stick, a.bus, a.smp)
        m, d = marks[i % len(marks)], rnd.random() * (0.3 if i % len(marks) in (3, 4) else 2.5 if i % len(marks) != 1 else 1.5)
        try:
            h = choose(vm, "", "free")
            h = vm.press(h, "tick", "confirm")
            mark = vm.pos
            vm.click(*h["go"])
            if not vm.ser.wait_re(m, 900 * SLOW, mark):
                raise RuntimeError("installation did not get to " + m)
            time.sleep(d)
            vm.kill()
        finally:
            vm.end()
        t = gpt(disk)
        state = "old" if t == old else "new" if t and t[:3] == old and len(t) == 5 else "BROKEN"
        olds += state == "old"
        news += state == "new"
        ok = state != "BROKEN" and [digest(disk, p[2], p[3]) for p in old] == sums
        ck(ok, "power cut %d, %.2f s after \"%s\": %s table, Windows untouched" % (i + 1, d, m.replace("\\", ""), state))
        if state == "new":
            # the boot entry may be missing: the firmware would start Windows, as before. Take that one's fallback file away.
            sh("mdel", "-i", "%s@@1M" % disk, "::/EFI/Boot/bootx64.efi")
            vm = VM(a, "%s-%d-start" % (scenario, i), disk, None, a.bus, a.smp)
            try:
                ck(vm.wait(r"\[portals\] installed on this computer's disk", 120) is not None and vm.wait(r"\[logon\] screen oobe", 300) is not None, "... and Portals starts from it")
            finally:
                vm.end()
    ck(olds and news, "cuts on both sides of the commit: %d old, %d new" % (olds, news))


def main():
    global scenario, SLOW
    ap = argparse.ArgumentParser()
    for n in ("stick", "code", "vars", "out"):
        ap.add_argument("--" + n, required=True)
    ap.add_argument("--scenario", default="whole", choices=("whole", "windows", "refuse", "cut", "log"))
    ap.add_argument("--bus", default="virtio", choices=("virtio", "ahci", "nvme"))
    ap.add_argument("--smp", type=int, default=2)
    ap.add_argument("--cuts", type=int, default=6)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    SLOW = float(os.environ.get("SLOW", "2"))
    scenario = a.scenario if a.scenario in ("refuse", "cut", "windows", "log") else "%s, %s, %d CPU" % (a.scenario, a.bus, a.smp)
    scenario = scenario.replace(", ", "-").replace(" ", "")
    tmp = tempfile.mkdtemp(prefix="portals-setup-img-", dir=os.environ.get("W") or None)
    try:
        {"whole": t_whole, "windows": t_windows, "refuse": t_refuse, "cut": t_cut, "log": t_log}[a.scenario](a, tmp)
    except Exception as e:  # noqa: BLE001
        ck(False, "stopped: %s: %s" % (type(e).__name__, e))
    finally:
        subprocess.run([*ROOT, "umount", os.path.join(tmp, "mnt")], capture_output=True)
        shutil.rmtree(tmp, ignore_errors=True)
    print("== setup (%s): %s" % (scenario, "all passed" if not bad else "%d FAILED" % bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
