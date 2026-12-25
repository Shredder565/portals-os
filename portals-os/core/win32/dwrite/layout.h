/*
 * layout.h - IDWriteTextFormat and IDWriteTextLayout. Included by dwrite.cpp.
 * A layout is computed when somebody first asks: the text is cut into runs (same formatting, direction, script and font),
 * runs are shaped into clusters, clusters fill lines, and each line is put into visual order. Lengths are in DIPs.
 * Vertical text is not laid out (it comes out horizontal); see README.md.
 */
#pragma once

/* ==== formats: what a layout also is ======================================= */
struct fmtdata {
    WCHAR *fam, *loc; IDWriteFontCollection *c; int w, sy, st; float size; DWRITE_TEXT_ALIGNMENT ta; DWRITE_PARAGRAPH_ALIGNMENT pa; DWRITE_WORD_WRAPPING ww; DWRITE_READING_DIRECTION rd; DWRITE_FLOW_DIRECTION fd; float tab;
    DWRITE_TRIMMING tr; IDWriteInlineObject *sign; DWRITE_LINE_SPACING sp; DWRITE_VERTICAL_GLYPH_ORIENTATION vo; WINBOOL llw; DWRITE_OPTICAL_ALIGNMENT oa; IDWriteFontFallback *fb;
};
template <class I> struct fmtbase : com<I> {
    fmtdata d;
    ~fmtbase() { free(d.fam); free(d.loc); if (d.c) d.c->Release(); if (d.sign) d.sign->Release(); if (d.fb) d.fb->Release(); }
    virtual void changed() {}
    #define SET(name, type, var, max) HRESULT M(Set##name)(type x) override { if ((int)x < 0 || (int)x > (max)) return E_INVALIDARG; d.var = x; changed(); return S_OK; } type M(Get##name)() override { return d.var; }
    SET(TextAlignment, DWRITE_TEXT_ALIGNMENT, ta, 3) SET(ParagraphAlignment, DWRITE_PARAGRAPH_ALIGNMENT, pa, 2) SET(WordWrapping, DWRITE_WORD_WRAPPING, ww, 4) SET(ReadingDirection, DWRITE_READING_DIRECTION, rd, 3) SET(FlowDirection, DWRITE_FLOW_DIRECTION, fd, 3)
    SET(VerticalGlyphOrientation, DWRITE_VERTICAL_GLYPH_ORIENTATION, vo, 1) SET(LastLineWrapping, WINBOOL, llw, 1) SET(OpticalAlignment, DWRITE_OPTICAL_ALIGNMENT, oa, 1)
    #undef SET
    HRESULT M(SetIncrementalTabStop)(FLOAT t) override { if (!(t > 0)) return E_INVALIDARG; d.tab = t; changed(); return S_OK; }
    FLOAT M(GetIncrementalTabStop)() override { return d.tab; }
    HRESULT M(SetTrimming)(const DWRITE_TRIMMING *t, IDWriteInlineObject *s) override { if (!t || (unsigned)t->granularity > 2) return E_INVALIDARG; d.tr = *t; if (s) s->AddRef(); if (d.sign) d.sign->Release(); d.sign = s; changed(); return S_OK; }
    HRESULT M(GetTrimming)(DWRITE_TRIMMING *t, IDWriteInlineObject **s) override { *t = d.tr; if (s) { *s = d.sign; if (d.sign) d.sign->AddRef(); } return S_OK; }
    HRESULT M(SetLineSpacing)(DWRITE_LINE_SPACING_METHOD m, FLOAT s, FLOAT b) override { if ((unsigned)m > 2 || !(s >= 0)) return E_INVALIDARG; d.sp.method = m; d.sp.height = s; d.sp.baseline = b; changed(); return S_OK; }
    HRESULT M(GetLineSpacing)(DWRITE_LINE_SPACING_METHOD *m, FLOAT *s, FLOAT *b) override { *m = d.sp.method; *s = d.sp.height; *b = d.sp.baseline; return S_OK; }
    HRESULT M(SetLineSpacing)(const DWRITE_LINE_SPACING *s) override { if (!s) return E_INVALIDARG; d.sp = *s; changed(); return S_OK; }
    HRESULT M(GetLineSpacing)(DWRITE_LINE_SPACING *s) override { *s = d.sp; return S_OK; }
    HRESULT M(GetFontCollection)(IDWriteFontCollection **o) override { *o = d.c; if (d.c) d.c->AddRef(); return S_OK; }
    UINT32 M(GetFontFamilyNameLength)() override { return (UINT32)lstrlenW(d.fam); }
    HRESULT M(GetFontFamilyName)(WCHAR *o, UINT32 n) override { return strings::put(d.fam, o, n); }
    DWRITE_FONT_WEIGHT M(GetFontWeight)() override { return (DWRITE_FONT_WEIGHT)d.w; }
    DWRITE_FONT_STYLE M(GetFontStyle)() override { return (DWRITE_FONT_STYLE)d.sy; }
    DWRITE_FONT_STRETCH M(GetFontStretch)() override { return (DWRITE_FONT_STRETCH)d.st; }
    FLOAT M(GetFontSize)() override { return d.size; }
    UINT32 M(GetLocaleNameLength)() override { return (UINT32)lstrlenW(d.loc); }
    HRESULT M(GetLocaleName)(WCHAR *o, UINT32 n) override { return strings::put(d.loc, o, n); }
    HRESULT M(SetFontFallback)(IDWriteFontFallback *f) override { if (f) f->AddRef(); if (d.fb) d.fb->Release(); d.fb = f; changed(); return S_OK; }
    HRESULT M(GetFontFallback)(IDWriteFontFallback **f) override { *f = d.fb; if (d.fb) d.fb->AddRef(); return S_OK; }
};
struct format : fmtbase<IDWriteTextFormat2> { bool is(REFIID r) override { return r == __uuidof(IDWriteTextFormat) || r == __uuidof(IDWriteTextFormat1) || r == __uuidof(IDWriteTextFormat2); } };
/* d becomes a copy of any format, also one of a program's */
static HRESULT copy_format(IDWriteTextFormat *f, fmtdata &d)
{
    UINT32 n = f->GetFontFamilyNameLength() + 1; d.fam = (WCHAR *)calloc(n, 2); if (d.fam) f->GetFontFamilyName(d.fam, n);
    n = f->GetLocaleNameLength() + 1; d.loc = (WCHAR *)calloc(n, 2); if (d.loc) f->GetLocaleName(d.loc, n);
    if (!d.fam || !d.loc) return E_OUTOFMEMORY;
    f->GetFontCollection(&d.c); d.w = f->GetFontWeight(); d.sy = f->GetFontStyle(); d.st = f->GetFontStretch(); d.size = f->GetFontSize(); d.ta = f->GetTextAlignment(); d.pa = f->GetParagraphAlignment(); d.ww = f->GetWordWrapping(); d.rd = f->GetReadingDirection(); d.fd = f->GetFlowDirection(); d.tab = f->GetIncrementalTabStop();
    f->GetTrimming(&d.tr, &d.sign); d.sp.fontLineGapUsage = DWRITE_FONT_LINE_GAP_USAGE_DEFAULT; f->GetLineSpacing(&d.sp.method, &d.sp.height, &d.sp.baseline); d.llw = TRUE;
    IDWriteTextFormat1 *g; if (SUCCEEDED(f->QueryInterface(__uuidof(IDWriteTextFormat1), (void **)&g))) { d.vo = g->GetVerticalGlyphOrientation(); d.llw = g->GetLastLineWrapping(); d.oa = g->GetOpticalAlignment(); g->GetFontFallback(&d.fb); g->Release(); }
    return S_OK;
}

