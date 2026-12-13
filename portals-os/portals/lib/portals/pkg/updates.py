"""What `portals update` (updates/agent.py) calls for Portals packages (.ppkg).

The agent keeps doing everything it does today with apt; ppkg packages are
one more item in the same pending update, installed in the same offline boot
after the same Snapper "pre" snapshot (so no snapshot of their own) and rolled
back with the rest if anything fails. See base/DESIGN.md, "Updates".

    download(root, log) -> item or None    in Agent.download(), after apt's plan
    install(root, item, log) -> bool       in Agent.offline_install(), after apt
    handed_over(root) -> set of kinds      Agent.check(): GitHub .deb kinds that
                                           ppkg now owns (do not fetch them)
"""
import os

from . import manager as Mg
from . import repo as R

# The GitHub release kinds of `portals update` and the packages they carry.
KIND_PACKAGES = {
    "portals": ("portals",),
    "term-core": ("portals-term-core", "portals-launch", "portals-splash"),
}


def handed_over(root="/"):
    m = Mg.Manager(root, log=lambda _m: None, no_snapshot=True)
    inst = m.db.all()
    return {k for k, pkgs in KIND_PACKAGES.items() if any(p in inst for p in pkgs)}


def download(root="/", log=print, manager=None):
    """Refresh the index and download every upgrade. Returns the pending-update
    item ({"kind": "ppkg", ...}) or None when there is nothing to do."""
    m = manager or Mg.Manager(root, log=log, no_snapshot=True)
    if not m.db.all():
        return None   # no Portals packages on this system yet: nothing to check
    try:
        m.client.refresh()
    except R.RepoError as e:
        log(f"Portals packages: could not refresh the index ({e}); using the stored one")
    order = m.plan_upgrade()
    if not order:
        return None
    files, pkgs = [], []
    for e in order:
        files.append(m.client.fetch(e))
        old = m.db.get(e["name"])
        pkgs.append({"name": e["name"], "from": old["version"] if old else "", "to": e["version"]})
    n = len(pkgs)
    return {"kind": "ppkg", "packages": pkgs, "files": files,
            "title": f"{n} Portals package update" + ("s" if n != 1 else "")}


def install(root, item, log=print, manager=None):
    """Install a downloaded item inside the agent's offline update (the agent
    already took the snapshot). True on success; on failure everything this
    step changed is already rolled back and the agent rolls back the rest."""
    m = manager or Mg.Manager(root, log=log, no_snapshot=True, defer_actions=False)
    try:
        with m.db:
            m.recover()
            m.install(item["files"], description="portals update")
    except (Mg.PkgError, Mg.DB.LockedError, OSError) as e:
        log(f"Portals packages could not be installed: {e}")
        return False
    for f in item.get("files", []):
        if f.startswith(m.db.cache + os.sep) and os.path.exists(f):
            os.unlink(f)   # installed: the download is not needed any more
    return True
