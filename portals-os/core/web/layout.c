/*
 * layout.c - from computed styles to boxes with places: block layout with
 * collapsing margins and floats, lines of text (with the Unicode
 * bidirectional algorithm of win32/gui/font/bidi.c), absolute positions,
 * flexbox, grid (simplified) and tables. Boxes live in an arena that is
 * thrown away with the next layout; p->budget bounds the work a page can cause.
 */
#include "css.h"
#include "../win32/gui/font/bidi.h"

typedef struct Flt { float x, y, w, h; u8 side; } Flt;
typedef struct Bfc { Flt *f; int n, cap; Mem *m; } Bfc;
typedef struct { int name, v; } Counter;
static struct { Counter *c; int n, cap; int quote; } cnt;      /* only during build */

/* ==== text ============================================================================== */
typedef struct FontC { struct FontC *next; web_font f; short *w; int asc, desc; } FontC;   /* w: widths of U+0000..U+2FFF, -1 unknown */
typedef struct TextW { u32 h; int font, w; int n; u16 s[]; } TextW_;
typedef struct TextW_Tab { void *p; } TextW_Tab;
void style_font(const Style *st, web_font *f)
{
    memset(f, 0, sizeof *f);
    f->px = (int)(st->font_px + .5f);
    if (f->px < 1) f->px = 1;
    if (f->px > 600) f->px = 600;
    f->bold = st->weight >= 600; f->italic = st->italic; f->family = st->family;
}
static FontC *font_get(Page *p, const Style *st)
{
    web_font f;
    style_font(st, &f);
    FontC *c = (FontC *)p->fonts;
    int n = 0;
    for (; c; c = c->next, n++) if (c->f.px == f.px && c->f.bold == f.bold && c->f.italic == f.italic && c->f.family == f.family) return c;
    if (n > 200) { while (p->fonts) { FontC *x = (FontC *)p->fonts; p->fonts = (struct FontC *)x->next; wf(&p->mem, x->w); wf(&p->mem, x); } }
    c = wa(&p->mem, sizeof *c);
    c->f = f;
    c->w = wan(&p->mem, 0x3000, sizeof(short));
    memset(c->w, 0xFF, 0x3000 * sizeof(short));
    p->host.font_metrics(p->host.ctx, &f, &c->asc, &c->desc);
    c->next = (FontC *)p->fonts; p->fonts = (struct FontC *)c;
    return c;
}
void font_metrics(Page *p, const Style *st, int *a, int *d) { FontC *c = font_get(p, st); *a = c->asc; *d = c->desc; }
static int simple_ch(int c) { return c < 0x300 || (c >= 0x370 && c < 0x483) || (c >= 0x48A && c < 0x590) || (c >= 0x1E00 && c < 0x200B) || (c >= 0x2010 && c < 0x202A) || (c >= 0x2030 && c < 0x2060) || (c >= 0x2070 && c < 0x20D0) || (c >= 0x2100 && c < 0x302A) || (c >= 0x3030 && c < 0x3099) || (c >= 0x30A0 && c < 0xA000) || (c >= 0xAC00 && c < 0xD7A4) || (c >= 0xFF00 && c < 0xFFF0); }
int text_w(Page *p, const Style *st, const u16 *s, int n)
{
    FontC *c = font_get(p, st);
    int w = 0, i = 0;
    float extra = 0;
    p->budget -= n + 1;
    while (i < n) {
        if (simple_ch(s[i])) {
            int k = -1;
            if (s[i] < 0x3000) { k = c->w[s[i]]; if (k < 0) { k = p->host.text_width(p->host.ctx, &c->f, s + i, 1); if (k > 30000 || k < 0) k = 0; c->w[s[i]] = (short)k; } }
            else k = c->f.px;                              /* ideographs are square; measured below if the font says otherwise */
            if (s[i] >= 0x3000) { static u16 last; static int lastw, lastpx = -1; if (lastpx != c->f.px * 8 + c->f.family * 2 + c->f.bold || last != s[i]) { last = s[i]; lastw = p->host.text_width(p->host.ctx, &c->f, s + i, 1); lastpx = c->f.px * 8 + c->f.family * 2 + c->f.bold; } k = lastw; }
            w += k; extra += st->letter + (s[i] == ' ' || s[i] == 0xA0 ? st->word : 0);
            i++;
        } else {                                           /* shaped as a run */
            int b = i;
            while (i < n && !simple_ch(s[i])) i++;
            w += p->host.text_width(p->host.ctx, &c->f, s + b, i - b);
            extra += st->letter * (float)(i - b);
            p->budget -= 20;
        }
    }
    return w + (int)extra;
}

/* ==== the box tree ============================================================================ */
static Box *box_new(Page *p, Box *parent, Node *n, Style *st, int type)
{
    Box *b = aa(&p->la, sizeof *b);
    b->type = (u8)type; b->node = n; b->st = st; b->fw = b->fh = b->base = NAN; b->ord = -1;
    b->parent = parent;
    if (parent) { if (parent->last) parent->last->next = b; else parent->first = b; parent->last = b; }
    return b;
}
static Box *anon_box(Page *p, Box *parent, int type, int display)
{
    Style *s = aa(&p->la, sizeof *s);
    style_anon(s, parent->st, display);
    s->decor = 0;
    Box *b = box_new(p, NULL, parent->node, s, type);
    b->anon = 1; b->parent = parent;
    return b;
}
static int is_abs(const Box *b) { return b->type != B_TEXT && (b->st->pos == POS_ABS || b->st->pos == POS_FIXED); }
static int is_float(const Box *b) { return b->type != B_TEXT && b->type != B_BR && b->st->flt && !is_abs(b); }
static int is_oof(const Box *b) { return is_abs(b) || is_float(b); }
static int is_blocky(const Box *b) { return b->type != B_TEXT && b->type != B_INLINE && b->type != B_BR && !b->atomic && !is_oof(b); }
static int ws_only(const Box *b) { if (b->type != B_TEXT || b->st->wspace == WS_PRE || b->st->wspace == WS_PRE_WRAP) return 0; for (int i = 0; i < b->ntxt; i++) if (!is_ws(b->txt[i]) ) return 0; return 1; }
static int ws_text(const Box *b) { if (b->type != B_TEXT) return 0; for (int i = 0; i < b->ntxt; i++) if (!is_ws(b->txt[i])) return 0; return 1; }
static int upper16(int c) { return c >= 'a' && c <= 'z' ? c - 32 : (c >= 0xE0 && c <= 0xFE && c != 0xF7) || (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) || (c >= 0x430 && c <= 0x44F) ? c - 32 : c >= 0x450 && c <= 0x45F ? c - 80 : c >= 0x100 && c < 0x138 && (c & 1) ? c - 1 : c; }
static int lower16(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F) ? c + 32 : c >= 0x400 && c <= 0x40F ? c + 80 : c >= 0x100 && c < 0x138 && !(c & 1) ? c + 1 : c; }
static void text_box(Page *p, Box *parent, Node *n, Style *st, const char *s, int len)
{
    if (len <= 0) return;
    Box *b = box_new(p, parent, n, st, B_TEXT);
    b->txt = aa(&p->la, ((size_t)len + 1) * 2);
    int k = 0, word = 0;
    for (int i = 0; i < len; ) {
        int c = utf8_next(s, len, &i);
        if (c == '\r') continue;
        if (c < 32 && !is_ws(c)) c = 0xFFFD;
        if (st->transform) { int o = c; if (st->transform == 1 || (st->transform == 3 && !word)) c = upper16(c); else if (st->transform == 2) c = lower16(c); word = !is_ws(o); }
        if (c >= 0x10000) { b->txt[k++] = (u16)(0xD800 + ((c - 0x10000) >> 10)); b->txt[k++] = (u16)(0xDC00 + ((c - 0x10000) & 1023)); }
        else b->txt[k++] = (u16)c;
    }
    b->ntxt = k;
}
/* ---- counters and list numbers ---- */
static int counter_get(int name) { for (int i = cnt.n - 1; i >= 0; i--) if (cnt.c[i].name == name) return cnt.c[i].v; return 0; }
static void counter_set(Page *p, int name, int v, int add)
{
    for (int i = cnt.n - 1; i >= 0; i--) if (cnt.c[i].name == name) { cnt.c[i].v = add ? cnt.c[i].v + v : v; return; }
    if (cnt.n >= 64) return;
    GROW(&p->mem, cnt.c, cnt.n, cnt.cap);
    cnt.c[cnt.n].name = name; cnt.c[cnt.n++].v = v;
}
int list_marker_text(int type, int v, char *o)            /* the text of a numbered marker */
{
    int k = 0;
    if ((type == LS_LALPHA || type == LS_UALPHA || type == LS_LGREEK) && v > 0 && type != LS_LGREEK) {
        char t[16];
        while (v > 0 && k < 15) { v--; t[k++] = (char)((type == LS_LALPHA ? 'a' : 'A') + v % 26); v /= 26; }
        for (int i = 0; i < k; i++) o[i] = t[k - 1 - i];
        o[k] = 0;
    } else if ((type == LS_LROMAN || type == LS_UROMAN) && v > 0 && v < 4000) {
        static const struct { short v; const char *s; } r[] = { { 1000, "m" }, { 900, "cm" }, { 500, "d" }, { 400, "cd" }, { 100, "c" }, { 90, "xc" }, { 50, "l" }, { 40, "xl" }, { 10, "x" }, { 9, "ix" }, { 5, "v" }, { 4, "iv" }, { 1, "i" } };
        for (int i = 0; i < 13; i++) while (v >= r[i].v) { for (const char *s = r[i].s; *s; s++) o[k++] = (char)(type == LS_UROMAN ? *s - 32 : *s); v -= r[i].v; }
        o[k] = 0;
    } else if (type == LS_LGREEK && v > 0 && v < 25) { k = utf8_put(o, (u32)(0x3B0 + v + (v > 17))); o[k] = 0; }
    else k = snprintf(o, 24, type == LS_DECZERO && v >= 0 && v < 10 ? "0%d" : "%d", v);
    return k;
}
static int is_replaced(Node *n)
{
    if (n->ns) return n->name == N_svg || n->name == N_math;
    switch (n->name) { case N_img: case N_input: case N_textarea: case N_select: case N_canvas: case N_iframe: case N_video: case N_audio: case N_embed: case N_progress: case N_meter: return 1; case N_object: return !n->first; }
    return 0;
}
static void build(Page *p, Box *parent, Node *n, int depth);
static void fixup(Page *p, Box *b);
static void pseudo_box(Page *p, Box *parent, Node *n, Style *st, int which)
{
    int blk = st->display != D_INLINE;
    Box *b = box_new(p, parent, n, st, st->display == D_FLEX || st->display == D_INLINE_FLEX ? B_FLEX : blk ? B_BLOCK : B_INLINE);
    b->pseudo = (u8)which;
    b->atomic = st->display == D_INLINE_BLOCK || st->display == D_INLINE_FLEX || st->display == D_INLINE_GRID || st->display == D_INLINE_TABLE;
    if (st->counter_reset) counter_set(p, st->counter_reset, 0, 0);
    if (st->counter_inc) counter_set(p, st->counter_inc, st->counter_inc_n, 1);
    for (int i = 0; st->content && i < st->content->n; i++) {
        const char *s = st->content->i[i].s;
        char t[64];
        switch (st->content->i[i].k) {
        case 0: if (s) text_box(p, b, n, st, s, (int)strlen(s)); break;
        case 1: s = attr(n, st->content->i[i].arg); if (s) text_box(p, b, n, st, s, (int)strlen(s)); break;
        case 2: { int k = list_marker_text(LS_DECIMAL, counter_get(st->content->i[i].arg), t); text_box(p, b, n, st, t, k); break; }
        case 3: { Image *im = s ? image_get(p, s) : NULL; if (im && im->state == 2) { Style *is = aa(&p->la, sizeof *is); style_anon(is, st, D_INLINE_BLOCK); is->bgimg = im; is->bgw.k = is->bgh.k = L_LEN; is->bgw.pct = is->bgh.pct = 100; is->bgrep = 3; is->w.k = is->h.k = L_LEN; is->w.v = zpx(p, (float)im->w); is->h.v = zpx(p, (float)im->h); Box *ib = box_new(p, b, n, is, B_BLOCK); ib->atomic = 1; ib->pseudo = 3; ib->bfc = 1; } break; }
        case 4: text_box(p, b, n, st, cnt.quote++ & 1 ? "\xE2\x80\x98" : "\xE2\x80\x9C", 3); break;
        case 5: if (cnt.quote) cnt.quote--; text_box(p, b, n, st, cnt.quote & 1 ? "\xE2\x80\x99" : "\xE2\x80\x9D", 3); break;
        }
    }
    fixup(p, b);
}
static void children(Page *p, Box *b, Node *n, int depth)
{
    int item = 1, step = 1;
    if (n->name == N_ol && !n->ns) {
        const char *s = attr(n, N_start);
        if (s) item = atoi(s);
        if (attr(n, N_reversed)) { step = -1; if (!s) { item = 0; for (Node *k = n->first; k; k = k->next) item += k->name == N_li; } }
        if (item > 100000000 || item < -100000000) item = 1;
    }
    if (n->before) pseudo_box(p, b, n, n->before, 1);
    for (Node *k = n->first; k; k = k->next) {
        Box *last = b->last;
        if (k->type == ND_ELEM && k->name == N_li) { const char *v = attr(k, N_value); if (v && *v) { item = atoi(v); if (item > 100000000 || item < -100000000) item = 1; } }
        build(p, b, k, depth);
        if (k->type == ND_ELEM && k->st && k->st->display == D_LIST_ITEM) { Box *x = last ? last->next : b->first; if (x) x->item_no = item; item += step; }
    }
    if (n->after) pseudo_box(p, b, n, n->after, 2);
}
static void build(Page *p, Box *parent, Node *n, int depth)
{
    n->box = NULL;
    if (n->type == ND_TEXT) { if (parent->st) text_box(p, parent, n, parent->st, n->text, n->len); return; }
    if (n->type != ND_ELEM || !n->st || n->st->display == D_NONE || !stack_ok(&p->mem)) return;
    Style *st = n->st;
    if (st->counter_reset) counter_set(p, st->counter_reset, 0, 0);
    if (st->counter_inc) counter_set(p, st->counter_inc, st->counter_inc_n, 1);
    if (n->name == N_br && !n->ns) { Box *b = box_new(p, parent, n, st, B_BR); n->box = b; return; }
    if (n->name == N_wbr && !n->ns) { text_box(p, parent, n, st, "\xE2\x80\x8B", 3); return; }
    if (st->display == D_CONTENTS) { children(p, parent, n, depth + 1); return; }
    int type = B_BLOCK, atomic = 0;
    switch (st->display) {
    case D_INLINE: type = B_INLINE; break; case D_INLINE_BLOCK: atomic = 1; break; case D_FLEX: type = B_FLEX; break; case D_INLINE_FLEX: type = B_FLEX; atomic = 1; break;
    case D_GRID: type = B_GRID; break; case D_INLINE_GRID: type = B_GRID; atomic = 1; break; case D_TABLE: type = B_TABLE; break; case D_INLINE_TABLE: type = B_TABLE; atomic = 1; break;
    case D_ROW_GROUP: case D_HEAD_GROUP: case D_FOOT_GROUP: type = B_TGROUP; break; case D_ROW: type = B_ROW; break; case D_CELL: type = B_CELL; break; case D_CAPTION: type = B_CAPTION; break; case D_COL: case D_COL_GROUP: type = B_COL; break;
    }
    int repl = is_replaced(n);
    if (n->name == N_img && !n->ns && (!n->img || n->img->state != 2) && !len_is(&st->w) && !len_is(&st->h) && attr(n, N_alt) && n->img && n->img->state == 3) repl = 0;     /* a picture that did not load: its text */
    if (repl) { if (type == B_INLINE) atomic = 1; type = B_REPL; }
    if (parent->type == B_FLEX || parent->type == B_GRID) { atomic = 0; if (type == B_INLINE || type == B_CELL || type == B_ROW || type == B_TGROUP || type == B_CAPTION) type = B_BLOCK; }
    Box *b = box_new(p, parent, n, st, type);
    n->box = b;
    b->atomic = (u8)atomic;
    b->marker = st->display == D_LIST_ITEM ? st->list : 0;
    if (type == B_COL) { const char *s = attr(n, attr(n, N_colspan) ? N_colspan : N_start); (void)s; const char *sp = NULL; for (int i = 0; i < n->nattrs; i++) if (!strcmp(name_str(&p->names, n->attrs[i].name), "span")) sp = n->attrs[i].val; b->span_c = (short)(sp ? imin(1000, imax(1, atoi(sp))) : 1); if (st->display == D_COL_GROUP) children(p, b, n, depth + 1); return; }
    if (type == B_CELL) { const char *s = attr(n, N_colspan), *r = attr(n, N_rowspan); b->span_c = (short)(s ? imin(1000, imax(1, atoi(s))) : 1); b->span_r = (short)(r ? (atoi(r) == 0 && *r == '0' ? 10000 : imin(10000, imax(1, atoi(r)))) : 1); }
    if (type == B_REPL) return;
    if (n->name == N_img && !n->ns) { const char *a = attr(n, N_alt); text_box(p, b, n, st, a, (int)strlen(a)); }
    else {
        if (b->marker && st->list_pos == 1 && b->marker >= LS_DECIMAL && b->marker < 20) b->marker = 0;
        if (b->marker >= 20) { text_box(p, b, n, st, b->marker == 20 ? "\xE2\x96\xB8 " : "\xE2\x96\xBE ", 4); b->marker = 0; }
        else if (b->marker && st->list_pos == 1) { text_box(p, b, n, st, b->marker == LS_CIRCLE ? "\xE2\x97\xA6 " : b->marker == LS_SQUARE ? "\xE2\x96\xAA " : "\xE2\x80\xA2 ", 4); b->marker = 0; }
        children(p, b, n, depth + 1);
    }
    fixup(p, b);
}
/* takes the children apart and puts them back, runs of `inside`-kind ones wrapped in anonymous boxes */
static void append(Box *b, Box *c) { c->parent = b; c->next = NULL; if (b->last) b->last->next = c; else b->first = c; b->last = c; }
static void wrap_table(Page *p, Box *b, int want)           /* children of a table (want B_ROW), group (B_ROW) or row (B_CELL) */
{
    Box *c = b->first, *w = NULL;
    b->first = b->last = NULL;
    for (Box *nx; c; c = nx) {
        nx = c->next;
        int ok = c->type == want || (b->type == B_TABLE && (c->type == B_TGROUP || c->type == B_CAPTION || c->type == B_COL));
        if (ok || is_abs(c)) { append(b, c); if (ok) w = NULL; continue; }
        if (ws_only(c)) { if (!w || !w->first) continue; if (!nx || nx->type == want) continue; }
        if (!w) { w = anon_box(p, b, want, want == B_ROW ? D_ROW : D_CELL); w->span_c = w->span_r = 1; append(b, w); }
        append(w, c);
        if (want == B_ROW && (!nx || nx->type == B_ROW || nx->type == B_TGROUP || nx->type == B_CAPTION)) wrap_table(p, w, B_CELL);
    }
    for (Box *k = b->first; k; k = k->next) if (k->anon && k->type == B_CELL) fixup(p, k); else if (k->anon && k->type == B_ROW && k->first && k->first->type != B_CELL) wrap_table(p, k, B_CELL);
}
static void fixup(Page *p, Box *b)
{
    if (b->type == B_TABLE || b->type == B_TGROUP) { wrap_table(p, b, B_ROW); return; }
    if (b->type == B_ROW) { wrap_table(p, b, B_CELL); return; }
    /* cells, rows and groups outside of a table get one */
    int loose = 0, blocky = 0, inl = 0;
    for (Box *c = b->first; c; c = c->next) if (!is_abs(c)) loose |= c->type == B_CELL || c->type == B_ROW || c->type == B_TGROUP || c->type == B_CAPTION || c->type == B_COL;
    if (loose) {
        Box *c = b->first, *w = NULL;
        b->first = b->last = NULL;
        for (Box *nx; c; c = nx) {
            nx = c->next;
            int part = c->type == B_CELL || c->type == B_ROW || c->type == B_TGROUP || c->type == B_CAPTION || c->type == B_COL;
            if (part) { if (!w) { w = anon_box(p, b, B_TABLE, D_TABLE); append(b, w); } append(w, c); }
            else { if (w && ws_text(c)) continue; w = NULL; append(b, c); }
        }
        for (Box *k = b->first; k; k = k->next) if (k->anon && k->type == B_TABLE) wrap_table(p, k, B_ROW);
    }
    if (b->type == B_FLEX || b->type == B_GRID) {
        Box *c = b->first, *w = NULL;
        b->first = b->last = NULL;
        for (Box *nx; c; c = nx) {
            nx = c->next;
            if (c->type == B_TEXT || c->type == B_BR || (c->type == B_INLINE)) {
                if (!w && ws_text(c)) continue;
                if (!w) { w = anon_box(p, b, B_BLOCK, D_BLOCK); append(b, w); w->inl_ctx = 1; w->bfc = 1; }
                append(w, c);
            } else { w = NULL; c->atomic = 0; append(b, c); }
        }
        return;
    }
    for (Box *c = b->first; c; c = c->next) { if (is_blocky(c)) blocky = 1; else if (!is_oof(c)) inl = 1; }
    if (b->type == B_INLINE) { if (!blocky) return; b->type = B_BLOCK; }        /* a block inside of an inline element: that becomes a block */
    if (!blocky) { b->inl_ctx = (u8)inl; if (!inl) for (Box *c = b->first; c; c = c->next) if (!is_oof(c)) b->inl_ctx = 1; return; }
    if (!inl) return;
    Box *c = b->first, *run = NULL, *runlast = NULL;
    b->first = b->last = NULL;
    int real = 0;
    for (Box *nx; ; c = nx) {
        nx = c ? c->next : NULL;
        if (c && !is_blocky(c)) { if (!is_oof(c) && !ws_only(c)) real = 1; c->next = NULL; if (runlast) runlast->next = c; else run = c; runlast = c; continue; }
        if (run) {
            Box *to = b;
            if (real) { to = anon_box(p, b, B_BLOCK, D_BLOCK); to->inl_ctx = 1; append(b, to); }
            for (Box *q = run, *qn; q; q = qn) { qn = q->next; if (real || is_oof(q)) append(to, q); }
            run = runlast = NULL; real = 0;
        }
        if (!c) break;
        append(b, c);
    }
}

