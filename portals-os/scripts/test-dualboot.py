#!/usr/bin/env python3
"""Install Portals next to a (pretend) Windows, from the ISO, and start both. Needs KVM
(or patience: PORTALS_TEST_ACCEL=tcg PORTALS_TEST_SLOW=8 waits eight times longer).

    sudo scripts/test-dualboot.py ISO WORKDIR

1. A 64 GB disk as Windows Setup leaves it after "Shrink Volume": EFI partition with a boot manager (a stand-in:
   bootmgr/out/fakekernel.efi), C: (NTFS) with a file, unused space, a recovery partition at the end.
2. The live system installs Portals into the unused space, with the installer's own code and what its window would offer.
3. The computer starts from that disk: "Choose an operating system"; nobody chooses: Portals comes up to its sign-in screen.
4. Again, choosing Windows.
5. Every Windows partition is byte for byte what it was.
PASS/FAIL lines (also as GitHub annotations); exit status 1 on a failure."""
import hashlib
import os
import re
import shutil
import socket
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CODE = "/usr/share/OVMF/OVMF_CODE_4M.fd"
MIB = 1 << 20
PARTS = ((1, 260), (261, 16), (277, 12000), (64700, 800))       # MiB: start, size
DISK_MIB = 65536
ACCEL = os.environ.get("PORTALS_TEST_ACCEL", "kvm")
SLOW = float(os.environ.get("PORTALS_TEST_SLOW", "1"))
failed = []


def say(ok, text):
    print(("PASS " if ok else "FAIL ") + text, flush=True)
    if os.environ.get("GITHUB_ACTIONS"):
        print(f"::{'notice' if ok else 'error'} title=dual boot::{'PASS' if ok else 'FAIL'}: {text}", flush=True)
    if not ok:
        failed.append(text)
    return ok


def sh(*argv, **kw):
    return subprocess.run(argv, check=True, capture_output=True, text=True, **kw).stdout


