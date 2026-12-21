"""The Dimensions ad and tracker blocker: a port of the Windows version's FilterEngine.cs.

An independent implementation of the public Adblock Plus / EasyList network
filter syntax. Cosmetic (element hiding) rules are ignored.

Supported, exactly as the C# version handles them:
  ||domain^       domain anchor (the host or any subdomain), ^ separator
  |start  end|    start / end anchors, * wildcards
  @@rule          exceptions; $important beats exceptions
  $third-party $3p $first-party $1p (and ~ negations), $match-case,
  $domain=a.com|~b.com (also $from=), $all, resource types
  ($script $image $stylesheet/$css $xmlhttprequest/$xhr $subdocument/$frame
  $font $media $websocket $ping/$beacon $other/$object, and ~negations).
A rule with any other option is dropped (it might block too much), and so
are /regex/ rules and rules shorter than three characters.

Speed: plain "||host^" rules (most of the tracker lists) are one set entry;
every other rule is indexed by one literal token it needs in the URL, so a
request only tries the few rules whose token occurs in it. Regular
expressions are compiled on first use only.
"""
import ipaddress
import re

# ResType flags
NONE = 0
SCRIPT = 1
IMAGE = 2
STYLESHEET = 4
XHR = 8
SUBDOCUMENT = 16
FONT = 32
MEDIA = 64
WEBSOCKET = 128
PING = 256
OTHER = 512
ALL = 1023

_TYPES = {
    "script": SCRIPT,
    "image": IMAGE,
    "stylesheet": STYLESHEET, "css": STYLESHEET,
    "xmlhttprequest": XHR, "xhr": XHR,
    "subdocument": SUBDOCUMENT, "frame": SUBDOCUMENT,
    "font": FONT,
    "media": MEDIA,
    "websocket": WEBSOCKET,
    "ping": PING, "beacon": PING,
    "other": OTHER, "object": OTHER,
}

_TWO_LEVEL_SLD = {"co", "com", "org", "net", "gov", "ac", "edu", "ne", "or"}
_TOKEN_RE = re.compile(r"[a-z0-9%]+")
_OPTION_CHARS = re.compile(r"[A-Za-z0-9~=,.|_\-*]*\Z")
_COSMETIC = ("##", "#@#", "#?#", "#$#", "#%#")
_SKIP_TOKENS = {"http", "https", "www", "com"}


def type_of(option):
    return _TYPES.get(option.lower(), NONE)


# ------------------------------------------------------------------ domains ---

def any_match(domains, host):
    """True when host is d or a subdomain of d, for any d in domains."""
    for d in domains:
        if host == d:
            return True
        if len(host) > len(d) and host.endswith(d) and host[-len(d) - 1] == ".":
            return True
    return False


def _is_ip(host):
    try:
        ipaddress.ip_address(host.strip("[]"))
        return True
    except ValueError:
        return False


_reg_cache = {}


def registrable(host):
    """Approximate "site" of a host (example.com, example.co.uk)."""
    r = _reg_cache.get(host)
    if r is not None:
        return r
    parts = host.split(".")
    if len(parts) <= 2 or _is_ip(host):
        r = host
    else:
        tld, sld = parts[-1], parts[-2]
        two_level = len(tld) == 2 and sld in _TWO_LEVEL_SLD
        take = min(3 if two_level else 2, len(parts))
        r = ".".join(parts[-take:])
    if len(_reg_cache) > 4096:
        _reg_cache.clear()
    _reg_cache[host] = r
    return r


# -------------------------------------------------------------------- rules ---

def to_regex(p):
    """Pattern -> regular expression source (same translation as the C#)."""
    out = []
    i, n = 0, len(p)
    if p.startswith("||"):
        out.append(r"^[a-z][a-z0-9+.\-]*://(?:[^/?#]*\.)?")
        i = 2
    elif p.startswith("|"):
        out.append("^")
        i = 1
    end_anchor = n > i and p[n - 1] == "|"
    if end_anchor:
        n -= 1
    while i < n:
        c = p[i]
        if c == "*":
            out.append(".*")
        elif c == "^":
            out.append(r"(?:[^\w\-.%]|$)")
        else:
            out.append(re.escape(c))
        i += 1
    if end_anchor:
        out.append("$")
    return "".join(out)


