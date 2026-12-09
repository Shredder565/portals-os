"""Things Task Manager does to processes. The window calls these through an
Actions object so tests can swap in a recorder."""
import os
import signal
import subprocess
import time

try:
    import psutil
except ImportError:  # pragma: no cover - psutil is a dependency, but keep working
    psutil = None

# Windows priority classes -> nice values
PRIORITIES = [("Realtime", -20), ("High", -10), ("Above normal", -5), ("Normal", 0),
              ("Below normal", 5), ("Low", 19)]


def priority_name(nice):
    best = min(PRIORITIES, key=lambda p: abs(p[1] - nice))
    return best[0]


def _alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    try:  # zombies count as gone
        with open(f"/proc/{pid}/stat") as f:
            return f.read().rsplit(")", 1)[1].split()[0] != "Z"
    except OSError:
        return False


class Actions:
    grace = 5.0

    def end_processes(self, pids, grace=None):
        """SIGTERM, then SIGKILL whatever is still running after `grace` seconds.
        Blocking: call from a worker thread. Returns (ended, errors)."""
        grace = self.grace if grace is None else grace
        errors = []
        sent = []
        for pid in pids:
            try:
                os.kill(pid, signal.SIGTERM)
                sent.append(pid)
            except ProcessLookupError:
                pass
            except PermissionError:
                errors.append(f"{pid}: access denied")
        deadline = time.monotonic() + grace
        while time.monotonic() < deadline and any(_alive(p) for p in sent):
            time.sleep(0.1)
        for pid in sent:
            if _alive(pid):
                try:
                    os.kill(pid, signal.SIGKILL)
                except OSError as e:
                    errors.append(f"{pid}: {e.strerror}")
        return sent, errors

    def end_capsule(self, capsule):
        """Stop every Windows program of a capsule (wineserver -k)."""
        r = subprocess.run(["portals", "run", "--capsule", capsule, "wineserver", "-k"],
                           capture_output=True, text=True, timeout=30)
        return r.returncode == 0, (r.stderr or r.stdout).strip()

    def set_priority(self, pid, nice):
        if psutil is not None:
            try:
                psutil.Process(pid).nice(nice)
                return True, ""
            except psutil.AccessDenied:
                return False, "Raising priority needs administrator rights." if nice < 0 else "Access denied."
            except psutil.Error as e:
                return False, str(e)
        try:
            os.setpriority(os.PRIO_PROCESS, pid, nice)
            return True, ""
        except OSError as e:
            return False, e.strerror

    def open_location(self, path):
        if not path:
            return False
        try:
            if os.path.exists(path):
                subprocess.Popen(["portals", "files", path], stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL, start_new_session=True)
            else:
                subprocess.Popen(["xdg-open", os.path.dirname(path)], stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL, start_new_session=True)
            return True
        except OSError:
            return False

    def run_task(self, command):
        subprocess.Popen(["sh", "-c", command], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)
        return True

    def service(self, action, unit):
        from .services import control
        return control(action, unit)


def logged_in_users():
    """[{'name', 'terminal', 'host', 'started'}]"""
    if psutil is not None:
        try:
            return [{"name": u.name, "terminal": u.terminal or "", "host": u.host or "",
                     "started": u.started} for u in psutil.users()]
        except Exception:  # noqa: BLE001
            pass
    try:
        out = subprocess.run(["loginctl", "list-sessions", "--no-legend"], capture_output=True,
                             text=True, timeout=5).stdout
    except (OSError, subprocess.SubprocessError):
        return []
    users = []
    for line in out.splitlines():
        f = line.split()
        if len(f) >= 3:
            users.append({"name": f[2], "terminal": f[4] if len(f) > 4 else "", "host": "",
                          "started": None})
    return users
