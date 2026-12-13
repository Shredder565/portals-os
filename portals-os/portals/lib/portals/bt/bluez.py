"""Bonds from and to BlueZ (/var/lib/bluetooth/<adapter>/<device>/info), so
switching between bluetoothd and portals-bluetooth keeps paired devices.

BlueZ's info file (INI) holds, per device:
    [General]               Name, Alias, Class=0x240404, Appearance=0x03c2,
                            SupportedTechnologies=BR/EDR;LE;, AddressType=public|static,
                            Services=<uuid>;<uuid>;
    [LinkKey]               Key=<hex>, Type=<mgmt key type>, PINLength
    [LongTermKey]           Key, Authenticated=<mgmt LTK type>, EncSize, EDiv, Rand
    [PeripheralLongTermKey] (older: SlaveLongTermKey) the same, used when we are peripheral
    [IdentityResolvingKey]  Key
and <adapter>/cache/<device> [ServiceRecords] the device's SDP records (hex).
"""
import configparser
import os

from . import classic, store

HID_UUID = "00001124-0000-1000-8000-00805f9b34fb"
HOGP_UUID = "00001812-0000-1000-8000-00805f9b34fb"


def _ini(path):
    cp = configparser.ConfigParser(interpolation=None, strict=False)
    cp.optionxform = str
    try:
        cp.read(path, encoding="utf-8")
    except (configparser.Error, UnicodeDecodeError):
        return None
    return cp


def _int(v, default=0):
    try:
        return int(str(v).strip(), 0)
    except (TypeError, ValueError):
        return default


def sdp_records(cache_path):
    """{handle: record dict} and {handle: hex} from BlueZ's cache file."""
    cp = _ini(cache_path)
    parsed, raw = {}, {}
    if cp is None or not cp.has_section("ServiceRecords"):
        return parsed, raw
    for handle, hexdata in cp["ServiceRecords"].items():
        try:
            value, _ = classic.parse_element(bytes.fromhex(hexdata.strip()))
        except (ValueError, IndexError, classic.SdpError):
            continue
        if isinstance(value, list):
            parsed[handle] = classic.as_record(value)
            raw[handle] = hexdata.strip()
    return parsed, raw


def hid_from_records(recs):
    """classic.hid_info() from parsed SDP records (any order)."""
    def has(rec, uuid):
        return uuid in (rec.get(0x0001) or [])
    hid = [r for r in recs if has(r, classic.UUID_HID)]
    did = [r for r in recs if has(r, classic.UUID_DEVICE_ID)]
    return classic.hid_info(hid, did)


def _ltk(sec, atype, central):
    if not sec.get("Key"):
        return None
    c = sec.get("Central", sec.get("Master"))
    return {"atype": atype, "key": sec["Key"].upper(), "type": _int(sec.get("Authenticated")),
            "central": central if c is None else c.lower() == "true",
            "enc_size": _int(sec.get("EncSize"), 16), "ediv": _int(sec.get("EDiv")),
            "rand": _int(sec.get("Rand"))}


def read_device(adapter_dir, addr):
    """One BlueZ device -> our info dict, or None when it isn't paired."""
    cp = _ini(os.path.join(adapter_dir, addr, "info"))
    if cp is None:
        return None
    g = cp["General"] if cp.has_section("General") else {}
    tech = g.get("SupportedTechnologies", "")
    le_type = 2 if g.get("AddressType", "public") == "static" else 1
    info = {"address": addr, "name": g.get("Alias") or g.get("Name") or "",
            "class": _int(g.get("Class")), "appearance": _int(g.get("Appearance")),
            "uuids": [u for u in g.get("Services", "").split(";") if u],
            "ltks": [], "source": "bluez"}
    if cp.has_section("LinkKey") and cp["LinkKey"].get("Key"):
        lk = cp["LinkKey"]
        info["link_key"] = {"key": lk["Key"].upper(), "type": _int(lk.get("Type")),
                            "pin_length": _int(lk.get("PINLength"))}
    for group, central in (("LongTermKey", True), ("PeripheralLongTermKey", False),
                           ("SlaveLongTermKey", False)):
        if cp.has_section(group):
            k = _ltk(cp[group], le_type, central)
            if k and not any(x["central"] == k["central"] for x in info["ltks"]):
                info["ltks"].append(k)
    if cp.has_section("IdentityResolvingKey") and cp["IdentityResolvingKey"].get("Key"):
        info["irk"] = {"atype": le_type, "key": cp["IdentityResolvingKey"]["Key"].upper()}
    if "link_key" not in info and not info["ltks"]:
        return None
    bredr = "link_key" in info or ("BR/EDR" in tech and not info["ltks"])
    info["atype"] = 0 if bredr else le_type
    uuids = [u.lower() for u in info["uuids"]]
    if bredr and HID_UUID in uuids:
        recs, raw = sdp_records(os.path.join(adapter_dir, "cache", addr))
        hid = hid_from_records(list(recs.values()))
        if hid:
            info.update(hid="classic", hid_info=hid, sdp=raw)
    elif not bredr and HOGP_UUID in uuids:
        info["hid"] = "le"
    return info


