"""Undo a bad update: put the pre-update Snapper snapshot back as @.

Why not `snapper rollback` or `btrfs subvolume set-default`: Portals mounts its
root with an explicit `subvol=/@` (fstab, and GRUB adds rootflags=subvol=@).
An explicit subvol= option wins over the filesystem's default subvolume, so
changing the default does nothing, and `snapper rollback` assumes the
openSUSE layout where / is the default subvolume and snapshots live inside it.
Portals' snapshots are in the separate top-level subvolume @snapshots.

What works with this layout (it is what Timeshift does) is a rename at the top
level of the Btrfs filesystem, where subvolumes are just directories:

    mount -o subvolid=5 <root device> <top>
    mv <top>/@ <top>/@.rollback-<time>          (the running system keeps going:
                                                 its mount refers to the subvolume id)
    btrfs subvolume snapshot <top>/@snapshots/<N>/snapshot <top>/@   (writable copy)
    reboot                                       (fstab/GRUB find the new @ by name)

/boot (kernels, initrd, grub.cfg) lives inside @ on Portals, so it goes back
together with the rest; @home, @capsules and @snapshots are not touched.
If the snapshot step fails the rename is undone, so @ always exists.
"""
import datetime
import json
import os
import re

MAX_BOOTS = 2           # unconfirmed boots after an update before giving up on it
KEEP_OLD_ROOTS = 1      # @.rollback-* kept for inspection (older ones are deleted)


# ------------------------------------------------------------ decisions ---

def boot_decision(check, event, target_reached):
    """What to do with the armed boot check.

    check:  dict from boot-check.json, or None when no update is waiting for
            confirmation. Keys: pre (snapshot number), phase ("installing" while
            the offline install runs, "installed" after), boots (int).
    event:  "boot" (early in every boot), "confirm" (graphical target reached),
            "deadline" (N minutes after boot).
    Returns "none", "wait", "ok" or "rollback". For "boot" the caller saves
    check["boots"] (incremented here)."""
    if not check:
        return "none"
    if check.get("phase") == "installing":
        # The offline install never finished (power cut, crash): half-installed.
        return "rollback"
    if event == "boot":
        check["boots"] = int(check.get("boots", 0)) + 1
        return "rollback" if check["boots"] > MAX_BOOTS else "wait"
    if event == "confirm":
        return "ok" if target_reached else "wait"
    if event == "deadline":
        return "ok" if target_reached else "rollback"
    raise ValueError(event)


# ----------------------------------------------------------- mechanism ---

class RollbackError(RuntimeError):
    pass


def _source_subvol(findmnt_out):
    """'/dev/sda2[/@snapshots]' -> ('/dev/sda2', '@snapshots')"""
    m = re.fullmatch(r"(\S+?)\[/?([^\]]*)\]", (findmnt_out or "").strip())
    if not m:
        return (findmnt_out or "").strip(), ""
    return m.group(1), m.group(2)


def plan(run, pre):
    """Find what to swap. Returns {"device", "root", "snapshots", "snapshot"} or
    raises RollbackError when this system cannot be rolled back this way."""
    rc, out = run(["findmnt", "-n", "-o", "SOURCE,FSTYPE", "/"])
    parts = out.split()
    if rc != 0 or len(parts) < 2 or parts[1] != "btrfs":
        raise RollbackError("/ is not on Btrfs")
    dev, root = _source_subvol(parts[0])
    if root != "@":
        raise RollbackError(f"/ is the subvolume '{root or '(top level)'}', not @")
    rc, out = run(["findmnt", "-n", "-o", "SOURCE", "/.snapshots"])
    sdev, snaps = _source_subvol(out)
    if rc != 0 or not snaps or sdev != dev:
        raise RollbackError("/.snapshots is not a subvolume on the same Btrfs filesystem")
    return {"device": dev, "root": root, "snapshots": snaps,
            "snapshot": f"{snaps}/{int(pre)}/snapshot"}


def swap(run, top, p, stamp=None, edit_new_root=None):
    """Make snapshot p["snapshot"] the new @ (see the module text).

    top: an empty folder to mount the top level on. edit_new_root(path) is called
    with the restored root mounted at path (to record what happened there).
    Returns the name the broken root was renamed to."""
    stamp = stamp or datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    os.makedirs(top, exist_ok=True)
    if run(["mount", "-t", "btrfs", "-o", "subvolid=5", p["device"], top])[0] != 0:
        raise RollbackError("could not mount the top level of the Btrfs filesystem")
    try:
        snap = os.path.join(top, p["snapshot"])
        cur = os.path.join(top, p["root"])
        if not os.path.isdir(snap):
            raise RollbackError(f"snapshot {p['snapshot']} is missing")
        old = f"{p['root']}.rollback-{stamp}"
        os.rename(cur, os.path.join(top, old))
        if run(["btrfs", "subvolume", "snapshot", snap, cur])[0] != 0:
            os.rename(os.path.join(top, old), cur)
            raise RollbackError("could not copy the snapshot; nothing was changed")
        if edit_new_root:
            try:
                edit_new_root(cur)
            except Exception:  # noqa: BLE001 - the rollback itself is done
                pass
        prune(run, top, p["root"], keep=old)
        return old
    finally:
        run(["umount", top])


def prune(run, top, root, keep):
    olds = sorted(n for n in os.listdir(top) if n.startswith(f"{root}.rollback-") and n != keep)
    for name in olds[:max(0, len(olds) - (KEEP_OLD_ROOTS - 1))]:
        run(["btrfs", "subvolume", "delete", os.path.join(top, name)])


def record_in(new_root, state_rel, update):
    """Apply update(state) to the restored root's update-state.json."""
    path = os.path.join(new_root, state_rel.lstrip("/"))
    try:
        with open(path) as f:
            state = json.load(f)
    except (OSError, ValueError):
        state = {}
    update(state)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + ".tmp", "w") as f:
        json.dump(state, f, indent=2)
        f.write("\n")
    os.chmod(path + ".tmp", 0o644)
    os.replace(path + ".tmp", path)
