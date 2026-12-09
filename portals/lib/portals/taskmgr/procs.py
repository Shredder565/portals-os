"""Process sampling and grouping for Task Manager (no Qt here).

Everything reads from a /proc tree whose root can be changed, so the tests run
against a fake one. Per-process facts that never change while the process lives
(command line, environment-derived WINEPREFIX, user) are cached by
(pid, start time); each tick only stat, statm and io are read again.

CPU % is the share of the whole machine (all logical processors together),
like Windows: delta of the process' utime+stime divided by the delta of all
jiffies in the "cpu" line of /proc/stat.
"""
import configparser
import glob
import os
import pwd
import re
import shlex
import time

CLK_TCK = os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 100
PAGE = os.sysconf("SC_PAGE_SIZE") if hasattr(os, "sysconf") else 4096

INTERPRETERS = re.compile(r"^(python[0-9.]*|sh|bash|dash|zsh|perl|ruby|node|nodejs|gjs|java|env)$")
# Programs that take a sub-command which names the app (portals files, flatpak run X).
SUBCOMMAND_LAUNCHERS = {"portals"}
SECTION_APPS, SECTION_WINDOWS, SECTION_BACKGROUND, SECTION_SYSTEM = range(4)
SECTION_NAMES = {SECTION_APPS: "Apps", SECTION_WINDOWS: "Windows programs",
                 SECTION_BACKGROUND: "Background processes", SECTION_SYSTEM: "System processes"}
STATUS = {"T": "Suspended", "t": "Stopped (traced)", "Z": "Zombie", "D": "Waiting for disk",
          "X": "Dead"}


def _read(path, mode="r"):
    try:
        with open(path, mode) as f:
            return f.read()
    except (OSError, UnicodeDecodeError):
        return None


# ---------------------------------------------------------------- parsing ---

def parse_stat(text):
    """Fields of /proc/<pid>/stat we use (comm may contain spaces and ')')."""
    lp, rp = text.index("("), text.rindex(")")
    comm = text[lp + 1:rp]
    f = text[rp + 2:].split()
    # f[0] is field 3 (state); field n is f[n-3]
    return {"comm": comm, "state": f[0], "ppid": int(f[1]), "utime": int(f[11]),
            "stime": int(f[12]), "nice": int(f[16]), "threads": int(f[17]),
            "starttime": int(f[19]), "rss_pages": int(f[21])}


def parse_cpu_line(line):
    """'cpu  1 2 3 ...' -> (total jiffies, idle jiffies). Guest time is already
    included in user/nice, so it is not added twice."""
    vals = [int(x) for x in line.split()[1:]]
    vals += [0] * (10 - len(vals))
    total = sum(vals[:8])
    idle = vals[3] + vals[4]
    return total, idle


def read_proc_stat(proc="/proc"):
    """{'cpu': (total, idle), 'cpus': [(total, idle), ...], 'ctxt':..., 'procs_running':...}"""
    out = {"cpu": (0, 0), "cpus": []}
    text = _read(os.path.join(proc, "stat")) or ""
    for line in text.splitlines():
        if line.startswith("cpu "):
            out["cpu"] = parse_cpu_line(line)
        elif re.match(r"cpu\d+ ", line):
            out["cpus"].append(parse_cpu_line(line))
        elif line.startswith("btime "):
            out["btime"] = int(line.split()[1])
    return out


def parse_io(text):
    d = {}
    for line in (text or "").splitlines():
        k, _, v = line.partition(":")
        if v.strip().isdigit():
            d[k.strip()] = int(v)
    return d


def parse_environ(raw):
    env = {}
    for item in raw.split(b"\0"):
        k, sep, v = item.partition(b"=")
        if sep:
            env[k.decode(errors="replace")] = v.decode(errors="replace")
    return env


# ------------------------------------------------------------ app matching ---

def _strip_exec(tokens):
    """Drop env assignments / `env` / interpreters / their options from argv-like tokens."""
    i = 0
    while i < len(tokens):
        t = tokens[i]
        base = os.path.basename(t)
        if "=" in t and not t.startswith("-") and "/" not in t.split("=", 1)[0]:
            i += 1
        elif INTERPRETERS.match(base) and i + 1 < len(tokens):
            i += 1
            while i < len(tokens) and tokens[i].startswith("-"):
                # python3 -m module: the module names the program
                if tokens[i] == "-m" and i + 1 < len(tokens):
                    i += 1
                    break
                i += 1
        else:
            break
    return tokens[i:]


