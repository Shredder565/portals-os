/* comdisp.h - shared by comlsrv.c and comlocal.c: a small IDispatch object base and helpers. */
#define COBJMACROS
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <stdio.h>
#include <string.h>

/* {7A1B2C3D-4E5F-4A6B-8C7D-9E0F1A2B3C4D} */
static const CLSID CLSID_PortalsCalc = { 0x7A1B2C3D, 0x4E5F, 0x4A6B, { 0x8C, 0x7D, 0x9E, 0x0F, 0x1A, 0x2B, 0x3C, 0x4D } };
#define CLSID_STR L"{7A1B2C3D-4E5F-4A6B-8C7D-9E0F1A2B3C4D}"

/* An IDispatch object: names -> ids from a table, Invoke through one function. */
typedef struct DispObj DispObj;
typedef HRESULT (*disp_invoke_fn)(DispObj *o, DISPID id, DISPPARAMS *dp, VARIANT *res, EXCEPINFO *ei);
struct DispObj {
    IDispatchVtbl *lpVtbl;
    LONG refs;
    const wchar_t *const *names;            /* names[i] has DISPID i + 1 */
    disp_invoke_fn invoke;
    void (*destroyed)(DispObj *o);
    wchar_t text[64];
    IDispatch *other;
    LONG value;
    DWORD last_tid;
};
static HRESULT WINAPI d_qi(IDispatch *t, REFIID iid, void **out)
{
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IDispatch)) { *out = t; IDispatch_AddRef(t); return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI d_addref(IDispatch *t) { return (ULONG)InterlockedIncrement(&((DispObj *)t)->refs); }
static ULONG WINAPI d_release(IDispatch *t)
{
    DispObj *o = (DispObj *)t;
    LONG r = InterlockedDecrement(&o->refs);
    if (!r) {
        if (o->other) IDispatch_Release(o->other);
        if (o->destroyed) o->destroyed(o);
        free(o);
    }
    return (ULONG)r;
}
static HRESULT WINAPI d_count(IDispatch *t, UINT *n) { (void)t; *n = 0; return S_OK; }
static HRESULT WINAPI d_typeinfo(IDispatch *t, UINT i, LCID l, ITypeInfo **out) { (void)t; (void)i; (void)l; *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI d_ids(IDispatch *t, REFIID iid, LPOLESTR *names, UINT n, LCID l, DISPID *ids)
{
    (void)iid; (void)l;
    DispObj *o = (DispObj *)t;
    HRESULT hr = S_OK;
    for (UINT i = 0; i < n; i++) {
        ids[i] = DISPID_UNKNOWN;
        for (int k = 0; o->names[k]; k++) if (!_wcsicmp(names[i], o->names[k])) ids[i] = k + 1;
        if (ids[i] == DISPID_UNKNOWN) hr = DISP_E_UNKNOWNNAME;
    }
    return hr;
}
static HRESULT WINAPI d_invoke(IDispatch *t, DISPID id, REFIID iid, LCID l, WORD flags, DISPPARAMS *dp, VARIANT *res, EXCEPINFO *ei, UINT *argerr)
{
    (void)iid; (void)l; (void)flags; (void)argerr;
    DispObj *o = (DispObj *)t;
    VARIANT tmp;
    VariantInit(&tmp);
    o->last_tid = GetCurrentThreadId();
    HRESULT hr = o->invoke(o, id, dp, res ? res : &tmp, ei);
    VariantClear(&tmp);
    return hr;
}
static IDispatchVtbl disp_vtbl = { d_qi, d_addref, d_release, d_count, d_typeinfo, d_ids, d_invoke };
static DispObj *disp_new(const wchar_t *const *names, disp_invoke_fn fn)
{
    DispObj *o = calloc(1, sizeof *o);
    o->lpVtbl = &disp_vtbl; o->refs = 1; o->names = names; o->invoke = fn;
    return o;
}
/* arguments arrive in reverse order: arg(dp, 0) is the first one */
#define ARG(dp, i) (&(dp)->rgvarg[(dp)->cArgs - 1 - (i)])

/* call a method by name: fmt letters i = int, s = wide string, d = double, o = IDispatch*, u = IUnknown* */
static HRESULT call(IDispatch *d, const wchar_t *name, VARIANT *res, EXCEPINFO *ei, const char *fmt, ...)
{
    DISPID id;
    LPOLESTR n = (LPOLESTR)name;
    VARIANT args[8];
    DISPPARAMS dp = { args, NULL, 0, 0 };
    va_list ap;
    HRESULT hr = IDispatch_GetIDsOfNames(d, &IID_NULL, &n, 1, 0, &id);
    if (FAILED(hr)) return hr;
    UINT cnt = (UINT)strlen(fmt);
    va_start(ap, fmt);
    for (UINT i = 0; i < cnt; i++) {
        VARIANT *v = &args[cnt - 1 - i];
        VariantInit(v);
        switch (fmt[i]) {
        case 'i': V_VT(v) = VT_I4; V_I4(v) = va_arg(ap, int); break;
        case 's': V_VT(v) = VT_BSTR; V_BSTR(v) = SysAllocString(va_arg(ap, const wchar_t *)); break;
        case 'd': V_VT(v) = VT_R8; V_R8(v) = va_arg(ap, double); break;
        case 'o': V_VT(v) = VT_DISPATCH; V_DISPATCH(v) = va_arg(ap, IDispatch *); if (V_DISPATCH(v)) IDispatch_AddRef(V_DISPATCH(v)); break;
        case 'u': V_VT(v) = VT_UNKNOWN; V_UNKNOWN(v) = va_arg(ap, IUnknown *); if (V_UNKNOWN(v)) IUnknown_AddRef(V_UNKNOWN(v)); break;
        }
    }
    va_end(ap);
    dp.cArgs = cnt;
    if (res) VariantInit(res);
    hr = IDispatch_Invoke(d, id, &IID_NULL, 0, DISPATCH_METHOD, &dp, res, ei, NULL);
    for (UINT i = 0; i < cnt; i++) VariantClear(&args[i]);
    return hr;
}
