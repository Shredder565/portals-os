/*
 * comlsrv.c - an out-of-process COM server (LocalServer32) for the tests:
 * a single-threaded apartment with a message loop that offers the class
 * CLSID_PortalsCalc; its objects are IDispatch only.
 *   comlsrv /RegServer | /UnregServer     HKCR\CLSID\{...}\LocalServer32
 *   comlsrv -Embedding                    started by COM
 * It leaves when its last object is released.
 */
#include "comdisp.h"

static LONG objects, locks;
static DWORD main_tid;
static void maybe_quit(void) { if (!objects && !locks) PostThreadMessageW(main_tid, WM_QUIT, 0, 0); }
static void obj_gone(DispObj *o) { (void)o; InterlockedDecrement(&objects); maybe_quit(); }

static const wchar_t *const child_names[] = { L"Name", NULL };
static HRESULT child_invoke(DispObj *o, DISPID id, DISPPARAMS *dp, VARIANT *res, EXCEPINFO *ei)
{
    (void)dp; (void)ei;
    if (id != 1) return DISP_E_MEMBERNOTFOUND;
    V_VT(res) = VT_BSTR; V_BSTR(res) = SysAllocString(o->text);
    return S_OK;
}
static const wchar_t *const calc_names[] = { L"Add", L"Concat", L"Scale", L"IsPositive", L"Pid", L"OnMainThread", L"SetCallback", L"Fire",
                                              L"MakeChild", L"Describe", L"Fail", L"Count", L"Echo", NULL };
static HRESULT calc_invoke(DispObj *o, DISPID id, DISPPARAMS *dp, VARIANT *res, EXCEPINFO *ei)
{
    switch (id) {
    case 1: if (dp->cArgs != 2) return DISP_E_BADPARAMCOUNT; V_VT(res) = VT_I4; V_I4(res) = V_I4(ARG(dp, 0)) + V_I4(ARG(dp, 1)); return S_OK;
    case 2: {
        if (dp->cArgs != 2 || V_VT(ARG(dp, 0)) != VT_BSTR || V_VT(ARG(dp, 1)) != VT_BSTR) return DISP_E_TYPEMISMATCH;
        V_VT(res) = VT_BSTR;
        return VarBstrCat(V_BSTR(ARG(dp, 0)), V_BSTR(ARG(dp, 1)), &V_BSTR(res));
    }
    case 3: if (dp->cArgs != 2 || V_VT(ARG(dp, 0)) != VT_R8) return DISP_E_TYPEMISMATCH; V_VT(res) = VT_R8; V_R8(res) = V_R8(ARG(dp, 0)) * V_I4(ARG(dp, 1)); return S_OK;
    case 4: V_VT(res) = VT_BOOL; V_BOOL(res) = V_I4(ARG(dp, 0)) > 0 ? VARIANT_TRUE : VARIANT_FALSE; return S_OK;
    case 5: V_VT(res) = VT_I4; V_I4(res) = (LONG)GetCurrentProcessId(); return S_OK;
    case 6: V_VT(res) = VT_BOOL; V_BOOL(res) = GetCurrentThreadId() == main_tid ? VARIANT_TRUE : VARIANT_FALSE; return S_OK;
    case 7:
        if (dp->cArgs != 1 || V_VT(ARG(dp, 0)) != VT_DISPATCH) return DISP_E_TYPEMISMATCH;
        if (o->other) IDispatch_Release(o->other);
        o->other = V_DISPATCH(ARG(dp, 0));
        if (o->other) IDispatch_AddRef(o->other);
        return S_OK;
    case 8: {                                           /* Fire(n): calls the client's OnEvent(n, "event n") and returns what it says */
        wchar_t t[32];
        if (!o->other) return E_UNEXPECTED;
        _snwprintf(t, 32, L"event %d", (int)V_I4(ARG(dp, 0)));
        return call(o->other, L"OnEvent", res, NULL, "is", (int)V_I4(ARG(dp, 0)), t);
    }
    case 9: {
        DispObj *c = disp_new(child_names, child_invoke);
        c->destroyed = obj_gone;
        InterlockedIncrement(&objects);
        wcsncpy(c->text, V_BSTR(ARG(dp, 0)), 63);
        V_VT(res) = VT_DISPATCH; V_DISPATCH(res) = (IDispatch *)c;
        return S_OK;
    }
    case 10: {                                          /* Describe(obj): "child:" + obj.Name; says whether obj is one of ours */
        IDispatch *d = NULL;
        VARIANT name;
        wchar_t t[128];
        VARIANT *a = ARG(dp, 0);
        if (V_VT(a) == VT_DISPATCH) { d = V_DISPATCH(a); IDispatch_AddRef(d); }
        else if (V_VT(a) == VT_UNKNOWN && FAILED(IUnknown_QueryInterface(V_UNKNOWN(a), &IID_IDispatch, (void **)&d))) return E_NOINTERFACE;
        if (!d) return E_POINTER;
        HRESULT hr = call(d, L"Name", &name, NULL, "");
        int ours = d->lpVtbl == &disp_vtbl;             /* our own object came back as itself, not as a proxy */
        IDispatch_Release(d);
        if (FAILED(hr)) return hr;
        _snwprintf(t, 128, L"%ls:%ls", ours ? L"child" : L"remote", V_BSTR(&name));
        VariantClear(&name);
        V_VT(res) = VT_BSTR; V_BSTR(res) = SysAllocString(t);
        return S_OK;
    }
    case 11:
        if (ei) { memset(ei, 0, sizeof *ei); ei->wCode = 1001; ei->bstrSource = SysAllocString(L"comlsrv"); ei->bstrDescription = SysAllocString(L"deliberate failure"); }
        return DISP_E_EXCEPTION;
    case 12: V_VT(res) = VT_I4; V_I4(res) = objects; return S_OK;
    case 13: return dp->cArgs == 1 ? VariantCopy(res, ARG(dp, 0)) : DISP_E_BADPARAMCOUNT;
    }
    return DISP_E_MEMBERNOTFOUND;
}

