"""Terminal settings (~/.config/portals-terminal.json) and colour schemes."""
import json
import os

DEFAULT_FONT_SIZE = 11
FONT_FAMILIES = ("Noto Sans Mono", "DejaVu Sans Mono", "Liberation Mono", "Monospace")

# 16 ANSI colours: black red green yellow blue magenta cyan white, then bright.
SCHEMES = {
    "Portals Dark": {
        "background": "#1E140C",
        "foreground": "#EFE3CF",
        "cursor": "#E8731A",
        "cursor_text": "#1E140C",
        "selection": "#5A3A1E",
        "ansi": ["#2A1E15", "#D9543F", "#8FB35A", "#E0A43A", "#5E8FC7", "#B5729A", "#5BAE9F", "#D8CBB5",
                 "#6B5A4A", "#F0745C", "#AED47A", "#F5C45E", "#83B0E3", "#D695BC", "#7FD0C0", "#FBF4E8"],
    },
    "Portals Light": {
        "background": "#FBF6EE",
        "foreground": "#2E2015",
        "cursor": "#E8731A",
        "cursor_text": "#FFFFFF",
        "selection": "#F3CFA8",
        "ansi": ["#2E2015", "#B93A26", "#4E7A23", "#9A6A00", "#2F5F9E", "#8C3F72", "#1F7A6E", "#CFC4B3",
                 "#6E5E4E", "#D9543F", "#5F9230", "#B98200", "#3D73BA", "#A6508A", "#2A968A", "#FFFFFF"],
    },
}
DEFAULT_SCHEME = "Portals Dark"

DEFAULTS = {
    "font_family": "",              # "" = first installed of FONT_FAMILIES
    "font_size": DEFAULT_FONT_SIZE,
    "scheme": DEFAULT_SCHEME,
    "cursor_blink": True,
    "window": [960, 600],
}


def config_path():
    base = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
    return os.path.join(base, "portals-terminal.json")


def load():
    conf = dict(DEFAULTS)
    try:
        with open(config_path(), encoding="utf-8") as f:
            data = json.load(f)
        if isinstance(data, dict):
            for k, v in data.items():
                if k in DEFAULTS and isinstance(v, type(DEFAULTS[k])):
                    conf[k] = v
    except (OSError, ValueError):
        pass
    try:
        conf["font_size"] = max(6, min(40, int(conf["font_size"])))
    except (TypeError, ValueError):
        conf["font_size"] = DEFAULT_FONT_SIZE
    if conf["scheme"] not in SCHEMES:
        conf["scheme"] = DEFAULT_SCHEME
    w = conf.get("window")
    if not (isinstance(w, list) and len(w) == 2 and all(isinstance(x, int) and x > 100 for x in w)):
        conf["window"] = list(DEFAULTS["window"])
    return conf


def save(conf):
    path = config_path()
    try:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        tmp = path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump({k: conf.get(k, v) for k, v in DEFAULTS.items()}, f, indent=2)
        os.replace(tmp, path)
        return True
    except OSError:
        return False
