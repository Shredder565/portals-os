/*
 * resource.h - Direct2D's device-independent and drawing objects: pixels, bitmaps, gradients, brushes, stroke styles, geometries, meshes, layers.
 */
#pragma once

static inline v2 V(D2D1_POINT_2F p) { return { p.x, p.y }; }
static inline D2D1_POINT_2F P(v2 p) { return { p.x, p.y }; }
static inline box B(const D2D1_RECT_F &r) { return { r.left, r.top, r.right, r.bottom }; }
static inline D2D1_RECT_F R(box b) { return { b.l, b.t, b.r, b.b }; }
static inline xf X(const D2D1_MATRIX_3X2_F *m) { xf r; if (m) memcpy((void *)&r, m, sizeof r); return r; }
static inline void X(const xf &m, D2D1_MATRIX_3X2_F *o) { memcpy(o, &m, sizeof m); }
static inline box ordered(box b) { if (b.l > b.r) { const float t = b.l; b.l = b.r; b.r = t; } if (b.t > b.b) { const float t = b.t; b.t = b.b; b.b = t; } return b; }

/* our own objects behind the interfaces that programs hand us: QueryInterface with these ids gives the core, not an interface */
static const GUID CORE_BRUSH = { 0x7d1c5a10, 0x02d2, 0x4d2d, { 0x8b, 0x1f, 0x70, 0x6f, 0x72, 0x74, 0x61, 0x01 } }, CORE_GEOM = { 0x7d1c5a10, 0x02d2, 0x4d2d, { 0x8b, 0x1f, 0x70, 0x6f, 0x72, 0x74, 0x61, 0x02 } },
    CORE_BITMAP = { 0x7d1c5a10, 0x02d2, 0x4d2d, { 0x8b, 0x1f, 0x70, 0x6f, 0x72, 0x74, 0x61, 0x03 } }, CORE_MESH = { 0x7d1c5a10, 0x02d2, 0x4d2d, { 0x8b, 0x1f, 0x70, 0x6f, 0x72, 0x74, 0x61, 0x04 } }, CORE_TARGET = { 0x7d1c5a10, 0x02d2, 0x4d2d, { 0x8b, 0x1f, 0x70, 0x6f, 0x72, 0x74, 0x61, 0x05 } };
/* the core; its object must stay referenced by somebody else (the caller holds the interface) */
template <class T> static T *core_of(IUnknown *u, const GUID &id) { void *p = NULL; if (!u || FAILED(u->QueryInterface(id, &p))) return NULL; u->Release(); return (T *)p; }

struct factory;
static ULONG factory_ref(factory *f);
static ULONG factory_unref(factory *f);
static ID2D1Factory *factory_if(factory *f);
template <class I> struct res : com<I> {                     /* everything made by a factory keeps it alive */
    factory *fac;
    res(factory *f) : fac(f) { factory_ref(f); }
    ~res() { factory_unref(fac); }
    void M(GetFactory)(ID2D1Factory **o) const override { factory_ref(fac); *o = factory_if(fac); }
};

/* ==== pixels =============================================================== */
static int fmt_kind(DXGI_FORMAT f)                            /* 1 BGRA, 2 RGBA, 3 alpha alone, 4 BGRX; 0 no */
{
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 1;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return 2;
    case DXGI_FORMAT_A8_UNORM: return 3;
    case DXGI_FORMAT_B8G8R8X8_UNORM: return 4;
    default: return 0;
    }
}
/* n pixels of a program's format to ours and back */
static void from_fmt(int k, bool opaque, const BYTE *s, UINT32 *d, UINT n)
{
    if (k == 3) { for (UINT i = 0; i < n; i++) d[i] = (UINT32)s[i] * 0x01000000u; return; }
    memcpy(d, s, (size_t)n * 4);
    if (k == 2) for (UINT i = 0; i < n; i++) d[i] = swap_rb(d[i]);
    if (opaque || k == 4) for (UINT i = 0; i < n; i++) d[i] |= 0xFF000000u;
}
static void to_fmt(int k, const UINT32 *s, BYTE *d, UINT n)
{
    if (k == 3) for (UINT i = 0; i < n; i++) d[i] = (BYTE)(s[i] >> 24);
    else if (k == 2) for (UINT i = 0; i < n; i++) { const UINT32 v = swap_rb(s[i]); memcpy(d + 4 * i, &v, 4); }
    else memcpy(d, s, (size_t)n * 4);
}
#define MAXSIDE 16384
/* A picture as 32-bit premultiplied BGRA. It may belong to a DXGI surface or a WIC bitmap: then px is only there between lock and unlock. */
struct store {
    LONG refs = 1; surf s = { NULL, 0, 0, 0 }; int kind = 1; bool opaque = false; UINT32 *mem = NULL;
    IDXGISurface *dx = NULL; IWICBitmap *wic = NULL; IWICBitmapLock *wl = NULL; int locks = 0; BYTE *raw = NULL; UINT pitch = 0; CRITICAL_SECTION cs;
    HDC dc = NULL; HBITMAP dib = NULL; HGDIOBJ old = NULL;    /* a picture that GDI can draw */
    store() { InitializeCriticalSection(&cs); }
    ~store() { free(mem); if (dib) { SelectObject(dc, old); DeleteObject(dib); } if (dc) DeleteDC(dc); let_go(wl); let_go(wic); let_go(dx); DeleteCriticalSection(&cs); }
    void ref() { InterlockedIncrement(&refs); }
    void unref() { if (!InterlockedDecrement(&refs)) delete this; }
    static store *make(UINT w, UINT h) { if (!w || !h || w > MAXSIDE || h > MAXSIDE) return NULL; store *q = NEW store; if (!q) return NULL; q->s = { NULL, (int)w, (int)h, (int)w }; q->s.px = q->mem = (UINT32 *)calloc((size_t)w * h, 4); if (!q->mem) { q->unref(); return NULL; } return q; }
    static store *make_dib(UINT w, UINT h)
    {
        store *q = NEW store; if (!q) return NULL;
        BITMAPINFO bi; memset(&bi, 0, sizeof bi); bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = (LONG)w; bi.bmiHeader.biHeight = -(LONG)h; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        void *p = NULL; q->dc = CreateCompatibleDC(NULL); q->dib = q->dc ? CreateDIBSection(q->dc, &bi, DIB_RGB_COLORS, &p, NULL, 0) : NULL;
        if (!q->dib) { q->unref(); return NULL; }
        q->old = SelectObject(q->dc, q->dib); q->s = { (UINT32 *)p, (int)w, (int)h, (int)w };
        return q;
    }
    bool lock()
    {
        EnterCriticalSection(&cs);
        bool ok = true;
        if (!locks && (dx || wic)) {
            if (dx) { DXGI_MAPPED_RECT m; ok = SUCCEEDED(dx->Map(&m, DXGI_MAP_READ | DXGI_MAP_WRITE)); raw = m.pBits; pitch = (UINT)m.Pitch; }
            else { UINT z; ok = SUCCEEDED(wic->Lock(NULL, WICBitmapLockRead | WICBitmapLockWrite, &wl)); if (ok) { wl->GetStride(&pitch); wl->GetDataPointer(&z, &raw); } }
            if (ok && (kind == 1 || kind == 4) && !(pitch & 3) && !((UINT_PTR)raw & 3)) { s.px = (UINT32 *)raw; s.stride = (int)(pitch / 4); }
            else if (ok) { if (!mem) mem = (UINT32 *)malloc((size_t)s.w * (size_t)s.h * 4); if (mem) { s.px = mem; s.stride = s.w; for (int y = 0; y < s.h; y++) from_fmt(kind, opaque, raw + (size_t)y * pitch, mem + (size_t)y * (size_t)s.w, (UINT)s.w); } else { end(); ok = false; } }
        }
        if (ok) locks++;
        LeaveCriticalSection(&cs);
        return ok;
    }
    void end() { if (dx) dx->Unmap(); else let_go(wl); raw = NULL; s.px = NULL; }
    void unlock()
    {
        EnterCriticalSection(&cs);
        if (!--locks && (dx || wic)) { if (s.px == mem) for (int y = 0; y < s.h; y++) to_fmt(kind, mem + (size_t)y * (size_t)s.w, raw + (size_t)y * pitch, (UINT)s.w); end(); }
        LeaveCriticalSection(&cs);
    }
};

