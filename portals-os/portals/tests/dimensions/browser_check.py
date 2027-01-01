"""Offscreen end-to-end check of Dimensions with real QtWebEngine and local
servers only (no internet): run by test_browser.py in a subprocess.

    python3 browser_check.py main|private RESULT.json

Host names are mapped to local servers with Chromium's --host-resolver-rules
(everything else fails to resolve); HTTPS uses a throw-away self-signed
certificate (openssl) and --ignore-certificate-errors.
"""
import hashlib
import http.server
import json
import os
import shutil
import socketserver
import ssl
import subprocess
import sys
import tempfile
import threading
import time

MODE = sys.argv[1] if len(sys.argv) > 1 else "main"
OUT = sys.argv[2] if len(sys.argv) > 2 else None
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
SCREENS = os.path.join(HERE, "screens")
os.makedirs(SCREENS, exist_ok=True)
sys.path.insert(0, os.path.join(ROOT, "lib"))

TMP = tempfile.mkdtemp(prefix="dimensions-check-")
HOME = os.path.join(TMP, "home")
os.makedirs(HOME)
os.environ.update({"HOME": HOME, "XDG_DATA_HOME": os.path.join(HOME, ".local", "share"),
                   "XDG_CACHE_HOME": os.path.join(HOME, ".cache"),
                   "XDG_CONFIG_HOME": os.path.join(HOME, ".config")})
os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

RESULTS = {}
VIDEO_ID = "abcdefghijk"


def check(name, ok, detail=""):
    RESULTS[name] = {"ok": bool(ok), "detail": str(detail)[:600]}
    print(("PASS " if ok else "FAIL ") + name + (f": {detail}" if detail else ""), flush=True)


def finish():
    if OUT:
        with open(OUT, "w") as f:
            json.dump(RESULTS, f, indent=1)


# ------------------------------------------------------------------ servers ---

LOG = []
LOG_LOCK = threading.Lock()
PNG = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010806000000"
                    "1f15c4890000000d4944415478da63f8cfc0f01f0005000201a2b5e19b0000000049454e44ae426082")

