/*
 * wm.c - the Portals desktop: window manager and compositor.
 *
 * It runs in two kernel threads: "gui-input" turns input events (kapi.h
 * queue: PS/2 keyboard, drivers/input/ps2mouse.c) into window messages and
 * handles title bars, borders, the taskbar and the Start menu; "gui-compose"
 * composes the screen when something changed, blinks the caret and keeps
 * the clock right. Both take w32_lock while they work.
 *
 * Composition. Every top-level window has its own pixels (window->surf, the
 * frame included); programs and the built-in controls draw into them. The
 * screen is composed in a back buffer from, bottom to top: the wallpaper,
 * the windows (soft shadow, rounded corners with anti-aliased edges), the
 * taskbar, the Start menu, a toast, the text caret and the mouse pointer.
 * Only rectangles that changed ("dirty") are composed and copied to the
 * framebuffer, and only when something changed: an idle desktop costs no
 * CPU: both threads sleep until an input event or a change wakes them.
 *
 * Display (core/drivers/gpu via kapi.h "displays"): the desktop runs on
 * display_primary(). After composing, the dirty rectangles are copied to the
 * driver's framebuffer and handed to its present() (damage: virtio-gpu and
 * VMware SVGA send just those rectangles to the host). When the framebuffer
 * is ordinary RAM in our pixel format (virtio-gpu) the screen is composed
 * right into it (no copy). With a hardware cursor plane the pointer is not
 * composed at all: moving it is one cursor_move() call, nothing is redrawn.
 * Mode changes (ChangeDisplaySettingsEx, the shell command "mode") rebuild
 * the screen buffers and wallpaper, re-lay out the taskbar, maximised and
 * off-screen windows, and post WM_DISPLAYCHANGE (wm_set_display_mode).
 *
 * Input. Mouse and keyboard messages go to the window under the pointer /
 * with the focus; the window manager itself handles what Windows handles in
 * its own code: dragging title bars, resizing from the borders, the
 * minimise/maximise/close buttons, the taskbar and the Start menu.
 */
#include "gui.h"

int g_gui_active, g_scr_w, g_scr_h;
int g_mouse_x, g_mouse_y, g_mouse_buttons;
wnd *g_ztop;

static fb_info_t fb;
static int fb_native, threads_started;
/* display (drivers/gpu) */
static display_t *dpy;
static int zero_copy;               /* back.px is the display's own framebuffer (RAM, XRGB) */
static int hw_cursor;               /* the pointer is the display's cursor plane */
static int hw_cursor_kind = -1, hw_cursor_x = -1, hw_cursor_y = -1;
static int gfx_ready;
static u32 *back_mem;               /* our own back buffer when not zero_copy */
int g_cursor_mode;                  /* 0 auto (hardware when the display has it), 1 software only */
static volatile int display_changed; /* hot-plug / mode event from the display layer */
static u64 st_cursor_moves;
int g_desktop_w, g_desktop_h;       /* the mode the user chose (the desktop comes back in it) */
int g_user_mode_set;                /* set by ChangeDisplaySettings / "mode": hot-plug no longer follows the monitor */
static kevent_t wm_ev, desktop_done;
static surf_t back;                 /* the composed screen */
static u32 *wall;                   /* wallpaper, W*H */
static surf_t taskbar, startm;
static int cursor_kind;
static int desktop_mode;
static char pending_launch[64];

#define MAXDIRTY 24
static rect_t dirty[MAXDIRTY];
static int ndirty;
static u64 last_compose_ms;

/* statistics: composed frames and pixels, time the CPU spent halted */
static u64 st_frames, st_pixels, st_work_tsc, st_start_tsc, st_compose_tsc, st_events;

/* drag state */
enum { DRAG_NONE, DRAG_MOVE, DRAG_SIZE, DRAG_CAPBTN };
static int drag, drag_ht, drag_mx, drag_my;
static rect_t drag_rect;
static wnd *drag_w;
static u64 last_click_ms;
static int last_click_x, last_click_y;
static HWND last_click_hwnd;
static int last_click_btn;

/* caret (one per desktop, like Windows' system caret) */
static wnd *caret_w;
static int caret_x, caret_y, caret_cw, caret_ch, caret_shown, caret_on;
static u64 caret_toggle_ms;

/* taskbar and Start menu */
#define MAXTB 32
static struct { HWND h; rect_t r; } tb_btn[MAXTB];
static int tb_n, tb_hot = -2;
static rect_t tb_start_r;
static int clock_minute = -1;
static int start_open, start_hot = -1, start_pressed = -1, eat_up;
static rect_t start_r;
#define MAXAPPS 48
static char apps[MAXAPPS][40];
static rect_t app_r[MAXAPPS];
static int napps;
enum { SB_CONSOLE = 100, SB_RESTART, SB_SHUTDOWN };
static rect_t sb_r[3];
static char toast[120];
static u64 toast_until;
static rect_t toast_r;
static u64 tsc_hz;
static int pending_power;

#define R 8                         /* window corner radius */
#define SH 14                       /* shadow size */
#define SH_DY 4
static u8 cov_tab[R][R], ring_tab[R][R];
static u8 sh_tab[SH + 1][SH + 1];

static void taskbar_draw(void);
static void wm_kick_input(void);
static void blit_layered(wnd *w, rect_t wr, rect_t d, int rounded, u32 outline);
static void start_draw(void);
static void wm_compose(void);
static void gui_leave_locked(void);
static __attribute__((unused)) void desktop_cmd(const char *args);
static void set_hover(wnd *w);
static void caret_dirty(void);
static void display_check(void);
static void hw_cursor_setup(void);

/* ---- dirty rectangles ------------------------------------------------- */
void wm_dirty(rect_t r)
{
    if (!g_gui_active) return;
    r = r_and(r, mkrect(0, 0, g_scr_w, g_scr_h));
    if (r_empty(&r)) return;
    wm_kick();                                /* the compositor may be asleep for up to 1 s (media: frames drawn with GetDC) */
    for (int i = 0; i < ndirty; i++) {
        rect_t u = r_or(dirty[i], r);
        long long au = (long long)(u.r - u.l) * (u.b - u.t);
        long long a1 = (long long)(dirty[i].r - dirty[i].l) * (dirty[i].b - dirty[i].t);
        long long a2 = (long long)(r.r - r.l) * (r.b - r.t);
        if (au <= (a1 + a2) * 5 / 4 + 4096) { dirty[i] = u; return; }
    }
    if (ndirty == MAXDIRTY) {
        for (int i = 1; i < ndirty; i++) dirty[0] = r_or(dirty[0], dirty[i]);
        ndirty = 1;
        dirty[0] = r_or(dirty[0], r);
        return;
    }
    dirty[ndirty++] = r;
}

static int framed(wnd *w) { return !(w->style & WS_CHILD) && (w->ncl || w->nct || (w->nc_custom && (w->style & (WS_THICKFRAME | WS_CAPTION)))); }

void wm_dirty_window(wnd *w)
{
    if (!g_gui_active || !w) return;
    int x, y;
    wnd_window_screen(w, &x, &y);
    rect_t r = mkrect(x, y, x + w->w, y + w->h);
    if (!w->parent && (framed(w) || w->corner >= 2)) r = mkrect(r.l - SH, r.t - SH, r.r + SH, r.b + SH + SH_DY);
    wm_dirty(r);
}

void wm_dirty_surface(wnd *top, rect_t r)
{
    if (!g_gui_active || !top || top->parent || top->minimized || !(top->style & WS_VISIBLE)) return;
    wm_dirty(r_off(r, top->x, top->y));
}

/* ---- non-client metrics and drawing ----------------------------------- */
void nc_metrics(UINT style, UINT exstyle, int child, int *l, int *t, int *r, int *b)
{
    int e = (exstyle & WS_EX_CLIENTEDGE) ? 2 : 0;
    if (child) {
        int bw = (style & WS_BORDER) ? 1 : 0;
        if (e) bw = 1;
        *l = *r = *t = *b = bw;
    } else {
        if ((style & WS_CAPTION) == WS_CAPTION) { *l = *r = *b = 1; *t = CAPTION_H; }
        else if (style & (WS_BORDER | WS_THICKFRAME | WS_DLGFRAME)) { *l = *r = *t = *b = 1; }
        else { *l = *r = *t = *b = 0; }
        *l += e; *r += e; *t += e; *b += e;
    }
    if (style & WS_VSCROLL) *r += SB_SIZE;      /* standard scroll bars: inside the border */
    if (style & WS_HSCROLL) *b += SB_SIZE;
}

/* the standard scroll bars of w, in window coordinates (0 = none) */
static int sb_rect(wnd *w, int bar, rect_t *r)
{
    if (bar == 1 && (w->style & WS_VSCROLL)) {
        int l = w->w - w->ncr;
        *r = mkrect(l, w->nct, l + SB_SIZE, w->h - w->ncb);
        return !r_empty(r);
    }
    if (bar == 0 && (w->style & WS_HSCROLL)) {
        int t = w->h - w->ncb;
        *r = mkrect(w->ncl, t, w->w - w->ncr, t + SB_SIZE);
        return !r_empty(r);
    }
    return 0;
}

int wm_sb_hit(wnd *w, int sx, int sy)
{
    if (!(w->style & (WS_VSCROLL | WS_HSCROLL))) return 0;
    int ox, oy;
    wnd_window_screen(w, &ox, &oy);
    rect_t r;
    if (sb_rect(w, 1, &r) && r_has(&r, sx - ox, sy - oy)) return HTVSCROLL;
    if (sb_rect(w, 0, &r) && r_has(&r, sx - ox, sy - oy)) return HTHSCROLL;
    return 0;
}

/* Windows 11 look: a light track, small arrow glyphs, a rounded thumb */
static void sb_draw(surf_t *s, rect_t clip, wnd *w, int ox, int oy)
{
    for (int bar = 0; bar < 2; bar++) {
        rect_t r;
        if (!sb_rect(w, bar, &r)) continue;
        r = r_off(r, ox, oy);
        const int *sb = w->sb[bar];
        int vert = bar == 1, len = vert ? r.b - r.t : r.r - r.l, arrow, t0, t1;
        sb_layout(len, SB_SIZE, sb, &arrow, &t0, &t1);
        int pressed = (sb[SBI_FLAGS] >> SBF_PRESSED_SHIFT) & 0xF;
        g_fill(s, clip, r, 0xF9F6F3);
        for (int k = 0; k < 2; k++) {                       /* arrows: small filled triangles */
            int dis = sb[SBI_FLAGS] & (k ? SBF_DISABLE_RD : SBF_DISABLE_LU) || t1 == t0;
            u32 c = dis ? 0xCFC5BB : (pressed == (k ? SBP_LINEDOWN : SBP_LINEUP)) ? 0x4E3A2C : 0x8F8277;
            float cx, cy;
            if (vert) { cx = r.l + SB_SIZE / 2.0f; cy = k ? r.b - arrow / 2.0f : r.t + arrow / 2.0f; }
            else { cy = r.t + SB_SIZE / 2.0f; cx = k ? r.r - arrow / 2.0f : r.l + arrow / 2.0f; }
            for (int i = 0; i < 4; i++) {                       /* row i of the triangle: tip first */
                if (vert) { int y = k ? (int)cy + 2 - i : (int)cy - 2 + i; g_fill(s, clip, mkrect((int)cx - i, y, (int)cx + i + 1, y + 1), c); }
                else { int x = k ? (int)cx + 2 - i : (int)cx - 2 + i; g_fill(s, clip, mkrect(x, (int)cy - i, x + 1, (int)cy + i + 1), c); }
            }
        }
        if (t1 > t0) {
            u32 c = pressed == SBP_THUMB ? 0x6B5D52 : 0xA89C90;
            rect_t tr = vert ? mkrect(r.l + 4, r.t + t0 + 1, r.r - 4, r.t + t1 - 1) : mkrect(r.l + t0 + 1, r.t + 4, r.l + t1 - 1, r.b - 4);
            g_fill_round(s, clip, tr, 4, c);
        }
    }
    if ((w->style & WS_VSCROLL) && (w->style & WS_HSCROLL)) {       /* the corner between them */
        int l = w->w - w->ncr, t = w->h - w->ncb;
        g_fill(s, clip, mkrect(ox + l, oy + t, ox + l + SB_SIZE, oy + t + SB_SIZE), 0xF9F6F3);
    }
}

