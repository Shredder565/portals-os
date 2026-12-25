#!/usr/bin/env python3
"""qemu-test.py - boot the Portals Core test image in QEMU and drive it like a
user would. Standard library only. Used by test.sh.

  1. boot; \\PORTALS\\STARTUP.TXT runs every test program (serial log saved);
  2. type a command and a line of input over the serial port;
  3. type a command and a line of input on the PS/2 keyboard (QEMU monitor
     "sendkey");
  4. take a screenshot of the framebuffer console (monitor "screendump",
     converted to PNG);
  5. type "shutdown" on the PS/2 keyboard and wait for QEMU to exit by
     itself (ACPI power off).

Prints "STEP <name> ok" or "STEP <name> FAILED ..." lines; exits 1 if any
step failed. QEMU is always killed at the end.
"""
import argparse, os, shlex, socket, struct, subprocess, sys, tempfile, threading, time, zlib


def settle(text, pos):
    """The guest's log arrives character by character: once something was found, let its line end
    (or, for a prompt, let it stay quiet for a moment) before anybody reads the rest of the line."""
    size, quiet, end = -1, time.time(), time.time() + 2
    while time.time() < end:
        t = text()
        if "\n" in t[pos:] or (len(t) == size and time.time() - quiet > 0.25):
            return
        if len(t) != size:
            size, quiet = len(t), time.time()
        time.sleep(0.02)


class Serial:
    """The guest's COM1, through a Unix socket; everything is logged."""

    def __init__(self, path, log):
        self.sock = connect(path)
        self.log = open(log, "wb")
        self.buf = b""
        self.lock = threading.Lock()
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            try:
                data = self.sock.recv(4096)
            except OSError:
                return
            if not data:
                return
            with self.lock:
                self.buf += data
                self.log.write(data)
                self.log.flush()

    def text(self):
        with self.lock:
            return self.buf.decode("utf-8", "replace").replace("\r", "")

    def wait_for(self, needle, timeout, start=0):
        """Wait until `needle` appears after position `start`; return the end position or -1."""
        end = time.time() + timeout
        while time.time() < end:
            t = self.text()
            i = t.find(needle, start)
            if i >= 0:
                settle(self.text, i + len(needle))
                return i + len(needle)
            time.sleep(0.1)
        return -1

    def send(self, s):
        for ch in s.encode():                 # one byte at a time, like a person typing fast
            self.sock.sendall(bytes([ch]))
            time.sleep(0.01)


class Monitor:
    """The QEMU human monitor, through a Unix socket."""

    def __init__(self, path):
        self.sock = connect(path)
        self._read_prompt()

    def _read_prompt(self):
        data = b""
        self.sock.settimeout(20)
        while not data.endswith(b"(qemu) "):
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            data += chunk
        return data

    def cmd(self, c):
        self.sock.sendall(c.encode() + b"\n")
        return self._read_prompt()


def connect(path, timeout=20):
    end = time.time() + timeout
    while True:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(path)
            return s
        except OSError:
            if time.time() > end:
                raise
            time.sleep(0.05)


# US keyboard: character -> QEMU sendkey name
KEYNAMES = {" ": "spc", ",": "comma", ".": "dot", "/": "slash", "-": "minus", "=": "equal",
            ";": "semicolon", "'": "apostrophe", "\n": "ret"}
SHIFTED = {"!": "1", "@": "2", "#": "3", "$": "4", "%": "5", "^": "6", "&": "7", "*": "8",
           "(": "9", ")": "0", "_": "minus", "+": "equal", ":": "semicolon", '"': "apostrophe",
           "<": "comma", ">": "dot", "?": "slash"}


def type_ps2(mon, text):
    for ch in text:
        if ch.isalpha() and ch.isupper():
            key = "shift-" + ch.lower()
        elif ch in SHIFTED:
            key = "shift-" + KEYNAMES.get(SHIFTED[ch], SHIFTED[ch])
        else:
            key = KEYNAMES.get(ch, ch)
        mon.cmd("sendkey %s 30" % key)
        time.sleep(0.05)