/* ==== formatting of ranges ================================================= */
struct attr {
    LONG refs; IDWriteFontCollection *c; WCHAR *fam, *loc; int w, sy, st; float size; bool ul, so, kern; float lead, trail, least; IUnknown *eff; IDWriteInlineObject *obj; IDWriteTypography *ty; face *f;      /* f: found when first needed */
    void hold() { if (c) c->AddRef(); if (eff) eff->AddRef(); if (obj) obj->AddRef(); if (ty) ty->AddRef(); }
    static attr *copy(const attr *o) { attr *a = (attr *)malloc(sizeof *a); if (!a) return NULL; *a = *o; a->refs = 1; a->f = NULL; a->fam = _wcsdup(o->fam); a->loc = _wcsdup(o->loc); if (!a->fam || !a->loc) { free(a->fam); free(a->loc); free(a); return NULL; } a->hold(); return a; }
    void drop() { if (--refs) return; if (c) c->Release(); if (eff) eff->Release(); if (obj) obj->Release(); if (ty) ty->Release(); if (f) f->Release(); free(fam); free(loc); free(this); }
    bool same(const attr *o) const { return c == o->c && w == o->w && sy == o->sy && st == o->st && size == o->size && ul == o->ul && so == o->so && kern == o->kern && lead == o->lead && trail == o->trail && least == o->least && eff == o->eff && obj == o->obj && ty == o->ty && !lstrcmpiW(fam, o->fam) && !lstrcmpW(loc, o->loc); }
};

