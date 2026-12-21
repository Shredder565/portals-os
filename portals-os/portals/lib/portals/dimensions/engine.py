"""Dimensions: state shared by every window (App in Program.cs) and the
QtWebEngine side of it: profiles, request interception (blocking, GPC/DNT),
third-party cookies, content scripts of extensions, downloads."""
import os
import re
import time

from PySide6.QtCore import QFile, QIODevice, QObject, QTimer, QUrl, Signal, Slot
from PySide6.QtNetwork import QNetworkAccessManager, QNetworkRequest
from PySide6.QtWebEngineCore import (QWebEngineDownloadRequest, QWebEngineProfile, QWebEngineScript,
                                     QWebEngineSettings, QWebEngineUrlRequestInfo,
                                     QWebEngineUrlRequestInterceptor)

from . import extensions as ext_mod
from . import filters, lists, logic

try:
    from PySide6.QtWebChannel import QWebChannel
except ImportError:                     # python3-pyside6.qtwebchannel missing
    QWebChannel = None

RT = QWebEngineUrlRequestInfo.ResourceType
_SKIP_TYPES = {RT.ResourceTypeMainFrame, RT.ResourceTypeNavigationPreloadMainFrame}
_TYPE_MAP = {
    RT.ResourceTypeSubFrame: filters.SUBDOCUMENT,
    RT.ResourceTypeNavigationPreloadSubFrame: filters.SUBDOCUMENT,
    RT.ResourceTypeScript: filters.SCRIPT,
    RT.ResourceTypeImage: filters.IMAGE,
    RT.ResourceTypeFavicon: filters.IMAGE,
    RT.ResourceTypeStylesheet: filters.STYLESHEET,
    RT.ResourceTypeXhr: filters.XHR,
    RT.ResourceTypeFontResource: filters.FONT,
    RT.ResourceTypeMedia: filters.MEDIA,
    RT.ResourceTypePing: filters.PING,
}
if hasattr(RT, "ResourceTypeWebSocket"):
    _TYPE_MAP[RT.ResourceTypeWebSocket] = filters.WEBSOCKET
if hasattr(RT, "ResourceTypeJson"):
    _TYPE_MAP[RT.ResourceTypeJson] = filters.XHR
_SCHEMES = ("http", "https", "ws", "wss")

GPC_JS = ("try{Object.defineProperty(Navigator.prototype,'globalPrivacyControl',"
          "{get:()=>true,configurable:true});}catch(e){}")

_RUN_AT = {
    "document_start": QWebEngineScript.InjectionPoint.DocumentCreation,
    "document_end": QWebEngineScript.InjectionPoint.DocumentReady,
    "document_idle": QWebEngineScript.InjectionPoint.Deferred,
}

# Tests point the fetch bridge at a local server: {"https://sponsor.ajay.app/": "http://127.0.0.1:N/"}
FETCH_REMAP = {}
FETCH_LIMIT = 4 * 1024 * 1024
FETCH_TIMEOUT_MS = 20000


def resource_type(rt):
    """QWebEngine resource type -> filters.ResType, or None for the page itself."""
    if rt in _SKIP_TYPES:
        return None
    return _TYPE_MAP.get(rt, filters.OTHER)


def system_extension_dirs():
    """Where the bundled extensions live: the package, else the source tree."""
    here = os.path.dirname(os.path.abspath(__file__))
    src = os.path.normpath(os.path.join(here, "..", "..", "..", "share", "dimensions", "extensions"))
    out = ["/usr/share/portals/dimensions/extensions"]
    if os.path.isdir(src):
        out = [src]
    return out


# ------------------------------------------------------------- interceptors ---

class HeaderInterceptor(QWebEngineUrlRequestInterceptor):
    """Profile-wide: Global Privacy Control and Do Not Track on every request
    (also those of service workers, which belong to no page)."""

    def interceptRequest(self, info):
        if info.requestUrl().scheme() in _SCHEMES:
            info.setHttpHeader(b"Sec-GPC", b"1")
            info.setHttpHeader(b"DNT", b"1")


