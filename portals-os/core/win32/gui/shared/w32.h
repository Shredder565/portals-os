/*
 * w32.h - what both halves of the Portals GUI share: the Win32 types and
 * constants (x64 layouts) and the system call interface between the
 * user-mode half (user/: user32.dll and gdi32.dll inside portals.dll) and
 * the kernel half (kernel/: window manager, compositor, GDI, like win32k).
 *
 * Include it after kapi.h (kernel) or user.h (user mode).
 */
#ifndef PORTALS_W32_H
#define PORTALS_W32_H

/* ==== Win32 types (x64 layout) ========================================== */
typedef int            BOOL;
typedef int            LONG;
typedef unsigned int   UINT, DWORD, COLORREF;
typedef unsigned short WORD;
typedef unsigned char  BYTE;
#ifdef __i386__                             /* the user-mode half for 32-bit programs */
typedef unsigned int   WPARAM;
typedef int            LPARAM, LRESULT, LONG_PTR, INT_PTR;
typedef unsigned int   ULONG_PTR, UINT_PTR;
typedef khandle HANDLE, HWND, HDC, HGDIOBJ, HBRUSH, HPEN, HFONT, HBITMAP, HICON, HCURSOR, HMENU, HRGN;
typedef void *HINSTANCE;
#else
typedef unsigned long long WPARAM;
typedef long long      LPARAM, LRESULT, LONG_PTR, INT_PTR;
typedef unsigned long long ULONG_PTR, UINT_PTR;
typedef void *HANDLE, *HWND, *HDC, *HGDIOBJ, *HBRUSH, *HPEN, *HFONT, *HBITMAP, *HICON,
             *HCURSOR, *HMENU, *HINSTANCE, *HRGN;
#endif
typedef short          ATOM_;
#define TRUE  1
#define FALSE 0

typedef struct { LONG left, top, right, bottom; } RECT;
typedef struct { LONG x, y; } POINT;
typedef struct { LONG cx, cy; } SIZE;
typedef struct { HWND hwnd; UINT message; WPARAM wParam; LPARAM lParam; DWORD time; POINT pt;
#ifndef __i386__                            /* (the programs' structure has no room for it there: user/wow.c) */
                 DWORD sender;
#endif
} MSG;     /* sender: lPrivate on Windows; here the number of a SendMessage that waits (UM_REPLY) */
typedef LRESULT (WINAPI *WNDPROC)(HWND, UINT, WPARAM, LPARAM);
typedef void (WINAPI *TIMERPROC)(HWND, UINT, UINT_PTR, DWORD);
typedef struct { HDC hdc; BOOL fErase; RECT rcPaint; BOOL fRestore, fIncUpdate; BYTE rgbReserved[32]; } PAINTSTRUCT;
typedef struct { void *lpCreateParams; HINSTANCE hInstance; HMENU hMenu; HWND hwndParent;
                 int cy, cx, y, x; LONG style; const void *lpszName, *lpszClass; DWORD dwExStyle; } CREATESTRUCTW;
typedef struct { POINT ptReserved, ptMaxSize, ptMaxPosition, ptMinTrackSize, ptMaxTrackSize; } MINMAXINFO;
typedef struct { LONG lfHeight, lfWidth, lfEscapement, lfOrientation, lfWeight;
                 BYTE lfItalic, lfUnderline, lfStrikeOut, lfCharSet, lfOutPrecision, lfClipPrecision,
                 lfQuality, lfPitchAndFamily; wchar lfFaceName[32]; } LOGFONTW;
typedef struct { LONG lfHeight, lfWidth, lfEscapement, lfOrientation, lfWeight;
                 BYTE lfItalic, lfUnderline, lfStrikeOut, lfCharSet, lfOutPrecision, lfClipPrecision,
                 lfQuality, lfPitchAndFamily; char lfFaceName[32]; } LOGFONTA;
typedef struct { DWORD biSize; LONG biWidth, biHeight; WORD biPlanes, biBitCount; DWORD biCompression,
                 biSizeImage; LONG biXPelsPerMeter, biYPelsPerMeter; DWORD biClrUsed, biClrImportant; } BITMAPINFOHEADER;
typedef struct { BYTE b, g, r, reserved; } RGBQUAD;
typedef struct { BITMAPINFOHEADER bmiHeader; RGBQUAD bmiColors[1]; } BITMAPINFO;
typedef struct { LONG bmType, bmWidth, bmHeight, bmWidthBytes; WORD bmPlanes, bmBitsPixel; void *bmBits; } BITMAP;
typedef struct { LONG tmHeight, tmAscent, tmDescent, tmInternalLeading, tmExternalLeading, tmAveCharWidth,
                 tmMaxCharWidth, tmWeight, tmOverhang, tmDigitizedAspectX, tmDigitizedAspectY;
                 wchar tmFirstChar, tmLastChar, tmDefaultChar, tmBreakChar;
                 BYTE tmItalic, tmUnderlined, tmStruckOut, tmPitchAndFamily, tmCharSet; } TEXTMETRICW;
typedef struct { UINT lbStyle; COLORREF lbColor; ULONG_PTR lbHatch; } LOGBRUSH;
typedef struct { UINT lopnStyle; POINT lopnWidth; COLORREF lopnColor; } LOGPEN;

