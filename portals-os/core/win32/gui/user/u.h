/*
 * u.h - the user-mode half of the Portals GUI (user32.dll and gdi32.dll
 * inside portals.dll): system call stubs into the kernel half and shared
 * helpers. Everything here runs in ring 3, in the program's own threads.
 */
#ifndef PORTALS_GUI_U_H
#define PORTALS_GUI_U_H

#include "../../../src/user/user.h"
#include "../shared/w32.h"

/* System call stubs (Windows x64 convention: mov r10, rcx; mov eax, NR;
 * syscall). SYS(name, args...) passes up to six arguments as u64. */
#ifdef __i386__
#define GUI_SYSCALL(name, nr) \
    u64 name(u64 a, u64 b, u64 c, u64 d, u64 e, u64 g) { return kcall(nr, (const u64[6]){ a, b, c, d, e, g }); }
/* wow.c: structures with addresses in them, and whether the kernel writes to them */
enum { GK_MSG = 1, GK_PAINT, GK_CW, GK_INFO, GK_CLASS, GK_SEND, GK_ULW, GK_TRAY, GK_APPBAR, GK_GLYPH, GK_TL, GK_BLT, GK_SCROLL, GK_DIB, GK_TEXT,
       GK_OUT = 0x80, GK_BIG = 1308 };
#define GK2_(type, k) type *: (k) | GK_OUT, const type *: (k)
#define GK_(x) _Generic((x), GK2_(MSG, GK_MSG), GK2_(PAINTSTRUCT, GK_PAINT), GK2_(cw_args, GK_CW), GK2_(wnd_info, GK_INFO), GK2_(WNDCLASSEX_, GK_CLASS), \
    GK2_(send_args, GK_SEND), GK2_(ulw_args, GK_ULW), GK2_(tray_item, GK_TRAY), GK2_(appbar_data, GK_APPBAR), GK2_(glyph_args, GK_GLYPH), \
    GK2_(tl_args, GK_TL), GK2_(blt_args, GK_BLT), GK2_(scroll_args, GK_SCROLL), GK2_(dib_args, GK_DIB), GK2_(text_args, GK_TEXT), default: 0)
typedef u64 (*gui_stub)(u64, u64, u64, u64, u64, u64);
u64  gui_call(gui_stub f, u64 *args, const u8 *kind);
#define TEB_SENDER (*(u32 *)(teb() + 0x1020))      /* MSG.sender of the message this thread got last */
int  gui_get_object(HGDIOBJ h, int size, void *out);
UINT gui_send_input(const void *in, UINT n);
#define SYS_(f, a, b, c, d, e, g, ...) \
    ((GK_(a) | GK_(b) | GK_(c) | GK_(d) | GK_(e) | GK_(g)) ? \
     gui_call(f, (u64[6]){ KA(a), KA(b), KA(c), KA(d), KA(e), KA(g) }, (const u8[6]){ GK_(a), GK_(b), GK_(c), GK_(d), GK_(e), GK_(g) }) : \
     f(KA(a), KA(b), KA(c), KA(d), KA(e), KA(g)))
