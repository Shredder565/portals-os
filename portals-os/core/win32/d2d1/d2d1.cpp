/*
 * d2d1.cpp - d2d1.dll: Direct2D 1.0 and the drawing half of 1.1, drawn in software onto 32-bit pictures.
 *   path.h      geometry without Windows: flattening, strokes, areas, outlines
 *   raster.h    coverage, blending, colour sources
 *   resource.h  the objects programs create: bitmaps, brushes, geometries, ...
 *   canvas.h    the state of a render target and the drawing calls
 *   here        the render targets as COM objects, the device, the factory, the DLL
 * What works and what does not: README.md.
 */
#define WIDL_EXPLICIT_AGGREGATE_RETURNS                     /* small structures come back through a pointer, as Microsoft's compiler does it */
#include <initguid.h>
#include "comobj.h"
#include <d2d1_1.h>
#include <d2derr.h>
#include <dwrite.h>
#include <wincodec.h>
#include <dxgi.h>
#include "raster.h"
#include "resource.h"
#include "canvas.h"

void *operator new(size_t n) { return calloc(1, n ? n : 1); }
void operator delete(void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
void *operator new(size_t n, const std::nothrow_t &) noexcept { return calloc(1, n ? n : 1); }

static float sys_dpi() { static float d; if (!d) { const HDC dc = GetDC(NULL); const int k = GetDeviceCaps(dc, LOGPIXELSX); ReleaseDC(NULL, dc); d = k > 0 ? (float)k : 96; } return d; }
static IDWriteFactory *writing() { static IDWriteFactory *f; if (!f) { IDWriteFactory *q = NULL; DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&q); if (InterlockedCompareExchangePointer((void **)&f, q, NULL) && q) q->Release(); } return f; }

/* ==== render targets ======================================================= */
static HRESULT make_compatible(canvas *c, const D2D1_SIZE_F *s, const D2D1_SIZE_U *p, const D2D1_PIXEL_FORMAT *f, ID2D1BitmapRenderTarget **o);
static HRESULT pic_from_wic(canvas *c, IWICBitmapSource *s, const D2D1_BITMAP_PROPERTIES *p, D2D1_BITMAP_OPTIONS opt, bitmap **o);
static HRESULT pic_new(canvas *c, D2D1_SIZE_U s, const void *p, UINT32 pitch, const D2D1_BITMAP_PROPERTIES *q, D2D1_BITMAP_OPTIONS opt, bitmap **o)
{
    static const D2D1_BITMAP_PROPERTIES d = { { DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_UNKNOWN }, 96, 96 }; D2D1_BITMAP_PROPERTIES b = q ? *q : d;
    if (!o) return E_INVALIDARG;
    *o = NULL;
    if (b.pixelFormat.format == DXGI_FORMAT_UNKNOWN) b.pixelFormat.format = c->pf.format;
    if (b.pixelFormat.alphaMode == D2D1_ALPHA_MODE_UNKNOWN) b.pixelFormat.alphaMode = q ? c->pf.alphaMode : D2D1_ALPHA_MODE_PREMULTIPLIED;
    if (!fmt_kind(b.pixelFormat.format) || b.pixelFormat.alphaMode == D2D1_ALPHA_MODE_STRAIGHT) return D2DERR_UNSUPPORTED_PIXEL_FORMAT;
    if (!s.width || !s.height) return E_INVALIDARG;
    if (s.width > MAXSIDE || s.height > MAXSIDE) return D2DERR_EXCEEDS_MAX_BITMAP_SIZE;
    store *st = store::make(s.width, s.height); if (!st) return E_OUTOFMEMORY;
    bitmap *r = NEW bitmap(c->fac, st, b.pixelFormat, b.dpiX, b.dpiY, opt); st->unref();
    if (!r) return E_OUTOFMEMORY;
    if (p) r->CopyFromMemory(NULL, p, pitch); else if (b.pixelFormat.alphaMode == D2D1_ALPHA_MODE_IGNORE) for (size_t i = 0; i < (size_t)s.width * s.height; i++) st->s.px[i] = 0xFF000000u;
    *o = r;
    return S_OK;
}
static HRESULT pic_from_surface(canvas *c, IDXGISurface *s, const D2D1_BITMAP_PROPERTIES *p, D2D1_BITMAP_OPTIONS opt, bitmap **o);

