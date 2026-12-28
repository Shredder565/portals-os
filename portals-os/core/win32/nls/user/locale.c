/*
 * locale.c - kernel32's languages and regions: 32 locales with the data of the CLDR (../localedata.inc). Other names of a
 * known language ("de-LU") get that language's first region; unknown languages do not exist.
 *
 * The user's locale and the formats changed by the user are in HKEY_CURRENT_USER\Control Panel\International as on
 * Windows (LocaleName, sShortDate, sDecimal ...); PortalsSetUserLocale (Settings, the first start) writes them all. The
 * language of programs (GetUserDefaultUILanguage, the resources FindResource takes) is the locale's language as well.
 * The machine's locale is en-US; the ANSI code page is UTF-8 for every locale (GetLocaleInfo still names the classic
 * one). Only the Gregorian calendar; dates in Arabic are written with the digits 0-9.
 */
#include "nls.h"
#include "../localedata.inc"
#define N(a) ((int)(sizeof(a) / sizeof(a)[0]))
#define E_PARAM 87
#define E_SMALL 122
#define E_FLAGS 1004
typedef struct { u16 y, mo, wd, d, h, mi, s, ms; } systime;

/* ---- the user's settings ---- */
static const struct { const char *name; u32 type; } over[] = {
    { "sLanguage", 0x3 }, { "iCountry", 0x5 }, { "sList", 0xC }, { "iMeasure", 0xD }, { "sDecimal", 0xE }, { "sThousand", 0xF }, { "sGrouping", 0x10 }, { "iDigits", 0x11 },
    { "iLZero", 0x12 }, { "sNativeDigits", 0x13 }, { "sCurrency", 0x14 }, { "sMonDecimalSep", 0x16 }, { "sMonThousandSep", 0x17 }, { "sMonGrouping", 0x18 }, { "iCurrDigits", 0x19 },
    { "iCurrency", 0x1B }, { "iNegCurr", 0x1C }, { "sDate", 0x1D }, { "sTime", 0x1E }, { "sShortDate", 0x1F }, { "sLongDate", 0x20 }, { "iDate", 0x21 }, { "iTime", 0x23 },
    { "iTLZero", 0x25 }, { "s1159", 0x28 }, { "s2359", 0x29 }, { "sPositiveSign", 0x50 }, { "sNegativeSign", 0x51 }, { "sShortTime", 0x79 }, { "sTimeFormat", 0x1003 },
    { "sYearMonth", 0x1006 }, { "iCalendarType", 0x1009 }, { "iFirstDayOfWeek", 0x100C }, { "iFirstWeekOfYear", 0x100D }, { "iNegNumber", 0x1010 }, { "NumShape", 0x1014 },
};
static struct { int i; u32 at; char v[N(over)][80]; u8 have[N(over)]; } mine;
static ulock_t lk;
typedef u32 (WINAPI *open_fn)(void *, const wchar *, u32, u32, void **);
typedef u32 (WINAPI *query_fn)(void *, const wchar *, u32 *, u32 *, void *, u32 *);
typedef u32 (WINAPI *set_fn)(void *, const wchar *, u32, u32, const void *, u32);
typedef u32 (WINAPI *close_fn)(void *);
static void *reg(const char *n) { return find_export(find_dll("advapi32.dll"), n); }
static void widen(wchar *d, const char *s) { while ((*d++ = (u8)*s++) != 0) { } }
#define HKCU ((void *)(u64)(s64)(s32)0x80000001)
static const char intl_key[] = "Control Panel\\International";
static void *intl_open(u32 sam) { wchar k[40]; void *h = NULL; widen(k, intl_key); return ((open_fn)reg("RegOpenKeyExW"))(HKCU, k, 0, sam, &h) ? NULL : h; }
static int read_sz(void *h, const char *name, char *o, int max)
{
    wchar n[32], v[80];
    u32 t = 0, cb = sizeof v - 2;
    widen(n, name);
    if (((query_fn)reg("RegQueryValueExW"))(h, n, NULL, &t, v, &cb) || t != 1) return 0;
    v[cb / 2] = 0;
    o[utf16_to_utf8(v, wcslen(v), o, (size_t)max - 1)] = 0;
    return 1;
}
static int find_name(const char *s) { for (int i = 0; i < N(locales); i++) { const char *a = locales[i].name, *b = s; while (*a && (*a | 32) == (*b | 32)) { a++; b++; } if (!*a && !*b) return i; } return -1; }
static const char *value_of(int i, u32 type)
{
    const char *p = locales[i].v;
    for (int k = 0; k < N(loc_types); k++, p += strlen(p) + 1) if (loc_types[k] == type) return p;
    return NULL;
}
static void mine_read(void)                                          /* (locked) */
{
    u32 now = (u32)tick_ms();
    if (mine.at && now - mine.at < 1000) return;
    char nm[80];
    void *h = intl_open(1);
    mine.i = 0;
    memset(mine.have, 0, sizeof mine.have);
    if (h) {
        if (read_sz(h, "LocaleName", nm, sizeof nm)) { int i = find_name(nm); if (i >= 0) mine.i = i; }
        for (int k = 0; k < N(over); k++) mine.have[k] = (u8)read_sz(h, over[k].name, mine.v[k], sizeof mine.v[k]);
        ((close_fn)reg("RegCloseKey"))(h);
    }
    mine.at = now ? now : 1;
}
static int my_index(void) { ulock(&lk); mine_read(); int i = mine.i; uunlock(&lk); return i; }

/* ---- names and numbers ---- */
const char *nls_lang(const nls_loc *l) { return l->inv ? "en" : locales[l->i].name; }
u32 nls_codepage(const nls_loc *l) { return l->inv ? 1252 : (u32)strtol(value_of(l->i, 0x1004), NULL, 10); }
static int lang_len(const char *n) { int k = 0; while (n[k] && n[k] != '-') k++; return k; }
static int first_of(const char *lang, int n)                         /* the first locale of a language */
{
    if (n == 2 && (lang[0] | 32) == 'n' && (lang[1] | 32) == 'o') lang = "nb";
    for (int i = 0; i < N(locales); i++) if (lang_len(locales[i].name) == n && (locales[i].name[0] | 32) == (lang[0] | 32) && (locales[i].name[1] | 32) == (lang[1] | 32)) return i;
    return -1;
}
/* 1 found as it is, 2 the language is known but not this region */
static int find8(const char *s, nls_loc *l)
{
    memset(l, 0, sizeof *l);
    if (!*s) { l->inv = 1; return 1; }
    char b[16];
    int k = 0;
    for (; s[k] && k < 15 && s[k] != '_'; k++) b[k] = s[k];           /* ("de-DE_phoneb": the sort order is not looked at) */
    if (s[k] && s[k] != '_') return 0;
    b[k] = 0;
    if ((l->i = find_name(b)) >= 0) return 1;
    int n = lang_len(b);
    l->i = first_of(b, n);
    if (l->i < 0) return 0;
    l->neutral = 1;
    if (!b[n]) return 1;
    char *r = b + n + 1;
    int hant = (r[0] | 32) == 'h' && (r[1] | 32) == 'a' && (r[2] | 32) == 'n' && (r[3] | 32) == 't', hans = (r[0] | 32) == 'h' && (r[1] | 32) == 'a' && (r[2] | 32) == 'n' && (r[3] | 32) == 's';
    if ((hant || hans) && (b[0] | 32) == 'z') { l->i = find_name(hant ? "zh-TW" : "zh-CN"); l->neutral = !r[4]; return 1; }
    l->neutral = 0;
    return 2;
}
int nls_find(const wchar *name, nls_loc *l)
{
    if (!name) { memset(l, 0, sizeof *l); l->i = my_index(); l->user = 1; return 1; }        /* LOCALE_NAME_USER_DEFAULT */
    char b[90];
    int k = 0;
    for (; name[k]; k++) { if (k == 84 || name[k] >= 0x80) return 0; b[k] = (char)name[k]; }
    b[k] = 0;
    if (!strcmp(b, "!x-sys-default-locale")) { memset(l, 0, sizeof *l); return 1; }
    int r = find8(b, l);
    if (r && !l->inv && !l->neutral && l->i == my_index() && r == 1) l->user = 1;
    return r;
}
int nls_lcid(u32 lcid, nls_loc *l)
{
    lcid &= 0xFFFF;
    memset(l, 0, sizeof *l);
    if (lcid == 0x7F) { l->inv = 1; return 1; }
    if (lcid == 0x800) return 1;
    if (!lcid || lcid == 0x400 || lcid == 0xC00 || lcid == 0x1000 || lcid == 0x1400) { l->i = my_index(); l->user = 1; return 1; }
    for (int i = 0; i < N(locales); i++) if (locales[i].lcid == lcid) { l->i = i; l->user = i == my_index(); return 1; }
    for (int i = 0; i < N(locales); i++) if ((locales[i].lcid & 0x3FF) == (lcid & 0x3FF)) { l->i = i; l->neutral = lcid < 0x400; if (lcid == 0x7C04) { l->i = find_name("zh-TW"); l->neutral = 1; } return lcid < 0x400 || lcid == 0x7C04 ? 1 : 2; }
    return 0;
}
static u32 lcid_of(const nls_loc *l) { return l->inv ? 0x7F : l->neutral ? locales[l->i].lcid == 0x404 ? 0x7C04u : locales[l->i].lcid & 0x3FFu : locales[l->i].lcid; }

