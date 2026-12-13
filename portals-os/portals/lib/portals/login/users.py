"""People who can sign in, their pictures, and the Wayland sessions.

Runs in the root daemon (it can read every home folder); the greeter gets
the result over the socket, pictures included, because it runs as a system
user that cannot read 0700 home folders.
"""
import configparser
import glob
import os
import shlex
from dataclasses import dataclass, field

NOLOGIN_SHELLS = {"/usr/sbin/nologin", "/sbin/nologin", "/bin/false", "/usr/bin/false",
                  "/bin/sync", ""}
MAX_ICON_BYTES = 1024 * 1024


@dataclass
class User:
    name: str
    uid: int
    gid: int
    real_name: str
    home: str
    shell: str
    icon: str = ""  # path of the account picture (readable by root)


def read_login_defs(text):
    """UID_MIN / UID_MAX from /etc/login.defs text (defaults 1000 / 60000)."""
    vals = {"UID_MIN": 1000, "UID_MAX": 60000}
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0] in vals:
            try:
                vals[parts[0]] = int(parts[1])
            except ValueError:
                pass
    return vals["UID_MIN"], vals["UID_MAX"]


def parse_passwd(text, uid_min=1000, uid_max=60000, hidden=(), allow_root=False):
    """Human accounts from /etc/passwd text, sorted by uid."""
    users, seen = [], set()
    for line in text.splitlines():
        if not line or line.startswith(("#", "+", "-")):
            continue
        f = line.split(":")
        if len(f) < 7:
            continue
        name, _pw, uid, gid, gecos, home, shell = f[:7]
        try:
            uid, gid = int(uid), int(gid)
        except ValueError:
            continue
        if name in seen or name in hidden or not name:
            continue
        human = uid_min <= uid <= uid_max or (allow_root and uid == 0)
        if not human or name == "nobody" or shell.strip() in NOLOGIN_SHELLS:
            continue
        seen.add(name)
        users.append(User(name, uid, gid, gecos.split(",")[0].strip(), home, shell.strip()))
    users.sort(key=lambda u: (u.uid, u.name))
    return users


def find_icon(user, accounts_dir="/var/lib/AccountsService"):
    """The account picture: AccountsService first (what Plasma's settings
    write), then ~/.face.icon and ~/.face. '' if none."""
    cands = []
    ini = os.path.join(accounts_dir, "users", user.name)
    cp = configparser.ConfigParser(interpolation=None, strict=False)
    try:
        with open(ini, encoding="utf-8", errors="replace") as f:
            cp.read_string(f.read())
        icon = cp.get("User", "Icon", fallback="").strip()
        if icon:
            cands.append(icon)
    except (OSError, configparser.Error):
        pass
    cands += [os.path.join(accounts_dir, "icons", user.name),
              os.path.join(user.home, ".face.icon"), os.path.join(user.home, ".face")]
    for c in cands:
        try:
            if os.path.isfile(c) and 0 < os.path.getsize(c) <= MAX_ICON_BYTES:
                return c
        except OSError:
            continue
    return ""


_MAGIC = (b"\x89PNG\r\n\x1a\n", b"\xff\xd8\xff", b"GIF87a", b"GIF89a", b"BM")


def read_icon(user, path=None):
    """Bytes of the account picture, or b"". Safe to run as root on a
    user-controlled path: no symlinks, regular files only, owned by the user
    or root, small, and it must look like an image (so ~/.face cannot be
    pointed at /etc/shadow to leak it to the greeter)."""
    path = path if path is not None else user.icon
    if not path:
        return b""
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC)
    except OSError:
        return b""
    try:
        st = os.fstat(fd)
        import stat as _stat
        if not _stat.S_ISREG(st.st_mode) or st.st_size > MAX_ICON_BYTES:
            return b""
        if st.st_uid not in (0, user.uid):
            return b""
        data = b""
        while len(data) <= MAX_ICON_BYTES:
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            data += chunk
    except OSError:
        return b""
    finally:
        os.close(fd)
    if len(data) > MAX_ICON_BYTES:
        return b""
    if data.startswith(_MAGIC) or (data[:4] == b"RIFF" and data[8:12] == b"WEBP"):
        return data
    return b""


def list_users(cfg, passwd="/etc/passwd", login_defs="/etc/login.defs",
               accounts_dir="/var/lib/AccountsService"):
    def read(p):
        try:
            with open(p, encoding="utf-8", errors="replace") as f:
                return f.read()
        except OSError:
            return ""
    uid_min, uid_max = read_login_defs(read(login_defs))
    users = parse_passwd(read(passwd), uid_min, uid_max, cfg.hidden_users(),
                         bool(cfg.get("allow_root")))
    for u in users:
        u.icon = find_icon(u, accounts_dir)
    return users


# --------------------------------------------------------------- sessions ---

@dataclass
class Session:
    id: str
    name: str
    exec: list = field(default_factory=list)
    desktop_names: str = ""
    path: str = ""


def parse_desktop_session(text, sid, path=""):
    """A wayland-sessions/*.desktop file -> Session, or None if unusable."""
    cp = configparser.ConfigParser(interpolation=None, strict=False)
    cp.optionxform = str
    try:
        cp.read_string(text)
    except configparser.Error:
        return None
    if not cp.has_section("Desktop Entry"):
        return None
    e = cp["Desktop Entry"]
    if e.get("Hidden", "").lower() == "true" or e.get("NoDisplay", "").lower() == "true":
        return None
    try:
        argv = shlex.split(e.get("Exec", ""))
    except ValueError:
        return None
    argv = [a for a in argv if not (len(a) == 2 and a[0] == "%")]
    if not argv:
        return None
    return Session(sid, e.get("Name", sid), argv, e.get("DesktopNames", ""), path)


def list_sessions(dirs):
    out, seen = [], set()
    for d in dirs:
        for p in sorted(glob.glob(os.path.join(d, "*.desktop"))):
            sid = os.path.basename(p)[:-len(".desktop")]
            if sid in seen:
                continue
            try:
                with open(p, encoding="utf-8", errors="replace") as f:
                    s = parse_desktop_session(f.read(), sid, p)
            except OSError:
                s = None
            if s:
                seen.add(sid)
                out.append(s)
    return out


def pick_session(sessions, wanted, fallback="plasma"):
    by_id = {s.id: s for s in sessions}
    for sid in (wanted, fallback):
        if sid and sid in by_id:
            return by_id[sid]
    return sessions[0] if sessions else None
