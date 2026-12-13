# Portals Core

> [!WARNING]
> **In early development and not meant to be used.** Test it in a virtual machine only.

Portals Core is the start of Portals' own operating system. It is **not Linux** and does
not use any existing kernel: it is written from scratch in freestanding C. The first
goal is deliberately small: **boot on a UEFI PC and run small Windows programs**
(64-bit `.exe` files under 2 MB), implementing the Windows API they call ourselves.

## Milestone 3 (this directory): processes, threads and user mode

Portals Core starts as a UEFI application (`\EFI\BOOT\BOOTX64.EFI`), because that is
how every modern PC and VM boots, but it uses the firmware only for a moment
(`src/boot.c`: copy `\PORTALS\APPS` into a RAM disk, note the framebuffer, ACPI and
memory map, `ExitBootServices`). After that the machine is ours.

### The kernel

- **CPU** (`cpu.c`, `arch.S`): one GDT and TSS per CPU, a shared IDT with 256 vectors,
  `SYSCALL`/`SYSRET` (STAR/LSTAR/SFMASK) with `swapgs`: in the kernel GS points to the
  CPU's own data, in user mode to the thread's TEB, like on Windows.
- **Memory** (`mm.c`): physical page allocator from the UEFI memory map; kernel page
  tables with an identity map of the low 4 GB (supervisor only), a direct map of all
  RAM and a window for device memory (`map_mmio`, uncached or write-combining); one
  address space per process (4-level page tables, kernel half shared). User memory is
  committed lazily (demand-zero pages), with real `VirtualAlloc` reserve/commit/
  decommit/release, `VirtualProtect` (incl. `PAGE_GUARD`) and `VirtualQuery`.
- **Scheduler** (`sched.c`): kernel and user threads, each with its own kernel stack
  and FPU/SSE state (`fxsave`); 32 priority levels like Windows, round robin with a
  20 ms quantum on the APIC timer; preemption whenever a CPU returns to user mode.
- **Objects and waiting** (`object.c`): events, mutexes (with abandonment),
  semaphores, processes and threads are waitable; `WaitForSingleObject` /
  `WaitForMultipleObjects` (any/all, timeouts); a futex for `WaitOnAddress`.
- **Processes** (`process.c`): a Windows-style handle table per process
  (`CloseHandle`, `DuplicateHandle`), the PE loader (program at its preferred
  `ImageBase`, relocated only if that is taken), PEB with process parameters
  (command line, image path, environment), TEB and stack with guard pages per
  thread, exit codes, `TerminateProcess`. The kernel prints
  `[portals] NAME exited with code N` when a process ends.
- **System calls and exceptions** (`syscall.c`): about 30 system calls (see
  `ntdefs.h`). A CPU exception in user mode becomes a Windows exception: the kernel
  writes the `EXCEPTION_RECORD` and `CONTEXT` onto the user stack and continues the
  thread in the program's own exception dispatcher.
- **SMP** (`smp.c`): the other CPUs from the ACPI MADT are started with INIT-SIPI-SIPI
  (16-bit trampoline at 0x8000); one shared run queue under a spinlock; TLB shootdown
  by IPI when an address space shrinks.
- **Devices**: ACPI (`acpi.c`: FADT, MADT, MCFG, `\_S5` power off), local APIC timer and
  I/O APIC (`timer.c`), PS/2 keyboard (`keyboard.c`), framebuffer console + COM1
  (`console.c`), PCI enumeration with ECAM or ports 0xCF8, BAR sizing and MSI
  (`pci.c`), interrupt registration, driver table, block devices, file systems and the
  input event queue (`devices.c`).

### portals.dll: the Win32 API in user mode

Every process gets `portals.dll` (built from `src/user/`, embedded in the kernel)
mapped at `0x7FF000000000`. It is the Portals version of ntdll + kernel32 + msvcrt:

- `ntdll.c`: the user-mode loader (`ldr_start` resolves the program's imports - the
  names of kernel32, msvcrt, ucrtbase, `api-ms-win-*`, ntdll - sets up static TLS,
  runs TLS callbacks, calls the entry point), thread start-up, the process heap, the
  line-buffered console, and **x64 structured exception handling**:
  `RtlLookupFunctionEntry`, `RtlVirtualUnwind` (the `.pdata`/`.xdata` unwind codes,
  epilogue detection), `RtlUnwindEx`, `RaiseException`, `RtlCaptureContext` /
  `RtlRestoreContext`, vectored handlers, the unhandled-exception filter and
  `__C_specific_handler`. GCC's C++ exceptions (libgcc's SEH unwinder) and mingw's
  `__try1`/`__except1` work on these.
