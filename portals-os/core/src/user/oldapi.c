/*
 * oldapi.c - functions that programs of the 1990s and 2000s use, and with them many setup programs of today: the A forms
 * of shell and path functions, the 16-bit heritage of kernel32 (_lopen, GlobalFix, OpenFile), Interlocked* as functions
 * (32-bit programs only: 64-bit compilers have them built in), and what kept single installers from starting. Nearly all
 * are a few lines around the W function of the same name, which is looked up like a program would do it.
 */
#include "user.h"
typedef int BOOL;
typedef unsigned int DWORD, UINT;
typedef khandle HANDLE;
#define FN(dll, name) find_export(find_dll(dll), name)
static void err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static wchar *wide(const char *s)                           /* proc_alloc'd; NULL stays NULL, and so do numbers in place of names */
{
    if ((uptr)s < 0x10000) return (wchar *)s;
    const size_t n = strlen(s);
    wchar *w = proc_alloc((n + 1) * 2);
    if (w) w[utf8_to_utf16(s, n, w, n)] = 0;
    return w;
}
static void wide_free(wchar *w) { if ((uptr)w >= 0x10000) proc_free(w); }
static int narrow(const wchar *w, char *o, int max)         /* returns the length */
{
    if (!o || max < 1) return 0;
    const int n = (int)utf16_to_utf8(w, wcslen(w), o, (size_t)max - 1);
    o[n < max ? n : max - 1] = 0;
    return n < max ? n : max - 1;
}
#define E(f) { #f, (void *)f }
#define S(n, f) { n, (void *)f }

