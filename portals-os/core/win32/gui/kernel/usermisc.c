/*
 * usermisc.c - NR_UserMisc: layered windows with their own pixels, the pointer (position, clipping, pictures),
 * window placement, frames whose size the program decides (WM_NCCALCSIZE), moving and sizing begun by a program.
 * SendMessage between threads (UM_SEND...) is in win32k.c, next to the message queues.
 */
#include "gui.h"

extern int uipi_allows(wnd *w, UINT msg);
extern int uipi_secure_blocks(const char *what);
#define UIPI_CHANGE 0xFFFFFFFFu

/* ==== UpdateLayeredWindow ================================================== */
static u64 update_layered(const ulw_args *ua)
{
    ulw_args a;
    POINT dst = { 0, 0 }, src = { 0, 0 };
    SIZE sz = { 0, 0 };
    if (!UOK(ua, sizeof a, 0)) return 0;
    memcpy(&a, ua, sizeof a);
    if (a.dst) { if (!UOK(a.dst, sizeof dst, 0)) return 0; memcpy(&dst, a.dst, sizeof dst); }
    if (a.srcpt) { if (!UOK(a.srcpt, sizeof src, 0)) return 0; memcpy(&src, a.srcpt, sizeof src); }
    if (a.size) { if (!UOK(a.size, sizeof sz, 0)) return 0; memcpy(&sz, a.size, sizeof sz); if (sz.cx < 1 || sz.cy < 1 || sz.cx > 16384 || sz.cy > 16384) return 0; }
    u64 r = 0;
    W32_LOCK();
    wnd *w = wnd_get(a.hwnd);
    if (w && !w->parent && (w->exstyle & WS_EX_LAYERED) && uipi_allows(w, UIPI_CHANGE)) {
        wm_dirty_window(w);
        if (a.dst || a.size) wnd_set_pos(w, dst.x, dst.y, sz.cx, sz.cy, a.dst != NULL, a.size != NULL);
        r = !a.src || gdi_copy_from(a.src, &w->surf, src.x, src.y, w->w, w->h);
        if (r) {
            w->lw_flags = (u8)(LWF_PIXELS | (a.flags & 1));                                  /* ULW_COLORKEY 1, ULW_ALPHA 2, ULW_OPAQUE 4 */
            w->lw_key = cref2px(a.key);
            w->lw_alpha = a.flags & 2 ? (u8)(a.blend >> 16) : 255;
            if (a.src && (!(a.flags & 2) || !(a.blend >> 24 & 1)))                          /* no alpha in the picture: all of it shows */
                for (int y = 0; y < w->surf.h; y++) for (int x = 0; x < w->surf.w; x++) SPX(&w->surf, x, y) |= 0xFF000000u;
            validate_all(w);
        }
        wm_dirty_window(w);
    }
    W32_UNLOCK();
    return r;
}

/* ==== the pointer ========================================================== */
static struct { rect_t r; u32 pid; int on; } cage;         /* ClipCursor */
int um_cage(int *x, int *y)                                /* wm.c, before the pointer moves (lock held) */
{
    if (!cage.on) return 0;
    if (!g_active || g_active->pid != cage.pid) { cage.on = 0; return 0; }          /* another program came to the front */
    if (*x < cage.r.l) *x = cage.r.l;
    if (*y < cage.r.t) *y = cage.r.t;
    if (*x >= cage.r.r) *x = cage.r.r - 1;
    if (*y >= cage.r.b) *y = cage.r.b - 1;
    return 1;
}

void um_process_gone(u32 pid)
{
    if (cage.pid == pid) cage.on = 0;
}

