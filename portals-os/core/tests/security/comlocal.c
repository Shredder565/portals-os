/*
 * comlocal.c - out-of-process COM from the client's side (tests/security/run.sh).
 *   comlocal        CoCreateInstance(CLSCTX_LOCAL_SERVER) starts comlsrv.exe; IDispatch
 *                   calls with numbers, strings, booleans, doubles; a callback object of
 *                   ours that the server calls while we wait; objects passed both ways;
 *                   the server ends when the last reference is released.
 *   comlocal sta    one process: an object of an STA marshaled to another thread
 *                   (CoMarshalInterThreadInterfaceInStream); the calls run on the STA's
 *                   thread while it waits in CoWaitForMultipleHandles / its message loop.
 *   comlocal kill   a client that dies holding an object: the server notices and ends.
 */
#include "comdisp.h"

static int checks, failed;
static void check(const char *name, int ok, const char *fmt, ...)
{
    char d[300] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d, sizeof d, fmt, ap);
    va_end(ap);
    checks++;
    if (!ok) failed++;
    printf("check %s %s %s\n", name, ok ? "ok" : "FAILED", d);
}

/* our own object: OnEvent(n, text) -> n * n; Name -> "client-sink" */
static const wchar_t *const sink_names[] = { L"OnEvent", L"Name", NULL };
static DWORD sink_tid;
static int sink_calls;
static wchar_t sink_text[64];
static HRESULT sink_invoke(DispObj *o, DISPID id, DISPPARAMS *dp, VARIANT *res, EXCEPINFO *ei)
{
    (void)o; (void)ei;
    if (id == 1) {
        sink_calls++;
        sink_tid = GetCurrentThreadId();
        if (dp->cArgs > 1 && V_VT(ARG(dp, 1)) == VT_BSTR) wcsncpy(sink_text, V_BSTR(ARG(dp, 1)), 63);
        V_VT(res) = VT_I4; V_I4(res) = V_I4(ARG(dp, 0)) * V_I4(ARG(dp, 0));
        return S_OK;
    }
    if (id == 2) { V_VT(res) = VT_BSTR; V_BSTR(res) = SysAllocString(L"client-sink"); return S_OK; }
    return DISP_E_MEMBERNOTFOUND;
}

