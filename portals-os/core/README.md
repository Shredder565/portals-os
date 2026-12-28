# Portals Core

> [!WARNING]
> **In early development and not meant to be used.** Test it in a virtual machine only.

Portals Core is the start of Portals' own operating system. It is **not Linux** and does
not use any existing kernel: it is written from scratch in freestanding C. It boots on
a UEFI PC and **runs ordinary 64-bit Windows programs**, small ones of our own and real
ones of others (Python, Node.js, SQLite, esbuild, 7-Zip...: see
[COMPATIBILITY.md](COMPATIBILITY.md) for what works and what does not), implementing the
Windows API they call ourselves.

## Milestones 3 and 4 (this directory): processes, threads, user mode, real DLLs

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
  decommit/release, `VirtualProtect` (incl. `PAGE_GUARD`) and `VirtualQuery`. What is
  committed is counted against the RAM there is (there is no page file), so running out
  of memory is an error (`ERROR_COMMITMENT_LIMIT`), never a crash.
- **Programs and DLLs** (`image.c`): an image is mapped from its file, a page at a time as
  it is touched, at any size (a 91 MB `node.exe` runs on a 256 MB machine). Read-only pages
  are shared by all processes that use the file and can be dropped and read again when
  memory is short; written pages become private copies; relocations are applied per page;
  sections keep their read/write/execute rights. A file in use cannot be written or
  deleted (it can be renamed), a cut-off or damaged one is refused before it starts.
- **Scheduler** (`sched.c`): kernel and user threads, each with its own kernel stack
  (32 KB) and FPU/SSE/AVX state (`xsave`, with the components the CPU has; `fxsave` on
  CPUs without it; CPUID, XCR0 and `KUSER_SHARED_DATA` promise the same); 32 priority levels like Windows, round robin with a
  20 ms quantum on the APIC timer; preemption whenever a CPU returns to user mode.
- **Objects and waiting** (`object.c`): events, mutexes (with abandonment),
  semaphores, processes and threads are waitable; `WaitForSingleObject` /
  `WaitForMultipleObjects` (any/all, timeouts); a futex for `WaitOnAddress`.
