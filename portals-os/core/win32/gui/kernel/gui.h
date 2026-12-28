/*
 * gui.h - internal declarations of the kernel half of the Portals GUI: the
 * drawing layer (gfx.c), the window manager and compositor (wm.c), window
 * objects and message queues (win32k.c) and GDI (gdi.c).
 *
 * Locking: one lock (w32_lock) protects all of it, like Windows' "user
 * critical section". System calls take it on entry and drop it before they
 * block; the input and compositor threads take it while they work.
 */
#ifndef PORTALS_GUI_H
#define PORTALS_GUI_H

#include "kglue.h"
#include "../shared/w32.h"

typedef struct wnd *wnd_tag_t;

/* ==== gfx.c: surfaces and drawing ======================================== */
typedef struct { int l, t, r, b; } rect_t;                 /* same layout as RECT */
typedef struct { u32 *px; int w, h, stride; } surf_t;      /* px = row 0; stride in pixels, may be < 0 */

static inline int rmin(int a, int b) { return a < b ? a : b; }
static inline int rmax(int a, int b) { return a > b ? a : b; }
static inline rect_t mkrect(int l, int t, int r, int b) { rect_t x = { l, t, r, b }; return x; }
static inline int r_empty(const rect_t *r) { return r->r <= r->l || r->b <= r->t; }
static inline rect_t r_and(rect_t a, rect_t b) { return mkrect(rmax(a.l, b.l), rmax(a.t, b.t), rmin(a.r, b.r), rmin(a.b, b.b)); }
static inline rect_t r_or(rect_t a, rect_t b)
{
    if (r_empty(&a)) return b;
    if (r_empty(&b)) return a;
    return mkrect(rmin(a.l, b.l), rmin(a.t, b.t), rmax(a.r, b.r), rmax(a.b, b.b));
}
static inline rect_t r_off(rect_t a, int dx, int dy) { return mkrect(a.l + dx, a.t + dy, a.r + dx, a.b + dy); }
static inline int r_has(const rect_t *r, int x, int y) { return x >= r->l && x < r->r && y >= r->t && y < r->b; }
#include "region.h"
#define SPX(s, x, y) ((s)->px[(long long)(y) * (s)->stride + (x)])

/* fonts: a request (face name, height, weight, italic...) drawn with a TrueType
 * face (font.c) when one is loaded, else with our 8x16 bitmap font scaled
 * 1x-4x (2x and 4x smoothed), proportional or fixed */
typedef struct finst finst;
typedef struct gfont {
    int scale, bold, italic, underline, strike, fixed;   /* also the bitmap font's parameters */
    int height, weight;            /* LOGFONT lfHeight (< 0 em, > 0 cell, 0 default) and lfWeight (0 = bold ? 700 : 400) */
    wchar face[32];                /* LOGFONT lfFaceName ("" = the UI font) */
    finst *tt; u32 gen, key;       /* the TrueType instance it resolved to (font.c): valid while gen == font_gen and key == the request's hash */
} gfont;
extern gfont g_font_ui, g_font_bold, g_font_fixed, g_font_title;

