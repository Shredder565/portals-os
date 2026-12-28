/*
 * shelllink.c - shortcuts (shell32): CLSID_ShellLink with IShellLinkW and
 * IPersistFile, reading and writing real .lnk files ([MS-SHLLINK]): the
 * header, the LinkInfo block with the local base path (ANSI and Unicode),
 * and the string data (description, relative path, working directory,
 * arguments, icon location). A link target ID list is skipped when reading
 * and not written (Windows resolves our links through LinkInfo). Not there:
 * network links, extra data blocks (environment variables, the tracker),
 * IShellLinkA, Resolve() searching for a moved target.
 *
 * The Start menu of the Portals desktop (core/apps/explorer) reads the .lnk
 * files of the Start Menu folders through this.
 */
#include "../../gui/user/u.h"
#include "../../ole32/com.h"

DEFINE_GUID_(CLSID_ShellLink_, 0x00021401, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);
DEFINE_GUID_(IID_IShellLinkW_, 0x000214F9, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);
DEFINE_GUID_(IID_IPersist_, 0x0000010C, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);
DEFINE_GUID_(IID_IPersistFile_, 0x0000010B, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);

#define LF_IDLIST 1
#define LF_LINKINFO 2
#define LF_NAME 4
#define LF_RELPATH 8
#define LF_WORKDIR 0x10
#define LF_ARGS 0x20
#define LF_ICON 0x40
#define LF_UNICODE 0x80

