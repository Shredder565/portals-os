"""Unit tests for Dimensions without Qt: address bar, HTTPS upgrade, Shields,
filter list download/cache, extension manifests and match patterns.

Run:  python3 -m pytest portals/tests/dimensions/test_logic.py
"""
import os
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "lib"))

from portals.dimensions import app as dapp  # noqa: E402
from portals.dimensions import extensions as X  # noqa: E402
from portals.dimensions import filters, lists, logic  # noqa: E402

EXT_DIR = os.path.join(ROOT, "share", "dimensions", "extensions")


def tmpdir():
    return tempfile.mkdtemp(prefix="dimensions-test-")


# ---------------------------------------------------------------- address ---

def test_address_bar():
    a = logic.address_to_url
    assert a("") is None and a("   ") is None
    assert a("https://example.com/x") == "https://example.com/x"
    assert a("about:blank") == "about:blank"
    assert a("ABOUT:config") == "ABOUT:config"
    assert a("localhost:8000/x") == "http://localhost:8000/x"
    assert a("example.com") == "http://example.com"          # upgraded to https by the window
    assert a(" example.com/path?q=1 ") == "http://example.com/path?q=1"
    assert a("hello world") == "https://search.brave.com/search?q=hello%20world"
    assert a("portals") == "https://search.brave.com/search?q=portals"
    assert a("a.b c") == "https://search.brave.com/search?q=a.b%20c"
    assert a("c++ & ü?") == "https://search.brave.com/search?q=c%2B%2B%20%26%20%C3%BC%3F"
    assert logic.SEARCH_URL == "https://search.brave.com/search?q="


def test_https_upgrade_decision():
    u = logic.upgrade_target
    assert u("http://example.com") == "https://example.com/"
    assert u("http://Example.COM/a/b?x=1#frag") == "https://Example.COM/a/b?x=1#frag"
    assert u("http://example.com:80/x") == "https://example.com/x"
    assert u("http://user:pw@example.com/") == "https://user:pw@example.com/"
    assert u("http://example.com:8080/") is None             # not the default port
    assert u("https://example.com/") is None
    assert u("ftp://example.com/") is None
    assert u("http://localhost/") is None
    assert u("http://app.localhost/") is None
    assert u("http://127.0.0.1/") is None
    assert u("http://192.168.1.1/") is None                  # an address, not a name
    assert u("http://[::1]/") is None
    assert u("http://intranet/") is None                     # no dot
    assert u("http://example.com/", {"EXAMPLE.com"}) is None   # allowed this run
    assert u("http://other.example.com/", {"example.com"}) == "https://other.example.com/"
    assert u("http://bad:port/") is None


def test_download_names():
    assert logic.download_name("http://a.test/x/7z2501%20x64.EXE?m=1") == "7z2501 x64.EXE"
    assert logic.download_name("http://a.test/") == "" and logic.download_name("http://a.test/page.html") == ""


def test_open_command(tmp_path=None):
    import tempfile
    from portals import core
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "Setup.MSI")
        open(p, "w").close()
        assert core.open_command(p) == ["portals", "install", p]
        assert core.open_command(d) == ["xdg-open", d]


def test_shorten_and_hosts():
    assert logic.shorten("") == "New tab" and logic.shorten("  ") == "New tab"
    assert logic.shorten("x" * 28) == "x" * 28
    assert logic.shorten("x" * 29) == "x" * 27 + "…"
    assert logic.host_of("https://WWW.Example.com:8443/x") == "www.example.com"


def test_data_paths():
    env = {"HOME": "/home/u"}
    assert logic.data_dir(env) == "/home/u/.local/share/dimensions"
    assert logic.cache_dir(env) == "/home/u/.cache/dimensions"
    assert logic.data_dir({"HOME": "/h", "XDG_DATA_HOME": "/d"}) == "/d/dimensions"
    d = tmpdir()
    assert logic.downloads_dir({"HOME": d}) == os.path.join(d, "Downloads")
    os.makedirs(os.path.join(d, ".config"))
    with open(os.path.join(d, ".config", "user-dirs.dirs"), "w") as f:
        f.write('XDG_DOWNLOAD_DIR="$HOME/Téléchargements"\n')
    assert logic.downloads_dir({"HOME": d}) == os.path.join(d, "Téléchargements")


