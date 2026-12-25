/* codepage.c - the code pages other than UTF-8 (../codepage.inc, made from Python's codecs): single bytes, and the four of
 * East Asia with one or two (932 Shift-JIS, 936 GBK, 949 Korean, 950 Big5). src/user/k32x.c does the strings. */
#include "nls.h"
#include "../codepage.inc"
#define N(a) ((int)(sizeof(a) / sizeof(a)[0]))
static const struct { u32 cp; const char *name; } names[] = {
    { 65001, "65001 (UTF-8)" }, { 1250, "1250  (ANSI - Central Europe)" }, { 1251, "1251  (ANSI - Cyrillic)" }, { 1252, "1252  (ANSI - Latin I)" }, { 1253, "1253  (ANSI - Greek)" },
    { 1254, "1254  (ANSI - Turkish)" }, { 1255, "1255  (ANSI - Hebrew)" }, { 1256, "1256  (ANSI - Arabic)" }, { 1257, "1257  (ANSI - Baltic)" }, { 1258, "1258  (ANSI/OEM - Viet Nam)" },
    { 874, "874   (ANSI/OEM - Thai)" }, { 437, "437   (OEM - United States)" }, { 720, "720   (Transparent ASMO)" }, { 737, "737   (OEM - Greek 437G)" }, { 775, "775   (OEM - Baltic)" },
    { 850, "850   (OEM - Multilingual Latin I)" }, { 852, "852   (OEM - Latin II)" }, { 855, "855   (OEM - Cyrillic)" }, { 857, "857   (OEM - Turkish)" }, { 858, "858   (OEM - Multilingual Latin I + Euro)" },
    { 862, "862   (OEM - Hebrew)" }, { 866, "866   (OEM - Russian)" }, { 932, "932   (ANSI/OEM - Japanese Shift-JIS)" }, { 936, "936   (ANSI/OEM - Simplified Chinese GBK)" },
    { 949, "949   (ANSI/OEM - Korean)" }, { 950, "950   (ANSI/OEM - Traditional Chinese Big5)" }, { 20127, "20127 (US-ASCII)" }, { 20866, "20866 (Russian - KOI8)" }, { 21866, "21866 (Ukrainian - KOI8-U)" },
    { 28591, "28591 (ISO 8859-1 Latin I)" }, { 28592, "28592 (ISO 8859-2 Central Europe)" }, { 28595, "28595 (ISO 8859-5 Cyrillic)" }, { 28605, "28605 (ISO 8859-15 Latin 9)" }, { 42, "42    (Symbol)" },
};
static const u16 *single_of(u32 cp) { for (int i = 0; i < N(cp_single); i++) if (cp_single[i].cp == cp) return cp_single[i].hi; return NULL; }
typedef struct { const u16 *one; const u8 *lead; const u16 (*two)[191]; } dbcs;
static int dbcs_of(u32 cp, dbcs *d)
{
    switch (cp) {
    case 932: d->one = cp932_single; d->lead = cp932_lead; d->two = cp932_double; return 1;
    case 936: d->one = cp936_single; d->lead = cp936_lead; d->two = cp936_double; return 1;
    case 949: d->one = cp949_single; d->lead = cp949_lead; d->two = cp949_double; return 1;
    case 950: d->one = cp950_single; d->lead = cp950_lead; d->two = cp950_double; return 1;
    }
    return 0;
}
static int lead_row(const dbcs *d, u8 b) { for (int i = 0; d->lead[i]; i++) if (d->lead[i] == b) return i; return -1; }

int nls_cp_known(u32 cp) { dbcs d; return cp == 65001 || cp == 20127 || cp == 42 || single_of(cp) || dbcs_of(cp, &d); }
int nls_cp_max(u32 cp) { dbcs d; return cp == 65001 ? 4 : dbcs_of(cp, &d) ? 2 : 1; }
const char *nls_cp_name(u32 cp) { static char o[24]; for (int i = 0; i < N(names); i++) if (names[i].cp == cp) return names[i].name; fmt_snprintf(o, sizeof o, "%u", cp); return o; }
int nls_cp_lead(u32 cp, u8 b) { return cp == 932 ? (b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC) : (cp == 936 || cp == 949 || cp == 950) && b >= 0x81 && b <= 0xFE; }

