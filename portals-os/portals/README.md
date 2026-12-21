# portals

`portals` is the one program behind everything Portals does with Windows
programs. Each Windows program is installed into its own *capsule* (a private
Wine folder) that uses one of the installed Windows runtimes. The same program
also keeps Portals up to date and switches the Portals look between light and
dark.

## Commands

| Command | What it does |
| --- | --- |
| `portals install FILE` | Install a Windows program from its installer (`.exe` or `.msi`) and add it to the Start menu. Options: `--silent`, `--capsule NAME`, `--bundle ID`. Double-clicking an installer runs this. |
| `portals uninstall NAME` | Remove a program: its capsule and its Start menu entries. |
| `portals list` | Show installed programs and Windows runtimes. `--json` prints every capsule with details. |
| `portals run ...` | Start a program inside a capsule, e.g. `portals run --capsule NAME wineboot -u` (same options as the old `portals-run`). |
| `portals apps` | Open the Portals Apps window. |
| `portals settings` | Open the Portals Settings window. |
| `portals update` | Install updates for Portals and the Windows runtime (needs `sudo`). `--check` only looks (no `sudo` needed), `--json` prints the result for scripts, `--system` also runs `apt-get update` and `apt-get upgrade`. |
| `portals dimensions [URL]` | Open Dimensions, the web browser (also `/usr/bin/dimensions`; `--private`, `--new-window`, `--safe`). |
| `portals theme` | Switch between the light and dark Portals colours by time of day (settings in `~/.config/portals-theme.conf`). |
| `portals version` | Show the Portals version. |

The old commands `portals-run` and `portals-install` still work: they are
links to `portals` and behave exactly as before.

### Updates

Portals and the Windows runtime are published as GitHub releases of
`Shredder565/portals-os`: `portals-N` (package `portals_<version>_all.deb`) and
`runtime-N` (packages `portals-runtime-*.deb`). `portals update` picks the
newest of each, checks the downloads against GitHub's checksums, and installs
them with apt. It runs a minute after boot and then daily
(`portals-update.timer`), never in the live session (unless `--force`), and
just tries again later when offline. What it found is kept in
`/var/lib/portals/update-state.json`.

### Dimensions (web browser)

Dimensions is the Portals web browser and the default one (`text/html`,
`http`/`https` links, the taskbar and Start pins; `x-www-browser`). It is the
Linux version of the Windows browser in `dimensions/windows` (formerly
Kestrel): Python, PySide6 and QtWebEngine (Chromium). `firefox-esr` stays
installed as a fallback for now.

- Tabs (Ctrl+T, Ctrl+W, Ctrl+Tab, Ctrl+L, Ctrl+Shift+N private window,
  middle-click closes a tab), address bar searching with Brave Search,
  downloads to `~/Downloads` with a Downloads list (Ctrl+J).
- Its own ad and tracker blocker (`lib/portals/dimensions/filters.py`, the
  EasyList network-rule syntax): EasyList and EasyPrivacy are downloaded on
  first run, refreshed every 4 days and cached; a small built-in list works
  before that. The Shields button shows what was blocked on the page and
  switches blocking off or on per site (`shields-off.txt`).
- HTTPS first (asks before loading a site over plain HTTP), no third-party
  cookies, `Sec-GPC: 1` and `DNT: 1` on every request,
  `navigator.globalPrivacyControl`, pop-ups only after a click, private
  windows that write nothing to disk, and hidden tabs are frozen after 5
  minutes and discarded after 30 (they reload when shown).
- Extensions: every folder with a `manifest.json` in
  `/usr/share/portals/dimensions/extensions` (Sponsor Skipper, Disable YouTube
  Super Chat) and `~/.local/share/dimensions/extensions`; switch them on or
  off in the ••• menu. QtWebEngine has no extension API, so only content
  scripts are supported (matches, globs, css/js, run_at, all_frames, world)
  plus `fetch()` to the `host_permissions` hosts; background scripts,
  pop-ups, options pages and `chrome.*` APIs are not (details in
  `lib/portals/dimensions/extensions.py`).
- Data: `~/.local/share/dimensions` (profile, filter lists, Shields, extension
  choices), cache in `~/.cache/dimensions`. Delete them to reset.
- Graphics: Wayland-native with GPU acceleration. `dimensions --safe` turns
  the GPU off; Dimensions does that by itself on machines without a 3D driver
  and after it crashed while starting (`dimensions --gpu` tries the GPU again).
- No DRM (Widevine): Netflix and similar services do not play.

Tests: `python3 -m pytest portals/tests/dimensions` (the end-to-end part runs
QtWebEngine offscreen against local servers only).

## Source layout

```
bin/portals             the program (adds lib/ to the Python path)
lib/portals/            Python package: cli, run, install, update, theme, core, windows
lib/portals/dimensions/ Dimensions, the web browser
share/dimensions/       its icon and bundled extensions
share/applications/     menu entries and mimeapps.list (.exe/.msi open with Portals)
share/color-schemes/    Portals Autumn light and dark colours
share/theme/            wallpaper drawing script and Start button icon
share/plasma/           Plasma look-and-feel package (and panel widgets)
share/sddm/             login screen theme
share/systemd/          system and user timers
build-deb.sh            builds the package
tests/test_cli.py       tests (python3 portals/tests/test_cli.py)
```

## Package

`sh portals/build-deb.sh OUT_DIR [VERSION]` builds `portals_<version>_all.deb`
(default version 0.2.0). It installs:

- `/usr/bin/portals`, with `/usr/bin/portals-run` and `/usr/bin/portals-install` as links
- `/usr/lib/portals/portals/*.py`
- `/usr/share/applications/` (menu entries, `mimeapps.list`)
- `/usr/share/color-schemes/`, `/usr/share/portals/theme/`,
  `/usr/share/plasma/look-and-feel/`, `/usr/share/plasma/plasmoids/`,
  `/usr/share/sddm/themes/`
- `/usr/lib/systemd/system/portals-update.{service,timer}` and
  `/usr/lib/systemd/user/portals-theme.{service,timer}`
- `/usr/share/portals/profiles/` and `/var/lib/portals/capsules/`

When installed it draws the wallpaper, turns off desktop icons (by diverting
Plasma's shell defaults), sets the login screen theme, and enables both timers.
It replaces the older `portals-run` package.
