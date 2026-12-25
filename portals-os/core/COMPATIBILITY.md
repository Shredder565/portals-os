# Programs of others on Portals Core

What happened when ordinary 64-bit Windows programs that we did not write were started on Portals
Core. All of them are unchanged binaries from PyPI, npm and conda-forge. They are test subjects
only: they ran nowhere but in QEMU (no KVM, 2 CPUs, 1 GB unless noted), and none is part of this
repository or of an image. "Works" means that the listed commands ran, ended with the expected exit
code and printed what they should; it does **not** mean that every feature of the program was tried.

`tests/realapps/run.sh` repeats everything marked *auto* (pinned versions and SHA-256 in
`tests/realapps/manifest.txt`; skipped when offline).

## Command line programs

| Program | Version | Toolchain | Size of the .exe | What was tried | Result |
| --- | --- | --- | --- | --- | --- |
| Ninja | 1.13.2 | MSVC C++, static CRT | 0.6 MB | a build of three steps with `cmd /c`, a second run with nothing to do | works (auto) |
| ripgrep | 15.0.0 | Rust (MSVC) | 5.4 MB | a search in files, no match | works (auto) |
| fd | 10.5.2 | Rust (MSVC) | 4.2 MB | find by extension (threads) | works (auto) |
| hexyl | 0.17.0 | Rust (MSVC) | 1.1 MB | a hex dump | works (auto) |
| dust | 1.2.8 | Rust (MSVC) | 2.9 MB | the sizes of a folder | works (auto) |
| just | 1.60.0 | Rust (MSVC) | 6.4 MB | a recipe through `cmd` | works (auto) |
| starship | 1.28.1 | Rust (MSVC) | 15.2 MB | `--version` only | starts (auto) |
| ast-grep | 0.51.4 | Rust (MSVC) | 57.6 MB | a pattern search and rewrite | works (auto) |
| Ruff | 0.17.8 | Rust (MSVC) | 27.4 MB | `check`, `format --diff` | works (auto) |
| uv | 0.14.0 | Rust (MSVC) | 33.0 MB | `--version`, `--offline python list` | works (auto); **installing packages from the network was not tried** |
| esbuild | 0.28.2 | Go | 11.7 MB | minify, bundle to a file | works (auto) |
| shfmt | 4.3.0 | Go | 3.9 MB | format a script | works (auto) |
| lefthook | 2.3.3 | Go | 14.5 MB | `version` only | starts (auto) |
| ShellCheck | 0.12.0 | Haskell (GHC, mingw) | 7.8 MB | check a script | works (auto) |
| clang-format | 23.1.8 | MSVC C++, vcruntime/msvcp DLLs | 3.4 MB | format a file | works (auto) with Microsoft's `msvcp140.dll` next to it: Portals has no C++ standard library of its own |
| Lua | 5.5.0 | MSVC C, UCRT | 0.3 MB + DLL | a script: strings, `pcall`, `io.popen`, `os`, errors | works (auto) |
| SQLite shell | 3.55.0 | MSVC C, UCRT | 1.5 MB + 3.3 MB DLL | create, fill and query a database file, twice | works (auto) |
| 7-Zip (7za) | 26.06 | MSVC C++, vcruntime | 1.0 MB | add, test, extract, a missing archive | works (auto) |
| gperf | 3.3 | MSVC C++, vcruntime | 0.1 MB | generate a hash function | works (auto) |
| NASM, ndisasm | 2.16.03 | MSVC C, UCRT | 1.7 MB | assemble and disassemble | works (auto) |
| win_flex | 2.5.25 | MSVC C, UCRT | 0.5 MB | generate a scanner (uses temporary files and a child process) | works (auto) |
| zstd | 1.6.0 | MSVC C, UCRT | 0.2 MB + DLL | compress, decompress | works (auto) |
| xz | 5.8.5 | MSVC C, UCRT | 0.1 MB + DLL | compress, list, decompress | works (auto) |
| GNU Make | 4.4.1 | mingw-w64 GCC, UCRT | 17.5 MB (symbols) | a Makefile with a recipe | works (auto) |
| less | 710 | MSVC C, UCRT | 0.5 MB | output into a file | works (auto); **the interactive pager was not tried** |

## Language runtimes

| Program | Version | Toolchain | Size | What was tried | Result |
| --- | --- | --- | --- | --- | --- |
| Python | 3.15.3 | MSVC C, UCRT | 7.9 MB DLL + library | `asyncio`, `subprocess`, sockets, threads, `ctypes`-free standard library, files, `hashlib` (built in), exceptions | works (auto). `_ssl`, `_hashlib`, `_sqlite3` and similar modules need DLLs of other packages and were not tried; `pip` was not tried |
| Node.js | 24.24.0 | MSVC C++ (V8), static CRT | 91.1 MB | an HTTP server and client, worker threads, `execSync`, crypto, zlib, Intl, timers; **on a machine with 512 MB** | works (auto); `node -p` also on 256 MB. `npm` and native add-ons were not tried |
| Tcl | 9.0.4 | MSVC C, UCRT | 0.1 MB + 3.4 MB DLL | `exec`, files, a server socket and a client, `clock` | works (auto) |

## Programs with windows

| Program | Version | Toolchain | Size | What was tried | Result |
| --- | --- | --- | --- | --- | --- |
| Tk (wish) | 9.0.4 | MSVC C, UCRT | 0.1 MB + 2.1 MB + 3.4 MB DLLs | a window with labels, buttons, an entry, a canvas (ovals, polygons, arcs, lines, text), a list, a scale and themed widgets; typing, clicking, keys; the pixels on the screen are checked | works (auto). The look is Tk's "classic" theme: there is no `uxtheme` drawing. Menus, dialogs, images and Tk's clipboard were not tried |

No other program with a graphical interface has been tried yet; Tk says nothing about Qt, .NET, Electron
or games.

## What programs will miss

Known limits of the Windows side that a program can run into:

- No hard links, symbolic links or junctions.
- Only one locale's data (dates, numbers, sorting); time zones have no daylight saving time.
- No C++ standard library DLL (`msvcp140.dll`): a program that needs it must bring it, as most do.
  `vcruntime140.dll`, `vcruntime140_1.dll` and the Universal CRT are ours.
- No .NET runtime, no MSI or installer service, no COM components of Windows that are not listed in the README.
- Sockets given to completion ports are served by a thread that looks about once per millisecond: correct, not
  fast.
- `LockFileEx` works between programs; with an overlapped handle it waits inside the call instead of returning
  `ERROR_IO_PENDING`.
- GDI regions are rectangles, so are clip regions; no printers, no input method editors; icons stored as PNG
  are not decoded.
- 32-bit programs do not run at all.
- Of the old CryptoAPI only random numbers work (`CryptGenRandom`), hashes and keys report an error; CNG
  (`bcrypt`) works.
- A program that calls a function we do not have stops with a line that names it
  (`... called GDI32.dll!Name, which Portals does not implement yet`), exit code `0xC0000139`.
- AVX and AVX2 are offered when the processor has them and the kernel saves them (XSAVE); AVX-512 is not
  tested on real hardware.

All results are from QEMU's emulated processor. No program of this list has been run on a physical computer.

## Trying another one

Copy the program with its DLLs to a disk, start it in the kernel's shell or in Terminal. If it stops, start it
again after `set PORTALS_TRACE=1`: every call to one of our DLLs is written to the console.
