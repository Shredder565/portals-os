/*
 * comtest.c - the COM / OLE Automation test (tests/com/run.sh):
 *   comtest          ole32: apartments, GUID strings, task memory, IMalloc,
 *                    CoCreateInstance of comsrv.dll's class (found through
 *                    HKCR\CLSID\{...}\InprocServer32 after regsvr32), its
 *                    methods with BSTR / VARIANT / SAFEARRAY arguments,
 *                    CoRegisterClassObject, the built-in file dialog class;
 *                    oleaut32: BSTR, VARIANT conversions, SAFEARRAYs.
 *   comtest unreg    after regsvr32 /u: the class is gone (REGDB_E_CLASSNOTREG)
 * Prints "check NAME ok|FAILED" lines and "RESULT comtest OK checks=N".
 */
#define COBJMACROS
#include "calc.h"
#include <shobjidl.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static int fails, checks;
static void check(const char *name, int ok, const char *detail)
{
    checks++;
    if (!ok) fails++;
    printf("check %s %s%s%s\n", name, ok ? "ok" : "FAILED", detail ? " " : "", detail ? detail : "");
}
static char *u8(const wchar_t *w) { static char b[8][300]; static int k; k = (k + 1) & 7; WideCharToMultiByte(CP_UTF8, 0, w ? w : L"(null)", -1, b[k], 300, NULL, NULL); return b[k]; }