/* ==== bitmaps ============================================================== */
struct bitmap : res<ID2D1Bitmap1> {
    store *st; D2D1_PIXEL_FORMAT pf; float dx, dy; D2D1_BITMAP_OPTIONS opt; BYTE *copy = NULL; bool mapped = false;
    bitmap(factory *f, store *s, D2D1_PIXEL_FORMAT p, float x, float y, D2D1_BITMAP_OPTIONS o) : res(f), st(s), pf(p), dx(x > 0 ? x : 96), dy(y > 0 ? y : 96), opt(o) { s->ref(); }
    ~bitmap() { st->unref(); free(copy); }
    void *is(REFIID r) override { return r == CORE_BITMAP || r == __uuidof(ID2D1Resource) || r == __uuidof(ID2D1Image) || r == __uuidof(ID2D1Bitmap) || r == __uuidof(ID2D1Bitmap1) ? this : NULL; }
    D2D1_SIZE_F *M(GetSize)(D2D1_SIZE_F *o) const override { o->width = (float)st->s.w * 96 / dx; o->height = (float)st->s.h * 96 / dy; return o; }
    D2D1_SIZE_U *M(GetPixelSize)(D2D1_SIZE_U *o) const override { o->width = (UINT32)st->s.w; o->height = (UINT32)st->s.h; return o; }
    D2D1_PIXEL_FORMAT *M(GetPixelFormat)(D2D1_PIXEL_FORMAT *o) const override { *o = pf; return o; }
    void M(GetDpi)(FLOAT *x, FLOAT *y) const override { *x = dx; *y = dy; }
    bool fits(const D2D1_POINT_2U *p, const D2D1_RECT_U *r, int w, int h, irect &a, int &x, int &y) const      /* a: the rectangle in the other picture */
    {
        a = r ? irect{ (int)r->left, (int)r->top, (int)r->right, (int)r->bottom } : irect{ 0, 0, w, h }; x = p ? (int)p->x : 0; y = p ? (int)p->y : 0;
        return a.l >= 0 && a.t >= 0 && a.l <= a.r && a.t <= a.b && a.r <= w && a.b <= h && x >= 0 && y >= 0 && x <= st->s.w && y <= st->s.h && a.r - a.l <= st->s.w - x && a.b - a.t <= st->s.h - y;
    }
    HRESULT from(store *o, const D2D1_POINT_2U *p, const D2D1_RECT_U *r)
    {
        irect a; int x, y;
        if (!fits(p, r, o->s.w, o->s.h, a, x, y)) return E_INVALIDARG;
        if (!o->lock()) return E_FAIL;
        if (!st->lock()) { o->unlock(); return E_FAIL; }
        const int n = a.b - a.t; for (int k = 0; k < n; k++) { const int i = o == st && y > a.t ? n - 1 - k : k; memmove(st->s.px + (size_t)(y + i) * (size_t)st->s.stride + x, o->s.px + (size_t)(a.t + i) * (size_t)o->s.stride + a.l, (size_t)(a.r - a.l) * 4); }
        st->unlock(); o->unlock();
        return S_OK;
    }
    HRESULT M(CopyFromBitmap)(const D2D1_POINT_2U *p, ID2D1Bitmap *b, const D2D1_RECT_U *r) override { bitmap *q = core_of<bitmap>(b, CORE_BITMAP); return q ? from(q->st, p, r) : E_INVALIDARG; }
    HRESULT M(CopyFromRenderTarget)(const D2D1_POINT_2U *p, ID2D1RenderTarget *t, const D2D1_RECT_U *r) override;
    HRESULT M(CopyFromMemory)(const D2D1_RECT_U *r, const void *p, UINT32 pitch) override
    {
        irect a = r ? irect{ (int)r->left, (int)r->top, (int)r->right, (int)r->bottom } : irect{ 0, 0, st->s.w, st->s.h };
        if (!p || a.l < 0 || a.t < 0 || a.r > st->s.w || a.b > st->s.h) return E_INVALIDARG;
        if (a.none()) return S_OK;
        if (!st->lock()) return E_FAIL;
        for (int y = a.t; y < a.b; y++) from_fmt(fmt_kind(pf.format), pf.alphaMode == D2D1_ALPHA_MODE_IGNORE, (const BYTE *)p + (size_t)(y - a.t) * pitch, st->s.px + (size_t)y * (size_t)st->s.stride + a.l, (UINT)(a.r - a.l));
        st->unlock();
        return S_OK;
    }
    void M(GetColorContext)(ID2D1ColorContext **o) const override { *o = NULL; }
    D2D1_BITMAP_OPTIONS M(GetOptions)() const override { return opt; }
    HRESULT M(GetSurface)(IDXGISurface **o) const override { *o = held(st->dx); return st->dx ? S_OK : D2DERR_INVALID_CALL; }
    HRESULT M(Map)(D2D1_MAP_OPTIONS, D2D1_MAPPED_RECT *m) override
    {
        if (!(opt & D2D1_BITMAP_OPTIONS_CPU_READ) || mapped || !m) return m ? D2DERR_INVALID_CALL : E_INVALIDARG;
        const int k = fmt_kind(pf.format); const UINT p = ((UINT)st->s.w * (k == 3 ? 1 : 4) + 3) & ~3u;
        if (!copy && !(copy = (BYTE *)malloc((size_t)p * (size_t)st->s.h))) return E_OUTOFMEMORY;
        if (!st->lock()) return E_FAIL;
        for (int y = 0; y < st->s.h; y++) to_fmt(k, st->s.px + (size_t)y * (size_t)st->s.stride, copy + (size_t)y * p, (UINT)st->s.w);
        st->unlock(); m->bits = copy; m->pitch = p; mapped = true;
        return S_OK;
    }
    HRESULT M(Unmap)() override { if (!mapped) return D2DERR_INVALID_CALL; mapped = false; return S_OK; }
};

