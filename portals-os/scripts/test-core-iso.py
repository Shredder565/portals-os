#!/usr/bin/env python3
"""Test config/hooks/normal/9080-portals-core-uefi.hook.binary without live-build.

    scripts/test-core-iso.py [--core DIR] [--no-qemu] [--keep]

1. Makes a mock live-build tree: binary/ with boot/grub/grub.cfg (like
   live-build's: live entries, then a "Utilities" submenu), boot/grub/efi.img
   (FAT: efi/boot/bootx64.efi + a stub grub.cfg, as lb binary_grub-efi makes
   it), .disk/info; chroot/usr/lib/portals/core as the portals-core package
   installs it (from --core, default core/out made by core/build.sh).
2. Runs the hook there (twice: it must not add a second entry) and checks the
   GRUB entry and /EFI/PortalsCore/BOOTX64.EFI: Core with its files inside.
3. If grub-mkimage (grub-efi-amd64-bin), xorriso, QEMU and OVMF are there:
   builds a small UEFI ISO the way live-build does (El Torito efi.img,
   -isohybrid-gpt-basdat) with a real GRUB, boots it in QEMU + OVMF as a CD
   and as a USB stick (the same image as a disk), picks the Portals Core entry
   with the keyboard (QEMU sendkey) and checks the serial log: the Portals
   Core banner, the programs it carries, STARTUP.TXT's hello.exe, the
   desktop.

Prints PASS/FAIL/SKIP lines; exit status 1 on any failure.
"""
import argparse
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOOK = os.path.join(ROOT, "config", "hooks", "normal", "9080-portals-core-uefi.hook.binary")
OVMF_CODE = os.environ.get("OVMF_CODE", "/usr/share/OVMF/OVMF_CODE_4M.fd")
OVMF_VARS = os.environ.get("OVMF_VARS", "/usr/share/OVMF/OVMF_VARS_4M.fd")
GRUB_MODS = "/usr/lib/grub/x86_64-efi"
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b[()][0-9A-Za-z]|\x1b[=>c]")
TITLE = "Portals Core (preview, our own OS)"

# The parts of live-build's boot/grub/grub.cfg that matter here.
MOCK_GRUB_CFG = """\
source /boot/grub/config.cfg

# Live boot
menuentry "Portals Live" --hotkey=l {
	linux	/live/vmlinuz boot=live components quiet splash
	initrd	/live/initrd.img
}
menuentry "Portals Live (fail-safe mode)" {
	linux	/live/vmlinuz boot=live components memtest noapic noapm nodma nomce nosmp nosplash vga=788
	initrd	/live/initrd.img
}

submenu 'Utilities...' --hotkey=u {
	# Firmware setup (UEFI)
	if [ "${grub_platform}" = "efi" ]; then
		menuentry "UEFI Firmware Settings" {
			fwsetup
		}
	fi
}
"""
MOCK_CONFIG_CFG = "set timeout=60\nset default=0\n"
# The stub on efi.img / embedded in bootx64.efi (live-build's efi-image does the same).
STUB_CFG = """\
search --file --set=root /.disk/info
set prefix=($root)/boot/grub
configfile ($root)/boot/grub/grub.cfg
"""
GRUB_IMAGE_MODULES = ("part_gpt part_msdos fat iso9660 search search_fs_file configfile normal "
                      "chain echo test linux ls efi_gop all_video sleep").split()

results = []


def report(ok, name, detail=""):
    word = {True: "PASS", False: "FAIL", None: "SKIP"}[ok]
    results.append(ok)
    print(f"{word} {name}" + (f": {detail}" if detail else ""), flush=True)


def sh(*argv, **kw):
    return subprocess.run(argv, check=True, capture_output=True, text=True, **kw)


def core_package_tree(src, dest):
    """/usr/lib/portals/core as the portals-core package has it (core/build-core.yml)."""
    os.makedirs(os.path.join(dest, "apps"))
    os.makedirs(os.path.join(dest, "system"))
    shutil.copy(os.path.join(src, "BOOTX64.EFI"), dest)
    for sub in ("apps", "system"):
        d = os.path.join(src, sub)
        for name in sorted(os.listdir(d)) if os.path.isdir(d) else []:
            if name.lower().endswith((".exe", ".dll")):
                shutil.copy(os.path.join(d, name), os.path.join(dest, sub))
    startup = os.path.join(src, "STARTUP.TXT")
    if not os.path.isfile(startup):
        startup = os.path.join(ROOT, "core", "tests", "STARTUP.TXT")
    shutil.copy(startup, os.path.join(dest, "STARTUP.TXT"))


