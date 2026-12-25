#!/usr/bin/env python3
"""proxy.py PORT READYFILE - an HTTP proxy for the tests: CONNECT and whole URLs, Basic auth portals:secret (407 without). Every
name goes to 127.0.0.1. What it was asked goes to stdout."""
import base64, select, socket, sys, threading
from urllib.parse import urlsplit
WANT = 'Basic ' + base64.b64encode(b'portals:secret').decode()
def pump(a, b):
    while True:
        for s in select.select([a, b], [], [], 60)[0] or [None]:
            if s is None: return
            d = s.recv(65536)
            if not d: return
            (b if s is a else a).sendall(d)
def serve(c):
    try:
        while True:
            h = b''
            while b'\r\n\r\n' not in h:
                d = c.recv(65536)
                if not d: return
                h += d
            head, rest = h.split(b'\r\n\r\n', 1)
            lines = head.decode('latin1').split('\r\n'); m, u, _ = lines[0].split(' ')
            f = {l.split(':', 1)[0].lower(): l.split(':', 1)[1].strip() for l in lines[1:]}
            ok = f.get('proxy-authorization') == WANT
            print(m, u, 'ok' if ok else 407, flush=True)
            if not ok:
                b = b'who are you?\n'; c.sendall(b'HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Basic realm="test"\r\nContent-Length: %d\r\nConnection: close\r\n\r\n' % len(b) + b); return
            if m == 'CONNECT':
                s = socket.create_connection(('127.0.0.1', int(u.rsplit(':', 1)[1]))); c.sendall(b'HTTP/1.1 200 Connection established\r\nX-Proxy: test\r\n\r\n'); return pump(c, s)
            t = urlsplit(u); s = socket.create_connection(('127.0.0.1', t.port or 80))
            s.sendall((' '.join([m, (t.path or '/') + ('?' + t.query if t.query else ''), 'HTTP/1.1']) + '\r\n' + '\r\n'.join(l for l in lines[1:] if not l.lower().startswith('proxy-')) + '\r\nX-Via: proxy\r\n\r\n').encode('latin1') + rest)
            return pump(c, s)
    except OSError: pass
    finally: c.close()
l = socket.socket(); l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); l.bind(('127.0.0.1', int(sys.argv[1]))); l.listen(50); open(sys.argv[2], 'w').write('x')
while True: threading.Thread(target=serve, args=(l.accept()[0],), daemon=True).start()
