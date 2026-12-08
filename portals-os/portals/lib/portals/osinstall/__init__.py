"""Install Portals: the operating system installer engine.

The engine is split so that every step can be printed and tested without
touching a disk:

  plan.py     the Plan (everything the user chose) and its validation
  disks.py    finding disks (lsblk) and the live medium
  actions.py  Cmd / WriteFile / Func: one thing a step does, printable
  steps.py    the install steps, each turning the Plan into actions
  runner.py   runs the steps (logging, progress, clear errors)
  cli.py      `portals os-install` and `portals os-install --plan`

v1 erases one whole disk; dual boot and manual partitioning are not supported.
"""
from .plan import Plan, PlanError, derive_username, detect_firmware  # noqa: F401
from .runner import InstallError, run_install, plan_text  # noqa: F401
