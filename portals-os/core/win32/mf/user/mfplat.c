/*
 * mfplat.c - mfplat.dll, the Media Foundation platform subset that a simple
 * player needs, inside portals.dll: MFStartup / MFShutdown, attribute
 * stores (IMFAttributes), media types (IMFMediaType), samples (IMFSample),
 * memory buffers (IMFMediaBuffer, also IMF2DBuffer is not offered), wave
 * format conversions, MFGetSystemTime. The source reader is srcreader.c.
 */
#include "mfint.h"
#include "codec.h"

#define MF_E_NO_SAMPLE_DURATION_ ((HRESULT)0xC00D36E4)
#define MF_E_NO_SAMPLE_TIMESTAMP_ ((HRESULT)0xC00D36E5)
static volatile u32 started;
int mf_started(void) { return started != 0; }

/* ==== the attribute store =================================================================== */
static mfitem *find(mfobj *o, const GUID *k)
{
    for (u32 i = 0; i < o->n; i++) if (guid_eq(&o->items[i].key, k)) return &o->items[i];
    return NULL;
}
static void item_clear(mfitem *it)
{
    if (it->vt == VT_LPWSTR_ && it->v.s) proc_free(it->v.s);
    if (it->vt == VT_BLOBU1_ && it->v.blob.p) proc_free(it->v.blob.p);
    if (it->vt == VT_UNKNOWN_ && it->v.unk) it->v.unk->lpVtbl->Release(it->v.unk);
    it->vt = 0;
}
/* a slot for key (existing one cleared), lock held */
static mfitem *slot(mfobj *o, const GUID *k)
{
    mfitem *it = find(o, k);
    if (it) { item_clear(it); return it; }
    if (o->n == o->cap) {
        u32 nc = o->cap ? o->cap * 2 : 8;
        mfitem *n = proc_alloc(sizeof *n * nc);
        if (!n) return NULL;
        if (o->items) { memcpy(n, o->items, sizeof *n * o->n); proc_free(o->items); }
        o->items = n; o->cap = nc;
    }
    it = &o->items[o->n++];
    memset(it, 0, sizeof *it);
    it->key = *k;
    return it;
}
HRESULT mf_set_u32(mfobj *o, const GUID *k, u32 v) { ulock(&o->lk); mfitem *it = slot(o, k); if (it) { it->vt = VT_UI4_; it->v.u32v = v; } uunlock(&o->lk); return it ? S_OK : E_OUTOFMEMORY; }
HRESULT mf_set_u64(mfobj *o, const GUID *k, u64 v) { ulock(&o->lk); mfitem *it = slot(o, k); if (it) { it->vt = VT_UI8_; it->v.u64v = v; } uunlock(&o->lk); return it ? S_OK : E_OUTOFMEMORY; }
HRESULT mf_set_guid(mfobj *o, const GUID *k, const GUID *v) { ulock(&o->lk); mfitem *it = slot(o, k); if (it) { it->vt = VT_CLSID_; it->v.gv = *v; } uunlock(&o->lk); return it ? S_OK : E_OUTOFMEMORY; }
int mf_get_u32(mfobj *o, const GUID *k, u32 *v) { ulock(&o->lk); mfitem *it = find(o, k); int ok = it && it->vt == VT_UI4_; if (ok) *v = it->v.u32v; uunlock(&o->lk); return ok; }
int mf_get_u64(mfobj *o, const GUID *k, u64 *v) { ulock(&o->lk); mfitem *it = find(o, k); int ok = it && it->vt == VT_UI8_; if (ok) *v = it->v.u64v; uunlock(&o->lk); return ok; }
int mf_get_guid(mfobj *o, const GUID *k, GUID *v) { ulock(&o->lk); mfitem *it = find(o, k); int ok = it && it->vt == VT_CLSID_; if (ok) *v = it->v.gv; uunlock(&o->lk); return ok; }

/* IMFAttributes methods (slots 3..32 of every vtable here) */
typedef HRESULT (WINAPI *getu32_fn)(void *, const GUID *, u32 *);
typedef HRESULT (WINAPI *getu64_fn)(void *, const GUID *, u64 *);
typedef HRESULT (WINAPI *getguid_fn)(void *, const GUID *, GUID *);
typedef HRESULT (WINAPI *getitem_fn)(void *, const GUID *, PROPVARIANT_M *);
#define VCALL(obj, slot, type) ((type)((*(void *const *const *)(obj))[slot]))
int mf_attr_u32(void *a, const GUID *k, u32 *v) { return SUCCEEDED(VCALL(a, 7, getu32_fn)(a, k, v)); }
int mf_attr_u64(void *a, const GUID *k, u64 *v) { return SUCCEEDED(VCALL(a, 8, getu64_fn)(a, k, v)); }
int mf_attr_guid(void *a, const GUID *k, GUID *v) { return SUCCEEDED(VCALL(a, 10, getguid_fn)(a, k, v)); }

