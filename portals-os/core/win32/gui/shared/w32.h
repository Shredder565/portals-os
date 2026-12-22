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
typedef unsigned long long WPARAM;
typedef long long      LPARAM, LRESULT, LONG_PTR, INT_PTR;
typedef unsigned long long ULONG_PTR, UINT_PTR;
typedef void *HANDLE, *HWND, *HDC, *HGDIOBJ, *HBRUSH, *HPEN, *HFONT, *HBITMAP, *HICON,
             *HCURSOR, *HMENU, *HINSTANCE, *HRGN;
typedef short          ATOM_;
#define TRUE  1
#define FALSE 0

typedef struct { LONG left, top, right, bottom; } RECT;
typedef struct { LONG x, y; } POINT;
typedef struct { LONG cx, cy; } SIZE;
typedef struct { HWND hwnd; UINT message; WPARAM wParam; LPARAM lParam; DWORD time; POINT pt; } MSG;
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
       CUR_SIZENS, CUR_SIZEALL, CUR_NO, CUR_HAND, CUR_UPARROW, CUR_COUNT };
/* standard cursors and icons are handles that carry their resource id */
#define CURSOR_TAG 0x00C70000
#define ICON_TAG   0x00C80000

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
    NR_ScrollWindow,            /* (hwnd, dx, dy) */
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

typedef struct { u32 cbSize, style; WNDPROC lpfnWndProc; int cbClsExtra, cbWndExtra; HINSTANCE hInstance;
                 HICON hIcon; HCURSOR hCursor; HBRUSH hbrBackground; const void *lpszMenuName, *lpszClassName; HICON hIconSm; } WNDCLASSEX_;
typedef struct { DWORD ex; const wchar *cls, *title; DWORD style; int x, y, cx, cy; HWND parent; HMENU menu; HINSTANCE inst; void *param; } cw_args;
typedef struct { WNDPROC proc; int unicode; u32 tid, pid; u32 style, exstyle; ULONG_PTR id; HWND parent, owner; int cx, cy, client_cx, client_cy; } wnd_info;

/* NR_CreateObj kinds */
enum { CO_BRUSH, CO_PEN, CO_FONT, CO_BITMAP, CO_COMPAT_BITMAP, CO_DIB, CO_RGN };
/* NR_DCAttr ops */
enum { DA_TEXTCOLOR, DA_BKCOLOR, DA_BKMODE, DA_TEXTALIGN, DA_DCBRUSH, DA_DCPEN, DA_ROP2, DA_GET_TEXTCOLOR,
       DA_GET_BKCOLOR, DA_GET_BKMODE, DA_GET_TEXTALIGN, DA_GET_ROP2, DA_VIEWPORT, DA_WINDOWORG, DA_OFFSETVIEWPORT,
       DA_GETPOS, DA_MOVETO };
/* NR_Draw ops (args are ints) */
enum { DR_FILLRECT, DR_FRAMERECT, DR_INVERTRECT, DR_FOCUSRECT, DR_EDGE, DR_LINETO, DR_POLYLINE, DR_POLYLINETO,
       DR_POLYGON, DR_RECTANGLE, DR_ROUNDRECT, DR_ELLIPSE, DR_SETPIXEL, DR_GETPIXEL, DR_PATBLT, DR_ICON };
/* NR_PortalsDraw ops: the built-in controls' Windows 11 look (coordinates are logical; *16 = fixed point) */
enum { PD_FILL, PD_FILL_ROUND, PD_FRAME_ROUND, PD_FRAME, PD_CIRCLE16, PD_LINE16, PD_ICON, PD_TEXT, PD_WIDTHS, PD_BLEND };
typedef struct { HDC dst; int x, y, w, h; HDC src; int sx, sy, sw, sh; DWORD rop; int stretch; } blt_args;
typedef struct { HDC hdc; int x, y, w, h, sx, sy, sw, sh; const void *bits; const BITMAPINFO *bi; UINT usage; DWORD rop;
                 UINT start, lines; HBITMAP bmp; void *out; } dib_args;
enum { DIB_STRETCH, DIB_TODEVICE, DIB_GETBITS, DIB_SETBITS };
typedef struct { HDC hdc; int x, y; UINT opts; const RECT *rc; const wchar *s; int n; } text_args;

#endif