/* ---- the values ---- */
static const char *invariant(u32 t)
{
    switch (t) {
    case 0x1: return "007f"; case 0x3: return "IVL"; case 0x7: return "IVC"; case 0x2: case 0x72: case 0x73: return "Invariant Language (Invariant Country)";
    case 0x1001: case 0x4: case 0x6F: return "Invariant Language"; case 0x1002: case 0x6: case 0x8: return "Invariant Country";
    case 0x59: case 0x67: return "iv"; case 0x5A: return "IV"; case 0x68: return "ivc"; case 0x5C: case 0x6D: case 0x7B: return "";
    case 0x14: return "\xC2\xA4"; case 0x15: return "XDR"; case 0x1007: case 0x1008: return "International Monetary Fund";
    case 0x1F: return "MM/dd/yyyy"; case 0x20: return "dddd, dd MMMM yyyy"; case 0x79: return "HH:mm"; case 0x1003: return "HH:mm:ss"; case 0x78: return "MMMM dd"; case 0x1006: return "yyyy MMMM";
    case 0x23: case 0x24: case 0x25: case 0x26: return "1"; case 0xD: return "0";
    }
    return NULL;
}
/* one value as UTF-8 text; b: room for the ones the user changed or that are put together */
static const char *info(const nls_loc *l, u32 type, char b[80])
{
    u32 t = type & 0xFFFFFFF;
    const char *s;
    int genitive = (type & 0x10000000) != 0;
    if (l->user && !(type & 0x80000000u)) {
        int hit = 0;
        ulock(&lk);
        mine_read();
        if (mine.i == l->i) for (int k = 0; k < N(over); k++) if (over[k].type == t && mine.have[k] && t != 3) { strcpy(b, mine.v[k]); hit = 1; }
        uunlock(&lk);
        if (hit) return b;
    }
    if (l->inv && (s = invariant(t)) != NULL) return s;
    if (l->neutral) switch (t) {
        case 0x5C: case 0x7B: { const char *n = locales[l->i].name; if (!strcmp(n, "zh-TW")) return t == 0x5C ? "zh-Hant" : n; if (t == 0x7B) return n; int k = lang_len(n); memcpy(b, n, (size_t)k); b[k] = 0; return b; }
        case 0x1: fmt_snprintf(b, 80, "%04x", lcid_of(l)); return b;
        case 0x71: return "1"; case 0x6D: return "";
        case 0x2: case 0x72: return value_of(l->i, 0x1001);
        case 0x73: return value_of(l->i, 0x4);
    }
    switch (t) {
    case 0x2: t = 0x72; break; case 0x6: t = 0x1002; break; case 0x6F: t = 0x1001; break;              /* "localized": to the display language, English */
    case 0x71: return "0";
    case 0x7A: s = value_of(l->i, 0x67); for (int k = 0; k < 3; k++) b[k] = (char)(s[k] & ~32); b[3] = ' '; b[4] = 0; return b;
    }
    if (genitive && ((t >= 0x38 && t <= 0x4F))) t |= 0x20000;
    return value_of(l->inv ? 0 : l->i, t);
}
static int give(wchar *o, int n, const char *s)
{
    int k = (int)utf8_to_utf16(s, strlen(s), NULL, 0) + 1;
    if (!n) return k;
    if (n < k) return nls_fail(E_SMALL);
    o[utf8_to_utf16(s, strlen(s), o, (size_t)k - 1)] = 0;
    return k;
}
static void font_signature(u32 v[8])                                 /* LOCALESIGNATURE: the Unicode ranges and code pages of the UI fonts */
{
    static const u32 sig[8] = { 0xE0002AFF, 0xC000247B, 0x00000009, 0, 0x000001FF, 0, 0x000001FF, 0 };
    memcpy(v, sig, sizeof sig);
}
static int get_info(const nls_loc *l, u32 type, wchar *o, int n)
{
    char b[80];
    if (n < 0 || (n && !o)) return nls_fail(E_PARAM);
    if ((type & 0xFFFFFFF) == 0x58) { if (!n) return 16; if (n < 16) return nls_fail(E_SMALL); font_signature((u32 *)(void *)o); return 16; }
    const char *s = info(l, type & ~0x60000000u, b);
    if (!s) return nls_fail(E_FLAGS);
    u32 t = type & 0xFFFF;
    if ((type & 0x40000000) && (t == 0x1004 || t == 0xB)) s = "65001";                   /* LOCALE_USE_CP_ACP */
    if (!(type & 0x20000000)) return give(o, n, s);
    char *e;
    u32 v = (u32)strtoul(s, &e, t == 1 || t == 9 ? 16 : 10);
    if (!*s || *e) return nls_fail(E_FLAGS);
    if (!n) return 2;
    if (n < 2) return nls_fail(E_SMALL);
    memcpy(o, &v, 4);
    return 2;
}
#define LOC_NAME(name) nls_loc l; if (!nls_find(name, &l)) return nls_fail(E_PARAM)
#define LOC_ID(id)     nls_loc l; if (!nls_lcid(id, &l)) return nls_fail(E_PARAM)
static int WINAPI GetLocaleInfoEx(const wchar *name, u32 type, wchar *o, int n) { LOC_NAME(name); return get_info(&l, type, o, n); }
static int WINAPI GetLocaleInfoW(u32 id, u32 type, wchar *o, int n) { LOC_ID(id); return get_info(&l, type, o, n); }
int cp_mb_to_wc(u32 cp, const char *s, int n, wchar *out, int outn, int strict);     /* k32x.c */
int cp_wc_to_mb(u32 cp, const wchar *s, int n, char *out, int outn, const char *defc, int *used);
static int to_ansi(const wchar *w, int k, char *o, int n)            /* k characters with the NUL; 0 stays 0 (the error is set) */
{
    if (k <= 0) return 0;
    int need = cp_wc_to_mb(0, w, k, NULL, 0, NULL, NULL);
    if (!n) return need;
    if (n < need) return nls_fail(E_SMALL);
    return cp_wc_to_mb(0, w, k, o, n, NULL, NULL);
}
static wchar *from_ansi(const char *s, int n, int *k)                /* n -1: with the NUL; to be freed */
{
    if (n < 0) n = (int)strlen(s) + 1;
    wchar *w = proc_alloc(((size_t)n + 1) * 2);
    if (!w) { nls_fail(8); return NULL; }
    *k = n ? cp_mb_to_wc(0, s, n, w, n, 0) : 0;
    w[*k] = 0;
    return w;
}
static int WINAPI GetLocaleInfoA(u32 id, u32 type, char *o, int n)
{
    wchar w[200];
    if (n < 0 || (n && !o)) return nls_fail(E_PARAM);
    LOC_ID(id);
    if ((type & 0xFFFFFFF) == 0x58) { if (!n) return 32; if (n < 32) return nls_fail(E_SMALL); return get_info(&l, type, (wchar *)(void *)o, 16) * 2; }
    if (type & 0x20000000) { if (!n) return 4; if (n < 4) return nls_fail(E_SMALL); if (!get_info(&l, type, w, 2)) return 0; memcpy(o, w, 4); return 4; }
    return to_ansi(w, get_info(&l, type, w, 200), o, n);
}
static BOOL store(const char *name, const wchar *v)
{
    void *h = intl_open(2);
    wchar n[32];
    if (!h) return nls_fail(5);
    widen(n, name);
    u32 e = ((set_fn)reg("RegSetValueExW"))(h, n, 0, 1, v, (u32)(wcslen(v) + 1) * 2);
    ((close_fn)reg("RegCloseKey"))(h);
    mine.at = 0;
    return e ? nls_fail(e) : 1;
}
static BOOL WINAPI SetLocaleInfoW(u32 id, u32 type, const wchar *v)
{
    (void)id;                                                        /* (always the user's) */
    if (!v || wcslen(v) > 79) return nls_fail(E_PARAM);
    for (int k = 1; k < N(over); k++) if (over[k].type == (type & 0xFFFFFFF)) return store(over[k].name, v);
    return nls_fail(E_FLAGS);
}
static BOOL WINAPI SetLocaleInfoA(u32 id, u32 type, const char *v) { int k; if (!v) return nls_fail(E_PARAM); wchar *w = from_ansi(v, -1, &k); if (!w) return 0; BOOL r = SetLocaleInfoW(id, type, w); proc_free(w); return r; }
/* for Settings and the first start: the user's locale with all its formats */
static BOOL WINAPI PortalsSetUserLocale(const wchar *name)
{
    nls_loc l;
    if (!name || nls_find(name, &l) != 1 || l.inv || l.neutral) return nls_fail(E_PARAM);
    wchar w[80];
    char b[80];
    l.user = 0;
    widen(w, locales[l.i].name);
    if (!store("LocaleName", w)) return 0;
    fmt_snprintf(b, sizeof b, "%08X", locales[l.i].lcid);
    widen(w, b); store("Locale", w);
    for (int k = 0; k < N(over); k++) { const char *s = info(&l, over[k].type, b); if (s && give(w, 80, s)) store(over[k].name, w); }
    mine.at = 0;
    return 1;
}

