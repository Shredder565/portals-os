using Microsoft.Web.WebView2.Core;
using Microsoft.Web.WebView2.WinForms;

namespace Dimensions;

sealed class Tab
{
    public readonly WebView2 Web;
    public readonly TabPage Page;
    public string TopHost = "";
    public int Blocked;
    public readonly HashSet<string> FrameUrls = new(StringComparer.Ordinal);
    // HTTPS upgrade bookkeeping
    public string? UpgradedFrom;
    public bool ExpectUpgradeNav;
    public ulong? UpgradeNavId;

    public Tab(WebView2 web, TabPage page) { Web = web; Page = page; }
}

sealed class BrowserForm : Form
{
    readonly bool _private;
    readonly TabControl _tabs = new() { Dock = DockStyle.Fill };
    readonly TextBox _address = new() { Dock = DockStyle.Fill, Font = new Font("Segoe UI", 10.5f) };
    readonly Button _back, _forward, _reload, _shield, _newTab, _newPrivate;
    CoreWebView2Environment? _env;
    Keys _lastKey;
    long _lastKeyAt;

    public BrowserForm(bool isPrivate)
    {
        _private = isPrivate;
        Text = isPrivate ? "Dimensions (Private)" : "Dimensions";
        Width = 1200;
        Height = 800;
        StartPosition = FormStartPosition.WindowsDefaultLocation;
        App.OpenWindows++;

        _back = MakeButton("←", (_, _) => { if (Cur?.Web.CoreWebView2?.CanGoBack == true) Cur.Web.CoreWebView2.GoBack(); });
        _forward = MakeButton("→", (_, _) => { if (Cur?.Web.CoreWebView2?.CanGoForward == true) Cur.Web.CoreWebView2.GoForward(); });
        _reload = MakeButton("⟳", (_, _) => Cur?.Web.CoreWebView2?.Reload());
        _shield = MakeButton("Shields on · 0", (_, _) => ToggleShields());
        _newTab = MakeButton("+ Tab", (_, _) => _ = AddTab(null));
        _newPrivate = MakeButton("Private window", (_, _) => new BrowserForm(true).Show());

        var bar = new TableLayoutPanel
        {
            Dock = DockStyle.Top,
            AutoSize = true,
            ColumnCount = 7,
            RowCount = 1,
            Padding = new Padding(4),
            BackColor = isPrivate ? Color.FromArgb(45, 35, 70) : SystemColors.Control,
        };
        for (int i = 0; i < 7; i++)
            bar.ColumnStyles.Add(i == 3 ? new ColumnStyle(SizeType.Percent, 100) : new ColumnStyle(SizeType.AutoSize));
        bar.Controls.Add(_back, 0, 0);
        bar.Controls.Add(_forward, 1, 0);
        bar.Controls.Add(_reload, 2, 0);
        bar.Controls.Add(_address, 3, 0);
        bar.Controls.Add(_shield, 4, 0);
        bar.Controls.Add(_newTab, 5, 0);
        bar.Controls.Add(_newPrivate, 6, 0);
        _address.Margin = new Padding(6, 5, 6, 3);

        Controls.Add(_tabs);
        Controls.Add(bar);

        _address.KeyDown += (_, e) =>
        {
            if (e.KeyCode != Keys.Enter) return;
            e.SuppressKeyPress = true;
            Go(_address.Text);
        };
        _address.Enter += (_, _) => BeginInvoke(_address.SelectAll);
        _tabs.SelectedIndexChanged += (_, _) => OnTabSwitched();
        _tabs.MouseUp += (_, e) =>
        {
            if (e.Button != MouseButtons.Middle) return;
            for (int i = 0; i < _tabs.TabCount; i++)
                if (_tabs.GetTabRect(i).Contains(e.Location) && _tabs.TabPages[i].Tag is Tab t) { CloseTab(t); break; }
        };
        FormClosed += (_, _) =>
        {
            foreach (TabPage p in _tabs.TabPages) (p.Tag as Tab)?.Web.Dispose();
            if (--App.OpenWindows <= 0) Application.ExitThread();
        };
        Shown += (_, _) => { _ = AddTab(null); _address.Focus(); };
    }