/* ==== messages and styles we use ======================================== */
#define WM_NULL 0x0000
#define WM_CREATE 0x0001
#define WM_DESTROY 0x0002
#define WM_MOVE 0x0003
#define WM_SIZE 0x0005
#define WM_ACTIVATE 0x0006
#define WM_SETFOCUS 0x0007
#define WM_KILLFOCUS 0x0008
#define WM_ENABLE 0x000A
#define WM_SETTEXT 0x000C
#define WM_GETTEXT 0x000D
#define WM_GETTEXTLENGTH 0x000E
#define WM_PAINT 0x000F
#define WM_CLOSE 0x0010
#define WM_QUIT 0x0012
#define WM_ERASEBKGND 0x0014
#define WM_SHOWWINDOW 0x0018
#define WM_ACTIVATEAPP 0x001C
#define WM_SETCURSOR 0x0020
#define WM_MOUSEACTIVATE 0x0021
#define WM_GETMINMAXINFO 0x0024
#define WM_SETFONT 0x0030
#define WM_GETFONT 0x0031
#define WM_WINDOWPOSCHANGED 0x0047
#define WM_GETICON 0x007F
#define WM_SETICON 0x0080
#define WM_NCCREATE 0x0081
#define WM_NCDESTROY 0x0082
#define WM_NCCALCSIZE 0x0083
#define WM_NCHITTEST 0x0084
#define WM_NCPAINT 0x0085
#define WM_NCACTIVATE 0x0086
#define WM_GETDLGCODE 0x0087
#define WM_NCMOUSEMOVE 0x00A0
#define WM_NCLBUTTONDOWN 0x00A1
#define WM_KEYDOWN 0x0100
#define WM_KEYUP 0x0101
#define WM_CHAR 0x0102
#define WM_SYSKEYDOWN 0x0104
#define WM_SYSKEYUP 0x0105
#define WM_SYSCHAR 0x0106
#define WM_INITDIALOG 0x0110
#define WM_COMMAND 0x0111
#define WM_SYSCOMMAND 0x0112
#define WM_TIMER 0x0113
#define WM_HSCROLL 0x0114
#define WM_VSCROLL 0x0115
#define WM_CTLCOLOREDIT 0x0133
#define WM_CTLCOLORBTN 0x0135
#define WM_CTLCOLORDLG 0x0136
#define WM_CTLCOLORSTATIC 0x0138
#define WM_MOUSEFIRST 0x0200
#define WM_MOUSEMOVE 0x0200
#define WM_LBUTTONDOWN 0x0201
#define WM_LBUTTONUP 0x0202
#define WM_LBUTTONDBLCLK 0x0203
#define WM_RBUTTONDOWN 0x0204
#define WM_RBUTTONUP 0x0205
#define WM_RBUTTONDBLCLK 0x0206
#define WM_MBUTTONDOWN 0x0207
#define WM_MBUTTONUP 0x0208
#define WM_MBUTTONDBLCLK 0x0209
#define WM_MOUSEWHEEL 0x020A
#define WM_MOUSELAST 0x020E
#define WM_CAPTURECHANGED 0x0215
#define WM_KEYFIRST 0x0100
#define WM_KEYLAST 0x0109
#define WM_USER 0x0400
#define WM_APP 0x8000
/* private: a message the window manager asks a queue to deliver synchronously */
#define WM_PORTALS_SENT 0xC001

#define SC_SIZE 0xF000
#define SC_MOVE 0xF010
#define SC_MINIMIZE 0xF020
#define SC_MAXIMIZE 0xF030
#define SC_CLOSE 0xF060
#define SC_RESTORE 0xF120

#define WS_OVERLAPPED 0x00000000u
#define WS_POPUP 0x80000000u
#define WS_CHILD 0x40000000u
#define WS_MINIMIZE 0x20000000u
#define WS_VISIBLE 0x10000000u
#define WS_DISABLED 0x08000000u
#define WS_CLIPSIBLINGS 0x04000000u
#define WS_EX_TRANSPARENT 0x00000020u
#define WS_CLIPCHILDREN 0x02000000u
#define WS_MAXIMIZE 0x01000000u
#define WS_CAPTION 0x00C00000u
#define WS_BORDER 0x00800000u
#define WS_DLGFRAME 0x00400000u
#define WS_VSCROLL 0x00200000u
#define WS_HSCROLL 0x00100000u
#define WS_SYSMENU 0x00080000u
#define WS_THICKFRAME 0x00040000u
#define WS_GROUP 0x00020000u
#define WS_TABSTOP 0x00010000u
#define WS_MINIMIZEBOX 0x00020000u
#define WS_MAXIMIZEBOX 0x00010000u
#define WS_EX_DLGMODALFRAME 0x1
#define WS_EX_TOPMOST 0x8
#define WS_EX_TOOLWINDOW 0x80
#define WS_EX_CLIENTEDGE 0x200
#define WS_EX_APPWINDOW 0x40000

#define CS_VREDRAW 0x1
#define CS_HREDRAW 0x2
#define CS_DBLCLKS 0x8
#define CS_OWNDC 0x20

#define CW_USEDEFAULT ((int)0x80000000)

#define HTERROR (-2)
#define HTTRANSPARENT (-1)
#define HTNOWHERE 0
#define HTCLIENT 1
#define HTCAPTION 2
#define HTMENU 5
#define HTSYSMENU 3
#define HTMINBUTTON 8
#define HTMAXBUTTON 9
#define HTLEFT 10
#define HTRIGHT 11
#define HTTOP 12
#define HTTOPLEFT 13
#define HTTOPRIGHT 14
#define HTBOTTOM 15
#define HTBOTTOMLEFT 16
#define HTBOTTOMRIGHT 17
#define HTBORDER 18
#define HTCLOSE 20

#define MK_LBUTTON 1
#define MK_RBUTTON 2
#define MK_SHIFT 4
#define MK_CONTROL 8
#define MK_MBUTTON 0x10

#define SW_HIDE 0
#define SW_SHOWNORMAL 1
#define SW_SHOWMINIMIZED 2
#define SW_SHOWMAXIMIZED 3
#define SW_MAXIMIZE 3
#define SW_SHOWNOACTIVATE 4
#define SW_SHOW 5
#define SW_MINIMIZE 6
#define SW_SHOWMINNOACTIVE 7
#define SW_SHOWNA 8
#define SW_RESTORE 9
#define SW_SHOWDEFAULT 10

#define SIZE_RESTORED 0
#define SIZE_MINIMIZED 1
#define SIZE_MAXIMIZED 2

#define WA_INACTIVE 0
#define WA_ACTIVE 1
#define WA_CLICKACTIVE 2

#define VK_LBUTTON 1
#define VK_RBUTTON 2
#define VK_MBUTTON 4
#define VK_BACK 8
#define VK_TAB 9
#define VK_RETURN 13
#define VK_SHIFT 16
#define VK_CONTROL 17
#define VK_MENU 18
#define VK_CAPITAL 20
#define VK_ESCAPE 27
#define VK_SPACE 32
#define VK_PRIOR 33
#define VK_NEXT 34
#define VK_END 35
#define VK_HOME 36
#define VK_LEFT 37
#define VK_UP 38
#define VK_RIGHT 39
#define VK_DOWN 40
#define VK_INSERT 45
#define VK_DELETE 46
#define VK_LWIN 0x5B
#define VK_RWIN 0x5C
#define VK_F1 0x70
#define VK_F4 0x73
#define VK_LSHIFT 0xA0
#define VK_RSHIFT 0xA1
#define VK_LCONTROL 0xA2
#define VK_RCONTROL 0xA3
#define VK_LMENU 0xA4
#define VK_RMENU 0xA5

