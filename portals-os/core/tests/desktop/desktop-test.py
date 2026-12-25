#!/usr/bin/env python3
"""desktop-test.py - the Portals desktop programs (core/apps) used like a person would.

Boots the image twice on the same disk (no snapshot). The programs report where their
buttons and items are through OutputDebugString ("[explorer] ...", "[files] ...",
"[settings] ...", "[taskmgr] ...", "[terminal] ...", "[notepad] ...", "[run] ..." in
the serial log); the test clicks and types through the QEMU monitor (PS/2 mouse and
keyboard), reads the log and looks at screenshots; at the end it reads the files the
programs wrote back from the disk image with mtools. Prints "PASS name" / "FAIL name";
exits 1 if a check failed. QEMU is always ended (the process this script started).
Standard library only.

  --only shell | explorer | notepad | terminal | taskmgr | settings
        one part alone on a fresh boot (no second boot, no disk checks)
"""
import argparse, importlib.util, os, re, shlex, subprocess, sys, tempfile, time


def load_guitest(path):
    spec = importlib.util.spec_from_file_location("guitest", path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


KEYS = {" ": "spc", ",": "comma", ".": "dot", "!": "shift-1", "-": "minus", "\\": "backslash", ":": "shift-semicolon", "/": "slash",
        "_": "shift-minus", "=": "equal", ";": "semicolon", "(": "shift-9", ")": "shift-0", "\"": "shift-apostrophe"}


class Run:
    def __init__(self, a, gt, boot_no, results):
        self.a, self.gt, self.results = a, gt, results
        self.tmp = tempfile.mkdtemp(prefix="portals-desktop-")
        ser_path, mon_path = os.path.join(self.tmp, "serial.sock"), os.path.join(self.tmp, "monitor.sock")
        accel = ["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.W_OK) else []
        audio = ["-audiodev", "none,id=snd0", "-device", "intel-hda", "-device", "hda-duplex,audiodev=snd0"] if a.audio else []
        cmd = ["qemu-system-x86_64", "-machine", "q35", "-m", "512M", "-smp", "2", *accel, *audio, *shlex.split(a.extra),
               "-drive", "if=pflash,format=raw,readonly=on,file=" + a.code,
               "-drive", "if=pflash,format=raw,file=" + a.vars,
               "-drive", "format=raw,file=" + a.img,
               *(["-nic", "user,model=e1000"] if a.nic else ["-net", "none"]), "-display", "none", "-no-reboot",
               "-chardev", "socket,id=ser0,path=%s,server=on,wait=on" % ser_path, "-serial", "chardev:ser0",
               "-monitor", "unix:%s,server=on,wait=off" % mon_path]
        self.qemu = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stderr=open(os.path.join(self.tmp, "qemu.err"), "w"))
        self.ser = gt.Serial(ser_path, os.path.join(a.work, "serial-%d.log" % boot_no))
        self.mon = gt.Monitor(mon_path)
        self.d = gt.Desktop(self.mon, self.tmp, os.path.join(a.work, "shots"))
        self.pos = 0
        self.W, self.H = 1280, 800

    # ---- the log -----------------------------------------------------------------
    def text(self):
        return self.ser.text()

    def mark(self):
        self.pos = len(self.text())
        return self.pos

    def wait(self, pattern, timeout=40, start=None):
        m, end = self.ser.wait_re(pattern, timeout, self.pos if start is None else start)
        return m

    def since(self, start):
        return self.text()[start:]

    def find_all(self, pattern, start=0):
        return list(re.finditer(pattern, self.text()[start:]))

    def last(self, pattern, start=0):
        ms = self.find_all(pattern, start)
        return ms[-1] if ms else None

    def check(self, name, ok, detail=""):
        print("%s %s%s" % ("PASS" if ok else "FAIL", name, (" (" + str(detail) + ")") if detail and not ok else ""), flush=True)
        self.results.append(bool(ok))
        return bool(ok)

    # ---- input ---------------------------------------------------------------------
    def key(self, k, hold=40):
        self.mon.cmd("sendkey %s %d" % (k, hold))
        time.sleep(0.12 + hold / 1000.0)

    def type(self, s):
        for ch in s:
            if ch.isalpha() and ch.isupper():
                self.key("shift-" + ch.lower())
            else:
                self.key(KEYS.get(ch, ch))

    def click(self, x, y, button=1):
        self.d.click(int(x), int(y), button)

    def rclick(self, x, y):
        self.d.click(int(x), int(y), 2)

    def keys(self, *ks):
        for k in ks:
            self.key(k)

    def uac_yes(self, timeout=30):
        """The kernel's consent prompt on the secure desktop: click Yes. Returns the program it asked about."""
        m = self.wait(r"\[gui\] UAC: consent prompt for (\S+) on the secure desktop \(Yes/No\) .* yes=(\d+),(\d+)", timeout)
        if not m: return None
        time.sleep(1.5)
        self.click(int(m.group(2)), int(m.group(3)))
        return m.group(1)

    def msgbox(self, title, timeout=15):
        m = self.wait(r'\[gui\] MessageBox "%s" open: (.*)' % re.escape(title), timeout)
        if m: time.sleep(0.8)
        return m.group(1) if m else None

    def dblclick(self, x, y):
        self.d.move(int(x), int(y))
        for _ in range(2):
            self.mon.cmd("mouse_button 1"); time.sleep(0.07)
            self.mon.cmd("mouse_button 0"); time.sleep(0.10)
        time.sleep(0.4)

    def shot(self, name):
        w, h, px = self.d.screenshot(name)
        self.W, self.H = w, h
        return w, h, px

    def px(self, x, y):
        return self.d.pixel(int(x), int(y))

    # ---- what the programs told us -------------------------------------------------
    def bar(self, start=0):
        """The taskbar's buttons from its last listing: {'start': (x, y), 'pinned': {exe: (x, y)}, 'windows': [(hwnd, title, exe, active, x, y)], ...}"""
        t = self.text()
        i = t.rfind("[explorer] taskbar: ")
        j = t.rfind("[explorer] taskbar start at", 0, i)
        blk = t[j:i] if i >= 0 and j >= 0 else ""
        out = {"pinned": {}, "windows": []}
        m = re.search(r"taskbar start at (\d+),(\d+)", blk)
        if m: out["start"] = (int(m.group(1)), int(m.group(2)))
        for m in re.finditer(r"taskbar pinned (\S+) at (\d+),(\d+)", blk): out["pinned"][m.group(1)] = (int(m.group(2)), int(m.group(3)))
        for m in re.finditer(r'taskbar window (\S+) "(.*)" \((\S*)\)( active)? at (\d+),(\d+)', blk):
            out["windows"].append((m.group(1), m.group(2), m.group(3), bool(m.group(4)), int(m.group(5)), int(m.group(6))))
        for k in ("clock", "volume", "network"):
            m = re.search(r"taskbar %s at (\d+),(\d+)" % k, blk)
            if m: out[k] = (int(m.group(1)), int(m.group(2)))
        return out

    def bar_window(self, exe, nth=0):
        ws = [w for w in self.bar()["windows"] if w[2].lower() == exe]
        return ws[nth] if len(ws) > nth else None

    def start_items(self, start):
        """After the Start menu listed itself (from log position start): (mode, count, query, {exe: (x, y)}, {button: (x, y)})"""
        m = self.wait(r"\[explorer\] start menu listed", 20, start)
        t = self.text()
        i = t.rfind("[explorer] start menu listed")
        j = max(t.rfind("[explorer] start menu pinned:", 0, i), t.rfind("[explorer] start menu all:", 0, i), t.rfind("[explorer] start menu search:", 0, i))
        blk = t[j:i] if m and j >= 0 else ""
        h = re.search(r'start menu (\w+): (\d+) items, query "(.*)"', blk)
        items, order, btn = {}, [], {}
        for mm in re.finditer(r"start item (\S+) at (\d+),(\d+)", blk):
            items[mm.group(1)] = (int(mm.group(2)), int(mm.group(3))); order.append(mm.group(1))
        for mm in re.finditer(r"start (?:button|power) (\w+) at (\d+),(\d+)", blk): btn[mm.group(1)] = (int(mm.group(2)), int(mm.group(3)))
        return (h.group(1) if h else "", int(h.group(2)) if h else 0, h.group(3) if h else "", items, order, btn)

    def files_view(self, start=0, folder=None):
        """The last listing of a Files window after log position start: (folder, {name: (x, y)})"""
        t = self.text()
        ms = [m for m in re.finditer(r'\[files\] folder "(.*)": (\d+) items', t) if m.start() >= start and (folder is None or m.group(1).lower() == folder.lower())]
        if not ms: return None, {}
        m = ms[-1]
        nxt = re.compile(r"\[files\] (?!item )").search(t, m.end())
        blk = t[m.end():nxt.start() if nxt else len(t)]
        return m.group(1), {mm.group(1): (int(mm.group(2)), int(mm.group(3))) for mm in re.finditer(r'\[files\] item "(.*?)"(?: selected)? at (-?\d+),(-?\d+)', blk)}

    def files_ui(self, start=0):
        """Buttons and places of the Files window from its last layout report after start."""
        t = self.text()[start:]
        b = {m.group(1): (int(m.group(2)), int(m.group(3))) for m in re.finditer(r"\[files\] button (\w+) at (-?\d+),(-?\d+)", t)}
        p = {m.group(1): (int(m.group(2)), int(m.group(3))) for m in re.finditer(r'\[files\] place "(.*?)" at (-?\d+),(-?\d+)', t)}
        return b, p

    def settings_hits(self, start=0):
        t = self.text()
        i = t.rfind("[settings] page ", start if start else 0)
        blk = t[i:] if i >= 0 else ""
        nxt = re.search(r"\[settings\] page ", blk[10:])
        return {m.group(1): (int(m.group(2)), int(m.group(3))) for m in re.finditer(r"\[settings\] hit (.+?) at (-?\d+),(-?\d+)", blk)}

    def taskmgr_rows(self):
        t = self.text()
        i = t.rfind("[taskmgr] button endtask at")
        j = t.rfind("processes, cpu", 0, i)
        blk = t[j:i + 80] if i >= 0 and j >= 0 else ""
        rows = [(m.group(1), int(m.group(2)), int(m.group(3)), int(m.group(4))) for m in re.finditer(r"\[taskmgr\] process (\S+) pid (\d+) at (\d+),(\d+)", blk)]
        m = re.search(r"button endtask at (\d+),(\d+)", blk)
        tabs = {mm.group(1): (int(mm.group(2)), int(mm.group(3))) for mm in re.finditer(r"\[taskmgr\] tab (\w+) at (\d+),(\d+)", self.text()[i:])} if i >= 0 else {}
        return rows, (int(m.group(1)), int(m.group(2))) if m else None, tabs

    def stop(self):
        try:
            self.mon.sock.sendall(b"quit\n")
        except OSError:
            pass
        try:
            self.qemu.wait(10)
        except subprocess.TimeoutExpired:
            self.qemu.kill()

    def wait_off(self, timeout=60):
        try:
            self.qemu.wait(timeout)
            return True
        except subprocess.TimeoutExpired:
            return False


def near(c, want, tol=40):
    return all(abs(a - b) <= tol for a, b in zip(c, want))


NOTE_LINE1 = "Gr\u00fc\u00dfe aus Portals \u2713 \u65e5\u672c"      # the first line of C:\NOTE.TXT (run.sh puts it on the image as UTF-8)


def boot(r):
    c = r.check
    m = r.wait(r"\[explorer\] shell ready: (\d+)x(\d+), (\d+) programs, desktop (\d+) icons", 400)
    if not c("explorer.exe starts as the shell (\"desktop\" in STARTUP.TXT, Winlogon\\Shell)", m is not None and "[gui] shell: explorer.exe started" in r.text()):
        raise RuntimeError("no shell")
    r.W, r.H = int(m.group(1)), int(m.group(2))
    time.sleep(2)
    r.d.home()
    r.d.move(r.W // 2 + 250, r.H // 2 - 60)
    return r.W, r.H


def close_active(r, exe, wait=20):
    """Alt+F4 on the active window; wait for its program to end."""
    p = r.mark()
    r.key("alt-f4")
    m = r.wait(r"\[portals\] %s exited with code" % re.escape(exe), wait, p)
    time.sleep(1.0)
    return m is not None


# ======================================================================================================
def part_shell(r):
    c = r.check
    W, H = r.W, r.H
    t = r.text()
    c("the kernel's built-in taskbar steps aside (SetTaskmanWindow)", "the built-in taskbar is off" in t)
    r.shot("01-desktop")
    b = r.bar()
    c("taskbar drawn by explorer.exe: brown bar, Start tile in the centre", near(r.px(10, H - 10), (0x22, 0x17, 0x0F), 16) and "start" in b and
      near(r.px(b["start"][0] - 9, b["start"][1] - 9), (0xF0, 0x90, 0x40), 50), "%s %s" % (r.px(10, H - 10), b.get("start")))
    c("pinned programs on the taskbar (File Explorer, Terminal, Settings, Task Manager)", all(e in b["pinned"] for e in ("explorer.exe", "terminal.exe", "settings.exe", "taskmgr.exe")), b["pinned"])
    c("desktop icons: This PC and Recycle Bin", re.search(r'desktop icon "This PC" at (\d+),(\d+)', t) and 'desktop icon "Recycle Bin"' in t)
    c("wallpaper drawn by the shell's desktop window (SetShellWindow)", near(r.px(W - 30, 30), (0x1A, 0x11, 0x0B), 30) and r.px(W // 2, H - 80)[0] > 0x50, r.px(W // 2, H - 80))
    cx, cy = b["clock"]
    bright = sum(1 for yy in range(cy - 18, cy + 18) for xx in range(cx - 44, cx + 44) if r.px(xx, yy)[0] > 170)
    c("tray: clock and date drawn", 60 < bright < 2500, bright)
    c("the window manager got the user's theme from the shell (SH_THEME: accent, dark)", re.search(r"\[gui\] theme: accent E8731A, dark", t) is not None)

    # ---- Start menu: shortcuts (.lnk), the Windows key, All apps, search ------------------------------
    ms = re.search(r"\[explorer\] start menu shortcuts: (\d+) made, (\d+) there \((.*)\)", t)
    mp = re.search(r"\[explorer\] programs: (\d+) \((\d+) from Start Menu shortcuts\)", t)
    c("first start: shortcuts of the desktop's programs written to the Start Menu folder (IShellLink + IPersistFile::Save)",
      ms is not None and int(ms.group(2)) >= 6 and "Start Menu\\Programs" in ms.group(3), ms.group(0) if ms else "")
    c("the Start menu's programs come from the .lnk files (IPersistFile::Load, IShellLink::GetPath)", mp is not None and int(mp.group(2)) >= 6, mp.group(0) if mp else "")
    p0 = r.mark()
    r.key("meta_l")
    opened = r.wait(r"\[explorer\] start menu open", 20)
    mode, n, q, items, order, btn = r.start_items(p0)
    time.sleep(1)
    r.shot("02-start-menu")
    c("the Windows key opens the Start menu (WM_SYSCOMMAND SC_TASKLIST from win32k)", opened is not None and mode == "pinned")
    c("Start menu: pinned programs (File Explorer, Settings, Terminal, Task Manager, Notepad, Run)",
      order[:6] == ["explorer.exe", "settings.exe", "terminal.exe", "taskmgr.exe", "notepad.exe", "run.exe"], order)
    if items:
        x, y = items["explorer.exe"]
        c("Start menu drawn: dark rounded panel with coloured icons", near(r.px(x - 60, y - 120), (0x2B, 0x1E, 0x15), 16) and max(r.px(x, y - 18)) > 0xA0, "%s %s" % (r.px(x - 60, y - 120), r.px(x, y - 18)))
    if "allapps" in btn:
        p1 = r.mark()
        r.click(*btn["allapps"])
        mode, n, q, items, order, btn = r.start_items(p1)
        time.sleep(0.8)
        r.shot("03-start-all-apps")
        c("Start menu: All apps lists the installed programs by name", mode == "all" and order[:3] == ["explorer.exe", "notepad.exe", "run.exe"] and "terminal.exe" in order, order)
        # right-click: pin Notepad to the taskbar
        if "notepad.exe" in items:
            p2 = r.mark()
            r.rclick(*items["notepad.exe"])
            mm = r.wait(r"\[explorer\] start item menu: open, unpin from start, pin to taskbar", 10)
            time.sleep(0.9)
            r.shot("04-start-item-menu")
            r.keys("down", "down", "down", "ret")
            mpin = r.wait(r"\[explorer\] pinned to taskbar: notepad.exe", 10, p2)
            time.sleep(1.2)
            c("Start menu: right-click > Pin to taskbar pins the program (kept in HKCU\\Software\\Portals\\Shell)",
              mm is not None and mpin is not None and "notepad.exe" in r.bar()["pinned"], r.bar()["pinned"])
    p1 = r.mark()
    r.type("note")
    r.wait(r'start menu search: \d+ items, query "note"', 20)
    mode, n, q, items, order, btn = r.start_items(p1)
    time.sleep(0.8)
    r.shot("05-start-search")
    c("Start menu: typing filters (\"note\" leaves Notepad)", mode == "search" and q == "note" and order[:1] == ["notepad.exe"] and "explorer.exe" not in items, order)
    p2 = r.mark()
    r.key("ret")
    mn = r.wait(r"\[notepad\] window (\S+) at", 60)
    c("Start menu: Enter starts the best match (Notepad)", mn is not None and r.wait(r"\[explorer\] start menu closed", 5, p2) is not None)
    time.sleep(2)

    # ---- the taskbar: right-click a running window's button > Close window; unpin -----------------------
    w = r.bar_window("notepad.exe")
    c("taskbar: a button for the running window, on its pinned place", w is not None and "notepad.exe" not in r.bar()["pinned"], r.bar())
    if w:
        p = r.mark()
        r.rclick(w[4], w[5])
        mm = r.wait(r"\[explorer\] taskbar menu: unpin, close", 10)
        time.sleep(0.9)
        r.shot("06-taskbar-menu")
        r.keys("down", "down", "ret")
        mc = r.wait(r"\[explorer\] taskbar menu: close", 10, p)
        mx = r.wait(r"\[portals\] notepad.exe exited with code", 20, p)
        time.sleep(1.2)
        c("taskbar: right-click > Close window closes it (WM_SYSCOMMAND SC_CLOSE)", mm is not None and mc is not None and mx is not None and r.bar_window("notepad.exe") is None)
    b = r.bar()
    if "notepad.exe" in b["pinned"]:
        p = r.mark()
        r.rclick(*b["pinned"]["notepad.exe"])
        mm = r.wait(r"\[explorer\] taskbar menu: open, unpin", 10)
        time.sleep(0.9)
        r.keys("down", "down", "ret")
        mu = r.wait(r"\[explorer\] unpinned from taskbar: notepad.exe", 10, p)
        time.sleep(1.2)
        ok_unpin = mm is not None and mu is not None and "notepad.exe" not in r.bar()["pinned"]
        # ... and pin it again for the second boot: through the Start menu
        p = r.mark()
        r.key("meta_l")
        mode, n, q, items, order, btn = r.start_items(p)
        if "notepad.exe" in items:
            r.rclick(*items["notepad.exe"])
            r.wait(r"\[explorer\] start item menu", 10)
            time.sleep(0.9)
            r.keys("down", "down", "down", "ret")
            r.wait(r"\[explorer\] pinned to taskbar: notepad.exe", 10, p)
            time.sleep(0.8)
        r.key("esc")
        time.sleep(0.8)
        c("taskbar: right-click a pinned program > Unpin from taskbar; pinned again from Start", ok_unpin and "notepad.exe" in r.bar()["pinned"], r.bar()["pinned"])

    # ---- hot keys: Win+R (Run), Win+E (File Explorer), Win+I (Settings) ------------------------------
    p = r.mark()
    r.key("meta_l-r")
    m = r.wait(r"\[run\] dialog open, edit at (\d+),(\d+)", 30)
    time.sleep(1)
    r.shot("07-run-dialog")
    c("Win+R opens the Run dialog (run.exe)", m is not None)
    r.key("esc")
    c("Run: Esc closes it", r.wait(r"\[portals\] run.exe exited with code 0", 15, p) is not None)
    time.sleep(0.8)
    p = r.mark()
    r.key("meta_l-e")
    mf = r.wait(r"\[files\] window (\S+) at (-?\d+),(-?\d+) size (\d+)x(\d+)", 60)
    c("Win+E opens File Explorer (a second explorer.exe: the file manager)", mf is not None)
    time.sleep(2)
    p = r.mark()
    r.key("meta_l-i")
    mset = r.wait(r"\[settings\] window (\S+) at", 60)
    c("Win+I opens Settings", mset is not None)
    time.sleep(2.5)
    b = r.bar()
    wf, ws = r.bar_window("explorer.exe"), r.bar_window("settings.exe")
    c("taskbar: one button per running window (shell hook: HSHELL_WINDOWCREATED)", len(b["windows"]) == 2 and wf and ws, b["windows"])
    r.d.move(W // 2 + 300, 40)
    r.shot("08-taskbar-two-windows")
    if wf and ws:
        c("taskbar: the active window's button is marked (accent line), the other one is not", near(r.px(ws[4], H - 7), (0xE8, 0x73, 0x1A), 40) and not near(r.px(wf[4], H - 7), (0xE8, 0x73, 0x1A), 40),
          "%s %s" % (r.px(ws[4], H - 7), r.px(wf[4], H - 7)))
        p = r.mark()
        r.click(wf[4], wf[5])
        ma = r.wait(r'\[explorer\] active window (\S+) ".*File Explorer', 15)
        c("taskbar: clicking a button brings that window to the front", ma is not None and ma.group(1) == wf[0])
        p = r.mark()
        r.click(wf[4], wf[5])
        mm = r.wait(r"\[explorer\] taskbar click: minimise", 10)
        time.sleep(1)
        ma = r.wait(r'\[explorer\] active window (\S+) "', 10, p)
        c("taskbar: clicking the active window's button minimises it", mm is not None and ma is not None and ma.group(1) == ws[0], ma.group(0) if ma else "")
        r.click(wf[4], wf[5])
        r.wait(r'\[explorer\] active window \S+ ".*File Explorer', 10)
    p = r.mark()
    r.mon.cmd("sendkey alt-tab 2200")
    m1 = r.wait(r"\[explorer\] alt-tab: (\d+) windows, selected (\d+)", 10)
    time.sleep(0.9)
    r.shot("09-alt-tab")
    m2 = r.wait(r'\[explorer\] alt-tab: switch to (\S+) "(.*)"', 15, p)
    c("Alt+Tab: the switcher lists the windows and releasing Alt switches (Settings)", m1 is not None and m1.group(1) == "2" and m2 is not None and "Settings" in m2.group(2), m2.group(0) if m2 else m1)
    time.sleep(1.5)
    close_active(r, "settings.exe")
    close_active(r, "explorer.exe")
    # ---- desktop icons, tray flyout, Win+D ----------------------------------------------------------
    mi = r.last(r'desktop icon "This PC" at (\d+),(\d+)')
    if mi:
        p = r.mark()
        r.dblclick(int(mi.group(1)), int(mi.group(2)))
        mo = r.wait(r'\[files\] folder "This PC": (\d+) items', 60)
        time.sleep(2)
        r.shot("10-this-pc")
        c("desktop: double-clicking This PC opens it in File Explorer (the drives)", mo is not None and int(mo.group(1)) >= 1)
        p = r.mark()
        r.key("meta_l-d")
        md = r.wait(r"\[explorer\] show desktop: (\d+) windows minimised", 15)
        c("Win+D shows the desktop (every window minimised)", md is not None and int(md.group(1)) >= 1)
        r.key("meta_l-d")
        time.sleep(1.5)
        close_active(r, "explorer.exe")
    b = r.bar()
    if "clock" in b:
        p = r.mark()
        r.click(*b["clock"])
        mf = r.wait(r"\[explorer\] flyout calendar open", 10)
        time.sleep(1)
        r.shot("11-calendar")
        c("tray: clicking the clock opens the calendar", mf is not None)
        r.key("esc")
        time.sleep(0.5)


# ======================================================================================================
def part_explorer(r):
    c = r.check
    W, H = r.W, r.H
    DOCS = "C:\\Users\\User\\Documents"
    p = r.mark()
    r.key("meta_l-e")
    mf = r.wait(r"\[files\] window (\S+) at (-?\d+),(-?\d+) size (\d+)x(\d+)", 60)
    if not c("File Explorer opens (Win+E)", mf is not None):
        return
    time.sleep(2.5)
    btns, places = r.files_ui()
    folder, view = r.files_view()
    c("explorer: opens the home folder with places, toolbar and details list", (folder or "").lower() == "c:\\users\\user" and "Documents" in view and "newfolder" in btns and
      all(k in places for k in ("Home", "Desktop", "Documents", "Downloads", "This PC", "Local Disk (C:)", "Recycle Bin")), "%s %s" % (folder, sorted(places)))
    r.d.move(W - 60, 300)
    r.shot("20-explorer")
    p = r.mark()
    r.click(*places["Documents"])
    m = r.wait(r'\[files\] folder "C:\\Users\\User\\Documents": (\d+) items', 20)
    c("explorer: navigate with the navigation pane (Documents)", m is not None)
    time.sleep(1)
    # breadcrumbs, back, up
    crumbs = {mm.group(1): (int(mm.group(2)), int(mm.group(3))) for mm in re.finditer(r'\[files\] crumb "(.*?)" at (\d+),(\d+)', r.since(p))}
    if "C:\\Users" in crumbs:
        p = r.mark()
        r.click(*crumbs["C:\\Users"])
        m = r.wait(r'\[files\] folder "C:\\Users": (\d+) items', 20)
        time.sleep(1)
        f2, v2 = r.files_view(p)
        c("explorer: clicking a part of the address bar goes to that folder (breadcrumbs)", m is not None and "User" in v2, sorted(v2))
        btns, places = r.files_ui(p)
        p = r.mark()
        r.click(*btns["back"])
        m = r.wait(r'\[files\] folder "C:\\Users\\User\\Documents"', 20)
        c("explorer: Back returns to the previous folder", m is not None)
        time.sleep(0.8)
        btns, places = r.files_ui(p)
        p = r.mark()
        r.click(*btns["up"])
        m = r.wait(r'\[files\] folder "C:\\Users\\User": ', 20)
        time.sleep(0.8)
        btns, places = r.files_ui(p)
        p2 = r.mark()
        r.click(*btns["back"])
        m2 = r.wait(r'\[files\] folder "C:\\Users\\User\\Documents"', 20)
        c("explorer: Up goes to the parent folder, Back comes back", m is not None and m2 is not None)
        time.sleep(0.8)
    else:
        c("explorer: clicking a part of the address bar goes to that folder (breadcrumbs)", False, crumbs)
    btns, places = r.files_ui()
    # ---- new folder, rename, F2 --------------------------------------------------------------------
    p = r.mark()
    r.click(*btns["newfolder"])
    m = r.wait(r'\[files\] rename box for "New folder" at (\d+),(\d+)', 20)
    c("explorer: New folder creates it and starts renaming", m is not None and '[files] created folder "New folder"' in r.since(p))
    r.type("projects")
    r.key("ret")
    m = r.wait(r'\[files\] renamed "New folder" -> "projects"', 20)
    c("explorer: typing a name and Enter renames the new folder", m is not None)
    time.sleep(1)
    p = r.mark()
    r.key("f2")
    m = r.wait(r'\[files\] rename box for "projects"', 20)
    r.type("work")
    r.key("ret")
    m2 = r.wait(r'\[files\] renamed "projects" -> "work"', 20)
    c("explorer: F2 renames the selected item", m is not None and m2 is not None)
    time.sleep(1)
    # ---- copy and paste through the clipboard ------------------------------------------------------
    p = r.mark()
    r.key("ctrl-c")
    m = r.wait(r"\[files\] copied 1 item to the clipboard", 15)
    r.key("ctrl-v")
    m2 = r.wait(r'\[files\] pasted 1 item into "C:\\Users\\User\\Documents"', 30)
    time.sleep(1)
    folder, view = r.files_view(p)
    c("explorer: Ctrl+C / Ctrl+V copies through the clipboard (CF_HDROP): \"work - Copy\" appears", m is not None and m2 is not None and "work - Copy" in view and "work" in view, sorted(view))
    r.shot("21-explorer-copy")
    # ---- delete to the Recycle Bin, restore ---------------------------------------------------------
    if "work - Copy" in view:
        p = r.mark()
        r.click(*view["work - Copy"])
        r.key("delete")
        m = r.wait(r'\[files\] deleted "work - Copy" \(to the Recycle Bin\)', 20)
        time.sleep(1)
        folder, view2 = r.files_view(p)
        p2 = r.mark()
        r.click(*places["Recycle Bin"])
        mrb = r.wait(r'\[files\] folder "Recycle Bin": (\d+) items', 20)
        time.sleep(1)
        f3, vrb = r.files_view(p2)
        rb_btns, _ = r.files_ui(p2)
        c("explorer: Delete moves the item to the volume's Recycle Bin ($Recycle.Bin: $R data + $I record)", m is not None and "FAILED" not in r.since(p) and "work - Copy" not in view2 and mrb is not None and "work - Copy" in vrb, sorted(vrb))
        r.d.move(W - 60, 500)
        r.shot("22-explorer-recycle-bin")
        if "work - Copy" in vrb and "restore" in rb_btns:
            p3 = r.mark()
            r.click(*vrb["work - Copy"])
            time.sleep(0.4)
            r.click(*rb_btns["restore"])
            mr = r.wait(r'\[files\] restored "work - Copy" -> "C:\\Users\\User\\Documents\\work - Copy"', 20)
            time.sleep(1)
            f4, v4 = r.files_view(p3)
            r.click(*places["Documents"])
            r.wait(r'\[files\] folder "C:\\Users\\User\\Documents"', 20, p3)
            time.sleep(1)
            f5, v5 = r.files_view(p3, DOCS)
            c("explorer: Restore in the Recycle Bin puts the item back where it was", mr is not None and "work - Copy" not in v4 and "work - Copy" in v5, "%s | %s" % (sorted(v4), sorted(v5)))
        else:
            c("explorer: Restore in the Recycle Bin puts the item back where it was", False, sorted(rb_btns))
            r.click(*places["Documents"]); time.sleep(1.5)
    # ---- Shift+Delete: for good, after a question ---------------------------------------------------
    folder, view = r.files_view(0, DOCS)
    if "work - Copy" in view:
        p = r.mark()
        r.click(*view["work - Copy"])
        r.key("shift-delete")
        q = r.msgbox("Delete")
        r.shot("23-explorer-delete-confirm")
        r.keys("left", "ret")                              # the default is No
        m = r.wait(r'\[files\] deleted "work - Copy" \(permanently\)', 20)
        time.sleep(1)
        folder, view2 = r.files_view(p, DOCS)
        c("explorer: Shift+Delete asks, then deletes for good", q is not None and "permanently delete" in q and m is not None and "work - Copy" not in view2 and "work" in view2, "%s %s" % (q, sorted(view2)))
    else:
        c("explorer: Shift+Delete asks, then deletes for good", False, sorted(view))
    # ---- properties: general + security --------------------------------------------------------------
    folder, view = r.files_view(0, DOCS)
    btns, places = r.files_ui()
    if "work" in view:
        p = r.mark()
        r.click(*view["work"])
        r.click(*btns["properties"])
        m = r.wait(r'\[files\] properties "work": (\d+) bytes, (\d+) files, (\d+) folders, owner "(.*?)", (\d+) access entries \((.*?): (.*?)\); OK at (\d+),(\d+)', 20)
        time.sleep(1)
        r.shot("24-explorer-properties")
        c("explorer: Properties shows size, dates and the security summary (owner, access entries)", m is not None and m.group(4) != "" and int(m.group(5)) >= 1 and m.group(7) != "-", m.group(0) if m else "")
        if m:
            r.click(int(m.group(8)), int(m.group(9)))
        time.sleep(1)
    # ---- views and sorting ----------------------------------------------------------------------------
    p = r.mark()
    r.click(*btns["view"])
    mv = r.wait(r"\[files\] view: large icons", 10)
    time.sleep(1)
    r.shot("25-explorer-large-icons")
    r.click(*btns["view"])
    mv2 = r.wait(r"\[files\] view: details", 10)
    c("explorer: View switches between details and large icons", mv is not None and mv2 is not None)
    cols = {int(mm.group(1)): (int(mm.group(2)), int(mm.group(3))) for mm in re.finditer(r"\[files\] column (\d) at (\d+),(\d+)", r.text())}
    if 0 in cols:
        p = r.mark()
        r.click(*cols[0])
        ms = r.wait(r"\[files\] sort by 0 descending", 10)
        r.click(*cols[1])
        ms2 = r.wait(r"\[files\] sort by 1 ascending", 10)
        r.click(*cols[0])
        r.wait(r"\[files\] sort by 0 ascending", 10)
        c("explorer: clicking a column header sorts (and reverses)", ms is not None and ms2 is not None)
    time.sleep(0.8)
    # ---- a large copy: the progress window ---------------------------------------------------------------
    p = r.mark()
    r.click(*places["Local Disk (C:)"])
    r.wait(r'\[files\] folder "C:\\": (\d+) items', 20)
    time.sleep(1)
    f, vc = r.files_view(p)
    c("explorer: the system's own folders stay out of sight ($Recycle.Bin)", "$Recycle.Bin" not in vc and "PORTALS" in vc, sorted(vc))
    if "BIG.BIN" in vc:
        r.click(*vc["BIG.BIN"])
        time.sleep(0.4)
        r.key("ctrl-c")
        r.wait(r"\[files\] copied 1 item to the clipboard", 15, p)
        p = r.mark()
        r.click(*places["Documents"])
        r.wait(r'\[files\] folder "C:\\Users\\User\\Documents"', 20)
        time.sleep(1)
        p = r.mark()
        r.key("ctrl-v")
        mpw = r.wait(r"\[files\] progress window: Copying 1 items, (\d+) KB; cancel at (\d+),(\d+)", 60)
        time.sleep(0.4)
        r.shot("26-explorer-progress")
        mpd = r.wait(r"\[files\] progress done: 1 of 1 items, (\d+) KB", 240, p)
        mpp = r.wait(r'\[files\] pasted 1 item into "C:\\Users\\User\\Documents"', 30, p)
        time.sleep(1)
        f, vd = r.files_view(p, DOCS)
        c("explorer: a large copy shows the progress window and finishes (6 MB file)", mpw is not None and mpd is not None and mpp is not None and int(mpd.group(1)) >= 5800 and "BIG.BIN" in vd,
          "%s %s %s" % (mpw.group(0) if mpw else None, mpd.group(0) if mpd else None, sorted(vd)))
    else:
        c("explorer: a large copy shows the progress window and finishes (6 MB file)", False, sorted(vc))
    # ---- a second window: live refresh, drag and drop ---------------------------------------------------
    p = r.mark()
    r.key("meta_l-e")
    m2 = r.wait(r"\[files\] window (\S+) at (-?\d+),(-?\d+) size (\d+)x(\d+)", 60)
    c("Win+E opens another File Explorer window", m2 is not None)
    time.sleep(2.5)
    wins = [w for w in r.bar()["windows"] if w[2].lower() == "explorer.exe"]
    if m2 and len(wins) == 2:
        bx, by, bw, bh = int(m2.group(2)), int(m2.group(3)), int(m2.group(4)), int(m2.group(5))
        first = [w for w in wins if w[0] != m2.group(1)][0]
        # the second window makes a folder in Documents; the first one (showing Documents) must list it by itself
        b2, pl2 = r.files_ui(p)
        p = r.mark()
        r.click(*pl2["Documents"])
        r.wait(r'\[files\] folder "C:\\Users\\User\\Documents"', 20)
        time.sleep(1)
        p = r.mark()
        r.key("ctrl-shift-n")
        r.wait(r'\[files\] rename box for "New folder"', 20)
        r.type("live")
        r.key("ret")
        r.wait(r'\[files\] renamed "New folder" -> "live"', 20)
        mref = r.wait(r"\[files\] refresh \(change notification\)", 30, p)
        time.sleep(2)
        # the second window back to the home folder (the drop target); then the first to the front
        p = r.mark()
        r.click(*pl2["Home"])
        r.wait(r'\[files\] folder "C:\\Users\\User": ', 20)
        time.sleep(1)
        p = r.mark()
        r.click(first[4], first[5])
        r.wait(r'\[files\] folder "C:\\Users\\User\\Documents"', 20)
        time.sleep(1.5)
        folder, view = r.files_view(p, DOCS)
        c("explorer: live refresh (ReadDirectoryChangesW): a folder made in another window appears by itself", mref is not None and "live" in view, sorted(view))
        fx, fw = int(mf.group(2)), int(mf.group(4))
        tx_, ty_ = bx + bw - 14, by + 320                  # a spot of the second window's list that the first one does not cover
        if "live" in view and tx_ < W and tx_ > fx + fw + 2:
            p = r.mark()
            sx, sy = view["live"]
            r.d.drag(sx, sy, tx_, ty_, steps=10)
            md = r.wait(r'\[files\] dropped 1 item into "C:\\Users\\User" \((moved|copied)\)', 40)
            time.sleep(1.5)
            r.shot("27-explorer-drag-drop")
            folder, v1 = r.files_view(p, DOCS)
            folder, v2 = r.files_view(p, "C:\\Users\\User")
            c("explorer: drag and drop between two windows moves the folder (OLE drag, CF_HDROP)", md is not None and "live" in v2 and "live" not in v1,
              "%s | %s | %s" % (md.group(0) if md else None, sorted(v1), sorted(v2)))
        else:
            c("explorer: drag and drop between two windows moves the folder (OLE drag, CF_HDROP)", False, "no source item or target: %s %s" % (sorted(view), (tx_, ty_)))
    # ---- the file type: a .txt opens in Notepad --------------------------------------------------------
    p = r.mark()
    btns, places = r.files_ui()
    r.click(*places["Local Disk (C:)"])
    r.wait(r'\[files\] folder "C:\\": (\d+) items', 20)
    time.sleep(1)
    f, vc = r.files_view(p)
    if "NOTE.TXT" in vc:
        p = r.mark()
        r.dblclick(*vc["NOTE.TXT"])
        mo = r.wait(r'\[notepad\] opened "C:\\NOTE.TXT": (\d+) bytes, (\d+) characters, (\d+) lines, (\S+), (\S+), first line "(.*)"', 60)
        time.sleep(1.5)
        r.shot("28-txt-opens-in-notepad")
        c("file association: double-clicking a .txt opens it in Notepad (HKCR\\.txt -> txtfile -> shell\\open\\command)", mo is not None and mo.group(6) == NOTE_LINE1, mo.group(0) if mo else "")
        if mo: close_active(r, "notepad.exe")
    else:
        c("file association: double-clicking a .txt opens it in Notepad (HKCR\\.txt -> txtfile -> shell\\open\\command)", False, sorted(vc))
    close_active(r, "explorer.exe")
    close_active(r, "explorer.exe")


# ======================================================================================================
def part_notepad(r):
    c = r.check
    W, H = r.W, r.H
    p = r.mark()
    r.key("meta_l-r")
    m = r.wait(r"\[run\] dialog open, edit at (\d+),(\d+)", 30)
    time.sleep(1)
    r.type("c:\\note.txt")
    r.key("ret")
    mo = r.wait(r'\[notepad\] opened "C:\\note.txt": (\d+) bytes, (\d+) characters, (\d+) lines, (\S+), (\S+), first line "(.*)"', 60)
    mw = r.wait(r"\[notepad\] window (\S+) at (-?\d+),(-?\d+) size (\d+)x(\d+), text at (\d+),(\d+)", 30, p)
    c("Run: a document's name opens it with its program (ShellExecute: .txt -> Notepad)", m is not None and mo is not None and mw is not None)
    if not (mo and mw):
        return
    c("Notepad: reads UTF-8 with non-ASCII text (umlauts, a check mark, kanji)", mo.group(4) == "utf-8" and mo.group(5) == "crlf" and mo.group(6) == NOTE_LINE1 and mo.group(3) == "4", mo.group(0))
    tx, ty = int(mw.group(6)), int(mw.group(7))
    mbar_y, file_x, format_x = ty - 21, tx + 15, tx + 109          # the menu bar above the text
    time.sleep(1.5)
    r.d.move(W - 100, H - 200)
    r.shot("30-notepad")
    c("Notepad drawn: dark page, light text, status bar", near(r.px(tx + 400, ty + 200), (0x1B, 0x13, 0x0D), 12) and
      sum(1 for xx in range(tx, tx + 200) for yy in range(ty, ty + 18) if r.px(xx, yy)[0] > 150) > 80, r.px(tx + 400, ty + 200))
    # find
    p = r.mark()
    r.key("ctrl-f")
    mfb = r.wait(r"\[notepad\] find bar open, edit at (\d+),(\d+)", 10)
    r.type("fox")
    r.key("ret")
    mfd = r.wait(r'\[notepad\] find "fox": match at (\d+) \(line 3\)', 10)
    time.sleep(0.8)
    r.shot("31-notepad-find")
    r.key("ret")
    mfd2 = r.wait(r'\[notepad\] find "fox": match at (\d+)', 10, r.pos + 10) if mfd else None
    c("Notepad: Ctrl+F finds text (the match is selected; Enter finds the next)", mfb is not None and mfd is not None and mfd2 is not None and mfd2.group(1) == mfd.group(1), mfd.group(0) if mfd else "")
    r.key("esc")
    time.sleep(0.5)
    # word wrap off and on again (Format menu)
    p = r.mark()
    r.click(format_x, mbar_y)
    time.sleep(1)
    r.shot("32-notepad-menu")
    r.keys("down", "ret")
    moff = r.wait(r"\[notepad\] word wrap off: (\d+) visual lines", 10)
    time.sleep(0.8)
    r.shot("33-notepad-no-wrap")
    r.click(format_x, mbar_y)
    time.sleep(1)
    r.keys("down", "ret")
    mon = r.wait(r"\[notepad\] word wrap on: (\d+) visual lines", 10)
    c("Notepad: word wrap (Format menu): the long line takes two lines with it, one without", moff is not None and mon is not None and int(moff.group(1)) == 4 and int(mon.group(1)) == 5,
      "%s %s" % (moff.group(0) if moff else None, mon.group(0) if mon else None))
    # type, choose UTF-16, save as
    r.key("ctrl-end")
    r.type("added by the test")
    p = r.mark()
    r.click(file_x, mbar_y)
    time.sleep(1)
    for _ in range(6): r.key("down")
    r.key("right")
    time.sleep(0.6)
    r.keys("down", "down", "down")
    time.sleep(0.4)
    r.shot("34-notepad-encoding-menu")
    r.key("ret")
    menc = r.wait(r"\[notepad\] encoding: utf-16le", 10)
    p = r.mark()
    r.key("ctrl-shift-s")
    md = r.wait(r"\[gui\] file dialog name box at (\d+),(\d+)", 30)
    time.sleep(1.5)
    r.shot("35-notepad-save-as")
    r.type("c:\\users\\user\\documents\\wide.txt")       # (the dialog opens in the file's folder, C:\)
    r.key("ret")
    msv = r.wait(r'(?i)\[notepad\] saved "C:\\Users\\User\\Documents\\wide.txt": (\d+) bytes, (\d+) characters, utf-16le, crlf', 30)
    c("Notepad: File > Encoding > UTF-16 LE and Save as (the common Save dialog) writes the file", menc is not None and md is not None and msv is not None and int(msv.group(1)) == 2 + 2 * (int(msv.group(2)) + 3),
      msv.group(0) if msv else "")
    time.sleep(1)
    close_active(r, "notepad.exe")
    # reopen it: by name through Run
    p = r.mark()
    r.key("meta_l-r")
    r.wait(r"\[run\] dialog open", 30)
    time.sleep(1)
    r.type("notepad c:\\users\\user\\documents\\wide.txt")
    r.key("ret")
    mo2 = r.wait(r'\[notepad\] opened ".*wide.txt": (\d+) bytes, (\d+) characters, (\d+) lines, (\S+), (\S+), first line "(.*)"', 60)
    time.sleep(1.5)
    r.shot("36-notepad-reopened")
    c("Notepad: the UTF-16 file opens again with the same text (non-ASCII kept)", mo2 is not None and mo2.group(4) == "utf-16le" and mo2.group(6) == NOTE_LINE1 and msv is not None and mo2.group(2) == msv.group(2),
      mo2.group(0) if mo2 else "")
    # a new UTF-8 file with typed text: Ctrl+N, type, Ctrl+S
    p = r.mark()
    r.key("ctrl-n")
    time.sleep(0.8)
    r.type("plain text, saved as utf-8")
    r.key("ctrl-s")
    md = r.wait(r"\[gui\] file dialog name box at (\d+),(\d+)", 30)
    time.sleep(1.5)
    r.type("plain")
    r.key("ret")
    msv2 = r.wait(r'\[notepad\] saved "C:\\Users\\User\\Documents\\plain.txt": 26 bytes, 26 characters, utf-8, crlf', 30)
    c("Notepad: a new document typed and saved as UTF-8 (Ctrl+N, Ctrl+S)", msv2 is not None)
    time.sleep(0.8)
    close_active(r, "notepad.exe")


# ======================================================================================================
def part_terminal(r):
    c = r.check
    W, H = r.W, r.H
    p = r.mark()
    r.key("meta_l-r")
    m = r.wait(r"\[run\] dialog open, edit at (\d+),(\d+)", 30)
    time.sleep(1)
    r.type("terminal")
    r.key("ret")
    mc = r.wait(r"\[terminal\] window (\S+) at (-?\d+),(-?\d+) size (\d+)x(\d+), (\d+)x(\d+) cells of (\d+)x(\d+), text at (\d+),(\d+)", 60, p)
    c("Win+R: the Run dialog starts a program by name (terminal)", m is not None and mc is not None)
    c("terminal: terminal.exe hosts cmd.exe in a console session (its output comes to the window)", r.wait(r"\[terminal\] out: Type HELP for the list of commands", 30, p) is not None)
    time.sleep(1.5)
    if not mc:
        return
    c("terminal: the window fits the work area", int(mc.group(3)) + int(mc.group(5)) <= H - 48, mc.group(0))
    tx, ty, cw, chh = int(mc.group(10)), int(mc.group(11)), int(mc.group(8)), int(mc.group(9))
    p = r.mark()
    r.type("cls")
    r.key("ret")
    time.sleep(1.2)
    r.type("hello")
    r.key("ret")
    m = r.wait(r"\[terminal\] out: RESULT hello OK", 40)
    c("terminal: a console program runs in the window (hello.exe)", m is not None and "[terminal] out: Hello from a Windows program on Portals!" in r.since(p))
    time.sleep(1.5)
    r.d.move(tx + 60 * cw, ty + 12 * chh)
    r.shot("40-terminal")
    c("terminal: TrueType monospace text on the dark background", near(r.px(tx + 70 * cw, ty + 2 * chh), (0x1A, 0x12, 0x0C), 10) and
      sum(1 for xx in range(tx, tx + 15 * cw) for yy in range(ty + 3 * chh, ty + 4 * chh) if r.px(xx, yy)[0] > 150) > 60)
    # ---- the console API: colours, the cursor, VT sequences, reading a line (contest.exe) -----------
    p = r.mark()
    r.type("cls")
    r.key("ret")
    time.sleep(1.2)
    r.type("contest")
    r.key("ret")
    mq = r.wait(r"\[terminal\] out: AT COLUMN 20|\[terminal\] out: GREEN VT", 40)
    time.sleep(2)
    r.type("Portals")
    r.key("ret")
    mh = r.wait(r"\[terminal\] out: (?:name\? Portals)?CONTEST hello Portals, (\d+) columns, row (\d+)", 30)
    time.sleep(1.2)
    r.shot("40b-terminal-console-api")
    def row_pixels(row, c0, c1, test):
        return sum(1 for xx in range(tx + c0 * cw, tx + c1 * cw) for yy in range(ty + row * chh, ty + (row + 1) * chh) if test(r.px(xx, yy)))
    bright = lambda q: q[0] > 150
    # after cls: an empty line, the prompt with "contest", "CONTEST start", then the lines looked at here
    red = row_pixels(3, 0, 8, lambda q: q[0] > 170 and q[1] < 160 and q[2] < 140)
    gap = row_pixels(4, 0, 19, bright)
    at20 = row_pixels(4, 20, 32, bright)
    green = row_pixels(5, 0, 8, lambda q: q[1] > 130 and q[1] > q[0] + 20 and q[1] > q[2] + 40)
    c("terminal: WriteConsoleW / ReadConsoleW: the program writes, reads the typed line and answers", mq is not None and mh is not None and "[terminal] out: CONTEST start" in r.since(p), mh.group(0) if mh else "")
    c("terminal: SetConsoleTextAttribute colours the text (red)", red > 40, red)
    c("terminal: SetConsoleCursorPosition moves the cursor (text at column 20 of its row; GetConsoleScreenBufferInfo gave the row)", gap == 0 and at20 > 60 and mh is not None and mh.group(2) == "4", "%d %d %s" % (gap, at20, mh.group(0) if mh else ""))
    c("terminal: VT sequences (ESC[32m: green)", green > 40, green)
    r.type("cls")
    r.key("ret")
    time.sleep(1.2)
    p = r.mark()
    r.type("hello")
    r.key("ret")
    r.wait(r"\[terminal\] out: RESULT hello OK", 40)
    time.sleep(1.5)
    # select "RESULT hello OK" (row 3 after cls: prompt, greeting, result) with the mouse, Ctrl+C
    p = r.mark()
    yrow = ty + 3 * chh + chh // 2
    r.d.drag(tx + 2, yrow, tx + 15 * cw - 3, yrow, steps=6)
    ms = r.wait(r"\[terminal\] selection (\d+) cells", 15)
    time.sleep(0.6)
    r.shot("41-terminal-selection")
    r.key("ctrl-c")
    mcp = r.wait(r'\[terminal\] copied (\d+) characters: "(.*)"', 15)
    c("terminal: selecting with the mouse and Ctrl+C copies the program's output", ms is not None and mcp is not None and mcp.group(2) == "RESULT hello OK", mcp.group(0) if mcp else ms)
    p = r.mark()
    r.key("ctrl-v")
    mp = r.wait(r"\[terminal\] pasted (\d+) characters", 15)
    c("terminal: Ctrl+V pastes from the clipboard into the input line", mp is not None and mcp is not None and mp.group(1) == mcp.group(1))
    r.key("esc")
    time.sleep(0.5)
    # the same text arrives in Notepad
    p = r.mark()
    r.type("start notepad")
    r.key("ret")
    mn = r.wait(r"\[notepad\] window (\S+) at", 60)
    time.sleep(2)
    r.key("ctrl-v")
    mpn = r.wait(r"\[notepad\] pasted 15 characters", 15)
    time.sleep(0.8)
    r.shot("42-terminal-output-in-notepad")
    c("the copied output pastes into Notepad (CF_UNICODETEXT across programs)", mn is not None and mpn is not None)
    if mn:
        p = r.mark()
        r.key("alt-f4")
        r.msgbox("Notepad")                                # unsaved changes: Yes / No / Cancel
        r.keys("right", "ret")
        r.wait(r"\[portals\] notepad.exe exited with code", 20, p)
        time.sleep(1)
    # scrollback: more lines than the window has, then the wheel
        c("closing Notepad gives the terminal the keyboard again (the next window is activated)", r.wait(r'\[explorer\] active window \S+ "Terminal', 15, p) is not None)
    p = r.mark()
    r.type("dir c:\\portals\\apps")
    r.key("ret")
    r.wait(r"\[terminal\] out: .* File\(s\)", 40)
    time.sleep(1.5)
    before = [r.px(tx + xx, ty + chh // 2 + 2) for xx in range(0, 40 * cw, 3)]
    r.d.move(tx + 200, ty + 200)
    r.d.wheel(4)
    time.sleep(1.2)
    r.shot("43-terminal-scrollback")
    after = [r.px(tx + xx, ty + chh // 2 + 2) for xx in range(0, 40 * cw, 3)]
    c("terminal: the wheel scrolls back through earlier output", before != after)
    r.d.wheel(-6)
    time.sleep(0.6)
    # the desktop shows the user's Desktop folder: a folder made there appears as an icon by itself
    p = r.mark()
    r.type("mkdir c:\\users\\user\\desktop\\Stuff")
    r.key("ret")
    mdi = r.wait(r'\[explorer\] desktop icon "Stuff" at (\d+),(\d+)', 30)
    c("desktop: what is in the user's Desktop folder shows as icons, live (a folder made in the terminal)", mdi is not None)
    p = r.mark()
    r.type("exit")
    r.key("ret")
    c("terminal: \"exit\" ends the shell and the window closes", r.wait(r"\[portals\] terminal.exe exited with code", 20, p) is not None)
    time.sleep(1)


# ======================================================================================================
def part_taskmgr(r):
    c = r.check
    W, H = r.W, r.H
    # something to list and to end: a Notepad
    p = r.mark()
    r.key("meta_l-r")
    r.wait(r"\[run\] dialog open", 30)
    time.sleep(1)
    r.type("notepad")
    r.key("ret")
    r.wait(r"\[notepad\] window (\S+) at", 60)
    time.sleep(1.5)
    p = r.mark()
    r.key("ctrl-shift-esc")
    mt = r.wait(r"\[taskmgr\] window \S+ at", 60)
    r.wait(r"\[taskmgr\] button endtask at", 20, p)
    time.sleep(2.5)
    rows, endbtn, tabs = r.taskmgr_rows()
    names = [x[0].lower() for x in rows]
    c("Ctrl+Shift+Esc opens Task Manager", mt is not None)
    c("Task Manager lists the processes (explorer, notepad, services, taskmgr)", all(n in names for n in ("explorer.exe", "notepad.exe", "services.exe", "taskmgr.exe")), names)
    r.d.move(W - 50, 200)
    r.shot("50-taskmgr")
    target = [x for x in rows if x[0].lower() == "notepad.exe"]
    if target and endbtn:
        p = r.mark()
        r.click(target[0][2], target[0][3])
        time.sleep(0.6)
        r.click(*endbtn)
        me = r.wait(r"\[taskmgr\] end task notepad.exe pid %d: ok" % target[0][1], 20)
        mx = r.wait(r"\[portals\] notepad.exe exited with code 1 ", 20, p)
        time.sleep(2)
        rows2, _, _ = r.taskmgr_rows()
        c("Task Manager: End task ends the process (TerminateProcess) and its window's taskbar button goes",
          me is not None and mx is not None and "notepad.exe" not in [x[0].lower() for x in rows2] and r.bar_window("notepad.exe") is None, [x[0] for x in rows2])
    else:
        c("Task Manager: End task ends the process (TerminateProcess) and its window's taskbar button goes", False, names)
    if "performance" in tabs:
        p = r.mark()
        time.sleep(4)
        r.click(*tabs["performance"])
        mp = r.wait(r"\[taskmgr\] tab performance: cpu (\d+)% memory (\d+)% \((\d+) samples\), (\d+) processor graphs, busiest (\d+)%", 15)
        time.sleep(2.5)
        r.shot("51-taskmgr-performance")
        ncpu = int(mp.group(4)) if mp else 0
        c("Task Manager: performance graphs: CPU, every logical processor (SystemProcessorPerformanceInformation), memory",
          mp is not None and int(mp.group(3)) >= 3 and 0 < int(mp.group(2)) < 100 and ncpu >= 1 and ("-smp" not in " ".join(r.qemu.args) or ncpu >= 2), mp.group(0) if mp else "")
    # ---- services: list, start (needs an administrator: the consent prompt), stop ----------------------
    def services(start):
        t = r.since(start)
        rows = {m.group(1): (m.group(2), int(m.group(3)), int(m.group(4)), int(m.group(5))) for m in re.finditer(r"\[taskmgr\] service (\S+) state (\S+) pid (\d+)(?: selected)? at (\d+),(\d+)", t)}
        b = {m.group(1): (int(m.group(2)), int(m.group(3))) for m in re.finditer(r"\[taskmgr\] button (svc\w+) at (\d+),(\d+)", t)}
        return rows, b
    if "services" in tabs:
        p = r.mark()
        r.click(*tabs["services"])
        r.wait(r"\[taskmgr\] services listed", 20)
        time.sleep(1)
        rows, b = services(p)
        r.shot("52-taskmgr-services")
        c("Task Manager: Services lists what the service control manager has (EnumServicesStatusEx)", "portalsdemo" in rows and rows["portalsdemo"][0] == "Stopped" and "svcstart" in b, rows)
        if "portalsdemo" in rows and "svcstart" in b:
            p = r.mark()
            r.click(rows["portalsdemo"][2], rows["portalsdemo"][3])
            r.wait(r"\[taskmgr\] services listed", 10)
            time.sleep(0.6)
            p = r.mark()
            r.click(*b["svcstart"])
            md = r.wait(r"\[taskmgr\] service portalsdemo start: failed \(5\)", 20)
            q = r.msgbox("Task Manager")
            r.shot("53-taskmgr-needs-admin")
            r.key("ret")                                   # Yes: open again as administrator
            prog = r.uac_yes()
            mw = r.wait(r"\[taskmgr\] window \S+ at .* \(elevated\)", 60, p)
            p2 = mw.end() if mw else r.mark()
            r.wait(r"\[taskmgr\] services listed", 20, p2)
            time.sleep(2)
            c("Task Manager: a standard token may not start a service; \"as administrator\" goes through the consent prompt (ShellExecute runas)",
              md is not None and q is not None and prog == "taskmgr.exe" and mw is not None, "%s %s %s" % (bool(md), prog, bool(mw)))
            rows, b = services(p2)
            if "portalsdemo" in rows and "svcstart" in b:
                p3 = r.mark()
                r.click(rows["portalsdemo"][2], rows["portalsdemo"][3])
                r.wait(r"\[taskmgr\] services listed", 10)
                time.sleep(0.6)
                p3 = r.mark()
                r.click(*b["svcstart"])
                ms = r.wait(r"\[taskmgr\] service portalsdemo start: ok", 30)
                mrun = r.wait(r"\[taskmgr\] service portalsdemo state Running pid (\d+)", 30, p3)
                msv = r.wait(r"\[svcdemo\] portalsdemo: running as SYSTEM", 10, p3)
                time.sleep(1.5)
                r.shot("54-taskmgr-service-running")
                c("Task Manager: Start starts the service through the SCM (StartService); it runs as SYSTEM", ms is not None and mrun is not None and int(mrun.group(1)) > 0 and msv is not None)
                p4 = r.mark()
                r.click(*b["svcstop"])
                mst = r.wait(r"\[taskmgr\] service portalsdemo stop: ok", 30)
                mstop = r.wait(r"\[taskmgr\] service portalsdemo state Stopped pid 0", 30, p4)
                c("Task Manager: Stop stops it (ControlService SERVICE_CONTROL_STOP)", mst is not None and mstop is not None)
            else:
                c("Task Manager: Start starts the service through the SCM (StartService); it runs as SYSTEM", False, rows)
    time.sleep(1)
    close_active(r, "taskmgr.exe")


# ======================================================================================================
def part_settings(r):
    c = r.check
    W, H = r.W, r.H
    p = r.mark()
    r.key("meta_l-i")
    mset = r.wait(r"\[settings\] window (\S+) at", 60)
    if not c("Settings opens (Win+I)", mset is not None):
        return W, H
    time.sleep(2.5)
    hits = r.settings_hits()
    r.d.move(W - 40, 300)
    r.shot("60-settings-system")
    c("Settings: two panes: System, Network & internet, Personalisation, Apps, Accounts, Time & language, About",
      all("nav " + k in hits for k in ("system", "network", "personalisation", "apps", "accounts", "time", "about")) and all("tab " + k in hits for k in ("display", "sound", "power")), sorted(hits)[-12:])
    c("Settings: System > Display lists the modes (EnumDisplaySettings)", "mode 1280x960" in hits and "mode %dx%d" % (W, H) in hits, sorted(hits)[:6])

    def go(nav, page):
        h = r.settings_hits()
        p = r.mark()
        if nav not in h: return {}
        r.click(*h[nav])
        r.wait(r"\[settings\] page " + page, 15)
        time.sleep(1.2)
        return r.settings_hits(p)

    # ---- sound: the volume slider and mute (IAudioEndpointVolume) -----------------------------------
    hits = go("tab sound", "sound")
    if "volume" in hits and "mute" in hits:
        vx, vy = hits["volume"]
        p = r.mark()
        r.click(vx - 60, vy)
        mv = r.wait(r"\[settings\] sound: volume (\d+) mute 0 \((audio endpoint: (\d+)% mute (\d)|no audio device)\)", 15)
        time.sleep(1)
        r.d.move(W - 40, 300)
        r.shot("61-settings-sound")
        okv = mv is not None and 15 <= int(mv.group(1)) <= 45 and (not r.a.audio or (mv.group(3) is not None and abs(int(mv.group(3)) - int(mv.group(1))) <= 1))
        c("Settings: Sound: the slider sets the master volume (IAudioEndpointVolume reads it back)", okv, mv.group(0) if mv else "")
        p = r.mark()
        r.click(*r.settings_hits()["mute"])
        mm = r.wait(r"\[settings\] sound: volume (\d+) mute 1 \((audio endpoint: (\d+)% mute (\d)|no audio device)\)", 15)
        c("Settings: Sound: mute", mm is not None and (not r.a.audio or mm.group(4) == "1"), mm.group(0) if mm else "")
        time.sleep(0.8)
        r.click(*r.settings_hits()["mute"])
        r.wait(r"\[settings\] sound: volume (\d+) mute 0", 15, r.pos + 10)
        time.sleep(0.5)
    else:
        c("Settings: Sound: the slider sets the master volume (IAudioEndpointVolume reads it back)", False, sorted(hits))
    # ---- power -----------------------------------------------------------------------------------
    hits = go("tab power", "power")
    r.shot("62-settings-power")
    if "lid nothing" in hits:
        p = r.mark()
        r.click(*hits["lid nothing"])
        ml = r.wait(r"\[settings\] lid action 0", 10)
        r.click(*r.settings_hits()["lid off"])
        ml2 = r.wait(r"\[settings\] lid action 1", 10)
        c("Settings: Power: battery state and what closing the lid does", ml is not None and ml2 is not None)
    else:
        c("Settings: Power: battery state and what closing the lid does", False, sorted(hits))
    # ---- display: another resolution, kept ---------------------------------------------------------
    hits = go("tab display", "display")
    nw, nh = 1280, 960
    if "mode 1280x960" in hits:
        p = r.mark()
        r.click(*hits["mode 1280x960"])
        mk = r.wait(r"\[gui\] display mode 1280x960", 40)
        me = r.wait(r"\[explorer\] screen 1280x960, work area 1280x912", 30, p)
        time.sleep(2.5)
        r.d.x = min(r.d.x, nw - 1); r.d.y = min(r.d.y, nh - 1)
        r.d.move(nw - 40, 300)
        w2, h2, _ = r.shot("63-settings-new-mode")
        c("Settings: choosing a mode changes the resolution (ChangeDisplaySettings); the shell follows (WM_DISPLAYCHANGE, work area)",
          mk is not None and me is not None and (w2, h2) == (nw, nh), "%s %s %dx%d" % (bool(mk), bool(me), w2, h2))
        c("taskbar at the bottom of the new screen", near(r.px(10, nh - 10), (0x22, 0x17, 0x0F), 16), r.px(10, nh - 10))
        hits = r.settings_hits(p)
        if "keep" in hits:
            p2 = r.mark()
            r.click(*hits["keep"])
            mk2 = r.wait(r"\[gui\] display: mode 1280x960 saved in the registry", 20)
            c("Settings: \"Keep changes\" saves the mode (CDS_UPDATEREGISTRY -> the registry)", mk2 is not None)
        else:
            c("Settings: \"Keep changes\" saves the mode (CDS_UPDATEREGISTRY -> the registry)", False, sorted(hits))
        W, H = nw, nh
        r.W, r.H = W, H
        time.sleep(1.5)
    else:
        c("Settings: choosing a mode changes the resolution (ChangeDisplaySettings); the shell follows (WM_DISPLAYCHANGE, work area)", False, sorted(hits))
    # ---- personalisation: wallpaper colour, accent, light and dark, applied live ---------------------
    hits = go("nav personalisation", "personalisation")
    r.d.move(W - 40, 300)
    r.shot("64-settings-personalisation")
    if "browse" in hits:
        p = r.mark()
        r.click(*hits["browse"])
        md = r.wait(r"\[gui\] file dialog name box at (\d+),(\d+)", 30)
        time.sleep(1.5)
        r.type("c:\\wall.bmp")
        r.key("ret")
        mpic = r.wait(r"\[settings\] wallpaper picture C:\\wall.bmp", 20)
        mimg = r.wait(r"\[explorer\] wallpaper: image 64x48", 20, p)
        time.sleep(2)
        r.shot("64b-wallpaper-picture")
        c("Settings: wallpaper: a BMP picture chosen with the Open dialog fills the desktop at once (left half blue, right half red)",
          md is not None and mpic is not None and mimg is not None and near(r.px(40, H - 120), (0x20, 0x60, 0xA0), 16) and near(r.px(W - 12, 300), (0xA0, 0x30, 0x30), 16), "%s %s" % (r.px(40, H - 120), r.px(W - 12, 300)))
        hits = r.settings_hits()
    if "wallcolour 2E3B2A" in hits:
        p = r.mark()
        r.click(*hits["wallcolour 2E3B2A"])
        mw = r.wait(r"\[explorer\] settings changed", 20)
        time.sleep(2)
        r.shot("65-wallpaper-colour")
        c("Settings: wallpaper: a solid colour is applied to the desktop at once", mw is not None and near(r.px(40, H - 120), (0x2E, 0x3B, 0x2A), 12) and near(r.px(W - 12, 300), (0x2E, 0x3B, 0x2A), 12), r.px(40, H - 120))
    else:
        c("Settings: wallpaper: a solid colour is applied to the desktop at once", False, sorted(hits))
    hits = r.settings_hits()
    if "accent 4F8A4B" in hits:
        p = r.mark()
        r.click(*hits["accent 4F8A4B"])
        ma = r.wait(r"\[explorer\] settings changed: accent 4F8A4B", 20)
        mg = r.wait(r"\[gui\] theme: accent 4F8A4B, dark", 10, p)
        time.sleep(2)
        ws = r.bar_window("settings.exe")
        r.d.move(W - 40, 300)
        r.shot("66-accent-green")
        c("Settings: the accent colour is stored in the registry; the shell and the window manager follow at once (WM_SETTINGCHANGE, SH_THEME)",
          ma is not None and mg is not None and ws is not None and near(r.px(ws[4], H - 7), (0x4F, 0x8A, 0x4B), 30), "%s %s %s" % (bool(ma), bool(mg), r.px(ws[4], H - 7) if ws else None))
    else:
        c("Settings: the accent colour is stored in the registry; the shell and the window manager follow at once (WM_SETTINGCHANGE, SH_THEME)", False, sorted(hits))
    hits = r.settings_hits()
    if "mode light" in hits:
        p = r.mark()
        r.click(*hits["mode light"])
        ml = r.wait(r"\[gui\] theme: accent 4F8A4B, light", 15)
        time.sleep(2)
        r.d.move(W - 40, 300)
        r.shot("67-light-mode")
        hx, hy = r.settings_hits()["nav about"]
        c("Settings: light mode: the programs repaint light at once", ml is not None and min(r.px(W // 2 + 200, hy + 150)) > 0xE0, r.px(W // 2 + 200, hy + 150))
        r.click(*r.settings_hits()["mode dark"])
        r.wait(r"\[gui\] theme: accent 4F8A4B, dark", 15, p + 10)
        time.sleep(1.5)
    else:
        c("Settings: light mode: the programs repaint light at once", False, sorted(hits))
    # ---- time & language -----------------------------------------------------------------------------
    hits = go("nav time", "time")
    r.shot("68-settings-time")
    if "zone 60" in hits:
        p = r.mark()
        r.click(*hits["zone 60"])
        mz = r.wait(r"\[settings\] time zone bias -60: ok", 15)
        c("Settings: Time & language: the time zone (SetTimeZoneInformation)", mz is not None)
        time.sleep(1)
    else:
        c("Settings: Time & language: the time zone (SetTimeZoneInformation)", False, sorted(hits))
    r.d.move(W // 2 + 100, H // 2)
    r.d.wheel(-10)
    time.sleep(1.5)
    hits = r.settings_hits()
    if "clock24" in hits:
        b = r.bar()
        cx, cy = b["clock"]
        def clock_pixels(): return [r.px(xx, yy)[0] > 150 for yy in range(cy - 16, cy - 2) for xx in range(cx - 44, cx + 44)]
        before = clock_pixels()
        p = r.mark()
        r.click(*hits["clock24"])
        m12 = r.wait(r"\[settings\] clock: 12-hour", 15)
        r.wait(r"\[explorer\] settings changed", 15, p)
        time.sleep(2)
        r.d.move(W - 40, 300)
        r.shot("69-settings-12-hour-clock")
        after = clock_pixels()
        c("Settings: Time & language: 12-hour clock (HKCU\\Control Panel\\International); the taskbar clock follows", m12 is not None and before != after)
        r.click(*r.settings_hits()["clock24"])
        r.wait(r"\[settings\] clock: 24-hour", 15, p + 10)
        time.sleep(1)
    else:
        c("Settings: Time & language: 12-hour clock (HKCU\\Control Panel\\International); the taskbar clock follows", False, sorted(hits))
    # ---- the region and the keyboard (win32/nls) ----------------------------------------------------------
    def scroll_to(name, tries=14):
        for _ in range(tries):
            hs = r.settings_hits()
            if name in hs and 90 < hs[name][1] < r.H - 120: return hs[name]
            r.d.wheel(-3); time.sleep(0.8)
        return None
    r.d.move(W // 2 + 100, H // 2)
    k = scroll_to("add keyboard")
    if c("Settings: Time & language: regions and keyboards are listed", k is not None and any(x.startswith("region ") for x in r.settings_hits()), sorted(r.settings_hits())):
        r.click(*k); time.sleep(1.2)
        r.d.move(W // 2 + 100, H // 2)
        k = scroll_to("add 00000407"); r.shot("69b-settings-keyboards")
        p = r.mark()
        if k: r.click(*k)
        m = r.wait(r"\[settings\] keyboards: 2, first 00000409: 0", 15)
        t = r.wait(r"\[explorer\] taskbar keyboard ENG at (\d+),(\d+)", 15, p)
        c("... add the German one: the taskbar shows the layout in use", m is not None and t is not None)
        if t:
            r.shot("69c-taskbar-keyboard")
            r.click(int(t.group(1)), int(t.group(2)))
            c("... a click on it takes the next layout", r.wait(r"\[explorer\] taskbar keyboard DEU at", 15, p) is not None)
            r.key("alt-shift"); time.sleep(0.5)
            c("... Alt+Shift goes back", len(r.find_all(r"taskbar keyboard ENG at", p)) >= 2 or r.wait(r"taskbar keyboard ENG at[\s\S]*taskbar keyboard ENG at", 15, p) is not None)
    # ---- apps: default programs -------------------------------------------------------------------------
    p = r.mark()
    hits = go("nav apps", "apps")
    r.d.move(W - 40, 300)
    r.shot("70-settings-apps")
    ma = re.search(r"\[settings\] apps: \.txt opens with (.*)", r.since(p))
    c("Settings: Apps: the program of each file type from the registry (.txt: Notepad)", "assoc .txt" in hits and ma is not None and "notepad.exe" in ma.group(1).lower(), ma.group(0) if ma else sorted(hits)[:5])
    # ---- about -------------------------------------------------------------------------------------------
    p = r.mark()
    hits = go("nav about", "about")
    r.shot("71-settings-about")
    mb = re.search(r"\[settings\] about: Portals Core (\S+), (\d+) processors?, (\d+) MB of memory, (.*)", r.since(p))
    c("Settings: About: Portals Core version, processor, memory", mb is not None and int(mb.group(3)) > 100, mb.group(0) if mb else "")
    # ---- network: adapters, the firewall --------------------------------------------------------------------
    p = r.mark()
    hits = go("nav network", "network")
    r.d.move(W - 40, 300)
    r.shot("72-settings-network")
    mn = re.search(r"\[settings\] network: (\d+) adapters?(?:, first (\S+) (\S+))?; firewall (on|off|unavailable), (\d+) rules", r.since(p))
    c("Settings: Network: adapters and addresses (GetAdaptersInfo), the firewall's state and rules", mn is not None and mn.group(4) == "on" and (not r.a.nic or (int(mn.group(1)) >= 1 and mn.group(3) not in (None, "0.0.0.0"))) and "firewall toggle" in hits,
      mn.group(0) if mn else sorted(hits))
    # ---- accounts: add a user (an administrator's job: Settings starts again elevated) -----------------------
    hits = go("nav accounts", "accounts")
    r.shot("73-settings-accounts")
    c("Settings: Accounts lists the users (NetUserEnum)", "password User" in hits and "user new" in hits, sorted(hits))
    added = False
    if "user new" in hits:
        p = r.mark()
        r.click(*hits["user new"])
        time.sleep(1.2)
        r.type("maria"); r.key("tab"); r.type("pw1234"); r.key("tab"); r.type("pw1234")
        r.key("ret")
        m5 = r.wait(r"\[settings\] accounts: add maria: (\d+)", 15)
        if m5 and m5.group(1) == "5":
            q = r.msgbox("Settings")
            r.shot("74-settings-needs-admin")
            r.key("ret")
            prog = r.uac_yes()
            mw = r.wait(r"\[settings\] window \S+ at .* \(elevated\)", 60, p)
            p2 = mw.end() if mw else r.mark()
            r.wait(r"\[settings\] page accounts", 20, p2)
            time.sleep(2)
            c("Settings: adding a user needs an administrator: Settings starts again elevated through the consent prompt", q is not None and prog == "settings.exe" and mw is not None)
            hits = r.settings_hits(p2)
            if "user new" in hits:
                p = r.mark()
                r.click(*hits["user new"])
                time.sleep(1.2)
                r.type("maria"); r.key("tab"); r.type("pw1234"); r.key("tab"); r.type("pw1234")
                time.sleep(0.5)
                r.shot("75-settings-add-user")
                r.key("ret")
                m5 = r.wait(r"\[settings\] accounts: add maria: (\d+)", 15)
        time.sleep(1.5)
        hits = r.settings_hits()
        r.shot("76-settings-user-added")
        added = m5 is not None and m5.group(1) == "0" and "password maria" in hits
        c("Settings: Accounts: Add account creates the user (NetUserAdd); it is listed", added, "%s %s" % (m5.group(0) if m5 else None, sorted(hits)))
        if added:
            p = r.mark()
            r.click(*hits["password maria"])
            time.sleep(1.2)
            r.type("newpw99"); r.key("tab"); r.type("newpw99"); r.key("ret")
            mpw = r.wait(r"\[settings\] accounts: password of maria: 0", 15)
            c("Settings: Accounts: Change password (NetUserSetInfo level 1003)", mpw is not None)
            time.sleep(1)
    # ---- the firewall: a rule, off and on (elevated Settings) -------------------------------------------------
    p = r.mark()
    hits = go("nav network", "network")
    if "fw new" in hits and added:
        p = r.mark()
        r.click(*hits["fw new"])
        time.sleep(1.2)
        r.type("web"); r.key("tab"); r.type("8080")
        time.sleep(0.5)
        r.shot("77-settings-firewall-rule")
        r.key("ret")
        mr = r.wait(r"\[settings\] firewall rule web allow tcp 8080: ok", 15)
        time.sleep(1.5)
        hits = r.settings_hits()
        c("Settings: firewall: Add a rule (allow TCP 8080); it is listed", mr is not None and "fwdel web" in hits, sorted(hits)[:4])
        p = r.mark()
        r.click(*hits["firewall toggle"])
        moff = r.wait(r"\[settings\] firewall off: ok", 15)
        time.sleep(1)
        r.click(*r.settings_hits()["firewall toggle"])
        mon = r.wait(r"\[settings\] firewall on: ok", 15, p)
        c("Settings: firewall: off and on again", moff is not None and mon is not None)
        time.sleep(1)
        r.shot("78-settings-firewall")
    else:
        c("Settings: firewall: Add a rule (allow TCP 8080); it is listed", False, "%s added=%s" % (sorted(hits)[:4], added))
    close_active(r, "settings.exe")
    return W, H


# ======================================================================================================
def shutdown_from_start(r):
    W, H = r.W, r.H
    p = r.mark()
    r.key("meta_l")
    mode, n, q, items, order, btn = r.start_items(p)
    ok = False
    if "power" in btn:
        p = r.mark()
        r.click(*btn["power"])
        mode, n, q, items, order, btn = r.start_items(p)
        time.sleep(0.8)
        r.shot("80-start-power")
        if "shutdown" in btn:
            r.click(*btn["shutdown"])
            ok = r.wait(r"\[explorer\] power: shut down", 15) is not None
    off = r.wait_off(90)
    r.check("Start > Power > Shut down turns the machine off (ExitWindowsEx)", ok and off, "requested=%s off=%s" % (ok, off))
    return off


def boot2(r, did):
    c = r.check
    m = r.wait(r"\[explorer\] shell ready: (\d+)x(\d+)", 400)
    if not c("second boot: explorer.exe is the shell again", m is not None):
        return
    W, H = int(m.group(1)), int(m.group(2))
    r.W, r.H = W, H
    time.sleep(2)
    r.d.home()
    r.d.move(W // 2, H // 2)
    w2, h2, _ = r.shot("90-second-boot")
    t = r.text()
    if "settings" in did:
        c("the resolution chosen in Settings survived the restart (the registry)", (W, H) == (1280, 960) and (w2, h2) == (1280, 960), "%dx%d screenshot %dx%d" % (W, H, w2, h2))
        c("the accent colour survived the restart (HKCU\\Software\\Portals\\Theme)", "[explorer] theme: accent 4F8A4B" in t and "[gui] theme: accent 4F8A4B, dark" in t)
        c("the wallpaper colour survived the restart", near(r.px(40, H - 120), (0x2E, 0x3B, 0x2A), 12), r.px(40, H - 120))
        c("the user added in Settings is in the account database after the restart (users)", re.search(r"standard user\s+set\s+maria", t) is not None)
        c("the firewall rule added in Settings is loaded after the restart", re.search(r"web\s+allow\s+tcp\s+8080", t) is not None)
    if "shell" in did:
        b = r.bar()
        c("the program pinned to the taskbar is still pinned", "notepad.exe" in b["pinned"], b["pinned"])
        ms = re.search(r"\[explorer\] programs: (\d+) \((\d+) from Start Menu shortcuts\)", t)
        c("second boot: the Start menu reads the shortcuts written in the first", ms is not None and int(ms.group(2)) >= 6 and "start menu shortcuts:" not in t, ms.group(0) if ms else "")
    # the fallback: when explorer.exe ends, the kernel's own taskbar and Start menu are back
    p = r.mark()
    r.key("meta_l-r")
    r.wait(r"\[run\] dialog open", 30)
    time.sleep(1)
    r.type("terminal")
    r.key("ret")
    r.wait(r"\[terminal\] out: Type HELP for the list of commands", 60)
    time.sleep(1.5)
    p = r.mark()
    r.type("taskkill /im explorer.exe")
    r.key("ret")
    mg = r.wait(r"\[gui\] the shell's taskbar is gone: built-in taskbar and Start menu are back", 30)
    time.sleep(2.5)
    r.shot("91-fallback-taskbar")
    c("when explorer.exe ends, win32k's built-in taskbar comes back (fallback)", mg is not None and near(r.px(10, H - 10), (0x22, 0x17, 0x0F), 40) and r.wait(r"\[portals\] explorer.exe exited", 5, p) is not None)


def mtools(img, *args, binary=False):
    """Run an mtools command on the image's FAT partition (it starts at 1 MiB)."""
    try:
        out = subprocess.run([args[0], "-i", img + "@@1M", *args[1:]], capture_output=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if out.returncode != 0: return None
    return out.stdout if binary else out.stdout.decode("utf-8", "replace")


def disk_checks(a, check, did):
    """What the programs left on the disk, read with mtools after the machine is off."""
    img = a.img
    docs = "::/Users/User/Documents"
    if "explorer" in did:
        d = mtools(img, "mdir", "-b", docs) or ""
        h = mtools(img, "mdir", "-b", "::/Users/User") or ""
        big = mtools(img, "mdir", docs + "/BIG.BIN") or ""
        orig = mtools(img, "mtype", "::/BIG.BIN", binary=True)
        copy = mtools(img, "mtype", docs + "/BIG.BIN", binary=True)
        check("disk: Documents has \"work\" (new folder, renamed twice) and no \"work - Copy\" (deleted for good)", "/work/" in d and "work - Copy" not in d, d)
        check("disk: the folder dragged to the other window is in C:\\Users\\User, not in Documents any more", "/live/" in h and "/live/" not in d, h)
        check("disk: the 6 MB file copied with the progress window is identical to its source", orig is not None and copy is not None and len(orig) == 6000000 and orig == copy,
              "%s %s" % (len(orig) if orig else None, len(copy) if copy else None))
        rb = mtools(img, "mdir", "-b", "::/$Recycle.Bin") or ""
        check("disk: the Recycle Bin is empty again after Restore (no $R / $I files left)", "$R" not in rb and "$I" not in rb, rb)
    if "notepad" in did:
        wide = mtools(img, "mtype", docs + "/wide.txt", binary=True)
        text = wide[2:].decode("utf-16-le", "replace") if wide and wide[:2] == b"\xff\xfe" else ""
        check("disk: Notepad's UTF-16 file: byte order mark, the non-ASCII first line, the typed text, CRLF line ends",
              text.startswith(NOTE_LINE1 + "\r\nsecond line\r\n") and text.endswith("added by the test"), repr(text[:60]) + " ... " + repr(text[-30:]))
        plain = mtools(img, "mtype", docs + "/plain.txt", binary=True)
        check("disk: Notepad's UTF-8 file has exactly the typed text (no mark)", plain == b"plain text, saved as utf-8", repr(plain))
    if "shell" in did:
        lnk = mtools(img, "mdir", "-b", "::/ProgramData/Microsoft/Windows/Start Menu/Programs") or ""
        np = mtools(img, "mtype", "::/ProgramData/Microsoft/Windows/Start Menu/Programs/Notepad.lnk", binary=True)
        ok = np is not None and np[:4] == b"\x4c\x00\x00\x00" and np[4:20] == bytes([1, 0x14, 2, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46]) and b"C:\\PORTALS\\APPS\\notepad.exe" in np
        check("disk: the Start Menu folder has real .lnk files (header, class id, the target path)", ok and all(n in lnk for n in ("File Explorer.lnk", "Settings.lnk", "Terminal.lnk", "Task Manager.lnk")), lnk)


PARTS = [("shell", part_shell), ("explorer", part_explorer), ("notepad", part_notepad), ("terminal", part_terminal), ("taskmgr", part_taskmgr), ("settings", part_settings)]


def main():
    ap = argparse.ArgumentParser()
    for n in ("img", "code", "vars", "work", "guitest"):
        ap.add_argument("--" + n, required=True)
    ap.add_argument("--extra", default="")
    ap.add_argument("--only", default="", help="shell,explorer,notepad,terminal,taskmgr,settings: only these parts (one part alone: no second boot)")
    ap.add_argument("--audio", type=int, default=1, help="1: give the machine an HD Audio device (the volume test reads the endpoint back)")
    ap.add_argument("--nic", type=int, default=1, help="1: give the machine a network card (Settings > Network lists it)")
    a = ap.parse_args()
    gt = load_guitest(a.guitest)
    os.makedirs(os.path.join(a.work, "shots"), exist_ok=True)
    only = [x for x in a.only.replace(" ", "").split(",") if x]
    results, did = [], []
    r = Run(a, gt, 1, results)
    off = False
    try:
        boot(r)
        for name, fn in PARTS:
            if only and name not in only: continue
            print("-- %s" % name, flush=True)
            try:
                fn(r)
                did.append(name)
            except Exception as e:                           # a part that stops must not take the others with it
                r.check("%s: the part ran to its end" % name, False, "%s: %s" % (type(e).__name__, e))
                r.shot("99-%s-stopped" % name)
        if len(only) != 1:
            off = shutdown_from_start(r)
    except Exception as e:
        r.check("the run stopped", False, "%s: %s" % (type(e).__name__, e))
    finally:
        r.stop()
    if off:
        r = Run(a, gt, 2, results)
        try:
            boot2(r, did)
        except Exception as e:
            r.check("the second boot stopped", False, "%s: %s" % (type(e).__name__, e))
        finally:
            r.stop()
        disk_checks(a, lambda n, ok, d="": (print("%s %s%s" % ("PASS" if ok else "FAIL", n, (" (" + str(d) + ")") if d and not ok else ""), flush=True), results.append(bool(ok))), did)
    bad = results.count(False)
    print("== desktop: %d checks, %d failed" % (len(results), bad), flush=True)
    sys.exit(1 if bad or not results else 0)


if __name__ == "__main__":
    main()
