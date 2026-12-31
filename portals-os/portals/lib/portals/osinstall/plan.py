"""The Plan: every choice the installer needs, plus validation and defaults."""
import dataclasses
import os
import re
import unicodedata

TARGET = "/run/portals-install/target"   # where the new system is mounted
SOURCE_MNT = "/run/portals-install/source"  # where the squashfs is mounted if needed
LOG_PATH = "/var/log/portals-install.log"

# live-boot mounts the squashfs here; the file itself is on the medium.
LIVE_ROOTFS = "/run/live/rootfs/filesystem.squashfs"
LIVE_SQUASHFS = "/run/live/medium/live/filesystem.squashfs"

EFI_SIZE_MIB = 512
MIN_DISK_BYTES = 16 * 1024 ** 3
MIN_FREE_BYTES = 30 * 1000 ** 3      # next to Windows: this much unused space

# Btrfs subvolumes: (name, mount point); same layout as the Calamares config.
SUBVOLUMES = [("@", "/"), ("@home", "/home"),
              ("@capsules", "/var/lib/portals/capsules"), ("@snapshots", "/.snapshots")]
BTRFS_OPTS = "compress=zstd:1,noatime"

USER_GROUPS = ["sudo", "adm", "audio", "video", "netdev", "plugdev", "lpadmin"]

RESERVED_USERS = {
    "root", "daemon", "bin", "sys", "sync", "games", "man", "lp", "mail", "news", "uucp",
    "proxy", "www-data", "backup", "list", "irc", "gnats", "nobody", "systemd-network",
    "systemd-resolve", "systemd-timesync", "messagebus", "sddm", "portals-login", "polkitd", "avahi",
    "pulse", "rtkit", "colord", "saned", "geoclue", "sudo", "portals",
}
_USER_RE = re.compile(r"^[a-z_][a-z0-9_-]{0,31}$")
_HOST_RE = re.compile(r"^[a-zA-Z0-9]([a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?$")


class PlanError(ValueError):
    """The plan cannot be installed; the message says why (for the user)."""


def detect_firmware(sys_efi="/sys/firmware/efi"):
    """'uefi' when the live system was started by UEFI firmware, else 'bios'."""
    return "uefi" if os.path.isdir(sys_efi) else "bios"


def detect_source(rootfs=LIVE_ROOTFS, squashfs=LIVE_SQUASHFS):
    """The live system to copy: the mounted squashfs dir if live-boot mounted it,
    else the squashfs file on the medium (mounted read-only by the copy step)."""
    if os.path.isdir(os.path.join(rootfs, "etc")):
        return rootfs
    return squashfs


def derive_username(full_name):
    """'Zoë van der Berg' -> 'zoe'. First word, ASCII, lower case; 'user1' if empty."""
    text = unicodedata.normalize("NFKD", full_name or "")
    text = "".join(c for c in text if not unicodedata.combining(c)).lower()
    for word in text.split():
        name = re.sub(r"[^a-z0-9_-]", "", word)
        name = name.lstrip("-")
        if not name:
            continue
        if name[0].isdigit():
            name = "u" + name
        name = name[:32]
        if name in RESERVED_USERS:
            name = (name + "1")[:32]
        return name
    return ""


def derive_hostname(username):
    base = re.sub(r"[^a-z0-9-]", "", (username or "").lower()).strip("-")
    return f"{base}-portals"[:63] if base else "portals-pc"


def partition_path(disk, number):
    """/dev/sda + 1 -> /dev/sda1; /dev/nvme0n1 + 1 -> /dev/nvme0n1p1."""
    return f"{disk}p{number}" if disk[-1:].isdigit() else f"{disk}{number}"


