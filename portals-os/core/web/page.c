/*
 * page.c - a page as a whole: loading the document and what belongs to it
 * (style sheets, scripts, pictures), the order scripts run in, forms, mouse
 * and keyboard, selection, find; and the entry points of web.h, which are the
 * only places control returns to when a page runs out of memory.
 */
#include "css.h"

double web_script_ms = 4000;
size_t web_mem_limit = 384u << 20;
static void page_dead(Page *p) { web_host h = p->host; int vw = p->vw, vh = p->vh; mem_free_all(&p->mem); memset(p, 0, sizeof *p); p->host = h; p->vw = vw; p->vh = vh; p->zoom = 1; p->dead = 1; }
#define BEGIN(p, ret) int top_ = !(p)->mem.armed; if ((p)->dead) return ret; \
    if (top_) { (p)->mem.stack = (char *)__builtin_frame_address(0); (p)->mem.armed = 1; if (__builtin_setjmp((p)->mem.jb)) { page_dead(p); return ret; } }
#define END(p) do { if (top_) (p)->mem.armed = 0; } while (0)

/* ---- small things -------------------------------------------------------------------- */
void page_log(Page *p, const char *f, ...)
{
    char t[1200];
    va_list ap;
    va_start(ap, f);
    vsnprintf(t, sizeof t, f, ap);
    va_end(ap);
    if (p->host.log) p->host.log(p->host.ctx, p, t);
}
static void inval(Page *p) { if (p->host.invalidate) p->host.invalidate(p->host.ctx, p); }
void page_repaint(Page *p) { p->need_paint = 1; inval(p); }
void page_dirty(Page *p, int style) { if (style) p->need_style = 1; p->need_layout = 1; page_repaint(p); }
static void restyle(Page *p) { p->need_style = 1; page_repaint(p); }        /* the layout follows only if a style that matters changed */
char *collapse_ws(Mem *m, const char *s)
{
    char *o = wa(m, strlen(s) + 1);
    int k = 0;
    for (; *s; s++) { if (is_ws((u8)*s)) { if (k && o[k - 1] != ' ') o[k++] = ' '; } else o[k++] = *s; }
    while (k && o[k - 1] == ' ') k--;
    o[k] = 0;
    return o;
}
static double now(Page *p) { return p->host.now(p->host.ctx); }
char *page_resolve(Page *p, const char *rel)
{
    if (istarts(rel, "data:")) return wdup(&p->mem, rel);
    char b[WEB_URL_MAX];
    return web_url_join(p->base ? p->base : p->url, rel, b, sizeof b) ? wdup(&p->mem, b) : NULL;
}
void page_pin(Page *p, Node *n) { GROW(&p->mem, p->pins, p->npins, p->cappins); p->pins[p->npins++] = n; }
void page_unpin(Page *p, int to) { p->npins = to; }
int is_disabled(Node *n)
{
    if (n->type != ND_ELEM || !(n->name == N_input || n->name == N_button || n->name == N_select || n->name == N_textarea || n->name == N_option || n->name == N_fieldset || n->name == N_optgroup)) return 0;
    if (attr(n, N_disabled) || (n->name == N_input && input_kind(n) == IN_FILE)) return 1;
    for (Node *a = n->parent; a; a = a->parent) if (a->type == ND_ELEM && a->name == N_fieldset && attr(a, N_disabled)) return 1;
    return 0;
}

/* ---- scrolling ---------------------------------------------------------------------------- */
static void clamp_scroll(Page *p)
{
    int mx = (int)p->doc_w - p->vw, my = (int)p->doc_h - p->vh;
    p->sx = p->sx > mx ? mx : p->sx; p->sy = p->sy > my ? my : p->sy;
    if (p->sx < 0) p->sx = 0;
    if (p->sy < 0) p->sy = 0;
}
void page_update(Page *p)
{
    if (p->in_layout || !p->doc) return;
    if (p->need_style) style_all(p);
    if (p->need_layout) { layout_page(p); clamp_scroll(p); if (p->find) { char *f = p->find; int c = p->cur_match; p->find = NULL; web_find(p, f, 0, NULL); p->cur_match = imin(c, p->nmatch - 1); wf(&p->mem, f); } }
}
void page_scroll(Page *p, int x, int y)
{
    int ox = p->sx, oy = p->sy;
    page_update(p);
    p->sx = x; p->sy = y;
    clamp_scroll(p);
    if (ox == p->sx && oy == p->sy) return;
    page_repaint(p);
    if (js_wants(p, "scroll")) js_event(p, p->doc, "scroll", 0, 0, 0, 0, 0, 0, NULL);
}
/* block: 0 the top, 1 the middle, 2 only as far as needed */
void page_scroll_node(Page *p, Node *n, int block)
{
    page_update(p);
    while (n && !n->box && n->type == ND_ELEM && n->first && 0) n = n->first;
    Box *b = n ? n->box : NULL;
    float x, y, h = 0;
    if (!b) return;
    if (b->type == B_INLINE || b->type == B_BR) {              /* the first piece of text in it */
        Box *c = b->parent;
        while (c && (c->type == B_INLINE || c->type == B_TEXT)) c = c->parent;
        if (!c) return;
        box_abs_pos(c, &x, &y);
        for (int i = 0; i < c->nfr; i++) { Box *q = c->fr[i].box; while (q && q != b && q != c) q = q->parent; if (q == b) { y += c->fr[i].y; h = c->fr[i].h; break; } }
    } else { box_abs_pos(b, &x, &y); h = b->h; }
    for (Box *s = box_ref(b); s; s = box_ref(s)) if (box_scrolls(s)) {      /* scrolling boxes around it */
        float sx, sy, vh = s->h - s->b[0] - s->b[2];
        box_abs_pos(s, &sx, &sy);
        float rel = y - sy - s->b[0];
        int to = s->node->scroll_y;
        if (block == 0) to += (int)rel; else if (block == 1) to += (int)(rel - (vh - h) / 2); else if (rel < 0) to += (int)rel; else if (rel + h > vh) to += (int)(rel + h - vh);
        int mx = (int)(s->cont_h - s->b[0] - vh);
        to = to > mx ? mx : to; if (to < 0) to = 0;
        y -= (float)(to - s->node->scroll_y);
        s->node->scroll_y = to;
        page_repaint(p);
    }
    int ty = p->sy;
    if (block == 0) ty = (int)y; else if (block == 1) ty = (int)(y - ((float)p->vh - h) / 2); else if (y < (float)p->sy) ty = (int)y - 8; else if (y + h > (float)(p->sy + p->vh)) ty = (int)(y + h) - p->vh + 8;
    page_scroll(p, p->sx, ty);
}
static void go_fragment(Page *p, const char *id)
{
    char *d = wa(&p->mem, strlen(id) + 1);
    int k = 0;
    for (const char *s = id; *s; s++) { int a, b; if (*s == '%' && s[1] && s[2] && (a = lower((u8)s[1]), b = lower((u8)s[2]), 1) && strchr("0123456789abcdef", a) && strchr("0123456789abcdef", b)) { d[k++] = (char)((a <= '9' ? a - '0' : a - 'a' + 10) << 4 | (b <= '9' ? b - '0' : b - 'a' + 10)); s += 2; } else d[k++] = *s; }
    d[k] = 0;
    Node *n = by_id(p, name_find(&p->names, d, k));
    if (!n && *d && p->doc) for (Node *q = p->doc; q; q = node_walk(q, p->doc)) if (q->type == ND_ELEM && q->name == N_a) { const char *v = attr(q, N_name); if (v && !strcmp(v, d)) { n = q; break; } }
    if (n) { for (Node *q = n; q; q = q->parent) if (q->type == ND_ELEM && q->name == N_details && !attr(q, N_open)) { attr_set(q, N_open, ""); page_dirty(p, 1); } page_scroll_node(p, n, 0); } else if (!*d || ieq(d, "top")) page_scroll(p, p->sx, 0);
    wf(&p->mem, d);
}

/* ==== fetching ================================================================================== */
static char *data_url(Page *p, const char *u, int *len, char **type)
{
    const char *c = strchr(u, ',');
    if (!c) return NULL;
    int b64 = c - u >= 7 && ieqn(c - 7, ";base64", 7);
    *type = wdupn(&p->mem, u + 5, (int)(c - u) - 5 - (b64 ? 7 : 0));
    char *t = wa(&p->mem, strlen(c + 1) + 1);
    int k = 0;
    for (const char *s = c + 1; *s; s++) { int a = s[0] == '%' && s[1] ? lower((u8)s[1]) : 0, b = a && s[2] ? lower((u8)s[2]) : 0; a = a >= '0' && a <= '9' ? a - '0' : a >= 'a' && a <= 'f' ? a - 'a' + 10 : -1; b = b >= '0' && b <= '9' ? b - '0' : b >= 'a' && b <= 'f' ? b - 'a' + 10 : -1; if (a >= 0 && b >= 0) { t[k++] = (char)(a << 4 | b); s += 2; } else t[k++] = *s; }
    *len = k;
    if (b64) { char *d = base64_decode(&p->mem, t, k, len); wf(&p->mem, t); t = d; if (!t) return NULL; }
    return t;
}
static void fetch_free(Page *p, Fetch *f) { for (Fetch **at = &p->fetches; *at; at = &(*at)->next) if (*at == f) { *at = f->next; break; } wf(&p->mem, f->url); wf(&p->mem, f->data); wf(&p->mem, f->type); wf(&p->mem, f); }
Fetch *page_fetch(Page *p, int kind, const char *url, const char *method, const char *headers, const void *body, int len, int cred)
{
    Fetch *f = wa(&p->mem, sizeof *f);
    f->id = ++p->next_fetch; f->kind = kind; f->url = wdup(&p->mem, url);
    f->next = p->fetches; p->fetches = f;
    p->nloading++;
    if (istarts(url, "data:")) { f->data = data_url(p, url, &f->len, &f->type); f->local = f->data ? 1 : 2; return f; }
    int http = istarts(url, "http://"), https = istarts(url, "https://"), file = istarts(url, "file:");
    /* pages from the net get nothing from the disk; scripts read no files at all */
    if (!(http || https || (file && istarts(p->url, "file:") && kind != WEB_XHR))) { if (file) page_log(p, "blocked: a page may not read %s", url); f->local = 2; return f; }
    if (http && istarts(p->url, "https://")) {             /* mixed content: only over https */
        char u[WEB_URL_MAX];
        snprintf(u, sizeof u, "https://%s", url + 7);
        wf(&p->mem, f->url); f->url = wdup(&p->mem, u);
    }
    if (p->host.fetch) {
        web_request rq = { f->id, kind, method ? method : "GET", f->url, headers, body, len, istarts(p->url, "http") ? p->url : NULL, p->url, cred };
        if (p->host.fetch(p->host.ctx, p, &rq)) return f;
    }
    f->local = 2;
    return f;
}

