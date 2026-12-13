# Portals Core GUI (milestone 1)

> [!WARNING]
> Early development. Test it in a virtual machine only.

The graphical side of Portals Core: a window manager and compositor with a
Windows 11 look in the Portals brown theme, and enough of **user32** and
**gdi32** to run small Win32 GUI programs (built with mingw `-mwindows`)
unchanged. A PS/2 mouse driver lives in `core/drivers/input/`.

## Layout

| Path | What it is | Runs in |
| --- | --- | --- |
| `shared/w32.h` | Win32 types and constants (x64 layouts), the theme colours, system call numbers 0x1000-0x1096 and their argument structures | both |
| `kernel/kglue.h` | Everything taken from the rest of the core (kapi.h, plus the few things kapi.h does not have yet) | kernel |
| `kernel/gfx.c` | Software drawing on 32-bit surfaces: fills, anti-aliased rounded rectangles/circles/lines, ellipses, blits, stretching, the 8x16 font in 1x-4x (2x/4x smoothed with EPX), proportional UI font, icons, mouse pointers | kernel |
| `kernel/wm.c` | Window manager and compositor: z-order, frames, title bar buttons, move/resize, focus, taskbar, Start menu, toasts, caret, pointer; the `gui-input` and `gui-compose` threads | kernel |
| `kernel/win32k.c` | Window objects, classes, per-thread message queues, timers, painting (update regions), focus/activation, the user32 system calls | kernel |
| `kernel/gdi.c` | DCs, pens, brushes, fonts, bitmaps, DIB sections, regions (rectangles), all drawing, the gdi32 system calls | kernel |
| `user/user32.c` | user32.dll inside portals.dll: window procedures (ANSI/Unicode), the message loop, DefWindowProc, Create/DestroyWindow message sequence, dialog keys, wsprintf, RECT helpers | ring 3 |
| `user/gdi32.c` | gdi32.dll (and msimg32 TransparentBlt): packs calls into system calls; DIB section pixels in the program's memory | ring 3 |
| `user/controls.c` | Built-in classes BUTTON, STATIC, EDIT; MessageBox | ring 3 |
| `../../drivers/input/ps2mouse.c` | PS/2 mouse (i8042 aux port, IRQ 12, IntelliMouse wheel + 5 buttons) | kernel |
| `../../tests/gui/` | Test programs, the QEMU driver (`gui-test.py`), `run.sh`, `hookup.py` | - |

The split follows Windows: the kernel half is what win32k.sys does (window
objects, input, the screen, GDI drawing); the user half is user32.dll/gdi32.dll
(everything that calls the program's code). The kernel never calls a window
procedure.

## How it works

**Screen.** Each top-level window owns a 32-bit surface (frame included);
child windows (controls) draw into their top-level window's surface, clipped to
their own client area and their parents'. The compositor (`gui-compose`
thread) builds the screen in a back buffer from the wallpaper, the windows
(soft shadow, rounded anti-aliased corners, 1 px outline), the taskbar, the
Start menu, a toast, the caret and the pointer - but only the rectangles that
changed, at most ~60 times a second, and never halfway through a repaint. Then
it copies just those rectangles to the GOP framebuffer. With nothing changing,
both GUI threads sleep (kevent waits): no CPU use apart from the timer tick.

**Input.** The `gui-input` thread waits on the kernel's input queue (kapi.h):
keys from the PS/2 keyboard driver, mouse packets from `ps2mouse.c`. It hit-tests
the window under the pointer and either handles the event itself (title bar
drag, border resize, minimise/maximise/close, taskbar, Start menu, Win key,
Ctrl+Alt+P statistics) or queues WM_MOUSEMOVE / WM_xBUTTONxxx / WM_MOUSEWHEEL /
WM_KEYxxx to the thread that owns the target window. Mouse capture, double
clicks (CS_DBLCLKS), WM_MOUSELEAVE, cursor shapes (class cursor, SetCursor,
resize cursors over borders) are handled here.

