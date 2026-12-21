"""Unit tests for the Dimensions blocker (port of the Windows version's FilterEngine.cs).

Run:  python3 -m pytest portals/tests/dimensions/test_filters.py
"""
import os
import random
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))

from portals.dimensions import filters as F  # noqa: E402
from portals.dimensions.filters import FilterEngine  # noqa: E402


def eng(*rules):
    return FilterEngine.from_lines(rules)


def blocks(e, url, source="news.example", rtype=F.IMAGE, host=None):
    if host is None:
        host = url.split("://", 1)[1].split("/", 1)[0].split(":", 1)[0]
    return e.should_block(url, host, source, rtype)


# ------------------------------------------------------------ domain anchor ---

def test_domain_anchor_matches_host_and_subdomains_only():
    e = eng("||tracker.com^")
    assert blocks(e, "https://tracker.com/pixel.gif")
    assert blocks(e, "http://a.b.tracker.com/x")
    assert blocks(e, "https://tracker.com:8443/x")
    assert not blocks(e, "https://nottracker.com/x")
    assert not blocks(e, "https://tracker.com.evil.org/x")
    assert not blocks(e, "https://example.org/tracker.com/x")
    assert e.count == 1 and e._hosts == {"tracker.com"} and not e._block


def test_domain_anchor_with_path_uses_regex_and_separator():
    e = eng("||ads.net/banner^")
    assert blocks(e, "https://ads.net/banner")              # ^ matches the end
    assert blocks(e, "https://ads.net/banner?id=1")
    assert blocks(e, "https://ads.net/banner/x.png")
    assert blocks(e, "https://cdn.ads.net/banner&x")
    assert not blocks(e, "https://ads.net/banners")
    assert not blocks(e, "https://ads.net/banner-x")        # - is not a separator
    assert not blocks(e, "https://ads.net/banner.png")      # . is not a separator
    assert not blocks(e, "https://ads.net/banner%20")       # % is not a separator
    assert not blocks(e, "https://myads.net/banner")


def test_start_end_anchors_and_wildcards():
    e = eng("|https://track.io/p.gif|", "/ads/*/banner.", "swf|", "|ftp://")
    assert blocks(e, "https://track.io/p.gif")
    assert not blocks(e, "https://track.io/p.gif?x")
    assert not blocks(e, "http://x.com/?u=https://track.io/p.gif")
    assert blocks(e, "https://site.com/ads/123/456/banner.png")
    assert not blocks(e, "https://site.com/ads/banner.png")
    assert blocks(e, "https://site.com/movie.swf")
    assert not blocks(e, "https://site.com/movie.swf?x=1")
    assert blocks(e, "ftp://files.site.com/a", host="files.site.com")


def test_leading_and_trailing_stars_are_trimmed_and_tiny_rules_dropped():
    e = eng("*/adframe/*", "**", "ab", "a*b", "*.*")
    assert blocks(e, "https://x.com/adframe/1", rtype=F.SUBDOCUMENT)
    assert e.count == 1


# -------------------------------------------------------------- options ---

def test_third_party_and_first_party():
    e = eng("||cdn.tracker.net^$third-party", "/self-ad.$1p", "/both.$~third-party")
    assert blocks(e, "https://cdn.tracker.net/t.js", source="news.example")
    assert not blocks(e, "https://cdn.tracker.net/t.js", source="www.tracker.net")   # same site
    assert not blocks(e, "https://cdn.tracker.net/t.js", source="")                  # no page
    assert blocks(e, "https://shop.example.co.uk/self-ad.png", source="www.example.co.uk")
    assert not blocks(e, "https://shop.example.co.uk/self-ad.png", source="other.co.uk")
    assert blocks(e, "https://a.com/both.js", source="www.a.com")
    assert not blocks(e, "https://a.com/both.js", source="b.com")


