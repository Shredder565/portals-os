#!/usr/bin/env python3
"""net-test.py - boot a network test image in QEMU (OVMF, user networking)
once per network card and check the stack end to end. Standard library only.

On the host it runs:
  - an HTTP server (http.server) with a 4 MB file and its CRC-32 (bound to
    :: when the host has IPv6, else 127.0.0.1),
  - a DNS server: portals-test.example -> A 10.0.2.2 + AAAA fd01::2,
    portals6-test.example -> AAAA fd01::2 only (no A),
  - after the guest says "NETTEST echo ready": a TCP client that sends 4 MB
    through hostfwd to the guest's echo server (port 7) and checks the echo.
The guest (command "nettest HTTP_PORT DNS_PORT") does DHCP, ping, DNS,
HTTP GET + CRC, loopback, echo, printing "NETTEST PASS|FAIL ..." lines.
Guest traffic to 10.0.2.2:port reaches the host's 127.0.0.1:port (slirp).

IPv6 (unless --no-ipv6): slirp runs with ipv6-net=fd00::/64 (router
advertisements, fd00::2 = the host); a second NIC of the same model is
wired to ip6peer.py (an IPv6 router, DHCPv6, DNS and HTTP server in user
space, fd01::/64: needs no IPv6 on the host). The guest's "nettest6"
checks SLAAC (stable privacy + temporary), DHCPv6, RA MTU, ping6 (global
and link-local), AAAA over IPv4 and IPv6, RFC 6724 order, ::1 and
dual-stack sockets, HTTP over IPv6 with CRC, the MSS, path MTU discovery
and UDP fragmentation; then wsget.exe fetches through Winsock by IPv6
literal and by a name with only an AAAA record. If the host has IPv6,
the guest also fetches from the host's HTTP server through slirp.

  net-test.py --img IMG [--nic virtio-net-pci,e1000,e1000e,rtl8139] [--log DIR]
              [--prompt TEXT --quit CMD --irqs]   (test harness: --prompt 'net> ' --quit exit --irqs)
Prints PASS/FAIL lines; exits 1 if anything failed. QEMU is always killed.
"""
import argparse, functools, http.server, os, random, shutil, socket, struct, subprocess
import sys, tempfile, threading, time, zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ip6peer  # noqa: E402

TEST_NAME = "portals-test.example"
NAMES = {                                                    # name -> (A, AAAA)
    TEST_NAME: (bytes([10, 0, 2, 2]), bytes.fromhex("fd010000000000000000000000000002")),
    "portals6-test.example": (None, bytes.fromhex("fd010000000000000000000000000002")),
}


def host_has_ipv6():
    try:
        s = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
        s.bind(("::1", 0))
        s.close()
        return True
    except OSError:
        return False


def free_udp_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a):
        pass


def dns_answer(q):
    """A / AAAA answers for NAMES (NODATA for a missing type), NXDOMAIN for the rest."""
    if len(q) < 12:
        return None
    i, labels = 12, []
    while i < len(q) and q[i]:
        labels.append(q[i + 1:i + 1 + q[i]].decode("ascii", "replace"))
        i += 1 + q[i]
    if i + 5 > len(q):
        return None
    qend = i + 5
    qtype = struct.unpack(">H", q[i + 1:i + 3])[0]
    name = ".".join(labels).lower()
    rec = NAMES.get(name)
    data = None if not rec else rec[0] if qtype == 1 else rec[1] if qtype == 28 else None
    hdr = q[:2] + struct.pack(">HHHHH", 0x8180 if rec else 0x8183, 1, 1 if data else 0, 0, 0)
    ans = (b"\xc0\x0c" + struct.pack(">HHIH", qtype, 1, 60, len(data)) + data) if data else b""
    return hdr + q[12:qend] + ans


def dns_server(sock):
    while True:
        try:
            q, addr = sock.recvfrom(512)
        except OSError:
            return
        a = dns_answer(q)
        if a:
            sock.sendto(a, addr)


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
                settle(self.text, i + len(needle))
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