static HRESULT to_propvariant(const mfitem *it, PROPVARIANT_M *pv)
{
    memset(pv, 0, sizeof *pv);
    pv->vt = it->vt;
    switch (it->vt) {
    case VT_UI4_: pv->v.ul = it->v.u32v; break;
    case VT_UI8_: pv->v.uh = it->v.u64v; break;
    case VT_R8_: memcpy(&pv->v.uh, &it->v.dv, 8); break;
    case VT_CLSID_: { GUID *g = CoTaskMemAlloc(sizeof *g); if (!g) return E_OUTOFMEMORY; *g = it->v.gv; pv->v.p = g; break; }
    case VT_LPWSTR_: { int n = wlen_(it->v.s) + 1; wchar *s = CoTaskMemAlloc((size_t)n * 2); if (!s) return E_OUTOFMEMORY; memcpy(s, it->v.s, (size_t)n * 2); pv->v.pwsz = s; break; }
    case VT_BLOBU1_: { u8 *b = CoTaskMemAlloc(it->v.blob.n ? it->v.blob.n : 1); if (!b) return E_OUTOFMEMORY; memcpy(b, it->v.blob.p, it->v.blob.n); pv->v.blob.cb = it->v.blob.n; pv->v.blob.data = b; break; }
    case VT_UNKNOWN_: pv->v.p = it->v.unk; if (it->v.unk) it->v.unk->lpVtbl->AddRef(it->v.unk); break;
    }
    return S_OK;
}
static HRESULT from_propvariant(mfobj *o, const GUID *k, const PROPVARIANT_M *pv)
{
    ulock(&o->lk);
    mfitem *it = slot(o, k);
    HRESULT r = S_OK;
    if (!it) { uunlock(&o->lk); return E_OUTOFMEMORY; }
    switch (pv->vt) {
    case VT_UI4_: it->v.u32v = pv->v.ul; break;
    case VT_UI8_: it->v.u64v = pv->v.uh; break;
    case VT_R8_: memcpy(&it->v.dv, &pv->v.uh, 8); break;
    case VT_CLSID_: if (pv->v.p) it->v.gv = *(GUID *)pv->v.p; break;
    case VT_LPWSTR_: { int n = pv->v.pwsz ? wlen_(pv->v.pwsz) + 1 : 1; it->v.s = proc_alloc((size_t)n * 2); if (it->v.s) { if (pv->v.pwsz) memcpy(it->v.s, pv->v.pwsz, (size_t)n * 2); else it->v.s[0] = 0; } break; }
    case VT_BLOBU1_: it->v.blob.n = pv->v.blob.cb; it->v.blob.p = proc_alloc(pv->v.blob.cb ? pv->v.blob.cb : 1); if (it->v.blob.p) memcpy(it->v.blob.p, pv->v.blob.data, pv->v.blob.cb); break;
    case VT_UNKNOWN_: it->v.unk = pv->v.p; if (it->v.unk) it->v.unk->lpVtbl->AddRef(it->v.unk); break;
    default: r = MF_E_INVALIDTYPE; break;
    }
    if (r == S_OK) it->vt = pv->vt;
    else o->n--;                                               /* the new slot was the last one */
    uunlock(&o->lk);
    return r;
}

