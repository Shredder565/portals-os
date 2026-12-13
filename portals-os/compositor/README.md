# portals-compositor

> [!WARNING]
> **In early development and not meant to be used.** Test in a virtual machine only.

Our own Wayland compositor, meant to replace KWin in Portals. Small on purpose:
about 9,000 lines of C (a third of them comments; 1,000 of them the lock screen) on top of [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots)
0.18 (Debian 13's `libwlroots-0.18`). wlroots is a library, the way Qt is for our
apps. The window management is our own code. Its structure follows wlroots' tinywl example.

It ships as the **"Portals (preview)"** session on the sign-in screen. KDE Plasma
stays the default session.

## What it does

* Screens: DRM/KMS + libinput through libseat on real hardware. Headless
  (`WLR_BACKENDS=headless`) for tests. Several screens are placed left to right,
  and `compositor.conf` can set each one's mode, scale and position.
* Windows 11 behaviour: our own title bars (title, then minimise / maximise /
  close on the right, close turns red, rounded top corners, 1px outline, soft
  shadow, Portals dark or light colours). New windows open centred (dialogs over
  their parent, others cascaded). Click to focus. Drag the title bar to move,
  drag an edge to resize, double-click the title bar to maximise.
  Snap: drag to the left/right edge for half the screen, to the top to maximise,
  and a preview shows where it will go. Shortcuts: Win+Left/Right/Up/Down,
  Alt+Tab (with a list of windows), Win+D, Alt+F4, Ctrl+Alt+T (terminal),
  Ctrl+Alt+F1–F12. Tapping Win alone runs `on_super_tap`.
* Lock screen: Win+L, `loginctl lock-session`, after `lock_after` idle minutes
  and before suspend (a logind delay inhibitor) lock the session through
  ext-session-lock-v1. Locking hides the whole desktop at once (also from
  screenshots); `portals-lock` shows the clock and date, then on a key, click
  or touch the user's picture, name and password box (PAM service
  `portals-lock`, `@include common-auth`). A wrong password answers after
  PAM's delay (at least 1.5 s) with "The password is incorrect. Try again."
  If the lock screen dies, the session stays locked on a solid "This PC is
  locked" screen and the lock screen is started again. Any ext-session-lock
  program (swaylock) works too.
* Idle: the screens turn off after `screen_off_after` minutes (10), the lock
  screen turns them off after 1 minute; video players keep them on
  (idle-inhibit). ext-idle-notify and wlr-output-power-management for
  swayidle-style tools.
* Display settings: wlr-output-management (`wlr-randr`, kanshi, Settings):
  resolution, refresh rate, scale, rotation, position, on/off. Changes are
  saved in `~/.config/portals/compositor.conf`. wlr-gamma-control (gammastep,
  wlsunset) and a built-in night light (`night_light = on | schedule`).
* Games and input: pointer-constraints + relative-pointer (mouse look in games
  and Wine), keyboard-shortcuts-inhibit (a game or VM gets Win+D, Alt+Tab;
  Win+L and Ctrl+Alt+F1..F12 stay ours), tearing-control for full-screen games,
  text-input-v3 + input-method-v2 (fcitx5/IBus; candidate popups not yet),
  virtual keyboard/pointer, touchpad gestures, touch screens (a touch on a
  title bar acts like the mouse). Touchpads like Windows: tap to click,
  natural two-finger scrolling, off while typing.
* Protocols: xdg-shell, wlr-layer-shell (for the Portals shell), xdg-decoration
  and KDE server-decoration (we draw title bars by default), wlr-foreign-toplevel
  (the taskbar's window list: activate, minimise, maximise, close), xdg-output,
  wlr-screencopy, export-dmabuf, data-device (clipboard, drag and drop), primary
  selection, data-control, viewporter, fractional-scale, presentation-time,
  idle-inhibit, ext-idle-notify, single-pixel-buffer, cursor-shape, xdg-activation,
  xdg-foreign, and the ones above.
* Xwayland for X11 and Wine programs. It is on by default, starts only when a
  program needs it, and can be left out at build time (`-Dxwayland=disabled`).
* Programs: starts `shell` (default `portals shell`). If the shell fails at once,
  it opens `terminal` instead. A shell that crashes later is restarted (at most
  5 times a minute). Also runs the `autostart` lines.
* If the compositor exits or crashes, the session ends and the sign-in screen
  comes back. Messages go to the journal: `journalctl -t portals-compositor`.

## Files

| Path | What it is |
| --- | --- |
| `src/` | the compositor (see the top of `src/server.h` for a map) |
| `lockscreen/` | `portals-lock` (the lock screen, C + cairo/pango), its PAM code and `/etc/pam.d/portals-lock` |
| `protocols/` | wlr protocol descriptions (layer shell, foreign toplevel, screencopy, output management, gamma, input method, virtual input) |
| `session/` | `portals-session` start script, `portals-preview.desktop`, default `compositor.conf`, portal settings |
| `tests/client.c` | `pc-test-client`: a test window, a stand-in taskbar, the taskbar protocol, screenshots, a lock client, idle, gamma, virtual keyboard/pointer, pointer lock |
| `tests/test_compositor.py` | end-to-end tests on a virtual 1280x800 screen |
| `tests/test_milestone2.py` | lock screen, logind (private D-Bus), idle, displays, games input (run by the above) |
| `tests/fakepam/` | a fake `libpam.so.0` so the lock screen's real PAM code can be tested |
| `tests/screens/` | screenshots the tests take |
| `test.sh` | build + tests |
| `build-deb.sh` | `portals-compositor_<version>_amd64.deb`, built in a `debian:trixie` container |
| `build-compositor.yml` | GitHub workflow draft |

## Build and test

On Debian 13:

```sh
sudo apt install build-essential meson ninja-build pkg-config libwlroots-0.18-dev \
  wayland-protocols libwayland-dev libxkbcommon-dev libpixman-1-dev libcairo2-dev \
  libpango1.0-dev libinput-dev libxcb1-dev libpam0g-dev libsystemd-dev python3 \
  fonts-noto-core xwayland x11-apps wlr-randr wayland-utils dbus-daemon libglib2.0-bin
sh compositor/test.sh              # builds into compositor/build, runs the tests
sh compositor/build-deb.sh out     # the .deb, in a debian:trixie container
```

Try it inside a running desktop. In a window, use `WLR_BACKENDS=wayland` or `x11`:
`compositor/build/portals-compositor`.

## Settings

`/etc/portals/compositor.conf`, then `~/.config/portals/compositor.conf`. The
format is `key = value`. A broken line is skipped and is never fatal. The
installed file lists every key.

`portals-compositor config set KEY VALUE` writes one key to the user's file
and makes the running compositor re-read the night light, idle and lock
settings (it finds it through `PORTALS_COMPOSITOR_PID`, set for every program
it starts). Screens are changed with `wlr-randr` (or Settings), which the
compositor saves itself.

## Test/control socket

`portals-compositor --control PATH` (or `PORTALS_COMPOSITOR_CONTROL=PATH`) opens
a socket that only the user can reach. `portals-compositor msg windows|outputs|key super+Left|click X Y|lock|lockstate|output NAME scale 1.5|nightlight|...`
talks to it. It is off in the normal session.
