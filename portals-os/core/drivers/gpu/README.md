# Portals Core display drivers (graphics milestone 1)

> [!WARNING]
> Early development. Test it in a virtual machine only.

The display drivers of Portals Core and what the desktop gets from them:
modes, mode changes at runtime, a framebuffer, damage-based presentation and
a hardware cursor. The interface is the "displays" section of
`core/src/kapi.h` (KAPI v1.2 proposal); the registry and the GOP fallback
live in `core/src/devices.c`, the users are the compositor
(`core/win32/gui/kernel/wm.c`) and the display settings of user32
(`core/win32/gui/{kernel,user}/display.c`).

## The interface (`kapi.h`)

A driver fills a `display_t` and calls `display_register()`:

| Member | What it is |
| --- | --- |
| `get_modes(d, out, max)` | the modes (width, height, refresh, flags `DMODE_PREFERRED` / `DMODE_EDID` / `DMODE_CURRENT`) |
| `set_mode(d, w, h, refresh)` | change the resolution; `d->mode` and `d->fb` (base, pitch in pixels, pixel format as bit shifts) describe the new framebuffer |
| `present(d, rects, n)` | the rectangles of `fb` that changed (damage); `NULL` when the adapter scans `fb` out directly |
| `cursor_image(d, argb, w, h, hotx, hoty)` / `cursor_move(d, x, y)` | hardware cursor plane, up to 64x64 ARGB (`DCAP_CURSOR`) |
| `read_edid(d, buf, len)` | the monitor's EDID (`DCAP_EDID`) |
| `frame_done` (kevent), `frames`, `present_pixels` | set after each present that reached the screen; statistics |
| `caps` | `DCAP_MODESET`, `DCAP_PRESENT`, `DCAP_CURSOR`, `DCAP_VSYNC`, `DCAP_HOTPLUG`, `DCAP_EDID`, `DCAP_FB_RAM` |

`display_primary()` is the adapter that shows the firmware's framebuffer, else
the first registered driver, else `gop0` (the firmware's GOP framebuffer, one
mode). `display_set_mode()` calls `set_mode` and tells the listeners
(`display_listen`, `DISPLAY_EV_MODE`); drivers report `DISPLAY_EV_HOTPLUG`
(output connected/disconnected, preferred mode changed) with `display_event`.
If the machine had no firmware framebuffer (virtio-gpu alone: OVMF drives it
"Blt only"), the first display that registers with a mode becomes the text
console's screen (the console calls its `present`).

## Drivers