/* ---- pictures ---- */
Image *image_get(Page *p, const char *url)
{
    for (Image *i = p->images; i; i = i->next) if (!strcmp(i->url, url)) return i;
    Image *im = wa(&p->mem, sizeof *im);
    im->url = wdup(&p->mem, url); im->state = 1;
    im->next = p->images; p->images = im;
    page_fetch(p, WEB_IMAGE, url, NULL, NULL, NULL, 0, 1)->img = im;
    return im;
}
/* the best of srcset for this window: "a.png 1x, b.png 2x" or "a.png 400w, ..." */
static char *from_srcset(Page *p, const char *s)
{
    char *best = NULL;
    double want = p->vw, bw = 0;
    int k = 0;
    while (*s && k++ < 100) {
        while (is_ws((u8)*s) || *s == ',') s++;
        const char *b = s;
        while (*s && !is_ws((u8)*s)) s++;
        int n = (int)(s - b);
        while (n && b[n - 1] == ',') n--;
        while (is_ws((u8)*s)) s++;
        double d = 1; char unit = 'x';
        if (*s && *s != ',') { const char *e; d = parse_double(s, &e); unit = *e ? *e : 'x'; while (*s && *s != ',') s++; }
        if (unit == 'x') d *= want;
        if (n && (!best || (bw < want ? d > bw : d >= want && d < bw))) { wf(&p->mem, best); best = wdupn(&p->mem, b, n); bw = d; }
    }
    return best;
}
void page_img_attr(Page *p, Node *n)
{
    const char *s = attr(n, N_src), *ss = attr(n, N_srcset);
    char *pick = NULL, *u;
    if ((!s || !*s) && ss) pick = from_srcset(p, ss);
    if (!pick && !(s && *s) && n->parent && n->parent->name == N_picture) for (Node *k = n->parent->first; k; k = k->next) if (k->type == ND_ELEM && k->name == N_source) {
        const char *t = attr(k, N_type), *m = attr(k, N_media), *q = attr(k, N_srcset);
        if (q && !(t && (istrstr(t, "webp") || istrstr(t, "avif") || istrstr(t, "svg"))) && (!m || css_media_text(p, m))) { pick = from_srcset(p, q); break; }
    }
    if (pick) s = pick;
    Image *was = n->img;
    n->img = NULL; n->img_error = 0;
    if (s && *s && (u = page_resolve(p, s))) { n->img = image_get(p, u); wf(&p->mem, u); }
    wf(&p->mem, pick);
    if (n->img != was) page_dirty(p, 0);
}
static int picture(Page *p, const void *d, int n, Image *im)
{
    if (image_decode(&p->mem, d, n, im)) return 1;
    const char *s = d;
    int i = 0;
    while (i < n && (is_ws((u8)s[i]) || (u8)s[i] >= 0x80)) i++;
    return i < n && s[i] == '<' && svg_image(p, d, n, im);
}
static void image_done(Page *p, Image *im)
{
    int used = 0;
    if (im->px && im->alpha) { int a = 0; size_t np = (size_t)(im->pw ? im->pw : im->w) * (size_t)(im->pw ? im->ph : im->h); for (size_t i = 0; i < np && !a; i++) a = im->px[i] >> 24 != 255; im->alpha = a; }
    for (Node *n = p->doc; n; n = node_walk(n, p->doc)) if (n->img == im) used = 1;
    if (used) page_dirty(p, 0); else page_repaint(p);
    int at = p->npins;
    for (Node *n = p->all; n; n = n->all_next) if (n->img == im) page_pin(p, n);
    int end = p->npins;
    for (int i = at; i < end; i++) js_event(p, p->pins[i], im->state == 2 ? "load" : "error", 0, 0, 0, 0, 0, 0, NULL);
    page_unpin(p, at);
}

/* ---- style sheets ---- */
static void sheets_sort(Page *p)                           /* the order of their elements in the document */
{
    Sheet *l = p->sheets, *out = NULL, **at = &out;
    for (Node *n = p->doc; n && l; n = node_walk(n, p->doc)) if (n->type == ND_ELEM && (n->name == N_style || n->name == N_link)) for (Sheet **q = &l; *q; ) { if ((*q)->owner == n) { Sheet *s = *q; *q = s->next; s->next = NULL; *at = s; at = &s->next; } else q = &(*q)->next; }
    while (l) { Sheet *s = l; l = l->next; css_sheet_free(p, s); }      /* their element is gone */
    p->sheets = out;
    p->dirty_rules = 1;
    page_dirty(p, 1);
}
static void sheet_add(Page *p, Sheet *s, Node *owner, Sheet *before, const char *media)
{
    s->owner = owner;
    if (media && *media) { s->media = aa(&s->a, sizeof *s->media); s->media->tok = css_tokens(&s->a, media, (int)strlen(media), &s->media->ntok, NULL); }
    Sheet **at = &p->sheets;
    while (*at && *at != before) at = &(*at)->next;
    s->next = *at; *at = s;
    for (int i = 0; i < s->nimports && s->order < 5; i++) { Fetch *f = page_fetch(p, WEB_CSS, s->imports[i], NULL, NULL, NULL, 0, 1); f->parent = s; f->node = owner; f->media_no = s->order + 1; p->sheet_wait++; }
    sheets_sort(p);
}
static void sheets_drop(Page *p, Node *owner)
{
    int any = 0;
    for (Sheet **at = &p->sheets; *at; ) if ((*at)->owner == owner) { Sheet *s = *at; *at = s->next; for (Fetch *f = p->fetches; f; f = f->next) if (f->parent == s) f->parent = NULL; css_sheet_free(p, s); any = 1; } else at = &(*at)->next;
    if (any) { p->dirty_rules = 1; page_dirty(p, 1); }
}
void page_stylesheet_text(Page *p, Node *st)
{
    sheets_drop(p, st);
    if (!node_connected(st)) return;
    const char *t = attr(st, N_type);
    if (t && *t && !ieq(t, "text/css")) return;
    int n;
    char *s = node_text_content(st, &n);
    sheet_add(p, css_parse(p, s, n, p->base, 1), st, NULL, attr(st, N_media));
    wf(&p->mem, s);
}
static void link_elem(Page *p, Node *n)
{
    const char *rel = attr(n, N_rel), *h = attr(n, N_href), *m = attr(n, N_media);
    sheets_drop(p, n);
    if (!rel || !h || !*h || !istrstr(rel, "stylesheet") || istrstr(rel, "alternate") || attr(n, N_disabled)) return;
    if (m && *m && !css_media_text(p, m) && !istrstr(m, "width")) return;       /* print sheets are not even loaded */
    char *u = page_resolve(p, h);
    if (!u) return;
    page_fetch(p, WEB_CSS, u, NULL, NULL, NULL, 0, 1)->node = n;
    p->sheet_wait++;
    if (!p->css_wait0) p->css_wait0 = now(p);
    wf(&p->mem, u);
}

/* ---- scripts ------------------------------------------------------------------------------------- */
static int is_js_type(const char *t) { return !t || !*t || ieq(t, "text/javascript") || ieq(t, "application/javascript") || ieq(t, "text/ecmascript") || ieq(t, "application/ecmascript") || ieq(t, "text/jscript") || ieq(t, "application/x-javascript"); }
static void script_run(Page *p, ScriptQ *q)
{
    Node *n = q->node;
    int at = p->npins;
    page_pin(p, n);
    for (ScriptQ **z = &p->scripts; *z; z = &(*z)->next) if (*z == q) { *z = q->next; break; }
    if (q->module) {                                        /* its own scope, strict, await allowed; not if the page has a version for browsers without modules */
        for (Node *k = p->doc; k; k = node_walk(k, p->doc)) if (k->type == ND_ELEM && k->name == N_script && attr(k, N_nomodule)) q->failed = 2;
        if (!q->failed) { Buf b = { &p->mem, NULL, 0, 0 }; bstr(&b, "(async function () { 'use strict'; "); bput(&b, q->src ? q->src : "", q->len); bstr(&b, "\n})();"); wf(&p->mem, q->src); q->src = bdone(&b); q->len = b.n; }
    }
    if (!q->failed) js_run_script(p, q->src ? q->src : "", q->len, q->url ? q->url : p->url, n);
    if (!p->dead && q->url) js_event(p, n, q->failed ? "error" : "load", 0, 0, 0, 0, 0, 0, NULL);
    wf(&p->mem, q->src); wf(&p->mem, q->url); wf(&p->mem, q);
    page_unpin(p, at);
}
/* a script element that is ready to go; from_parser: it was in the document. 1: the parser has to wait */
static int script_start(Page *p, Node *n, int from_parser)
{
    const char *src = attr(n, N_src), *t = attr(n, N_type);
    if (n->script_done || !p->scripts_on || n->ns) return 0;
    if (!src && !n->first) return 0;
    n->script_done = 1;
    int module = t && ieq(t, "module");                    /* one that imports nothing can run; it waits like defer */
    if (!is_js_type(t) && !module) return 0;
    ScriptQ *q = wa(&p->mem, sizeof *q), **at = &p->scripts;
    q->node = n;
    while (*at) at = &(*at)->next;
    *at = q;
    q->module = module;
    if (!src) { q->src = node_text_content(n, &q->len); q->ready = 1; if (module && from_parser) { q->how = 1; return 0; } script_run(p, q); return 0; }
    char *u = page_resolve(p, src);
    q->url = u;
    q->how = attr(n, N_async) || !from_parser ? 2 : attr(n, N_defer) || module ? 1 : 0;
    if (!u) { q->ready = q->failed = 1; return q->how == 0; }
    page_fetch(p, WEB_SCRIPT, u, NULL, NULL, NULL, 0, 1)->node = n;
    return q->how == 0;
}
/* elements that came into the document (each one once) */
static void elem_in(Page *p, Node *n)
{
    n->seen = 1;
    if (n->ns) return;
    switch (n->name) {
    case N_base: { const char *h = attr(n, N_href); char b[WEB_URL_MAX]; if (h && !p->base_seen && web_url_join(p->url, h, b, sizeof b) && (istarts(b, "http") || istarts(p->url, "file:"))) { p->base_seen = 1; wf(&p->mem, p->base); p->base = wdup(&p->mem, b); } break; }
    case N_style: page_stylesheet_text(p, n); break;
    case N_link: link_elem(p, n); break;
    case N_img: page_img_attr(p, n); break;
    case N_input: if (input_kind(n) == IN_IMAGE) page_img_attr(p, n); if (!n->dirty_checked) n->checked = attr(n, N_checked) != NULL; break;
    case N_option: if (!n->dirty_checked) n->checked = attr(n, N_selected) != NULL; break;
    case N_meta: { const char *e = attr(n, N_http_equiv), *c = attr(n, N_content); if (e && c && ieq(e, "refresh")) { const char *u = istrstr(c, "url="); double s = atof(c); if (u && s <= 5 && !p->nav_refresh) { u += 4; while (*u == '\'' || *u == '"' || is_ws((u8)*u)) u++; char *q = wdupn(&p->mem, u, (int)strcspn(u, "'\"")); char *r = page_resolve(p, q); if (r && istarts(r, "http")) { p->nav_refresh = r; p->nav_at = now(p) + s * 1000; } wf(&p->mem, q); } } break; }
    }
    if (attr(n, N_autofocus) && !p->focus) p->focus = n;
}
void page_scan(Page *p, Node *root)
{
    for (Node *n = root; n; ) {
        Node *nx = node_walk(n, root);
        if (n->type == ND_ELEM && !n->seen) elem_in(p, n);
        n = nx;
    }
}
void page_node_added(Page *p, Node *root)                   /* by a script */
{
    if (!node_connected(root)) return;
    page_dirty(p, 1);
    page_scan(p, root);
    if (root->parent && root->parent->type == ND_ELEM && root->parent->name == N_style) page_stylesheet_text(p, root->parent);
    int at = p->npins;
    for (Node *n = root; n; n = node_walk(n, root)) if (n->type == ND_ELEM && n->name == N_script && !n->script_done && !n->parser_made) page_pin(p, n);
    int end = p->npins;
    for (int i = at; i < end && !p->dead; i++) if (node_connected(p->pins[i])) script_start(p, p->pins[i], 0);
    page_unpin(p, at);
}
void page_node_removed(Page *p, Node *root)                 /* already taken out */
{
    page_dirty(p, 1);
    for (Node *n = root; n; n = node_walk(n, root)) {
        n->box = NULL; n->hoverf = n->activef = 0;
        if (n->type != ND_ELEM) continue;
        if (n->name == N_style || n->name == N_link) { sheets_drop(p, n); n->seen = 0; }
        if (n == p->focus) p->focus = NULL;
        if (n == p->hover) p->hover = NULL;
        if (n == p->active) p->active = NULL;
        if (n == p->down_node) p->down_node = NULL;
    }
}

