"""System > Sound: output and input device, volume and mute (PipeWire's wpctl,
or the Portals sound service over the PulseAudio protocol once it is on)."""
import re

from PySide6.QtCore import QSize, Qt
from PySide6.QtWidgets import QComboBox, QLabel, QSlider, QToolButton

from .. import ui
from ..audio import control as pulse_control, portals_sound
from . import backend
from .common import Debounce, Page

SINK, SOURCE = "@DEFAULT_AUDIO_SINK@", "@DEFAULT_AUDIO_SOURCE@"
_NODE = re.compile(r"^(\*)?\s*(\d+)\.\s+(.*?)(?:\s+\[vol:\s*([\d.]+)(\s+MUTED)?\])?\s*$")


def parse_status(text):
    """wpctl status -> {"sinks": [...], "sources": [...]}; each
    {id, name, default, volume, muted} (volume/muted may be None)."""
    res = {"sinks": [], "sources": []}
    section = sub = None
    for raw in text.splitlines():
        line = raw.rstrip()
        if not line.strip():
            continue
        if not line[0].isspace() and line[0] not in "│├└":
            section, sub = line.strip(), None
            continue
        item = line.strip(" \t│├└─")
        if item.endswith(":") and not re.match(r"^\*?\s*\d+\.", item):
            sub = item[:-1].strip()
            continue
        if section != "Audio" or sub not in ("Sinks", "Sources"):
            continue
        m = _NODE.match(item)
        if not m:
            continue
        res[sub.lower()].append({
            "id": m.group(2), "name": m.group(3).strip(), "default": bool(m.group(1)),
            "volume": float(m.group(4)) if m.group(4) else None,
            "muted": bool(m.group(5))})
    return res


def parse_volume(text):
    """'Volume: 0.40 [MUTED]' -> (0.40, True)."""
    m = re.search(r"Volume:\s*([\d.]+)", text or "")
    return (float(m.group(1)) if m else None), "MUTED" in (text or "")


def read_state():
    if portals_sound():
        return pulse_control.read_state()
    if not backend.which("wpctl"):
        return {"error": "Sound settings aren't available: PipeWire (wpctl) is not installed."}
    try:
        st = parse_status(backend.out(["wpctl", "status"], timeout=10))
    except backend.CommandError as e:
        return {"error": f"Couldn't reach the sound service (PipeWire): {e}"}
    for key, target, nodes in (("out", SINK, st["sinks"]), ("in", SOURCE, st["sources"])):
        st[key] = (None, False)
        if nodes:
            r = backend.run(["wpctl", "get-volume", target], timeout=10)
            if r.ok:
                st[key] = parse_volume(r.out)
    return st


def set_default(node_id):
    if portals_sound():
        return pulse_control.set_default(node_id)
    backend.out(["wpctl", "set-default", str(node_id)])


def set_volume(target, value):
    if portals_sound():
        return pulse_control.set_volume(PULSE_TARGET[target], value)
    backend.out(["wpctl", "set-volume", target, f"{max(0.0, min(1.0, value)):.2f}"])


def set_mute(target, muted):
    if portals_sound():
        return pulse_control.set_mute(PULSE_TARGET[target], muted)
    backend.out(["wpctl", "set-mute", target, "1" if muted else "0"])


PULSE_TARGET = {SINK: pulse_control.SINK, SOURCE: pulse_control.SOURCE}


class _Channel:
    """Device chooser + volume row for one direction (output or input)."""

    def __init__(self, page, title, choose, target, icons):
        self.page, self.target, self.icons = page, target, icons
        self.title = page.section(title)
        self.group = page.group()
        self.devices = QComboBox()
        self.devices.setMinimumWidth(280)
        self.devices.setSizeAdjustPolicy(QComboBox.SizeAdjustPolicy.AdjustToContents)
        self.devices.activated.connect(self.choose)
        self.device_row = page.row(self.group, choose, "", self.devices, icon=icons[0])
        self.mute = QToolButton()
        self.mute.setCheckable(True)
        self.mute.setAutoRaise(True)
        self.mute.setIconSize(QSize(20, 20))
        self.mute.setAccessibleName("Mute")
        self.mute.clicked.connect(self.toggle_mute)
        self.slider = QSlider(Qt.Orientation.Horizontal)
        self.slider.setRange(0, 100)
        self.slider.setMinimumWidth(220)
        self.slider.setAccessibleName(f"{title} volume")
        self.value = QLabel("0")
        self.value.setMinimumWidth(30)
        self.value.setAlignment(Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
        self._later = Debounce(page, self.send_volume, 250)
        self.slider.valueChanged.connect(self.moved)
        self.volume_row = page.row(self.group, "Volume", "", self.mute, self.slider, self.value)
        self.filling = False

    def show(self, nodes, vol):
        self.filling = True
        try:
            vis = nodes is not None
            self.title.setVisible(vis)
            self.group.parentWidget().setVisible(vis)
            if not vis:
                return
            self.devices.clear()
            for n in nodes:
                self.devices.addItem(n["name"], n["id"])
            cur = next((i for i, n in enumerate(nodes) if n["default"]), 0)
            self.devices.setCurrentIndex(cur)
            self.devices.setEnabled(bool(nodes))
            if not nodes:
                self.devices.addItem("No devices found")
            level, muted = vol if vol else (None, False)
            self.volume_row.setVisible(bool(nodes) and level is not None)
            if level is not None:
                self.slider.setValue(int(round(min(level, 1.0) * 100)))
                self.value.setText(str(int(round(level * 100))))
            self.mute.setChecked(muted)
            self._mute_icon()
        finally:
            self.filling = False

    def _mute_icon(self):
        name = self.icons[2] if self.mute.isChecked() else self.icons[1]
        qi = ui.themed_icon(name, "audio-volume-medium")
        self.mute.setIcon(qi)
        if qi.isNull():
            self.mute.setText("Unmute" if self.mute.isChecked() else "Mute")
        self.mute.setToolTip("Unmute" if self.mute.isChecked() else "Mute")

    def choose(self, idx):
        nid = self.devices.itemData(idx)
        if nid is not None:
            self.page.act(set_default, nid)

    def moved(self, v):
        self.value.setText(str(v))
        if not self.filling:
            self._later(v)

    def send_volume(self, v):
        self.page.background(set_volume, self.target, v / 100.0)

    def toggle_mute(self, on):
        self._mute_icon()
        self.page.act(set_mute, self.target, on)


class SoundPage(Page):
    def __init__(self):
        super().__init__("Sound")
        self.notice_bar()
        self.output = _Channel(self, "Output", "Choose where to play sound", SINK,
                               (("audio-speakers", "audio-card"), "audio-volume-high",
                                "audio-volume-muted"))
        self.input = _Channel(self, "Input", "Choose a device for speaking or recording", SOURCE,
                              (("audio-input-microphone", "audio-card"), "audio-input-microphone",
                               "microphone-sensitivity-muted"))
        self.finish()
        self.loaded = False

    def refresh(self):
        self.background(read_state, done=self.fill)

    def fill(self, st):
        self.state = st
        err = st.get("error")
        if err:
            self.status(err, error=True)
            self.output.show(None, None)
            self.input.show(None, None)
        else:
            self.status("")
            self.output.show(st["sinks"], st.get("out"))
            self.input.show(st["sources"], st.get("in"))
        self.loaded = True