void gfx_init(void);
static inline u32 g_blend(u32 d, u32 s, int a)        /* a = 0..256 */
{
    u32 rb = (((s & 0xFF00FF) * a + (d & 0xFF00FF) * (256 - a)) >> 8) & 0xFF00FF;
    u32 g = (((s & 0x00FF00) * a + (d & 0x00FF00) * (256 - a)) >> 8) & 0x00FF00;
    return rb | g;
}
void g_fill(surf_t *s, rect_t clip, rect_t r, u32 c);
void g_fill_blend(surf_t *s, rect_t clip, rect_t r, u32 c, int a);
void g_fill_round(surf_t *s, rect_t clip, rect_t r, int rad, u32 c);
void g_frame_round(surf_t *s, rect_t clip, rect_t r, int rad, u32 c);
void g_frame(surf_t *s, rect_t clip, rect_t r, u32 c);
void g_pixel(surf_t *s, rect_t clip, int x, int y, u32 c);
void g_line(surf_t *s, rect_t clip, int x0, int y0, int x1, int y1, u32 c, int width);
void g_line_aa(surf_t *s, rect_t clip, float x0, float y0, float x1, float y1, u32 c);
void g_ellipse(surf_t *s, rect_t clip, rect_t r, int fill, u32 fc, int outline, u32 oc, int ow);
void g_circle_aa(surf_t *s, rect_t clip, float cx, float cy, float rad, u32 c);
void g_blit(surf_t *d, rect_t clip, int dx, int dy, const surf_t *src, int sx, int sy, int w, int h);
void g_stretch(surf_t *d, rect_t clip, rect_t dr, const surf_t *src, rect_t sr);
int  g_char_w(const gfont *f, u32 cp);          /* advance of one code point */
int  g_text_w(const gfont *f, const wchar *s, int n);   /* UTF-16, surrogate pairs */
int  g_font_h(const gfont *f);
int  g_font_ascent(const gfont *f);
void g_font_lines(const gfont *f, int *ul_y, int *ul_th, int *st_y);   /* underline / strike-out, from the cell top */
void g_unit_widths(const gfont *f, const wchar *s, int n, int *out);   /* per UTF-16 unit (low surrogates 0) */

/* ==== font.c: TrueType faces, matching, glyph cache ======================= */
extern u32 font_gen;
void   font_init(void);
void   font_start(void);                 /* read C:\PORTALS\FONTS (once; a kernel thread) */
void   font_wait_ready(u64 ms);
finst *font_resolve(const gfont *f);             /* NULL: no TrueType font, use the bitmap font */
int    font_cp_w(finst *in, u32 cp);
int    font_text_w(finst *in, const wchar *s, int n);
void   font_unit_widths(finst *in, const wchar *s, int n, int *out);
int    font_text(surf_t *s, rect_t clip, int x, int y, const wchar *t, int n, finst *in, u32 c, int flags, const int *dx);   /* TL_RTL */
int    font_glyphs(surf_t *s, rect_t clip, int x, int y, const u16 *g, int n, finst *in, u32 c, const int *adv, const int *off);
u64    gdi_glyph_out(const tl_args *a);                                     /* gdi.c: NR_TextLayout, TL_GLYPHOUT */
void   font_info(finst *in, int *height, int *asc, int *desc, int *ext, int *avg, int *maxw);
void   font_lines(finst *in, int *ul, int *ul_th, int *st);
int    font_em(finst *in);
int    font_weight(finst *in);
int    font_fixed(finst *in);
const char *font_family(finst *in);
int    font_has_glyph(finst *in, u32 cp);
void   font_syscalls_register(void);
void   font_process_exit(u32 pid);
void   wm_fonts_changed(void);           /* wm.c: the font set changed while the desktop is on: redraw */
void   wm_drag_image(const wchar *label, int on, int effect);   /* wm.c: the label that follows the pointer while dragging */
/* clipbrd.c: the clipboard and drag and drop broker */
void   clip_syscalls_register(void);
int    clip_name(u32 id, wchar *out, int n);
void   clip_window_destroyed(wnd_tag_t w);
void   clip_thread_exit(u32 tid, u32 pid);

int  g_text(surf_t *s, rect_t clip, int x, int y, const wchar *t, int n, const gfont *f, u32 c);
int  g_text_ex(surf_t *s, rect_t clip, int x, int y, const wchar *t, int n, const gfont *f, u32 c, int flags, const int *dx);   /* TL_RTL; advances */
int  g_text_a(surf_t *s, rect_t clip, int x, int y, const char *t, const gfont *f, u32 c);
int  g_text_w_a(const gfont *f, const char *t);
void g_icon(surf_t *s, rect_t clip, int x, int y, int size, int kind, const char *name);
void g_cursor(surf_t *s, rect_t clip, int x, int y, int kind);
void g_cursor_rect(int kind, int x, int y, rect_t *r);
void g_cursor_image(u32 *px, int w, int h, int hx, int hy);


/* ==== window objects (user32.c) ========================================== */
typedef struct wclass {
    struct wclass *next;
    u32     pid;                   /* process that registered it */
    u16     atom;
    wchar   name[64];
    UINT    style;
    WNDPROC proc;
    int     unicode;
    int     cls_extra, wnd_extra;
    HINSTANCE inst;
    HICON   icon, icon_sm;
    HCURSOR cursor;
    HBRUSH  bg;
    long long cls_data[8];
} wclass;