- **Asynchronous I/O** (`kio.c`, `pipe.c`, `job.c`): overlapped requests on files, pipes
  and sockets with events, completion routines (user APCs, alertable waits) and I/O
  completion ports; anonymous and named pipes (byte and message mode); waitable timers;
  job objects; `GetThreadContext` / `SetThreadContext`; `CreateProcess` with inherited
  handles, redirection, handle lists, environment and current folder. System calls
  0x1F00.. (`kio_abi.h`).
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
- **Displays** (`drivers/gpu/`, graphics milestone 1): virtio-gpu 2D (damage flush,
  hardware cursor, EDID, hot-plug), QEMU std VGA / VirtualBox VBoxVGA (Bochs DISPI) and
  VMware SVGA II drivers with runtime mode changes, behind the kapi.h "displays"
  interface (registry and GOP fallback in `devices.c`). The desktop presents damage
  rectangles through it, uses the hardware cursor, and follows mode changes
  (`ChangeDisplaySettingsExW`, display.exe with the keep/revert dialog, shell `mode`).
  `tests/gpu/run.sh` (in `test.sh`'s extra tests) tests every adapter in QEMU.
- **USB** (`drivers/usb/`, milestone 1): xHCI host controllers (`xhci.c`: firmware
  handoff, command/event rings, MSI-X, USB 2 + USB 3 root ports, hot-plug), the USB core
  (`usb.c`: enumeration, USB 2 hubs with transaction translators, the `usb` thread and
  shell command), HID keyboards/mice/tablets (`hid.c`: same input events as PS/2;
  tablets as absolute positions) and mass storage (`msc.c`: bulk-only SCSI; sticks get
  the next drive letter and lose it when unplugged). EHCI, UHCI and OHCI too, and isochronous
  transfers on all four (sound). Not yet: webcams, USB 3 hubs' SuperSpeed half.
  `tests/usb/run.sh` (part of `test.sh`'s extra tests) boots QEMU without PS/2 and with
  a USB keyboard, mouse, hub, tablet and two sticks, types, moves the pointer on the
  desktop, reads/writes files and unplugs/re-plugs devices.

- **Game controllers** (`drivers/input/gamepad*.c`, `drivers/usb/xpad.c`): pads that describe themselves
  (HID, any button/axis layout), Xbox 360 and Xbox One/Series (their own USB interfaces), DualShock 4
  and DualSense over USB; vibration, hot-plug. Programs see them through XInput (four slots, Sony and
  generic pads included, unlike Windows), DirectInput 8 (keyboard, mouse and joystick; no force
  feedback effects), `joyGetPosEx` and raw input with `hid.dll`'s `HidP_*`. Shell: `gamepad`; Settings >
  System > Controllers shows buttons and axes and tests the motors. Not done: Bluetooth and wireless
  receivers, the old `dinput.dll`, `RIDEV_NOLEGACY`, `HidD_*`. Tests: `tests/usb/host/run-host.sh`
  (reports, fuzzing), `tests/usb/run-pads.sh` (models of the five pads over usbredir into QEMU: the
  real USB drivers, but **no real pad yet**).
- **USB sound** (`drivers/usb/uac*.c`): USB Audio Class 1.0 and 2.0, playback and recording, the
  device's volume and mute, its clock (2.0), asynchronous feedback; 1 or 2 channels, 16/24/32 bits.
  A device that is plugged in becomes the default and gives it back when it goes; running streams move along.
  Not done: implicit feedback, more than two channels, MIDI, volume keys. `tests/usb/run-sound.sh`.

### Installing to a disk (`drivers/setup`, `apps/setup`)

`portals-setup.exe` ("Install Portals") puts Portals on a whole disk or into the free space next to
Windows or Linux, repairs its start-up and removes it. The rules that protect other people's data,
what is on the disk afterwards and the limits: `drivers/setup/README.md`. Start from a USB stick or a
CD (or the live ISO's menu), type `desktop` (the live ISO does it by itself), then Start > Install Portals. Tests: `tests/setup/run.sh`.

Started from a CD or the live ISO (`drivers/setup/live.c`), C: is made in memory and filled with Portals' files; what is
saved there is gone when the computer is switched off, and no disk of the computer becomes C:. Tests: `tests/live/run.sh`.

### Laptops: ACPI, power, touchpads (`drivers/acpi`, `drivers/i2c`, `drivers/input`)

- **AML interpreter** of our own (`aml*.c`, no ACPICA): DSDT + SSDTs into a namespace, byte code
  run in place. Scope/Device/Method/Name/Alias/OperationRegion/Field/IndexField/BankField/Mutex/
  Event/Processor/PowerResource/ThermalZone, If/Else/While/Break/Continue/Return, arithmetic and
  logic, Buffer/Package/String operators, CreateXField, Index/RefOf/DerefOf/CondRefOf, Store/
  CopyObject with implicit conversions, Notify, Acquire/Release (global lock), Sleep/Stall, Load/
  LoadTable, Match, To*/Concatenate/Mid. `_OSI` answers like Windows 10/11, `_OS` "Microsoft
  Windows NT", `_REV` 2. Regions: SystemMemory, SystemIO, PCI_Config, CMOS, EmbeddedControl;
  SMBus/GPIO/GenericSerialBus read as zero (no handler yet). While loops are stopped after 10 s.
  Resource templates (`_CRS`): IRQ, I/O, memory, address spaces, GPIO, I2C.
- **Boot** (`acpi.c`): tables, `\_PIC(1)`, `_REG`, `\_SB._INI`, `_STA`/`_INI` of every device, `_PRT`
  of every bridge (`irq_register_pci` now routes legacy PCI interrupts through it: link devices or
  I/O APIC inputs), the SCI interrupt, fixed events and GPE blocks with `_Lxx`/`_Exx`, a worker
  thread for methods and Notify. **Embedded controller** (`ec.c`): ECDT or PNP0C09, `_Qxx` queries.
- **Power** (`power.c`, `power_sys.c`): battery (`_BIX`/`_BIF`/`_BST`), AC adapter (`_PSR`), lid,
  power/sleep buttons, thermal zones (`_TMP`, `_CRT`). Win32: `GetSystemPowerStatus`,
  `CallNtPowerInformation` (battery state, capabilities), `SetSuspendState`
  (`win32/power/user`), `WM_POWERBROADCAST`; a battery in the taskbar tray. Power button, critical
  battery or temperature: orderly shutdown (registry and files flushed, `\_PTS(5)`, `\_S5`, PM1).
  Lid close: display off (`power lid nothing|off|sleep`). Settings are not saved yet.
  Shell: `acpi [info|ns|eval|crs|prt|test|dump]`, `power`.
- **Suspend to RAM (S3)** (`drivers/acpi/sleep.c`, `src/suspend.c`): the sleep button, `power sleep
  [seconds]` (the RTC alarm wakes it), Start menu > Sleep, `SetSuspendState` (returns after waking),
  lid close if chosen. Programs get `PBT_APMSUSPEND`, then `PBT_APMRESUMEAUTOMATIC` (and
  `PBT_APMRESUMESUSPEND` if a person woke it). Registry and files are written, NTFS volumes marked
  clean; threads are frozen where they wait; the drivers stop their devices; the other CPUs stop;
  `\_PTS(3)`, wake vector in the FACS, PM1. The SMP trampoline is also the wake vector: real mode ->
  long mode -> `cpu_load` (GDT, IDT, TSS, MSRs as at boot), then MTRR/PAT, local and I/O APIC, clocks,
  PCI configuration space (BARs, MSI, MSI-X tables), `\_WAK(3)`, CPUs (INIT-SIPI-SIPI), devices.
  Drivers register with `pm_register` (kapi.h): virtio-blk, AHCI, NVMe, Bochs/std VGA, virtio-gpu,
  VMware SVGA, HDA, xHCI/EHCI/UHCI/OHCI (USB devices are detached and enumerated anew), PS/2,
  e1000(e), virtio-net, RTL8139, RTL8168 (untested, as the rest of it). `power s3` says whether it is
  possible; **if a device in use cannot come back it is refused** with a message that names it, and
  the machine goes to standby instead (display off, slow polling until a key, the mouse or the power
  button; also `power standby`): the firmware's framebuffer without a driver of ours (GOP: nobody
  would set its mode again), Intel graphics, I2C controllers and touchpads, Intel Wi-Fi, files open on
  a USB disk or Portals running from one, no `\_S3`. `power s3 dry` does everything but fall asleep.
  Not done: `_PRW` wake-up by USB or network, D-states and `_PSx`, hibernation (S4). **Tested in QEMU
  only.** On real PCs the firmware's own quirks (video BIOS, SMM, embedded controllers) come on top.
- **Touchpads**: Synopsys DesignWare I2C (`drivers/i2c`: Intel LPSS as PCI functions or ACPI
  devices, AMD; polled), HID over I2C (`drivers/input/i2c_hid*.c`: PNP0C50, `_DSM`, reset, report
  descriptor, input by APIC interrupt or polling - a GpioInt needs a GPIO driver we do not have),
  Windows Precision Touchpad (`ptp.c`: Input Mode 3; pointer with acceleration, tap, two-finger tap
  = right click, three = middle, two-finger scrolling as `WM_MOUSEWHEEL`/`WM_MOUSEHWHEEL`, click
  pad button, palm rejection). `hidparse.c` is the report descriptor parser USB HID uses too.
  Shell: `i2c [scan]`, `touchpad`. **Never run on real hardware**: QEMU has neither device.
- **Tests**: `tests/acpi/run.sh` (host: interpreter against iasl-compiled ASL, events/EC/power/
  `_PRT` against simulated registers; QEMU q35 and pc with `asl/fakebat.asl` loaded by
  `-acpitable`: the battery's state comes from COM2, the event is a PCI hot-plug GPE; power button
  by `system_powerdown`; `s3.sh`: S3 on q35, pc and VMware SVGA with every device above in use, 1, 2 and
  4 CPUs, woken by the monitor, a key and the RTC alarm, and three machines that must refuse) and `tests/input/run.sh` (host: controller register model, a touchpad
  model, gestures on Microsoft's sample PTP descriptor). Both are in `test.sh`'s extra tests.

### Wi-Fi (milestone 1: `net/wifi`, `drivers/net/wifi`, `win32/wlanapi`)

**No real Wi-Fi card has run any of this.** No emulator imitates one, so everything above the
last hardware layer is tested on the build machine against a simulated radio, and the hardware
layer against a model of the card written by the same hand. Details, limits and the list of
what is tested how: `net/wifi/README.md`; the Intel driver: `drivers/net/wifi/iwl/README.md`.

- **The 802.11 station stack** (`net/wifi`, ours - no hostap / mac80211 parts): management and
  data frames, information elements (SSID, rates, DS, RSN, RSNX, HT / VHT / HE), scanning with a
  BSS table and world-safe regulatory rules (2.4 GHz 1-11 active; 5 GHz passive until an access
  point is heard; DFS channels passive only), the station state machine (open or SAE
  authentication, association, 4-way and group key handshakes, reconnect with back-off, beacon
  loss, basic roaming, power save), WPA2-PSK and WPA3-SAE (group 19, hunting-and-pecking and
  hash-to-element, on `net/tls`'s P-256, hashes and AES), CCMP-128 with replay counters,
  management frame protection (BIP-CMAC-128), 802.11 <-> Ethernet conversion (the TCP/IP stack
  and DHCP run unchanged on `wlan0`), A-MSDU receive, block ack sessions with an A-MPDU
  reordering buffer. **WEP and WPA1/TKIP networks are refused** (insecure; there is no such
  code); WPA-Enterprise and GCMP are not there.
- **Drivers** (`wifi_ops` in `net/wifi/ieee80211.h`): a virtual adapter with three simulated
  access points for QEMU (`wifi sim`), and an **Intel driver for AX200 / AX201 / AX210 / AX211**
  (`drivers/net/wifi/iwl`: firmware file loader, boot handshake, command queue, NVM, UMAC scan,
  PHY / MAC contexts, station, TX / RX) - **UNTESTED ON HARDWARE**; it needs Intel's firmware
  file, which **we do not ship**: the user copies `iwlwifi-*.ucode` to `C:\PORTALS\FIRMWARE`
  (where to get it and its licence: the driver's README). 7260 / 8265 / 9260 cards are
  recognised by PCI ID and reported as not supported yet.
- **Windows side**: `wlanapi.dll` (`WlanOpenHandle`, `WlanEnumInterfaces`, `WlanScan`,
  `WlanGetAvailableNetworkList`, `WlanConnect` with a profile XML, `WlanDisconnect`,
  `WlanQueryInterface`, `WlanRegisterNotification`, `WlanGetProfile` / `WlanSetProfile` /
  `WlanDeleteProfile` / `WlanGetProfileList`); saved networks in the registry, joined
  automatically when in range (also after boot); the passphrase is stored encrypted with a
  machine key - **obfuscation, not protection, until DPAPI exists** (the key lies next to it in
  the SYSTEM-only SAM hive). Shell: `wifi scan | connect <ssid> [passphrase] | status | forget
  <ssid> | disconnect | saved | sim | debug`. No tray flyout yet (the desktop owns the
  taskbar; what it needs is in wlanapi.dll and `HKLM\SOFTWARE\Portals\Wlan\Status`).
- **Tests**: `tests/net/wifi/run.sh` (in `test.sh`'s extra tests): published vectors (IEEE
  802.11 Annex J incl. the SAE vector, RFCs 3610 / 3394 / 4493), cross-checks against Python's
  `cryptography` and wpa_supplicant's `wpa_passphrase`, fuzzing of every parser and of the
  station in every state under AddressSanitizer, the station against simulated access points
  (open / WPA2 / WPA3 + PMF, wrong passphrase, DHCP, ping, a TCP transfer on a lossy,
  reordering, replaying radio, group rekey, deauth -> reconnect, roaming, block ack), the
  Intel driver on a register-level model of three cards, and two QEMU boots with the virtual
  adapter (`wifi` commands, a mingw program on wlanapi.dll, reconnection after reboot).

### portals.dll: the Win32 API in user mode

Every process gets `portals.dll` (built from `src/user/`, embedded in the kernel)
mapped at `0x7FF000000000`. It is the Portals version of ntdll + kernel32 + msvcrt:

- `ntdll.c`: process and thread start-up (`ldr_start` hands the program to the DLL
  loader `ldr.c`, then calls its entry point), the process heap, the line-buffered
  console, and **x64 structured exception handling**:
  `RtlLookupFunctionEntry`, `RtlVirtualUnwind` (the `.pdata`/`.xdata` unwind codes,
  epilogue detection), `RtlUnwindEx`, `RaiseException`, `RtlCaptureContext` /
  `RtlRestoreContext`, vectored handlers, the unhandled-exception filter and
  `__C_specific_handler`, `NtContinue`/`NtRaiseException`. A CPU exception enters
  `KiUserExceptionDispatcher` (`sys.S`) with the Windows stack layout (CONTEXT,
  EXCEPTION_RECORD, machine frame); its own unwind info (`UWOP_PUSH_MACHFRAME`) leads
  the unwinder back into the faulting function, with no special case. GCC's C++
  exceptions (libgcc's SEH unwinder) and mingw's `__try1`/`__except1` work on these.
- `ldr.c`, `ntapi.c`, `k32x.c`, `ucrt.c`: real DLLs and the NT API (milestone 4, below).
- `kernel32.c`: about 200 functions - threads (`CreateThread`, `ExitThread`,
  `SuspendThread`/`ResumeThread`, priorities), processes (`CreateProcess`,
  `GetExitCodeProcess`), waits, events, mutexes, semaphores; critical sections, SRW
  locks, condition variables, `InitOnceExecuteOnce`, `WaitOnAddress` (all in user mode
  on the kernel futex); TLS (`TlsAlloc`... and the static TLS directory); memory;
  environment (inherited by child processes); console; time.
- `msvcrt.c`, `ucrt.c`, `ucrt2.c`, `crtfile.c`: the C runtime, thread-aware (`errno` and
  `strtok` per thread, real `_lock`/`_unlock`, `_beginthreadex`), with `_spawn`, `system`,
  `_popen`, `_pipe`, redirectable standard streams.
- `kio.c`, `proc.c`, `ntfile.c`, `pool.c`, `conin.c`: pipes, overlapped I/O, completion
  ports, jobs, CreateProcess, the file and section half of the NT API, the thread pool,
  timer queues, fibers, console input (lines, single keys, Ctrl+C handlers).
- `vcruntime.c`: our own vcruntime140.dll: C++ exceptions of Microsoft's compiler (both table
  formats, `__CxxFrameHandler3` and `4`), `dynamic_cast`. A program that brings Microsoft's
  DLL uses that one. There is no msvcp140.dll (the C++ library): programs need to bring it.
- `sys.S`: the system call stubs (`mov r10, rcx; mov eax, NR; syscall`).

A program that faults (invalid instruction, NULL pointer, writing to its own code,
touching kernel memory, a privileged instruction, stack overflow...) gets the exception
first; if nothing handles it, only that process ends, with the matching Windows status
code. The kernel keeps running.

### Real DLLs and the NT API (milestone 4)

- **The loader** (`src/user/ldr.c`, user mode like ntdll's `Ldr*`): DLL files are mapped
  by the kernel (`SYS_MAP_IMAGE`: the file is read through the VFS - or the RAM disk -
  and mapped like a program: preferred base or relocated, page rights per section).
  Then the loader resolves imports recursively, forwarded exports (`DLL.Name`,
  `DLL.#7`, also to built-ins), API-set names (`api-ms-win-crt-*` -> ucrtbase,
  `api-ms-win-core-*` -> kernel32, ...), gives DLLs with a TLS directory a TLS index
  (static TLS for DLLs loaded at start; for `LoadLibrary`'d ones a block in every
  running thread), runs TLS callbacks and `DllMain` (`PROCESS_ATTACH`/`DETACH`,
  `THREAD_ATTACH`/`DETACH`, `DisableThreadLibraryCalls`) under a recursive loader
  lock, with reference counts (`LoadLibrary`/`FreeLibrary`, dependencies, forwarder
  targets). `RtlLookupFunctionEntry` knows every mapped image, so exceptions unwind
  through DLL code (C++ exceptions thrown in a DLL are caught in the EXE).
- **Search order** for a name without a path: built-in DLLs first, then the program's
  folder, the current directory, `C:\PORTALS\SYSTEM`, `PATH` (and `SetDllDirectory`,
  `AddDllDirectory`, `LOAD_LIBRARY_SEARCH_*`). A built-in DLL name is only replaced by
  a file when that file is loaded by path.
- **The PEB loader lists**: every module - the program, the built-in DLLs, DLL files -
  has an `LDR_DATA_TABLE_ENTRY` (Windows 10/11 x64 layout) in `InLoadOrder`,
  `InMemoryOrder` and `InInitializationOrder` (program, `ntdll.dll`, `KERNEL32.DLL`
  first, like Windows). A built-in DLL gets a small PE image of its own with a real,
  sorted export directory (just below portals.dll, so the RVAs reach its functions):
  `GetModuleHandle("kernel32")` is a genuine `HMODULE` and code that parses export
  tables by hand works.
- **Win32/NT functions**: `LoadLibrary(Ex)A/W`, `GetProcAddress` (name and ordinal),
  `FreeLibrary`, `GetModuleHandle(Ex)A/W` (also `FROM_ADDRESS`), `GetModuleFileName`,
  `__delayLoadHelper2`, `ResolveDelayLoadedAPI`, `LdrLoadDll`, `LdrGetProcedureAddress`,
  `LdrFindEntryForAddress`...
- **NT API** (`ntapi.c`): `NtQueryInformationProcess/Thread`, `NtQuerySystemInformation`
  (basic, processor, performance, time of day...), `NtAllocate/Free/Protect/QueryVirtualMemory`,
  `NtClose`, `NtWaitForSingleObject/MultipleObjects`, `NtDelayExecution`, events,
  mutants, semaphores, `Rtl*` strings (`RtlInitUnicodeString`, code page conversions,
  compare/upcase/hash), heaps (`RtlAllocateHeap`...), `RtlGetVersion`,
  `RtlVerifyVersionInfo`, `VerSetConditionMask`, `RtlNtStatusToDosError`, SLists,
  time fields, `RtlCaptureStackBackTrace`, Rtl names of the synchronisation functions;
  `Nt*` also as `Zw*`. Portals reports **Windows 11 23H2 (10.0.22631)** everywhere
  (`RtlGetVersion`, `GetVersionEx`, `VerifyVersionInfo`/`IsWindows10OrGreater`, the PEB).
- **kernel32** (`k32x.c`): `GetSystemInfo`, `GlobalMemoryStatusEx`, time and time zones
  (below), `FormatMessageA/W` (system messages, inserts), `MultiByteToWideChar`/
  `WideCharToMultiByte` (UTF-8 with error checks, 1252, 437, 850, Latin-1), `GetCPInfo(Ex)`,
  `IsProcessorFeaturePresent` (CPUID), SLists, FLS with callbacks, locales
  (below), `ExpandEnvironmentStrings`,
  `OutputDebugString` (to the kernel log / serial port). The ANSI code page
  (`GetACP`) is UTF-8 (65001), like Windows 11 with the UTF-8 option, because the A
  file functions, the command line, the environment and the console are UTF-8
  (`PORTALS_ACP` in `user.h`).
- **Time zones, languages, keyboards** (`win32/nls`):
  - all time zones of the IANA database under Windows' names, with daylight saving, in the
    registry and the zone functions; the hardware clock can hold UTC or local time (dual boot); an SNTP client
    checks every reply and can be switched off in Settings;
  - 18 regions (en-US, en-GB, de-DE, fr-FR, es-ES, it-IT, pt-BR, nl-NL, pl-PL, sv-SE, tr-TR, ru-RU, uk-UA, ja-JP,
    ko-KR, zh-CN, ar-SA, he-IL) with dates, numbers, currency, sorting and case; normalisation; code pages
    1250-1258, 437, 850, 932, 936, 949, 950;
  - 28 keyboard layouts with AltGr and dead keys. Win+Space or Alt+Shift switches; the taskbar and the
    sign-in screen show the layout, Settings and the first start choose it. Japanese, Korean and Chinese have no
    input method: those layouts type Latin letters.
- **KUSER_SHARED_DATA** (`src/kuser.c`, mapping in `mm.c`): the read-only page every
  process sees at `0x7FFE0000`, Windows 10/11 x64 layout. The timer updates the tick count,
  interrupt time and system time on every tick (1 ms); it also has the time zone bias,
  version 10.0 build 22631, product type, processor features, number of CPUs and of physical
  pages, safe boot mode 0, the QPC frequency. User space starts above the identity map
  (>= 4 GB, more with `-m 6G`), so `0x7FFE0000` is free in every process: each one gets a
  shared page directory for 1..2 GB that is the kernel's plus one user page. `boot.c` reserves
  physical `0x7FFE0000` when it is free RAM so the kernel's identity view stays exact; with
  less RAM (or firmware data there, e.g. ACPI NVS with 2 GB+) another page is used and
  physical `0x7FFE0000` is never handed out.
- **The registry** (`src/cm.c`, system calls 0x1A00.. in `src/cm_abi.h`): a configuration
  manager in the kernel with hives in `C:\PORTALS\CONFIG` (`SYSTEM`, `SOFTWARE`, `DEFAULT`,
  `NTUSER` for the one user, `User`, profile `C:\Users\User`). Own hive format: header +
  CRC-32 + depth-first keys; saved atomically (`X.NEW` written and flushed, `X` -> `X.OLD`,
  `X.NEW` -> `X`, `X.OLD` deleted; loading takes the first good one of the three) by a lazy
  writer 1 s after a change, by `RegFlushKey` and at shutdown. Volatile keys
  (`REG_OPTION_VOLATILE`, `HKLM\HARDWARE`, `HKCU\Volatile Environment`) are never written.
  `\Registry\Machine`, `\Registry\User\<SID>`, and `\Registry\ClassesRoot`, the merged
  HKEY_CLASSES_ROOT (`HKCU\Software\Classes` over `HKLM\SOFTWARE\Classes`; new keys go to
  HKLM, so COM registration under `HKCR\CLSID\{...}\InprocServer32` works). Default content
  on the first start: `Windows NT\CurrentVersion` (ProductName "Portals", CurrentBuild 22631,
  DisplayVersion 23H2, CurrentMajorVersionNumber 10...), environment, time zone, code pages,
  fonts list, ProfileList, Shell Folders / User Shell Folders (the folders are created), a
  MachineGuid. Change notification (event or waiting thread). Shell: `reg query|add|delete|flush`.
  `ntdll` `Nt*Key` and `advapi32` (`src/user/advapi32.c`): `RegOpenKeyEx`, `RegCreateKeyEx`,
  `RegQueryValueEx`, `RegSetValueEx`, `RegGetValue`, `RegDeleteKey(Ex)`, `RegDeleteTree`,
  `RegDeleteValue`, `RegEnumKeyEx`, `RegEnumValue`, `RegQueryInfoKey`, `RegFlushKey`,
  `RegNotifyChangeKeyValue`, `RegOverridePredefKey`... (A and W; A = UTF-8), plus
  `CryptGenRandom` / `RtlGenRandom` (ChaCha20 seeded from RDSEED/RDRAND and TSC jitter),
  `IsTextUnicode`. Tokens, SIDs, ACLs and services: "Users, security and services" below. The default environment of a process
  now has `USERPROFILE`, `APPDATA`, `LOCALAPPDATA`, `SystemRoot`, `ProgramFiles`... too.
- **Resources** (`src/user/rsrc.c`, `src/user/version.c`, `win32/gui/user/`): `FindResource(Ex)`,
  `LoadResource`, `LockResource`, `SizeofResource`, `EnumResource*`, `LoadString`; version.dll
  (`GetFileVersionInfo(Size)`, `VerQueryValue`); icons, cursors and bitmaps (`LoadIcon`,
  `LoadCursor`, `LoadBitmap`, `LoadImage` from resources or `.ico`/`.cur`/`.bmp` files), menus
  (menu bars, popup menus, `TrackPopupMenu`, `LoadMenu`, accelerators) and dialog boxes from
  templates (`DialogBoxParam`, `CreateDialogParam`, `EndDialog`, `DefDlgProc`...): see
  `win32/gui/README.md`. Other user-mode files can add functions to a built-in DLL with
  `USER_DLL` under the same name (`msvcrt.c` `dll_tables` merges the tables).
- **C runtime** (`ucrt.c`, for msvcrt.dll and ucrtbase.dll): what programs built for
  the Universal CRT use - the `__stdio_common_*` printf/scanf entry points (also wide),
  onexit tables, `_crt_atexit`, `__dllonexit` for DLLs, `strtod` (x87 extended precision),
  the `strtol` family with overflow, wide strings, `*_s` functions, time
  (`gmtime`/`localtime`/`mktime`/`strftime`, UTC), a libm on the x87 unit, `setjmp`/
  `longjmp`, introsort `qsort`.

### 32-bit programs (`src/wow.c`, `src/user/i386.c`, `win32/gui/user/wow.c`, `tools/wow64.sh`)

Most setup programs on the internet are 32-bit (i386), also those that install 64-bit programs: NSIS with its usual
stubs, everything made with Inno Setup. They run as on 64-bit Windows ("WoW64"): a process of its own kind beside the
64-bit ones.

**The user-mode half is the same source compiled a second time**, not a layer of stubs. `tools/wow64.sh` compiles
`src/user` and `win32/*/user` with `i686-w64-mingw32-gcc` into one file, `C:\PORTALS\SYSWOW64\portals32.dll` (3 MB), which
contains the 32-bit form of every built-in DLL. The alternative, 32-bit DLLs that translate each call and hand it to the
64-bit ones, was rejected: there are 6000 exports, hundreds of structures with pointers in them, COM objects whose
tables the program calls directly, window procedures, hooks and other callbacks in both directions; each would need a
translation written by hand and kept in step. Compiled twice, a function added to `kernel32.c` is there for both kinds
of programs, and pointers, structures, vtables and callbacks are right by themselves. The price is a file of 3 MB, read
only when a 32-bit program starts, and some care in the sources: the rules are at the top of `src/user/user.h`
(`uptr`, `KA()`/`U()` around what goes to the kernel, `STDCALL`, `ON64(a, b)`, `PAD64`).
`tests/wow64/abi.py` compares the result with mingw-w64's import libraries and headers: the number of argument bytes
each function removes from the stack, and the layout of the structures.

**The kernel has one interface.** The 32-bit library makes the same system calls with the same numbers, 64-bit
arguments and structures as the 64-bit one; it widens them itself. Only the window messages and drawing calls get
their structures converted, by a table in `win32/gui/user/wow.c`.

| Part | How |
| --- | --- |
| Addresses | The kernel works at its physical addresses, below 4 GB, where a 32-bit program's memory must be. So such a process has two page tables: in the program's view the low 4 GB are its own, in the kernel's view the same pages are at `WOW_BASE` (0x100000000000) + address. To the kernel they are ordinary user addresses, above `user_min`; every check of a pointer is the one for 64-bit programs |
| Entry | CR3 changes on the way in and out. The code for that (`.entry` in `arch.S`), GDT, IDT, TSS and the kernel stacks are reached through the upper half, which both views have (for ring 0 only). NMI and machine check look at CR3 and GS themselves, because they can arrive in between |
| System calls | `INT 0x2E`: `eax` = number, `edx` = address of six 64-bit arguments, result in `edx:eax`; back with `IRETQ`. SYSENTER and SYSCALL are not used from 32-bit code (they differ between Intel and AMD, and SYSRET has a history); both end as "invalid instruction" or "general protection". `SYSRETQ` is never used for a 32-bit process |
| Segments | 0x1B 32-bit code, 0x23 data, 0x43 `fs` = the TEB. Thread contexts from programs never set segments, IOPL, NT, VM or reserved MXCSR bits. 64-bit code in a 32-bit process (a far jump to 0x2B) may run, as in Windows, and has the same rights; if it faults, the process ends |
| Exceptions | the i386 `CONTEXT`, the chain at `fs:[0]` (`_except_handler3`/`4`, `RtlUnwind`, nested exceptions), vectored handlers, C++ of Microsoft (`__CxxFrameHandler3` with the i386 tables) and GCC |
| Memory | 2 GB (0x10000 .. 0x7FFF0000), also for programs that say they can use 4 GB; ASLR for images that allow it |
| Files | `C:\Windows\System32` is `SYSWOW64` for a 32-bit program, `C:\Windows\Sysnative` the real one; `Wow64DisableWow64FsRedirection` switches it off per thread. In the kernel (`wow_redirect`), before the access check |
| Registry | `HKLM\Software` and the COM classes in `HKLM\Software\Classes` are under `WOW6432Node`, except the shared keys Microsoft lists; `KEY_WOW64_32KEY` and `KEY_WOW64_64KEY` choose (`src/cm.c`) |
| Environment | `ProgramFiles` = `C:\Program Files (x86)`, `ProgramW6432`, `PROCESSOR_ARCHITECTURE=x86`, `PROCESSOR_ARCHITEW6432=AMD64`, translated when one kind of program starts the other |
| Elevation | as for 64-bit programs by the manifest; and Windows' installer detection: a 32-bit program without a requested level whose name has "setup", "install" or "update" in it asks for an administrator |
| Also | Task Manager says "(32 bit)", Settings > Apps lists the entries under `WOW6432Node`, `.msi` packages install 32-bit components into the 32-bit places, `regsvr32` passes a DLL of the other kind on to the other `regsvr32` |

In 32-bit form there are all built-in DLLs (`portals32.dll`), `dwrite.dll`, `d2d1.dll`, `windowscodecs.dll`, `msi.dll`,
`msiexec.exe` and `regsvr32.exe`. **Not there**: `opengl32`, `glu32`, `d3d9`, `d3d11`, `dxgi`; 16-bit programs; 32-bit
drivers. A 32-bit program cannot load a 64-bit DLL or the other way round (error 193), also not as an in-process COM object;
`DebugActiveProcess` and reading another process of the other kind with `NtWow64*` do not exist. Without the
i386 compilers `build.sh` leaves all this out, and 32-bit programs are "not a valid application" (error 193).

`tests/wow64/run.sh` (also in `test.sh`; `WOW64_TESTS=0` leaves it out): the ABI comparison, the test programs and GUI
tests of 64-bit Windows built for i386, `wowtest` (redirection, registry, environment, processes of both kinds),
`evil` (32 ways to misuse segments, flags, stacks and entries), NSIS installers in three kinds, one of them through its
windows and Settings, and on demand 7-Zip, Inno Setup, Notepad++, ripgrep and jq in 32-bit builds.

### Direct2D, DirectWrite and WIC (`win32/d2d1`, `win32/dwrite`, `win32/wincodec`)

Three DLLs of our own in `C:\PORTALS\SYSTEM`, drawn by the CPU onto 32-bit pictures; no graphics card is needed
or used. Details and the full lists: the README of each folder.

What works:

- **Direct2D** (`d2d1.dll`, about 350 KB): the 1.0 interfaces and the device context of 1.1. Targets: a window, a DC,
  a WIC bitmap, a DXGI surface, a swap chain's back buffer (`IDXGIFactory2::CreateSwapChainForHwnd`). Solid, linear,
  radial and bitmap brushes; lines, rectangles, rounded rectangles, ellipses, paths, transformed, grouped and combined
  geometries, filled or stroked (caps, joins, dashes), antialiased; clips; layers with opacity and a geometry as mask;
  bitmaps; text; bounds, hit tests, areas, triangles.
- **DirectWrite** (`dwrite.dll`): besides fonts, outlines and glyph pictures now text formats and layouts (wrapping,
  alignment, trimming, ranges of font, size, weight, underline, strikethrough and effects, inline objects, metrics, hit
  testing, right-to-left text, other fonts for missing characters) and the text analyzer (scripts, levels, line breaks,
  glyphs), on the same shaper as Uniscribe and GDI.
- **WIC** (`windowscodecs.dll`): reads PNG, JPEG (baseline) and BMP, converts formats, scales, clips, turns, keeps
  bitmaps in memory, writes PNG. `CoCreateInstance` finds it.

What does not: Direct2D effects, command lists, colour profiles and printing; ClearType (text is antialiased in grey);
cubic scaling (it is linear); vertical text; Indic and Khmer shaping; colour, variable and CFF fonts; GIF, TIFF and ICO
pictures, metadata, writing JPEG. GDI+ is still not implemented.

`tests/d2d/run.sh` checks all this (`D2D_TESTS=0 ./test.sh` leaves it out, as `D3D_TESTS=0` does for Direct3D).

### Users, security and services

Every process runs as someone, and what it opens is checked (`src/se.c`, `src/secutil.c`).

- **Accounts.** The local account database is the registry hive `HKLM\SAM` (file
  `C:\PORTALS\CONFIG\SAM`, readable by SYSTEM only): `SAM\Users\<name>` = RID, flags
  (administrator, disabled) and the password as PBKDF2-HMAC-SHA256 (16 bytes of salt, 20000
  rounds; SHA-256 of our own in `secutil.c`). The first start makes the administrator `User`
  (`S-1-5-21-3623811015-3361044348-30300820-1001`, no password). `NetUserAdd` / `NetUserEnum` /
  `NetUserDel` / `NetUserSetInfo` (netapi32), `LogonUserW`, shell `users`.
- **Tokens.** A process has a primary access token (user SID, groups with attributes,
  privileges, integrity level Medium/High/System, elevation type); a thread may impersonate
  (`ImpersonateLoggedOnUser`, `ImpersonateSelf`, `SetThreadToken`, `RevertToSelf`). A child gets
  a copy of its creator's token; `CreateProcessAsUserW` starts one with another token.
  `OpenProcessToken`, `OpenThreadToken`, `GetTokenInformation` (user, groups, privileges, owner,
  default DACL, type, statistics, elevation, elevation type, linked token, integrity level...),
  `AdjustTokenPrivileges` (`ERROR_NOT_ALL_ASSIGNED`), `CheckTokenMembership`, `IsUserAnAdmin`,
  `PrivilegeCheck`, `AccessCheck`.
- **UAC.** An administrator's logon has two tokens: the full one (High, Administrators enabled,
  all privileges) and the filtered one (Medium, Administrators deny-only, a few privileges).
  The text shell is an elevated console (the kernel starts `STARTUP.TXT` and typed commands with
  the full token: `whoami` shows it); programs started from the desktop get the filtered token
  (`EnableLUA` in `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System`).
  `CreateProcess` of a program whose manifest says `requestedExecutionLevel
  level="requireAdministrator"` fails with `ERROR_ELEVATION_REQUIRED` for a token that is not
  elevated; `ShellExecute(Ex)` (and the `runas` verb) asks: **the consent prompt is the
  kernel's own**, drawn by win32k (`win32/gui/kernel/wm.c` `wm_consent_prompt`) on a secure
  desktop - a dimmed snapshot of the screen and the dialog, nothing else; while it is up no
  program gets input or can draw. Administrators answer Yes or No (Enter on a fresh prompt is
  No); standard users must type an administrator's name and password, which only the kernel
  sees. Every decision is in the kernel log and the event log. Without a desktop the question
  is asked on the text console. Shell: `runas [/user:NAME] [/limited|/elevated|/system|/service]
  <program>`.
- **Security descriptors** (`secutil.c`, shared by the kernel, portals.dll and host tests): SIDs,
  ACLs with allow / deny ACEs and inheritance flags (OI, CI, NP, IO), self-relative descriptors,
  SDDL in both directions, the access check with a generic mapping per object type, deny-only
  groups, owner rights, `MAXIMUM_ALLOWED`, mandatory integrity labels (no write up; processes
  also no read up), Windows' creation-time inheritance. advapi32: `InitializeSecurityDescriptor`,
  `InitializeAcl`, `AddAccessAllowedAce(Ex)`, `AddAccessDeniedAce(Ex)`, `SetEntriesInAcl`,
  `MakeSelfRelativeSD`, `ConvertStringSecurityDescriptorToSecurityDescriptor`,
  `ConvertSecurityDescriptorToStringSecurityDescriptor`, `ConvertSidToStringSid`,
  `ConvertStringSidToSid`, `LookupAccountSid/Name`, `Get/SetFileSecurity`, `Get/SetSecurityInfo`,
  `Get/SetNamedSecurityInfo`, `Get/SetKernelObjectSecurity`, `RegGet/SetKeySecurity`.
- **What is checked** (`ERROR_ACCESS_DENIED`): **processes and threads** (`OpenProcess`,
  `OpenThread`; each handle carries the access it was granted: `TerminateProcess` needs
  `PROCESS_TERMINATE`, waiting needs `SYNCHRONIZE`, `SetEvent` needs `EVENT_MODIFY_STATE`;
  `SeDebugPrivilege` opens any process); **named events, mutexes, semaphores** (now a real
  kernel name table: `CreateEvent` with a name and `lpSecurityAttributes`, `OpenEvent`,
  `OpenMutex`, `OpenSemaphore`); **registry keys** (a descriptor per key, saved in the hive,
  hive format 2; keys without one inherit from their parents: HKLM is read-only for users, a
  user's hive belongs to that user, `HKLM\SAM` to SYSTEM; rights are checked per operation
  against what the handle was opened for); **files** (`CreateFile`, delete, rename, copy,
  `CreateDirectory`): NTFS volumes use the file's descriptor from `$Secure` (`fs/ntfs.c`); FAT,
  exFAT and the RAM disk have none, so "Everyone: full control" applies unless a descriptor was
  set for the path or a folder above it with `SetFileSecurity` / `SetNamedSecurityInfo` (kept
  in `HKLM\SYSTEM\CurrentControlSet\Control\Portals\FileSecurity`, inherited like on NTFS; also
  the way to change a file's ACL on NTFS, whose `$Secure` we do not write). On the system
  volume a built-in policy stands in for the ACLs FAT cannot hold: `C:\PORTALS` and `C:\EFI`
  (the kernel, programs, DLLs) are read-only for users - a service program that runs as SYSTEM
  cannot be replaced by a standard user -, the hive folder `C:\PORTALS\CONFIG` is for
  administrators, `C:\Users\User` for that user. Kernel threads (the shell) are trusted.
- **Services.** `services.exe` (`win32/services/apps/services.c`, started by the kernel at boot
  as SYSTEM) is the service control manager: database in
  `HKLM\SYSTEM\CurrentControlSet\Services` (Type, Start auto/demand/disabled, ImagePath,
  ObjectName LocalSystem or `NT AUTHORITY\LocalService`, DependOnService, FailureActions),
  own-process services, auto-start at boot in dependency order, restart after a failure,
  access checks by impersonating the caller (everyone may ask; administrators create, start,
  stop, delete). advapi32 (`src/user/svcapi.c`): `OpenSCManager`, `CreateService`,
  `OpenService`, `StartService`, `ControlService` (stop, pause, continue, interrogate),
  `QueryServiceStatus(Ex)`, `DeleteService`, `ChangeServiceConfig(2)`,
  `QueryServiceConfig(2)`, `EnumServicesStatus(Ex)`; in the service:
  `StartServiceCtrlDispatcher`, `RegisterServiceCtrlHandler(Ex)`, `SetServiceStatus`.
  `sc.exe` (`sc query|qc|start|stop|pause|continue|create|config|failure|qfailure|delete`) works
  from the shell like on Windows.
- **Message ports** (`src/lpc.c`, system calls in `src/se_abi.h`): named ports with requests
  and replies between processes, the client's identity for the server (impersonation), a
  notice when a client goes away. The service control manager and out-of-process COM
  (`win32/ole32/README.md`) are built on them; programs of ours reach them through
  `PortalsLpc*` in advapi32.
- **Event log**: `RegisterEventSource` / `ReportEvent` append a line to
  `C:\PORTALS\LOGS\events.log` (written by the kernel; readable by users, writable by
  administrators); shell `eventlog [N | clear]`.
- **Tests**: `tests/security/run.sh` (in `test.sh`'s extra tests): host unit tests of
  `secutil.c` (SIDs, SDDL, ACLs, the access check, inheritance, SHA-256/PBKDF2 vectors), a disk
  booted twice (`sectest`: tokens, accounts, a standard user denied a protected file / key /
  event / process and let in after the ACL change, impersonation; `svctest` + `svcdemo`:
  services with a dependency, controls, failure restart, `sc`; boot 2: auto-start order,
  LocalService, accounts and ACLs survived), out-of-process COM (`comlocal` + `comlsrv`), and
  the consent prompt on the desktop answered with the PS/2 mouse and keyboard (`uac-test.py`,
  screenshots).

#### Logon, sessions and profiles (`win32/logon`, `src/se.c`)

- **winlogon is the kernel's.** `win32/logon/kernel/logon.c` is a kernel thread and a state machine
  drawn by win32k on the **secure desktop** (`wm.c` `wm_secure_enter`): while a logon screen (or
  the consent prompt) is up it is the only thing composed, it gets every key and mouse event,
  and programs can neither read the screen (`GetDC(NULL)` / `GetPixel` / `BitBlt` from the screen
  fail) nor draw on it, nor insert input (`SendInput` returns 0; events a program queued earlier
  carry `KMOD_INJECTED` and are dropped; Ctrl+Alt+Del and Win+L are taken from real devices
  only), nor use the clipboard, nor see keys (`GetAsyncKeyState` is cleared). Passwords are typed
  into the kernel and checked there against `HKLM\SAM` (PBKDF2-HMAC-SHA256); they never reach a
  program or the log.
- **Screens** (Windows 11 layout, the fall theme): *lock* (wallpaper, clock, date; a key or click
  goes on), *sign-in* (blurred wallpaper, the user's picture and name, password box with masked
  input and a "show" eye, Caps Lock hint, the other accounts as tiles bottom left, the power
  button with Shut down / Restart bottom right; an account without a password has a "Sign in"
  button: one click), *first boot without accounts* ("create your account": the first one is the
  administrator; only with `C:\PORTALS\OOBE.TXT` or after `users reset`), *Ctrl+Alt+Del* (Lock,
  Switch user, Sign out, Change a password, Task Manager, power), "Welcome" / "Signing out".
  **Win+L** and `LockWorkStation` lock; `ExitWindowsEx(EWX_LOGOFF)` signs out.
- **A wrong password costs time**: the next attempt for that account waits 1 s, then 2, 4, 8, 16
  and 30 s (`se.c` `pw_verify`; one table for the logon screen, the console, `LogonUser`, `runas`
  and the credential prompt, so a program cannot guess faster than a person); the screen counts
  the seconds down and takes no attempt before. Every failure is in the event log.
- **A logon** makes a logon session and its tokens (an administrator: the filtered Medium token
  and the linked full one), loads the profile and starts the shell program of
  `Winlogon\Shell` (default `explorer.exe`) with the user's token. **One interactive session at
  a time**: signing out - or signing in as someone else from the lock screen ("Switch user") -
  ends every process of the session and writes the hives.
- **Automatic logon**: `HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon`
  `AutoAdminLogon = "1"` + `DefaultUserName` (+ `DefaultPassword`), or a machine whose only
  account has no password. The built-in first account `User` is set up like that, which is why
  the test images and a fresh install go straight to the desktop as before.
- **Profiles**: `C:\Users\<name>` is made at the first logon (Desktop, Documents, Downloads,
  Pictures, Music, Videos, AppData\Roaming, AppData\Local, AppData\Local\Temp; owner = the user,
  DACL user + SYSTEM + administrators); `HKEY_CURRENT_USER` is the hive file `NTUSER.DAT` in it
  (copied from `C:\Users\Default\NTUSER.DAT`), mounted as `HKEY_USERS\<SID>` at logon and
  written at sign-out and shutdown. Each process gets its user's `USERPROFILE`, `APPDATA`,
  `LOCALAPPDATA`, `TEMP`/`TMP`, `USERNAME`, `USERDOMAIN`, `HOMEDRIVE`/`HOMEPATH`;
  `SHGetKnownFolderPath` / `SHGetFolderPathW` / `GetUserProfileDirectory` follow the token.
  `C:\Users\Public` and `C:\ProgramData` are for everyone. On FAT / exFAT / the RAM disk the
  folder descriptors live in the registry (`...\Control\Portals\FileSecurity`), as before.
- **The text console** stays what the tests need: an elevated administrator's console on the
  screen and the serial port that runs `STARTUP.TXT`. `secure_console on` (value
  `Winlogon\SecureConsole`) puts it behind the accounts once any account has a password:
  `login:` / `password:` (not echoed), administrators only, the same growing delay, the
  programs it starts get that administrator's full token, `logout` or 15 idle minutes close it.
  While the desktop is shown the console takes no commands at all.

#### What else is checked now

- **Files**: listing a folder needs `FILE_LIST_DIRECTORY`, `GetFileAttributes` / `FindFirstFile`
  of one name `FILE_READ_ATTRIBUTES` (or list access to the parent), every path the traverse
  right on the folders above unless the token has `SeChangeNotifyPrivilege`; deleting needs
  `DELETE` or `FILE_DELETE_CHILD` on the folder; **running a program or loading a DLL needs
  `FILE_EXECUTE`** (image mapping, `fs/win32/section.c`).
- **Sections**: named file mappings have descriptors (`CreateFileMapping` with
  `lpSecurityAttributes`, `OpenFileMapping` checked per access; `Global\` names need
  `SeCreateGlobalPrivilege`); mapping a file needs the matching file access.
- **`lpSecurityAttributes`** is honoured by `CreateFile`, `CreateDirectory`, `RegCreateKeyEx`,
  `CreateFileMapping`, `CreateProcess` (the process's DACL), named events / mutexes /
  semaphores, and ports (`PortalsLpcCreateEx` takes SDDL). Threads use their process's
  descriptor; there are no named pipes yet.
- **Port names** (`src/lpc.c`): `\PORTALS\...`, `\RPC Control\...`, `\BaseNamedObjects\...` can
  be created by SYSTEM or an elevated administrator only; a name listed in
  `HKLM\SYSTEM\CurrentControlSet\Control\Portals\PortOwners` (name = SID) only by that account
  or SYSTEM - the service control manager reserves `\RPC Control\<service>` for the account of
  every service it registers. All other ports (COM class and apartment ports) are **per user**:
  a client finds the machine-wide port or its own user's, never another user's, and may name
  the SID the server must run as. Refusals are audited.
- **COM** (`win32/ole32/user/remote.c`): the access permission is the port's descriptor and is
  checked again per call; default = the same user + SYSTEM + administrators; a class's AppID
  `AccessPermission` / `LaunchPermission` (SDDL) and `CoInitializeSecurity` change it;
  `CoImpersonateClient`, `CoQueryClientBlanket`.
- **Privileges**: shutdown / restart (`ExitWindowsEx`, `InitiateSystemShutdown`,
  `NtShutdownSystem`: `SeShutdownPrivilege` enabled), the clock (`SetSystemTime`:
  `SeSystemtimePrivilege`), drivers (`NtLoadDriver`: `SeLoadDriverPrivilege`), other users'
  processes (`SeDebugPrivilege`), real-time priority, symbolic links, `Global\` objects.
- **UIPI** (`win32/gui/kernel/uipi.c`): a process cannot `PostMessage` / `SendMessage` to a
  window of a higher integrity level (except a short list of harmless notifications and what
  the window opted into with `ChangeWindowMessageFilter(Ex)`), read or change its text, move,
  show or destroy it, hook its threads, or `SendInput` while it has the focus.
- **Clipboard**: for the programs of the interactive logon session (and the same user's
  programs under another logon); other users' programs and services are refused; emptied when
  the session changes; closed while a secure desktop is up.
- **Auditing** (`C:\PORTALS\LOGS\events.log`, `eventlog`): logons, failed logons (screen,
  console, `LogonUser`, unlock), lock / unlock, sign-out, password changes, refused shutdowns
  and clock changes, refused port names, refused elevation, what programs tried against the
  secure desktop.
- **Tests**: `tests/security/run.sh` part 5 = `tests/logon/run.sh` (`SEC_ONLY=logon`):
  `logontest.exe` as the elevated shell and as the standard users alice and bob (two boots),
  then the screens over the PS/2 keyboard and mouse on a disk booted three times
  (`logon-test.py`; screenshots `logon-*.png`).

Not there yet, frankly:

- **NTFS ACL changes go to the registry overlay**, not to `$Secure` (we do not write it): another
  system that mounts the volume does not see them, and the overlay is keyed by path (a renamed
  folder is followed, a volume mounted under another letter is not).
- **FAT has no ACLs**: the descriptors of `C:\Users\...` on the EFI system partition are our
  registry's. Anyone who boots another system reads everything; there is no disk encryption,
  and the SAM hashes (PBKDF2, 20000 rounds) can be attacked offline.
- The text console is open unless `secure_console` is on; `STARTUP.TXT` always runs elevated
  before anyone signs in (it is writable by administrators only - on our system).
- One interactive session: no fast user switching, no remote sessions; "Switch user" signs
  the other user out. No password policy, expiry or account lockout beyond the delay; no
  picture passwords / PINs; the on-screen clock is UTC.
- UIPI is by integrity level only: windows of the *same* level in another logon (a `runas`
  program of another user on the desktop) are not isolated from each other, and a window's
  pixels can be read through its own DC by other programs of the session. No separate window
  stations or desktops as objects (`CreateDesktop`), no `WH_*` hooks at all.
- No SACL auditing (object access), restricted tokens / AppContainers, service SIDs or
  service accounts beyond LocalSystem / LocalService, svchost. COM launch permission is the
  class's policy checked in the client (the server runs as the caller), not a boundary;
  an elevated administrator can still create any unreserved well-known port name.
- Privileges beyond those listed are held but not consulted (`SeBackup` / `SeRestore` /
  `SeTakeOwnership` / `SeSecurity` / `SeImpersonate` are).

### Files

Programs open files on the disks: `fs/vfs.h` (drive letters, Windows paths) over FAT12/16/32
and exFAT (read-write) and NTFS (read-write within the `ntfs_write` setting, below); the boot
partition is `C:`, other volumes `D:`, `E:`...

- **exFAT** (`fs/exfat.c`, USB sticks and SD cards): boot region checksum, allocation bitmap,
  up-case table, entry sets (File/Stream/Name entries with their checksum and name hash),
  contiguous files without a FAT chain (NoFatChain; a file that cannot grow in place becomes a
  chain), create/delete/rename/truncate/grow, valid data length, times with 10 ms and the UTC
  offset field. Same write order as FAT (bitmap, chain links, data, entry sets; a set never
  straddles a 4 KB block), VolumeDirty set while changes are unwritten.
- **NTFS writing** (`fs/ntfs.c`; shell `ntfs_write [off|safe|full]`, default `safe`; put it in
  `STARTUP.TXT` to choose at boot). **Crash safety** (`fs/ntfs_journal.c`): every operation is
  atomic. Metadata changes are kept in memory, gathered into a commit, written to a journal of our
  own (checksummed physical redo blocks) and only then in place; at the next mount an interrupted
  commit is finished and the volume is clean and read-write again. File data is on the disk before
  the commit that makes it visible; overwriting in place is not atomic (as in Windows); freed
  clusters are not reused before the freeing is committed. **We do not write real `$LogFile`
  records**: Windows would replay them, and without a Windows to test against a mistake would damage
  good volumes. Instead `$LogFile` is emptied (all 0xFF: the state after formatting, and what ntfs-3g
  leaves) and our journal lies in its body, never where Windows looks for restart pages, and only
  while the volume's dirty flag (`$Volume`, `$MFTMirr`) is set: if Windows meets the volume first it
  starts a new log and runs chkdsk, and our journal is void. After each sync the flag is clear and
  the log empty again. Recovery writes nothing if the volume changed since (restart pages, the
  `$Volume` record, or any sector that is neither the old nor the new one): read-only then. A volume
  stays read-only (the `ntfs_write` command says why) if it is dirty and not by us, hibernated
  (`hiberfil.sys` "hibr", fast startup), its `$LogFile` is not clean (a log written by Windows is
  never replayed) or under about 150 KB, `$MFTMirr` differs, or `$MFT` has an attribute list. Limit: an
  operation that changes more metadata than the journal holds (a 2 MB log: about 1.7 MB) is refused. `safe`: file data in place and
  resized (runs from `$Bitmap`, initialized size, resident and resident -> non-resident),
  times/attributes, new MFT records (`$MFT` bitmap, `$MFT` grows), create/delete/rename in
  folders whose index is only an `$INDEX_ROOT`. `full`: also the `$INDEX_ALLOCATION` B-tree
  (leaf splits, root promotion; deletion with predecessor/successor, sibling rotation and
  merge, and an index rebuild as the last resort). Refused per file: compressed, encrypted,
  sparse, reparse points, `$ATTRIBUTE_LIST`, system files, hard links (rename).
- **Folder change notices** (`fs/win32/files_sys.c`, fed by VFS hooks on create/delete/
  rename/write/attributes/times): `ReadDirectoryChangesW` (synchronous, or with an
  `OVERLAPPED` + event: the kernel fills the buffer and the `OVERLAPPED`, then sets the
  event; subtree; `CancelIo`), `GetOverlappedResult(Ex)`, `FindFirstChangeNotification`/
  `FindNextChangeNotification`/`FindCloseChangeNotification` (waitable handles).
- **Memory-mapped files** (`fs/win32/section.c`, hooks in `src/mm.c`): `CreateFileMapping`
  (file-backed, and pagefile-backed shared memory with names), `OpenFileMapping`,
  `MapViewOfFile(Ex)`, `UnmapViewOfFile`, `FlushViewOfFile`. Pages come in on demand from the
  file through the block cache; every view of a file (in any process) maps the same physical
  pages; `FILE_MAP_COPY` is copy-on-write; dirty pages (page-table dirty bits) go back to the
  file on flush, unmap, the last close and before a `ReadFile` of that file, and `WriteFile`
  updates pages already mapped. `SEC_IMAGE` is left to the loader.
- **Tests** (`tests/storage/`): `run-host.sh` (FAT, exFAT and NTFS on the build machine:
  fsck.fat / fsck.exfat / ntfsfix, the independent `ntfscheck.py`, FUSE read-back, random
  operations against a shadow model, power-cut replays for FAT, exFAT and NTFS - every write, torn
  and reordered writes, a second cut during the recovery -, NTFS volumes that must stay read-only); `run-qemu.sh` (the disk drivers, then `run-win32.sh`: Windows programs
  using change notices, mapped files and shared memory, writing exFAT `D:` and NTFS `E:`).

- **Win32 API** (`src/user/files.c`): `CreateFileW/A` (dispositions, share modes,
  `FILE_FLAG_DELETE_ON_CLOSE`, directories with `FILE_FLAG_BACKUP_SEMANTICS`), `ReadFile`/
  `WriteFile` (an `OVERLAPPED` offset is honoured, synchronously), `SetFilePointer(Ex)`,
  `GetFileSize(Ex)`, `SetEndOfFile`, `FlushFileBuffers`, attributes, times,
  `GetFileInformationByHandle`, `FindFirstFile`/`FindNextFile`, `CreateDirectory`,
  `RemoveDirectory`, `DeleteFile`, `MoveFile(Ex)`, `CopyFile`, `GetFullPathName`,
  `Get/SetCurrentDirectory`, `GetLogicalDrives`, `GetDriveType`, `GetVolumeInformation`,
  `GetDiskFreeSpaceEx`, `GetTempPath` (`C:\TEMP`, made on first use), `GetTempFileName`.
- **C runtime** (`src/user/crtfile.c`): `fopen`/`fread`/`fwrite`/`fseek`/`ftell`/`ungetc`/
  `fprintf` streams with text mode (`\r\n`), `_open`/`_read`/`_write`/`_lseek`/`_close`,
  `_stat`/`_fstat` (all widths), `_findfirst`/`_findnext`, `remove`, `rename`, `_mkdir`,
  `_chdir`, `_getcwd`, `tmpfile`...
- **Kernel** (`fs/win32/files_sys.c`, system calls 0x1900-0x19FF, `fs/win32/files_abi.h`):
  an open file is a kernel object in the process handle table (so `CloseHandle`,
  `DuplicateHandle`, `WaitForSingleObject` work and files close when the process ends);
  every user pointer is copied with `copy_from_user`/`copy_to_user`. The current directory
  is kept per process and inherited by child processes.
- **Programs** are loaded from the disks: a name is looked up in the current directory,
  then `C:\PORTALS\APPS`; full paths (`D:\TOOLS\X.EXE`) work too. Without a disk driver
  for the boot disk the RAM disk filled at boot is used as before.
- **Block cache** (`drivers/storage/bcache.c`): 4 MB, LRU, write-back with a flusher
  thread every 2 s, on `FlushFileBuffers` and at shutdown. Dirty sectors carry a class
  and are written FAT (new chain ends, then links) -> file data -> directory entries,
  with a device flush between, so a power cut leaves at worst lost clusters (checked by
  `tests/storage/test_cache.c`, which replays every write prefix through `fsck.fat`).
  The FAT itself is read and written through the cache. A sleeping lock around the VFS
  (and one per open file) lets threads on all CPUs use files at once.

### The shell

`dir [path]`, `cd`, `D:`, `type`, `copy`, `del`, `mkdir`, `rmdir`, `drives`, `ntfs_write`,
`<name> [args]` (also a full path), `run`, **`start <name>`** (background), **`ps`**,
**`kill <pid>`**, **Ctrl+C** (ends the foreground program, keyboard or serial), `whoami`, `runas`, `users`,
`eventlog`, `sc ...` (sc.exe), `echo`,
`ver`, `mem`, `cls`, `help`, `reboot`, `shutdown`.

What it does **not** do yet (honestly):

- DLLs: COM has no type libraries and no NDR proxies (out-of-process servers and marshalling
  work for IDispatch and hand-written proxies; see `win32/ole32/README.md`), no side-by-side
  manifests; the registry cannot load real Windows `regf` hives,
  and `RegLoadKey`/`RegSaveKey` are refused. Missing imports of a program from a
  built-in DLL (or a DLL that is not found at start) become stubs that stop the
  program when called.
- Files: overlapped file reads, writes and locks are finished before the
  call returns; byte range locks (`LockFileEx`) end with the last handle of an open, not with the
  process that shares it; no hard or symbolic links are made; the current folder and a program's own path are limited to 259 characters,
  other paths to 1023 bytes. NTFS: no replay of Windows' journal, no compressed/
  encrypted/sparse writes, no attribute lists, no new security descriptors (new files reuse
  the folder's security id), no 8.3 names for new files.
- After an exception that a handler continues, the upper halves of the AVX registers are
  those the handler left. Sockets: pending operations are looked at about
  every millisecond. The ANSI code page is UTF-8 whatever the region is. One keyboard layout is active for the whole
  desktop, not one per window.
- If the firmware loads Portals above 4 GB (machines with much RAM), user space starts
  above it and programs whose preferred base is lower are relocated.

### The web: an engine and the browser Dimensions (`web`, `apps/dimensions`)

`web/` is our own web engine: a library in plain C without a single system call (`web/web.h`). The
program that uses it gives it a clock, text drawing and a way to fetch addresses, so that the same
source runs in the browser and, with ASan and UBSan, in the tests on the build machine. Everything a
page allocates belongs to the page, counts against a limit and goes with it.
`apps/dimensions` is **Dimensions**, the browser on top of it (`dimensions.exe`, about 1 MB, in the Start menu):
tabs, one bar for addresses and searches, back/forward/reload, find (Ctrl+F), zoom, text selection
and copy, a private window (Ctrl+Shift+N, a process of its own). `dimensions.exe [-private] [-log] [address or file]`.

What works:

- **HTML**: implied and misnested tags, tables with foster parenting, templates, entities, character
  sets (UTF-8, UTF-16, Windows-125x, ISO-8859-x; from the header, the BOM or `<meta>`).
- **CSS**: selectors up to `:is`, `:not`, `:has`, `:nth-child`, cascade, variables, `calc`/`min`/`max`/`clamp`, `@media`,
  `@import`, `@supports`, nesting, generated content and counters; blocks, inline text with the bidirectional algorithm, floats,
  relative/absolute/fixed positions, tables, flexbox, the common part of grid; backgrounds, linear and radial gradients,
  borders, radius, shadows, opacity, overflow with scrolling.
- **Pictures**: PNG, JPEG (also progressive), GIF (moving ones too), BMP, simple SVG (paths, shapes, `<use>`; a gradient becomes one colour).
- **JavaScript**: our own byte code interpreter with a garbage collector: classes with private fields, closures, destructuring, generators, promises, `async`/`await`,
  regular expressions with look-behind and named groups, typed arrays, `Proxy`, `Map`/`Set`; the DOM with events, `fetch`, `XMLHttpRequest`,
  `FormData`, `URL`, timers, `localStorage`. Module scripts run as long as they import nothing.
- **Network** through our winhttp: HTTPS, HTTP/2, gzip and deflate, redirects, cookies and a cache in memory.
- **Privacy**: a list of trackers is blocked ("Shields on", per tab), other sites' cookies are neither sent nor kept,
  `Sec-GPC` and `DNT` are sent, other sites learn only the site a link was on.

Safety: pages count as hostile. A turn of scripts that takes more than 4 seconds is stopped (three times: the page's scripts are off), a page
that wants more than 256 MB is ended, the other tabs live on. `http` pages get nothing from the disk, requests to other sites follow CORS,
new windows open only after a click, and no file is saved before somebody chooses where. An address is tried with https first; a site that has no encryption is opened only
after a question. **A certificate that is not in order ends the visit; there is no button to go on.**

What does **not** work (honestly):

- No WebP, AVIF, web fonts (`@font-face`), audio, video, canvas, WebGL, WebAssembly, WebSockets, workers, iframes or file uploads. No CSS
  transitions, animations or transforms other than moving; `position: sticky` is only approximated, no columns, no subgrid, no `::first-letter`.
- JavaScript modules with `import`/`export`, `BigInt`, `Intl` beyond simple number formatting. `getElementsBy...` and `children` give
  snapshots, not live lists. `MutationObserver` never reports anything; `IntersectionObserver` says that everything is visible.
- Requests to other sites that need a CORS preflight (JSON by `POST`, own headers) are refused. `Content-Security-Policy` and `Subresource Integrity` are not
  evaluated. `localStorage` is gone when the browser ends. No bookmarks, no saved history, no downloads list, no password manager, no printing.
- All tabs share one process and one thread: a slow page holds up the others for up to four seconds, and there is no sandbox between a page and the browser. **Do not use it for
  banking.** Big web applications will mostly not work; articles, documentation, lists and simple forms are what it is for.
- It was tested with our own test pages, with documentation files and one big script bundle (a React program), **not against live sites on the internet**: the machine it was built on cannot reach them.

`web/prelude.js` is the part of the browser's objects that is written in JavaScript; `web/tools/mkjs.py` turns it into `prelude.h`, `web/tools/mktables.py` makes `tables.h`.
Tests: `tests/web/run.sh` (part of `test.sh`, `WEB_TESTS=0` leaves it out): the language, page and script cases, a fuzz loop over damaged input
(`WEB_FUZZ` seconds), and the browser in QEMU against a local server.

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

There is no limit on the size of programs any more: the loader used to refuse files over
2 MB, now it maps them on demand (`src/image.c`), and 100 MB are as good as 100 KB. **Our
own** desktop programs (`apps/`) stay under 2 MB each; `build.sh` checks that.

## Real programs

[COMPATIBILITY.md](COMPATIBILITY.md) lists the programs of others that were tried, with
versions and results. `tests/realapps/run.sh` downloads them on demand (pinned versions and
SHA-256 from PyPI, npm and conda-forge), runs them in QEMU and checks what they print; they
never become part of the repository or an image. `tests/compat/` has our own small programs
for each family of functions they need (pipes, completion ports, jobs, thread pools, fibers,
contexts, AVX state, sockets as handles, window clipping, Microsoft C++ exceptions, `cmd`
scripts); they run
in every `test.sh`.

To see why a program does not work, type `set PORTALS_TRACE=1` in the kernel's shell before
starting it: every call to one of our DLLs is written to the console with its arguments
(2: the C runtime too, 3: also locks and heaps).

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
| `src/process.c` | Processes, handle tables, PEB/TEB, process end |
| `src/image.c` | Programs and DLLs mapped from their files on demand |
| `src/kio.c`, `src/pipe.c`, `src/job.c`, `src/kio_abi.h` | Asynchronous I/O, completion ports, timers, APCs, pipes, jobs, thread contexts, CreateProcess |
| `drivers/net/sockobj.c`, `net/sockobj.h` | Sockets as handles: overlapped operations, WSAEventSelect, AFD polling |
| `src/syscall.c` | System call table, user-mode CPU exceptions |
| `src/wow.c`, `src/user/i386.c`, `src/user/sys32.S`, `win32/gui/user/wow.c`, `tools/wow64.sh` | 32-bit programs: system calls, exceptions and contexts, file redirection; the i386 parts of the user library; its build |
| `src/user/stubs32.inc` | made by `tests/wow64/abi.py DIR --stubs`: how many bytes the functions that ignore their arguments take from the stack |
| `src/kuser.c` | KUSER_SHARED_DATA (0x7FFE0000): versions, CPUs, clocks updated by the timer |
| `src/cm.c`, `src/cm_abi.h` | The registry: keys, values, hive files in `C:\PORTALS\CONFIG`, notifications, `reg` shell command; its system calls |
| `src/se.c`, `src/se_abi.h` | Security: tokens, accounts (the SAM hive), UAC, access checks for processes, named objects and files, the event log; shell `whoami`, `runas`, `users`, `eventlog` |
| `src/secutil.c`, `src/secutil.h` | SIDs, ACLs, security descriptors, SDDL, the access check, inheritance, SHA-256 / PBKDF2 (kernel + portals.dll + host tests) |
| `src/lpc.c` | Message ports: requests and replies between processes (services, COM) |
| `src/svc_abi.h` | The messages between advapi32's service functions and services.exe |
| `win32/services/apps/` | `services.exe` (the service control manager) and `sc.exe` |
| `apps/` | **The Portals desktop**, Win32 programs of ours (C, mingw-w64, each under 2 MB): `explorer/` (explorer.exe: the file manager, and as the first instance the shell: desktop icons, taskbar with pinning, Start menu from the Start Menu folders' `.lnk` files, Alt+Tab, Win+E / Win+I / Win+R, Ctrl+Shift+Esc), `settings/`, `taskmgr/`, `notepad/`, `terminal/` (the console window; `cmd/` is its command interpreter), `run/` (Win+R); `common/` is their drawing, theme and icon code. Tests in `tests/desktop/` (`run.sh`: two boots driven by mouse and keyboard, the disk read back with mtools) |
| `src/smp.c` | Starting the other CPUs, TLB shootdown |
| `src/suspend.c` | Suspend to RAM: driver order, freezing, CPU / PCI / MTRR state, the way back from the wake vector |
| `src/pci.c` | PCI configuration space (ECAM / ports), enumeration, BARs, MSI |
| `src/devices.c` | IRQ registration, driver table, block devices, file systems, input events, framebuffer |
| `src/ulib_blob.S` | Embeds portals.dll in the kernel |
| `src/user/` | portals.dll: `ntdll.c` (start-up, heap, SEH), `ldr.c` (DLL loader, PEB lists), `ntapi.c` (Nt*/Rtl*), `k32x.c` and `kernel32.c`, `ucrt.c` and `msvcrt.c`, `files.c` (Win32 files), `crtfile.c` (C runtime files), `advapi32.c` (registry, random numbers; ntdll Nt*Key), `security.c` (tokens, SIDs, ACLs, SDDL, object security, netapi32 accounts, event log), `svcapi.c` (services), `rsrc.c` (resources, LoadString), `version.c` (version.dll), `sys.S` |
| `fs/` | VFS (`vfs.h`), FAT, exFAT, NTFS (read-write); `fs/win32/`: the kernel half of the Win32 file API, change notices, sections (memory-mapped files), programs from disk, shell file commands |
| `win32/ole32/`, `win32/shell32/`, `win32/comctl32/`, `win32/comdlg32/` | COM (ole32/combase, oleaut32, regsvr32), shell32 (known folders, ShellExecute, SHFileOperation, IFileDialog), the common controls, the common dialogs: see `win32/ole32/README.md`; tests in `tests/com/` and `tests/gui/` |
| `win32/mmdevapi/`, `win32/dsound/`, `win32/mf/` | Sound + media milestone 2: MMDevAPI/WASAPI (+ avrt), DirectSound, a Media Foundation subset with our own MP3, JPEG (baseline and progressive), H.264 (Baseline/Main/High 4:2:0, progressive) and AAC-LC decoders and AVI/WAV/MP4 parsers: see `win32/mmdevapi/README.md` and `win32/mf/README.md`; tests in `tests/media/` |
| `win32/xaudio2/`, `win32/xinput/` | XAudio2 (2_9, 2_8, 2_7 through COM) with the reverb and volume meter effects, X3DAudio; XInput: `win32/xaudio2/README.md` |
| `win32/rawinput/`, `win32/dinput/`, `win32/xinput/` | raw input and hid.dll, DirectInput 8, XInput over `drivers/input/gamepad_sys.c` |
| `drivers/setup/`, `apps/setup/`, `src/efirt.c` | installing to a disk: partition tables, probing, NTFS and FAT32 formatters, system call; the program; UEFI variables |
| `win32/nls/` | Time zones, SNTP, regions, sorting, normalisation, code pages, keyboard layouts; `tools/` makes the data (Unicode, CLDR and IANA data: `LICENSE-UNICODE.txt`) |
| `net/tls/`, `net/http/`, `win32/{crypt32,secur32,bcrypt,winhttp,wininet,urlmon}/` | TLS, certificates, private keys, HTTP/1.1 and HTTP/2, proxies: `net/tls/README.md` |
| `win32/msi/`, `apps/msiexec/` | Windows Installer: compound files, tables and cabinets (`cfb.h`, `msidb.h`, `cab.h`; also built on the host for tests), the SQL views and records (`db.c`), properties, conditions, costing and sequences (`engine.c`), the standard and custom actions with their undo list (`actions.c`), what is installed and the exports (`api.c`), our window (`ui.c`). Settings > Apps lists and removes. Tests: `tests/msi/run.sh` |
| `win32/d2d1/`, `win32/dwrite/`, `win32/wincodec/` | Direct2D in software, DirectWrite (fonts, text layout, analysis) and WIC (C++: `d2d1.dll`, `dwrite.dll`, `windowscodecs.dll`): see "Direct2D, DirectWrite and WIC" above and their READMEs; tests in `tests/d2d/` |
| `win32/uxtheme/`, `win32/riched/`, `win32/gdiplus/`, `win32/oleacc/`, `win32/absent/` | Visual styles, the rich edit control (text only), a little GDI+, accessibility, and DLLs that only say "not here" |
| `web/`, `apps/dimensions/` | The web engine (HTML, CSS, layout, painting, JavaScript; a library of its own) and the browser Dimensions: see "The web" above; tests in `tests/web/` |
| `win32/usp10/` | Uniscribe on the kernel's text layout (bidirectional algorithm, OpenType shaping for Arabic, Hebrew and marks: `win32/gui/README.md`, "Complex text") |
| `drivers/gpu/intel/intel_gt.c`, `win32/gpu3d/`, `win32/opengl/src/gen9_*.c` | 3D on Intel Gen9 graphics (Skylake .. Comet Lake): kernel submission, system call, the driver and shader compiler; `gpu3d on`, off by default, **untested on hardware** (`drivers/gpu/intel/README.md`). `tests/gpu/gen9/` |
| `net/wifi/`, `drivers/net/wifi/`, `win32/wlanapi/` | Wi-Fi: the 802.11 station stack and supplicant; the kernel service (`wifi` command, saved networks), the virtual test adapter and the Intel driver (`iwl/`, untested on hardware); wlanapi.dll. `tests/net/wifi/` |
| `drivers/storage/` | virtio-blk, AHCI, NVMe, partitions, the block cache (`bcache.c`) |
| `drivers/gpu/` | Display drivers: virtio-gpu (2D, cursor, EDID, hot-plug), Bochs/QEMU std VGA + VirtualBox (DISPI), VMware SVGA II; see its README (and the real-GPU plan) |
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
| `tests/win32/*.c` | `kuser` (KUSER_SHARED_DATA read directly), `regtest` (the registry, two phases across a reboot) |
| `tests/STARTUP-REG.TXT` | Startup commands for the registry run (`test.sh` boots that disk twice, no snapshot) |
| `tests/STARTUP.TXT` | Startup commands for the released image |
| `tests/STARTUP-TEST.TXT` | Startup commands for the test image |
| `tests/STARTUP-FILES.TXT` | Startup commands for the files run (`test.sh`, with a FAT32 data disk as `D:`) |
| `tools/mkgpt.py` | Wraps the FAT file system into a GPT disk image (standard library only) |
| `tools/mkfont.py` | The console font drawings; writes `src/font.c` (`--preview F.png` for a sample) |
| `tools/qemu-test.py` | Drives QEMU for `test.sh`: serial and PS/2 typing, screenshot, power off |
| `build.sh` / `test.sh` | Build everything / boot it in QEMU and check the results |
| `build-core.yml` | GitHub Actions workflow (copy of `.github/workflows/build-core.yml`) |

## Build and test

On Ubuntu 24.04:

```sh
sudo apt-get install -y mingw-w64 g++-mingw-w64-x86-64 gcc-mingw-w64-i686 g++-mingw-w64-i686 mtools qemu-system-x86 ovmf xorriso python3
./build.sh     # out/portals.dll, out/BOOTX64.EFI, out/apps/*.exe, out/portals-core.img/.iso
./test.sh      # boots out/portals-core-test.img in QEMU and prints PASS/FAIL per check
```

`ucrtapp.exe` is built with `x86_64-w64-mingw32ucrt-gcc` when it is installed (MSYS2's
ucrt64 toolchain, `UCRTCC=...`); Ubuntu has no package for it, so otherwise the normal
mingw-w64 compiler links it against mingw-w64's `libucrt.a` (imports from
`api-ms-win-crt-*.dll`, like an MSVC or ucrt64 build). No extra packages are needed.

`test.sh` boots the test image twice (KVM when `/dev/kvm` is usable, plain emulation
otherwise; about 15 seconds each): once with one CPU, once with four (`-smp 4`;
`SKIP_SMP=1` skips it), then the registry disk twice without a snapshot (`regtest` writes every
value type in the first boot and reads it back after the "reboot"; `SKIP_REG=1` skips it).
`STARTUP-TEST.TXT` runs every test program - the milestone 2
ones plus `threads` (two threads, events, `WaitForMultipleObjects`, a critical-section
counter that must be exact, mutex, semaphore, SRW lock + condition variable, two
CPU-bound threads that must both progress), `tls`, `process` (starts `child`, which
returns 7), `isolate` (a program reading/writing kernel memory and running privileged
instructions faults; only it ends; another process's memory is separate), `cppexc`
(C++ throw/catch, rethrow, destructors, exceptions in a thread), `seh` (`__try1`/
`__except1` around a NULL pointer write, vectored handlers), `smp` (threads land on
different CPUs) and `stress` (many processes, threads and big allocations; `mem` must
show the same free memory before and after). Milestone 4 (`tests/dll/`, built by
`build.sh`): `dllimp` (imports `tdll.dll`, a mingw C++ DLL: DllMain counts process and
thread attach/detach, a native TLS variable per thread, C++ exceptions thrown in the
DLL caught in the EXE, a fault in DLL code caught by `__except1`, ordinal-only and
data exports), `dllload` (`LoadLibrary`/`FreeLibrary` reference counts, TLS of a DLL
loaded after a thread started, `reloc1`/`reloc2.dll` with the same preferred base,
`fwd.dll` with forwarders and a delay-load import of `dly.dll`, `sysdll.dll` found in
`C:\PORTALS\SYSTEM`), `pebwalk` (finds kernel32 through the PEB and its export table
by hand), `ucrtapp` (built for ucrtbase / `api-ms-win-crt-*`), `ntapi` (the NT API and
the new kernel32 functions, versions 10.0.22631) and `cppdll` (the C++ test on the real
`libstdc++-6.dll` and `libgcc_s_seh-1.dll`). Then `tools/qemu-test.py` types `input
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

To add your own program, copy it into the image (a 64-bit `.exe`; big ones are better kept
on a second disk, see `tests/realapps/run.py`):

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
4. **DLLs and the NT API** (done): a loader for real Windows DLLs (`LoadLibrary`, imports
   of imports, DllMain, TLS, forwarders, API sets, delay loads, the PEB lists), the
   `Nt*`/`Rtl*` surface of ntdll, more of kernel32/msvcrt/ucrt; then `KUSER_SHARED_DATA`,
   the registry (own hives, HKCR for COM class registration), resources, menus and dialog
   templates (done). Next on this path: COM/OLE32 (CoCreateInstance on HKCR\CLSID), shell32,
   comctl32, reading real `regf` hives, services.
5. **Own FAT32 driver** (first through the RAM disk, then a real disk), file APIs for
   programs (`CreateFile`, `ReadFile`, `FindFirstFile`...), later a Portals file system.
6. **GUI**: graphics on the GOP framebuffer and a minimal user32/gdi32, enough for small
   GUI programs (a MessageBox, a window with text), plus a mouse driver.
7. **Drivers**: AHCI/NVMe storage, USB (xHCI keyboards and mice, so PS/2 emulation is no
   longer needed), network.