/* caption buttons: 0 close, 1 maximise/restore, 2 minimise */
static int cap_has(wnd *w, int which)
{
    if ((w->style & WS_CAPTION) != WS_CAPTION || !(w->style & WS_SYSMENU)) return 0;
    if (which == 0) return 1;
    return (w->style & (WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) && !(w->exstyle & WS_EX_TOOLWINDOW);
}

static rect_t cap_btn(wnd *w, int which)
{
    int bw = 46, x = w->w - 1 - bw * (which + 1);
    return mkrect(x, 1, x + bw, CAPTION_H);
}

void g_wnd_icon(surf_t *s, rect_t clip, int x, int y, int size, const wnd *w)      /* the window's own icon, else a tile with its first letter */
{
    if (!w->icon_px) {
        char nm[40];
        w2a(w->text ? w->text : (const wchar *)L"", nm, sizeof nm);
        g_icon(s, clip, x, y, size, ICON_APP, nm);
        return;
    }
    clip = r_and(clip, mkrect(0, 0, s->w, s->h));
    for (int j = 0; j < size; j++) for (int i = 0; i < size; i++) {                      /* the mean of the pixels it covers */
        if (x + i < clip.l || x + i >= clip.r || y + j < clip.t || y + j >= clip.b) continue;
        const int x0 = i * 32 / size, y0 = j * 32 / size, x1 = rmax((i + 1) * 32 / size, x0 + 1), y1 = rmax((j + 1) * 32 / size, y0 + 1);
        u32 a = 0, r = 0, g = 0, b = 0, n = 0;
        for (int v = y0; v < y1; v++) for (int u = x0; u < x1; u++) { const u32 p = w->icon_px[v * 32 + u], k = p >> 24; a += k; r += (p >> 16 & 255) * k; g += (p >> 8 & 255) * k; b += (p & 255) * k; n++; }
        if (!a) continue;
        u32 *d = &s->px[(y + j) * s->stride + x + i];
        *d = (*d & 0xFF000000u) | (g_blend(*d, (r / a) << 16 | (g / a) << 8 | b / a, (int)(a / n + 1)) & 0xFFFFFF);
    }
}
void wm_paint_nc(wnd *w)
{
    if (!w || w->destroying) return;
    wnd *top = wnd_top(w);
    if (!top->surf.px) return;
    surf_t *s = &top->surf;
    if (w->parent) {                          /* a child with a border and/or scroll bars */
        if (!w->ncl && !w->ncr && !w->ncb) return;
        for (wnd *p = w; p; p = p->parent) if (!(p->style & WS_VISIBLE)) { w->created |= 2; return; }          /* nothing of it shows: when it does */
        int x, y;
        wnd_origin_in_top(w, &x, &y);
        rect_t clip = r_and(mkrect(0, 0, s->w, s->h), wnd_client_clip_in_top(w->parent));
        if (w->ncl) {
            u32 c = (w == g_focus && (w->exstyle & WS_EX_CLIENTEDGE)) ? g_theme_accent : TH_CTRL_BORDER;
            g_frame(s, clip, mkrect(x, y, x + w->w, y + w->h), c);
            if (w->ncl > 1) g_frame(s, clip, mkrect(x + 1, y + 1, x + w->w - 1, y + w->h - 1), TH_WINDOW);
        }
        if (w->style & (WS_VSCROLL | WS_HSCROLL)) sb_draw(s, r_and(clip, wnd_client_clip_in_top(w->parent)), w, x, y);
        wm_dirty_surface(top, mkrect(x, y, x + w->w, y + w->h));
        return;
    }
    rect_t clip = mkrect(0, 0, s->w, s->h);
    int active = (w == g_active);
    u32 bar = active ? TH_BAR : TH_BAR_INACTIVE, text = active ? TH_TEXT : TH_TEXT_INACTIVE;
    u32 outline = active ? TH_OUTLINE : TH_OUTLINE_INACTIVE;
    if (w->nct >= CAPTION_H && (w->style & WS_CAPTION) == WS_CAPTION) {
        g_fill(s, clip, mkrect(0, 0, w->w, w->nct), bar);
        int tx = 12;
        if (!(w->exstyle & WS_EX_TOOLWINDOW)) {
            g_wnd_icon(s, clip, 12, 8, 16, w);
            tx = 38;
        }
        int right = w->w - 8;
        for (int i = 0; i < 3; i++) if (cap_has(w, i)) right = cap_btn(w, i).l;
        rect_t tclip = r_and(clip, mkrect(0, 0, right - 4, w->nct));
        if (w->text) g_text_ex(s, tclip, tx, (CAPTION_H - g_font_h(&g_font_title)) / 2, w->text, wstrlen(w->text), &g_font_title, text, w->exstyle & 0x2000 ? TL_RTL : 0, NULL);   /* WS_EX_RTLREADING */
        if (w->menu_h) {                      /* the menu bar under the caption (items from user32 SetMenu) */
            rect_t mb = mkrect(1, CAPTION_H, w->w - 1, CAPTION_H + w->menu_h);
            g_fill(s, clip, mb, g_theme_dark ? 0x2B1D14 : 0xFAF6F2);
            g_fill(s, clip, mkrect(1, mb.b - 1, w->w - 1, mb.b), g_theme_dark ? 0x3E2C20 : 0xEAE2DA);
            rect_t ir;
            const wchar *it = w->menu_items;
            for (int i = 0; it && *it && wm_menu_item(w, i, &ir); i++, it += wstrlen(it) + 1) {
                if (i == w->menu_hot) g_fill_round(s, clip, mkrect(ir.l, ir.t + 2, ir.r, ir.b - 3), 4, g_theme_dark ? 0x45322A : 0xE9DDD1);
                g_text(s, r_and(clip, mb), ir.l + 10, ir.t + (w->menu_h - g_font_h(&g_font_ui)) / 2 - 1, it, wstrlen(it), &g_font_ui, g_theme_dark ? TH_TEXT : TH_CTRL_TEXT);
            }
        }
        for (int i = 0; i < 3; i++) {
            if (!cap_has(w, i)) continue;
            rect_t b = cap_btn(w, i);
            int hot = (w->hot == i + 1), pressed = (w->pressed == i + 1);
            int enabled = i == 0 || (i == 1 && (w->style & WS_MAXIMIZEBOX)) || (i == 2 && (w->style & WS_MINIMIZEBOX));
            u32 fg = enabled ? text : g_blend(bar, text, 90);
            if (enabled && (hot || pressed)) {
                if (i == 0) { g_fill(s, clip, b, pressed ? 0xA52618 : TH_CLOSE_HOVER); fg = 0xFFFFFF; }
                else g_fill(s, clip, b, g_blend(bar, TH_TEXT, pressed ? 13 : 23));
            }
            float cx = b.l + 23, cy = b.t + 15;
            if (i == 0) {
                g_line_aa(s, clip, cx - 5, cy - 5, cx + 5, cy + 5, fg);
                g_line_aa(s, clip, cx + 5, cy - 5, cx - 5, cy + 5, fg);
            } else if (i == 1) {
                if (w->maximized) {
                    g_frame_round(s, clip, mkrect((int)cx - 5, (int)cy - 3, (int)cx + 4, (int)cy + 6), 2, fg);
                    g_fill(s, clip, mkrect((int)cx - 3, (int)cy - 5, (int)cx + 5, (int)cy - 4), fg);
                    g_fill(s, clip, mkrect((int)cx + 5, (int)cy - 5, (int)cx + 6, (int)cy + 3), fg);
                } else g_frame_round(s, clip, mkrect((int)cx - 5, (int)cy - 5, (int)cx + 6, (int)cy + 6), 2, fg);
            } else g_fill(s, clip, mkrect((int)cx - 5, (int)cy, (int)cx + 6, (int)cy + 1), fg);
        }
    }
    /* outline: the straight parts; the compositor draws the rounded corners */
    if (w->ncl) {
        g_fill(s, clip, mkrect(0, 0, w->w, 1), outline);
        g_fill(s, clip, mkrect(0, w->h - 1, w->w, w->h), outline);
        g_fill(s, clip, mkrect(0, 0, 1, w->h), outline);
        g_fill(s, clip, mkrect(w->w - 1, 0, w->w, w->h), outline);
    }
    if (w->ncl > 1) {                         /* WS_EX_CLIENTEDGE on a top-level window */
        rect_t in = mkrect(w->ncl - 2, w->nct - 2, w->w - w->ncr + 2, w->h - w->ncb + 2);
        if (w->style & WS_VSCROLL) in.r += SB_SIZE;
        if (w->style & WS_HSCROLL) in.b += SB_SIZE;
        g_frame(s, clip, in, TH_CTRL_BORDER);
        g_frame(s, clip, mkrect(in.l + 1, in.t + 1, in.r - 1, in.b - 1), TH_WINDOW);
    }
    if (w->style & (WS_VSCROLL | WS_HSCROLL)) {
        sb_draw(s, clip, w, 0, 0);
        wm_dirty_surface(w, mkrect(0, 0, w->w, w->h));
    }
    wm_dirty_surface(w, mkrect(0, 0, w->w, w->nct));
    wm_dirty_surface(w, mkrect(0, 0, 1, w->h));
    wm_dirty_surface(w, mkrect(w->w - 1, 0, w->w, w->h));
    wm_dirty_surface(w, mkrect(0, w->h - 1, w->w, w->h));
}

int wm_menu_item(wnd *w, int i, rect_t *r)
{
    const wchar *it = w->menu_items;
    if (!w->menu_h || !it || i < 0) return 0;
    int x = 6;
    for (int k = 0; *it; k++, it += wstrlen(it) + 1) {
        int iw = g_text_w(&g_font_ui, it, wstrlen(it)) + 20;
        if (k == i) { *r = mkrect(x, CAPTION_H, x + iw, CAPTION_H + w->menu_h); return x + iw <= w->w - 2; }
        x += iw;
    }
    return 0;
}

int wm_hit_test(wnd *w, int sx, int sy)
{
    int x = sx - w->x, y = sy - w->y;
    int resizable = (w->style & WS_THICKFRAME) && !w->maximized;
    if (x < 0 || y < 0 || x >= w->w || y >= w->h) {
        if (!resizable) return HTNOWHERE;
        if (x < -6 || y < -6 || x >= w->w + 6 || y >= w->h + 6) return HTNOWHERE;
    }
    if (resizable) {
        int c = 12, l = x < 4, r = x >= w->w - 4, t = y < 4, b = y >= w->h - 4;
        int lc = x < c, rc = x >= w->w - c, tc = y < c, bc = y >= w->h - c;
        if ((t && lc) || (l && tc)) return HTTOPLEFT;
        if ((t && rc) || (r && tc)) return HTTOPRIGHT;
        if ((b && lc) || (l && bc)) return HTBOTTOMLEFT;
        if ((b && rc) || (r && bc)) return HTBOTTOMRIGHT;
        if (l) return HTLEFT;
        if (r) return HTRIGHT;
        if (t) return HTTOP;
        if (b) return HTBOTTOM;
    }
    if (w->menu_h && y >= CAPTION_H && y < CAPTION_H + w->menu_h && x >= w->ncl && x < w->w - w->ncr) return HTMENU;
    if (y < w->nct && (w->style & WS_CAPTION) == WS_CAPTION) {
        for (int i = 0; i < 3; i++) {
            if (!cap_has(w, i)) continue;
            rect_t b = cap_btn(w, i);
            if (x >= b.l && x < b.r) return i == 0 ? HTCLOSE : i == 1 ? HTMAXBUTTON : HTMINBUTTON;
        }
        if (x < 34 && !(w->exstyle & WS_EX_TOOLWINDOW)) return HTSYSMENU;
        return HTCAPTION;
    }
    if (x >= w->ncl && x < w->w - w->ncr && y >= w->nct && y < w->h - w->ncb) return HTCLIENT;
    int sbh = wm_sb_hit(w, sx, sy);
    if (sbh) return sbh;
    return HTBORDER;
}

/* ---- surfaces ---------------------------------------------------------- */
void wm_window_resized(wnd *w)
{
    if (w->parent) return;
    int nw = rmax(w->w, 1), nh = rmax(w->h, 1);
    if (w->surf.px && w->surf.w == nw && w->surf.h == nh) return;
    u32 *px = kg_alloc((size_t)nw * nh * 4);
    if (!px) return;
    for (long long i = 0; i < (long long)nw * nh; i++) px[i] = TH_WINDOW;
    if (w->surf.px) {
        surf_t ns = { px, nw, nh, nw };
        g_blit(&ns, mkrect(0, 0, nw, nh), 0, 0, &w->surf, 0, 0, w->surf.w, w->surf.h);
        kg_free(w->surf.px);
    }
    w->surf.px = px; w->surf.w = nw; w->surf.h = nh; w->surf.stride = nw;
}

/* The shell's desktop window (SetShellWindow, shell.c) stays below every other window. */
static void z_fix_bottom(void)
{
    wnd *d = shell_desktop_window();
    if (!d || !d->znext) return;
    for (wnd **pp = &g_ztop; *pp; pp = &(*pp)->znext) if (*pp == d) { *pp = d->znext; break; }
    wnd *p = g_ztop;
    while (p->znext) p = p->znext;
    p->znext = d; d->znext = NULL;
}

void wm_window_added(wnd *w)
{
    if (w->parent) return;
    wm_window_resized(w);
    w->znext = NULL;
    /* new windows go on top (below topmost ones unless they are topmost) */
    if (!g_ztop || (w->exstyle & WS_EX_TOPMOST) || !(g_ztop->exstyle & WS_EX_TOPMOST)) { w->znext = g_ztop; g_ztop = w; }
    else {
        wnd *p = g_ztop;
        while (p->znext && (p->znext->exstyle & WS_EX_TOPMOST)) p = p->znext;
        w->znext = p->znext; p->znext = w;
    }
    z_fix_bottom();
    taskbar_draw();
}

/* a window is about to be freed: drop every pointer to it */
void wm_forget(wnd *w)
{
    if (caret_w == w) { caret_dirty(); caret_w = NULL; }
    if (drag_w == w) { drag = DRAG_NONE; drag_w = NULL; }
}

void wm_window_removed(wnd *w)
{
    wm_forget(w);
    if (w->parent) return;
    wm_dirty_window(w);
    for (wnd **pp = &g_ztop; *pp; pp = &(*pp)->znext)
        if (*pp == w) { *pp = w->znext; break; }
    if (w->surf.px) { kg_free(w->surf.px); w->surf.px = NULL; }
    taskbar_draw();
}

void wm_window_changed(wnd *w)
{
    if (!w->parent) { wm_paint_nc(w); taskbar_draw(); shell_window_update(w, 0); }
}

/* The user's theme (SH_THEME, set by the shell program from HKCU\Software\Portals\Theme): the accent
 * colour and dark mode for what the window manager draws itself - menu bars, focus edges, the drag
 * label. Title bars are brown in both modes. */
u32 g_theme_accent = TH_ACCENT;
int g_theme_dark;
void wm_set_theme(u32 accent, int dark)
{
    if (accent == g_theme_accent && dark == g_theme_dark) return;
    g_theme_accent = accent; g_theme_dark = dark;
    for (wnd *w = g_ztop; w; w = w->znext) if (!w->parent) wm_paint_nc(w);
    taskbar_draw();
    wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));
    kg_log("[gui] theme: accent %06X, %s\n", accent, dark ? "dark" : "light");
}

/* a shell program's taskbar or desktop window came or went (shell.c) */
void wm_shell_changed(void)
{
    z_fix_bottom();
    if (shell_active()) { start_open = 0; toast[0] = 0; tb_hot = -2; }
    taskbar_draw();
    wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));
}

void wm_request_power(int what) { pending_power = what; wm_kick_input(); }

void wm_raise(wnd *w)
{
    w = wnd_top(w);
    if (g_ztop == w) return;
    for (wnd **pp = &g_ztop; *pp; pp = &(*pp)->znext)
        if (*pp == w) { *pp = w->znext; break; }
    if ((w->exstyle & WS_EX_TOPMOST) || !g_ztop || !(g_ztop->exstyle & WS_EX_TOPMOST)) { w->znext = g_ztop; g_ztop = w; }
    else {
        wnd *p = g_ztop;
        while (p->znext && (p->znext->exstyle & WS_EX_TOPMOST)) p = p->znext;
        w->znext = p->znext; p->znext = w;
    }
    /* owned windows (dialogs) stay above their owner */
    for (wnd *o = g_ztop; o; o = o->znext)
        if (o->owner_wnd == w && o != w) { wm_raise(o); break; }
    z_fix_bottom();
    wm_dirty_window(w);
}

surf_t *wm_screen_surface(void) { return g_gui_active ? &back : NULL; }

void wm_work_area(rect_t *r)
{
    int W = g_scr_w ? g_scr_w : 1024, H = g_scr_h ? g_scr_h : 768;
    if (shell_work_area(r, W, H)) return;             /* a shell program's taskbar: SPI_SETWORKAREA, appbars (shell.c) */
    *r = mkrect(0, 0, W, H - TASKBAR_H);
}

/* ---- mouse pointer and caret ------------------------------------------ */
static void hw_cursor_load(void);
static int cursor_fits = 1, warped;
static int uac_on_screen(void);
/* drag and drop: a small label that follows the pointer (DoDragDrop's drag image) */
static wchar drag_label[64];
static int drag_on, drag_effect;
static rect_t drag_r;
static rect_t drag_rect_at(int x, int y)
{
    int w = g_text_w(&g_font_ui, drag_label, wstrlen(drag_label)) + 40;
    return mkrect(x + 14, y + 18, x + 14 + w, y + 18 + g_font_h(&g_font_ui) + 12);
}
void wm_drag_image(const wchar *label, int on, int effect)
{
    if (drag_on) wm_dirty(drag_r);
    drag_on = on && g_gui_active;
    drag_effect = effect;
    if (label) wstrcpyn(drag_label, label, 64);
    if (drag_on) { drag_r = drag_rect_at(g_mouse_x, g_mouse_y); wm_dirty(drag_r); }
}

static void cursor_dirty(void)
{
    if (drag_on) {
        rect_t n = drag_rect_at(g_mouse_x, g_mouse_y);
        if (n.l != drag_r.l || n.t != drag_r.t) { wm_dirty(drag_r); drag_r = n; wm_dirty(n); }
    }
    if (hw_cursor) {                          /* the cursor plane moves; nothing to compose */
        if (g_mouse_x != hw_cursor_x || g_mouse_y != hw_cursor_y) {
            hw_cursor_x = g_mouse_x; hw_cursor_y = g_mouse_y;
            dpy->cursor_move(dpy, g_mouse_x, g_mouse_y);
            st_cursor_moves++;
        }
        return;
    }
    rect_t r;
    g_cursor_rect(cursor_kind, g_mouse_x, g_mouse_y, &r);
    wm_dirty(mkrect(r.l - 2, r.t - 2, r.r + 2, r.b + 2));
}

static int cursor_want;             /* what was asked for; cursor_kind is what is shown (ShowCursor may hide it) */
void wm_set_cursor(int kind)        /* -2: g_cursor_hidden changed */
{
    if (kind != -2) cursor_want = kind;
    kind = g_cursor_hidden && !uac_on_screen() ? CUR_NONE : cursor_want;
    if (kind == cursor_kind) return;
    if (kind != CUR_IMAGE && !cursor_fits) { cursor_fits = 1; hw_cursor_setup(); }
    cursor_dirty();
    cursor_kind = kind;
    if (hw_cursor) hw_cursor_load();
    cursor_dirty();
}

void wm_set_cursor_image(u32 *argb, int w, int h, int hx, int hy)
{
    cursor_dirty();
    g_cursor_image(argb, w, h, hx, hy);
    cursor_kind = -1;                                      /* the picture may have changed: load it again */
    hw_cursor_kind = -1;
    cursor_fits = w <= 32 && h <= 32;
    if (!cursor_fits && hw_cursor) { dpy->cursor_image(dpy, NULL, 0, 0, 0, 0); hw_cursor = 0; }       /* the display's pointer is 32 x 32 */
    wm_set_cursor(CUR_IMAGE);
}
int wm_cursor_state(void) { return (g_cursor_hidden ? 0 : 1) | cursor_want << 8; }
void wm_warp(int x, int y)
{
    input_event_t e;
    memset(&e, 0, sizeof e);
    um_cage(&x, &y);
    x = rmax(0, rmin(x, g_scr_w - 1)); y = rmax(0, rmin(y, g_scr_h - 1));
    if (x == g_mouse_x && y == g_mouse_y) return;
    cursor_dirty(); g_mouse_x = x; g_mouse_y = y; cursor_dirty();
    e.type = INPUT_MOUSE; e.buttons = (u8)g_mouse_buttons;
    warped = 1;                                            /* the windows learn it as a mouse move */
    input_push(&e);
}
static rect_t caret_screen(void)
{
    int x, y;
    wnd_client_screen(caret_w, &x, &y);
    return mkrect(x + caret_x, y + caret_y, x + caret_x + caret_cw, y + caret_y + caret_ch);
}

