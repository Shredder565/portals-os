"""A private apt state: download Debian updates now, install them later offline.

The stage has its own sources (the base pin being moved to, or the live
mirrors), its own package lists and its own archive folder, so

  * downloading never changes what the running system's apt sees,
  * `apt-get clean` or other apt runs cannot delete what was downloaded, and
  * the offline install needs no network (--no-download).

    <stage>/sources.list               empty
    <stage>/sources.list.d/portals.sources
    <stage>/lists/                     package lists for those sources
    <stage>/archives/                  the downloaded .debs
"""
import os
import re
import shutil

from . import base

INST_RE = re.compile(r"^Inst (\S+)(?: \[([^\]]+)\])? \(([^ )]+)")

NONINTERACTIVE = {"DEBIAN_FRONTEND": "noninteractive", "APT_LISTCHANGES_FRONTEND": "none",
                  "NEEDRESTART_MODE": "l", "UCF_FORCE_CONFFOLD": "1"}
KEEP_CONFIG = ["-o", "Dpkg::Options::=--force-confdef", "-o", "Dpkg::Options::=--force-confold"]


class Stage:
    def __init__(self, root, run):
        """root: the stage folder; run(argv, env=None) -> (returncode, stdout)."""
        self.root = root
        self.run = run

    @property
    def sources_dir(self):
        return os.path.join(self.root, "sources.list.d")

    def opts(self):
        return ["-o", f"Dir::Etc::SourceList={os.path.join(self.root, 'sources.list')}",
                "-o", f"Dir::Etc::SourceParts={self.sources_dir}",
                "-o", f"Dir::State::Lists={os.path.join(self.root, 'lists')}",
                "-o", f"Dir::Cache::Archives={os.path.join(self.root, 'archives')}",
                "-o", "APT::Get::Assume-Yes=true"]

    def prepare(self, snapshot):
        """(Re)write the stage sources for this pin (None = live mirrors)."""
        for d in (self.sources_dir, os.path.join(self.root, "lists", "partial"),
                  os.path.join(self.root, "archives", "partial")):
            os.makedirs(d, exist_ok=True)
        open(os.path.join(self.root, "sources.list"), "w").close()
        with open(os.path.join(self.sources_dir, "portals.sources"), "w") as f:
            f.write(base.render_sources(snapshot))

    def apt(self, *args):
        return self.run(["apt-get", *self.opts(), *args], env=NONINTERACTIVE)

    # -------------------------------------------------------------- online ---
    def refresh(self):
        return self.apt("update")[0] == 0

    def plan(self, debs=()):
        """Simulate the upgrade (+ local .debs): [{"name", "from", "to"}]."""
        rc, out = self.apt("-s", "--with-new-pkgs", "upgrade")
        if rc != 0:
            raise RuntimeError("apt-get could not work out the Debian updates")
        pkgs = parse_simulation(out)
        if debs:
            rc, out = self.apt("-s", "install", *debs)
            if rc != 0:
                raise RuntimeError("apt-get could not work out what the Portals packages need")
            seen = {p["name"] for p in pkgs}
            pkgs += [p for p in parse_simulation(out) if p["name"] not in seen]
        return pkgs

    def download(self, debs=()):
        """Fetch every .deb the upgrade (and the local .debs' dependencies) need."""
        if self.apt("-d", "--with-new-pkgs", "upgrade")[0] != 0:
            return False
        if debs and self.apt("-d", "install", *debs)[0] != 0:
            return False
        return True

    # ------------------------------------------------------------- offline ---
    def install(self, debs=()):
        """Install what was downloaded; no network. Returns True on success."""
        if self.apt("--no-download", "--with-new-pkgs", *KEEP_CONFIG, "upgrade")[0] != 0:
            return False
        if debs and self.apt("--no-download", *KEEP_CONFIG, "install", *debs)[0] != 0:
            return False
        return True

    def publish_lists(self, apt_lists):
        """Give the system apt the stage's package lists, so that `apt install`
        works offline right after the pin moved (snapshot lists never go stale)."""
        src = os.path.join(self.root, "lists")
        if not os.path.isdir(src):
            return
        os.makedirs(apt_lists, exist_ok=True)
        for name in os.listdir(src):
            p = os.path.join(src, name)
            if os.path.isfile(p) and name != "lock":
                shutil.copy2(p, os.path.join(apt_lists, name))

    def clean(self):
        shutil.rmtree(os.path.join(self.root, "archives"), ignore_errors=True)


def parse_simulation(text):
    out = []
    for line in (text or "").splitlines():
        m = INST_RE.match(line)
        if m:
            out.append({"name": m.group(1), "from": m.group(2) or "", "to": m.group(3)})
    return out
