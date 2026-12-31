"""What the installer offers (languages, layouts, zones, disk cards) and the
backend additions the new window needs (disk contents, account picture)."""
import json
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))

from portals.osinstall import choices as C  # noqa: E402
from portals.osinstall import plan as P  # noqa: E402
from portals.osinstall import steps as S  # noqa: E402
from portals.osinstall.actions import Func, WriteFile  # noqa: E402
from portals.osinstall.disks import Disk, parse_lsblk  # noqa: E402
from portals.osinstall.runner import plan_text  # noqa: E402


class Lists(unittest.TestCase):
    def test_languages_from_glibc(self):
        with tempfile.TemporaryDirectory() as d:
            sup = os.path.join(d, "SUPPORTED")
            with open(sup, "w") as f:
                f.write("de_DE.UTF-8 UTF-8\nde_DE ISO-8859-1\naf_ZA.UTF-8 UTF-8\n"
                        "sr_RS@latin UTF-8\nca_ES.UTF-8@valencia UTF-8\n")
            os.makedirs(os.path.join(d, "locales"))
            with open(os.path.join(d, "locales", "af_ZA"), "w") as f:
                f.write('LC_IDENTIFICATION\ntitle "x"\nlanguage "Afrikaans"\n'
                        'territory "South Africa"\nEND LC_IDENTIFICATION\n')
            langs = C.list_languages(sup, os.path.join(d, "locales"))
        codes = [x[0] for x in langs]
        self.assertEqual(codes[:len(C.LANGUAGES)], [x[0] for x in C.LANGUAGES])
        self.assertEqual(codes.count("de_DE.UTF-8"), 1)
        self.assertIn(("af_ZA.UTF-8", "Afrikaans (South Africa)", ""), langs)
        self.assertIn("ca_ES.UTF-8@valencia", codes)
        self.assertNotIn("sr_RS@latin", codes)
        for code in codes:   # every offered language passes the plan's check
            self.assertEqual(P.Plan(disk="/dev/sda", locale=code, username="u",
                                    password="x").problems(), [], code)

    def test_keyboards_from_xkb(self):
        with tempfile.NamedTemporaryFile("w", suffix=".lst", delete=False) as f:
            f.write("! model\n  pc105  Generic 105-key PC\n\n! layout\n  us   English (US)\n"
                    "  de   German\n  custom  A user-defined custom Layout\n  ara  Arabic\n"
                    "\n! variant\n  intl  us: English (US, intl.)\n")
        try:
            self.assertEqual(C.list_keyboards(f.name),
                             [("ara", "Arabic"), ("us", "English (US)"), ("de", "German")])
        finally:
            os.unlink(f.name)
        self.assertEqual(C.list_keyboards("/nonexistent"), C.KEYBOARDS)
        self.assertEqual(C.default_keyboard_for("de_AT.UTF-8"), "at")
        self.assertEqual(C.default_keyboard_for("fi_FI.UTF-8"), "fi")
        self.assertEqual(C.default_keyboard_for("xx_YY.UTF-8"), "us")

    def test_zones(self):
        self.assertEqual(C.zone_parts("America/Argentina/Buenos_Aires"),
                         ("Buenos Aires", "America, Argentina"))
        import datetime
        winter = datetime.datetime(2026, 1, 15, tzinfo=datetime.timezone.utc)
        self.assertEqual(C.utc_offset("Europe/Berlin", winter), "UTC+01:00")
        self.assertEqual(C.utc_offset("America/New_York", winter), "UTC−05:00")
        self.assertEqual(C.utc_offset("No/Such_Zone"), "")
        zones = C.list_timezones()
        self.assertEqual(zones[-1], "Etc/UTC")
        self.assertIn("Europe/Berlin", zones)


