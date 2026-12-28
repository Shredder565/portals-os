/*
 * keys.c - user32's keyboard layouts: GetKeyboardLayout, LoadKeyboardLayout, ToUnicodeEx, VkKeyScanEx, MapVirtualKeyEx ...
 * The layouts are in the kernel (kernel/kbd.c); one is active for the whole desktop, threads have none of their own.
 */
#include "../../../src/user/user.h"
#include "../kbd.h"
typedef int BOOL;
typedef u32 DWORD, UINT;
typedef khandle HKL;
USER_SYSCALL(nls_kbd, 0x1E21);
_Static_assert(NLS_KBD_SYS == 0x1E21, "keyboard system call number");
UINT us_map_key(UINT code, UINT type);                               /* win32/gui/user/user32.c */
static HKL hkl(u64 v) { return (HKL)(s64)(s32)(u32)v; }
static u32 num(HKL h) { return (u32)(uptr)h; }
static BOOL fail(DWORD e) { TEB_LAST_ERROR(teb()) = e; return 0; }

static HKL WINAPI GetKeyboardLayout(DWORD tid) { (void)tid; return hkl(KCALL(nls_kbd, KB_GET)); }
static int WINAPI GetKeyboardLayoutList(int n, HKL *l)
{
    u32 v[8];
    int k = (int)KCALL(nls_kbd, KB_LIST, KA(v), 8);
    if (n && l) { if (k > n) k = n; for (int i = 0; i < k; i++) l[i] = hkl(v[i]); }
    return k;
}
static BOOL WINAPI GetKeyboardLayoutNameA(char *o) { if (!o) return fail(87); fmt_snprintf(o, 9, "%08X", (u32)KCALL(nls_kbd, KB_KLID, 0)); return 1; }
static BOOL WINAPI GetKeyboardLayoutNameW(wchar *o) { char b[9]; if (!o || !GetKeyboardLayoutNameA(b)) return fail(87); for (int i = 0; i < 9; i++) o[i] = (u8)b[i]; return 1; }
static HKL WINAPI ActivateKeyboardLayout(HKL h, UINT f) { (void)f; u64 r = KCALL(nls_kbd, KB_ACTIVATE, num(h)); if (!r) fail(87); return r ? hkl(r) : NULL; }
static HKL WINAPI LoadKeyboardLayoutA(const char *s, UINT f)
{
    if (!s) { fail(87); return NULL; }
    u64 h = KCALL(nls_kbd, KB_LOAD, (u32)strtoull(s, NULL, 16));
    if (!h) return hkl(KCALL(nls_kbd, KB_GET));                             /* (Windows gives the default one for a layout it does not have) */
    if (f & 1) KCALL(nls_kbd, KB_ACTIVATE, (u32)h);                         /* KLF_ACTIVATE */
    return hkl(h);
}
static HKL WINAPI LoadKeyboardLayoutW(const wchar *s, UINT f) { char b[9]; int i = 0; if (!s) { fail(87); return NULL; } for (; s[i] && i < 8; i++) b[i] = (char)s[i]; b[i] = 0; return LoadKeyboardLayoutA(b, f); }
static BOOL WINAPI UnloadKeyboardLayout(HKL h) { return KCALL(nls_kbd, KB_UNLOAD, num(h)) ? 1 : fail(87); }

static int WINAPI ToUnicodeEx(UINT vk, UINT sc, const u8 *ks, wchar *o, int n, UINT f, HKL h)
{
    if (!o || n < 1 || !ks || (sc & 0x8000)) return 0;               /* (a key that goes up types nothing) */
    kb_key k = { vk, sc & 0xFF, num(h), f, (ks[0x10] & 0x80) != 0, ks[0x14] & 1, (ks[0x11] & 0x80) != 0, (ks[0x12] & 0x80) != 0, { 0 } };
    int r = (int)KCALL(nls_kbd, KB_TOUNICODE, KA(&k)), m = r < 0 ? 1 : r;
    if (m > n) m = n;
    for (int i = 0; i < m; i++) o[i] = k.out[i];
    if (m < n) o[m] = 0;
    return r < 0 ? r : m;
}
static int WINAPI ToUnicode(UINT vk, UINT sc, const u8 *ks, wchar *o, int n, UINT f) { return ToUnicodeEx(vk, sc, ks, o, n, f, NULL); }
static int WINAPI ToAsciiEx(UINT vk, UINT sc, const u8 *ks, u16 *o, UINT f, HKL h)       /* (the ANSI code page is UTF-8: more than two bytes do not fit) */
{
    wchar w[3];
    char b[8];
    int r = ToUnicodeEx(vk, sc, ks, w, 2, f, h), m = r < 0 ? 1 : r;
    if (!r) return 0;
    int k = (int)utf16_to_utf8(w, (size_t)m, b, 8);
    if (k > 2) return 0;
    *o = (u16)((u8)b[0] | (k > 1 ? (u8)b[1] << 8 : 0));
    return r < 0 ? r : k;
}
static int WINAPI ToAscii(UINT vk, UINT sc, const u8 *ks, u16 *o, UINT f) { return ToAsciiEx(vk, sc, ks, o, f, NULL); }

