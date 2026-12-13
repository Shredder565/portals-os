"""wlr-layer-shell surfaces for the shell's windows, through LayerShellQt.

LayerShellQt (Debian: liblayershellqtinterface6, from layer-shell-qt) turns
a QWindow into a zwlr_layer_surface_v1 when LayerShellQt::Window::get(window)
is called before the window is shown. Its Python-free API is C++, but only
that one static function is needed from it: the returned
LayerShellQt::Window is a QObject child of the window whose settings are
Qt properties (anchors, exclusionZone, layer, keyboardInteractivity,
margins, scope), so they are set with QObject.setProperty() and Qt checks
the types. The function is called with ctypes by its (stable, exported)
C++ symbol name; the QWindow pointer comes from shiboken6. No compiled
helper, no build step; works with every PySide6 that uses the same Qt as
the distribution's LayerShellQt (Debian 13: Qt 6.8.2 / PySide6 6.8.2 /
LayerShellQt 6.3).

If LayerShellQt is missing, or the session is not Wayland, or the
compositor has no layer-shell, the windows stay ordinary frameless
toplevels (see apply(): returns False), which is the documented fallback.
"""
import ctypes
import ctypes.util
import os
import sys

# LayerShellQt::Window enums (layer-shell-qt src/interfaces/window.h)
ANCHOR_NONE, ANCHOR_TOP, ANCHOR_BOTTOM, ANCHOR_LEFT, ANCHOR_RIGHT = 0, 1, 2, 4, 8
LAYER_BACKGROUND, LAYER_BOTTOM, LAYER_TOP, LAYER_OVERLAY = 0, 1, 2, 3
KEYBOARD_NONE, KEYBOARD_EXCLUSIVE, KEYBOARD_ON_DEMAND = 0, 1, 2

ANCHORS = {"top": ANCHOR_TOP, "bottom": ANCHOR_BOTTOM, "left": ANCHOR_LEFT, "right": ANCHOR_RIGHT}
LAYERS = {"background": LAYER_BACKGROUND, "bottom": LAYER_BOTTOM, "top": LAYER_TOP, "overlay": LAYER_OVERLAY}
KEYBOARD = {"none": KEYBOARD_NONE, "exclusive": KEYBOARD_EXCLUSIVE, "on-demand": KEYBOARD_ON_DEMAND}

_GET = "_ZN12LayerShellQt6Window3getEP7QWindow"                      # Window::get(QWindow*)
_SET_ANCHORS = "_ZN12LayerShellQt6Window10setAnchorsE6QFlagsINS0_6AnchorEE"
_SET_EXCLUSIVE_EDGE = "_ZN12LayerShellQt6Window16setExclusiveEdgeENS0_6AnchorE"

_lib = None
_why = ""


def anchor_flags(names):
    v = 0
    for n in names:
        v |= ANCHORS[n]
    return v


def _load():
    global _lib, _why
    if _lib is not None:
        return _lib or None
    names = [os.environ.get("PORTALS_LAYERSHELLQT_LIB", ""), "libLayerShellQtInterface.so.6",
             ctypes.util.find_library("LayerShellQtInterface") or ""]
    for n in names:
        if not n:
            continue
        try:
            lib = ctypes.CDLL(n)
            getattr(lib, _GET)
        except (OSError, AttributeError) as e:
            _why = str(e)
            continue
        _lib = lib
        return lib
    _lib = False
    _why = _why or "libLayerShellQtInterface.so.6 not found (install liblayershellqtinterface6)"
    return None


def reason():
    """Why layer-shell is not used ("" if it is)."""
    return _why


def available():
    from PySide6.QtGui import QGuiApplication
    global _why
    if not QGuiApplication.platformName().startswith("wayland"):
        _why = f"not a Wayland session (Qt platform {QGuiApplication.platformName()!r})"
        return False
    return _load() is not None


def apply(window, layer="top", anchors=("bottom", "left", "right"), exclusive_zone=0,
          keyboard="none", margins=(0, 0, 0, 0), scope="portals-shell", exclusive_edge=None):
    """Make `window` (a QWindow, not yet shown) a layer surface.
    margins = (left, top, right, bottom). Returns True on success."""
    global _why
    if not available():
        return False
    import shiboken6
    from PySide6.QtCore import QMargins, QObject
    lib = _lib
    get = getattr(lib, _GET)
    get.restype = ctypes.c_void_p
    get.argtypes = [ctypes.c_void_p]
    ptr = get(ctypes.c_void_p(shiboken6.getCppPointer(window)[0]))
    if not ptr:
        _why = "LayerShellQt::Window::get() failed"
        return False
    lsw = None
    for child in window.findChildren(QObject):
        if child.metaObject().className() == "LayerShellQt::Window":
            lsw = child
            break
    if lsw is None:
        lsw = shiboken6.wrapInstance(ptr, QObject)
    flags = anchor_flags(anchors)
    lsw.setProperty("scope", scope)
    lsw.setProperty("layer", LAYERS[layer])
    lsw.setProperty("keyboardInteractivity", KEYBOARD[keyboard])
    lsw.setProperty("exclusionZone", int(exclusive_zone))
    lsw.setProperty("margins", QMargins(*margins))
    if not lsw.setProperty("anchors", flags):
        # Older LayerShellQt without a usable Anchors property type: the setter.
        fn = getattr(lib, _SET_ANCHORS)
        fn.restype = None
        fn.argtypes = [ctypes.c_void_p, ctypes.c_uint]
        fn(ctypes.c_void_p(ptr), flags)
    if exclusive_edge and hasattr(lib, _SET_EXCLUSIVE_EDGE):
        fn = getattr(lib, _SET_EXCLUSIVE_EDGE)
        fn.restype = None
        fn.argtypes = [ctypes.c_void_p, ctypes.c_int]
        fn(ctypes.c_void_p(ptr), ANCHORS[exclusive_edge])
    window._portals_layer = lsw          # keep the wrapper alive with the window
    return True


def set_margins(window, margins):
    """Move a shown layer surface (e.g. a popup under its button)."""
    lsw = getattr(window, "_portals_layer", None)
    if lsw is not None:
        from PySide6.QtCore import QMargins
        lsw.setProperty("margins", QMargins(*margins))
        return True
    return False


if __name__ == "__main__":
    from PySide6.QtGui import QGuiApplication
    app = QGuiApplication(sys.argv)
    print("layer-shell:", available(), reason())
