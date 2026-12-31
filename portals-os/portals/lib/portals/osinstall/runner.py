"""Running the install: one step after the other, everything logged.

    run_install(plan, on_progress=..., on_log=...)

on_progress(fraction 0..1, step_title) and on_log(line) are called from the
thread that runs the install (the UI forwards them with Qt signals).
Any failure raises InstallError naming the step; the log keeps the details.
"""
import datetime
import os
import re
import subprocess

from .actions import Cmd, Func, WriteFile
from .steps import STEPS, PlanProbe, RealProbe

_PCT = re.compile(r"(\d{1,3})%")


class InstallError(RuntimeError):
    def __init__(self, step_no, step_title, message, log_path=None):
        self.step_no, self.step_title, self.message = step_no, step_title, message
        self.log_path = log_path
        super().__init__(f"Step {step_no} ({step_title}) failed: {message}")


class ActionFailed(RuntimeError):
    pass


class RealExecutor:
    """Runs actions on this machine."""

    def run(self, action, log, progress):
        if isinstance(action, Cmd):
            return self._cmd(action, log, progress)
        if isinstance(action, WriteFile):
            os.makedirs(os.path.dirname(action.path) or "/", exist_ok=True)
            with open(action.path, "w") as f:
                f.write(action.content)
            os.chmod(action.path, action.mode)
            return None
        if isinstance(action, Func):
            msg = action.fn()
            if msg:
                log(str(msg))
            return None
        raise ActionFailed(f"unknown action {action!r}")

    def _cmd(self, cmd, log, progress):
        env = dict(os.environ, LC_ALL="C.UTF-8")
        env.update(cmd.env or {})
        try:
            proc = subprocess.Popen(list(cmd.argv), stdin=subprocess.PIPE if cmd.input is not None
                                    else subprocess.DEVNULL, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, env=env)
        except OSError as e:
            if not cmd.check:
                log(f"  ({cmd.argv[0]}: {e.strerror or e}; ignored)")
                return None
            raise ActionFailed(f"{cmd.argv[0]}: {e.strerror or e}") from e
        if cmd.input is not None:
            try:
                proc.stdin.write(cmd.input.encode())
                proc.stdin.close()
            except BrokenPipeError:
                pass
        tail, buf, last_pct = [], b"", -1
        while True:
            chunk = proc.stdout.read1(4096) if hasattr(proc.stdout, "read1") \
                else proc.stdout.read(4096)
            if not chunk:
                break
            buf += chunk
            parts = re.split(rb"[\r\n]", buf)
            buf = parts.pop()
            for raw in parts:
                line = raw.decode("utf-8", "replace").rstrip()
                if not line:
                    continue
                if cmd.progress:
                    m = _PCT.search(line)
                    if m:
                        pct = min(100, int(m.group(1)))
                        if pct != last_pct:
                            last_pct = pct
                            progress(pct / 100.0)
                            if pct % 10:
                                continue   # keep the log short: every 10 %
                log("  " + line)
                tail = (tail + [line])[-15:]
        if buf.strip():
            line = buf.decode("utf-8", "replace").rstrip()
            log("  " + line)
            tail = (tail + [line])[-15:]
        rc = proc.wait()
        if rc != 0 and cmd.check:
            useful = [t.strip() for t in tail if "dmesg(1)" not in t and t.strip()]
            last = " ".join(useful[-2:])
            raise ActionFailed(f"{cmd.argv[0]} exited with code {rc}" + (f": {last}" if last else ""))
        return rc


class _Log:
    def __init__(self, path, on_log):
        self.on_log = on_log
        self.f = None
        if path:
            try:
                os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
                self.f = open(path, "w", buffering=1)
                os.chmod(path, 0o600)   # contains user names, never the password
            except OSError:
                self.f = None

    def __call__(self, line):
        if self.f:
            self.f.write(line + "\n")
        if self.on_log:
            self.on_log(line)

    def close(self):
        if self.f:
            self.f.close()


def run_install(plan, steps=None, probe=None, executor=None, on_progress=None, on_log=None,
                check=True):
    """Install according to plan. Raises InstallError on the first failure."""
    if check:
        plan.check()
    steps = STEPS if steps is None else steps
    probe = probe or RealProbe(plan)
    executor = executor or RealExecutor()
    log = _Log(plan.log_path, on_log)
    total = float(sum(s.weight for s in steps)) or 1.0
    done = 0.0

    def report(frac, title):
        if on_progress:
            on_progress(max(0.0, min(1.0, frac)), title)

    log(f"Install Portals: started {datetime.datetime.now().isoformat(timespec='seconds')}")
    log(f"Plan: {plan!r}")
    try:
        for no, step in enumerate(steps, 1):
            log(f"=== Step {no}/{len(steps)}: {step.title}")
            report(done / total, step.title)
            try:
                actions = step.actions(plan, probe)
                for action in actions:
                    log("$ " + action.render().splitlines()[0])
                    executor.run(action, log,
                                 lambda f, s=step, d=done: report((d + f * s.weight) / total,
                                                                  s.title))
            except InstallError:
                raise
            except Exception as e:  # noqa: BLE001 - every failure gets the step name
                msg = str(e) or e.__class__.__name__
                log(f"!!! Step {no} ({step.title}) failed: {msg}")
                _cleanup(plan, executor, log)
                raise InstallError(no, step.title, msg, plan.log_path) from e
            done += step.weight
        report(1.0, "Done")
        log("Install Portals: finished successfully")
    finally:
        log.close()


def _cleanup(plan, executor, log):
    """Best effort after a failure: unmount the target so the disk is free again."""
    log("--- Cleaning up after the failure")
    for argv in (["umount", "-R", plan.target], ["umount", "-l", "-R", plan.target]):
        try:
            if executor.run(Cmd(argv, check=False), log, lambda f: None) in (0, None):
                break
        except Exception as e:  # noqa: BLE001
            log(f"  cleanup: {e}")


def plan_steps(plan, probe=None, steps=None):
    """[(step, [actions])] with placeholder answers; nothing is run."""
    probe = probe or PlanProbe(plan)
    return [(s, s.actions(plan, probe)) for s in (STEPS if steps is None else steps)]


def plan_text(plan, probe=None):
    out = [f"# Install Portals plan: {plan.disk} ({plan.firmware.upper()})",
           ("# Only the unused space of the disk is used; its partitions stay. Nothing below has been run." if plan.alongside
            else "# Everything on the disk will be erased. Nothing below has been run.")]
    for no, (step, actions) in enumerate(plan_steps(plan, probe), 1):
        out.append(f"\n## {no}. {step.title}")
        out += [a.render() for a in actions] or ["# (nothing to do)"]
    return "\n".join(out) + "\n"