class Rule:
    __slots__ = ("pattern", "match_case", "important", "types", "party",
                 "include", "exclude", "_re", "_bad")

    def __init__(self):
        self.pattern = ""
        self.match_case = False
        self.important = False
        self.types = ALL
        self.party = 0          # 0 any, 1 third-party only, -1 first-party only
        self.include = None     # $domain= restrictions on the page's host
        self.exclude = None
        self._re = None
        self._bad = False

    def matches(self, url, source_host, third_party, rtype):
        if not (self.types & rtype):
            return False
        if self.party == 1 and not third_party:
            return False
        if self.party == -1 and third_party:
            return False
        if self.include is not None and not any_match(self.include, source_host):
            return False
        if self.exclude is not None and any_match(self.exclude, source_host):
            return False
        if self._bad:
            return False
        if self._re is None:
            # Compiled on first use only; most rules are never reached.
            try:
                self._re = re.compile(to_regex(self.pattern),
                                      0 if self.match_case else re.IGNORECASE).search
            except re.error:
                self._bad = True
                return False
        return self._re(url) is not None

    def __repr__(self):
        return f"Rule({self.pattern!r})"


def _looks_like_options(s):
    return _OPTION_CHARS.match(s) is not None


def _is_plain_host(p):
    if len(p) < 6 or not p.startswith("||") or p[-1] != "^":
        return False
    dot = False
    for c in p[2:-1]:
        if c == ".":
            dot = True
        elif not (c.isascii() and (c.isalnum() or c == "-")):
            return False
    return dot


def _is_tok(c):
    return ("a" <= c <= "z") or ("0" <= c <= "9") or c == "%"


def token_candidates(p):
    """Literal runs of the (lower-case) pattern that are certain to appear as
    a whole token in any URL the rule matches. Runs touching a wildcard or
    the open ends of the pattern might be only part of a token, so they
    don't count."""
    out = []
    n, i = len(p), 0
    while i < n:
        if not _is_tok(p[i]):
            i += 1
            continue
        s = i
        while i < n and _is_tok(p[i]):
            i += 1
        left_ok = s > 0 and p[s - 1] != "*"
        right_ok = i < n and p[i] != "*"
        if left_ok and right_ok and p[s:i] not in _SKIP_TOKENS:
            out.append(p[s:i])
    return out


def pick_token(p):
    """The C# PickToken: the longest candidate (first one on a tie)."""
    best = None
    n, i = len(p), 0
    while i < n:
        if not _is_tok(p[i]):
            i += 1
            continue
        s = i
        while i < n and _is_tok(p[i]):
            i += 1
        left_ok = s > 0 and p[s - 1] != "*"
        right_ok = i < n and p[i] != "*"
        if not left_ok or not right_ok:
            continue
        t = p[s:i]
        if t in _SKIP_TOKENS:
            continue
        if best is None or len(t) > len(best):
            best = t
    return best


