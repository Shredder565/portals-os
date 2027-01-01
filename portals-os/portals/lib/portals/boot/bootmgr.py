"""The Portals Boot Manager, Linux side: install it and keep it up to date.

The boot manager itself is a small UEFI program (bootmgr/ in the source tree,
installed as /usr/lib/portals/bootmgr/portalsboot.efi). UEFI firmware can only
read FAT, so everything it starts lives on the EFI system partition (ESP,
mounted at /boot/efi):

    \\EFI\\Portals\\portalsboot.efi            the boot manager
    \\EFI\\Portals\\entries.conf               what it can start (written here)
    \\EFI\\Portals\\kernels\\<ver>-<hash>\\      vmlinuz + initrd.img copies
    \\EFI\\Portals\\state                      boot counting (tries/last/good)
    \\EFI\\Portals\\oneshot                    "show the menu at the next start"
    \\EFI\\Portals\\manifest.json              checksums of the copied files

Portals Core (our own OS, package portals-core: /usr/lib/portals/core) is put
on the ESP too when it is installed, as the "Portals Core (preview)" line of
"Choose an option" (never the default). It reads its programs from the
volume it was started from, so they go to the top of the ESP:

    \\EFI\\PortalsCore\\BOOTX64.EFI              the core (kernel + portals.dll)
    \\PORTALS\\APPS\\*, \\PORTALS\\SYSTEM\\*         its programs and DLLs
    \\PORTALS\\STARTUP.TXT                      commands it runs at start
(Core writes \\PORTALS\\CONFIG, its registry, and \\Users\\User there: the
ESP is its C: drive.) These files are in
manifest.json with an ESP-root path ("/EFI/PortalsCore/BOOTX64.EFI"); when the
package is removed (sync-bootmgr --no-core, its prerm) they go again.

GRUB stays installed in \\EFI\\portals\\ (FAT ignores case: the same folder) and
second in the firmware's BootOrder, so it is the fallback; the boot manager
also offers it as "Other boot menu".

Commands (`portals boot ...`, or `python3 -m portals.boot.bootmgr ...`):

    install-bootmgr [--dry-run] [--fallback] [--force] [--if-possible]
        copy portalsboot.efi to the ESP, copy the kernels, write entries.conf,
        add the kernel/initramfs hooks and systemd units, and put a
        "Portals Boot Manager" entry first in the firmware's BootOrder
        (GRUB's entry second). --fallback also makes it \\EFI\\BOOT\\BOOTX64.EFI.
    uninstall-bootmgr [--dry-run]
        switch back to GRUB: remove our firmware entry, files, hooks and units.
    sync-bootmgr [--dry-run] [--if-installed] [--quiet] [--no-core]
        copy new kernels/initrds to the ESP, drop old ones, rewrite entries.conf
        (run by the kernel and initramfs hooks and when snapshots change);
        also installs/updates Portals Core when portals-core is installed
        (--no-core: remove it from the ESP, used by the package's prerm).
    --menu-next-boot
        show the boot menu once at the next start.
    bootmgr-ok
        this start-up worked (portals-bootmgr-ok.service): reset boot counting.
    bootmgr-status [--json]

Settings: GRUB's (/etc/default/grub, /etc/default/grub.d/*.cfg: kernel
options, GRUB_RECORDFAIL_TIMEOUT, GRUB_PORTALS_SNAPSHOTS, GRUB_DISABLE_RECOVERY)
and /etc/portals/bootmgr.conf (key = value): tries, keywait (ms), color
(brown|blue), look (graphic|text: the drawn menu or the firmware's letters), menu_timeout, fail_timeout, previous (kernels kept), snapshots,
options (extra kernel options). With Windows on the same computer: windows
(auto|off: ask "Choose an operating system" at every start), choice_timeout
(seconds, 0: do not ask), default (portals|windows), windows_start
(auto|direct|firmware; auto: firmware when a partition uses BitLocker).
"""
import argparse
import dataclasses
import datetime
import glob
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys

from . import snapshots as snapshots_mod

ESP = "/boot/efi"
EFI_BINARY = "/usr/lib/portals/bootmgr/portalsboot.efi"
LABEL = "Portals Boot Manager"
LOADER = "\\EFI\\Portals\\portalsboot.efi"
VENDOR_GUID = "1930ed97-1646-4fdf-b2f8-89aa930e6000"
GLOBAL_GUID = "8be4df61-93ca-11d2-aa0d-00e098032b8c"
GRUB_LOADERS = ("shimx64.efi", "grubx64.efi")
MARGIN = 16 * 1024 * 1024          # always leave this much free on the ESP
PORTALS_OPTIONS = "quiet splash loglevel=3 rd.udev.log_level=3 vt.global_cursor_default=0 nouveau.config=NvGspRm=1"
SAFE_OPTIONS = "single dis_ucode_ldr"   # Debian's recovery-mode options
PYTHON_CMD = "PYTHONPATH=/usr/lib/portals python3 -m portals.boot.bootmgr"
CORE_DIR = "/usr/lib/portals/core"         # package portals-core
CORE_LOADER = "\\EFI\\PortalsCore\\BOOTX64.EFI"
CORE_ID = "portals-core"
CORE_TITLE = "Portals Core (preview)"

COMMANDS = ("install-bootmgr", "uninstall-bootmgr", "sync-bootmgr", "bootmgr-ok",
            "bootmgr-status", "--menu-next-boot")


class BootMgrError(RuntimeError):
    """Something the user has to fix; the message says what."""


# ---------------------------------------------------------------- system ---
def _run(argv):
    return subprocess.run(argv, capture_output=True, text=True)


