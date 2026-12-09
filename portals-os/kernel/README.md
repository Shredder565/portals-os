# The Portals kernel

Portals' own Linux kernel build. It is **Debian's kernel**, the same one Portals
already uses from trixie-backports, with the same source, Debian patches and
config. The only difference is a small config fragment, [`portals.config`](portals.config),
which tunes it for a responsive Windows-like desktop and for Wine. There are
no source patches.

> WARNING: Portals is in early development and not meant to be used. Test in a virtual machine only.

## What changes compared to Debian's kernel

Every line in `portals.config` has a comment explaining it. In short:

| Setting | Debian | Portals | Why |
|---|---|---|---|
| Preemption | voluntary (switchable) | **full** (`PREEMPT=y`, still switchable with `preempt=`) | The desktop, audio and games get the CPU sooner |
| Timer | 250 Hz | **1000 Hz** | Lower input and frame-pacing latency. Idle CPUs still stop the tick |
| NTSYNC | module | **built in** | `/dev/ntsync` for Wine's Windows-style synchronisation |
| futex_waitv | yes | yes (asserted) | Wine/Proton fsync |
| Transparent huge pages | — | **madvise** (asserted) | No compaction stalls, programs that ask still get them |
| zram default compressor | lzo-rle | **zstd** | Better compression for zram swap on low-RAM PCs |
| TCP congestion control | cubic | **BBR** | Faster downloads and lower latency on Wi-Fi |
| cpufreq | — | **schedutil** default, amd-pstate (active/EPP) and intel_pstate built in (asserted) | CPU frequency follows the load |
| Boot | — | **no logo, zstd-compressed image, deferred fbcon takeover** | Quiet, flicker-free boot that starts faster |
| Debug info | DWARF + BTF, -dbg package | **none** | Build takes about half as long, with no multi-GB package |
| Module signing | Debian key | **throw-away key per build** | Debian's key is private to Debian |
| MODVERSIONS | on | **off** | Without debug info this keeps the Rust drivers. DKMS is unaffected |

What you lose by having no debug info: BTF, which means no sched_ext schedulers, no
BPF CO-RE tools such as bpftrace, and no systemd `RestrictFileSystems=`. If that
becomes important, delete the "build size/time" block. The `-dbg` package is
still skipped because `build.sh` always sets the `nokerneldbg` build profile,
but expect the build to take about 1.5x as long.

(— means "whatever Debian has": the value is asserted either way.) Everything else, including all drivers, filesystems and security settings, is
exactly what Debian enables. `check-config.sh` fails the build if any module
from Debian's config gets dropped.

## How it is built

`build.sh` runs as root on Debian 13, normally inside `debian:trixie` through
`build-docker.sh`:

1. It enables `deb` + `deb-src` for trixie-backports and selects the version of
   `linux-image-amd64` there (or `$DEBIAN_KERNEL_VERSION`).
2. It downloads that version of the Debian source package `linux` with
   `apt-get source` (apt checks it against the signed archive), and Debian's
   config from `/boot/config-*` in the matching
   `linux-image-<abi>-amd64-unsigned` package.
3. It installs Debian's own build dependencies (`apt-get build-dep --arch-only linux`).
   These include rustc/bindgen when Debian builds Rust code. They must be
   present before configuring, because Kconfig probes the toolchain.
4. `dpkg-source -x` unpacks the source and applies Debian's patches. Debian's
   `debian/` directory is moved aside because `bindeb-pkg` writes its own.
5. `merge_config.sh -m .config portals.config`, then `make olddefconfig`, then
   **`check-config.sh`**. This checks every line of the fragment against the
   result and reports anything Debian enabled that got lost.
6. `make bindeb-pkg` builds the packages, with:
   * `uname -r`: `7.x.y-portals` (from `CONFIG_LOCALVERSION`)
   * `uname -v`: `#<N>-Portals SMP PREEMPT_DYNAMIC <Debian release date>`,
     and `/proc/version` names `portals@portals-os`
   * package version `7.x.y-portals<N>`, where N is the CI run number and also
     the `kernel-N` release number, so versions always go up
7. Two small meta-packages are added, like Debian's `linux-image-amd64`:
   `linux-image-portals` and `linux-headers-portals`. Each depends on the exact
   kernel of this build.

Output in `kernel/out/`:

```
linux-image-7.x.y-portals_7.x.y-portalsN_amd64.deb     kernel + modules
linux-headers-7.x.y-portals_7.x.y-portalsN_amd64.deb   for DKMS
linux-image-portals_7.x.y-portalsN_amd64.deb            meta-package
linux-headers-portals_7.x.y-portalsN_amd64.deb          meta-package
config-7.x.y-portals, SHA256SUMS, portals-kernel.info  (release, versions, build ID)
```