static u32 WINAPI GetUserDefaultLCID(void) { return locales[my_index()].lcid; }
static u32 WINAPI GetSystemDefaultLCID(void) { return locales[0].lcid; }
static u16 WINAPI GetUserDefaultLangID(void) { return locales[my_index()].lcid; }
u16 nls_ui_lang(void) { return locales[my_index()].lcid; }           /* rsrc.c */
static u16 WINAPI GetUserDefaultUILanguage(void) { return nls_ui_lang(); }
#define TEB_LOCALE (*(volatile u32 *)(teb() + ON64(0x108, 0xC4)))
static u32 WINAPI GetThreadLocale(void) { u32 v = TEB_LOCALE; return v ? v : GetUserDefaultLCID(); }
static BOOL WINAPI SetThreadLocale(u32 id) { LOC_ID(id); TEB_LOCALE = lcid_of(&l); return 1; }
static u16 WINAPI SetThreadUILanguage(u16 v) { nls_loc l; if (v && nls_lcid(v, &l)) return v; return nls_ui_lang(); }
static int WINAPI GetUserDefaultLocaleName(wchar *o, int n) { return give(o, n, locales[my_index()].name); }
static int WINAPI GetSystemDefaultLocaleName(wchar *o, int n) { return give(o, n, locales[0].name); }
static u32 WINAPI LocaleNameToLCID(const wchar *name, u32 f) { (void)f; LOC_NAME(name); return lcid_of(&l); }
static int WINAPI LCIDToLocaleName(u32 id, wchar *o, int n, u32 f) { char b[80]; (void)f; LOC_ID(id); return give(o, n, info(&l, 0x5C, b)); }
static BOOL WINAPI IsValidLocale(u32 id, u32 f) { nls_loc l; (void)f; return id != 0 && id != 0x400 && id != 0x800 ? nls_lcid(id, &l) == 1 && !l.inv ? 1 : (id & 0xFFFF) == 0x7F : id != 0; }
static BOOL WINAPI IsValidLocaleName(const wchar *n) { nls_loc l; return n && nls_find(n, &l) == 1; }
static u32 WINAPI ConvertDefaultLocale(u32 id) { nls_loc l; return nls_lcid(id, &l) ? l.inv ? 0x7F : locales[l.i].lcid : id; }
static int WINAPI ResolveLocaleName(const wchar *in, wchar *o, int n)
{
    nls_loc l;
    if (!nls_find(in, &l) || l.inv) return give(o, n, "");
    return give(o, n, locales[l.i].name);
}
static BOOL WINAPI EnumSystemLocalesEx(BOOL (WINAPI *cb)(wchar *, u32, sptr), u32 flags, sptr lp, void *r)
{
    if (!cb || r) return nls_fail(E_PARAM);
    wchar w[16];
    for (int i = -1; i < N(locales); i++) {
        if (i < 0) { w[0] = 0; if ((!flags || (flags & 0x21)) && !cb(w, 1, lp)) return 1; continue; }
        if (first_of(locales[i].name, lang_len(locales[i].name)) == i && (!flags || (flags & 0x11))) {      /* the language alone, once */
            int k = lang_len(locales[i].name);
            widen(w, locales[i].name); w[k] = 0;
            if (!cb(w, 0x11, lp)) return 1;
        }
        widen(w, locales[i].name);
        if ((!flags || (flags & 0x21)) && !cb(w, 0x21, lp)) return 1;
    }
    return 1;
}
static BOOL WINAPI EnumSystemLocalesW(BOOL (WINAPI *cb)(wchar *), u32 f) { (void)f; if (!cb) return nls_fail(E_PARAM); for (int i = 0; i < N(locales); i++) { char b[12]; wchar w[12]; fmt_snprintf(b, 12, "%08X", locales[i].lcid); widen(w, b); if (!cb(w)) break; } return 1; }
static BOOL WINAPI EnumSystemLocalesA(BOOL (WINAPI *cb)(char *), u32 f) { (void)f; if (!cb) return nls_fail(E_PARAM); for (int i = 0; i < N(locales); i++) { char b[12]; fmt_snprintf(b, 12, "%08X", locales[i].lcid); if (!cb(b)) break; } return 1; }
static BOOL WINAPI EnumUILanguagesW(BOOL (WINAPI *cb)(wchar *, sptr), u32 f, sptr lp) { if (!cb) return nls_fail(E_PARAM); char b[12]; wchar w[12]; if (f & 8) widen(w, "en-US"); else { fmt_snprintf(b, 12, "%04X", 0x409); widen(w, b); } cb(w, lp); return 1; }
static BOOL WINAPI EnumUILanguagesA(BOOL (WINAPI *cb)(char *, sptr), u32 f, sptr lp) { if (!cb) return nls_fail(E_PARAM); char b[12]; strcpy(b, f & 8 ? "en-US" : "0409"); cb(b, lp); return 1; }
static u32 WINAPI VerLanguageNameW(u32 id, wchar *o, u32 n)
{
    nls_loc l;
    char b[80];
    const char *s = nls_lcid(id, &l) && id ? info(&l, 0x72, b) : "Language Neutral";
    if (n) { int k = (int)utf8_to_utf16(s, strlen(s), o, n - 1); o[k] = 0; }
    return (u32)strlen(s);
}
static u32 WINAPI VerLanguageNameA(u32 id, char *o, u32 n) { wchar w[80]; u32 k = VerLanguageNameW(id, w, 80); if (n) { if (k >= n) k = n - 1; for (u32 i = 0; i < k; i++) o[i] = (char)w[i]; o[k] = 0; } return k; }

/* ---- countries ---- */
static int WINAPI GetUserGeoID(u32 cls) { char b[80]; nls_loc l = { .i = my_index() }; return cls == 16 ? (int)strtol(info(&l, 0x5B, b), NULL, 10) : -1; }
static BOOL WINAPI SetUserGeoID(int id) { (void)id; return 1; }      /* (goes with the locale) */
static int WINAPI GetUserDefaultGeoName(wchar *o, int n) { return give(o, n, value_of(my_index(), 0x5A)); }
static int geo_info(int i, u32 type, wchar *o, int n)
{
    char b[24];
    switch (type) {
    case 1: return give(o, n, value_of(i, 0x5B));                    /* GEO_NATION */
    case 4: case 16: return give(o, n, value_of(i, 0x5A));           /* GEO_ISO2, GEO_NAME */
    case 5: return give(o, n, value_of(i, 0x68));
    case 6: return give(o, n, locales[i].name);
    case 7: fmt_snprintf(b, sizeof b, "%08X", locales[i].lcid); return give(o, n, b);
    case 8: case 9: return give(o, n, value_of(i, 0x1002));
    case 14: return give(o, n, value_of(i, 0x5));                    /* GEO_DIALINGCODE */
    case 13: case 15: return give(o, n, value_of(i, type == 13 ? 0x15 : 0x14));
    }
    return nls_fail(E_PARAM);
}
static int WINAPI GetGeoInfoW(int id, u32 type, wchar *o, int n, u16 lang)
{
    (void)lang;
    for (int i = 0; i < N(locales); i++) if (strtol(value_of(i, 0x5B), NULL, 10) == id) return geo_info(i, type, o, n);
    return nls_fail(E_PARAM);
}
static int WINAPI GetGeoInfoA(int id, u32 type, char *o, int n, u16 lang) { wchar w[100]; return to_ansi(w, GetGeoInfoW(id, type, w, 100, lang), o, n); }
static int WINAPI GetGeoInfoEx(const wchar *name, u32 type, wchar *o, int n)
{
    for (int i = 0; name && i < N(locales); i++) { const char *c = value_of(i, 0x5A); if ((name[0] & ~32) == c[0] && (name[1] & ~32) == c[1] && !name[2]) return geo_info(i, type, o, n); }
    return nls_fail(E_PARAM);
}
static BOOL WINAPI EnumSystemGeoID(u32 cls, int parent, BOOL (WINAPI *cb)(int))
{
    (void)parent;
    if (!cb || cls != 16) return nls_fail(cb ? E_FLAGS : E_PARAM);
    for (int i = 0; i < N(locales); i++) {
        const char *g = value_of(i, 0x5B);
        int seen = 0;
        for (int k = 0; k < i; k++) seen |= !strcmp(value_of(k, 0x5B), g);
        if (!seen && !cb((int)strtol(g, NULL, 10))) break;
    }
    return 1;
}

