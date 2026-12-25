/*
 * kbd.c - keyboard layouts (../kbddata.inc, tools/gen_kbd.py).
 *
 * The keyboard drivers give scan codes, with the virtual key and the character of a US keyboard. kbd_key, called for each
 * event of a real keyboard (src/devices.c input_push), puts in those of the active layout: so the desktop, the sign-in
 * screens and the text console all follow it. TranslateMessage (win32/gui/kernel/win32k.c) and ToUnicodeEx, VkKeyScanEx,
 * MapVirtualKeyEx (system call NLS_KBD_SYS) use the same tables.
 *
 * There is one active layout for the whole desktop, as Windows does it since version 8, out of a list of up to eight:
 * the signed-in user's Keyboard Layout\Preload, on the sign-in screen the ones used on this machine (Control\Keyboard
 * Layouts\SignIn). Win+Space (with Shift: back) and the left Alt+Shift take the next one. AltGr is Ctrl+Alt: with a
 * layout that has it, the right Alt key brings a left Ctrl with it.
 *
 * There is no input method (Japanese, Korean, Chinese): these keyboards type Latin letters.
 */
#include "../../../src/kapi.h"
#include "../kbd.h"
#include "../kbddata.inc"
#define N(a) ((int)(sizeof(a) / sizeof(a)[0]))
#define MAXL 8
int  cm_kget(const char *path, const char *value, u32 *type, void *buf, u32 *size);
int  cm_kset(const char *path, const char *value, u32 type, const void *data, u32 size);
int  cm_kdel(const char *path, const char *value);
int  wm_secure_active(void);
size_t utf16_to_utf8(const wchar *s, size_t n, char *out, size_t outmax);
extern void (*volatile se_session_hook)(const char *sid);          /* src/se.c: someone signed in (NULL: signed out) */
extern int (*volatile input_layout_hook)(input_event_t *e);        /* src/devices.c */
#define SIGNIN_KEY "MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Keyboard Layouts"

static struct { int lay[MAXL], n; volatile int cur; } K = { { 0 }, 1, 0 };
static char user_sid[96];
static spinlock_t lk = SPINLOCK_INIT;
volatile u32 kbd_generation;                                        /* wm.c tells the programs when it changed */

static int active(void) { return K.lay[K.cur]; }
static u32 hkl_of(int l)
{
    u32 id = kbd_lay[l].klid, lang = id & 0xFFFF;
    return lang | (id > 0xFFFF ? 0xF000u | id >> 16 : lang) << 16;
}
static int by_klid(u32 klid)
{
    for (int i = 0; i < N(kbd_lay); i++) if (kbd_lay[i].klid == klid) return i;
    static const u16 same[][2] = { { 0xC0A, 0x40A }, { 0xC07, 0x407 }, { 0x1409, 0x409 }, { 0xC09, 0x409 }, { 0x813, 0x40C } };
    for (int i = 0; i < N(same); i++) if (same[i][0] == klid) return by_klid(same[i][1]);
    if (klid == 0xC0C || klid == 0x11009) return by_klid(0x1009);
    if (klid == 0x413) return by_klid(0x20409);
    if (klid == 0x20422) return by_klid(0x422);
    if (klid == 0x2040D) return by_klid(0x40D);
    return -1;
}
static int by_hkl(u32 hkl)
{
    if (!hkl) return active();
    for (int i = 0; i < N(kbd_lay); i++) if (hkl_of(i) == hkl) return i;
    for (int i = 0; i < N(kbd_lay); i++) if ((hkl & 0xFFFF) == hkl >> 16 && kbd_lay[i].klid == (hkl & 0xFFFF)) return i;
    return -1;
}

/* ---- the tables ---- */
static const u8 us_vk[KBD_KEYS] = { 0xC0, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 0xBD, 0xBB, 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', 0xDB, 0xDD,
    'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', 0xBA, 0xDE, 0xDC, 0xE2, 'Z', 'X', 'C', 'V', 'B', 'N', 'M', 0xBC, 0xBE, 0xBF, 0xC1, 0 };
