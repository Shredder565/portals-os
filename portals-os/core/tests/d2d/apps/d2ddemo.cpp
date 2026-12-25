/*
 * d2ddemo.cpp - a window drawn by Direct2D, for a screenshot whose pixels tests/d2d/d2d-test.py checks.
 *   d2ddemo hwnd|dxgi|dc|png [FRAMES [HOLD_SECONDS]]
 * hwnd: ID2D1HwndRenderTarget; dxgi: a device context on a flip-model swap chain; dc: ID2D1DCRenderTarget in WM_PAINT;
 * png: no window, the picture goes to d2ddemo.png (through WIC). Prints "D2DTEST demo-NAME ..." lines.
 */
#define WIDL_EXPLICIT_AGGREGATE_RETURNS
#include <initguid.h>
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

enum { W = 640, H = 480 };
static ID2D1Factory1 *d2d; static IDWriteFactory *dw; static const char *mode; static bool quit;
template <class T> static void rel(T *&p) { if (p) p->Release(); p = NULL; }
static D2D1_RECT_F RF(float l, float t, float r, float b) { const D2D1_RECT_F q = { l, t, r, b }; return q; }
static D2D1_POINT_2F PF(float x, float y) { const D2D1_POINT_2F q = { x, y }; return q; }
static D2D1_COLOR_F CF(UINT32 c, float a = 1) { const D2D1_COLOR_F q = { (float)(c >> 16 & 255) / 255, (float)(c >> 8 & 255) / 255, (float)(c & 255) / 255, a }; return q; }
static D2D1_MATRIX_3X2_F MF(float a, float b, float c, float d, float e, float f) { D2D1_MATRIX_3X2_F m; m._11 = a; m._12 = b; m._21 = c; m._22 = d; m._31 = e; m._32 = f; return m; }