static HRESULT WINAPI cf_qi(IClassFactory *t, REFIID iid, void **out)
{
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IClassFactory)) { *out = t; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI cf_addref(IClassFactory *t) { (void)t; return 2; }
static ULONG WINAPI cf_release(IClassFactory *t) { (void)t; return 1; }
static HRESULT WINAPI cf_create(IClassFactory *t, IUnknown *outer, REFIID iid, void **out)
{
    (void)t;
    if (outer) return CLASS_E_NOAGGREGATION;
    DispObj *o = disp_new(calc_names, calc_invoke);
    o->destroyed = obj_gone;
    InterlockedIncrement(&objects);
    HRESULT hr = IDispatch_QueryInterface((IDispatch *)o, iid, out);
    IDispatch_Release((IDispatch *)o);
    return hr;
}
static HRESULT WINAPI cf_lock(IClassFactory *t, BOOL lock) { (void)t; if (lock) InterlockedIncrement(&locks); else { InterlockedDecrement(&locks); maybe_quit(); } return S_OK; }
static IClassFactoryVtbl cf_vtbl = { cf_qi, cf_addref, cf_release, cf_create, cf_lock };
static IClassFactory factory = { &cf_vtbl };

int main(int argc, char **argv)
{
    /* stdout stays as it is: Portals writes it line by line, so other output cannot land inside a line */
    const wchar_t *key = L"CLSID\\" CLSID_STR L"\\LocalServer32";
    if (argc > 1 && !_stricmp(argv[1], "/RegServer")) {
        wchar_t path[MAX_PATH];
        HKEY k;
        GetModuleFileNameW(NULL, path, MAX_PATH);
        LONG e = RegCreateKeyExW(HKEY_CLASSES_ROOT, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL);
        if (!e) { e = RegSetValueExW(k, NULL, 0, REG_SZ, (BYTE *)path, (DWORD)(wcslen(path) + 1) * 2); RegCloseKey(k); }
        if (e) printf("comlsrv: registration failed (%ld)\n", e); else printf("comlsrv: registered %ls\n", path);
        return (int)e;
    }
    if (argc > 1 && !_stricmp(argv[1], "/UnregServer")) { RegDeleteTreeW(HKEY_CLASSES_ROOT, L"CLSID\\" CLSID_STR); printf("comlsrv: unregistered\n"); return 0; }
    if (argc < 2 || _stricmp(argv[1], "-Embedding")) { printf("comlsrv: a COM server; /RegServer registers it, COM starts it\n"); return 1; }
    DWORD cookie = 0;
    MSG msg;
    main_tid = GetCurrentThreadId();
    PeekMessageW(&msg, NULL, 0, 0, PM_NOREMOVE);          /* the thread has a message queue from here on */
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr)) hr = CoRegisterClassObject(&CLSID_PortalsCalc, (IUnknown *)&factory, CLSCTX_LOCAL_SERVER, REGCLS_MULTIPLEUSE, &cookie);
    if (FAILED(hr)) { printf("comlsrv: CoRegisterClassObject failed 0x%08lx\n", hr); return 2; }
    printf("comlsrv: class registered, serving (process %lu)\n", GetCurrentProcessId());
    while (GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    CoRevokeClassObject(cookie);
    CoUninitialize();
    printf("comlsrv: last object released, leaving\n");
    return 0;
}
