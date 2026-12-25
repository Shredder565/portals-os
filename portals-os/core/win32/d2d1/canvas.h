/*
 * canvas.h - the state of a render target and how it draws: transform, clips, layers, fills, strokes, pictures, glyphs.
 */
#pragma once

static const float FINE = 0.05f;                             /* how far drawn curves may be from the true ones, in pixels */

/* ==== glyph pictures ======================================================= */
/* Coverage of glyphs that were drawn before, by face, glyph, size in pixels and a quarter of a pixel; all thrown away when they become too many. */
struct glyphs {
    struct one { one *next; IDWriteFontFace *f; UINT16 g; UINT8 sub, side; float size; int l, t, w, h; BYTE cov[1]; };
    enum { SLOTS = 2048, FULL = 6 << 20 };
    CRITICAL_SECTION cs; one *slot[SLOTS]; size_t bytes; int count;
    glyphs() { InitializeCriticalSection(&cs); }
    void drop() { for (one *&s : slot) while (s) { one *o = s; s = o->next; o->f->Release(); free(o); } bytes = 0; count = 0; }
    static bool outline(IDWriteFontFace *f, float size, const UINT16 *g, const FLOAT *adv, const DWRITE_GLYPH_OFFSET *off, UINT32 n, bool side, bool rtl, path &p) { pathsink *s = NEW pathsink(p, NULL, NULL); if (!s) return false; const HRESULT h = f->GetGlyphRunOutline(size, g, adv, off, n, side, rtl, s); s->Release(); return SUCCEEDED(h) && !p.bad(); }
    const one *get(IDWriteFontFace *f, UINT16 g, float size, int sub, bool side)      /* with cs held, for as long as the answer is used */
    {
        UINT32 bits; memcpy(&bits, &size, 4);
        one *&s = slot[((UINT32)((UINT_PTR)f >> 4) * 31u + g * 2654435761u + bits * 7u + (UINT32)sub) >> 5 & (SLOTS - 1)];
        for (one *o = s; o; o = o->next) if (o->f == f && o->g == g && o->size == size && o->sub == sub && o->side == side) return o;
        path p; poly q; const FLOAT zero = 0; xf m; m.e = (float)sub / 4;
        if (outline(f, size, &g, &zero, NULL, 1, side, false, p)) p.flatten(m, 0.05f, q);
        irect b = { 0, 0, 0, 0 }; if (q.v.n) b = outer(q.bounds());
        if (b.r - b.l > 2048 || b.b - b.t > 2048 || b.none()) b = { 0, 0, 0, 0 };
        const size_t z = (size_t)(b.r - b.l) * (size_t)(b.b - b.t);
        if (bytes + z > FULL || count > 20000) drop();
        one *o = (one *)calloc(1, sizeof(one) + z); if (!o) return NULL;
        o->f = held(f); o->g = g; o->size = size; o->sub = (UINT8)sub; o->side = side; o->l = b.l; o->t = b.t; o->w = b.r - b.l; o->h = b.b - b.t; o->next = s; s = o; bytes += z + sizeof(one); count++;
        if (z) scan(q, true, true, b, [&](int y, int x0, int x1, const uint8_t *c) { memcpy(o->cov + (size_t)(y - b.t) * (size_t)o->w + (x0 - b.l), c, (size_t)(x1 - x0)); });
        return o;
    }
};
static glyphs *g_glyphs;

struct shower { virtual void before() {} virtual void after() {} };      /* what a window or DC target does around the drawing, through whichever interface it is begun and ended */

