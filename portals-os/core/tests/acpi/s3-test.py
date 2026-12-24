#!/usr/bin/env python3
"""s3-test.py - suspend to RAM (ACPI S3) in QEMU, end to end (tests/acpi/s3.sh).

QEMU's S3 is real enough to be a test: on SLP_EN the CPUs stop, on
`system_wakeup` every device and CPU is reset, only RAM keeps its contents,
OVMF runs its S3 path and jumps to our wake vector in real mode.

  --scenario q35   4 CPUs; boot disk on AHCI, D: on virtio-blk, E: on NVMe,
                   HD audio, e1000e + virtio-net, xHCI (keyboard, tablet,
                   hub), EHCI with a UHCI companion (a stick, a mouse), PS/2,
                   std VGA
  --scenario pc    2 CPUs; boot on virtio-blk, another disk on AHCI, e1000 +
                   rtl8139 on legacy interrupts, OHCI and UHCI, virtio-vga
  --scenario vmware   1 CPU, q35, VMware SVGA II; woken by a PS/2 key
  --scenario refuse   what must not sleep: a display only the firmware can
                   drive; a file open on a USB stick; S3 off in the firmware

q35 and pc sleep several times: woken by system_wakeup and by the RTC alarm,
with a Win32 program living through it, and everything used again afterwards.
Prints PASS/FAIL lines; kills only the QEMU it started."""
import argparse, importlib.util, os, re, shlex, shutil, subprocess, sys, tempfile, time

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("acpitest", os.path.join(os.path.dirname(os.path.abspath(__file__)), "acpi-test.py"))
T = importlib.util.module_from_spec(spec)
spec.loader.exec_module(T)
check = T.check
PING = r"([Rr]eply from|bytes from|time[<=])[^\n]*"


