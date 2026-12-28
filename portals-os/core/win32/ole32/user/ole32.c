/*
 * ole32.c - the COM runtime (ole32.dll, also as combase.dll) inside
 * portals.dll:
 *
 *   CoInitialize(Ex) / CoUninitialize / OleInitialize: apartment bookkeeping
 *     per thread (STA or MTA; RPC_E_CHANGED_MODE when a thread asks for the
 *     other one). There is no cross-apartment marshalling yet: an interface
 *     pointer is used directly from any thread (CoMarshalInterThreadInterface-
 *     InStream hands the pointer over as it is), and out-of-process servers
 *     (LocalServer32, DCOM) are not started - see README.md.
 *   CoCreateInstance(Ex) / CoGetClassObject: classes registered in this
 *     process (CoRegisterClassObject), built-in classes (shell32's file
 *     dialogs), then in-process servers from the registry:
 *     HKCR\CLSID\{clsid}\InprocServer32 -> LoadLibrary + DllGetClassObject ->
 *     IClassFactory::CreateInstance. CoFreeUnusedLibraries asks
 *     DllCanUnloadNow and frees them.
 *   CoTaskMemAlloc/Realloc/Free, CoGetMalloc (IMalloc), GUID strings
 *   (StringFromGUID2, StringFromCLSID/IID, CLSIDFromString, IIDFromString,
 *   CLSIDFromProgID, ProgIDFromCLSID), CoCreateGuid (and rpcrt4's UuidCreate),
 *   CreateStreamOnHGlobal (a memory IStream), PropVariantClear, error info
 *   objects, and stubs for security (drag and drop and the OLE clipboard: oledd.c).
 */
#include "com.h"

typedef khandle HKEY;
#define HKCR ((HKEY)(LONG_PTR)(int)0x80000000)
#define COINIT_APARTMENTTHREADED 2
#define COINIT_MULTITHREADED 0
#define CLSCTX_INPROC_SERVER 1
#define CLSCTX_INPROC_HANDLER 2
#define CLSCTX_LOCAL_SERVER 4
#define REGCLS_SINGLEUSE 0
#define REGCLS_MULTIPLEUSE 1

static void com_log(const char *fmt, ...)
{
    char b[300];
    va_list ap; va_start(ap, fmt);
    fmt_vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    sys_debug(b);
}

/* ==== memory ================================================================== */
void *WINAPI CoTaskMemAlloc(size_t n) { return proc_alloc(n ? n : 1); }
void WINAPI CoTaskMemFree(void *p) { if (p) proc_free(p); }
static void *WINAPI CoTaskMemRealloc(void *p, size_t n) { if (!p) return CoTaskMemAlloc(n); if (!n) { proc_free(p); return NULL; } return proc_realloc(p, n); }

