# Programs of others on Portals Core

What happened when ordinary Windows programs that we did not write were started on Portals Core (64-bit ones unless
it says otherwise). All of them are unchanged binaries from PyPI, npm and conda-forge, the 32-bit ones from their projects'
releases on GitHub. They are test subjects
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
| uv | 0.14.0 | Rust (MSVC) | 33.0 MB | `--version`, `--offline python list`; installing packages over HTTPS from a local package server, virtual environments | works (auto) |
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
| Python | 3.15.3 | MSVC C, UCRT | 7.9 MB DLL + library | `asyncio`, `subprocess`, sockets, threads, `ctypes`-free standard library, files, `hashlib` (built in), exceptions; `_ssl`, `_hashlib` and `_sqlite3` with their own DLLs; `pip` installing over HTTPS from a local package server (wheels with native code, virtual environments, `.exe` launchers) | works (auto) |
| Node.js | 24.24.0 | MSVC C++ (V8), static CRT | 91.1 MB | an HTTP server and client, worker threads, `execSync`, crypto, zlib, Intl, timers; **on a machine with 512 MB** | works (auto); `node -p` also on 256 MB. `npm` installing over HTTPS from a local registry, with lifecycle scripts through `cmd`, works (auto). Not tried: packages that compile native code |
| Tcl | 9.0.4 | MSVC C, UCRT | 0.1 MB + 3.4 MB DLL | `exec`, files, a server socket and a client, `clock` | works (auto) |

## Programs with windows

| Program | Version | Toolchain | Size | What was tried | Result |
| --- | --- | --- | --- | --- | --- |
| Tk (wish) | 9.0.4 | MSVC C, UCRT | 0.1 MB + 2.1 MB + 3.4 MB DLLs | a window with labels, buttons, an entry, a canvas (ovals, polygons, arcs, lines, text), a list, a scale and themed widgets; typing, clicking, keys; the pixels on the screen are checked | works (auto). The look is Tk's "classic" theme: there is no `uxtheme` drawing. Menus, dialogs, images and Tk's clipboard were not tried |
| Qt Widgets (PySide6-Essentials) | 6.12.1 | MSVC C++; its own `msvcp140.dll` | DLLs of 150 MB, of which QtCore, QtGui, QtWidgets are used | from Python: a main window with a menu bar, line edit, plain text editor, button, check box, combo box, list, slider, custom painting, a message box, a shortcut; typed and clicked, closed from its menu; platform plug-in `qwindows`, raster drawing, text through our DirectWrite | works (auto). The little arrow of the Windows 11 style's combo box is a box: it is a glyph of Segoe Fluent Icons, a font we do not have. Not tried: OpenGL, Qt Quick, printing, multimedia |
| wxWidgets (wxPython) | 4.4.0 | MSVC C++ | about 40 MB | from Python: all native controls (edit, button, check box, radio buttons, combo box, spin control, tree, list, owner drawn check list, slider, tab control, tool bar, status bar, menu), custom painting with regions, hatches and turned text, a grid, an accelerator, a message box | works (auto). MDI windows were not tried (there is no `MDICLIENT` class yet) |
| SDL (pygame-ce) | 2.32 (2.5.9) | MSVC C | about 10 MB | from Python: a window, drawing, keys, the mouse, full screen 640x480 and back | works (auto), without sound (dummy driver). Not tried: its OpenGL and Direct3D renderers, controllers |

Not tried yet: .NET, Electron, games.

## Setup programs

