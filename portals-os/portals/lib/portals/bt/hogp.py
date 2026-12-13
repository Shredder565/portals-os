"""HID over GATT (HOGP): Bluetooth LE mice, keyboards, pens, remotes.

Linux has no HOGP in the kernel, so this does what BlueZ's hog plugin does:
over the device's ATT channel, find each HID service (0x1812), read its
Report Map and the Report Reference of each Report, turn notifications on,
and hand the report descriptor and every input report to /dev/uhid.

One Session per connected device runs in its own thread (blocking ATT
client); it reports "ready", "not-hid" or "ended" through a callback.
"""
import select
import socket
import struct

from . import att, uhid

HID_SERVICE, DEVICE_INFO = "1812", "180a"
REPORT_MAP, REPORT, HID_INFO, PROTOCOL_MODE, PNP_ID = "2a4b", "2a4d", "2a4a", "2a4e", "2a50"
REPORT_REFERENCE, CCCD = "2908", "2902"
INPUT, OUTPUT, FEATURE = 1, 2, 3
UHID_TO_HOGP = {uhid.FEATURE_REPORT: FEATURE, uhid.OUTPUT_REPORT: OUTPUT,
                uhid.INPUT_REPORT: INPUT}
EIO = 5


def uses_report_ids(descriptor):
    """Does a HID report descriptor number its reports (a Report ID item)?
    Then every report on the wire to uhid starts with its ID."""
    i = 0
    while i < len(descriptor):
        b = descriptor[i]
        if b == 0xFE:                       # long item: size, tag, data
            if i + 1 >= len(descriptor):
                break
            i += 3 + descriptor[i + 1]
            continue
        size = (0, 1, 2, 4)[b & 3]
        if b & 0xFC == 0x84:
            return True
        i += 1 + size
    return False


def discover(client):
    """GATT discovery of the HID services -> (services, pnp).
    services: [{map, country, mode, reports: [{handle, props, id, type, cccd}]}]
    pnp: (vendor, product, version) or None."""
    services, pnp = [], None
    for start, end, uuid in client.services():
        if uuid == DEVICE_INFO:
            for c in client.characteristics(start, end):
                if c["uuid"] == PNP_ID:
                    try:
                        v = client.read(c["handle"])
                    except att.AttError:
                        continue
                    if len(v) >= 7:
                        pnp = struct.unpack_from("<HHH", v, 1)
        if uuid != HID_SERVICE:
            continue
        chars = client.characteristics(start, end)
        svc = {"map": b"", "country": 0, "mode": None, "reports": []}
        for i, c in enumerate(chars):
            last = chars[i + 1]["decl"] - 1 if i + 1 < len(chars) else end
            if c["uuid"] == REPORT_MAP:
                svc["map"] = client.read_long(c["handle"])
            elif c["uuid"] == HID_INFO:
                v = client.read(c["handle"])
                svc["country"] = v[2] if len(v) >= 3 else 0
            elif c["uuid"] == PROTOCOL_MODE:
                svc["mode"] = c["handle"]
            elif c["uuid"] == REPORT:
                rep = {"handle": c["handle"], "props": c["props"], "id": 0, "type": INPUT,
                       "cccd": None}
                if c["handle"] < last:
                    for h, du in client.descriptors(c["handle"] + 1, last):
                        if du == REPORT_REFERENCE:
                            v = client.read(h)
                            if len(v) >= 2:
                                rep["id"], rep["type"] = v[0], v[1]
                        elif du == CCCD:
                            rep["cccd"] = h
                svc["reports"].append(rep)
        if svc["map"]:
            svc["ids"] = uses_report_ids(svc["map"])
            services.append(svc)
    return services, pnp