@dataclasses.dataclass
class System:
    """Where things are. Tests point every path into a temporary folder and
    replace run (efibootmgr, findmnt, lsblk, systemctl)."""
    root: str = "/"
    esp: str = ESP
    efi_binary: str = EFI_BINARY
    snapdir: str = snapshots_mod.SNAPSHOT_DIR
    core_dir: str = CORE_DIR
    run: object = _run
    now: object = None

    def p(self, path):
        """A path of the installed system (inside root)."""
        return os.path.join(self.root, path.lstrip("/")) if self.root != "/" else path

    @property
    def portals_dir(self):
        return ci_join(self.esp, "EFI", "Portals")

    def esp_path(self, rel):
        """ESP path for 'kernels/x/vmlinuz' (relative to \\EFI\\Portals) or for
        '/PORTALS/APPS/x.exe' (a leading / : relative to the top of the ESP)."""
        if rel.startswith("/"):
            return ci_join(self.esp, *rel.strip("/").split("/"))
        return os.path.join(self.portals_dir, *rel.split("/"))

    def efivar(self, name, guid):
        """Data of a UEFI variable (without the 4 attribute bytes), or None."""
        path = self.p(f"/sys/firmware/efi/efivars/{name}-{guid}")
        try:
            with open(path, "rb") as f:
                return f.read()[4:]
        except OSError:
            return None

    def uefi(self):
        return os.path.isdir(self.p("/sys/firmware/efi"))

    def secure_boot(self):
        data = self.efivar("SecureBoot", GLOBAL_GUID)
        return bool(data) and data[-1:] == b"\x01"

    def cmdline(self):
        try:
            with open(self.p("/proc/cmdline")) as f:
                return f.read().strip()
        except OSError:
            return ""

    def stamp(self):
        return (self.now or datetime.datetime.now(datetime.timezone.utc)).strftime("%Y-%m-%d %H:%M")


def ci_join(base, *parts):
    """os.path.join that finds existing names regardless of case (FAT)."""
    path = base
    for part in parts:
        cand = os.path.join(path, part)
        if not os.path.exists(cand) and os.path.isdir(path):
            for name in sorted(os.listdir(path)):
                if name.lower() == part.lower():
                    cand = os.path.join(path, name)
                    break
        path = cand
    return path


def esp_dos(rel):
    """'kernels/x/vmlinuz' -> '\\EFI\\Portals\\kernels\\x\\vmlinuz' (entries.conf form);
    '/PORTALS/APPS/x.exe' -> '\\PORTALS\\APPS\\x.exe'."""
    if rel.startswith("/"):
        return rel.replace("/", "\\")
    return "\\EFI\\Portals\\" + rel.replace("/", "\\")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


# -------------------------------------------------------------- settings ---
@dataclasses.dataclass
class Settings:
    cmdline_linux: str = ""
    cmdline_default: str = PORTALS_OPTIONS
    extra_options: str = ""
    menu_timeout: int = 0
    fail_timeout: int = 30
    tries: int = 2
    keywait: int = 300
    color: str = "brown"
    look: str = "graphic"
    previous: int = 2
    snapshots: int = 8
    safe_mode: bool = True
    windows: str = "auto"
    choice_timeout: int = 10
    default: str = "portals"
    windows_start: str = "auto"


def _shell_vars(path):
    """NAME=value lines of a shell settings file (no expansion)."""
    out = {}
    try:
        with open(path) as f:
            lines = f.read().splitlines()
    except OSError:
        return out
    for line in lines:
        m = re.match(r"^\s*(?:export\s+)?([A-Za-z_][A-Za-z0-9_]*)=(.*)$", line)
        if not m or "$(" in m.group(2) or "`" in m.group(2):
            continue
        try:
            words = shlex.split(m.group(2), comments=True)
        except ValueError:
            continue
        out[m.group(1)] = " ".join(words)
    return out


def _int(value, default, lo=0, hi=3600):
    try:
        return max(lo, min(hi, int(str(value).strip())))
    except (TypeError, ValueError):
        return default


def read_settings(system):
    s = Settings()
    grub = {}
    for f in [system.p("/etc/default/grub")] + sorted(glob.glob(system.p("/etc/default/grub.d/*.cfg"))):
        grub.update(_shell_vars(f))
    s.cmdline_linux = grub.get("GRUB_CMDLINE_LINUX", s.cmdline_linux)
    s.cmdline_default = grub.get("GRUB_CMDLINE_LINUX_DEFAULT", s.cmdline_default)
    s.fail_timeout = _int(grub.get("GRUB_RECORDFAIL_TIMEOUT"), s.fail_timeout)
    s.snapshots = _int(grub.get("GRUB_PORTALS_SNAPSHOTS"), s.snapshots, 0, 30)
    s.safe_mode = grub.get("GRUB_DISABLE_RECOVERY", "false") != "true"
    try:
        with open(system.p("/etc/portals/bootmgr.conf")) as f:
            own = f.read().splitlines()
    except OSError:
        own = []
    for line in own:
        line = line.split("#", 1)[0].strip()
        if "=" not in line:
            continue
        k, v = (x.strip() for x in line.split("=", 1))
        k = k.replace("-", "_")
        if k in ("tries",):
            s.tries = _int(v, s.tries, 1, 10)
        elif k == "keywait":
            s.keywait = _int(v, s.keywait, 0, 5000)
        elif k == "color" and v in ("brown", "blue"):
            s.color = v
        elif k == "look" and v in ("graphic", "text"):
            s.look = v
        elif k == "menu_timeout":
            s.menu_timeout = _int(v, s.menu_timeout)
        elif k == "fail_timeout":
            s.fail_timeout = _int(v, s.fail_timeout)
        elif k == "previous":
            s.previous = _int(v, s.previous, 0, 10)
        elif k == "snapshots":
            s.snapshots = _int(v, s.snapshots, 0, 30)
        elif k == "options":
            s.extra_options = v
        elif k == "windows" and v in ("auto", "off"):
            s.windows = v
        elif k == "choice_timeout":
            s.choice_timeout = _int(v, s.choice_timeout, 0, 300)
        elif k == "default" and v in ("portals", "windows"):
            s.default = v
        elif k == "windows_start" and v in ("auto", "direct", "firmware"):
            s.windows_start = v
        elif k == "safe_mode":
            s.safe_mode = v.lower() in ("1", "yes", "true")
    return s