/* mingw-w64 has no id for ID2D1HwndRenderTarget */
template <class I> static const GUID &iid_of() { return __uuidof(I); }
template <> const GUID &iid_of<ID2D1HwndRenderTarget>() { static const GUID g = { 0x2cd90698, 0x12e2, 0x11dc, { 0x9f, 0xed, 0x00, 0x11, 0x43, 0xa0, 0x55, 0xf9 } }; return g; }
template <class I> struct rt : com<I> {
    canvas *c; bool own;                                     /* own: this object is the target itself, not another face of it */
    rt(canvas *q, bool w) : c(q), own(w) { if (own) factory_ref(c->fac); }
    ~rt() { if (own) { factory *f = c->fac; delete c; factory_unref(f); } }
    void *is(REFIID r) override { return r == CORE_TARGET ? (void *)c : r == __uuidof(ID2D1Resource) || r == __uuidof(ID2D1RenderTarget) || r == iid_of<I>() ? this : NULL; }
    void M(GetFactory)(ID2D1Factory **o) const override { factory_ref(c->fac); *o = factory_if(c->fac); }
    /* what programs create */
    HRESULT M(CreateBitmap)(D2D1_SIZE_U s, const void *p, UINT32 pitch, const D2D1_BITMAP_PROPERTIES *q, ID2D1Bitmap **o) override { bitmap *b = NULL; const HRESULT h = pic_new(c, s, p, pitch, q, D2D1_BITMAP_OPTIONS_NONE, &b); if (o) *o = b; return o ? h : E_INVALIDARG; }
    HRESULT M(CreateBitmapFromWicBitmap)(IWICBitmapSource *s, const D2D1_BITMAP_PROPERTIES *p, ID2D1Bitmap **o) override { if (!o) return E_INVALIDARG; bitmap *b = NULL; const HRESULT h = pic_from_wic(c, s, p, D2D1_BITMAP_OPTIONS_NONE, &b); *o = b; return h; }
    HRESULT M(CreateSharedBitmap)(REFIID r, void *d, const D2D1_BITMAP_PROPERTIES *p, ID2D1Bitmap **o) override
    {
        if (!d || !o) return E_INVALIDARG;
        *o = NULL; bitmap *b = NULL;
        if (r == __uuidof(ID2D1Bitmap)) { bitmap *q = core_of<bitmap>((IUnknown *)d, CORE_BITMAP); if (!q) return D2DERR_UNSUPPORTED_OPERATION; b = NEW bitmap(c->fac, q->st, q->pf, p ? p->dpiX : q->dx, p ? p->dpiY : q->dy, D2D1_BITMAP_OPTIONS_NONE); *o = b; return b ? S_OK : E_OUTOFMEMORY; }
        if (r == __uuidof(IDXGISurface)) { const HRESULT h = pic_from_surface(c, (IDXGISurface *)d, p, D2D1_BITMAP_OPTIONS_NONE, &b); *o = b; return h; }
        if (r == __uuidof(IWICBitmapLock)) {                   /* a copy: later changes are not seen */
            IWICBitmapLock *l = (IWICBitmapLock *)d; UINT w, h, st, z; BYTE *q; if (FAILED(l->GetSize(&w, &h)) || FAILED(l->GetStride(&st)) || FAILED(l->GetDataPointer(&z, &q))) return E_INVALIDARG;
            const D2D1_SIZE_U s = { w, h }; const HRESULT e = pic_new(c, s, q, st, p, D2D1_BITMAP_OPTIONS_NONE, &b); *o = b; return e;
        }
        return D2DERR_UNSUPPORTED_OPERATION;
    }
    HRESULT M(CreateBitmapBrush)(ID2D1Bitmap *b, const D2D1_BITMAP_BRUSH_PROPERTIES *p, const D2D1_BRUSH_PROPERTIES *q, ID2D1BitmapBrush **o) override { D2D1_BITMAP_BRUSH_PROPERTIES1 r; if (p) { r.extendModeX = p->extendModeX; r.extendModeY = p->extendModeY; r.interpolationMode = (D2D1_INTERPOLATION_MODE)p->interpolationMode; } return give(NEW picbrush(c->fac, core_of<bitmap>(b, CORE_BITMAP), p ? &r : NULL, q), o); }
    HRESULT M(CreateSolidColorBrush)(const D2D1_COLOR_F *q, const D2D1_BRUSH_PROPERTIES *p, ID2D1SolidColorBrush **o) override { return q ? give(NEW solid(c->fac, *q, p), o) : E_INVALIDARG; }
    HRESULT ramp(const D2D1_GRADIENT_STOP *v, UINT32 n, D2D1_GAMMA g, D2D1_EXTEND_MODE e, D2D1_COLOR_SPACE a, D2D1_COLOR_SPACE b, D2D1_BUFFER_PRECISION p, D2D1_COLOR_INTERPOLATION_MODE m, stops **o)
    { stops *s = NEW stops(c->fac); *o = NULL; if (!s) return E_OUTOFMEMORY; s->gamma = g; s->ext = e; s->a = a; s->b = b; s->prec = p; s->mode = m; const HRESULT h = s->init(v, n); if (FAILED(h)) s->Release(); else *o = s; return h; }
    HRESULT M(CreateGradientStopCollection)(const D2D1_GRADIENT_STOP *v, UINT n, D2D1_GAMMA g, D2D1_EXTEND_MODE e, ID2D1GradientStopCollection **o) override { stops *s; const HRESULT h = ramp(v, n, g, e, D2D1_COLOR_SPACE_SRGB, g == D2D1_GAMMA_1_0 ? D2D1_COLOR_SPACE_SCRGB : D2D1_COLOR_SPACE_SRGB, D2D1_BUFFER_PRECISION_8BPC_UNORM, D2D1_COLOR_INTERPOLATION_MODE_STRAIGHT, &s); *o = s; return h; }
    static stops *ours(ID2D1GradientStopCollection *s) { return static_cast<stops *>(static_cast<ID2D1GradientStopCollection1 *>(s)); }
    HRESULT M(CreateLinearGradientBrush)(const D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES *q, const D2D1_BRUSH_PROPERTIES *p, ID2D1GradientStopCollection *s, ID2D1LinearGradientBrush **o) override { return q && s ? give(NEW linear(c->fac, *q, ours(s), p), o) : E_INVALIDARG; }
    HRESULT M(CreateRadialGradientBrush)(const D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES *q, const D2D1_BRUSH_PROPERTIES *p, ID2D1GradientStopCollection *s, ID2D1RadialGradientBrush **o) override { return q && s ? give(NEW radial(c->fac, *q, ours(s), p), o) : E_INVALIDARG; }
    HRESULT M(CreateCompatibleRenderTarget)(const D2D1_SIZE_F *s, const D2D1_SIZE_U *p, const D2D1_PIXEL_FORMAT *f, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS, ID2D1BitmapRenderTarget **o) override { return o ? make_compatible(c, s, p, f, o) : E_INVALIDARG; }
    HRESULT M(CreateLayer)(const D2D1_SIZE_F *s, ID2D1Layer **o) override { return give(NEW layer(c->fac, s), o); }
    HRESULT M(CreateMesh)(ID2D1Mesh **o) override { return give(NEW mesh(c->fac), o); }
    /* drawing */
    void M(DrawLine)(D2D1_POINT_2F a, D2D1_POINT_2F b, ID2D1Brush *q, FLOAT w, ID2D1StrokeStyle *s) override { path p; p.begin(V(a)); p.line(V(b)); p.end(false); c->line(p, q, w, s); }
    void M(DrawRectangle)(const D2D1_RECT_F *r, ID2D1Brush *q, FLOAT w, ID2D1StrokeStyle *s) override { path p; const box b = ordered(B(*r)); p.rect(b); c->line(p, q, w, s, &b); }
    void M(FillRectangle)(const D2D1_RECT_F *r, ID2D1Brush *q) override { c->rect(ordered(B(*r)), q); }
    void M(DrawRoundedRectangle)(const D2D1_ROUNDED_RECT *r, ID2D1Brush *q, FLOAT w, ID2D1StrokeStyle *s) override { path p; p.rounded(ordered(B(r->rect)), r->radiusX, r->radiusY); c->line(p, q, w, s); }
    void M(FillRoundedRectangle)(const D2D1_ROUNDED_RECT *r, ID2D1Brush *q) override { path p; p.rounded(ordered(B(r->rect)), r->radiusX, r->radiusY); c->shape(p, true, q, NULL); }
    void M(DrawEllipse)(const D2D1_ELLIPSE *e, ID2D1Brush *q, FLOAT w, ID2D1StrokeStyle *s) override { path p; p.ellipse(V(e->point), e->radiusX, e->radiusY); c->line(p, q, w, s); }
    void M(FillEllipse)(const D2D1_ELLIPSE *e, ID2D1Brush *q) override { path p; p.ellipse(V(e->point), e->radiusX, e->radiusY); c->shape(p, true, q, NULL); }
    void M(DrawGeometry)(ID2D1Geometry *g, ID2D1Brush *q, FLOAT w, ID2D1StrokeStyle *s) override { geom_core *k = core_of<geom_core>(g, CORE_GEOM); if (!k) { c->fail(E_INVALIDARG); return; } path p; k->get(p, xf()); c->line(p, q, w, s); }
    void M(FillGeometry)(ID2D1Geometry *g, ID2D1Brush *q, ID2D1Brush *o) override { geom_core *k = core_of<geom_core>(g, CORE_GEOM); if (!k) { c->fail(E_INVALIDARG); return; } path p; const bool w = k->get(p, xf()); c->shape(p, w, q, o); }
    void M(FillMesh)(ID2D1Mesh *g, ID2D1Brush *q) override { mesh *k = core_of<mesh>(g, CORE_MESH); if (k) c->triangles(k, q); else c->fail(E_INVALIDARG); }
    void M(FillOpacityMask)(ID2D1Bitmap *b, ID2D1Brush *q, D2D1_OPACITY_MASK_CONTENT, const D2D1_RECT_F *d, const D2D1_RECT_F *s) override { if (q) c->picture(core_of<bitmap>(b, CORE_BITMAP), d, 1, 1, s, q); else c->fail(E_INVALIDARG); }
    void M(DrawBitmap)(ID2D1Bitmap *b, const D2D1_RECT_F *d, FLOAT op, D2D1_BITMAP_INTERPOLATION_MODE i, const D2D1_RECT_F *s) override { c->picture(core_of<bitmap>(b, CORE_BITMAP), d, op, i, s, NULL); }
    void M(DrawText)(const WCHAR *t, UINT n, IDWriteTextFormat *f, const D2D1_RECT_F *r, ID2D1Brush *q, D2D1_DRAW_TEXT_OPTIONS o, DWRITE_MEASURING_MODE mm) override
    {
        IDWriteFactory *w = writing(); IDWriteTextLayout *l = NULL; if (!c->can()) return;
        const float wd = r->right > r->left ? r->right - r->left : 0, ht = r->bottom > r->top ? r->bottom - r->top : 0;
        HRESULT h = !w ? E_FAIL : mm == DWRITE_MEASURING_MODE_NATURAL ? w->CreateTextLayout(t, n, f, wd, ht, &l) : w->CreateGdiCompatibleTextLayout(t, n, f, wd, ht, c->dy / 96, (const DWRITE_MATRIX *)&c->m, mm == DWRITE_MEASURING_MODE_GDI_NATURAL, &l);
        if (FAILED(h)) { c->fail(h); return; }
        c->text({ r->left, r->top }, l, q, o); l->Release();
    }
    void M(DrawTextLayout)(D2D1_POINT_2F p, IDWriteTextLayout *l, ID2D1Brush *q, D2D1_DRAW_TEXT_OPTIONS o) override { c->text(V(p), l, q, o); }
    void M(DrawGlyphRun)(D2D1_POINT_2F p, const DWRITE_GLYPH_RUN *r, ID2D1Brush *q, DWRITE_MEASURING_MODE) override { c->run(V(p), r, q); }
    /* state */
    void M(SetTransform)(const D2D1_MATRIX_3X2_F *t) override { c->m = X(t); }
    void M(GetTransform)(D2D1_MATRIX_3X2_F *t) const override { X(c->m, t); }
    void M(SetAntialiasMode)(D2D1_ANTIALIAS_MODE a) override { c->aa = a; }
    D2D1_ANTIALIAS_MODE M(GetAntialiasMode)() const override { return c->aa; }
    void M(SetTextAntialiasMode)(D2D1_TEXT_ANTIALIAS_MODE a) override { c->ta = a; }
    D2D1_TEXT_ANTIALIAS_MODE M(GetTextAntialiasMode)() const override { return c->ta; }
    void M(SetTextRenderingParams)(IDWriteRenderingParams *p) override { put_in(c->params, p); }
    void M(GetTextRenderingParams)(IDWriteRenderingParams **o) const override { *o = held(c->params); }
    void M(SetTags)(D2D1_TAG a, D2D1_TAG b) override { c->t1 = a; c->t2 = b; }
    void M(GetTags)(D2D1_TAG *a, D2D1_TAG *b) const override { if (a) *a = c->t1; if (b) *b = c->t2; }
    void M(PushLayer)(const D2D1_LAYER_PARAMETERS *q, ID2D1Layer *) override { D2D1_LAYER_PARAMETERS1 p; memset(&p, 0, sizeof p); p.contentBounds = q->contentBounds; p.geometricMask = q->geometricMask; p.maskAntialiasMode = q->maskAntialiasMode; p.maskTransform = q->maskTransform; p.opacity = q->opacity; p.opacityBrush = q->opacityBrush; c->push_layer(p); }
    void M(PopLayer)() override { c->pop_layer(); }
    HRESULT M(Flush)(D2D1_TAG *a, D2D1_TAG *b) override { return c->flush(a, b); }
    void M(SaveDrawingState)(ID2D1DrawingStateBlock *b) const override { stateblock *s = static_cast<stateblock *>(b); s->d.antialiasMode = c->aa; s->d.textAntialiasMode = c->ta; s->d.tag1 = c->t1; s->d.tag2 = c->t2; X(c->m, &s->d.transform); s->d.primitiveBlend = c->mix; s->d.unitMode = c->unit; put_in(s->p, c->params); }
    void M(RestoreDrawingState)(ID2D1DrawingStateBlock *b) override { stateblock *s = static_cast<stateblock *>(b); c->aa = s->d.antialiasMode; c->ta = s->d.textAntialiasMode; c->t1 = s->d.tag1; c->t2 = s->d.tag2; c->m = X(&s->d.transform); c->mix = s->d.primitiveBlend; c->unit = s->d.unitMode; put_in(c->params, s->p); }
    void M(PushAxisAlignedClip)(const D2D1_RECT_F *r, D2D1_ANTIALIAS_MODE a) override { c->push_clip(B(*r), a == D2D1_ANTIALIAS_MODE_PER_PRIMITIVE); }
    void M(PopAxisAlignedClip)() override { c->pop_clip(); }
    void M(Clear)(const D2D1_COLOR_F *q) override { c->clear(q); }
    void M(BeginDraw)() override { c->begin(); }
    HRESULT M(EndDraw)(D2D1_TAG *a, D2D1_TAG *b) override { return c->end(a, b); }
    D2D1_PIXEL_FORMAT *M(GetPixelFormat)(D2D1_PIXEL_FORMAT *o) const override { *o = c->pf; return o; }
    void M(SetDpi)(FLOAT x, FLOAT y) override { if (x == 0 && y == 0) x = y = sys_dpi(); if (x > 0 && y > 0) { c->dx = x; c->dy = y; } }
    void M(GetDpi)(FLOAT *x, FLOAT *y) const override { *x = c->dx; *y = c->dy; }
    D2D1_SIZE_F *M(GetSize)(D2D1_SIZE_F *o) const override { o->width = c->st ? (float)c->st->s.w * 96 / c->dx : 0; o->height = c->st ? (float)c->st->s.h * 96 / c->dy : 0; return o; }
    D2D1_SIZE_U *M(GetPixelSize)(D2D1_SIZE_U *o) const override { o->width = c->st ? (UINT32)c->st->s.w : 0; o->height = c->st ? (UINT32)c->st->s.h : 0; return o; }
    UINT32 M(GetMaximumBitmapSize)() const override { return MAXSIDE; }
    WINBOOL M(IsSupported)(const D2D1_RENDER_TARGET_PROPERTIES *p) const override { return p->type != D2D1_RENDER_TARGET_TYPE_HARDWARE && (p->pixelFormat.format == DXGI_FORMAT_UNKNOWN || fmt_kind(p->pixelFormat.format)); }
};

