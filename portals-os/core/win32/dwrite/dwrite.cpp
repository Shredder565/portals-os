/*
 * dwrite.cpp - dwrite.dll: DirectWrite's fonts, faces, metrics, outlines and glyph pictures.
 *
 * The system collection is what GDI enumerates (EnumFontFamiliesEx) and its files are what GetFontData gives, so both
 * see the same fonts; a program's own files come through its loaders or the in-memory loader. sfnt.h reads the files and
 * rasterises (grey or ClearType 3x1; no hinting). Bold and oblique faces that a family lacks are simulated, as in Windows.
 * The text half: text.h (IDWriteTextAnalyzer on the shaper that GDI and Uniscribe use) and layout.h (formats and layouts).
 * Not here: CFF (OpenType/PostScript) outlines, variable fonts, colour glyphs, font sets: those calls answer E_NOTIMPL or
 * DWRITE_E_NOCOLOR. See README.md.
 */
#include <initguid.h>
#include <windows.h>
#include <d2d1.h>
#include <dwrite_3.h>
#include <new>
#include "sfnt.h"
#include "../d2d1/vec.h"
#include "linebreak.h"
#include "shaping.h"

void *operator new(size_t n) { return calloc(1, n ? n : 1); }
void operator delete(void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
#define NEW new (std::nothrow)
void *operator new(size_t n, const std::nothrow_t &) noexcept { return calloc(1, n ? n : 1); }

template <class I> struct com : I {
    LONG refs = 1;
    virtual ~com() {}
    virtual bool is(REFIID r) = 0;
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override { const LONG n = InterlockedDecrement(&refs); if (!n) delete this; return (ULONG)n; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void **o) override { if (!o) return E_POINTER; if (r == __uuidof(IUnknown) || is(r)) { *o = this; AddRef(); return S_OK; } *o = NULL; return E_NOINTERFACE; }
};
template <class T, class U> static HRESULT give(T *made, U **out) { *out = made; return made ? S_OK : E_OUTOFMEMORY; }
#define M(name) STDMETHODCALLTYPE name

/* ==== a font file's bytes ================================================== */
struct bytes { LONG refs; uint8_t *p; uint32_t n; IUnknown *owner; };      /* owner: keeps memory that is not ours */
static bytes *bytes_new(uint8_t *p, uint32_t n) { bytes *b = NEW bytes; if (!b) { free(p); return NULL; } b->refs = 1; b->p = p; b->n = n; return b; }
static bytes *hold(bytes *b) { if (b) InterlockedIncrement(&b->refs); return b; }
static void drop(bytes *b) { if (b && !InterlockedDecrement(&b->refs)) { if (b->owner) b->owner->Release(); else free(b->p); delete b; } }

struct stream : com<IDWriteFontFileStream> {
    bytes *b;
    stream(bytes *x) : b(hold(x)) {}
    ~stream() { drop(b); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFontFileStream); }
    HRESULT M(ReadFileFragment)(const void **p, UINT64 o, UINT64 n, void **c) override { *c = NULL; if (o > b->n || n > b->n - o) { *p = NULL; return E_FAIL; } *p = b->p + o; return S_OK; }
    void M(ReleaseFileFragment)(void *) override {}
    HRESULT M(GetFileSize)(UINT64 *n) override { *n = b->n; return S_OK; }
    HRESULT M(GetLastWriteTime)(UINT64 *t) override { *t = 0; return S_OK; }
};

/* Files in memory: the key is the number of a file in this loader's list. */
struct fontfile;
struct memloader : com<IDWriteInMemoryFontFileLoader> {
    SRWLOCK l; bytes **v; UINT32 n;
    ~memloader() { for (UINT32 i = 0; i < n; i++) drop(v[i]); free(v); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFontFileLoader) || r == __uuidof(IDWriteInMemoryFontFileLoader); }
    int add(bytes *b)
    {
        AcquireSRWLockExclusive(&l);
        int k = -1;
        for (UINT32 i = 0; i < n; i++) if (v[i] == b) k = (int)i;
        if (k < 0) { bytes **q = (bytes **)realloc(v, sizeof *v * (n + 1)); if (q) { v = q; v[n] = hold(b); k = (int)n++; } }
        ReleaseSRWLockExclusive(&l);
        return k;
    }
    bytes *get(const void *key, UINT32 size) { UINT32 k; if (size != 4 || !key) return NULL; memcpy(&k, key, 4); AcquireSRWLockShared(&l); bytes *b = k < n ? hold(v[k]) : NULL; ReleaseSRWLockShared(&l); return b; }
    HRESULT M(CreateStreamFromKey)(const void *key, UINT32 size, IDWriteFontFileStream **s) override { *s = NULL; bytes *b = get(key, size); if (!b) return E_INVALIDARG; const HRESULT h = give(NEW stream(b), s); drop(b); return h; }
    HRESULT M(CreateInMemoryFontFileReference)(IDWriteFactory *, const void *data, UINT32 size, IUnknown *owner, IDWriteFontFile **f) override;
    UINT32 M(GetFileCount)() override { return n; }
};
static memloader *g_mem;                                    /* what the system's fonts and local files come from */

struct fontfile : com<IDWriteFontFile> {
    IDWriteFontFileLoader *ld; void *key; UINT32 kn; bytes *b;
    fontfile(IDWriteFontFileLoader *x, const void *k, UINT32 n) : ld(x), key(malloc(n + 1)), kn(n), b(NULL) { ld->AddRef(); if (key) memcpy(key, k, n); else kn = 0; }
    ~fontfile() { ld->Release(); free(key); drop(b); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFontFile); }
    HRESULT M(GetReferenceKey)(const void **k, UINT32 *n) override { *k = key; *n = kn; return S_OK; }
    HRESULT M(GetLoader)(IDWriteFontFileLoader **o) override { ld->AddRef(); *o = ld; return S_OK; }
    HRESULT M(Analyze)(WINBOOL *ok, DWRITE_FONT_FILE_TYPE *t, DWRITE_FONT_FACE_TYPE *ft, UINT32 *n) override
    {
        *ok = FALSE; *t = DWRITE_FONT_FILE_TYPE_UNKNOWN; if (ft) *ft = DWRITE_FONT_FACE_TYPE_UNKNOWN; *n = 0;
        bytes *q = load(this);
        if (!q) return E_FAIL;
        if ((*n = sfnt::faces(q->p, q->n))) { *ok = TRUE; const bool c = !memcmp(q->p, "ttcf", 4); *t = c ? DWRITE_FONT_FILE_TYPE_TRUETYPE_COLLECTION : DWRITE_FONT_FILE_TYPE_TRUETYPE; if (ft) *ft = c ? DWRITE_FONT_FACE_TYPE_TRUETYPE_COLLECTION : DWRITE_FONT_FACE_TYPE_TRUETYPE; }
        drop(q);
        return S_OK;
    }
    static bytes *load(IDWriteFontFile *f)                   /* the whole file, from whoever's loader it is */
    {
        const void *k; UINT32 n; IDWriteFontFileLoader *l = NULL; IDWriteFontFileStream *s = NULL; bytes *b = NULL;
        if (FAILED(f->GetReferenceKey(&k, &n)) || FAILED(f->GetLoader(&l))) return NULL;
        if (g_mem && l == (IDWriteFontFileLoader *)g_mem) b = g_mem->get(k, n);
        else if (SUCCEEDED(l->CreateStreamFromKey(k, n, &s)) && s) {
            UINT64 z = 0; const void *p; void *c = NULL;
            if (SUCCEEDED(s->GetFileSize(&z)) && z && z < 256u << 20 && SUCCEEDED(s->ReadFileFragment(&p, 0, z, &c))) {
                uint8_t *q = (uint8_t *)malloc((size_t)z);
                if (q) { memcpy(q, p, (size_t)z); b = bytes_new(q, (uint32_t)z); }
                s->ReleaseFileFragment(c);
            }
            s->Release();
        }
        l->Release();
        return b;
    }
};
static HRESULT file_of(bytes *b, IDWriteFontFile **o) { const int k = g_mem ? g_mem->add(b) : -1; *o = NULL; if (k < 0) return E_OUTOFMEMORY; const UINT32 key = (UINT32)k; return give(NEW fontfile(g_mem, &key, 4), o); }
HRESULT memloader::CreateInMemoryFontFileReference(IDWriteFactory *, const void *data, UINT32 size, IUnknown *owner, IDWriteFontFile **f)
{
    *f = NULL;
    if (!data || !size) return E_INVALIDARG;
    bytes *b;
    if (owner) { b = bytes_new((uint8_t *)data, size); if (b) { b->owner = owner; owner->AddRef(); } }
    else { uint8_t *p = (uint8_t *)malloc(size); if (!p) return E_OUTOFMEMORY; memcpy(p, data, size); b = bytes_new(p, size); }
    if (!b) return E_OUTOFMEMORY;
    const int k = add(b); drop(b);
    if (k < 0) return E_OUTOFMEMORY;
    const UINT32 key = (UINT32)k;
    return give(NEW fontfile(this, &key, 4), f);
}

/* ==== strings ============================================================== */
struct strings : com<IDWriteLocalizedStrings> {
    struct one { WCHAR loc[LOCALE_NAME_MAX_LENGTH]; WCHAR *s; } *v = NULL; UINT32 n = 0;
    ~strings() { for (UINT32 i = 0; i < n; i++) free(v[i].s); free(v); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteLocalizedStrings); }
    void add(const WCHAR *loc, const WCHAR *s, size_t k)
    {
        one *q = (one *)realloc(v, sizeof *v * (n + 1)); WCHAR *c = (WCHAR *)malloc((k + 1) * 2);
        if (q) v = q;
        if (!q || !c) { free(c); return; }
        memcpy(c, s, k * 2); c[k] = 0;
        lstrcpynW(v[n].loc, loc, LOCALE_NAME_MAX_LENGTH); v[n++].s = c;
    }
    UINT32 M(GetCount)() override { return n; }
    HRESULT M(FindLocaleName)(const WCHAR *l, UINT32 *i, WINBOOL *e) override { *e = FALSE; *i = ~0u; for (UINT32 k = 0; k < n; k++) if (!lstrcmpiW(v[k].loc, l)) { *i = k; *e = TRUE; break; } return S_OK; }
    static HRESULT put(const WCHAR *s, WCHAR *o, UINT32 z) { const UINT32 l = (UINT32)lstrlenW(s); if (l >= z) { if (z) *o = 0; return E_NOT_SUFFICIENT_BUFFER; } memcpy(o, s, (l + 1) * 2); return S_OK; }
    HRESULT M(GetLocaleNameLength)(UINT32 i, UINT32 *l) override { if (i >= n) { *l = ~0u; return E_FAIL; } *l = (UINT32)lstrlenW(v[i].loc); return S_OK; }
    HRESULT M(GetLocaleName)(UINT32 i, WCHAR *o, UINT32 z) override { return i < n ? put(v[i].loc, o, z) : E_FAIL; }
    HRESULT M(GetStringLength)(UINT32 i, UINT32 *l) override { if (i >= n) { *l = ~0u; return E_FAIL; } *l = (UINT32)lstrlenW(v[i].s); return S_OK; }
    HRESULT M(GetString)(UINT32 i, WCHAR *o, UINT32 z) override { return i < n ? put(v[i].s, o, z) : E_FAIL; }
};
static strings *one_string(const WCHAR *s) { strings *r = NEW strings; if (r) r->add(L"en-us", s, (size_t)lstrlenW(s)); return r; }
static strings *name_strings(const sfnt &f, unsigned id)
{
    strings *r = NEW strings;
    if (r) f.names(id, [&](unsigned lang, const uint8_t *p, unsigned len) {
        WCHAR loc[LOCALE_NAME_MAX_LENGTH], t[1024]; unsigned k = len / 2; if (k > 1023) k = 1023;
        for (unsigned i = 0; i < k; i++) t[i] = (WCHAR)(p[2 * i] << 8 | p[2 * i + 1]);
        if (lang == 0x409 || !LCIDToLocaleName(lang, loc, LOCALE_NAME_MAX_LENGTH, 0)) { if (lang != 0x409) return; lstrcpyW(loc, L"en-us"); }
        r->add(loc, t, k);
    });
    return r;
}
static HRESULT info_string(const sfnt &f, const WCHAR *family, int id, IDWriteLocalizedStrings **o, WINBOOL *exists)
{
    static const signed char map[] = { -1, 0, 5, 7, 8, 9, 12, 10, 11, 13, 14, 1, 2, 16, 17, 19, 4, 6, 20, 21 };
    *o = NULL; *exists = FALSE;
    if (id < 0 || id >= (int)sizeof map || map[id] < 0) return S_OK;
    strings *s = family && (id == 11 || id == 13) ? one_string(family) : name_strings(f, (unsigned)map[id]);
    if (!s) return E_OUTOFMEMORY;
    if (!s->n) { s->Release(); return S_OK; }
    *o = s; *exists = TRUE;
    return S_OK;
}

