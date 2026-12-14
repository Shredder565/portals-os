/*
 * lstr.c - kernel32's lstr* string functions and MulDiv, which GUI and shell
 * programs use all the time (registered as an addition to kernel32.dll; see
 * USER_DLL in src/user/user.h). A = UTF-8 like the rest of Portals.
 */
#include "../../../src/user/user.h"

typedef int BOOL;
static int lw(const wchar *s) { int n = 0; if (s) while (s[n]) n++; return n; }
static wchar low(wchar c) { return (c >= 'A' && c <= 'Z') ? (wchar)(c + 32) : c; }
static int WINAPI lstrlenW(const wchar *s) { return lw(s); }
static int WINAPI lstrlenA(const char *s) { return s ? (int)strlen(s) : 0; }
static wchar *WINAPI lstrcpyW(wchar *d, const wchar *s) { if (!d || !s) return NULL; int i = 0; do d[i] = s[i]; while (s[i++]); return d; }
static char *WINAPI lstrcpyA(char *d, const char *s) { if (!d || !s) return NULL; return strcpy(d, s); }
static wchar *WINAPI lstrcpynW(wchar *d, const wchar *s, int n)
{
    if (!d || n <= 0) return d;
    int i = 0;
    for (; s && s[i] && i < n - 1; i++) d[i] = s[i];
    d[i] = 0;
    return d;
}
static char *WINAPI lstrcpynA(char *d, const char *s, int n)
{
    if (!d || n <= 0) return d;
    int i = 0;
    for (; s && s[i] && i < n - 1; i++) d[i] = s[i];
    d[i] = 0;
    return d;
}
static wchar *WINAPI lstrcatW(wchar *d, const wchar *s) { if (!d) return NULL; lstrcpyW(d + lw(d), s ? s : (const wchar *)L""); return d; }
static char *WINAPI lstrcatA(char *d, const char *s) { if (!d) return NULL; return strcat(d, s ? s : ""); }
static int WINAPI lstrcmpW(const wchar *a, const wchar *b)
{
    if (!a) a = (const wchar *)L"";
    if (!b) b = (const wchar *)L"";
    for (; *a && *a == *b; a++, b++) {}
    return *a < *b ? -1 : *a > *b ? 1 : 0;
}
static int WINAPI lstrcmpiW(const wchar *a, const wchar *b)
{
    if (!a) a = (const wchar *)L"";
    if (!b) b = (const wchar *)L"";
    for (; *a && low(*a) == low(*b); a++, b++) {}
    return low(*a) < low(*b) ? -1 : low(*a) > low(*b) ? 1 : 0;
}
static int WINAPI lstrcmpA(const char *a, const char *b) { int r = strcmp(a ? a : "", b ? b : ""); return r < 0 ? -1 : r > 0; }
static int WINAPI lstrcmpiA(const char *a, const char *b) { int r = stricmp_(a ? a : "", b ? b : ""); return r < 0 ? -1 : r > 0; }
static int WINAPI MulDiv(int a, int b, int c)            /* a * b / c rounded half away from zero; -1 on overflow or c == 0 */
{
    if (!c) return -1;
    long long p = (long long)a * b;
    int neg = (p < 0) != (c < 0);
    unsigned long long up = p < 0 ? (unsigned long long)-p : (unsigned long long)p, uc = c < 0 ? (unsigned long long)-(long long)c : (unsigned long long)c;
    unsigned long long q = (up + uc / 2) / uc;
    if (q > 2147483647ull + (neg ? 1 : 0)) return -1;
    return neg ? (int)-(long long)q : (int)q;
}
#define E(n) { #n, (void *)n }
static const export_t lstr_exports[] = {
    E(MulDiv), E(lstrcatA), E(lstrcatW), E(lstrcmpA), E(lstrcmpW), E(lstrcmpiA), E(lstrcmpiW), E(lstrcpyA), E(lstrcpyW),
    E(lstrcpynA), E(lstrcpynW), E(lstrlenA), E(lstrlenW), { "lstrcat", (void *)lstrcatA }, { "lstrcpy", (void *)lstrcpyA },
    { "lstrcmp", (void *)lstrcmpA }, { "lstrcmpi", (void *)lstrcmpiA }, { "lstrlen", (void *)lstrlenA }, { "lstrcpyn", (void *)lstrcpynA },
    { NULL, NULL }
};
USER_DLL(kernel32_lstr, "kernel32.dll", lstr_exports);