static int key_of_sc(u32 sc) { if (sc < 0x80) for (int i = 0; i < KBD_KEYS; i++) if (kbd_sc[i] == sc) return i; return -1; }
static u32 vk_of(int l, int k)
{
    for (const u8 *p = kbd_lay[l].vk; *p; p += 2) if (p[0] == kbd_sc[k]) return p[1];
    return us_vk[k];
}
static int key_of_vk(int l, u32 vk)
{
    if (vk) for (int k = 0; k < KBD_KEYS; k++) if (vk_of(l, k) == vk && (kbd_lay[l].key[0][k] || kbd_lay[l].key[1][k])) return k;
    return -1;
}
/* letters of the layouts in capitals (Latin-1, Latin Extended-A, Greek, Cyrillic) */
static u16 up(u16 c)
{
    if ((c >= 'a' && c <= 'z') || (c >= 0xE0 && c <= 0xFE && c != 0xF7)) return c - 32;
    if (c == 0x131) return 'I';
    if (c >= 0x100 && c < 0x178 && c != 0x138 && c != 0x149) return (c >= 0x139 && c <= 0x148) ? (c & 1 ? c : c - 1) : c & 0xFFFE;
    if (c >= 0x179 && c <= 0x17E) return c & 1 ? c : c - 1;
    if (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) return c - 32;
    if (c >= 0x430 && c <= 0x44F) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    return c == 0x491 ? 0x490 : c;
}
typedef struct { int shift, caps, ctrl, alt; } kmods_t;
/* what a key gives: 0, a character, 0xE010.. two, 0xE100.. a dead key */
static u16 key_char(int l, int k, kmods_t m)
{
    int altgr = m.ctrl && m.alt;
    if (altgr) return kbd_lay[l].altgr ? kbd_lay[l].key[m.shift ? 3 : 2][k] : 0;
    u16 a = kbd_lay[l].key[0][k], b = kbd_lay[l].key[1][k];
    if (m.ctrl) {                                                   /* the control characters 1 - 26 come from the virtual key */
        u32 vk = vk_of(l, k);
        if (vk >= 'A' && vk <= 'Z') return (u16)(vk - 'A' + 1);
        if (vk == 0xDB) return 27;
        if (vk == 0xDC || vk == 0xE2) return 28;
        return vk == 0xDD ? 29 : 0;
    }
    if (m.caps) {
        int letter = a < 0xE000 && (up(a) != a) && (up(a) == b || a == 0x131 || (a == 'i' && b == 0x130));
        if (letter || (kbd_lay[l].caps == 1 && k < 13)) return m.shift ? a : b;
        if (kbd_lay[l].caps == 2 && a < 0xE000 && up(a) != a) return m.shift ? b : up(a);
    }
    return m.shift ? b : a;
}
/* characters with the state of a dead key; -1: a dead key was pressed (out: what it is alone) */
static int chars(u16 c, u16 *dead, u16 out[4])
{
    int n = 0, d = c >= 0xE100 && c < 0xE100 + KBD_NDEAD;
    u16 was = *dead, alone = d ? kbd_dead[c - 0xE100].alone : c;
    *dead = 0;
    if (!c) { *dead = was; return 0; }
    if (was >= 0xE100 && was < 0xE100 + KBD_NDEAD) {
        u16 w = kbd_dead[was - 0xE100].alone;
        if (!d) {
            if (c == ' ') { out[0] = w; return 1; }
            for (const u16 *p = kbd_dead[was - 0xE100].pairs; *p; p += 2) if (p[0] == c) { out[0] = p[1]; return 1; }
            if (c < 32) { out[0] = c; return 1; }                   /* Backspace, Enter: the accent is forgotten */
        }
        out[0] = w; out[1] = alone;                                 /* does not fit: both */
        return 2;
    }
    if (d) { *dead = c; out[0] = alone; return -1; }
    if (c >= 0xE010 && c < 0xE014) { out[0] = kbd_pair[c - 0xE010][0]; out[1] = kbd_pair[c - 0xE010][1]; return 2; }
    out[n++] = c;
    return n;
}
static u16 other_key(int l, u32 vk, kmods_t m)                       /* the keys that are the same everywhere */
{
    if (vk == ' ') return ' ';
    if (m.ctrl && !m.alt) return 0;
    switch (vk) {
    case 0x0D: return '\r'; case 8: return 8; case 9: return 9; case 0x1B: return 27;
    case 0x6A: return '*'; case 0x6B: return '+'; case 0x6D: return '-'; case 0x6E: return kbd_lay[l].dec; case 0x6F: return '/';
    }
    return vk >= 0x60 && vk <= 0x69 ? (u16)('0' + vk - 0x60) : 0;
}
static int to_unicode(int l, u32 vk, u32 sc, kmods_t m, u16 *dead, u16 out[4])
{
    if (vk == 0xE7) { out[0] = (u16)sc; return 1; }                 /* VK_PACKET */
    int k = key_of_sc(sc);
    if (k < 0 || vk_of(l, k) != vk) k = key_of_vk(l, vk);
    return chars(k >= 0 ? key_char(l, k, m) : other_key(l, vk, m), dead, out);
}
/* win32k.c TranslateMessage */
int kbd_translate(u32 vk, u32 sc, int shift, int caps, int ctrl, int alt, u16 *dead, u16 out[4])
{
    return to_unicode(active(), vk, sc, (kmods_t){ shift, caps, ctrl, alt }, dead, out);
}