/* ==== colours ============================================================
 * Pixels are 0x00RRGGBB (the order of a 32-bit DIB and of most GOP
 * framebuffers); COLORREF is 0x00BBGGRR. */
#define RGBc(r, g, b) ((COLORREF)((r) | ((g) << 8) | ((b) << 16)))
static inline u32 cref2px(COLORREF c) { return ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF); }
static inline COLORREF px2cref(u32 p) { return ((p >> 16) & 0xFF) | (p & 0xFF00) | ((p & 0xFF) << 16); }

/* The Portals theme (shared with portals-compositor's dark/light themes). */
#define TH_DESK_TOP     0x1A110B
#define TH_DESK_BOTTOM  0x5A3720
#define TH_BAR          0x33231A   /* active title bar (dark) */
#define TH_BAR_INACTIVE 0x2B1D14
#define TH_TEXT         0xF3E6D6
#define TH_TEXT_INACTIVE 0xB79C82
#define TH_OUTLINE      0x4E3A2C
#define TH_OUTLINE_INACTIVE 0x3E2C20
#define TH_ACCENT       0xE8731A
#define TH_ACCENT_DARK  0xB85A12
#define TH_CLOSE_HOVER  0xC42B1C
#define TH_TASKBAR      0x22170F
#define TH_MENU_BG      0x2B1E15
#define TH_MENU_ITEM_HOVER 0x3D2B1F
#define TH_WINDOW       0xFFFFFF   /* client area (COLOR_WINDOW) */
#define TH_FACE         0xF6F1EC   /* dialogs, buttons (COLOR_BTNFACE) */
#define TH_CTRL_BORDER  0xD3C7BA
#define TH_CTRL_TEXT    0x231A13


#define TASKBAR_H 48
#define CAPTION_H 32
#define MENUBAR_H 26
/* NR_MenuBar ops: the kernel draws the bar (item texts) below the caption and
 * reports clicks on it as WM_NCLBUTTONDOWN(HTMENU); user mode does the rest */
enum { MB_SET,                  /* (items "File\0Edit\0\0" or NULL to remove) */
       MB_HILITE,               /* (index or -1) */
       MB_ITEMRECT,             /* (index) -> 1, RECT in screen coordinates */
       MB_HIT };                /* (x, y) screen -> index + 1, 0 = none */
#define WM_NCLBUTTONUP 0x00A2
#define WM_INITMENU 0x0116
#define WM_INITMENUPOPUP 0x0117
#define WM_MENUSELECT 0x011F
#define WM_ENTERMENULOOP 0x0211
#define WM_EXITMENULOOP 0x0212
#define WM_UNINITMENUPOPUP 0x0125

#define IS_INTRES(p) (((ULONG_PTR)(p) >> 16) == 0)

/* icon kinds (PortalsDraw PD_ICON) and pointer shapes */
enum { ICON_APP = 0, ICON_INFO, ICON_WARN, ICON_ERROR, ICON_QUESTION, ICON_PORTALS };
enum { CUR_ARROW = 0, CUR_IBEAM, CUR_WAIT, CUR_CROSS, CUR_SIZENWSE, CUR_SIZENESW, CUR_SIZEWE,
       CUR_SIZENS, CUR_SIZEALL, CUR_NO, CUR_HAND, CUR_UPARROW, CUR_COUNT,
       CUR_NONE = 100, CUR_IMAGE };          /* SetCursor(NULL); a picture (UM_CURSORIMAGE) */
/* standard cursors and icons are handles that carry their resource id. Others are addresses in user mode, so these are
 * numbers no program has memory at (src/mm.c keeps the place free in 32-bit programs). */
#define CURSOR_TAG 0x7FFF0000
#define ICON_TAG   0x7FFE0000

/* ==== system calls (kapi.h: 0x1000..0x1FFF belong to win32k-style code) ==
 * Arguments are u64; more than six travel in a structure. The kernel checks
 * every pointer (user_ok) before it touches it. */
enum {
    NR_USER_FIRST = 0x1000,
    NR_RegisterClass = 0x1000,  /* (WNDCLASSEX_ *wc, int unicode) -> atom */
    NR_UnregisterClass,         /* (const wchar *name) */
    NR_GetClassInfo,            /* (const wchar *name, WNDCLASSEX_ *out) */
    NR_CreateWindow,            /* (const cw_args *a) -> hwnd (no messages sent yet) */
    NR_DestroyWindow,           /* (hwnd) frees it and its children (messages were sent by user mode) */
    NR_WndInfo,                 /* (hwnd, wnd_info *out) */
    NR_ShowWindow,              /* (hwnd, cmd) -> was visible */
    NR_SetWindowPos,            /* (hwnd, after, xy, cxcy, flags) xy = x | y << 32 */
    NR_GetRect,                 /* (hwnd, which 0 client 1 window, RECT *) */
    NR_MapPoints,               /* (from, to, POINT *, n) -> packed offset */
    NR_Focus,                   /* (op, hwnd) -> hwnd (FOC_*) */
    NR_Query,                   /* (op, hwnd, arg) (Q_*) */
    NR_GetLong,                 /* (hwnd, index, size) */
    NR_SetLong,                 /* (hwnd, index, value, size, unicode) -> old */
    NR_ClassLong,               /* (hwnd, index, set, value) */
    NR_Text,                    /* (op 0 get 1 set 2 length, hwnd, wchar *buf, n) */
    NR_Invalidate,              /* (op 0 invalidate 1 validate 2 get, hwnd, RECT *, erase) */
    NR_BeginPaint,              /* (hwnd, PAINTSTRUCT *) -> hdc; fErase = 1 if WM_ERASEBKGND is due */
    NR_EndPaint,                /* (hwnd, PAINTSTRUCT *) */
    NR_GetMessage,              /* (MSG *, hwnd, lo, hi, flags, timeout) -> GM_* */
    NR_PostMessage,             /* (hwnd, msg, wp, lp, kind) */
    NR_Translate,               /* (const MSG *) -> posted WM_CHAR? */
    NR_Timer,                   /* (op 0 set 1 kill, hwnd, id, ms, proc) -> id */
    NR_KeyState,                /* (op 0 GetKeyState 1 GetAsyncKeyState 2 GetKeyboardState, vk, BYTE *) */
    NR_Cursor,                  /* (op 0 set 1 getpos 2 show, arg, POINT *) */
    NR_Caret,                   /* (op, hwnd, a, b, POINT *) */
    NR_Metrics,                 /* (op 0 metric 1 workarea, index, void *) */
    NR_Prop,                    /* (op 0 set 1 get 2 remove, hwnd, const wchar *name, value) */
    NR_FindWindow,              /* (const wchar *cls, const wchar *title) */
    NR_ListWindows,             /* (parent or 0 = top-level, HWND *out, max) -> count */
    NR_SetMinTrack,             /* (hwnd, minw, minh) */
    NR_MsgInfo,                 /* (op 0 time 1 pos) */
    NR_HitTest,                 /* (hwnd, x, y) screen coordinates -> HT* */
    NR_Log,                     /* (const char *line) a line in the kernel log */
    NR_MenuBar,                 /* (hwnd, op MB_*, a, b, RECT *out): the menu bar of a top-level window (user/menu.c) */
    NR_USER_LAST,