/* ==== faces ================================================================ */
struct desc { bytes *b; unsigned face; WCHAR family[LF_FACESIZE]; int weight, stretch, style, sim; };     /* one font: file, number in it, and how it is offered */

struct embolden : contour_sink {                             /* moves every edge outwards by k */
    contour_sink &o; float k; struct { pt p; char t; } v[4096]; int n; embolden(contour_sink &s, float q) : o(s), k(q), n(0) {}
    void put(pt p, char t) { if (n < 4096) { v[n].p = p; v[n++].t = t; } }
    void move(pt p) override { n = 0; put(p, 0); }
    void line(pt p) override { put(p, 1); }
    void quad(pt c, pt p) override { put(c, 2); put(p, 3); }
    void close() override
    {
        if (n > 1 && v[n - 1].t != 2 && fabsf(v[n - 1].p.x - v[0].p.x) + fabsf(v[n - 1].p.y - v[0].p.y) < 1e-4f && v[n - 1].t == 1) n--;
        if (n < 3) return;
        pt *q = (pt *)malloc(sizeof(pt) * (size_t)n);
        if (!q) return;
        for (int i = 0; i < n; i++) {
            const pt a = v[(i + n - 1) % n].p, b = v[i].p, c = v[(i + 1) % n].p;
            float ux = b.x - a.x, uy = b.y - a.y, wx = c.x - b.x, wy = c.y - b.y, ul = sqrtf(ux * ux + uy * uy), wl = sqrtf(wx * wx + wy * wy);
            if (ul < 1e-6f) { ux = wx; uy = wy; ul = wl; } if (wl < 1e-6f) { wx = ux; wy = uy; wl = ul; }
            q[i] = b;
            if (ul < 1e-6f || wl < 1e-6f) continue;
            ux /= ul; uy /= ul; wx /= wl; wy /= wl;
            float nx = uy + wy, ny = -ux - wx, d = 1 + ux * wx + uy * wy; if (d < 0.25f) d = 0.25f;
            q[i].x -= nx * k / d; q[i].y -= ny * k / d;       /* outer contours run clockwise with y up: their left is outside */
        }
        o.move(q[0]);
        for (int i = 1; i < n; i++) { if (v[i].t == 1) o.line(q[i]); else if (v[i].t == 2 && i + 1 < n) { o.quad(q[i], q[i + 1]); i++; } }
        const char last = v[n - 1].t; if (last != 3) o.line(q[0]);
        o.close(); free(q);
    }
};
struct moved : contour_sink {                                /* font units, y up -> the caller's units, y down, through a matrix */
    contour_sink &o; float m[6]; moved(contour_sink &s) : o(s) {}
    pt f(pt p) const { return { p.x * m[0] + p.y * m[2] + m[4], p.x * m[1] + p.y * m[3] + m[5] }; }
    void move(pt p) override { o.move(f(p)); }
    void line(pt p) override { o.line(f(p)); }
    void quad(pt c, pt p) override { o.quad(f(c), f(p)); }
    void close() override { o.close(); }
};

struct face;
static const GUID FACE_IID = { 0x5b1d7c02, 0x6a1e, 0x4b7e, { 0x9d, 0x34, 0x70, 0x6f, 0x72, 0x74, 0x61, 0x6c } };       /* "is this one of ours?" */
static HRESULT make_ref(const desc &d, IDWriteFontFaceReference **o);
struct face : com<IDWriteFontFace5> {
    desc d; sfnt f; bool ok; mutable ttf_face *tf; mutable LONG tried;      /* tf: the same font for the shaper, read when first needed */
    face(const desc &x) : d(x) { hold(d.b); ok = f.open(d.b->p, d.b->n, d.face); }
    ~face() { drop(d.b); free(tf); }
    const ttf_face *shaper() const { if (!tried) { ttf_face *q = (ttf_face *)calloc(1, sizeof *q); if (q && ttf_load(q, d.b->p, d.b->n, (int)d.face)) { free(q); q = NULL; } if (InterlockedCompareExchangePointer((void **)&tf, q, NULL)) free(q); tried = 1; } return tf; }
    bool is(REFIID r) override { return r == FACE_IID || r == __uuidof(IDWriteFontFace) || r == __uuidof(IDWriteFontFace1) || r == __uuidof(IDWriteFontFace2) || r == __uuidof(IDWriteFontFace3) || r == __uuidof(IDWriteFontFace4) || r == __uuidof(IDWriteFontFace5); }
    void glyph_out(unsigned g, contour_sink &s, const float m[6]) const     /* m: font units (y up) -> the target */
    {
        moved t(s); memcpy(t.m, m, sizeof t.m);
        const float sh = d.sim & DWRITE_FONT_SIMULATIONS_OBLIQUE ? 0.34f : 0;
        const sfnt::mat q = { 1, 0, sh, 1, 0, 0 };
        int budget = 128;
        if (d.sim & DWRITE_FONT_SIMULATIONS_BOLD) { embolden *e = NEW embolden(t, (float)f.upem / 60.f); if (e) { f.outline(g, *e, q, 0, budget); delete e; } }
        else f.outline(g, t, q, 0, budget);
    }
    int adv(unsigned g) const { return f.advance(g) + (d.sim & DWRITE_FONT_SIMULATIONS_BOLD ? f.upem / 50 : 0); }

