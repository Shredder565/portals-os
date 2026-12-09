"""System-wide performance counters for Task Manager (no Qt here).

SystemSampler.sample() returns one dict per tick with CPU (overall and per
logical processor), memory, disks (/proc/diskstats), network interfaces
(/proc/net/dev) and GPUs (best effort from /sys/class/drm). Rates are computed
from the previous call, so the first sample reports zeros.
"""
import glob
import os
import re
import time

from .procs import _read, read_proc_stat

SECTOR = 512
VIRTUAL_DISKS = re.compile(r"^(loop|ram|zram|dm-|md|sr|fd|nbd)")


def parse_meminfo(text):
    out = {}
    for line in (text or "").splitlines():
        k, _, v = line.partition(":")
        parts = v.split()
        if parts and parts[0].isdigit():
            n = int(parts[0])
            out[k.strip()] = n * 1024 if len(parts) > 1 and parts[1] == "kB" else n
    return out


def memory_info(meminfo):
    m = meminfo
    total = m.get("MemTotal", 0)
    avail = m.get("MemAvailable", m.get("MemFree", 0))
    cached = m.get("Cached", 0) + m.get("Buffers", 0) + m.get("SReclaimable", 0)
    return {
        "total": total, "available": avail, "used": max(0, total - avail),
        "free": m.get("MemFree", 0), "cached": cached,
        "committed": m.get("Committed_AS", 0), "commit_limit": m.get("CommitLimit", 0),
        "swap_total": m.get("SwapTotal", 0), "swap_used": max(0, m.get("SwapTotal", 0) - m.get("SwapFree", 0)),
        "shmem": m.get("Shmem", 0),
    }


def parse_diskstats(text):
    """{name: (sectors read, sectors written, io ms)}"""
    out = {}
    for line in (text or "").splitlines():
        f = line.split()
        if len(f) < 14:
            continue
        try:
            out[f[2]] = (int(f[5]), int(f[9]), int(f[12]))
        except ValueError:
            continue
    return out


def parse_net_dev(text):
    """{iface: (rx bytes, tx bytes)}"""
    out = {}
    for line in (text or "").splitlines()[2:]:
        name, _, rest = line.partition(":")
        f = rest.split()
        if len(f) >= 9:
            out[name.strip()] = (int(f[0]), int(f[8]))
    return out


def zram_info(sys_root="/sys"):
    """[{name, orig, compr, disksize}] from /sys/block/zram*/mm_stat."""
    out = []
    for d in sorted(glob.glob(os.path.join(sys_root, "block", "zram*"))):
        mm = (_read(os.path.join(d, "mm_stat")) or "").split()
        size = (_read(os.path.join(d, "disksize")) or "0").strip()
        if len(mm) >= 2 and size.isdigit() and int(size) > 0:
            out.append({"name": os.path.basename(d), "orig": int(mm[0]), "compr": int(mm[1]),
                        "disksize": int(size) if size.isdigit() else 0})
    return out


def cpu_info(proc="/proc", sys_root="/sys"):
    text = _read(os.path.join(proc, "cpuinfo")) or ""
    model = ""
    m = re.search(r"^(model name|Model|Hardware)\s*:\s*(.+)$", text, re.M)
    if m:
        model = m.group(2).strip()
    cores = set()
    phys = None
    for block in text.split("\n\n"):
        pid = re.search(r"^physical id\s*:\s*(\d+)", block, re.M)
        cid = re.search(r"^core id\s*:\s*(\d+)", block, re.M)
        if cid:
            cores.add((pid.group(1) if pid else "0", cid.group(1)))
        if pid:
            phys = (phys or set()) | {pid.group(1)}
    maxf = _read(os.path.join(sys_root, "devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq"))
    base = int(maxf) / 1e6 if maxf and maxf.strip().isdigit() else None
    return {"model": model, "cores": len(cores) or None, "sockets": len(phys) if phys else 1,
            "base_ghz": base}


def cpu_speed_ghz(proc="/proc", sys_root="/sys"):
    vals = []
    for path in glob.glob(os.path.join(sys_root, "devices/system/cpu/cpu[0-9]*/cpufreq/scaling_cur_freq")):
        v = (_read(path) or "").strip()
        if v.isdigit():
            vals.append(int(v) / 1e6)
    if not vals:
        for m in re.finditer(r"^cpu MHz\s*:\s*([\d.]+)", _read(os.path.join(proc, "cpuinfo")) or "", re.M):
            vals.append(float(m.group(1)) / 1000)
    return sum(vals) / len(vals) if vals else None


def disk_info(name, sys_root="/sys"):
    base = os.path.join(sys_root, "block", name)
    model = (_read(os.path.join(base, "device", "model")) or "").strip()
    size = (_read(os.path.join(base, "size")) or "0").strip()
    rot = (_read(os.path.join(base, "queue", "rotational")) or "").strip()
    kind = "HDD" if rot == "1" else ("SSD" if rot == "0" else "")
    if name.startswith("nvme"):
        kind = "SSD (NVMe)"
    elif name.startswith("mmcblk"):
        kind = "SD/eMMC"
    elif name.startswith("vd"):
        kind = "Virtual disk"
    return {"model": model, "size": int(size) * SECTOR if size.isdigit() else 0, "type": kind}


def physical_disks(names, sys_root="/sys"):
    """Whole disks only (partitions and virtual devices left out)."""
    out = []
    for n in names:
        if VIRTUAL_DISKS.match(n):
            continue
        if os.path.isdir(os.path.join(sys_root, "block")):
            if not os.path.exists(os.path.join(sys_root, "block", n)):
                continue   # a partition
        elif re.search(r"\d+$", n) and not n.startswith(("nvme", "mmcblk")) or re.search(r"p\d+$", n):
            continue
        out.append(n)
    return out