class Session:
    """connect() -> a connected ATT socket; open_uhid() -> uhid.Device;
    report(kind, detail) is called from this thread ("ready" with a dict,
    "not-hid", or "ended" with an error text or "")."""

    def __init__(self, connect, open_uhid, name, phys, uniq, report):
        self.connect, self.open_uhid = connect, open_uhid
        self.name, self.phys, self.uniq = name, phys, uniq
        self.report = report
        self.sock = None
        self.client = None
        self.services = []
        self.devices = []        # uhid.Device per service
        self.by_handle = {}      # input report value handle -> (service, report)
        self.stopping = False

    def stop(self):
        self.stopping = True
        s = self.sock
        if s is not None:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def run(self):
        error = ""
        try:
            self.sock = self.connect()
            if self.stopping:
                return
            self.client = att.Client(self.sock)
            self.client.exchange_mtu()
            self.services, pnp = discover(self.client)
            if not self.services:
                self.report("not-hid", None)
                return
            self._start(pnp or (0, 0, 0))
            self.report("ready", {"services": len(self.services),
                                  "vendor": (pnp or (0,))[0],
                                  "product": (pnp or (0, 0))[1]})
            self._serve()
        except (OSError, att.AttError, TimeoutError, ValueError, IndexError, struct.error) as e:
            # (IndexError, struct.error: a device that sends malformed PDUs)
            error = "" if self.stopping else (getattr(e, "strerror", None) or str(e))
        finally:
            for d in self.devices:
                d.close()
            if self.sock is not None:
                self.sock.close()
            self.report("ended", error)

    def _start(self, pnp):
        c = self.client
        for svc in self.services:
            if svc["mode"] is not None:
                c.write_command(svc["mode"], b"\x01")       # Report protocol
            for rep in svc["reports"]:
                if rep["type"] == INPUT:
                    self.by_handle[rep["handle"]] = (svc, rep)
                    if rep["cccd"] is not None and rep["props"] & att.PROP_NOTIFY:
                        c.write(rep["cccd"], b"\x01\x00")
            dev = self.open_uhid()
            self.devices.append(dev)
            svc["uhid"] = dev
            dev.create(name=self.name, phys=self.phys, uniq=self.uniq, descriptor=svc["map"],
                       vendor=pnp[0], product=pnp[1], version=pnp[2], country=svc["country"])

    def _forward(self, handle, value):
        hit = self.by_handle.get(handle)
        if not hit:
            return
        svc, rep = hit
        data = bytes([rep["id"]]) + value if svc["ids"] and rep["id"] else value
        svc["uhid"].input(data)

    def _flush(self):
        q, self.client.queue = self.client.queue, []
        for handle, value in q:
            self._forward(handle, value)

    def _serve(self):
        c = self.client
        self._flush()
        while not self.stopping:
            r, _, _ = select.select([c.sock] + self.devices, [], [])
            if c.sock in r:
                pdu = c.recv(0)
                note = c.incoming(pdu) if pdu else None
                if note:
                    self._forward(*note)
            for dev in self.devices:
                if dev in r:
                    self._from_kernel(dev, dev.read())
            self._flush()

    def _find(self, svc, rtype, rid):
        for rep in svc["reports"]:
            if rep["type"] == rtype and (rep["id"] == rid or not svc["ids"]):
                return rep
        return None

    def _from_kernel(self, dev, ev):
        svc = next(s for s in self.services if s.get("uhid") is dev)
        t = ev["type"]
        if t == uhid.OUTPUT:
            data = ev["data"]
            rid, payload = (data[0], data[1:]) if svc["ids"] and data else (0, data)
            rep = self._find(svc, UHID_TO_HOGP.get(ev["rtype"], OUTPUT), rid)
            if rep:
                if rep["props"] & att.PROP_WRITE_CMD:
                    self.client.write_command(rep["handle"], payload)
                else:
                    self.client.write(rep["handle"], payload)
        elif t == uhid.SET_REPORT:
            rep = self._find(svc, UHID_TO_HOGP.get(ev["rtype"], FEATURE), ev["rnum"])
            data = ev["data"][1:] if svc["ids"] and ev["data"] else ev["data"]
            err = EIO
            if rep:
                try:
                    self.client.write(rep["handle"], data)
                    err = 0
                except (att.AttError, TimeoutError):
                    pass
            dev.write(uhid.set_report_reply(ev["id"], err))
        elif t == uhid.GET_REPORT:
            rep = self._find(svc, UHID_TO_HOGP.get(ev["rtype"], FEATURE), ev["rnum"])
            reply = uhid.get_report_reply(ev["id"], EIO)
            if rep:
                try:
                    value = self.client.read(rep["handle"])
                    if svc["ids"]:
                        value = bytes([ev["rnum"]]) + value
                    reply = uhid.get_report_reply(ev["id"], 0, value)
                except (att.AttError, TimeoutError):
                    pass
            dev.write(reply)