    Tab? Cur => _tabs.SelectedTab?.Tag as Tab;

    Button MakeButton(string text, EventHandler onClick)
    {
        var b = new Button
        {
            Text = text,
            AutoSize = true,
            AutoSizeMode = AutoSizeMode.GrowAndShrink,
            FlatStyle = FlatStyle.System,
            Margin = new Padding(2),
            Padding = new Padding(4, 2, 4, 2),
            TabStop = false,
        };
        b.Click += onClick;
        return b;
    }

    // ---------------------------------------------------------------- tabs

    async Task<Tab?> AddTab(string? url)
    {
        var web = new WebView2 { Dock = DockStyle.Fill };
        var page = new TabPage("New tab");
        page.Controls.Add(web);
        var tab = new Tab(web, page);
        page.Tag = tab;
        _tabs.TabPages.Add(page);
        _tabs.SelectedTab = page;

        try
        {
            _env ??= await App.Env;
            var options = _env.CreateCoreWebView2ControllerOptions();
            options.IsInPrivateModeEnabled = _private;
            await web.EnsureCoreWebView2Async(_env, options);
        }
        catch (Exception ex)
        {
            MessageBox.Show(this,
                "Dimensions needs the Microsoft Edge WebView2 Runtime, which could not be started.\n\n" + ex.Message,
                "Dimensions", MessageBoxButtons.OK, MessageBoxIcon.Error);
            return null;
        }
        if (IsDisposed || web.IsDisposed) return null;

        var core = web.CoreWebView2;
        try { core.Profile.PreferredTrackingPreventionLevel = CoreWebView2TrackingPreventionLevel.Strict; } catch { }
        if (_private)
        {
            core.Settings.IsPasswordAutosaveEnabled = false;
            core.Settings.IsGeneralAutofillEnabled = false;
        }

        await App.LoadExtensionsAsync(core.Profile);

        core.AddWebResourceRequestedFilter("*", CoreWebView2WebResourceContext.All);
        core.WebResourceRequested += (_, e) => OnRequest(tab, e);
        core.NavigationStarting += (_, e) => OnNavigationStarting(tab, e);
        core.NavigationCompleted += (_, e) => OnNavigationCompleted(tab, e);
        core.FrameNavigationStarting += (_, e) => tab.FrameUrls.Add(e.Uri);
        core.SourceChanged += (_, _) => { if (Cur == tab) UpdateChrome(); };
        core.HistoryChanged += (_, _) => { if (Cur == tab) UpdateChrome(); };
        core.DocumentTitleChanged += (_, _) => page.Text = Shorten(core.DocumentTitle);
        core.NewWindowRequested += async (_, e) =>
        {
            if (!e.IsUserInitiated) { e.Handled = true; return; } // unrequested pop-up
            var deferral = e.GetDeferral();
            try
            {
                var t = await AddTab(null);
                if (t?.Web.CoreWebView2 != null) e.NewWindow = t.Web.CoreWebView2;
                e.Handled = true;
            }
            finally { deferral.Complete(); }
        };
        web.KeyDown += (_, e) => { if (HandleShortcut(e.KeyData)) e.Handled = true; };

        // Tell sites the user objects to sale/sharing of their data (Global Privacy Control).
        await core.AddScriptToExecuteOnDocumentCreatedAsync(
            "try{Object.defineProperty(Navigator.prototype,'globalPrivacyControl',{get:()=>true,configurable:true});}catch(e){}");

        if (url != null) Navigate(tab, url);
        return tab;
    }

    void CloseTab(Tab tab)
    {
        _tabs.TabPages.Remove(tab.Page);
        tab.Web.Dispose();
        tab.Page.Dispose();
        if (_tabs.TabCount == 0) Close();
    }