# ------------------------------------------------------------------ root ---
@dataclasses.dataclass
class RootInfo:
    root: str                 # root=... value, e.g. UUID=...
    subvol: str = ""          # Btrfs subvolume of /, e.g. @
    snapshots_subvol: str = "@snapshots"

    def options(self, subvol=None):
        out = [f"root={self.root}", "ro"]
        sv = self.subvol if subvol is None else subvol
        if sv:
            out.append(f"rootflags=subvol={sv}")
        return out


def _subvol(opts):
    for o in opts.split(","):
        if o.startswith("subvol="):
            return o[len("subvol="):].strip("/")
    return ""


def root_info(system):
    """root= and the subvolumes, from fstab (else from /proc/cmdline)."""
    info = None
    snaps = ""
    try:
        with open(system.p("/etc/fstab")) as f:
            lines = f.read().splitlines()
    except OSError:
        lines = []
    for line in lines:
        parts = line.split()
        if len(parts) < 4 or parts[0].startswith("#"):
            continue
        if parts[1] == "/":
            info = RootInfo(root=parts[0], subvol=_subvol(parts[3]) if parts[2] == "btrfs" else "")
        elif parts[1] == "/.snapshots" and parts[2] == "btrfs":
            snaps = _subvol(parts[3])
    if info is None:
        args = dict(a.split("=", 1) for a in system.cmdline().split() if "=" in a)
        if "root" not in args:
            raise BootMgrError("Cannot tell where Portals is installed: no / line in "
                               "/etc/fstab and no root= on the kernel command line.")
        sv = ""
        for flag in args.get("rootflags", "").split(","):
            if flag.startswith("subvol="):
                sv = flag[len("subvol="):].strip("/")
        info = RootInfo(root=args["root"], subvol=sv)
    if snaps:
        info.snapshots_subvol = snaps
    return info


# --------------------------------------------------------------- kernels ---
def _version_key(v):
    return [int(p) if p.isdigit() else p for p in re.split(r"(\d+)", v)]


@dataclasses.dataclass
class Kernel:
    version: str
    vmlinuz: str
    initrd: str

    @property
    def portals(self):
        return self.version.endswith("-portals")


def find_kernels(boot):
    """Kernels in BOOT with an initrd: Portals kernels first, newest first."""
    out = []
    for k in glob.glob(os.path.join(boot, "vmlinuz-*")):
        v = os.path.basename(k)[len("vmlinuz-"):]
        initrd = os.path.join(boot, f"initrd.img-{v}")
        if os.path.isfile(k) and os.path.isfile(initrd):
            out.append(Kernel(v, k, initrd))
    out.sort(key=lambda k: _version_key(k.version), reverse=True)
    out.sort(key=lambda k: not k.portals)   # stable: Portals kernels first
    return out


# ------------------------------------------------------------------ plan ---
@dataclasses.dataclass
class Copy:
    src: str
    rel: str          # relative to \EFI\Portals, with /
    sha: str
    size: int


@dataclasses.dataclass
class Entry:
    id: str
    kind: str         # portals, previous, safe, snapshot, efi, app
    title: str
    kernel: str       # \EFI\... path
    initrd: list
    options: str

    def text(self):
        # kind app: "path" (boot managers older than kind app skip the entry)
        lines = [f"entry {self.id}", f"kind {self.kind}", f"title {self.title}",
                 f"{'path' if self.kind == 'app' else 'kernel'} {self.kernel}"]
        lines += [f"initrd {i}" for i in self.initrd]
        if self.options:
            lines.append(f"options {self.options}")
        return "\n".join(lines) + "\n"


@dataclasses.dataclass
class SyncPlan:
    entries: list
    default: str
    copies: list            # Copy, all files the entries need
    remove: list            # stale kernel folders (relative)
    notes: list             # skipped things, for the user
    settings: Settings
    conf: str = ""
    remove_files: list = dataclasses.field(default_factory=list)  # ESP-root files (/...)
    remove_core: bool = False      # Portals Core went away: remove its folders


    def needed(self, system, manifest):
        return _needed(system, manifest, self.copies)


def _needed(system, manifest, copies):
    """The copies whose file on the ESP is missing or different."""
    out = []
    for c in copies:
        dest = system.esp_path(c.rel)
        if manifest.get(c.rel) == c.sha and os.path.isfile(dest) and os.path.getsize(dest) == c.size:
            continue
        out.append(c)
    return out


def read_manifest(system):
    try:
        with open(system.esp_path("manifest.json")) as f:
            data = json.load(f)
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def _dir_size(path):
    total = 0
    for dirpath, _dirs, files in os.walk(path):
        for f in files:
            try:
                total += os.path.getsize(os.path.join(dirpath, f))
            except OSError:
                pass
    return total


def _free(system):
    try:
        return shutil.disk_usage(system.esp).free
    except OSError:
        return 0


def grub_loader(system):
    """\\EFI\\portals\\shimx64.efi (or grubx64.efi) if GRUB is on the ESP."""
    for name in GRUB_LOADERS:
        if os.path.isfile(ci_join(system.esp, "EFI", "portals", name)):
            return "\\EFI\\portals\\" + name
    return ""


def core_copies(system):
    """Portals Core's files (package portals-core) as copies to the top of the
    ESP; [] when it is not installed."""
    efi = os.path.join(system.core_dir, "BOOTX64.EFI")
    if not os.path.isfile(efi):
        return []
    files = [(efi, "/EFI/PortalsCore/BOOTX64.EFI")]
    for sub, dest in (("apps", "/PORTALS/APPS"), ("system", "/PORTALS/SYSTEM"),
                      ("fonts", "/PORTALS/FONTS"), ("syswow64", "/PORTALS/SYSWOW64")):
        top = os.path.join(system.core_dir, sub)
        for dirpath, dirs, names in os.walk(top):
            dirs.sort()
            for name in sorted(names):
                src = os.path.join(dirpath, name)
                rel = os.path.relpath(src, top).replace(os.sep, "/")
                files.append((src, f"{dest}/{rel}"))
    startup = os.path.join(system.core_dir, "STARTUP.TXT")
    if os.path.isfile(startup):
        files.append((startup, "/PORTALS/STARTUP.TXT"))
    return [Copy(src, rel, sha256(src), os.path.getsize(src)) for src, rel in files]


