"""The install steps. Each step turns the Plan into a list of actions.

Steps are built right before they run, because some actions depend on what
the earlier steps produced (file system UUIDs, the packages in the copied
system). A Probe answers those questions: RealProbe looks at the machine,
PlanProbe gives placeholders so the whole install can be printed (--plan).
"""
import dataclasses
import glob
import json
import os
import re
import subprocess
import time
from typing import Callable, List

from . import disks as D
from . import plan as P
from .actions import Cmd, Func, WriteFile, chroot

LIVE_PACKAGES = ["live-boot", "live-boot-initramfs-tools", "live-boot-doc", "live-config",
                 "live-config-systemd", "live-config-sysvinit", "live-config-doc", "live-tools"]
LIVE_PACKAGE_PREFIXES = ("calamares",)
INSTALLER_DESKTOP = "/usr/share/applications/portals-os-install.desktop"
LIVE_KERNEL = "/run/live/medium/live/vmlinuz"

RSYNC_EXCLUDES = ["/proc/*", "/sys/*", "/dev/*", "/run/*", "/tmp/*", "/mnt/*", "/media/*",
                  "/lost+found", "/boot/efi/*", "/etc/fstab", "/etc/machine-id",
                  "/var/lib/dbus/machine-id", "/var/cache/apt/archives/*.deb",
                  "/var/log/portals-install.log", "/live", "/etc/live",
                  "/etc/sddm.conf.d/*autologin*", "/etc/sudoers.d/live*"]

PORTALS_SNAPPER_ROOT = """\
# Portals: Snapper config for /
SUBVOLUME="/"
FSTYPE="btrfs"
QGROUP=""
SPACE_LIMIT="0.5"
FREE_LIMIT="0.2"
ALLOW_USERS=""
ALLOW_GROUPS=""
SYNC_ACL="no"
BACKGROUND_COMPARISON="yes"
NUMBER_CLEANUP="yes"
NUMBER_MIN_AGE="1800"
NUMBER_LIMIT="20"
NUMBER_LIMIT_IMPORTANT="10"
TIMELINE_CREATE="no"
TIMELINE_CLEANUP="yes"
EMPTY_PRE_POST_CLEANUP="yes"
EMPTY_PRE_POST_MIN_AGE="1800"
"""


class StepFailed(RuntimeError):
    """Raised by Func actions with a message for the user."""


# ----------------------------------------------------------------- probes ---

class PlanProbe:
    """Placeholder answers, for printing the plan without touching anything."""

    def __init__(self, plan):
        self.plan = plan

    def uuid(self, dev):
        return f"<UUID-of-{dev}>"

    def mounted(self, disk):
        return []

    def partitions(self, disk):
        return []

    def target_groups(self):
        return set(P.USER_GROUPS)

    def installed_packages(self):
        return {"live-boot", "live-boot-initramfs-tools", "live-config",
                "live-config-systemd", "live-tools", "calamares", "calamares-settings-debian"}

    def kernels_in_boot(self):
        return ["<kernel-version>"]

    def kernel_versions(self):
        return ["<kernel-version>"]

    def has_initrd(self):
        return True

    def exists(self, path):
        return True