/* ==== the canvas =========================================================== */
struct canvas {
    factory *fac; shower *show = NULL; store *st = NULL; bitmap *image = NULL;       /* where it draws; image: the bitmap that a device context was given */
    xf m; float dx = 96, dy = 96; D2D1_ANTIALIAS_MODE aa = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE; D2D1_TEXT_ANTIALIAS_MODE ta = D2D1_TEXT_ANTIALIAS_MODE_DEFAULT; IDWriteRenderingParams *params = NULL;
    D2D1_TAG t1 = 0, t2 = 0, e1 = 0, e2 = 0; HRESULT err = S_OK; bool drawing = false, locked = false; D2D1_PRIMITIVE_BLEND mix = D2D1_PRIMITIVE_BLEND_SOURCE_OVER; D2D1_UNIT_MODE unit = D2D1_UNIT_MODE_DIPS; D2D1_PIXEL_FORMAT pf = { DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED };
    struct clipping { box b; bool layer; };                     /* what to go back to; layer: a layer was pushed here, not a clip */
    struct lay { surf cur; irect at; UINT32 *px; BYTE *mask; float op; IUnknown *brush; xf world; bool back; };
    vec<clipping> stack; vec<lay> lays; box clip = { 0, 0, 0, 0 };
    surf cur = { NULL, 0, 0, 0 }; irect at = { 0, 0, 0, 0 };       /* the picture that takes the pixels now, and where it lies on the target */

    canvas(factory *f) : fac(f) {}
    ~canvas() { show = NULL; if (drawing) end(NULL, NULL); if (st) st->unref(); let_go(image); let_go(params); }
    void fail(HRESULT h) { if (SUCCEEDED(err)) { err = h; e1 = t1; e2 = t2; } }
    xf world() const { xf s; if (unit == D2D1_UNIT_MODE_DIPS) { s.a = dx / 96; s.d = dy / 96; } return m * s; }
    bool can() { if (!drawing) { fail(D2DERR_WRONG_STATE); return false; } return SUCCEEDED(err) && cur.px; }

    void target(store *s, bitmap *b)                           /* s: a new place to draw */
    {
        if (s) s->ref();
        leave();
        if (st) st->unref();
        st = s; put_in(image, b);
        if (drawing) enter();
    }
    void enter()
    {
        locked = st && st->lock(); cur = { NULL, 0, 0, 0 };
        if (locked) cur = st->s; else if (st) fail(D2DERR_RECREATE_TARGET);
        at = { 0, 0, cur.w, cur.h }; clip = { 0, 0, (float)cur.w, (float)cur.h };
    }
    void leave() { while (stack.n) { const bool l = stack[stack.n - 1].layer; if (l) pop_layer(); else pop_clip(); } if (locked) st->unlock(); locked = false; cur.px = NULL; }
    void begin() { if (drawing) { fail(D2DERR_WRONG_STATE); return; } if (show) show->before(); drawing = true; err = S_OK; e1 = e2 = 0; enter(); }
    HRESULT end(D2D1_TAG *a, D2D1_TAG *b)
    {
        if (!drawing) { fail(D2DERR_WRONG_STATE); } else { if (stack.n) fail(D2DERR_PUSH_POP_UNBALANCED); leave(); drawing = false; }
        const HRESULT h = err; if (a) *a = e1; if (b) *b = e2;
        err = S_OK; e1 = e2 = 0;
        if (show && SUCCEEDED(h)) show->after();
        return h;
    }
    HRESULT flush(D2D1_TAG *a, D2D1_TAG *b) { if (a) *a = e1; if (b) *b = e2; return err; }