/* ---- switching ---- */
static void changed(void)
{
    __atomic_add_fetch(&kbd_generation, 1, __ATOMIC_RELEASE);
    input_event_t e;
    memset(&e, 0, sizeof e);
    input_push(&e);                                                 /* wakes the window manager */
}
static void step(int by) { if (K.n > 1) { K.cur = (K.cur + K.n + by) % K.n; __atomic_add_fetch(&kbd_generation, 1, __ATOMIC_RELEASE); } }
/* for the screens of win32/logon: "DEU", the name, how many there are; and the next one */
const char *kbd_name(int *count) { if (count) *count = K.n; return kbd_lay[active()].name; }
void kbd_next(void) { step(1); changed(); }

u32 kbd_hkl(void) { return hkl_of(active()); }
u32 kbd_vk_of_sc(u32 sc)                                             /* uipi.c: SendInput with a scan code */
{
    int k = key_of_sc(sc);
    if (k >= 0) return vk_of(active(), k);
    static const u8 rest[][2] = { { 0x01, 0x1B }, { 0x0E, 8 }, { 0x0F, 9 }, { 0x1C, 13 }, { 0x1D, 0xA2 }, { 0x2A, 0xA0 }, { 0x36, 0xA1 }, { 0x38, 0xA4 }, { 0x39, ' ' }, { 0x3A, 0x14 }, { 0x45, 0x90 }, { 0x46, 0x91 }, { 0x57, 0x7A }, { 0x58, 0x7B },
        { 0x37, 0x6A }, { 0x4A, 0x6D }, { 0x4E, 0x6B } };
    static const u8 ext[][2] = { { 0x1C, 13 }, { 0x1D, 0xA3 }, { 0x35, 0x6F }, { 0x38, 0xA5 }, { 0x5B, 0x5B }, { 0x5C, 0x5C }, { 0x5D, 0x5D } };
    static const u8 pad[] = { 0x24, 0x26, 0x21, 0, 0x25, 0x0C, 0x27, 0, 0x23, 0x28, 0x22, 0x2D, 0x2E };     /* 47 .. 53 */
    u32 c = sc & 0xFF;
    if (c >= 0x47 && c <= 0x53 && pad[c - 0x47]) return pad[c - 0x47];
    if (c >= 0x3B && c <= 0x44 && !(sc >> 8)) return 0x70 + c - 0x3B;
    if (sc >> 8) { for (int i = 0; i < N(ext); i++) if (ext[i][0] == c) return ext[i][1]; return 0; }
    for (int i = 0; i < N(rest); i++) if (rest[i][0] == c) return rest[i][1];
    return 0;
}
/* what a key types, as UTF-8, at the end of a text of the kernel's own screens (names, passwords) */
int kbd_append(char *t, size_t max, const input_event_t *e)
{
    size_t n = strlen(t);
    u32 two[2] = { e->ch, (u32)e->dx };
    for (int i = 0; i < 2; i++) {
        wchar c = (wchar)two[i];
        char b[4];
        if (c < 32 || c == 127) continue;
        size_t k = utf16_to_utf8(&c, 1, b, 4);
        if (n + k + 1 > max) return 0;
        memcpy(t + n, b, k); n += k; t[n] = 0;
    }
    return 1;
}

