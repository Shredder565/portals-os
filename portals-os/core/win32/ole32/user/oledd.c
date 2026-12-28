/*
 * oledd.c - OLE drag and drop and the OLE clipboard (ole32), on the
 * user32 clipboard and the kernel's drag and drop broker
 * (win32/gui/kernel/clipbrd.c).
 *
 *   RegisterDragDrop / RevokeDragDrop: the IDropTarget is kept in the
 *     window property "OleDropTargetInterface" (as on Windows).
 *   DoDragDrop(IDataObject, IDropSource, ok effects, *effect): a modal loop
 *     with the mouse captured by a hidden window of the calling thread;
 *     IDropSource::QueryContinueDrag (Esc, buttons) and GiveFeedback; the
 *     target under the pointer (the window or its nearest ancestor with a
 *     drop target) gets DragEnter / DragOver / DragLeave / Drop. A target in
 *     this process is called directly; one in another process through the
 *     broker: the data object's HGLOBAL formats are copied to the kernel
 *     when the drag starts, the target's thread gets WM_PORTALS_DRAG and
 *     calls its IDropTarget with a data object that reads them back, and
 *     its DROPEFFECT returns to the source. A window with WS_EX_ACCEPTFILES
 *     (DragAcceptFiles) and no drop target gets WM_DROPFILES when CF_HDROP
 *     is dropped on it. The drag image is a label drawn by the window
 *     manager next to the pointer (the file name or the start of the text).
 *   OleSetClipboard / OleGetClipboard / OleFlushClipboard /
 *     OleIsCurrentClipboard: the data object's formats are put on the
 *     clipboard right away (no delayed rendering through a hidden window);
 *     OleGetClipboard gives the same object back to the process that set
 *     it, and to others a data object with a copy of the clipboard.
 *   ReleaseStgMedium; a data object of our own (portals_data_object_new,
 *     also behind shell32's SHCreateDataObject): SetData/GetData of
 *     HGLOBAL formats, EnumFormatEtc.
 * Not done: drag images from bitmaps (IDragSourceHelper), TYMED_ISTREAM /
 * ISTORAGE / FILE across processes (only HGLOBAL formats travel), marshalled
 * calls (an in-process target on another thread is called on the source's
 * thread).
 */
#include "../../gui/user/u.h"
#include "../com.h"

u64 NtDragDrop(u64, u64, u64, u64, u64, u64);         /* gui/user/clipbrd.c */
u64 NtClipboard(u64, u64, u64, u64, u64, u64);

typedef struct { u16 cfFormat; void *ptd; DWORD dwAspect; LONG lindex; DWORD tymed; } FORMATETC;
typedef struct { DWORD tymed; void *hGlobal; IUnknown *pUnkForRelease; } STGMEDIUM;
typedef struct { LONG x, y; } POINTL;
#define TYMED_HGLOBAL 1
#define TYMED_FILE 2
#define TYMED_ISTREAM 4
#define TYMED_GDI 16
#define DATADIR_GET 1
#define DV_E_FORMATETC ((HRESULT)0x80040064)
#define DV_E_TYMED ((HRESULT)0x80040069)
#define OLE_E_ADVISENOTSUPPORTED ((HRESULT)0x80040003)
#define CLIPBRD_E_CANT_OPEN ((HRESULT)0x800401D0)
#define DRAGDROP_S_DROP ((HRESULT)0x00040100)
#define DRAGDROP_S_CANCEL ((HRESULT)0x00040101)
#define DRAGDROP_S_USEDEFAULTCURSORS ((HRESULT)0x00040102)
#define DRAGDROP_E_NOTREGISTERED ((HRESULT)0x80040100)
#define DRAGDROP_E_ALREADYREGISTERED ((HRESULT)0x80040101)
#define DRAGDROP_E_INVALIDHWND ((HRESULT)0x80040102)
#define MK_ALT 0x20

DEFINE_GUID_(IID_IDataObject_, 0x0000010E, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);
DEFINE_GUID_(IID_IEnumFORMATETC_, 0x00000103, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);