/* ---- the device context, on its own or as another face of a render target ---- */
struct device;
static ULONG device_ref(device *d);
static ULONG device_unref(device *d);
static ID2D1Device *device_if(device *d);
struct gdi_face;
struct context : rt<ID2D1DeviceContext> {
    device *dev; IUnknown *outer; D2D1_RENDERING_CONTROLS rc = { D2D1_BUFFER_PRECISION_8BPC_UNORM, { 512, 512 } }; gdi_face *gd = NULL;
    context(canvas *q, device *d, IUnknown *o) : rt(q, !o), dev(d), outer(o) { if (d) device_ref(d); }
    ~context();
    ULONG M(AddRef)() override { return outer ? outer->AddRef() : rt::AddRef(); }
    ULONG M(Release)() override { return outer ? outer->Release() : rt::Release(); }
    HRESULT M(QueryInterface)(REFIID r, void **o) override { return outer ? outer->QueryInterface(r, o) : rt::QueryInterface(r, o); }
    void *is(REFIID r) override;
    using rt::CreateBitmap; using rt::CreateBitmapFromWicBitmap; using rt::CreateGradientStopCollection; using rt::CreateBitmapBrush; using rt::DrawGlyphRun; using rt::DrawBitmap; using rt::PushLayer; using rt::FillOpacityMask;
    static D2D1_BITMAP_PROPERTIES old(const D2D1_BITMAP_PROPERTIES1 *p) { D2D1_BITMAP_PROPERTIES q = { p->pixelFormat, p->dpiX, p->dpiY }; return q; }
    HRESULT M(CreateBitmap)(D2D1_SIZE_U s, const void *p, UINT32 pitch, const D2D1_BITMAP_PROPERTIES1 *q, ID2D1Bitmap1 **o) override { if (!o) return E_INVALIDARG; const D2D1_BITMAP_PROPERTIES r = q ? old(q) : D2D1_BITMAP_PROPERTIES(); bitmap *b; const HRESULT h = pic_new(c, s, p, pitch, q ? &r : NULL, q ? q->bitmapOptions : D2D1_BITMAP_OPTIONS_NONE, &b); *o = b; return h; }
    HRESULT M(CreateBitmapFromWicBitmap)(IWICBitmapSource *s, const D2D1_BITMAP_PROPERTIES1 *q, ID2D1Bitmap1 **o) override { if (!o) return E_INVALIDARG; const D2D1_BITMAP_PROPERTIES r = q ? old(q) : D2D1_BITMAP_PROPERTIES(); bitmap *b = NULL; const HRESULT h = pic_from_wic(c, s, q ? &r : NULL, q ? q->bitmapOptions : D2D1_BITMAP_OPTIONS_NONE, &b); *o = b; return h; }
    HRESULT M(CreateColorContext)(D2D1_COLOR_SPACE, const BYTE *, UINT32, ID2D1ColorContext **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateColorContextFromFilename)(PCWSTR, ID2D1ColorContext **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateColorContextFromWicColorContext)(IWICColorContext *, ID2D1ColorContext **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateBitmapFromDxgiSurface)(IDXGISurface *s, const D2D1_BITMAP_PROPERTIES1 *q, ID2D1Bitmap1 **o) override { if (!o || !s) return E_INVALIDARG; const D2D1_BITMAP_PROPERTIES r = q ? old(q) : D2D1_BITMAP_PROPERTIES(); bitmap *b = NULL; const HRESULT h = pic_from_surface(c, s, q ? &r : NULL, q ? q->bitmapOptions : D2D1_BITMAP_OPTIONS_TARGET, &b); *o = b; return h; }
    HRESULT M(CreateEffect)(REFCLSID, ID2D1Effect **o) override { *o = NULL; return D2DERR_EFFECT_IS_NOT_REGISTERED_; }
    static const HRESULT D2DERR_EFFECT_IS_NOT_REGISTERED_ = (HRESULT)0x88990028;
    HRESULT M(CreateGradientStopCollection)(const D2D1_GRADIENT_STOP *v, UINT32 n, D2D1_COLOR_SPACE a, D2D1_COLOR_SPACE b, D2D1_BUFFER_PRECISION p, D2D1_EXTEND_MODE e, D2D1_COLOR_INTERPOLATION_MODE m, ID2D1GradientStopCollection1 **o) override { stops *s; const HRESULT h = ramp(v, n, a == D2D1_COLOR_SPACE_SCRGB ? D2D1_GAMMA_1_0 : D2D1_GAMMA_2_2, e, a, b, p, m, &s); *o = s; return h; }
    HRESULT M(CreateImageBrush)(ID2D1Image *i, const D2D1_IMAGE_BRUSH_PROPERTIES *p, const D2D1_BRUSH_PROPERTIES *q, ID2D1ImageBrush **o) override { return p ? give(NEW imgbrush(c->fac, core_of<bitmap>(i, CORE_BITMAP), *p, q), o) : E_INVALIDARG; }
    HRESULT M(CreateBitmapBrush)(ID2D1Bitmap *b, const D2D1_BITMAP_BRUSH_PROPERTIES1 *p, const D2D1_BRUSH_PROPERTIES *q, ID2D1BitmapBrush1 **o) override { return give(NEW picbrush(c->fac, core_of<bitmap>(b, CORE_BITMAP), p, q), o); }
    HRESULT M(CreateCommandList)(ID2D1CommandList **o) override { *o = NULL; return E_NOTIMPL; }
    WINBOOL M(IsDxgiFormatSupported)(DXGI_FORMAT f) const override { return fmt_kind(f) != 0; }
    WINBOOL M(IsBufferPrecisionSupported)(D2D1_BUFFER_PRECISION p) const override { return p == D2D1_BUFFER_PRECISION_8BPC_UNORM; }
    HRESULT M(GetImageLocalBounds)(ID2D1Image *i, D2D1_RECT_F *o) const override { bitmap *b = core_of<bitmap>(i, CORE_BITMAP); if (!b) return E_INVALIDARG; const D2D1_SIZE_F s = static_cast<ID2D1Bitmap *>(b)->GetSize(); o->left = o->top = 0; o->right = s.width; o->bottom = s.height; return S_OK; }
    HRESULT M(GetImageWorldBounds)(ID2D1Image *i, D2D1_RECT_F *o) const override { const HRESULT h = GetImageLocalBounds(i, o); if (SUCCEEDED(h)) *o = R(map_box(c->m, B(*o))); return h; }
    HRESULT M(GetGlyphRunWorldBounds)(D2D1_POINT_2F a, const DWRITE_GLYPH_RUN *r, DWRITE_MEASURING_MODE, D2D1_RECT_F *o) const override { path p; if (!r || !r->fontFace) return E_INVALIDARG; if (!glyphs::outline(r->fontFace, r->fontEmSize, r->glyphIndices, r->glyphAdvances, r->glyphOffsets, r->glyphCount, r->isSideways, r->bidiLevel & 1, p)) return E_FAIL; xf t; t.e = a.x; t.f = a.y; *o = R(p.bounds(t * c->m)); return S_OK; }
    void M(GetDevice)(ID2D1Device **o) const override { *o = NULL; if (dev) { device_ref(dev); *o = device_if(dev); } }
    void M(SetTarget)(ID2D1Image *i) override { bitmap *b = core_of<bitmap>(i, CORE_BITMAP); if (b && !(b->opt & D2D1_BITMAP_OPTIONS_TARGET)) { c->fail(D2DERR_INVALID_TARGET_); return; } c->target(b ? b->st : NULL, b); if (b) c->pf = b->pf; }      /* the DPI stay as the program set them */
    static const HRESULT D2DERR_INVALID_TARGET_ = (HRESULT)0x88990024;
    void M(GetTarget)(ID2D1Image **o) const override { *o = held(c->image); }
    void M(SetRenderingControls)(const D2D1_RENDERING_CONTROLS *p) override { rc = *p; }
    void M(GetRenderingControls)(D2D1_RENDERING_CONTROLS *p) const override { *p = rc; }
    void M(SetPrimitiveBlend)(D2D1_PRIMITIVE_BLEND b) override { c->mix = b; }
    D2D1_PRIMITIVE_BLEND M(GetPrimitiveBlend)() const override { return c->mix; }
    void M(SetUnitMode)(D2D1_UNIT_MODE u) override { c->unit = u; }
    D2D1_UNIT_MODE M(GetUnitMode)() const override { return c->unit; }
    void M(DrawGlyphRun)(D2D1_POINT_2F p, const DWRITE_GLYPH_RUN *r, const DWRITE_GLYPH_RUN_DESCRIPTION *, ID2D1Brush *q, DWRITE_MEASURING_MODE) override { c->run(V(p), r, q); }
    void M(DrawImage)(ID2D1Image *i, const D2D1_POINT_2F *at, const D2D1_RECT_F *r, D2D1_INTERPOLATION_MODE im, D2D1_COMPOSITE_MODE cm) override
    {
        bitmap *b = core_of<bitmap>(i, CORE_BITMAP); if (!b) { c->fail(E_INVALIDARG); return; }
        const D2D1_SIZE_F s = static_cast<ID2D1Bitmap *>(b)->GetSize(); const float x = at ? at->x : 0, y = at ? at->y : 0; const D2D1_RECT_F d = { x, y, x + (r ? r->right - r->left : s.width), y + (r ? r->bottom - r->top : s.height) };
        c->picture(b, &d, 1, im, r, NULL, cm == D2D1_COMPOSITE_MODE_SOURCE_OVER ? -1 : (int)cm);
    }
    void M(DrawGdiMetafile)(ID2D1GdiMetafile *, const D2D1_POINT_2F *) override { c->fail(E_NOTIMPL); }
    void M(DrawBitmap)(ID2D1Bitmap *b, const D2D1_RECT_F *d, FLOAT op, D2D1_INTERPOLATION_MODE i, const D2D1_RECT_F *s, const D2D1_MATRIX_4X4_F *) override { c->picture(core_of<bitmap>(b, CORE_BITMAP), d, op, i, s, NULL); }      /* no perspective */
    void M(PushLayer)(const D2D1_LAYER_PARAMETERS1 *p, ID2D1Layer *) override { c->push_layer(*p); }
    HRESULT M(InvalidateEffectInputRectangle)(ID2D1Effect *, UINT32, const D2D1_RECT_F *) override { return E_NOTIMPL; }
    HRESULT M(GetEffectInvalidRectangleCount)(ID2D1Effect *, UINT32 *n) override { *n = 0; return E_NOTIMPL; }
    HRESULT M(GetEffectInvalidRectangles)(ID2D1Effect *, D2D1_RECT_F *, UINT32) override { return E_NOTIMPL; }
    HRESULT M(GetEffectRequiredInputRectangles)(ID2D1Effect *, const D2D1_RECT_F *, const D2D1_EFFECT_INPUT_DESCRIPTION *, D2D1_RECT_F *, UINT32) override { return E_NOTIMPL; }
    void M(FillOpacityMask)(ID2D1Bitmap *b, ID2D1Brush *q, const D2D1_RECT_F *d, const D2D1_RECT_F *s) override { if (q) c->picture(core_of<bitmap>(b, CORE_BITMAP), d, 1, 1, s, q); else c->fail(E_INVALIDARG); }
};