/* ---- dates and times ---- */
typedef struct { wchar *o; int n, max; } out_t;
static void put(out_t *o, wchar c) { if (o->n < o->max) o->o[o->n] = c; o->n++; }
static void put8(out_t *o, const char *s) { wchar w[82]; int k = (int)utf8_to_utf16(s, strlen(s), w, 80); for (int i = 0; i < k; i++) put(o, w[i]); }
static void putn(out_t *o, u32 v, int w) { char b[16]; fmt_snprintf(b, sizeof b, w > 1 ? "%0*u" : "%*u", w, v); for (char *p = b; *p; p++) put(o, (u8)*p); }
static void picture(const nls_loc *l, u32 keep, const wchar *p, const systime *t, out_t *o, int date)
{
    char b[80];
    int genitive = 0;                                                /* "5 stycznia", but "styczeń 2024": is there a day of the month? */
    if (date) for (const wchar *q = p; *q; ) {
        if (*q == '\'') { q++; while (*q && *q != '\'') q++; if (*q) q++; continue; }
        int k = 1;
        while (q[k] == *q) k++;
        if (*q == 'd' && k <= 2) genitive = 1;
        q += k;
    }
    while (*p) {
        wchar c = *p;
        if (c == '\'') {                                             /* quoted text; '' is one quote */
            p++;
            if (*p == '\'') { put(o, '\''); p++; continue; }
            while (*p) { if (*p == '\'') { if (p[1] == '\'') p++; else break; } put(o, *p); p++; }
            if (*p) p++;
            continue;
        }
        int k = 1;
        while (p[k] == c) k++;
        int known = 1;
        if (date) switch (c) {
            case 'd': if (k <= 2) putn(o, t->d, k); else put8(o, info(l, ((k == 3 ? 0x31u : 0x2Au) + (t->wd + 6) % 7) | keep, b)); break;
            case 'M': if (k <= 2) putn(o, t->mo, k); else put8(o, info(l, ((k == 3 ? 0x44u : 0x38u) + t->mo - 1) | keep | (genitive ? 0x10000000u : 0), b)); break;
            case 'y': if (k <= 2) putn(o, t->y % 100u, k); else putn(o, t->y, k == 3 ? 4 : k > 5 ? 5 : k); break;
            case 'g': put8(o, l->i && !l->inv ? "" : "A.D."); break;
            default: known = 0;
        } else switch (c) {
            case 'h': putn(o, t->h % 12 ? t->h % 12 : 12, k > 1 ? 2 : 1); break;
            case 'H': putn(o, t->h, k > 1 ? 2 : 1); break;
            case 'm': putn(o, t->mi, k > 1 ? 2 : 1); break;
            case 's': putn(o, t->s, k > 1 ? 2 : 1); break;
            case 't': { const char *s = info(l, (t->h < 12 ? 0x28u : 0x29u) | keep, b); if (k > 1) put8(o, s); else { wchar w[80]; if (utf8_to_utf16(s, strlen(s), w, 80)) put(o, w[0]); } break; }
            default: known = 0;
        }
        if (!known) { put(o, c); p++; continue; }
        p += k;
    }
}
static void drop(wchar *f, wchar what)                               /* take the seconds, minutes or the AM/PM out of a picture, with what goes before them */
{
    int q = 0;
    for (int i = 0; f[i]; i++) {
        if (f[i] == '\'') q ^= 1;
        if (q || f[i] != what) continue;
        int e = i, s = i;
        while (f[e] == what) e++;
        if (what == 't' && !s) while (f[e] == ' ' || f[e] == 0xA0 || f[e] == 0x202F) e++;                  /* "tt h:mm" */
        else if (what == 't') while (s && (f[s - 1] == ' ' || f[s - 1] == 0xA0 || f[s - 1] == 0x202F)) s--;
        else while (s && f[s - 1] != 'h' && f[s - 1] != 'H' && f[s - 1] != 'm' && f[s - 1] != 't') s--;
        memmove(f + s, f + e, (wcslen(f + e) + 1) * 2);
        i = s - 1;
    }
}
BOOL WINAPI SystemTimeToFileTime(const void *st, u64 *ft);           /* k32x.c */
void ft_to_st(u64 ft, void *st);
static int days_of(int y, int m) { static const u8 d[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 }; return m == 2 && !(y % 4) && (y % 100 || !(y % 400)) ? 29 : d[m - 1]; }
static int when(const nls_loc *l, u32 flags, const systime *t, const wchar *pic, wchar *o, int n, int date)
{
    systime now;
    if (n < 0 || (n && !o)) return nls_fail(E_PARAM);
    if (pic && (flags & ~0x80000000u & (date ? 0x8Bu : 0xFu)) && date) return nls_fail(E_FLAGS);
    if (date && (((flags & 1) != 0) + ((flags & 2) != 0) + ((flags & 8) != 0) + ((flags & 0x80) != 0)) > 1) return nls_fail(E_FLAGS);
    if (!t) { ((void (WINAPI *)(systime *))find_export(find_dll("kernel32.dll"), "GetLocalTime"))(&now); t = &now; }
    else if (date ? t->y < 1601 || t->mo < 1 || t->mo > 12 || t->d < 1 || t->d > days_of(t->y, t->mo) : t->h > 23 || t->mi > 59 || t->s > 59) return nls_fail(E_PARAM);
    if (date) {                                                      /* the day of the week comes from the date */
        systime u = *t;
        u64 ft;
        u.h = u.mi = u.s = u.ms = 0;
        if (!SystemTimeToFileTime(&u, &ft)) return 0;
        ft_to_st(ft, &now);
        t = &now;
    }
    wchar f[160];
    char b[80];
    u32 keep = flags & 0x80000000u;
    if (!pic) {
        u32 type = date ? flags & 2 ? 0x20 : flags & 8 ? 0x1006 : flags & 0x80 ? 0x78 : 0x1F : 0x1003;
        give(f, 160, info(l, type | keep, b));
        pic = f;
    } else if (!date && (flags & 0xF)) { size_t k = wcslen(pic); if (k > 159) return nls_fail(E_PARAM); memcpy(f, pic, (k + 1) * 2); pic = f; }
    if (!date) {
        if (flags & 3) drop(f, 's');
        if (flags & 1) drop(f, 'm');
        if (flags & 4) drop(f, 't');
        if (flags & 8) { int q = 0; for (int i = 0; f[i]; i++) { if (f[i] == '\'') q ^= 1; if (!q && f[i] == 'h') f[i] = 'H'; } }
    }
    out_t out = { o, 0, n };
    picture(l, keep, pic, t, &out, date);
    put(&out, 0);
    return n && out.n > n ? nls_fail(E_SMALL) : out.n;
}
static int WINAPI GetDateFormatEx(const wchar *nm, u32 f, const systime *t, const wchar *p, wchar *o, int n, const wchar *cal) { (void)cal; LOC_NAME(nm); return when(&l, f, t, p, o, n, 1); }
static int WINAPI GetTimeFormatEx(const wchar *nm, u32 f, const systime *t, const wchar *p, wchar *o, int n) { LOC_NAME(nm); return when(&l, f, t, p, o, n, 0); }
static int WINAPI GetDateFormatW(u32 id, u32 f, const systime *t, const wchar *p, wchar *o, int n) { LOC_ID(id); return when(&l, f, t, p, o, n, 1); }
static int WINAPI GetTimeFormatW(u32 id, u32 f, const systime *t, const wchar *p, wchar *o, int n) { LOC_ID(id); return when(&l, f, t, p, o, n, 0); }
static int when_a(u32 id, u32 f, const systime *t, const char *p, char *o, int n, int date)
{
    wchar w[400], *wp = NULL;
    int k = 0;
    LOC_ID(id);
    if (p && !(wp = from_ansi(p, -1, &k))) return 0;
    k = when(&l, f, t, wp, w, 400, date);
    if (wp) proc_free(wp);
    return to_ansi(w, k, o, n);
}
static int WINAPI GetDateFormatA(u32 id, u32 f, const systime *t, const char *p, char *o, int n) { return when_a(id, f, t, p, o, n, 1); }
static int WINAPI GetTimeFormatA(u32 id, u32 f, const systime *t, const char *p, char *o, int n) { return when_a(id, f, t, p, o, n, 0); }

