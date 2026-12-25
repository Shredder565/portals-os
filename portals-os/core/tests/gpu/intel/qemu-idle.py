#!/usr/bin/env python3
"""qemu-idle.py --img IMAGE --code OVMF_CODE --vars OVMF_VARS [--extra QEMU_OPTIONS]

QEMU cannot emulate an Intel GPU: boot Portals Core (with the Intel
display driver compiled in) on QEMU's std VGA and check that the driver
stays idle - no "[gpu] intel" line, the Bochs driver still owns the
display - and that its shell commands answer sensibly: "intelgpu" (no
Intel GPU driven) and "brightness" (no display with a backlight).
Uses the QEMU helpers of tests/gui/gui-test.py. PASS/FAIL lines; exit 1 on
failure; QEMU is always killed.
"""
import argparse, importlib.util, os, re, shlex, subprocess, sys, tempfile, time

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("guitest", os.path.join(here, "..", "..", "gui", "gui-test.py"))
gt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gt)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--code", required=True)
    ap.add_argument("--vars", required=True)
    ap.add_argument("--log", default="/tmp/portals-intel-idle.log")
    ap.add_argument("--extra", default="")
    ap.add_argument("--timeout", type=int, default=400)
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="portals-intel-")
    ser_path = os.path.join(tmp, "serial.sock")
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", "-vga", "std", *shlex.split(a.extra),
           "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code, "-drive", "if=pflash,format=raw,file=" + a.vars,
           "-drive", "format=raw,file=" + a.img, "-snapshot", "-net", "none", "-display", "none", "-no-reboot",
           "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_path, "-serial", "chardev:ser0", "-monitor", "none"]
    qemu = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    results = []

    def check(name, ok, detail=""):
        print("%s [intel, QEMU std VGA] %s%s" % ("PASS" if ok else "FAIL", name, (" (" + detail + ")") if detail else ""), flush=True)
        results.append(ok)

    try:
        ser = gt.Serial(ser_path, a.log)

        def shell(line, wait, timeout=30):
            p0 = len(ser.text())
            for ch in (line + "\r").encode():
                ser.sock.sendall(bytes([ch]))
                time.sleep(0.01)
            m, _ = ser.wait_re(wait, timeout, p0)
            return m

        m, _ = ser.wait_re(r"Type \"help\" for commands", a.timeout)
        check("boots to the shell", m is not None)
        if m:
            log = ser.text()
            check("the Intel driver stays idle (no Intel GPU in QEMU)", "[gpu] intel" not in log)
            check("the Bochs driver still drives the display", re.search(r"\[gpu\] bochs0: ", log) is not None)
            check("intelgpu: no Intel GPU driven", shell("intelgpu", r"no Intel GPU driven") is not None)
            check("brightness: no backlight control", shell("brightness", r"no display with a backlight") is not None)
            check("brightness 50: no backlight control", shell("brightness 50", r"no display with a backlight") is not None)
            check("gpu3d: off by default, no Intel graphics", shell("gpu3d", r"no Intel graphics, switched off \(the default\)") is not None)
            check("gpu3d on: refused without an Intel GPU", shell("gpu3d on", r"it is not used: no Intel GPU is driven") is not None)
            check("gpu3d off", shell("gpu3d off", r"gpu3d: off: programs draw in software") is not None)
            check("displays still lists bochs0 as primary", shell("displays", r"bochs0 \(primary\)") is not None)
    finally:
        qemu.kill()
        qemu.wait()
    return 0 if results and all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
