"""Portals Files: a Windows 11 File Explorer-style file manager.

Entry point: main(argv=None) -> int  (used by `portals files [PATH]`).
"""
from .app import main  # noqa: F401  (imports PySide6; the CLI reports if it is missing)

__all__ = ["main"]
