/*
 * shell.c - what win32k offers a shell program (explorer.exe), as on Windows:
 *
 *   shell hook windows   RegisterShellHookWindow: HSHELL_WINDOWCREATED /
 *                        DESTROYED / ACTIVATED / REDRAW posted with the
 *                        registered message "SHELLHOOK";
 *   taskman, shell wnd   SetTaskmanWindow (the taskbar) and SetShellWindow
 *                        (the desktop, kept at the bottom of the z-order).
 *                        While a taskman window exists the kernel's own
 *                        taskbar and Start menu (wm.c) are off; when it goes
 *                        (the shell ended or crashed) they come back;
 *   work area            SystemParametersInfo(SPI_SETWORKAREA), minus the
 *                        application desktop toolbars (SHAppBarMessage);
 *   hot keys             RegisterHotKey: WM_HOTKEY, with MOD_WIN; the Windows
 *                        key alone goes to the taskman window as
 *                        WM_SYSCOMMAND(SC_TASKLIST);
 *   layered windows      SetLayeredWindowAttributes (alpha, colour key) and
 *                        DwmSetWindowAttribute(DWMWA_WINDOW_CORNER_PREFERENCE)
 *                        for rounded popups with a shadow (wm.c composes);
 *   notification area    Shell_NotifyIcon: the icons live here (pixels,
 *                        tip, callback message); the shell lists them and
 *                        posts the callback messages itself.
 *
 * All of it under w32_lock. System call NR_Shell (shared/w32.h).
 */
#include "gui.h"
int se_priv_enabled(u32 luid) __attribute__((weak));     /* src/se.c: a privilege enabled in the caller's token */

#define MAXHOOK 8
static struct { HWND h; UINT msg; } hooks[MAXHOOK];
static HWND taskman, shellwnd;
static rect_t work;                 /* SPI_SETWORKAREA (valid while have_work) */
static int have_work;
#define MAXHOTKEY 64
static struct { HWND h; u32 tid; int id; UINT mods, vk; } hotkeys[MAXHOTKEY];
#define MAXTRAY 24
static tray_item *tray[MAXTRAY];
static u32 tray_gen;
#define MAXAPPBAR 8
static struct { HWND h; UINT cbmsg, edge; rect_t rc; int placed; } appbars[MAXAPPBAR];
u64 g_last_input_ms;

int shell_active(void) { return taskman && wnd_get(taskman) != NULL; }
wnd *shell_desktop_window(void) { return shellwnd ? wnd_get(shellwnd) : NULL; }
wnd *shell_taskman_window(void) { return taskman ? wnd_get(taskman) : NULL; }

void shell_notify(int code, HWND h)
{
    for (int i = 0; i < MAXHOOK; i++) {
        wnd *w = hooks[i].h ? wnd_get(hooks[i].h) : NULL;
        if (w) queue_post(w->tid, w->hwnd, hooks[i].msg, (WPARAM)code, (LPARAM)h, 0);
    }
}

/* wm.c: the keyboard layout is another one now: the window with the keyboard and the taskbar are told */
int  wm_secure_active(void);
void shell_layout_changed(u32 hkl)
{
    wnd *t = g_focus && wnd_get(g_focus->hwnd) ? g_focus : g_active;
    if (t) queue_post(t->tid, t->hwnd, 0x0051 /* WM_INPUTLANGCHANGE */, 0, (LPARAM)(LONG)hkl, 0);
    if (wm_secure_active()) wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));     /* the logon screens show it (win32/logon) */
    shell_notify(8 /* HSHELL_LANGUAGE */, (HWND)(LONG_PTR)(LONG)hkl);
}

/* ---- the work area ------------------------------------------------------- */
int shell_work_area(rect_t *r, int W, int H)
{
    if (!shell_active()) return 0;
    rect_t full = mkrect(0, 0, W, H);
    *r = have_work ? r_and(work, full) : full;
    if (r_empty(r)) *r = full;
    for (int i = 0; i < MAXAPPBAR; i++) {
        if (!appbars[i].h || !appbars[i].placed || !wnd_get(appbars[i].h)) continue;
        rect_t a = appbars[i].rc;
        switch (appbars[i].edge) {
        case 0: if (a.r > r->l && a.r < r->r) r->l = a.r; break;          /* ABE_LEFT */
        case 1: if (a.b > r->t && a.b < r->b) r->t = a.b; break;          /* ABE_TOP */
        case 2: if (a.l < r->r && a.l > r->l) r->r = a.l; break;          /* ABE_RIGHT */
        case 3: if (a.t < r->b && a.t > r->t) r->b = a.t; break;          /* ABE_BOTTOM */
        }
    }
    return 1;
}

