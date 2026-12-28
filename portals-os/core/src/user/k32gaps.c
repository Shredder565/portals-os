/*
 * k32gaps.c - functions that GUI toolkits (Qt, wxWidgets, SDL) import and the other files do not have: activation contexts,
 * user interface languages, thread information, shell strings, a few C runtime functions.
 */
#include "user.h"
typedef int BOOL;
typedef khandle HANDLE;
static void err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
#define E(n) { #n, (void *)n }
#define S(n, f) { n, (void *)f }

/* ==== activation contexts: every program gets the one version of a DLL there is (comctl32 is version 6 for all), so a
 * context has nothing to choose. They can be made and activated; nothing is found in them. */
static u32 ctx_refs = 1;
#define CTX ((HANDLE)&ctx_refs)
static HANDLE WINAPI CreateActCtxW(const void *a) { if (!a) { err(87); return (HANDLE)-1; } __atomic_add_fetch(&ctx_refs, 1, __ATOMIC_RELAXED); return CTX; }
static BOOL WINAPI ActivateActCtx(HANDLE h, uptr *cookie) { if ((h && h != CTX) || !cookie) { err(87); return 0; } *cookie = 1; return 1; }
static BOOL WINAPI DeactivateActCtx(u32 fl, uptr cookie) { (void)fl; if (cookie != 1) { err(14084); return 0; } return 1; }
static void WINAPI ReleaseActCtx(HANDLE h) { (void)h; }
static BOOL WINAPI GetCurrentActCtx(HANDLE *h) { if (!h) return 0; *h = NULL; return 1; }
static BOOL WINAPI not_in_ctx(void) { err(14007); return 0; }              /* ERROR_SXS_KEY_NOT_FOUND */
static BOOL WINAPI QueryActCtxW(u32 fl, HANDLE h, void *sub, u32 cls, void *b, uptr n, uptr *need) { (void)fl; (void)h; (void)sub; (void)cls; (void)b; (void)n; if (need) *need = 0; err(87); return 0; }

/* ==== the languages of the user interface: the locale's name, one language ======================================= */
static BOOL WINAPI ui_langs(u32 fl, u32 *cnt, wchar *b, u32 *n)
{
    if (!cnt || !n) { err(87); return 0; }
    wchar l[90];
    int (WINAPI *loc)(wchar *, int) = find_export(find_dll("kernel32.dll"), "GetUserDefaultLocaleName");
    u32 k = loc ? (u32)loc(l, 85) : 0;
    if (!k) { static const char en[] = "en-US"; for (k = 0; k < sizeof en; k++) l[k] = (u8)en[k]; }
    if (fl & 4) {                                          /* MUI_LANGUAGE_ID: four hexadecimal digits */
        u32 (WINAPI *lcid)(const wchar *, u32) = find_export(find_dll("kernel32.dll"), "LocaleNameToLCID");
        char h[8];
        fmt_snprintf(h, sizeof h, "%04X", (lcid ? lcid(l, 0) : 0x409) & 0xFFFF);
        for (k = 0; k < 5; k++) l[k] = (u8)h[k];
    }
    l[k++] = 0;                                            /* a list: ends with two zeros */
    *cnt = 1;
    if (!b) { *n = k; return 1; }
    if (*n < k) { *n = k; err(122); return 0; }
    memcpy(b, l, k * 2);
    *n = k;
    return 1;
}
static BOOL WINAPI set_langs(u32 fl, const wchar *b, u32 *n) { (void)fl; (void)b; if (n) *n = 0; return 1; }      /* accepted, none taken over */
static BOOL WINAPI GetProcessGroupAffinity(HANDLE p, u16 *n, u16 *g) { (void)p; if (!n) { err(87); return 0; } if (*n < 1) { *n = 1; err(122); return 0; } *n = 1; g[0] = 0; return 1; }
static BOOL WINAPI SetThreadInformation(HANDLE t, int cls, void *b, u32 n) { (void)t; (void)n; if (!b || cls < 0) { err(87); return 0; } return 1; }        /* memory priority, power throttling: hints */
static BOOL WINAPI IsBadReadPtr(const void *p, uptr n)
{
    const u8 *a = p, *e = a + n;
    if (!n) return 0;
    if (!p || e < a) return 1;
    while (a < e) {
        u8 m[48];
        if (sys_vm_query(KA(a), m) == ~0ull || *(u32 *)(m + 32) != 0x1000 || (*(u32 *)(m + 36) & 0x101) || !*(u32 *)(m + 36)) return 1;
        a = *(u8 **)m + *(u64 *)(m + 24);
    }
    return 0;
}
static BOOL WINAPI IsBadStringPtrA(const char *s, uptr n) { for (u64 i = 0; i < n; i++) { if ((i == 0 || !((uptr)(s + i) & 4095)) && IsBadReadPtr(s + i, 1)) return 1; if (!s[i]) return 0; } return 0; }
static BOOL WINAPI IsBadStringPtrW(const wchar *s, uptr n) { for (u64 i = 0; i < n; i++) { if ((i == 0 || !((uptr)(s + i) & 4095)) && IsBadReadPtr(s + i, 2)) return 1; if (!s[i]) return 0; } return 0; }
static const export_t k32[] = {
    E(CreateActCtxW), S("CreateActCtxA", CreateActCtxW), E(ActivateActCtx), E(DeactivateActCtx), E(ReleaseActCtx), S("AddRefActCtx", ReleaseActCtx), E(GetCurrentActCtx), E(QueryActCtxW), S("FindActCtxSectionStringW", not_in_ctx),
    S("FindActCtxSectionStringA", not_in_ctx), S("FindActCtxSectionGuid", not_in_ctx), S("GetUserPreferredUILanguages", ui_langs), S("GetSystemPreferredUILanguages", ui_langs), S("GetThreadPreferredUILanguages", ui_langs),
    S("SetThreadPreferredUILanguages", set_langs), S("SetProcessPreferredUILanguages", set_langs), E(GetProcessGroupAffinity), E(SetThreadInformation),
    E(IsBadReadPtr), S("IsBadWritePtr", IsBadReadPtr), E(IsBadStringPtrA), E(IsBadStringPtrW), { NULL, NULL }
};
USER_DLL(k32gaps, "kernel32.dll", k32);

