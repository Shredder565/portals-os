#!/usr/bin/env python3
"""gui-test.py - boot a Portals Core image whose STARTUP.TXT says "desktop",
then use the desktop like a person: PS/2 mouse (QEMU monitor mouse_move /
mouse_button) and keyboard (sendkey), screenshots (screendump -> PNG), and
the serial log (lines "GUITEST ..." from the test programs, "[gui] ..." from
the window manager). Prints "PASS name" / "FAIL name" per check; exits 1 if
any check failed. QEMU is always killed at the end. Standard library only.
"""
import argparse, os, re, shlex, socket, struct, subprocess, sys, tempfile, threading, time, zlib


def settle(text, pos):
    """The guest's log arrives character by character: once something was found, let its line end
    (or, for a prompt, let it stay quiet for a moment) before anybody reads the rest of the line."""
    size, quiet, end = -1, time.time(), time.time() + 2
    while time.time() < end:
        t = text()
        if "\n" in t[pos:] or (len(t) == size and time.time() - quiet > 0.25):
            return
        if len(t) != size:
            size, quiet = len(t), time.time()
        time.sleep(0.02)


class Serial:
    def __init__(self, path, log):
        self.sock = connect(path)
        self.log = open(log, "wb")
        self.buf = b""
        self.lock = threading.Lock()
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            try:
                data = self.sock.recv(4096)
            except OSError:
                return
            if not data:
                return
            with self.lock:
                self.buf += data
                self.log.write(data)
                self.log.flush()

    def text(self):
        with self.lock:
            return self.buf.decode("utf-8", "replace").replace("\r", "")

    def wait_re(self, pattern, timeout, start=0):
        """Wait for a regular expression after position start; return (match, end) or (None, start)."""
        end = time.time() + timeout
        rx = re.compile(pattern)
        while time.time() < end:
            m = rx.search(self.text(), start)
            if m:
                settle(self.text, m.end())
                m = rx.search(self.text(), start) or m
                return m, m.end()
            time.sleep(0.1)
        return None, start


class Monitor:
    def __init__(self, path):
        self.sock = connect(path)
        self._read_prompt()

    def _read_prompt(self):
        data = b""
        self.sock.settimeout(30)
        while not data.endswith(b"(qemu) "):
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            data += chunk
        return data

    def cmd(self, c):
        self.sock.sendall(c.encode() + b"\n")
        return self._read_prompt()


def connect(path, timeout=20):
    end = time.time() + timeout
    while True:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(path)
            return s
        except OSError:
            if time.time() > end:
                raise
            time.sleep(0.05)


def read_ppm(path):
    data = open(path, "rb").read()
    fields, pos = [], 0
    while len(fields) < 4:
        while data[pos:pos + 1].isspace():
            pos += 1
        start = pos
        while not data[pos:pos + 1].isspace():
            pos += 1
        fields.append(data[start:pos])
    pos += 1
    w, h = int(fields[1]), int(fields[2])
    return w, h, data[pos:pos + w * h * 3]