PAGES = {
    ("site-a.test", "/"): ("""<!doctype html><html><head><title>Site A</title>
<style>body{font:15px sans-serif;margin:24px;background:#fff;color:#222}</style></head><body>
<h1>Site A</h1><p id=gpc></p><p>An article with an ad and a tracker on it.</p>
<img src="https://ads.blocked.test/ad.png" width=10 height=10>
<script src="https://site-b.test/tracker.js"></script>
<iframe src="https://site-b.test/frame" width=300 height=60></iframe>
<yt-live-chat-paid-message-renderer id=pm>paid</yt-live-chat-paid-message-renderer>
<script>document.getElementById('gpc').textContent='navigator.globalPrivacyControl = '+navigator.globalPrivacyControl;
localStorage.setItem('k','v');</script></body></html>""", [("Set-Cookie", "fp=1; SameSite=Lax; Secure; Path=/")]),
    ("site-a.test", "/popup"): ("""<!doctype html><title>Popups</title>
<button id=b style="position:fixed;left:0;top:0;width:100%;height:100%;font-size:20px"
 onclick="window.open('/opened-click')">Open a window</button>
<script>addEventListener('load',()=>{window.open('/opened-auto');document.title='Popups loaded'})</script>""", []),
    ("site-b.test", "/frame"): ("<!doctype html><title>B frame</title><p>frame from site B</p>",
                                [("Set-Cookie", "tp=1; SameSite=None; Secure; Path=/")]),
    ("site-b.test", "/"): ("<!doctype html><title>Site B</title><h1>Site B</h1>", []),
    ("site-b.test", "/tracker.js"): ("window.trackerRan = 1;", [("Content-Type", "text/javascript")]),
    ("www.youtube.com", "/watch"): ("""<!doctype html><html><head><title>A video - YouTube</title>
<style>body{font:15px sans-serif;margin:24px;background:#fff;color:#222} video{background:#000}</style></head><body>
<div class="html5-video-player"><video id=v width=480 height=270></video></div>
<p>Live chat:</p>
<yt-live-chat-paid-message-renderer id=pm>A paid message</yt-live-chat-paid-message-renderer>
<iframe id=chat src="/live_chat?v=%s" width=400 height=80></iframe></body></html>""" % VIDEO_ID, []),
    ("www.youtube.com", "/live_chat"): ("""<!doctype html><title>chat</title>
<yt-live-chat-paid-sticker-renderer id=ps>sticker</yt-live-chat-paid-sticker-renderer><span id=ok>hello chat</span>""", []),
    ("site-a.test", "/links"): ('<!doctype html><title>Links</title><a id=x href="http://plain.test/setup.exe">Setup</a>', []),
    ("secure.test", "/"): ("<!doctype html><title>Secure</title><h1>Secure site</h1>", []),
    ("plain.test", "/"): ("<!doctype html><title>Plain</title><h1>Plain HTTP only</h1>", []),
    ("plain.test", "/other"): ("<!doctype html><title>Plain other</title>", []),
}


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        host = (self.headers.get("Host") or "").split(":")[0]
        path, _, _q = self.path.partition("?")
        with LOG_LOCK:
            LOG.append({"host": host, "path": self.path, "headers": dict(self.headers.items())})
        if path.startswith("/api/skipSegments/"):
            body = json.dumps([{"videoID": VIDEO_ID, "segments": [
                {"segment": [1.0, 5.0], "actionType": "skip", "category": "sponsor", "UUID": "x"}]}])
            return self.send(200, body.encode(), [("Content-Type", "application/json")])
        if host == "ads.blocked.test":
            return self.send(200, PNG, [("Content-Type", "image/png")])
        if host == "site-a.test" and path == "/file.bin":
            data = bytes(range(256)) * 800
            return self.send(200, data, [("Content-Type", "application/octet-stream"),
                                         ("Content-Disposition", 'attachment; filename="report.bin"')])
        if host == "plain.test" and path == "/setup.exe":
            return self.send(200, b"MZ" + bytes(5000), [("Content-Type", "application/octet-stream")])
        if host == "site-a.test" and path.startswith("/opened"):
            return self.send(200, b"<title>Opened</title>opened", [])
        page = PAGES.get((host, path))
        if page is None:
            return self.send(404, b"not found", [])
        body, headers = page
        self.send(200, body.encode(), headers)

    def send(self, code, body, headers):
        self.send_response(code)
        names = {h.lower() for h, _ in headers}
        if "content-type" not in names:
            self.send_header("Content-Type", "text/html; charset=utf-8")
        for h, v in headers:
            self.send_header(h, v)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def handle_error(self, request, client_address):
        pass          # TLS handshakes from the HTTPS-upgrade test fail on purpose


def start_servers():
    key, cert = os.path.join(TMP, "key.pem"), os.path.join(TMP, "cert.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key,
                    "-out", cert, "-days", "2", "-subj", "/CN=dimensions-test"],
                   check=True, capture_output=True)
    plain = Server(("127.0.0.1", 0), Handler)
    tls = Server(("127.0.0.1", 0), Handler)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    tls.socket = ctx.wrap_socket(tls.socket, server_side=True)
    for s in (plain, tls):
        threading.Thread(target=s.serve_forever, daemon=True).start()
    return plain, tls


def logged(host=None, path=None):
    with LOG_LOCK:
        return [e for e in LOG if (host is None or e["host"] == host)
                and (path is None or e["path"].split("?")[0] == path
                     or (path.endswith("/") and len(path) > 1 and e["path"].startswith(path)))]


# ----------------------------------------------------------------------- Qt ---

if not shutil.which("openssl"):
    check("openssl available", False, "openssl is needed for the local HTTPS server")
    finish()
    sys.exit(0)

PLAIN, TLS = start_servers()
P1, P2 = PLAIN.server_address[1], TLS.server_address[1]
RULES = ",".join([f"MAP {h} 127.0.0.1:{P2}" for h in
                  ("site-a.test", "site-b.test", "ads.blocked.test", "www.youtube.com", "secure.test")]
                 + [f"MAP plain.test 127.0.0.1:{P1}", "MAP * ~NOTFOUND"])
flags = os.environ.get("QTWEBENGINE_CHROMIUM_FLAGS", "--no-sandbox --disable-gpu").split()
for var in ("http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"):
    os.environ.pop(var, None)           # local servers only