class BlockInterceptor(QWebEngineUrlRequestInterceptor):
    """Per page: the ad and tracker blocker (OnRequest in BrowserForm.cs). Knows its
    tab, so blocked requests are counted for the right page."""

    def __init__(self, browser, on_blocked, parent=None):
        super().__init__(parent)
        self.browser = browser
        self.on_blocked = on_blocked

    def interceptRequest(self, info):
        url = info.requestUrl()
        if url.scheme() not in _SCHEMES:
            return
        # (the profile interceptor runs first; set the headers again in case
        # a future Qt runs only the page one)
        info.setHttpHeader(b"Sec-GPC", b"1")
        info.setHttpHeader(b"DNT", b"1")
        rtype = resource_type(info.resourceType())
        if rtype is None:
            return          # never block the page the user asked for; only frames inside it
        top = info.firstPartyUrl().host().lower()
        if self.browser.shields.is_off(top):
            return
        host = url.host()
        if self.browser.engine.should_block(bytes(url.toEncoded()).decode("ascii", "replace"),
                                            host, top, rtype):
            info.block(True)
            self.on_blocked(host)


# ------------------------------------------------------------ fetch bridge ---

BRIDGE_SHIM = r"""
(() => {
  if (window.__dimensionsFetch) return;
  window.__dimensionsFetch = true;
  const ALLOWED = %s.map(s => new RegExp(s));
  const realFetch = window.fetch;
  let chan = null, seq = 0;
  const pending = new Map();
  function bridge() {
    if (chan) return chan;
    chan = new Promise((resolve, reject) => {
      if (typeof qt === "undefined" || !qt.webChannelTransport || typeof QWebChannel === "undefined")
        return reject(new Error("no bridge"));
      new QWebChannel(qt.webChannelTransport, c => {
        const b = c.objects.dimensionsBridge;
        b.fetched.connect((id, status, statusText, ctype, body, err) => {
          const p = pending.get(id);
          if (!p) return;
          pending.delete(id);
          if (err) p.reject(new TypeError("Failed to fetch: " + err));
          else p.resolve(new Response(status === 204 || status === 304 ? null : body,
                                      {status, statusText, headers: {"content-type": ctype}}));
        });
        resolve(b);
      });
    });
    return chan;
  }
  window.fetch = function (input, init) {
    let url;
    try { url = new URL(typeof input === "string" || input instanceof URL ? String(input) : input.url,
                        location.href).href; } catch (e) { url = ""; }
    const method = String((init && init.method) || (input && input.method) || "GET").toUpperCase();
    const u = url.split("#")[0];
    if (method === "GET" && ALLOWED.some(r => r.test(u)))
      return bridge().then(b => new Promise((resolve, reject) => {
        const id = ++seq;
        pending.set(id, {resolve, reject});
        b.fetch(id, url);
      }), () => realFetch.call(window, input, init));
    return realFetch.call(window, input, init);
  };
})();
"""