    void OnTabSwitched()
    {
        // Ask the engine to trim memory for tabs that aren't showing.
        foreach (TabPage p in _tabs.TabPages)
        {
            if (p.Tag is not Tab t || t.Web.CoreWebView2 == null) continue;
            try
            {
                t.Web.CoreWebView2.MemoryUsageTargetLevel = p == _tabs.SelectedTab
                    ? CoreWebView2MemoryUsageTargetLevel.Normal
                    : CoreWebView2MemoryUsageTargetLevel.Low;
            }
            catch { }
        }
        UpdateChrome();
    }

    // ---------------------------------------------------------- navigation

    void Go(string text)
    {
        var tab = Cur;
        if (tab?.Web.CoreWebView2 == null) return;
        text = text.Trim();
        if (text.Length == 0) return;
        string url;
        if (text.Contains("://") || text.StartsWith("about:", StringComparison.OrdinalIgnoreCase)) url = text;
        else if (!text.Contains(' ') && text.StartsWith("localhost", StringComparison.OrdinalIgnoreCase)) url = "http://" + text;
        else if (!text.Contains(' ') && text.Contains('.')) url = "https://" + text;
        else url = App.SearchUrl + Uri.EscapeDataString(text);
        Navigate(tab, url);
        tab.Web.Focus();
    }

    void Navigate(Tab tab, string url)
    {
        try { tab.Web.CoreWebView2.Navigate(url); }
        catch (ArgumentException) { tab.Web.CoreWebView2.Navigate(App.SearchUrl + Uri.EscapeDataString(url)); }
    }

    void OnNavigationStarting(Tab tab, CoreWebView2NavigationStartingEventArgs e)
    {
        if (!Uri.TryCreate(e.Uri, UriKind.Absolute, out var u)) return;

        // HTTPS upgrade: try the secure address first, ask before falling back.
        if (u.Scheme == Uri.UriSchemeHttp && u.IsDefaultPort && !u.IsLoopback &&
            u.HostNameType == UriHostNameType.Dns && u.Host.Contains('.') &&
            !App.HttpAllowed.Contains(u.Host))
        {
            e.Cancel = true;
            var https = new UriBuilder(u) { Scheme = Uri.UriSchemeHttps, Port = -1 }.Uri.AbsoluteUri;
            tab.UpgradedFrom = e.Uri;
            tab.ExpectUpgradeNav = true;
            BeginInvoke(() => { if (!tab.Web.IsDisposed) Navigate(tab, https); });
            return;
        }

        if (tab.ExpectUpgradeNav && u.Scheme == Uri.UriSchemeHttps)
        {
            tab.ExpectUpgradeNav = false;
            tab.UpgradeNavId = e.NavigationId;
        }

        tab.TopHost = u.Host;
        tab.Blocked = 0;
        tab.FrameUrls.Clear();
        if (Cur == tab) UpdateChrome();
    }

    void OnNavigationCompleted(Tab tab, CoreWebView2NavigationCompletedEventArgs e)
    {
        if (tab.UpgradeNavId != e.NavigationId) return;
        tab.UpgradeNavId = null;
        var from = tab.UpgradedFrom;
        tab.UpgradedFrom = null;
        if (e.IsSuccess || from == null || e.WebErrorStatus == CoreWebView2WebErrorStatus.OperationCanceled) return;

        var host = new Uri(from).Host;
        var answer = MessageBox.Show(this,
            $"{host} could not be loaded over a secure connection (HTTPS).\n\nLoad it over insecure HTTP instead?",
            "Dimensions", MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2);
        if (answer != DialogResult.Yes) return;
        App.HttpAllowed.Add(host);
        Navigate(tab, from);
    }

    // ------------------------------------------------------------ blocking

