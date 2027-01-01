#!/usr/bin/env python3
"""sleepers.py - devices the firmware leaves asleep or switched off, as laptops do: every register reads as all ones.

Portals Core must wake the ones it can and leave the others alone; it must never stop. QEMU's devices do not sleep by
themselves, so the test stops the machine as soon as Core has started and changes PCI configuration space by the monitor:
  rp1  qemu-xhci with a keyboard: the port above it passes no memory accesses on  -> Core turns that on, finds the keyboard
  rp2  qemu-xhci, rp3 intel-hda, rp4 nvme: the port's memory window is closed     -> "does not answer", left alone
  rp5  e1000e in power state D3                                                   -> woken up, its address registers kept
Prints PASS/FAIL; exit status 1 on a failure. run-mice.sh makes the boot image."""
import argparse
import os
import re
import socket
import subprocess
import sys
import time

ap = argparse.ArgumentParser()
for o in ("img", "code", "vars", "out"):
    ap.add_argument("--" + o, required=True)
ap.add_argument("--timeout", type=int, default=240)
a = ap.parse_args()
log, mon = a.out + "/sleepers.log", a.out + "/sleepers.mon"
for f in (log, mon):
    if os.path.exists(f):
        os.remove(f)
disk = a.out + "/nvme.img"
with open(disk, "wb") as f:
    f.truncate(8 << 20)
ports = []
for n, dev in enumerate(("qemu-xhci,id=x1", "qemu-xhci,id=x2", "intel-hda,id=h3", "nvme,serial=1,drive=n4", "e1000e,netdev=e5"), 1):
    ports += ["-device", f"pcie-root-port,id=rp{n},chassis={n},bus=pcie.0,addr={16 + n:#x}", "-device", f"{dev},bus=rp{n}"]
q = subprocess.Popen(
    ["qemu-system-x86_64", "-machine", "q35", "-m", "1024", "-smp", "2", "-cpu", "max", "-display", "none", "-no-reboot", "-vga", "std",
     "-drive", f"if=pflash,format=raw,readonly=on,file={a.code}", "-drive", f"if=pflash,format=raw,file={a.vars}",
     "-drive", f"format=raw,file={a.img}", "-drive", f"if=none,id=n4,format=raw,file={disk}", "-nic", "none", "-netdev", "user,id=e5", *ports,
     "-device", "usb-kbd,bus=x1.0", "-serial", "file:" + log, "-monitor", f"unix:{mon},server=on,wait=off"])
time.sleep(1)
m = socket.socket(socket.AF_UNIX)
m.connect(mon)
m.settimeout(10)


def hmp(cmd):
    got = b""
    m.sendall(cmd.encode() + b"\n")
    while not got.endswith(b"(qemu) ") or cmd.encode()[-4:] not in got:
        got += m.recv(65536)
    return got.decode("utf-8", "replace")


def cfg(bus, dev, off, val=None):
    hmp(f"o /w 0xcf8 {0x80000000 | bus << 16 | dev << 11 | off & 0xFC:#x}")
    if val is not None:
        hmp(f"o /w 0xcfc {val:#x}")
        return val
    return int(re.search(r"= (0x[0-9a-f]+)", hmp("i /w 0xcfc")).group(1), 16)


def cap(bus, dev, want):
    p = cfg(bus, dev, 0x34) & 0xFC
    while p:
        v = cfg(bus, dev, p)
        if v & 0xFF == want:
            return p
        p = v >> 8 & 0xFC
    raise SystemExit("FAIL sleepers: no power management capability")


def text():
    return open(log, errors="replace").read() if os.path.exists(log) else ""


def wait(needle, t):
    end = time.time() + t
    while time.time() < end and q.poll() is None:
        if re.search(needle, text()):
            return True
        time.sleep(0.02)
    return bool(re.search(needle, text()))


fail = 0
# What nobody answers reads as all ones on a real computer, but as zeros in QEMU. The closed port does not claim the address, so the
# registers are put where QEMU has all ones: blank parts of the firmware's flash chip (the spare area of the variable store).
BLANK = 0xFFC00000


def ck(ok, what):
    global fail
    print(("PASS " if ok else "FAIL ") + what, flush=True)
    fail |= not ok


try:
    hmp("info version")
    ck(wait(r"own GDT, TSS", a.timeout), "sleepers: Core starts")
    hmp("stop")
    ck("PCI: " not in text(), "sleepers: stopped before Core looks at PCI")
    cfg(0, 17, 4, cfg(0, 17, 4) & ~0xFFFF0006)
    for d in (18, 19, 20):
        cfg(0, d, 0x20, 0x0000FFF0)                 # memory window: start behind its end
        cfg(0, d, 0x24, 0x0001FFF1)
        behind = cfg(0, d, 0x18) >> 8 & 0xFF
        cfg(behind, 0, 0x10, BLANK + 0x4000 * d | cfg(behind, 0, 0x10) & 15)
        cfg(behind, 0, 0x14, 0)
    bus = cfg(0, 21, 0x18) >> 8 & 0xFF
    pm = cap(bus, 0, 1)
    bar = cfg(bus, 0, 0x10)
    cfg(bus, 0, pm + 4, cfg(bus, 0, pm + 4) | 3)
    ck(cfg(bus, 0, pm + 4) & 3 == 3, "sleepers: the network card sleeps")
    hmp("cont")
    up = wait(r"mousetest|KERNEL PANIC", a.timeout)
    time.sleep(3)
    t = text()
    ck(up and "KERNEL PANIC" not in t, "sleepers: Core does not stop")
    if "KERNEL PANIC" in t:
        print(t[t.index("CPU exception"):][:400] if "CPU exception" in t else t[-400:])
    ck(len(re.findall(r"does not answer .*left alone", t)) == 3, "sleepers: the three silent devices are left alone")
    ck(bool(re.search(r"xhci\d: PCI .*xHCI 1", t)) and bool(re.search(r"(?i)keyboard", t)), "sleepers: the controller behind the sleeping port works, its keyboard is found")
    ck(bool(re.search(r"was asleep \(D3\): woken up", t)), "sleepers: the network card is woken up")
    ck("e1000e" in t and cfg(bus, 0, 0x10) == bar and cfg(bus, 0, pm + 4) & 3 == 0, "sleepers: and works at its old address")
finally:
    q.kill()
    os.remove(disk)
sys.exit(1 if fail else 0)