for f in ("--ignore-certificate-errors", "--no-proxy-server"):
    if f not in flags:
        flags.append(f)
# (QtWebEngine ignores the program's own arguments when this variable is set;
# it splits it like a shell, so the rules with spaces go in quotes)
flags.append(f'"--host-resolver-rules={RULES}"')
os.environ["QTWEBENGINE_CHROMIUM_FLAGS"] = " ".join(flags)

from PySide6.QtCore import QCoreApplication, QPoint, Qt  # noqa: E402

QCoreApplication.setAttribute(Qt.ApplicationAttribute.AA_ShareOpenGLContexts)
from PySide6 import QtWebEngineWidgets  # noqa: E402,F401
from PySide6.QtGui import QColor, QPainter, QPalette  # noqa: E402
from PySide6.QtTest import QTest  # noqa: E402
from PySide6.QtWidgets import QApplication  # noqa: E402

app = QApplication(["dimensions-check"])
app.setApplicationName("Dimensions")

from portals.dimensions import app as dapp  # noqa: E402
from portals.dimensions import engine, filters, logic, window  # noqa: E402
from PySide6.QtWebEngineCore import QWebEnginePage  # noqa: E402

ASKED = []
window.ask_insecure = lambda parent, host, filename="": (ASKED.append((host, filename) if filename else host), True)[1]
window.ask_permission = lambda parent, host, what: False


def wait(cond, timeout=20.0):
    end = time.time() + timeout
    while time.time() < end:
        app.processEvents()
        try:
            if cond():
                return True
        except Exception:  # noqa: BLE001
            pass
        QTest.qWait(25)
    return False


def js(page, code, world=0, timeout=10):
    box = []
    page.runJavaScript(code, world, lambda r: box.append(r))
    wait(lambda: box, timeout)
    return box[0] if box else "<timeout>"


def loaded(tab, title):
    return wait(lambda: tab.page.title() == title and not tab.loading)


def load_wait(tab, url, title, host, path):
    """Load (also the page already shown) and wait for the server to see it."""
    n = len(logged(host, path))
    tab.load(url)
    return wait(lambda: len(logged(host, path)) > n) and wait(
        lambda: tab.page.title() == title and not tab.loading)


def grab(win, panel=None, name=None):
    img = win.grab().toImage()
    if panel is not None and panel.isVisible():
        p = QPainter(img)
        off = panel.mapToGlobal(QPoint(0, 0)) - win.mapToGlobal(QPoint(0, 0))
        p.drawImage(off, panel.grab().toImage())
        p.end()
    if name:
        img.save(os.path.join(SCREENS, name))
    return img


def make_browser():
    data = logic.data_dir()
    ldir = os.path.join(data, "lists")
    os.makedirs(ldir, exist_ok=True)
    with open(os.path.join(ldir, "easylist.txt"), "w") as f:
        f.write("[Adblock Plus 2.0]\n! test list\n||blocked.test^\n/tracker.js$script,third-party\n")

    def offline(url):
        raise OSError("tests never download")
    b = engine.Browser(data, download_dir=os.path.join(HOME, "Downloads"), fetcher=offline)
    wait(lambda: b.engine.count >= len(filters.BUILT_IN) + 2, 15)
    return b


engine.FETCH_REMAP["https://sponsor.ajay.app/"] = f"http://127.0.0.1:{P1}/"


