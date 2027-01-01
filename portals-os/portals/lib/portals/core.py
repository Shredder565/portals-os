"""Shared Portals functions used by the command line and the windows.

Everything here is safe to import without a display. The GUI modules (apps,
settings) and the CLI (bin/portals) call only these functions, so behaviour is
the same whichever way the user gets to it.
"""
import glob
import json
import os
import shlex
import subprocess

from . import run as _run

APPS_DIR = os.path.join(os.environ.get("XDG_DATA_HOME", os.path.expanduser("~/.local/share")),
                        "applications")
THEME_CONF = os.path.join(os.environ.get("XDG_CONFIG_HOME", os.path.expanduser("~/.config")),
                          "portals-theme.conf")
UPDATE_STATE = "/var/lib/portals/update-state.json"


# ---------------------------------------------------------------- capsules ---

def capsules_root():
    return _run.capsules_root()


def list_capsules():
    """Installed Windows programs, one dict per capsule, newest first.

    Each dict: name, path, bundle, created (ISO time or ""), installer (file name
    or ""), apps (list of {title, target, entry, icon}), size_bytes (None until
    capsule_size() is called)."""
    root = capsules_root()
    out = []
    if not os.path.isdir(root):
        return out
    for name in os.listdir(root):
        if name.startswith("."):
            continue
        path = os.path.join(root, name)
        try:
            with open(os.path.join(path, "capsule.json")) as f:
                meta = json.load(f)
        except (OSError, ValueError):
            continue
        out.append({
            "name": name,
            "path": path,
            "bundle": meta.get("bundle", ""),
            "created": meta.get("created", ""),
            "installer": (meta.get("installer") or {}).get("file", ""),
            "apps": meta.get("apps", []),
            "size_bytes": None,
        })
    out.sort(key=lambda c: c["created"], reverse=True)
    return out


def capsule_size(path):
    total = 0
    for dirpath, _dirs, files in os.walk(path):
        for f in files:
            try:
                total += os.lstat(os.path.join(dirpath, f)).st_size
            except OSError:
                pass
    return total


def launch_app(entry_path):
    """Start a program the way the Start menu would (from its .desktop file)."""
    return subprocess.Popen(["gio", "launch", entry_path],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def install_file(path):
    """Run an installer (.exe/.msi) the same way a double-click does. Returns the Popen."""
    return subprocess.Popen(["portals", "install", path])


def uninstall(name):
    """Remove a capsule and its menu entries. Returns (ok, message)."""
    r = subprocess.run(["portals", "uninstall", name], capture_output=True, text=True)
    msg = (r.stdout + r.stderr).strip().splitlines()
    return r.returncode == 0, (msg[-1] if msg else "")


def repair(name):
    """Re-run wineboot in the capsule (fixes a half-updated prefix). Returns (ok, message)."""
    r = subprocess.run(["portals", "run", "--capsule", name, "wineboot", "-u"],
                       capture_output=True, text=True)
    return r.returncode == 0, "repaired" if r.returncode == 0 else (r.stderr.strip() or "failed")


INSTALLER_SUFFIXES = (".exe", ".msi")


def open_command(path):
    """The command that opens a file as a double-click does. Windows programs go straight to Portals' installer: xdg-open hands
    them to KDE, which refuses ("For security reasons, launching executables is not allowed in this context")."""
    if path.lower().endswith(INSTALLER_SUFFIXES) and os.path.isfile(path):
        return ["portals", "install", path]
    return ["xdg-open", path]


def open_path(path):
    return subprocess.Popen(open_command(path), stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                            start_new_session=True)


def open_folder(path):
    return subprocess.Popen(["xdg-open", path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


# ------------------------------------------------------------------- theme ---

THEME_DEFAULTS = {"MODE": "auto", "LIGHT_FROM": "07:00", "DARK_FROM": "19:00"}


def read_theme():
    conf = dict(THEME_DEFAULTS)
    try:
        with open(THEME_CONF) as f:
            for line in f:
                line = line.strip()
                if "=" in line and not line.startswith("#"):
                    k, v = line.split("=", 1)
                    if k in conf:
                        conf[k] = shlex.split(v)[0] if v.strip() else ""
    except OSError:
        pass
    return conf


def write_theme(mode=None, light_from=None, dark_from=None):
    conf = read_theme()
    if mode is not None:
        assert mode in ("auto", "light", "dark")
        conf["MODE"] = mode
    if light_from is not None:
        conf["LIGHT_FROM"] = light_from
    if dark_from is not None:
        conf["DARK_FROM"] = dark_from
    os.makedirs(os.path.dirname(THEME_CONF), exist_ok=True)
    with open(THEME_CONF, "w") as f:
        f.write("# Portals light/dark settings (Portals Settings writes this file)\n")
        for k in ("MODE", "LIGHT_FROM", "DARK_FROM"):
            f.write(f"{k}={conf[k]}\n")
    apply_theme_now()
    return conf


def apply_theme_now():
    subprocess.run(["portals", "theme"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


# ----------------------------------------------------------------- updates ---

def update_state():
    """Last result of `portals update`: {"checked": iso, "portals": tag, "runtime": tag,
    "available": {"portals": tag|None, "runtime": tag|None}}. Empty dict if never run."""
    try:
        with open(UPDATE_STATE) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def check_updates():
    """Ask GitHub what is newer (no root needed). Returns update_state()-shaped dict."""
    r = subprocess.run(["portals", "update", "--check", "--json"], capture_output=True, text=True)
    try:
        return json.loads(r.stdout)
    except ValueError:
        return {"error": (r.stderr or r.stdout).strip() or "could not check for updates"}


def install_updates():
    """Install available updates; asks for the password through pkexec. Returns Popen."""
    return subprocess.Popen(["pkexec", "portals", "update"])


# --------------------------------------------------------------- defaults ---

def default_app(mime):
    r = subprocess.run(["xdg-mime", "query", "default", mime], capture_output=True, text=True)
    return r.stdout.strip()


def set_default_app(mime, desktop_id):
    subprocess.run(["xdg-mime", "default", desktop_id, mime], check=False)


def windows_menu_entries():
    """All Start menu entries Portals created for Windows programs."""
    return sorted(glob.glob(os.path.join(APPS_DIR, "portals-*.desktop")))
