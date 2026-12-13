"""The volume / brightness on-screen display (Windows 11: a small pill
above the taskbar, bottom centre, for ~2 s).

`portals shell --osd ACTION` (org.portals.Shell.Osd) triggers it; the
compositor binds the media keys to that:

    XF86AudioRaiseVolume   portals shell --osd volume-up
    XF86AudioLowerVolume   portals shell --osd volume-down
    XF86AudioMute          portals shell --osd volume-mute
    XF86MonBrightnessUp    portals shell --osd brightness-up
    XF86MonBrightnessDown  portals shell --osd brightness-down

The -up/-down/-mute actions change the value through Quick Settings'
backend (wpctl / logind SetBrightness, the same as its sliders); "volume"
and "brightness" only show the current value (when something else changed
it).
"""
from PySide6.QtCore import Property, QObject, QTimer, Signal, Slot

from . import quicksettings as Q

VOLUME_STEP = 5
BRIGHTNESS_STEP = 5            # percent


class Osd(QObject):
    changed = Signal()
    shownChanged = Signal()

    def __init__(self, quick, parent=None, timeout=2000):
        super().__init__(parent)
        self.quick = quick
        self.kind = "volume"
        self._shown = False
        self._brightness = 0
        self.timer = QTimer(self, singleShot=True, interval=timeout)
        self.timer.timeout.connect(self.hide)
        quick.changed.connect(self.changed)

    def _value(self):
        if self.kind == "brightness":
            return self._brightness
        return self.quick.volumePercent

    def _icon(self):
        if self.kind == "brightness":
            return "video-display-brightness"
        return self.quick.volumeIcon

    shown = Property(bool, lambda self: self._shown, notify=shownChanged)
    osdKind = Property(str, lambda self: self.kind, notify=changed)
    value = Property(int, _value, notify=changed)
    muted = Property(bool, lambda self: self.kind == "volume" and self.quick.muted, notify=changed)
    icon = Property(str, _icon, notify=changed)
    available = Property(bool, lambda self: self.quick.hasSink if self.kind == "volume"
                         else bool(self._display()), notify=changed)

    # ---- brightness (first backlight, as Quick Settings' slider)
    def _display(self):
        rows = Q.backlights(self.quick.sysfs["backlight"])
        return rows[0] if rows else None

    def _read_brightness(self):
        d = self._display()
        if d and d["maxBrightness"] > 0:
            self._brightness = round(d["brightness"] * 100 / d["maxBrightness"])
        return d

    def _step_brightness(self, delta):
        d = self._read_brightness()
        if not d:
            return
        pct = max(1 if delta < 0 else 0, min(100, self._brightness + delta))
        self._brightness = pct
        self.quick.setBrightness(d["displayName"], max(1, round(pct * d["maxBrightness"] / 100)))

    # ---- actions
    @Slot(str)
    def trigger(self, action):
        q = self.quick
        if action.startswith("volume"):
            self.kind = "volume"
            if action == "volume-up":
                q.setVolumePercent(q.volumePercent + VOLUME_STEP)      # (unmutes, like Windows)
            elif action == "volume-down":
                q.setVolumePercent(q.volumePercent - VOLUME_STEP)
            elif action == "volume-mute":
                q.toggleMute()
            else:
                q.refresh_panel()
        elif action.startswith("brightness"):
            self.kind = "brightness"
            if action == "brightness-up":
                self._step_brightness(BRIGHTNESS_STEP)
            elif action == "brightness-down":
                self._step_brightness(-BRIGHTNESS_STEP)
            else:
                self._read_brightness()
        else:
            return
        self.changed.emit()
        self.timer.start()
        if not self._shown:
            self._shown = True
            self.shownChanged.emit()

    @Slot()
    def hide(self):
        if self._shown:
            self._shown = False
            self.shownChanged.emit()
