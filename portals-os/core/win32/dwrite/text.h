/*
 * text.h - DirectWrite's text analysis: scripts, levels, line breaks (linebreak.h) and glyphs (shaping.h), as functions for
 * the layout and as IDWriteTextAnalyzer1 for programs that lay out text themselves. Included by dwrite.cpp.
 */
#pragma once

struct chars {                                               /* UTF-16 as code points */
    vec<uint32_t> cp; vec<int> at;                           /* at: where each begins; one more at the end */
    chars(const WCHAR *t, UINT32 n) { cp.room((int)n + 1); at.room((int)n + 1); for (UINT32 i = 0; i < n; ) { at.add((int)i); uint32_t c = t[i++]; if ((c & 0xFC00) == 0xD800 && i < n && (t[i] & 0xFC00) == 0xDC00) c = 0x10000 + ((c & 0x3FF) << 10) + (t[i++] & 0x3FF); cp.add(c); } at.add((int)n); }
    bool bad() const { return cp.oom || at.oom; }
};
static bool is_nl(uint32_t c) { return (c >= 0xA && c <= 0xD) || c == 0x85 || c == 0x2028 || c == 0x2029; }
static bool is_ws(uint32_t c) { return c == ' ' || c == 9 || is_nl(c) || c == 0x1680 || (c >= 0x2000 && c <= 0x200A && c != 0x2007) || c == 0x205F || c == 0x3000; }
static bool no_visual(uint32_t c) { return c < 0x20 || (c >= 0x7F && c < 0xA0) || c == 0xAD || (c >= 0x200B && c <= 0x200F) || (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0xFEFF; }

/* the script of each character; digits, punctuation and marks belong to the text before them (at the beginning: after them) */
static void scripts_of(const chars &t, uint8_t *o)
{
    int last = SC_COMMON, first = -1;
    for (int i = 0; i < t.cp.n; i++) { const int s = (int)uc_scriptof(t.cp[i]); if (s != SC_COMMON) { last = s; if (first < 0) first = i; } o[i] = (uint8_t)last; }
    for (int i = 0; i < first; i++) o[i] = o[first];
}
/* levels of a text that may have several paragraphs; base 0 or 1 */
static bool levels_of(const chars &t, int base, uint8_t *o)
{
    for (int i = 0; i < t.cp.n; ) { int e = i; while (e < t.cp.n && t.cp[e] != 0xA && t.cp[e] != 0xD && t.cp[e] != 0x2029) e++; if (e < t.cp.n) e += t.cp[e] == 0xD && e + 1 < t.cp.n && t.cp[e + 1] == 0xA ? 2 : 1; if (bidi_levels(t.cp.p + i, NULL, e - i, base, o + i) < 0) return false; i = e; }
    return true;
}

struct glyph1 { UINT16 g; bool mark; int from; float adv, x, y; };      /* from: the first character (UTF-16) of its cluster; advance and offset in design units, along the reading direction and up */
/* glyphs of one script and direction, in the order of the text */
static bool shape_text(const face *f, const WCHAR *t, UINT32 n, bool rtl, bool full, vec<glyph1> &o)
{
    chars c(t, n); const int k = c.cp.n;
    if (c.bad()) return false;
    const float extra = f->d.sim & DWRITE_FONT_SIMULATIONS_BOLD ? (float)(f->f.upem / 50) : 0; const int from = o.n;
    int script = -1; for (int i = 0; i < k && script < 0; i++) script = shape_script(c.cp[i]);
    const ttf_face *tf = f->f.symbol ? NULL : f->shaper();
    if (tf) {
        const int max = 3 * k + 16; shape_glyph *g = (shape_glyph *)malloc(sizeof *g * (size_t)max); if (!g) return false;
        const int m = shape_run(tf, c.cp.p, k, script < 0 ? SHAPE_LATIN : script, (rtl ? SHAPE_RTL : 0) | (full ? SHAPE_ALL : 0), g, max);
        if (m >= 0) {
            int low = 0;
            for (int i = 0; i < m; i++) {
                const shape_glyph &q = g[rtl ? m - 1 - i : i]; const int cl = q.cluster < low ? low : q.cluster < k ? q.cluster : k - 1; low = cl;
                const bool b = q.adv > 0 && q.gid; o.add({ (UINT16)q.gid, q.adv == 0 && o.n > from && o[o.n - 1].from == c.at[cl], c.at[cl], (float)q.adv + (b ? extra : 0), (float)(rtl ? -q.x : q.x), (float)q.y });
            }
            free(g);
            return !o.oom;
        }
        free(g); o.n = from;
    }
    for (int i = 0; i < k; i++) { const unsigned g = f->f.glyph(c.cp[i]); const bool z = no_visual(c.cp[i]); o.add({ (UINT16)(z ? f->f.glyph(' ') : g), false, c.at[i], z ? 0 : (float)f->adv(g), 0, 0 }); }
    return !o.oom;
}
/* for each character the first glyph of its cluster */
static void map_clusters(const glyph1 *g, int m, UINT32 n, UINT16 *map) { int k = 0; for (UINT32 i = 0; i < n; i++) { while (k + 1 < m && (g[k + 1].from <= (int)i)) k++; int a = k; while (a > 0 && g[a - 1].from == g[k].from) a--; map[i] = (UINT16)a; } }
static bool features_full(const DWRITE_TYPOGRAPHIC_FEATURES **v, UINT32 n)       /* false if a program turns ligatures or kerning off */
{
    for (UINT32 i = 0; v && i < n; i++) for (UINT32 k = 0; v[i] && k < v[i]->featureCount; k++) { const DWRITE_FONT_FEATURE &q = v[i]->features[k]; if ((q.nameTag == DWRITE_FONT_FEATURE_TAG_STANDARD_LIGATURES || q.nameTag == DWRITE_FONT_FEATURE_TAG_KERNING) && !q.parameter) return false; }
    return true;
}

struct typography : com<IDWriteTypography> {
    vec<DWRITE_FONT_FEATURE> v;
    bool is(REFIID r) override { return r == __uuidof(IDWriteTypography); }
    HRESULT M(AddFontFeature)(DWRITE_FONT_FEATURE q) override { return v.add(q) ? S_OK : E_OUTOFMEMORY; }
    UINT32 M(GetFontFeatureCount)() override { return (UINT32)v.n; }
    HRESULT M(GetFontFeature)(UINT32 i, DWRITE_FONT_FEATURE *o) override { if (i >= (UINT32)v.n) return E_INVALIDARG; *o = v[(int)i]; return S_OK; }
};

struct analyzer : com<IDWriteTextAnalyzer1> {
    bool is(REFIID r) override { return r == __uuidof(IDWriteTextAnalyzer) || r == __uuidof(IDWriteTextAnalyzer1); }
    static HRESULT gather(IDWriteTextAnalysisSource *s, UINT32 pos, UINT32 n, vec<WCHAR> &o)
    {
        if (!s) return E_INVALIDARG;
        while ((UINT32)o.n < n) { const WCHAR *t = NULL; UINT32 k = 0; const HRESULT h = s->GetTextAtPosition(pos + (UINT32)o.n, &t, &k); if (FAILED(h)) return h; if (!t || !k) return E_INVALIDARG; if (k > n - (UINT32)o.n) k = n - (UINT32)o.n; if (!o.room((int)k)) return E_OUTOFMEMORY; memcpy(o.p + o.n, t, k * 2); o.n += (int)k; }
        return S_OK;
    }
    HRESULT M(AnalyzeScript)(IDWriteTextAnalysisSource *s, UINT32 pos, UINT32 n, IDWriteTextAnalysisSink *k) override
    {
        vec<WCHAR> t; HRESULT h = gather(s, pos, n, t); if (FAILED(h) || !n) return h;
        chars c(t.p, n); uint8_t *sc = (uint8_t *)malloc((size_t)c.cp.n + 1); if (c.bad() || !sc) { free(sc); return E_OUTOFMEMORY; }
        scripts_of(c, sc);
        for (int i = 0; i < c.cp.n && SUCCEEDED(h); ) { int e = i + 1; const bool v = no_visual(c.cp[i]); while (e < c.cp.n && sc[e] == sc[i] && no_visual(c.cp[e]) == v) e++; const DWRITE_SCRIPT_ANALYSIS a = { sc[i], v ? DWRITE_SCRIPT_SHAPES_NO_VISUAL : DWRITE_SCRIPT_SHAPES_DEFAULT }; h = k->SetScriptAnalysis(pos + (UINT32)c.at[i], (UINT32)(c.at[e] - c.at[i]), &a); i = e; }
        free(sc);
        return h;
    }
    HRESULT M(AnalyzeBidi)(IDWriteTextAnalysisSource *s, UINT32 pos, UINT32 n, IDWriteTextAnalysisSink *k) override
    {
        vec<WCHAR> t; HRESULT h = gather(s, pos, n, t); if (FAILED(h) || !n) return h;
        const int base = s->GetParagraphReadingDirection() == DWRITE_READING_DIRECTION_RIGHT_TO_LEFT; chars c(t.p, n); uint8_t *lv = (uint8_t *)malloc((size_t)c.cp.n + 1);
        if (c.bad() || !lv || !levels_of(c, base, lv)) { free(lv); return E_OUTOFMEMORY; }
        for (int i = 0; i < c.cp.n && SUCCEEDED(h); ) { int e = i + 1; while (e < c.cp.n && lv[e] == lv[i]) e++; h = k->SetBidiLevel(pos + (UINT32)c.at[i], (UINT32)(c.at[e] - c.at[i]), (UINT8)base, lv[i]); i = e; }
        free(lv);
        return h;
    }
    HRESULT M(AnalyzeNumberSubstitution)(IDWriteTextAnalysisSource *, UINT32, UINT32, IDWriteTextAnalysisSink *) override { return S_OK; }      /* digits stay as they are */
    HRESULT M(AnalyzeLineBreakpoints)(IDWriteTextAnalysisSource *s, UINT32 pos, UINT32 n, IDWriteTextAnalysisSink *k) override
    {
        vec<WCHAR> t; HRESULT h = gather(s, pos, n, t); if (FAILED(h) || !n) return h;
        chars c(t.p, n); uint8_t *b = (uint8_t *)malloc((size_t)c.cp.n + 1); DWRITE_LINE_BREAKPOINT *o = (DWRITE_LINE_BREAKPOINT *)calloc(n, sizeof *o);
        if (c.bad() || !b || !o || !line_breaks(c.cp.p, c.cp.n, b)) h = E_OUTOFMEMORY;
        else {
            static const UINT8 cond[] = { DWRITE_BREAK_CONDITION_MAY_NOT_BREAK, DWRITE_BREAK_CONDITION_CAN_BREAK, DWRITE_BREAK_CONDITION_MUST_BREAK };
            for (int i = 0; i < c.cp.n; i++) for (int u = c.at[i]; u < c.at[i + 1]; u++) {
                o[u].breakConditionBefore = u > c.at[i] ? cond[0] : i ? cond[b[i]] : (UINT8)DWRITE_BREAK_CONDITION_NEUTRAL;
                o[u].breakConditionAfter = u + 1 < c.at[i + 1] ? cond[0] : i + 1 < c.cp.n ? cond[b[i + 1]] : is_nl(c.cp[i]) ? cond[2] : (UINT8)DWRITE_BREAK_CONDITION_NEUTRAL;
                o[u].isWhitespace = is_ws(c.cp[i]); o[u].isSoftHyphen = c.cp[i] == 0xAD;
            }
            h = k->SetLineBreakpoints(pos, n, o);
        }
        free(b); free(o);
        return h;
    }
    HRESULT M(GetGlyphs)(const WCHAR *t, UINT32 n, IDWriteFontFace *ff, WINBOOL, WINBOOL rtl, const DWRITE_SCRIPT_ANALYSIS *a, const WCHAR *, IDWriteNumberSubstitution *, const DWRITE_TYPOGRAPHIC_FEATURES **fv, const UINT32 *, UINT32 fn, UINT32 max,
        UINT16 *map, DWRITE_SHAPING_TEXT_PROPERTIES *tp, UINT16 *gi, DWRITE_SHAPING_GLYPH_PROPERTIES *gp, UINT32 *count) override
    {
        if (!t || !n || !map || !gi || !count) return E_INVALIDARG;
        face *f = face::of(ff); if (!f) return E_INVALIDARG;
        vec<glyph1> g; const bool ok = shape_text(f, t, n, rtl, features_full(fv, fn), g); const unsigned space = f->f.glyph(' '); f->Release();
        if (!ok) return E_OUTOFMEMORY;
        *count = (UINT32)g.n; if ((UINT32)g.n > max) return E_NOT_SUFFICIENT_BUFFER;
        const bool hide = a && a->shapes == DWRITE_SCRIPT_SHAPES_NO_VISUAL;
        map_clusters(g.p, g.n, n, map);
        for (int i = 0; i < g.n; i++) {
            gi[i] = hide ? (UINT16)space : g[i].g; if (!gp) continue;
            memset(gp + i, 0, sizeof *gp); const uint32_t c = t[g[i].from]; gp[i].isClusterStart = !i || g[i - 1].from != g[i].from; gp[i].isDiacritic = g[i].mark; gp[i].isZeroWidthSpace = hide || no_visual(c); gp[i].justification = (UINT16)(is_ws(c) ? 1 : gp[i].isClusterStart ? 2 : 0);      /* a blank, a character, nothing */
        }
        for (UINT32 i = 0; tp && i < n; i++) { memset(tp + i, 0, sizeof *tp); const int k = map[i]; tp[i].isShapedAlone = (!i || map[i - 1] != k) && (i + 1 == n || map[i + 1] != k) && shape_script(t[i]) != SHAPE_ARABIC && !(k + 1 < g.n && g[k + 1].from == g[k].from); }
        return S_OK;
    }
    static HRESULT place(const WCHAR *t, UINT32 n, const UINT16 *gi, UINT32 gn, IDWriteFontFace *ff, float em, float ppd, bool gdi, bool rtl, const DWRITE_SCRIPT_ANALYSIS *a, bool full, FLOAT *adv, DWRITE_GLYPH_OFFSET *off)
    {
        if (!t || !gi || !adv) return E_INVALIDARG;
        face *f = face::of(ff); if (!f) return E_INVALIDARG;
        vec<glyph1> g; HRESULT h = shape_text(f, t, n, rtl, full, g) ? S_OK : E_OUTOFMEMORY; const float k = em / (float)f->f.upem; const bool hide = a && a->shapes == DWRITE_SCRIPT_SHAPES_NO_VISUAL;
        bool fits = (UINT32)g.n == gn; for (UINT32 i = 0; fits && !hide && i < gn; i++) fits = g[(int)i].g == gi[i];      /* the program may have changed glyphs: then only their own widths are known */
        for (UINT32 i = 0; i < gn && SUCCEEDED(h); i++) { adv[i] = hide ? 0 : (fits ? g[(int)i].adv : (float)f->adv(gi[i])) * k; if (gdi && ppd > 0) adv[i] = floorf(adv[i] * ppd + 0.5f) / ppd; if (off) { off[i].advanceOffset = fits ? g[(int)i].x * k : 0; off[i].ascenderOffset = fits ? g[(int)i].y * k : 0; } }
        f->Release();
        return h;
    }
    HRESULT M(GetGlyphPlacements)(const WCHAR *t, const UINT16 *, DWRITE_SHAPING_TEXT_PROPERTIES *, UINT32 n, const UINT16 *gi, const DWRITE_SHAPING_GLYPH_PROPERTIES *, UINT32 gn, IDWriteFontFace *f, FLOAT em, WINBOOL, WINBOOL rtl, const DWRITE_SCRIPT_ANALYSIS *a, const WCHAR *,
        const DWRITE_TYPOGRAPHIC_FEATURES **fv, const UINT32 *, UINT32 fn, FLOAT *adv, DWRITE_GLYPH_OFFSET *off) override { return place(t, n, gi, gn, f, em, 1, false, rtl, a, features_full(fv, fn), adv, off); }
    HRESULT M(GetGdiCompatibleGlyphPlacements)(const WCHAR *t, const UINT16 *, DWRITE_SHAPING_TEXT_PROPERTIES *, UINT32 n, const UINT16 *gi, const DWRITE_SHAPING_GLYPH_PROPERTIES *, UINT32 gn, IDWriteFontFace *f, FLOAT em, FLOAT ppd, const DWRITE_MATRIX *, WINBOOL, WINBOOL, WINBOOL rtl,
        const DWRITE_SCRIPT_ANALYSIS *a, const WCHAR *, const DWRITE_TYPOGRAPHIC_FEATURES **fv, const UINT32 *, UINT32 fn, FLOAT *adv, DWRITE_GLYPH_OFFSET *off) override { return place(t, n, gi, gn, f, em, ppd, true, rtl, a, features_full(fv, fn), adv, off); }
    static void space_out(float lead, float trail, float least, const bool *start, UINT32 n, const FLOAT *a, const DWRITE_GLYPH_OFFSET *o, FLOAT *na, DWRITE_GLYPH_OFFSET *no)
    {
        for (UINT32 i = 0; i < n; ) {
            UINT32 e = i + 1; float w = a[i]; while (e < n && !start[e]) w += a[e++];
            const float grow = least > w ? (least - w) / 2 : 0;
            for (UINT32 k = i; k < e; k++) { na[k] = a[k]; if (no) no[k] = o ? o[k] : DWRITE_GLYPH_OFFSET(); }
            na[i] += lead + grow; if (no) for (UINT32 k = i; k < e; k++) if (k == i) no[k].advanceOffset += lead + grow;
            na[e - 1] += trail + grow; i = e;
        }
    }
    HRESULT M(ApplyCharacterSpacing)(FLOAT lead, FLOAT trail, FLOAT least, UINT32, UINT32 gn, const UINT16 *, const FLOAT *a, const DWRITE_GLYPH_OFFSET *o, const DWRITE_SHAPING_GLYPH_PROPERTIES *p, FLOAT *na, DWRITE_GLYPH_OFFSET *no) override
    { if (!(least >= 0) || !a || !p || !na) return E_INVALIDARG; bool *s = (bool *)malloc(gn + 1); if (!s) return E_OUTOFMEMORY; for (UINT32 i = 0; i < gn; i++) s[i] = p[i].isClusterStart; space_out(lead, trail, least, s, gn, a, o, na, no); free(s); return S_OK; }
    HRESULT M(GetBaseline)(IDWriteFontFace *ff, DWRITE_BASELINE b, WINBOOL, WINBOOL sim, DWRITE_SCRIPT_ANALYSIS, const WCHAR *, INT32 *o, WINBOOL *e) override
    {
        if (!o || !e || !ff) return E_INVALIDARG;
        DWRITE_FONT_METRICS m; ff->GetMetrics(&m); *e = b == DWRITE_BASELINE_ROMAN || b == DWRITE_BASELINE_DEFAULT; *o = 0;
        if (!*e && sim) *o = b == DWRITE_BASELINE_CENTRAL ? (m.ascent - m.descent) / 2 : b == DWRITE_BASELINE_MATH ? m.capHeight / 2 : b == DWRITE_BASELINE_HANGING ? m.ascent * 8 / 10 : b == DWRITE_BASELINE_IDEOGRAPHIC_BOTTOM || b == DWRITE_BASELINE_MINIMUM ? -(int)m.descent : b == DWRITE_BASELINE_IDEOGRAPHIC_TOP || b == DWRITE_BASELINE_MAXIMUM ? m.ascent : 0;
        return S_OK;
    }
    HRESULT M(AnalyzeVerticalGlyphOrientation)(IDWriteTextAnalysisSource1 *, UINT32, UINT32, IDWriteTextAnalysisSink1 *) override { return E_NOTIMPL; }
    HRESULT M(GetGlyphOrientationTransform)(DWRITE_GLYPH_ORIENTATION_ANGLE a, WINBOOL side, DWRITE_MATRIX *o) override { if (!o || (unsigned)a > 3) return E_INVALIDARG; static const float t[4][4] = { { 1, 0, 0, 1 }, { 0, 1, -1, 0 }, { -1, 0, 0, -1 }, { 0, -1, 1, 0 } }; const float *q = t[((int)a + (side ? 1 : 0)) & 3]; o->m11 = q[0]; o->m12 = q[1]; o->m21 = q[2]; o->m22 = q[3]; o->dx = o->dy = 0; return S_OK; }
    HRESULT M(GetScriptProperties)(DWRITE_SCRIPT_ANALYSIS a, DWRITE_SCRIPT_PROPERTIES *o) override
    {
        if (!o || a.script >= SC_COUNT) return E_INVALIDARG;
        memset(o, 0, sizeof *o); memcpy(&o->isoScriptCode, uc_script_iso[a.script].iso, 4); o->isoScriptNumber = uc_script_iso[a.script].num; o->clusterLookahead = 1; const int s = a.script; o->justificationCharacter = s == SC_ARABIC ? 0x640 : ' ';
        o->isCursiveWriting = o->isConnectedWriting = s == SC_ARABIC || s == SC_SYRIAC || s == SC_MONGOLIAN; o->isBlockWriting = s == SC_HAN || s == SC_HIRAGANA || s == SC_KATAKANA || s == SC_BOPOMOFO; o->usesWordDividers = !o->isBlockWriting && s != SC_THAI && s != SC_LAO && s != SC_KHMER && s != SC_MYANMAR; o->isDiscreteWriting = !o->isCursiveWriting; o->restrictCaretToClusters = s >= SC_DEVANAGARI && s <= SC_MYANMAR;
        return S_OK;
    }
    HRESULT M(GetTextComplexity)(const WCHAR *t, UINT32 n, IDWriteFontFace *ff, WINBOOL *simple, UINT32 *read, UINT16 *gi) override
    {
        if (!simple || !read) return E_INVALIDARG;
        *simple = FALSE; *read = 0; if (!t || !n) return S_OK;
        chars c(t, n); if (c.bad()) return E_OUTOFMEMORY;
        auto easy = [](uint32_t q) { return (q >= 0x20 && q < 0x300 && q != 0xAD) || (q >= 0x370 && q < 0x530 && !uc_combining(q)) || (q >= 0x1E00 && q < 0x1F00) || (q >= 0x2010 && q <= 0x2027) || (q >= 0x3041 && q < 0xA000 && !uc_combining(q)); };
        *simple = easy(c.cp[0]); int e = 1; while (e < c.cp.n && easy(c.cp[e]) == (*simple != 0)) e++;
        if (*simple && e < c.cp.n && uc_combining(c.cp[e]) && e > 1) e--;
        *read = (UINT32)c.at[e];
        if (*simple && gi && ff) for (int i = 0; i < e; i++) { const UINT32 q = c.cp[i]; ff->GetGlyphIndices(&q, 1, gi + c.at[i]); }
        return S_OK;
    }
    HRESULT M(GetJustificationOpportunities)(IDWriteFontFace *, FLOAT, DWRITE_SCRIPT_ANALYSIS, UINT32, UINT32, const WCHAR *, const UINT16 *, const DWRITE_SHAPING_GLYPH_PROPERTIES *, DWRITE_JUSTIFICATION_OPPORTUNITY *) override { return E_NOTIMPL; }
    HRESULT M(JustifyGlyphAdvances)(FLOAT, UINT32, const DWRITE_JUSTIFICATION_OPPORTUNITY *, const FLOAT *, const DWRITE_GLYPH_OFFSET *, FLOAT *, DWRITE_GLYPH_OFFSET *) override { return E_NOTIMPL; }
    HRESULT M(GetJustifiedGlyphs)(IDWriteFontFace *, FLOAT, DWRITE_SCRIPT_ANALYSIS, UINT32, UINT32, UINT32, const UINT16 *, const UINT16 *, const FLOAT *, const FLOAT *, const DWRITE_GLYPH_OFFSET *, const DWRITE_SHAPING_GLYPH_PROPERTIES *, UINT32 *, UINT16 *, UINT16 *, FLOAT *, DWRITE_GLYPH_OFFSET *) override { return E_NOTIMPL; }
};
