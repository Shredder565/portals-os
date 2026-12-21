"""The `portals` command: one program for everything Portals does."""
import argparse
import importlib
import json
import sys

try:
    from ._version import VERSION
except ImportError:  # running from the source tree
    VERSION = "0.2.0~dev"

HELP = """\
portals - run Windows programs on Portals

Each Windows program lives in its own "capsule" (a private Wine folder) that
uses one of the installed Windows runtimes.

Commands:
  portals install FILE      install a Windows program from its installer
                            (.exe or .msi); --silent, --capsule NAME, --bundle ID
  portals uninstall NAME    remove an installed program and its Start menu entries
  portals list              show installed programs and runtimes (--json for details)
  portals run ...           start a program inside a capsule
                            (example: portals run --capsule NAME wineboot -u;
                            see portals run --help)
  portals apps              open the Portals Apps window
  portals settings [PAGE]   open Portals Settings (PAGE: display, sound, network, bluetooth,
                            mouse, power, accounts, time, appearance, apps, defaults, updates, about)
  portals files [PATH]      open the Files window (the Portals file manager)
  portals terminal          open the Terminal (--workdir DIR, -e CMD ...)
  portals taskmgr           open Task Manager (--page performance|startup|details|services)
  portals notepad [FILE]    open Notepad
  portals dimensions [URL]  open Dimensions, the web browser (--private, --safe)
  portals regedit [NAME]    open the Registry Editor for a program's capsule (--key KEY, --read-only)
  portals os-install        install Portals onto this computer's disk (from the
                            live session; --plan shows the steps without doing them)
  portals update            Windows-style updates for Portals, the Windows runtime,
                            the Portals kernel and Debian: --check, --download,
                            --restart-install (install at restart), --status,
                            --pause DAYS, --resume; plain `portals update` installs now
  portals theme             switch between light and dark by time of day
  portals prewarm           get recently used apps ready in the background (--off, --on)
  portals boot ...          start-up helpers: snapshots, restore N (see portals boot --help)
  portals shell             the Portals desktop shell (preview session; --toggle start)
  portals login ...         sign-in screen: status, use portals|sddm, preview
  portals net ...           network: status, wifi list|connect|forget, airplane on|off,
                            ip, use portals|networkmanager (see portals net --help)
  portals bt ...            Bluetooth: status, list, scan, pair|unpair|connect|disconnect ADDR,
                            on|off, use portals|bluez (see portals bt --help)
  portals audio ...         sound: status, devices, volume [N|+N|-N], mute, default DEVICE,
                            use portals|pipewire (see portals audio --help)
  portals pkg ...           Portals packages (.ppkg): refresh, install, remove,
                            upgrade, list, files, owns, verify (see portals pkg --help)
  portals version           show the Portals version

The old commands portals-run and portals-install still work.
"""

COMMANDS = ("install", "uninstall", "list", "run", "apps", "settings", "files", "terminal", "taskmgr", "notepad", "dimensions", "regedit", "os-install", "update", "theme", "prewarm", "boot", "login", "shell", "net", "bt", "audio", "pkg", "version")


def _call(module, prog, args):
    """Run an old-style main() that reads sys.argv."""
    mod = importlib.import_module(f"portals.{module}")
    saved = sys.argv
    sys.argv = [prog, *args]
    try:
        return mod.main() or 0
    finally:
        sys.argv = saved


def _gui(module, args):
    try:
        mod = importlib.import_module(f"portals.{module}")
    except ImportError as e:
        name = getattr(e, "name", "") or ""
        if name.startswith("PySide6") or "PySide6" in str(e):
            print(f"portals {module}: the Portals windows need PySide6, which is not installed.\n"
                  "Install it with:  sudo apt install python3-pyside6.qtwidgets",
                  file=sys.stderr)
        else:
            print(f"portals {module}: not available in this version of Portals ({e})",
                  file=sys.stderr)
        return 1
    saved = sys.argv
    sys.argv = [f"portals-{module.replace('.', '-')}", *args]
    try:
        return mod.main() or 0
    finally:
        sys.argv = saved