static int main_test(void)
{
    IDispatch *d = NULL, *d2 = NULL;
    VARIANT v;
    EXCEPINFO ei;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    check("CoInitializeEx(STA)", hr == S_OK, "0x%08lx", hr);
    hr = CoCreateInstance(&CLSID_PortalsCalc, NULL, CLSCTX_INPROC_SERVER, &IID_IDispatch, (void **)&d);
    check("CLSCTX_INPROC_SERVER alone: REGDB_E_CLASSNOTREG", hr == REGDB_E_CLASSNOTREG, "0x%08lx", hr);
    hr = CoCreateInstance(&CLSID_PortalsCalc, NULL, CLSCTX_LOCAL_SERVER, &IID_IDispatch, (void **)&d);
    check("CoCreateInstance(CLSCTX_LOCAL_SERVER)", hr == S_OK && d, "0x%08lx", hr);
    if (!d) { printf("RESULT comlocal FAILED: no server\n"); return 1; }
    hr = call(d, L"Pid", &v, NULL, "");
    DWORD spid = (DWORD)V_I4(&v);
    check("the object lives in another process", hr == S_OK && V_VT(&v) == VT_I4 && spid && spid != GetCurrentProcessId(), "server %lu, client %lu", spid, GetCurrentProcessId());
    HANDLE sproc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, spid);
    check("OpenProcess(server)", sproc != NULL, "error %lu", GetLastError());
    hr = call(d, L"Add", &v, NULL, "ii", 2, 40);
    check("Add(2, 40) = 42 (VT_I4)", hr == S_OK && V_VT(&v) == VT_I4 && V_I4(&v) == 42, "0x%08lx %ld", hr, V_I4(&v));
    hr = call(d, L"Concat", &v, NULL, "ss", L"Hello, ", L"W\x00F6rld \x4E16\x754C");
    check("Concat(BSTR, BSTR)", hr == S_OK && V_VT(&v) == VT_BSTR && !wcscmp(V_BSTR(&v), L"Hello, W\x00F6rld \x4E16\x754C") && SysStringLen(V_BSTR(&v)) == 15, "0x%08lx len %u", hr, V_VT(&v) == VT_BSTR ? SysStringLen(V_BSTR(&v)) : 0);
    VariantClear(&v);
    hr = call(d, L"Scale", &v, NULL, "di", 1.5, 4);
    check("Scale(1.5, 4) = 6.0 (VT_R8)", hr == S_OK && V_VT(&v) == VT_R8 && V_R8(&v) == 6.0, "0x%08lx", hr);
    hr = call(d, L"IsPositive", &v, NULL, "i", -3);
    int neg = hr == S_OK && V_VT(&v) == VT_BOOL && V_BOOL(&v) == VARIANT_FALSE;
    hr = call(d, L"IsPositive", &v, NULL, "i", 5);
    check("IsPositive: VT_BOOL both ways", neg && hr == S_OK && V_VT(&v) == VT_BOOL && V_BOOL(&v) == VARIANT_TRUE, "");
    hr = call(d, L"OnMainThread", &v, NULL, "");
    check("the server's STA runs the call on its own thread", hr == S_OK && V_BOOL(&v) == VARIANT_TRUE, "");
    hr = call(d, L"NoSuchMethod", &v, NULL, "");
    check("an unknown name: DISP_E_UNKNOWNNAME", hr == DISP_E_UNKNOWNNAME, "0x%08lx", hr);
    memset(&ei, 0, sizeof ei);
    hr = call(d, L"Fail", &v, &ei, "");
    check("DISP_E_EXCEPTION with EXCEPINFO", hr == DISP_E_EXCEPTION && ei.wCode == 1001 && ei.bstrDescription && !wcscmp(ei.bstrDescription, L"deliberate failure") &&
          ei.bstrSource && !wcscmp(ei.bstrSource, L"comlsrv"), "0x%08lx code %u", hr, ei.wCode);
    SysFreeString(ei.bstrDescription); SysFreeString(ei.bstrSource);
    VARIANT big;
    V_VT(&big) = VT_I8; V_I8(&big) = 0x123456789ABCDEFll;
    {   /* Echo with a 64-bit integer */
        DISPID id; LPOLESTR n = (LPOLESTR)L"Echo";
        DISPPARAMS dp = { &big, NULL, 1, 0 };
        IDispatch_GetIDsOfNames(d, &IID_NULL, &n, 1, 0, &id);
        hr = IDispatch_Invoke(d, id, &IID_NULL, 0, DISPATCH_METHOD, &dp, &v, NULL, NULL);
        check("Echo(VT_I8)", hr == S_OK && V_VT(&v) == VT_I8 && V_I8(&v) == 0x123456789ABCDEFll, "0x%08lx", hr);
    }
    /* identity and QueryInterface across the process boundary */
    IUnknown *u1 = NULL, *u2 = NULL;
    void *nope = (void *)1;
    IDispatch_QueryInterface(d, &IID_IUnknown, (void **)&u1);
    IDispatch_QueryInterface(d, &IID_IUnknown, (void **)&u2);
    check("QueryInterface(IID_IUnknown) twice: the same pointer", u1 && u1 == u2, "");
    hr = IDispatch_QueryInterface(d, &IID_IPersist, &nope);
    check("QueryInterface for an interface the object does not have: E_NOINTERFACE", hr == E_NOINTERFACE && !nope, "0x%08lx", hr);
    if (u1) IUnknown_Release(u1);
    if (u2) IUnknown_Release(u2);

    /* a callback: the server calls our object while we wait for Fire to return */
    DispObj *sink = disp_new(sink_names, sink_invoke);
    hr = call(d, L"SetCallback", NULL, NULL, "o", (IDispatch *)sink);
    check("SetCallback(our IDispatch)", hr == S_OK && sink->refs >= 2, "0x%08lx refs %ld", hr, sink->refs);
    hr = call(d, L"Fire", &v, NULL, "i", 7);
    check("Fire(7): the server called OnEvent(7, \"event 7\") on our thread and returned its answer 49",
          hr == S_OK && V_VT(&v) == VT_I4 && V_I4(&v) == 49 && sink_calls == 1 && sink_tid == GetCurrentThreadId() && !wcscmp(sink_text, L"event 7"),
          "0x%08lx result %ld calls %d text %ls", hr, V_I4(&v), sink_calls, sink_text);
    for (int i = 0; i < 20; i++) call(d, L"Fire", &v, NULL, "i", i);
    check("20 more callbacks", sink_calls == 21 && V_I4(&v) == 361, "%d", sink_calls);
    /* objects as results and arguments */
    hr = call(d, L"MakeChild", &v, NULL, "s", L"kid");
    IDispatch *child = V_VT(&v) == VT_DISPATCH ? V_DISPATCH(&v) : NULL;
    check("MakeChild returns an object (VT_DISPATCH)", hr == S_OK && child, "0x%08lx vt %u", hr, V_VT(&v));
    if (child) {
        VARIANT n;
        hr = call(child, L"Name", &n, NULL, "");
        check("child.Name", hr == S_OK && V_VT(&n) == VT_BSTR && !wcscmp(V_BSTR(&n), L"kid"), "0x%08lx", hr);
        VariantClear(&n);
        hr = call(d, L"Describe", &n, NULL, "o", child);
        check("Describe(child): the server gets its own object back, not a proxy", hr == S_OK && V_VT(&n) == VT_BSTR && !wcscmp(V_BSTR(&n), L"child:kid"), "0x%08lx %ls", hr, V_VT(&n) == VT_BSTR ? V_BSTR(&n) : L"?");
        VariantClear(&n);
        hr = call(d, L"Describe", &n, NULL, "u", (IUnknown *)sink);
        check("Describe(our object as VT_UNKNOWN): the server calls back for its Name", hr == S_OK && V_VT(&n) == VT_BSTR && !wcscmp(V_BSTR(&n), L"remote:client-sink"), "0x%08lx %ls", hr, V_VT(&n) == VT_BSTR ? V_BSTR(&n) : L"?");
        VariantClear(&n);
    }
    /* a second object: the same server (REGCLS_MULTIPLEUSE) */
    hr = CoCreateInstance(&CLSID_PortalsCalc, NULL, CLSCTX_LOCAL_SERVER, &IID_IDispatch, (void **)&d2);
    call(d2, L"Pid", &v, NULL, "");
    check("a second CoCreateInstance uses the running server", hr == S_OK && (DWORD)V_I4(&v) == spid, "0x%08lx pid %ld", hr, V_I4(&v));
    call(d2, L"Count", &v, NULL, "");
    check("the server counts 3 objects", V_I4(&v) == 3, "%ld", V_I4(&v));
    /* CoMarshalInterface / CoUnmarshalInterface of a proxy */
    IStream *stm = NULL;
    IDispatch *d3 = NULL;
    LARGE_INTEGER zero = { .QuadPart = 0 };
    CreateStreamOnHGlobal(NULL, TRUE, &stm);
    hr = CoMarshalInterface(stm, &IID_IDispatch, (IUnknown *)d2, MSHCTX_LOCAL, NULL, MSHLFLAGS_NORMAL);
    IStream_Seek(stm, zero, STREAM_SEEK_SET, NULL);
    HRESULT hr2 = CoUnmarshalInterface(stm, &IID_IDispatch, (void **)&d3);
    check("CoMarshalInterface + CoUnmarshalInterface of a proxy: the same proxy", hr == S_OK && hr2 == S_OK && d3 == d2, "0x%08lx 0x%08lx", hr, hr2);
    if (d3) IDispatch_Release(d3);
    IStream_Release(stm);
    /* release everything: the server must end */
    call(d, L"SetCallback", NULL, NULL, "o", (IDispatch *)NULL);
    check("the server released our callback object", sink->refs == 1, "refs %ld", sink->refs);
    IDispatch_Release((IDispatch *)sink);
    if (child) IDispatch_Release(child);
    IDispatch_Release(d2);
    check("still running with one object left", WaitForSingleObject(sproc, 300) == WAIT_TIMEOUT, "");
    ULONG left = IDispatch_Release(d);
    DWORD w = WaitForSingleObject(sproc, 15000), code = 99;
    GetExitCodeProcess(sproc, &code);
    check("after the last Release the server process ends (exit code 0)", left == 0 && w == WAIT_OBJECT_0 && code == 0, "refs %lu wait %lu code %lu", left, w, code);
    CloseHandle(sproc);
    CoUninitialize();
    printf("RESULT comlocal %s checks=%d failed=%d\n", failed ? "FAILED" : "OK", checks, failed);
    return failed;
}

