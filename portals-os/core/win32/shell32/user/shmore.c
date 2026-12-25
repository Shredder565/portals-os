/*
 * shmore.c - the rest of shell32 that setup programs and toolkits use: icons out of programs and .ico files (ExtractIcon(Ex),
 * SHGetFileInfo's icon), item ID lists by number, shell items from them, class ids.
 */
#include "../../gui/user/u.h"
#include "../../ole32/com.h"
#define FN(var, dll, name, type) static type var; if (!var) var = (type)find_export(find_dll(dll), name)
#define ICON_BIG_ 32
#define ICON_SMALL_ 16

/* ==== icons ======================================================================================== */
typedef struct { int want, n; u16 id; wchar name[80]; int is_id; } pick;
static BOOL WINAPI pick_icon(void *m, const wchar *t, wchar *n, LONG_PTR p)
{
    pick *k = (pick *)p; (void)m; (void)t;
    if (k->n++ == k->want) { k->is_id = IS_INTRES(n); if (k->is_id) k->id = (u16)(ULONG_PTR)n; else wcpy(k->name, n, 80); return FALSE; }
    return TRUE;
}
typedef void *(WINAPI *lle_fn)(const wchar *, void *, u32);
typedef BOOL (WINAPI *ern_fn)(void *, const wchar *, void *, LONG_PTR);
typedef HICON (WINAPI *li_fn)(void *, const wchar *, UINT, int, int, UINT);
static int is_ico(const wchar *f) { const int n = wlen(f); return n > 4 && f[n - 4] == '.' && (f[n - 3] | 32) == 'i' && (f[n - 2] | 32) == 'c' && (f[n - 1] | 32) == 'o'; }
/* idx >= 0: the idx-th icon; < 0: the one with the number -idx. *count: how many there are (idx -1 with no output) */
static HICON from_file(const wchar *f, int idx, int size, int *count)
{
    FN(li, "user32.dll", "LoadImageW", li_fn); FN(lle, "kernel32.dll", "LoadLibraryExW", lle_fn); FN(ern, "kernel32.dll", "EnumResourceNamesW", ern_fn);
    wchar full[520]; typedef u32 (WINAPI *exp_fn)(const wchar *, wchar *, u32); typedef BOOL (WINAPI *fl_fn)(void *); typedef u32 (WINAPI *gfa_fn)(const wchar *);
    FN(ex, "kernel32.dll", "ExpandEnvironmentStringsW", exp_fn); FN(fl, "kernel32.dll", "FreeLibrary", fl_fn); FN(gfa, "kernel32.dll", "GetFileAttributesW", gfa_fn);
    if (count) *count = 0;
    if (!f || !*f || !li || !lle || !ern || !ex || !fl) return NULL;
    if (!ex(f, full, 520)) return NULL;
    if (is_ico(full)) { if (count) *count = gfa && gfa(full) != 0xFFFFFFFFu; return idx > 0 || !size ? NULL : li(NULL, full, 1, size, size, 0x10); }
    void *m = lle(full, NULL, 2 | 0x20); HICON h = NULL;                                   /* as data: nothing of it runs */
    if (!m) return NULL;
    if (count) { pick c = { -1, 0, 0, { 0 }, 0 }; ern(m, (const wchar *)14, (void *)pick_icon, (LONG_PTR)&c); *count = c.n; }
    if (size && idx < 0) h = li(m, (const wchar *)(ULONG_PTR)(u16)-idx, 1, size, size, 0);
    else if (size) { pick c = { idx, 0, 0, { 0 }, 0 }; ern(m, (const wchar *)14, (void *)pick_icon, (LONG_PTR)&c); if (c.n > idx) h = li(m, c.is_id ? (const wchar *)(ULONG_PTR)c.id : c.name, 1, size, size, 0); }
    fl(m);
    return h;
}
static UINT WINAPI ExtractIconExW(const wchar *f, int idx, HICON *big, HICON *sm, UINT n)
{
    int c = 0; UINT got = 0;
    if (idx == -1 && !big && !sm) { from_file(f, 0, 0, &c); return (UINT)c; }
    if (!big && !sm) { from_file(f, 0, 0, &c); return (UINT)c; }
    for (UINT i = 0; i < n; i++) {
        HICON b = NULL, s = NULL; const int k = idx < 0 ? idx : idx + (int)i;
        if (idx >= 0 || !i) { if (big) b = from_file(f, k, ICON_BIG_, NULL); if (sm) s = from_file(f, k, ICON_SMALL_, NULL); }
        if (big) big[i] = b;
        if (sm) sm[i] = s;
        if (b || s) got++;
    }
    return got;
}
static UINT WINAPI ExtractIconExA(const char *f, int idx, HICON *big, HICON *sm, UINT n) { wchar w[520]; if (!f) return 0; a2w(f, w, 520); return ExtractIconExW(w, idx, big, sm, n); }
static HICON WINAPI ExtractIconW(HINSTANCE i, const wchar *f, UINT idx)
{
    int c = 0; (void)i;
    if (idx == 0xFFFFFFFFu) { from_file(f, 0, 0, &c); return (HICON)(ULONG_PTR)c; }
    return from_file(f, (int)idx, ICON_BIG_, NULL);
}
static HICON WINAPI ExtractIconA(HINSTANCE i, const char *f, UINT idx) { wchar w[520]; if (!f) return NULL; a2w(f, w, 520); return ExtractIconW(i, w, idx); }
/* a program's own icon, the DefaultIcon of a file type; else a plain one */
HICON shell_file_icon(const wchar *path, DWORD attr, int small)
{
    const int z = small ? ICON_SMALL_ : ICON_BIG_, n = wlen(path); HICON h = NULL;
    if (!(attr & 0x10) && n > 4 && path[n - 4] == '.' && ((path[n - 3] | 32) == 'e' || is_ico(path))) h = from_file(path, 0, z, NULL);
    if (!h) { FN(li, "user32.dll", "LoadImageW", li_fn); if (li) h = li(NULL, (const wchar *)32512, 1, z, z, 0); }
    return h;
}
static HICON WINAPI ExtractAssociatedIconW(HINSTANCE i, wchar *path, u16 *idx) { (void)i; if (!path) return NULL; HICON h = from_file(path, idx ? *idx : 0, ICON_BIG_, NULL); return h ? h : shell_file_icon(path, 0, 0); }

