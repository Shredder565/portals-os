"""The Snapper snapshots of / that "Advanced startup" can start or restore.

Snapper keeps each snapshot in /.snapshots/N/ (the @snapshots subvolume):
N/info.xml describes it and N/snapshot is the read-only copy of /. Reading
the files needs root (/.snapshots is mode 750), like snapper itself.
"""
import dataclasses
import glob
import os
import re
import xml.etree.ElementTree as ET

SNAPSHOT_DIR = "/.snapshots"


@dataclasses.dataclass
class Snapshot:
    number: int
    type: str = "single"          # single, pre or post
    date: str = ""                # "YYYY-MM-DD HH:MM:SS", UTC (Snapper's own format)
    description: str = ""
    cleanup: str = ""
    pre_number: int = 0
    kernel: str = ""              # newest kernel version in the snapshot's /boot
    path: str = ""                # .../N/snapshot

    @property
    def bootable(self):
        """It has a kernel and initrd, so the boot menu can start it."""
        return bool(self.kernel)

    @property
    def what(self):
        """'before apt', 'after apt' or the description (as in the boot menu)."""
        if self.type == "pre":
            return f"before {self.description or 'a change'}"
        if self.type == "post":
            return f"after {self.description or 'a change'}"
        return self.description or "snapshot"

    @property
    def title(self):
        """The boot menu entry's name (same text as 42_portals_snapshots)."""
        return f"Snapshot {self.number}: {self.what} ({self.date[:16]} UTC)"

    def as_dict(self):
        d = dataclasses.asdict(self)
        d["bootable"] = self.bootable
        d["title"] = self.title
        d["what"] = self.what
        return d


def _version_key(v):
    return [int(p) if p.isdigit() else p for p in re.split(r"(\d+)", v)]


def snapshot_kernel(path):
    """Newest kernel version under PATH/boot that also has an initrd ("" if none)."""
    found = []
    for k in glob.glob(os.path.join(path, "boot", "vmlinuz-*")):
        v = os.path.basename(k)[len("vmlinuz-"):]
        if os.path.isfile(os.path.join(path, "boot", f"initrd.img-{v}")):
            found.append(v)
    return max(found, key=_version_key) if found else ""


def read_info(path):
    """Parse one Snapper info.xml into a Snapshot (None if it is not one)."""
    try:
        root = ET.parse(path).getroot()
    except (OSError, ET.ParseError):
        return None
    if root.tag != "snapshot":
        return None

    def text(tag):
        el = root.find(tag)
        return (el.text or "").strip() if el is not None else ""

    try:
        num = int(text("num"))
    except ValueError:
        return None
    pre = text("pre_num")
    snap_dir = os.path.join(os.path.dirname(path), "snapshot")
    return Snapshot(number=num, type=text("type") or "single", date=text("date"),
                    description=text("description"), cleanup=text("cleanup"),
                    pre_number=int(pre) if pre.isdigit() else 0,
                    kernel=snapshot_kernel(snap_dir), path=snap_dir)


def list_snapshots(snapdir=SNAPSHOT_DIR):
    """All snapshots except 0 (the running system), newest first.

    Raises PermissionError when /.snapshots cannot be read (not root)."""
    if not os.path.isdir(snapdir):
        return []
    os.listdir(snapdir)  # raises PermissionError for non-root users
    out = []
    for name in os.listdir(snapdir):
        if not name.isdigit() or int(name) == 0:
            continue
        info = os.path.join(snapdir, name, "info.xml")
        snap = read_info(info) if os.path.isfile(info) else None
        if snap and os.path.isdir(snap.path):
            out.append(snap)
    out.sort(key=lambda s: s.number, reverse=True)
    return out


def get_snapshot(number, snapdir=SNAPSHOT_DIR):
    for s in list_snapshots(snapdir):
        if s.number == number:
            return s
    return None