/* ---- STA marshaling between threads ---------------------------------------------------------- */
static IStream *g_stream;
static DWORD worker_ok, worker_calls, main_tid_;
static DWORD WINAPI worker(void *arg)
{
    int quit_after = (int)(INT_PTR)arg;
    IDispatch *p = NULL;
    VARIANT v;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr = CoGetInterfaceAndReleaseStream(g_stream, &IID_IDispatch, (void **)&p);
    worker_ok = hr == S_OK && p != NULL;
    for (int i = 1; worker_ok && i <= 5; i++) {
        hr = call(p, L"OnEvent", &v, NULL, "is", i, L"from the worker");
        if (hr == S_OK && V_I4(&v) == i * i) worker_calls++;
    }
    worker_ok = worker_ok && (void *)p != arg;
    if (p) IDispatch_Release(p);
    CoUninitialize();
    if (quit_after) PostThreadMessageW(main_tid_, WM_QUIT, 0, 0);
    return 0;
}
static int sta_test(void)
{
    MSG msg;
    main_tid_ = GetCurrentThreadId();
    PeekMessageW(&msg, NULL, 0, 0, PM_NOREMOVE);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    DispObj *obj = disp_new(sink_names, sink_invoke);
    /* in the same apartment: the pointer itself comes back */
    IStream *s = NULL;
    IDispatch *same = NULL;
    HRESULT hr = CoMarshalInterThreadInterfaceInStream(&IID_IDispatch, (IUnknown *)obj, &s);
    HRESULT hr2 = CoGetInterfaceAndReleaseStream(s, &IID_IDispatch, (void **)&same);
    check("sta: unmarshaled in its own apartment: the object itself", hr == S_OK && hr2 == S_OK && same == (IDispatch *)obj, "0x%08lx 0x%08lx", hr, hr2);
    if (same) IDispatch_Release(same);
    /* 1. the STA waits in CoWaitForMultipleHandles */
    hr = CoMarshalInterThreadInterfaceInStream(&IID_IDispatch, (IUnknown *)obj, &g_stream);
    check("sta: CoMarshalInterThreadInterfaceInStream", hr == S_OK, "0x%08lx", hr);
    HANDLE t = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    DWORD idx = 99;
    hr = CoWaitForMultipleHandles(0, 20000, 1, &t, &idx);
    check("sta: the worker (MTA) got a proxy and made 5 calls", hr == S_OK && idx == 0 && worker_ok && worker_calls == 5, "0x%08lx ok %lu calls %lu", hr, worker_ok, worker_calls);
    check("sta: every call ran on the apartment's thread", sink_calls == 5 && sink_tid == main_tid_ && !wcscmp(sink_text, L"from the worker"), "calls %d tid %lu (main %lu)", sink_calls, sink_tid, main_tid_);
    CloseHandle(t);
    /* 2. the STA sits in its message loop */
    worker_calls = 0; sink_calls = 0; sink_tid = 0;
    hr = CoMarshalInterThreadInterfaceInStream(&IID_IDispatch, (IUnknown *)obj, &g_stream);
    t = CreateThread(NULL, 0, worker, (void *)1, 0, NULL);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    WaitForSingleObject(t, 10000);
    check("sta: the same through the message loop (GetMessage / DispatchMessage)", hr == S_OK && worker_calls == 5 && sink_calls == 5 && sink_tid == main_tid_, "calls %lu/%d tid %lu", worker_calls, sink_calls, sink_tid);
    CloseHandle(t);
    Sleep(200);
    check("sta: the proxies are gone, one reference left", obj->refs == 1, "refs %ld", obj->refs);
    IDispatch_Release((IDispatch *)obj);
    CoUninitialize();
    printf("RESULT comlocal sta %s checks=%d\n", failed ? "FAILED" : "OK", checks);
    return failed;
}

