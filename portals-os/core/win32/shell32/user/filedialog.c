/*
 * filedialog.c - the Common Item Dialog as COM objects (shell32):
 * CLSID_FileOpenDialog / CLSID_FileSaveDialog with IFileDialog,
 * IFileOpenDialog / IFileSaveDialog and IModalWindow, on the same Portals
 * file dialog as GetOpenFileName (comdlg32's portals_file_dialog). Results
 * are IShellItem / IShellItemArray objects for file system paths (also from
 * SHCreateItemFromParsingName). ole32's CoCreateInstance finds these classes
 * through shell32_get_class_object, without the registry.
 * Supported: file types, file type index, options (FOS_PICKFOLDERS,
 * FOS_ALLOWMULTISELECT, FOS_OVERWRITEPROMPT, FOS_FILEMUSTEXIST,
 * FOS_PATHMUSTEXIST), default/initial folder, file name, title, OK button
 * label, default extension, results. Events (Advise) are accepted but not
 * called yet; property stores are not there.
 */
#define SHELL32_CLASSES_IMPL 1
#include "../../gui/user/u.h"
#include "../../ole32/com.h"
#include "../../comdlg32/pfd.h"

DEFINE_GUID_(CLSID_FileOpenDialog_, 0xDC1C5A9C, 0xE88A, 0x4DDE, 0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7);
DEFINE_GUID_(CLSID_FileSaveDialog_, 0xC0B4E2F3, 0xBA21, 0x4773, 0x8D, 0xBA, 0x33, 0x5E, 0xC9, 0x46, 0xEB, 0x8B);
DEFINE_GUID_(IID_IShellItem_, 0x43826D1E, 0xE718, 0x42EE, 0xBC, 0x55, 0xA1, 0xE2, 0x61, 0xC3, 0x7B, 0xFE);
DEFINE_GUID_(IID_IShellItemArray_, 0xB63EA76D, 0x1F85, 0x456F, 0xA1, 0x9C, 0x48, 0x15, 0x9E, 0xFA, 0x85, 0x8B);
DEFINE_GUID_(IID_IFileDialog_, 0x42F85136, 0xDB7E, 0x439C, 0x85, 0xF1, 0xE4, 0x07, 0x5D, 0x13, 0x5F, 0xC8);
DEFINE_GUID_(IID_IFileOpenDialog_, 0xD57C7288, 0xD4AD, 0x4768, 0xBE, 0x02, 0x9D, 0x96, 0x95, 0x32, 0xD9, 0x60);
DEFINE_GUID_(IID_IFileSaveDialog_, 0x84BCCD23, 0x5FDE, 0x4CDB, 0xAE, 0xA4, 0xAF, 0x64, 0xB8, 0x3D, 0x78, 0xAB);
DEFINE_GUID_(IID_IModalWindow_, 0xB4DB1657, 0x70D7, 0x485E, 0x8E, 0x3E, 0x6F, 0xCB, 0x5A, 0x5C, 0x18, 0x02);
#define ERROR_CANCELLED_HR ((HRESULT)0x800704C7)
#define FOS_OVERWRITEPROMPT 2
#define FOS_PICKFOLDERS 0x20
#define FOS_ALLOWMULTISELECT 0x200
#define FOS_PATHMUSTEXIST 0x800
#define FOS_FILEMUSTEXIST 0x1000
#define SIGDN_NORMALDISPLAY 0
#define SIGDN_PARENTRELATIVEPARSING ((int)0x80018001)
#define SIGDN_FILESYSPATH ((int)0x80058000)