/* ==== sizes =========================================================================================== */
typedef struct { Page *p; Bfc *bfc; } L;
static void lay(Page *p, Box *b, float cbw, float cbh, Bfc *bfc, float bx, float by);
static void intrinsic(Page *p, Box *b);
static float side_px(const Len *l, float base) { return l->k == L_AUTO ? 0 : len_px(l, base); }
static void edges(Box *b, float cbw)
{
    const Style *s = b->st;
    float base = cbw > 0 ? cbw : 0;
    for (int i = 0; i < 4; i++) { b->m[i] = side_px(&s->mar[i], base); b->p[i] = fmax2(0, side_px(&s->pad[i], base)); b->b[i] = s->bw[i]; }
    if (b->type == B_TGROUP || b->type == B_ROW) for (int i = 0; i < 4; i++) { b->m[i] = b->p[i] = 0; if (!s->collapse) b->b[i] = 0; }
    if (b->type == B_CELL) for (int i = 0; i < 4; i++) b->m[i] = 0;
    if (b->type == B_TABLE && s->collapse) for (int i = 0; i < 4; i++) b->p[i] = 0;
}
static float hb(const Box *b) { return b->p[1] + b->p[3] + b->b[1] + b->b[3]; }          /* paddings and borders, across */
static float vb(const Box *b) { return b->p[0] + b->p[2] + b->b[0] + b->b[2]; }
/* a width or height property as a border-box size; NAN if it is auto (or a percentage of nothing) */
static float spec(const Style *s, const Len *l, float base, float edge)
{
    if (!len_is(l) || (base < 0 && len_has_pct(l))) return NAN;
    float v = len_px(l, fmax2(0, base));
    if (v < 0) v = 0;
    return s->border_box ? fmax2(v, edge) : v + edge;
}
static float spec_w(Page *p, Box *b, const Len *l, float cbw)
{
    if (l->k == L_MIN || l->k == L_MAX || l->k == L_FIT) { intrinsic(p, b); return l->k == L_MIN ? b->iminw : l->k == L_MAX ? b->imaxw : fmin2(fmax2(b->iminw, cbw - b->m[1] - b->m[3]), b->imaxw); }
    return spec(b->st, l, cbw, hb(b));
}
static float clamp_w(Page *p, Box *b, float w, float cbw)
{
    float x = spec_w(p, b, &b->st->maxw, cbw), n = spec_w(p, b, &b->st->minw, cbw);
    if (!isnan(x) && w > x) w = x;
    if (!isnan(n) && w < n) w = n;
    return fmax2(w, hb(b));
}
static float clamp_h(Box *b, float h, float cbh)
{
    float x = spec(b->st, &b->st->maxh, cbh, vb(b)), n = spec(b->st, &b->st->minh, cbh, vb(b));
    if (!isnan(x) && h > x) h = x;
    if (!isnan(n) && h < n) h = n;
    return fmax2(h, vb(b));
}

/* ---- replaced elements: pictures, form fields ------------------------------------------------------ */
static void natural(Page *p, Box *b, float *w, float *h)     /* the content size without any CSS, 0: none */
{
    Node *n = b->node;
    const Style *s = b->st;
    int asc, desc;
    *w = *h = 0;
    if (n->name == N_img || (n->name == N_input && input_kind(n) == IN_IMAGE)) {
        Image *im = n->img;
        if (im && im->state == 2) { *w = zpx(p, (float)im->w); *h = zpx(p, (float)im->h); }
        else if (!im || im->state != 1) { *w = *h = im ? zpx(p, 16) : 0; }
        return;
    }
    if (n->ns) {
        const char *v = attr(n, name_find(&p->names, "viewbox", 7));
        *w = zpx(p, 300); *h = zpx(p, 150);
        if (v) { float q[4]; int k = 0; while (k < 4 && *v) { while (is_ws((u8)*v) || *v == ',') v++; const char *e; q[k] = (float)parse_double(v, &e); if (e == v) break; v = e; k++; } if (k == 4 && q[2] > 0 && q[3] > 0) { *w = zpx(p, 300); *h = *w * q[3] / q[2]; } }
        return;
    }
    if (n->name == N_canvas) { const char *a = attr(n, N_width), *c = attr(n, N_height); *w = zpx(p, a ? (float)atoi(a) : 300); *h = zpx(p, c ? (float)atoi(c) : 150); return; }
    if (n->name != N_input && n->name != N_textarea && n->name != N_select) { *w = zpx(p, 300); *h = zpx(p, 150); return; }
    font_metrics(p, s, &asc, &desc);
    float lh = (float)(asc + desc);
    if (s->line_k == 1) lh = fmax2(lh, s->line_h * s->font_px); else if (s->line_k == 2) lh = s->line_h;
    static const u16 zero[] = { '0' };
    int cw = text_w(p, s, zero, 1);
    *h = lh;
    if (n->name == N_textarea) {
        const char *c = attr(n, N_cols), *r = attr(n, N_rows);
        int cols = c ? atoi(c) : 20, rows = r ? atoi(r) : 2;
        *w = (float)(imin(500, imax(1, cols)) * cw + 16); *h = lh * (float)imin(200, imax(1, rows));
        return;
    }
    if (n->name == N_select) {
        int best = 0, k = 0, list = 0;
        const char *sz = attr(n, N_size);
        if (attr(n, N_multiple) || (sz && atoi(sz) > 1)) list = sz && atoi(sz) > 1 ? imin(atoi(sz), 50) : 4;
        for (Node *o; k < 400 && (o = select_option(n, k)); k++) { int m; char *t = node_text_content(o, NULL), *u = collapse_ws(&p->mem, t); u16 *q = to_utf16(&p->mem, u, (int)strlen(u), &m); best = imax(best, text_w(p, s, q, m)); wf(&p->mem, q); wf(&p->mem, u); wf(&p->mem, t); }
        *w = (float)best; if (list) *h = lh * (float)list;
        return;
    }
    switch (input_kind(n)) {
    case IN_CHECK: case IN_RADIO: *w = *h = zpx(p, 13); return;
    case IN_RANGE: *w = zpx(p, 130); *h = zpx(p, 16); return;
    case IN_COLOR: *w = zpx(p, 40); *h = lh; return;
    case IN_SUBMIT: case IN_RESET: case IN_BUTTON: case IN_FILE: { int m; const char *t = field_text(n, NULL); u16 *q = to_utf16(&p->mem, t, (int)strlen(t), &m); *w = (float)text_w(p, s, q, m); wf(&p->mem, q); return; }
    }
    const char *sz = attr(n, N_size);
    *w = (float)(imin(500, imax(1, sz ? atoi(sz) : 20)) * cw) * (sz ? 1 : .92f) + 4;
}
static void repl_size(Page *p, Box *b, float cbw, float cbh, float *ow, float *oh)
{
    float nw, nh, ew = hb(b), eh = vb(b);
    natural(p, b, &nw, &nh);
    const Style *s = b->st;
    float w = !isnan(b->fw) ? b->fw : spec_w(p, b, &s->w, cbw), h = !isnan(b->fh) ? b->fh : spec(s, &s->h, cbh, eh);
    if (s->w.k == L_MIN || s->w.k == L_MAX || s->w.k == L_FIT) w = isnan(b->fw) ? NAN : b->fw;
    float r = nw > 0 && nh > 0 && (b->node->name == N_img || b->node->ns || b->node->name == N_canvas || (b->node->img)) ? nw / nh : 0;
    if (s->aspect > 0 && !(r > 0 && b->node->name == N_img && b->node->img && b->node->img->state == 2)) r = s->aspect;
    float maxw = spec(s, &s->maxw, cbw, ew), maxh = spec(s, &s->maxh, cbh, eh);
    if (isnan(w) && isnan(h)) {
        w = nw + ew; h = nh + eh;
        if (r > 0) { if (!nw && s->aspect > 0) h = fmax2(eh, eh); if (!isnan(maxw) && w > maxw) { w = maxw; h = (w - ew) / r + eh; } if (!isnan(maxh) && h > maxh) { h = maxh; w = (h - eh) * r + ew; } }
    } else if (isnan(h)) { w = isnan(b->fw) ? clamp_w(p, b, w, cbw) : w; h = r > 0 ? (w - ew) / r + eh : nh + eh; }
    else if (isnan(w)) { h = clamp_h(b, h, cbh); w = r > 0 ? (h - eh) * r + ew : nw + ew; }
    if (isnan(b->fw)) w = clamp_w(p, b, w, cbw);
    if (isnan(b->fh)) h = clamp_h(b, h, cbh);
    *ow = fmax2(w, ew); *oh = fmax2(h, eh);
}

