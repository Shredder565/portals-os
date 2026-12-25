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
| `shared/w32.h` | Win32 types and constants (x64 layouts), the theme colours, system call numbers 0x1000-0x10D4 and their argument structures | both |
| `kernel/kglue.h` | Everything taken from the rest of the core (kapi.h, plus the few things kapi.h does not have yet) | kernel |
| `kernel/gfx.c` | Software drawing on 32-bit surfaces: fills, anti-aliased rounded rectangles/circles/lines, ellipses, blits, stretching, text (TrueType through font.c; the 8x16 bitmap font in 1x-4x, 2x/4x smoothed with EPX, as the fallback), icons, mouse pointers | kernel |
| `kernel/wm.c` | Window manager and compositor: z-order, frames, title bar buttons, move/resize, focus, taskbar, Start menu, toasts, caret, pointer; the `gui-input` and `gui-compose` threads | kernel |
| `kernel/win32k.c` | Window objects, classes, per-thread message queues, timers, painting (update regions), focus/activation, the user32 system calls | kernel |
| `kernel/region.c`, `kernel/region.h` | Regions as lists of rectangles: combining, moving, hit tests; clip and update regions, window regions (tests: `tests/gui/regiontest.c` on the host) | kernel (+ host) |
| `kernel/usermisc.c` | Layered windows with their own pixels, the pointer (position, clipping, pictures), window placement, WM_NCCALCSIZE frames, moving and sizing begun by a program | kernel |
| `kernel/gdi.c` | DCs, pens, brushes, fonts, bitmaps, DIB sections, regions, all drawing, the gdi32 system calls | kernel |
| `font/ttf.c`, `font/ttf.h` | Our own TrueType reader and anti-aliased rasteriser (freestanding; also built on the host by `tests/gui/font/ttftest.c`) | kernel (+ host) |
| `font/bidi.c`, `font/uctab.h`, `font/mkuctab.py` | The Unicode Bidirectional Algorithm (UAX #9) and the character properties it, joining and composition need (Unicode 15.1, generated from Debian's `unicode-data`) | kernel (+ host) |
| `font/shape.c`, `font/shape.h` | Our own OpenType shaping (GSUB, GPOS, GDEF) for Arabic, Hebrew and combining marks | kernel (+ host) |
| `kernel/textlay.h` | Laying out a line that needs either (part of font.c): levels, runs, faces, glyph positions, caret edges; `NR_TextLayout` | kernel |
| `font/mkfonts.py` | The fonts shipped in `C:\PORTALS\FONTS`, copied from the build host's packages (permissive licences only) | build |
| `kernel/font.c` | TrueType faces from `C:\PORTALS\FONTS`, face matching and substitutes, the glyph cache, text drawing/measuring (UTF-16, surrogate pairs, fallback), `NR_Font` | kernel |
| `kernel/clipbrd.c` | The clipboard object (formats, owner, sequence number, delayed rendering, listeners/viewers, registered names) and the drag and drop broker between processes | kernel |
| `user/clipbrd.c` | user32's clipboard API, RegisterWindowMessage, DragDetect, WM_DROPFILES / WM_PORTALS_DRAG glue | ring 3 |
| `user/fonts.c` | EnumFontFamilies(Ex), AddFontResource(Ex), RemoveFontResource(Ex), GetKerningPairs, the FontSubstitutes registry key | ring 3 |
| `user/user32.c` | user32.dll inside portals.dll: window procedures (ANSI/Unicode), the message loop, DefWindowProc, Create/DestroyWindow message sequence, dialog keys, wsprintf, RECT helpers | ring 3 |
| `user/gdi32.c` | gdi32.dll (and msimg32 TransparentBlt): packs calls into system calls; DIB section pixels in the program's memory | ring 3 |
| `user/controls.c` | Built-in classes BUTTON, STATIC (also SS_ICON / SS_BITMAP from resources), EDIT; MessageBox | ring 3 |
| `user/controls2.c` | Built-in classes ListBox, ComboBox (+ ComboLBox), ScrollBar; the standard scroll bars' API and tracking loop | ring 3 |
| `user/image.c` | Icons, cursors and bitmaps from resources and files (LoadIcon/Cursor/Bitmap/Image, CreateIconFromResourceEx, DrawIconEx of them) | ring 3 |
| `user/png.c`, `user/png.h` | The PNG reader for icons (`tests/gui/pngtest.py`) | ring 3 (+ host) |
| `user/gdix.c`, `user/gdimore.c`, `user/winmore.c`, `user/display.c` | Paths, transforms, more bitmap calls; imm32 and other small DLLs; the less used user32 functions; monitors, display modes, DPI | ring 3 |
| `user/menu.c` | Menus: objects, menu bars (drawn by wm.c, NR_MenuBar), popup menus and the menu loop, TrackPopupMenu, LoadMenu (MENU/MENUEX), accelerators | ring 3 |
| `user/dialog.c` | Dialog boxes from DLGTEMPLATE(EX): DialogBoxParam, CreateDialogParam, EndDialog, DefDlgProc, dialog units | ring 3 |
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

**Shared window surfaces** (graphics milestone 2, `kernel/share.c`). A window
can own two *present buffers* of its client area's size: kernel pages that are
also mapped into the owning process. opengl32.dll, d3d9.dll and d3d11.dll
render straight into the one that is not shown and *flip*
(`NR_Surface` behind gdi32's `GdiSurfaceCreate` / `GdiSurfaceFlip` /
`GdiSurfaceFree`): the compositor then reads the client area of that window
from the buffer instead of the window's surface (`share_compose`, called from
`compose_rect`) - `SwapBuffers` / `Present` copy nothing. Rules: only a
top-level window without child windows that is not layered is composed this
way; otherwise the flip copies the buffer into the window's surface in the
kernel (what `SetDIBitsToDevice` did before). The window's own surface keeps
the last *copied* frame (that is what `BitBlt` from the window DC reads); the
shown buffer is copied into it when the buffer is freed or the window gains a
child. The rounded bottom corners come from the surface, so a flip copies
those two 12x12 pixel squares. The pages belong to share.c, never to the
process (they are mapped as view pages: `VirtualFree` and process exit do not
free them); `GdiSurfaceFree` unmaps (with TLB shoot-down) and frees one; the
buffers of a destroyed window stay mapped until the program frees them or its
process ends, so a program that renders one more frame after `DestroyWindow`
does not fault.

