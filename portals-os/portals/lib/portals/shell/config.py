"""Shell settings: pinned apps of the taskbar and of Start.

Stored in ~/.config/portals/shell.json:

    {"taskbar": {"launchers": ["portals-files.desktop", ...],
                 "screens": "all" | "primary",       (taskbar on every screen?)
                 "windows": "screen" | "all"},       (window buttons where?)
     "start":   {"favorites": ["portals-files.desktop", ...]},
     "tray":    {"shown": ["nm-applet", ...]},       (item Ids not in the ^ flyout)
     "desktop": {"wallpaper": "/path/picture.jpg",   (default: Portals Autumn)
                 "wallpapers": {"HDMI-A-1": "/path/other.jpg"},
                 "icons": true}}                     (~/Desktop on the desktop)

The defaults are the ones of the Plasma widgets (org.portals.taskbar and
org.portals.start, contents/config/main.xml; tests/shell checks they stay the
same). If the user has no shell.json yet but pinned apps in the Plasma
taskbar, those pins are taken over once (from plasma-org.kde.plasma.desktop-appletsrc).
"""
import json
import os

TASKBAR_DEFAULT = ["portals-files.desktop", "portals-dimensions.desktop", "portals-terminal.desktop",
                   "portals-apps.desktop"]
START_DEFAULT = ["portals-files.desktop", "portals-dimensions.desktop", "portals-terminal.desktop",
                 "portals-apps.desktop", "portals-settings.desktop"]


def config_dir(env=None):
    env = os.environ if env is None else env
    return env.get("XDG_CONFIG_HOME") or os.path.join(env.get("HOME") or os.path.expanduser("~"), ".config")


def config_path(env=None):
    return os.path.join(config_dir(env), "portals", "shell.json")


def normalize_id(item):
    """'applications:x.desktop' / 'file:///…/x.desktop' / 'x' -> 'x.desktop'."""
    s = str(item).strip()
    if s.startswith("applications:"):
        s = s[len("applications:"):]
    if s.startswith("file://"):
        s = os.path.basename(s[len("file://"):])
    if s.startswith("preferred://"):
        s = {"preferred://browser": "portals-dimensions.desktop",
             "preferred://filemanager": "portals-files.desktop"}.get(s, "")
    if s and not s.endswith(".desktop"):
        s += ".desktop"
    return s


def _dedupe(items):
    out = []
    for i in items:
        i = normalize_id(i)
        if i and i not in out:
            out.append(i)
    return out


def plasma_taskbar_launchers(env=None):
    """Pins of the user's Plasma taskbar (org.portals.taskbar, else the
    icon task manager), or None."""
    path = os.path.join(config_dir(env), "plasma-org.kde.plasma.desktop-appletsrc")
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return None
    # [Containments][2][Applets][5]  plugin=org.portals.taskbar
    # [Containments][2][Applets][5][Configuration][General]  launchers=...
    plugins, launchers = {}, {}
    group = None
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("["):
            group = line
            continue
        if "=" not in line or group is None:
            continue
        k, _, v = line.partition("=")
        if k == "plugin":
            plugins[group] = v
        elif k == "launchers" and group.endswith("[Configuration][General]"):
            launchers[group[: -len("[Configuration][General]")]] = v
    for wanted in ("org.portals.taskbar", "org.kde.plasma.icontasks", "org.kde.plasma.taskmanager"):
        for g, plugin in plugins.items():
            if plugin == wanted and g in launchers:
                return _dedupe(x for x in launchers[g].split(",") if x)
    return None


class ShellConfig:
    def __init__(self, path=None, env=None):
        self.env = os.environ if env is None else env
        self.path = path or config_path(self.env)
        self.data = {}
        self.load()

    def load(self):
        try:
            with open(self.path, encoding="utf-8") as f:
                data = json.load(f)
            self.data = data if isinstance(data, dict) else {}
        except (OSError, ValueError):
            self.data = {}
            imported = plasma_taskbar_launchers(self.env)
            if imported:
                self.data = {"taskbar": {"launchers": imported}}

    def save(self):
        os.makedirs(os.path.dirname(self.path), exist_ok=True)
        tmp = self.path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(self.data, f, indent=2)
        os.replace(tmp, self.path)

    def _get_list(self, section, key, default):
        v = self.data.get(section, {}).get(key)
        return _dedupe(v) if isinstance(v, list) else list(default)

    def _set_list(self, section, key, items):
        self.data.setdefault(section, {})[key] = _dedupe(items)
        self.save()

    @property
    def taskbar_launchers(self):
        return self._get_list("taskbar", "launchers", TASKBAR_DEFAULT)

    @taskbar_launchers.setter
    def taskbar_launchers(self, items):
        self._set_list("taskbar", "launchers", items)

    @property
    def start_favorites(self):
        return self._get_list("start", "favorites", START_DEFAULT)

    @start_favorites.setter
    def start_favorites(self, items):
        self._set_list("start", "favorites", items)

    def get(self, section, key, default=None):
        return self.data.get(section, {}).get(key, default)

    def set(self, section, key, value):
        self.data.setdefault(section, {})[key] = value
        self.save()

    # taskbar on every screen ("all", Windows' default) or on the primary one
    @property
    def taskbar_screens(self):
        v = self.get("taskbar", "screens", "all")
        return v if v in ("all", "primary") else "all"

    # a window's button on the taskbar of the screen it is on ("screen"), or
    # on every taskbar ("all")
    @property
    def taskbar_windows(self):
        v = self.get("taskbar", "windows", "screen")
        return v if v in ("all", "screen") else "screen"

    def wallpaper_for(self, screen_name):
        """Picture or wallpaper package for one screen ("" = the default)."""
        per = self.get("desktop", "wallpapers", {})
        v = per.get(screen_name) if isinstance(per, dict) else None
        return v if isinstance(v, str) else (self.get("desktop", "wallpaper", "") or "")

    @property
    def desktop_icons(self):
        return bool(self.get("desktop", "icons", True))
