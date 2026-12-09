"""Windows-style drive letters for Portals Files (no Qt in here).

Drives
  C:  the Portals system disk (/). Always C:, can't be changed.
  D:, E:, ...  other internal partitions/disks mounted by the system, then
      removable drives (USB sticks, SD cards, optical discs). A, B and C are
      never handed out automatically (as on Windows).
  Partitions mounted on system folders (/home, /usr, /var, /boot, ...) are
  "mounted folders": they are part of C: and get no letter of their own. So do
  pseudo filesystems, loop/snap images and further mounts of a device that is
  already shown (btrfs subvolumes, bind mounts).

Letters are remembered per device in the settings ("drives":
{"uuid:<fs uuid>" or "dev:<device>|<label>": "E"}). A device that comes back
gets its old letter; letters remembered for absent devices are kept free
until no other letter is left.

Windows paths (typed in the address bar) -> Linux paths
  "C:\\Users\\x", "c:/Users/x", "D:" (drive root), "C:foo" (= C:\\foo),
  "\\usr\\share" (= on C:), surrounding double quotes are dropped.
  Environment variables, case-insensitive:
    %USERPROFILE%  -> home folder              %HOMEPATH%    -> home without drive
    %HOMEDRIVE%    -> drive of the home folder %SYSTEMDRIVE% -> C:
    %APPDATA%      -> $XDG_CONFIG_HOME (~/.config): settings, like Roaming
    %LOCALAPPDATA% -> $XDG_DATA_HOME (~/.local/share): per-machine app data
    %TEMP%, %TMP%  -> $TMPDIR or /tmp          %USERNAME%    -> login name
    %PUBLIC%       -> /home (the folder that holds all users' homes)
    %PROGRAMDATA%, %ALLUSERSPROFILE% -> /usr/share (machine-wide app data)
    anything else  -> the Linux environment variable of that name (%HOME%, %XDG_...%)
  There is no Windows folder on the system disk: %WINDIR% / %SYSTEMROOT% stay
  unexpanded (each Windows program has its own in its capsule).

The mount table comes from `provider` (a function returning raw volumes);
tests replace it, and `run` / `which` used by eject().
"""
import os
import re
import shutil
import subprocess

LETTERS = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
AUTO_LETTERS = LETTERS[3:]                 # D..Z

PSEUDO_FS = {"proc", "sysfs", "devtmpfs", "devpts", "tmpfs", "ramfs", "cgroup", "cgroup2",
             "securityfs", "pstore", "efivarfs", "bpf", "debugfs", "tracefs", "configfs",
             "fusectl", "mqueue", "hugetlbfs", "autofs", "binfmt_misc", "nsfs", "overlay",
             "squashfs", "fuse.portal", "fuse.gvfsd-fuse", "rpc_pipefs", "selinuxfs",
             "zram", "swap"}
OPTICAL_FS = {"iso9660", "udf"}
# partitions mounted here are part of the system disk ("mounted folders")
SYSTEM_DIRS = ("/boot", "/efi", "/home", "/usr", "/var", "/opt", "/tmp", "/srv", "/root",
               "/snap", "/nix", "/gnu", "/sys", "/proc", "/dev", "/run/credentials",
               "/etc", "/lib", "/bin", "/sbin")
REMOVABLE_DIRS = ("/media/", "/run/media/")


# ------------------------------------------------------------ mount table ---

def _unescape(s):
    """/proc/mounts and /dev/disk/by-label escape spaces as \\040 / \\x20."""
    s = re.sub(r"\\([0-7]{3})", lambda m: chr(int(m.group(1), 8)), s)
    return re.sub(r"\\x([0-9a-fA-F]{2})", lambda m: chr(int(m.group(1), 16)), s)


def parse_mounts(text):
    """/proc/mounts text -> [(device, root, fstype, options)]."""
    out = []
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 4:
            out.append((_unescape(parts[0]), _unescape(parts[1]), parts[2], parts[3]))
    return out


def _by_dir(name):
    """/dev/disk/by-uuid or by-label -> {real device: value}."""
    d = os.path.join("/dev/disk", name)
    out = {}
    try:
        for entry in os.listdir(d):
            out[os.path.realpath(os.path.join(d, entry))] = _unescape(entry)
    except OSError:
        pass
    return out