static u64 k_UserMisc(int op, u64 a, u64 b, u64 c, u64 d, u64 e)
{
    u64 r = 0;
    if (op <= UM_DATA) return user_send_op(op, a, b, c, d);
    switch (op) {
    case UM_ULW: return update_layered((const ulw_args *)a);
    case UM_CURSORIMAGE: {
        const int w = (int)b, h = (int)c;
        if (w < 1 || h < 1 || w > 256 || h > 256 || !UOK(a, (size_t)w * (size_t)h * 4, 0)) return 0;
        u32 *px = kg_alloc((size_t)w * (size_t)h * 4);
        if (!px) return 0;
        memcpy(px, (const void *)a, (size_t)w * (size_t)h * 4);
        W32_LOCK();
        if (!uipi_secure_blocks("insert input")) { wm_set_cursor_image(px, w, h, (int)(d & 0xFFFF), (int)(d >> 16 & 0xFFFF)); px = NULL; r = 1; }
        W32_UNLOCK();
        kg_free(px);
        return r;
    }
    case UM_PLACEMENT: {
        wndpl p;
        if (!UOK(c, sizeof p, !b)) return 0;
        if (b) memcpy(&p, (const void *)c, sizeof p);
        W32_LOCK();
        wnd *w = wnd_get((HWND)a);
        if (w && !b) {
            memset(&p, 0, sizeof p);
            p.show = w->minimized ? SW_SHOWMINIMIZED : w->maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
            p.flags = w->minimized && w->maximized ? 2 : 0;                              /* WPF_RESTORETOMAXIMIZED */
            p.min.x = p.min.y = p.max.x = p.max.y = -1;
            rect_t q = w->maximized ? w->restore : mkrect(w->x, w->y, w->x + w->w, w->y + w->h), wa = mkrect(0, 0, 0, 0);
            if (!w->parent && !(w->exstyle & WS_EX_TOOLWINDOW)) wm_work_area(&wa);        /* workspace coordinates */
            q = r_off(q, -wa.l, -wa.t);
            memcpy(&p.normal, &q, sizeof q);
            r = 1;
        } else if (w && uipi_allows(w, UIPI_CHANGE)) {
            rect_t q, wa = mkrect(0, 0, 0, 0);
            memcpy(&q, &p.normal, sizeof q);
            if (!w->parent && !(w->exstyle & WS_EX_TOOLWINDOW)) wm_work_area(&wa);
            q = r_off(q, wa.l, wa.t);
            if (w->maximized) w->restore = q;
            if (!w->maximized || p.show != SW_SHOWMAXIMIZED) { if (!w->maximized) wnd_set_pos(w, q.l, q.t, q.r - q.l, q.b - q.t, 1, 1); }
            r = 1;                                          /* user mode calls ShowWindow with p.show */
        }
        W32_UNLOCK();
        if (r && !b) memcpy((void *)c, &p, sizeof p);
        return r;
    }
    case UM_NCINSETS: {
        int v[4];
        if (!UOK(c, sizeof v, !b)) return 0;
        if (b) memcpy(v, (const void *)c, sizeof v);
        W32_LOCK();
        wnd *w = wnd_get((HWND)a);
        if (w && !b) { v[0] = w->ncl; v[1] = w->nct; v[2] = w->ncr; v[3] = w->ncb; r = 1; }
        else if (w && w->pid == current_pid()) {
            for (int i = 0; i < 4; i++) if (v[i] < 0) v[i] = 0;
            if (v[0] + v[2] <= rmax(w->w, 1) && v[1] + v[3] <= rmax(w->h, 1) && (v[0] != w->ncl || v[1] != w->nct || v[2] != w->ncr || v[3] != w->ncb)) {
                w->nc_custom = 1;
                w->ncl = v[0]; w->nct = v[1]; w->ncr = v[2]; w->ncb = v[3];
                if (w->style & WS_VISIBLE) { wm_paint_nc(w); wnd_invalidate(w, NULL, 1); }
            }
            r = 1;
        }
        W32_UNLOCK();
        if (r && !b) memcpy((void *)c, v, sizeof v);
        return r;
    }
    case UM_PARENTS: {
        HWND l[32];
        int n = 0;
        if (c > 32) c = 32;
        if (!UOK(b, c * sizeof(HWND), 1)) return 0;
        W32_LOCK();
        for (wnd *w = wnd_get((HWND)a); w && n < (int)c; w = w->parent) l[n++] = w->hwnd;
        W32_UNLOCK();
        memcpy((void *)b, l, (size_t)n * sizeof(HWND));
        return (u64)n;
    }
    }
    rect_t rc = mkrect(0, 0, 0, 0);
    if (op == UM_CLIPCURSOR) { if (b && !UOK(b, sizeof rc, a != 0)) return 0; if (b && !a) memcpy(&rc, (const void *)b, sizeof rc); }
    if (op == UM_CURSORINFO && !UOK(a, sizeof(POINT), 1)) return 0;
    W32_LOCK();
    switch (op) {
    case UM_SETCURSORPOS:
        if (uipi_secure_blocks("insert input")) break;
        wm_warp((int)a, (int)b);
        r = 1;
        break;
    case UM_CLIPCURSOR:
        if (a) rc = cage.on ? cage.r : mkrect(0, 0, g_scr_w, g_scr_h);
        else {
            cage.on = 0;
            rc = r_and(rc, mkrect(0, 0, g_scr_w, g_scr_h));
            if (b && !r_empty(&rc) && g_active && g_active->pid == current_pid()) { cage.on = 1; cage.r = rc; cage.pid = current_pid(); wm_warp(g_mouse_x, g_mouse_y); }
        }
        r = 1;
        break;
    case UM_CURSORINFO: r = (u64)wm_cursor_state(); rc.l = g_mouse_x; rc.t = g_mouse_y; break;
    case UM_NCPAINT: { wnd *w = wnd_get((HWND)a); if (w) { wm_paint_nc(w); r = 1; } break; }
    case UM_MOVESIZE: { wnd *w = wnd_get((HWND)a); if (w && !w->parent && w->tid == current_tid()) r = (u64)wm_begin_drag(w, (int)b); break; }
    case UM_FLASH: { wnd *w = wnd_get((HWND)a); if (w) { r = w == g_active; if (b && w != g_active) shell_window_update(w, 1); } break; }
    case UM_QSTATUS: r = user_queue_status(); break;
    case UM_DISCARD: user_discard((HWND)a, (UINT)b, (UINT)c); r = 1; break;
    }
    W32_UNLOCK();
    if (op == UM_CLIPCURSOR && a && b) memcpy((void *)b, &rc, sizeof rc);
    if (op == UM_CURSORINFO) memcpy((void *)a, &rc, sizeof(POINT));
    (void)e;
    return r;
}

static int um_init(void) { return ksyscall_register(NR_UserMisc, (ksyscall_fn)(void *)k_UserMisc); }
static driver_t um_driver = { "usermisc", um_init, NULL };
KAPI_DRIVER(um_driver);