def make_windows(img, work):
    with open(img, "wb") as f:
        f.truncate(DISK_MIB * MIB)
    types = (("C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "EFI system partition"),
             ("E3C9E316-0B5C-4DB8-817D-F92DF00215AE", "Microsoft reserved partition"),
             ("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", "Basic data partition"), ("DE94BBA4-06D1-4D40-A16A-BFD50179D6AC", ""))
    script = "label: gpt\n" + "".join(f'start={a}MiB, size={b}MiB, type={t}, name="{n}"\n' for (a, b), (t, n) in zip(PARTS, types))
    sh("sfdisk", img, input=script)
    esp = os.path.join(work, "esp")
    sh("mkfs.fat", "-C", "-F", "32", "-n", "SYSTEM", esp, str(PARTS[0][1] * 1024))
    sh("mmd", "-i", esp, "::/EFI", "::/EFI/Microsoft", "::/EFI/Microsoft/Boot", "::/EFI/Boot")
    for name in ("Microsoft/Boot/bootmgfw.efi", "Boot/bootx64.efi"):
        sh("mcopy", "-i", esp, os.path.join(ROOT, "bootmgr", "out", "fakekernel.efi"), "::/EFI/" + name)
    c = os.path.join(work, "c")
    with open(c, "wb") as f:
        f.truncate(PARTS[2][1] * MIB)
    sh("mkntfs", "-F", "-Q", "-q", "-L", "Windows", c)
    with open(os.path.join(work, "photo"), "wb") as f:
        f.write(os.urandom(5 * MIB))
    sh("ntfscp", "-q", c, os.path.join(work, "photo"), "photo.jpg")
    for f, k in ((esp, 0), (c, 2)):
        sh("dd", f"if={f}", f"of={img}", "bs=1M", f"seek={PARTS[k][0]}", "conv=notrunc,sparse")
        os.remove(f)


def sums(img):
    out = []
    with open(img, "rb") as f:
        for start, size in PARTS:
            f.seek(start * MIB)
            h = hashlib.sha256()
            for _ in range(size):
                h.update(f.read(MIB))
            out.append(h.hexdigest())
    return out


class VM:
    def __init__(self, work, img, iso=None):
        if os.path.exists(f"{work}/mon"):
            os.remove(f"{work}/mon")
        self.work = work
        self.q = subprocess.Popen(
            ["qemu-system-x86_64", "-S", "-machine", "q35,accel=" + ACCEL, "-cpu", "host" if ACCEL == "kvm" else "max", "-m", "6144", "-smp", "4",
             "-drive", f"if=pflash,format=raw,readonly=on,file={CODE}", "-drive", f"if=pflash,format=raw,file={work}/vars.fd",
             "-device", "ich9-ahci,id=ahci", "-drive", f"if=none,id=d,format=raw,file={img}", "-device", "ide-hd,drive=d,bus=ahci.0",
             *(["-cdrom", iso, "-boot", "once=d"] if iso else []), "-vga", "std", "-nic", "user,model=e1000e", "-display", "none",
             "-serial", "stdio", "-monitor", f"unix:{work}/mon,server,nowait"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.raw = b""
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()
        time.sleep(2)
        self.m = socket.socket(socket.AF_UNIX)
        self.m.connect(f"{work}/mon")
        self.m.sendall(b"cont\n")         # only now: a fast computer shows the menu before anybody listens

    def read(self):
        """all the time, or the serial port loses text"""
        while chunk := self.q.stdout.read1(65536):
            self.raw += chunk

    @property
    def text(self):
        return re.sub(r"\x1b\[[0-9;?=]*[A-Za-z]", "", self.raw.decode("utf-8", "replace"))

    def wait(self, needle, t):
        end = time.time() + t * SLOW
        while time.time() < end:
            if self.q.poll() is not None:                       # off: what it said last still counts
                self.reader.join(5)
                break
            if re.search(needle, self.text):
                return True
            time.sleep(0.2)
        return bool(re.search(needle, self.text))

    def key(self, *names):
        for n in names:
            self.m.sendall(f"sendkey {n}\n".encode())
            time.sleep(0.5)

    def line(self, text):
        self.q.stdin.write((text + "\r").encode())
        self.q.stdin.flush()

    def picture(self, name):
        self.m.sendall(f"screendump {self.work}/{name}.ppm\n".encode())
        time.sleep(3)
        from PIL import Image
        im = Image.open(f"{self.work}/{name}.ppm").convert("RGB")
        im.save(f"{self.work}/{name}.png")
        return len(set(im.resize((64, 40)).getdata()))

    def off(self, t=120):
        """the power button; a hard stop if nobody listens"""
        try:
            self.m.sendall(b"system_powerdown\n")
        except OSError:                                     # it is off already
            pass
        try:
            self.q.wait(t * SLOW)
            return True
        except subprocess.TimeoutExpired:
            self.q.kill()
            self.q.wait()
            return False


INSTALL = r'''
import sys
sys.path.insert(0, "/usr/lib/portals")
from portals.osinstall import disks as D, plan as P, runner as R, choices as C
offers = D.offers(D.list_disks(), P.detect_firmware())
for d in offers: print("OFFER", C.describe_disk(d))
d = next(x for x in offers if x.mode == "alongside")
plan = P.Plan(disk=d.path, mode="alongside", free_start=d.free_start, free_size=d.free_size, first_part=d.next_part, windows=True,
              firmware=P.detect_firmware(), full_name="Test", username="test", password="test1234", source=P.detect_source())
seen = []
def progress(f, t):
    if t not in seen: seen.append(t); print("STEP", t, flush=True)
try:
    R.run_install(plan, on_progress=progress)
    print("INSTALL" + "ED OK", flush=True)
except Exception as e:
    print("INSTALL" + "FAILED", e, flush=True)
'''


def main():
    iso, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    os.makedirs(work, exist_ok=True)
    img = os.path.join(work, "disk.img")
    make_windows(img, work)
    before = sums(img)
    shutil.copy("/usr/share/OVMF/OVMF_VARS_4M.fd", f"{work}/vars.fd")

    vm = VM(work, img, iso)
    time.sleep(20 * SLOW)
    vm.key("ret")
    if not say(vm.wait("login:", 300), "the live system starts"):
        return 1
    vm.line("portals")
    vm.wait("assword:", 30)
    vm.line("live")
    vm.wait(r"\$ ", 60)
    vm.line("cat > /tmp/i.py <<'EOF'")
    for ln in INSTALL.strip().split("\n"):
        vm.line(ln)
        time.sleep(0.05)
    vm.line("EOF")
    time.sleep(1)
    vm.line("sudo -n python3 /tmp/i.py")
    vm.wait("INSTALLED OK|INSTALLFAILED.*\n|Error", 1500)
    offer = re.search(r"OFFER (\{.*?#free.*?\})", vm.text)
    say(bool(offer), "offered: " + (offer.group(1)[:200] if offer else "nothing next to Windows"))
    ok = say("INSTALLED OK" in vm.text, "installed next to Windows" if "INSTALLED OK" in vm.text else "install: " + vm.text[-700:])
    vm.line("sudo -n tail -5 /var/log/portals-install.log; sudo -n efibootmgr | cut -c1-90; echo SHO''WN")
    vm.wait("SHOWN", 30)
    order = [ln.strip() for ln in vm.text.split("\n") if re.match(r"\s*Boot(Order|[0-9A-F]{4}\*)", ln)]
    print("\n".join(order))
    vm.off()
    say(sums(img) == before, "no byte of a Windows partition changed")
    if not ok:
        return 1

    vm = VM(work, img)
    say(vm.wait("Choose an operating system", 90) and vm.wait("Start Windows", 10), "the start menu asks: Portals or Windows")
    print(vm.text[-1500:])
    vm.picture("menu")
    time.sleep(100 * SLOW)
    colours = vm.picture("portals")
    say(colours > 20, f"nobody chooses: Portals shows its sign-in screen ({colours} colours)")
    say(vm.off(), "Portals turns off by the power button")

    vm = VM(work, img)
    ok = vm.wait("Turn off your PC", 90)
    time.sleep(1)
    vm.key("down", "ret")
    say(ok and vm.wait("FAKEKERNEL entry=windows", 60), "Windows starts from the menu")
    print(vm.text[-800:])
    vm.off(10)
    esp = os.path.join(work, "espnew")
    t = [ln for ln in sh("sfdisk", "--dump", img).split("\n") if 'name="Portals EFI"' in ln][0]
    start, size = (int(re.search(k + r"=\s*(\d+)", t).group(1)) for k in ("start", "size"))
    sh("dd", f"if={img}", f"of={esp}", "bs=1M", f"skip={start // 2048}", f"count={size // 2048}")
    state = sh("mtype", "-i", esp, "::/EFI/Portals/state")
    say("tries=0" in state, "Portals had confirmed its start: " + " ".join(state.split("\n")[1:4]))
    free = re.search(r"([\d ]+) bytes free", sh("mdir", "-i", esp, "::/"))
    print("free on Portals' EFI partition:", free.group(1) if free else "?")
    say(sums(img) == before, "after all that, still no byte of a Windows partition changed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main() or (1 if failed else 0))