    DWRITE_FONT_FACE_TYPE M(GetType)() override { return memcmp(d.b->p, "ttcf", 4) ? DWRITE_FONT_FACE_TYPE_TRUETYPE : DWRITE_FONT_FACE_TYPE_TRUETYPE_COLLECTION; }
    HRESULT M(GetFiles)(UINT32 *n, IDWriteFontFile **o) override { if (!o) { *n = 1; return S_OK; } if (*n < 1) return E_NOT_SUFFICIENT_BUFFER; *n = 1; return file_of(d.b, o); }
    UINT32 M(GetIndex)() override { return d.face; }
    DWRITE_FONT_SIMULATIONS M(GetSimulations)() override { return (DWRITE_FONT_SIMULATIONS)d.sim; }
    WINBOOL M(IsSymbolFont)() override { return f.symbol; }
    static void metrics(const sfnt &f, DWRITE_FONT_METRICS1 *m)
    {
        memset(m, 0, sizeof *m);
        uint32_t l, t = f.table(TAG('O', 'S', '/', '2'), &l), p; int gap = 0;
        m->designUnitsPerEm = (UINT16)f.upem; m->ascent = (UINT16)f.asc; m->descent = (UINT16)f.desc;
        if ((p = f.table(TAG('h', 'h', 'e', 'a'), &l))) gap = f.s16_(p + 8);
        m->capHeight = (UINT16)(f.upem * 7 / 10); m->xHeight = (UINT16)(f.upem / 2);
        if (t) {
            t = f.table(TAG('O', 'S', '/', '2'), &l);
            const int ta = f.s16_(t + 68), td = -f.s16_(t + 70), tg = f.s16_(t + 72), wa = (int)f.u16_(t + 74), wd = (int)f.u16_(t + 76);
            if (f.u16_(t + 62) & 0x80) { m->ascent = (UINT16)ta; m->descent = (UINT16)td; gap = tg; }
            else if (wa + wd) { const int all = f.asc + f.desc + gap; m->ascent = (UINT16)wa; m->descent = (UINT16)wd; gap = all > wa + wd ? all - wa - wd : 0; }
            m->subscriptSizeX = f.s16_(t + 10); m->subscriptSizeY = f.s16_(t + 12); m->subscriptPositionX = f.s16_(t + 14); m->subscriptPositionY = f.s16_(t + 16);
            m->superscriptSizeX = f.s16_(t + 18); m->superscriptSizeY = f.s16_(t + 20); m->superscriptPositionX = f.s16_(t + 22); m->superscriptPositionY = f.s16_(t + 24);
            m->strikethroughThickness = (UINT16)f.s16_(t + 26); m->strikethroughPosition = (INT16)f.s16_(t + 28);
            m->hasTypographicMetrics = (f.u16_(t + 62) & 0x80) != 0;
            int b[4];
            if (f.u16_(t) >= 2 && l >= 90) { if (f.s16_(t + 86) > 0) m->xHeight = f.u16_(t + 86) & 0xFFFF; if (f.s16_(t + 88) > 0) m->capHeight = f.u16_(t + 88) & 0xFFFF; }
            else { if (f.box(f.glyph('x'), b)) m->xHeight = (UINT16)b[3]; if (f.box(f.glyph('H'), b)) m->capHeight = (UINT16)b[3]; }
        }
        m->lineGap = (INT16)gap;
        if ((p = f.table(TAG('p', 'o', 's', 't'), &l))) { m->underlinePosition = (INT16)f.s16_(p + 8); m->underlineThickness = (UINT16)f.s16_(p + 10); }
        if ((p = f.table(TAG('h', 'e', 'a', 'd'), &l))) { m->glyphBoxLeft = (INT16)f.s16_(p + 36); m->glyphBoxBottom = (INT16)f.s16_(p + 38); m->glyphBoxRight = (INT16)f.s16_(p + 40); m->glyphBoxTop = (INT16)f.s16_(p + 42); }
    }
    void M(GetMetrics)(DWRITE_FONT_METRICS *m) override { DWRITE_FONT_METRICS1 a; metrics(f, &a); memcpy(m, &a, sizeof *m); }
    void M(GetMetrics)(DWRITE_FONT_METRICS1 *m) override { metrics(f, m); }
    UINT16 M(GetGlyphCount)() override { return (UINT16)f.ng; }
    HRESULT M(GetDesignGlyphMetrics)(const UINT16 *g, UINT32 n, DWRITE_GLYPH_METRICS *m, WINBOOL) override
    {
        DWRITE_FONT_METRICS1 a; metrics(f, &a);
        for (UINT32 i = 0; i < n; i++) {
            int b[4]; f.box(g[i], b);
            const int w = adv(g[i]), h = f.asc + f.desc, tv = a.ascent;
            m[i].advanceWidth = (UINT32)w; m[i].leftSideBearing = f.lsb(g[i]); m[i].rightSideBearing = w - m[i].leftSideBearing - (b[2] - b[0]);
            m[i].advanceHeight = (UINT32)(h > 0 ? h : f.upem); m[i].verticalOriginY = tv; m[i].topSideBearing = tv - b[3]; m[i].bottomSideBearing = (int)m[i].advanceHeight - m[i].topSideBearing - (b[3] - b[1]);
        }
        return S_OK;
    }
    HRESULT M(GetGlyphIndices)(const UINT32 *c, UINT32 n, UINT16 *g) override { for (UINT32 i = 0; i < n; i++) g[i] = (UINT16)f.glyph(c[i]); return S_OK; }
    HRESULT M(TryGetFontTable)(UINT32 tag, const void **p, UINT32 *n, void **c, WINBOOL *e) override
    {
        uint32_t l = 0; const uint32_t o = f.table(__builtin_bswap32(tag), &l);
        *p = o ? d.b->p + o : NULL; *n = o ? l : 0; *c = NULL; *e = o != 0;
        return S_OK;
    }
    void M(ReleaseFontTable)(void *) override {}
    /* calls each(glyph, x, y) with its origin in the units of em, y down */
    template <class F> void walk(const UINT16 *g, const FLOAT *a, const DWRITE_GLYPH_OFFSET *o, UINT32 n, float em, bool rtl, F each)
    {
        float x = 0;
        for (UINT32 i = 0; i < n; i++) {
            const float w = a ? a[i] : (float)adv(g[i]) * em / (float)f.upem;
            if (rtl) x -= w;
            each(g[i], x + (o ? rtl ? -o[i].advanceOffset : o[i].advanceOffset : 0), o ? -o[i].ascenderOffset : 0);
            if (!rtl) x += w;
        }
    }
    HRESULT M(GetGlyphRunOutline)(FLOAT em, const UINT16 *g, const FLOAT *a, const DWRITE_GLYPH_OFFSET *o, UINT32 n, WINBOOL side, WINBOOL rtl, IDWriteGeometrySink *s) override
    {
        struct to : contour_sink {
            IDWriteGeometrySink *s; pt cur;
            void move(pt p) override { s->BeginFigure({ p.x, p.y }, D2D1_FIGURE_BEGIN_FILLED); cur = p; }
            void line(pt p) override { const D2D1_POINT_2F q = { p.x, p.y }; s->AddLines(&q, 1); cur = p; }
            void quad(pt c, pt p) override { const D2D1_BEZIER_SEGMENT b = { { cur.x + (c.x - cur.x) * 2 / 3, cur.y + (c.y - cur.y) * 2 / 3 }, { p.x + (c.x - p.x) * 2 / 3, p.y + (c.y - p.y) * 2 / 3 }, { p.x, p.y } }; s->AddBeziers(&b, 1); cur = p; }
            void close() override { s->EndFigure(D2D1_FIGURE_END_CLOSED); }
        } t; t.s = s;
        if (!s || (n && !g)) return E_INVALIDARG;
        s->SetFillMode(D2D1_FILL_MODE_WINDING);
        const float k = em / (float)f.upem;
        walk(g, a, o, n, em, rtl, [&](unsigned gi, float x, float y) { const float m[6] = { side ? 0 : k, side ? k : 0, side ? k : 0, side ? 0 : -k, x, y }; glyph_out(gi, t, m); });
        return S_OK;
    }
    HRESULT M(GetRecommendedRenderingMode)(FLOAT em, FLOAT ppd, DWRITE_MEASURING_MODE mm, IDWriteRenderingParams *p, DWRITE_RENDERING_MODE *r) override
    { *r = p ? p->GetRenderingMode() : DWRITE_RENDERING_MODE_DEFAULT; if (*r == DWRITE_RENDERING_MODE_DEFAULT) *r = em * ppd > 100 ? DWRITE_RENDERING_MODE_OUTLINE : mm == DWRITE_MEASURING_MODE_GDI_CLASSIC ? DWRITE_RENDERING_MODE_GDI_CLASSIC : mm == DWRITE_MEASURING_MODE_GDI_NATURAL ? DWRITE_RENDERING_MODE_GDI_NATURAL : em * ppd > 16 ? DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC : DWRITE_RENDERING_MODE_NATURAL; return S_OK; }
    HRESULT M(GetRecommendedRenderingMode)(FLOAT em, FLOAT, FLOAT dy, const DWRITE_MATRIX *, WINBOOL, DWRITE_OUTLINE_THRESHOLD, DWRITE_MEASURING_MODE mm, DWRITE_RENDERING_MODE *r) override { return GetRecommendedRenderingMode(em, dy / 96, mm, NULL, r); }
    HRESULT M(GetRecommendedRenderingMode)(FLOAT em, FLOAT, FLOAT dy, const DWRITE_MATRIX *, WINBOOL, DWRITE_OUTLINE_THRESHOLD, DWRITE_MEASURING_MODE mm, IDWriteRenderingParams *p, DWRITE_RENDERING_MODE *r, DWRITE_GRID_FIT_MODE *g) override { if (g) *g = DWRITE_GRID_FIT_MODE_DISABLED; return GetRecommendedRenderingMode(em, dy / 96, mm, p, r); }
    HRESULT M(GetRecommendedRenderingMode)(FLOAT em, FLOAT, FLOAT dy, const DWRITE_MATRIX *, WINBOOL, DWRITE_OUTLINE_THRESHOLD, DWRITE_MEASURING_MODE mm, IDWriteRenderingParams *p, DWRITE_RENDERING_MODE1 *r, DWRITE_GRID_FIT_MODE *g) override { if (g) *g = DWRITE_GRID_FIT_MODE_DISABLED; DWRITE_RENDERING_MODE q; const HRESULT h = GetRecommendedRenderingMode(em, dy / 96, mm, p, &q); *r = (DWRITE_RENDERING_MODE1)q; return h; }
    /* GDI's metrics: whole pixels, in design units */
    int snap(int v, float ppem) const { return (int)floorf(floorf((float)v * ppem / (float)f.upem + 0.5f) * (float)f.upem / ppem + 0.5f); }
    HRESULT M(GetGdiCompatibleMetrics)(FLOAT em, FLOAT ppd, const DWRITE_MATRIX *, DWRITE_FONT_METRICS1 *m) override
    { metrics(f, m); const float q = em * ppd; if (!(q > 0)) return E_INVALIDARG; m->ascent = (UINT16)snap(m->ascent, q); m->descent = (UINT16)snap(m->descent, q); m->lineGap = (INT16)snap(m->lineGap, q); m->capHeight = (UINT16)snap(m->capHeight, q); m->xHeight = (UINT16)snap(m->xHeight, q); return S_OK; }
    HRESULT M(GetGdiCompatibleMetrics)(FLOAT em, FLOAT ppd, const DWRITE_MATRIX *t, DWRITE_FONT_METRICS *m) override { DWRITE_FONT_METRICS1 a; const HRESULT h = GetGdiCompatibleMetrics(em, ppd, t, &a); memcpy(m, &a, sizeof *m); return h; }
    HRESULT M(GetGdiCompatibleGlyphMetrics)(FLOAT em, FLOAT ppd, const DWRITE_MATRIX *, WINBOOL, const UINT16 *g, UINT32 n, DWRITE_GLYPH_METRICS *m, WINBOOL s) override
    { if (!(em * ppd > 0)) return E_INVALIDARG; GetDesignGlyphMetrics(g, n, m, s); for (UINT32 i = 0; i < n; i++) { const int w = snap((int)m[i].advanceWidth, em * ppd); m[i].rightSideBearing += w - (int)m[i].advanceWidth; m[i].advanceWidth = (UINT32)w; } return S_OK; }
    void M(GetCaretMetrics)(DWRITE_CARET_METRICS *c) override { uint32_t l, t = f.table(TAG('h', 'h', 'e', 'a'), &l); c->slopeRise = (INT16)f.s16_(t + 18); c->slopeRun = (INT16)f.s16_(t + 20); c->offset = (INT16)f.s16_(t + 22); }
    static HRESULT ranges(const sfnt &f, UINT32 max, DWRITE_UNICODE_RANGE *r, UINT32 *n) { UINT32 k = 0; f.ranges([&](uint32_t a, uint32_t b) { if (k < max && r) { r[k].first = a; r[k].last = b; } k++; return true; }); *n = k; return k > max ? E_NOT_SUFFICIENT_BUFFER : S_OK; }
    HRESULT M(GetUnicodeRanges)(UINT32 max, DWRITE_UNICODE_RANGE *r, UINT32 *n) override { return ranges(f, max, r, n); }
    static bool mono(const sfnt &f) { uint32_t l, t = f.table(TAG('p', 'o', 's', 't'), &l); return t && f.u32_(t + 12); }
    WINBOOL M(IsMonospacedFont)() override { return mono(f); }
    HRESULT M(GetDesignGlyphAdvances)(UINT32 n, const UINT16 *g, INT32 *a, WINBOOL) override { for (UINT32 i = 0; i < n; i++) a[i] = adv(g[i]); return S_OK; }
    HRESULT M(GetGdiCompatibleGlyphAdvances)(FLOAT em, FLOAT ppd, const DWRITE_MATRIX *, WINBOOL, WINBOOL, UINT32 n, const UINT16 *g, INT32 *a) override { if (!(em * ppd > 0)) return E_INVALIDARG; for (UINT32 i = 0; i < n; i++) a[i] = snap(adv(g[i]), em * ppd); return S_OK; }
    HRESULT M(GetKerningPairAdjustments)(UINT32 n, const UINT16 *, INT32 *a) override { for (UINT32 i = 0; i < n; i++) a[i] = 0; return S_OK; }
    WINBOOL M(HasKerningPairs)() override { return FALSE; }
    HRESULT M(GetVerticalGlyphVariants)(UINT32 n, const UINT16 *a, UINT16 *b) override { memmove(b, a, n * 2); return S_OK; }
    WINBOOL M(HasVerticalGlyphVariants)() override { return FALSE; }
    WINBOOL M(IsColorFont)() override { return FALSE; }
    UINT32 M(GetColorPaletteCount)() override { return 0; }
    UINT32 M(GetPaletteEntryCount)() override { return 0; }
    HRESULT M(GetPaletteEntries)(UINT32, UINT32, UINT32, DWRITE_COLOR_F *) override { return DWRITE_E_NOCOLOR; }
    HRESULT M(GetFontFaceReference)(IDWriteFontFaceReference **r) override { return make_ref(d, r); }
    static void panose(const sfnt &f, DWRITE_PANOSE *p) { uint32_t l, t = f.table(TAG('O', 'S', '/', '2'), &l); for (int i = 0; i < 10; i++) p->values[i] = (UINT8)(t ? f.u8_(t + 32 + (uint32_t)i) : 0); }
    void M(GetPanose)(DWRITE_PANOSE *p) override { panose(f, p); }
    DWRITE_FONT_WEIGHT M(GetWeight)() override { return (DWRITE_FONT_WEIGHT)d.weight; }
    DWRITE_FONT_STRETCH M(GetStretch)() override { return (DWRITE_FONT_STRETCH)d.stretch; }
    DWRITE_FONT_STYLE M(GetStyle)() override { return (DWRITE_FONT_STYLE)d.style; }
    HRESULT M(GetFamilyNames)(IDWriteLocalizedStrings **n) override { return give(one_string(d.family), n); }
    HRESULT M(GetFaceNames)(IDWriteLocalizedStrings **n) override;
    HRESULT M(GetInformationalStrings)(DWRITE_INFORMATIONAL_STRING_ID id, IDWriteLocalizedStrings **s, WINBOOL *e) override { return info_string(f, d.family, id, s, e); }
    WINBOOL M(HasCharacter)(UINT32 c) override { return f.glyph(c) != 0; }
    WINBOOL M(IsCharacterLocal)(UINT32) override { return TRUE; }
    WINBOOL M(IsGlyphLocal)(UINT16) override { return TRUE; }
    HRESULT M(AreCharactersLocal)(const WCHAR *, UINT32, WINBOOL, WINBOOL *l) override { *l = TRUE; return S_OK; }
    HRESULT M(AreGlyphsLocal)(const UINT16 *, UINT32, WINBOOL, WINBOOL *l) override { *l = TRUE; return S_OK; }
    HRESULT M(GetGlyphImageFormats_)(UINT16 g, UINT32, UINT32, DWRITE_GLYPH_IMAGE_FORMATS *o) override { int b[4]; *o = f.box(g, b) ? DWRITE_GLYPH_IMAGE_FORMATS_TRUETYPE : DWRITE_GLYPH_IMAGE_FORMATS_NONE; return S_OK; }
    DWRITE_GLYPH_IMAGE_FORMATS M(GetGlyphImageFormats)() override { return DWRITE_GLYPH_IMAGE_FORMATS_TRUETYPE; }
    HRESULT M(GetGlyphImageData)(UINT16, UINT32, DWRITE_GLYPH_IMAGE_FORMATS, DWRITE_GLYPH_IMAGE_DATA *, void **c) override { *c = NULL; return DWRITE_E_NOCOLOR; }
    void M(ReleaseGlyphImageData)(void *) override {}
    UINT32 M(GetFontAxisValueCount)() override { return 0; }
    HRESULT M(GetFontAxisValues)(DWRITE_FONT_AXIS_VALUE *, UINT32) override { return S_OK; }
    WINBOOL M(HasVariations)() override { return FALSE; }
    HRESULT M(GetFontResource)(IDWriteFontResource **r) override { *r = NULL; return E_NOTIMPL; }
    WINBOOL M(Equals)(IDWriteFontFace *o) override { face *q = of(o); const bool e = q && q->d.b == d.b && q->d.face == d.face && q->d.sim == d.sim; if (q) q->Release(); return e; }
    static face *of(IDWriteFontFace *o) { face *r = NULL; if (o) o->QueryInterface(FACE_IID, (void **)&r); return r; }     /* ours, or NULL */
};
static HRESULT make_face(const desc &d, face **o) { face *f = NEW face(d); *o = NULL; if (!f) return E_OUTOFMEMORY; if (!f->ok) { f->Release(); return DWRITE_E_FILEFORMAT; } *o = f; return S_OK; }

