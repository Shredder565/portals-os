/*
 * logon.c - winlogon: who is signed in on the desktop.
 *
 * Like the consent prompt of User Account Control, the logon screens are the
 * kernel's own and are drawn on the secure desktop (win32/gui/kernel/wm.c
 * wm_secure_enter): while one is up it is the only thing composed and it
 * gets every key and mouse event, so no program can draw a fake password box
 * over it, read what is typed, or answer for the user. Passwords are checked
 * by the security reference monitor (src/se.c) against HKLM\SAM and never
 * leave the kernel.
 *
 *   first boot   no accounts: "Create your account" (name, password twice);
 *                the first account is the machine's administrator.
 *   lock screen  the wallpaper, the time and the date; a key or a click
 *                brings the sign-in screen.
 *   sign-in      the wallpaper blurred and dimmed, the user's picture and
 *                name, the password box (with "show" and the Caps Lock
 *                hint), the other accounts bottom left, the power button
 *                bottom right, and beside it the keyboard layout the password
 *                is typed with (a click or Win+Space: the next one; on the
 *                first start all layouts can be chosen). A wrong password makes the next attempt wait
 *                (1, 2, 4 ... 30 s, se.c pw_verify): the screen counts down
 *                and takes nothing before. LogonUser is
 *                se_session_logon: the user's profile is loaded (hive
 *                C:\Users\<name>\NTUSER.DAT as HKEY_CURRENT_USER, folders,
 *                environment) and the shell named in Winlogon\Shell starts
 *                with the user's token (wm.c; the built-in desktop otherwise).
 *   Win+L        locks: the session stays, the lock screen asks for the
 *                signed-in user's password. LockWorkStation does the same.
 *   Ctrl+Alt+Del the secure attention screen: Lock, Switch user, Sign out,
 *                Change a password, Task Manager.
 *   sign out     every program of the session ends, the lock screen returns.
 *   switch user  ONE interactive session at a time: signing in as someone
 *                else from the lock screen signs the current user out first
 *                (the screen says so).
 *   auto-logon   Winlogon AutoAdminLogon = "1" + DefaultUserName (the
 *                built-in first account "User" is set up like that), or a
 *                machine whose only account has no password: no screen.
 *
 * The screens are a small state machine: the window manager's input thread
 * calls lg_input (it only edits fields and records what was asked), the
 * "winlogon" kernel thread does the work (password hashing, the hive, ending
 * programs) and wm's compose thread calls lg_compose. All three hold w32_lock
 * while they touch the state. Every screen writes one line to the kernel log
 * with where its controls are (tests/logon/logon-test.py clicks there).
 */
#include "../../gui/kernel/gui.h"

/* ---- the rest of the kernel ---------------------------------------------------------- */
typedef struct { void (*compose)(surf_t *s, rect_t d); void (*input)(const input_event_t *e); } wm_secure_t;
int  wm_secure_enter(const wm_secure_t *s);
void wm_secure_leave(void);
int  wm_secure_active(void);
int  wm_secure_mouse(const input_event_t *e, int *x, int *y);
const u32 *wm_wallpaper(void);
void wm_start_shell(void);
void wm_kick(void);
int  se_account_count(void);
int  se_account_enum(u32 index, char *name, u32 max, u32 *flags, int *has_pw);
u32  se_account_create(const char *name, const char *pw, int admin);
int  se_autologon(char *name, u32 max);
u32  se_session_logon(const char *name, const char *pw, int check_pw);
u32  se_check_credentials(const char *name, const char *pw);
int  se_session_logoff(void);
int  se_session_user(char *name, u32 max, int *locked);
void se_session_lock(int locked);
u32  se_session_verify(const char *pw);
u32  se_session_change_pw(const char *oldpw, const char *newpw);
u32  se_session_start(const char *cmdline);
const char *kbd_name(int *count);            /* win32/nls/kernel/kbd.c: the keyboard layout in use, how many are installed */
void kbd_next(void);
void kbd_browse(int by);                     /* the first start: the next or previous one of all */
int  kbd_append(char *t, size_t max, const input_event_t *e);
u32  se_logon_delay_ms(const char *name);      /* a wrong password makes the next attempt wait (1, 2, 4 ... 30 s) */

#ifndef VK_RETURN
#define VK_RETURN 0x0D
#endif
#ifndef VK_ESCAPE
#define VK_ESCAPE 0x1B
#endif
#ifndef VK_TAB
#define VK_TAB 0x09
#endif
#ifndef VK_BACK
#define VK_BACK 0x08
#endif
#define VK_DELETE_ 0x2E

/* colours: the fall theme (dark browns, pumpkin accent, warm white) */
#define C_TEXT   0xFFF6EA
#define C_DIM    0xD9C4AE
#define C_FIELD  0x2A1C13
#define C_FIELDB 0x7A6250
#define C_CARD   0x2B1E15
#define C_ERR    0xFFB38A
#define C_HOT    0x4A3426

enum { S_OFF, S_LOCK, S_SIGNIN, S_OOBE, S_SAS, S_CHPW, S_BUSY };
enum { B_SUBMIT = 1, B_REVEAL, B_POWER, B_SHUTDOWN, B_RESTART, B_LOCK, B_SWITCH, B_SIGNOUT, B_CHPW, B_TASKMGR, B_CANCEL, B_KBD, B_KBD_PREV, B_KBD_NEXT, B_TILE };
enum { A_NONE, A_SIGNIN, A_CREATE, A_LOCK, A_SAS, A_SIGNOUT, A_CHPW, A_TASKMGR, A_POWER, A_REQ_LOCK, A_REQ_SIGNOUT };
#define MAXACCT 8
#define MAXBTN 20
typedef struct { rect_t r; char text[64]; int secret; const char *label; } field_t;
typedef struct { rect_t r; int id; const char *label; } btn_t;

static struct {
    int state, W, H, entered;
    u32 *blur;                               /* the wallpaper blurred and dimmed, W*H */
    struct { char name[64]; u32 flags; int has_pw; } acct[MAXACCT];
    int nacct, sel;                          /* sel: the account the sign-in screen is for */
    int session, locked;                     /* someone is signed in / and the workstation is locked */
    char sess_user[64];
    field_t fld[3]; int nfld, focus, reveal;
    btn_t b[MAXBTN]; int nb, hot;
    rect_t pmenu; int power_menu;
    char error[140], busy[80], note[140];
    int caret;
    /* what the user asked for (input thread -> winlogon thread) */
    volatile int action; int a_arg;
    char a_text[3][64];
    kevent_t ev, done;
    int waiter, thread, done_ok;
    int ctrl, alt, win;                      /* for Ctrl+Alt+Del and Win+L */
    int last_minute;
    int caps;                                /* Caps Lock is on (from the keyboard's events) */
    u64 retry_at; int retry_shown;           /* after a wrong password: when the next attempt may start (kg_ms) */
} L;