/* ---- a client that dies ---------------------------------------------------------------------- */
#define PID_FILE "C:\\TEMP\\comlsrv-pid.txt"
static int holder(void)
{
    IDispatch *d = NULL;
    VARIANT v;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(&CLSID_PortalsCalc, NULL, CLSCTX_LOCAL_SERVER, &IID_IDispatch, (void **)&d))) return 3;
    call(d, L"Pid", &v, NULL, "");
    FILE *f = fopen(PID_FILE, "w");
    if (f) { fprintf(f, "%ld\n", V_I4(&v)); fclose(f); }
    printf("comlocal holder: holding an object of server %ld, ending without releasing it\n", V_I4(&v));
    TerminateProcess(GetCurrentProcess(), 5);
    return 5;
}
static int kill_test(void)
{
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    char cmd[] = "comlocal.exe holder";
    DWORD code = 0, spid = 0;
    CreateDirectoryA("C:\\TEMP", NULL);
    DeleteFileA(PID_FILE);
    check("kill: start the holder", CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi), "error %lu", GetLastError());
    WaitForSingleObject(pi.hProcess, 60000);
    GetExitCodeProcess(pi.hProcess, &code);
    FILE *f = fopen(PID_FILE, "r");
    if (f) { fscanf(f, "%lu", &spid); fclose(f); }
    check("kill: the holder ended holding a reference", code == 5 && spid, "exit code %lu server %lu", code, spid);
    HANDLE sp = OpenProcess(SYNCHRONIZE, FALSE, spid);
    DWORD w = sp ? WaitForSingleObject(sp, 15000) : WAIT_OBJECT_0;
    check("kill: the server dropped the dead client's reference and ended", w == WAIT_OBJECT_0, "wait %lu", w);
    printf("RESULT comlocal kill %s checks=%d\n", failed ? "FAILED" : "OK", checks);
    return failed;
}

int main(int argc, char **argv)
{
    /* stdout stays as it is: Portals writes it line by line, so other output cannot land inside a line */
    if (argc > 1 && !strcmp(argv[1], "sta")) return sta_test();
    if (argc > 1 && !strcmp(argv[1], "kill")) return kill_test();
    if (argc > 1 && !strcmp(argv[1], "holder")) return holder();
    return main_test();
}