def run_private():
    b = make_browser()
    before = set()
    for d, _dirs, files in os.walk(HOME):
        for n in files:
            before.add(os.path.relpath(os.path.join(d, n), HOME))
    win = window.open_window(b, ["https://site-a.test/"], private=True)
    win.resize(1100, 700)
    tab = win.current()
    check("private: page loads", loaded(tab, "Site A"), tab.page.title())
    check("private: off-the-record profile", win.profile.isOffTheRecord() and b._profile is None)
    js(tab.page, "localStorage.setItem('secret','1'); indexedDB.open('db',1); document.cookie='c=1;Secure'")
    added = []
    win.profile.cookieStore().cookieAdded.connect(lambda c: added.append(bytes(c.name()).decode()))
    tab.load("https://site-a.test/")
    loaded(tab, "Site A")
    wait(lambda: "fp" in added, 5)
    QTest.qWait(500)
    grab(win, name="private.png")
    # a second private window does not share the first one's cookies
    win2 = window.open_window(b, ["https://site-a.test/"], private=True)
    t2 = win2.current()
    loaded(t2, "Site A")
    first = [e for e in logged("site-a.test", "/")][-1]["headers"].get("Cookie", "")
    check("private: windows don't share cookies", "fp=1" not in first, first)
    win.close()
    win2.close()
    wait(lambda: not window.windows, 5)
    QTest.qWait(1500)
    app.processEvents()
    after = set()
    for d, _dirs, files in os.walk(HOME):
        for n in files:
            after.add(os.path.relpath(os.path.join(d, n), HOME))
    # NSS (~/.pki/nssdb) is Chromium's certificate store, created by any QtWebEngine program
    new = sorted(p for p in after - before if not p.startswith(".pki/"))
    nss = sorted(p for p in after - before if p.startswith(".pki/"))
    check("private: no files written", not new, f"new files: {new}; NSS store (not browsing data): {nss}")


