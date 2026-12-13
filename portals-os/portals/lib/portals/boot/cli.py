"""`portals boot`: start-up settings and "Advanced startup".

    portals boot snapshots [--json]          list the snapshots the boot menu offers
    portals boot restore N [--dry-run] [-y]  make snapshot N the system at the next start
    portals boot assets plymouth|grub DIR    draw the splash / boot menu pictures (postinst)
"""
import argparse
import json
import sys

from . import restore as restore_mod
from .snapshots import list_snapshots

HELP = """\
usage: portals boot COMMAND

Start-up settings ("Advanced startup").

Commands:
  portals boot snapshots [--json]     list the snapshots that can be started
                                      from the boot menu (needs sudo)
  portals boot restore N              make snapshot N the system from the next
                                      start (needs sudo; --dry-run shows the steps)
  portals boot assets plymouth DIR    draw the start-up screen pictures
  portals boot assets grub DIR        draw the boot menu pictures and fonts
  portals boot install-bootmgr        start Portals with the Portals Boot Manager
                                      (GRUB stays as the fallback; --dry-run)
  portals boot uninstall-bootmgr      go back to GRUB
  portals boot sync-bootmgr           copy kernels and snapshots to the EFI partition
  portals boot --menu-next-boot       show the boot menu at the next start
  portals boot bootmgr-status         what the boot manager will start

To open the boot menu, hold Shift or press Esc while the computer starts.
"""


def cmd_snapshots(args):
    p = argparse.ArgumentParser(prog="portals boot snapshots")
    p.add_argument("--json", action="store_true")
    p.add_argument("--dir", default="/.snapshots", help=argparse.SUPPRESS)
    a = p.parse_args(args)
    try:
        snaps = list_snapshots(a.dir)
    except PermissionError:
        print("portals boot snapshots: needs administrator rights: sudo portals boot snapshots",
              file=sys.stderr)
        return 1
    if a.json:
        print(json.dumps([s.as_dict() for s in snaps], indent=2))
        return 0
    if not snaps:
        print("No snapshots yet. Portals makes one before and after every update.")
        return 0
    for s in snaps:
        mark = "" if s.bootable else "   (cannot be started: no kernel)"
        print(f"{s.number:>5}  {s.date[:16]}  {s.what}{mark}")
    print("\nStart one from the boot menu (Advanced startup), or keep it with: "
          "sudo portals boot restore NUMBER")
    return 0


def cmd_restore(args):
    p = argparse.ArgumentParser(prog="portals boot restore",
                                description="Make a snapshot the system from the next start. "
                                "The current system is kept next to it, so this can be undone.")
    p.add_argument("number", type=int)
    p.add_argument("--dry-run", "-n", action="store_true", help="only show the steps")
    p.add_argument("--yes", "-y", action="store_true", help="do not ask")
    p.add_argument("--dir", default="/.snapshots", help=argparse.SUPPRESS)
    a = p.parse_args(args)
    try:
        if not a.dry_run and not a.yes:
            restore_mod.plan_restore(a.number, a.dir)  # check before asking
            answer = input(f"Make snapshot {a.number} the system from the next start? "
                           "Your files in /home are not changed. [y/N] ")
            if answer.strip().lower() not in ("y", "yes"):
                print("Nothing changed.")
                return 1
        restore_mod.restore(a.number, dry_run=a.dry_run, snapdir=a.dir)
    except PermissionError:
        print("portals boot restore: needs administrator rights: "
              f"sudo portals boot restore {a.number}", file=sys.stderr)
        return 1
    except restore_mod.RestoreError as e:
        print(f"portals boot restore: {e}", file=sys.stderr)
        return 1
    return 0


def cmd_assets(args):
    p = argparse.ArgumentParser(prog="portals boot assets")
    p.add_argument("kind", choices=["plymouth", "grub"])
    p.add_argument("dest")
    p.add_argument("--no-fonts", action="store_true", help="grub: skip grub-mkfont")
    a = p.parse_args(args)
    from . import assets
    if a.kind == "plymouth":
        made = assets.make_plymouth(a.dest)
    else:
        made = assets.make_grub(a.dest, fonts=not a.no_fonts)
    print(f"portals boot assets: {len(made)} files in {a.dest}")
    return 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    if not argv or argv[0] in ("-h", "--help", "help"):
        print(HELP, end="")
        return 0 if argv else 2
    cmd, rest = argv[0], argv[1:]
    if cmd == "snapshots":
        return cmd_snapshots(rest)
    if cmd == "restore":
        return cmd_restore(rest)
    if cmd == "assets":
        return cmd_assets(rest)
    from . import bootmgr
    if cmd in bootmgr.COMMANDS:          # install-bootmgr, --menu-next-boot, ...
        return bootmgr.main(argv)
    print(f"portals boot: unknown command '{cmd}'\n", file=sys.stderr)
    print(HELP, end="", file=sys.stderr)
    return 2