typedef struct {
    const void *sl_vtbl, *pf_vtbl, *a_vtbl, *ps_vtbl;       /* IShellLinkW, IPersistFile, IShellLinkA, IPropertyStore */
    u32 refs;
    int dirty, show, icon_index;
    u16 hotkey;
    wchar path[520], desc[260], workdir[520], args[1024], icon[520], rel[520], file[520];
} slink;
#define FROM_PF(p) ((slink *)((char *)(p) - sizeof(void *)))
#define FROM_A(p) ((slink *)((char *)(p) - 2 * sizeof(void *)))
#define FROM_PS(p) ((slink *)((char *)(p) - 3 * sizeof(void *)))
DEFINE_GUID_(IID_IShellLinkA_, 0x000214EE, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
DEFINE_GUID_(IID_IPropertyStoreL_, 0x886D8EEB, 0x8CF2, 0x4446, 0x8D, 0x02, 0xCD, 0xBA, 0x1D, 0xBD, 0xCF, 0x99);

static int sl_wlen(const wchar *s) { int n = 0; if (s) while (s[n]) n++; return n; }
static void sl_wcpy(wchar *d, const wchar *s, int n) { int i = 0; for (; s && s[i] && i < n - 1; i++) d[i] = s[i]; d[i] = 0; }
static HRESULT sl_out(const wchar *s, wchar *out, int cch) { if (!out || cch <= 0) return E_INVALIDARG; sl_wcpy(out, s, cch); return S_OK; }

static HRESULT WINAPI sl_qi(slink *s, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IShellLinkW_)) { *out = s; s->refs++; return S_OK; }
    if (guid_eq(iid, &IID_IPersistFile_) || guid_eq(iid, &IID_IPersist_)) { *out = &s->pf_vtbl; s->refs++; return S_OK; }
    if (guid_eq(iid, &IID_IShellLinkA_)) { *out = &s->a_vtbl; s->refs++; return S_OK; }
    if (guid_eq(iid, &IID_IPropertyStoreL_)) { *out = &s->ps_vtbl; s->refs++; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI sl_addref(slink *s) { return ++s->refs; }
static u32 WINAPI sl_release(slink *s) { u32 r = --s->refs; if (!r) proc_free(s); return r; }
static HRESULT WINAPI sl_getpath(slink *s, wchar *out, int cch, void *fd, u32 flags) { (void)fd; (void)flags; HRESULT r = sl_out(s->path, out, cch); return r ? r : s->path[0] ? S_OK : S_FALSE; }
static HRESULT WINAPI sl_getidl(slink *s, void **pidl) { (void)s; if (pidl) *pidl = NULL; return S_FALSE; }
static HRESULT WINAPI sl_setidl(slink *s, const void *pidl) { (void)s; (void)pidl; return E_NOTIMPL; }
static HRESULT WINAPI sl_getdesc(slink *s, wchar *out, int cch) { return sl_out(s->desc, out, cch); }
static HRESULT WINAPI sl_setdesc(slink *s, const wchar *v) { sl_wcpy(s->desc, v, 260); s->dirty = 1; return S_OK; }
static HRESULT WINAPI sl_getwd(slink *s, wchar *out, int cch) { return sl_out(s->workdir, out, cch); }
static HRESULT WINAPI sl_setwd(slink *s, const wchar *v) { sl_wcpy(s->workdir, v, 520); s->dirty = 1; return S_OK; }
static HRESULT WINAPI sl_getargs(slink *s, wchar *out, int cch) { return sl_out(s->args, out, cch); }
static HRESULT WINAPI sl_setargs(slink *s, const wchar *v) { sl_wcpy(s->args, v, 1024); s->dirty = 1; return S_OK; }
static HRESULT WINAPI sl_gethot(slink *s, u16 *v) { if (!v) return E_POINTER; *v = s->hotkey; return S_OK; }
static HRESULT WINAPI sl_sethot(slink *s, u16 v) { s->hotkey = v; s->dirty = 1; return S_OK; }
static HRESULT WINAPI sl_getshow(slink *s, int *v) { if (!v) return E_POINTER; *v = s->show; return S_OK; }
static HRESULT WINAPI sl_setshow(slink *s, int v) { s->show = v; s->dirty = 1; return S_OK; }
static HRESULT WINAPI sl_geticon(slink *s, wchar *out, int cch, int *idx) { if (idx) *idx = s->icon_index; return sl_out(s->icon, out, cch); }
static HRESULT WINAPI sl_seticon(slink *s, const wchar *v, int idx) { sl_wcpy(s->icon, v, 520); s->icon_index = idx; s->dirty = 1; return S_OK; }
static HRESULT WINAPI sl_setrel(slink *s, const wchar *v, u32 r) { (void)r; sl_wcpy(s->rel, v, 520); return S_OK; }
static HRESULT WINAPI sl_resolve(slink *s, void *hwnd, u32 flags)
{
    (void)hwnd; (void)flags;
    typedef u32 (WINAPI *getattr_fn)(const wchar *);
    DLLFN(ga, "kernel32.dll", "GetFileAttributesW", getattr_fn);
    return s->path[0] && ga && ga(s->path) != 0xFFFFFFFF ? S_OK : S_FALSE;
}
static HRESULT WINAPI sl_setpath(slink *s, const wchar *v) { sl_wcpy(s->path, v, 520); s->dirty = 1; return S_OK; }
static const void *const sl_vtbl[] = { sl_qi, sl_addref, sl_release, sl_getpath, sl_getidl, sl_setidl, sl_getdesc, sl_setdesc, sl_getwd, sl_setwd,
    sl_getargs, sl_setargs, sl_gethot, sl_sethot, sl_getshow, sl_setshow, sl_geticon, sl_seticon, sl_setrel, sl_resolve, sl_setpath };
/* IShellLinkA: the same with narrow strings (old setup programs) */
static HRESULT WINAPI a_qi(void *p, const IID *iid, void **out) { return sl_qi(FROM_A(p), iid, out); }
static u32 WINAPI a_addref(void *p) { return sl_addref(FROM_A(p)); }
static u32 WINAPI a_release(void *p) { return sl_release(FROM_A(p)); }
static HRESULT a_out(const wchar *s, char *o, int n) { if (!o || n <= 0) return E_INVALIDARG; const size_t k = utf16_to_utf8(s, (size_t)sl_wlen(s), o, (size_t)n - 1); o[k < (size_t)n ? k : (size_t)n - 1] = 0; return S_OK; }
static HRESULT a_in(slink *s, wchar *d, const char *v, int n) { const size_t k = v ? utf8_to_utf16(v, strlen(v), d, (size_t)n - 1) : 0; d[k < (size_t)n ? k : (size_t)n - 1] = 0; s->dirty = 1; return S_OK; }
static HRESULT WINAPI a_getpath(void *p, char *o, int n, void *fd, u32 f) { slink *s = FROM_A(p); (void)fd; (void)f; const HRESULT r = a_out(s->path, o, n); return r ? r : s->path[0] ? S_OK : S_FALSE; }
static HRESULT WINAPI a_getidl(void *p, void **i) { return sl_getidl(FROM_A(p), i); }
static HRESULT WINAPI a_setidl(void *p, const void *i) { return sl_setidl(FROM_A(p), i); }
static HRESULT WINAPI a_getdesc(void *p, char *o, int n) { return a_out(FROM_A(p)->desc, o, n); }
static HRESULT WINAPI a_setdesc(void *p, const char *v) { return a_in(FROM_A(p), FROM_A(p)->desc, v, 260); }
static HRESULT WINAPI a_getwd(void *p, char *o, int n) { return a_out(FROM_A(p)->workdir, o, n); }
static HRESULT WINAPI a_setwd(void *p, const char *v) { return a_in(FROM_A(p), FROM_A(p)->workdir, v, 520); }
static HRESULT WINAPI a_getargs(void *p, char *o, int n) { return a_out(FROM_A(p)->args, o, n); }
static HRESULT WINAPI a_setargs(void *p, const char *v) { return a_in(FROM_A(p), FROM_A(p)->args, v, 1024); }
static HRESULT WINAPI a_gethot(void *p, u16 *v) { return sl_gethot(FROM_A(p), v); }
static HRESULT WINAPI a_sethot(void *p, u16 v) { return sl_sethot(FROM_A(p), v); }
static HRESULT WINAPI a_getshow(void *p, int *v) { return sl_getshow(FROM_A(p), v); }
static HRESULT WINAPI a_setshow(void *p, int v) { return sl_setshow(FROM_A(p), v); }
static HRESULT WINAPI a_geticon(void *p, char *o, int n, int *i) { if (i) *i = FROM_A(p)->icon_index; return a_out(FROM_A(p)->icon, o, n); }
static HRESULT WINAPI a_seticon(void *p, const char *v, int i) { FROM_A(p)->icon_index = i; return a_in(FROM_A(p), FROM_A(p)->icon, v, 520); }
static HRESULT WINAPI a_setrel(void *p, const char *v, u32 r) { (void)r; return a_in(FROM_A(p), FROM_A(p)->rel, v, 520); }
static HRESULT WINAPI a_resolve(void *p, void *h, u32 f) { return sl_resolve(FROM_A(p), h, f); }
static HRESULT WINAPI a_setpath(void *p, const char *v) { return a_in(FROM_A(p), FROM_A(p)->path, v, 520); }
static const void *const a_vtbl[] = { a_qi, a_addref, a_release, a_getpath, a_getidl, a_setidl, a_getdesc, a_setdesc, a_getwd, a_setwd,
    a_getargs, a_setargs, a_gethot, a_sethot, a_getshow, a_setshow, a_geticon, a_seticon, a_setrel, a_resolve, a_setpath };
/* IPropertyStore: setup programs give their shortcuts an AppUserModelID. The taskbar here goes by the program, so nothing keeps it. */
static HRESULT WINAPI ps_qi(void *p, const IID *iid, void **out) { return sl_qi(FROM_PS(p), iid, out); }
static u32 WINAPI ps_addref(void *p) { return sl_addref(FROM_PS(p)); }
static u32 WINAPI ps_release(void *p) { return sl_release(FROM_PS(p)); }
static HRESULT WINAPI ps_count(void *p, u32 *n) { (void)p; if (!n) return E_POINTER; *n = 0; return S_OK; }
static HRESULT WINAPI ps_at(void *p, u32 i, void *k) { (void)p; (void)i; (void)k; return E_INVALIDARG; }
static HRESULT WINAPI ps_get(void *p, const void *k, void *v) { (void)p; (void)k; if (!v) return E_POINTER; memset(v, 0, ON64(24, 16)); return S_OK; }       /* VT_EMPTY */
static HRESULT WINAPI ps_set(void *p, const void *k, const void *v) { (void)p; (void)k; (void)v; return S_OK; }
static HRESULT WINAPI ps_commit(void *p) { (void)p; return S_OK; }
static const void *const ps_vtbl[] = { ps_qi, ps_addref, ps_release, ps_count, ps_at, ps_get, ps_set, ps_commit };

/* ---- the file ------------------------------------------------------------- */
typedef void *(WINAPI *createfile_fn)(const wchar *, u32, u32, void *, u32, u32, void *);
typedef BOOL (WINAPI *rw_fn)(void *, void *, u32, u32 *, void *);
typedef BOOL (WINAPI *close_fn)(void *);
typedef u32 (WINAPI *fsize_fn)(void *, u32 *);

static u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u32 rd16(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8; }
static void wr32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

static const u8 *sl_string(const u8 *p, const u8 *end, int unicode, wchar *out, int cch)
{
    if (!p || p + 2 > end) return NULL;
    u32 n = rd16(p);
    p += 2;
    if (p + (size_t)n * (unicode ? 2 : 1) > end) return NULL;
    int k = 0;
    for (u32 i = 0; i < n && k < cch - 1; i++) out[k++] = unicode ? (wchar)rd16(p + 2 * i) : (wchar)p[i];
    out[k] = 0;
    return p + (size_t)n * (unicode ? 2 : 1);
}
static void sl_cstr(const u8 *p, const u8 *end, int unicode, wchar *out, int cch)       /* appends */
{
    int k = sl_wlen(out);
    if (unicode) { for (; p + 2 <= end && rd16(p) && k < cch - 1; p += 2) out[k++] = (wchar)rd16(p); out[k] = 0; return; }
    char a[1040];
    int n = 0;
    for (; p < end && *p && n < 1039; p++) a[n++] = (char)*p;
    a[n] = 0;
    wchar w[1040];
    w[utf8_to_utf16(a, (size_t)n, w, 1039)] = 0;
    for (int i = 0; w[i] && k < cch - 1; i++) out[k++] = w[i];
    out[k] = 0;
}

static HRESULT sl_parse(slink *s, const u8 *b, u32 n)
{
    static const u8 clsid[16] = { 1, 0x14, 2, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46 };
    if (n < 76 || rd32(b) != 0x4C || memcmp(b + 4, clsid, 16)) return E_FAIL;
    u32 flags = rd32(b + 20);
    const u8 *p = b + 76, *end = b + n;
    s->icon_index = (int)rd32(b + 56); s->show = (int)rd32(b + 60); s->hotkey = (u16)rd16(b + 64);
    s->path[0] = s->desc[0] = s->workdir[0] = s->args[0] = s->icon[0] = s->rel[0] = 0;
    if (flags & LF_IDLIST) { if (p + 2 > end) return E_FAIL; p += 2 + rd16(p); if (p > end) return E_FAIL; }
    if (flags & LF_LINKINFO) {
        if (p + 28 > end) return E_FAIL;
        u32 size = rd32(p), hdr = rd32(p + 4), lf = rd32(p + 8), base = rd32(p + 16), suffix = rd32(p + 24);
        if (size < 28 || p + size > end) return E_FAIL;
        const u8 *le = p + size;
        if (lf & 1) {
            u32 ubase = hdr >= 0x24 ? rd32(p + 28) : 0, usuffix = hdr >= 0x24 ? rd32(p + 32) : 0;
            if (ubase && ubase < size) sl_cstr(p + ubase, le, 1, s->path, 520);
            else if (base && base < size) sl_cstr(p + base, le, 0, s->path, 520);
            if (usuffix && usuffix < size) sl_cstr(p + usuffix, le, 1, s->path, 520);
            else if (suffix && suffix < size) sl_cstr(p + suffix, le, 0, s->path, 520);
        }
        p = le;
    }
    int u = (flags & LF_UNICODE) != 0;
    if (flags & LF_NAME) p = sl_string(p, end, u, s->desc, 260);
    if (flags & LF_RELPATH) p = sl_string(p, end, u, s->rel, 520);
    if (flags & LF_WORKDIR) p = sl_string(p, end, u, s->workdir, 520);
    if (flags & LF_ARGS) p = sl_string(p, end, u, s->args, 1024);
    if (flags & LF_ICON) p = sl_string(p, end, u, s->icon, 520);
    if (!p) return E_FAIL;
    if (!s->path[0] && s->rel[0]) {                   /* only a relative path: from the link's folder */
        int k = sl_wlen(s->file);
        while (k > 0 && s->file[k - 1] != '\\') k--;
        const wchar *r = s->rel;
        if (r[0] == '.' && r[1] == '\\') r += 2;
        if (r[1] == ':') k = 0;
        for (int i = 0; i < k && i < 519; i++) s->path[i] = s->file[i];
        s->path[k < 519 ? k : 519] = 0;
        sl_wcpy(s->path + sl_wlen(s->path), r, 520 - sl_wlen(s->path));
    }
    return S_OK;
}

static HRESULT WINAPI pf_qi(void *p, const IID *iid, void **out) { return sl_qi(FROM_PF(p), iid, out); }
static u32 WINAPI pf_addref(void *p) { return sl_addref(FROM_PF(p)); }
static u32 WINAPI pf_release(void *p) { return sl_release(FROM_PF(p)); }
static HRESULT WINAPI pf_classid(void *p, CLSID *c) { (void)p; if (!c) return E_POINTER; *c = CLSID_ShellLink_; return S_OK; }
static HRESULT WINAPI pf_isdirty(void *p) { return FROM_PF(p)->dirty ? S_OK : S_FALSE; }
static HRESULT WINAPI pf_load(void *p, const wchar *name, u32 mode)
{
    (void)mode;
    slink *s = FROM_PF(p);
    DLLFN(cf, "kernel32.dll", "CreateFileW", createfile_fn);
    DLLFN(rf, "kernel32.dll", "ReadFile", rw_fn);
    DLLFN(ch, "kernel32.dll", "CloseHandle", close_fn);
    DLLFN(gs, "kernel32.dll", "GetFileSize", fsize_fn);
    if (!name || !cf || !rf || !ch || !gs) return E_INVALIDARG;
    void *h = cf(name, 0x80000000u, 1, NULL, 3, 0, NULL);
    if (h == (void *)-1) return HRESULT_FROM_WIN32(2);
    u32 n = gs(h, NULL), got = 0;
    HRESULT r = E_FAIL;
    if (n >= 76 && n <= 256 * 1024) {
        u8 *b = proc_alloc(n);
        if (b) {
            if (rf(h, b, n, &got, NULL) && got == n) { sl_wcpy(s->file, name, 520); r = sl_parse(s, b, n); }
            proc_free(b);
        } else r = E_OUTOFMEMORY;
    }
    ch(h);
    if (r == S_OK) s->dirty = 0;
    return r;
}
static u8 *put_string(u8 *p, const wchar *s)
{
    int n = sl_wlen(s);
    p[0] = (u8)n; p[1] = (u8)(n >> 8);
    memcpy(p + 2, s, (size_t)n * 2);
    return p + 2 + n * 2;
}
static HRESULT WINAPI pf_save(void *p, const wchar *name, int remember)
{
    slink *s = FROM_PF(p);
    DLLFN(cf, "kernel32.dll", "CreateFileW", createfile_fn);
    DLLFN(wf, "kernel32.dll", "WriteFile", rw_fn);
    DLLFN(ch, "kernel32.dll", "CloseHandle", close_fn);
    typedef u32 (WINAPI *getattr_fn)(const wchar *);
    DLLFN(ga, "kernel32.dll", "GetFileAttributesW", getattr_fn);
    if (!name) name = s->file;
    if (!name[0] || !cf || !wf || !ch) return E_INVALIDARG;
    u8 *b = proc_alloc(16384), *q;
    if (!b) return E_OUTOFMEMORY;
    memset(b, 0, 16384);
    static const u8 clsid[16] = { 1, 0x14, 2, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46 };
    u32 flags = LF_UNICODE | (s->path[0] ? LF_LINKINFO : 0) | (s->desc[0] ? LF_NAME : 0) | (s->rel[0] ? LF_RELPATH : 0) | (s->workdir[0] ? LF_WORKDIR : 0) |
                (s->args[0] ? LF_ARGS : 0) | (s->icon[0] ? LF_ICON : 0);
    u32 at = s->path[0] && ga ? ga(s->path) : 0xFFFFFFFF;
    wr32(b, 0x4C); memcpy(b + 4, clsid, 16); wr32(b + 20, flags); wr32(b + 24, at == 0xFFFFFFFF ? 0x20 : at);
    wr32(b + 56, (u32)s->icon_index); wr32(b + 60, (u32)(s->show ? s->show : 1)); b[64] = (u8)s->hotkey; b[65] = (u8)(s->hotkey >> 8);
    q = b + 76;
    if (flags & LF_LINKINFO) {
        char a[1560];
        int pl = sl_wlen(s->path), an = (int)utf16_to_utf8(s->path, (size_t)pl, a, sizeof a - 1);
        a[an] = 0;
        u32 vol = 0x24, base = vol + 0x11, suffix = base + (u32)an + 1, ubase = (suffix + 1 + 1) & ~1u, usuffix = ubase + (u32)(pl + 1) * 2, size = usuffix + 2;
        wr32(q, size); wr32(q + 4, 0x24); wr32(q + 8, 1); wr32(q + 12, vol); wr32(q + 16, base); wr32(q + 20, 0); wr32(q + 24, suffix);
        wr32(q + 28, ubase); wr32(q + 32, usuffix);
        wr32(q + vol, 0x11); wr32(q + vol + 4, 3); wr32(q + vol + 8, 0); wr32(q + vol + 12, 0x10);
        memcpy(q + base, a, (size_t)an + 1);
        memcpy(q + ubase, s->path, (size_t)(pl + 1) * 2);
        q += size;
    }
    if (flags & LF_NAME) q = put_string(q, s->desc);
    if (flags & LF_RELPATH) q = put_string(q, s->rel);
    if (flags & LF_WORKDIR) q = put_string(q, s->workdir);
    if (flags & LF_ARGS) q = put_string(q, s->args);
    if (flags & LF_ICON) q = put_string(q, s->icon);
    q += 4;                                             /* the terminal block of the extra data */
    void *h = cf(name, 0x40000000u, 0, NULL, 2, 0x80, NULL);
    HRESULT r = HRESULT_FROM_WIN32(5);
    if (h != (void *)-1) {
        u32 done = 0;
        r = wf(h, b, (u32)(q - b), &done, NULL) && done == (u32)(q - b) ? S_OK : HRESULT_FROM_WIN32(29);
        ch(h);
    }
    proc_free(b);
    if (r == S_OK) { if (remember || name == s->file) { if (name != s->file) sl_wcpy(s->file, name, 520); s->dirty = 0; } }
    return r;
}
static HRESULT WINAPI pf_savedone(void *p, const wchar *name) { (void)p; (void)name; return S_OK; }
static HRESULT WINAPI pf_curfile(void *p, wchar **out)
{
    slink *s = FROM_PF(p);
    if (!out) return E_POINTER;
    int n = sl_wlen(s->file);
    *out = CoTaskMemAlloc((size_t)(n + 1) * 2);
    if (!*out) return E_OUTOFMEMORY;
    sl_wcpy(*out, s->file, n + 1);
    return n ? S_OK : S_FALSE;
}
static const void *const pf_vtbl[] = { pf_qi, pf_addref, pf_release, pf_classid, pf_isdirty, pf_load, pf_save, pf_savedone, pf_curfile };

/* ---- the class ------------------------------------------------------------ */
typedef struct { const void *vtbl; } slfactory;
static HRESULT WINAPI slf_qi(slfactory *f, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IClassFactory_)) { *out = f; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI slf_addref(slfactory *f) { (void)f; return 2; }
static HRESULT WINAPI slf_create(slfactory *f, IUnknown *outer, const IID *iid, void **out)
{
    (void)f;
    if (!out) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    slink *s = proc_alloc(sizeof *s);
    if (!s) return E_OUTOFMEMORY;
    memset(s, 0, sizeof *s);
    s->sl_vtbl = sl_vtbl; s->pf_vtbl = pf_vtbl; s->a_vtbl = a_vtbl; s->ps_vtbl = ps_vtbl; s->refs = 1; s->show = 1;
    HRESULT r = sl_qi(s, iid, out);
    sl_release(s);
    return r;
}
static HRESULT WINAPI slf_lock(slfactory *f, int lock) { (void)f; (void)lock; return S_OK; }
static const void *const slf_vtbl[] = { slf_qi, slf_addref, slf_addref, slf_create, slf_lock };
static slfactory link_factory = { slf_vtbl };

static HRESULT shelllink_class(const CLSID *clsid, const IID *iid, void **out)
{
    if (!guid_eq(clsid, &CLSID_ShellLink_)) return CLASS_E_CLASSNOTAVAILABLE;
    return slf_qi(&link_factory, iid, out);
}
BUILTIN_CLASS_PROVIDER(shelllink_class);