int nls_cp_in(u32 cp, const u8 *s, int left, u32 *c)
{
    u8 b = *s;
    *c = b;
    if (cp == 42) { if (b >= 32) *c = 0xF000 + b; return 1; }
    if (b < 0x80) return 1;
    if (cp == 20127) { *c = 0xFFFFFFFF; return 1; }
    const u16 *t = single_of(cp);
    dbcs d;
    if (t) { u16 w = t[b - 0x80]; *c = w ? w : (cp >= 1250 && cp <= 1258) || cp == 874 ? b < 0xA0 ? b : 0xF800u + b : 0xFFFFFFFF; return 1; }       /* (undefined bytes keep a value of their own) */
    if (!dbcs_of(cp, &d)) { *c = 0xFFFFFFFF; return 1; }
    int r = lead_row(&d, b);
    if (r < 0 && !nls_cp_lead(cp, b)) { u16 w = d.one[b - 0x80]; *c = w ? w : 0xFFFFFFFF; return 1; }
    if (left < 2) { *c = 0xFFFFFFFF; return 1; }
    u8 u = s[1];
    u16 w = r >= 0 && u >= 0x40 && u < 0xFF ? d.two[r][u - 0x40] : 0;
    *c = w ? w : 0xFFFFFFFF;
    return w || u >= 0x40 ? 2 : 1;                                   /* a bad pair: do not swallow ASCII like a line end */
}

/* the other way: a table of 64 K pairs of bytes per code page, made when it is first used */
static u16 *back[4];
static ulock_t lk;
static const u16 *back_of(u32 cp, const dbcs *d)
{
    int k = cp == 932 ? 0 : cp == 936 ? 1 : cp == 949 ? 2 : 3;
    u16 *t = __atomic_load_n(&back[k], __ATOMIC_ACQUIRE);
    if (t) return t;
    ulock(&lk);
    if (!back[k] && (t = (u16 *)sys_vm_alloc(0, 65536 * 2, 0x3000, 0x04)) != NULL) {
        for (int r = 0; d->lead[r]; r++) for (int u = 0; u < 191; u++) {
            u16 w = d->two[r][u];
            if (!w) continue;
            u16 v = (u16)(d->lead[r] << 8 | (u + 0x40));
            /* some characters are there twice: in 932 the NEC row 13 goes before the IBM copies; else the first one */
            if (!t[w] || (cp == 932 && t[w] >= 0xED00 && t[w] < 0xF000 && v >= 0xFA00)) t[w] = v;
        }
        for (int b = 0; b < 128; b++) if (d->one[b] && !t[d->one[b]]) t[d->one[b]] = (u16)(b + 0x80);
        __atomic_store_n(&back[k], t, __ATOMIC_RELEASE);
    }
    t = back[k];
    uunlock(&lk);
    return t;
}
int nls_cp_out(u32 cp, wchar c, u8 o[2])
{
    o[0] = (u8)c;
    if (cp == 42) { if (c >= 0xF000 && c <= 0xF0FF) return 1; return c < 256; }
    if (c < 0x80) return 1;
    if (cp == 20127) return 0;
    const u16 *t = single_of(cp);
    dbcs d;
    if (t) {
        for (int i = 0; i < 128; i++) if (t[i] == c) { o[0] = (u8)(i + 0x80); return 1; }
        if (((cp >= 1250 && cp <= 1258) || cp == 874) && ((c < 0xA0 && !t[c - 0x80]) || (c >= 0xF8A0 && c <= 0xF8FF && !t[c - 0xF880]))) return 1;
        return 0;
    }
    if (!dbcs_of(cp, &d)) return 0;
    const u16 *b = back_of(cp, &d);
    u16 v = b ? b[c] : 0;
    if (!v) return 0;
    if (v < 0x100) { o[0] = (u8)v; return 1; }
    o[0] = (u8)(v >> 8); o[1] = (u8)v;
    return 2;
}
static BOOL WINAPI IsDBCSLeadByteEx(u32 cp, u8 b) { return nls_cp_lead(cp, b); }       /* (CP_ACP is UTF-8 here: no lead bytes) */
static BOOL WINAPI EnumSystemCodePagesW(BOOL (WINAPI *cb)(wchar *), DWORD f)
{
    (void)f;
    if (!cb) return nls_fail(87);
    wchar t[8];
    for (int i = 0; i < N(names) - 1; i++) { char a[8]; int k = fmt_snprintf(a, sizeof a, "%u", names[i].cp); for (int j = 0; j <= k; j++) t[j] = (u8)a[j]; if (!cb(t)) break; }
    return 1;
}
static BOOL WINAPI EnumSystemCodePagesA(BOOL (WINAPI *cb)(char *), DWORD f)
{
    (void)f;
    if (!cb) return nls_fail(87);
    for (int i = 0; i < N(names) - 1; i++) { char a[8]; fmt_snprintf(a, sizeof a, "%u", names[i].cp); if (!cb(a)) break; }
    return 1;
}
#define E(f) { #f, (void *)f }
static const export_t cps[] = { E(IsDBCSLeadByteEx), E(EnumSystemCodePagesW), E(EnumSystemCodePagesA), { NULL, NULL } };
USER_DLL(codepages, "kernel32.dll", cps);