class RealProbe(PlanProbe):
    def _lsblk(self, disk):
        r = subprocess.run(["lsblk", "-J", "-o", "PATH,TYPE,MOUNTPOINT", disk],
                           capture_output=True, text=True, timeout=30)
        if r.returncode != 0:
            return []
        out = []

        def walk(n):
            out.append(n)
            for c in n.get("children") or []:
                walk(c)
        for n in json.loads(r.stdout).get("blockdevices", []):
            walk(n)
        return out

    def uuid(self, dev):
        for _ in range(10):
            r = subprocess.run(["blkid", "-s", "UUID", "-o", "value", dev],
                               capture_output=True, text=True, timeout=30)
            if r.returncode == 0 and r.stdout.strip():
                return r.stdout.strip()
            _settle()
            time.sleep(0.5)
        raise StepFailed(f"Could not read the UUID of {dev} (blkid found none).")

    def mounted(self, disk):
        mps = [n["mountpoint"] for n in self._lsblk(disk) if n.get("mountpoint")]
        return sorted(mps, key=len, reverse=True)

    def partitions(self, disk):
        return [n["path"] for n in self._lsblk(disk) if n.get("type") == "part"]

    def target_groups(self):
        try:
            with open(self.plan.t("/etc/group")) as f:
                return {ln.split(":", 1)[0] for ln in f if ":" in ln}
        except OSError:
            return set()

    def installed_packages(self):
        r = subprocess.run(["chroot", self.plan.target, "dpkg-query", "-W",
                            "-f", "${db:Status-Abbrev} ${Package}\n"],
                           capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            raise StepFailed("Could not list the packages of the copied system: "
                             + (r.stderr.strip() or f"exit code {r.returncode}"))
        return {ln.split()[1] for ln in r.stdout.splitlines()
                if ln.startswith("ii") and len(ln.split()) >= 2}

    def kernels_in_boot(self):
        return sorted(os.path.basename(p)[len("vmlinuz-"):]
                      for p in glob.glob(self.plan.t("/boot/vmlinuz-*")))

    def kernel_versions(self):
        try:
            return sorted(os.listdir(self.plan.t("/lib/modules")))
        except OSError:
            return []

    def has_initrd(self):
        return bool(glob.glob(self.plan.t("/boot/initrd.img-*")))

    def exists(self, path):
        return os.path.lexists(path)


# ------------------------------------------------------------------ steps ---

@dataclasses.dataclass
class Step:
    key: str
    title: str          # shown in the UI ("Copying files")
    weight: int         # share of the progress bar
    build: Callable     # (plan, probe) -> [actions]

    def actions(self, plan, probe):
        return list(self.build(plan, probe))


ESP_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
LINUX_TYPE = "0FC63DAF-8483-4772-8E79-3D69D8477DE4"
TABLE_BEFORE = "/run/portals-install/partitions-before.txt"


def _parts_of(table):
    """What must not change of the partitions that were there: number -> (start, size, type, uuid, name, attributes)."""
    t = table.get("partitiontable") or {}
    return {D.part_number(p.get("node", "")): tuple(str(p.get(k, "")) for k in ("start", "size", "type", "uuid", "name", "attrs"))
            for p in t.get("partitions") or []}


class Table:
    """The partition table next to which Portals is installed. The tests replace read, dump and write."""

    def __init__(self):
        self.before = None

    def read(self, disk):
        return D.read_table(disk)

    def dump(self, disk):
        return subprocess.run(["sfdisk", "--dump", disk], capture_output=True, text=True, timeout=30, check=True).stdout

    def write(self, disk, dump):
        subprocess.run(["sfdisk", "--no-reread", "--force", "--wipe", "never", disk], input=dump, capture_output=True,
                       text=True, timeout=60, check=True)

    def remember(self, plan):
        """Nothing has been written yet: is the disk still as it was shown to the user?"""
        table = self.read(plan.disk)
        start, size, number = D.free_space(table)
        if (start, size, number) != (plan.free_start, plan.free_size, plan.first_part):
            raise StepFailed("The partitions on the disk are not the ones shown before. Nothing was changed. "
                             "Go back, press Refresh and choose again.")
        self.before = _parts_of(table)
        text = self.dump(plan.disk)
        os.makedirs(os.path.dirname(TABLE_BEFORE), exist_ok=True)
        with open(TABLE_BEFORE, "w") as f:
            f.write(text)
        return f"{len(self.before)} partitions stay as they are; their table is saved in {TABLE_BEFORE}"

    def check(self, plan):
        """Exactly two new partitions, where planned, and everything else unchanged; else the old table is written back."""
        table = self.read(plan.disk)
        now = _parts_of(table)
        sector = int((table.get("partitiontable") or {}).get("sectorsize") or 512)
        efi, root = plan.first_part, plan.first_part + 1
        ok = self.before is not None and {k: v for k, v in now.items() if k not in (efi, root)} == self.before
        if ok and efi in now and root in now:
            a, b = (tuple(int(x) * sector for x in now[n][:2]) for n in (efi, root))
            ok = a == (plan.free_start, P.EFI_SIZE_MIB * D.MIB) and b[0] == a[0] + a[1] \
                and b[0] + b[1] <= plan.free_start + plan.free_size
        else:
            ok = False
        if not ok:
            with open(TABLE_BEFORE) as f:
                self.write(plan.disk, f.read())
            raise StepFailed("The new partitions did not come out as planned. The partition table was put back as it was; "
                             "no other partition was touched.")
        return "the other partitions are unchanged"


table_of = Table()


def _is_new(plan):
    """The last look before formatting: the kernel's devices are the new partitions, not older ones."""
    def fn():
        want = {plan.efi_part: plan.free_start, plan.root_part: plan.free_start + P.EFI_SIZE_MIB * D.MIB}
        for dev, start in want.items():
            with open(f"/sys/class/block/{os.path.basename(os.path.realpath(dev))}/start") as f:
                if int(f.read()) * 512 != start:       # sysfs counts in 512-byte sectors
                    raise StepFailed(f"{dev} is not the new partition. Nothing was formatted; restart the computer and try again.")
    return Func(f"check that {plan.efi_part} and {plan.root_part} are the new partitions", fn)


def _prepare(plan, probe):
    acts = [Cmd(["umount", "-R", plan.target], check=False)]
    if plan.alongside:
        # Nothing is unmounted, wiped or written here: other systems live on this disk.
        return acts + [Func("remember the partition table; is it still the one that was shown?", lambda: table_of.remember(plan))]
    for mp in probe.mounted(plan.disk):
        if mp == "[SWAP]":
            continue
        acts.append(Cmd(["umount", mp]))
    for part in probe.partitions(plan.disk):
        acts.append(Cmd(["wipefs", "-a", "-f", part]))
    acts.append(Cmd(["wipefs", "-a", "-f", plan.disk]))
    return acts


def _settle():
    try:
        subprocess.run(["udevadm", "settle"], capture_output=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        pass


def _wait_for(paths, timeout=20):
    def fn():
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if all(os.path.exists(p) for p in paths):
                return None
            _settle()
            time.sleep(0.3)
        missing = [p for p in paths if not os.path.exists(p)]
        raise StepFailed("The new partitions did not appear: " + ", ".join(missing))
    return Func("wait for " + ", ".join(paths), fn)


def _partition_alongside(plan):
    kib = 1024
    root = plan.free_start + P.EFI_SIZE_MIB * D.MIB
    size = plan.free_size - P.EFI_SIZE_MIB * D.MIB
    script = (f'start={plan.free_start // kib}KiB, size={P.EFI_SIZE_MIB}MiB, type={ESP_TYPE}, name="Portals EFI"\n'
              f'start={root // kib}KiB, size={size // kib}KiB, type={LINUX_TYPE}, name="Portals"\n')
    return [Cmd(["sfdisk", "--append", "--no-reread", "--wipe", "never", "--wipe-partitions", "never", plan.disk], input=script),
            Func("check that every other partition is unchanged", lambda: table_of.check(plan)),
            Cmd(["partx", "-u", plan.disk], check=False),
            Cmd(["udevadm", "settle"], check=False),
            _wait_for([plan.efi_part, plan.root_part]),
            _is_new(plan),
            Cmd(["wipefs", "-a", "-f", plan.efi_part]),
            Cmd(["wipefs", "-a", "-f", plan.root_part])]


def _partition(plan, probe):
    if plan.alongside:
        return _partition_alongside(plan)
    efi_end = 1 + P.EFI_SIZE_MIB
    argv = ["parted", "-s", "-a", "optimal", plan.disk, "--", "mklabel", "gpt"]
    if plan.bios:
        efi_start, efi_end = 2, 2 + P.EFI_SIZE_MIB
        argv += ["mkpart", "biosgrub", "1MiB", "2MiB", "set", "1", "bios_grub", "on",
                 "mkpart", "EFI", "fat32", f"{efi_start}MiB", f"{efi_end}MiB",
                 "set", "2", "esp", "on",
                 "mkpart", "Portals", "btrfs", f"{efi_end}MiB", "100%"]
    else:
        argv += ["mkpart", "EFI", "fat32", "1MiB", f"{efi_end}MiB", "set", "1", "esp", "on",
                 "mkpart", "Portals", "btrfs", f"{efi_end}MiB", "100%"]
    parts = [p for p in (plan.bios_grub_part, plan.efi_part, plan.root_part) if p]
    return [Cmd(argv),
            Cmd(["partprobe", plan.disk], check=False),
            Cmd(["udevadm", "settle"], check=False),
            _wait_for(parts)]


def _format(plan, probe):
    return [Cmd(["mkfs.fat", "-F", "32", "-n", "EFI", plan.efi_part]),
            Cmd(["mkfs.btrfs", "-f", "-L", "Portals", plan.root_part])]


def _subvolumes(plan, probe):
    acts = [Cmd(["mkdir", "-p", plan.target]),
            Cmd(["mount", "-t", "btrfs", plan.root_part, plan.target])]
    acts += [Cmd(["btrfs", "subvolume", "create", plan.t(name)]) for name, _ in P.SUBVOLUMES]
    acts.append(Cmd(["umount", plan.target]))
    return acts


def _mount(plan, probe):
    acts = []
    for name, mp in P.SUBVOLUMES:
        if mp != "/":
            acts.append(Cmd(["mkdir", "-p", plan.t(mp)]))
        acts.append(Cmd(["mount", "-t", "btrfs", "-o", f"subvol=/{name},{P.BTRFS_OPTS}",
                         plan.root_part, plan.t(mp)]))
    acts += [Cmd(["mkdir", "-p", plan.t("/boot/efi")]),
             Cmd(["mount", "-t", "vfat", "-o", "umask=0077", plan.efi_part,
                  plan.t("/boot/efi")])]
    return acts


def rsync_cmd(src, dst):
    argv = ["rsync", "-aHAX", "--numeric-ids", "--info=progress2", "--no-inc-recursive"]
    argv += [f"--exclude={e}" for e in RSYNC_EXCLUDES]
    return Cmd(argv + [src.rstrip("/") + "/", dst.rstrip("/") + "/"], progress=True)


def source_is_dir(src):
    """A mounted squashfs (directory) or the squashfs file itself?"""
    if os.path.exists(src):
        return os.path.isdir(src)
    return src.rstrip("/") == P.LIVE_ROOTFS


def _copy(plan, probe):
    acts = []
    if source_is_dir(plan.source):
        acts.append(rsync_cmd(plan.source, plan.target))
    else:
        acts += [Cmd(["mkdir", "-p", P.SOURCE_MNT]),
                 Cmd(["mount", "-t", "squashfs", "-o", "loop,ro", plan.source, P.SOURCE_MNT]),
                 rsync_cmd(P.SOURCE_MNT, plan.target),
                 Cmd(["umount", P.SOURCE_MNT])]
    for d in ("/proc", "/sys", "/dev", "/run", "/tmp", "/mnt", "/media"):
        acts.append(Cmd(["mkdir", "-p", plan.t(d)]))
    acts += [Cmd(["chmod", "1777", plan.t("/tmp")]),
             WriteFile(plan.t("/etc/machine-id"), "", 0o444),
             Cmd(["rm", "-f", plan.t("/var/lib/dbus/machine-id")])]
    return acts


def _kernel(plan, probe):
    """live-build may leave /boot without the kernel; take it from the medium then."""
    if probe.kernels_in_boot():
        return []
    vers = probe.kernel_versions()
    if not vers:
        def fail():
            raise StepFailed("The copied system has no kernel modules (/lib/modules is empty).")
        return [Func("check that the copied system has a kernel", fail)]
    return [Cmd(["cp", LIVE_KERNEL, plan.t(f"/boot/vmlinuz-{vers[-1]}")])]


def fstab_text(plan, root_uuid, efi_uuid):
    lines = ["# /etc/fstab: written by Install Portals.",
             "# <file system>  <mount point>  <type>  <options>  <dump>  <pass>"]
    for name, mp in P.SUBVOLUMES:
        lines.append(f"UUID={root_uuid}  {mp}  btrfs  subvol=/{name},{P.BTRFS_OPTS}  0  0")
    lines.append(f"UUID={efi_uuid}  /boot/efi  vfat  umask=0077  0  1")
    return "\n".join(lines) + "\n"


def hosts_text(hostname):
    return ("127.0.0.1\tlocalhost\n"
            f"127.0.1.1\t{hostname}\n\n"
            "::1\t\tlocalhost ip6-localhost ip6-loopback\n"
            "ff02::1\t\tip6-allnodes\n"
            "ff02::2\t\tip6-allrouters\n")


def keyboard_text(plan):
    return ('# Written by Install Portals.\nXKBMODEL="pc105"\n'
            f'XKBLAYOUT="{plan.keyboard}"\nXKBVARIANT="{plan.keyboard_variant}"\n'
            'XKBOPTIONS=""\n\nBACKSPACE="guess"\n')


def xorg_keyboard_text(plan):
    return ('Section "InputClass"\n'
            '        Identifier "system-keyboard"\n'
            '        MatchIsKeyboard "on"\n'
            f'        Option "XkbLayout" "{plan.keyboard}"\n'
            + (f'        Option "XkbVariant" "{plan.keyboard_variant}"\n'
               if plan.keyboard_variant else "")
            + 'EndSection\n')


def locale_gen_line(locale):
    charset = locale.split(".", 1)[1].split("@")[0] if "." in locale else "ISO-8859-1"
    return f"{locale} {charset}"


def enable_locales(path, lines):
    """Uncomment (or add) each 'xx_YY.UTF-8 UTF-8' line in locale.gen."""
    try:
        with open(path) as f:
            text = f.read()
    except FileNotFoundError:
        text = ""
    out = text.splitlines()
    for want in lines:
        if want in [ln.strip() for ln in out]:
            continue
        pat = re.compile(r"^#\s*" + re.escape(want) + r"\s*$")
        for i, ln in enumerate(out):
            if pat.match(ln):
                out[i] = want
                break
        else:
            out.append(want)
    new = "\n".join(out) + "\n"
    if new != text:
        with open(path, "w") as f:
            f.write(new)


def _configure(plan, probe):
    zone = plan.t(f"/usr/share/zoneinfo/{plan.timezone}")

    def check_zone():
        if not os.path.isfile(zone):
            raise StepFailed(f"Unknown time zone '{plan.timezone}' ({zone} is missing).")

    want = sorted({locale_gen_line(plan.locale), "en_US.UTF-8 UTF-8"})
    # Windows keeps the computer's clock on local time; with UTC in one of the two, each start would set it wrong.
    clock = [WriteFile(plan.t("/etc/adjtime"), "0.0 0 0.0\n0\nLOCAL\n")] if plan.windows else []
    return clock + [
        WriteFile(plan.t("/etc/fstab"), fstab_text(plan, probe.uuid(plan.root_part),
                                                    probe.uuid(plan.efi_part))),
        WriteFile(plan.t("/etc/hostname"), plan.hostname + "\n"),
        WriteFile(plan.t("/etc/hosts"), hosts_text(plan.hostname)),
        Func("enable " + " and ".join(want) + " in /etc/locale.gen",
             lambda: enable_locales(plan.t("/etc/locale.gen"), want)),
        chroot(plan.target, "locale-gen"),
        WriteFile(plan.t("/etc/default/locale"), f"LANG={plan.locale}\n"),
        Func(f"check that time zone {plan.timezone} exists", check_zone),
        Cmd(["ln", "-sfn", f"/usr/share/zoneinfo/{plan.timezone}", plan.t("/etc/localtime")]),
        WriteFile(plan.t("/etc/timezone"), plan.timezone + "\n"),
        WriteFile(plan.t("/etc/default/keyboard"), keyboard_text(plan)),
        WriteFile(plan.t("/etc/X11/xorg.conf.d/00-keyboard.conf"), xorg_keyboard_text(plan)),
    ]


def chroot_mounts(plan):
    """The mounts the chroot needs (grub-install, update-grub, apt), in order."""
    t = plan.t
    out = [Cmd(["mount", "--bind", "/dev", t("/dev")]),
           Cmd(["mount", "--bind", "/dev/pts", t("/dev/pts")]),
           Cmd(["mount", "-t", "proc", "proc", t("/proc")]),
           Cmd(["mount", "-t", "sysfs", "sysfs", t("/sys")]),
           Cmd(["mount", "--bind", "/run", t("/run")])]
    if not plan.bios:
        out.append(Cmd(["mount", "-t", "efivarfs", "efivarfs",
                        t("/sys/firmware/efi/efivars")]))
    return out


def _chroot_mounts(plan, probe):
    return [Cmd(["mkdir", "-p", plan.t("/dev/pts")])] + chroot_mounts(plan)


def _packages(plan, probe):
    have = probe.installed_packages()
    drop = sorted(p for p in have
                  if p in LIVE_PACKAGES or p.startswith(LIVE_PACKAGE_PREFIXES))
    acts = []
    if drop:
        acts.append(chroot(plan.target, "apt-get", "purge", "-y", *drop,
                           env={"DEBIAN_FRONTEND": "noninteractive"}))
    # The "Install Portals" menu entry belongs to the live session only.
    acts.append(Cmd(["rm", "-f", plan.t(INSTALLER_DESKTOP)]))
    return acts


def _user(plan, probe):
    have = probe.target_groups()
    groups = [g for g in P.USER_GROUPS if g in have]
    argv = ["useradd", "-m", "-s", "/bin/bash", "-U"]
    if plan.full_name:
        argv += ["-c", plan.full_name]
    if groups:
        argv += ["-G", ",".join(groups)]
    acts = [chroot(plan.target, *argv, plan.username)]
    if plan.no_password:
        acts += [chroot(plan.target, "passwd", "-d", plan.username),
                 WriteFile(plan.t("/etc/sudoers.d/portals-nopasswd"),
                           "# Install Portals: account without a password (test machine).\n"
                           f"{plan.username} ALL=(ALL:ALL) NOPASSWD: ALL\n", 0o440)]
    else:
        acts.append(chroot(plan.target, "chpasswd", input=f"{plan.username}:{plan.password}\n",
                           input_shown=f"{plan.username}:<password>"))
    if plan.picture:
        acts += picture_actions(plan)
    if plan.autologin:
        acts.append(WriteFile(plan.t("/etc/sddm.conf.d/50-portals-autologin.conf"),
                              "# Install Portals: sign in automatically.\n"
                              f"[Autologin]\nUser={plan.username}\n"
                              "Session=plasma.desktop\nRelogin=false\n"))
    if plan.keyboard != "us" or plan.keyboard_variant:
        home = f"/home/{plan.username}"
        acts += [WriteFile(plan.t(f"{home}/.config/kxkbrc"),
                           f"[Layout]\nLayoutList={plan.keyboard}\n"
                           f"VariantList={plan.keyboard_variant}\nUse=true\n"),
                 chroot(plan.target, "chown", "-R", f"{plan.username}:{plan.username}",
                        f"{home}/.config")]
    return acts


ACCOUNTS_DIR = "/var/lib/AccountsService"


def picture_actions(plan):
    """The account picture chosen in the installer, where AccountsService (and
    so the sign-in screen and Plasma) looks for it."""
    icon = plan.t(f"{ACCOUNTS_DIR}/icons/{plan.username}")
    data = bytes(plan.picture)

    def write():
        os.makedirs(os.path.dirname(icon), exist_ok=True)
        with open(icon, "wb") as f:
            f.write(data)
        os.chmod(icon, 0o644)

    return [Func(f"write the account picture ({len(data)} bytes) to "
                 f"{ACCOUNTS_DIR}/icons/{plan.username}", write),
            WriteFile(plan.t(f"{ACCOUNTS_DIR}/users/{plan.username}"),
                      f"[User]\nIcon={ACCOUNTS_DIR}/icons/{plan.username}\n", 0o600)]


def _bootloader(plan, probe):
    acts = list(_kernel(plan, probe))
    if plan.bios:
        acts.append(chroot(plan.target, "grub-install", "--target=i386-pc", plan.disk))
    else:
        base = ["grub-install", "--target=x86_64-efi", "--efi-directory=/boot/efi",
                "--bootloader-id=portals", "--uefi-secure-boot"]
        acts += [chroot(plan.target, *base),
                 chroot(plan.target, *base, "--removable", "--no-nvram")]
    initrd = "-u" if probe.kernels_in_boot() and probe.has_initrd() else "-c"
    acts += [chroot(plan.target, "update-initramfs", initrd, "-k", "all"),
             chroot(plan.target, "update-grub")]
    if not plan.bios:
        # Portals Boot Manager first in BootOrder; GRUB (above) stays as the fallback.
        # --if-possible keeps GRUB when Secure Boot is on or portals-bootmgr is missing.
        acts.append(chroot(plan.target, "portals", "boot", "install-bootmgr", "--if-possible",
                           check=False))
    return acts


def _snapper(plan, probe):
    conf = plan.t("/etc/snapper/configs/root")
    default = plan.t("/etc/default/snapper")

    def ensure():
        if not os.path.isfile(conf):
            os.makedirs(os.path.dirname(conf), exist_ok=True)
            with open(conf, "w") as f:
                f.write(PORTALS_SNAPPER_ROOT)
        try:
            with open(default) as f:
                lines = f.read().splitlines()
        except FileNotFoundError:
            lines = []
        lines = [ln for ln in lines if not ln.startswith("SNAPPER_CONFIGS=")]
        lines.append('SNAPPER_CONFIGS="root"')
        os.makedirs(os.path.dirname(default), exist_ok=True)
        with open(default, "w") as f:
            f.write("\n".join(lines) + "\n")

    return [Cmd(["findmnt", "-n", "-o", "FSTYPE", "--mountpoint", plan.t("/.snapshots")]),
            Func("make sure /etc/snapper/configs/root exists and "
                 'SNAPPER_CONFIGS="root" is set in /etc/default/snapper', ensure),
            Cmd(["chmod", "750", plan.t("/.snapshots")])]


def _finish(plan, probe):
    return [Cmd(["mkdir", "-p", plan.t("/var/log")]),
            Cmd(["cp", plan.log_path, plan.t("/var/log/portals-install.log")], check=False),
            *([Cmd(["cp", TABLE_BEFORE, plan.t("/var/log/portals-partitions-before.txt")], check=False)] if plan.alongside else []),
            Cmd(["sync"]),
            Cmd(["umount", "-R", plan.target])]


STEPS: List[Step] = [
    Step("prepare", "Preparing the disk", 2, _prepare),
    Step("partition", "Creating partitions", 2, _partition),
    Step("format", "Formatting", 3, _format),
    Step("subvolumes", "Creating Btrfs subvolumes", 1, _subvolumes),
    Step("mount", "Mounting the new system", 1, _mount),
    Step("copy", "Copying files", 60, _copy),
    Step("configure", "Setting language, time zone and keyboard", 4, _configure),
    Step("chroot", "Preparing the new system", 1, _chroot_mounts),
    Step("packages", "Removing live-session packages", 6, _packages),
    Step("user", "Creating your account", 2, _user),
    Step("bootloader", "Installing the boot loader", 15, _bootloader),
    Step("snapper", "Setting up snapshots", 1, _snapper),
    Step("finish", "Finishing up", 2, _finish),
]
