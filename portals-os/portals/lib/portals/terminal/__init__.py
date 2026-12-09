"""Portals Terminal: a Windows Terminal-style terminal emulator (tabs,
256 colours / true colour, scrollback, mouse selection), built on PySide6.
The screen engine is the Rust core (portals-term-core) when installed, else
the pyte VT100/xterm emulator (see backend.py).

Entry point: main(argv=None) -> int  (used by `portals terminal`).
"""
import sys


def main(argv=None):
    from . import backend
    try:
        backend.choose()
    except ImportError as e:            # PORTALS_TERM_BACKEND=rust without the module
        print(f"portals terminal: {e}", file=sys.stderr)
        return 1
    if not backend.available_backends():
        print("portals terminal: the Terminal needs its screen engine: portals-term-core or pyte.\n"
              "Install it with:  sudo apt install portals-term-core  (or python3-pyte)",
              file=sys.stderr)
        return 1
    try:
        from .app import main as app_main
    except ImportError as e:
        if "PySide6" in str(e) or (getattr(e, "name", "") or "").startswith("PySide6"):
            print("portals terminal: the Portals windows need PySide6, which is not installed.\n"
                  "Install it with:  sudo apt install python3-pyside6.qtwidgets", file=sys.stderr)
            return 1
        raise
    return app_main(argv) or 0


__all__ = ["main"]
