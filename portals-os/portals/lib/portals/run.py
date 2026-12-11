#!/usr/bin/env python3
"""portals-run: run a Windows program inside a Portals capsule.

A capsule is a private Wine prefix pinned to one runtime bundle.

  portals-run --capsule NAME --init [--bundle ID]
  portals-run --capsule NAME [--] PROGRAM [ARGS...]
  portals-run --capsule NAME --desktop-entry "App Name" --exe 'C:\\path\\app.exe'
  portals-run --capsule NAME --path
  portals-run --list

Phase 2 keeps this deliberately small; Phase 3's portals-compat service drives it.
"""
import argparse
import datetime
import json
import os
import re
import shutil
import subprocess
import sys

RUNTIMES = os.environ.get("PORTALS_RUNTIMES", "/usr/lib/portals/runtimes")
SYSTEM_CAPSULES = "/var/lib/portals/capsules"
D3D_OVERRIDES = "d3d8,d3d9,d3d10core,d3d11,dxgi,d3d12,d3d12core=n,b"
# Portals makes the menu entries itself; stop Wine creating its own duplicates
# and file associations outside Portals' control.
NO_WINE_MENUS = "winemenubuilder.exe=d"


def die(msg):
    print(f"portals-run: {msg}", file=sys.stderr)
    sys.exit(1)


def capsules_root():
    if "PORTALS_CAPSULES" in os.environ:
        return os.environ["PORTALS_CAPSULES"]
    user_dir = os.path.join(SYSTEM_CAPSULES, os.environ.get("USER", str(os.getuid())))
    if os.access(SYSTEM_CAPSULES, os.W_OK) or os.path.isdir(user_dir):
        return user_dir
    return os.path.join(os.path.expanduser("~"), ".local/share/portals/capsules")


def installed_bundles():
    if not os.path.isdir(RUNTIMES):
        return []
    return sorted(d for d in os.listdir(RUNTIMES)
                  if os.path.exists(os.path.join(RUNTIMES, d, "bin", "wine")))


def default_bundle():
    pinned = "/etc/portals/default-bundle"
    if os.path.exists(pinned):
        with open(pinned) as f:
            return f.read().strip()
    bundles = installed_bundles()
    if not bundles:
        die(f"no runtime bundles installed under {RUNTIMES}")
    return bundles[-1]


def vulkan_api_version():
    """Highest Vulkan API version reported by any GPU, as (major, minor), or None."""
    try:
        out = subprocess.run(["vulkaninfo", "--summary"], capture_output=True,
                             text=True, timeout=20).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    versions = [(int(a), int(b)) for a, b in re.findall(r"apiVersion\s*=\s*(\d+)\.(\d+)", out)]
    return max(versions) if versions else None


def to_windows_path(arg):
    """Files handed over by the desktop arrive as Linux paths; Windows apps need
    Windows paths. Wine maps the Linux root to drive Z:."""
    if arg.startswith("/") and os.path.exists(arg):
        return "Z:" + arg.replace("/", "\\")
    return arg


