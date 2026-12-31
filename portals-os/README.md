# Portals OS — Phases 1 and 2

> [!WARNING]
> **In early development and not meant to be used.** Builds can break, wipe the disk they
> are installed to, or change without notice. Only try them in a virtual machine you don't mind losing.

Phase 1 builds the Portals ISO. Phase 2 builds the Windows runtime bundle and the
`portals-run` capsule launcher (see "Phase 2" below).

The ISO is Debian 13 (trixie) with the trixie-backports
kernel (NTSYNC on), a Btrfs install through Calamares, and KDE Plasma 6 as the
placeholder shell.

## What is in here

| Path | What it does |
| --- | --- |
| `auto/config` | live-build options: Debian 13, UEFI + BIOS boot, Secure Boot via Debian's shim, no Debian installer |
| `config/archives/backports.*` | Adds trixie-backports and pins the kernel, firmware and `linux-base` to it |
| `config/package-lists/` | Desktop (Plasma, fonts) and system (Btrfs, Snapper, zram, Mesa/Vulkan, PipeWire, firmware, Calamares) packages |
| `config/includes.chroot/` | Files copied into the image: Calamares layout and branding, Snapper config, SDDM and Plasma defaults |
| `config/hooks/normal/` | Build-time scripts: Portals name in os-release, Calamares settings, Snapper before/after every apt run, optional packages |
| `scripts/build-docker.sh` | Builds the ISO inside a privileged `debian:trixie` container |
| `scripts/boot-test.sh` | Boots the ISO in QEMU with UEFI and waits for a login prompt |
| `scripts/check-config.py` | Static checks that run without Debian |
| `.github/workflows/build-iso.yml` | CI: lint, build, boot-test, upload the ISO |

## Disk layout the installer creates

GPT, a 1 GiB EFI system partition, and the rest Btrfs (zstd compression) with subvolumes:

| Subvolume | Mounted at | Purpose |
| --- | --- | --- |
| `@` | `/` | System; snapshotted by Snapper before and after each update |
| `@home` | `/home` | User files |
| `@capsules` | `/var/lib/portals/capsules` | Per-app Windows capsules (Phase 3); kept out of system snapshots |
| `@snapshots` | `/.snapshots` | Snapper snapshots |

Swap is zram (compressed RAM).

## Build it

**On GitHub (easiest from Windows):** push this repository to a GitHub repo. The
workflow builds the ISO, boot-tests it, and attaches it to the run as the
`portals-iso` artifact.

**On a Linux machine or WSL2 with Docker:**

```sh
sh scripts/build-docker.sh          # about 20–40 minutes; ISO lands in out/
sudo apt install qemu-system-x86 ovmf socat
sh scripts/boot-test.sh out/portals-amd64.hybrid.iso
```

**Directly on Debian 13:** `sudo apt install live-build && sudo lb config && sudo lb build`.

## Phase 1 exit test

The automated boot test proves the live ISO boots. The exit test also needs a
clean install, done by hand until automated install testing (openQA) is set up:

1. Create a VM with UEFI firmware, 4 GB RAM and a 64 GB disk; boot the ISO.
2. Run "Install Portals" from the desktop and accept the default (erase disk).
   Next to Windows (UEFI): in Windows, Disk Management > right-click C: > Shrink Volume, leave the space unallocated;
   Install Portals then offers "Next to Windows". Every start asks which system to use (settings: windows,
   choice_timeout, default in `/etc/portals/bootmgr.conf`, then `sudo portals boot sync-bootmgr`).
3. Reboot into the installed system and log in.
4. Check: `findmnt -t btrfs` shows the four subvolumes; `cat /etc/os-release`
   says Portals; `uname -r` is 6.14 or newer; `ls /dev/ntsync` exists;
   `sudo snapper list` works.

## Known gaps

- Not yet built end to end: the session that wrote this could not reach Debian's
  mirrors. The first CI run is the first real build; expect package-name fixes.
- `grub-btrfs` (boot into a snapshot from the GRUB menu) is installed only if the
  archive has it; otherwise rollback is from a live session with `snapper rollback`.