/* ==== IShellItem ============================================================================== */
typedef struct { const void *vtbl; u32 refs; wchar path[520]; } shitem;
static HRESULT WINAPI si_qi(shitem *s, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IShellItem_)) { *out = s; s->refs++; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI si_addref(shitem *s) { return ++s->refs; }
static u32 WINAPI si_release(shitem *s) { u32 r = --s->refs; if (!r) proc_free(s); return r; }
static HRESULT WINAPI si_bind(shitem *s, void *bc, const GUID *h, const IID *iid, void **out) { (void)s; (void)bc; (void)h; (void)iid; if (out) *out = NULL; return E_NOTIMPL; }
static shitem *item_new(const wchar *path);
static HRESULT WINAPI si_parent(shitem *s, shitem **out)
{
    if (!out) return E_POINTER;
    wchar p[520];
    wcpy(p, s->path, 520);
    int n = wlen(p);
    while (n > 0 && p[n - 1] != '\\') n--;
    if (n <= 0 || wlen(s->path) <= 3) { *out = NULL; return (HRESULT)0x80004005; }
    p[n > 3 ? n - 1 : n] = 0;
    *out = item_new(p);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI si_name(shitem *s, int sigdn, wchar **out)
{
    if (!out) return E_POINTER;
    const wchar *v = s->path;
    if (sigdn == SIGDN_NORMALDISPLAY || sigdn == SIGDN_PARENTRELATIVEPARSING) {
        for (const wchar *q = s->path; *q; q++) if (*q == '\\' && q[1]) v = q + 1;
    }
    int n = wlen(v);
    *out = CoTaskMemAlloc((size_t)n * 2 + 2);
    if (!*out) return E_OUTOFMEMORY;
    memcpy(*out, v, (size_t)n * 2 + 2);
    return S_OK;
}
static HRESULT WINAPI si_attrs(shitem *s, u32 mask, u32 *out)
{
    typedef DWORD (WINAPI *ga_fn)(const wchar *);
    DLLFN(ga, "kernel32.dll", "GetFileAttributesW", ga_fn);
    DWORD a = ga ? ga(s->path) : 0xFFFFFFFF;
    u32 v = 0x40000000;                                             /* SFGAO_FILESYSTEM */
    if (a != 0xFFFFFFFF && (a & 0x10)) v |= 0x20000000;             /* SFGAO_FOLDER */
    if (out) *out = v & mask;
    return (v & mask) == mask ? S_OK : S_FALSE;
}
static HRESULT WINAPI si_compare(shitem *s, shitem *o, u32 hint, int *order)
{
    (void)hint;
    int c = o ? wicmp(s->path, o->path) : 1;
    if (order) *order = c;
    return c ? S_FALSE : S_OK;
}
static const void *const shitem_vtbl[] = { si_qi, si_addref, si_release, si_bind, si_parent, si_name, si_attrs, si_compare };
static shitem *item_new(const wchar *path)
{
    shitem *s = proc_alloc(sizeof *s);
    if (!s) return NULL;
    memset(s, 0, sizeof *s);
    s->vtbl = shitem_vtbl; s->refs = 1;
    wcpy(s->path, path, 520);
    return s;
}
static int item_path(void *unk, wchar *out)
{
    shitem *s = unk;
    if (!s || s->vtbl != shitem_vtbl) return 0;
    wcpy(out, s->path, 520);
    return 1;
}
HRESULT WINAPI SHCreateItemFromParsingName(const wchar *path, void *bc, const IID *iid, void **out)
{
    (void)bc;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!path || !*path) return E_INVALIDARG;
    shitem *s = item_new(path);
    if (!s) return E_OUTOFMEMORY;
    HRESULT r = si_qi(s, iid, out);
    si_release(s);
    return r;
}

/* ==== IShellItemArray ============================================================================= */
typedef struct { const void *vtbl; u32 refs; int n; shitem *items[64]; } itemarray;
static HRESULT WINAPI ia_qi(itemarray *a, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IShellItemArray_)) { *out = a; a->refs++; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI ia_addref(itemarray *a) { return ++a->refs; }
static u32 WINAPI ia_release(itemarray *a) { u32 r = --a->refs; if (!r) { for (int i = 0; i < a->n; i++) si_release(a->items[i]); proc_free(a); } return r; }
static HRESULT WINAPI ia_notimpl(itemarray *a) { (void)a; return E_NOTIMPL; }
static HRESULT WINAPI ia_count(itemarray *a, u32 *n) { if (!n) return E_POINTER; *n = (u32)a->n; return S_OK; }
static HRESULT WINAPI ia_at(itemarray *a, u32 i, shitem **out) { if (!out) return E_POINTER; if (i >= (u32)a->n) { *out = NULL; return E_INVALIDARG; } *out = a->items[i]; a->items[i]->refs++; return S_OK; }
static const void *const itemarray_vtbl[] = { ia_qi, ia_addref, ia_release, ia_notimpl, ia_notimpl, ia_notimpl, ia_notimpl, ia_count, ia_at, ia_notimpl };

/* ==== the dialog object ============================================================================= */
typedef struct {
    const void *vtbl; u32 refs; int save;
    u32 options; int type_index;
    wchar *filters; int nfilters;
    wchar folder[520], def_folder[520], name[260], title[128], ok[64], defext[16];
    wchar result[4096]; int have_result;
} fdobj;
static HRESULT WINAPI fd_qi(fdobj *d, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IFileDialog_) || guid_eq(iid, &IID_IModalWindow_) ||
        (d->save ? guid_eq(iid, &IID_IFileSaveDialog_) : guid_eq(iid, &IID_IFileOpenDialog_))) { *out = d; d->refs++; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI fd_addref(fdobj *d) { return ++d->refs; }
static u32 WINAPI fd_release(fdobj *d) { u32 r = --d->refs; if (!r) { proc_free(d->filters); proc_free(d); } return r; }
static HRESULT WINAPI fd_show(fdobj *d, HWND owner)
{
    if (!portals_file_dialog) return E_FAIL;
    pfd_params p;
    memset(&p, 0, sizeof p);
    p.owner = owner; p.save = d->save; p.folders = (d->options & FOS_PICKFOLDERS) != 0; p.multi = !d->save && (d->options & FOS_ALLOWMULTISELECT);
    p.flags = ((d->options & FOS_OVERWRITEPROMPT) ? 2 : 0) | ((d->options & FOS_FILEMUSTEXIST) ? 0x1000 : 0) | ((d->options & FOS_PATHMUSTEXIST) ? 0x800 : 0);
    p.title = d->title[0] ? d->title : NULL; p.ok_label = d->ok[0] ? d->ok : NULL;
    p.filters = d->filters; p.filter_index = d->type_index;
    p.initial_dir = d->folder[0] ? d->folder : d->def_folder[0] ? d->def_folder : NULL;
    p.initial_name = d->name[0] ? d->name : NULL; p.def_ext = d->defext[0] ? d->defext : NULL;
    p.result = d->result; p.result_cch = 4096;
    int r = portals_file_dialog(&p);
    if (r != 1) { d->have_result = 0; return ERROR_CANCELLED_HR; }
    d->have_result = 1;
    d->type_index = p.filter_index;
    return S_OK;
}
static HRESULT WINAPI fd_settypes(fdobj *d, u32 n, const void *spec)
{
    typedef struct { const wchar *name, *spec; } FILTERSPEC;
    const FILTERSPEC *f = spec;
    if (!f && n) return E_INVALIDARG;
    int total = 1;
    for (u32 i = 0; i < n; i++) total += wlen(f[i].name) + wlen(f[i].spec) + 2;
    proc_free(d->filters);
    d->filters = proc_alloc((size_t)total * 2);
    if (!d->filters) return E_OUTOFMEMORY;
    int k = 0;
    for (u32 i = 0; i < n; i++) {
        wcpy(d->filters + k, f[i].name, total - k); k += wlen(f[i].name) + 1;
        wcpy(d->filters + k, f[i].spec, total - k); k += wlen(f[i].spec) + 1;
    }
    d->filters[k] = 0;
    d->nfilters = (int)n;
    return S_OK;
}
static HRESULT WINAPI fd_settypeindex(fdobj *d, u32 i) { d->type_index = (int)i; return S_OK; }
static HRESULT WINAPI fd_gettypeindex(fdobj *d, u32 *i) { if (!i) return E_POINTER; *i = (u32)(d->type_index ? d->type_index : 1); return S_OK; }
static HRESULT WINAPI fd_advise(fdobj *d, void *ev, u32 *cookie) { (void)d; (void)ev; if (cookie) *cookie = 1; return S_OK; }
static HRESULT WINAPI fd_unadvise(fdobj *d, u32 cookie) { (void)d; (void)cookie; return S_OK; }
static HRESULT WINAPI fd_setoptions(fdobj *d, u32 o) { d->options = o; return S_OK; }
static HRESULT WINAPI fd_getoptions(fdobj *d, u32 *o) { if (!o) return E_POINTER; *o = d->options; return S_OK; }
static HRESULT WINAPI fd_setdeffolder(fdobj *d, void *item) { return item_path(item, d->def_folder) ? S_OK : E_INVALIDARG; }
static HRESULT WINAPI fd_setfolder(fdobj *d, void *item) { return item_path(item, d->folder) ? S_OK : E_INVALIDARG; }
static HRESULT WINAPI fd_getfolder(fdobj *d, void **out)
{
    if (!out) return E_POINTER;
    *out = d->folder[0] ? item_new(d->folder) : d->def_folder[0] ? item_new(d->def_folder) : NULL;
    return *out ? S_OK : E_FAIL;
}
static HRESULT WINAPI fd_getresult(fdobj *d, void **out);
static HRESULT WINAPI fd_cursel(fdobj *d, void **out) { return fd_getresult(d, out); }
static HRESULT WINAPI fd_setname(fdobj *d, const wchar *n) { wcpy(d->name, n ? n : (const wchar *)L"", 260); return S_OK; }
static HRESULT WINAPI fd_getname(fdobj *d, wchar **out)
{
    if (!out) return E_POINTER;
    const wchar *n = d->name;
    if (d->have_result) { n = d->result; for (const wchar *q = d->result; *q; q++) if (*q == '\\') n = q + 1; }
    int k = wlen(n);
    *out = CoTaskMemAlloc((size_t)k * 2 + 2);
    if (!*out) return E_OUTOFMEMORY;
    memcpy(*out, n, (size_t)k * 2 + 2);
    return S_OK;
}
static HRESULT WINAPI fd_settitle(fdobj *d, const wchar *t) { wcpy(d->title, t ? t : (const wchar *)L"", 128); return S_OK; }
static HRESULT WINAPI fd_setok(fdobj *d, const wchar *t) { wcpy(d->ok, t ? t : (const wchar *)L"", 64); return S_OK; }
static HRESULT WINAPI fd_setnamelabel(fdobj *d, const wchar *t) { (void)d; (void)t; return S_OK; }
static HRESULT WINAPI fd_getresult(fdobj *d, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!d->have_result) return E_UNEXPECTED;
    wchar first[520];
    wcpy(first, d->result, 520);
    if (d->result[wlen(d->result) + 1]) {                          /* several: dir\0name: the first one */
        int l = wlen(first);
        if (l && first[l - 1] != '\\') { first[l] = '\\'; first[l + 1] = 0; }
        int k = wlen(first);
        wcpy(first + k, d->result + wlen(d->result) + 1, 520 - k);
    }
    *out = item_new(first);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI fd_addplace(fdobj *d, void *item, int where) { (void)d; (void)item; (void)where; return S_OK; }
static HRESULT WINAPI fd_setdefext(fdobj *d, const wchar *e) { wcpy(d->defext, e ? e : (const wchar *)L"", 16); return S_OK; }
static HRESULT WINAPI fd_close(fdobj *d, HRESULT hr) { (void)d; (void)hr; return S_OK; }
static HRESULT WINAPI fd_setguid(fdobj *d, const GUID *g) { (void)d; (void)g; return S_OK; }
static HRESULT WINAPI fd_clear(fdobj *d) { (void)d; return S_OK; }
static HRESULT WINAPI fd_setfilter(fdobj *d, void *f) { (void)d; (void)f; return S_OK; }
static HRESULT WINAPI fd_getresults(fdobj *d, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!d->have_result) return E_UNEXPECTED;
    itemarray *a = proc_alloc(sizeof *a);
    if (!a) return E_OUTOFMEMORY;
    memset(a, 0, sizeof *a);
    a->vtbl = itemarray_vtbl; a->refs = 1;
    const wchar *second = d->result + wlen(d->result) + 1;
    if (!*second) a->items[a->n++] = item_new(d->result);
    else for (const wchar *n = second; *n && a->n < 64; n += wlen(n) + 1) {
        wchar f[520];
        wcpy(f, d->result, 520);
        int l = wlen(f);
        if (l && f[l - 1] != '\\') { f[l++] = '\\'; f[l] = 0; }
        wcpy(f + l, n, 520 - l);
        a->items[a->n++] = item_new(f);
    }
    *out = a;
    return S_OK;
}
static HRESULT WINAPI fd_notimpl(fdobj *d) { (void)d; return E_NOTIMPL; }
static HRESULT WINAPI fd_saveasitem(fdobj *d, void *item)
{
    wchar p[520];
    if (!item_path(item, p)) return E_INVALIDARG;
    int k = wlen(p);
    while (k > 0 && p[k - 1] != '\\') k--;
    wcpy(d->name, p + k, 260);
    p[k > 3 ? k - 1 : k] = 0;
    wcpy(d->folder, p, 520);
    return S_OK;
}
static const void *const open_vtbl[] = {
    fd_qi, fd_addref, fd_release, fd_show, fd_settypes, fd_settypeindex, fd_gettypeindex, fd_advise, fd_unadvise, fd_setoptions,
    fd_getoptions, fd_setdeffolder, fd_setfolder, fd_getfolder, fd_cursel, fd_setname, fd_getname, fd_settitle, fd_setok,
    fd_setnamelabel, fd_getresult, fd_addplace, fd_setdefext, fd_close, fd_setguid, fd_clear, fd_setfilter,
    fd_getresults, fd_getresults,
};
static const void *const save_vtbl[] = {
    fd_qi, fd_addref, fd_release, fd_show, fd_settypes, fd_settypeindex, fd_gettypeindex, fd_advise, fd_unadvise, fd_setoptions,
    fd_getoptions, fd_setdeffolder, fd_setfolder, fd_getfolder, fd_cursel, fd_setname, fd_getname, fd_settitle, fd_setok,
    fd_setnamelabel, fd_getresult, fd_addplace, fd_setdefext, fd_close, fd_setguid, fd_clear, fd_setfilter,
    fd_saveasitem, fd_notimpl, fd_notimpl, fd_notimpl, fd_notimpl,
};