**Display drivers** (graphics milestone 1, `core/drivers/gpu/README.md`). The
screen is `display_primary()` of the kapi.h displays: virtio-gpu, QEMU std
VGA / VirtualBox (Bochs DISPI), VMware SVGA II, or the firmware's GOP
framebuffer. The dirty rectangles go to the driver's `present()` (damage
flush; on virtio-gpu the desktop is composed straight into the device's RAM
framebuffer), the pointer uses the hardware cursor plane when there is one
(a mouse move redraws nothing; `mode cursor sw` turns it off), and the
resolution can change at runtime: `kernel/display.c` (system call
`NR_Display` behind `ChangeDisplaySettingsExW` / `EnumDisplaySettingsW` /
`EnumDisplayDevicesW` in `user/display.c`; shell commands `mode` and
`gfxbench`) calls `wm_set_display_mode()`, which rebuilds the back buffer and
wallpaper, re-lays out the taskbar, maximised and off-screen windows and
posts WM_DISPLAYCHANGE. The firmware's mode comes back when the desktop
gives the screen to the text console.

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
  multi-line, selection, the system clipboard: Ctrl+C/X/V/A, Shift+Del/Ins,
  Ctrl+Ins and the right-click menu Undo/Cut/Copy/Paste/Delete/Select all,
  Unicode with surrogate pairs as one caret step, password, read-only,
  number, case styles, EM_* messages, WS_VSCROLL/WS_HSCROLL scroll bars,
  EM_LINESCROLL), MessageBox(A/W/Ex/Indirect) with icons and all standard
  button sets. **ListBox** (single, multiple and extended selection, sorted,
  item data, owner-drawn fixed-height items, LB_* messages, LBN_*
  notifications, keyboard, wheel, its own vertical scroll bar), **ComboBox**
  (simple, drop-down, drop-down list; CB_* and CBN_*; the drop-down list is a
  popup ComboLBox run by a small modal loop like menus), **ScrollBar**
  (SBS_HORZ/VERT, SBM_*). SendMessageA converts list/combo box strings
  (UTF-8). The common controls are in `../comctl32` (see `../ole32/README.md`).