typedef struct IDataObject IDataObject;
typedef struct IEnumFORMATETC IEnumFORMATETC;
typedef struct {
    HRESULT (WINAPI *QueryInterface)(IDataObject *, const IID *, void **);
    u32 (WINAPI *AddRef)(IDataObject *);
    u32 (WINAPI *Release)(IDataObject *);
    HRESULT (WINAPI *GetData)(IDataObject *, FORMATETC *, STGMEDIUM *);
    HRESULT (WINAPI *GetDataHere)(IDataObject *, FORMATETC *, STGMEDIUM *);
    HRESULT (WINAPI *QueryGetData)(IDataObject *, FORMATETC *);
    HRESULT (WINAPI *GetCanonicalFormatEtc)(IDataObject *, FORMATETC *, FORMATETC *);
    HRESULT (WINAPI *SetData)(IDataObject *, FORMATETC *, STGMEDIUM *, BOOL);
    HRESULT (WINAPI *EnumFormatEtc)(IDataObject *, DWORD, IEnumFORMATETC **);
    HRESULT (WINAPI *DAdvise)(IDataObject *, FORMATETC *, DWORD, void *, DWORD *);
    HRESULT (WINAPI *DUnadvise)(IDataObject *, DWORD);
    HRESULT (WINAPI *EnumDAdvise)(IDataObject *, void **);
} IDataObjectVtbl;
struct IDataObject { const IDataObjectVtbl *lpVtbl; };
typedef struct {
    HRESULT (WINAPI *QueryInterface)(IEnumFORMATETC *, const IID *, void **);
    u32 (WINAPI *AddRef)(IEnumFORMATETC *);
    u32 (WINAPI *Release)(IEnumFORMATETC *);
    HRESULT (WINAPI *Next)(IEnumFORMATETC *, u32, FORMATETC *, u32 *);
    HRESULT (WINAPI *Skip)(IEnumFORMATETC *, u32);
    HRESULT (WINAPI *Reset)(IEnumFORMATETC *);
    HRESULT (WINAPI *Clone)(IEnumFORMATETC *, IEnumFORMATETC **);
} IEnumFORMATETCVtbl;
struct IEnumFORMATETC { const IEnumFORMATETCVtbl *lpVtbl; };
typedef struct IDropSource IDropSource;
typedef struct {
    HRESULT (WINAPI *QueryInterface)(IDropSource *, const IID *, void **);
    u32 (WINAPI *AddRef)(IDropSource *);
    u32 (WINAPI *Release)(IDropSource *);
    HRESULT (WINAPI *QueryContinueDrag)(IDropSource *, BOOL, DWORD);
    HRESULT (WINAPI *GiveFeedback)(IDropSource *, DWORD);
} IDropSourceVtbl;
struct IDropSource { const IDropSourceVtbl *lpVtbl; };
typedef struct IDropTarget IDropTarget;
typedef struct {
    HRESULT (WINAPI *QueryInterface)(IDropTarget *, const IID *, void **);
    u32 (WINAPI *AddRef)(IDropTarget *);
    u32 (WINAPI *Release)(IDropTarget *);
    HRESULT (WINAPI *DragEnter)(IDropTarget *, IDataObject *, DWORD, POINTL, DWORD *);
    HRESULT (WINAPI *DragOver)(IDropTarget *, DWORD, POINTL, DWORD *);
    HRESULT (WINAPI *DragLeave)(IDropTarget *);
    HRESULT (WINAPI *Drop)(IDropTarget *, IDataObject *, DWORD, POINTL, DWORD *);
} IDropTargetVtbl;
struct IDropTarget { const IDropTargetVtbl *lpVtbl; };

static const wchar PROP_TARGET[] = { 'O', 'l', 'e', 'D', 'r', 'o', 'p', 'T', 'a', 'r', 'g', 'e', 't', 'I', 'n', 't', 'e', 'r', 'f', 'a', 'c', 'e', 0 };

/* user32 / kernel32 functions (static in their files: by name) */
typedef HANDLE (WINAPI *getprop_fn)(HWND, const wchar *);
typedef BOOL (WINAPI *setprop_fn)(HWND, const wchar *, HANDLE);
typedef HANDLE (WINAPI *removeprop_fn)(HWND, const wchar *);
typedef BOOL (WINAPI *bool_v_fn)(void);
typedef BOOL (WINAPI *open_fn)(HWND);
typedef HANDLE (WINAPI *setcd_fn)(UINT, HANDLE);
typedef HANDLE (WINAPI *getcd_fn)(UINT);
typedef UINT (WINAPI *enumcf_fn)(UINT);
typedef DWORD (WINAPI *seq_fn)(void);
typedef HWND (WINAPI *wfp_fn)(POINT);
typedef BOOL (WINAPI *gcp_fn)(POINT *);
typedef short (WINAPI *aks_fn)(int);
typedef HCURSOR (WINAPI *setcursor_fn)(HCURSOR);
typedef HCURSOR (WINAPI *loadcursor_fn)(HINSTANCE, const wchar *);
typedef DWORD (WINAPI *gpid_fn)(void);
typedef BOOL (WINAPI *delobj_fn)(HGDIOBJ);
typedef BOOL (WINAPI *peek_fn)(MSG *, HWND, UINT, UINT, UINT);
#define UFN(var, name, type) DLLFN(var, "user32.dll", name, type)

static void *gl_copy(const void *p, size_t n)
{
    void *h = clip_galloc(n);
    void *d = clip_glock(h);
    if (!d) { clip_gfree(h); return NULL; }
    if (n) memcpy(d, p, n);
    clip_gunlock(h);
    return h;
}
static void *gl_dup(void *h)
{
    size_t n = clip_gsize(h);
    void *p = clip_glock(h);
    if (!p) return NULL;
    void *r = gl_copy(p, n);
    clip_gunlock(h);
    return r;
}

static void WINAPI ReleaseStgMedium(STGMEDIUM *m)
{
    if (!m) return;
    if (m->pUnkForRelease) m->pUnkForRelease->lpVtbl->Release(m->pUnkForRelease);
    else if (m->tymed == TYMED_HGLOBAL && m->hGlobal) clip_gfree(m->hGlobal);
    else if (m->tymed == TYMED_GDI && m->hGlobal) { DLLFN(d, "gdi32.dll", "DeleteObject", delobj_fn); if (d) d(m->hGlobal); }
    else if ((m->tymed == TYMED_ISTREAM) && m->hGlobal) ((IUnknown *)m->hGlobal)->lpVtbl->Release((IUnknown *)m->hGlobal);
    else if (m->tymed == TYMED_FILE && m->hGlobal) CoTaskMemFree(m->hGlobal);
    memset(m, 0, sizeof *m);
}