    NR_GDI_FIRST = 0x1080,
    NR_GetDC = 0x1080,          /* (hwnd, kind 0 client 1 window 2 screen) */
    NR_ReleaseDC,               /* (hdc) */
    NR_CreateCompatibleDC,      /* (hdc) */
    NR_DeleteDC,                /* (hdc) */
    NR_SaveRestoreDC,           /* (hdc, op 0 save 1 restore, n) */
    NR_Stock,                   /* (op 0 stock 1 sysbrush, i) */
    NR_CreateObj,               /* (kind CO_*, a, b, c, d) */
    NR_DeleteObject,            /* (h) */
    NR_SelectObject,            /* (hdc, h) */
    NR_GetObject,               /* (h, size, void *out, ansi) */
    NR_ObjInfo,                 /* (op 0 type 1 current 2 window of a DC, h, kind) */
    NR_DCAttr,                  /* (hdc, op DA_*, a, b, void *out) */
    NR_Clip,                    /* (hdc, op, a, b, RECT *) */
    NR_Draw,                    /* (hdc, op DR_*, const int *args, n, u64 extra) */
    NR_Blt,                     /* (const blt_args *) */
    NR_DIB,                     /* (op, const dib_args *) */
    NR_TextOut,                 /* (const text_args *) */
    NR_DrawText,                /* (hdc, const wchar *s, n, RECT *, fmt) */
    NR_TextExtent,              /* (hdc, const wchar *s, n, SIZE *, maxw | fit_out) */
    NR_TextMetrics,             /* (hdc, TEXTMETRICW *, op 0 metrics 1 face 2 widths, ...) */
    NR_DeviceCaps,              /* (hdc, index) */
    NR_ScrollWindow,            /* (const scroll_args *) -> the type of the update region */
    NR_PortalsDraw,             /* (hdc, op PD_*, const int *args, const wchar *text, n) */
    NR_GDI_LAST
};

/* Standard scroll bars (WS_VSCROLL / WS_HSCROLL): the kernel keeps their state
 * and draws them in the non-client area (wm.c); user mode (user/controls2.c)
 * owns the API (SetScrollInfo...) and the tracking loop. A click on one comes
 * as WM_NCLBUTTONDOWN(HTVSCROLL/HTHSCROLL) with screen coordinates. */
#define NR_ScrollBar 0x1023     /* (hwnd, bar 0 SB_HORZ 1 SB_VERT, op SBO_*, int sb[6]) */
enum { SBO_GET, SBO_SET };
enum { SBI_MIN, SBI_MAX, SBI_PAGE, SBI_POS, SBI_TRACK, SBI_FLAGS };
#define SBF_DISABLE_LU 1        /* ESB_DISABLE_LTUP */
#define SBF_DISABLE_RD 2        /* ESB_DISABLE_RTDN */
#define SBF_TRACKING   4        /* the thumb is dragged: draw it at SBI_TRACK */
#define SBF_PRESSED_SHIFT 4     /* bits 4..7: the pressed part (SBP_*) */
enum { SBP_NONE, SBP_LINEUP, SBP_PAGEUP, SBP_THUMB, SBP_PAGEDOWN, SBP_LINEDOWN };
#define SB_SIZE 17              /* SM_CXVSCROLL / SM_CYHSCROLL */
#define HTHSCROLL 6
#define HTVSCROLL 7
/* Where the parts of a scroll bar of length len (and thickness thick) are:
 * arrows [0, *arrow) and [len - *arrow, len), thumb [*t0, *t1) (t1 == t0:
 * no thumb). Shared by the kernel (drawing) and user32 (hit testing). */
static inline void sb_layout(int len, int thick, const int *sb, int *arrow, int *t0, int *t1)
{
    int a = thick < len / 2 ? thick : len / 2, track = len - 2 * a;
    *arrow = a; *t0 = *t1 = a;
    long long range = (long long)sb[SBI_MAX] - sb[SBI_MIN] + 1, page = sb[SBI_PAGE];
    if (range <= 0 || (sb[SBI_FLAGS] & 3) == 3) return;
    long long maxpos = sb[SBI_MAX] - (page > 0 ? page - 1 : 0);
    if (maxpos <= sb[SBI_MIN]) return;
    int th = page > 0 ? (int)(track * page / range) : thick;
    if (th < 14) th = 14;
    if (th >= track) return;
    int pos = (sb[SBI_FLAGS] & SBF_TRACKING) ? sb[SBI_TRACK] : sb[SBI_POS];
    if (pos < sb[SBI_MIN]) pos = sb[SBI_MIN];
    if (pos > maxpos) pos = (int)maxpos;
    *t0 = a + (int)((long long)(track - th) * (pos - sb[SBI_MIN]) / (maxpos - sb[SBI_MIN]));
    *t1 = *t0 + th;
}

/* ==== the shell interface (kernel/shell.c, user/shellapi.c) ===============
 * What a shell program (explorer.exe) needs from win32k, as on Windows:
 * shell hook windows (RegisterShellHookWindow: HSHELL_* through the registered
 * message "SHELLHOOK"), the taskman / shell (Progman) windows, the work area,
 * application desktop toolbars, hot keys, layered windows, DWM-style rounded
 * corners for popups, and the notification area's icons. While a taskman
 * window exists the kernel's built-in taskbar and Start menu are off (wm.c). */