| File | Adapter | Modes | Present | Cursor | EDID | Hot-plug |
| --- | --- | --- | --- | --- | --- | --- |
| `virtio_gpu.c` | virtio-gpu (QEMU `-device virtio-gpu-pci`, `virtio-vga`, cloud VMs), PCI 1AF4:1050 | any size up to 2560x1600 (EDID + common modes) | TRANSFER_TO_HOST_2D + RESOURCE_FLUSH per damaged rectangle | yes: 64x64 ARGB resource, UPDATE_CURSOR / MOVE_CURSOR on the cursor queue | GET_EDID | config interrupt (VIRTIO_GPU_EVENT_DISPLAY) -> GET_DISPLAY_INFO |
| `bochs.c` | QEMU std VGA (`-vga std`, `-device VGA`, `bochs-display`), PCI 1234:1111; VirtualBox VBoxVGA/VBoxSVGA, PCI 80EE:BEEF | VBE DISPI, any size that fits in VRAM (16 MB: up to 2560x1600) | none needed (LFB scanned out directly) | no | QEMU's EDID blob in the MMIO BAR | no |
| `vmsvga.c` | VMware SVGA II (`-vga vmware`, VMware, VirtualBox VMSVGA), PCI 15AD:0405 | WIDTH/HEIGHT/BPP registers up to MAX_WIDTH x MAX_HEIGHT | SVGA_CMD_UPDATE per rectangle in the FIFO, then SYNC | DEFINE_CURSOR (1-bit mask + 32-bit image) + CURSOR_X/Y/ON when the device has SVGA_CAP_CURSOR (VMware, VirtualBox; QEMU's emulation does not offer it) | no | no |
| `src/devices.c` | anything with a UEFI GOP framebuffer (`gop0`) | the firmware's mode only | none | no | no | no |
| `common.c` | EDID parsing (detailed, established, standard timings, monitor name), the mode list, the shell command `displays` | | | | | |
| `intel/` | Intel integrated graphics, display versions 9/11/12/13 (Skylake .. Raptor Lake), PCI 8086:xxxx at 00:02.0: stages 1-2 below | the firmware's mode only | damage copied into one of two GGTT framebuffers, PLANE_SURF flip latched at vblank (`DCAP_VSYNC` from vblank interrupts) | yes: cursor plane, 64x64 ARGB | DP AUX (DP/eDP) or GMBUS (HDMI/DVI) | no |

Mode changes are synchronous (the drivers poll the device), so the compositor
can call them under its lock. Each driver logs what it found on the serial
console, e.g.
`[gpu] virtio-gpu0: PCI 00:01.0, 1 scanout(s), output connected, EDID yes (monitor "QEMU Monitor"), host size 1280x800`
followed by `[gpu] virtio-gpu0 modes: 640x480 800x600 ... ; preferred 1280x800@60`.

Not done yet (honestly): no real vsync anywhere (`DCAP_VSYNC` is never set:
`frame_done` is signalled when the device has taken the frame; the compositor
paces itself at ~60 Hz), no page flipping (Bochs could flip with Y_OFFSET;
virtio-gpu could alternate two resources), only one output per adapter (the
desktop uses the primary display), virtio-gpu 3D (virgl / venus) and blob
resources, VMware's 3D and screen objects, VirtualBox's own VBVA hardware
cursor (VBoxVGA without VMSVGA has no cursor here), hot-plug on Bochs/VMware.

## The desktop on top of it

* **Presenting.** The compositor composes only dirty rectangles; then it hands
  exactly those to `present()`. On virtio-gpu the framebuffer is guest RAM in
  our pixel format, so the desktop is composed straight into it (no copy) and
  only the damaged rectangles travel to the host. On Bochs the rectangles are
  copied into the write-combined VRAM; on VMware they are copied and then
  announced with UPDATE commands.
* **Hardware cursor.** With `DCAP_CURSOR` the pointer is not composed at all:
  its image (each Windows cursor shape, anti-aliased edges kept as alpha) is
  uploaded once per shape, and a mouse move is a single `cursor_move`. In
  QEMU on virtio-gpu, 12 pointer moves flush 0 pixels (software cursor: each
  move recomposes two small rectangles). `mode cursor sw` forces the
  software pointer (screenshots - QEMU's `screendump` - do not show a
  hardware cursor, so the GUI test suite uses it).
* **Mode changes** (`ChangeDisplaySettingsExW` or the shell command `mode`):
  new back buffer and wallpaper for the new size, taskbar and clock
  re-laid out, Start menu and toasts closed, maximised windows resized to the
  new work area (WM_SIZE), windows that would be off-screen moved in, restore
  rectangles of maximised windows kept on the screen, `WM_DISPLAYCHANGE`
  (wParam 32, lParam = width | height << 16) to every top-level window,
  `GetSystemMetrics(SM_CXSCREEN/SM_CYSCREEN)` and the work area follow. When
  the desktop gives the screen back to the text console, the firmware's mode
  is set again. Hot-plug: the desktop follows the monitor's new preferred mode
  unless the user chose a mode.
* **user32**: `EnumDisplayDevicesA/W` (`\\.\DISPLAY1`, the adapter's name,
  `DISPLAY_DEVICE_PRIMARY_DEVICE`), `EnumDisplaySettings(Ex)A/W` (mode index,
  `ENUM_CURRENT_SETTINGS`, `ENUM_REGISTRY_SETTINGS`),
  `ChangeDisplaySettings(Ex)A/W` (`CDS_TEST`, `CDS_UPDATEREGISTRY`, a NULL
  DEVMODE = back to the saved mode; `DISP_CHANGE_*` results). System call
  `NR_Display` (0x10C0).
* **Shell**: `displays` (adapters, features, EDID, modes, statistics),
  `mode` (list), `mode 1920x1080[@60]`, `mode cursor hw|sw`, `gfxbench [n]`.
  Before the desktop is on, `mode WxH` chooses the mode the desktop starts in.
* **display.exe** (`core/tests/gpu/display.c`): a Win32 "Display settings"
  program: the adapter, the modes as radio buttons, Apply, and the Windows
  "Keep these display settings?" dialog with "Keep changes" / "Revert" that
  reverts by itself after 15 seconds.

## Tests

`core/tests/gpu/run.sh` builds a scratch copy (like `tests/gui/run.sh`),
display.exe and the GUI test programs, and runs `gpu-test.py` once per adapter
(`ADAPTERS="virtio std vmware gop"`; QEMU + OVMF, no KVM; `gop` uses
`-vga none -device ramfb`, a plain GOP framebuffer), then the GUI test suite
(`tests/gui/gui-test.py`, 44 checks) on virtio-gpu (`GUI_SUITE=0` leaves it
out). `test.sh` runs it in its extra section (`GPU_TESTS=0` to skip). Per
adapter it checks the driver and EDID lines, the `displays` command, the
desktop on that display, `EnumDisplayDevicesW`/`EnumDisplaySettingsW`/
`GetSystemMetrics`, mode changes 1024x768 -> 1280x800 -> 1920x1080 with the
shell command (screenshot after each: size, wallpaper, taskbar, the settings
window on screen, the work area), the display.exe radio button + Apply + Keep
changes, an unconfirmed change that reverts after 15 s, a maximised window
re-laid out at three sizes, the hardware cursor flushing nothing, gfxbench,
and idle cost. Screenshots: `SCRATCH/core/out/gpu/<adapter>/*.png`.

Results (QEMU 8.2 TCG, no KVM, 1 vCPU): virtio 57/57, std 54/54, vmware 53/53,
gop 17/17 checks, and the GUI suite 44/44 on virtio-gpu; about 2 minutes per
adapter.

## Performance (QEMU TCG, `gfxbench 60`)

| Display | Full-screen redraw (compose + present) | Present only | Clock update |
| --- | --- | --- | --- |
| virtio-gpu 1920x1080 (composed in place) | 33 ms = 30 fps | 0.7 ms | 0.7 ms |
| virtio-gpu 1280x800 | 17 ms = 57 fps | 0.4 ms | 0.5 ms |
| Bochs std VGA 1920x1080 (copy to VRAM) | 38 ms = 26 fps | 4.4 ms (the copy) | 0.6 ms |
| Bochs std VGA 1280x800 | 19 ms = 53 fps | 1.9 ms | 0.4 ms |
| VMware SVGA 1920x1080 / 1280x800 | 38 / 19 ms | < 0.1 ms (QEMU only records the rectangles) | 0.6 / 0.4 ms |
| GOP (ramfb) 800x600 | 6.8 ms = 145 fps | 1.0 ms | 0.3 ms |

The full-screen time is almost all software composition (wallpaper, shadows,
rounded corners) under emulation; presenting is cheap. The clock case (the
taskbar clock or gclock's window, ~1 frame/s) costs about 5 frames, 300-360
Kpixels and 10-20 ms of GUI-thread work per 5 s. Idle (nothing changing):
0 frames, 0 pixels, ~1 ms in 5 s on every adapter - both GUI threads sleep.
Hardware cursor (virtio-gpu): 12 pointer moves = 12 cursor commands and 0
pixels composed or flushed (software pointer: 30456 pixels for the same moves).

## Real GPUs: the plan

Intel, AMD and NVIDIA hardware is far bigger than the four virtual adapters
above; a driver for any of them is thousands of lines before the first pixel.
Order of work:

1. **Intel (i915-class, Gen9 "Skylake" to Gen12 "Tiger Lake"/Xe-LP)** first
   (stages 1-2 are done: see "Intel integrated graphics" below):
   the documentation is public (Intel PRMs), the hardware is in most laptops,
   and the firmware has already lit the panel. Step one is *taking over the
   firmware's mode*: find the PCI device (8086:xxxx, class 0300), map
   GTTMMADR (BAR0: registers + GTT) and GMADR (BAR2: aperture), read the
   active pipe/plane/transcoder state, and keep the GOP framebuffer as plane 1
   while we learn the hardware. Then, in order:
   * **GTT**: our own global GTT entries for framebuffers allocated by us
     (graphics memory is system RAM mapped through the GTT), so we can scan out
     any buffer - page flipping (PLANE_SURF writes latch at vblank) and real
     vblank interrupts (DE pipe interrupts via the display engine's IIR/IER)
     give `DCAP_VSYNC`.
   * **Display engine modesetting**: DPLL/clock programming, pipe timings
     (HTOTAL/VTOTAL...), transcoder, DDI buffers and link training for
     DisplayPort/eDP, HDMI/DVI via DDI, panel power sequencing and the
     backlight for eDP; EDID over GMBUS (I2C) or DP AUX; hot-plug interrupts
     (SDE/HPD). Universal planes: primary, sprite, and the cursor plane
     (CUR_CTL/CUR_BASE/CUR_POS) for `DCAP_CURSOR`.
   * **2D acceleration**: the blitter (BCS ring, XY_SRC_COPY / XY_COLOR_BLT)
     for window moves and fills, with the ring buffer, contexts and
     execlists (GuC submission on newer parts).
   * **3D**: the render engine (RCS), a Mesa-compatible command stream
     interface (i915/Xe UAPI-like ioctls) - only after the rest is solid.
2. **AMD (DCN 1.x-3.x display, GFX9+)**: the display core (DCN: HUBP planes,
   DPP, OPTC timing, DIO links, DMCUB firmware) is documented by the Linux
   amdgpu "DC" code; needs the ATOM BIOS tables (VBIOS) for clocks and links
   and signed PSP/SMU/DMCUB firmware loading. Same order: adopt the firmware
   mode, then planes + flips + vblank, then modesetting, then SDMA (2D copy),
   then GFX.
3. **NVIDIA**: Turing and later need signed GSP firmware for almost
   everything; the plan is to stay on the firmware's framebuffer (GOP) with
   our software compositor, then follow Nouveau's GSP-RM path for display
   (modesetting through GSP RPCs) once the other two work.

Until then every real GPU works through `gop0`: the firmware's mode, our
software compositor and dirty-rectangle copies - which is what milestone 1
of the GUI already did.


## Intel integrated graphics (`drivers/gpu/intel/`)

Stages 1-2 of the plan above (+ backlight and EDID). Files: `intel_ids.c`
(device ids -> platform, PCH type), `intel_display.c` (probe, adoption,
flips, cursor, interrupts, shell commands), `intel_ddc.c` (GMBUS, DP AUX,
EDID), `intel_backlight.c`, `intel_gpu.h` (registers). About 1600 lines,
27 KB of code in BOOTX64.EFI.

**Supported** (register layouts implemented), by *display* version:
9 = Skylake, Kaby Lake, Coffee/Whiskey/Amber Lake, Comet Lake; 11 = Ice
Lake, Elkhart Lake, Jasper Lake; 12 = Tiger Lake, Rocket Lake, Alder
Lake-S, Raptor Lake-S; 13 = Alder Lake-P/-N, Raptor Lake-P/-U. **Refused
before any MMIO access** (logged; `gop0` stays): Meteor/Arrow Lake (display
14), Lunar Lake (20), Broxton/Apollo Lake and Gemini Lake (Atom "Gen9 LP"),
DG1/Arc (discrete), Broadwell and older, unknown ids, anything not at
00:02.0 or without 16 MB BAR0, a framebuffer or memory decoding on.

**Stage 1 - adopt the firmware's mode** (reads only). Finds the lit pipe:
TRANS_CONF + TRANS_DDI_FUNC_CTL per transcoder (on display 9/11 the eDP
transcoder, TRANS_DDI_FUNC_CTL_EDP input select), port select (bits 30:28,
display 12+: 30:27 = port + 1) and mode (HDMI/DVI/DP; eDP = the eDP
transcoder, or on display 12+ DP on port A/B with PP_STATUS on), timings
(TRANS_HTOTAL/VTOTAL), DDI_BUF_CTL; plane 1 (PLANE_CTL format/order/tiling/
rotation, PLANE_SURF/STRIDE/SIZE/OFFSET); reads the GGTT entry of PLANE_SURF
(GSM = upper half of BAR0, size from GMCH_CTRL) and requires the GOP
framebuffer there (fb phys = aperture + surface offset, or the page itself)
with the same size, stride and pixel format. EDID: DP/eDP over the AUX
channel (I2C-over-AUX at 0x50, DEFER/NACK handled; also 16 bytes of DPCD),
HDMI/DVI over GMBUS (indexed read, pin pair per PCH: SPT/KBP B=5 C=4 D=6;
CNP/CMP B=1 C=2 D=4; ICP and later combo ports 1.., Type-C ports 9..; SPT/
KBP/CNP clock-gating workaround). The refresh rate is the EDID timing that
matches htotal/vtotal, else measured with PIPE_FRMCOUNT. It registers with
that one mode (`get_modes` returns it; the EDID's modes are logged and shown
by `intelgpu`; other sizes need stage 3).

**Stage 2 - own framebuffers, flips, vblank, cursor.** Two framebuffers in
system RAM (page_alloc, written through write-combining mappings after a
clflush) mapped into the GGTT above the aperture (256 KB aligned, 64 guard
PTEs to a scratch page, ranges whose entries alias the GOP pages skipped),
PTE = address | present, then GFX_FLSH_CNTL. The compositor draws into a
third RAM buffer (`DCAP_FB_RAM`, composed in place); `present()` copies the
damage plus whatever that buffer missed in the previous frame into the
buffer not on screen and writes PLANE_SURF once. PLANE_SURF is
double-buffered: the hardware latches it at the next vblank
(PLANE_SURFLIVE), so a flip never tears; a new PLANE_SURF is written only
after the vblank that latched the previous one (present waits for it, at
most a frame) and no buffer is written while scanned out. Vblank
interrupts: DE_PIPE_IMR/IIR/IER (vblank bit 0) behind GEN8_MASTER_IRQ
(0x44200, display 9) or GEN11_GFX_MSTR_IRQ (0x190010) + DISPLAY_INT_CTL
(0x44200) on 11+, via MSI; unmasked only while a flip is in flight (idle =
no interrupts); a check at boot (vblanks must arrive) and a storm guard
(unknown sources -> masters off, flips polled). frame_done is set when the
flip latched (`DCAP_VSYNC`). Cursor plane: CUR_CTL 0x27 (64x64 ARGB,
premultiplied from the straight ARGB of kapi), CUR_POS (sign/magnitude),
CUR_BASE written last (arms); two images alternate. Its DDB blocks come from
the top 32 of plane 1's allocation (PLANE_BUF_CFG shrunk and armed first,
two vblanks, then CUR_BUF_CFG), plane watermark levels that no longer fit
are switched off, cursor WM level 0 = 16 blocks/4 lines (display 13: also
the HW SAGV watermark). When the text console has the screen again
(`con_screen_released()` = 0, checked every 250 ms) plane 1 goes back to the
GOP framebuffer. Stage 2 is off (stage 1 only, `fb` = the GOP framebuffer)
when the GOP plane is tiled, rotated, offset, or shown on two pipes.

**Backlight** (eDP only, the PWM must be on): SPT/KBP: BLC_PWM_PCH_CTL1
(enable, polarity) + CTL2 (period << 16 | duty); CNP and later:
BLC_PWM_CTL + BLC_PWM_FREQ + BLC_PWM_DUTY. Only the duty cycle is written;
level 0..100 maps onto 1%..100% of the period (inverted polarity handled).
kapi: `display_t.set_backlight(d, level)` (`KAPI_DISPLAY_BACKLIGHT`; level
< 0 = query). Shell: `brightness [0..100]`, and `intelgpu [regs|off|on]`
(state, EDID modes, DPCD, backlight; `regs` dumps the registers for bug
reports; `off` puts plane 1 back on the GOP framebuffer and copies the
damage there - no flips, cursor plane or vsync - `on` undoes it).

**Tests.** `tests/gpu/intel/run.sh` (in `test.sh`'s extra section):
`run-host.sh` builds the driver with the host gcc against a register-level
fake (`fake_hw.c`: firmware state per display version, vblanks every
16.667 ms of virtual time, plane/cursor registers latched at vblank,
interrupts per generation, GGTT, GMBUS and DP AUX with EDIDs, PWM). 27
scenarios (12 platform set-ups + variations: no MSI, an interrupt storm, no
sink, tiled plane, clone mode, stale GGTT entries, and 10 refused cases) and
three EDID fixtures (`edid/*.hex`, made by `mkedid.py`), 1066 checks: detection,
adoption, EDID source, flips (screen read back through the GGTT equals the
drawing after each of ~20 damage presents; violations if PLANE_SURF is
rewritten before the latch, a scanned-out buffer changes, PTEs are not
flushed, or any register outside an allow-list is written), cursor
registers/DDB/watermarks, backlight math, zero MMIO on refused ids.
`qemu-idle.py` boots the kernel on QEMU's std VGA: the driver stays idle,
`intelgpu`/`brightness` answer.

**On a real Intel PC** (nothing of this has run on hardware yet). Boot
Portals Core from a USB stick with a serial console if possible; the
`[gpu] intel0:` lines say what was found (or why it was refused). Then
`displays`, `intelgpu`, `intelgpu regs`, `brightness`, `brightness 40`,
`desktop`. To check: the flip to our framebuffer (no black screen /
garbage: the PTE format and caching, IOMMU/VT-d off), vblank interrupts
arriving through MSI (`intelgpu`: vblanks counting while the desktop draws),
the cursor plane (DDB/watermark values; `mode cursor sw` falls back),
PSR on eDP panels (a flip must wake the panel), the GMBUS pin and AUX
channel per board, the PWM registers (some panels use DPCD/AUX backlight
instead: then `brightness` says so). If the desktop looks wrong, type
`intelgpu off` (blind if need be; serial works too) and start the desktop
again; if the boot itself goes wrong, leave the driver out of the build
(delete `drivers/gpu/intel/`): `gop0` is used. Known gap: a kernel panic
while the desktop's framebuffer is on screen prints to the GOP framebuffer,
which is then not shown (serial has it).

**Not done (stage 3, modesetting) - needs:** DPLL/clock programming (SKL
DPLL0-3 + DPLL_CTRL1/2; ICL+ combo-PHY and Type-C PLLs, MG/DKL PHYs), pipe
and transcoder timings, DDI buffer translation tables (from the VBT), DP link
training (clock recovery, channel equalisation, per-port vswing/pre-emphasis),
HDMI (TMDS clock, scrambling above 340 MHz, infoframes), panel power
sequencing (PP_ON/OFF delays from the VBT), power wells (PWR_WELL_CTL, AUX
wells for Type-C ports) and the DMC firmware for DC states, DDB allocation +
watermark computation from memory latencies (pcode), hot-plug (SDE/HPD
interrupts), more than one pipe, the VBT parser (OpRegion), PSR/FBC. Then
stage 4 (blitter). Stage 5 (3D) has begun:

**Stage 5, 3D (Gen9 only; off by default, never run on hardware).** The render
engine of Skylake .. Comet Lake draws OpenGL and Direct3D programs after `gpu3d on`:
`intel/intel_gt.c` (execlists, per-process page tables, buffers, fences, reset) and
the user-mode backend `win32/opengl/src/gen9_*.c`. How it works, what was tested and
how, a confidence table and what to try on a real PC: **`intel/README.md`**. Tests:
`tests/gpu/gen9/run.sh` and the second half of `tests/gpu/intel/run-host.sh`.