/* IMalloc */
typedef struct IMalloc_ { const void *vtbl; } IMalloc_;
static HRESULT WINAPI im_qi(IMalloc_ *m, const IID *iid, void **out)
{
    static const GUID iid_imalloc = { 0x00000002, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &iid_imalloc)) { *out = m; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI im_addref(IMalloc_ *m) { (void)m; return 1; }
static void *WINAPI im_alloc(IMalloc_ *m, size_t n) { (void)m; return CoTaskMemAlloc(n); }
static void *WINAPI im_realloc(IMalloc_ *m, void *p, size_t n) { (void)m; return CoTaskMemRealloc(p, n); }
static void WINAPI im_free(IMalloc_ *m, void *p) { (void)m; CoTaskMemFree(p); }
static size_t WINAPI im_getsize(IMalloc_ *m, void *p) { (void)m; return p ? proc_size(p) : (size_t)-1; }
static int WINAPI im_didalloc(IMalloc_ *m, void *p) { (void)m; return p ? -1 : -1; }
static void WINAPI im_minimize(IMalloc_ *m) { (void)m; }
static const void *const imalloc_vtbl[] = { im_qi, im_addref, im_addref, im_alloc, im_realloc, im_free, im_getsize, im_didalloc, im_minimize };
static IMalloc_ the_malloc = { imalloc_vtbl };
static HRESULT WINAPI CoGetMalloc(u32 ctx, void **out) { (void)ctx; if (!out) return E_POINTER; *out = &the_malloc; return S_OK; }

/* ==== apartments ================================================================= */
#define MAXAPT 128
static struct { u32 tid; int count, model, ole; } apts[MAXAPT];
static ulock_t apt_lock;
static int mta_users;
static int apt_find(u32 tid, int make)
{
    for (int i = 0; i < MAXAPT; i++) if (apts[i].tid == tid && apts[i].count > 0) return i;
    if (!make) return -1;
    for (int i = 0; i < MAXAPT; i++) if (apts[i].count <= 0) { apts[i].tid = tid; apts[i].count = 0; apts[i].ole = 0; return i; }
    return -1;
}
/* remote.c: marshaling, proxies, local servers */
void com_apartment_gone(u32 tid);
HRESULT com_register_local(const CLSID *clsid, IUnknown *obj, u32 flags, u32 cookie);
void com_revoke_local(u32 cookie);
HRESULT com_resume_classes(void);
HRESULT com_local_class(const CLSID *clsid, const IID *iid, void **out);
HRESULT WINAPI com_CoMarshalInterface(void *stm, const IID *iid, IUnknown *unk, u32 ctx, void *pv, u32 flags);
HRESULT WINAPI com_CoUnmarshalInterface(void *stm, const IID *iid, void **out);
HRESULT WINAPI com_CoMarshalInterThread(const IID *iid, IUnknown *unk, void **out);
HRESULT WINAPI com_CoGetInterfaceAndReleaseStream(void *stm, const IID *iid, void **out);
HRESULT WINAPI com_CoWaitForMultipleHandles(u32 flags, u32 ms, u32 n, void *const *h, u32 *index);
int com_apartment_model(u32 tid)
{
    ulock(&apt_lock);
    int i = apt_find(tid, 0), m = i >= 0 ? apts[i].model : 0;
    uunlock(&apt_lock);
    return m;
}
static HRESULT WINAPI CoInitializeEx(void *res, u32 flags)
{
    (void)res;
    int model = (flags & COINIT_APARTMENTTHREADED) ? 1 : 2;        /* 1 STA, 2 MTA */
    ulock(&apt_lock);
    int i = apt_find(current_tid_u(), 1);
    HRESULT r;
    if (i < 0) r = E_OUTOFMEMORY;
    else if (apts[i].count > 0 && apts[i].model != model) r = RPC_E_CHANGED_MODE;
    else {
        r = apts[i].count ? S_FALSE : S_OK;
        if (!apts[i].count) { apts[i].model = model; if (model == 2) mta_users++; }
        apts[i].count++;
    }
    uunlock(&apt_lock);
    return r;
}
static HRESULT WINAPI CoInitialize(void *res) { return CoInitializeEx(res, COINIT_APARTMENTTHREADED); }
static void WINAPI CoFreeUnusedLibraries(void);
static void WINAPI CoUninitialize(void)
{
    ulock(&apt_lock);
    int i = apt_find(current_tid_u(), 0);
    int last = 0, sta = 0;
    if (i >= 0 && --apts[i].count == 0) { if (apts[i].model == 2) mta_users--; else sta = 1; apts[i].tid = 0; last = 1; }
    uunlock(&apt_lock);
    if (sta) com_apartment_gone(current_tid_u());             /* what the apartment exported is disconnected */
    if (last) CoFreeUnusedLibraries();
}
static HRESULT WINAPI OleInitialize(void *res)
{
    HRESULT r = CoInitializeEx(res, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(r)) { ulock(&apt_lock); int i = apt_find(current_tid_u(), 0); if (i >= 0) apts[i].ole++; uunlock(&apt_lock); }
    return r;
}
static void WINAPI OleUninitialize(void)
{
    ulock(&apt_lock); int i = apt_find(current_tid_u(), 0); if (i >= 0 && apts[i].ole) apts[i].ole--; uunlock(&apt_lock);
    CoUninitialize();
}
/* APTTYPE: 0 STA, 1 MTA, 3 main STA; qualifier 0 */
static HRESULT WINAPI CoGetApartmentType(int *type, int *qual)
{
    if (!type || !qual) return E_INVALIDARG;
    ulock(&apt_lock);
    int i = apt_find(current_tid_u(), 0), model = i >= 0 ? apts[i].model : 0, mta = mta_users;
    uunlock(&apt_lock);
    *qual = 0;
    if (model == 1) { *type = 0; return S_OK; }
    if (model == 2) { *type = 1; return S_OK; }
    if (mta) { *type = 1; *qual = 1; return S_OK; }                 /* implicit MTA */
    *type = -1;
    return CO_E_NOTINITIALIZED;
}
static HRESULT WINAPI CoIncrementMTAUsage(void **cookie) { ulock(&apt_lock); mta_users++; uunlock(&apt_lock); if (cookie) *cookie = (void *)1; return S_OK; }
static HRESULT WINAPI CoDecrementMTAUsage(void *cookie) { (void)cookie; ulock(&apt_lock); mta_users--; uunlock(&apt_lock); return S_OK; }
static u32 WINAPI CoGetCurrentProcess(void) { return cur ? cur->pid : 1; }

/* ==== GUID strings ================================================================== */
int WINAPI StringFromGUID2(const GUID *g, wchar *out, int cch)
{
    if (!g || !out || cch < 39) return 0;
    char a[40];
    fmt_snprintf(a, sizeof a, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g->Data1, g->Data2, g->Data3,
                 g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
    for (int i = 0; i < 39; i++) out[i] = (wchar)a[i];
    return 39;
}
static HRESULT WINAPI StringFromCLSID(const GUID *g, wchar **out)
{
    if (!out) return E_INVALIDARG;
    *out = CoTaskMemAlloc(39 * 2);
    if (!*out) return E_OUTOFMEMORY;
    StringFromGUID2(g, *out, 39);
    return S_OK;
}
static int hexv(wchar c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }
static int parse_hex(const wchar *s, int n, u64 *v)
{
    *v = 0;
    for (int i = 0; i < n; i++) { int d = hexv(s[i]); if (d < 0) return 0; *v = *v * 16 + (u64)d; }
    return 1;
}
/* "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" (braces optional when brace = 0) */
static int guid_parse(const wchar *s, GUID *g, int brace)
{
    if (!s) return 0;
    if (brace) { if (s[0] != '{' || wlen_(s) != 38 || s[37] != '}') return 0; s++; }
    else if (s[0] == '{') return guid_parse(s, g, 1);
    else if (wlen_(s) != 36) return 0;
    u64 v;
    if (s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return 0;
    if (!parse_hex(s, 8, &v)) return 0;
    g->Data1 = (u32)v;
    if (!parse_hex(s + 9, 4, &v)) return 0;
    g->Data2 = (u16)v;
    if (!parse_hex(s + 14, 4, &v)) return 0;
    g->Data3 = (u16)v;
    for (int i = 0; i < 2; i++) { if (!parse_hex(s + 19 + i * 2, 2, &v)) return 0; g->Data4[i] = (u8)v; }
    for (int i = 0; i < 6; i++) { if (!parse_hex(s + 24 + i * 2, 2, &v)) return 0; g->Data4[2 + i] = (u8)v; }
    return 1;
}
int wlen_(const wchar *s) { int n = 0; if (s) while (s[n]) n++; return n; }
static HRESULT WINAPI CLSIDFromProgID(const wchar *progid, CLSID *out);
HRESULT WINAPI CLSIDFromString(const wchar *s, CLSID *out)
{
    if (!out) return E_INVALIDARG;
    if (!s || !*s) { memset(out, 0, sizeof *out); return S_OK; }
    if (guid_parse(s, out, 1)) return S_OK;
    if (s[0] != '{' && SUCCEEDED(CLSIDFromProgID(s, out))) return S_OK;
    memset(out, 0, sizeof *out);
    return CO_E_CLASSSTRING;
}
static HRESULT WINAPI IIDFromString(const wchar *s, IID *out)
{
    if (!out) return E_INVALIDARG;
    if (!s) { memset(out, 0, sizeof *out); return S_OK; }
    return guid_parse(s, out, 1) ? S_OK : E_INVALIDARG;
}
static HRESULT WINAPI CLSIDFromStringWrap(const wchar *s, CLSID *out) { return CLSIDFromString(s, out); }

/* random GUIDs (version 4) */
typedef BOOL (WINAPI *genrandom_fn)(void *, u32);
static HRESULT WINAPI CoCreateGuid(GUID *g)
{
    if (!g) return E_INVALIDARG;
    DLLFN(gr, "advapi32.dll", "SystemFunction036", genrandom_fn);
    if (!gr || !gr(g, sizeof *g)) { u64 a = rdtsc_() * 0x9E3779B97F4A7C15ull, b = (a ^ (a >> 31)) * 0xBF58476D1CE4E5B9ull; memcpy(g, &a, 8); memcpy((u8 *)g + 8, &b, 8); }
    g->Data3 = (u16)((g->Data3 & 0x0FFF) | 0x4000);
    g->Data4[0] = (u8)((g->Data4[0] & 0x3F) | 0x80);
    return S_OK;
}

/* ==== the registry ==================================================================== */
typedef LONG (WINAPI *regopen_fn)(HKEY, const wchar *, u32, u32, HKEY *);
typedef LONG (WINAPI *regquery_fn)(HKEY, const wchar *, u32 *, u32 *, u8 *, u32 *);
typedef LONG (WINAPI *regclose_fn)(HKEY);
typedef u32 (WINAPI *expand_fn)(const wchar *, wchar *, u32);
/* the default (name NULL) or named string value of HKCR\sub; expands REG_EXPAND_SZ */
static int reg_string(const wchar *sub, const wchar *name, wchar *out, int cch);
int com_reg_string(const wchar *sub, const wchar *name, wchar *out, int cch) { return reg_string(sub, name, out, cch); }
static int reg_string(const wchar *sub, const wchar *name, wchar *out, int cch)
{
    DLLFN(ro, "advapi32.dll", "RegOpenKeyExW", regopen_fn);
    DLLFN(rq, "advapi32.dll", "RegQueryValueExW", regquery_fn);
    DLLFN(rc, "advapi32.dll", "RegCloseKey", regclose_fn);
    DLLFN(ex, "kernel32.dll", "ExpandEnvironmentStringsW", expand_fn);
    if (!ro || !rq || !rc) return 0;
    HKEY k;
    if (ro(HKCR, sub, 0, 0x20019, &k)) return 0;
    wchar tmp[520];
    u32 type = 0, cb = sizeof tmp - 2;
    LONG e = rq(k, name, NULL, &type, (u8 *)tmp, &cb);
    rc(k);
    if (e || (type != 1 && type != 2)) return 0;
    tmp[cb / 2] = 0;
    if (type == 2 && ex) { if (!ex(tmp, out, (u32)cch)) wcpy_(out, tmp, cch); }
    else wcpy_(out, tmp, cch);
    return 1;
}
void wcpy_(wchar *d, const wchar *s, int n) { int i = 0; if (n <= 0) return; for (; s && s[i] && i < n - 1; i++) d[i] = s[i]; d[i] = 0; }
static void wcat_(wchar *d, const char *s, int n) { int i = wlen_(d); for (; *s && i < n - 1; s++) d[i++] = (wchar)*s; d[i] = 0; }
static void wcatw_(wchar *d, const wchar *s, int n) { int i = wlen_(d); for (; s && *s && i < n - 1; s++) d[i++] = *s; d[i] = 0; }

static HRESULT WINAPI CLSIDFromProgID(const wchar *progid, CLSID *out)
{
    if (!progid || !out) return E_INVALIDARG;
    wchar key[300], val[64];
    key[0] = 0;
    wcatw_(key, progid, 260); wcat_(key, "\\CLSID", 300);
    if (!reg_string(key, NULL, val, 64) || !guid_parse(val, out, 1)) return CO_E_CLASSSTRING;
    return S_OK;
}
static HRESULT WINAPI ProgIDFromCLSID(const CLSID *c, wchar **out)
{
    if (!c || !out) return E_INVALIDARG;
    wchar key[80], g[40], val[260];
    StringFromGUID2(c, g, 40);
    key[0] = 0; wcat_(key, "CLSID\\", 80); wcatw_(key, g, 80); wcat_(key, "\\ProgID", 80);
    if (!reg_string(key, NULL, val, 260)) return REGDB_E_CLASSNOTREG;
    int n = wlen_(val);
    *out = CoTaskMemAlloc((size_t)n * 2 + 2);
    if (!*out) return E_OUTOFMEMORY;
    memcpy(*out, val, (size_t)n * 2 + 2);
    return S_OK;
}

/* ==== class objects ===================================================================== */
#define MAXREG 64
static struct { u32 cookie; CLSID clsid; IUnknown *obj; u32 ctx, flags; int used; } regs[MAXREG];
static u32 next_cookie = 0x100;
static ulock_t reg_lock;
static HRESULT WINAPI CoRegisterClassObject(const CLSID *clsid, IUnknown *obj, u32 ctx, u32 flags, u32 *cookie)
{
    if (!clsid || !obj || !cookie) return E_INVALIDARG;
    ulock(&reg_lock);
    int k = -1;
    for (int i = 0; i < MAXREG && k < 0; i++) if (!regs[i].used) k = i;
    if (k < 0) { uunlock(&reg_lock); return E_OUTOFMEMORY; }
    regs[k].used = 1; regs[k].clsid = *clsid; regs[k].obj = obj; regs[k].ctx = ctx; regs[k].flags = flags; regs[k].cookie = next_cookie++;
    *cookie = regs[k].cookie;
    uunlock(&reg_lock);
    obj->lpVtbl->AddRef(obj);
    wchar g[40]; char a[40];
    StringFromGUID2(clsid, g, 40); w2a_(g, a, 40);
    com_log("[com] class %s registered in this process (cookie %u)\n", a, *cookie);
    if (ctx & CLSCTX_LOCAL_SERVER) {                              /* other processes find it through remote.c */
        HRESULT r = com_register_local(clsid, obj, flags, *cookie);
        if (FAILED(r)) com_log("[com] class %s: cannot be offered to other processes (0x%08x)\n", a, (u32)r);
    }
    return S_OK;
}
static HRESULT WINAPI CoRevokeClassObject(u32 cookie)
{
    IUnknown *o = NULL;
    ulock(&reg_lock);
    for (int i = 0; i < MAXREG; i++) if (regs[i].used && regs[i].cookie == cookie) { o = regs[i].obj; regs[i].used = 0; }
    uunlock(&reg_lock);
    if (!o) return CO_E_OBJNOTREG;
    com_revoke_local(cookie);
    o->lpVtbl->Release(o);
    return S_OK;
}
static HRESULT WINAPI CoResumeClassObjects(void) { return com_resume_classes(); }
static HRESULT WINAPI CoSuspendClassObjects(void) { return S_OK; }
static u32 server_locks;
static u32 WINAPI CoAddRefServerProcess(void) { return __atomic_add_fetch(&server_locks, 1, __ATOMIC_SEQ_CST); }
static u32 WINAPI CoReleaseServerProcess(void) { return server_locks ? __atomic_sub_fetch(&server_locks, 1, __ATOMIC_SEQ_CST) : 0; }

/* in-process server DLLs we loaded */
#define MAXDLL 32
static struct { void *h; wchar path[260]; } dlls_[MAXDLL];
typedef HRESULT (WINAPI *getclassobj_fn)(const CLSID *, const IID *, void **);
typedef HRESULT (WINAPI *canunload_fn)(void);
typedef void *(WINAPI *loadlib_fn)(const wchar *, void *, u32);
typedef void *(WINAPI *getproc_fn)(void *, const char *);
typedef BOOL (WINAPI *freelib_fn)(void *);

static HRESULT inproc_class(const CLSID *clsid, const IID *iid, void **out)
{
    wchar g[40], key[120], path[260], model[40];
    StringFromGUID2(clsid, g, 40);
    key[0] = 0; wcat_(key, "CLSID\\", 120); wcatw_(key, g, 120);
    wchar treat[64];
    {   /* TreatAs */
        wchar tk[140]; tk[0] = 0; wcatw_(tk, key, 140); wcat_(tk, "\\TreatAs", 140);
        GUID t2;
        if (reg_string(tk, NULL, treat, 64) && guid_parse(treat, &t2, 1) && !guid_eq(&t2, clsid)) return inproc_class(&t2, iid, out);
    }
    wcat_(key, "\\InprocServer32", 120);
    if (!reg_string(key, NULL, path, 260)) return REGDB_E_CLASSNOTREG;
    if (!reg_string(key, (const wchar *)L"ThreadingModel", model, 40)) model[0] = 0;
    DLLFN(ll, "kernel32.dll", "LoadLibraryExW", loadlib_fn);
    DLLFN(gp, "kernel32.dll", "GetProcAddress", getproc_fn);
    if (!ll || !gp) return E_FAIL;
    char pa[300];
    w2a_(path, pa, sizeof pa);
    void *h = ll(path, NULL, 0);
    if (!h) { com_log("[com] InprocServer32 %s: not found\n", pa); return CO_E_DLLNOTFOUND; }
    getclassobj_fn gco = (getclassobj_fn)gp(h, "DllGetClassObject");
    if (!gco) { com_log("[com] %s has no DllGetClassObject\n", pa); return CO_E_ERRORINDLL; }
    int known = 0;
    for (int i = 0; i < MAXDLL; i++) if (dlls_[i].h == h) known = 1;
    if (known) { DLLFN(fl, "kernel32.dll", "FreeLibrary", freelib_fn); if (fl) fl(h); }   /* one reference is enough */
    else for (int i = 0; i < MAXDLL; i++) if (!dlls_[i].h) { dlls_[i].h = h; wcpy_(dlls_[i].path, path, 260); break; }
    HRESULT r = gco(clsid, iid, out);
    char ga[40]; w2a_(g, ga, 40);
    char ma[40]; w2a_(model, ma, 40);
    com_log("[com] %s: InprocServer32 %s (ThreadingModel %s), DllGetClassObject 0x%08x\n", ga, pa, ma[0] ? ma : "none", (u32)r);
    return r;
}

/* BUILTIN_CLASS_PROVIDER (com.h): providers of other folders, collected by the linker between these two */
__attribute__((used, section(".ucls$a"))) static const builtin_class_fn ucls_start = NULL;
__attribute__((used, section(".ucls$z"))) static const builtin_class_fn ucls_end = NULL;
static HRESULT builtin_classes(const CLSID *clsid, const IID *iid, void **out)
{
    const builtin_class_fn *a = &ucls_start + 1, *b = &ucls_end;
    __asm__("" : "+r"(a), "+r"(b));
    for (; a < b; a++) if (*a) { HRESULT r = (*a)(clsid, iid, out); if (r != CLASS_E_CLASSNOTAVAILABLE) return r; }
    return CLASS_E_CLASSNOTAVAILABLE;
}

static HRESULT WINAPI CoGetClassObject(const CLSID *clsid, u32 ctx, void *server, const IID *iid, void **out)
{
    (void)server;
    if (!clsid || !iid || !out) return E_INVALIDARG;
    *out = NULL;
    IUnknown *o = NULL;
    ulock(&reg_lock);
    for (int i = 0; i < MAXREG; i++) if (regs[i].used && guid_eq(&regs[i].clsid, clsid) && (regs[i].ctx & ctx)) {
        o = regs[i].obj;
        o->lpVtbl->AddRef(o);
        if ((regs[i].flags & 3) == REGCLS_SINGLEUSE && !(regs[i].ctx & CLSCTX_LOCAL_SERVER)) regs[i].used = 0;
        break;
    }
    uunlock(&reg_lock);
    if (o) { HRESULT r = o->lpVtbl->QueryInterface(o, iid, out); o->lpVtbl->Release(o); return r; }
    if (shell32_get_class_object) { HRESULT r = shell32_get_class_object(clsid, iid, out); if (r != CLASS_E_CLASSNOTAVAILABLE) return r; }
    { HRESULT r = builtin_classes(clsid, iid, out); if (r != CLASS_E_CLASSNOTAVAILABLE) return r; }
    if (ctx & (CLSCTX_INPROC_SERVER | CLSCTX_INPROC_HANDLER)) {
        HRESULT r = inproc_class(clsid, iid, out);
        if (r != REGDB_E_CLASSNOTREG || !(ctx & CLSCTX_LOCAL_SERVER)) return r;
    }
    if (ctx & CLSCTX_LOCAL_SERVER) return com_local_class(clsid, iid, out);      /* HKCR\CLSID\{..}\LocalServer32 (remote.c) */
    return REGDB_E_CLASSNOTREG;
}

static HRESULT WINAPI CoCreateInstance(const CLSID *clsid, IUnknown *outer, u32 ctx, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!clsid || !iid) return E_INVALIDARG;
    IClassFactory *cf = NULL;
    HRESULT r = CoGetClassObject(clsid, ctx, NULL, &IID_IClassFactory_, (void **)&cf);
    if (FAILED(r)) {
        wchar g[40]; char a[40]; StringFromGUID2(clsid, g, 40); w2a_(g, a, 40);
        com_log("[com] CoCreateInstance %s: class not available (0x%08x)\n", a, (u32)r);
        return r;
    }
    r = cf->lpVtbl->CreateInstance(cf, outer, iid, out);
    cf->lpVtbl->Release(cf);
    return r;
}
typedef struct { const IID *pIID; IUnknown *pItf; HRESULT hr; } MULTI_QI;
static HRESULT WINAPI CoCreateInstanceEx(const CLSID *clsid, IUnknown *outer, u32 ctx, void *server, u32 n, MULTI_QI *res)
{
    (void)server;
    if (!n || !res) return E_INVALIDARG;
    IUnknown *u = NULL;
    HRESULT r = CoCreateInstance(clsid, outer, ctx, &IID_IUnknown_, (void **)&u);
    if (FAILED(r)) { for (u32 i = 0; i < n; i++) { res[i].pItf = NULL; res[i].hr = r; } return r; }
    u32 ok = 0;
    for (u32 i = 0; i < n; i++) { res[i].pItf = NULL; res[i].hr = u->lpVtbl->QueryInterface(u, res[i].pIID, (void **)&res[i].pItf); if (SUCCEEDED(res[i].hr)) ok++; }
    u->lpVtbl->Release(u);
    return ok == n ? S_OK : ok ? (HRESULT)0x00080012 /* CO_S_NOTALLINTERFACES */ : E_NOINTERFACE;
}
static HRESULT WINAPI CoCreateInstanceFromApp(const CLSID *clsid, IUnknown *outer, u32 ctx, void *res, u32 n, MULTI_QI *r)
{
    (void)res;
    return CoCreateInstanceEx(clsid, outer, ctx, NULL, n, r);
}

static void WINAPI CoFreeUnusedLibraries(void)
{
    DLLFN(gp, "kernel32.dll", "GetProcAddress", getproc_fn);
    DLLFN(fl, "kernel32.dll", "FreeLibrary", freelib_fn);
    if (!gp || !fl) return;
    for (int i = 0; i < MAXDLL; i++) {
        if (!dlls_[i].h) continue;
        canunload_fn cu = (canunload_fn)gp(dlls_[i].h, "DllCanUnloadNow");
        if (cu && cu() == S_OK) { fl(dlls_[i].h); dlls_[i].h = NULL; }
    }
}
static void WINAPI CoFreeUnusedLibrariesEx(u32 delay, u32 res) { (void)delay; (void)res; CoFreeUnusedLibraries(); }
static void WINAPI CoFreeAllLibraries(void) { CoFreeUnusedLibraries(); }
static void *WINAPI CoLoadLibrary(const wchar *name, BOOL autofree) { (void)autofree; DLLFN(ll, "kernel32.dll", "LoadLibraryExW", loadlib_fn); return ll ? ll(name, NULL, 0) : NULL; }
static void WINAPI CoFreeLibrary(void *h) { DLLFN(fl, "kernel32.dll", "FreeLibrary", freelib_fn); if (fl) fl(h); }

/* ==== no marshalling yet: interfaces pass between threads as they are ============================ */
typedef struct { const void *vtbl; u32 refs; IUnknown *obj; } ptrstream;
static HRESULT WINAPI CoMarshalInterThreadInterfaceInStream(const IID *iid, IUnknown *u, void **out);
static HRESULT WINAPI CoGetInterfaceAndReleaseStream(void *stm, const IID *iid, void **out);
static HRESULT WINAPI OleRun(IUnknown *u)                       /* a local object is always running unless it says otherwise */
{
    static const GUID iid = { 0x00000126, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };                /* IRunnableObject */
    struct ro { HRESULT (WINAPI **v)(void *, void *); } *o = NULL;
    if (!u) return E_INVALIDARG;
    if (FAILED(u->lpVtbl->QueryInterface(u, &iid, (void **)&o)) || !o) return S_OK;
    const HRESULT r = o->v[4](o, NULL);                       /* Run(NULL) */
    ((IUnknown *)o)->lpVtbl->Release((IUnknown *)o);
    return r;
}
static BOOL WINAPI OleIsRunning(IUnknown *u) { (void)u; return TRUE; }
static HRESULT WINAPI OleLockRunning(IUnknown *u, BOOL lock, BOOL last) { (void)lock; (void)last; return u ? S_OK : E_INVALIDARG; }
static HRESULT WINAPI OleSetContainedObject(IUnknown *u, BOOL c) { (void)c; return u ? S_OK : E_INVALIDARG; }
static HRESULT WINAPI CoLockObjectExternal(IUnknown *u, BOOL lock, BOOL last) { (void)u; (void)lock; (void)last; return S_OK; }
static HRESULT WINAPI CoDisconnectObject(IUnknown *u, u32 r) { (void)u; (void)r; return S_OK; }
static BOOL WINAPI CoIsHandlerConnected(IUnknown *u) { (void)u; return TRUE; }
/* remote.c: process-wide access permission, the caller of the running call */
HRESULT com_init_security(void *sd, u32 caps);
HRESULT com_impersonate_client(void);
HRESULT com_revert(void);
HRESULT WINAPI com_query_client_blanket(u32 *authn, u32 *authz, wchar **server, u32 *level, u32 *imp, void **privs, u32 *caps);
static HRESULT WINAPI CoInitializeSecurity(void *a, int b, void *c, void *d, u32 e, u32 f, void *g, u32 h, void *i)
{ (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)i; return com_init_security(a, h); }
static HRESULT WINAPI CoSetProxyBlanket(void *p, u32 a, u32 b, wchar *c, u32 d, u32 e, void *f, u32 g)
{ (void)p; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; return S_OK; }
static HRESULT WINAPI CoImpersonateClient(void) { return com_impersonate_client(); }
static HRESULT WINAPI CoRevertToSelf(void) { return com_revert(); }
static HRESULT WINAPI CoQueryProxyBlanket(void *p, u32 *authn, u32 *authz, wchar **server, u32 *level, u32 *imp, void **auth, u32 *caps)
{
    (void)p;
    if (authn) *authn = 10;                                   /* RPC_C_AUTHN_WINNT: the kernel names the caller */
    if (authz) *authz = 0;
    if (server) *server = NULL;
    if (level) *level = 6;                                    /* PKT_PRIVACY: messages never leave the machine's kernel */
    if (imp) *imp = 3;                                        /* IMPERSONATE */
    if (auth) *auth = NULL;
    if (caps) *caps = 0;
    return S_OK;
}
typedef u32 (WINAPI *waitmulti_fn)(u32, const void *const *, BOOL, u32);
static HRESULT WINAPI CoWaitForMultipleHandles(u32 flags, u32 ms, u32 n, void *const *h, u32 *index) { return com_CoWaitForMultipleHandles(flags, ms, n, h, index); }

/* ==== a memory IStream (CreateStreamOnHGlobal) ===================================================== */
typedef struct { const void *vtbl; u32 refs; u8 *data; u64 size, cap, pos; IUnknown *ptr; } memstream;
static const GUID IID_IStream_ = { 0x0000000C, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
static const GUID IID_ISequentialStream_ = { 0x0c733a30, 0x2a1c, 0x11ce, { 0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d } };
static HRESULT WINAPI ms_qi(memstream *s, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IStream_) || guid_eq(iid, &IID_ISequentialStream_)) { *out = s; s->refs++; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI ms_addref(memstream *s) { return ++s->refs; }
static u32 WINAPI ms_release(memstream *s)
{
    u32 r = --s->refs;
    if (!r) { if (s->ptr) s->ptr->lpVtbl->Release(s->ptr); proc_free(s->data); proc_free(s); }
    return r;
}
static int ms_reserve(memstream *s, u64 n)
{
    if (n <= s->cap) return 1;
    u64 nc = s->cap * 2 > n ? s->cap * 2 : n;
    u8 *d = proc_alloc(nc ? nc : 1);
    if (!d) return 0;
    if (s->data) { memcpy(d, s->data, s->size); proc_free(s->data); }
    memset(d + s->size, 0, nc - s->size);
    s->data = d; s->cap = nc;
    return 1;
}
static HRESULT WINAPI ms_read(memstream *s, void *buf, u32 n, u32 *got)
{
    u64 k = s->pos < s->size ? s->size - s->pos : 0;
    if (k > n) k = n;
    if (k) memcpy(buf, s->data + s->pos, k);
    s->pos += k;
    if (got) *got = (u32)k;
    return k < n ? S_FALSE : S_OK;
}
static HRESULT WINAPI ms_write(memstream *s, const void *buf, u32 n, u32 *done)
{
    if (!ms_reserve(s, s->pos + n)) return E_OUTOFMEMORY;
    memcpy(s->data + s->pos, buf, n);
    s->pos += n;
    if (s->pos > s->size) s->size = s->pos;
    if (done) *done = n;
    return S_OK;
}
static HRESULT WINAPI ms_seek(memstream *s, s64 off, u32 origin, u64 *newpos)
{
    s64 base = origin == 0 ? 0 : origin == 1 ? (s64)s->pos : (s64)s->size;
    if (base + off < 0) return (HRESULT)0x80030019;              /* STG_E_INVALIDFUNCTION */
    s->pos = (u64)(base + off);
    if (newpos) *newpos = s->pos;
    return S_OK;
}
static HRESULT WINAPI ms_setsize(memstream *s, u64 n) { if (!ms_reserve(s, n)) return E_OUTOFMEMORY; s->size = n; return S_OK; }
static HRESULT WINAPI ms_copyto(memstream *s, IUnknown *dst, u64 n, u64 *rd, u64 *wr)
{
    u64 k = s->pos < s->size ? s->size - s->pos : 0;
    if (k > n) k = n;
    typedef HRESULT (WINAPI *wr_fn)(IUnknown *, const void *, u32, u32 *);
    u32 done = 0;
    HRESULT r = ((wr_fn)((void *const *)dst->lpVtbl)[4])(dst, s->data + s->pos, (u32)k, &done);
    s->pos += k;
    if (rd) *rd = k;
    if (wr) *wr = done;
    return r;
}
static HRESULT WINAPI ms_commit(memstream *s, u32 f) { (void)s; (void)f; return S_OK; }
static HRESULT WINAPI ms_revert(memstream *s) { (void)s; return S_OK; }
static HRESULT WINAPI ms_lock(memstream *s, u64 a, u64 b, u32 t) { (void)s; (void)a; (void)b; (void)t; return (HRESULT)0x80030001; }
typedef struct { wchar *pwcsName; u32 type; u64 cbSize; u32 mtime[2], ctime[2], atime[2]; u32 grfMode, grfLocksSupported; GUID clsid; u32 grfStateBits, reserved; } STATSTG_;
static HRESULT WINAPI ms_stat(memstream *s, STATSTG_ *st, u32 flag)
{
    (void)flag;
    if (!st) return E_INVALIDARG;
    memset(st, 0, sizeof *st);
    st->type = 2; st->cbSize = s->size;
    return S_OK;
}
static HRESULT WINAPI ms_clone(memstream *s, void **out);
static const void *const memstream_vtbl[] = { ms_qi, ms_addref, ms_release, ms_read, ms_write, ms_seek, ms_setsize, ms_copyto,
                                              ms_commit, ms_revert, ms_lock, ms_lock, ms_stat, ms_clone };
static memstream *ms_new(void)
{
    memstream *s = proc_alloc(sizeof *s);
    if (!s) return NULL;
    memset(s, 0, sizeof *s);
    s->vtbl = memstream_vtbl; s->refs = 1;
    return s;
}
static HRESULT WINAPI ms_clone(memstream *s, void **out)
{
    memstream *c = ms_new();
    if (!c) return E_OUTOFMEMORY;
    if (s->size && (!ms_reserve(c, s->size))) { ms_release(c); return E_OUTOFMEMORY; }
    if (s->size) memcpy(c->data, s->data, s->size);
    c->size = s->size; c->pos = s->pos;
    *out = c;
    return S_OK;
}
typedef void *(WINAPI *glock_fn)(void *);
typedef size_t (WINAPI *gsize_fn)(void *);
typedef BOOL (WINAPI *gunlock_fn)(void *);
static HRESULT WINAPI CreateStreamOnHGlobal(void *hg, BOOL del, void **out)
{
    (void)del;
    if (!out) return E_INVALIDARG;
    memstream *s = ms_new();
    if (!s) return E_OUTOFMEMORY;
    if (hg) {                                                   /* start with a copy of the memory block */
        DLLFN(gl, "kernel32.dll", "GlobalLock", glock_fn);
        DLLFN(gs, "kernel32.dll", "GlobalSize", gsize_fn);
        DLLFN(gu, "kernel32.dll", "GlobalUnlock", gunlock_fn);
        void *p = gl ? gl(hg) : NULL;
        size_t n = gs ? gs(hg) : 0;
        if (p && n && ms_reserve(s, n)) { memcpy(s->data, p, n); s->size = n; }
        if (p && gu) gu(hg);
    }
    *out = s;
    return S_OK;
}
static HRESULT WINAPI GetHGlobalFromStream(void *stm, void **hg) { (void)stm; if (hg) *hg = NULL; return E_NOTIMPL; }
static void *WINAPI SHCreateMemStream(const u8 *init, u32 n)
{
    memstream *s = ms_new();
    if (s && init && n && ms_reserve(s, n)) { memcpy(s->data, init, n); s->size = n; }
    return s;
}
static HRESULT WINAPI CoMarshalInterThreadInterfaceInStream(const IID *iid, IUnknown *u, void **out) { return com_CoMarshalInterThread(iid, u, out); }
static HRESULT WINAPI CoGetInterfaceAndReleaseStream(void *stm, const IID *iid, void **out) { return com_CoGetInterfaceAndReleaseStream(stm, iid, out); }
static HRESULT WINAPI CoMarshalInterface(void *stm, const IID *iid, IUnknown *u, u32 a, void *b, u32 c) { return com_CoMarshalInterface(stm, iid, u, a, b, c); }
static HRESULT WINAPI CoUnmarshalInterface(void *stm, const IID *iid, void **out) { return com_CoUnmarshalInterface(stm, iid, out); }

/* ==== PROPVARIANT, error info, OLE stubs ======================================================== */
typedef struct { u16 vt, r1, r2, r3; union { void *p; u64 u; wchar *s; IUnknown *unk; } v; PAD64(e1) PAD64(e2) } PROPVARIANT_;
typedef void (WINAPI *sysfree_fn)(wchar *);
static HRESULT WINAPI PropVariantClear(PROPVARIANT_ *v)
{
    if (!v) return E_INVALIDARG;
    switch (v->vt) {
    case 8: { DLLFN(sf, "oleaut32.dll", "SysFreeString", sysfree_fn); if (sf) sf(v->v.s); break; }   /* VT_BSTR */
    case 31: case 30: case 72: CoTaskMemFree(v->v.p); break;      /* VT_LPWSTR, VT_LPSTR, VT_CLSID */
    case 13: case 9: if (v->v.unk) v->v.unk->lpVtbl->Release(v->v.unk); break;
    }
    memset(v, 0, sizeof *v);
    return S_OK;
}
static HRESULT WINAPI PropVariantCopy(PROPVARIANT_ *d, const PROPVARIANT_ *s)
{
    if (!d || !s) return E_INVALIDARG;
    *d = *s;
    if (s->vt == 31 && s->v.s) { int n = wlen_(s->v.s); d->v.s = CoTaskMemAlloc((size_t)n * 2 + 2); if (d->v.s) memcpy(d->v.s, s->v.s, (size_t)n * 2 + 2); }
    else if ((s->vt == 13 || s->vt == 9) && s->v.unk) s->v.unk->lpVtbl->AddRef(s->v.unk);
    else if (s->vt == 8) { typedef wchar *(WINAPI *sa_fn)(const wchar *); DLLFN(sa, "oleaut32.dll", "SysAllocString", sa_fn); if (sa) d->v.s = sa(s->v.s); }
    return S_OK;
}
static IUnknown *thread_errinfo;                                  /* one per process for now */
static HRESULT WINAPI SetErrorInfo(u32 r, IUnknown *e) { (void)r; if (e) e->lpVtbl->AddRef(e); if (thread_errinfo) thread_errinfo->lpVtbl->Release(thread_errinfo); thread_errinfo = e; return S_OK; }
static HRESULT WINAPI GetErrorInfo(u32 r, IUnknown **e) { (void)r; if (!e) return E_INVALIDARG; *e = thread_errinfo; thread_errinfo = NULL; return *e ? S_OK : S_FALSE; }
static HRESULT WINAPI CoRegisterMessageFilter(void *a, void **b) { (void)a; if (b) *b = NULL; return S_OK; }
static HRESULT WINAPI CoGetObjectContext(const IID *iid, void **out) { (void)iid; if (out) *out = NULL; return E_NOINTERFACE; }
static HRESULT WINAPI CoGetCallContext(const IID *iid, void **out) { (void)iid; if (out) *out = NULL; return (HRESULT)0x8001010D; }
static HRESULT WINAPI CoAllowSetForegroundWindow(IUnknown *u, void *r) { (void)u; (void)r; return S_OK; }
static HRESULT WINAPI CoFileTimeNow(u64 *ft) { if (!ft) return E_INVALIDARG; *ft = filetime_now(); return S_OK; }
static HRESULT WINAPI CoGetTreatAsClass(const CLSID *a, CLSID *b) { if (b && a) *b = *a; return S_FALSE; }
static BOOL WINAPI IsEqualGUID(const GUID *a, const GUID *b) { return a && b && guid_eq(a, b); }
static HRESULT WINAPI CreateBindCtx(u32 r, void **out) { (void)r; if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI MkParseDisplayName(void *a, const wchar *b, u32 *c, void **d) { (void)a; (void)b; if (c) *c = 0; if (d) *d = NULL; return E_NOTIMPL; }
static HRESULT WINAPI CoGetObject(const wchar *a, void *b, const IID *c, void **d) { (void)a; (void)b; (void)c; if (d) *d = NULL; return E_NOTIMPL; }
static HRESULT WINAPI StgCreateDocfile(const wchar *a, u32 b, u32 c, void **d) { (void)a; (void)b; (void)c; if (d) *d = NULL; return E_NOTIMPL; }
static HRESULT WINAPI StgOpenStorage(const wchar *a, void *b, u32 c, void *d, u32 e, void **f) { (void)a; (void)b; (void)c; (void)d; (void)e; if (f) *f = NULL; return E_NOTIMPL; }

/* ==== rpcrt4: UUIDs ================================================================================= */
static long WINAPI UuidCreate(GUID *g) { CoCreateGuid(g); return 0; }
static long WINAPI UuidCreateSequential(GUID *g) { CoCreateGuid(g); return 0; }
static long WINAPI UuidCreateNil(GUID *g) { if (g) memset(g, 0, sizeof *g); return 0; }
static long WINAPI UuidToStringW(const GUID *g, wchar **out)
{
    if (!g || !out) return 87;
    wchar b[40];
    StringFromGUID2(g, b, 40);
    *out = CoTaskMemAlloc(37 * 2);
    if (!*out) return 14;
    memcpy(*out, b + 1, 36 * 2);
    for (int i = 0; i < 36; i++) if ((*out)[i] >= 'A' && (*out)[i] <= 'F') (*out)[i] = (wchar)((*out)[i] + 32);
    (*out)[36] = 0;
    return 0;
}
static long WINAPI UuidToStringA(const GUID *g, char **out)
{
    wchar *w;
    long r = UuidToStringW(g, &w);
    if (r) return r;
    *out = CoTaskMemAlloc(37);
    if (*out) w2a_(w, *out, 37);
    CoTaskMemFree(w);
    return *out ? 0 : 14;
}
static long WINAPI UuidFromStringW(const wchar *s, GUID *g) { if (!g) return 87; if (!s) { memset(g, 0, sizeof *g); return 0; } return guid_parse(s, g, 0) ? 0 : 1705; }
static long WINAPI UuidFromStringA(const char *s, GUID *g) { wchar w[64]; if (!s) return UuidFromStringW(NULL, g); a2w_(s, w, 64); return UuidFromStringW(w, g); }
static long WINAPI RpcStringFreeW(wchar **s) { if (s) { CoTaskMemFree(*s); *s = NULL; } return 0; }
static long WINAPI RpcStringFreeA(char **s) { if (s) { CoTaskMemFree(*s); *s = NULL; } return 0; }
static int WINAPI UuidEqual(const GUID *a, const GUID *b, long *st) { if (st) *st = 0; return a && b && guid_eq(a, b); }
static int WINAPI UuidIsNil(const GUID *a, long *st) { static const GUID z; if (st) *st = 0; return !a || guid_eq(a, &z); }

/* ==== conversions used above ========================================================================= */
void w2a_(const wchar *s, char *d, int n) { size_t k = s ? utf16_to_utf8(s, (size_t)wlen_(s), d, (size_t)n - 1) : 0; d[k] = 0; }
void a2w_(const char *s, wchar *d, int n) { size_t k = s ? utf8_to_utf16(s, strlen(s), d, (size_t)n - 1) : 0; d[k] = 0; }

#define E(n) { #n, (void *)n }
static const export_t ole32_exports[] = {
    E(CLSIDFromProgID), { "CLSIDFromProgIDEx", (void *)CLSIDFromProgID }, E(CLSIDFromString), E(CoAddRefServerProcess),
    E(CoAllowSetForegroundWindow), E(CoCreateGuid), E(CoCreateInstance), E(CoCreateInstanceEx), E(CoCreateInstanceFromApp),
    E(CoDecrementMTAUsage), E(CoDisconnectObject), E(CoFileTimeNow), E(CoFreeAllLibraries), E(CoFreeLibrary),
    E(CoFreeUnusedLibraries), E(CoFreeUnusedLibrariesEx), E(CoGetApartmentType), E(CoGetCallContext), E(CoGetClassObject),
    E(CoGetCurrentProcess), E(CoGetInterfaceAndReleaseStream), E(CoGetMalloc), E(CoGetObject), E(CoGetObjectContext),
    E(CoGetTreatAsClass), E(CoImpersonateClient), E(CoQueryProxyBlanket), { "CoQueryClientBlanket", (void *)com_query_client_blanket }, E(CoIncrementMTAUsage), E(CoInitialize), E(CoInitializeEx),
    E(CoInitializeSecurity), E(CoIsHandlerConnected), E(CoLoadLibrary), E(CoLockObjectExternal), E(CoMarshalInterThreadInterfaceInStream),
    E(CoMarshalInterface), E(CoRegisterClassObject), E(CoRegisterMessageFilter), E(CoReleaseServerProcess),
    E(CoResumeClassObjects), E(CoRevertToSelf), E(CoRevokeClassObject), E(CoSetProxyBlanket), E(CoSuspendClassObjects),
    E(CoTaskMemAlloc), E(CoTaskMemFree), E(CoTaskMemRealloc), E(CoUninitialize), E(CoUnmarshalInterface),
    E(CoWaitForMultipleHandles), E(CreateBindCtx), E(CreateStreamOnHGlobal), E(GetErrorInfo),
    E(GetHGlobalFromStream), E(IIDFromString), E(IsEqualGUID), E(MkParseDisplayName), 
    E(OleInitialize), E(OleRun), E(OleIsRunning), E(OleLockRunning), E(OleSetContainedObject), E(OleUninitialize),
    E(ProgIDFromCLSID), E(PropVariantClear), E(PropVariantCopy), 
    E(SetErrorInfo), E(StgCreateDocfile), E(StgOpenStorage), E(StringFromCLSID), E(StringFromGUID2),
    { "StringFromIID", (void *)StringFromCLSID }, { "CLSIDFromStringWrap", (void *)CLSIDFromStringWrap },
    { NULL, NULL }
};
USER_DLL(ole32, "ole32.dll", ole32_exports);
USER_DLL(combase, "combase.dll", ole32_exports);
static const export_t rpcrt4_exports[] = {
    E(RpcStringFreeA), E(RpcStringFreeW), E(UuidCreate), E(UuidCreateNil), E(UuidCreateSequential), E(UuidEqual),
    E(UuidFromStringA), E(UuidFromStringW), E(UuidIsNil), E(UuidToStringA), E(UuidToStringW),
    { NULL, NULL }
};
USER_DLL(rpcrt4, "rpcrt4.dll", rpcrt4_exports);
static const export_t shlwapi_ole_exports[] = { E(SHCreateMemStream), { NULL, NULL } };
USER_DLL(shlwapi_ole, "shlwapi.dll", shlwapi_ole_exports);