/* ==== gradients and brushes ================================================ */
struct stops : res<ID2D1GradientStopCollection1> {
    D2D1_GRADIENT_STOP *v; UINT32 n; D2D1_GAMMA gamma; D2D1_EXTEND_MODE ext; D2D1_COLOR_SPACE a, b; D2D1_BUFFER_PRECISION prec; D2D1_COLOR_INTERPOLATION_MODE mode; UINT32 ramp[1024];
    stops(factory *f) : res(f) {}
    ~stops() { free(v); }
    void *is(REFIID r) override { return r == __uuidof(ID2D1Resource) || r == __uuidof(ID2D1GradientStopCollection) || r == __uuidof(ID2D1GradientStopCollection1) ? this : NULL; }
    static float lin(float v) { return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f); }
    static float gam(float v) { return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1 / 2.4f) - 0.055f; }
    HRESULT init(const D2D1_GRADIENT_STOP *s, UINT32 k)
    {
        if (!s || !k || !(v = (D2D1_GRADIENT_STOP *)malloc(sizeof *v * (k + 1)))) return s && k ? E_OUTOFMEMORY : E_INVALIDARG;
        n = k; memcpy(v, s, sizeof *v * k);
        D2D1_GRADIENT_STOP *q = (D2D1_GRADIENT_STOP *)malloc(sizeof *q * k); if (!q) return E_OUTOFMEMORY;
        for (UINT32 i = 0; i < k; i++) { UINT32 j = i; for (; j && q[j - 1].position > s[i].position; j--) q[j] = q[j - 1]; q[j] = s[i]; }       /* in order, equal ones as given */
        const bool pm = mode == D2D1_COLOR_INTERPOLATION_MODE_PREMULTIPLIED, li = gamma == D2D1_GAMMA_1_0; UINT32 at = 0;
        for (int i = 0; i < 1024; i++) {
            const float t = (float)i / 1023;
            while (at + 1 < k && q[at + 1].position <= t) at++;
            D2D1_COLOR_F c = q[at].color;
            if (at + 1 < k && t > q[at].position) {
                const D2D1_COLOR_F d = q[at + 1].color; const float w = (t - q[at].position) / (q[at + 1].position - q[at].position), wa = pm ? c.a : 1, wb = pm ? d.a : 1, al = c.a + (d.a - c.a) * w, z = pm && al > 0 ? 1 / al : 1;
                #define MIX(e) { const float x = (li ? lin(c.e) : c.e) * wa, y = (li ? lin(d.e) : d.e) * wb, m = (x + (y - x) * w) * z; r.e = li ? gam(m) : m; }
                D2D1_COLOR_F r; r.a = al; MIX(r) MIX(g) MIX(b) c = r;
                #undef MIX
            }
            ramp[i] = pack(c.r, c.g, c.b, c.a);
        }
        free(q);
        return S_OK;
    }
    UINT32 M(GetGradientStopCount)() const override { return n; }
    void M(GetGradientStops)(D2D1_GRADIENT_STOP *o, UINT k) const override { for (UINT i = 0; i < k && i < n; i++) o[i] = v[i]; }
    D2D1_GAMMA M(GetColorInterpolationGamma)() const override { return gamma; }
    D2D1_EXTEND_MODE M(GetExtendMode)() const override { return ext; }
    void M(GetGradientStops1)(D2D1_GRADIENT_STOP *o, UINT32 k) const override { GetGradientStops(o, k); }
    D2D1_COLOR_SPACE M(GetPreInterpolationSpace)() const override { return a; }
    D2D1_COLOR_SPACE M(GetPostInterpolationSpace)() const override { return b; }
    D2D1_BUFFER_PRECISION M(GetBufferPrecision)() const override { return prec; }
    D2D1_COLOR_INTERPOLATION_MODE M(GetColorInterpolationMode)() const override { return mode; }
};