def plan_sync(system, settings=None, free=None, core=True):
    """What sync-bootmgr would do: entries, files to copy and to remove.
    core=False leaves Portals Core out (and removes it from the ESP)."""
    settings = settings or read_settings(system)
    info = root_info(system)
    kernels = find_kernels(system.p("/boot"))
    if not kernels:
        raise BootMgrError("No kernel with an initrd in /boot: nothing to start.")
    base = settings.cmdline_linux.split() + settings.cmdline_default.split() + settings.extra_options.split()
    notes = []

    # Each folder kernels/<version>-<hash of vmlinuz> holds a vmlinuz and initrd.
    folders = {}          # name -> [Copy vmlinuz, Copy initrd]
    by_hash = {}          # vmlinuz sha -> folder name

    def folder_for(version, vmlinuz, initrd):
        h = sha256(vmlinuz)
        if h in by_hash:
            return by_hash[h]
        name = f"{version}-{h[:8]}"
        folders[name] = [Copy(vmlinuz, f"kernels/{name}/vmlinuz", h, os.path.getsize(vmlinuz)),
                         Copy(initrd, f"kernels/{name}/initrd.img", sha256(initrd),
                              os.path.getsize(initrd))]
        by_hash[h] = name
        return name

    # In order of importance: what does not fit on the ESP is left out.
    wanted = []           # (entry, folder name or None)
    default = kernels[0]
    for i, k in enumerate(kernels[:1 + settings.previous]):
        name = folder_for(k.version, k.vmlinuz, k.initrd)
        title = "Portals" if i == 0 else f"Portals with kernel {k.version}"
        wanted.append((Entry(f"portals-{k.version}", "portals" if i == 0 else "previous", title,
                             esp_dos(f"kernels/{name}/vmlinuz"), [esp_dos(f"kernels/{name}/initrd.img")],
                             " ".join(info.options() + base)), name))
        if i == 0 and settings.safe_mode:
            wanted.append((Entry(f"safe-{k.version}", "safe", f"Portals in safe mode (kernel {k.version})",
                                 esp_dos(f"kernels/{name}/vmlinuz"),
                                 [esp_dos(f"kernels/{name}/initrd.img")],
                                 " ".join(info.options() + settings.cmdline_linux.split()
                                          + SAFE_OPTIONS.split())), name))

    # "Advanced startup": the snapshots, each with its own kernel (shared
    # with the installed one when it is the same file).
    try:
        snaps = snapshots_mod.list_snapshots(system.snapdir) if settings.snapshots else []
    except PermissionError:
        snaps = []
        notes.append("snapshots skipped: cannot read the snapshot folder (needs root)")
    count = 0
    for s in snaps:
        if count >= settings.snapshots:
            break
        if not s.bootable:
            continue
        boot = os.path.join(s.path, "boot")
        name = folder_for(s.kernel, os.path.join(boot, f"vmlinuz-{s.kernel}"),
                          os.path.join(boot, f"initrd.img-{s.kernel}"))
        sv = f"{info.snapshots_subvol}/{s.number}/snapshot"
        opts = (info.options(subvol="") + settings.cmdline_linux.split() + settings.cmdline_default.split()
                + settings.extra_options.split() + [f"rootflags=subvol={sv}", f"portals.snapshot={s.number}"])
        wanted.append((Entry(f"snapshot-{s.number}", "snapshot", s.title,
                             esp_dos(f"kernels/{name}/vmlinuz"), [esp_dos(f"kernels/{name}/initrd.img")],
                             " ".join(opts)), name))
        count += 1

    # Space: count only files that are not already on the ESP.
    manifest = read_manifest(system)
    existing = set()
    kdir = system.esp_path("kernels")
    if os.path.isdir(kdir):
        existing = {d for d in os.listdir(kdir) if os.path.isdir(os.path.join(kdir, d))}
    stale = sorted(existing - set(folders))
    budget = (_free(system) if free is None else free) - MARGIN
    budget += sum(_dir_size(os.path.join(kdir, d)) for d in stale)
    accepted, used = set(), set()
    entries = []
    for entry, name in wanted:
        if name not in accepted:
            cost = sum(c.size for c in _needed(system, manifest, folders[name]))
            if cost > budget:
                if entry.kind == "portals":
                    raise BootMgrError(
                        f"Not enough space on the EFI partition ({system.esp}) for kernel "
                        f"{default.version}: {cost // 2**20} MiB needed, "
                        f"{max(budget, 0) // 2**20} MiB free.")
                notes.append(f"left out (EFI partition full): {entry.title}")
                continue
            budget -= cost
            accepted.add(name)
        used.add(name)
        entries.append(entry)

    # Portals Core (preview): least important, left out when the ESP is full.
    corefiles = core_copies(system) if core else []
    if corefiles:
        cost = sum(c.size for c in _needed(system, manifest, corefiles))
        if cost > budget:
            notes.append(f"left out (EFI partition full): {CORE_TITLE} "
                         f"({cost // 2**20} MiB needed)")
            corefiles = []
        else:
            budget -= cost
            entries.append(Entry(CORE_ID, "app", CORE_TITLE, CORE_LOADER, [], ""))

    loader = grub_loader(system)
    if loader:
        entries.append(Entry("grub", "efi", "GRUB boot menu", loader, [], ""))

    copies = [c for name in sorted(used) for c in folders[name]] + corefiles
    old_core = {k for k in manifest if k.startswith("/")}
    plan = SyncPlan(entries, f"portals-{default.version}", copies,
                    [f"kernels/{d}" for d in sorted(existing - used)], notes, settings,
                    remove_files=sorted(old_core - {c.rel for c in corefiles}),
                    remove_core=bool(old_core) and not corefiles)
    plan.conf = entries_conf(plan, system)
    return plan


