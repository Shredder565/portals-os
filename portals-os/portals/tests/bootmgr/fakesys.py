"""A fake installed Portals system for the boot manager tests.

    fs = FakeSystem(tmpdir)          # root/, esp/, snapshots/, bin/ under tmpdir
    fs.add_kernel("6.12.2-portals")
    fs.add_snapshot(12, "pre", "apt", kernel="6.12.1-portals")
    system = fs.system()             # portals.boot.bootmgr.System pointing at it
    with fs.path():                  # fake efibootmgr/findmnt/lsblk/systemctl first on PATH
        ...

Nothing here touches the real machine: every path is inside tmpdir and the
fake commands only read and write tmpdir/efi-state.json and tmpdir/calls.log.
"""
import contextlib
import json
import os
import sys
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(HERE))          # portals/
LIB = os.path.join(TOP, "lib")
SHARE = os.path.join(TOP, "share")
if LIB not in sys.path:
    sys.path.insert(0, LIB)

from portals.boot import bootmgr  # noqa: E402
from portals.osinstall import plan as install_plan, steps as install_steps  # noqa: E402

ROOT_UUID = "0b7e4f2a-1111-2222-3333-444455556666"
EFI_UUID = "ABCD-1234"

FAKE_EFIBOOTMGR = r'''#!/usr/bin/env python3
# Fake efibootmgr for tests: keeps its "NVRAM" in $FAKE_EFI_STATE.
import json, os, sys
state_path = os.environ["FAKE_EFI_STATE"]
with open(os.environ["FAKE_CALLS"], "a") as f:
    f.write("efibootmgr " + " ".join(sys.argv[1:]) + "\n")
st = json.load(open(state_path))
a = sys.argv[1:]
def opt(name):
    return a[a.index(name) + 1] if name in a else None
def show():
    print("BootCurrent: " + st["order"][0] if st["order"] else "BootCurrent: 0000")
    print("Timeout: 0 seconds")
    print("BootOrder: " + ",".join(st["order"]))
    for num in sorted(st["entries"]):
        e = st["entries"][num]
        print(f"Boot{num}* {e['label']}\t{e['path']}")
if "--create" in a or "-c" in a:
    num = next(f"{i:04X}" for i in range(0x10000) if f"{i:04X}" not in st["entries"])
    st["entries"][num] = {"label": opt("--label"),
                          "path": f"HD({opt('--part')},GPT,fake,0x800,0x100000)/File({opt('--loader')})",
                          "disk": opt("--disk")}
    st["order"].insert(0, num)
elif "--delete-bootnum" in a or "-B" in a:
    num = (opt("--bootnum") or opt("-b")).upper()
    if num not in st["entries"]:
        print(f"Could not delete Boot{num}", file=sys.stderr); sys.exit(2)
    del st["entries"][num]
    st["order"] = [n for n in st["order"] if n != num]
elif "--bootorder" in a or "-o" in a:
    order = (opt("--bootorder") or opt("-o")).upper().split(",")
    for n in order:
        if n not in st["entries"]:
            print(f"Invalid BootOrder entry {n}", file=sys.stderr); sys.exit(2)
    st["order"] = order
json.dump(st, open(state_path, "w"))
show()
'''

FAKE_SIMPLE = r'''#!/bin/sh
# Fake {name} for tests.
echo "{name} $*" >> "$FAKE_CALLS"
{body}
'''