typedef struct wnd {
    u32     magic;
    HWND    hwnd;
    struct wnd *parent, *owner_wnd;
    struct wnd *child, *next;      /* children: first = topmost */
    struct wnd *znext;             /* top-level z-order list, first = topmost */
    wclass *cls;
    WNDPROC proc;                  /* a user-mode address, valid in the owner process */
    int     unicode;
    u32     tid, pid;              /* owning thread (message queue) and process */
    UINT    style, exstyle;
    int     x, y, w, h;            /* window rect: screen (top-level) or parent client coords */
    int     ncl, nct, ncr, ncb;    /* non-client insets */
    wchar  *text;  int textcap;
    ULONG_PTR id;                  /* control id / menu */
    HINSTANCE inst;
    LONG_PTR userdata;
    u8     *extra;  int cbextra;
    surf_t  surf;                  /* top-level windows: their own pixels (incl. frame) */
    rgn_t   upd;  int erase;       /* what WM_PAINT has to draw, client coordinates; WM_ERASEBKGND is due */
    int     intpaint;              /* RDW_INTERNALPAINT: WM_PAINT comes without an update region too */
    rgn_t  *rgn;                   /* SetWindowRgn: window coordinates, NULL = the whole rectangle */
    int     destroying, minimized, maximized;
    int     msgonly;                     /* a message-only window (parent HWND_MESSAGE): never on the screen */
    rect_t  restore;
    HICON   icon;
    HFONT   font;
    void   *ctl;                   /* built-in control state */
    int     hot, pressed;          /* caption button under the mouse / pressed */
    int     created;
    int     minw, minh;            /* WM_GETMINMAXINFO, reported by user mode */
    int     nc_custom;             /* the program's WM_NCCALCSIZE gave other insets than the style (UM_NCINSETS) */
    int     menu_h, menu_hot;      /* menu bar (NR_MenuBar): height (0 = none), highlighted item (-1 = none) */
    wchar  *menu_items;            /* its items: "File\0Edit\0\0" */
    int     sb[2][6];              /* standard scroll bars (SB_HORZ, SB_VERT): SBI_* (NR_ScrollBar) */
    /* shell.c: the shell interface */
    int     shell_listed;          /* the shell hook windows were told about it (HSHELL_WINDOWCREATED) */
    u32     lw_key; u8 lw_alpha, lw_flags;   /* SetLayeredWindowAttributes: colour key, alpha, LWA_* */
    u8      corner;                /* DWMWA_WINDOW_CORNER_PREFERENCE: 0 default, 1 square, 2 round, 3 small round */
    u8      glass;                 /* DwmEnableBlurBehindWindow: the client area's pixels have (premultiplied) alpha */
    u32     ring;                  /* DWMWA_BORDER_COLOR | 0x80000000 when set */
    u32    *icon_px;               /* 32 x 32 straight ARGB (SH_WNDICON), or NULL: the letter tile */
    struct wshare *share;          /* share.c: present buffers shared with the process (OpenGL / Direct3D), or NULL */
} wnd;

void g_wnd_icon(surf_t *s, rect_t clip, int x, int y, int size, const wnd *w);      /* wm.c */
#define LWF_PIXELS 4            /* lw_flags: UpdateLayeredWindow, the pixels have their own (premultiplied) alpha */
#define WND_MAGIC 0x574E4421u
wnd *wnd_get(HWND h);              /* NULL if not a live window */
wnd *wnd_top(wnd *w);              /* top-level ancestor */
int  wnd_visible(wnd *w);          /* it and all its parents visible */
void wnd_client_screen(wnd *w, int *x, int *y);   /* client origin on the screen */
void wnd_window_screen(wnd *w, int *x, int *y);   /* window origin on the screen */
void wnd_origin_in_top(wnd *w, int *x, int *y);   /* window origin inside the top-level surface */
rect_t wnd_client_clip_in_top(wnd *w);            /* visible client area in top-level surface coords */
void nc_metrics(UINT style, UINT exstyle, int child, int *l, int *t, int *r, int *b);
int  wnd_min_track(wnd *w, int *minw, int *minh);
void wnd_post(wnd *w, UINT msg, WPARAM wp, LPARAM lp);
void wnd_invalidate(wnd *w, const rect_t *client_rect, int erase);
void wnd_invalidate_rgn(wnd *w, const rgn_t *client_rgn, int erase);
void wnd_scroll_children(wnd *w, const rect_t *client_rect, int dx, int dy);
u64  wnd_region_op(int op, HWND h, HRGN rgn, int c, int d);     /* NR_Region: the operations on windows */
void wnd_set_pos(wnd *w, int x, int y, int cx, int cy, int move, int size);
void wnd_activate(wnd *w, int how);
void wnd_set_focus(wnd *w);
void wnd_destroy(wnd *w);
void wnd_show(wnd *w, int cmd);
void wnd_set_text(wnd *w, const wchar *t);
extern wnd *g_active, *g_focus, *g_capture;