def bitlocker(system):
    """Is there a BitLocker partition? Its key is bound to an undisturbed start of Windows."""
    try:
        r = system.run(["lsblk", "-rno", "FSTYPE"])
        return "bitlocker" in (r.stdout or "").lower()
    except (OSError, AttributeError, TypeError):
        return False


def entries_conf(plan, system):
    s = plan.settings
    start = s.windows_start if s.windows_start != "auto" else "firmware" if bitlocker(system) else "direct"
    head = (f"# \\EFI\\Portals\\entries.conf - written by `portals boot sync-bootmgr` on "
            f"{system.stamp()} UTC.\n"
            "# Do not edit: it is rewritten when kernels or snapshots change.\n"
            "# Settings: /etc/portals/bootmgr.conf and /etc/default/grub.d/portals.cfg.\n"
            f"default {'windows' if s.default == 'windows' and s.windows == 'auto' else plan.default}\n"
            f"menu-timeout {s.menu_timeout}\n"
            f"fail-timeout {s.fail_timeout}\n"
            f"tries {s.tries}\n"
            f"keywait {s.keywait}\n"
            f"color {s.color}\n"
            f"look {s.look}\n"
            f"windows {s.windows}\n"
            f"choice-timeout {s.choice_timeout}\n"
            f"windows-start {start}\n")
    return head + "".join("\n" + e.text() for e in plan.entries)


def parse_entries_conf(text):
    """entries.conf -> (settings dict, [entry dicts]) (same rules as the C parser)."""
    glob_, entries, cur = {}, [], None
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        k, _, v = line.partition(" ")
        v = v.strip()
        if k == "entry":
            cur = {"id": v, "initrd": []}
            entries.append(cur)
        elif cur is not None:
            if k == "initrd":
                cur["initrd"].append(v)
            else:
                cur[k] = v
        else:
            glob_[k] = v
    return glob_, entries


# ----------------------------------------------------------------- apply ---
def _write_atomic(path, data, mode="w"):
    tmp = path + ".new"
    with open(tmp, mode) as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def _copy_atomic(src, dest):
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    tmp = dest + ".new"
    shutil.copyfile(src, tmp)
    with open(tmp, "rb") as f:
        os.fsync(f.fileno())
    os.replace(tmp, dest)


def refresh_binary(system, log=print):
    """After a package update: put the new portalsboot.efi on the ESP (and in
    \\EFI\\BOOT if install-bootmgr --fallback put it there)."""
    if not installed(system) or not os.path.isfile(system.efi_binary):
        return False
    new = sha256(system.efi_binary)
    targets = [system.esp_path("portalsboot.efi")]
    if os.path.isfile(system.esp_path("BOOTX64.EFI.before-portals")):
        targets.append(ci_join(system.esp, "EFI", "BOOT", "BOOTX64.EFI"))
    changed = False
    for t in targets:
        if not os.path.isfile(t) or sha256(t) != new:
            log(f"updating {t}")
            _copy_atomic(system.efi_binary, t)
            changed = True
    return changed


def snapshot_boot(system):
    return "portals.snapshot=" in system.cmdline()


def installed(system):
    return os.path.isfile(system.esp_path("portalsboot.efi"))


def remove_core(system, log=print):
    """Remove Portals Core's folders from the ESP: \\EFI\\PortalsCore, \\PORTALS
    (with \\PORTALS\\CONFIG, its registry) and \\Users\\User, the profile Core
    makes on its C: drive (only when \\Users holds nothing else)."""
    dirs = [ci_join(system.esp, "EFI", "PortalsCore"), ci_join(system.esp, "PORTALS")]
    users = ci_join(system.esp, "Users")
    if os.path.isdir(users) and [n.lower() for n in os.listdir(users)] == ["user"]:
        dirs.append(users)
    for d in dirs:
        if os.path.isdir(d):
            log(f"removing {d}")
            shutil.rmtree(d, ignore_errors=True)


def sync(system, dry_run=False, log=print, settings=None, free=None, core=True):
    """Bring \\EFI\\Portals\\ (and Portals Core) up to date. Returns the SyncPlan."""
    plan = plan_sync(system, settings, free, core)
    manifest = read_manifest(system)
    needed = plan.needed(system, manifest)
    for n in plan.notes:
        log(f"note: {n}")
    if dry_run:
        for c in needed:
            log(f"would copy {c.src} -> {esp_dos(c.rel)} ({c.size // 1024} KiB)")
        for r in plan.remove + plan.remove_files:
            log(f"would remove {esp_dos(r)}")
        if plan.remove_core:
            log("would remove \\EFI\\PortalsCore and \\PORTALS (Portals Core)")
        log(f"would write {esp_dos('entries.conf')}:")
        for line in plan.conf.splitlines():
            log(f"    | {line}")
        return plan
    os.makedirs(system.portals_dir, exist_ok=True)
    refresh_binary(system, log)
    for c in needed:
        log(f"copying {c.src} -> {esp_dos(c.rel)}")
        _copy_atomic(c.src, system.esp_path(c.rel))
        manifest[c.rel] = c.sha
    _write_atomic(system.esp_path("entries.conf"), plan.conf)
    for r in plan.remove:
        log(f"removing {esp_dos(r)}")
        shutil.rmtree(system.esp_path(r), ignore_errors=True)
    for r in plan.remove_files:
        log(f"removing {esp_dos(r)}")
        try:
            os.remove(system.esp_path(r))
        except FileNotFoundError:
            pass
    if plan.remove_core:
        remove_core(system, log)
    keep = {c.rel for c in plan.copies}
    manifest = {k: v for k, v in manifest.items() if k in keep}
    _write_atomic(system.esp_path("manifest.json"), json.dumps(manifest, indent=1, sort_keys=True) + "\n")
    log(f"boot manager: {len(plan.entries)} entries, default {plan.default}")
    return plan