static void caret_dirty(void) { if (caret_w && g_gui_active) wm_dirty(caret_screen()); }

void wm_caret_create(wnd *w, int width, int height)
{
    caret_dirty();
    caret_w = w; caret_cw = width > 0 ? width : 1; caret_ch = height > 0 ? height : 16;
    caret_x = caret_y = 0; caret_shown = 0; caret_on = 1;
    caret_toggle_ms = kg_ms();
}
void wm_caret_destroy(void) { caret_dirty(); caret_w = NULL; }
void wm_caret_show(wnd *w, int show)
{
    if (!caret_w || (w && w != caret_w)) return;
    caret_dirty();
    caret_shown += show ? 1 : -1;
    if (caret_shown > 1) caret_shown = 1;
    caret_on = 1; caret_toggle_ms = kg_ms();
    caret_dirty();
}
void wm_caret_pos(int x, int y)
{
    if (!caret_w) return;
    caret_dirty();
    caret_x = x; caret_y = y; caret_on = 1; caret_toggle_ms = kg_ms();
    caret_dirty();
}
void wm_caret_get(int *x, int *y) { *x = caret_x; *y = caret_y; }

int wm_cursor_kind_from_handle(HCURSOR h)
{
    ULONG_PTR v = (ULONG_PTR)h;
    if ((v & 0xFFFF0000) != 0x00C70000) return -1;
    switch (v & 0xFFFF) {
    case 32512: return CUR_ARROW;  case 32513: return CUR_IBEAM;  case 32514: return CUR_WAIT;
    case 32515: return CUR_CROSS;  case 32516: return CUR_UPARROW; case 32642: return CUR_SIZENWSE;
    case 32643: return CUR_SIZENESW; case 32644: return CUR_SIZEWE; case 32645: return CUR_SIZENS;
    case 32646: return CUR_SIZEALL; case 32648: return CUR_NO; case 32649: return CUR_HAND;
    case 32650: return CUR_WAIT;
    }
    return CUR_ARROW;
}

/* ---- wallpaper --------------------------------------------------------- */
static void make_wallpaper(void)
{
    int W = g_scr_w, H = g_scr_h;
    float gx = W * 0.5f, gy = H * 1.05f, grad = W * 0.75f;
    for (int y = 0; y < H; y++) {
        float t = (float)y / H;
        int a = (int)(t * t * 256);
        u32 base = g_blend(TH_DESK_TOP, TH_DESK_BOTTOM, a);
        for (int x = 0; x < W; x++) {
            float dx = x - gx, dy = (y - gy) * 1.6f;
            float d = __builtin_sqrtf(dx * dx + dy * dy);
            u32 p = base;
            float g = 1 - d / grad;
            if (g > 0) p = g_blend(p, 0xD9782A, (int)(g * g * 150));
            /* two soft "portal" rings */
            float r1 = H * 0.62f, r2 = H * 0.80f;
            float e1 = d - r1, e2 = d - r2;
            if (e1 > -30 && e1 < 30) { float k = 1 - (e1 < 0 ? -e1 : e1) / 30; p = g_blend(p, 0xF2A65A, (int)(k * k * k * 38)); }
            if (e2 > -22 && e2 < 22) { float k = 1 - (e2 < 0 ? -e2 : e2) / 22; p = g_blend(p, 0xF2A65A, (int)(k * k * k * 22)); }
            wall[(long long)y * W + x] = p;
        }
    }
}

/* ---- taskbar ----------------------------------------------------------- */
static int tb_wants(wnd *w)
{
    return !w->parent && !w->owner_wnd && (w->style & WS_VISIBLE || w->minimized) &&
           !(w->exstyle & WS_EX_TOOLWINDOW) && (w->style & WS_CAPTION) == WS_CAPTION;
}

static void civil(u64 ft, int *Y, int *M, int *D, int *h, int *m)
{
    u64 ms = ft / 10000, days = ms / 86400000ull, rem = ms % 86400000ull;
    long long z = (long long)days - 134774 + 719468;
    long long era = z / 146097, doe = z - era * 146097;
    long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *D = (int)(doy - (153 * mp + 2) / 5 + 1); *M = (int)(mp < 10 ? mp + 3 : mp - 9);
    *Y = (int)(yoe + era * 400 + (*M <= 2));
    *h = (int)(rem / 3600000); *m = (int)(rem / 60000 % 60);
}

/* The battery in the tray (only on machines that have one): an outline with
 * a fill proportional to the charge (red at 10 %, amber at 20 %, green while
 * charging), a plug mark on AC power, and the percentage. xr = right edge. */
int acpi_power_tray(int *percent, int *charging, int *ac_online) __attribute__((weak));
static int tray_pct = -2, tray_chg, tray_ac;
static void tray_battery_draw(surf_t *s, rect_t clip, int xr)
{
    int pct = -1, chg = 0, ac = -1;
    if (!acpi_power_tray || !acpi_power_tray(&pct, &chg, &ac)) { tray_pct = -2; return; }
    tray_pct = pct; tray_chg = chg; tray_ac = ac;
    int bw = 26, bh = 13, x = xr - bw - 3, y = (TASKBAR_H - bh) / 2;
    u32 line = TH_TEXT, fill = chg ? 0x5CC46A : pct < 0 ? 0x9C8570 : pct <= 10 ? 0xE0503C : pct <= 20 ? 0xE0A030 : TH_TEXT;
    g_fill_round(s, clip, mkrect(x, y, x + bw, y + bh), 3, line);
    g_fill_round(s, clip, mkrect(x + 1, y + 1, x + bw - 1, y + bh - 1), 2, TH_TASKBAR);
    g_fill(s, clip, mkrect(x + bw, y + 4, x + bw + 2, y + bh - 4), line);          /* the terminal */
    int inner = bw - 4, fw = pct < 0 ? 0 : (inner * pct + 50) / 100;
    if (pct > 0 && fw < 2) fw = 2;
    if (fw) g_fill(s, clip, mkrect(x + 2, y + 2, x + 2 + fw, y + bh - 2), fill);
    if (ac == 1) {                                             /* on AC: a small lightning bolt over the cell */
        static const signed char bolt[9][2] = { {14, 1}, {13, 2}, {12, 4}, {11, 5}, {10, 6}, {14, 6}, {13, 7}, {12, 9}, {11, 11} };
        for (int i = 0; i < 9; i++) {
            int w = i == 4 || i == 5 ? 4 : 3, bx = x + bolt[i][0] - (i >= 5 ? 1 : 0), by = y + bolt[i][1];
            g_fill(s, clip, mkrect(bx - 1, by, bx + w, by + (i == 8 ? 1 : 2)), 0x241A12);
            g_fill(s, clip, mkrect(bx, by, bx + w - 2, by + (i == 8 ? 1 : 2)), 0xFFD860);
        }
    }
    char t[8];
    if (pct >= 0) fmt_snprintf(t, sizeof t, "%d%%", pct); else strcpy(t, "?");
    g_text_a(s, clip, x - 6 - g_text_w_a(&g_font_ui, t), (TASKBAR_H - 17) / 2, t, &g_font_ui, TH_TEXT);
}

static void taskbar_draw(void)
{
    if (!g_gui_active || !taskbar.px) return;
    if (shell_active()) { tb_n = 0; return; }           /* the shell program draws its own taskbar */
    int W = g_scr_w, H = g_scr_h, y0 = H - TASKBAR_H;
    surf_t *s = &taskbar;
    rect_t clip = mkrect(0, 0, W, TASKBAR_H);
    for (int y = 0; y < TASKBAR_H; y++)
        for (int x = 0; x < W; x++) SPX(s, x, y) = g_blend(wall[(long long)(y0 + y) * W + x], TH_TASKBAR, 225);
    g_fill(s, clip, mkrect(0, 0, W, 1), 0x4A3527);

    /* the centred group: Start, then one button per window */
    int widths[MAXTB], n = 0, total = 44;
    HWND hs[MAXTB];
    wnd *list[MAXTB];
    int nl = 0;
    for (wnd *w = g_ztop; w && nl < MAXTB; w = w->znext) if (tb_wants(w)) list[nl++] = w;
    /* creation order is more stable than z-order: sort by handle */
    for (int i = 1; i < nl; i++) for (int j = i; j > 0 && (ULONG_PTR)list[j]->hwnd < (ULONG_PTR)list[j - 1]->hwnd; j--) { wnd *t = list[j]; list[j] = list[j - 1]; list[j - 1] = t; }
    for (int i = 0; i < nl; i++) {
        wnd *w = list[i];
        int tw = w->text ? g_text_w(&g_font_ui, w->text, wstrlen(w->text)) : 0;
        if (tw > 120) tw = 120;
        widths[n] = 40 + tw + 12;
        hs[n] = w->hwnd;
        total += widths[n] + 4;
        n++;
    }
    int x = (W - total) / 2;
    tb_start_r = mkrect(x, 4, x + 44, TASKBAR_H - 4);
    if (tb_hot == -1 || start_open) g_fill_round(s, clip, tb_start_r, 5, start_open ? 0x4A3628 : 0x3D2C20);
    g_icon(s, clip, x + 11, 13, 22, ICON_PORTALS, NULL);
    x += 48;
    tb_n = n;
    for (int i = 0; i < n; i++) {
        wnd *w = wnd_get(hs[i]);
        rect_t r = mkrect(x, 4, x + widths[i], TASKBAR_H - 4);
        tb_btn[i].h = hs[i]; tb_btn[i].r = r;
        int act = (w == g_active && !w->minimized);
        if (tb_hot == i || act) g_fill_round(s, clip, r, 5, act ? 0x45322A : 0x3A2A1F);
        g_wnd_icon(s, clip, x + 10, 12, 24, w);
        if (w->text) g_text(s, mkrect(r.l, r.t, r.r - 8, r.b), x + 42, 16, w->text, wstrlen(w->text), &g_font_ui, act ? TH_TEXT : 0xD8C6B2);
        int pw = act ? 18 : 8;
        g_fill_round(s, clip, mkrect(r.l + (widths[i] - pw) / 2, TASKBAR_H - 7, r.l + (widths[i] + pw) / 2, TASKBAR_H - 4), 1,
                     act ? g_theme_accent : 0x9C8570);
        x += widths[i] + 4;
    }

    /* the clock (UTC until there is a time zone setting) */
    int Y, M, D, hh, mm;
    civil(kg_filetime(), &Y, &M, &D, &hh, &mm);
    clock_minute = hh * 60 + mm;
    char t1[16], t2[16];
    fmt_snprintf(t1, sizeof t1, "%02d:%02d", hh, mm);
    fmt_snprintf(t2, sizeof t2, "%04d-%02d-%02d", Y, M, D);
    int w1 = g_text_w_a(&g_font_ui, t1), w2 = g_text_w_a(&g_font_ui, t2), cw = rmax(w1, w2);
    g_text_a(s, clip, W - 16 - (cw + w1) / 2, 6, t1, &g_font_ui, TH_TEXT);
    g_text_a(s, clip, W - 16 - (cw + w2) / 2, 25, t2, &g_font_ui, TH_TEXT);
    tray_battery_draw(s, clip, W - 16 - cw - 14);        /* the tray: battery (drivers/acpi), left of the clock */
    wm_dirty(mkrect(0, y0, W, H));
}

/* ---- Start menu -------------------------------------------------------- */
static int is_gui_exe(const char *name)
{
    char path[96];
    fmt_snprintf(path, sizeof path, "\\PORTALS\\APPS\\%s", name);
    const kg_rd_file *f = fs_find(path);
    if (!f || !f->data || f->size < 0x200) return 0;
    u32 pe = *(u32 *)(f->data + 0x3C);
    if (pe + 0x60 > f->size || *(u32 *)(f->data + pe) != 0x4550) return 0;
    return *(u16 *)(f->data + pe + 24 + 68) == 2;     /* OptionalHeader.Subsystem == GUI */
}

static void app_found(const char *name, u64 size, void *ctx)
{
    (void)ctx; (void)size;
    size_t n = strlen(name);
    if (napps >= MAXAPPS || n < 5 || n > 36 || stricmp_(name + n - 4, ".exe") != 0 || !is_gui_exe(name)) return;
    memcpy(apps[napps], name, n - 4);
    apps[napps][n - 4] = 0;
    napps++;
}

static void start_layout(void)
{
    int w = 620, h = 560;
    if (h > g_scr_h - TASKBAR_H - 24) h = g_scr_h - TASKBAR_H - 24;
    start_r = mkrect((g_scr_w - w) / 2, g_scr_h - TASKBAR_H - 12 - h, (g_scr_w + w) / 2, g_scr_h - TASKBAR_H - 12);
    napps = 0;
    fs_list_dir("\\PORTALS\\APPS", app_found, NULL);
    for (int i = 1; i < napps; i++)                   /* alphabetical */
        for (int j = i; j > 0 && stricmp_(apps[j], apps[j - 1]) < 0; j--) {
            char t[40]; strcpy(t, apps[j]); strcpy(apps[j], apps[j - 1]); strcpy(apps[j - 1], t);
        }
    int cols = 6, cw = (w - 48) / cols;
    for (int i = 0; i < napps; i++)
        app_r[i] = mkrect(24 + (i % cols) * cw, 104 + (i / cols) * 92, 24 + (i % cols) * cw + cw - 4, 104 + (i / cols) * 92 + 86);
    int by = h - 52;
    for (int i = 0; i < napps; i++)
        kg_log("[gui] start menu item %s at %d,%d\n", apps[i], start_r.l + (app_r[i].l + app_r[i].r) / 2, start_r.t + (app_r[i].t + app_r[i].b) / 2);
    sb_r[2] = mkrect(w - 24 - 100, by + 10, w - 24, by + 42);
    sb_r[1] = mkrect(sb_r[2].l - 8 - 84, by + 10, sb_r[2].l - 8, by + 42);
    sb_r[0] = mkrect(sb_r[1].l - 8 - 84, by + 10, sb_r[1].l - 8, by + 42);
    static const char *names[3] = { "console", "restart", "shutdown" };
    for (int i = 0; i < 3; i++)
        kg_log("[gui] start menu item %s at %d,%d\n", names[i], start_r.l + (sb_r[i].l + sb_r[i].r) / 2, start_r.t + (sb_r[i].t + sb_r[i].b) / 2);
}

static void start_draw(void)
{
    if (!startm.px) return;
    surf_t *s = &startm;
    int w = s->w, h = s->h;
    rect_t clip = mkrect(0, 0, w, h);
    g_fill(s, clip, clip, TH_MENU_BG);
    g_fill_round(s, clip, mkrect(24, 22, w - 24, 58), 18, 0x1E140E);
    g_frame_round(s, clip, mkrect(24, 22, w - 24, 58), 18, 0x5A4536);
    g_text_a(s, clip, 46, 32, "Search for apps, settings and documents", &g_font_ui, TH_TEXT_INACTIVE);
    g_text_a(s, clip, 32, 76, "Pinned", &g_font_bold, TH_TEXT);
    if (!napps) g_text_a(s, clip, 32, 112, "No programs with windows in \\PORTALS\\APPS yet.", &g_font_ui, TH_TEXT_INACTIVE);
    for (int i = 0; i < napps; i++) {
        rect_t r = app_r[i];
        if (start_hot == i) g_fill_round(s, clip, r, 6, TH_MENU_ITEM_HOVER);
        g_icon(s, clip, (r.l + r.r) / 2 - 20, r.t + 10, 40, ICON_APP, apps[i]);
        int tw = g_text_w_a(&g_font_ui, apps[i]);
        g_text_a(s, mkrect(r.l + 2, r.t, r.r - 2, r.b), (r.l + r.r - tw) / 2, r.t + 58, apps[i], &g_font_ui, TH_TEXT);
    }
    int by = h - 52;
    g_fill(s, clip, mkrect(0, by, w, h), 0x241911);
    g_fill(s, clip, mkrect(0, by, w, by + 1), 0x3E2C20);
    g_circle_aa(s, clip, 46, by + 26, 15, 0x6B4A33);
    g_text_a(s, clip, 42, by + 18, "P", &g_font_bold, TH_TEXT);
    g_text_a(s, clip, 70, by + 18, "Portals", &g_font_ui, TH_TEXT);
    static const char *lbl[3] = { "Console", "Restart", "Shut down" };
    for (int i = 0; i < 3; i++) {
        rect_t r = sb_r[i];
        g_fill_round(s, clip, r, 5, start_hot == SB_CONSOLE + i ? (i == 2 ? TH_ACCENT_DARK : 0x4A3628) : 0x33241A);
        int tw = g_text_w_a(&g_font_ui, lbl[i]);
        g_text_a(s, clip, (r.l + r.r - tw) / 2, r.t + 8, lbl[i], &g_font_ui, TH_TEXT);
    }
    wm_dirty(mkrect(start_r.l - SH, start_r.t - SH, start_r.r + SH, start_r.b + SH + SH_DY));
}

