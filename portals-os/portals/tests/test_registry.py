"""Tests for portals.registry: the Wine .reg parser/writer, the capsule registry
model (.reg import/export, find, Uninstall keys, running-wineserver safety) and
the Registry Editor window (offscreen, with screenshots).

Run:  python3 tests/test_registry.py      (or: python3 -m pytest tests/test_registry.py)
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib"))
SCREENS = os.path.join(HERE, "screens")
os.makedirs(SCREENS, exist_ok=True)

from portals.registry import model, parser  # noqa: E402
from portals.registry.parser import (REG_BINARY, REG_DWORD, REG_EXPAND_SZ,  # noqa: E402
                                     REG_MULTI_SZ, REG_NONE, REG_QWORD, REG_SZ, RegFile,
                                     decode_value, dump_value, encode_value, parse_value,
                                     string_bytes)

# ------------------------------------------------------------------ fixtures ---
# Written the way wineserver writes them (server/registry.c): keys depth first,
# sorted case-insensitively, values sorted, timestamps, #time, hex wrapping.

SYSTEM_REG = r'''WINE REGISTRY Version 2
;; All keys relative to \\Machine

#arch=win64

[Software\\Classes\\.txt] 1733580000
#time=1db48b04e370687
@="txtfile"
"Content Type"="text/plain"
"PerceivedType"="text"

[Software\\Classes\\txtfile\\shell\\open\\command] 1733580000
#time=1db48b04e370687
@=str(2):"%SystemRoot%\\system32\\NOTEPAD.EXE %1"

[Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Notepad++] 1733601234
#time=1db48b356a1c2c7
"DisplayIcon"="C:\\Program Files\\Notepad++\\notepad++.exe"
"DisplayName"="Notepad++ (64-bit x64)"
"DisplayVersion"="8.7"
"EstimatedSize"=dword:00001234
"InstallDate"="20261207"
"MajorVersion"=dword:00000008
"MinorVersion"=dword:00000007
"Publisher"="Notepad++ Team"
"UninstallString"="\"C:\\Program Files\\Notepad++\\uninstall.exe\""
"URLInfoAbout"="https://notepad-plus-plus.org/"

[Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Notepad++ Updater] 1733601234
#time=1db48b356a1c2c7
"DisplayName"="Notepad++ Updater"
"SystemComponent"=dword:00000001

[Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{E45D8920-A758-4088-B6C6-31DBB276992E}] 1733580001
#time=1db48b04ed0ce87
"DisplayName"="Wine Mono Windows Support"
"DisplayVersion"="9.3.0"
"Publisher"="Wine"
"UninstallString"="MsiExec.exe /X{E45D8920-A758-4088-B6C6-31DBB276992E}"

[Software\\Wine\\Drivers] 1733580002
#time=1db48b04f6a7687
"Audio"="pulse"

[Software\\Wow6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{6F7A1B2C-1111-2222-3333-444455556666}] 1733601300
#time=1db48b35919fa87
"DisplayName"="NppShell Extension"
"DisplayVersion"="0.2.1"
"EstimatedSize"=dword:00000020
"InstallDate"="20261206"
"ModifyPath"="MsiExec.exe /I{6F7A1B2C-1111-2222-3333-444455556666}"
"Publisher"="Notepad++ Team"
"UninstallString"="MsiExec.exe /X{6F7A1B2C-1111-2222-3333-444455556666}"
'''

USER_REG = r'''WINE REGISTRY Version 2
;; All keys relative to \\User\\S-1-5-21-0-0-0-1000

#arch=win64

[Control Panel\\Desktop] 1733580010
#time=1db48b056e1c687
"FontSmoothing"="2"
"UserPreferencesMask"=hex:9e,1e,07,80,12,00,00,00

[Software\\Classes\\.txt] 1733601000
#time=1db48b3463a4687
@="Notepad++_file"

[Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StreamMRU] 1733601100
#time=1db48b34c3f5e87
"Settings"=hex:30,31,32,33,34,35,36,37,38,39,3a,3b,3c,3d,3e,3f,40,41,42,43,44,\
  45,46,47,48,49,4a,4b,4c,4d,4e,4f,50,51,52,53,54,55,56,57,58,59,5a,5b,5c,5d,\
  5e,5f,60,61,62,63,64,65,66,67,68,69,6a,6b

[Software\\Notepad++] 1733601234
#time=1db48b356a1c2c7
; added by hand: comments in untouched keys survive
"Emoji"="\xd83d\xde00"
"lastSession"="C:\\users\\steamuser\\Documents\\caf\xe9.txt"
"Q"=hex(b):2a,00,00,00,00,00,00,00
"say \"hi\""="tab\there\\ caf\xe9 \x4e2d1 \0017"
"Zoom"=dword:00000002

[Software\\Wine\\Drivers] 1733580011
#time=1db48b0577b6e87
"Graphics"="wayland,x11"

[Volatile Environment] 1733580012
#time=1db48b0581514c7
'''

USERDEF_REG = r'''WINE REGISTRY Version 2
;; All keys relative to \\User\\.Default

#arch=win64

[Control Panel\\International] 1733580020
#time=1db48b05cd1aa87
"Fonts"=str(7):"Tahoma\0Segoe UI\0"
"Legacy"=hex(7):41,00,00,00,42,00,00,00,00,00
"Old"=hex(2):25,00,54,00,45,00,4d,00,50,00,25,00,00,00
"sCountry"="United States"

[Environment] 1733580021
#time=1db48b05d6b52c7
"PATH"=str(2):"%SystemRoot%\\system32;%SystemRoot%"
"Raw"=hex(0):
"Unterminated"=hex(1):61,00,62,00
'''

CALLS = []


def make_capsule(root=None, name="npp"):
    root = root or tempfile.mkdtemp(prefix="portals-reg-")
    path = os.path.join(root, name)
    os.makedirs(os.path.join(path, "drive_c", "Program Files", "Notepad++"), exist_ok=True)
    with open(os.path.join(path, "drive_c", "Program Files", "Notepad++", "uninstall.exe"),
              "wb") as f:
        f.write(b"MZ")
    for fn, text in (("system.reg", SYSTEM_REG), ("user.reg", USER_REG),
                     ("userdef.reg", USERDEF_REG)):
        with open(os.path.join(path, fn), "w", newline="") as f:
            f.write(text)
    with open(os.path.join(path, "capsule.json"), "w") as f:
        json.dump({"name": name, "bundle": "2027.1", "created": "2026-12-07T20:00:00+00:00"}, f)
    cap = {"name": name, "path": path, "bundle": "2027.1", "created": "2026-12-07T20:00:00+00:00",
           "installer": "npp.8.7.Installer.x64.exe",
           "apps": [{"title": "Notepad++", "target": "C:\\Program Files\\Notepad++\\notepad++.exe",
                     "entry": "/fake/apps/portals-npp-notepad.desktop", "icon": ""}],
           "size_bytes": None}
    return cap


def read(path):
    with open(path, "rb") as f:
        return f.read()


# --------------------------------------------------------------- the parser ---

def test_roundtrip_byte_for_byte():
    for text in (SYSTEM_REG, USER_REG, USERDEF_REG):
        reg = RegFile.parse(text)
        assert reg.dumps() == text
        assert reg.to_bytes() == text.encode()
    # Odd but legal inputs are kept too: CRLF, no final newline, raw UTF-8.
    odd = ("WINE REGISTRY Version 2\r\n;; All keys relative to \\\\Machine\r\n\r\n"
           "[A] 1\r\n\"x\"=\"caf\u00e9\"\r\n\r\n[B] 2\n\"y\"=dword:1")
    reg = RegFile.parse(odd)
    assert reg.dumps() == odd
    assert reg.get_value("A", "x") == "caf\u00e9" and reg.get_value("B", "y") == 1
    # Undecodable bytes survive untouched.
    raw = b"WINE REGISTRY Version 2\n\n[K] 1\n\"v\"=\"\xff\xfe\"\n"
    assert RegFile.from_bytes(raw).to_bytes() == raw


def test_not_a_registry_file():
    try:
        RegFile.parse("REGEDIT4\n[HKEY_CURRENT_USER\\X]\n")
    except parser.RegFormatError:
        return
    raise AssertionError("accepted a .reg file as a Wine registry file")


def test_fixture_values_render_like_wine():
    """Every value in the fixtures is exactly what dump_value() produces, except
    the legacy hex(2)/hex(7) forms that Wine itself writes as str(2)/str(7)."""
    for text in (SYSTEM_REG, USER_REG, USERDEF_REG):
        reg = RegFile.parse(text)
        for sec in reg.sections:
            for v in sec.values:
                raw = "".join(v.raw)
                if v.name in ("Legacy", "Old"):
                    assert raw.split("=", 1)[1].startswith(("hex(7):", "hex(2):"))
                    continue
                assert raw == dump_value(v.name, v.type, v.data), (raw, v)


def test_tree_navigation():
    reg = RegFile.parse(SYSTEM_REG)
    assert reg.base == "\\Machine" and reg.arch == "win64"
    assert reg.subkeys() == ["Software"]
    assert reg.subkeys("Software") == ["Classes", "Microsoft", "Wine", "Wow6432Node"]
    assert reg.has_key("software\\MICROSOFT\\windows")           # implicit key, any case
    assert reg.subkeys("Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall") == \
        ["Notepad++", "Notepad++ Updater", "{E45D8920-A758-4088-B6C6-31DBB276992E}"]
    assert reg.get_value("Software\\Wine\\Drivers", "audio") == "pulse"
    assert reg.key_time("Software\\Wine\\Drivers") > 1733580000
    assert list(reg.walk("Software\\Classes")) == [
        ("Software", "Classes"), ("Software", "Classes", ".txt"),
        ("Software", "Classes", "txtfile"), ("Software", "Classes", "txtfile", "shell"),
        ("Software", "Classes", "txtfile", "shell", "open"),
        ("Software", "Classes", "txtfile", "shell", "open", "command")]


def _section_text(text, header):
    start = text.index(header)
    end = text.find("\n[", start + 1)
    return text[start:end + 1 if end >= 0 else len(text)]


def test_edit_add_delete_and_reparse():
    reg = RegFile.parse(USER_REG)
    untouched = _section_text(USER_REG, "[Control Panel\\\\Desktop]")
    # Edit a value
    assert reg.set_value("Software\\Wine\\Drivers", "Graphics", REG_SZ, string_bytes("x11"))
    assert not reg.set_value("Software\\Wine\\Drivers", "graphics", REG_SZ,
                             string_bytes("x11"))  # same data: no change (like Wine)
    # Add a value (sorted in), a new key (sorted in), a key below a new parent
    reg.set_value("Software\\Wine\\Drivers", "Audio", REG_SZ, string_bytes("alsa"))
    assert reg.create_key("Software\\Wine\\Direct3D")
    reg.set_value("Software\\Portals\\Test", "Count", REG_DWORD, encode_value(REG_DWORD, 7))
    # Delete a key with values and the comment-carrying key stays intact
    assert reg.delete_key("Software\\Microsoft\\Windows\\CurrentVersion\\Explorer")
    out = reg.dumps()

    again = RegFile.parse(out)
    assert again.dumps() == out
    assert again.get_value("Software\\Wine\\Drivers", "Graphics") == "x11"
    assert [v.name for v in again.values("Software\\Wine\\Drivers")] == ["Audio", "Graphics"]
    assert again.has_key("Software\\Wine\\Direct3D")
    assert again.get_value("Software\\Portals\\Test", "Count") == 7
    assert not again.has_key("Software\\Microsoft\\Windows\\CurrentVersion\\Explorer")
    # The parent that only existed through the deleted key is kept as an empty key.
    assert again.has_key("Software\\Microsoft\\Windows\\CurrentVersion")
    # Untouched keys are byte-identical (timestamps, comments).
    assert untouched in out
    assert "; added by hand: comments in untouched keys survive" in out
    # Keys are in Wine's order.
    heads = [ln.split("]")[0] + "]" for ln in out.splitlines() if ln.startswith("[")]
    assert heads == ["[Control Panel\\\\Desktop]", "[Software\\\\Classes\\\\.txt]",
                     "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion]",
                     "[Software\\\\Notepad++]", "[Software\\\\Portals\\\\Test]",
                     "[Software\\\\Wine\\\\Direct3D]", "[Software\\\\Wine\\\\Drivers]",
                     "[Volatile Environment]"], heads
    # The changed key got a fresh Wine timestamp and #time line.
    sec = _section_text(out, "[Software\\\\Wine\\\\Drivers]")
    stamp = int(sec.split("]")[1].split()[0])
    assert abs(stamp - time.time()) < 60
    tline = sec.splitlines()[1]
    assert tline.startswith("#time=")
    assert abs(parser.filetime_to_unix(int(tline[6:], 16)) - stamp) < 2
    assert not out.endswith("\n\n")


def test_rename_and_value_rename():
    reg = RegFile.parse(SYSTEM_REG)
    new = reg.rename_key("Software\\Classes\\txtfile", "textfile")
    assert new == ("Software", "Classes", "textfile")
    out = reg.dumps()
    # Like Wine's rename_key(): only the renamed key is touched; keys below keep
    # their timestamps but are written under the new name.
    assert "[Software\\\\Classes\\\\textfile\\\\shell\\\\open\\\\command] 1733580000" in out
    assert "[Software\\\\Classes\\\\txtfile" not in out
    for bad in ("Wow6432Node", "a\\b", ""):
        try:
            reg.rename_key("Software\\Classes\\textfile", bad)
            raise AssertionError(f"renamed to {bad!r}")
        except ValueError:
            pass
    again = RegFile.parse(out)
    assert again.get_value("Software\\Classes\\textfile\\shell\\open\\command") == \
        "%SystemRoot%\\system32\\NOTEPAD.EXE %1"
    assert not again.has_key("Software\\Classes\\txtfile")
    try:
        reg.rename_key("Software\\Classes\\textfile", ".TXT")
        raise AssertionError("rename onto an existing key")
    except FileExistsError:
        pass
    reg.rename_value("Software\\Wine\\Drivers", "Audio", "Sound")
    assert reg.get_value("Software\\Wine\\Drivers", "Sound") == "pulse"
    assert reg.get("Software\\Wine\\Drivers", "Audio") is None


def test_value_types_encode_decode():
    cases = [
        (REG_SZ, "hello", '"v"="hello"\n'),
        (REG_SZ, 'q"uote\\back\nnew\ttab', '"v"="q\\"uote\\\\back\\nnew\\ttab"\n'),
        (REG_SZ, "caf\u00e9\u4e2d1 \x01" + "7", '"v"="caf\\xe9\\x4e2d1 \\0017"\n'),
        (REG_SZ, "\x1b\x7f", '"v"="\\e\x7f"\n'),
        (REG_SZ, "\U0001F600", '"v"="\\xd83d\\xde00"\n'),
        (REG_EXPAND_SZ, "%TEMP%\\x", '"v"=str(2):"%TEMP%\\\\x"\n'),
        (REG_MULTI_SZ, ["a", "b c"], '"v"=str(7):"a\\0b c\\0"\n'),
        (REG_MULTI_SZ, [], '"v"=str(7):""\n'),
        (REG_DWORD, 0xDEADBEEF, '"v"=dword:deadbeef\n'),
        (REG_QWORD, 2 ** 40 + 1, '"v"=hex(b):01,00,00,00,00,01,00,00\n'),
        (REG_BINARY, b"\x00\xff", '"v"=hex:00,ff\n'),
        (REG_BINARY, b"", '"v"=hex:\n'),
        (REG_NONE, b"", '"v"=hex(0):\n'),
        (0x20, b"\x01", '"v"=hex(20):01\n'),
    ]
    for vtype, value, line in cases:
        data = encode_value(vtype, value)
        assert decode_value(vtype, data) == value, (vtype, value)
        assert dump_value("v", vtype, data) == line, (dump_value("v", vtype, data), line)
        name, t2, d2, ok = parse_value(line.rstrip("\n"))
        assert ok and name == "v" and t2 == vtype and d2 == data, (line, t2, d2)
    # The default value and escaped names
    assert dump_value("", REG_SZ, string_bytes("x")) == '@="x"\n'
    assert parse_value('@="x"')[:3] == ("", REG_SZ, string_bytes("x"))
    assert parse_value('"a\\"b"="c"')[0] == 'a"b'
    # Old-style hex(2)/hex(7) (as older Wine and regedit wrote them)
    _n, t, d, _ok = parse_value('"Old"=hex(2):25,00,54,00,25,00,00,00')
    assert t == REG_EXPAND_SZ and decode_value(t, d) == "%T%"
    assert dump_value("Old", t, d) == '"Old"=str(2):"%T%"\n'
    _n, t, d, _ok = parse_value('"L"=hex(7):41,00,00,00,42,00,00,00,00,00')
    assert t == REG_MULTI_SZ and decode_value(t, d) == ["A", "B"]
    # A string without a terminating NUL cannot be written as "..." (Wine rule)
    assert dump_value("u", REG_SZ, b"a\0b\0") == '"u"=hex(1):61,00,62,00\n'
    # A DWORD of the wrong size is written as hex(4)
    assert dump_value("d", REG_DWORD, b"\x01\x02") == '"d"=hex(4):01,02\n'
    # str: prefix and dword without padding are accepted when reading
    assert parse_value('"s"=str:"x"')[1:3] == (REG_SZ, string_bytes("x"))
    assert decode_value(REG_DWORD, parse_value('"d"=dword:1')[2]) == 1
    # Malformed data loads as an empty REG_NONE value (as Wine does)
    assert parse_value('"bad"=hex:zz')[1:] == (REG_NONE, b"", False)
    # Long binary data wraps exactly like Wine (76 columns, two-space indent)
    data = bytes(range(60))
    text = dump_value("Settings", REG_BINARY, data)
    lines = text.splitlines()
    assert len(lines) == 3 and all(len(ln) <= 79 for ln in lines)
    assert lines[0].count(",") == 21 and lines[1].startswith("  ")
    it = iter(lines[1:])
    assert parse_value(lines[0], lambda: next(it, None))[2] == data


def test_key_name_escapes():
    reg = RegFile()
    reg.set_value(("Odd [name]", "caf\u00e9"), "v", REG_SZ, string_bytes("1"))
    out = reg.dumps()
    assert "[Odd \\[name\\]\\\\caf\\xe9]" in out
    again = RegFile.parse(out)
    assert again.subkeys() == ["Odd [name]"]
    assert again.subkeys("Odd [name]") == ["caf\u00e9"]


def test_atomic_save_keeps_backup():
    cap = make_capsule()
    path = os.path.join(cap["path"], "user.reg")
    reg = RegFile.load(path)
    parser.atomic_write(path, reg.to_bytes())
    assert read(path) == USER_REG.encode()                       # unchanged file: same bytes
    reg.set_value("Software\\Notepad++", "Zoom", REG_DWORD, encode_value(REG_DWORD, 3))
    parser.atomic_write(path, reg.to_bytes())
    assert read(path + ".bak") == USER_REG.encode()
    assert RegFile.load(path).get_value("Software\\Notepad++", "Zoom") == 3
    assert not [f for f in os.listdir(cap["path"]) if f.endswith(".tmp")]
    shutil.rmtree(os.path.dirname(cap["path"]))


# ---------------------------------------------------------------- the model ---

def test_capsule_registry_views():
    cap = make_capsule()
    reg = model.CapsuleRegistry(cap["path"], "npp", "Notepad++")
    assert reg.roots() == [model.HKCR, model.HKCU, model.HKLM, model.HKU]
    assert reg.user_sid == "S-1-5-21-0-0-0-1000"
    # HKCR = HKCU\Software\Classes over HKLM\Software\Classes
    assert reg.subkeys(model.HKCR, ()) == [".txt", "txtfile"]
    vals = {v.name: v.value for v in reg.values("HKCR\\.txt")}
    assert vals[""] == "Notepad++_file"            # per-user wins
    assert vals["Content Type"] == "text/plain"    # machine-wide shows through
    # HKEY_USERS
    assert reg.subkeys(model.HKU, ()) == [".DEFAULT", "S-1-5-21-0-0-0-1000"]
    assert reg.get(model.HKU, (".DEFAULT", "Environment"), "PATH").type == REG_EXPAND_SZ
    assert reg.subkeys("HKU\\S-1-5-21-0-0-0-1000") == reg.subkeys(model.HKCU, ())
    assert reg.display_path(model.HKLM, ("software", "WINE")) == ("Software", "Wine")
    assert reg.display_path(model.HKU, (".default", "environment")) == (".default",
                                                                         "Environment")
    # Writing through HKCR goes to the layer that has the key
    reg.set_value(model.HKCR, (".txt",), "x", REG_SZ, string_bytes("1"))
    assert reg.hive("user").dirty and not reg.hive("system").dirty
    reg.set_value(model.HKCR, ("txtfile",), "x", REG_SZ, string_bytes("1"))
    assert reg.hive("system").dirty
    reg.discard()
    assert not reg.dirty_hives()
    # Read-only mode refuses changes
    reg.read_only = True
    try:
        reg.create_key(model.HKLM, ("Software", "X"))
        raise AssertionError("read-only allowed a change")
    except model.ReadOnlyError:
        pass
    shutil.rmtree(os.path.dirname(cap["path"]))


def test_hive_save_replays_on_top_of_wine_changes():
    cap = make_capsule()
    reg = model.CapsuleRegistry(cap["path"])
    reg.set_value(model.HKCU, ("Software", "Notepad++"), "Zoom", REG_DWORD,
                  encode_value(REG_DWORD, 9))
    # Meanwhile Wine saves the registry (e.g. when the program closes).
    path = os.path.join(cap["path"], "user.reg")
    wine = RegFile.load(path)
    wine.set_value("Software\\Notepad++", "Saved by Wine", REG_SZ, string_bytes("yes"))
    with open(path, "wb") as f:
        f.write(wine.to_bytes())
    os.utime(path, ns=(time.time_ns() + 5_000_000_000,) * 2)
    on_disk = read(path)
    reg.hive("user").save()
    final = RegFile.load(path)
    assert final.get_value("Software\\Notepad++", "Zoom") == 9
    assert final.get_value("Software\\Notepad++", "Saved by Wine") == "yes"
    assert read(path + ".bak") == on_disk
    shutil.rmtree(os.path.dirname(cap["path"]))


def test_export_regedit5_and_regedit4():
    cap = make_capsule()
    reg = model.CapsuleRegistry(cap["path"])
    data = model.export_reg(reg, "HKEY_CURRENT_USER\\Software\\Wine")
    assert data == ("Windows Registry Editor Version 5.00\r\n\r\n"
                    "[HKEY_CURRENT_USER\\Software\\Wine]\r\n\r\n"
                    "[HKEY_CURRENT_USER\\Software\\Wine\\Drivers]\r\n"
                    "\"Graphics\"=\"wayland,x11\"\r\n\r\n").encode("utf-16-le").join(
        [b"\xff\xfe", b""])
    data = model.export_reg(reg, "HKU\\.DEFAULT\\Control Panel\\International")
    text = data[2:].decode("utf-16-le")
    assert '"Fonts"=hex(7):54,00,61,00,68,00,6f,00,6d,00,61,00,00,00,53,00,65,00,67,00,' \
           '6f,\\\r\n  00,65,00,20,00,55,00,49,00,00,00,00,00\r\n' in text
    assert '"Old"=hex(2):25,00,54,00,45,00,4d,00,50,00,25,00,00,00\r\n' in text
    assert '"sCountry"="United States"\r\n' in text
    v4 = model.export_reg(reg, "HKU\\.DEFAULT\\Control Panel\\International", unicode=False)
    assert v4.startswith(b"REGEDIT4\r\n\r\n[HKEY_USERS\\.DEFAULT\\Control Panel\\International]")
    assert b'"Fonts"=hex(7):54,61,68,6f,6d,61,00,53,65,67,6f,65,20,55,49,00,00\r\n' in v4
    assert b'"Old"=hex(2):25,54,45,4d,50,25,00\r\n' in v4
    # Strings, DWORD, QWORD and long binary in REGEDIT5
    text = model.export_reg(reg, "HKCU\\Software\\Notepad++")[2:].decode("utf-16-le")
    assert '"Zoom"=dword:00000002\r\n' in text
    assert '"Q"=hex(b):2a,00,00,00,00,00,00,00\r\n' in text
    assert '"say \\"hi\\""="tab\there\\\\ caf\u00e9 \u4e2d1 \x017"\r\n' in text
    shutil.rmtree(os.path.dirname(cap["path"]))


def test_import_regedit5_and_regedit4_roundtrip():
    src = make_capsule()
    dst = make_capsule(name="other")
    a = model.CapsuleRegistry(src["path"])
    b = model.CapsuleRegistry(dst["path"])
    b.delete_key(model.HKCU, ("Software", "Notepad++"))
    for unicode in (True, False):
        exported = model.export_reg(a, "HKCU\\Software\\Notepad++", unicode=unicode)
        changes, errors = model.import_reg(b, exported)
        assert not errors and changes, (changes, errors)
        for v in a.values(model.HKCU, ("Software", "Notepad++")):
            w = b.get(model.HKCU, ("Software", "Notepad++"), v.name)
            if unicode or v.name not in ("Emoji", "say \"hi\""):   # not ANSI-representable
                assert w is not None and (w.type, w.value) == (v.type, v.value), (v, w)
        b.delete_key(model.HKCU, ("Software", "Notepad++"))
    # Deletions and comments
    reg_text = ("Windows Registry Editor Version 5.00\r\n\r\n"
                "; a comment\r\n"
                "[HKEY_LOCAL_MACHINE\\Software\\Portals]\r\n"
                "\"Keep\"=\"1\"\r\n"
                "\"Bin\"=hex:01,02,\\\r\n  03\r\n"
                "@=\"default\"\r\n\r\n"
                "[-HKEY_LOCAL_MACHINE\\Software\\Wine\\Drivers]\r\n\r\n"
                "[HKEY_CURRENT_USER\\Control Panel\\Desktop]\r\n"
                "\"FontSmoothing\"=-\r\n")
    changes, errors = model.import_reg(b, b"\xff\xfe" + reg_text.encode("utf-16-le"))
    assert not errors
    assert b.get(model.HKLM, ("Software", "Portals"), "Bin").value == b"\x01\x02\x03"
    assert b.get(model.HKLM, ("Software", "Portals"), "").value == "default"
    assert not b.has_key(model.HKLM, ("Software", "Wine", "Drivers"))
    assert b.get(model.HKCU, ("Control Panel", "Desktop"), "FontSmoothing") is None
    try:
        model.import_reg(b, b"hello")
        raise AssertionError("imported a non-.reg file")
    except ValueError:
        pass
    shutil.rmtree(os.path.dirname(src["path"]))
    shutil.rmtree(os.path.dirname(dst["path"]))


def test_find():
    cap = make_capsule()
    reg = model.CapsuleRegistry(cap["path"])
    hits = list(model.find(reg, "notepad"))
    assert (model.HKCU, ("Software", "Notepad++"), None) in hits          # key name
    assert (model.HKLM, ("Software", "Microsoft", "Windows", "CurrentVersion", "Uninstall",
                         "Notepad++"), "DisplayName") in hits                # data
    assert hits[0][0] == model.HKCU                                         # HKCU first
    assert list(model.find(reg, "zoom", keys=False, data=False)) == [
        (model.HKCU, ("Software", "Notepad++"), "Zoom")]
    assert list(model.find(reg, "Segoe UI", keys=False, values=False)) == [
        (model.HKU, (".DEFAULT", "Control Panel", "International"), "Fonts")]
    # Whole-string matching and starting after a key
    assert list(model.find(reg, "pulse", whole=True)) == [
        (model.HKLM, ("Software", "Wine", "Drivers"), "Audio")]
    after = list(model.find(reg, "notepad", start=(model.HKLM, ("Software", "Wine"))))
    assert after and all(h[0] != model.HKCU for h in after)
    shutil.rmtree(os.path.dirname(cap["path"]))


def test_uninstall_entries_for_programs_and_features():
    cap = make_capsule()
    entries = model.uninstall_entries(cap["path"])
    names = [e["display_name"] for e in entries]
    assert names == ["Notepad++ (64-bit x64)", "Wine Mono Windows Support", "NppShell Extension"]
    npp = entries[0]
    assert npp["publisher"] == "Notepad++ Team" and npp["version"] == "8.7"
    assert npp["size_bytes"] == 0x1234 * 1024
    assert npp["install_date"] == "2026-12-07"
    assert npp["uninstall_string"] == '"C:\\Program Files\\Notepad++\\uninstall.exe"'
    assert npp["registry_path"] == ("HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows\\"
                                    "CurrentVersion\\Uninstall\\Notepad++")
    assert entries[1]["is_wine"] and not npp["is_wine"]
    assert entries[2]["wow64"] and entries[2]["modify_path"].startswith("MsiExec.exe /I{")
    info = model.program_info(cap["path"], ["Notepad++"])
    assert info["display_name"] == "Notepad++ (64-bit x64)"
    assert [o["display_name"] for o in info["others"]] == ["NppShell Extension"]
    assert model.program_info("/nonexistent/capsule") == {}
    # Command lines for `portals run`
    assert model.split_command(npp["uninstall_string"], cap["path"]) == [
        "C:\\Program Files\\Notepad++\\uninstall.exe"]
    assert model.split_command("C:\\Program Files\\Notepad++\\uninstall.exe /S _?=C:\\x",
                               cap["path"]) == ["C:\\Program Files\\Notepad++\\uninstall.exe",
                                                "/S", "_?=C:\\x"]
    assert model.split_command(entries[2]["modify_path"]) == [
        "MsiExec.exe", "/I{6F7A1B2C-1111-2222-3333-444455556666}"]
    assert model.split_command('"C:\\a b\\u.exe" /x "two words"') == [
        "C:\\a b\\u.exe", "/x", "two words"]
    assert model.windows_to_unix(cap["path"], "C:\\Program Files") == \
        os.path.join(cap["path"], "drive_c", "Program Files")
    assert model.parse_install_date("2026-12-01") == "2026-12-01"
    assert model.parse_install_date("bogus") == ""
    shutil.rmtree(os.path.dirname(cap["path"]))


# ------------------------------------------------ is Wine using the capsule? ---

def test_wineserver_lock_detection():
    """A real fcntl lock on <server dir>/lock, held by another process, is seen."""
    cap = make_capsule()
    sdir = model.server_dir(cap["path"])
    assert sdir.startswith(f"/tmp/.wine-{os.getuid()}/server-")
    assert model.lock_owner(cap["path"]) == 0          # no server dir: not running
    os.makedirs(sdir, exist_ok=True)
    lock = os.path.join(sdir, "lock")
    holder = subprocess.Popen(
        [sys.executable, "-c",
         "import fcntl,os,sys,time\n"
         "fd=os.open(sys.argv[1],os.O_CREAT|os.O_WRONLY,0o600)\n"
         "fcntl.lockf(fd,fcntl.LOCK_EX,1,0)\n"
         "print('locked',flush=True)\n"
         "time.sleep(30)\n", lock],
        stdout=subprocess.PIPE, text=True)
    try:
        assert holder.stdout.readline().strip() == "locked"
        assert model.lock_owner(cap["path"]) == holder.pid
        assert holder.pid in model.wineserver_running(cap["path"])
    finally:
        holder.kill()
        holder.wait()
    assert model.lock_owner(cap["path"]) == 0          # stale lock file: not running
    shutil.rmtree(sdir, ignore_errors=True)
    # A program started with WINEPREFIX pointing at the capsule counts too.
    proc = subprocess.Popen(["sleep", "30"], env=dict(os.environ, WINEPREFIX=cap["path"] + "/"))
    try:
        time.sleep(0.1)
        assert proc.pid in model.prefix_processes(cap["path"])
        assert proc.pid in model.wineserver_running(cap["path"])
    finally:
        proc.kill()
        proc.wait()
    assert proc.pid not in model.wineserver_running(cap["path"])
    shutil.rmtree(os.path.dirname(cap["path"]))


def test_stop_command():
    cap = make_capsule()
    cmd, env = model.stop_command("npp", cap["path"])
    assert cmd == ["portals", "run", "--capsule", "npp", "wineserver", "-k"] and env == {}
    shutil.rmtree(os.path.dirname(cap["path"]))


# --------------------------------------------------------- the editor (GUI) ---

def _qt():
    from PySide6.QtCore import QCoreApplication
    from PySide6.QtWidgets import QApplication
    app = QApplication.instance() or QApplication(["test"])
    return app, QCoreApplication


def _pump(n=5):
    from PySide6.QtCore import QCoreApplication
    for _ in range(n):
        QCoreApplication.processEvents()


def _editor(caps):
    from portals.registry import editor
    editor.FAVORITES_FILE = os.path.join(tempfile.mkdtemp(), "fav.json")
    w = editor.RegistryEditor(capsules=caps)
    w.errors = []
    w.error = lambda title, text: w.errors.append((title, text))
    w.confirm = lambda title, text: True
    return editor, w


def _rows(w):
    return [tuple(w.table.item(r, c).text() for c in range(3)) for r in range(w.table.rowCount())]


def test_editor_browse_edit_and_screens():
    _app, _ = _qt()
    from PySide6.QtCore import QSize
    from PySide6.QtGui import QPainter
    root = tempfile.mkdtemp(prefix="portals-reg-")
    cap = make_capsule(root)
    seven = make_capsule(root, "7zip")
    seven["apps"] = [{"title": "7-Zip File Manager", "target": "", "entry": "", "icon": ""}]
    editor, w = _editor([cap, seven])
    orig_running = model.wineserver_running
    model.wineserver_running = _not_running
    w.resize(QSize(1040, 680))
    w.show()
    _pump()
    assert w.windowTitle() == "Registry Editor"
    assert [w.computer.child(i).text(0) for i in range(w.computer.childCount())] == \
        ["7-Zip File Manager", "Notepad++"]
    assert w.select_path("Computer\\Notepad++\\HKEY_CURRENT_USER\\Software\\Notepad++")
    assert w.address.text() == "Computer\\Notepad++\\HKEY_CURRENT_USER\\Software\\Notepad++"
    rows = _rows(w)
    assert rows[0] == ("(Default)", "REG_SZ", "(value not set)")
    assert ("Zoom", "REG_DWORD", "0x00000002 (2)") in rows
    assert ("Q", "REG_QWORD", "0x000000000000002a (42)") in rows
    assert ("Emoji", "REG_SZ", "\U0001F600") in rows
    # Address bar: aliases, other capsule-relative paths, Enter navigates
    w.address.setText("HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Notepad++")
    w._address_entered()
    assert w.address.text().endswith("HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows\\"
                                     "CurrentVersion\\Uninstall\\Notepad++")
    assert ("EstimatedSize", "REG_DWORD", "0x00001234 (4660)") in _rows(w)
    assert not w.select_path("Computer\\Notepad++\\HKEY_LOCAL_MACHINE\\Nope")
    assert w.select_path("Computer\\npp\\HKCU\\Software\\Notepad++")    # capsule name works
    w.select_value("Zoom")
    w.tree.setFocus()
    shot = os.path.join(SCREENS, "regedit.png")
    assert w.grab().save(shot)

    # Modify dialog (DWORD with hex/decimal toggle) - screenshot over the window
    v = w.registry("npp").get(model.HKCU, ("Software", "Notepad++"), "Zoom")
    dlg = editor.modify_dialog("Zoom", v.type, v.data, w)
    assert isinstance(dlg, editor.NumberDialog) and dlg.edit.text() == "2"
    dlg.edit.setText("ff")
    dlg.set_decimal()
    assert dlg.edit.text() == "255" and dlg.data() == struct.pack("<I", 255)
    dlg.set_decimal(False)
    assert dlg.edit.text() == "ff"
    dlg.set_decimal()
    dlg.edit.setText("4294967296")
    try:
        dlg.data()
        raise AssertionError("accepted a number too big for a DWORD")
    except ValueError:
        pass
    dlg.edit.setText("125")
    dlg.show()
    _pump()
    base = w.grab()
    d = dlg.grab()
    p = QPainter(base)
    p.fillRect(base.rect(), _shade())
    x = (base.width() / base.devicePixelRatio() - d.width() / d.devicePixelRatio()) / 2
    y = (base.height() / base.devicePixelRatio() - d.height() / d.devicePixelRatio()) / 3
    # The offscreen platform has no window frames: draw a simple title bar.
    title_h = 30
    p.fillRect(int(x), int(y) - title_h, int(d.width() / d.devicePixelRatio()), title_h,
               w.palette().color(w.palette().ColorRole.Highlight))
    p.setPen(w.palette().color(w.palette().ColorRole.HighlightedText))
    p.drawText(int(x) + 10, int(y) - 10, dlg.windowTitle())
    p.drawPixmap(int(x), int(y), d)
    p.end()
    assert base.save(os.path.join(SCREENS, "regedit-modify.png"))
    data = dlg.data()
    dlg.close()
    # Other dialogs
    s = editor.modify_dialog("x", REG_SZ, string_bytes("a"), w)
    assert isinstance(s, editor.StringDialog) and s.edit.text() == "a"
    m = editor.modify_dialog("x", REG_MULTI_SZ, encode_value(REG_MULTI_SZ, ["a", "b"]), w)
    assert m.edit.toPlainText() == "a\nb"
    m.edit.setPlainText("a\n\nb")
    try:
        m.data()
        raise AssertionError("empty line in multi-string")
    except ValueError:
        pass
    b = editor.modify_dialog("x", REG_BINARY, b"\x01\xab", w)
    assert b.edit.toPlainText() == "01 ab"
    b.edit.setPlainText("01,02 ff")
    assert b.data() == b"\x01\x02\xff"
    q = editor.modify_dialog("x", REG_QWORD, encode_value(REG_QWORD, 2 ** 40), w)
    q.set_decimal()
    assert q.edit.text() == str(2 ** 40)

    # Edits are saved to the capsule's files straight away.
    user = os.path.join(cap["path"], "user.reg")
    assert w.modify_value("Zoom", data)
    assert RegFile.load(user).get_value("Software\\Notepad++", "Zoom") == 125
    assert read(user + ".bak") == USER_REG.encode()
    assert ("Zoom", "REG_DWORD", "0x0000007d (125)") in _rows(w)
    assert w.new_value(REG_EXPAND_SZ, "Path", encode_value(REG_EXPAND_SZ, "%TEMP%"))
    assert w.new_value(REG_MULTI_SZ, "List", encode_value(REG_MULTI_SZ, ["x", "y"]))
    assert ("Path", "REG_EXPAND_SZ", "%TEMP%") in _rows(w)
    assert w.rename_value("Path", "TempPath")
    assert w.delete_values(["List"])
    assert w.new_key("Plugins")
    assert w.address.text().endswith("Software\\Notepad++\\Plugins")
    assert w.rename_key("Plugin Config")
    assert w.address.text().endswith("Software\\Notepad++\\Plugin Config")
    saved = RegFile.load(user)
    assert saved.get_value("Software\\Notepad++", "TempPath") == "%TEMP%"
    assert saved.get("Software\\Notepad++", "List") is None
    assert saved.has_key("Software\\Notepad++\\Plugin Config")
    assert w.delete_key()
    assert w.address.text().endswith("HKEY_CURRENT_USER\\Software\\Notepad++")
    assert not RegFile.load(user).has_key("Software\\Notepad++\\Plugin Config")
    # Untouched keys of the file are still byte-identical.
    assert _section_text(USER_REG, "[Control Panel\\\\Desktop]") in read(user).decode()
    assert not w.errors, w.errors

    # Export / import through the window
    out = os.path.join(root, "npp.reg")
    assert w.export_key(out)
    assert read(out).startswith(b"\xff\xfeW\x00i\x00n\x00")
    w.select_path("Computer\\7-Zip File Manager\\HKEY_CURRENT_USER\\Software")
    assert w.import_file(out)
    other = RegFile.load(os.path.join(seven["path"], "user.reg"))
    assert other.get_value("Software\\Notepad++", "Zoom") == 125

    # Find / F3
    w.select_path("Computer\\Notepad++")
    assert w.find("Notepad++ Team", keys=False, values=False)
    assert w.address.text().endswith("Uninstall\\Notepad++")
    assert w.selected_value_names() == ["Publisher"]
    assert w.find_next()
    assert "{6F7A1B2C" in w.address.text()

    # Favorites
    assert w.add_favorite("NppShell")
    w.select_path("Computer")
    assert w.select_path(w.favorites["NppShell"])
    assert w.remove_favorite("NppShell") and not w.favorites

    # Read-only mode blocks changes
    w.set_read_only(True)
    assert w.windowTitle() == "Registry Editor (read-only)"
    assert not w.actions_["new_key"].isEnabled()
    before = read(os.path.join(cap["path"], "system.reg"))
    assert not w.new_key("Blocked")
    assert read(os.path.join(cap["path"], "system.reg")) == before
    w.set_read_only(False)
    w.close()
    model.wineserver_running = orig_running
    shutil.rmtree(root)


def _shade():
    from PySide6.QtGui import QColor
    return QColor(0, 0, 0, 60)


def _not_running(_prefix):
    return []


def test_editor_running_program_safety():
    _app, _ = _qt()
    root = tempfile.mkdtemp(prefix="portals-reg-")
    cap = make_capsule(root)
    editor, w = _editor([cap])
    user = os.path.join(cap["path"], "user.reg")
    state = {"running": [4242], "asked": [], "stopped": []}
    orig_running, orig_stop = model.wineserver_running, model.stop_wineserver
    model.wineserver_running = lambda prefix: list(state["running"])

    def fake_stop(name, path):
        # What `wineserver -k` does: the server writes its registry and exits.
        state["stopped"].append((name, path))
        wine = RegFile.load(user)
        wine.set_value("Software\\Notepad++", "Saved by Wine", REG_SZ, string_bytes("yes"))
        with open(user, "wb") as f:
            f.write(wine.to_bytes())
        os.utime(user, ns=(time.time_ns() + 5_000_000_000,) * 2)
        state["running"] = []
        return True

    model.stop_wineserver = fake_stop
    try:
        assert w.select_path("Computer\\Notepad++\\HKCU\\Software\\Notepad++")
        assert "This program is running" in w.status.text()
        # Cancel: nothing is written, the change is dropped.
        w.ask_running = lambda reg, pids: state["asked"].append(pids) or "cancel"
        assert not w.modify_value("Zoom", encode_value(REG_DWORD, 77))
        assert state["asked"] == [[4242]] and not state["stopped"]
        assert read(user) == USER_REG.encode()
        assert not w.registry("npp").dirty_hives()
        assert ("Zoom", "REG_DWORD", "0x00000002 (2)") in _rows(w)
        # Close the program and save: wineserver is stopped first, then our change
        # is applied on top of what Wine wrote when it exited.
        w.ask_running = lambda reg, pids: "close"
        assert w.modify_value("Zoom", encode_value(REG_DWORD, 77))
        assert state["stopped"] == [("npp", cap["path"])]
        final = RegFile.load(user)
        assert final.get_value("Software\\Notepad++", "Zoom") == 77
        assert final.get_value("Software\\Notepad++", "Saved by Wine") == "yes"
        # If the program cannot be closed, nothing is saved.
        state["running"] = [4243]
        model.stop_wineserver = lambda name, path: False
        before = read(user)
        assert not w.modify_value("Zoom", encode_value(REG_DWORD, 78))
        assert read(user) == before and w.errors
    finally:
        model.wineserver_running, model.stop_wineserver = orig_running, orig_stop
    w.close()
    shutil.rmtree(root)


def main():
    tests = [v for k, v in globals().items() if k.startswith("test_") and callable(v)]
    failed = 0
    for t in tests:
        try:
            t()
            print(f"PASS {t.__name__}")
        except Exception:  # noqa: BLE001
            failed += 1
            import traceback
            traceback.print_exc()
            print(f"FAIL {t.__name__}")
    print(f"{len(tests) - failed}/{len(tests)} passed; screenshots in {SCREENS}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
