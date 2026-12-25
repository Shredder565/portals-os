/*
 * uipi.c - User Interface Privilege Isolation: windows of a process with a
 * higher integrity level (an elevated program, a service) are protected from
 * processes with a lower one (the filtered administrator token and standard
 * users run at Medium, elevated programs at High, services at System).
 *
 * A lower-integrity process cannot
 *   - post or send a higher window any message at or above WM_USER, nor the
 *     messages below it that make a window do something or give something
 *     away (WM_SETTEXT, WM_GETTEXT, WM_CLOSE, WM_COMMAND, WM_SYSCOMMAND,
 *     keyboard and mouse messages, WM_COPYDATA, WM_TIMER, WM_DROPFILES,
 *     WM_PASTE ...): PostMessage / SendMessage / PostThreadMessage fail with
 *     ERROR_ACCESS_DENIED. Only a short list of harmless notifications passes
 *     (safe() below);
 *   - read its text (GetWindowText gives nothing), change it (SetWindowText,
 *     SetWindowLong, SetProp, SetWindowPos, ShowWindow, DestroyWindow);
 *   - insert input while it is in the foreground (SendInput returns 0);
 *   - hook its threads (SetWindowsHookEx: ERROR_ACCESS_DENIED).
 * The higher process may open a door: ChangeWindowMessageFilterEx(hwnd, msg,
 * MSGFLT_ALLOW) for one window, ChangeWindowMessageFilter(msg, MSGFLT_ADD)
 * for all of its windows.
 *
 * The clipboard stays shared between levels (as on Windows) but not between
 * logon sessions (clipbrd.c cb_denied); what a process below Medium writes is
 * tagged: UI_CLIP_IL gives the writer's level (PortalsGetClipboardIntegrity
 * in user32) and the kernel log notes it.
 *
 * The secure desktop (winlogon's screens, the consent prompt) is closed to
 * every program whatever its level: uipi_secure_blocks refuses SendInput,
 * the screen DC (gdi.c) and the clipboard while one is up, and input a
 * program inserted earlier (KMOD_INJECTED) never reaches it (wm.c).
 *
 * The checks are in win32k.c (uipi_allows at each entry point); kernel threads
 * (the window manager itself) are not restricted. w32_lock is held.
 */
#include "gui.h"

u32 se_current_il(void) __attribute__((weak));     /* src/se.c: integrity RID of the calling thread's token */
u32 se_pid_il(u32 pid) __attribute__((weak));
u32 current_pid(void);
u32 user_queue_pid(u32 tid, int index);              /* win32k.c */

#define UIPI_CHANGE 0xFFFFFFFFu
#define MAXFILT 128
static struct { HWND h; u32 pid; UINT msg; } filt[MAXFILT];     /* h NULL: every window of process pid */
static u64 n_blocked;
static u32 clip_il = 0x2000;