struct layout : fmtbase<IDWriteTextLayout3> {
    struct span { UINT32 at; attr *a; };                       /* from here to the next one; the last goes on for ever */
    struct run { UINT32 at, n; attr *a; face *f; UINT8 level, script; bool obj; float asc, base, h; int g0, gn, c0, cn; };      /* base: from the top of the line to the baseline; h: the height */
    struct cluster { UINT32 at; UINT16 n; float w; int run, g0, gn; bool wrap, ws, nl, tab, shy; };
    struct item { int run, a, b; UINT8 level; float x, w; };     /* clusters a..b-1 of a run, or (run < 0) the trimming sign */
    struct line { UINT32 at, n, ws, nl; int c0, c1, v0, vn, shown; float y, h, base, x, w, wws, just; bool trimmed; };      /* x: where the text without the blanks at the end begins, w its width; wws with them; just: more for each blank; shown: clusters before the sign */
    WCHAR *t; UINT32 n; float mw, mh; bool gdi; float ppd;
    vec<span> sp; vec<run> rn; vec<cluster> cl; vec<item> it; vec<line> ln; vec<UINT16> gi; vec<float> ga; vec<DWRITE_GLYPH_OFFSET> go; vec<face *> faces; bool ready; HRESULT state; int depth; float signw;
    ~layout() { clear(); for (int i = 0; i < sp.n; i++) sp[i].a->drop(); for (int i = 0; i < faces.n; i++) faces[i]->Release(); free(t); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteTextFormat) || r == __uuidof(IDWriteTextLayout) || r == __uuidof(IDWriteTextLayout1) || r == __uuidof(IDWriteTextLayout2) || r == __uuidof(IDWriteTextLayout3); }
    void clear() { rn.n = cl.n = it.n = ln.n = gi.n = ga.n = go.n = 0; ready = false; }
    void changed() override { clear(); }
    HRESULT init(const WCHAR *s, UINT32 k, IDWriteTextFormat *f, float w, float h)
    {
        HRESULT r = copy_format(f, d); if (FAILED(r)) return r;
        if (!(t = (WCHAR *)malloc((k + 1) * 2))) return E_OUTOFMEMORY;
        if (k) memcpy(t, s, k * 2);
        t[k] = 0; n = k; mw = w; mh = h; attr a; memset(&a, 0, sizeof a); a.c = d.c; a.fam = d.fam; a.loc = d.loc; a.w = d.w; a.sy = d.sy; a.st = d.st; a.size = d.size; a.kern = true;
        attr *q = attr::copy(&a); return q && sp.add({ 0, q }) ? S_OK : E_OUTOFMEMORY;
    }

    /* ---- ranges ---- */
    int find(UINT32 p) const { int lo = 0, hi = sp.n; while (hi - lo > 1) { const int m = (lo + hi) / 2; if (sp[m].at <= p) lo = m; else hi = m; } return lo; }
    bool split(UINT32 p) { const int i = find(p); if (sp[i].at == p) return true; attr *a = attr::copy(sp[i].a); if (!a || !sp.room(1)) { if (a) a->drop(); return false; } memmove(sp.p + i + 2, sp.p + i + 1, sizeof(span) * (size_t)(sp.n - i - 1)); sp.n++; sp[i + 1] = { p, a }; return true; }
    template <class F> HRESULT set(DWRITE_TEXT_RANGE r, F each)
    {
        const UINT32 e = r.length > ~0u - r.startPosition ? ~0u : r.startPosition + r.length; if (r.startPosition >= e) return r.length ? E_INVALIDARG : S_OK;
        if (!split(r.startPosition) || (e != ~0u && !split(e))) return E_OUTOFMEMORY;
        for (int i = find(r.startPosition); i < sp.n && sp[i].at < e; i++) { if (sp[i].a->f) { sp[i].a->f->Release(); sp[i].a->f = NULL; } each(*sp[i].a); }
        int k = 1; for (int i = 1; i < sp.n; i++) if (sp[i].a->same(sp[k - 1].a)) sp[i].a->drop(); else sp[k++] = sp[i];
        sp.n = k; clear();
        return S_OK;
    }
    /* what is set at p, and the range around it in which this kind of property stays the same: the font with the language and the object, or one of the others alone */
    enum { FONT, UL, SO, EFF, TYPO, KERN, SPACE };
    static bool alike(const attr *a, const attr *b, int k)
    {
        switch (k) {
        case UL: return a->ul == b->ul;
        case SO: return a->so == b->so;
        case EFF: return a->eff == b->eff;
        case TYPO: return a->ty == b->ty;
        case KERN: return a->kern == b->kern;
        case SPACE: return a->lead == b->lead && a->trail == b->trail && a->least == b->least;
        default: return a->c == b->c && a->w == b->w && a->sy == b->sy && a->st == b->st && a->size == b->size && a->obj == b->obj && !lstrcmpiW(a->fam, b->fam) && !lstrcmpW(a->loc, b->loc);
        }
    }
    const attr &get(UINT32 p, DWRITE_TEXT_RANGE *r, int k = FONT) const { const int i = find(p); if (r) { int a = i, e = i + 1; while (a && alike(sp[a - 1].a, sp[i].a, k)) a--; while (e < sp.n && alike(sp[e].a, sp[i].a, k)) e++; r->startPosition = sp[a].at; r->length = (e < sp.n ? sp[e].at : ~0u) - sp[a].at; } return *sp[i].a; }
    template <class T> static void swap_in(T *&o, T *v) { if (v) v->AddRef(); if (o) o->Release(); o = v; }
    static HRESULT text_in(WCHAR *&o, const WCHAR *v) { WCHAR *c = _wcsdup(v); if (!c) return E_OUTOFMEMORY; free(o); o = c; return S_OK; }
    #define R_ DWRITE_TEXT_RANGE
    HRESULT M(SetMaxWidth)(FLOAT w) override { if (!(w >= 0)) return E_INVALIDARG; if (w != mw) { mw = w; clear(); } return S_OK; }
    HRESULT M(SetMaxHeight)(FLOAT h) override { if (!(h >= 0)) return E_INVALIDARG; mh = h; clear(); return S_OK; }
    FLOAT M(GetMaxWidth)() override { return mw; }
    FLOAT M(GetMaxHeight)() override { return mh; }
    HRESULT M(SetFontCollection)(IDWriteFontCollection *c, R_ r) override { return set(r, [&](attr &a) { swap_in(a.c, c); }); }
    HRESULT M(SetFontFamilyName)(const WCHAR *s, R_ r) override { return s ? set(r, [&](attr &a) { text_in(a.fam, s); }) : E_INVALIDARG; }
    HRESULT M(SetFontWeight)(DWRITE_FONT_WEIGHT w, R_ r) override { return (int)w > 0 && (int)w < 1000 ? set(r, [&](attr &a) { a.w = w; }) : E_INVALIDARG; }
    HRESULT M(SetFontStyle)(DWRITE_FONT_STYLE s, R_ r) override { return (unsigned)s <= 2 ? set(r, [&](attr &a) { a.sy = s; }) : E_INVALIDARG; }
    HRESULT M(SetFontStretch)(DWRITE_FONT_STRETCH s, R_ r) override { return (unsigned)s <= 9 ? set(r, [&](attr &a) { a.st = s; }) : E_INVALIDARG; }
    HRESULT M(SetFontSize)(FLOAT s, R_ r) override { return s > 0 ? set(r, [&](attr &a) { a.size = s; }) : E_INVALIDARG; }
    HRESULT M(SetUnderline)(WINBOOL u, R_ r) override { return set(r, [&](attr &a) { a.ul = u; }); }
    HRESULT M(SetStrikethrough)(WINBOOL u, R_ r) override { return set(r, [&](attr &a) { a.so = u; }); }
    HRESULT M(SetDrawingEffect)(IUnknown *u, R_ r) override { return set(r, [&](attr &a) { swap_in(a.eff, u); }); }
    HRESULT M(SetInlineObject)(IDWriteInlineObject *u, R_ r) override { return set(r, [&](attr &a) { swap_in(a.obj, u); }); }
    HRESULT M(SetTypography)(IDWriteTypography *u, R_ r) override { return set(r, [&](attr &a) { swap_in(a.ty, u); }); }
    HRESULT M(SetLocaleName)(const WCHAR *s, R_ r) override { return s ? set(r, [&](attr &a) { text_in(a.loc, s); }) : E_INVALIDARG; }
    HRESULT M(SetPairKerning)(WINBOOL k, R_ r) override { return set(r, [&](attr &a) { a.kern = k; }); }
    HRESULT M(SetCharacterSpacing)(FLOAT l, FLOAT tr, FLOAT m, R_ r) override { return m >= 0 ? set(r, [&](attr &a) { a.lead = l; a.trail = tr; a.least = m; }) : E_INVALIDARG; }
    template <class T> static T *lent(T *p) { if (p) p->AddRef(); return p; }
    HRESULT M(GetFontCollection)(UINT32 p, IDWriteFontCollection **o, R_ *r) override { *o = lent(get(p, r).c); return S_OK; }
    HRESULT M(GetFontFamilyNameLength)(UINT32 p, UINT32 *o, R_ *r) override { *o = (UINT32)lstrlenW(get(p, r).fam); return S_OK; }
    HRESULT M(GetFontFamilyName)(UINT32 p, WCHAR *o, UINT32 z, R_ *r) override { return strings::put(get(p, r).fam, o, z); }
    HRESULT M(GetFontWeight)(UINT32 p, DWRITE_FONT_WEIGHT *o, R_ *r) override { *o = (DWRITE_FONT_WEIGHT)get(p, r).w; return S_OK; }
    HRESULT M(GetFontStyle)(UINT32 p, DWRITE_FONT_STYLE *o, R_ *r) override { *o = (DWRITE_FONT_STYLE)get(p, r).sy; return S_OK; }
    HRESULT M(GetFontStretch)(UINT32 p, DWRITE_FONT_STRETCH *o, R_ *r) override { *o = (DWRITE_FONT_STRETCH)get(p, r).st; return S_OK; }
    HRESULT M(GetFontSize)(UINT32 p, FLOAT *o, R_ *r) override { *o = get(p, r).size; return S_OK; }
    HRESULT M(GetUnderline)(UINT32 p, WINBOOL *o, R_ *r) override { *o = get(p, r, UL).ul; return S_OK; }
    HRESULT M(GetStrikethrough)(UINT32 p, WINBOOL *o, R_ *r) override { *o = get(p, r, SO).so; return S_OK; }
    HRESULT M(GetDrawingEffect)(UINT32 p, IUnknown **o, R_ *r) override { *o = lent(get(p, r, EFF).eff); return S_OK; }
    HRESULT M(GetInlineObject)(UINT32 p, IDWriteInlineObject **o, R_ *r) override { *o = lent(get(p, r).obj); return S_OK; }
    HRESULT M(GetTypography)(UINT32 p, IDWriteTypography **o, R_ *r) override { *o = lent(get(p, r, TYPO).ty); return S_OK; }
    HRESULT M(GetLocaleNameLength)(UINT32 p, UINT32 *o, R_ *r) override { *o = (UINT32)lstrlenW(get(p, r).loc); return S_OK; }
    HRESULT M(GetLocaleName)(UINT32 p, WCHAR *o, UINT32 z, R_ *r) override { return strings::put(get(p, r).loc, o, z); }
    HRESULT M(GetPairKerning)(UINT32 p, WINBOOL *o, R_ *r) override { *o = get(p, r, KERN).kern; return S_OK; }
    HRESULT M(GetCharacterSpacing)(UINT32 p, FLOAT *l, FLOAT *tr, FLOAT *m, R_ *r) override { const attr &a = get(p, r, SPACE); *l = a.lead; *tr = a.trail; *m = a.least; return S_OK; }
    #undef R_

    /* ---- fonts ---- */
    face *keep(face *f)                                         /* one object for each font of this layout; takes the reference */
    { if (!f) return NULL; for (int i = 0; i < faces.n; i++) if (faces[i]->Equals(f)) { f->Release(); return faces[i]; } if (!faces.add(f)) { f->Release(); return NULL; } return f; }
    face *base_face(attr &a)
    {
        if (!a.f) {
            IDWriteFontCollection *c = a.c; collection *s = collection::sys(); UINT32 i; WINBOOL e = FALSE; IDWriteFontFamily *fm = NULL; IDWriteFont *f = NULL; IDWriteFontFace *ff = NULL;
            if (c) c->FindFamilyName(a.fam, &i, &e);
            if (!e && s) { c = s; c->FindFamilyName(L"Segoe UI", &i, &e); if (!e) { i = 0; e = s->n > 0; } }      /* no such family */
            if (e && SUCCEEDED(c->GetFontFamily(i, &fm)) && SUCCEEDED(fm->GetFirstMatchingFont((DWRITE_FONT_WEIGHT)a.w, (DWRITE_FONT_STRETCH)a.st, (DWRITE_FONT_STYLE)a.sy, &f)) && SUCCEEDED(f->CreateFontFace(&ff))) a.f = face::of(ff);
            if (ff) ff->Release();
            if (f) f->Release();
            if (fm) fm->Release();
            if (s) s->Release();
            if (a.f) { face *k = keep(a.f); a.f = k; if (k) k->AddRef(); }
        }
        return a.f;
    }
    struct one_char : com<IDWriteTextAnalysisSource> {        /* a character for the fallback of a program */
        const WCHAR *t; UINT32 n; const WCHAR *loc;
        bool is(REFIID r) override { return r == __uuidof(IDWriteTextAnalysisSource); }
        HRESULT M(GetTextAtPosition)(UINT32 p, const WCHAR **o, UINT32 *k) override { *o = p < n ? t + p : NULL; *k = p < n ? n - p : 0; return S_OK; }
        HRESULT M(GetTextBeforePosition)(UINT32 p, const WCHAR **o, UINT32 *k) override { *o = p && p <= n ? t : NULL; *k = p && p <= n ? p : 0; return S_OK; }
        DWRITE_READING_DIRECTION M(GetParagraphReadingDirection)() override { return DWRITE_READING_DIRECTION_LEFT_TO_RIGHT; }
        HRESULT M(GetLocaleName)(UINT32, UINT32 *k, const WCHAR **o) override { *k = n; *o = loc; return S_OK; }
        HRESULT M(GetNumberSubstitution)(UINT32, UINT32 *k, IDWriteNumberSubstitution **o) override { *k = n; *o = NULL; return S_OK; }
    };
    face *other_face(attr &a, uint32_t c, face *last, const WCHAR *at, UINT32 len)      /* a font that has c, NULL if none has */
    {
        if (last && last->f.glyph(c)) return last;
        IDWriteFont *f = NULL; face *r = NULL;
        if (d.fb) { one_char *s = NEW one_char; UINT32 k; FLOAT sc; if (s) { s->t = at; s->n = len; s->loc = a.loc; if (FAILED(d.fb->MapCharacters(s, 0, len, a.c, a.fam, (DWRITE_FONT_WEIGHT)a.w, (DWRITE_FONT_STYLE)a.sy, (DWRITE_FONT_STRETCH)a.st, &k, &f, &sc))) f = NULL; s->Release(); } }
        if (f) { IDWriteFontFace *ff; if (SUCCEEDED(f->CreateFontFace(&ff))) { r = face::of(ff); ff->Release(); } f->Release(); if (r) return keep(r); }
        collection *s = collection::sys();
        for (UINT32 i = 0; s && i < s->n && !r; i++) { const desc *q = collection::best(s->v + i, a.w, a.st, a.sy); sfnt z; if (q && z.open(q->b->p, q->b->n, q->face) && z.glyph(c)) make_face(*q, &r); }
        if (s) s->Release();
        return keep(r);
    }

    /* ---- the text into runs and clusters ---- */
    float whole(float v) const { return gdi && ppd > 0 ? floorf(v * ppd + 0.5f) / ppd : v; }
    void measure(run &r)
    {
        r.asc = r.base = r.h = 0;
        if (r.obj) { DWRITE_INLINE_OBJECT_METRICS m; memset(&m, 0, sizeof m); if (SUCCEEDED(r.a->obj->GetMetrics(&m))) { r.h = m.height; r.base = r.asc = m.baseline; } return; }
        if (!r.f) { r.asc = r.base = r.a->size * 0.9f; r.h = r.a->size * 1.15f; return; }      /* no fonts at all */
        DWRITE_FONT_METRICS1 m; face::metrics(r.f->f, &m); const float k = r.a->size / (float)r.f->f.upem; r.asc = whole((float)m.ascent * k); r.base = r.asc + whole((float)m.lineGap * k); r.h = r.base + whole((float)m.descent * k);
    }
    bool shape_run(int ri, const uint8_t *brk)                  /* brk: for each UTF-16 unit, may a line end before it */
    {
        run r = rn[ri]; r.c0 = cl.n; r.g0 = gi.n;
        auto after = [&](UINT32 p) { return p >= n || brk[p] != BRK_NO; };
        if (r.obj) {
            DWRITE_INLINE_OBJECT_METRICS m; memset(&m, 0, sizeof m); r.a->obj->GetMetrics(&m); DWRITE_BREAK_CONDITION b = DWRITE_BREAK_CONDITION_NEUTRAL, e = b; r.a->obj->GetBreakConditions(&b, &e);
            if (b != DWRITE_BREAK_CONDITION_NEUTRAL && cl.n) cl[cl.n - 1].wrap = b != DWRITE_BREAK_CONDITION_MAY_NOT_BREAK;
            for (UINT32 i = 0; i < r.n; i += 65535) cl.add({ r.at + i, (UINT16)(r.n - i > 65535 ? 65535 : r.n - i), i ? 0 : m.width, ri, gi.n, 0, e == DWRITE_BREAK_CONDITION_NEUTRAL ? after(r.at + r.n) : e != DWRITE_BREAK_CONDITION_MAY_NOT_BREAK, false, false, false, false });
        } else if (is_nl(t[r.at])) cl.add({ r.at, (UINT16)r.n, 0, ri, gi.n, 0, true, true, true, false, false });
        else if (t[r.at] == 9) cl.add({ r.at, 1, 0, ri, gi.n, 0, after(r.at + 1), true, false, true, false });
        else {
            vec<glyph1> g; bool full = r.a->kern;
            if (r.a->ty) for (UINT32 i = 0; i < r.a->ty->GetFontFeatureCount(); i++) { DWRITE_FONT_FEATURE q; if (SUCCEEDED(r.a->ty->GetFontFeature(i, &q)) && (q.nameTag == DWRITE_FONT_FEATURE_TAG_STANDARD_LIGATURES || q.nameTag == DWRITE_FONT_FEATURE_TAG_KERNING) && !q.parameter) full = false; }
            if (r.f) { if (!shape_text(r.f, t + r.at, r.n, r.level & 1, full, g)) return false; } else for (UINT32 i = 0; i < r.n; i++) g.add({ 0, false, (int)i, 0, 0, 0 });
            const float k = r.f ? r.a->size / (float)r.f->f.upem : 0; const attr &a = *r.a;
            for (int i = 0; i < g.n; ) {
                int e = i + 1; while (e < g.n && g[e].from == g[i].from) e++;
                const UINT32 p = r.at + (UINT32)g[i].from, q = e < g.n ? r.at + (UINT32)g[e].from : r.at + r.n; float w = 0; const int g0 = gi.n;
                for (int j = i; j < e; j++) { const float ad = whole(g[j].adv * k); gi.add(g[j].g); ga.add(ad); DWRITE_GLYPH_OFFSET o; o.advanceOffset = g[j].x * k; o.ascenderOffset = g[j].y * k; go.add(o); w += ad; }
                if ((a.lead != 0 || a.trail != 0 || a.least > 0) && !ga.oom && !go.oom) { const float more = a.least > w ? (a.least - w) / 2 : 0; ga[g0] += a.lead + more; for (int j = g0; j < gi.n; j++) if (j == g0 || ga[j] == 0) go[j].advanceOffset += j == g0 ? a.lead + more : 0; ga[gi.n - 1] += a.trail + more; w += a.lead + a.trail + 2 * more; }
                cl.add({ p, (UINT16)(q - p), w, ri, g0, gi.n - g0, after(q), is_ws(t[p]), false, false, t[p] == 0xAD }); i = e;
            }
        }
        r.cn = cl.n - r.c0; r.gn = gi.n - r.g0; rn[ri] = r;
        return !(cl.oom || gi.oom || ga.oom || go.oom);
    }
    bool analyse()
    {
        chars c(t, n); const int k = c.cp.n; const bool rtl = d.rd == DWRITE_READING_DIRECTION_RIGHT_TO_LEFT;
        uint8_t *m = (uint8_t *)calloc((size_t)k * 3 + n + 8, 1); if (!m || c.bad()) { free(m); return false; }
        uint8_t *lv = m, *sc = m + k + 1, *cb = sc + k + 1, *ub = cb + k + 1; bool ok = levels_of(c, rtl, lv) && (!k || line_breaks(c.cp.p, k, cb));
        if (ok) {
            scripts_of(c, sc);
            for (int i = 0; i < k; i++) { ub[c.at[i]] = i ? cb[i] : (uint8_t)BRK_NO; }
            face *cur = NULL; int si = 0;
            for (int i = 0; i < k && ok; i++) {
                const UINT32 p = (UINT32)c.at[i]; const uint32_t ch = c.cp[i]; const int was = si; while (si + 1 < sp.n && sp[si + 1].at <= p) si++;
                attr *a = sp[si].a; run *r = rn.n ? &rn[rn.n - 1] : NULL; const bool obj = a->obj != NULL, cut = !r || was != si; face *f = NULL;
                if (!obj) {
                    f = base_face(*a); const bool stay = !cut && (is_ws(ch) || no_visual(ch) || uc_combining(ch)) && cur && (is_nl(ch) || no_visual(ch) || cur->f.glyph(ch));
                    if (stay) f = cur; else if (f && !f->f.glyph(ch) && !no_visual(ch) && !is_ws(ch)) { face *o = other_face(*a, ch, cut ? NULL : cur, t + p, (UINT32)(c.at[i + 1] - c.at[i])); if (o) f = o; }
                }
                cur = f;
                const bool alone = !obj && (is_nl(ch) || ch == 9), after_alone = r && !r->obj && (is_nl(t[r->at]) || t[r->at] == 9), crlf = !cut && ch == 0xA && r && !r->obj && r->n == 1 && t[r->at] == 0xD;
                if (crlf || (!cut && obj == r->obj && !alone && !after_alone && (obj || (f == r->f && r->level == lv[i] && r->script == sc[i])))) r->n += (UINT32)(c.at[i + 1] - c.at[i]);
                else { run q; memset((void *)&q, 0, sizeof q); q.at = p; q.n = (UINT32)(c.at[i + 1] - c.at[i]); q.a = a; q.f = f; q.level = lv[i]; q.script = sc[i]; q.obj = obj; ok = rn.add(q); }
            }
            for (int i = 0; i < rn.n && ok; i++) { measure(rn[i]); ok = shape_run(i, ub); }
        }
        free(m);
        return ok;
    }

    /* ---- clusters into lines ---- */
    float next_tab(float x) const { const float q = d.tab > 0 ? d.tab : 1, k = floorf(x / q + 1e-4f) + 1; return k * q - x; }
    bool add_line(int a, int b)
    {
        line l; memset((void *)&l, 0, sizeof l); l.c0 = a; l.c1 = l.shown = b; l.at = a < cl.n ? cl[a].at : n; float base = 0, under = 0;
        for (int i = a; i < b; i++) l.n += cl[i].n;
        int e = b; while (e > a && cl[e - 1].nl) l.nl += cl[--e].n;
        l.ws = l.nl; int s = e; while (s > a && cl[s - 1].ws) l.ws += cl[--s].n;
        for (int i = a, ri = -1; i < b; i++) { if (i < s) l.w += cl[i].w; l.wws += cl[i].w; if (cl[i].run != ri) { ri = cl[i].run; const run &r = rn[ri]; if (r.base > base) base = r.base; if (r.h - r.base > under) under = r.h - r.base; } }
        if (a == b) { attr &q = *sp[find(n ? n - 1 : 0)].a; run r; memset((void *)&r, 0, sizeof r); r.a = &q; r.f = base_face(q); measure(r); base = r.base; under = r.h - r.base; }
        l.h = base + under; l.base = base;
        if (d.sp.method == DWRITE_LINE_SPACING_METHOD_UNIFORM) { l.h = d.sp.height; l.base = d.sp.baseline; } else if (d.sp.method == DWRITE_LINE_SPACING_METHOD_PROPORTIONAL) { l.h *= d.sp.height; l.base *= d.sp.baseline; }
        l.y = ln.n ? ln[ln.n - 1].y + ln[ln.n - 1].h : 0;
        return ln.add(l);
    }
    bool fill_lines()
    {
        const bool wrap = d.ww != DWRITE_WORD_WRAPPING_NO_WRAP, cut = d.ww != DWRITE_WORD_WRAPPING_WHOLE_WORD, chr = d.ww == DWRITE_WORD_WRAPPING_CHARACTER; int a = 0, best = -1; float x = 0;
        for (int i = 0; i < cl.n; i++) {
            cluster &c = cl[i];
            if (c.tab) c.w = next_tab(x);
            if (wrap && !c.ws && i > a && x + c.w > mw + 1e-3f) {
                const int e = chr ? i : best > a ? best : cut ? i : -1;
                if (e > 0) { if (!add_line(a, e)) return false; a = e; best = -1; x = 0; i = e - 1; continue; }
            }
            x += c.w;
            if (c.nl) { if (!add_line(a, i + 1)) return false; a = i + 1; best = -1; x = 0; } else if (c.wrap) best = i + 1;
        }
        return a < cl.n || !cl.n || cl[cl.n - 1].nl ? add_line(a, cl.n) : true;
    }
    void trim(line &l)
    {
        if (d.tr.granularity == DWRITE_TRIMMING_GRANULARITY_NONE || l.w <= mw + 1e-3f) return;
        DWRITE_INLINE_OBJECT_METRICS m; memset(&m, 0, sizeof m); if (d.sign) d.sign->GetMetrics(&m);
        float x = 0; int e = l.c0, word = l.c0; float wx = 0;
        while (e < l.c1 && x + cl[e].w + m.width <= mw + 1e-3f) { x += cl[e].w; e++; if (cl[e - 1].wrap) { word = e; wx = x; } }
        if (d.tr.granularity == DWRITE_TRIMMING_GRANULARITY_WORD && word > l.c0) { e = word; x = wx; while (e > l.c0 && cl[e - 1].ws) x -= cl[--e].w; }
        if (e >= l.c1) return;
        l.shown = e; l.trimmed = true; l.w = l.wws = x + (d.sign ? m.width : 0); signw = m.width;
    }
    bool order(line &l, bool last)                              /* the pieces of a line from left to right, and where the line begins */
    {
        const bool rtl = d.rd == DWRITE_READING_DIRECTION_RIGHT_TO_LEFT; const float room = mw < 1e15f ? mw : l.w; float left = 0;
        if (d.ta == DWRITE_TEXT_ALIGNMENT_JUSTIFIED && !l.trimmed && !last && !l.nl) { int k = 0; for (int i = l.c0; i < l.c1; i++) if (cl[i].ws && l.at + l.n - l.ws > cl[i].at) k++; if (k && room > l.w) { l.just = (room - l.w) / (float)k; l.wws += room - l.w; l.w = room; } }
        const int al = d.ta == DWRITE_TEXT_ALIGNMENT_CENTER ? 1 : (d.ta == DWRITE_TEXT_ALIGNMENT_TRAILING) != rtl ? 2 : 0;
        left = al == 1 ? (room - l.w) / 2 : al == 2 ? room - l.w : 0; l.x = left;
        const UINT32 ws_at = l.trimmed ? ~0u : l.at + l.n - l.ws; l.v0 = it.n; vec<UINT8> lv; vec<int> od;
        for (int i = l.c0; i < l.shown; i++) {
            const cluster &c = cl[i]; if (c.nl) break;
            const UINT8 v = c.at >= ws_at ? (UINT8)rtl : rn[c.run].level; const float w = c.w + (l.just > 0 && c.ws && c.at < ws_at ? l.just : 0);
            if (it.n > l.v0 && it[it.n - 1].run == c.run && it[it.n - 1].level == v && !rn[c.run].obj && !c.tab) { it[it.n - 1].b = i + 1; it[it.n - 1].w += w; } else it.add({ c.run, i, i + 1, v, 0, w });
            if (v > depth) depth = v;
        }
        if (l.trimmed && d.sign) it.add({ -1, l.shown, l.shown, (UINT8)rtl, 0, signw });
        l.vn = it.n - l.v0; if (it.oom) return false;
        if (!l.vn) return true;
        item *tmp = (item *)malloc(sizeof(item) * (size_t)l.vn); if (!tmp || !lv.room(l.vn) || !od.room(l.vn)) { free(tmp); return false; }
        for (int i = 0; i < l.vn; i++) { tmp[i] = it[l.v0 + i]; lv[i] = tmp[i].level; }
        bidi_reorder(lv.p, l.vn, od.p);
        float x = rtl ? left - (l.wws - l.w) : left;                /* the blanks at the end hang out: on the left in right-to-left text */
        for (int i = 0; i < l.vn; i++) { it[l.v0 + i] = tmp[od[i]]; it[l.v0 + i].x = x; x += it[l.v0 + i].w; }
        free(tmp);
        return true;
    }
    HRESULT need()
    {
        if (ready) return state;
        clear(); depth = 0; ready = true; state = E_OUTOFMEMORY;
        if (!analyse() || !fill_lines()) return state;
        float h = 0; for (int i = 0; i < ln.n; i++) { trim(ln[i]); if (!order(ln[i], i + 1 == ln.n)) return state; h += ln[i].h; }
        const float top = d.pa == DWRITE_PARAGRAPH_ALIGNMENT_FAR ? mh - h : d.pa == DWRITE_PARAGRAPH_ALIGNMENT_CENTER ? (mh - h) / 2 : 0;
        for (int i = 0; i < ln.n; i++) ln[i].y += top;
        return state = S_OK;
    }
    float cw(const line &l, int c) const { return cl[c].w + (l.just > 0 && cl[c].ws && cl[c].at < l.at + l.n - l.ws ? l.just : 0); }

    /* ---- answers ---- */
    HRESULT M(GetLineMetrics)(DWRITE_LINE_METRICS *o, UINT32 max, UINT32 *k) override
    {
        const HRESULT h = need(); if (FAILED(h)) return h;
        *k = (UINT32)ln.n; if (max < (UINT32)ln.n) return E_NOT_SUFFICIENT_BUFFER;
        for (int i = 0; i < ln.n; i++) { const line &l = ln[i]; o[i].length = l.n; o[i].trailingWhitespaceLength = l.ws; o[i].newlineLength = l.nl; o[i].height = l.h; o[i].baseline = l.base; o[i].isTrimmed = l.trimmed; }
        return S_OK;
    }
    HRESULT M(GetLineMetrics)(DWRITE_LINE_METRICS1 *o, UINT32 max, UINT32 *k) override
    {
        const HRESULT h = need(); if (FAILED(h)) return h;
        *k = (UINT32)ln.n; if (max < (UINT32)ln.n) return E_NOT_SUFFICIENT_BUFFER;
        for (int i = 0; i < ln.n; i++) { DWRITE_LINE_METRICS q[1]; const line &l = ln[i]; q->length = l.n; q->trailingWhitespaceLength = l.ws; q->newlineLength = l.nl; q->height = l.h; q->baseline = l.base; q->isTrimmed = l.trimmed; memcpy(&o[i], q, sizeof *q); o[i].leadingBefore = o[i].leadingAfter = 0; }
        return S_OK;
    }
    HRESULT M(GetMetrics)(DWRITE_TEXT_METRICS *o) override
    {
        const HRESULT h = need(); if (FAILED(h)) return h;
        memset(o, 0, sizeof *o); float l = 1e30f, r = -1e30f; o->top = ln[0].y; o->layoutWidth = mw; o->layoutHeight = mh; o->lineCount = (UINT32)ln.n; o->maxBidiReorderingDepth = (UINT32)(depth ? depth : 0) + 1;
        for (int i = 0; i < ln.n; i++) { if (ln[i].x < l) l = ln[i].x; if (ln[i].x + ln[i].w > r) r = ln[i].x + ln[i].w; if (ln[i].wws > o->widthIncludingTrailingWhitespace) o->widthIncludingTrailingWhitespace = ln[i].wws; o->height += ln[i].h; }
        o->left = l; o->width = r - l; if (o->widthIncludingTrailingWhitespace < o->width) o->widthIncludingTrailingWhitespace = o->width;
        return S_OK;
    }
    HRESULT M(GetMetrics)(DWRITE_TEXT_METRICS1 *o) override { DWRITE_TEXT_METRICS m; const HRESULT h = GetMetrics(&m); if (FAILED(h)) return h; memcpy(o, &m, sizeof m); o->heightIncludingTrailingWhitespace = m.height; return S_OK; }
    HRESULT M(GetOverhangMetrics)(DWRITE_OVERHANG_METRICS *o) override
    {
        const HRESULT h = need(); if (FAILED(h)) return h;
        float l = 1e30f, tp = 1e30f, r = -1e30f, b = -1e30f;
        for (int i = 0; i < ln.n; i++) for (int v = ln[i].v0; v < ln[i].v0 + ln[i].vn; v++) {
            const item &q = it[v]; const float by = ln[i].y + ln[i].base; if (q.run < 0) continue;
            const run &u = rn[q.run]; float x = q.level & 1 ? q.x + q.w : q.x;
            if (u.obj) { const float y0 = by - u.base; if (q.x < l) l = q.x; if (q.x + q.w > r) r = q.x + q.w; if (y0 < tp) tp = y0; if (y0 + u.h > b) b = y0 + u.h; continue; }
            if (!u.f) continue;
            const float k = u.a->size / (float)u.f->f.upem;
            for (int c = q.a; c < q.b; c++) { float gx = x; for (int g = cl[c].g0; g < cl[c].g0 + cl[c].gn; g++) { int z[4]; if (q.level & 1) gx -= ga[g]; const float ox = gx + (q.level & 1 ? -1 : 1) * go[g].advanceOffset, oy = by - go[g].ascenderOffset; if (u.f->f.box(gi[g], z)) { const float x0 = ox + (float)z[0] * k, x1 = ox + (float)z[2] * k, y0 = oy - (float)z[3] * k, y1 = oy - (float)z[1] * k; if (x0 < l) l = x0; if (x1 > r) r = x1; if (y0 < tp) tp = y0; if (y1 > b) b = y1; } if (!(q.level & 1)) gx += ga[g]; } x += (q.level & 1 ? -1 : 1) * cw(ln[i], c); }
        }
        if (l > r) { l = r = 0; tp = b = 0; }
        o->left = -l; o->top = -tp; o->right = r - mw; o->bottom = b - mh;
        return S_OK;
    }
    HRESULT M(GetClusterMetrics)(DWRITE_CLUSTER_METRICS *o, UINT32 max, UINT32 *k) override
    {
        const HRESULT h = need(); if (FAILED(h)) return h;
        *k = (UINT32)cl.n; if (max < (UINT32)cl.n) return E_NOT_SUFFICIENT_BUFFER;
        for (int i = 0; i < cl.n; i++) { memset(o + i, 0, sizeof *o); o[i].width = cl[i].w; o[i].length = cl[i].n; o[i].canWrapLineAfter = cl[i].wrap; o[i].isWhitespace = cl[i].ws; o[i].isNewline = cl[i].nl; o[i].isSoftHyphen = cl[i].shy; o[i].isRightToLeft = rn[cl[i].run].level & 1; }
        return S_OK;
    }
    HRESULT M(DetermineMinWidth)(FLOAT *o) override { if (!o) return E_INVALIDARG; const HRESULT h = need(); float b = 0, x = 0, ws = 0; for (int i = 0; i < cl.n; i++) { if (cl[i].ws) ws += cl[i].w; else { x += ws + cl[i].w; ws = 0; } if (x > b) b = x; if (cl[i].wrap || cl[i].nl) x = ws = 0; } *o = b; return h; }
    void hit(const line &l, UINT32 at, UINT32 k, float x, float w, UINT32 level, bool text, DWRITE_HIT_TEST_METRICS *m) const { m->textPosition = at; m->length = k; m->left = x; m->top = l.y; m->width = w; m->height = l.h; m->bidiLevel = level; m->isText = text; m->isTrimmed = l.trimmed && at >= (l.shown < cl.n ? cl[l.shown].at : n); }
    HRESULT M(HitTestPoint)(FLOAT px, FLOAT py, WINBOOL *trail, WINBOOL *in, DWRITE_HIT_TEST_METRICS *m) override
    {
        const HRESULT h = need(); if (FAILED(h)) return h;
        int i = 0; while (i + 1 < ln.n && py >= ln[i + 1].y) i++;
        const line &l = ln[i]; bool ok = py >= ln[0].y && py < ln[ln.n - 1].y + ln[ln.n - 1].h; *trail = *in = FALSE; int bc = -1; float bx = 0, best = 1e30f; UINT8 bl = 0;
        for (int v = l.v0; v < l.v0 + l.vn; v++) {
            const item &q = it[v]; if (q.run < 0) continue;
            float x = q.level & 1 ? q.x + q.w : q.x;
            for (int c = q.a; c < q.b; c++) { const float w = cw(l, c); if (q.level & 1) x -= w; const float ds = px < x ? x - px : px >= x + w ? px - x - w + 1e-3f : 0; if (ds < best) { best = ds; bc = c; bx = x; bl = q.level; } if (!(q.level & 1)) x += w; }
        }
        if (bc < 0) { const bool nl = l.nl > 0; hit(l, l.at, nl ? l.nl : 0, l.x, 0, d.rd == DWRITE_READING_DIRECTION_RIGHT_TO_LEFT, true, m); return S_OK; }
        const float w = cw(l, bc); hit(l, cl[bc].at, cl[bc].n, bx, w, bl, !rn[cl[bc].run].obj, m); *in = ok && best == 0; *trail = (px >= bx + w / 2) != (bl & 1);
        return S_OK;
    }
    HRESULT M(HitTestTextPosition)(UINT32 pos, WINBOOL trail, FLOAT *x, FLOAT *y, DWRITE_HIT_TEST_METRICS *m) override
    {
        const HRESULT h = need(); if (FAILED(h)) return h;
        const bool rtl = d.rd == DWRITE_READING_DIRECTION_RIGHT_TO_LEFT; int i = 0; while (i + 1 < ln.n && pos >= ln[i + 1].at) i++;
        const line &l = ln[i]; *y = l.y;
        for (int v = l.v0; v < l.v0 + l.vn; v++) {
            const item &q = it[v]; if (q.run < 0) continue;
            float e = q.level & 1 ? q.x + q.w : q.x;
            for (int c = q.a; c < q.b; c++) { const float w = cw(l, c); if (q.level & 1) e -= w; if (pos >= cl[c].at && pos < cl[c].at + cl[c].n) { hit(l, cl[c].at, cl[c].n, e, w, q.level, !rn[q.run].obj, m); *x = ((trail != 0) != (q.level & 1)) ? e + w : e; return S_OK; } if (!(q.level & 1)) e += w; }
        }
        /* the end of the line: its newline, the end of the text, or what was trimmed away */
        const float e = l.trimmed ? l.x + l.w : rtl ? l.x - (l.wws - l.w) : l.x + l.wws; int c = l.shown; while (c < l.c1 && pos >= cl[c].at + cl[c].n) c++;
        if (c < l.c1) hit(l, cl[c].at, cl[c].n, e, 0, rtl, true, m); else hit(l, n, 0, e, 0, rtl, true, m);
        *x = e;
        return S_OK;
    }
    HRESULT M(HitTestTextRange)(UINT32 pos, UINT32 len, FLOAT ox, FLOAT oy, DWRITE_HIT_TEST_METRICS *o, UINT32 max, UINT32 *k) override
    {
        const HRESULT h = need(); if (FAILED(h)) return h;
        if (!k) return E_INVALIDARG;
        const UINT32 end = len > ~0u - pos ? ~0u : pos + len; UINT32 z = 0; *k = 0;
        auto put = [&](const line &l, UINT32 at, UINT32 cnt, float x, float w, UINT32 lv, bool text) { if (z < max && o) { hit(l, at, cnt, x + ox, w, lv, text, o + z); o[z].top += oy; } z++; };
        for (int i = 0; i < ln.n; i++) {
            const line &l = ln[i]; const UINT32 before = z; if (l.at >= end && !(end == pos && l.at == pos)) break;
            if (l.at + l.n <= pos && i + 1 < ln.n) continue;
            for (int v = l.v0; v < l.v0 + l.vn; v++) {
                const item &q = it[v]; if (q.run < 0) continue;
                float x = q.level & 1 ? q.x + q.w : q.x, x0 = 0, x1 = 0; UINT32 a = 0, cnt = 0; bool any = false;
                for (int c = q.a; c < q.b; c++) { const float w = cw(l, c); if (q.level & 1) x -= w; if (cl[c].at < end && cl[c].at + cl[c].n > pos) { if (!any) { any = true; a = cl[c].at; x0 = x; x1 = x + w; } if (x < x0) x0 = x; if (x + w > x1) x1 = x + w; cnt += cl[c].n; } if (!(q.level & 1)) x += w; }
                if (any) put(l, a, cnt, x0, x1 - x0, q.level, !rn[q.run].obj);
            }
            if (z == before) { FLOAT x, y; DWRITE_HIT_TEST_METRICS m; HitTestTextPosition(pos > l.at ? pos : l.at, FALSE, &x, &y, &m); put(l, m.textPosition, m.length, x, 0, m.bidiLevel, true); }      /* an empty line, or the caret at the end */
        }
        *k = z;
        return z > max ? E_NOT_SUFFICIENT_BUFFER : S_OK;
    }
    HRESULT M(InvalidateLayout)() override { clear(); return S_OK; }

    /* ---- drawing ---- */
    HRESULT M(Draw)(void *ctx, IDWriteTextRenderer *r, FLOAT ox, FLOAT oy) override
    {
        if (!r) return E_INVALIDARG;
        HRESULT h = need(); if (FAILED(h)) return h;
        WINBOOL off = FALSE; DWRITE_MATRIX m = { 1, 0, 0, 1, 0, 0 }; FLOAT q = 1; r->IsPixelSnappingDisabled(ctx, &off);
        if (!off) { if (FAILED(r->GetCurrentTransform(ctx, &m)) || FAILED(r->GetPixelsPerDip(ctx, &q)) || m.m12 != 0 || m.m21 != 0 || !(m.m22 > 0) || !(q > 0)) off = TRUE; }
        AddRef(); int most = 1; UINT32 longest = 1; for (int i = 0; i < rn.n; i++) { if (rn[i].gn > most) most = rn[i].gn; if (rn[i].n > longest) longest = rn[i].n; }
        FLOAT *adv = (FLOAT *)malloc(sizeof(FLOAT) * (size_t)most); UINT16 *map = (UINT16 *)malloc(2 * (size_t)longest); if (!adv || !map) h = E_OUTOFMEMORY;
        for (int i = 0; i < ln.n && SUCCEEDED(h); i++) {
            const line &l = ln[i]; float y = oy + l.y + l.base; if (!off) y = (floorf((y * m.m22 + m.dy) * q + 0.5f) / q - m.dy) / m.m22;
            for (int v = l.v0; v < l.v0 + l.vn && SUCCEEDED(h); v++) {
                const item &z = it[v]; const bool rtl = z.level & 1; const float x = ox + z.x;
                if (z.run < 0) { DWRITE_INLINE_OBJECT_METRICS im; memset(&im, 0, sizeof im); d.sign->GetMetrics(&im); h = r->DrawInlineObject(ctx, x, y - im.baseline, d.sign, FALSE, rtl, NULL); continue; }
                const run &u = rn[z.run]; attr &a = *u.a;
                if (u.obj) { h = r->DrawInlineObject(ctx, x, y - u.base, a.obj, FALSE, rtl, a.eff); continue; }
                const int g0 = cl[z.a].g0, gn = cl[z.b - 1].g0 + cl[z.b - 1].gn - g0; const DWRITE_READING_DIRECTION rd = rtl ? DWRITE_READING_DIRECTION_RIGHT_TO_LEFT : DWRITE_READING_DIRECTION_LEFT_TO_RIGHT; const DWRITE_MEASURING_MODE mm = gdi ? DWRITE_MEASURING_MODE_GDI_CLASSIC : DWRITE_MEASURING_MODE_NATURAL;
                if (gn > 0 && u.f) {
                    memcpy(adv, ga.p + g0, sizeof(FLOAT) * (size_t)gn);
                    const UINT32 at = cl[z.a].at; UINT32 cnt = 0;
                    for (int c = z.a; c < z.b; c++) { if (cl[c].gn) adv[cl[c].g0 + cl[c].gn - 1 - g0] += cw(l, c) - cl[c].w; for (UINT32 k = 0; k < cl[c].n; k++) map[cnt++] = (UINT16)(cl[c].g0 - g0); }
                    DWRITE_GLYPH_RUN w; memset(&w, 0, sizeof w); w.fontFace = u.f; w.fontEmSize = a.size; w.glyphCount = (UINT32)gn; w.glyphIndices = gi.p + g0; w.glyphAdvances = adv; w.glyphOffsets = go.p + g0; w.bidiLevel = z.level;
                    const DWRITE_GLYPH_RUN_DESCRIPTION ds = { a.loc, t + at, cnt, map, at }; h = r->DrawGlyphRun(ctx, rtl ? x + z.w : x, y, mm, &w, &ds, a.eff);
                }
                if ((a.ul || a.so) && u.f && SUCCEEDED(h)) {
                    DWRITE_FONT_METRICS1 fm; face::metrics(u.f->f, &fm); const float k = a.size / (float)u.f->f.upem;
                    if (a.ul) { const DWRITE_UNDERLINE s = { z.w, (float)fm.underlineThickness * k, -(float)fm.underlinePosition * k, u.h, rd, DWRITE_FLOW_DIRECTION_TOP_TO_BOTTOM, a.loc, mm }; h = r->DrawUnderline(ctx, x, y, &s, a.eff); }
                    if (a.so && SUCCEEDED(h)) { const DWRITE_STRIKETHROUGH s = { z.w, (float)fm.strikethroughThickness * k, -(float)fm.strikethroughPosition * k, rd, DWRITE_FLOW_DIRECTION_TOP_TO_BOTTOM, a.loc, mm }; h = r->DrawStrikethrough(ctx, x, y, &s, a.eff); }
                }
            }
        }
        free(adv); free(map); Release();
        return h;
    }
};
static HRESULT make_layout(const WCHAR *s, UINT32 n, IDWriteTextFormat *f, float w, float h, bool gdi, float ppd, IDWriteTextLayout **o)
{
    if (!o) return E_INVALIDARG;
    *o = NULL; if (!f || (!s && n) || !(w >= 0) || !(h >= 0) || n > 0x3FFFFFF0) return E_INVALIDARG;
    layout *l = NEW layout; if (!l) return E_OUTOFMEMORY;
    l->gdi = gdi; l->ppd = ppd; const HRESULT r = l->init(s, n, f, w, h); if (FAILED(r)) l->Release(); else *o = l;
    return r;
}