struct faceref : com<IDWriteFontFaceReference> {
    desc d;
    faceref(const desc &x) : d(x) { hold(d.b); }
    ~faceref() { drop(d.b); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFontFaceReference); }
    HRESULT M(CreateFontFace)(IDWriteFontFace3 **o) override { face *f; const HRESULT h = make_face(d, &f); *o = f; return h; }
    HRESULT M(CreateFontFaceWithSimulations)(DWRITE_FONT_SIMULATIONS s, IDWriteFontFace3 **o) override { desc q = d; q.sim = s; face *f; const HRESULT h = make_face(q, &f); *o = f; return h; }
    WINBOOL M(Equals)(IDWriteFontFaceReference *r) override { IDWriteFontFace3 *a = NULL, *b = NULL; WINBOOL e = FALSE; if (r && SUCCEEDED(CreateFontFace(&a)) && SUCCEEDED(r->CreateFontFace(&b))) e = static_cast<face *>(a)->Equals(b); if (a) a->Release(); if (b) b->Release(); return e; }
    UINT32 M(GetFontFaceIndex)() override { return d.face; }
    DWRITE_FONT_SIMULATIONS M(GetSimulations)() override { return (DWRITE_FONT_SIMULATIONS)d.sim; }
    HRESULT M(GetFontFile)(IDWriteFontFile **f) override { return file_of(d.b, f); }
    UINT64 M(GetLocalFileSize)() override { return d.b->n; }
    UINT64 M(GetFileSize)() override { return d.b->n; }
    HRESULT M(GetFileTime)(FILETIME *t) override { t->dwLowDateTime = t->dwHighDateTime = 0; return S_OK; }
    DWRITE_LOCALITY M(GetLocality)() override { return DWRITE_LOCALITY_LOCAL; }
    HRESULT M(EnqueueFontDownloadRequest)() override { return S_OK; }
    HRESULT M(EnqueueCharacterDownloadRequest)(const WCHAR *, UINT32) override { return S_OK; }
    HRESULT M(EnqueueGlyphDownloadRequest)(const UINT16 *, UINT32) override { return S_OK; }
    HRESULT M(EnqueueFileFragmentDownloadRequest)(UINT64, UINT64) override { return S_OK; }
};
static HRESULT make_ref(const desc &d, IDWriteFontFaceReference **o) { return give(NEW faceref(d), o); }

/* ==== collections ========================================================== */
struct famdata { WCHAR name[LF_FACESIZE]; desc *v; UINT32 n; };
struct collection;
static collection *g_sys; static SRWLOCK g_lock;
static HRESULT make_font(collection *c, UINT32 fam, const desc &d, IDWriteFont3 **o);
static HRESULT make_family(collection *c, UINT32 fam, IDWriteFontFamily2 **o);

struct collection : com<IDWriteFontCollection2> {
    famdata *v = NULL; UINT32 n = 0; int model = 0;
    ~collection() { for (UINT32 i = 0; i < n; i++) { for (UINT32 k = 0; k < v[i].n; k++) drop(v[i].v[k].b); free(v[i].v); } free(v); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFontCollection) || r == __uuidof(IDWriteFontCollection1) || r == __uuidof(IDWriteFontCollection2); }
    famdata *family(const WCHAR *name)
    {
        for (UINT32 i = 0; i < n; i++) if (!lstrcmpiW(v[i].name, name)) return v + i;
        famdata *q = (famdata *)realloc(v, sizeof *v * (n + 1));
        if (!q) return NULL;
        v = q; memset(v + n, 0, sizeof *v); lstrcpynW(v[n].name, name, LF_FACESIZE);
        return v + n++;
    }
    static void put(famdata *f, const desc &d) { desc *q = (desc *)realloc(f->v, sizeof *q * (f->n + 1)); if (!q) return; f->v = q; q[f->n++] = d; hold(d.b); }
    void add_file(bytes *b)                                   /* a program's own font file: family and style as its tables say */
    {
        for (unsigned i = 0, k = sfnt::faces(b->p, b->n); i < k; i++) {
            sfnt f; desc d; memset(&d, 0, sizeof d);
            if (!f.open(b->p, b->n, i)) continue;
            d.b = b; d.face = i; d.weight = 400; d.stretch = 5;
            uint32_t l, t = f.table(TAG('O', 'S', '/', '2'), &l);
            if (t) { d.weight = (int)f.u16_(t + 4); d.stretch = (int)f.u16_(t + 6); if (f.u16_(t + 62) & 1) d.style = DWRITE_FONT_STYLE_ITALIC; else if (f.u16_(t + 62) & 0x200) d.style = DWRITE_FONT_STYLE_OBLIQUE; }
            if (d.weight < 1 || d.weight > 999) d.weight = 400;
            if (d.stretch < 1 || d.stretch > 9) d.stretch = 5;
            strings *s = name_strings(f, 16); if (s && !s->n) { s->Release(); s = name_strings(f, 1); }
            if (s && s->n) { UINT32 e; WINBOOL has; s->FindLocaleName(L"en-us", &e, &has); lstrcpynW(d.family, s->v[has ? e : 0].s, LF_FACESIZE); famdata *q = family(d.family); if (q) put(q, d); }
            if (s) s->Release();
        }
    }
    void simulate()                                           /* the bold and oblique faces that the families lack */
    {
        for (UINT32 i = 0; i < n; i++) for (int k = 0; k < 2; k++) {
            famdata *f = v + i; const UINT32 m = f->n; bool have = false;
            for (UINT32 j = 0; j < m; j++) if (k ? f->v[j].style != 0 : f->v[j].weight >= 600) have = true;
            for (UINT32 j = 0; j < m && !have; j++) { desc d = f->v[j]; if (k) { d.style = DWRITE_FONT_STYLE_OBLIQUE; d.sim |= DWRITE_FONT_SIMULATIONS_OBLIQUE; } else { d.weight = 700; d.sim |= DWRITE_FONT_SIMULATIONS_BOLD; } put(f, d); }
        }
    }
    static int CALLBACK got_family(const LOGFONTW *l, const TEXTMETRICW *, DWORD type, LPARAM p) { if (type & TRUETYPE_FONTTYPE && l->lfFaceName[0] != '@') ((collection *)p)->family(l->lfFaceName); return 1; }
    struct facelist { LOGFONTW v[32]; int n; };
    static int CALLBACK got_face(const LOGFONTW *l, const TEXTMETRICW *, DWORD type, LPARAM p) { facelist *f = (facelist *)p; if (!(type & TRUETYPE_FONTTYPE)) return 1; for (int i = 0; i < f->n; i++) if (f->v[i].lfWeight == l->lfWeight && f->v[i].lfItalic == l->lfItalic) return 1; if (f->n < 32) f->v[f->n++] = *l; return 1; }
    void system()
    {
        const HDC dc = CreateCompatibleDC(NULL);
        LOGFONTW l; memset(&l, 0, sizeof l); l.lfCharSet = DEFAULT_CHARSET;
        EnumFontFamiliesExW(dc, &l, got_family, (LPARAM)this, 0);
        /* The families that every Windows has and programs name without looking: GDI draws them with its substitutes, and so do we. */
        static const WCHAR *const always[] = { L"Segoe UI", L"Arial", L"Consolas", L"Courier New", L"Tahoma" };
        for (const WCHAR *w : always) family(w);
        facelist *fl = NEW facelist;
        struct { DWORD sum, n; bytes *b; } seen[128]; int ns = 0;
        for (UINT32 i = 0; i < n && fl; i++) {
            memset(&l, 0, sizeof l); l.lfCharSet = DEFAULT_CHARSET; lstrcpyW(l.lfFaceName, v[i].name); fl->n = 0;
            EnumFontFamiliesExW(dc, &l, got_face, (LPARAM)fl, 0);
            if (!fl->n) for (int k = 0; k < 2; k++) { fl->v[k] = l; fl->v[k].lfWeight = k ? 700 : 400; fl->n = k + 1; }
            for (int k = 0; k < fl->n; k++) {
                const HFONT h = CreateFontIndirectW(&fl->v[k]); const HGDIOBJ old = SelectObject(dc, h);
                const DWORD z = GetFontData(dc, 0, 0, NULL, 0); DWORD head[4] = { 0 };
                bytes *b = NULL;
                GetFontData(dc, __builtin_bswap32(TAG('h', 'e', 'a', 'd')), 4, head, 12);           /* fontRevision, checkSumAdjustment, magic */
                if (z != GDI_ERROR && z) {
                    for (int q = 0; q < ns; q++) if (seen[q].sum == head[1] && seen[q].n == z) b = hold(seen[q].b);     /* the same file under another name */
                    if (!b) { uint8_t *p = (uint8_t *)malloc(z); if (p && GetFontData(dc, 0, 0, p, z) == z) { b = bytes_new(p, z); if (b && ns < 128) { seen[ns].sum = head[1]; seen[ns].n = z; seen[ns++].b = b; } } else free(p); }
                }
                SelectObject(dc, old); DeleteObject(h);
                sfnt f;
                if (b && f.open(b->p, b->n, 0)) {
                    desc d; memset(&d, 0, sizeof d); d.b = b; lstrcpyW(d.family, v[i].name); d.weight = fl->v[k].lfWeight ? fl->v[k].lfWeight : 400; d.stretch = 5; d.style = fl->v[k].lfItalic ? DWRITE_FONT_STYLE_ITALIC : 0;
                    uint32_t len, t = f.table(TAG('O', 'S', '/', '2'), &len); bool real_bold = false, real_it = false;
                    if (t) { real_bold = f.u16_(t + 4) >= 600; real_it = f.u16_(t + 62) & 0x201; } else { real_bold = d.weight >= 600; real_it = d.style; }
                    if (!(d.weight >= 600 && !real_bold) && !(d.style && !real_it)) put(v + i, d);       /* what GDI would only simulate comes from simulate() */
                }
                drop(b);
            }
        }
        delete fl; DeleteDC(dc);
        UINT32 k = 0; for (UINT32 i = 0; i < n; i++) if (v[i].n) v[k++] = v[i];                      /* families whose files cannot be read are left out */
        n = k;
        simulate();
    }
    static collection *sys() { AcquireSRWLockExclusive(&g_lock); if (!g_sys && (g_sys = NEW collection)) g_sys->system(); if (g_sys) g_sys->AddRef(); ReleaseSRWLockExclusive(&g_lock); return g_sys; }
    /* the best face of a family: stretch, then style, then weight, as CSS and DirectWrite do it */
    static const desc *best(const famdata *f, int w, int st, int sy, UINT32 *score = NULL)
    {
        const desc *r = NULL; UINT32 b = ~0u;
        for (UINT32 i = 0; i < f->n; i++) { const UINT32 s = rank(f->v[i], w, st, sy); if (s < b) { b = s; r = f->v + i; } }
        if (score) *score = b;
        return r;
    }
    static UINT32 rank(const desc &d, int w, int st, int sy)
    { const int y = d.style == sy ? 0 : d.style && sy ? 1 : sy ? 3 : 2; return (UINT32)abs(d.stretch - st) * 100000 + (UINT32)y * 10000 + (UINT32)abs(d.weight - w) * 2 + (d.sim ? 1 : 0); }

    UINT32 M(GetFontFamilyCount)() override { return n; }
    HRESULT M(GetFontFamily)(UINT32 i, IDWriteFontFamily **o) override { IDWriteFontFamily2 *f; const HRESULT h = GetFontFamily(i, &f); *o = f; return h; }
    HRESULT M(GetFontFamily)(UINT32 i, IDWriteFontFamily1 **o) override { IDWriteFontFamily2 *f; const HRESULT h = GetFontFamily(i, &f); *o = f; return h; }
    HRESULT M(GetFontFamily)(UINT32 i, IDWriteFontFamily2 **o) override { *o = NULL; return i < n ? make_family(this, i, o) : E_FAIL; }
    HRESULT M(FindFamilyName)(const WCHAR *s, UINT32 *i, WINBOOL *e) override { *i = ~0u; *e = FALSE; for (UINT32 k = 0; k < n; k++) if (!lstrcmpiW(v[k].name, s)) { *i = k; *e = TRUE; break; } return S_OK; }
    HRESULT M(GetFontFromFontFace)(IDWriteFontFace *f, IDWriteFont **o) override
    {
        *o = NULL; face *q = face::of(f);
        if (!q) return DWRITE_E_NOFONT;
        HRESULT h = DWRITE_E_NOFONT;
        for (UINT32 i = 0, pass = 0; pass < 2; i = i + 1 < n ? i + 1 : (pass++, 0)) {                /* first with the same family name */
            if (i >= n) break;
            for (UINT32 k = 0; k < v[i].n && !*o; k++) { const desc &d = v[i].v[k]; if (d.b == q->d.b && d.face == q->d.face && d.sim == q->d.sim && (pass || !lstrcmpiW(v[i].name, q->d.family))) { IDWriteFont3 *r; h = make_font(this, i, d, &r); *o = r; } }
            if (*o) break;
        }
        q->Release();
        return h;
    }
    HRESULT M(GetFontSet)(IDWriteFontSet **s) override { *s = NULL; return E_NOTIMPL; }
    HRESULT M(GetFontSet)(IDWriteFontSet1 **s) override { *s = NULL; return E_NOTIMPL; }
    HRESULT M(GetMatchingFonts)(const WCHAR *, const DWRITE_FONT_AXIS_VALUE *, UINT32, IDWriteFontList2 **l) override { *l = NULL; return E_NOTIMPL; }
    DWRITE_FONT_FAMILY_MODEL M(GetFontFamilyModel)() override { return DWRITE_FONT_FAMILY_MODEL_WEIGHT_STRETCH_STYLE; }
};