static gfont f_clock, f_date, f_name, f_title, f_ui, f_small, f_big;
static void fonts(void)
{
    static int made;
    int H = L.H ? L.H : 768;
    if (made == H) return;
    made = H;
    memset(&f_clock, 0, sizeof f_clock); f_clock.height = -(H / 6); f_clock.weight = 600; f_clock.scale = 4;
    memset(&f_date, 0, sizeof f_date); f_date.height = -(H / 26); f_date.weight = 400; f_date.scale = 2;
    memset(&f_name, 0, sizeof f_name); f_name.height = -30; f_name.weight = 600; f_name.scale = 2;
    memset(&f_title, 0, sizeof f_title); f_title.height = -24; f_title.weight = 600; f_title.scale = 2;
    memset(&f_big, 0, sizeof f_big); f_big.height = -64; f_big.weight = 600; f_big.scale = 4;
    memset(&f_ui, 0, sizeof f_ui); f_ui.height = -16; f_ui.weight = 400; f_ui.scale = 1;
    memset(&f_small, 0, sizeof f_small); f_small.height = -13; f_small.weight = 400; f_small.scale = 1;
}

/* ---- the background: the wallpaper, blurred (three box blurs on a 1/8 copy) and dimmed ----- */
static void make_blur(void)
{
    int W = L.W, H = L.H, w = W / 8, h = H / 8;
    const u32 *wall = wm_wallpaper();
    if (!L.blur) L.blur = kg_alloc((size_t)W * H * 4);
    u32 *a = kg_alloc((size_t)w * h * 4), *b = kg_alloc((size_t)w * h * 4);
    if (!L.blur || !a || !b || !wall) { kg_free(a); kg_free(b); if (L.blur) for (int i = 0; i < W * H; i++) L.blur[i] = 0x23170F; return; }
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {             /* average of each 8x8 block */
        u32 r = 0, g = 0, bl = 0;
        for (int j = 0; j < 8; j += 2) for (int i = 0; i < 8; i += 2) { u32 p = wall[(long long)(y * 8 + j) * W + x * 8 + i]; r += p >> 16 & 255; g += p >> 8 & 255; bl += p & 255; }
        a[y * w + x] = (r / 16) << 16 | (g / 16) << 8 | (bl / 16);
    }
    for (int pass = 0; pass < 3; pass++) {
        int R = 4;
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {         /* horizontal, then vertical */
            u32 r = 0, g = 0, bl = 0, n = 0;
            for (int i = -R; i <= R; i++) { int xx = x + i; if (xx < 0 || xx >= w) continue; u32 p = a[y * w + xx]; r += p >> 16 & 255; g += p >> 8 & 255; bl += p & 255; n++; }
            b[y * w + x] = (r / n) << 16 | (g / n) << 8 | (bl / n);
        }
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            u32 r = 0, g = 0, bl = 0, n = 0;
            for (int i = -R; i <= R; i++) { int yy = y + i; if (yy < 0 || yy >= h) continue; u32 p = b[yy * w + x]; r += p >> 16 & 255; g += p >> 8 & 255; bl += p & 255; n++; }
            a[y * w + x] = (r / n) << 16 | (g / n) << 8 | (bl / n);
        }
    }
    for (int y = 0; y < H; y++) {                                           /* back up, bilinear, 62% brightness */
        int fy = (y * 2 - 7) * 32 / 2; if (fy < 0) fy = 0;                  /* 8.8 fixed point in the small image */
        int y0 = fy >> 8, wy = fy & 255, y1 = y0 + 1;
        if (y0 >= h) y0 = h - 1;
        if (y1 >= h) y1 = h - 1;
        for (int x = 0; x < W; x++) {
            int fx = (x * 2 - 7) * 32 / 2; if (fx < 0) fx = 0;
            int x0 = fx >> 8, wx = fx & 255, x1 = x0 + 1;
            if (x0 >= w) x0 = w - 1;
            if (x1 >= w) x1 = w - 1;
            u32 p = g_blend(g_blend(a[y0 * w + x0], a[y0 * w + x1], wx), g_blend(a[y1 * w + x0], a[y1 * w + x1], wx), wy);
            L.blur[(long long)y * W + x] = g_blend(p, 0x120B06, 100);
        }
    }
    kg_free(a); kg_free(b);
}

/* ---- time ------------------------------------------------------------------------------- */
static void now(int *Y, int *M, int *D, int *h, int *m, int *wd)
{
    u64 secs = kg_filetime() / 10000000ull;
    s64 days = (s64)(secs / 86400) - 134774;
    u32 rem = (u32)(secs % 86400);
    *h = (int)(rem / 3600); *m = (int)(rem % 3600 / 60);
    *wd = (int)(((days % 7) + 11) % 7);                                     /* 1970-01-01 was a Thursday; 0 = Sunday */
    s64 z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    u32 doe = (u32)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *D = (int)(doy - (153 * mp + 2) / 5 + 1);
    *M = (int)(mp < 10 ? mp + 3 : mp - 9);
    *Y = (int)((s64)yoe + era * 400 + (*M <= 2));
}