* **Scroll bars**: WS_VSCROLL / WS_HSCROLL on any window reserve SB_SIZE (17)
  pixels inside the border (`nc_metrics`); the kernel keeps their state
  (`NR_ScrollBar`) and draws them in the non-client area (light track, small
  arrows, rounded thumb); a click comes as WM_NCLBUTTONDOWN(HTVSCROLL/
  HTHSCROLL) and DefWindowProc runs the tracking loop (arrows and page areas
  repeat while held, the thumb sends SB_THUMBTRACK / SB_THUMBPOSITION).
  SetScrollInfo / GetScrollInfo / SetScrollPos / SetScrollRange /
  ShowScrollBar / EnableScrollBar / GetScrollBarInfo; a scroll bar that is
  not needed is hidden (or shown disabled with SIF_DISABLENOSCROLL).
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
  calc rect, end ellipsis, & prefixes), GetTextExtentPoint32,
  GetTextExtentExPoint, GetTextMetrics, GetCharWidth32, GetTextFace,
  EnumFontFamilies(Ex), AddFontResource(Ex), GetKerningPairs,
  SetTextColor/SetBkColor/SetBkMode/SetTextAlign, viewport/window origins,
  SaveDC/RestoreDC, GetDeviceCaps. Text is TrueType, anti-aliased and
  Unicode (see "Text" below).
* **Clipboard and drag and drop**: see the section below.
* **Desktop**: wallpaper (gradient with two soft "portal" rings), title bars
  with icon, title and minimise/maximise/close (close turns red), drag to move,
  drag a border or corner to resize, double-click the title to maximise,
  rounded corners and shadows, taskbar with a centred Start button and one
  button per window (click to activate/minimise), clock, Start menu listing the
  GUI programs plus Console / Restart / Shut down, the Windows key, Alt+F4.

* **Resources** (with `src/user/rsrc.c`): icons and cursors from RT_GROUP_ICON /
  RT_GROUP_CURSOR (best size, 1/4/8/24/32-bit with masks or alpha; drawn by
  DrawIconEx in user mode: read back, blend, write), bitmaps (LoadBitmap,
  LoadImage, also LR_LOADFROMFILE .bmp/.ico/.cur), string tables (LoadString).
