#!/usr/bin/env python3
"""net-test.py - boot a network test image in QEMU (OVMF, user networking)
once per network card and check the stack end to end. Standard library only.

On the host it runs:
  - an HTTP server (http.server) with a 4 MB file and its CRC-32,
  - a DNS server that answers portals-test.example -> 10.0.2.2,
  - after the guest says "NETTEST echo ready": a TCP client that sends 4 MB
    through hostfwd to the guest's echo server (port 7) and checks the echo.
The guest (command "nettest HTTP_PORT DNS_PORT") does DHCP, ping, DNS,
HTTP GET + CRC, loopback, echo, printing "NETTEST PASS|FAIL ..." lines.
Guest traffic to 10.0.2.2:port reaches the host's 127.0.0.1:port (slirp).

  net-test.py --img IMG [--nic virtio-net-pci,e1000,e1000e,rtl8139] [--log DIR]
              [--prompt TEXT --quit CMD --irqs]   (test harness: --prompt 'net> ' --quit exit --irqs)
Prints PASS/FAIL lines; exits 1 if anything failed. QEMU is always killed.
"""
import argparse, functools, http.server, os, random, shutil, socket, struct, subprocess
import sys, tempfile, threading, time, zlib

TEST_NAME = "portals-test.example"


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a):
        pass


def dns_server(sock):
    """Answer A queries for TEST_NAME with 10.0.2.2; NXDOMAIN for the rest."""
    while True:
        try:
            q, addr = sock.recvfrom(512)
        except OSError:
            return
        if len(q) < 12:
            continue
        i, labels = 12, []
        while i < len(q) and q[i]:
            labels.append(q[i + 1:i + 1 + q[i]].decode("ascii", "replace"))
            i += 1 + q[i]
        qend = i + 5
        name = ".".join(labels).lower()
        found = name == TEST_NAME
        hdr = q[:2] + struct.pack(">HHHHH", 0x8180 if found else 0x8183, 1, 1 if found else 0, 0, 0)
        ans = (b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + bytes([10, 0, 2, 2])) if found else b""
        sock.sendto(hdr + q[12:qend] + ans, addr)


class Serial:
    def __init__(self, path, log):
        end = time.time() + 20
        while True:
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.connect(path)
                break
            except OSError:
                if time.time() > end:
                    raise
                time.sleep(0.05)
        self.log, self.buf, self.lock = open(log, "wb"), b"", threading.Lock()
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            try:
                d = self.sock.recv(4096)
            except OSError:
                return
            if not d:
                return
            with self.lock:
                self.buf += d
                self.log.write(d)
                self.log.flush()

    def text(self):
        with self.lock:
            return self.buf.decode("utf-8", "replace").replace("\r", "")

    def wait_for(self, needle, timeout, start=0):
        end = time.time() + timeout
        while time.time() < end:
            i = self.text().find(needle, start)
            if i >= 0:
                return i + len(needle)
            time.sleep(0.05)
        return -1

    def send(self, s):
        for ch in s.encode():
            self.sock.sendall(bytes([ch]))
            time.sleep(0.005)


def echo_client(port, size):
    """Send `size` random bytes to the guest's echo server; return (ok, detail)."""
    data = random.Random(7).randbytes(size)
    got = bytearray()
    t0 = time.time()
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=60)

        def reader():
            while True:
                d = s.recv(65536)
                if not d:
                    return
                got.extend(d)
        r = threading.Thread(target=reader, daemon=True)
        r.start()
        s.sendall(data)
        s.shutdown(socket.SHUT_WR)
        r.join(120)
        s.close()
    except OSError as e:
        return False, "error %r after %d bytes" % (e, len(got))
    dt = time.time() - t0
    ok = bytes(got) == data
    return ok, "%d of %d bytes back %s, %.1f s, %.0f KB/s" % (
        len(got), size, "intact" if ok else "DIFFERENT", dt, size / 1024 / max(dt, 0.001))