typedef BOOL (WINAPI *enum_w)(wchar *);
typedef BOOL (WINAPI *enum_ex)(wchar *, u32);
typedef BOOL (WINAPI *enum_exex)(wchar *, u32, s64);
/* the pictures of a locale: kind 0 cb(text), 1 cb(text, calendar), 2 cb(text, calendar, lp) or, for times, cb(text, lp) */
static BOOL pictures(const nls_loc *l, void *cb, const u32 *types, int nt, int kind, s64 lp)
{
    if (!cb) return nls_fail(E_PARAM);
    char seen[4][80];
    for (int i = 0; i < nt; i++) {
        char b[80];
        wchar w[80];
        int dup = 0;
        strcpy(seen[i], info(l, types[i], b));
        for (int k = 0; k < i; k++) dup |= !strcmp(seen[k], seen[i]);
        if (dup || !give(w, 80, seen[i])) continue;
        BOOL go = kind == 0 ? ((enum_w)cb)(w) : kind == 1 ? ((enum_ex)cb)(w, 1) : kind == 2 ? ((enum_exex)cb)(w, 1, lp) : ((BOOL (WINAPI *)(wchar *, s64))cb)(w, lp);
        if (!go) break;
    }
    return 1;
}
static int date_types(u32 f, u32 t[4]) { if (f & 2) { t[0] = 0x20; t[1] = 0x80000020u; } else if (f & 8) { t[0] = 0x1006; t[1] = 0x80001006u; } else if (f & 0x80) { t[0] = t[1] = 0x78; } else { t[0] = 0x1F; t[1] = 0x8000001Fu; } return 2; }
static BOOL WINAPI EnumDateFormatsW(void *cb, u32 id, u32 f) { u32 t[4]; LOC_ID(id); return pictures(&l, cb, t, date_types(f, t), 0, 0); }
static BOOL WINAPI EnumDateFormatsExW(void *cb, u32 id, u32 f) { u32 t[4]; LOC_ID(id); return pictures(&l, cb, t, date_types(f, t), 1, 0); }
static BOOL WINAPI EnumDateFormatsExEx(void *cb, const wchar *nm, u32 f, sptr lp) { u32 t[4]; LOC_NAME(nm); return pictures(&l, cb, t, date_types(f, t), 2, lp); }
static int time_types(u32 f, u32 t[4]) { u32 v = (f & 2) ? 0x79 : 0x1003; t[0] = v; t[1] = 0x80000000u | v; return 2; }
static BOOL WINAPI EnumTimeFormatsW(void *cb, u32 id, u32 f) { u32 t[4]; LOC_ID(id); return pictures(&l, cb, t, time_types(f, t), 0, 0); }
static BOOL WINAPI EnumTimeFormatsEx(void *cb, const wchar *nm, u32 f, sptr lp) { u32 t[4]; LOC_NAME(nm); return pictures(&l, cb, t, time_types(f, t), 3, lp); }

static int cal_info(const nls_loc *l, u32 cal, u32 type, wchar *o, int n, u32 *v)
{
    char b[80];
    const char *s = NULL;
    u32 t = type & 0xFFFF, keep = type & 0x90000000u;
    if (cal != 1 && cal != 2 && cal != 9) return nls_fail(E_PARAM);
    if (t == 1) s = cal == 1 ? "1" : "2";
    else if (t == 2) s = "Gregorian Calendar";
    else if (t == 3) s = "0";                                        /* CAL_IYEAROFFSETRANGE */
    else if (t == 4) s = "A.D.";
    else if (t == 5) s = info(l, 0x1F | keep, b);
    else if (t == 6) s = info(l, 0x20 | keep, b);
    else if (t >= 7 && t <= 0xD) s = info(l, (0x2A + t - 7) | keep, b);
    else if (t >= 0xE && t <= 0x14) s = info(l, (0x31 + t - 0xE) | keep, b);
    else if (t >= 0x15 && t <= 0x20) s = info(l, (0x38 + t - 0x15) | keep, b);
    else if (t >= 0x22 && t <= 0x2D) s = info(l, (0x44 + t - 0x22) | keep, b);
    else if (t == 0x21 || t == 0x2E) s = "";
    else if (t == 0x2F) s = info(l, 0x1006 | keep, b);
    else if (t == 0x30) s = "2049";                                  /* CAL_ITWODIGITYEARMAX */
    else if (t >= 0x31 && t <= 0x37) s = info(l, (0x60 + t - 0x31) | keep, b);
    else if (t == 0x38) s = info(l, 0x78 | keep, b);
    else if (t == 0x39) s = "AD";
    if (!s) return nls_fail(E_FLAGS);
    if (type & 0x20000000) { if (!v) return nls_fail(E_PARAM); *v = (u32)strtoul(s, NULL, 10); return 2; }
    return give(o, n, s);
}
static int WINAPI GetCalendarInfoEx(const wchar *nm, u32 cal, const wchar *r, u32 t, wchar *o, int n, u32 *v) { (void)r; LOC_NAME(nm); return cal_info(&l, cal, t, o, n, v); }
static int WINAPI GetCalendarInfoW(u32 id, u32 cal, u32 t, wchar *o, int n, u32 *v) { LOC_ID(id); return cal_info(&l, cal, t, o, n, v); }
static int WINAPI GetCalendarInfoA(u32 id, u32 cal, u32 t, char *o, int n, u32 *v) { wchar w[100]; LOC_ID(id); int k = cal_info(&l, cal, t, w, 100, v); return t & 0x20000000 ? k * 2 : to_ansi(w, k, o, n); }
static BOOL enum_cal(const nls_loc *l, void *cb, u32 cal, u32 type, int kind, s64 lp)
{
    if (!cb) return nls_fail(E_PARAM);
    if (cal != 0xFFFFFFFF && cal != 1) return nls_fail(E_PARAM);
    wchar w[100];
    if (!cal_info(l, 1, type & ~0x20000000u, w, 100, NULL)) return 0;
    if (kind == 0) ((enum_w)cb)(w); else if (kind == 1) ((enum_ex)cb)(w, 1); else ((BOOL (WINAPI *)(wchar *, u32, wchar *, s64))cb)(w, 1, NULL, lp);
    return 1;
}
static BOOL WINAPI EnumCalendarInfoW(void *cb, u32 id, u32 cal, u32 t) { LOC_ID(id); return enum_cal(&l, cb, cal, t, 0, 0); }
static BOOL WINAPI EnumCalendarInfoExW(void *cb, u32 id, u32 cal, u32 t) { LOC_ID(id); return enum_cal(&l, cb, cal, t, 1, 0); }
static BOOL WINAPI EnumCalendarInfoExEx(void *cb, const wchar *nm, u32 cal, const wchar *r, u32 t, sptr lp) { (void)r; LOC_NAME(nm); return enum_cal(&l, cb, cal, t, 2, lp); }

