"""Applications for the Portals shell: .desktop files, search and launching.

Follows the freedesktop.org specifications the way GLib's GDesktopAppInfo
(`gio launch`) does:

* Desktop Entry Specification 1.5: value escapes, localized keys
  (Name[de_DE] ...), Exec quoting and field codes (%f %F %u %U %i %c %k %%),
  Terminal, Path, TryExec, Hidden, NoDisplay, OnlyShowIn / NotShowIn.
* Desktop Menu Specification: desktop file ids (sub-folders of
  applications/ become "-"), the first data dir that has an id wins, and
  Hidden=true there hides the id everywhere.

Nothing here needs Qt, so it is cheap to import and easy to test.
"""
import os
import shlex
import shutil
import subprocess
import threading

__all__ = ["DesktopEntry", "AppIndex", "parse_exec", "expand_exec", "launch_command",
           "launch", "data_dirs", "current_desktops"]


# --------------------------------------------------------------------- paths

def data_dirs(env=None):
    """XDG_DATA_HOME first, then XDG_DATA_DIRS (spec defaults)."""
    env = os.environ if env is None else env
    home = env.get("XDG_DATA_HOME") or os.path.join(env.get("HOME") or os.path.expanduser("~"), ".local", "share")
    dirs = [d for d in (env.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share").split(":") if d]
    out = []
    for d in [home] + dirs:
        if d not in out:
            out.append(d)
    return out


def current_desktops(env=None):
    """Names from XDG_CURRENT_DESKTOP (e.g. "Portals:KDE"), compared case-insensitively."""
    env = os.environ if env is None else env
    return [d.strip() for d in (env.get("XDG_CURRENT_DESKTOP") or "").split(":") if d.strip()]


def _locale_variants(env=None):
    """LC_MESSAGES-style locale -> key suffixes in spec order of preference.
    de_DE.UTF-8@euro -> [de_DE@euro, de_DE, de@euro, de]"""
    env = os.environ if env is None else env
    loc = ""
    for var in ("LC_ALL", "LC_MESSAGES", "LANG"):
        if env.get(var):
            loc = env[var]
            break
    if not loc or loc in ("C", "POSIX") or loc.startswith("C."):
        return []
    lang, _, mod = loc.partition("@")
    lang = lang.split(".")[0]
    base, _, country = lang.partition("_")
    out = []
    if country and mod:
        out.append(f"{base}_{country}@{mod}")
    if country:
        out.append(f"{base}_{country}")
    if mod:
        out.append(f"{base}@{mod}")
    out.append(base)
    return out


# ------------------------------------------------------------------- parsing

def unescape(value):
    """Desktop Entry value escapes: \\s \\n \\t \\r \\\\ (other \\x stay as they are)."""
    if "\\" not in value:
        return value
    out = []
    i = 0
    while i < len(value):
        c = value[i]
        if c == "\\" and i + 1 < len(value):
            n = value[i + 1]
            rep = {"s": " ", "n": "\n", "t": "\t", "r": "\r", "\\": "\\"}.get(n)
            if rep is not None:
                out.append(rep)
                i += 2
                continue
        out.append(c)
        i += 1
    return "".join(out)


def split_list(value):
    """A string list ("a;b\\;c;") -> ["a", "b;c"]."""
    items, cur, i = [], [], 0
    while i < len(value):
        c = value[i]
        if c == "\\" and i + 1 < len(value):
            if value[i + 1] == ";":
                cur.append(";")
            else:
                cur.append(c + value[i + 1])
            i += 2
            continue
        if c == ";":
            items.append(unescape("".join(cur)))
            cur = []
        else:
            cur.append(c)
        i += 1
    if cur:
        items.append(unescape("".join(cur)))
    return [x for x in items if x != ""]


def read_groups(path):
    """{group: {key: raw value}} of a desktop file (comments and blank lines skipped)."""
    groups = {}
    cur = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\r\n")
            s = line.lstrip()
            if not s or s.startswith("#"):
                continue
            if s.startswith("[") and s.rstrip().endswith("]"):
                cur = groups.setdefault(s.strip()[1:-1], {})
                continue
            if cur is None or "=" not in line:
                continue
            k, _, v = line.partition("=")
            k = k.strip()
            if k not in cur:            # first one wins, like GKeyFile
                cur[k] = v.strip()
    return groups


def _truthy(v):
    return (v or "").strip().lower() == "true"


class DesktopEntry:
    """One application (Type=Application) desktop file."""

    def __init__(self, desktop_id, path, group, locales=(), actions=None):
        self.id = desktop_id                 # "org.kde.kate.desktop"
        self.path = path
        self._g = group
        self._locales = list(locales)
        self.type = group.get("Type", "")
        self.name = self.localized("Name")
        self.generic_name = self.localized("GenericName")
        self.comment = self.localized("Comment")
        self.keywords = split_list(self.localized("Keywords"))
        self.icon = unescape(group.get("Icon", ""))
        self.exec = group.get("Exec", "")   # raw (still escaped) value
        self.try_exec = unescape(group.get("TryExec", ""))
        self.workdir = unescape(group.get("Path", ""))
        self.terminal = _truthy(group.get("Terminal"))
        self.no_display = _truthy(group.get("NoDisplay"))
        self.hidden = _truthy(group.get("Hidden"))
        self.only_show_in = split_list(group.get("OnlyShowIn", ""))
        self.not_show_in = split_list(group.get("NotShowIn", ""))
        self.categories = split_list(group.get("Categories", ""))
        self.wm_class = unescape(group.get("StartupWMClass", ""))
        self.startup_notify = _truthy(group.get("StartupNotify"))
        self.actions = actions or []         # [(action id, name, icon, raw exec)]

    def localized(self, key):
        for suffix in self._locales:
            v = self._g.get(f"{key}[{suffix}]")
            if v is not None:
                return unescape(v)
        return unescape(self._g.get(key, ""))

    @property
    def stem(self):
        return self.id[:-8] if self.id.endswith(".desktop") else self.id

    def shown_in(self, desktops):
        names = {d.lower() for d in desktops}
        if self.only_show_in and not names.intersection(x.lower() for x in self.only_show_in):
            return False
        if self.not_show_in and names.intersection(x.lower() for x in self.not_show_in):
            return False
        return True

    def try_exec_ok(self, path_env=None):
        if not self.try_exec:
            return True
        if os.path.isabs(self.try_exec):
            return os.access(self.try_exec, os.X_OK)
        return shutil.which(self.try_exec, path=path_env) is not None

    def visible(self, desktops, path_env=None):
        """Listed in Start (All apps, search)."""
        return (self.type == "Application" and not self.hidden and not self.no_display
                and bool(self.name) and bool(self.exec) and self.shown_in(desktops)
                and self.try_exec_ok(path_env))

    def __repr__(self):
        return f"<DesktopEntry {self.id} {self.name!r}>"


def load_entry(desktop_id, path, locales=()):
    try:
        groups = read_groups(path)
    except OSError:
        return None
    g = groups.get("Desktop Entry")
    if g is None:
        return None
    actions = []
    for aid in split_list(g.get("Actions", "")):
        ag = groups.get(f"Desktop Action {aid}")
        if ag and ag.get("Exec"):
            tmp = DesktopEntry("", path, ag, locales)
            actions.append((aid, tmp.name, tmp.icon, ag.get("Exec", "")))
    return DesktopEntry(desktop_id, path, g, locales, actions)


# --------------------------------------------------------------------- index

class AppIndex:
    """All desktop files of the XDG data dirs, by desktop file id."""

    def __init__(self, dirs=None, desktops=None, env=None):
        env = os.environ if env is None else env
        self.dirs = list(dirs) if dirs is not None else data_dirs(env)
        self.desktops = list(desktops) if desktops is not None else current_desktops(env)
        self.locales = _locale_variants(env)
        self.path_env = env.get("PATH")
        self.entries = {}        # id -> DesktopEntry (Hidden ones included, to mask)
        self.reload()

    def app_dirs(self):
        return [os.path.join(d, "applications") for d in self.dirs]

    def reload(self):
        entries = {}
        for base in self.app_dirs():
            if not os.path.isdir(base):
                continue
            for root, dirnames, files in os.walk(base, followlinks=True):
                dirnames.sort()
                for fn in sorted(files):
                    if not fn.endswith(".desktop"):
                        continue
                    rel = os.path.relpath(os.path.join(root, fn), base)
                    did = rel.replace(os.sep, "-")
                    if did in entries:      # an earlier data dir wins
                        continue
                    e = load_entry(did, os.path.join(root, fn), self.locales)
                    if e is not None:
                        entries[did] = e
        self.entries = entries

    def get(self, desktop_id):
        """Entry for an id ("firefox-esr.desktop", "firefox-esr", "applications:x.desktop")."""
        if not desktop_id:
            return None
        did = desktop_id
        if did.startswith("applications:"):
            did = did[len("applications:"):]
        if did.startswith("file://"):
            did = did[len("file://"):]
        if did.startswith("/"):
            for e in self.entries.values():
                if e.path == did:
                    return None if e.hidden else e
            e = load_entry(os.path.basename(did), did, self.locales)
            return e
        if not did.endswith(".desktop"):
            did += ".desktop"
        e = self.entries.get(did)
        return None if e is None or e.hidden or e.type != "Application" else e

    def visible(self):
        """Apps for All apps, sorted by name like Windows."""
        apps = [e for e in self.entries.values() if e.visible(self.desktops, self.path_env)]
        apps.sort(key=lambda e: (e.name.casefold(), e.id))
        return apps

    def for_app_id(self, app_id):
        """Best entry for a Wayland app_id / X11 WM class (for the taskbar)."""
        if not app_id:
            return None
        e = self.get(app_id)
        if e:
            return e
        low = app_id.lower()
        cands = [e for e in self.entries.values() if not e.hidden and e.type == "Application"]
        for e in cands:
            if e.wm_class and e.wm_class.lower() == low:
                return e
        for e in cands:
            if e.stem.lower() == low or e.stem.lower().rsplit(".", 1)[-1] == low:
                return e
        # "org.gnome.Nautilus" style ids vs. reverse-DNS desktop ids
        for e in cands:
            if e.stem.lower().endswith("." + low) or low.endswith("." + e.stem.lower()):
                return e
        for e in cands:
            exe = (parse_exec(e.exec) or [""])[0]
            if os.path.basename(exe).lower() == low:
                return e
        return None

    def search(self, query, limit=50):
        """Rank visible apps for a search query (Windows Start-like):
        name prefix > word prefix in name > name contains > generic name /
        keywords / comment / executable."""
        q = query.strip().casefold()
        if not q:
            return []
        scored = []
        for e in self.visible():
            name = e.name.casefold()
            words = name.replace("-", " ").split()
            exe = os.path.basename((parse_exec(e.exec) or [""])[0]).casefold()
            if name.startswith(q):
                s = 0
            elif any(w.startswith(q) for w in words):
                s = 1
            elif q in name:
                s = 2
            elif e.generic_name.casefold().startswith(q) or any(k.casefold().startswith(q) for k in e.keywords):
                s = 3
            elif q in e.generic_name.casefold() or any(q in k.casefold() for k in e.keywords) or exe.startswith(q):
                s = 4
            elif q in e.comment.casefold() or q in e.stem.casefold():
                s = 5
            else:
                continue
            scored.append((s, e.name.casefold(), e))
        scored.sort(key=lambda t: (t[0], t[1]))
        return [t[2] for t in scored[:limit]]


# ------------------------------------------------------------------ Exec line

class ExecError(ValueError):
    pass


def parse_exec(raw):
    """Split an Exec value into arguments (field codes still in).

    First the general value escapes (\\s, \\\\ ...), then the Exec quoting
    rules: arguments are separated by spaces; double-quoted arguments may
    contain spaces and the escapes \\" \\` \\$ \\\\."""
    value = unescape(raw)
    args, cur, i, n = [], [], 0, len(value)
    in_arg = False
    while i < n:
        c = value[i]
        if c == '"':
            in_arg = True
            i += 1
            while i < n and value[i] != '"':
                if value[i] == "\\" and i + 1 < n and value[i + 1] in '"`$\\':
                    cur.append(value[i + 1])
                    i += 2
                else:
                    cur.append(value[i])
                    i += 1
            if i >= n:
                raise ExecError(f"unterminated quote in Exec: {raw!r}")
            i += 1
        elif c == "\\" and i + 1 < n:
            # outside quotes a backslash escapes the next character
            # (g_shell_parse_argv, which `gio launch` uses)
            in_arg = True
            cur.append(value[i + 1])
            i += 2
        elif c in " \t\n":
            if in_arg:
                args.append("".join(cur))
                cur, in_arg = [], False
            i += 1
        else:
            in_arg = True
            cur.append(c)
            i += 1
    if in_arg:
        args.append("".join(cur))
    return args


def _uri_to_path(u):
    if u.startswith("file://"):
        from urllib.parse import unquote, urlsplit
        return unquote(urlsplit(u).path)
    return u


def _path_to_uri(p):
    if "://" in p:
        return p
    from urllib.parse import quote
    return "file://" + quote(os.path.abspath(p))


def expand_exec(entry, uris=(), raw_exec=None):
    """argv for an entry and the files/URIs it is opened with, as GLib does:
    %f/%u take the first item (the caller starts one instance per item if
    there are more), %F/%U take all, %i -> --icon ICON, %c -> Name,
    %k -> desktop file path, %% -> %, deprecated codes are dropped."""
    args = parse_exec(entry.exec if raw_exec is None else raw_exec)
    if not args:
        raise ExecError(f"{entry.id}: empty Exec")
    uris = list(uris)
    out = []
    for a in args:
        if a in ("%f", "%u"):
            if uris:
                out.append(_uri_to_path(uris[0]) if a == "%f" else _path_to_uri(uris[0]))
            continue
        if a in ("%F", "%U"):
            out.extend(_uri_to_path(u) if a == "%F" else _path_to_uri(u) for u in uris)
            continue
        if a == "%i":
            if entry.icon:
                out.extend(["--icon", entry.icon])
            continue
        res, j = [], 0
        while j < len(a):
            if a[j] == "%" and j + 1 < len(a):
                code = a[j + 1]
                j += 2
                if code == "%":
                    res.append("%")
                elif code == "c":
                    res.append(entry.name)
                elif code == "k":
                    res.append(entry.path or "")
                elif code in "fu" and uris:
                    res.append(_uri_to_path(uris[0]) if code == "f" else _path_to_uri(uris[0]))
                # %F %U %i inside a word, and the deprecated %d %D %n %N %v %m: dropped
                continue
            res.append(a[j])
            j += 1
        if res or not a.startswith("%"):
            out.append("".join(res))
    return out


def terminal_command(env=None):
    """The terminal for Terminal=true apps: Portals' own, else the Debian alternative."""
    env = os.environ if env is None else env
    path = env.get("PATH")
    for cand in (env.get("PORTALS_TERMINAL", ""), "portals-terminal", "x-terminal-emulator"):
        if cand and shutil.which(cand.split()[0], path=path):
            return shlex.split(cand) + ["-e"]
    return ["xterm", "-e"]


def launch_command(entry, uris=(), action=None, env=None, scope=True):
    """(argv, cwd) to start `entry` (optionally one of its [Desktop Action]s)."""
    env = os.environ if env is None else env
    raw = None
    if action:
        for aid, _name, _icon, aexec in entry.actions:
            if aid == action:
                raw = aexec
                break
        else:
            raise ExecError(f"{entry.id}: no action {action!r}")
    argv = expand_exec(entry, uris, raw)
    if entry.terminal:
        argv = terminal_command(env) + argv
    if scope and shutil.which("systemd-run", path=env.get("PATH")) and env.get("XDG_RUNTIME_DIR") \
            and os.path.isdir(os.path.join(env.get("XDG_RUNTIME_DIR", ""), "systemd")):
        # Like Plasma and GNOME: each app in its own transient scope, so it is
        # accounted for separately and survives a shell restart.
        unit = "app-portals-" + "".join(ch if ch.isalnum() or ch in "-_" else "_" for ch in entry.stem)
        unit = f"{unit}-{os.getpid()}-{_next_serial()}.scope"
        argv = ["systemd-run", "--user", "--scope", "--quiet", "--collect", "--slice=app.slice",
                f"--unit={unit}", "--"] + argv
    cwd = entry.workdir if entry.workdir and os.path.isdir(entry.workdir) else \
        (env.get("HOME") or os.path.expanduser("~"))
    return argv, cwd


_serial = [0]


def _next_serial():
    _serial[0] += 1
    return _serial[0]


def launch(entry, uris=(), action=None, env=None, popen=subprocess.Popen):
    """Start an app; returns the Popen object (reaped in the background).
    The app gets its own session, so closing the shell does not close it."""
    base = dict(os.environ if env is None else env)
    argv, cwd = launch_command(entry, uris, action, base)
    for k in ("DESKTOP_STARTUP_ID", "XDG_ACTIVATION_TOKEN", "QT_QPA_PLATFORM_PLUGIN_PATH",
              "QT_WAYLAND_SHELL_INTEGRATION", "QML2_IMPORT_PATH", "QML_IMPORT_PATH"):
        base.pop(k, None)
    base["GIO_LAUNCHED_DESKTOP_FILE"] = entry.path or ""
    p = popen(argv, cwd=cwd, env=base, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
              stderr=subprocess.DEVNULL, start_new_session=True, close_fds=True)
    if hasattr(p, "wait"):
        threading.Thread(target=p.wait, name="reap", daemon=True).start()
    return p