# ---------------------------------------------------------------- shields ---

def test_shields_persist():
    d = tmpdir()
    path = os.path.join(d, "shields-off.txt")
    s = logic.Shields(path)
    assert not s.is_off("example.com")
    assert s.toggle("Example.com") is False                  # now off
    assert s.is_off("EXAMPLE.COM")
    s.toggle("b.org")
    with open(path) as f:
        assert f.read() == "b.org\nexample.com\n"
    s2 = logic.Shields(path)
    assert s2.is_off("example.com") and s2.is_off("b.org") and not s2.is_off("www.example.com")
    assert s2.toggle("example.com") is True                  # back on
    assert logic.Shields(path).off == {"b.org"}
    assert s2.toggle("") is True and not s2.is_off("")
    assert [n for n in os.listdir(d) if n.endswith(".tmp")] == []
    # a missing or unreadable file means "on everywhere"
    assert logic.Shields(os.path.join(d, "nope", "x.txt")).off == set()


# ------------------------------------------------------------------ lists ---

BIG = "! Title: test list\n" + "||big-tracker.example^\n" * 1000         # > 10 KB


def test_list_refresh_rules():
    d = tmpdir()
    calls = []

    def fetcher(url):
        calls.append(url)
        return BIG if "easylist.txt" in url else "too small"
    assert lists.refresh(d, fetcher=fetcher) is True
    assert sorted(calls) == sorted(u for _n, u in lists.LISTS)
    assert os.path.getsize(os.path.join(d, "easylist.txt")) == len(BIG)
    assert not os.path.exists(os.path.join(d, "easyprivacy.txt"))     # < 10 KB: ignored
    assert [n for n in os.listdir(d) if "tmp" in n] == []
    # fresh files are not downloaded again; the missing one is retried
    calls.clear()
    assert lists.refresh(d, fetcher=fetcher) is False
    assert calls == ["https://easylist.to/easylist/easyprivacy.txt"]
    # after 4 days it is refreshed
    calls.clear()
    lists.refresh(d, fetcher=fetcher, now=time.time() + 4 * 86400 + 5)
    assert "https://easylist.to/easylist/easylist.txt" in calls

    # offline: the cache stays as it was
    def offline(url):
        raise OSError("no network")
    old = os.path.join(d, "easylist.txt")
    os.utime(old, (0, 0))
    assert lists.refresh(d, fetcher=offline) is False
    assert os.path.getsize(old) == len(BIG)


def test_list_manager_builds_in_background_and_swaps():
    d = tmpdir()
    seen = []
    m = lists.ListManager(d, fetcher=lambda url: BIG.replace("big-tracker", url.rsplit("/", 1)[1][:8]),
                          on_engine=seen.append)
    assert m.engine.count == len(filters.BUILT_IN)
    first = m.engine
    t = m.start()
    assert isinstance(t, threading.Thread) and t.daemon
    t.join(30)
    assert m.engine is not first and seen and seen[-1] is m.engine
    assert m.engine.should_block("https://x.easylist.example/a", "x.easylist.example", "", filters.IMAGE)
    assert m.engine.should_block("https://doubleclick.net/a", "doubleclick.net", "", filters.IMAGE)
    # second start with a fresh cache: built from the cache, no download
    m2 = lists.ListManager(d, fetcher=lambda url: (_ for _ in ()).throw(AssertionError("no download")))
    m2.update()
    assert m2.engine.should_block("https://x.easypriv.example/a", "x.easypriv.example", "", filters.IMAGE)


# ------------------------------------------------------------- extensions ---