/* GDI on a target between BeginDraw and EndDraw: a copy of it as a DIB, put back by ReleaseDC */
struct gdi_face : ID2D1GdiInteropRenderTarget {
    canvas *c; IUnknown *outer; store *t;
    virtual ~gdi_face() { if (t) t->unref(); }
    ULONG M(AddRef)() override { return outer->AddRef(); }
    ULONG M(Release)() override { return outer->Release(); }
    HRESULT M(QueryInterface)(REFIID r, void **o) override { return outer->QueryInterface(r, o); }
    HRESULT M(GetDC)(D2D1_DC_INITIALIZE_MODE k, HDC *o) override
    {
        if (!o) return E_INVALIDARG;
        *o = NULL; if (t || !c->drawing || !c->st || !c->locked) return D2DERR_WRONG_STATE;
        if (c->stack.n) return D2DERR_RENDER_TARGET_HAS_LAYER_OR_CLIPRECT;
        if (!(t = store::make_dib((UINT)c->cur.w, (UINT)c->cur.h))) return E_OUTOFMEMORY;
        if (k == D2D1_DC_INITIALIZE_MODE_COPY) for (int y = 0; y < c->cur.h; y++) memcpy(t->s.px + (size_t)y * (size_t)t->s.stride, c->cur.px + (size_t)y * (size_t)c->cur.stride, (size_t)c->cur.w * 4);
        *o = t->dc;
        return S_OK;
    }
    HRESULT M(ReleaseDC)(const RECT *u) override
    {
        if (!t) return D2DERR_WRONG_STATE;
        GdiFlush();
        irect r = { 0, 0, t->s.w, t->s.h }; if (u) r = meet(r, irect{ u->left, u->top, u->right, u->bottom });
        if (!r.none() && c->cur.px) for (int y = r.t; y < r.b; y++) { const UINT32 *s = t->s.px + (size_t)y * (size_t)t->s.stride; UINT32 *d = c->cur.px + (size_t)y * (size_t)c->cur.stride; const bool op = c->pf.alphaMode == D2D1_ALPHA_MODE_IGNORE; for (int x = r.l; x < r.r; x++) d[x] = op ? s[x] | 0xFF000000u : s[x]; }
        t->unref(); t = NULL;
        return S_OK;
    }
};
/* a target that also answers for ID2D1DeviceContext and GDI */
template <class I> struct full : rt<I> {
    context *cx = NULL; gdi_face *gd = NULL;
    full(canvas *q) : rt<I>(q, true) {}
    ~full() { if (cx) { delete cx; } delete gd; }
    void *is(REFIID r) override
    {
        if (r == __uuidof(ID2D1DeviceContext)) { if (!cx) cx = NEW context(this->c, NULL, static_cast<I *>(this)); return cx; }
        if (r == __uuidof(ID2D1GdiInteropRenderTarget)) { if (!gd && (gd = NEW gdi_face)) { gd->c = this->c; gd->outer = static_cast<I *>(this); } return static_cast<ID2D1GdiInteropRenderTarget *>(gd); }
        return rt<I>::is(r);
    }
};
context::~context() { delete gd; if (dev) device_unref(dev); }
void *context::is(REFIID r)
{
    if (r == __uuidof(ID2D1GdiInteropRenderTarget)) { gdi_face *g = NEW gdi_face; if (!g) return NULL; g->c = c; g->outer = this; if (gd) delete g; else gd = g; return static_cast<ID2D1GdiInteropRenderTarget *>(gd); }
    return rt::is(r);
}