/* ---- numbers and money ---- */
typedef struct { u32 digits, lzero, group; const wchar *dec, *thou; u32 neg; } numfmt;
typedef struct { u32 digits, lzero, group; const wchar *dec, *thou; u32 neg, pos; const wchar *sym; } curfmt;
static u32 grouping(const char *s) { u32 v = 0; int end = 0; for (; *s; s++) if (*s >= '1' && *s <= '9') v = v * 10 + (u32)(*s - '0'); else if (*s == '0') end = 1; return end || !v ? v : v * 10; }
/* v ("-1234.5") rounded to f's digits, with separators, without the sign -> its negative or -1 */
static int number(const wchar *v, const curfmt *f, out_t *o, int *neg)
{
    if (!v || f->digits > 9 || !f->dec || !f->thou) return nls_fail(E_PARAM);
    *neg = *v == '-';
    if (*neg) v++;
    int len = 0;
    while (v[len] >= '0' && v[len] <= '9') len++;
    if (len > 200 || (v[len] && v[len] != '.')) return nls_fail(E_PARAM);
    char d[220];
    int nd = 1, ip, st = 0, some = 0;
    d[0] = '0';
    for (int i = 0; i < len; i++) d[nd++] = (char)v[i];
    const wchar *fr = v[len] ? v + len + 1 : v + len;
    for (const wchar *q = fr; *q; q++) if (*q < '0' || *q > '9') return nls_fail(E_PARAM);
    for (u32 i = 0; i < f->digits; i++) d[nd++] = *fr ? (char)*fr++ : '0';
    if (*fr >= '5') for (int i = nd - 1; i >= 0; i--) { if (d[i] == '9') d[i] = '0'; else { d[i]++; break; } }
    ip = nd - (int)f->digits;
    for (int i = 0; i < nd; i++) some |= d[i] != '0';
    if (!some) *neg = 0;
    while (st < ip && d[st] == '0') st++;
    if (st == ip && (f->lzero || !f->digits)) st--;
    /* where the separators go: from the right by the digits of group; a 0 at the end: no more after that */
    u8 sep[220];
    memset(sep, 0, sizeof sep);
    int gs[10], ng = 0;
    for (u32 g = f->group; g && ng < 10; g /= 10) gs[ng++] = (int)(g % 10);     /* reversed */
    for (int at = ip, k = ng - 1, w = 0; ng; ) {
        if (k >= 0) w = gs[k--];
        if (!w) break;
        at -= w;
        if (at <= st) break;
        sep[at] = 1;
    }
    for (int i = st; i < ip; i++) { if (sep[i]) for (const wchar *q = f->thou; *q; q++) put(o, *q); put(o, (u8)d[i]); }
    if (f->digits) { for (const wchar *q = f->dec; *q; q++) put(o, *q); for (int i = ip; i < nd; i++) put(o, (u8)d[i]); }
    return 1;
}
/* n the number, - the minus sign, $ the symbol */
static const char *const neg_num[] = { "(n)", "-n", "- n", "n-", "n -" };
static const char *const pos_cur[] = { "$n", "n$", "$ n", "n $" };
static const char *const neg_cur[] = { "($n)", "-$n", "$-n", "$n-", "(n$)", "-n$", "n-$", "n$-", "-n $", "-$ n", "n $-", "$ n-", "$ -n", "n- $", "($ n)", "(n $)" };
static int amount(const nls_loc *l, u32 flags, const wchar *v, const curfmt *own, int money, wchar *o, int n)
{
    if (n < 0 || (n && !o) || (own && flags)) return nls_fail(own && flags ? E_FLAGS : E_PARAM);
    curfmt f;
    wchar s[3][80], minus[80], num[600];
    char b[80];
    u32 keep = flags & 0x80000000u;
#define VAL(t) strtoul(info(l, (t) | keep, b), NULL, 10)
    if (own) f = *own;
    else {
        f.digits = (u32)VAL(money ? 0x19 : 0x11); f.lzero = (u32)VAL(0x12); f.group = grouping(info(l, (money ? 0x18 : 0x10) | keep, b));
        give(s[0], 80, info(l, (money ? 0x16 : 0xE) | keep, b)); give(s[1], 80, info(l, (money ? 0x17 : 0xF) | keep, b)); give(s[2], 80, info(l, 0x14 | keep, b));
        f.dec = s[0]; f.thou = s[1]; f.sym = s[2];
        f.neg = (u32)VAL(money ? 0x1C : 0x1010); f.pos = (u32)VAL(0x1B);
    }
    give(minus, 80, info(l, 0x51 | keep, b));
    if (f.neg >= (money ? 16u : 5u) || (money && (f.pos > 3 || !f.sym))) return nls_fail(E_PARAM);
    out_t t = { num, 0, 599 }, out = { o, 0, n };
    int neg;
    if (!number(v, &f, &t, &neg)) return 0;
    num[t.n] = 0;
    for (const char *p = money ? neg ? neg_cur[f.neg] : pos_cur[f.pos] : neg ? neg_num[f.neg] : "n"; *p; p++) {
        const wchar *q = *p == 'n' ? num : *p == '$' ? f.sym : *p == '-' ? minus : NULL;
        if (!q) put(&out, *p == ' ' && l->i && !own ? 0xA0 : (u8)*p); else while (*q) put(&out, *q++);
    }
    put(&out, 0);
    return n && out.n > n ? nls_fail(E_SMALL) : out.n;
}
static int number_of(const nls_loc *l, u32 fl, const wchar *v, const numfmt *f, wchar *o, int n) { curfmt c; if (f) { memset(&c, 0, sizeof c); memcpy(&c, f, sizeof *f); } return amount(l, fl, v, f ? &c : NULL, 0, o, n); }
static int WINAPI GetNumberFormatEx(const wchar *nm, u32 fl, const wchar *v, const numfmt *f, wchar *o, int n) { LOC_NAME(nm); return number_of(&l, fl, v, f, o, n); }
static int WINAPI GetNumberFormatW(u32 id, u32 fl, const wchar *v, const numfmt *f, wchar *o, int n) { LOC_ID(id); return number_of(&l, fl, v, f, o, n); }
static int WINAPI GetCurrencyFormatEx(const wchar *nm, u32 fl, const wchar *v, const curfmt *f, wchar *o, int n) { LOC_NAME(nm); return amount(&l, fl, v, f, 1, o, n); }
static int WINAPI GetCurrencyFormatW(u32 id, u32 fl, const wchar *v, const curfmt *f, wchar *o, int n) { LOC_ID(id); return amount(&l, fl, v, f, 1, o, n); }
static int amount_a(u32 id, u32 fl, const char *v, const curfmt *f, int money, char *o, int n)       /* the struct with char * in it */
{
    LOC_ID(id);
    if (!v) return nls_fail(E_PARAM);
    wchar w[3][40], val[260], r[700];
    curfmt c;
    if (strlen(v) > 255) return nls_fail(E_PARAM);
    widen(val, v);
    memset(&c, 0, sizeof c);
    if (f) {
        memcpy(&c, f, money ? sizeof *f : sizeof(numfmt));
        const wchar **p[3] = { &c.dec, &c.thou, &c.sym };
        for (int i = 0; i < (money ? 3 : 2); i++) { const char *s = (const char *)*p[i]; if (!s) return nls_fail(E_PARAM); w[i][utf8_to_utf16(s, strlen(s), w[i], 39)] = 0; *p[i] = w[i]; }
    }
    return to_ansi(r, amount(&l, fl, val, f ? &c : NULL, money, r, 700), o, n);
}
static int WINAPI GetNumberFormatA(u32 id, u32 fl, const char *v, const void *f, char *o, int n) { return amount_a(id, fl, v, f, 0, o, n); }
static int WINAPI GetCurrencyFormatA(u32 id, u32 fl, const char *v, const void *f, char *o, int n) { return amount_a(id, fl, v, f, 1, o, n); }

/* ---- character types ---- */
static BOOL WINAPI GetStringTypeW(u32 type, const wchar *s, int n, u16 *o)
{
    if (!s || !o || (type != 1 && type != 2 && type != 4)) return nls_fail(E_PARAM);      /* CT_CTYPE1, 2, 3 */
    if (n < 0) n = (int)wcslen(s) + 1;
    for (int i = 0; i < n; i++) { u16 t[3]; nls_ctype(s[i], t); o[i] = t[type == 4 ? 2 : type - 1]; }
    return 1;
}
static BOOL WINAPI GetStringTypeExW(u32 id, u32 type, const wchar *s, int n, u16 *o) { (void)id; return GetStringTypeW(type, s, n, o); }
static BOOL WINAPI GetStringTypeA(u32 id, u32 type, const char *s, int n, u16 *o)        /* one value for each byte: what is not a character has none */
{
    (void)id;
    if (!s || !o) return nls_fail(E_PARAM);
    if (n < 0) n = (int)strlen(s) + 1;
    for (int i = 0; i < n; ) {
        int k = 1;
        wchar w[2];
        if ((u8)s[i] >= 0xC2) while (k < 4 && i + k < n && ((u8)s[i + k] & 0xC0) == 0x80) k++;
        int c = (int)utf8_to_utf16(s + i, (size_t)k, w, 2);
        u16 v = 0;
        if (c && !GetStringTypeW(type, w, 1, &v)) return 0;
        for (int j = 0; j < k; j++) o[i++] = v;
    }
    return 1;
}
static BOOL WINAPI GetStringTypeExA(u32 id, u32 type, const char *s, int n, u16 *o) { return GetStringTypeA(id, type, s, n, o); }