#define NR_Uipi  0x1030         /* (op UI_*, a, b, c, d): integrity levels between windows (kernel/uipi.c) */
enum { UI_FILTER,               /* (hwnd, message, 1 allow / 2 disallow / 0 reset) -> 1: ChangeWindowMessageFilterEx (the window's own process) */
       UI_PROC_FILTER,          /* (message, 1 add / 2 remove) -> 1: ChangeWindowMessageFilter (all windows of the process) */
       UI_HOOK,                 /* (thread id, 0 = every thread) -> 1 if this process may hook it, 0 = a higher integrity level */
       UI_SENDINPUT,            /* (INPUT *, count, sizeof(INPUT)) -> events inserted; 0 when the foreground window is of a higher level */
       UI_WINDOW_IL,            /* (hwnd) -> the integrity level (RID) of the window's process */
       UI_CLIP_IL };            /* () -> the integrity level of the process that last wrote the clipboard */
/* windows, input and messages, what does not fit elsewhere (kernel/usermisc.c, user/winmore.c). (op UM_*, a, b, c, d, e) */
#define NR_UserMisc 0x1025
enum { UM_SEND,                 /* (send_args *): SendMessage to a window of another thread: queues it -> its number, 0 no such window, ~0 UIPI */
       UM_WAIT,                 /* (number, timeout ms or 0, MSG *) -> GM_NONE timeout, GM_MSG answered (MSG.wParam = the result), GM_SENT a message to
                                   deliver meanwhile, GM_QUIT the receiver is gone */
       UM_REPLY,                /* (number, result, copy back: data, size) the receiver has handled it */
       UM_DATA,                 /* (number, buf, size) -> size: the data that came with it (WM_COPYDATA, WM_SETTEXT) */
       UM_ULW,                  /* (ulw_args *): UpdateLayeredWindow */
       UM_SETCURSORPOS,         /* (x, y) */
       UM_CLIPCURSOR,           /* (0 set | 1 get, RECT * or NULL) */
       UM_CURSORINFO,           /* (POINT *) -> 1 showing | the cursor kind << 8 */
       UM_CURSORIMAGE,          /* (const u32 *premultiplied argb, w, h, hot x | hot y << 16): the pointer is this picture */
       UM_NCINSETS,             /* (hwnd, set, int[4] left, top, right, bottom): what WM_NCCALCSIZE gave */
       UM_NCPAINT,              /* (hwnd): the standard frame */
       UM_MOVESIZE,             /* (hwnd, HT*): WM_SYSCOMMAND SC_MOVE, SC_SIZE: the mouse moves or sizes the window until the button goes up */
       UM_PLACEMENT,            /* (hwnd, set, wndpl *) */
       UM_TRACKLEAVE,           /* (hwnd, flags TME_*, hover ms) */
       UM_FLASH,                /* (hwnd, on): the taskbar button asks for attention */
       UM_PARENTS,              /* (hwnd, HWND *out, max) -> number: the window and its parents */
       UM_QSTATUS,              /* () -> QS_* of what is queued | what is new << 16 */
       UM_DISCARD };            /* (hwnd, lo, hi): throw away posted messages (WM_QUIT is not one) */
typedef struct { HWND hwnd; UINT msg; WPARAM wp; LPARAM lp; const void *data; u32 size, back; } send_args;     /* back: room for an answer that is copied back (WM_GETTEXT) */
typedef struct { HWND hwnd; HDC src; const POINT *dst, *srcpt; const SIZE *size; COLORREF key; u32 blend, flags; const RECT *dirty; } ulw_args;
typedef struct { u32 flags, show; POINT min, max; RECT normal; } wndpl;
#define NR_Shell 0x1024         /* (op SH_*, a, b, c, d) */
enum { SH_HOOK,                 /* (hwnd, add, message id) -> 1 */
       SH_TASKMAN,              /* (set, hwnd) -> the taskman window (the taskbar; set 1 = SetTaskmanWindow) */
       SH_SHELLWND,             /* (set, hwnd) -> the shell window (the desktop, kept at the bottom of the z-order) */
       SH_WORKAREA,             /* (const RECT * or NULL = default) -> 1: SPI_SETWORKAREA */
       SH_HOTKEY,               /* (hwnd, id, mods | vk << 16, add) -> 1 */
       SH_LAYERED,              /* (hwnd, set, colour key 0x00RRGGBB, alpha | LWA flags << 8) -> key | alpha << 32 | flags << 40 */
       SH_TRAY,                 /* (NIM_*, const tray_item *) -> 1 */
       SH_TRAY_ENUM,            /* (index, tray_item *out) -> 1 while there are icons */
       SH_APPBAR,               /* (ABM_*, appbar_data *) */
       SH_DWM,                  /* (hwnd, DWMWA_*, value) -> 1 */
       SH_POWER,                /* (1 shut down, 2 restart, 3 back to the text console) */
       SH_INFO,                 /* (what SHI_*) */
       SH_SWITCH,               /* (hwnd): restore if minimised and bring to the front (SwitchToThisWindow) */
       SH_TIMEZONE,             /* (no longer used: the time zone is win32/nls's) */
       SH_LID,                  /* (action 0 do nothing, 1 display off; ~0 = only ask) -> the action: what closing the lid does */
       SH_THEME,                /* (set, accent 0x00RRGGBB | dark << 24) -> the same: the user's accent colour and dark mode (Settings >
                                   Personalisation through the shell program): menu bars, popup menus, focus and drag marks follow */
       SH_WNDICON };            /* (hwnd, set, u32 px[32 * 32] straight ARGB or NULL) -> 1: a top-level window's icon (WM_SETICON, its class); only its own program sets it */
enum { SHI_BUILTIN,             /* 1 while the kernel's built-in taskbar is the shell */
       SHI_LASTINPUT,           /* tick (ms) of the last keyboard or mouse event */
       SHI_TRAYGEN };           /* changes whenever the tray icons change */
