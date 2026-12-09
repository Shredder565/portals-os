"""Key presses -> bytes for the program (xterm conventions)."""
from PySide6.QtCore import Qt

K = Qt.Key
M = Qt.KeyboardModifier

# key: (normal CSI final or "~" number, SS3 letter for application/plain mode)
_CURSOR = {K.Key_Up: "A", K.Key_Down: "B", K.Key_Right: "C", K.Key_Left: "D",
           K.Key_Home: "H", K.Key_End: "F"}
_TILDE = {K.Key_Insert: 2, K.Key_Delete: 3, K.Key_PageUp: 5, K.Key_PageDown: 6,
          K.Key_F5: 15, K.Key_F6: 17, K.Key_F7: 18, K.Key_F8: 19, K.Key_F9: 20,
          K.Key_F10: 21, K.Key_F11: 23, K.Key_F12: 24}
_SS3_F = {K.Key_F1: "P", K.Key_F2: "Q", K.Key_F3: "R", K.Key_F4: "S"}
_CTRL_SYMBOLS = {K.Key_Space: b"\x00", K.Key_At: b"\x00", K.Key_2: b"\x00",
                 K.Key_BracketLeft: b"\x1b", K.Key_3: b"\x1b",
                 K.Key_Backslash: b"\x1c", K.Key_4: b"\x1c",
                 K.Key_BracketRight: b"\x1d", K.Key_5: b"\x1d",
                 K.Key_AsciiCircum: b"\x1e", K.Key_6: b"\x1e",
                 K.Key_Underscore: b"\x1f", K.Key_Minus: b"\x1f", K.Key_Slash: b"\x1f", K.Key_7: b"\x1f",
                 K.Key_8: b"\x7f", K.Key_Question: b"\x7f"}


def _mod_param(mods):
    n = 1
    if mods & M.ShiftModifier:
        n += 1
    if mods & M.AltModifier:
        n += 2
    if mods & M.ControlModifier:
        n += 4
    return n


def key_to_bytes(key, mods, text="", app_cursor=False):
    """Bytes to send for a key press, or None when the key sends nothing."""
    try:
        key = K(key)
    except ValueError:
        pass
    mods = M(int(getattr(mods, "value", mods)))
    mods &= ~M.KeypadModifier
    ctrl = bool(mods & M.ControlModifier)
    alt = bool(mods & M.AltModifier)
    shift = bool(mods & M.ShiftModifier)
    mp = _mod_param(mods)

    if key in _CURSOR:
        final = _CURSOR[key]
        if mp > 1:
            return f"\x1b[1;{mp}{final}".encode()
        return (f"\x1bO{final}" if app_cursor else f"\x1b[{final}").encode()
    if key in _TILDE:
        n = _TILDE[key]
        return (f"\x1b[{n};{mp}~" if mp > 1 else f"\x1b[{n}~").encode()
    if key in _SS3_F:
        final = _SS3_F[key]
        return (f"\x1b[1;{mp}{final}" if mp > 1 else f"\x1bO{final}").encode()

    prefix = b"\x1b" if alt else b""
    if key == K.Key_Backspace:
        return prefix + (b"\x08" if ctrl else b"\x7f")
    if key == K.Key_Backtab or (key == K.Key_Tab and shift):
        return b"\x1b[Z"
    if key == K.Key_Tab:
        return prefix + b"\t"
    if key in (K.Key_Return, K.Key_Enter):
        return prefix + b"\r"
    if key == K.Key_Escape:
        return b"\x1b"

    if ctrl:
        if K.Key_A <= key <= K.Key_Z:
            return prefix + bytes([int(key) - int(K.Key_A) + 1])
        if key in _CTRL_SYMBOLS:
            return prefix + _CTRL_SYMBOLS[key]
    if text:
        # Qt already turns Ctrl+letter into control characters in text() on X11;
        # use the text for everything else (dead keys, AltGr, IME).
        if text in ("\x7f",):
            return prefix + b"\x7f"
        return prefix + text.encode("utf-8", "replace")
    return None
