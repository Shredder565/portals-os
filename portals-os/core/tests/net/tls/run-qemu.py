#!/usr/bin/env python3
"""run-qemu.py --out OUT_DIR [--work DIR] - TLS, Schannel, WinHTTP, WinINet,
urlmon, CNG and the firewall in Portals Core under QEMU (user networking).

Host side: tests/net/tls/mkcerts.py makes a test PKI; webserver.py serves HTTPS
(RSA chain; ECDSA; an expired certificate; a wildcard one), plain HTTP and DNS
(*.example -> 10.0.2.2, the host as slirp shows it); two `openssl s_server -WWW`
(TLS 1.2 ECDSA and TLS 1.3 RSA). Guest side: a boot disk with Portals (out/),
Mozilla's roots in C:\\PORTALS\\SYSTEM\\certs.pem, certutil.exe and firewall.exe
(out/apps), and the test programs of tests/net/tls/apps built here with
mingw-w64 against the real import libraries (-lwinhttp, -lsecur32...).
The commands are typed over the serial port; every check is a PASS/FAIL line.
QEMU is always killed at the end."""
import argparse, importlib.util, os, random, shutil, signal, socket, subprocess, sys, tempfile, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
CORE = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
spec = importlib.util.spec_from_file_location("nettest", os.path.join(HERE, "..", "net-test.py"))
nettest = importlib.util.module_from_spec(spec)
sys.path.insert(0, os.path.join(HERE, ".."))
spec.loader.exec_module(nettest)
sys.path.insert(0, HERE)
import webserver  # noqa: E402

CC = os.environ.get("CC", "x86_64-w64-mingw32-gcc")
APPS = [("tlsget", "-municode", "-lwinhttp -lcrypt32"), ("inetget", "", "-lwininet"), ("urldl", "-municode", "-lurlmon -luuid"),
        ("schan", "", "-lsecur32 -lcrypt32 -lws2_32"), ("cngtest", "", "-lbcrypt"), ("fwtest", "", "-lws2_32"),
        ("certmt", "", "-lcrypt32"), ("webtest", "-municode", "-lwinhttp -lcrypt32 -lncrypt -lbcrypt -ladvapi32 -lsecur32")]


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def crc(b):
    return "%08x" % zlib.crc32(b)