def write_png(png, w, h, pixels):
    raw = b"".join(b"\0" + pixels[y * w * 3:(y + 1) * w * 3] for y in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(png, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


class Desktop:
    """Mouse, keyboard and screenshots through the QEMU monitor."""

    def __init__(self, mon, tmp, outdir):
        self.mon, self.tmp, self.outdir = mon, tmp, outdir
        self.x = self.y = 0
        self.shot = None

    def home(self):
        for _ in range(6):
            self.mon.cmd("mouse_move -400 -400")
            time.sleep(0.15)
        self.x = self.y = 0

    def _rel(self, dx, dy):
        """Relative PS/2 movement in small, paced steps: QEMU keeps what the guest
        has not read yet and sends it only with the next event."""
        while dx or dy:
            sx = max(-100, min(100, dx)); sy = max(-100, min(100, dy))
            self.mon.cmd("mouse_move %d %d" % (sx, sy))
            dx -= sx; dy -= sy
            time.sleep(0.12)

    def find_pointer(self, ex, ey, r=260):
        """Where the arrow pointer is in a fresh screenshot (None if not an arrow)."""
        w, h, px = self.screenshot("_pointer")
        best = None                              # the match closest to (ex, ey): a text caret looks like the arrow's edge
        for y in range(max(0, ey - r), min(h - 3, ey + r)):
            for x in range(max(0, ex - r), min(w - 2, ex + r)):
                i = (y * w + x) * 3
                if px[i] == 0 and px[i + 1] == 0 and px[i + 2] == 0:
                    j = ((y + 1) * w + x) * 3
                    k = ((y + 2) * w + x + 1) * 3
                    if px[j] == 0 and px[j + 1] == 0 and px[k] == 255 and px[k + 1] == 255 and px[k + 2] == 255:
                        i0 = ((y - 1) * w + x) * 3 if y > 0 else -1          # the tip: nothing black right above it
                        if i0 >= 0 and px[i0] == 0 and px[i0 + 1] == 0 and px[i0 + 2] == 0:
                            continue
                        d = (x - ex) ** 2 + (y - ey) ** 2
                        if best is None or d < best[0]:
                            best = (d, x, y)
        return (best[1], best[2]) if best else None

    def move(self, x, y, steps=1, verify=True):
        """Move to (x, y) in screen pixels; with steps > 1 the button stays as it is
        and the path is split (drags)."""
        for i in range(1, steps + 1):
            tx = self.x + (x - self.x) * i // steps if i < steps else x
            ty = self.y + (y - self.y) * i // steps if i < steps else y
            self._rel(tx - self.x, ty - self.y)
            self.x, self.y = tx, ty
        time.sleep(0.3)
        if verify:
            for _ in range(3):
                p = self.find_pointer(x, y)
                if not p or p == (x, y):
                    break
                self._rel(x - p[0], y - p[1])
                time.sleep(0.3)
        self.x, self.y = x, y

    def click(self, x, y, button=1):
        self.move(x, y)
        self.mon.cmd("mouse_button %d" % button)
        time.sleep(0.15)
        self.mon.cmd("mouse_button 0")
        time.sleep(0.3)

    def drag(self, x0, y0, x1, y1, steps=8):
        self.move(x0, y0)
        self.mon.cmd("mouse_button 1")
        time.sleep(0.3)
        self.move(x1, y1, steps, verify=False)
        self.mon.cmd("mouse_move 1 0")          # flush what QEMU still holds back
        time.sleep(0.2)
        self.mon.cmd("mouse_move -1 0")
        time.sleep(0.2)
        self.mon.cmd("mouse_button 0")
        time.sleep(0.4)

    def wheel(self, n):
        for _ in range(abs(n)):
            self.mon.cmd("mouse_move 0 0 %d" % (1 if n > 0 else -1))    # QEMU monitor: dz > 0 = wheel up (away)
            time.sleep(0.1)

    def key(self, k):
        self.mon.cmd("sendkey %s 40" % k)
        time.sleep(0.08)

    def type(self, text):
        names = {" ": "spc", ",": "comma", ".": "dot", "!": "shift-1", "-": "minus"}
        for ch in text:
            if ch.isalpha() and ch.isupper():
                self.key("shift-" + ch.lower())
            else:
                self.key(names.get(ch, ch))

    def screenshot(self, name):
        ppm = os.path.join(self.tmp, "s.ppm")
        if os.path.exists(ppm):
            os.unlink(ppm)
        self.mon.cmd("screendump " + ppm)
        for _ in range(100):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 0:
                break
            time.sleep(0.1)
        time.sleep(0.2)
        w, h, px = read_ppm(ppm)
        if not name.startswith("_"):
            write_png(os.path.join(self.outdir, name + ".png"), w, h, px)
        self.shot = (w, h, px)
        return self.shot

    def pixel(self, x, y):
        w, h, px = self.shot
        i = (y * w + x) * 3
        return px[i], px[i + 1], px[i + 2]


class SkipRest(Exception):
    """--only: skip the idle measurement and the older checks at the end."""


def near(c, want, tol=40):
    return all(abs(a - b) <= tol for a, b in zip(c, want))


def resources_test(d, ser, check, launch):
    """gres.exe: string table, VERSIONINFO, icon, bitmap, menu bar + popup, dialog template."""
    pos = len(ser.text())
    launch("gres")
    m, _ = ser.wait_re(r"GUITEST res dialog init param=(\d+) window (-?\d+),(-?\d+) size (\d+)x(\d+) client at (-?\d+),(-?\d+)"
                       r" size (\d+)x(\d+) menu=(\d) items=(\d+)", 90, pos)
    t = ser.text()[pos:]
    check("gres: LoadString (W, A, read-only pointer)",
          "GUITEST res strings 17 [Portals resources] 26 [Hello from a string table!] 12 pointer-ok" in t)
    check("gres: FindResource / LoadResource / SizeofResource (DLGTEMPLATEEX)", re.search(r"dialog template \d+ bytes, DLGTEMPLATEEX=1", t) is not None)
    check("gres: VERSIONINFO via GetFileVersionInfo / VerQueryValue (W and A)",
          "GUITEST res version=1.2.3.4 product=[Portals GUI tests] description=[Portals resource test]" in t)
    check("gres: LoadIcon (32x32 from the icon group), LoadBitmap, LoadMenu (checked, grayed)",
          "GUITEST res icon 32x32 bitmap 48x24 menu 2/5 [&Say hello\tCtrl+H] checked=1 grayed=1" in t)
    if not check("gres: DialogBoxParam from a DIALOGEX template, WM_INITDIALOG with the parameter, menu bar from the template",
                 m is not None and m.group(1) == "42" and m.group(10) == "1" and m.group(11) == "2", m.group(0) if m else "no dialog"):
        return
    wx, wy = int(m.group(2)), int(m.group(3))
    ctl = {mm.group(1): (int(mm.group(2)), int(mm.group(3))) for mm in re.finditer(r"GUITEST res ctl (\w+) at (-?\d+),(-?\d+)", ser.text()[pos:])}
    time.sleep(2)
    d.move(wx - 40 if wx > 60 else wx + int(m.group(4)) + 40, wy + 200)
    d.screenshot("16-resources-dialog")
    ix, iy = ctl.get("icon", (0, 0))
    check("gres: the icon from the resource drawn (SS_ICON: orange disc, white centre, alpha edge)",
          near(d.pixel(ix, iy), (255, 255, 255), 30) and near(d.pixel(ix + 10, iy), (232, 115, 26), 30),
          "%s %s" % (d.pixel(ix, iy), d.pixel(ix + 10, iy)))
    lx, ly = ctl.get("logo", (0, 0))
    check("gres: the bitmap from the resource drawn (SS_BITMAP, 24-bit stripes)",
          near(d.pixel(lx - 20, ly), (40, 120, 200), 30) and near(d.pixel(lx - 12, ly), (90, 180, 60), 30),
          "%s %s" % (d.pixel(lx - 20, ly), d.pixel(lx - 12, ly)))
    bx = wx + int(m.group(4)) - 30
    check("gres: menu bar drawn under the caption", near(d.pixel(bx, wy + 32 + 4), (0xFA, 0xF6, 0xF2), 12), str(d.pixel(bx, wy + 32 + 4)))
    # the menu bar: Options > Say hello
    p0 = len(ser.text())
    d.click(wx + 30, wy + 32 + 13)
    mi, _ = ser.wait_re(r"\[gui\] menu item Sayhello at (\d+),(\d+)", 20, p0)
    time.sleep(1.5)
    if check("gres: click on the menu bar opens the popup (WM_INITMENUPOPUP)", mi is not None and "GUITEST res initmenupopup items=5" in ser.text()[p0:]):
        hx, hy = int(mi.group(1)), int(mi.group(2))
        d.move(hx, hy)
        time.sleep(1)
        d.screenshot("17-menu-open")
        check("gres: popup menu drawn, item under the pointer highlighted", near(d.pixel(hx - 60, hy), (0xED, 0xE2, 0xD7), 14),
              str(d.pixel(hx - 60, hy)))
        d.click(hx, hy)
        mh, _ = ser.wait_re(r"GUITEST res menu hello 1", 20, p0)
        check("gres: choosing the item sends WM_COMMAND to the dialog", mh is not None)
    # fill in the dialog with the keyboard (the edit box kept the focus through the menu loop):
    # type, Tab to the check box, Space ticks it, Enter = the default button (IsDialogMessage)
    p0 = len(ser.text())
    d.move(wx - 40 if wx > 60 else wx + int(m.group(4)) + 40, wy + 200)
    d.type("Ada")
    d.key("tab")
    d.key("spc")
    time.sleep(1.5)
    d.screenshot("18-dialog-filled")
    d.key("ret")
    mr, _ = ser.wait_re(r"GUITEST res dialog result=(\d+) name=\[(.*)\] remember=(\d) hello=(\d+)", 20, p0)
    check("gres: typing, Tab, Space, Enter (default button) -> EndDialog(IDOK); edit text and check box read back",
          mr is not None and mr.groups() == ("1", "Ada", "1", "1"), mr.group(0) if mr else "no result")
    me, _ = ser.wait_re(r"\[portals\] gres.exe exited with code 0", 20, p0)
    check("gres: program ends", me is not None)

def controls_test(d, ser, check, launch):
    """gcontrols.exe: ListBox, ComboBox, ScrollBar, multi-line EDIT scroll bar (user32) and the common
    controls: progress, trackbar, up-down, tab, list view, tree view, status bar; a dialog template with them."""
    pos = len(ser.text())
    launch("gcontrols")
    m, _ = ser.wait_re(r"GUITEST controls at status (-?\d+),(-?\d+)", 90, pos)
    if not check("gcontrols: window with list box, combo box, scroll bar, progress bar, trackbar, up-down, tab, list view, tree view, status bar",
                 m is not None and "GUITEST controls created" in ser.text()[pos:]):
        return
    t = ser.text()[pos:]
    P = {mm.group(1): (int(mm.group(2)), int(mm.group(3))) for mm in re.finditer(r"GUITEST controls at (\w+) (-?\d+),(-?\d+)", t)}
    mf = re.search(r"GUITEST controls at progress -?\d+,-?\d+ fill (-?\d+),(-?\d+)", t)
    mw = re.search(r"\[gui\] window \S+ \"Controls\" .* at (-?\d+),(-?\d+) size (\d+)x(\d+)", t)
    wx, wy, ww, wh = map(int, mw.groups()) if mw else (100, 60, 714, 513)
    away = (wx + ww + 40, wy + 40) if wx + ww + 60 < 1280 else (max(5, wx - 40), wy + 40)

    def step(name, click_at, pattern, timeout=20, clicks=1, key=None):
        p0 = len(ser.text())
        for _ in range(clicks):
            if click_at:
                d.click(*click_at)
        if key:
            d.key(key)
        mm, _ = ser.wait_re(pattern, timeout, p0)
        check(name, mm is not None, mm.group(0) if mm else "no \"%s\"" % pattern)
        return mm

    time.sleep(2)
    d.move(*away)
    d.screenshot("21-controls")
    if mf:
        fx, fy = int(mf.group(1)), int(mf.group(2))
        check("progress bar: accent fill at 60%", near(d.pixel(fx, fy), (0xE8, 0x73, 0x1A), 40), str(d.pixel(fx, fy)))
    sx, sy = P.get("listbox_down", (0, 0))
    check("list box: standard vertical scroll bar drawn (light track)", near(d.pixel(sx - 4, sy - 30), (0xF9, 0xF6, 0xF3), 12), str(d.pixel(sx - 4, sy - 30)))
    step("ListBox: click selects (LBN_SELCHANGE, LB_GETTEXT via SendMessageA)", P.get("listbox_item3"), r"GUITEST controls listbox sel=3 \[Item 4\]")
    step("ListBox: the scroll bar's down arrow scrolls (WM_NCLBUTTONDOWN HTVSCROLL -> WM_VSCROLL)", P.get("listbox_down"), r"GUITEST controls listbox top=[1-9]")
    p0 = len(ser.text())
    d.click(*P.get("combo", (0, 0)))
    md, _ = ser.wait_re(r"\[gui\] combobox dropped: (\d+) items at (-?\d+),(-?\d+) size (\d+)x(\d+) item height (\d+)", 20, p0)
    if check("ComboBox: click drops the list (CBN_DROPDOWN, popup ComboLBox)", md is not None and "GUITEST controls combo dropdown" in ser.text()[p0:],
             md.group(0) if md else "not dropped"):
        n, lx, ly, lw, lh, ih = map(int, md.groups())
        time.sleep(1)
        d.move(lx + 40, ly + 1 + 2 * ih + ih // 2)
        time.sleep(0.8)
        d.screenshot("22-combo-open")
        check("ComboBox: drop-down list drawn with the hot item", near(d.pixel(lx + lw - 30, ly + 1 + 2 * ih + ih // 2), (0xF8, 0xDC, 0xC4), 25),
              str(d.pixel(lx + lw - 30, ly + 1 + 2 * ih + ih // 2)))
        step("ComboBox: choosing an item (CBN_SELCHANGE, CB_GETLBTEXT/LEN via SendMessageA)", (lx + 40, ly + 1 + 2 * ih + ih // 2),
             r"GUITEST controls combo sel=2 \[Cherry\] len=6")
    step("ScrollBar control: right arrow -> WM_HSCROLL SB_LINERIGHT", P.get("scroll_right"), r"GUITEST controls scroll pos=21")
    step("ScrollBar control: page area -> SB_PAGERIGHT", P.get("scroll_page"), r"GUITEST controls scroll pos=31")
    step("trackbar: click right of the thumb pages (TB_PAGEDOWN, TB_ENDTRACK)", P.get("trackbar_right"), r"GUITEST controls trackbar pos=5")
    step("up-down: up arrow -> UDN_DELTAPOS, buddy text (UDS_SETBUDDYINT)", P.get("updown_up"), r"GUITEST controls updown pos=1 buddy=\[1\]")
    step("tab control: click a tab (TCN_SELCHANGE)", P.get("tab1"), r"GUITEST controls tab=1")
    step("list view: click a row (LVN_ITEMCHANGED)", P.get("listview_item2"), r"GUITEST controls listview sel=2 \[notes\.md\] selected=1")
    step("list view: column header click (LVN_COLUMNCLICK) + LVM_SORTITEMSEX", P.get("listview_header0"),
         r"GUITEST controls listview column 0 clicked, sorted \[alpha\.bin\] \.\. \[zeta\.doc\]")
    step("tree view: the chevron expands (TVN_ITEMEXPANDED)", P.get("tree_docs_button"), r"GUITEST controls tree expanded \[Documents\]")
    step("tree view: click a child (TVN_SELCHANGED, TVM_GETNEXTITEM parent)", P.get("tree_docs_child"), r"GUITEST controls tree sel \[Letters\] parent \[Documents\]")
    step("multi-line EDIT with WS_VSCROLL: its scroll bar scrolls the text", P.get("edit_down"), r"GUITEST controls edit top=[1-9]", clicks=2)
    time.sleep(1.5)
    d.move(*away)
    d.screenshot("23-controls-used")
    sx, sy = P.get("status", (0, 0))
    check("status bar at the bottom of the window", near(d.pixel(sx + 200, sy), (0xF3, 0xEE, 0xE9), 15) and sy > wy + wh - 40, "%s at %d,%d" % (d.pixel(sx + 200, sy), sx + 200, sy))
    # F2: a dialog template with LISTBOX, COMBOBOX, SCROLLBAR and a common control
    p0 = len(ser.text())
    d.click(wx + ww // 2, wy + 20)
    d.key("f2")
    mm, _ = ser.wait_re(r"GUITEST controls dialog classes (\S+) (\S+) (\S+) (\S+) listbox=(\d+) \[(\w+)\] combo=(\d+)", 20, p0)
    check("dialog template: LISTBOX/COMBOBOX/SCROLLBAR atoms and a common control are real controls",
          mm is not None and mm.groups() == ("ListBox", "ComboBox", "ScrollBar", "msctls_progress32", "3", "Third", "1"), mm.group(0) if mm else "no dialog")
    time.sleep(1.5)
    d.move(*away)
    d.screenshot("24-controls-dialog")
    step("dialog: Enter = OK (IsDialogMessage), combo box text read back", None, r"GUITEST controls dialog closed 1 combo \[Second\]", key="ret")
    p0 = len(ser.text())
    d.click(wx + ww // 2, wy + 16)
    d.key("alt-f4")
    me, _ = ser.wait_re(r"\[portals\] gcontrols.exe exited with code 0", 20, p0)
    check("gcontrols: closed", me is not None)


def filedlg_test(d, ser, check, launch):
    """gfiledlg.exe: GetSaveFileName (navigate to Documents, type a name, save, the file exists), the overwrite
    prompt, GetOpenFileNameA, TaskDialogIndirect, ChooseColor."""
    pos = len(ser.text())
    launch("gfiledlg")
    m, _ = ser.wait_re(r"\[gui\] file dialog \"Save As\" open \(save\)", 90, pos)
    mb, _ = ser.wait_re(r"\[gui\] file dialog name box at (\d+),(\d+), ok at (\d+),(\d+)", 10, pos)
    t = ser.text()[pos:]
    if not check("GetSaveFileNameW: our Windows 11 style dialog opens (in C:\\ as asked)", m is not None and mb is not None and
                 re.search(r"\[gui\] file dialog folder C:\\: \d+ items", t) is not None):
        return
    nav = {mm.group(1): (int(mm.group(2)), int(mm.group(3))) for mm in re.finditer(r"\[gui\] file dialog nav (\S+) at (\d+),(\d+)", t)}
    check("file dialog: navigation pane (known folders from the registry, This PC, drives)",
          all(k in nav for k in ("Desktop", "Documents", "Downloads", "ThisPC", "LocalDisk(C:)")), ", ".join(sorted(nav)))
    nx, ny = int(mb.group(1)), int(mb.group(2))
    time.sleep(1.5)
    d.move(nx, ny + 120)
    d.screenshot("25-save-dialog")
    p0 = len(ser.text())
    d.click(*nav.get("Documents", (0, 0)))
    mf, _ = ser.wait_re(r"\[gui\] file dialog folder C:\\Users\\User\\Documents: (\d+) items", 20, p0)
    check("file dialog: click Documents in the navigation pane", mf is not None)
    d.click(nx, ny)
    d.type("report")
    time.sleep(0.5)
    d.screenshot("26-save-dialog-documents")
    p0 = len(ser.text())
    d.key("ret")
    ms, _ = ser.wait_re(r"GUITEST filedlg saved \[(.*)\] title offset (\d+) ext offset (\d+) exists=(\d)", 20, p0)
    check("GetSaveFileNameW: typed name + default extension, file written and exists",
          ms is not None and ms.group(1) == "C:\\Users\\User\\Documents\\report.txt" and ms.group(2) == "24" and ms.group(3) == "31" and ms.group(4) == "1",
          ms.group(0) if ms else "not saved")
    # the same name again: overwrite prompt
    m2, _ = ser.wait_re(r"\[gui\] file dialog \"Save As\" open", 20, p0 + 1)
    mi, _ = ser.wait_re(r"\[gui\] file dialog item report\.txt at (\d+),(\d+)", 10, p0 + 1)
    check("file dialog lists the new file in Documents", mi is not None)
    time.sleep(1.5)
    p0 = len(ser.text())
    d.key("ret")
    mo, _ = ser.wait_re(r"\[gui\] MessageBox \"Confirm Save As\" open: report\.txt already exists", 20, p0)
    time.sleep(1.5)
    d.screenshot("27-overwrite-prompt")
    check("OFN_OVERWRITEPROMPT: \"report.txt already exists. Do you want to replace it?\"", mo is not None)
    p_open = len(ser.text())
    d.key("ret")
    mo, _ = ser.wait_re(r"GUITEST filedlg overwrite yes \[C:\\Users\\User\\Documents\\report\.txt\]", 20, p0)
    check("overwrite prompt: Yes (Enter) returns the name", mo is not None)
    # GetOpenFileNameA in Documents: click the file, Enter
    ma, _ = ser.wait_re(r"\[gui\] file dialog \"Open\" open \(open\)", 20, p_open)
    mi, _ = ser.wait_re(r"\[gui\] file dialog item report\.txt at (\d+),(\d+)", 20, p_open)
    if check("GetOpenFileNameA opens in Documents with the file listed", ma is not None and mi is not None):
        time.sleep(1.5)
        d.click(int(mi.group(1)), int(mi.group(2)))
        time.sleep(0.8)
        d.screenshot("28-open-dialog")
        p0 = len(ser.text())
        d.key("ret")
        mo, _ = ser.wait_re(r"GUITEST filedlg opened 1 \[C:\\Users\\User\\Documents\\report\.txt\] content=\[hello from gfiledlg\]", 20, p0)
        check("GetOpenFileNameA: click the file + Enter returns its path (ANSI); content read back", mo is not None)
    mt, _ = ser.wait_re(r"\[gui\] TaskDialog open: The file was saved", 20, pos)
    if check("TaskDialogIndirect shown", mt is not None):
        time.sleep(1.5)
        d.screenshot("29-taskdialog")
        p0 = len(ser.text())
        d.key("ret")
        mo, _ = ser.wait_re(r"GUITEST filedlg taskdialog hr=0x00000000 button=101 verify=0", 20, p0)
        check("TaskDialogIndirect: Enter = the default custom button", mo is not None)
    mc, _ = ser.wait_re(r"\[gui\] ChooseColor open", 20, pos)
    if check("ChooseColor shown", mc is not None):
        time.sleep(1.5)
        d.screenshot("30-choosecolor")
        p0 = len(ser.text())
        d.key("ret")
        mo, _ = ser.wait_re(r"GUITEST filedlg color 1 1a73e8", 20, p0)
        check("ChooseColor: OK keeps CC_RGBINIT's colour", mo is not None)
    mc, _ = ser.wait_re(r"\[gui\] ChooseFont open", 20, pos)
    if check("ChooseFont shown", mc is not None):
        time.sleep(1.5)
        d.screenshot("31-choosefont")
        p0 = len(ser.text())
        d.key("ret")
        mo, _ = ser.wait_re(r"GUITEST filedlg font 1 \[Consolas\] weight 700 points 12", 20, p0)
        check("ChooseFont: OK returns the LOGFONT it started from (Consolas, bold, 12 pt)", mo is not None, mo.group(0) if mo else "")
    mc, _ = ser.wait_re(r"\[gui\] file dialog \"Pick a folder\" open \(folder\)", 20, pos)
    if check("IFileOpenDialog (CoCreateInstance CLSID_FileOpenDialog) shows the dialog in folder mode", mc is not None):
        time.sleep(1.5)
        d.screenshot("32-ifiledialog-folder")
        p0 = len(ser.text())
        d.key("ret")
        mo, _ = ser.wait_re(r"GUITEST filedlg ifiledialog hr=0x00000000 folder \[C:\\Users\\User\\Documents\]", 20, p0)
        check("IFileDialog::Show + GetResult: IShellItem with the folder (SIGDN_FILESYSPATH)", mo is not None)
    mc, _ = ser.wait_re(r"\[gui\] file dialog \"Choose a folder\" open \(folder\)", 20, pos)
    if check("SHBrowseForFolderW shows the folder dialog", mc is not None):
        time.sleep(1)
        p0 = len(ser.text())
        d.key("ret")
        mo, _ = ser.wait_re(r"GUITEST filedlg browse \[C:\\Users\\User\\Documents\] display \[Documents\]", 20, p0)
        check("SHBrowseForFolderW: ID list -> SHGetPathFromIDListW, display name", mo is not None)
    me, _ = ser.wait_re(r"\[portals\] gfiledlg.exe exited with code 0", 30, pos)
    check("gfiledlg: program ends", me is not None)


def fonts_test(d, ser, check, launch):
    """gtext.exe: TrueType faces through the substitutes, metrics, Unicode (Latin-1, the check mark, CJK from the
    fallback face, a surrogate pair), kerning pairs, EnumFontFamiliesEx, AddFontResourceEx, the registry key."""
    t0 = ser.text()
    mf = re.search(r"\[gui\] fonts: (\d+) TrueType faces from (\d+) files", t0)
    check("TrueType fonts loaded from C:\\PORTALS\\FONTS", mf is not None and int(mf.group(1)) >= 4, mf.group(0) if mf else "no fonts line")
    pos = len(ser.text())
    launch("gtext")
    m, _ = ser.wait_re(r"GUITEST text sample baseline at (\d+),(\d+) height (\d+)", 90, pos)
    ser.wait_re(r"GUITEST text FontSubstitutes", 20, pos)
    t = ser.text()[pos:]
    def face(name):
        mm = re.search(r"GUITEST text face \[%s\] -?\d+ -> \[([^\]]*)\] height=(\d+) ascent=(\d+) descent=(\d+) avg=(\d+) weight=(\d+) truetype=(\d) hello=(\d+)x(\d+)" % re.escape(name), t)
        return mm
    f1, f2, f3, f4 = face("Segoe UI"), face("Consolas"), face("Times New Roman"), face("Arial")
    check("CreateFont \"Segoe UI\" -12 -> Liberation Sans (FontSubstitutes), TrueType metrics (height 14, ascent 11)",
          f1 is not None and f1.group(1) == "Liberation Sans" and f1.group(7) == "1" and f1.group(2) == "14" and f1.group(3) == "11", f1.group(0) if f1 else "")
    check("CreateFont \"Consolas\" -> DejaVu Sans Mono; \"Times New Roman\" and \"Arial\" bold -> Liberation Sans (700)",
          f2 is not None and f2.group(1) == "DejaVu Sans Mono" and f3 is not None and f3.group(1) == "Liberation Sans"
          and f4 is not None and f4.group(6) == "700", "%s | %s" % (f2.group(0) if f2 else "", f4.group(0) if f4 else ""))
    mu = re.search(r"GUITEST text unicode extent=(\d+) surrogate_pair=(\d+) cjk=(\d+) widths W=(\d+) u-umlaut=(\d+) cjk=(\d+)", t)
    check("Unicode extents: a surrogate pair (U+1D670) is one glyph, CJK from the fallback face is full-width",
          mu is not None and 6 <= int(mu.group(2)) <= 12 and 14 <= int(mu.group(3)) <= 18 and int(mu.group(6)) == int(mu.group(3)), mu.group(0) if mu else "")
    mk = re.search(r"GUITEST text kerning pairs=(\d+) got=(\d+) AV=(-?\d+)", t)
    check("GetKerningPairs: the kern table of Liberation Sans (A-V negative)", mk is not None and int(mk.group(1)) > 100 and int(mk.group(3)) < 0, mk.group(0) if mk else "")
    mfam = re.search(r"GUITEST text families (.*)", t)
    fams = mfam.group(1).split(",") if mfam else []
    check("EnumFontFamiliesEx lists the shipped families", all(x in fams for x in ("Liberation Sans", "DejaVu Sans Mono", "Noto Sans CJK JP Subset")), ", ".join(fams))
    check("AddFontResourceEx (a face that is there already) and HKLM FontSubstitutes created with Portals' defaults",
          "GUITEST text AddFontResourceEx=1" in t and "GUITEST text FontSubstitutes Segoe UI=[Liberation Sans]" in t)
    if m:
        bx, by, bh = map(int, m.groups())
        time.sleep(1.5)
        d.move(bx + 560, by + 340)
        d.screenshot("40-text-fonts")
        levels, dark = set(), 0
        for y in range(by - bh + 4, by + 4):
            for x in range(bx, bx + 320):
                r, g, b = d.pixel(x, y)
                if r < 0x50 and g < 0x50: dark += 1
                elif r < 0xF8: levels.add((r // 8, g // 8, b // 8))
        check("text is anti-aliased (many grey levels at the glyph edges) and drawn", len(levels) >= 12 and dark >= 80, "%d levels, %d dark pixels" % (len(levels), dark))
    pos = len(ser.text())
    d.key("esc")
    me, _ = ser.wait_re(r"\[portals\] gtext.exe exited with code 0", 20, pos)
    check("gtext: closed", me is not None)


SHAPE_TEXTS = ["\u0627\u0644\u0633\u0644\u0627\u0645 \u0639\u0644\u064a\u0643\u0645 \u0648\u0631\u062d\u0645\u0629 \u0627\u0644\u0644\u0647",
    "\u0628\u0650\u0633\u0652\u0645\u0650 \u0627\u0644\u0644\u0651\u064e\u0647\u0650 \u0627\u0644\u0631\u064e\u0651\u062d\u0652\u0645\u064e\u0646\u0650",
    "\u0644\u0627 \u0644\u0622 \u0628\u0644\u0651\u064e\u0627", "\u05e9\u05c1\u05b8\u05dc\u05d5\u05b9\u05dd"]


def bidi_test(d, ser, check, launch, fonts):
    """gbidi.exe: right-to-left text, Arabic and Hebrew shaping, combining marks, the EDIT control and Uniscribe. What
    ScriptShape and ScriptPlace return is compared with HarfBuzz on the host (python3-uharfbuzz), if installed."""
    pos = len(ser.text())
    launch("gbidi")
    m, _ = ser.wait_re(r"GUITEST bidi client at (\d+),(\d+) done", 120, pos)
    t = ser.text()[pos:]
    for mm in re.finditer(r"GUITEST bidi (OK|WRONG): ([^\r\n]*)", t):
        check("gbidi: " + mm.group(2), mm.group(1) == "OK")
    check("gbidi: ran to the end", m is not None and len(re.findall(r"GUITEST bidi OK", t)) >= 25, "%d checks" % len(re.findall(r"GUITEST bidi OK", t)))
    md = re.search(r"drawtext wrapped height=(\d+) lines=(\d+)", t)
    check("DrawText wraps a right-to-left paragraph", md is not None and int(md.group(2)) >= 4, md.group(0) if md else "")
    mi = re.search(r"itemize hr=0 items=(\d+)((?: \d+:-?\d+)+)", t)
    check("ScriptItemize: levels of a mixed line", mi is not None and [x.split(":")[1] for x in mi.group(2).split()][:2] == ["0", "1"] and " 27:2" not in mi.group(2), mi.group(0) if mi else "")
    er, el = re.search(r"edit right ([\d ]+)", t), re.search(r"edit left ([\d ]+)", t)
    check("EDIT: the Right key goes over each character once, by its place on the screen", er is not None and er.group(1).split() == "1 2 3 4 6 5 4 8 9 10 11 11".split(), er.group(1) if er else "")
    check("EDIT: the Left key goes back the same way", el is not None and el.group(1).split() == "10 9 8 7 5 6 7 3 2 1 0 0".split(), el.group(1) if el else "")
    path = os.path.join(fonts, "DejaVuSans-ArabicHebrew.ttf")
    try: import uharfbuzz as hb
    except ImportError: hb = None
    if hb is None or not os.path.exists(path): print("SKIP the comparison of ScriptShape with HarfBuzz (python3-uharfbuzz)")
    else:
        face = hb.Face(hb.Blob.from_file_path(path)); font = hb.Font(face); sc = 32.0 / face.upem
        rnd = lambda v: int(v + 0.5) if v >= 0 else -int(-v + 0.5)
        for i, text in enumerate(SHAPE_TEXTS):
            buf = hb.Buffer(); buf.add_codepoints([ord(c) for c in text]); buf.direction = "rtl"; buf.script = "Hebr" if i == 3 else "Arab"; buf.language = "x-none"
            hb.shape(font, buf)
            want, pen = [], 0.0
            for a, q in zip(buf.glyph_infos, buf.glyph_positions): want.append((a.codepoint, q.x_advance * sc, q.x_offset * sc, q.y_offset * sc))
            ms = re.search(r"shape %d items=1 hr=0 (\S+) end" % i, t)
            got = [tuple(map(int, x.split(","))) for x in ms.group(1).split("|")] if ms else []
            ok = len(got) == len(want) and all(g[0] == w[0] and abs(g[1] - w[1]) <= 1 and abs(g[2] - w[2]) <= 1 and abs(g[3] - w[3]) <= 1 for g, w in zip(got, want))
            ok = ok and abs(sum(g[1] for g in got) - sum(w[1] for w in want)) <= (1 if i < 3 else 3)
            check("ScriptShape + ScriptPlace, text %d: HarfBuzz's glyphs at the same pixels (%d glyphs)" % (i, len(want)), ok, "" if ok else "%s / %s" % (got, want))
    if m:
        bx, by = int(m.group(1)), int(m.group(2))
        time.sleep(1.5)
        d.move(bx + 600, by + 330)
        d.screenshot("41-text-bidi")
        dark = sum(1 for y in range(by + 10, by + 46) for x in range(bx + 16, bx + 320) if d.pixel(x, y)[0] < 0x60)
        check("gbidi: the Arabic line is drawn", dark > 300, "%d dark pixels" % dark)
    pos = len(ser.text())
    d.key("esc")
    me, _ = ser.wait_re(r"\[portals\] gbidi.exe exited with code 0", 20, pos)
    check("gbidi: closed", me is not None)


def clipboard_test(d, ser, check, launch):
    """gclip.exe twice (A and B): EDIT Ctrl+A/C/V between processes, CF_UNICODETEXT <-> CF_TEXT/CF_OEMTEXT,
    registered formats, CF_BITMAP <-> CF_DIB, delayed rendering, listeners, the OLE clipboard, the EDIT context menu."""
    WANT = "Gr\u00fc\u00dfe \u2713 \u65e5\u672c \U0001D670"
    pos = len(ser.text())
    launch("gclip")
    ma, _ = ser.wait_re(r"GUITEST clip A ready edit at (\d+),(\d+) format Portals.Test=(\d+) same_as_message=(\d)", 90, pos)
    if not check("gclip A: window, RegisterClipboardFormat (== RegisterWindowMessage)", ma is not None and int(ma.group(3)) >= 0xC000 and ma.group(4) == "1",
                 ma.group(0) if ma else "no window"):
        return
    ax, ay = int(ma.group(1)), int(ma.group(2))
    time.sleep(1.5)
    p0 = len(ser.text())
    d.click(ax, ay)
    d.key("ctrl-a"); d.key("ctrl-c")
    mu, _ = ser.wait_re(r"GUITEST clip A update seq=(\d+)", 20, p0)
    check("EDIT Ctrl+A, Ctrl+C -> the system clipboard; WM_CLIPBOARDUPDATE to the listener", mu is not None)
    pos = len(ser.text())
    launch("gclip")
    mb, _ = ser.wait_re(r"GUITEST clip B ready edit at (\d+),(\d+)", 90, pos)
    if not check("gclip B: a second process", mb is not None):
        return
    bx, by = int(mb.group(1)), int(mb.group(2))
    time.sleep(1.5)
    p0 = len(ser.text())
    d.click(bx, by)
    d.key("ctrl-v")
    me, _ = ser.wait_re(r"GUITEST clip B edit=\[(.*)\] len=(\d+)", 20, p0)
    check("EDIT Ctrl+V in another process pastes \"%s\" (surrogate pair included: 13 UTF-16 units)" % WANT,
          me is not None and me.group(1) == WANT and me.group(2) == "13", me.group(0) if me else "nothing pasted")
    time.sleep(1)
    d.screenshot("41-clipboard-pasted")
    p0 = len(ser.text())
    d.key("f2")
    mf, _ = ser.wait_re(r"GUITEST clip B formats (\S+) seq=(\d+) count=(\d+)", 20, p0)
    mt, _ = ser.wait_re(r"GUITEST clip B unicode=\[(.*)\] text=\[(.*)\] oem=\[(.*)\] text_hex=(\w+) acp=(\d+) locale=(\w+) text_matches_unicode=(\d)", 20, p0)
    check("EnumClipboardFormats: CF_UNICODETEXT then the synthesized CF_TEXT, CF_OEMTEXT, CF_LOCALE",
          mf is not None and mf.group(1).startswith("CF_UNICODETEXT,CF_TEXT,CF_OEMTEXT,CF_LOCALE"), mf.group(0) if mf else "")
    check("CF_UNICODETEXT -> CF_TEXT / CF_OEMTEXT conversion (ANSI code page 65001: UTF-8 bytes, \"Gr\\xc3\\xbc...\"), CF_LOCALE 0409",
          mt is not None and mt.group(1) == WANT and mt.group(7) == "1" and mt.group(4).startswith("4772c3bc") and mt.group(5) == "65001" and mt.group(6) == "0409",
          mt.group(0) if mt else "")
    p0 = len(ser.text())
    d.key("f3")
    ms, _ = ser.wait_re(r"GUITEST clip B set CF_TEXT", 20, p0)
    mu, _ = ser.wait_re(r"GUITEST clip A update", 20, p0)
    check("B sets CF_TEXT + a registered format + CF_BITMAP; A's listener is told", ms is not None and mu is not None)
    p0 = len(ser.text())
    d.click(ax, ay)
    d.key("f2")
    mt, _ = ser.wait_re(r"GUITEST clip A unicode=\[(.*)\] text=\[(.*)\]", 20, p0)
    mp, _ = ser.wait_re(r"GUITEST clip A Portals.Test=\[(.*)\] size=(\d+)", 20, p0)
    md, _ = ser.wait_re(r"GUITEST clip A CF_DIB (\d+)x(\d+) bpp=(\d+) first_pixel=(\w+)", 20, p0)
    mbm, _ = ser.wait_re(r"GUITEST clip A CF_BITMAP (\d+)x(\d+) pixel0=(\w+)", 20, p0)
    check("CF_TEXT (UTF-8) -> CF_UNICODETEXT conversion in the other process", mt is not None and mt.group(1) == "B says Gr\u00fc\u00dfe \u2713 \u65e5\u672c",
          mt.group(0) if mt else "")
    check("registered format read back (\"Portals.Test\", 14 bytes)", mp is not None and mp.group(1) == "private bytes" and mp.group(2) == "14", mp.group(0) if mp else "")
    check("CF_BITMAP set by B -> CF_DIB (16x8, 32 bpp, orange) and back to a CF_BITMAP in A",
          md is not None and md.groups()[:3] == ("16", "8", "32") and md.group(4) == "e8731a" and mbm is not None and mbm.group(3) == "1a73e8",
          "%s | %s" % (md.group(0) if md else "", mbm.group(0) if mbm else ""))
    # delayed rendering: A promises, B reads, A renders on WM_RENDERFORMAT
    p0 = len(ser.text())
    d.key("f5")
    mdl, _ = ser.wait_re(r"GUITEST clip A delayed formats set, owner=1", 20, p0)
    d.click(bx, by)
    d.key("f2")
    mr, _ = ser.wait_re(r"GUITEST clip A WM_RENDERFORMAT CF_UNICODETEXT", 20, p0)
    mt, _ = ser.wait_re(r"GUITEST clip B unicode=\[(.*)\] text=\[(.*)\]", 20, p0)
    mp, _ = ser.wait_re(r"GUITEST clip B Portals.Test=\[(.*)\]", 20, p0)
    check("delayed rendering: SetClipboardData(fmt, NULL); the reader's GetClipboardData sends WM_RENDERFORMAT to the owner process",
          mdl is not None and mr is not None and mt is not None and mt.group(1) == "delayed text from A \u2713" and mp is not None and mp.group(1) == "delayed private",
          (mt.group(0) if mt else "no text") + (" / render" if mr else " / no WM_RENDERFORMAT"))
    # the OLE clipboard
    p0 = len(ser.text())
    d.click(ax, ay)
    d.key("f6")
    mo, _ = ser.wait_re(r"GUITEST clip A OleSetClipboard hr=(\w+) current=(\d)", 20, p0)
    d.click(bx, by)
    d.key("f6")
    mg, _ = ser.wait_re(r"GUITEST clip B OleGetClipboard formats (\S+) text=\[(.*)\] private=\[(.*)\] querygetdata=(\d)", 20, p0)
    check("OleSetClipboard(IDataObject) in A; OleGetClipboard in B: EnumFormatEtc, GetData of both formats",
          mo is not None and mo.groups() == ("00000000", "1") and mg is not None and "CF_UNICODETEXT" in mg.group(1) and "Portals.Test" in mg.group(1)
          and mg.group(2) == "OLE data from A \u2713" and mg.group(3) == "ole private" and mg.group(4) == "1", mg.group(0) if mg else "")
    p0 = len(ser.text())
    d.click(ax, ay)
    d.key("f7")
    mc, _ = ser.wait_re(r"GUITEST clip A OleIsCurrentClipboard=(\d)", 20, p0)
    mfl, _ = ser.wait_re(r"GUITEST clip A after flush unicode=(\d)", 20, p0)
    check("OleIsCurrentClipboard, OleFlushClipboard keeps the data", mc is not None and mc.group(1) == "1" and mfl is not None and mfl.group(1) == "1")
    # the EDIT context menu in B: Select All, Cut, Paste
    def menu(item):
        q0 = len(ser.text())
        d.click(bx, by, button=2)
        mm, _ = ser.wait_re(r"\[gui\] menu item %s at (\d+),(\d+)" % item, 20, q0)
        if not mm:
            return False
        time.sleep(0.8)
        if item == "SelectAll":
            d.move(int(mm.group(1)), int(mm.group(2)))
            time.sleep(0.6)
            d.screenshot("42-edit-context-menu")
        d.click(int(mm.group(1)), int(mm.group(2)))
        return True
    p0 = len(ser.text())
    ok = menu("SelectAll") and menu("Cut")
    mcut, _ = ser.wait_re(r"GUITEST clip B edit=\[\] len=0", 20, p0)
    ok2 = menu("Paste")
    mpaste, _ = ser.wait_re(r"GUITEST clip B edit=\[(.*)\] len=(\d+)", 20, (mcut.end() if mcut else p0))
    check("EDIT right-click menu: Select All, Cut (empty, on the clipboard), Paste (back)",
          ok and ok2 and mcut is not None and mpaste is not None and mpaste.group(1) == WANT, mpaste.group(0) if mpaste else "")
    for x, y in ((bx, by), (ax, ay)):
        p0 = len(ser.text())
        d.click(x, y)
        d.key("alt-f4")
        ser.wait_re(r"GUITEST clip \w closed", 15, p0)
    me, _ = ser.wait_re(r"gclip.exe exited with code 0[\s\S]*gclip.exe exited with code 0", 20, pos)
    check("gclip: both closed", me is not None)


def dragdrop_test(d, ser, check, launch):
    """gdrags.exe (a file list, DoDragDrop) and gdropt.exe (an OLE drop target and a DragAcceptFiles window) in two
    processes: drop on each, on the source's own target, and on the desktop (cancelled); the drag image."""
    pos = len(ser.text())
    launch("gdropt")
    mt, _ = ser.wait_re(r"GUITEST drop ready register=(\w+) ole zone (\d+),(\d+) files zone (\d+),(\d+) again=(\w+)", 90, pos)
    if not check("gdropt: RegisterDragDrop (S_OK, then DRAGDROP_E_ALREADYREGISTERED), DragAcceptFiles",
                 mt is not None and mt.group(1) == "00000000" and mt.group(6) == "80040101", mt.group(0) if mt else "no window"):
        return
    ox, oy, fx, fy = map(int, mt.groups()[1:5])
    pos = len(ser.text())
    launch("gdrags")
    ms, _ = ser.wait_re(r"GUITEST drag ready items=(\d+) zone (\d+),(\d+)", 90, pos)
    if not check("gdrags: a list of files", ms is not None and int(ms.group(1)) >= 4, ms.group(0) if ms else ""):
        return
    items = [(mm.group(2), int(mm.group(3)), int(mm.group(4))) for mm in re.finditer(r"GUITEST drag item (\d+) \[(.*?)\] at (\d+),(\d+)", ser.text()[pos:])]
    zx, zy = int(ms.group(2)), int(ms.group(3))
    time.sleep(2)

    def drag(i, x1, y1, shot=None):
        name, x0, y0 = items[i]
        d.move(x0, y0)
        d.mon.cmd("mouse_button 1"); time.sleep(0.4)
        d.move(x0 + 14, y0 + 2, verify=False); time.sleep(0.6)
        d.move(x1, y1, steps=8, verify=False)
        d.mon.cmd("mouse_move 1 0"); time.sleep(0.25); d.mon.cmd("mouse_move -1 0"); time.sleep(0.8)
        if shot:
            d.screenshot(shot)
        d.mon.cmd("mouse_button 0"); time.sleep(0.8)
        return name

    p0 = len(ser.text())
    n0 = drag(0, ox, oy, shot="43-drag-image")
    me, _ = ser.wait_re(r"GUITEST drop ole enter formats=(\S+)", 20, p0)
    md, _ = ser.wait_re(r"GUITEST drop ole drop files=(\d+) \[(.*?)\] text=\[(.*?)\] at (-?\d+),(-?\d+) effect=(\d+)", 20, p0)
    mr, _ = ser.wait_re(r"GUITEST drag result hr=(\w+) effect=(\d+) feedback=(\d)", 20, p0)
    path0 = "C:\\PORTALS\\APPS\\" + n0
    check("drag to an OLE drop target in another process: DragEnter sees CF_HDROP + CF_UNICODETEXT (from the broker)",
          me is not None and me.group(1) == "CF_HDROP,CF_UNICODETEXT", me.group(0) if me else "no DragEnter")
    check("... Drop: DragQueryFileW on the dropped CF_HDROP, the text; DoDragDrop returns DRAGDROP_S_DROP, DROPEFFECT_COPY, GiveFeedback called",
          md is not None and md.group(2) == path0 and md.group(3) == path0 and md.group(6) == "1" and mr is not None and mr.groups() == ("00040100", "1", "1"),
          "%s | %s" % (md.group(0) if md else "no drop", mr.group(0) if mr else "no result"))
    if d.shot:
        lx, ly = ox + 14, oy + 18
        found = any(near(d.pixel(x, y), (0xE8, 0x73, 0x1A), 40) for x in range(lx, lx + 30) for y in range(ly, ly + 24))
        check("drag image: a label with the file name follows the pointer", found)
    p0 = len(ser.text())
    n1 = drag(1, fx, fy)
    mf, _ = ser.wait_re(r"GUITEST drop files n=(\d+) \[(.*?)\] ansi=\[(.*?)\] pt=(-?\d+),(-?\d+) client=(\d)", 20, p0)
    mr, _ = ser.wait_re(r"GUITEST drag result hr=(\w+) effect=(\d+)", 20, p0)
    check("drag to a DragAcceptFiles window in another process: WM_DROPFILES, DragQueryFileW/A, DragQueryPoint, DragFinish",
          mf is not None and mf.group(1) == "1" and mf.group(2) == "C:\\PORTALS\\APPS\\" + n1 and mf.group(3) == mf.group(2) and mf.group(6) == "1"
          and 50 < int(mf.group(4)) < 200 and mr is not None and mr.group(1) == "00040100", mf.group(0) if mf else "no WM_DROPFILES")
    p0 = len(ser.text())
    n2 = drag(2, zx, zy)
    ml, _ = ser.wait_re(r"GUITEST drag local drop text=\[(.*?)\]", 20, p0)
    check("drag to a drop target in the same process (IDropTarget called directly)", ml is not None and ml.group(1) == "C:\\PORTALS\\APPS\\" + n2,
          ml.group(0) if ml else "")
    p0 = len(ser.text())
    drag(3, 900, 620)
    mr, _ = ser.wait_re(r"GUITEST drag result hr=(\w+) effect=(\d+)", 20, p0)
    check("drop on the desktop (no target): DRAGDROP_S_CANCEL, no effect", mr is not None and mr.groups() == ("00040101", "0"), mr.group(0) if mr else "")
    time.sleep(1)
    d.move(640, 700)
    d.screenshot("44-dropped")
    for x, y in ((zx, zy - 160), (ox, oy - 100)):
        p0 = len(ser.text())
        d.click(x, y)
        d.key("alt-f4")
        ser.wait_re(r"GUITEST (drag|drop) closed", 15, p0)
    me1, _ = ser.wait_re(r"gdrags.exe exited with code 0", 20, pos)
    me2, _ = ser.wait_re(r"gdropt.exe exited with code 0", 20, pos)
    check("gdrags, gdropt: closed", me1 is not None and me2 is not None)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", required=True)
    ap.add_argument("--code", required=True)
    ap.add_argument("--vars", required=True)
    ap.add_argument("--log", required=True)
    ap.add_argument("--out", required=True, help="folder for the screenshots")
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--extra", default="")
    ap.add_argument("--only", default="", help="run only these tests (controls,filedlg,fonts,bidi,clipboard,dragdrop), then shut down")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)

    tmp = tempfile.mkdtemp(prefix="portals-gui-")
    ser_path, mon_path = os.path.join(tmp, "serial.sock"), os.path.join(tmp, "monitor.sock")
    accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", *accel, *shlex.split(a.extra),
           "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
           "-drive", "if=pflash,format=raw,file=" + a.vars,
           "-drive", "format=raw,file=" + a.img, "-snapshot",
           "-net", "none", "-display", "none", "-no-reboot",
           "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_path, "-serial", "chardev:ser0",
           "-monitor", "unix:%s,server=on,wait=off" % mon_path]
    qemu_err = open(os.path.join(tmp, "qemu.err"), "w+")
    qemu = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=qemu_err)
    results = []
    deadline = time.time() + a.timeout

    def check(name, ok, detail=""):
        print("%s %s%s" % ("PASS" if ok else "FAIL", name, (" (" + detail + ")") if detail else ""), flush=True)
        results.append(ok)
        return ok

    def left():
        return max(1, deadline - time.time())

    try:
        ser = Serial(ser_path, a.log)
        mon = Monitor(mon_path)
        d = Desktop(mon, tmp, a.out)
        m, pos = ser.wait_re(r"\[gui\] desktop ready", min(240, left()))
        if not check("desktop starts (shell command \"desktop\")", m is not None):
            raise RuntimeError("no desktop")
        mm, _ = ser.wait_re(r"\[gui\] desktop on: (\d+)x(\d+)", 5)
        W, H = (int(mm.group(1)), int(mm.group(2))) if mm else (1280, 800)
        check("PS/2 mouse driver", re.search(r"mouse: PS/2 on IRQ 12", ser.text()) is not None)
        time.sleep(2)
        d.home()
        d.move(W // 2 + 200, H // 2)
        d.screenshot("01-desktop")
        check("wallpaper drawn (brown gradient)", near(d.pixel(20, 20), (0x1A, 0x11, 0x0B), 30) and d.pixel(20, H - 70)[0] > d.pixel(20, 20)[0])
        check("taskbar drawn", near(d.pixel(10, H - 10), (0x22, 0x17, 0x0F), 40))
        check("mouse pointer drawn and moved", d.find_pointer(W // 2 + 200, H // 2, 20) == (W // 2 + 200, H // 2))
        d.screenshot("01-desktop")

        def start_menu(use_key=True):
            p0 = len(ser.text())
            if use_key: d.key("meta_l")                  # the Windows key opens Start
            else: d.click(W // 2, H - 24)                # the Start button (centred when no window is open)
            m, _ = ser.wait_re(r"\[gui\] start menu item shutdown at", 20, p0)
            time.sleep(0.8)
            items = {}
            for mm in re.finditer(r"\[gui\] start menu item (\S+) at (\d+),(\d+)", ser.text()):
                items[mm.group(1)] = (int(mm.group(2)), int(mm.group(3)))
            return items

        def launch(name):
            items = start_menu()
            if name not in items:
                return False
            d.click(*items[name])
            return True

        items = start_menu(use_key=False)
        d.screenshot("02-start-menu")
        check("Start menu lists the GUI programs", all(n in items for n in ("ghello", "gbutton", "gclock", "gpaint", "gmsgbox", "gnotepad", "gmines")),
              ", ".join(sorted(items)))
        check("Start menu drawn", near(d.pixel(W // 2, H // 2 - 100), (0x2B, 0x1E, 0x15), 30))
        d.key("esc")
        time.sleep(0.5)

        if not a.only:
            # ---- 1. hello window: paint, move by dragging the title bar, close button
            pos = len(ser.text())
            launch("ghello")
            m, pos = ser.wait_re(r"GUITEST hello painted client=(\d+)x(\d+)", min(60, left()), pos)
            check("ghello: window created and painted", m is not None and m.group(1) == "400" and m.group(2) == "220",
                  m.group(0) if m else "no paint")
            mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Hello\" .* at (-?\d+),(-?\d+) size (\d+)x(\d+), client at (\d+),(\d+)", 5)
            time.sleep(1.5)
            d.move(W - 100, 100)
            d.screenshot("03-hello")
            if mw:
                wx, wy, ww, wh, cx, cy = map(int, mw.groups())
                check("ghello: orange rectangle on screen", near(d.pixel(cx + 100, cy + 100), (232, 115, 26), 25), str(d.pixel(cx + 100, cy + 100)))
                check("ghello: blue ellipse on screen", near(d.pixel(cx + 310, cy + 100), (90, 140, 200), 25), str(d.pixel(cx + 310, cy + 100)))
                check("ghello: dark title bar (active)", near(d.pixel(wx + 200, wy + 16), (0x33, 0x23, 0x1A), 20), str(d.pixel(wx + 200, wy + 16)))
                # drag the title bar by (+150, +60)
                pos = len(ser.text())
                d.drag(wx + 150, wy + 16, wx + 300, wy + 76)
                m, _ = ser.wait_re(r"GUITEST hello moved to (\d+),(\d+)", 20, pos)
                last = list(re.finditer(r"GUITEST hello moved to (\d+),(\d+)", ser.text()[pos:]))
                got = (int(last[-1].group(1)), int(last[-1].group(2))) if last else None
                check("ghello: dragging the title bar moves the window", got == (cx + 150, cy + 60), "client now at %s" % (got,))
                wx += 150; wy += 60
                time.sleep(1)
                d.screenshot("04-hello-moved")
                # resize from the bottom-right corner
                pos = len(ser.text())
                d.drag(wx + ww - 2, wy + wh - 2, wx + ww + 98, wy + wh + 38)
                m, _ = ser.wait_re(r"GUITEST hello size 500x260", 20, pos)
                check("ghello: dragging the corner resizes the window (WM_SIZE 500x260)", m is not None)
                time.sleep(1.5)
                d.move(W - 50, 60)
                d.screenshot("05-hello-resized")
                ww += 100; wh += 40
                # close button (top right, 46 px wide)
                pos = len(ser.text())
                d.move(wx + ww - 24, wy + 16)
                time.sleep(0.8)
                d.screenshot("06-close-hover")
                check("close button turns red under the pointer", near(d.pixel(wx + ww - 10, wy + 8), (0xC4, 0x2B, 0x1C), 25), str(d.pixel(wx + ww - 10, wy + 8)))
                d.click(wx + ww - 24, wy + 16)
                m, _ = ser.wait_re(r"GUITEST hello closed", 20, pos)
                check("ghello: close button sends WM_CLOSE", m is not None)
                m, _ = ser.wait_re(r"\[portals\] ghello.exe exited with code 0", 20, pos)
                check("ghello: program ends after WM_DESTROY / PostQuitMessage", m is not None)

            # ---- 2. button + edit + check box
            pos = len(ser.text())
            launch("gbutton")
            m, _ = ser.wait_re(r"GUITEST button created", min(60, left()), pos)
            mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Buttons and edit boxes\" .* client at (\d+),(\d+)", 10, pos)
            time.sleep(2)
            if check("gbutton: window with controls created", m is not None and mw is not None):
                cx, cy = int(mw.group(1)), int(mw.group(2))
                d.click(cx + 200, cy + 33)                       # the edit box
                d.type("Portals")
                m, _ = ser.wait_re(r"GUITEST button edit=\[Portals\]", 20, pos)
                check("gbutton: typing into the EDIT control (PS/2 keyboard)", m is not None)
                d.click(cx + 130, cy + 72)                       # the check box
                m, _ = ser.wait_re(r"GUITEST button check=1", 10, pos)
                check("gbutton: clicking the check box checks it", m is not None)
                d.move(cx + 405, cy + 33)
                time.sleep(0.6)
                d.screenshot("07-buttons")
                d.click(cx + 405, cy + 33)                       # the button
                m, _ = ser.wait_re(r"GUITEST button clicked label=\[(.*)\]", 20, pos)
                check("gbutton: button click -> WM_COMMAND -> label changed", m is not None and m.group(1) == "HELLO, Portals!",
                      m.group(1) if m else "no click")
                time.sleep(1.5)
                d.screenshot("08-buttons-clicked")
                check("gbutton: label text drawn", any(d.pixel(x, y)[0] < 90 for y in range(cy + 100, cy + 118, 2) for x in range(cx + 20, cx + 200)))
                pos = len(ser.text())
                d.key("alt-f4")
                m, _ = ser.wait_re(r"GUITEST button closed", 20, pos)
                check("gbutton: Alt+F4 closes the window", m is not None)

            # ---- 3. clock: WM_TIMER
            pos = len(ser.text())
            launch("gclock")
            m, _ = ser.wait_re(r"GUITEST clock tick 3", min(60, left()), pos)
            check("gclock: WM_TIMER ticks once a second", m is not None)
            mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Clock\" .* at (\d+),(\d+) size (\d+)x(\d+)", 5, pos)
            time.sleep(1)
            d.move(W // 2, 40)
            d.screenshot("09-clock")

            # ---- 4. paint: DIB section, mouse drawing, wheel; clock stays open behind it
            pos = len(ser.text())
            launch("gpaint")
            m, _ = ser.wait_re(r"GUITEST paint dib ok", min(60, left()), pos)
            mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Paint \(DIB section\)\" .* client at (\d+),(\d+)", 10, pos)
            time.sleep(2)
            if check("gpaint: DIB section created", m is not None and mw is not None):
                cx, cy = int(mw.group(1)), int(mw.group(2))
                d.move(cx + 160, cy + 120)                      # the wheel goes to the window under the pointer
                d.wheel(2)
                m, _ = ser.wait_re(r"GUITEST paint radius 6", 10, pos)
                check("gpaint: mouse wheel (IntelliMouse) -> WM_MOUSEWHEEL", m is not None)
                d.drag(cx + 40, cy + 60, cx + 260, cy + 180, steps=10)
                m, _ = ser.wait_re(r"GUITEST paint stroke 1 end (\d+),(\d+) pixel=([0-9a-f]+)", 20, pos)
                check("gpaint: drag paints into the DIB (GetPixel reads it back)", m is not None and m.group(3) == "131a23",
                      m.group(0) if m else "no stroke")
                time.sleep(1.5)
                d.move(W - 30, 30)
                d.screenshot("10-paint")
                check("gpaint: gradient visible on screen", d.pixel(cx + 5, cy + 5)[0] > 200)
                dark = [y for y in range(cy + 100, cy + 145) if near(d.pixel(cx + 150, y), (0x23, 0x1A, 0x13), 30)]
                check("gpaint: stroke visible on screen", len(dark) >= 6, "%d dark pixels across the line" % len(dark))
                d.screenshot("11-two-programs")
                check("two programs at once: clock window still drawn", mw is not None)

            # ---- 5. MessageBox
            pos = len(ser.text())
            launch("gmsgbox")
            m, _ = ser.wait_re(r"\[gui\] MessageBox \"Portals\" open", min(60, left()), pos)
            mb, _ = ser.wait_re(r"\[gui\] window \S+ \"Portals\" \(class PortalsMessageBox.* at (\d+),(\d+) size (\d+)x(\d+)", 5, pos)
            time.sleep(2)
            d.move(W - 30, 30)
            d.screenshot("12-messagebox")
            check("MessageBox shown", m is not None and mb is not None)
            d.key("ret")                                         # default button: Yes
            m, _ = ser.wait_re(r"GUITEST msgbox answer=(\w+)", 20, pos)
            check("MessageBox: Enter chooses the default button (Yes)", m is not None and m.group(1) == "yes", m.group(0) if m else "")
            m, _ = ser.wait_re(r"\[gui\] MessageBox \"Portals\" open: Thank you", 20, pos)
            mb2 = list(re.finditer(r"\[gui\] window \S+ \"Portals\" \(class PortalsMessageBox.* at (\d+),(\d+) size (\d+)x(\d+)", ser.text()[pos:]))
            time.sleep(1.5)
            if mb2:
                x, y, w, h = map(int, mb2[-1].groups())
                d.click(x + w - 24 - 50, y + h - 1 - 48 + 16)  # the OK button
            m, _ = ser.wait_re(r"GUITEST msgbox second=1", 20, pos)
            check("MessageBox: clicking OK returns IDOK", m is not None)

            # ---- 6. Notepad-like: multi-line EDIT filling the window, maximise, close
            pos = len(ser.text())
            launch("gnotepad")
            m, _ = ser.wait_re(r"GUITEST notepad created", min(60, left()), pos)
            mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Untitled - Notepad\" .* at (\d+),(\d+) size (\d+)x(\d+), client at (\d+),(\d+)", 10, pos)
            time.sleep(2)
            if check("gnotepad: window with a multi-line EDIT", m is not None and mw is not None):
                wx, wy, ww, wh, cx, cy = map(int, mw.groups())
                d.click(cx + 300, cy + 200)                      # below the text: caret to the end
                d.type("Hello"); d.key("ret"); d.type("World")
                m, _ = ser.wait_re(r"GUITEST notepad lines=3 text=\[Portals Notepad\|/Hello\|/World\]", 20, pos)
                check("gnotepad: typing with Enter makes three lines", m is not None)
                time.sleep(1)
                d.move(wx + ww - 24 - 46, wy + 16)              # maximise button
                d.click(wx + ww - 24 - 46, wy + 16)
                time.sleep(2.5)
                d.move(W // 2, H // 2)
                d.screenshot("13-notepad-maximized")
                check("gnotepad: maximise fills the work area (EDIT follows WM_SIZE)",
                      near(d.pixel(W - 60, H - 120), (255, 255, 255), 10) and near(d.pixel(W - 200, 16), (0x33, 0x23, 0x1A), 20),
                      "%s %s" % (d.pixel(W - 60, H - 120), d.pixel(W - 200, 16)))
                pos = len(ser.text())
                d.click(W - 24, 16)                              # close button of the maximised window
                m, _ = ser.wait_re(r"GUITEST notepad closing with (\d+) characters", 20, pos)
                check("gnotepad: close (maximised) reads the text back", m is not None and m.group(1) == "29", m.group(0) if m else "")

            # ---- 7. Minesweeper-like: left click floods, right click flags
            pos = len(ser.text())
            launch("gmines")
            mw, _ = ser.wait_re(r"\[gui\] window \S+ \"Mines\" .* at (\d+),(\d+) size (\d+)x(\d+), client at (\d+),(\d+)", min(60, left()), pos)
            time.sleep(2)
            if check("gmines: window created", mw is not None):
                wx, wy, ww, wh, cx, cy = map(int, mw.groups())
                d.click(cx + 14, cy + 14)                        # cell 0,0: no mine around -> flood fill
                m, _ = ser.wait_re(r"GUITEST mines open 0,0 opened=(\d+)", 20, pos)
                check("gmines: left click opens and floods", m is not None and int(m.group(1)) > 1, m.group(0) if m else "")
                d.click(cx + 1 * 28 + 14, cy + 3 * 28 + 14, button=2)
                m, _ = ser.wait_re(r"GUITEST mines flag 1,3=1", 20, pos)
                check("gmines: right click (WM_RBUTTONDOWN) flags a cell", m is not None)
                time.sleep(1.5)
                d.move(cx + ww + 40, cy)
                d.screenshot("14-mines")
                pos = len(ser.text())
                d.click(wx + ww - 24, wy + 16)
                m, _ = ser.wait_re(r"gmines.exe exited with code 0", 20, pos)
                check("gmines: closed", m is not None)

            # ---- 7b. resources: string table, version info, icon, bitmap, menu, dialog template
            resources_test(d, ser, check, launch)

        # ---- 7c. the newer controls and the common dialogs (win32/comctl32, comdlg32, user32 controls2.c)
        for name in (a.only.split(",") if a.only else ["controls", "filedlg", "fonts", "bidi", "clipboard", "dragdrop"]):
            {"controls": controls_test, "filedlg": filedlg_test, "fonts": fonts_test,
             "bidi": lambda *q: bidi_test(*q, os.path.join(os.path.dirname(os.path.abspath(a.out)), "fonts")), "clipboard": clipboard_test,
             "dragdrop": dragdrop_test}[name](d, ser, check, launch)

        # ---- 8. idle: composition only on change
        time.sleep(2)
        if a.only:
            raise SkipRest()
        pos = len(ser.text())
        d.key("ctrl-alt-p")
        m1, _ = ser.wait_re(r"\[gui\] stats: (\d+) frames, (\d+) Kpixels composed, compose (\d+) ms, GUI threads busy (\d+) ms", 10, pos)
        t1 = time.time()
        time.sleep(5)
        pos = len(ser.text())
        d.key("ctrl-alt-p")
        secs = max(1.0, (time.time() - t1) / 5)            # the limits are for 5 s; waiting and typing take time too
        m2, _ = ser.wait_re(r"\[gui\] stats: (\d+) frames, (\d+) Kpixels composed, compose (\d+) ms, GUI threads busy (\d+) ms", 10, pos)
        if m1 and m2:
            frames = int(m2.group(1)) - int(m1.group(1))
            kpix = int(m2.group(2)) - int(m1.group(2))
            busy = int(m2.group(4)) - int(m1.group(4))
            check("idle: only the clock changes (<= 12 frames, < 400 Kpixels in 5 s)", frames <= 12 * secs and kpix < 400 * secs,
                  "%d frames, %d Kpixels in 5 s with the clock running" % (frames, kpix))
            check("idle: GUI threads use < 5%% of a CPU", busy < 250, "%d ms of work in 5 s, without KVM" % busy)
        else:
            check("idle statistics", False)

        # ---- 9. close the clock and paint windows, then Start > Shut down
        for title in ("Clock", "Paint \\(DIB section\\)"):
            ms = list(re.finditer(r"\[gui\] window \S+ \"%s\" .* at (\d+),(\d+) size (\d+)x(\d+)" % title, ser.text()))
            if ms:
                x, y, w, h = map(int, ms[-1].groups())
                pos = len(ser.text())
                d.click(x + w - 24, y + 16)
                ser.wait_re(r"exited with code", 15, pos)
        time.sleep(1)
        d.screenshot("15-after-close")
        check("windows closed: desktop empty again", "clock closed" in ser.text() and "paint closed" in ser.text())
        items = start_menu()
        if "shutdown" in items:
            d.move(*items["shutdown"])
            try:
                mon.cmd("mouse_button 1"); time.sleep(0.15); mon.cmd("mouse_button 0")
            except OSError:
                pass                                         # QEMU may be gone already
        try:
            rc = qemu.wait(timeout=min(60, left()))
            check("Start > Shut down powers off", rc == 0)
        except subprocess.TimeoutExpired:
            check("Start > Shut down powers off", False)
    except SkipRest:
        items = start_menu()
        if "shutdown" in items:
            d.move(*items["shutdown"])
            mon.cmd("mouse_button 1"); time.sleep(0.15); mon.cmd("mouse_button 0")
        try:
            check("Start > Shut down powers off", qemu.wait(timeout=60) == 0)
        except subprocess.TimeoutExpired:
            check("Start > Shut down powers off", False)
    except Exception as e:  # noqa: BLE001
        check("driver", False, repr(e))
    finally:
        if qemu.poll() is None:
            qemu.kill()
            qemu.wait()
        qemu_err.seek(0)
        err = [l for l in qemu_err.read().splitlines() if "waiting for connection" not in l]
        if err:
            print("QEMU said:\n  " + "\n  ".join(err[-10:]), flush=True)
        qemu_err.close()
        for f in os.listdir(tmp):
            os.unlink(os.path.join(tmp, f))
        os.rmdir(tmp)
    print("== %d passed, %d failed" % (results.count(True), results.count(False)))
    return 0 if results and all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