def app_key(tokens):
    """Key used to match a process (argv) to a .desktop Exec line."""
    tokens = [t for t in _strip_exec(list(tokens)) if t]
    if not tokens:
        return ""
    base = os.path.basename(tokens[0]).lower()
    if base in SUBCOMMAND_LAUNCHERS and len(tokens) > 1 and not tokens[1].startswith("-"):
        return f"{base} {tokens[1].lower()}"
    if base == "flatpak" and "run" in tokens:
        rest = [t for t in tokens[tokens.index("run") + 1:] if not t.startswith("-")]
        if rest:
            return rest[0].lower()
    return base


def desktop_dirs():
    home = os.environ.get("XDG_DATA_HOME", os.path.expanduser("~/.local/share"))
    dirs = [home] + (os.environ.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share").split(":")
    return [os.path.join(d, "applications") for d in dirs if d]


def read_desktop(path):
    cp = configparser.RawConfigParser(interpolation=None, strict=False)
    cp.optionxform = str
    try:
        cp.read(path, encoding="utf-8")
    except (configparser.Error, OSError, UnicodeDecodeError):
        return {}
    if not cp.has_section("Desktop Entry"):
        return {}
    return dict(cp.items("Desktop Entry"))


def desktop_index(dirs=None):
    """{key: {'name', 'icon', 'desktop'}} for visible applications.
    Keys: Exec program (see app_key), TryExec basename, StartupWMClass."""
    index = {}
    seen = set()
    for d in dirs or desktop_dirs():
        for path in sorted(glob.glob(os.path.join(d, "**", "*.desktop"), recursive=True)):
            did = os.path.relpath(path, d).replace("/", "-")
            if did in seen:
                continue
            seen.add(did)
            e = read_desktop(path)
            if not e or e.get("Type", "Application") != "Application":
                continue
            if e.get("NoDisplay", "").lower() == "true" or e.get("Hidden", "").lower() == "true":
                continue
            info = {"name": e.get("Name", did[:-8]), "icon": e.get("Icon", ""), "desktop": did}
            keys = []
            try:
                exec_tokens = [t for t in shlex.split(e.get("Exec", "")) if not re.match(r"^%[a-zA-Z]$", t)]
            except ValueError:
                exec_tokens = []
            if exec_tokens:
                keys.append(app_key(exec_tokens))
            if e.get("TryExec"):
                keys.append(os.path.basename(e["TryExec"]).lower())
            if e.get("StartupWMClass"):
                keys.append(e["StartupWMClass"].lower())
            for k in keys:
                if k and k not in index and k not in ("sh", "bash", "env", "python3"):
                    index[k] = info
    return index


def capsule_titles(capsules):
    """{capsule path (normalised): {'name', 'title', 'icon', 'capsule'}}"""
    out = {}
    for c in capsules or []:
        apps = [a for a in c.get("apps") or [] if a.get("title")]
        title = apps[0]["title"] if apps else c.get("name", "")
        out[os.path.normpath(c["path"])] = {"title": title, "capsule": c.get("name", ""),
                                            "icon": apps[0].get("icon", "") if apps else ""}
    return out


# ---------------------------------------------------------------- sampler ---

class ProcSampler:
    """Call sample() once per refresh (from one worker thread at a time)."""

    def __init__(self, proc="/proc", my_uid=None, clock=time.monotonic):
        self.proc = proc
        self.my_uid = os.getuid() if my_uid is None else my_uid
        self.clock = clock
        self._prev = {}          # (pid, start) -> (cpu ticks, io bytes)
        self._prev_total = None
        self._prev_t = None
        self._static = {}        # (pid, start) -> dict
        self._users = {}

    def _user(self, uid):
        if uid not in self._users:
            try:
                self._users[uid] = pwd.getpwuid(uid).pw_name
            except KeyError:
                self._users[uid] = str(uid)
        return self._users[uid]

    def _static_info(self, pid, st):
        base = os.path.join(self.proc, str(pid))
        info = {"uid": -1, "cmdline": [], "exe": "", "wineprefix": "", "gui": False,
                "kernel": False}
        status = _read(os.path.join(base, "status")) or ""
        m = re.search(r"^Uid:\s+(\d+)", status, re.M)
        if m:
            info["uid"] = int(m.group(1))
        raw = _read(os.path.join(base, "cmdline"), "rb") or b""
        info["cmdline"] = [a.decode(errors="replace") for a in raw.rstrip(b"\0").split(b"\0")] if raw else []
        info["kernel"] = not raw and (st["ppid"] == 2 or pid == 2)
        try:
            info["exe"] = os.readlink(os.path.join(base, "exe"))
        except OSError:
            pass
        env_raw = _read(os.path.join(base, "environ"), "rb")
        if env_raw:
            env = parse_environ(env_raw)
            info["wineprefix"] = env.get("WINEPREFIX", "")
            info["gui"] = bool(env.get("WAYLAND_DISPLAY") or env.get("DISPLAY"))
        return info

    def sample(self):
        now = self.clock()
        stat = read_proc_stat(self.proc)
        total = stat["cpu"][0]
        dt_total = (total - self._prev_total) if self._prev_total is not None else 0
        dt = (now - self._prev_t) if self._prev_t is not None else 0
        procs = []
        new_prev, new_static = {}, {}
        try:
            names = os.listdir(self.proc)
        except OSError:
            names = []
        for name in names:
            if not name.isdigit():
                continue
            pid = int(name)
            base = os.path.join(self.proc, name)
            text = _read(os.path.join(base, "stat"))
            if not text:
                continue
            try:
                st = parse_stat(text)
            except (ValueError, IndexError):
                continue
            key = (pid, st["starttime"])
            info = self._static.get(key) or self._static_info(pid, st)
            new_static[key] = info
            ticks = st["utime"] + st["stime"]
            statm = (_read(os.path.join(base, "statm")) or "").split()
            if len(statm) >= 3:
                rss = int(statm[1]) * PAGE
                mem = max(0, int(statm[1]) - int(statm[2])) * PAGE
            else:
                rss = mem = st["rss_pages"] * PAGE
            io = parse_io(_read(os.path.join(base, "io")))
            io_bytes = (io.get("read_bytes", 0) + io.get("write_bytes", 0)) if io else None
            prev = self._prev.get(key)
            cpu = 0.0
            disk = None
            if prev is not None:
                if dt_total > 0:
                    cpu = max(0.0, (ticks - prev[0]) * 100.0 / dt_total)
                if io_bytes is not None and prev[1] is not None and dt > 0:
                    disk = max(0.0, (io_bytes - prev[1]) / dt)
            elif io_bytes is not None:
                disk = 0.0
            new_prev[key] = (ticks, io_bytes)
            cmd = info["cmdline"]
            procs.append({
                "pid": pid, "ppid": st["ppid"], "name": st["comm"], "state": st["state"],
                "status": STATUS.get(st["state"], ""), "threads": st["threads"],
                "nice": st["nice"], "cpu": cpu, "cpu_time": ticks / CLK_TCK, "mem": mem, "rss": rss,
                "disk": disk, "uid": info["uid"], "user": self._user(info["uid"]),
                "cmdline": cmd, "exe": info["exe"], "wineprefix": info["wineprefix"],
                "gui": info["gui"], "kernel": info["kernel"],
            })
        self._prev, self._static = new_prev, new_static
        self._prev_total, self._prev_t = total, now
        return procs


# --------------------------------------------------------------- grouping ---

def display_name(p):
    """Friendly process name: Windows .exe name for Wine processes, else comm."""
    cmd = p.get("cmdline") or []
    if p.get("wineprefix") and cmd:
        m = re.search(r"([^\\/]+\.exe)\b", cmd[0], re.I)
        if m:
            return m.group(1)
    if cmd and p["name"] and len(p["name"]) == 15:   # comm is cut at 15 chars
        base = os.path.basename(cmd[0])
        if base.startswith(p["name"]):
            return base
    return p["name"] or (os.path.basename(cmd[0]) if cmd else str(p["pid"]))


def _capsule_for(prefix, caps):
    if not prefix:
        return None
    prefix = os.path.normpath(prefix)
    return caps.get(prefix)


def group_processes(procs, capsules=None, index=None, my_uid=None):
    """Turn a flat process list into Task Manager groups.

    Returns a list of groups: {'key', 'section', 'name', 'icon', 'capsule',
    'procs': [...], 'cpu', 'mem', 'disk'}. Windows programs (WINEPREFIX inside
    a capsule, or any WINEPREFIX) are one group per prefix; Linux apps are
    processes matched to a .desktop entry plus their descendants; the rest are
    one group per process (background for this user, system for others).
    Kernel threads are left out."""
    my_uid = os.getuid() if my_uid is None else my_uid
    caps = capsule_titles(capsules)
    index = index or {}
    by_pid = {p["pid"]: p for p in procs}
    own = {}

    for p in procs:
        if p.get("kernel"):
            continue
        if p.get("wineprefix"):
            c = _capsule_for(p["wineprefix"], caps)
            if c:
                own[p["pid"]] = ("win:" + c["capsule"], SECTION_WINDOWS, c["title"], c["icon"], c["capsule"])
            else:
                pre = os.path.normpath(p["wineprefix"])
                own[p["pid"]] = ("wine:" + pre, SECTION_WINDOWS,
                                 f"Wine ({os.path.basename(pre) or pre})", "wine", "")
            continue
        if p["uid"] != my_uid or not p.get("gui"):
            continue
        keys = [app_key(p["cmdline"])] if p.get("cmdline") else []
        if p.get("exe"):
            keys.append(os.path.basename(p["exe"]).lower().replace(" (deleted)", ""))
        keys.append((p["name"] or "").lower())
        for k in keys:
            info = index.get(k)
            if info:
                own[p["pid"]] = ("app:" + info["desktop"], SECTION_APPS, info["name"], info["icon"], "")
                break

    def owner(p):
        seen = 0
        q = p
        while q is not None and seen < 64:
            if q["pid"] in own:
                return own[q["pid"]]
            q = by_pid.get(q["ppid"])
            if q is not None and q["uid"] != p["uid"]:
                break
            seen += 1
        return None

    groups = {}
    for p in procs:
        if p.get("kernel"):
            continue
        o = own.get(p["pid"]) or (owner(p) if p["uid"] == my_uid else None)
        if o:
            key, section, name, icon, capsule = o
        else:
            key = f"pid:{p['pid']}"
            section = SECTION_BACKGROUND if p["uid"] == my_uid else SECTION_SYSTEM
            name, icon, capsule = display_name(p), "", ""
        g = groups.get(key)
        if g is None:
            g = groups[key] = {"key": key, "section": section, "name": name, "icon": icon,
                               "capsule": capsule, "procs": []}
        g["procs"].append(p)
    out = []
    for g in groups.values():
        g["procs"].sort(key=lambda p: p["pid"])
        g["cpu"] = sum(p["cpu"] for p in g["procs"])
        g["mem"] = sum(p["mem"] for p in g["procs"])
        disks = [p["disk"] for p in g["procs"] if p["disk"] is not None]
        g["disk"] = sum(disks) if disks else None
        g["pids"] = [p["pid"] for p in g["procs"]]
        g["status"] = "Suspended" if all(p["state"] == "T" for p in g["procs"]) else ""
        out.append(g)
    return out


def descendants(procs, pid):
    """pid and every process below it (for End process tree)."""
    children = {}
    for p in procs:
        children.setdefault(p["ppid"], []).append(p["pid"])
    out, todo = [], [pid]
    while todo:
        x = todo.pop()
        if x in out:
            continue
        out.append(x)
        todo.extend(children.get(x, []))
    return out


def windows_path_to_linux(path, prefix):
    """'C:\\Program Files\\App\\app.exe' inside prefix -> Linux path."""
    m = re.match(r"^([A-Za-z]):[\\/](.*)$", path or "")
    if not m:
        return path if path and path.startswith("/") else ""
    drive, rest = m.group(1).lower(), m.group(2).replace("\\", "/")
    if drive == "z":
        return "/" + rest
    return os.path.join(prefix, f"drive_{drive}", rest)


def process_location(p):
    """The program file of a process (for Open file location), or ''."""
    cmd = p.get("cmdline") or []
    if p.get("wineprefix") and cmd:
        lp = windows_path_to_linux(cmd[0], p["wineprefix"])
        if lp:
            return lp
    exe = (p.get("exe") or "").replace(" (deleted)", "")
    if exe:
        base = os.path.basename(exe)
        if INTERPRETERS.match(base):
            rest = _strip_exec(cmd)
            if rest and rest[0].startswith("/"):
                return rest[0]
        return exe
    return cmd[0] if cmd and cmd[0].startswith("/") else ""
