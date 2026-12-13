"""The other direction: keep apt/dpkg from overwriting files that ppkg owns.

dpkg refuses to overwrite files of other dpkg packages, but silently replaces
files it does not know about, and ppkg files are unknown to it. apt runs

    DPkg::Pre-Install-Pkgs { "/usr/bin/portals pkg guard --apt"; };

(/etc/apt/apt.conf.d/50portals-pkg-guard) with the .deb files it is about to
install, one per line on stdin. The guard lists each .deb's files and stops
apt (exit 1, before dpkg runs) if one of them is a ppkg file. A plain
`dpkg -i` bypasses apt and is not guarded (documented in DESIGN.md).
"""
import subprocess
import sys
import tarfile

from . import db as DB
from . import dpkgdb


def deb_paths(deb):
    """Paths (relative, canonical form not applied) of the files in a .deb."""
    p = subprocess.Popen(["dpkg-deb", "--fsys-tarfile", deb], stdout=subprocess.PIPE)
    out = []
    try:
        with tarfile.open(fileobj=p.stdout, mode="r|") as tar:
            for ti in tar:
                if not ti.isdir():
                    out.append(ti.name)
    finally:
        p.stdout.close()
        p.wait()
    if p.returncode != 0:
        raise RuntimeError(f"dpkg-deb could not read {deb}")
    return out


def check(debs, root="/", lister=deb_paths):
    """[(deb, path, ppkg package)] clashes."""
    owners = DB.Db(root).file_owners()
    if not owners:
        return []
    dp = dpkgdb.DpkgDb(root)
    clashes = []
    for deb in debs:
        for name in lister(deb):
            rel = dp.canonical(name)
            if rel in owners:
                clashes.append((deb, rel, owners[rel]))
    return clashes


def main(args, root="/", stdin=None, lister=deb_paths):
    stdin = stdin or sys.stdin
    debs = [line.strip() for line in stdin if line.strip().endswith(".deb")] if "--apt" in args \
        else [a for a in args if a.endswith(".deb")]
    try:
        clashes = check(debs, root, lister)
    except (OSError, RuntimeError) as e:
        print(f"portals pkg guard: warning: {e}", file=sys.stderr)
        return 0   # never block apt because the guard itself broke
    if not clashes:
        return 0
    print("portals pkg: these Debian packages would overwrite files that belong to Portals "
          "packages:", file=sys.stderr)
    for deb, rel, pkg in clashes[:20]:
        print(f"  {deb.rsplit('/', 1)[-1]}: /{rel} (belongs to {pkg})", file=sys.stderr)
    pkgs = sorted({c[2] for c in clashes})
    print(f"Nothing was installed. Remove {' '.join(pkgs)} first (sudo portals pkg remove "
          f"{' '.join(pkgs)}), or leave the Debian package out.", file=sys.stderr)
    return 1