static void start_show(int open)
{
    if (shell_active()) open = 0;
    if (open == start_open) return;
    if (open) {
        start_layout();
        int w = start_r.r - start_r.l, h = start_r.b - start_r.t;
        if (!startm.px || startm.w != w || startm.h != h) {
            kg_free(startm.px);
            startm.px = kg_alloc((size_t)w * h * 4);
            if (!startm.px) return;
            startm.w = w; startm.h = h; startm.stride = w;
        }
        start_hot = -1;
        start_open = 1;
        start_draw();
    } else {
        start_open = 0;
        wm_dirty(mkrect(start_r.l - SH, start_r.t - SH, start_r.r + SH, start_r.b + SH + SH_DY));
    }
    taskbar_draw();
}

static int start_item_at(int x, int y)
{
    x -= start_r.l; y -= start_r.t;
    for (int i = 0; i < napps; i++) if (r_has(&app_r[i], x, y)) return i;
    for (int i = 0; i < 3; i++) if (r_has(&sb_r[i], x, y)) return SB_CONSOLE + i;
    return -1;
}

static void show_toast(const char *t)
{
    strncpy(toast, t, sizeof toast - 1);
    toast[sizeof toast - 1] = 0;
    toast_until = kg_ms() + 4000;
    int w = g_text_w_a(&g_font_ui, toast) + 32;
    wm_dirty(toast_r);
    toast_r = mkrect(g_scr_w - w - 12, g_scr_h - TASKBAR_H - 12 - 44, g_scr_w - 12, g_scr_h - TASKBAR_H - 12);
    wm_dirty(mkrect(toast_r.l - SH, toast_r.t - SH, toast_r.r + SH, toast_r.b + SH + SH_DY));
}

static void start_launch(const char *name)
{
    start_show(0);
    if (pending_launch[0]) return;
    strcpy(pending_launch, name);           /* started by the input thread once the lock is dropped */
    char t[120];
    fmt_snprintf(t, sizeof t, "Starting %s...", name);
    show_toast(t);
    kg_log("[gui] start menu: launch %s\n", name);
}

/* ---- composition ------------------------------------------------------- */
static void shadow(rect_t wr, rect_t d, int strength)
{
    rect_t sr = mkrect(wr.l - SH, wr.t - SH + SH_DY, wr.r + SH, wr.b + SH + SH_DY);
    rect_t r = r_and(d, sr);
    if (r_empty(&r)) return;
    rect_t inner = mkrect(wr.l, wr.t + SH_DY, wr.r, wr.b + SH_DY);
    for (int y = r.t; y < r.b; y++) {
        int dy = y < inner.t ? inner.t - y : y >= inner.b ? y - inner.b + 1 : 0;
        if (dy > SH) continue;
        int full_inside = (y >= wr.t + R && y < wr.b - R);
        u32 *row = &SPX(&back, 0, y);
        for (int x = r.l; x < r.r; x++) {
            if (full_inside && x >= wr.l && x < wr.r) { x = wr.r - 1; continue; }
            int dx = x < inner.l ? inner.l - x : x >= inner.r ? x - inner.r + 1 : 0;
            if (dx > SH) continue;
            int a = sh_tab[dx][dy] * strength >> 8;
            if (a) row[x] = g_blend(row[x], 0x000000, a);
        }
    }
}

/* copy a surface to the back buffer with rounded, anti-aliased corners */
static void blit_rounded(const surf_t *src, rect_t wr, rect_t d, int rounded, u32 outline)
{
    rect_t r = r_and(d, wr);
    if (r_empty(&r)) return;
    int ww = wr.r - wr.l, wh = wr.b - wr.t, n = r.r - r.l;
    for (int y = r.t; y < r.b; y++) {
        int sy = y - wr.t;
        u32 *dst = &SPX(&back, r.l, y);
        const u32 *sp = &SPX(src, r.l - wr.l, sy);
        int cr = -1;
        if (rounded) { if (sy < R) cr = sy; else if (sy >= wh - R) cr = wh - 1 - sy; }
        if (cr < 0) { memcpy(dst, sp, (size_t)n * 4); continue; }
        for (int x = r.l; x < r.r; x++, dst++, sp++) {
            int sx = x - wr.l, cc = sx < R ? sx : sx >= ww - R ? ww - 1 - sx : -1;
            if (cc < 0) { *dst = *sp; continue; }
            int a = cov_tab[cr][cc], ring = ring_tab[cr][cc];
            u32 v = a >= 255 ? *sp : g_blend(*dst, *sp, a);
            if (ring) v = g_blend(v, outline, ring);
            *dst = v;
        }
    }
}

/* a layered window (SetLayeredWindowAttributes): constant alpha and/or a colour key */
static void blit_layered(wnd *w, rect_t wr, rect_t d, int rounded, u32 outline)
{
    rect_t r = r_and(d, wr);
    if (r_empty(&r)) return;
    const surf_t *src = &w->surf;
    int ww = wr.r - wr.l, wh = wr.b - wr.t;
    const int pix = w->lw_flags & LWF_PIXELS, wa = pix || (w->lw_flags & LWA_ALPHA) ? w->lw_alpha : 255;
    const rect_t cl = pix ? mkrect(0, 0, ww, wh) : w->glass ? mkrect(w->ncl, w->nct, ww - w->ncr, wh - w->ncb) : mkrect(0, 0, 0, 0);     /* where the pixels' alpha counts */
    int alpha = (w->lw_flags & LWA_ALPHA) ? w->lw_alpha * 256 / 255 : 256, keyed = w->lw_flags & LWA_COLORKEY;
    u32 key = w->lw_key;
    for (int y = r.t; y < r.b; y++) {
        int sy = y - wr.t, cr = -1;
        u32 *dst = &SPX(&back, r.l, y);
        const u32 *sp = &SPX(src, r.l - wr.l, sy);
        if (rounded) { if (sy < R) cr = sy; else if (sy >= wh - R) cr = wh - 1 - sy; }
        for (int x = r.l; x < r.r; x++, dst++, sp++) {
            u32 p = *sp & 0xFFFFFF;
            if (keyed && p == key) continue;
            if (sy >= cl.t && sy < cl.b && x - wr.l >= cl.l && x - wr.l < cl.r) {        /* premultiplied pixels with their own alpha */
                const u32 pa = *sp >> 24, inv = 255 - pa * (u32)wa / 255, q = *dst;
                if (!*sp) continue;
                u32 o = 0;
                for (int sh = 0; sh < 24; sh += 8) { const u32 v = ((p >> sh & 255) * (u32)wa + (q >> sh & 255) * inv + 127) / 255; o |= (v > 255 ? 255 : v) << sh; }
                *dst = o;
                continue;
            }
            int a = alpha, ring = 0;
            if (cr >= 0) {
                int sx = x - wr.l, cc = sx < R ? sx : sx >= ww - R ? ww - 1 - sx : -1;
                if (cc >= 0) { a = a * cov_tab[cr][cc] / 255; ring = ring_tab[cr][cc]; }
            }
            u32 v = a >= 256 ? p : g_blend(*dst, p, a);
            if (ring) v = g_blend(v, outline, ring * alpha >> 8);
            *dst = v;
        }
    }
}

static void flush_rect(rect_t r)
{
    if (zero_copy) return;                    /* composed in place */
    for (int y = r.t; y < r.b; y++) {
        u32 *src = &SPX(&back, r.l, y);
        u32 *dst = (u32 *)fb.base + (long long)y * fb.stride + r.l;
        int n = r.r - r.l;
        if (fb_native) { for (int i = 0; i < n; i++) dst[i] = src[i]; }
        else for (int i = 0; i < n; i++) {
            u32 p = src[i];
            dst[i] = ((p >> 16) & 0xFF) << fb.rshift | ((p >> 8) & 0xFF) << fb.gshift | (p & 0xFF) << fb.bshift;
        }
    }
}

static void uac_compose(rect_t d);
static volatile int *uac_on;
/* The secure desktop of winlogon (win32/logon/kernel/logon.c): the logon, lock and Ctrl+Alt+Del
 * screens. While one is entered it alone is composed and it gets every input event - no program
 * draws over it or sees a key (the password) - exactly like the consent prompt below. */
typedef struct { void (*compose)(surf_t *s, rect_t d); void (*input)(const input_event_t *e); } wm_secure_t;
static const wm_secure_t *volatile secure;
int logon_hotkey(const input_event_t *e) __attribute__((weak));     /* Ctrl+Alt+Del, Win+L: 1 = taken */
int logon_start(void) __attribute__((weak));                        /* "desktop": who signs in? 0 = nobody (stay in the console) */
/* The active window covers the screen without a title bar (a game, a film): the taskbar is out of the way, as in Windows. */
static int fullscreen;                /* as wm_compose last saw it */
static int covers_screen(void)
{
    const wnd *w = g_active;
    return w && !w->parent && (w->style & WS_VISIBLE) && !w->minimized && w != shell_desktop_window() && (w->style & WS_CAPTION) != WS_CAPTION &&
           w->x <= 0 && w->y <= 0 && w->x + w->w >= g_scr_w && w->y + w->h >= g_scr_h && !w->lw_flags && !w->rgn;
}
static void compose_rect(rect_t d)
{
    int W = g_scr_w;
    if (secure) { secure->compose(&back, d); if (!hw_cursor) g_cursor(&back, d, g_mouse_x, g_mouse_y, cursor_kind); return; }
    if (uac_on && *uac_on) { uac_compose(d); return; }     /* the secure desktop: the consent prompt alone */
    int builtin = !shell_active();
    wnd *desk = shell_desktop_window();                /* the shell's desktop window covers the wallpaper */
    if (!(desk && (desk->style & WS_VISIBLE) && !desk->lw_flags && desk->surf.px && desk->x <= d.l && desk->y <= d.t &&
          desk->x + desk->w >= d.r && desk->y + desk->h >= d.b))
        for (int y = d.t; y < d.b; y++) memcpy(&SPX(&back, d.l, y), wall + (long long)y * W + d.l, (size_t)(d.r - d.l) * 4);
    wnd *list[256];
    int n = 0;
    for (wnd *w = g_ztop; w && n < 256; w = w->znext)
        if ((w->style & WS_VISIBLE) && !w->minimized && w->surf.px && !(fullscreen && w == shell_taskman_window())) list[n++] = w;
    for (int i = n - 1; i >= 0; i--) {
        wnd *w = list[i];
        rect_t wr = mkrect(w->x, w->y, w->x + w->w, w->y + w->h);
        int round = w->corner == 1 ? 0 : (framed(w) && !w->maximized) || w->corner >= 2;
        u32 ring = (w->ring & 0x80000000u) ? (w->ring & 0xFFFFFF) : w == g_active ? TH_OUTLINE : TH_OUTLINE_INACTIVE;
        if (w->rgn) {                                      /* SetWindowRgn: only that, without a shadow and round corners */
            for (int k = 0; k < w->rgn->n; k++) {
                const rect_t q = r_and(d, r_off(w->rgn->r[k], w->x, w->y));
                if (w->lw_flags || w->glass) blit_layered(w, wr, q, 0, ring); else blit_rounded(&w->surf, wr, q, 0, ring);
            }
            continue;
        }
        if (w->lw_flags || w->glass) { blit_layered(w, wr, d, round && !(w->lw_flags & LWF_PIXELS), ring); continue; }
        if (round) shadow(wr, d, w == g_active || !framed(w) ? 256 : 150);
        surf_t ps; rect_t pc;
        if (w->share && share_compose(w, &ps, &pc)) {
            /* share.c: the client area comes from the buffer the program rendered into; only the frame around it
             * (and the rounded bottom corners) from the window's surface - no pixel is composed twice */
            int cb = round ? rmin(pc.b, wr.b - R) : pc.b;      /* below cb the corner squares are the surface's */
            blit_rounded(&w->surf, wr, r_and(d, mkrect(wr.l, wr.t, wr.r, pc.t)), round, ring);
            blit_rounded(&w->surf, wr, r_and(d, mkrect(wr.l, pc.t, pc.l, pc.b)), round, ring);
            blit_rounded(&w->surf, wr, r_and(d, mkrect(pc.r, pc.t, wr.r, pc.b)), round, ring);
            blit_rounded(&w->surf, wr, r_and(d, mkrect(wr.l, pc.b, wr.r, wr.b)), round, ring);
            if (cb < pc.b) {
                blit_rounded(&w->surf, wr, r_and(d, mkrect(pc.l, cb, rmin(pc.r, wr.l + R), pc.b)), round, ring);
                blit_rounded(&w->surf, wr, r_and(d, mkrect(rmax(pc.l, wr.r - R), cb, pc.r, pc.b)), round, ring);
            }
            rect_t o = r_and(d, pc);
            for (int y = o.t; y < o.b; y++) {
                int l = o.l, r = o.r;
                if (y >= cb) { l = rmax(l, wr.l + R); r = rmin(r, wr.r - R); }
                if (r > l) memcpy(&SPX(&back, l, y), &SPX(&ps, l - pc.l, y - pc.t), (size_t)(r - l) * 4);
            }
        } else blit_rounded(&w->surf, wr, d, round, ring);
    }
    if (builtin && !fullscreen && d.b > g_scr_h - TASKBAR_H) g_blit(&back, d, 0, g_scr_h - TASKBAR_H, &taskbar, 0, 0, W, TASKBAR_H);
    if (builtin && start_open && startm.px) {
        shadow(start_r, d, 300);
        blit_rounded(&startm, start_r, d, 1, 0x5A4536);
    }
    if (toast[0]) {                           /* everything below clips to d */
        shadow(toast_r, d, 200);
        g_fill_round(&back, d, toast_r, 8, TH_MENU_BG);
        g_frame_round(&back, d, toast_r, 8, 0x5A4536);
        g_text_a(&back, d, toast_r.l + 16, toast_r.t + 14, toast, &g_font_ui, TH_TEXT);
    }
    if (drag_on && !r_empty(&drag_r)) {       /* the drag image: a translucent label with a document glyph */
        rect_t r = drag_r;
        rect_t dd = r_and(d, r);
        if (!r_empty(&dd)) {
            g_fill_round(&back, d, r, 6, g_blend(0xFFFFFF, g_theme_accent, 40));
            g_frame_round(&back, d, r, 6, drag_effect ? g_theme_accent : 0xB0A090);
            g_fill_round(&back, d, mkrect(r.l + 8, r.t + 5, r.l + 22, r.b - 5), 2, drag_effect ? g_theme_accent : 0xB0A090);
            g_fill(&back, d, mkrect(r.l + 11, r.t + 10, r.l + 19, r.t + 11), 0xFFFFFF);
            g_fill(&back, d, mkrect(r.l + 11, r.t + 13, r.l + 19, r.t + 14), 0xFFFFFF);
            g_text(&back, d, r.l + 30, r.t + 6, drag_label, wstrlen(drag_label), &g_font_ui, drag_effect ? TH_CTRL_TEXT : 0x8F8277);
        }
    }
    if (caret_w && caret_shown > 0 && caret_on && wnd_visible(caret_w) && wnd_top(caret_w) == g_active) {
        rect_t cr = r_and(caret_screen(), d);
        int cx, cy;
        wnd_client_screen(caret_w, &cx, &cy);
        rect_t vis = wnd_client_clip_in_top(caret_w);
        wnd *top = wnd_top(caret_w);
        cr = r_and(cr, r_off(vis, top->x, top->y));
        for (int y = cr.t; y < cr.b; y++) for (int x = cr.l; x < cr.r; x++) SPX(&back, x, y) ^= 0xFFFFFF;
    }
    if (!hw_cursor) g_cursor(&back, d, g_mouse_x, g_mouse_y, cursor_kind);
}

static int screen_off;              /* wm_screen_power(0): nothing is drawn until it is back on */
static void wm_compose(void)
{
    if (!g_gui_active || !ndirty) return;
    if (screen_off) { ndirty = 0; return; }
    const int full = covers_screen();
    if (full != fullscreen) { fullscreen = full; wm_dirty(mkrect(0, g_scr_h - TASKBAR_H - 4, g_scr_w, g_scr_h)); }
    u64 t0 = kg_tsc();
    int n = ndirty;
    rect_t list[MAXDIRTY];
    display_rect_t dr[MAXDIRTY];
    memcpy(list, dirty, sizeof(rect_t) * n);
    ndirty = 0;
    for (int i = 0; i < n; i++) {
        compose_rect(list[i]);
        flush_rect(list[i]);
        st_pixels += (u64)(list[i].r - list[i].l) * (list[i].b - list[i].t);
        dr[i].x = list[i].l; dr[i].y = list[i].t; dr[i].w = list[i].r - list[i].l; dr[i].h = list[i].b - list[i].t;
    }
    if (dpy && dpy->present) dpy->present(dpy, dr, n);
    else if (dpy) kevent_set(&dpy->frame_done);
    st_frames++;
    last_compose_ms = kg_ms();
    st_compose_tsc += kg_tsc() - t0;
}