/* ==== shlwapi ==================================================================================================== */
static int low(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int WINAPI StrCmpLogicalW(const wchar *a, const wchar *b)           /* numbers by value, the rest without case */
{
    while (*a && *b) {
        if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
            while (*a == '0') a++;
            while (*b == '0') b++;
            int na = 0, nb = 0;
            while (a[na] >= '0' && a[na] <= '9') na++;
            while (b[nb] >= '0' && b[nb] <= '9') nb++;
            if (na != nb) return na < nb ? -1 : 1;
            for (int i = 0; i < na; i++) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
            a += na; b += nb;
            continue;
        }
        const int x = low(*a), y = low(*b);
        if (x != y) return x < y ? -1 : 1;
        a++; b++;
    }
    return *a ? 1 : *b ? -1 : 0;
}
static int spec1(const wchar *n, const wchar *p, const wchar *pe)
{
    for (; p < pe; p++, n++) {
        if (*p == '*') { while (p < pe && *p == '*') p++; if (p == pe) return 1; for (; *n; n++) if (spec1(n, p, pe)) return 1; return 0; }
        if (!*n || (*p != '?' && low(*p) != low(*n))) return 0;
    }
    return !*n;
}
static BOOL WINAPI PathMatchSpecW(const wchar *n, const wchar *s)          /* "*.txt;*.doc" */
{
    if (!n || !s) return 0;
    while (*s) {
        while (*s == ' ') s++;
        const wchar *e = s;
        while (*e && *e != ';') e++;
        if ((e - s == 3 && s[0] == '*' && s[1] == '.' && s[2] == '*') || spec1(n, s, e)) return 1;
        s = *e ? e + 1 : e;
    }
    return 0;
}
static int WINAPI SHAutoComplete(void *h, u32 fl) { (void)h; (void)fl; return (int)0x80004001; }           /* edit fields do not complete names */
/* AssocQueryString: from HKCR, for the command, the program and the type's name */
typedef long (WINAPI *reg_fn)(HANDLE, const wchar *, const wchar *, u32, u32 *, void *, u32 *);
static int hkcr(const wchar *key, const char *sub, wchar *o, u32 n)
{
    reg_fn get = find_export(find_dll("advapi32.dll"), "RegGetValueW");
    wchar k[400];
    u32 i = 0, cb = n * 2;
    for (; key[i] && i < 300; i++) k[i] = key[i];
    for (u32 j = 0; sub[j] && i < 398; j++) k[i++] = (u8)sub[j];
    k[i] = 0;
    return get && get((HANDLE)(unsigned long long)0x80000000u, k, NULL, 6, NULL, o, &cb) == 0 && o[0];       /* RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ */
}
static int WINAPI AssocQueryStringW(u32 fl, int what, const wchar *assoc, const wchar *verb, wchar *out, u32 *n)
{
    (void)fl; (void)verb;
    wchar cls[300], v[600];
    if (!assoc || !n) return (int)0x80070057;
    if (assoc[0] != '.' || !hkcr(assoc, "", cls, 300)) { size_t i = 0; for (; assoc[i] && i < 299; i++) cls[i] = assoc[i]; cls[i] = 0; }
    if (what == 1 || what == 2) {                          /* ASSOCSTR_COMMAND, ASSOCSTR_EXECUTABLE */
        if (!hkcr(cls, "\\shell\\open\\command", v, 600)) return (int)0x80070483;                   /* ERROR_NO_ASSOCIATION */
        if (what == 2) { u32 i = 0, k = 0; if (v[0] == '"') { for (i = 1; v[i] && v[i] != '"'; i++) v[k++] = v[i]; } else while (v[k] && v[k] != ' ') k++; v[k] = 0; }
    } else if (what == 3) { if (!hkcr(cls, "", v, 600)) return (int)0x80070483; }                     /* ASSOCSTR_FRIENDLYDOCNAME */
    else if (what == 15) { if (!hkcr(cls, "\\DefaultIcon", v, 600)) return (int)0x80070483; }         /* ASSOCSTR_DEFAULTICON */
    else return (int)0x80070483;
    const u32 l = (u32)wcslen(v) + 1;
    if (!out) { *n = l; return 1; }
    if (*n < l) { *n = l; return (int)0x80004003; }
    memcpy(out, v, l * 2);
    *n = l;
    return 0;
}
static const export_t shl[] = { E(StrCmpLogicalW), E(PathMatchSpecW), E(SHAutoComplete), E(AssocQueryStringW), { NULL, NULL } };
USER_DLL(shlgaps, "shlwapi.dll", shl);