    /* ---- pixels ---- */
    irect bounds() const { return meet(at, outer(clip)); }
    struct ink {                                             /* a colour source for rows, with what limits it */
        paint p; const paint *op = NULL; int mode = CM_OVER; bool edge; box clip;
        UINT32 *row = NULL, *orow = NULL; BYTE *cov = NULL; UINT32 *px; int stride; irect at; surf cur;
        ~ink() { free(row); free(orow); free(cov); }
    };
    bool prepare(ink &k, const paint *op)
    {
        k.op = op; k.clip = clip; k.at = at; k.cur = cur; k.edge = clip.l != floorf(clip.l) || clip.r != floorf(clip.r) || clip.t != floorf(clip.t) || clip.b != floorf(clip.b);
        k.mode = mix == D2D1_PRIMITIVE_BLEND_COPY ? CM_COPY : mix == D2D1_PRIMITIVE_BLEND_ADD ? CM_PLUS : mix == D2D1_PRIMITIVE_BLEND_MIN ? CM_MIN : CM_OVER;
        const size_t w = (size_t)(at.r - at.l) + 1;
        if ((k.p.kind != PAINT_SOLID || op) && !(k.row = (UINT32 *)malloc(w * 4))) return false;
        if (op && !(k.orow = (UINT32 *)malloc(w * 4))) return false;
        return !k.edge || (k.cov = (BYTE *)malloc(w)) != NULL;
    }
    static float part(int i, float a, float b) { const float l = a > (float)i ? a : (float)i, r = b < (float)(i + 1) ? b : (float)(i + 1); return r > l ? r - l : 0; }      /* how much of [i, i + 1) lies between a and b */
    static void put(ink &k, int y, int x0, int x1, const BYTE *cov)
    {
        const int n = x1 - x0; UINT32 *d = k.cur.px + (size_t)(y - k.at.t) * (size_t)k.cur.stride + (x0 - k.at.l);
        if (k.edge) {
            const float v = part(y, k.clip.t, k.clip.b); if (v <= 0) return;
            for (int i = 0; i < n; i++) { const float h = v * part(x0 + i, k.clip.l, k.clip.r); k.cov[i] = (BYTE)((cov ? cov[i] : 255) * h + 0.5f); }
            cov = k.cov;
        }
        if (!k.row) { blend(d, &k.p.color, true, cov, n, k.mode); return; }
        k.p.row(x0, y, n, k.row);
        if (k.op) { k.op->row(x0, y, n, k.orow); for (int i = 0; i < n; i++) k.row[i] = scale8(k.row[i], k.orow[i] >> 24); }
        blend(d, k.row, false, cov, n, k.mode);
    }
    void fill(const poly &q, bool winding, const paint &p, const paint *op, bool smooth)
    {
        ink k; k.p = p;
        if (q.bad() || !prepare(k, op) || !scan(q, winding, smooth, bounds(), [&](int y, int a, int b, const uint8_t *c) { put(k, y, a, b, c); })) fail(E_OUTOFMEMORY);
    }
    void fill_box(box r, const box *hole, const paint &p, const paint *op, bool smooth)      /* upright, in pixels; without what is in hole */
    {
        const irect a = meet(bounds(), smooth ? outer(r) : irect{ to_int(ceilf(r.l - 0.5f)), to_int(ceilf(r.t - 0.5f)), to_int(ceilf(r.r - 0.5f)), to_int(ceilf(r.b - 0.5f)) });
        if (a.none()) return;
        ink k; k.p = p; BYTE *c = (BYTE *)malloc((size_t)(a.r - a.l));
        if (!c || !prepare(k, op)) { free(c); fail(E_OUTOFMEMORY); return; }
        const irect in = { to_int(ceilf(r.l)), to_int(ceilf(r.t)), to_int(floorf(r.r)), to_int(floorf(r.b)) }, hc = hole ? irect{ to_int(ceilf(hole->l - 0.5f)), to_int(ceilf(hole->t - 0.5f)), to_int(ceilf(hole->r - 0.5f)), to_int(ceilf(hole->b - 0.5f)) } : irect{ 0, 0, 0, 0 };
        for (int y = a.t; y < a.b; y++) {
            if (smooth) {
                const float v = part(y, r.t, r.b), hv = hole ? part(y, hole->t, hole->b) : 0;
                if (v == 1 && hv == 0 && a.l >= in.l && a.r <= in.r) { put(k, y, a.l, a.r, NULL); continue; }
                for (int x = a.l; x < a.r; x++) c[x - a.l] = (BYTE)((v * part(x, r.l, r.r) - (hv > 0 ? hv * part(x, hole->l, hole->r) : 0)) * 255 + 0.5f);
            } else { if (!hole || y < hc.t || y >= hc.b) { put(k, y, a.l, a.r, NULL); continue; } for (int x = a.l; x < a.r; x++) c[x - a.l] = x >= hc.l && x < hc.r ? 0 : 255; }
            put(k, y, a.l, a.r, c);
        }
        free(c);
    }
    /* a brush made ready for one drawing call */
    struct loaded { paint p; store *lk = NULL; bool ok = false; ~loaded() { if (lk) lk->unlock(); } };
    bool load(loaded &l, IUnknown *b) { brush_core *c = core_of<brush_core>(b, CORE_BRUSH); if (!c) { fail(b ? D2DERR_INCOMPATIBLE_BRUSH_TYPES : E_INVALIDARG); return false; } return l.ok = c->ready(l.p, world(), l.lk); }
    bool smooth() const { return aa == D2D1_ANTIALIAS_MODE_PER_PRIMITIVE; }