/* ==== inline content ================================================================================= */
typedef struct { Page *p; Item *it; int n, cap; u16 *t; int tn, tcap; int space; int rtl; int col; } Gather;
static void g_item(Gather *g, int k, Box *b, int n) { GROW(&g->p->mem, g->it, g->n, g->cap); Item *i = &g->it[g->n++]; i->k = (u8)k; i->b = b; i->at = g->tn - (k == I_TEXT || k == I_ATOM || k == I_BR ? n : 0); i->n = n; }
static void g_ch(Gather *g, int c) { GROW(&g->p->mem, g->t, g->tn, g->tcap); g->t[g->tn++] = (u16)c; }
static void gather(Gather *g, Box *b)
{
    if (!stack_ok(&g->p->mem)) return;
    for (Box *c = b->first; c; c = c->next) {
        if (is_float(c)) { g_item(g, I_FLOAT, c, 0); continue; }
        if (is_abs(c)) { g_item(g, I_ABS, c, 0); continue; }
        if (c->type == B_BR) { while (0) {} g_ch(g, 0x2028); g_item(g, I_BR, c, 1); g->space = 1; g->col = 0; continue; }
        if (c->type == B_INLINE) {
            g_item(g, I_OPEN, c, 0);
            int ub = c->st->unicode_bidi;
            if (ub) g_ch(g, ub == 2 ? (c->st->rtl ? 0x202E : 0x202D) : c->st->rtl ? 0x2067 : 0x2066), g_item(g, I_TEXT, c, 1);
            if (ub && c->st->rtl) g->rtl = 1;
            gather(g, c);
            if (ub) g_ch(g, ub == 2 ? 0x202C : 0x2069), g_item(g, I_TEXT, c, 1);
            g_item(g, I_CLOSE, c, 0);
            continue;
        }
        if (c->type != B_TEXT) { g_ch(g, 0xFFFC); g_item(g, I_ATOM, c, 1); g->space = 0; g->col++; continue; }
        int start = g->tn, w = c->st->wspace, keep = w == WS_PRE || w == WS_PRE_WRAP;
        for (int i = 0; i < c->ntxt; i++) {
            int ch = c->txt[i];
            if (!keep && is_ws(ch)) {
                if (ch == '\n' && w == WS_PRE_LINE) { if (g->tn > start && g->t[g->tn - 1] == ' ') g->tn--; g_ch(g, '\n'); g->space = 1; g->col = 0; continue; }
                if (g->space) continue;
                g_ch(g, ' '); g->space = 1; g->col++;
                continue;
            }
            if (ch == '\t') { do { g_ch(g, ' '); g->col++; } while (g->col & 7); g->space = 0; continue; }
            if (ch == '\n') { g_ch(g, '\n'); g->col = 0; g->space = 0; continue; }
            if ((ch >= 0x590 && ch < 0x900) || ch == 0x200F || (ch >= 0xFB1D && ch < 0xFE00) || (ch >= 0xFE70 && ch < 0xFEFF) || (ch >= 0xD802 && ch < 0xD804) || ch == 0xD83A || (ch >= 0x202A && ch <= 0x202E) || (ch >= 0x2066 && ch <= 0x2069)) g->rtl = 1;
            g_ch(g, ch); g->space = 0; g->col++;
        }
        if (g->tn > start) g_item(g, I_TEXT, c, g->tn - start);
    }
}
static void inline_prepare(Page *p, Box *b)
{
    if (b->items) return;
    Gather g;
    memset(&g, 0, sizeof g);
    g.p = p; g.space = 1; g.rtl = b->st->rtl;
    gather(&g, b);
    b->nitems = g.n; b->ntxt = g.tn;
    b->items = aa(&p->la, ((size_t)g.n + 1) * sizeof *b->items);
    if (g.n) memcpy(b->items, g.it, (size_t)g.n * sizeof *g.it);
    b->txt = aa(&p->la, ((size_t)g.tn + 1) * 2);
    if (g.tn) memcpy(b->txt, g.t, (size_t)g.tn * 2);
    p->budget -= g.n + g.tn;
    if (g.rtl && g.tn) {
        b->bidi = 1;
        b->lev = aa(&p->la, (size_t)g.tn + 1);
        u32 *cp = wan(&p->mem, (size_t)g.tn, 4);
        for (int s = 0; s < g.tn; ) {                      /* each paragraph (up to a forced break) for itself */
            int e = s;
            while (e < g.tn && b->txt[e] != '\n' && b->txt[e] != 0x2028) e++;
            for (int i = s; i < e; i++) { u32 c = b->txt[i]; if (c >= 0xD800 && c < 0xDC00 && i + 1 < e && b->txt[i + 1] >= 0xDC00 && b->txt[i + 1] < 0xE000) { cp[i] = 0x10000 + ((c - 0xD800) << 10) + (b->txt[i + 1] - 0xDC00u); cp[++i] = 0xFEFF; } else cp[i] = c; }
            int base = b->st->unicode_bidi == 1 && b->node && b->node->name != N_html && 0 ? 2 : b->st->rtl;
            if (e > s && bidi_levels(cp + s, NULL, e - s, base, b->lev + s) < 0) memset(b->lev + s, 0, (size_t)(e - s));
            if (e < g.tn) b->lev[e] = (u8)b->st->rtl;
            s = e + 1;
        }
        for (int i = 1; i < g.tn; i++) if (cp[i] == 0xFEFF && b->txt[i] >= 0xDC00 && b->txt[i] < 0xE000) b->lev[i] = b->lev[i - 1];
        wf(&p->mem, cp);
    }
    b->ord = 0;
    wf(&p->mem, g.it); wf(&p->mem, g.t);
}
static int cjk(int c) { return (c >= 0x2E80 && c < 0xA4D0) || (c >= 0xAC00 && c < 0xD7A4) || (c >= 0xF900 && c < 0xFB00) || (c >= 0xFF01 && c < 0xFF61) || (c >= 0xD840 && c < 0xD880); }
static int no_start(int c) { return strchr("!),.:;?]}%", c < 128 ? c : 1) != NULL || (c >= 0x3001 && c <= 0x3002) || c == 0x300D || c == 0x300F || c == 0x3011 || c == 0x3015 || c == 0x30FC || c == 0xFF01 || c == 0xFF09 || c == 0xFF0C || c == 0xFF0E || c == 0xFF1F || c == 0x3005 || c == 0x2019 || c == 0x201D; }
static int no_end(int c) { return c == '(' || c == '[' || c == '{' || c == 0x300C || c == 0x300E || c == 0x3010 || c == 0xFF08 || c == 0x2018 || c == 0x201C; }
static int is_alnum16(int c) { return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || c >= 0xC0; }
/* may a line end before character i? (a, z: the styles on both sides) */
static int can_break(const u16 *t, int i, const Style *a, const Style *z)
{
    int l = t[i - 1], r = t[i];
    if (l == '\n' || l == 0x2028) return 1;
    if (r == '\n' || r == 0x2028) return 0;
    int nowrap = a->wspace == WS_NOWRAP || a->wspace == WS_PRE, nowrap2 = z->wspace == WS_NOWRAP || z->wspace == WS_PRE;
    if (l == ' ') return r != ' ' && !nowrap;
    if (r == ' ') return 0;
    if (nowrap && nowrap2) return 0;
    if (l == 0x200B) return 1;
    if (l == 0xFFFC || r == 0xFFFC) return !(l == 0xA0 || r == 0xA0) && !(nowrap || nowrap2) && !no_start(r) && !no_end(l);
    if (nowrap || nowrap2) return 0;
    if (z->wrap_any == 2) return !(r >= 0xDC00 && r < 0xE000);
    if ((l == '-' || l == 0x2010 || l == 0x2013 || l == 0x2014) && is_alnum16(r) && i >= 2 && is_alnum16(t[i - 2])) return 1;
    if (l == 0xAD) return 1;
    if ((cjk(l) || cjk(r)) && !(r >= 0xDC00 && r < 0xE000)) return !no_start(r) && !no_end(l) && l != 0xA0 && r != 0xA0;
    return 0;
}
static float edge_open(const Box *b) { return b->st->rtl ? side_px(&b->st->mar[1], 0) + b->st->bw[1] + side_px(&b->st->pad[1], 0) : side_px(&b->st->mar[3], 0) + b->st->bw[3] + side_px(&b->st->pad[3], 0); }
static float edge_close(const Box *b) { return b->st->rtl ? side_px(&b->st->mar[3], 0) + b->st->bw[3] + side_px(&b->st->pad[3], 0) : side_px(&b->st->mar[1], 0) + b->st->bw[1] + side_px(&b->st->pad[1], 0); }
static const Style *item_style(const Item *i) { return i->b->st; }
/* the end of the unbreakable piece that begins at s; *it: the item s is in (moves to the last one) */
static int unit_end(Box *b, int s, int it)
{
    int i = s, e;
    while (it < b->nitems && (b->items[it].n == 0 || b->items[it].at + b->items[it].n <= s)) it++;
    for (i = s + 1; i < b->ntxt; i++) {
        int pi = it;
        while (it < b->nitems && (b->items[it].n == 0 || b->items[it].at + b->items[it].n <= i)) it++;
        if (it >= b->nitems) break;
        if (can_break(b->txt, i, item_style(&b->items[pi]), item_style(&b->items[it]))) return i;
    }
    e = b->ntxt;
    return e;
}
/* ---- margins around the outside of an atomic box; its layout --------------------------------------------- */
static float shrink(Page *p, Box *b, float avail) { intrinsic(p, b); return fmin2(fmax2(b->iminw, avail), b->imaxw); }
static void lay_atom(Page *p, Box *b, float cbw, float cbh) { lay(p, b, cbw, cbh, NULL, 0, 0); }

/* ---- floats ------------------------------------------------------------------------------------------------ */
static void flt_edges(const Bfc *f, float y, float h, float l, float r, float *ol, float *or_)
{
    *ol = l; *or_ = r;
    for (int i = 0; f && i < f->n; i++) {
        const Flt *q = &f->f[i];
        if (q->h <= 0 || q->y >= y + fmax2(h, 1) || q->y + q->h <= y) continue;
        if (q->side == 1) *ol = fmax2(*ol, q->x + q->w); else *or_ = fmin2(*or_, q->x);
    }
}
static float flt_next(const Bfc *f, float y)                 /* the next bottom edge of a float below y */
{
    float best = 1e9f;
    for (int i = 0; f && i < f->n; i++) { float e = f->f[i].y + f->f[i].h; if (e > y + .01f && e < best) best = e; }
    return best;
}
static float flt_clear(const Bfc *f, int which, float y) { for (int i = 0; f && i < f->n; i++) if (which & f->f[i].side) y = fmax2(y, f->f[i].y + f->f[i].h); return y; }
/* lays out the float b (its containing block's content spans l..r) at y or below; places it relative to its parent box, whose corner is at px, py */
static void flt_place(Page *p, Box *b, Bfc *f, float l, float r, float y, float cbh, float px, float py)
{
    lay_atom(p, b, r - l, cbh);
    float w = b->w + b->m[1] + b->m[3], h = b->h + b->m[0] + b->m[2], a, z;
    for (int i = 0; i < f->n; i++) if (f->f[i].y > y) y = f->f[i].y;            /* not above an earlier float */
    y = flt_clear(f, b->st->clear, y);
    for (int k = 0; k < 2000; k++) { flt_edges(f, y, h, l, r, &a, &z); p->budget -= f->n; if (z - a >= w - .01f || (a <= l && z >= r)) break; float ny = flt_next(f, y); if (ny >= 1e9f) break; y = ny; }
    float x = b->st->flt == 1 ? a : z - w;
    if (f->n >= 20000) return;
    GROW(f->m, f->f, f->n, f->cap);
    Flt *q = &f->f[f->n++];
    q->x = x; q->y = y; q->w = w; q->h = h; q->side = b->st->flt;
    b->x = x + b->m[3] - px; b->y = y + b->m[0] - py;
}