/* ==== the class factory ============================================================================== */
typedef struct { const void *vtbl; int save; } fdfactory;
static HRESULT WINAPI cf_qi(fdfactory *f, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IClassFactory_)) { *out = f; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI cf_addref(fdfactory *f) { (void)f; return 2; }
static HRESULT WINAPI cf_create(fdfactory *f, IUnknown *outer, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    fdobj *d = proc_alloc(sizeof *d);
    if (!d) return E_OUTOFMEMORY;
    memset(d, 0, sizeof *d);
    d->vtbl = f->save ? save_vtbl : open_vtbl; d->refs = 1; d->save = f->save;
    d->options = f->save ? FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST : FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST;
    HRESULT r = fd_qi(d, iid, out);
    fd_release(d);
    return r;
}
static HRESULT WINAPI cf_lock(fdfactory *f, int lock) { (void)f; (void)lock; return S_OK; }
static const void *const factory_vtbl[] = { cf_qi, cf_addref, cf_addref, cf_create, cf_lock };
static fdfactory open_factory = { factory_vtbl, 0 }, save_factory = { factory_vtbl, 1 };

HRESULT shell32_get_class_object(const CLSID *clsid, const IID *iid, void **out)
{
    fdfactory *f = guid_eq(clsid, &CLSID_FileOpenDialog_) ? &open_factory : guid_eq(clsid, &CLSID_FileSaveDialog_) ? &save_factory : NULL;
    if (!f) return CLASS_E_CLASSNOTAVAILABLE;
    return cf_qi(f, iid, out);
}