def make_tree(work, core_src, have_grub):
    binary = os.path.join(work, "binary")
    grubdir = os.path.join(binary, "boot", "grub")
    os.makedirs(grubdir)
    os.makedirs(os.path.join(binary, ".disk"))
    with open(os.path.join(binary, ".disk", "info"), "w") as f:
        f.write("Portals test ISO\n")
    with open(os.path.join(grubdir, "grub.cfg"), "w") as f:
        f.write(MOCK_GRUB_CFG)
    with open(os.path.join(grubdir, "config.cfg"), "w") as f:
        f.write(MOCK_CONFIG_CFG)
    os.makedirs(os.path.join(binary, "live"))
    for name in ("vmlinuz", "initrd.img"):
        with open(os.path.join(binary, "live", name), "wb") as f:
            f.write(b"not a real kernel\n")
    # GRUB for UEFI: a real one when grub-mkimage is there, else a stand-in.
    efi_boot = os.path.join(work, "bootx64.efi")
    if have_grub:
        stub = os.path.join(work, "stub.cfg")
        with open(stub, "w") as f:
            f.write(STUB_CFG)
        sh("grub-mkimage", "-O", "x86_64-efi", "-p", "/boot/grub", "-c", stub, "-o", efi_boot,
           *GRUB_IMAGE_MODULES)
        shutil.copytree(GRUB_MODS, os.path.join(grubdir, "x86_64-efi"),
                        ignore=shutil.ignore_patterns("*.img", "*.efi", "*.module", "*.image"))
    else:
        with open(efi_boot, "wb") as f:
            f.write(b"MZ stand-in for grub\n")
    os.makedirs(os.path.join(binary, "EFI", "boot"))
    shutil.copy(efi_boot, os.path.join(binary, "EFI", "boot", "bootx64.efi"))
    # efi.img like lb binary_grub-efi: efi/boot/bootx64.efi + boot/grub/grub.cfg, small
    img = os.path.join(grubdir, "efi.img")
    size_kib = os.path.getsize(efi_boot) // 1024 + 256
    sh("mkfs.msdos", "-C", img, str(size_kib))
    sh("mmd", "-i", img, "::efi", "::efi/boot", "::boot", "::boot/grub")
    sh("mcopy", "-i", img, efi_boot, "::efi/boot/bootx64.efi")
    stubfile = os.path.join(work, "grub.cfg")
    with open(stubfile, "w") as f:
        f.write(STUB_CFG)
    sh("mcopy", "-i", img, stubfile, "::boot/grub/grub.cfg")
    os.makedirs(os.path.join(work, "core", "tools"))
    shutil.copy(os.path.join(ROOT, "core", "tools", "mklive.py"), os.path.join(work, "core", "tools"))
    core = os.path.join(work, "chroot", "usr", "lib", "portals", "core")
    core_package_tree(core_src, core)
    return binary, core


def run_hook(work, binary):
    env = dict(os.environ, PORTALS_BINARY=binary, PORTALS_TOP=work)
    return subprocess.run(["sh", HOOK], env=env, capture_output=True, text=True, cwd=work)


def check_tree(binary, core):
    cfg = open(os.path.join(binary, "boot", "grub", "grub.cfg")).read()
    n = cfg.count(f'menuentry "{TITLE}"')
    report(n == 1, "grub.cfg has one Portals Core entry", f"{n} entries")
    i_core, i_live, i_sub = cfg.find(TITLE), cfg.find('menuentry "Portals Live (fail-safe'), cfg.find("submenu ")
    report(i_live < i_core < i_sub, "entry after the live entries, before the Utilities submenu")
    block = cfg[cfg.rfind("if [", 0, i_core):cfg.find("\nfi\n", i_core) + 4]
    ok = ('if [ "${grub_platform}" = "efi" ]; then' in block
          and "chainloader /EFI/PortalsCore/BOOTX64.EFI" in block)
    report(ok, "entry is UEFI only and chainloads /EFI/PortalsCore/BOOTX64.EFI", block.replace("\n", " | ")[:160])
    with open(os.path.join(binary, "EFI", "PortalsCore", "BOOTX64.EFI"), "rb") as f:
        inside = live_files(f.read())
    want = {f"APPS/{n}": os.path.join(core, "apps", n) for n in os.listdir(os.path.join(core, "apps"))}
    want.update({f"SYSTEM/{n}": os.path.join(core, "system", n) for n in os.listdir(os.path.join(core, "system"))})
    want["SYSTEM/core.efi"] = os.path.join(core, "BOOTX64.EFI")
    wrong = []
    for name, path in want.items():
        with open(path, "rb") as f:
            if inside.get(name.lower()) != f.read():
                wrong.append(name)
    report(not wrong, f"the core holds its {len(want)} files, byte for byte", f"wrong or missing: {wrong[:5]}" if wrong else "")
    startup = inside.get("startup.txt", b"")
    report(startup.endswith(b"desktop\r\n"), "STARTUP.TXT inside starts the desktop")
    img = os.path.join(binary, "boot", "grub", "efi.img")
    listing = subprocess.run(["mdir", "-/", "-b", "-i", img, "::"], capture_output=True, text=True).stdout.lower()
    report("bootx64.efi" in listing and "portals" not in listing, "efi.img is as live-build made it")