struct bmptarget : full<ID2D1BitmapRenderTarget> {
    bmptarget(canvas *q) : full(q) {}
    HRESULT M(GetBitmap)(ID2D1Bitmap **o) override { return give(NEW bitmap(c->fac, c->st, c->pf, c->dx, c->dy, D2D1_BITMAP_OPTIONS_NONE), o); }
};
static HRESULT make_compatible(canvas *c, const D2D1_SIZE_F *s, const D2D1_SIZE_U *p, const D2D1_PIXEL_FORMAT *f, ID2D1BitmapRenderTarget **o)
{
    *o = NULL; canvas *n = NEW canvas(c->fac); if (!n) return E_OUTOFMEMORY;
    const float w0 = c->st ? (float)c->st->s.w * 96 / c->dx : 0, h0 = c->st ? (float)c->st->s.h * 96 / c->dy : 0;
    D2D1_SIZE_F d = { w0, h0 }; D2D1_SIZE_U q;
    if (p) { q = *p; if (s) d = *s; else { d.width = (float)q.width * 96 / c->dx; d.height = (float)q.height * 96 / c->dy; } }
    else { if (s) d = *s; q.width = (UINT32)ceilf(d.width * c->dx / 96 - 1e-3f); q.height = (UINT32)ceilf(d.height * c->dy / 96 - 1e-3f); }
    if (!q.width) q.width = 1;
    if (!q.height) q.height = 1;
    if (f && f->format != DXGI_FORMAT_UNKNOWN) { if (!fmt_kind(f->format)) { delete n; return D2DERR_UNSUPPORTED_PIXEL_FORMAT; } n->pf.format = f->format; }
    if (f && f->alphaMode != D2D1_ALPHA_MODE_UNKNOWN) n->pf.alphaMode = f->alphaMode;
    store *st = store::make(q.width, q.height); if (!st) { delete n; return q.width > MAXSIDE || q.height > MAXSIDE ? D2DERR_MAX_TEXTURE_SIZE_EXCEEDED : E_OUTOFMEMORY; }
    if (s && d.width > 0 && d.height > 0) { n->dx = (float)q.width * 96 / d.width; n->dy = (float)q.height * 96 / d.height; } else { n->dx = c->dx; n->dy = c->dy; }
    n->target(st, NULL); st->unref();
    bmptarget *t = NEW bmptarget(n); if (!t) delete n;
    return give(t, o);
}
static HRESULT pic_from_wic(canvas *c, IWICBitmapSource *s, const D2D1_BITMAP_PROPERTIES *p, D2D1_BITMAP_OPTIONS opt, bitmap **o)
{
    GUID g; UINT w, h; double x = 96, y = 96; D2D1_BITMAP_PROPERTIES q = { { DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED }, 0, 0 }; HRESULT e;
    *o = NULL; if (!s) return E_INVALIDARG;
    if (FAILED(e = s->GetPixelFormat(&g)) || FAILED(e = s->GetSize(&w, &h))) return e;
    if (g == GUID_WICPixelFormat32bppBGR) q.pixelFormat.alphaMode = D2D1_ALPHA_MODE_IGNORE; else if (g == GUID_WICPixelFormat32bppPRGBA) q.pixelFormat.format = DXGI_FORMAT_R8G8B8A8_UNORM; else if (g == GUID_WICPixelFormat8bppAlpha) q.pixelFormat.format = DXGI_FORMAT_A8_UNORM; else if (g != GUID_WICPixelFormat32bppPBGRA) return D2DERR_UNSUPPORTED_PIXEL_FORMAT;
    if (p && p->pixelFormat.format != DXGI_FORMAT_UNKNOWN && fmt_kind(p->pixelFormat.format) != fmt_kind(q.pixelFormat.format)) return D2DERR_UNSUPPORTED_PIXEL_FORMAT;
    if (p && p->pixelFormat.alphaMode != D2D1_ALPHA_MODE_UNKNOWN) q.pixelFormat.alphaMode = p->pixelFormat.alphaMode;
    if (p) { q.dpiX = p->dpiX; q.dpiY = p->dpiY; } else if (SUCCEEDED(s->GetResolution(&x, &y))) { q.dpiX = 96; q.dpiY = 96; }
    const UINT row = (w * (q.pixelFormat.format == DXGI_FORMAT_A8_UNORM ? 1 : 4) + 3) & ~3u; if (!w || !h || w > MAXSIDE || h > MAXSIDE || (UINT64)row * h > 0x7FFFFFFF) return D2DERR_EXCEEDS_MAX_BITMAP_SIZE;
    BYTE *b = (BYTE *)malloc((size_t)row * h); if (!b) return E_OUTOFMEMORY;
    if (SUCCEEDED(e = s->CopyPixels(NULL, row, row * h, b))) { const D2D1_SIZE_U z = { w, h }; e = pic_new(c, z, b, row, &q, opt, o); }
    free(b);
    return e;
}
static HRESULT pic_from_surface(canvas *c, IDXGISurface *s, const D2D1_BITMAP_PROPERTIES *p, D2D1_BITMAP_OPTIONS opt, bitmap **o)
{
    DXGI_SURFACE_DESC d; const HRESULT h = s->GetDesc(&d); *o = NULL; if (FAILED(h)) return h;
    if (!fmt_kind(d.Format)) return D2DERR_UNSUPPORTED_PIXEL_FORMAT;
    store *st = NEW store; if (!st) return E_OUTOFMEMORY;
    st->dx = held(s); st->s = { NULL, (int)d.Width, (int)d.Height, (int)d.Width }; st->kind = fmt_kind(d.Format); D2D1_PIXEL_FORMAT f = { d.Format, p && p->pixelFormat.alphaMode != D2D1_ALPHA_MODE_UNKNOWN ? p->pixelFormat.alphaMode : D2D1_ALPHA_MODE_PREMULTIPLIED }; st->opaque = f.alphaMode == D2D1_ALPHA_MODE_IGNORE;
    *o = NEW bitmap(c->fac, st, f, p ? p->dpiX : 96, p ? p->dpiY : 96, opt); st->unref();
    return *o ? S_OK : E_OUTOFMEMORY;
}
HRESULT bitmap::CopyFromRenderTarget(const D2D1_POINT_2U *p, ID2D1RenderTarget *t, const D2D1_RECT_U *r) { canvas *c = core_of<canvas>(t, CORE_TARGET); return c && c->st ? from(c->st, p, r) : E_INVALIDARG; }

