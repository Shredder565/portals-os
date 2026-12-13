"""Radio switches (rfkill): Wi-Fi on/off and Airplane mode.

State is read from /sys/class/rfkill; changes are written to /dev/rfkill as
struct rfkill_event (RFKILL_OP_CHANGE_ALL for one radio type). /dev/rfkill
is also readable: every change (a hardware key too) arrives as an event."""
import os
import struct

TYPE_ALL, TYPE_WLAN, TYPE_BLUETOOTH, TYPE_WWAN = 0, 1, 2, 5
TYPES = {"wlan": TYPE_WLAN, "bluetooth": TYPE_BLUETOOTH, "wwan": TYPE_WWAN}
OP_CHANGE_ALL = 3
EVENT = struct.Struct("=IBBBB")   # idx, type, op, soft, hard (the kernel may add bytes)
WIRELESS = ("wlan", "bluetooth", "wwan")


def change_all(kind, block):
    return EVENT.pack(0, kind, OP_CHANGE_ALL, 1 if block else 0, 0)


def read_switches(sysdir):
    """[{name, type, soft, hard}] from /sys/class/rfkill."""
    out = []
    try:
        names = sorted(os.listdir(sysdir))
    except OSError:
        return out
    for n in names:
        d = os.path.join(sysdir, n)

        def get(key, d=d):
            try:
                with open(os.path.join(d, key)) as f:
                    return f.read().strip()
            except OSError:
                return ""
        out.append({"name": get("name"), "type": get("type"), "soft": get("soft") == "1",
                    "hard": get("hard") == "1"})
    return out


def summary(switches):
    """{wifi_on, wifi_hw, airplane} for the status."""
    wlan = [s for s in switches if s["type"] == "wlan"]
    radios = [s for s in switches if s["type"] in WIRELESS]
    return {"wifi_on": bool(wlan) and not any(s["soft"] or s["hard"] for s in wlan),
            "wifi_hw": not any(s["hard"] for s in wlan),
            "airplane": bool(radios) and all(s["soft"] or s["hard"] for s in radios)}


def set_block(dev, kind, block):
    fd = os.open(dev, os.O_WRONLY | os.O_CLOEXEC)
    try:
        os.write(fd, change_all(kind, block))
    finally:
        os.close(fd)


def set_airplane(dev, on):
    """Airplane mode: every radio off (on=True) or on again."""
    set_block(dev, TYPE_ALL, on)


class Watch:
    """/dev/rfkill opened for reading: fileno() becomes readable on changes."""

    def __init__(self, dev):
        self.fd = os.open(dev, os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC)

    def fileno(self):
        return self.fd

    def drain(self):
        try:
            while os.read(self.fd, 64):
                pass
        except BlockingIOError:
            pass

    def close(self):
        os.close(self.fd)