/* a class registered by this program (CoRegisterClassObject) */
static const GUID CLSID_Local = { 0x11112222, 0x3333, 0x4444, { 0x55, 0x55, 0x66, 0x66, 0x77, 0x77, 0x88, 0x88 } };
static int local_created;
static HRESULT STDMETHODCALLTYPE lf_qi(IClassFactory *f, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IClassFactory)) { *out = f; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE lf_addref(IClassFactory *f) { (void)f; return 2; }
static ULONG STDMETHODCALLTYPE lf_release(IClassFactory *f) { (void)f; return 1; }
static HRESULT STDMETHODCALLTYPE lf_create(IClassFactory *f, IUnknown *outer, REFIID iid, void **out)
{
    (void)outer; (void)iid;
    local_created++;
    *out = f;                              /* the factory doubles as the object (IUnknown only) */
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE lf_lock(IClassFactory *f, BOOL l) { (void)f; (void)l; return S_OK; }
static IClassFactoryVtbl lf_vtbl = { lf_qi, lf_addref, lf_release, lf_create, lf_lock };
static IClassFactory local_factory = { &lf_vtbl };

static DWORD WINAPI mta_thread(void *p)
{
    HRESULT *r = p;
    r[0] = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    r[1] = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);       /* the other model: refused */
    CoUninitialize();
    return 0;
}

int main(int argc, char **argv)
{
    char d[200];
    if (argc > 1 && !strcmp(argv[1], "unreg")) {
        CoInitialize(NULL);
        ICalc *c = NULL;
        HRESULT r = CoCreateInstance(&CLSID_PortalsCalc, NULL, CLSCTX_INPROC_SERVER, &IID_ICalc, (void **)&c);
        CLSID cl;
        HRESULT r2 = CLSIDFromProgID(L"Portals.Calculator", &cl);
        CoUninitialize();
        if (r == REGDB_E_CLASSNOTREG && FAILED(r2)) printf("RESULT comtest unreg OK\n");
        else printf("RESULT comtest unreg FAILED 0x%08lx 0x%08lx\n", (unsigned long)r, (unsigned long)r2);
        return 0;
    }

    /* ---- apartments ---- */
    HRESULT r = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    check("CoInitializeEx STA", r == S_OK, NULL);
    check("CoInitialize again = S_FALSE", CoInitialize(NULL) == S_FALSE, NULL);
    CoUninitialize();
    check("CoInitializeEx MTA on an STA thread = RPC_E_CHANGED_MODE", CoInitializeEx(NULL, COINIT_MULTITHREADED) == RPC_E_CHANGED_MODE, NULL);
    HRESULT tr[2] = { 1, 1 };
    HANDLE th = CreateThread(NULL, 0, mta_thread, tr, 0, NULL);
    WaitForSingleObject(th, 5000);
    CloseHandle(th);
    snprintf(d, sizeof d, "0x%08lx 0x%08lx", (unsigned long)tr[0], (unsigned long)tr[1]);
    check("another thread: MTA, then STA refused", tr[0] == S_OK && tr[1] == RPC_E_CHANGED_MODE, d);
    APTTYPE at; APTTYPEQUALIFIER aq;
    check("CoGetApartmentType = STA", CoGetApartmentType(&at, &aq) == S_OK && at == APTTYPE_STA, NULL);

    /* ---- GUIDs ---- */
    wchar_t s[64];
    int n = StringFromGUID2(&CLSID_PortalsCalc, s, 64);
    check("StringFromGUID2", n == 39 && !wcscmp(s, L"{6E1A5B0C-2D4F-4E8A-9C3B-5F7D1A2B3C4D}"), u8(s));
    CLSID g;
    check("CLSIDFromString round trip", CLSIDFromString(s, &g) == S_OK && IsEqualGUID(&g, &CLSID_PortalsCalc), NULL);
    check("CLSIDFromString lower case", CLSIDFromString(L"{6e1a5b0c-2d4f-4e8a-9c3b-5f7d1a2b3c4d}", &g) == S_OK && IsEqualGUID(&g, &CLSID_PortalsCalc), NULL);
    check("CLSIDFromString garbage = CO_E_CLASSSTRING", CLSIDFromString(L"{not-a-guid}", &g) == CO_E_CLASSSTRING, NULL);
    IID iid;
    check("IIDFromString", IIDFromString(L"{A1B2C3D4-0001-4000-8000-00AA00BB00CC}", &iid) == S_OK && IsEqualGUID(&iid, &IID_ICalc), NULL);
    LPOLESTR str = NULL;
    r = StringFromCLSID(&IID_ICalc, &str);
    check("StringFromCLSID (CoTaskMem)", r == S_OK && str && !wcscmp(str, L"{A1B2C3D4-0001-4000-8000-00AA00BB00CC}"), u8(str));
    CoTaskMemFree(str);
    GUID a, b;
    CoCreateGuid(&a); CoCreateGuid(&b);
    check("CoCreateGuid: version 4, variant 10, unique", (a.Data3 >> 12) == 4 && (a.Data4[0] & 0xC0) == 0x80 && !IsEqualGUID(&a, &b), NULL);

    /* ---- task memory ---- */
    char *m = CoTaskMemAlloc(100);
    memset(m, 'x', 100);
    m = CoTaskMemRealloc(m, 5000);
    check("CoTaskMemAlloc / Realloc keep the data", m && m[0] == 'x' && m[99] == 'x', NULL);
    CoTaskMemFree(m);
    CoTaskMemFree(NULL);
    IMalloc *im = NULL;
    check("CoGetMalloc", CoGetMalloc(1, &im) == S_OK && im, NULL);
    if (im) { void *p = IMalloc_Alloc(im, 64); check("IMalloc Alloc/GetSize/Free", p && IMalloc_GetSize(im, p) >= 64, NULL); IMalloc_Free(im, p); IMalloc_Release(im); }

    /* ---- the registered in-process server ---- */
    CLSID pc;
    r = CLSIDFromProgID(L"Portals.Calculator", &pc);
    check("CLSIDFromProgID (HKCR\\Portals.Calculator\\CLSID)", r == S_OK && IsEqualGUID(&pc, &CLSID_PortalsCalc), NULL);
    ICalc *c = NULL;
    r = CoCreateInstance(&pc, NULL, CLSCTX_INPROC_SERVER, &IID_ICalc, (void **)&c);
    snprintf(d, sizeof d, "0x%08lx", (unsigned long)r);
    check("CoCreateInstance from InprocServer32 (comsrv.dll)", r == S_OK && c, d);
    if (c) {
        int sum = 0;
        check("ICalc::Add", c->lpVtbl->Add(c, 40, 2, &sum) == S_OK && sum == 42, NULL);
        BSTR b1 = SysAllocString(L"Portals "), b2 = SysAllocString(L"COM"), out = NULL;
        r = c->lpVtbl->Concat(c, b1, b2, &out);
        check("ICalc::Concat (BSTR in and out)", r == S_OK && out && !wcscmp(out, L"Portals COM") && SysStringLen(out) == 11, u8(out));
        SysFreeString(b1); SysFreeString(b2); SysFreeString(out);
        VARIANT v, res;
        VariantInit(&v); VariantInit(&res);
        v.vt = VT_R8; v.dblVal = 2.5;
        r = c->lpVtbl->Describe(c, v, &res);
        check("ICalc::Describe (VARIANT R8 -> BSTR)", r == S_OK && res.vt == VT_BSTR && !wcscmp(res.bstrVal, L"2.5"), res.vt == VT_BSTR ? u8(res.bstrVal) : "not a BSTR");
        VariantClear(&res);
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
        r = c->lpVtbl->Describe(c, v, &res);
        check("ICalc::Describe (VARIANT BOOL -> \"True\")", r == S_OK && res.vt == VT_BSTR && !wcscmp(res.bstrVal, L"True"), res.vt == VT_BSTR ? u8(res.bstrVal) : "");
        VariantClear(&res);
        SAFEARRAY *sa = SafeArrayCreateVector(VT_VARIANT, 0, 3);
        LONG i0 = 0, i1 = 1, i2 = 2;
        VARIANT e;
        VariantInit(&e); e.vt = VT_I4; e.lVal = 10; SafeArrayPutElement(sa, &i0, &e);
        e.vt = VT_R8; e.dblVal = 0.5; SafeArrayPutElement(sa, &i1, &e);
        e.vt = VT_BSTR; e.bstrVal = SysAllocString(L"31.5"); SafeArrayPutElement(sa, &i2, &e); VariantClear(&e);
        double total = 0;
        check("ICalc::Sum (SAFEARRAY of VARIANTs: I4, R8, BSTR)", c->lpVtbl->Sum(c, sa, &total) == S_OK && total == 42.0, NULL);
        SafeArrayDestroy(sa);
        int objs = 0;
        c->lpVtbl->Objects(c, &objs);
        check("server counts one live object", objs == 1, NULL);
        IUnknown *u = NULL;
        check("QueryInterface IUnknown", c->lpVtbl->QueryInterface(c, &IID_IUnknown, (void **)&u) == S_OK && u, NULL);
        if (u) u->lpVtbl->Release(u);
        void *none = (void *)1;
        check("QueryInterface of an unknown IID = E_NOINTERFACE", c->lpVtbl->QueryInterface(c, &IID_IDispatch, &none) == E_NOINTERFACE && !none, NULL);
        check("Release to zero", c->lpVtbl->Release(c) == 0, NULL);
    }
    IClassFactory *cf = NULL;
    check("CoGetClassObject (IClassFactory)", CoGetClassObject(&CLSID_PortalsCalc, CLSCTX_INPROC_SERVER, NULL, &IID_IClassFactory, (void **)&cf) == S_OK && cf, NULL);
    if (cf) IClassFactory_Release(cf);
    MULTI_QI mq[2] = { { &IID_ICalc, NULL, 0 }, { &IID_IUnknown, NULL, 0 } };
    r = CoCreateInstanceEx(&CLSID_PortalsCalc, NULL, CLSCTX_INPROC_SERVER, NULL, 2, mq);
    check("CoCreateInstanceEx with two interfaces", r == S_OK && mq[0].pItf && mq[1].pItf, NULL);
    for (int i = 0; i < 2; i++) if (mq[i].pItf) mq[i].pItf->lpVtbl->Release(mq[i].pItf);
    const GUID nope = { 0xDEADBEEF, 1, 2, { 3, 4, 5, 6, 7, 8, 9, 10 } };
    void *x = NULL;
    check("unregistered CLSID = REGDB_E_CLASSNOTREG", CoCreateInstance(&nope, NULL, CLSCTX_ALL, &IID_IUnknown, &x) == REGDB_E_CLASSNOTREG, NULL);

    /* ---- a class registered by this process ---- */
    DWORD cookie = 0;
    check("CoRegisterClassObject", CoRegisterClassObject(&CLSID_Local, (IUnknown *)&local_factory, CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE, &cookie) == S_OK, NULL);
    r = CoCreateInstance(&CLSID_Local, NULL, CLSCTX_INPROC_SERVER, &IID_IUnknown, &x);
    check("CoCreateInstance finds the registered class object", r == S_OK && local_created == 1, NULL);
    check("CoRevokeClassObject", CoRevokeClassObject(cookie) == S_OK && CoCreateInstance(&CLSID_Local, NULL, CLSCTX_INPROC_SERVER, &IID_IUnknown, &x) == REGDB_E_CLASSNOTREG, NULL);

    /* ---- the built-in file dialog class (not shown) ---- */
    IFileOpenDialog *fd = NULL;
    r = CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&fd);
    if (fd) {
        DWORD opt = 0;
        IFileOpenDialog_SetOptions(fd, FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        IFileOpenDialog_GetOptions(fd, &opt);
        check("CLSID_FileOpenDialog: IFileOpenDialog, SetOptions/GetOptions", opt == (FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM), NULL);
        IFileOpenDialog_Release(fd);
    } else check("CLSID_FileOpenDialog: IFileOpenDialog", 0, NULL);
    IShellItem *si = NULL;
    r = SHCreateItemFromParsingName(L"C:\\PORTALS\\APPS\\comtest.exe", NULL, &IID_IShellItem, (void **)&si);
    if (si) {
        LPWSTR nm = NULL;
        IShellItem_GetDisplayName(si, SIGDN_NORMALDISPLAY, &nm);
        check("SHCreateItemFromParsingName + IShellItem::GetDisplayName", nm && !wcscmp(nm, L"comtest.exe"), u8(nm));
        CoTaskMemFree(nm);
        IShellItem_Release(si);
    } else check("SHCreateItemFromParsingName", 0, NULL);

    /* ---- BSTR ---- */
    BSTR bs = SysAllocString(L"hello");
    check("SysAllocString / SysStringLen / SysStringByteLen", SysStringLen(bs) == 5 && SysStringByteLen(bs) == 10 && ((UINT *)bs)[-1] == 10, NULL);
    check("SysReAllocString", SysReAllocString(&bs, L"hello, world") && SysStringLen(bs) == 12 && !wcscmp(bs, L"hello, world"), NULL);
    SysFreeString(bs);
    bs = SysAllocStringLen(L"a\0b", 3);
    check("SysAllocStringLen keeps an embedded NUL", SysStringLen(bs) == 3 && bs[1] == 0 && bs[2] == 'b' && bs[3] == 0, NULL);
    SysFreeString(bs);
    bs = SysAllocStringByteLen("abc", 3);
    check("SysAllocStringByteLen", SysStringByteLen(bs) == 3 && SysStringLen(bs) == 1, NULL);
    SysFreeString(bs);
    check("SysStringLen(NULL) = 0", SysStringLen(NULL) == 0, NULL);

    /* ---- VARIANT ---- */
    VARIANT v1, v2;
    VariantInit(&v1); VariantInit(&v2);
    v1.vt = VT_I4; v1.lVal = 42;
    check("VariantChangeType I4 -> BSTR", VariantChangeType(&v2, &v1, 0, VT_BSTR) == S_OK && v2.vt == VT_BSTR && !wcscmp(v2.bstrVal, L"42"), NULL);
    VARIANT v3; VariantInit(&v3);
    check("VariantCopy makes a new BSTR", VariantCopy(&v3, &v2) == S_OK && v3.bstrVal != v2.bstrVal && !wcscmp(v3.bstrVal, L"42"), NULL);
    VariantClear(&v2); VariantClear(&v3);
    v1.vt = VT_BSTR; v1.bstrVal = SysAllocString(L"3.25");
    check("VariantChangeType BSTR -> R8", VariantChangeType(&v2, &v1, 0, VT_R8) == S_OK && v2.vt == VT_R8 && v2.dblVal == 3.25, NULL);
    VariantClear(&v1);
    v1.vt = VT_R8; v1.dblVal = 2.5;
    check("VariantChangeType R8 2.5 -> I4 = 2 (banker's rounding)", VariantChangeType(&v2, &v1, 0, VT_I4) == S_OK && v2.lVal == 2, NULL);
    v1.dblVal = 3.5;
    check("VariantChangeType R8 3.5 -> I4 = 4", VariantChangeType(&v2, &v1, 0, VT_I4) == S_OK && v2.lVal == 4, NULL);
    v1.vt = VT_I4; v1.lVal = 100000;
    check("VariantChangeType I4 100000 -> I2 = DISP_E_OVERFLOW", VariantChangeType(&v2, &v1, 0, VT_I2) == DISP_E_OVERFLOW, NULL);
    v1.vt = VT_BSTR; v1.bstrVal = SysAllocString(L"abc");
    check("VariantChangeType \"abc\" -> I4 = DISP_E_TYPEMISMATCH", VariantChangeType(&v2, &v1, 0, VT_I4) == DISP_E_TYPEMISMATCH, NULL);
    VariantClear(&v1);
    v1.vt = VT_I2; v1.iVal = -1;
    check("VariantChangeType I2 -1 -> BOOL", VariantChangeType(&v2, &v1, 0, VT_BOOL) == S_OK && v2.vt == VT_BOOL && v2.boolVal == VARIANT_TRUE, NULL);
    v1.vt = VT_BSTR; v1.bstrVal = SysAllocString(L"12/13/2026 3:04:05 PM");
    SYSTEMTIME st;
    r = VariantChangeType(&v2, &v1, 0, VT_DATE);
    check("VariantChangeType BSTR -> DATE, VariantTimeToSystemTime", r == S_OK && VariantTimeToSystemTime(v2.date, &st) && st.wYear == 2026 && st.wMonth == 12 && st.wDay == 13 && st.wHour == 15 && st.wMinute == 4 && st.wSecond == 5, NULL);
    VariantClear(&v1);
    v1.vt = VT_CY; v1.cyVal.int64 = 123456;          /* 12.3456 */
    r = VariantChangeType(&v2, &v1, 0, VT_BSTR);
    check("VariantChangeType CY -> BSTR", r == S_OK && !wcscmp(v2.bstrVal, L"12.3456"), v2.vt == VT_BSTR ? u8(v2.bstrVal) : "");
    VariantClear(&v2);
    check("VariantClear of VT_EMPTY", VariantClear(&v1) == S_OK && v1.vt == VT_EMPTY, NULL);

    /* ---- SAFEARRAY ---- */
    SAFEARRAYBOUND bd[2] = { { 3, 1 }, { 4, 0 } };                  /* [1..3][0..3] */
    SAFEARRAY *sa = SafeArrayCreate(VT_I4, 2, bd);
    LONG lb = 0, ub = 0;
    SafeArrayGetLBound(sa, 1, &lb); SafeArrayGetUBound(sa, 1, &ub);
    LONG lb2 = 0, ub2 = 0;
    SafeArrayGetLBound(sa, 2, &lb2); SafeArrayGetUBound(sa, 2, &ub2);
    check("SafeArrayCreate 2-D bounds", sa && SafeArrayGetDim(sa) == 2 && SafeArrayGetElemsize(sa) == 4 && lb == 1 && ub == 3 && lb2 == 0 && ub2 == 3, NULL);
    for (LONG i = 1; i <= 3; i++) for (LONG j = 0; j <= 3; j++) { LONG ix[2] = { i, j }; LONG val = i * 10 + j; SafeArrayPutElement(sa, ix, &val); }
    LONG ix[2] = { 2, 3 }, got = 0;
    SafeArrayGetElement(sa, ix, &got);
    LONG *data = NULL;
    SafeArrayAccessData(sa, (void **)&data);
    check("SafeArrayPut/GetElement, AccessData (first index fastest)", got == 23 && data && data[0] == 10 && data[1] == 20 && data[3] == 11, NULL);
    check("SafeArrayDestroy while locked = DISP_E_ARRAYISLOCKED", SafeArrayDestroy(sa) == DISP_E_ARRAYISLOCKED, NULL);
    SafeArrayUnaccessData(sa);
    LONG bad[2] = { 4, 0 };
    check("SafeArrayGetElement out of range = DISP_E_BADINDEX", SafeArrayGetElement(sa, bad, &got) == DISP_E_BADINDEX, NULL);
    check("SafeArrayDestroy", SafeArrayDestroy(sa) == S_OK, NULL);
    SAFEARRAY *sb = SafeArrayCreateVector(VT_BSTR, 0, 2);
    LONG k0 = 0, k1 = 1;
    BSTR in1 = SysAllocString(L"one");
    SafeArrayPutElement(sb, &k0, in1);
    SysFreeString(in1);                                              /* the array keeps its own copy */
    BSTR in2 = SysAllocString(L"two");
    SafeArrayPutElement(sb, &k1, in2);
    SysFreeString(in2);
    SAFEARRAY *sc = NULL;
    SafeArrayCopy(sb, &sc);
    BSTR o1 = NULL;
    SafeArrayGetElement(sc, &k0, &o1);
    VARTYPE vt = 0;
    SafeArrayGetVartype(sc, &vt);
    check("BSTR vector: put copies, SafeArrayCopy, GetElement copies, vartype", o1 && !wcscmp(o1, L"one") && vt == VT_BSTR, NULL);
    SysFreeString(o1);
    SAFEARRAYBOUND nb = { 5, 0 };
    check("SafeArrayRedim", SafeArrayRedim(sb, &nb) == S_OK && (SafeArrayGetUBound(sb, 1, &ub), ub == 4), NULL);
    SafeArrayDestroy(sb); SafeArrayDestroy(sc);

    CoFreeUnusedLibraries();
    CoUninitialize();
    if (fails) printf("RESULT comtest FAILED %d of %d checks\n", fails, checks);
    else printf("RESULT comtest OK checks=%d\n", checks);
    return fails ? 1 : 0;
}
