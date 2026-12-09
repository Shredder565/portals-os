"""A fake /proc and /sys tree for the Task Manager tests."""
import json
import os


class FakeProc:
    def __init__(self, root):
        self.root = root
        self.proc = os.path.join(root, "proc")
        self.sys = os.path.join(root, "sys")
        os.makedirs(self.proc, exist_ok=True)
        os.makedirs(os.path.join(self.sys, "block"), exist_ok=True)
        self.procs = {}
        self.ios = {}
        self.cpus = [[0] * 8, [0] * 8]
        self.write_cpu()
        self.write_file("meminfo", "MemTotal: 16303480 kB\nMemFree: 6100000 kB\n"
                        "MemAvailable: 9800000 kB\nBuffers: 210000 kB\nCached: 3900000 kB\n"
                        "SwapTotal: 8151740 kB\nSwapFree: 7900000 kB\nShmem: 400000 kB\n"
                        "SReclaimable: 300000 kB\nCommitted_AS: 11200000 kB\nCommitLimit: 16303480 kB\n")
        self.write_file("uptime", "12345.67 20000.00\n")
        self.write_file("cpuinfo", "processor\t: 0\nmodel name\t: Fake CPU 8000 @ 3.20GHz\n"
                        "physical id\t: 0\ncore id\t: 0\ncpu MHz\t\t: 3200.000\n\n"
                        "processor\t: 1\nmodel name\t: Fake CPU 8000 @ 3.20GHz\n"
                        "physical id\t: 0\ncore id\t: 1\ncpu MHz\t\t: 2800.000\n")
        self.disks = {}
        self.nets = {}
        os.makedirs(os.path.join(self.proc, "net"), exist_ok=True)
        self.write_disks()
        self.write_nets()

    def write_file(self, rel, text):
        path = os.path.join(self.proc, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)

    # -- cpu --
    def add_cpu_time(self, busy_per_cpu, idle_per_cpu):
        for c, b, i in zip(self.cpus, busy_per_cpu, idle_per_cpu):
            c[0] += b
            c[3] += i
        self.write_cpu()

    def write_cpu(self):
        tot = [sum(c[i] for c in self.cpus) for i in range(8)]
        lines = ["cpu  " + " ".join(map(str, tot)) + " 0 0"]
        for n, c in enumerate(self.cpus):
            lines.append(f"cpu{n} " + " ".join(map(str, c)) + " 0 0")
        lines.append("btime 1700000000")
        self.write_file("stat", "\n".join(lines) + "\n")

    # -- processes --
    def add(self, pid, comm, ppid=1, uid=1000, cmdline=(), env=None, utime=0, stime=0,
            rss=10000, shared=2000, state="S", threads=1, io=None, exe=None, nice=0):
        d = os.path.join(self.proc, str(pid))
        os.makedirs(d, exist_ok=True)
        self.procs[pid] = dict(comm=comm, ppid=ppid, uid=uid, utime=utime, stime=stime, rss=rss,
                               state=state, threads=threads, nice=nice)
        with open(os.path.join(d, "cmdline"), "wb") as f:
            f.write(b"".join(a.encode() + b"\0" for a in cmdline))
        if env is not None:
            with open(os.path.join(d, "environ"), "wb") as f:
                f.write(b"".join(f"{k}={v}".encode() + b"\0" for k, v in env.items()))
        with open(os.path.join(d, "status"), "w") as f:
            f.write(f"Name:\t{comm}\nUid:\t{uid}\t{uid}\t{uid}\t{uid}\n")
        with open(os.path.join(d, "statm"), "w") as f:
            f.write(f"{rss * 3} {rss} {shared} 1 0 {rss} 0\n")
        if exe:
            os.symlink(exe, os.path.join(d, "exe"))
        self.set_io(pid, io)
        self._stat(pid)

    def _stat(self, pid):
        p = self.procs[pid]
        f = [p["state"], p["ppid"], pid, pid, 0, -1, 0, 0, 0, 0, 0, p["utime"], p["stime"], 0, 0,
             20, p["nice"], p["threads"], 0, pid * 10, 1000000, p["rss"]] + [0] * 30
        with open(os.path.join(self.proc, str(pid), "stat"), "w") as fh:
            fh.write(f"{pid} ({p['comm']}) " + " ".join(map(str, f)) + "\n")

    def add_ticks(self, pid, utime):
        self.procs[pid]["utime"] += utime
        self._stat(pid)

    def set_io(self, pid, io):
        self.ios[pid] = io
        path = os.path.join(self.proc, str(pid), "io")
        if io is None:
            if os.path.exists(path):
                os.remove(path)
            return
        with open(path, "w") as f:
            f.write(f"rchar: 0\nwchar: 0\nsyscr: 0\nsyscw: 0\nread_bytes: {io[0]}\n"
                    f"write_bytes: {io[1]}\ncancelled_write_bytes: 0\n")

    # -- disks / network --
    def add_disk(self, name, sectors_read=0, sectors_written=0, io_ms=0, whole=True, model="",
                 rotational="0", size_sectors=1000215216):
        self.disks[name] = [sectors_read, sectors_written, io_ms]
        if whole:
            b = os.path.join(self.sys, "block", name)
            os.makedirs(os.path.join(b, "device"), exist_ok=True)
            os.makedirs(os.path.join(b, "queue"), exist_ok=True)
            for rel, v in (("device/model", model), ("queue/rotational", rotational),
                           ("size", str(size_sectors))):
                with open(os.path.join(b, rel), "w") as f:
                    f.write(v + "\n")
        self.write_disks()

    def write_disks(self):
        lines = []
        for i, (n, (r, w, io)) in enumerate(self.disks.items()):
            lines.append(f" 259 {i} {n} 10 0 {r} 5 20 0 {w} 7 0 {io} {io} 0 0 0 0 0 0")
        self.write_file("diskstats", "\n".join(lines) + "\n")

    def add_net(self, name, rx=0, tx=0, physical=True, wireless=False):
        self.nets[name] = [rx, tx]
        b = os.path.join(self.sys, "class", "net", name)
        os.makedirs(b, exist_ok=True)
        if physical:
            os.makedirs(os.path.join(b, "device"), exist_ok=True)
        if wireless:
            os.makedirs(os.path.join(b, "wireless"), exist_ok=True)
        self.write_nets()

    def write_nets(self):
        lines = ["Inter-|   Receive", " face |bytes    packets"]
        for n, (rx, tx) in self.nets.items():
            lines.append(f"{n:>6}: {rx} 10 0 0 0 0 0 0 {tx} 10 0 0 0 0 0 0")
        self.write_file("net/dev", "\n".join(lines) + "\n")