/* ---- lines --------------------------------------------------------------------------------------------------- */
typedef struct { Frag *f; int n, cap; Line *l; int ln, lcap; Mem *m; } Out;
typedef struct { Box *b; int start; u8 first; float shift, x_open; } Open;
static void line_metrics(Page *p, const Style *s, float *asc, float *desc)      /* with the line height's leading */
{
    int a, d;
    font_metrics(p, s, &a, &d);
    float h = (float)(a + d), lh = s->line_k == 0 ? floorf(h * 1.0f + s->font_px * .03f + .5f) : s->line_k == 1 ? s->line_h * s->font_px : s->line_h;
    float half = floorf((lh - h) / 2);
    *asc = (float)a + half; *desc = lh - *asc;
}
static float valign_shift(Page *p, const Style *s, const Style *up)            /* how far the baseline goes down (negative: up) */
{
    int a, d;
    switch (s->valign) {
    case VA_SUB: return up->font_px * .2f; case VA_SUPER: return -up->font_px * .34f;
    case VA_LEN: return -len_px(&s->valign_len, s->line_k == 1 ? s->line_h * s->font_px : s->line_k == 2 ? s->line_h : s->font_px * 1.2f);
    case VA_TTOP: { int a2, d2; font_metrics(p, up, &a, &d); font_metrics(p, s, &a2, &d2); return (float)(a2 - a); }
    case VA_TBOTTOM: { int a2, d2; font_metrics(p, up, &a, &d); font_metrics(p, s, &a2, &d2); return (float)(d - d2); }
    }
    return 0;
}
static void inline_layout(Page *p, Box *b, float cx, float cy, float cw, float cbh, Bfc *bfc, float bx, float by, float *height)
{
    /* cx, cy, cw: the content box inside of b; bx, by: b's corner in the coordinates of the floats */
    inline_prepare(p, b);
    Out o = { NULL, 0, 0, NULL, 0, 0, &p->mem };
    Open op[64];
    int nop = 0, it = 0, pos = 0, forced_end = 0;
    float y = 0, sa, sd;
    const Style *st = b->st;
    line_metrics(p, st, &sa, &sd);
    b->base = NAN;
    int clamp = st->line_clamp >= 1 ? (int)st->line_clamp : 0;
    Bfc own = { NULL, 0, 0, &p->mem };
    if (!bfc) bfc = &own;
    while (pos < b->ntxt || it < b->nitems) {
        if (--p->budget < 0 || o.ln > 100000) break;
        float gl = bx + cx, gr = gl + cw, l, r, gy = by + cy + y;
        float indent = o.ln == 0 ? st->indent : 0, x = indent, trail = 0;
        flt_edges(bfc, gy, sa + sd, gl, gr, &l, &r);
        int ls = pos, li = it, lnop = nop, scan = it, fresh = 1, end = pos, br = NULL != NULL, seen = it;
        /* how much fits */
        while (1) {
            /* floats and positioned boxes that stand here */
            for (; seen < b->nitems && b->items[seen].at <= end && (b->items[seen].n == 0 || b->items[seen].at + b->items[seen].n <= end); seen++) {
                Item *q = &b->items[seen];
                if (q->k == I_FLOAT && !q->b->busy) {
                    Box *f = q->b;
                    f->busy = 1;
                    /* b's items may be deeper in the tree: inline boxes have no corner of their own, so b is the reference for all */
                    lay_atom(p, f, cw, cbh);
                    float need = f->w + f->m[1] + f->m[3];
                    float fy = !fresh && x + need > r - l + .01f ? gy + sa + sd : gy;
                    flt_place(p, f, bfc, gl, gr, fy, cbh, bx, by);
                    flt_edges(bfc, gy, sa + sd, gl, gr, &l, &r);
                } else if (q->k == I_ABS) { int inl = q->b->st->display == D_INLINE; (void)inl; q->b->sx = cx + (l - gl) + x; q->b->sy = cy + y; }
            }
            if (end >= b->ntxt) break;
            int ue = unit_end(b, end, scan), brk = 0;
            float w = 0, sp = 0;
            int k = scan, vis_end = ue;
            if (b->txt[ue - 1] == '\n' || b->txt[ue - 1] == 0x2028) { brk = 1; vis_end--; }
            while (vis_end > end && b->txt[vis_end - 1] == ' ') vis_end--;
            /* its width: text, atoms and the edges of inline boxes inside */
            for (; k < b->nitems && (b->items[k].at < ue || (b->items[k].n == 0 && b->items[k].k == I_CLOSE && b->items[k].at <= ue)); k++) {
                Item *q = &b->items[k];
                if (q->k == I_OPEN && q->at >= end) w += edge_open(q->b);
                else if (q->k == I_CLOSE && q->at > end) w += edge_close(q->b);
                else if (q->k == I_CLOSE && q->at == end && k >= seen && end == ls) w += edge_close(q->b);
                else if (q->k == I_ATOM && q->at >= end && q->at < ue) { lay_atom(p, q->b, cw, cbh); w += q->b->w + q->b->m[1] + q->b->m[3]; }
                else if (q->k == I_TEXT) {
                    int s0 = imax(q->at, end), e0 = imin(q->at + q->n, ue), v = imin(e0, vis_end);
                    if (v > s0) w += (float)text_w(p, q->b->st, b->txt + s0, v - s0);
                    int s1 = imax(s0, vis_end), e1 = e0 - (brk && e0 == ue && b->txt[e0 - 1] == '\n');
                    if (e1 > s1) sp += (float)text_w(p, q->b->st, b->txt + s1, e1 - s1);
                }
                if (q->at + q->n > ue) break;
            }
            if (x + trail + w > r - l + .01f) {
                const Style *us = NULL;
                for (int q = scan; q < b->nitems; q++) if (b->items[q].n && b->items[q].at + b->items[q].n > end) { us = b->items[q].b->st; break; }
                if (!fresh && w > 0) break;                /* the next line takes it */
                if (l > gl || r < gr) {                    /* beside a float: try further down */
                    float ny = flt_next(bfc, gy);
                    if (ny < 1e9f) { y += ny - gy; gy = ny; flt_edges(bfc, gy, sa + sd, gl, gr, &l, &r); if (--p->budget < 0) break; continue; }
                }
                if (us && us->wrap_any && us->wspace != WS_NOWRAP && us->wspace != WS_PRE && vis_end > end + 1) {      /* a word that is too long is cut */
                    int c = end;
                    float cwid = 0;
                    for (int q = scan; q < b->nitems && c < vis_end; q++) {
                        Item *z = &b->items[q];
                        if (z->k != I_TEXT) { if (z->n && z->at + z->n > c) break; continue; }
                        while (c < vis_end && c < z->at + z->n && c >= z->at) { int m = c + 1 < b->ntxt && b->txt[c + 1] >= 0xDC00 && b->txt[c + 1] < 0xE000 ? 2 : 1; float a1 = (float)text_w(p, z->b->st, b->txt + c, m); if (x + trail + cwid + a1 > r - l && c > end) goto cut; cwid += a1; c += m; }
                    }
                cut:
                    if (c > end && c < vis_end) { ue = c; w = cwid; sp = 0; brk = 0; x += trail + w; trail = 0; end = ue; fresh = 0; break; }
                }
            }
            x += trail + w; trail = sp;
            if (w > 0 || ue > end) fresh = 0;
            while (scan < b->nitems && b->items[scan].at + b->items[scan].n <= ue && (b->items[scan].n || b->items[scan].at < ue)) scan++;
            end = ue;
            if (brk) { br = 1; break; }
        }
        for (; seen < b->nitems && b->items[seen].n == 0 && b->items[seen].at <= end && b->items[seen].k != I_OPEN && end < b->ntxt; seen++) {}      /* closings at the line's end */
        /* build the fragments of [ls, end) */
        int f0 = o.n, vend = end;
        if (vend > ls && (b->txt[vend - 1] == '\n' || b->txt[vend - 1] == 0x2028)) vend--;
        int hang = vend;
        while (vend > ls && b->txt[vend - 1] == ' ') vend--;
        { int q = li; while (q < b->nitems && !(b->items[q].n && b->items[q].at + b->items[q].n > imax(ls, vend - 1))) q++; if (q < b->nitems && (item_style(&b->items[q])->wspace == WS_PRE || (item_style(&b->items[q])->wspace == WS_PRE_WRAP && hang > vend))) vend = hang; }
        for (int q = 0; q < lnop; q++) { op[q].start = o.n; op[q].first = 0; }
        float px = 0, asc = sa, desc = sd, top_h = 0, bot_h = 0;
        int quirk_empty = p->quirks ? 0 : 0, content = 0;
        (void)quirk_empty;
        int k = li;
        for (; k < b->nitems; k++) {
            Item *q = &b->items[k];
            if (q->at > end || (q->at == end && q->n) || (q->at == end && end < b->ntxt && q->k == I_OPEN) || (q->at == end && end < b->ntxt && (q->k == I_FLOAT || q->k == I_ABS) && k >= seen)) break;
            const Style *up = nop ? op[nop - 1].b->st : st;
            float shift = nop ? op[nop - 1].shift : 0;
            if (q->k == I_OPEN) {
                if (nop < 64) {
                    Open *w = &op[nop++];
                    w->b = q->b; w->first = 1; w->start = o.n; w->x_open = px;
                    w->shift = shift + valign_shift(p, q->b->st, up);
                    px += edge_open(q->b);
                    float a1, d1;
                    line_metrics(p, q->b->st, &a1, &d1);
                    if (!p->quirks) { asc = fmax2(asc, a1 - w->shift); desc = fmax2(desc, d1 + w->shift); }
                    if (edge_open(q->b) != 0) content = 1;
                }
                continue;
            }
            if (q->k == I_CLOSE) {
                for (int z = nop - 1; z >= 0; z--) if (op[z].b == q->b) {
                    float ec = edge_close(q->b);
                    if (q->b->st->bg || q->b->st->bgimg || q->b->st->grad || hb(q->b) || q->b->st->bw[0] || q->b->st->bw[2] || q->b->st->bw[1] || q->b->st->bw[3] || q->b->st->ols) {
                        GROW(&p->mem, o.f, o.n, o.cap);
                        Frag *f = &o.f[o.n++];
                        memset(f, 0, sizeof *f);
                        f->k = F_INLINE; f->box = q->b; f->st = q->b->st; f->a = op[z].start; f->n = o.n - 1 - op[z].start; f->first = op[z].first; f->last_ = 1; f->y = op[z].shift; f->x = px;
                    }
                    px += ec;
                    if (ec != 0) content = 1;
                    nop = z;
                    break;
                }
                continue;
            }
            if (q->k == I_FLOAT || q->k == I_ABS || q->k == I_BR) { if (q->k == I_BR) { content = 1; if (q->b->st->clear) forced_end |= q->b->st->clear; q->b->x = cx + px; q->b->y = cy + y; } continue; }
            content = 1;
            if (q->k == I_ATOM) {
                Box *a = q->b;
                GROW(&p->mem, o.f, o.n, o.cap);
                Frag *f = &o.f[o.n++];
                memset(f, 0, sizeof *f);
                f->k = F_ATOM; f->box = a; f->st = a->st; f->a = q->at; f->n = 1; f->x = px; f->w = a->w + a->m[1] + a->m[3]; f->h = a->h + a->m[0] + a->m[2]; f->level = b->lev ? b->lev[q->at] : 0;
                float bl = isnan(a->base) || (a->st->ovx != OV_VISIBLE && a->type == B_BLOCK) ? f->h : a->base + a->m[0];
                float s2 = shift + valign_shift(p, a->st, up);
                if (a->st->valign == VA_TOP) { top_h = fmax2(top_h, f->h); f->y = 1e8f; }
                else if (a->st->valign == VA_BOTTOM) { bot_h = fmax2(bot_h, f->h); f->y = 2e8f; }
                else {
                    if (a->st->valign == VA_MIDDLE) bl = f->h / 2 + up->font_px * .26f;
                    else if (a->st->valign == VA_TTOP || a->st->valign == VA_TBOTTOM) { int fa, fd; font_metrics(p, up, &fa, &fd); bl = a->st->valign == VA_TTOP ? (float)fa : f->h - (float)fd; s2 = shift; }
                    f->y = s2 - bl;                        /* top relative to the baseline */
                    asc = fmax2(asc, -f->y); desc = fmax2(desc, f->y + f->h);
                }
                px += f->w;
                continue;
            }
            int s0 = imax(q->at, ls), e0 = imin(q->at + q->n, vend);
            while (s0 < e0) {
                int e1 = e0;
                if (b->lev) { e1 = s0 + 1; while (e1 < e0 && b->lev[e1] == b->lev[s0]) e1++; }
                GROW(&p->mem, o.f, o.n, o.cap);
                Frag *f = &o.f[o.n++];
                memset(f, 0, sizeof *f);
                int fa, fd;
                font_metrics(p, q->b->st, &fa, &fd);
                f->k = F_TEXT; f->box = q->b; f->st = q->b->st; f->a = s0; f->n = e1 - s0; f->x = px; f->w = (float)text_w(p, q->b->st, b->txt + s0, e1 - s0); f->h = (float)(fa + fd); f->y = shift - (float)fa; f->level = b->lev ? b->lev[s0] : 0;
                if (e1 == end && end > ls && b->txt[end - 1] == 0xAD) f->hyphen = 1;
                px += f->w;
                s0 = e1;
            }
            if (q->at + q->n > end) break;                 /* the rest of it is for the next line */
        }
        for (int z = nop - 1; z >= 0; z--) {               /* inline boxes that go on in the next line */
            Box *w = op[z].b;
            if (w->st->bg || w->st->bgimg || w->st->grad || w->st->bw[0] || w->st->bw[2] || w->st->bw[1] || w->st->bw[3] || w->st->ols) {
                GROW(&p->mem, o.f, o.n, o.cap);
                Frag *f = &o.f[o.n++];
                memset(f, 0, sizeof *f);
                f->k = F_INLINE; f->box = w; f->st = w->st; f->a = op[z].start; f->n = o.n - 1 - op[z].start; f->first = op[z].first; f->y = op[z].shift; f->x = px;
            }
        }
        int more = end < b->ntxt || k < b->nitems;
        if (!content && !(vend > ls) && !br) {             /* nothing but floats, or an empty element */
            it = imax(k, seen); pos = end;
            if (k <= li && end == ls && more) { it = li + 1; if (pos < b->ntxt && it >= b->nitems) break; }
            o.n = f0;
            continue;
        }
        float h = fmax2(asc + desc, fmax2(top_h, bot_h));
        /* the order from left to right */
        if (b->lev && o.n > f0) {
            int nf = 0, *ix = wan(&p->mem, (size_t)(o.n - f0), sizeof(int)), *ord = wan(&p->mem, (size_t)(o.n - f0), sizeof(int));
            u8 *lv = wa(&p->mem, (size_t)(o.n - f0));
            for (int i = f0; i < o.n; i++) if (o.f[i].k != F_INLINE) { ix[nf] = i; lv[nf++] = o.f[i].level; }
            bidi_reorder(lv, nf, ord);
            float vx = nf ? 1e9f : 0;
            for (int i = 0; i < nf; i++) vx = fmin2(vx, o.f[ix[i]].x);
            for (int i = 0; i < nf; i++) { Frag *f = &o.f[ix[ord[i]]]; f->x = vx; vx += f->w; }
            wf(&p->mem, ix); wf(&p->mem, ord); wf(&p->mem, lv);
        }
        float free_ = r - l - indent - px, dx = (l - gl) + (st->rtl ? 0 : indent);
        int al = st->align & 7, lastl = !more || br;
        if (al == AL_START) al = st->rtl ? AL_RIGHT : AL_LEFT;
        if (al == AL_END) al = st->rtl ? AL_LEFT : AL_RIGHT;
        if (al == AL_JUSTIFY && lastl) al = st->rtl ? AL_RIGHT : AL_LEFT;
        if (free_ > 0) {
            if (al == AL_RIGHT) dx += free_; else if (al == AL_CENTER) dx += floorf(free_ / 2);
            else if (al == AL_JUSTIFY && !b->lev) {        /* the blanks grow; a fragment is cut at each of them */
                int gaps = 0;
                for (int i = ls; i < vend; i++) gaps += b->txt[i] == ' ';
                if (gaps && gaps < 2000) {
                    float add = free_ / (float)gaps, acc = 0;
                    int n0 = o.n, base = o.n;
                    for (int i = f0; i < n0; i++) {
                        Frag f = o.f[i];
                        int nw = o.n - base;
                        if (f.k == F_INLINE) { f.hyphen = 0; f.x += acc; int a2 = 0, z2 = 0; (void)a2; (void)z2; GROW(&p->mem, o.f, o.n, o.cap); o.f[o.n++] = f; (void)nw; continue; }
                        if (f.k != F_TEXT) { f.x += acc; GROW(&p->mem, o.f, o.n, o.cap); o.f[o.n++] = f; continue; }
                        int s1 = f.a;
                        float fx = f.x + acc;
                        for (int c = f.a; c < f.a + f.n; c++) if (b->txt[c] == ' ' || c == f.a + f.n - 1) {
                            Frag g = f;
                            g.a = s1; g.n = c + 1 - s1; g.x = fx; g.w = (float)text_w(p, f.st, b->txt + s1, g.n);
                            if (b->txt[c] == ' ') { g.w += add; acc += add; }
                            fx += g.w; s1 = c + 1;
                            GROW(&p->mem, o.f, o.n, o.cap); o.f[o.n++] = g;
                        }
                    }
                    /* the inline boxes point to fragments by number: find them again by their text */
                    for (int i = base; i < o.n; i++) if (o.f[i].k == F_INLINE) {
                        int oa = o.f[i].a, on = o.f[i].n, ta = -1, tz = -1, na = -1, nz = -1;
                        for (int q = oa; q < oa + on && q < n0; q++) if (o.f[q].k != F_INLINE) { if (ta < 0) ta = o.f[q].a; tz = o.f[q].a + o.f[q].n; }
                        for (int q = base; q < o.n; q++) if (o.f[q].k != F_INLINE && ta >= 0 && o.f[q].a >= ta && o.f[q].a + o.f[q].n <= tz) { if (na < 0) na = q; nz = q + 1; }
                        o.f[i].a = na < 0 ? 0 : na - base + f0; o.f[i].n = na < 0 ? 0 : nz - na;
                    }
                    memmove(o.f + f0, o.f + base, (size_t)(o.n - base) * sizeof *o.f);
                    o.n = f0 + o.n - base;
                }
            }
        }
        if (h < 0) h = 0;
        for (int i = f0; i < o.n; i++) {
            Frag *f = &o.f[i];
            if (f->k == F_INLINE) {
                float x0 = 1e9f, x1 = -1e9f;
                for (int q = f->a; q < f->a + f->n && q < o.n; q++) if (o.f[q].k != F_INLINE) { x0 = fmin2(x0, o.f[q].x); x1 = fmax2(x1, o.f[q].x + o.f[q].w); }      /* (these already have dx: they come first) */
                int fa, fd;
                const Style *s = f->st;
                font_metrics(p, s, &fa, &fd);
                if (x1 < x0) { x0 = x1 = f->x + dx + cx; }
                if (f->first) x0 -= side_px(&s->pad[3], 0) + s->bw[3];
                if (f->last_) x1 += side_px(&s->pad[1], 0) + s->bw[1];
                f->x = x0; f->w = x1 - x0;
                f->y = cy + y + asc + f->y - (float)fa - side_px(&s->pad[0], 0) - s->bw[0];
                f->h = (float)(fa + fd) + side_px(&s->pad[0], 0) + side_px(&s->pad[2], 0) + s->bw[0] + s->bw[2];
                continue;
            }
            f->x += dx + cx;
            if (f->k == F_ATOM && f->y >= 1e8f) f->y = f->y < 1.5e8f ? cy + y : cy + y + h - f->h;
            else f->y += cy + y + asc;
            f->y = floorf(f->y + .5f);
            if (f->k == F_ATOM) { f->box->x = f->x + f->box->m[3]; f->box->y = f->y + f->box->m[0]; }
        }
        GROW(&p->mem, o.l, o.ln, o.lcap);
        Line *ln = &o.l[o.ln++];
        ln->y = cy + y; ln->h = h; ln->base = cy + y + asc; ln->f0 = f0; ln->nf = o.n - f0; ln->x0 = cx + dx; ln->x1 = cx + dx + px;
        if (isnan(b->base)) b->base = ln->base;
        y += h;
        if (forced_end) { y = fmax2(y, flt_clear(bfc, forced_end, by + cy + y) - by - cy); forced_end = 0; }
        if (clamp && o.ln >= clamp) break;
        int no = it;
        it = imax(k, li); pos = end;
        if (pos == ls && it == no) { it++; if (pos < b->ntxt && it >= b->nitems) break; }
    }
    for (int i = 0; i < b->nitems; i++) if (b->items[i].k == I_FLOAT) b->items[i].b->busy = 0;
    b->nfr = o.n; b->nln = o.ln;
    b->fr = aa(&p->la, ((size_t)o.n + 1) * sizeof(Frag)); if (o.n) memcpy(b->fr, o.f, (size_t)o.n * sizeof(Frag));
    b->ln = aa(&p->la, ((size_t)o.ln + 1) * sizeof(Line)); if (o.ln) memcpy(b->ln, o.l, (size_t)o.ln * sizeof(Line));
    wf(&p->mem, o.f); wf(&p->mem, o.l); wf(&p->mem, own.f);
    *height = y;
}
static void inline_intrinsic(Page *p, Box *b, float *mn, float *mx)
{
    inline_prepare(p, b);
    float line = b->st->indent, best = 0, small = 0, fl = 0, trail = 0;
    int pos = 0, it = 0;
    for (int i = 0; i < b->nitems; i++) if (b->items[i].k == I_FLOAT) { Box *f = b->items[i].b; edges(f, 0); intrinsic(p, f); float m = f->m[1] + f->m[3]; small = fmax2(small, f->iminw + m); fl += f->imaxw + m; }
    while (pos < b->ntxt && --p->budget > 0) {
        int e = unit_end(b, pos, it), v = e, brk = b->txt[e - 1] == '\n' || b->txt[e - 1] == 0x2028;
        if (brk) v--;
        while (v > pos && b->txt[v - 1] == ' ') v--;
        float w = 0, sp = 0;
        const Style *us = b->st;
        while (it < b->nitems && b->items[it].n && b->items[it].at + b->items[it].n <= pos) it++;
        for (int k = it; k < b->nitems && b->items[k].at <= e; k++) {
            Item *q = &b->items[k];
            if (q->k == I_OPEN && q->at >= pos && q->at < e) w += edge_open(q->b);
            else if (q->k == I_CLOSE && q->at > pos) w += edge_close(q->b);
            else if (q->k == I_ATOM && q->at >= pos && q->at < e) { edges(q->b, 0); intrinsic(p, q->b); float m = q->b->m[1] + q->b->m[3]; w += q->b->imaxw + m; small = fmax2(small, q->b->iminw + m); us = NULL; }
            else if (q->k == I_TEXT) { int s0 = imax(q->at, pos), e0 = imin(q->at + q->n, v); if (e0 > s0) { w += (float)text_w(p, q->b->st, b->txt + s0, e0 - s0); if (us) us = q->b->st; } s0 = imax(q->at, v); e0 = imin(q->at + q->n, e) - brk; if (e0 > s0) sp += (float)text_w(p, q->b->st, b->txt + s0, e0 - s0); }
        }
        while (it < b->nitems && b->items[it].at + b->items[it].n <= e && b->items[it].at < e) it++;
        line += trail + w; trail = sp;
        if (us && !(us->wrap_any == 2)) small = fmax2(small, w);
        best = fmax2(best, line);
        if (brk) { line = trail = 0; }
        pos = e;
    }
    *mx = best + fl; *mn = fmin2(small, *mx);
}

/* ==== tables: the grid ================================================================================== */
typedef struct { int rows, cols; Box **cell; Box **row; float *cmin, *cmax, *cw, *rh; float *pct; u8 *fixed; } Tab;     /* cell[r * cols + c]: the cell that covers this place */
static int tab_rows(Box *t, Box **out, int max)
{
    int n = 0;
    for (int pass = 0; pass < 3; pass++) for (Box *c = t->first; c; c = c->next) {
        int d = c->type == B_TGROUP ? (c->st->display == D_HEAD_GROUP ? 0 : c->st->display == D_FOOT_GROUP ? 2 : 1) : 1;
        if (d != pass || is_abs(c)) continue;
        if (c->type == B_ROW) { if (n < max && out) out[n] = c; n++; }
        else if (c->type == B_TGROUP) for (Box *r = c->first; r; r = r->next) if (r->type == B_ROW) { if (n < max && out) out[n] = r; n++; }
    }
    return n;
}
static Tab *tab_make(Page *p, Box *t)
{
    if (t->items) return (Tab *)(void *)t->items;            /* kept with the box */
    Tab *g = aa(&p->la, sizeof *g);
    t->items = (Item *)(void *)g;
    g->rows = imin(20000, tab_rows(t, NULL, 0));
    g->row = aa(&p->la, ((size_t)g->rows + 1) * sizeof(Box *));
    tab_rows(t, g->row, g->rows);
    /* the number of columns */
    int cols = 0;
    for (Box *c = t->first; c; c = c->next) if (c->type == B_COL) { int n = 0; for (Box *k = c->first; k; k = k->next) n += k->span_c; cols += n ? n : c->span_c; }
    if (cols > 1000) cols = 1000;
    int occ_n = 1001, *occ = wan(&p->mem, (size_t)occ_n, sizeof(int));                 /* rows a cell above still covers */
    for (int pass = 0; pass < 2; pass++) {
        memset(occ, 0, (size_t)occ_n * sizeof(int));
        for (int r = 0; r < g->rows; r++) {
            int c = 0;
            for (Box *k = g->row[r]->first; k; k = k->next) {
                if (k->type != B_CELL || is_abs(k)) continue;
                while (c < 1000 && occ[c] > 0) c++;
                if (c >= 1000) { k->col = -1; continue; }
                int sc = imin(k->span_c, 1000 - c), sr = imin(k->span_r, g->rows - r);
                k->col = c; k->row = r; k->span_c = (short)sc; k->span_r = (short)sr;
                for (int i = c; i < c + sc; i++) { if (sr > occ[i]) occ[i] = sr; if (pass) for (int q = r; q < r + sr; q++) if (!g->cell[q * g->cols + i]) g->cell[q * g->cols + i] = k; p->budget -= pass ? sr : 1; }
                c += sc;
                if (c > cols) cols = c;
            }
            for (int i = 0; i < 1000; i++) if (occ[i]) occ[i]--;
        }
        if (!pass) {
            if (!cols) cols = 1;
            if ((s64)cols * g->rows > 4000000) g->rows = 4000000 / cols;
            g->cols = cols;
            g->cell = aa(&p->la, (size_t)cols * (size_t)(g->rows + 1) * sizeof(Box *));
        }
    }
    wf(&p->mem, occ);
    g->cmin = aa(&p->la, (size_t)cols * 4); g->cmax = aa(&p->la, (size_t)cols * 4); g->cw = aa(&p->la, (size_t)cols * 4); g->pct = aa(&p->la, (size_t)cols * 4); g->fixed = aa(&p->la, (size_t)cols);
    g->rh = aa(&p->la, ((size_t)g->rows + 1) * 4);
    /* collapsed borders: of two neighbours only the thicker one is drawn */
    if (t->st->collapse) for (int r = 0; r < g->rows; r++) for (int c = 0; c < cols; c++) {
        Box *k = g->cell[r * cols + c];
        if (!k || k->row != r || k->col != c) continue;
        Style *s = aa(&p->la, sizeof *s);
        *s = *k->st; k->st = s;
        Box *up = r ? g->cell[(r - 1) * cols + c] : NULL, *le = c ? g->cell[r * cols + c - 1] : NULL;
        if (up && up != k) { if (up->st->bw[2] >= s->bw[0]) s->bw[0] = 0; else up->st->bw[2] = 0; }
        if (le && le != k) { if (le->st->bw[1] >= s->bw[3]) s->bw[3] = 0; else le->st->bw[1] = 0; }
        if (!r && t->st->bw[0] >= s->bw[0] && t->st->bw[0] > 0) s->bw[0] = 0;
        if (!c && t->st->bw[3] >= s->bw[3] && t->st->bw[3] > 0) s->bw[3] = 0;
        if (r + k->span_r >= g->rows && t->st->bw[2] >= s->bw[2] && t->st->bw[2] > 0) s->bw[2] = 0;
        if (c + k->span_c >= cols && t->st->bw[1] >= s->bw[1] && t->st->bw[1] > 0) s->bw[1] = 0;
    }
    /* column widths from <col> and the cells */
    int at = 0;
    for (Box *c = t->first; c; c = c->next) if (c->type == B_COL) {
        Box *k = c->first ? c->first : c;
        for (; k; k = k == c ? NULL : k->next) for (int i = 0; i < k->span_c && at < cols; i++, at++) { const Len *w = &k->st->w; if (len_is(w)) { if (len_has_pct(w)) g->pct[at] = w->pct; else { g->cmin[at] = g->cmax[at] = len_px(w, 0); g->fixed[at] = 1; } } }
    }
    for (int pass = 0; pass < 2; pass++) for (int r = 0; r < g->rows; r++) for (int c = 0; c < cols; c++) {
        Box *k = g->cell[r * cols + c];
        if (!k || k->row != r || k->col != c || (k->span_c > 1) != pass) continue;
        edges(k, 0);
        intrinsic(p, k);
        float mn = k->iminw, mx = k->imaxw;
        const Len *w = &k->st->w;
        int fixed = len_is(w) && !len_has_pct(w);
        if (!pass) {
            if (fixed) { mx = fmax2(mn, spec(k->st, w, 0, hb(k))); if (!g->fixed[c]) g->cmax[c] = 0; g->fixed[c] = 1; }
            if (len_is(w) && len_has_pct(w)) g->pct[c] = fmax2(g->pct[c], w->k == L_LEN ? w->pct : 0);
            g->cmin[c] = fmax2(g->cmin[c], mn);
            if (fixed || !g->fixed[c]) g->cmax[c] = fmax2(g->cmax[c], mx);
            g->cmax[c] = fmax2(g->cmax[c], g->cmin[c]);
        } else {                                           /* over several columns: what is missing goes to all of them */
            float smn = 0, smx = 0, gap = t->st->collapse ? 0 : t->st->spacing_x * (float)(k->span_c - 1);
            for (int i = c; i < c + k->span_c; i++) { smn += g->cmin[i]; smx += g->cmax[i]; }
            mn -= gap; mx -= gap;
            if (fixed) mx = fmax2(mn, spec(k->st, w, 0, hb(k)) - gap);
            for (int i = c; i < c + k->span_c; i++) {
                float sh = smx > 0 ? g->cmax[i] / smx : 1 / (float)k->span_c;
                if (mn > smn) g->cmin[i] += (mn - smn) * sh;
                if (mx > smx) g->cmax[i] += (mx - smx) * sh;
                g->cmax[i] = fmax2(g->cmax[i], g->cmin[i]);
            }
            p->budget -= k->span_c;
        }
    }
    return g;
}
static float tab_spacing(Box *t, Tab *g) { return t->st->collapse ? 0 : t->st->spacing_x * (float)(g->cols + 1); }