* **Menus**: CreateMenu/CreatePopupMenu, Append/Insert/Modify/Remove/DeleteMenu,
  Get/SetMenuItemInfo, Check/EnableMenuItem, CheckMenuRadioItem, LoadMenu(Indirect)
  for MENU and MENUEX resources, SetMenu/GetMenu/DrawMenuBar (also hMenu of
  CreateWindowEx and the class's lpszMenuName). The window manager draws the
  bar under the caption (`NR_MenuBar` gives it the item texts; the client
  area shrinks by MENUBAR_H) and reports clicks as WM_NCLBUTTONDOWN(HTMENU);
  menu.c runs the menu loop with the mouse captured: popups (class #32768)
  with check marks, radio marks, shortcuts after a tab, submenus, separators,
  grayed items; hover, click, Esc, arrows, Enter; WM_INITMENU,
  WM_INITMENUPOPUP, WM_MENUSELECT, WM_COMMAND. TrackPopupMenu(Ex) with
  alignment and TPM_RETURNCMD. Accelerators: LoadAccelerators,
  CreateAcceleratorTable, TranslateAccelerator.
* **Dialogs**: DialogBoxParam/Indirect, CreateDialogParam/Indirect (A/W) from
  DLGTEMPLATE and DLGTEMPLATEEX: dialog units from our font, DS_CENTER,
  the template's menu and class, controls by atom or class name, SS_ICON and
  SS_BITMAP images, LISTBOX/COMBOBOX/SCROLLBAR and the common controls by
  class name, WM_INITDIALOG (focus to the first tab stop unless the
  procedure sets it), DefDlgProc with DWLP_MSGRESULT/DWLP_DLGPROC, modal loop
  with IsDialogMessage, EndDialog, MapDialogRect, GetDialogBaseUnits.

* **OpenGL**: gdi32's `ChoosePixelFormat`, `DescribePixelFormat`, `SetPixelFormat`,
  `GetPixelFormat` and `SwapBuffers` forward to `opengl32.dll` (`../opengl`,
  see its README), which presents a frame with `SetDIBitsToDevice`; user32 has
  `WindowFromDC` (`NR_ObjInfo` op 2) so the pixel format and the buffers can
  belong to the window.

Not yet: Alt/F10 keyboard access to menu bars, variable-height owner-drawn
list items, multi-column list boxes, LB_DIR, hover effects on the standard
scroll bars, owner-drawn
menu items, the system menu, PNG icons, resource icons in title bars and the
taskbar (the window manager draws its own), cross-thread
SendMessage that waits for the result, non-rectangular regions, 24-bit DIB
sections, keyboard layouts other than US (so no typing of non-ASCII text:
it comes in by the clipboard, drag and drop or the program), complex
text (see "Text").

## Text: TrueType fonts and Unicode

**The rasteriser** (`font/ttf.c`, ours, about 600 lines, no FreeType): TrueType
fonts with glyf outlines (`.ttf`, faces of a `.ttc`): cmap formats 4 and 12
(the BMP and the supplementary planes), head/hhea/maxp/OS/2/post/name,
hmtx, loca + glyf with composite glyphs (offsets, scale, x/y scale, 2x2,
SCALED_COMPONENT_OFFSET), the kern table (format 0). Quadratic Beziers are
flattened adaptively into lines and drawn by an exact-area coverage
rasteriser (signed area accumulation as in font-rs / stb_truetype 2) into
8-bit coverage: grayscale anti-aliasing, **no hinting**. Synthetic bold
(the coverage widened by about em/24, at least 1 px; the advance grows like
GDI's) and oblique (shear 0.2) for faces without those styles. Every read
of the file is bounds-checked. Not supported: CFF (`OTTO`) outlines, hinting
bytecode, colour and variable fonts.

**Fonts** (`font/mkfonts.py`, called by `build.sh`; `C:\PORTALS\FONTS` in the
images, about 1.6 MB): LiberationSans-Regular and -Bold (SIL OFL 1.1; the
UI face), DejaVuSansMono (Bitstream Vera licence; monospace, and symbols
such as U+2713), NotoSansCJKjp-Subset (SIL OFL 1.1; kana, CJK punctuation,
full-width forms and about 1100 common kanji/hanzi of Noto Sans CJK JP,
converted from CFF to TrueType quadratics with fontTools at build time,
renamed as the OFL asks), DejaVuSans-ArabicHebrew (70 KB, Bitstream Vera
licence: Arabic, Hebrew, ASCII and marks of DejaVu Sans with its layout
tables, a subset made at build time). Licence texts are copied next to them. They come
from the build host's packages (`fonts-liberation2`, `fonts-dejavu-core`,
`fonts-noto-cjk`, `python3-fonttools` for the subset); without them the
GUI keeps its bitmap font. Liberation 1.x (GPL + font exception) is
refused.

**In the kernel** (`kernel/font.c`): the `gui-fonts` thread loads every
`.ttf`/`.ttc` of `C:\PORTALS\FONTS` when the boot volume is there (the
`desktop` command waits for it, up to 15 s); `AddFontResourceEx` adds more
(`RemoveFontResourceEx` hides them). A `gfont` (a LOGFONT's face name,
height, weight, italic) resolves to an instance - face, pixel size,
synthetic bold/italic - cached in the request until the font set changes.
Face names go through **font substitutes**: built-in defaults ("Segoe UI",
"Segoe UI Variable", "Arial", "Tahoma", "MS Shell Dlg", "Microsoft Sans
Serif", "Verdana", "Calibri", "Times New Roman"... -> Liberation Sans;
"Courier New", "Consolas", "Lucida Console", "Cascadia Mono" -> DejaVu Sans
Mono; "MS Gothic", "Meiryo", "Yu Gothic", "SimSun", "Microsoft YaHei" -> the
CJK subset) plus `HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\FontSubstitutes`
(gdi32 fills in missing defaults and hands the key to the kernel when a
program first creates a font; chains like "MS Shell Dlg" -> "Microsoft
Sans Serif" -> Liberation Sans are followed) and `...\Fonts` gets one entry
per loaded face. lfHeight < 0 is the em size in pixels, > 0 the cell
height (usWinAscent + usWinDescent), 0 the UI size (13 px em). Metrics
like GDI's: tmAscent/tmDescent from usWinAscent/usWinDescent,
tmInternalLeading = height - em, integer advances round(advance x size /
unitsPerEm) (FreeType gives the same for > 98 % of the glyphs we tested).
Glyph bitmaps are cached (hash table, 6 MB, flushed when full). Text is
blended with a slight gamma boost for dark text on light ground.

**Unicode**: strings are UTF-16; surrogate pairs are one code point
(drawing, measuring, `GetTextExtentExPoint`'s fit, the EDIT caret,
DrawText's word wrap never splits them). A code point the face lacks is
taken from the **fallback** faces (UI sans, then mono/symbols, then CJK,
then any other); if none has it, the face's .notdef box is drawn.
TextOut does not apply kerning (like GDI; `GetKerningPairs` reports the
kern table).

**Complex text** (`font/bidi.c`, `font/shape.c`, `kernel/textlay.h`): a line
with right-to-left letters, combining marks or direction controls leaves the
direct path (`w32_text_complex` in `shared/w32.h` decides) and is laid out as a
whole: bidirectional levels, runs of one level, face and script, shaping,
reordering, positions. `TextOut`, `ExtTextOut`, `DrawText`,
`GetTextExtentPoint32`, `GetTextExtentExPoint`, the controls, menus, title
bars and the taskbar all go through it; the last 12 layouts are cached.
- Bidi: the complete UAX #9 with isolates and paired brackets; all 770,241
  cases of Unicode's `BidiTest.txt` and 91,707 of `BidiCharacterTest.txt`.
- Shaping: joining forms, lam-alef, contextual and required ligatures, cursive
  attachment, mark-to-base/ligature/mark, canonical composition; every lookup
  type of GSUB and GPOS. `tests/gui/font/shapetest.py` compares glyphs,
  clusters and positions with HarfBuzz (no difference in about 5,000 texts in
  DejaVu Sans, Liberation Sans, our subset and Amiri) and feeds it damaged
  tables under AddressSanitizer.
- A right-to-left paragraph: `ETO_RTLREADING`, `TA_RTLREADING`,
  `DT_RTLREADING`, `WS_EX_RTLREADING` (title bars, BUTTON, STATIC, EDIT,
  ListBox, ComboBox). Without them the base direction is left to right, as on
  Windows. `ExtTextOut` takes `lpDx` and `ETO_GLYPH_INDEX`.
- EDIT: the caret, hit testing and selection follow the layout; Left and Right
  move over the character that stands there; Delete takes a letter with its
  marks, Backspace the last mark. `ES_RIGHT`, `ES_CENTER`, `WS_EX_RIGHT`,
  `EM_POSFROMCHAR` and `EM_CHARFROMPOS` work.
- `usp10.dll` (Uniscribe) is in `win32/usp10`.
- Not done: scripts that need reordering (Devanagari and the other Indic ones,
  Khmer, Myanmar, Thai/Lao mark handling), `WS_EX_LAYOUTRTL` mirroring,
  kerning and optional ligatures for Latin, vertical text, national digits,
  Arabic in fonts without GSUB, language-specific forms (`locl` of Urdu...).

The window manager's title bars, taskbar, Start menu, toasts and icon
letters, the menus and every control draw with the same TrueType faces
("Segoe UI" 13 px); the bitmap font remains the fallback.

## Clipboard and drag and drop

**The clipboard** is one kernel object (`kernel/clipbrd.c`, system call
`NR_Clipboard`): formats with their bytes (copied out of the program that
sets them), the owner window, the window/thread that has it open, a
sequence number, registered format names (0xC100..., shared with
`RegisterWindowMessage`), listeners and viewers. user32 (`user/clipbrd.c`):
`OpenClipboard`, `CloseClipboard`, `EmptyClipboard`, `SetClipboardData`,
`GetClipboardData` (a new HGLOBAL of the reader, valid until the clipboard
changes), `IsClipboardFormatAvailable`, `EnumClipboardFormats`,
`CountClipboardFormats`, `GetPriorityClipboardFormat`,
`GetClipboardSequenceNumber`, `GetClipboardOwner`, `GetOpenClipboardWindow`,
`RegisterClipboardFormat(A/W)`, `GetClipboardFormatName(A/W)`,
`AddClipboardFormatListener` / `RemoveClipboardFormatListener`
(WM_CLIPBOARDUPDATE), `SetClipboardViewer` / `ChangeClipboardChain`
(WM_DRAWCLIPBOARD to every viewer; the chain is not walked). Formats are
synthesized as on Windows: CF_UNICODETEXT <-> CF_TEXT <-> CF_OEMTEXT
(through kernel32's code pages: the ANSI and OEM code pages are UTF-8 on
Portals, so CF_TEXT of "Grüße ✓ 日本" is its UTF-8 bytes), CF_LOCALE, and
CF_BITMAP <-> CF_DIB (a CF_BITMAP is stored as a 32-bit CF_DIB, so any
process can read it, and comes back as a bitmap of the reader). Delayed
rendering: `SetClipboardData(fmt, NULL)`; a reader in another thread makes
the kernel send WM_RENDERFORMAT to the owner and wait (3 s) for its
`SetClipboardData`; for the owner's own thread user32 sends it directly.
WM_RENDERALLFORMATS goes to the owner before its window is destroyed,
WM_DESTROYCLIPBOARD when the clipboard is emptied; delayed formats nobody
rendered go with the owner's window. `GlobalAlloc` & co. are kernel32's
(fixed memory: the handle is the pointer; `GlobalSize` is exact).

**Drag and drop** (`../ole32/user/oledd.c`, `../shell32/user/drop.c`, the
broker in `kernel/clipbrd.c`, system call `NR_DragDrop`): `DoDragDrop`
runs a modal loop with the mouse captured by a hidden window, asks the
IDropSource (`QueryContinueDrag`, `GiveFeedback`), finds the target under
the pointer (the window or its nearest ancestor with a drop target, from
`RegisterDragDrop`'s "OleDropTargetInterface" property) and calls
`DragEnter`/`DragOver`/`DragLeave`/`Drop`. A target in the same process is
called directly; for one in another process the source's HGLOBAL formats
are copied to the kernel when the drag starts, the broker sends
WM_PORTALS_DRAG to the target's thread and waits for its DROPEFFECT, and
the target's ole32 hands its IDropTarget a data object that reads the
formats back. A window with WS_EX_ACCEPTFILES (`DragAcceptFiles`) and no
drop target gets **WM_DROPFILES** with an HDROP of its own process
(`DragQueryFile(A/W)`, `DragQueryPoint`, `DragFinish`). The **drag image**
is a label drawn by the window manager next to the pointer (the first
file's name or the start of the text; accent-coloured while a target
accepts). `DragDetect` waits for the pointer to leave the SM_CXDRAG box.
The **OLE clipboard** (`OleSetClipboard`, `OleGetClipboard`,
`OleFlushClipboard`, `OleIsCurrentClipboard`) puts an IDataObject's
formats on the clipboard at once (no delayed rendering through a hidden
window) and returns the same object to its own process, a copy of the
clipboard to others. `SHCreateDataObject`, `SHCreateStdEnumFmtEtc` and
`ReleaseStgMedium` are there for programs that build their own data.
Not yet: bitmap drag images (IDragSourceHelper), IStream/IStorage/file
media across processes (only HGLOBAL formats travel), dragging from the
Open/Save dialog's list (comdlg32). The file manager that drags and
accepts files is `core/apps/explorer`.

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
| `gres.c` + `gres.rc` | Resources (windres; `mkres.py` draws the icon and bitmap): string table, VERSIONINFO, icon and bitmap controls, the dialog template opened with DialogBoxParam, its menu bar: Options > Say hello -> WM_COMMAND, typing a name, ticking a box, OK -> EndDialog |
| `gcontrols.c` + `gcontrols.rc` | ListBox (click, its scroll bar), ComboBox drop-down (ANSI strings), ScrollBar control, EDIT with WS_VSCROLL, progress bar, trackbar, up-down with buddy, tab control, list view (click, header sort), tree view (expand, select), status bar, tooltip; F2: a DIALOGEX with LISTBOX/COMBOBOX/SCROLLBAR/progress |
| `gfiledlg.c` | GetSaveFileNameW (Documents in the navigation pane, a typed name, default extension, file written), the overwrite prompt, GetOpenFileNameA, TaskDialogIndirect, ChooseColor |
| `gtext.c` | TrueType text: faces through the substitutes, real and synthetic bold/italic, underline/strike-out, Unicode (Latin-1, U+2713, CJK from the fallback face, a surrogate pair), DrawText wrapping, metrics, extents, GetKerningPairs, EnumFontFamiliesEx, AddFontResourceEx, the FontSubstitutes key; anti-aliasing checked on screen |
| `gclip.c` | Started twice (A and B): EDIT Ctrl+A/C in A, Ctrl+V in B ("Grüße ✓ 日本 𝙰"), CF_UNICODETEXT <-> CF_TEXT/CF_OEMTEXT, CF_LOCALE, a registered format, CF_BITMAP <-> CF_DIB, delayed rendering across processes (WM_RENDERFORMAT), WM_CLIPBOARDUPDATE, OleSetClipboard / OleGetClipboard / OleFlushClipboard, the EDIT right-click menu (Select All, Cut, Paste) |
| `gdrags.c`, `gdropt.c` | Two processes: a file list that drags with DoDragDrop (its own IDataObject/IDropSource) onto an OLE drop target and a DragAcceptFiles window in the other process (WM_DROPFILES), onto a target in its own process, and onto the desktop (cancelled); the drag image |
| `font/ttftest.c`, `font/ttftest.py` | Host unit test of `font/ttf.c` (run first by `run.sh`): glyph indexes and advance widths against fontTools exactly, pixel advances against FreeType (Pillow), coverage sums and bitmap sizes against FreeType's, kerning pairs; `/tmp/ttftest-compare.png` shows ours next to FreeType's |

At the end the driver measures idle cost (Ctrl+Alt+P prints composition
statistics), closes the windows and shuts the machine down from the Start menu.
Result without KVM: 132 checks pass (42 of them for the controls and common dialogs,
33 for text, the clipboard and drag and drop: `GUI_ONLY=fonts,clipboard,dragdrop tests/gui/run.sh`
runs only those, in about 100 s; the 44 oldest also on 4 CPUs, `QEMU_EXTRA="-smp 4"`);
build about 90 s, desktop run about 5 minutes. With only the clock window
changing, 5 s cost 5 frames, 299 Kpixels and about 9 ms of GUI-thread work;
with nothing changing, nothing is composed and both GUI threads sleep.

## What we need from kapi.h

Used today, all in kapi.h v1: `fb_get`, `con_release_screen`, `input_wait` /
`input_poll` / `input_push`, `kmalloc`/`kzalloc`/`kfree`, `kevent_*`,
`kthread_create`, `spin_lock`, `tick_ms`, `filetime_now`, `irq_register_isa`,
`ksyscall_register`, `user_ok`, `current_pid`/`current_tid`, `KAPI_DRIVER`,
`USER_DLL` (user.h). Not from kapi.h: `vfs_open` / `vfs_read` / `vfs_opendir` /
`vfs_readdir` of `fs/vfs.h` (declared in `kernel/font.c`, so a change in
progress in `fs/` cannot keep the GUI from compiling) to read the fonts.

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
   (`kapi_map_user(phys, pages)` / `kapi_unmap_user`: share.c shares window
   surfaces with user mode through `uvm_alloc(MEM_MAPPED)` + `uvm_view_set` +
   `uvm_free` of src/mm.c, declared in `kglue.h` until then), and the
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
7. `MulDiv`, `lstrlenW`/`lstrlenA`, `lstrcpyW`, `lstrcmpiW` and the other `lstr*`
   functions GUI programs use are in `win32/shell32/user/lstr.c` (added to
   kernel32.dll with `USER_DLL`).
8. `test.sh`: optionally run `tests/gui/run.sh` (about 4 minutes without KVM), e.g.
   `if [ "${GUI_TESTS:-0}" = 1 ]; then tests/gui/run.sh || fail=1; fi` before the summary.
   run.sh works before and after the integration (hookup.py skips changes that are already there).

## Painting order

A thread's windows get WM_PAINT parents first, then the children from the top of the z-order down. A child without
`WS_CLIPSIBLINGS` that lies below another therefore paints over it, as on Windows: setup programs lay a page over
the parts of their window that way, group boxes come after the controls in them.

## Next

MDI (`MDICLIENT`), formatting in the rich edit control, the system image list, sharing window
surfaces with user mode to cut system calls, a GPU path (virtio-gpu, then real
drivers) for composition. For text: the scripts that need
reordering (Indic, Khmer, Myanmar), `GetCharacterPlacement`, keyboard layouts and an input method
for typing non-ASCII text, ClearType-like subpixel rendering (with the
display's subpixel order) and light vertical hinting for crisper small text, and
CFF/OpenType outlines (the whole Noto CJK instead of a subset).