struct brush_core {
    float op = 1; xf m;
    void look(const D2D1_BRUSH_PROPERTIES *p) { if (p) { op = p->opacity; m = X(&p->transform); } }
    /* what to paint with; world: the program's coordinates to pixels. lk: a picture that the caller must unlock afterwards. False: nothing to paint */
    virtual bool ready(paint &p, const xf &world, store *&lk) = 0;
    int alpha() const { return op >= 1 ? 255 : op > 0 ? (int)(op * 255 + 0.5f) : 0; }
    bool space(paint &p, const xf &first, const xf &world) const { bool ok; p.inv = (first * m * world).inverse(&ok); return ok; }
};
template <class I> struct brush : res<I>, brush_core {
    brush(factory *f, const D2D1_BRUSH_PROPERTIES *p) : res<I>(f) { look(p); }
    void *is(REFIID r) override { return r == CORE_BRUSH ? (void *)static_cast<brush_core *>(this) : r == __uuidof(ID2D1Resource) || r == __uuidof(ID2D1Brush) || r == __uuidof(I) ? static_cast<I *>(this) : NULL; }
    using I::SetTransform;
    void M(SetOpacity)(FLOAT o) override { op = o; }
    void M(SetTransform)(const D2D1_MATRIX_3X2_F *t) override { m = X(t); }
    FLOAT M(GetOpacity)() const override { return op; }
    void M(GetTransform)(D2D1_MATRIX_3X2_F *t) const override { X(m, t); }
};
struct solid : brush<ID2D1SolidColorBrush> {
    D2D1_COLOR_F c;
    solid(factory *f, const D2D1_COLOR_F &q, const D2D1_BRUSH_PROPERTIES *p) : brush(f, p), c(q) {}
    using ID2D1SolidColorBrush::SetColor;
    void M(SetColor)(const D2D1_COLOR_F *q) override { c = *q; }
    D2D1_COLOR_F *M(GetColor)(D2D1_COLOR_F *o) const override { *o = c; return o; }
    bool ready(paint &p, const xf &, store *&) override { p.kind = PAINT_SOLID; p.color = pack(c.r, c.g, c.b, c.a * (op < 0 ? 0 : op > 1 ? 1 : op)); return true; }
};
struct linear : brush<ID2D1LinearGradientBrush> {
    v2 a, b; stops *s;
    linear(factory *f, const D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES &q, stops *t, const D2D1_BRUSH_PROPERTIES *p) : brush(f, p), a(V(q.startPoint)), b(V(q.endPoint)), s(held(t)) {}
    ~linear() { s->Release(); }
    void M(SetStartPoint)(D2D1_POINT_2F p) override { a = V(p); }
    void M(SetEndPoint)(D2D1_POINT_2F p) override { b = V(p); }
    D2D1_POINT_2F *M(GetStartPoint)(D2D1_POINT_2F *o) const override { *o = P(a); return o; }
    D2D1_POINT_2F *M(GetEndPoint)(D2D1_POINT_2F *o) const override { *o = P(b); return o; }
    void M(GetGradientStopCollection)(ID2D1GradientStopCollection **o) const override { *o = held(s); }
    bool ready(paint &p, const xf &w, store *&) override { p.kind = PAINT_LINEAR; p.p0 = a; p.p1 = b; p.ramp = s->ramp; p.ext = s->ext; p.alpha = alpha(); return space(p, xf(), w); }
};
struct radial : brush<ID2D1RadialGradientBrush> {
    v2 c, o; float rx, ry; stops *s;
    radial(factory *f, const D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES &q, stops *t, const D2D1_BRUSH_PROPERTIES *p) : brush(f, p), c(V(q.center)), o(V(q.gradientOriginOffset)), rx(q.radiusX), ry(q.radiusY), s(held(t)) {}
    ~radial() { s->Release(); }
    void M(SetCenter)(D2D1_POINT_2F p) override { c = V(p); }
    void M(SetGradientOriginOffset)(D2D1_POINT_2F p) override { o = V(p); }
    void M(SetRadiusX)(FLOAT r) override { rx = r; }
    void M(SetRadiusY)(FLOAT r) override { ry = r; }
    D2D1_POINT_2F *M(GetCenter)(D2D1_POINT_2F *q) const override { *q = P(c); return q; }
    D2D1_POINT_2F *M(GetGradientOriginOffset)(D2D1_POINT_2F *q) const override { *q = P(o); return q; }
    FLOAT M(GetRadiusX)() const override { return rx; }
    FLOAT M(GetRadiusY)() const override { return ry; }
    void M(GetGradientStopCollection)(ID2D1GradientStopCollection **q) const override { *q = held(s); }
    bool ready(paint &p, const xf &w, store *&) override
    {
        p.kind = PAINT_RADIAL; p.ramp = s->ramp; p.ext = s->ext; p.alpha = alpha(); xf u; u.a = rx; u.d = ry; u.e = c.x; u.f = c.y;
        if (!space(p, u, w)) return false;
        p.fx = o.x / rx; p.fy = o.y / ry; const float l = sqrtf(p.fx * p.fx + p.fy * p.fy); if (l > 0.999f) { p.fx *= 0.999f / l; p.fy *= 0.999f / l; }       /* a focus outside: moved to the edge */
        return true;
    }
};
static bool image_paint(paint &p, bitmap *b, irect src, const xf &pixels, int mode)      /* pixels: the picture's pixels to the screen's */
{
    bool ok; p.kind = PAINT_IMAGE; p.im = b->st->s; p.src = meet(src, irect{ 0, 0, p.im.w, p.im.h }); p.smooth = mode != 0; p.inv = pixels.inverse(&ok);
    return ok && !p.src.none();
}
struct picbrush : brush<ID2D1BitmapBrush1> {
    bitmap *b; D2D1_EXTEND_MODE ex, ey; D2D1_INTERPOLATION_MODE im;
    picbrush(factory *f, bitmap *q, const D2D1_BITMAP_BRUSH_PROPERTIES1 *t, const D2D1_BRUSH_PROPERTIES *p) : brush(f, p), b(held(q)) { static const D2D1_BITMAP_BRUSH_PROPERTIES1 d = { D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_INTERPOLATION_MODE_LINEAR }; if (!t) t = &d; ex = t->extendModeX; ey = t->extendModeY; im = t->interpolationMode; }
    ~picbrush() { let_go(b); }
    void *is(REFIID r) override { return r == __uuidof(ID2D1BitmapBrush) ? static_cast<ID2D1BitmapBrush1 *>(this) : brush::is(r); }
    void M(SetExtendModeX)(D2D1_EXTEND_MODE e) override { ex = e; }
    void M(SetExtendModeY)(D2D1_EXTEND_MODE e) override { ey = e; }
    void M(SetInterpolationMode)(D2D1_BITMAP_INTERPOLATION_MODE i) override { im = (D2D1_INTERPOLATION_MODE)i; }
    void M(SetBitmap)(ID2D1Bitmap *q) override { put_in(b, core_of<bitmap>(q, CORE_BITMAP)); }
    D2D1_EXTEND_MODE M(GetExtendModeX)() const override { return ex; }
    D2D1_EXTEND_MODE M(GetExtendModeY)() const override { return ey; }
    D2D1_BITMAP_INTERPOLATION_MODE M(GetInterpolationMode)() const override { return im ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR; }
    void M(GetBitmap)(ID2D1Bitmap **o) const override { *o = held(b); }
    void M(SetInterpolationMode1)(D2D1_INTERPOLATION_MODE i) override { im = i; }
    D2D1_INTERPOLATION_MODE M(GetInterpolationMode1)() const override { return im; }
    bool ready(paint &p, const xf &w, store *&lk) override
    {
        if (!b || !b->st->lock()) return false;
        lk = b->st; xf d; d.a = 96 / b->dx; d.d = 96 / b->dy; p.ex = ex; p.ey = ey; p.alpha = alpha();
        return image_paint(p, b, { 0, 0, b->st->s.w, b->st->s.h }, d * m * w, im);
    }
};
struct imgbrush : brush<ID2D1ImageBrush> {
    bitmap *b; D2D1_IMAGE_BRUSH_PROPERTIES q;
    imgbrush(factory *f, bitmap *i, const D2D1_IMAGE_BRUSH_PROPERTIES &t, const D2D1_BRUSH_PROPERTIES *p) : brush(f, p), b(held(i)), q(t) {}
    ~imgbrush() { let_go(b); }
    void M(SetImage)(ID2D1Image *i) override { put_in(b, core_of<bitmap>(i, CORE_BITMAP)); }
    void M(SetExtendModeX)(D2D1_EXTEND_MODE e) override { q.extendModeX = e; }
    void M(SetExtendModeY)(D2D1_EXTEND_MODE e) override { q.extendModeY = e; }
    void M(SetInterpolationMode)(D2D1_INTERPOLATION_MODE i) override { q.interpolationMode = i; }
    void M(SetSourceRectangle)(const D2D1_RECT_F *r) override { q.sourceRectangle = *r; }
    void M(GetImage)(ID2D1Image **o) const override { *o = held(b); }
    D2D1_EXTEND_MODE M(GetExtendModeX)() const override { return q.extendModeX; }
    D2D1_EXTEND_MODE M(GetExtendModeY)() const override { return q.extendModeY; }
    D2D1_INTERPOLATION_MODE M(GetInterpolationMode)() const override { return q.interpolationMode; }
    void M(GetSourceRectangle)(D2D1_RECT_F *r) const override { *r = q.sourceRectangle; }
    bool ready(paint &p, const xf &w, store *&lk) override
    {
        if (!b || !b->st->lock()) return false;
        lk = b->st; const float kx = b->dx / 96, ky = b->dy / 96; const box s = B(q.sourceRectangle); xf d; d.a = 1 / kx; d.d = 1 / ky; d.e = -s.l; d.f = -s.t; p.ex = q.extendModeX; p.ey = q.extendModeY; p.alpha = alpha();
        return image_paint(p, b, outer({ s.l * kx, s.t * ky, s.r * kx, s.b * ky }), d * m * w, q.interpolationMode);
    }
};