/* ==== the document ======================================================================================= */
static void set_title(Page *p)
{
    Node *h = doc_head(p), *t = h ? find_elem(h, N_title) : NULL;
    if (!t && p->doc) t = find_elem(p->doc, N_title);
    char *s = t ? node_text_content(t, NULL) : wdup(&p->mem, ""), *c = collapse_ws(&p->mem, s);
    wf(&p->mem, s);
    if (p->title && !strcmp(p->title, c)) { wf(&p->mem, c); return; }
    wf(&p->mem, p->title);
    p->title = c;
    if (p->host.title) p->host.title(p->host.ctx, p, c);
}
void page_title_changed(Page *p) { set_title(p); }
static void check_done(Page *p)
{
    if (p->parsing || p->dead) return;
    if (!p->dcl_fired) {
        for (ScriptQ *q = p->scripts; q; q = q->next) if (q->how == 1) { if (!q->ready) return; script_run(p, q); if (p->dead) return; q = p->scripts; if (!q) break; if (q->how == 1 && !q->ready) return; if (q->how == 1) { check_done(p); return; } }
        p->dcl_fired = 1;
        js_event(p, p->doc, "readystatechange", 0, 0, 0, 0, 0, 0, NULL);
        js_event(p, p->doc, "DOMContentLoaded", 1, 0, 0, 0, 0, 0, NULL);
        if (p->dead) return;
        set_title(p);
        if (p->frag) p->frag_wait = 1;
    }
    if (!p->load_fired) {
        for (Fetch *f = p->fetches; f; f = f->next) if (f->kind != WEB_XHR) return;
        if (p->scripts) return;
        p->load_fired = 1; p->complete = 1;
        js_event(p, p->doc, "readystatechange", 0, 0, 0, 0, 0, 0, NULL);
        js_window_event(p, "load");
        if (!p->dead) js_window_event(p, "pageshow");
        if (!p->dead) page_repaint(p);
    }
}
static void parse_on(Page *p)                               /* until the end or a script that must run first */
{
    while (p->parsing && !p->dead) {
        Node *s = parser_run(p->parser, 1);
        page_scan(p, p->doc);
        page_dirty(p, 1);
        if (!s) { parser_free(p->parser); p->parser = NULL; p->parsing = 0; break; }
        if (script_start(p, s, 1)) return;                  /* web_fetched comes back here */
    }
    set_title(p);
    check_done(p);
}
void js_document_write(Page *p, const char *s, int n)
{
    if (p->parser) { parser_write(p->parser, s, n); return; }
    Node *b = doc_body(p);                                  /* after loading it would replace the page: it is added at the end instead */
    if (b) { Node *f = node_new(p, ND_FRAG, 0); html_fragment(p, f, b, s, n); Node *first = f->first; while (f->first) node_append(b, f->first); node_free_tree(f); for (Node *k = first; k; k = k->next) page_node_added(p, k); }
}
static void run_scripts(Page *p)                            /* those that have arrived */
{
    for (ScriptQ *q = p->scripts, *nx; q && !p->dead; q = nx) {
        nx = q->next;
        if (!q->ready || q->how == 1) continue;
        int parser = q->how == 0;
        if (parser && p->sheet_wait && now(p) - p->css_wait0 < 3000) { p->busy_until = now(p) + 50; return; }      /* styles come first */
        script_run(p, q);
        if (p->dead) return;
        if (parser) parse_on(p);
        nx = p->scripts;                                    /* the list may be a different one now */
    }
    if (!p->dead) check_done(p);
}
static void plain_text(Page *p, const char *s, int n)
{
    static const char h[] = "<!DOCTYPE html><html><head><style>body{margin:10px}pre{white-space:pre-wrap;font:13px monospace}</style></head><body><pre></pre></body></html>";
    parser_feed(p->parser, h, (int)sizeof h - 1);
    parser_run(p->parser, 1);
    Node *pre = find_elem(p->doc, N_pre);
    if (pre) node_append(pre, node_text(p, s, n));
}
static void deliver(Page *p, Fetch *f, const web_response *r)
{
    int ok = r->status >= 200 && r->status < 300 && (r->data || !r->len), kind = f->kind;
    int at = p->npins;
    p->nloading--;
    if (f->node) page_pin(p, f->node);
    if (!ok && kind != WEB_XHR && !istarts(f->url, "data:")) page_log(p, "%s: %s", f->url, r->error ? r->error : r->status ? "not found" : "no answer");
    if (kind == WEB_IMAGE && f->img) {
        Image *im = f->img;
        im->state = ok && picture(p, r->data, r->len, im) ? 2 : 3;
        fetch_free(p, f);
        image_done(p, im);
    } else if (kind == WEB_CSS) {
        Sheet *par = f->parent;
        Node *n = f->node;
        int nest = f->media_no;
        if (p->sheet_wait) p->sheet_wait--;
        if (ok && r->type && *r->type && !istrstr(r->type, "css") && !istrstr(r->type, "plain") && !istrstr(r->type, "octet") && istarts(p->url, "http")) { page_log(p, "%s is no style sheet (%s)", f->url, r->type); ok = 0; }
        if (ok && n && node_connected(n)) {
            Buf b = { &p->mem, NULL, 0, 0 };
            const char *cs = r->type ? istrstr(r->type, "charset=") : NULL;
            decode_charset(&p->mem, r->data, r->len, cs ? cs + 8 : NULL, &b);
            Sheet *s = css_parse(p, bdone(&b), b.n, r->url ? r->url : f->url, 1);
            s->order = nest;
            sheet_add(p, s, n, par, par ? NULL : attr(n, N_media));
            wf(&p->mem, b.p);
        }
        fetch_free(p, f);
        if (n && !nest) js_event(p, n, ok ? "load" : "error", 0, 0, 0, 0, 0, 0, NULL);
        page_dirty(p, 1);
    } else if (kind == WEB_SCRIPT) {
        for (ScriptQ *q = p->scripts; q; q = q->next) if (q->node == f->node) {
            q->ready = 1; q->failed = !ok;
            if (ok) { Buf b = { &p->mem, NULL, 0, 0 }; const char *cs = r->type ? istrstr(r->type, "charset=") : NULL; decode_charset(&p->mem, r->data, r->len, cs ? cs + 8 : NULL, &b); q->src = bdone(&b); q->len = b.n; }
        }
        fetch_free(p, f);
    } else if (kind == WEB_XHR) { js_xhr_done(p, f, r); if (!p->dead) fetch_free(p, f); }
    else fetch_free(p, f);
    if (p->dead) return;
    page_unpin(p, at);
    run_scripts(p);
}