/* ==== grid: where the items go ============================================================================== */
typedef struct { Box *b; int c0, c1, r0, r1; } GItem;
typedef struct { GItem *it; int n, cols, rows; } Grid;
static Grid *grid_place(Page *p, Box *b, float cw)
{
    const Style *s = b->st;
    Grid *g = aa(&p->la, sizeof *g);
    int n = 0;
    for (Box *c = b->first; c; c = c->next) n += !is_abs(c);
    g->it = aa(&p->la, ((size_t)n + 1) * sizeof(GItem));
    int cols = s->cols ? s->cols->n : 0;
    if (s->cols && s->cols->auto_rep_at >= 0 && s->cols->auto_rep_n) {        /* repeat(auto-fill, ...): as many as fit */
        float one = 0, rest = 0, gap = len_px(&s->gap_c, cw);
        for (int i = 0; i < s->cols->n; i++) { const Track *t = &s->cols->t[i]; float v = t->mk == 0 ? len_px(&t->min, cw) : t->k == 0 ? len_px(&t->len, cw) : 0; if (i >= s->cols->auto_rep_at && i < s->cols->auto_rep_at + s->cols->auto_rep_n) one += v + gap; else rest += v + gap; }
        int k = one > 1 ? (int)((cw + gap - rest) / one) : 1;
        if (k < 1) k = 1;
        if (k > 200) k = 200;
        if (s->cols->auto_fit) { int need = (n + s->cols->auto_rep_n - 1) / s->cols->auto_rep_n; k = imin(k, imax(1, need)); }
        cols += (k - 1) * s->cols->auto_rep_n;
    }
    int rows = s->rows ? s->rows->n : 0;
    if (s->areas) for (int i = 0; i < s->areas->n; i++) { cols = imax(cols, s->areas->a[i].c1); rows = imax(rows, s->areas->a[i].r1); }
    if (cols < 1) cols = 1;
    if (cols > 400) cols = 400;
    int k = 0;
    for (Box *c = b->first; c; c = c->next) {
        if (is_abs(c)) continue;
        GItem *q = &g->it[k++];
        const Style *t = c->st;
        q->b = c; q->c0 = q->r0 = -1;
        int span_c = 1, span_r = 1, found = 0;
        if (t->garea && s->areas) for (int i = 0; i < s->areas->n; i++) if (s->areas->a[i].name == t->garea) { q->c0 = s->areas->a[i].c0; q->c1 = s->areas->a[i].c1; q->r0 = s->areas->a[i].r0; q->r1 = s->areas->a[i].r1; found = 1; }
        if (!found) {
            for (int ax = 0; ax < 2; ax++) {
                int a = ax ? t->gr0 : t->gc0, z = ax ? t->gr1 : t->gc1, cnt = ax ? rows : cols, sp = 1, st = -1, en = -1;
                if (a > 500) { sp = a - 1000; a = 0; }
                if (z > 500) { sp = z - 1000; z = 0; }
                if (a < 0) a = imax(1, cnt + 2 + a);
                if (z < 0) z = imax(1, cnt + 2 + z);
                if (a && z) { if (a > z) { int q2 = a; a = z; z = q2; } st = a - 1; en = imax(a, z - 1); if (en <= st) en = st + 1; }
                else if (a) { st = a - 1; en = st + sp; } else if (z) { en = z - 1; st = imax(0, en - sp); if (en <= st) en = st + 1; }
                if (st > 600) { st = 600; en = 601; }
                if (en > 1000) en = 1000;
                if (ax) { q->r0 = st; q->r1 = en; span_r = imin(sp, 500); } else { q->c0 = st; q->c1 = en; span_c = imin(sp, 400); }
            }
        }
        if (q->c0 >= 0) { cols = imax(cols, q->c1); } else { q->c1 = span_c; cols = imax(cols, span_c); }
        if (q->r0 < 0) q->r1 = span_r; else rows = imax(rows, q->r1);
    }
    g->n = k; g->cols = imin(cols, 1000);
    cols = g->cols;
    /* the others: the next free place, row by row (or column by column) */
    int cap = rows + n * 2 + 8;
    for (int i = 0; i < k; i++) cap += g->it[i].r0 < 0 ? g->it[i].r1 : 0;
    if (cap > 8000) cap = 8000;
    u8 *used = wan(&p->mem, (size_t)cap, (size_t)cols);
#define USED(r, c) used[(size_t)(r) * (size_t)cols + (size_t)(c)]
    for (int pass = 0; pass < 2; pass++) {
        int cr = 0, cc = 0;
        for (int i = 0; i < k; i++) {
            GItem *q = &g->it[i];
            int fix = q->c0 >= 0 && q->r0 >= 0;
            if (fix == pass) continue;
            if (!fix) {
                int sc = q->c0 >= 0 ? q->c1 - q->c0 : q->c1, sr = q->r0 >= 0 ? q->r1 - q->r0 : q->r1, r = q->r0 >= 0 ? q->r0 : cr, c = q->c0 >= 0 ? q->c0 : q->r0 >= 0 ? 0 : cc, ok = 0;
                if (s->gflow && q->r0 < 0 && q->c0 < 0) {  /* columns first: only with a fixed number of rows */
                    int nr = imax(1, rows);
                    r = i % nr; c = i / nr; if (c >= cols) { c = cols - 1; r = cap - 1; }
                    ok = 1;
                }
                for (int guard = 0; !ok && guard < 400000; guard++) {
                    if (q->c0 < 0 && c + sc > cols) { c = 0; r++; if (q->r0 >= 0) { r = q->r0; break; } }
                    if (r + sr > cap) break;
                    ok = 1;
                    for (int y = r; y < r + sr && ok; y++) for (int x = c; x < c + sc && x < cols; x++) if (USED(y, x)) { ok = 0; break; }
                    p->budget -= sr * sc;
                    if (ok || p->budget < 0) break;
                    if (q->c0 >= 0) r++; else c++;
                }
                r = imin(r, cap - 1);
                q->r0 = r; q->r1 = imin(cap, r + sr); q->c0 = c; q->c1 = imin(cols, c + sc);
                if (q->c1 <= q->c0) { q->c0 = imax(0, cols - 1); q->c1 = cols; }
                cr = r; cc = q->c1;
            }
            if (q->r0 >= cap) { q->r0 = cap - 1; q->r1 = cap; }
            for (int y = q->r0; y < q->r1 && y < cap; y++) for (int x = q->c0; x < q->c1 && x < cols; x++) USED(y, x) = 1;
            rows = imax(rows, imin(q->r1, cap));
        }
    }
#undef USED
    wf(&p->mem, used);
    g->rows = imax(rows, 1);
    return g;
}
static const Track *track_of(const Tracks *t, const Tracks *aut, int i, int total)
{
    static const Track au = { 2, 2, 0, 0, { L_LEN, 0, 0, NULL }, { L_LEN, 0, 0, NULL }, 0 };
    if (t) {
        int n = t->n;
        if (t->auto_rep_at >= 0 && t->auto_rep_n) {
            int extra = imax(0, total - n);
            extra -= extra % t->auto_rep_n;
            if (i >= t->auto_rep_at + t->auto_rep_n) { if (i < t->auto_rep_at + t->auto_rep_n + extra) i = t->auto_rep_at + (i - t->auto_rep_at) % t->auto_rep_n; else i -= extra; }
        }
        if (i < n) return &t->t[i];
        i -= n;
    }
    return aut && aut->n ? &aut->t[i % aut->n] : &au;
}

/* ==== intrinsic widths ========================================================================================= */
static void intrinsic(Page *p, Box *b)
{
    if (b->has_intr) return;
    b->has_intr = 1;
    if (--p->budget < 0 || !stack_ok(&p->mem)) return;
    const Style *s = b->st;
    float mn = 0, mx = 0, keep[4];
    memcpy(keep, b->m, sizeof keep);
    edges(b, 0);
    float e = hb(b);
    if (b->type == B_REPL) { float h, fw = b->fw; b->fw = NAN; repl_size(p, b, -1, -1, &mx, &h); b->fw = fw; mn = mx; if (len_has_pct(&s->w) || len_has_pct(&s->maxw)) mn = e; b->iminw = mn; b->imaxw = mx; return; }
    if (b->type == B_TABLE) {
        Tab *g = tab_make(p, b);
        for (int i = 0; i < g->cols; i++) { mn += g->cmin[i]; mx += g->cmax[i]; }
        float sp = tab_spacing(b, g);
        mn += sp; mx += sp;
        for (Box *c = b->first; c; c = c->next) if (c->type == B_CAPTION) { edges(c, 0); intrinsic(p, c); mn = fmax2(mn, c->iminw - e); mx = fmax2(mx, mn); }
    } else if (b->inl_ctx) inline_intrinsic(p, b, &mn, &mx);
    else if (b->type == B_FLEX) {
        int row = s->fdir < 2, n = 0;
        for (Box *c = b->first; c; c = c->next) {
            if (is_abs(c)) continue;
            edges(c, 0); intrinsic(p, c);
            float m = c->m[1] + c->m[3], bs = c->st->basis.k == L_LEN && !len_has_pct(&c->st->basis) && row ? spec(c->st, &c->st->basis, 0, hb(c)) : NAN, cm = c->imaxw, cn = c->iminw;
            if (!isnan(bs) && bs > cm && !c->st->grow) cm = bs;
            if (row) { mx += cm + m; if (s->fwrap) mn = fmax2(mn, cn + m); else mn += cn + m; } else { mx = fmax2(mx, cm + m); mn = fmax2(mn, cn + m); }
            n++;
        }
        if (row && n > 1) { float g = len_px(&s->gap_c, 0) * (float)(n - 1); mx += g; if (!s->fwrap) mn += g; }
    } else if (b->type == B_GRID) {
        Grid *g = grid_place(p, b, 0);
        float *a = wan(&p->mem, (size_t)g->cols, 8), *z = a + g->cols;
        for (int i = 0; i < g->n; i++) { Box *c = g->it[i].b; edges(c, 0); intrinsic(p, c); float m = c->m[1] + c->m[3]; int sp = imax(1, g->it[i].c1 - g->it[i].c0); for (int k = g->it[i].c0; k < g->it[i].c1 && k < g->cols; k++) { a[k] = fmax2(a[k], (c->iminw + m) / (float)sp); z[k] = fmax2(z[k], (c->imaxw + m) / (float)sp); } }
        for (int i = 0; i < g->cols; i++) { const Track *t = track_of(s->cols, s->acols, i, g->cols); if (t->k == 0 && !len_has_pct(&t->len)) a[i] = z[i] = len_px(&t->len, 0); mn += a[i]; mx += z[i]; }
        mn += len_px(&s->gap_c, 0) * (float)(g->cols - 1); mx += len_px(&s->gap_c, 0) * (float)(g->cols - 1);
        wf(&p->mem, a);
    } else {
        float fl = 0;
        for (Box *c = b->first; c; c = c->next) {
            if (is_abs(c) || c->type == B_COL) continue;
            edges(c, 0); intrinsic(p, c);
            float m = c->m[1] + c->m[3];
            mn = fmax2(mn, c->iminw + m);
            if (is_float(c)) { fl += c->imaxw + m; mx = fmax2(mx, fl); } else { if (c->st->clear) fl = 0; mx = fmax2(mx, c->imaxw + m + (c->bfc ? fl : 0)); }
        }
    }
    mn += e; mx = fmax2(mx + e, mn);
    if (b->type != B_CELL && b->type != B_TABLE) { float w = spec(s, &s->w, -1, e); if (!isnan(w)) mn = mx = w; }
    if (b->type == B_TABLE) { float w = spec(s, &s->w, -1, e); if (!isnan(w)) { mn = fmax2(mn, w); mx = mn; } }
    float hi = spec(s, &s->maxw, -1, e), lo = spec(s, &s->minw, -1, e);
    if (!isnan(hi)) { mn = fmin2(mn, hi); mx = fmin2(mx, hi); }
    if (!isnan(lo)) { mn = fmax2(mn, lo); mx = fmax2(mx, lo); }
    if (s->ovx != OV_VISIBLE && 0) mn = e;
    b->iminw = ceilf(mn); b->imaxw = ceilf(mx);
    memcpy(b->m, keep, sizeof keep);
}