/* the messages a lower level may always send: notifications that neither change the window nor read from it */
static int safe(UINT m)
{
    switch (m) {
    case 0x0000: /* WM_NULL */ case 0x0003: /* WM_MOVE */ case 0x0005: /* WM_SIZE */ case 0x000E: /* WM_GETTEXTLENGTH */
    case 0x0015: /* WM_SYSCOLORCHANGE */ case 0x001A: /* WM_SETTINGCHANGE */ case 0x001D: /* WM_FONTCHANGE */
    case 0x001E: /* WM_TIMECHANGE */ case 0x0033: /* WM_GETHOTKEY */ case 0x007E: /* WM_DISPLAYCHANGE */
    case 0x007F: /* WM_GETICON */ case 0x0218: /* WM_POWERBROADCAST */ case 0x0219: /* WM_DEVICECHANGE */
    case 0x0305: /* WM_RENDERFORMAT */ case 0x0308: /* WM_DRAWCLIPBOARD */ case 0x030D: /* WM_CHANGECBCHAIN */
    case 0x031A: /* WM_THEMECHANGED */ case 0x031D: /* WM_CLIPBOARDUPDATE */
        return 1;
    }
    return 0;
}
static int filtered_in(HWND h, u32 pid, UINT msg)
{
    for (int i = 0; i < MAXFILT; i++)
        if (filt[i].pid == pid && filt[i].msg == msg && (!filt[i].h || filt[i].h == h)) return 1;
    return 0;
}
static int lower_than(u32 pid, u32 *mine, u32 *theirs)
{
    u32 me = current_pid();
    if (!se_current_il || !se_pid_il || !me || me == pid) return 0;       /* the kernel; our own windows */
    *mine = se_current_il(); *theirs = se_pid_il(pid);
    return *mine < *theirs;
}
int uipi_allows_pid(u32 pid, UINT msg)
{
    u32 a, b;
    if (!lower_than(pid, &a, &b)) return 1;
    if (msg != UIPI_CHANGE && (safe(msg) || filtered_in(NULL, pid, msg))) return 1;
    if (n_blocked++ < 40)
        kg_log("[gui] UIPI: process %u (integrity 0x%x) -> process %u (0x%x): message 0x%x blocked\n", current_pid(), a, pid, b, msg);
    return 0;
}
int uipi_allows(wnd *w, UINT msg)
{
    u32 a, b;
    if (!w || !lower_than(w->pid, &a, &b)) return 1;
    if (msg != UIPI_CHANGE && (safe(msg) || filtered_in(w->hwnd, w->pid, msg))) return 1;
    if (n_blocked++ < 40) {
        if (msg == UIPI_CHANGE) kg_log("[gui] UIPI: process %u (integrity 0x%x) may not change a window of process %u (0x%x)\n", current_pid(), a, w->pid, b);
        else kg_log("[gui] UIPI: process %u (integrity 0x%x) -> window of process %u (0x%x): message 0x%x blocked\n", current_pid(), a, w->pid, b, msg);
    }
    return 0;
}
void uipi_window_gone(HWND h)
{
    for (int i = 0; i < MAXFILT; i++) if (filt[i].h == h && h) { filt[i].h = NULL; filt[i].pid = 0; filt[i].msg = 0; }
}
void uipi_clip_written(void)                          /* clipbrd.c: SetClipboardData by the calling process */
{
    u32 il = se_current_il ? se_current_il() : 0x2000;
    if (il < 0x2000 && il != clip_il) kg_log("[gui] clipboard: written by process %u at integrity 0x%x (below Medium): tagged\n", current_pid(), il);
    clip_il = il;
}

static void filter_set(HWND h, u32 pid, UINT msg, int on)
{
    int slot = -1;
    for (int i = 0; i < MAXFILT; i++) {
        if (filt[i].pid == pid && filt[i].h == h && filt[i].msg == msg) { if (!on) { filt[i].pid = 0; filt[i].h = NULL; filt[i].msg = 0; } return; }
        if (!filt[i].pid && slot < 0) slot = i;
    }
    if (on && slot >= 0) { filt[slot].h = h; filt[slot].pid = pid; filt[slot].msg = msg; }
}

/* SendInput: the Windows INPUT structure (x64: 40 bytes) */
typedef struct { u32 type, pad; union { struct { s32 dx, dy; u32 data, flags, time; u64 extra; } mi; struct { u16 vk, scan; u32 flags, time; u64 extra; } ki; }; } INPUT_;
int wm_secure_any(void);                              /* wm.c: a logon / lock / Ctrl+Alt+Del screen or the consent prompt is up */
void evlog_write(const char *source, u32 type, u32 id, const char *text) __attribute__((weak));
/* A program asks for something the secure desktop keeps to itself (what: "insert input", "read the screen",
 * "use the clipboard"): 1 = refused. Kernel threads (winlogon, the window manager) are not programs. */
