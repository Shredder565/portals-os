"""The Portals shell: taskbar, Start, Quick Settings, notifications and
desktop for Wayland compositors with wlr-layer-shell (`portals shell`)."""


def main(argv=None):
    from .app import main as _main
    return _main(argv)
