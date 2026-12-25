/*
 * d2dtest.cpp - Direct2D, DirectWrite's text half, WIC and DXGI surfaces through their COM interfaces, checked by what they
 * answer and by the pixels they leave. A console program; it runs on Portals Core (tests/d2d/run.sh) and, with our DLLs beside
 * it, under Wine's loader on the build machine.
 *   d2dtest [SECTION]     sections: wic dwrite d2d text dxgi; all without an argument
 * Prints "D2DTEST PASS name" / "D2DTEST FAIL name: ..." and "D2DTEST RESULT ok=N failed=M"; the exit code is M (at most 100).
 */
#define WIDL_EXPLICIT_AGGREGATE_RETURNS
#include <initguid.h>
#include <windows.h>
#include <d2d1_1.h>
#include <d2derr.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <math.h>

static int good, bad;
static bool check(bool c, const char *name, const char *fmt = NULL, ...)
{
    if (c) { good++; printf("D2DTEST PASS %s\n", name); }
    else { bad++; printf("D2DTEST FAIL %s", name); if (fmt) { va_list a; va_start(a, fmt); printf(": "); vprintf(fmt, a); va_end(a); } printf("\n"); }
    fflush(stdout);
    return c;
}
static bool okay(HRESULT h, const char *name) { return check(SUCCEEDED(h), name, "0x%08lx", (unsigned long)h); }
#define OK(e, name) okay(hr = (e), name)
#define NEAR_(a, b, t) (fabs((double)(a) - (double)(b)) <= (t))
template <class T> static void rel(T *&p) { if (p) p->Release(); p = NULL; }

static const WCHAR *font_name = L"Arial";                      /* D2D_FONT=liberation: a run against another dwrite.dll that lacks it */
static IWICImagingFactory *wic; static ID2D1Factory1 *d2d; static IDWriteFactory *dw;

/* ---- a picture to draw on ---- */
static UINT32 pix[256 * 256];
static bool grab(IWICBitmapSource *b, UINT w, UINT h) { memset(pix, 0, sizeof pix); return SUCCEEDED(b->CopyPixels(NULL, w * 4, w * h * 4, (BYTE *)pix)); }
static UINT32 at(int x, int y, int w = 128) { return pix[y * w + x]; }
static bool is(UINT32 p, UINT32 c, int t = 2) { for (int s = 0; s < 32; s += 8) if (abs((int)(p >> s & 255) - (int)(c >> s & 255)) > t) return false; return true; }
static bool pixel(const char *name, int x, int y, UINT32 want, int tol = 2) { const UINT32 p = at(x, y); return check(is(p, want, tol), name, "pixel (%d, %d) is %08x, expected %08x", x, y, p, want); }
static double coverage(int x0, int y0, int x1, int y1, int ch) { double s = 0; for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) s += at(x, y) >> ch & 255; return s / 255; }
static D2D1_RECT_F RF(float l, float t, float r, float b) { D2D1_RECT_F q = { l, t, r, b }; return q; }
static D2D1_POINT_2F PF(float x, float y) { D2D1_POINT_2F q = { x, y }; return q; }
static D2D1_COLOR_F CF(float r, float g, float b, float a = 1) { D2D1_COLOR_F q = { r, g, b, a }; return q; }
static D2D1_MATRIX_3X2_F MF(float a, float b, float c, float d, float e, float f) { D2D1_MATRIX_3X2_F m; m._11 = a; m._12 = b; m._21 = c; m._22 = d; m._31 = e; m._32 = f; return m; }

/* ==== WIC ================================================================== */
static void test_wic()
{
    HRESULT hr; IWICBitmap *b = NULL; IWICStream *s = NULL; IWICBitmapEncoder *e = NULL; IWICBitmapFrameEncode *f = NULL; IPropertyBag2 *bag = NULL; IWICBitmapDecoder *d = NULL; IWICBitmapFrameDecode *fr = NULL; IWICFormatConverter *c = NULL;
    static UINT32 src[60 * 40]; for (int y = 0; y < 40; y++) for (int x = 0; x < 60; x++) src[y * 60 + x] = (UINT32)(x * 4) << 16 | (UINT32)(y * 6) << 8 | 0x40 | (x < 30 ? 0xFF000000u : 0x80000000u);
    OK(wic->CreateBitmapFromMemory(60, 40, GUID_WICPixelFormat32bppBGRA, 240, sizeof src, (BYTE *)src, &b), "wic: a bitmap from memory");
    if (!b) return;
    UINT w = 0, h = 0; b->GetSize(&w, &h); GUID g; b->GetPixelFormat(&g); check(w == 60 && h == 40 && g == GUID_WICPixelFormat32bppBGRA, "wic: size and format", "%u x %u", w, h);
    {
        IWICBitmapLock *l = NULL, *l2 = NULL; const WICRect r = { 10, 5, 20, 10 }; UINT st = 0, n = 0; BYTE *p = NULL;
        OK(b->Lock(&r, WICBitmapLockRead | WICBitmapLockWrite, &l), "wic: lock"); if (l) { l->GetStride(&st); l->GetDataPointer(&n, &p); check(st == 240 && p && *(UINT32 *)p == src[5 * 60 + 10], "wic: the lock points at the pixels", "stride %u", st); check(b->Lock(NULL, WICBitmapLockRead, &l2) == WINCODEC_ERR_ALREADYLOCKED, "wic: a second lock is refused"); } rel(l2); rel(l);
    }
    WCHAR dir[MAX_PATH], path[MAX_PATH]; GetTempPathW(MAX_PATH, dir); lstrcpyW(path, dir); lstrcatW(path, L"d2dtest.png");
    wic->CreateStream(&s); OK(s->InitializeFromFilename(path, GENERIC_WRITE), "wic: a stream on a new file");
    OK(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &e), "wic: the PNG encoder");
    if (e) {
        OK(e->Initialize(s, WICBitmapEncoderNoCache), "wic: encoder, Initialize"); OK(e->CreateNewFrame(&f, &bag), "wic: encoder, CreateNewFrame");
        if (f) { g = GUID_WICPixelFormat32bppBGRA; f->Initialize(bag); f->SetSize(60, 40); f->SetResolution(144, 144); f->SetPixelFormat(&g); check(g == GUID_WICPixelFormat32bppBGRA, "wic: it writes 32bppBGRA"); OK(f->WriteSource(b, NULL), "wic: WriteSource"); OK(f->Commit(), "wic: frame, Commit"); OK(e->Commit(), "wic: encoder, Commit"); }
    }
    rel(bag); rel(f); rel(e); rel(s);
    OK(wic->CreateDecoderFromFilename(path, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &d), "wic: a decoder for the file");
    if (d) {
        UINT n = 0; d->GetFrameCount(&n); d->GetContainerFormat(&g); check(n == 1 && g == GUID_ContainerFormatPng, "wic: one frame, PNG"); OK(d->GetFrame(0, &fr), "wic: the frame");
        if (fr) { double dx = 0, dy = 0; fr->GetSize(&w, &h); fr->GetResolution(&dx, &dy); fr->GetPixelFormat(&g); static UINT32 back[60 * 40]; hr = fr->CopyPixels(NULL, 240, sizeof back, (BYTE *)back); check(w == 60 && h == 40 && NEAR_(dx, 144, 0.1) && g == GUID_WICPixelFormat32bppBGRA && SUCCEEDED(hr) && !memcmp(back, src, sizeof src), "wic: the pixels come back", "%ux%u %.1f dpi, 0x%08lx", w, h, dx, (unsigned long)hr); }
    }
    if (fr) {
        wic->CreateFormatConverter(&c); OK(c->Initialize(fr, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom), "wic: converter to PBGRA");
        UINT32 p[2] = { 0, 0 }; const WICRect r = { 29, 20, 2, 1 }; c->CopyPixels(&r, 8, 8, (BYTE *)p); const UINT32 q = src[20 * 60 + 30]; const UINT32 m = 0x80000000u | ((q >> 16 & 255) * 128 + 127) / 255 << 16 | ((q >> 8 & 255) * 128 + 127) / 255 << 8 | ((q & 255) * 128 + 127) / 255; check(p[0] == src[20 * 60 + 29] && is(p[1], m, 1), "wic: multiplied by alpha", "%08x %08x", p[0], p[1]);
        check(c->CopyPixels(NULL, 100, 100, (BYTE *)p) == WINCODEC_ERR_INSUFFICIENTBUFFER, "wic: a buffer that is too small"); rel(c);
        wic->CreateFormatConverter(&c); c->Initialize(fr, GUID_WICPixelFormat8bppGray, WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom); BYTE gr[2] = { 0, 0 }; const WICRect r1 = { 10, 10, 2, 1 }; hr = c->CopyPixels(&r1, 4, 4, gr); check(SUCCEEDED(hr) && NEAR_(gr[0], 40 * 0.2126 + 60 * 0.7152 + 64 * 0.0722, 2), "wic: to grey", "%u", gr[0]);
        IWICBitmapScaler *sc = NULL; wic->CreateBitmapScaler(&sc); OK(sc->Initialize(fr, 30, 20, WICBitmapInterpolationModeFant), "wic: scaler"); UINT32 o[1]; const WICRect r2 = { 5, 5, 1, 1 }; sc->GetSize(&w, &h); sc->CopyPixels(&r2, 4, 4, (BYTE *)o); check(w == 30 && h == 20 && is(o[0], 0xFF2A3F40, 3), "wic: half the size", "%08x", o[0]); rel(sc);
        IWICBitmapFlipRotator *ro = NULL; wic->CreateBitmapFlipRotator(&ro); ro->Initialize(fr, WICBitmapTransformRotate90); ro->GetSize(&w, &h); const WICRect r3 = { 39, 0, 1, 1 }; ro->CopyPixels(&r3, 4, 4, (BYTE *)o); check(w == 40 && h == 60 && o[0] == src[0], "wic: turned to the right", "%u x %u, %08x", w, h, o[0]); rel(ro);
        IWICBitmapClipper *cp = NULL; wic->CreateBitmapClipper(&cp); cp->Initialize(fr, &r); cp->GetSize(&w, &h); cp->CopyPixels(NULL, 8, 8, (BYTE *)p); check(w == 2 && h == 1 && p[0] == src[20 * 60 + 29], "wic: a part of it"); rel(cp);
    }
    IWICComponentInfo *ci = NULL; IWICPixelFormatInfo *pi = NULL; UINT bpp = 0; wic->CreateComponentInfo(GUID_WICPixelFormat24bppBGR, &ci); if (ci) ci->QueryInterface(__uuidof(IWICPixelFormatInfo), (void **)&pi); if (pi) pi->GetBitsPerPixel(&bpp); check(bpp == 24, "wic: bits of a format"); rel(pi); rel(ci);
    rel(c); rel(fr); rel(d); DeleteFileW(path);
    /* a JPEG (16 x 8: red, then blue) and a BMP, from memory */
    static const BYTE jpg[] = { 255, 216, 255, 224, 0, 16, 74, 70, 73, 70, 0, 1, 1, 1, 0, 72, 0, 72, 0, 0, 255, 219, 0, 67, 0, 3, 2, 2, 3, 2, 2, 3, 3, 3, 3, 4, 3, 3, 4, 5, 8, 5, 5, 4, 4, 5, 10, 7,
        7, 6, 8, 12, 10, 12, 12, 11, 10, 11, 11, 13, 14, 18, 16, 13, 14, 17, 14, 11, 11, 16, 22, 16, 17, 19, 20, 21, 21, 21, 12, 15, 23, 24, 22, 20, 24, 18, 20, 21, 20, 255, 219, 0, 67, 1, 3, 4,
        4, 5, 4, 5, 9, 5, 5, 9, 20, 13, 11, 13, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20,
        20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 255, 192, 0, 17, 8, 0, 8, 0, 16, 3, 1, 17, 0, 2, 17, 1, 3, 17, 1, 255, 196, 0, 21, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 6, 7, 255, 196, 0, 20, 16, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 196, 0, 22, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 9, 7, 8, 255, 196, 0, 20, 17, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 218, 0, 12, 3, 1, 0, 2, 17, 3, 17, 0, 63, 0, 137, 37, 77, 176, 14, 68,
        7, 19, 255, 217 };
    wic->CreateStream(&s); s->InitializeFromMemory((BYTE *)jpg, sizeof jpg); hr = wic->CreateDecoderFromStream(s, NULL, WICDecodeMetadataCacheOnDemand, &d); BYTE jp[8 * 48] = { 0 }; if (SUCCEEDED(hr) && SUCCEEDED(hr = d->GetFrame(0, &fr))) { fr->GetSize(&w, &h); fr->GetPixelFormat(&g); hr = fr->CopyPixels(NULL, 48, sizeof jp, jp); }
    check(SUCCEEDED(hr) && w == 16 && h == 8 && g == GUID_WICPixelFormat24bppBGR && NEAR_(jp[4 * 48 + 8], 200, 8) && NEAR_(jp[4 * 48 + 6], 30, 8) && NEAR_(jp[4 * 48 + 14 * 3], 190, 8) && NEAR_(jp[4 * 48 + 14 * 3 + 2], 30, 8), "wic: a JPEG from memory", "0x%08lx, %u x %u, %u %u", (unsigned long)hr, w, h, jp[4 * 48 + 8], jp[4 * 48 + 14 * 3]); rel(fr); rel(d); rel(s);
    static const BYTE bmp[] = { 'B','M',70,0,0,0,0,0,0,0,54,0,0,0,40,0,0,0,2,0,0,0,2,0,0,0,1,0,24,0,0,0,0,0,16,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 255,0,0, 0,255,0, 0,0, 0,0,255, 9,8,7, 0,0 };
    wic->CreateStream(&s); s->InitializeFromMemory((BYTE *)bmp, sizeof bmp); hr = wic->CreateDecoderFromStream(s, NULL, WICDecodeMetadataCacheOnDemand, &d); BYTE px[16] = { 0 }; if (SUCCEEDED(hr) && SUCCEEDED(hr = d->GetFrame(0, &fr))) hr = fr->CopyPixels(NULL, 8, 16, px); check(SUCCEEDED(hr) && px[2] == 255 && px[3] == 9 && px[8] == 255, "wic: a BMP from memory", "0x%08lx", (unsigned long)hr); rel(fr); rel(d); rel(s);
    static BYTE junk[64] = "not a picture at all, whatever the name of the file may say"; wic->CreateStream(&s); s->InitializeFromMemory(junk, sizeof junk); hr = wic->CreateDecoderFromStream(s, NULL, WICDecodeMetadataCacheOnDemand, &d); check(hr == WINCODEC_ERR_COMPONENTNOTFOUND && !d, "wic: other data is no picture", "0x%08lx", (unsigned long)hr); rel(s);
    b->AddRef(); check(b->Release() == 1, "wic: nobody kept the bitmap"); rel(b);
}