def _sys_removable(dev):
    """True/False from sysfs (USB or removable flag on the disk), None if unknown."""
    name = os.path.basename(os.path.realpath(dev))
    sysdir = os.path.join("/sys/class/block", name)
    if not os.path.exists(sysdir):
        return None
    real = os.path.realpath(sysdir)
    if "/usb" in real or name.startswith("sr") or name.startswith("mmcblk"):
        return True
    for d in (real, os.path.dirname(real)):         # partition -> its disk
        try:
            with open(os.path.join(d, "removable")) as f:
                if f.read().strip() == "1":
                    return True
        except OSError:
            continue
    return False


def wanted(device, root, fstype):
    """Is this mount a candidate drive at all (before de-duplication)?"""
    if root == "/":
        return True
    if fstype in PSEUDO_FS or not device.startswith("/dev/"):
        return False
    if device.startswith(("/dev/loop", "/dev/zram", "/dev/ram")):
        return False
    for d in SYSTEM_DIRS:
        if root == d or root.startswith(d + "/"):
            return False
    return True


def system_volumes(mounts_file="/proc/self/mounts"):
    """The real provider: raw volumes from the mount table."""
    try:
        with open(mounts_file) as f:
            mounts = parse_mounts(f.read())
    except OSError:
        mounts = [("", "/", "", "")]
    uuids, labels = _by_dir("by-uuid"), _by_dir("by-label")
    out = []
    for dev, root, fs, _opts in mounts:
        if not wanted(dev, root, fs):
            continue
        try:
            st = os.statvfs(root)
            total, free = st.f_blocks * st.f_frsize, st.f_bavail * st.f_frsize
        except OSError:
            continue
        real = os.path.realpath(dev) if dev.startswith("/dev/") else dev
        removable = _sys_removable(dev) if dev.startswith("/dev/") else None
        if removable is None:
            removable = root.startswith(REMOVABLE_DIRS)
        out.append({"device": dev, "root": root, "fstype": fs,
                    "uuid": uuids.get(real, ""), "label": labels.get(real, ""),
                    "total": total, "free": free,
                    "removable": bool(removable) and root != "/",
                    "optical": fs in OPTICAL_FS or os.path.basename(real).startswith("sr")})
    return out


provider = system_volumes          # tests replace this


def _natural(s):
    return [int(t) if t.isdigit() else t.lower() for t in re.split(r"(\d+)", s)]


def filter_volumes(vols):
    """Drop unwanted mounts and further mounts of an already listed device."""
    keep = [v for v in vols if wanted(v.get("device", ""), v["root"], v.get("fstype", ""))]
    keep.sort(key=lambda v: (v["root"] != "/", len(v["root"]), v["root"]))
    seen, out = set(), []
    for v in keep:
        dev = v.get("device") or ""
        if dev and dev in seen:
            continue                    # btrfs subvolume / bind mount of the same disk
        seen.add(dev)
        out.append(v)
    return out


def drive_key(v):
    if v.get("uuid"):
        return "uuid:" + v["uuid"]
    return f"dev:{v.get('device', '')}|{v.get('label', '')}"


def _kind_name(v):
    if v["root"] == "/":
        return "Local Disk"
    if v.get("optical"):
        return v.get("label") or "DVD Drive"
    if v.get("removable"):
        return v.get("label") or "USB Drive"
    return v.get("label") or "Local Disk"


# ------------------------------------------------------------- the table ---

