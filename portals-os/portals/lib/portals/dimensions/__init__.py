"""Dimensions: the Portals web browser (the Linux version of
Dimensions for Windows, dimensions/windows in the repository), built on
PySide6 and QtWebEngine.

  filters.py     the ad and tracker blocker (EasyList network rules)
  lists.py       EasyList / EasyPrivacy download and cache
  extensions.py  manifest.json and match patterns (content scripts)
  logic.py       address bar, HTTPS upgrade, Shields, data folders
  engine.py      QtWebEngine profiles, request interception, downloads
  window.py      the window, tabs, Shields and Downloads panels
  app.py         start-up, graphics safe mode, one instance per user

Entry point: main(argv=None) -> int  (used by `portals dimensions` and
/usr/bin/dimensions).
"""
import sys


def main(argv=None):
    try:
        from PySide6 import QtWebEngineWidgets  # noqa: F401
    except ImportError as e:
        if "PySide6" in str(e) or (getattr(e, "name", "") or "").startswith("PySide6"):
            print("dimensions: the browser needs Qt WebEngine for PySide6, which is not installed.\n"
                  "Install it with:  sudo apt install python3-pyside6.qtwebenginewidgets "
                  "python3-pyside6.qtwebchannel", file=sys.stderr)
            return 1
        raise
    from .app import main as app_main
    return app_main(argv) or 0


__all__ = ["main"]
