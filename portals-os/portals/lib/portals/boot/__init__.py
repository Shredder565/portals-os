"""Starting Portals: boot splash, boot menu and "Advanced startup".

    assets     draws the boot splash (Plymouth) and boot menu (GRUB) pictures
    snapshots  lists the Snapper snapshots that can be started or restored
    restore    makes a snapshot the system again at the next start
    cli        `portals boot ...`

The Settings window can use list_snapshots(), plan_restore() and
restore_snapshot() directly for its "Advanced startup" page.
"""
from .snapshots import list_snapshots, Snapshot  # noqa: F401
from .restore import plan_restore, RestoreError  # noqa: F401
from .restore import restore as restore_snapshot  # noqa: F401