- Wallpaper and Plasma panel layout use Plasma's defaults (bottom taskbar, Start
  menu, tray), which already match the Windows layout.

# Phase 2: runtime bundle and `portals-run`

| Path | What it does |
| --- | --- |
| `runtime/bundle.conf` | Pinned versions for bundle `2027.1`: Wine 11.0, DXVK 3.1.1 (plus 2.7.1 for GPUs without Vulkan 1.4), VKD3D-Proton 3.1; Wine Mono and Gecko versions are read from Wine's source |
| `runtime/bundle.lock` | SHA-256 of every source, recorded on first fetch; a later mismatch stops the build. Commit it after the first build. |
| `runtime/build-bundle.sh` | Fetches and verifies sources, applies the patch queue, builds Wine in WoW64 mode, adds the translators, writes `manifest.json`, packages `portals-runtime-2027.1.deb` |
| `runtime/build-docker.sh` | Runs the build in Debian 13 with Wine's build dependencies |
| `runtime/patches/` | Portals patches to Wine; each must carry an `Upstream-MR:` link or the build refuses it |
| `runtime/portals-run` | The capsule launcher (Python 3) |
| `runtime/scripts/package-*.sh` | Build the two .deb packages |
| `runtime/tests/notepadpp-exit-test.sh` | Phase 2 exit test, automated (downloads Notepad++) |
| `runtime/tests/installer-flow-test.sh` | Offline test: builds a real 64-bit NSIS installer and runs it through capsule setup, silent install, shortcut check, menu entry, open-edit-save, and failed-setup rollback |
| `.github/workflows/build-runtime.yml` | CI: lint, build, package, run the exit test in Debian 13 |

Bundles install side by side under `/usr/lib/portals/runtimes/<id>/` and are never
upgraded in place; each capsule records the bundle it was created with and keeps it.

## `portals-run`

```sh
portals-run --capsule notepadpp --init                 # new capsule on the newest bundle
portals-run --capsule notepadpp -- ~/Downloads/npp.Installer.x64.exe /S
portals-run --capsule notepadpp --desktop-entry "Notepad++" \
            --exe 'C:\Program Files\Notepad++\notepad++.exe'
portals-run --capsule notepadpp --path                  # where the capsule lives
portals-run --list
```

On `--init` it creates the Wine prefix, selects Wine's Wayland driver on a Wayland
desktop, picks DXVK 3.x or 2.x from the GPU's Vulkan version, and copies DXVK and
VKD3D-Proton into the capsule. Every run sets the Direct3D DLL overrides. Linux file
paths passed in (for example from a file manager) are converted to `Z:\` paths.

## Phase 2 exit test

`runtime/tests/notepadpp-exit-test.sh` downloads the latest Notepad++ installer,
installs it silently into a capsule, creates its Start menu entry, launches it
through that entry with a text file (the same way the desktop does), types into it,
saves, and checks the file changed. CI runs it in Debian 13 under Xvfb.

## What was verified where

Verified in the authoring session (29 November 2026):

- `installer-flow-test.sh` passes against a stand-in runtime (Ubuntu's Wine 9.0):
  a real NSIS installer installs silently into a capsule, its Start Menu shortcut
  is found, the menu entry opens a file in the app, an edit is saved, and a failed
  setup leaves nothing behind.
- DXVK selection: a GPU reporting Vulkan 1.4 gets DXVK 3.x; one reporting 1.3
  gets DXVK 2.x.
- The build script against the real Wine 11.0 source: it read Mono 10.4.1 and
  Gecko 2.47.4 from it, and configure found every dependency once
  `libxkbregistry-dev` was added (now in the dependency list).
- Source checksum lock and tamper detection, patch-queue rule, both packaging
  scripts, all ISO build hooks in a chroot.

Not yet run, because the session's network blocked Debian, WineHQ and GitHub:
the full Wine 11.0 compile from the upstream tarball, the ISO build and boot
test, and the Notepad++ test. The only Wine 11.0 source reachable was Ubuntu's
repack, which strips generated files the build needs; the build now refuses a
repack with a clear message. CI runs all of these on its first push.