#else
#define GUI_SYSCALL(name, nr) \
    __asm__(".text\n.globl " #name "\n" #name ":\n mov %rcx, %r10\n mov $" #nr ", %eax\n syscall\n ret\n"); \
    u64 name(u64, u64, u64, u64, u64, u64)
#define SYS_(f, a, b, c, d, e, g, ...) f((u64)(a), (u64)(b), (u64)(c), (u64)(d), (u64)(e), (u64)(g))
#endif
#define SYS(...) SYS_(__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#ifdef __i386__
#define MSG_SENDER(m) TEB_SENDER
#else
#define MSG_SENDER(m) ((m)->sender)
#endif

u64 NtRegisterClass(u64, u64, u64, u64, u64, u64);
u64 NtUnregisterClass(u64, u64, u64, u64, u64, u64);
u64 NtGetClassInfo(u64, u64, u64, u64, u64, u64);
u64 NtCreateWindow(u64, u64, u64, u64, u64, u64);
u64 NtDestroyWindow(u64, u64, u64, u64, u64, u64);
u64 NtWndInfo(u64, u64, u64, u64, u64, u64);
u64 NtShowWindow(u64, u64, u64, u64, u64, u64);
u64 NtSetWindowPos(u64, u64, u64, u64, u64, u64);
u64 NtGetRect(u64, u64, u64, u64, u64, u64);
u64 NtMapPoints(u64, u64, u64, u64, u64, u64);
u64 NtFocus(u64, u64, u64, u64, u64, u64);
u64 NtQuery(u64, u64, u64, u64, u64, u64);
u64 NtGetLong(u64, u64, u64, u64, u64, u64);
u64 NtSetLong(u64, u64, u64, u64, u64, u64);
u64 NtClassLong(u64, u64, u64, u64, u64, u64);
u64 NtText(u64, u64, u64, u64, u64, u64);
u64 NtInvalidate(u64, u64, u64, u64, u64, u64);
u64 NtBeginPaint(u64, u64, u64, u64, u64, u64);
u64 NtEndPaint(u64, u64, u64, u64, u64, u64);
u64 NtGetMessage(u64, u64, u64, u64, u64, u64);
u64 NtPostMessage(u64, u64, u64, u64, u64, u64);
u64 NtTranslate(u64, u64, u64, u64, u64, u64);
u64 NtTimer(u64, u64, u64, u64, u64, u64);
u64 NtKeyState(u64, u64, u64, u64, u64, u64);
u64 NtCursor(u64, u64, u64, u64, u64, u64);
u64 NtCaret(u64, u64, u64, u64, u64, u64);
u64 NtMetrics(u64, u64, u64, u64, u64, u64);
u64 NtProp(u64, u64, u64, u64, u64, u64);
u64 NtFindWindow(u64, u64, u64, u64, u64, u64);
u64 NtListWindows(u64, u64, u64, u64, u64, u64);
u64 NtSetMinTrack(u64, u64, u64, u64, u64, u64);
u64 NtMsgInfo(u64, u64, u64, u64, u64, u64);
u64 NtHitTest(u64, u64, u64, u64, u64, u64);
u64 NtLog(u64, u64, u64, u64, u64, u64);
u64 NtGetDC(u64, u64, u64, u64, u64, u64);
u64 NtReleaseDC(u64, u64, u64, u64, u64, u64);
u64 NtCreateCompatibleDC(u64, u64, u64, u64, u64, u64);
u64 NtDeleteDC(u64, u64, u64, u64, u64, u64);
u64 NtSaveRestoreDC(u64, u64, u64, u64, u64, u64);
u64 NtStock(u64, u64, u64, u64, u64, u64);
u64 NtCreateObj(u64, u64, u64, u64, u64, u64);
u64 NtDeleteObject(u64, u64, u64, u64, u64, u64);
u64 NtSelectObject(u64, u64, u64, u64, u64, u64);
u64 NtGetObject(u64, u64, u64, u64, u64, u64);
u64 NtObjInfo(u64, u64, u64, u64, u64, u64);
u64 NtDCAttr(u64, u64, u64, u64, u64, u64);
u64 NtClip(u64, u64, u64, u64, u64, u64);
u64 NtDraw(u64, u64, u64, u64, u64, u64);
u64 NtBlt(u64, u64, u64, u64, u64, u64);
u64 NtDIB(u64, u64, u64, u64, u64, u64);
u64 NtTextOut(u64, u64, u64, u64, u64, u64);
u64 NtDrawText(u64, u64, u64, u64, u64, u64);
u64 NtTextExtent(u64, u64, u64, u64, u64, u64);
u64 NtTextMetrics(u64, u64, u64, u64, u64, u64);
u64 NtDeviceCaps(u64, u64, u64, u64, u64, u64);
u64 NtScrollWindow(u64, u64, u64, u64, u64, u64);
u64 NtRegion(u64, u64, u64, u64, u64, u64);
u64 NtPortalsDraw(u64, u64, u64, u64, u64, u64);
u64 NtMenuBar(u64, u64, u64, u64, u64, u64);
u64 NtScrollBar(u64, u64, u64, u64, u64, u64);

/* ---- user32.c ---- */
int     list_windows(HWND parent, HWND *out, int max);   /* the children of a window (NULL: top-level windows): how many */
int     wlen(const wchar *s);
void    wcpy(wchar *d, const wchar *s, int n);
int     wicmp(const wchar *a, const wchar *b);
void    a2w(const char *s, wchar *d, int n);
void    w2a(const wchar *s, char *d, int n);
wchar  *a2w_dup(const char *s);
char   *w2a_dup(const wchar *s);
LRESULT send_msg(HWND h, UINT msg, WPARAM wp, LPARAM lp);
void    deliver_sent(void);
/* the size of what ...WindowLongPtr reads or writes: a pointer in the window's extra bytes, all of the kernel's field for the indexes below 0 */
#define LONGSIZE(i) ((i) >= 0 ? (int)sizeof(LONG_PTR) : 8)
void    gui_log(const char *fmt, ...);
LRESULT WINAPI DefWindowProcW(HWND h, UINT msg, WPARAM wp, LPARAM lp);
HWND    WINAPI CreateWindowExW(DWORD ex, const wchar *cls, const wchar *title, DWORD style, int x, int y, int cx, int cy,
                               HWND parent, HMENU menu, HINSTANCE inst, void *param);
BOOL    WINAPI DestroyWindow(HWND h);
BOOL    WINAPI ShowWindow(HWND h, int cmd);
HWND    WINAPI SetFocus(HWND h);
HWND    WINAPI GetFocus(void);
HWND    WINAPI SetCapture(HWND h);
BOOL    WINAPI ReleaseCapture(void);
BOOL    WINAPI EnableWindow(HWND h, BOOL en);
BOOL    WINAPI InvalidateRect(HWND h, const RECT *r, BOOL erase);
BOOL    WINAPI GetClientRect(HWND h, RECT *r);
HDC     WINAPI BeginPaint(HWND h, PAINTSTRUCT *ps);
BOOL    WINAPI EndPaint(HWND h, const PAINTSTRUCT *ps);
BOOL    WINAPI GetMessageW(MSG *m, HWND h, UINT lo, UINT hi);
BOOL    WINAPI TranslateMessage(const MSG *m);
LRESULT WINAPI DispatchMessageW(const MSG *m);
LRESULT WINAPI SendMessageW(HWND h, UINT msg, WPARAM wp, LPARAM lp);
HWND    WINAPI GetParent(HWND h);
BOOL    WINAPI IsWindow(HWND h);
int     WINAPI GetWindowTextW(HWND h, wchar *buf, int n);
void    nc_metrics(UINT style, UINT exstyle, int child, int *l, int *t, int *r, int *b);
void    ctl_register_classes(void);
/* controls2.c: LISTBOX, COMBOBOX, SCROLLBAR, the standard scroll bars */
void    ctl2_register_classes(void);
void    sb_nc_click(HWND h, int ht, LPARAM screen_pt);   /* DefWindowProc: WM_NCLBUTTONDOWN(HTVSCROLL/HTHSCROLL) */
int     ctl_ansi_message(HWND h, UINT msg, WPARAM wp, LPARAM lp, LRESULT *r);   /* SendMessageA of LB_/CB_ strings */
int     WINAPI SetScrollInfo(HWND h, int bar, const void *si, BOOL redraw);
BOOL    WINAPI GetScrollInfo(HWND h, int bar, void *si);
/* comctl32 (win32/comctl32): its window classes, registered with the built-in ones when it is there */
#ifndef COMCTL32_IMPL                    /* (a weak declaration must not reach the definition: mingw ld) */
void    comctl32_register_classes(void) __attribute__((weak));
#else
void    comctl32_register_classes(void);
#endif
void    ctl_forget(HWND h);

/* ---- clipbrd.c: the clipboard, drag and drop glue ---- */
int     clip_put_text(HWND owner, const wchar *t, int n);       /* CF_UNICODETEXT on the system clipboard */
wchar  *clip_get_text(HWND owner, int *n);                      /* proc_alloc'd text from the clipboard, NULL if none */
void    clip_window_destroying(HWND h);                         /* WM_RENDERALLFORMATS for the owner */
LRESULT clip_portals_drag(HWND h, WPARAM wp, LPARAM lp);        /* WM_PORTALS_DRAG -> ole32's hook */
void    clip_fix_message(MSG *m);                               /* WM_DROPFILES token -> HDROP */
extern LRESULT (*user_dd_hook)(HWND h, WPARAM wp, LPARAM lp);
const char *clip_format_name(UINT f, char *buf, int n);
HANDLE  clip_galloc(size_t n);
void   *clip_glock(HANDLE h);
void    clip_gunlock(HANDLE h);
size_t  clip_gsize(HANDLE h);
void    clip_gfree(HANDLE h);
int     WINAPI GetSystemMetrics(int i);
void    WINAPI PostQuitMessage(int code);
BOOL    WINAPI PostMessageW(HWND h, UINT msg, WPARAM wp, LPARAM lp);
int     pd_unit_widths(HDC dc, const wchar *t, int n, int *out);   /* gdi32.c: advance of each UTF-16 unit */

/* WM_PAINT with a DC in wParam and WM_PRINTCLIENT draw a control into the caller's DC (programs paint controls into a picture
 * first, or call the class's procedure from their own WM_PAINT). While the procedure runs BeginPaint(h) gives that DC. */
void    ctl_fill(HWND h, HDC dc, UINT msg, int l, int t, int r, int b);      /* controls.c: with the parent's WM_CTLCOLOR... brush */
LRESULT ctl_paint_into(WNDPROC p, HWND h, HDC dc);               /* user32.c */
#define PAINTABLE(P) static LRESULT WINAPI P##_(HWND h, UINT m, WPARAM w, LPARAM l) { return (m == 0x000F && w) || m == 0x0318 ? ctl_paint_into(P, h, (HDC)w) : P(h, m, w, l); }

/* ---- winmore.c: hooks, what GetMessage does with a mouse message ---- */
u64     NtUserMisc(u64, u64, u64, u64, u64, u64);
void    hook_send(HWND h, UINT msg, WPARAM wp, LPARAM lp);       /* WH_CALLWNDPROC */
LRESULT hook_cbt(int code, WPARAM wp, LPARAM lp);                /* WH_CBT; not 0: refused */
int     hook_msgfilter(int code, MSG *m);                        /* WH_MSGFILTER (dialogs, menus): 1 = handled */
int     msg_taken(MSG *m, int remove);                           /* 0: the message was eaten */
void    nc_calc(HWND h, BOOL full);
HMENU   menu_bar_handle(HWND h);
ULONG_PTR menu_class_name(const wchar *cls);                     /* lpszMenuName as registered (a wide string or a number) */
int     menu_has_bar(HWND h);                                    /* menu.c */
u32    *uicon_cursor(HICON h, int *w, int *hh, int *hx, int *hy);      /* image.c: premultiplied pixels, proc_alloc'd */
/* ---- shellapi.c ---- */
u64     NtShell(u64, u64, u64, u64, u64, u64);
int     spi_set_work_area(const void *rc);

/* ---- menu.c, image.c (resources) ---- */
int     menu_key(HWND h, wchar c);
void    menu_nc_click(HWND h, LPARAM lp);                 /* DefWindowProc: WM_NCLBUTTONDOWN(HTMENU) */
void    menu_class_registered(const void *wcx, int unicode);   /* RegisterClass*: remember lpszMenuName */
void    menu_window_created(HWND h, HMENU menu, const wchar *cls);
void    menu_window_destroyed(HWND h);
int     uicon_is(HICON h);                                /* an icon/cursor object of image.c */
int     uicon_draw(HDC dc, int x, int y, HICON h, int cx, int cy);   /* 0 if h is not one */
int     uicon_draw_ex(HDC dc, int x, int y, HICON h, int cx, int cy, UINT fl);
int     uicon_size(HICON h, int *w, int *hh);
const u32 *uicon_pixels(HICON h, int *w, int *hh);           /* straight ARGB pixels of an icon, NULL if not one */

/* ---- gdi32.c ---- */
HGDIOBJ  WINAPI GetStockObject(int i);
HGDIOBJ  WINAPI SelectObject(HDC hdc, HGDIOBJ o);
COLORREF WINAPI SetTextColor(HDC hdc, COLORREF c);
COLORREF WINAPI SetBkColor(HDC hdc, COLORREF c);
COLORREF WINAPI GetTextColor(HDC hdc);
COLORREF WINAPI GetBkColor(HDC hdc);
int      WINAPI SetBkMode(HDC hdc, int m);
int      WINAPI FillRect(HDC hdc, const RECT *r, HBRUSH b);
int      WINAPI DrawTextW(HDC hdc, const wchar *s, int n, RECT *r, UINT fmt);
HBRUSH   WINAPI GetSysColorBrush(int i);
int      WINAPI GetObjectW(HGDIOBJ h, int size, void *out);
HDC      WINAPI GetDC(HWND h);
int      WINAPI ReleaseDC(HWND h, HDC dc);
/* Portals drawing helpers for the built-in controls (PD_*) */
void pd_fill(HDC dc, int l, int t, int r, int b, u32 c);
void pd_round(HDC dc, int op, int l, int t, int r, int b, int rad, u32 c);
void pd_frame(HDC dc, int l, int t, int r, int b, u32 c);
void pd_circle(HDC dc, float cx, float cy, float rad, u32 c);
void pd_line(HDC dc, float x0, float y0, float x1, float y1, u32 c);
void pd_icon(HDC dc, int x, int y, int size, int kind, const char *name);
void pd_text(HDC dc, int x, int y, u32 c, const wchar *t, int n);
void pd_text_ex(HDC dc, int x, int y, u32 c, const wchar *t, int n, int flags);          /* TL_RTL */
int pd_layout(HDC dc, const wchar *t, int n, int flags, int *out);                      /* TL_CARETS: out[3][n]: left, right, level; the width, -1 without a TrueType font */
u64 NtTextLayout(u64, u64, u64, u64, u64, u64);
const int *pd_widths(HDC dc);     /* [0..94] advances of ' '..'~', [95] height, [96] ascent */

#define WM_MOUSELEAVE 0x02A3
#define PM_REMOVE 1

#endif
