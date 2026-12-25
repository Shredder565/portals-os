/* comobj.h - the small base of the COM objects in d2d1.dll and windowscodecs.dll: a reference count and a list of interfaces. */
#pragma once
#include <windows.h>
#include <unknwn.h>
#include <new>
#include <stdlib.h>
#include <string.h>

/* objects start out as zeros; new gives NULL without memory */
#define NEW new (std::nothrow)
#define M(name) STDMETHODCALLTYPE name
template <class I> struct com : I {
    LONG refs = 1;
    virtual ~com() {}
    virtual void *is(REFIID r) = 0;                          /* the pointer for this interface, NULL if it has none; IUnknown is done here */
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override { const LONG n = InterlockedDecrement(&refs); if (!n) delete this; return (ULONG)n; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void **o) override
    {
        if (!o) return E_POINTER;
        void *p = r == __uuidof(IUnknown) ? (void *)static_cast<I *>(this) : is(r);
        *o = p;
        if (!p) return E_NOINTERFACE;
        AddRef();                                             /* p may be a part of this object that has no interface at all */
        return S_OK;
    }
};
template <class T> static inline T *held(T *p) { if (p) p->AddRef(); return p; }
template <class T> static inline void let_go(T *&p) { if (p) { T *q = p; p = NULL; q->Release(); } }
template <class T> static inline void put_in(T *&d, T *s) { if (s) s->AddRef(); T *o = d; d = s; if (o) o->Release(); }
template <class T, class U> static inline HRESULT give(T *made, U **out) { *out = made; return made ? S_OK : E_OUTOFMEMORY; }