def run_nic(a, nic, www, http_port, dns_port, logdir, files):
    tmp = tempfile.mkdtemp(prefix="portals-net-")
    ser_path = os.path.join(tmp, "serial.sock")
    echo_port = free_port()
    vars_fd = os.path.join(tmp, "vars.fd")
    shutil.copy(a.vars, vars_fd)
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    rom = ",romfile=" if nic != "virtio-net-pci" else ""
    dev = nic + ",netdev=n" + rom
    peer, v6 = None, []
    if a.ipv6:
        peer = ip6peer.Peer(files, dns_answer)
        qport = free_udp_port()
        v6 = ["-netdev", "socket,id=p,udp=127.0.0.1:%d,localaddr=127.0.0.1:%d" % (peer.port(), qport),
              "-device", nic + ",netdev=p,mac=52:54:00:12:34:57" + rom]
        peer.start(qport)
    netdev = "user,id=n,hostfwd=tcp:127.0.0.1:%d-:7" % echo_port
    if a.ipv6:
        netdev += ",ipv4=on,ipv6=on,ipv6-net=fd00::/64"
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", *accel,
           "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
           "-drive", "if=pflash,format=raw,file=" + vars_fd,
           "-drive", "format=raw,file=" + a.img, "-snapshot",
           "-netdev", netdev, "-device", dev, *v6,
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
        end4 = len(ser.text())
        for line in ser.text()[pos:end4].splitlines():
            if line.startswith("NETTEST PASS ") or line.startswith("NETTEST FAIL "):
                _, verdict, what, *rest = line.split(" ", 3)
                results.append((verdict == "PASS", what, " ".join(rest)))
        if a.wsget:                                          # a Windows program using ws2_32.dll
            mark = len(ser.text())
            ser.send("wsget 10.0.2.2 %d /test.bin %08x\r" % (http_port, a.crc))
            p = ser.wait_for("RESULT wsget", 60, mark)
            line = ser.text()[p:].split("\n")[0].strip() if p >= 0 else "no result"
            results.append((line.startswith("OK"), "wsget", "Winsock program: " + line))
        if a.ipv6:
            mark = len(ser.text())
            t0 = time.time()
            ser.send("nettest6 %d %d peer%s\r" % (http_port, dns_port, " slirphttp" if a.host_v6 else ""))
            p = ser.wait_for("NETTEST DONE", a.timeout, mark)
            results.append((p >= 0, "done6", "guest IPv6 test finished in %.1f s" % (time.time() - t0)))
            for line in ser.text()[mark:].splitlines():
                if line.startswith("NETTEST PASS ") or line.startswith("NETTEST FAIL "):
                    _, verdict, what, *rest = line.split(" ", 3)
                    results.append((verdict == "PASS", what, " ".join(rest)))
            if not a.host_v6:
                results.append((True, "http6-slirp", "SKIPPED: the host has no IPv6 (fetch from fd00::2 through slirp)"))
            st = peer.stats
            results.append((st["ns_answered_by_guest"] > 0, "nd-mcast",
                            "the guest answered %d neighbour solicitation(s) sent to its solicited-node groups"
                            % st["ns_answered_by_guest"]))
            kinds = {1: "Solicit", 3: "Request", 5: "Renew", 11: "Information-request"}
            seen = ", ".join(kinds.get(t, str(t)) for t in sorted(set(st["dhcp"])))
            results.append((1 in st["dhcp"] and 3 in st["dhcp"], "dhcp6-server", "the peer's DHCPv6 server saw: " + (seen or "nothing")))
            results.append((st["ptb_sent"] > 0, "ptb", "the peer sent %d packet-too-big, %d TCP retransmits, guest SYN MSS %s"
                            % (st["ptb_sent"], st["tcp_retransmits"], sorted(set(st["guest_mss"])))))
            if a.wsget:
                ser.send("dns fd01::3\r")
                time.sleep(1)
                for host, what in (("fd01::2", "wsget6-literal"), ("portals6-test.example", "wsget6-name")):
                    mark = len(ser.text())
                    ser.send("wsget %s 80 /test.bin %08x\r" % (host, a.crc))
                    p = ser.wait_for("RESULT wsget", 90, mark)
                    line = ser.text()[p:].split("\n")[0].strip() if p >= 0 else "no result"
                    results.append((line.startswith("OK") and "family=AF_INET6" in line, what, "Winsock program: " + line))
                ser.send("dns off\r")
                time.sleep(1)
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
        if peer:
            peer.stop()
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
    ap.add_argument("--no-ipv6", dest="ipv6", action="store_false", help="leave out the IPv6 part (nettest6, the peer NIC)")
    a = ap.parse_args()
    a.host_v6 = host_has_ipv6()
    os.makedirs(a.log, exist_ok=True)

    www = tempfile.mkdtemp(prefix="portals-www-")
    blob = random.Random(1234).randbytes(4 << 20)
    open(os.path.join(www, "test.bin"), "wb").write(blob)
    open(os.path.join(www, "test.bin.crc"), "w").write("%08x\n" % zlib.crc32(blob))
    files = {"/test.bin": blob, "/test.bin.crc": b"%08x\n" % zlib.crc32(blob)}
    if a.host_v6:                                            # dual stack: slirp's fd00::2 reaches ::1
        class Server6(http.server.ThreadingHTTPServer):
            address_family = socket.AF_INET6

            def server_bind(self):
                self.socket.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
                super().server_bind()
        httpd = Server6(("::", 0), functools.partial(QuietHandler, directory=www))
        dns = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
        dns.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
        dns.bind(("::", 0))
    else:
        httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(QuietHandler, directory=www))
        dns = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        dns.bind(("127.0.0.1", 0))
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    threading.Thread(target=dns_server, args=(dns,), daemon=True).start()
    http_port, dns_port = httpd.server_address[1], dns.getsockname()[1]
    a.crc = zlib.crc32(blob)
    print("== host: HTTP on %s:%d (test.bin 4 MB, crc32 %08x), DNS on port %d; host IPv6: %s"
          % ("[::]" if a.host_v6 else "127.0.0.1", http_port, zlib.crc32(blob), dns_port, "yes" if a.host_v6 else "no"))

    failed = 0
    for nic in a.nic.split(","):
        print("== %s" % nic, flush=True)
        for ok, what, detail in run_nic(a, nic, www, http_port, dns_port, a.log, files):
            print("%s %s %s: %s" % ("PASS" if ok else "FAIL", nic, what, detail), flush=True)
            failed += not ok
    httpd.shutdown()
    dns.close()
    shutil.rmtree(www, ignore_errors=True)
    print("== %s" % ("all network tests passed" if not failed else "%d network check(s) FAILED" % failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
