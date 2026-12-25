/*
 * winrtcls.c - the few Windows Runtime classes that toolkits ask for through RoGetActivationFactory:
 *   Windows.Graphics.Display.DisplayInformation   a monitor's DPI, orientation and colour (IDisplayInformationStaticsInterop
 *                                                 GetForMonitor / GetForWindow, GetAdvancedColorInfo: standard range, sRGB)
 *   Windows.UI.ViewManagement.UISettings          the user's colours and animation settings
 * There is one object of each kind and it never goes away, so the reference counts are only for show. Events (add_...) are
 * accepted and never fire. Every other class: REGDB_E_CLASSNOTREG.
 */
#include "../../gui/user/u.h"
#include "../com.h"
typedef struct face { const void *const *vt; const struct obj *o; } face;
typedef struct obj { const wchar *name; struct { const GUID *iid; const face *f; } f[5]; } obj;
static const GUID IID_IInspectable_ = { 0xAF86E2E0, 0xB12D, 0x4C6A, { 0x9C, 0x5A, 0xD7, 0xAA, 0x65, 0x10, 0x1E, 0x90 } },
    IID_IAgile = { 0x94EA2B94, 0xE9CC, 0x49E0, { 0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90 } }, IID_IActFactory = { 0x35, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } },
    IID_DispInterop = { 0x7449121C, 0x382B, 0x4705, { 0x8D, 0xA7, 0xA7, 0x95, 0xBA, 0x48, 0x20, 0x13 } }, IID_Disp = { 0xBED112AE, 0xADC3, 0x4DC9, { 0xAE, 0x65, 0x85, 0x1F, 0x4D, 0x7D, 0x47, 0x99 } },
    IID_Disp5 = { 0x3A5442DC, 0x2CDE, 0x4A8D, { 0x80, 0xD1, 0x21, 0xDC, 0x5A, 0xDC, 0xC1, 0xAA } }, IID_Color = { 0x8797DCFB, 0xB229, 0x4081, { 0xAE, 0x9A, 0x2C, 0xC8, 0x5E, 0x34, 0xAD, 0x6A } },
    IID_UiSet = { 0x85361600, 0x1C63, 0x4627, { 0xBC, 0xB1, 0x3A, 0x89, 0xE0, 0xBC, 0x9C, 0x55 } }, IID_UiSet3 = { 0x03021BE4, 0x5254, 0x4781, { 0x81, 0x94, 0x51, 0x68, 0xF7, 0xD0, 0x6D, 0x7B } };
static int same(const GUID *a, const GUID *b) { return !memcmp(a, b, 16); }

static HRESULT WINAPI QI(face *t, const GUID *iid, void **o)
{
    if (!o) return E_POINTER;
    *o = NULL;
    if (!iid) return E_INVALIDARG;
    for (int i = 0; i < 5 && t->o->f[i].iid; i++) if (same(iid, t->o->f[i].iid)) { *o = (void *)t->o->f[i].f; return S_OK; }
    if (same(iid, &IID_IUnknown_) || same(iid, &IID_IInspectable_) || same(iid, &IID_IAgile)) { *o = (void *)t->o->f[0].f; return S_OK; }
    return E_NOINTERFACE;
}
static u32 WINAPI AddRef(face *t) { (void)t; return 2; }
static u32 WINAPI Release(face *t) { (void)t; return 1; }
static HRESULT WINAPI GetIids(face *t, u32 *n, GUID **l)
{
    if (!n || !l) return E_POINTER;
    u32 k = 0;
    while (k < 5 && t->o->f[k].iid) k++;
    void *(WINAPI *al)(size_t) = find_export(find_dll("ole32.dll"), "CoTaskMemAlloc");
    if (!(*l = al(k * 16))) return E_OUTOFMEMORY;
    for (u32 i = 0; i < k; i++) (*l)[i] = *t->o->f[i].iid;
    *n = k;
    return S_OK;
}
static HRESULT WINAPI GetRuntimeClassName(face *t, void **o) { HRESULT (WINAPI *f)(const wchar *, u32, void **) = find_export(find_dll("combase.dll"), "WindowsCreateString"); return f(t->o->name, (u32)wcslen(t->o->name), o); }
static HRESULT WINAPI GetTrustLevel(face *t, int *o) { (void)t; if (!o) return E_POINTER; *o = 0; return S_OK; }
#define INSP (void *)QI, (void *)AddRef, (void *)Release, (void *)GetIids, (void *)GetRuntimeClassName, (void *)GetTrustLevel
static HRESULT WINAPI add_ev(face *t, void *h, u64 *tok) { (void)t; (void)h; if (!tok) return E_POINTER; *tok = 1; return S_OK; }
static HRESULT WINAPI rem_ev(face *t, u64 tok) { (void)t; (void)tok; return S_OK; }
static HRESULT WINAPI no_async(face *t, void **o) { (void)t; if (o) *o = NULL; return E_NOTIMPL; }