struct plaintarget : full<ID2D1RenderTarget> { plaintarget(canvas *q) : full(q) {} };      /* on a WIC bitmap or a DXGI surface */
struct wintarget : full<ID2D1HwndRenderTarget>, shower {
    HWND w; D2D1_PRESENT_OPTIONS po;
    wintarget(canvas *q, HWND h, D2D1_PRESENT_OPTIONS o) : full(q), w(h), po(o) { q->show = this; }
    void after() override { if (c->st && c->st->dc) { const HDC dc = GetDC(w); if (dc) { BitBlt(dc, 0, 0, c->st->s.w, c->st->s.h, c->st->dc, 0, 0, SRCCOPY); ReleaseDC(w, dc); } } }
    D2D1_WINDOW_STATE M(CheckWindowState)() override { return IsWindow(w) && IsWindowVisible(w) && !IsIconic(w) ? D2D1_WINDOW_STATE_NONE : D2D1_WINDOW_STATE_OCCLUDED; }
    HRESULT M(Resize)(const D2D1_SIZE_U *s) override
    {
        if (!s) return E_INVALIDARG;
        if (s->width > MAXSIDE || s->height > MAXSIDE) return D2DERR_MAX_TEXTURE_SIZE_EXCEEDED;
        store *n = store::make_dib(s->width ? s->width : 1, s->height ? s->height : 1); if (!n) return E_OUTOFMEMORY;
        c->target(n, NULL); n->unref();
        return S_OK;
    }
    HWND M(GetHwnd)() const override { return w; }
};
struct dctarget : full<ID2D1DCRenderTarget>, shower {
    HDC dc = NULL; RECT r;
    dctarget(canvas *q) : full(q) { q->show = this; }
    HRESULT M(BindDC)(const HDC d, const RECT *q) override
    {
        if (!d || !q || q->right < q->left || q->bottom < q->top) return E_INVALIDARG;
        if (c->drawing) return D2DERR_WRONG_STATE;
        const UINT w = q->right > q->left ? (UINT)(q->right - q->left) : 1, h = q->bottom > q->top ? (UINT)(q->bottom - q->top) : 1; if (w > MAXSIDE || h > MAXSIDE) return D2DERR_MAX_TEXTURE_SIZE_EXCEEDED;
        if (!c->st || c->st->s.w != (int)w || c->st->s.h != (int)h) { store *n = store::make_dib(w, h); if (!n) return E_OUTOFMEMORY; c->target(n, NULL); n->unref(); }
        dc = d; r = *q;
        return S_OK;
    }
    void before() override { if (dc) { BitBlt(c->st->dc, 0, 0, c->st->s.w, c->st->s.h, dc, r.left, r.top, SRCCOPY); GdiFlush(); for (int i = 0; i < c->st->s.w * c->st->s.h; i++) c->st->s.px[i] |= 0xFF000000u; } }      /* it draws on what the DC shows */
    void after() override { if (dc) BitBlt(dc, r.left, r.top, c->st->s.w, c->st->s.h, c->st->dc, 0, 0, SRCCOPY); }
    void M(BeginDraw)() override { c->begin(); if (!dc) c->fail(D2DERR_WRONG_STATE); }
};

/* ==== the device =========================================================== */
struct device : res<ID2D1Device> {
    IDXGIDevice *d; UINT64 mem = 64 << 20;
    device(factory *f, IDXGIDevice *q) : res(f), d(held(q)) {}
    ~device() { let_go(d); }
    void *is(REFIID r) override { return r == __uuidof(ID2D1Resource) || r == __uuidof(ID2D1Device) ? this : NULL; }
    HRESULT M(CreateDeviceContext)(D2D1_DEVICE_CONTEXT_OPTIONS, ID2D1DeviceContext **o) override { if (!o) return E_INVALIDARG; *o = NULL; canvas *c = NEW canvas(fac); if (!c) return E_OUTOFMEMORY; context *x = NEW context(c, this, NULL); if (!x) delete c; return give(x, o); }
    using ID2D1Device::CreatePrintControl;
    HRESULT M(CreatePrintControl)(IWICImagingFactory *, IPrintDocumentPackageTarget *, const D2D1_PRINT_CONTROL_PROPERTIES *, ID2D1PrintControl **o) override { *o = NULL; return E_NOTIMPL; }
    void M(SetMaximumTextureMemory)(UINT64 n) override { mem = n; }
    UINT64 M(GetMaximumTextureMemory)() const override { return mem; }
    void M(ClearResources)(UINT32) override { if (g_glyphs) { EnterCriticalSection(&g_glyphs->cs); g_glyphs->drop(); LeaveCriticalSection(&g_glyphs->cs); } }
};
static ULONG device_ref(device *d) { return d->AddRef(); }
static ULONG device_unref(device *d) { return d->Release(); }
static ID2D1Device *device_if(device *d) { return d; }