/* ==== item ID lists ================================================================================ */
typedef HRESULT (WINAPI *loc_fn)(HWND, int, void **); typedef void *(WINAPI *clone_fn)(const void *); typedef BOOL (WINAPI *path_fn)(const void *, wchar *); typedef void *(WINAPI *cre_fn)(const wchar *);
static void *WINAPI SHCloneSpecialIDList(HWND h, int csidl, BOOL create) { FN(f, "shell32.dll", "SHGetSpecialFolderLocation", loc_fn); void *p = NULL; (void)create; return f && f(h, csidl, &p) >= 0 ? p : NULL; }
static void *WINAPI SHSimpleIDListFromPath(const wchar *path) { FN(f, "shell32.dll", "ILCreateFromPathW", cre_fn); return f ? f(path) : NULL; }
static HRESULT WINAPI SHILCreateFromPath(const wchar *path, void **out, DWORD *attr) { (void)attr; if (!out) return E_INVALIDARG; *out = SHSimpleIDListFromPath(path); return *out ? S_OK : E_OUTOFMEMORY; }
static void *WINAPI ILCombine(const void *a, const void *b)                 /* our lists carry whole paths: the second one, if it is a full path; else joined */
{
    FN(cl, "shell32.dll", "ILClone", clone_fn); FN(gp, "shell32.dll", "SHGetPathFromIDListW", path_fn); wchar x[520], y[520];
    if (!cl || !gp) return NULL;
    if (!b || !*(const u16 *)b) return a ? cl(a) : NULL;
    if (!a || !gp(b, y) || !gp(a, x) || (y[0] && y[1] == ':') || y[0] == '\\') return cl(b);
    int n = wlen(x); if (n && n < 519 && x[n - 1] != '\\') x[n++] = '\\';
    wcpy(x + n, y, 520 - n);
    return SHSimpleIDListFromPath(x);
}
static HRESULT WINAPI SHGetRealIDL(void *folder, const void *one, void **out) { FN(cl, "shell32.dll", "ILClone", clone_fn); (void)folder; if (!out) return E_INVALIDARG; *out = cl ? cl(one) : NULL; return *out ? S_OK : E_INVALIDARG; }
static HRESULT WINAPI SHCreateItemFromIDList(const void *pidl, const IID *iid, void **out)
{
    FN(gp, "shell32.dll", "SHGetPathFromIDListW", path_fn); wchar p[520]; extern HRESULT WINAPI SHCreateItemFromParsingName(const wchar *, void *, const IID *, void **);
    if (!out) return E_POINTER;
    *out = NULL;
    return gp && gp(pidl, p) ? SHCreateItemFromParsingName(p, NULL, iid, out) : E_INVALIDARG;
}
static HRESULT WINAPI SHGetNameFromIDList(const void *pidl, int sigdn, wchar **out)
{
    FN(gp, "shell32.dll", "SHGetPathFromIDListW", path_fn); wchar p[520], *q = p;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!gp || !gp(pidl, p)) return E_INVALIDARG;
    if ((sigdn & 0xFFFF0000) == 0 || (u32)sigdn == 0x80018001u || (u32)sigdn == 0x80031001u) for (wchar *s = p; *s; s++) if (*s == '\\' && s[1]) q = s + 1;
    const size_t z = (size_t)(wlen(q) + 1) * 2; *out = CoTaskMemAlloc(z); if (!*out) return E_OUTOFMEMORY;
    memcpy(*out, q, z);
    return S_OK;
}
static void *WINAPI SHAlloc(size_t n) { return CoTaskMemAlloc(n); }
static void WINAPI SHFree(void *p) { CoTaskMemFree(p); }

