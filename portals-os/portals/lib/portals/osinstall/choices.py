"""What the installer offers to choose from: languages, keyboard layouts,
time zones and how disks are described. No Qt here (tested without a display).

The lists come from the live system (glibc's SUPPORTED locales, the XKB rules
and the zoneinfo database); short built-in lists are used when those are missing.
"""
import datetime
import glob
import locale as _locale
import os
import re

LANGUAGES = [  # (locale, name shown, default keyboard layout); listed first, native names
    ("en_US.UTF-8", "English (United States)", "us"),
    ("en_GB.UTF-8", "English (United Kingdom)", "gb"),
    ("de_DE.UTF-8", "Deutsch (Deutschland)", "de"),
    ("de_AT.UTF-8", "Deutsch (Österreich)", "at"),
    ("de_CH.UTF-8", "Deutsch (Schweiz)", "ch"),
    ("fr_FR.UTF-8", "Français (France)", "fr"),
    ("fr_CA.UTF-8", "Français (Canada)", "ca"),
    ("es_ES.UTF-8", "Español (España)", "es"),
    ("es_MX.UTF-8", "Español (México)", "latam"),
    ("it_IT.UTF-8", "Italiano", "it"),
    ("pt_BR.UTF-8", "Português (Brasil)", "br"),
    ("pt_PT.UTF-8", "Português (Portugal)", "pt"),
    ("nl_NL.UTF-8", "Nederlands", "us"),
    ("pl_PL.UTF-8", "Polski", "pl"),
    ("cs_CZ.UTF-8", "Čeština", "cz"),
    ("sv_SE.UTF-8", "Svenska", "se"),
    ("da_DK.UTF-8", "Dansk", "dk"),
    ("nb_NO.UTF-8", "Norsk bokmål", "no"),
    ("fi_FI.UTF-8", "Suomi", "fi"),
    ("tr_TR.UTF-8", "Türkçe", "tr"),
    ("ru_RU.UTF-8", "Русский", "ru"),
    ("uk_UA.UTF-8", "Українська", "ua"),
    ("ja_JP.UTF-8", "日本語", "jp"),
    ("zh_CN.UTF-8", "中文 (简体)", "cn"),
    ("ko_KR.UTF-8", "한국어", "kr"),
]

KEYBOARDS = [
    ("us", "English (US)"), ("gb", "English (UK)"), ("de", "German"), ("at", "German (Austria)"),
    ("ch", "Swiss"), ("fr", "French"), ("be", "Belgian"), ("ca", "Canadian (French)"),
    ("es", "Spanish"), ("latam", "Spanish (Latin American)"), ("it", "Italian"),
    ("br", "Portuguese (Brazil)"), ("pt", "Portuguese"), ("nl", "Dutch"), ("pl", "Polish"),
    ("cz", "Czech"), ("se", "Swedish"), ("dk", "Danish"), ("no", "Norwegian"),
    ("fi", "Finnish"), ("tr", "Turkish"), ("ru", "Russian"), ("ua", "Ukrainian"),
    ("jp", "Japanese"), ("cn", "Chinese"), ("kr", "Korean"),
]

SUPPORTED = "/usr/share/i18n/SUPPORTED"
LOCALES_DIR = "/usr/share/i18n/locales"
XKB_RULES = "/usr/share/X11/xkb/rules/base.lst"
ZONE_REGIONS = ("Africa", "America", "Antarctica", "Asia", "Atlantic", "Australia",
                "Europe", "Indian", "Pacific")

_LOCALE_RE = re.compile(r"^[A-Za-z]{2,3}(_[A-Z]{2})?(\.UTF-8)?(@\w+)?$")
_LAYOUT_RE = re.compile(r"^[a-z]{2,8}$")


# ---------------------------------------------------------------- languages ---