- `kernel32.c`: about 200 functions - threads (`CreateThread`, `ExitThread`,
  `SuspendThread`/`ResumeThread`, priorities), processes (`CreateProcess`,
  `GetExitCodeProcess`), waits, events, mutexes, semaphores; critical sections, SRW
  locks, condition variables, `InitOnceExecuteOnce`, `WaitOnAddress` (all in user mode
  on the kernel futex); TLS (`TlsAlloc`... and the static TLS directory); memory;
  environment (inherited by child processes); console; time.
- `msvcrt.c`: the C runtime subset (about 200 names), now thread-aware (`errno` and
  `strtok` per thread, real `_lock`/`_unlock`, `_beginthreadex`).
- `sys.S`: the system call stubs (`mov r10, rcx; mov eax, NR; syscall`).

A program that faults (invalid instruction, NULL pointer, writing to its own code,
touching kernel memory, a privileged instruction, stack overflow...) gets the exception
first; if nothing handles it, only that process ends, with the matching Windows status
code. The kernel keeps running.

### The shell

`dir`, `<name> [args]`, `run`, **`start <name>`** (background), **`ps`**, **`kill <pid>`**,
**Ctrl+C** (ends the foreground program, keyboard or serial), `echo`, `ver`, `mem`, `cls`,
`help`, `reboot`, `shutdown`.

What it does **not** do yet (honestly):

- Programs can only use the built-in DLL functions: `LoadLibrary` of real Windows DLLs
  comes in milestone 4. GUI programs (subsystem 2) are refused by the loader for now.
- No file access for programs (`CreateFile` fails); the kernel side of disks and FAT
  is being written next to this (see `kapi.h`).
- No AVX state (the kernel saves SSE with `fxsave`; XSAVE is not enabled, so programs
  see no AVX). One console shared by all programs (input goes to whoever reads).
- If the firmware loads Portals above 4 GB (machines with much RAM), user space starts
  above it and programs whose preferred base is lower are relocated.

### The kernel interface for drivers (`src/kapi.h`)

Other parts of Portals plug into the core through `src/kapi.h` (KAPI v1, stable):
memory (`page_alloc`, `kmalloc`, `phys_to_virt`, `map_mmio`), PCI (enumeration, config
access, BARs, MSI), interrupts (`irq_register_isa/gsi/pci`, `irq_alloc_vector`),
timers and `sleep_ms`, spinlocks, `kevent_t` (wait/event), kernel threads, the driver
table (`KAPI_DRIVER`), block devices, file system mounting, framebuffer and the input
event queue for the GUI, and extra system calls (0x1000-0x1FFF) for win32k-style
user-mode DLLs. `build.sh` compiles every `.c` file under `drivers/`, `fs/` and
`win32/NAME/kernel/` into the kernel and `win32/NAME/user/` into portals.dll; a folder
that does not compile is left out with a warning (`STRICT_EXTERNAL=1` makes it fail).

## Milestones 1 and 2 (done)

Milestone 1 ran inside UEFI boot services, using the firmware for memory, files,
keyboard, screen and timer. Milestone 2 became a kernel of its own after
`ExitBootServices` (memory map, page tables, GDT/IDT, APIC timer, PS/2 keyboard,
framebuffer console with its own font, ACPI power off) but still ran one program at a
time in ring 0.

## Size rule

Target programs **under 2 MB** first. The loader refuses anything bigger. Small programs
use a small part of the Windows API, so each one we make run teaches us exactly what to
implement next.

## Layout