def test_match_patterns():
    def m(p, url):
        return X.url_matches(url, [p])
    assert m("https://www.youtube.com/*", "https://www.youtube.com/watch?v=abc")
    assert m("https://www.youtube.com/*", "https://www.youtube.com/")
    assert m("https://www.youtube.com/*", "https://www.youtube.com:8443/x")     # any port
    assert not m("https://www.youtube.com/*", "http://www.youtube.com/")
    assert not m("https://www.youtube.com/*", "https://youtube.com/")
    assert not m("https://www.youtube.com/*", "https://www.youtube.com.evil.org/")
    assert m("*://*.example.com/*", "http://example.com/")
    assert m("*://*.example.com/*", "https://a.b.example.com/x")
    assert not m("*://*.example.com/*", "https://badexample.com/")
    assert not m("*://*.example.com/*", "ftp://example.com/")
    assert m("https://*/foo*", "https://any.host/foobar?x")
    assert not m("https://*/foo*", "https://any.host/bar/foo")
    assert m("https://x.com/a/*/c", "https://x.com/a/b/c")
    assert m("https://x.com/path", "https://x.com/path#frag")
    assert not m("https://x.com/path", "https://x.com/path?q")
    assert m("http://localhost:8080/*", "http://localhost:8080/x")
    assert not m("http://localhost:8080/*", "http://localhost:9090/x")
    assert m("<all_urls>", "https://a.org/") and m("<all_urls>", "file:///home/u/a.html")
    assert m("file:///*", "file:///tmp/a.html")
    assert not m("<all_urls>", "chrome://settings/")
    for bad in ("https://www.*.com/*", "https://x.com", "*://*.*/", "https:/x.com/*", "chrome://x/*",
                "https://*x.com/*", "https://x.com:port/*", ""):
        assert X.pattern_regex(bad) is None, bad


def test_globs_and_excludes():
    ok = X.url_matches
    assert ok("https://www.youtube.com/watch?v=1", ["https://www.youtube.com/*"],
              include_globs=["*watch*"])
    assert not ok("https://www.youtube.com/feed", ["https://www.youtube.com/*"], include_globs=["*watch*"])
    assert not ok("https://www.youtube.com/live_chat", ["https://www.youtube.com/*"],
                  exclude_matches=["https://www.youtube.com/live_chat*"])
    assert not ok("https://www.youtube.com/a1", ["https://www.youtube.com/*"], exclude_globs=["*/a?"])
    assert ok("https://www.youtube.com/abc", ["https://www.youtube.com/*"], exclude_globs=["*/a?"])


def test_shipped_extensions():
    exts = X.discover([EXT_DIR])
    by_id = {e.id: e for e in exts}
    assert set(by_id) == {"no-super-chat", "sponsor-skipper"}
    sk = by_id["sponsor-skipper"]
    assert sk.name == "Dimensions Sponsor Skipper"
    assert "Kestrel" not in sk.file_text("skip.js")
    assert sk.host_permissions == ["https://sponsor.ajay.app/*"]
    (cs,) = sk.content_scripts
    assert (cs.js, cs.css, cs.run_at, cs.all_frames, cs.world) == (["skip.js"], [], "document_idle", True, "ISOLATED")
    assert cs.matches_url("https://www.youtube.com/watch?v=dQw4w9WgXcQ")
    assert cs.matches_url("https://www.youtube-nocookie.com/embed/dQw4w9WgXcQ")
    assert not cs.matches_url("https://music.youtube.com/watch?v=1")
    nsc = by_id["no-super-chat"]
    (cs,) = nsc.content_scripts
    assert (cs.css, cs.run_at, cs.all_frames) == (["hide.css"], "document_start", True)
    assert cs.matches_url("https://studio.youtube.com/live_chat")
    assert "yt-live-chat-paid-message-renderer" in nsc.file_text("hide.css")
    assert X.host_allowed(exts, "https://sponsor.ajay.app/api/skipSegments/abcd?categories=x")
    assert not X.host_allowed(exts, "https://sponsor.ajay.app.evil.org/api")
    assert not X.host_allowed(exts, "http://sponsor.ajay.app/api")
    assert not X.host_allowed(exts, "https://www.youtube.com/")
    assert not X.host_allowed(exts, "file:///etc/passwd")


