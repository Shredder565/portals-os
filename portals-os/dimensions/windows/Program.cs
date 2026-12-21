using Microsoft.Web.WebView2.Core;

namespace Dimensions;

static class Program
{
    [STAThread]
    static void Main()
    {
        ApplicationConfiguration.Initialize();
        App.Start();
        new BrowserForm(false).Show();
        Application.Run(); // exits when the last window closes (see BrowserForm)
    }
}

/// <summary>State shared by every window.</summary>
static class App
{
    public const string SearchUrl = "https://search.brave.com/search?q=";

    public static readonly string DataDir = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Dimensions");

    public static volatile FilterEngine Engine = FilterEngine.FromLines(BuiltIn.Rules);

    /// <summary>Sites where the user switched blocking off. Saved to disk.</summary>
    public static readonly HashSet<string> ShieldsOff = new(StringComparer.OrdinalIgnoreCase);

    /// <summary>Hosts the user agreed to load over plain HTTP. Kept for this run only.</summary>
    public static readonly HashSet<string> HttpAllowed = new(StringComparer.OrdinalIgnoreCase);

    public static int OpenWindows;

    static Task<CoreWebView2Environment>? _env;
    static string ShieldsFile => Path.Combine(DataDir, "shields-off.txt");

    /// <summary>One browser environment for all tabs, so they share processes.</summary>
    public static Task<CoreWebView2Environment> Env => _env ??= CoreWebView2Environment.CreateAsync(
        null,
        Path.Combine(DataDir, "profile"),
        // Best effort: asks the engine to refuse third-party cookies. Ignored if unsupported.
        new CoreWebView2EnvironmentOptions("--test-third-party-cookie-phaseout")
        {
            AreBrowserExtensionsEnabled = true,
        });

    static readonly HashSet<string> _extensionsLoadedFor = new();

    /// <summary>
    /// Loads every unpacked extension in the "extensions" folder next to the
    /// program into the given profile. Runs once per profile.
    /// </summary>
    public static async Task LoadExtensionsAsync(CoreWebView2Profile profile)
    {
        var key = profile.ProfileName + "|" + profile.IsInPrivateModeEnabled;
        if (!_extensionsLoadedFor.Add(key)) return;
        var root = Path.Combine(AppContext.BaseDirectory, "extensions");
        if (!Directory.Exists(root)) return;
        foreach (var dir in Directory.GetDirectories(root))
        {
            if (!File.Exists(Path.Combine(dir, "manifest.json"))) continue;
            try { await profile.AddBrowserExtensionAsync(dir); }
            catch { /* one bad extension must not stop the browser */ }
        }
    }

    public static void Start()
    {
        Directory.CreateDirectory(DataDir);
        try
        {
            if (File.Exists(ShieldsFile))
                foreach (var l in File.ReadAllLines(ShieldsFile))
                    if (l.Trim().Length > 0) ShieldsOff.Add(l.Trim());
        }
        catch { }
        Task.Run(LoadListsAsync);
    }

    public static void SaveShields()
    {
        try { File.WriteAllLines(ShieldsFile, ShieldsOff); } catch { }
    }

    static readonly (string File, string Url)[] Lists =
    {
        ("easylist.txt", "https://easylist.to/easylist/easylist.txt"),
        ("easyprivacy.txt", "https://easylist.to/easylist/easyprivacy.txt"),
    };

    static async Task LoadListsAsync()
    {
        var dir = Path.Combine(DataDir, "lists");
        Directory.CreateDirectory(dir);

        void Rebuild()
        {
            IEnumerable<string> lines = BuiltIn.Rules;
            foreach (var (file, _) in Lists)
            {
                var p = Path.Combine(dir, file);
                if (File.Exists(p)) lines = lines.Concat(File.ReadLines(p));
            }
            try { Engine = FilterEngine.FromLines(lines); } catch { }
        }

        if (Lists.Any(l => File.Exists(Path.Combine(dir, l.File)))) Rebuild();

        bool changed = false;
        using var http = new HttpClient { Timeout = TimeSpan.FromSeconds(60) };
        foreach (var (file, url) in Lists)
        {
            var path = Path.Combine(dir, file);
            if (File.Exists(path) && DateTime.UtcNow - File.GetLastWriteTimeUtc(path) < TimeSpan.FromDays(4))
                continue;
            try
            {
                var text = await http.GetStringAsync(url);
                if (text.Length < 10_000) continue; // not a real list
                var tmp = path + ".tmp";
                await File.WriteAllTextAsync(tmp, text);
                File.Move(tmp, path, true);
                changed = true;
            }
            catch { /* offline: keep whatever is cached */ }
        }
        if (changed) Rebuild();
    }
}

/// <summary>A small starter list so blocking works before the full lists download.</summary>
static class BuiltIn
{
    public static readonly string[] Rules =
    {
        "||doubleclick.net^", "||googlesyndication.com^", "||googleadservices.com^",
        "||google-analytics.com^", "||googletagmanager.com^", "||googletagservices.com^",
        "||adservice.google.com^", "||amazon-adsystem.com^", "||adnxs.com^", "||criteo.com^",
        "||criteo.net^", "||taboola.com^", "||outbrain.com^", "||scorecardresearch.com^",
        "||quantserve.com^", "||rubiconproject.com^", "||pubmatic.com^", "||openx.net^",
        "||moatads.com^", "||adsrvr.org^", "||hotjar.com^", "||mixpanel.com^",
        "||segment.io^", "||fullstory.com^", "||chartbeat.com^", "||newrelic.com^$third-party",
        "||facebook.com/tr^", "||connect.facebook.net^$third-party",
        "||analytics.twitter.com^", "||ads-twitter.com^", "||bat.bing.com^",
    };
}