| Path | What it is |
| --- | --- |
| `src/kapi.h` | **The kernel interface for drivers, file systems and the GUI** |
| `src/core.h` | The core's internal declarations |
| `src/ntdefs.h` | System call numbers and Windows exception structures (kernel + portals.dll) |
| `src/efi.h` | The UEFI structures and GUIDs we use |
| `src/boot.c` | `efi_main`: collects what the kernel needs, then ExitBootServices |
| `src/main.c` | `kmain` (brings the machine up), STARTUP.TXT, the shell, power off/restart |
| `src/cpu.c` | GDT, TSS, IDT per CPU, SYSCALL MSRs, interrupt dispatch, kernel exceptions, panic |
| `src/mm.c` | Page allocator, kernel page tables, address spaces, user memory, kernel heap |
| `src/sched.c` | Threads, scheduler, spinlocks |
| `src/object.c` | Waitable objects, `kwait_multiple`, futex, sleep |
| `src/process.c` | Processes, handle tables, PE loader, PEB/TEB, process end |
| `src/syscall.c` | System call table, user-mode CPU exceptions |
| `src/smp.c` | Starting the other CPUs, TLB shootdown |
| `src/pci.c` | PCI configuration space (ECAM / ports), enumeration, BARs, MSI |
| `src/devices.c` | IRQ registration, driver table, block devices, file systems, input events, framebuffer |
| `src/ulib_blob.S` | Embeds portals.dll in the kernel |
| `src/user/` | portals.dll: `ntdll.c` (loader, heap, SEH), `kernel32.c`, `msvcrt.c`, `sys.S` |
| `src/acpi.c` | ACPI tables (FADT, MADT, MCFG, DSDT `\_S5`), ACPI power off and restart |
| `src/timer.c` | PIC off, local APIC timer, I/O APIC, IPIs, calibration, clocks |
| `src/keyboard.c` | PS/2 keyboard driver (i8042, scan code set 1, US layout) |
| `src/console.c` | 16550 serial driver, framebuffer text console, input queue, `kprintf` |
| `src/font.c` | 8x16 font, generated by `tools/mkfont.py` |
| `src/ramdisk.c` | Copies the program files at boot and serves them afterwards |
| `src/fmt.c` | printf engine shared by the core and portals.dll |
| `src/libc.c` | memory/string helpers and UTF-8/UTF-16 conversion (core and portals.dll) |
| `src/arch.S` | Interrupt and SYSCALL entry, context switch, GDT reload, SMP trampoline |
| `tests/apps/*.c`, `*.cpp` | Test programs, built as normal mingw-w64 console programs (C++ with `-static`) |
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
sudo apt-get install -y mingw-w64 g++-mingw-w64-x86-64 mtools qemu-system-x86 ovmf xorriso python3
./build.sh     # out/portals.dll, out/BOOTX64.EFI, out/apps/*.exe, out/portals-core.img/.iso
./test.sh      # boots out/portals-core-test.img in QEMU and prints PASS/FAIL per check
```

`test.sh` boots the test image twice (KVM when `/dev/kvm` is usable, plain emulation
otherwise; about 15 seconds each): once with one CPU, once with four (`-smp 4`;
`SKIP_SMP=1` skips it). `STARTUP-TEST.TXT` runs every test program - the milestone 2
ones plus `threads` (two threads, events, `WaitForMultipleObjects`, a critical-section
counter that must be exact, mutex, semaphore, SRW lock + condition variable, two
CPU-bound threads that must both progress), `tls`, `process` (starts `child`, which
returns 7), `isolate` (a program reading/writing kernel memory and running privileged
instructions faults; only it ends; another process's memory is separate), `cppexc`
(C++ throw/catch, rethrow, destructors, exceptions in a thread), `seh` (`__try1`/
`__except1` around a NULL pointer write, vectored handlers), `smp` (threads land on
different CPUs) and `stress` (many processes, threads and big allocations; `mem` must
show the same free memory before and after). Then `tools/qemu-test.py` types `input
serial` plus a line over the serial port, `input ps2` plus a line on the emulated PS/2
keyboard (QEMU monitor `sendkey`), `start spin` (CPU-bound, in the background) while
`input fair` waits for typing in the foreground (both must progress), `ps`, `kill`,
`spin` + Ctrl+C, saves a screenshot of the framebuffer console as `out/screen.png`
(monitor `screendump`), and types `shutdown`, which must power QEMU off through ACPI.
The serial output is saved in `out/serial.log` (`out/serial-smp.log` for 4 CPUs).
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
4. Start the VM (give it 2 or more CPUs to see SMP). Portals Core runs `hello`, then
   waits for commands. Type `help`.
   VirtualBox gives the VM a PS/2 keyboard by default (keep it; a USB keyboard is not
   supported yet) and an I/O APIC (keep "Enable I/O APIC" ticked).

If the firmware does not boot it on its own, open the EFI boot manager and pick the disk
or the file `\EFI\BOOT\BOOTX64.EFI`.

## Next milestones, in order

1. **Milestone 1** (done): UEFI application that loads and runs small Windows console programs.
2. **Milestone 2** (done): own kernel after ExitBootServices: memory map, page
   allocator and page tables, GDT/IDT, APIC timer, PS/2 keyboard, framebuffer console,
   ACPI power off.
3. **Milestone 3** (done here): user mode, processes and threads, system calls,
   structured exceptions, SMP, the driver interface `kapi.h`.
4. **DLLs and the NT API**: a loader for real Windows DLLs (`LoadLibrary`, imports of
   imports, DllMain, forwarders, API sets), the `Nt*`/`Rtl*` surface of ntdll, more of
   kernel32/msvcrt/ucrt.
5. **Own FAT32 driver** (first through the RAM disk, then a real disk), file APIs for
   programs (`CreateFile`, `ReadFile`, `FindFirstFile`...), later a Portals file system.
6. **GUI**: graphics on the GOP framebuffer and a minimal user32/gdi32, enough for small
   GUI programs (a MessageBox, a window with text), plus a mouse driver.
7. **Drivers**: AHCI/NVMe storage, USB (xHCI keyboards and mice, so PS/2 emulation is no
   longer needed), network.