class DiskCards(unittest.TestCase):
    def test_describe(self):
        self.assertEqual(C.disk_size(1000204886016), "1 TB")
        self.assertEqual(C.disk_size(8000000000), "8 GB")
        self.assertEqual(C.disk_size(1500000000000), "1.5 TB")
        self.assertEqual(C.disk_size(512110190592), "512 GB")
        win = Disk("sda", "/dev/sda", 512110190592, "Samsung SSD 870 EVO", "sata",
                   rotational=False, parts=3, used=256055095296, systems=["Windows"])
        card = C.describe_disk(win)
        self.assertEqual(card, {"path": "/dev/sda", "name": "Samsung SSD 870 EVO",
                                "kind": "SATA SSD", "size": "512 GB", "icon": "ssd",
                                "note": "Erases Windows · 3 partitions", "used": 0.5,
                                "usable": True})
        empty = Disk("vda", "/dev/vda", 64 * 10 ** 9, "", "virtio")
        card = C.describe_disk(empty)
        self.assertEqual((card["name"], card["kind"], card["note"], card["used"]),
                         ("Disk vda", "Virtual disk", "Empty: nothing on it yet", 0.0))
        hdd = Disk("sdb", "/dev/sdb", 2 * 10 ** 12, "WD Red", "sata", rotational=True,
                   parts=1, used=10 ** 12)
        self.assertEqual((C.disk_kind(hdd), C.disk_icon(hdd), C.disk_note(hdd)),
                         ("Hard drive", "hdd", "1 partition · 1 TB in use"))
        small = Disk("sdc", "/dev/sdc", 8 * 10 ** 9, "Stick", "usb", True, False,
                     "too small (needs at least 16 GB)")
        self.assertEqual((C.disk_kind(small), C.disk_icon(small), C.disk_note(small)),
                         ("USB drive", "usb", "Too small (needs at least 16 GB)"))

    def test_lsblk_contents(self):
        data = {"blockdevices": [
            {"name": "sda", "path": "/dev/sda", "size": 512110190592, "model": "Samsung",
             "type": "disk", "rm": False, "tran": "sata", "rota": False, "children": [
                 {"name": "sda1", "path": "/dev/sda1", "size": 104857600, "type": "part",
                  "fstype": "vfat"},
                 {"name": "sda2", "path": "/dev/sda2", "size": 400000000000, "type": "part",
                  "fstype": "ntfs"},
                 {"name": "sda3", "path": "/dev/sda3", "size": 50000000000, "type": "part",
                  "fstype": "ext4"}]},
            {"name": "sdb", "path": "/dev/sdb", "size": 2000000000000, "model": "HDD",
             "type": "disk", "rm": False, "tran": "sata", "rota": True}]}
        sda, sdb = parse_lsblk(json.dumps(data))
        self.assertEqual((sda.parts, sda.used, sda.systems, sda.rotational),
                         (3, 450104857600, ["Windows", "Linux"], False))
        self.assertEqual((sdb.parts, sdb.used, sdb.systems, sdb.rotational),
                         (0, 0, [], True))


class Picture(unittest.TestCase):
    def plan(self, **kw):
        return P.Plan(disk="/dev/sda", username="zoe", full_name="Zoe", password="pw",
                      hostname="zoe-portals", **kw)

    def test_no_picture_no_actions(self):
        acts = S._user(self.plan(), S.PlanProbe(self.plan()))
        self.assertFalse([a for a in acts if "AccountsService" in a.render()])

    def test_picture_written_for_accountsservice(self):
        png = b"\x89PNG\r\n\x1a\nfake"
        with tempfile.TemporaryDirectory() as d:
            plan = self.plan(picture=png, target=d)
            acts = S.picture_actions(plan)
            self.assertIsInstance(acts[0], Func)
            self.assertIsInstance(acts[1], WriteFile)
            self.assertEqual(acts[1].path, os.path.join(d, "var/lib/AccountsService/users/zoe"))
            self.assertIn("Icon=/var/lib/AccountsService/icons/zoe", acts[1].content)
            acts[0].fn()
            with open(os.path.join(d, "var/lib/AccountsService/icons/zoe"), "rb") as f:
                self.assertEqual(f.read(), png)
        self.assertNotIn("fake", repr(plan))          # not in the logged plan
        self.assertIn("account picture", plan_text(self.plan(picture=png)))


if __name__ == "__main__":
    unittest.main()
