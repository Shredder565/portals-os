"""Install Portals: the window that installs Portals from the live session.

`portals os-install` lands here. The window itself is Qt Quick (QML in
/usr/share/portals/osinstall/qml) driven by portals.osinstall.gui.Installer;
this module only makes sure it runs as root (through pkexec, which needs the
display variables passed along) and then opens it.

v1 erases one whole disk (no dual boot, no manual partitioning).
"""
import os
import subprocess
import sys

# Older names, kept for callers that imported them from here.
from .osinstall.choices import (KEYBOARDS, LANGUAGES, current_keyboard,  # noqa: F401
                                current_locale, current_timezone, disk_size,
                                firmware_name, list_timezones)

PASS_ENV = ("DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "XDG_SESSION_TYPE",
            "XDG_CURRENT_DESKTOP", "KDE_FULL_SESSION", "KDE_SESSION_VERSION",
            "QT_QPA_PLATFORMTHEME", "QT_QPA_PLATFORM", "QT_QUICK_BACKEND",
            "QT_SCALE_FACTOR", "QT_SCREEN_SCALE_FACTORS", "LANG", "LANGUAGE")


def relaunch_as_root():
    """Run this window again as root through pkexec (which drops the
    environment, so the display variables are passed explicitly). The user's
    reduced-motion choice is read here, where their settings are."""
    from .osinstall.choices import reduced_motion
    lib = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    env = [f"{k}={os.environ[k]}" for k in PASS_ENV if os.environ.get(k)]
    env.append(f"PORTALS_REDUCED_MOTION={'1' if reduced_motion() else '0'}")
    env.append(f"PYTHONPATH={lib}")
    argv = ["pkexec", "env", *env, sys.executable, "-m", "portals.installer_ui"]
    try:
        return subprocess.call(argv)
    except OSError as e:
        print(f"Install Portals needs administrator rights and pkexec failed: {e}",
              file=sys.stderr)
        return 1


def main(argv=None):
    """Open the Install Portals window. argv: extra arguments (unused for now)."""
    argv = list(argv if argv is not None else sys.argv[1:])
    if os.geteuid() != 0 and not os.environ.get("PORTALS_INSTALLER_NO_ROOT"):
        return relaunch_as_root()
    from .osinstall import gui
    return gui.run(argv)


if __name__ == "__main__":
    sys.exit(main())