    /* ---- shapes ---- */
    void rect(box r, ID2D1Brush *b)
    {
        loaded l; if (!can() || !load(l, b)) return;
        const xf w = world();
        if (w.upright()) fill_box(map_box(w, r), NULL, l.p, NULL, smooth()); else { path p; poly q; p.rect(r); p.flatten(w, ROUGH, q); fill(q, true, l.p, NULL, smooth()); }
    }
    void shape(const path &p, bool winding, ID2D1Brush *b, ID2D1Brush *mask)
    {
        loaded l, o; if (!can() || !load(l, b) || (mask && !load(o, mask))) return;
        poly q; p.flatten(world(), FINE, q); fill(q, winding, l.p, mask ? &o.p : NULL, smooth());
    }
    void line(const path &p, ID2D1Brush *b, float width, ID2D1StrokeStyle *s, const box *upright = NULL)      /* upright: the path is this rectangle */
    {
        loaded l; if (!can() || !load(l, b) || !(width > 0)) return;
        const xf w = world(); pen e = pen_of(width, s); const int kind = s ? (int)static_cast<strokestyle *>(s)->p.transformType : 0; poly o;
        if (upright && !kind && w.upright() && !e.nd && e.join == JOIN_MITER && e.miter >= 1.42f) {
            const float h = width / 2; const box a = { upright->l - h, upright->t - h, upright->r + h, upright->b + h }, i = { upright->l + h, upright->t + h, upright->r - h, upright->b - h }, z = i.none() ? i : map_box(w, i);
            fill_box(map_box(w, a), i.none() ? NULL : &z, l.p, NULL, smooth());
            return;
        }
        if (kind) { poly q; e.width = kind == D2D1_STROKE_TRANSFORM_TYPE_HAIRLINE ? 1 : width * (unit == D2D1_UNIT_MODE_DIPS ? dx / 96 : 1); p.flatten(w, FINE, q); stroke(q, e, FINE, o); }
        else widen(p, e, w, FINE, o);
        fill(o, true, l.p, NULL, smooth());
    }
    void triangles(const mesh *g, ID2D1Brush *b)
    { loaded l; if (!can() || !load(l, b)) return; const xf w = world(); poly q; for (int i = 0; i < g->v.n; i++) { v2 a = w(V(g->v[i].point1)), c = w(V(g->v[i].point2)), d = w(V(g->v[i].point3)); if (cross(c - a, d - a) < 0) { const v2 t = c; c = d; d = t; } q.begin(a); q.to(c); q.to(d); q.end(); } fill(q, true, l.p, NULL, smooth()); }
    /* the picture b (or the rectangle src of it, in its own units) into dst; brush: only its alpha counts, as a mask */
    void picture(bitmap *b, const D2D1_RECT_F *dst, float op, int mode, const D2D1_RECT_F *src, ID2D1Brush *brush, int compose_mode = -1)
    {
        if (!can()) return;
        if (!b) { fail(E_INVALIDARG); return; }
        if (b->st == st) { fail(D2DERR_BITMAP_BOUND_AS_TARGET_); return; }
        const float kx = b->dx / 96, ky = b->dy / 96; const box all = { 0, 0, (float)b->st->s.w / kx, (float)b->st->s.h / ky }; box s = src ? meet(B(*src), all) : all; const box d = dst ? ordered(B(*dst)) : src ? box{ 0, 0, src->right - src->left, src->bottom - src->top } : all;
        if (s.none() || d.none() || !(op > 0)) return;
        if (src && dst && !same_box(s, B(*src))) { const box o = B(*src); const float x = (d.r - d.l) / (o.r - o.l), y = (d.b - d.t) / (o.b - o.t); const box e = { d.l + (s.l - o.l) * x, d.t + (s.t - o.t) * y, d.r - (o.r - s.r) * x, d.b - (o.b - s.b) * y }; paste(b, s, e, op, mode, brush, compose_mode); return; }
        paste(b, s, d, op, mode, brush, compose_mode);
    }
    static bool same_box(box a, box b) { return a.l == b.l && a.t == b.t && a.r == b.r && a.b == b.b; }
    static const HRESULT D2DERR_BITMAP_BOUND_AS_TARGET_ = (HRESULT)0x88990025;
    void paste(bitmap *b, box s, box d, float op, int mode, ID2D1Brush *brush, int cm)
    {
        loaded l, c; const xf w = world();
        if (brush && !load(c, brush)) return;
        if (!b->st->lock()) { fail(E_FAIL); return; }
        l.lk = b->st; const float kx = b->dx / 96, ky = b->dy / 96; xf t; t.a = (d.r - d.l) / ((s.r - s.l) * kx); t.d = (d.b - d.t) / ((s.b - s.t) * ky); t.e = d.l - s.l * kx * t.a; t.f = d.t - s.t * ky * t.d;
        if (!image_paint(l.p, b, outer({ s.l * kx, s.t * ky, s.r * kx, s.b * ky }), t * w, mode)) return;
        l.p.alpha = op >= 1 ? 255 : (int)(op * 255 + 0.5f);
        const D2D1_PRIMITIVE_BLEND was = mix; const paint &p = brush ? c.p : l.p; const paint *o = brush ? &l.p : NULL;
        if (cm >= 0) { composite(p, map_box(w, d), cm); return; }
        if (w.upright()) fill_box(map_box(w, d), NULL, p, o, smooth()); else { path r; poly q; r.rect(d); r.flatten(w, ROUGH, q); fill(q, true, p, o, smooth()); }
        mix = was;
    }
    void composite(const paint &p, box r, int cm)               /* DrawImage's operators; the ones that clear what is outside do it within the clip */
    {
        const bool outside = cm == CM_IN || cm == CM_DST_IN || cm == CM_OUT || cm == CM_DST_ATOP || cm == CM_COPY; const irect a = bounds(), q = meet(a, outer(r)), z = outside ? a : q; const int n = z.r - z.l;
        if (z.none()) return;
        UINT32 *t = (UINT32 *)malloc((size_t)n * 4); if (!t) { fail(E_OUTOFMEMORY); return; }
        for (int y = z.t; y < z.b; y++) { memset(t, 0, (size_t)n * 4); if (y >= q.t && y < q.b && q.l < q.r) p.row(q.l, y, q.r - q.l, t + (q.l - z.l)); blend(cur.px + (size_t)(y - at.t) * (size_t)cur.stride + (z.l - at.l), t, false, NULL, n, cm); }
        free(t);
    }
    void clear(const D2D1_COLOR_F *c)
    {
        if (!can()) return;
        paint p; p.color = c ? pack(c->r, c->g, c->b, pf.alphaMode == D2D1_ALPHA_MODE_IGNORE && !lays.n ? 1 : c->a) : pf.alphaMode == D2D1_ALPHA_MODE_IGNORE && !lays.n ? 0xFF000000u : 0;
        const D2D1_PRIMITIVE_BLEND was = mix; mix = D2D1_PRIMITIVE_BLEND_COPY; fill_box(clip, NULL, p, NULL, true); mix = was;
    }