`linux-libc-dev` and the `-dbg` package are not shipped.

### Build locally

```sh
sh kernel/build-docker.sh config     # download + merge + check only (minutes)
sh kernel/build-docker.sh            # full build into kernel/out/
USE_CCACHE=1 PORTALS_REV=2 sh kernel/build-docker.sh
sh kernel/build-docker.sh build-id   # what CI compares to skip unchanged builds
```

Each run starts from a clean extracted tree. Downloads are cached per Debian
version in `kernel/work/dl/`, and the ccache lives in `kernel/.ccache/`. All of
these are ignored by git.

### CI (`build-kernel.yml`, goes in `.github/workflows/`)

* Triggers: a push touching `portals-os/kernel/**`, a manual run, and a weekly
  run (Monday 04:23 UTC) to pick up new backports uploads. Debian moves
  backports to new upstream point releases and security fixes.
* Builds are skipped when the build ID is the same as the newest `kernel-N`
  release's. The build ID is the Debian version plus a hash of `portals.config`
  and the scripts. A manual run always builds.
* Steps: shellcheck, config merge + `check-config.sh` (before compiling),
  build with ccache (cached by `actions/cache`), an install test in
  `debian:trixie` (packages install, initramfs gets built, NTSYNC=y), a QEMU/KVM
  boot test (the kernel must print its `-portals` version and start `/init` from
  its initramfs), then the `kernel-N` pre-release (`--latest=false`). Only the
  3 newest are kept.
* Time: expect roughly **1.5–2.5 h** on a 4-vCPU `ubuntu-24.04` runner for a
  cold build of Debian's full config without debug info. Most of that is
  compiling ~6000 modules. Rebuilds of the same Debian version with a warm
  ccache take about 30–45 min. `timeout-minutes: 350` leaves headroom.

## Secure Boot

The Portals kernel is **not signed** with a key that firmware trusts. Debian's
kernels are signed by Debian, and shim/GRUB only start kernels signed by
Debian (or by a key in the MOK list).