/* the work area changed: maximised windows follow, everyone is told */
static void work_changed(void)
{
    rect_t wa;
    wm_work_area(&wa);
    for (wnd *w = g_ztop; w; w = w->znext) {
        if (w->maximized) wnd_set_pos(w, wa.l, wa.t, wa.r - wa.l, wa.b - wa.t, 1, 1);
        queue_post(w->tid, w->hwnd, WM_SETTINGCHANGE, 0x2F /* SPI_SETWORKAREA */, 0, 0);
    }
    wm_dirty(mkrect(0, 0, g_scr_w, g_scr_h));
}

/* ---- windows come and go -------------------------------------------------- */
static int shell_lists(wnd *w)
{
    if (w->parent || w->msgonly || w->destroying || w->owner_wnd) return 0;
    if (w->hwnd == taskman || w->hwnd == shellwnd) return 0;
    if (!(w->style & WS_VISIBLE) && !w->minimized) return 0;
    if ((w->exstyle & WS_EX_TOOLWINDOW) && !(w->exstyle & WS_EX_APPWINDOW)) return 0;
    return 1;
}

/* called whenever a top-level window's state changed (shown, hidden, title...) */
void shell_window_update(wnd *w, int redraw)
{
    if (!w || w->parent) return;
    int l = shell_lists(w);
    if (l && !w->shell_listed) { w->shell_listed = 1; shell_notify(HSHELL_WINDOWCREATED, w->hwnd); }
    else if (!l && w->shell_listed) { w->shell_listed = 0; shell_notify(HSHELL_WINDOWDESTROYED, w->hwnd); }
    else if (l && redraw) shell_notify(HSHELL_REDRAW, w->hwnd);
}

void shell_window_activated(wnd *w)
{
    shell_notify(HSHELL_WINDOWACTIVATED, w ? w->hwnd : NULL);
}

static void tray_changed(void) { tray_gen++; shell_notify(HSHELL_PORTALS_TRAY, (HWND)(ULONG_PTR)tray_gen); }

/* a window is being freed */
void shell_window_gone(wnd *w)
{
    HWND h = w->hwnd;
    if (w->shell_listed) { w->shell_listed = 0; shell_notify(HSHELL_WINDOWDESTROYED, h); }
    for (int i = 0; i < MAXHOOK; i++) if (hooks[i].h == h) hooks[i].h = NULL;
    for (int i = 0; i < MAXHOTKEY; i++) if (hotkeys[i].h == h) hotkeys[i].h = NULL, hotkeys[i].tid = 0;
    int t = 0;
    for (int i = 0; i < MAXTRAY; i++) if (tray[i] && tray[i]->hwnd == h) { kg_free(tray[i]); tray[i] = NULL; t = 1; }
    if (t) tray_changed();
    int ab = 0;
    for (int i = 0; i < MAXAPPBAR; i++) if (appbars[i].h == h) { appbars[i].h = NULL; ab = appbars[i].placed; }
    if (h == shellwnd) shellwnd = NULL;
    if (h == taskman) {                       /* the shell is gone: the built-in taskbar is back */
        taskman = NULL;
        have_work = 0;
        kg_log("[gui] the shell's taskbar is gone: built-in taskbar and Start menu are back\n");
        work_changed();
        wm_shell_changed();
    } else if (ab) work_changed();
}

void shell_thread_exit(u32 tid)
{
    for (int i = 0; i < MAXHOTKEY; i++) if (hotkeys[i].tid == tid) hotkeys[i].h = NULL, hotkeys[i].tid = 0;
}

/* ---- hot keys ---------------------------------------------------------------
 * Called by the input thread for a key press. Returns 1 if the key was a hot
 * key (it is not passed on). */