/* ==== forms ================================================================================================= */
Node *form_of(Node *n)
{
    const char *f = attr(n, N_form);
    if (f) return by_id(n->pg, name_find(&n->pg->names, f, (int)strlen(f)));
    for (Node *a = n->parent; a; a = a->parent) if (a->type == ND_ELEM && a->name == N_form) return a;
    return n->form_owner && node_connected(n->form_owner) && node_connected(n) ? n->form_owner : NULL;
}
const char *field_value(Node *n)
{
    if (n->dirty_value && n->value) return n->value;
    if (n->name == N_textarea) { char *t = node_text_content(n, NULL); if (n->value && !strcmp(n->value, t)) wf(&n->pg->mem, t); else { wf(&n->pg->mem, n->value); n->value = t; } return n->value; }      /* the same pointer as long as the text is the same */
    const char *v = attr(n, N_value);
    if (!v && n->name == N_input && (input_kind(n) == IN_CHECK || input_kind(n) == IN_RADIO)) return "on";
    return v ? v : "";
}
void field_set(Page *p, Node *n, const char *v)
{
    char *c = wdup(&p->mem, v);
    if (n->name != N_textarea) { int k = 0; for (char *s = c; *s; s++) if (*s != '\n' && *s != '\r') c[k++] = *s; c[k] = 0; }
    wf(&p->mem, n->value);
    n->value = c; n->dirty_value = 1;
    n->caret = n->sel = (int)strlen(c);
    page_repaint(p);
}
Node *select_option(Node *sel, int idx)
{
    if (!sel) return NULL;
    for (Node *o = node_walk(sel, sel); o; o = node_walk(o, sel)) if (o->type == ND_ELEM && o->name == N_option && !idx--) return o;
    return NULL;
}
int select_index(Node *sel)
{
    int first = -1, i = 0, last = -1;
    for (Node *o = node_walk(sel, sel); o; o = node_walk(o, sel)) if (o->type == ND_ELEM && o->name == N_option) { if (o->checked) last = i; if (first < 0 && !attr(o, N_disabled)) first = i; i++; }
    const char *sz = attr(sel, N_size);
    return last >= 0 ? last : attr(sel, N_multiple) || (sz && atoi(sz) > 1) ? -1 : first;
}
void page_choose(Page *p, Node *sel, int idx) { int i = 0; for (Node *o = node_walk(sel, sel); o; o = node_walk(o, sel)) if (o->type == ND_ELEM && o->name == N_option) { o->checked = i++ == idx; o->dirty_checked = 1; } restyle(p); }
static int same_group(Node *a, Node *b) { const char *x = attr(a, N_name), *y = attr(b, N_name); return x && y && *x && !strcmp(x, y) && form_of(a) == form_of(b); }
void page_check(Page *p, Node *n, int on)
{
    if (on && input_kind(n) == IN_RADIO && attr(n, N_name)) for (Node *q = p->doc; q; q = node_walk(q, p->doc)) if (q != n && q->type == ND_ELEM && q->name == N_input && input_kind(q) == IN_RADIO && q->checked && same_group(q, n)) { q->checked = 0; q->dirty_checked = 1; }
    n->checked = (u8)(on != 0); n->dirty_checked = 1;
    restyle(p);
}
static const char *option_value(Page *p, Node *o, char **tmp) { const char *v = attr(o, N_value); if (v) return v; char *t = node_text_content(o, NULL); *tmp = collapse_ws(&p->mem, t); wf(&p->mem, t); return *tmp; }
static void urlenc(Buf *b, const char *s) { for (; *s; s++) { int c = (u8)*s; if ((c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || strchr("*-._", c)) bch(b, c); else if (c == ' ') bch(b, '+'); else if (c == '\n' && (s[-1] != '\r')) bstr(b, "%0D%0A"); else bfmt(b, "%%%02X", c); } }
static void put_pair(Buf *b, int mode, const char *bound, const char *k, const char *v)
{
    if (mode == 0) { if (b->n) bch(b, '&'); urlenc(b, k); bch(b, '='); urlenc(b, v); }
    else if (mode == 1) { bfmt(b, "--%s\r\nContent-Disposition: form-data; name=\"", bound); for (; *k; k++) { if (*k == '"') bstr(b, "%22"); else if (*k == '\n') bstr(b, "%0A"); else if (*k != '\r') bch(b, *k); } bstr(b, "\"\r\n\r\n"); bstr(b, v); bstr(b, "\r\n"); }
    else { bstr(b, k); bch(b, '='); bstr(b, v); bstr(b, "\r\n"); }
}
void page_form_data(Page *p, Node *form, Node *by, int mode, const char *bound, void (*fn)(void *, const char *, const char *), void *ctx, Buf *b)
{
    for (Node *n = p->doc; n; n = node_walk(n, p->doc)) {
        if (n->type != ND_ELEM || !(n->name == N_input || n->name == N_select || n->name == N_textarea || n->name == N_button) || form_of(n) != form || is_disabled(n)) continue;
        const char *k = attr(n, N_name);
        int kind = input_kind(n);
        if (!k || !*k) continue;
        if ((n->name == N_button || (n->name == N_input && (kind == IN_SUBMIT || kind == IN_IMAGE || kind == IN_BUTTON || kind == IN_RESET))) && n != by) continue;
        if (n->name == N_input && (kind == IN_CHECK || kind == IN_RADIO) && !n->checked) continue;
        if (n->name == N_select) {
            int cur = attr(n, N_multiple) ? -2 : select_index(n), i = 0;
            for (Node *o = node_walk(n, n); o; o = node_walk(o, n)) if (o->type == ND_ELEM && o->name == N_option) { if ((cur == -2 ? o->checked : i == cur) && !attr(o, N_disabled)) { char *t = NULL; const char *v = option_value(p, o, &t); if (fn) fn(ctx, k, v); else put_pair(b, mode, bound, k, v); wf(&p->mem, t); } i++; }
            continue;
        }
        const char *v = n->name == N_button ? (attr(n, N_value) ? attr(n, N_value) : "") : field_value(n);
        if (fn) fn(ctx, k, v); else put_pair(b, mode, bound, k, v);
    }
}
int page_submit(Page *p, Node *form, Node *by, int ask)
{
    int at = p->npins;
    page_pin(p, form);
    if (by) page_pin(p, by);
    if (ask) {
        if (!attr(form, name_of(&p->names, "novalidate", 10))) for (Node *n = p->doc; n; n = node_walk(n, p->doc)) if (n->type == ND_ELEM && attr(n, N_required) && form_of(n) == form && !is_disabled(n)) {
            int k = input_kind(n), empty = n->name == N_input && (k == IN_CHECK || k == IN_RADIO) ? !n->checked : n->name == N_select ? 0 : !*field_value(n);
            if (n->name == N_input && k == IN_RADIO && empty) for (Node *q = p->doc; q; q = node_walk(q, p->doc)) if (q->type == ND_ELEM && q->name == N_input && q->checked && same_group(q, n)) empty = 0;
            if (empty) { page_set_focus(p, n); page_scroll_node(p, n, 2); if (p->host.dialog) p->host.dialog(p->host.ctx, p, 0, "Please fill in this field.", NULL, NULL, 0); page_unpin(p, at); return 0; }
        }
        if (!js_event(p, form, "submit", 1, 1, 0, 0, 0, 0, NULL) || p->dead) { if (!p->dead) page_unpin(p, at); return 0; }
    }
    int fa = name_of(&p->names, "formaction", 10), fm = name_of(&p->names, "formmethod", 10);
    const char *act = by && attr(by, fa) ? attr(by, fa) : attr(form, N_action), *m = by && attr(by, fm) ? attr(by, fm) : attr(form, N_method), *enc = attr(form, N_enctype), *tg = attr(form, N_target);
    int post = m && ieq(m, "post"), mode = enc && ieq(enc, "multipart/form-data") ? 1 : enc && ieq(enc, "text/plain") ? 2 : 0;
    char bound[40] = "", ct[100] = "application/x-www-form-urlencoded";
    if (m && ieq(m, "dialog")) { for (Node *d = form; d; d = d->parent) if (d->type == ND_ELEM && d->name == N_dialog) { attr_del(d, N_open); page_dirty(p, 1); } page_unpin(p, at); return 1; }
    if (!post) mode = 0;
    if (mode == 1) { u32 r[2] = { 1, 2 }; if (p->host.random) p->host.random(p->host.ctx, r, sizeof r); snprintf(bound, sizeof bound, "----dimensions%08x%08x", r[0], r[1]); snprintf(ct, sizeof ct, "multipart/form-data; boundary=%s", bound); }
    if (mode == 2) strcpy(ct, "text/plain");
    Buf b = { &p->mem, NULL, 0, 0 };
    page_form_data(p, form, by, mode, bound, NULL, NULL, &b);
    if (mode == 1) bfmt(&b, "--%s--\r\n", bound);
    bdone(&b);
    char *u = page_resolve(p, act && *act ? act : p->url);
    int fl = (tg && (ieq(tg, "_blank")) ? WEB_NAV_NEWTAB : 0) | (p->user_act ? WEB_NAV_USER : 0);
    if (u && istarts(u, "javascript:")) js_run_script(p, u + 11, (int)strlen(u + 11), p->url, NULL);
    else if (u && (istarts(u, "http") || (istarts(u, "file:") && istarts(p->url, "file:")))) {
        if (!post) { char *q = strpbrk(u, "?#"); if (q) *q = 0; Buf g = { &p->mem, NULL, 0, 0 }; bstr(&g, u); bch(&g, '?'); bput(&g, b.p, b.n); p->host.navigate(p->host.ctx, p, bdone(&g), "GET", NULL, NULL, 0, fl); if (!p->dead) wf(&p->mem, g.p); }
        else p->host.navigate(p->host.ctx, p, u, "POST", ct, b.p, b.n, fl);
    }
    wf(&p->mem, b.p); wf(&p->mem, u);
    page_unpin(p, at);
    return 1;
}
void page_reset_form(Page *p, Node *form)
{
    if (!js_event(p, form, "reset", 1, 1, 0, 0, 0, 0, NULL) || p->dead) return;
    for (Node *n = p->doc; n; n = node_walk(n, p->doc)) if (n->type == ND_ELEM && form_of(n) == form) {
        if (n->name == N_input || n->name == N_textarea) { n->dirty_value = 0; wf(&p->mem, n->value); n->value = NULL; n->dirty_checked = 0; n->checked = attr(n, N_checked) != NULL; n->caret = n->sel = 0; }
        if (n->name == N_select) for (Node *o = node_walk(n, n); o; o = node_walk(o, n)) if (o->type == ND_ELEM && o->name == N_option) { o->checked = attr(o, N_selected) != NULL; o->dirty_checked = 0; }
    }
    page_dirty(p, 1);
}

/* ==== going somewhere ============================================================================================= */
void page_navigate(Page *p, const char *url, int flags)
{
    char *u = page_resolve(p, url);
    if (!u) { page_log(p, "not an address: %s", url); return; }
    if (istarts(u, "javascript:")) {
        char *s = wa(&p->mem, strlen(u));
        int k = 0;
        for (const char *q = u + 11; *q; q++) { unsigned v; if (*q == '%' && sscanf(q + 1, "%2x", &v) == 1 && q[1] && q[2]) { s[k++] = (char)v; q += 2; } else s[k++] = *q; }
        js_run_script(p, s, k, p->url, NULL);
        if (!p->dead) { wf(&p->mem, s); wf(&p->mem, u); }
        return;
    }
    if (flags & WEB_NAV_NEWTAB && !p->user_act) { page_log(p, "blocked: a script wanted to open a window without a click"); wf(&p->mem, u); return; }
    /* the same page with another #place */
    size_t a = strcspn(u, "#"), b = strcspn(p->url, "#");
    if (u[a] == '#' && a == b && !strncmp(u, p->url, a) && !(flags & WEB_NAV_NEWTAB)) {
        wf(&p->mem, p->url); p->url = wdup(&p->mem, u);
        if (p->host.url_changed) p->host.url_changed(p->host.ctx, p, u, flags & WEB_NAV_REPLACE ? 1 : 0);
        restyle(p);                                          /* :target */
        go_fragment(p, u + a + 1);
        js_window_event(p, "hashchange");
    } else if (istarts(u, "http://") || istarts(u, "https://") || istarts(u, "about:") || (istarts(u, "file:") && istarts(p->url, "file:")) || istarts(u, "mailto:"))
        p->host.navigate(p->host.ctx, p, u, "GET", NULL, NULL, 0, flags);
    else page_log(p, "blocked: this page may not open %.200s", u);
    if (!p->dead) wf(&p->mem, u);
}
void page_follow(Page *p, Node *a, int flags)
{
    const char *h = attr(a, N_href), *t = attr(a, N_target);
    if (!h) return;
    if (t && ieq(t, "_blank")) flags |= WEB_NAV_NEWTAB;
    char *c = wdup(&p->mem, h);
    page_navigate(p, c, flags);
    if (!p->dead) wf(&p->mem, c);
}

/* ==== focus, clicks, keys ============================================================================================== */
static int focusable(Node *n)
{
    if (n->type != ND_ELEM || is_disabled(n)) return 0;
    if (n->name == N_input) return input_kind(n) != IN_HIDDEN;
    if (n->name == N_button || n->name == N_select || n->name == N_textarea || n->name == N_summary || is_link(n)) return 1;
    const char *t = attr(n, N_tabindex);
    return t != NULL;
}
void page_set_focus(Page *p, Node *n)
{
    Node *was = p->focus;
    if (was == n) return;
    int at = p->npins;
    if (was) page_pin(p, was);
    if (n) page_pin(p, n);
    p->focus = n;
    p->caret_t0 = now(p); p->caret_on = 1;
    if (p->has_focus_rules) restyle(p); else page_repaint(p);
    if (was) {
        if (is_text_field(was) && was->dirty_value == 2) { was->dirty_value = 1; js_event(p, was, "change", 1, 0, 0, 0, 0, 0, NULL); }
        if (!p->dead) js_event(p, was, "blur", 0, 0, 0, 0, 0, 0, NULL);
        if (!p->dead) js_event(p, was, "focusout", 1, 0, 0, 0, 0, 0, NULL);
    }
    if (n && !p->dead) { js_event(p, n, "focus", 0, 0, 0, 0, 0, 0, NULL); if (!p->dead) js_event(p, n, "focusin", 1, 0, 0, 0, 0, 0, NULL); }
    if (!p->dead) page_unpin(p, at);
}
static void changed(Page *p, Node *n) { int at = p->npins; page_pin(p, n); js_event(p, n, "input", 1, 0, 0, 0, 0, 0, NULL); if (!p->dead) js_event(p, n, "change", 1, 0, 0, 0, 0, 0, NULL); if (!p->dead) page_unpin(p, at); }
/* what a click does by itself; n: the element that was hit */
static void activate(Page *p, Node *n, int mods, int button)
{
    for (Node *a = n; a; a = a->parent) {
        if (a->type != ND_ELEM || a->ns) continue;
        if (is_link(a)) { page_follow(p, a, (p->user_act ? WEB_NAV_USER : 0) | (mods & WEB_CTRL || button == 1 ? WEB_NAV_NEWTAB : 0)); return; }
        if (button == 1) continue;
        if (is_disabled(a)) return;
        if (a->name == N_input || a->name == N_button) {
            int k = a->name == N_button ? (attr(a, N_type) && ieq(attr(a, N_type), "button") ? IN_BUTTON : attr(a, N_type) && ieq(attr(a, N_type), "reset") ? IN_RESET : IN_SUBMIT) : input_kind(a);
            Node *f = form_of(a);
            if ((k == IN_SUBMIT || k == IN_IMAGE) && f) page_submit(p, f, a, 1);
            else if (k == IN_RESET && f) page_reset_form(p, f);
            return;
        }
        if (a->name == N_label) {
            const char *fr = attr(a, N_for_);
            Node *t = NULL;
            if (fr) t = by_id(p, name_find(&p->names, fr, (int)strlen(fr)));
            else for (Node *q = node_walk(a, a); q; q = node_walk(q, a)) if (q->type == ND_ELEM && (q->name == N_input || q->name == N_select || q->name == N_textarea || q->name == N_button)) { t = q; break; }
            if (t && !node_in(n, t) && !is_disabled(t)) { page_set_focus(p, t); if (!p->dead) page_click(p, t, 0, 0, mods); }
            return;
        }
        if (a->name == N_summary && a->parent && a->parent->name == N_details) { Node *d = a->parent; if (attr(d, N_open)) attr_del(d, N_open); else attr_set(d, N_open, ""); page_dirty(p, 1); js_event(p, d, "toggle", 0, 0, 0, 0, 0, 0, NULL); return; }
        if (a->name == N_select || a->name == N_textarea) return;
    }
}
void page_click(Page *p, Node *n, double x, double y, int mods)
{
    if (is_disabled(n)) return;
    int at = p->npins, k = n->type == ND_ELEM && n->name == N_input ? input_kind(n) : -1, was = n->checked;
    Node *old = NULL;
    page_pin(p, n);
    if (k == IN_CHECK) page_check(p, n, !was);
    else if (k == IN_RADIO && !was) { for (Node *q = p->doc; q; q = node_walk(q, p->doc)) if (q->type == ND_ELEM && q->name == N_input && input_kind(q) == IN_RADIO && q->checked && same_group(q, n)) old = q; if (old) page_pin(p, old); page_check(p, n, 1); }
    int go = js_event(p, n, "click", 1, 1, x, y, 0, mods, NULL);
    if (p->dead) return;
    if ((k == IN_CHECK || k == IN_RADIO) && n->checked != was) { if (go) changed(p, n); else { page_check(p, n, was); if (old) page_check(p, old, 1); } }
    else if (go) activate(p, n, mods, 0);
    if (!p->dead) page_unpin(p, at);
}
static void select_popup(Page *p, Node *n)
{
    const char *items[500];
    char *own[500];
    int cnt = 0;
    float x, y;
    page_update(p);
    if (!n->box || !p->host.popup) return;
    for (Node *o; cnt < 500 && (o = select_option(n, cnt)); cnt++) { char *t = node_text_content(o, NULL); own[cnt] = collapse_ws(&p->mem, t); items[cnt] = own[cnt]; wf(&p->mem, t); }
    box_abs_pos(n->box, &x, &y);
    int cur = select_index(n), r = p->host.popup(p->host.ctx, p, items, cnt, cur, (int)x - p->sx, (int)(y + n->box->h) - p->sy, (int)n->box->w);
    if (p->dead) return;
    for (int i = 0; i < cnt; i++) wf(&p->mem, own[i]);
    Node *o = r >= 0 && r != cur ? select_option(n, r) : NULL;
    if (o && !is_disabled(o)) { page_choose(p, n, r); changed(p, n); }
}
static void hover_to(Page *p, Node *n)
{
    if (p->hover == n) return;
    for (Node *a = p->hover; a; a = a->parent) a->hoverf = 0;
    Node *was = p->hover;
    p->hover = n;
    for (Node *a = n; a; a = a->parent) a->hoverf = 1;
    wf(&p->mem, p->hover_link); p->hover_link = NULL;
    for (Node *a = n; a; a = a->parent) if (is_link(a)) { p->hover_link = page_resolve(p, attr(a, N_href)); break; }
    if (p->has_hover_rules) restyle(p);
    int at = p->npins;
    if (was) page_pin(p, was);
    if (n) page_pin(p, n);
    if (was && js_wants(p, "mouseout")) js_event(p, was, "mouseout", 1, 1, 0, 0, 0, 0, NULL);
    if (was && !p->dead && js_wants(p, "mouseleave")) for (Node *a = was; a && !p->dead; a = a->parent) if (a->type == ND_ELEM && !(n && node_in(n, a))) js_event(p, a, "mouseleave", 0, 0, 0, 0, 0, 0, NULL);
    if (n && !p->dead && js_wants(p, "mouseover")) js_event(p, n, "mouseover", 1, 1, 0, 0, 0, 0, NULL);
    if (n && !p->dead && js_wants(p, "mouseenter")) for (Node *a = n; a && !p->dead; a = a->parent) if (a->type == ND_ELEM && !(was && node_in(was, a))) js_event(p, a, "mouseenter", 0, 0, 0, 0, 0, 0, NULL);
    if (!p->dead) page_unpin(p, at);
}
static int cursor_of(Page *p, Hit *h)
{
    if (!h->node) return WEB_CUR_ARROW;
    const Style *st = h->box && h->box->st ? h->box->st : h->node->st;
    if (st && st->cursor) return st->cursor - 1;
    if (is_text_field(h->node)) return WEB_CUR_TEXT;
    (void)p;
    return h->on_text && !(st && st->user_select) ? WEB_CUR_TEXT : WEB_CUR_ARROW;
}
static int word16(int c) { return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || c == '_' || c >= 0xC0; }
static void range_from(Page *p, Node *n, float lx)           /* <input type=range> under the mouse */
{
    double lo = attr(n, N_min) ? atof(attr(n, N_min)) : 0, hi = attr(n, N_max) ? atof(attr(n, N_max)) : 100, st = 1;
    const char *s = attr(n, name_of(&p->names, "step", 4));
    if (s && atof(s) > 0) st = atof(s);
    double t = (lx - n->box->h / 2) / fmax(1, n->box->w - n->box->h), v = lo + (t < 0 ? 0 : t > 1 ? 1 : t) * (hi - lo);
    v = lo + floor((v - lo) / st + .5) * st;
    char b[40];
    snprintf(b, sizeof b, "%.6g", v > hi ? hi : v);
    if (strcmp(b, field_value(n))) { field_set(p, n, b); js_event(p, n, "input", 1, 0, 0, 0, 0, 0, NULL); }
}
int web_mouse(web_page *p, int what, int x, int y, int button, int clicks, int mods)
{
    BEGIN(p, WEB_CUR_ARROW);
    Hit h;
    int at = p->npins;
    page_update(p);
    if (what == 3) { hover_to(p, NULL); END(p); return WEB_CUR_ARROW; }
    hit_test(p, (float)x, (float)y, &h);
    double cx = x / p->zoom, cy = y / p->zoom;
    if (h.node) page_pin(p, h.node);
    p->user_act = 1;
    int gen = p->lay_gen;
#define AGAIN() do { page_update(p); if (p->lay_gen != gen) { gen = p->lay_gen; hit_test(p, (float)x, (float)y, &h); if (h.node) page_pin(p, h.node); } } while (0)      /* scripts ran: the boxes may be other ones */
    if (what == 0) {
        hover_to(p, h.node);
        if (!p->dead && h.node && js_wants(p, "mousemove")) js_event(p, h.node, "mousemove", 1, 1, cx, cy, 0, mods, NULL);
        if (!p->dead) AGAIN();
        if (!p->dead && p->selecting && p->down_node) {
            if (is_text_field(p->down_node) && p->down_node->box) { float bx, by; box_abs_pos(p->down_node->box, &bx, &by); p->down_node->caret = field_at(p, p->down_node->box, (float)(x + p->sx) - bx, (float)(y + p->sy) - by); page_repaint(p); }
            else if (p->down_node->name == N_input && input_kind(p->down_node) == IN_RANGE && p->down_node->box) { float bx, by; box_abs_pos(p->down_node->box, &bx, &by); range_from(p, p->down_node, (float)(x + p->sx) - bx); }
            else if (h.blk >= 0 && p->sel0.blk >= 0 && (h.blk != p->sel1.blk || h.at != p->sel1.at)) { p->sel1.blk = h.blk; p->sel1.at = h.at; page_repaint(p); }
        }
        if (!p->dead) AGAIN();
        if (!p->dead) p->cursor = p->selecting && p->down_node && !is_text_field(p->down_node) ? WEB_CUR_TEXT : cursor_of(p, &h);
    } else if (what == 1) {
        Node *n = h.node;
        p->down_node = n;
        for (Node *a = n; a; a = a->parent) a->activef = 1;
        p->active = n;
        if (p->has_active_rules) restyle(p);
        int go = n ? js_event(p, n, "mousedown", 1, 1, cx, cy, button, mods, NULL) : 1;
        if (!p->dead && go && button == 0) {
            AGAIN();
            n = h.node;
            Node *f = n;
            while (f && !focusable(f)) f = f->parent;
            if (f && f->type != ND_ELEM) f = NULL;
            if (n && is_text_field(n) && !is_disabled(n)) {
                if (n->box) { float bx, by; box_abs_pos(n->box, &bx, &by); int c = field_at(p, n->box, (float)(x + p->sx) - bx, (float)(y + p->sy) - by); n->caret = c; if (!(mods & WEB_SHIFT) || p->focus != n) n->sel = c; if (clicks >= 2) { n->sel = 0; n->caret = (int)strlen(field_value(n)); if (clicks == 2) { const char *s = field_value(n); int a = c, z = c; while (a > 0 && !is_ws((u8)s[a - 1])) a--; while (s[z] && !is_ws((u8)s[z])) z++; n->sel = a; n->caret = z; } } }
                p->selecting = 1; p->sel0.blk = p->sel1.blk = -1;
            } else if (n && n->name == N_input && !n->ns && input_kind(n) == IN_RANGE && !is_disabled(n) && n->box) { p->selecting = 1; range_from(p, n, h.lx); }
            else {
                int sel_ok = !(h.box && h.box->st && h.box->st->user_select);
                if (h.blk >= 0 && sel_ok) {
                    if (mods & WEB_SHIFT && p->sel0.blk >= 0) { p->sel1.blk = h.blk; p->sel1.at = h.at; }
                    else {
                        p->sel0.blk = p->sel1.blk = h.blk; p->sel0.at = p->sel1.at = h.at;
                        Box *b = h.blk < p->nblocks ? p->blocks[h.blk] : NULL;
                        if (b && clicks == 2) { int a = h.at, z = h.at; while (a > 0 && word16(b->txt[a - 1])) a--; while (z < b->ntxt && word16(b->txt[z])) z++; p->sel0.at = a; p->sel1.at = z; }
                        if (b && clicks >= 3) { p->sel0.at = 0; p->sel1.at = b->ntxt; }
                    }
                    p->selecting = clicks < 2;
                } else p->sel0.blk = p->sel1.blk = -1;
            }
            if (!p->dead) page_set_focus(p, f);
            if (!p->dead && f && f->name == N_select && node_in(n, f) && !attr(f, N_multiple) && !(attr(f, N_size) && atoi(attr(f, N_size)) > 1)) { p->down_node = NULL; p->selecting = 0; select_popup(p, f); }
            else if (!p->dead && f && f->name == N_select && (page_update(p), f->box) && f->st) { int a, d; font_metrics(p, f->st, &a, &d); int i = (int)((h.ly - f->box->p[0] - f->box->b[0] + (float)f->scroll_y) / (float)(a + d)); Node *o = select_option(f, i); if (o && !is_disabled(o)) { if (mods & WEB_CTRL && attr(f, N_multiple)) { o->checked = !o->checked; o->dirty_checked = 1; } else page_choose(p, f, i); changed(p, f); } }
            if (!p->dead) page_repaint(p);
        }
    } else if (what == 2) {
        Node *n = h.node, *d = p->down_node;
        int moved = p->sel0.blk >= 0 && (p->sel0.blk != p->sel1.blk || p->sel0.at != p->sel1.at);
        if (d) page_pin(p, d);
        for (Node *a = p->active; a; a = a->parent) a->activef = 0;
        p->active = NULL;
        if (p->has_active_rules) restyle(p);
        p->selecting = 0; p->down_node = NULL;
        if (d && d->type == ND_ELEM && d->name == N_input && !d->ns && input_kind(d) == IN_RANGE) js_event(p, d, "change", 1, 0, 0, 0, 0, 0, NULL);
        if (!p->dead && n) js_event(p, n, "mouseup", 1, 1, cx, cy, button, mods, NULL);
        if (!p->dead && n && d) {
            Node *c = n;                                     /* the click belongs to what both have in common */
            while (c && !node_in(d, c)) c = c->parent;
            if (c && c->type == ND_ELEM && !(moved && clicks < 2 && !is_link(c))) {
                if (button == 0) { if (!moved || n == d) page_click(p, c, cx, cy, mods); if (!p->dead && clicks == 2 && js_wants(p, "dblclick")) js_event(p, c, "dblclick", 1, 1, cx, cy, 0, mods, NULL); }
                else if (button == 1) activate(p, c, mods, 1);
                else if (button == 2) js_event(p, c, "contextmenu", 1, 1, cx, cy, 2, mods, NULL);
            }
        }
    }
    if (p->dead) return WEB_CUR_ARROW;
    p->user_act = 0;
    page_unpin(p, at);
    int c = p->cursor;
    END(p);
    return c;
}
int web_wheel(web_page *p, int x, int y, int dx, int dy)
{
    BEGIN(p, 0);
    Hit h;
    page_update(p);
    hit_test(p, (float)x, (float)y, &h);
    if (h.node && js_wants(p, "wheel")) { int at = p->npins; page_pin(p, h.node); int go = js_event(p, h.node, "wheel", 1, 1, dx / p->zoom, dy / p->zoom, 0, 0, NULL); if (p->dead) return 1; page_unpin(p, at); if (!go) { END(p); return 1; } page_update(p); hit_test(p, (float)x, (float)y, &h); }
    for (Box *b = h.box; b; b = b->parent) {
        if (!box_scrolls(b) || (b->st->ovy == OV_HIDDEN)) continue;
        int vh = (int)(b->h - b->b[0] - b->b[2]), mx = (int)(b->cont_h - b->b[0]) - vh, vw = (int)(b->w - b->b[1] - b->b[3]), mw = (int)(b->cont_w - b->b[3]) - vw, ny = b->node->scroll_y + dy, nx = b->node->scroll_x + dx;
        if (b->type == B_REPL) { if (b->node->name != N_textarea && b->node->name != N_select) continue; if (b->node->name == N_textarea) { int *l, nl = field_lines(p, b->node, b->st, b->w - b->p[1] - b->p[3] - b->b[1] - b->b[3], &l), a, d; wf(&p->mem, l); font_metrics(p, b->st, &a, &d); mx = nl * (a + d) - vh + 8; } else { int a, d, k = 0; while (select_option(b->node, k)) k++; font_metrics(p, b->st, &a, &d); mx = k * (a + d) - vh + 4; } if (p->focus == b->node) continue; }
        ny = ny > mx ? mx : ny; ny = ny < 0 ? 0 : ny; nx = nx > mw ? mw : nx; nx = nx < 0 ? 0 : nx;
        if (ny != b->node->scroll_y || nx != b->node->scroll_x) { b->node->scroll_y = ny; b->node->scroll_x = nx; page_repaint(p); if (js_wants(p, "scroll")) js_event(p, b->node, "scroll", 0, 0, 0, 0, 0, 0, NULL); if (p->dead) return 1; END(p); return 1; }
    }
    int oy = p->sy, ox = p->sx;
    page_scroll(p, p->sx + dx, p->sy + dy);
    if (p->dead) return 1;
    int r = oy != p->sy || ox != p->sx;
    END(p);
    return r;
}

/* ---- the text boxes ---- */
void page_edit(Page *p, Node *n, const char *ins, int len)   /* replaces the selection */
{
    const char *s = field_value(n);
    int l = (int)strlen(s), a = imin(imin(n->caret, n->sel), l), z = imin(imax(n->caret, n->sel), l);
    const char *mx = attr(n, N_maxlength);
    if (attr(n, N_readonly) || is_disabled(n)) return;
    Buf b = { &p->mem, NULL, 0, 0 };
    bput(&b, s, a);
    int room = mx && atoi(mx) >= 0 && *mx ? atoi(mx) - (l - (z - a)) : 1 << 30, from = b.n;
    for (int i = 0; i < len && room > 0; room--) { int k = i, c = utf8_next(ins, len, &i); if (c == '\r') continue; if (c == '\n' && n->name != N_textarea) continue; if (c < 32 && c != '\n' && c != '\t') continue; bput(&b, ins + k, i - k); }
    int c = a + b.n - from;
    bstr(&b, s + z);
    char *v = bdone(&b);
    wf(&p->mem, n->value);
    n->value = v; n->dirty_value = 2; n->caret = n->sel = c;     /* 2: "change" is due when the focus goes */
    p->caret_t0 = now(p); p->caret_on = 1;
    page_repaint(p);
    if (p->has_focus_rules) p->need_style = 1;
    js_event(p, n, "input", 1, 0, 0, 0, 0, 0, NULL);
}
static int prev_ch(const char *s, int i) { if (i > 0) i--; while (i > 0 && ((u8)s[i] & 0xC0) == 0x80) i--; return i; }
static int next_ch(const char *s, int i) { if (s[i]) i++; while (((u8)s[i] & 0xC0) == 0x80) i++; return i; }
static int field_key(Page *p, Node *n, int key, int mods)
{
    const char *s = field_value(n);
    int len = (int)strlen(s), c = imin(n->caret, len), area = n->name == N_textarea, word = mods & WEB_CTRL, was = c;
    switch (key) {
    case WEB_K_LEFT: if (n->sel != n->caret && !(mods & WEB_SHIFT)) c = imin(n->caret, n->sel); else if (word) { while (c > 0 && is_ws((u8)s[c - 1])) c--; while (c > 0 && !is_ws((u8)s[c - 1])) c--; } else c = prev_ch(s, c); break;
    case WEB_K_RIGHT: if (n->sel != n->caret && !(mods & WEB_SHIFT)) c = imax(n->caret, n->sel); else if (word) { while (s[c] && !is_ws((u8)s[c])) c++; while (is_ws((u8)s[c])) c++; } else c = next_ch(s, c); break;
    case WEB_K_HOME: if (area && !word) { while (c > 0 && s[c - 1] != '\n') c--; } else c = 0; break;
    case WEB_K_END: if (area && !word) { while (s[c] && s[c] != '\n') c++; } else c = len; break;
    case WEB_K_UP: case WEB_K_DOWN: case WEB_K_PGUP: case WEB_K_PGDN: {
        page_update(p);
        if (!area || !n->box) return 0;
        int *l, nl = field_lines(p, n, n->st, n->box->w - n->box->p[1] - n->box->p[3] - n->box->b[1] - n->box->b[3], &l), k = nl - 1, step = key == WEB_K_UP ? -1 : key == WEB_K_DOWN ? 1 : key == WEB_K_PGUP ? -8 : 8;
        while (k > 0 && l[k] > c) k--;
        float x = field_x(p, n, n->st, l[k], c);
        int t = k + step;
        if (t < 0) c = 0; else if (t >= nl) c = len;
        else { int e = l[t + 1], i = l[t]; while (i < e && s[i] != '\n') { int q = next_ch(s, i); if (field_x(p, n, n->st, l[t], q) > x + 1) break; i = q; } c = i; }
        wf(&p->mem, l);
        break;
    }
    case WEB_K_BACK: if (n->caret == n->sel) { n->sel = word ? c : prev_ch(s, c); if (word) { int q = c; while (q > 0 && is_ws((u8)s[q - 1])) q--; while (q > 0 && !is_ws((u8)s[q - 1])) q--; n->sel = q; } } if (n->caret != n->sel) page_edit(p, n, "", 0); return 1;
    case WEB_K_DEL: if (n->caret == n->sel) n->sel = next_ch(s, c); if (n->caret != n->sel) page_edit(p, n, "", 0); return 1;
    case WEB_K_ENTER:
        if (area) { page_edit(p, n, "\n", 1); return 1; }
        { Node *f = form_of(n), *by = NULL; if (n->dirty_value == 2) { n->dirty_value = 1; js_event(p, n, "change", 1, 0, 0, 0, 0, 0, NULL); if (p->dead) return 1; }
          if (f) { for (Node *q = p->doc; q && !by; q = node_walk(q, p->doc)) if (q->type == ND_ELEM && form_of(q) == f && !is_disabled(q) && ((q->name == N_input && (input_kind(q) == IN_SUBMIT || input_kind(q) == IN_IMAGE)) || (q->name == N_button && !(attr(q, N_type) && !ieq(attr(q, N_type), "submit"))))) by = q; if (by) page_click(p, by, 0, 0, 0); else page_submit(p, f, NULL, 1); } }
        return 1;
    default: return 0;
    }
    n->caret = c;
    if (!(mods & WEB_SHIFT)) n->sel = c;
    p->caret_t0 = now(p); p->caret_on = 1;
    if (c != was || !(mods & WEB_SHIFT)) page_repaint(p);
    return 1;
}
static void focus_step(Page *p, int dir)
{
    Node *first = NULL, *prev = NULL, *last = NULL, *hit = NULL;
    int seen = 0;
    page_update(p);
    for (Node *n = p->doc; n; n = node_walk(n, p->doc)) {
        if (n == p->focus) { seen = 1; if (dir < 0) hit = prev; continue; }
        if (!focusable(n) || !n->st || !n->box) continue;
        const char *t = attr(n, N_tabindex);
        if (t && atoi(t) < 0) continue;
        if (!first) first = n;
        if (seen && dir > 0 && !hit) hit = n;
        prev = last = n;
    }
    if (!hit) hit = dir > 0 ? first : last;
    if (!hit) return;
    page_set_focus(p, hit);
    if (p->dead) return;
    if (is_text_field(hit)) { hit->sel = 0; hit->caret = (int)strlen(field_value(hit)); }
    p->sel0.blk = p->sel1.blk = -1;
    page_scroll_node(p, hit, 2);
}
int web_key(web_page *p, int key, const char *name, int mods)
{
    BEGIN(p, 0);
    Node *t = p->focus ? p->focus : doc_body(p);
    int at = p->npins, used = 0;
    p->user_act = 1;
    if (t) page_pin(p, t);
    if (t && !js_event(p, t, "keydown", 1, 1, 0, 0, 0, mods, name)) used = 1;
    if (p->dead) return 1;
    Node *n = p->focus;
    if (!used && key == WEB_K_TAB && !(mods & WEB_CTRL)) { focus_step(p, mods & WEB_SHIFT ? -1 : 1); used = 1; }
    else if (!used && n && is_text_field(n)) used = field_key(p, n, key, mods);
    else if (!used && n && (key == WEB_K_ENTER || key == WEB_K_SPACE)) {
        if (n->name == N_select && key == WEB_K_SPACE) { select_popup(p, n); used = 1; }
        else if (is_link(n) ? key == WEB_K_ENTER : n->name == N_button || n->name == N_input || n->name == N_summary) { page_click(p, n, 0, 0, mods); used = 1; }
    } else if (!used && n && n->name == N_select && (key == WEB_K_UP || key == WEB_K_DOWN)) { int i = select_index(n) + (key == WEB_K_UP ? -1 : 1); Node *o = i >= 0 ? select_option(n, i) : NULL; if (o && !is_disabled(o)) { page_choose(p, n, i); changed(p, n); } used = 1; }
    if (p->dead) return 1;
    int typing = n && is_text_field(n) && (key == WEB_K_SPACE || key == WEB_K_LEFT || key == WEB_K_RIGHT || key == WEB_K_HOME || key == WEB_K_END);
    if (!used && !typing && !(mods & WEB_ALT)) {              /* scrolling with the keyboard */
        int pg = p->vh * 9 / 10, l = (int)(40 * p->zoom);
        used = 1;
        switch (key) { case WEB_K_UP: page_scroll(p, p->sx, p->sy - l); break; case WEB_K_DOWN: page_scroll(p, p->sx, p->sy + l); break; case WEB_K_LEFT: page_scroll(p, p->sx - l, p->sy); break; case WEB_K_RIGHT: page_scroll(p, p->sx + l, p->sy); break; case WEB_K_PGUP: page_scroll(p, p->sx, p->sy - pg); break; case WEB_K_PGDN: page_scroll(p, p->sx, p->sy + pg); break; case WEB_K_SPACE: page_scroll(p, p->sx, p->sy + (mods & WEB_SHIFT ? -pg : pg)); break; case WEB_K_HOME: page_scroll(p, p->sx, 0); break; case WEB_K_END: page_scroll(p, p->sx, 1 << 28); break; default: used = 0; }
    }
    if (p->dead) return 1;
    if (t && js_wants(p, "keyup")) js_event(p, t, "keyup", 1, 1, 0, 0, 0, mods, name);
    if (p->dead) return 1;
    p->user_act = 0;
    page_unpin(p, at);
    END(p);
    return used;
}
int web_text(web_page *p, const char *s)
{
    BEGIN(p, 0);
    int r = 0;
    Node *n = p->focus;
    if (n && is_text_field(n)) { p->user_act = 1; int go = 1; if (js_wants(p, "keypress")) go = js_event(p, n, "keypress", 1, 1, 0, 0, 0, 0, s); if (!p->dead && go && p->focus == n) page_edit(p, n, s, (int)strlen(s)); if (p->dead) return 1; p->user_act = 0; r = 1; }
    END(p);
    return r;
}

/* ==== selection and find ==================================================================================================== */
char *web_selection(web_page *p, int cut)
{
    BEGIN(p, NULL);
    char *r = NULL;
    Node *n = p->focus;
    page_update(p);
    if (n && is_text_field(n) && n->caret != n->sel && input_kind(n) != IN_PASSWORD) {
        const char *s = field_value(n);
        int l = (int)strlen(s), a = imin(imin(n->caret, n->sel), l), z = imin(imax(n->caret, n->sel), l);
        r = wdupn(&p->mem, s + a, z - a);
        if (cut) page_edit(p, n, "", 0);
    } else if (p->sel0.blk >= 0 && p->sel1.blk >= 0) {
        SelPt a = p->sel0, z = p->sel1;
        if (a.blk > z.blk || (a.blk == z.blk && a.at > z.at)) { SelPt t = a; a = z; z = t; }
        Buf b = { &p->mem, NULL, 0, 0 };
        Box *row = NULL;
        for (int i = a.blk; i <= z.blk && i < p->nblocks; i++) {
            Box *k = p->blocks[i];
            int s = i == a.blk ? imin(a.at, k->ntxt) : 0, e = i == z.blk ? imin(z.at, k->ntxt) : k->ntxt;
            if (k->st->user_select) continue;
            Box *r2 = k;
            while (r2 && r2->type != B_ROW) r2 = r2->parent;
            if (i > a.blk && !k->atomic) bstr(&b, r2 && r2 == row ? "\t" : "\n");      /* cells of one row: tabs */
            row = r2;
            for (int c = s; c < e; c++) { u32 u = k->txt[c]; if (u == 0xFFFC || u == 0x200B || u == 0xAD || (u >= 0x202A && u <= 0x202E) || (u >= 0x2066 && u <= 0x2069)) continue; if (u == 0x2028) u = '\n'; if (u == 0xA0) u = ' '; if (u >= 0xD800 && u < 0xDC00 && c + 1 < e) { u = 0x10000 + ((u - 0xD800) << 10) + (k->txt[++c] - 0xDC00u); } butf(&b, u); }
        }
        if (b.n) r = bdone(&b); else wf(&p->mem, b.p);
    }
    if (p->dead) return NULL;
    END(p);
    return r;
}
void web_select_all(web_page *p)
{
    BEGIN(p, );
    page_update(p);
    if (p->focus && is_text_field(p->focus)) { p->focus->sel = 0; p->focus->caret = (int)strlen(field_value(p->focus)); }
    else if (p->nblocks) { p->sel0.blk = 0; p->sel0.at = 0; p->sel1.blk = p->nblocks - 1; p->sel1.at = p->blocks[p->nblocks - 1]->ntxt; }
    page_repaint(p);
    END(p);
}
static int fold16(int c) { return c < 128 ? lower(c) : (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F) ? c + 32 : c == 0xA0 ? ' ' : c; }
int web_find(web_page *p, const char *what, int dir, int *cur)
{
    BEGIN(p, 0);
    if (!what || !*what) { wf(&p->mem, p->find); p->find = NULL; p->nmatch = 0; p->cur_match = -1; page_repaint(p); END(p); return 0; }
    page_update(p);
    if (!p->find || strcmp(p->find, what) || dir == 0) {
        char *w = wdup(&p->mem, what);
        wf(&p->mem, p->find); p->find = w;
        p->nmatch = 0; p->cur_match = -1;
        int n;
        u16 *u = to_utf16(&p->mem, w, (int)strlen(w), &n);
        for (int b = 0; b < p->nblocks && p->nmatch < 5000; b++) {
            Box *k = p->blocks[b];
            for (int i = 0; i + n <= k->ntxt; i++) {
                int q = 0;
                while (q < n && fold16(k->txt[i + q]) == fold16(u[q])) q++;
                if (q < n) continue;
                GROW(&p->mem, p->matches, p->nmatch, p->capmatch);
                p->matches[p->nmatch].blk = b; p->matches[p->nmatch].a = i; p->matches[p->nmatch++].n = n;
                i += n - 1;
            }
        }
        wf(&p->mem, u);
        if (dir == 0 && cur) dir = 1;                        /* the first one from here on */
        if (p->nmatch && cur) {
            p->cur_match = 0;
            for (int i = 0; i < p->nmatch; i++) { float x, y; box_abs_pos(p->blocks[p->matches[i].blk], &x, &y); if (y + p->blocks[p->matches[i].blk]->h >= (float)p->sy) { p->cur_match = i; break; } }
        }
    } else if (p->nmatch) p->cur_match = (p->cur_match + (dir < 0 ? p->nmatch - 1 : 1)) % p->nmatch;
    if (p->cur_match >= 0 && p->cur_match < p->nmatch && cur) {
        Match *m = &p->matches[p->cur_match];
        Box *k = p->blocks[m->blk];
        float x, y;
        box_abs_pos(k, &x, &y);
        for (int i = 0; i < k->nfr; i++) if (k->fr[i].k == F_TEXT && k->fr[i].a + k->fr[i].n > m->a) { y += k->fr[i].y; break; }
        if (y < (float)p->sy + 60 || y > (float)(p->sy + p->vh - 60)) page_scroll(p, p->sx, (int)y - p->vh / 3);
    }
    if (p->dead) return 0;
    if (cur) *cur = p->cur_match + 1;
    page_repaint(p);
    int r = p->nmatch;
    END(p);
    return r;
}

/* ==== the entry points =============================================================================================================== */
web_page *web_new(const web_host *h, const char *url, int w, int hgt, double zoom, int scripts)
{
    Page *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->host = *h; p->mem.limit = web_mem_limit; p->vw = imax(w, 1); p->vh = imax(hgt, 1); p->zoom = zoom > .1 && zoom < 10 ? zoom : 1; p->scripts_on = scripts;
    BEGIN(p, p);
    names_init(&p->names, &p->mem);
    char u[WEB_URL_MAX];
    p->url = wdup(&p->mem, web_url_join(NULL, url, u, sizeof u) ? u : "about:blank");
    p->base = wdup(&p->mem, p->url);
    const char *f = strchr(p->url, '#');
    if (f && f[1]) p->frag = wdup(&p->mem, f + 1);
    p->doc = node_new(p, ND_DOC, 0);
    p->sel0.blk = p->sel1.blk = p->cur_match = -1;
    p->win_focus = 1; p->sa.m = p->la.m = &p->mem;
    p->title = wdup(&p->mem, "");
    END(p);
    return p;
}
void web_free(web_page *p)
{
    if (!p) return;
    mem_free_all(&p->mem);
    free(p);
}
void web_load(web_page *p, const void *data, int len, const char *ctype)
{
    BEGIN(p, );
    p->parser = parser_new(p, NULL);
    p->parsing = 1;
    if (ctype && istarts(ctype, "image/")) {
        Image *im = wa(&p->mem, sizeof *im);
        im->url = wdup(&p->mem, p->url); im->next = p->images; p->images = im;
        im->state = picture(p, data, len, im) ? 2 : 3;
        static const char h[] = "<!DOCTYPE html><style>body{margin:0;background:#1b130d;color:#f3e6d6}img{display:block;margin:auto}</style><body>";
        parser_feed(p->parser, h, (int)sizeof h - 1);
        parser_run(p->parser, 1);
        Node *b = doc_body(p);
        if (b && im->state == 2) { Node *n = node_new(p, ND_ELEM, N_img); n->img = im; n->seen = 1; node_append(b, n); }
        else if (b) { static const char m[] = "This picture cannot be shown."; node_append(b, node_text(p, m, (int)sizeof m - 1)); }
    } else {
        int n;
        char *s = html_decode(p, data, len, ctype, &n);
        int html = !ctype || !*ctype || istrstr(ctype, "html") || istrstr(ctype, "xml") || istrstr(ctype, "svg");
        if (html) parser_feed(p->parser, s, n); else plain_text(p, s, n);
        wf(&p->mem, s);
    }
    parse_on(p);
    if (p->dead) return;
    END(p);
}
void web_fetched(web_page *p, int id, const web_response *r)
{
    BEGIN(p, );
    for (Fetch *f = p->fetches; f; f = f->next) if (f->id == id && !f->local) { deliver(p, f, r); break; }
    if (p->dead) return;
    END(p);
}
void web_resize(web_page *p, int w, int h)
{
    BEGIN(p, );
    if (w != p->vw || h != p->vh) {
        p->vw = imax(w, 1); p->vh = imax(h, 1);
        p->dirty_rules = 1;                                  /* media queries */
        page_dirty(p, 1);
        js_window_event(p, "resize");
    }
    if (p->dead) return;
    END(p);
}
void web_zoom(web_page *p, double z)
{
    BEGIN(p, );
    if (z > .2 && z < 6 && z != p->zoom) { page_update(p); double at = p->doc_h > 0 ? p->sy / p->doc_h : 0; p->zoom = z; p->dirty_rules = 1; page_dirty(p, 1); page_update(p); p->sy = (int)(at * p->doc_h); clamp_scroll(p); js_window_event(p, "resize"); if (p->dead) return; }
    END(p);
}
int web_tick(web_page *p)
{
    BEGIN(p, -1);
    for (int n = 0; n < 1000; n++) {                          /* answers that need nobody: data: addresses, refused ones */
        Fetch *f = p->fetches;
        while (f && !f->local) f = f->next;
        if (!f) break;
        web_response r = { f->local == 1 ? 200 : 0, NULL, f->type, NULL, f->data, f->len, "refused" };
        char *data = f->data, *type = f->type;                /* deliver frees f */
        f->data = f->type = NULL; r.url = NULL; f->local = 0;
        deliver(p, f, &r);
        if (p->dead) return -1;
        wf(&p->mem, data); wf(&p->mem, type);
    }
    run_scripts(p);
    if (p->dead) return -1;
    js_timers(p);
    if (p->dead) return -1;
    double t = now(p);
    int next_ = -1;
    if (p->nav_refresh && t >= p->nav_at) { char *u = p->nav_refresh; p->nav_refresh = NULL; p->host.navigate(p->host.ctx, p, u, "GET", NULL, NULL, 0, WEB_NAV_REPLACE); if (p->dead) return -1; wf(&p->mem, u); }
    if (p->frag_wait && !p->sheet_wait) { p->frag_wait = 0; go_fragment(p, p->frag); if (p->dead) return -1; wf(&p->mem, p->frag); p->frag = NULL; }
    if (p->focus && is_text_field(p->focus) && p->win_focus) { int on = ((int)((t - p->caret_t0) / 530) & 1) == 0; if (on != p->caret_on) { p->caret_on = on; page_repaint(p); } next_ = 530 - (int)fmod(t - p->caret_t0, 530) + 1; }
#define SOON(ms) do { int m_ = (ms); if (m_ < 1) m_ = 1; if (next_ < 0 || m_ < next_) next_ = m_; } while (0)
    for (Timer *q = p->timers; q; q = q->next) SOON(q->raf ? 16 : (int)fmin(q->at - t, 60000));
    for (Fetch *f = p->fetches; f; f = f->next) if (f->local) SOON(1);
    if (p->nav_refresh) SOON((int)(p->nav_at - t));
    if (p->busy_until > t) SOON((int)(p->busy_until - t));
    if (p->sheet_wait) SOON(100);
    if (p->anim) SOON(p->anim);
    if (p->anim) { double q = now(p); if (q >= p->anim_at) { p->anim_at = q + p->anim; inval(p); p->need_paint = 1; } }
    END(p);
    return next_;
#undef SOON
}
void web_paint(web_page *p, web_canvas *cv, int x, int y)
{
    if (p->dead) { for (int j = imax(0, y); j < cv->h && j < y + p->vh; j++) for (int i = imax(0, x); i < cv->w && i < x + p->vw; i++) cv->px[(size_t)j * (size_t)cv->stride + (size_t)i] = 0xFFFFFF; return; }
    BEGIN(p, );
    if (p->sheet_wait && p->css_wait0 && now(p) - p->css_wait0 < 3000 && !p->load_fired) {      /* no flash of the page without its styles */
        for (int j = imax(0, y); j < cv->h && j < y + p->vh; j++) for (int i = imax(0, x); i < cv->w && i < x + p->vw; i++) cv->px[(size_t)j * (size_t)cv->stride + (size_t)i] = 0xFFFFFF;
    } else { page_update(p); paint_page(p, cv, x, y); p->need_paint = 0; }
    END(p);
}
int web_dead(web_page *p) { return p->dead; }
int web_loading(web_page *p) { return p->dead ? 0 : p->nloading; }
const char *web_url(web_page *p) { return p->url ? p->url : ""; }
const char *web_title(web_page *p) { return p->title ? p->title : ""; }
void web_doc_size(web_page *p, int *w, int *h) { *w = p->vw; *h = p->vh; BEGIN(p, ); page_update(p); *w = (int)p->doc_w; *h = imax((int)p->doc_h, 1); END(p); }
void web_scroll_pos(web_page *p, int *x, int *y) { *x = p->sx; *y = p->sy; }
void web_scroll_to(web_page *p, int x, int y) { BEGIN(p, ); page_scroll(p, x, y); if (p->dead) return; END(p); }
void web_go_fragment(web_page *p, const char *id) { BEGIN(p, ); go_fragment(p, id); if (p->dead) return; END(p); }
void web_set_url(web_page *p, const char *url)
{
    BEGIN(p, );
    char o[WEB_URL_MAX];
    if (web_same_origin(url, p->url) && web_url_join(NULL, url, o, sizeof o) && strcmp(o, p->url)) {
        size_t a = strcspn(o, "#"), b = strcspn(p->url, "#");
        int frag = a == b && !strncmp(o, p->url, a);
        wf(&p->mem, p->url); p->url = wdup(&p->mem, o);
        if (!p->base_seen) { wf(&p->mem, p->base); p->base = wdup(&p->mem, o); }
        restyle(p);
        js_window_event(p, "popstate");
        if (p->dead) return;
        if (frag) { if (o[a]) go_fragment(p, o + a + 1); js_window_event(p, "hashchange"); if (p->dead) return; }
    }
    END(p);
}
void web_set_referrer(web_page *p, const char *r) { BEGIN(p, ); wf(&p->mem, p->referrer); p->referrer = r ? wdup(&p->mem, r) : NULL; END(p); }
const char *web_hover_link(web_page *p) { return p->dead ? NULL : p->hover_link; }
int web_editing(web_page *p) { return !p->dead && p->focus && is_text_field(p->focus); }
void web_focus(web_page *p, int on) { if (p->dead) return; p->win_focus = on; BEGIN(p, ); p->caret_t0 = now(p); p->caret_on = 1; page_repaint(p); js_window_event(p, on ? "focus" : "blur"); if (p->dead) return; END(p); }
void web_mem_free(web_page *p, void *m) { if (!p->dead) wf(&p->mem, m); }
size_t web_mem_used(web_page *p) { return p->mem.used; }
char *web_eval(web_page *p, const char *s) { BEGIN(p, NULL); char *r = js_eval_text(p, s); if (p->dead) return NULL; END(p); return r; }
char *web_dump_dom(web_page *p) { BEGIN(p, NULL); Buf b = { &p->mem, NULL, 0, 0 }; html_serialize(&b, p->doc, 0); char *r = bdone(&b); END(p); return r; }
static void dump_box(Page *p, Buf *b, Box *x, int d)
{
    static const char *const tn[] = { "block", "inline", "text", "flex", "grid", "table", "group", "row", "cell", "caption", "replaced", "br", "col" };
    if (d > 60 || !stack_ok(&p->mem)) return;
    if (x->type == B_TEXT) return;
    bfmt(b, "%*s%s", d * 2, "", tn[x->type]);
    if (x->node && x->node->type == ND_ELEM && !x->anon) { bfmt(b, " %s%s", name_str(&p->names, x->node->name), x->pseudo == 1 ? "::before" : x->pseudo == 2 ? "::after" : ""); if (x->node->idn) bfmt(b, "#%s", name_str(&p->names, x->node->idn)); }
    if (x->type != B_INLINE) bfmt(b, " %g,%g %gx%g", x->x, x->y, x->w, x->h);
    bch(b, '\n');
    for (int i = 0; i < x->nln; i++) for (int k = x->ln[i].f0; k < x->ln[i].f0 + x->ln[i].nf; k++) if (x->fr[k].k == F_TEXT) { bfmt(b, "%*sline %d %g,%g w%g \"", d * 2 + 2, "", i, x->fr[k].x, x->fr[k].y, x->fr[k].w); char *t = from_utf16(&p->mem, x->txt + x->fr[k].a, x->fr[k].n, NULL); bstr(b, t); wf(&p->mem, t); bstr(b, "\"\n"); }
    for (Box *c = x->first; c; c = c->next) dump_box(p, b, c, d + 1);
}
char *web_dump_layout(web_page *p) { BEGIN(p, NULL); page_update(p); Buf b = { &p->mem, NULL, 0, 0 }; if (p->root) dump_box(p, &b, p->root, 0); char *r = bdone(&b); END(p); return r; }
