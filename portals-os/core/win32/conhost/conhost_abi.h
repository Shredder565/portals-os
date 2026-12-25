/*
 * conhost_abi.h - console sessions: the interface between a console host
 * program (core/shell/console: terminal.exe, a terminal window), the kernel
 * (kernel/conhost.c) and kernel32's console API (user/conapi.c).
 *
 * One system call, CONHOST_SYS (op, a, b, c, d). A host creates a session;
 * the programs it starts (and their children) are attached to it: what they
 * write (stdout/stderr, WriteConsole: bytes in UTF-8, with VT sequences)
 * goes to the host through CH_READ, what they read (ReadConsole, fgets:
 * whole lines) comes from the host's CH_INPUT. A process that is in no
 * session uses the kernel console as before.
 */
#ifndef PORTALS_CONHOST_ABI_H
#define PORTALS_CONHOST_ABI_H

#define CONHOST_SYS 0x1E00
enum { CH_CREATE,       /* (cols, rows) -> session id (> 0), 0 on failure: the caller becomes its host */
       CH_CLOSE,        /* (id) */
       CH_READ,         /* (id, buf, max, timeout ms) -> bytes of output taken (0: timeout), ~0: no such session */
       CH_INPUT,        /* (id, buf, n) -> 1: typed input for the programs (a line ends with \n) */
       CH_RESIZE,       /* (id, cols, rows) */
       CH_CTRL,         /* (id, event 0 Ctrl+C / 1 Ctrl+Break) -> number of programs ended */
       CH_CLIENTS,      /* (id) -> number of live programs attached (the host not counted) */
       CH_ATTACH,       /* (id, pid): attach a running process (AllocConsole of a GUI program); (0, pid): AttachConsole to pid's session */
       CH_DETACH,       /* (): FreeConsole of the caller */
       CH_MINE,         /* () -> the caller's session id, 0 if it uses the kernel console */
       CH_WINDOW,       /* (id, set, hwnd) -> the host's window (GetConsoleWindow); id 0: the caller's session */
       CH_TITLE,        /* (set, wchar *buf, n): the caller's session title (SetConsoleTitle); the host reads its own with (2, buf, n, id) */
       CH_CURSOR,       /* (id, set, x | y << 16, bytes of output processed so far): the host reports the cursor for GetConsoleScreenBufferInfo,
                           which waits until the host is up to date with what the program wrote */
       CH_WAITING,      /* (id) -> bit 0: a program is blocked reading a line; bit 1: a program reads single keys (send them at once, no
                           editing or echo: VT sequences for the arrows...); bit 2: Ctrl+C is one of them */
       CH_EVENT };      /* (event, pid or 0): GenerateConsoleCtrlEvent - the handlers of the caller's session's programs, or of one, run */
#endif