/* ==== the C runtime ============================================================================================== */
static void *crt(const char *n) { return find_export(find_dll("ucrtbase.dll"), n); }
static void _invalid_parameter_noinfo_noreturn(void) { void (*f)(void) = crt("abort"); f(); }
static wchar *_wgetdcwd(int drive, wchar *b, int n) { (void)drive; wchar *(*f)(wchar *, int) = crt("_wgetcwd"); return f(b, n); }
static void _wperror(const wchar *s) { char t[300]; size_t k = s ? utf16_to_utf8(s, wcslen(s), t, 299) : 0; t[k] = 0; void (*f)(const char *) = crt("perror"); if (f) f(t); }
static u64 c_locale[4];
static void *_create_locale(int cat, const char *n) { (void)cat; if (!n || (strcmp(n, "C") && *n)) return NULL; return c_locale; }                  /* only "C" and the default */
static void *_wcreate_locale(int cat, const wchar *n) { char t[8]; if (!n || wcslen(n) > 1) return NULL; t[0] = (char)n[0]; t[1] = 0; return _create_locale(cat, t); }
static void _free_locale(void *l) { (void)l; }
static void *_get_current_locale(void) { return c_locale; }
static double _wcstod_l(const wchar *s, wchar **e, void *l) { (void)l; double (*f)(const wchar *, wchar **) = crt("wcstod"); return f(s, e); }
static long _wcstol_l(const wchar *s, wchar **e, int b, void *l) { (void)l; long (*f)(const wchar *, wchar **, int) = crt("wcstol"); return f(s, e, b); }
static unsigned long _wcstoul_l(const wchar *s, wchar **e, int b, void *l) { (void)l; unsigned long (*f)(const wchar *, wchar **, int) = crt("wcstoul"); return f(s, e, b); }
static const export_t crtg[] = { E(_invalid_parameter_noinfo_noreturn), E(_wgetdcwd), E(_wperror), E(_create_locale), E(_wcreate_locale), E(_free_locale), E(_get_current_locale), E(_wcstod_l), E(_wcstol_l), E(_wcstoul_l), { NULL, NULL } };
USER_DLL(crtgaps, "ucrtbase.dll", crtg);