void wm_stats(void)
{
    u64 total = kg_tsc() - st_start_tsc, hz = tsc_hz ? tsc_hz : 1;
    u64 work = st_work_tsc + st_compose_tsc;
    kg_log("[gui] stats: %llu frames, %llu Kpixels composed, compose %llu ms, GUI threads busy %llu ms = %llu.%llu%% of %llu s, %llu input events; "
           "%llu pixels flushed, %llu cursor moves, %s cursor, display %s %ux%u\n",
           st_frames, st_pixels / 1000, st_compose_tsc * 1000 / hz, work * 1000 / hz, total ? work * 100 / total : 0,
           total ? work * 1000 / total % 10 : 0, total / hz, st_events, st_pixels, st_cursor_moves, hw_cursor ? "hardware" : "software",
           dpy ? dpy->name : "-", g_scr_w, g_scr_h);
}

/* ---- input: mouse ------------------------------------------------------ */
static wnd *window_at(int x, int y, int *ht)
{
    for (wnd *w = g_ztop; w; w = w->znext) {
        if (!(w->style & WS_VISIBLE) || w->minimized || (fullscreen && w == shell_taskman_window())) continue;
        int h = wm_hit_test(w, x, y);
        if (h != HTNOWHERE && (w->lw_flags & (LWA_COLORKEY | LWF_PIXELS)) && w->surf.px && x >= w->x && y >= w->y && x < w->x + w->w && y < w->y + w->h) {
            const u32 p = SPX(&w->surf, x - w->x, y - w->y);
            if (((w->lw_flags & LWA_COLORKEY) && (p & 0xFFFFFF) == w->lw_key) || ((w->lw_flags & LWF_PIXELS) && !(p >> 24))) continue;       /* transparent there */
        }
        if (h != HTNOWHERE && w->rgn && !rgn_has(w->rgn, x - w->x, y - w->y)) continue;
        if (h != HTNOWHERE && (w->exstyle & (WS_EX_TRANSPARENT | WS_EX_LAYERED)) == (WS_EX_TRANSPARENT | WS_EX_LAYERED)) continue;       /* click-through */
        if (h != HTNOWHERE) { *ht = h; return w; }
    }
    *ht = HTNOWHERE;
    return NULL;
}

static wnd *child_at(wnd *w, int sx, int sy)
{
    for (;;) {
        int cx, cy;
        wnd_client_screen(w, &cx, &cy);
        wnd *hit = NULL;
        for (wnd *c = w->child; c; c = c->next) {
            if (!(c->style & WS_VISIBLE)) continue;
            int x = sx - cx, y = sy - cy;
            if (x >= c->x && y >= c->y && x < c->x + c->w && y < c->y + c->h && (!c->rgn || rgn_has(c->rgn, x - c->x, y - c->y))) { hit = c; break; }
        }
        if (!hit) return w;
        if (hit->style & WS_DISABLED) return hit;
        /* static controls are transparent to the mouse unless SS_NOTIFY */
        if (hit->cls && !wstricmp(hit->cls->name, (const wchar *)L"STATIC") && !(hit->style & 0x100)) return w;
        w = hit;
    }
}

static int cursor_for_ht(int ht)
{
    switch (ht) {
    case HTLEFT: case HTRIGHT: return CUR_SIZEWE;
    case HTTOP: case HTBOTTOM: return CUR_SIZENS;
    case HTTOPLEFT: case HTBOTTOMRIGHT: return CUR_SIZENWSE;
    case HTTOPRIGHT: case HTBOTTOMLEFT: return CUR_SIZENESW;
    }
    return CUR_ARROW;
}

static HWND hot_hwnd;
static void set_hot(wnd *w, int hot)
{
    wnd *old = wnd_get(hot_hwnd);
    if (old && old != w && old->hot) { old->hot = 0; wm_paint_nc(old); }
    hot_hwnd = w ? w->hwnd : NULL;
    if (w && w->hot != hot) { w->hot = hot; wm_paint_nc(w); }
}

static UINT mk_flags(void)
{
    UINT f = 0;
    if (g_mouse_buttons & 1) f |= MK_LBUTTON;
    if (g_mouse_buttons & 2) f |= MK_RBUTTON;
    if (g_mouse_buttons & 4) f |= MK_MBUTTON;
    if (g_async_keys[VK_SHIFT] & 0x80) f |= MK_SHIFT;
    if (g_async_keys[VK_CONTROL] & 0x80) f |= MK_CONTROL;
    return f;
}

static void post_mouse(wnd *w, UINT msg)
{
    int cx, cy;
    wnd_client_screen(w, &cx, &cy);
    int x = g_mouse_x - cx, y = g_mouse_y - cy;
    queue_post(w->tid, w->hwnd, msg, mk_flags(), (LPARAM)(((u32)(u16)y << 16) | (u16)x), 0);
}

static void apply_drag(void)
{
    wnd *w = drag_w;
    int dx = g_mouse_x - drag_mx, dy = g_mouse_y - drag_my;
    rect_t r = drag_rect;
    if (drag == DRAG_MOVE) {
        if (w->maximized) {                   /* dragging a maximised window restores it under the pointer */
            int rw = w->restore.r - w->restore.l;
            wnd_show(w, SW_RESTORE);
            drag_rect = mkrect(g_mouse_x - rw / 2, 0, g_mouse_x - rw / 2 + rw, w->h);
            drag_mx = g_mouse_x; drag_my = g_mouse_y;
            r = drag_rect; dx = dy = 0;
        }
        int ny = r.t + dy;
        if (ny < 0) ny = 0;
        rect_t wa;
        wm_work_area(&wa);
        if (ny > wa.b - 8) ny = wa.b - 8;
        wnd_set_pos(w, r.l + dx, ny, 0, 0, 1, 0);
        return;
    }
    int minw = 140, minh = w->nct + 20;
    wnd_min_track(w, &minw, &minh);
    if (drag_ht == HTLEFT || drag_ht == HTTOPLEFT || drag_ht == HTBOTTOMLEFT) r.l = rmin(r.l + dx, r.r - minw);
    if (drag_ht == HTRIGHT || drag_ht == HTTOPRIGHT || drag_ht == HTBOTTOMRIGHT) r.r = rmax(r.r + dx, r.l + minw);
    if (drag_ht == HTTOP || drag_ht == HTTOPLEFT || drag_ht == HTTOPRIGHT) r.t = rmin(r.t + dy, r.b - minh);
    if (drag_ht == HTBOTTOM || drag_ht == HTBOTTOMLEFT || drag_ht == HTBOTTOMRIGHT) r.b = rmax(r.b + dy, r.t + minh);
    wnd_set_pos(w, r.l, r.t, r.r - r.l, r.b - r.t, 1, 1);
}

int wm_begin_drag(wnd *w, int ht)                          /* WM_SYSCOMMAND SC_MOVE, SC_SIZE from a program (its own title bar) */
{
    if (!(g_mouse_buttons & 1) || drag || (w->maximized && ht != HTCAPTION)) return 0;
    if (ht != HTCAPTION && (ht < HTLEFT || ht > HTBOTTOMRIGHT)) return 0;
    drag = ht == HTCAPTION ? DRAG_MOVE : DRAG_SIZE;
    drag_ht = ht; drag_w = w; drag_mx = g_mouse_x; drag_my = g_mouse_y;
    drag_rect = mkrect(w->x, w->y, w->x + w->w, w->y + w->h);
    g_capture = NULL;
    wnd_post_sent(w, WM_GETMINMAXINFO, 0, 0);
    wnd_post_sent(w, 0x0231, 0, 0);
    return 1;
}

static void mouse_event(const input_event_t *e)
{
    int ox = g_mouse_x, oy = g_mouse_y, ob = g_mouse_buttons;
    int nx = ox + e->dx, ny = oy + e->dy;
    if (e->pressed & INPUT_MOUSE_ABSOLUTE) { nx = (int)((s64)e->dx * g_scr_w >> 16); ny = (int)((s64)e->dy * g_scr_h >> 16); }   /* USB tablet */
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (nx >= g_scr_w) nx = g_scr_w - 1;
    if (ny >= g_scr_h) ny = g_scr_h - 1;
    int moved = nx != ox || ny != oy;
    if (um_cage(&nx, &ny)) moved = nx != ox || ny != oy;
    if (moved) { cursor_dirty(); g_mouse_x = nx; g_mouse_y = ny; cursor_dirty(); }
    if (warped) { warped = 0; moved = 1; }
    g_mouse_buttons = e->buttons & 7;
    g_async_keys[VK_LBUTTON] = (e->buttons & 1) ? 0x80 : 0;
    g_async_keys[VK_RBUTTON] = (e->buttons & 2) ? 0x80 : 0;
    g_async_keys[VK_MBUTTON] = (e->buttons & 4) ? 0x80 : 0;
    int ldown = (e->buttons & 1) && !(ob & 1), lup = !(e->buttons & 1) && (ob & 1);
    int rdown = (e->buttons & 2) && !(ob & 2), rup = !(e->buttons & 2) && (ob & 2);
    int mdown = (e->buttons & 4) && !(ob & 4), mup = !(e->buttons & 4) && (ob & 4);
    int x = g_mouse_x, y = g_mouse_y;

    /* 1. a drag in progress (move/resize/caption button) */
    if (drag) {
        wnd *w = drag_w;
        if (drag == DRAG_CAPBTN) {
            int ht = wm_hit_test(w, x, y), want = drag_ht == HTCLOSE ? 1 : drag_ht == HTMAXBUTTON ? 2 : 3;
            int hit = ht == drag_ht;
            if ((w->pressed == want) != hit) { w->pressed = hit ? want : 0; w->hot = hit ? want : 0; wm_paint_nc(w); }
            if (lup) {
                w->pressed = 0; w->hot = 0; wm_paint_nc(w);
                drag = DRAG_NONE;
                if (hit) {
                    UINT sc = drag_ht == HTCLOSE ? SC_CLOSE : drag_ht == HTMINBUTTON ? SC_MINIMIZE : w->maximized ? SC_RESTORE : SC_MAXIMIZE;
                    queue_post(w->tid, w->hwnd, WM_SYSCOMMAND, sc, 0, 0);
                }
            }
            return;
        }
        if (moved) apply_drag();
        if (lup) { drag = DRAG_NONE; wnd_post_sent(w, 0x0232, 0, 0); }       /* WM_EXITSIZEMOVE */
        return;
    }

    /* a release that belongs to a press the shell took (Start menu, taskbar) goes nowhere */
    if (lup && eat_up) { eat_up = 0; if (!start_open || !r_has(&start_r, x, y)) return; }
    int builtin = !shell_active();

    /* 2. the Start menu: items act on release, like Windows */
    if (builtin && start_open) {
        int in = r_has(&start_r, x, y);
        int hot = in ? start_item_at(x, y) : -1;
        if (hot != start_hot) { start_hot = hot; start_draw(); }
        if (ldown && in) { start_pressed = hot; eat_up = 1; return; }
        if (lup && in) {
            int item = start_pressed == hot ? hot : -1;
            start_pressed = -1;
            if (item >= 0 && item < napps) start_launch(apps[item]);
            else if (item == SB_CONSOLE) { start_show(0); pending_power = 3; }
            else if (item == SB_RESTART) { start_show(0); pending_power = 2; }
            else if (item == SB_SHUTDOWN) { start_show(0); pending_power = 1; }
            return;
        }
        if (ldown && !r_has(&tb_start_r, x, y - (g_scr_h - TASKBAR_H))) { start_show(0); eat_up = 1; return; }
        if (in) { wm_set_cursor(CUR_ARROW); return; }
    }

    /* 3. capture: the window that asked for the mouse gets everything */
    if (g_capture && wnd_get(g_capture->hwnd) == g_capture) {
        if (moved) post_mouse(g_capture, WM_MOUSEMOVE);
        if (ldown) post_mouse(g_capture, WM_LBUTTONDOWN);
        if (lup) post_mouse(g_capture, WM_LBUTTONUP);
        if (rdown) post_mouse(g_capture, WM_RBUTTONDOWN);
        if (rup) post_mouse(g_capture, WM_RBUTTONUP);
        if (mdown) post_mouse(g_capture, WM_MBUTTONDOWN);
        if (mup) post_mouse(g_capture, WM_MBUTTONUP);
        return;
    }

    /* 4. the taskbar */
    if (builtin && !fullscreen && y >= g_scr_h - TASKBAR_H) {
        set_hover(NULL);
        int ty = y - (g_scr_h - TASKBAR_H), hot = -2;
        if (r_has(&tb_start_r, x, ty)) hot = -1;
        for (int i = 0; i < tb_n; i++) if (r_has(&tb_btn[i].r, x, ty)) hot = i;
        if (hot != tb_hot) { tb_hot = hot; taskbar_draw(); }
        set_hot(NULL, 0);
        wm_set_cursor(CUR_ARROW);
        if (ldown) {
            eat_up = 1;
            if (hot == -1) start_show(!start_open);
            else if (hot >= 0) {
                wnd *w = wnd_get(tb_btn[hot].h);
                if (w) {
                    if (w == g_active && !w->minimized) wnd_show(w, SW_MINIMIZE);
                    else { if (w->minimized) wnd_show(w, SW_RESTORE); wnd_activate(w, WA_CLICKACTIVE); }
                }
            }
        }
        return;
    }
    if (builtin && tb_hot != -2) { tb_hot = -2; taskbar_draw(); }

    /* 5. windows */
    int ht;
    wnd *top = window_at(x, y, &ht);
    if (!top) {
        set_hover(NULL);
        set_hot(NULL, 0);
        wm_set_cursor(CUR_ARROW);
        if (ldown && g_active) wnd_activate(NULL, 0);
        return;
    }
    /* a window with a modal dialog open (disabled) only brings the dialog up */
    if (top->style & WS_DISABLED) {
        wm_set_cursor(CUR_ARROW);
        if (ldown || rdown)
            for (wnd *o = g_ztop; o; o = o->znext) if (o->owner_wnd == top && (o->style & WS_VISIBLE)) { wnd_activate(o, WA_CLICKACTIVE); break; }
        return;
    }
    if ((ldown || rdown || mdown) && top != g_active && !(top->exstyle & WS_EX_NOACTIVATE)) wnd_activate(top, WA_CLICKACTIVE);
    if (ht != HTCLIENT) {
        set_hover(NULL);
        int hot = ht == HTCLOSE ? 1 : ht == HTMAXBUTTON ? 2 : ht == HTMINBUTTON ? 3 : 0;
        set_hot(top, hot);
        wm_set_cursor(cursor_for_ht(ht));
        if (ldown && (ht == HTVSCROLL || ht == HTHSCROLL)) {   /* user32 tracks the scroll bar (user/controls2.c) */
            queue_post(top->tid, top->hwnd, WM_NCLBUTTONDOWN, (WPARAM)ht, (LPARAM)(((u32)(u16)y << 16) | (u16)x), 0);
            return;
        }
        if (ldown && ht == HTMENU) {              /* user32 tracks the menu (user/menu.c) */
            queue_post(top->tid, top->hwnd, WM_NCLBUTTONDOWN, HTMENU, (LPARAM)(((u32)(u16)y << 16) | (u16)x), 0);
            return;
        }
        if (ldown) {
            u64 now = kg_ms();
            int dbl = (ht == HTCAPTION && last_click_hwnd == top->hwnd && last_click_btn == -1 && now - last_click_ms < 500);
            last_click_hwnd = top->hwnd; last_click_ms = now; last_click_btn = -1;
            if (dbl && (top->style & WS_MAXIMIZEBOX)) {
                queue_post(top->tid, top->hwnd, WM_SYSCOMMAND, top->maximized ? SC_RESTORE : SC_MAXIMIZE, 0, 0);
                last_click_hwnd = NULL;
                return;
            }
            if (hot) { drag = DRAG_CAPBTN; drag_ht = ht; drag_w = top; top->pressed = hot; wm_paint_nc(top); return; }
            if (ht == HTCAPTION || ht == HTSYSMENU) { drag = DRAG_MOVE; }
            else if (ht >= HTLEFT && ht <= HTBOTTOMRIGHT) { drag = DRAG_SIZE; }
            else return;
            drag_ht = ht; drag_w = top; drag_mx = x; drag_my = y;
            drag_rect = mkrect(top->x, top->y, top->x + top->w, top->y + top->h);
            wnd_post_sent(top, WM_GETMINMAXINFO, 0, 0);        /* user32 asks the program for its limits now (UM_... SetMinTrack) */
            wnd_post_sent(top, 0x0231, 0, 0);                  /* WM_ENTERSIZEMOVE */
        }
        if (rdown && ht == HTCAPTION) {}
        return;
    }
    set_hot(NULL, 0);
    wnd *w = child_at(top, x, y);
    set_hover(w);
    if (ldown && w != top && !(w->style & WS_DISABLED)) {    /* a child's standard scroll bar */
        int sbh = wm_sb_hit(w, x, y);
        if (sbh) { queue_post(w->tid, w->hwnd, WM_NCLBUTTONDOWN, (WPARAM)sbh, (LPARAM)(((u32)(u16)y << 16) | (u16)x), 0); return; }
    }
    if (w->style & WS_DISABLED) { wm_set_cursor(CUR_ARROW); return; }
    /* the shape of the pointer: user32 sends WM_SETCURSOR when the program takes the message */
    if (moved) post_mouse(w, WM_MOUSEMOVE);
    if (ldown || rdown || mdown) {
        u64 now = kg_ms();
        int btn = ldown ? 0 : rdown ? 1 : 2;
        int dbl = (w->cls && (w->cls->style & CS_DBLCLKS)) && last_click_hwnd == w->hwnd && last_click_btn == btn &&
                  now - last_click_ms < 500 && x - last_click_x < 5 && last_click_x - x < 5 && y - last_click_y < 5 && last_click_y - y < 5;
        last_click_hwnd = dbl ? NULL : w->hwnd; last_click_ms = now; last_click_x = x; last_click_y = y; last_click_btn = btn;
        UINT base = btn == 0 ? WM_LBUTTONDOWN : btn == 1 ? WM_RBUTTONDOWN : WM_MBUTTONDOWN;
        post_mouse(w, dbl ? base + 2 : base);
    }
    if (lup) post_mouse(w, WM_LBUTTONUP);
    if (rup) post_mouse(w, WM_RBUTTONUP);
    if (mup) post_mouse(w, WM_MBUTTONUP);
    if (e->dz) {
        /* touchpads (drivers/input/ptp.c): INPUT_MOUSE_HIRES = dz already in WHEEL_DELTA units, INPUT_MOUSE_HWHEEL = horizontal */
        int delta = (e->pressed & INPUT_MOUSE_HIRES) ? e->dz : e->dz * 120;
        /* to the window under the pointer (Windows 10's "scroll inactive windows when I hover over them"); DefWindowProc passes it up */
        queue_post(w->tid, w->hwnd, (e->pressed & INPUT_MOUSE_HWHEEL) ? 0x020E /* WM_MOUSEHWHEEL */ : WM_MOUSEWHEEL, ((WPARAM)(u16)(short)delta << 16) | mk_flags(),
                   (LPARAM)(((u32)(u16)y << 16) | (u16)x), 0);
    }
}

