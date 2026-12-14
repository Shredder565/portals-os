"""`portals os-install`: open the Install Portals window.
`portals os-install --plan`: print every command the install would run.
"""
import argparse
import locale as _locale
import os
import sys

from . import plan as P
from .runner import plan_text

USAGE = "portals os-install [--plan [options] | --auto-vbox]"


def parser():
    p = argparse.ArgumentParser(
        prog="portals os-install",
        description="Install Portals on this computer (erases one whole disk). "
                    "Without --plan the Install Portals window opens (needs root; "
                    "it asks for permission with pkexec).")
    p.add_argument("--plan", action="store_true",
                   help="only print the commands the install would run; nothing is changed")
    g = p.add_argument_group("options for --plan")
    g.add_argument("--disk", help="target disk (default: the first usable disk, or /dev/sdX)")
    g.add_argument("--firmware", choices=("uefi", "bios"),
                   help="boot mode (default: how this computer was started)")
    g.add_argument("--timezone", default="Etc/UTC")
    g.add_argument("--locale", default="")
    g.add_argument("--keyboard", default="us")
    g.add_argument("--hostname", default="")
    g.add_argument("--full-name", default="Portals User")
    g.add_argument("--username", default="")
    g.add_argument("--no-password", action="store_true")
    g.add_argument("--autologin", action="store_true")
    return p


def default_locale():
    lang = os.environ.get("LANG") or _locale.setlocale(_locale.LC_CTYPE, None) or ""
    lang = lang.split(".")[0]
    if not lang or lang in ("C", "POSIX"):
        return "en_US.UTF-8"
    return lang + ".UTF-8"


def build_plan(a):
    disk = a.disk
    if not disk:
        try:
            from .disks import list_disks
            usable = [d for d in list_disks() if d.usable]
            disk = usable[0].path if usable else "/dev/sdX"
        except Exception:  # noqa: BLE001 - only for printing
            disk = "/dev/sdX"
    user = a.username or P.derive_username(a.full_name) or "user"
    return P.Plan(disk=disk, firmware=a.firmware or P.detect_firmware(),
                  timezone=a.timezone, locale=a.locale or default_locale(),
                  keyboard=a.keyboard, hostname=a.hostname or P.derive_hostname(user),
                  full_name=a.full_name, username=user,
                  password="" if a.no_password else "example-password",
                  no_password=a.no_password, autologin=a.autologin,
                  source=P.detect_source())


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    if "--auto-vbox" in args:
        from . import auto
        return auto.run([x for x in args if x != "--auto-vbox"])
    if "--plan" in args or "-h" in args or "--help" in args:
        a = parser().parse_args(args)
        plan = build_plan(a)
        probs = [p for p in plan.problems() if "password" not in p.lower()]
        if probs:
            print("portals os-install: " + "\n".join(probs), file=sys.stderr)
            return 2
        sys.stdout.write(plan_text(plan))
        return 0
    if args:
        print(f"usage: {USAGE}", file=sys.stderr)
        return 2
    try:
        import PySide6.QtQml  # noqa: F401
        import PySide6.QtQuick  # noqa: F401
        from .. import installer_ui
    except ImportError as e:
        print("portals os-install: the installer window needs PySide6 with Qt Quick, which is "
              "not installed.\nInstall it with:  sudo apt install python3-pyside6.qtquick "
              f"python3-pyside6.qtqml qml6-module-qtquick qml6-module-qtquick-window  ({e})",
              file=sys.stderr)
        return 1
    return installer_ui.main([])


if __name__ == "__main__":
    sys.exit(main())
