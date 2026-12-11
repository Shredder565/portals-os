"""Portals Task Manager (`portals taskmgr`), modelled on Windows 11 Task Manager.

The data layer (procs, perf, startup, services, actions, sampler) has no Qt
dependency; app holds the window.
"""


def main(argv=None) -> int:
    from .app import main as _main
    return _main(argv) or 0