static void face_name(const desc &d, WCHAR *t)
{
    static const struct { int w; const WCHAR *s; } nm[] = { { 100, L"Thin" }, { 200, L"ExtraLight" }, { 300, L"Light" }, { 350, L"SemiLight" }, { 500, L"Medium" }, { 600, L"SemiBold" }, { 700, L"Bold" }, { 800, L"ExtraBold" }, { 900, L"Black" } };
    t[0] = 0;
    for (auto &x : nm) if (x.w == d.weight) lstrcpyW(t, x.s);
    if (d.style) { if (t[0]) lstrcatW(t, L" "); lstrcatW(t, d.style == DWRITE_FONT_STYLE_ITALIC ? L"Italic" : L"Oblique"); }
    if (!t[0]) lstrcpyW(t, L"Regular");
}
HRESULT face::GetFaceNames(IDWriteLocalizedStrings **n) { WCHAR t[64]; face_name(d, t); return give(one_string(t), n); }

struct font : com<IDWriteFont3> {
    collection *c; UINT32 fam; desc d; sfnt f;
    font(collection *x, UINT32 i, const desc &y) : c(x), fam(i), d(y) { c->AddRef(); hold(d.b); f.open(d.b->p, d.b->n, d.face); }
    ~font() { drop(d.b); c->Release(); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFont) || r == __uuidof(IDWriteFont1) || r == __uuidof(IDWriteFont2) || r == __uuidof(IDWriteFont3); }
    HRESULT M(GetFontFamily)(IDWriteFontFamily **o) override { IDWriteFontFamily2 *q; const HRESULT h = make_family(c, fam, &q); *o = q; return h; }
    DWRITE_FONT_WEIGHT M(GetWeight)() override { return (DWRITE_FONT_WEIGHT)d.weight; }
    DWRITE_FONT_STRETCH M(GetStretch)() override { return (DWRITE_FONT_STRETCH)d.stretch; }
    DWRITE_FONT_STYLE M(GetStyle)() override { return (DWRITE_FONT_STYLE)d.style; }
    WINBOOL M(IsSymbolFont)() override { return f.symbol; }
    HRESULT M(GetFaceNames)(IDWriteLocalizedStrings **n) override { WCHAR t[64]; face_name(d, t); return give(one_string(t), n); }
    HRESULT M(GetInformationalStrings)(DWRITE_INFORMATIONAL_STRING_ID id, IDWriteLocalizedStrings **s, WINBOOL *e) override { return info_string(f, d.family, id, s, e); }
    DWRITE_FONT_SIMULATIONS M(GetSimulations)() override { return (DWRITE_FONT_SIMULATIONS)d.sim; }
    void M(GetMetrics)(DWRITE_FONT_METRICS *m) override { DWRITE_FONT_METRICS1 a; face::metrics(f, &a); memcpy(m, &a, sizeof *m); }
    void M(GetMetrics)(DWRITE_FONT_METRICS1 *m) override { face::metrics(f, m); }
    HRESULT M(HasCharacter)(UINT32 ch, WINBOOL *e) override { *e = f.glyph(ch) != 0; return S_OK; }
    WINBOOL M(HasCharacter)(UINT32 ch) override { return f.glyph(ch) != 0; }
    HRESULT M(CreateFontFace)(IDWriteFontFace **o) override { face *q; const HRESULT h = make_face(d, &q); *o = q; return h; }
    HRESULT M(CreateFontFace)(IDWriteFontFace3 **o) override { face *q; const HRESULT h = make_face(d, &q); *o = q; return h; }
    void M(GetPanose)(DWRITE_PANOSE *p) override { face::panose(f, p); }
    HRESULT M(GetUnicodeRanges)(UINT32 max, DWRITE_UNICODE_RANGE *r, UINT32 *n) override { return face::ranges(f, max, r, n); }
    WINBOOL M(IsMonospacedFont)() override { return face::mono(f); }
    WINBOOL M(IsColorFont)() override { return FALSE; }
    WINBOOL M(Equals)(IDWriteFont *o) override { IDWriteFontFace *a = NULL; WINBOOL e = FALSE; face *q = NULL; if (o && SUCCEEDED(o->CreateFontFace(&a))) { q = face::of(a); e = q && q->d.b == d.b && q->d.face == d.face && q->d.sim == d.sim; if (q) q->Release(); a->Release(); } return e; }
    HRESULT M(GetFontFaceReference)(IDWriteFontFaceReference **r) override { return make_ref(d, r); }
    DWRITE_LOCALITY M(GetLocality)() override { return DWRITE_LOCALITY_LOCAL; }
};
static HRESULT make_font(collection *c, UINT32 fam, const desc &d, IDWriteFont3 **o) { return give(NEW font(c, fam, d), o); }

struct fontlist : com<IDWriteFontList2> {                    /* faces of one family, the best match first */
    collection *c; UINT32 fam, n; UINT32 *ix;
    fontlist(collection *x, UINT32 i, int w, int st, int sy) : c(x), fam(i)
    {
        c->AddRef(); const famdata &f = c->v[fam]; n = f.n; ix = (UINT32 *)malloc(4 * (n + 1)); if (!ix) n = 0;
        for (UINT32 a = 0; a < n; a++) { UINT32 p = a; while (p && collection::rank(f.v[ix[p - 1]], w, st, sy) > collection::rank(f.v[a], w, st, sy)) { ix[p] = ix[p - 1]; p--; } ix[p] = a; }
    }
    ~fontlist() { free(ix); c->Release(); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFontList) || r == __uuidof(IDWriteFontList1) || r == __uuidof(IDWriteFontList2); }
    HRESULT M(GetFontCollection)(IDWriteFontCollection **o) override { c->AddRef(); *o = c; return S_OK; }
    UINT32 M(GetFontCount)() override { return n; }
    HRESULT M(GetFont)(UINT32 i, IDWriteFont **o) override { IDWriteFont3 *f; const HRESULT h = GetFont(i, &f); *o = f; return h; }
    HRESULT M(GetFont)(UINT32 i, IDWriteFont3 **o) override { *o = NULL; return i < n ? make_font(c, fam, c->v[fam].v[ix[i]], o) : E_FAIL; }
    DWRITE_LOCALITY M(GetFontLocality)(UINT32) override { return DWRITE_LOCALITY_LOCAL; }
    HRESULT M(GetFontFaceReference)(UINT32 i, IDWriteFontFaceReference **o) override { *o = NULL; return i < n ? make_ref(c->v[fam].v[ix[i]], o) : E_FAIL; }
    HRESULT M(GetFontSet)(IDWriteFontSet1 **o) override { *o = NULL; return E_NOTIMPL; }
};
struct family : com<IDWriteFontFamily2> {
    collection *c; UINT32 fam;
    family(collection *x, UINT32 i) : c(x), fam(i) { c->AddRef(); }
    ~family() { c->Release(); }
    famdata &f() { return c->v[fam]; }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFontList) || r == __uuidof(IDWriteFontFamily) || r == __uuidof(IDWriteFontFamily1) || r == __uuidof(IDWriteFontFamily2); }
    HRESULT M(GetFontCollection)(IDWriteFontCollection **o) override { c->AddRef(); *o = c; return S_OK; }
    UINT32 M(GetFontCount)() override { return f().n; }
    HRESULT M(GetFont)(UINT32 i, IDWriteFont **o) override { IDWriteFont3 *q; const HRESULT h = GetFont(i, &q); *o = q; return h; }
    HRESULT M(GetFont)(UINT32 i, IDWriteFont3 **o) override { *o = NULL; return i < f().n ? make_font(c, fam, f().v[i], o) : E_FAIL; }
    HRESULT M(GetFamilyNames)(IDWriteLocalizedStrings **n) override { return give(one_string(f().name), n); }
    HRESULT M(GetFirstMatchingFont)(DWRITE_FONT_WEIGHT w, DWRITE_FONT_STRETCH st, DWRITE_FONT_STYLE sy, IDWriteFont **o) override { *o = NULL; const desc *d = collection::best(&f(), w, st, sy); if (!d) return DWRITE_E_NOFONT; IDWriteFont3 *q; const HRESULT h = make_font(c, fam, *d, &q); *o = q; return h; }
    HRESULT M(GetMatchingFonts)(DWRITE_FONT_WEIGHT w, DWRITE_FONT_STRETCH st, DWRITE_FONT_STYLE sy, IDWriteFontList **o) override { return give(NEW fontlist(c, fam, w, st, sy), o); }
    HRESULT M(GetMatchingFonts)(const DWRITE_FONT_AXIS_VALUE *a, UINT32 n, IDWriteFontList2 **o) override
    {
        int w = 400, st = 5, sy = 0;
        for (UINT32 i = 0; i < n; i++) { const float x = a[i].value; if (a[i].axisTag == DWRITE_FONT_AXIS_TAG_WEIGHT) w = (int)x; else if (a[i].axisTag == DWRITE_FONT_AXIS_TAG_ITALIC && x > 0) sy = DWRITE_FONT_STYLE_ITALIC; else if (a[i].axisTag == DWRITE_FONT_AXIS_TAG_SLANT && x != 0 && !sy) sy = DWRITE_FONT_STYLE_OBLIQUE; }
        return give(NEW fontlist(c, fam, w, st, sy), o);
    }
    DWRITE_LOCALITY M(GetFontLocality)(UINT32) override { return DWRITE_LOCALITY_LOCAL; }
    HRESULT M(GetFontFaceReference)(UINT32 i, IDWriteFontFaceReference **o) override { *o = NULL; return i < f().n ? make_ref(f().v[i], o) : E_FAIL; }
    HRESULT M(GetFontSet)(IDWriteFontSet1 **o) override { *o = NULL; return E_NOTIMPL; }
};
static HRESULT make_family(collection *c, UINT32 i, IDWriteFontFamily2 **o) { return give(NEW family(c, i), o); }