# ----------------------------------------------------------------- state ---
def read_state(system):
    st = {"tries": 0, "last": "", "good": ""}
    try:
        with open(system.esp_path("state")) as f:
            for line in f:
                k, _, v = line.strip().partition("=")
                if k == "tries":
                    st["tries"] = _int(v, 0, 0, 1000000)
                elif k in ("last", "good"):
                    st[k] = v.strip()
    except OSError:
        pass
    return st


def state_text(st):
    return ("# Portals Boot Manager: start-ups not yet confirmed by Linux\n"
            f"tries={st['tries']}\nlast={st['last']}\ngood={st['good']}\n")


def booted_entry(system):
    """The entry the boot manager started (UEFI variable PortalsBootEntry), or ''."""
    data = system.efivar("PortalsBootEntry", VENDOR_GUID)
    if not data:
        return ""
    return data.decode("utf-16-le", "replace").split("\0", 1)[0]


def confirm_boot(system, log=print):
    """portals-bootmgr-ok.service: this start-up reached the login screen."""
    if snapshot_boot(system):
        log("started from a snapshot: not counted")
        return False
    entry = booted_entry(system)
    if not entry:
        log("not started by the Portals Boot Manager: nothing to do")
        return False
    st = read_state(system)
    st.update(tries=0, last=entry, good=entry)
    _write_atomic(system.esp_path("state"), state_text(st))
    log(f"start-up of {entry} confirmed")
    return True


def menu_next_boot(system, log=print):
    if not installed(system):
        raise BootMgrError("The Portals Boot Manager is not installed. To open the GRUB menu, "
                           "hold Shift or press Esc while the computer starts.")
    _write_atomic(system.esp_path("oneshot"), "show the boot menu at the next start\n")
    log("The boot menu will open at the next start.")


# -------------------------------------------------- hooks, units, efiboot ---
HOOK = f"""#!/bin/sh
# Portals Boot Manager: copy kernels and initrds to the EFI partition and
# rewrite \\EFI\\Portals\\entries.conf. Written by `portals boot install-bootmgr`;
# removed by `portals boot uninstall-bootmgr`.
[ -x /usr/bin/python3 ] || exit 0
{PYTHON_CMD} sync-bootmgr --if-installed --quiet || \\
	echo "portals: could not update the Portals Boot Manager" >&2
exit 0
"""

HOOK_PATHS = ["/etc/kernel/postinst.d/zz-portals-bootmgr",
              "/etc/kernel/postrm.d/zz-portals-bootmgr",
              "/etc/initramfs/post-update.d/portals-bootmgr"]

_ESP_UNIT = ESP.lstrip("/").replace("/", "-")   # boot-efi
UNITS = {
    "portals-bootmgr-ok.service": f"""[Unit]
Description=Portals: tell the boot manager that start-up worked
Documentation=man:portals(1)
After=multi-user.target display-manager.service {_ESP_UNIT}.mount
RequiresMountsFor={ESP}
ConditionKernelCommandLine=!portals.snapshot
ConditionPathExists=/sys/firmware/efi/efivars/PortalsBootEntry-{VENDOR_GUID}

[Service]
Type=oneshot
RemainAfterExit=yes
Environment=PYTHONPATH=/usr/lib/portals
ExecStart=/usr/bin/python3 -m portals.boot.bootmgr bootmgr-ok

[Install]
WantedBy=multi-user.target
""",
    "portals-bootmgr-snapshots.path": """[Unit]
Description=Portals: watch for new or removed snapshots (boot manager "Advanced startup")
ConditionPathIsDirectory=/.snapshots

[Path]
PathChanged=/.snapshots
Unit=portals-bootmgr-snapshots.service

[Install]
WantedBy=paths.target
""",
    "portals-bootmgr-snapshots.service": f"""[Unit]
Description=Portals: update the snapshot list of the boot manager
ConditionPathIsDirectory=/.snapshots
ConditionKernelCommandLine=!portals.snapshot
RequiresMountsFor={ESP}

[Service]
Type=oneshot
# Snapper writes info.xml just after it creates the snapshot folder.
ExecStartPre=/bin/sleep 3
Environment=PYTHONPATH=/usr/lib/portals
ExecStart=/usr/bin/python3 -m portals.boot.bootmgr sync-bootmgr --if-installed --quiet
Nice=10
IOSchedulingClass=idle
""",
}
ENABLE_UNITS = ["portals-bootmgr-ok.service", "portals-bootmgr-snapshots.path"]
UNIT_DIR = "/etc/systemd/system"


@dataclasses.dataclass
class BootEntry:
    num: str
    label: str
    path: str
    active: bool = True


def parse_efibootmgr(text):
    """`efibootmgr -v` output -> (BootOrder list, {num: BootEntry})."""
    order, entries = [], {}
    for line in text.splitlines():
        if line.startswith("BootOrder:"):
            order = [x.strip().upper() for x in line.split(":", 1)[1].split(",") if x.strip()]
            continue
        m = re.match(r"^Boot([0-9A-Fa-f]{4})(\*?)\s(.*)$", line)
        if not m:
            continue
        rest = m.group(3)
        if "\t" in rest:
            label, path = rest.split("\t", 1)
        else:
            mm = re.match(r"^(.*?)\s+((?:HD|PciRoot|FvVol|VenHw|File)\(.*)$", rest)
            label, path = (mm.group(1), mm.group(2)) if mm else (rest, "")
        entries[m.group(1).upper()] = BootEntry(m.group(1).upper(), label.strip(), path.strip(),
                                                bool(m.group(2)))
    return order, entries


def _is_ours(e):
    return e.label == LABEL or "portalsboot.efi" in e.path.lower()


def _is_grub(e):
    p = e.path.lower().replace("/", "\\")
    return e.label.lower() == "portals" or any(f"\\efi\\portals\\{n}" in p for n in GRUB_LOADERS)


def efi_entries(system):
    r = system.run(["efibootmgr", "-v"])
    if r.returncode != 0:
        raise BootMgrError("efibootmgr failed: " + (r.stderr or r.stdout).strip())
    return parse_efibootmgr(r.stdout)