/* ---- input: keyboard ---------------------------------------------------- */
/* The keyboard driver gives Windows virtual keys with left/right variants;
 * messages carry the generic VK_SHIFT/VK_CONTROL/VK_MENU like on Windows. */
static void key_event(const input_event_t *e)
{
    UINT vk = e->vk;
    if (!vk) return;
    UINT gvk = vk;
    if (vk == VK_LSHIFT || vk == VK_RSHIFT) gvk = VK_SHIFT;
    else if (vk == VK_LCONTROL || vk == VK_RCONTROL) gvk = VK_CONTROL;
    else if (vk == VK_LMENU || vk == VK_RMENU) gvk = VK_MENU;
    int was = g_async_keys[gvk] & 0x80;
    if (e->pressed) { g_async_keys[vk] |= 0x80; g_async_keys[gvk] |= 0x80; }
    else { g_async_keys[vk] &= 0x7F; if (gvk != vk && !(g_async_keys[vk ^ 1] & 0x80)) g_async_keys[gvk] &= 0x7F; if (gvk == vk) g_async_keys[vk] &= 0x7F; }
    if (vk == VK_CAPITAL && e->pressed) g_async_keys[VK_CAPITAL] ^= 1;
    int ctrl = g_async_keys[VK_CONTROL] & 0x80, alt = g_async_keys[VK_MENU] & 0x80;

    /* desktop shortcuts */
    static int win_alone, hot_down[256];
    int win = (g_async_keys[VK_LWIN] | g_async_keys[VK_RWIN]) & 0x80;
    if (vk == VK_LWIN || vk == VK_RWIN) {
        /* pressed and released alone it opens the Start menu, a shell program's with WM_SYSCOMMAND SC_TASKLIST */
        if (e->pressed) { if (!was) win_alone = 1; }
        else { if (win_alone && !win) { if (shell_active()) shell_win_key(); else start_show(!start_open); } win_alone = 0; }
        return;
    }
    if (e->pressed) win_alone = 0;
    if (start_open && e->pressed && vk == VK_ESCAPE) { start_show(0); return; }
    if (ctrl && alt && e->pressed && vk == 'P') { wm_stats(); return; }
    /* RegisterHotKey (shell.c): the key is not passed on, nor is its release */
    if (e->pressed && gvk < 256 && gvk != VK_SHIFT && gvk != VK_CONTROL && gvk != VK_MENU) {
        UINT mods = (alt ? MOD_ALT : 0) | (ctrl ? MOD_CONTROL : 0) | ((g_async_keys[VK_SHIFT] & 0x80) ? MOD_SHIFT : 0) | (win ? MOD_WIN : 0);
        if (shell_hotkey(gvk, mods, was != 0)) { hot_down[gvk] = 1; return; }
        if (win) return;                               /* Windows key combinations nobody registered go nowhere */
    }
    if (!e->pressed && gvk < 256 && hot_down[gvk]) { hot_down[gvk] = 0; return; }
    if (start_open) return;

    wnd *t = g_focus && wnd_get(g_focus->hwnd) ? g_focus : g_active;
    if (!t) return;
    if (wnd_top(t)->style & WS_DISABLED) return;
    UINT msg = e->pressed ? WM_KEYDOWN : WM_KEYUP;
    if ((alt && !ctrl) || gvk == VK_MENU) msg = e->pressed ? WM_SYSKEYDOWN : WM_SYSKEYUP;
    LPARAM lp = 1 | ((LPARAM)(e->scancode & 0xFF) << 16) | ((e->scancode & 0xE000) ? 1 << 24 : 0) |
                (alt ? 1 << 29 : 0) | (was && e->pressed ? 1 << 30 : 0) | (e->pressed ? 0 : (LPARAM)1 << 31);
    if (!e->pressed) lp |= 1 << 30;
    queue_post(t->tid, t->hwnd, msg, gvk == 0xE7 ? 0xE7 | (WPARAM)e->ch << 16 : gvk, lp, 0);      /* VK_PACKET: with its character */
}

/* WM_MOUSELEAVE for the window the pointer just left (controls use it for hover) */
static HWND hover_hwnd;
static void set_hover(wnd *w)
{
    HWND h = w ? w->hwnd : NULL;
    if (h == hover_hwnd) return;
    wnd *old = wnd_get(hover_hwnd);
    if (old) queue_post(old->tid, old->hwnd, 0x02A3, 0, 0, 0);     /* WM_MOUSELEAVE */
    hover_hwnd = h;
}

/* ---- the secure desktop: User Account Control ---------------------------------
 * wm_consent_prompt() is called by the kernel's security code (src/se.c
 * SE_SYS_ELEVATE: ShellExecute "runas", programs whose manifest asks for an
 * administrator). While it is up the screen shows a dimmed snapshot of the
 * desktop and our dialog, nothing else: programs cannot draw over it and get
 * no mouse or keyboard input (the input thread feeds only the dialog), so the
 * answer is the user's. Administrators answer Yes or No; a standard user must
 * give an administrator's name and password (checked by se.c, never by a
 * program). Returns 1 yes, 0 no, -1 when there is no desktop to ask on. */
static struct {
    volatile int active;
    int result, need_cred, focus;            /* focus: 0 user name, 1 password, 2 Yes, 3 No */
    char prog[96], path[200], user[32], pw[64];
    u32 *snap;
    rect_t box, yes, no, f_user, f_pw;
    kevent_t done;
} uac;
static volatile int uac_busy;
static int uac_on_screen(void) { return uac.active || secure; }

static void uac_compose(rect_t d)
{
    int W = g_scr_w;
    for (int y = d.t; y < d.b; y++) memcpy(&SPX(&back, d.l, y), uac.snap + (long long)y * W + d.l, (size_t)(d.r - d.l) * 4);
    rect_t b = uac.box;
    shadow(b, d, 400);
    g_fill_round(&back, d, b, 10, TH_FACE);
    g_fill_round(&back, d, mkrect(b.l, b.t, b.r, b.t + 54), 10, TH_ACCENT);
    g_fill(&back, d, mkrect(b.l, b.t + 44, b.r, b.t + 54), TH_ACCENT);
    g_frame_round(&back, d, b, 10, TH_ACCENT_DARK);
    /* a shield */
    g_fill_round(&back, d, mkrect(b.l + 18, b.t + 13, b.l + 42, b.t + 33), 4, 0xFFFFFF);
    g_fill_round(&back, d, mkrect(b.l + 23, b.t + 28, b.l + 37, b.t + 42), 7, 0xFFFFFF);
    g_fill(&back, d, mkrect(b.l + 29, b.t + 17, b.l + 31, b.t + 37), TH_ACCENT);
    g_fill(&back, d, mkrect(b.l + 22, b.t + 24, b.l + 38, b.t + 26), TH_ACCENT);
    g_text_a(&back, d, b.l + 54, b.t + 17, "User Account Control", &g_font_bold, 0xFFFFFF);
    int y = b.t + 72, lh = g_font_h(&g_font_ui) + 6;
    g_text_a(&back, d, b.l + 24, y, "Do you want to allow this app to make", &g_font_title, TH_CTRL_TEXT); y += g_font_h(&g_font_title) + 4;
    g_text_a(&back, d, b.l + 24, y, "changes to your device?", &g_font_title, TH_CTRL_TEXT); y += g_font_h(&g_font_title) + 16;
    g_text_a(&back, d, b.l + 24, y, uac.prog, &g_font_bold, TH_CTRL_TEXT); y += lh;
    g_text_a(&back, d, b.l + 24, y, "Verified publisher: Unknown", &g_font_ui, 0x6B5B4E); y += lh;
    char line[240];
    fmt_snprintf(line, sizeof line, "Command: %.60s", uac.path);
    g_text_a(&back, d, b.l + 24, y, line, &g_font_ui, 0x6B5B4E); y += lh + 6;
    if (uac.need_cred) {
        g_text_a(&back, d, b.l + 24, y, "To continue, enter an administrator's user name and password.", &g_font_ui, TH_CTRL_TEXT);
        for (int i = 0; i < 2; i++) {
            rect_t f = i ? uac.f_pw : uac.f_user;
            g_text_a(&back, d, b.l + 24, f.t + 7, i ? "Password" : "User name", &g_font_ui, TH_CTRL_TEXT);
            g_fill_round(&back, d, f, 4, 0xFFFFFF);
            g_frame_round(&back, d, f, 4, uac.focus == i ? TH_ACCENT : TH_CTRL_BORDER);
            char t[72];
            if (i) { size_t n = 0; for (const char *q = uac.pw; *q; q++) n += (*q & 0xC0) != 0x80; if (n > 40) n = 40; memset(t, '*', n); t[n] = 0; }
            else fmt_snprintf(t, sizeof t, "%s", uac.user);
            int tw = g_text_a(&back, d, f.l + 8, f.t + 7, t, &g_font_ui, TH_CTRL_TEXT);
            (void)tw;
            if (uac.focus == i) { int cx = f.l + 9 + g_text_w_a(&g_font_ui, t); g_fill(&back, d, mkrect(cx, f.t + 6, cx + 1, f.b - 6), TH_CTRL_TEXT); }
        }
    }
    for (int i = 0; i < 2; i++) {
        rect_t r = i ? uac.no : uac.yes;
        int foc = uac.focus == 2 + i;
        g_fill_round(&back, d, r, 5, i ? 0xFFFFFF : TH_ACCENT);
        g_frame_round(&back, d, r, 5, foc ? TH_CTRL_TEXT : i ? TH_CTRL_BORDER : TH_ACCENT_DARK);
        const char *t = i ? "No" : "Yes";
        g_text_a(&back, d, (r.l + r.r - g_text_w_a(&g_font_ui, t)) / 2, r.t + (r.b - r.t - g_font_h(&g_font_ui)) / 2, t, &g_font_ui, i ? TH_CTRL_TEXT : 0xFFFFFF);
    }
    if (!hw_cursor) g_cursor(&back, d, g_mouse_x, g_mouse_y, cursor_kind);
}
int kbd_append(char *t, size_t max, const input_event_t *e);          /* win32/nls/kernel/kbd.c: what a key types, as UTF-8 */
static void uac_finish(int r) { uac.result = r; kevent_set(&uac.done); }
static void uac_input(const input_event_t *e)
{
    if (e->type == INPUT_MOUSE) {
        int ox = g_mouse_x, oy = g_mouse_y, ob = g_mouse_buttons;
        int nx = ox + e->dx, ny = oy + e->dy;
        if (e->pressed & INPUT_MOUSE_ABSOLUTE) { nx = (int)((s64)e->dx * g_scr_w >> 16); ny = (int)((s64)e->dy * g_scr_h >> 16); }
        if (nx < 0) nx = 0;
        if (ny < 0) ny = 0;
        if (nx >= g_scr_w) nx = g_scr_w - 1;
        if (ny >= g_scr_h) ny = g_scr_h - 1;
        if (nx != ox || ny != oy) { cursor_dirty(); g_mouse_x = nx; g_mouse_y = ny; cursor_dirty(); }
        g_mouse_buttons = e->buttons & 7;
        if ((e->buttons & 1) && !(ob & 1)) {
            if (r_has(&uac.yes, nx, ny)) uac_finish(1);
            else if (r_has(&uac.no, nx, ny)) uac_finish(0);
            else if (uac.need_cred && r_has(&uac.f_user, nx, ny)) uac.focus = 0;
            else if (uac.need_cred && r_has(&uac.f_pw, nx, ny)) uac.focus = 1;
            wm_dirty(uac.box);
        }
        return;
    }
    if (e->type != INPUT_KEY || !e->pressed) return;
    if (e->vk == VK_ESCAPE) uac_finish(0);
    else if (e->vk == VK_RETURN) uac_finish(uac.focus == 3 ? 0 : 1);
    else if (e->vk == VK_TAB) uac.focus = uac.need_cred ? (uac.focus + 1) % 4 : (uac.focus == 2 ? 3 : 2);
    else if (uac.focus < 2 && uac.need_cred) {
        char *t = uac.focus ? uac.pw : uac.user;
        size_t max = uac.focus ? sizeof uac.pw : sizeof uac.user, n = strlen(t);
        if (e->vk == VK_BACK) { while (n && (t[--n] & 0xC0) == 0x80) { } t[n] = 0; }
        else kbd_append(t, max, e);
    } else if (!uac.need_cred && (e->vk == 'Y' || e->vk == 'N')) uac_finish(e->vk == 'Y');
    wm_dirty(uac.box);
}
/* ---- winlogon's secure desktop (see compose_rect) ----------------------------------- */
int wm_secure_enter(const wm_secure_t *s)
{
    if (!g_gui_active || !threads_started || !back.px) return -1;
    while (__atomic_exchange_n(&uac_busy, 1, __ATOMIC_ACQUIRE)) sleep_ms(50);    /* not while a consent prompt is up */
    W32_LOCK();
    secure = s;
    start_open = 0; drag = DRAG_NONE; toast[0] = 0;
    for (int i = 0; i < 256; i++) g_async_keys[i] &= 0x7F;      /* no key stays "down" behind the screen */
    wm_set_cursor(CUR_ARROW);
    wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));
    W32_UNLOCK();
    __atomic_store_n(&uac_busy, 0, __ATOMIC_RELEASE);
    kevent_set(&wm_ev);
    return 0;
}
void wm_secure_leave(void)
{
    W32_LOCK();
    secure = NULL;
    if (g_gui_active) { taskbar_draw(); wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h)); }
    W32_UNLOCK();
    kevent_set(&wm_ev);
}
int wm_secure_active(void) { return secure != NULL; }
/* uipi.c, clipbrd.c, gdi.c: a secure desktop (logon / lock / Ctrl+Alt+Del screen or the consent prompt) is up:
 * programs get no input, cannot insert any, and neither read the screen nor the clipboard */