/* ---- LCMapString, CompareString, FindNLSString ---- */
static wchar kana(wchar c, u32 f)
{
    if ((f & 0x200000) && ((c >= 0x3041 && c <= 0x3096) || c == 0x309D || c == 0x309E)) return c + 0x60;    /* LCMAP_KATAKANA */
    if ((f & 0x100000) && ((c >= 0x30A1 && c <= 0x30F6) || c == 0x30FD || c == 0x30FE)) return c - 0x60;    /* LCMAP_HIRAGANA */
    return c;
}
static const u16 half_kana[] = { 0x3002, 0x300C, 0x300D, 0x3001, 0x30FB, 0x30F2, 0x30A1, 0x30A3, 0x30A5, 0x30A7, 0x30A9, 0x30E3, 0x30E5, 0x30E7, 0x30C3, 0x30FC, 0x30A2, 0x30A4, 0x30A6, 0x30A8, 0x30AA,
    0x30AB, 0x30AD, 0x30AF, 0x30B1, 0x30B3, 0x30B5, 0x30B7, 0x30B9, 0x30BB, 0x30BD, 0x30BF, 0x30C1, 0x30C4, 0x30C6, 0x30C8, 0x30CA, 0x30CB, 0x30CC, 0x30CD, 0x30CE, 0x30CF, 0x30D2, 0x30D5, 0x30D8, 0x30DB,
    0x30DE, 0x30DF, 0x30E0, 0x30E1, 0x30E2, 0x30E4, 0x30E6, 0x30E8, 0x30E9, 0x30EA, 0x30EB, 0x30EC, 0x30ED, 0x30EF, 0x30F3, 0x3099, 0x309A };       /* U+FF61 ... */
static int map(const nls_loc *l, u32 f, const wchar *s, int n, wchar *o, int max)
{
    if (!s || !n || max < 0 || n < -1 || (max && !o)) return nls_fail(E_PARAM);
    if (n < 0) n = (int)wcslen(s) + 1;
    if (f & 0x400) {                                                 /* LCMAP_SORTKEY: max and the result are bytes */
        while (n && !s[n - 1]) n--;
        int k = nls_sortkey(l, f, s, n, (u8 *)o, max);
        return k ? k : nls_fail(E_SMALL);
    }
    if (f & 0x40000) { if (!max) return 4; if (max < 4) return nls_fail(E_SMALL); u32 h = 2166136261u; for (int i = 0; i < n; i++) h = (h ^ nls_upper(s[i])) * 16777619u; memcpy(o, &h, 4); return 4; }      /* LCMAP_HASH */
    if (!(f & 0x7F00B00u) && !(f & 7) && !(f & 0x3000000)) return nls_fail(E_FLAGS);
    const char *lang = nls_lang(l);
    int turkish = (f & 0x1000000) && lang[0] == 't' && lang[1] == 'r', start = 1;
    out_t out = { o, 0, max };
    for (int i = 0; i < n; i++) {
        wchar c = s[i];
        u16 t[3];
        if (f & 6) { nls_ctype(c, t); if ((f & 2) && (t[2] & 1) && c) continue; if ((f & 4) && c && (t[0] & 0x10)) continue; }       /* NORM_IGNORENONSPACE, NORM_IGNORESYMBOLS */
        if ((f & 0x300) == 0x300) { nls_ctype(c, t); wchar x = start ? nls_upper(c) : nls_lower(c); start = !(t[0] & 0x104) && c != '\'' && c != 0x2019; c = x; }      /* title case */
        else if (f & 0x200) c = turkish && c == 'i' ? 0x130 : turkish && c == 0x131 ? 'I' : nls_upper(c);
        else if (f & 0x100) c = turkish && c == 'I' ? 0x131 : turkish && c == 0x130 ? 'i' : nls_lower(c);
        c = kana(c, f);
        if (f & 0x800000) {                                          /* LCMAP_FULLWIDTH */
            if (c == ' ') c = 0x3000;
            else if (c > ' ' && c < 0x7F) c += 0xFEE0;
            else if (c >= 0xFF61 && c <= 0xFF9F) {
                wchar x = half_kana[c - 0xFF61];
                int y = i + 1 < n && (s[i + 1] == 0xFF9E || s[i + 1] == 0xFF9F) ? nls_compose(x, s[i + 1] == 0xFF9E ? 0x3099 : 0x309A) : 0;
                c = y ? (i++, (wchar)y) : x == 0x3099 ? 0x309B : x == 0x309A ? 0x309C : x;
                c = kana(c, f);
            }
        } else if (f & 0x400000) {                                   /* LCMAP_HALFWIDTH */
            if (c == 0x3000) c = ' ';
            else if (c > 0xFF00 && c < 0xFF5F) c -= 0xFEE0;
            else if (c >= 0x3001 && c < 0x3100) {
                wchar d[4];
                int k = nls_normalize(2, &c, 1, d, 4), ok = k > 0;
                wchar h[4];
                for (int j = 0; j < k; j++) { int q = 0; while (q < N(half_kana) && half_kana[q] != d[j]) q++; if (q == N(half_kana)) ok = 0; h[j] = (wchar)(0xFF61 + q); }
                if (ok) { for (int j = 0; j < k - 1; j++) put(&out, h[j]); c = h[k - 1]; }
            }
        }
        if (f & 0x800) c = (wchar)(c >> 8 | c << 8);
        put(&out, c);
    }
    return max && out.n > max ? nls_fail(E_SMALL) : out.n;
}
static int WINAPI LCMapStringEx(const wchar *nm, u32 f, const wchar *s, int n, wchar *o, int max, void *vi, void *r, uptr sh)
{
    (void)vi; (void)r;
    nls_loc l;
    if (sh == 0xFFFFFFFFu && !s) { if (nls_find(nm, &l)) return 1; return nls_fail(E_PARAM); }
    if (!nls_find(nm, &l)) return nls_fail(E_PARAM);
    return map(&l, f, s, n, o, max);
}
static int WINAPI LCMapStringW(u32 id, u32 f, const wchar *s, int n, wchar *o, int max) { LOC_ID(id); return map(&l, f, s, n, o, max); }
static int WINAPI LCMapStringA(u32 id, u32 f, const char *s, int n, char *o, int max)
{
    LOC_ID(id);
    int k;
    if (!s || !n || max < 0) return nls_fail(E_PARAM);
    wchar *w = from_ansi(s, n, &k), *t;
    if (!w) return 0;
    int r = 0;
    if (f & 0x400) r = map(&l, f, w, k, (wchar *)(void *)o, max);
    else if ((t = proc_alloc((size_t)k * 4 + 8)) != NULL) { r = to_ansi(t, map(&l, f & ~0x800u, w, k, t, k * 2 + 4), o, max); proc_free(t); } else nls_fail(8);
    proc_free(w);
    return r;
}
static int compare(const nls_loc *l, u32 f, const wchar *a, int na, const wchar *b, int nb)
{
    if (!a || !b || na < -1 || nb < -1) return nls_fail(E_PARAM);
    if (f & ~0x1803107Fu) return nls_fail(E_FLAGS);
    if (na < 0) na = (int)wcslen(a);
    if (nb < 0) nb = (int)wcslen(b);
    return nls_compare(l, f, a, na, b, nb);
}
static int WINAPI CompareStringEx(const wchar *nm, u32 f, const wchar *a, int na, const wchar *b, int nb, void *vi, void *r, uptr lp) { (void)vi; (void)r; (void)lp; LOC_NAME(nm); return compare(&l, f, a, na, b, nb); }
static int WINAPI CompareStringW(u32 id, u32 f, const wchar *a, int na, const wchar *b, int nb) { LOC_ID(id); return compare(&l, f, a, na, b, nb); }
static int WINAPI CompareStringA(u32 id, u32 f, const char *a, int na, const char *b, int nb)
{
    LOC_ID(id);
    int ka, kb, r = 0;
    if (!a || !b) return nls_fail(E_PARAM);
    if (na < 0) na = (int)strlen(a);
    if (nb < 0) nb = (int)strlen(b);
    wchar *x = from_ansi(a, na, &ka), *y = x ? from_ansi(b, nb, &kb) : NULL;
    if (y) r = compare(&l, f & ~0x40000000u, x, ka, y, kb);          /* (LOCALE_USE_CP_ACP) */
    if (x) proc_free(x);
    if (y) proc_free(y);
    return r;
}
static int find(const nls_loc *l, u32 f, const wchar *s, int n, const wchar *v, int nv, int *found)
{
    if (!s || !v || n < -1 || nv < -1) { nls_fail(E_PARAM); return -1; }
    if (n < 0) n = (int)wcslen(s);
    if (nv < 0) nv = (int)wcslen(v);
    u32 how = f & 0xF00000, cf = f & 0x1803107F;
    TEB_LAST_ERROR(teb()) = 0;
    int plain = 1;
    for (int i = 0; i < nv && plain; i++) if (v[i] < ' ' || v[i] >= 0x7F || v[i] == '-' || v[i] == '\'') plain = 0;
    int back = how == 0x200000 || how == 0x800000;                   /* FIND_ENDSWITH, FIND_FROMEND */
    for (int a = 0; a <= n; a++) {
        int at = back ? n - a : a;
        if (how == 0x100000 && at) break;                            /* FIND_STARTSWITH */
        if (at < n && at && nls_ccc(s[at])) continue;                /* not in the middle of a letter with its marks */
        int best = -1;
        for (int d = 0; d <= nv * 2 + 4 && best < 0; d++) for (int sg = 0; sg < (d ? 2 : 1); sg++) {       /* the found text may be longer or shorter */
            int k = sg ? nv - d : nv + d;
            if (k < 0 || at + k > n || (k == 0) != (nv == 0)) continue;
            if (how == 0x200000 && at + k != n) continue;
            if (at + k < n && s[at + k] >= 0x300 && nls_ccc(s[at + k]) && !(cf & 0x22)) continue;
            if (nls_compare(l, cf, s + at, k, v, nv) == 2) { best = k; break; }
            if (plain && s[at] < 0x7F && nls_upper(s[at]) != nls_upper(v[0])) { d = nv * 2 + 5; break; }
        }
        if (best >= 0) { if (found) *found = best; return at; }
    }
    return -1;
}
static int WINAPI FindNLSStringEx(const wchar *nm, u32 f, const wchar *s, int n, const wchar *v, int nv, int *found, void *vi, void *r, uptr h) { (void)vi; (void)r; (void)h; nls_loc l; if (!nls_find(nm, &l)) { nls_fail(E_PARAM); return -1; } return find(&l, f, s, n, v, nv, found); }
static int WINAPI FindNLSString(u32 id, u32 f, const wchar *s, int n, const wchar *v, int nv, int *found) { nls_loc l; if (!nls_lcid(id, &l)) { nls_fail(E_PARAM); return -1; } return find(&l, f, s, n, v, nv, found); }
static int WINAPI FoldStringW(u32 f, const wchar *s, int n, wchar *o, int max)
{
    if (!s || !n || max < 0) return nls_fail(E_PARAM);
    if (n < 0) n = (int)wcslen(s) + 1;
    wchar *t = proc_alloc(((size_t)n * 6 + 8) * 2);
    if (!t) return nls_fail(8);
    int k = nls_normalize(f & 0x10 ? f & 0x40 ? 6 : 5 : f & 0x40 ? 2 : 1, s, n, t, n * 6 + 8);        /* MAP_FOLDCZONE, MAP_COMPOSITE */
    if (!(f & 0x70)) { memcpy(t, s, (size_t)n * 2); k = n; }
    if (f & 0x80) for (int i = 0; i < k; i++) {                      /* MAP_FOLDDIGITS */
        static const u16 zero[] = { 0x660, 0x6F0, 0x966, 0x9E6, 0xA66, 0xAE6, 0xB66, 0xBE6, 0xC66, 0xCE6, 0xD66, 0xE50, 0xED0, 0xF20, 0xFF10 };
        for (int z = 0; z < N(zero); z++) if (t[i] >= zero[z] && t[i] < zero[z] + 10) { t[i] = (wchar)('0' + t[i] - zero[z]); break; }
    }
    if (max && k <= max) memcpy(o, t, (size_t)k * 2);
    proc_free(t);
    return max && k > max ? nls_fail(E_SMALL) : k;
}
typedef struct { u32 size, version, defined; } nlsver;
static BOOL nls_version(u32 f, nlsver *v) { if (f != 1) return nls_fail(E_FLAGS); if (!v || v->size < 12) return nls_fail(E_SMALL); v->version = 0x000F0000; v->defined = 0x000F0000; if (v->size >= 32) memset(v + 1, 0, 20); return 1; }
static BOOL WINAPI GetNLSVersion(u32 f, u32 id, nlsver *v) { (void)id; return nls_version(f, v); }
static BOOL WINAPI GetNLSVersionEx(u32 f, const wchar *nm, nlsver *v) { (void)nm; return nls_version(f, v); }
static u32 WINAPI IsValidNLSVersion(u32 f, const wchar *nm, const nlsver *v) { (void)nm; return f == 1 && v && v->version == 0x000F0000; }
static BOOL WINAPI IsNLSDefinedString(u32 f, u32 fl, nlsver *v, const wchar *s, int n) { (void)f; (void)fl; (void)v; if (n < 0) n = (int)wcslen(s); for (int i = 0; i < n; i++) { u16 t[3]; if (s[i] >= 0xD800 && s[i] < 0xE000) continue; nls_ctype(s[i], t); if (!(t[0] & 0x200)) return 0; } return 1; }
static BOOL WINAPI IsValidLanguageGroup(u32 g, u32 f) { (void)f; return g >= 1 && g <= 17; }