/* ==== kernel32 ==================================================================== */
#ifdef __i386__
static long WINAPI InterlockedIncrement(volatile long *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static long WINAPI InterlockedDecrement(volatile long *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static long WINAPI InterlockedExchange(volatile long *p, long v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static long WINAPI InterlockedExchangeAdd(volatile long *p, long v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
static long WINAPI InterlockedCompareExchange(volatile long *p, long v, long old) { __atomic_compare_exchange_n(p, &old, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return old; }
static s64 WINAPI InterlockedCompareExchange64(volatile s64 *p, s64 v, s64 old)
{
    __asm__ volatile("lock cmpxchg8b %1" : "+A"(old), "+m"(*p) : "b"((u32)v), "c"((u32)((u64)v >> 32)) : "cc");
    return old;
}
#endif
typedef HANDLE (WINAPI *cf_fn)(const char *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
typedef BOOL (WINAPI *rw_fn)(HANDLE, void *, DWORD, DWORD *, void *);
static int hfile(HANDLE h) { return h == (HANDLE)~0ull ? -1 : (int)(uptr)h; }
#define HF(i) ((HANDLE)(sptr)(i))
static HANDLE old_open(const char *n, int mode)
{
    static const DWORD acc[4] = { 0x80000000u, 0x40000000u, 0xC0000000u, 0xC0000000u };
    static const u8 share[8] = { 3, 0, 1, 2, 3, 3, 3, 3 };  /* OF_SHARE_COMPAT, _EXCLUSIVE, _DENY_WRITE, _DENY_READ, _DENY_NONE */
    return ((cf_fn)FN("kernel32.dll", "CreateFileA"))(n, acc[mode & 3], share[mode >> 4 & 7], NULL, 3, 0x80, NULL);
}
static int WINAPI _lopen(const char *n, int mode) { return hfile(old_open(n, mode)); }
static int WINAPI _lcreat(const char *n, int attr) { return hfile(((cf_fn)FN("kernel32.dll", "CreateFileA"))(n, 0xC0000000u, 3, NULL, 2, (DWORD)attr & 7 ? (DWORD)attr & 7 : 0x80, NULL)); }
static int WINAPI _lclose(int h) { return ((BOOL (WINAPI *)(HANDLE))FN("kernel32.dll", "CloseHandle"))(HF(h)) ? 0 : -1; }
static UINT WINAPI _lread(int h, void *b, UINT n) { DWORD k = 0; return ((rw_fn)FN("kernel32.dll", "ReadFile"))(HF(h), b, n, &k, NULL) ? k : (UINT)-1; }
static UINT WINAPI _lwrite(int h, void *b, UINT n)
{
    DWORD k = 0;
    if (!n) return ((BOOL (WINAPI *)(HANDLE))FN("kernel32.dll", "SetEndOfFile"))(HF(h)) ? 0 : (UINT)-1;
    return ((rw_fn)FN("kernel32.dll", "WriteFile"))(HF(h), b, n, &k, NULL) ? k : (UINT)-1;
}
static long WINAPI _llseek(int h, long off, int how) { return (long)((DWORD (WINAPI *)(HANDLE, long, long *, DWORD))FN("kernel32.dll", "SetFilePointer"))(HF(h), off, NULL, (DWORD)how); }
typedef struct { u8 cBytes, fFixedDisk; u16 nErrCode, r1, r2; char szPathName[128]; } OFSTRUCT_;
static int WINAPI OpenFile(const char *n, OFSTRUCT_ *o, UINT how)
{
    char full[260];
    if (!n || !o) { err(87); return -1; }
    memset(o, 0, sizeof *o);
    o->cBytes = sizeof *o; o->fFixedDisk = 1;
    ((DWORD (WINAPI *)(const char *, DWORD, char *, char **))FN("kernel32.dll", "GetFullPathNameA"))(n, sizeof full, full, NULL);
    strncpy(o->szPathName, full, sizeof o->szPathName - 1);
    if (how & 0x100) return 1;                              /* OF_PARSE */
    if (how & 0x200) return ((BOOL (WINAPI *)(const char *))FN("kernel32.dll", "DeleteFileA"))(full) ? 1 : -1;      /* OF_DELETE */
    const int h = how & 0x1000 ? _lcreat(full, 0) : _lopen(full, (int)how & 0x73);
    if (h == -1) { o->nErrCode = (u16)TEB_LAST_ERROR(teb()); return -1; }
    if (how & 0x4000) { _lclose(h); return 1; }             /* OF_EXIST */
    return h;
}
/* Atoms of the whole system: a table by name with numbers from 0xC000 is what registered clipboard formats are, too. They are not counted: none goes away before the session ends. */
static u16 WINAPI GlobalAddAtomW(const wchar *s) { return (uptr)s < 0xC000 ? (u16)(uptr)s : (u16)((UINT (WINAPI *)(const wchar *))FN("user32.dll", "RegisterClipboardFormatW"))(s); }
static u16 WINAPI GlobalAddAtomA(const char *s) { wchar *w = wide(s); const u16 a = GlobalAddAtomW(w); wide_free(w); return a; }
static u16 WINAPI GlobalDeleteAtom(u16 a) { (void)a; err(0); return 0; }
static UINT WINAPI GlobalGetAtomNameW(u16 a, wchar *b, int n)
{
    if (a >= 0xC000) return (UINT)((int (WINAPI *)(UINT, wchar *, int))FN("user32.dll", "GetClipboardFormatNameW"))(a, b, n);
    if (!a || n < 7) { err(6); return 0; }
    char t[8];
    const int k = fmt_snprintf(t, sizeof t, "#%u", a);
    for (int i = 0; i <= k; i++) b[i] = (u8)t[i];
    return (UINT)k;
}
static UINT WINAPI GlobalGetAtomNameA(u16 a, char *b, int n) { wchar w[260]; return GlobalGetAtomNameW(a, w, 260) ? (UINT)narrow(w, b, n) : 0; }
static void *WINAPI same(void *h) { return h; }
static BOOL WINAPI unfix(HANDLE h) { (void)h; return 0; }
static uptr WINAPI heap_compact(UINT n) { (void)n; return 0x100000; }
static uptr WINAPI LocalShrink(HANDLE h, UINT n) { (void)h; (void)n; return 0x100000; }
static BOOL WINAPI IsBadCodePtr(void *f) { return ((BOOL (WINAPI *)(void *, uptr))FN("kernel32.dll", "IsBadReadPtr"))(f, 1); }
static BOOL WINAPI GetBinaryTypeW(const wchar *f, DWORD *type)
{
    typedef HANDLE (WINAPI *cfw_fn)(const wchar *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
    HANDLE h = ((cfw_fn)FN("kernel32.dll", "CreateFileW"))(f, 0x80000000u, 5, NULL, 3, 0x80, NULL);
    if (h == (HANDLE)~0ull) return 0;
    u8 b[64], pe[26];
    DWORD n = 0;
    rw_fn rd = (rw_fn)FN("kernel32.dll", "ReadFile");
    int kind = -1;
    if (rd(h, b, 64, &n, NULL) && n == 64 && b[0] == 'M' && b[1] == 'Z') {
        kind = 1;                                           /* SCS_DOS_BINARY */
        ((DWORD (WINAPI *)(HANDLE, long, long *, DWORD))FN("kernel32.dll", "SetFilePointer"))(h, *(const s32 *)(b + 0x3C), NULL, 0);
        if (rd(h, pe, sizeof pe, &n, NULL) && n >= 2) kind = n == sizeof pe && *(const u32 *)pe == 0x4550 ? (*(const u16 *)(pe + 22) & 0x2000 ? -1 : *(const u16 *)(pe + 24) == 0x20B ? 6 : 0) : pe[0] == 'N' && pe[1] == 'E' ? 2 : 1;
    }
    ((BOOL (WINAPI *)(HANDLE))FN("kernel32.dll", "CloseHandle"))(h);
    if (kind < 0) { err(193); return 0; }
    if (type) *type = (DWORD)kind;
    return 1;
}
static BOOL WINAPI GetBinaryTypeA(const char *f, DWORD *type) { wchar *w = wide(f); BOOL r = GetBinaryTypeW(w, type); const u32 e = TEB_LAST_ERROR(teb()); wide_free(w); err(e); return r; }
static BOOL WINAPI SetProcessDEPPolicy(DWORD f) { (void)f; if (sizeof(void *) == 8) { err(50); return 0; } return 1; }          /* on for everybody, for good */
static BOOL WINAPI GetProcessDEPPolicy(HANDLE p, DWORD *f, BOOL *perm) { (void)p; if (f) *f = 1; if (perm) *perm = 1; return 1; }
static int WINAPI GetSystemDEPPolicy(void) { return 1; }                                                        /* DEPPolicyAlwaysOn */
static BOOL WINAPI SetSearchPathMode(DWORD f) { (void)f; return 1; }
static DWORD WINAPI GetProcessVersion(DWORD pid) { (void)pid; return 0x000A0000; }
static BOOL WINAPI SetProcessShutdownParameters(DWORD level, DWORD f) { (void)level; (void)f; return 1; }
static BOOL WINAPI GetProcessShutdownParameters(DWORD *level, DWORD *f) { if (level) *level = 0x280; if (f) *f = 0; return 1; }
static long WINAPI RegisterApplicationRestart(const wchar *cmd, DWORD f) { (void)cmd; (void)f; return 0; }     /* nothing restarts programs after a crash */
static long WINAPI UnregisterApplicationRestart(void) { return 0; }
static long WINAPI GetApplicationRestartSettings(HANDLE p, wchar *cmd, DWORD *n, DWORD *f) { (void)p; (void)cmd; (void)n; (void)f; return (long)0x80070490; }   /* ERROR_NOT_FOUND */
static DWORD WINAPI GetCompressedFileSizeA(const char *f, DWORD *hi) { wchar *w = wide(f); DWORD r = ((DWORD (WINAPI *)(const wchar *, DWORD *))FN("kernel32.dll", "GetCompressedFileSizeW"))(w, hi); wide_free(w); return r; }
static BOOL WINAPI GetVolumePathNameA(const char *f, char *o, DWORD n)
{
    wchar *w = wide(f), b[300];
    BOOL r = ((BOOL (WINAPI *)(const wchar *, wchar *, DWORD))FN("kernel32.dll", "GetVolumePathNameW"))(w, b, 300);
    wide_free(w);
    if (r) narrow(b, o, (int)n);
    return r;
}
static const export_t old_k32[] = {
#ifdef __i386__
    E(InterlockedIncrement), E(InterlockedDecrement), E(InterlockedExchange), E(InterlockedExchangeAdd), E(InterlockedCompareExchange), E(InterlockedCompareExchange64),
#endif
    E(_lopen), E(_lcreat), E(_lclose), E(_lread), E(_lwrite), S("_hread", _lread), S("_hwrite", _lwrite), E(_llseek), E(OpenFile),
    E(GlobalAddAtomW), E(GlobalAddAtomA), S("GlobalFindAtomW", GlobalAddAtomW), S("GlobalFindAtomA", GlobalAddAtomA), E(GlobalDeleteAtom), E(GlobalGetAtomNameW), E(GlobalGetAtomNameA),
    S("GlobalWire", same), S("GlobalFix", unfix), S("GlobalUnfix", unfix), S("GlobalUnWire", unfix), S("GlobalCompact", heap_compact), S("LocalCompact", heap_compact), E(LocalShrink),
    E(IsBadCodePtr), E(GetBinaryTypeA), E(GetBinaryTypeW), E(SetProcessDEPPolicy), E(GetProcessDEPPolicy), E(GetSystemDEPPolicy), E(SetSearchPathMode), E(GetProcessVersion),
    E(SetProcessShutdownParameters), E(GetProcessShutdownParameters), E(RegisterApplicationRestart), E(UnregisterApplicationRestart), E(GetApplicationRestartSettings),
    E(GetCompressedFileSizeA), E(GetVolumePathNameA), { NULL, NULL }
};
USER_DLL(old_k32, "kernel32.dll", old_k32);

/* ==== msvcrt ======================================================================= */
static int CRTAPI _XcptFilter(u32 code, void *ep) { (void)code; (void)ep; return 0; }        /* EXCEPTION_CONTINUE_SEARCH */
static int fdiv_ok;                                         /* the Pentium of 1994 is not among us */
static wchar **winit_env;
static char **init_env;
static wchar ***CRTAPI __p___winitenv(void) { return &winit_env; }
static char ***CRTAPI __p___initenv(void) { return &init_env; }
static const export_t old_crt[] = { E(__p___initenv), E(__p___winitenv), E(_XcptFilter), S("_adjust_fdiv", &fdiv_ok), { NULL, NULL } };
USER_DLL(old_crt, "msvcrt.dll", old_crt);

/* ==== user32 ======================================================================= */
typedef wchar *(WINAPI *chr_fn)(wchar *);
static DWORD WINAPI CharUpperBuffW(wchar *s, DWORD n) { chr_fn f = (chr_fn)FN("user32.dll", "CharUpperW"); for (DWORD i = 0; i < n; i++) s[i] = (wchar)(uptr)f((wchar *)(uptr)s[i]); return n; }
static DWORD WINAPI CharLowerBuffW(wchar *s, DWORD n) { chr_fn f = (chr_fn)FN("user32.dll", "CharLowerW"); for (DWORD i = 0; i < n; i++) s[i] = (wchar)(uptr)f((wchar *)(uptr)s[i]); return n; }
static DWORD WINAPI CharUpperBuffA(char *s, DWORD n) { for (DWORD i = 0; i < n; i++) if (s[i] >= 'a' && s[i] <= 'z') s[i] = (char)(s[i] - 32); return n; }
static DWORD WINAPI CharLowerBuffA(char *s, DWORD n) { for (DWORD i = 0; i < n; i++) if (s[i] >= 'A' && s[i] <= 'Z') s[i] = (char)(s[i] + 32); return n; }
static BOOL WINAPI CharToOemA(const char *s, char *o) { if (!s || !o) return 0; memmove(o, s, strlen(s) + 1); return 1; }        /* both code pages are UTF-8 */
static BOOL WINAPI CharToOemBuffA(const char *s, char *o, DWORD n) { if (!s || !o) return 0; memmove(o, s, n); return 1; }
static BOOL WINAPI CharToOemW(const wchar *s, char *o) { if (!s || !o) return 0; const size_t n = wcslen(s); narrow(s, o, (int)n * 3 + 1); return 1; }
static BOOL WINAPI is_alpha(char c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; }
static BOOL WINAPI is_alnum(char c) { return is_alpha(c) || (c >= '0' && c <= '9'); }
static BOOL WINAPI is_lower(char c) { return c >= 'a' && c <= 'z'; }
static BOOL WINAPI is_upper(char c) { return c >= 'A' && c <= 'Z'; }
static BOOL WINAPI yes1(HANDLE h) { (void)h; return 1; }
static void WINAPI DisableProcessWindowsGhosting(void) { }
typedef struct { UINT cb; HANDLE owner; void *inst; const char *text, *caption; DWORD style; const char *icon; uptr help; void *cb_help; DWORD lang; } MSGBOXA_;
static int WINAPI MessageBoxIndirectA(const MSGBOXA_ *p)
{
    MSGBOXA_ m = *p;
    m.text = (const char *)wide(p->text); m.caption = (const char *)wide(p->caption); m.icon = (const char *)wide(p->icon);
    const int r = ((int (WINAPI *)(const void *))FN("user32.dll", "MessageBoxIndirectW"))(&m);
    wide_free((wchar *)m.text); wide_free((wchar *)m.caption); wide_free((wchar *)m.icon);
    return r;
}
static DWORD WINAPI SetClassLongA(HANDLE h, int i, long v) { return ((DWORD (WINAPI *)(HANDLE, int, long))FN("user32.dll", "SetClassLongW"))(h, i, v); }
static DWORD WINAPI GetClassLongA(HANDLE h, int i) { return ((DWORD (WINAPI *)(HANDLE, int))FN("user32.dll", "GetClassLongW"))(h, i); }
static int WINAPI DrawTextExA(HANDLE dc, char *s, int n, void *r, UINT f, void *p)
{
    char *t = proc_alloc((n < 0 ? strlen(s) : (size_t)n) + 1);
    if (!t) return 0;
    const size_t k = n < 0 ? strlen(s) : (size_t)n;
    memcpy(t, s, k); t[k] = 0;
    wchar *w = wide(t);
    const int h = ((int (WINAPI *)(HANDLE, wchar *, int, void *, UINT, void *))FN("user32.dll", "DrawTextExW"))(dc, w, -1, r, f & ~0x18000u, p);      /* (no DT_MODIFYSTRING) */
    wide_free(w); proc_free(t);
    return h;
}
typedef struct { DWORD cb; s32 win[4], client[4]; DWORD style, exstyle, status; UINT cx, cy; u16 cls, ver; } WINDOWINFO_;
static BOOL WINAPI GetWindowInfo(HANDLE h, WINDOWINFO_ *o)
{
    if (!o || !((BOOL (WINAPI *)(HANDLE))FN("user32.dll", "IsWindow"))(h)) { err(o ? 1400 : 87); return 0; }
    typedef BOOL (WINAPI *rc_fn)(HANDLE, void *);
    typedef long (WINAPI *gl_fn)(HANDLE, int);
    gl_fn gl = (gl_fn)FN("user32.dll", "GetWindowLongW");
    ((rc_fn)FN("user32.dll", "GetWindowRect"))(h, o->win);
    ((rc_fn)FN("user32.dll", "GetClientRect"))(h, o->client);
    ((int (WINAPI *)(HANDLE, HANDLE, void *, UINT))FN("user32.dll", "MapWindowPoints"))(h, NULL, o->client, 2);
    o->style = (DWORD)gl(h, -16); o->exstyle = (DWORD)gl(h, -20);
    o->status = ((HANDLE (WINAPI *)(void))FN("user32.dll", "GetForegroundWindow"))() == h;
    o->cx = (UINT)(o->client[0] - o->win[0]); o->cy = (UINT)(o->win[3] - o->client[3]);
    o->cls = (u16)GetClassLongA(h, -32); o->ver = 0x0A00;
    return 1;
}
typedef struct { DWORD cb, flags; HANDLE active, focus, capture, menu, move, caret; s32 rc[4]; } GUITHREADINFO_;
static BOOL WINAPI GetGUIThreadInfo(DWORD tid, GUITHREADINFO_ *g)
{
    if (!g || g->cb != sizeof *g) { err(87); return 0; }
    typedef HANDLE (WINAPI *h_fn)(void);
    memset(&g->flags, 0, sizeof *g - 4);
    if (tid && tid != current_tid_u()) return 1;            /* (of another thread: nothing is told) */
    g->active = ((h_fn)FN("user32.dll", "GetActiveWindow"))(); g->focus = ((h_fn)FN("user32.dll", "GetFocus"))(); g->capture = ((h_fn)FN("user32.dll", "GetCapture"))();
    return 1;
}
static HANDLE WINAPI CreateMDIWindowW(const wchar *cls, const wchar *title, DWORD style, int x, int y, int w, int h, HANDLE parent, void *inst, sptr lp)
{
    return ((HANDLE (WINAPI *)(DWORD, const wchar *, const wchar *, DWORD, int, int, int, int, HANDLE, HANDLE, void *, void *))FN("user32.dll", "CreateWindowExW"))(0x40, cls, title, style | 0x40000000, x, y, w, h, parent, NULL, inst, (void *)lp);
}
static BOOL WINAPI ShowOwnedPopups(HANDLE h, BOOL show) { (void)h; (void)show; return 1; }
static BOOL WINAPI OemToCharBuffA(const char *s, char *o, DWORD n) { return CharToOemBuffA(s, o, n); }
static HANDLE WINAPI CreateIcon(void *inst, int w, int h, u8 planes, u8 bpp, const void *mask, const void *px)
{
    typedef HANDLE (WINAPI *cb_fn)(int, int, UINT, UINT, const void *);
    cb_fn cb = (cb_fn)FN("gdi32.dll", "CreateBitmap");
    struct { BOOL icon; DWORD hx, hy; HANDLE mask, color; } ii = { 1, 0, 0, cb(w, h, 1, 1, mask), cb(w, h, planes, bpp, px) };
    HANDLE r = ((HANDLE (WINAPI *)(void *))FN("user32.dll", "CreateIconIndirect"))(&ii);
    BOOL (WINAPI *del)(HANDLE) = (BOOL (WINAPI *)(HANDLE))FN("gdi32.dll", "DeleteObject");
    (void)inst;
    del(ii.mask); del(ii.color);
    return r;
}
static const export_t old_u32[] = {
    E(ShowOwnedPopups), E(OemToCharBuffA), E(CreateIcon), S("IsWindowUnicode", yes1),
    E(CharUpperBuffW), E(CharLowerBuffW), E(CharUpperBuffA), E(CharLowerBuffA), E(CharToOemA), E(CharToOemBuffA), E(CharToOemW), S("IsCharAlphaA", is_alpha), S("IsCharAlphaNumericA", is_alnum),
    S("IsCharLowerA", is_lower), S("IsCharUpperA", is_upper), S("AllowSetForegroundWindow", yes1), S("LockWindowUpdate", yes1), E(DisableProcessWindowsGhosting), E(MessageBoxIndirectA),
    E(SetClassLongA), E(GetClassLongA), E(DrawTextExA), E(GetWindowInfo), E(GetGUIThreadInfo), E(CreateMDIWindowW), { NULL, NULL }
};
USER_DLL(old_u32, "user32.dll", old_u32);

/* ==== gdi32, comctl32, ole32, advapi32 ============================================== */
static BOOL WINAPI LineDDA(int x, int y, int x2, int y2, void (WINAPI *f)(int, int, sptr), sptr lp)
{
    const int dx = x2 > x ? x2 - x : x - x2, dy = y2 > y ? y2 - y : y - y2, sx = x2 > x ? 1 : -1, sy = y2 > y ? 1 : -1;
    for (int e = dx - dy; x != x2 || y != y2; ) { f(x, y, lp); const int e2 = 2 * e; if (e2 > -dy) { e -= dy; x += sx; } if (e2 < dx) { e += dx; y += sy; } }
    return 1;
}
static BOOL WINAPI GetTextExtentExPointA(HANDLE dc, const char *s, int n, int max, int *fit, int *dx, void *size)
{
    char *t = proc_alloc((size_t)(n < 0 ? 0 : n) + 1);
    if (!t) return 0;
    memcpy(t, s, (size_t)(n < 0 ? 0 : n)); t[n < 0 ? 0 : n] = 0;
    wchar *w = wide(t);
    const BOOL r = ((BOOL (WINAPI *)(HANDLE, const wchar *, int, int, int *, int *, void *))FN("gdi32.dll", "GetTextExtentExPointW"))(dc, w, (int)wcslen(w), max, fit, dx, size);
    wide_free(w); proc_free(t);
    return r;
}
static const export_t old_gdi[] = { E(LineDDA), E(GetTextExtentExPointA), { NULL, NULL } };
USER_DLL(old_gdi, "gdi32.dll", old_gdi);
/* flat scroll bars: the usual ones */
static BOOL WINAPI FlatSB_GetScrollInfo(HANDLE h, int bar, void *si) { return ((BOOL (WINAPI *)(HANDLE, int, void *))FN("user32.dll", "GetScrollInfo"))(h, bar, si); }
static int WINAPI FlatSB_GetScrollPos(HANDLE h, int bar) { return ((int (WINAPI *)(HANDLE, int))FN("user32.dll", "GetScrollPos"))(h, bar); }
static int WINAPI FlatSB_SetScrollPos(HANDLE h, int bar, int p, BOOL re) { return ((int (WINAPI *)(HANDLE, int, int, BOOL))FN("user32.dll", "SetScrollPos"))(h, bar, p, re); }
static BOOL WINAPI FlatSB_SetScrollProp(HANDLE h, UINT i, sptr v, BOOL re) { (void)h; (void)i; (void)v; (void)re; return 1; }
static HANDLE WINAPI ImageList_Read(void *stm) { (void)stm; return NULL; }
static BOOL WINAPI ImageList_Write(HANDLE il, void *stm) { (void)il; (void)stm; return 0; }
static const export_t old_cc[] = { E(FlatSB_GetScrollInfo), E(FlatSB_GetScrollPos), E(FlatSB_SetScrollPos), E(FlatSB_SetScrollProp), E(ImageList_Read), E(ImageList_Write), { NULL, NULL } };
USER_DLL(old_cc, "comctl32.dll", old_cc);
static s32 WINAPI CreateILockBytesOnHGlobal(HANDLE g, BOOL del, void **o) { (void)g; (void)del; if (o) *o = NULL; return (s32)0x80004001; }
static s32 WINAPI StgCreateDocfileOnILockBytes(void *lb, DWORD mode, DWORD r, void **o) { (void)lb; (void)mode; (void)r; if (o) *o = NULL; return (s32)0x80004001; }
static const export_t old_ole[] = { E(CreateILockBytesOnHGlobal), E(StgCreateDocfileOnILockBytes), { NULL, NULL } };
USER_DLL(old_ole, "ole32.dll", old_ole);
static s32 WINAPI LsaOpenPolicy(void *sys, void *oa, DWORD acc, HANDLE *h) { (void)sys; (void)oa; (void)acc; if (h) *h = NULL; return (s32)0xC0000022; }      /* STATUS_ACCESS_DENIED */
static s32 WINAPI LsaClose(HANDLE h) { (void)h; return 0; }
static s32 WINAPI LsaAddAccountRights(HANDLE h, void *sid, void *names, DWORD n) { (void)h; (void)sid; (void)names; (void)n; return (s32)0xC0000022; }
static const export_t old_adv[] = { E(LsaOpenPolicy), E(LsaClose), E(LsaAddAccountRights), { NULL, NULL } };
USER_DLL(old_adv, "advapi32.dll", old_adv);

/* ==== shell32 ====================================================================== */
typedef struct { HANDLE icon; int i; DWORD attr; wchar name[260], type[80]; } SFIW;
typedef struct { HANDLE icon; int i; DWORD attr; char name[260], type[80]; } SFIA;
static uptr WINAPI SHGetFileInfoA(const char *path, DWORD fattr, SFIA *o, UINT cb, UINT fl)
{
    SFIW f;
    wchar *w = fl & 8 ? (wchar *)path : wide(path);         /* SHGFI_PIDL */
    memset(&f, 0, sizeof f);
    if (o) f.attr = o->attr;
    const uptr r = ((uptr (WINAPI *)(const wchar *, DWORD, SFIW *, UINT, UINT))FN("shell32.dll", "SHGetFileInfoW"))(w, fattr, &f, sizeof f, fl);
    if (!(fl & 8)) wide_free(w);
    if (o && cb >= sizeof *o) { o->icon = f.icon; o->i = f.i; o->attr = f.attr; narrow(f.name, o->name, 260); narrow(f.type, o->type, 80); }
    return r;
}
static void *WINAPI FindExecutableA(const char *f, const char *dir, char *o)
{
    typedef void *(WINAPI *fe_fn)(const wchar *, const wchar *, wchar *);
    wchar *a = wide(f), *b = wide(dir), r[300] = { 0 };
    void *h = ((fe_fn)FN("shell32.dll", "FindExecutableW"))(a, b, r);
    wide_free(a); wide_free(b);
    if (o) narrow(r, o, 260);
    return h;
}
static int WINAPI ShellAboutA(HANDLE h, const char *app, const char *other, HANDLE icon)
{
    wchar *a = wide(app), *b = wide(other);
    const int r = ((int (WINAPI *)(HANDLE, const wchar *, const wchar *, HANDLE))FN("shell32.dll", "ShellAboutW"))(h, a, b, icon);
    wide_free(a); wide_free(b);
    return r;
}
static s32 WINAPI SHEmptyRecycleBinA(HANDLE h, const char *root, DWORD f) { wchar *w = wide(root); const s32 r = ((s32 (WINAPI *)(HANDLE, const wchar *, DWORD))FN("shell32.dll", "SHEmptyRecycleBinW"))(h, w, f); wide_free(w); return r; }
static const export_t old_shell[] = { E(SHGetFileInfoA), E(FindExecutableA), E(ShellAboutA), E(SHEmptyRecycleBinA), { NULL, NULL } };
USER_DLL(old_shell, "shell32.dll", old_shell);

/* ==== shlwapi: paths, the registry ================================================== */
#define SEP(c) ((c) == '\\' || (c) == '/')
static BOOL WINAPI PathIsRelativeA(const char *p) { return !p || !*p || !(SEP(p[0]) || p[1] == ':'); }
static char *WINAPI PathFindFileNameA(const char *p) { const char *l = p; for (; p && *p; p++) if ((SEP(*p) || *p == ':') && p[1] && !SEP(p[1])) l = p + 1; return (char *)l; }
static char *WINAPI PathFindExtensionA(const char *p) { const char *d = NULL; for (; p && *p; p++) if (SEP(*p) || *p == ' ') d = NULL; else if (*p == '.') d = p; return (char *)(d ? d : p); }
static char *WINAPI PathAddBackslashA(char *p) { size_t n = strlen(p); if (n > 258) return NULL; if (n && p[n - 1] != '\\') { p[n++] = '\\'; p[n] = 0; } return p + n; }
static BOOL WINAPI PathRemoveFileSpecA(char *p)
{
    char *cut = p, *s = p;
    if (!p || !*p) return 0;
    if (s[1] == ':') { cut = s = p + 2; if (SEP(*s)) cut = ++s; } else if (SEP(*s)) { cut = ++s; if (SEP(*s)) cut = ++s; }
    for (; *s; s++) if (SEP(*s)) cut = s;
    if (!*cut) return 0;
    *cut = 0;
    return 1;
}
static void WINAPI PathRemoveExtensionA(char *p) { if (p) *PathFindExtensionA(p) = 0; }
static void WINAPI PathStripPathA(char *p) { char *f = PathFindFileNameA(p); if (f != p) memmove(p, f, strlen(f) + 1); }
static void WINAPI PathUnquoteSpacesA(char *p) { size_t n = p ? strlen(p) : 0; if (n > 1 && p[0] == '"' && p[n - 1] == '"') { p[n - 1] = 0; memmove(p, p + 1, n - 1); } }
static BOOL WINAPI PathQuoteSpacesA(char *p) { const size_t n = p ? strlen(p) : 0; if (!n || !strchr(p, ' ') || n > 257) return 0; memmove(p + 1, p, n); p[0] = p[n + 1] = '"'; p[n + 2] = 0; return 1; }
static void WINAPI PathRemoveBlanksA(char *p) { char *s = p; while (*s == ' ') s++; memmove(p, s, strlen(s) + 1); size_t n = strlen(p); while (n && p[n - 1] == ' ') p[--n] = 0; }
static char *WINAPI PathCombineA(char *o, const char *dir, const char *f)
{
    wchar b[300], *a = wide(dir), *c = wide(f);
    wchar *r = ((wchar *(WINAPI *)(wchar *, const wchar *, const wchar *))FN("shlwapi.dll", "PathCombineW"))(b, a, c);
    wide_free(a); wide_free(c);
    if (!r) { if (o) *o = 0; return NULL; }
    narrow(b, o, 260);
    return o;
}
static BOOL WINAPI PathAppendA(char *p, const char *more) { char o[260]; while (more && SEP(*more) && !SEP(more[1])) more++; if (!PathCombineA(o, p, more)) return 0; strcpy(p, o); return 1; }
static BOOL WINAPI PathIsDirectoryA(const char *p) { const DWORD a = ((DWORD (WINAPI *)(const char *))FN("kernel32.dll", "GetFileAttributesA"))(p); return a != 0xFFFFFFFF && (a & 0x10) ? 0x10 : 0; }
static BOOL WINAPI PathMatchSpecA(const char *f, const char *spec) { wchar *a = wide(f), *b = wide(spec); BOOL r = ((BOOL (WINAPI *)(const wchar *, const wchar *))FN("shlwapi.dll", "PathMatchSpecW"))(a, b); wide_free(a); wide_free(b); return r; }
static BOOL WINAPI PathRenameExtensionA(char *p, const char *e) { char *x = PathFindExtensionA(p); if ((size_t)(x - p) + strlen(e) > 259) return 0; strcpy(x, e); return 1; }
static BOOL WINAPI PathAddExtensionA(char *p, const char *e) { char *x = PathFindExtensionA(p); if (*x) return 0; e = e ? e : ".exe"; if ((size_t)(x - p) + strlen(e) > 259) return 0; strcpy(x, e); return 1; }
static BOOL WINAPI PathAddExtensionW(wchar *p, const wchar *e)
{
    size_t n = wcslen(p), k = e ? wcslen(e) : 4;
    for (size_t i = n; i--; ) { if (SEP(p[i])) break; if (p[i] == '.') return 0; }
    if (n + k > 259) return 0;
    memcpy(p + n, e ? e : (const wchar *)L".exe", k * 2); p[n + k] = 0;
    return 1;
}
static int WINAPI PathGetDriveNumberW(const wchar *p) { const wchar c = p ? p[0] | 32 : 0; return c >= 'a' && c <= 'z' && p[1] == ':' ? c - 'a' : -1; }
static int WINAPI PathGetDriveNumberA(const char *p) { const char c = p ? p[0] | 32 : 0; return c >= 'a' && c <= 'z' && p[1] == ':' ? c - 'a' : -1; }
static BOOL WINAPI PathCompactPathExW(wchar *o, const wchar *p, UINT max, DWORD f)       /* "C:\a\...\name" in max characters */
{
    (void)f;
    if (!o || !p || !max) return 0;
    const size_t n = wcslen(p);
    if (n < max) { memcpy(o, p, (n + 1) * 2); return 1; }
    const wchar *nm = p + n;
    while (nm > p && !SEP(nm[-1])) nm--;
    if (nm > p) nm--;                                       /* with its backslash */
    size_t k = wcslen(nm);
    UINT at = 0;
    if (k + 4 > max) {                                      /* not even the name fits: its beginning */
        for (; at + 4 < max && nm[at]; at++) o[at] = nm[at];
    } else for (; at + 4 + k < max; at++) o[at] = p[at];
    for (int i = 0; i < 3 && at + 1 < max; i++) o[at++] = '.';
    if (k + 4 <= max) { memcpy(o + at, nm, k * 2); at += (UINT)k; }
    o[at] = 0;
    return 1;
}
static char *WINAPI StrStrIA(const char *h, const char *n)
{
    for (; h && n && *h; h++) { size_t i = 0; while (n[i] && tolower_((u8)h[i]) == tolower_((u8)n[i])) i++; if (!n[i]) return (char *)h; }
    return NULL;
}
typedef long (WINAPI *dt_fn)(HANDLE, const void *);
static DWORD WINAPI SHDeleteKeyA(HANDLE r, const char *k) { return (DWORD)((dt_fn)FN("advapi32.dll", "RegDeleteTreeA"))(r, k) ?: (DWORD)((dt_fn)FN("advapi32.dll", "RegDeleteKeyA"))(r, k); }
static DWORD WINAPI SHDeleteKeyW(HANDLE r, const wchar *k) { return (DWORD)((dt_fn)FN("advapi32.dll", "RegDeleteTreeW"))(r, k) ?: (DWORD)((dt_fn)FN("advapi32.dll", "RegDeleteKeyW"))(r, k); }
typedef long (WINAPI *gv_fn)(HANDLE, const void *, const void *, DWORD, DWORD *, void *, DWORD *);
static DWORD WINAPI SHGetValueW(HANDLE r, const wchar *k, const wchar *v, DWORD *t, void *d, DWORD *n) { return (DWORD)((gv_fn)FN("advapi32.dll", "RegGetValueW"))(r, k, v, 0xFFFF, t, d, n); }
static DWORD WINAPI SHGetValueA(HANDLE r, const char *k, const char *v, DWORD *t, void *d, DWORD *n) { return (DWORD)((gv_fn)FN("advapi32.dll", "RegGetValueA"))(r, k, v, 0xFFFF, t, d, n); }
typedef long (WINAPI *sv_fn)(HANDLE, const void *, const void *, DWORD, const void *, DWORD);
static DWORD WINAPI SHSetValueW(HANDLE r, const wchar *k, const wchar *v, DWORD t, const void *d, DWORD n) { return (DWORD)((sv_fn)FN("advapi32.dll", "RegSetKeyValueW"))(r, k, v, t, d, n); }
static DWORD WINAPI SHSetValueA(HANDLE r, const char *k, const char *v, DWORD t, const void *d, DWORD n) { return (DWORD)((sv_fn)FN("advapi32.dll", "RegSetKeyValueA"))(r, k, v, t, d, n); }
/* colours as hue, luminance and saturation, each 0..240 */
static void WINAPI ColorRGBToHLS(DWORD c, u16 *h, u16 *l, u16 *s)
{
    const int r = c & 255, g = c >> 8 & 255, b = c >> 16 & 255, mx = r > g ? (r > b ? r : b) : g > b ? g : b, mn = r < g ? (r < b ? r : b) : g < b ? g : b, d = mx - mn, sum = mx + mn;
    *l = (u16)((sum * 240 + 255) / 510);
    if (!d) { *s = 0; *h = 160; return; }
    *s = (u16)(*l <= 120 ? (d * 240 + sum / 2) / sum : (d * 240 + (510 - sum) / 2) / (510 - sum));
    int x = mx == r ? (g - b) * 40 / d : mx == g ? 80 + (b - r) * 40 / d : 160 + (r - g) * 40 / d;
    *h = (u16)(x < 0 ? x + 240 : x);
}
static int hue(int a, int b, int h) { h = (h + 240) % 240; return h < 40 ? a + ((b - a) * h + 20) / 40 : h < 120 ? b : h < 160 ? a + ((b - a) * (160 - h) + 20) / 40 : a; }
static DWORD WINAPI ColorHLSToRGB(u16 h, u16 l, u16 s)
{
    if (!s) { const DWORD v = l * 255u / 240; return v | v << 8 | v << 16; }
    const int b = l <= 120 ? (l * (240 + s) + 120) / 240 : l + s - (l * s + 120) / 240, a = 2 * l - b;
#define C8(v) ((DWORD)(((v) * 255 + 120) / 240))
    return C8(hue(a, b, h + 80)) | C8(hue(a, b, h)) << 8 | C8(hue(a, b, h - 80)) << 16;
}
static DWORD WINAPI ColorAdjustLuma(DWORD c, int n, BOOL scale)
{
    u16 h, l, s;
    if (!n) return c;
    ColorRGBToHLS(c, &h, &l, &s);
    int v = scale ? (n > 0 ? l + (240 - l) * n / 1000 : l * (1000 + n) / 1000) : l + n * 240 / 1000;
    return ColorHLSToRGB(h, (u16)(v < 0 ? 0 : v > 240 ? 240 : v), s);
}
static const export_t old_shlw[] = {
    E(PathIsRelativeA), E(PathFindFileNameA), E(PathFindExtensionA), E(PathAddBackslashA), E(PathRemoveFileSpecA), E(PathRemoveExtensionA), E(PathStripPathA), E(PathUnquoteSpacesA),
    E(PathQuoteSpacesA), E(PathRemoveBlanksA), E(PathCombineA), E(PathAppendA), E(PathIsDirectoryA), E(PathMatchSpecA), E(PathRenameExtensionA), E(PathAddExtensionA), E(PathAddExtensionW),
    E(PathGetDriveNumberA), E(PathGetDriveNumberW), E(PathCompactPathExW), E(StrStrIA), E(SHDeleteKeyA), E(SHDeleteKeyW), E(SHGetValueA), E(SHGetValueW), E(SHSetValueA), E(SHSetValueW),
    E(ColorRGBToHLS), E(ColorHLSToRGB), E(ColorAdjustLuma), { NULL, NULL }
};
USER_DLL(old_shlw, "shlwapi.dll", old_shlw);
