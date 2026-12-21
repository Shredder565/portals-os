using System.Net;
using System.Text;
using System.Text.RegularExpressions;

namespace Dimensions;

// An independent implementation of the public Adblock Plus / EasyList network
// filter syntax. Cosmetic (element hiding) rules are ignored.

[Flags]
enum ResType
{
    None = 0,
    Script = 1, Image = 2, Stylesheet = 4, Xhr = 8, Subdocument = 16,
    Font = 32, Media = 64, WebSocket = 128, Ping = 256, Other = 512,
    All = 1023,
}

static class Domains
{
    /// <summary>True when host is d or a subdomain of d, for any d in list.</summary>
    public static bool AnyMatch(string[] list, string host)
    {
        foreach (var d in list)
        {
            if (host.Length == d.Length) { if (host == d) return true; }
            else if (host.Length > d.Length && host[host.Length - d.Length - 1] == '.'
                     && host.EndsWith(d, StringComparison.Ordinal)) return true;
        }
        return false;
    }

    /// <summary>Approximate "site" of a host (example.com, example.co.uk).</summary>
    public static string Registrable(string host)
    {
        var parts = host.Split('.');
        if (parts.Length <= 2 || IPAddress.TryParse(host, out _)) return host;
        string tld = parts[^1], sld = parts[^2];
        bool twoLevel = tld.Length == 2 &&
            sld is "co" or "com" or "org" or "net" or "gov" or "ac" or "edu" or "ne" or "or";
        int take = Math.Min(twoLevel ? 3 : 2, parts.Length);
        return string.Join('.', parts[^take..]);
    }
}

sealed class Rule
{
    public string Pattern = "";
    public bool MatchCase, Important;
    public ResType Types = ResType.All;
    public sbyte Party;                 // 0 any, 1 third-party only, -1 first-party only
    public string[]? Include, Exclude;  // $domain= restrictions on the page's host
    Regex? _re;
    bool _bad;

    public bool Matches(string url, string sourceHost, bool thirdParty, ResType type)
    {
        if ((Types & type) == 0) return false;
        if (Party == 1 && !thirdParty) return false;
        if (Party == -1 && thirdParty) return false;
        if (Include != null && !Domains.AnyMatch(Include, sourceHost)) return false;
        if (Exclude != null && Domains.AnyMatch(Exclude, sourceHost)) return false;
        if (_bad) return false;
        if (_re == null)
        {
            // Compiled on first use only; most rules are never reached.
            try
            {
                var o = RegexOptions.CultureInvariant | RegexOptions.NonBacktracking;
                if (!MatchCase) o |= RegexOptions.IgnoreCase;
                _re = new Regex(ToRegex(Pattern), o);
            }
            catch { _bad = true; return false; }
        }
        return _re.IsMatch(url);
    }

    static string ToRegex(string p)
    {
        var sb = new StringBuilder(p.Length + 48);
        int i = 0, n = p.Length;
        if (p.StartsWith("||", StringComparison.Ordinal))
        {
            sb.Append(@"^[a-z][a-z0-9+.\-]*://(?:[^/?#]*\.)?");
            i = 2;
        }
        else if (p.StartsWith('|'))
        {
            sb.Append('^');
            i = 1;
        }
        bool endAnchor = n > i && p[n - 1] == '|';
        if (endAnchor) n--;
        for (; i < n; i++)
        {
            char c = p[i];
            if (c == '*') sb.Append(".*");
            else if (c == '^') sb.Append(@"(?:[^\w\-.%]|$)");
            else sb.Append(Regex.Escape(c.ToString()));
        }
        if (endAnchor) sb.Append('$');
        return sb.ToString();
    }
}

sealed class FilterEngine
{
    // Plain "||host^" rules, the bulk of the tracker list, cost one set entry each.
    readonly HashSet<string> _hosts = new(StringComparer.Ordinal);
    // Everything else is indexed by one literal token that must appear in the URL.
    readonly Dictionary<string, List<Rule>> _block = new(StringComparer.Ordinal);
    readonly Dictionary<string, List<Rule>> _allow = new(StringComparer.Ordinal);
    readonly List<Rule> _blockAny = new(), _allowAny = new();

    public int Count { get; private set; }

    public static FilterEngine FromLines(IEnumerable<string> lines)
    {
        var e = new FilterEngine();
        foreach (var l in lines)
        {
            try { e.Add(l); } catch { /* skip a malformed line */ }
        }
        return e;
    }

    public bool ShouldBlock(string url, string requestHost, string sourceHost, ResType type)
    {
        requestHost = requestHost.ToLowerInvariant();
        sourceHost = sourceHost.ToLowerInvariant();
        bool third = sourceHost.Length > 0 &&
                     Domains.Registrable(requestHost) != Domains.Registrable(sourceHost);
        string lower = url.ToLowerInvariant();

        bool hostHit = false;
        for (var h = requestHost; ;)
        {
            if (_hosts.Contains(h)) { hostHit = true; break; }
            int dot = h.IndexOf('.');
            if (dot < 0) break;
            h = h[(dot + 1)..];
        }

        Rule? hit = hostHit ? null : Find(_block, _blockAny, url, lower, sourceHost, third, type);
        if (!hostHit && hit == null) return false;
        if (hit is { Important: true }) return true;
        return Find(_allow, _allowAny, url, lower, sourceHost, third, type) == null;
    }

    static Rule? Find(Dictionary<string, List<Rule>> index, List<Rule> any,
                      string url, string lower, string sourceHost, bool third, ResType type)
    {
        int n = lower.Length, i = 0;
        while (i < n)
        {
            if (!IsTok(lower[i])) { i++; continue; }
            int s = i;
            while (i < n && IsTok(lower[i])) i++;
            if (index.TryGetValue(lower[s..i], out var list))
                foreach (var r in list)
                    if (r.Matches(url, sourceHost, third, type)) return r;
        }
        foreach (var r in any)
            if (r.Matches(url, sourceHost, third, type)) return r;
        return null;
    }