typedef struct { HWND hwnd; UINT id, flags, cbmsg, state, has_icon; wchar tip[128]; u32 icon[16 * 16]; } tray_item;   /* icon: straight ARGB */
typedef struct { HWND hwnd; UINT cbmsg, edge; RECT rc; LPARAM lparam; } appbar_data;
#define HSHELL_WINDOWCREATED 1
#define HSHELL_WINDOWDESTROYED 2
#define HSHELL_WINDOWACTIVATED 4
#define HSHELL_REDRAW 6
#define HSHELL_RUDEAPPACTIVATED 0x8004
#define HSHELL_PORTALS_TRAY 0x7001      /* private: the notification area changed (lParam = generation) */
#define WM_HOTKEY 0x0312
#define WM_SETTINGCHANGE 0x001A
#define WM_DISPLAYCHANGE 0x007E
#define MOD_ALT 1
#define MOD_CONTROL 2
#define MOD_SHIFT 4
#define MOD_WIN 8
#define MOD_NOREPEAT 0x4000
#define SC_TASKLIST 0xF130
#define WS_EX_LAYERED 0x00080000u
#define WS_EX_NOACTIVATE 0x08000000u
#define LWA_COLORKEY 1
#define LWA_ALPHA 2
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#define DWMWA_BORDER_COLOR 34

/* Display settings (kernel/display.c, user/display.c): ChangeDisplaySettingsEx,
 * EnumDisplaySettings(Ex), EnumDisplayDevices over the kapi.h displays. */
#define NR_Display 0x10C0       /* (op DSP_*, device index, arg, void *out) */
enum { DSP_DEVICE,              /* (i, 0, dsp_device *) -> 1 if it exists */
       DSP_MODE,                /* (i, mode index, dsp_mode *) -> 1 if it exists */
       DSP_CURRENT,             /* (i, 0, dsp_mode *) */
       DSP_REGISTRY,            /* (i, 0, dsp_mode *): the saved mode */
       DSP_SET };               /* (i, w | h << 16 | hz << 32 | flags << 48 (DSPF_*), 0) -> DISP_CHANGE_* */
#define DSPF_TEST 1             /* CDS_TEST: only check */
#define DSPF_SAVE 2             /* CDS_UPDATEREGISTRY: also the saved mode */
#define DSPF_DEFAULT 4          /* devmode NULL: back to the saved mode */
typedef struct { wchar name[32]; wchar desc[128]; wchar id[64]; u32 flags; } dsp_device;   /* flags: DISPLAY_DEVICE_* */
typedef struct { u32 width, height, refresh, bpp, flags; } dsp_mode;                     /* flags: DMODE_* (kapi.h) */


/* ==== text and data exchange: clipboard, drag and drop, fonts ============
 * Kernel half: kernel/clipbrd.c (the clipboard object and the drag and drop
 * broker) and kernel/font.c (TrueType); user half: user/clipbrd.c,
 * user/fonts.c, ../ole32/user/oledd.c, ../shell32/user/drop.c. */
#define NR_Clipboard 0x10D0     /* (op CB_*, a, b, c, d) */
#define NR_DragDrop  0x10D1     /* (op DD_*, a, b, c, d) */
#define NR_Font      0x10D2     /* (op FONT_*, a, b, c, d): see kernel/font.c */

typedef struct { HDC hdc; u32 ch, fmt, size; void *buf; int x, y, w, h, dx, dy; } glyph_args;       /* FONT_GLYPH: GetGlyphOutline; x..dy: GLYPHMETRICS */

/* Shared window surfaces (kernel/share.c; gdi32's GdiSurfaceCreate / GdiSurfaceFlip / GdiSurfaceFree, used by
 * opengl32.dll, d3d9.dll and dxgi.dll): present buffers of a window that the process renders into and the
 * compositor reads - SwapBuffers / Present without a copy. */
#define NR_Surface   0x10D3     /* (op SF_*, hwnd, a, b, c) */
/* Laid out text (kernel/textlay.h): bidirectional levels, carets, shaping. (op TL_*, const tl_args *) */
#define NR_TextLayout 0x10D4
enum { TL_CARETS,               /* (hdc, s, n, TL_RTL; int out[3][n]: left edge, right edge, level of each UTF-16 unit) -> width + 1 */
       TL_LEVELS,               /* (s, n, TL_RTL | TL_AUTO; u8 out[2][n]: level, SHAPE_* + 1 or 0 for common characters) -> paragraph level + 1 */
       TL_SHAPE,                /* (hdc, s, n, TL_RTL | TL_LOGICAL, script; tl_glyph out[max]) -> glyphs + 2; 1: a character is not in the font */
       TL_GADV,                 /* (hdc, s: glyph ids, n; int out[n]: their advances) -> n + 1 */
       TL_GIDX,                 /* (hdc, s, n, 1: 0xFFFF for missing ones; u16 out[n]) -> n + 1 */
       TL_GLYPHOUT };           /* (hdc, x, y, opts ETO_*, rc, s: glyph ids, n, adv or NULL, off (x, y) pairs or NULL) -> BOOL */
/* regions (kernel/region.c, gdi.c, win32k.c). RECT * and HRGN; the region types are 1 empty, 2 a rectangle, 3 more, 0 error */
#define NR_Region 0x10D5
enum { RG_COMBINE,              /* (dst, a, b, RGN_*) -> type */
       RG_OFFSET,               /* (h, dx, dy) -> type */
       RG_BOX,                  /* (h, RECT *out) -> type */
       RG_SETRECT,              /* (h, const RECT *) -> 1 */
       RG_DATA,                 /* (h, RECT *out or NULL, max) -> number of rectangles + 1 */
       RG_FROMRECTS,            /* (const RECT *, n) -> a new region: their union */
       RG_EQUAL,                /* (a, b) */
       RG_PTIN,                 /* (h, x, y) */
       RG_RECTIN,               /* (h, const RECT *) */
       RG_GETCLIP,              /* (hdc, h, 1 the clip region | 4 the visible region on the screen) -> 1, 0 there is none, -1 */
       RG_EXTSELECT,            /* (hdc, h, RGN_*) -> type */
       RG_OFFSETCLIP,           /* (hdc, dx, dy) -> type */
       RG_FILL,                 /* (hdc, h, brush) */
       RG_INVERT,               /* (hdc, h) */
       RG_PTVISIBLE,            /* (hdc, x, y) */
       RG_RECTVISIBLE,          /* (hdc, const RECT *) */
       RG_WINDOWS,              /* from here on: windows */
       RG_UPDATE = RG_WINDOWS,  /* (hwnd, h) -> type: GetUpdateRgn */
       RG_REDRAW,               /* (hwnd, h or 0 = the client area, RDW_* flags): RedrawWindow without RDW_UPDATENOW */
       RG_SETWINDOW,            /* (hwnd, h or 0, redraw): SetWindowRgn */
       RG_GETWINDOW };          /* (hwnd, h) -> type */