def net_kind(iface, sys_root="/sys"):
    base = os.path.join(sys_root, "class", "net", iface)
    if os.path.exists(os.path.join(base, "wireless")) or iface.startswith("wl"):
        return "Wi-Fi"
    if iface.startswith("ww"):
        return "Mobile broadband"
    return "Ethernet"


def net_interfaces(names, sys_root="/sys"):
    """Physical interfaces; if there are none (VMs, containers), every non-loopback one."""
    names = [n for n in names if n != "lo"]
    phys = [n for n in names if os.path.exists(os.path.join(sys_root, "class", "net", n, "device"))]
    return phys or [n for n in names if not n.startswith(("veth", "docker", "br-", "virbr"))]


def gpu_cards(sys_root="/sys"):
    """[{card, vendor, busy%, vram_used, vram_total, freq_mhz, max_mhz}] - only cards
    that report something useful."""
    out = []
    for d in sorted(glob.glob(os.path.join(sys_root, "class", "drm", "card[0-9]"))
                    + glob.glob(os.path.join(sys_root, "class", "drm", "card[0-9][0-9]"))):
        dev = os.path.join(d, "device")
        vendor = (_read(os.path.join(dev, "vendor")) or "").strip()
        busy = (_read(os.path.join(dev, "gpu_busy_percent")) or "").strip()
        g = {"card": os.path.basename(d), "vendor": {"0x1002": "AMD", "0x8086": "Intel",
                                                     "0x10de": "NVIDIA"}.get(vendor, vendor)}
        if busy.isdigit():
            g["busy"] = float(busy)
            for k, f in (("vram_used", "mem_info_vram_used"), ("vram_total", "mem_info_vram_total")):
                v = (_read(os.path.join(dev, f)) or "").strip()
                if v.isdigit():
                    g[k] = int(v)
        else:
            cur = (_read(os.path.join(d, "gt_act_freq_mhz")) or _read(os.path.join(d, "gt_cur_freq_mhz")) or "").strip()
            mx = (_read(os.path.join(d, "gt_max_freq_mhz")) or "").strip()
            if cur.isdigit() and mx.isdigit() and int(mx) > 0:
                g["freq_mhz"], g["max_mhz"] = int(cur), int(mx)
                g["busy"] = min(100.0, int(cur) * 100.0 / int(mx))
            else:
                continue
        out.append(g)
    return out


class SystemSampler:
    def __init__(self, proc="/proc", sys_root="/sys", clock=time.monotonic):
        self.proc, self.sys = proc, sys_root
        self.clock = clock
        self._prev = None
        self._cpuinfo = None

    def sample(self, procs=None):
        now = self.clock()
        stat = read_proc_stat(self.proc)
        disks = parse_diskstats(_read(os.path.join(self.proc, "diskstats")))
        nets = parse_net_dev(_read(os.path.join(self.proc, "net", "dev")))
        prev = self._prev
        dt = (now - prev["t"]) if prev else 0

        def pct(cur, old):
            dtot, didle = cur[0] - old[0], cur[1] - old[1]
            return max(0.0, min(100.0, 100.0 * (dtot - didle) / dtot)) if dtot > 0 else 0.0

        out = {"t": now}
        out["cpu"] = pct(stat["cpu"], prev["stat"]["cpu"]) if prev else 0.0
        out["cpus"] = [pct(c, prev["stat"]["cpus"][i]) if prev and i < len(prev["stat"]["cpus"]) else 0.0
                       for i, c in enumerate(stat["cpus"])]
        if self._cpuinfo is None:
            self._cpuinfo = cpu_info(self.proc, self.sys)
        out["cpuinfo"] = dict(self._cpuinfo, logical=len(stat["cpus"]))
        out["speed_ghz"] = cpu_speed_ghz(self.proc, self.sys)
        up = (_read(os.path.join(self.proc, "uptime")) or "0").split()
        out["uptime"] = float(up[0]) if up else 0.0
        out["memory"] = memory_info(parse_meminfo(_read(os.path.join(self.proc, "meminfo"))))
        out["zram"] = zram_info(self.sys)
        dl = []
        for n in physical_disks(sorted(disks), self.sys):
            r, w, io = disks[n]
            d = {"name": n, "read": 0.0, "write": 0.0, "active": 0.0}
            if prev and n in prev["disks"] and dt > 0:
                pr, pw, pio = prev["disks"][n]
                d["read"] = max(0, r - pr) * SECTOR / dt
                d["write"] = max(0, w - pw) * SECTOR / dt
                d["active"] = max(0.0, min(100.0, (io - pio) / (dt * 1000.0) * 100.0))
            d.update(disk_info(n, self.sys))
            dl.append(d)
        out["disks"] = dl
        nl = []
        for n in net_interfaces(sorted(nets), self.sys):
            rx, tx = nets[n]
            d = {"name": n, "kind": net_kind(n, self.sys), "recv": 0.0, "send": 0.0}
            if prev and n in prev["nets"] and dt > 0:
                d["recv"] = max(0, rx - prev["nets"][n][0]) / dt
                d["send"] = max(0, tx - prev["nets"][n][1]) / dt
            nl.append(d)
        out["nets"] = nl
        out["gpus"] = gpu_cards(self.sys)
        if procs is not None:
            out["processes"] = len([p for p in procs if not p.get("kernel")])
            out["threads"] = sum(p["threads"] for p in procs)
        self._prev = {"t": now, "stat": stat, "disks": disks, "nets": nets}
        return out
