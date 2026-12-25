/*
 * winrt.c - combase.dll: the Windows Runtime's strings (HSTRING), start-up and error functions. The classes:
 * winrtcls.c.
 */
#include "../com.h"
typedef struct { u32 magic, flags, len, refs; const wchar *s; } hstr;      /* a program's HSTRING_HEADER has room for it (24 bytes) */
#define HMAGIC 0x52545348u
#define BADSTR ((HRESULT)0x80070057)
static const wchar empty[1];
static HRESULT WINAPI WindowsCreateString(const wchar *s, u32 n, hstr **o)
{
    if (!o) return E_POINTER;
    *o = NULL;
    if (!n) return S_OK;
    if (!s) return E_POINTER;
    hstr *h = proc_alloc(sizeof *h + (size_t)n * 2 + 2);
    if (!h) return E_OUTOFMEMORY;
    wchar *t = (wchar *)(h + 1);
    memcpy(t, s, (size_t)n * 2); t[n] = 0;
    h->magic = HMAGIC; h->flags = 0; h->len = n; h->refs = 1; h->s = t;
    *o = h;
    return S_OK;
}
static HRESULT WINAPI WindowsCreateStringReference(const wchar *s, u32 n, hstr *hdr, hstr **o)       /* lives in the caller's header */
{
    if (!o || !hdr) return E_POINTER;
    *o = NULL;
    if (!n) return S_OK;
    if (!s) return E_POINTER;
    if (s[n]) return BADSTR;
    hdr->magic = HMAGIC; hdr->flags = 1; hdr->len = n; hdr->refs = 0; hdr->s = s;
    *o = hdr;
    return S_OK;
}
static HRESULT WINAPI WindowsDeleteString(hstr *h) { if (h && !(h->flags & 1) && !__atomic_sub_fetch(&h->refs, 1, __ATOMIC_ACQ_REL)) proc_free(h); return S_OK; }
static HRESULT WINAPI WindowsDuplicateString(hstr *h, hstr **o)
{
    if (!o) return E_POINTER;
    if (h && (h->flags & 1)) return WindowsCreateString(h->s, h->len, o);
    if (h) __atomic_add_fetch(&h->refs, 1, __ATOMIC_ACQ_REL);
    *o = h;
    return S_OK;
}
static u32 WINAPI WindowsGetStringLen(const hstr *h) { return h ? h->len : 0; }
static const wchar *WINAPI WindowsGetStringRawBuffer(const hstr *h, u32 *n) { if (n) *n = h ? h->len : 0; return h ? h->s : empty; }
static int WINAPI WindowsIsStringEmpty(const hstr *h) { return !h || !h->len; }
static HRESULT WINAPI WindowsStringHasEmbeddedNull(const hstr *h, int *o) { if (!o) return E_POINTER; *o = 0; for (u32 i = 0; h && i < h->len; i++) if (!h->s[i]) *o = 1; return S_OK; }
static HRESULT WINAPI WindowsCompareStringOrdinal(const hstr *a, const hstr *b, int *o)
{
    if (!o) return E_POINTER;
    const u32 n = a ? a->len : 0, m = b ? b->len : 0;
    int r = 0;
    for (u32 i = 0; !r && i < n && i < m; i++) if (a->s[i] != b->s[i]) r = a->s[i] < b->s[i] ? -1 : 1;
    *o = r ? r : n < m ? -1 : n > m;
    return S_OK;
}
static HRESULT WINAPI RoInitialize(u32 type)               /* RO_INIT_SINGLETHREADED 0, RO_INIT_MULTITHREADED 1 */
{
    HRESULT (WINAPI *f)(void *, u32) = find_export(find_dll("ole32.dll"), "CoInitializeEx");
    return f(NULL, type ? 0 : 2);
}
static void WINAPI RoUninitialize(void) { void (WINAPI *f)(void) = find_export(find_dll("ole32.dll"), "CoUninitialize"); f(); }
static HRESULT WINAPI RoGetApartmentIdentifier(u64 *id) { if (!id) return E_POINTER; *id = current_tid_u(); return S_OK; }
static HRESULT WINAPI RoRegisterForApartmentShutdown(void *cb, u64 *id, void **cookie) { (void)cb; if (id) *id = current_tid_u(); if (cookie) *cookie = (void *)1; return S_OK; }
static HRESULT WINAPI ok(void) { return S_OK; }
static HRESULT WINAPI notimpl(void) { return E_NOTIMPL; }
static int WINAPI RoOriginateError(HRESULT e, hstr *m) { (void)e; (void)m; return 1; }
static HRESULT WINAPI GetRestrictedErrorInfo(void **o) { if (o) *o = NULL; return S_FALSE; }
#define E(n) { #n, (void *)n }
#define S(n, f) { n, (void *)f }
static const export_t rt[] = {
    E(WindowsCreateString), E(WindowsCreateStringReference), E(WindowsDeleteString), E(WindowsDuplicateString), E(WindowsGetStringLen), E(WindowsGetStringRawBuffer), E(WindowsIsStringEmpty), E(WindowsStringHasEmbeddedNull),
    E(WindowsCompareStringOrdinal), E(RoInitialize), E(RoUninitialize), E(RoGetApartmentIdentifier), E(RoRegisterForApartmentShutdown), S("RoUnregisterForApartmentShutdown", ok), S("RoRegisterActivationFactories", notimpl),
    S("RoRevokeActivationFactories", ok), E(RoOriginateError), S("RoOriginateLanguageException", RoOriginateError), S("RoTransformError", RoOriginateError), E(GetRestrictedErrorInfo), S("SetRestrictedErrorInfo", ok),
    { NULL, NULL }
};
USER_DLL(winrt_strings, "combase.dll", rt);