/* an event of a real keyboard (may be an interrupt): 1 = push a Ctrl key like this one first */
static int kbd_key(input_event_t *e)
{
    static u16 dead;
    static int ralt, lalt, win, combo, fake;                        /* combo: 1 Alt and Shift are down, nothing else was */
    int l = active(), k;
    if (e->type != INPUT_KEY) return 0;
    kmods_t m = { (e->mods & KMOD_SHIFT) != 0, (e->mods & KMOD_CAPS) != 0, (e->mods & KMOD_CTRL) != 0, (e->mods & KMOD_ALT) != 0 };
    e->dx = 0;
    switch (e->scancode) {
    case 0xE038:
        ralt = e->pressed;
        if (e->pressed ? kbd_lay[l].altgr && !m.ctrl && !fake : fake) { fake = e->pressed; return 1; }
        return 0;
    case 0x38: if (e->pressed && !lalt) combo = m.shift && !m.ctrl; lalt = e->pressed; if (!lalt && combo) { combo = 0; step(1); } return 0;
    case 0x2A: case 0x36: if (e->pressed && !m.shift) combo = lalt && !m.ctrl; if (!e->pressed && combo) { combo = 0; step(1); } return 0;
    case 0xE05B: case 0xE05C: win = e->pressed; combo = 0; return 0;
    }
    if (e->pressed) combo = 0;
    if (e->scancode == 0x39 && win) {                               /* Win+Space */
        if (e->pressed) step(m.shift ? -1 : 1);
        e->vk = 0xFF; e->ch = 0;                                    /* (not a key for anyone, but the Windows key was not pressed alone) */
        return 0;
    }
    k = key_of_sc(e->scancode);
    if (k < 0) { if (e->vk == 0x6E && e->ch) e->ch = kbd_lay[l].dec; if (e->scancode != 0x39 || !e->pressed) return 0; }
    else e->vk = (u16)vk_of(l, k);
    if (!e->pressed) { e->ch = 0; return 0; }
    if (ralt && fake) m.ctrl = m.alt = 1;
    /* .ch: the character without Ctrl (what the console makes of it: input_push) */
    kmods_t plain = m;
    if (m.ctrl && !m.alt) plain.ctrl = 0;
    u16 out[4];
    int n = chars(k >= 0 ? key_char(l, k, plain) : ' ', &dead, out);
    e->ch = n > 0 ? out[0] : 0;
    e->dx = n > 1 ? out[1] : 0;
    return 0;
}

/* ---- the lists in the registry ---- */
static u32 hex(const wchar *s) { u32 v = 0; for (int i = 0; i < 8 && s[i]; i++) { int c = s[i] | 32; if (c >= '0' && c <= '9') v = v * 16 + (u32)(c - '0'); else if (c >= 'a' && c <= 'f') v = v * 16 + (u32)(c - 'a' + 10); else break; } return v; }
static void widen(wchar *d, const char *s) { while ((*d++ = (u8)*s++) != 0) { } }
static void use(const int *lay, int n, int cur)
{
    u64 f = spin_lock_irqsave(&lk);
    K.cur = 0;
    for (int i = 0; i < n; i++) K.lay[i] = lay[i];
    K.n = n; K.cur = cur < n ? cur : 0;
    spin_unlock_irqrestore(&lk, f);
    changed();
}
static int add(int *lay, int n, int l) { for (int i = 0; i < n; i++) if (lay[i] == l) return n; if (l >= 0 && n < MAXL) lay[n++] = l; return n; }
static int signin_list(int *lay)                                     /* "00000407 00000409": the last one used first */
{
    wchar t[MAXL * 9 + 1];
    u32 type, sz = sizeof t - 2;
    int n = 0;
    memset(t, 0, sizeof t);
    if (!cm_kget(SIGNIN_KEY, "SignIn", &type, t, &sz) && type == 1) for (int i = 0; i + 8 <= (int)(sz / 2); i += 9) n = add(lay, n, by_klid(hex(t + i)));
    return n;
}
static void signin_save(const int *lay, int n)
{
    char b[MAXL * 9 + 1];
    wchar w[MAXL * 9 + 1];
    int k = 0;
    b[0] = 0;
    for (int i = 0; i < n; i++) k += fmt_snprintf(b + k, sizeof b - (size_t)k, "%s%08X", i ? " " : "", kbd_lay[lay[i]].klid);
    widen(w, b);
    cm_kset(SIGNIN_KEY, "SignIn", 1, w, (u32)(k + 1) * 2);
}
static void preload_save(const char *sid, const int *lay, int n)
{
    char p[200], v[4], b[12];
    wchar w[12];
    fmt_snprintf(p, sizeof p, "USER\\%s\\Keyboard Layout\\Preload", sid);
    for (int i = 0; i < MAXL; i++) {
        fmt_snprintf(v, sizeof v, "%d", i + 1);
        if (i >= n) { cm_kdel(p, v); continue; }
        fmt_snprintf(b, sizeof b, "%08X", kbd_lay[lay[i]].klid);
        widen(w, b);
        cm_kset(p, v, 1, w, 18);
    }
}
static void remember(void)                                           /* the user's layouts, the active one first, go to the sign-in screen's list */
{
    int lay[MAXL], old[MAXL], n = add(lay, 0, active()), m = signin_list(old);
    for (int i = 0; i < K.n; i++) n = add(lay, n, K.lay[i]);
    for (int i = 0; i < m; i++) n = add(lay, n, old[i]);
    signin_save(lay, n);
}
static void session(const char *sid)
{
    char p[200], v[4];
    wchar w[16];
    int lay[MAXL], n = 0;
    if (!sid) { n = signin_list(lay); user_sid[0] = 0; if (n) use(lay, n, 0); return; }
    strncpy(user_sid, sid, sizeof user_sid - 1);
    fmt_snprintf(p, sizeof p, "USER\\%s\\Keyboard Layout\\Preload", sid);
    for (int i = 1; i <= MAXL; i++) {
        u32 type, sz = sizeof w - 2;
        memset(w, 0, sizeof w);
        fmt_snprintf(v, sizeof v, "%d", i);
        if (!cm_kget(p, v, &type, w, &sz) && type == 1) n = add(lay, n, by_klid(hex(w)));
    }
    if (!n) {                                                        /* a new account: the ones it was made with */
        n = add(lay, 0, active());
        for (int i = 0; i < K.n; i++) n = add(lay, n, K.lay[i]);
        if (kbd_lay[lay[0]].klid != 0x409) n = add(lay, n, 0);
        preload_save(sid, lay, n);
    }
    use(lay, n, 0);
    remember();
    klog("keyboard", "layouts of the user: %d, active %s\n", n, kbd_lay[active()].name);
}
/* the first-start screen: any layout, not only the installed ones */
void kbd_browse(int by)
{
    int l = active();
    do l = (l + N(kbd_lay) + by) % N(kbd_lay); while (kbd_lay[l].klid == 0x412 || kbd_lay[l].klid == 0x804 || kbd_lay[l].klid == 0x404);
    int lay[2], n = add(lay, 0, l);
    n = add(lay, n, 0);
    use(lay, n, 0);
    signin_save(lay, n);
}
void kbd_settings_loaded(void)                                       /* src/cm.c: the registry's files are read */
{
    int lay[MAXL], n = signin_list(lay);
    if (n) use(lay, n, 0);
}

