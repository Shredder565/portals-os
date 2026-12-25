#!/usr/bin/env python3
"""pad-test.py - game controllers on Portals Core in QEMU: usbredir.py plays five pads (pads.py) into "usb-redir" devices, so the
real USB drivers run: enumeration, interrupt transfers both ways, hot-plug. padtest.exe prints what XInput, DirectInput 8,
winmm and raw input + hid.dll see. --mode as in usb-test.py. PASS/FAIL lines; exit 1 on a failure."""
import argparse
import importlib.util
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
spec = importlib.util.spec_from_file_location("usb_test", os.path.join(HERE, "usb-test.py"))
ut = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ut)
import pads  # noqa: E402

CTRL = {"xhci": ["-device", "qemu-xhci,id=x,p2=8,p3=8"], "ehci-uhci": ut.ICH9, "uhci": ["-device", "piix3-usb-uhci,id=x"], "ohci": ["-device", "pci-ohci,id=x,num-ports=8"]}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--code", required=True)
    ap.add_argument("--vars", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--mode", default="xhci", choices=sorted(CTRL))
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--extra", default="")
    ap.add_argument("--settings", default="", help="settings.exe is in the image")
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="portals-pads-")
    names = ["x360", "gen", "ds4", "ds5", "xone"]
    nport = 2 if a.mode == "uhci" else 5                      # a PIIX has two ports: two of the pads
    names = names[:nport]
    dev = []
    for i, n in enumerate(names):
        dev += ["-chardev", "socket,id=c%d,path=%s/%s,server=on,wait=off" % (i, tmp, n), "-device", "usb-redir,chardev=c%d,bus=x.0,port=%d,id=r%d" % (i, i + 1, i)]
    ser_p, mon_p = os.path.join(tmp, "ser"), os.path.join(tmp, "mon")
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", *accel, *a.extra.split(), "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
           "-drive", "if=pflash,format=raw,file=" + a.vars, "-drive", "format=raw,file=" + a.img, *CTRL[a.mode], *dev,
           "-net", "none", "-vga", "std", "-display", "none", "-no-reboot", "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_p, "-serial", "chardev:ser0",
           "-monitor", "unix:%s,server=on,wait=off" % mon_p, "-qmp", "unix:%s/qmp,server=on,wait=off" % tmp]
    if a.mode == "xhci":
        cmd += ["-device", "usb-tablet,bus=x.0,port=6"]
    q = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=open(os.path.join(a.out, "qemu.err"), "w"))
    bad = [0]
    t_end = time.time() + a.timeout

    def ck(ok, what):
        print(("PASS " if ok else "FAIL ") + "pads (%s): %s" % (a.mode, what), flush=True)
        if not ok:
            bad[0] += 1
        return ok

    try:
        ser = ut.Serial(ser_p, os.path.join(a.out, "serial.log"))
        mon = ut.Monitor(mon_p)
        qmp = ut.QMP(tmp + "/qmp")

        def see(rx, what, since, t=40):
            return ck(ser.wait_re(rx, min(t, max(1, t_end - time.time())), since), what)

        def until(cond, t=20):
            e = time.time() + t
            while time.time() < e:
                if cond():
                    return True
                time.sleep(0.1)
            return False
        if not see(r"padtest ready", "Portals is up, padtest runs, no pad yet", 0, a.timeout):
            return 1
        ck("DI kbd/mouse hr=0,0,0,0,0" in ser.text() and "RAW register 1" in ser.text(), "DirectInput keyboard and mouse, RegisterRawInputDevices")
        time.sleep(2)
        P = {}
        # ---- Xbox 360 -----------------------------------------------------------------
        m = len(ser.text())
        p = P["x360"] = pads.X360(tmp + "/x360")
        p.plug()
        see(r"XI slot 0 connected caps=0 type=1 sub=1 flags=1", "Xbox 360 pad plugged in: XInput slot 0 with vibration", m)
        see(r"DI new Xbox 360 Controller product=028e045e type=10215 axes=5/5 buttons=10 povs=1 ig=1 hr=0,0,0,0,0", "DirectInput lists it (IG_ in its path: XInput has it too)", m)
        see(r"WM_DEVICECHANGE", "WM_DEVICECHANGE", m)
        ck(until(lambda: p.led == 6), "its ring shows player 1")
        m = len(ser.text())
        p.state(btn=0x1000 | 0x0001, lx=-32768, ly=32767, rt=77)
        see(r"XI 0 btn=1001 lt=0 rt=77 l=-32768,32767 r=0,0", "XInput: A + up, left stick, right trigger", m)
        see(r"DI pad x=-1000 y=-1000 z=-\d+ rx=0 ry=0 rz=0 pov=0,-1 btn=1\n", "DirectInput: the same in range -1000..1000, dead zone", m)
        see(r"JOY 0 x=0 y=0 z=\d+ r=32767 u=32768 btn=1 pov=0", "winmm joyGetPosEx", m)
        m = len(ser.text())
        p.state(lt=255)
        see(r"XI 0 rumble 1 -> 0", "XInputSetState", m)
        ck(until(lambda: p.motors == (0x80, 0x40)), "the pad got the motor command (big 80, small 40)")
        p.state()
        ck(until(lambda: p.motors == (0, 0)), "... and off again")
        # ---- generic HID ----------------------------------------------------------------
        m = len(ser.text())
        g = P["gen"] = pads.Generic(tmp + "/gen")
        g.plug()
        see(r"DI new Generic USB Joystick product=00060079 type=10215 axes=4/4 buttons=12 povs=1 ig=0", "generic HID pad: DirectInput, from its report descriptor", m)
        see(r"RAW device arrived", "WM_INPUT_DEVICE_CHANGE", m)
        time.sleep(1)
        m = len(ser.text())
        g.state(x=0, y=255, hat=3, btn=0x811)
        see(r"DI pad x=-1000 y=1000 z=\d+ rx=0 ry=0 rz=\d+ pov=9000,-1 btn=811\n", "its sticks, hat and buttons 1, 5, 12", m)
        see(r"RAW hid 0079:0006 len=7/7 btncaps=1 valcaps=5 st=110000,110000 x=0 buttons=1,5,12", "raw input: WM_INPUT, preparsed data, HidP_GetUsages / GetUsageValue", m)
        see(r"JOY 1 x=0 y=65535 .* btn=811 pov=9000", "winmm: joystick 2", m)
        ck("XI slot 1" not in ser.text(), "a generic pad takes no XInput slot")
        if nport > 2:
            # ---- DualShock 4, DualSense -----------------------------------------------------
            for n, cls, slot, pid in (("ds4", pads.DS4, 1, "09cc"), ("ds5", pads.DS5, 2, "0ce6")):
                m = len(ser.text())
                d = P[n] = cls(tmp + "/" + n)
                d.plug()
                title = "DualShock 4" if n == "ds4" else "DualSense"
                see(r"XI slot %d connected" % slot, title + ": XInput slot %d" % slot, m)
                see(r"DI new %s Wireless Controller product=%s054c .* buttons=%d povs=1 ig=1" % (title, pid, 14 if n == "ds4" else 15), title + ": DirectInput", m)
                time.sleep(1)
                m = len(ser.text())
                d.state(lx=255, hat=4, b0=2, b1=0x20, l2=255)
                see(r"XI %d btn=1012 lt=255 rt=0 l=32767,-?\d+ " % slot, title + ": cross, options, down, L2 in the places of an Xbox pad's", m)
                see(r"DI pad x=1000 .* pov=18000,-1 btn=20(0|2)", title + ": DirectInput buttons 2 and 10", m)
                ck(until(lambda: d.motors == (0x80, 0x40)), title + ": vibration (output report)")
                d.state()
                ck(until(lambda: d.motors == (0, 0)), title + ": vibration off")
            # ---- Xbox One ---------------------------------------------------------------------
            m = len(ser.text())
            o = P["xone"] = pads.XOne(tmp + "/xone")
            o.plug()
            see(r"XI slot 3 connected", "Xbox One pad (GIP): XInput slot 3", m)
            ck(until(lambda: o.on), "it got the power-on command")
            time.sleep(1)
            m = len(ser.text())
            o.state(b0=0x24, b1=0x10, lt=1023, rx=-5)
            see(r"XI 3 btn=2110 lt=255 rt=0 l=0,0 r=-5,0", "Xbox One: B, menu, left bumper, trigger, stick", m)
            ck(until(lambda: o.motors is not None and o.motors[0] == 50 and o.motors[1] in (24, 25)), "Xbox One: vibration command")
            o.guide(True, 0x33)
            ck(until(lambda: (0x33, 7) in o.acks), "Xbox One: the guide button's message is acknowledged")
        # ---- a keyboard and the mouse (PS/2) -------------------------------------------------
        m = len(ser.text())
        mon.cmd("sendkey right 300")
        see(r"DIK cd down state=(80|00) hr=0", "DirectInput keyboard: buffered data and state (right arrow = DIK_RIGHT)", m)
        see(r"DIK cd up", "... released", m)
        see(r"RAW key make=4d flags=2 vk=27 msg=100", "raw input: keyboard (E0 flag)", m)
        m = len(ser.text())
        mon.cmd("mouse_move 25 -7")
        see(r"DIM 25 -7 0", "DirectInput mouse: relative movement", m)
        see(r"RAW mouse flags=0 dx=25 dy=-7 btn=0", "raw input: mouse", m)
        # ---- hot-unplug -------------------------------------------------------------------------
        m = len(ser.text())
        p.unplug()
        see(r"XI slot 0 gone", "Xbox 360 pad unplugged: its slot is empty", m)
        see(r"DI pad gone hr=8007001e again=80040209", "DirectInput: DIERR_INPUTLOST, Acquire: DIERR_UNPLUGGED", m)
        g.unplug()
        see(r"RAW device removed", "WM_INPUT_DEVICE_CHANGE (removal)", m)
        time.sleep(1)
        m = len(ser.text())
        p2 = pads.X360(tmp + "/x360")
        p2.plug()
        see(r"XI slot 0 connected", "plugged in again: slot 0 again", m)
        time.sleep(1)
        p2.state(btn=0x8000)
        see(r"XI 0 btn=8000", "... and it works", m)
        # a pad that sends garbage
        for i in range(400):
            p2.interrupt(0x81, os.urandom(i % 33))
            if nport > 2:
                P["xone"].interrupt(0x82, bytes([0x20 if i & 1 else 7, i & 255]) + os.urandom(i % 60))
                P["ds5"].interrupt(0x84, os.urandom(i % 65))
            time.sleep(0.005)
        p2.state(btn=0x4000)
        time.sleep(1)
        m = len(ser.text())
        p2.state(btn=0x2000)
        see(r"XI 0 btn=2000", "after a burst of hostile reports the pads still work", m)
        m = len(ser.text())
        mon.cmd("sendkey esc")
        see(r"RESULT padtest OK", "padtest ended", m)
        see(r"padtest.exe exited with code 0", "exit code 0", m)
        # ---- Settings > System > Controllers --------------------------------------------------------
        if os.path.exists(a.settings):
            for d in P.values():
                if d is not p2:
                    d.unplug()
            time.sleep(2)
            m = len(ser.text())
            ser.send("start settings controllers\r")
            h = ser.wait_re(r"\[settings\] hit vibration \d+ at (\d+),(\d+)", 60, m)
            if ck(h, "Settings shows the Controllers page"):
                p2.state(btn=0x1000 | 0x0008, lx=20000, ly=-20000, rx=-15000, ry=9000, lt=120)
                time.sleep(2)
                ut.screendump(mon, tmp, os.path.join(a.out, "settings-pads.png"))
                p2.motors = None
                if a.mode != "xhci":
                    return 1 if bad[0] else 0             # (the other controllers have no port left for a pointer)
                ut.click(qmp, int(h.group(1)), int(h.group(2)))
                ck(until(lambda: p2.motors and p2.motors[0]), "\"Test vibration\" turns the motors on")
                ck(until(lambda: p2.motors == (0, 0)), "... and off after a moment")
    finally:
        try:
            ut.screendump(mon, tmp, os.path.join(a.out, "pads.png"))
        except Exception:
            pass
        q.kill()
        q.wait()
        subprocess.run(["rm", "-rf", tmp])
    print("== pads (%s): %s" % (a.mode, "all passed" if not bad[0] else "%d FAILED" % bad[0]))
    return 1 if bad[0] else 0


if __name__ == "__main__":
    sys.exit(main())
