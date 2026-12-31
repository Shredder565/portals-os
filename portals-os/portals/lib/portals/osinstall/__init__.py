"""Install Portals: the operating system installer engine.

The engine is split so that every step can be printed and tested without
touching a disk:

  plan.py     the Plan (everything the user chose) and its validation
  disks.py    finding disks (lsblk) and the live medium
  actions.py  Cmd / WriteFile / Func: one thing a step does, printable
  steps.py    the install steps, each turning the Plan into actions
  runner.py   runs the steps (logging, progress, clear errors)
  cli.py      `portals os-install` and `portals os-install --plan`
  choices.py  languages, keyboard layouts, time zones, disk descriptions (no Qt)
  gui.py      the Install Portals window: Installer, the object the QML
              (share/osinstall/qml) talks to, and the worker thread

Two ways: erase one whole disk, or (UEFI, GPT) install "alongside" Windows into unused space of the disk, which the
user makes in Windows (Disk Management > Shrink Volume; that also works with BitLocker). Portals then has an EFI
partition of its own and never writes to another partition; the Portals Boot Manager offers both systems.
"""
from .plan import Plan, PlanError, derive_username, detect_firmware  # noqa: F401
from .runner import InstallError, run_install, plan_text  # noqa: F401
