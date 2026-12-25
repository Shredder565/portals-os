/*
 * cc.h - shared declarations of comctl32.dll inside portals.dll (the common
 * controls, version 6 subset): window classes, image lists, TaskDialog.
 * Built on the user32/gdi32 half of the Portals GUI (../../gui/user/u.h).
 */
#ifndef PORTALS_COMCTL32_H
#define PORTALS_COMCTL32_H
#include "../../gui/user/u.h"

void *ctl_state(HWND h, size_t size);              /* gui/user/controls.c: per-control state, freed with the window */

#define WM_NOTIFY 0x004E
#define WM_NOTIFYFORMAT 0x0055
#define WM_CONTEXTMENU 0x007B
#define WM_DRAWITEM 0x002B
#define CCM_SETBKCOLOR 0x2001
#define CCM_SETUNICODEFORMAT 0x2005
#define CCM_GETUNICODEFORMAT 0x2006
#define CCM_SETVERSION 0x2007
#define CCM_GETVERSION 0x2008
#define NM_CLICK (-2)
#define NM_DBLCLK (-3)
#define NM_RETURN (-4)
#define NM_RCLICK (-5)
#define NM_SETFOCUS (-7)
#define NM_KILLFOCUS (-8)
#define NM_CUSTOMDRAW (-12)
#define I_IMAGECALLBACK (-1)
#define LPSTR_TEXTCALLBACKW ((wchar *)(LONG_PTR)-1)
#define CLR_NONE 0xFFFFFFFFu
#define CLR_DEFAULT 0xFF000000u

typedef struct { HWND hwndFrom; UINT_PTR idFrom; UINT code; } NMHDR;
typedef ULONG_PTR DWORD_PTR_;
static inline LRESULT CallWindowProcW_(WNDPROC p, HWND h, UINT m, WPARAM w, LPARAM l) { return p ? p(h, m, w, l) : DefWindowProcW(h, m, w, l); }
typedef struct _IMAGELIST *HIMAGELIST;

/* comctl32.c */
LRESULT cc_notify(HWND from, int code, NMHDR *nm);  /* WM_NOTIFY to the parent (fills hwndFrom/idFrom/code) */
int     cc_parent_unicode(HWND h);                 /* does the parent want W notifications? */
void    cc_register(const wchar *name, WNDPROC proc, UINT style, u32 cursor);
void   *gdi_fn(const char *name);                  /* a gdi32 export (static in gdi32.c) */
void   *user_fn(const char *name);                 /* a user32 export */
int     cc_font_h(HWND h);                         /* height of the window's font */
int     cc_text_w(HDC dc, const wchar *t, int n);  /* advance of a string in dc's font */
int     cc_text_clip(HDC dc, int x, int y, int maxw, u32 c, const wchar *t);   /* text, ending with "..." if too wide */
BOOL    WINAPI ImageList_Draw(HIMAGELIST il, int i, HDC dc, int x, int y, UINT style);
BOOL    WINAPI ImageList_GetIconSize(HIMAGELIST il, int *cx, int *cy);
int     WINAPI ImageList_GetImageCount(HIMAGELIST il);
void    cc_listview_register(void);
void    cc_treeview_register(void);
void    cc_bars_register(void);                     /* bars.c: toolbar, header, rebar, pager */
void    cc_dates_register(void);                    /* dates.c: calendar, date picker, IP address, hot key, link, ComboBoxEx, animation */
int     cc_wstr_from(const void *s, int ansi, wchar *out, int n);   /* text of an A or W structure */
void    cc_wstr_to(const wchar *s, int ansi, void *out, int n);

static inline int cc_info(HWND h, wnd_info *i) { return h && (int)SYS(NtWndInfo, h, i); }
static inline void cc_inval(HWND h) { InvalidateRect(h, NULL, TRUE); }
static inline int cc_key(int vk) { return (SYS(NtKeyState, 0, vk) & 0x8000) != 0; }
static inline void cc_setpos(HWND h, int x, int y, int cx, int cy, UINT flags)
{
    SYS(NtSetWindowPos, h, 0, (u64)(u32)x | (u64)(u32)y << 32, (u64)(u32)cx | (u64)(u32)cy << 32, flags);
    deliver_sent();
}
static inline wchar *cc_wdup(const wchar *s)
{
    int n = wlen(s);
    wchar *d = proc_alloc((size_t)n * 2 + 2);
    if (d) { if (n) memcpy(d, s, (size_t)n * 2); d[n] = 0; }
    return d;
}
#endif