/* ==== blocks ======================================================================================================== */
static int makes_bfc(const Box *b)
{
    const Style *s = b->st;
    return b->bfc || b->is_root || b->atomic || is_oof(b) || b->type == B_FLEX || b->type == B_GRID || b->type == B_TABLE || b->type == B_CELL || b->type == B_CAPTION || b->type == B_REPL || (s->ovx != OV_VISIBLE && s->ovx != OV_CLIP) || s->display == D_FLOW_ROOT || s->line_clamp || (b->parent && (b->parent->type == B_FLEX || b->parent->type == B_GRID));
}
static int top_open(const Box *b) { return b->type == B_BLOCK && !makes_bfc(b) && b->p[0] == 0 && b->b[0] == 0; }
/* the margins that collapse at the top of b (b's edges are known) */
static void collect_top(Page *p, Box *b, float cbw)
{
    b->mtp = fmax2(0, b->m[0]); b->mtn = fmin2(0, b->m[0]);
    if (!top_open(b) || b->inl_ctx || !stack_ok(&p->mem)) return;
    for (Box *c = b->first; c; c = c->next) {
        if (is_oof(c)) continue;
        if (c->st->clear) return;
        edges(c, cbw);
        collect_top(p, c, cbw);
        b->mtp = fmax2(b->mtp, c->mtp); b->mtn = fmin2(b->mtn, c->mtn);
        /* an empty block lets the next one through as well */
        if (c->first || c->type != B_BLOCK || makes_bfc(c) || vb(c) > 0 || len_is(&c->st->h) || len_is(&c->st->minh) || c->marker) return;
        b->mtp = fmax2(b->mtp, c->m[2]); b->mtn = fmin2(b->mtn, c->m[2]);
        p->budget--;
    }
}
static void block_children(Page *p, Box *b, float cx, float cy, float cw, float cbh, Bfc *bfc, float bx, float by, float *height)
{
    float y = 0, mp = 0, mn = 0;
    int first = top_open(b), any = 0;
    b->base = NAN;
    b->mbp = b->mbn = 0;
    for (Box *c = b->first; c; c = c->next) {
        if (--p->budget < 0) break;
        if (is_abs(c)) { c->sx = cx; c->sy = cy + y + (first && !any ? 0 : mp + mn); continue; }
        if (is_float(c)) { float fy = by + cy + y + (first && !any ? 0 : mp + mn); flt_place(p, c, bfc, bx + cx, bx + cx + cw, fy, cbh, bx, by); continue; }
        if (c->type == B_TEXT || c->type == B_INLINE || c->type == B_BR || c->type == B_COL) continue;
        edges(c, cw);
        collect_top(p, c, cw);
        float cy0;
        if (first && !any) cy0 = y;                        /* its margin went to our own top */
        else cy0 = y + fmax2(mp, c->mtp) + fmin2(mn, c->mtn);
        if (c->st->clear) { float cl = flt_clear(bfc, c->st->clear, -1e9f) - by - cy; if (cl > cy0) { cy0 = cl; } }
        int bf = makes_bfc(c);
        float x = c->m[3], fw = c->fw;
        if (bf && bfc->n && c->type != B_CELL) {           /* it stands beside the floats, not under them */
            float l, r, gl = bx + cx, gr = gl + cw, sw = spec_w(p, c, &c->st->w, cw), gy = by + cy + cy0;
            for (int k = 0; k < 1000; k++) {
                flt_edges(bfc, gy, 1, gl, gr, &l, &r);
                float need = !isnan(sw) ? sw + (c->type == B_TABLE ? 0 : 0) : (intrinsic(p, c), c->iminw);
                if (r - l >= need - .01f || (l <= gl && r >= gr)) break;
                float ny = flt_next(bfc, gy);
                if (ny >= 1e9f) break;
                gy = ny;
            }
            cy0 = gy - by - cy;
            float ml = fmax2(0, l - gl), mr = fmax2(0, gr - r);
            if (ml > 0 || mr > 0) {
                if (isnan(sw) && c->type != B_TABLE && c->type != B_REPL) { fw = c->fw = clamp_w(p, c, fmax2(hb(c), cw - fmax2(ml, c->m[3]) - fmax2(mr, c->m[1])), cw); lay(p, c, cw, cbh, bfc, 0, 0); c->fw = NAN; x = fmax2(ml, c->m[3]); goto placed; }
                lay(p, c, isnan(sw) ? fmax2(0, cw - ml - mr) : cw, cbh, bfc, 0, 0);
                x = fmax2(ml, c->m[3]);
                if (c->st->mar[3].k == L_AUTO && c->st->mar[1].k == L_AUTO) x = ml + fmax2(0, (cw - ml - mr - c->w) / 2);
                goto placed;
            }
        }
        (void)fw;
        /* the horizontal place must be known before (floats): auto margins are resolved in lay */
        lay(p, c, cw, cbh, bfc, bx + cx, by + cy + cy0);
        x = c->m[3];
        if (b->st->align & 0x10 && c->st->mar[1].k != L_AUTO && c->st->mar[3].k != L_AUTO && c->w < cw) { int a = b->st->align & 7; if (a == AL_CENTER) x = (cw - c->w) / 2; else if (a == AL_RIGHT) x = cw - c->w - c->m[1]; }    /* <center>, align= */
        else if (b->st->rtl && c->st->mar[3].k != L_AUTO && c->w + c->m[1] + c->m[3] < cw) x = cw - c->w - c->m[1];
    placed:
        c->x = cx + x; c->y = cy + cy0;
        int empty = c->h == 0 && !bf && c->type == B_BLOCK && !c->nln && vb(c) == 0 && !len_is(&c->st->h);
        if (empty) {
            if (!(first && !any)) { mp = fmax2(mp, fmax2(c->mtp, c->mbp)); mn = fmin2(mn, fmin2(c->mtn, c->mbn)); }
            continue;
        }
        any = 1;
        if (isnan(b->base) && !isnan(c->base)) b->base = c->y + c->base;
        y = cy0 + c->h; mp = c->mbp; mn = c->mbn;
    }
    if (makes_bfc(b) || b->p[2] > 0 || b->b[2] > 0 || len_is(&b->st->h) || !isnan(b->fh)) { if (any || !top_open(b)) y += mp + mn; if (y < 0) y = 0; }
    else { b->mbp = mp; b->mbn = mn; }
    *height = y;
}

/* ---- flexbox ----------------------------------------------------------------------------------------------------- */
typedef struct { Box *b; float base, main, cross, mn, mx, grow, shrink, mm; u8 frozen; int ord, idx; } FI;
static int fi_cmp(const void *a, const void *b) { const FI *x = a, *y = b; return x->ord != y->ord ? (x->ord < y->ord ? -1 : 1) : x->idx - y->idx; }
static void spread(int jc, float free_, int n, float *start, float *gap)
{
    *start = 0; *gap = 0;
    if (free_ < 0 && jc != JC_CENTER && jc != JC_END) return;
    switch (jc) { case JC_END: *start = free_; break; case JC_CENTER: *start = free_ / 2; break; case JC_BETWEEN: if (n > 1) *gap = free_ / (float)(n - 1); break; case JC_AROUND: *gap = free_ / (float)n; *start = *gap / 2; break; case JC_EVENLY: *gap = free_ / (float)(n + 1); *start = *gap; break; }
}
static float auto_min(Page *p, Box *c, int row)            /* min-width: auto of a flex item */
{
    const Style *s = c->st;
    if (row) {
        if (s->ovx != OV_VISIBLE) return hb(c);
        float w = spec(s, &s->w, -1, hb(c));
        if (!isnan(w) && c->type != B_REPL) {              /* the narrowest its content allows, whatever its width says */
            Len keep = c->st->w;
            memset(&c->st->w, 0, sizeof keep); c->st->w.k = L_AUTO;
            c->has_intr = 0; intrinsic(p, c);
            c->st->w = keep;
            float m = c->iminw;
            c->has_intr = 0;
            return fmin2(w, m);
        }
        intrinsic(p, c);
        return isnan(w) ? c->iminw : fmin2(w, c->iminw);
    }
    return vb(c);
}
static void flex_layout(Page *p, Box *b, float cx, float cy, float cw, float ch, float *height)
{
    const Style *s = b->st;
    int row = s->fdir < 2, rev = s->fdir & 1, n = 0;
    float gap = row ? len_px(&s->gap_c, cw) : len_px(&s->gap_r, fmax2(0, ch)), cgap = row ? len_px(&s->gap_r, fmax2(0, ch)) : len_px(&s->gap_c, cw);
    for (Box *c = b->first; c; c = c->next) { if (is_abs(c)) { c->sx = cx; c->sy = cy; } else n++; }
    b->base = NAN;
    *height = 0;
    if (!n) return;
    FI *it = wan(&p->mem, (size_t)n, sizeof *it);
    int k = 0;
    float mainsz = row ? cw : ch;                          /* < 0: as big as the content */
    for (Box *c = b->first; c; c = c->next) {
        if (is_abs(c)) continue;
        FI *f = &it[k];
        const Style *t = c->st;
        f->b = c; f->ord = t->order; f->idx = k++; f->grow = t->grow; f->shrink = t->shrink;
        c->fw = c->fh = NAN;
        edges(c, cw);
        f->mm = row ? c->m[1] + c->m[3] : c->m[0] + c->m[2];
        float ed = row ? hb(c) : vb(c), v = NAN;
        if (len_is(&t->basis)) v = spec(t, &t->basis, mainsz, ed);
        if (isnan(v) && !(t->basis.k == L_LEN)) v = row ? spec_w(p, c, &t->w, cw) : spec(t, &t->h, ch, ed);
        if (isnan(v) && t->aspect > 0 && !row && c->type != B_REPL) { float w = spec_w(p, c, &t->w, cw); if (isnan(w) && s->fdir >= 2) w = cw - c->m[1] - c->m[3]; v = w / t->aspect; }
        if (isnan(v)) {
            if (row) { if (c->type == B_REPL) { float w, h; repl_size(p, c, cw, ch, &w, &h); v = w; } else { intrinsic(p, c); v = c->imaxw; } }
            else {
                int al = t->aself == JC_AUTO ? s->aitems : t->aself;
                if (isnan(spec_w(p, c, &t->w, cw)) && c->type != B_REPL) c->fw = al == JC_NORMAL || al == JC_STRETCH ? clamp_w(p, c, cw - c->m[1] - c->m[3], cw) : clamp_w(p, c, shrink(p, c, cw - c->m[1] - c->m[3]), cw);
                lay(p, c, cw, ch, NULL, 0, 0);
                v = c->h;
            }
        }
        f->base = v;
        float hi = row ? spec_w(p, c, &t->maxw, cw) : spec(t, &t->maxh, ch, ed), lo = row ? spec_w(p, c, &t->minw, cw) : spec(t, &t->minh, ch, ed);
        f->mx = isnan(hi) ? 1e9f : hi;
        f->mn = isnan(lo) ? fmin2(auto_min(p, c, row), f->mx) : lo;
        if (!row && isnan(lo) && t->ovy == OV_VISIBLE && !len_is(&t->basis)) f->mn = fmin2(f->base, f->mx);
        f->main = fmax2(f->mn, fmin2(f->mx, f->base));
    }
    qsort(it, (size_t)n, sizeof *it, fi_cmp);
    float cy1 = 0, maxmain = 0;
    int nlines = 0;
    typedef struct { int a, n; float cross, y; } FL;
    FL *ln = wan(&p->mem, (size_t)n, sizeof *ln);
    float total = 0;
    for (int i = 0; i < n; ) {
        int e = i;
        float sum = 0;
        while (e < n) { float add = it[e].main + it[e].mm + (e > i ? gap : 0); if (s->fwrap && e > i && mainsz >= 0 && sum + add > mainsz + .01f) break; sum += add; e++; }
        /* grow or shrink */
        float room = mainsz >= 0 ? mainsz - gap * (float)(e - i - 1) : 0;
        if (mainsz >= 0) {
            int growing = sum < mainsz;
            for (int q = i; q < e; q++) it[q].frozen = (growing ? it[q].grow : it[q].shrink) == 0 || (growing && it[q].base > it[q].main) || (!growing && it[q].base < it[q].main);
            for (int round = 0; round < e - i + 2 && --p->budget > 0; round++) {
                float free_ = room, tg = 0, ts = 0;
                for (int q = i; q < e; q++) { free_ -= it[q].mm + (it[q].frozen ? it[q].main : it[q].base); if (!it[q].frozen) { tg += it[q].grow; ts += it[q].shrink * it[q].base; } }
                if ((growing && tg == 0) || (!growing && ts == 0)) break;
                if (growing && tg < 1) free_ *= tg;
                float viol = 0;
                for (int q = i; q < e; q++) if (!it[q].frozen) {
                    float v = it[q].base + (growing ? fmax2(0, free_) * it[q].grow / tg : fmin2(0, free_) * it[q].shrink * it[q].base / ts), c2 = fmax2(it[q].mn, fmin2(it[q].mx, v));
                    viol += c2 - v; it[q].main = c2; it[q].cross = v;
                }
                int done = 1;
                for (int q = i; q < e; q++) if (!it[q].frozen) { float d = it[q].main - it[q].cross; if (fabsf(viol) < .001f || (viol > 0 && d > 0) || (viol < 0 && d < 0)) it[q].frozen = 1; else done = 0; }
                if (done || fabsf(viol) < .001f) break;
            }
        }
        float cross = 0, above = 0, below = 0;
        int whole = 0;
        for (int q = i; q < e; q++) {                      /* whole pixels, nothing lost */
            FI *f = &it[q];
            (void)whole;
            f->main = floorf(f->main + .5f);
            Box *c = f->b;
            const Style *t = c->st;
            int al = t->aself == JC_AUTO ? s->aitems : t->aself;
            if (row) { c->fw = f->main; c->fh = NAN; }
            else { c->fh = f->main; if (isnan(c->fw) && c->type != B_REPL && isnan(spec_w(p, c, &t->w, cw))) c->fw = al == JC_NORMAL || al == JC_STRETCH ? clamp_w(p, c, cw - c->m[1] - c->m[3], cw) : clamp_w(p, c, shrink(p, c, cw - c->m[1] - c->m[3]), cw); }
            lay(p, c, cw, ch, NULL, 0, 0);
            float o = row ? c->h + c->m[0] + c->m[2] : c->w + c->m[1] + c->m[3];
            if (row && al == JC_BASELINE) { float a = (isnan(c->base) ? c->h : c->base) + c->m[0]; above = fmax2(above, a); below = fmax2(below, o - a); o = above + below; }
            cross = fmax2(cross, o);
        }
        if (!s->fwrap) { if (row && ch >= 0) cross = ch; else if (!row) cross = cw; }
        ln[nlines].a = i; ln[nlines].n = e - i; ln[nlines].cross = cross; nlines++;
        total += cross;
        float used = 0;
        for (int q = i; q < e; q++) used += it[q].main + it[q].mm + (q > i ? gap : 0);
        maxmain = fmax2(maxmain, used);
        i = e;
    }
    float csize = row ? ch : cw, st0 = 0, cg = 0;
    if (s->fwrap && csize >= 0) {
        float free_ = csize - total - cgap * (float)(nlines - 1);
        if (free_ > 0 && (s->acontent == JC_NORMAL || s->acontent == JC_STRETCH)) for (int i = 0; i < nlines; i++) ln[i].cross += free_ / (float)nlines;
        else spread(s->acontent, free_, nlines, &st0, &cg);
    }
    cy1 = st0;
    float msize = mainsz >= 0 ? mainsz : maxmain;
    for (int li = 0; li < nlines; li++) {
        FL *l = &ln[s->fwrap == 2 ? nlines - 1 - li : li];
        float used = 0, start, sp, above = 0;
        int autos = 0;
        for (int q = l->a; q < l->a + l->n; q++) { const Style *t = it[q].b->st; used += it[q].main + it[q].mm + (q > l->a ? gap : 0); autos += row ? (t->mar[1].k == L_AUTO) + (t->mar[3].k == L_AUTO) : (t->mar[0].k == L_AUTO) + (t->mar[2].k == L_AUTO); if (row) above = fmax2(above, (isnan(it[q].b->base) ? it[q].b->h : it[q].b->base) + it[q].b->m[0]); }
        float free_ = msize - used, each = autos && free_ > 0 ? free_ / (float)autos : 0;
        int jc = s->justify;
        spread(autos && free_ > 0 ? JC_NORMAL : jc, free_, l->n, &start, &sp);
        int back = (rev != 0) ^ (row && s->rtl);
        float pos = start;
        for (int q = l->a; q < l->a + l->n; q++) {
            FI *f = &it[q];
            Box *c = f->b;
            const Style *t = c->st;
            int al = t->aself == JC_AUTO ? s->aitems : t->aself;
            float ma = row ? (t->mar[3].k == L_AUTO ? each : c->m[3]) : (t->mar[0].k == L_AUTO ? each : c->m[0]), mz = row ? (t->mar[1].k == L_AUTO ? each : c->m[1]) : (t->mar[2].k == L_AUTO ? each : c->m[2]);
            float o = row ? c->h + c->m[0] + c->m[2] : c->w + c->m[1] + c->m[3], co = 0;
            int a1 = row ? t->mar[0].k == L_AUTO : t->mar[3].k == L_AUTO, a2 = row ? t->mar[2].k == L_AUTO : t->mar[1].k == L_AUTO;
            if (a1 || a2) { if (l->cross > o) co = a1 && a2 ? (l->cross - o) / 2 : a1 ? l->cross - o : 0; }
            else if ((al == JC_NORMAL || al == JC_STRETCH) && row && isnan(spec(t, &t->h, ch, vb(c))) && c->type != B_REPL) {
                float nh = clamp_h(c, l->cross - c->m[0] - c->m[2], ch);
                if (fabsf(nh - c->h) > .01f) { c->fh = nh; lay(p, c, cw, ch, NULL, 0, 0); }
            } else if (al == JC_CENTER) co = (l->cross - o) / 2; else if (al == JC_END) co = l->cross - o; else if (al == JC_BASELINE && row) co = above - (isnan(c->base) ? c->h : c->base) - c->m[0];
            float mpos = back ? msize - pos - ma - mz - f->main : pos;
            if (row) { c->x = cx + mpos + (back ? ma : ma); c->y = cy + cy1 + co + c->m[0]; } else { c->y = cy + mpos + ma; c->x = cx + cy1 + co + c->m[3]; }
            c->x = floorf(c->x + .5f); c->y = floorf(c->y + .5f);
            pos += ma + f->main + mz + gap + sp;
            if (isnan(b->base) && !isnan(c->base)) b->base = c->y + c->base;
        }
        cy1 += l->cross + cgap + cg;
    }
    *height = row ? cy1 - cgap - cg : msize;
    if (*height < 0) *height = 0;
    wf(&p->mem, it); wf(&p->mem, ln);
}