**Messages and threads.** Every thread has its own queue in the kernel.
GetMessage is a system call that blocks the thread on its queue's event, so a
program waiting for input costs nothing and other programs keep running (the
milestone 3 scheduler). WM_PAINT and WM_TIMER are generated when the queue is
otherwise empty, as on Windows. When the kernel must "send" a message (WM_SIZE
while the user drags a border, WM_ACTIVATE, WM_SETFOCUS, WM_KILLFOCUS,
WM_SHOWWINDOW, WM_ENABLE, WM_CAPTURECHANGED) it queues it as a *sent* message;
user mode delivers sent messages before anything else in GetMessage /
PeekMessage, and right after the calls that cause them (ShowWindow, SetFocus,
SetWindowPos, DestroyWindow...), so programs see them where Windows would send
them. SendMessage to a window of the same thread calls its procedure directly;
to another thread it is queued (not waited for yet).

The first plan for milestone 1 had a cooperative mode (GetMessage running the
window manager's loop) for a kernel without threads. Milestone 3 arrived first,
so the GUI uses real threads; nothing in the API depends on which model runs
underneath, and the kernel half takes one lock (`w32_lock`, like Windows' user
critical section) on every entry, so it is SMP-safe.

**Programs.** The desktop starts with the shell command `desktop` (blocks the
shell until Start > Console), or by itself when a program creates its first
top-level window; in the second case it gives the screen back to the text
console when the last window closes. The Start menu lists the GUI programs
(subsystem 2) in `\PORTALS\APPS` and starts them as new processes; several run
at once. When a thread or process ends, its windows, timers, queue, classes and
GDI objects go (kapi_on_thread_exit, plus a 2-second sweep as a safety net).

## What works

* **Windows**: RegisterClass(Ex)A/W, CreateWindowExA/W (WM_GETMINMAXINFO,
  WM_NCCREATE, WM_CREATE, WM_SIZE, WM_MOVE), DestroyWindow (WM_DESTROY /
  WM_NCDESTROY, owned windows first), ShowWindow (normal, minimised, maximised,
  restore, hide), MoveWindow, SetWindowPos, Get/SetWindowLong(Ptr)A/W (styles,
  wndproc subclassing, user data, extra bytes), class longs, properties,
  parent/child/owner, EnableWindow, focus, activation, capture,
  FindWindow, EnumWindows/EnumChildWindows, WindowFromPoint, coordinates
  (Client/ScreenToClient, MapWindowPoints, AdjustWindowRect(Ex)),
  GetSystemMetrics, SystemParametersInfo(SPI_GETWORKAREA).
* **Messages**: GetMessage, PeekMessage, WaitMessage, MsgWaitForMultipleObjects(Ex),
  TranslateMessage (US layout), DispatchMessage, SendMessage, PostMessage,
  PostThreadMessage, PostQuitMessage, IsDialogMessage (Tab, Enter, Esc),
  SetTimer/KillTimer (WM_TIMER and TIMERPROC), GetKeyState/GetAsyncKeyState.
* **Painting**: BeginPaint/EndPaint (WM_ERASEBKGND), InvalidateRect,
  ValidateRect, UpdateWindow, RedrawWindow, GetDC/GetWindowDC/ReleaseDC,
  ScrollWindow(Ex), caret functions.
* **Controls**: BUTTON (push, default push, check box, 3-state, radio, group box),
  STATIC (text, rectangles, frames, etched lines, icon), EDIT (single and
  multi-line, selection, clipboard within the process, password, read-only,
  number, case styles, EM_* messages), MessageBox(A/W/Ex/Indirect) with icons
  and all standard button sets.
* **GDI**: DCs on windows, client areas, memory DCs and the screen; stock
  objects, solid/null brushes, pens (solid, width, null), fonts (CreateFont,
  CreateFontIndirect: our bitmap font in four sizes, bold, italic, underline,
  strike-out, proportional or fixed pitch), bitmaps (compatible, CreateBitmap
  32/1 bpp, 32-bit DIB sections), rectangle regions for clipping; FillRect,
  FrameRect, InvertRect, DrawFocusRect, DrawEdge, Rectangle, RoundRect,
  Ellipse, MoveToEx/LineTo, Polyline, Polygon, SetPixel/GetPixel, PatBlt,
  BitBlt/StretchBlt (SRCCOPY and the common ROPs), StretchDIBits,
  SetDIBitsToDevice, GetDIBits/SetDIBits (8/16/24/32-bit sources), TextOut,
  ExtTextOut, DrawText (left/centre/right, vcenter, single line, word break,
  calc rect, end ellipsis, & prefixes), GetTextExtentPoint32, GetTextMetrics,
  SetTextColor/SetBkColor/SetBkMode/SetTextAlign, viewport/window origins,
  SaveDC/RestoreDC, GetDeviceCaps.
* **Desktop**: wallpaper (gradient with two soft "portal" rings), title bars
  with icon, title and minimise/maximise/close (close turns red), drag to move,
  drag a border or corner to resize, double-click the title to maximise,
  rounded corners and shadows, taskbar with a centred Start button and one
  button per window (click to activate/minimise), clock, Start menu listing the
  GUI programs plus Console / Restart / Shut down, the Windows key, Alt+F4.

Not yet: menus (CreateMenu & co. return NULL/TRUE so programs keep running),
dialog templates from resources (DialogBox), resources in general (LoadIcon /
LoadBitmap from the program's .rsrc), the system clipboard, cross-thread
SendMessage that waits for the result, non-rectangular regions, 24-bit DIB
sections, TrueType text, keyboard layouts other than US, Unicode beyond ASCII
in the font.

## Mouse

`drivers/input/ps2mouse.c` drives the i8042 auxiliary port: QEMU's default
mouse, **VirtualBox with "Pointing Device: PS/2 Mouse"** (System settings), and
most PCs through the firmware's USB legacy emulation. VirtualBox's default "USB
Tablet" and QEMU's `-device usb-tablet` need the USB HID driver (later).

## Tests

`core/tests/gui/run.sh` copies `core/` to a scratch folder (default
`/tmp/gui-build`), applies the core-side integration there with `hookup.py`,
builds everything plus the test programs, makes a disk image whose STARTUP.TXT
says `desktop`, and runs `gui-test.py`, which uses the desktop through QEMU's
monitor: paced relative PS/2 mouse moves (verified against the pointer in
screenshots), clicks, drags, the wheel, `sendkey`, `screendump` -> PNG, and the
serial log (`GUITEST ...` lines from the programs, `[gui] ...` lines from the
window manager). It checks pixels and log lines and prints PASS/FAIL.

| Program | What it checks |
| --- | --- |
| `ghello.c` | window, painting (FillRect, Ellipse with pen and brush, TextOut, big DrawText), drag the title bar, resize from the corner, hover and click the close button, program exit |
| `gbutton.c` | STATIC, EDIT (typing with the PS/2 keyboard, EN_CHANGE), auto check box, default push button -> WM_COMMAND -> SetWindowText on the label, IsDialogMessage, Alt+F4 |
| `gclock.c` | WM_TIMER, double buffering through a memory DC and BitBlt, a large fixed-pitch font |
| `gpaint.c` | 32-bit DIB section written by the program, mouse drawing with capture, WM_MOUSEWHEEL, GetPixel on a memory DC |
| `gmsgbox.c` | MessageBoxW (Yes/No, question icon, Enter = default button) and MessageBoxA (OK, information icon, clicked) |
| `gnotepad.c` | Notepad-like: multi-line EDIT filling the window (WM_SIZE + MoveWindow), fixed-pitch font, typing with Enter, maximise button, close while maximised |
| `gmines.c` | Minesweeper-like: GDI-painted grid (raised cells, numbers, Polygon flags, Ellipse mines), left click flood-fill, right click flag, hand cursor |

At the end the driver measures idle cost (Ctrl+Alt+P prints composition
statistics), closes the windows and shuts the machine down from the Start menu.
Result without KVM: 44 checks pass, on 1 and on 4 CPUs (`QEMU_EXTRA="-smp 4"`);
build about 90 s, desktop run about 2 minutes. With only the clock window
changing, 5 s cost 5 frames, 299 Kpixels and about 9 ms of GUI-thread work;
with nothing changing, nothing is composed and both GUI threads sleep.

## What we need from kapi.h

Used today, all in kapi.h v1: `fb_get`, `con_release_screen`, `input_wait` /
`input_poll` / `input_push`, `kmalloc`/`kzalloc`/`kfree`, `kevent_*`,
`kthread_create`, `spin_lock`, `tick_ms`, `filetime_now`, `irq_register_isa`,
`ksyscall_register`, `user_ok`, `current_pid`/`current_tid`, `KAPI_DRIVER`,
`USER_DLL` (user.h).

Wanted (proposed as KAPI v1.1; `tests/gui/hookup.py` implements them in the
scratch copy, and the GUI uses them when kapi.h defines the macros):

1. `kapi_on_thread_exit(fn)` (`KAPI_THREAD_EXIT_HOOK`): called in the ending
   thread before its address space goes, with `(tid, pid, last_in_process)`.
   Without it windows of ended programs disappear within 2 s (sweep), but
   per-thread cleanup does not happen.
2. `kapi_shell_command(name, help, fn)` (`KAPI_SHELL_COMMANDS`): the `desktop`
   command.
3. `kapi_process_start(cmdline)` and `kapi_power(shutdown)`
   (`KAPI_PROCESS_START`): Start menu programs, Restart and Shut down. Until
   then `kglue.h` declares `process_create`, `kobj_unref`, `sys_reset` itself.
4. Later: an app list for the Start menu (today `fs_list_dir`/`fs_find` of the
   RAM disk, declared in `kglue.h`), a way to map kernel pages into a process
   (to share window surfaces with user mode for faster drawing), and the
   mouse/keyboard events of a USB HID driver in the same input queue.

## Integration (core-side changes)

`tests/gui/hookup.py` applies exactly these to a copy of the tree; apply them
to the real `core/src` to switch the GUI on. build.sh needs no change (it
already builds `drivers/*`, `win32/*/kernel` and `win32/*/user`).

1. `src/kapi.h`, before `/* ---- system call extension (stable) ---`: add the
   four declarations and their macros (`KAPI_THREAD_EXIT_HOOK`,
   `KAPI_SHELL_COMMANDS`, `KAPI_PROCESS_START`; see hookup.py for the text).
2. `src/process.c`:
   * `if (is_exe && nt->oh.Subsystem != 3) {` ->
     `if (is_exe && nt->oh.Subsystem != 3 && nt->oh.Subsystem != 2) {`
   * add `kapi_on_thread_exit` (an array of up to 8 hooks) and
     `kapi_process_start` (process_create + kobj_unref, returns the pid);
   * in `process_thread_exited`, after the `spin_unlock_irqrestore(&proc_lock, f);`
     that follows `int last = ...`: call every hook with `(t->tid, p->pid, last)`.
3. `src/keyboard.c`:
   * in `kbd_irq`: read the status first and `break` when bit 5 (mouse byte)
     is set, instead of reading and dropping the byte - the mouse driver's
     IRQ 12 handler reads it;
   * `if (typed) con_input_push((u8)typed);` ->
     `if (typed && !con_screen_released()) con_input_push((u8)typed);`
     (otherwise typing in a window also types into the shell).
4. `src/console.c`: `int con_screen_released(void) { return fb_released; }`;
   `src/core.h`: its declaration.
5. `src/main.c`: `kapi_shell_command` (a table of up to 16 commands, looked up
   in `shell_exec` before `run_program`) and `kapi_power` (`sys_reset`).
6. `src/user/msvcrt.c`: `_ismbblead` and `_ismbbtrail` (return 0) - mingw's
   `WinMainCRTStartup` calls `_ismbblead`, so every `-mwindows` program needs it.
7. Recommended in `src/user/kernel32.c` for GUI programs (not needed by the
   tests): `MulDiv`, `lstrlenW`/`lstrlenA`, `lstrcpyW`, `lstrcmpiW`.
8. `test.sh`: optionally run `tests/gui/run.sh` (about 4 minutes without KVM), e.g.
   `if [ "${GUI_TESTS:-0}" = 1 ]; then tests/gui/run.sh || fail=1; fi` before the summary.
   run.sh works before and after the integration (hookup.py skips changes that are already there).

## Next

USB HID (xHCI) mouse/keyboard and tablet (absolute pointer), menus and
resources (dialog templates, icons, bitmaps), comctl32 (list view, tree view,
toolbar, status bar, progress bar) and common dialogs (open/save, colour,
font), a system clipboard, scalable TrueType text with anti-aliasing (and
Unicode beyond ASCII), cross-thread SendMessage with replies, sharing window
surfaces with user mode to cut system calls, a GPU path (virtio-gpu, then real
drivers) for composition.