/* ==== DisplayInformation ======================================================== */
static HRESULT WINAPI orient(face *t, int *o) { (void)t; if (!o) return E_POINTER; *o = 1; return S_OK; }           /* Landscape */
static HRESULT WINAPI scale100(face *t, int *o) { (void)t; if (!o) return E_POINTER; *o = 100; return S_OK; }
static HRESULT WINAPI dpi96(face *t, float *o) { (void)t; if (!o) return E_POINTER; *o = 96; return S_OK; }
static HRESULT WINAPI b_no(face *t, u8 *o) { (void)t; if (!o) return E_POINTER; *o = 0; return S_OK; }
extern const face color_f;
static HRESULT WINAPI GetAdvancedColorInfo(face *t, void **o) { (void)t; if (!o) return E_POINTER; *o = (void *)&color_f; return S_OK; }
static const void *const disp_vt[] = { INSP, (void *)orient, (void *)orient, (void *)add_ev, (void *)rem_ev, (void *)scale100, (void *)dpi96, (void *)dpi96, (void *)dpi96, (void *)add_ev, (void *)rem_ev, (void *)b_no, (void *)add_ev, (void *)rem_ev, (void *)no_async, (void *)add_ev, (void *)rem_ev };
static const void *const disp5_vt[] = { INSP, (void *)GetAdvancedColorInfo, (void *)add_ev, (void *)rem_ev };
extern const obj disp_o, color_o, dispfac_o, uifac_o, ui_o;
static const face disp_f = { disp_vt, &disp_o }, disp5_f = { disp5_vt, &disp_o };
const obj disp_o = { (const wchar *)L"Windows.Graphics.Display.DisplayInformation", { { &IID_Disp, &disp_f }, { &IID_Disp5, &disp5_f } } };
static HRESULT WINAPI For(face *t, HANDLE h, const GUID *iid, void **o) { (void)t; if (!h) { if (o) *o = NULL; return E_INVALIDARG; } return QI((face *)&disp_f, iid, o); }       /* GetForWindow, GetForMonitor: there is one display */
static const void *const dispfac_vt[] = { INSP, (void *)For, (void *)For };
static HRESULT WINAPI cannot(face *t, void **o) { (void)t; if (o) *o = NULL; return E_NOTIMPL; }
static const void *const dispact_vt[] = { INSP, (void *)cannot };
static const face dispact_f = { dispact_vt, &dispfac_o }, dispfac_f = { dispfac_vt, &dispfac_o };
const obj dispfac_o = { (const wchar *)L"Windows.Graphics.Display.DisplayInformation", { { &IID_IActFactory, &dispact_f }, { &IID_DispInterop, &dispfac_f } } };