class DriveTable:
    """The current drives with their letters. `saved` is the settings dict
    {key: letter}; it is updated in place when letters are handed out."""

    def __init__(self, saved=None):
        self.saved = saved if saved is not None else {}
        self.drives = []
        self._vols = []

    def refresh(self, vols=None):
        """Re-read the volumes; True when letters, labels or roots changed."""
        before = self.signature()
        vols = filter_volumes(list(provider() if vols is None else vols))
        self._vols = list(vols)
        if not any(v["root"] == "/" for v in vols):
            vols.insert(0, {"device": "", "root": "/", "fstype": "", "total": 0, "free": 0})
            try:
                st = os.statvfs("/")
                vols[0].update(total=st.f_blocks * st.f_frsize, free=st.f_bavail * st.f_frsize)
            except OSError:
                pass
        root = [v for v in vols if v["root"] == "/"]
        rest = [v for v in vols if v["root"] != "/"]
        # stable order for new letters: internal disks, then removable, by device name
        rest.sort(key=lambda v: (bool(v.get("removable")), _natural(v.get("device") or ""),
                                 v["root"]))
        present = {drive_key(v) for v in rest}
        taken = {"C"}
        letters = {}
        for v in rest:                                  # remembered letters first
            k = drive_key(v)
            L = self.saved.get(k)
            if isinstance(L, str) and L in LETTERS and L not in taken and k not in letters:
                letters[k] = L
                taken.add(L)
        for v in rest:
            k = drive_key(v)
            if k in letters:
                continue
            reserved = {L for kk, L in self.saved.items() if kk not in present}
            free = [L for L in AUTO_LETTERS if L not in taken and L not in reserved]
            if not free:                                # reuse an absent drive's letter
                free = [L for L in AUTO_LETTERS if L not in taken]
            if not free:
                letters[k] = None
                continue
            L = free[0]
            for kk in [kk for kk, LL in self.saved.items() if LL == L and kk not in present]:
                del self.saved[kk]
            letters[k] = L
            taken.add(L)
            self.saved[k] = L
        out = []
        for v in root + rest:
            k = drive_key(v)
            L = "C" if v["root"] == "/" else letters.get(k)
            name = _kind_name(v)
            out.append({"letter": L, "key": k, "root": v["root"], "name": name,
                        "label": f"{name} ({L}:)" if L else name,
                        "device": v.get("device", ""), "uuid": v.get("uuid", ""),
                        "fstype": v.get("fstype", ""),
                        "total": v.get("total", 0), "free": v.get("free", 0),
                        "removable": bool(v.get("removable")) and v["root"] != "/",
                        "optical": bool(v.get("optical"))})
        out.sort(key=lambda d: (d["letter"] is None, d["letter"] or "", d["root"]))
        self.drives = out
        return self.signature() != before

    def signature(self):
        return [(d["letter"], d["root"], d["label"], d["removable"]) for d in self.drives]

    def by_letter(self, letter):
        letter = (letter or "").upper()
        for d in self.drives:
            if d["letter"] == letter:
                return d
        return None

    def by_root(self, root):
        for d in self.drives:
            if d["root"] == root:
                return d
        return None

    def for_path(self, path):
        """(drive, path relative to its root) of the lettered drive holding path."""
        best = None
        for d in self.drives:
            r = d["root"]
            if d["letter"] and (path == r or r == "/" or path.startswith(r.rstrip("/") + "/")):
                if best is None or len(r) > len(best["root"]):
                    best = d
        if best is None:
            return None, ""
        return best, path[len(best["root"]):].lstrip("/") if best["root"] != "/" \
            else path.lstrip("/")

    def free_letters(self, drive=None):
        """Letters a drive may be given: A-Z except C and those of present drives."""
        taken = {d["letter"] for d in self.drives if d["letter"] and d is not drive}
        taken.add("C")
        return [L for L in LETTERS if L not in taken]

    def set_letter(self, drive, letter):
        letter = (letter or "").upper()
        if drive["root"] == "/" or letter not in self.free_letters(drive):
            raise ValueError(f"{letter}: can't be used for {drive['label']}")
        for k in [k for k, L in self.saved.items() if L == letter]:
            del self.saved[k]               # an absent drive gives the letter up
        self.saved[drive["key"]] = letter
        self.refresh(self._vols)


# ------------------------------------------------------------------ paths ---

_DRIVE_RE = re.compile(r"^([A-Za-z]):(.*)$", re.S)
_VAR_RE = re.compile(r"%([A-Za-z_][A-Za-z0-9_()]*)%")