class ExtensionBridge(QObject):
    """fetch() from content scripts to their host_permissions hosts, done by
    Dimensions (no cookies, GET only, size and time limits), so neither the
    page's CORS nor its Content-Security-Policy gets in the way. One per
    page, reachable only from the extensions' isolated world."""
    fetched = Signal(int, int, str, str, str, str)

    def __init__(self, browser, parent=None):
        super().__init__(parent)
        self.browser = browser
        self.calls = []

    @Slot(int, str)
    def fetch(self, req_id, url):
        self.calls.append(url)
        if not ext_mod.host_allowed(self.browser.extensions, url):
            self.fetched.emit(req_id, 0, "", "", "", "not allowed by host_permissions")
            return
        target = url
        for src, dst in FETCH_REMAP.items():
            if target.startswith(src):
                target = dst + target[len(src):]
        req = QNetworkRequest(QUrl(target))
        req.setAttribute(QNetworkRequest.Attribute.CookieLoadControlAttribute,
                         QNetworkRequest.LoadControl.Manual)
        req.setAttribute(QNetworkRequest.Attribute.CookieSaveControlAttribute,
                         QNetworkRequest.LoadControl.Manual)
        req.setAttribute(QNetworkRequest.Attribute.RedirectPolicyAttribute,
                         QNetworkRequest.RedirectPolicy.NoLessSafeRedirectPolicy)
        req.setRawHeader(b"Sec-GPC", b"1")
        req.setRawHeader(b"DNT", b"1")
        req.setTransferTimeout(FETCH_TIMEOUT_MS)
        reply = self.browser.nam().get(req)
        reply.finished.connect(lambda r=reply, i=req_id: self._done(r, i))

    def _done(self, reply, req_id):
        try:
            status = reply.attribute(QNetworkRequest.Attribute.HttpStatusCodeAttribute) or 0
            reason = reply.attribute(QNetworkRequest.Attribute.HttpReasonPhraseAttribute) or ""
            ctype = reply.header(QNetworkRequest.KnownHeaders.ContentTypeHeader) or ""
            data = bytes(reply.read(FETCH_LIMIT + 1))
            if not status:
                self.fetched.emit(req_id, 0, "", "", "", reply.errorString() or "network error")
            elif len(data) > FETCH_LIMIT:
                self.fetched.emit(req_id, 0, "", "", "", "response too large")
            else:
                self.fetched.emit(req_id, int(status), str(reason), str(ctype),
                                  data.decode("utf-8", "replace"), "")
        finally:
            reply.deleteLater()


def _qwebchannel_js():
    f = QFile(":/qtwebchannel/qwebchannel.js")
    if not f.open(QIODevice.OpenModeFlag.ReadOnly):
        return ""
    try:
        return bytes(f.readAll()).decode("utf-8")
    finally:
        f.close()


# --------------------------------------------------------------- downloads ---

def unique_path(folder, name):
    name = os.path.basename(name or "") or "download"
    base, ext = os.path.splitext(name)
    if base.endswith(".tar"):
        base, ext = base[:-4], ".tar" + ext
    cand, n = name, 1
    while os.path.exists(os.path.join(folder, cand)):
        n += 1
        cand = f"{base} ({n}){ext}"
    return cand


class Downloads(QObject):
    """Every download of this run (all windows): the list behind the
    Downloads button."""
    changed = Signal()
    added = Signal(object)

    def __init__(self, folder_fn, parent=None):
        super().__init__(parent)
        self.folder_fn = folder_fn
        self.items = []

    def _forget(self, key):
        self.items = [r for r in self.items if id(r) != key]
        self.changed.emit()

    def handle(self, req):
        if req.state() != QWebEngineDownloadRequest.DownloadState.DownloadRequested:
            return
        folder = self.folder_fn()
        try:
            os.makedirs(folder, exist_ok=True)
        except OSError:
            pass
        req.setDownloadDirectory(folder)
        req.setDownloadFileName(unique_path(folder, req.downloadFileName()))
        req.receivedBytesChanged.connect(self.changed)
        req.stateChanged.connect(lambda _s: self.changed.emit())
        req.accept()
        # A private window's downloads go away with its profile: forget them then.
        req.destroyed.connect(lambda *_a, k=id(req): self._forget(k))
        self.items.insert(0, req)
        self.added.emit(req)
        self.changed.emit()


# ------------------------------------------------------------------ browser ---