def test_domain_option_include_and_exclude():
    e = eng("||widgets.io^$domain=a.com|~b.a.com", "/promo.$from=~quiet.org")
    assert blocks(e, "https://widgets.io/w.js", source="a.com")
    assert blocks(e, "https://widgets.io/w.js", source="www.a.com")
    assert not blocks(e, "https://widgets.io/w.js", source="b.a.com")
    assert not blocks(e, "https://widgets.io/w.js", source="x.b.a.com")
    assert not blocks(e, "https://widgets.io/w.js", source="c.com")
    assert not blocks(e, "https://widgets.io/w.js", source="")
    assert blocks(e, "https://cdn.x/promo.png", source="loud.org")
    assert not blocks(e, "https://cdn.x/promo.png", source="www.quiet.org")
    # unsupported $domain forms drop the rule
    assert eng("||x.com^$domain=*.y.com").count == 0
    # a "/" is no option character, so (as in the C#) this whole line is a
    # pattern; it can never match a real URL
    assert not blocks(eng("||x.com^$domain=y.com/path"), "https://x.com/", source="y.com")


def test_resource_types():
    e = eng("||cdn.x.com/lib.js$script", "||img.y.com^$~image", "/pix/*$image,ping",
            "||ws.z.com^$websocket", "||f.com^$subdocument", "||c.com/s.css$css", "||v.com^$xhr")
    assert blocks(e, "https://cdn.x.com/lib.js", rtype=F.SCRIPT)
    assert not blocks(e, "https://cdn.x.com/lib.js", rtype=F.IMAGE)
    assert not blocks(e, "https://img.y.com/a.png", rtype=F.IMAGE)
    assert blocks(e, "https://img.y.com/a.js", rtype=F.SCRIPT)
    assert blocks(e, "https://q.com/pix/1", rtype=F.PING)
    assert not blocks(e, "https://q.com/pix/1", rtype=F.SCRIPT)
    assert blocks(e, "wss://ws.z.com/live", rtype=F.WEBSOCKET)
    assert not blocks(e, "https://ws.z.com/live", rtype=F.SCRIPT)
    assert blocks(e, "https://f.com/frame", rtype=F.SUBDOCUMENT)
    assert blocks(e, "https://c.com/s.css", rtype=F.STYLESHEET)
    assert blocks(e, "https://v.com/api", rtype=F.XHR)
    # $all and type-less rules cover everything; all-negated types leave nothing
    assert blocks(eng("||all.com/x^$all"), "https://all.com/x", rtype=F.OTHER)
    assert eng("||none.com^$~script,~image,~stylesheet,~xmlhttprequest,~subdocument,"
               "~font,~media,~websocket,~ping,~other").count == 0


def test_unknown_options_and_other_syntax_are_dropped():
    e = eng("/adserver/", "/banner/$image",   # /.../ is a regex rule (not supported), as in EasyList
            "||a.com^$popup", "||b.com^$redirect=noop.js", "example.com##.ad", "example.com#@#.ad",
            "x.com#?#div", "x.com#$#abort", "x.com#%#js", "/banner\\d+/", "! comment",
            "[Adblock Plus 2.0]", "   ", "||c.com^$csp=script-src")
    assert e.count == 0
    assert not blocks(e, "https://a.com/")


def test_dollar_that_is_not_options_stays_in_the_pattern():
    e = eng("/cgi?a=$&b")
    assert blocks(e, "https://x.com/cgi?a=$&b=1")
    assert e.count == 1


def test_any_list_rules_without_token():
    e = eng("|http://$image,third-party")
    assert e._block_any and not e._block
    assert blocks(e, "http://cdn.ads.org/a.png", source="news.example", rtype=F.IMAGE)
    assert not blocks(e, "https://cdn.ads.org/a.png", source="news.example", rtype=F.IMAGE)
    assert not blocks(e, "http://news.example/a.png", source="news.example", rtype=F.IMAGE)


# ----------------------------------------------------------- exceptions ---