static HRESULT WINAPI at_getitem(mfobj *o, const GUID *k, PROPVARIANT_M *pv)
{
    if (!k) return E_POINTER;
    ulock(&o->lk);
    mfitem *it = find(o, k);
    HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : pv ? to_propvariant(it, pv) : S_OK;
    uunlock(&o->lk);
    return r;
}
static HRESULT WINAPI at_gettype(mfobj *o, const GUID *k, u32 *t)
{
    if (!k || !t) return E_POINTER;
    ulock(&o->lk);
    mfitem *it = find(o, k);
    if (it) *t = it->vt;
    uunlock(&o->lk);
    return it ? S_OK : MF_E_ATTRIBUTENOTFOUND;
}
static int item_equal(const mfitem *it, const PROPVARIANT_M *pv)
{
    if (it->vt != pv->vt) return 0;
    switch (it->vt) {
    case VT_UI4_: return it->v.u32v == pv->v.ul;
    case VT_UI8_: return it->v.u64v == pv->v.uh;
    case VT_R8_: return !memcmp(&it->v.dv, &pv->v.uh, 8);
    case VT_CLSID_: return pv->v.p && guid_eq(&it->v.gv, pv->v.p);
    case VT_LPWSTR_: return pv->v.pwsz && it->v.s && !memcmp(it->v.s, pv->v.pwsz, (size_t)(wlen_(it->v.s) + 1) * 2);
    case VT_BLOBU1_: return it->v.blob.n == pv->v.blob.cb && !memcmp(it->v.blob.p, pv->v.blob.data, it->v.blob.n);
    case VT_UNKNOWN_: return it->v.unk == pv->v.p;
    }
    return 0;
}
static HRESULT WINAPI at_compareitem(mfobj *o, const GUID *k, const PROPVARIANT_M *pv, BOOL *res)
{
    if (!k || !pv || !res) return E_POINTER;
    ulock(&o->lk);
    mfitem *it = find(o, k);
    *res = it && item_equal(it, pv);
    uunlock(&o->lk);
    return S_OK;
}
static void pv_clear(PROPVARIANT_M *pv)
{
    if (pv->vt == VT_CLSID_ || pv->vt == VT_LPWSTR_) CoTaskMemFree(pv->v.p);
    else if (pv->vt == VT_BLOBU1_) CoTaskMemFree(pv->v.blob.data);
    else if (pv->vt == VT_UNKNOWN_ && pv->v.p) ((IUnknown *)pv->v.p)->lpVtbl->Release(pv->v.p);
    pv->vt = 0;
}
/* are all of o's items in other, with the same values? */
static int items_in(mfobj *o, void *other)
{
    getitem_fn gi = VCALL(other, 3, getitem_fn);
    int ok = 1;
    ulock(&o->lk);
    for (u32 i = 0; i < o->n && ok; i++) {
        PROPVARIANT_M pv;
        memset(&pv, 0, sizeof pv);
        if (FAILED(gi(other, &o->items[i].key, &pv))) ok = 0;
        else { ok = item_equal(&o->items[i], &pv); pv_clear(&pv); }
    }
    uunlock(&o->lk);
    return ok;
}
typedef HRESULT (WINAPI *getcount_fn)(void *, u32 *);
static HRESULT WINAPI at_compare(mfobj *o, void *other, int type, BOOL *res)
{
    if (!other || !res) return E_POINTER;
    u32 theirs = 0;
    VCALL(other, 30, getcount_fn)(other, &theirs);
    switch (type) {
    case 0: *res = items_in(o, other); break;                                 /* MF_ATTRIBUTES_MATCH_OUR_ITEMS */
    case 1: case 3: case 4: *res = items_in(o, other); break;                 /* THEIR_ITEMS, INTERSECTION, SMALLER: approximated */
    case 2: *res = o->n == theirs && items_in(o, other); break;               /* ALL_ITEMS */
    default: return E_INVALIDARG;
    }
    return S_OK;
}
static HRESULT WINAPI at_getu32(mfobj *o, const GUID *k, u32 *v)
{
    if (!k || !v) return E_POINTER;
    ulock(&o->lk); mfitem *it = find(o, k); HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : it->vt != VT_UI4_ ? MF_E_INVALIDTYPE : S_OK;
    if (r == S_OK) *v = it->v.u32v;
    uunlock(&o->lk); return r;
}
static HRESULT WINAPI at_getu64(mfobj *o, const GUID *k, u64 *v)
{
    if (!k || !v) return E_POINTER;
    ulock(&o->lk); mfitem *it = find(o, k); HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : it->vt != VT_UI8_ ? MF_E_INVALIDTYPE : S_OK;
    if (r == S_OK) *v = it->v.u64v;
    uunlock(&o->lk); return r;
}
static HRESULT WINAPI at_getdouble(mfobj *o, const GUID *k, double *v)
{
    if (!k || !v) return E_POINTER;
    ulock(&o->lk); mfitem *it = find(o, k); HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : it->vt != VT_R8_ ? MF_E_INVALIDTYPE : S_OK;
    if (r == S_OK) *v = it->v.dv;
    uunlock(&o->lk); return r;
}
static HRESULT WINAPI at_getguid(mfobj *o, const GUID *k, GUID *v)
{
    if (!k || !v) return E_POINTER;
    ulock(&o->lk); mfitem *it = find(o, k); HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : it->vt != VT_CLSID_ ? MF_E_INVALIDTYPE : S_OK;
    if (r == S_OK) *v = it->v.gv;
    uunlock(&o->lk); return r;
}
static HRESULT WINAPI at_getstrlen(mfobj *o, const GUID *k, u32 *n)
{
    if (!k || !n) return E_POINTER;
    ulock(&o->lk); mfitem *it = find(o, k); HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : it->vt != VT_LPWSTR_ ? MF_E_INVALIDTYPE : S_OK;
    if (r == S_OK) *n = (u32)wlen_(it->v.s);
    uunlock(&o->lk); return r;
}
static HRESULT WINAPI at_getstr(mfobj *o, const GUID *k, wchar *buf, u32 size, u32 *len)
{
    if (!k || !buf) return E_POINTER;
    ulock(&o->lk); mfitem *it = find(o, k); HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : it->vt != VT_LPWSTR_ ? MF_E_INVALIDTYPE : S_OK;
    if (r == S_OK) {
        u32 n = (u32)wlen_(it->v.s);
        if (n + 1 > size) r = HRESULT_FROM_WIN32(122);    /* ERROR_INSUFFICIENT_BUFFER */
        else { memcpy(buf, it->v.s, (size_t)(n + 1) * 2); if (len) *len = n; }
    }
    uunlock(&o->lk); return r;
}
static HRESULT WINAPI at_getallocstr(mfobj *o, const GUID *k, wchar **out, u32 *len)
{
    if (!k || !out) return E_POINTER;
    ulock(&o->lk); mfitem *it = find(o, k); HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : it->vt != VT_LPWSTR_ ? MF_E_INVALIDTYPE : S_OK;
    if (r == S_OK) {
        u32 n = (u32)wlen_(it->v.s);
        *out = CoTaskMemAlloc((size_t)(n + 1) * 2);
        if (!*out) r = E_OUTOFMEMORY;
        else { memcpy(*out, it->v.s, (size_t)(n + 1) * 2); if (len) *len = n; }
    }
    uunlock(&o->lk); return r;
}
static HRESULT WINAPI at_getblobsize(mfobj *o, const GUID *k, u32 *n)
{
    if (!k || !n) return E_POINTER;
    ulock(&o->lk); mfitem *it = find(o, k); HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : it->vt != VT_BLOBU1_ ? MF_E_INVALIDTYPE : S_OK;
    if (r == S_OK) *n = it->v.blob.n;
    uunlock(&o->lk); return r;
}
static HRESULT WINAPI at_getblob(mfobj *o, const GUID *k, u8 *buf, u32 size, u32 *got)
{
    if (!k || !buf) return E_POINTER;
    ulock(&o->lk); mfitem *it = find(o, k); HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : it->vt != VT_BLOBU1_ ? MF_E_INVALIDTYPE : S_OK;
    if (r == S_OK) { if (it->v.blob.n > size) r = HRESULT_FROM_WIN32(122); else { memcpy(buf, it->v.blob.p, it->v.blob.n); if (got) *got = it->v.blob.n; } }
    uunlock(&o->lk); return r;
}
static HRESULT WINAPI at_getallocblob(mfobj *o, const GUID *k, u8 **out, u32 *n)
{
    if (!k || !out || !n) return E_POINTER;
    ulock(&o->lk); mfitem *it = find(o, k); HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : it->vt != VT_BLOBU1_ ? MF_E_INVALIDTYPE : S_OK;
    if (r == S_OK) { *out = CoTaskMemAlloc(it->v.blob.n ? it->v.blob.n : 1); if (!*out) r = E_OUTOFMEMORY; else { memcpy(*out, it->v.blob.p, it->v.blob.n); *n = it->v.blob.n; } }
    uunlock(&o->lk); return r;
}
static HRESULT WINAPI at_getunknown(mfobj *o, const GUID *k, const IID *iid, void **out)
{
    if (!k || !out) return E_POINTER;
    *out = NULL;
    ulock(&o->lk); mfitem *it = find(o, k); IUnknown *u = it && it->vt == VT_UNKNOWN_ ? it->v.unk : NULL;
    if (u) u->lpVtbl->AddRef(u);
    HRESULT r = !it ? MF_E_ATTRIBUTENOTFOUND : !u ? MF_E_INVALIDTYPE : S_OK;
    uunlock(&o->lk);
    if (u) { r = u->lpVtbl->QueryInterface(u, iid, out); u->lpVtbl->Release(u); }
    return r;
}
static HRESULT WINAPI at_setitem(mfobj *o, const GUID *k, const PROPVARIANT_M *pv) { if (!k || !pv) return E_POINTER; return from_propvariant(o, k, pv); }
static HRESULT WINAPI at_delete(mfobj *o, const GUID *k)
{
    if (!k) return E_POINTER;
    ulock(&o->lk);
    mfitem *it = find(o, k);
    if (it) { item_clear(it); *it = o->items[--o->n]; }
    uunlock(&o->lk);
    return S_OK;
}
static HRESULT WINAPI at_deleteall(mfobj *o)
{
    ulock(&o->lk);
    for (u32 i = 0; i < o->n; i++) item_clear(&o->items[i]);
    o->n = 0;
    uunlock(&o->lk);
    return S_OK;
}
static HRESULT WINAPI at_setu32(mfobj *o, const GUID *k, u32 v) { if (!k) return E_POINTER; return mf_set_u32(o, k, v); }
static HRESULT WINAPI at_setu64(mfobj *o, const GUID *k, u64 v) { if (!k) return E_POINTER; return mf_set_u64(o, k, v); }
static HRESULT WINAPI at_setdouble(mfobj *o, const GUID *k, double v)
{
    if (!k) return E_POINTER;
    ulock(&o->lk); mfitem *it = slot(o, k); if (it) { it->vt = VT_R8_; it->v.dv = v; } uunlock(&o->lk);
    return it ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI at_setguid(mfobj *o, const GUID *k, const GUID *v) { if (!k || !v) return E_POINTER; return mf_set_guid(o, k, v); }
static HRESULT WINAPI at_setstr(mfobj *o, const GUID *k, const wchar *s)
{
    if (!k || !s) return E_POINTER;
    PROPVARIANT_M pv; memset(&pv, 0, sizeof pv); pv.vt = VT_LPWSTR_; pv.v.pwsz = (wchar *)s;
    return from_propvariant(o, k, &pv);
}
static HRESULT WINAPI at_setblob(mfobj *o, const GUID *k, const u8 *b, u32 n)
{
    if (!k || (!b && n)) return E_POINTER;
    PROPVARIANT_M pv; memset(&pv, 0, sizeof pv); pv.vt = VT_BLOBU1_; pv.v.blob.cb = n; pv.v.blob.data = (u8 *)b;
    return from_propvariant(o, k, &pv);
}
static HRESULT WINAPI at_setunknown(mfobj *o, const GUID *k, IUnknown *u)
{
    if (!k) return E_POINTER;
    PROPVARIANT_M pv; memset(&pv, 0, sizeof pv); pv.vt = VT_UNKNOWN_; pv.v.p = u;
    return from_propvariant(o, k, &pv);
}
static HRESULT WINAPI at_lock(mfobj *o) { ulock(&o->lk); return S_OK; }
static HRESULT WINAPI at_unlock(mfobj *o) { uunlock(&o->lk); return S_OK; }
static HRESULT WINAPI at_count(mfobj *o, u32 *n) { if (!n) return E_POINTER; *n = o->n; return S_OK; }
static HRESULT WINAPI at_byindex(mfobj *o, u32 i, GUID *k, PROPVARIANT_M *pv)
{
    if (!k) return E_POINTER;
    ulock(&o->lk);
    HRESULT r = E_INVALIDARG;
    if (i < o->n) { *k = o->items[i].key; r = pv ? to_propvariant(&o->items[i], pv) : S_OK; }
    uunlock(&o->lk);
    return r;
}
typedef HRESULT (WINAPI *setitem_fn)(void *, const GUID *, const PROPVARIANT_M *);
typedef HRESULT (WINAPI *deleteall_fn)(void *);
static HRESULT WINAPI at_copyall(mfobj *o, void *dest)
{
    if (!dest) return E_POINTER;
    VCALL(dest, 20, deleteall_fn)(dest);
    ulock(&o->lk);
    for (u32 i = 0; i < o->n; i++) {
        PROPVARIANT_M pv;
        if (SUCCEEDED(to_propvariant(&o->items[i], &pv))) { VCALL(dest, 18, setitem_fn)(dest, &o->items[i].key, &pv); pv_clear(&pv); }
    }
    uunlock(&o->lk);
    return S_OK;
}
#define ATTR_METHODS \
    at_getitem, at_gettype, at_compareitem, at_compare, at_getu32, at_getu64, at_getdouble, at_getguid, at_getstrlen, \
    at_getstr, at_getallocstr, at_getblobsize, at_getblob, at_getallocblob, at_getunknown, at_setitem, at_delete, \
    at_deleteall, at_setu32, at_setu64, at_setdouble, at_setguid, at_setstr, at_setblob, at_setunknown, at_lock, \
    at_unlock, at_count, at_byindex, at_copyall

static u32 WINAPI ob_addref(mfobj *o) { return m_inc(&o->refs); }
static u32 WINAPI ob_release(mfobj *o)
{
    u32 r = m_dec(&o->refs);
    if (r) return r;
    if (o->destroy) o->destroy(o);
    for (u32 i = 0; i < o->n; i++) item_clear(&o->items[i]);
    if (o->items) proc_free(o->items);
    proc_free(o);
    return 0;
}
static mfobj *ob_new(size_t size, const void *vtbl)
{
    mfobj *o = proc_alloc(size);
    if (!o) return NULL;
    memset(o, 0, size);
    o->vtbl = vtbl;
    o->refs = 1;
    return o;
}

/* ---- IMFAttributes ---- */
static HRESULT WINAPI attrs_qi(mfobj *o, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IMFAttributes_)) { m_inc(&o->refs); *out = o; return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static const void *const attrs_vtbl[] = { attrs_qi, ob_addref, ob_release, ATTR_METHODS };

/* ---- IMFMediaType ---- */
static HRESULT WINAPI type_qi(mfobj *o, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IMFAttributes_) || guid_eq(iid, &IID_IMFMediaType_)) { m_inc(&o->refs); *out = o; return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static HRESULT WINAPI type_major(mfobj *o, GUID *g) { if (!g) return E_POINTER; return mf_get_guid(o, &MF_MT_MAJOR_TYPE_, g) ? S_OK : MF_E_ATTRIBUTENOTFOUND; }
static HRESULT WINAPI type_compressed(mfobj *o, BOOL *c)
{
    if (!c) return E_POINTER;
    u32 v = 0;
    *c = !(mf_get_u32(o, &MF_MT_ALL_SAMPLES_INDEPENDENT_, &v) && v);
    GUID s;
    if (mf_get_guid(o, &MF_MT_SUBTYPE_, &s) && (guid_eq(&s, &MFAudioFormat_PCM_) || guid_eq(&s, &MFAudioFormat_Float_) ||
                                                 guid_eq(&s, &MFVideoFormat_RGB32_) || guid_eq(&s, &MFVideoFormat_ARGB32_))) *c = FALSE;
    return S_OK;
}
static HRESULT WINAPI type_isequal(mfobj *o, void *other, u32 *flags)
{
    if (!other || !flags) return E_POINTER;
    GUID a, b;
    *flags = 0;
    if (mf_get_guid(o, &MF_MT_MAJOR_TYPE_, &a) && mf_attr_guid(other, &MF_MT_MAJOR_TYPE_, &b) && guid_eq(&a, &b)) *flags |= 1;
    if (mf_get_guid(o, &MF_MT_SUBTYPE_, &a) && mf_attr_guid(other, &MF_MT_SUBTYPE_, &b) && guid_eq(&a, &b)) *flags |= 2;
    u32 theirs = 0;
    VCALL(other, 30, getcount_fn)(other, &theirs);
    if (o->n == theirs && items_in(o, other)) *flags |= 4 | 8;
    return *flags == 15 ? S_OK : S_FALSE;
}
static HRESULT WINAPI type_getrep(mfobj *o, GUID g, void **out) { (void)o; (void)g; if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI type_freerep(mfobj *o, GUID g, void *p) { (void)o; (void)g; (void)p; return E_NOTIMPL; }
static const void *const type_vtbl[] = { type_qi, ob_addref, ob_release, ATTR_METHODS, type_major, type_compressed, type_isequal, type_getrep, type_freerep };

HRESULT mf_new_type(mfobj **out) { *out = ob_new(sizeof(mfobj), type_vtbl); return *out ? S_OK : E_OUTOFMEMORY; }

/* ---- IMFMediaBuffer ---- */
typedef struct { const void *vtbl; volatile u32 refs; u8 *data; u32 max, cur; int locks; } mfbuf;
static HRESULT WINAPI buf_qi(mfbuf *b, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IMFMediaBuffer_)) { m_inc(&b->refs); *out = b; return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static u32 WINAPI buf_addref(mfbuf *b) { return m_inc(&b->refs); }
static u32 WINAPI buf_release(mfbuf *b) { u32 r = m_dec(&b->refs); if (!r) { proc_free(b->data); proc_free(b); } return r; }
static HRESULT WINAPI buf_lock(mfbuf *b, u8 **p, u32 *max, u32 *cur)
{
    if (!p) return E_POINTER;
    *p = b->data;
    if (max) *max = b->max;
    if (cur) *cur = b->cur;
    b->locks++;
    return S_OK;
}
static HRESULT WINAPI buf_unlock(mfbuf *b) { if (b->locks > 0) b->locks--; return S_OK; }
static HRESULT WINAPI buf_getlen(mfbuf *b, u32 *n) { if (!n) return E_POINTER; *n = b->cur; return S_OK; }
static HRESULT WINAPI buf_setlen(mfbuf *b, u32 n) { if (n > b->max) return E_INVALIDARG; b->cur = n; return S_OK; }
static HRESULT WINAPI buf_getmax(mfbuf *b, u32 *n) { if (!n) return E_POINTER; *n = b->max; return S_OK; }
static const void *const buf_vtbl[] = { buf_qi, buf_addref, buf_release, buf_lock, buf_unlock, buf_getlen, buf_setlen, buf_getmax };

HRESULT mf_new_buffer(u32 max, void **out)
{
    mfbuf *b = proc_alloc(sizeof *b);
    if (!b) return E_OUTOFMEMORY;
    memset(b, 0, sizeof *b);
    b->vtbl = buf_vtbl; b->refs = 1; b->max = max;
    b->data = proc_alloc(max ? max : 1);
    if (!b->data) { proc_free(b); return E_OUTOFMEMORY; }
    *out = b;
    return S_OK;
}
u8 *mf_buffer_data(void *buffer) { return ((mfbuf *)buffer)->data; }
void mf_buffer_setlen(void *buffer, u32 n) { ((mfbuf *)buffer)->cur = n; }

/* ---- IMFSample ---- */
#define MAXBUF 16
typedef struct { mfobj o; u32 flags; s64 time, dur; int has_time, has_dur; IUnknown *buf[MAXBUF]; u32 nbuf; } mfsample;
typedef HRESULT (WINAPI *lock_fn)(void *, u8 **, u32 *, u32 *);
typedef HRESULT (WINAPI *unlock_fn)(void *);
typedef HRESULT (WINAPI *getlen_fn)(void *, u32 *);
typedef HRESULT (WINAPI *setlen_fn)(void *, u32);
static void sample_destroy(mfobj *o) { mfsample *s = (mfsample *)o; for (u32 i = 0; i < s->nbuf; i++) COM_RELEASE(s->buf[i]); }
static HRESULT WINAPI smp_qi(mfobj *o, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IMFAttributes_) || guid_eq(iid, &IID_IMFSample_)) { m_inc(&o->refs); *out = o; return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static HRESULT WINAPI smp_getflags(mfsample *s, u32 *f) { if (!f) return E_POINTER; *f = s->flags; return S_OK; }
static HRESULT WINAPI smp_setflags(mfsample *s, u32 f) { s->flags = f; return S_OK; }
static HRESULT WINAPI smp_gettime(mfsample *s, s64 *t) { if (!t) return E_POINTER; if (!s->has_time) return MF_E_NO_SAMPLE_TIMESTAMP_; *t = s->time; return S_OK; }
static HRESULT WINAPI smp_settime(mfsample *s, s64 t) { s->time = t; s->has_time = 1; return S_OK; }
static HRESULT WINAPI smp_getdur(mfsample *s, s64 *t) { if (!t) return E_POINTER; if (!s->has_dur) return MF_E_NO_SAMPLE_DURATION_; *t = s->dur; return S_OK; }
static HRESULT WINAPI smp_setdur(mfsample *s, s64 t) { s->dur = t; s->has_dur = 1; return S_OK; }
static HRESULT WINAPI smp_count(mfsample *s, u32 *n) { if (!n) return E_POINTER; *n = s->nbuf; return S_OK; }
static HRESULT WINAPI smp_bufat(mfsample *s, u32 i, IUnknown **b)
{
    if (!b) return E_POINTER;
    if (i >= s->nbuf) return E_INVALIDARG;
    *b = s->buf[i]; (*b)->lpVtbl->AddRef(*b);
    return S_OK;
}
static HRESULT WINAPI smp_total(mfsample *s, u32 *n)
{
    if (!n) return E_POINTER;
    *n = 0;
    for (u32 i = 0; i < s->nbuf; i++) { u32 l = 0; VCALL(s->buf[i], 5, getlen_fn)(s->buf[i], &l); *n += l; }
    return S_OK;
}
static HRESULT WINAPI smp_contig(mfsample *s, IUnknown **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!s->nbuf) return E_UNEXPECTED;
    if (s->nbuf == 1) { *out = s->buf[0]; (*out)->lpVtbl->AddRef(*out); return S_OK; }
    u32 total = 0;
    smp_total(s, &total);
    void *nb;
    HRESULT r = mf_new_buffer(total, &nb);
    if (FAILED(r)) return r;
    u8 *d = mf_buffer_data(nb);
    for (u32 i = 0; i < s->nbuf; i++) {
        u8 *p; u32 l = 0;
        VCALL(s->buf[i], 3, lock_fn)(s->buf[i], &p, NULL, &l);
        memcpy(d, p, l); d += l;
        VCALL(s->buf[i], 4, unlock_fn)(s->buf[i]);
    }
    mf_buffer_setlen(nb, total);
    for (u32 i = 0; i < s->nbuf; i++) COM_RELEASE(s->buf[i]);
    s->buf[0] = nb; s->nbuf = 1;
    ((IUnknown *)nb)->lpVtbl->AddRef(nb);
    *out = nb;
    return S_OK;
}
static HRESULT WINAPI smp_add(mfsample *s, IUnknown *b)
{
    if (!b) return E_POINTER;
    if (s->nbuf >= MAXBUF) return E_OUTOFMEMORY;
    b->lpVtbl->AddRef(b);
    s->buf[s->nbuf++] = b;
    return S_OK;
}
static HRESULT WINAPI smp_remove(mfsample *s, u32 i)
{
    if (i >= s->nbuf) return E_INVALIDARG;
    COM_RELEASE(s->buf[i]);
    for (u32 k = i + 1; k < s->nbuf; k++) s->buf[k - 1] = s->buf[k];
    s->nbuf--;
    return S_OK;
}
static HRESULT WINAPI smp_removeall(mfsample *s) { while (s->nbuf) smp_remove(s, s->nbuf - 1); return S_OK; }
static HRESULT WINAPI smp_copyto(mfsample *s, IUnknown *dst)
{
    if (!dst) return E_POINTER;
    u32 total = 0, max = 0;
    smp_total(s, &total);
    u8 *d;
    VCALL(dst, 3, lock_fn)(dst, &d, &max, NULL);
    if (max < total) { VCALL(dst, 4, unlock_fn)(dst); return MF_E_BUFFERTOOSMALL; }
    for (u32 i = 0; i < s->nbuf; i++) {
        u8 *p; u32 l = 0;
        VCALL(s->buf[i], 3, lock_fn)(s->buf[i], &p, NULL, &l);
        memcpy(d, p, l); d += l;
        VCALL(s->buf[i], 4, unlock_fn)(s->buf[i]);
    }
    VCALL(dst, 4, unlock_fn)(dst);
    VCALL(dst, 6, setlen_fn)(dst, total);
    return S_OK;
}
static const void *const sample_vtbl[] = {
    smp_qi, ob_addref, ob_release, ATTR_METHODS, smp_getflags, smp_setflags, smp_gettime, smp_settime, smp_getdur, smp_setdur,
    smp_count, smp_bufat, smp_contig, smp_add, smp_remove, smp_removeall, smp_total, smp_copyto,
};
HRESULT mf_new_sample(mfobj **out)
{
    mfobj *o = ob_new(sizeof(mfsample), sample_vtbl);
    if (!o) return E_OUTOFMEMORY;
    o->destroy = sample_destroy;
    *out = o;
    return S_OK;
}
void mf_sample_add(mfobj *sample, void *buffer, s64 time, s64 duration)
{
    mfsample *s = (mfsample *)sample;
    smp_add(s, buffer);
    smp_settime(s, time);
    smp_setdur(s, duration);
}

/* ==== mfplat.dll functions ===================================================================== */
static HRESULT WINAPI MFStartup(u32 version, u32 flags)
{
    (void)flags;
    if ((version >> 16) != 1 && (version >> 16) != 2) return (HRESULT)0xC00D36E3;   /* MF_E_BAD_STARTUP_VERSION */
    m_inc(&started);
    return S_OK;
}
static HRESULT WINAPI MFShutdown(void) { if (started) m_dec(&started); return S_OK; }
static HRESULT WINAPI MFLockPlatform(void) { m_inc(&started); return S_OK; }
static HRESULT WINAPI MFUnlockPlatform(void) { if (started) m_dec(&started); return S_OK; }
static HRESULT WINAPI MFCreateAttributes(mfobj **out, u32 n)
{
    (void)n;
    if (!out) return E_POINTER;
    *out = ob_new(sizeof(mfobj), attrs_vtbl);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI MFCreateMediaType(mfobj **out) { if (!out) return E_POINTER; return mf_new_type(out); }
static HRESULT WINAPI MFCreateSample(mfobj **out) { if (!out) return E_POINTER; return mf_new_sample(out); }
static HRESULT WINAPI MFCreateMemoryBuffer(u32 max, void **out) { if (!out) return E_POINTER; return mf_new_buffer(max, out); }
static HRESULT WINAPI MFCreateAlignedMemoryBuffer(u32 max, u32 align, void **out) { (void)align; if (!out) return E_POINTER; return mf_new_buffer(max, out); }
static u64 WINAPI MFGetSystemTime(void) { return m_qpc_hns(); }
static HRESULT WINAPI MFFrameRateToAverageTimePerFrame(u32 num, u32 den, u64 *t)
{
    if (!t) return E_POINTER;
    *t = num ? (u64)den * 10000000ull / num : 0;
    return S_OK;
}
typedef HRESULT (WINAPI *setu32_fn)(void *, const GUID *, u32);
typedef HRESULT (WINAPI *setguid_fn)(void *, const GUID *, const GUID *);
static HRESULT WINAPI MFInitMediaTypeFromWaveFormatEx(void *t, const WAVEFORMATEX_ *w, u32 size)
{
    if (!t || !w || size < 16) return E_INVALIDARG;
    mfmt_t f;
    VCALL(t, 20, deleteall_fn)(t);
    VCALL(t, 24, setguid_fn)(t, &MF_MT_MAJOR_TYPE_, &MFMediaType_Audio_);
    GUID sub = MFAudioFormat_PCM_;
    if (m_parse_wfx(w, &f)) sub = f.is_float ? MFAudioFormat_Float_ : MFAudioFormat_PCM_;
    else sub.Data1 = w->wFormatTag;
    VCALL(t, 24, setguid_fn)(t, &MF_MT_SUBTYPE_, &sub);
    VCALL(t, 21, setu32_fn)(t, &MF_MT_AUDIO_NUM_CHANNELS_, w->nChannels);
    VCALL(t, 21, setu32_fn)(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND_, w->nSamplesPerSec);
    VCALL(t, 21, setu32_fn)(t, &MF_MT_AUDIO_BLOCK_ALIGNMENT_, w->nBlockAlign);
    VCALL(t, 21, setu32_fn)(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND_, w->nAvgBytesPerSec);
    if (w->wBitsPerSample) VCALL(t, 21, setu32_fn)(t, &MF_MT_AUDIO_BITS_PER_SAMPLE_, w->wBitsPerSample);
    if (m_parse_wfx(w, &f)) VCALL(t, 21, setu32_fn)(t, &MF_MT_ALL_SAMPLES_INDEPENDENT_, 1);
    return S_OK;
}
static HRESULT WINAPI MFCreateWaveFormatExFromMFMediaType(void *t, WAVEFORMATEX_ **out, u32 *size, u32 flags)
{
    if (!t || !out) return E_POINTER;
    GUID major, sub;
    if (!mf_attr_guid(t, &MF_MT_MAJOR_TYPE_, &major) || !guid_eq(&major, &MFMediaType_Audio_)) return MF_E_INVALIDMEDIATYPE;
    if (!mf_attr_guid(t, &MF_MT_SUBTYPE_, &sub)) return MF_E_INVALIDMEDIATYPE;
    u32 ch = 0, rate = 0, bits = 0, block = 0, avg = 0;
    mf_attr_u32(t, &MF_MT_AUDIO_NUM_CHANNELS_, &ch);
    mf_attr_u32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND_, &rate);
    mf_attr_u32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE_, &bits);
    if (!mf_attr_u32(t, &MF_MT_AUDIO_BLOCK_ALIGNMENT_, &block)) block = ch * bits / 8;
    if (!mf_attr_u32(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND_, &avg)) avg = block * rate;
    int ext = (flags == 1) || ch > 2 || bits > 16;               /* MFWaveFormatExConvertFlag_ForceExtensible */
    if (!guid_eq(&sub, &MFAudioFormat_PCM_) && !guid_eq(&sub, &MFAudioFormat_Float_)) ext = 0;
    u32 sz = ext ? sizeof(WAVEFORMATEXTENSIBLE_) : sizeof(WAVEFORMATEX_);
    WAVEFORMATEXTENSIBLE_ *x = CoTaskMemAlloc(sz);
    if (!x) return E_OUTOFMEMORY;
    memset(x, 0, sz);
    x->Format.wFormatTag = ext ? WAVE_FORMAT_EXTENSIBLE_ : (u16)sub.Data1;
    x->Format.nChannels = (u16)ch; x->Format.nSamplesPerSec = rate; x->Format.nAvgBytesPerSec = avg;
    x->Format.nBlockAlign = (u16)block; x->Format.wBitsPerSample = (u16)bits;
    if (ext) {
        x->Format.cbSize = 22;
        x->wValidBitsPerSample = (u16)bits;
        u32 mask = 0;
        x->dwChannelMask = mf_attr_u32(t, &MF_MT_AUDIO_CHANNEL_MASK_, &mask) ? mask : ch == 1 ? 4 : ch == 2 ? 3 : (1u << ch) - 1;
        x->SubFormat = guid_eq(&sub, &MFAudioFormat_Float_) ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT_ : KSDATAFORMAT_SUBTYPE_PCM_;
    }
    *out = &x->Format;
    if (size) *size = sz;
    return S_OK;
}
HRESULT mf_set_blob(mfobj *o, const GUID *k, const u8 *b, u32 n) { return at_setblob(o, k, b, n); }

