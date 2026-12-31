"""Run a UEFI disk image in QEMU + OVMF and talk to it over the serial port.

    vm = VM(disk_image, workdir)
    vm.start()
    vm.wait_for("Choose an option")
    vm.send(b"\\r")                 # serial input (OVMF's ConIn includes the serial terminal)
    vm.sendkey("f8")               # PS/2 keyboard through the QEMU monitor
    vm.wait_exit()
    vm.text                        # serial output without ANSI escape sequences
"""
import os
import re
import socket
import subprocess
import threading
import time

OVMF_CODE = os.environ.get("OVMF_CODE", "/usr/share/OVMF/OVMF_CODE_4M.fd")
OVMF_VARS = os.environ.get("OVMF_VARS", "/usr/share/OVMF/OVMF_VARS_4M.fd")
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b[()][0-9A-Za-z]|\x1b[=>c]")


class Timeout(AssertionError):
    pass


class VM:
    def __init__(self, disk, workdir, name="vm", memory="256M", extra=()):
        self.extra = list(extra)
        self.vars_from = OVMF_VARS
        self.disk = disk
        self.workdir = workdir
        self.name = name
        self.memory = memory
        self.no_reboot = True
        self.raw = b""
        self.proc = None
        self.monitor_path = os.path.join(workdir, f"{name}.monitor")
        self.vars = os.path.join(workdir, f"{name}.vars.fd")
        self._lock = threading.Lock()

    # ------------------------------------------------------------------
    def start(self):
        with open(self.vars_from, "rb") as src, open(self.vars, "wb") as dst:
            dst.write(src.read())
        accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
        argv = ["qemu-system-x86_64", "-machine", "q35", "-m", self.memory, *accel,
                "-drive", f"if=pflash,format=raw,readonly=on,file={OVMF_CODE}",
                "-drive", f"if=pflash,format=raw,file={self.vars}",
                "-drive", f"format=raw,file={self.disk}",
                *self.extra, "-net", "none", "-display", "none", *(["-no-reboot"] if self.no_reboot else []),
                "-serial", "stdio",
                "-monitor", f"unix:{self.monitor_path},server,nowait"]
        self.proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            chunk = self.proc.stdout.read1(4096) if hasattr(self.proc.stdout, "read1") \
                else self.proc.stdout.read(1)
            if not chunk:
                return
            with self._lock:
                self.raw += chunk

    @property
    def text(self):
        with self._lock:
            raw = self.raw
        return ANSI.sub("", raw.decode("utf-8", "replace")).replace("\r", "")

    def log(self):
        path = os.path.join(self.workdir, f"{self.name}.serial.log")
        with open(path, "w") as f:
            f.write(self.text)
        return path

    # ------------------------------------------------------------------
    def wait_for(self, needle, timeout=90, since=0):
        end = time.time() + timeout
        while time.time() < end:
            if needle in self.text[since:]:
                return True
            if self.proc.poll() is not None:
                time.sleep(0.3)
                if needle in self.text[since:]:
                    return True
                raise Timeout(f"{self.name}: QEMU exited before {needle!r} appeared")
            time.sleep(0.1)
        raise Timeout(f"{self.name}: {needle!r} did not appear within {timeout}s")

    def send(self, data):
        self.proc.stdin.write(data)
        self.proc.stdin.flush()

    def monitor(self, cmd):
        for _ in range(50):
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(self.monitor_path)
                break
            except OSError:
                time.sleep(0.1)
        else:
            raise Timeout("no QEMU monitor")
        with s:
            s.settimeout(2)
            try:
                s.recv(4096)
            except socket.timeout:
                pass
            s.sendall(cmd.encode() + b"\n")
            time.sleep(0.2)

    def sendkey(self, key):
        self.monitor(f"sendkey {key}")

    def wait_exit(self, timeout=90):
        try:
            return self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.kill()
            raise Timeout(f"{self.name}: QEMU did not power off within {timeout}s")

    def kill(self):
        if self.proc and self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
