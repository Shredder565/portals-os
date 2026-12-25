#!/usr/bin/env python3
"""gui-test.py - setup programs used like a person would, on the Portals desktop in QEMU.

Boots an image with the packages of mkpkg.py in C:\\T, opens them through Win+R and answers their windows with the keyboard:
an .msi for the whole computer (our installer window, the consent prompt, the result), the same one removed from Settings >
Apps; an NSIS installer page by page (licence, components, folder, progress, finish) and its uninstaller from Settings.
Prints PASS / FAIL; screenshots in WORK/shots. The QEMU it ends is the one it started.
"""
import argparse, importlib.util, os, re, sys, time
sys.dont_write_bytecode = True

def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m

def main():
    ap = argparse.ArgumentParser()
    for n in ("img", "code", "vars", "work", "core"): ap.add_argument("--" + n, required=True)
    ap.add_argument("--extra", default=""); ap.add_argument("--only", default="", help="msi, nsis"); ap.add_argument("--nsis", type=int, default=1); ap.add_argument("--real", default="")
    a = ap.parse_args(); a.audio = 0; a.nic = 0
    gt = load("guitest", a.core + "/tests/gui/gui-test.py"); dt = load("desktoptest", a.core + "/tests/desktop/desktop-test.py")
    results = []; r = dt.Run(a, gt, 1, results); c = r.check
    def run(cmd):
        p = r.mark(); r.key("meta_l-r"); r.wait(r"\[run\] dialog open", 40); time.sleep(1.2); r.type(cmd); time.sleep(0.4); r.key("ret"); return p
    def page(name, t=90): return r.wait(r"\[setup\] page " + name, t) is not None
    def settings_remove(name):
        p = r.mark(); r.key("meta_l-i"); r.wait(r"\[settings\] window (\S+) at", 60); time.sleep(2)
        def hits(s): return {m.group(1): (int(m.group(2)), int(m.group(3))) for m in re.finditer(r"\[settings\] hit (.+?) at (\d+),(\d+)", r.since(s))}
        h = hits(p)
        if "nav apps" in h: p = r.mark(); r.click(*h["nav apps"]); r.wait(r"\[settings\] page apps", 30); time.sleep(2.5); h = hits(p)
        r.shot("settings-" + name.split()[0].lower())
        ok = "remove " + name in h
        if ok: p = r.mark(); r.click(*h["remove " + name]); r.msgbox("Settings"); r.key("ret")
        return ok, p
    def close_settings(): r.key("alt-f4"); time.sleep(1.5)
    try:
        c("the desktop is up", r.wait(r"\[explorer\] taskbar start at", 240, 0) is not None); time.sleep(3); r.d.home(); r.d.move(640, 200)
        # ---- an .msi, with its windows ----
        if a.only != "nsis":
            run("C:\\T\\v1.msi"); prog = r.uac_yes(60)
            c("msi: a package for the whole computer asks for consent", prog is not None, prog)
            ok = page("welcome"); time.sleep(1); r.shot("msi-1-welcome"); c("msi: the first page", ok)
            p = r.mark(); r.key("ret"); ok = page("finished", 180); time.sleep(1); r.shot("msi-2-finished"); c("msi: installed", ok); r.key("ret"); time.sleep(1.5)
            ok, p = settings_remove("Portals Test"); c("Settings lists it under Installed apps", ok)
            if ok:
                prog = r.uac_yes(60); time.sleep(1); ok = page("maintenance|remove|\\S+", 60); r.shot("msi-3-remove")
                if re.search(r"page maintenance", r.since(p)): r.key("down"); r.key("ret")
                else: r.key("ret")
                ok = page("finished", 120); time.sleep(1); r.shot("msi-4-removed"); r.key("ret")
                c("msi: removed through Settings", ok and r.wait(r"\[settings\] the uninstaller ended: 0", 30) is not None)
                time.sleep(3); r.shot("settings-after")
            close_settings()
        # ---- a real package ----
        if a.real and a.only != "nsis":
            run("msiexec /i C:\\T\\real.msi WVRTINSTALLED=1"); ok = page("welcome", 120); time.sleep(1); r.shot("real-1"); r.key("alt-a"); time.sleep(0.5); r.key("alt-i"); m = r.wait(r"\[setup\] page (finished|failed)", 240); time.sleep(1); r.shot("real-2"); r.key("ret"); time.sleep(1.5)
            c("a real package (WiX 3, per user): installed", ok and m is not None and m.group(1) == "finished", m and m.group(0))
        # ---- NSIS ----
        if a.nsis and a.only != "msi":
            p = run("C:\\T\\nsis-lzma.exe"); prog = r.uac_yes(60); c("NSIS: the installer (requireAdministrator) asks for consent", prog is not None, prog)
            r.wait(r'taskbar window \S+ "[^"]*" \(nsis-lzma', 60); time.sleep(4); r.shot("nsis-1-welcome")
            r.key("alt-n"); time.sleep(1.5); r.shot("nsis-2-licence"); r.key("alt-a"); time.sleep(1.5); r.shot("nsis-3-components"); r.key("alt-n"); time.sleep(1.5); r.shot("nsis-4-folder")
            r.key("alt-i"); time.sleep(12); r.shot("nsis-5-progress"); r.key("alt-n"); time.sleep(2); r.shot("nsis-6-finish"); p = r.mark(); r.key("alt-f")
            c("NSIS: every page answered; the program ran from the finish page", r.wait(r"\[portals\] ca.exe exited with code 0", 40, p) is not None); time.sleep(2)
            ok, p = settings_remove("Nsis Test"); c("Settings lists the NSIS program", ok)
            if ok:
                r.uac_yes(60); time.sleep(5); r.shot("nsis-7-uninstall"); r.key("alt-u"); time.sleep(8); r.shot("nsis-8-uninstalled"); r.key("alt-c"); time.sleep(4); r.shot("nsis-9-end")
                c("NSIS: removed through Settings", r.wait(r"\[portals\] Un\.exe exited with code 0", 40, p) is not None)
            close_settings()
        c("no program crashed", not re.search(r"crashed|KERNEL PANIC", r.text()), re.findall(r".*crashed.*", r.text())[:2])
    finally:
        try: r.mon.cmd("quit")
        except Exception: pass
        try: r.qemu.wait(10)
        except Exception: r.qemu.kill()
    print("== setup programs on the desktop: %d of %d checks passed (screenshots in %s/shots)" % (sum(results), len(results), a.work)); sys.exit(0 if all(results) and results else 1)
main()