struct scene {
    ID2D1SolidColorBrush *ink = NULL, *red = NULL, *blue = NULL, *glass = NULL, *white = NULL; ID2D1LinearGradientBrush *sky = NULL; ID2D1RadialGradientBrush *sun = NULL; ID2D1BitmapBrush *tiles = NULL; ID2D1StrokeStyle *dash = NULL; ID2D1PathGeometry *star = NULL; ID2D1Layer *layer = NULL; ID2D1EllipseGeometry *lens = NULL;
    IDWriteTextFormat *big = NULL, *small_ = NULL; IDWriteTextLayout *para = NULL;
    bool make(ID2D1RenderTarget *t)
    {
        t->CreateSolidColorBrush(CF(0x202020), &ink); t->CreateSolidColorBrush(CF(0xD03020), &red); t->CreateSolidColorBrush(CF(0x2060C0), &blue); t->CreateSolidColorBrush(CF(0x00A050, 0.5f), &glass); t->CreateSolidColorBrush(CF(0xFFFFFF), &white);
        const D2D1_GRADIENT_STOP a[2] = { { 0, CF(0x3A6EA5) }, { 1, CF(0xD0E4F5) } }, b[3] = { { 0, CF(0xFFFFC0) }, { 0.6f, CF(0xFFC020) }, { 1, CF(0xFFC020, 0) } }; ID2D1GradientStopCollection *s = NULL;
        const D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES lp = { { 0, 0 }, { 0, 120 } }; const D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES rp = { { 560, 60 }, { -8, -8 }, 44, 44 };
        t->CreateGradientStopCollection(a, 2, &s); t->CreateLinearGradientBrush(lp, s, &sky); rel(s); t->CreateGradientStopCollection(b, 3, &s); t->CreateRadialGradientBrush(rp, s, &sun); rel(s);
        static UINT32 px[16 * 16]; for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) px[y * 16 + x] = (x < 8) == (y < 8) ? 0xFF8060A0u : 0xFFE0D0F0u;
        const D2D1_SIZE_U sz = { 16, 16 }; const D2D1_BITMAP_PROPERTIES bp = { { DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED }, 96, 96 }; ID2D1Bitmap *bm = NULL; t->CreateBitmap(sz, px, 64, &bp, &bm); const D2D1_BITMAP_BRUSH_PROPERTIES bb = { D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR }; if (bm) t->CreateBitmapBrush(bm, bb, &tiles); rel(bm);
        D2D1_STROKE_STYLE_PROPERTIES sp; memset(&sp, 0, sizeof sp); sp.dashCap = sp.startCap = sp.endCap = D2D1_CAP_STYLE_ROUND; sp.miterLimit = 10; sp.dashStyle = D2D1_DASH_STYLE_DASH_DOT; d2d->CreateStrokeStyle(sp, NULL, 0, &dash);
        d2d->CreatePathGeometry(&star); ID2D1GeometrySink *g = NULL; star->Open(&g); g->SetFillMode(D2D1_FILL_MODE_WINDING); for (int i = 0; i < 5; i++) { const double w = i * 4 * 3.14159265 / 5; const D2D1_POINT_2F p = PF((float)(60 * sin(w)), (float)(-60 * cos(w))); if (i) g->AddLine(p); else g->BeginFigure(p, D2D1_FIGURE_BEGIN_FILLED); } g->EndFigure(D2D1_FIGURE_END_CLOSED); g->Close(); rel(g);
        t->CreateLayer(NULL, &layer); const D2D1_ELLIPSE e = { { 540, 200 }, 70, 40 }; d2d->CreateEllipseGeometry(e, &lens);
        dw->CreateTextFormat(L"Segoe UI", NULL, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 40, L"en-us", &big); dw->CreateTextFormat(L"Segoe UI", NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 16, L"en-us", &small_);
        if (!big || !small_) return false;
        big->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER); big->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        static const WCHAR tx[] = L"DirectWrite breaks this paragraph into lines, with bold, underlined, coloured and larger words in it. Hebrew: \x05e9\x05dc\x05d5\x05dd, Arabic: \x0633\x0644\x0627\x0645, Japanese: \x65e5\x672c\x8a9e.";
        dw->CreateTextLayout(tx, (UINT32)lstrlenW(tx), small_, 300, 130, &para);
        auto mark = [&](const WCHAR *w) { DWRITE_TEXT_RANGE r = { 0, 0 }; const WCHAR *q = wcsstr(tx, w); if (q) { r.startPosition = (UINT32)(q - tx); r.length = (UINT32)lstrlenW(w); } return r; };
        if (para) { para->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, mark(L"bold")); para->SetUnderline(TRUE, mark(L"underlined")); para->SetDrawingEffect(red, mark(L"coloured")); para->SetFontSize(24, mark(L"larger")); }
        return ink && red && blue && glass && sky && sun && tiles && para;
    }
    void draw(ID2D1RenderTarget *t, int f)
    {
        const D2D1_MATRIX_3X2_F id = MF(1, 0, 0, 1, 0, 0);
        t->SetTransform(id); t->Clear(CF(0xF4F4F0));
        t->FillRectangle(RF(0, 0, W, 120), sky); const D2D1_ELLIPSE su = { { 560, 60 }, 44, 44 }; t->FillEllipse(su, sun);
        t->DrawText(L"Direct2D", 8, big, RF(160, 10, 480, 110), white);
        t->FillRectangle(RF(20, 140, 120, 220), red); t->FillRectangle(RF(70, 180, 170, 260), glass);                     /* half green over red */
        const D2D1_ROUNDED_RECT rr = { RF(190, 140, 310, 220), 20, 20 }; t->FillRoundedRectangle(rr, blue); t->DrawRoundedRectangle(rr, ink, 3);
        t->DrawRectangle(RF(190, 235, 310, 255), ink, 4); t->DrawLine(PF(190, 275), PF(310, 275), red, 6, dash);
        const float a = (float)f * 0.05f; t->SetTransform(MF(cosf(a), sinf(a), -sinf(a), cosf(a), 390, 205)); t->FillGeometry(star, tiles); t->DrawGeometry(star, ink, 2); t->SetTransform(id);
        D2D1_LAYER_PARAMETERS lp; memset(&lp, 0, sizeof lp); lp.contentBounds = RF(460, 140, 640, 260); lp.geometricMask = lens; lp.maskTransform = id; lp.opacity = 0.5f; t->PushLayer(lp, layer); t->FillRectangle(RF(460, 140, 640, 260), blue); t->FillRectangle(RF(530, 140, 550, 260), white); t->PopLayer();
        t->FillRectangle(RF(20, 300, 340, 460), white); t->DrawRectangle(RF(19.5f, 299.5f, 340.5f, 460.5f), ink, 1); t->DrawTextLayout(PF(30, 310), para, ink);
        t->PushAxisAlignedClip(RF(370, 300, 620, 460), D2D1_ANTIALIAS_MODE_ALIASED); t->FillRectangle(RF(300, 280, 640, 480), tiles); for (int i = 0; i < 6; i++) { const D2D1_ELLIPSE e = { { 370 + (float)i * 50, 380 }, 40, 70 }; t->DrawEllipse(e, i & 1 ? red : blue, 5); } t->PopAxisAlignedClip();
    }
    void drop() { rel(ink); rel(red); rel(blue); rel(glass); rel(white); rel(sky); rel(sun); rel(tiles); rel(dash); rel(star); rel(layer); rel(lens); rel(big); rel(small_); rel(para); }
};
static scene sc; static ID2D1DCRenderTarget *dct; static int frame_no;
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_CLOSE) { quit = true; return 0; }
    if (m == WM_ERASEBKGND) return 1;
    if (m == WM_PAINT && dct) { PAINTSTRUCT ps; const HDC dc = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r); dct->BindDC(dc, &r); dct->BeginDraw(); sc.draw(dct, frame_no); const HRESULT e = dct->EndDraw(); if (FAILED(e)) printf("D2DTEST demo-dc FAIL EndDraw 0x%08lx\n", (unsigned long)e); EndPaint(h, &ps); return 0; }
    return DefWindowProcW(h, m, wp, lp);
}
static void pump() { MSG m; while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } }
static double now() { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / (double)f.QuadPart; }
static int fail(const char *what, HRESULT h) { printf("D2DTEST demo-%s FAIL %s 0x%08lx\n", mode, what, (unsigned long)h); fflush(stdout); return 1; }
int main(int argc, char **argv)
{
    mode = argc > 1 ? argv[1] : "hwnd"; const int frames = argc > 2 ? atoi(argv[2]) : 0, hold = argc > 3 ? atoi(argv[3]) : 5; HRESULT h; D2D1_RENDER_TARGET_PROPERTIES rp; memset(&rp, 0, sizeof rp); rp.dpiX = rp.dpiY = 96; rp.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM; rp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_IGNORE;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(h = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d)) || FAILED(h = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&dw))) return fail("factory", h);
    if (!strcmp(mode, "png")) {
        IWICImagingFactory *wf = NULL; HMODULE m = LoadLibraryA("windowscodecs.dll"); HRESULT (WINAPI *mk)(UINT, IWICImagingFactory **) = m ? (HRESULT (WINAPI *)(UINT, IWICImagingFactory **))(void *)GetProcAddress(m, "WICCreateImagingFactory_Proxy") : NULL; if (!mk || FAILED(h = mk(WINCODEC_SDK_VERSION, &wf))) return fail("WIC", E_FAIL);
        IWICBitmap *b = NULL; ID2D1RenderTarget *t = NULL; IWICStream *s = NULL; IWICBitmapEncoder *e = NULL; IWICBitmapFrameEncode *f = NULL; wf->CreateBitmap(W, H, GUID_WICPixelFormat32bppBGR, WICBitmapCacheOnLoad, &b); if (FAILED(h = d2d->CreateWicBitmapRenderTarget(b, rp, &t)) || !sc.make(t)) return fail("render target", h);
        t->BeginDraw(); sc.draw(t, 0); if (FAILED(h = t->EndDraw())) return fail("EndDraw", h);
        wf->CreateStream(&s); s->InitializeFromFilename(L"d2ddemo.png", GENERIC_WRITE); wf->CreateEncoder(GUID_ContainerFormatPng, NULL, &e); e->Initialize(s, WICBitmapEncoderNoCache); e->CreateNewFrame(&f, NULL); f->Initialize(NULL); h = f->WriteSource(b, NULL); f->Commit(); e->Commit(); printf("D2DTEST demo-png %s\n", SUCCEEDED(h) ? "written" : "FAIL"); const double t0 = now(); for (int i = 0; i < 100; i++) { t->BeginDraw(); sc.draw(t, i); t->EndDraw(); } printf("D2DTEST demo-png %.2f ms for a frame\n", (now() - t0) * 10); return FAILED(h);
    }
    WNDCLASSW wc; memset(&wc, 0, sizeof wc); wc.lpfnWndProc = proc; wc.hInstance = GetModuleHandleW(NULL); wc.lpszClassName = L"PortalsD2DTest"; wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW); RegisterClassW(&wc); RECT r = { 0, 0, W, H }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    const HWND w = CreateWindowW(L"PortalsD2DTest", L"Direct2D", WS_OVERLAPPEDWINDOW, 60, 40, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL); if (!w) return fail("CreateWindow", E_FAIL);
    ShowWindow(w, SW_SHOW); pump();
    ID2D1RenderTarget *t = NULL; ID2D1HwndRenderTarget *ht = NULL; ID2D1DeviceContext *cx = NULL; IDXGISwapChain1 *ch = NULL; ID3D11Device *d3 = NULL; ID2D1Device *dv = NULL;
    if (!strcmp(mode, "hwnd")) { D2D1_HWND_RENDER_TARGET_PROPERTIES hp; hp.hwnd = w; hp.pixelSize.width = W; hp.pixelSize.height = H; hp.presentOptions = D2D1_PRESENT_OPTIONS_IMMEDIATELY; if (FAILED(h = d2d->CreateHwndRenderTarget(rp, hp, &ht))) return fail("CreateHwndRenderTarget", h); t = ht; }
    else if (!strcmp(mode, "dxgi")) {
        IDXGIDevice *xd = NULL; IDXGIAdapter *ad = NULL; IDXGIFactory2 *xf = NULL; IDXGISurface *su = NULL; ID2D1Bitmap1 *bm = NULL; DXGI_SWAP_CHAIN_DESC1 sd; memset(&sd, 0, sizeof sd); sd.Width = W; sd.Height = H; sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        if (FAILED(h = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &d3, NULL, NULL))) return fail("D3D11CreateDevice", h);
        d3->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd); xd->GetAdapter(&ad); if (FAILED(h = ad->GetParent(__uuidof(IDXGIFactory2), (void **)&xf)) || FAILED(h = xf->CreateSwapChainForHwnd(d3, w, &sd, NULL, NULL, &ch))) return fail("CreateSwapChainForHwnd", h);
        if (FAILED(h = d2d->CreateDevice(xd, &dv)) || FAILED(h = dv->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &cx)) || FAILED(h = ch->GetBuffer(0, __uuidof(IDXGISurface), (void **)&su))) return fail("CreateDeviceContext", h);
        D2D1_BITMAP_PROPERTIES1 bp; memset(&bp, 0, sizeof bp); bp.pixelFormat = rp.pixelFormat; bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW; if (FAILED(h = cx->CreateBitmapFromDxgiSurface(su, bp, &bm))) return fail("CreateBitmapFromDxgiSurface", h);
        cx->SetTarget(bm); rel(bm); rel(su); rel(xf); rel(ad); rel(xd); t = cx;
    } else { if (FAILED(h = d2d->CreateDCRenderTarget(&rp, &dct))) return fail("CreateDCRenderTarget", h); t = dct; }
    if (!sc.make(t)) return fail("resources", E_FAIL);
    double t0 = 0; int n = 0; HRESULT worst = S_OK;
    for (int f = 0; !quit && (!frames || f < frames); f++) {
        pump(); if (f == 1) t0 = now();
        frame_no = frames ? f + 1 - frames : f;                 /* the last frame, which stays, has the star upright */
        if (dct) { InvalidateRect(w, NULL, FALSE); UpdateWindow(w); } else { t->BeginDraw(); sc.draw(t, frame_no); h = t->EndDraw(); if (FAILED(h)) worst = h; if (ch && FAILED(h = ch->Present(frames ? 0 : 1, 0))) worst = h; }
        if (f) n++;
    }
    if (FAILED(worst)) return fail("a frame", worst);
    printf("D2DTEST demo-%s done frames=%d ms=%.1f\n", mode, frames, n ? (now() - t0) * 1000 / n : 0.0); fflush(stdout);
    for (const double e = now() + hold; !quit && frames && now() < e; ) { pump(); Sleep(50); }
    if (ht) { const D2D1_SIZE_U s = { 320, 200 }; h = ht->Resize(s); const D2D1_SIZE_U g = ht->GetPixelSize(); if (FAILED(h) || g.width != 320) return fail("Resize", h); }
    sc.drop(); if (cx) { cx->SetTarget(NULL); if (FAILED(h = ch->ResizeBuffers(0, 320, 200, DXGI_FORMAT_UNKNOWN, 0))) return fail("ResizeBuffers", h); }
    dct = NULL; const ULONG left = t->Release(); rel(dv); rel(ch); const ULONG fl = d2d->Release(); DestroyWindow(w); printf("D2DTEST demo-%s exit refs=%lu,%lu\n", mode, (unsigned long)left, (unsigned long)fl); fflush(stdout);
    return 0;
}
