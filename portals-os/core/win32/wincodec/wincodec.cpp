/*
 * wincodec.cpp - windowscodecs.dll: the part of the Windows Imaging Component that programs use to load pictures, change
 * their format and size, keep them in memory and write PNG. What works and what does not: README.md.
 * A source gives its pixels through CopyPixels in its own format; whatever has to be computed is computed on rows of
 * 0xAARRGGBB with straight alpha (rd / wr below). Decoders hold the whole picture in memory.
 */
#include <initguid.h>
#include "../d2d1/comobj.h"
#include <wincodec.h>
#include <ocidl.h>
#include <math.h>
#include "codecs.h"

void *operator new(size_t n) { return calloc(1, n ? n : 1); }
void operator delete(void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
void *operator new(size_t n, const std::nothrow_t &) noexcept { return calloc(1, n ? n : 1); }
static LONG g_objects;                                      /* for DllCanUnloadNow */
#define MAXSIDE 32767

/* ==== pixel formats ======================================================== */
enum { F_BGRA, F_PBGRA, F_BGR32, F_RGBA, F_PRGBA, F_RGB32, F_BGR24, F_RGB24, F_GRAY8, F_ALPHA8, F_BW, F_565, F_555, F_RGBA64, F_PRGBA64, F_RGB48, F_GRAY16, F_INDEX8, F_COUNT };
static const struct fmt { const GUID *id; int bpp, channels; bool alpha; const WCHAR *name; } fmts[F_COUNT] = {
    { &GUID_WICPixelFormat32bppBGRA, 32, 4, true, L"32bpp BGRA" }, { &GUID_WICPixelFormat32bppPBGRA, 32, 4, true, L"32bpp PBGRA" }, { &GUID_WICPixelFormat32bppBGR, 32, 3, false, L"32bpp BGR" },
    { &GUID_WICPixelFormat32bppRGBA, 32, 4, true, L"32bpp RGBA" }, { &GUID_WICPixelFormat32bppPRGBA, 32, 4, true, L"32bpp PRGBA" }, { &GUID_WICPixelFormat32bppRGB, 32, 3, false, L"32bpp RGB" },
    { &GUID_WICPixelFormat24bppBGR, 24, 3, false, L"24bpp BGR" }, { &GUID_WICPixelFormat24bppRGB, 24, 3, false, L"24bpp RGB" }, { &GUID_WICPixelFormat8bppGray, 8, 1, false, L"8bpp Gray" }, { &GUID_WICPixelFormat8bppAlpha, 8, 1, true, L"8bpp Alpha" },
    { &GUID_WICPixelFormatBlackWhite, 1, 1, false, L"BlackWhite" }, { &GUID_WICPixelFormat16bppBGR565, 16, 3, false, L"16bpp BGR565" }, { &GUID_WICPixelFormat16bppBGR555, 16, 3, false, L"16bpp BGR555" },
    { &GUID_WICPixelFormat64bppRGBA, 64, 4, true, L"64bpp RGBA" }, { &GUID_WICPixelFormat64bppPRGBA, 64, 4, true, L"64bpp PRGBA" }, { &GUID_WICPixelFormat48bppRGB, 48, 3, false, L"48bpp RGB" }, { &GUID_WICPixelFormat16bppGray, 16, 1, false, L"16bpp Gray" },
    { &GUID_WICPixelFormat8bppIndexed, 8, 1, false, L"8bpp Indexed" } };
static int fmt_of(const GUID &g) { for (int i = 0; i < F_COUNT; i++) if (*fmts[i].id == g) return i; return -1; }
static size_t rowbytes(int f, UINT w) { return ((size_t)w * (size_t)fmts[f].bpp + 7) / 8; }

static UINT32 unmul(UINT32 p) { const UINT32 a = p >> 24; if (a == 255 || !a) return a ? p : 0; UINT32 o = a << 24; for (int s = 0; s < 24; s += 8) { const UINT32 v = ((p >> s & 255) * 255 + a / 2) / a; o |= (v > 255 ? 255 : v) << s; } return o; }
static UINT32 mul(UINT32 p) { const UINT32 a = p >> 24; if (a == 255) return p; UINT32 o = a << 24; for (int s = 0; s < 24; s += 8) o |= ((p >> s & 255) * a + 127) / 255 << s; return o; }
static UINT32 swp(UINT32 p) { return (p & 0xFF00FF00u) | (p >> 16 & 255) | (p & 255) << 16; }
static UINT32 grey(UINT32 p) { return ((p >> 16 & 255) * 13933 + (p >> 8 & 255) * 46871 + (p & 255) * 4732 + 32768) >> 16; }
/* one row, format f, to 0xAARRGGBB and back; pal: 256 colours for an indexed row */
static void rd(int f, const BYTE *s, UINT32 *o, UINT n, const WICColor *pal)
{
    #define EACH for (UINT i = 0; i < n; i++)
    switch (f) {
    case F_BGRA: memcpy(o, s, 4 * (size_t)n); break;
    case F_PBGRA: EACH { UINT32 v; memcpy(&v, s + 4 * i, 4); o[i] = unmul(v); } break;
    case F_BGR32: EACH { UINT32 v; memcpy(&v, s + 4 * i, 4); o[i] = v | 0xFF000000u; } break;
    case F_RGBA: EACH { UINT32 v; memcpy(&v, s + 4 * i, 4); o[i] = swp(v); } break;
    case F_PRGBA: EACH { UINT32 v; memcpy(&v, s + 4 * i, 4); o[i] = unmul(swp(v)); } break;
    case F_RGB32: EACH { UINT32 v; memcpy(&v, s + 4 * i, 4); o[i] = swp(v) | 0xFF000000u; } break;
    case F_BGR24: EACH o[i] = 0xFF000000u | (UINT32)s[3 * i + 2] << 16 | (UINT32)s[3 * i + 1] << 8 | s[3 * i]; break;
    case F_RGB24: EACH o[i] = 0xFF000000u | (UINT32)s[3 * i] << 16 | (UINT32)s[3 * i + 1] << 8 | s[3 * i + 2]; break;
    case F_GRAY8: EACH o[i] = 0xFF000000u | s[i] * 0x10101u; break;
    case F_ALPHA8: EACH o[i] = (UINT32)s[i] << 24; break;
    case F_BW: EACH o[i] = s[i / 8] >> (7 - i % 8) & 1 ? 0xFFFFFFFFu : 0xFF000000u; break;
    case F_565: EACH { const UINT32 v = s[2 * i] | (UINT32)s[2 * i + 1] << 8; o[i] = 0xFF000000u | (v >> 11) * 255 / 31 << 16 | (v >> 5 & 63) * 255 / 63 << 8 | (v & 31) * 255 / 31; } break;
    case F_555: EACH { const UINT32 v = s[2 * i] | (UINT32)s[2 * i + 1] << 8; o[i] = 0xFF000000u | (v >> 10 & 31) * 255 / 31 << 16 | (v >> 5 & 31) * 255 / 31 << 8 | (v & 31) * 255 / 31; } break;
    case F_RGBA64: case F_PRGBA64: EACH { const BYTE *q = s + 8 * i; const UINT32 v = (UINT32)q[7] << 24 | (UINT32)q[1] << 16 | (UINT32)q[3] << 8 | q[5]; o[i] = f == F_PRGBA64 ? unmul(v) : v; } break;
    case F_RGB48: EACH { const BYTE *q = s + 6 * i; o[i] = 0xFF000000u | (UINT32)q[1] << 16 | (UINT32)q[3] << 8 | q[5]; } break;
    case F_GRAY16: EACH o[i] = 0xFF000000u | s[2 * i + 1] * 0x10101u; break;
    case F_INDEX8: EACH o[i] = pal ? pal[s[i]] : 0xFF000000u | s[i] * 0x10101u; break;
    }
}
static void wr(int f, const UINT32 *s, BYTE *o, UINT n)
{
    switch (f) {
    case F_BGRA: memcpy(o, s, 4 * (size_t)n); break;
    case F_PBGRA: EACH { const UINT32 v = mul(s[i]); memcpy(o + 4 * i, &v, 4); } break;
    case F_BGR32: EACH { const UINT32 v = s[i] | 0xFF000000u; memcpy(o + 4 * i, &v, 4); } break;
    case F_RGBA: EACH { const UINT32 v = swp(s[i]); memcpy(o + 4 * i, &v, 4); } break;
    case F_PRGBA: EACH { const UINT32 v = swp(mul(s[i])); memcpy(o + 4 * i, &v, 4); } break;
    case F_RGB32: EACH { const UINT32 v = swp(s[i]) | 0xFF000000u; memcpy(o + 4 * i, &v, 4); } break;
    case F_BGR24: EACH { o[3 * i] = (BYTE)s[i]; o[3 * i + 1] = (BYTE)(s[i] >> 8); o[3 * i + 2] = (BYTE)(s[i] >> 16); } break;
    case F_RGB24: EACH { o[3 * i] = (BYTE)(s[i] >> 16); o[3 * i + 1] = (BYTE)(s[i] >> 8); o[3 * i + 2] = (BYTE)s[i]; } break;
    case F_GRAY8: EACH o[i] = (BYTE)grey(s[i]); break;
    case F_ALPHA8: EACH o[i] = (BYTE)(s[i] >> 24); break;
    case F_BW: memset(o, 0, (n + 7) / 8); EACH if (grey(s[i]) >= 128) o[i / 8] |= (BYTE)(128 >> i % 8); break;
    case F_565: EACH { const UINT32 v = (s[i] >> 19 & 31) << 11 | (s[i] >> 10 & 63) << 5 | (s[i] >> 3 & 31); o[2 * i] = (BYTE)v; o[2 * i + 1] = (BYTE)(v >> 8); } break;
    case F_555: EACH { const UINT32 v = (s[i] >> 19 & 31) << 10 | (s[i] >> 11 & 31) << 5 | (s[i] >> 3 & 31); o[2 * i] = (BYTE)v; o[2 * i + 1] = (BYTE)(v >> 8); } break;
    case F_RGBA64: case F_PRGBA64: EACH { const UINT32 v = f == F_PRGBA64 ? mul(s[i]) : s[i]; BYTE *q = o + 8 * i; q[0] = q[1] = (BYTE)(v >> 16); q[2] = q[3] = (BYTE)(v >> 8); q[4] = q[5] = (BYTE)v; q[6] = q[7] = (BYTE)(v >> 24); } break;
    case F_RGB48: EACH { BYTE *q = o + 6 * i; q[0] = q[1] = (BYTE)(s[i] >> 16); q[2] = q[3] = (BYTE)(s[i] >> 8); q[4] = q[5] = (BYTE)s[i]; } break;
    case F_GRAY16: EACH o[2 * i] = o[2 * i + 1] = (BYTE)grey(s[i]); break;
    }
    #undef EACH
}

/* ==== sources ============================================================== */
struct palette : com<IWICPalette> {
    WICColor c[256]; UINT n; WICBitmapPaletteType t;
    palette() { InterlockedIncrement(&g_objects); }
    ~palette() { InterlockedDecrement(&g_objects); }
    void *is(REFIID r) override { return r == __uuidof(IWICPalette) ? this : NULL; }
    HRESULT M(InitializePredefined)(WICBitmapPaletteType k, WINBOOL clear) override
    {
        n = 0; t = k;
        if (k == WICBitmapPaletteTypeFixedBW) { c[n++] = 0xFF000000u; c[n++] = 0xFFFFFFFFu; }
        else if (k == WICBitmapPaletteTypeFixedGray4 || k == WICBitmapPaletteTypeFixedGray16 || k == WICBitmapPaletteTypeFixedGray256) { const UINT z = k == WICBitmapPaletteTypeFixedGray4 ? 4 : k == WICBitmapPaletteTypeFixedGray16 ? 16 : 256; for (; n < z; n++) c[n] = 0xFF000000u | n * 255 / (z - 1) * 0x10101u; }
        else if (k == WICBitmapPaletteTypeFixedHalftone216 || k == WICBitmapPaletteTypeFixedHalftone256) { for (UINT r = 0; r < 6; r++) for (UINT g = 0; g < 6; g++) for (UINT b = 0; b < 6; b++) c[n++] = 0xFF000000u | r * 51 << 16 | g * 51 << 8 | b * 51; }
        else return E_NOTIMPL;
        if (clear) c[n < 256 ? n++ : 255] = 0;
        return S_OK;
    }
    HRESULT M(InitializeCustom)(WICColor *p, UINT k) override { if (!p || !k || k > 256) return E_INVALIDARG; memcpy(c, p, k * sizeof *c); n = k; t = WICBitmapPaletteTypeCustom; return S_OK; }
    HRESULT M(InitializeFromBitmap)(IWICBitmapSource *, UINT, WINBOOL clear) override { return InitializePredefined(WICBitmapPaletteTypeFixedHalftone216, clear); }        /* no search for the best colours */
    HRESULT M(InitializeFromPalette)(IWICPalette *p) override { if (!p) return E_INVALIDARG; UINT k = 0; const HRESULT h = p->GetColors(256, c, &k); if (SUCCEEDED(h)) { n = k; p->GetType(&t); } return h; }
    HRESULT M(GetType)(WICBitmapPaletteType *o) override { if (!o) return E_INVALIDARG; *o = t; return S_OK; }
    HRESULT M(GetColorCount)(UINT *o) override { if (!o) return E_INVALIDARG; *o = n; return S_OK; }
    HRESULT M(GetColors)(UINT k, WICColor *p, UINT *o) override { if (!p || !o) return E_INVALIDARG; *o = k < n ? k : n; memcpy(p, c, *o * sizeof *c); return S_OK; }
    HRESULT M(IsBlackWhite)(WINBOOL *o) override { if (!o) return E_INVALIDARG; *o = n == 2 && c[0] == 0xFF000000u && c[1] == 0xFFFFFFFFu; return S_OK; }
    HRESULT M(IsGrayscale)(WINBOOL *o) override { if (!o) return E_INVALIDARG; *o = n > 0; for (UINT i = 0; i < n; i++) if ((c[i] & 255) != (c[i] >> 8 & 255) || (c[i] & 255) != (c[i] >> 16 & 255)) *o = FALSE; return S_OK; }
    HRESULT M(HasAlpha)(WINBOOL *o) override { if (!o) return E_INVALIDARG; *o = FALSE; for (UINT i = 0; i < n; i++) if (c[i] >> 24 != 255) *o = TRUE; return S_OK; }
};
static bool rect_ok(const WICRect *r, UINT w, UINT h, WICRect *o)
{
    if (!r) { *o = { 0, 0, (INT)w, (INT)h }; return true; }
    *o = *r;
    return r->X >= 0 && r->Y >= 0 && r->Width >= 0 && r->Height >= 0 && (UINT)r->X <= w && (UINT)r->Width <= w - (UINT)r->X && (UINT)r->Y <= h && (UINT)r->Height <= h - (UINT)r->Y;
}
static bool room_ok(int f, const WICRect &r, UINT stride, UINT size) { const size_t row = rowbytes(f, (UINT)r.Width); return !r.Height || !r.Width || (stride >= row && (UINT64)stride * (UINT)(r.Height - 1) + row <= size); }
/* rows of a source as 0xAARRGGBB */
static HRESULT read32(IWICBitmapSource *s, const WICRect &r, UINT32 *o)
{
    GUID g; HRESULT h = s->GetPixelFormat(&g); if (FAILED(h)) return h;
    const int f = fmt_of(g); if (f < 0) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
    if (f == F_BGRA) return s->CopyPixels(&r, (UINT)r.Width * 4, (UINT)((UINT64)r.Width * (UINT)r.Height * 4), (BYTE *)o);
    WICColor pal[256]; bool hp = false;
    if (f == F_INDEX8) { palette *p = NEW palette; UINT n; if (p) { memset(pal, 0, sizeof pal); hp = SUCCEEDED(s->CopyPalette(p)) && SUCCEEDED(p->GetColors(256, pal, &n)); p->Release(); } }
    const size_t row = rowbytes(f, (UINT)r.Width) + 8; const INT chunk = r.Height < 64 ? r.Height : 64; BYTE *b = (BYTE *)malloc(row * (size_t)chunk + 8);
    if (!b) return E_OUTOFMEMORY;
    for (INT y = 0; y < r.Height && SUCCEEDED(h); y += chunk) {
        const WICRect q = { r.X, r.Y + y, r.Width, r.Height - y < chunk ? r.Height - y : chunk };
        if (SUCCEEDED(h = s->CopyPixels(&q, (UINT)row, (UINT)(row * (size_t)q.Height), b))) for (INT i = 0; i < q.Height; i++) rd(f, b + row * (size_t)i, o + (size_t)(y + i) * (size_t)r.Width, (UINT)r.Width, hp ? pal : NULL);
    }
    free(b);
    return h;
}

/* everything that has a size and a format; the subclass gives rows of 0xAARRGGBB */
template <class I> struct source : com<I> {
    UINT w = 0, h = 0; int f = F_BGRA; double dx = 96, dy = 96;
    source() { InterlockedIncrement(&g_objects); }
    ~source() { InterlockedDecrement(&g_objects); }
    void *is(REFIID r) override { return r == __uuidof(IWICBitmapSource) || r == __uuidof(I) ? this : NULL; }
    virtual HRESULT rows(const WICRect &r, UINT32 *o) = 0;
    virtual bool ready() { return w != 0; }
    HRESULT M(GetSize)(UINT *a, UINT *b) override { if (!a || !b) return E_INVALIDARG; if (!ready()) return WINCODEC_ERR_NOTINITIALIZED; *a = w; *b = h; return S_OK; }
    HRESULT M(GetPixelFormat)(WICPixelFormatGUID *g) override { if (!g) return E_INVALIDARG; if (!ready()) return WINCODEC_ERR_NOTINITIALIZED; *g = *fmts[f].id; return S_OK; }
    HRESULT M(GetResolution)(double *x, double *y) override { if (!x || !y) return E_INVALIDARG; if (!ready()) return WINCODEC_ERR_NOTINITIALIZED; *x = dx; *y = dy; return S_OK; }
    HRESULT M(CopyPalette)(IWICPalette *) override { return WINCODEC_ERR_PALETTEUNAVAILABLE; }
    HRESULT M(CopyPixels)(const WICRect *pr, UINT stride, UINT size, BYTE *o) override
    {
        WICRect r;
        if (!ready()) return WINCODEC_ERR_NOTINITIALIZED;
        if (!o || !rect_ok(pr, w, h, &r)) return E_INVALIDARG;
        if (!room_ok(f, r, stride, size)) return WINCODEC_ERR_INSUFFICIENTBUFFER;
        if (!r.Width || !r.Height) return S_OK;
        const INT chunk = r.Height < 32 ? r.Height : 32; UINT32 *t = (UINT32 *)malloc((size_t)r.Width * (size_t)chunk * 4); HRESULT q = t ? S_OK : E_OUTOFMEMORY;
        for (INT y = 0; y < r.Height && SUCCEEDED(q); y += chunk) {
            const WICRect z = { r.X, r.Y + y, r.Width, r.Height - y < chunk ? r.Height - y : chunk };
            if (SUCCEEDED(q = rows(z, t))) for (INT i = 0; i < z.Height; i++) wr(f, t + (size_t)i * (size_t)r.Width, o + (size_t)stride * (size_t)(y + i), (UINT)r.Width);
        }
        free(t);
        return q;
    }
};
template <class I> struct whole : source<I> {                 /* its picture is in memory */
    UINT32 *px = NULL;
    ~whole() { free(px); }
    HRESULT rows(const WICRect &r, UINT32 *o) override { for (INT i = 0; i < r.Height; i++) memcpy(o + (size_t)i * (size_t)r.Width, px + (size_t)(r.Y + i) * this->w + r.X, (size_t)r.Width * 4); return S_OK; }
};

struct converter : source<IWICFormatConverter> {
    IWICBitmapSource *s = NULL; bool plain = false;
    ~converter() { let_go(s); }
    HRESULT M(Initialize)(IWICBitmapSource *q, REFWICPixelFormatGUID dst, WICBitmapDitherType, IWICPalette *, double, WICBitmapPaletteType) override
    {
        GUID g; const int d = fmt_of(dst);
        if (!q) return E_INVALIDARG;
        if (s) return WINCODEC_ERR_WRONGSTATE;
        HRESULT r = q->GetPixelFormat(&g); if (FAILED(r)) return r;
        if (g != dst && (d < 0 || d == F_INDEX8 || fmt_of(g) < 0)) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
        if (d < 0) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
        if (FAILED(r = q->GetSize(&w, &h))) { w = 0; return r; }
        q->GetResolution(&dx, &dy); f = d; plain = g == dst; s = held(q);
        return S_OK;
    }
    HRESULT M(CanConvert)(REFWICPixelFormatGUID a, REFWICPixelFormatGUID b, WINBOOL *o) override { if (!o) return E_INVALIDARG; *o = fmt_of(a) >= 0 && fmt_of(b) >= 0 && (fmt_of(b) != F_INDEX8 || a == b); return S_OK; }
    HRESULT rows(const WICRect &r, UINT32 *o) override { return read32(s, r, o); }
    HRESULT M(CopyPixels)(const WICRect *r, UINT st, UINT z, BYTE *o) override { return plain ? s->CopyPixels(r, st, z, o) : source::CopyPixels(r, st, z, o); }
    HRESULT M(CopyPalette)(IWICPalette *p) override { return s ? s->CopyPalette(p) : WINCODEC_ERR_NOTINITIALIZED; }
};
struct clipper : source<IWICBitmapClipper> {
    IWICBitmapSource *s = NULL; WICRect c;
    ~clipper() { let_go(s); }
    HRESULT M(Initialize)(IWICBitmapSource *q, const WICRect *r) override
    {
        UINT sw, sh; GUID g;
        if (!q || !r) return E_INVALIDARG;
        if (s) return WINCODEC_ERR_WRONGSTATE;
        HRESULT e = q->GetSize(&sw, &sh); if (FAILED(e) || FAILED(e = q->GetPixelFormat(&g))) return e;
        if (!rect_ok(r, sw, sh, &c) || !c.Width || !c.Height) return E_INVALIDARG;
        if ((f = fmt_of(g)) < 0) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
        q->GetResolution(&dx, &dy); w = (UINT)c.Width; h = (UINT)c.Height; s = held(q);
        return S_OK;
    }
    HRESULT rows(const WICRect &r, UINT32 *o) override { const WICRect z = { r.X + c.X, r.Y + c.Y, r.Width, r.Height }; return read32(s, z, o); }
    HRESULT M(CopyPixels)(const WICRect *pr, UINT st, UINT z, BYTE *o) override { WICRect r; if (!s) return WINCODEC_ERR_NOTINITIALIZED; if (!rect_ok(pr, w, h, &r)) return E_INVALIDARG; r.X += c.X; r.Y += c.Y; return s->CopyPixels(&r, st, z, o); }
    HRESULT M(CopyPalette)(IWICPalette *p) override { return s ? s->CopyPalette(p) : WINCODEC_ERR_NOTINITIALIZED; }
};
static HRESULT take(IWICBitmapSource *s, UINT *w, UINT *h, int *f, double *dx, double *dy, UINT32 **px)      /* the whole picture */
{
    GUID g; HRESULT r;
    if (!s) return E_INVALIDARG;
    if (FAILED(r = s->GetSize(w, h)) || FAILED(r = s->GetPixelFormat(&g))) return r;
    if ((*f = fmt_of(g)) < 0) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
    if (*f == F_INDEX8) *f = F_BGRA;
    s->GetResolution(dx, dy);
    if (!*w || !*h || *w > MAXSIDE || *h > MAXSIDE) return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    if (!(*px = (UINT32 *)malloc((size_t)*w * *h * 4))) return E_OUTOFMEMORY;
    for (UINT y = 0; y < *h && SUCCEEDED(r); y += 256) { const WICRect q = { 0, (INT)y, (INT)*w, (INT)(*h - y < 256 ? *h - y : 256) }; r = read32(s, q, *px + (size_t)y * *w); }
    if (FAILED(r)) { free(*px); *px = NULL; }
    return r;
}
struct scaler : whole<IWICBitmapScaler> {
    HRESULT M(Initialize)(IWICBitmapSource *q, UINT nw, UINT nh, WICBitmapInterpolationMode mode) override
    {
        UINT sw, sh; UINT32 *s;
        if (!q || !nw || !nh || nw > MAXSIDE || nh > MAXSIDE) return E_INVALIDARG;
        if (px) return WINCODEC_ERR_WRONGSTATE;
        HRESULT r = take(q, &sw, &sh, &f, &dx, &dy, &s); if (FAILED(r)) return r;
        if (sw == nw && sh == nh) { px = s; w = nw; h = nh; return S_OK; }
        const size_t n = (size_t)sw * sh; px = (UINT32 *)malloc((size_t)nw * nh * 4);
        if (!px) { free(s); return E_OUTOFMEMORY; }
        if (mode == WICBitmapInterpolationModeNearestNeighbor) for (UINT y = 0; y < nh; y++) for (UINT x = 0; x < nw; x++) px[(size_t)y * nw + x] = s[(size_t)((2 * (UINT64)y + 1) * sh / (2 * nh)) * sw + (size_t)((2 * (UINT64)x + 1) * sw / (2 * nw))];
        else {                                                /* a triangle between the pixels, as wide as a new pixel when the picture shrinks; rows, then columns, with multiplied alpha */
            for (size_t i = 0; i < n; i++) s[i] = mul(s[i]);
            float *t = (float *)malloc((size_t)nw * sh * 16);
            if (!t) { free(s); free(px); px = NULL; return E_OUTOFMEMORY; }
            pass(sw, nw, [&](UINT x, int i, float k, bool first) { for (UINT y = 0; y < sh; y++) { const UINT32 v = s[(size_t)y * sw + (size_t)i]; float *o = t + ((size_t)y * nw + x) * 4; for (int c = 0; c < 4; c++) o[c] = (first ? 0 : o[c]) + (float)(v >> (8 * c) & 255) * k; } });
            float *o = (float *)malloc((size_t)nw * 16);
            if (!o) { free(t); free(s); free(px); px = NULL; return E_OUTOFMEMORY; }
            UINT last = ~0u;
            auto flush = [&] { if (last != ~0u) for (UINT x = 0; x < nw; x++) { UINT32 v = 0; for (int c = 0; c < 4; c++) { const float q = o[4 * x + (UINT)c] + 0.5f; v |= (UINT32)(q > 255 ? 255 : q < 0 ? 0 : q) << (8 * c); } px[(size_t)last * nw + x] = unmul(v); } };
            pass(sh, nh, [&](UINT y, int i, float k, bool first) { if (first) { flush(); last = y; memset(o, 0, (size_t)nw * 16); } const float *a = t + (size_t)i * nw * 4; for (UINT x = 0; x < 4 * nw; x++) o[x] += a[x] * k; });
            flush(); free(o); free(t);
        }
        free(s); w = nw; h = nh;
        return S_OK;
    }
    template <class F> static void pass(UINT from, UINT to, F each)      /* each(new, old, weight, first of this new one) */
    {
        const double q = (double)from / to, wd = q > 1 ? q : 1;
        for (UINT x = 0; x < to; x++) {
            const double c = (x + 0.5) * q - 0.5; const int a = (int)ceil(c - wd), b = (int)floor(c + wd); double sum = 0; bool first = true;
            for (int i = a; i <= b; i++) sum += fmax(0, 1 - fabs(i - c) / wd);
            for (int i = a; i <= b; i++) { const double k = 1 - fabs(i - c) / wd; if (k <= 0 && !first) continue; each(x, i < 0 ? 0 : i >= (int)from ? (int)from - 1 : i, (float)(k > 0 ? k / sum : 0), first); first = false; }
        }
    }
};
struct rotator : whole<IWICBitmapFlipRotator> {
    HRESULT M(Initialize)(IWICBitmapSource *q, WICBitmapTransformOptions o) override
    {
        UINT sw, sh; UINT32 *s;
        if (px) return WINCODEC_ERR_WRONGSTATE;
        const HRESULT r = take(q, &sw, &sh, &f, &dx, &dy, &s); if (FAILED(r)) return r;
        const int turn = o & 3; w = turn & 1 ? sh : sw; h = turn & 1 ? sw : sh;
        if (!(px = (UINT32 *)malloc((size_t)w * h * 4))) { free(s); w = h = 0; return E_OUTOFMEMORY; }
        for (UINT y = 0; y < h; y++) for (UINT x = 0; x < w; x++) {      /* turned clockwise, then flipped */
            const UINT X = o & WICBitmapTransformFlipHorizontal ? w - 1 - x : x, Y = o & WICBitmapTransformFlipVertical ? h - 1 - y : y; UINT a = X, b = Y;
            if (turn == 1) { a = Y; b = sh - 1 - X; } else if (turn == 2) { a = sw - 1 - X; b = sh - 1 - Y; } else if (turn == 3) { a = sw - 1 - Y; b = X; }
            px[(size_t)y * w + x] = s[(size_t)b * sw + a];
        }
        free(s);
        return S_OK;
    }
};

/* a picture in memory, in its own format, that programs may write to */
struct bitmap : source<IWICBitmap> {
    BYTE *b = NULL; UINT stride = 0; palette *pal = NULL; LONG locks = 0;      /* locks: -1 for writing */
    ~bitmap() { free(b); if (pal) pal->Release(); }
    static HRESULT make(UINT w, UINT h, int f, bitmap **o)
    {
        *o = NULL; if (f < 0) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
        if (!w || !h || w > MAXSIDE || h > MAXSIDE) return E_INVALIDARG;
        bitmap *q = NEW bitmap; if (!q) return E_OUTOFMEMORY;
        q->w = w; q->h = h; q->f = f; q->dx = q->dy = 0; q->stride = (UINT)((rowbytes(f, w) + 3) & ~(size_t)3);
        if ((UINT64)q->stride * h > 0x7FFFFFFF || !(q->b = (BYTE *)calloc(h, q->stride))) { q->Release(); return E_OUTOFMEMORY; }
        *o = q;
        return S_OK;
    }
    HRESULT rows(const WICRect &r, UINT32 *o) override { (void)r; (void)o; return E_NOTIMPL; }
    HRESULT M(CopyPixels)(const WICRect *pr, UINT st, UINT z, BYTE *o) override
    {
        WICRect r;
        if (!o || !rect_ok(pr, w, h, &r)) return E_INVALIDARG;
        if (!room_ok(f, r, st, z)) return WINCODEC_ERR_INSUFFICIENTBUFFER;
        if (fmts[f].bpp < 8 && r.X % 8) { for (INT y = 0; y < r.Height; y++) for (INT x = 0; x < r.Width; x++) { const BYTE v = b[(size_t)(r.Y + y) * stride + (size_t)(r.X + x) / 8] >> (7 - (r.X + x) % 8) & 1; BYTE &d = o[(size_t)y * st + (size_t)x / 8]; d = (BYTE)((d & ~(128 >> x % 8)) | v << (7 - x % 8)); } return S_OK; }
        for (INT y = 0; y < r.Height; y++) memcpy(o + (size_t)y * st, b + (size_t)(r.Y + y) * stride + rowbytes(f, (UINT)r.X), rowbytes(f, (UINT)r.Width));
        return S_OK;
    }
    HRESULT M(CopyPalette)(IWICPalette *p) override { return !pal ? (HRESULT)WINCODEC_ERR_PALETTEUNAVAILABLE : p ? p->InitializeFromPalette(pal) : E_INVALIDARG; }
    HRESULT M(SetPalette)(IWICPalette *p) override { palette *q = NEW palette; if (!q) return E_OUTOFMEMORY; const HRESULT r = q->InitializeFromPalette(p); if (FAILED(r)) { q->Release(); return r; } if (pal) pal->Release(); pal = q; return S_OK; }
    HRESULT M(SetResolution)(double x, double y) override { dx = x; dy = y; return S_OK; }
    struct lock : com<IWICBitmapLock> {
        bitmap *o; WICRect r; bool write; BYTE *p;
        ~lock() { if (write) InterlockedExchange(&o->locks, 0); else InterlockedDecrement(&o->locks); o->Release(); InterlockedDecrement(&g_objects); }
        void *is(REFIID i) override { return i == __uuidof(IWICBitmapLock) ? this : NULL; }
        HRESULT M(GetSize)(UINT *a, UINT *c) override { if (!a || !c) return E_INVALIDARG; *a = (UINT)r.Width; *c = (UINT)r.Height; return S_OK; }
        HRESULT M(GetStride)(UINT *s) override { if (!s) return E_INVALIDARG; *s = o->stride; return S_OK; }
        HRESULT M(GetDataPointer)(UINT *n, BYTE **q) override { if (!n || !q) return E_INVALIDARG; *n = r.Height ? o->stride * (UINT)(r.Height - 1) + (UINT)rowbytes(o->f, (UINT)r.Width) : 0; *q = p; return S_OK; }
        HRESULT M(GetPixelFormat)(WICPixelFormatGUID *g) override { return o->GetPixelFormat(g); }
    };
    HRESULT M(Lock)(const WICRect *pr, DWORD flags, IWICBitmapLock **out) override
    {
        WICRect r;
        if (!out) return E_INVALIDARG;
        *out = NULL;
        if (!(flags & 3) || !rect_ok(pr, w, h, &r) || (fmts[f].bpp < 8 && r.X % 8)) return E_INVALIDARG;
        const bool wt = flags & WICBitmapLockWrite;
        for (;;) { const LONG n = locks; if (wt ? n != 0 : n < 0) return WINCODEC_ERR_ALREADYLOCKED; if (InterlockedCompareExchange(&locks, wt ? -1 : n + 1, n) == n) break; }
        lock *l = NEW lock;
        if (!l) { if (wt) locks = 0; else InterlockedDecrement(&locks); return E_OUTOFMEMORY; }
        InterlockedIncrement(&g_objects); AddRef(); l->o = this; l->r = r; l->write = wt; l->p = b + (size_t)r.Y * stride + rowbytes(f, (UINT)r.X); *out = l;
        return S_OK;
    }
};

/* ==== streams ============================================================== */
struct stream : com<IWICStream> {
    enum { NONE, MEM, FILE_, INNER } k; BYTE *p; UINT64 n, at, base; HANDLE fh; IStream *in; bool writes; DWORD access;
    stream() { fh = INVALID_HANDLE_VALUE; InterlockedIncrement(&g_objects); }
    ~stream() { if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh); let_go(in); InterlockedDecrement(&g_objects); }
    void *is(REFIID r) override { return r == __uuidof(ISequentialStream) || r == __uuidof(IStream) || r == __uuidof(IWICStream) ? this : NULL; }
    HRESULT M(InitializeFromIStream)(IStream *s) override { if (!s) return E_INVALIDARG; if (k) return WINCODEC_ERR_WRONGSTATE; in = held(s); k = INNER; n = ~0ull; return S_OK; }
    HRESULT M(InitializeFromFilename)(LPCWSTR f, DWORD a) override
    {
        if (!f) return E_INVALIDARG;
        if (k) return WINCODEC_ERR_WRONGSTATE;
        const bool w = a & GENERIC_WRITE;
        fh = CreateFileW(f, a & (GENERIC_READ | GENERIC_WRITE), w ? 0 : FILE_SHARE_READ, NULL, w ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (fh == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
        k = FILE_; writes = w; access = a;
        return S_OK;
    }
    HRESULT M(InitializeFromMemory)(BYTE *b, DWORD z) override { if (!b) return E_INVALIDARG; if (k) return WINCODEC_ERR_WRONGSTATE; p = b; n = z; k = MEM; writes = true; return S_OK; }
    HRESULT M(InitializeFromIStreamRegion)(IStream *s, ULARGE_INTEGER o, ULARGE_INTEGER z) override { if (!s) return E_INVALIDARG; if (k) return WINCODEC_ERR_WRONGSTATE; in = held(s); k = INNER; base = o.QuadPart; n = z.QuadPart; return S_OK; }
    HRESULT M(Read)(void *b, ULONG c, ULONG *g) override
    {
        ULONG got = 0; HRESULT h = S_OK;
        if (!b) return E_INVALIDARG;
        if (k == NONE) return WINCODEC_ERR_NOTINITIALIZED;
        if (k == MEM) { got = at < n ? (ULONG)(n - at < c ? n - at : c) : 0; memcpy(b, p + at, got); }
        else if (k == FILE_) { DWORD q = 0; if (!ReadFile(fh, b, c, &q, NULL)) h = HRESULT_FROM_WIN32(GetLastError()); got = q; }
        else { LARGE_INTEGER o; if (n != ~0ull) { o.QuadPart = (LONGLONG)(base + at); if (FAILED(h = in->Seek(o, STREAM_SEEK_SET, NULL))) return h; if (at >= n) c = 0; else if (c > n - at) c = (ULONG)(n - at); } h = in->Read(b, c, &got); }
        at += got; if (g) *g = got;
        return FAILED(h) ? h : got < c ? S_FALSE : S_OK;
    }
    HRESULT M(Write)(const void *b, ULONG c, ULONG *g) override
    {
        ULONG got = 0; HRESULT h = S_OK;
        if (!b) return E_INVALIDARG;
        if (k == NONE) return WINCODEC_ERR_NOTINITIALIZED;
        if (k == MEM) { if (at > n || c > n - at) return STG_E_MEDIUMFULL; memcpy(p + at, b, c); got = c; }
        else if (k == FILE_) { DWORD q = 0; if (!WriteFile(fh, b, c, &q, NULL)) h = HRESULT_FROM_WIN32(GetLastError()); got = q; }
        else { if (n != ~0ull) return STG_E_ACCESSDENIED; h = in->Write(b, c, &got); }
        at += got; if (g) *g = got;
        return h;
    }
    HRESULT M(Seek)(LARGE_INTEGER d, DWORD o, ULARGE_INTEGER *np) override
    {
        if (k == NONE) return WINCODEC_ERR_NOTINITIALIZED;
        if (k == FILE_) { LARGE_INTEGER q; if (!SetFilePointerEx(fh, d, &q, o)) return HRESULT_FROM_WIN32(GetLastError()); at = (UINT64)q.QuadPart; if (np) np->QuadPart = at; return S_OK; }
        if (k == INNER && n == ~0ull) return in->Seek(d, o, np);
        const INT64 q = (o == STREAM_SEEK_SET ? 0 : o == STREAM_SEEK_CUR ? (INT64)at : (INT64)n) + d.QuadPart;
        if (q < 0 || (UINT64)q > n) return E_INVALIDARG;
        at = (UINT64)q; if (np) np->QuadPart = at;
        return S_OK;
    }
    HRESULT M(SetSize)(ULARGE_INTEGER z) override { if (k == INNER && n == ~0ull) return in->SetSize(z); if (k == FILE_ && writes) { LARGE_INTEGER a, zero; zero.QuadPart = 0; a.QuadPart = (LONGLONG)at; LARGE_INTEGER q; q.QuadPart = (LONGLONG)z.QuadPart; (void)zero; const bool ok = SetFilePointerEx(fh, q, NULL, FILE_BEGIN) && SetEndOfFile(fh); SetFilePointerEx(fh, a, NULL, FILE_BEGIN); return ok ? S_OK : E_FAIL; } return E_NOTIMPL; }
    HRESULT M(CopyTo)(IStream *d, ULARGE_INTEGER c, ULARGE_INTEGER *r, ULARGE_INTEGER *w) override
    {
        BYTE b[4096]; UINT64 a = 0, z = 0; HRESULT h = S_OK;
        if (!d) return E_INVALIDARG;
        while (a < c.QuadPart) { ULONG g = 0, q = 0; const UINT64 l = c.QuadPart - a; h = Read(b, l < sizeof b ? (ULONG)l : (ULONG)sizeof b, &g); if (FAILED(h) || !g) break; a += g; if (FAILED(h = d->Write(b, g, &q))) break; z += q; }
        if (r) r->QuadPart = a;
        if (w) w->QuadPart = z;
        return FAILED(h) ? h : S_OK;
    }
    HRESULT M(Commit)(DWORD f) override { return k == INNER ? in->Commit(f) : S_OK; }
    HRESULT M(Revert)() override { return E_NOTIMPL; }
    HRESULT M(LockRegion)(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT M(UnlockRegion)(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT M(Stat)(STATSTG *s, DWORD f) override
    {
        if (!s) return E_INVALIDARG;
        if (k == NONE) return WINCODEC_ERR_NOTINITIALIZED;
        if (k == INNER && n == ~0ull) return in->Stat(s, f);
        memset(s, 0, sizeof *s); s->type = STGTY_STREAM; s->cbSize.QuadPart = n; if (k == FILE_) { LARGE_INTEGER z; GetFileSizeEx(fh, &z); s->cbSize.QuadPart = (UINT64)z.QuadPart; }
        return S_OK;
    }
    HRESULT M(Clone)(IStream **o) override { if (o) *o = NULL; return E_NOTIMPL; }
};
static HRESULT read_all(IStream *s, BYTE **o, UINT32 *n)       /* from its beginning, as decoders do */
{
    BYTE *b = NULL; size_t cap = 0, z = 0; LARGE_INTEGER zero; zero.QuadPart = 0; HRESULT h = s->Seek(zero, STREAM_SEEK_SET, NULL);
    if (FAILED(h)) return h;
    for (;;) {
        if (cap - z < 65536) { cap = cap ? cap * 2 : 262144; BYTE *q = cap < 0x40000000 ? (BYTE *)realloc(b, cap) : NULL; if (!q) { free(b); return E_OUTOFMEMORY; } b = q; }
        ULONG g = 0; h = s->Read(b + z, (ULONG)(cap - z), &g);
        if (FAILED(h)) { free(b); return h; }
        if (!g) break;
        z += g;
    }
    *o = b; *n = (UINT32)z;
    return S_OK;
}

/* ==== decoding ============================================================= */
struct frame : whole<IWICBitmapFrameDecode> {
    HRESULT M(GetMetadataQueryReader)(IWICMetadataQueryReader **o) override { if (!o) return E_INVALIDARG; *o = NULL; return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    HRESULT M(GetColorContexts)(UINT, IWICColorContext **, UINT *n) override { if (!n) return E_INVALIDARG; *n = 0; return S_OK; }
    HRESULT M(GetThumbnail)(IWICBitmapSource **o) override { if (!o) return E_INVALIDARG; *o = NULL; return WINCODEC_ERR_CODECNOTHUMBNAIL; }
};
static const struct codec { const GUID *box, *cls; int (*read)(const uint8_t *, uint32_t, picture *); } codecs[] = {
    { &GUID_ContainerFormatPng, &CLSID_WICPngDecoder, pic_png }, { &GUID_ContainerFormatJpeg, &CLSID_WICJpegDecoder, pic_jpeg }, { &GUID_ContainerFormatBmp, &CLSID_WICBmpDecoder, pic_bmp } };
static int sniff(const BYTE *p, UINT32 n) { return n >= 8 && !memcmp(p, "\x89PNG\r\n\x1a\n", 8) ? 0 : n >= 3 && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF ? 1 : n >= 26 && p[0] == 'B' && p[1] == 'M' ? 2 : -1; }
struct decoder : com<IWICBitmapDecoder> {
    int k = -1; frame *f = NULL;                              /* k: which codec, fixed when the program asked for one */
    decoder() { InterlockedIncrement(&g_objects); }
    ~decoder() { if (f) f->Release(); InterlockedDecrement(&g_objects); }
    void *is(REFIID r) override { return r == __uuidof(IWICBitmapDecoder) ? this : NULL; }
    HRESULT M(QueryCapability)(IStream *s, DWORD *c) override { if (!s || !c) return E_INVALIDARG; BYTE b[32]; ULONG g = 0; LARGE_INTEGER z; ULARGE_INTEGER at; z.QuadPart = 0; s->Seek(z, STREAM_SEEK_CUR, &at); s->Read(b, sizeof b, &g); z.QuadPart = (LONGLONG)at.QuadPart; s->Seek(z, STREAM_SEEK_SET, NULL); const int q = sniff(b, g); *c = q >= 0 && (k < 0 || q == k) ? WICBitmapDecoderCapabilityCanDecodeAllImages : 0; return S_OK; }
    HRESULT M(Initialize)(IStream *s, WICDecodeOptions) override
    {
        BYTE *b; UINT32 n; picture p;
        if (!s) return E_INVALIDARG;
        if (f) return WINCODEC_ERR_WRONGSTATE;
        const HRESULT h = read_all(s, &b, &n); if (FAILED(h)) return h;
        const int q = sniff(b, n); memset(&p, 0, sizeof p);
        if (q < 0 || (k >= 0 && k != q)) { free(b); return k < 0 ? WINCODEC_ERR_COMPONENTNOTFOUND : q < 0 ? WINCODEC_ERR_UNKNOWNIMAGEFORMAT : WINCODEC_ERR_BADHEADER; }
        k = q; const int r = codecs[q].read(b, n, &p); free(b);
        if (r) return WINCODEC_ERR_BADIMAGE;
        if (!(f = NEW frame)) { free(p.px); return E_OUTOFMEMORY; }
        f->w = (UINT)p.w; f->h = (UINT)p.h; f->px = p.px; f->dx = p.dpix; f->dy = p.dpiy; f->f = p.kind == PIC_BGRA ? F_BGRA : p.kind == PIC_BGRX ? F_BGR32 : p.kind == PIC_GRAY ? F_GRAY8 : F_BGR24;
        return S_OK;
    }
    HRESULT M(GetContainerFormat)(GUID *g) override { if (!g) return E_INVALIDARG; if (k < 0) return WINCODEC_ERR_NOTINITIALIZED; *g = *codecs[k].box; return S_OK; }
    HRESULT M(GetDecoderInfo)(IWICBitmapDecoderInfo **o) override { if (o) *o = NULL; return E_NOTIMPL; }
    HRESULT M(CopyPalette)(IWICPalette *) override { return WINCODEC_ERR_PALETTEUNAVAILABLE; }
    HRESULT M(GetMetadataQueryReader)(IWICMetadataQueryReader **o) override { if (o) *o = NULL; return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    HRESULT M(GetPreview)(IWICBitmapSource **o) override { if (o) *o = NULL; return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    HRESULT M(GetColorContexts)(UINT, IWICColorContext **, UINT *n) override { if (!n) return E_INVALIDARG; *n = 0; return S_OK; }
    HRESULT M(GetThumbnail)(IWICBitmapSource **o) override { if (o) *o = NULL; return WINCODEC_ERR_CODECNOTHUMBNAIL; }
    HRESULT M(GetFrameCount)(UINT *n) override { if (!n) return E_INVALIDARG; if (!f) return WINCODEC_ERR_NOTINITIALIZED; *n = 1; return S_OK; }
    HRESULT M(GetFrame)(UINT i, IWICBitmapFrameDecode **o) override { if (!o) return E_INVALIDARG; *o = NULL; if (!f) return WINCODEC_ERR_NOTINITIALIZED; if (i) return WINCODEC_ERR_FRAMEMISSING; *o = held(f); return S_OK; }
};

/* ==== writing PNG ========================================================== */
struct options : com<IPropertyBag2> {                        /* the encoder's options: taken and not looked at */
    void *is(REFIID r) override { return r == __uuidof(IPropertyBag2) ? this : NULL; }
    HRESULT M(Read)(ULONG, PROPBAG2 *, IErrorLog *, VARIANT *, HRESULT *) override { return E_NOTIMPL; }
    HRESULT M(Write)(ULONG, PROPBAG2 *, VARIANT *) override { return S_OK; }
    HRESULT M(CountProperties)(ULONG *n) override { if (!n) return E_INVALIDARG; *n = 0; return S_OK; }
    HRESULT M(GetPropertyInfo)(ULONG, ULONG, PROPBAG2 *, ULONG *n) override { if (n) *n = 0; return S_OK; }
    HRESULT M(LoadObject)(LPCOLESTR, DWORD, IUnknown *, IErrorLog *) override { return E_NOTIMPL; }
};
struct encoder;
struct frame_out : com<IWICBitmapFrameEncode> {
    encoder *e; UINT w = 0, h = 0, y = 0; int f = F_BGRA; double dx = 72, dy = 72; bool ready = false, done = false; UINT32 *px = NULL; WICColor *pal = NULL;
    ~frame_out();
    void *is(REFIID r) override { return r == __uuidof(IWICBitmapFrameEncode) ? this : NULL; }
    HRESULT M(Initialize)(IPropertyBag2 *) override { if (ready) return WINCODEC_ERR_WRONGSTATE; ready = true; return S_OK; }
    HRESULT M(SetSize)(UINT a, UINT b) override { if (!ready) return WINCODEC_ERR_NOTINITIALIZED; if (px) return WINCODEC_ERR_WRONGSTATE; if (!a || !b || a > MAXSIDE || b > MAXSIDE) return WINCODEC_ERR_VALUEOUTOFRANGE; w = a; h = b; return S_OK; }
    HRESULT M(SetResolution)(double x, double z) override { if (!ready) return WINCODEC_ERR_NOTINITIALIZED; dx = x; dy = z; return S_OK; }
    HRESULT M(SetPixelFormat)(WICPixelFormatGUID *g) override
    {
        if (!g) return E_INVALIDARG;
        if (!ready) return WINCODEC_ERR_NOTINITIALIZED;
        if (px) return WINCODEC_ERR_WRONGSTATE;
        const int q = fmt_of(*g); f = q == F_BGRA || q == F_BGR24 || q == F_GRAY8 ? q : q >= 0 && !fmts[q].alpha && q != F_INDEX8 ? (fmts[q].channels == 1 ? F_GRAY8 : F_BGR24) : F_BGRA;      /* the nearest that is written */
        *g = *fmts[f].id;
        return S_OK;
    }
    HRESULT M(SetColorContexts)(UINT, IWICColorContext **) override { return S_OK; }      /* not written */
    HRESULT M(SetPalette)(IWICPalette *) override { return ready ? S_OK : WINCODEC_ERR_NOTINITIALIZED; }
    HRESULT M(SetThumbnail)(IWICBitmapSource *) override { return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    bool room() { if (!px) px = (UINT32 *)calloc((size_t)w * h, 4); return px != NULL; }
    HRESULT M(WritePixels)(UINT lines, UINT stride, UINT size, BYTE *p) override
    {
        if (!p || !lines) return E_INVALIDARG;
        if (!ready || !w) return WINCODEC_ERR_NOTINITIALIZED;
        if (done) return WINCODEC_ERR_WRONGSTATE;
        if (lines > h - y) return WINCODEC_ERR_CODECTOOMANYSCANLINES;
        const WICRect r = { 0, 0, (INT)w, (INT)lines }; if (!room_ok(f, r, stride, size)) return E_INVALIDARG;
        if (!room()) return E_OUTOFMEMORY;
        for (UINT i = 0; i < lines; i++, y++) rd(f, p + (size_t)stride * i, px + (size_t)y * w, w, NULL);
        return S_OK;
    }
    HRESULT M(WriteSource)(IWICBitmapSource *s, WICRect *pr) override
    {
        UINT sw, sh; WICRect r; GUID g; HRESULT q;
        if (!s) return E_INVALIDARG;
        if (!ready) return WINCODEC_ERR_NOTINITIALIZED;
        if (done) return WINCODEC_ERR_WRONGSTATE;
        if (FAILED(q = s->GetSize(&sw, &sh)) || FAILED(q = s->GetPixelFormat(&g))) return q;
        if (!rect_ok(pr, sw, sh, &r)) return E_INVALIDARG;
        if (!w) { if (FAILED(q = SetSize((UINT)r.Width, (UINT)r.Height))) return q; SetPixelFormat(&g); }
        if ((UINT)r.Width != w || (UINT)r.Height > h - y) return WINCODEC_ERR_SOURCERECTDOESNOTMATCHDIMENSIONS;
        if (!room()) return E_OUTOFMEMORY;
        if (SUCCEEDED(q = read32(s, r, px + (size_t)y * w))) y += (UINT)r.Height;
        return q;
    }
    HRESULT M(Commit)() override;
    HRESULT M(GetMetadataQueryWriter)(IWICMetadataQueryWriter **o) override { if (o) *o = NULL; return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
};
struct encoder : com<IWICBitmapEncoder> {
    IStream *s = NULL; int frames = 0; bool written = false, done = false;
    encoder() { InterlockedIncrement(&g_objects); }
    ~encoder() { let_go(s); InterlockedDecrement(&g_objects); }
    void *is(REFIID r) override { return r == __uuidof(IWICBitmapEncoder) ? this : NULL; }
    HRESULT M(Initialize)(IStream *q, WICBitmapEncoderCacheOption) override { if (!q) return E_INVALIDARG; if (s) return WINCODEC_ERR_WRONGSTATE; s = held(q); return S_OK; }
    HRESULT M(GetContainerFormat)(GUID *g) override { if (!g) return E_INVALIDARG; *g = GUID_ContainerFormatPng; return S_OK; }
    HRESULT M(GetEncoderInfo)(IWICBitmapEncoderInfo **o) override { if (o) *o = NULL; return E_NOTIMPL; }
    HRESULT M(SetColorContexts)(UINT, IWICColorContext **) override { return S_OK; }
    HRESULT M(SetPalette)(IWICPalette *) override { return s ? S_OK : WINCODEC_ERR_NOTINITIALIZED; }
    HRESULT M(SetThumbnail)(IWICBitmapSource *) override { return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    HRESULT M(SetPreview)(IWICBitmapSource *) override { return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    HRESULT M(CreateNewFrame)(IWICBitmapFrameEncode **o, IPropertyBag2 **b) override
    {
        if (!o) return E_INVALIDARG;
        *o = NULL; if (b) *b = NULL;
        if (!s) return WINCODEC_ERR_NOTINITIALIZED;
        if (frames) return WINCODEC_ERR_UNSUPPORTEDOPERATION;
        frame_out *f = NEW frame_out; if (!f) return E_OUTOFMEMORY;
        AddRef(); f->e = this; frames++; *o = f;
        if (b) *b = NEW options;
        return S_OK;
    }
    HRESULT M(Commit)() override { if (!s) return WINCODEC_ERR_NOTINITIALIZED; if (!frames) return WINCODEC_ERR_FRAMEMISSING; if (!written || done) return WINCODEC_ERR_WRONGSTATE; done = true; s->Commit(STGC_DEFAULT); let_go(s); return S_OK; }
    HRESULT M(GetMetadataQueryWriter)(IWICMetadataQueryWriter **o) override { if (o) *o = NULL; return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
};
frame_out::~frame_out() { free(px); if (e) e->Release(); }
HRESULT frame_out::Commit()
{
    if (!ready) return WINCODEC_ERR_NOTINITIALIZED;
    if (!px || y != h || done || !e->s) return WINCODEC_ERR_WRONGSTATE;
    const int ch = f == F_GRAY8 ? 1 : f == F_BGR24 ? 3 : 4; BYTE *b = (BYTE *)malloc((size_t)w * (size_t)ch * h);
    if (!b) return E_OUTOFMEMORY;
    for (UINT i = 0; i < h; i++) wr(ch == 1 ? F_GRAY8 : ch == 3 ? F_RGB24 : F_RGBA, px + (size_t)i * w, b + (size_t)i * w * (size_t)ch, w);
    size_t n = 0; uint8_t *z = png_encode(b, (int)w, (int)h, ch, (size_t)w * (size_t)ch, dx, dy, &n);
    free(b);
    if (!z) return E_OUTOFMEMORY;
    ULONG g = 0; const HRESULT r = e->s->Write(z, (ULONG)n, &g);
    free(z);
    if (FAILED(r) || g != n) return FAILED(r) ? r : WINCODEC_ERR_STREAMWRITE;
    done = e->written = true;
    return S_OK;
}

/* ==== the rest ============================================================= */
struct colours : com<IWICColorContext> {                     /* holds a profile; nothing here applies it */
    WICColorContextType t = WICColorContextUninitialized; BYTE *p = NULL; UINT n = 0, exif = 0;
    ~colours() { free(p); }
    void *is(REFIID r) override { return r == __uuidof(IWICColorContext) ? this : NULL; }
    HRESULT M(InitializeFromFilename)(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT M(InitializeFromMemory)(const BYTE *b, UINT z) override { if (!b) return E_INVALIDARG; if (t) return WINCODEC_ERR_WRONGSTATE; if (!(p = (BYTE *)malloc(z + 1))) return E_OUTOFMEMORY; memcpy(p, b, z); n = z; t = WICColorContextProfile; return S_OK; }
    HRESULT M(InitializeFromExifColorSpace)(UINT v) override { if (t) return WINCODEC_ERR_WRONGSTATE; exif = v; t = WICColorContextExifColorSpace; return S_OK; }
    HRESULT M(GetType)(WICColorContextType *o) override { if (!o) return E_INVALIDARG; *o = t; return S_OK; }
    HRESULT M(GetProfileBytes)(UINT z, BYTE *b, UINT *a) override { if (t != WICColorContextProfile) return WINCODEC_ERR_NOTINITIALIZED; if (a) *a = n; if (!b) return a ? S_OK : E_INVALIDARG; if (z < n) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER); memcpy(b, p, n); return S_OK; }
    HRESULT M(GetExifColorSpace)(UINT *o) override { if (!o) return E_INVALIDARG; *o = exif; return S_OK; }
};
struct formatinfo : com<IWICPixelFormatInfo2> {
    int f;
    void *is(REFIID r) override { return r == __uuidof(IWICComponentInfo) || r == __uuidof(IWICPixelFormatInfo) || r == __uuidof(IWICPixelFormatInfo2) ? this : NULL; }
    static HRESULT put(const WCHAR *s, UINT n, WCHAR *o, UINT *a) { const UINT l = (UINT)lstrlenW(s) + 1; if (a) *a = l; if (!o) return a ? S_OK : E_INVALIDARG; if (n < l) return WINCODEC_ERR_INSUFFICIENTBUFFER; memcpy(o, s, l * 2); return S_OK; }
    HRESULT M(GetComponentType)(WICComponentType *t) override { if (!t) return E_INVALIDARG; *t = WICPixelFormat; return S_OK; }
    HRESULT M(GetCLSID)(CLSID *c) override { if (!c) return E_INVALIDARG; *c = *fmts[f].id; return S_OK; }
    HRESULT M(GetSigningStatus)(DWORD *s) override { if (!s) return E_INVALIDARG; *s = WICComponentSigned; return S_OK; }
    HRESULT M(GetAuthor)(UINT n, WCHAR *o, UINT *a) override { return put(L"Portals", n, o, a); }
    HRESULT M(GetVendorGUID)(GUID *g) override { if (!g) return E_INVALIDARG; memset(g, 0, sizeof *g); return S_OK; }
    HRESULT M(GetVersion)(UINT n, WCHAR *o, UINT *a) override { return put(L"1.0.0.0", n, o, a); }
    HRESULT M(GetSpecVersion)(UINT n, WCHAR *o, UINT *a) override { return put(L"1.0.0.0", n, o, a); }
    HRESULT M(GetFriendlyName)(UINT n, WCHAR *o, UINT *a) override { return put(fmts[f].name, n, o, a); }
    HRESULT M(GetFormatGUID)(GUID *g) override { return GetCLSID(g); }
    HRESULT M(GetColorContext)(IWICColorContext **o) override { if (o) *o = NULL; return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    HRESULT M(GetBitsPerPixel)(UINT *n) override { if (!n) return E_INVALIDARG; *n = (UINT)fmts[f].bpp; return S_OK; }
    HRESULT M(GetChannelCount)(UINT *n) override { if (!n) return E_INVALIDARG; *n = (UINT)fmts[f].channels; return S_OK; }
    HRESULT M(GetChannelMask)(UINT i, UINT z, BYTE *b, UINT *a) override
    {
        const UINT n = (UINT)(fmts[f].bpp + 7) / 8, bits = f == F_565 || f == F_555 ? 5 : fmts[f].bpp < 8 ? 1 : (UINT)fmts[f].bpp / (UINT)(fmts[f].bpp == 32 ? 4 : fmts[f].channels);
        if (i >= (UINT)fmts[f].channels) return E_INVALIDARG;
        if (a) *a = n;
        if (!b) return a ? S_OK : E_INVALIDARG;
        if (z < n) return E_INVALIDARG;
        UINT from = i * bits, k = bits; if (f == F_565) { from = i == 0 ? 0 : i == 1 ? 5 : 11; k = i == 1 ? 6 : 5; }
        memset(b, 0, n); for (UINT q = from; q < from + k; q++) b[q / 8] |= (BYTE)(1 << q % 8);
        return S_OK;
    }
    HRESULT M(SupportsTransparency)(WINBOOL *o) override { if (!o) return E_INVALIDARG; *o = fmts[f].alpha; return S_OK; }
    HRESULT M(GetNumericRepresentation)(WICPixelFormatNumericRepresentation *o) override { if (!o) return E_INVALIDARG; *o = f == F_INDEX8 ? WICPixelFormatNumericRepresentationIndexed : WICPixelFormatNumericRepresentationUnsignedInteger; return S_OK; }
};

struct factory : com<IWICImagingFactory2> {
    factory() { InterlockedIncrement(&g_objects); }
    ~factory() { InterlockedDecrement(&g_objects); }
    void *is(REFIID r) override { return r == __uuidof(IWICImagingFactory) || r == __uuidof(IWICImagingFactory2) ? this : NULL; }
    HRESULT M(CreateDecoderFromStream)(IStream *s, const GUID *, WICDecodeOptions o, IWICBitmapDecoder **d) override
    { if (!d) return E_INVALIDARG; *d = NULL; if (!s) return E_INVALIDARG; decoder *q = NEW decoder; if (!q) return E_OUTOFMEMORY; const HRESULT h = q->Initialize(s, o); if (FAILED(h)) q->Release(); else *d = q; return h; }
    HRESULT M(CreateDecoderFromFilename)(LPCWSTR f, const GUID *v, DWORD a, WICDecodeOptions o, IWICBitmapDecoder **d) override
    { if (!d || !f) return E_INVALIDARG; *d = NULL; stream *s = NEW stream; if (!s) return E_OUTOFMEMORY; HRESULT h = s->InitializeFromFilename(f, a & ~GENERIC_WRITE ? a & ~GENERIC_WRITE : GENERIC_READ); if (SUCCEEDED(h)) h = CreateDecoderFromStream(s, v, o, d); s->Release(); return h; }
    HRESULT M(CreateDecoderFromFileHandle)(ULONG_PTR fh, const GUID *v, WICDecodeOptions o, IWICBitmapDecoder **d) override
    {
        if (!d) return E_INVALIDARG;
        *d = NULL; stream *s = NEW stream; if (!s) return E_OUTOFMEMORY;
        HANDLE c; if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)fh, GetCurrentProcess(), &c, 0, FALSE, DUPLICATE_SAME_ACCESS)) { s->Release(); return HRESULT_FROM_WIN32(GetLastError()); }
        s->fh = c; s->k = stream::FILE_; const HRESULT h = CreateDecoderFromStream(s, v, o, d); s->Release();
        return h;
    }
    HRESULT M(CreateComponentInfo)(REFCLSID c, IWICComponentInfo **o) override { if (!o) return E_INVALIDARG; *o = NULL; const int f = fmt_of(c); if (f < 0) return WINCODEC_ERR_COMPONENTNOTFOUND; formatinfo *i = NEW formatinfo; if (!i) return E_OUTOFMEMORY; i->f = f; *o = i; return S_OK; }
    HRESULT M(CreateDecoder)(REFGUID g, const GUID *, IWICBitmapDecoder **o) override { if (!o) return E_INVALIDARG; *o = NULL; for (int i = 0; i < 3; i++) if (*codecs[i].box == g) { decoder *d = NEW decoder; if (!d) return E_OUTOFMEMORY; d->k = i; *o = d; return S_OK; } return WINCODEC_ERR_COMPONENTNOTFOUND; }
    HRESULT M(CreateEncoder)(REFGUID g, const GUID *, IWICBitmapEncoder **o) override { if (!o) return E_INVALIDARG; *o = NULL; return g == GUID_ContainerFormatPng ? give(NEW encoder, o) : WINCODEC_ERR_COMPONENTNOTFOUND; }
    #define MAKE(name, I, T) HRESULT M(name)(I **o) override { return o ? give(NEW T, o) : E_INVALIDARG; }
    MAKE(CreatePalette, IWICPalette, palette) MAKE(CreateFormatConverter, IWICFormatConverter, converter) MAKE(CreateBitmapScaler, IWICBitmapScaler, scaler) MAKE(CreateBitmapClipper, IWICBitmapClipper, clipper)
    MAKE(CreateBitmapFlipRotator, IWICBitmapFlipRotator, rotator) MAKE(CreateStream, IWICStream, stream) MAKE(CreateColorContext, IWICColorContext, colours)
    HRESULT M(CreateColorTransformer)(IWICColorTransform **o) override { if (o) *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateBitmap)(UINT w, UINT h, REFWICPixelFormatGUID f, WICBitmapCreateCacheOption, IWICBitmap **o) override { if (!o) return E_INVALIDARG; bitmap *b; const HRESULT r = bitmap::make(w, h, fmt_of(f), &b); *o = b; return r; }
    HRESULT M(CreateBitmapFromSource)(IWICBitmapSource *s, WICBitmapCreateCacheOption, IWICBitmap **o) override { UINT w, h; if (!o) return E_INVALIDARG; *o = NULL; if (!s) return E_INVALIDARG; const HRESULT r = s->GetSize(&w, &h); return FAILED(r) ? r : CreateBitmapFromSourceRect(s, 0, 0, w, h, o); }
    HRESULT M(CreateBitmapFromSourceRect)(IWICBitmapSource *s, UINT x, UINT y, UINT w, UINT h, IWICBitmap **o) override
    {
        GUID g; bitmap *b; if (!o) return E_INVALIDARG; *o = NULL; if (!s) return E_INVALIDARG;
        HRESULT r = s->GetPixelFormat(&g); if (FAILED(r) || FAILED(r = bitmap::make(w, h, fmt_of(g), &b))) return r;
        const WICRect q = { (INT)x, (INT)y, (INT)w, (INT)h }; r = s->CopyPixels(&q, b->stride, b->stride * h, b->b);
        if (b->f == F_INDEX8) { palette *p = NEW palette; if (p) { if (SUCCEEDED(s->CopyPalette(p))) b->SetPalette(p); p->Release(); } }
        s->GetResolution(&b->dx, &b->dy);
        if (FAILED(r)) b->Release(); else *o = b;
        return r;
    }
    HRESULT M(CreateBitmapFromMemory)(UINT w, UINT h, REFWICPixelFormatGUID f, UINT st, UINT z, BYTE *p, IWICBitmap **o) override
    {
        bitmap *b; if (!o) return E_INVALIDARG; *o = NULL; if (!p) return E_INVALIDARG;
        const HRESULT r = bitmap::make(w, h, fmt_of(f), &b); if (FAILED(r)) return r;
        const WICRect q = { 0, 0, (INT)w, (INT)h }; if (!room_ok(b->f, q, st, z)) { b->Release(); return E_INVALIDARG; }
        for (UINT y = 0; y < h; y++) memcpy(b->b + (size_t)y * b->stride, p + (size_t)y * st, rowbytes(b->f, w));
        *o = b;
        return S_OK;
    }
    static HRESULT dib(HBITMAP m, UINT32 **px, int *w, int *h, int *bpp)
    {
        BITMAP bm; if (!m || !GetObjectW(m, sizeof bm, &bm)) return E_INVALIDARG;
        *w = bm.bmWidth; *h = bm.bmHeight < 0 ? -bm.bmHeight : bm.bmHeight; *bpp = bm.bmBitsPixel;
        if (*w <= 0 || *h <= 0 || *w > MAXSIDE || *h > MAXSIDE) return E_INVALIDARG;
        BITMAPINFO bi; memset(&bi, 0, sizeof bi); bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = *w; bi.bmiHeader.biHeight = -*h; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        if (!(*px = (UINT32 *)calloc((size_t)*w * (size_t)*h, 4))) return E_OUTOFMEMORY;
        const HDC dc = GetDC(NULL); const int n = GetDIBits(dc, m, 0, (UINT)*h, *px, &bi, DIB_RGB_COLORS); ReleaseDC(NULL, dc);
        if (!n) { free(*px); return E_FAIL; }
        return S_OK;
    }
    HRESULT M(CreateBitmapFromHBITMAP)(HBITMAP m, HPALETTE, WICBitmapAlphaChannelOption a, IWICBitmap **o) override
    {
        UINT32 *px; int w, h, bpp; if (!o) return E_INVALIDARG; *o = NULL;
        HRESULT r = dib(m, &px, &w, &h, &bpp); if (FAILED(r)) return r;
        const GUID &g = bpp != 32 || a == WICBitmapIgnoreAlpha ? GUID_WICPixelFormat32bppBGR : a == WICBitmapUsePremultipliedAlpha ? GUID_WICPixelFormat32bppPBGRA : GUID_WICPixelFormat32bppBGRA;
        r = CreateBitmapFromMemory((UINT)w, (UINT)h, g, (UINT)w * 4, (UINT)(w * h * 4), (BYTE *)px, o); free(px);
        return r;
    }
    HRESULT M(CreateBitmapFromHICON)(HICON i, IWICBitmap **o) override
    {
        ICONINFO ii; UINT32 *c = NULL, *m = NULL; int w, h, mw, mh, bpp; if (!o) return E_INVALIDARG; *o = NULL;
        if (!GetIconInfo(i, &ii)) return HRESULT_FROM_WIN32(GetLastError());
        HRESULT r = ii.hbmColor ? dib(ii.hbmColor, &c, &w, &h, &bpp) : E_NOTIMPL;
        if (SUCCEEDED(r)) {
            UINT32 any = 0; for (int k = 0; k < w * h; k++) any |= c[k] >> 24;
            if (!any) { const bool q = SUCCEEDED(dib(ii.hbmMask, &m, &mw, &mh, &bpp)) && mw == w && mh >= h; for (int k = 0; k < w * h; k++) c[k] = q && (m[k] & 1) ? 0 : c[k] | 0xFF000000u; free(m); }      /* an icon without alpha: its mask */
            r = CreateBitmapFromMemory((UINT)w, (UINT)h, GUID_WICPixelFormat32bppBGRA, (UINT)w * 4, (UINT)(w * h * 4), (BYTE *)c, o); free(c);
        }
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        return r;
    }
    HRESULT M(CreateComponentEnumerator)(DWORD, DWORD, IEnumUnknown **o) override { if (o) *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateFastMetadataEncoderFromDecoder)(IWICBitmapDecoder *, IWICFastMetadataEncoder **o) override { if (o) *o = NULL; return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    HRESULT M(CreateFastMetadataEncoderFromFrameDecode)(IWICBitmapFrameDecode *, IWICFastMetadataEncoder **o) override { if (o) *o = NULL; return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    HRESULT M(CreateQueryWriter)(REFGUID, const GUID *, IWICMetadataQueryWriter **o) override { if (o) *o = NULL; return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    HRESULT M(CreateQueryWriterFromReader)(IWICMetadataQueryReader *, const GUID *, IWICMetadataQueryWriter **o) override { if (o) *o = NULL; return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    HRESULT M(CreateImageEncoder)(ID2D1Device *, IWICImageEncoder **o) override { if (o) *o = NULL; return E_NOTIMPL; }
};

/* ==== the DLL ============================================================== */
struct classes : com<IClassFactory> {
    int what;                                                /* -1 the factory, else a decoder; 3 the PNG encoder */
    void *is(REFIID r) override { return r == __uuidof(IClassFactory) ? this : NULL; }
    HRESULT M(CreateInstance)(IUnknown *outer, REFIID r, void **o) override
    {
        if (!o) return E_POINTER;
        *o = NULL; if (outer) return CLASS_E_NOAGGREGATION;
        IUnknown *u; if (what < 0) u = NEW factory; else if (what == 3) u = NEW encoder; else { decoder *d = NEW decoder; if (d) d->k = what; u = d; }
        if (!u) return E_OUTOFMEMORY;
        const HRESULT h = u->QueryInterface(r, o); u->Release();
        return h;
    }
    HRESULT M(LockServer)(WINBOOL on) override { if (on) InterlockedIncrement(&g_objects); else InterlockedDecrement(&g_objects); return S_OK; }
};
extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID r, void **o)
{
    int k = -2;
    if (!o) return E_POINTER;
    *o = NULL;
    if (c == CLSID_WICImagingFactory1 || c == CLSID_WICImagingFactory2) k = -1;
    for (int i = 0; i < 3; i++) if (c == *codecs[i].cls) k = i;
    if (c == CLSID_WICPngEncoder) k = 3;
    if (k == -2) return CLASS_E_CLASSNOTAVAILABLE;
    classes *f = NEW classes; if (!f) return E_OUTOFMEMORY;
    f->what = k; const HRESULT h = f->QueryInterface(r, o); f->Release();
    return h;
}
extern "C" HRESULT WINAPI DllCanUnloadNow(void) { return g_objects ? S_FALSE : S_OK; }
extern "C" HRESULT WINAPI WICCreateImagingFactory_Proxy(UINT, IWICImagingFactory **o) { return o ? give(NEW factory, o) : E_INVALIDARG; }
extern "C" HRESULT WINAPI WICConvertBitmapSource(REFWICPixelFormatGUID dst, IWICBitmapSource *s, IWICBitmapSource **o)
{
    GUID g;
    if (!o) return E_INVALIDARG;
    *o = NULL; if (!s) return E_INVALIDARG;
    HRESULT h = s->GetPixelFormat(&g); if (FAILED(h)) return h;
    if (g == dst) { *o = held(s); return S_OK; }
    converter *c = NEW converter; if (!c) return E_OUTOFMEMORY;
    if (FAILED(h = c->Initialize(s, dst, WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom))) c->Release(); else *o = c;
    return h;
}