class VM:
    def __init__(self, a, name, args):
        self.tmp = tempfile.mkdtemp(prefix="portals-s3-")
        self.name, self.out = name, a.out
        ser, mon = os.path.join(self.tmp, "ser"), os.path.join(self.tmp, "mon")
        accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
        self.p = subprocess.Popen(["qemu-system-x86_64", *accel, *shlex.split(a.extra), *args, "-m", "512M",
                                   "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code, "-drive", "if=pflash,format=raw,file=" + a.vars,
                                   "-chardev", "socket,id=c1,path=%s,server=on,wait=off" % ser, "-serial", "chardev:c1",
                                   "-monitor", "unix:%s,server,nowait" % mon, "-display", "none", "-no-reboot"],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.ser = T.Serial(ser, os.path.join(a.out, name + ".log"))
        self.mon = T.Monitor(mon)

    def shell(self, line, expect, timeout=90):
        p = self.ser.pos()
        self.ser.send(line + "\r")
        m = self.ser.wait_re(expect, timeout, p)
        return m, self.ser.text()[p:]

    def state(self):
        return self.mon.cmd("info status")

    def wait_state(self, what, timeout):
        end = time.time() + timeout
        while time.time() < end:
            if what in self.state():
                return True
            time.sleep(0.3)
        return False

    def shot(self, name):
        return T.screendump(self.mon, self.tmp, os.path.join(self.out, "%s-%s.png" % (self.name, name)))

    def close(self, show):
        if self.p.poll() is None:
            self.p.kill()
        if self.p.stderr.closed:
            return
        err = self.p.stderr.read().decode("utf-8", "replace").strip()
        self.p.stderr.close()
        shutil.rmtree(self.tmp, ignore_errors=True)            # its sockets
        if err and show:
            print("   qemu: " + err[:500])


def boot(vm, timeout=300):
    ok = vm.ser.wait_re(r'Type "help" for commands', timeout) is not None
    check(ok, "%s: Portals boots" % vm.name, vm.ser.text()[-800:])
    time.sleep(1)
    return ok


def cycle(vm, how, wake, label):
    """Go to sleep with shell line `how` (None: somebody else does); wake with monitor command `wake` (None: by itself)."""
    p = vm.ser.pos()
    if how:
        vm.ser.send(how + "\r")
    ok = vm.wait_state("suspended", 60)
    if not check(ok, "%s: %s: the machine is in S3 (QEMU: suspended)" % (vm.name, label), vm.ser.text()[p:][-1500:]):
        return False
    if wake:
        time.sleep(3)
        vm.mon.cmd(wake)
    m = vm.ser.wait_re(r"\[power\] S3: awake after (\d+) s, woken by ([^\n]*)", 120, p)
    t = vm.ser.text()[p:]
    if not check(m is not None, "%s: %s: awake again, woken by %s" % (vm.name, label, m.group(2) if m else "?"), t[-2500:]):
        return False
    vm.secs, vm.reason = int(m.group(1)), m.group(2)
    bad = [x for x in ("did not come back", "does not answer", "did not start again", "PANIC") if x in t]
    check(not bad, "%s: %s: every device and CPU came back" % (vm.name, label), t[-2500:])
    time.sleep(1)
    return True


def disks(vm, letters, tag):
    for l in letters:
        m, o = vm.shell("copy C:\\PORTALS\\APPS\\hello.exe %s:\\H%s.EXE" % (l, tag), r"\n[^\n]*(copied|error|cannot|refused|not found)[^\n]*", 60)
        m2, o2 = vm.shell("%s:\\H%s.EXE" % (l, tag), r"\[portals\] H%s.EXE exited with code (\S+)" % tag, 60)
        check(m2 is not None and m2.group(1) == "0", "%s: files on %s: written, read back and run (%s)" % (vm.name, l, tag), o + o2)


def ping(vm, ip, what):
    m, o = None, ""
    for _ in range(3):
        m, o = vm.shell("ping " + ip, PING, 30)
        if m:
            break
    check(m is not None, "%s: the network works after S3 (%s)" % (vm.name, what), o)


def possible(vm):
    m, o = vm.shell("power s3", r"S3 \(suspend to RAM\) is ([^\n]*)", 30)
    return check(m is not None and m.group(1).startswith("possible"), "%s: S3 is possible with everything plugged in" % vm.name, o)


def app(vm, path):
    p = vm.ser.pos()
    vm.ser.send("start s3app %s\r" % path)
    ok = cycle(vm, None, "system_wakeup", "a program calls SetSuspendState")
    m = vm.ser.wait_re(r"RESULT s3app ([^\n]*)", 60, p)
    check(ok and m is not None and m.group(1).startswith("OK"),
          "%s: the program got PBT_APMSUSPEND, then PBT_APMRESUMEAUTOMATIC; its open file, threads, busy disk and clocks went on (%s)" % (vm.name, m.group(1) if m else "?"),
          vm.ser.text()[p:][-1500:])
    time.sleep(2)
    w, h, desk = vm.shot("desktop")
    check(T.nonblack(desk) > 1000, "%s: the desktop is drawn after S3" % vm.name, T.nonblack(desk))


def q35(a, vms, Q35, bootdrv):
    vm = VM(a, "q35", [*Q35, "-smp", "4", *bootdrv, "-device", "ide-hd,drive=boot",
                       "-drive", "if=none,id=d,format=raw,file=" + a.d, "-device", "virtio-blk-pci,drive=d",
                       "-drive", "if=none,id=e,format=raw,file=" + a.e, "-device", "nvme,serial=s3,drive=e",
                       "-audiodev", "none,id=au", "-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=au",
                       "-netdev", "user,id=n0", "-device", "e1000e,netdev=n0",
                       "-netdev", "user,id=n1,net=10.0.3.0/24", "-device", "virtio-net-pci,netdev=n1",
                       "-device", "qemu-xhci,id=x", "-device", "usb-hub,bus=x.0,port=1", "-device", "usb-kbd,bus=x.0,port=1.1",
                       "-device", "usb-tablet,bus=x.0,port=2",
                       "-device", "ich9-usb-ehci1,id=eh,addr=1d.7,multifunction=on",
                       "-device", "ich9-usb-uhci1,masterbus=eh.0,firstport=0,addr=1d.0,multifunction=on",
                       "-drive", "if=none,id=u,format=raw,file=" + a.usb, "-device", "usb-storage,bus=eh.0,port=1,drive=u",
                       "-device", "usb-mouse,usb_version=1,bus=eh.0,port=2", "-vga", "std"])
    vms.append(vm)
    if not boot(vm) or not possible(vm):
        return
    usb0 = vm.shell("usb", r"portals> $", 30)[1]
    disks(vm, "DEF", "0")
    vm.shot("before")
    if not cycle(vm, "power sleep", "system_wakeup", "power sleep"):
        return
    check("power button" in vm.reason, "q35: the wake reason is read (QEMU's system_wakeup poses as the power button)", vm.reason)
    w, h, after = vm.shot("after")
    check(T.nonblack(after) > 300, "q35: the screen is back (std VGA)", T.nonblack(after))
    time.sleep(4)
    usb1 = vm.shell("usb", r"portals> $", 30)[1]
    want = ["Keyboard", "Tablet", "uhci0: [^\n]*\n[^\n]*Mouse", "mass storage", "hub, "]
    check(all(re.search(x, usb0, re.I) and re.search(x, usb1, re.I) for x in want),
          "q35: USB: hub, keyboard, tablet (xHCI), stick (EHCI) and mouse (UHCI) are there again", usb0 + usb1)
    disks(vm, "DEF", "1")
    ping(vm, "10.0.2.2", "e1000e")
    ping(vm, "10.0.3.2", "virtio-net")
    m, o = vm.shell("smp", r"RESULT smp ([^\n]*)", 90)
    check(m is not None and "OK cpus=4" in m.group(0), "q35: all four CPUs run threads (%s)" % (m.group(0) if m else "?"), o)
    p = vm.ser.pos()
    for k in "echo~ps2~works":
        vm.mon.cmd("sendkey " + ("spc" if k == "~" else k))
        time.sleep(0.05)
    vm.mon.cmd("sendkey ret")
    check(vm.ser.wait_re(r"\nps2 works", 20, p) is not None, "q35: the keyboard types", vm.ser.text()[p:])
    app(vm, "D:\\OPEN.TXT")
    vm.shell("sound test", r"portals> $", 40)
    if cycle(vm, "power sleep 6", None, "power sleep 6 (RTC alarm)"):
        check("RTC" in vm.reason and 4 <= vm.secs <= 60, "q35: woken by the RTC alarm after %d s" % vm.secs, vm.reason)
    m, o = vm.shell("sound test", r"portals> $", 40)
    m, o2 = vm.shell("sound", r"verb timeouts (\d+)", 20)
    check(m is not None and int(m.group(1)) == 0, "q35: HD audio plays after S3 (no codec timeouts)", o + o2)
    disks(vm, "DEF", "2")
    for i in range(3):
        if not cycle(vm, "power sleep", "system_wakeup", "sleep no. %d" % (i + 4)):
            return
    disks(vm, "DE", "3")
    p = vm.ser.pos()
    vm.ser.send("shutdown\r")
    try:
        vm.p.wait(timeout=60)
        off = True
    except subprocess.TimeoutExpired:
        off = False
    check(off, "q35: and it can still be switched off", vm.ser.text()[p:])


def pc(a, vms, bootdrv):
    vm = VM(a, "pc", ["-machine", "pc", "-global", "PIIX4_PM.disable_s3=0", "-smp", "2", *bootdrv, "-device", "virtio-blk-pci,drive=boot,bootindex=1",
                      "-device", "ahci,id=ah", "-drive", "if=none,id=d,format=raw,file=" + a.d, "-device", "ide-hd,bus=ah.0,drive=d",
                      "-netdev", "user,id=n0", "-device", "e1000,netdev=n0", "-netdev", "user,id=n1,net=10.0.3.0/24", "-device", "rtl8139,netdev=n1",
                      "-device", "pci-ohci,id=oh", "-device", "usb-kbd,bus=oh.0", "-device", "piix3-usb-uhci,id=uh", "-device", "usb-tablet,bus=uh.0",
                      "-vga", "none", "-device", "virtio-vga"])
    vms.append(vm)
    if not boot(vm) or not possible(vm):
        return
    disks(vm, "CD", "0")
    m, o = vm.shell("power s3 dry", r"S3 dry run: [^\n]*", 60)
    check(m is not None and "did not come back" not in o and "failed" not in o, "pc: dry run: devices and CPUs stopped and started without sleeping", o)
    time.sleep(3)
    disks(vm, "CD", "9")
    if not cycle(vm, "power sleep", "system_wakeup", "power sleep"):
        return
    w, h, after = vm.shot("after")
    check(T.nonblack(after) > 300, "pc: the screen is back (virtio-gpu)", T.nonblack(after))
    time.sleep(3)
    usb1 = vm.shell("usb", r"portals> $", 30)[1]
    check(re.search("Keyboard", usb1, re.I) and re.search("Tablet", usb1, re.I), "pc: USB: keyboard (OHCI) and tablet (UHCI) are there again", usb1)
    disks(vm, "CD", "1")
    ping(vm, "10.0.2.2", "e1000 on a legacy interrupt")
    ping(vm, "10.0.3.2", "rtl8139 on a legacy interrupt")
    app(vm, "C:\\OPEN.TXT")
    if cycle(vm, "power sleep 6", None, "power sleep 6 (RTC alarm)"):
        check("RTC" in vm.reason, "pc: woken by the RTC alarm after %d s" % vm.secs, vm.reason)
    disks(vm, "CD", "2")


def vmware(a, vms, Q35, bootdrv):
    vm = VM(a, "vmware", [*Q35, *bootdrv, "-device", "ide-hd,drive=boot", "-vga", "vmware", "-net", "none"])
    vms.append(vm)
    if not boot(vm) or not possible(vm):
        return
    vm.shot("before")
    if cycle(vm, "power sleep", "sendkey shift", "woken by a PS/2 key"):
        w, h, after = vm.shot("after")
        check(T.nonblack(after) > 300, "vmware: the screen is back (SVGA II)", T.nonblack(after))
        disks(vm, "C", "1")
        app(vm, "C:\\OPEN.TXT")


def refuse(a, vms, Q35, bootdrv):
    stick = ["-device", "qemu-xhci,id=x", "-drive", "if=none,id=u,format=raw,file=" + a.usb, "-device", "usb-storage,bus=x.0,drive=u"]
    vm = VM(a, "refuse-gop", [*Q35, *bootdrv, "-device", "ide-hd,drive=boot", "-vga", "none", "-device", "ramfb", "-net", "none"])
    vms.append(vm)
    if boot(vm):
        m, o = vm.shell("power sleep", r"S3 is not possible: ([^\n]*)", 30)
        check(m is not None and "GOP" in m.group(1) and "standby instead" in m.group(1), "refuse: a screen only the firmware can drive: %s" % (m.group(1) if m else "?"), o)
        time.sleep(2)
        check("running" in vm.state() and "[power] display off" in vm.ser.text(), "refuse: standby instead: display off, the machine runs", vm.state())
        p = vm.ser.pos()
        vm.mon.cmd("sendkey shift")
        check(vm.ser.wait_re(r"\[power\] display on", 20, p) is not None, "refuse: a key ends it", vm.ser.text()[p:])
        disks(vm, "C", "1")
    vm.close(T.fails)
    vm = VM(a, "refuse-usb", [*Q35, *bootdrv, "-device", "ide-hd,drive=boot", "-vga", "std", "-net", "none", *stick])
    vms.append(vm)
    if boot(vm):
        p = vm.ser.pos()
        vm.ser.send("start s3app D:\\OPEN.TXT\r")
        m = vm.ser.wait_re(r"S3 is not possible: ([^\n]*)", 60, p)
        check(m is not None and "USB disk" in m.group(1), "refuse: a file open on a USB stick: %s" % (m.group(1) if m else "?"), vm.ser.text()[p:])
        time.sleep(2)
        check("running" in vm.state(), "refuse: the machine did not sleep", vm.state())
    vm.close(T.fails)
    vm = VM(a, "refuse-fw", ["-machine", "q35", "-global", "ICH9-LPC.disable_s3=1", *bootdrv, "-device", "ide-hd,drive=boot", "-vga", "std", "-net", "none"])
    vms.append(vm)
    if boot(vm):
        m, o = vm.shell("power sleep", r"S3 is not possible: ([^\n]*)", 30)
        check(m is not None and "firmware" in m.group(1), "refuse: S3 switched off in the firmware: %s" % (m.group(1) if m else "?"), o)


def main():
    ap = argparse.ArgumentParser()
    for n in ("img", "code", "vars", "out", "scenario", "d", "e", "usb"):
        ap.add_argument("--" + n, required=True)
    ap.add_argument("--extra", default="")
    a = ap.parse_args()
    bootdrv = ["-drive", "if=none,id=boot,format=raw,file=" + a.img]
    Q35 = ["-machine", "q35", "-global", "ICH9-LPC.disable_s3=0"]
    vms = []
    try:
        if a.scenario == "q35":
            q35(a, vms, Q35, bootdrv)
        elif a.scenario == "pc":
            pc(a, vms, bootdrv)
        elif a.scenario == "vmware":
            vmware(a, vms, Q35, bootdrv)
        else:
            refuse(a, vms, Q35, bootdrv)
    finally:
        for vm in vms:
            vm.close(T.fails)
    print("== S3 %s: %s" % (a.scenario, "all passed" if not T.fails else "%d FAILED" % T.fails), flush=True)


if __name__ == "__main__":
    main()
    sys.exit(1 if T.fails else 0)