/* ==== DirectWrite ========================================================== */
struct sink : IDWriteTextAnalysisSource, IDWriteTextAnalysisSink {
    const WCHAR *t; UINT32 n; bool rtl; int scripts; UINT32 last; UINT16 id[8]; UINT8 lv[256]; DWRITE_LINE_BREAKPOINT bp[256];
    sink(const WCHAR *s, bool r) : t(s), n((UINT32)lstrlenW(s)), rtl(r), scripts(0), last(0) { memset(lv, 99, sizeof lv); memset(bp, 0, sizeof bp); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **o) override { *o = NULL; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetTextAtPosition(UINT32 p, const WCHAR **o, UINT32 *k) override { *o = p < n ? t + p : NULL; *k = p < n ? n - p : 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetTextBeforePosition(UINT32 p, const WCHAR **o, UINT32 *k) override { *o = p ? t : NULL; *k = p; return S_OK; }
    DWRITE_READING_DIRECTION STDMETHODCALLTYPE GetParagraphReadingDirection() override { return rtl ? DWRITE_READING_DIRECTION_RIGHT_TO_LEFT : DWRITE_READING_DIRECTION_LEFT_TO_RIGHT; }
    HRESULT STDMETHODCALLTYPE GetLocaleName(UINT32, UINT32 *k, const WCHAR **o) override { *k = n; *o = L"en-us"; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetNumberSubstitution(UINT32, UINT32 *k, IDWriteNumberSubstitution **o) override { *k = n; *o = NULL; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetScriptAnalysis(UINT32 p, UINT32 k, const DWRITE_SCRIPT_ANALYSIS *a) override { if (p == last && scripts < 8) { id[scripts++] = a->script; last = p + k; } return S_OK; }
    HRESULT STDMETHODCALLTYPE SetLineBreakpoints(UINT32 p, UINT32 k, const DWRITE_LINE_BREAKPOINT *b) override { for (UINT32 i = 0; i < k && p + i < 256; i++) bp[p + i] = b[i]; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetBidiLevel(UINT32 p, UINT32 k, UINT8, UINT8 l) override { for (UINT32 i = 0; i < k && p + i < 256; i++) lv[p + i] = l; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetNumberSubstitution(UINT32, UINT32, IDWriteNumberSubstitution *) override { return S_OK; }
};
struct recorder : IDWriteTextRenderer {                      /* what Draw calls */
    int runs = 0, under = 0, strike = 0, objects = 0, rtl = 0; UINT32 chars = 0, glyphs = 0; float x[32], y[32], w = 0, uw = 0, ut = 0; IUnknown *eff = NULL; float size[32];
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **o) override { *o = NULL; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void *, WINBOOL *o) override { *o = TRUE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void *, DWRITE_MATRIX *o) override { DWRITE_MATRIX m = { 1, 0, 0, 1, 0, 0 }; *o = m; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void *, FLOAT *o) override { *o = 1; return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void *, FLOAT a, FLOAT b, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN *r, const DWRITE_GLYPH_RUN_DESCRIPTION *d, IUnknown *e) override { if (runs < 32) { x[runs] = a; y[runs] = b; size[runs] = r->fontEmSize; } runs++; chars += d->stringLength; glyphs += r->glyphCount; for (UINT32 i = 0; i < r->glyphCount; i++) w += r->glyphAdvances[i]; if (r->bidiLevel & 1) rtl++; if (e) eff = e; return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void *, FLOAT, FLOAT, const DWRITE_UNDERLINE *u, IUnknown *) override { under++; uw += u->width; ut = u->thickness; return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void *, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH *, IUnknown *) override { strike++; return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void *, FLOAT, FLOAT, IDWriteInlineObject *, WINBOOL, WINBOOL, IUnknown *) override { objects++; return S_OK; }
};
struct square : IDWriteInlineObject {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **o) override { *o = NULL; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE Draw(void *, IDWriteTextRenderer *, FLOAT, FLOAT, WINBOOL, WINBOOL, IUnknown *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS *m) override { m->width = 50; m->height = 60; m->baseline = 55; m->supportsSideways = FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS *o) override { memset(o, 0, sizeof *o); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetBreakConditions(DWRITE_BREAK_CONDITION *a, DWRITE_BREAK_CONDITION *b) override { *a = *b = DWRITE_BREAK_CONDITION_NEUTRAL; return S_OK; }
};
static IDWriteTextLayout *lay(IDWriteTextFormat *f, const WCHAR *t, float w = 1000, float h = 1000) { IDWriteTextLayout *l = NULL; dw->CreateTextLayout(t, (UINT32)lstrlenW(t), f, w, h, &l); return l; }
static void test_dwrite()
{
    HRESULT hr; IDWriteTextFormat *f = NULL; IDWriteFontFace *face = NULL; IDWriteFontCollection *fc = NULL; DWRITE_TEXT_METRICS m; DWRITE_HIT_TEST_METRICS ht; WINBOOL tr, in; FLOAT x, y;
    OK(dw->CreateTextFormat(font_name, NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 20, L"en-us", &f), "dwrite: a text format"); if (!f) return;
    { UINT32 i; WINBOOL e = FALSE; IDWriteFontFamily *fm = NULL; IDWriteFont *fo = NULL; dw->GetSystemFontCollection(&fc, FALSE); fc->FindFamilyName(font_name, &i, &e); if (e) { fc->GetFontFamily(i, &fm); fm->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &fo); fo->CreateFontFace(&face); } rel(fo); rel(fm); rel(fc); }
    if (!check(face != NULL, "dwrite: the font Arial")) { rel(f); return; }
    DWRITE_FONT_METRICS fm; face->GetMetrics(&fm); const float k = 20.f / fm.designUnitsPerEm, lh = (fm.ascent + fm.descent + fm.lineGap) * k;
    auto width = [&](const char *s) { float w = 0; for (; *s; s++) { UINT32 c = (UINT32)(unsigned char)*s; UINT16 g; DWRITE_GLYPH_METRICS q; face->GetGlyphIndices(&c, 1, &g); face->GetDesignGlyphMetrics(&g, 1, &q, FALSE); w += q.advanceWidth * k; } return w; };
    IDWriteTextLayout *l = lay(f, L"Hello world"); if (!check(l != NULL, "dwrite: a layout")) { rel(face); rel(f); return; }
    l->GetMetrics(&m); check(m.lineCount == 1 && NEAR_(m.width, width("Hello world"), 0.8) && NEAR_(m.height, lh, 0.05) && m.left == 0 && m.top == 0 && m.layoutWidth == 1000, "dwrite: metrics of a line", "%u lines, %.2f x %.2f, expected %.2f x %.2f", m.lineCount, m.width, m.height, width("Hello world"), lh);
    { DWRITE_LINE_METRICS lm[4]; UINT32 n = 0; hr = l->GetLineMetrics(lm, 4, &n); check(SUCCEEDED(hr) && n == 1 && lm[0].length == 11 && NEAR_(lm[0].baseline, (fm.ascent + fm.lineGap) * k, 0.05) && !lm[0].newlineLength, "dwrite: line metrics", "%u, %u, baseline %.2f, expected %.2f", n, lm[0].length, lm[0].baseline, (fm.ascent + fm.lineGap) * k); check(l->GetLineMetrics(NULL, 0, &n) == E_NOT_SUFFICIENT_BUFFER && n == 1, "dwrite: line metrics, room for none"); }
    { DWRITE_CLUSTER_METRICS cm[16]; UINT32 n = 0; l->GetClusterMetrics(cm, 16, &n); check(n == 11 && cm[5].isWhitespace && cm[5].canWrapLineAfter && !cm[4].canWrapLineAfter && NEAR_(cm[0].width, width("H"), 0.01), "dwrite: clusters", "%u", n); }
    l->HitTestPoint(width("He") + 1, 5, &tr, &in, &ht); check(ht.textPosition == 2 && in && !tr && NEAR_(ht.left, width("He"), 0.5), "dwrite: the character under a point", "%u at %.2f", ht.textPosition, ht.left);
    l->HitTestPoint(5000, 5, &tr, &in, &ht); check(ht.textPosition == 10 && !in && tr, "dwrite: a point behind the text", "%u inside %d trailing %d", ht.textPosition, in, tr);
    l->HitTestTextPosition(5, FALSE, &x, &y, &ht); check(NEAR_(x, width("Hello"), 0.5) && y == 0 && ht.textPosition == 5, "dwrite: where a character is", "%.2f", x);
    l->HitTestTextPosition(10, TRUE, &x, &y, &ht); check(NEAR_(x, m.width, 0.01), "dwrite: its trailing edge", "%.2f", x);
    { DWRITE_HIT_TEST_METRICS q[4]; UINT32 n = 0; hr = l->HitTestTextRange(6, 5, 100, 10, q, 4, &n); check(SUCCEEDED(hr) && n == 1 && NEAR_(q[0].left, 100 + width("Hello "), 0.6) && q[0].top == 10 && q[0].length == 5, "dwrite: the rectangle of a range", "%u, %.2f", n, q[0].left); }
    l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER); l->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_FAR); DWRITE_TEXT_METRICS m2; l->GetMetrics(&m2); check(NEAR_(m2.left, (1000 - m.width) / 2, 0.02) && NEAR_(m2.top, 1000 - m.height, 0.02), "dwrite: centred, at the bottom", "%.2f, %.2f", m2.left, m2.top);
    l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING); l->GetMetrics(&m2); check(NEAR_(m2.left, 1000 - m.width, 0.02), "dwrite: at the right", "%.2f", m2.left); rel(l);
    /* lines */
    l = lay(f, L"one two three four five", width("one two three") + 1); l->GetMetrics(&m); { DWRITE_LINE_METRICS lm[4]; UINT32 n = 0; l->GetLineMetrics(lm, 4, &n); check(n == 2 && lm[0].length == 14 && lm[0].trailingWhitespaceLength == 1 && lm[1].length == 9, "dwrite: words wrap", "%u lines, %u + %u", n, lm[0].length, lm[1].length); check(NEAR_(m.height, 2 * lh, 0.1) && NEAR_(m.width, width("one two three"), 0.6), "dwrite: height of two lines", "%.2f", m.height); }
    { FLOAT w = 0; l->DetermineMinWidth(&w); check(NEAR_(w, width("three"), 0.3), "dwrite: the narrowest width", "%.2f, expected %.2f", w, width("three")); }
    l->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); l->GetMetrics(&m); check(m.lineCount == 1 && m.width > m.layoutWidth, "dwrite: no wrapping"); rel(l);
    l = lay(f, L"incomprehensibilities", 60); l->GetMetrics(&m); check(m.lineCount >= 3 && m.width <= 60, "dwrite: a word that is too long is cut", "%u lines, %.2f", m.lineCount, m.width); l->SetWordWrapping((DWRITE_WORD_WRAPPING)3); l->GetMetrics(&m); check(m.lineCount == 1, "dwrite: or not (whole words)", "%u", m.lineCount); rel(l);
    l = lay(f, L"a\nb\r\n\nc\n"); l->GetMetrics(&m); { DWRITE_LINE_METRICS lm[8]; UINT32 n = 0; l->GetLineMetrics(lm, 8, &n); check(n == 5 && lm[1].length == 3 && lm[1].newlineLength == 2 && lm[2].length == 1 && lm[4].length == 0, "dwrite: newlines", "%u lines", n); } rel(l);
    l = lay(f, L""); l->GetMetrics(&m); check(m.lineCount == 1 && NEAR_(m.height, lh, 0.05) && m.width == 0, "dwrite: no text is a line", "%u, %.2f", m.lineCount, m.height); rel(l);
    l = lay(f, L"a\tb"); l->HitTestTextPosition(2, FALSE, &x, &y, &ht); check(NEAR_(x, 80, 0.01), "dwrite: a tab stop", "%.2f", x); rel(l);
    l = lay(f, L"aa bb cc dd", width("aa bb cc") + 6); l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_JUSTIFIED); l->HitTestTextPosition(7, TRUE, &x, &y, &ht); check(NEAR_(x, width("aa bb cc") + 6, 0.05), "dwrite: justified to the right edge", "%.2f, expected %.2f", x, width("aa bb cc") + 6); l->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 40, 30); l->GetMetrics(&m); check(m.height == 80, "dwrite: line spacing", "%.2f", m.height); rel(l);
    /* ranges */
    l = lay(f, L"plain BIG under"); { const DWRITE_TEXT_RANGE big = { 6, 3 }, un = { 10, 5 }; DWRITE_TEXT_RANGE r; FLOAT s; WINBOOL u; IUnknown *ef = NULL;
        l->SetFontSize(40, big); l->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, big); l->SetUnderline(TRUE, un); l->SetStrikethrough(TRUE, un); l->SetDrawingEffect(f, big); l->GetFontSize(7, &s, &r); check(s == 40 && r.startPosition == 6 && r.length == 3, "dwrite: the range of a size", "%.0f from %u, %u", s, r.startPosition, r.length); l->GetUnderline(9, &u, &r); check(!u && r.startPosition == 0 && r.length == 10, "dwrite: the range without underline", "%u, %u", r.startPosition, r.length); l->GetDrawingEffect(6, &ef, NULL); check(ef == f, "dwrite: a drawing effect"); rel(ef);
        l->GetMetrics(&m); check(NEAR_(m.height, 2 * lh, 0.1), "dwrite: the big font makes the line higher", "%.2f", m.height);
        recorder rec; OK(l->Draw(NULL, &rec, 10, 20), "dwrite: Draw"); check(rec.runs == 4 && rec.chars == 15 && rec.under == 1 && rec.strike == 1 && rec.eff == f && rec.size[1] == 40 && NEAR_(rec.x[0], 10, 1e-4) && NEAR_(rec.y[0], 20 + (fm.ascent + fm.lineGap) * 2 * k, 0.1), "dwrite: what Draw calls", "%d runs, %u characters, %d underlines, y %.2f", rec.runs, rec.chars, rec.under, rec.y[0]); check(NEAR_(rec.w, m.width, 0.05) && NEAR_(rec.uw, width("under"), 0.3) && rec.ut > 0, "dwrite: widths that Draw gives", "%.2f of %.2f", rec.w, m.width); } rel(l);
    /* trimming */
    { IDWriteInlineObject *el = NULL; const DWRITE_TRIMMING t = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 }; OK(dw->CreateEllipsisTrimmingSign(f, &el), "dwrite: an ellipsis"); l = lay(f, L"This line is much too long for it", 120); l->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); l->SetTrimming(&t, el); DWRITE_LINE_METRICS lm[2]; UINT32 n; l->GetLineMetrics(lm, 2, &n); l->GetMetrics(&m); recorder rec; l->Draw(NULL, &rec, 0, 0); check(lm[0].isTrimmed && m.width <= 120 && m.width > 90 && rec.objects == 1 && rec.chars < 20, "dwrite: trimmed with an ellipsis", "%d, %.2f, %d objects", lm[0].isTrimmed, m.width, rec.objects); rel(l); rel(el); }
    { square sq; l = lay(f, L"a*b"); const DWRITE_TEXT_RANGE r = { 1, 1 }; l->SetInlineObject(&sq, r); l->GetMetrics(&m); check(NEAR_(m.width, 50 + width("ab"), 0.1) && m.height >= 60, "dwrite: an object in the text", "%.2f x %.2f", m.width, m.height); rel(l); }
    /* right to left: "abc" + three Hebrew letters + "def" */
    l = lay(f, L"abc \x5d0\x5d1\x5d2 def"); { recorder rec; l->Draw(NULL, &rec, 0, 0); l->GetMetrics(&m); FLOAT x4, x6; l->HitTestTextPosition(4, FALSE, &x4, &y, &ht); check(ht.bidiLevel == 1, "dwrite: the level of Hebrew"); l->HitTestTextPosition(6, FALSE, &x6, &y, &ht); check(rec.rtl == 1 && x4 > x6, "dwrite: Hebrew goes to the left", "%d runs, %.2f %.2f", rec.rtl, x4, x6); } l->SetReadingDirection(DWRITE_READING_DIRECTION_RIGHT_TO_LEFT); l->GetMetrics(&m); check(NEAR_(m.left + m.width, 1000, 0.02), "dwrite: a right-to-left paragraph is at the right", "%.2f + %.2f", m.left, m.width); rel(l);
    /* a character that Arial may lack comes from another font */
    l = lay(f, L"\x65e5\x672c"); l->GetMetrics(&m); check(m.width >= 30, "dwrite: another font for Japanese", "%.2f", m.width); { DWRITE_CLUSTER_METRICS cm[2]; UINT32 n = 0; l->GetClusterMetrics(cm, 2, &n); check(n == 2 && cm[0].canWrapLineAfter, "dwrite: a line may end between ideographs"); } rel(l);
    /* the analyzer */
    IDWriteTextAnalyzer *an = NULL; OK(dw->CreateTextAnalyzer(&an), "dwrite: an analyzer");
    if (an) {
        sink s(L"Hi \x5e9\x5dc\x5d5\x5dd 12", false); OK(an->AnalyzeScript(&s, 0, s.n, &s), "dwrite: AnalyzeScript"); check(s.scripts == 2 && s.last == s.n && s.id[0] != s.id[1], "dwrite: two scripts", "%d", s.scripts);
        an->AnalyzeBidi(&s, 0, s.n, &s); check(s.lv[0] == 0 && s.lv[3] == 1 && s.lv[9] == 2, "dwrite: AnalyzeBidi", "%u %u %u", s.lv[0], s.lv[3], s.lv[9]);
        sink b(L"a-b c.\nd", false); an->AnalyzeLineBreakpoints(&b, 0, b.n, &b); check(b.bp[0].breakConditionAfter == DWRITE_BREAK_CONDITION_MAY_NOT_BREAK && b.bp[1].breakConditionAfter == DWRITE_BREAK_CONDITION_CAN_BREAK && b.bp[3].isWhitespace && b.bp[4].breakConditionBefore == DWRITE_BREAK_CONDITION_CAN_BREAK && b.bp[6].breakConditionAfter == DWRITE_BREAK_CONDITION_MUST_BREAK, "dwrite: AnalyzeLineBreakpoints", "%u %u %u %u", b.bp[0].breakConditionAfter, b.bp[1].breakConditionAfter, b.bp[4].breakConditionBefore, b.bp[6].breakConditionAfter);
        UINT16 map[8], gi[16]; DWRITE_SHAPING_TEXT_PROPERTIES tp[8]; DWRITE_SHAPING_GLYPH_PROPERTIES gp[16]; UINT32 n = 0; DWRITE_SCRIPT_ANALYSIS sa = { s.id[0], DWRITE_SCRIPT_SHAPES_DEFAULT }; FLOAT ad[16]; DWRITE_GLYPH_OFFSET of[16];
        hr = an->GetGlyphs(L"Hello", 5, face, FALSE, FALSE, &sa, NULL, NULL, NULL, NULL, 0, 16, map, tp, gi, gp, &n); UINT16 g0; const UINT32 c0 = 'H'; face->GetGlyphIndices(&c0, 1, &g0); check(SUCCEEDED(hr) && n == 5 && gi[0] == g0 && map[4] == 4 && gp[0].isClusterStart, "dwrite: GetGlyphs", "0x%08lx, %u", (unsigned long)hr, n);
        hr = an->GetGlyphPlacements(L"Hello", map, tp, 5, gi, gp, n, face, 20, FALSE, FALSE, &sa, NULL, NULL, NULL, 0, ad, of); float w = 0; for (UINT32 i = 0; i < n; i++) w += ad[i]; check(SUCCEEDED(hr) && NEAR_(w, width("Hello"), 0.5), "dwrite: GetGlyphPlacements", "%.2f", w); check(an->GetGlyphs(L"Hello", 5, face, FALSE, FALSE, &sa, NULL, NULL, NULL, NULL, 0, 2, map, tp, gi, gp, &n) == E_NOT_SUFFICIENT_BUFFER, "dwrite: GetGlyphs without room"); rel(an);
    }
    rel(face); rel(f);
}