/* ---- grid --------------------------------------------------------------------------------------------------------------- */
static void size_tracks(Page *p, const Tracks *t, const Tracks *aut, int n, float avail, float gap, const float *mn, const float *mx, float *out, int stretch)
{
    float used = gap * (float)(n - 1), fr = 0, *hi = wan(&p->mem, (size_t)n, 4);
    float base = fmax2(0, avail);
    for (int i = 0; i < n; i++) {
        const Track *k = track_of(t, aut, i, n);
        float lo = k->mk == 0 ? len_px(&k->min, base) : k->mk == 4 ? mx[i] : mn[i];
        if (k->mk == 2 && k->k == 0) lo = fmin2(mn[i], len_px(&k->len, base));
        if (k->k == 0) hi[i] = fmax2(lo, len_px(&k->len, base)); else if (k->k == 1) { hi[i] = lo; fr += k->v; } else hi[i] = k->k == 3 ? fmax2(lo, mn[i]) : fmax2(lo, k->fit ? fmin2(mx[i], len_px(&k->len, base)) : mx[i]);
        out[i] = avail < 0 && k->k != 1 ? hi[i] : lo;
        if (avail < 0 && k->k == 1) out[i] = fmax2(lo, mx[i]);
        used += out[i];
    }
    if (avail >= 0) {
        float free_ = avail - used, want = 0;
        for (int i = 0; i < n; i++) want += hi[i] - out[i];
        if (free_ > 0 && want > 0) { float q = fmin2(1, free_ / want); for (int i = 0; i < n; i++) out[i] += (hi[i] - out[i]) * q; free_ -= want * q; }
        if (fr > 0) {                                      /* the rest goes to the fr tracks, but none gets smaller than its content */
            float space = avail - gap * (float)(n - 1);
            u8 *fix = wa(&p->mem, (size_t)n);
            for (int i = 0; i < n; i++) if (track_of(t, aut, i, n)->k != 1) { space -= out[i]; fix[i] = 1; }
            for (int round = 0; round <= n && fr > 0; round++) {
                int again = 0;
                for (int i = 0; i < n; i++) if (!fix[i]) { float v = track_of(t, aut, i, n)->v; if (space * v / fmax2(fr, 1) < out[i] - .01f) { fix[i] = 1; space -= out[i]; fr -= v; again = 1; break; } }
                if (!again) break;
            }
            for (int i = 0; i < n; i++) if (!fix[i]) out[i] = fmax2(0, space) * track_of(t, aut, i, n)->v / fmax2(fr, 1);
            wf(&p->mem, fix);
        } else if (stretch && free_ > 0) {
            int au = 0;
            for (int i = 0; i < n; i++) au += track_of(t, aut, i, n)->k == 2 && !track_of(t, aut, i, n)->fit;
            if (au) for (int i = 0; i < n; i++) if (track_of(t, aut, i, n)->k == 2 && !track_of(t, aut, i, n)->fit) out[i] += free_ / (float)au;
        }
    }
    wf(&p->mem, hi);
}
static void grid_layout(Page *p, Box *b, float cx, float cy, float cw, float ch, float *height)
{
    const Style *s = b->st;
    Grid *g = grid_place(p, b, cw);
    int nc = g->cols, nr = g->rows;
    float gc = len_px(&s->gap_c, cw), gr = len_px(&s->gap_r, fmax2(0, ch));
    float *mem = wan(&p->mem, (size_t)(nc + nr + 2) * 4, 4), *mn = mem, *mx = mem + nc, *w = mx + nc, *rn = w + nc, *h = rn + nr;
    for (Box *c = b->first; c; c = c->next) if (is_abs(c)) { c->sx = cx; c->sy = cy; }
    for (int pass = 0; pass < 2; pass++) for (int i = 0; i < g->n; i++) {
        GItem *q = &g->it[i];
        int sp = q->c1 - q->c0;
        if ((sp > 1) != pass) continue;
        Box *c = q->b;
        c->fw = c->fh = NAN;
        edges(c, 0); intrinsic(p, c);
        float m = c->m[1] + c->m[3], lo = c->iminw + m, hi = c->imaxw + m, a = 0, z = 0;
        if (c->st->ovx != OV_VISIBLE) lo = hb(c) + m;
        if (!pass) { mn[q->c0] = fmax2(mn[q->c0], lo); mx[q->c0] = fmax2(mx[q->c0], hi); continue; }
        int flexn = 0;
        for (int k = q->c0; k < q->c1; k++) { a += mn[k]; z += mx[k]; flexn += track_of(s->cols, s->acols, k, nc)->k == 1; }
        if (flexn) continue;                               /* a flexible track takes what it needs anyway */
        lo -= gc * (float)(sp - 1) + a; hi -= gc * (float)(sp - 1) + z;
        for (int k = q->c0; k < q->c1; k++) { if (lo > 0) mn[k] += lo / (float)sp; if (hi > 0) mx[k] += hi / (float)sp; mx[k] = fmax2(mx[k], mn[k]); }
    }
    size_tracks(p, s->cols, s->acols, nc, cw, gc, mn, mx, w, s->justify == JC_NORMAL || s->justify == JC_STRETCH);
    for (int pass = 0; pass < 2; pass++) for (int i = 0; i < g->n; i++) {      /* the items' heights */
        GItem *q = &g->it[i];
        int sp = q->r1 - q->r0;
        if ((sp > 1) != pass) continue;
        Box *c = q->b;
        const Style *t = c->st;
        float aw = -gc;
        for (int k = q->c0; k < q->c1; k++) aw += w[k] + gc;
        edges(c, aw);
        int ju = t->jself == JC_AUTO ? s->jitems : t->jself;
        if (c->type != B_REPL && isnan(spec_w(p, c, &t->w, aw))) c->fw = clamp_w(p, c, (ju == JC_NORMAL || ju == JC_STRETCH) && t->mar[1].k != L_AUTO && t->mar[3].k != L_AUTO ? aw - c->m[1] - c->m[3] : shrink(p, c, aw - c->m[1] - c->m[3]), aw);
        lay(p, c, aw, -1, NULL, 0, 0);
        float need = c->h + c->m[0] + c->m[2];
        if (!pass) { rn[q->r0] = fmax2(rn[q->r0], need); continue; }
        for (int k = q->r0; k < q->r1; k++) need -= rn[k];
        need -= gr * (float)(sp - 1);
        if (need > 0) for (int k = q->r0; k < q->r1; k++) rn[k] += need / (float)sp;
    }
    size_tracks(p, s->rows, s->arows, nr, ch, gr, rn, rn, h, s->acontent == JC_NORMAL || s->acontent == JC_STRETCH);
    float tw = gc * (float)(nc - 1), th = gr * (float)(nr - 1), x0, xg, y0, yg;
    for (int i = 0; i < nc; i++) tw += w[i];
    for (int i = 0; i < nr; i++) th += h[i];
    spread(s->justify, cw - tw, nc, &x0, &xg);
    spread(s->acontent, ch >= 0 ? ch - th : 0, nr, &y0, &yg);
    for (int i = 0; i < g->n; i++) {
        GItem *q = &g->it[i];
        Box *c = q->b;
        const Style *t = c->st;
        float x = x0, y = y0, aw = -gc - xg, ah = -gr - yg;
        for (int k = 0; k < q->c0; k++) x += w[k] + gc + xg;
        for (int k = 0; k < q->r0; k++) y += h[k] + gr + yg;
        for (int k = q->c0; k < q->c1; k++) aw += w[k] + gc + xg;
        for (int k = q->r0; k < q->r1; k++) ah += h[k] + gr + yg;
        p->budget -= q->c1 + q->r1;
        int al = t->aself == JC_AUTO ? s->aitems : t->aself, ju = t->jself == JC_AUTO ? s->jitems : t->jself;
        if ((al == JC_NORMAL || al == JC_STRETCH) && c->type != B_REPL && isnan(spec(t, &t->h, ah, vb(c))) && t->mar[0].k != L_AUTO) { float nh = clamp_h(c, ah - c->m[0] - c->m[2], ah); if (fabsf(nh - c->h) > .01f) { c->fh = nh; lay(p, c, aw, ah, NULL, 0, 0); } }
        else if (len_has_pct(&t->h)) lay(p, c, aw, ah, NULL, 0, 0);
        float fx = aw - c->w - c->m[1] - c->m[3], fy = ah - c->h - c->m[0] - c->m[2];
        float ox = ju == JC_CENTER || (t->mar[1].k == L_AUTO && t->mar[3].k == L_AUTO) ? fx / 2 : ju == JC_END || t->mar[3].k == L_AUTO ? fx : 0, oy = al == JC_CENTER || (t->mar[0].k == L_AUTO && t->mar[2].k == L_AUTO) ? fy / 2 : al == JC_END || t->mar[0].k == L_AUTO ? fy : 0;
        c->x = floorf(cx + x + ox + c->m[3] + .5f); c->y = floorf(cy + y + oy + c->m[0] + .5f);
        if (!i && !isnan(c->base)) b->base = c->y + c->base;
    }
    *height = th;
    wf(&p->mem, mem);
}

/* ---- tables ---------------------------------------------------------------------------------------------------------------- */
static void move_content(Box *c, float d)
{
    if (d == 0) return;
    if (c->inl_ctx) { for (int i = 0; i < c->nln; i++) { c->ln[i].y += d; c->ln[i].base += d; } for (int i = 0; i < c->nfr; i++) c->fr[i].y += d; for (int i = 0; i < c->nitems; i++) { Box *q = c->items[i].b; if (c->items[i].k == I_ATOM || c->items[i].k == I_FLOAT) q->y += d; else if (c->items[i].k == I_ABS) q->sy += d; } }
    else for (Box *k = c->first; k; k = k->next) { k->y += d; k->sy += d; }
    if (!isnan(c->base)) c->base += d;
}
static void table_layout(Page *p, Box *b, float cx, float cy, float cw, float ch, float *height)
{
    Tab *g = tab_make(p, b);
    const Style *s = b->st;
    float sx = s->collapse ? 0 : s->spacing_x, sy = s->collapse ? 0 : s->spacing_y, avail = cw - tab_spacing(b, g), y = 0;
    int nc = g->cols;
    b->capt = b->capb = 0;
    for (Box *c = b->first; c; c = c->next) { if (is_abs(c)) { c->sx = cx; c->sy = cy; } else if (c->type == B_CAPTION && !c->st->caption_side) { c->fw = cw + b->p[1] + b->p[3] + b->b[1] + b->b[3]; edges(c, cw); lay(p, c, cw, -1, NULL, 0, 0); c->x = 0; c->y = b->capt + c->m[0]; b->capt += c->h + c->m[0] + c->m[2]; } }
    cy += b->capt;
    /* column widths */
    if (s->fixed_table && len_is(&s->w)) {
        float left = avail;
        int autos = 0;
        for (int c = 0; c < nc; c++) {
            Box *k = g->rows ? g->cell[c] : NULL;
            float v = g->pct[c] > 0 ? avail * g->pct[c] / 100 : g->fixed[c] && !k ? g->cmax[c] : -1;
            if (k && v < 0 && len_is(&k->st->w)) { edges(k, 0); v = spec(k->st, &k->st->w, avail, hb(k)) / (float)k->span_c; }
            else if (v < 0 && g->fixed[c]) v = g->cmax[c];
            g->cw[c] = v;
            if (v < 0) autos++; else left -= v;
        }
        for (int c = 0; c < nc; c++) if (g->cw[c] < 0) g->cw[c] = fmax2(0, left) / (float)autos;
        if (!autos && left > 0) for (int c = 0; c < nc; c++) g->cw[c] += left / (float)nc;
    } else {
        float smn = 0, smx = 0, spct = 0, fixed = 0, fmax = 0;
        for (int c = 0; c < nc; c++) { float v = g->pct[c] > 0 ? fmax2(g->cmin[c], avail * fmin2(g->pct[c], 100) / 100) : 0; g->cw[c] = v; if (v > 0) spct += v; else { smn += g->cmin[c]; smx += g->cmax[c]; if (g->fixed[c]) fixed += g->cmax[c]; else fmax += g->cmax[c]; } }
        float room = avail - spct;
        if (room < smn && spct > 0) {                      /* the percentages give way */
            float over = smn - room, can = 0;
            for (int c = 0; c < nc; c++) if (g->cw[c] > 0) can += g->cw[c] - g->cmin[c];
            if (can > 0) for (int c = 0; c < nc; c++) if (g->cw[c] > 0) g->cw[c] -= (g->cw[c] - g->cmin[c]) * fmin2(1, over / can);
        }
        for (int c = 0; c < nc; c++) {
            if (g->pct[c] > 0) continue;
            if (room >= smx) g->cw[c] = g->cmax[c] + (fmax > 0 ? (g->fixed[c] ? 0 : (room - smx) * g->cmax[c] / fmax) : smx > 0 ? (room - smx) * g->cmax[c] / smx : (room - smx) / (float)nc);
            else if (room > smn && smx > smn) g->cw[c] = g->cmin[c] + (room - smn) * (g->cmax[c] - g->cmin[c]) / (smx - smn);
            else g->cw[c] = g->cmin[c];
        }
        (void)fixed;
    }
    for (int c = 0; c < nc; c++) g->cw[c] = floorf(g->cw[c] + .5f);
    /* rows */
    float *cxs = wan(&p->mem, (size_t)nc + 1, 4);
    cxs[0] = sx;
    for (int c = 0; c < nc; c++) cxs[c + 1] = cxs[c] + g->cw[c] + sx;
    if (s->rtl) for (int c = 0; c < nc; c++) {}
    for (int r = 0; r < g->rows; r++) { float h = spec(g->row[r]->st, &g->row[r]->st->h, ch, 0); g->rh[r] = isnan(h) ? 0 : h; }
    for (int pass = 0; pass < 2; pass++) for (int r = 0; r < g->rows; r++) {
        float above = 0, below = 0;
        for (int c = 0; c < nc; c++) {
            Box *k = g->cell[r * nc + c];
            if (!k || k->row != r || k->col != c || (k->span_r > 1) != pass) continue;
            edges(k, cw);
            k->fw = cxs[c + k->span_c] - cxs[c] - sx; k->fh = NAN;
            if (k->vs != 0) { move_content(k, -k->vs); k->vs = 0; }
            lay(p, k, k->fw, -1, NULL, 0, 0);
            float h = k->h, sp = spec(k->st, &k->st->h, -1, vb(k));
            if (!isnan(sp)) h = fmax2(h, sp);
            if (!pass && k->st->valign == VA_BASE && !isnan(k->base)) { above = fmax2(above, k->base); below = fmax2(below, h - k->base); }
            if (pass) { for (int q = r; q < r + k->span_r; q++) h -= g->rh[q]; h -= sy * (float)(k->span_r - 1); if (h > 0) g->rh[r + k->span_r - 1] += h; p->budget -= k->span_r; }
            else g->rh[r] = fmax2(g->rh[r], h);
        }
        if (!pass) g->rh[r] = fmax2(g->rh[r], above + below);
    }
    float sum = sy * (float)(g->rows + 1);
    for (int r = 0; r < g->rows; r++) sum += g->rh[r];
    float want = ch >= 0 ? ch : 0, lo = spec(s, &s->minh, -1, vb(b));
    if (!isnan(lo)) want = fmax2(want, lo - vb(b));
    if (want > sum && g->rows) { float add = (want - sum) / (float)g->rows; for (int r = 0; r < g->rows; r++) g->rh[r] += add; }
    y = sy;
    Box *grp = NULL;
    for (int r = 0; r < g->rows; r++) {
        Box *rw = g->row[r];
        float gx = 0, gy = 0;
        rw->h = g->rh[r]; rw->w = cxs[nc] - 2 * sx; if (rw->w < 0) rw->w = 0;
        if (rw->parent != b) {
            if (rw->parent != grp) { grp = rw->parent; edges(grp, 0); grp->x = cx + sx; grp->y = cy + y; grp->w = rw->w; }
            gx = grp->x; gy = grp->y;
            grp->h = cy + y + rw->h - grp->y;
        }
        edges(rw, 0);
        rw->x = cx + sx - gx; rw->y = cy + y - gy;
        for (Box *k = rw->first; k; k = k->next) if (is_abs(k)) { k->sx = 0; k->sy = 0; }
        float rb = 0;
        for (int c = 0; c < nc; c++) { Box *k = g->cell[r * nc + c]; if (k && k->row == r && k->col == c && k->st->valign == VA_BASE && !isnan(k->base) && k->span_r == 1) rb = fmax2(rb, k->base); }
        for (int c = 0; c < nc; c++) {
            Box *k = g->cell[r * nc + c];
            if (!k || k->row != r || k->col != c) continue;
            float h = sy * (float)(k->span_r - 1), inner = k->h;
            for (int q = r; q < r + k->span_r; q++) h += g->rh[q];
            if (k->type == B_CELL && k->pct_h && fabsf(h - k->h) > .01f) { k->fh = h; lay(p, k, k->fw, -1, NULL, 0, 0); inner = k->h; }
            k->x = (s->rtl ? cxs[nc] - sx - (cxs[c] + k->w) : cxs[c] - sx); k->y = 0;
            float fr = h - inner;
            k->h = h;
            if (fr > 0) { float d = k->st->valign == VA_MIDDLE ? floorf(fr / 2) : k->st->valign == VA_BOTTOM ? fr : k->st->valign == VA_TOP ? 0 : !isnan(k->base) && k->span_r == 1 ? fmin2(fr, fmax2(0, rb - k->base)) : 0; if (d) { move_content(k, d); k->vs = d; } }
            if (isnan(b->base) && !isnan(k->base)) b->base = cy + y + k->base;
        }
        y += g->rh[r] + sy;
    }
    if (!g->rows) y = 0;
    y = fmax2(y, want);
    for (Box *c = b->first; c; c = c->next) if (c->type == B_CAPTION && c->st->caption_side && !is_abs(c)) { c->fw = cw + hb(b); edges(c, cw); lay(p, c, cw, -1, NULL, 0, 0); c->x = 0; c->y = cy + y + b->p[2] + b->b[2] + b->capb + c->m[0]; b->capb += c->h + c->m[0] + c->m[2]; }
    wf(&p->mem, cxs);
    *height = y + b->capt + b->capb;
}