/* IAdvancedColorInfo: an sRGB display with standard dynamic range */
typedef struct { float x, y; } fpoint;
static HRESULT pt(fpoint *o, float x, float y) { if (!o) return E_POINTER; o->x = x; o->y = y; return S_OK; }
static HRESULT WINAPI ck(face *t, int *o) { (void)t; if (!o) return E_POINTER; *o = 0; return S_OK; }                /* StandardDynamicRange */
static HRESULT WINAPI cr(face *t, fpoint *o) { (void)t; return pt(o, 0.64f, 0.33f); }
static HRESULT WINAPI cg(face *t, fpoint *o) { (void)t; return pt(o, 0.30f, 0.60f); }
static HRESULT WINAPI cb(face *t, fpoint *o) { (void)t; return pt(o, 0.15f, 0.06f); }
static HRESULT WINAPI cw(face *t, fpoint *o) { (void)t; return pt(o, 0.3127f, 0.3290f); }
static HRESULT WINAPI lmax(face *t, float *o) { (void)t; if (!o) return E_POINTER; *o = 270; return S_OK; }
static HRESULT WINAPI lmin(face *t, float *o) { (void)t; if (!o) return E_POINTER; *o = 0.5f; return S_OK; }
static HRESULT WINAPI lsdr(face *t, float *o) { (void)t; if (!o) return E_POINTER; *o = 80; return S_OK; }
static HRESULT WINAPI hdrfmt(face *t, int f, u8 *o) { (void)t; (void)f; if (!o) return E_POINTER; *o = 0; return S_OK; }
static HRESULT WINAPI kind_ok(face *t, int k, u8 *o) { (void)t; if (!o) return E_POINTER; *o = k == 0; return S_OK; }
static const void *const color_vt[] = { INSP, (void *)ck, (void *)cr, (void *)cg, (void *)cb, (void *)cw, (void *)lmax, (void *)lmin, (void *)lmax, (void *)lsdr, (void *)hdrfmt, (void *)kind_ok };
const face color_f = { color_vt, &color_o };
const obj color_o = { (const wchar *)L"Windows.Graphics.Display.AdvancedColorInfo", { { &IID_Color, &color_f } } };

