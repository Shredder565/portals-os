"""Graphics-driver quirks shared by the sign-in screen and the desktop session.

On some drivers KWin's hardware pointer (the cursor plane) stays invisible
while the mouse works: nouveau (the free NVIDIA driver) and the firmware
framebuffer drivers used when no real driver is loaded (simpledrm, efifb).
There KWin has to draw the pointer itself (KWIN_FORCE_SW_CURSOR=1).
The same check, in shell, is share/plasma-env/portals-gpu.sh and
share/systemd/user-environment-generators/60-portals-cursor.
"""
import glob
import os

SW_CURSOR_DRIVERS = {"nouveau", "simple-framebuffer", "simpledrm", "efi-framebuffer", "vesa-framebuffer"}


def drm_drivers(root="/"):
    """Kernel driver of each DRM card, e.g. ['nouveau']."""
    out = []
    for link in sorted(glob.glob(os.path.join(root, "sys/class/drm/card*/device/driver"))):
        try:
            out.append(os.path.basename(os.path.realpath(link)))
        except OSError:
            pass
    return out


def sw_cursor_needed(root="/", environ=None):
    env = os.environ if environ is None else environ
    if env.get("PORTALS_HW_CURSOR") == "1":
        return False
    return any(d in SW_CURSOR_DRIVERS for d in drm_drivers(root))


def cursor_env(root="/", environ=None):
    """Extra environment for a KWin session on this machine."""
    return {"KWIN_FORCE_SW_CURSOR": "1"} if sw_cursor_needed(root, environ) else {}
