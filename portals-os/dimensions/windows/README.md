WARNING: Portals is in early development and not meant to be used. Test in a virtual machine only.

# Dimensions

A small privacy browser for Windows: the Windows version of the Portals
browser (the Linux version for Portals lives in `portals/lib/portals/dimensions`).
It is a thin window around the web engine Windows already ships (Microsoft
Edge WebView2), with its own ad and tracker blocker and privacy defaults. It contains no code from Brave or Chromium.

## Build and run

1. Install the .NET 10 SDK from https://dotnet.microsoft.com/download
2. In this folder, run:

       dotnet run -c Release

To make a standalone folder you can copy elsewhere:

    dotnet publish -c Release -r win-x64 --self-contained false

The WebView2 Runtime is part of Windows 11 and current Windows 10. If it is
missing, Dimensions says so at startup; Microsoft offers it as a free download.

## What it does

- **Ad and tracker blocking.** Downloads EasyList and EasyPrivacy on first run
  (refreshed every 4 days) and blocks matching requests. A small built-in list
  covers the time before the download finishes. The "Shields" button shows the
  count for the current page; click it to switch blocking off or on for that site.
- **HTTPS upgrade.** Plain `http://` addresses are tried over HTTPS first. If
  that fails, Dimensions asks before loading the insecure version.
- **Tracking prevention** set to the engine's strict level, and a request to
  refuse third-party cookies.
- **Global Privacy Control and Do Not Track** signals on every request.
- **Pop-ups** that you did not click for are dropped.
- **Private windows** (Ctrl+Shift+N) that keep no cookies, cache or history
  after they close.
- Background tabs are asked to trim their memory.

## Extensions

Every folder inside `extensions` that holds a `manifest.json` is loaded at
startup. Two ship by default, both written for Dimensions:

- **Dimensions Sponsor Skipper** jumps past sponsored segments in YouTube videos,
  using the community SponsorBlock database. Edit `CATEGORIES` at the top of
  `skip.js` to skip intros, self-promotion and so on as well.
- **Disable YouTube Super Chat** hides Super Chats, Super Stickers and the buy
  button in YouTube live chat.

To add another extension, unpack it into its own folder under `extensions`
and restart. To remove one, delete its folder. The engine gives extensions no
toolbar button or pop-up, so extensions that are set up through one may not
be usable.

Ghostery and Adblock Plus are not bundled. Dimensions' own blocker already
applies EasyList (the list Adblock Plus uses) and EasyPrivacy.

## Shortcuts

Ctrl+T new tab · Ctrl+W close tab · Ctrl+L address bar · Ctrl+Tab next tab ·
Ctrl+Shift+N private window · middle-click a tab to close it

## Where data lives

`%LOCALAPPDATA%\Dimensions` holds the browsing profile, the filter lists and the
list of sites where you switched Shields off. Delete the folder to reset.

## Files

- `FilterEngine.cs`: the blocker (EasyList network-rule syntax)
- `BrowserForm.cs`: the window, tabs, HTTPS upgrade, request handling
- `Program.cs`: startup, shared settings, filter list download, extension loading
- `extensions/`: the default extensions
