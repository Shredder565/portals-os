"""One refresh of everything Task Manager shows, made in a worker thread."""
import os
import time

from . import perf, procs


def _capsules():
    try:
        from .. import core
        return core.list_capsules()
    except Exception:  # noqa: BLE001 - a broken capsule must not stop Task Manager
        return []


class Sampler:
    """sample() is called from one worker at a time (the window makes sure)."""

    REFRESH_STATIC = 30   # re-read .desktop files and capsules every N samples

    def __init__(self, proc="/proc", sys_root="/sys", capsules_fn=_capsules, index_fn=None,
                 my_uid=None, clock=time.monotonic):
        self.my_uid = os.getuid() if my_uid is None else my_uid
        self.procs = procs.ProcSampler(proc, my_uid=self.my_uid, clock=clock)
        self.system = perf.SystemSampler(proc, sys_root, clock=clock)
        self.capsules_fn = capsules_fn
        self.index_fn = index_fn or procs.desktop_index
        self._n = 0
        self._capsules = []
        self._index = {}
        self._cpu_time = {}     # pid -> last cumulative cpu seconds
        self.history = {}       # group key -> {'name', 'icon', 'cpu_time', 'section'}
        self.started = time.time()

    def sample(self):
        if self._n % self.REFRESH_STATIC == 0:
            self._capsules = self.capsules_fn() or []
            try:
                self._index = self.index_fn() or {}
            except Exception:  # noqa: BLE001
                self._index = {}
        self._n += 1
        plist = self.procs.sample()
        groups = procs.group_processes(plist, self._capsules, self._index, self.my_uid)
        system = self.system.sample(plist)
        new_ct = {}
        for g in groups:
            if g["section"] not in (procs.SECTION_APPS, procs.SECTION_WINDOWS):
                continue
            add = 0.0
            for p in g["procs"]:
                new_ct[p["pid"]] = p["cpu_time"]
                prev = self._cpu_time.get(p["pid"])
                if prev is not None:
                    add += max(0.0, p["cpu_time"] - prev)
            h = self.history.setdefault(g["key"], {"key": g["key"], "name": g["name"],
                                                   "icon": g["icon"], "cpu_time": 0.0,
                                                   "section": g["section"]})
            h["cpu_time"] += add
            h["name"] = g["name"]
        self._cpu_time = new_ct
        return {"procs": plist, "groups": groups, "system": system,
                "history": [dict(h) for h in self.history.values()],
                "capsules": self._capsules}