class Capsule:
    def __init__(self, name):
        if not re.fullmatch(r"[A-Za-z0-9._-]+", name):
            die(f"bad capsule name {name!r}")
        self.name = name
        self.path = os.path.join(capsules_root(), name)
        self.meta_path = os.path.join(self.path, "capsule.json")

    @property
    def exists(self):
        return os.path.exists(self.meta_path)

    def meta(self):
        with open(self.meta_path) as f:
            return json.load(f)

    def save_meta(self, meta):
        with open(self.meta_path, "w") as f:
            json.dump(meta, f, indent=2)

    def bundle_dir(self, bundle):
        d = os.path.join(RUNTIMES, bundle)
        if not os.path.exists(os.path.join(d, "bin", "wine")):
            die(f"runtime bundle {bundle} is not installed")
        return d

    def env(self, bundle):
        env = dict(os.environ)
        env["WINEPREFIX"] = self.path
        env.setdefault("WINEDEBUG", "-all")
        env["WINEDLLOVERRIDES"] = D3D_OVERRIDES + ";" + NO_WINE_MENUS + (";" + env["WINEDLLOVERRIDES"]
                                                   if "WINEDLLOVERRIDES" in os.environ else "")
        env["PATH"] = os.path.join(self.bundle_dir(bundle), "bin") + os.pathsep + env["PATH"]
        return env

    def wine(self, bundle, *args, check=True):
        wine = os.path.join(self.bundle_dir(bundle), "bin", "wine")
        return subprocess.run([wine, *args], env=self.env(bundle), check=check)

    def init(self, bundle):
        # An existing empty folder is fine (for example a Btrfs subvolume made for it).
        if os.path.exists(self.path) and os.listdir(self.path):
            die(f"{self.path} exists but is not a finished capsule; remove it first")
        os.makedirs(self.path, exist_ok=True)
        server = os.path.join(self.bundle_dir(bundle), "bin", "wineserver")
        try:
            # Graphics: DXVK 3.x needs Vulkan 1.4; older drivers get DXVK 2.x.
            api = vulkan_api_version()
            graphics = "dxvk" if api is None or api >= (1, 4) else "dxvk-legacy"
            # wineboot can exit non-zero on harmless warnings; judge by the prefix it leaves.
            self.wine(bundle, "wineboot", "--init", check=False)
            subprocess.run([server, "--wait"], env=self.env(bundle), check=False)
            if not os.path.exists(os.path.join(self.path, "system.reg")):
                die(f"wineboot did not create a prefix in {self.path}")
            # Prefer Wine's Wayland driver on a Wayland desktop, X11 otherwise.
            drivers = "wayland,x11" if os.environ.get("WAYLAND_DISPLAY") else "x11"
            self.wine(bundle, "reg", "add", r"HKCU\Software\Wine\Drivers", "/v", "Graphics",
                      "/d", drivers, "/f")
            self.install_translators(bundle, graphics)
            subprocess.run([server, "--wait"], env=self.env(bundle), check=False)
        except BaseException:
            # Stop this capsule's wineserver before deleting, or it keeps writing
            # registry files into the folder being removed.
            subprocess.run([server, "-k"], env=self.env(bundle), check=False,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            for entry in os.listdir(self.path):
                p = os.path.join(self.path, entry)
                shutil.rmtree(p, ignore_errors=True) if os.path.isdir(p) else os.remove(p)
            try:
                os.rmdir(self.path)   # fails harmlessly on a Btrfs subvolume; the caller removes it
            except OSError:
                pass
            raise
        # Written last: a capsule only "exists" once it is fully set up.
        self.save_meta({"name": self.name, "bundle": bundle, "graphics": graphics,
                        "created": datetime.datetime.now(datetime.timezone.utc).isoformat()})
        print(f"capsule {self.name} ready at {self.path} (bundle {bundle}, {graphics})")

    def install_translators(self, bundle, graphics):
        share = os.path.join(self.bundle_dir(bundle), "share", "portals")
        win = os.path.join(self.path, "drive_c", "windows")
        copies = [(os.path.join(share, graphics, "x64"), "system32"),
                  (os.path.join(share, graphics, "x32"), "syswow64"),
                  (os.path.join(share, "vkd3d-proton", "x64"), "system32"),
                  (os.path.join(share, "vkd3d-proton", "x86"), "syswow64")]
        count = 0
        for src, dst in copies:
            if not os.path.isdir(src) or not os.path.isdir(os.path.join(win, dst)):
                continue
            for dll in os.listdir(src):
                if dll.lower().endswith(".dll"):
                    shutil.copy2(os.path.join(src, dll), os.path.join(win, dst, dll))
                    count += 1
        print(f"installed {count} graphics translator DLLs")

    def run(self, bundle_override, program, args):
        meta = self.meta()
        bundle = meta["bundle"]
        if bundle_override and bundle_override != bundle:
            print(f"capsule {self.name} is pinned to bundle {bundle}; ignoring {bundle_override}",
                  file=sys.stderr)
        bindir = os.path.join(self.bundle_dir(bundle), "bin")
        if program == "wineserver":
            # Not a Windows program: run the bundle's own wineserver for this capsule
            # (e.g. `portals run --capsule NAME wineserver -k` ends all its programs).
            server = os.path.join(bindir, "wineserver")
            os.execve(server, [server, *args], self.env(bundle))
        wine = os.path.join(bindir, "wine")
        os.execve(wine, [wine, program, *[to_windows_path(a) for a in args]], self.env(bundle))

    def desktop_entry(self, title, exe, icon=None):
        apps = os.path.join(os.environ.get("XDG_DATA_HOME",
                                           os.path.expanduser("~/.local/share")), "applications")
        os.makedirs(apps, exist_ok=True)
        slug = re.sub(r"[^a-z0-9]+", "-", title.lower()).strip("-")
        path = os.path.join(apps, f"portals-{self.name}-{slug}.desktop")
        # Desktop Entry spec: a literal backslash inside a quoted Exec argument is
        # written as four backslashes (string escape, then quoting escape).
        exe_escaped = exe.replace("\\", "\\\\\\\\")
        with open(path, "w") as f:
            f.write("[Desktop Entry]\n"
                    "Type=Application\n"
                    f"Name={title}\n"
                    f"Comment=Windows app (Portals capsule {self.name})\n"
                    f"Exec=portals-run --capsule {self.name} -- \"{exe_escaped}\" %F\n"
                    f"Icon={icon or 'portals-windows-app'}\n"
                    "Categories=Portals;\n"
                    f"X-Portals-Capsule={self.name}\n"
                    "StartupNotify=true\n")
        print(path)
        return path


def main():
    p = argparse.ArgumentParser(prog="portals-run", description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--capsule")
    p.add_argument("--bundle")
    p.add_argument("--init", action="store_true")
    p.add_argument("--desktop-entry", metavar="TITLE")
    p.add_argument("--exe", help="Windows path for --desktop-entry")
    p.add_argument("--icon", help="icon file or name for --desktop-entry")
    p.add_argument("--list", action="store_true", help="list bundles and capsules")
    p.add_argument("--path", action="store_true", help="print the capsule's folder")
    p.add_argument("--default-bundle", action="store_true", help="print the bundle new capsules use")
    p.add_argument("program", nargs="?")
    p.add_argument("args", nargs=argparse.REMAINDER)
    a = p.parse_args()

    if a.default_bundle:
        print(default_bundle())
        return
    if a.list:
        print("bundles:", " ".join(installed_bundles()) or "(none)")
        root = capsules_root()
        names = sorted(n for n in os.listdir(root) if not n.startswith(".")) if os.path.isdir(root) else []
        print("capsules:", " ".join(names) or "(none)")
        return
    if not a.capsule:
        die("--capsule is required")
    cap = Capsule(a.capsule)

    if a.path:
        print(cap.path)
        return
    if a.init:
        if cap.exists:
            die(f"capsule {cap.name} already exists")
        cap.init(a.bundle or default_bundle())
        return
    if not cap.exists:
        die(f"capsule {cap.name} does not exist; create it with --init")
    if a.desktop_entry:
        if not a.exe:
            die("--desktop-entry needs --exe")
        cap.desktop_entry(a.desktop_entry, a.exe, a.icon)
        return
    if not a.program:
        die("nothing to run")
    args = a.args[1:] if a.args[:1] == ["--"] else a.args
    cap.run(a.bundle, a.program, args)


if __name__ == "__main__":
    main()
