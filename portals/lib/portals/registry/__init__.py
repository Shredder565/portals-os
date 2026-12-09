"""Windows registry support for Portals capsules.

parser  lossless reader/writer for Wine's system.reg / user.reg / userdef.reg
model   a capsule's registry (HKLM, HKCU, HKCR, HKU), .reg import/export, find,
        Uninstall keys, and the "is Wine running in this capsule?" check
editor  the Registry Editor window (needs PySide6)
"""
