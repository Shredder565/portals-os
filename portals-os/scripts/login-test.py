#!/usr/bin/env python3
"""Boot the Portals ISO in QEMU and log in to the live session over the serial console.

Fails unless the live user exists and can log in with the documented password, so
a missing account (for example a dropped user-setup package) stops the build.

  python3 scripts/login-test.py out/portals-amd64.hybrid.iso [timeout-seconds]

Writes out/login-serial.log.
"""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

USER, PASSWORD = "portals", "live"


def ovmf_pair():
    for code in ("/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_CODE.fd"):
        if os.path.exists(code):
            return code, code.replace("CODE", "VARS")
    sys.exit("login-test: no OVMF firmware found (install ovmf)")


class Serial:
    def __init__(self, path, log):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        for _ in range(50):
            try:
                self.sock.connect(path)
                break
            except OSError:
                time.sleep(0.2)
        else:
            sys.exit("login-test: could not connect to the QEMU serial socket")
        self.sock.settimeout(1)
        self.buf = ""
        self.log = log

    def expect(self, *needles, timeout):
        end = time.time() + timeout
        while time.time() < end:
            for n in needles:
                i = self.buf.find(n)
                if i >= 0:
                    self.buf = self.buf[i + len(n):]
                    return n
            try:
                data = self.sock.recv(4096)
            except socket.timeout:
                continue
            if not data:
                break
            text = data.decode("utf-8", "replace")
            self.log.write(text)
            self.log.flush()
            self.buf += text
        return None

    def send(self, line):
        self.sock.sendall((line + "\r").encode())


def main():
    iso = sys.argv[1] if len(sys.argv) > 1 else sys.exit(__doc__)
    timeout = int(sys.argv[2]) if len(sys.argv) > 2 else 900
    out = os.path.dirname(os.path.abspath(iso))
    tmp = tempfile.mkdtemp()
    sock_path = os.path.join(tmp, "serial.sock")
    code, vars_src = ovmf_pair()
    vars_copy = os.path.join(tmp, "OVMF_VARS.fd")
    shutil.copy(vars_src, vars_copy)
    accel = "kvm" if os.access("/dev/kvm", os.W_OK) else "tcg"

    qemu = subprocess.Popen([
        "qemu-system-x86_64", "-machine", f"q35,accel={accel}", "-m", "4096", "-smp", "2",
        "-drive", f"if=pflash,format=raw,readonly=on,file={code}",
        "-drive", f"if=pflash,format=raw,file={vars_copy}",
        "-cdrom", iso, "-boot", "d", "-device", "virtio-vga", "-display", "none",
        "-serial", f"unix:{sock_path},server,nowait",
    ])
    result = "FAIL"
    try:
        with open(os.path.join(out, "login-serial.log"), "w") as log:
            s = Serial(sock_path, log)
            # Press Enter at the boot menu in case it waits.
            time.sleep(20)
            s.send("")
            # live-config may log the user in automatically; that also proves the account exists.
            first = s.expect("login:", "$ ", timeout=timeout)
            if not first:
                print("login-test: FAIL, no login prompt or shell on the serial console")
                return 1
            if first == "login:":
                s.send(USER)
                if not s.expect("Password:", "password:", timeout=60):
                    print("login-test: FAIL, no password prompt")
                    return 1
                s.send(PASSWORD)
                got = s.expect("$ ", "Login incorrect", timeout=90)
                if got != "$ ":
                    print(f"login-test: FAIL, could not log in as {USER} ({got or 'no shell prompt'})")
                    return 1
            s.send("whoami; echo PORTALS_LOGIN_$((40+2))")
            if not s.expect(USER, timeout=60):
                print(f"login-test: FAIL, shell is not running as {USER}")
                return 1
            if not s.expect("PORTALS_LOGIN_42", timeout=60):
                print("login-test: FAIL, shell did not respond")
                return 1
            result = "PASS"
            print(f"login-test: PASS, logged in as {USER} on the live system ({accel})")
            return 0
    finally:
        qemu.kill()
        qemu.wait()
        shutil.rmtree(tmp, ignore_errors=True)
        if result != "PASS":
            print("see out/login-serial.log")


if __name__ == "__main__":
    sys.exit(main())