/* ---- the system call ---- */
static u64 k_kbd(u64 op, u64 a, u64 b, u64 c, u64 d, u64 e_)
{
    (void)d; (void)e_;
    int l;
    switch (op) {
    case KB_GET: return hkl_of(active());
    case KB_LIST: {
        u32 v[MAXL];
        int n = K.n;
        for (int i = 0; i < n; i++) v[i] = hkl_of(K.lay[(K.cur + i) % n]);
        if (a && b && copy_to_user((void *)a, v, (size_t)((u64)n < b ? (u64)n : b) * 4)) return 0;
        return (u64)n;
    }
    case KB_ACTIVATE: {
        u32 was = hkl_of(active());
        if (wm_secure_active()) return 0;                            /* not under the hands of someone typing a password */
        if (a <= 1) { step(a ? 1 : -1); changed(); return was; }
        for (int i = 0; i < K.n; i++) if (hkl_of(K.lay[i]) == (u32)a || (kbd_lay[K.lay[i]].klid & 0xFFFF) == (u32)a) { if (K.cur != i) { K.cur = i; changed(); } return was; }
        return 0;
    }
    case KB_KNOWN: {
        if (a >= (u64)N(kbd_lay)) return 0;
        kb_info i;
        memset(&i, 0, sizeof i);
        i.klid = kbd_lay[a].klid; i.hkl = hkl_of((int)a); i.rtl = kbd_lay[a].rtl;
        strncpy(i.name, kbd_lay[a].name, sizeof i.name - 1);
        return !copy_to_user((void *)b, &i, sizeof i);
    }
    case KB_SETLIST: {
        u32 v[MAXL];
        int lay[MAXL], n = 0;
        if (!b || b > MAXL || copy_from_user(v, (void *)a, (size_t)b * 4)) return 87;
        if (wm_secure_active()) return 5;
        for (int i = 0; i < (int)b; i++) n = add(lay, n, by_klid(v[i]));
        if (!n) return 87;
        use(lay, n, 0);
        if (user_sid[0]) preload_save(user_sid, lay, n);
        remember();
        return 0;
    }
    case KB_LOAD: {
        if ((l = by_klid((u32)a)) < 0) return 0;
        u64 f = spin_lock_irqsave(&lk);
        K.n = add(K.lay, K.n, l);
        spin_unlock_irqrestore(&lk, f);
        return hkl_of(l);
    }
    case KB_UNLOAD: {
        int lay[MAXL], n = 0, cur = 0;
        for (int i = 0; i < K.n; i++) { if (hkl_of(K.lay[i]) == (u32)a) continue; if (i == K.cur) cur = n; lay[n++] = K.lay[i]; }
        if (!n || n == K.n || wm_secure_active()) return 0;
        use(lay, n, cur);
        return 1;
    }
    case KB_KLID: return (l = by_hkl((u32)a)) < 0 ? 0 : kbd_lay[l].klid;
    case KB_TOUNICODE: {
        kb_key k;
        if (copy_from_user(&k, (void *)a, sizeof k) || (l = by_hkl(k.hkl)) < 0) return 0;
        static struct { u32 tid; u16 dead; } st[16];                 /* a dead key waits per thread */
        static u32 turn;
        u32 tid = current_tid();
        int s = -1;
        for (int i = 0; i < 16; i++) if (st[i].tid == tid) s = i;
        u16 dead = s >= 0 ? st[s].dead : 0;
        int n = to_unicode(l, k.vk, k.sc, (kmods_t){ k.shift, k.caps, k.ctrl, k.alt }, &dead, k.out);
        if (!(k.flags & 4)) { if (s < 0 && dead) s = (int)(turn++ % 16); if (s >= 0) { st[s].dead = dead; st[s].tid = tid; } }
        if (n && copy_to_user((void *)a, &k, sizeof k)) return 0;
        return (u64)(s64)n;
    }
    case KB_MAP: {
        int k;
        if ((l = by_hkl((u32)c)) < 0) return 0;
        if (b == 1 || b == 3) return (k = key_of_sc((u32)a)) < 0 ? 0 : vk_of(l, k);
        if ((k = key_of_vk(l, (u32)a)) < 0) return 0;
        if (b != 2) return kbd_sc[k];
        u16 ch = kbd_lay[l].key[0][k];
        if (a >= 'A' && a <= 'Z') return a;
        return ch >= 0xE100 && ch < 0xE100 + KBD_NDEAD ? 0x80000000u | kbd_dead[ch - 0xE100].alone : up(ch);
    }
    case KB_SCAN:
        if ((l = by_hkl((u32)b)) < 0 || !a) return 0xFFFF;
        for (int lv = 0; lv < 4; lv++) for (int k = 0; k < KBD_KEYS; k++) if (kbd_lay[l].key[lv][k] == a) return vk_of(l, k) | (lv == 1 ? 0x100u : lv == 2 ? 0x600u : lv == 3 ? 0x700u : 0);
        if (a == ' ' || a == 8 || a == 9 || a == 13 || a == 27) return a;
        return a >= 1 && a <= 26 ? (a + 64) | 0x200 : 0xFFFF;
    }
    return 0;
}