/* ==== message queues (one per thread) ==================================== */
void queue_post(u32 tid, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, int sent);
void wnd_post_sent(wnd *w, UINT msg, WPARAM wp, LPARAM lp);   /* "SendMessage" from the kernel: delivered by the owner's message loop */
void user_thread_exit(u32 tid, u32 pid, int last);
extern u8 g_async_keys[256];       /* GetAsyncKeyState (as keys are pressed) */
extern spinlock_t w32_lock;
#define W32_LOCK() spin_lock(&w32_lock)
#define W32_UNLOCK() spin_unlock(&w32_lock)

/* ==== wm.c: window manager and compositor ================================ */
extern int  g_gui_active;          /* the desktop owns the screen */
extern int  g_scr_w, g_scr_h;
extern int  g_mouse_x, g_mouse_y, g_mouse_buttons;
#define TASKBAR_H 48
#define CAPTION_H 32
int  gui_enter(void);              /* take over the screen, start the desktop threads (lock held) */
void gui_maybe_leave(void);        /* the last window closed and nobody asked for the desktop */
void wm_kick(void);                /* something to compose: wake the compositor */
void wm_dirty(rect_t r);           /* screen rectangle must be composed again */
void wm_dirty_window(wnd *w);
void wm_dirty_surface(wnd *top, rect_t r);   /* r in top-level surface coords */
/* share.c: shared window surfaces */
int  share_compose(wnd *w, surf_t *src, rect_t *client);   /* 1: compose w's client area (screen rect *client) from *src */
void share_window_gone(wnd *w);
void share_process_gone(u32 pid);
void share_free_gone(void);       /* after W32_UNLOCK: frees what share_process_gone took out */
void share_syscalls_register(void);
void wm_window_added(wnd *w);
void wm_window_removed(wnd *w);
void wm_window_changed(wnd *w);    /* title, icon, state: taskbar and frame */
void wm_window_resized(wnd *w);    /* re-allocate the surface */
void wm_raise(wnd *w);
void wm_paint_nc(wnd *w);
int  wm_hit_test(wnd *top, int sx, int sy);
int  wm_sb_hit(wnd *w, int sx, int sy);           /* HTVSCROLL / HTHSCROLL if (sx, sy) is on a scroll bar of w, else 0 */
int  wm_menu_item(wnd *w, int i, rect_t *r);   /* menu bar item i, window coordinates; 0 if none */
void wm_set_cursor(int kind);
int  wm_cursor_kind_from_handle(HCURSOR h);
void wm_caret_create(wnd *w, int width, int height);
void wm_caret_destroy(void);
void wm_caret_show(wnd *w, int show);
void wm_caret_pos(int x, int y);
/* the display (kapi.h "displays"): resolution changes and benchmarks (lock held) */
#define GPU_MODES_MAX 48
int  wm_set_display_mode(int w, int h, int hz);   /* 0 ok, -2 mode not possible, -1 failed */
void wm_bench(int frames);
extern int g_desktop_w, g_desktop_h, g_user_mode_set;
extern int g_cursor_mode;          /* 0 hardware cursor when the display has one, 1 software only */
void wm_caret_get(int *x, int *y);
void wm_work_area(rect_t *r);
void wm_stats(void);
extern wnd *g_ztop;
surf_t *wm_screen_surface(void);

