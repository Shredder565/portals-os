"""Bluetooth & devices > Mouse & keyboard.

Pointer devices are KWin's (Plasma 6, Wayland): each is a D-Bus object
/org/kde/KWin/InputDevice/<sysname> (interface org.kde.KWin.InputDevice) with
writable properties pointerAcceleration (-1..1), leftHanded and naturalScroll.
Setting them applies at once, and KWin saves them to kcminputrc
([Libinput][vendor][product][name]) itself, exactly as the KDE mouse module does.

Key repeat lives in kcminputrc [Keyboard] RepeatDelay (ms) / RepeatRate (per
second); KWin is told to reload after writing."""
from PySide6.QtCore import Qt
from PySide6.QtWidgets import QComboBox, QLabel, QSlider

from . import backend
from .common import Debounce, Page

KWIN = "org.kde.KWin"
DEV_PATH = "/org/kde/KWin/InputDevice"
DEV_IFACE = "org.kde.KWin.InputDevice"


def list_devices():
    names = backend.dbus_get(KWIN, DEV_PATH, "org.kde.KWin.InputDeviceManager",
                             "devicesSysNames") or []
    devs = []
    for n in names:
        try:
            data = backend.dbus_call(KWIN, f"{DEV_PATH}/{n}", "org.freedesktop.DBus.Properties",
                                     "GetAll", "s", DEV_IFACE)
        except backend.CommandError:
            continue
        props = {k: backend.unvariant(v) for k, v in (data[0] if data else {}).items()}
        props["sysName"] = n
        devs.append(props)
    return devs


def pointer_devices(devs):
    mice = [d for d in devs if d.get("pointer") and not d.get("touchpad")]
    return mice or [d for d in devs if d.get("pointer")]


def read_state():
    st = {"error": "", "mice": None, "keyboard": None}
    if not backend.which("busctl"):
        st["error"] = "Mouse settings aren't available: busctl is not installed."
    else:
        try:
            st["mice"] = pointer_devices(list_devices())
        except (backend.CommandError, ValueError):
            st["error"] = "Mouse settings are available while the Portals desktop is running."
    if backend.which("kwriteconfig6"):
        st["keyboard"] = {
            "delay": backend.kread_int("kcminputrc", "Keyboard", "RepeatDelay", 600),
            "rate": backend.kread_int("kcminputrc", "Keyboard", "RepeatRate", 25),
        }
    return st


SUPPORT = {"pointerAcceleration": "supportsPointerAcceleration",
           "leftHanded": "supportsLeftHanded", "naturalScroll": "supportsNaturalScroll"}


def set_pointer(devices, prop, value):
    sig = "d" if prop == "pointerAcceleration" else "b"
    done = 0
    for d in devices:
        if d.get(SUPPORT[prop], True) is False:
            continue
        backend.dbus_set(KWIN, f"{DEV_PATH}/{d['sysName']}", DEV_IFACE, prop, sig,
                         f"{value:.2f}" if sig == "d" else bool(value))
        done += 1
    if not done:
        raise backend.CommandError("Your mouse doesn't support this setting.")


def set_repeat(delay=None, rate=None):
    if delay is not None:
        backend.kwrite("kcminputrc", "Keyboard", "RepeatDelay", int(delay))
    if rate is not None:
        backend.kwrite("kcminputrc", "Keyboard", "RepeatRate", int(rate))
    backend.kwin_reconfigure()


def delay_to_slider(ms):
    return max(0, min(8, round((1000 - ms) / 100)))


def slider_to_delay(v):
    return 1000 - 100 * v


class MousePage(Page):
    def __init__(self):
        super().__init__("Mouse & keyboard")
        self.notice_bar()
        self.state = None
        self._filling = False
        self.mouse_title = self.section("Mouse")
        g = self.mouse_group = self.group()
        self.primary = QComboBox()
        self.primary.addItem("Left", False)
        self.primary.addItem("Right", True)
        self.primary.activated.connect(lambda _i: self.change("leftHanded",
                                                              self.primary.currentData()))
        self.row(g, "Primary mouse button", "", self.primary,
                 icon=("input-mouse", "preferences-desktop-mouse"))
        self.speed = QSlider(Qt.Orientation.Horizontal)
        self.speed.setRange(-10, 10)
        self.speed.setMinimumWidth(220)
        self.speed.setAccessibleName("Mouse pointer speed")
        self._speed_later = Debounce(self, lambda v: self.change("pointerAcceleration", v / 10),
                                     300)
        self.speed.valueChanged.connect(lambda v: None if self._filling else self._speed_later(v))
        self.row(g, "Mouse pointer speed", "", self.speed,
                 icon=("transform-move", "input-mouse"))
        self.scroll = QComboBox()
        self.scroll.addItem("Down motion scrolls down", False)
        self.scroll.addItem("Down motion scrolls up", True)
        self.scroll.activated.connect(lambda _i: self.change("naturalScroll",
                                                             self.scroll.currentData()))
        self.row(g, "Scrolling direction", "", self.scroll,
                 icon=("transform-scale", "input-mouse"))

        self.kb_title = self.section("Keyboard")
        g = self.kb_group = self.group()
        self.delay = QSlider(Qt.Orientation.Horizontal)
        self.delay.setRange(0, 8)
        self.delay.setMinimumWidth(200)
        self.delay.setAccessibleName("Repeat delay")
        self.rate = QSlider(Qt.Orientation.Horizontal)
        self.rate.setRange(5, 50)
        self.rate.setMinimumWidth(200)
        self.rate.setAccessibleName("Repeat rate")
        self._delay_later = Debounce(self, lambda v: self.act(set_repeat,
                                                              delay=slider_to_delay(v)), 400)
        self._rate_later = Debounce(self, lambda v: self.act(set_repeat, rate=v), 400)
        self.delay.valueChanged.connect(lambda v: None if self._filling else self._delay_later(v))
        self.rate.valueChanged.connect(lambda v: None if self._filling else self._rate_later(v))
        self.row(g, "Repeat delay", "How long to hold a key before it repeats",
                 QLabel("Long"), self.delay, QLabel("Short"),
                 icon=("input-keyboard", "preferences-desktop-keyboard"))
        self.row(g, "Repeat rate", "How fast a held key repeats", QLabel("Slow"), self.rate,
                 QLabel("Fast"), icon=("input-keyboard", "preferences-desktop-keyboard"))
        self.finish()
        self.loaded = False

    def refresh(self):
        self.background(read_state, done=self.fill)

    def fill(self, st):
        self.state = st
        self._filling = True
        try:
            mice = st.get("mice")
            if st.get("error"):
                self.status(st["error"])
            elif mice == []:
                self.status("No mouse was found.")
            else:
                self.status("")
            for w in (self.primary, self.speed, self.scroll):
                w.setEnabled(bool(mice))
            if mice:
                d = mice[0]
                self.primary.setCurrentIndex(1 if d.get("leftHanded") else 0)
                self.speed.setValue(int(round(float(d.get("pointerAcceleration") or 0) * 10)))
                self.scroll.setCurrentIndex(1 if d.get("naturalScroll") else 0)
            kb = st.get("keyboard")
            self.kb_title.setVisible(kb is not None)
            self.kb_group.parentWidget().setVisible(kb is not None)
            if kb:
                self.delay.setValue(delay_to_slider(kb["delay"]))
                self.rate.setValue(max(5, min(50, kb["rate"])))
        finally:
            self._filling = False
        self.loaded = True

    def change(self, prop, value):
        if self._filling or not (self.state or {}).get("mice"):
            return
        self.act(set_pointer, self.state["mice"], prop, value)