/* ---- absolute positions ------------------------------------------------------------------------------------------------------- */
static void to_ancestor(const Box *b, const Box *anc, float *x, float *y) { *x = *y = 0; for (; b && b != anc; b = b->parent) { *x += b->x; *y += b->y; } }
static void lay_abs(Page *p, Box *cb)
{
    for (Box *b = cb->oof_first; b; b = b->oof_next) {
        if (--p->budget < 0) return;
        int fixed = b->st->pos == POS_FIXED;
        const Style *s = b->st;
        float cw, ch, ox, oy, px, py;
        if (cb->is_root) { cw = (float)p->vw; ch = fixed ? (float)p->vh : (float)p->vh; ox = oy = 0; }
        else { cw = cb->w - cb->b[1] - cb->b[3]; ch = cb->h - cb->b[0] - cb->b[2]; ox = cb->b[3]; oy = cb->b[0]; }
        Box *rel = b->parent;                              /* x, y are kept relative to this one */
        to_ancestor(rel, cb->is_root ? NULL : cb, &px, &py);
        if (cb->is_root && !fixed) { }
        edges(b, cw);
        float l = s->inset[LEFT].k == L_AUTO ? NAN : len_px(&s->inset[LEFT], cw), r = s->inset[RIGHT].k == L_AUTO ? NAN : len_px(&s->inset[RIGHT], cw), t = s->inset[TOP].k == L_AUTO ? NAN : len_px(&s->inset[TOP], ch), bt = s->inset[BOTTOM].k == L_AUTO ? NAN : len_px(&s->inset[BOTTOM], ch);
        b->fw = b->fh = NAN;
        float w = b->type == B_REPL ? NAN : spec_w(p, b, &s->w, cw), statx = px + b->sx - ox, staty = py + b->sy - oy;
        if (fixed) { statx = px + b->sx - (float)p->sx; staty = py + b->sy - (float)p->sy; }
        if (b->type != B_REPL) {
            if (isnan(w)) w = !isnan(l) && !isnan(r) && b->type != B_TABLE ? cw - l - r - b->m[1] - b->m[3] : shrink(p, b, fmax2(0, cw - (isnan(l) ? (isnan(r) ? fmax2(0, statx) : 0) : l) - (isnan(r) ? 0 : r) - b->m[1] - b->m[3]));
            b->fw = clamp_w(p, b, w, cw);
            float h = spec(s, &s->h, ch, vb(b));
            if (isnan(h) && !isnan(t) && !isnan(bt) && b->type != B_TABLE && s->h.k == L_AUTO) h = ch - t - bt - b->m[0] - b->m[2];
            if (!isnan(h)) b->fh = clamp_h(b, h, ch);
        }
        lay(p, b, cw, ch, NULL, 0, 0);
        if (!isnan(l) && !isnan(r) && s->mar[1].k == L_AUTO && s->mar[3].k == L_AUTO) b->m[1] = b->m[3] = fmax2(0, (cw - l - r - b->w) / 2);
        if (!isnan(t) && !isnan(bt) && s->mar[0].k == L_AUTO && s->mar[2].k == L_AUTO) b->m[0] = b->m[2] = fmax2(0, (ch - t - bt - b->h) / 2);
        float x = !isnan(l) && !(s->rtl && !isnan(r) && len_is(&s->w)) ? l + b->m[3] : !isnan(r) ? cw - r - b->m[1] - b->w : statx + b->m[3], y = !isnan(t) ? t + b->m[0] : !isnan(bt) ? ch - bt - b->m[2] - b->h : staty + b->m[0];
        if (fixed) { b->x = x; b->y = y; } else { b->x = x + ox - px; b->y = y + oy - py; }
        b->x = floorf(b->x + .5f); b->y = floorf(b->y + .5f);
    }
}
static Box *containing(Box *b)                              /* of an absolute or fixed box */
{
    Box *c = b->parent;
    if (b->st->pos == POS_FIXED) { while (c->parent) c = c->parent; return c; }
    while (c->parent && (c->st->pos == POS_STATIC || c->type == B_INLINE || c->anon) && !(c->st->tx.v || c->st->tx.pct || c->st->ty.v || c->st->ty.pct)) c = c->parent;
    return c;
}
static void link_oof(Page *p, Box *b)
{
    if (!stack_ok(&p->mem)) return;
    for (Box *c = b->first; c; c = c->next) {
        if (is_abs(c)) { Box *cb = containing(c), **at = &cb->oof_first; while (*at) at = &(*at)->oof_next; *at = c; }
        link_oof(p, c);
    }
}

void box_shift(const Box *b, float *x, float *y);
/* ==== one box ========================================================================================================================= */
static void overflow(Box *b)                                /* what is painted beyond the box; the size of the content */
{
    float x0 = 0, y0 = 0, x1 = b->w, y1 = b->h, cw = 0, ch = 0;
    if (b->st->has_shadow && !b->st->shadow_in) { float e = b->st->shblur + b->st->shspread + fmax2(fabsf(b->st->shx), fabsf(b->st->shy)); x0 -= e; y0 -= e; x1 += e; y1 += e; }
    if (b->st->ols) { float e = b->st->olw + fmax2(0, b->st->olo); x0 = fmin2(x0, -e); y0 = fmin2(y0, -e); x1 = fmax2(x1, b->w + e); y1 = fmax2(y1, b->h + e); }
    if (b->marker) x0 = fmin2(x0, -3 * b->st->font_px - 40);
    for (int i = 0; i < b->nfr; i++) { Frag *f = &b->fr[i]; x0 = fmin2(x0, f->x - 2); y0 = fmin2(y0, f->y - f->h * .3f); x1 = fmax2(x1, f->x + f->w + 2); y1 = fmax2(y1, f->y + f->h * 1.3f); cw = fmax2(cw, f->x + f->w); ch = fmax2(ch, f->y + f->h); }
    for (int i = 0; i < b->nln; i++) ch = fmax2(ch, b->ln[i].y + b->ln[i].h);
    /* children: through inline boxes as well (atoms, floats) */
    for (Box *c = b->first, *in = NULL; c; ) {
        if (c->type == B_INLINE && c->first) { in = c; c = c->first; continue; }
        if (c->type != B_TEXT && c->type != B_BR && c->type != B_INLINE && c->type != B_COL && c->st->pos != POS_FIXED) {
            float tx, ty;
            box_shift(c, &tx, &ty);
            tx += c->x; ty += c->y;
            x0 = fmin2(x0, tx + c->ox0); y0 = fmin2(y0, ty + c->oy0); x1 = fmax2(x1, tx + c->ox1); y1 = fmax2(y1, ty + c->oy1);
            int clip = c->st->ovx != OV_VISIBLE;
            cw = fmax2(cw, tx + (clip ? c->w : fmax2(c->w, c->cont_w)) + (is_oof(c) ? 0 : fmax2(0, c->m[1]))); ch = fmax2(ch, ty + (clip ? c->h : fmax2(c->h, c->cont_h)) + (is_oof(c) ? 0 : fmax2(0, c->m[2])));
        }
        while (c && !c->next && in) { c = in; in = c->parent && c->parent != b && c->parent->type == B_INLINE ? c->parent : NULL; }
        c = c ? c->next : NULL;
    }
    b->cont_w = cw + (cw > b->w - b->b[1] - b->p[1] ? 0 : 0); b->cont_h = ch + b->p[2];
    if (b->st->ovx != OV_VISIBLE || b->st->ovy != OV_VISIBLE) { float e = b->st->has_shadow ? 60 : 4; x0 = -e; y0 = -e; x1 = b->w + e; y1 = b->h + e; }
    b->ox0 = x0; b->oy0 = y0; b->ox1 = x1; b->oy1 = y1;
}
static int same(float a, float b) { return (isnan(a) && isnan(b)) || fabsf(a - b) < .01f; }
static void lay(Page *p, Box *b, float cbw, float cbh, Bfc *bfc, float bx, float by)
{
    const Style *s = b->st;
    int own = makes_bfc(b);
    if (own && b->laid && same(b->cw_in, cbw) && same(b->ch_in, cbh) && same(b->fw_in, b->fw)) {
        if (same(b->fh_in, b->fh)) { edges(b, cbw); goto margins; }
        if (!isnan(b->fh) && b->type != B_TABLE && !b->pct_h) {
            if (fabsf(b->fh - b->h) < .01f) { edges(b, cbw); goto margins; }
            if (b->type == B_BLOCK && b->st->ovy == OV_VISIBLE && !b->oof_first) { b->h = b->fh; edges(b, cbw); overflow(b); goto margins; }
        }
    }
    p->budget -= 4;
    edges(b, cbw);
    if (p->budget < 0 || !stack_ok(&p->mem)) { b->w = isnan(b->fw) ? fmax2(cbw, 0) : b->fw; b->h = isnan(b->fh) ? vb(b) : b->fh; b->ox1 = b->w; b->oy1 = b->h; b->ox0 = b->oy0 = 0; b->base = NAN; return; }
    float ew = hb(b), eh = vb(b), h = 0;
    b->nln = b->nfr = 0;
    if (b->type == B_CELL && b->vs != 0) b->vs = 0;
    if (b->type == B_REPL) { repl_size(p, b, cbw, cbh, &b->w, &b->h); int a, d; if (b->node->name == N_img || b->node->ns || b->node->name == N_canvas || b->node->name == N_iframe || b->node->name == N_video) b->base = NAN; else { font_metrics(p, s, &a, &d); b->base = b->node->name == N_textarea ? NAN : input_kind(b->node) == IN_CHECK || input_kind(b->node) == IN_RADIO ? b->h : (b->h - (float)(a + d)) / 2 + (float)a; } goto done; }
    float w = b->fw;
    if (isnan(w)) {
        w = spec_w(p, b, &s->w, cbw);
        if (isnan(w) && s->aspect > 0) { float hh = spec(s, &s->h, cbh, eh); if (!isnan(hh)) w = (hh - eh) * s->aspect + ew; }
        if (isnan(w)) w = b->atomic || is_oof(b) || b->type == B_TABLE ? shrink(p, b, cbw - b->m[1] - b->m[3]) : cbw - b->m[1] - b->m[3];
        else if (b->type == B_TABLE) { intrinsic(p, b); w = fmax2(w, b->iminw); }
        w = clamp_w(p, b, w, cbw);
        if (b->type == B_TABLE) w = fmax2(w, b->iminw);
    }
    b->w = fmax2(w, ew);
    if (!b->atomic && !is_oof(b) && b->type != B_CELL && b->type != B_CAPTION) {            /* auto margins centre a block */
        float rest = cbw - b->w;
        int ml = s->mar[3].k == L_AUTO, mr = s->mar[1].k == L_AUTO;
        if (ml && mr) { b->m[3] = b->m[1] = fmax2(0, floorf(rest / 2)); } else if (ml) b->m[3] = fmax2(0, rest - b->m[1]); else if (mr) b->m[1] = fmax2(0, rest - b->m[3]);
    }
    float cx = b->b[3] + b->p[3], cy = b->b[0] + b->p[0], cw = fmax2(0, b->w - ew);
    float hs = !isnan(b->fh) ? b->fh : spec(s, &s->h, cbh, eh);
    if (isnan(hs) && s->aspect > 0) hs = (b->w - ew) / s->aspect + eh;
    if (len_has_pct(&s->h) || len_has_pct(&s->minh) || len_has_pct(&s->maxh)) for (Box *q = b->parent; q && !q->pct_h; q = q->parent) { q->pct_h = 1; if (q->type == B_CELL) break; }
    float ch = !isnan(hs) ? fmax2(0, (isnan(b->fh) ? clamp_h(b, hs, cbh) : hs) - eh) : -1;
    if (ch < 0 && b->is_root) ch = -1;
    /* a scroll bar's place is not kept: ours lie over the content */
    Bfc mine = { NULL, 0, 0, &p->mem };
    Bfc *f = own ? &mine : bfc ? bfc : &mine;
    float fx = own || !bfc ? 0 : bx + b->m[3], fy = own || !bfc ? 0 : by;
    if (b->type == B_FLEX) flex_layout(p, b, cx, cy, cw, ch, &h);
    else if (b->type == B_GRID) grid_layout(p, b, cx, cy, cw, ch, &h);
    else if (b->type == B_TABLE) table_layout(p, b, cx, cy, cw, ch, &h);
    else if (b->inl_ctx) { b->mbp = b->mbn = 0; inline_layout(p, b, cx, cy, cw, ch, f, fx, fy, &h); }
    else block_children(p, b, cx, cy, cw, ch, f, fx, fy, &h);
    if (own && b->type != B_FLEX && b->type != B_GRID && b->type != B_TABLE) for (int i = 0; i < f->n; i++) h = fmax2(h, f->f[i].y + f->f[i].h - cy);
    if (f == &mine) wf(&p->mem, mine.f);
    if (b->marker && h == 0 && !b->first) { float a, d; line_metrics(p, s, &a, &d); h = a + d; b->base = cy + a; }
    h += eh;
    if (!isnan(b->fh)) h = b->fh;
    else { if (!isnan(hs)) h = b->type == B_TABLE || (s->aspect > 0 && !len_is(&s->h)) ? fmax2(h, hs) : hs; h = clamp_h(b, h, cbh); if (b->type == B_CELL && !isnan(hs)) h = fmax2(h, hs); }
    b->h = h;
    if (b->st->minh.k != L_AUTO && b->type == B_FLEX && s->fdir >= 2 && ch < 0 && isnan(b->fh) && b->h - eh > 0) {    /* a column with min-height: now its height is known */
        float natural_h = 0;
        b->fh = b->h; ch = b->h - eh;
        flex_layout(p, b, cx, cy, cw, ch, &natural_h);
        b->fh = NAN;
    } else if (b->st->minh.k != L_AUTO && b->type == B_FLEX && s->fdir < 2 && ch < 0 && isnan(b->fh) && !s->fwrap) { float q = 0; flex_layout(p, b, cx, cy, cw, b->h - eh, &q); }
done:
    b->laid = 1; b->cw_in = cbw; b->ch_in = cbh; b->fw_in = b->fw; b->fh_in = b->fh;
    if (b->oof_first && !b->is_root) lay_abs(p, b);
    overflow(b);
margins:
    if (own || b->type != B_BLOCK) { b->mbp = b->mbn = 0; }
    b->mbp = fmax2(b->mbp, b->m[2]); b->mbn = fmin2(b->mbn, b->m[2]);
}

/* ==== the page ================================================================================================================================ */
/* how far position: relative and transform: translate() move a box from its place */
void box_shift(const Box *b, float *x, float *y)
{
    const Style *s = b->st;
    *x = len_px(&s->tx, b->w); *y = len_px(&s->ty, b->h);
    if (s->pos != POS_REL || !b->parent) return;
    if (s->inset[LEFT].k != L_AUTO) *x += len_px(&s->inset[LEFT], b->parent->w); else if (s->inset[RIGHT].k != L_AUTO) *x -= len_px(&s->inset[RIGHT], b->parent->w);
    if (s->inset[TOP].k != L_AUTO) *y += len_px(&s->inset[TOP], 0); else if (s->inset[BOTTOM].k != L_AUTO) *y -= len_px(&s->inset[BOTTOM], 0);
}
/* the box whose corner b's x and y are measured from (inline boxes have none) */
Box *box_ref(const Box *b) { Box *q = b->parent; while (q && q->type == B_INLINE) q = q->parent; return q; }
int box_scrolls(const Box *b) { return b->node && !b->anon && !b->pseudo && !b->is_root && b->node->type == ND_ELEM && b->st->ovy != OV_VISIBLE && b->st->ovy != OV_CLIP; }
void box_abs_pos(Box *b, float *x, float *y)
{
    *x = *y = 0;
    while (b && !b->is_root) {
        if (b->type == B_INLINE || b->type == B_TEXT) { b = b->parent; continue; }
        float dx, dy;
        box_shift(b, &dx, &dy);
        *x += b->x + dx; *y += b->y + dy;
        if (b->st->pos == POS_FIXED) { Page *p = b->node ? b->node->pg : NULL; if (p) { *x += (float)p->sx; *y += (float)p->sy; } return; }
        b = box_ref(b);
        if (b && box_scrolls(b)) { *x -= (float)b->node->scroll_x; *y -= (float)b->node->scroll_y; }
    }
}
static void number_blocks(Page *p, Box *b)
{
    if (!stack_ok(&p->mem)) return;
    if (b->inl_ctx && b->type != B_TABLE && b->items) { GROW(&p->mem, p->blocks, p->nblocks, p->capblocks); b->ord = p->nblocks; p->blocks[p->nblocks++] = b; }
    for (Box *c = b->first; c; c = c->next) if (c->type != B_TEXT) number_blocks(p, c);
}
void layout_page(Page *p)
{
    p->lay_gen++;                                          /* boxes someone remembers are gone */
    Node *top = doc_elem(p);
    p->in_layout = 1;
    for (Node *n = p->doc; n; n = node_walk(n, p->doc)) n->box = NULL;
    arena_free(&p->la);
    p->la.m = &p->mem;
    p->root = NULL; p->nblocks = 0; p->doc_w = p->doc_h = 0;
    p->need_layout = 0; p->need_paint = 1;
    if (!top || !top->st) { p->in_layout = 0; return; }
    p->budget = 80000000;
    cnt.c = NULL; cnt.n = cnt.cap = 0; cnt.quote = 0;
    Style *rs = aa(&p->la, sizeof *rs);
    style_init_root(p, rs);
    rs->display = D_BLOCK;
    Box *root = box_new(p, NULL, p->doc, rs, B_BLOCK);     /* the initial containing block */
    root->is_root = 1;
    build(p, root, top, 0);
    wf(&p->mem, cnt.c); cnt.c = NULL;
    fixup(p, root);
    link_oof(p, root);
    root->fw = (float)p->vw;
    if (top->box) top->box->bfc = 1;
    lay(p, root, (float)p->vw, (float)p->vh, NULL, 0, 0);
    lay_abs(p, root);
    overflow(root);
    p->root = root;
    p->doc_w = fmax2((float)p->vw, floorf(root->cont_w)); p->doc_h = ceilf(root->cont_h);
    number_blocks(p, root);
    p->in_layout = 0;
}