static void keyboard_cmd(const char *args)                           /* keyboard [klid ...] */
{
    int lay[MAXL], n = 0;
    while (*args) {
        while (*args == ' ') args++;
        wchar w[9];
        int k = 0;
        while (*args && *args != ' ') { if (k < 8) w[k++] = (u8)*args; args++; }
        w[k] = 0;
        if (k) { int l = by_klid(hex(w)); if (l < 0) kprintf("keyboard: no layout %x\n", hex(w)); else n = add(lay, n, l); }
    }
    if (n) { use(lay, n, 0); if (user_sid[0]) preload_save(user_sid, lay, n); remember(); }
    for (int i = 0; i < K.n; i++) kprintf("%s %08X %s\n", i == K.cur ? "*" : " ", kbd_lay[K.lay[i]].klid, kbd_lay[K.lay[i]].name);
}
static int kbd_layout_init(void)
{
    input_layout_hook = kbd_key;
    se_session_hook = session;
    ksyscall_register(NLS_KBD_SYS, (ksyscall_fn)(void *)k_kbd);
    kapi_shell_command("keyboard", "the keyboard layouts: keyboard [00000407 00000409 ...], the first one is used", keyboard_cmd);
    return 0;
}
static driver_t kbd_driver = { "keyboard layouts", kbd_layout_init, NULL };
KAPI_DRIVER(kbd_driver);