    /* ---- clips and layers ---- */
    void push_clip(box r, bool soft)
    {
        if (!drawing) { fail(D2DERR_WRONG_STATE); return; }
        box b = map_box(world(), ordered(r));
        if (!soft) b = { floorf(b.l + 0.5f), floorf(b.t + 0.5f), floorf(b.r + 0.5f), floorf(b.b + 0.5f) };
        stack.add({ clip, false }); clip = meet(clip, b); if (clip.none()) clip = { 0, 0, 0, 0 };
    }
    void pop_clip() { if (!stack.n || stack[stack.n - 1].layer) { fail(D2DERR_POP_CALL_DID_NOT_MATCH_PUSH); return; } clip = stack[--stack.n].b; }
    void push_layer(const D2D1_LAYER_PARAMETERS1 &q)
    {
        if (!drawing) { fail(D2DERR_WRONG_STATE); return; }
        const xf w = world(); stack.add({ clip, true });
        box c = B(q.contentBounds); const bool all = !(c.r - c.l < 1e8f && c.b - c.t < 1e8f); if (!all) clip = meet(clip, map_box(w, c));
        if (clip.none()) clip = { 0, 0, 0, 0 };
        lay l; memset((void *)&l, 0, sizeof l); l.cur = cur; l.at = at; l.op = q.opacity; l.world = w; l.back = q.layerOptions & D2D1_LAYER_OPTIONS1_INITIALIZE_FROM_BACKGROUND; l.brush = held(q.opacityBrush);
        irect b = bounds(); if (b.none() || !cur.px) b = { 0, 0, 0, 0 };
        const size_t n = (size_t)(b.r - b.l) * (size_t)(b.b - b.t);
        l.px = (UINT32 *)calloc(n + 1, 4); if (!l.px) fail(E_OUTOFMEMORY);
        if (q.geometricMask && n && l.px) {
            geom_core *g = core_of<geom_core>(q.geometricMask, CORE_GEOM); l.mask = (BYTE *)calloc(n, 1); path p; poly s;
            if (g && l.mask) { const bool wd = g->get(p, X(&q.maskTransform)); p.flatten(w, FINE, s); const int W = b.r - b.l; BYTE *mk = l.mask; scan(s, wd, q.maskAntialiasMode == D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, b, [&](int y, int x0, int x1, const uint8_t *v) { memcpy(mk + (size_t)(y - b.t) * (size_t)W + (x0 - b.l), v, (size_t)(x1 - x0)); }); }
            else fail(g ? E_OUTOFMEMORY : E_INVALIDARG);
        }
        if (l.back && l.px) for (int y = b.t; y < b.b; y++) memcpy(l.px + (size_t)(y - b.t) * (size_t)(b.r - b.l), cur.px + (size_t)(y - at.t) * (size_t)cur.stride + (b.l - at.l), (size_t)(b.r - b.l) * 4);
        lays.add(l); at = b; cur = { l.px, b.r - b.l, b.b - b.t, b.r - b.l };
        if (!n) cur.px = NULL;
    }
    void pop_layer()
    {
        if (!stack.n || !stack[stack.n - 1].layer || !lays.n) { fail(D2DERR_POP_CALL_DID_NOT_MATCH_PUSH); return; }
        const lay l = lays[--lays.n]; const surf from = cur; const irect b = at; const box inner = clip;
        cur = l.cur; at = l.at;
        if (!b.none() && from.px && cur.px && SUCCEEDED(err)) {   /* clip is still the one inside the layer: its edges are the layer's */
            loaded o; const xf keep = m; bool ok = true; brush_core *c = l.brush ? core_of<brush_core>(l.brush, CORE_BRUSH) : NULL;
            if (c) ok = c->ready(o.p, l.world, o.lk);
            ink k; k.p.kind = PAINT_IMAGE; k.p.im = from; k.p.src = { 0, 0, from.w, from.h }; k.p.inv.e = (float)-b.l; k.p.inv.f = (float)-b.t; k.p.alpha = 255; const D2D1_PRIMITIVE_BLEND was = mix; mix = D2D1_PRIMITIVE_BLEND_SOURCE_OVER;
            const int op = l.op >= 1 ? 255 : l.op > 0 ? (int)(l.op * 255 + 0.5f) : 0; clip = inner; BYTE *cov = (BYTE *)malloc((size_t)from.w);
            if (ok && op && cov && prepare(k, c ? &o.p : NULL)) {
                if (l.back) k.mode = CM_COPY;                      /* the layer began with what was there: it takes its place */
                for (int y = b.t; y < b.b; y++) {
                    const BYTE *mk = l.mask ? l.mask + (size_t)(y - b.t) * (size_t)from.w : NULL;
                    for (int x = 0; x < from.w; x++) cov[x] = (BYTE)div255((UINT32)(mk ? mk[x] : 255) * (UINT32)op);
                    put(k, y, b.l, b.r, cov);
                }
            }
            free(cov); mix = was; m = keep;
        }
        free(l.px); free(l.mask); if (l.brush) l.brush->Release();
        clip = stack[--stack.n].b;
    }