class Clock:
    def __init__(self, t=100.0):
        self.t = t

    def __call__(self):
        return self.t


def make_capsule(root, name, title, apps=True):
    path = os.path.join(root, name)
    os.makedirs(os.path.join(path, "drive_c"), exist_ok=True)
    meta = {"bundle": "wine-10.0", "created": "2026-11-01T10:00:00Z",
            "apps": [{"title": title, "target": "", "entry": "", "icon": ""}] if apps else []}
    with open(os.path.join(path, "capsule.json"), "w") as f:
        json.dump(meta, f)
    return {"name": name, "path": path, "bundle": "wine-10.0", "created": meta["created"],
            "installer": "", "apps": meta["apps"], "size_bytes": None}


def write_desktop(d, fname, **keys):
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, fname), "w") as f:
        f.write("[Desktop Entry]\n")
        for k, v in keys.items():
            f.write(f"{k}={v}\n")


def populate(fp, caps_root, uid=1000):
    """A desktop-like process tree. Returns (capsules, desktop dir)."""
    gui = {"WAYLAND_DISPLAY": "wayland-0", "XDG_SESSION_TYPE": "wayland"}
    npp = make_capsule(caps_root, "notepadpp", "Notepad++")
    seven = make_capsule(caps_root, "7zip", "7-Zip File Manager")
    fp.add(1, "systemd", 0, 0, ["/sbin/init"], exe="/usr/lib/systemd/systemd", rss=3000)
    fp.add(2, "kthreadd", 0, 0, [])
    fp.add(3, "kworker/0:1", 2, 0, [])
    fp.add(400, "NetworkManager", 1, 0, ["/usr/sbin/NetworkManager", "--no-daemon"], rss=5000)
    fp.add(410, "sddm", 1, 0, ["/usr/bin/sddm"], rss=4000)
    fp.add(900, "systemd", 1, uid, ["/usr/lib/systemd/systemd", "--user"], env={}, rss=3000)
    fp.add(950, "kwin_wayland", 900, uid, ["/usr/bin/kwin_wayland", "--xwayland"], env=gui,
           rss=60000, io=(0, 0))
    fp.add(960, "plasmashell", 900, uid, ["/usr/bin/plasmashell", "--no-respawn"], env=gui,
           rss=90000, io=(0, 0), threads=24)
    fp.add(1000, "firefox-esr", 900, uid, ["/usr/lib/firefox-esr/firefox-esr"], env=gui,
           exe="/usr/lib/firefox-esr/firefox-esr", rss=120000, io=(5000, 1000), threads=80)
    fp.add(1010, "Isolated Web Co", 1000, uid,
           ["/usr/lib/firefox-esr/firefox-esr", "-contentproc", "-childID", "1"], env=gui,
           exe="/usr/lib/firefox-esr/firefox-esr", rss=70000, io=(0, 0), threads=30)
    fp.add(1011, "Isolated Web Co", 1000, uid,
           ["/usr/lib/firefox-esr/firefox-esr", "-contentproc", "-childID", "2"], env=gui,
           exe="/usr/lib/firefox-esr/firefox-esr", rss=50000, io=(0, 0), threads=25)
    fp.add(1100, "python3", 900, uid, ["/usr/bin/python3", "/usr/bin/portals", "files"], env=gui,
           exe="/usr/bin/python3.13", rss=40000, io=(0, 0), threads=6)
    fp.add(1200, "konsole", 900, uid, ["/usr/bin/konsole"], env=gui, exe="/usr/bin/konsole",
           rss=30000, io=(0, 0), threads=5)
    fp.add(1201, "bash", 1200, uid, ["/bin/bash"], env=gui, exe="/usr/bin/bash", rss=1500, io=(0, 0))
    wenv = dict(gui, WINEPREFIX=npp["path"])
    fp.add(1300, "wineserver", 900, uid, ["/usr/lib/portals/runtimes/wine-10.0/bin/wineserver"],
           env=wenv, rss=4000, io=(0, 0))
    fp.add(1301, "notepad++.exe", 900, uid, ["C:\\Program Files\\Notepad++\\notepad++.exe"], env=wenv,
           rss=45000, io=(0, 0), threads=9)
    fp.add(1302, "explorer.exe", 900, uid, ["C:\\windows\\system32\\explorer.exe", "/desktop"],
           env=wenv, rss=12000, io=(0, 0))
    senv = dict(gui, WINEPREFIX=seven["path"] + "/")
    fp.add(1400, "7zFM.exe", 900, uid, ["C:\\Program Files\\7-Zip\\7zFM.exe"], env=senv,
           rss=15000, io=(0, 0))
    fp.add(1500, "pipewire", 900, uid, ["/usr/bin/pipewire"], env={}, rss=6000, io=(0, 0))
    fp.add(1501, "baloo_file", 900, uid, ["/usr/libexec/kf6/baloo_file"], env=gui, rss=9000,
           io=(0, 0), nice=19)
    apps = os.path.join(os.path.dirname(caps_root), "applications")
    write_desktop(apps, "firefox-esr.desktop", Type="Application", Name="Firefox ESR",
                  Exec="/usr/lib/firefox-esr/firefox-esr %u", Icon="firefox-esr")
    write_desktop(apps, "portals-files.desktop", Type="Application", Name="Files",
                  Exec="portals files %U", Icon="system-file-manager")
    write_desktop(apps, "org.kde.konsole.desktop", Type="Application", Name="Konsole",
                  Exec="konsole", Icon="utilities-terminal")
    write_desktop(apps, "org.kde.plasmashell.desktop", Type="Application", Name="Plasma",
                  Exec="plasmashell", NoDisplay="true")
    return [npp, seven], apps


def tick(fp, clock, seconds=1.0):
    """Advance time and give the processes some CPU / disk activity."""
    clock.t += seconds
    hz = 100
    fp.add_cpu_time([int(40 * seconds), int(25 * seconds)],
                    [int((hz - 40) * seconds), int((hz - 25) * seconds)])
    for pid, t in ((1000, 12), (1010, 9), (1011, 3), (1301, 6), (960, 4), (950, 3), (1100, 2)):
        fp.add_ticks(pid, int(t * seconds))
    r, w = fp.ios.get(1000, (0, 0))
    fp.set_io(1000, (r + int(3_000_000 * seconds), w + int(800_000 * seconds)))