/* ==== FORMATETC enumerator ================================================ */
typedef struct { IEnumFORMATETC i; u32 refs; int n, pos; FORMATETC f[]; } fenum;
static HRESULT WINAPI fe_qi(IEnumFORMATETC *t, const IID *iid, void **o)
{
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IEnumFORMATETC_)) { *o = t; t->lpVtbl->AddRef(t); return S_OK; }
    *o = NULL; return E_NOINTERFACE;
}
static u32 WINAPI fe_addref(IEnumFORMATETC *t) { return ++((fenum *)t)->refs; }
static u32 WINAPI fe_release(IEnumFORMATETC *t) { fenum *e = (fenum *)t; u32 r = --e->refs; if (!r) proc_free(e); return r; }
static HRESULT WINAPI fe_next(IEnumFORMATETC *t, u32 n, FORMATETC *out, u32 *got)
{
    fenum *e = (fenum *)t;
    u32 k = 0;
    while (k < n && e->pos < e->n) out[k++] = e->f[e->pos++];
    if (got) *got = k;
    return k == n ? S_OK : S_FALSE;
}
static HRESULT WINAPI fe_skip(IEnumFORMATETC *t, u32 n) { fenum *e = (fenum *)t; e->pos += (int)n; if (e->pos > e->n) { e->pos = e->n; return S_FALSE; } return S_OK; }
static HRESULT WINAPI fe_reset(IEnumFORMATETC *t) { ((fenum *)t)->pos = 0; return S_OK; }
static IEnumFORMATETC *fenum_new(const FORMATETC *f, int n);
static HRESULT WINAPI fe_clone(IEnumFORMATETC *t, IEnumFORMATETC **o)
{
    fenum *e = (fenum *)t;
    *o = fenum_new(e->f, e->n);
    if (!*o) return E_OUTOFMEMORY;
    ((fenum *)*o)->pos = e->pos;
    return S_OK;
}
static const IEnumFORMATETCVtbl fe_vtbl = { fe_qi, fe_addref, fe_release, fe_next, fe_skip, fe_reset, fe_clone };
static IEnumFORMATETC *fenum_new(const FORMATETC *f, int n)
{
    fenum *e = proc_alloc(sizeof *e + sizeof(FORMATETC) * (size_t)(n ? n : 1));
    if (!e) return NULL;
    e->i.lpVtbl = &fe_vtbl; e->refs = 1; e->n = n; e->pos = 0;
    if (n) memcpy(e->f, f, sizeof(FORMATETC) * (size_t)n);
    return &e->i;
}
static HRESULT WINAPI SHCreateStdEnumFmtEtc(u32 n, const FORMATETC *f, IEnumFORMATETC **out)
{
    if (!out) return E_POINTER;
    *out = fenum_new(f, (int)n);
    return *out ? S_OK : E_OUTOFMEMORY;
}

/* ==== our data object ===================================================== *
 * Formats with HGLOBAL data; kind 1 = the clipboard snapshot, 2 = the data of
 * a drag from another process (read from the broker when asked for). */
typedef struct { FORMATETC fe; void *h; int loaded; } dentry;
typedef struct { IDataObject i; u32 refs; int kind, n, cap; dentry *e; } dobj;