/* ==== the factory ========================================================== */
struct factory : com<ID2D1Factory1> {
    bool multi; CRITICAL_SECTION cs;
    struct mt_face : ID2D1Multithread {
        factory *f;
        virtual ~mt_face() {}
        ULONG M(AddRef)() override { return f->AddRef(); }
        ULONG M(Release)() override { return f->Release(); }
        HRESULT M(QueryInterface)(REFIID r, void **o) override { return f->QueryInterface(r, o); }
        WINBOOL M(GetMultithreadProtected)() const override { return f->multi; }
        void M(Enter)() override { if (f->multi) EnterCriticalSection(&f->cs); }
        void M(Leave)() override { if (f->multi) LeaveCriticalSection(&f->cs); }
    } mt;
    factory(bool m) : multi(m) { InitializeCriticalSection(&cs); mt.f = this; }
    ~factory() { DeleteCriticalSection(&cs); }
    void *is(REFIID r) override { return r == __uuidof(ID2D1Multithread) ? (void *)static_cast<ID2D1Multithread *>(&mt) : r == __uuidof(ID2D1Factory) || r == __uuidof(ID2D1Factory1) ? this : NULL; }
    HRESULT M(ReloadSystemMetrics)() override { return S_OK; }
    void M(GetDesktopDpi)(FLOAT *x, FLOAT *y) override { *x = *y = sys_dpi(); }
    using ID2D1Factory1::CreateRectangleGeometry; using ID2D1Factory1::CreateRoundedRectangleGeometry; using ID2D1Factory1::CreateEllipseGeometry; using ID2D1Factory1::CreateTransformedGeometry; using ID2D1Factory1::CreateStrokeStyle; using ID2D1Factory1::CreateDrawingStateBlock;
    HRESULT M(CreateRectangleGeometry)(const D2D1_RECT_F *r, ID2D1RectangleGeometry **o) override { return r && o ? give(NEW rectgeom(this, *r), o) : E_INVALIDARG; }
    HRESULT M(CreateRoundedRectangleGeometry)(const D2D1_ROUNDED_RECT *r, ID2D1RoundedRectangleGeometry **o) override { return r && o ? give(NEW roundgeom(this, *r), o) : E_INVALIDARG; }
    HRESULT M(CreateEllipseGeometry)(const D2D1_ELLIPSE *e, ID2D1EllipseGeometry **o) override { return e && o ? give(NEW ellgeom(this, *e), o) : E_INVALIDARG; }
    HRESULT M(CreateGeometryGroup)(D2D1_FILL_MODE m, ID2D1Geometry **g, UINT n, ID2D1GeometryGroup **o) override { return (g || !n) && o ? give(NEW groupgeom(this, m, g, n), o) : E_INVALIDARG; }
    HRESULT M(CreateTransformedGeometry)(ID2D1Geometry *g, const D2D1_MATRIX_3X2_F *t, ID2D1TransformedGeometry **o) override { return g && o ? give(NEW movedgeom(this, g, X(t)), o) : E_INVALIDARG; }
    HRESULT M(CreatePathGeometry)(ID2D1PathGeometry **o) override { return o ? give(NEW pathgeom(this), o) : E_INVALIDARG; }
    HRESULT M(CreatePathGeometry)(ID2D1PathGeometry1 **o) override { return o ? give(NEW pathgeom(this), o) : E_INVALIDARG; }
    HRESULT style(const D2D1_STROKE_STYLE_PROPERTIES1 *p, const FLOAT *d, UINT32 n, strokestyle **o)
    {
        *o = NULL; if (!p || (p->dashStyle == D2D1_DASH_STYLE_CUSTOM) != (n > 0) || (n && !d)) return E_INVALIDARG;
        for (UINT32 i = 0; i < n; i++) if (!(d[i] >= 0)) return E_INVALIDARG;
        strokestyle *s = NEW strokestyle(this, *p); if (!s) return E_OUTOFMEMORY;
        if (n) { if (!(s->d = (float *)malloc(4 * n))) { s->Release(); return E_OUTOFMEMORY; } memcpy(s->d, d, 4 * n); s->n = n; }
        *o = s;
        return S_OK;
    }
    HRESULT M(CreateStrokeStyle)(const D2D1_STROKE_STYLE_PROPERTIES *p, const FLOAT *d, UINT n, ID2D1StrokeStyle **o) override { if (!p || !o) return E_INVALIDARG; D2D1_STROKE_STYLE_PROPERTIES1 q; memset(&q, 0, sizeof q); memcpy(&q, p, sizeof *p); strokestyle *s; const HRESULT h = style(&q, d, n, &s); *o = s; return h; }
    HRESULT M(CreateStrokeStyle)(const D2D1_STROKE_STYLE_PROPERTIES1 *p, const FLOAT *d, UINT32 n, ID2D1StrokeStyle1 **o) override { if (!p || !o) return E_INVALIDARG; strokestyle *s; const HRESULT h = style(p, d, n, &s); *o = s; return h; }
    HRESULT M(CreateDrawingStateBlock)(const D2D1_DRAWING_STATE_DESCRIPTION *d, IDWriteRenderingParams *p, ID2D1DrawingStateBlock **o) override { D2D1_DRAWING_STATE_DESCRIPTION1 q; if (d) { memset(&q, 0, sizeof q); memcpy(&q, d, sizeof *d); } return give(NEW stateblock(this, d ? &q : NULL, p), o); }
    HRESULT M(CreateDrawingStateBlock)(const D2D1_DRAWING_STATE_DESCRIPTION1 *d, IDWriteRenderingParams *p, ID2D1DrawingStateBlock1 **o) override { return give(NEW stateblock(this, d, p), o); }