/* ---- the video decoder's helper thread (codec.h) ---- */
typedef struct { void *(*fn)(void *); void *arg; } thread_start;
static u32 WINAPI codec_thread_main(void *p) { thread_start s = *(thread_start *)p; proc_free(p); s.fn(s.arg); return 0; }
int codec_thread_start(codec_thread_t *t, void *(*fn)(void *), void *arg)
{
    thread_start *s = proc_alloc(sizeof *s);
    if (!s) return 0;
    s->fn = fn; s->arg = arg;
    t->h = m_thread(codec_thread_main, s, 0);
    if (!t->h) proc_free(s);
    return t->h != NULL;
}
void codec_thread_join(codec_thread_t *t) { m_wait(t->h, INFINITE_); m_close(t->h); }
int codec_cpus(void) { return (int)sys_proc_info(0); }

static HRESULT WINAPI MFCreateWaveFormatEx_stub(void) { return E_NOTIMPL; }

#define E(n) { #n, (void *)n }
static const export_t mfplat_exports[] = {
    E(MFCreateAlignedMemoryBuffer), E(MFCreateAttributes), E(MFCreateMediaType), E(MFCreateMemoryBuffer), E(MFCreateSample),
    E(MFCreateWaveFormatExFromMFMediaType), E(MFFrameRateToAverageTimePerFrame), E(MFGetSystemTime), E(MFInitMediaTypeFromWaveFormatEx),
    E(MFLockPlatform), E(MFShutdown), E(MFStartup), E(MFUnlockPlatform),
    { "MFCreateMFByteStreamOnStream", (void *)MFCreateWaveFormatEx_stub }, { NULL, NULL }
};
USER_DLL(mfplat, "mfplat.dll", mfplat_exports);