/* any text with any formatting: the pieces must always add up */
static UINT32 seed = 11; static UINT32 rnd(UINT32 n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; }
static void test_random(int rounds)
{
    IDWriteTextFormat *f = NULL; dw->CreateTextFormat(font_name, NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13, L"en-us", &f); if (!f) return;
    static const WCHAR pool[] = L"abc fi,-(1\x5d0\x5d1\x5d2\x5b8\x627\x644\x633\x651\x665\x65e5\x672c\x3002\x301\x200d\x202e\x202c\x0e01\x0905\xad\t\n\r\x2028\xd83d\xde00\xd800  "; IDWriteInlineObject *el = NULL; dw->CreateEllipsisTrimmingSign(f, &el); square sq; int wrong = 0; const char *why = "";
    for (int r = 0; r < rounds; r++) {
        WCHAR t[80]; const UINT32 n = rnd(80); for (UINT32 i = 0; i < n; i++) t[i] = pool[rnd(sizeof pool / 2 - 1)];
        IDWriteTextLayout *l = NULL; const float w = rnd(4) ? (float)rnd(300) : 1e6f; if (FAILED(dw->CreateTextLayout(t, n, f, w, 200, &l))) { wrong++; why = "CreateTextLayout"; continue; }
        l->SetReadingDirection((DWRITE_READING_DIRECTION)rnd(2)); l->SetTextAlignment((DWRITE_TEXT_ALIGNMENT)rnd(4)); l->SetParagraphAlignment((DWRITE_PARAGRAPH_ALIGNMENT)rnd(3)); l->SetWordWrapping((DWRITE_WORD_WRAPPING)rnd(5));
        if (rnd(2)) { const DWRITE_TRIMMING tr = { (DWRITE_TRIMMING_GRANULARITY)rnd(3), 0, 0 }; l->SetTrimming(&tr, rnd(2) ? el : NULL); }
        for (UINT32 k = rnd(5); k; k--) { const DWRITE_TEXT_RANGE q = { rnd(90), rnd(8) ? rnd(30) : ~0u }; switch (rnd(6)) { case 0: l->SetFontSize((float)(5 + rnd(40)), q); break; case 1: l->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, q); break; case 2: l->SetUnderline(TRUE, q); break; case 3: l->SetInlineObject(&sq, q); break; case 4: l->SetFontFamilyName(L"no such font", q); break; default: l->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, q); } }
        DWRITE_LINE_METRICS lm[200]; DWRITE_CLUSTER_METRICS cm[100]; DWRITE_TEXT_METRICS m; UINT32 ln = 0, cn = 0, sum = 0, cs = 0; float h = 0; const char *bad_ = NULL;
        if (FAILED(l->GetLineMetrics(lm, 200, &ln)) || FAILED(l->GetClusterMetrics(cm, 100, &cn)) || FAILED(l->GetMetrics(&m))) bad_ = "an error";
        else { for (UINT32 i = 0; i < ln; i++) { sum += lm[i].length; h += lm[i].height; if (lm[i].trailingWhitespaceLength > lm[i].length || lm[i].newlineLength > lm[i].trailingWhitespaceLength) bad_ = "blanks of a line"; } for (UINT32 i = 0; i < cn; i++) { cs += cm[i].length; if (!(cm[i].width >= 0)) bad_ = "the width of a cluster"; } if (sum != n) bad_ = "the lengths of the lines"; if (cs != n) bad_ = "the lengths of the clusters"; if (!NEAR_(h, m.height, 0.01) || m.lineCount != ln) bad_ = "the height"; }
        recorder rec; if (FAILED(l->Draw(NULL, &rec, 0, 0)) || rec.chars > n) bad_ = "Draw";
        for (UINT32 i = 0; i < 3 && n && !bad_; i++) { FLOAT x, y; DWRITE_HIT_TEST_METRICS q, z; WINBOOL a, b; const UINT32 p = rnd(n); if (FAILED(l->HitTestTextPosition(p, FALSE, &x, &y, &q))) bad_ = "HitTestTextPosition"; else if (q.width > 0.01f && !q.isTrimmed) { l->HitTestPoint(q.left + q.width / 2, q.top + q.height / 2, &a, &b, &z); if (z.textPosition != q.textPosition && !NEAR_(z.left, q.left, 0.01)) bad_ = "HitTestPoint"; if (p < q.textPosition || p >= q.textPosition + q.length) bad_ = "the character at a position"; } DWRITE_HIT_TEST_METRICS v[100]; UINT32 c = 0; if (FAILED(l->HitTestTextRange(p, rnd(40), 0, 0, v, 100, &c))) bad_ = "HitTestTextRange"; }
        if (bad_) { if (wrong++ < 5) { printf("   round %d: %s, %u characters:", r, bad_, n); for (UINT32 i = 0; i < n; i++) printf(" %x", t[i]); printf("\n"); } why = bad_; }
        rel(l);
    }
    check(!wrong, "dwrite: random texts add up", "%d of %d: %s", wrong, rounds, why); rel(el); rel(f);
}