@dataclasses.dataclass
class Plan:
    disk: str                       # whole disk, e.g. /dev/sda or /dev/nvme0n1
    firmware: str = "uefi"          # "uefi" or "bios"
    mode: str = "erase"             # "erase": the whole disk; "alongside": only its unused space [free_start, +free_size)
    free_start: int = 0             # bytes, aligned to 1 MiB
    free_size: int = 0
    first_part: int = 1             # alongside: the number of the first new partition
    windows: bool = False           # there is a Windows on this computer (its clock runs on local time)
    timezone: str = "Etc/UTC"
    locale: str = "en_US.UTF-8"
    keyboard: str = "us"            # XKB layout
    keyboard_variant: str = ""
    hostname: str = "portals-pc"
    full_name: str = ""
    username: str = ""
    password: str = dataclasses.field(default="", repr=False)
    no_password: bool = False       # "No password (test machines only)"
    autologin: bool = False
    picture: bytes = dataclasses.field(default=b"", repr=False)  # account picture (PNG)
    source: str = LIVE_SQUASHFS     # squashfs file, or a directory (mounted squashfs)
    target: str = TARGET
    log_path: str = LOG_PATH

    # ----------------------------------------------------------- layout ---
    @property
    def bios(self):
        return self.firmware == "bios"

    @property
    def alongside(self):
        return self.mode == "alongside"

    @property
    def bios_grub_part(self):
        return partition_path(self.disk, 1) if self.bios else None

    @property
    def efi_part(self):
        if self.alongside:
            return partition_path(self.disk, self.first_part)
        return partition_path(self.disk, 2 if self.bios else 1)

    @property
    def root_part(self):
        if self.alongside:
            return partition_path(self.disk, self.first_part + 1)
        return partition_path(self.disk, 3 if self.bios else 2)

    def t(self, path):
        """Path inside the target: t('/etc/fstab') -> /run/.../target/etc/fstab."""
        return os.path.join(self.target, path.lstrip("/")) if path.strip("/") else self.target

    # ------------------------------------------------------- validation ---
    def problems(self):
        """List of human-readable problems; empty when the plan can be installed."""
        out = []
        if not self.disk or not self.disk.startswith("/dev/"):
            out.append("Choose the disk to install Portals on.")
        if self.firmware not in ("uefi", "bios"):
            out.append(f"Unknown firmware mode '{self.firmware}'.")
        if self.mode not in ("erase", "alongside"):
            out.append(f"Unknown way to install '{self.mode}'.")
        elif self.alongside:
            if self.firmware != "uefi":
                out.append("Installing next to another system needs a PC that starts in UEFI mode.")
            if self.free_size < MIN_FREE_BYTES or self.free_start < 1024 ** 2:
                out.append(f"There is not enough unused space on the disk (at least {MIN_FREE_BYTES // 1000 ** 3} GB).")
            if self.first_part < 2:
                out.append("The partitions on the disk could not be read.")
        if not self.timezone or ".." in self.timezone or self.timezone.startswith("/"):
            out.append("Choose a time zone.")
        if not re.match(r"^[A-Za-z]{2,3}(_[A-Z]{2})?(\.UTF-8)?(@\w+)?$", self.locale or ""):
            out.append(f"Unknown language '{self.locale}'.")
        if not re.match(r"^[a-z]{2,8}$", self.keyboard or ""):
            out.append(f"Unknown keyboard layout '{self.keyboard}'.")
        if self.keyboard_variant and not re.match(r"^[a-zA-Z0-9_-]+$", self.keyboard_variant):
            out.append(f"Unknown keyboard variant '{self.keyboard_variant}'.")
        if not _HOST_RE.match(self.hostname or ""):
            out.append("The computer name may use letters, digits and '-' "
                       "(up to 63, not starting or ending with '-').")
        if not _USER_RE.match(self.username or ""):
            out.append("The user name must start with a lower-case letter and use only "
                       "a-z, 0-9, '-' and '_' (up to 32).")
        elif self.username in RESERVED_USERS:
            out.append(f"The user name '{self.username}' is reserved by the system.")
        if any(c in (self.full_name or "") for c in ":,\n"):
            out.append("Your name cannot contain ':' or ','.")
        if self.no_password:
            if self.password:
                out.append("Clear the password or untick 'No password'.")
        elif not self.password:
            out.append("Enter a password (or tick 'No password' on test machines).")
        elif "\n" in self.password:
            out.append("The password cannot contain a line break.")
        return out

    def check(self):
        probs = self.problems()
        if probs:
            raise PlanError("\n".join(probs))
        return self
