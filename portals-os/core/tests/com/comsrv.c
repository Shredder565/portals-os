/*
 * comsrv.c - a COM in-process server for the Portals COM test: one class,
 * "Portals.Calculator", with the custom interface ICalc (calc.h). Exports
 * DllGetClassObject, DllCanUnloadNow, DllRegisterServer, DllUnregisterServer
 * like any in-process server; registered in the VM with regsvr32.
 */
#include "calc.h"
#include <stdio.h>

static HMODULE self;
static LONG objects, locks;

typedef struct { ICalc iface; LONG refs; } Calc;
static HRESULT STDMETHODCALLTYPE c_qi(ICalc *t, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_ICalc)) { *out = t; t->lpVtbl->AddRef(t); return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE c_addref(ICalc *t) { return InterlockedIncrement(&((Calc *)t)->refs); }
static ULONG STDMETHODCALLTYPE c_release(ICalc *t)
{
    LONG r = InterlockedDecrement(&((Calc *)t)->refs);
    if (!r) { HeapFree(GetProcessHeap(), 0, t); InterlockedDecrement(&objects); }
    return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE c_add(ICalc *t, int a, int b, int *out) { (void)t; if (!out) return E_POINTER; *out = a + b; return S_OK; }
static HRESULT STDMETHODCALLTYPE c_concat(ICalc *t, BSTR a, BSTR b, BSTR *out)
{
    (void)t;
    if (!out) return E_POINTER;
    UINT la = SysStringLen(a), lb = SysStringLen(b);
    *out = SysAllocStringLen(NULL, la + lb);
    if (!*out) return E_OUTOFMEMORY;
    memcpy(*out, a, la * 2);
    memcpy(*out + la, b, lb * 2);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE c_describe(ICalc *t, VARIANT in, VARIANT *out)
{
    (void)t;
    VariantInit(out);
    return VariantChangeType(out, &in, VARIANT_ALPHABOOL, VT_BSTR);
}
static HRESULT STDMETHODCALLTYPE c_sum(ICalc *t, SAFEARRAY *sa, double *out)
{
    (void)t;
    LONG lo, hi;
    if (!sa || !out || SafeArrayGetDim(sa) != 1) return E_INVALIDARG;
    SafeArrayGetLBound(sa, 1, &lo);
    SafeArrayGetUBound(sa, 1, &hi);
    double s = 0;
    for (LONG i = lo; i <= hi; i++) {
        VARIANT v, d;
        VariantInit(&v); VariantInit(&d);
        HRESULT r = SafeArrayGetElement(sa, &i, &v);
        if (FAILED(r)) return r;
        r = VariantChangeType(&d, &v, 0, VT_R8);
        VariantClear(&v);
        if (FAILED(r)) return r;
        s += d.dblVal;
    }
    *out = s;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE c_objects(ICalc *t, int *out) { (void)t; *out = (int)objects; return S_OK; }
static const ICalcVtbl calc_vtbl = { c_qi, c_addref, c_release, c_add, c_concat, c_describe, c_sum, c_objects };

/* the class factory */
static HRESULT STDMETHODCALLTYPE f_qi(IClassFactory *f, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IClassFactory)) { *out = f; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE f_addref(IClassFactory *f) { (void)f; InterlockedIncrement(&locks); return 2; }
static ULONG STDMETHODCALLTYPE f_release(IClassFactory *f) { (void)f; InterlockedDecrement(&locks); return 1; }
static HRESULT STDMETHODCALLTYPE f_create(IClassFactory *f, IUnknown *outer, REFIID iid, void **out)
{
    (void)f;
    if (!out) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    Calc *c = HeapAlloc(GetProcessHeap(), 0, sizeof *c);
    if (!c) return E_OUTOFMEMORY;
    c->iface.lpVtbl = &calc_vtbl; c->refs = 1;
    InterlockedIncrement(&objects);
    HRESULT r = c_qi(&c->iface, iid, out);
    c_release(&c->iface);
    return r;
}
static HRESULT STDMETHODCALLTYPE f_lock(IClassFactory *f, BOOL lock) { (void)f; if (lock) InterlockedIncrement(&locks); else InterlockedDecrement(&locks); return S_OK; }
static const IClassFactoryVtbl factory_vtbl = { f_qi, f_addref, f_release, f_create, f_lock };
static IClassFactory factory = { (IClassFactoryVtbl *)&factory_vtbl };

__declspec(dllexport) HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **out)
{
    if (!IsEqualGUID(clsid, &CLSID_PortalsCalc)) { *out = NULL; return CLASS_E_CLASSNOTAVAILABLE; }
    return f_qi(&factory, iid, out) == S_OK ? (f_addref(&factory), S_OK) : E_NOINTERFACE;
}
__declspec(dllexport) HRESULT WINAPI DllCanUnloadNow(void) { return objects == 0 && locks == 0 ? S_OK : S_FALSE; }

static LONG set(HKEY root, const char *key, const char *name, const char *value)
{
    HKEY k;
    LONG e = RegCreateKeyExA(root, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL);
    if (e) return e;
    e = RegSetValueExA(k, name, 0, REG_SZ, (const BYTE *)value, (DWORD)strlen(value) + 1);
    RegCloseKey(k);
    return e;
}
#define CLSID_STR "{6E1A5B0C-2D4F-4E8A-9C3B-5F7D1A2B3C4D}"
__declspec(dllexport) HRESULT WINAPI DllRegisterServer(void)
{
    char path[MAX_PATH];
    GetModuleFileNameA(self, path, MAX_PATH);
    if (set(HKEY_CLASSES_ROOT, "CLSID\\" CLSID_STR, NULL, "Portals COM test calculator") ||
        set(HKEY_CLASSES_ROOT, "CLSID\\" CLSID_STR "\\InprocServer32", NULL, path) ||
        set(HKEY_CLASSES_ROOT, "CLSID\\" CLSID_STR "\\InprocServer32", "ThreadingModel", "Apartment") ||
        set(HKEY_CLASSES_ROOT, "CLSID\\" CLSID_STR "\\ProgID", NULL, "Portals.Calculator.1") ||
        set(HKEY_CLASSES_ROOT, "Portals.Calculator\\CLSID", NULL, CLSID_STR) ||
        set(HKEY_CLASSES_ROOT, "Portals.Calculator.1\\CLSID", NULL, CLSID_STR)) return (HRESULT)0x80040201;   /* SELFREG_E_CLASS */
    printf("comsrv: registered %s at %s\n", CLSID_STR, path);
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI DllUnregisterServer(void)
{
    RegDeleteTreeA(HKEY_CLASSES_ROOT, "CLSID\\" CLSID_STR);
    RegDeleteTreeA(HKEY_CLASSES_ROOT, "Portals.Calculator");
    RegDeleteTreeA(HKEY_CLASSES_ROOT, "Portals.Calculator.1");
    printf("comsrv: unregistered\n");
    return S_OK;
}
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void *res)
{
    (void)res;
    if (reason == DLL_PROCESS_ATTACH) { self = h; DisableThreadLibraryCalls(h); }
    return TRUE;
}