class FakeSystem:
    def __init__(self, base, uefi=True, secure_boot=False, grub=True):
        self.base = base
        self.root = os.path.join(base, "root")
        self.esp = os.path.join(base, "esp")
        self.snapdir = os.path.join(base, "snapshots")
        self.bin = os.path.join(base, "bin")
        self.efi_binary = os.path.join(base, "portalsboot.efi")
        self.core_dir = os.path.join(base, "core")     # package portals-core (absent at first)
        self.state = os.path.join(base, "efi-state.json")
        self.calls_log = os.path.join(base, "calls.log")
        for d in (self.root, self.esp, self.snapdir, self.bin):
            os.makedirs(d, exist_ok=True)
        with open(self.efi_binary, "wb") as f:
            f.write(b"MZ fake portalsboot.efi")
        # fstab exactly as the installer writes it
        plan = install_plan.Plan(disk="/dev/sda")
        self.write("/etc/fstab", install_steps.fstab_text(plan, ROOT_UUID, EFI_UUID))
        with open(os.path.join(SHARE, "grub", "default", "portals.cfg")) as f:
            self.write("/etc/default/grub.d/portals.cfg", f.read())
        self.write("/proc/cmdline", f"BOOT_IMAGE=/@/boot/vmlinuz-6.12.2-portals root=UUID={ROOT_UUID} "
                   "ro rootflags=subvol=@ quiet splash\n")
        self.write("/sys/class/block/sda1/partition", "1\n")
        if uefi:
            os.makedirs(self.p("/sys/firmware/efi/efivars"), exist_ok=True)
            self.write_efivar("SecureBoot", bootmgr.GLOBAL_GUID, b"\x01" if secure_boot else b"\x00")
        if grub:
            for name in ("shimx64.efi", "grubx64.efi", "grub.cfg"):
                self.esp_write(f"EFI/portals/{name}", b"grub " + name.encode())
            self.esp_write("EFI/BOOT/BOOTX64.EFI", b"grub fallback shim")
        st = {"order": ["0001", "0000", "0002"],
              "entries": {"0000": {"label": "UiApp", "path": "FvVol(7cb8bdc9)/FvFile(462caa21)"},
                          "0001": {"label": "portals",
                                   "path": "HD(1,GPT,fake,0x800,0x100000)/File(\\EFI\\portals\\shimx64.efi)"},
                          "0002": {"label": "UEFI PXEv4", "path": "PciRoot(0x0)/Pci(0x2,0x0)/MAC(525400123456,0x1)"}}}
        with open(self.state, "w") as f:
            json.dump(st, f)
        open(self.calls_log, "w").close()
        self._fake("efibootmgr", FAKE_EFIBOOTMGR)
        self._fake("findmnt", FAKE_SIMPLE.format(name="findmnt", body="echo '/dev/sda1 vfat'"))
        self._fake("lsblk", FAKE_SIMPLE.format(name="lsblk", body="echo sda"))
        self._fake("systemctl", FAKE_SIMPLE.format(name="systemctl", body="exit 0"))

    # ------------------------------------------------------------------
    def p(self, path):
        return os.path.join(self.root, path.lstrip("/"))

    def write(self, path, text, binary=False):
        full = self.p(path)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "wb" if binary else "w") as f:
            f.write(text)
        return full

    def esp_write(self, rel, data):
        full = os.path.join(self.esp, *rel.split("/"))
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "wb") as f:
            f.write(data)
        return full

    def write_efivar(self, name, guid, data):
        self.write(f"/sys/firmware/efi/efivars/{name}-{guid}", b"\x06\x00\x00\x00" + data, binary=True)

    def _fake(self, name, text):
        path = os.path.join(self.bin, name)
        with open(path, "w") as f:
            f.write(text)
        os.chmod(path, 0o755)

    def add_kernel(self, version, vmlinuz=None, initrd=None, where=None):
        boot = where or self.p("/boot")
        os.makedirs(boot, exist_ok=True)
        with open(os.path.join(boot, f"vmlinuz-{version}"), "wb") as f:
            f.write(vmlinuz if vmlinuz is not None else f"kernel {version}\n".encode())
        with open(os.path.join(boot, f"initrd.img-{version}"), "wb") as f:
            f.write(initrd if initrd is not None else f"INITRD {version}\n".encode())

    def add_snapshot(self, num, type_="single", description="", date="2026-12-01 10:00:00",
                     kernel=None, vmlinuz=None, initrd=None):
        d = os.path.join(self.snapdir, str(num))
        os.makedirs(os.path.join(d, "snapshot", "etc"), exist_ok=True)
        with open(os.path.join(d, "info.xml"), "w") as f:
            f.write(f"<?xml version=\"1.0\"?>\n<snapshot>\n  <type>{type_}</type>\n  <num>{num}</num>\n"
                    f"  <date>{date}</date>\n  <description>{description}</description>\n"
                    "  <cleanup>number</cleanup>\n</snapshot>\n")
        if kernel:
            self.add_kernel(kernel, vmlinuz, initrd, where=os.path.join(d, "snapshot", "boot"))

    def add_core(self, efi=b"MZ fake Portals Core", apps=None, system=None, startup=b"ver\n"):
        """Install a fake package portals-core (/usr/lib/portals/core)."""
        d = self.core_dir
        os.makedirs(os.path.join(d, "apps"), exist_ok=True)
        os.makedirs(os.path.join(d, "system"), exist_ok=True)
        with open(os.path.join(d, "BOOTX64.EFI"), "wb") as f:
            f.write(efi)
        for sub, files in (("apps", apps if apps is not None else {"hello.exe": b"MZ hello"}),
                           ("system", system if system is not None else {"sysdll.dll": b"MZ sysdll"})):
            for name, data in files.items():
                with open(os.path.join(d, sub, name), "wb") as f:
                    f.write(data)
        if startup is not None:
            with open(os.path.join(d, "STARTUP.TXT"), "wb") as f:
                f.write(startup)

    def remove_core_package(self):
        import shutil
        shutil.rmtree(self.core_dir, ignore_errors=True)

    def system(self, **kw):
        kw.setdefault("core_dir", self.core_dir)
        return bootmgr.System(root=self.root, esp=self.esp, efi_binary=self.efi_binary,
                              snapdir=self.snapdir, **kw)

    @contextlib.contextmanager
    def path(self):
        env = {"PATH": self.bin + os.pathsep + os.environ.get("PATH", ""),
               "FAKE_EFI_STATE": self.state, "FAKE_CALLS": self.calls_log}
        with mock.patch.dict(os.environ, env):
            yield

    def efi(self):
        with open(self.state) as f:
            return json.load(f)

    def calls(self):
        with open(self.calls_log) as f:
            return f.read().splitlines()

    def tree(self, top=None):
        """{relative path: bytes} of everything under top (default: base)."""
        top = top or self.base
        out = {}
        for dirpath, _dirs, files in os.walk(top):
            for name in files:
                full = os.path.join(dirpath, name)
                with open(full, "rb") as f:
                    out[os.path.relpath(full, top)] = f.read()
        return out