* With Secure Boot **on**, GRUB refuses the Portals kernel ("bad shim
  signature"). Users must turn Secure Boot off in the firmware settings. VMs:
  VirtualBox and QEMU/OVMF (as in our tests) have it off by default. Hyper-V
  Gen 2 has it on, so turn it off there.
* With Secure Boot off, nothing changes for the user. Kernel lockdown is not
  forced, and unsigned DKMS modules (e.g. NVIDIA) load.
* The in-tree modules are signed with a key that exists only during the
  build. This is integrity checking only and gives no Secure Boot trust.
* Later fix: a long-lived Portals signing key kept as a CI secret. `sbsign`
  signs vmlinuz and the same key signs the modules. Users enroll the
  certificate once with `mokutil --import`, the same flow as Ubuntu/DKMS.
  Until then, Debian's signed kernel is the only option on Secure Boot PCs.

## Rolling back to Debian's kernel

On an installed system, Debian's kernel is still available from trixie-backports:

```sh
sudo apt install linux-image-amd64                    # Debian's signed kernel
sudo reboot                                           # pick it under "Advanced options"
sudo apt purge linux-image-portals linux-headers-portals \
     'linux-image-*-portals' 'linux-headers-*-portals'
sudo update-grub
```

After the purge, `portals update` no longer installs Portals kernels, because
it only follows the meta-package (see below). If a Portals kernel will not boot, choose
another kernel under "Advanced options" in GRUB, or a Btrfs snapshot entry.
For quick latency experiments without reinstalling, boot with
`preempt=voluntary` (Debian's behaviour).

## Integration notes (for the integrator)

### 1. ISO build: use the newest `kernel-N` release

In `.github/workflows/build-iso.yml`, add this before "Build ISO in a Debian 13
container". Working directory is `portals-os/`.

```yaml
      - name: Add the newest Portals kernel to the ISO
        env:
          GH_TOKEN: ${{ github.token }}
        run: |
          tag=$(gh release list --limit 100 --json tagName --jq '.[].tagName' | grep '^kernel-' | sort -t- -k2 -n -r | head -n 1)
          if [ -z "$tag" ]; then echo "::error::No kernel-N release yet. Run build-kernel.yml first."; exit 1; fi
          mkdir -p config/packages.chroot
          gh release download "$tag" --dir config/packages.chroot \
            --pattern 'linux-image-*-portals_*_amd64.deb' \
            --pattern 'linux-image-portals_*_amd64.deb'
          ls -l config/packages.chroot
```

(Add `--pattern 'linux-headers-*'` only if the image should ship DKMS
headers, about 70 MB unpacked.)

### 2. `auto/config`: make live-build install the Portals kernel

Change one option. Keep `--linux-packages "linux-image"`:

```diff
-	--linux-flavours amd64 \
+	--linux-flavours portals \
```

And update the comment at the top ("kernel from trixie-backports" becomes
"Portals kernel, kernel/README.md").

Why this works:

* `lb chroot_linux-image` installs `<linux-packages>-<flavour>` =
  **`linux-image-portals`**. That is our meta-package. It is served from the
  local repository live-build makes out of `config/packages.chroot/` (live-build
  also installs every package placed there). Its dependency pulls in
  `linux-image-7.x.y-portals`, and the kernel postinst builds the live-boot
  initramfs.
* `linux-image-amd64` is no longer requested. Nothing else in the package
  lists depends on it, and the image is built without Recommends. So
  `chroot/boot` holds exactly one `vmlinuz-*`/`initrd.img-*` pair.
  `lb binary_linux-image` copies those into `binary/live/`. With a single
  flavour, the GRUB/syslinux stages rename them to `live/vmlinuz` and
  `live/initrd.img` (the bootloader templates and
  `portals/lib/portals/osinstall/steps.py:LIVE_KERNEL` expect those names).
  With two kernels in the chroot, that renaming breaks, so keep it to one.
* `--linux-packages none` would be wrong: it also turns off the copy into
  `binary/live/`.
* `config/archives/backports.*` can stay. Firmware and `linux-base` still
  come from backports, and the pin has no effect on the locally built packages.
  `firmware-*` from backports matches the kernel generation we build from.
* The Portals OS installer copies the live system, so installed systems get
  the Portals kernel and `linux-image-portals` (`update-initramfs -k all`
  already handles any kernel version).
* Suggested ISO CI assertion: also copy live-build's package manifest
  (`portals-amd64.packages`) to `out/`, then check
  `grep -q '^linux-image-.*-portals' out/portals-amd64.packages && ! grep -q '^linux-image-.*-amd64' out/portals-amd64.packages`.
  Also check the boot test's serial log for `-portals`.

An optional Secure Boot fallback: `--linux-flavours "portals amd64"` also ships Debian's
signed kernel as a second boot entry, at the cost of about 110 MB more on the
ISO. It needs the multi-kernel paths in live-build's bootloader stages and the
installer (`steps.py` picks the last kernel version) to be checked first.
Do not enable it blindly.

### 3. `portals update`: treat `kernel-N` like `runtime-N`

In `portals/lib/portals/update.py`:

```python
KINDS = ("portals", "runtime", "kernel")
TAG_RE["kernel"] = re.compile(r"kernel-(\d+)")
ASSET_RE["kernel"] = re.compile(r"linux-(image|headers)-[^_/]*portals_[^_/]+_amd64\.deb")
```

Rules for the kernel kind:

* **Only follow if opted in.** Act only when `linux-image-portals` is installed
  (`dpkg_version("linux-image-portals")`). Users who rolled back by purging it
  are never moved back. Download the `linux-headers-*` assets only when
  `linux-headers-portals` is installed.
* **Never on Secure Boot.** If
  `/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c`
  ends in byte 1, skip and say why. Otherwise the new unsigned kernel becomes
  GRUB's default and the PC will not boot.
* Never in the live session (as today). Check the GitHub sha256 digests (as today).
  `already_installed()` works unchanged because the names are `name_version_arch.deb`.
* Install the image and its meta-package together, e.g.
  `apt-get install ./linux-image-7.x.y-portals_….deb ./linux-image-portals_….deb`.
  Then `apt-mark auto` the versioned `linux-image-*-portals` /
  `linux-headers-*-portals` packages. Debian's
  `/etc/kernel/postinst.d/apt-auto-removal` keeps the running, newest and
  previous kernels, and `apt-get autoremove` removes older ones. This avoids
  filling `/boot`.
* After a kernel install, touch `/run/reboot-required` and tell the user to
  restart. Portals Settings can show it like the other kinds.
* Releases are pruned to the newest 3, so only ever look at the newest.

## Files

| File | Purpose |
|---|---|
| `portals.config` | The Portals config fragment (documented line by line) |
| `build.sh` | Download, configure, check, build, package (runs in Debian 13) |
| `build-docker.sh` | Runs `build.sh` in `debian:trixie` |
| `check-config.sh` | Asserts the merged config has every Portals value and lost no Debian module. Also run in CI before the build |
| `build-kernel.yml` | GitHub Actions workflow. Move it to `.github/workflows/` |
