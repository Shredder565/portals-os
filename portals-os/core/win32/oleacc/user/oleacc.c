/*
 * oleacc.c - oleacc.dll (Active Accessibility) and uiautomationcore.dll. There is no screen reader or other client yet, so
 * nobody asks: UiaClientsAreListening is FALSE, events go nowhere, objects for windows are not made (E_NOTIMPL), and a
 * provider's answer to WM_GETOBJECT is 0 ("none"), after which programs simply have no accessible object.
 */
#include "../../gui/user/u.h"
#define E_NOTIMPL_ ((int)0x80004001)
static int WINAPI notimpl(void) { return E_NOTIMPL_; }
static int WINAPI ok(void) { return 0; }
static LRESULT WINAPI zero(void) { return 0; }
static int WINAPI CreateStdAccessibleObject(HWND h, LONG id, const void *iid, void **o) { (void)h; (void)id; (void)iid; if (o) *o = NULL; return E_NOTIMPL_; }
static int WINAPI AccessibleObjectFromWindow(HWND h, DWORD id, const void *iid, void **o) { return CreateStdAccessibleObject(h, (LONG)id, iid, o); }
static int WINAPI UiaHostProviderFromHwnd(HWND h, void **o) { (void)h; if (o) *o = NULL; return E_NOTIMPL_; }
static UINT WINAPI GetRoleTextW(DWORD r, wchar *b, UINT n) { (void)r; if (b && n) b[0] = 0; return 0; }
#define E(n) { #n, (void *)n }
#define S(n, f) { n, (void *)f }
static const export_t acc[] = { E(CreateStdAccessibleObject), E(AccessibleObjectFromWindow), S("AccessibleObjectFromPoint", notimpl), S("AccessibleObjectFromEvent", notimpl), S("AccessibleChildren", notimpl), S("LresultFromObject", zero), S("ObjectFromLresult", notimpl),
    S("WindowFromAccessibleObject", notimpl), S("CreateStdAccessibleProxyW", notimpl), E(GetRoleTextW), S("GetStateTextW", GetRoleTextW), { NULL, NULL } };
USER_DLL(oleacc, "oleacc.dll", acc);
static const export_t uia[] = { S("UiaClientsAreListening", zero), E(UiaHostProviderFromHwnd), S("UiaReturnRawElementProvider", zero), S("UiaRaiseAutomationEvent", ok), S("UiaRaiseAutomationPropertyChangedEvent", ok), S("UiaRaiseStructureChangedEvent", ok),
    S("UiaRaiseNotificationEvent", ok), S("UiaRaiseActiveTextPositionChangedEvent", ok), S("UiaRaiseTextEditTextChangedEvent", ok), S("UiaRaiseAsyncContentLoadedEvent", ok), S("UiaDisconnectProvider", ok), S("UiaDisconnectAllProviders", ok),
    S("UiaGetReservedNotSupportedValue", notimpl), S("UiaGetReservedMixedAttributeValue", notimpl), { NULL, NULL } };
USER_DLL(uiacore, "uiautomationcore.dll", uia);
