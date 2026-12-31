"""Finding the disks Portals can be installed on."""
import dataclasses
import json
import re
import subprocess
from typing import List, Optional

from .plan import MIN_DISK_BYTES, MIN_FREE_BYTES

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

    pttype: str = ""    # gpt, dos, "" (unknown or none)
    free_start: int = 0     # the largest unused stretch, in bytes, aligned to 1 MiB
    free_size: int = 0
    next_part: int = 0      # the number a new partition gets
    mode: str = "erase"     # offers(): "erase" the disk or install "alongside" what is on it

    @property
    def key(self):
        """What the user picks: a disk to erase, or the unused space of one."""
        return self.path + ("#free" if self.mode == "alongside" else "")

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


MIB = 1024 ** 2


def free_space(table):
    """(start, size, next partition number) of the largest unused stretch of a GPT disk, in bytes and whole MiB.
    table: `sfdisk --json` (text or parsed). (0, 0, 0) when there is none or the table is not GPT."""
    t = (json.loads(table) if isinstance(table, str) else table).get("partitiontable") or {}
    if t.get("label") != "gpt" or t.get("unit") != "sectors":
        return 0, 0, 0
    sector = _int(t.get("sectorsize")) or 512
    first, last = _int(t.get("firstlba")), _int(t.get("lastlba"))
    parts = t.get("partitions") or []
    used = sorted((_int(p.get("start")), _int(p.get("start")) + _int(p.get("size"))) for p in parts)
    best, at = (0, 0), first
    for start, end in used + [(last + 1, last + 1)]:
        lo = (at * sector + MIB - 1) // MIB * MIB
        hi = start * sector // MIB * MIB
        if hi - lo > best[1]:
            best = (lo, hi - lo)
        at = max(at, end)
    number = max([part_number(p.get("node", "")) for p in parts] or [0]) + 1
    if not best[1] or number + 1 > 128:
        return 0, 0, 0
    return best[0], best[1], number


def part_number(node):
    """/dev/sda3 -> 3, /dev/nvme0n1p3 -> 3"""
    m = re.search(r"(\d+)$", node or "")
    return int(m.group(1)) if m else 0


def read_table(disk):
    """`sfdisk --json DISK`, parsed; {} if there is no partition table (needs root)."""
    r = subprocess.run(["sfdisk", "--json", disk], capture_output=True, text=True, timeout=30)
    return json.loads(r.stdout) if r.returncode == 0 and r.stdout.strip() else {}


def offers(disks, firmware="uefi", min_free=MIN_FREE_BYTES):
    """What the user can pick: for a disk with another system and enough unused space first "alongside", then erasing it."""
    out = []
    for d in disks:
        if d.usable and firmware == "uefi" and d.pttype == "gpt" and d.parts and d.free_size >= min_free:
            out.append(dataclasses.replace(d, mode="alongside"))
        out.append(d)
    return out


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
    disks = parse_lsblk(r.stdout, live_medium_devices())
    for d in disks:
        if not d.usable or not d.parts:
            continue
        try:
            table = read_table(d.path)
            d.pttype = (table.get("partitiontable") or {}).get("label") or ""
            d.free_start, d.free_size, d.next_part = free_space(table)
        except (OSError, ValueError, subprocess.SubprocessError):
            pass
    return disks
