"""Windows Update-style updates for Portals.

    base       the frozen, tested Debian base (snapshot.debian.org pin, base-N manifests)
    aptstage   a private apt state used to download now and install later (offline)
    rollback   boot-health decisions and the Btrfs @ swap that undoes a bad update
    agent      check / download / schedule / offline install / boot check / status
    notify     the per-user desktop notification ("restart to install")
    client     small helpers for Portals Settings and the Start menu

portals/update.py is the command line front end (`portals update ...`).
"""
