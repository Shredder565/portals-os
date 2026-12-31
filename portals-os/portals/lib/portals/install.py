#!/usr/bin/env python3
"""portals-install: install a Windows program into its own Portals capsule.

  portals-install SETUP.exe|SETUP.msi [--silent] [--capsule NAME] [--bundle ID]
  portals-install --uninstall CAPSULE
  portals-install --list

Double-clicking an .exe or .msi in the file manager runs this. It:
  1. fingerprints the installer and works out its type (MSI, Inno Setup, NSIS, WiX),
  2. creates a capsule: a Btrfs snapshot of a clean template when the capsule
     store is on Btrfs, otherwise a fresh prefix through portals-run,
  3. runs the installer, silently when a profile or --silent says so,
  4. finds the Start Menu shortcuts the installer created and reads each .lnk,
  5. adds a Linux menu entry per shortcut, with the program's icon and a WIN badge.

--uninstall removes the menu entries, their icons and the whole capsule.
"""
import argparse
import glob
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

PROFILES = os.environ.get("PORTALS_PROFILES", "/usr/share/portals/profiles")
DATA = os.environ.get("XDG_DATA_HOME", os.path.expanduser("~/.local/share"))
ICONS = os.path.join(DATA, "portals", "icons")
APPS = os.path.join(DATA, "applications")

SILENT = {
    "msi": ["/qn"],
    "inno": ["/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART"],
    "nsis": ["/S"],
    "wix": ["/quiet", "/norestart"],
}
START_MENUS = [
    "drive_c/ProgramData/Microsoft/Windows/Start Menu/Programs",
    "drive_c/users/*/AppData/Roaming/Microsoft/Windows/Start Menu/Programs",
    "drive_c/users/*/Start Menu/Programs",
]
SKIP_SHORTCUT = re.compile(r"uninstall|readme|help|website|license|release notes", re.I)