/* ==== shell.c: the shell interface (hook windows, taskman, work area, hot keys, tray) ==== */
int  shell_active(void);                     /* a shell program's taskbar exists: the built-in taskbar and Start menu are off */
wnd *shell_taskman_window(void);             /* SetTaskmanWindow: the shell's taskbar */
wnd *shell_desktop_window(void);             /* SetShellWindow: stays at the bottom of the z-order */
wnd *shell_taskman_window(void);
int  shell_work_area(rect_t *r, int W, int H);   /* 1 if the shell decides the work area */
void shell_window_update(wnd *w, int redraw);    /* a top-level window's state changed */
void shell_window_activated(wnd *w);
void shell_window_gone(wnd *w);
void shell_thread_exit(u32 tid);
void shell_notify(int code, HWND h);
int  shell_hotkey(UINT vk, UINT mods, int repeat);
int  shell_win_key(void);
void shell_syscalls_register(void);
extern u32 g_theme_accent;                  /* wm.c: the accent colour and dark mode the shell program set (SH_THEME) */
extern int g_theme_dark;
void wm_set_theme(u32 accent, int dark);
void shell_load_settings(void);              /* the desktop starts: the time zone from the registry (no lock held) */
void display_load_saved(void);               /* display.c: the saved display mode (CDS_UPDATEREGISTRY) for the desktop (no lock held) */
void wm_shell_changed(void);                 /* wm.c: the shell came or went: z-order, taskbar, repaint */
void wm_request_power(int what);             /* wm.c: 1 shut down, 2 restart, 3 back to the console (done by the input thread) */
extern u64 g_last_input_ms;
void wm_set_cursor_image(u32 *argb, int w, int h, int hx, int hy);   /* premultiplied; taken over */
int  wm_cursor_state(void);                  /* UM_CURSORINFO */
void wm_warp(int x, int y);                  /* the pointer goes there, as if it had been moved */
int  wm_begin_drag(wnd *w, int ht);          /* the left button is down: move (HTCAPTION) or size w until it goes up */
extern int g_cursor_hidden;                  /* ShowCursor: below zero */

/* ==== usermisc.c ========================================================== */
int  um_cage(int *x, int *y);
void um_process_gone(u32 pid);
u64  user_send_op(int op, u64 a, u64 b, u64 c, u64 d);       /* win32k.c: UM_SEND .. UM_DATA (no lock held) */
u64  user_queue_status(void);
void user_discard(HWND h, UINT lo, UINT hi);
void validate_all(wnd *w);
int  gdi_copy_from(HDC src, surf_t *d, int sx, int sy, int w, int h);       /* gdi.c: pixels with their alpha */

/* ==== gdi32.c ============================================================ */
HDC   gdi_window_dc(wnd *w, int client, rgn_t *paint);                /* window/client DC; paint: BeginPaint's update region (taken over) or NULL */
int   gdi_rgn_take(HRGN h, rgn_t *out);   /* out = a copy of a region object; -1: there is none */
int   gdi_rgn_put(HRGN h, const rgn_t *in);
void  gdi_release_window_dc(HDC h);
void  gdi_process_exit(u32 pid);
HFONT gdi_stock_font(int which);
HFONT gdi_dc_font(HDC h);             /* the font selected into a DC */
const gfont *gdi_font_of(HFONT f);    /* never NULL */
HBRUSH gdi_sys_brush(int index);
u32   gdi_brush_color(HBRUSH b, int *is_null);
COLORREF gdi_sys_color(int index);
HGDIOBJ gdi_stock(int i);

/* ==== helpers ============================================================ */
int   wstrlen(const wchar *s);
void  wstrcpyn(wchar *d, const wchar *s, int n);
int   wstricmp(const wchar *a, const wchar *b);
void  a2w(const char *s, wchar *d, int n);       /* UTF-8 -> UTF-16, NUL-terminated */
int   ucopy_w(wchar *d, const wchar *user_s, int n);   /* a wide string from user memory; -1 if bad */
void  w2a(const wchar *s, char *d, int n);
wchar *wdup(const wchar *s);

#endif