    static bool IsTok(char c) => (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '%';

    void Add(string line)
    {
        line = line.Trim();
        if (line.Length < 4 || line[0] == '!' || line[0] == '[') return;
        // Cosmetic and scriptlet rules.
        if (line.Contains("##") || line.Contains("#@#") || line.Contains("#?#") ||
            line.Contains("#$#") || line.Contains("#%#")) return;

        bool exception = line.StartsWith("@@", StringComparison.Ordinal);
        if (exception) line = line[2..];

        string pattern = line, options = "";
        int d = line.LastIndexOf('$');
        if (d >= 0 && d < line.Length - 1 && LooksLikeOptions(line.AsSpan(d + 1)))
        {
            pattern = line[..d];
            options = line[(d + 1)..];
        }
        if (pattern.Length > 1 && pattern[0] == '/' && pattern[^1] == '/') return; // regex rules

        var rule = new Rule();
        ResType inc = ResType.None, exc = ResType.None;
        foreach (var raw in options.Split(',', StringSplitOptions.RemoveEmptyEntries))
        {
            var o = raw;
            bool neg = o[0] == '~';
            if (neg) o = o[1..];
            string val = "";
            int eq = o.IndexOf('=');
            if (eq >= 0) { val = o[(eq + 1)..]; o = o[..eq]; }
            switch (o.ToLowerInvariant())
            {
                case "third-party": case "3p": rule.Party = (sbyte)(neg ? -1 : 1); break;
                case "first-party": case "1p": rule.Party = (sbyte)(neg ? 1 : -1); break;
                case "match-case": rule.MatchCase = true; break;
                case "important": rule.Important = true; break;
                case "all": inc |= ResType.All; break;
                case "domain":
                case "from":
                    {
                        List<string> yes = new(), no = new();
                        foreach (var part in val.Split('|', StringSplitOptions.RemoveEmptyEntries))
                        {
                            if (part.Contains('*') || part.Contains('/')) return; // unsupported form
                            if (part[0] == '~') no.Add(part[1..].ToLowerInvariant());
                            else yes.Add(part.ToLowerInvariant());
                        }
                        if (yes.Count > 0) rule.Include = yes.ToArray();
                        if (no.Count > 0) rule.Exclude = no.ToArray();
                        break;
                    }
                default:
                    {
                        var t = TypeOf(o);
                        if (t == ResType.None) return; // an option we don't implement: drop the rule
                        if (neg) exc |= t; else inc |= t;
                        break;
                    }
            }
        }
        rule.Types = inc != ResType.None ? inc : ResType.All & ~exc;
        if (rule.Types == ResType.None) return;

        pattern = pattern.Trim('*');
        if (pattern.Length < 3) return; // too broad to apply safely

        if (!exception && options.Length == 0 && IsPlainHost(pattern))
        {
            _hosts.Add(pattern[2..^1].ToLowerInvariant());
            Count++;
            return;
        }

        rule.Pattern = pattern;
        var token = PickToken(pattern.ToLowerInvariant());
        if (token == null) (exception ? _allowAny : _blockAny).Add(rule);
        else
        {
            var index = exception ? _allow : _block;
            if (!index.TryGetValue(token, out var list)) index[token] = list = new List<Rule>(1);
            list.Add(rule);
        }
        Count++;
    }

    static bool LooksLikeOptions(ReadOnlySpan<char> s)
    {
        foreach (char c in s)
            if (!(char.IsAsciiLetterOrDigit(c) || c is '~' or '=' or ',' or '.' or '|' or '_' or '-' or '*'))
                return false;
        return true;
    }

    static bool IsPlainHost(string p)
    {
        if (p.Length < 6 || !p.StartsWith("||", StringComparison.Ordinal) || p[^1] != '^') return false;
        bool dot = false;
        for (int i = 2; i < p.Length - 1; i++)
        {
            char c = p[i];
            if (c == '.') dot = true;
            else if (!(char.IsAsciiLetterOrDigit(c) || c == '-')) return false;
        }
        return dot;
    }

    /// <summary>
    /// The longest literal run in the pattern that is certain to appear as a
    /// whole token in any URL the rule matches. Runs touching a wildcard or the
    /// open ends of the pattern might be only part of a token, so they don't count.
    /// </summary>
    static string? PickToken(string p)
    {
        string? best = null;
        int n = p.Length, i = 0;
        while (i < n)
        {
            if (!IsTok(p[i])) { i++; continue; }
            int s = i;
            while (i < n && IsTok(p[i])) i++;
            bool leftOk = s > 0 && p[s - 1] != '*';
            bool rightOk = i < n && p[i] != '*';
            if (!leftOk || !rightOk) continue;
            var t = p[s..i];
            if (t is "http" or "https" or "www" or "com") continue;
            if (best == null || t.Length > best.Length) best = t;
        }
        return best;
    }

    static ResType TypeOf(string o) => o.ToLowerInvariant() switch
    {
        "script" => ResType.Script,
        "image" => ResType.Image,
        "stylesheet" or "css" => ResType.Stylesheet,
        "xmlhttprequest" or "xhr" => ResType.Xhr,
        "subdocument" or "frame" => ResType.Subdocument,
        "font" => ResType.Font,
        "media" => ResType.Media,
        "websocket" => ResType.WebSocket,
        "ping" or "beacon" => ResType.Ping,
        "other" or "object" => ResType.Other,
        _ => ResType.None,
    };
}
