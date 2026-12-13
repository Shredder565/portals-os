"""The snapshot every transaction takes first (Snapper on the Btrfs root).

Same Snapper calls as `portals update` (updates/agent.py), and the snapshot is
looked up again with portals.boot.snapshots, so it shows up in "Advanced
startup" and `portals boot restore N` can bring the system back to it.
"""
import os
import subprocess

from ..boot import snapshots


class SnapshotError(RuntimeError):
    pass


class Snapper:
    def __init__(self, runner=None, snapdir=snapshots.SNAPSHOT_DIR):
        self.runner = runner or self._run
        self.snapdir = snapdir

    @staticmethod
    def _run(argv):
        try:
            r = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        except OSError as e:
            return 127, str(e)
        return r.returncode, r.stdout or ""

    def pre(self, description):
        rc, out = self.runner(["snapper", "--no-dbus", "-c", "root", "create", "--type", "pre",
                               "--print-number", "--cleanup-algorithm", "number",
                               "--userdata", "important=yes", "--description", description])
        num = out.strip().splitlines()[-1] if rc == 0 and out.strip() else ""
        if not num.isdigit():
            raise SnapshotError(f"snapper could not take a snapshot ({out.strip()[-200:]})")
        try:
            if snapshots.get_snapshot(int(num), self.snapdir) is None and \
                    os.path.isdir(self.snapdir):
                raise SnapshotError(f"snapshot {num} was not found in {self.snapdir}")
        except PermissionError:
            pass   # not root: trust snapper's answer
        return int(num)

    def post(self, pre, description):
        self.runner(["snapper", "--no-dbus", "-c", "root", "create", "--type", "post",
                     "--pre-number", str(pre), "--cleanup-algorithm", "number",
                     "--description", description])


class NoSnapshot:
    """For --root (image builds) and --no-snapshot."""

    def pre(self, description):
        return None

    def post(self, pre, description):
        pass


def default(root):
    """Snapper on a real Portals system; nothing when managing another root."""
    if root not in ("/", "") or not os.path.exists("/etc/snapper/configs/root"):
        return None
    return Snapper()