/* ==== rendering ============================================================ */
struct params : com<IDWriteRenderingParams3> {
    float g = 1.8f, e = 0.5f, eg = 1.0f, ct = 1.0f; DWRITE_PIXEL_GEOMETRY geo = DWRITE_PIXEL_GEOMETRY_RGB; int mode = 0; DWRITE_GRID_FIT_MODE fit = DWRITE_GRID_FIT_MODE_DEFAULT;
    bool is(REFIID r) override { return r == __uuidof(IDWriteRenderingParams) || r == __uuidof(IDWriteRenderingParams1) || r == __uuidof(IDWriteRenderingParams2) || r == __uuidof(IDWriteRenderingParams3); }
    FLOAT M(GetGamma)() override { return g; }
    FLOAT M(GetEnhancedContrast)() override { return e; }
    FLOAT M(GetClearTypeLevel)() override { return ct; }
    DWRITE_PIXEL_GEOMETRY M(GetPixelGeometry)() override { return geo; }
    DWRITE_RENDERING_MODE M(GetRenderingMode)() override { return (DWRITE_RENDERING_MODE)(mode == 7 ? 5 : mode); }
    FLOAT M(GetGrayscaleEnhancedContrast)() override { return eg; }
    DWRITE_GRID_FIT_MODE M(GetGridFitMode)() override { return fit; }
    DWRITE_RENDERING_MODE1 M(GetRenderingMode1)() override { return (DWRITE_RENDERING_MODE1)mode; }
};
struct bounds : contour_sink {
    float l = 1e30f, t = 1e30f, r = -1e30f, b = -1e30f;
    void at(pt p) { if (p.x < l) l = p.x; if (p.x > r) r = p.x; if (p.y < t) t = p.y; if (p.y > b) b = p.y; }
    void move(pt p) override { at(p); }
    void line(pt p) override { at(p); }
    void quad(pt c, pt p) override { at(c); at(p); }
    void close() override {}
};
struct analysis : com<IDWriteGlyphRunAnalysis> {
    face *f; UINT32 n; struct one { UINT16 g; float x, y; } *v; float em, m[6]; bool side, aliased, grey; RECT box;
    ~analysis() { if (f) f->Release(); free(v); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteGlyphRunAnalysis); }
    void draw(contour_sink &s)
    {
        const float k = em / (float)f->f.upem;
        for (UINT32 i = 0; i < n; i++) {
            const float a[6] = { side ? 0 : k, side ? k : 0, side ? k : 0, side ? 0 : -k, v[i].x, v[i].y }; float q[6];
            for (int j = 0; j < 6; j += 2) { q[j] = a[j] * m[0] + a[j + 1] * m[2]; q[j + 1] = a[j] * m[1] + a[j + 1] * m[3]; }
            q[4] += m[4]; q[5] += m[5];
            f->glyph_out(v[i].g, s, q);
        }
    }
    HRESULT init(const DWRITE_GLYPH_RUN *r, const DWRITE_MATRIX *t, float ppd, float ox, float oy, int mode, int aa)
    {
        if (!r || !(f = face::of(r->fontFace)) || (mode != DWRITE_RENDERING_MODE_ALIASED && mode == DWRITE_RENDERING_MODE_OUTLINE)) return E_INVALIDARG;
        v = (one *)malloc(sizeof *v * (r->glyphCount + 1)); if (!v) return E_OUTOFMEMORY;
        em = r->fontEmSize; side = r->isSideways; aliased = mode == DWRITE_RENDERING_MODE_ALIASED; grey = aa == DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE;
        f->walk(r->glyphIndices, r->glyphAdvances, r->glyphOffsets, r->glyphCount, em, r->bidiLevel & 1, [&](unsigned g, float x, float y) { v[n].g = (UINT16)g; v[n].x = x + ox; v[n++].y = y + oy; });
        m[0] = m[3] = 1;
        if (t) { m[0] = t->m11; m[1] = t->m12; m[2] = t->m21; m[3] = t->m22; m[4] = t->dx; m[5] = t->dy; }
        for (float &x : m) x *= ppd;
        bounds b; draw(b);
        if (b.l <= b.r && b.r - b.l < 16384 && b.b - b.t < 16384 && fabsf(b.l) < 1e8f && fabsf(b.t) < 1e8f) { const int p = aliased || grey ? 0 : 1; SetRect(&box, (int)floorf(b.l) - p, (int)floorf(b.t), (int)ceilf(b.r) + p, (int)ceilf(b.b)); }
        return S_OK;
    }
    bool fits(DWRITE_TEXTURE_TYPE t) const { return (t == DWRITE_TEXTURE_ALIASED_1x1) == (aliased || grey); }
    HRESULT M(GetAlphaTextureBounds)(DWRITE_TEXTURE_TYPE t, RECT *r) override { if (fits(t)) *r = box; else SetRectEmpty(r); return S_OK; }
    HRESULT M(CreateAlphaTexture)(DWRITE_TEXTURE_TYPE t, const RECT *r, BYTE *o, UINT32 z) override
    {
        if (!r || !o || r->right < r->left || r->bottom < r->top) return E_INVALIDARG;
        const int W = r->right - r->left, H = r->bottom - r->top, ch = t == DWRITE_TEXTURE_CLEARTYPE_3x1 ? 3 : 1;
        if ((UINT64)W * (UINT64)H * (UINT64)ch > z) return E_NOT_SUFFICIENT_BUFFER;
        if (!W || !H) return S_OK;
        memset(o, 0, (size_t)W * (size_t)H * (size_t)ch);
        if (!fits(t)) return DWRITE_E_UNSUPPORTEDOPERATION;
        raster q(r->left, r->top, W * ch, H, (float)ch);
        if (!q.a) return E_OUTOFMEMORY;
        draw(q); q.out(o, (size_t)W * (size_t)ch);
        if (aliased) for (int i = 0; i < W * H; i++) o[i] = o[i] >= 128 ? 255 : 0;
        if (ch == 3) for (int y = 0; y < H; y++) {            /* each subpixel takes a third from its neighbours: no colour fringes */
            BYTE *p = o + (size_t)y * (size_t)W * 3; int a = 0;
            for (int x = 0; x < W * 3; x++) { const int c = p[x], d = x + 1 < W * 3 ? p[x + 1] : 0; p[x] = (BYTE)((a + c + d + 1) / 3); a = c; }
        }
        return S_OK;
    }
    HRESULT M(GetAlphaBlendParams)(IDWriteRenderingParams *p, FLOAT *g, FLOAT *e, FLOAT *c) override { if (!p) return E_INVALIDARG; *g = p->GetGamma(); *e = p->GetEnhancedContrast(); *c = p->GetClearTypeLevel(); return S_OK; }
};
static HRESULT make_analysis(const DWRITE_GLYPH_RUN *r, const DWRITE_MATRIX *t, float ppd, float x, float y, int mode, int aa, IDWriteGlyphRunAnalysis **o)
{ analysis *a = NEW analysis; *o = NULL; if (!a) return E_OUTOFMEMORY; const HRESULT h = a->init(r, t, ppd, x, y, mode, aa); if (FAILED(h)) a->Release(); else *o = a; return h; }

struct target : com<IDWriteBitmapRenderTarget1> {            /* a memory DC with a 32-bit picture */
    HDC dc = NULL; HBITMAP bmp = NULL; HGDIOBJ old = NULL; UINT32 *px = NULL; SIZE sz = { 0, 0 }; float ppd = 1; DWRITE_MATRIX m = { 1, 0, 0, 1, 0, 0 }; DWRITE_TEXT_ANTIALIAS_MODE aa = DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE;
    ~target() { if (bmp) { SelectObject(dc, old); DeleteObject(bmp); } if (dc) DeleteDC(dc); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteBitmapRenderTarget) || r == __uuidof(IDWriteBitmapRenderTarget1); }
    HRESULT M(DrawGlyphRun)(FLOAT x, FLOAT y, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN *run, IDWriteRenderingParams *p, COLORREF col, RECT *bb) override
    {
        IDWriteGlyphRunAnalysis *a; const int mode = p ? p->GetRenderingMode() : 0; const bool al = mode == DWRITE_RENDERING_MODE_ALIASED, one = al || aa == DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE;
        HRESULT h = make_analysis(run, &m, ppd, x, y, mode == DWRITE_RENDERING_MODE_OUTLINE ? DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC : mode, one ? DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE : DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE, &a);
        if (FAILED(h)) return h;
        RECT r, w = { 0, 0, sz.cx, sz.cy }, q; const DWRITE_TEXTURE_TYPE t = one ? DWRITE_TEXTURE_ALIASED_1x1 : DWRITE_TEXTURE_CLEARTYPE_3x1; const int ch = one ? 1 : 3;
        a->GetAlphaTextureBounds(t, &r);
        if (bb) *bb = r;
        if (IntersectRect(&q, &r, &w) && px) {
            const size_t W = (size_t)(q.right - q.left), H = (size_t)(q.bottom - q.top); BYTE *b = (BYTE *)malloc(W * H * (size_t)ch);
            if (!b) h = E_OUTOFMEMORY;
            else if (SUCCEEDED(h = a->CreateAlphaTexture(t, &q, b, (UINT32)(W * H * (size_t)ch)))) {
                GdiFlush();
                for (size_t j = 0; j < H; j++) for (size_t i = 0; i < W; i++) {
                    UINT32 &d = px[((size_t)q.top + j) * (size_t)sz.cx + (size_t)q.left + i], o = d & 0xFF000000u; const BYTE *s = b + (j * W + i) * (size_t)ch;
                    for (int k = 0; k < 3; k++) { const int sh = 16 - 8 * k, v = s[ch == 3 ? k : 0], c = (int)(col >> (8 * k) & 255), e = (int)(d >> sh & 255); o |= (UINT32)(e + ((c - e) * v + (c > e ? 127 : -127)) / 255) << sh; }
                    d = o;
                }
            }
            free(b);
        }
        a->Release();
        return h;
    }
    HDC M(GetMemoryDC)() override { return dc; }
    FLOAT M(GetPixelsPerDip)() override { return ppd; }
    HRESULT M(SetPixelsPerDip)(FLOAT p) override { if (!(p > 0)) return E_INVALIDARG; ppd = p; return S_OK; }
    HRESULT M(GetCurrentTransform)(DWRITE_MATRIX *t) override { *t = m; return S_OK; }
    HRESULT M(SetCurrentTransform)(const DWRITE_MATRIX *t) override { static const DWRITE_MATRIX id = { 1, 0, 0, 1, 0, 0 }; m = t ? *t : id; return S_OK; }
    HRESULT M(GetSize)(SIZE *s) override { *s = sz; return S_OK; }
    HRESULT M(Resize)(UINT32 w, UINT32 h) override
    {
        if (w > 16384 || h > 16384) return E_INVALIDARG;
        BITMAPINFO bi; memset(&bi, 0, sizeof bi); bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w ? (LONG)w : 1; bi.bmiHeader.biHeight = h ? -(LONG)h : -1; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        void *p; const HBITMAP b = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &p, NULL, 0);
        if (!b) return E_OUTOFMEMORY;
        const HGDIOBJ o = SelectObject(dc, b); if (bmp) DeleteObject(bmp); else old = o;
        bmp = b; px = (UINT32 *)p; sz.cx = (LONG)w; sz.cy = (LONG)h;
        return S_OK;
    }
    DWRITE_TEXT_ANTIALIAS_MODE M(GetTextAntialiasMode)() override { return aa; }
    HRESULT M(SetTextAntialiasMode)(DWRITE_TEXT_ANTIALIAS_MODE a) override { aa = a; return S_OK; }
};

struct interop : com<IDWriteGdiInterop1> {
    bool is(REFIID r) override { return r == __uuidof(IDWriteGdiInterop) || r == __uuidof(IDWriteGdiInterop1); }
    HRESULT M(CreateFontFromLOGFONT)(const LOGFONTW *l, IDWriteFont **o) override { return CreateFontFromLOGFONT(l, NULL, o); }
    HRESULT M(CreateFontFromLOGFONT)(const LOGFONTW *l, IDWriteFontCollection *c, IDWriteFont **o) override
    {
        *o = NULL; if (!l) return E_INVALIDARG;
        IDWriteFontCollection *q = c ? (c->AddRef(), c) : collection::sys(); UINT32 i; WINBOOL e = FALSE; HRESULT h = DWRITE_E_NOFONT; IDWriteFontFamily *f;
        if (!q) return E_OUTOFMEMORY;
        q->FindFamilyName(l->lfFaceName, &i, &e);
        if (e && SUCCEEDED(h = q->GetFontFamily(i, &f))) { h = f->GetFirstMatchingFont((DWRITE_FONT_WEIGHT)(l->lfWeight ? l->lfWeight : 400), DWRITE_FONT_STRETCH_NORMAL, l->lfItalic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, o); f->Release(); }
        q->Release();
        return h;
    }
    static void to_log(IDWriteFontFace3 *f, LOGFONTW *l) { memset(l, 0, sizeof *l); l->lfWeight = f->GetWeight(); l->lfItalic = f->GetStyle() != 0; l->lfCharSet = DEFAULT_CHARSET; l->lfOutPrecision = OUT_OUTLINE_PRECIS; IDWriteLocalizedStrings *s; if (SUCCEEDED(f->GetFamilyNames(&s))) { s->GetString(0, l->lfFaceName, LF_FACESIZE); s->Release(); } }
    HRESULT M(ConvertFontToLOGFONT)(IDWriteFont *f, LOGFONTW *l, WINBOOL *sys) override
    {
        if (!f || !l) return E_INVALIDARG;
        IDWriteFontFace *a; HRESULT h = f->CreateFontFace(&a); if (FAILED(h)) return h;
        h = ConvertFontFaceToLOGFONT(a, l);
        if (sys) { collection *c = collection::sys(); IDWriteFont *q = NULL; *sys = c && SUCCEEDED(c->GetFontFromFontFace(a, &q)); if (q) q->Release(); if (c) c->Release(); }
        a->Release();
        return h;
    }
    HRESULT M(ConvertFontFaceToLOGFONT)(IDWriteFontFace *f, LOGFONTW *l) override { face *q = face::of(f); if (!q || !l) return E_INVALIDARG; to_log(q, l); q->Release(); return S_OK; }
    HRESULT M(CreateFontFaceFromHdc)(HDC dc, IDWriteFontFace **o) override
    {
        *o = NULL; LOGFONTW l; if (!GetObjectW(GetCurrentObject(dc, OBJ_FONT), sizeof l, &l)) return E_FAIL;
        GetTextFaceW(dc, LF_FACESIZE, l.lfFaceName);
        IDWriteFont *f; HRESULT h = CreateFontFromLOGFONT(&l, &f);
        if (SUCCEEDED(h)) { h = f->CreateFontFace(o); f->Release(); return h; }
        const DWORD z = GetFontData(dc, 0, 0, NULL, 0);        /* a font that only this process has (AddFontMemResourceEx) */
        if (z == GDI_ERROR || !z) return h;
        uint8_t *p = (uint8_t *)malloc(z); if (!p) return E_OUTOFMEMORY;
        if (GetFontData(dc, 0, 0, p, z) != z) { free(p); return E_FAIL; }
        desc d; memset(&d, 0, sizeof d); if (!(d.b = bytes_new(p, z))) return E_OUTOFMEMORY;
        lstrcpyW(d.family, l.lfFaceName); d.weight = l.lfWeight ? l.lfWeight : 400; d.stretch = 5; d.style = l.lfItalic ? DWRITE_FONT_STYLE_ITALIC : 0;
        face *q; h = make_face(d, &q); *o = q; drop(d.b);
        return h;
    }
    HRESULT M(CreateBitmapRenderTarget)(HDC dc, UINT32 w, UINT32 h, IDWriteBitmapRenderTarget **o) override { target *t = NEW target; *o = NULL; if (!t) return E_OUTOFMEMORY; t->dc = CreateCompatibleDC(dc); const HRESULT r = t->dc ? t->Resize(w, h) : E_FAIL; if (FAILED(r)) t->Release(); else *o = t; return r; }
    HRESULT M(GetFontSignature_)(IDWriteFontFace *f, FONTSIGNATURE *s) override { face *q = face::of(f); if (!q) return E_INVALIDARG; uint32_t l, t = q->f.table(TAG('O', 'S', '/', '2'), &l); memset(s, 0, sizeof *s); if (t) { for (int i = 0; i < 4; i++) s->fsUsb[i] = q->f.u32_(t + 42 + 4 * (uint32_t)i); for (int i = 0; i < 2; i++) s->fsCsb[i] = q->f.u32_(t + 78 + 4 * (uint32_t)i); } q->Release(); return S_OK; }
    HRESULT M(GetFontSignature)(IDWriteFont *f, FONTSIGNATURE *s) override { IDWriteFontFace *a; if (!f) return E_INVALIDARG; HRESULT h = f->CreateFontFace(&a); if (SUCCEEDED(h)) { h = GetFontSignature_(a, s); a->Release(); } return h; }
    HRESULT M(GetMatchingFontsByLOGFONT)(const LOGFONTW *, IDWriteFontSet *, IDWriteFontSet **o) override { *o = NULL; return E_NOTIMPL; }
};