class FilterEngine:
    def __init__(self):
        # Plain "||host^" rules, the bulk of the tracker list, cost one set entry each.
        self._hosts = set()
        # Everything else is indexed by one literal token that must appear in the URL.
        # (The C# takes the longest token; any required token gives the same
        # matches, so here the one with the fewest rules so far is used, which
        # keeps the lists a request has to walk short.)
        self._block = {}
        self._allow = {}
        self._block_any = []
        self._allow_any = []
        # $important rules are looked at first, so one always wins over @@
        # exceptions whichever other rule also matches.
        self._important = {}
        self._important_any = []
        self.count = 0

    @classmethod
    def from_lines(cls, lines):
        e = cls()
        add = e.add
        for line in lines:
            try:
                add(line)
            except Exception:  # noqa: BLE001 - skip a malformed line
                pass
        return e

    # ------------------------------------------------------------ matching ---
    def should_block(self, url, request_host, source_host, rtype):
        request_host = request_host.lower()
        source_host = source_host.lower()
        third = bool(source_host) and registrable(request_host) != registrable(source_host)
        lower = url.lower()

        host_hit = False
        hosts = self._hosts
        h = request_host
        while True:
            if h in hosts:
                host_hit = True
                break
            dot = h.find(".")
            if dot < 0:
                break
            h = h[dot + 1:]

        tokens = None
        if self._important or self._important_any:
            tokens = _TOKEN_RE.findall(lower)
            if self._find(self._important, self._important_any, tokens, url, source_host, third, rtype):
                return True
        if not host_hit:
            if tokens is None and self._block:
                tokens = _TOKEN_RE.findall(lower)
            if self._find(self._block, self._block_any, tokens, url, source_host, third, rtype) is None:
                return False
        if not (self._allow or self._allow_any):
            return True
        if tokens is None:
            tokens = _TOKEN_RE.findall(lower)
        return self._find(self._allow, self._allow_any, tokens, url, source_host, third, rtype) is None

    @staticmethod
    def _find(index, any_list, tokens, url, source_host, third, rtype):
        if index and tokens:
            get = index.get
            seen = None
            for tok in tokens:
                rules = get(tok)
                if rules is not None:
                    if seen is None:
                        seen = set()
                    elif tok in seen:
                        continue
                    seen.add(tok)
                    for r in rules:
                        if r.types & rtype and r.matches(url, source_host, third, rtype):
                            return r
        for r in any_list:
            if r.types & rtype and r.matches(url, source_host, third, rtype):
                return r
        return None

    # -------------------------------------------------------------- parsing ---
    def add(self, line):
        line = line.strip()
        if len(line) < 4 or line[0] == "!" or line[0] == "[":
            return
        # Cosmetic and scriptlet rules.
        for c in _COSMETIC:
            if c in line:
                return

        exception = line.startswith("@@")
        if exception:
            line = line[2:]

        pattern, options = line, ""
        d = line.rfind("$")
        if 0 <= d < len(line) - 1 and _looks_like_options(line[d + 1:]):
            pattern = line[:d]
            options = line[d + 1:]
        if len(pattern) > 1 and pattern[0] == "/" and pattern[-1] == "/":
            return  # regex rules

        rule = Rule()
        inc = exc = NONE
        for raw in options.split(","):
            if not raw:
                continue
            o = raw
            neg = o[0] == "~"
            if neg:
                o = o[1:]
            val = ""
            eq = o.find("=")
            if eq >= 0:
                val = o[eq + 1:]
                o = o[:eq]
            name = o.lower()
            if name in ("third-party", "3p"):
                rule.party = -1 if neg else 1
            elif name in ("first-party", "1p"):
                rule.party = 1 if neg else -1
            elif name == "match-case":
                rule.match_case = True
            elif name == "important":
                rule.important = True
            elif name == "all":
                inc |= ALL
            elif name in ("domain", "from"):
                yes, no = [], []
                for part in val.split("|"):
                    if not part:
                        continue
                    if "*" in part or "/" in part:
                        return  # unsupported form
                    if part[0] == "~":
                        no.append(part[1:].lower())
                    else:
                        yes.append(part.lower())
                if yes:
                    rule.include = tuple(yes)
                if no:
                    rule.exclude = tuple(no)
            else:
                t = type_of(o)
                if t == NONE:
                    return  # an option we don't implement: drop the rule
                if neg:
                    exc |= t
                else:
                    inc |= t
        rule.types = inc if inc != NONE else (ALL & ~exc)
        if rule.types == NONE:
            return

        pattern = pattern.strip("*")
        if len(pattern) < 3:
            return  # too broad to apply safely

        if not exception and not options and _is_plain_host(pattern):
            self._hosts.add(pattern[2:-1].lower())
            self.count += 1
            return

        rule.pattern = pattern
        if exception:
            index, any_list = self._allow, self._allow_any
        elif rule.important:
            index, any_list = self._important, self._important_any
        else:
            index, any_list = self._block, self._block_any
        cands = token_candidates(pattern.lower())
        if not cands:
            any_list.append(rule)
        else:
            # fewest rules so far; on a tie the longest (then the first), as in the C#
            token = min(cands, key=lambda t: (len(index.get(t, ())), -len(t)))
            lst = index.get(token)
            if lst is None:
                index[token] = [rule]
            else:
                lst.append(rule)
        self.count += 1


# A small starter list so blocking works before the full lists download.
BUILT_IN = (
    "||doubleclick.net^", "||googlesyndication.com^", "||googleadservices.com^",
    "||google-analytics.com^", "||googletagmanager.com^", "||googletagservices.com^",
    "||adservice.google.com^", "||amazon-adsystem.com^", "||adnxs.com^", "||criteo.com^",
    "||criteo.net^", "||taboola.com^", "||outbrain.com^", "||scorecardresearch.com^",
    "||quantserve.com^", "||rubiconproject.com^", "||pubmatic.com^", "||openx.net^",
    "||moatads.com^", "||adsrvr.org^", "||hotjar.com^", "||mixpanel.com^",
    "||segment.io^", "||fullstory.com^", "||chartbeat.com^", "||newrelic.com^$third-party",
    "||facebook.com/tr^", "||connect.facebook.net^$third-party",
    "||analytics.twitter.com^", "||ads-twitter.com^", "||bat.bing.com^",
)
