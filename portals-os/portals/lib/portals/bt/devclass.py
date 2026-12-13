"""What kind of device is it? Icon names (freedesktop, as BlueZ gives them)
from the Class of Device (BR/EDR) or the GAP Appearance (LE)."""

KINDS = {"computer": "Computer", "phone": "Phone", "audio-headset": "Headset",
         "audio-headphones": "Headphones", "audio-card": "Speaker", "input-keyboard": "Keyboard",
         "input-mouse": "Mouse", "input-gaming": "Game controller", "input-tablet": "Pen",
         "printer": "Printer", "camera-photo": "Camera", "camera-video": "Camera",
         "video-display": "Display", "multimedia-player": "Media player",
         "network-wireless": "Network", "scanner": "Scanner"}


def class_icon(cls):
    major, minor = (cls >> 8) & 0x1F, (cls >> 2) & 0x3F
    if major == 0x01:
        return "computer"
    if major == 0x02:
        return "phone"
    if major == 0x03:
        return "network-wireless"
    if major == 0x04:
        if minor in (0x01, 0x02):
            return "audio-headset"
        if minor == 0x06:
            return "audio-headphones"
        if minor in (0x0B, 0x0C, 0x0D):
            return "camera-video"
        return "audio-card"
    if major == 0x05:
        sub = minor & 0x0F
        if minor >> 4 & 3 == 1 or minor >> 4 & 3 == 3:
            return "input-keyboard"
        if minor >> 4 & 3 == 2:
            return "input-tablet" if sub == 0x05 else "input-mouse"
        if sub in (0x01, 0x02):
            return "input-gaming"
        if sub == 0x05:
            return "input-tablet"
        return ""
    if major == 0x06:
        return "printer" if cls & 0x80 else "camera-photo" if cls & 0x20 else ""
    return ""


def appearance_icon(app):
    cat, sub = app >> 6, app & 0x3F
    simple = {0x01: "phone", 0x02: "computer", 0x05: "video-display", 0x0A: "multimedia-player",
              0x0B: "scanner", 0x21: "audio-card"}
    if cat in simple:
        return simple[cat]
    if cat == 0x0F:
        return {0x01: "input-keyboard", 0x02: "input-mouse", 0x03: "input-gaming",
                0x04: "input-gaming", 0x05: "input-tablet", 0x08: "scanner"}.get(sub, "")
    if cat == 0x25:
        return "audio-headset" if sub == 0x02 else "audio-headphones"
    return ""


def icon(cls=0, appearance=0):
    return (class_icon(cls) if cls else "") or (appearance_icon(appearance) if appearance else "")


def is_audio(cls):
    return (cls >> 8) & 0x1F == 0x04


def pin_0000(cls):
    """Old devices that pair with the fixed PIN 0000 (BlueZ autopair):
    headsets/speakers and mice."""
    major, minor = (cls >> 8) & 0x1F, (cls >> 2) & 0x3F
    return major == 0x04 or (major == 0x05 and minor >> 4 & 3 == 2)
