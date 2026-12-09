"""portals theme: switch the Portals colours between light (day) and dark (night).

Runs every 10 minutes from the user timer portals-theme.timer, and whenever
Portals Settings changes the light/dark settings. Settings file:
~/.config/portals-theme.conf

    MODE=auto|light|dark   (default auto)
    LIGHT_FROM=07:00       (default)
    DARK_FROM=19:00        (default)

The clock is only followed while a Portals colour scheme (or none) is in use;
a scheme the user picked in System Settings is left alone.
"""
import datetime
import os
import shlex
import subprocess
import sys

LIGHT = "PortalsAutumnLight"
DARK = "PortalsAutumnDark"
DEFAULTS = {"MODE": "auto", "LIGHT_FROM": "07:00", "DARK_FROM": "19:00"}


def conf_path():
    return os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config"),
                        "portals-theme.conf")


def read_conf(path=None):
    conf = dict(DEFAULTS)
    try:
        with open(path or conf_path()) as f:
            for line in f:
                line = line.strip()
                if "=" not in line or line.startswith("#"):
                    continue
                k, v = line.split("=", 1)
                k = k.strip()
                if k in conf:
                    try:
                        words = shlex.split(v, comments=True)
                    except ValueError:
                        continue
                    conf[k] = words[0] if words else ""
    except OSError:
        pass
    return conf


def minutes(hhmm, fallback):
    """'07:30' -> 450. Bad values fall back to the default time."""
    for value in (hhmm, fallback):
        try:
            h, m = str(value).split(":", 1)
            h, m = int(h), int(m)
            if 0 <= h <= 24 and 0 <= m < 60:
                return h * 60 + m
        except ValueError:
            pass
    return 0


def wanted_scheme(conf, now):
    """The scheme the settings ask for at time `now` (a datetime or datetime.time)."""
    mode = conf.get("MODE", "auto")
    if mode == "light":
        return LIGHT
    if mode == "dark":
        return DARK
    now_min = now.hour * 60 + now.minute
    light = minutes(conf.get("LIGHT_FROM"), DEFAULTS["LIGHT_FROM"])
    dark = minutes(conf.get("DARK_FROM"), DEFAULTS["DARK_FROM"])
    return LIGHT if light <= now_min < dark else DARK


def current_scheme():
    try:
        r = subprocess.run(["kreadconfig6", "--file", "kdeglobals", "--group", "General",
                            "--key", "ColorScheme"], capture_output=True, text=True)
    except OSError:
        return ""
    return r.stdout.strip()


def decide(current, want):
    """Return the scheme to apply, or None to leave things alone."""
    if current and not current.startswith("PortalsAutumn"):
        return None  # the user picked another scheme in System Settings
    if current == want:
        return None
    return want


def switch_title_bars(dark):
    """Use the matching Portals title bars, unless the user chose other ones."""
    try:
        cur = subprocess.run(["kreadconfig6", "--file", "kwinrc", "--group", "org.kde.kdecoration2",
                              "--key", "theme"], capture_output=True, text=True).stdout.strip()
    except OSError:
        return
    if cur and not cur.startswith("__aurorae__svg__Portals"):
        return
    want = "__aurorae__svg__PortalsDark" if dark else "__aurorae__svg__Portals"
    if cur == want:
        return
    try:
        subprocess.run(["kwriteconfig6", "--file", "kwinrc", "--group", "org.kde.kdecoration2",
                        "--key", "library", "org.kde.kwin.aurorae"], check=False)
        subprocess.run(["kwriteconfig6", "--file", "kwinrc", "--group", "org.kde.kdecoration2",
                        "--key", "theme", want], check=False)
    except OSError:
        return
    for cmd in (["qdbus6", "org.kde.KWin", "/KWin", "reconfigure"],
                ["dbus-send", "--session", "--type=method_call", "--dest=org.kde.KWin",
                 "/KWin", "org.kde.KWin.reconfigure"]):
        try:
            if subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
                break
        except OSError:
            continue


def main(argv=None, now=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv and argv[0] in ("-h", "--help"):
        print(__doc__.strip())
        return 0
    want = wanted_scheme(read_conf(), now or datetime.datetime.now())
    target = decide(current_scheme(), want)
    if target is None:
        return 0
    try:
        rc = subprocess.run(["plasma-apply-colorscheme", target],
                            stdout=subprocess.DEVNULL).returncode
        if rc == 0:
            switch_title_bars(target == DARK)
        return rc
    except OSError:
        print("portals theme: plasma-apply-colorscheme not found (is Plasma installed?)",
              file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