int shell_hotkey(UINT vk, UINT mods, int repeat)
{
    for (int i = 0; i < MAXHOTKEY; i++) {
        if (!hotkeys[i].tid || hotkeys[i].vk != vk || (hotkeys[i].mods & 0xF) != mods) continue;
        if (hotkeys[i].h && !wnd_get(hotkeys[i].h)) { hotkeys[i].tid = 0; continue; }
        if (repeat && (hotkeys[i].mods & MOD_NOREPEAT)) return 1;
        queue_post(hotkeys[i].tid, hotkeys[i].h, WM_HOTKEY, (WPARAM)(s64)hotkeys[i].id, (LPARAM)(mods | vk << 16), 0);
        return 1;
    }
    return 0;
}

/* the Windows key pressed and released alone */
int shell_win_key(void)
{
    wnd *t = shell_taskman_window();
    if (!t) return 0;
    queue_post(t->tid, t->hwnd, WM_SYSCOMMAND, SC_TASKLIST, 0, 0);
    return 1;
}

/* ---- the system call ------------------------------------------------------- */
static u64 shell_settings_call(int op, u64 a, u64 b);
static u64 k_Shell(int op, u64 a, u64 b, u64 c, u64 d)
{
    u64 r = 0;
    switch (op) {
    case SH_HOOK: {
        W32_LOCK();
        wnd *w = wnd_get((HWND)a);
        if (w) {
            int slot = -1;
            for (int i = 0; i < MAXHOOK; i++) {
                if (hooks[i].h == w->hwnd) { slot = i; break; }
                if (slot < 0 && (!hooks[i].h || !wnd_get(hooks[i].h))) slot = i;
            }
            if (!b) { for (int i = 0; i < MAXHOOK; i++) if (hooks[i].h == w->hwnd) hooks[i].h = NULL; r = 1; }
            else if (slot >= 0) { hooks[slot].h = w->hwnd; hooks[slot].msg = (UINT)c; r = 1; }
        }
        W32_UNLOCK();
        break;
    }
    case SH_TASKMAN:
        W32_LOCK();
        if (a) {
            wnd *w = wnd_get((HWND)b);
            HWND old = taskman;
            if (!b || w) {
                taskman = w ? w->hwnd : NULL;
                r = 1;
                if (w && w->shell_listed) { w->shell_listed = 0; shell_notify(HSHELL_WINDOWDESTROYED, w->hwnd); }
                if (!taskman) have_work = 0;
                if (old != taskman) {
                    kg_log(taskman ? "[gui] shell: taskman window %p (process %u): the built-in taskbar is off\n"
                                   : "[gui] shell: no taskman window: the built-in taskbar is back\n", taskman, w ? w->pid : 0);
                    work_changed();
                    wm_shell_changed();
                }
            }
        } else r = (u64)(shell_active() ? taskman : NULL);
        W32_UNLOCK();
        break;
    case SH_SHELLWND:
        W32_LOCK();
        if (a) {
            wnd *w = wnd_get((HWND)b);
            if (w && !w->parent && (!shellwnd || !wnd_get(shellwnd))) {
                shellwnd = w->hwnd;
                if (w->shell_listed) { w->shell_listed = 0; shell_notify(HSHELL_WINDOWDESTROYED, w->hwnd); }
                wm_shell_changed();
                r = 1;
            }
        } else r = (u64)(shellwnd && wnd_get(shellwnd) ? shellwnd : NULL);
        W32_UNLOCK();
        break;
    case SH_WORKAREA: {
        RECT rc;
        if (a) { if (!UOK(a, sizeof rc, 0)) return 0; memcpy(&rc, (void *)a, sizeof rc); }
        W32_LOCK();
        if (shell_active()) {
            rect_t n = a ? mkrect(rc.left, rc.top, rc.right, rc.bottom) : mkrect(0, 0, 0, 0);
            int had = have_work;
            have_work = a && !r_empty(&n);
            if (had != have_work || (have_work && memcmp(&n, &work, sizeof n))) { work = n; work_changed(); }
            r = 1;
        }
        W32_UNLOCK();
        break;
    }
    case SH_HOTKEY: {
        UINT mods = (UINT)c & 0xFFFF, vk = ((UINT)c >> 16) & 0xFF;
        u32 tid = current_tid();
        W32_LOCK();
        wnd *w = wnd_get((HWND)a);
        if (a && !w) { W32_UNLOCK(); break; }
        if (w) tid = w->tid;
        if (d) {
            int slot = -1, taken = 0;
            for (int i = 0; i < MAXHOTKEY; i++) {
                if (!hotkeys[i].tid) { if (slot < 0) slot = i; continue; }
                if (hotkeys[i].h && !wnd_get(hotkeys[i].h)) { hotkeys[i].tid = 0; if (slot < 0) slot = i; continue; }
                if (hotkeys[i].vk == vk && (hotkeys[i].mods & 0xF) == (mods & 0xF)) taken = 1;     /* ERROR_HOTKEY_ALREADY_REGISTERED */
            }
            if (!taken && slot >= 0) {
                hotkeys[slot].h = w ? w->hwnd : NULL; hotkeys[slot].tid = tid; hotkeys[slot].id = (int)b;
                hotkeys[slot].mods = mods; hotkeys[slot].vk = vk;
                r = 1;
            }
        } else {
            for (int i = 0; i < MAXHOTKEY; i++)
                if (hotkeys[i].tid == tid && hotkeys[i].h == (w ? w->hwnd : NULL) && hotkeys[i].id == (int)b) { hotkeys[i].tid = 0; hotkeys[i].h = NULL; r = 1; }
        }
        W32_UNLOCK();
        break;
    }
    case SH_LAYERED: {
        W32_LOCK();
        wnd *w = wnd_get((HWND)a);
        if (w && !w->parent) {
            if (b) {
                w->lw_key = (u32)c & 0xFFFFFF; w->lw_alpha = (u8)d; w->lw_flags = (u8)((d >> 8) & 3);
                wm_dirty_window(w);
                r = 1;
            } else r = (u64)w->lw_key | (u64)w->lw_alpha << 32 | (u64)(w->lw_flags & 3) << 40 | 1ull << 48;
        }
        W32_UNLOCK();
        break;
    }
    case SH_WNDICON: {
        u32 *px = kg_alloc(32 * 32 * 4);
        if (!px) return 0;
        const int set = b != 0, have = c != 0;
        if (have && !UOK(c, 32 * 32 * 4, !set)) { kg_free(px); return 0; }
        if (set && have) memcpy(px, (void *)c, 32 * 32 * 4);
        W32_LOCK();
        wnd *w = wnd_get((HWND)a);
        if (set && w && !w->parent && w->pid == current_pid()) {
            u32 *old = w->icon_px;
            w->icon_px = have ? px : NULL; px = have ? old : px; if (!have && old) kg_free(old);
            wm_window_changed(w); shell_window_update(w, 1); r = 1;
        } else if (!set && w && w->icon_px && have) { memcpy(px, w->icon_px, 32 * 32 * 4); r = 1; }
        W32_UNLOCK();
        if (!set && r) memcpy((void *)c, px, 32 * 32 * 4);
        kg_free(px);
        break;
    }
    case SH_DWM: {
        W32_LOCK();
        wnd *w = wnd_get((HWND)a);
        if (w && !w->parent) {
            if (b == 0xFFFF0001u) { w->glass = c != 0; wm_dirty_window(w); r = 1; }                    /* DwmEnableBlurBehindWindow */
            else if (b == DWMWA_WINDOW_CORNER_PREFERENCE) { wm_dirty_window(w); w->corner = (u8)c; wm_dirty_window(w); r = 1; }
            else if (b == DWMWA_BORDER_COLOR) { w->ring = (u32)c | 0x80000000u; wm_dirty_window(w); r = 1; }
        }
        W32_UNLOCK();
        break;
    }
    case SH_TRAY: {
        tray_item *it = kg_alloc(sizeof *it);
        if (!it) return 0;
        if (!UOK(b, sizeof *it, 0)) { kg_free(it); return 0; }
        memcpy(it, (void *)b, sizeof *it);
        it->tip[127] = 0;
        W32_LOCK();
        wnd *w = wnd_get(it->hwnd);
        int slot = -1, freeslot = -1;
        for (int i = 0; i < MAXTRAY; i++) {
            if (tray[i] && !wnd_get(tray[i]->hwnd)) { kg_free(tray[i]); tray[i] = NULL; }
            if (tray[i] && tray[i]->hwnd == it->hwnd && tray[i]->id == it->id) slot = i;
            if (!tray[i] && freeslot < 0) freeslot = i;
        }
        switch (a) {
        case 0:                                             /* NIM_ADD */
            if (w && slot < 0 && freeslot >= 0) { tray[freeslot] = it; it = NULL; r = 1; tray_changed(); }
            break;
        case 1:                                             /* NIM_MODIFY */
            if (slot >= 0) {
                tray_item *o = tray[slot];
                if (it->flags & 1) o->cbmsg = it->cbmsg;                                   /* NIF_MESSAGE */
                if ((it->flags & 2) && it->has_icon) { memcpy(o->icon, it->icon, sizeof o->icon); o->has_icon = 1; }   /* NIF_ICON */
                if (it->flags & 4) memcpy(o->tip, it->tip, sizeof o->tip);                 /* NIF_TIP */
                if (it->flags & 8) o->state = it->state;                                   /* NIF_STATE */
                o->flags |= it->flags;
                r = 1; tray_changed();
            }
            break;
        case 2:                                             /* NIM_DELETE */
            if (slot >= 0) { kg_free(tray[slot]); tray[slot] = NULL; r = 1; tray_changed(); }
            break;
        case 3: case 4: r = slot >= 0; break;               /* NIM_SETFOCUS, NIM_SETVERSION */
        }
        W32_UNLOCK();
        kg_free(it);
        break;
    }
    case SH_TRAY_ENUM: {
        tray_item *it = kg_alloc(sizeof *it);
        if (!it) return 0;
        W32_LOCK();
        int n = 0;
        for (int i = 0; i < MAXTRAY && !r; i++) {
            if (!tray[i] || !wnd_get(tray[i]->hwnd)) continue;
            if (n++ == (int)a) { memcpy(it, tray[i], sizeof *it); r = 1; }
        }
        W32_UNLOCK();
        if (r) { if (UOK(b, sizeof *it, 1)) memcpy((void *)b, it, sizeof *it); else r = 0; }
        kg_free(it);
        break;
    }
    case SH_APPBAR: {
        appbar_data ad;
        if (!UOK(b, sizeof ad, 1)) return 0;
        memcpy(&ad, (void *)b, sizeof ad);
        W32_LOCK();
        int slot = -1, freeslot = -1, changed = 0;
        for (int i = 0; i < MAXAPPBAR; i++) {
            if (appbars[i].h && !wnd_get(appbars[i].h)) appbars[i].h = NULL;
            if (appbars[i].h && appbars[i].h == ad.hwnd) slot = i;
            if (!appbars[i].h && freeslot < 0) freeslot = i;
        }
        int W = g_scr_w ? g_scr_w : 1024, H = g_scr_h ? g_scr_h : 768;
        switch (a) {
        case 0:                                             /* ABM_NEW */
            if (slot < 0 && freeslot >= 0 && wnd_get(ad.hwnd)) {
                appbars[freeslot].h = ad.hwnd; appbars[freeslot].cbmsg = ad.cbmsg; appbars[freeslot].placed = 0;
                r = 1;
            }
            break;
        case 1:                                             /* ABM_REMOVE */
            if (slot >= 0) { changed = appbars[slot].placed; appbars[slot].h = NULL; r = 1; }
            break;
        case 2: case 3: {                                   /* ABM_QUERYPOS, ABM_SETPOS */
            if (slot < 0) break;
            rect_t q = r_and(mkrect(ad.rc.left, ad.rc.top, ad.rc.right, ad.rc.bottom), mkrect(0, 0, W, H));
            wnd *t = shell_taskman_window();
            if (t && t->hwnd != ad.hwnd) {                  /* keep off the taskbar */
                rect_t tr = mkrect(t->x, t->y, t->x + t->w, t->y + t->h);
                int hh = q.b - q.t;
                if (tr.t > H / 2 && q.b > tr.t) { q.b = tr.t; if (ad.edge == 3) q.t = q.b - hh; }
                if (tr.t <= H / 2 && tr.b < H / 2 && q.t < tr.b) { q.t = tr.b; if (ad.edge == 1) q.b = q.t + hh; }
            }
            ad.rc.left = q.l; ad.rc.top = q.t; ad.rc.right = q.r; ad.rc.bottom = q.b;
            if (a == 3) { appbars[slot].rc = q; appbars[slot].edge = ad.edge; appbars[slot].placed = 1; changed = 1; }
            r = 1;
            break;
        }
        case 4: r = 2; break;                               /* ABM_GETSTATE: ABS_ALWAYSONTOP */
        case 5: {                                           /* ABM_GETTASKBARPOS */
            wnd *t = shell_taskman_window();
            rect_t tr = t ? mkrect(t->x, t->y, t->x + t->w, t->y + t->h) : mkrect(0, H - TASKBAR_H, W, H);
            ad.rc.left = tr.l; ad.rc.top = tr.t; ad.rc.right = tr.r; ad.rc.bottom = tr.b;
            ad.edge = 3;
            r = 1;
            break;
        }
        case 6: case 9: case 10: r = 1; break;              /* ABM_ACTIVATE, ABM_WINDOWPOSCHANGED, ABM_SETSTATE */
        }
        if (changed) work_changed();
        W32_UNLOCK();
        memcpy((void *)b, &ad, sizeof ad);
        break;
    }
    case SH_POWER:
        if ((a == 1 || a == 2) && se_priv_enabled && !se_priv_enabled(19)) {   /* SeShutdownPrivilege, enabled (src/se.c) */
            kg_log("[security] %s refused for process %u: SeShutdownPrivilege is not enabled\n", a == 1 ? "shutdown" : "restart", current_pid());
            break;
        }
        if (a >= 1 && a <= 3) { kg_log("[gui] shell: %s requested by process %u\n", a == 1 ? "shut down" : a == 2 ? "restart" : "back to the console", current_pid()); wm_request_power((int)a); r = 1; }
        break;
    case SH_INFO:
        if (a == SHI_BUILTIN) { W32_LOCK(); r = !shell_active(); W32_UNLOCK(); }
        else if (a == SHI_LASTINPUT) r = g_last_input_ms;
        else if (a == SHI_TRAYGEN) r = tray_gen;
        break;
    case SH_TIMEZONE: case SH_LID: r = shell_settings_call(op, a, b); break;
    case SH_THEME:
        W32_LOCK();
        if (a) wm_set_theme((u32)b & 0xFFFFFF, (int)((b >> 24) & 1));
        r = g_theme_accent | (u64)(g_theme_dark ? 1 : 0) << 24;
        W32_UNLOCK();
        break;
    case SH_SWITCH: {
        W32_LOCK();
        wnd *w = wnd_get((HWND)a);
        if (w && !w->parent) {
            if (w->minimized) wnd_show(w, SW_RESTORE);
            wnd_activate(w, WA_ACTIVE);
            r = 1;
        }
        W32_UNLOCK();
        break;
    }
    }
    return r;
}

/* ---- settings ------------------------------------ */
int  cm_kget(const char *path, const char *value, u32 *type, void *buf, u32 *size);
int  cm_kset(const char *path, const char *value, u32 type, const void *data, u32 size);
void power_set_lid_action(int action) __attribute__((weak));     /* drivers/acpi/power.c */
static int lid_action = 1;

/* (the time zone: win32/nls/kernel/time_sys.c loads it at boot) */
void shell_load_settings(void) { }

static u64 shell_settings_call(int op, u64 a, u64 b)
{
    (void)b;
    if (op == SH_LID) {
        if (a <= 1) { lid_action = (int)a; if (power_set_lid_action) power_set_lid_action(lid_action); kg_log("[gui] lid close: %s\n", a ? "turn the display off" : "do nothing"); }
        return (u64)lid_action;
    }
    return 0;
}

void shell_syscalls_register(void)
{
    ksyscall_register(NR_Shell, (ksyscall_fn)(void *)k_Shell);
}