    /* the settings that all render targets share; dflt: the alpha mode if the program names none */
    HRESULT start(const D2D1_RENDER_TARGET_PROPERTIES *p, D2D1_ALPHA_MODE dflt, canvas **o)
    {
        *o = NULL;
        if (p && ((p->pixelFormat.format != DXGI_FORMAT_UNKNOWN && !fmt_kind(p->pixelFormat.format)) || p->pixelFormat.alphaMode == D2D1_ALPHA_MODE_STRAIGHT)) return D2DERR_UNSUPPORTED_PIXEL_FORMAT;
        if (p && p->minLevel > D2D1_FEATURE_LEVEL_10) return D2DERR_NO_HARDWARE_DEVICE;
        canvas *c = NEW canvas(this); if (!c) return E_OUTOFMEMORY;
        c->pf.alphaMode = p && p->pixelFormat.alphaMode != D2D1_ALPHA_MODE_UNKNOWN ? p->pixelFormat.alphaMode : dflt; if (p && p->pixelFormat.format != DXGI_FORMAT_UNKNOWN) c->pf.format = p->pixelFormat.format;
        c->dx = c->dy = sys_dpi(); if (p && p->dpiX > 0 && p->dpiY > 0) { c->dx = p->dpiX; c->dy = p->dpiY; }
        *o = c;
        return S_OK;
    }
    using ID2D1Factory1::CreateWicBitmapRenderTarget; using ID2D1Factory1::CreateHwndRenderTarget; using ID2D1Factory1::CreateDxgiSurfaceRenderTarget;
    HRESULT M(CreateWicBitmapRenderTarget)(IWICBitmap *b, const D2D1_RENDER_TARGET_PROPERTIES *p, ID2D1RenderTarget **o) override
    {
        GUID g; UINT w, h; canvas *c; if (!b || !o) return E_INVALIDARG; *o = NULL; HRESULT e;
        if (FAILED(e = b->GetPixelFormat(&g)) || FAILED(e = b->GetSize(&w, &h))) return e;
        const int k = g == GUID_WICPixelFormat32bppPBGRA ? 1 : g == GUID_WICPixelFormat32bppBGR ? 4 : g == GUID_WICPixelFormat32bppPRGBA ? 2 : g == GUID_WICPixelFormat8bppAlpha ? 3 : 0;
        if (!k) return D2DERR_UNSUPPORTED_PIXEL_FORMAT;
        if (FAILED(e = start(p, k == 4 ? D2D1_ALPHA_MODE_IGNORE : D2D1_ALPHA_MODE_PREMULTIPLIED, &c))) return e;
        if (!p || p->pixelFormat.format == DXGI_FORMAT_UNKNOWN) c->pf.format = k == 2 ? DXGI_FORMAT_R8G8B8A8_UNORM : k == 3 ? DXGI_FORMAT_A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        store *s = NEW store; if (!s) { delete c; return E_OUTOFMEMORY; }
        s->wic = held(b); s->kind = k; s->s = { NULL, (int)w, (int)h, (int)w }; c->target(s, NULL); s->unref();
        plaintarget *t = NEW plaintarget(c); if (!t) delete c;
        return give(t, o);
    }
    HRESULT M(CreateHwndRenderTarget)(const D2D1_RENDER_TARGET_PROPERTIES *p, const D2D1_HWND_RENDER_TARGET_PROPERTIES *q, ID2D1HwndRenderTarget **o) override
    {
        canvas *c; if (!q || !o) return E_INVALIDARG;
        *o = NULL; if (!IsWindow(q->hwnd)) return E_INVALIDARG;
        HRESULT h = start(p, D2D1_ALPHA_MODE_IGNORE, &c); if (FAILED(h)) return h;
        D2D1_SIZE_U s = q->pixelSize; if (!s.width && !s.height) { RECT r; GetClientRect(q->hwnd, &r); s.width = (UINT32)r.right; s.height = (UINT32)r.bottom; }
        wintarget *t = NEW wintarget(c, q->hwnd, q->presentOptions); if (!t) { delete c; return E_OUTOFMEMORY; }
        if (FAILED(h = static_cast<wintarget *>(t)->Resize(&s))) t->Release(); else *o = t;
        return h;
    }
    HRESULT M(CreateDxgiSurfaceRenderTarget)(IDXGISurface *s, const D2D1_RENDER_TARGET_PROPERTIES *p, ID2D1RenderTarget **o) override
    {
        canvas *c; bitmap *b; if (!s || !o) return E_INVALIDARG;
        *o = NULL; HRESULT h = start(p, D2D1_ALPHA_MODE_PREMULTIPLIED, &c); if (FAILED(h)) return h;
        const D2D1_BITMAP_PROPERTIES q = { c->pf, c->dx, c->dy }; if (FAILED(h = pic_from_surface(c, s, &q, D2D1_BITMAP_OPTIONS_TARGET, &b))) { delete c; return h; }
        c->pf = b->pf; c->target(b->st, NULL); b->Release();
        plaintarget *t = NEW plaintarget(c); if (!t) delete c;
        return give(t, o);
    }
    HRESULT M(CreateDCRenderTarget)(const D2D1_RENDER_TARGET_PROPERTIES *p, ID2D1DCRenderTarget **o) override { canvas *c; if (!p || !o) return E_INVALIDARG; *o = NULL; const HRESULT h = start(p, D2D1_ALPHA_MODE_IGNORE, &c); if (FAILED(h)) return h; dctarget *t = NEW dctarget(c); if (!t) delete c; return give(t, o); }
    HRESULT M(CreateDevice)(IDXGIDevice *d, ID2D1Device **o) override { return d && o ? give(NEW device(this, d), o) : E_INVALIDARG; }
    HRESULT M(CreateGdiMetafile)(IStream *, ID2D1GdiMetafile **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(RegisterEffectFromStream)(REFCLSID, IStream *, const D2D1_PROPERTY_BINDING *, UINT32, const PD2D1_EFFECT_FACTORY) override { return E_NOTIMPL; }
    HRESULT M(RegisterEffectFromString)(REFCLSID, PCWSTR, const D2D1_PROPERTY_BINDING *, UINT32, const PD2D1_EFFECT_FACTORY) override { return E_NOTIMPL; }
    HRESULT M(UnregisterEffect)(REFCLSID) override { return context::D2DERR_EFFECT_IS_NOT_REGISTERED_; }
    HRESULT M(GetRegisteredEffects)(CLSID *, UINT32, UINT32 *a, UINT32 *b) const override { if (a) *a = 0; if (b) *b = 0; return S_OK; }
    HRESULT M(GetEffectProperties)(REFCLSID, ID2D1Properties **o) const override { *o = NULL; return context::D2DERR_EFFECT_IS_NOT_REGISTERED_; }
};
static ULONG factory_ref(factory *f) { return f->AddRef(); }
static ULONG factory_unref(factory *f) { return f->Release(); }
static ID2D1Factory *factory_if(factory *f) { return f; }

/* ==== the DLL ============================================================== */
extern "C" HRESULT WINAPI D2D1CreateFactory(D2D1_FACTORY_TYPE type, REFIID iid, const D2D1_FACTORY_OPTIONS *, void **o)
{
    if (!o) return E_INVALIDARG;
    *o = NULL; if (type != D2D1_FACTORY_TYPE_SINGLE_THREADED && type != D2D1_FACTORY_TYPE_MULTI_THREADED) return E_INVALIDARG;
    factory *f = NEW factory(type == D2D1_FACTORY_TYPE_MULTI_THREADED); if (!f) return E_OUTOFMEMORY;
    const HRESULT h = f->QueryInterface(iid, o); f->Release();
    return h;
}
extern "C" HRESULT WINAPI D2D1CreateDevice(IDXGIDevice *d, const D2D1_CREATION_PROPERTIES *p, ID2D1Device **o)
{
    if (!d || !o) return E_INVALIDARG;
    *o = NULL; factory *f = NEW factory(p && p->threadingMode == D2D1_THREADING_MODE_MULTI_THREADED); if (!f) return E_OUTOFMEMORY;
    const HRESULT h = f->CreateDevice(d, o); f->Release();
    return h;
}
extern "C" HRESULT WINAPI D2D1CreateDeviceContext(IDXGISurface *s, const D2D1_CREATION_PROPERTIES *p, ID2D1DeviceContext **o)
{
    IDXGIDevice *d = NULL; ID2D1Device *v = NULL; ID2D1Bitmap1 *b = NULL; if (!s || !o) return E_INVALIDARG;
    *o = NULL; HRESULT h = s->GetDevice(__uuidof(IDXGIDevice), (void **)&d);
    if (SUCCEEDED(h)) { h = D2D1CreateDevice(d, p, &v); d->Release(); }
    if (SUCCEEDED(h)) { h = v->CreateDeviceContext(p ? p->options : D2D1_DEVICE_CONTEXT_OPTIONS_NONE, o); v->Release(); }
    if (SUCCEEDED(h)) { if (SUCCEEDED(h = (*o)->CreateBitmapFromDxgiSurface(s, (const D2D1_BITMAP_PROPERTIES1 *)NULL, &b))) { (*o)->SetTarget(b); b->Release(); } else { (*o)->Release(); *o = NULL; } }
    return h;
}
extern "C" void WINAPI D2D1MakeRotateMatrix(FLOAT angle, D2D1_POINT_2F c, D2D1_MATRIX_3X2_F *o)
{ const double a = angle * 3.14159265358979323846 / 180; xf m; m.a = m.d = (float)cos(a); m.b = (float)sin(a); m.c = -m.b; m.e = c.x - c.x * m.a - c.y * m.c; m.f = c.y - c.x * m.b - c.y * m.d; X(m, o); }
extern "C" void WINAPI D2D1MakeSkewMatrix(FLOAT ax, FLOAT ay, D2D1_POINT_2F c, D2D1_MATRIX_3X2_F *o)
{ xf m; m.b = (float)tan(ay * 3.14159265358979323846 / 180); m.c = (float)tan(ax * 3.14159265358979323846 / 180); m.e = -c.y * m.c; m.f = -c.x * m.b; X(m, o); }
extern "C" WINBOOL WINAPI D2D1IsMatrixInvertible(const D2D1_MATRIX_3X2_F *m) { return m && X(m).det() != 0; }
extern "C" WINBOOL WINAPI D2D1InvertMatrix(D2D1_MATRIX_3X2_F *m) { bool ok = false; if (!m) return FALSE; const xf r = X(m).inverse(&ok); if (ok) X(r, m); return ok; }
extern "C" void WINAPI D2D1SinCos(FLOAT a, FLOAT *s, FLOAT *c) { if (s) *s = sinf(a); if (c) *c = cosf(a); }
extern "C" FLOAT WINAPI D2D1Tan(FLOAT a) { return tanf(a); }
extern "C" FLOAT WINAPI D2D1Vec3Length(FLOAT x, FLOAT y, FLOAT z) { return sqrtf(x * x + y * y + z * z); }
extern "C" FLOAT WINAPI D2D1ComputeMaximumScaleFactor(const D2D1_MATRIX_3X2_F *p) { const xf m = X(p); const float s = m.a * m.a + m.b * m.b + m.c * m.c + m.d * m.d, d = m.det(), q = s * s - 4 * d * d; return sqrtf((s + sqrtf(q > 0 ? q : 0)) / 2); }
extern "C" D2D1_COLOR_F *WINAPI D2D1ConvertColorSpace(D2D1_COLOR_F *o, D2D1_COLOR_SPACE a, D2D1_COLOR_SPACE b, const D2D1_COLOR_F *c)
{ *o = *c; if (a == D2D1_COLOR_SPACE_SRGB && b == D2D1_COLOR_SPACE_SCRGB) { o->r = stops::lin(c->r); o->g = stops::lin(c->g); o->b = stops::lin(c->b); } else if (a == D2D1_COLOR_SPACE_SCRGB && b == D2D1_COLOR_SPACE_SRGB) { o->r = stops::gam(c->r); o->g = stops::gam(c->g); o->b = stops::gam(c->b); } return o; }

extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD why, LPVOID) { if (why == DLL_PROCESS_ATTACH) g_glyphs = NEW glyphs; return TRUE; }
