"""Finding the disks Portals can be installed on."""
import dataclasses
import json
import subprocess
from typing import List, Optional

from .plan import MIN_DISK_BYTES

LSBLK_CMD = ["lsblk", "-J", "-b", "-o", "NAME,PATH,SIZE,MODEL,TYPE,RM,TRAN,MOUNTPOINT,ROTA,FSTYPE"]
LIVE_MOUNTS = ("/run/live",)
SKIP_PREFIXES = ("loop", "zram", "ram", "sr", "fd")
# What a file system on the disk suggests is installed there (shown on the disk card).
FS_SYSTEMS = {"ntfs": "Windows", "bitlocker": "Windows", "ext4": "Linux", "ext3": "Linux",
              "btrfs": "Linux", "xfs": "Linux", "f2fs": "Linux", "crypto_luks": "Linux",
              "apfs": "macOS", "hfsplus": "macOS"}


@dataclasses.dataclass
class Disk:
    name: str           # sda
    path: str           # /dev/sda
    size: int           # bytes
    model: str = ""
    tran: str = ""      # sata, nvme, usb, ...
    removable: bool = False
    usable: bool = True
    reason: str = ""    # why it cannot be used (when usable is False)
    rotational: Optional[bool] = None   # True: spinning hard drive; None: unknown
    parts: int = 0      # partitions on it now
    used: int = 0       # bytes taken by those partitions
    systems: List[str] = dataclasses.field(default_factory=list)  # e.g. ["Windows"]

    @property
    def label(self):
        kind = {"nvme": "NVMe", "sata": "SATA", "usb": "USB", "ata": "ATA", "virtio": "Virtual",
                "scsi": "SCSI", "mmc": "SD card"}.get(self.tran, (self.tran or "").upper())
        model = self.model or "Disk"
        return f"{model} ({kind})" if kind else model


def _bool(v):
    if isinstance(v, bool):
        return v
    return str(v).strip().lower() in ("1", "true")


def _int(v):
    try:
        return int(v)
    except (TypeError, ValueError):
        return 0


def _walk(node):
    yield node
    for ch in node.get("children") or []:
        yield from _walk(ch)


def _mounts(node):
    out = []
    for n in _walk(node):
        mp = n.get("mountpoint")
        mps = n.get("mountpoints")
        for m in ([mp] if mp else []) + list(mps or []):
            if m and m not in out:
                out.append(m)
    return out


def parse_lsblk(text, live_devices=(), min_size=MIN_DISK_BYTES):
    """Disks from `lsblk -J -b` output.

    loop/zram/CD devices are left out entirely, and so is the disk the live
    system was started from (anything mounted under /run/live, or a device named
    in live_devices, e.g. the source of /run/live/medium). Disks that are too
    small or in use are returned with usable=False and a reason."""
    data = json.loads(text) if isinstance(text, str) else text
    live = {d for d in live_devices if d}
    live |= {d.rsplit("/", 1)[-1] for d in live}
    disks = []
    for node in data.get("blockdevices", []):
        name = node.get("name") or ""
        if node.get("type") != "disk" or name.startswith(SKIP_PREFIXES):
            continue
        nodes = list(_walk(node))
        if any((n.get("name") in live or n.get("path") in live) for n in nodes):
            continue
        mounts = _mounts(node)
        if any(m.startswith(LIVE_MOUNTS) for m in mounts):
            continue
        d = Disk(name=name, path=node.get("path") or f"/dev/{name}",
                 size=_int(node.get("size")), model=(node.get("model") or "").strip(),
                 tran=(node.get("tran") or "").strip(), removable=_bool(node.get("rm")))
        d.rotational = None if node.get("rota") is None else _bool(node.get("rota"))
        parts = [n for n in nodes[1:] if n.get("type") == "part"]
        d.parts = len(parts)
        d.used = min(d.size, sum(_int(n.get("size")) for n in parts))
        for n in nodes[1:]:
            sysname = FS_SYSTEMS.get((n.get("fstype") or "").lower())
            if sysname and sysname not in d.systems:
                d.systems.append(sysname)
        busy = [m for m in mounts if m != "[SWAP]"]
        if d.size < min_size:
            d.usable, d.reason = False, f"too small (needs at least {min_size // 1024 ** 3} GB)"
        elif busy:
            d.usable, d.reason = False, "in use (mounted at " + ", ".join(busy[:3]) + ")"
        elif "[SWAP]" in mounts:
            d.usable, d.reason = False, "in use as swap"
        disks.append(d)
    return disks


def live_medium_devices():
    """Devices the live system runs from (e.g. /dev/sdb1, /dev/sr0)."""
    out = []
    for mp in ("/run/live/medium", "/run/live/persistence"):
        try:
            r = subprocess.run(["findmnt", "-n", "-o", "SOURCE", mp], capture_output=True,
                               text=True, timeout=10)
        except (OSError, subprocess.SubprocessError):
            continue
        for line in r.stdout.splitlines():
            if line.strip().startswith("/dev/"):
                out.append(line.strip())
    return out


def list_disks():
    """Disks on this computer (real lsblk call)."""
    r = subprocess.run(LSBLK_CMD, capture_output=True, text=True, timeout=30)
    if r.returncode != 0:
        raise RuntimeError(f"lsblk failed: {r.stderr.strip()}")
    return parse_lsblk(r.stdout, live_medium_devices())