/* ==== Direct2D ============================================================= */
static IWICBitmap *canvas; static ID2D1RenderTarget *rt;
static bool begin() { rt->BeginDraw(); rt->SetTransform(MF(1, 0, 0, 1, 0, 0)); rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE); rt->Clear(CF(0, 0, 0)); return true; }
static bool done(const char *name) {  const HRESULT h = rt->EndDraw(); if (FAILED(h)) return check(false, name, "EndDraw 0x%08lx", (unsigned long)h); return grab(canvas, 128, 128); }
static ID2D1SolidColorBrush *solid(float r, float g, float b, float a = 1) { ID2D1SolidColorBrush *q = NULL; const D2D1_COLOR_F c = CF(r, g, b, a); rt->CreateSolidColorBrush(&c, NULL, &q); return q; }
struct tris : ID2D1TessellationSink { double area = 0; int n = 0; HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **o) override { *o = NULL; return E_NOINTERFACE; } ULONG STDMETHODCALLTYPE AddRef() override { return 2; } ULONG STDMETHODCALLTYPE Release() override { return 1; }
    void STDMETHODCALLTYPE AddTriangles(const D2D1_TRIANGLE *t, UINT k) override { for (UINT i = 0; i < k; i++, n++) area += fabs((t[i].point2.x - t[i].point1.x) * (t[i].point3.y - t[i].point1.y) - (t[i].point3.x - t[i].point1.x) * (t[i].point2.y - t[i].point1.y)) / 2; } HRESULT STDMETHODCALLTYPE Close() override { return S_OK; } };