/* ==== UISettings ================================================================= */
typedef struct { u8 a, r, g, b; } uicolor;
static uicolor rgb(u32 c) { const uicolor o = { 255, (u8)(c >> 16), (u8)(c >> 8), (u8)c }; return o; }
static u32 mix(u32 a, u32 b, int k) { u32 r = 0; for (int s = 0; s < 24; s += 8) r |= (((a >> s & 255) * (u32)(100 - k) + (b >> s & 255) * (u32)k) / 100) << s; return r; }
static u32 theme(void) { DWORD (WINAPI *f)(void) = find_export(find_dll("user32.dll"), "PortalsGetTheme"); return f ? f() : TH_ACCENT; }
static HRESULT WINAPI GetColorValue(face *t, int w, uicolor *o)
{
    (void)t;
    if (!o) return E_POINTER;
    const u32 th = theme(), ac = th & 0xFFFFFF;
    const int dark = th >> 24 & 1;
    switch (w) {
    case 0: *o = rgb(dark ? 0 : 0xFFFFFF); return S_OK;
    case 1: *o = rgb(dark ? 0xFFFFFF : 0); return S_OK;
    case 2: case 3: case 4: *o = rgb(mix(ac, 0, (5 - w) * 20)); return S_OK;
    case 5: *o = rgb(ac); return S_OK;
    case 6: case 7: case 8: *o = rgb(mix(ac, 0xFFFFFF, (w - 5) * 20)); return S_OK;
    }
    return E_INVALIDARG;
}
static HRESULT i4(int *o, int v) { if (!o) return E_POINTER; *o = v; return S_OK; }
static HRESULT WINAPI hand(face *t, int *o) { (void)t; return i4(o, 1); }                                             /* RightHanded */
typedef struct { float w, h; } fsize;
static HRESULT sz(fsize *o, int a, int b) { if (!o) return E_POINTER; o->w = (float)GetSystemMetrics(a); o->h = (float)GetSystemMetrics(b); return S_OK; }
static HRESULT WINAPI sz_cur(face *t, fsize *o) { (void)t; return sz(o, 13, 14); }
static HRESULT WINAPI sz_sb(face *t, fsize *o) { (void)t; return sz(o, 2, 3); }
static HRESULT WINAPI msgdur(face *t, u32 *o) { (void)t; return i4((int *)o, 5); }
static HRESULT WINAPI blink(face *t, u32 *o) { (void)t; return i4((int *)o, 530); }
static HRESULT WINAPI one(face *t, u32 *o) { (void)t; return i4((int *)o, 1); }
static HRESULT WINAPI dbl(face *t, u32 *o) { (void)t; return i4((int *)o, 500); }
static HRESULT WINAPI hover(face *t, u32 *o) { (void)t; return i4((int *)o, 400); }
static HRESULT WINAPI elem(face *t, int e, uicolor *o)     /* UIElementType: ActiveCaption.. WindowText */
{
    static const u8 idx[13] = { 2, 1, 15, 18, 9, 17, 13, 14, 26, 3, 19, 5, 8 };
    (void)t;
    if (!o) return E_POINTER;
    if (e < 0 || e > 12) return GetColorValue(t, e == 1000 ? 5 : 1, o);
    DWORD (WINAPI *f)(int) = find_export(find_dll("user32.dll"), "GetSysColor");
    *o = rgb(cref2px(f(idx[e])));
    return S_OK;
}
static const void *const ui_vt[] = { INSP, (void *)hand, (void *)sz_cur, (void *)sz_sb, (void *)sz_sb, (void *)sz_sb, (void *)msgdur, (void *)b_no, (void *)b_no, (void *)blink, (void *)one, (void *)dbl, (void *)hover, (void *)elem };
static const void *const ui3_vt[] = { INSP, (void *)GetColorValue, (void *)add_ev, (void *)rem_ev };
static const face ui_f = { ui_vt, &ui_o }, ui3_f = { ui3_vt, &ui_o };
const obj ui_o = { (const wchar *)L"Windows.UI.ViewManagement.UISettings", { { &IID_UiSet, &ui_f }, { &IID_UiSet3, &ui3_f } } };
static HRESULT WINAPI ui_new(face *t, void **o) { (void)t; if (!o) return E_POINTER; *o = (void *)&ui_f; return S_OK; }
static const void *const uifac_vt[] = { INSP, (void *)ui_new };
static const face uifac_f = { uifac_vt, &uifac_o };
const obj uifac_o = { (const wchar *)L"Windows.UI.ViewManagement.UISettings", { { &IID_IActFactory, &uifac_f } } };

static const face *class_of(void *hs)
{
    const wchar *(WINAPI *raw)(void *, u32 *) = find_export(find_dll("combase.dll"), "WindowsGetStringRawBuffer");
    const wchar *n = raw(hs, NULL);
    return !wicmp(n, dispfac_o.name) ? &dispact_f : !wicmp(n, uifac_o.name) ? &uifac_f : NULL;
}
static HRESULT WINAPI RoGetActivationFactory(void *cls, const GUID *iid, void **o)
{
    if (!o) return E_POINTER;
    *o = NULL;
    const face *f = class_of(cls);
    return f ? QI((face *)f, iid, o) : REGDB_E_CLASSNOTREG;
}
static HRESULT WINAPI RoActivateInstance(void *cls, void **o) { if (!o) return E_POINTER; *o = NULL; const face *f = class_of(cls); return f ? ((HRESULT (WINAPI *)(const face *, void **))f->vt[6])(f, o) : REGDB_E_CLASSNOTREG; }
static const export_t rtc[] = { { "RoGetActivationFactory", (void *)RoGetActivationFactory }, { "RoActivateInstance", (void *)RoActivateInstance }, { NULL, NULL } };
USER_DLL(winrt_classes, "combase.dll", rtc);