/* ==== stroke styles ======================================================== */
struct strokestyle : res<ID2D1StrokeStyle1> {
    D2D1_STROKE_STYLE_PROPERTIES1 p; float *d = NULL; UINT32 n = 0;
    strokestyle(factory *f, const D2D1_STROKE_STYLE_PROPERTIES1 &q) : res(f), p(q) {}
    ~strokestyle() { free(d); }
    void *is(REFIID r) override { return r == __uuidof(ID2D1Resource) || r == __uuidof(ID2D1StrokeStyle) || r == __uuidof(ID2D1StrokeStyle1) ? this : NULL; }
    D2D1_CAP_STYLE M(GetStartCap)() const override { return p.startCap; }
    D2D1_CAP_STYLE M(GetEndCap)() const override { return p.endCap; }
    D2D1_CAP_STYLE M(GetDashCap)() const override { return p.dashCap; }
    FLOAT M(GetMiterLimit)() const override { return p.miterLimit; }
    D2D1_LINE_JOIN M(GetLineJoin)() const override { return p.lineJoin; }
    FLOAT M(GetDashOffset)() const override { return p.dashOffset; }
    D2D1_DASH_STYLE M(GetDashStyle)() const override { return p.dashStyle; }
    UINT32 M(GetDashesCount)() const override { return n; }
    void M(GetDashes)(FLOAT *o, UINT k) const override { for (UINT i = 0; i < k; i++) o[i] = i < n ? d[i] : 0; }
    D2D1_STROKE_TRANSFORM_TYPE M(GetStrokeTransformType)() const override { return p.transformType; }
};
static pen pen_of(float w, ID2D1StrokeStyle *s)
{
    static const float dash[] = { 2, 2 }, dot[] = { 0, 2 }, dd[] = { 2, 2, 0, 2 }, ddd[] = { 2, 2, 0, 2, 0, 2 };
    pen q; q.width = w;
    if (!s) return q;
    strokestyle *t = static_cast<strokestyle *>(s); q.start = t->p.startCap; q.end = t->p.endCap; q.dash = t->p.dashCap; q.join = t->p.lineJoin; q.miter = t->p.miterLimit; q.offset = t->p.dashOffset;
    switch (t->p.dashStyle) { case D2D1_DASH_STYLE_DASH: q.dashes = dash; q.nd = 2; break; case D2D1_DASH_STYLE_DOT: q.dashes = dot; q.nd = 2; break; case D2D1_DASH_STYLE_DASH_DOT: q.dashes = dd; q.nd = 4; break; case D2D1_DASH_STYLE_DASH_DOT_DOT: q.dashes = ddd; q.nd = 6; break; case D2D1_DASH_STYLE_CUSTOM: q.dashes = t->d; q.nd = (int)t->n; break; default: break; }
    return q;
}