int uipi_secure_blocks(const char *what)
{
    static u32 count[3];
    if (!current_pid() || !wm_secure_any()) return 0;
    u32 logged = ++count[what[0] == 'i' ? 0 : what[0] == 'r' ? 1 : 2];       /* a few lines per kind */
    if (logged <= 4) {
        char m[160];
        fmt_snprintf(m, sizeof m, "process %u may not %s while the secure desktop is up", current_pid(), what);
        kg_log("[gui] secure desktop: %s\n", m);
        if (evlog_write && logged == 1) evlog_write("Security", 16, 4656, m);
    }
    return 1;
}
u32 kbd_vk_of_sc(u32 sc);                               /* win32/nls/kernel/kbd.c */
static u64 send_input(const INPUT_ *uin, u32 n, u32 cb)
{
    if (cb != sizeof(INPUT_) || !n || n > 64 || !UOK(uin, (size_t)n * cb, 0)) return 0;
    INPUT_ in[64];
    if (uipi_secure_blocks("insert input")) return 0;
    memcpy(in, uin, (size_t)n * cb);
    W32_LOCK();
    wnd *t = g_focus ? g_focus : g_active;
    int ok = !t || uipi_allows(t, 0x0100 /* WM_KEYDOWN */);
    u8 buttons = (u8)g_mouse_buttons;
    W32_UNLOCK();
    if (!ok) return 0;                                 /* the foreground window belongs to a higher integrity level */
    for (u32 i = 0; i < n; i++) {
        input_event_t e;
        memset(&e, 0, sizeof e);
        e.time_ms = kg_ms();
        if (in[i].type == 1) {                         /* INPUT_KEYBOARD */
            e.type = INPUT_KEY;
            e.vk = in[i].ki.vk; e.scancode = in[i].ki.scan;
            e.pressed = !(in[i].ki.flags & 2);         /* KEYEVENTF_KEYUP */
            if (in[i].ki.flags & 4) { e.vk = 0xE7; e.ch = in[i].ki.scan; e.scancode = 0; }        /* KEYEVENTF_UNICODE: VK_PACKET */
            else if (in[i].ki.flags & 8) { if (in[i].ki.flags & 1) e.scancode |= 0xE000; e.vk = (u16)kbd_vk_of_sc(e.scancode); }       /* KEYEVENTF_SCANCODE */
        } else if (in[i].type == 0) {                  /* INPUT_MOUSE */
            u32 f = in[i].mi.flags;
            e.type = INPUT_MOUSE;
            if (f & 1) { e.dx = in[i].mi.dx; e.dy = in[i].mi.dy; if (f & 0x8000) e.pressed |= INPUT_MOUSE_ABSOLUTE; }
            if (f & 0x02) buttons |= 1;
            if (f & 0x04) buttons &= (u8)~1;
            if (f & 0x08) buttons |= 2;
            if (f & 0x10) buttons &= (u8)~2;
            if (f & 0x20) buttons |= 4;
            if (f & 0x40) buttons &= (u8)~4;
            if (f & 0x800) e.dz = (s32)in[i].mi.data / 120;
            e.buttons = buttons;
        } else continue;
        e.mods |= KMOD_INJECTED;
        input_push(&e);
    }
    return n;
}

static u64 k_Uipi(int op, u64 a, u64 b, u64 c, u64 d)
{
    (void)d;
    u64 r = 0;
    if (op == UI_SENDINPUT) return send_input((const INPUT_ *)a, (u32)b, (u32)c);
    W32_LOCK();
    switch (op) {
    case UI_FILTER: {
        wnd *w = wnd_get((HWND)a);
        if (!w || w->pid != current_pid()) break;      /* only the window's own process opens its door */
        if (c == 0) { for (int i = 0; i < MAXFILT; i++) if (filt[i].h == w->hwnd) { filt[i].h = NULL; filt[i].pid = 0; filt[i].msg = 0; } }
        else filter_set(w->hwnd, w->pid, (UINT)b, c == 1);
        r = 1;
        break;
    }
    case UI_PROC_FILTER: filter_set(NULL, current_pid(), (UINT)a, b == 1); r = 1; break;
    case UI_HOOK: {
        u32 x, y, pid;
        r = 1;
        if (a) { pid = user_queue_pid((u32)a, 0); if (pid && lower_than(pid, &x, &y)) r = 0; }
        else for (int i = 0; r && (pid = user_queue_pid(0, i)) != 0; i++) if (lower_than(pid, &x, &y)) r = 0;
        if (!r && n_blocked++ < 40) kg_log("[gui] UIPI: process %u may not hook %s\n", current_pid(), a ? "a thread of a higher integrity level" : "every thread: one runs at a higher integrity level");
        break;
    }
    case UI_WINDOW_IL: { wnd *w = wnd_get((HWND)a); r = w && se_pid_il ? se_pid_il(w->pid) : 0; break; }
    case UI_CLIP_IL: r = clip_il; break;
    }
    W32_UNLOCK();
    return r;
}

static int uipi_init(void)
{
    ksyscall_register(NR_Uipi, (ksyscall_fn)(void *)k_Uipi);
    return 0;
}
static driver_t uipi_driver = { "uipi", uipi_init, NULL };
KAPI_DRIVER(uipi_driver);
