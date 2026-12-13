# Portals Core

> [!WARNING]
> **In early development and not meant to be used.** Test it in a virtual machine only.

Portals Core is the start of Portals' own operating system. It is **not Linux** and does
not use any existing kernel: it is written from scratch in freestanding C. The first
goal is deliberately small: **boot on a UEFI PC and run small Windows programs**
(64-bit `.exe` files under 2 MB), implementing the Windows API they call ourselves.

## Milestone 2 (this directory): our own kernel

Portals Core still starts as a UEFI application (`\EFI\BOOT\BOOTX64.EFI`), because that
is how every modern PC and VM boots, but it uses the firmware only for a moment:

1. **Before ExitBootServices** (`src/boot.c`) it copies every file in `\PORTALS\APPS`
   and `\PORTALS\STARTUP.TXT` into memory (a small RAM disk), records the GOP
   framebuffer, the ACPI root pointer (RSDP), the clock and the memory map, then calls
   `ExitBootServices` (retrying with a fresh map key if the firmware's map changed).
2. **After that the machine is ours.** No more firmware calls (except, as a last resort,
   UEFI runtime `ResetSystem` if our own power-off/restart fails):
   - **CPU** (`cpu.c`): own GDT (kernel segments, user segments and a TSS ready for
     milestone 3), own IDT for all exceptions and interrupts. The double-fault and
     page-fault handlers run on their own stacks (IST), so even a stack overflow is caught.
   - **Memory** (`mm.c`): a physical page allocator built from the UEFI memory map
     (firmware boot memory is reclaimed once it is no longer needed), our own page tables
     (identity map; page 0 unmapped so NULL pointers fault; program code read-only +
     executable, data and stacks no-execute, a guard page under each stack; the
     framebuffer write-combining), and a kernel heap that also backs `HeapAlloc`/`malloc`;
     `VirtualAlloc`/`VirtualProtect`/`VirtualQuery` use real page rights.
   - **ACPI** (`acpi.c`): RSDP -> XSDT -> FADT, MADT and DSDT. Power off writes `\_S5`'s
     sleep type to PM1a_CNT (found with the small AML byte scan many hobby kernels use);
     restart uses the FADT reset register, then the keyboard controller.
   - **Time** (`timer.c`): the legacy PIC is masked; the local APIC timer ticks at
     1000 Hz (`GetTickCount`, `Sleep`, which halts the CPU until it is time) and the TSC
     backs `QueryPerformanceCounter`. Both are calibrated against the ACPI PM timer (the
     PIT if there is none). Device interrupts go through the I/O APIC.
   - **Keyboard** (`keyboard.c`): PS/2 (i8042) driver on IRQ 1, US layout with Shift,
     Caps Lock and Ctrl. QEMU and VirtualBox emulate PS/2; most PCs emulate it for USB
     keyboards ("USB legacy support" in the firmware setup). The serial port is a second
     console: what you type there works exactly like the keyboard.
   - **Screen** (`console.c`, `font.c`): our own text console on the framebuffer, with an
     8x16 font drawn for Portals (`tools/mkfont.py`), light text on a dark fall-brown
     background, the 16 Windows console colours (`SetConsoleTextAttribute`), scrolling
     that only redraws changed cells, and everything mirrored to COM1.
3. **The shell and the Windows programs work as in milestone 1**: `dir`, `<name> [args]`,
   `run`, `echo`, `ver`, `mem`, `cls`, `help`, `reboot`, `shutdown`; 64-bit console `.exe`
   files under 2 MB with the built-in kernel32/msvcrt subset (about 130 kernel32 and 200
   msvcrt/ucrt names). A program that faults (invalid instruction, NULL pointer, writing
   to its own code, stack overflow...) ends with the matching Windows status code; the
   kernel keeps running.

What it does **not** do yet (honestly):

- Programs still run **in ring 0, in the kernel's address space**, one at a time. Page
  rights catch many bugs, but a program could still overwrite the kernel on purpose.
- No file access for programs (`CreateFile` fails); the RAM disk is read-only and only
  holds `\PORTALS\APPS` and `STARTUP.TXT`. No own disk or FAT driver yet.
- No threads, no processes started by programs, no structured exception handling, no
  GUI, no USB (only legacy PS/2 emulation), no network, one CPU core.
- The console font has ASCII only (other characters show as `?`).

## Milestone 1 (done): UEFI application

The first version ran inside UEFI boot services: it loaded and ran the same programs
using the firmware for memory, files, keyboard, screen and timer.

## Size rule

Target programs **under 2 MB** first. The loader refuses anything bigger. Small programs
use a small part of the Windows API, so each one we make run teaches us exactly what to
implement next.

## Layout

| Path | What it is |
| --- | --- |
| `src/efi.h` | The UEFI structures and GUIDs we use |
| `src/boot.c` | `efi_main`: collects what the kernel needs, then ExitBootServices |
| `src/main.c` | `kmain` (brings the machine up), STARTUP.TXT, the shell, power off/restart |
| `src/cpu.c` | GDT, TSS, IDT, interrupt dispatch, CPU exceptions, panic |
| `src/mm.c` | Physical page allocator, page tables and page rights, kernel heap |
| `src/acpi.c` | ACPI tables (FADT, MADT, DSDT `\_S5`), ACPI power off and restart |
| `src/timer.c` | PIC off, local APIC timer, I/O APIC, calibration, sleep, clocks |
| `src/keyboard.c` | PS/2 keyboard driver (i8042, scan code set 1, US layout) |
| `src/console.c` | 16550 serial driver, framebuffer text console, input queue, `kprintf` |
| `src/font.c` | 8x16 font, generated by `tools/mkfont.py` |
| `src/ramdisk.c` | Copies the program files at boot and serves them afterwards |
| `src/process.c` | PE loader, TEB/PEB/TLS, page rights, running and ending a program |
| `src/kernel32.c` | kernel32 (and a few ntdll) functions |
| `src/msvcrt.c` | C runtime (msvcrt.dll, ucrtbase, api-ms-win-crt-*), DLL name table |
| `src/fmt.c` | printf engine shared by the core and the C runtime |
| `src/libc.c` | memory/string helpers and UTF-8/UTF-16 conversion |
| `src/arch.S` | setjmp/longjmp, stack switch, GDT reload, interrupt entry stubs |
| `tests/apps/*.c` | Test programs, built as normal mingw-w64 console programs |
| `tests/STARTUP.TXT` | Startup commands for the released image |
| `tests/STARTUP-TEST.TXT` | Startup commands for the test image |
| `tools/mkgpt.py` | Wraps the FAT file system into a GPT disk image (standard library only) |
| `tools/mkfont.py` | The console font drawings; writes `src/font.c` (`--preview F.png` for a sample) |
| `tools/qemu-test.py` | Drives QEMU for `test.sh`: serial and PS/2 typing, screenshot, power off |
| `build.sh` / `test.sh` | Build everything / boot it in QEMU and check the results |
| `build-core.yml` | GitHub Actions workflow (copy of `.github/workflows/build-core.yml`) |

## Build and test

On Ubuntu 24.04:

```sh
sudo apt-get install -y mingw-w64 mtools qemu-system-x86 ovmf xorriso python3
./build.sh     # out/BOOTX64.EFI, out/apps/*.exe, out/portals-core.img, out/portals-core.iso
./test.sh      # boots out/portals-core-test.img in QEMU and prints PASS/FAIL per check
```

`test.sh` boots the test image once (KVM when `/dev/kvm` is usable, plain emulation
otherwise; about 10 seconds either way). `STARTUP-TEST.TXT` runs every test program, then
`tools/qemu-test.py` types `input serial` plus a line over the serial port, `input ps2`
plus a line on the emulated PS/2 keyboard (QEMU monitor `sendkey`), saves a screenshot of
the framebuffer console as `out/screen.png` (monitor `screendump`), and types `shutdown`,
which must power QEMU off through ACPI. The serial output is saved in `out/serial.log`.
Other machine setups can be tried with e.g. `QEMU_EXTRA="-m 4G -smp 2" ./test.sh` or
`QEMU_EXTRA="-machine pc" ./test.sh`.

To try the shell yourself in QEMU (the screen opens in a window; the serial console is in
your terminal):

```sh
cp /usr/share/OVMF/OVMF_VARS_4M.fd /tmp/vars.fd
qemu-system-x86_64 -machine q35 -m 256M \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=/tmp/vars.fd \
  -drive format=raw,file=out/portals-core.img -serial stdio
```

To add your own program, copy it into the image (it must be a 64-bit console `.exe`
under 2 MB):

```sh
mcopy -i out/portals-core.img@@1M myprog.exe ::/PORTALS/APPS/
```

## Boot it in VirtualBox

1. Create a new VM: type "Other", version "Other/Unknown (64-bit)", 256 MB RAM or more.
2. In Settings > System, tick **Enable EFI (special OSes only)**.
3. Either attach `portals-core.iso` as the optical drive, or convert the disk image and
   attach it as a hard disk:
   `VBoxManage convertfromraw portals-core.img portals-core.vdi --format VDI`
4. Start the VM. Portals Core runs `hello`, then waits for commands. Type `help`.
   VirtualBox gives the VM a PS/2 keyboard by default (keep it; a USB keyboard is not
   supported yet) and an I/O APIC (keep "Enable I/O APIC" ticked).

If the firmware does not boot it on its own, open the EFI boot manager and pick the disk
or the file `\EFI\BOOT\BOOTX64.EFI`.

## Next milestones, in order

1. **Milestone 1** (done): UEFI application that loads and runs small Windows console programs.
2. **Milestone 2** (done here): own kernel after ExitBootServices: memory map, page
   allocator and page tables, GDT/IDT, APIC timer, PS/2 keyboard, framebuffer console,
   ACPI power off.
3. **User mode, processes and a system call layer**: each program in ring 3 with its own
   address space (loaded at its preferred base, no relocation needed), the Win32 functions
   reached through `syscall`/`sysret` (the GDT and TSS are already laid out for it), and
   then several programs and threads with a scheduler on the APIC timer.
4. **Own FAT32 driver** (first through the RAM disk, then a real disk), file APIs for
   programs (`CreateFile`, `ReadFile`, `FindFirstFile`...), later a Portals file system.
5. **GUI**: graphics on the GOP framebuffer and a minimal user32/gdi32, enough for small
   GUI programs (a MessageBox, a window with text), plus a mouse driver.
6. **Drivers**: AHCI/NVMe storage, USB (xHCI keyboards and mice, so PS/2 emulation is no
   longer needed), network.