/* ---- drawing ---------------------------------------------------------------------------- */
static void text_c(surf_t *s, rect_t d, int cx, int y, const char *t, const gfont *f, u32 c)
{
    g_text_a(s, d, cx - g_text_w_a(f, t) / 2, y, t, f, c);
}
static void text_shadow_c(surf_t *s, rect_t d, int cx, int y, const char *t, const gfont *f, u32 c)
{
    int x = cx - g_text_w_a(f, t) / 2;
    g_text_a(s, d, x + 2, y + 3, t, f, 0x1A0F08);
    g_text_a(s, d, x, y, t, f, c);
}
static void avatar(surf_t *s, rect_t d, int cx, int cy, int rad, const char *name, int big)
{
    char ini[2] = { name && name[0] ? name[0] : '?', 0 };
    if (ini[0] >= 'a' && ini[0] <= 'z') ini[0] -= 32;
    g_circle_aa(s, d, (float)cx, (float)cy, (float)rad + 3, 0xFFE3C4);
    g_circle_aa(s, d, (float)cx, (float)cy, (float)rad, TH_ACCENT);
    g_circle_aa(s, d, (float)cx - rad * 0.25f, (float)cy - rad * 0.3f, rad * 0.62f, 0xEE8A35);   /* a soft highlight */
    g_circle_aa(s, d, (float)cx, (float)cy, (float)rad * 0.86f, TH_ACCENT);
    const gfont *f = big ? &f_big : &f_ui;
    g_text_a(s, d, cx - g_text_w_a(f, ini) / 2, cy - g_font_h(f) / 2, ini, f, 0xFFFFFF);
}
static void draw_field(surf_t *s, rect_t d, int i)
{
    field_t *f = &L.fld[i];
    int foc = L.focus == i;
    g_fill_round(s, d, f->r, 6, C_FIELD);
    g_frame_round(s, d, f->r, 6, foc ? 0xC9B29C : C_FIELDB);
    if (foc) g_fill(s, d, mkrect(f->r.l + 5, f->r.b - 2, f->r.r - 5, f->r.b), TH_ACCENT);    /* the accent line of the focused box */
    char t[72];
    size_t n = 0;                                                          /* characters */
    for (const char *q = f->text; *q; q++) n += (*q & 0xC0) != 0x80;
    if (!n) { if (!foc || !L.caret) g_text_a(s, d, f->r.l + 12, f->r.t + (f->r.b - f->r.t - g_font_h(&f_ui)) / 2, f->label, &f_ui, 0x9C8674); }
    if (f->secret && !L.reveal) { if (n > 40) n = 40; memset(t, '*', n); t[n] = 0; }
    else fmt_snprintf(t, sizeof t, "%s", f->text);
    int ty = f->r.t + (f->r.b - f->r.t - g_font_h(&f_ui)) / 2;
    rect_t clip = r_and(d, mkrect(f->r.l + 8, f->r.t, f->r.r - (f->secret ? 40 : 8), f->r.b));
    if (n) {
        if (f->secret && !L.reveal) for (size_t k = 0; k < n; k++) g_circle_aa(s, clip, (float)(f->r.l + 17 + 13 * (int)k), (float)(f->r.t + f->r.b) / 2, 4.0f, C_TEXT);
        else g_text_a(s, clip, f->r.l + 12, ty, t, &f_ui, C_TEXT);
    }
    if (foc && L.caret) {
        int cx = f->r.l + 12 + ((f->secret && !L.reveal) ? 13 * (int)n : g_text_w_a(&f_ui, t));
        g_fill(s, clip, mkrect(cx, f->r.t + 8, cx + 1, f->r.b - 8), C_TEXT);
    }
}
static btn_t *btn(int id) { for (int i = 0; i < L.nb; i++) if (L.b[i].id == id) return &L.b[i]; return NULL; }
static void draw_power(surf_t *s, rect_t d)
{
    btn_t *b = btn(B_POWER);
    if (!b) return;
    float cx = (b->r.l + b->r.r) / 2.0f, cy = (b->r.t + b->r.b) / 2.0f;
    int hot = L.hot == B_POWER || L.power_menu;
    g_circle_aa(s, d, cx, cy, 22, hot ? C_HOT : 0x2A1C13);
    g_circle_aa(s, d, cx, cy + 1, 10, C_TEXT);
    g_circle_aa(s, d, cx, cy + 1, 8, hot ? C_HOT : 0x2A1C13);
    g_fill(s, d, mkrect((int)cx - 4, (int)cy - 12, (int)cx + 4, (int)cy - 2), hot ? C_HOT : 0x2A1C13);
    g_fill_round(s, d, mkrect((int)cx - 1, (int)cy - 12, (int)cx + 1, (int)cy + 1), 1, C_TEXT);
    if (L.power_menu) {
        g_fill_round(s, d, L.pmenu, 8, C_CARD);
        g_frame_round(s, d, L.pmenu, 8, 0x5A4536);
        for (int id = B_SHUTDOWN; id <= B_RESTART; id++) {
            btn_t *m = btn(id);
            if (!m) continue;
            if (L.hot == id) g_fill_round(s, d, mkrect(m->r.l + 4, m->r.t + 2, m->r.r - 4, m->r.b - 2), 5, C_HOT);
            g_text_a(s, d, m->r.l + 16, m->r.t + (m->r.b - m->r.t - g_font_h(&f_ui)) / 2, m->label, &f_ui, C_TEXT);
        }
    }
}
/* the layout the password is typed with: next to the power button; on the first start all of them, with arrows */
static void draw_kbd(surf_t *s, rect_t d)
{
    btn_t *b = btn(B_KBD), *a[2] = { btn(B_KBD_PREV), btn(B_KBD_NEXT) };
    if (!b) return;
    const char *t = kbd_name(NULL);
    int y = (b->r.t + b->r.b) / 2, w = g_text_w_a(&f_ui, t), x = a[0] ? (b->r.l + b->r.r - w - 34) / 2 : b->r.r - w - 14;
    if (a[0] || L.hot == B_KBD) g_fill_round(s, d, a[0] ? b->r : mkrect(x - 46, b->r.t, b->r.r, b->r.b), 6, L.hot == B_KBD ? C_HOT : 0x2A1C13);
    g_frame_round(s, d, mkrect(x - 34, y - 8, x - 8, y + 8), 2, C_TEXT);       /* a keyboard */
    for (int r = 0; r < 2; r++) for (int i = 0; i < 5; i++) g_fill(s, d, mkrect(x - 31 + i * 4 + r, y - 5 + r * 4, x - 29 + i * 4 + r, y - 3 + r * 4), C_TEXT);
    g_fill(s, d, mkrect(x - 27, y + 3, x - 15, y + 5), C_TEXT);
    g_text_a(s, d, x, y - g_font_h(&f_ui) / 2, t, &f_ui, C_TEXT);
    for (int i = 0; i < 2; i++) if (a[i]) {
        float cx = (a[i]->r.l + a[i]->r.r) / 2.0f, k = i ? 4 : -4;
        g_fill_round(s, d, a[i]->r, 6, L.hot == a[i]->id ? C_HOT : 0x35251A);
        g_line_aa(s, d, cx - k, (float)y - 7, cx + k, (float)y, C_TEXT); g_line_aa(s, d, cx + k, (float)y, cx - k, (float)y + 7, C_TEXT);
    }
}
static void draw_button(surf_t *s, rect_t d, btn_t *b, int primary)
{
    int hot = L.hot == b->id, foc = L.focus == L.nfld + (int)(b - L.b);
    g_fill_round(s, d, b->r, 6, primary ? (hot ? 0xF08530 : TH_ACCENT) : (hot ? C_HOT : 0x35251A));
    g_frame_round(s, d, b->r, 6, foc ? C_TEXT : primary ? TH_ACCENT_DARK : 0x5A4536);
    text_c(s, d, (b->r.l + b->r.r) / 2, b->r.t + (b->r.b - b->r.t - g_font_h(&f_ui)) / 2, b->label, &f_ui, primary ? 0xFFFFFF : C_TEXT);
}
static void draw_eye(surf_t *s, rect_t d)
{
    btn_t *b = btn(B_REVEAL);
    if (!b) return;
    int cx = (b->r.l + b->r.r) / 2, cy = (b->r.t + b->r.b) / 2;
    u32 c = L.reveal ? TH_ACCENT : (L.hot == B_REVEAL ? C_TEXT : 0xB9A28D);
    g_ellipse(s, d, mkrect(cx - 10, cy - 6, cx + 10, cy + 6), 0, 0, 1, c, 2);
    g_circle_aa(s, d, (float)cx, (float)cy, 3.0f, c);
}
static void draw_arrow(surf_t *s, rect_t d)
{
    btn_t *b = btn(B_SUBMIT);
    if (!b || b->label) return;
    int hot = L.hot == B_SUBMIT;
    float cx = (b->r.l + b->r.r) / 2.0f, cy = (b->r.t + b->r.b) / 2.0f;
    g_fill_round(s, d, b->r, 6, hot ? 0xF08530 : TH_ACCENT);
    for (int k = 0; k < 2; k++) {
        g_line_aa(s, d, cx - 7, cy + k, cx + 7, cy + k, 0xFFFFFF);
        g_line_aa(s, d, cx + 2 - k, cy - 5, cx + 7 - k, cy, 0xFFFFFF);
        g_line_aa(s, d, cx + 2 - k, cy + 5 + 1, cx + 7 - k, cy + 1, 0xFFFFFF);
    }
}