#define TL_RTL 1                /* a right-to-left paragraph (TL_SHAPE: run) */
#define TL_AUTO 2               /* the paragraph direction from the text */
#define TL_LOGICAL 4            /* glyphs in logical order */
#define TL_NOTDEF 8             /* TL_SHAPE: glyph 0 for characters the font has not */
typedef struct { HDC hdc; const wchar *s; int n, flags, script, max; void *out; int x, y; UINT opts; const RECT *rc; const int *adv, *off; } tl_args;
static inline int w32_text_complex(const wchar *s, int n)      /* right-to-left letters, combining marks or direction controls: laid out by textlay.h */
{
    for (int i = 0; i < n; i++) {
        const unsigned c = s[i];
        if (c < 0x300) continue;
        if (c < 0x370 || (c >= 0x483 && c < 0x48A) || (c >= 0x590 && c < 0x900)) return 1;
        if (c < 0x1AB0) continue;
        if (c < 0x1B00 || (c >= 0x1DC0 && c < 0x1E00) || (c >= 0x200B && c < 0x2010) || (c >= 0x202A && c < 0x202F) || (c >= 0x2066 && c < 0x206A) || (c >= 0x20D0 && c < 0x2100)) return 1;
        if (c == 0xD802 || c == 0xD803 || c == 0xD83A || c == 0xD83B) return 1;               /* the right-to-left blocks of plane 1 */
        if ((c >= 0xFB1D && c < 0xFE00) || (c >= 0xFE20 && c < 0xFE30) || (c >= 0xFE70 && c < 0xFEFF)) return 1;
    }
    return 0;
}
typedef struct { u16 gid, flags; int cluster, adv, x, y; } tl_glyph;      /* pixels; flags 1: a mark, 2: no shape of its own */
enum { SF_CREATE,               /* (hwnd, index 0|1, w, h) -> address of the buffer (w * h u32) in the process, 0: use SetDIBitsToDevice */
       SF_FLIP,                 /* (hwnd, index, flags SFF_*) -> 1 shown from the buffer, 2 copied into the window's surface, 0 failed */
       SF_FREE,                 /* (0, address) -> 1: unmap and free a buffer (its window may be gone) */
       SF_STATS };              /* (0, 0 flips without a copy | 1 copies) */
#define SFF_BOTTOM_UP 1         /* row 0 of the buffer is the bottom line (OpenGL) */
#define SFF_COPY 2              /* copy into the window's surface in any case */
enum { CB_OPEN,                 /* (hwnd) -> 1, 0 if another thread has it open */
       CB_CLOSE,                /* () -> 1: if it changed, sequence + 1 and listeners/viewers told */
       CB_EMPTY,                /* () -> 1: all formats go, the open window becomes the owner */
       CB_SET,                  /* (fmt, data or NULL = delayed rendering, size) -> 1 */
       CB_GET,                  /* (fmt, buf, bufsize) -> size, CBR_* */
       CB_HAS,                  /* (fmt) -> 1 if it is there (rendered or delayed) */
       CB_ENUM,                 /* (index) -> format id, 0 at the end */
       CB_SEQ,                  /* () -> GetClipboardSequenceNumber */
       CB_OWNER,                /* () -> owner hwnd */
       CB_OPENWND,              /* () -> the window that has it open */
       CB_REGISTER,             /* (const wchar *name) -> format id 0xC000.. */
       CB_FMTNAME,              /* (id, wchar *buf, n) -> length */
       CB_LISTENER,             /* (hwnd, add) -> 1: AddClipboardFormatListener (WM_CLIPBOARDUPDATE) */
       CB_VIEWER,               /* (hwnd, add) -> previous viewer: SetClipboardViewer / ChangeClipboardChain (WM_DRAWCLIPBOARD) */
       CB_ISOPEN,               /* () -> 1 if the calling thread has it open */
       CB_DELAYED };            /* (fmt) -> 1 if fmt waits for WM_RENDERFORMAT */
#define CBR_NONE   ((u64)-1)    /* CB_GET: no such format */
#define CBR_SELF   ((u64)-2)    /* CB_GET: delayed, and the owner is the calling thread: send WM_RENDERFORMAT, ask again */
#define CBR_DENIED ((u64)-3)    /* CB_GET: the clipboard is not open by this thread */
enum { DD_BEGIN,                /* (const wchar *label) -> drag id: a new drag, the previous data goes */
       DD_SETDATA,              /* (fmt, data, size): one format of the dragged data (rendered by the source) */
       DD_GETDATA,              /* (fmt, buf, bufsize) -> size or CBR_NONE: the target reads the current drag's data */
       DD_ENUM,                 /* (index) -> format, 0 at the end */
       DD_SEND,                 /* (hwnd, op DDO_*, keys | effects << 32, pt x | y << 32) -> DROPEFFECT (waits for the target) */
       DD_REPLY,                /* (effect): the target thread's answer to the WM_PORTALS_DRAG it is handling */
       DD_DROPFILES,            /* (hwnd, x | y << 32, nc) -> 1: post WM_DROPFILES with the CF_HDROP of the drag */
       DD_TAKEFILES,            /* (token, buf, bufsize) -> size: WM_DROPFILES' DROPFILES block in the target */
       DD_IMAGE,                /* (on, effect, const wchar *label): the drag image */
       DD_END };                /* () the drag is over */
enum { DDO_ENTER = 1, DDO_OVER, DDO_LEAVE, DDO_DROP };
#define WM_PORTALS_DRAG 0xC002  /* private, sent by the broker: wp = DDO_* | keys << 8, lp = x | y << 16 (screen), allowed effects in time */
#define WM_DROPFILES 0x0233
#define WM_CUT 0x0300
#define WM_COPY 0x0301
#define WM_PASTE 0x0302
#define WM_CLEAR 0x0303
#define WM_RENDERFORMAT 0x0305
#define WM_RENDERALLFORMATS 0x0306
#define WM_DESTROYCLIPBOARD 0x0307
#define WM_DRAWCLIPBOARD 0x0308
#define WM_CHANGECBCHAIN 0x030D
#define WM_CLIPBOARDUPDATE 0x031D
#define WM_CONTEXTMENU 0x007B
#define WS_EX_ACCEPTFILES 0x10
#define CF_TEXT 1
#define CF_BITMAP 2
#define CF_OEMTEXT 7
#define CF_DIB 8
#define CF_UNICODETEXT 13
#define CF_HDROP 15
#define CF_LOCALE 16
#define CF_DIBV5 17