def test_discover_user_overrides_and_broken_manifests():
    sysdir, user = tmpdir(), tmpdir()

    def ext(root, name, manifest):
        os.makedirs(os.path.join(root, name))
        with open(os.path.join(root, name, "manifest.json"), "w") as f:
            f.write(manifest)
    ext(sysdir, "a", '{"manifest_version": 3, "name": "A system"}')
    ext(sysdir, "b", '{"manifest_version": 3, "name": "B", "background": {"service_worker": "w.js"},'
                     ' "content_scripts": [{"matches": ["https://b.org/*"], "js": ["../../etc/passwd"],'
                     ' "run_at": "whenever"}]}')
    ext(user, "a", '{"manifest_version": 3, "name": "A user"}')
    ext(user, "broken", "{not json")
    ext(user, "mv2", '{"manifest_version": 2, "name": "Old", "permissions": ["storage", "https://api.x.org/*"]}')
    os.makedirs(os.path.join(user, "no-manifest"))
    found = X.discover([sysdir, user, os.path.join(user, "missing")])
    assert [(e.id, e.name) for e in found] == [("a", "A user"), ("b", "B"), ("mv2", "Old")]
    b = found[1]
    assert b.unsupported == ["background"]
    assert b.content_scripts[0].run_at == "document_idle"
    try:
        b.file_text("../../etc/passwd")
        raise AssertionError("read outside the extension")
    except OSError:
        pass
    assert found[2].host_permissions == ["https://api.x.org/*"]
    assert [e.id for e in X.discover([sysdir, user], disabled={"a"})] == ["b", "mv2"]


def test_guard_js_shape():
    (sk,) = [e for e in X.discover([EXT_DIR]) if e.id == "sponsor-skipper"]
    g = sk.content_scripts[0].guard_js()
    assert g.startswith("if(!(function(h)") and X.GUARD_MESSAGE in g and g.endswith(";\n")
    assert "www\\\\.youtube\\\\.com" in g      # escaped twice: regex, then JSON


# ---------------------------------------------------------------- start-up ---

def test_command_line_and_safe_mode():
    a = dapp.parse_args(["--private", "example.com", "two words"])
    assert a.private and a.urls == ["example.com", "two words"]
    msg = dapp.message_for(a)
    assert msg["urls"] == ["http://example.com", "https://search.brave.com/search?q=two%20words"]
    d = tmpdir()
    plain = dapp.parse_args([])
    assert dapp.decide_safe(plain, d, drivers=["i915"]) == (False, "")
    assert dapp.decide_safe(dapp.parse_args(["--safe"]), d, drivers=["i915"])[0]
    assert dapp.decide_safe(plain, d, drivers=["simpledrm"])[0]
    assert not dapp.decide_safe(plain, d, drivers=["simpledrm", "amdgpu"])[0]
    # a crash while starting: safe mode until --gpu
    with open(os.path.join(d, "starting"), "w") as f:
        f.write("999999999\n")
    assert dapp.decide_safe(plain, d, drivers=["i915"])[0]
    os.unlink(os.path.join(d, "starting"))
    assert dapp.decide_safe(plain, d, drivers=["i915"])[0]
    assert dapp.decide_safe(dapp.parse_args(["--gpu"]), d, drivers=["i915"]) == (False, "")
    assert dapp.decide_safe(plain, d, drivers=["i915"]) == (False, "")
    # the marker of a browser that is still running is no crash
    with open(os.path.join(d, "starting"), "w") as f:
        f.write(f"{os.getppid()}\n")
    assert dapp.decide_safe(plain, d, drivers=["i915"]) == (False, "")
    assert dapp.chromium_flags({"QTWEBENGINE_CHROMIUM_FLAGS": "--foo"}, True) == \
        "--foo --disable-gpu --disable-gpu-compositing"
    assert dapp.chromium_flags({}, False) == ""
    assert dapp.server_name(d) == dapp.server_name(d + "/") != dapp.server_name(tmpdir())


if __name__ == "__main__":
    import pytest
    sys.exit(pytest.main([__file__, "-q"]))