/* ==== geometries =========================================================== */
struct geom_core {
    virtual bool get(path &p, const xf &m) = 0;              /* adds the figures to p and says how they are filled: true for winding */
};
static const float ROUGH = 0.25f;                            /* D2D1_DEFAULT_FLATTENING_TOLERANCE */
static float fine(float tol) { return tol > 0 && isfinite(tol) ? tol : ROUGH; }
/* the stroke of a path: the pen is transformed with it. m: the program's coordinates to the result's */
static void widen(const path &p, const pen &s, const xf &m, float tol, poly &o)
{
    const float k = m.scale(); poly q; const xf id;
    p.flatten(id, k > 0 ? tol / k : tol, q);
    const int from = o.v.n; stroke(q, s, k > 0 ? tol / k : tol, o);
    for (int i = from; i < o.v.n; i++) o.v[i].p = m(o.v[i].p);
}
static HRESULT feed(const path &p, bool winding, ID2D1SimplifiedGeometrySink *s, bool lines)        /* p into a program's sink */
{
    s->SetFillMode(winding ? D2D1_FILL_MODE_WINDING : D2D1_FILL_MODE_ALTERNATE); int fl = 0;
    for (int i = 0; i < p.f.n; i++) {
        const path::fig &f = p.f[i]; v2 c = f.start;
        s->BeginFigure(P(f.start), f.filled ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
        for (int j = 0; j < f.n; j++) {
            const path::seg &g = p.s[f.at + j];
            if (g.flags != fl) { fl = g.flags; s->SetSegmentFlags((D2D1_PATH_SEGMENT)fl); }
            if (!g.cubic) { const D2D1_POINT_2F q = P(g.p[2]); s->AddLines(&q, 1); }
            else if (!lines) { const D2D1_BEZIER_SEGMENT b = { P(g.p[0]), P(g.p[1]), P(g.p[2]) }; s->AddBeziers(&b, 1); }
            else { const int n = path::steps(c, g.p[0], g.p[1], g.p[2], ROUGH); for (int k = 1; k <= n; k++) { const D2D1_POINT_2F q = P(k < n ? path::on(c, g.p[0], g.p[1], g.p[2], (float)k / (float)n) : g.p[2]); s->AddLines(&q, 1); } }
            c = g.p[2];
        }
        s->EndFigure(f.closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    }
    return p.bad() ? E_OUTOFMEMORY : S_OK;
}
struct along { double len = 0, want = -1; v2 at = { 0, 0 }, dir = { 1, 0 }; int seg = 0, fig = 0; bool found = false; };      /* a walk along the lines of a path */
static void walk(const path &p, const xf &m, float tol, along &a)
{
    int seg = 0;
    for (int i = 0; i < p.f.n; i++) {
        const path::fig &f = p.f[i]; v2 c = m(f.start);
        if (!a.found && a.want == 0 && !i) a.at = c;
        for (int j = 0; j < f.n + (f.closed ? 1 : 0); j++) {
            path::seg g = j < f.n ? p.s[f.at + j] : path::seg{ 0, 0, { f.start, f.start, f.start } }; for (v2 &x : g.p) x = m(x);
            const v2 s = c; const int n = g.cubic ? path::steps(s, g.p[0], g.p[1], g.p[2], tol) : 1;
            for (int k = 1; k <= n; k++) {
                const v2 e = k < n ? path::on(s, g.p[0], g.p[1], g.p[2], (float)k / (float)n) : g.p[2]; const float l = len(e - c);
                if (l > 0 && !a.found && a.want >= 0) { a.dir = (e - c) * (1 / l); a.seg = j < f.n ? seg : seg - 1; a.fig = i; if (a.len + l >= a.want) { a.at = c + a.dir * (float)(a.want - a.len); a.found = true; } else a.at = e; }
                a.len += l; c = e;
            }
            if (j < f.n) seg++;
        }
    }
}
template <class I> struct geometry : res<I>, geom_core {
    geometry(factory *f) : res<I>(f) {}
    void *is(REFIID r) override { return r == CORE_GEOM ? (void *)static_cast<geom_core *>(this) : r == __uuidof(ID2D1Resource) || r == __uuidof(ID2D1Geometry) || r == __uuidof(I) ? static_cast<I *>(this) : NULL; }
    using I::GetBounds; using I::GetWidenedBounds; using I::StrokeContainsPoint; using I::FillContainsPoint; using I::CompareWithGeometry; using I::Simplify; using I::Tessellate; using I::CombineWithGeometry; using I::Outline;
    using I::ComputeArea; using I::ComputeLength; using I::ComputePointAtLength; using I::Widen;
    geom_core *me() const { return const_cast<geometry *>(this); }
    static HRESULT whole(box b, D2D1_RECT_F *o) { *o = R(b); return S_OK; }      /* nothing in it: infinite and inside out, as on Windows */
    HRESULT M(GetBounds)(const D2D1_MATRIX_3X2_F *t, D2D1_RECT_F *o) const override { if (!o) return E_INVALIDARG; path p; me()->get(p, xf()); return p.bad() ? E_OUTOFMEMORY : whole(p.bounds(X(t)), o); }
    HRESULT M(GetWidenedBounds)(FLOAT w, ID2D1StrokeStyle *s, const D2D1_MATRIX_3X2_F *t, FLOAT tol, D2D1_RECT_F *o) const override { if (!o) return E_INVALIDARG; path p; poly q; me()->get(p, xf()); widen(p, pen_of(w, s), X(t), fine(tol), q); return q.bad() || p.bad() ? E_OUTOFMEMORY : whole(q.bounds(), o); }
    HRESULT M(StrokeContainsPoint)(D2D1_POINT_2F a, FLOAT w, ID2D1StrokeStyle *s, const D2D1_MATRIX_3X2_F *t, FLOAT tol, WINBOOL *o) const override { if (!o) return E_INVALIDARG; path p; poly q; me()->get(p, xf()); widen(p, pen_of(w, s), X(t), fine(tol), q); *o = inside(q, true, V(a)); return q.bad() || p.bad() ? E_OUTOFMEMORY : S_OK; }
    HRESULT M(FillContainsPoint)(D2D1_POINT_2F a, const D2D1_MATRIX_3X2_F *t, FLOAT tol, WINBOOL *o) const override { if (!o) return E_INVALIDARG; path p; poly q; const bool w = me()->get(p, xf()); p.flatten(X(t), fine(tol), q); *o = inside(q, w, V(a)); return q.bad() || p.bad() ? E_OUTOFMEMORY : S_OK; }
    static HRESULT lines(ID2D1Geometry *g, const xf &t, float tol, poly &o, bool &w) { geom_core *c = core_of<geom_core>(g, CORE_GEOM); if (!c) return E_INVALIDARG; path p; w = c->get(p, xf()); p.flatten(t, tol, o); return p.bad() || o.bad() ? E_OUTOFMEMORY : S_OK; }
    ID2D1Geometry *self() const { return const_cast<geometry *>(this); }
    HRESULT sweep(bands &k, const xf &t, float tol, ID2D1Geometry *g, const xf &gt, int op) const
    { poly a, b; bool wa, wb = false; HRESULT h = lines(self(), t, fine(tol), a, wa); if (SUCCEEDED(h) && g) h = lines(g, gt, fine(tol), b, wb); if (FAILED(h)) return h; k.load(a, 0); k.load(b, 1); return k.cut(wa, wb, op) ? S_OK : E_OUTOFMEMORY; }
    HRESULT M(CompareWithGeometry)(ID2D1Geometry *g, const D2D1_MATRIX_3X2_F *t, FLOAT tol, D2D1_GEOMETRY_RELATION *o) const override
    {
        if (!g || !o) return E_INVALIDARG;
        double s[3]; const int op[3] = { OP_INTERSECT, OP_EXCLUDE, OP_XOR }; *o = D2D1_GEOMETRY_RELATION_UNKNOWN;
        for (int i = 0; i < 3; i++) { bands k; const HRESULT h = sweep(k, xf(), tol, g, X(t), op[i]); if (FAILED(h)) return h; s[i] = k.area(); }
        const double only_me = s[1], only_it = s[2] - s[1], eps = 1e-4 * (s[0] + s[2]) + 1e-9;
        *o = s[0] <= eps ? D2D1_GEOMETRY_RELATION_DISJOINT : only_me <= eps ? D2D1_GEOMETRY_RELATION_IS_CONTAINED : only_it <= eps ? D2D1_GEOMETRY_RELATION_CONTAINS : D2D1_GEOMETRY_RELATION_OVERLAP;
        return S_OK;
    }
    HRESULT M(Simplify)(D2D1_GEOMETRY_SIMPLIFICATION_OPTION k, const D2D1_MATRIX_3X2_F *t, FLOAT tol, ID2D1SimplifiedGeometrySink *s) const override
    {
        if (!s) return E_INVALIDARG;
        path p; const bool w = me()->get(p, X(t));
        if (k == D2D1_GEOMETRY_SIMPLIFICATION_OPTION_LINES) {       /* to the wanted tolerance */
            poly q; path l; p.flatten(xf(), fine(tol), q); if (q.bad()) return E_OUTOFMEMORY;
            for (int i = 0; i < q.f.n; i++) { l.begin(q.v[q.f[i].at].p, q.f[i].filled); for (int j = 1; j < q.f[i].n; j++) { l.flags = q.v[q.f[i].at + j].f & 3; l.line(q.v[q.f[i].at + j].p); } l.end(q.f[i].closed); }
            return feed(l, w, s, true);
        }
        return feed(p, w, s, false);
    }
    HRESULT M(Tessellate)(const D2D1_MATRIX_3X2_F *t, FLOAT tol, ID2D1TessellationSink *s) const override
    {
        if (!s) return E_INVALIDARG;
        bands k; const HRESULT h = sweep(k, X(t), tol, NULL, xf(), OP_UNION); if (FAILED(h)) return h;
        for (int i = 0; i < k.t.n; i++) {
            const bands::trap &z = k.t[i]; const float y0 = (float)k.ys[z.y], y1 = (float)k.ys[z.y + 1]; const D2D1_POINT_2F a = { (float)z.l0, y0 }, b = { (float)z.r0, y0 }, c = { (float)z.l1, y1 }, d = { (float)z.r1, y1 }; D2D1_TRIANGLE v[2]; UINT n = 0;
            if (z.r0 > z.l0) v[n++] = { a, b, d };
            if (z.r1 > z.l1) v[n++] = { a, d, c };
            if (n) s->AddTriangles(v, n);
        }
        return S_OK;
    }
    HRESULT M(CombineWithGeometry)(ID2D1Geometry *g, D2D1_COMBINE_MODE m, const D2D1_MATRIX_3X2_F *t, FLOAT tol, ID2D1SimplifiedGeometrySink *s) const override { if (!g || !s || (unsigned)m > 3) return E_INVALIDARG; bands k; path o; const HRESULT h = sweep(k, xf(), tol, g, X(t), m); return FAILED(h) ? h : k.outline(o) ? feed(o, false, s, true) : E_OUTOFMEMORY; }
    HRESULT M(Outline)(const D2D1_MATRIX_3X2_F *t, FLOAT tol, ID2D1SimplifiedGeometrySink *s) const override { if (!s) return E_INVALIDARG; bands k; path o; const HRESULT h = sweep(k, X(t), tol, NULL, xf(), OP_UNION); return FAILED(h) ? h : k.outline(o) ? feed(o, false, s, true) : E_OUTOFMEMORY; }
    HRESULT M(ComputeArea)(const D2D1_MATRIX_3X2_F *t, FLOAT tol, FLOAT *o) const override { if (!o) return E_INVALIDARG; bands k; const HRESULT h = sweep(k, X(t), tol, NULL, xf(), OP_UNION); *o = SUCCEEDED(h) ? (float)k.area() : 0; return h; }
    HRESULT M(ComputeLength)(const D2D1_MATRIX_3X2_F *t, FLOAT tol, FLOAT *o) const override { if (!o) return E_INVALIDARG; path p; along a; me()->get(p, xf()); walk(p, X(t), fine(tol), a); *o = (float)a.len; return S_OK; }
    HRESULT M(ComputePointAtLength)(FLOAT l, const D2D1_MATRIX_3X2_F *t, FLOAT tol, D2D1_POINT_2F *q, D2D1_POINT_2F *d) const override { path p; along a; a.want = l > 0 ? l : 0; me()->get(p, xf()); walk(p, X(t), fine(tol), a); if (q) *q = P(a.at); if (d) *d = P(a.dir); return S_OK; }
    HRESULT M(Widen)(FLOAT w, ID2D1StrokeStyle *st, const D2D1_MATRIX_3X2_F *t, FLOAT tol, ID2D1SimplifiedGeometrySink *s) const override
    { if (!s) return E_INVALIDARG; path p, o; poly q; bands k; me()->get(p, xf()); widen(p, pen_of(w, st), X(t), fine(tol), q); k.load(q, 0); return k.cut(true, true, OP_UNION) && k.outline(o) ? feed(o, false, s, true) : E_OUTOFMEMORY; }
};
struct rectgeom : geometry<ID2D1RectangleGeometry> {
    D2D1_RECT_F r; rectgeom(factory *f, const D2D1_RECT_F &q) : geometry(f), r(q) {}
    void M(GetRect)(D2D1_RECT_F *o) const override { *o = r; }
    bool get(path &p, const xf &m) override { path q; q.rect(B(r)); p.put(q, m); return false; }
};
struct roundgeom : geometry<ID2D1RoundedRectangleGeometry> {
    D2D1_ROUNDED_RECT r; roundgeom(factory *f, const D2D1_ROUNDED_RECT &q) : geometry(f), r(q) {}
    void M(GetRoundedRect)(D2D1_ROUNDED_RECT *o) const override { *o = r; }
    bool get(path &p, const xf &m) override { path q; q.rounded(B(r.rect), r.radiusX, r.radiusY); p.put(q, m); return false; }
};
struct ellgeom : geometry<ID2D1EllipseGeometry> {
    D2D1_ELLIPSE e; ellgeom(factory *f, const D2D1_ELLIPSE &q) : geometry(f), e(q) {}
    void M(GetEllipse)(D2D1_ELLIPSE *o) const override { *o = e; }
    bool get(path &p, const xf &m) override { path q; q.ellipse(V(e.point), e.radiusX, e.radiusY); p.put(q, m); return false; }
};
struct groupgeom : geometry<ID2D1GeometryGroup> {
    D2D1_FILL_MODE mode; ID2D1Geometry **v; UINT32 n = 0;
    groupgeom(factory *f, D2D1_FILL_MODE m, ID2D1Geometry **g, UINT32 k) : geometry(f), mode(m), v((ID2D1Geometry **)malloc(sizeof *v * (k + 1))) { if (v) for (; n < k; n++) v[n] = held(g[n]); }
    ~groupgeom() { for (UINT32 i = 0; i < n; i++) let_go(v[i]); free(v); }
    D2D1_FILL_MODE M(GetFillMode)() const override { return mode; }
    UINT32 M(GetSourceGeometryCount)() const override { return n; }
    void M(GetSourceGeometries)(ID2D1Geometry **o, UINT k) const override { for (UINT i = 0; i < k; i++) o[i] = i < n ? held(v[i]) : NULL; }
    bool get(path &p, const xf &m) override { for (UINT32 i = 0; i < n; i++) { geom_core *c = core_of<geom_core>(v[i], CORE_GEOM); if (c) c->get(p, m); } return mode == D2D1_FILL_MODE_WINDING; }
};
struct movedgeom : geometry<ID2D1TransformedGeometry> {
    ID2D1Geometry *g; xf t; movedgeom(factory *f, ID2D1Geometry *q, const xf &m) : geometry(f), g(held(q)), t(m) {}
    ~movedgeom() { let_go(g); }
    void M(GetSourceGeometry)(ID2D1Geometry **o) const override { *o = held(g); }
    void M(GetTransform)(D2D1_MATRIX_3X2_F *o) const override { X(t, o); }
    bool get(path &p, const xf &m) override { geom_core *c = core_of<geom_core>(g, CORE_GEOM); return c ? c->get(p, t * m) : false; }
};
/* a sink that writes a path: for path geometries, and for glyph outlines from DirectWrite */
struct pathsink : com<ID2D1GeometrySink> {
    path &p; IUnknown *owner; int *state; bool open = false, bad = false;      /* state of the geometry: 0 new, 1 open, 2 closed */
    pathsink(path &q, IUnknown *o, int *s) : p(q), owner(held(o)), state(s) {}
    ~pathsink() { if (state && *state == 1) *state = 3; let_go(owner); }
    void *is(REFIID r) override { return r == __uuidof(ID2D1SimplifiedGeometrySink) || r == __uuidof(ID2D1GeometrySink) ? this : NULL; }
    bool on() { if (!open || (state && *state != 1)) bad = true; return !bad; }
    void M(SetFillMode)(D2D1_FILL_MODE m) override { p.winding = m == D2D1_FILL_MODE_WINDING; }
    void M(SetSegmentFlags)(D2D1_PATH_SEGMENT f) override { p.flags = f & 3; }
    void M(BeginFigure)(D2D1_POINT_2F a, D2D1_FIGURE_BEGIN b) override { if (open || (state && *state != 1)) { bad = true; return; } open = true; p.begin(V(a), b == D2D1_FIGURE_BEGIN_FILLED); }
    void M(EndFigure)(D2D1_FIGURE_END e) override { if (on()) { p.end(e == D2D1_FIGURE_END_CLOSED); open = false; } }
    void M(AddLines)(const D2D1_POINT_2F *v, UINT n) override { if (on()) for (UINT i = 0; i < n; i++) p.line(V(v[i])); }
    void M(AddBeziers)(const D2D1_BEZIER_SEGMENT *b, UINT n) override { if (on()) for (UINT i = 0; i < n; i++) p.curve(V(b[i].point1), V(b[i].point2), V(b[i].point3)); }
    HRESULT M(Close)() override { if (!state) return S_OK; if (*state != 1) return D2DERR_WRONG_STATE; *state = open || bad ? 3 : 2; return open || bad ? D2DERR_WRONG_STATE : p.bad() ? E_OUTOFMEMORY : S_OK; }
    using ID2D1GeometrySink::AddBezier; using ID2D1GeometrySink::AddQuadraticBezier; using ID2D1GeometrySink::AddArc;
    void M(AddLine)(D2D1_POINT_2F a) override { AddLines(&a, 1); }
    void M(AddBezier)(const D2D1_BEZIER_SEGMENT *b) override { AddBeziers(b, 1); }
    void M(AddQuadraticBezier)(const D2D1_QUADRATIC_BEZIER_SEGMENT *b) override { AddQuadraticBeziers(b, 1); }
    void M(AddQuadraticBeziers)(const D2D1_QUADRATIC_BEZIER_SEGMENT *b, UINT n) override { if (on()) for (UINT i = 0; i < n; i++) p.quad(V(b[i].point1), V(b[i].point2)); }
    void M(AddArc)(const D2D1_ARC_SEGMENT *a) override { if (on()) p.arc(V(a->point), a->size.width, a->size.height, a->rotationAngle, a->sweepDirection == D2D1_SWEEP_DIRECTION_CLOCKWISE, a->arcSize == D2D1_ARC_SIZE_LARGE); }
};
struct pathgeom : geometry<ID2D1PathGeometry1> {
    path p; int state = 0;
    pathgeom(factory *f) : geometry(f) {}
    void *is(REFIID r) override { return r == __uuidof(ID2D1PathGeometry) ? static_cast<ID2D1PathGeometry1 *>(this) : geometry::is(r); }
    bool get(path &o, const xf &m) override { if (state != 2) return false; o.put(p, m); return p.winding; }
    HRESULT M(Open)(ID2D1GeometrySink **o) override { if (!o) return E_INVALIDARG; *o = NULL; if (state) return D2DERR_WRONG_STATE; pathsink *s = NEW pathsink(p, static_cast<ID2D1PathGeometry1 *>(this), &state); if (!s) return E_OUTOFMEMORY; state = 1; *o = s; return S_OK; }
    HRESULT M(Stream)(ID2D1GeometrySink *s) const override { return state != 2 ? D2DERR_WRONG_STATE : s ? feed(p, p.winding, s, false) : E_INVALIDARG; }
    HRESULT M(GetSegmentCount)(UINT32 *n) const override { if (state != 2) return D2DERR_WRONG_STATE; int c = p.count; for (int i = 0; i < p.f.n; i++) c += p.f[i].closed; *n = (UINT32)c; return S_OK; }      /* the line that closes a figure counts */
    HRESULT M(GetFigureCount)(UINT32 *n) const override { if (state != 2) return D2DERR_WRONG_STATE; *n = (UINT32)p.f.n; return S_OK; }
    using ID2D1PathGeometry1::ComputePointAndSegmentAtLength;
    HRESULT M(ComputePointAndSegmentAtLength)(FLOAT l, UINT32, const D2D1_MATRIX_3X2_F *t, FLOAT tol, D2D1_POINT_DESCRIPTION *o) const override
    { if (state != 2 || !o) return D2DERR_WRONG_STATE; along a; a.want = l > 0 ? l : 0; walk(p, X(t), fine(tol), a); o->point = P(a.at); o->unitTangentVector = P(a.dir); o->endSegment = (UINT32)a.seg; o->endFigure = (UINT32)a.fig; o->lengthToEndSegment = 0; return S_OK; }
};

/* ==== meshes, layers, saved states ========================================= */
struct mesh : res<ID2D1Mesh> {
    vec<D2D1_TRIANGLE> v; int state = 0;
    mesh(factory *f) : res(f) {}
    void *is(REFIID r) override { return r == CORE_MESH || r == __uuidof(ID2D1Resource) || r == __uuidof(ID2D1Mesh) ? this : NULL; }
    struct sink : com<ID2D1TessellationSink> {
        mesh *m; sink(mesh *q) : m(held(q)) {}
        ~sink() { let_go(m); }
        void *is(REFIID r) override { return r == __uuidof(ID2D1TessellationSink) ? this : NULL; }
        void M(AddTriangles)(const D2D1_TRIANGLE *t, UINT n) override { if (m->state == 1) for (UINT i = 0; i < n; i++) m->v.add(t[i]); }
        HRESULT M(Close)() override { if (m->state != 1) return D2DERR_WRONG_STATE; m->state = 2; return m->v.oom ? E_OUTOFMEMORY : S_OK; }
    };
    HRESULT M(Open)(ID2D1TessellationSink **o) override { *o = NULL; if (state) return D2DERR_WRONG_STATE; state = 1; return give(NEW sink(this), o); }
};
struct layer : res<ID2D1Layer> {
    D2D1_SIZE_F s; layer(factory *f, const D2D1_SIZE_F *q) : res(f) { if (q) s = *q; else s.width = s.height = 0; }
    void *is(REFIID r) override { return r == __uuidof(ID2D1Resource) || r == __uuidof(ID2D1Layer) ? this : NULL; }
    D2D1_SIZE_F *M(GetSize)(D2D1_SIZE_F *o) const override { *o = s; return o; }
};
struct stateblock : res<ID2D1DrawingStateBlock1> {
    D2D1_DRAWING_STATE_DESCRIPTION1 d; IDWriteRenderingParams *p;
    stateblock(factory *f, const D2D1_DRAWING_STATE_DESCRIPTION1 *q, IDWriteRenderingParams *r) : res(f), p(held(r)) { if (q) d = *q; else { memset(&d, 0, sizeof d); d.transform._11 = d.transform._22 = 1; } }
    ~stateblock() { let_go(p); }
    void *is(REFIID r) override { return r == __uuidof(ID2D1Resource) || r == __uuidof(ID2D1DrawingStateBlock) || r == __uuidof(ID2D1DrawingStateBlock1) ? this : NULL; }
    void M(GetDescription)(D2D1_DRAWING_STATE_DESCRIPTION *o) const override { memcpy(o, &d, sizeof *o); }
    using ID2D1DrawingStateBlock1::SetDescription;
    void M(SetDescription)(const D2D1_DRAWING_STATE_DESCRIPTION *o) override { memcpy(&d, o, sizeof *o); }
    void M(SetTextRenderingParams)(IDWriteRenderingParams *q) override { put_in(p, q); }
    void M(GetTextRenderingParams)(IDWriteRenderingParams **o) const override { *o = held(p); }
    void M(GetDescription)(D2D1_DRAWING_STATE_DESCRIPTION1 *o) const override { *o = d; }
    void M(SetDescription)(const D2D1_DRAWING_STATE_DESCRIPTION1 *o) override { d = *o; }
};
