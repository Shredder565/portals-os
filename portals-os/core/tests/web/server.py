#!/usr/bin/env python3
"""server.py - the web site for browser-test.py (standard library only).

  server.py --certdir DIR --https PORT --http PORT --expired PORT --dns PORT --log FILE --ready FILE

HTTPS (a certificate the guest trusts), the same with an expired one, plain
HTTP, and DNS: plain.example -> 10.0.2.100 (QEMU's guestfwd leads port 80 there
to --http; nothing listens on 443), any other *.example -> 10.0.2.2, the rest: no such name.
Every request is written to the log: method, scheme, path, cookies, headers of interest.
"""
import argparse, gzip, http.server, io, json, os, socket, ssl, struct, threading, zlib
from urllib.parse import parse_qs, urlparse


def png(w, h, rgb):
    raw = (b"\0" + bytes(rgb) * w) * h
    ch = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    return b"\x89PNG\r\n\x1a\n" + ch(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + ch(b"IDAT", zlib.compress(raw)) + ch(b"IEND", b"")


CSS = """body { margin: 0; background: #ffffff; font: 16px/20px sans-serif }
.row { display: flex; height: 60px } .row div { flex: 1 }
#a { background: #2040c0 } #b { background: #c02040 }
#made { height: 40px; background: #20a040 } #pic { display: block; width: 100px; height: 50px }
@media (min-width: 5000px) { #a { background: #000 } }
"""
ONE = """<!doctype html><html><head><meta charset="utf-8"><title>loading</title><link rel="stylesheet" href="/style.css"></head><body>
<div class="row"><div id="a"></div><div id="b"></div></div><img id="pic" src="/pic.png">
<script src="/app.js"></script><script src="https://www.google-analytics.com/analytics.js"></script>
<p style="margin:0"><a id="two" href="/two">second page</a></p>
<p style="margin:0;font-family:monospace" id="copy">copythistext and needle one</p>
<form action="/echo" method="post"><input name="q" id="q" value=""><button>Send</button></form>
<div style="height:2500px"></div><p>needle two</p><div style="height:60px;background:#e0a010"></div></body></html>"""
JS = """const m = document.createElement('div'); m.id = 'made'; document.body.insertBefore(m, document.currentScript);
fetch('/data.json').then(r => r.json()).then(j => { document.title = 'Page one ' + j.n; });
"""


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    log = None
    lock = threading.Lock()

    def log_message(self, *a):
        pass

    def answer(self, body, ctype="text/html; charset=utf-8", status=200, extra=()):
        body = body.encode() if isinstance(body, str) else body
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        for k, v in extra:
            self.send_header(k, v)
        if "gzip" in self.headers.get("Accept-Encoding", "") and len(body) > 200 and not ctype.startswith("image"):
            body = gzip.compress(body)
            self.send_header("Content-Encoding", "gzip")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def handle_any(self, data=b""):
        u = urlparse(self.path)
        q = parse_qs(u.query)
        with Handler.lock:
            Handler.log.write("%s %s %s cookie=[%s] gpc=%s referer=%s\n" % (self.command, self.server.scheme, self.path, self.headers.get("Cookie", ""), self.headers.get("Sec-GPC", ""), self.headers.get("Referer", "")))
            Handler.log.flush()
        page = lambda title, body="": self.answer("<!doctype html><meta charset=utf-8><title>%s</title><body style='margin:0'>%s" % (title, body))
        if u.path == "/": self.answer(ONE)
        elif u.path == "/style.css": self.answer(CSS, "text/css")
        elif u.path == "/app.js": self.answer(JS, "text/javascript")
        elif u.path == "/data.json": self.answer(json.dumps({"n": 42}), "application/json")
        elif u.path == "/pic.png": self.answer(png(20, 10, (0x90, 0x10, 0xD0)), "image/png")
        elif u.path == "/two": page("Page two", "<div style='height:100px;background:#107080'></div><a href='/'>back</a>")
        elif u.path == "/echo": f = parse_qs(data.decode()); page("Echo " + f.get("q", ["-"])[0] + " " + self.command)
        elif u.path == "/set": self.answer("", status=302, extra=[("Location", "/show"), ("Set-Cookie", "taste=pumpkin; Path=/; HttpOnly"), ("Set-Cookie", "old=1; Max-Age=0")])
        elif u.path == "/show": page("Cookie " + self.headers.get("Cookie", "none"), "<script>document.title += ' js[' + document.cookie + ']'</script>")
        elif u.path == "/ui": page("Controls", """<select id=s autofocus onchange="document.title = 'picked ' + s.value"><option>one<option>two<option>three</select><button onclick="alert('hey'); document.title = 'alerted'">Say</button>
<script>onresize = () => { document.title = 'width ' + innerWidth; }</script>""")
        elif u.path == "/hang": page("Hang", "<script>while (true) { }</script><script>document.title = 'Hang survived'</script>")
        elif u.path == "/file.zip": self.answer(b"PK\3\4 not really", "application/zip")
        elif u.path == "/plain": page("Plain http", "<div style='height:100px;background:#804010'></div>")
        else: page("Nothing here") if u.path != "/none" else self.answer("no", status=404)

    def do_GET(self):
        self.handle_any()

    def do_POST(self):
        self.handle_any(self.rfile.read(int(self.headers.get("Content-Length", 0))))


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    scheme = "http"

    def handle_error(self, request, client_address):
        pass


def dns(sock):
    while True:
        try:
            d, peer = sock.recvfrom(1500)
            i, labels = 12, []
            while d[i]:
                labels.append(d[i + 1:i + 1 + d[i]].decode("latin1"))
                i += 1 + d[i]
            name, qt = ".".join(labels).lower(), struct.unpack(">H", d[i + 1:i + 3])[0]
            q = d[12:i + 5]
            known = name.endswith(".example")
            ans = b""
            if known and qt == 1:
                ans = b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + socket.inet_aton("10.0.2.100" if name == "plain.example" else "10.0.2.2")
            sock.sendto(d[:2] + struct.pack(">HHHHH", 0x8180 if known else 0x8183, 1, 1 if ans else 0, 0, 0) + q + ans, peer)
        except (OSError, IndexError, struct.error):
            pass


ap = argparse.ArgumentParser()
ap.add_argument("--certdir")
for k in ("--https", "--http", "--expired", "--dns"):
    ap.add_argument(k, type=int)
ap.add_argument("--log")
ap.add_argument("--ready")
a = ap.parse_args()
Handler.log = open(a.log, "w")
for port, cert in ((a.https, "leaf-rsa"), (a.expired, "expired"), (a.http, None)):
    s = Server(("127.0.0.1", port), Handler)
    if cert:
        c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        chain = os.path.join(a.certdir, cert + "-chain.pem")
        both = os.path.join(a.certdir, cert + "-web.pem")
        open(both, "w").write(open(os.path.join(a.certdir, cert + ".pem")).read() + (open(chain).read() if os.path.exists(chain) else ""))
        c.load_cert_chain(both, os.path.join(a.certdir, cert + ".key"))
        s.socket = c.wrap_socket(s.socket, server_side=True, do_handshake_on_connect=False)
        s.scheme = "https"
    threading.Thread(target=s.serve_forever, daemon=True).start()
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
u.bind(("127.0.0.1", a.dns))
open(a.ready, "w").write("ok")
dns(u)
