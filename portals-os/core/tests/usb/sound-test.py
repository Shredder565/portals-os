#!/usr/bin/env python3
"""sound-test.py - USB sound on Portals Core in QEMU: a program plays 440 Hz without a pause and records whatever input there is,
while devices come and go: the HD Audio card, QEMU's usb-audio (class 1.0, recorded to a WAV file), and through
usb-redir a class 1.0 headset and - on controllers with high speed - a class 2.0 asynchronous DAC with a feedback
endpoint (uacdev.py). Checks what each device received, what was recorded, the default device, IMMNotificationClient,
AUDCLNT_E_DEVICE_INVALIDATED. --mode xhci | ehci-uhci | uhci | ohci. PASS/FAIL lines; exit 1 on a failure."""
import argparse
import array
import importlib.util
import math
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
import uacdev  # noqa: E402

CTRL = {"xhci": ["-device", "qemu-xhci,id=x"], "ehci-uhci": ut.ICH9, "uhci": ["-device", "piix3-usb-uhci,id=x"], "ohci": ["-device", "pci-ohci,id=x"]}


def tone(x, rate, f=440.0):
    """(amplitude of f, worst 20 ms window's amplitude, share of windows with the tone) of a list of samples"""
    n = rate // 50
    amps = []
    k = 2 * math.cos(2 * math.pi * f / rate)
    w = [0.5 - 0.5 * math.cos(2 * math.pi * (i + 0.5) / n) for i in range(n)]
    for s in range(0, len(x) - n, n):
        s1 = s2 = 0.0
        for i in range(n):
            s1, s2 = x[s + i] * w[i] + k * s1 - s2, s1
        amps.append(4 * math.sqrt(max(s1 * s1 + s2 * s2 - k * s1 * s2, 0)) / n)
    if not amps:
        return 0, 0, 0
    a = sorted(amps)
    return a[len(a) // 2], a[0], sum(1 for v in amps if v > 9000) / len(amps)


def wav(path):
    a = array.array("h")
    d = open(path, "rb").read()[44:]
    a.frombytes(d[:len(d) & ~3])
    return a[0::2]


def three_seconds(dev, n=48000 * 3, limit=40):
    """the next n samples the device gets (a busy host is slower than real time: wait for them, not for the clock)"""
    t = time.time()
    while time.time() - t < limit and len(dev.heard(t)) < n:
        time.sleep(0.25)
    return dev.heard(t)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--code", required=True)
    ap.add_argument("--vars", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--mode", default="xhci", choices=sorted(CTRL))
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--extra", default="")
    ap.add_argument("--settings", default="")
    a = ap.parse_args()
    hs = a.mode in ("xhci", "ehci-uhci")
    tmp = tempfile.mkdtemp(prefix="portals-snd-")
    ser_p, mon_p, w_h, w_u = (os.path.join(tmp, n) for n in ("ser", "mon", "hda.wav", "usb.wav"))
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    redir = []
    for i, n in enumerate(["head", "dac"] if hs else ["head"]):
        redir += ["-chardev", "socket,id=c%d,path=%s/%s,server=on,wait=off" % (i, tmp, n), "-device", "usb-redir,chardev=c%d,bus=x.0,port=%d" % (i, i + 2)]
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", *accel, *a.extra.split(), "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
           "-drive", "if=pflash,format=raw,file=" + a.vars, "-drive", "format=raw,file=" + a.img,
           "-audiodev", "wav,id=h,path=%s,out.frequency=48000" % w_h, "-audiodev", "wav,id=u,path=%s,out.frequency=48000" % w_u,
           "-device", "intel-hda", "-device", "hda-output,audiodev=h", *CTRL[a.mode], *redir,
           "-net", "none", "-vga", "std", "-display", "none", "-no-reboot", "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_p, "-serial", "chardev:ser0",
           "-monitor", "unix:%s,server=on,wait=off" % mon_p, "-qmp", "unix:%s/qmp,server=on,wait=off" % tmp]
    if a.mode == "xhci":
        cmd += ["-device", "usb-tablet,bus=x.0,port=4"]
    q = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=open(os.path.join(a.out, "qemu.err"), "w"))
    bad = [0]
    t_end = time.time() + a.timeout

    def ck(ok, what):
        print(("PASS " if ok else "FAIL ") + "usb sound (%s): %s" % (a.mode, what), flush=True)
        if not ok:
            bad[0] += 1
        return ok

    try:
        ser = ut.Serial(ser_p, os.path.join(a.out, "serial.log"))
        mon = ut.Monitor(mon_p)
        qmp = ut.QMP(tmp + "/qmp")

        def see(rx, what, since, t=40):
            return ck(ser.wait_re(rx, min(t, max(1, t_end - time.time())), since), what)

        if not see(r"usbsnd ready", "Portals is up, the tone plays on the HD Audio card", 0, a.timeout):
            return 1
        ck(re.search(r"register 00000000\nLIST 1 endpoints, waveOut 1 waveIn 0\nLIST 0 Speakers \(QEMU[^\n]*\(default\) \{0\.0\.0\.00000000\}\.\{8f2a5c31", ser.text()), "one endpoint: the card")
        time.sleep(3)
        # ---- QEMU's usb-audio ---------------------------------------------------------------------
        m = len(ser.text())
        mon.cmd("device_add usb-audio,id=ua,audiodev=u,bus=x.0,port=1")
        see(r"audio class 1\.0 playback \(speakers\), 48000 Hz, 2 channel\(s\), 16-bit", "usb-audio plugged in: class 1.0 stream found", m)
        see(r"NOTIFY state 1 Speakers \(QEMU USB Audio\)", "IMMNotificationClient: a new endpoint", m)
        see(r"NOTIFY default render Speakers \(QEMU USB Audio\)", "... and it is the default device now", m)
        time.sleep(6)
        m = len(ser.text())
        mon.cmd("device_del ua")
        see(r"NOTIFY state 4", "unplugged: the endpoint is gone", m)
        see(r"NOTIFY default render Speakers \(QEMU Codec|NOTIFY default render Speakers \(QEMU", "the card is the default again", m)
        time.sleep(2)
        # ---- the headset ------------------------------------------------------------------------------
        m = len(ser.text())
        h = uacdev.Headset(tmp + "/head")
        h.plug()
        see(r"NOTIFY default render Headphones \(USB PnP Headset\)", "headset plugged in: its headphones are the default output", m)
        see(r"NOTIFY default capture Headset Microphone \(USB PnP Headset\)", "... its microphone the default input", m)
        see(r"REC open, 1 input", "the program finds the microphone (waveInGetNumDevs)", m)
        see(r"REC 1000 Hz rms (7\d\d\d|8\d\d\d|9\d\d\d)", "the microphone's 1 kHz tone is recorded (48 kHz mono -> 16 kHz)", m)
        time.sleep(5)
        ck(h.rate_out == 48000 and h.vol.get((5, 1)) == 0 and h.vol.get((5, 2)) == 0 and h.mute == 0, "headset: 48 kHz set, volume units at 0 dB, not muted")
        x = three_seconds(h, 48000 * 3 + 4800)
        amp, worst, share = tone(x, 48000)
        ck(len(x) > 48000 * 3 and 11000 < amp < 13000 and share > 0.98, "headset: receives the 440 Hz tone (%d samples, amplitude %d, in %.1f%% of the windows)" % (len(x), amp, share * 100))
        last = h
        if hs:
            # ---- the asynchronous DAC -----------------------------------------------------------------------
            m = len(ser.text())
            d = last = uacdev.Dac(tmp + "/dac")
            d.plug()
            see(r"audio class 2\.0 playback \(speakers\), 48000 Hz, 2 channel\(s\), 24-bit, asynchronous with feedback", "class 2.0 DAC plugged in", m)
            see(r"NOTIFY default render Speakers \(Async Studio DAC\)", "it is the default now", m)
            t0 = time.time()
            while time.time() - t0 < 20 and not d.pcm:
                time.sleep(0.1)
            time.sleep(3)
            ck(d.rate == 48000 and d.fb > 10, "its clock is set to 48 kHz, its feedback endpoint is read")
            p0, f0 = d.pkts, d.frames
            time.sleep(4)
            per = (d.frames - f0) / max(1, d.pkts - p0)
            ck(abs(per - d.wanted()) < 0.004, "frames per packet follow the feedback: %.4f sent, %.4f asked (nominal 6.0000)" % (per, d.wanted()))
            x = three_seconds(d)
            amp, worst, share = tone(x, 48000)
            ck(len(x) > 48000 * 2 and 11000 < amp < 13000 and share > 0.98, "DAC: receives the 440 Hz tone (%d samples, amplitude %d, in %.1f%% of the windows)" % (len(x), amp, share * 100))
            m = len(ser.text())
            see(r"REC 1000 Hz rms (7\d\d\d|8\d\d\d|9\d\d\d)", "its 24-bit stereo input is recorded", m)
            d.garbage = True
            time.sleep(1)
            p0, f0 = d.pkts, d.frames
            time.sleep(2)
            per = (d.frames - f0) / max(1, d.pkts - p0)
            ck(5.9 < per < 6.1, "nonsense on the feedback endpoint is ignored (%.4f)" % per)
        # ---- a client on a named endpoint ---------------------------------------------------------------------
        m = len(ser.text())
        ser.send("l\r")
        see(r"LIST %d endpoints, waveOut %d waveIn %d" % ((5, 3, 2) if hs else (3, 2, 1)), "every device is listed", m)
        ser.send("b\r")
        see(r"BOUND to .*: 00000000", "a WASAPI client on this endpoint", m)
        time.sleep(1)
        last.unplug()
        see(r"BOUND ended 88890004 state 4", "unplugged: it gets AUDCLNT_E_DEVICE_INVALIDATED", m)
        if hs:
            see(r"NOTIFY default render Headphones \(USB PnP Headset\)", "the headset is the default again", m)
            t0 = time.time()
            time.sleep(4)
            amp, worst, share = tone(h.heard(t0 + 1.5), 48000)
            ck(11000 < amp < 13000, "and the tone goes on there")
            h.unplug()
        see(r"REC closed", "the recording ended with the last microphone", m)
        time.sleep(2)
        # ---- Settings > Sound -------------------------------------------------------------------------------------
        m = len(ser.text())
        ser.send("q\r")
        see(r"RESULT usbsnd OK", "usbsnd ended", m)
        see(r"usbsnd.exe exited with code 0", "exit code 0", m)
        m = len(ser.text())
        ser.send("sound\r")
        g = ser.wait_re(r"xruns (\d+), clipped", 20, m)
        print("   mixer: xruns %s" % (g.group(1) if g else "?"))
        if os.path.exists(a.settings) and a.mode == "xhci":
            h = uacdev.Headset(tmp + "/head")
            h.plug()
            time.sleep(4)
            m = len(ser.text())
            ser.send("start settings sound\r")
            see(r"\[settings\] sound device out .*USB PnP Headset.*default", "Settings lists the headset", m, 60)
            see(r"\[settings\] sound device in .*USB PnP Headset", "... and its microphone", m)
            p = ser.wait_re(r"\[settings\] hit output 0 at (\d+),(\d+)", 30, m)
            if ck(p, "the card can be chosen"):
                time.sleep(1)
                ut.screendump(mon, tmp, os.path.join(a.out, "settings-sound.png"))
                m = len(ser.text())
                ut.click(qmp, int(p.group(1)), int(p.group(2)))
                see(r"default playback device: QEMU", "a click makes the card the default", m)
        mon.sock.sendall(b"quit\n")
        q.wait(timeout=20)
        x = wav(w_u)
        amp, worst, share = tone(x[4800:-4800], 48000)
        ck(len(x) > 48000 * 3 and 11000 < amp < 13000 and share > 0.95, "usb-audio's WAV has the tone (%.1f s, amplitude %d, in %.1f%% of the windows)" % (len(x) / 48000, amp, share * 100))
        amp, worst, share = tone(wav(w_h), 48000)
        ck(share > 0.2, "the card's WAV has it before and after (%.0f%% of the windows)" % (share * 100))
    finally:
        q.kill()
        q.wait()
        subprocess.run(["rm", "-rf", tmp])
    print("== usb sound (%s): %s" % (a.mode, "all passed" if not bad[0] else "%d FAILED" % bad[0]))
    return 1 if bad[0] else 0


if __name__ == "__main__":
    sys.exit(main())