def esp_disk(system):
    """(disk, partition number) of the ESP, e.g. ('/dev/nvme0n1', '1')."""
    r = system.run(["findmnt", "-n", "-o", "SOURCE,FSTYPE", "--mountpoint", system.esp])
    parts = r.stdout.split() if r.returncode == 0 else []
    if len(parts) < 2:
        raise BootMgrError(f"The EFI partition is not mounted at {system.esp}.")
    if parts[1] != "vfat":
        raise BootMgrError(f"{system.esp} is {parts[1]}, not the FAT EFI partition.")
    dev = parts[0]
    r = system.run(["lsblk", "-n", "-o", "PKNAME", dev])
    disk = r.stdout.strip().splitlines()[0].strip() if r.returncode == 0 and r.stdout.strip() else ""
    name = os.path.basename(dev)
    try:
        with open(system.p(f"/sys/class/block/{name}/partition")) as f:
            part = f.read().strip()
    except OSError:
        part = ""
    if not disk or not part:
        raise BootMgrError(f"Cannot tell which disk and partition {dev} is.")
    return f"/dev/{disk}", part


@dataclasses.dataclass
class Action:
    """One step of install/uninstall; render() for --dry-run."""
    what: str
    argv: list = None
    fn: object = None
    check: bool = True
    dry: object = None     # dry(log): show details in --dry-run

    def render(self):
        if self.argv:
            return " ".join(shlex.quote(a) for a in self.argv) + ("" if self.check else "  || true")
        return f"# {self.what}"


def _write_file_action(path, text, mode):
    def fn():
        os.makedirs(os.path.dirname(path), exist_ok=True)
        _write_atomic(path, text)
        os.chmod(path, mode)
    return Action(f"write {path}", fn=fn)


def plan_install(system, fallback=False, force=False):
    """The actions of install-bootmgr (checks first; raises BootMgrError)."""
    if not system.uefi():
        raise BootMgrError("This computer was not started with UEFI; the Portals Boot Manager "
                           "needs UEFI (GRUB stays in use).")
    if system.secure_boot() and not force:
        raise BootMgrError("Secure Boot is on, and the Portals Boot Manager is not signed: the "
                           "firmware would refuse it. Turn Secure Boot off, or keep GRUB.")
    if snapshot_boot(system):
        raise BootMgrError("Portals was started from a snapshot; start it normally first.")
    if not os.path.isfile(system.efi_binary):
        raise BootMgrError(f"{system.efi_binary} is missing (package portals-bootmgr).")
    disk, part = esp_disk(system)
    order, entries = efi_entries(system)

    acts = []
    pdir = system.portals_dir
    dest = os.path.join(pdir, "portalsboot.efi")
    acts.append(Action(f"copy {system.efi_binary} to {LOADER}", fn=lambda: _copy_atomic(system.efi_binary, dest)))
    if fallback:
        boot = ci_join(system.esp, "EFI", "BOOT", "BOOTX64.EFI")
        backup = os.path.join(pdir, "BOOTX64.EFI.before-portals")

        def fb():
            if os.path.isfile(boot) and not os.path.isfile(backup):
                _copy_atomic(boot, backup)
            _copy_atomic(system.efi_binary, boot)
        acts.append(Action("make it the fallback \\EFI\\BOOT\\BOOTX64.EFI "
                           "(the old one is kept as \\EFI\\Portals\\BOOTX64.EFI.before-portals)", fn=fb))
    acts.append(Action("copy the kernels and write \\EFI\\Portals\\entries.conf",
                       fn=lambda: sync(system, log=lambda m: None),
                       dry=lambda log: sync(system, dry_run=True, log=lambda m: log("    " + m))))
    for h in HOOK_PATHS:
        acts.append(_write_file_action(system.p(h), HOOK, 0o755))
    for name, text in UNITS.items():
        acts.append(_write_file_action(system.p(f"{UNIT_DIR}/{name}"), text, 0o644))
    acts.append(Action("enable the units", ["systemctl", "enable", *ENABLE_UNITS], check=False))

    ours = [n for n, e in entries.items() if _is_ours(e)]
    if not ours:
        acts.append(Action("add the firmware boot entry",
                           ["efibootmgr", "--create", "--disk", disk, "--part", part,
                            "--label", LABEL, "--loader", LOADER]))
    acts.append(Action("put the Portals Boot Manager first in BootOrder, GRUB second",
                       fn=lambda: set_boot_order(system)))
    return acts


def set_boot_order(system):
    """BootOrder: ours, GRUB's, then the rest (duplicates of ours removed)."""
    order, entries = efi_entries(system)
    ours = sorted(n for n, e in entries.items() if _is_ours(e))
    if not ours:
        raise BootMgrError("The firmware boot entry for the Portals Boot Manager is missing.")
    keep = ours[0]
    for extra in ours[1:]:
        system.run(["efibootmgr", "--bootnum", extra, "--delete-bootnum"])
    rest = [n for n in order if n not in ours]
    grub = [n for n in rest if n in entries and _is_grub(entries[n])]
    new = [keep] + grub + [n for n in rest if n not in grub]
    r = system.run(["efibootmgr", "--bootorder", ",".join(new)])
    if r.returncode != 0:
        raise BootMgrError("efibootmgr --bootorder failed: " + (r.stderr or r.stdout).strip())
    return new