def live_files(pe):
    """The files core/tools/mklive.py put into the section .live: name in lower case without PORTALS/ -> content."""
    nt = struct.unpack_from("<I", pe, 0x3C)[0]
    count, optional = struct.unpack_from("<H", pe, nt + 6)[0], struct.unpack_from("<H", pe, nt + 20)[0]
    for k in range(count):
        at = nt + 24 + optional + 40 * k
        if pe[at:at + 8].rstrip(b"\0") == b".live":
            raw = struct.unpack_from("<I", pe, at + 20)[0]
            break
    else:
        return {}
    out = {}
    for k in range(struct.unpack_from("<Q", pe, raw + 8)[0]):
        name, size, at = struct.unpack_from("<64sQQ", pe, raw + 16 + 80 * k)
        name = name.rstrip(b"\0").decode().lower().replace("\\", "/")
        out[name.removeprefix("/portals/")] = pe[raw + at:raw + at + size]
    return out


# ------------------------------------------------------------------ QEMU ---
class VM:
    def __init__(self, work, name, iso, as_cd):
        self.work, self.name = work, name
        self.monitor_path = os.path.join(work, f"{name}.monitor")
        self.vars = os.path.join(work, f"{name}.vars.fd")
        shutil.copy(OVMF_VARS, self.vars)
        drive = (["-drive", f"file={iso},media=cdrom,format=raw,readonly=on"] if as_cd
                 else ["-drive", f"file={iso},format=raw,if=none,id=stick,readonly=on",
                       "-device", "qemu-xhci", "-device", "usb-storage,drive=stick"])
        accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
        self.argv = ["qemu-system-x86_64", "-machine", "q35", "-m", "1G", *accel,
                     "-drive", f"if=pflash,format=raw,readonly=on,file={OVMF_CODE}",
                     "-drive", f"if=pflash,format=raw,file={self.vars}", *drive,
                     "-net", "none", "-display", "none", "-no-reboot", "-serial", "stdio",
                     "-monitor", f"unix:{self.monitor_path},server,nowait"]
        self.raw = b""
        self.lock = threading.Lock()
        self.proc = None

    def start(self):
        self.proc = subprocess.Popen(self.argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        while True:
            chunk = self.proc.stdout.read1(4096)
            if not chunk:
                return
            with self.lock:
                self.raw += chunk

    @property
    def text(self):
        with self.lock:
            raw = self.raw
        return ANSI.sub("", raw.decode("utf-8", "replace")).replace("\r", "")

    def wait_for(self, needle, timeout=120):
        end = time.time() + timeout
        while time.time() < end:
            if needle in self.text:
                return
            if self.proc.poll() is not None:
                time.sleep(0.3)
                if needle in self.text:
                    return
                raise AssertionError(f"QEMU exited before {needle!r}")
            time.sleep(0.1)
        raise AssertionError(f"{needle!r} did not appear within {timeout}s")

    def sendkey(self, key):
        for _ in range(50):
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(self.monitor_path)
                break
            except OSError:
                time.sleep(0.1)
        with s:
            s.settimeout(2)
            try:
                s.recv(4096)
            except socket.timeout:
                pass
            s.sendall(f"sendkey {key}\n".encode())
            time.sleep(0.3)

    def send(self, data):
        self.proc.stdin.write(data)
        self.proc.stdin.flush()

    def kill(self):
        if self.proc and self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        with open(os.path.join(self.work, f"{self.name}.serial.log"), "w") as f:
            f.write(self.text)


def boot_iso(work, iso, as_cd):
    name = "cd" if as_cd else "usb"
    vm = VM(work, name, iso, as_cd)
    start = time.time()
    try:
        vm.start()
        vm.wait_for(TITLE, 120)                    # GRUB's menu (on the serial console too)
        time.sleep(1)
        vm.sendkey("down")                         # Portals Live (fail-safe mode)
        vm.sendkey("down")                         # Portals Core
        vm.sendkey("ret")
        vm.wait_for("Starting Portals Core (preview)", 60)
        vm.wait_for("Core 0.", 120)               # the banner
        vm.wait_for("[portals] RAM disk:", 120)
        m = re.search(r"\[portals\] RAM disk: (\d+) files", vm.text)
        assert m and int(m.group(1)) > 3, "no programs: Core did not find \\PORTALS\\APPS"
        vm.wait_for("RESULT hello OK", 120)        # \PORTALS\STARTUP.TXT ran hello.exe
        vm.wait_for("[explorer] shell ready", 180)
        report(True, f"QEMU {name}: GRUB menu -> {TITLE}",
               f"banner, RAM disk {m.group(1)} files, hello.exe ran, desktop ({time.time() - start:.0f}s)")
    except Exception as e:  # noqa: BLE001
        report(False, f"QEMU {name}: GRUB menu -> {TITLE}", str(e))
        print("---- serial (last 1500 chars) ----\n" + vm.text[-1500:] + "\n----")
    finally:
        vm.kill()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--core", default=os.path.join(ROOT, "core", "out"),
                    help="folder with BOOTX64.EFI, apps/, system/ (default: core/out)")
    ap.add_argument("--no-qemu", action="store_true")
    ap.add_argument("--keep", action="store_true", help="keep the work folder")
    a = ap.parse_args()
    if not os.path.isfile(os.path.join(a.core, "BOOTX64.EFI")):
        print(f"test-core-iso: {a.core}/BOOTX64.EFI missing: run core/build.sh first")
        return 1
    for tool in ("mkfs.msdos", "mcopy", "mdir"):
        if not shutil.which(tool):
            print(f"test-core-iso: missing {tool} (apt-get install dosfstools mtools)")
            return 1
    if shutil.which("shellcheck"):
        r = subprocess.run(["shellcheck", "-s", "sh", HOOK], capture_output=True, text=True)
        report(r.returncode == 0, "shellcheck", r.stdout.strip()[:300])
    else:
        report(None, "shellcheck", "not installed")

    have_grub = bool(shutil.which("grub-mkimage")) and os.path.isdir(GRUB_MODS)
    work = tempfile.mkdtemp(prefix="portals-core-iso-")
    try:
        binary, core = make_tree(work, a.core, have_grub)
        r = run_hook(work, binary)
        report(r.returncode == 0, "hook runs", (r.stdout + r.stderr).strip().replace("\n", " | ")[:300])
        r = run_hook(work, binary)
        report(r.returncode == 0 and "already has Portals Core" in r.stdout, "hook runs twice")
        check_tree(binary, core)
        # Without Portals Core (no package): nothing changes.
        empty = os.path.join(work, "nocore")
        os.makedirs(os.path.join(empty, "binary", "boot", "grub"))
        with open(os.path.join(empty, "binary", "boot", "grub", "grub.cfg"), "w") as f:
            f.write(MOCK_GRUB_CFG)
        r = run_hook(empty, os.path.join(empty, "binary"))
        with open(os.path.join(empty, "binary", "boot", "grub", "grub.cfg")) as f:
            report(r.returncode == 0 and f.read() == MOCK_GRUB_CFG, "no portals-core package: unchanged")

        missing = [t for t in ("xorriso", "qemu-system-x86_64") if not shutil.which(t)]
        if not have_grub:
            missing.append("grub-mkimage + /usr/lib/grub/x86_64-efi (grub-efi-amd64-bin)")
        if not (os.path.isfile(OVMF_CODE) and os.path.isfile(OVMF_VARS)):
            missing.append("OVMF")
        if a.no_qemu or missing:
            report(None, "QEMU boot", "--no-qemu" if a.no_qemu else "missing " + ", ".join(missing))
        else:
            iso = os.path.join(work, "test.iso")
            sh("xorriso", "-as", "mkisofs", "-R", "-r", "-J", "-joliet-long", "-l", "-iso-level", "3",
               "-V", "PORTALS", "-o", iso, "-e", "boot/grub/efi.img", "-no-emul-boot",
               "-isohybrid-gpt-basdat", binary)
            report(True, "test ISO built", f"{os.path.getsize(iso) // 1024} KiB")
            boot_iso(work, iso, as_cd=True)
            boot_iso(work, iso, as_cd=False)
    finally:
        if a.keep:
            print(f"work folder: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)
    failed = results.count(False)
    print("== all passed" if not failed else f"== {failed} FAILED")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