class Run:
    def __init__(self, a):
        self.a, self.results, self.procs = a, [], []

    def check(self, ok, name, detail=""):
        self.results.append(ok)
        print("%s tls %s%s" % ("PASS" if ok else "FAIL", name, (": " + detail) if detail else ""), flush=True)

    def build(self):
        w = self.a.work
        os.makedirs(os.path.join(w, "apps"), exist_ok=True)
        for name, flags, libs in APPS:
            out = os.path.join(w, "apps", name + ".exe")
            cmd = "%s -O2 -s -Wall %s -o %s %s %s" % (CC, flags, out, os.path.join(HERE, "apps", name + ".c"), libs)
            if subprocess.call(cmd, shell=True):
                raise SystemExit("FAIL tls: cannot build %s" % name)
        self.p = {k: free_port() for k in ("https", "http", "ecdsa", "expired", "wild", "dns", "o12", "o13", "fw", "h2", "h2c", "proxy", "rocsp", "rcrl", "rgood")}
        # (the second argument: where the certificates of the rev-* servers say that their OCSP responder and CRL are)
        subprocess.check_call([sys.executable, os.path.join(HERE, "mkcerts.py"), os.path.join(w, "pki"), "http://portals-tls.example:%d" % self.p["http"]], stdout=subprocess.DEVNULL)
        subprocess.check_call(["bash", os.path.join(HERE, "mkpfx.sh"), os.path.join(w, "pki"), os.path.join(w, "pfx")])
        o = self.a.out
        esp = os.path.join(w, "esp.img")
        if os.path.exists(esp):
            os.remove(esp)
        subprocess.check_call(["truncate", "-s", "48M", esp])
        subprocess.check_call(["mformat", "-i", esp, "-T", "98304", "-h", "64", "-s", "32", "-v", "PORTALS", "::"])
        subprocess.check_call(["mmd", "-i", esp, "::/EFI", "::/EFI/BOOT", "::/PORTALS", "::/PORTALS/APPS", "::/PORTALS/SYSTEM"])
        subprocess.check_call(["mcopy", "-i", esp, os.path.join(o, "BOOTX64.EFI"), "::/EFI/BOOT/BOOTX64.EFI"])
        apps = [os.path.join(w, "apps", n + ".exe") for n, _, _ in APPS] + [os.path.join(o, "apps", n) for n in ("certutil.exe", "firewall.exe", "hello.exe")]
        subprocess.check_call(["mcopy", "-i", esp] + apps + ["::/PORTALS/APPS/"])
        shutil.copy(os.path.join(w, "pki", "roots.pem"), os.path.join(w, "TESTROOT.PEM"))
        subprocess.check_call(["mcopy", "-i", esp, os.path.join(w, "TESTROOT.PEM"), "::/PORTALS/APPS/TESTROOT.PEM"])
        subprocess.check_call(["mcopy", "-i", esp] + [os.path.join(w, "pfx", f + ".pfx") for f in ("chain", "ec", "server")] + [os.path.join(w, "pki", f + ".pem") for f in ("leaf-rsa", "int-rsa")] + ["::/PORTALS/APPS/"])
        certs = os.path.join(o, "system", "certs.pem")
        if os.path.exists(certs):
            subprocess.check_call(["mcopy", "-i", esp, certs, "::/PORTALS/SYSTEM/certs.pem"])
        open(os.path.join(w, "STARTUP.TXT"), "w").write("ver\n")
        subprocess.check_call(["mcopy", "-i", esp, os.path.join(w, "STARTUP.TXT"), "::/PORTALS/STARTUP.TXT"])
        self.img = os.path.join(w, "tls.img")
        subprocess.check_call([sys.executable, os.path.join(CORE, "tools", "mkgpt.py"), self.img, esp], stdout=subprocess.DEVNULL)
        os.remove(esp)

    def servers(self):
        pki = os.path.join(self.a.work, "pki")
        p = self.p
        cmd = [sys.executable, os.path.join(HERE, "webserver.py"), "--certdir", pki, "--https", str(p["https"]), "--http", str(p["http"]),
               "--extra-https", "%d:leaf-ec" % p["ecdsa"], "--extra-https", "%d:expired" % p["expired"],
               "--extra-https", "%d:leaf-wild" % p["wild"], "--extra-https", "%d:rev-ocsp" % p["rocsp"],
               "--extra-https", "%d:rev-crl" % p["rcrl"], "--extra-https", "%d:rev-good" % p["rgood"], "--dns", str(p["dns"]), "--dns-ip", "10.0.2.2",
               "--ready", os.path.join(self.a.work, "web.ready")]
        self.procs.append(subprocess.Popen(cmd, stdout=open(os.path.join(self.a.work, "web.log"), "w"), stderr=subprocess.STDOUT))
        www = os.path.join(self.a.work, "www")
        os.makedirs(www, exist_ok=True)
        self.hello = b"hello over openssl s_server\n" * 40
        open(os.path.join(www, "hello.txt"), "wb").write(self.hello)
        for key, cert, ver in (("o12", "leaf-ec", "-tls1_2"), ("o13", "leaf-rsa", "-tls1_3")):
            self.procs.append(subprocess.Popen(["openssl", "s_server", "-quiet", "-WWW", "-accept", "127.0.0.1:%d" % p[key], "-cert", os.path.join(pki, cert + ".pem"),
                                                "-key", os.path.join(pki, cert + ".key"), "-cert_chain", os.path.join(pki, cert + "-chain.pem"), ver],
                                               cwd=www, stdout=subprocess.DEVNULL, stderr=open(os.path.join(self.a.work, key + ".log"), "w")))
        ready = ["web"]
        self.node = shutil.which("node")
        if self.node:                                        # HTTP/2: Node's server, once with and once without client certificates
            for key, extra in (("h2", []), ("h2c", [os.path.join(pki, "roots.pem")])):
                self.procs.append(subprocess.Popen([self.node, os.path.join(HERE, "h2server.js"), pki, str(p[key]), os.path.join(self.a.work, key + ".ready")] + extra,
                                                   stdout=subprocess.DEVNULL, stderr=open(os.path.join(self.a.work, key + ".log"), "w")))
                ready.append(key)
        self.procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "proxy.py"), str(p["proxy"]), os.path.join(self.a.work, "proxy.ready")],
                                           stdout=open(os.path.join(self.a.work, "proxy.log"), "w"), stderr=subprocess.STDOUT))
        ready.append("proxy")
        for _ in range(200):
            if all(os.path.exists(os.path.join(self.a.work, k + ".ready")) for k in ready):
                break
            time.sleep(0.1)

    def cmd(self, line, until, timeout=240):
        """type a command; wait for `until` (a RESULT prefix) and the end of the program"""
        mark = len(self.ser.text())
        t0 = time.time()
        self.ser.send(line + "\r")
        p = self.ser.wait_for(until, timeout, mark)
        if p < 0:
            return None, time.time() - t0
        prog = line.split()[0]
        self.ser.wait_for("[portals] %s.exe exited" % prog, 30, mark)
        out = self.ser.text()[p:].split("\n")[0].strip()          # (after the end: the line may have arrived in pieces)
        return out, time.time() - t0

    def run(self):
        a = self.a
        tmp = tempfile.mkdtemp(prefix="portals-tls-")
        ser_path = os.path.join(tmp, "serial.sock")
        vars_fd = os.path.join(tmp, "vars.fd")
        shutil.copy(a.vars, vars_fd)
        accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else (["-cpu", a.cpu] if a.cpu else [])
        p = self.p
        qcmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", *accel,
                "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code, "-drive", "if=pflash,format=raw,file=" + vars_fd,
                "-drive", "format=raw,file=" + self.img, "-snapshot",
                "-netdev", "user,id=n,hostfwd=tcp:127.0.0.1:%d-:5555" % p["fw"], "-device", "virtio-net-pci,netdev=n",
                "-display", "none", "-no-reboot", "-monitor", "none",
                "-chardev", "socket,id=s0,path=%s,server=on,wait=on" % ser_path, "-serial", "chardev:s0"]
        err = open(os.path.join(a.work, "qemu.err"), "w")
        qemu = subprocess.Popen(qcmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=err)
        self.procs.append(qemu)
        try:
            self.ser = nettest.Serial(ser_path, os.path.join(a.work, "serial.log"))
            if self.ser.wait_for('Type "help" for commands.', 300) < 0:
                self.check(False, "boot", "no prompt")
                return
            self.ser.wait_for("DHCP lease", 90)
            time.sleep(3)
            self.steps()
            self.ser.send("shutdown\r")
            qemu.wait(timeout=60)
        except Exception as e:  # noqa: BLE001
            self.check(False, "driver", repr(e))
        finally:
            if qemu.poll() is None:
                qemu.kill()
                qemu.wait()
            shutil.rmtree(tmp, ignore_errors=True)

    def expect(self, name, line, until, want, timeout=240, info=""):
        out, dt = self.cmd(line, until, timeout)
        ok = out is not None and all(w in out for w in want)
        self.check(ok, name, "%s (%.1f s)%s" % (out if out is not None else "no result", dt, info))
        return out

    def steps(self):
        p, H = self.p, "portals-tls.example"
        log = lambda: self.ser.text()
        self.ser.send("dns 10.0.2.2 %d\r" % p["dns"])
        time.sleep(2)
        # 1. without the test root: Mozilla's roots only -> unknown CA
        self.expect("WinHTTP: test CA not trusted yet (Mozilla roots only)", "tlsget https://%s:%d/hello" % (H, p["https"]), "RESULT tlsget",
                    ["FAIL", "error=12175", "secure=0x00000008"])
        self.check("trust anchors: 117 from C:\\PORTALS\\SYSTEM\\certs.pem" in log() or "from C:\\PORTALS\\SYSTEM\\certs.pem" in log(),
                   "crypt32 loaded Mozilla's roots from certs.pem",
                   [l for l in log().splitlines() if "trust anchors" in l][-1:][0] if "trust anchors" in log() else "no log line")
        self.expect("certutil -addstore root (registry Root store)", "certutil -addstore root C:\\PORTALS\\APPS\\TESTROOT.PEM",
                    "CertUtil: -addstore", ["completed successfully (3)"])
        # 2. WinHTTP
        self.expect("WinHTTP GET over TLS (RSA chain, SNI, name)", "tlsget https://%s:%d/hello" % (H, p["https"]), "RESULT tlsget",
                    ["OK", "status=200", "bytes=35", "match=1", "issuer=Portals_Test_Intermediate_RSA"])
        out = self.expect("WinHTTP 1 MB over TLS, CRC checked", "tlsget https://%s:%d/big?n=1000000" % (H, p["https"]), "RESULT tlsget",
                          ["OK", "bytes=1000000", "match=1"])
        self.expect("WinHTTP gzip + chunked decoded", "tlsget -gzip https://%s:%d/gzip-chunked?n=300000" % (H, p["https"]), "RESULT tlsget",
                    ["OK", "bytes=300000", "match=1", "encoding=gzip"])
        self.expect("WinHTTP deflate over plain HTTP", "tlsget -gzip http://%s:%d/deflate?n=100000" % (H, p["http"]), "RESULT tlsget",
                    ["OK", "bytes=100000", "match=1", "encoding=deflate"])
        self.expect("WinHTTP redirects (301/307/301, relative)", "tlsget https://%s:%d/redirect3" % (H, p["https"]), "RESULT tlsget",
                    ["OK", "status=200", "bytes=35", "/hello"])
        self.expect("WinHTTP redirect policy NEVER: the 302 itself", "tlsget -noredirect https://%s:%d/redirect?to=/hello" % (H, p["https"]), "RESULT tlsget",
                    ["OK", "status=302"])
        self.expect("WinHTTP async mode (callbacks), ECDSA server", "tlsget -async https://%s:%d/big?n=200000" % (H, p["ecdsa"]), "RESULT tlsget",
                    ["OK", "bytes=200000", "match=1", "mode=async", "Intermediate_EC"])
        self.expect("WinHTTP POST 100000 bytes (SendRequest + WriteData)", "tlsget -post 100000 https://%s:%d/post" % (H, p["https"]), "RESULT tlsget",
                    ["OK", "bytes=100000", "match=1"])
        self.expect("WinHTTP async POST", "tlsget -async -post 30000 https://%s:%d/post" % (H, p["https"]), "RESULT tlsget",
                    ["OK", "bytes=30000", "match=1"])
        self.expect("WinHTTP: expired certificate refused (CERT_DATE_INVALID)", "tlsget https://%s:%d/hello" % (H, p["expired"]), "RESULT tlsget",
                    ["FAIL", "error=12175", "secure=0x00000020"])
        self.expect("WinHTTP: expired accepted with SECURITY_FLAG_IGNORE_*", "tlsget -ignore https://%s:%d/hello" % (H, p["expired"]), "RESULT tlsget",
                    ["OK", "status=200"])
        self.expect("WinHTTP: wrong host name refused (CERT_CN_INVALID)", "tlsget https://wrong.example:%d/hello" % p["https"], "RESULT tlsget",
                    ["FAIL", "error=12175", "secure=0x00000010"])
        self.expect("WinHTTP: wildcard certificate *.wild.example", "tlsget https://www.wild.example:%d/hello" % p["wild"], "RESULT tlsget",
                    ["OK", "status=200"])
        self.expect("WinHTTP: unknown name (NXDOMAIN)", "tlsget https://no-such-host.invalid/", "RESULT tlsget", ["FAIL", "error=12007"])
        # 3. WinINet, urlmon
        self.expect("WinINet InternetOpenUrl, HTTP_DECODING gzip", "inetget -decode https://%s:%d/gzip?n=200000" % (H, p["https"]), "RESULT inetget",
                    ["OK", "status=200", "bytes=200000", "match=1"])
        self.expect("WinINet HttpOpenRequest POST over TLS", "inetget -post 50000 https://%s:%d/post" % (H, p["https"]), "RESULT inetget",
                    ["OK", "bytes=50000", "match=1"])
        self.expect("WinINet: expired certificate (ERROR_INTERNET_SEC_CERT_DATE_INVALID)", "inetget https://%s:%d/hello" % (H, p["expired"]), "RESULT inetget",
                    ["FAIL", "error=12037"])
        want = crc(webserver.text_body(150000))
        self.expect("urlmon URLDownloadToFileW (HTTPS, gzip, progress callback)", "urldl https://%s:%d/gzip?n=150000 C:\\DL.TXT %s" % (H, p["https"], want),
                    "RESULT urldl", ["OK", "bytes=150000", "crc=" + want, "started=1", "stopped=1"])
        # 4. Schannel
        h12 = crc(self.hello)
        self.expect("Schannel vs openssl s_server TLS 1.2 ECDSA", "schan %s %d /hello.txt -tls12" % (H, p["o12"]), "RESULT schan",
                    ["OK", "proto=TLS1.2", "ECDHE_ECDSA", "crc=" + h12, "close_notify="])
        self.expect("Schannel vs openssl s_server TLS 1.3 RSA, manual validation", "schan %s %d /hello.txt -tls13 -manual" % (H, p["o13"]), "RESULT schan",
                    ["OK", "proto=TLS1.3", "crc=" + h12])
        self.expect("Schannel vs Python ssl (TLS 1.3), ALPN offered, 100 KB", "schan %s %d /big?n=100000 -alpn" % (H, p["https"]), "RESULT schan",
                    ["OK", "proto=TLS1.3", "body=100000", "crc=" + crc(webserver.bin_body(100000)), "alpn=http/1.1"])
        self.expect("Schannel: wrong name -> SEC_E_WRONG_PRINCIPAL", "schan wrong.example %d /hello.txt" % p["o12"], "RESULT schan",
                    ["FAIL", "status=0x80090322"])
        self.expect("Schannel manual: expired -> CERT_E_EXPIRED from the policy", "schan %s %d /hello -manual" % (H, p["expired"]), "RESULT schan",
                    ["FAIL", "status=0x800b0101"])
        # 5. CNG
        self.expect("bcrypt (CNG): SHA, HMAC, AES-GCM/CBC, ECDH, ECDSA, PBKDF2, RNG", "cngtest", "RESULT cngtest", ["OK", "failed=0"], timeout=300)
        # 6. HTTP/2, proxies, revocation, client certificates, private keys, a Schannel server
        self.expect("crypt32: eight threads build the same chain", "certmt 60 C:\\PORTALS\\APPS\\leaf-rsa.pem C:\\PORTALS\\APPS\\int-rsa.pem", "RESULT certmt", ["OK", "bad=0"], timeout=600)
        if self.node:
            mark = len(self.ser.text())
            out = self.expect("HTTP/2, proxies, revocation, client certificates, PFX and keys, Schannel server",
                              "webtest %s %s" % (H, " ".join(str(p[k]) for k in ("http", "h2", "h2c", "proxy", "rocsp", "rcrl", "rgood"))), "RESULT webtest", ["OK", "failed=0"], timeout=900)
            t = self.ser.text()[mark:]
            for l in t.splitlines():
                if "FAILED" in l:
                    print("    " + l.strip())
            self.check("CONNECT" in open(os.path.join(self.a.work, "proxy.log")).read(), "the proxy saw a CONNECT")
            self.check(t.count(", resumed") >= 4, "Schannel sessions resumed (TLS 1.2 and 1.3)", "%d" % t.count(", resumed"))
        else:
            print("SKIP tls webtest: no node for the HTTP/2 server")
        # 7. firewall
        self.firewall()

    def poke(self, timeout=12):
        """connect to the guest's port 5555 through slirp's hostfwd; the reply or None"""
        try:
            s = socket.create_connection(("127.0.0.1", self.p["fw"]), timeout=timeout)
            s.sendall(b"ping-from-host\n")
            s.settimeout(timeout)
            d = s.recv(100)
            s.close()
            return d or None
        except OSError:
            return None

    def firewall(self):
        mark = len(self.ser.text())
        self.ser.send("start fwtest 5555 25\r")
        if self.ser.wait_for("fwtest: listening on port 5555", 60, mark) < 0:
            self.check(False, "firewall: fwtest started")
            return
        time.sleep(1)
        r = self.poke()
        p = self.ser.wait_for("RESULT fwtest", 60, mark)
        line = self.ser.text()[p:].split("\n")[0].strip() if p >= 0 else "no result"
        t = self.ser.text()[mark:]
        self.check(r is None and line.startswith("timeout"), "firewall: unsolicited inbound connection dropped (no rule)",
                   "host got %r, guest: %s" % (r, line))
        self.check("fwtest.exe listens on TCP port 5555: no rule allows inbound connections" in t, "firewall: log tells the listener has no rule")
        self.check("blocked inbound TCP 10.0.2.2:" in t and "-> port 5555 (fwtest.exe)" in t, "firewall: blocked SYN logged",
                   [l for l in t.splitlines() if "blocked inbound" in l][:1][0] if "blocked inbound" in t else "")
        self.ser.wait_for("[portals] fwtest.exe exited", 30, mark)
        self.expect("firewall add (registry + kernel)", "firewall add fwtest allow tcp 5555 fwtest.exe", "firewall: rule", ["fwtest added"])
        mark = len(self.ser.text())
        self.ser.send("start fwtest 5555 40\r")
        self.ser.wait_for("fwtest: listening on port 5555", 60, mark)
        time.sleep(1)
        r = self.poke(20)
        p = self.ser.wait_for("RESULT fwtest", 60, mark)
        line = self.ser.text()[p:].split("\n")[0].strip() if p >= 0 else "no result"
        self.check(r is not None and r.startswith(b"pong ping-from-host") and line.startswith("accepted"), "firewall: allowed after the rule",
                   "host got %r, guest: %s" % (r, line))
        self.ser.wait_for("[portals] fwtest.exe exited", 30, mark)
        out, _ = self.cmd("firewall", "Inbound rules", 60)
        t = self.ser.text()
        self.check(out is not None and "fwtest" in t.split("Inbound rules")[-1].split("Defaults")[0], "firewall show: the rule is listed")
        self.expect("firewall delete", "firewall delete fwtest", "firewall: rule", ["deleted"])

    def stop(self):
        for pr in self.procs:
            if pr.poll() is None:
                pr.send_signal(signal.SIGTERM)
                try:
                    pr.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pr.kill()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(CORE, "out"))
    ap.add_argument("--work", default="/tmp/tls-test")
    ap.add_argument("--code", default="/usr/share/OVMF/OVMF_CODE_4M.fd")
    ap.add_argument("--vars", default="/usr/share/OVMF/OVMF_VARS_4M.fd")
    ap.add_argument("--cpu", default="", help="QEMU -cpu without KVM (e.g. max: AES-NI emulated)")
    a = ap.parse_args()
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    r = Run(a)
    t0 = time.time()
    try:
        r.build()
        r.servers()
        r.run()
    finally:
        r.stop()
    ok = all(r.results) and r.results
    print("== tls (QEMU): %d checks, %d failed, %.0f s; serial log %s/serial.log" % (len(r.results), r.results.count(False), time.time() - t0, a.work))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
