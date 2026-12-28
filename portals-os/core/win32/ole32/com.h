/*
 * com.h - COM basics shared by ole32/oleaut32/combase (win32/ole32/user) and
 * the DLLs built on them (shell32, comdlg32): GUIDs, HRESULTs, IUnknown, and
 * small helpers to call other built-in DLLs' functions by name.
 */
#ifndef PORTALS_COM_H
#define PORTALS_COM_H
#include "../../src/user/user.h"

#ifndef PORTALS_W32_H                     /* the GUI's w32.h has these too */
typedef int BOOL;
typedef int LONG;
typedef unsigned int UINT, DWORD;
typedef sptr LONG_PTR, LPARAM;
typedef uptr ULONG_PTR, WPARAM;
#define TRUE 1
#define FALSE 0
#endif
typedef int HRESULT;
typedef struct { u32 Data1; u16 Data2, Data3; u8 Data4[8]; } GUID;
typedef GUID IID, CLSID;
#define S_OK 0
#define S_FALSE 1
#define E_NOTIMPL ((HRESULT)0x80004001)
/* Methods that do nothing: name_N takes N arguments (words, "this" too), so that 32-bit callers get their stack back. */
#define COM_STUB_(name, n, args, r) static HRESULT WINAPI __attribute__((unused)) name##_##n args { return r; }
#define COM_STUBS(name, r) COM_STUB_(name, 1, (void *a_), ((void)a_, r)) COM_STUB_(name, 2, (void *a_, uptr b_), ((void)a_, (void)b_, r)) \
    COM_STUB_(name, 3, (void *a_, uptr b_, uptr c_), ((void)a_, (void)b_, (void)c_, r)) \
    COM_STUB_(name, 4, (void *a_, uptr b_, uptr c_, uptr d_), ((void)a_, (void)b_, (void)c_, (void)d_, r)) \
    COM_STUB_(name, 5, (void *a_, uptr b_, uptr c_, uptr d_, uptr e_), ((void)a_, (void)b_, (void)c_, (void)d_, (void)e_, r)) \
    COM_STUB_(name, 6, (void *a_, uptr b_, uptr c_, uptr d_, uptr e_, uptr f_), ((void)a_, (void)b_, (void)c_, (void)d_, (void)e_, (void)f_, r))
#define E_NOINTERFACE ((HRESULT)0x80004002)
#define E_POINTER ((HRESULT)0x80004003)
#define E_ABORT ((HRESULT)0x80004004)
#define E_FAIL ((HRESULT)0x80004005)
#define E_UNEXPECTED ((HRESULT)0x8000FFFF)
#define E_OUTOFMEMORY ((HRESULT)0x8007000E)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define E_ACCESSDENIED ((HRESULT)0x80070005)
#define CLASS_E_NOAGGREGATION ((HRESULT)0x80040110)
#define CLASS_E_CLASSNOTAVAILABLE ((HRESULT)0x80040111)
#define REGDB_E_CLASSNOTREG ((HRESULT)0x80040154)
#define REGDB_E_READREGDB ((HRESULT)0x80040150)
#define CO_E_NOTINITIALIZED ((HRESULT)0x800401F0)
#define CO_E_CLASSSTRING ((HRESULT)0x800401F3)
#define CO_E_DLLNOTFOUND ((HRESULT)0x800401F8)
#define CO_E_ERRORINDLL ((HRESULT)0x800401F9)
#define CO_E_OBJNOTREG ((HRESULT)0x800401FB)
#define RPC_E_CHANGED_MODE ((HRESULT)0x80010106)
#define HRESULT_FROM_WIN32(e) ((HRESULT)((e) ? (0x80070000u | ((e) & 0xFFFF)) : 0))
#define SUCCEEDED(h) ((HRESULT)(h) >= 0)
#define FAILED(h) ((HRESULT)(h) < 0)

typedef struct IUnknown IUnknown;
typedef struct {
    HRESULT (WINAPI *QueryInterface)(IUnknown *, const IID *, void **);
    u32 (WINAPI *AddRef)(IUnknown *);
    u32 (WINAPI *Release)(IUnknown *);
} IUnknownVtbl;
struct IUnknown { const IUnknownVtbl *lpVtbl; };
typedef struct IClassFactory IClassFactory;
typedef struct {
    HRESULT (WINAPI *QueryInterface)(IClassFactory *, const IID *, void **);
    u32 (WINAPI *AddRef)(IClassFactory *);
    u32 (WINAPI *Release)(IClassFactory *);
    HRESULT (WINAPI *CreateInstance)(IClassFactory *, IUnknown *, const IID *, void **);
    HRESULT (WINAPI *LockServer)(IClassFactory *, int);
} IClassFactoryVtbl;
struct IClassFactory { const IClassFactoryVtbl *lpVtbl; };

static inline int guid_eq(const GUID *a, const GUID *b) { return !memcmp(a, b, sizeof(GUID)); }
#define DEFINE_GUID_(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
    static const GUID name = { l, w1, w2, { b1, b2, b3, b4, b5, b6, b7, b8 } }
DEFINE_GUID_(IID_IUnknown_, 0x00000000, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);
DEFINE_GUID_(IID_IClassFactory_, 0x00000001, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);

/* a function of another built-in DLL (most are static in their files) */
static inline void *dll_fn(const char *dll, const char *name) { return find_export(find_dll(dll), name); }
#define DLLFN(var, dll, name, type) static type var; if (!var) var = (type)dll_fn(dll, name)

/* ole32.c: small string helpers (UTF-16) */
int   wlen_(const wchar *s);
void  wcpy_(wchar *d, const wchar *s, int n);
void  w2a_(const wchar *s, char *d, int n);
void  a2w_(const char *s, wchar *d, int n);
int   wicmp_(const wchar *a, const wchar *b);
/* ole32.c */
void *WINAPI CoTaskMemAlloc(size_t n);
void  WINAPI CoTaskMemFree(void *p);
int   WINAPI StringFromGUID2(const GUID *g, wchar *out, int cch);
HRESULT WINAPI CLSIDFromString(const wchar *s, CLSID *out);
/* built-in in-process classes of other parts of Portals (shell32: CLSID_FileOpenDialog...) */
#ifndef SHELL32_CLASSES_IMPL
HRESULT shell32_get_class_object(const CLSID *clsid, const IID *iid, void **out) __attribute__((weak));
#else
HRESULT shell32_get_class_object(const CLSID *clsid, const IID *iid, void **out);
#endif
/* Built-in classes of other folders (win32/mmdevapi, win32/dsound, win32/mf...):
 * BUILTIN_CLASS_PROVIDER(fn) with HRESULT fn(clsid, iid, out) returning
 * CLASS_E_CLASSNOTAVAILABLE for classes it does not have. CoGetClassObject
 * asks every provider (collected by the linker, like USER_DLL) before the
 * registry. */
typedef HRESULT (*builtin_class_fn)(const CLSID *clsid, const IID *iid, void **out);
#define BUILTIN_CLASS_PROVIDER(fn) \
    __attribute__((used, section(".ucls$m"))) static const builtin_class_fn fn##_provider_ = fn
#endif