static int dobj_find(dobj *d, u16 cf)
{
    for (int k = 0; k < d->n; k++) if (d->e[k].fe.cfFormat == cf) return k;
    return -1;
}
static int dobj_add(dobj *d, u16 cf, void *h)
{
    int k = dobj_find(d, cf);
    if (k < 0) {
        if (d->n == d->cap) {
            int nc = d->cap ? d->cap * 2 : 8;
            dentry *ne = proc_alloc(sizeof(dentry) * (size_t)nc);
            if (!ne) return -1;
            if (d->e) { memcpy(ne, d->e, sizeof(dentry) * (size_t)d->n); proc_free(d->e); }
            d->e = ne; d->cap = nc;
        }
        k = d->n++;
        memset(&d->e[k], 0, sizeof d->e[k]);
        d->e[k].fe.cfFormat = cf; d->e[k].fe.dwAspect = 1; d->e[k].fe.lindex = -1; d->e[k].fe.tymed = TYMED_HGLOBAL;
    } else if (d->e[k].h) clip_gfree(d->e[k].h);
    d->e[k].h = h; d->e[k].loaded = h != NULL;
    return k;
}
static HRESULT WINAPI do_qi(IDataObject *t, const IID *iid, void **o)
{
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IDataObject_)) { *o = t; t->lpVtbl->AddRef(t); return S_OK; }
    *o = NULL; return E_NOINTERFACE;
}
static u32 WINAPI do_addref(IDataObject *t) { return ++((dobj *)t)->refs; }
static u32 WINAPI do_release(IDataObject *t)
{
    dobj *d = (dobj *)t;
    u32 r = --d->refs;
    if (!r) { for (int k = 0; k < d->n; k++) if (d->e[k].h) clip_gfree(d->e[k].h); proc_free(d->e); proc_free(d); }
    return r;
}
static void *dobj_load(dobj *d, int k)
{
    if (d->e[k].loaded) return d->e[k].h;
    if (d->kind == 2) {                                      /* from the broker */
        u16 cf = d->e[k].fe.cfFormat;
        u64 n = NtDragDrop(DD_GETDATA, cf, 0, 0, 0, 0);
        if ((s64)n >= 0) {
            void *h = clip_galloc(n);
            void *p = clip_glock(h);
            if (p && NtDragDrop(DD_GETDATA, cf, KA(p), n, 0, 0) == n) { clip_gunlock(h); d->e[k].h = h; }
            else { if (p) clip_gunlock(h); clip_gfree(h); }
        }
        d->e[k].loaded = 1;
    }
    return d->e[k].h;
}
static HRESULT WINAPI do_getdata(IDataObject *t, FORMATETC *f, STGMEDIUM *m)
{
    dobj *d = (dobj *)t;
    if (!f || !m) return E_INVALIDARG;
    int k = dobj_find(d, f->cfFormat);
    if (k < 0) return DV_E_FORMATETC;
    if (!(f->tymed & TYMED_HGLOBAL)) return DV_E_TYMED;
    void *h = dobj_load(d, k);
    if (!h) return DV_E_FORMATETC;
    m->tymed = TYMED_HGLOBAL; m->pUnkForRelease = NULL;
    m->hGlobal = gl_dup(h);
    return m->hGlobal ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI do_getdatahere(IDataObject *t, FORMATETC *f, STGMEDIUM *m)
{
    dobj *d = (dobj *)t;
    if (!f || !m || m->tymed != TYMED_HGLOBAL || !m->hGlobal) return DV_E_TYMED;
    int k = dobj_find(d, f->cfFormat);
    void *h = k >= 0 ? dobj_load(d, k) : NULL;
    if (!h) return DV_E_FORMATETC;
    size_t n = clip_gsize(h);
    if (clip_gsize(m->hGlobal) < n) return (HRESULT)0x80030070;     /* STG_E_MEDIUMFULL */
    void *s = clip_glock(h), *o = clip_glock(m->hGlobal);
    if (s && o) memcpy(o, s, n);
    clip_gunlock(h); clip_gunlock(m->hGlobal);
    return S_OK;
}
static HRESULT WINAPI do_querygetdata(IDataObject *t, FORMATETC *f)
{
    if (!f) return E_INVALIDARG;
    if (dobj_find((dobj *)t, f->cfFormat) < 0) return DV_E_FORMATETC;
    return (f->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
}
static HRESULT WINAPI do_canonical(IDataObject *t, FORMATETC *a, FORMATETC *b) { (void)t; if (b && a) { *b = *a; b->ptd = NULL; } return (HRESULT)0x00040130; }   /* DATA_S_SAMEFORMATETC */
static HRESULT WINAPI do_setdata(IDataObject *t, FORMATETC *f, STGMEDIUM *m, BOOL release)
{
    dobj *d = (dobj *)t;
    if (!f || !m) return E_INVALIDARG;
    if (m->tymed != TYMED_HGLOBAL) return DV_E_TYMED;
    void *h = release ? m->hGlobal : gl_dup(m->hGlobal);
    if (!h || dobj_add(d, f->cfFormat, h) < 0) return E_OUTOFMEMORY;
    if (release && m->pUnkForRelease) m->pUnkForRelease->lpVtbl->Release(m->pUnkForRelease);
    return S_OK;
}
static HRESULT WINAPI do_enum(IDataObject *t, DWORD dir, IEnumFORMATETC **o)
{
    dobj *d = (dobj *)t;
    if (!o) return E_POINTER;
    if (dir != DATADIR_GET) { *o = NULL; return E_NOTIMPL; }
    FORMATETC f[64];
    int n = 0;
    for (int k = 0; k < d->n && n < 64; k++) f[n++] = d->e[k].fe;
    *o = fenum_new(f, n);
    return *o ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI do_dadvise(IDataObject *t, FORMATETC *f, DWORD a, void *s, DWORD *c) { (void)t; (void)f; (void)a; (void)s; if (c) *c = 0; return OLE_E_ADVISENOTSUPPORTED; }
static HRESULT WINAPI do_dunadvise(IDataObject *t, DWORD c) { (void)t; (void)c; return OLE_E_ADVISENOTSUPPORTED; }
static HRESULT WINAPI do_enumdadvise(IDataObject *t, void **o) { (void)t; if (o) *o = NULL; return OLE_E_ADVISENOTSUPPORTED; }
static const IDataObjectVtbl do_vtbl = { do_qi, do_addref, do_release, do_getdata, do_getdatahere, do_querygetdata, do_canonical,
                                         do_setdata, do_enum, do_dadvise, do_dunadvise, do_enumdadvise };

IDataObject *portals_data_object_new(void)
{
    dobj *d = proc_alloc(sizeof *d);
    if (!d) return NULL;
    memset(d, 0, sizeof *d);
    d->i.lpVtbl = &do_vtbl; d->refs = 1;
    return &d->i;
}

/* ==== the OLE clipboard =================================================== */
static IDataObject *ole_clip;               /* what this process put there */
static DWORD ole_clip_seq;

static HRESULT WINAPI OleSetClipboard(IDataObject *d)
{
    UFN(open, "OpenClipboard", open_fn);
    UFN(empty, "EmptyClipboard", bool_v_fn);
    UFN(close, "CloseClipboard", bool_v_fn);
    UFN(setcd, "SetClipboardData", setcd_fn);
    UFN(seq, "GetClipboardSequenceNumber", seq_fn);
    if (!open || !open(NULL)) return CLIPBRD_E_CANT_OPEN;
    empty();
    if (ole_clip) { ole_clip->lpVtbl->Release(ole_clip); ole_clip = NULL; }
    if (d) {
        IEnumFORMATETC *en = NULL;
        if (SUCCEEDED(d->lpVtbl->EnumFormatEtc(d, DATADIR_GET, &en)) && en) {
            FORMATETC f;
            u32 got;
            while (en->lpVtbl->Next(en, 1, &f, &got) == S_OK && got == 1) {
                STGMEDIUM m;
                memset(&m, 0, sizeof m);
                if (f.tymed & TYMED_HGLOBAL) {
                    FORMATETC q = f; q.tymed = TYMED_HGLOBAL;
                    if (SUCCEEDED(d->lpVtbl->GetData(d, &q, &m)) && m.tymed == TYMED_HGLOBAL) { void *h = gl_dup(m.hGlobal); if (h) setcd(f.cfFormat, h); }
                } else if ((f.tymed & TYMED_GDI) && f.cfFormat == CF_BITMAP) {
                    if (SUCCEEDED(d->lpVtbl->GetData(d, &f, &m)) && m.tymed == TYMED_GDI) setcd(CF_BITMAP, m.hGlobal);
                }
                ReleaseStgMedium(&m);
            }
            en->lpVtbl->Release(en);
        }
        d->lpVtbl->AddRef(d);
        ole_clip = d;
    }
    close();
    ole_clip_seq = seq();
    return S_OK;
}

static HRESULT WINAPI OleGetClipboard(IDataObject **out)
{
    if (!out) return E_INVALIDARG;
    UFN(seq, "GetClipboardSequenceNumber", seq_fn);
    if (ole_clip && seq() == ole_clip_seq) { ole_clip->lpVtbl->AddRef(ole_clip); *out = ole_clip; return S_OK; }
    UFN(open, "OpenClipboard", open_fn);
    UFN(close, "CloseClipboard", bool_v_fn);
    UFN(getcd, "GetClipboardData", getcd_fn);
    UFN(enumcf, "EnumClipboardFormats", enumcf_fn);
    *out = NULL;
    if (!open || !open(NULL)) return CLIPBRD_E_CANT_OPEN;
    IDataObject *o = portals_data_object_new();
    dobj *d = (dobj *)o;
    if (d) {
        d->kind = 1;
        for (UINT f = enumcf(0); f; f = enumcf(f)) {
            if (f == CF_BITMAP) continue;                    /* as CF_DIB (HGLOBAL) */
            void *h = getcd(f);
            if (h) { void *c = gl_dup(h); if (c) dobj_add(d, (u16)f, c); }
        }
    }
    close();
    *out = o;
    return o ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI OleFlushClipboard(void)
{
    if (ole_clip) { ole_clip->lpVtbl->Release(ole_clip); ole_clip = NULL; }    /* the data is on the clipboard already */
    return S_OK;
}
static HRESULT WINAPI OleIsCurrentClipboard(IDataObject *d)
{
    UFN(seq, "GetClipboardSequenceNumber", seq_fn);
    return d && d == ole_clip && seq() == ole_clip_seq ? S_OK : S_FALSE;
}

/* ==== drop targets ======================================================== */
static HRESULT WINAPI RegisterDragDrop(HWND h, IDropTarget *t)
{
    UFN(getprop, "GetPropW", getprop_fn);
    UFN(setprop, "SetPropW", setprop_fn);
    if (!t) return E_INVALIDARG;
    if (!IsWindow(h)) return DRAGDROP_E_INVALIDHWND;
    if (getprop(h, PROP_TARGET)) return DRAGDROP_E_ALREADYREGISTERED;
    t->lpVtbl->AddRef(t);
    setprop(h, PROP_TARGET, (void *)t);
    extern LRESULT portals_dd_target_hook(HWND, WPARAM, LPARAM);
    user_dd_hook = portals_dd_target_hook;
    return S_OK;
}
static HRESULT WINAPI RevokeDragDrop(HWND h)
{
    UFN(removeprop, "RemovePropW", removeprop_fn);
    if (!IsWindow(h)) return DRAGDROP_E_INVALIDHWND;
    IDropTarget *t = (void *)removeprop(h, PROP_TARGET);
    if (!t) return DRAGDROP_E_NOTREGISTERED;
    t->lpVtbl->Release(t);
    return S_OK;
}

/* the target side of a drag from another process: WM_PORTALS_DRAG (gui/user/clipbrd.c) */
static IDataObject *remote_data;
static IDataObject *remote_object(void)
{
    if (remote_data) return remote_data;
    IDataObject *o = portals_data_object_new();
    dobj *d = (dobj *)o;
    if (!d) return NULL;
    d->kind = 2;
    for (int i = 0; ; i++) {
        UINT f = (UINT)NtDragDrop(DD_ENUM, (u64)i, 0, 0, 0, 0);
        if (!f) break;
        int k = dobj_add(d, (u16)f, NULL);
        if (k >= 0) d->e[k].loaded = 0;
    }
    remote_data = o;
    return o;
}
LRESULT portals_dd_target_hook(HWND h, WPARAM wp, LPARAM lp)
{
    UFN(getprop, "GetPropW", getprop_fn);
    int op = (int)(wp & 0xFF);
    DWORD keys = (DWORD)((wp >> 8) & 0xFF), eff = (DWORD)((wp >> 16) & 0xFFFF);
    POINTL pt = { (short)(lp & 0xFFFF), (short)((lp >> 16) & 0xFFFF) };
    IDropTarget *t = getprop ? (void *)getprop(h, PROP_TARGET) : NULL;
    if (!t) { NtDragDrop(DD_REPLY, 0, 0, 0, 0, 0); return 0; }
    HRESULT hr = S_OK;
    switch (op) {
    case DDO_ENTER: {
        if (remote_data) { remote_data->lpVtbl->Release(remote_data); remote_data = NULL; }
        IDataObject *o = remote_object();
        hr = o ? t->lpVtbl->DragEnter(t, o, keys, pt, &eff) : E_OUTOFMEMORY;
        break;
    }
    case DDO_OVER: hr = t->lpVtbl->DragOver(t, keys, pt, &eff); break;
    case DDO_LEAVE:
        t->lpVtbl->DragLeave(t);
        eff = 0;
        if (remote_data) { remote_data->lpVtbl->Release(remote_data); remote_data = NULL; }
        break;
    case DDO_DROP: {
        IDataObject *o = remote_object();
        hr = o ? t->lpVtbl->Drop(t, o, keys, pt, &eff) : E_OUTOFMEMORY;
        if (remote_data) { remote_data->lpVtbl->Release(remote_data); remote_data = NULL; }
        break;
    }
    }
    if (FAILED(hr)) eff = 0;
    NtDragDrop(DD_REPLY, eff, 0, 0, 0, 0);
    return 0;
}

/* ==== DoDragDrop ========================================================== */
typedef struct { HWND hwnd; IDropTarget *t; int remote, files; } target_t;

static int same_process(HWND h)
{
    wnd_info i;
    DLLFN(gpid, "kernel32.dll", "GetCurrentProcessId", gpid_fn);
    return SYS(NtWndInfo, h, &i) && gpid && i.pid == gpid();
}

static void find_target(POINT p, int has_hdrop, target_t *out)
{
    UFN(wfp, "WindowFromPoint", wfp_fn);
    UFN(getprop, "GetPropW", getprop_fn);
    memset(out, 0, sizeof *out);
    for (HWND h = wfp(p); h && IsWindow(h); h = GetParent(h)) {
        IDropTarget *t = (void *)getprop(h, PROP_TARGET);
        if (t) {
            out->hwnd = h;
            if (same_process(h)) out->t = t; else out->remote = 1;
            return;
        }
        wnd_info i;
        if (has_hdrop && SYS(NtWndInfo, h, &i) && (i.exstyle & WS_EX_ACCEPTFILES)) { out->hwnd = h; out->files = 1; return; }
        if (!SYS(NtWndInfo, h, &i) || !(i.style & WS_CHILD)) break;
    }
}

static DWORD tgt_call(target_t *tg, int op, IDataObject *data, DWORD keys, POINT p, DWORD allowed)
{
    POINTL pl = { p.x, p.y };
    DWORD eff = allowed;
    if (tg->t) {
        HRESULT hr = S_OK;
        if (op == DDO_ENTER) hr = tg->t->lpVtbl->DragEnter(tg->t, data, keys, pl, &eff);
        else if (op == DDO_OVER) hr = tg->t->lpVtbl->DragOver(tg->t, keys, pl, &eff);
        else if (op == DDO_LEAVE) { tg->t->lpVtbl->DragLeave(tg->t); eff = 0; }
        else hr = tg->t->lpVtbl->Drop(tg->t, data, keys, pl, &eff);
        return FAILED(hr) ? 0 : eff & allowed;
    }
    if (tg->remote)
        return (DWORD)NtDragDrop(DD_SEND, KA(tg->hwnd), (u64)op, (u64)keys | (u64)allowed << 32, (u64)(u32)p.x | (u64)(u32)p.y << 32, 0) & allowed;
    if (tg->files) return op == DDO_LEAVE ? 0 : (allowed & 1 ? 1 : allowed & (DWORD)-(int)allowed);    /* DROPEFFECT_COPY */
    return 0;
}

/* the label of the drag image: the first file's name, or the start of the text */
static void drag_label(IDataObject *d, wchar *out, int n)
{
    FORMATETC f = { CF_HDROP, NULL, 1, -1, TYMED_HGLOBAL };
    STGMEDIUM m;
    out[0] = 0;
    memset(&m, 0, sizeof m);
    if (SUCCEEDED(d->lpVtbl->GetData(d, &f, &m))) {
        const u8 *p = clip_glock(m.hGlobal);
        if (p) {
            DWORD off = *(const DWORD *)p; int wide = *(const int *)(p + 16);
            wchar name[260]; int k = 0, files = 0;
            if (wide) { const wchar *s = (const wchar *)(p + off); for (; *s && k < 259; s++) name[k++] = *s; for (const wchar *q = (const wchar *)(p + off); *q; q += wlen(q) + 1) files++; }
            else { const char *s = (const char *)(p + off); char tmp[260]; int j = 0; for (; *s && j < 259; s++) tmp[j++] = *s; tmp[j] = 0; a2w(tmp, name, 260); k = wlen(name); files = 1; }
            name[k] = 0;
            const wchar *base = name;
            for (int i = 0; name[i]; i++) if (name[i] == '\\' || name[i] == '/') base = name + i + 1;
            wcpy(out, base, n);
            if (files > 1) { char more[16]; fmt_snprintf(more, sizeof more, " +%d", files - 1); int l = wlen(out); a2w(more, out + l, n - l); }
            clip_gunlock(m.hGlobal);
        }
        ReleaseStgMedium(&m);
        if (out[0]) return;
    }
    f.cfFormat = CF_UNICODETEXT;
    memset(&m, 0, sizeof m);
    if (SUCCEEDED(d->lpVtbl->GetData(d, &f, &m))) {
        const wchar *p = clip_glock(m.hGlobal);
        if (p) {
            int k = 0;
            while (p[k] && p[k] != '\r' && p[k] != '\n' && k < n - 4 && k < 32) { out[k] = p[k]; k++; }
            if (p[k] && p[k] != '\r' && p[k] != '\n') { out[k++] = '.'; out[k++] = '.'; out[k++] = '.'; }
            out[k] = 0;
            clip_gunlock(m.hGlobal);
        }
        ReleaseStgMedium(&m);
    }
    if (!out[0]) a2w("Data", out, n);
}

static LRESULT WINAPI tracker_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) { return DefWindowProcW(h, m, wp, lp); }

static HRESULT WINAPI DoDragDrop(IDataObject *data, IDropSource *src, DWORD ok, DWORD *effect)
{
    if (!data || !src || !effect) return E_INVALIDARG;
    *effect = 0;
    UFN(gcp, "GetCursorPos", gcp_fn);
    UFN(aks, "GetAsyncKeyState", aks_fn);
    UFN(setcur, "SetCursor", setcursor_fn);
    UFN(loadcur, "LoadCursorW", loadcursor_fn);
    UFN(peek, "PeekMessageW", peek_fn);
    /* the dragged data for targets in other processes (HGLOBAL formats only) */
    wchar label[64];
    drag_label(data, label, 64);
    NtDragDrop(DD_BEGIN, KA(label), 0, 0, 0, 0);
    int has_hdrop = 0, nfmt = 0;
    IEnumFORMATETC *en = NULL;
    if (SUCCEEDED(data->lpVtbl->EnumFormatEtc(data, DATADIR_GET, &en)) && en) {
        FORMATETC f;
        u32 got;
        while (en->lpVtbl->Next(en, 1, &f, &got) == S_OK && got == 1) {
            if (!(f.tymed & TYMED_HGLOBAL)) continue;
            STGMEDIUM m;
            memset(&m, 0, sizeof m);
            f.tymed = TYMED_HGLOBAL;
            if (SUCCEEDED(data->lpVtbl->GetData(data, &f, &m)) && m.tymed == TYMED_HGLOBAL) {
                void *p = clip_glock(m.hGlobal);
                if (p) { NtDragDrop(DD_SETDATA, f.cfFormat, KA(p), clip_gsize(m.hGlobal), 0, 0); clip_gunlock(m.hGlobal); nfmt++; }
                if (f.cfFormat == CF_HDROP) has_hdrop = 1;
            }
            ReleaseStgMedium(&m);
        }
        en->lpVtbl->Release(en);
    }
    char lb[80];
    w2a(label, lb, sizeof lb);
    gui_log("[gui] drag started: \"%s\", %d formats\n", lb, nfmt);
    /* a hidden window of this thread holds the mouse */
    static int registered;
    static const wchar cls[] = { 'P', 'o', 'r', 't', 'a', 'l', 's', 'D', 'r', 'a', 'g', 0 };
    if (!registered) {
        WNDCLASSEX_ wc;
        memset(&wc, 0, sizeof wc);
        wc.cbSize = sizeof wc; wc.lpfnWndProc = tracker_proc; wc.lpszClassName = cls;
        typedef ATOM_ (WINAPI *rc_fn)(const WNDCLASSEX_ *);
        UFN(rc, "RegisterClassExW", rc_fn);
        rc(&wc);
        registered = 1;
    }
    HWND tracker = CreateWindowExW(WS_EX_TOOLWINDOW, cls, cls, WS_POPUP, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    SetCapture(tracker);
    DWORD keys = MK_LBUTTON;
    if (aks(VK_RBUTTON) & 0x8000) keys = MK_RBUTTON;
    if (aks(VK_LBUTTON) & 0x8000) keys |= MK_LBUTTON;
    target_t cur;
    memset(&cur, 0, sizeof cur);
    POINT p;
    gcp(&p);
    DWORD eff = 0;
    HRESULT result = DRAGDROP_S_CANCEL;
    int esc = 0, first = 1;
    for (;;) {
        DWORD k = keys;
        if (aks(VK_SHIFT) & 0x8000) k |= MK_SHIFT;
        if (aks(VK_CONTROL) & 0x8000) k |= MK_CONTROL;
        if (aks(VK_MENU) & 0x8000) k |= MK_ALT;
        HRESULT q = src->lpVtbl->QueryContinueDrag(src, esc, k);
        if (q == DRAGDROP_S_DROP || q == DRAGDROP_S_CANCEL) {
            if (q == DRAGDROP_S_DROP && cur.hwnd && eff) {
                if (cur.files) {
                    NtDragDrop(DD_DROPFILES, KA(cur.hwnd), (u64)(u32)p.x | (u64)(u32)p.y << 32, 0, 0, 0);
                    *effect = 1;
                } else *effect = tgt_call(&cur, DDO_DROP, data, k, p, ok);
                result = DRAGDROP_S_DROP;
            } else if (cur.hwnd) tgt_call(&cur, DDO_LEAVE, data, k, p, ok);
            if (result != DRAGDROP_S_DROP) *effect = 0;
            break;
        }
        target_t nt;
        find_target(p, has_hdrop, &nt);
        if (first || nt.hwnd != cur.hwnd) {
            if (cur.hwnd) tgt_call(&cur, DDO_LEAVE, data, k, p, ok);
            cur = nt;
            eff = cur.hwnd ? tgt_call(&cur, DDO_ENTER, data, k, p, ok) : 0;
            if (cur.hwnd) gui_log("[gui] drag over a %s target, effect %u\n", cur.files ? "WM_DROPFILES" : cur.remote ? "remote" : "local", (unsigned)eff);
            first = 0;
        } else if (cur.hwnd) eff = tgt_call(&cur, DDO_OVER, data, k, p, ok);
        if (src->lpVtbl->GiveFeedback(src, eff) == DRAGDROP_S_USEDEFAULTCURSORS && setcur && loadcur)
            setcur(loadcur(NULL, (const wchar *)(ULONG_PTR)(eff ? 32512 : 32648)));      /* IDC_ARROW / IDC_NO */
        NtDragDrop(DD_IMAGE, 1, eff != 0, KA(label), 0, 0);
        /* wait for the pointer, a button or a key */
        MSG m;
        int moved = 0;
        while (!moved) {
            if (!peek(&m, NULL, 0, 0, PM_REMOVE)) {
                MSG w;                                   /* sleep until input comes (or 50 ms: the buttons are polled) */
                if (SYS(NtGetMessage, &w, 0, 0, 0, GMF_NOWAIT_INPUT, 50) == GM_SENT) send_msg(w.hwnd, w.message, w.wParam, w.lParam);
                if (!(aks(VK_LBUTTON) & 0x8000) && (keys & MK_LBUTTON) && !(aks(VK_RBUTTON) & 0x8000)) { keys &= ~(DWORD)MK_LBUTTON; moved = 1; }
                continue;
            }
            if (m.message == WM_QUIT) { PostQuitMessage((int)m.wParam); esc = 1; moved = 1; break; }
            if (m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST) {
                keys = (DWORD)(m.wParam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON));
                if (m.message == WM_LBUTTONUP) keys &= ~(DWORD)MK_LBUTTON;
                if (m.message == WM_RBUTTONUP) keys &= ~(DWORD)MK_RBUTTON;
                gcp(&p);
                moved = 1;
            } else if (m.message == WM_KEYDOWN || m.message == WM_KEYUP || m.message == WM_SYSKEYDOWN || m.message == WM_SYSKEYUP) {
                if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) esc = 1;
                moved = 1;
            } else { TranslateMessage(&m); DispatchMessageW(&m); }
        }
    }
    gui_log("[gui] drag ended: %s, effect %u\n", result == DRAGDROP_S_DROP ? "dropped" : "cancelled", (unsigned)*effect);
    NtDragDrop(DD_END, 0, 0, 0, 0, 0);
    ReleaseCapture();
    DestroyWindow(tracker);
    return result;
}

#define E(n) { #n, (void *)n }
static const export_t oledd_exports[] = {
    E(DoDragDrop), E(OleFlushClipboard), E(OleGetClipboard), E(OleIsCurrentClipboard), E(OleSetClipboard),
    E(RegisterDragDrop), E(ReleaseStgMedium), E(RevokeDragDrop),
    { NULL, NULL }
};
USER_DLL(ole32dd, "ole32.dll", oledd_exports);
USER_DLL(combasedd, "combase.dll", oledd_exports);
static const export_t shell_enum_exports[] = { E(SHCreateStdEnumFmtEtc), { NULL, NULL } };
USER_DLL(shell32dd, "shell32.dll", shell_enum_exports);
