/*
 * taskbarlist.c - CLSID_TaskbarList (ITaskbarList .. ITaskbarList4): progress bars, overlay icons and
 * thumbnail buttons on taskbar buttons. Portals' taskbar shows none of them yet; the calls succeed and do
 * nothing, as they do on Windows for a window that has no button.
 */
#include "../../../src/user/user.h"
#include "../../ole32/com.h"

DEFINE_GUID_(CLSID_TaskbarList_, 0x56FDF344, 0xFD6D, 0x11D0, 0x95, 0x8A, 0x00, 0x60, 0x97, 0xC9, 0xA0, 0x90);
static const GUID iids[] = {
    { 0x00000000, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } }, { 0x56FDF342, 0xFD6D, 0x11D0, { 0x95, 0x8A, 0x00, 0x60, 0x97, 0xC9, 0xA0, 0x90 } },
    { 0x602D4995, 0xB13A, 0x429B, { 0xA6, 0x6E, 0x19, 0x35, 0xE4, 0x4F, 0x43, 0x17 } }, { 0xEA1AFB91, 0x9E28, 0x4B86, { 0x90, 0xE9, 0x9E, 0x9F, 0x8A, 0x5E, 0xEF, 0xAF } },
    { 0xC43DC798, 0x95D1, 0x4BEA, { 0x90, 0x30, 0xBB, 0x99, 0xE2, 0x98, 0x3A, 0x1A } } };
static HRESULT WINAPI tl_qi(void *t, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    for (int i = 0; i < 5; i++) if (guid_eq(iid, &iids[i])) { *out = t; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI tl_ref(void *t) { (void)t; return 2; }       /* one object for everybody, never freed */
COM_STUBS(tl_ok, S_OK)
static void *const tl_vtbl[21] = { tl_qi, tl_ref, tl_ref, tl_ok_1, tl_ok_2, tl_ok_2, tl_ok_2, tl_ok_2, tl_ok_3, tl_ok_6, tl_ok_3, tl_ok_3, tl_ok_2, tl_ok_3, tl_ok_4, tl_ok_4, tl_ok_4, tl_ok_3, tl_ok_4, tl_ok_3, tl_ok_3 };
static struct { void *const *vtbl; } taskbar_list = { tl_vtbl };

static HRESULT WINAPI cf_qi(IClassFactory *f, const IID *iid, void **out)
{
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IClassFactory_)) { *out = f; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI cf_ref(IClassFactory *f) { (void)f; return 2; }
static HRESULT WINAPI cf_create(IClassFactory *f, IUnknown *outer, const IID *iid, void **out) { (void)f; if (outer) return (HRESULT)0x80040110; return tl_qi(&taskbar_list, iid, out); }
static HRESULT WINAPI cf_lock(IClassFactory *f, int l) { (void)f; (void)l; return S_OK; }
static const IClassFactoryVtbl cf_vtbl = { cf_qi, cf_ref, cf_ref, cf_create, cf_lock };
static IClassFactory factory = { &cf_vtbl };
static HRESULT taskbarlist_class(const CLSID *clsid, const IID *iid, void **out)
{
    if (!guid_eq(clsid, &CLSID_TaskbarList_)) return CLASS_E_CLASSNOTAVAILABLE;
    return cf_qi(&factory, iid, out);
}
BUILTIN_CLASS_PROVIDER(taskbarlist_class);
