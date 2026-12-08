"""Tests for the one-click VirtualBox install (portals os-install --auto-vbox).

Run: python3 -m pytest -q tests/osinstall/test_auto.py
"""
import os
import sys
import types

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))

from portals.osinstall import auto  # noqa: E402
from portals.osinstall.runner import InstallError  # noqa: E402


def disk(path, usable=True):
    return types.SimpleNamespace(path=path, usable=usable)


def props(**kw):
    store = {k: v for k, v in kw.items()}
    sets = []

    def get(name):
        return store.get(name)

    def put(name, value):
        store[name] = value
        sets.append((name, value))
    return store, sets, get, put


def live(monkeypatch, on=True):
    monkeypatch.setattr(auto, "is_live", lambda *a, **k: on)
    monkeypatch.setattr(auto.os, "geteuid", lambda: 0)


def test_does_nothing_outside_live(monkeypatch):
    live(monkeypatch, on=False)
    _, sets, get, put = props(AutoInstall="1")
    assert auto.run([], get=get, put=put, installer=lambda *a, **k: 1 / 0) == 0
    assert sets == []


def test_does_nothing_without_request(monkeypatch):
    live(monkeypatch)
    monkeypatch.setattr(auto, "wait_for_request", lambda get: False)
    _, sets, get, put = props()
    assert auto.run([], get=get, put=put, installer=lambda *a, **k: 1 / 0) == 0
    assert sets == []


def test_wait_for_request_retries_until_service_answers():
    answers = iter([None, None, "1"])
    slept = []
    assert auto.wait_for_request(lambda n: next(answers), tries=5, delay=1, sleep=slept.append)
    assert slept == [1, 1]


def test_build_plan_from_properties(monkeypatch):
    monkeypatch.setattr(auto.P, "detect_firmware", lambda: "uefi")
    monkeypatch.setattr(auto.P, "detect_source", lambda: "/run/live/rootfs/filesystem.squashfs")
    _, _, get, _ = props(FullName="Neil Smith", Password="", Timezone="America/Chicago")
    plan = auto.build_plan(get, disks=[disk("/dev/sr0", usable=False), disk("/dev/sda")])
    assert plan.disk == "/dev/sda"
    assert plan.username == "neil" and plan.full_name == "Neil Smith"
    assert plan.no_password and plan.autologin
    assert plan.timezone == "America/Chicago" and plan.keyboard == "us"
    assert plan.problems() == [] or all("password" in p.lower() for p in plan.problems())


def test_success_reports_progress_clears_password_and_powers_off(monkeypatch):
    live(monkeypatch)
    monkeypatch.setattr(auto, "wait_for_request", lambda get: True)
    monkeypatch.setattr(auto.P, "detect_firmware", lambda: "bios")
    monkeypatch.setattr(auto.P, "detect_source", lambda: "/run/live/rootfs/filesystem.squashfs")
    store, sets, get, put = props(AutoInstall="1", FullName="Neil Smith", Password="secret1")
    seen = {}

    def installer(plan, on_progress):
        seen["plan"] = plan
        on_progress(0.0, "Partitioning")
        on_progress(1.0, "Done")
    off = []
    rc = auto.run([], get=get, put=put, installer=installer,
                  poweroff=lambda: off.append(1), disks=[disk("/dev/sda")])
    assert rc == 0 and off == [1]
    assert seen["plan"].password == "secret1" and not seen["plan"].no_password
    assert seen["plan"].firmware == "bios"
    assert ("Status", "installing: Partitioning 0%") in sets
    assert store["Status"] == "done" and store["Password"] == "" and store["AutoInstall"] == ""


def test_failure_reports_step_and_does_not_power_off(monkeypatch):
    live(monkeypatch)
    monkeypatch.setattr(auto, "wait_for_request", lambda get: True)
    monkeypatch.setattr(auto.P, "detect_firmware", lambda: "uefi")
    monkeypatch.setattr(auto.P, "detect_source", lambda: "/run/live/rootfs/filesystem.squashfs")
    store, _, get, put = props(AutoInstall="1", FullName="Neil Smith")

    def installer(plan, on_progress):
        raise InstallError(9, "Install the boot loader", "grub-install exited 1", "/var/log/x.log")
    off = []
    rc = auto.run([], get=get, put=put, installer=installer,
                  poweroff=lambda: off.append(1), disks=[disk("/dev/sda")])
    assert rc == 1 and off == []
    assert store["Status"].startswith("failed: Install the boot loader: grub-install exited 1")


def test_no_disk_fails_cleanly(monkeypatch):
    live(monkeypatch)
    monkeypatch.setattr(auto, "wait_for_request", lambda get: True)
    store, _, get, put = props(AutoInstall="1")
    rc = auto.run([], get=get, put=put, installer=lambda *a, **k: None,
                  poweroff=lambda: None, disks=[])
    assert rc == 1 and store["Status"].startswith("failed: preparing: No disk")


if __name__ == "__main__":
    import pytest
    sys.exit(pytest.main([__file__, "-q"]))