/* ==== fallback ============================================================= */
struct fallback : com<IDWriteFontFallback> {
    struct rule { DWRITE_UNICODE_RANGE r; WCHAR fam[LF_FACESIZE]; IDWriteFontCollection *c; float scale; } *v = NULL; UINT32 n = 0; bool sys = false;
    ~fallback() { for (UINT32 i = 0; i < n; i++) if (v[i].c) v[i].c->Release(); free(v); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFontFallback); }
    bool add(const rule &x) { rule *q = (rule *)realloc(v, sizeof *v * (n + 1)); if (!q) return false; v = q; v[n++] = x; if (x.c) x.c->AddRef(); return true; }
    static IDWriteFont *from(IDWriteFontCollection *c, const WCHAR *fam, UINT32 ch, DWRITE_FONT_WEIGHT w, DWRITE_FONT_STRETCH st, DWRITE_FONT_STYLE sy)
    {
        UINT32 i; WINBOOL e = FALSE; IDWriteFontFamily *f; IDWriteFont *o = NULL;
        c->FindFamilyName(fam, &i, &e);
        if (e && SUCCEEDED(c->GetFontFamily(i, &f))) { if (SUCCEEDED(f->GetFirstMatchingFont(w, st, sy, &o))) { o->HasCharacter(ch, &e); if (!e) { o->Release(); o = NULL; } } f->Release(); }
        return o;
    }
    HRESULT M(MapCharacters)(IDWriteTextAnalysisSource *src, UINT32 pos, UINT32 len, IDWriteFontCollection *base, const WCHAR *fam, DWRITE_FONT_WEIGHT w, DWRITE_FONT_STYLE sy, DWRITE_FONT_STRETCH st, UINT32 *mapped, IDWriteFont **o, FLOAT *scale) override
    {
        if (!src || !mapped || !o || !scale) return E_INVALIDARG;
        *mapped = 0; *o = NULL; *scale = 1;
        if (!len) return S_OK;
        collection *s = collection::sys(); if (!s) return E_OUTOFMEMORY;
        IDWriteFont *cur = NULL; bool first = true;
        while (*mapped < len) {                               /* as many characters as the same font has */
            const WCHAR *t; UINT32 tn; HRESULT h = src->GetTextAtPosition(pos + *mapped, &t, &tn);
            if (FAILED(h)) { if (cur) cur->Release(); s->Release(); return h; }
            if (!t || !tn) break;
            UINT32 c = t[0], u = 1; if (tn > 1 && *mapped + 1 < len && (c & 0xFC00) == 0xD800 && (t[1] & 0xFC00) == 0xDC00) { c = 0x10000 + ((c & 0x3FF) << 10) + (t[1] & 0x3FF); u = 2; }
            const bool mark = c < 0x20 || (c >= 0x300 && c < 0x370) || (c >= 0x200B && c < 0x2010) || (c >= 0xFE00 && c < 0xFE10);
            if (!first && mark) { *mapped += u; continue; }
            IDWriteFont *f = fam ? from(base ? base : s, fam, c, w, st, sy) : NULL; float sc = 1;
            for (UINT32 i = 0; i < n && !f; i++) if (c >= v[i].r.first && c <= v[i].r.last && (f = from(v[i].c ? v[i].c : s, v[i].fam, c, w, st, sy))) sc = v[i].scale;
            for (UINT32 i = 0; sys && i < s->n && !f; i++) f = from(s, s->v[i].name, c, w, st, sy);
            if (first) { cur = f; *scale = sc; first = false; *mapped = u; continue; }
            const bool same = f && cur ? static_cast<IDWriteFont3 *>(cur)->Equals(f) : f == cur;
            if (f) f->Release();
            if (!same) break;
            *mapped += u;
        }
        s->Release();
        *o = cur;
        return S_OK;
    }
};
struct fbuilder : com<IDWriteFontFallbackBuilder> {
    fallback *f = NEW fallback;
    ~fbuilder() { if (f) f->Release(); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFontFallbackBuilder); }
    HRESULT M(AddMapping)(const DWRITE_UNICODE_RANGE *r, UINT32 rn, const WCHAR **fam, UINT32 fn, IDWriteFontCollection *c, const WCHAR *, const WCHAR *, FLOAT sc) override
    { if (!f || !r || !rn || !fam || !fn) return E_INVALIDARG; for (UINT32 i = 0; i < rn; i++) for (UINT32 k = 0; k < fn; k++) { fallback::rule x; x.r = r[i]; lstrcpynW(x.fam, fam[k], LF_FACESIZE); x.c = c; x.scale = sc; if (!f->add(x)) return E_OUTOFMEMORY; } return S_OK; }
    HRESULT M(AddMappings)(IDWriteFontFallback *o) override { fallback *q = static_cast<fallback *>(o); if (!f || !q) return E_INVALIDARG; for (UINT32 i = 0; i < q->n; i++) if (!f->add(q->v[i])) return E_OUTOFMEMORY; f->sys |= q->sys; return S_OK; }
    HRESULT M(CreateFontFallback)(IDWriteFontFallback **o) override { fallback *q = NEW fallback; *o = NULL; if (!q || !f) return E_OUTOFMEMORY; for (UINT32 i = 0; i < f->n; i++) q->add(f->v[i]); q->sys = f->sys; *o = q; return S_OK; }
};

#include "text.h"
#include "layout.h"