    void OnRequest(Tab tab, CoreWebView2WebResourceRequestedEventArgs e)
    {
        var url = e.Request.Uri;
        if (!url.StartsWith("http", StringComparison.OrdinalIgnoreCase) &&
            !url.StartsWith("ws", StringComparison.OrdinalIgnoreCase)) return;

        try
        {
            e.Request.Headers.SetHeader("Sec-GPC", "1");
            e.Request.Headers.SetHeader("DNT", "1");
        }
        catch { }

        ResType type;
        if (e.ResourceContext == CoreWebView2WebResourceContext.Document)
        {
            // Never block the page the user asked for; only frames inside it.
            if (!tab.FrameUrls.Contains(url)) return;
            type = ResType.Subdocument;
        }
        else type = Map(e.ResourceContext);

        if (tab.TopHost.Length > 0 && App.ShieldsOff.Contains(tab.TopHost)) return;
        if (!Uri.TryCreate(url, UriKind.Absolute, out var u)) return;

        if (_env != null && App.Engine.ShouldBlock(url, u.Host, tab.TopHost, type))
        {
            e.Response = _env.CreateWebResourceResponse(null, 403, "Blocked", "");
            tab.Blocked++;
            if (Cur == tab) UpdateShield();
        }
    }

    static ResType Map(CoreWebView2WebResourceContext c) => c switch
    {
        CoreWebView2WebResourceContext.Script => ResType.Script,
        CoreWebView2WebResourceContext.Image => ResType.Image,
        CoreWebView2WebResourceContext.Stylesheet => ResType.Stylesheet,
        CoreWebView2WebResourceContext.XmlHttpRequest => ResType.Xhr,
        CoreWebView2WebResourceContext.Fetch => ResType.Xhr,
        CoreWebView2WebResourceContext.EventSource => ResType.Xhr,
        CoreWebView2WebResourceContext.Font => ResType.Font,
        CoreWebView2WebResourceContext.Media => ResType.Media,
        CoreWebView2WebResourceContext.WebSocket => ResType.WebSocket,
        CoreWebView2WebResourceContext.Ping => ResType.Ping,
        _ => ResType.Other,
    };

    void ToggleShields()
    {
        var tab = Cur;
        if (tab == null || tab.TopHost.Length == 0) return;
        if (!App.ShieldsOff.Remove(tab.TopHost)) App.ShieldsOff.Add(tab.TopHost);
        App.SaveShields();
        tab.Web.CoreWebView2?.Reload();
        UpdateShield();
    }

    // ---------------------------------------------------------------- chrome

    void UpdateChrome()
    {
        var tab = Cur;
        var core = tab?.Web.CoreWebView2;
        _back.Enabled = core?.CanGoBack == true;
        _forward.Enabled = core?.CanGoForward == true;
        if (!_address.Focused)
        {
            var src = core?.Source ?? "";
            _address.Text = src == "about:blank" ? "" : src;
        }
        UpdateShield();
    }

    void UpdateShield()
    {
        var tab = Cur;
        bool off = tab != null && tab.TopHost.Length > 0 && App.ShieldsOff.Contains(tab.TopHost);
        _shield.Text = off ? "Shields off" : $"Shields on · {tab?.Blocked ?? 0}";
    }

    static string Shorten(string s) =>
        string.IsNullOrWhiteSpace(s) ? "New tab" : s.Length > 28 ? s[..27] + "…" : s;

    // ------------------------------------------------------------- shortcuts

    protected override bool ProcessCmdKey(ref Message msg, Keys keyData) =>
        HandleShortcut(keyData) || base.ProcessCmdKey(ref msg, keyData);

    bool HandleShortcut(Keys k)
    {
        Action? action = k switch
        {
            Keys.Control | Keys.T => () => { _ = AddTab(null); _address.Focus(); },
            Keys.Control | Keys.W => () => { if (Cur != null) CloseTab(Cur); },
            Keys.Control | Keys.L => () => _address.Focus(),
            Keys.Control | Keys.Shift | Keys.N => () => new BrowserForm(true).Show(),
            Keys.Control | Keys.Tab => () =>
            {
                if (_tabs.TabCount > 1) _tabs.SelectedIndex = (_tabs.SelectedIndex + 1) % _tabs.TabCount;
            },
            _ => null,
        };
        if (action == null) return false;

        // The same key press can arrive both from the page and from the window.
        long now = Environment.TickCount64;
        bool repeat = k == _lastKey && now - _lastKeyAt < 150;
        _lastKey = k;
        _lastKeyAt = now;
        if (!repeat) action();
        return true;
    }
}