def ppm_to_png(ppm, png):
    data = open(ppm, "rb").read()
    fields, pos = [], 0
    while len(fields) < 4:                     # P6 width height maxval (comments are not used by QEMU)
        while data[pos:pos + 1].isspace():
            pos += 1
        start = pos
        while not data[pos:pos + 1].isspace():
            pos += 1
        fields.append(data[start:pos])
    pos += 1
    w, h = int(fields[1]), int(fields[2])
    pixels = data[pos:pos + w * h * 3]
    raw = b"".join(b"\0" + pixels[y * w * 3:(y + 1) * w * 3] for y in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(png, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
    return w, h


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--code", required=True)
    ap.add_argument("--vars", required=True)
    ap.add_argument("--log", required=True)
    ap.add_argument("--screen", required=True)
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--extra", default="", help="more QEMU options, e.g. \"-m 4G -smp 2\"")
    a = ap.parse_args()

    tmp = tempfile.mkdtemp(prefix="portals-qemu-")
    ser_path, mon_path = os.path.join(tmp, "serial.sock"), os.path.join(tmp, "monitor.sock")
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "256M", *accel, *shlex.split(a.extra),
           "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
           "-drive", "if=pflash,format=raw,file=" + a.vars,
           "-drive", "format=raw,file=" + a.img, "-snapshot",
           "-net", "none", "-display", "none", "-no-reboot",
           "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_path, "-serial", "chardev:ser0",
           "-monitor", "unix:%s,server=on,wait=off" % mon_path]
    qemu_err = open(os.path.join(tmp, "qemu.err"), "w+")
    qemu = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=qemu_err)
    failed = []
    deadline = time.time() + a.timeout

    def step(name, ok, detail=""):
        print("STEP %s %s%s" % (name, "ok" if ok else "FAILED", (" " + detail) if detail else ""), flush=True)
        if not ok:
            failed.append(name)
        return ok

    def left():
        return max(1, deadline - time.time())

    try:
        ser = Serial(ser_path, a.log)
        mon = Monitor(mon_path)

        # 1. boot and the startup programs
        pos = ser.wait_for('Type "help" for commands.', left())
        if step("boot", pos >= 0, "(startup programs ran, shell ready)"):
            pos = ser.wait_for("portals> ", left(), pos)

            # 2. serial input: a command, then a line for the program
            ser.send("input serial\r")
            p = ser.wait_for("Type a line: ", left(), pos)
            if p >= 0:
                ser.send("typed over serial\r")
                p = ser.wait_for("input.exe exited", left(), p)
            step("serial-input", p >= 0)
            pos = max(pos, ser.wait_for("portals> ", left(), max(p, pos)))

            # 3. PS/2 keyboard: the same through QEMU's emulated keyboard
            type_ps2(mon, "input ps2\n")
            p = ser.wait_for("Type a line: ", left(), pos)
            if p >= 0:
                type_ps2(mon, "Hello, PS/2 World\n")
                p = ser.wait_for("input.exe exited", left(), p)
            step("ps2-input", p >= 0)
            pos = max(pos, ser.wait_for("portals> ", left(), max(p, pos)))
            time.sleep(0.5)

            # 4. processes: a CPU-bound program in the background while an
            #    interactive one runs in the foreground; ps, kill, Ctrl+C
            ser.send("start spin\r")
            p = ser.wait_for("started spin.exe (process ", left(), pos)
            pid = ""
            if p >= 0:
                t = ser.text()
                while p < len(t) and t[p].isdigit():
                    pid += t[p]
                    p += 1
            step("background", bool(pid), "(spin.exe is process %s)" % pid)
            pos = max(pos, ser.wait_for("portals> ", left(), max(p, pos)))
            before = ser.text()[pos:].count("spin alive")
            ser.send("input fair\r")
            p = ser.wait_for("Type a line: ", left(), pos)
            if p >= 0:
                time.sleep(1.0)
                ser.send("typed while spin runs\r")
                p = ser.wait_for("RESULT input fair line=[typed while spin runs]", left(), p)
            alive = ser.text()[pos:].count("spin alive") - before
            step("fairness", p >= 0 and alive >= 3, "(spin printed %d lines meanwhile)" % alive)
            pos = max(pos, ser.wait_for("portals> ", left(), max(p, pos)))
            ser.send("ps\r")
            p = ser.wait_for("spin.exe", left(), pos)
            step("ps", p >= 0)
            pos = max(pos, ser.wait_for("portals> ", left(), max(p, pos)))
            ser.send("kill %s\r" % pid)
            p = ser.wait_for("spin.exe exited with code 1 ", left(), pos)
            step("kill", p >= 0)
            pos = max(pos, ser.wait_for("portals> ", left(), max(p, pos)))
            ser.send("spin\r")
            p = ser.wait_for("spin alive 2", left(), pos)
            if p >= 0:
                ser.send("\x03")
                p = ser.wait_for("spin.exe exited with code -1073741510 ", left(), p)
            step("ctrl-c", p >= 0)
            pos = max(pos, ser.wait_for("portals> ", left(), max(p, pos)))
            time.sleep(0.3)

            # 5. screenshot of the framebuffer console
            ppm = os.path.join(tmp, "screen.ppm")
            mon.cmd("screendump " + ppm)
            for _ in range(50):
                if os.path.exists(ppm) and os.path.getsize(ppm) > 0:
                    break
                time.sleep(0.1)
            try:
                w, h = ppm_to_png(ppm, a.screen)
                step("screenshot", True, "%s (%dx%d)" % (a.screen, w, h))
            except Exception as e:  # noqa: BLE001
                step("screenshot", False, str(e))

            # 6. power off from the PS/2 keyboard; QEMU must exit by itself
            type_ps2(mon, "shutdown\n")
            try:
                rc = qemu.wait(timeout=min(30, left()))
                step("acpi-poweroff", rc == 0, "(QEMU exited by itself, status %d)" % rc)
            except subprocess.TimeoutExpired:
                step("acpi-poweroff", False, "(QEMU still running)")
    except Exception as e:  # noqa: BLE001
        step("driver", False, repr(e))
    finally:
        if qemu.poll() is None:
            qemu.kill()
            qemu.wait()
        qemu_err.seek(0)
        err = [l for l in qemu_err.read().splitlines() if "waiting for connection" not in l]
        if err:
            print("QEMU said:\n  " + "\n  ".join(err[-10:]), flush=True)
        qemu_err.close()
        for f in os.listdir(tmp):
            os.unlink(os.path.join(tmp, f))
        os.rmdir(tmp)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
