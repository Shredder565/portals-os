"""Per-user settings of Portals Files (~/.config/portals-files.json)."""
import copy
import json
import os

VIEWS = ("details", "large", "small", "list")

DEFAULTS = {
    "view": "details",
    # widths of the Details columns, by name
    "columns": {"name": 320, "date": 170, "type": 160, "size": 100},
    "show_hidden": False,
    # [column, descending]; columns as in QFileSystemModel: 0 name, 1 size, 2 type, 3 date
    "sort": [0, False],
    "window": [1100, 700],
    "nav_width": 230,
    # show and copy paths as C:\home\neil (the folders are still Linux folders)
    "windows_paths": True,
    # remembered drive letters: {"uuid:<fs uuid>" or "dev:<device>|<label>": "E"}
    "drives": {},
}


def path():
    base = os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config")
    return os.path.join(base, "portals-files.json")


def load():
    conf = copy.deepcopy(DEFAULTS)
    try:
        with open(path()) as f:
            data = json.load(f)
    except (OSError, ValueError):
        return conf
    if not isinstance(data, dict):
        return conf
    for key, default in DEFAULTS.items():
        val = data.get(key)
        if val is None or type(val) is not type(default):
            continue
        if key == "drives":
            conf[key] = {k: v.upper() for k, v in val.items() if isinstance(k, str)
                         and isinstance(v, str) and len(v) == 1 and v.isalpha() and v.isascii()}
        elif isinstance(default, dict):
            conf[key].update({k: v for k, v in val.items() if isinstance(v, int) and v > 10})
        else:
            conf[key] = val
    if conf["view"] not in VIEWS:
        conf["view"] = "details"
    return conf


def save(conf):
    p = path()
    try:
        os.makedirs(os.path.dirname(p), exist_ok=True)
        tmp = p + ".tmp"
        with open(tmp, "w") as f:
            json.dump(conf, f, indent=2)
        os.replace(tmp, p)
    except OSError:
        pass