#define GMF_REMOVE 1
#define GMF_WAIT   2           /* block until a message comes (GetMessage) */
#define GMF_SENT_ONLY 4        /* only requests to deliver now (after ShowWindow etc.) */
#define GMF_NOWAIT_INPUT 8     /* WaitMessage: return when anything is queued, take nothing */
#define GM_NONE 0
#define GM_MSG  1
#define GM_SENT 2              /* deliver to the window procedure now, then ask again */
#define GM_QUIT 3

enum { FOC_SETFOCUS, FOC_GETFOCUS, FOC_SETACTIVE, FOC_GETACTIVE, FOC_FOREGROUND, FOC_SETCAPTURE,
       FOC_RELEASECAPTURE, FOC_GETCAPTURE, FOC_BRINGTOTOP };
enum { Q_ISWINDOW, Q_ISVISIBLE, Q_ISENABLED, Q_ISICONIC, Q_ISZOOMED, Q_GETPARENT, Q_GETWINDOW, Q_GETDLGITEM,
       Q_GETDLGCTRLID, Q_ISCHILD, Q_ENABLE, Q_DESKTOP, Q_FROMPOINT, Q_GETANCESTOR };
/* private window "longs" (GetWindowLongPtr indexes Windows does not use) */
#define GWLP_PORTALS_FONT  (-0x1000)
#define GWLP_PORTALS_ICON  (-0x1001)
#define GWLP_PORTALS_PARENT (-0x1002)     /* NR_SetLong: SetParent (0 = the desktop) -> the old parent */

typedef struct { u32 cbSize, style; WNDPROC lpfnWndProc; int cbClsExtra, cbWndExtra; HINSTANCE hInstance;
                 HICON hIcon; HCURSOR hCursor; HBRUSH hbrBackground; const void *lpszMenuName, *lpszClassName; HICON hIconSm; } WNDCLASSEX_;
typedef struct { DWORD ex; const wchar *cls, *title; DWORD style; int x, y, cx, cy; HWND parent; HMENU menu; HINSTANCE inst; void *param; } cw_args;
typedef struct { WNDPROC proc; int unicode; u32 tid, pid; u32 style, exstyle; ULONG_PTR id; HWND parent, owner; int cx, cy, client_cx, client_cy; } wnd_info;

/* NR_CreateObj kinds */
/* CO_BRUSH: (BS_SOLID 0 | BS_NULL 1 | BS_HATCHED 2 | BS_PATTERN 3, colour, hatch or bitmap); CO_DIB: (const BITMAPINFO *, bits) */
enum { CO_BRUSH, CO_PEN, CO_FONT, CO_BITMAP, CO_COMPAT_BITMAP, CO_DIB, CO_RGN };
/* NR_DCAttr ops */
enum { DA_TEXTCOLOR, DA_BKCOLOR, DA_BKMODE, DA_TEXTALIGN, DA_DCBRUSH, DA_DCPEN, DA_ROP2, DA_GET_TEXTCOLOR,
       DA_GET_BKCOLOR, DA_GET_BKMODE, DA_GET_TEXTALIGN, DA_GET_ROP2, DA_VIEWPORT, DA_WINDOWORG, DA_OFFSETVIEWPORT,
       DA_GETPOS, DA_MOVETO,
       DA_STRETCHMODE, DA_POLYFILL, DA_GRAPHICSMODE, DA_GET_STRETCHMODE, DA_GET_POLYFILL, DA_GET_GRAPHICSMODE, DA_GET_DCBRUSH, DA_GET_DCPEN,
       DA_BRUSHORG, DA_GET_BRUSHORG,
       DA_MAPMODE, DA_GET_MAPMODE, DA_WINDOWEXT, DA_VIEWPORTEXT,       /* (cx, cy) -> SIZE: the old one */
       DA_GET_ORGEXT,           /* -> int[8]: window origin, window extent, viewport origin, viewport extent */
       DA_WORLD,                /* (const float[6], MWT_IDENTITY 1, MWT_LEFTMULTIPLY 2, MWT_RIGHTMULTIPLY 3, 4 set) */
       DA_GET_WORLD,            /* -> float[6] */
       DA_GET_XFORM };          /* -> float[6]: logical to device coordinates, all of it */
/* NR_Draw ops (args are ints) */
enum { DR_FILLRECT, DR_FRAMERECT, DR_INVERTRECT, DR_FOCUSRECT, DR_EDGE, DR_LINETO, DR_POLYLINE, DR_POLYLINETO,
       DR_POLYGON, DR_RECTANGLE, DR_ROUNDRECT, DR_ELLIPSE, DR_SETPIXEL, DR_GETPIXEL, DR_PATBLT, DR_ICON,
       DR_POLYPOLYGON,          /* (counts, then points; extra = number of polygons) */
       DR_GRADRECT };           /* (l, t, r, b, 3 colours 0..0xFFFF of the first end, 3 of the other, vertical) */
/* NR_PortalsDraw ops: the built-in controls' Windows 11 look (coordinates are logical; *16 = fixed point) */
enum { PD_FILL, PD_FILL_ROUND, PD_FRAME_ROUND, PD_FRAME, PD_CIRCLE16, PD_LINE16, PD_ICON, PD_TEXT, PD_WIDTHS, PD_BLEND };
typedef struct { HDC dst; int x, y, w, h; HDC src; int sx, sy, sw, sh; DWORD rop; int stretch;           /* BLT_* */
                 HBITMAP mask; int mx, my; } blt_args;
enum { BLT_COPY, BLT_STRETCH, BLT_ALPHA /* rop = BLENDFUNCTION */, BLT_MASK /* rop = the ROP4 */, BLT_KEY /* rop = the colour */ };
typedef struct { HWND hwnd; HDC hdc; int dx, dy; const RECT *scroll, *clip; HRGN upd; RECT *box; UINT flags; } scroll_args;      /* hdc: ScrollDC, else SW_* flags */
typedef struct { HDC hdc; int x, y, w, h, sx, sy, sw, sh; const void *bits; const BITMAPINFO *bi; UINT usage; DWORD rop;
                 UINT start, lines; HBITMAP bmp; void *out; } dib_args;
enum { DIB_STRETCH, DIB_TODEVICE, DIB_GETBITS, DIB_SETBITS };
typedef struct { HDC hdc; int x, y; UINT opts; const RECT *rc; const wchar *s; int n; const int *dx; } text_args;

#endif