def cmd_list(args):
    p = argparse.ArgumentParser(prog="portals list",
                                description="Show installed Windows programs and runtimes.")
    p.add_argument("--json", action="store_true", help="print every capsule as JSON")
    a = p.parse_args(args)
    from . import core, run
    caps = core.list_capsules()
    if a.json:
        print(json.dumps(caps, indent=2))
        return 0
    bundles = run.installed_bundles() if hasattr(run, "installed_bundles") else []
    print("Windows runtimes: " + (", ".join(bundles) if bundles
                                  else "none yet (sudo portals update installs one)"))
    if not caps:
        print("Installed programs: none")
        return 0
    print("Installed programs:")
    for c in caps:
        apps = ", ".join(x.get("title", "") for x in c["apps"]) or "no Start menu entries"
        print(f"  {c['name']}  (runtime {c['bundle'] or '?'}): {apps}")
    return 0


def cmd_version(args):
    print(f"portals {VERSION}")
    return 0


def cmd_install(args):
    if not args or args[0] in ("-h", "--help"):
        print("usage: portals install FILE [--silent] [--capsule NAME] [--bundle ID]\n\n"
              "Install a Windows program (.exe or .msi) into its own capsule and add it\n"
              "to the Start menu.\n\n"
              "  --silent        install without questions (if the installer allows it)\n"
              "  --capsule NAME  name of the capsule (default: from the file name)\n"
              "  --bundle ID     Windows runtime to use (default: the newest)")
        return 0 if args else 2
    return _call("install", "portals-install", args)


def cmd_uninstall(args):
    if len(args) != 1 or args[0] in ("-h", "--help"):
        print("usage: portals uninstall NAME\n\n"
              "Remove an installed Windows program (its capsule and Start menu entries).\n"
              "See the names with: portals list")
        return 0 if args[:1] in (["-h"], ["--help"]) else 2
    return _call("install", "portals-install", ["--uninstall", args[0]])


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    if not argv or argv[0] in ("-h", "--help", "help"):
        print(HELP, end="")
        return 0 if argv else 2
    cmd, rest = argv[0], argv[1:]
    if cmd in ("--version", "-V"):
        cmd = "version"
    if cmd == "run":
        return _call("run", "portals-run", rest)
    if cmd == "install":
        return cmd_install(rest)
    if cmd == "uninstall":
        return cmd_uninstall(rest)
    if cmd == "list":
        return cmd_list(rest)
    if cmd in ("apps", "settings", "files", "terminal", "taskmgr", "notepad", "dimensions"):
        return _gui(cmd, rest)
    if cmd == "regedit":
        return _gui("registry.editor", rest)
    if cmd == "os-install":
        from .osinstall import cli as oscli
        return oscli.main(rest)
    if cmd == "update":
        from . import update
        return update.main(rest)
    if cmd == "boot":
        from .boot import cli as bootcli
        return bootcli.main(rest)
    if cmd == "shell":
        return _gui("shell", rest)
    if cmd == "login":
        from .login import cli as logincli
        return logincli.main(rest)
    if cmd == "net":
        from .net import cli as netcli
        return netcli.main(rest)
    if cmd == "audio":
        from .audio import cli as audiocli
        return audiocli.main(rest)
    if cmd == "pkg":
        from .pkg import cli as pkgcli
        return pkgcli.main(rest)
    if cmd == "bt":
        from .bt import cli as btcli
        return btcli.main(rest)
    if cmd == "theme":
        from . import theme
        return theme.main(rest)
    if cmd == "prewarm":
        from . import prewarm
        return prewarm.main(rest)
    if cmd == "version":
        return cmd_version(rest)
    print(f"portals: unknown command '{cmd}'\n", file=sys.stderr)
    print(HELP, end="", file=sys.stderr)
    return 2
