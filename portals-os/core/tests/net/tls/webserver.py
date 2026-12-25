#!/usr/bin/env python3
"""webserver.py - HTTP + HTTPS test server for the Portals WinHTTP / WinINet /
urlmon / Schannel tests (standard library only).

  webserver.py --certdir DIR [--https PORT] [--http PORT] [--dns PORT --dns-ip A.B.C.D]
               [--cert leaf-rsa] [--extra-https PORT:CERTNAME ...] [--ready FILE]

Routes (every body is deterministic; X-Body-CRC32 carries the CRC-32 of the
decoded body):
  /hello            "hello from portals-tls test server\\n"
  /big?n=N          N pseudo-random bytes (Content-Length)
  /chunked?n=N      the same, Transfer-Encoding: chunked (odd chunk sizes)
  /gzip?n=N         text, Content-Encoding: gzip, Content-Length
  /gzip-chunked?n=N text, gzip + chunked
  /deflate?n=N      text, Content-Encoding: deflate (zlib format)
  /rawdeflate?n=N   text, Content-Encoding: deflate (raw DEFLATE, as some servers do)
  /redirect?to=P    302 to P (relative); /redirect3 -> /redirect2 -> /redirect1 -> /hello
  /post             echoes the request body (POST), X-Method header
  /headers          the request headers as the body
  /status/NNN       that status, small body
The DNS server answers A queries for *.example names with --dns-ip.
"""
import argparse, gzip, http.server, os, random, socket, ssl, struct, sys, threading, zlib
from urllib.parse import urlparse, parse_qs

HELLO = b"hello from portals-tls test server\n"


def text_body(n):
    words = b"portals tls winhttp wininet schannel gzip deflate chunked lorem ipsum dolor sit amet ".split()
    r = random.Random(n)
    out = bytearray()
    while len(out) < n:
        out += r.choice(words) + (b"\n" if r.random() < 0.1 else b" ")
    return bytes(out[:n])


def bin_body(n):
    return random.Random(n * 7 + 1).randbytes(n)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "PortalsTest/1.0"

    def log_message(self, fmt, *args):
        if os.environ.get("WEB_VERBOSE"):
            sys.stderr.write("web: " + fmt % args + "\n")

    def send_body(self, body, status=200, ctype="application/octet-stream", encoding=None, chunked=False, crc_of=None, extra=()):
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("X-Body-CRC32", "%08x" % zlib.crc32(crc_of if crc_of is not None else body))
        self.send_header("X-Conn", str(self.client_address[1]))      # the same number: the same connection
        self.send_header("X-Body-Length", str(len(crc_of if crc_of is not None else body)))
        if encoding:
            self.send_header("Content-Encoding", encoding)
        for k, v in extra:
            self.send_header(k, v)
        if chunked:
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            if self.command != "HEAD":
                i, sizes = 0, [1, 7, 100, 4096, 333, 16000, 2]
                k = 0
                while i < len(body):
                    n = sizes[k % len(sizes)]
                    k += 1
                    part = body[i:i + n]
                    i += n
                    self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
                self.wfile.write(b"0\r\nX-Trailer: done\r\n\r\n")
        else:
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(body)

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        u = urlparse(self.path)
        q = parse_qs(u.query)
        n = int(q.get("n", ["100000"])[0])
        p = u.path
        if p == "/hello":
            return self.send_body(HELLO, ctype="text/plain")
        if p == "/big":
            return self.send_body(bin_body(n))
        if p == "/chunked":
            return self.send_body(bin_body(n), chunked=True)
        if p in ("/gzip", "/gzip-chunked"):
            t = text_body(n)
            if "gzip" not in self.headers.get("Accept-Encoding", ""):
                return self.send_body(t, ctype="text/plain", chunked=p.endswith("chunked"))
            return self.send_body(gzip.compress(t, 6), ctype="text/plain", encoding="gzip", chunked=p.endswith("chunked"), crc_of=t)
        if p in ("/deflate", "/rawdeflate"):
            t = text_body(n)
            if "deflate" not in self.headers.get("Accept-Encoding", ""):
                return self.send_body(t, ctype="text/plain")
            if p == "/deflate":
                z = zlib.compress(t, 9)
            else:
                c = zlib.compressobj(9, zlib.DEFLATED, -15)
                z = c.compress(t) + c.flush()
            return self.send_body(z, ctype="text/plain", encoding="deflate", crc_of=t)
        if p == "/redirect":
            to = q.get("to", ["/hello"])[0]
            return self.send_body(b"moved\n", status=302, ctype="text/plain", extra=(("Location", to),))
        if p.startswith("/redirect") and p[9:].isdigit():
            k = int(p[9:])
            to = "/hello" if k <= 1 else "redirect%d" % (k - 1)       # relative Location
            return self.send_body(b"moved\n", status=301 if k % 2 else 307, ctype="text/plain", extra=(("Location", to),))
        if p == "/close":                                             # answers, and ends the connection without a word
            self.close_connection = True
            return self.send_body(HELLO, ctype="text/plain")
        if p == "/hangup":                                            # the connection ends as soon as the next request comes
            self.server.hang.add(self.client_address)
            return self.send_body(HELLO, ctype="text/plain")
        if p.startswith("/crl/") or p.startswith("/ocsp/"):
            self.server.asked.append(p)
            f = os.path.join(CERTDIR, os.path.basename(p) + "." + p.split("/")[1])
            return self.send_body(open(f, "rb").read()) if os.path.exists(f) and self.command == ("POST" if p[1] == "o" else "GET") else self.send_body(b"", status=404)
        if p == "/asked":
            return self.send_body("\n".join(self.server.asked).encode())
        if p == "/headers":
            return self.send_body(str(self.headers).encode(), ctype="text/plain")
        if p.startswith("/status/"):
            return self.send_body(b"status page\n", status=int(p[8:]), ctype="text/plain")
        self.send_body(b"not found\n", status=404, ctype="text/plain")

    def parse_request(self):
        if self.client_address in self.server.hang:
            self.close_connection = True
            return False
        return super().parse_request()

    def do_POST(self):
        if self.path.startswith("/ocsp/"):
            self.rfile.read(int(self.headers.get("Content-Length", "0")))
            return self.do_GET()
        n = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(n)
        self.send_body(body, ctype="application/octet-stream", extra=(("X-Method", self.command),))

    do_PUT = do_POST


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 64

    def __init__(self, *a):
        self.hang, self.asked = set(), []
        super().__init__(*a)


