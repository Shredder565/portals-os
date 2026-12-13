"""Dependency resolution: small and greedy, no SAT solver.

The Portals package set is small and curated (one version of each package per
repository serial), so a depth-first walk that takes the newest version that
fits is enough. When it is not, it says exactly what is missing instead of
guessing. "deb:" dependencies are checked against dpkg's database and never
installed by this resolver: it tells the user which apt command is needed.
"""
from . import manifest as M
from . import version as V


class ResolveError(RuntimeError):
    def __init__(self, problems):
        self.problems = list(problems)
        super().__init__("; ".join(self.problems))


def _rel_text(rel):
    ns, name, op, ver = rel
    s = ("deb:" if ns == "deb" else "") + name
    return f"{s} ({op} {ver})" if op else s


class State:
    """What is (or will be) installed: ppkg records, chosen entries, Debian packages."""

    def __init__(self, installed, deb, removing=()):
        self.installed = {n: r for n, r in installed.items() if n not in set(removing)}
        self.deb = deb
        self.chosen = {}

    def current(self):
        out = dict(self.installed)
        out.update(self.chosen)
        return out

    def provides(self, name):
        """[(provider entry, provided version)] in the resulting state."""
        out = []
        for e in self.current().values():
            if e["name"] == name:
                out.append((e, e["version"]))
            for p in e.get("provides", []):
                _ns, pn, _op, pv = M.parse_relation(p)
                if pn == name:
                    out.append((e, pv))
        return out

    def satisfied(self, rel):
        ns, name, op, ver = rel
        if ns == "deb":
            have = self.deb.get(name)
            return have is not None and (op is None or V.satisfies(have, op, ver))
        for _e, pv in self.provides(name):
            if op is None or (pv is not None and V.satisfies(pv, op, ver)):
                return True
        return False


def candidates(available, name, op=None, ver=None, arch="amd64"):
    """Available entries named NAME (or providing it) that fit, newest first."""
    out = []
    for e in available:
        if e["arch"] not in (arch, "all"):
            continue
        if e["name"] == name:
            if op is None or V.satisfies(e["version"], op, ver):
                out.append(e)
            continue
        for p in e.get("provides", []):
            _ns, pn, _op, pv = M.parse_relation(p)
            if pn == name and (op is None or (pv and V.satisfies(pv, op, ver))):
                out.append(e)
    out.sort(key=lambda e: V.key(e["version"]), reverse=True)
    return out


def resolve(requests, available, installed, deb, arch="amd64", reinstall=False):
    """Entries to install, dependencies first.

    requests: relation strings ('less', 'less (>= 600)') or entries (local files).
    available: index entries / manifests. installed: {name: record}. deb: {name: version}."""
    st = State(installed, deb)
    order, problems = [], []
    missing_debs = {}   # first alternative -> [needed by]
    visiting = set()

    def add(entry, why):
        name = entry["name"]
        if name in st.chosen:
            if st.chosen[name]["version"] != entry["version"]:
                problems.append(f"{name}: needs both {st.chosen[name]['version']} and "
                                f"{entry['version']} ({why})")
            return
        if name in visiting:
            return   # dependency cycle: fine, it is being added
        visiting.add(name)
        st.chosen[name] = entry
        for dep in entry.get("depends", []):
            alts = M.parse_depends(dep)
            if any(st.satisfied(a) for a in alts):
                continue
            done = False
            for ns, dn, op, dv in alts:
                if ns == "deb":
                    continue
                cand = candidates(available, dn, op, dv, arch)
                if cand:
                    add(cand[0], f"needed by {name}")
                    done = True
                    break
            if not done:
                debs = [_rel_text(a) for a in alts if a[0] == "deb"]
                if debs and len(debs) == len(alts):
                    missing_debs.setdefault(" or ".join(debs), []).append(name)
                else:
                    problems.append(f"{name} needs {dep}, which no repository has")
        visiting.discard(name)
        order.append(entry)

    for req in requests:
        if isinstance(req, dict):
            add(req, "requested")
            continue
        ns, name, op, ver = M.parse_relation(req)
        if ns == "deb":
            problems.append(f"{req}: Debian packages are installed with apt, not portals pkg")
            continue
        cand = candidates(available, name, op, ver, arch)
        if not cand:
            problems.append(f"{req}: no such package in the repository index (sudo portals pkg refresh)")
            continue
        inst = installed.get(cand[0]["name"])
        if inst and not reinstall and V.compare(inst["version"], cand[0]["version"]) >= 0:
            continue   # already installed, nothing newer
        add(cand[0], "requested")

    # Same version already installed and not asked to reinstall: drop.
    order = [e for e in order if reinstall or not installed.get(e["name"])
             or installed[e["name"]]["version"] != e["version"]
             or e.get("_local")]

    if missing_debs:
        problems.append("missing Debian packages: " + ", ".join(
            f"{d} (for {', '.join(sorted(set(by)))})" for d, by in missing_debs.items())
            + "\nInstall them first: sudo apt install "
            + " ".join(d.split(" or ")[0].split(" ")[0][4:] for d in missing_debs))
    problems += check_state(st)
    if problems:
        raise ResolveError(sorted(set(problems), key=problems.index))
    return order


def check_state(st):
    """Unmet dependencies and conflicts in the resulting state."""
    problems = []
    cur = st.current()
    for name, e in cur.items():
        for dep in e.get("depends", []):
            if not any(st.satisfied(a) for a in M.parse_depends(dep)):
                if name not in st.chosen:
                    problems.append(f"{name} (installed) would break: it needs {dep}")
        for c in e.get("conflicts", []):
            ns, cn, op, cv = M.parse_relation(c)
            if ns == "deb":
                have = st.deb.get(cn)
                if have is not None and (op is None or V.satisfies(have, op, cv)):
                    problems.append(f"{name} conflicts with the installed Debian package {cn}")
                continue
            for other, pv in st.provides(cn):
                if other["name"] == name:
                    continue
                if op is None or (pv and V.satisfies(pv, op, cv)):
                    problems.append(f"{name} conflicts with {other['name']}")
    return problems


def upgrades(available, installed, arch="amd64"):
    """Requests for every installed package with a newer version available."""
    out = []
    for name, rec in sorted(installed.items()):
        cand = [e for e in candidates(available, name, arch=arch) if e["name"] == name]
        if cand and V.compare(cand[0]["version"], rec["version"]) > 0:
            out.append(f"{name} (= {cand[0]['version']})")
    return out


def removal_blockers(names, installed, deb):
    """Installed packages (not being removed) that need one of NAMES."""
    st = State(installed, deb, removing=names)
    out = []
    for n, e in st.installed.items():
        for dep in e.get("depends", []):
            if not any(st.satisfied(a) for a in M.parse_depends(dep)):
                out.append(f"{n} needs {dep}")
    return out