/* ==== the factory ========================================================== */
struct factory : com<IDWriteFactory6> {
    IDWriteFontFileLoader *fl[32]; IDWriteFontCollectionLoader *cl[32];
    ~factory() { for (auto x : fl) if (x) x->Release(); for (auto x : cl) if (x) x->Release(); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteFactory) || r == __uuidof(IDWriteFactory1) || r == __uuidof(IDWriteFactory2) || r == __uuidof(IDWriteFactory3) || r == __uuidof(IDWriteFactory4) || r == __uuidof(IDWriteFactory5) || r == __uuidof(IDWriteFactory6); }
    template <class T> static HRESULT reg(T **v, T *l) { if (!l) return E_INVALIDARG; for (int i = 0; i < 32; i++) if (v[i] == l) return DWRITE_E_ALREADYREGISTERED; for (int i = 0; i < 32; i++) if (!v[i]) { v[i] = l; l->AddRef(); return S_OK; } return E_OUTOFMEMORY; }
    template <class T> static HRESULT unreg(T **v, T *l) { for (int i = 0; l && i < 32; i++) if (v[i] == l) { v[i] = NULL; l->Release(); return S_OK; } return E_INVALIDARG; }

    HRESULT M(GetSystemFontCollection)(IDWriteFontCollection **o, WINBOOL) override { return give(collection::sys(), o); }
    HRESULT M(GetSystemFontCollection)(WINBOOL, IDWriteFontCollection1 **o, WINBOOL) override { return give(collection::sys(), o); }
    HRESULT M(GetSystemFontCollection)(WINBOOL, DWRITE_FONT_FAMILY_MODEL, IDWriteFontCollection2 **o) override { return give(collection::sys(), o); }
    HRESULT M(CreateCustomFontCollection)(IDWriteFontCollectionLoader *l, const void *key, UINT32 n, IDWriteFontCollection **o) override
    {
        *o = NULL; bool known = false; for (auto x : cl) if (x && x == l) known = true;
        if (!known) return E_INVALIDARG;
        IDWriteFontFileEnumerator *e = NULL; HRESULT h = l->CreateEnumeratorFromKey(this, key, n, &e);
        if (FAILED(h) || !e) return FAILED(h) ? h : E_FAIL;
        collection *c = NEW collection; WINBOOL more = FALSE;
        while (c && SUCCEEDED(h = e->MoveNext(&more)) && more) { IDWriteFontFile *f = NULL; if (FAILED(h = e->GetCurrentFontFile(&f))) break; bytes *b = f ? fontfile::load(f) : NULL; if (b) { c->add_file(b); drop(b); } if (f) f->Release(); }
        e->Release();
        if (!c) return E_OUTOFMEMORY;
        if (FAILED(h)) { c->Release(); return h; }
        c->simulate(); *o = c;
        return S_OK;
    }
    HRESULT M(RegisterFontCollectionLoader)(IDWriteFontCollectionLoader *l) override { return reg(cl, l); }
    HRESULT M(UnregisterFontCollectionLoader)(IDWriteFontCollectionLoader *l) override { return unreg(cl, l); }
    HRESULT M(CreateFontFileReference)(const WCHAR *path, const FILETIME *, IDWriteFontFile **o) override
    {
        *o = NULL; if (!path) return E_INVALIDARG;
        const HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_ACCESS_DENIED ? DWRITE_E_FILEACCESS : DWRITE_E_FILENOTFOUND;
        const DWORD z = GetFileSize(h, NULL); DWORD got = 0; uint8_t *p = z && z < 256u << 20 ? (uint8_t *)malloc(z) : NULL;
        const bool ok = p && ReadFile(h, p, z, &got, NULL) && got == z; CloseHandle(h);
        if (!ok) { free(p); return DWRITE_E_FILEACCESS; }
        bytes *b = bytes_new(p, z); if (!b) return E_OUTOFMEMORY;
        const HRESULT r = file_of(b, o); drop(b);
        return r;
    }
    HRESULT M(CreateCustomFontFileReference)(const void *key, UINT32 n, IDWriteFontFileLoader *l, IDWriteFontFile **o) override { *o = NULL; bool known = l && l == (IDWriteFontFileLoader *)g_mem; for (auto x : fl) if (x && x == l) known = true; return known && key ? give(NEW fontfile(l, key, n), o) : E_INVALIDARG; }
    static HRESULT from_file(IDWriteFontFile *f, UINT32 i, int sim, face **o)
    {
        *o = NULL; bytes *b = f ? fontfile::load(f) : NULL; if (!b) return DWRITE_E_FILEFORMAT;
        collection *c = NEW collection; HRESULT h = DWRITE_E_FILEFORMAT;          /* reads family, weight and style */
        if (c) { c->add_file(b); for (UINT32 a = 0; a < c->n && !*o; a++) for (UINT32 k = 0; k < c->v[a].n && !*o; k++) if (c->v[a].v[k].face == i) { desc d = c->v[a].v[k]; d.sim = sim; if (sim & 1) d.weight = 700; if (sim & 2) d.style = DWRITE_FONT_STYLE_OBLIQUE; h = make_face(d, o); } c->Release(); }
        if (!*o) { desc d; memset(&d, 0, sizeof d); d.b = b; d.face = i; d.weight = 400; d.stretch = 5; d.sim = sim; h = make_face(d, o); }       /* without a name */
        drop(b);
        return h;
    }
    HRESULT M(CreateFontFace)(DWRITE_FONT_FACE_TYPE, UINT32 n, IDWriteFontFile *const *f, UINT32 i, DWRITE_FONT_SIMULATIONS s, IDWriteFontFace **o) override { *o = NULL; if (n != 1 || !f) return E_INVALIDARG; face *q; const HRESULT h = from_file(f[0], i, s, &q); *o = q; return h; }
    static HRESULT mk(IDWriteRenderingParams3 **o, float g, float e, float eg, float c, DWRITE_PIXEL_GEOMETRY geo, int mode, int fit) { params *p = NEW params; *o = p; if (!p) return E_OUTOFMEMORY; p->g = g; p->e = e; p->eg = eg; p->ct = c; p->geo = geo; p->mode = mode; p->fit = (DWRITE_GRID_FIT_MODE)fit; return S_OK; }
    HRESULT M(CreateRenderingParams)(IDWriteRenderingParams **o) override { return give(NEW params, o); }
    HRESULT M(CreateMonitorRenderingParams)(HMONITOR, IDWriteRenderingParams **o) override { return give(NEW params, o); }
    HRESULT M(CreateCustomRenderingParams)(FLOAT g, FLOAT e, FLOAT c, DWRITE_PIXEL_GEOMETRY geo, DWRITE_RENDERING_MODE m, IDWriteRenderingParams **o) override { IDWriteRenderingParams3 *p; const HRESULT h = mk(&p, g, e, 1, c, geo, m, 0); *o = p; return h; }
    HRESULT M(CreateCustomRenderingParams)(FLOAT g, FLOAT e, FLOAT eg, FLOAT c, DWRITE_PIXEL_GEOMETRY geo, DWRITE_RENDERING_MODE m, IDWriteRenderingParams1 **o) override { IDWriteRenderingParams3 *p; const HRESULT h = mk(&p, g, e, eg, c, geo, m, 0); *o = p; return h; }
    HRESULT M(CreateCustomRenderingParams)(FLOAT g, FLOAT e, FLOAT eg, FLOAT c, DWRITE_PIXEL_GEOMETRY geo, DWRITE_RENDERING_MODE m, DWRITE_GRID_FIT_MODE f, IDWriteRenderingParams2 **o) override { IDWriteRenderingParams3 *p; const HRESULT h = mk(&p, g, e, eg, c, geo, m, f); *o = p; return h; }
    HRESULT M(CreateCustomRenderingParams)(FLOAT g, FLOAT e, FLOAT eg, FLOAT c, DWRITE_PIXEL_GEOMETRY geo, DWRITE_RENDERING_MODE1 m, DWRITE_GRID_FIT_MODE f, IDWriteRenderingParams3 **o) override { return mk(o, g, e, eg, c, geo, m, f); }
    HRESULT M(RegisterFontFileLoader)(IDWriteFontFileLoader *l) override { return reg(fl, l); }
    HRESULT M(UnregisterFontFileLoader)(IDWriteFontFileLoader *l) override { return unreg(fl, l); }
    HRESULT M(CreateTextFormat)(const WCHAR *fam, IDWriteFontCollection *c, DWRITE_FONT_WEIGHT w, DWRITE_FONT_STYLE sy, DWRITE_FONT_STRETCH st, FLOAT size, const WCHAR *loc, IDWriteTextFormat **o) override
    {
        *o = NULL; if (!fam || !loc || !(size > 0)) return E_INVALIDARG;
        format *f = NEW format; if (!f) return E_OUTOFMEMORY;
        fmtdata &d = f->d; d.fam = _wcsdup(fam); d.loc = _wcsdup(loc); d.w = w; d.sy = sy; d.st = st; d.size = size; d.tab = size * 4; d.llw = TRUE;
        if (!d.fam || !d.loc) { f->Release(); return E_OUTOFMEMORY; }
        if (c) { c->AddRef(); d.c = c; } else d.c = collection::sys();
        *o = f;
        return S_OK;
    }
    HRESULT M(CreateTypography)(IDWriteTypography **o) override { return give(NEW typography, o); }
    HRESULT M(GetGdiInterop)(IDWriteGdiInterop **o) override { return give(NEW interop, o); }
    HRESULT M(CreateTextLayout)(const WCHAR *s, UINT32 n, IDWriteTextFormat *f, FLOAT w, FLOAT h, IDWriteTextLayout **o) override { return make_layout(s, n, f, w, h, false, 1, o); }
    HRESULT M(CreateGdiCompatibleTextLayout)(const WCHAR *s, UINT32 n, IDWriteTextFormat *f, FLOAT w, FLOAT h, FLOAT ppd, const DWRITE_MATRIX *, WINBOOL, IDWriteTextLayout **o) override { return make_layout(s, n, f, w, h, true, ppd, o); }
    HRESULT M(CreateEllipsisTrimmingSign)(IDWriteTextFormat *f, IDWriteInlineObject **o) override { return make_ellipsis(f, o); }
    HRESULT M(CreateTextAnalyzer)(IDWriteTextAnalyzer **o) override { return give(NEW analyzer, o); }
    HRESULT M(CreateNumberSubstitution)(DWRITE_NUMBER_SUBSTITUTION_METHOD, const WCHAR *, WINBOOL, IDWriteNumberSubstitution **o) override { struct ns : com<IDWriteNumberSubstitution> { bool is(REFIID r) override { return r == __uuidof(IDWriteNumberSubstitution); } }; return give(NEW ns, o); }
    HRESULT M(CreateGlyphRunAnalysis)(const DWRITE_GLYPH_RUN *r, FLOAT ppd, const DWRITE_MATRIX *t, DWRITE_RENDERING_MODE m, DWRITE_MEASURING_MODE, FLOAT x, FLOAT y, IDWriteGlyphRunAnalysis **o) override { return make_analysis(r, t, ppd, x, y, m, DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE, o); }
    HRESULT M(CreateGlyphRunAnalysis)(const DWRITE_GLYPH_RUN *r, const DWRITE_MATRIX *t, DWRITE_RENDERING_MODE m, DWRITE_MEASURING_MODE, DWRITE_GRID_FIT_MODE, DWRITE_TEXT_ANTIALIAS_MODE a, FLOAT x, FLOAT y, IDWriteGlyphRunAnalysis **o) override { return make_analysis(r, t, 1, x, y, m, a, o); }
    HRESULT M(CreateGlyphRunAnalysis)(const DWRITE_GLYPH_RUN *r, const DWRITE_MATRIX *t, DWRITE_RENDERING_MODE1 m, DWRITE_MEASURING_MODE, DWRITE_GRID_FIT_MODE, DWRITE_TEXT_ANTIALIAS_MODE a, FLOAT x, FLOAT y, IDWriteGlyphRunAnalysis **o) override { return make_analysis(r, t, 1, x, y, m == 7 ? 5 : m, a, o); }
    HRESULT M(GetEudcFontCollection)(IDWriteFontCollection **o, WINBOOL) override { return give(NEW collection, o); }
    HRESULT M(GetSystemFontFallback)(IDWriteFontFallback **o) override { fallback *f = NEW fallback; if (f) f->sys = true; return give(f, o); }
    HRESULT M(CreateFontFallbackBuilder)(IDWriteFontFallbackBuilder **o) override { return give(NEW fbuilder, o); }
    HRESULT M(TranslateColorGlyphRun)(FLOAT, FLOAT, const DWRITE_GLYPH_RUN *, const DWRITE_GLYPH_RUN_DESCRIPTION *, DWRITE_MEASURING_MODE, const DWRITE_MATRIX *, UINT32, IDWriteColorGlyphRunEnumerator **o) override { *o = NULL; return DWRITE_E_NOCOLOR; }
    HRESULT M(TranslateColorGlyphRun)(D2D1_POINT_2F, const DWRITE_GLYPH_RUN *, const DWRITE_GLYPH_RUN_DESCRIPTION *, DWRITE_GLYPH_IMAGE_FORMATS, DWRITE_MEASURING_MODE, const DWRITE_MATRIX *, UINT32, IDWriteColorGlyphRunEnumerator1 **o) override { *o = NULL; return DWRITE_E_NOCOLOR; }
    HRESULT M(CreateFontFaceReference_)(IDWriteFontFile *f, UINT32 i, DWRITE_FONT_SIMULATIONS s, IDWriteFontFaceReference **o) override { face *q; *o = NULL; HRESULT h = from_file(f, i, s, &q); if (SUCCEEDED(h)) { h = make_ref(q->d, o); q->Release(); } return h; }
    HRESULT M(CreateFontFaceReference)(const WCHAR *p, const FILETIME *t, UINT32 i, DWRITE_FONT_SIMULATIONS s, IDWriteFontFaceReference **o) override { IDWriteFontFile *f; *o = NULL; HRESULT h = CreateFontFileReference(p, t, &f); if (SUCCEEDED(h)) { h = CreateFontFaceReference_(f, i, s, o); f->Release(); } return h; }
    HRESULT M(CreateFontFaceReference)(IDWriteFontFile *, UINT32, DWRITE_FONT_SIMULATIONS, const DWRITE_FONT_AXIS_VALUE *, UINT32, IDWriteFontFaceReference1 **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(GetSystemFontSet)(IDWriteFontSet **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(GetSystemFontSet)(WINBOOL, IDWriteFontSet1 **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateFontSetBuilder)(IDWriteFontSetBuilder **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateFontSetBuilder)(IDWriteFontSetBuilder1 **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateFontSetBuilder)(IDWriteFontSetBuilder2 **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateFontCollectionFromFontSet)(IDWriteFontSet *, IDWriteFontCollection1 **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateFontCollectionFromFontSet)(IDWriteFontSet *, DWRITE_FONT_FAMILY_MODEL, IDWriteFontCollection2 **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(GetFontDownloadQueue)(IDWriteFontDownloadQueue **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(ComputeGlyphOrigins_)(const DWRITE_GLYPH_RUN *r, D2D1_POINT_2F b, D2D1_POINT_2F *o) override { face *f = r ? face::of(r->fontFace) : NULL; if (!f) return E_INVALIDARG; UINT32 i = 0; f->walk(r->glyphIndices, r->glyphAdvances, r->glyphOffsets, r->glyphCount, r->fontEmSize, r->bidiLevel & 1, [&](unsigned, float x, float y) { o[i].x = b.x + x; o[i++].y = b.y + y; }); f->Release(); return S_OK; }
    HRESULT M(ComputeGlyphOrigins)(const DWRITE_GLYPH_RUN *r, DWRITE_MEASURING_MODE, D2D1_POINT_2F b, const DWRITE_MATRIX *, D2D1_POINT_2F *o) override { return ComputeGlyphOrigins_(r, b, o); }
    HRESULT M(CreateInMemoryFontFileLoader)(IDWriteInMemoryFontFileLoader **o) override { return give(NEW memloader, o); }
    HRESULT M(CreateHttpFontFileLoader)(const WCHAR *, const WCHAR *, IDWriteRemoteFontFileLoader **o) override { *o = NULL; return E_NOTIMPL; }
    DWRITE_CONTAINER_TYPE M(AnalyzeContainerType)(const void *p, UINT32 n) override { return n >= 4 && !memcmp(p, "wOFF", 4) ? DWRITE_CONTAINER_TYPE_WOFF : n >= 4 && !memcmp(p, "wOF2", 4) ? DWRITE_CONTAINER_TYPE_WOFF2 : DWRITE_CONTAINER_TYPE_UNKNOWN; }
    HRESULT M(UnpackFontFile)(DWRITE_CONTAINER_TYPE, const void *, UINT32, IDWriteFontFileStream **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateFontResource)(IDWriteFontFile *, UINT32, IDWriteFontResource **o) override { *o = NULL; return E_NOTIMPL; }
    HRESULT M(CreateTextFormat)(const WCHAR *fam, IDWriteFontCollection *c, const DWRITE_FONT_AXIS_VALUE *, UINT32, FLOAT, const WCHAR *, IDWriteTextFormat3 **o) override { (void)fam; (void)c; *o = NULL; return E_NOTIMPL; }
};

extern "C" HRESULT WINAPI DWriteCreateFactory(DWRITE_FACTORY_TYPE type, REFIID iid, IUnknown **o)
{
    static factory *shared; static SRWLOCK l;
    if (!o) return E_INVALIDARG;
    *o = NULL;
    AcquireSRWLockExclusive(&l);
    if (!g_mem) g_mem = NEW memloader;
    factory *f = type == DWRITE_FACTORY_TYPE_SHARED && shared ? (shared->AddRef(), shared) : NEW factory;
    if (f && type == DWRITE_FACTORY_TYPE_SHARED && !shared) { shared = f; f->AddRef(); }
    ReleaseSRWLockExclusive(&l);
    if (!f || !g_mem) return E_OUTOFMEMORY;
    const HRESULT h = f->QueryInterface(iid, (void **)o);
    f->Release();
    return h;
}