def test_exceptions_and_important():
    e = eng("||ads.com^", "@@||ads.com/allowed^", "||imp.com/x^$important", "@@||imp.com^",
            "/track.js", "@@/track.js$domain=friendly.org")
    assert blocks(e, "https://ads.com/banner")
    assert not blocks(e, "https://ads.com/allowed/1")
    assert blocks(e, "https://imp.com/x")                  # $important beats @@
    assert blocks(e, "https://cdn.q.com/track.js", source="news.example", rtype=F.SCRIPT)
    assert not blocks(e, "https://cdn.q.com/track.js", source="friendly.org", rtype=F.SCRIPT)
    # a plain host rule is never "important": an exception always wins over it
    e2 = eng("||host.com^", "@@||host.com^$image")
    assert not blocks(e2, "https://host.com/a.png", rtype=F.IMAGE)
    assert blocks(e2, "https://host.com/a.js", rtype=F.SCRIPT)
    # an exception alone blocks nothing
    assert not blocks(eng("@@||free.com^"), "https://free.com/")


def test_important_wins_whichever_rule_is_found_first():
    e = eng("||both.com^", "/both/*", "||both.com/both/x^$important", "@@||both.com^")
    assert blocks(e, "https://both.com/both/x")
    assert not blocks(e, "https://both.com/both/y")


def reference_should_block(e, url, host, source, rtype):
    """Brute force over every rule, no index: what the index must agree with."""
    host, source = host.lower(), source.lower()
    third = bool(source) and F.registrable(host) != F.registrable(source)

    def every(index, any_list):
        for lst in index.values():
            yield from lst
        yield from any_list

    def hit(index, any_list):
        return any(r.matches(url, source, third, rtype) for r in every(index, any_list))
    if hit(e._important, e._important_any):
        return True
    host_hit = any(host == h or host.endswith("." + h) for h in e._hosts)
    if not host_hit and not hit(e._block, e._block_any):
        return False
    return not hit(e._allow, e._allow_any)


def test_index_agrees_with_brute_force():
    rules = synthetic_rules(3000, seed=3) + list(F.BUILT_IN) + [
        "/ad-*-banner.$image", "|https://*.cdn.net/p^", "@@||ok30.net^", "||x.org/a*b|",
        "/promo-*$important,domain=site1.com", "||tracker3.net/live^$websocket"]
    e = FilterEngine.from_lines(rules)
    rnd = random.Random(5)
    parts = ["ad", "banner", "promo", "track", "ok30", "cdn", "pixel", "x", "a", "b", "live", "img"]
    types = [F.SCRIPT, F.IMAGE, F.SUBDOCUMENT, F.XHR, F.WEBSOCKET, F.OTHER]
    for i in range(3000):
        host = rnd.choice(["ad%d.tracker%d.net" % (i, i % 97), "s.cdn.net", "ok30.net", "x.org",
                           "www.site1.com", "cdn%d.net" % (i - i % 10 + 7), "doubleclick.net",
                           "tracker3.net"])
        path = "/".join(rnd.choice(parts) + rnd.choice(["", "-1-", str(i), ".gif", "-x-banner.png"])
                        for _ in range(rnd.randint(1, 4)))
        url = f"https://{host}/{path}"
        src = rnd.choice(["", "site1.com", "safe.site1.com", "news.example", host])
        t = rnd.choice(types)
        assert e.should_block(url, host, src, t) == reference_should_block(e, url, host, src, t), (url, src, t)


def test_case_insensitive_unless_match_case():
    e = eng("||Example.COM^", "/AdServer/*", "/AdBanner/*$match-case")
    assert e.should_block("HTTPS://EXAMPLE.com/X", "EXAMPLE.com", "NEWS.example", F.IMAGE)
    assert blocks(e, "https://x.org/adserver/1")
    assert blocks(e, "https://x.org/ADSERVER/1")
    assert blocks(e, "https://x.org/AdBanner/1")
    assert not blocks(e, "https://x.org/adbanner/1")


