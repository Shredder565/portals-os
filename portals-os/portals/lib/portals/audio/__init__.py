"""Sound: control of the sound service (portals-audiod or PipeWire) over the
PulseAudio protocol, and the `portals audio` command."""
import os

# `portals audio use portals` enables the socket for everyone (systemctl --global)
ENABLED_LINK = "/etc/systemd/user/sockets.target.wants/portals-audio.socket"


def portals_sound(root="/"):
    """True when the Portals sound service is switched on (instead of PipeWire)."""
    return os.path.lexists(os.path.join(root, ENABLED_LINK.lstrip("/")))