def plan_uninstall(system):
    order, entries = efi_entries(system) if system.uefi() else ([], {})
    acts = []
    for n, e in sorted(entries.items()):
        if _is_ours(e):
            acts.append(Action(f"remove firmware boot entry {n}",
                               ["efibootmgr", "--bootnum", n, "--delete-bootnum"]))
    pdir = system.portals_dir
    backup = os.path.join(pdir, "BOOTX64.EFI.before-portals")
    if os.path.isfile(backup):
        boot = ci_join(system.esp, "EFI", "BOOT", "BOOTX64.EFI")
        acts.append(Action("put the old \\EFI\\BOOT\\BOOTX64.EFI back",
                           fn=lambda: (_copy_atomic(backup, boot), os.remove(backup))))
    acts.append(Action("disable the units", ["systemctl", "disable", *ENABLE_UNITS], check=False))
    for p in HOOK_PATHS + [f"{UNIT_DIR}/{u}" for u in UNITS]:
        path = system.p(p)
        if os.path.exists(path):
            acts.append(Action(f"remove {path}", fn=lambda path=path: os.remove(path)))

    def clean():
        if any(k.startswith("/") for k in read_manifest(system)):
            remove_core(system, log=lambda m: None)
        for name in ("portalsboot.efi", "entries.conf", "state", "oneshot", "manifest.json"):
            try:
                os.remove(os.path.join(pdir, name))
            except FileNotFoundError:
                pass
        shutil.rmtree(os.path.join(pdir, "kernels"), ignore_errors=True)
    acts.append(Action("remove portalsboot.efi, entries.conf, state and the kernel copies from "
                       "\\EFI\\Portals (GRUB's files there stay), and Portals Core's copy", fn=clean))
    return acts


def apply(actions, system, dry_run=False, log=print):
    for a in actions:
        if dry_run:
            log(f"would run: {a.render()}" if a.argv else f"would {a.what}")
            if a.dry:
                a.dry(log)
            continue
        log(a.what if not a.argv else f"{a.what}: {a.render()}")
        if a.argv:
            r = system.run(a.argv)
            if r.returncode != 0 and a.check:
                raise BootMgrError(f"'{a.render()}' failed: {(r.stderr or r.stdout).strip()}")
        else:
            a.fn()


def status(system):
    st = read_state(system)
    out = {"installed": installed(system), "esp": system.esp, "state": st,
           "booted_entry": booted_entry(system), "menu_next_boot":
           os.path.isfile(system.esp_path("oneshot")), "entries": [], "default": ""}
    try:
        with open(system.esp_path("entries.conf")) as f:
            g, entries = parse_entries_conf(f.read())
        out["default"] = g.get("default", "")
        out["entries"] = [{"id": e["id"], "kind": e.get("kind", ""), "title": e.get("title", "")}
                          for e in entries]
    except OSError:
        pass
    return out


# ------------------------------------------------------------------- cli ---
def _needs_root(e):
    print("portals boot: needs administrator rights (sudo).", file=sys.stderr)
    return 1


def main(argv=None, system=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    system = system or System()
    if not argv:
        print(__doc__)
        return 2
    cmd, rest = argv[0], argv[1:]
    p = argparse.ArgumentParser(prog=f"portals boot {cmd}")
    p.add_argument("--dry-run", "-n", action="store_true", help="only show what would be done")
    p.add_argument("--quiet", "-q", action="store_true")
    p.add_argument("--esp", default=None, help=argparse.SUPPRESS)
    if cmd == "install-bootmgr":
        p.add_argument("--fallback", action="store_true",
                       help="also install as \\EFI\\BOOT\\BOOTX64.EFI")
        p.add_argument("--force", action="store_true", help="install even with Secure Boot on")
        p.add_argument("--if-possible", action="store_true",
                       help="exit 0 (keep GRUB) when it cannot be installed (installer)")
    elif cmd == "sync-bootmgr":
        p.add_argument("--if-installed", action="store_true", help="do nothing unless installed")
        p.add_argument("--force", action="store_true", help="sync even in a snapshot")
        p.add_argument("--no-core", action="store_true",
                       help="leave Portals Core out and remove it from the ESP (portals-core prerm)")
    elif cmd == "bootmgr-status":
        p.add_argument("--json", action="store_true")
    elif cmd not in COMMANDS:
        print(f"portals boot: unknown command '{cmd}'", file=sys.stderr)
        return 2
    a = p.parse_args(rest)
    if a.esp:
        system.esp = a.esp
    log = (lambda m: None) if a.quiet else print
    try:
        if cmd == "--menu-next-boot":
            if a.dry_run:
                log(f"would write {esp_dos('oneshot')}")
                return 0
            menu_next_boot(system, log)
        elif cmd == "bootmgr-ok":
            confirm_boot(system, log)
        elif cmd == "bootmgr-status":
            st = status(system)
            if a.json:
                print(json.dumps(st, indent=2))
            else:
                print(f"Portals Boot Manager: {'installed' if st['installed'] else 'not installed'} "
                      f"({system.esp})")
                print(f"  default: {st['default']}   started now: {st['booted_entry'] or '-'}")
                print(f"  unconfirmed start-ups: {st['state']['tries']}   last good: "
                      f"{st['state']['good'] or '-'}   menu at next start: "
                      f"{'yes' if st['menu_next_boot'] else 'no'}")
                for e in st["entries"]:
                    mark = "*" if e["id"] == st["default"] else " "
                    print(f"  {mark} {e['kind']:<9} {e['title']}")
        elif cmd == "sync-bootmgr":
            if a.if_installed and not installed(system):
                return 0
            if snapshot_boot(system) and not a.force:
                log("started from a snapshot: the boot manager is not changed")
                return 0
            sync(system, dry_run=a.dry_run, log=log, core=not a.no_core)
        elif cmd == "install-bootmgr":
            try:
                acts = plan_install(system, fallback=a.fallback, force=a.force)
            except BootMgrError as e:
                if a.if_possible:
                    print(f"portals boot: keeping GRUB: {e}", file=sys.stderr)
                    return 0
                raise
            apply(acts, system, dry_run=a.dry_run, log=log)
            if not a.dry_run:
                log("The Portals Boot Manager starts Portals from the next start. "
                    "GRUB stays installed as the fallback.")
        elif cmd == "uninstall-bootmgr":
            apply(plan_uninstall(system), system, dry_run=a.dry_run, log=log)
            if not a.dry_run:
                log("GRUB starts Portals again from the next start.")
    except PermissionError as e:
        return _needs_root(e)
    except BootMgrError as e:
        print(f"portals boot: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