static short WINAPI VkKeyScanExW(wchar c, HKL h) { return (short)KCALL(nls_kbd, KB_SCAN, c, num(h)); }
static short WINAPI VkKeyScanW(wchar c) { return VkKeyScanExW(c, NULL); }
static short WINAPI VkKeyScanA(char c) { return (u8)c < 0x80 ? VkKeyScanW((u8)c) : -1; }
static short WINAPI VkKeyScanExA(char c, HKL h) { return (u8)c < 0x80 ? VkKeyScanExW((u8)c, h) : -1; }
static UINT WINAPI MapVirtualKeyExW(UINT code, UINT type, HKL h)
{
    if (type <= 4 && !(type & 1 && code > 0xFF)) { UINT r = (UINT)KCALL(nls_kbd, KB_MAP, code, type, num(h)); if (r) return r; }
    return us_map_key(code, type);
}
static UINT WINAPI MapVirtualKeyW(UINT code, UINT type) { return MapVirtualKeyExW(code, type, NULL); }

static int WINAPI GetKeyNameTextW(s32 lp, wchar *o, int n)
{
    static const struct { u16 sc; const char *t; } names[] = { { 0x01, "Esc" }, { 0x0E, "Backspace" }, { 0x0F, "Tab" }, { 0x1C, "Enter" }, { 0x1D, "Ctrl" }, { 0x2A, "Shift" }, { 0x36, "Right Shift" }, { 0x37, "Num *" }, { 0x38, "Alt" },
        { 0x39, "Space" }, { 0x3A, "Caps Lock" }, { 0x45, "Pause" }, { 0x46, "Scroll Lock" }, { 0x47, "Num 7" }, { 0x48, "Num 8" }, { 0x49, "Num 9" }, { 0x4A, "Num -" }, { 0x4B, "Num 4" }, { 0x4C, "Num 5" }, { 0x4D, "Num 6" }, { 0x4E, "Num +" },
        { 0x4F, "Num 1" }, { 0x50, "Num 2" }, { 0x51, "Num 3" }, { 0x52, "Num 0" }, { 0x53, "Num Del" }, { 0x57, "F11" }, { 0x58, "F12" }, { 0x11C, "Num Enter" }, { 0x11D, "Right Ctrl" }, { 0x135, "Num /" }, { 0x137, "Prnt Scrn" }, { 0x138, "Right Alt" },
        { 0x145, "Num Lock" }, { 0x146, "Break" }, { 0x147, "Home" }, { 0x148, "Up" }, { 0x149, "Page Up" }, { 0x14B, "Left" }, { 0x14D, "Right" }, { 0x14F, "End" }, { 0x150, "Down" }, { 0x151, "Page Down" }, { 0x152, "Insert" }, { 0x153, "Delete" },
        { 0x15B, "Left Windows" }, { 0x15C, "Right Windows" }, { 0x15D, "Application" } };
    u32 sc = (u32)(lp >> 16) & 0x1FF;
    if ((lp & 1 << 25) && (sc == 0x36 || sc == 0x11D || sc == 0x138)) sc = sc == 0x36 ? 0x2A : sc & 0xFF;        /* left or right does not matter */
    char b[24];
    int k = 0;
    b[0] = 0;
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) if (names[i].sc == sc) strcpy(b, names[i].t);
    if (sc >= 0x3B && sc <= 0x44) fmt_snprintf(b, sizeof b, "F%d", (int)sc - 0x3A);
    if (!o || n < 1) return fail(87);
    if (!b[0]) { UINT vk = MapVirtualKeyW(sc, 1), c = vk && sc < 0x100 ? MapVirtualKeyW(vk, 2) & 0xFFFF : 0; if (c && n > 1) o[k++] = (wchar)c; }
    else for (; b[k] && k < n - 1; k++) o[k] = (u8)b[k];
    o[k] = 0;
    return k;
}
static int WINAPI GetKeyNameTextA(s32 lp, char *o, int n) { wchar w[32]; int k = GetKeyNameTextW(lp, w, 32); if (!o || n < 1) return fail(87); k = (int)utf16_to_utf8(w, (size_t)k, o, (size_t)n - 1); o[k] = 0; return k; }
static int WINAPI GetKeyboardType(int t) { return t == 0 ? 4 : t == 1 ? 0 : t == 2 ? 12 : 0; }      /* 101/102 keys, 12 function keys */
/* for Settings: the layouts there are (index from 0), and the user's list */
static BOOL WINAPI PortalsKeyboardKnown(u32 i, kb_info *o) { return (BOOL)KCALL(nls_kbd, KB_KNOWN, i, KA(o)); }
static DWORD WINAPI PortalsKeyboardSet(const u32 *klid, u32 n) { return (DWORD)KCALL(nls_kbd, KB_SETLIST, KA(klid), n); }

#define E(f) { #f, (void *)f }
static const export_t keys_exports[] = {
    E(GetKeyboardLayout), E(GetKeyboardLayoutList), E(GetKeyboardLayoutNameA), E(GetKeyboardLayoutNameW), E(ActivateKeyboardLayout), E(LoadKeyboardLayoutA), E(LoadKeyboardLayoutW), E(UnloadKeyboardLayout),
    E(ToUnicodeEx), E(ToUnicode), E(ToAsciiEx), E(ToAscii), E(VkKeyScanExW), E(VkKeyScanW), E(VkKeyScanA), E(VkKeyScanExA), E(MapVirtualKeyExW), { "MapVirtualKeyExA", (void *)MapVirtualKeyExW },
    E(MapVirtualKeyW), { "MapVirtualKeyA", (void *)MapVirtualKeyW }, E(GetKeyNameTextW), E(GetKeyNameTextA), E(GetKeyboardType), E(PortalsKeyboardKnown), E(PortalsKeyboardSet), { NULL, NULL }
};
USER_DLL(nlskeys, "user32.dll", keys_exports);