| Kind | What was tried | Result |
| --- | --- | --- |
| Windows Installer packages (`.msi`), made by us with `wixl` (msitools) | install, repair, add and remove features, a major upgrade, one that fails at the end (the old version comes back), another folder, actions in DLLs and programs, a cabinet beside the package, an LZX cabinet, conditions, INI files, environment, shortcuts, registry; damaged packages and packages whose names point out of their folder are refused; with our window, the consent prompt and removal from Settings | works (auto: `tests/msi/run.sh`) |
| CC Switch 4.0.47, a real package (WiX 3.14, x64, per user, 21 MB MSZIP cabinet), from npm | installed silently and through our window, removed | works (auto), **with `WVRTINSTALLED=1`**: otherwise the package downloads Microsoft's WebView2 with PowerShell, which Portals does not have, and the installation is undone. Its program was not started for the same reason |
| NSIS 3.09, 64-bit installers made by us (LZMA, zlib, bzip2; the plug-ins nsExec, System, UserInfo, nsDialogs) | silent (`/S /D=`), for the computer and for one user; every page of the Modern UI (welcome, licence, components, folder, progress, finish) and the uninstaller, from Settings | works (auto) |
| NSIS, 32-bit installers made by us (x86-unicode with LZMA and bzip2, x86-ansi with zlib) | silent, started from 32- and 64-bit programs; every page, the consent prompt and removal in Settings | works (auto: `tests/wow64/run.sh`) |
| Inno Setup 6.3.3 (32-bit, Delphi) | its own setup program silently; its compiler makes a setup program of ours, whose wizard is answered with the keyboard; Pascal script, tasks, registry, `[Run]`; the uninstaller | works (auto) |
| 7-Zip 24.09, 32-bit | its own setup program (`/S`), `7z a`, `7z t`, uninstalled | works (auto) |
| Notepad++ 8.7.1, 32-bit (NSIS) | installed silently, uninstalled. It registers a 64-bit shell extension, which our Explorer cannot load; that fails without a message | works (auto) |

WiX bundles (`.exe`) were not tried. Actions of a package in 32-bit DLLs: a few well-known ones of WiX 3 are done by our
own code; any other stops the installation of a package with a message that says so when the 64-bit `msiexec` runs it.
MSIX packages are not supported.

## 32-bit programs

| Program | Version | Toolchain | What was tried | Result |
| --- | --- | --- | --- | --- |
| Notepad++ | 8.7.1 | MSVC C++ | its window with tool bar, tabs and Scintilla, its three plug-ins; typed, saved with Ctrl+S, closed | works (auto) |
| 7-Zip (`7z.exe`) | 24.09 | MSVC C++, `msvcrt.dll` | see above | works (auto) |
| ripgrep | 14.1.1 | Rust (i686 MSVC) | version, a search with two threads | works (auto) |
| jq | 1.7.1 | mingw-w64 | an expression | works (auto) |

They live beside the 64-bit ones as in Windows (README, "32-bit programs"). OpenGL and Direct3D are missing for them.

## What programs will miss

Known limits of the Windows side that a program can run into:

- No hard links, symbolic links or junctions.
- Data for 18 regions (dates, numbers, currency, sorting) and 28 keyboard layouts; only the Gregorian calendar; no input
  method for Japanese, Korean and Chinese. Sorting follows the rules of each language, but not every rare character
  sorts exactly where Windows puts it.
- Networking: no proxy scripts (PAC), no NTLM or Digest passwords, no cookies in WinHTTP and WinINet
  (`net/tls/README.md`). Python's and Node's own TLS was tried against a server on the test machine only, not
  against the internet.
- No C++ standard library DLL (`msvcp140.dll`): a program that needs it must bring it, as most do.
  `vcruntime140.dll`, `vcruntime140_1.dll` and the Universal CRT are ours.
- No .NET runtime, no COM components of Windows that are not listed in the README.
- Sockets given to completion ports are served by a thread that looks about once per millisecond: correct, not
  fast.
- `LockFileEx` works between programs; with an overlapped handle it waits inside the call instead of returning
  `ERROR_IO_PENDING`.
- No printers, no input method editors, no `MDICLIENT` windows, no system image list, no shell folders as objects
  (`SHGetDesktopFolder`). The rich edit control shows text without formatting. Direct2D has no effects and no
  command lists; DirectWrite lays out horizontal text only (`win32/d2d1`, `win32/dwrite`).
- Windows Installer: no script actions (VBScript, JScript), patches, transforms, advertising, network installs or
  administrative installs; the dialogs of a package are not drawn, our own window asks for the licence and the folder.
- 16-bit programs do not run. 32-bit programs have no OpenGL and no Direct3D.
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