def run_nic(a, nic, www, http_port, dns_port, logdir):
    tmp = tempfile.mkdtemp(prefix="portals-net-")
    ser_path = os.path.join(tmp, "serial.sock")
    echo_port = free_port()
    vars_fd = os.path.join(tmp, "vars.fd")
    shutil.copy(a.vars, vars_fd)
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    dev = nic + ",netdev=n" + (",romfile=" if nic != "virtio-net-pci" else "")
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", *accel,
           "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
           "-drive", "if=pflash,format=raw,file=" + vars_fd,
           "-drive", "format=raw,file=" + a.img, "-snapshot",
           "-netdev", "user,id=n,hostfwd=tcp:127.0.0.1:%d-:7" % echo_port, "-device", dev,
           "-device", "isa-debug-exit,iobase=0xf4,iosize=4",
           "-display", "none", "-no-reboot", "-monitor", "none",
           "-chardev", "socket,id=s0,path=%s,server=on,wait=on" % ser_path, "-serial", "chardev:s0"]
    err = open(os.path.join(tmp, "qemu.err"), "w+")
    qemu = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=err)
    results = []
    log = os.path.join(logdir, "serial-%s.log" % nic)
    try:
        ser = Serial(ser_path, log)
        pos = ser.wait_for(a.prompt, 120)
        if pos < 0:
            results.append((False, "boot", "no prompt"))
            return results
        t0 = time.time()
        ser.send("nettest %d %d\r" % (http_port, dns_port))
        p = ser.wait_for("NETTEST echo ready", a.timeout, pos)
        if p >= 0:
            ok, detail = echo_client(echo_port, 4 << 20)
            results.append((ok, "echo-host", "host client through hostfwd: " + detail))
        p = ser.wait_for("NETTEST DONE", a.timeout, pos)
        results.append((p >= 0, "done", "guest test finished in %.1f s" % (time.time() - t0)))
        for line in ser.text()[pos:].splitlines():
            if line.startswith("NETTEST PASS ") or line.startswith("NETTEST FAIL "):
                _, verdict, what, *rest = line.split(" ", 3)
                results.append((verdict == "PASS", what, " ".join(rest)))
        if a.wsget:                                          # a Windows program using ws2_32.dll
            mark = len(ser.text())
            ser.send("wsget 10.0.2.2 %d /test.bin %08x\r" % (http_port, a.crc))
            p = ser.wait_for("RESULT wsget", 60, mark)
            line = ser.text()[p:].split("\n")[0].strip() if p >= 0 else "no result"
            results.append((line.startswith("OK"), "wsget", "Winsock program: " + line))
        if a.irqs:                                           # harness only: were there interrupts?
            ser.send("irqs\r")
            p = ser.wait_for("HARNESS irqs=", 10, pos)
            irq_line = ser.text()[p:].split("\n")[0] if p >= 0 else "?"
            mode = "interrupts" if ("interrupts\n" in ser.text() or "interrupts\r" in ser.text()) else "polled"
            n = int(irq_line) if irq_line.isdigit() else -1
            results.append((n > 0 if mode == "interrupts" else n >= 0, "irq",
                            "%s, %s MSI/MSI-X interrupts taken" % (mode, irq_line)))
        ser.send(a.quit + "\r")
        try:
            qemu.wait(timeout=20)
        except subprocess.TimeoutExpired:
            pass
    except Exception as e:  # noqa: BLE001
        results.append((False, "driver", repr(e)))
    finally:
        if qemu.poll() is None:
            qemu.kill()
            qemu.wait()
        err.seek(0)
        msgs = [l for l in err.read().splitlines() if "waiting for connection" not in l]
        if msgs:
            print("   QEMU said: " + " | ".join(msgs[-5:]))
        err.close()
        shutil.rmtree(tmp, ignore_errors=True)
    return results


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--nic", default="virtio-net-pci,e1000,e1000e,rtl8139")
    ap.add_argument("--code", default="/usr/share/OVMF/OVMF_CODE_4M.fd")
    ap.add_argument("--vars", default="/usr/share/OVMF/OVMF_VARS_4M.fd")
    ap.add_argument("--prompt", default='Type "help" for commands.', help="text the guest shows when ready (harness: 'net> ')")
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--log", default=".", help="directory for serial-<nic>.log")
    ap.add_argument("--wsget", action="store_true", help="also run wsget.exe (Winsock program, needs user mode)")
    ap.add_argument("--quit", default="shutdown", help="command that powers the guest off (harness: exit)")
    ap.add_argument("--irqs", action="store_true", help="test harness: check the MSI/MSI-X interrupt count")
    a = ap.parse_args()
    os.makedirs(a.log, exist_ok=True)

    www = tempfile.mkdtemp(prefix="portals-www-")
    blob = random.Random(1234).randbytes(4 << 20)
    open(os.path.join(www, "test.bin"), "wb").write(blob)
    open(os.path.join(www, "test.bin.crc"), "w").write("%08x\n" % zlib.crc32(blob))
    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(QuietHandler, directory=www))
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    dns = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    dns.bind(("127.0.0.1", 0))
    threading.Thread(target=dns_server, args=(dns,), daemon=True).start()
    http_port, dns_port = httpd.server_address[1], dns.getsockname()[1]
    a.crc = zlib.crc32(blob)
    print("== host: HTTP on 127.0.0.1:%d (test.bin 4 MB, crc32 %08x), DNS on 127.0.0.1:%d"
          % (http_port, zlib.crc32(blob), dns_port))

    failed = 0
    for nic in a.nic.split(","):
        print("== %s" % nic, flush=True)
        for ok, what, detail in run_nic(a, nic, www, http_port, dns_port, a.log):
            print("%s %s %s: %s" % ("PASS" if ok else "FAIL", nic, what, detail), flush=True)
            failed += not ok
    httpd.shutdown()
    dns.close()
    shutil.rmtree(www, ignore_errors=True)
    print("== %s" % ("all network tests passed" if not failed else "%d network check(s) FAILED" % failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