/* ==== classes ======================================================================================= */
typedef HRESULT (WINAPI *cfs_fn)(const wchar *, GUID *); typedef HRESULT (WINAPI *cci_fn)(const GUID *, void *, DWORD, const IID *, void **);
static HRESULT WINAPI SHCLSIDFromString(const wchar *s, GUID *g) { FN(f, "ole32.dll", "CLSIDFromString", cfs_fn); return f ? f(s, g) : (HRESULT)0x80004005; }
static HRESULT WINAPI SHCoCreateInstance(const wchar *s, const GUID *c, void *outer, const IID *iid, void **out)
{
    FN(f, "ole32.dll", "CoCreateInstance", cci_fn); GUID g;
    if (!out) return E_POINTER;
    *out = NULL;
    if (s) { const HRESULT r = SHCLSIDFromString(s, &g); if (r < 0) return r; c = &g; }
    return f && c ? f(c, outer, 1, iid, out) : E_INVALIDARG;
}
static HRESULT WINAPI SHGetImageList(int which, const IID *iid, void **out) { (void)which; (void)iid; if (out) *out = NULL; return E_NOTIMPL; }       /* there is no system image list */
static HRESULT WINAPI Shell_NotifyIconGetRect(const void *id, RECT *r) { (void)id; if (r) memset(r, 0, sizeof *r); return (HRESULT)0x80004005; }

#define E(n) { #n, (void *)n }
static const export_t shmore[] = {
    E(ExtractIconExW), E(ExtractIconExA), E(ExtractIconW), E(ExtractIconA), E(ExtractAssociatedIconW), E(SHCloneSpecialIDList), E(SHSimpleIDListFromPath), E(SHILCreateFromPath), E(ILCombine), E(SHGetRealIDL),
    E(SHCreateItemFromIDList), E(SHGetNameFromIDList), E(SHAlloc), E(SHFree), E(SHCLSIDFromString), E(SHCoCreateInstance), E(SHGetImageList), E(Shell_NotifyIconGetRect), { NULL, NULL }
};
USER_DLL(shmore, "shell32.dll", shmore);
