"""Make a snapshot the system again at the next start ("Restore this snapshot").

Why not `snapper rollback`? It works by changing the Btrfs *default*
subvolume, but Portals names its root subvolume explicitly everywhere: fstab
mounts `subvol=/@` and GRUB passes `rootflags=subvol=@` (10_linux). Both ignore
the default subvolume, so after `snapper rollback` the old system would start
again. Instead, on the top level of the Btrfs file system:

    @                     ->  renamed to @.before-restore-<time>   (kept, undo)
    @snapshots/N/snapshot ->  writable snapshot of it named @

Renaming a mounted subvolume is allowed; the running system keeps using the
old one until the restart, and the next start mounts the new @. fstab, GRUB's
paths (/@/boot/...) and the other subvolumes (@home, @capsules, @snapshots)
stay as they are, so the user's files are untouched. Works from the normal
system and from a snapshot started via "Advanced startup".
"""
import dataclasses
import datetime
import os
import subprocess

from .snapshots import SNAPSHOT_DIR, get_snapshot

TOP = "/run/portals-restore"      # where the Btrfs top level (subvolid=5) is mounted
ROOT_SUBVOL = "@"
SNAPSHOTS_SUBVOL = "@snapshots"
OLD_PREFIX = "@.before-restore-"


class RestoreError(RuntimeError):
    """The restore cannot be done; the message says why (for the user)."""


@dataclasses.dataclass
class Step:
    argv: list
    why: str

    def shell(self):
        import shlex
        return " ".join(shlex.quote(a) for a in self.argv)


def _run(argv):
    return subprocess.run(argv, capture_output=True, text=True)


def find_device(snapdir=SNAPSHOT_DIR, run=None):
    """(device, subvolume of the snapshot folder) of the Btrfs file system holding SNAPDIR."""
    run = run or _run
    r = run(["findmnt", "-n", "-v", "-o", "SOURCE,FSTYPE,FSROOT", "--mountpoint", snapdir])
    if r.returncode != 0 or not r.stdout.strip():
        raise RestoreError(f"{snapdir} is not mounted, so there are no snapshots to restore.")
    parts = r.stdout.split()
    if len(parts) < 2 or parts[1] != "btrfs":
        raise RestoreError(f"{snapdir} is not on Btrfs; restoring needs the Portals Btrfs layout.")
    fsroot = parts[2].strip("/") if len(parts) > 2 else SNAPSHOTS_SUBVOL
    return parts[0], fsroot or SNAPSHOTS_SUBVOL


def plan_restore(number, snapdir=SNAPSHOT_DIR, top=TOP, now=None, run=None):
    """The commands that make snapshot NUMBER the root subvolume at the next start."""
    snap = get_snapshot(number, snapdir)
    if snap is None:
        raise RestoreError(f"There is no snapshot {number}. See: portals boot snapshots")
    if not snap.bootable:
        raise RestoreError(f"Snapshot {number} has no kernel in /boot, so it could not start.")
    device, snapsub = find_device(snapdir, run)
    stamp = (now or datetime.datetime.now()).strftime("%Y%m%d-%H%M%S")
    old = f"{OLD_PREFIX}{stamp}"
    src = f"{top}/{snapsub}/{number}/snapshot"
    return [
        Step(["mkdir", "-p", top], "make a folder for the top of the Btrfs file system"),
        Step(["mount", "-o", "subvolid=5", device, top], "mount the top of the Btrfs file system"),
        Step(["test", "-d", f"{top}/{ROOT_SUBVOL}"], f"check that the system subvolume {ROOT_SUBVOL} is there"),
        Step(["test", "-d", src], f"check that snapshot {number} is there"),
        Step(["mv", f"{top}/{ROOT_SUBVOL}", f"{top}/{old}"],
             f"keep the current system as {old} (to undo the restore)"),
        Step(["btrfs", "subvolume", "snapshot", src, f"{top}/{ROOT_SUBVOL}"],
             f"make a writable copy of snapshot {number} the new system"),
        Step(["umount", top], "unmount the top of the Btrfs file system"),
    ]


def restore(number, dry_run=False, snapdir=SNAPSHOT_DIR, top=TOP, now=None, run=None, log=print):
    """Restore snapshot NUMBER (see the module text). Returns the plan.

    With dry_run nothing is changed (and root is not needed). If a step fails
    after @ was renamed, the rename is undone."""
    if not dry_run and os.geteuid() != 0:
        raise RestoreError("Restoring a snapshot needs administrator rights: "
                           f"sudo portals boot restore {number}")
    run = run or _run
    steps = plan_restore(number, snapdir, top, now, run)
    if dry_run:
        for s in steps:
            log(f"would run: {s.shell()}    # {s.why}")
        return steps
    mounted = renamed = None
    try:
        for s in steps:
            log(f"{s.why} ...")
            r = run(s.argv)
            if r.returncode != 0:
                raise RestoreError(f"'{s.shell()}' failed: {(r.stderr or r.stdout).strip()}")
            if s.argv[0] == "mount":
                mounted = top
            elif s.argv[0] == "umount":
                mounted = None
            elif s.argv[0] == "mv":
                renamed = (s.argv[2], s.argv[1])
            elif s.argv[:3] == ["btrfs", "subvolume", "snapshot"]:
                renamed = None  # done: the new @ exists
    except RestoreError:
        if renamed:
            run(["mv", renamed[0], renamed[1]])
            log("put the current system back")
        if mounted:
            run(["umount", mounted])
        raise
    log(f"Snapshot {number} is the system from the next start. Restart to use it.")
    return steps