int wm_secure_any(void) { return secure != NULL || uac.active; }
const u32 *wm_wallpaper(void) { return wall; }
/* a mouse event on the secure desktop: moves the pointer; 1 = the left button went down at *x, *y */
int wm_secure_mouse(const input_event_t *e, int *x, int *y)
{
    int ox = g_mouse_x, oy = g_mouse_y, ob = g_mouse_buttons;
    int nx = ox + e->dx, ny = oy + e->dy;
    if (e->pressed & INPUT_MOUSE_ABSOLUTE) { nx = (int)((s64)e->dx * g_scr_w >> 16); ny = (int)((s64)e->dy * g_scr_h >> 16); }
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (nx >= g_scr_w) nx = g_scr_w - 1;
    if (ny >= g_scr_h) ny = g_scr_h - 1;
    if (nx != ox || ny != oy) { cursor_dirty(); g_mouse_x = nx; g_mouse_y = ny; cursor_dirty(); }
    g_mouse_buttons = e->buttons & 7;
    *x = nx; *y = ny;
    return (e->buttons & 1) && !(ob & 1);
}

int wm_consent_prompt(const char *program, const char *path, int need_cred, char *user, int ulen, char *pw, int plen)
{
    if (!g_gui_active || !threads_started || !back.px) return -1;
    for (int i = 0; secure && i < 600; i++) sleep_ms(200);   /* the workstation is locked: the question waits for the user */
    if (secure) return 0;
    while (__atomic_exchange_n(&uac_busy, 1, __ATOMIC_ACQUIRE)) sleep_ms(50);
    int W = g_scr_w, H = g_scr_h;
    u32 *snap = kmalloc((size_t)W * H * 4);
    if (!snap) { __atomic_store_n(&uac_busy, 0, __ATOMIC_RELEASE); return -1; }
    W32_LOCK();
    if (!g_gui_active || W != g_scr_w || H != g_scr_h) { W32_UNLOCK(); kfree(snap); __atomic_store_n(&uac_busy, 0, __ATOMIC_RELEASE); return -1; }
    wm_dirty(mkrect(0, 0, W, H));
    wm_compose();                                         /* what is on the screen now, */
    for (int y = 0; y < H; y++) {                         /* dimmed */
        const u32 *src = &SPX(&back, 0, y);
        u32 *dst = snap + (long long)y * W;
        for (int x = 0; x < W; x++) dst[x] = ((src[x] >> 2) & 0x3F3F3F) + ((src[x] >> 3) & 0x1F1F1F);
    }
    uac.user[0] = uac.pw[0] = 0;
    strncpy(uac.prog, program, sizeof uac.prog - 1); uac.prog[sizeof uac.prog - 1] = 0;
    strncpy(uac.path, path, sizeof uac.path - 1); uac.path[sizeof uac.path - 1] = 0;
    uac.need_cred = need_cred;
    uac.focus = need_cred ? 0 : 3;                        /* Enter on a fresh prompt says No */
    uac.result = 0;
    uac.snap = snap;
    int bw = 540, bh = need_cred ? 392 : 286, bx = (W - bw) / 2, by = (H - bh) / 2;
    uac.box = mkrect(bx, by, bx + bw, by + bh);
    uac.f_user = mkrect(bx + 130, by + bh - 150, bx + bw - 24, by + bh - 118);
    uac.f_pw = mkrect(bx + 130, by + bh - 108, bx + bw - 24, by + bh - 76);
    uac.yes = mkrect(bx + bw - 24 - 2 * 120 - 12, by + bh - 54, bx + bw - 24 - 120 - 12, by + bh - 20);
    uac.no = mkrect(bx + bw - 24 - 120, by + bh - 54, bx + bw - 24, by + bh - 20);
    kevent_reset(&uac.done);
    start_open = 0; drag = DRAG_NONE;
    uac.active = 1;
    wm_dirty(mkrect(0, 0, W, H));
    W32_UNLOCK();
    kevent_set(&wm_ev);
    kg_log("[gui] UAC: consent prompt for %s on the secure desktop (%s) at %d,%d %dx%d yes=%d,%d no=%d,%d user=%d,%d password=%d,%d\n", uac.prog,
           need_cred ? "administrator credentials" : "Yes/No", bx, by, bw, bh, (uac.yes.l + uac.yes.r) / 2, (uac.yes.t + uac.yes.b) / 2,
           (uac.no.l + uac.no.r) / 2, (uac.no.t + uac.no.b) / 2, (uac.f_user.l + uac.f_user.r) / 2, (uac.f_user.t + uac.f_user.b) / 2,
           (uac.f_pw.l + uac.f_pw.r) / 2, (uac.f_pw.t + uac.f_pw.b) / 2);
    int w = kevent_wait(&uac.done, 120000);
    W32_LOCK();
    int r = w == 0 ? uac.result : 0;
    uac.active = 0;
    if (user && ulen > 0) { strncpy(user, uac.user, (size_t)ulen - 1); user[ulen - 1] = 0; }
    if (pw && plen > 0) { strncpy(pw, uac.pw, (size_t)plen - 1); pw[plen - 1] = 0; }
    memset(uac.pw, 0, sizeof uac.pw);
    uac.snap = NULL;
    if (g_gui_active) wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));
    W32_UNLOCK();
    kevent_set(&wm_ev);
    kfree(snap);
    kg_log("[gui] UAC: %s\n", w != 0 ? "no answer (timed out)" : r ? "the user allowed it" : "the user refused");
    __atomic_store_n(&uac_busy, 0, __ATOMIC_RELEASE);
    return r;
}

/* ---- the threads ------------------------------------------------------------ */
static volatile int last_minute = -1;

void wm_kick(void) { if (threads_started) kevent_set(&wm_ev); }
/* wake the input thread (it does what must not run under the lock: starting programs, power) */
static void wm_kick_input(void)
{
    input_event_t e;
    memset(&e, 0, sizeof e);
    e.type = 0;                               /* neither a key nor the mouse: just wakes input_wait */
    input_push(&e);
}

extern volatile u32 kbd_generation;                       /* win32/nls/kernel/kbd.c */
u32 kbd_hkl(void);
void shell_layout_changed(u32 hkl);                       /* shell.c */
static void input_thread(void *arg)
{
    (void)arg;
    for (;;) {
        input_event_t e;
        int got = input_wait(&e, 1000);
        if (!got && !pending_power && !pending_launch[0]) continue;
        W32_LOCK();
        u64 t0 = kg_tsc();
        int n = 0;
        if (got) do {
            if (!e.type) continue;                    /* wm_kick_input */
            st_events++;
            g_last_input_ms = kg_ms();
            if (!g_gui_active) continue;
            if ((uac.active || secure) && (e.mods & KMOD_INJECTED)) continue;   /* SendInput queued before the secure desktop came up */
            if (uac.active) { uac_input(&e); continue; }  /* the secure desktop takes all input */
            if (secure) { secure->input(&e); continue; }  /* ... and so do the logon / lock / Ctrl+Alt+Del screens */
            if (logon_hotkey && !(e.mods & KMOD_INJECTED) && logon_hotkey(&e)) continue;   /* Ctrl+Alt+Del, Win+L (win32/logon): the real keyboard only */
            if (e.type == INPUT_MOUSE) mouse_event(&e);
            else if (e.type == INPUT_KEY) key_event(&e);
        } while (++n < 64 && input_poll(&e));
        { static u32 seen; u32 g = kbd_generation; if (g != seen) { seen = g; shell_layout_changed((u32)kbd_hkl()); } }     /* another keyboard layout */
        char launch[64];
        launch[0] = 0;
        if (pending_launch[0]) { strcpy(launch, pending_launch); pending_launch[0] = 0; }
        int power = pending_power;
        pending_power = 0;
        st_work_tsc += kg_tsc() - t0;
        W32_UNLOCK();
        kevent_set(&wm_ev);
        if (launch[0] && kg_start_program(launch) < 0) kg_log("[gui] could not start %s\n", launch);
        if (power == 1) { kg_log("[gui] shut down from the Start menu\n"); kg_power(1); }
        if (power == 2) { kg_log("[gui] restart from the Start menu\n"); kg_power(0); }
        if (power == 3) {
            W32_LOCK();
            desktop_mode = 0;
            gui_leave_locked();
            W32_UNLOCK();
            kevent_set(&desktop_done);
        }
    }
}

static void compose_thread(void *arg)
{
    (void)arg;
    u64 last_sweep = 0;
    for (;;) {
        u64 wait = 1000;
        W32_LOCK();
        if (g_gui_active) {
            u64 now = kg_ms();
            if (caret_w && caret_shown > 0) {
                if (now - caret_toggle_ms >= 530) { caret_on = !caret_on; caret_toggle_ms = now; caret_dirty(); }
                u64 left = 530 - (now - caret_toggle_ms);
                if (left < wait) wait = left;
            }
            if (toast[0]) {
                if (now > toast_until) { toast[0] = 0; wm_dirty(mkrect(toast_r.l - SH, toast_r.t - SH, toast_r.r + SH, toast_r.b + SH + SH_DY)); }
                else if (toast_until - now < wait) wait = toast_until - now;
            }
            int Y, M, D, hh, mm;
            civil(kg_filetime(), &Y, &M, &D, &hh, &mm);
            if (hh * 60 + mm != clock_minute) taskbar_draw();
            if (display_changed) display_check();
            hw_cursor_setup();                        /* "mode cursor sw|hw" */
            extern int user_paint_pending(void);
            if (ndirty) {
                u64 since = now - last_compose_ms;
                /* at most ~60 frames a second, and not halfway through a repaint */
                if (since >= 16 && (!user_paint_pending() || since >= 100)) wm_compose();
                else wait = since >= 16 ? 10 : 16 - since;
            }
        }
        W32_UNLOCK();
        if (kg_ms() - last_sweep > 2000) {           /* windows of programs that ended without telling us */
            last_sweep = kg_ms();
            u32 dead[16];
            int nd = 0;
            W32_LOCK();
            for (wnd *t = g_ztop; t && nd < 16; t = t->znext) {
                int seen = 0;
                for (int i = 0; i < nd; i++) if (dead[i] == t->pid) seen = 1;
                if (!seen) dead[nd++] = t->pid;
            }
            W32_UNLOCK();
            for (int i = 0; i < nd; i++)
                if (!kg_process_alive(dead[i])) win32k_thread_exit(0, dead[i], 1);
        }
        kevent_wait(&wm_ev, wait);
    }
}

void wm_init(void)
{
    kevent_init(&wm_ev, 0, 0);
    kevent_init(&uac.done, 1, 0);
    uac_on = &uac.active;
    kevent_init(&desktop_done, 0, 0);
#ifdef KAPI_SHELL_COMMANDS
    kapi_shell_command("desktop", "show the Portals desktop (Start > Console comes back)", desktop_cmd);
#endif
}

/* ---- the display (kapi.h "displays", core/drivers/gpu) ------------------------- */
/* The buffers that depend on the screen size: back buffer (unless we compose
 * into the display's own RAM framebuffer), wallpaper, taskbar. */
static int screen_setup(void)
{
    int W = (int)fb.width, H = (int)fb.height;
    int zc = dpy && (dpy->caps & DCAP_FB_RAM) && fb.rshift == 16 && fb.gshift == 8 && fb.bshift == 0;
    u32 *nw = kg_alloc((size_t)W * H * 4), *nt = kg_alloc((size_t)W * TASKBAR_H * 4), *nb = NULL;
    if (!zc) nb = kg_alloc((size_t)W * H * 4);
    if (!nw || !nt || (!zc && !nb)) { kg_free(nw); kg_free(nt); kg_free(nb); return -1; }
    kg_free(wall); kg_free(taskbar.px); kg_free(back_mem);
    wall = nw; taskbar.px = nt; back_mem = nb;
    zero_copy = zc;
    if (zc) { back.px = (u32 *)fb.base; back.stride = (int)fb.stride; }
    else { back.px = back_mem; back.stride = W; }
    back.w = W; back.h = H;
    taskbar.w = W; taskbar.h = TASKBAR_H; taskbar.stride = W;
    g_scr_w = W; g_scr_h = H;
    fb_native = fb.rshift == 16 && fb.gshift == 8 && fb.bshift == 0;
    make_wallpaper();
    if (g_mouse_x >= W) g_mouse_x = W - 1;
    if (g_mouse_y >= H) g_mouse_y = H - 1;
    return 0;
}

/* The pointer image as straight ARGB: drawn once on black and once on white;
 * the difference gives the coverage (alpha) of anti-aliased edges. */
static void hw_cursor_load(void)
{
    if (!hw_cursor || hw_cursor_kind == cursor_kind) return;
    static u32 blk[32 * 32], wht[32 * 32], argb[32 * 32];
    rect_t r;
    g_cursor_rect(cursor_kind, 0, 0, &r);
    int hx = -r.l + 2, hy = -r.t + 2;                 /* hot spot inside a 32x32 image (2 px margin) */
    if (cursor_kind == CUR_WAIT) { hx = 12; hy = 12; }
    if (cursor_kind == CUR_IMAGE || cursor_kind == CUR_NONE) { hx = -r.l; hy = -r.t; }
    surf_t sb = { blk, 32, 32, 32 }, sw = { wht, 32, 32, 32 };
    for (int i = 0; i < 32 * 32; i++) { blk[i] = 0x000000; wht[i] = 0xFFFFFF; }
    g_cursor(&sb, mkrect(0, 0, 32, 32), hx, hy, cursor_kind);
    g_cursor(&sw, mkrect(0, 0, 32, 32), hx, hy, cursor_kind);
    for (int i = 0; i < 32 * 32; i++) {
        int a = 255 - (int)((wht[i] & 0xFF) - (blk[i] & 0xFF));      /* white - black = 255 - alpha */
        if (a <= 0) { argb[i] = 0; continue; }
        u32 c = 0;
        for (int sh = 0; sh < 24; sh += 8) {
            int v = (int)((blk[i] >> sh) & 0xFF) * 255 / a;
            c |= (u32)(v > 255 ? 255 : v) << sh;
        }
        argb[i] = (u32)a << 24 | c;
    }
    if (dpy->cursor_image(dpy, argb, 32, 32, hx, hy) == 0) {
        hw_cursor_kind = cursor_kind;
        hw_cursor_x = -1;                              /* send the position again */
    } else {
        kg_log("[gui] hardware cursor refused by %s: software pointer\n", dpy->name);
        hw_cursor = 0;
        cursor_dirty();
    }
}

static void hw_cursor_setup(void)
{
    int want = cursor_fits && dpy && (dpy->caps & DCAP_CURSOR) && dpy->cursor_image && dpy->cursor_move && !g_cursor_mode;
    if (want == hw_cursor && (!want || hw_cursor_kind == cursor_kind)) return;
    if (!want && hw_cursor) { dpy->cursor_image(dpy, NULL, 0, 0, 0, 0); hw_cursor = 0; hw_cursor_kind = -1; cursor_dirty(); return; }
    if (want) {
        cursor_dirty();                                /* the software pointer goes away */
        hw_cursor = 1; hw_cursor_kind = -1;
        hw_cursor_load();
        cursor_dirty();
    }
}

/* the new screen size: re-lay out what depends on it (lock held) */
static void relayout(int oldw, int oldh)
{
    int W = g_scr_w, H = g_scr_h;
    rect_t wa;
    wm_work_area(&wa);
    start_open = 0; start_hot = -1;
    drag = DRAG_NONE;
    toast[0] = 0;
    for (wnd *w = g_ztop; w; w = w->znext) {
        if (w->maximized) {
            wnd_set_pos(w, wa.l, wa.t, wa.r - wa.l, wa.b - wa.t, 1, 1);
        } else {
            int x = w->x, y = w->y;
            if (x + w->w > W) x = W - w->w;
            if (x < 0) x = 0;
            if (y + CAPTION_H > wa.b) y = wa.b - w->h;
            if (y < 0) y = 0;
            if (x != w->x || y != w->y) wnd_set_pos(w, x, y, 0, 0, 1, 0);
            /* a restored size bigger than the screen is kept (like Windows), the title bar stays reachable */
        }
        if (w->maximized && (w->restore.r > W || w->restore.b > wa.b)) {     /* "Restore" must land on the screen */
            int rw = rmin(w->restore.r - w->restore.l, W), rh = rmin(w->restore.b - w->restore.t, wa.b - wa.t);
            int rx = rmax(0, rmin(w->restore.l, W - rw)), ry = rmax(0, rmin(w->restore.t, wa.b - rh));
            w->restore = mkrect(rx, ry, rx + rw, ry + rh);
        }
        queue_post(w->tid, w->hwnd, 0x007E /* WM_DISPLAYCHANGE */, 32, (LPARAM)(((u32)(u16)H << 16) | (u16)W), 0);
    }
    kg_log("[gui] desktop re-laid out: %dx%d -> %dx%d, work area %dx%d\n", oldw, oldh, W, H, wa.r - wa.l, wa.b - wa.t);
}