def env_values(table, home, env=None):
    """%NAME% (upper case) -> Linux path or text. See the module docstring."""
    env = os.environ if env is None else env
    home = os.path.normpath(home)
    win_home = to_windows(home, table) or "C:\\"
    vals = {
        "USERPROFILE": home,
        "HOMEDRIVE": win_home[:2],
        "HOMEPATH": win_home[2:] or "\\",
        "SYSTEMDRIVE": "C:",
        "APPDATA": env.get("XDG_CONFIG_HOME") or os.path.join(home, ".config"),
        "LOCALAPPDATA": env.get("XDG_DATA_HOME") or os.path.join(home, ".local", "share"),
        "TEMP": env.get("TMPDIR") or "/tmp",
        "TMP": env.get("TMPDIR") or "/tmp",
        "USERNAME": env.get("USER") or env.get("LOGNAME") or os.path.basename(home),
        "PUBLIC": os.path.dirname(home) if os.path.dirname(home) == "/home" else "/home",
        "PROGRAMDATA": "/usr/share",
        "ALLUSERSPROFILE": "/usr/share",
    }
    return vals


def expand_vars(text, table, home, env=None):
    env = os.environ if env is None else env
    vals = env_values(table, home, env)
    upper_env = {k.upper(): v for k, v in env.items()}

    def sub(m):
        name = m.group(1).upper()
        if name in vals:
            return vals[name]
        if name in upper_env and name not in ("WINDIR", "SYSTEMROOT"):
            return upper_env[name]
        return m.group(0)

    return _VAR_RE.sub(sub, text)


def looks_windows(text):
    t = text.strip().strip('"')
    return bool(_DRIVE_RE.match(t) or _VAR_RE.search(t) or t.startswith("\\")
                or ("\\" in t and not t.startswith(("/", "~", "file:"))))


def to_linux(text, table, home, env=None):
    """A Windows-style path -> Linux path, or None if text isn't one (or the
    drive letter is unknown). Linux paths are returned unchanged by the caller."""
    t = text.strip()
    if len(t) >= 2 and t[0] == t[-1] == '"':
        t = t[1:-1].strip()
    if not looks_windows(t):
        return None
    t = expand_vars(t, table, home, env)
    m = _DRIVE_RE.match(t)
    if m:
        drive = table.by_letter(m.group(1))
        if drive is None:
            return None
        root, rest = drive["root"], m.group(2)
    elif t.startswith("\\"):
        root, rest = "/", t
    elif t.startswith("/"):
        return os.path.normpath(t.replace("\\", "/"))      # %USERPROFILE%\Documents
    else:
        return None
    rest = rest.replace("\\", "/").strip("/")
    path = os.path.normpath(os.path.join(root, rest)) if rest else root
    return "/" + path.lstrip("/") if path.startswith("//") else path


def to_windows(path, table):
    """Linux path -> "C:\\home\\neil" (None if no lettered drive holds it)."""
    if not path or not path.startswith("/"):
        return None
    drive, rel = table.for_path(os.path.normpath(path))
    if drive is None:
        return None
    return f"{drive['letter']}:\\" + rel.replace("/", "\\")


def quote(text):
    """Explorer's "Copy as path" puts each path in double quotes."""
    return f'"{text}"'


# ------------------------------------------------------------------ eject ---

run = subprocess.run
which = shutil.which


def eject(drive):
    """Unmount and power off / eject a removable drive.
    Returns (ok, message). Uses udisksctl when there, else `gio mount -e`."""
    dev, root = drive.get("device") or "", drive["root"]
    errors = []

    def call(cmd):
        try:
            r = run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE, text=True, timeout=60)
        except (OSError, subprocess.SubprocessError) as e:
            errors.append(str(e))
            return False
        if r.returncode != 0:
            errors.append((r.stderr or r.stdout or "").strip() or f"{cmd[0]} failed")
            return False
        return True

    if dev.startswith("/dev/") and which("udisksctl"):
        if call(["udisksctl", "unmount", "--no-user-interaction", "-b", dev]):
            if drive.get("optical") and which("eject"):
                call(["eject", dev])
            else:
                call(["udisksctl", "power-off", "--no-user-interaction", "-b", dev])
            return True, f"{drive['label']} can now be safely removed."
    if which("gio") and call(["gio", "mount", "-e", root]):
        return True, f"{drive['label']} can now be safely removed."
    msg = errors[-1] if errors else "udisksctl and gio are not installed"
    return False, f"Couldn't eject {drive['label']}: {msg}"
