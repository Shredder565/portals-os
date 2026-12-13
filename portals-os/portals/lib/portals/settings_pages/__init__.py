"""Settings pages that replace KDE System Settings, Windows 11 style.

Each module reads and changes the system through settings_pages.backend
(one injectable command runner), always off the UI thread."""
import socket

from PySide6.QtWidgets import QHBoxLayout, QVBoxLayout

from .. import ui
from .accounts import AccountsPage
from .bluetooth import BluetoothPage
from .common import Page, icon_label
from .display import DisplayPage
from .mouse import MousePage
from .network import NetworkPage
from .power import PowerPage
from .sound import SoundPage
from .timelang import TimeLanguagePage

__all__ = ["AccountsPage", "BluetoothPage", "DisplayPage", "MousePage", "NetworkPage",
           "PowerPage", "SoundPage", "SystemPage", "TimeLanguagePage"]


class SystemPage(Page):
    """System: the computer's name, and links to its sub-pages."""
    LINKS = [("display", "Display", "Monitors, resolution, scale, night light",
              ("video-display", "computer")),
             ("sound", "Sound", "Volume levels, output, input, sound devices",
              ("audio-speakers", "audio-card")),
             ("power", "Power & battery", "Power mode, screen and sleep, battery",
              ("battery-good", "preferences-system-power")),
             ("about", "About", "Device specifications, Portals version",
              ("help-about", "dialog-information"))]

    def __init__(self, os_name=""):
        super().__init__("System")
        card, v = self.card()
        h = QHBoxLayout()
        h.setSpacing(16)
        h.addWidget(icon_label("computer", "video-display", 48, card))
        col = QVBoxLayout()
        col.setSpacing(0)
        self.host = ui.heading(socket.gethostname(), 1.3, parent=card)
        col.addWidget(self.host)
        if os_name:
            col.addWidget(ui.muted_label(os_name, card))
        h.addLayout(col, 1)
        v.addLayout(h)
        g = self.group()
        self.links = {}
        for key, title, desc, icon in self.LINKS:
            self.links[key] = self.link(g, title, desc, lambda k=key: self.navigate(k), icon=icon)
        self.finish()