static void lg_compose(surf_t *s, rect_t d)
{
    int W = L.W, H = L.H, cx = W / 2;
    if (W != g_scr_w || H != g_scr_h || !L.blur) { g_fill(s, d, d, 0x23170F); return; }   /* a mode change: winlogon re-lays out */
    const u32 *bg = L.state == S_LOCK ? wm_wallpaper() : L.blur;
    for (int y = d.t; y < d.b; y++) memcpy(&SPX(s, d.l, y), bg + (long long)y * W + d.l, (size_t)(d.r - d.l) * 4);
    fonts();
    if (L.state == S_LOCK) {
        static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
        static const char *const months[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
        int Y, M, D, h, m, wd;
        char t[80];
        now(&Y, &M, &D, &h, &m, &wd);
        for (int y = H / 2 > d.t ? H / 2 : d.t; y < d.b; y++)              /* darker towards the hint at the bottom */
            g_fill_blend(s, d, mkrect(d.l, y, d.r, y + 1), 0x120B06, (y - H / 2) * 150 / (H / 2));
        fmt_snprintf(t, sizeof t, "%d:%02d", h, m);
        int cy = H / 7;
        text_shadow_c(s, d, cx, cy, t, &f_clock, C_TEXT);
        fmt_snprintf(t, sizeof t, "%s, %s %d", days[wd], months[M - 1], D);
        text_shadow_c(s, d, cx, cy + g_font_h(&f_clock) + 4, t, &f_date, C_TEXT);
        if (L.session && L.locked) {
            fmt_snprintf(t, sizeof t, "%s is signed in - locked", L.sess_user);
            text_c(s, d, cx, H - 96, t, &f_ui, C_TEXT);
        }
        text_c(s, d, cx, H - 64, "Press any key or click to sign in", &f_ui, C_DIM);
        return;
    }
    if (L.state == S_BUSY) {
        avatar(s, d, cx, H / 2 - 110, 72, L.a_text[0][0] ? L.a_text[0] : L.sess_user, 1);
        text_c(s, d, cx, H / 2 - 10, L.busy, &f_title, C_TEXT);
        int ph = (int)(kg_ms() / 150 % 5);
        for (int i = 0; i < 5; i++) g_circle_aa(s, d, (float)(cx - 40 + 20 * i), (float)(H / 2 + 50), i == ph ? 5.0f : 3.0f, i == ph ? TH_ACCENT : C_DIM);
        return;
    }
    if (L.state == S_SIGNIN) {
        const char *nm = L.acct[L.sel].name;
        avatar(s, d, cx, H / 2 - 150, 80, nm, 1);
        text_c(s, d, cx, H / 2 - 52, nm, &f_name, C_TEXT);
        if (L.note[0]) text_c(s, d, cx, H / 2 - 12, L.note, &f_small, C_DIM);
        if (L.nfld) { draw_field(s, d, 0); draw_eye(s, d); draw_arrow(s, d); }
        btn_t *sb = btn(B_SUBMIT);
        if (sb && sb->label) draw_button(s, d, sb, 1);
        int caps = L.caps && L.nfld;
        if (caps) {                                                            /* the Caps Lock hint under the password box */
            const char *t = "Caps Lock is on";
            int tw = g_text_w_a(&f_small, t), x = cx - (tw + 22) / 2, y = H / 2 + 64;
            g_line_aa(s, d, (float)x + 1, (float)y + 9, (float)x + 7, (float)y + 2, C_DIM);       /* an up arrow, like the key */
            g_line_aa(s, d, (float)x + 7, (float)y + 2, (float)x + 13, (float)y + 9, C_DIM);
            g_fill(s, d, mkrect(x + 5, y + 9, x + 10, y + 14), C_DIM);
            g_text_a(s, d, x + 22, y, t, &f_small, C_DIM);
        }
        if (L.error[0]) text_c(s, d, cx, H / 2 + (caps ? 92 : 70), L.error, &f_ui, C_ERR);
        for (int i = 0; i < L.nb; i++) if (L.b[i].id >= B_TILE) {             /* the other accounts, bottom left */
            int k = L.b[i].id - B_TILE;
            rect_t r = L.b[i].r;
            if (k == L.sel || L.hot == L.b[i].id) g_fill_round(s, d, r, 8, k == L.sel ? 0x4A3426 : 0x35251A);
            avatar(s, d, r.l + 26, (r.t + r.b) / 2, 15, L.acct[k].name, 0);
            g_text_a(s, d, r.l + 54, r.t + (r.b - r.t - g_font_h(&f_ui)) / 2, L.acct[k].name, &f_ui, C_TEXT);
        }
    } else if (L.state == S_OOBE || L.state == S_CHPW) {
        rect_t c = mkrect(cx - 230, L.fld[0].r.t - 132, cx + 230, L.fld[L.nfld - 1].r.b + 122);
        g_fill_round(s, d, c, 12, C_CARD);
        g_frame_round(s, d, c, 12, 0x5A4536);
        g_fill_round(s, d, mkrect(c.l + 28, c.t + 30, c.l + 34, c.t + 84), 3, TH_ACCENT);
        g_text_a(s, d, c.l + 46, c.t + 26, L.state == S_OOBE ? "Welcome to Portals" : "Change your password", &f_title, C_TEXT);
        g_text_a(s, d, c.l + 46, c.t + 62, L.state == S_OOBE ? "Create the account you will sign in with." : L.sess_user, &f_ui, C_DIM);
        for (int i = 0; i < L.nfld; i++) draw_field(s, d, i);
        draw_eye(s, d);
        if (L.error[0]) g_text_a(s, d, c.l + 46, L.fld[L.nfld - 1].r.b + 12, L.error, &f_small, C_ERR);
        btn_t *b = btn(B_SUBMIT); if (b) draw_button(s, d, b, 1);
        b = btn(B_CANCEL); if (b) draw_button(s, d, b, 0);
    } else if (L.state == S_SAS) {
        avatar(s, d, cx, L.b[0].r.t - 110, 44, L.sess_user, 1);
        text_c(s, d, cx, L.b[0].r.t - 52, L.sess_user, &f_title, C_TEXT);
        for (int i = 0; i < L.nb; i++) {
            btn_t *b = &L.b[i];
            if (b->id < B_LOCK || b->id > B_CANCEL) continue;
            if (b->id == B_CANCEL) { draw_button(s, d, b, 0); continue; }
            int foc = L.focus == L.nfld + i;
            if (L.hot == b->id || foc) g_fill_round(s, d, b->r, 6, C_HOT);
            text_c(s, d, cx, b->r.t + (b->r.b - b->r.t - g_font_h(&f_date)) / 2, b->label, &f_date, C_TEXT);
        }
        if (L.error[0]) text_c(s, d, cx, btn(B_CANCEL)->r.b + 16, L.error, &f_ui, C_ERR);
    }
    draw_power(s, d);
    draw_kbd(s, d);
}

/* ---- layout: where the controls of a screen are, and the line the tests read ---------------- */
static void add_btn(int id, rect_t r, const char *label) { if (L.nb < MAXBTN) { L.b[L.nb].id = id; L.b[L.nb].r = r; L.b[L.nb].label = label; L.nb++; } }
static void add_fld(rect_t r, const char *label, int secret)
{
    field_t *f = &L.fld[L.nfld++];
    f->r = r; f->label = label; f->secret = secret; f->text[0] = 0;
}
#define MIDX(q) (((q).l + (q).r) / 2)
#define MIDY(q) (((q).t + (q).b) / 2)
static void set_state(int st)               /* w32_lock held */
{
    int W = L.W, H = L.H, cx = W / 2;
    char line[400];
    int n = 0;
    for (int i = 0; i < 3; i++) memset(L.fld[i].text, 0, sizeof L.fld[i].text);
    L.state = st; L.nfld = L.nb = 0; L.focus = 0; L.hot = 0; L.power_menu = 0; L.reveal = 0; L.error[0] = 0; L.note[0] = 0;
    rect_t pw = mkrect(W - 76, H - 76, W - 28, H - 28);
    switch (st) {
    case S_LOCK: n = fmt_snprintf(line, sizeof line, "lock"); break;
    case S_BUSY: n = fmt_snprintf(line, sizeof line, "busy"); break;
    case S_SIGNIN: {
        int has = L.acct[L.sel].has_pw;
        if (has) {
            add_fld(mkrect(cx - 150, H / 2 + 14, cx + 110, H / 2 + 52), "Password", 1);
            add_btn(B_REVEAL, mkrect(cx + 72, H / 2 + 16, cx + 108, H / 2 + 50), NULL);
            add_btn(B_SUBMIT, mkrect(cx + 116, H / 2 + 14, cx + 154, H / 2 + 52), NULL);
        } else add_btn(B_SUBMIT, mkrect(cx - 70, H / 2 + 14, cx + 70, H / 2 + 52), "Sign in");
        L.retry_at = kg_ms() + se_logon_delay_ms(L.acct[L.sel].name); L.retry_shown = -1;
        if (L.session && L.locked && !stricmp_(L.acct[L.sel].name, L.sess_user)) fmt_snprintf(L.note, sizeof L.note, "Locked");
        else if (L.session) fmt_snprintf(L.note, sizeof L.note, "%s is signed in. Signing in here signs %s out (unsaved work is lost).", L.sess_user, L.sess_user);
        n = fmt_snprintf(line, sizeof line, "signin user=%s haspw=%d password=%d,%d submit=%d,%d reveal=%d,%d power=%d,%d tiles=%d", L.acct[L.sel].name, has,
                         has ? MIDX(L.fld[0].r) - 40 : 0, has ? MIDY(L.fld[0].r) : 0, MIDX(btn(B_SUBMIT)->r), MIDY(btn(B_SUBMIT)->r),
                         has ? MIDX(btn(B_REVEAL)->r) : 0, has ? MIDY(btn(B_REVEAL)->r) : 0, MIDX(pw), MIDY(pw), L.nacct);
        if (L.nacct > 1) for (int i = 0; i < L.nacct; i++) {
            rect_t r = mkrect(28, H - 36 - 48 * (L.nacct - i), 268, H - 36 - 48 * (L.nacct - i) + 44);
            add_btn(B_TILE + i, r, NULL);
            n += fmt_snprintf(line + n, sizeof line - (size_t)n, " tile%d=%d,%d:%s", i, MIDX(r), MIDY(r), L.acct[i].name);
        }
        break;
    }
    case S_OOBE: case S_CHPW: {
        static const char *const lo[] = { "Name", "Password", "Confirm password" }, *const lc[] = { "Current password", "New password", "Confirm new password" };
        int y = H / 2 - 60;
        for (int i = 0; i < 3; i++) add_fld(mkrect(cx - 184, y + 50 * i, cx + 184, y + 50 * i + 38), st == S_OOBE ? lo[i] : lc[i], st == S_CHPW || i > 0);
        add_btn(B_REVEAL, mkrect(cx + 146, y + 52, cx + 182, y + 86), NULL);
        if (st == S_OOBE) add_btn(B_SUBMIT, mkrect(cx + 24, y + 186, cx + 184, y + 224), "Create account");
        else { add_btn(B_SUBMIT, mkrect(cx - 60, y + 186, cx + 56, y + 224), "Change"); add_btn(B_CANCEL, mkrect(cx + 68, y + 186, cx + 184, y + 224), "Cancel"); }
        n = fmt_snprintf(line, sizeof line, "%s f0=%d,%d f1=%d,%d f2=%d,%d submit=%d,%d reveal=%d,%d power=%d,%d", st == S_OOBE ? "oobe" : "chpw",
                         MIDX(L.fld[0].r) - 40, MIDY(L.fld[0].r), MIDX(L.fld[1].r) - 40, MIDY(L.fld[1].r), MIDX(L.fld[2].r) - 40, MIDY(L.fld[2].r),
                         MIDX(btn(B_SUBMIT)->r), MIDY(btn(B_SUBMIT)->r), MIDX(btn(B_REVEAL)->r), MIDY(btn(B_REVEAL)->r), MIDX(pw), MIDY(pw));
        break;
    }
    case S_SAS: {
        static const char *const lbl[] = { "Lock", "Switch user", "Sign out", "Change a password", "Task Manager" };
        static const char *const key[] = { "lock", "switch", "signout", "chpw", "taskmgr" };
        int y = H / 2 - 110;
        n = fmt_snprintf(line, sizeof line, "sas user=%s", L.sess_user);
        for (int i = 0; i < 5; i++) {
            rect_t r = mkrect(cx - 170, y + 48 * i, cx + 170, y + 48 * i + 42);
            add_btn(B_LOCK + i, r, lbl[i]);
            n += fmt_snprintf(line + n, sizeof line - (size_t)n, " %s=%d,%d", key[i], MIDX(r), MIDY(r));
        }
        rect_t r = mkrect(cx - 60, y + 48 * 5 + 16, cx + 60, y + 48 * 5 + 54);
        add_btn(B_CANCEL, r, "Cancel");
        n += fmt_snprintf(line + n, sizeof line - (size_t)n, " cancel=%d,%d power=%d,%d", MIDX(r), MIDY(r), MIDX(pw), MIDY(pw));
        L.focus = 5;                                                           /* Enter on a fresh screen cancels */
        break;
    }
    }
    if (st != S_LOCK && st != S_BUSY && st != S_OFF) {
        add_btn(B_POWER, pw, NULL);
        L.pmenu = mkrect(W - 200, H - 76 - 12 - 84, W - 28, H - 76 - 12);
        add_btn(B_SHUTDOWN, mkrect(L.pmenu.l, L.pmenu.t + 4, L.pmenu.r, L.pmenu.t + 42), "Shut down");
        add_btn(B_RESTART, mkrect(L.pmenu.l, L.pmenu.t + 42, L.pmenu.r, L.pmenu.t + 80), "Restart");
    }
    if (st != S_OFF && n) kg_log("[logon] screen %s\n", line);
    if (st == S_OOBE) {
        int y = L.fld[2].r.b + 136;
        add_btn(B_KBD, mkrect(cx - 184, y, cx + 184, y + 38), NULL);
        add_btn(B_KBD_PREV, mkrect(cx - 230, y, cx - 192, y + 38), NULL); add_btn(B_KBD_NEXT, mkrect(cx + 192, y, cx + 230, y + 38), NULL);
        kg_log("[logon] keyboard %s, previous=%d,%d next=%d,%d\n", kbd_name(NULL), cx - 211, y + 19, cx + 211, y + 19);
    } else if (st == S_SIGNIN || st == S_CHPW) {
        add_btn(B_KBD, mkrect(W - 340, H - 72, W - 90, H - 32), NULL);
        kg_log("[logon] keyboard %s at %d,%d\n", kbd_name(NULL), W - 130, H - 52);
    }
    wm_dirty(mkrect(0, 0, W, H));
}
static void set_error(const char *e)
{
    strncpy(L.error, e, sizeof L.error - 1); L.error[sizeof L.error - 1] = 0;
    kg_log("[logon] message: %s\n", e);
    wm_dirty(mkrect(0, 0, L.W, L.H));
}
static void load_accounts(void)             /* not under w32_lock (the registry) */
{
    int n = 0, sel = 0, locked = 0;
    char su[64] = "";
    struct { char name[64]; u32 flags; int has_pw; } a[MAXACCT];
    while (n < MAXACCT && !se_account_enum((u32)n, a[n].name, sizeof a[n].name, &a[n].flags, &a[n].has_pw)) n++;
    int sess = se_session_user(su, sizeof su, &locked);
    for (int i = 0; i < n; i++) if (sess && !stricmp_(a[i].name, su)) sel = i;
    W32_LOCK();
    memcpy(L.acct, a, sizeof a);
    L.nacct = n; L.sel = sel; L.session = sess; L.locked = locked;
    strcpy(L.sess_user, su);
    W32_UNLOCK();
}

/* ---- input (the window manager's input thread, w32_lock held) ---------------------------------- */
static void ask(int action, int arg)
{
    if (L.action) return;                                                      /* one thing at a time */
    L.a_arg = arg;
    for (int i = 0; i < 3; i++) { memcpy(L.a_text[i], i < L.nfld ? L.fld[i].text : "", 64); L.a_text[i][63] = 0; }
    if (action == A_SIGNIN) { memcpy(L.a_text[1], L.a_text[0], 64); strcpy(L.a_text[0], L.acct[L.sel].name); }
    L.action = action;
    kevent_set(&L.ev);
}
static void press(int id)
{
    switch (id) {
    case B_SUBMIT:
        if (L.state == S_SIGNIN && kg_ms() < L.retry_at) { kg_log("[logon] message: too early, %u ms of the delay are left\n", (u32)(L.retry_at - kg_ms())); break; }
        ask(L.state == S_SIGNIN ? A_SIGNIN : L.state == S_OOBE ? A_CREATE : A_CHPW, 0);
        break;
    case B_REVEAL: L.reveal = !L.reveal; break;
    case B_POWER: L.power_menu = !L.power_menu; break;
    case B_SHUTDOWN: ask(A_POWER, 1); break;
    case B_RESTART: ask(A_POWER, 0); break;
    case B_LOCK: ask(A_LOCK, 0); break;
    case B_SWITCH: ask(A_LOCK, 1); break;
    case B_SIGNOUT: ask(A_SIGNOUT, 0); break;
    case B_CHPW: set_state(S_CHPW); break;
    case B_TASKMGR: ask(A_TASKMGR, 0); break;
    case B_KBD: case B_KBD_NEXT: if (L.state == S_OOBE) kbd_browse(1); else kbd_next(); kg_log("[logon] keyboard %s\n", kbd_name(NULL)); break;
    case B_KBD_PREV: kbd_browse(-1); kg_log("[logon] keyboard %s\n", kbd_name(NULL)); break;
    case B_CANCEL: if (L.state == S_CHPW) set_state(S_SAS); else ask(A_SAS, 0); break;   /* A_SAS with a screen up: back to the desktop */
    default:
        if (id >= B_TILE && id < B_TILE + L.nacct && L.state == S_SIGNIN) { L.sel = id - B_TILE; set_state(S_SIGNIN); }
    }
}
static void lg_input(const input_event_t *e)
{
    int W = L.W, H = L.H;
    if (L.state == S_OFF || L.state == S_BUSY) { int x, y; if (e->type == INPUT_MOUSE) wm_secure_mouse(e, &x, &y); return; }
    if (e->type == INPUT_MOUSE) {
        int x, y, down = wm_secure_mouse(e, &x, &y), hot = 0;
        if (L.state == S_LOCK) { if (down) set_state(L.nacct ? S_SIGNIN : S_OOBE); return; }
        for (int i = L.nb - 1; i >= 0; i--) {
            if ((L.b[i].id == B_SHUTDOWN || L.b[i].id == B_RESTART) && !L.power_menu) continue;
            if (r_has(&L.b[i].r, x, y)) { hot = L.b[i].id; break; }
        }
        if (hot != L.hot) { L.hot = hot; wm_dirty(mkrect(0, H - 320, 300, H)); wm_dirty(mkrect(W - 220, H - 200, W, H)); wm_dirty(mkrect(W / 2 - 240, 0, W / 2 + 240, H)); }
        if (!down) return;
        if (hot) { if (hot != B_POWER && hot != B_SHUTDOWN && hot != B_RESTART) L.power_menu = 0; press(hot); }
        else {
            L.power_menu = 0;
            for (int i = 0; i < L.nfld; i++) if (r_has(&L.fld[i].r, x, y)) L.focus = i;
        }
        wm_dirty(mkrect(0, 0, W, H));
        return;
    }
    if (e->type != INPUT_KEY) return;
    {
        int caps = (e->mods & KMOD_CAPS) != 0;
        if (caps != L.caps) { L.caps = caps; kg_log("[logon] caps lock %s\n", caps ? "on" : "off"); wm_dirty(mkrect(0, 0, W, H)); }
    }
    if (e->vk == 0x14) return;                                                 /* Caps Lock itself types nothing */
    if (e->vk == VK_LCONTROL || e->vk == VK_RCONTROL || e->vk == VK_LSHIFT || e->vk == VK_RSHIFT || e->vk == VK_LMENU || e->vk == VK_RMENU ||
        e->vk == VK_LWIN || e->vk == VK_RWIN) return;
    if (!e->pressed) return;
    if (L.state == S_LOCK) { set_state(L.nacct ? S_SIGNIN : S_OOBE); return; }
    int nfocus = L.nfld + L.nb;
    if (e->vk == VK_ESCAPE) {
        if (L.power_menu) L.power_menu = 0;
        else if (L.state == S_SIGNIN) set_state(S_LOCK);
        else if (L.state == S_SAS) ask(A_SAS, 0);
        else if (L.state == S_CHPW) set_state(S_SAS);
    } else if (e->vk == VK_RETURN) {
        if (L.focus >= L.nfld && L.focus < nfocus && L.b[L.focus - L.nfld].id != B_REVEAL) press(L.b[L.focus - L.nfld].id);
        else if (L.focus < L.nfld - 1) L.focus++;                              /* Enter in a field: the next one, then submit */
        else press(B_SUBMIT);
    } else if (e->vk == VK_TAB) {
        int back = (e->mods & KMOD_SHIFT) != 0;
        for (int k = 0; k < nfocus; k++) {
            L.focus = (L.focus + (back ? nfocus - 1 : 1)) % (nfocus ? nfocus : 1);
            if (L.focus < L.nfld) break;
            int id = L.b[L.focus - L.nfld].id;
            if (id != B_SHUTDOWN && id != B_RESTART && id < B_TILE) break;
        }
    } else if ((e->vk == 0x26 || e->vk == 0x28) && L.state == S_SAS) {         /* up / down through the list */
        int i = L.focus - L.nfld;
        i = e->vk == 0x26 ? (i > 0 ? i - 1 : 0) : (i < 5 ? i + 1 : 5);
        L.focus = L.nfld + i;
    } else if (L.focus < L.nfld) {
        char *t = L.fld[L.focus].text;
        size_t n = strlen(t);
        if (e->vk == VK_BACK) { while (n && (t[--n] & 0xC0) == 0x80) { } t[n] = 0; }
        else if (L.fld[L.focus].secret) kbd_append(t, 63, e);
        else if (e->ch < 127 && !e->dx) kbd_append(t, 20, e);                  /* (names become folders and are ASCII) */
        L.caret = 1;
    }
    wm_dirty(mkrect(0, 0, W, H));
}
static const wm_secure_t lg_secure = { lg_compose, lg_input };

/* Ctrl+Alt+Del and Win+L on the normal desktop (the input thread, before any program sees the key) */
int logon_hotkey(const input_event_t *e)
{
    if (e->type != INPUT_KEY) return 0;
    if (e->vk == VK_LCONTROL || e->vk == VK_RCONTROL) L.ctrl = e->pressed;
    else if (e->vk == VK_LMENU || e->vk == VK_RMENU) L.alt = e->pressed;
    else if (e->vk == VK_LWIN || e->vk == VK_RWIN) L.win = e->pressed;
    else if (e->pressed && e->vk == VK_DELETE_ && L.ctrl && L.alt) {
        L.ctrl = L.alt = L.win = 0;
        if (L.thread && !L.action) { L.action = A_SAS; kevent_set(&L.ev); }
        return 1;
    } else if (e->pressed && e->vk == 'L' && L.win && !L.ctrl && !L.alt) {
        L.ctrl = L.alt = L.win = 0;
        if (L.thread && !L.action) { L.action = A_REQ_LOCK; kevent_set(&L.ev); }
        return 1;
    }
    return 0;
}
/* src/se.c: LockWorkStation (1) / ExitWindowsEx(EWX_LOGOFF) (2) from a program of the session */
void logon_request(int what)
{
    if (!L.thread) return;
    W32_LOCK();
    if (!L.action) L.action = what == 1 ? A_REQ_LOCK : A_REQ_SIGNOUT;
    W32_UNLOCK();
    kevent_set(&L.ev);
}

/* ---- the winlogon thread ----------------------------------------------------------------------- */
static int enter(int st)
{
    W32_LOCK();
    L.W = g_scr_w; L.H = g_scr_h;
    W32_UNLOCK();
    fonts();
    if (!L.entered) {
        make_blur();
        if (wm_secure_enter(&lg_secure) != 0) return -1;
        L.entered = 1;
    }
    W32_LOCK();
    set_state(st);
    W32_UNLOCK();
    wm_kick();
    return 0;
}
static void leave(void)
{
    if (!L.entered) return;
    W32_LOCK();
    L.state = S_OFF;
    for (int i = 0; i < 3; i++) { memset(L.fld[i].text, 0, sizeof L.fld[i].text); memset(L.a_text[i], 0, sizeof L.a_text[i]); }
    W32_UNLOCK();
    wm_secure_leave();
    L.entered = 0;
    kg_free(L.blur); L.blur = NULL;
    kg_log("[logon] screen off: the desktop of %s\n", L.sess_user);
}
static void busy(const char *text)
{
    W32_LOCK();
    strncpy(L.busy, text, sizeof L.busy - 1);
    set_state(S_BUSY);
    W32_UNLOCK();
    wm_kick();
}
static void fail(int st, const char *msg)    /* back to a screen, with what went wrong (the message is logged first) */
{
    kg_log("[logon] message: %s\n", msg);
    W32_LOCK();
    set_state(st);
    strncpy(L.error, msg, sizeof L.error - 1); L.error[sizeof L.error - 1] = 0;
    W32_UNLOCK();
    wm_kick();
}
static void signed_in(void)
{
    load_accounts();
    leave();
    if (L.waiter) { L.waiter = 0; L.done_ok = 1; kevent_set(&L.done); }       /* "desktop" starts the shell */
    else wm_start_shell();
}
static void winlogon(void *arg)
{
    (void)arg;
    char user[64], t[3][64];
    for (;;) {
        kevent_wait(&L.ev, 250);
        W32_LOCK();
        int a = L.action, arg2 = L.a_arg, st = L.state;
        memcpy(t, L.a_text, sizeof t);
        if (L.entered && (L.W != g_scr_w || L.H != g_scr_h)) {                 /* the display mode changed: new background, new layout */
            u32 *old = L.blur;
            L.blur = NULL;
            W32_UNLOCK();
            kg_free(old);
            L.W = g_scr_w; L.H = g_scr_h;
            make_blur();
            W32_LOCK();
            set_state(st);
        }
        if (L.entered && !a) {                                                 /* the caret blinks, the clock ticks, the dots move */
            int Y, M, D, h, m, wd;
            now(&Y, &M, &D, &h, &m, &wd);
            int c = (int)(kg_ms() / 530 & 1);
            if (st == S_BUSY) wm_dirty(mkrect(L.W / 2 - 60, L.H / 2 + 36, L.W / 2 + 60, L.H / 2 + 64));
            else if (c != L.caret && L.focus < L.nfld) { L.caret = c; wm_dirty(L.fld[L.focus].r); }
            if (st == S_SIGNIN && (L.retry_at || L.retry_shown > 0)) {         /* the delay after a wrong password counts down */
                u64 t = kg_ms();
                int left = t < L.retry_at ? (int)((L.retry_at - t + 999) / 1000) : 0;
                if (left != L.retry_shown && (left || L.retry_shown > 0)) {
                    if (left) fmt_snprintf(L.error, sizeof L.error, "The password is incorrect. Try again in %d second%s.", left, left == 1 ? "" : "s");
                    else fmt_snprintf(L.error, sizeof L.error, "The password is incorrect. Try again.");
                    wm_dirty(mkrect(0, L.H / 2 + 56, L.W, L.H / 2 + 124));
                }
                L.retry_shown = left;
                if (!left) L.retry_at = 0;
            }
            if (m != L.last_minute) { L.last_minute = m; if (st == S_LOCK) wm_dirty(mkrect(0, 0, L.W, L.H / 2)); }
        }
        W32_UNLOCK();
        wm_kick();
        if (!a) continue;
        int have = se_session_user(user, sizeof user, NULL);
        switch (a) {
        case A_SAS:                                                            /* Ctrl+Alt+Del, or Cancel / Esc on its screen */
            if (st == S_SAS) leave();
            else if (have && !L.entered) { load_accounts(); enter(S_SAS); }
            break;
        case A_REQ_LOCK: case A_LOCK:
            if (!have) break;
            se_session_lock(1);
            load_accounts();
            enter(S_LOCK);
            if (arg2 == 1) { W32_LOCK(); set_state(S_SIGNIN); W32_UNLOCK(); wm_kick(); }   /* Switch user: straight to the accounts */
            break;
        case A_REQ_SIGNOUT: case A_SIGNOUT:
            if (!have) break;
            load_accounts();
            enter(S_BUSY); busy("Signing out");
            se_session_logoff();
            load_accounts();
            enter(S_LOCK);
            break;
        case A_TASKMGR:
            leave();
            if (!se_session_start("taskmgr.exe")) kg_log("[logon] Task Manager (taskmgr.exe) is not installed\n");
            else kg_log("[logon] Task Manager started\n");
            break;
        case A_POWER:
            kg_log("[logon] %s from the logon screen\n", arg2 ? "shut down" : "restart");
            if (have) { busy(arg2 ? "Shutting down" : "Restarting"); se_session_logoff(); }
            kg_power(arg2);
            break;
        case A_CHPW:
            if (strcmp(t[1], t[2])) { fail(S_CHPW, "The new passwords do not match."); break; }
            if (se_session_change_pw(t[0], t[1])) { fail(S_CHPW, "The current password is incorrect."); break; }
            load_accounts();
            W32_LOCK(); set_state(S_SAS); set_error("Your password was changed."); W32_UNLOCK(); wm_kick();
            break;
        case A_CREATE:
            if (!t[0][0]) { fail(S_OOBE, "Enter a name for the account."); break; }
            if (strcmp(t[1], t[2])) { fail(S_OOBE, "The passwords do not match."); break; }
            {
                u32 e = se_account_create(t[0], t[1], 1);
                if (e) { fail(S_OOBE, e == 1315 ? "That name cannot be used (20 characters, no spaces or \\ / : * ? \" < > |)." : "The account could not be created."); break; }
            }
            busy("Setting up your account");
            if (se_session_logon(t[0], t[1], 1)) { load_accounts(); enter(S_LOCK); break; }
            signed_in();
            break;
        case A_SIGNIN: {
            int unlock = have && !stricmp_(user, t[0]);
            if (unlock) {
                if (se_session_verify(t[1])) { fail(S_SIGNIN, "The password is incorrect. Try again."); break; }
                se_session_lock(0);
                load_accounts();
                leave();
                break;
            }
            if (se_check_credentials(t[0], t[1])) { fail(S_SIGNIN, "The password is incorrect. Try again."); break; }
            if (have) { busy("Signing out"); se_session_logoff(); }            /* one interactive session: the other user goes */
            busy("Welcome");
            if (se_session_logon(t[0], t[1], 1)) { load_accounts(); fail(S_SIGNIN, "Signing in failed."); break; }
            signed_in();
            break;
        }
        }
        memset(t, 0, sizeof t);
        W32_LOCK();
        for (int i = 0; i < 3; i++) memset(L.a_text[i], 0, sizeof L.a_text[i]);
        L.action = A_NONE;
        W32_UNLOCK();
    }
}

/* wm.c gui_desktop ("desktop"): returns 1 when a user's session exists (0: no screen to ask on) */
int logon_start(void)
{
    char name[64];
    if (!L.thread) {
        kevent_init(&L.ev, 0, 0);
        kevent_init(&L.done, 0, 0);
        L.last_minute = -1;
        L.thread = 1;
        kthread_create("winlogon", winlogon, NULL);
    }
    if (se_session_user(name, sizeof name, NULL)) return 1;                    /* the desktop comes back to its session */
    load_accounts();
    if (L.nacct && se_autologon(name, sizeof name)) {
        kg_log("[logon] automatic logon of %s\n", name);
        if (!se_session_logon(name, "", 0)) return 1;
    }
    L.waiter = 1; L.done_ok = 0;
    if (enter(L.nacct ? S_LOCK : S_OOBE) != 0) { L.waiter = 0; return 0; }
    while (!L.done_ok) kevent_wait(&L.done, 1000);
    return 1;
}