/* Change the resolution (lock held). Returns 0, -2 the display cannot show
 * that mode, -1 failed (the old mode stays). */
int wm_set_display_mode(int w, int h, int hz)
{
    display_t *d = dpy ? dpy : display_primary();
    if (!d) return -1;
    if (!g_gui_active) {                               /* the console keeps its mode; the desktop starts in this one */
        if (!(d->caps & DCAP_MODESET) && (w != d->mode.width || h != d->mode.height)) return -2;
        display_mode_t m[GPU_MODES_MAX];
        int n = d->get_modes ? d->get_modes(d, m, GPU_MODES_MAX) : 0, ok = 0;
        for (int i = 0; i < n; i++) if (m[i].width == w && m[i].height == h) ok = 1;
        if (!ok) return -2;
        g_desktop_w = w; g_desktop_h = h;
        return 0;
    }
    if (w == g_scr_w && h == g_scr_h && (!hz || hz == d->mode.refresh)) return 0;
    if (w < 640 || h < 480) return -2;
    u64 t0 = kg_ms();
    int oldw = g_scr_w, oldh = g_scr_h;
    int r = display_set_mode(d, (u32)w, (u32)h, (u32)hz);
    if (r != 0) {
        kg_log("[gui] display %s: mode %dx%d refused\n", d->name, w, h);
        fb = d->fb;
        if ((int)fb.width != g_scr_w || (int)fb.height != g_scr_h) { screen_setup(); relayout(oldw, oldh); }
        else if (zero_copy) back.px = (u32 *)fb.base;
        wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));
        return -2;
    }
    fb = d->fb;
    if (screen_setup() != 0) {                         /* no memory: go back */
        kg_log("[gui] not enough memory for %dx%d\n", w, h);
        display_set_mode(d, (u32)oldw, (u32)oldh, 0);
        fb = d->fb;
        screen_setup();
        wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));
        return -1;
    }
    relayout(oldw, oldh);
    hw_cursor_x = -1; hw_cursor_kind = -1;
    if (hw_cursor) hw_cursor_load();
    cursor_dirty();
    taskbar_draw();
    ndirty = 0;
    wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));
    kevent_set(&wm_ev);
    g_desktop_w = g_scr_w; g_desktop_h = g_scr_h;
    kg_log("[gui] display mode %dx%d@%d on %s (%s, stride %u) in %llu ms\n", g_scr_w, g_scr_h, d->mode.refresh, d->name,
           zero_copy ? "composed in place" : "copied", fb.stride, kg_ms() - t0);
    return 0;
}

static void display_listener(display_t *d, int ev)
{
    if (ev == DISPLAY_EV_HOTPLUG && d == dpy) { display_changed = 1; wm_kick(); }
}

/* hot-plug: the monitor changed; follow its preferred mode unless the user chose one */
static void display_check(void)
{
    display_changed = 0;
    if (!g_gui_active || !dpy || g_user_mode_set || !dpy->get_modes) return;
    display_mode_t m[GPU_MODES_MAX];
    int n = dpy->get_modes(dpy, m, GPU_MODES_MAX);
    for (int i = 0; i < n; i++)
        if (m[i].flags & DMODE_PREFERRED) {
            kg_log("[gui] display %s changed: preferred mode now %ux%u\n", dpy->name, m[i].width, m[i].height);
            wm_set_display_mode(m[i].width, m[i].height, 0);
            return;
        }
}

/* Benchmarks for the shell command "gfxbench" (lock held): full-screen
 * compose + present, present only, and a clock-sized update. */
void wm_bench(int frames)
{
    if (!g_gui_active) { kg_log("gfxbench: the desktop is not on\n"); return; }
    if (frames < 1) frames = 1;
    /* wall-clock time (the APIC timer), not the TSC: under emulation the TSC rate is only an estimate */
    u64 t0 = kg_ms();
    for (int i = 0; i < frames; i++) { wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h)); wm_compose(); }
    u64 t1 = kg_ms();
    display_rect_t full = { 0, 0, g_scr_w, g_scr_h };
    for (int i = 0; i < frames; i++) { if (dpy && dpy->present) dpy->present(dpy, &full, 1); else flush_rect(mkrect(0, 0, g_scr_w, g_scr_h)); }
    u64 t2 = kg_ms();
    rect_t clk = mkrect(g_scr_w - 120, g_scr_h - TASKBAR_H, g_scr_w, g_scr_h);
    for (int i = 0; i < frames; i++) { taskbar_draw(); ndirty = 0; wm_dirty(clk); wm_compose(); }
    u64 t3 = kg_ms();
    /* microseconds per frame */
    u64 a = (t1 - t0) * 1000 / frames, b = (t2 - t1) * 1000 / frames, c = (t3 - t2) * 1000 / frames;
    char fa[16], fb2[16], fc[16];
    fmt_snprintf(fa, sizeof fa, a ? "%llu" : ">%d", a ? 1000000 / a : 1000 * frames);
    fmt_snprintf(fb2, sizeof fb2, b ? "%llu" : ">%d", b ? 1000000 / b : 1000 * frames);
    fmt_snprintf(fc, sizeof fc, c ? "%llu" : ">%d", c ? 1000000 / c : 1000 * frames);
    kg_log("[gui] gfxbench %s %dx%d %s: full-screen redraw %llu.%llu ms/frame = %s fps; present only %llu.%llu ms = %s fps; "
           "clock update (taskbar redraw + %dx%d compose) %llu.%llu ms = %s fps\n",
           dpy ? dpy->name : "-", g_scr_w, g_scr_h, zero_copy ? "in place" : "copy", a / 1000, a / 100 % 10, fa,
           b / 1000, b / 100 % 10, fb2, clk.r - clk.l, clk.b - clk.t, c / 1000, c / 100 % 10, fc);
}

/* ---- entering and leaving the desktop (w32_lock held) -------------------------- */
int gui_enter(void)
{
    if (g_gui_active) return 1;
    font_start();                             /* the TrueType fonts (font.c), if nobody asked yet */
    dpy = display_primary();
    if (!dpy || !dpy->mode.width) {
        if (dpy && dpy->set_mode && dpy->get_modes) {           /* a display nobody has set up yet: its preferred mode */
            display_mode_t m[GPU_MODES_MAX];
            int n = dpy->get_modes(dpy, m, GPU_MODES_MAX);
            for (int i = 0; i < n; i++) if ((m[i].flags & DMODE_PREFERRED) && display_set_mode(dpy, m[i].width, m[i].height, 0) == 0) break;
        }
        if (!dpy || !dpy->mode.width) { kg_log("[gui] no usable framebuffer: windows stay invisible\n"); return 0; }
    }
    if (g_desktop_w && (g_desktop_w != dpy->mode.width || g_desktop_h != dpy->mode.height))
        if (display_set_mode(dpy, (u32)g_desktop_w, (u32)g_desktop_h, 0) != 0) kg_log("[gui] mode %dx%d refused\n", g_desktop_w, g_desktop_h);
    fb = dpy->fb;
    if (fb.width < 640 || fb.height < 480) { kg_log("[gui] no usable framebuffer: windows stay invisible\n"); return 0; }
    int W = (int)fb.width, H = (int)fb.height;
    if (!gfx_ready || W != g_scr_w || H != g_scr_h || (zero_copy && back.px != fb.base) || !zero_copy != !((dpy->caps & DCAP_FB_RAM) && fb.rshift == 16 && fb.bshift == 0)) {
        if (!gfx_ready) { g_mouse_x = W / 2; g_mouse_y = H / 2; }
        if (screen_setup() != 0) { kg_log("[gui] not enough memory for the desktop\n"); return 0; }
    }
    if (!gfx_ready) {
        gfx_ready = 1;
        gfx_init();
        for (int i = 0; i < R; i++)
            for (int j = 0; j < R; j++) {
                float dx = R - (j + 0.5f), dy = R - (i + 0.5f), d = __builtin_sqrtf(dx * dx + dy * dy);
                float a = R - d + 0.5f, b = (R - 1) - d + 0.5f;
                a = a < 0 ? 0 : a > 1 ? 1 : a; b = b < 0 ? 0 : b > 1 ? 1 : b;
                cov_tab[i][j] = (u8)(a * 255);
                ring_tab[i][j] = (u8)((a - b) * 255);
            }
        for (int i = 0; i <= SH; i++)
            for (int j = 0; j <= SH; j++) {
                float d = __builtin_sqrtf((float)(i * i + j * j)) / SH;
                float v = d >= 1 ? 0 : (1 - d) * (1 - d);
                sh_tab[i][j] = (u8)(v * 70);
            }
        /* TSC speed, for the statistics */
        u64 t0 = kg_tsc(), m0 = kg_ms();
        while (kg_ms() - m0 < 20) cpu_relax();
        tsc_hz = (kg_tsc() - t0) * 50;
        display_listen(display_listener);
    }
    g_gui_active = 1;
    con_release_screen(1);
    cursor_kind = CUR_ARROW;
    hw_cursor = 0; hw_cursor_kind = -1; hw_cursor_x = -1;
    hw_cursor_setup();
    ndirty = 0;
    st_start_tsc = kg_tsc(); st_work_tsc = st_frames = st_pixels = st_compose_tsc = st_events = st_cursor_moves = 0;
    taskbar_draw();
    wm_dirty(mkrect(0, 0, W, H));
    if (!threads_started) {
        threads_started = 1;
        kthread_create("gui-input", input_thread, NULL);
        kthread_create("gui-compose", compose_thread, NULL);
    }
    kevent_set(&wm_ev);
    kg_log("[gui] display %s: %s, mode %ux%u@%u, %s, %s cursor\n", dpy->name, dpy->desc ? dpy->desc : "", dpy->mode.width,
           dpy->mode.height, dpy->mode.refresh, zero_copy ? "composed in place, damage flushed" : (dpy->caps & DCAP_PRESENT) ? "copied, damage flushed" : "copied to the scanned-out framebuffer",
           hw_cursor ? "hardware" : "software");
    kg_log("[gui] desktop on: %dx%d, framebuffer %s\n", W, H, fb_native ? "XRGB (direct copy)" : "converted");
    return 1;
}

static void gui_leave_locked(void)
{
    if (!g_gui_active) return;
    wm_stats();
    start_open = 0;
    drag = DRAG_NONE;
    g_gui_active = 0;
    if (hw_cursor) { dpy->cursor_image(dpy, NULL, 0, 0, 0, 0); hw_cursor = 0; }
    /* the text console draws into the firmware's mode (fb_get) */
    const fb_info_t *con = fb_get();
    if (dpy && dpy->boot_display && con && (dpy->mode.width != con->width || dpy->mode.height != con->height)) {
        if (display_set_mode(dpy, con->width, con->height, 0) == 0) kg_log("[gui] display %s back to the console's %ux%u\n", dpy->name, con->width, con->height);
    }
    con_release_screen(0);
    kg_log("[gui] desktop off, back to the console\n");
}

/* The TrueType fonts arrived (or changed) while the desktop is on: redraw the
 * frames, the taskbar and every window with the new metrics (lock held). */
void wm_fonts_changed(void)
{
    for (wnd *w = g_ztop; w; w = w->znext) {
        wm_paint_nc(w);
        wnd_invalidate(w, NULL, 1);
        wm_dirty_window(w);
    }
    taskbar_draw();
    wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));
}

/* The last window closed: give the screen back unless the desktop was asked for. */
void gui_maybe_leave(void)
{
    W32_LOCK();
    if (g_gui_active && !desktop_mode && !g_ztop) gui_leave_locked();
    else if (g_gui_active) taskbar_draw();
    W32_UNLOCK();
}

/* The shell command "desktop": show the desktop until Start > Console. */
/* The shell program: the value "Shell" of HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon
 * (default explorer.exe, found in C:\PORTALS\SYSTEM). It registers its taskbar with SetTaskmanWindow and
 * the kernel's built-in taskbar and Start menu step aside (shell.c); they stay when the program is not
 * there, and come back when it ends. "desktop builtin" does not start it. */
int cm_kget(const char *path, const char *value, u32 *type, void *buf, u32 *size);
static int no_shell_program;
static void start_shell_program(void)
{
    char sh[160] = "explorer.exe";
    wchar w[160];
    u32 sz = sizeof w - 2, type = 0;
    memset(w, 0, sizeof w);
    if (!cm_kget("MACHINE\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon", "Shell", &type, w, &sz) && (type == 1 || type == 2))
        sh[utf16_to_utf8(w, (size_t)wstrlen(w), sh, sizeof sh - 1)] = 0;
    if (no_shell_program || !sh[0]) { kg_log("[gui] shell: none (built-in taskbar and Start menu)\n"); return; }
    W32_LOCK();
    int have = shell_active();
    W32_UNLOCK();
    if (have) return;
    if (kg_start_program(sh) < 0) kg_log("[gui] shell: %s could not be started: built-in taskbar and Start menu\n", sh);
    else kg_log("[gui] shell: %s started (Winlogon\\Shell)\n", sh);
}

void wm_start_shell(void) { start_shell_program(); }      /* win32/logon: after a later sign-in */
static __attribute__((unused)) void desktop_cmd(const char *args)
{
    no_shell_program = args && strstr(args, "builtin") != NULL;
    gui_desktop();
}

void gui_desktop(void)
{
    font_wait_ready(15000);                   /* C:\PORTALS\FONTS (font.c): draw with TrueType from the start */
    display_load_saved();                     /* the resolution chosen in Settings (the registry) */
    shell_load_settings();                    /* the time zone */
    W32_LOCK();
    desktop_mode = 1;
    int ok = gui_enter();
    W32_UNLOCK();
    if (!ok) { desktop_mode = 0; return; }
    /* winlogon (win32/logon): the first-boot, lock and sign-in screens on the secure desktop, or the
     * automatic logon; it returns when a user's session exists */
    if (logon_start && !logon_start()) { W32_LOCK(); desktop_mode = 0; gui_leave_locked(); W32_UNLOCK(); return; }
    start_shell_program();
    kg_log("[gui] desktop ready: click Start (or press the Windows key)\n");
    kevent_reset(&desktop_done);
    while (desktop_mode) kevent_wait(&desktop_done, 1000);
}

/* ---- power (drivers/acpi/power_sys.c) ------------------------------------------ */
/* WM_POWERBROADCAST to every top-level window (PBT_APMPOWERSTATUSCHANGE when
 * the AC adapter or the battery changed), and the tray is drawn again. */
void wm_power_broadcast(u32 wparam)
{
    W32_LOCK();
    for (wnd *w = g_ztop; w; w = w->znext)
        if (!w->parent) queue_post(w->tid, w->hwnd, 0x0218 /* WM_POWERBROADCAST */, wparam, 0, 0);
    if (g_gui_active) taskbar_draw();
    W32_UNLOCK();
    wm_kick();
}

/* The screen off (lid closed, standby) or on again. There is no panel power
 * control yet (eDP/DPMS): off = black pixels and no composing, plus the
 * backlight at its lowest where the display driver has one. Returns 1 if the
 * desktop owns the screen (0: the caller blanks the text console itself). */
int wm_screen_power(int on)
{
    static int saved_backlight = -1;
    W32_LOCK();
    if (!g_gui_active) { W32_UNLOCK(); return 0; }
    if (!on && !screen_off) {
        screen_off = 1;
        if (hw_cursor) { dpy->cursor_image(dpy, NULL, 0, 0, 0, 0); hw_cursor_kind = -1; }
        for (int y = 0; y < g_scr_h; y++) memset((u32 *)fb.base + (long long)y * fb.stride, 0, (size_t)g_scr_w * 4);
        display_rect_t all = { 0, 0, g_scr_w, g_scr_h };
        if (dpy && dpy->present) dpy->present(dpy, &all, 1);
        if (dpy && dpy->set_backlight) { saved_backlight = dpy->set_backlight(dpy, -1); dpy->set_backlight(dpy, 0); }
    } else if (on && screen_off) {
        screen_off = 0;
        if (dpy && dpy->set_backlight && saved_backlight >= 0) dpy->set_backlight(dpy, saved_backlight);
        if (hw_cursor) { hw_cursor_x = -1; hw_cursor_load(); }
        taskbar_draw();
        wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));
    }
    W32_UNLOCK();
    wm_kick();
    return 1;
}