def import_bonds(st, adapter, bluez_dir):
    """Copy BlueZ's bonds of this adapter into our store (devices we already
    know are left alone). Returns the imported addresses."""
    adir = os.path.join(bluez_dir, adapter.upper())
    try:
        names = sorted(os.listdir(adir))
    except OSError:
        return []
    have = st.devices(adapter)
    out = []
    for n in names:
        if not store.ADDR.match(n) or n in have:
            continue
        info = read_device(adir, n)
        if info:
            st.save(adapter, info)
            out.append(n)
    return out


def _section(name, items):
    return [f"[{name}]"] + [f"{k}={v}" for k, v in items] + [""]


def info_text(info):
    """Our info dict -> a BlueZ info file."""
    le = info.get("atype", 0) != 0 or info.get("ltks")
    tech = ("BR/EDR;" if info.get("atype", 0) == 0 else "") + ("LE;" if le else "")
    le_type = next((k["atype"] for k in info.get("ltks", [])), info.get("atype") or 1)
    general = [("Name", info.get("name") or info["address"])]
    if info.get("class"):
        general.append(("Class", f"0x{info['class']:06x}"))
    if info.get("appearance"):
        general.append(("Appearance", f"0x{info['appearance']:04x}"))
    general += [("SupportedTechnologies", tech)]
    if le:
        general.append(("AddressType", "static" if le_type == 2 else "public"))
    general += [("Trusted", "true"), ("Blocked", "false")]
    if info.get("uuids"):
        general.append(("Services", ";".join(info["uuids"]) + ";"))
    lines = _section("General", general)
    if info.get("link_key"):
        k = info["link_key"]
        lines += _section("LinkKey", [("Key", k["key"]), ("Type", k["type"]),
                                      ("PINLength", k.get("pin_length", 0))])
    for k in info.get("ltks", []):
        lines += _section("LongTermKey" if k["central"] else "PeripheralLongTermKey",
                          [("Key", k["key"]), ("Authenticated", k["type"]),
                           ("EncSize", k["enc_size"]), ("EDiv", k["ediv"]), ("Rand", k["rand"])])
    if info.get("irk"):
        lines += _section("IdentityResolvingKey", [("Key", info["irk"]["key"])])
    return "\n".join(lines)


def export_bonds(st, bluez_dir):
    """Write our bonds that BlueZ doesn't have into its folder (for
    `portals bt use bluez`). Returns [(adapter, address)]."""
    out = []
    try:
        adapters = sorted(os.listdir(st.root))
    except OSError:
        return out
    for adapter in adapters:
        if not store.ADDR.match(adapter):
            continue
        for addr, info in st.devices(adapter).items():
            ddir = os.path.join(bluez_dir, adapter, addr)
            if os.path.exists(os.path.join(ddir, "info")):
                continue
            store.private_dir(os.path.join(bluez_dir, adapter))
            store.private_dir(ddir)
            fd = os.open(os.path.join(ddir, "info"), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            with os.fdopen(fd, "w") as f:
                f.write(info_text(info))
            if info.get("sdp"):
                cdir = os.path.join(bluez_dir, adapter, "cache")
                store.private_dir(cdir)
                with open(os.path.join(cdir, addr), "w") as f:
                    f.write("\n".join(_section("ServiceRecords", sorted(info["sdp"].items()))))
            out.append((adapter, addr))
    return out