def dns_server(port, ip):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", port))
    addr = socket.inet_aton(ip)
    while True:
        q, a = s.recvfrom(512)
        if len(q) < 12:
            continue
        i, labels = 12, []
        while i < len(q) and q[i]:
            labels.append(q[i + 1:i + 1 + q[i]].decode("ascii", "replace"))
            i += 1 + q[i]
        qend = i + 5
        qtype = struct.unpack(">H", q[i + 1:i + 3])[0]
        name = ".".join(labels).lower()
        ok = name.endswith(".example")
        data = addr if ok and qtype == 1 else None
        hdr = q[:2] + struct.pack(">HHHHH", 0x8180 if ok else 0x8183, 1, 1 if data else 0, 0, 0)
        ans = (b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + data) if data else b""
        s.sendto(hdr + q[12:qend] + ans, a)


def serve_https(port, certdir, cert):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(os.path.join(certdir, cert + "-chain.pem") if os.path.exists(os.path.join(certdir, cert + "-chain.pem"))
                        else os.path.join(certdir, cert + ".pem"), os.path.join(certdir, cert + ".key"))
    ctx.set_alpn_protocols(["http/1.1"])
    srv = Server(("127.0.0.1", port), Handler)
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--certdir", required=True)
    ap.add_argument("--https", type=int, default=0)
    ap.add_argument("--http", type=int, default=0)
    ap.add_argument("--cert", default="leaf-rsa")
    ap.add_argument("--extra-https", action="append", default=[], help="PORT:CERTNAME (another HTTPS server)")
    ap.add_argument("--dns", type=int, default=0)
    ap.add_argument("--dns-ip", default="127.0.0.1")
    ap.add_argument("--ready", default="")
    a = ap.parse_args()
    global CERTDIR
    CERTDIR = a.certdir
    if a.https:
        serve_https(a.https, a.certdir, a.cert)
    for e in a.extra_https:
        port, name = e.split(":")
        serve_https(int(port), a.certdir, name)
    if a.http:
        srv = Server(("127.0.0.1", a.http), Handler)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
    if a.dns:
        threading.Thread(target=dns_server, args=(a.dns, a.dns_ip), daemon=True).start()
    if a.ready:
        open(a.ready, "w").write("ready\n")
    threading.Event().wait()


if __name__ == "__main__":
    main()