#define E(f) { #f, (void *)f }
static const export_t nls_exports[] = {
    E(GetLocaleInfoEx), E(GetLocaleInfoW), E(GetLocaleInfoA), E(SetLocaleInfoW), E(SetLocaleInfoA), E(PortalsSetUserLocale), E(GetUserDefaultLCID), E(GetSystemDefaultLCID),
    E(GetUserDefaultLangID), { "GetSystemDefaultLangID", (void *)GetSystemDefaultLCID }, E(GetUserDefaultUILanguage), { "GetThreadUILanguage", (void *)GetUserDefaultUILanguage },
    { "GetSystemDefaultUILanguage", (void *)GetSystemDefaultLCID }, E(GetThreadLocale), E(SetThreadLocale), E(SetThreadUILanguage), E(GetUserDefaultLocaleName), E(GetSystemDefaultLocaleName),
    E(LocaleNameToLCID), E(LCIDToLocaleName), E(IsValidLocale), E(IsValidLocaleName), E(ConvertDefaultLocale), E(ResolveLocaleName), E(EnumSystemLocalesEx), E(EnumSystemLocalesW), E(EnumSystemLocalesA),
    E(EnumUILanguagesW), E(EnumUILanguagesA), E(VerLanguageNameW), E(VerLanguageNameA), E(GetUserGeoID), E(SetUserGeoID), E(GetUserDefaultGeoName), E(GetGeoInfoW), E(GetGeoInfoA), E(GetGeoInfoEx), E(EnumSystemGeoID),
    E(GetDateFormatEx), E(GetDateFormatW), E(GetDateFormatA), E(GetTimeFormatEx), E(GetTimeFormatW), E(GetTimeFormatA), E(EnumDateFormatsW), E(EnumDateFormatsExW), E(EnumDateFormatsExEx),
    E(EnumTimeFormatsW), E(EnumTimeFormatsEx), E(GetCalendarInfoEx), E(GetCalendarInfoW), E(GetCalendarInfoA), E(EnumCalendarInfoW), E(EnumCalendarInfoExW), E(EnumCalendarInfoExEx),
    E(GetNumberFormatEx), E(GetNumberFormatW), E(GetNumberFormatA), E(GetCurrencyFormatEx), E(GetCurrencyFormatW), E(GetCurrencyFormatA), E(GetStringTypeW), E(GetStringTypeExW), E(GetStringTypeA), E(GetStringTypeExA),
    E(LCMapStringEx), E(LCMapStringW), E(LCMapStringA), E(CompareStringEx), E(CompareStringW), E(CompareStringA), E(FindNLSStringEx), E(FindNLSString), E(FoldStringW), E(GetNLSVersion), E(GetNLSVersionEx),
    E(IsValidNLSVersion), E(IsNLSDefinedString), E(IsValidLanguageGroup), { NULL, NULL }
};
USER_DLL(nls, "kernel32.dll", nls_exports);
static const export_t nls_version_dll[] = { E(VerLanguageNameW), E(VerLanguageNameA), { NULL, NULL } };
USER_DLL(nlsver, "version.dll", nls_version_dll);