static void test_d2d()
{
    HRESULT hr; const double PI = 3.14159265358979; D2D1_RENDER_TARGET_PROPERTIES rp; memset(&rp, 0, sizeof rp); rp.dpiX = rp.dpiY = 96;
    wic->CreateBitmap(128, 128, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &canvas); if (!OK(d2d->CreateWicBitmapRenderTarget(canvas, rp, &rt), "d2d: a render target on a WIC bitmap")) return;
    { const D2D1_SIZE_F s = rt->GetSize(); const D2D1_SIZE_U u = rt->GetPixelSize(); const D2D1_PIXEL_FORMAT p = rt->GetPixelFormat(); check(s.width == 128 && u.height == 128 && p.format == DXGI_FORMAT_B8G8R8A8_UNORM, "d2d: its size and format", "%.0f %u %d", s.width, u.height, p.format); }
    ID2D1SolidColorBrush *red = solid(1, 0, 0), *half = solid(0, 1, 0, 0.5f), *white = solid(1, 1, 1);
    begin(); rt->FillRectangle(RF(10, 10, 30, 30), red); rt->FillRectangle(RF(20, 20, 40, 40), half); rt->FillRectangle(RF(50.5f, 10, 60.5f, 20), white); if (done("d2d: rectangles")) { pixel("d2d: a filled rectangle", 15, 15, 0xFFFF0000); pixel("d2d: half green over red", 25, 25, 0xFF7F8000); pixel("d2d: half green over black", 35, 35, 0xFF008000); pixel("d2d: the edge between pixels", 50, 15, 0xFF808080); pixel("d2d: outside", 9, 15, 0xFF000000, 0); }
    begin(); rt->DrawRectangle(RF(20, 20, 100, 60), white, 4); rt->DrawLine(PF(10, 100.5f), PF(110, 100.5f), red, 1); D2D1_ELLIPSE el = { { 60, 90 }, 1, 1 }; el.radiusX = 8; el.radiusY = 8; if (done("d2d: outlines")) { pixel("d2d: the outline of a rectangle", 18, 40, 0xFFFFFFFF); pixel("d2d: it is empty inside", 23, 40, 0xFF000000, 0); check(NEAR_(coverage(0, 0, 128, 70, 0), 84 * 44 - 76 * 36, 2), "d2d: its area", "%.1f", coverage(0, 0, 128, 70, 0)); pixel("d2d: a line of one pixel", 50, 100, 0xFFFF0000); pixel("d2d: and nothing beside it", 50, 101, 0xFF000000, 0); }
    begin(); el.point = PF(64, 64); el.radiusX = 40; el.radiusY = 30; rt->FillEllipse(el, white); if (done("d2d: an ellipse")) check(NEAR_(coverage(0, 0, 128, 128, 0), PI * 1200, 8), "d2d: the area of an ellipse", "%.1f, expected %.1f", coverage(0, 0, 128, 128, 0), PI * 1200);
    begin(); rt->DrawEllipse(el, white, 6); if (done("d2d: a ring")) check(NEAR_(coverage(0, 0, 128, 128, 0), PI * (43 * 33 - 37 * 27), 12), "d2d: the area of a ring", "%.1f", coverage(0, 0, 128, 128, 0));
    begin(); { const D2D1_ROUNDED_RECT rr = { RF(10, 10, 110, 60), 12, 12 }; rt->FillRoundedRectangle(rr, white); } if (done("d2d: a rounded rectangle")) { check(NEAR_(coverage(0, 0, 128, 128, 0), 5000 - (4 - PI) * 144, 6), "d2d: the area of a rounded rectangle", "%.1f", coverage(0, 0, 128, 128, 0)); pixel("d2d: its corner", 10, 10, 0xFF000000, 0); }
    begin(); rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED); rt->FillEllipse(el, white); if (done("d2d: not antialiased")) { int odd = 0; for (int i = 0; i < 128 * 128; i++) if (pix[i] != 0xFF000000 && pix[i] != 0xFFFFFFFF) odd++; check(!odd, "d2d: no grey pixels without antialiasing", "%d", odd); }
    begin(); rt->SetTransform(MF(0, 1, -1, 0, 100, 20)); rt->FillRectangle(RF(0, 0, 40, 10), red); if (done("d2d: turned")) { pixel("d2d: turned by 90 degrees", 95, 50, 0xFFFF0000); check(NEAR_(coverage(0, 0, 128, 128, 16), 400, 0.1), "d2d: the area stays"); }
    begin(); rt->SetTransform(MF(0.7071f, 0.7071f, -0.7071f, 0.7071f, 64, 20)); rt->FillRectangle(RF(0, 0, 50, 50), white); if (done("d2d: turned by 45 degrees")) check(NEAR_(coverage(0, 0, 128, 128, 0), 2500, 3) && at(64, 50) == 0xFFFFFFFF, "d2d: a square on its corner", "%.1f", coverage(0, 0, 128, 128, 0));
    /* stroke styles */
    { ID2D1StrokeStyle *ss = NULL; D2D1_STROKE_STYLE_PROPERTIES sp; memset(&sp, 0, sizeof sp); sp.miterLimit = 10; sp.dashStyle = D2D1_DASH_STYLE_DASH; d2d->CreateStrokeStyle(sp, NULL, 0, &ss); begin(); rt->DrawLine(PF(10, 64), PF(110, 64), white, 5, ss); if (done("d2d: dashes")) { check(NEAR_(coverage(0, 0, 128, 128, 0), 250, 1), "d2d: a dashed line is half there", "%.1f", coverage(0, 0, 128, 128, 0)); pixel("d2d: a dash", 14, 64, 0xFFFFFFFF); pixel("d2d: a gap", 25, 64, 0xFF000000, 0); } rel(ss);
      sp.dashStyle = D2D1_DASH_STYLE_SOLID; sp.startCap = sp.endCap = D2D1_CAP_STYLE_ROUND; sp.lineJoin = D2D1_LINE_JOIN_ROUND; d2d->CreateStrokeStyle(sp, NULL, 0, &ss); begin(); rt->DrawLine(PF(30, 64), PF(90, 64), white, 20, ss); if (done("d2d: round caps")) check(NEAR_(coverage(0, 0, 128, 128, 0), 1200 + PI * 100, 4), "d2d: the area with round caps", "%.1f", coverage(0, 0, 128, 128, 0)); const float dd[2] = { 1, 1 }; ID2D1StrokeStyle *no = NULL; check(d2d->CreateStrokeStyle(sp, dd, 2, &no) == E_INVALIDARG && !no, "d2d: dashes need the custom style"); rel(ss); }
    /* paths */
    { ID2D1PathGeometry *pg = NULL; ID2D1GeometrySink *s = NULL; d2d->CreatePathGeometry(&pg); pg->Open(&s); s->SetFillMode(D2D1_FILL_MODE_ALTERNATE); s->BeginFigure(PF(10, 10), D2D1_FIGURE_BEGIN_FILLED); s->AddLine(PF(110, 10)); s->AddLine(PF(110, 110)); s->AddLine(PF(10, 110)); s->EndFigure(D2D1_FIGURE_END_CLOSED); s->BeginFigure(PF(40, 40), D2D1_FIGURE_BEGIN_FILLED); s->AddLine(PF(80, 40)); s->AddLine(PF(80, 80)); s->AddLine(PF(40, 80)); s->EndFigure(D2D1_FIGURE_END_CLOSED); OK(s->Close(), "d2d: a path geometry"); rel(s);
      begin(); rt->FillGeometry(pg, white); if (done("d2d: a hole")) { check(NEAR_(coverage(0, 0, 128, 128, 0), 8400, 0.5), "d2d: a path with a hole", "%.1f", coverage(0, 0, 128, 128, 0)); pixel("d2d: the hole", 60, 60, 0xFF000000, 0); }
      FLOAT a = 0, ln = 0; pg->ComputeArea(MF(1, 0, 0, 1, 0, 0), &a); pg->ComputeLength(MF(1, 0, 0, 1, 0, 0), &ln); check(NEAR_(a, 8400, 0.5) && NEAR_(ln, 560, 0.1), "d2d: ComputeArea, ComputeLength", "%.1f, %.1f", a, ln); D2D1_RECT_F b; pg->GetBounds(MF(2, 0, 0, 2, 0, 0), &b); check(b.left == 20 && b.bottom == 220, "d2d: GetBounds with a transformation"); WINBOOL i1, i2; pg->FillContainsPoint(PF(20, 20), MF(1, 0, 0, 1, 0, 0), &i1); pg->FillContainsPoint(PF(60, 60), MF(1, 0, 0, 1, 0, 0), &i2); check(i1 && !i2, "d2d: FillContainsPoint"); pg->StrokeContainsPoint(PF(41, 60), 4, NULL, MF(1, 0, 0, 1, 0, 0), &i1); check(i1 != 0, "d2d: StrokeContainsPoint");
      tris t; pg->Tessellate(MF(1, 0, 0, 1, 0, 0), &t); check(NEAR_(t.area, 8400, 0.5) && t.n == 8, "d2d: Tessellate", "%d triangles, %.1f", t.n, t.area); D2D1_POINT_2F p, d; pg->ComputePointAtLength(150, MF(1, 0, 0, 1, 0, 0), &p, &d); check(NEAR_(p.x, 110, 0.01) && NEAR_(p.y, 60, 0.01) && NEAR_(d.y, 1, 1e-4), "d2d: ComputePointAtLength", "%.1f, %.1f", p.x, p.y); UINT32 n1, n2; pg->GetFigureCount(&n1); pg->GetSegmentCount(&n2); check(n1 == 2 && n2 == 8, "d2d: figures and segments", "%u, %u", n1, n2);
      ID2D1RectangleGeometry *rg = NULL; ID2D1EllipseGeometry *eg = NULL; ID2D1PathGeometry *cg = NULL; ID2D1TransformedGeometry *tg = NULL; ID2D1GeometryGroup *gg = NULL; d2d->CreateRectangleGeometry(RF(10, 10, 70, 70), &rg); const D2D1_ELLIPSE e2 = { { 70, 70 }, 30, 30 }; d2d->CreateEllipseGeometry(e2, &eg); d2d->CreatePathGeometry(&cg); cg->Open(&s); OK(rg->CombineWithGeometry(eg, D2D1_COMBINE_MODE_EXCLUDE, MF(1, 0, 0, 1, 0, 0), s), "d2d: CombineWithGeometry"); s->Close(); rel(s);
      begin(); rt->FillGeometry(cg, white); if (done("d2d: combined")) check(NEAR_(coverage(0, 0, 128, 128, 0), 3600 - PI * 225, 8), "d2d: a rectangle without a quarter of a circle", "%.1f", coverage(0, 0, 128, 128, 0));
      D2D1_GEOMETRY_RELATION rel_; rg->CompareWithGeometry(eg, MF(1, 0, 0, 1, 0, 0), &rel_); check(rel_ == D2D1_GEOMETRY_RELATION_OVERLAP, "d2d: they overlap", "%d", rel_); d2d->CreateTransformedGeometry(rg, MF(0.5f, 0, 0, 0.5f, 20, 20), &tg); tg->GetBounds(NULL, &b); check(b.left == 25 && b.right == 55, "d2d: a transformed geometry"); ID2D1Geometry *two[2] = { rg, eg }; d2d->CreateGeometryGroup(D2D1_FILL_MODE_WINDING, two, 2, &gg); gg->ComputeArea(MF(1, 0, 0, 1, 0, 0), &a); check(NEAR_(a, 3600 + PI * 900 * 0.75, 20), "d2d: a group", "%.1f", a);
      rel(gg); rel(tg); rel(cg); rel(eg); rel(rg); rel(pg); }
    /* gradients */
    { const D2D1_GRADIENT_STOP gs[2] = { { 0, { 1, 0, 0, 1 } }, { 1, { 0, 0, 1, 1 } } }; ID2D1GradientStopCollection *sc = NULL; ID2D1LinearGradientBrush *lb = NULL; ID2D1RadialGradientBrush *rb = NULL; rt->CreateGradientStopCollection(gs, 2, &sc); const D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES lp = { { 10, 0 }, { 110, 0 } }; rt->CreateLinearGradientBrush(lp, sc, &lb); D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES gp = { { 64, 64 }, { 0, 0 }, 50, 50 }; rt->CreateRadialGradientBrush(gp, sc, &rb);
      begin(); rt->FillRectangle(RF(0, 0, 128, 40), lb); lb->SetOpacity(0.5f); rt->FillRectangle(RF(0, 40, 128, 80), lb); if (done("d2d: linear gradient")) { pixel("d2d: where a gradient begins", 5, 5, 0xFFFF0000); pixel("d2d: its middle", 60, 5, 0xFF7F0080, 3); pixel("d2d: its end", 120, 5, 0xFF0000FF); pixel("d2d: a brush of half opacity", 5, 60, 0xFF800000); }
      begin(); rt->FillRectangle(RF(0, 0, 128, 128), rb); if (done("d2d: radial gradient")) { pixel("d2d: the centre", 64, 64, 0xFFFC0003, 4); pixel("d2d: half way out", 89, 64, 0xFF7D0082, 5); pixel("d2d: outside", 2, 2, 0xFF0000FF); } rel(rb); rel(lb); rel(sc); }
    /* clips and layers */
    begin(); rt->PushAxisAlignedClip(RF(20, 20, 60, 60), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE); rt->Clear(CF(0, 0, 1)); rt->FillRectangle(RF(0, 0, 40, 128), red); rt->PopAxisAlignedClip(); if (done("d2d: a clip")) { pixel("d2d: inside the clip", 30, 30, 0xFFFF0000); pixel("d2d: Clear inside the clip", 50, 30, 0xFF0000FF); pixel("d2d: outside the clip", 10, 30, 0xFF000000, 0); }
    { ID2D1Layer *la = NULL; rt->CreateLayer(NULL, &la); D2D1_LAYER_PARAMETERS lp; memset(&lp, 0, sizeof lp); lp.contentBounds = RF(-1e30f, -1e30f, 1e30f, 1e30f); lp.maskTransform = MF(1, 0, 0, 1, 0, 0); lp.opacity = 0.5f; begin(); rt->PushLayer(lp, la); rt->FillRectangle(RF(10, 10, 60, 60), red); rt->FillRectangle(RF(40, 40, 90, 90), white); rt->PopLayer(); if (done("d2d: a layer")) { pixel("d2d: half of red", 20, 20, 0xFF800000); pixel("d2d: the shapes of a layer do not shine through", 50, 50, 0xFF808080); }
      ID2D1EllipseGeometry *eg = NULL; const D2D1_ELLIPSE e2 = { { 64, 64 }, 30, 30 }; d2d->CreateEllipseGeometry(e2, &eg); lp.opacity = 1; lp.geometricMask = eg; begin(); rt->PushLayer(lp, la); rt->FillRectangle(RF(0, 0, 128, 128), white); rt->PopLayer(); if (done("d2d: a masked layer")) check(NEAR_(coverage(0, 0, 128, 128, 0), PI * 900, 6), "d2d: a layer cut out by a geometry", "%.1f", coverage(0, 0, 128, 128, 0)); rel(eg); rel(la); }
    /* bitmaps */
    { const UINT32 im[4] = { 0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFFFF }; const D2D1_SIZE_U sz = { 2, 2 }; const D2D1_BITMAP_PROPERTIES bp = { { DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED }, 96, 96 }; ID2D1Bitmap *b = NULL; OK(rt->CreateBitmap(sz, im, 8, &bp, &b), "d2d: a bitmap");
      begin(); rt->DrawBitmap(b, RF(10, 10, 50, 50), 1, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR); rt->DrawBitmap(b, RF(60, 10, 100, 50), 0.5f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR); const D2D1_RECT_F src = RF(1, 0, 2, 1); rt->DrawBitmap(b, RF(10, 60, 50, 100), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src); if (done("d2d: DrawBitmap")) { pixel("d2d: nearest neighbour", 29, 29, 0xFFFF0000); pixel("d2d: the next one", 30, 29, 0xFF00FF00); pixel("d2d: linear, half opacity", 62, 12, 0xFF800000); check((at(80, 12) >> 16 & 255) > 40 && (at(80, 12) >> 8 & 255) > 40, "d2d: mixed in between", "%08x", at(80, 12)); pixel("d2d: a part of the bitmap", 12, 98, 0xFF00FF00); }
      ID2D1BitmapBrush *bb = NULL; const D2D1_BITMAP_BRUSH_PROPERTIES bbp = { D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR }; rt->CreateBitmapBrush(b, bbp, &bb); bb->SetTransform(MF(8, 0, 0, 8, 0, 0)); begin(); rt->FillRectangle(RF(0, 0, 128, 128), bb); if (done("d2d: a bitmap brush")) { pixel("d2d: tiles", 36, 36, 0xFFFF0000); pixel("d2d: tiles, next to it", 44, 36, 0xFF00FF00); } rel(bb);
      BYTE mk[4] = { 255, 0, 0, 128 }; const D2D1_BITMAP_PROPERTIES ap = { { DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED }, 96, 96 }; ID2D1Bitmap *mb = NULL; OK(rt->CreateBitmap(sz, mk, 2, &ap, &mb), "d2d: an alpha bitmap"); if (mb) { const D2D1_RECT_F dr = RF(0, 0, 2, 2); begin(); rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED); rt->FillOpacityMask(mb, red, D2D1_OPACITY_MASK_CONTENT_GRAPHICS, &dr); if (done("d2d: an opacity mask")) check(at(0, 0) == 0xFFFF0000 && at(1, 0) == 0xFF000000 && is(at(1, 1), 0xFF800000), "d2d: painted through a mask", "%08x %08x %08x", at(0, 0), at(1, 0), at(1, 1)); } rel(mb);
      ID2D1BitmapRenderTarget *br = NULL; D2D1_SIZE_F half_ = { 32, 32 }; OK(rt->CreateCompatibleRenderTarget(half_, &br), "d2d: a compatible render target"); if (br) { br->BeginDraw(); br->Clear(CF(0, 1, 1)); br->EndDraw(); ID2D1Bitmap *q = NULL; br->GetBitmap(&q); begin(); rt->DrawBitmap(q, RF(40, 40, 72, 72)); if (done("d2d: drawing the other target")) { pixel("d2d: a picture drawn before", 50, 50, 0xFF00FFFF); pixel("d2d: not beyond it", 72, 50, 0xFF000000, 0); } rel(q); } rel(br); rel(b); }
    /* what goes wrong */
    rt->BeginDraw(); rt->PushAxisAlignedClip(RF(0, 0, 9, 9), D2D1_ANTIALIAS_MODE_ALIASED); check(rt->EndDraw() == (HRESULT)D2DERR_PUSH_POP_UNBALANCED, "d2d: a clip that was not taken off"); rt->BeginDraw(); rt->SetTags(7, 8); rt->PopLayer(); { D2D1_TAG a, b; hr = rt->EndDraw(&a, &b); check(hr == (HRESULT)D2DERR_POP_CALL_DID_NOT_MATCH_PUSH && a == 7 && b == 8, "d2d: the tags of an error", "0x%08lx", (unsigned long)hr); } check(rt->EndDraw() == (HRESULT)D2DERR_WRONG_STATE, "d2d: EndDraw without BeginDraw");
    { ID2D1DeviceContext *dc = NULL; hr = rt->QueryInterface(__uuidof(ID2D1DeviceContext), (void **)&dc); check(SUCCEEDED(hr), "d2d: the target is also a device context"); if (dc) { dc->BeginDraw(); dc->Clear(CF(0.5f, 0, 0)); dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_ADD); dc->FillRectangle(RF(0, 0, 64, 64), half); dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER); if (done("d2d: adding")) pixel("d2d: added colours", 10, 10, 0xFF808000); } rel(dc); }
    { ID2D1GdiInteropRenderTarget *gi = NULL; rt->QueryInterface(__uuidof(ID2D1GdiInteropRenderTarget), (void **)&gi); HDC dc = NULL; begin(); hr = gi ? gi->GetDC(D2D1_DC_INITIALIZE_MODE_COPY, &dc) : E_FAIL; if (check(SUCCEEDED(hr), "d2d: a DC of the target", "0x%08lx", (unsigned long)hr)) { const RECT r = { 5, 5, 20, 20 }; const HBRUSH hb = CreateSolidBrush(RGB(255, 128, 0)); FillRect(dc, &r, hb); DeleteObject(hb); gi->ReleaseDC(NULL); } if (done("d2d: GDI")) check((at(10, 10) & 0xFFFFFF) == 0xFF8000 && (at(30, 30) & 0xFFFFFF) == 0, "d2d: GDI drew on it", "%08x", at(10, 10)); rel(gi); }
    /* a DC render target on a memory DC */
    { ID2D1DCRenderTarget *dt = NULL; D2D1_RENDER_TARGET_PROPERTIES q = rp; q.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM; q.pixelFormat.alphaMode = D2D1_ALPHA_MODE_IGNORE; OK(d2d->CreateDCRenderTarget(&q, &dt), "d2d: a DC render target"); BITMAPINFO bi; memset(&bi, 0, sizeof bi); bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = 64; bi.bmiHeader.biHeight = -64; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; void *p = NULL; const HDC dc = CreateCompatibleDC(NULL); const HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &p, NULL, 0); const HGDIOBJ old = SelectObject(dc, bm); PatBlt(dc, 0, 0, 64, 64, WHITENESS);
      if (dt && p) { const RECT r = { 10, 10, 50, 50 }; ID2D1SolidColorBrush *g = NULL; dt->CreateSolidColorBrush(CF(0, 0.5f, 0), &g); hr = dt->BindDC(dc, &r); dt->BeginDraw(); dt->FillRectangle(RF(0, 0, 20, 20), g); const HRESULT h2 = dt->EndDraw(); GdiFlush(); const UINT32 *v = (UINT32 *)p; check(SUCCEEDED(hr) && SUCCEEDED(h2) && is(v[15 * 64 + 15] & 0xFFFFFF, 0x008000) && (v[40 * 64 + 40] & 0xFFFFFF) == 0xFFFFFF && (v[5 * 64 + 5] & 0xFFFFFF) == 0xFFFFFF, "d2d: it draws on the DC", "%08x %08x", v[15 * 64 + 15], v[40 * 64 + 40]); rel(g); } SelectObject(dc, old); DeleteObject(bm); DeleteDC(dc); rel(dt); }
    { ID2D1Mesh *me = NULL; ID2D1TessellationSink *s = NULL; ID2D1EllipseGeometry *eg = NULL; const D2D1_ELLIPSE e2 = { { 64, 64 }, 30, 30 }; d2d->CreateEllipseGeometry(e2, &eg); rt->CreateMesh(&me); me->Open(&s); eg->Tessellate(MF(1, 0, 0, 1, 0, 0), s); s->Close(); rel(s); begin(); rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED); rt->FillMesh(me, white); if (done("d2d: a mesh")) check(NEAR_(coverage(0, 0, 128, 128, 0), PI * 900, 30), "d2d: a mesh of an ellipse", "%.1f", coverage(0, 0, 128, 128, 0)); rel(me); rel(eg); }
    D2D1_MATRIX_3X2_F rm; D2D1MakeRotateMatrix(90, PF(10, 0), &rm); check(NEAR_(rm._31, 10, 1e-4) && NEAR_(rm._32, -10, 1e-4) && NEAR_(rm._12, 1, 1e-6), "d2d: D2D1MakeRotateMatrix", "%.2f %.2f", rm._31, rm._32); D2D1InvertMatrix(&rm); check(NEAR_(rm._21, 1, 1e-6), "d2d: D2D1InvertMatrix");
    rel(red); rel(half); rel(white);
}
static void test_text()
{
    if (!rt) return;
    HRESULT hr; IDWriteTextFormat *f = NULL; dw->CreateTextFormat(font_name, NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 24, L"en-us", &f); ID2D1SolidColorBrush *w = solid(1, 1, 1), *r = solid(1, 0, 0);
    begin(); rt->DrawText(L"Hello", 5, f, RF(10, 10, 120, 60), w); if (!done("text: DrawText")) return;
    const double ink = coverage(0, 0, 128, 128, 0); int top = 0, left = 0; for (int y = 127; y >= 0; y--) for (int x = 0; x < 128; x++) if (at(x, y) & 0xFF) { top = y; } for (int x = 127; x >= 0; x--) for (int y = 0; y < 128; y++) if (at(x, y) & 0xFF) left = x;
    check(ink > 150 && ink < 420, "text: DrawText leaves ink", "%.1f", ink); check(top >= 11 && top <= 20 && left >= 10 && left <= 14, "text: where it should", "top %d, left %d", top, left);
    begin(); rt->SetTransform(MF(1, 0.0001f, 0, 1, 0, 0)); rt->DrawText(L"Hello", 5, f, RF(10, 10, 120, 60), w); if (done("text: as shapes")) { const double i2 = coverage(0, 0, 128, 128, 0); check(NEAR_(i2, ink, ink * 0.03), "text: glyph pictures and shapes agree", "%.1f and %.1f", ink, i2); }
    IDWriteTextLayout *l = NULL; dw->CreateTextLayout(L"ab cd", 5, f, 110, 60, &l); const DWRITE_TEXT_RANGE two = { 3, 2 }, all = { 0, 5 }; l->SetDrawingEffect(r, two); l->SetUnderline(TRUE, all); begin(); rt->DrawTextLayout(PF(10, 10), l, w); if (done("text: DrawTextLayout")) { double rr = 0, ww = 0; for (int i = 0; i < 128 * 128; i++) { const UINT32 p = pix[i]; if ((p >> 16 & 255) > 100) { if ((p & 255) > 100) ww++; else rr++; } } check(rr > 50 && ww > 50, "text: two colours", "%.0f red, %.0f white", rr, ww); DWRITE_TEXT_METRICS m; l->GetMetrics(&m); int line = 0; for (int y = 0; y < 128; y++) { int n = 0; for (int x = 0; x < 128; x++) if ((at(x, y) >> 16 & 255) > 200) n++; if (n >= (int)m.width - 2) line = y; } check(line > 28 && line < 42, "text: the underline", "row %d", line); } rel(l);
    begin(); rt->DrawText(L"Hello Hello Hello Hello", 23, f, RF(10, 10, 60, 30), w, D2D1_DRAW_TEXT_OPTIONS_CLIP); if (done("text: clipped")) check(coverage(61, 0, 128, 128, 0) == 0 && coverage(0, 31, 128, 128, 0) == 0 && coverage(10, 10, 60, 30, 0) > 50, "text: nothing outside the rectangle");
    { ID2D1DeviceContext *dc = NULL; rt->QueryInterface(__uuidof(ID2D1DeviceContext), (void **)&dc); (void)hr; begin(); rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_ALIASED); rt->DrawText(L"Hello", 5, f, RF(10, 10, 120, 60), w); rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_DEFAULT); if (done("text: aliased")) { int odd = 0; for (int i = 0; i < 128 * 128; i++) if (pix[i] != 0xFF000000 && pix[i] != 0xFFFFFFFF) odd++; check(!odd, "text: no grey when aliased", "%d", odd); } rel(dc); }
    rel(w); rel(r); rel(f);
}
/* ==== a swap chain that Direct2D draws on ================================== */
static void test_dxgi()
{
    HRESULT hr; ID3D11Device *d3 = NULL; ID3D11DeviceContext *cx = NULL; IDXGIDevice *xd = NULL; IDXGIAdapter *ad = NULL; IDXGIFactory2 *xf = NULL; IDXGISwapChain1 *sc = NULL; ID2D1Device *dev = NULL; ID2D1DeviceContext *dc = NULL; IDXGISurface *su = NULL; ID2D1Bitmap1 *tb = NULL; ID3D11Texture2D *bk = NULL, *st = NULL;
    if (!OK(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &d3, NULL, &cx), "dxgi: a Direct3D 11 device")) return;
    d3->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd); xd->GetAdapter(&ad); OK(ad->GetParent(__uuidof(IDXGIFactory2), (void **)&xf), "dxgi: IDXGIFactory2"); OK(d2d->CreateDevice(xd, &dev), "dxgi: a Direct2D device"); if (dev) OK(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc), "dxgi: a device context");
    WNDCLASSW wc; memset(&wc, 0, sizeof wc); wc.lpfnWndProc = DefWindowProcW; wc.lpszClassName = L"d2dtest"; wc.hInstance = GetModuleHandleW(NULL); RegisterClassW(&wc); const HWND win = CreateWindowW(L"d2dtest", L"", WS_POPUP, 0, 0, 64, 48, NULL, NULL, wc.hInstance, NULL);
    DXGI_SWAP_CHAIN_DESC1 sd; memset(&sd, 0, sizeof sd); sd.Width = 64; sd.Height = 48; sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    if (xf && win) OK(xf->CreateSwapChainForHwnd(d3, win, &sd, NULL, NULL, &sc), "dxgi: CreateSwapChainForHwnd");
    if (sc && dc) {
        OK(sc->GetBuffer(0, __uuidof(IDXGISurface), (void **)&su), "dxgi: the back buffer as a surface"); D2D1_BITMAP_PROPERTIES1 bp; memset(&bp, 0, sizeof bp); bp.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM; bp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_IGNORE; bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW; if (su) OK(dc->CreateBitmapFromDxgiSurface(su, bp, &tb), "dxgi: a bitmap on it");
        if (tb) {
            ID2D1SolidColorBrush *b = NULL; dc->SetTarget(tb); dc->CreateSolidColorBrush(CF(1, 0.5f, 0), &b); dc->BeginDraw(); dc->Clear(CF(0, 0, 0.5f)); dc->FillRectangle(RF(10, 10, 30, 30), b); OK(dc->EndDraw(), "dxgi: drawn"); rel(b);
            sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bk); D3D11_TEXTURE2D_DESC td; bk->GetDesc(&td); td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.MiscFlags = 0; d3->CreateTexture2D(&td, NULL, &st); D3D11_MAPPED_SUBRESOURCE m; if (st) { cx->CopyResource(st, bk); if (SUCCEEDED(cx->Map(st, 0, D3D11_MAP_READ, 0, &m))) { const UINT32 *p = (const UINT32 *)m.pData; const UINT32 a = p[20 * m.RowPitch / 4 + 20], c = p[40 * m.RowPitch / 4 + 40]; check(is(a & 0xFFFFFF, 0xFF8000) && is(c & 0xFFFFFF, 0x000080), "dxgi: Direct3D sees what Direct2D drew", "%08x %08x", a, c); cx->Unmap(st, 0); } }
            OK(sc->Present(0, 0), "dxgi: Present"); check(FAILED(sc->ResizeBuffers(0, 32, 32, DXGI_FORMAT_UNKNOWN, 0)), "dxgi: the buffers are in use"); dc->SetTarget(NULL); rel(tb); rel(su); rel(bk); OK(sc->ResizeBuffers(0, 32, 32, DXGI_FORMAT_UNKNOWN, 0), "dxgi: and free after SetTarget(NULL)");
        }
    }
    /* RGBA: the pixels are converted on the way */
    rel(su); rel(bk); D3D11_TEXTURE2D_DESC td; memset(&td, 0, sizeof td); td.Width = td.Height = 16; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_RENDER_TARGET; d3->CreateTexture2D(&td, NULL, &bk); if (bk) bk->QueryInterface(__uuidof(IDXGISurface), (void **)&su); ID2D1RenderTarget *rr = NULL; D2D1_RENDER_TARGET_PROPERTIES rp; memset(&rp, 0, sizeof rp); rp.dpiX = rp.dpiY = 96; rp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    hr = su ? d2d->CreateDxgiSurfaceRenderTarget(su, rp, &rr) : E_FAIL; if (check(SUCCEEDED(hr), "dxgi: a render target on an RGBA texture", "0x%08lx", (unsigned long)hr)) { rr->BeginDraw(); rr->Clear(CF(1, 0, 0)); rr->EndDraw(); DXGI_MAPPED_RECT m; if (SUCCEEDED(su->Map(&m, DXGI_MAP_READ))) { check(m.pBits[0] == 255 && m.pBits[2] == 0 && m.pBits[3] == 255, "dxgi: red is the first byte", "%u %u %u", m.pBits[0], m.pBits[1], m.pBits[2]); su->Unmap(); } } rel(rr);
    rel(tb); rel(su); rel(bk); rel(st); rel(dc); rel(dev); rel(sc); if (win) DestroyWindow(win); rel(xf); rel(ad); rel(xd); rel(cx); if (d3) { const ULONG n = d3->Release(); check(n == 0, "dxgi: the device is gone", "%lu references", (unsigned long)n); }
}

