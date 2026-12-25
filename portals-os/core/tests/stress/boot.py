#!/usr/bin/env python3
"""boot.py [COUNT] [CPUS] [IMAGE]: start out/portals-core-test.img again and again.

Rare races (a thread that ends while its process is taken apart, a lost wake-up,
a stale TLB entry) do not show in one run of test.sh. This boots the test image
COUNT times (default 40) with CPUS CPUs (default 4) and stops at the first start
that hangs or resets. The machine is then left running and frozen in that state,
with its QEMU monitor on a socket, to look at the CPUs and threads:
    info registers -a      x /100gx ADDRESS      (names: nm of an unstripped BOOTX64.EFI)
Run two at a time (TAG=a, TAG=b) to add pressure. Exit status 1 when one failed.
A build with KHEAP_JUNK=1 ./build.sh fills new kernel memory with 0xA5 and finds
fields that nobody set."""
import os, subprocess, sys, tempfile, time

here = os.path.dirname(os.path.abspath(__file__))
count = int(sys.argv[1]) if len(sys.argv) > 1 else 40
cpus = sys.argv[2] if len(sys.argv) > 2 else "4"
img = sys.argv[3] if len(sys.argv) > 3 else os.path.join(here, "..", "..", "out", "portals-core-test.img")
code = os.environ.get("OVMF_CODE", "/usr/share/OVMF/OVMF_CODE_4M.fd")
varsf = os.environ.get("OVMF_VARS", "/usr/share/OVMF/OVMF_VARS_4M.fd")
stall = int(os.environ.get("STALL", "60"))
work = tempfile.mkdtemp(prefix="portals-stress-%s-" % os.environ.get("TAG", "x"))
log, mon, v = (os.path.join(work, n) for n in ("serial.log", "monitor.sock", "vars.fd"))
kvm = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
for i in range(count):
    for f in (log, mon):
        if os.path.exists(f): os.remove(f)
    subprocess.run(["cp", varsf, v], check=True)
    q = subprocess.Popen(["qemu-system-x86_64", "-machine", "q35", "-m", "256M", "-smp", cpus, *kvm,
        "-drive", "if=pflash,format=raw,readonly=on,file=" + code, "-drive", "if=pflash,format=raw,file=" + v,
        "-drive", "format=raw,file=" + img, "-snapshot", "-net", "none", "-display", "none",
        "-no-reboot", "-no-shutdown", "-serial", "file:" + log, "-monitor", "unix:%s,server,nowait" % mon],
        stderr=subprocess.DEVNULL)
    t0 = last = time.time(); size = 0; ok = False
    while time.time() - last < stall and q.poll() is None:
        time.sleep(1)
        t = open(log, errors="replace").read() if os.path.exists(log) else ""
        if len(t) != size: size, last = len(t), time.time()
        if 'Type "help" for commands.' in t and time.time() - last > 4: ok = True; break
    print("%3d %s %ds" % (i + 1, "ok" if ok else "FAILED", time.time() - t0), flush=True)
    if not ok:
        print("last output:\n" + t[-800:] + "\nQEMU %d is left as it is; monitor: %s" % (q.pid, mon))
        sys.exit(1)
    q.kill(); q.wait()
subprocess.run(["rm", "-rf", work])
print("PASS stress: %d starts with %s CPUs" % (count, cpus))