def test_registrable_and_any_match():
    assert F.registrable("a.b.example.co.uk") == "example.co.uk"
    assert F.registrable("www.example.com") == "example.com"
    assert F.registrable("example.com") == "example.com"
    assert F.registrable("1.2.3.4") == "1.2.3.4"
    assert F.registrable("x.y.com.au") == "y.com.au"
    assert F.registrable("x.y.de") == "y.de"
    assert F.any_match(("a.com",), "a.com") and F.any_match(("a.com",), "x.a.com")
    assert not F.any_match(("a.com",), "xa.com")


def test_pick_token():
    assert F.pick_token("||ads.com/allowed^") == "allowed"
    assert F.pick_token("/ads/*/banner.") == "banner"
    assert F.pick_token("|http://") is None
    assert F.pick_token("adframe") is None              # touches both open ends
    assert F.pick_token("||www.com^") is None


def test_builtin_list():
    e = eng(*F.BUILT_IN)
    assert blocks(e, "https://stats.g.doubleclick.net/r/collect")
    assert blocks(e, "https://www.facebook.com/tr?id=1", source="shop.example")
    assert not blocks(e, "https://www.facebook.com/profile", source="shop.example")
    assert blocks(e, "https://js-agent.newrelic.com/x.js", source="shop.example", rtype=F.SCRIPT)
    assert not blocks(e, "https://js-agent.newrelic.com/x.js", source="newrelic.com", rtype=F.SCRIPT)


# ---------------------------------------------------------- performance ---

def synthetic_rules(n=60000, seed=7):
    rnd = random.Random(seed)
    words = ["ad", "banner", "track", "pixel", "beacon", "promo", "sponsor", "stat", "metric", "click"]
    out = []
    for i in range(n):
        k = i % 10
        w = rnd.choice(words)
        if k < 6:
            out.append(f"||{words[(i // 10) % 10]}{i}.tracker{i % 97}.net^")
        elif k == 6:
            out.append(f"/{w}{i}/img^$image")
        elif k == 7:
            out.append(f"||cdn{i}.net/{w}.js^$third-party,script")
        elif k == 8:
            out.append(f"/{w}-{i}-*.gif$domain=site{i % 50}.com|~safe.site{i % 50}.com")
        else:
            out.append(f"@@||ok{i}.net/{w}^")
    return out


def test_performance_60k_rules_10k_lookups():
    rules = synthetic_rules()
    t0 = time.perf_counter()
    e = FilterEngine.from_lines(rules)
    build = time.perf_counter() - t0
    assert e.count == 60000
    rnd = random.Random(1)
    words = ["ad", "banner", "track", "pixel", "beacon", "promo", "sponsor", "stat", "metric", "click"]
    urls = []
    for i in range(10000):
        k = i % 4
        if k == 0:
            n = rnd.randrange(0, 60000, 10)
            urls.append((f"https://cdn.{words[(n // 10) % 10]}{n}.tracker{n % 97}.net/x.js?v={i}", F.SCRIPT))
        elif k == 1:
            urls.append((f"https://www.news{i}.com/articles/2026/12/story-{i}.html?utm={i}", F.SUBDOCUMENT))
        elif k == 2:
            urls.append((f"https://img.cdn{i}.org/banner{i}/img/photo.jpg", F.IMAGE))
        else:
            urls.append((f"https://static.site{i % 50}.com/promo-{i}-1.gif", F.IMAGE))
    hosts = [u.split("/")[2] for u, _t in urls]
    t0 = time.perf_counter()
    hits = 0
    for (u, t), h in zip(urls, hosts):
        if e.should_block(u, h, "www.reader.example", t):
            hits += 1
    lookups = time.perf_counter() - t0
    print(f"build {build:.2f}s, 10k lookups {lookups * 1000:.0f} ms, {hits} blocked")
    assert hits > 2000
    assert lookups < 0.5, f"10k lookups took {lookups:.2f}s"
    assert build < 10


if __name__ == "__main__":
    import pytest
    sys.exit(pytest.main([__file__, "-q", "-s"]))