def say(msg):
    print(f"portals-install: {msg}", flush=True)
    if shutil.which("notify-send") and os.environ.get("PORTALS_NOTIFY", "1") == "1":
        subprocess.run(["notify-send", "-a", "Portals", "Portals", msg], check=False,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def alert(msg):
    """A window for whoever double-clicked an installer: a notification is gone too soon for bad news."""
    if (sys.stderr.isatty() or os.environ.get("PORTALS_NOTIFY", "1") != "1"
            or os.environ.get("QT_QPA_PLATFORM") in ("offscreen", "minimal")
            or not (os.environ.get("WAYLAND_DISPLAY") or os.environ.get("DISPLAY"))):
        return
    try:
        from PySide6.QtWidgets import QApplication, QMessageBox
        app = QApplication.instance() or QApplication(["portals-install"])
        app.setDesktopFileName("portals-install")
        QMessageBox.warning(None, "Install with Portals", msg)
    except Exception as e:  # noqa: BLE001
        print(f"portals-install: no window: {e}", file=sys.stderr)


def die(msg):
    say(f"error: {msg}")
    alert(f"The program could not be installed.\n\n{msg}")
    sys.exit(1)


def have_runtime():
    root = os.environ.get("PORTALS_RUNTIMES", "/usr/lib/portals/runtimes")
    return bool(glob.glob(os.path.join(root, "*", "bin", "wine")))


def run_portals(*args, capture=False):
    r = subprocess.run(["portals-run", *args], check=False, text=True,
                       stdout=subprocess.PIPE if capture else None)
    if r.returncode != 0:
        die(f"portals-run {' '.join(args)} failed ({r.returncode})")
    return (r.stdout or "").strip()


# ---------------------------------------------------------------- installer

def fingerprint(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def installer_type(path):
    with open(path, "rb") as f:
        head = f.read(8)
        f.seek(0)
        data = f.read(8 << 20)        # markers sit in the stub, well inside 8 MB
    if head.startswith(b"\xd0\xcf\x11\xe0") or path.lower().endswith(".msi"):
        return "msi"
    if b"Inno Setup" in data:
        return "inno"
    if b"Nullsoft" in data or b"NullsoftInst" in data:
        return "nsis"
    if b".wixburn" in data:
        return "wix"
    return "unknown"


def load_profile(sha):
    for p in sorted(glob.glob(os.path.join(PROFILES, "*.json"))):
        try:
            with open(p) as f:
                prof = json.load(f)
        except (OSError, ValueError):
            continue
        if prof.get("sha256", "").lower() == sha:
            return prof
    return {}


def capsule_name(path, wanted=None):
    if wanted:
        base = wanted
    else:
        stem = os.path.splitext(os.path.basename(path))[0].lower()
        stem = re.sub(r"(setup|install(er)?|x64|x86|win(32|64)?|amd64|v?\d+([._-]\d+)*)", " ", stem)
        base = re.sub(r"[^a-z0-9]+", "-", stem).strip("-") or "app"
    name, n = base, 2
    while os.path.exists(run_portals("--capsule", name, "--path", capture=True)):
        name, n = f"{base}-{n}", n + 1
    return name


# ---------------------------------------------------------------- capsules

def is_btrfs(path):
    r = subprocess.run(["stat", "-f", "-c", "%T", path], capture_output=True, text=True)
    return r.stdout.strip() == "btrfs"


def bundle_of(capsule_path):
    with open(os.path.join(capsule_path, "capsule.json")) as f:
        return json.load(f)["bundle"]


def create_capsule(name, bundle):
    """Btrfs: snapshot a clean per-bundle template (seconds, almost no disk).
    Otherwise: let portals-run build a fresh prefix."""
    path = run_portals("--capsule", name, "--path", capture=True)
    root = os.path.dirname(path)
    os.makedirs(root, exist_ok=True)
    if is_btrfs(root) and shutil.which("btrfs"):
        tpl_root = os.path.join(root, ".templates")
        os.makedirs(tpl_root, exist_ok=True)
        args = ["--bundle", bundle] if bundle else []
        env = dict(os.environ, PORTALS_CAPSULES=tpl_root)
        bundle_id = bundle or run_portals("--default-bundle", capture=True)
        tpl = os.path.join(tpl_root, bundle_id)
        if not os.path.exists(os.path.join(tpl, "capsule.json")):
            say(f"preparing a clean template for bundle {bundle_id} (first time only)")
            if os.path.exists(tpl):
                delete_capsule(tpl)            # a half-made template from an earlier failure
            subprocess.run(["btrfs", "-q", "subvolume", "create", tpl], check=True)
            r = subprocess.run(["portals-run", "--capsule", bundle_id, "--init", *args], env=env)
            if r.returncode != 0:
                delete_capsule(tpl)
                die("could not prepare the template")
        subprocess.run(["btrfs", "-q", "subvolume", "snapshot", tpl, path], check=True)
        with open(os.path.join(path, "capsule.json")) as f:
            meta = json.load(f)
        meta["name"] = name
        meta["from_template"] = True
        with open(os.path.join(path, "capsule.json"), "w") as f:
            json.dump(meta, f, indent=2)
        return path
    run_portals("--capsule", name, "--init", *(["--bundle", bundle] if bundle else []))
    return path


def is_subvolume(path):
    return subprocess.run(["btrfs", "subvolume", "show", path], capture_output=True).returncode == 0


def delete_capsule(path):
    if os.path.isdir(path) and shutil.which("btrfs") and is_subvolume(path):
        subprocess.run(["btrfs", "-q", "subvolume", "delete", path], check=False)
    shutil.rmtree(path, ignore_errors=True)


# ---------------------------------------------------------------- shortcuts

def read_lnk(path):
    """Read a Windows .lnk (MS-SHLLINK): target path, arguments, icon, name."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 76 or struct.unpack_from("<I", data, 0)[0] != 0x4C:
        return None
    flags = struct.unpack_from("<I", data, 20)[0]
    icon_index = struct.unpack_from("<i", data, 56)[0]
    unicode = bool(flags & 0x80)
    pos = 76
    if flags & 0x01:                                    # HasLinkTargetIDList
        pos += 2 + struct.unpack_from("<H", data, pos)[0]
    target = None
    if flags & 0x02:                                    # HasLinkInfo
        li = pos
        size, hsize, liflags, _vol, local_off, _net, suffix_off = struct.unpack_from("<7I", data, li)
        if liflags & 0x01:
            def cstr(off, wide):
                if wide:
                    end = off
                    while data[end:end + 2] != b"\0\0":
                        end += 2
                    return data[off:end].decode("utf-16-le")
                return data[off:data.index(b"\0", off)].decode("latin-1")
            if hsize >= 0x24:
                local_u, suffix_u = struct.unpack_from("<2I", data, li + 28)
                target = cstr(li + local_u, True) if local_u else None
                suffix = cstr(li + suffix_u, True) if suffix_u else ""
            if not target:
                target = cstr(li + local_off, False)
                suffix = cstr(li + suffix_off, False) if suffix_off else ""
            target = target + suffix
        pos += size
    strings = {}
    for key, bit in (("name", 0x04), ("relative", 0x08), ("workdir", 0x10),
                     ("arguments", 0x20), ("icon", 0x40)):
        if flags & bit:
            n = struct.unpack_from("<H", data, pos)[0]
            pos += 2
            if unicode:
                strings[key] = data[pos:pos + 2 * n].decode("utf-16-le")
                pos += 2 * n
            else:
                strings[key] = data[pos:pos + n].decode("latin-1")
                pos += n
    return {"target": target, "icon_index": icon_index, **strings}


def win_to_linux(capsule, winpath):
    """C:\\Program Files\\App\\app.exe -> <capsule>/drive_c/Program Files/App/app.exe,
    matching each part case-insensitively as Windows does."""
    m = re.match(r"^([A-Za-z]):\\(.*)$", winpath or "")
    if not m:
        return None
    cur = os.path.join(capsule, "drive_" + m.group(1).lower())
    for part in [p for p in m.group(2).split("\\") if p]:
        if not os.path.isdir(cur):
            return None
        match = next((e for e in os.listdir(cur) if e.lower() == part.lower()), None)
        if match is None:
            return None
        cur = os.path.join(cur, match)
    return cur


def shortcuts(capsule):
    found = set()
    for pattern in START_MENUS:
        for root in glob.glob(os.path.join(capsule, pattern)):
            for dirpath, _dirs, files in os.walk(root):
                found.update(os.path.join(dirpath, f) for f in files if f.lower().endswith(".lnk"))
    return found


# ---------------------------------------------------------------- icons

def make_icon(exe, out_png):
    """Largest icon from the program, with a WIN badge. Returns the png path or None."""
    if not (exe and os.path.exists(exe) and shutil.which("wrestool")):
        return None
    try:
        from PIL import Image, ImageDraw, ImageFont
    except ImportError:
        return None
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(["wrestool", "-x", "-t", "14", "-o", tmp, exe],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
        icos = sorted(glob.glob(os.path.join(tmp, "*.ico")), key=os.path.getsize, reverse=True)
        if not icos:
            return None
        try:
            ico = Image.open(icos[0])
            best = max(ico.info.get("sizes", {ico.size}), key=lambda s: s[0] * s[1])
            ico.size = best
            img = ico.convert("RGBA").resize((256, 256), Image.LANCZOS)
        except Exception:
            return None
    d = ImageDraw.Draw(img)
    w, h = 118, 64
    box = (256 - w - 4, 256 - h - 4, 252, 252)
    d.rounded_rectangle(box, radius=14, fill=(37, 99, 235, 255), outline=(255, 255, 255, 255), width=4)
    try:
        font = ImageFont.truetype("DejaVuSans-Bold.ttf", 38)
    except OSError:
        font = ImageFont.load_default()
    d.text(((box[0] + box[2]) / 2, (box[1] + box[3]) / 2), "WIN", fill="white", font=font, anchor="mm")
    os.makedirs(os.path.dirname(out_png), exist_ok=True)
    img.save(out_png)
    return out_png


def slug(text):
    return re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-") or "app"


# ---------------------------------------------------------------- commands

def install(args):
    setup = os.path.abspath(args.installer)
    if not os.path.isfile(setup):
        die(f"{setup} not found")
    if not have_runtime():
        die("The Windows app runtime is missing. Portals downloads it by itself once it is installed on a PC "
            "(Portals Settings > Updates); then try again.")
    sha = fingerprint(setup)
    kind = installer_type(setup)
    prof = load_profile(sha)
    name = capsule_name(setup, args.capsule or prof.get("capsule"))
    say(f"installing {os.path.basename(setup)} ({kind}) into capsule {name}")

    path = create_capsule(name, args.bundle or prof.get("bundle"))
    before = shortcuts(path)

    silent = args.silent or prof.get("silent") is not None
    switches = prof.get("silent") or (SILENT.get(kind, []) if silent else [])
    if kind == "msi":
        cmd = ["--", "msiexec", "/i", setup, *switches]
    else:
        cmd = ["--", setup, *switches]
    r = subprocess.run(["portals-run", "--capsule", name, *cmd])
    bundle = bundle_of(path)
    server = os.path.join(os.environ.get("PORTALS_RUNTIMES", "/usr/lib/portals/runtimes"),
                          bundle, "bin", "wineserver")
    subprocess.run([server, "-w"], env=dict(os.environ, WINEPREFIX=path), check=False)

    added = sorted(shortcuts(path) - before)
    entries = []
    for lnk in added:
        title = os.path.splitext(os.path.basename(lnk))[0]
        if SKIP_SHORTCUT.search(title):
            continue
        info = read_lnk(lnk) or {}
        target = info.get("target")
        if not target or not target.lower().endswith(".exe"):
            continue
        exe = win_to_linux(path, target)
        icon_src = win_to_linux(path, (info.get("icon") or "").split(",")[0]) or exe
        icon = make_icon(icon_src, os.path.join(ICONS, f"portals-{name}-{slug(title)}.png"))
        cmd = ["portals-run", "--capsule", name, "--desktop-entry", title, "--exe", target]
        if icon:
            cmd += ["--icon", icon]
        entry = subprocess.run(cmd, capture_output=True, text=True, check=True).stdout.strip()
        entries.append({"title": title, "target": target, "entry": entry, "icon": icon})

    meta_path = os.path.join(path, "capsule.json")
    with open(meta_path) as f:
        meta = json.load(f)
    meta.update({"installer": {"file": os.path.basename(setup), "sha256": sha, "type": kind,
                               "exit_code": r.returncode},
                 "apps": entries})
    with open(meta_path, "w") as f:
        json.dump(meta, f, indent=2)

    if not entries:
        say(f"the installer finished (exit {r.returncode}) but added no program shortcut; "
            f"capsule {name} is kept for inspection")
        if r.returncode:
            alert(f"“{os.path.basename(setup)}” did not install: its setup program stopped with code {r.returncode}.\n\n"
                  "Not every Windows program works on Portals yet.")
        return 2
    say("added to the Start menu: " + ", ".join(e["title"] for e in entries))
    return 0


def uninstall(name):
    path = run_portals("--capsule", name, "--path", capture=True)
    if not os.path.isdir(path):
        die(f"no capsule called {name}")
    # Remove exactly what this capsule installed: the entries and icons recorded in
    # capsule.json, plus any menu entry that names this capsule. Never match by
    # file-name prefix, which would also hit capsule "name-2".
    files = set()
    try:
        with open(os.path.join(path, "capsule.json")) as f:
            for app in json.load(f).get("apps", []):
                files.update(x for x in (app.get("entry"), app.get("icon")) if x)
    except (OSError, ValueError):
        pass
    for desktop in glob.glob(os.path.join(APPS, "portals-*.desktop")):
        try:
            with open(desktop) as f:
                if f"X-Portals-Capsule={name}\n" in f.read():
                    files.add(desktop)
        except OSError:
            pass
    removed = 0
    for f in files:
        if os.path.exists(f):
            os.remove(f)
            removed += f.endswith(".desktop")
    delete_capsule(path)
    say(f"removed {name}: {removed} menu entr{'y' if removed == 1 else 'ies'} and its capsule")
    return 0


def main():
    p = argparse.ArgumentParser(prog="portals-install", description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("installer", nargs="?")
    p.add_argument("--silent", action="store_true", help="use the installer type's silent switches")
    p.add_argument("--capsule", help="capsule name (default: from the file name)")
    p.add_argument("--bundle", help="runtime bundle (default: newest)")
    p.add_argument("--uninstall", metavar="CAPSULE")
    p.add_argument("--list", action="store_true")
    a = p.parse_args()
    if a.list:
        return subprocess.run(["portals-run", "--list"]).returncode
    if a.uninstall:
        return uninstall(a.uninstall)
    if not a.installer:
        p.error("give an installer, --uninstall CAPSULE or --list")
    return install(a)


if __name__ == "__main__":
    sys.exit(main())