def run_main():
    b = make_browser()
    check("filter lists built from the cache", b.engine.count == len(filters.BUILT_IN) + 2, b.engine.count)
    cookies = []
    win = window.open_window(b, ["https://site-a.test/"])
    win.profile.cookieStore().cookieAdded.connect(
        lambda c: cookies.append((bytes(c.name()).decode(), c.domain())))
    win.resize(1200, 760)
    win.activateWindow()
    tab = win.current()
    check("page loads", loaded(tab, "Site A"), tab.page.title())

    # --- blocking
    ok = wait(lambda: tab.blocked >= 2, 10)
    check("blocked requests counted", ok and tab.blocked == 2, (tab.blocked, tab.blocked_hosts))
    check("blocked requests never reach the server",
          not logged("ads.blocked.test") and not logged("site-b.test", "/tracker.js"),
          [e["path"] for e in LOG])
    check("shields button shows the count", win.shield_btn.text() == "2", win.shield_btn.text())
    check("frames load (not blocked)", bool(logged("site-b.test", "/frame")))

    # --- privacy headers and GPC
    reqs = logged("site-a.test", "/") + logged("site-b.test", "/frame")
    check("Sec-GPC and DNT on every request",
          reqs and all(e["headers"].get("Sec-GPC") == "1" and e["headers"].get("DNT") == "1" for e in reqs),
          [(e["path"], e["headers"].get("Sec-GPC"), e["headers"].get("DNT")) for e in reqs])
    check("navigator.globalPrivacyControl", js(tab.page, "navigator.globalPrivacyControl") is True)
    check("user agent without QtWebEngine", "QtWebEngine" not in logged("site-a.test", "/")[0]["headers"].get(
        "User-Agent", ""), logged("site-a.test", "/")[0]["headers"].get("User-Agent"))

    # --- cookies
    wait(lambda: any(n == "fp" for n, _d in cookies), 5)
    check("first-party cookie accepted", any(n == "fp" for n, _d in cookies), cookies)
    load_wait(tab, "https://site-a.test/", "Site A", "site-a.test", "/")
    sent = [e["headers"].get("Cookie", "") for e in logged("site-a.test", "/")]
    check("first-party cookie sent back", "fp=1" in sent[-1], sent)
    check("third-party cookie refused", not any(n == "tp" for n, _d in cookies), cookies)
    t2 = win.new_tab("https://site-b.test/")
    loaded(t2, "Site B")
    sent = logged("site-b.test", "/")[-1]["headers"].get("Cookie", "")
    check("third-party cookie not stored for a later visit", "tp=1" not in sent, sent)
    win.close_tab(t2)

    # --- Shields off for the site
    win.set_current_index(0)
    win.toggle_shields()
    loaded(tab, "Site A")
    ok = wait(lambda: logged("ads.blocked.test") and logged("site-b.test", "/tracker.js"), 10)
    check("shields off lets requests through", ok and tab.blocked == 0, (tab.blocked, [e["path"] for e in LOG][-6:]))
    with open(os.path.join(b.data_dir, "shields-off.txt")) as f:
        saved = f.read()
    check("shields-off.txt saved", saved == "site-a.test\n", repr(saved))
    check("shields button says off", win.shield_btn.text() == "Off", win.shield_btn.text())
    win.toggle_shields()
    loaded(tab, "Site A")
    check("shields back on", wait(lambda: tab.blocked == 2, 10), tab.blocked)

    # --- content scripts
    yt = win.new_tab(f"https://www.youtube.com/watch?v={VIDEO_ID}")
    check("youtube page loads", loaded(yt, "A video - YouTube"), yt.page.title())
    prefix = hashlib.sha256(VIDEO_ID.encode()).hexdigest()[:4]
    ok = wait(lambda: logged(None, f"/api/skipSegments/{prefix}"), 15)
    check("sponsor skipper asks the API (through the fetch bridge)",
          ok and yt.bridge is not None and any("sponsor.ajay.app" in c for c in yt.bridge.calls),
          (logged(None, "/api/"), yt.bridge and yt.bridge.calls))
    api = logged(None, "/api/skipSegments/")
    check("only a 4-character hash prefix is sent", api and api[0]["path"].startswith(
        f"/api/skipSegments/{prefix}?categories=") and VIDEO_ID not in api[0]["path"],
        api and api[0]["path"])
    check("bridge requests carry no cookies", api and "Cookie" not in api[0]["headers"])
    jump = ("(function(){var v=document.getElementById('v');if(v.currentTime<4.9){v.currentTime=2;"
            "v.dispatchEvent(new Event('timeupdate'));}return v.currentTime})()")
    ok = wait(lambda: js(yt.page, jump) == 5, 15)
    toast = js(yt.page, "[...document.documentElement.children].some(e=>e.textContent==='Skipped sponsor')")
    check("sponsor segment skipped", ok and toast is True, (js(yt.page, jump), toast))
    check("content-script globals stay out of the page", js(yt.page, "typeof CATEGORIES") == "undefined")
    display = js(yt.page, "getComputedStyle(document.getElementById('pm')).display")
    check("Super Chat hidden (css, document_start)", display == "none", display)
    sub = json.loads(js(yt.page, "(function(){var d=document.getElementById('chat').contentDocument;"
                                 "return JSON.stringify([getComputedStyle(d.getElementById('ps')).display,"
                                 "getComputedStyle(d.getElementById('ok')).display])})()"))
    check("Super Chat hidden in the chat frame (all_frames)", sub == ["none", "inline"], sub)
    win.set_current_index(0)
    other = js(tab.page, "getComputedStyle(document.getElementById('pm')).display")
    check("content scripts only on matching sites", other == "inline", other)
    win.set_current_index(win.tabs.index(yt))
    QTest.qWait(300)
    grab(win, name="youtube.png")

    # --- pop-ups
    pop = win.new_tab("https://site-a.test/popup")
    loaded(pop, "Popups loaded")
    n = len(win.tabs)
    QTest.qWait(800)
    check("pop-up without a click dropped", len(win.tabs) == n and pop.popups_blocked == 1
          and not logged("site-a.test", "/opened-auto"), (len(win.tabs), n, pop.popups_blocked))
    target = pop.view.focusProxy() or pop.view
    QTest.mouseClick(target, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier,
                     QPoint(target.width() // 2, target.height() // 2))
    ok = wait(lambda: len(win.tabs) == n + 1 and logged("site-a.test", "/opened-click"), 10)
    check("pop-up from a click opens a tab", ok, (len(win.tabs), n))
    if ok:
        newest = win.current()
        loaded(newest, "Opened")
        i = win.tabs.index(newest)
        QTest.mouseClick(win.tabbar, Qt.MouseButton.MiddleButton, Qt.KeyboardModifier.NoModifier,
                         win.tabbar.tabRect(i).center())
        check("middle-click closes a tab", newest not in win.tabs and len(win.tabs) == n)

    # --- HTTPS upgrade
    up = win.new_tab()
    win.go("secure.test")
    ok = wait(lambda: up.page.url().toString() == "https://secure.test/" and up.page.title() == "Secure")
    check("http upgraded to https", ok and not ASKED, (up.page.url().toString(), ASKED))
    up.load("http://plain.test/")
    ok = wait(lambda: ASKED == ["plain.test"] and up.page.title() == "Plain", 20)
    check("https failure asks, then loads http", ok and up.page.url().toString() == "http://plain.test/",
          (ASKED, up.page.url().toString(), up.page.title()))
    up.load("http://plain.test/other")
    ok = loaded(up, "Plain other")
    check("insecure choice remembered for this run", ok and ASKED == ["plain.test"]
          and "plain.test" in b.http_allowed, ASKED)
    check("address bar warns about http", "Not secure" in win.addr_icon.toolTip())

    # --- a Windows program from a server without HTTPS
    b.http_allowed.clear()
    ASKED.clear()
    up.load("https://site-a.test/links")
    loaded(up, "Links")
    js(up.page, "document.getElementById('x').click(); 1")
    exe = os.path.join(HOME, "Downloads", "setup.exe")
    ok = wait(lambda: b.downloads.items and b.downloads.items[0].isFinished(), 15)
    check("a file without HTTPS: asks, then downloads it", ok and ASKED == [("plain.test", "setup.exe")] and os.path.getsize(exe) == 5002, ASKED)
    check("... and the page with the link is still there", wait(lambda: up.page.title() == "Links" and not up.loading, 5)
          and not b.http_allowed, (up.page.url().toString(), up.page.title()))
    started = []
    window.core.install_file, keep = started.append, window.core.install_file
    window.ask_install = lambda parent, name: name == "setup.exe"
    panel = win.show_downloads()
    QTest.qWait(300)
    next(w for w in panel.findChildren(window.QPushButton) if w.text() == "Open").click()
    check("Open on a Windows program starts Portals' installer", started == [exe], started)
    window.core.install_file = keep
    panel.close()
    b.downloads.items.clear()

    # --- downloads
    dl_tab = win.new_tab("https://site-a.test/file.bin")
    ok = wait(lambda: b.downloads.items and b.downloads.items[0].isFinished(), 15)
    path = os.path.join(HOME, "Downloads", "report.bin")
    check("download saved to ~/Downloads", ok and os.path.getsize(path) == 256 * 800,
          os.listdir(os.path.join(HOME, "Downloads")) if os.path.isdir(os.path.join(HOME, "Downloads")) else "-")
    if dl_tab in win.tabs and dl_tab.page.url().isEmpty():
        win.close_tab(dl_tab)
    win.set_current_index(0)
    panel = win.show_downloads()
    QTest.qWait(300)
    rows = [w.text() for w in panel.findChildren(window.QLabel)]
    check("downloads list", "report.bin" in rows and any(r.startswith("Done") for r in rows), rows)
    grab(win, panel, "downloads.png")
    panel.close()

    # --- shortcuts
    # (the offscreen platform does not hand activation back after a pop-up
    # panel closed, which a real compositor does)
    win.activateWindow()
    QTest.qWait(100)
    win.current().view.setFocus()
    QTest.qWait(100)

    def key(k, mods=Qt.KeyboardModifier.ControlModifier):
        QTest.keyClick(win.windowHandle(), k, mods)   # through the window system, like a real key press
        QTest.qWait(50)
    n = len(win.tabs)
    key(Qt.Key.Key_T)
    ok_t = len(win.tabs) == n + 1 and QApplication.focusWidget() is win.address
    key(Qt.Key.Key_W)
    ok_w = len(win.tabs) == n
    win.set_current_index(0)
    win.current().view.setFocus()
    QTest.qWait(50)
    key(Qt.Key.Key_Tab)
    ok_tab = win.tabbar.currentIndex() == 1
    win.current().view.setFocus()
    QTest.qWait(50)
    key(Qt.Key.Key_L)
    ok_l = QApplication.focusWidget() is win.address
    check("Ctrl+T / Ctrl+W / Ctrl+Tab / Ctrl+L", ok_t and ok_w and ok_tab and ok_l,
          (ok_t, ok_w, ok_tab, ok_l, QApplication.focusWidget(), win.isActiveWindow()))

    # --- background tab memory
    bg = win.new_tab("https://secure.test/", background=True)
    loaded(bg, "Secure")
    bg.hidden_since = time.monotonic() - 3600
    win.trim_tabs()
    LS = QWebEnginePage.LifecycleState
    st = bg.page.lifecycleState()
    check("hidden tab frozen or discarded", st in (LS.Frozen, LS.Discarded),
          (st, bg.page.recommendedState()))
    win.set_current_index(win.tabs.index(bg))
    check("shown again: active", wait(lambda: bg.page.lifecycleState() == LS.Active, 5),
          bg.page.lifecycleState())

    # --- second start hands its address to the running browser
    name = dapp.server_name(b.data_dir)
    server = dapp.listen(b, name)
    n = len(win.tabs)
    sent = dapp.send_to_running(name, {"urls": ["https://secure.test/"], "private": False})
    ok = wait(lambda: len(win.tabs) == n + 1, 5)
    check("second start opens a tab in the running window", sent and ok, (sent, len(win.tabs), n))
    server.close()

    # --- codecs (information for the report)
    t = win.current()
    codecs = js(t.page, "(function(){var v=document.createElement('video'),a=document.createElement('audio');"
                        "return JSON.stringify({h264: v.canPlayType('video/mp4; codecs=\"avc1.42E01E\"'),"
                        "aac: a.canPlayType('audio/mp4; codecs=\"mp4a.40.2\"'),"
                        "mp3: a.canPlayType('audio/mpeg'),"
                        "vp9: v.canPlayType('video/webm; codecs=\"vp9\"'),"
                        "av1: v.canPlayType('video/mp4; codecs=\"av01.0.05M.08\"'),"
                        "opus: a.canPlayType('audio/ogg; codecs=\"opus\"'),"
                        "eme: typeof navigator.requestMediaKeySystemAccess})})()")
    check("codecs (info)", True, codecs)

    # --- screenshots: tabs + Shields panel (light), dark theme
    for t in list(win.tabs):
        if t.page.title() in ("Opened", "Plain other", "Secure") and len(win.tabs) > 4:
            win.close_tab(t)
    win.set_current_index(0)
    loaded(tab, "Site A")
    QTest.qWait(300)
    grab(win, name="tabs.png")
    panel = win.show_shields()
    QTest.qWait(200)
    texts = " ".join(w.text() for w in panel.findChildren(window.QLabel))
    check("shields panel shows count and hosts", "ads.blocked.test" in texts and ">2<" not in texts
          and "2" in texts, texts)
    grab(win, panel, "shields.png")
    panel.close()

    pal = QPalette()
    for role, c in ((QPalette.ColorRole.Window, "#2b1d14"), (QPalette.ColorRole.WindowText, "#f3e6d6"),
                    (QPalette.ColorRole.Base, "#22170f"), (QPalette.ColorRole.Text, "#f3e6d6"),
                    (QPalette.ColorRole.Button, "#3a281b"), (QPalette.ColorRole.ButtonText, "#f3e6d6"),
                    (QPalette.ColorRole.Highlight, "#f28c38"), (QPalette.ColorRole.HighlightedText, "#1e140c")):
        pal.setColor(role, QColor(c))
    app.setPalette(pal)
    wait(lambda: win.theme is window.DARK, 3)
    check("follows the dark colour scheme", win.theme is window.DARK)
    win.set_current_index(win.tabs.index(yt))
    QTest.qWait(300)
    panel = win.show_shields()
    QTest.qWait(200)
    grab(win, panel, "dark.png")
    panel.close()

    # control: without Dimensions' cookie filter the third-party cookie would
    # have been stored (so the check above means something)
    ctl = window.BrowserWindow(b, private=True)
    ctl.profile.cookieStore().setCookieFilter(lambda req: True)
    ctl_cookies = []
    ctl.profile.cookieStore().cookieAdded.connect(lambda c: ctl_cookies.append(bytes(c.name()).decode()))
    ct = ctl.new_tab("https://site-a.test/")
    loaded(ct, "Site A")
    wait(lambda: "tp" in ctl_cookies, 5)
    check("control: engine would store the third-party cookie", "tp" in ctl_cookies, ctl_cookies)
    ctl.close()

    for w in list(window.windows):
        w.close()
    wait(lambda: not window.windows, 5)


try:
    run_private() if MODE == "private" else run_main()
except Exception as e:  # noqa: BLE001
    import traceback
    traceback.print_exc()
    check("no exception", False, repr(e))
finally:
    finish()
    PLAIN.shutdown()
    TLS.shutdown()
    shutil.rmtree(TMP, ignore_errors=True)
    os._exit(0)      # skip QtWebEngine's slow teardown in a throw-away process