    /* ---- text ---- */
    void run(v2 o, const DWRITE_GLYPH_RUN *r, IUnknown *b)
    {
        loaded l; if (!r || !r->fontFace || !can() || !load(l, b) || !r->glyphCount) return;
        const xf w = world(); const float size = r->fontEmSize * w.a; const bool rtl = r->bidiLevel & 1; const bool soft = ta != D2D1_TEXT_ANTIALIAS_MODE_ALIASED;
        if (!(w.b == 0 && w.c == 0 && w.a > 0 && fabsf(w.a - w.d) < 1e-4f * w.a && size <= 200 && soft && g_glyphs)) {      /* turned, stretched, big: as shapes */
            path p; poly q; xf t; t.e = o.x; t.f = o.y;
            if (!glyphs::outline(r->fontFace, r->fontEmSize, r->glyphIndices, r->glyphAdvances, r->glyphOffsets, r->glyphCount, r->isSideways, rtl, p)) { fail(E_FAIL); return; }
            p.flatten(t * w, FINE, q); fill(q, true, l.p, NULL, soft);
            return;
        }
        ink k; k.p = l.p; if (!prepare(k, NULL)) { fail(E_OUTOFMEMORY); return; }
        const irect c = bounds(); const v2 s = w(o); float x = s.x; const float by = floorf(s.y + 0.5f); FLOAT *adv = NULL;
        if (!r->glyphAdvances) {                                 /* the font's own widths */
            DWRITE_FONT_METRICS fm; r->fontFace->GetMetrics(&fm); DWRITE_GLYPH_METRICS *g = (DWRITE_GLYPH_METRICS *)malloc(sizeof *g * r->glyphCount); adv = (FLOAT *)malloc(4 * r->glyphCount);
            if (g && adv && SUCCEEDED(r->fontFace->GetDesignGlyphMetrics(r->glyphIndices, r->glyphCount, g, r->isSideways))) for (UINT32 i = 0; i < r->glyphCount; i++) adv[i] = (float)(r->isSideways ? g[i].advanceHeight : g[i].advanceWidth) * r->fontEmSize / (float)fm.designUnitsPerEm; else { free(adv); adv = NULL; }
            free(g); if (!adv) { fail(E_FAIL); return; }
        }
        EnterCriticalSection(&g_glyphs->cs);
        for (UINT32 i = 0; i < r->glyphCount; i++) {
            const float a = (adv ? adv[i] : r->glyphAdvances[i]) * w.a; if (rtl) x -= a;
            float gx = x, gy = by; if (r->glyphOffsets) { gx += (rtl ? -1 : 1) * r->glyphOffsets[i].advanceOffset * w.a; gy = floorf(s.y - r->glyphOffsets[i].ascenderOffset * w.a + 0.5f); }
            if (!rtl) x += a;
            if (!(gx > -1e6f && gx < 1e6f && gy > -1e6f && gy < 1e6f)) continue;
            const float fx = floorf(gx * 4 + 0.5f) / 4; const int ix = (int)floorf(fx), sub = (int)((fx - (float)ix) * 4), iy = (int)gy;
            if (gx < (float)c.l - 2 * size - 8 || gx > (float)c.r + 2 * size + 8) continue;
            const glyphs::one *g = g_glyphs->get(r->fontFace, r->glyphIndices[i], size, sub, r->isSideways); if (!g || !g->w) continue;
            const irect q = meet(c, irect{ ix + g->l, iy + g->t, ix + g->l + g->w, iy + g->t + g->h });
            if (!q.none()) for (int y = q.t; y < q.b; y++) put(k, y, q.l, q.r, g->cov + (size_t)(y - iy - g->t) * (size_t)g->w + (q.l - ix - g->l));
        }
        LeaveCriticalSection(&g_glyphs->cs); free(adv);
    }
    struct writer : com<IDWriteTextRenderer> {                 /* what a text layout draws through */
        canvas *c; ID2D1Brush *b; bool snap;
        void *is(REFIID r) override { return r == __uuidof(IDWritePixelSnapping) || r == __uuidof(IDWriteTextRenderer) ? this : NULL; }
        HRESULT M(IsPixelSnappingDisabled)(void *, WINBOOL *o) override { *o = !snap; return S_OK; }
        HRESULT M(GetCurrentTransform)(void *, DWRITE_MATRIX *o) override { memcpy(o, &c->m, sizeof *o); return S_OK; }
        HRESULT M(GetPixelsPerDip)(void *, FLOAT *o) override { *o = c->unit == D2D1_UNIT_MODE_DIPS ? c->dy / 96 : 1; return S_OK; }
        IUnknown *with(IUnknown *e) { return e && core_of<brush_core>(e, CORE_BRUSH) ? e : b; }
        HRESULT M(DrawGlyphRun)(void *, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN *r, const DWRITE_GLYPH_RUN_DESCRIPTION *, IUnknown *e) override { c->run({ x, y }, r, with(e)); return S_OK; }
        HRESULT bar(float x, float y, float w, float h, IUnknown *e) { ID2D1Brush *q = NULL; IUnknown *u = with(e); if (u && SUCCEEDED(u->QueryInterface(__uuidof(ID2D1Brush), (void **)&q))) { const xf t = c->world(); if (snap && t.upright() && t.d > 0) { const float hp = floorf(h * t.d + 0.5f); h = (hp < 1 ? 1 : hp) / t.d; y = (floorf(y * t.d + t.f + 0.5f) - t.f) / t.d; } c->rect({ x, y, x + w, y + h }, q); q->Release(); } return S_OK; }
        HRESULT M(DrawUnderline)(void *, FLOAT x, FLOAT y, const DWRITE_UNDERLINE *u, IUnknown *e) override { return bar(x, y + u->offset, u->width, u->thickness, e); }
        HRESULT M(DrawStrikethrough)(void *, FLOAT x, FLOAT y, const DWRITE_STRIKETHROUGH *u, IUnknown *e) override { return bar(x, y + u->offset, u->width, u->thickness, e); }
        HRESULT M(DrawInlineObject)(void *ctx, FLOAT x, FLOAT y, IDWriteInlineObject *o, WINBOOL side, WINBOOL rtl, IUnknown *e) override { return o->Draw(ctx, this, x, y, side, rtl, e); }
    };
    void text(v2 o, IDWriteTextLayout *t, ID2D1Brush *b, D2D1_DRAW_TEXT_OPTIONS opt)
    {
        if (!can()) return;
        if (!t || !b) { fail(E_INVALIDARG); return; }
        writer *w = NEW writer; if (!w) { fail(E_OUTOFMEMORY); return; }
        w->c = this; w->b = b; w->snap = !(opt & D2D1_DRAW_TEXT_OPTIONS_NO_SNAP); const bool cl = opt & D2D1_DRAW_TEXT_OPTIONS_CLIP;
        if (cl) push_clip({ o.x, o.y, o.x + t->GetMaxWidth(), o.y + t->GetMaxHeight() }, smooth());
        const HRESULT h = t->Draw(NULL, w, o.x, o.y); if (FAILED(h)) fail(h);
        if (cl) pop_clip();
        w->Release();
    }
};