int main(int argc, char **argv)
{
    const char *only = argc > 1 ? argv[1] : ""; HRESULT hr; auto run = [&](const char *s) { return !*only || !strcmp(only, s); };
    if (getenv("D2D_FONT")) font_name = L"Liberation Sans";
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (getenv("D2D_HOST")) { HMODULE m = LoadLibraryA("windowscodecs.dll"); HRESULT (WINAPI *mk)(UINT, IWICImagingFactory **) = m ? (HRESULT (WINAPI *)(UINT, IWICImagingFactory **))(void *)GetProcAddress(m, "WICCreateImagingFactory_Proxy") : NULL; if (strcmp(only, "dwrite")) OK(mk ? mk(WINCODEC_SDK_VERSION, &wic) : E_FAIL, "wic: the factory"); }      /* under Wine the class belongs to its own DLL */
    else if (strcmp(only, "dwrite")) OK(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), (void **)&wic), "wic: the factory");
    if (strcmp(only, "dwrite")) OK(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d), "d2d: the factory");
    OK(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&dw), "dwrite: the factory");
    if (run("wic") && wic) test_wic();
    if (run("dwrite") && dw) { test_dwrite(); test_random(getenv("D2D_HOST") ? 4000 : 300); }
    if ((run("d2d") || run("text")) && wic && d2d) { test_d2d(); if (dw) test_text(); if (rt) { const ULONG n = rt->Release(); check(n == 0, "d2d: the render target is gone", "%lu references", (unsigned long)n); rt = NULL; } rel(canvas); }
    if (run("dxgi") && d2d) test_dxgi();
    if (d2d) { const ULONG n = d2d->Release(); check(n == 0, "d2d: the factory is gone", "%lu references", (unsigned long)n); }
    printf("D2DTEST RESULT ok=%d failed=%d\n", good, bad);
    fflush(stdout);
    return bad > 100 ? 100 : bad;
}
