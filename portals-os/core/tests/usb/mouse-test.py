#!/usr/bin/env python3
"""mouse-test.py - wireless mouse receivers (mice.py) on Portals Core in QEMU: each one is plugged in, moved, clicked and pulled
out; mousetest.exe prints where the pointer is. PASS/FAIL lines; exit 1 on a failure."""
import argparse
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
spec = importlib.util.spec_from_file_location("usb_test", os.path.join(HERE, "usb-test.py"))
ut = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ut)
import mice  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--code", required=True)
    ap.add_argument("--vars", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--timeout", type=int, default=300)
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="portals-mice-")
    ser_p, mon_p = tmp + "/ser", tmp + "/mon"
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    q = subprocess.Popen(["qemu-system-x86_64", "-machine", "q35", "-m", "512M", *accel, "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
                          "-drive", "if=pflash,format=raw,file=" + a.vars, "-drive", "format=raw,file=" + a.img, "-device", "qemu-xhci,id=x,p2=8,p3=8",
                          "-chardev", "socket,id=c0,path=%s/m,server=on,wait=off" % tmp, "-device", "usb-redir,chardev=c0,bus=x.0,port=1,id=r0",
                          "-net", "none", "-vga", "std", "-display", "none", "-no-reboot", "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_p,
                          "-serial", "chardev:ser0", "-monitor", "unix:%s,server=on,wait=off" % mon_p],
                         stdin=subprocess.DEVNULL, stderr=open(os.path.join(a.out, "qemu.err"), "w"))
    bad = [0]

    def ck(ok, what):
        print(("PASS " if ok else "FAIL ") + "mice: " + what, flush=True)
        bad[0] += not ok

    try:
        ser = ut.Serial(ser_p, os.path.join(a.out, "serial.log"))
        ut.Monitor(mon_p)
        if not ser.wait_re(r"mousetest ready", a.timeout):
            ck(False, "mousetest runs")
            return 1

        def last():
            m = re.findall(r"MOUSE (-?\d+),(-?\d+) btn=(\d)", ser.text())
            return tuple(int(v) for v in m[-1]) if m else (0, 0, 0)

        for cls in mice.ALL:
            d = cls(tmp + "/m")
            name = d.strings[2]
            at = len(ser.text())
            d.plug()
            if not ser.wait_re(r"HID mouse|HID tablet|mouse, \d", 30, at):
                ck(False, name + ": found")
                d.unplug()
                continue
            time.sleep(1)
            for _ in range(4):                       # the first ones may go by while the format is found out
                d.move(0, 0)
                time.sleep(0.05)
            time.sleep(0.4)
            sx = 1 if last()[0] < 500 else -1
            x0, y0, _ = last()
            for _ in range(10):
                d.move(12 * sx, 6 * sx)
                time.sleep(0.04)
            time.sleep(0.8)
            x1, y1, _ = last()
            ck((x1 - x0) * sx >= 60 and (y1 - y0) * sx >= 30, "%s: the pointer follows (%d,%d -> %d,%d)" % (name, x0, y0, x1, y1))
            d.move(sx, 0, 1)
            time.sleep(0.5)
            ck(last()[2] == 1, name + ": left button down")
            d.move(sx, 0, 0)
            time.sleep(0.5)
            ck(last()[2] == 0, name + ": ... and up")
            ck(d.asked[-1:] == [1], name + ": was asked for the report protocol")
            at = len(ser.text())
            d.unplug()
            ck(ser.wait_re(r"disconnected", 20, at) is not None, name + ": unplugged")
            time.sleep(0.5)
    except Exception as e:  # noqa: BLE001
        ck(False, "test driver: %r" % e)
    finally:
        q.kill()
        q.wait()
    return 1 if bad[0] else 0


if __name__ == "__main__":
    sys.exit(main())
