"""Startup apps: XDG autostart entries, enabled/disabled for this user.

A user's file in ~/.config/autostart replaces the system one of the same name
(/etc/xdg/autostart). Disabling writes (or edits) the user's copy with
Hidden=true, which Plasma honours; enabling sets Hidden=false there, which
also overrides a system entry that is hidden by default.
"""
import configparser
import os

from .procs import read_desktop


def user_dir():
    return os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config"),
                        "autostart")


def system_dirs():
    dirs = (os.environ.get("XDG_CONFIG_DIRS") or "/etc/xdg").split(":")
    return [os.path.join(d, "autostart") for d in dirs if d]


def _true(v):
    return str(v).strip().lower() == "true"


def _runs_in(entry, desktop="KDE"):
    only = [x for x in entry.get("OnlyShowIn", "").split(";") if x]
    nots = [x for x in entry.get("NotShowIn", "").split(";") if x]
    if only and desktop not in only:
        return False
    return desktop not in nots


def list_startup(udir=None, sdirs=None, desktop="KDE"):
    """[{'file', 'id', 'name', 'command', 'icon', 'enabled', 'user', 'system'}] by name."""
    udir = udir or user_dir()
    sdirs = sdirs if sdirs is not None else system_dirs()
    found = {}
    for d in list(reversed(sdirs)) + [udir]:          # later wins
        try:
            names = sorted(os.listdir(d))
        except OSError:
            continue
        for n in names:
            if not n.endswith(".desktop"):
                continue
            path = os.path.join(d, n)
            e = read_desktop(path)
            if not e:
                continue
            rec = found.setdefault(n, {"id": n, "system": None, "user": None})
            rec["user" if d == udir else "system"] = path
            rec["entry"] = e
    out = []
    for n, rec in found.items():
        e = rec.pop("entry")
        if not _runs_in(e, desktop):
            continue
        enabled = not _true(e.get("Hidden", "false")) and \
            e.get("X-GNOME-Autostart-enabled", "true").strip().lower() != "false"
        rec.update({"file": rec["user"] or rec["system"], "name": e.get("Name", n[:-8]),
                    "command": e.get("Exec", ""), "icon": e.get("Icon", ""),
                    "comment": e.get("Comment", ""), "enabled": enabled,
                    "impact": "Not measured"})
        out.append(rec)
    out.sort(key=lambda r: r["name"].lower())
    return out


def _write_entry(path, entry):
    cp = configparser.RawConfigParser(interpolation=None)
    cp.optionxform = str
    cp.add_section("Desktop Entry")
    for k, v in entry.items():
        cp.set("Desktop Entry", k, v)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        cp.write(f, space_around_delimiters=False)
    os.replace(tmp, path)


def set_enabled(item, enabled, udir=None):
    """Enable/disable one list_startup() item for this user. Returns the user file path."""
    udir = udir or user_dir()
    target = os.path.join(udir, item["id"])
    src = item.get("user") or item.get("system") or item.get("file")
    entry = read_desktop(target) if os.path.exists(target) else read_desktop(src)
    if not entry:
        raise OSError(f"cannot read {src}")
    entry["Hidden"] = "false" if enabled else "true"
    if enabled and entry.get("X-GNOME-Autostart-enabled", "").lower() == "false":
        entry["X-GNOME-Autostart-enabled"] = "true"
    _write_entry(target, entry)
    return target