/* the three dots of a trimmed line */
struct ellipsis : com<IDWriteInlineObject> {
    IDWriteTextLayout *l;
    ~ellipsis() { if (l) l->Release(); }
    bool is(REFIID r) override { return r == __uuidof(IDWriteInlineObject); }
    HRESULT M(Draw)(void *ctx, IDWriteTextRenderer *r, FLOAT x, FLOAT y, WINBOOL, WINBOOL, IUnknown *) override { return l->Draw(ctx, r, x, y); }
    HRESULT M(GetMetrics)(DWRITE_INLINE_OBJECT_METRICS *m) override { DWRITE_TEXT_METRICS t; DWRITE_LINE_METRICS q[2]; UINT32 k; HRESULT h = l->GetMetrics(&t); if (SUCCEEDED(h)) h = l->GetLineMetrics(q, 2, &k); if (FAILED(h)) return h; m->width = t.widthIncludingTrailingWhitespace; m->height = t.height; m->baseline = q[0].baseline; m->supportsSideways = FALSE; return S_OK; }
    HRESULT M(GetOverhangMetrics)(DWRITE_OVERHANG_METRICS *o) override { memset(o, 0, sizeof *o); return S_OK; }
    HRESULT M(GetBreakConditions)(DWRITE_BREAK_CONDITION *a, DWRITE_BREAK_CONDITION *b) override { *a = *b = DWRITE_BREAK_CONDITION_NEUTRAL; return S_OK; }
};
static HRESULT make_ellipsis(IDWriteTextFormat *f, IDWriteInlineObject **o)
{
    *o = NULL; if (!f) return E_INVALIDARG;
    ellipsis *e = NEW ellipsis; if (!e) return E_OUTOFMEMORY;
    const HRESULT h = make_layout(L"\x2026", 1, f, 0, 0, false, 1, &e->l); if (FAILED(h)) { e->Release(); return h; }
    e->l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING); e->l->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR); e->l->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); static const DWRITE_TRIMMING none = { DWRITE_TRIMMING_GRANULARITY_NONE, 0, 0 }; e->l->SetTrimming(&none, NULL); *o = e;
    return S_OK;
}