def _read(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def _locale_title(name, locales_dir=LOCALES_DIR):
    """'German (Austria)' from LC_IDENTIFICATION of /usr/share/i18n/locales/de_AT."""
    text = _read(os.path.join(locales_dir, name))
    lang = terr = ""
    for line in text.splitlines():
        m = re.match(r'^\s*(language|territory)\s+"([^"]*)"', line)
        if m:
            if m.group(1) == "language" and not lang:
                lang = m.group(2)
            elif m.group(1) == "territory" and not terr:
                terr = m.group(2)
        if line.startswith("END LC_IDENTIFICATION"):
            break
    if not lang:
        return ""
    return f"{lang} ({terr})" if terr else lang


def list_languages(supported=SUPPORTED, locales_dir=LOCALES_DIR):
    """[(locale, name, keyboard)]: the built-in list first (native names), then
    every other UTF-8 locale glibc supports, named from its locale file."""
    out = list(LANGUAGES)
    have = {x[0] for x in out}
    extra = []
    for line in _read(supported).splitlines():
        parts = line.split()
        if len(parts) != 2 or parts[1] != "UTF-8":
            continue
        loc = parts[0]
        if ".UTF-8" not in loc or loc in have or not _LOCALE_RE.match(loc):
            continue
        base = loc.split(".")[0]
        title = _locale_title(base, locales_dir) or base
        have.add(loc)
        extra.append((loc, title, ""))
    extra.sort(key=lambda x: x[1].casefold())
    return out + extra


def default_keyboard_for(loc):
    for code, _name, kb in LANGUAGES:
        if code == loc and kb:
            return kb
    base = loc.split(".")[0]
    terr = base.split("_")[1].lower() if "_" in base else ""
    known = {k for k, _ in KEYBOARDS}
    for cand in (terr, base.split("_")[0]):
        if cand in known:
            return cand
    return "us"


def current_locale(languages=None):
    lang = os.environ.get("LANG") or ""
    if not lang:
        try:
            lang = _locale.setlocale(_locale.LC_CTYPE, None) or ""
        except _locale.Error:
            lang = ""
    base = lang.split(".")[0]
    for loc, _name, _kb in languages or LANGUAGES:
        if loc.split(".")[0] == base:
            return loc
    return "en_US.UTF-8"


# ---------------------------------------------------------------- keyboards ---

def list_keyboards(rules=XKB_RULES):
    """[(layout, name)] from the XKB rules (sorted by name), or the built-in list."""
    out, section = [], None
    for line in _read(rules).splitlines():
        if line.startswith("!"):
            section = line[1:].strip()
            continue
        if section != "layout" or not line.strip():
            continue
        code, _, name = line.strip().partition(" ")
        if _LAYOUT_RE.match(code) and code != "custom" and name.strip():
            out.append((code, name.strip()))
    if not out:
        return list(KEYBOARDS)
    out.sort(key=lambda x: x[1].casefold())
    return out


def current_keyboard(path="/etc/default/keyboard"):
    for line in _read(path).splitlines():
        if line.startswith("XKBLAYOUT="):
            val = line.split("=", 1)[1].strip().strip('"').split(",")[0]
            if val:
                return val
    return None


# --------------------------------------------------------------- time zones ---

def list_timezones(root="/usr/share/zoneinfo"):
    zones = set()
    try:
        import zoneinfo
        zones = set(zoneinfo.available_timezones())
    except Exception:  # noqa: BLE001
        zones = set()
    if not zones and os.path.isdir(root):
        for path in glob.glob(os.path.join(root, "*", "**"), recursive=True):
            if os.path.isfile(path):
                zones.add(os.path.relpath(path, root))
    out = sorted(z for z in zones if "/" in z and z.split("/")[0] in ZONE_REGIONS)
    return out + ["Etc/UTC"]


def current_timezone():
    tz = _read("/etc/timezone").strip()
    if tz:
        return tz
    try:
        link = os.readlink("/etc/localtime")
        if "zoneinfo/" in link:
            return link.split("zoneinfo/", 1)[1]
    except OSError:
        pass
    return "Etc/UTC"


def utc_offset(zone, when=None):
    """'UTC+01:00' (now, or at `when`); '' if the zone is unknown."""
    try:
        import zoneinfo
        tz = zoneinfo.ZoneInfo(zone)
    except Exception:  # noqa: BLE001
        return ""
    when = when or datetime.datetime.now(datetime.timezone.utc)
    off = when.astimezone(tz).utcoffset() or datetime.timedelta(0)
    mins = int(off.total_seconds() // 60)
    sign = "+" if mins >= 0 else "−"
    mins = abs(mins)
    return f"UTC{sign}{mins // 60:02d}:{mins % 60:02d}"


def zone_parts(zone):
    """'America/Argentina/Buenos_Aires' -> ('Buenos Aires', 'America, Argentina')."""
    if zone == "Etc/UTC":
        return "Coordinated Universal Time", "UTC"
    parts = zone.replace("_", " ").split("/")
    return parts[-1], ", ".join(parts[:-1])


def zone_title(zone):
    city, region = zone_parts(zone)
    off = utc_offset(zone)
    if zone == "Etc/UTC":
        return "UTC"
    return f"{city} ({off})" if off else city


# ------------------------------------------------------------------- motion ---

def reduced_motion(environ=os.environ, home=None):
    """True when animations should be off: PORTALS_REDUCED_MOTION=1, or KDE's
    "Animation speed" set to instant (AnimationDurationFactor=0 in kdeglobals)."""
    v = (environ.get("PORTALS_REDUCED_MOTION") or "").strip().lower()
    if v in ("1", "yes", "true", "on"):
        return True
    if v in ("0", "no", "false", "off"):
        return False
    home = home or environ.get("HOME") or os.path.expanduser("~")
    cfg = environ.get("XDG_CONFIG_HOME") or os.path.join(home, ".config")
    try:
        with open(os.path.join(cfg, "kdeglobals"), encoding="utf-8", errors="replace") as f:
            for line in f:
                k, _, val = line.strip().partition("=")
                if k == "AnimationDurationFactor":
                    return float(val) <= 0.0
    except (OSError, ValueError):
        pass
    return False



# -------------------------------------------------------------------- disks ---

def disk_size(n):
    """Disk sizes the way the box says them (decimal): 500 GB, 2 TB."""
    n = float(n or 0)
    for unit in ("bytes", "KB", "MB", "GB", "TB"):
        if n < 1000 or unit == "TB":
            if n >= 10 or unit == "bytes":
                return f"{n:.0f} {unit}"
            return f"{n:.1f}".rstrip("0").rstrip(".") + f" {unit}"
        n /= 1000
    return ""


def disk_kind(d):
    """'NVMe SSD', 'SATA SSD', 'Hard drive', 'USB drive', 'Virtual disk', ..."""
    tran = (d.tran or "").lower()
    if tran == "nvme":
        return "NVMe SSD"
    if tran == "usb" or d.removable:
        return "USB drive" if tran == "usb" else "Removable"
    if tran == "mmc":
        return "SD card"
    if tran == "virtio" or (not tran and d.name.startswith("vd")):
        return "Virtual disk"
    rota = getattr(d, "rotational", None)
    label = {"sata": "SATA", "ata": "ATA", "scsi": "SCSI", "sas": "SAS"}.get(tran, tran.upper())
    if rota is True:
        return "Hard drive"
    if rota is False:
        return f"{label} SSD" if label else "SSD"
    return f"{label} disk" if label else "Disk"


def disk_icon(d):
    kind = disk_kind(d)
    if "NVMe" in kind:
        return "nvme"
    if kind in ("USB drive", "Removable", "SD card"):
        return "usb"
    if kind == "Hard drive":
        return "hdd"
    return "ssd"


def keeps(d):
    """What stays when Portals goes next to it."""
    return " and ".join(getattr(d, "systems", None) or []) or "what is there"


def disk_note(d):
    """One line about what is on the disk now (or why it cannot be used)."""
    if not d.usable:
        reason = d.reason or "cannot be used"
        return reason[:1].upper() + reason[1:]
    if getattr(d, "mode", "erase") == "alongside":
        return f"Keeps {keeps(d)} and its files"
    parts = getattr(d, "parts", 0)
    if not parts:
        return "Empty: nothing on it yet"
    systems = getattr(d, "systems", None) or []
    used = disk_size(getattr(d, "used", 0))
    what = f"{parts} partition" + ("" if parts == 1 else "s")
    if systems:
        return "Erases " + " and ".join(systems) + f" · {what}"
    return f"{what} · {used} in use"


def disk_used_fraction(d):
    size = d.size or 0
    used = getattr(d, "used", 0) or 0
    if size <= 0:
        return 0.0
    return max(0.0, min(1.0, used / size))


def disk_name(d):
    return d.model or f"Disk {d.name}"


def describe_disk(d):
    """Everything the disk card shows, as plain values."""
    beside = getattr(d, "mode", "erase") == "alongside"
    return {"path": getattr(d, "key", d.path), "name": f"Next to {keeps(d)}" if beside else disk_name(d),
            "kind": disk_name(d) if beside else disk_kind(d),
            "size": f"{disk_size(d.free_size)} free" if beside else disk_size(d.size), "icon": disk_icon(d), "note": disk_note(d),
            "used": disk_used_fraction(d), "usable": bool(d.usable)}


SHRINK_HELP = ("Want to keep Windows? Make room first, in Windows: right-click Start, open <b>Disk Management</b>, right-click "
               "drive C:, choose <b>Shrink Volume</b> and enter at least 51200 (50 GB). Leave the new space unallocated, "
               "shut down, and start this installer again.")


def disk_notice(d, disks, firmware="uefi"):
    """The box under the drives: what will happen to the chosen one. HTML; names are escaped."""
    esc = lambda s: s.replace("&", "&amp;").replace("<", "&lt;")  # noqa: E731
    name = lambda x: f'<b><font color="#FFFFFF">{esc(disk_name(x))} ({disk_size(x.size)})</font></b>'  # noqa: E731
    windows = [x for x in disks if "Windows" in x.systems]
    beside = [x for x in disks if x.mode == "alongside"]
    if d is not None and d.mode == "alongside":
        return (f"<b>{esc(keeps(d))}</b> and all files on {name(d)} stay. Portals uses the {disk_size(d.free_size)} that are free. "
                "Each time the PC starts, you choose which one to use. Have a backup of important files, and your BitLocker "
                "recovery key if Windows uses BitLocker.")
    out = "Pick a drive above. Everything on it will be erased, including files and any other system on it."
    if d is not None:
        what = " and ".join(d.systems)
        out = f"Everything on {name(d)} will be erased, including " + (f"<b>{esc(what)}</b>, all its programs and your files."
                                                                       if what else "files and any other system on it.")
    if windows and not beside:
        out += "<br><br>" + (SHRINK_HELP if firmware == "uefi" else
                             "Installing next to Windows needs a PC that starts in UEFI mode; this one started in BIOS mode.")
    return out


def firmware_name(fw):
    return "UEFI" if fw == "uefi" else "BIOS (legacy)"