class Browser(QObject):
    """State shared by every window: filter engine, Shields, hosts allowed
    over plain HTTP this run, extensions, profiles and downloads."""
    engineChanged = Signal()

    def __init__(self, data_dir=None, download_dir=None, fetcher=lists.fetch,
                 load_lists=True, extension_dirs=None, parent=None):
        super().__init__(parent)
        self.data_dir = data_dir or logic.data_dir()
        self.download_dir = download_dir
        os.makedirs(self.data_dir, exist_ok=True)
        self.shields = logic.Shields(os.path.join(self.data_dir, "shields-off.txt"))
        self.http_allowed = set()            # this run only
        self.lists = lists.ListManager(os.path.join(self.data_dir, "lists"), fetcher=fetcher,
                                       on_engine=self._engine_built)
        self.lists_updated = None
        self.disabled_path = os.path.join(self.data_dir, "extensions-off.txt")
        dirs = extension_dirs if extension_dirs is not None else (
            system_extension_dirs() + [os.path.join(self.data_dir, "extensions")])
        self.all_extensions = ext_mod.discover(dirs)
        disabled = self.disabled_extensions()
        self.extensions = [e for e in self.all_extensions if e.id not in disabled]
        self.downloads = Downloads(lambda: self.download_dir or logic.downloads_dir(), self)
        self._profile = None
        self._nam = None
        self._header_interceptor = HeaderInterceptor(self)
        self._swap_timer = QTimer(self)        # engine swaps arrive from the list thread
        self._swap_timer.setInterval(500)
        self._swap_timer.timeout.connect(self._check_swap)
        self._seen_engine = self.lists.engine
        if load_lists:
            self.lists.start()
            self._swap_timer.start()

    # ---------------------------------------------------------------- lists ---
    @property
    def engine(self):
        return self.lists.engine

    def _engine_built(self, _engine):
        self.lists_updated = time.time()

    def _check_swap(self):
        if self.lists.engine is not self._seen_engine:
            self._seen_engine = self.lists.engine
            self.engineChanged.emit()
        if self.lists.thread is not None and not self.lists.thread.is_alive():
            self._swap_timer.stop()

    # ----------------------------------------------------------- extensions ---
    def disabled_extensions(self):
        try:
            with open(self.disabled_path, encoding="utf-8") as f:
                return {l.strip() for l in f if l.strip()}
        except OSError:
            return set()

    def set_extension_enabled(self, ext_id, enabled):
        """Saved; takes effect in new windows and after a restart."""
        off = self.disabled_extensions()
        (off.discard if enabled else off.add)(ext_id)
        logic.write_atomic(self.disabled_path, "".join(i + "\n" for i in sorted(off)))

    def _install_scripts(self, profile):
        scripts = profile.scripts()
        gpc = QWebEngineScript()
        gpc.setName("dimensions-gpc")
        gpc.setSourceCode(GPC_JS)
        gpc.setInjectionPoint(QWebEngineScript.InjectionPoint.DocumentCreation)
        gpc.setWorldId(QWebEngineScript.ScriptWorldId.MainWorld)
        gpc.setRunsOnSubFrames(True)
        scripts.insert(gpc)

        if any(e.host_permissions for e in self.extensions) and QWebChannel is not None:
            patterns = sorted({ext_mod.pattern_regex(p) for e in self.extensions for p in e.host_permissions})
            import json
            s = QWebEngineScript()
            s.setName("dimensions-bridge")
            s.setSourceCode(_qwebchannel_js() + "\n" + BRIDGE_SHIM % json.dumps(patterns))
            s.setInjectionPoint(QWebEngineScript.InjectionPoint.DocumentCreation)
            s.setWorldId(QWebEngineScript.ScriptWorldId.ApplicationWorld)
            s.setRunsOnSubFrames(True)
            scripts.insert(s)

        for ext in self.extensions:
            for cs in ext.content_scripts:
                if not cs.matches:
                    continue
                world = (QWebEngineScript.ScriptWorldId.MainWorld if cs.world == "MAIN"
                         else QWebEngineScript.ScriptWorldId.ApplicationWorld)
                guard = cs.guard_js()
                if cs.css:
                    try:
                        css = "\n".join(ext.file_text(f) for f in cs.css)
                    except OSError:
                        css = None
                    if css is not None:
                        s = QWebEngineScript()
                        s.setName(f"ext:{ext.id}:{cs.index}:css")
                        s.setSourceCode(guard + css_injector(css, f"{ext.id}-{cs.index}"))
                        s.setInjectionPoint(QWebEngineScript.InjectionPoint.DocumentCreation)
                        s.setWorldId(world)
                        s.setRunsOnSubFrames(cs.all_frames)
                        scripts.insert(s)
                for f in cs.js:
                    try:
                        code = ext.file_text(f)
                    except OSError:
                        continue
                    s = QWebEngineScript()
                    s.setName(f"ext:{ext.id}:{cs.index}:{f}")
                    s.setSourceCode(guard + code + f"\n//# sourceURL=dimensions-extension://{ext.id}/{f}\n")
                    s.setInjectionPoint(_RUN_AT[cs.run_at])
                    s.setWorldId(world)
                    s.setRunsOnSubFrames(cs.all_frames)
                    scripts.insert(s)

    # ------------------------------------------------------------- profiles ---
    @staticmethod
    def _cookie_filter(req):
        return not req.thirdParty

    def _setup_profile(self, profile):
        profile.setUrlRequestInterceptor(self._header_interceptor)
        # Refuse third-party cookies (the Windows version asks the engine for this too).
        profile.cookieStore().setCookieFilter(self._cookie_filter)
        ua = re.sub(r"\s*QtWebEngine/[0-9.]+", "", profile.httpUserAgent())
        profile.setHttpUserAgent(ua)
        s = profile.settings()
        s.setAttribute(QWebEngineSettings.WebAttribute.FullScreenSupportEnabled, True)
        s.setAttribute(QWebEngineSettings.WebAttribute.JavascriptCanOpenWindows, True)
        s.setAttribute(QWebEngineSettings.WebAttribute.DnsPrefetchEnabled, False)
        s.setAttribute(QWebEngineSettings.WebAttribute.ScrollAnimatorEnabled, True)
        if hasattr(QWebEngineSettings.WebAttribute, "PdfViewerEnabled"):
            s.setAttribute(QWebEngineSettings.WebAttribute.PdfViewerEnabled, True)
        profile.downloadRequested.connect(self.downloads.handle)
        self._install_scripts(profile)
        return profile

    def profile(self):
        """The normal profile (one for all normal windows, so tabs share
        processes and logins), kept in ~/.local/share/dimensions/profile."""
        if self._profile is None:
            p = QWebEngineProfile("dimensions", self)
            p.setPersistentStoragePath(os.path.join(self.data_dir, "profile"))
            cache = logic.cache_dir() if self.data_dir == logic.data_dir() else os.path.join(self.data_dir, "cache")
            p.setCachePath(cache)
            p.setPersistentCookiesPolicy(QWebEngineProfile.PersistentCookiesPolicy.AllowPersistentCookies)
            self._profile = self._setup_profile(p)
        return self._profile

    def private_profile(self, parent):
        """A fresh off-the-record profile (nothing written to disk) for one
        private window; it goes away with the window."""
        p = QWebEngineProfile(parent)
        assert p.isOffTheRecord()
        return self._setup_profile(p)

    def nam(self):
        if self._nam is None:
            self._nam = QNetworkAccessManager(self)
        return self._nam

    def make_bridge(self, page):
        """Set up the fetch bridge for a page (None without extensions that need it)."""
        if QWebChannel is None or not any(e.host_permissions for e in self.extensions):
            return None
        channel = QWebChannel(page)
        bridge = ExtensionBridge(self, channel)
        channel.registerObject("dimensionsBridge", bridge)
        page.setWebChannel(channel, QWebEngineScript.ScriptWorldId.ApplicationWorld)
        return bridge


def css_injector(css, key):
    """JS that adds the stylesheet as early as the document allows."""
    import json
    return ("(function(){var id=%s;if(document.getElementById(id))return;"
            "var s=document.createElement('style');s.id=id;s.textContent=%s;"
            "function add(){var r=document.documentElement;if(!r)return false;"
            "(document.head||r).appendChild(s);return true}"
            "if(!add()){var o=new MutationObserver(function(){if(add())o.disconnect()});"
            "o.observe(document,{childList:true,subtree:true})}"
            "document.addEventListener('DOMContentLoaded',function(){if(!s.isConnected)add()});})();"
            % (json.dumps("dimensions-css-" + key), json.dumps(css)))
