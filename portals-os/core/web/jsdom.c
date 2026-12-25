/*
 * jsdom.c - the document for scripts: wrapper objects of nodes, events,
 * timers, styles, storage, requests. What can be said in JavaScript itself is
 * in prelude.js. A node lives as long as its tree is in the document or a
 * script (or the page itself) still holds one of its nodes; the collector of
 * jsvm.c decides that with js_dom_roots and js_dom_sweep.
 */
#define S_EMPTY CSS_EMPTY_                                   /* js.h has these two names as well */
#define S_CLASS CSS_CLASS_
#include "css.h"
#undef S_EMPTY
#undef S_CLASS
#include "js.h"
#include "prelude.h"

#define F(n) static JV n(RT *rt, JV self, int argc, JV *argv, int magic)
#define UNUSED (void)rt; (void)self; (void)argc; (void)argv; (void)magic
#define THIS_NODE UNUSED; Node *n = node_of(self); Page *p = rt->pg; (void)p; if (!n) return TYPE_ERR("Not a node")
#define FNS(o, ...) do { static const FnDef t_[] = { __VA_ARGS__ }; for (int i_ = 0; i_ < COUNT(t_); i_++) def_fn(rt, o, t_[i_].n, t_[i_].f, t_[i_].argc, t_[i_].magic); } while (0)
typedef struct { const char *n; NativeFn f; u8 argc, magic; } FnDef;

/* storage: for the whole process, by origin (the browser's private window is another process) */
typedef struct { char *k, *v; } Pair;
struct Storage { struct Storage *next; char *origin; int kind; Pair *i; int n, cap; size_t bytes; };
static struct Storage *stores;
#define STORE_MAX (5u << 20)

typedef struct Dom {
    JObj *evt, *node, *elem, *html, *cdata, *text, *comment, *doc, *frag, *doctype, *event, *list, *style, *clist, *storage, *tag[N_KNOWN];
    Listener *win; int depth, kills, dispatching; u32 epoch;
    double turn_t0, busy;
    Node *ranges;
} Dom;
#define DOM(rt) ((Dom *)(rt)->dom)
void js_err_stack(RT *rt, JObj *e);
JObj *js_ctor(RT *rt, const char *name, NativeFn f, int argc, int magic, JObj *proto);

static Node *node_of(JV v) { return is_cls(v, O_NODE) ? OBJ(v)->u : NULL; }
static double css_px(Page *p, double v) { return floor(v / p->zoom * 100 + .5) / 100; }

/* ==== turns: every run of scripts from outside is one, with a time limit ================================ */
static int enter(RT *rt)
{
    Dom *d = DOM(rt);
    if (rt->pg->js_stopped) return 0;
    if (d->depth++) return 1;
    rt->killed = 0; rt->exc = UNDEF;
    d->turn_t0 = rt->pg->host.now(rt->pg->host.ctx);
    rt->deadline = d->turn_t0 + web_script_ms;
    rt->ticks = 20000;
    rt->pg->in_script = 1;
    return 1;
}
static void report(RT *rt, const char *what)                 /* the exception in rt->exc */
{
    JV e = rt->exc;
    rt->exc = UNDEF;
    if (rt->killed) return;
    char *s = to_u8(rt, err_text(rt, e), NULL);
    page_log(rt->pg, "%s%s", what, s);
    wf(rt->m, s);
}
static void leave(RT *rt)
{
    Dom *d = DOM(rt);
    if (d->depth == 1) {
        js_jobs(rt);
        if (rt->killed) {
            page_log(rt->pg, "%s", rt->kill_why);
            if (++d->kills >= 3) { rt->pg->js_stopped = 1; page_log(rt->pg, "This page's scripts were switched off: they hung three times"); }
            rt->killed = 0; rt->exc = UNDEF;
            for (Job *j; (j = rt->jobs); ) { rt->jobs = j->next; wf(rt->m, j); }
            rt->jobs_end = NULL;
        }
        rt->deadline = 1e300;
        double t = rt->pg->host.now(rt->pg->host.ctx);
        d->busy = t - d->turn_t0;
        rt->pg->busy_until = d->busy > 30 ? t + d->busy / 2 : 0;    /* timers wait: the window needs time too */
        rt->pg->in_script = 0;
    }
    d->depth--;
}
void js_microtasks(Page *p) { if (p->js && enter(p->js)) leave(p->js); }

/* ==== nodes ================================================================================================ */
static JV wrap(RT *rt, Node *n)
{
    if (!n) return JNULL;
    if (n->js) return n->js;
    Dom *d = DOM(rt);
    JObj *pr = n->type == ND_TEXT ? d->text : n->type == ND_COMMENT ? d->comment : n->type == ND_DOC ? d->doc : n->type == ND_FRAG ? d->frag : n->type == ND_DOCTYPE ? d->doctype : n->ns ? d->elem : n->name < N_KNOWN && d->tag[n->name] ? d->tag[n->name] : d->html;
    JObj *o = new_obj(rt, O_NODE, pr);
    o->u = n;
    return n->js = mk_obj(o);
}
void js_node_gone(Page *p, Node *n) { (void)p; if (n->js) { OBJ(n->js)->u = NULL; n->js = 0; } }
static void mark_tree(RT *rt, Node *n)
{
    u32 ep = DOM(rt)->epoch;
    Node **todo = NULL;
    int nt = 0, cap = 0;
    for (;;) {
        while (n->parent) n = n->parent;
        if (n->mark != ep) for (Node *root = n; n; n = node_walk(n, root)) {
            n->mark = ep;
            if (n->js) gc_push(rt, n->js);
            for (Listener *l = n->lis; l; l = l->next) gc_push(rt, l->fn);
            if (n->tmpl && n->tmpl->mark != ep) { GROW(rt->m, todo, nt, cap); todo[nt++] = n->tmpl; }
        }
        if (!nt) break;
        n = todo[--nt];
    }
    wf(rt->m, todo);
}
static void root_node(Page *p, Node *n) { if (n) mark_tree(p->js, n); }
void js_dom_roots(RT *rt)
{
    Page *p = rt->pg;
    Dom *d = DOM(rt);
    if (!d) return;
    d->epoch = ++p->mark;
    JObj **all[] = { &d->evt, &d->node, &d->elem, &d->html, &d->cdata, &d->text, &d->comment, &d->doc, &d->frag, &d->doctype, &d->event, &d->list, &d->style, &d->clist, &d->storage };
    for (int i = 0; i < COUNT(all); i++) if (*all[i]) gc_push(rt, mk_obj(*all[i]));
    for (int i = 0; i < N_KNOWN; i++) if (d->tag[i]) gc_push(rt, mk_obj(d->tag[i]));
    for (Listener *l = d->win; l; l = l->next) gc_push(rt, l->fn);
    root_node(p, p->doc); root_node(p, p->focus); root_node(p, p->hover); root_node(p, p->active); root_node(p, p->down_node); root_node(p, p->cur_script);
    for (int i = 0; i < p->npins; i++) root_node(p, p->pins[i]);
    for (ScriptQ *q = p->scripts; q; q = q->next) root_node(p, q->node);
    for (Fetch *f = p->fetches; f; f = f->next) { root_node(p, f->node); if (f->js) gc_push(rt, f->js); }
    for (Timer *t = p->timers; t; t = t->next) { gc_push(rt, t->fn); gc_push(rt, t->args); }
    for (Sheet *s = p->sheets; s; s = s->next) root_node(p, s->owner);
    if (p->parser) parser_roots(p->parser, root_node);
}
void js_dom_sweep(RT *rt)
{
    Page *p = rt->pg;
    if (!DOM(rt)) return;
    u32 ep = DOM(rt)->epoch;
    for (Node *n = p->all; n; n = n->all_next) if (n->mark == ep && n->form_owner && n->form_owner->mark != ep) n->form_owner = NULL;
    for (Node *n = p->all, *x; n; n = x) { x = n->all_next; if (n->mark != ep) { js_node_gone(p, n); node_free_one(n); } }
}

/* ---- small helpers ---- */
static JV u8v(RT *rt, const char *s) { return s ? str_u8(rt, s, (int)strlen(s)) : JNULL; }
static char *txt(RT *rt, JV v, int *n) { JV s = to_str(rt, v); return is_exc(s) ? NULL : to_u8(rt, s, n); }      /* wa'd; NULL: an exception */
#define TXT(s, v) char *s = txt(rt, v, NULL); if (!s) return EXC
static int name_id(Page *p, const char *s, int low)           /* an attribute or element name as a number, made if new */
{
    char t[256];
    int k = 0;
    for (; s[k] && k < 255; k++) { if (is_ws((u8)s[k]) || s[k] == '>' || s[k] == '<' || s[k] == '"' || s[k] == '=') return 0; t[k] = (char)(low ? lower((u8)s[k]) : s[k]); }
    return k ? name_of(&p->names, t, k) : 0;
}
static JObj *list_new(RT *rt) { JObj *a = new_array(rt, 0); a->proto = DOM(rt)->list; return a; }
static int visible_kid(Node *n) { return n->type != ND_DOCTYPE || 1; }
static Node *step(Node *n, int back, int elems) { while (n && ((elems && n->type != ND_ELEM) || !visible_kid(n))) n = back ? n->prev : n->next; return n; }

/* a script changed an attribute */
void js_attr_changed(Page *p, Node *n, int name)
{
    if (n->ns) { page_dirty(p, 0); return; }
    if (n->name == N_img && (name == N_src || name == N_srcset)) page_img_attr(p, n);
    else if (n->name == N_input && name == N_src) page_img_attr(p, n);
    else if ((n->name == N_link || n->name == N_style) && (name == N_href || name == N_rel || name == N_media || name == N_disabled || name == N_type)) { n->seen = 0; if (node_connected(n)) page_scan(p, n); }
    else if (n->name == N_script && name == N_src && node_connected(n) && !n->script_done) page_node_added(p, n);
    else if (n->name == N_input && name == N_checked && !n->dirty_checked) n->checked = attr(n, N_checked) != NULL;
    else if (n->name == N_option && name == N_selected) { n->checked = attr(n, N_selected) != NULL; }
    if (node_connected(n)) page_dirty(p, 1);
}
static void set_attr(Page *p, Node *n, int name, const char *v) { if (!name) return; attr_set(n, name, v); js_attr_changed(p, n, name); }
static void del_attr(Page *p, Node *n, int name) { if (attr(n, name)) { attr_del(n, name); js_attr_changed(p, n, name); } }
static void text_changed(Page *p, Node *n)
{
    if (!node_connected(n)) return;
    Node *u = n->parent;
    if (u && u->type == ND_ELEM && u->name == N_style && !u->ns) page_stylesheet_text(p, u);
    if (u && u->type == ND_ELEM && u->name == N_title && !u->ns) page_title_changed(p);
    page_dirty(p, 0);
}
static void take_out(Page *p, Node *c)
{
    if (!c->parent) return;
    int in = node_connected(c), title = c->parent->type == ND_ELEM && c->parent->name == N_title;
    node_remove(c);
    if (in) page_node_removed(p, c);
    if (in && title) page_title_changed(p);
}
static void put_in(Page *p, Node *to, Node *c, Node *before)
{
    take_out(p, c);
    node_insert(to, c, before);
    if (node_connected(to)) { page_node_added(p, c); if (!p->dead && to->type == ND_ELEM && to->name == N_title) page_title_changed(p); }
}
static JV insert(RT *rt, Node *to, Node *c, Node *before)     /* a node or everything in a fragment */
{
    Page *p = rt->pg;
    if (node_in(to, c)) return TYPE_ERR("HierarchyRequestError: the node contains the place");
    if (c->type == ND_DOC || to->type == ND_TEXT || to->type == ND_COMMENT || to->type == ND_DOCTYPE) return TYPE_ERR("HierarchyRequestError: this node cannot be inserted there");
    if (!node_depth_ok(to, c)) return TYPE_ERR("HierarchyRequestError: the document is nested too deeply");
    if (before == c) before = c->next;
    int at = p->npins;
    page_pin(p, to); page_pin(p, c);
    if (before) page_pin(p, before);
    if (c->type == ND_FRAG) for (Node *k; (k = c->first) && !rt->killed; ) put_in(p, to, k, before && before->parent == to ? before : NULL);
    else put_in(p, to, c, before);
    page_unpin(p, at);
    return rt->killed ? EXC : UNDEF;
}
static void empty(Page *p, Node *n) { while (n->first) take_out(p, n->first); }
static void fragment_scripts(Node *f) { for (Node *k = f; k; k = node_walk(k, f)) if (k->type == ND_ELEM && k->name == N_script) k->script_done = 1; }      /* scripts in innerHTML do not run */
static Node *parse_html(RT *rt, Node *ctx, const char *s, int n)
{
    Page *p = rt->pg;
    Node *f = node_new(p, ND_FRAG, 0);
    int at = p->npins;
    page_pin(p, f);
    html_fragment(p, f, ctx, s, n);
    fragment_scripts(f);
    page_unpin(p, at);
    return f;
}

/* ==== selectors ========================================================================================= */
static Sel *selector(RT *rt, JV v, Arena *a)
{
    int n;
    char *s = txt(rt, v, &n);
    if (!s) return NULL;
    Sel *l = css_parse_selectors(rt->pg, a, s, n);
    if (!l) throw_err(rt, PR_SYNTAXERROR, "'%.200s' is not a valid selector", s);
    wf(rt->m, s);
    return l;
}
F(q_select)                                                   /* 0 querySelector, 1 querySelectorAll, 2 matches, 3 closest */
{
    THIS_NODE;
    Arena a = { rt->m, NULL, 0 };
    Sel *l = selector(rt, ARG(0), &a);
    p->budget = 100000000;
    JV r = magic == 2 ? JFALSE : JNULL;
    if (!l) { arena_free(&a); return EXC; }
    if (magic == 2) r = mk_bool(n->type == ND_ELEM && sel_match_any(p, l, n, n));
    else if (magic == 3) { for (Node *q = n; q; q = q->parent) if (q->type == ND_ELEM && sel_match_any(p, l, q, n)) { r = wrap(rt, q); break; } }
    else {
        JObj *o = magic ? list_new(rt) : NULL;
        for (Node *q = node_walk(n, n); q; q = node_walk(q, n)) if (q->type == ND_ELEM && sel_match_any(p, l, q, n)) { r = wrap(rt, q); if (!o) break; arr_push(rt, o, r); }
        if (o) r = mk_obj(o);
    }
    arena_free(&a);
    return r;
}
F(q_get)                                                      /* 0 byId, 1 tag, 2 class, 3 name */
{
    THIS_NODE;
    TXT(s, ARG(0));
    JObj *o = magic ? list_new(rt) : NULL;
    JV r = JNULL;
    if (magic == 0) { int id = name_find(&p->names, s, (int)strlen(s)); if (id) for (Node *q = node_walk(n, n); q; q = node_walk(q, n)) if (q->idn == id && q->type == ND_ELEM) { r = wrap(rt, q); break; } }
    else if (magic == 1) { int any = !strcmp(s, "*"), id = name_id(p, s, 1); for (Node *q = node_walk(n, n); q; q = node_walk(q, n)) if (q->type == ND_ELEM && (any || q->name == id)) arr_push(rt, o, wrap(rt, q)); }
    else if (magic == 3) { for (Node *q = node_walk(n, n); q; q = node_walk(q, n)) { const char *v = attr(q, N_name); if (v && !strcmp(v, s)) arr_push(rt, o, wrap(rt, q)); } }
    else {
        int want[16], k = 0, bad = 0;
        for (char *t = s; *t; ) { while (is_ws((u8)*t)) t++; char *e = t; while (*e && !is_ws((u8)*e)) e++; if (e > t) { int id = name_find(&p->names, t, (int)(e - t)); if (!id) bad = 1; if (k < 16) want[k++] = id; } t = e; }
        if (k && !bad) for (Node *q = node_walk(n, n); q; q = node_walk(q, n)) if (q->type == ND_ELEM && q->ncls) { int all = 1; for (int i = 0; i < k && all; i++) { int f = 0; for (int c = 0; c < q->ncls; c++) f |= q->cls[c] == want[i]; all = f; } if (all) arr_push(rt, o, wrap(rt, q)); }
    }
    wf(rt->m, s);
    return o ? mk_obj(o) : r;
}

/* ==== geometry ============================================================================================ */
static Box *flow_box(Box *b) { while (b && (b->type == B_INLINE || b->type == B_TEXT || b->type == B_BR)) b = b->parent; return b; }
static int rect_of(Page *p, Node *n, float *r)                /* device pixels in the document */
{
    page_update(p);
    r[0] = r[1] = r[2] = r[3] = 0;
    Box *b = n->box;
    if (!b) return 0;
    float x, y;
    if (b->type != B_INLINE && b->type != B_BR && b->type != B_TEXT) { box_abs_pos(b, &x, &y); r[0] = x; r[1] = y; r[2] = b->w; r[3] = b->h; return 1; }
    Box *c = flow_box(b);
    if (!c) return 0;
    box_abs_pos(c, &x, &y);
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (int i = 0; i < c->nfr; i++) { Box *q = c->fr[i].box; while (q && q != b && q != c) q = q->parent; if (q != b) continue; Frag *f = &c->fr[i]; x0 = fmin2(x0, f->x); y0 = fmin2(y0, f->y); x1 = fmax2(x1, f->x + f->w); y1 = fmax2(y1, f->y + f->h); }
    if (x1 < x0) return 0;
    r[0] = x + x0; r[1] = y + y0; r[2] = x1 - x0; r[3] = y1 - y0;
    return 1;
}
F(n_rect)                                                     /* getBoundingClientRect as [x, y, w, h] */
{
    THIS_NODE;
    float r[4];
    JObj *a = new_array(rt, 0);
    int ok = rect_of(p, n, r);
    for (int i = 0; i < 4; i++) arr_push(rt, a, mk_num(css_px(p, (double)r[i] - (ok && i == 0 ? p->sx : ok && i == 1 ? p->sy : 0))));
    return mk_obj(a);
}
enum { G_OW, G_OH, G_OL, G_OT, G_CW, G_CH, G_CL, G_CT, G_SW, G_SH, G_SL, G_ST };
static Node *offset_parent(Node *n)
{
    if (!n->st || n->st->pos == POS_FIXED || n->name == N_body || n->name == N_html) return NULL;
    for (Node *q = n->parent; q && q->type == ND_ELEM; q = q->parent) if (q->name == N_body || (q->st && q->st->pos != POS_STATIC) || q->name == N_td || q->name == N_th || q->name == N_table) return q;
    return NULL;
}
static int is_root_scroller(Page *p, Node *n) { return n == doc_elem(p) || (n == doc_body(p) && p->quirks); }
F(g_get)
{
    THIS_NODE;
    if (n->type != ND_ELEM) return UNDEF;
    float r[4], o[4];
    rect_of(p, n, r);
    Box *b = n->box;
    int root = is_root_scroller(p, n), inl = b && (b->type == B_INLINE || b->type == B_BR);
    double v = 0;
    switch (magic) {
    case G_OW: v = r[2]; break;
    case G_OH: v = r[3]; break;
    case G_OL: case G_OT: { Node *q = offset_parent(n); v = r[magic == G_OL ? 0 : 1]; if (q && q->name != N_body && q->box) { rect_of(p, q, o); v -= (double)o[magic == G_OL ? 0 : 1] + (double)q->box->b[magic == G_OL ? 3 : 0]; } break; }
    case G_CW: v = root ? p->vw : b && !inl ? r[2] - b->b[1] - b->b[3] : 0; break;
    case G_CH: v = root ? p->vh : b && !inl ? r[3] - b->b[0] - b->b[2] : 0; break;
    case G_CL: v = b && !inl ? b->b[3] : 0; break;
    case G_CT: v = b && !inl ? b->b[0] : 0; break;
    case G_SW: v = root ? fmax(p->doc_w, p->vw) : b && !inl ? fmax2(b->cont_w, r[2] - b->b[1] - b->b[3]) : 0; break;
    case G_SH: v = root ? fmax(p->doc_h, p->vh) : b && !inl ? fmax2(b->cont_h, r[3] - b->b[0] - b->b[2]) : 0; break;
    case G_SL: v = root ? p->sx : n->scroll_x; break;
    case G_ST: v = root ? p->sy : n->scroll_y; break;
    }
    return mk_num(floor(v / p->zoom + .5));
}
F(g_set)
{
    THIS_NODE;
    int ok;
    double v = to_num(rt, ARG(0), &ok);
    if (!ok) return EXC;
    if (!(v > -1e7 && v < 1e7)) v = v > 0 ? 1e7 : 0;
    int d = (int)(v * p->zoom + .5);
    if (n->type != ND_ELEM) return UNDEF;
    if (is_root_scroller(p, n)) page_scroll(p, magic == G_SL ? d : p->sx, magic == G_ST ? d : p->sy);
    else {
        page_update(p);
        Box *b = n->box;
        if (!b || !box_scrolls(b)) return UNDEF;
        int m = magic == G_ST ? (int)(b->cont_h - (b->h - b->b[2])) : (int)(b->cont_w - (b->w - b->b[1]));
        d = d > m ? m : d;
        if (d < 0) d = 0;
        if (magic == G_ST) n->scroll_y = d; else n->scroll_x = d;
        page_repaint(p);
    }
    return UNDEF;
}

/* ==== Node ================================================================================================= */
enum { P_TYPE, P_NAME, P_VALUE, P_PARENT, P_PARENTEL, P_KIDS, P_FIRST, P_LAST, P_PREV, P_NEXT, P_OWNER, P_TEXT, P_CONNECTED, P_CHILDREN, P_FIRSTEL, P_LASTEL, P_NEXTEL, P_PREVEL, P_COUNTEL };
F(n_get)
{
    THIS_NODE;
    switch (magic) {
    case P_TYPE: return mk_num(n->type);
    case P_NAME: {
        if (n->type != ND_ELEM) return str_c(rt, n->type == ND_TEXT ? "#text" : n->type == ND_COMMENT ? "#comment" : n->type == ND_DOC ? "#document" : n->type == ND_FRAG ? "#document-fragment" : name_str(&p->names, n->name));
        char t[260];
        snprintf(t, sizeof t, "%s", name_str(&p->names, n->name));
        if (!n->ns) for (char *c = t; *c; c++) if (*c >= 'a' && *c <= 'z') *c -= 32;
        return intern_c(rt, t);
    }
    case P_VALUE: return n->type == ND_TEXT || n->type == ND_COMMENT ? str_u8(rt, n->text ? n->text : "", n->len) : JNULL;
    case P_PARENT: return wrap(rt, n->parent);
    case P_PARENTEL: return n->parent && n->parent->type == ND_ELEM ? wrap(rt, n->parent) : JNULL;
    case P_KIDS: case P_CHILDREN: { JObj *a = list_new(rt); for (Node *k = step(n->first, 0, magic == P_CHILDREN); k; k = step(k->next, 0, magic == P_CHILDREN)) arr_push(rt, a, wrap(rt, k)); return mk_obj(a); }
    case P_FIRST: return wrap(rt, step(n->first, 0, 0));
    case P_LAST: return wrap(rt, step(n->last, 1, 0));
    case P_PREV: return wrap(rt, step(n->prev, 1, 0));
    case P_NEXT: return wrap(rt, step(n->next, 0, 0));
    case P_OWNER: return n->type == ND_DOC ? JNULL : wrap(rt, p->doc);
    case P_TEXT: { if (n->type == ND_DOC || n->type == ND_DOCTYPE) return JNULL; int l; char *s = node_text_content(n, &l); JV v = str_u8(rt, s, l); wf(rt->m, s); return v; }
    case P_CONNECTED: return mk_bool(node_connected(n));
    case P_FIRSTEL: return wrap(rt, step(n->first, 0, 1));
    case P_LASTEL: return wrap(rt, step(n->last, 1, 1));
    case P_NEXTEL: return wrap(rt, step(n->next, 0, 1));
    case P_PREVEL: return wrap(rt, step(n->prev, 1, 1));
    case P_COUNTEL: { int c = 0; for (Node *k = n->first; k; k = k->next) c += k->type == ND_ELEM; return mk_num(c); }
    }
    return UNDEF;
}
F(n_set)                                                      /* textContent, nodeValue */
{
    THIS_NODE;
    int l = 0;
    char *s = is_nullish(ARG(0)) ? wdup(rt->m, "") : txt(rt, ARG(0), &l);
    if (!s) return EXC;
    if (n->type == ND_TEXT || n->type == ND_COMMENT) { node_set_text(n, s, l); text_changed(p, n); }
    else if (magic == P_TEXT && (n->type == ND_ELEM || n->type == ND_FRAG)) {
        if (n->first && n->first == n->last && n->first->type == ND_TEXT && !n->first->js && l) { node_set_text(n->first, s, l); text_changed(p, n->first); }
        else { empty(p, n); if (l) put_in(p, n, node_text(p, s, l), NULL); }
        if (n->name == N_textarea && !n->dirty_value) page_repaint(p);
    }
    wf(rt->m, s);
    return UNDEF;
}
F(n_insert)                                                   /* 0 appendChild, 1 insertBefore, 2 replaceChild, 3 removeChild, 4 remove */
{
    THIS_NODE;
    if (magic == 4) { int at = p->npins; page_pin(p, n); take_out(p, n); page_unpin(p, at); return UNDEF; }
    Node *c = node_of(ARG(0)), *b = node_of(ARG(1));
    if (!c) return TYPE_ERR("The argument is not a node");
    if (magic == 3) { if (c->parent != n) return TYPE_ERR("NotFoundError: the node is not a child of this one"); take_out(p, c); return argv[0]; }
    if (magic == 1 && !is_nullish(ARG(1)) && (!b || b->parent != n)) return TYPE_ERR("NotFoundError: the reference node is not a child of this one");
    if (magic == 2) { if (!b || b->parent != n) return TYPE_ERR("NotFoundError: the node is not a child of this one"); if (b == c) return argv[1]; Node *nx = b->next == c ? c->next : b->next; CHECK(insert(rt, n, c, b)); (void)nx; if (b->parent == n) take_out(p, b); return argv[1]; }
    CHECK(insert(rt, n, c, magic ? b : NULL));
    return argv[0];
}
F(n_clone) { THIS_NODE; if (n->type == ND_DOC) return TYPE_ERR("Documents cannot be copied"); return wrap(rt, node_clone(n, to_bool(rt, ARG(0)))); }
F(n_contains) { THIS_NODE; Node *q = node_of(ARG(0)); return mk_bool(q && node_in(q, n)); }
F(n_position)
{
    THIS_NODE;
    Node *q = node_of(ARG(0));
    if (!q) return TYPE_ERR("The argument is not a node");
    if (q == n) return mk_num(0);
    if (node_in(q, n)) return mk_num(20);
    if (node_in(n, q)) return mk_num(10);
    Node *r = n;
    while (r->parent) r = r->parent;
    for (Node *k = r; k; k = node_walk(k, r)) { if (k == n) return mk_num(node_in(q, r) ? 4 : 33); if (k == q) return mk_num(2); }
    return mk_num(33);
}

/* ==== Element ================================================================================================ */
F(e_attr)                                                     /* 0 get, 1 set, 2 has, 3 remove, 4 names, 5 toggle, 6 list of [name, value] */
{
    THIS_NODE;
    if (n->type != ND_ELEM) return TYPE_ERR("Not an element");
    if (magic == 4 || magic == 6) { JObj *a = new_array(rt, 0); for (int i = 0; i < n->nattrs; i++) { JV nm = intern_c(rt, name_str(&p->names, n->attrs[i].name)); if (magic == 4) arr_push(rt, a, nm); else { JObj *t = new_array(rt, 0); arr_push(rt, a, mk_obj(t)); arr_push(rt, t, nm); arr_push(rt, t, u8v(rt, n->attrs[i].val)); } } return mk_obj(a); }
    TXT(s, ARG(0));
    int k = magic == 1 || magic == 5 ? name_id(p, s, !n->ns || 1) : 0, l = (int)strlen(s);
    if (!k && (magic == 0 || magic == 2 || magic == 3)) { for (int i = 0; i < l; i++) s[i] = (char)lower((u8)s[i]); k = name_find(&p->names, s, l); }
    wf(rt->m, s);
    if (magic == 1) { if (!k) return throw_err(rt, PR_SYNTAXERROR, "InvalidCharacterError: not an attribute name"); TXT(v, ARG(1)); set_attr(p, n, k, v); wf(rt->m, v); return rt->killed ? EXC : UNDEF; }
    if (magic == 5) { int on = argc > 1 ? to_bool(rt, argv[1]) : !attr(n, k); if (on) { if (!attr(n, k)) set_attr(p, n, k, ""); } else del_attr(p, n, k); return mk_bool(on); }
    if (magic == 0) return k ? u8v(rt, attr(n, k)) : JNULL;
    if (magic == 2) return mk_bool(k && attr(n, k));
    if (k) del_attr(p, n, k);
    return UNDEF;
}
F(e_html_get) { THIS_NODE; Buf b = { rt->m, NULL, 0, 0 }; html_serialize(&b, n, magic); JV v = str_u8(rt, bdone(&b), b.n); wf(rt->m, b.p); return v; }
F(e_html_set)
{
    THIS_NODE;
    int l = 0;
    char *s = is_nullish(ARG(0)) ? wdup(rt->m, "") : txt(rt, ARG(0), &l);
    if (!s) return EXC;
    int at = p->npins;
    page_pin(p, n);
    if (magic) {                                              /* outerHTML */
        Node *up = n->parent;
        if (up) { Node *f = parse_html(rt, up->type == ND_ELEM ? up : doc_body(p) ? doc_body(p) : n, s, l); page_pin(p, f); insert(rt, up, f, n); if (n->parent == up) take_out(p, n); }
    } else {
        Node *to = n->tmpl ? n->tmpl : n, *f = parse_html(rt, n, s, l);
        page_pin(p, f);
        empty(p, to);
        insert(rt, to, f, NULL);
    }
    page_unpin(p, at);
    wf(rt->m, s);
    return rt->killed ? EXC : UNDEF;
}
F(e_adjacent)                                                 /* insertAdjacentHTML */
{
    THIS_NODE;
    TXT(w, ARG(0));
    int l, k = ieq(w, "beforebegin") ? 0 : ieq(w, "afterbegin") ? 1 : ieq(w, "beforeend") ? 2 : ieq(w, "afterend") ? 3 : -1;
    wf(rt->m, w);
    if (k < 0) return throw_err(rt, PR_SYNTAXERROR, "Not a position for insertAdjacentHTML");
    char *s = txt(rt, ARG(1), &l);
    if (!s) return EXC;
    Node *up = k == 0 || k == 3 ? n->parent : n;
    JV r = UNDEF;
    if (up) { int at = p->npins; page_pin(p, n); Node *f = parse_html(rt, up->type == ND_ELEM ? up : n, s, l); page_pin(p, f); r = insert(rt, up, f, k == 0 ? n : k == 1 ? n->first : k == 2 ? NULL : n->next); page_unpin(p, at); }
    wf(rt->m, s);
    return is_exc(r) ? EXC : UNDEF;
}
static void inner_text(Buf *b, Node *n, int pre)
{
    Page *p = n->pg;
    if (!stack_ok(&p->mem)) return;
    if (n->type == ND_TEXT) {
        for (int i = 0; i < n->len; i++) { char c = n->text[i]; if (!pre && is_ws((u8)c)) { if (b->n && b->p[b->n - 1] != ' ' && b->p[b->n - 1] != '\n') bch(b, ' '); } else bch(b, c); }
        return;
    }
    if (n->type == ND_ELEM) {
        if (!n->st || n->st->display == D_NONE || n->name == N_script || n->name == N_style) return;
        if (n->name == N_br) { bch(b, '\n'); return; }
    }
    const Style *s = n->st;
    int blk = s && s->display != D_INLINE && s->display != D_INLINE_BLOCK && s->display != D_CELL && s->display != D_CONTENTS;
    if (blk && b->n && b->p[b->n - 1] == ' ') b->n--;
    if (blk && b->n && b->p[b->n - 1] != '\n') bch(b, '\n');
    for (Node *k = n->first; k; k = k->next) inner_text(b, k, s ? s->wspace == WS_PRE || s->wspace == WS_PRE_WRAP : pre);
    if (s && s->display == D_CELL && n->next) bch(b, '\t');
    if (blk && b->n && b->p[b->n - 1] == ' ') b->n--;
    if (blk && b->n && b->p[b->n - 1] != '\n') bch(b, '\n');
}
F(e_innertext) { THIS_NODE; page_update(p); if (!n->st) return n_get(rt, self, 0, NULL, P_TEXT); Buf b = { rt->m, NULL, 0, 0 }; for (Node *k = n->first; k; k = k->next) inner_text(&b, k, n->st->wspace == WS_PRE || n->st->wspace == WS_PRE_WRAP); while (b.n && is_ws((u8)b.p[b.n - 1])) b.n--; int i = 0; while (i < b.n && is_ws((u8)b.p[i])) i++; JV v = str_u8(rt, b.p ? b.p + i : "", b.n - i); wf(rt->m, b.p); return v; }

/* attributes as properties: kind 0 text, 1 there or not, 2 a number, 3 an address, 4 an element's own */
static const struct { const char *js, *at; u8 kind; const char *tags; } refl[] = {
    { "id", "id", 0, NULL }, { "className", "class", 0, NULL }, { "title", "title", 0, NULL }, { "lang", "lang", 0, NULL }, { "dir", "dir", 0, NULL }, { "hidden", "hidden", 1, NULL }, { "slot", "slot", 0, NULL }, { "accessKey", "accesskey", 0, NULL },
    { "name", "name", 0, " input select textarea button form a img iframe meta map param " }, { "type", "type", 0, " link style script ol ul a source object embed " }, { "alt", "alt", 0, " img input area " },
    { "src", "src", 3, " img script iframe source input audio video embed track " }, { "href", "href", 3, " a area link base " }, { "srcset", "srcset", 0, " img source " }, { "sizes", "sizes", 0, " img source link " }, { "rel", "rel", 0, " a area link form " },
    { "target", "target", 0, " a area base form link " }, { "download", "download", 0, " a area " }, { "media", "media", 0, " link style source " }, { "charset", "charset", 0, " script meta " }, { "content", "content", 0, " meta " }, { "httpEquiv", "http-equiv", 0, " meta " },
    { "htmlFor", "for", 0, " label output " }, { "placeholder", "placeholder", 0, " input textarea " }, { "disabled", "disabled", 1, " input button select textarea option optgroup fieldset link " }, { "readOnly", "readonly", 1, " input textarea " }, { "required", "required", 1, " input select textarea " },
    { "multiple", "multiple", 1, " input select " }, { "autofocus", "autofocus", 1, NULL }, { "defaultChecked", "checked", 1, " input " }, { "defaultSelected", "selected", 1, " option " }, { "async", "async", 1, " script " }, { "defer", "defer", 1, " script " }, { "noModule", "nomodule", 1, " script " }, { "open", "open", 1, " details dialog " },
    { "action", "action", 3, " form " }, { "method", "method", 0, " form " }, { "enctype", "enctype", 0, " form " }, { "noValidate", "novalidate", 1, " form " }, { "autocomplete", "autocomplete", 0, " form input textarea select " }, { "min", "min", 0, " input " }, { "max", "max", 0, " input " }, { "step", "step", 0, " input " }, { "pattern", "pattern", 0, " input " }, { "accept", "accept", 0, " input " },
    { "maxLength", "maxlength", 2, " input textarea " }, { "size", "size", 2, " input select " }, { "rows", "rows", 2, " textarea " }, { "cols", "cols", 2, " textarea " }, { "colSpan", "colspan", 2, " td th " }, { "rowSpan", "rowspan", 2, " td th " }, { "cite", "cite", 3, " blockquote q del ins " }, { "dateTime", "datetime", 0, " time del ins " },
    { "start", "start", 2, " ol " }, { "crossOrigin", "crossorigin", 0, " img script link " }, { "loading", "loading", 0, " img iframe " }, { "referrerPolicy", "referrerpolicy", 0, " a img script link iframe " }, { "integrity", "integrity", 0, " script link " }, { "label", "label", 0, " option optgroup track " }, { "scope", "scope", 0, " th " }, { "align", "align", 0, " div p table td tr th img " }, { "border", "border", 0, " table img " },
};
static int has_tag(Page *p, Node *n, const char *tags) { char t[40]; if (!tags) return 1; if (n->ns) return 0; snprintf(t, sizeof t, " %s ", name_str(&p->names, n->name)); return strstr(tags, t) != NULL; }
F(r_get)
{
    THIS_NODE;
    if (n->type != ND_ELEM || !has_tag(p, n, refl[magic].tags)) return UNDEF;
    const char *v = attr(n, name_of(&p->names, refl[magic].at, (int)strlen(refl[magic].at)));
    if (refl[magic].kind == 1) return mk_bool(v != NULL);
    if (refl[magic].kind == 2) { double d = v ? atof(v) : 0; const char *j = refl[magic].js; return mk_num(v && d == d ? d : *j == 'm' ? -1 : *j == 's' && j[1] == 'i' ? (n->name == N_input ? 20 : 0) : !strcmp(j, "rows") ? 2 : !strcmp(j, "cols") ? 20 : 1); }
    if (refl[magic].kind == 3 && v) { char *u = page_resolve(p, v); JV r = u8v(rt, u ? u : v); wf(rt->m, u); return r; }
    if (!v && !strcmp(refl[magic].js, "method")) v = "get";
    if (!v && !strcmp(refl[magic].js, "action")) v = p->url;
    if (!v && !strcmp(refl[magic].js, "crossOrigin")) return JNULL;
    return u8v(rt, v ? v : "");
}
F(r_set)
{
    THIS_NODE;
    if (n->type != ND_ELEM || !has_tag(p, n, refl[magic].tags)) { add_prop(rt, OBJ(self), intern_c(rt, refl[magic].js), ARG(0), PF_ALL); return UNDEF; }
    int k = name_of(&p->names, refl[magic].at, (int)strlen(refl[magic].at));
    if (refl[magic].kind == 1) { if (to_bool(rt, ARG(0))) { if (!attr(n, k)) set_attr(p, n, k, ""); } else del_attr(p, n, k); return UNDEF; }
    TXT(v, ARG(0));
    set_attr(p, n, k, v);
    wf(rt->m, v);
    return rt->killed ? EXC : UNDEF;
}

enum { E_TAGNAME, E_LOCAL, E_STYLE, E_CLASSLIST, E_DATASET, E_VALUE, E_CHECKED, E_SELECTED, E_SELINDEX, E_FORM, E_WIDTH, E_HEIGHT, E_NATW, E_NATH, E_COMPLETE, E_TEXT, E_CONTENT, E_INDET, E_SELSTART, E_SELEND, E_INPUTTYPE, E_OFFPARENT, E_CURSRC, E_OPTINDEX, E_DEFVALUE };
static JV part(RT *rt, JV self, int i)                        /* style, classList, dataset: made once */
{
    JObj *w = OBJ(self);
    while (w->alen < 3) arr_push(rt, w, UNDEF);
    if (is_undef(w->arr[i])) { Dom *d = DOM(rt); JObj *o = new_obj(rt, i == 0 ? O_STYLE : i == 1 ? O_CLASSLIST : O_DATASET, i == 0 ? d->style : i == 1 ? d->clist : rt->proto[PR_OBJECT]); o->u = w->u; w->arr[i] = mk_obj(o); }
    return w->arr[i];
}
static int option_index(Node *o, Node **sel) { Node *s = o->parent; while (s && !(s->type == ND_ELEM && s->name == N_select)) s = s->parent; *sel = s; if (!s) return 0; int i = 0; for (Node *q = node_walk(s, s); q; q = node_walk(q, s)) if (q->type == ND_ELEM && q->name == N_option) { if (q == o) return i; i++; } return 0; }
static int utf16_at(const char *s, int b) { int i = 0, u = 0, n = (int)strlen(s); while (i < b && i < n) u += utf8_next(s, n, &i) > 0xFFFF ? 2 : 1; return u; }
static int byte_at(const char *s, int u) { int i = 0, k = 0, n = (int)strlen(s); while (k < u && i < n) k += utf8_next(s, n, &i) > 0xFFFF ? 2 : 1; return i; }
static JV opt_value(RT *rt, Node *o) { const char *v = attr(o, N_value); if (v) return u8v(rt, v); char *t = node_text_content(o, NULL), *c = collapse_ws(rt->m, t); JV r = u8v(rt, c); wf(rt->m, t); wf(rt->m, c); return r; }
F(e_get)
{
    THIS_NODE;
    if (n->type != ND_ELEM) return UNDEF;
    int t = n->ns ? 0 : n->name, field = t == N_input || t == N_textarea;
    switch (magic) {
    case E_TAGNAME: return n_get(rt, self, 0, NULL, P_NAME);
    case E_LOCAL: return intern_c(rt, name_str(&p->names, n->name));
    case E_STYLE: return part(rt, self, 0);
    case E_CLASSLIST: return part(rt, self, 1);
    case E_DATASET: return part(rt, self, 2);
    case E_VALUE:
        if (field) return u8v(rt, field_value(n));
        if (t == N_select) { Node *o = select_option(n, select_index(n)); return o ? opt_value(rt, o) : rt->atom[A_empty]; }
        if (t == N_option) return opt_value(rt, n);
        if (t == N_li || t == N_progress || t == N_meter) { const char *v = attr(n, N_value); return mk_num(v ? atof(v) : 0); }
        return t == N_button || t == N_param || t == N_data || t == N_output ? u8v(rt, attr(n, N_value) ? attr(n, N_value) : "") : UNDEF;
    case E_CHECKED: return t == N_input ? mk_bool(n->checked) : UNDEF;
    case E_SELECTED: { if (t != N_option) return UNDEF; Node *s; int i = option_index(n, &s); return mk_bool(n->checked || (s && !attr(s, N_multiple) && select_index(s) == i)); }
    case E_SELINDEX: return t == N_select ? mk_num(select_index(n)) : UNDEF;
    case E_OPTINDEX: { Node *s; return t == N_option ? mk_num(option_index(n, &s)) : UNDEF; }
    case E_FORM: return field || t == N_select || t == N_button || t == N_label || t == N_fieldset || t == N_output ? wrap(rt, form_of(n)) : UNDEF;
    case E_WIDTH: case E_HEIGHT: {
        const char *v = attr(n, magic == E_WIDTH ? N_width : N_height);
        if (t == N_img) { float r[4]; if (rect_of(p, n, r)) return mk_num(floor((double)r[magic == E_WIDTH ? 2 : 3] / p->zoom + .5)); if (v) return mk_num(atoi(v)); return mk_num(n->img && n->img->state == 2 ? (magic == E_WIDTH ? n->img->w : n->img->h) : 0); }
        if (t == N_canvas) return mk_num(v ? atoi(v) : magic == E_WIDTH ? 300 : 150);
        return t == N_iframe || t == N_table || t == N_td || t == N_th || t == N_video || t == N_embed ? u8v(rt, v ? v : "") : UNDEF;
    }
    case E_NATW: case E_NATH: return t == N_img ? mk_num(n->img && n->img->state == 2 ? (magic == E_NATW ? n->img->w : n->img->h) : 0) : UNDEF;
    case E_COMPLETE: return t == N_img ? mk_bool(!n->img || n->img->state >= 2) : UNDEF;
    case E_CURSRC: return t == N_img ? u8v(rt, n->img ? n->img->url : "") : UNDEF;
    case E_TEXT: return t == N_a || t == N_script || t == N_title || t == N_option ? n_get(rt, self, 0, NULL, P_TEXT) : UNDEF;
    case E_CONTENT: return t == N_template ? wrap(rt, n->tmpl) : UNDEF;
    case E_INDET: return t == N_input ? JFALSE : UNDEF;
    case E_SELSTART: case E_SELEND: if (!is_text_field(n)) return JNULL; { const char *s = field_value(n); int a = imin(n->caret, n->sel), z = imax(n->caret, n->sel); return mk_num(utf16_at(s, magic == E_SELSTART ? a : z)); }
    case E_INPUTTYPE: {
        if (t == N_select) return str_c(rt, attr(n, N_multiple) ? "select-multiple" : "select-one");
        if (t == N_textarea) return str_c(rt, "textarea");
        if (t != N_input && t != N_button) { for (int i = 0; i < COUNT(refl); i++) if (!strcmp(refl[i].js, "type")) return r_get(rt, self, 0, NULL, i); return UNDEF; }
        const char *v = attr(n, N_type);
        char b[24];
        if (!v || !*v || strlen(v) > 20) return str_c(rt, t == N_button ? "submit" : "text");
        int i = 0;
        for (; v[i]; i++) b[i] = (char)lower((u8)v[i]);
        b[i] = 0;
        return str_c(rt, b);
    }
    case E_OFFPARENT: page_update(p); return n->box ? wrap(rt, offset_parent(n)) : JNULL;
    case E_DEFVALUE: return t == N_textarea ? n_get(rt, self, 0, NULL, P_TEXT) : t == N_input ? u8v(rt, attr(n, N_value) ? attr(n, N_value) : "") : UNDEF;
    }
    return UNDEF;
}
F(e_set)
{
    static const char *const nm[] = { [E_VALUE] = "value", [E_CHECKED] = "checked", [E_SELECTED] = "selected", [E_SELINDEX] = "selectedIndex", [E_WIDTH] = "width", [E_HEIGHT] = "height", [E_TEXT] = "text", [E_CONTENT] = "content", [E_FORM] = "form" };
    THIS_NODE;
    int t = n->type != ND_ELEM || n->ns ? 0 : n->name, field = t == N_input || t == N_textarea, ok;
    JV v = ARG(0);
    switch (magic) {
    case E_STYLE: { TXT(s, v); set_attr(p, n, N_style, s); wf(rt->m, s); return UNDEF; }
    case E_CLASSLIST: { TXT(s, v); set_attr(p, n, N_class, s); wf(rt->m, s); return UNDEF; }
    case E_VALUE:
        if (field) { char *s = is_nullish(v) ? wdup(rt->m, "") : txt(rt, v, NULL); if (!s) return EXC; if (strcmp(s, field_value(n)) || !n->dirty_value) field_set(p, n, s); wf(rt->m, s); return UNDEF; }
        if (t == N_select) { JV s = to_str(rt, v); CHECK(s); Node *o; int i = 0; for (; (o = select_option(n, i)); i++) if (strict_eq(rt, opt_value(rt, o), s)) break; page_choose(p, n, o ? i : -2); return UNDEF; }
        if (t) { TXT(s, v); set_attr(p, n, N_value, s); wf(rt->m, s); if (t == N_option || t == N_button || t == N_li || t == N_progress || t == N_meter || t == N_param || t == N_data || t == N_output) return UNDEF; }
        break;
    case E_DEFVALUE: { TXT(s, v); set_attr(p, n, N_value, s); wf(rt->m, s); return UNDEF; }
    case E_CHECKED: if (t == N_input) { page_check(p, n, to_bool(rt, v)); return UNDEF; } break;
    case E_SELECTED: if (t == N_option) { Node *s; int i = option_index(n, &s), on = to_bool(rt, v); if (s && on && !attr(s, N_multiple)) page_choose(p, s, i); else { n->checked = (u8)on; n->dirty_checked = 1; page_repaint(p); } return UNDEF; } break;
    case E_SELINDEX: if (t == N_select) { double d = to_num(rt, v, &ok); if (!ok) return EXC; page_choose(p, n, d >= 0 && d < 1e6 ? (int)d : -2); return UNDEF; } break;
    case E_WIDTH: case E_HEIGHT: if (t) { TXT(s, v); set_attr(p, n, magic == E_WIDTH ? N_width : N_height, s); wf(rt->m, s); if (t == N_img || t == N_canvas || t == N_iframe || t == N_table || t == N_td || t == N_th || t == N_video) return UNDEF; } break;
    case E_TEXT: if (t == N_a || t == N_script || t == N_title || t == N_option) return n_set(rt, self, argc, argv, P_TEXT); break;
    case E_INDET: return UNDEF;
    case E_SELSTART: case E_SELEND: if (is_text_field(n)) { double d = to_num(rt, v, &ok); if (!ok) return EXC; int b = byte_at(field_value(n), d >= 0 && d < 1e8 ? (int)d : 0); if (magic == E_SELSTART) { n->sel = b; if (n->caret < b) n->caret = b; } else { n->caret = b; if (n->sel > b) n->sel = b; } page_repaint(p); } return UNDEF;
    case E_INPUTTYPE: { TXT(s, v); set_attr(p, n, N_type, s); wf(rt->m, s); return UNDEF; }
    }
    if (magic < COUNT(nm) && nm[magic]) add_prop(rt, OBJ(self), intern_c(rt, nm[magic]), v, PF_ALL);
    return UNDEF;
}
F(e_do)                                                       /* 0 focus, 1 blur, 2 click, 3 submit, 4 requestSubmit, 5 reset, 6 scrollIntoView, 7 select */
{
    THIS_NODE;
    int at = p->npins;
    if (n->type != ND_ELEM) return UNDEF;
    page_pin(p, n);
    switch (magic) {
    case 0: if (node_connected(n) && !is_disabled(n)) { page_set_focus(p, n); if (!is_obj(ARG(0)) || !to_bool(rt, get_c(rt, argv[0], "preventScroll"))) page_scroll_node(p, n, 2); } break;
    case 1: if (p->focus == n) page_set_focus(p, NULL); break;
    case 2: if (DOM(rt)->dispatching < 30) page_click(p, n, 0, 0, 0); break;
    case 3: page_submit(p, n, NULL, 0); break;
    case 4: page_submit(p, n, node_of(ARG(0)), 1); break;
    case 5: page_reset_form(p, n); break;
    case 6: { int how = 0; if (ARG(0) == JFALSE) how = 2; else if (is_obj(ARG(0))) { JV b = get_c(rt, argv[0], "block"); if (is_str(b)) { char *s = to_u8(rt, b, NULL); how = !strcmp(s, "center") ? 1 : !strcmp(s, "start") ? 0 : 2; wf(rt->m, s); } } page_scroll_node(p, n, how); break; }
    case 7: if (is_text_field(n)) { n->sel = 0; n->caret = (int)strlen(field_value(n)); page_set_focus(p, n); page_repaint(p); } break;
    }
    if (p->dead) return EXC;
    page_unpin(p, at);
    return rt->killed ? EXC : UNDEF;
}

/* ==== classList =============================================================================================== */
F(c_op)                                                       /* 0 add, 1 remove, 2 toggle, 3 contains, 4 replace, 5 values, 6 value */
{
    UNUSED;
    Page *p = rt->pg;
    Node *n = is_cls(self, O_CLASSLIST) ? OBJ(self)->u : NULL;
    if (!n) return TYPE_ERR("Not a class list");
    if (magic == 6) return u8v(rt, attr(n, N_class) ? attr(n, N_class) : "");
    if (magic == 5) { JObj *a = new_array(rt, 0); for (int i = 0; i < n->ncls; i++) arr_push(rt, a, intern_c(rt, name_str(&p->names, n->cls[i]))); return mk_obj(a); }
    int ids[300], k = 0, change = 0, res = 0;
    for (int i = 0; i < n->ncls && k < 256; i++) { int dup = 0; for (int j = 0; j < k; j++) dup |= ids[j] == n->cls[i]; if (!dup) ids[k++] = n->cls[i]; }
    for (int i = 0; i < argc; i++) {
        if (magic == 2 && i) break;
        TXT(s, argv[i]);
        int bad = !*s && magic != 3;
        for (char *c = s; *c; c++) bad |= is_ws((u8)*c) && magic != 3;
        int id = *s && !bad ? name_of(&p->names, s, (int)strlen(s)) : 0, at = -1;
        wf(rt->m, s);
        if (bad) return throw_err(rt, PR_SYNTAXERROR, "A class name must not be empty or contain spaces");
        for (int j = 0; j < k; j++) if (ids[j] == id) at = j;
        if (magic == 3) return mk_bool(at >= 0);
        if (magic == 4) { if (at < 0) return JFALSE; TXT(t, ARG(1)); int id2 = *t ? name_of(&p->names, t, (int)strlen(t)) : 0; wf(rt->m, t); if (id2) { ids[at] = id2; change = 1; } res = 1; break; }
        int add = magic == 0 || (magic == 2 && (argc > 1 && !is_undef(argv[1]) ? to_bool(rt, argv[1]) : at < 0));
        if (add && at < 0 && k < 256) { ids[k++] = id; change = 1; }
        if (!add && at >= 0) { for (int j = at; j + 1 < k; j++) ids[j] = ids[j + 1]; k--; change = 1; }
        if (magic == 2) res = add;
    }
    if (change) { Buf b = { rt->m, NULL, 0, 0 }; for (int i = 0; i < k; i++) { if (i) bch(&b, ' '); bstr(&b, name_str(&p->names, ids[i])); } set_attr(p, n, N_class, bdone(&b)); wf(rt->m, b.p); }
    return magic == 2 || magic == 4 ? mk_bool(res) : UNDEF;
}

/* ==== style ===================================================================================================== */
static int css_name(RT *rt, JV key, char *o, int cap)         /* backgroundColor -> background-color; 0: no property */
{
    if (!is_str(key)) return 0;
    char *s = to_u8(rt, key, NULL);
    int k = 0;
    if (!strcmp(s, "cssFloat")) { snprintf(o, (size_t)cap, "float"); wf(rt->m, s); return css_prop("float", 5); }
    if (istarts(s, "webkit") && s[6] >= 'A' && s[6] <= 'Z') o[k++] = '-';
    for (char *c = s; *c && k < cap - 3; c++) { if (*c >= 'A' && *c <= 'Z' && !(s[0] == '-' && s[1] == '-')) { if (k) o[k++] = '-'; o[k++] = (char)(*c + 32); } else o[k++] = *c; }
    o[k] = 0;
    wf(rt->m, s);
    if (k > 1 && o[0] == '-' && o[1] == 'w' && k > 2 && 0) return 0;
    return k ? css_prop(o, k) : 0;
}
static const char *decl_name(Page *p, const Decl *d) { return d->prop == P_CUSTOM ? name_str(&p->names, d->custom) : css_prop_name(d->prop); }
static JV style_read(RT *rt, JObj *o, const char *name, int prio)
{
    Page *p = rt->pg;
    Node *n = o->u;
    if (!n) return rt->atom[A_empty];
    Buf b = { rt->m, NULL, 0, 0 };
    if (o->u2) { page_update(p); if (prio) return rt->atom[A_empty]; style_get_text(p, n, name, &b); }
    else {
        const char *s = attr(n, N_style);
        Arena a = { rt->m, NULL, 0 };
        int c = 0;
        Decl *d = s ? css_parse_decls(p, &a, s, (int)strlen(s), p->base, &c) : NULL;
        for (int i = c - 1; i >= 0; i--) if (!strcmp(decl_name(p, &d[i]), name)) { if (prio) { if (d[i].important) bstr(&b, "important"); } else css_decl_text(&b, &d[i]); break; }
        arena_free(&a);
    }
    JV v = str_u8(rt, bdone(&b), b.n);
    wf(rt->m, b.p);
    return v;
}
static JV style_write(RT *rt, JObj *o, const char *name, JV val, int important)      /* "" or null removes */
{
    Page *p = rt->pg;
    Node *n = o->u;
    if (!n || o->u2) return UNDEF;
    char *v = is_nullish(val) ? wdup(rt->m, "") : txt(rt, val, NULL);
    if (!v) return EXC;
    const char *s = attr(n, N_style);
    Arena a = { rt->m, NULL, 0 };
    Buf b = { rt->m, NULL, 0, 0 }, one = { rt->m, NULL, 0, 0 };
    int c = 0, k = 0;
    if (*v) { bfmt(&one, "%s:", name); bstr(&one, v); css_parse_decls(p, &a, one.p, one.n, p->base, &k); }
    if (!*v || k == 1) {
        Decl *d = s ? css_parse_decls(p, &a, s, (int)strlen(s), p->base, &c) : NULL;
        for (int i = 0; i < c; i++) {
            const char *dn = decl_name(p, &d[i]);
            size_t l = strlen(name);
            if (!strcmp(dn, name) || (!strncmp(dn, name, l) && dn[l] == '-' && strcmp(name, "color") && strcmp(name, "top") && strcmp(name, "float") && name[0] != '-')) continue;       /* margin also replaces margin-left */
            if (b.n) bch(&b, ' ');
            bstr(&b, dn); bstr(&b, ": "); css_decl_text(&b, &d[i]); if (d[i].important) bstr(&b, " !important"); bch(&b, ';');
        }
        if (*v) { if (b.n) bch(&b, ' '); bstr(&b, name); bstr(&b, ": "); bstr(&b, v); if (important) bstr(&b, " !important"); bch(&b, ';'); }
        bdone(&b);
        if (!s || strcmp(s, b.p)) { if (b.n) set_attr(p, n, N_style, b.p); else del_attr(p, n, N_style); }
    }
    arena_free(&a);
    wf(rt->m, v); wf(rt->m, b.p); wf(rt->m, one.p);
    return UNDEF;
}
F(s_op)                                                       /* 0 getPropertyValue, 1 setProperty, 2 removeProperty, 3 getPropertyPriority, 4 cssText, 5 set cssText, 6 length, 7 item */
{
    UNUSED;
    if (!is_cls(self, O_STYLE)) return TYPE_ERR("Not a style");
    JObj *o = OBJ(self);
    Node *n = o->u;
    if (!n) return UNDEF;
    if (magic == 4) return u8v(rt, !o->u2 && attr(n, N_style) ? attr(n, N_style) : "");
    if (magic == 5) { TXT(s, ARG(0)); if (!o->u2) set_attr(rt->pg, n, N_style, s); wf(rt->m, s); return UNDEF; }
    if (magic == 6 || magic == 7) { Arena a = { rt->m, NULL, 0 }; const char *s = attr(n, N_style); int c = 0; Decl *d = s && !o->u2 ? css_parse_decls(rt->pg, &a, s, (int)strlen(s), rt->pg->base, &c) : NULL; JV r = mk_num(c); if (magic == 7) { double i = is_num(ARG(0)) ? num_of(argv[0]) : 0; r = i >= 0 && i < c ? intern_c(rt, decl_name(rt->pg, &d[(int)i])) : rt->atom[A_empty]; } arena_free(&a); return r; }
    TXT(s, ARG(0));
    JV r = UNDEF;
    if (!(s[0] == '-' && s[1] == '-')) for (char *c = s; *c; c++) *c = (char)lower((u8)*c);
    if (magic == 1) { int imp = 0; if (is_str(ARG(2))) { char *q = to_u8(rt, argv[2], NULL); imp = ieq(q, "important"); wf(rt->m, q); } if (css_prop(s, (int)strlen(s))) r = style_write(rt, o, s, ARG(1), imp); }
    else { r = style_read(rt, o, s, magic == 3); if (magic == 2) style_write(rt, o, s, JNULL, 0); }
    wf(rt->m, s);
    return r;
}
F(w_computed) { UNUSED; Node *n = node_of(ARG(0)); if (!n) return TYPE_ERR("getComputedStyle needs an element"); JObj *o = new_obj(rt, O_STYLE, DOM(rt)->style); o->u = n; o->u2 = o; return mk_obj(o); }

/* ==== storage ===================================================================================================== */
static struct Storage *store(Page *p, int kind)
{
    char o[1024];
    if (p->storage[kind]) return p->storage[kind];
    if (!web_url_origin(p->url, o, sizeof o)) strcpy(o, "null");
    for (struct Storage *s = stores; s; s = s->next) if (s->kind == kind && !strcmp(s->origin, o)) return p->storage[kind] = s;
    struct Storage *s = calloc(1, sizeof *s);
    if (!s || !(s->origin = strdup(o))) mem_die(&p->mem);
    s->kind = kind; s->next = stores; stores = s;
    return p->storage[kind] = s;
}
static int st_find(struct Storage *s, const char *k) { for (int i = 0; i < s->n; i++) if (!strcmp(s->i[i].k, k)) return i; return -1; }
static void st_del(struct Storage *s, int i) { s->bytes -= strlen(s->i[i].k) + strlen(s->i[i].v); free(s->i[i].k); free(s->i[i].v); memmove(s->i + i, s->i + i + 1, (size_t)(s->n - i - 1) * sizeof *s->i); s->n--; }
static JV st_set(RT *rt, struct Storage *s, const char *k, const char *v)
{
    int i = st_find(s, k);
    size_t add = strlen(k) + strlen(v);
    if (s->bytes + add > STORE_MAX || s->n >= 10000) return throw_err(rt, PR_ERROR, "QuotaExceededError: the storage of this site is full");
    if (i >= 0) st_del(s, i);
    if (s->n >= s->cap) { int c = s->cap ? s->cap * 2 : 16; Pair *q = realloc(s->i, (size_t)c * sizeof *q); if (!q) return RANGE_ERR("Out of memory"); s->i = q; s->cap = c; }
    char *a = strdup(k), *b = strdup(v);
    if (!a || !b) { free(a); free(b); return RANGE_ERR("Out of memory"); }
    s->i[s->n].k = a; s->i[s->n++].v = b; s->bytes += add;
    return UNDEF;
}
F(l_op)                                                       /* 0 getItem, 1 setItem, 2 removeItem, 3 clear, 4 key, 5 length */
{
    UNUSED;
    if (!is_cls(self, O_STORAGE)) return TYPE_ERR("Not a storage");
    struct Storage *s = OBJ(self)->u;
    if (magic == 5) return mk_num(s->n);
    if (magic == 3) { while (s->n) st_del(s, s->n - 1); return UNDEF; }
    if (magic == 4) { double i = is_num(ARG(0)) ? num_of(argv[0]) : 0; return i >= 0 && i < s->n ? u8v(rt, s->i[(int)i].k) : JNULL; }
    TXT(k, ARG(0));
    JV r = magic ? UNDEF : JNULL;
    int i = st_find(s, k);
    if (magic == 0 && i >= 0) r = u8v(rt, s->i[i].v);
    if (magic == 1) { char *v = txt(rt, ARG(1), NULL); if (!v) { wf(rt->m, k); return EXC; } r = st_set(rt, s, k, v); wf(rt->m, v); }
    if (magic == 2 && i >= 0) st_del(s, i);
    wf(rt->m, k);
    return r;
}
F(w_storage) { UNUSED; Dom *d = DOM(rt); JObj *g = rt->global; const char *nm = magic ? "\001ss" : "\001ls"; JV v = get_c(rt, mk_obj(g), nm); if (is_obj(v)) return v; JObj *o = new_obj(rt, O_STORAGE, d->storage); o->u = store(rt->pg, magic); def(rt, g, nm, mk_obj(o), 0); return mk_obj(o); }

/* ==== the exotic objects =============================================================================================== */
static int data_name(RT *rt, JV key, char *o, int cap)        /* fooBar -> data-foo-bar */
{
    if (!is_str(key)) return 0;
    char *s = to_u8(rt, key, NULL);
    int k = snprintf(o, (size_t)cap, "data-");
    for (char *c = s; *c && k < cap - 3; c++) { if (*c >= 'A' && *c <= 'Z') { o[k++] = '-'; o[k++] = (char)(*c + 32); } else o[k++] = *c; }
    o[k] = 0;
    wf(rt->m, s);
    return 1;
}
static Node *form_child(Page *p, Node *f, const char *name)   /* form.fieldname */
{
    for (Node *n = p->doc; n; n = node_walk(n, p->doc)) if (n->type == ND_ELEM && (n->name == N_input || n->name == N_select || n->name == N_textarea || n->name == N_button)) { const char *a = attr(n, N_name), *i = attr(n, N_id); if (((a && !strcmp(a, name)) || (i && !strcmp(i, name))) && form_of(n) == f) return n; }
    return NULL;
}
int host_get(RT *rt, JObj *o, JV key, JV *v)
{
    char t[300];
    Page *p = rt->pg;
    if (!is_str(key)) return 0;
    switch (CLS(o)) {
    case O_NODE: { Node *n = o->u, *c; if (!n || n->name != N_form || n->type != ND_ELEM || n->ns) return 0; char *s = to_u8(rt, key, NULL); c = *s ? form_child(p, n, s) : NULL; wf(rt->m, s); if (!c) return 0; *v = wrap(rt, c); return 1; }
    case O_WINDOW: {                                          /* elements with an id are global names */
        if (!rt->dom || find_own(rt, o, key)) return 0;
        char *s = to_u8(rt, key, NULL);
        int id = name_find(&p->names, s, (int)strlen(s));
        wf(rt->m, s);
        Node *n = id ? by_id(p, id) : NULL;
        if (!n || find_own(rt, rt->proto[PR_OBJECT], key)) return 0;
        *v = wrap(rt, n);
        return 1;
    }
    case O_DATASET: { Node *n = o->u; if (!n || !data_name(rt, key, t, sizeof t)) return 0; int id = name_find(&p->names, t, (int)strlen(t)); const char *a = id ? attr(n, id) : NULL; if (!a) return 0; *v = u8v(rt, a); return 1; }
    case O_STYLE: if (!css_name(rt, key, t, sizeof t)) return 0; *v = style_read(rt, o, t, 0); return 1;
    case O_CLASSLIST: { u32 i; Node *n = o->u; if (!n || !key_index(key, &i)) return 0; if (i >= (u32)n->ncls) return 0; *v = intern_c(rt, name_str(&p->names, n->cls[i])); return 1; }
    case O_STORAGE: { char *s = to_u8(rt, key, NULL); int i = st_find(o->u, s); wf(rt->m, s); if (i < 0) return 0; *v = u8v(rt, ((struct Storage *)o->u)->i[i].v); return 1; }
    }
    return 0;
}
int host_set(RT *rt, JObj *o, JV key, JV v)
{
    char t[300];
    Page *p = rt->pg;
    if (!is_str(key)) return 0;
    switch (CLS(o)) {
    case O_DATASET: { Node *n = o->u; if (!n || !data_name(rt, key, t, sizeof t)) return 0; char *s = txt(rt, v, NULL); if (!s) return 1; set_attr(p, n, name_id(p, t, 1), s); wf(rt->m, s); return 1; }
    case O_STYLE: if (!css_name(rt, key, t, sizeof t)) return 0; style_write(rt, o, t, v, 0); return 1;
    case O_STORAGE: { char *k = to_u8(rt, key, NULL), *s; if (!strcmp(k, "length")) { wf(rt->m, k); return 1; } s = txt(rt, v, NULL); if (s) st_set(rt, o->u, k, s); wf(rt->m, k); wf(rt->m, s); return 1; }
    }
    return 0;
}
int host_has(RT *rt, JObj *o, JV key) { JV v; char t[300]; if (CLS(o) == O_STYLE) return is_str(key) && css_name(rt, key, t, sizeof t) != 0; return host_get(rt, o, key, &v); }
int host_del(RT *rt, JObj *o, JV key)
{
    char t[300];
    if (!is_str(key)) return 0;
    if (CLS(o) == O_DATASET && o->u && data_name(rt, key, t, sizeof t)) { int id = name_find(&rt->pg->names, t, (int)strlen(t)); if (id) del_attr(rt->pg, o->u, id); return 1; }
    if (CLS(o) == O_STORAGE) { char *s = to_u8(rt, key, NULL); int i = st_find(o->u, s); if (i >= 0) st_del(o->u, i); wf(rt->m, s); return i >= 0; }
    return 0;
}
void host_keys(RT *rt, JObj *o, JObj *arr)
{
    if (CLS(o) == O_STORAGE) { struct Storage *s = o->u; for (int i = 0; i < s->n; i++) arr_push(rt, arr, u8v(rt, s->i[i].k)); }
    if (CLS(o) == O_DATASET && o->u) {
        Node *n = o->u;
        for (int i = 0; i < n->nattrs; i++) {
            const char *a = name_str(&rt->pg->names, n->attrs[i].name);
            if (strncmp(a, "data-", 5)) continue;
            Buf b = { rt->m, NULL, 0, 0 };
            for (a += 5; *a; a++) if (*a == '-' && a[1] >= 'a' && a[1] <= 'z') bch(&b, *++a - 32); else bch(&b, *a);
            arr_push(rt, arr, intern_c(rt, bdone(&b)));
            wf(rt->m, b.p);
        }
    }
}

/* ==== events ================================================================================================================ */
enum { EV_STOP = 1, EV_STOPNOW = 2, EV_PREV = 4, EV_CANCELABLE = 8, EV_BUBBLES = 16, EV_PASSIVE = 32, EV_BUSY = 64 };      /* in h.x */
static void ev_put(RT *rt, JObj *e, const char *k, JV v) { JV key = intern_c(rt, k); Prop *p = find_own(rt, e, key); if (p) p->v = v; else add_prop(rt, e, key, v, PF_ALL); }
static JObj *event_new(RT *rt, JV type, int flags)
{
    JObj *e = new_obj(rt, O_EVENT, DOM(rt)->event);
    KEEP(e);
    e->h.x = (u32)flags;
    ev_put(rt, e, "type", type);
    ev_put(rt, e, "target", JNULL); ev_put(rt, e, "currentTarget", JNULL); ev_put(rt, e, "eventPhase", mk_num(0));
    ev_put(rt, e, "bubbles", mk_bool(flags & EV_BUBBLES)); ev_put(rt, e, "cancelable", mk_bool(flags & EV_CANCELABLE));
    ev_put(rt, e, "timeStamp", mk_num(rt->pg->host.now(rt->pg->host.ctx)));
    ev_put(rt, e, "isTrusted", JFALSE);
    return e;
}
F(ev_ctor)
{
    UNUSED;
    if (!is_obj(rt->newt)) return TYPE_ERR("Event needs new");
    JV nt = rt->newt, ty = to_str(rt, ARG(0)), in = ARG(1);
    CHECK(ty);
    JObj *e = event_new(rt, ty, 0);
    e->proto = proto_for(rt, nt, PR_OBJECT);
    if (is_obj(in)) {
        JObj *k = own_keys(rt, OBJ(in), 1 | 4);
        if (!k) return EXC;
        for (u32 i = 0; i < k->alen; i++) { JV key = to_key(rt, k->arr[i]), v = get_key(rt, in, key); CHECK(v); Prop *q = find_own(rt, e, key); if (q) q->v = v; else add_prop(rt, e, key, v, PF_ALL); if (i > 200) break; }
        if (to_bool(rt, get_c(rt, in, "bubbles"))) e->h.x |= EV_BUBBLES;
        if (to_bool(rt, get_c(rt, in, "cancelable"))) e->h.x |= EV_CANCELABLE;
    }
    ev_put(rt, e, "type", ty);
    return mk_obj(e);
}
F(ev_op)                                                      /* 0 preventDefault, 1 stopPropagation, 2 stopImmediatePropagation, 3 defaultPrevented, 4 returnValue, 5 initEvent, 6 set returnValue, 7 cancelBubble, 8 set */
{
    UNUSED;
    if (!is_cls(self, O_EVENT)) return TYPE_ERR("Not an event");
    JObj *e = OBJ(self);
    switch (magic) {
    case 0: if (e->h.x & EV_CANCELABLE && !(e->h.x & EV_PASSIVE)) e->h.x |= EV_PREV; break;
    case 1: e->h.x |= EV_STOP; break;
    case 2: e->h.x |= EV_STOP | EV_STOPNOW; break;
    case 3: return mk_bool(e->h.x & EV_PREV);
    case 4: return mk_bool(!(e->h.x & EV_PREV));
    case 5: { JV t = to_str(rt, ARG(0)); CHECK(t); if (e->h.x & EV_BUSY) return UNDEF; ev_put(rt, e, "type", t); ev_put(rt, e, "bubbles", mk_bool(to_bool(rt, ARG(1)))); ev_put(rt, e, "cancelable", mk_bool(to_bool(rt, ARG(2)))); ev_put(rt, e, "detail", argc > 3 ? argv[3] : JNULL); e->h.x = (to_bool(rt, ARG(1)) ? EV_BUBBLES : 0) | (to_bool(rt, ARG(2)) ? EV_CANCELABLE : 0); break; }
    case 6: if (!to_bool(rt, ARG(0)) && e->h.x & EV_CANCELABLE) e->h.x |= EV_PREV; break;
    case 7: return mk_bool(e->h.x & EV_STOP);
    case 8: if (to_bool(rt, ARG(0))) e->h.x |= EV_STOP; break;
    }
    return UNDEF;
}
/* where listeners are: a node's or the window's list (types are numbers there); other objects have an array of [type, function, once] */
static Listener **lis_of(RT *rt, JV t) { if (is_cls(t, O_NODE)) return OBJ(t)->u ? &((Node *)OBJ(t)->u)->lis : NULL; if (is_cls(t, O_WINDOW)) return &DOM(rt)->win; return NULL; }
F(et_listen)                                                  /* 0 add, 1 remove */
{
    UNUSED;
    if (is_nullish(self)) self = mk_obj(rt->global);
    if (!is_obj(self)) return TYPE_ERR("Not an event target");
    JV fn = ARG(1), op = ARG(2);
    if (!is_obj(fn)) return UNDEF;
    int cap = is_obj(op) ? to_bool(rt, get_c(rt, op, "capture")) : to_bool(rt, op), once = is_obj(op) && to_bool(rt, get_c(rt, op, "once")), pas = is_obj(op) && to_bool(rt, get_c(rt, op, "passive"));
    JV sig = is_obj(op) ? get_c(rt, op, "signal") : UNDEF;
    if (!is_undef(rt->exc) && rt->killed) return EXC;
    if (is_obj(sig) && !magic) { if (to_bool(rt, get_c(rt, sig, "aborted"))) return UNDEF; JV f = get_c(rt, mk_obj(rt->global), "\001abortrm"); if (is_callable(f)) { JV a[5] = { sig, self, ARG(0), fn, mk_bool(cap) }; CHECK(js_call(rt, f, UNDEF, 5, a)); } }
    Listener **l = lis_of(rt, self);
    if (l) {
        TXT(s, ARG(0));
        int ty = *s ? name_of(&rt->pg->names, s, (int)strlen(s)) : 0, n = 0;
        wf(rt->m, s);
        for (Listener **q = l; *q; ) {
            Listener *k = *q;
            if (k->dead && !DOM(rt)->dispatching) { *q = k->next; wf(rt->m, k); continue; }
            if (!k->dead && k->type == ty && k->fn == fn && k->capture == cap && k->passive != 2) { if (magic) k->dead = 1; return UNDEF; }
            q = &k->next;
            if (++n > 20000) return UNDEF;
        }
        if (magic) return UNDEF;
        Listener *k = wa(rt->m, sizeof *k), **q = l;
        k->type = ty; k->fn = fn; k->capture = (u8)cap; k->once = (u8)once; k->passive = (u8)pas;
        while (*q) q = &(*q)->next;
        *q = k;
        rt->pg->listeners_n++;
        /* remember the types somebody listens to: names "\001type" */
        char w[80];
        snprintf(w, sizeof w, "\001%.70s", name_str(&rt->pg->names, ty));
        name_of(&rt->pg->names, w, (int)strlen(w));
        return UNDEF;
    }
    JV ty = to_str(rt, ARG(0)), a = get_c(rt, self, "\001l");
    CHECK(ty);
    if (!is_cls(a, O_ARRAY)) { if (magic) return UNDEF; a = mk_obj(new_array(rt, 0)); def(rt, OBJ(self), "\001l", a, PF_W); }
    JObj *o = OBJ(a);
    for (u32 i = 0; i + 2 < o->alen; i += 3) if (strict_eq(rt, o->arr[i], ty) && o->arr[i + 1] == fn) { if (magic) o->arr[i] = JNULL; return UNDEF; }
    if (!magic) { arr_push(rt, o, ty); arr_push(rt, o, fn); arr_push(rt, o, mk_bool(once)); }
    return UNDEF;
}
static void call_listener(RT *rt, JV fn, JV cur, JObj *e, int on)
{
    JV ev = mk_obj(e), th = cur;
    if (!is_callable(fn)) { th = fn; fn = get_c(rt, fn, "handleEvent"); if (!is_callable(fn)) { rt->exc = UNDEF; return; } }
    JV r = js_call(rt, fn, th, 1, &ev);
    if (is_exc(r)) { report(rt, "Uncaught "); return; }
    if (on && r == JFALSE && e->h.x & EV_CANCELABLE) e->h.x |= EV_PREV;
    if (DOM(rt)->depth == 1 && !rt->top) js_jobs(rt);
}
static JV on_attr(RT *rt, Node *n, const char *type)          /* onclick="...": compiled when it is needed first */
{
    char t[80];
    Page *p = rt->pg;
    int k = snprintf(t, sizeof t, "on%.70s", type), id = name_find(&p->names, t, k);
    const char *s = id && n->type == ND_ELEM ? attr(n, id) : NULL;
    int ty = name_of(&p->names, type, (int)strlen(type));
    for (Listener *l = n->lis; l; l = l->next) if (l->passive == 2 && l->type == ty && !l->dead) return 0;     /* there is one already */
    if (!s) return 0;
    int n1, n2;
    u16 *b = to_utf16(rt->m, s, (int)strlen(s), &n1), *a = to_utf16(rt->m, "event", 5, &n2);
    JV f = js_make_function(rt, a, n2, b, n1, t, 0);
    wf(rt->m, a); wf(rt->m, b);
    if (is_exc(f)) { report(rt, "Uncaught "); f = mk_obj(new_fn(rt, "", ev_op, 0, 99)); }
    Listener *l = wa(rt->m, sizeof *l);
    l->type = ty; l->fn = f; l->passive = 2; l->next = n->lis; n->lis = l;
    return f;
}
static void run_list(RT *rt, Listener **l, int ty, JV cur, JObj *e, int phase)      /* phase 1 capture, 2 target, 3 bubble */
{
    Listener *last = *l;
    if (!last) return;
    while (last->next) last = last->next;
    ev_put(rt, e, "currentTarget", cur); ev_put(rt, e, "eventPhase", mk_num(phase));
    for (int pass = phase == 3 ? 1 : 0; pass < (phase == 1 ? 1 : 2); pass++)                  /* at the target: capturing ones first */
        for (Listener *k = *l; k; k = k->next) {
            if (!k->dead && k->type == ty && k->capture == !pass) {
                if (k->once) k->dead = 1;
                if (k->passive == 1) e->h.x |= EV_PASSIVE;
                call_listener(rt, k->fn, cur, e, k->passive == 2);
                e->h.x &= ~(u32)EV_PASSIVE;
                if (rt->killed || e->h.x & EV_STOPNOW) return;
            }
            if (k == last) break;
        }
}
/* 1: nobody called preventDefault */
static int dispatch(RT *rt, JV target, JObj *e, const char *type)
{
    Page *p = rt->pg;
    Dom *d = DOM(rt);
    if (d->dispatching > 40) return 1;
    d->dispatching++;
    e->h.x = (e->h.x & ~(u32)(EV_STOP | EV_STOPNOW | EV_PREV)) | EV_BUSY;
    ev_put(rt, e, "target", target); ev_put(rt, e, "srcElement", target);
    Node *n = node_of(target);
    int win = is_cls(target, O_WINDOW);
    if (!n && !win) {                                          /* XMLHttpRequest and other targets */
        JV a = get_c(rt, target, "\001l");
        ev_put(rt, e, "currentTarget", target);
        char t[80];
        snprintf(t, sizeof t, "on%.70s", type);
        JV f = get_c(rt, target, t), ty = str_c(rt, type);
        if (is_callable(f)) call_listener(rt, f, target, e, 1);
        if (is_cls(a, O_ARRAY)) { JObj *o = OBJ(a); u32 m = o->alen; for (u32 i = 0; i + 2 < m && !rt->killed && !(e->h.x & EV_STOPNOW); i += 3) if (is_str(o->arr[i]) && strict_eq(rt, o->arr[i], ty)) { JV fn = o->arr[i + 1]; if (o->arr[i + 2] == JTRUE) o->arr[i] = JNULL; call_listener(rt, fn, target, e, 0); } }
    } else {
        int at = p->npins, ty = name_of(&p->names, type, (int)strlen(type));
        for (Node *q = n; q; q = q->parent) page_pin(p, q);
        int end = p->npins, up = win || (n && node_connected(n) && strcmp(type, "load"));
        JV w = mk_obj(rt->global);
        for (int i = at; i < end; i++) on_attr(rt, p->pins[i], type);
        if (up) {
            /* window.onload = f and <body onload> */
            char t[80];
            snprintf(t, sizeof t, "on%.70s", type);
            JV f = UNDEF;
            Prop *q = find_own(rt, rt->global, intern_c(rt, t));
            if (q && !(q->fl & PF_ACC)) f = q->v;
            Listener *o = d->win;
            while (o && !(o->passive == 2 && o->type == ty)) o = o->next;
            if (win && !is_callable(f)) { Node *b = doc_body(p); if (b) { f = on_attr(rt, b, type); if (!f) f = UNDEF; if (is_undef(f)) for (Listener *l = b->lis; l; l = l->next) if (l->passive == 2 && l->type == ty && !l->dead) f = l->fn; } }
            if (o) o->fn = is_callable(f) ? f : JNULL; else if (is_callable(f)) { o = wa(rt->m, sizeof *o); o->type = ty; o->fn = f; o->passive = 2; o->next = d->win; d->win = o; }
            if (o) o->dead = !is_callable(f);
        }
        if (up && !win) run_list(rt, &d->win, ty, w, e, 1);
        for (int i = end - 1; i > at && !(e->h.x & EV_STOP) && !rt->killed; i--) run_list(rt, &p->pins[i]->lis, ty, wrap(rt, p->pins[i]), e, 1);
        if (!(e->h.x & EV_STOP) && !rt->killed) { if (win) run_list(rt, &d->win, ty, w, e, 2); else run_list(rt, &n->lis, ty, target, e, 2); }
        if (e->h.x & EV_BUBBLES) {
            for (int i = at + 1; i < end && !(e->h.x & EV_STOP) && !rt->killed; i++) run_list(rt, &p->pins[i]->lis, ty, wrap(rt, p->pins[i]), e, 3);
            if (up && !win && !(e->h.x & EV_STOP) && !rt->killed) run_list(rt, &d->win, ty, w, e, 3);
        }
        page_unpin(p, at);
    }
    ev_put(rt, e, "currentTarget", JNULL); ev_put(rt, e, "eventPhase", mk_num(0));
    e->h.x &= ~(u32)EV_BUSY;
    d->dispatching--;
    return !(e->h.x & EV_PREV);
}
F(et_dispatch)
{
    UNUSED;
    if (is_nullish(self)) self = mk_obj(rt->global);
    if (!is_cls(ARG(0), O_EVENT) || !is_obj(self)) return TYPE_ERR("dispatchEvent needs an event");
    JObj *e = OBJ(argv[0]);
    if (e->h.x & EV_BUSY) return TYPE_ERR("The event is being dispatched already");
    TXT(t, get_c(rt, argv[0], "type"));
    int r = dispatch(rt, self, e, t);
    if (r && !strcmp(t, "click") && node_of(self) && !to_bool(rt, get_c(rt, argv[0], "isTrusted"))) { Node *n = node_of(self); if (n->type == ND_ELEM && is_link(n)) page_follow(rt->pg, n, 0); }
    wf(rt->m, t);
    return rt->killed ? EXC : mk_bool(r);
}
F(on_get) { UNUSED; return UNDEF; }

/* el.onclick = f, for the usual types */
static const char *const on_types[] = { "click", "dblclick", "mousedown", "mouseup", "mousemove", "mouseover", "mouseout", "mouseenter", "mouseleave", "keydown", "keyup", "keypress", "focus", "blur", "change", "input", "submit", "reset", "load", "error", "scroll", "wheel", "contextmenu", "select", "toggle", "touchstart", "touchend", "touchmove", "pointerdown", "pointerup", "pointermove", "readystatechange", "animationend", "transitionend", "drag", "drop", "dragstart", "dragend", "dragover", "copy", "cut", "paste" };
F(on_read) { THIS_NODE; int ty = name_find(&p->names, on_types[magic], (int)strlen(on_types[magic])); on_attr(rt, n, on_types[magic]); for (Listener *l = n->lis; l; l = l->next) if (l->passive == 2 && l->type == ty && !l->dead) return l->fn; return JNULL; }
F(on_write)
{
    THIS_NODE;
    const char *t = on_types[magic];
    int ty = name_of(&p->names, t, (int)strlen(t));
    Listener *l = n->lis;
    while (l && !(l->passive == 2 && l->type == ty)) l = l->next;
    if (!l) { l = wa(rt->m, sizeof *l); l->type = ty; l->passive = 2; Listener **q = &n->lis; while (*q) q = &(*q)->next; *q = l; }
    l->fn = is_obj(ARG(0)) ? argv[0] : JNULL;
    l->dead = !is_callable(l->fn);
    if (l->dead) { l->dead = 0; l->fn = mk_obj(new_fn(rt, "", ev_op, 0, 99)); if (is_nullish(ARG(0))) l->fn = mk_obj(new_fn(rt, "", on_get, 0, 0)); }      /* also hides an onclick="..." */
    char w[80];
    snprintf(w, sizeof w, "\001%.70s", t);
    name_of(&p->names, w, (int)strlen(w));
    return UNDEF;
}

/* ---- from page.c ---- */
int js_wants(Page *p, const char *type)
{
    char t[80];
    if (!p->scripts_on || p->js_stopped) return 0;
    int k = snprintf(t, sizeof t, "\001%.70s", type);
    if (name_find(&p->names, t, k)) return 1;
    k = snprintf(t, sizeof t, "on%.70s", type);
    int id = name_find(&p->names, t, k);
    if (id >= N_KNOWN) return 1;
    if (p->js) { Prop *q = find_own(p->js, p->js->global, intern_c(p->js, t)); if (q && is_callable(q->v)) return 1; }
    if (id) for (Node *n = p->doc; n; n = node_walk(n, p->doc)) if (n->type == ND_ELEM && attr(n, id)) return 1;
    return 0;
}
int js_event(Page *p, Node *t, const char *type, int bub, int can, double x, double y, int button, int mods, const char *key)
{
    if (!t || p->dead || !js_wants(p, type)) return 1;
    if (!p->js) js_page_init(p);
    RT *rt = p->js;
    if (!enter(rt)) return 1;
    int at = p->npins;
    page_pin(p, t);
    JObj *e = event_new(rt, intern_c(rt, type), (bub ? EV_BUBBLES : 0) | (can ? EV_CANCELABLE : 0));
    volatile JV hold = mk_obj(e);
    ev_put(rt, e, "isTrusted", JTRUE);
    int mouse = istarts(type, "mouse") || ieq(type, "click") || ieq(type, "dblclick") || ieq(type, "contextmenu") || ieq(type, "wheel");
    if (mouse || key) {
        ev_put(rt, e, "ctrlKey", mk_bool(mods & WEB_CTRL)); ev_put(rt, e, "shiftKey", mk_bool(mods & WEB_SHIFT)); ev_put(rt, e, "altKey", mk_bool(mods & WEB_ALT)); ev_put(rt, e, "metaKey", JFALSE);
        ev_put(rt, e, "view", mk_obj(rt->global));
    }
    if (ieq(type, "wheel")) { ev_put(rt, e, "deltaX", mk_num(x)); ev_put(rt, e, "deltaY", mk_num(y)); ev_put(rt, e, "deltaMode", mk_num(0)); }
    else if (mouse) {
        ev_put(rt, e, "clientX", mk_num(x)); ev_put(rt, e, "clientY", mk_num(y)); ev_put(rt, e, "x", mk_num(x)); ev_put(rt, e, "y", mk_num(y)); ev_put(rt, e, "screenX", mk_num(x)); ev_put(rt, e, "screenY", mk_num(y));
        ev_put(rt, e, "pageX", mk_num(x + p->sx / p->zoom)); ev_put(rt, e, "pageY", mk_num(y + p->sy / p->zoom));
        float r[4] = { 0, 0, 0, 0 };
        if (t->type == ND_ELEM) rect_of(p, t, r);
        ev_put(rt, e, "offsetX", mk_num(css_px(p, x * p->zoom + p->sx - (double)r[0]))); ev_put(rt, e, "offsetY", mk_num(css_px(p, y * p->zoom + p->sy - (double)r[1])));
        ev_put(rt, e, "button", mk_num(button)); ev_put(rt, e, "buttons", mk_num(ieq(type, "mousedown") ? 1 << button : 0)); ev_put(rt, e, "which", mk_num(button + 1)); ev_put(rt, e, "detail", mk_num(1)); ev_put(rt, e, "relatedTarget", JNULL);
    }
    if (key) {
        static const struct { const char *k; int c; } kc[] = { { "Enter", 13 }, { "Escape", 27 }, { "Backspace", 8 }, { "Tab", 9 }, { " ", 32 }, { "ArrowLeft", 37 }, { "ArrowUp", 38 }, { "ArrowRight", 39 }, { "ArrowDown", 40 }, { "Delete", 46 }, { "Home", 36 }, { "End", 35 }, { "PageUp", 33 }, { "PageDown", 34 }, { "Shift", 16 }, { "Control", 17 }, { "Alt", 18 } };
        int c = 0;
        for (int i = 0; i < COUNT(kc); i++) if (!strcmp(kc[i].k, key)) c = kc[i].c;
        if (!c && key[0] && !key[1]) c = key[0] >= 'a' && key[0] <= 'z' && !ieq(type, "keypress") ? key[0] - 32 : (u8)key[0];
        char code[24];
        snprintf(code, sizeof code, "%.20s", key);
        if (key[0] && !key[1]) { if ((key[0] | 32) >= 'a' && (key[0] | 32) <= 'z') snprintf(code, sizeof code, "Key%c", key[0] & ~32); else if (key[0] >= '0' && key[0] <= '9') snprintf(code, sizeof code, "Digit%c", key[0]); else if (key[0] == ' ') strcpy(code, "Space"); }
        ev_put(rt, e, "key", u8v(rt, key)); ev_put(rt, e, "code", str_c(rt, code)); ev_put(rt, e, "keyCode", mk_num(c)); ev_put(rt, e, "which", mk_num(c)); ev_put(rt, e, "charCode", mk_num(ieq(type, "keypress") ? c : 0)); ev_put(rt, e, "repeat", JFALSE); ev_put(rt, e, "isComposing", JFALSE);
    }
    if (ieq(type, "submit")) ev_put(rt, e, "submitter", JNULL);
    int go = dispatch(rt, wrap(rt, t), e, type);
    (void)hold;
    leave(rt);
    if (p->dead) return go;
    page_unpin(p, at);
    return go;
}
void js_window_event(Page *p, const char *type)
{
    if (p->dead || !js_wants(p, type)) return;
    if (!p->js) js_page_init(p);
    RT *rt = p->js;
    if (!enter(rt)) return;
    JObj *e = event_new(rt, intern_c(rt, type), 0);
    ev_put(rt, e, "isTrusted", JTRUE);
    if (ieq(type, "popstate")) ev_put(rt, e, "state", get_c(rt, get_c(rt, mk_obj(rt->global), "history"), "state"));
    if (ieq(type, "pageshow")) ev_put(rt, e, "persisted", JFALSE);
    dispatch(rt, mk_obj(rt->global), e, type);
    leave(rt);
}
int js_has_listener(Page *p, Node *n, const char *type) { int ty = name_find(&p->names, type, (int)strlen(type)); for (Listener *l = n->lis; l && ty; l = l->next) if (l->type == ty && !l->dead) return 1; return 0; }

/* ==== timers ================================================================================================================= */
F(w_timer)                                                    /* 0 setTimeout, 1 setInterval, 2 requestAnimationFrame */
{
    UNUSED;
    Page *p = rt->pg;
    JV fn = ARG(0);
    if (!is_callable(fn)) {
        if (magic == 2) return TYPE_ERR("Not a function");
        JV s = to_str(rt, fn);
        CHECK(s);
        JStr *q = flat(rt, STR(s));
        fn = js_make_function(rt, q->s, 0, q->s, (int)q->len, "timer", 0);
        CHECK(fn);
    }
    int ok, n = 0;
    double ms = magic == 2 ? 16 : to_num(rt, ARG(1), &ok);
    if (!(ms >= 0)) ms = 0;
    if (ms > 2147483647.0) ms = 0;
    for (Timer *t = p->timers; t; t = t->next) if (++n > 5000) return RANGE_ERR("Too many timers");
    Timer *t = wa(rt->m, sizeof *t), **at = &p->timers;
    double now = p->host.now(p->host.ctx);
    t->id = ++p->next_timer; t->fn = fn; t->args = UNDEF; t->raf = magic == 2;
    t->nest = p->ticks_nest + 1;
    if (t->nest > 5 && ms < 4) ms = 4;
    t->at = now + ms; t->every = magic == 1 ? fmax(ms, 4) : -1;
    if (argc > 2) { JObj *a = new_array(rt, 0); for (int i = 2; i < argc; i++) arr_push(rt, a, argv[i]); t->args = mk_obj(a); }
    while (*at) at = &(*at)->next;
    *at = t;
    return mk_num(t->id);
}
F(w_clear) { UNUSED; if (!is_num(ARG(0))) return UNDEF; double id = num_of(argv[0]); for (Timer **t = &rt->pg->timers; *t; t = &(*t)->next) if ((*t)->id == id) { Timer *k = *t; *t = k->next; wf(rt->m, k); break; } return UNDEF; }
void js_timers(Page *p)
{
    RT *rt = p->js;
    if (!rt || !p->timers) return;
    if (p->js_stopped) { for (Timer *t; (t = p->timers); ) { p->timers = t->next; wf(&p->mem, t); } return; }
    double now = p->host.now(p->host.ctx);
    if (p->busy_until > now) return;
    int last = p->next_timer;                                  /* new ones wait for the next round */
    for (int runs = 0; runs < 1000 && !p->dead; runs++) {
        Timer **best = NULL;
        for (Timer **t = &p->timers; *t; t = &(*t)->next) if ((*t)->at <= now && (*t)->id <= last && (!best || (*t)->at < (*best)->at)) best = t;
        if (!best) break;
        Timer *t = *best;
        volatile JV fn = t->fn, args = t->args;
        int raf = t->raf;
        p->ticks_nest = t->nest;
        if (t->every >= 0) t->at = now + t->every; else { *best = t->next; wf(&p->mem, t); }
        if (!enter(rt)) return;
        JV ts = mk_num(now), r = raf ? js_call(rt, fn, UNDEF, 1, &ts) : js_call(rt, fn, mk_obj(rt->global), is_obj(args) ? (int)OBJ(args)->alen : 0, is_obj(args) ? OBJ(args)->arr : NULL);
        if (is_exc(r)) report(rt, "Uncaught ");
        leave(rt);
        p->ticks_nest = 0;
        if (p->host.now(p->host.ctx) - now > 100) break;
    }
}

/* ==== the window =============================================================================================================== */
enum { W_INNERW, W_INNERH, W_SCROLLX, W_SCROLLY, W_DPR, W_DOCUMENT, W_URL, W_REFERRER, W_READY, W_ACTIVE, W_CURSCRIPT, W_COOKIE, W_HEAD, W_BODY, W_DOCEL, W_TITLE, W_COMPAT, W_ORIGIN, W_BASE, W_SCRIPTMS, W_WINFOCUS };
F(w_get)
{
    UNUSED;
    Page *p = rt->pg;
    switch (magic) {
    case W_INNERW: return mk_num(floor(p->vw / p->zoom + .5));
    case W_INNERH: return mk_num(floor(p->vh / p->zoom + .5));
    case W_SCROLLX: return mk_num(css_px(p, p->sx));
    case W_SCROLLY: return mk_num(css_px(p, p->sy));
    case W_DPR: return mk_num(p->zoom);
    case W_DOCUMENT: return wrap(rt, p->doc);
    case W_URL: return u8v(rt, p->url);
    case W_BASE: return u8v(rt, p->base);
    case W_ORIGIN: { char o[1024]; return str_c(rt, web_url_origin(p->url, o, sizeof o) ? o : "null"); }
    case W_REFERRER: return u8v(rt, p->referrer ? p->referrer : "");
    case W_READY: return str_c(rt, p->complete ? "complete" : p->parsing ? "loading" : "interactive");
    case W_ACTIVE: return wrap(rt, p->focus ? p->focus : doc_body(p));
    case W_CURSCRIPT: return wrap(rt, p->cur_script);
    case W_HEAD: return wrap(rt, doc_head(p));
    case W_BODY: return wrap(rt, doc_body(p));
    case W_DOCEL: return wrap(rt, doc_elem(p));
    case W_COMPAT: return str_c(rt, p->quirks ? "BackCompat" : "CSS1Compat");
    case W_WINFOCUS: return mk_bool(p->win_focus);
    case W_TITLE: { Node *t = p->doc ? find_elem(p->doc, N_title) : NULL; if (!t) return rt->atom[A_empty]; char *s = node_text_content(t, NULL), *c = collapse_ws(rt->m, s); JV v = u8v(rt, c); wf(rt->m, s); wf(rt->m, c); return v; }
    case W_COOKIE: {
        if (!p->host.get_cookies || !istarts(p->url, "http")) return rt->atom[A_empty];
        char *s = p->host.get_cookies(p->host.ctx, p, p->url);
        JV v = u8v(rt, s ? s : "");
        if (s && p->host.free_mem) p->host.free_mem(p->host.ctx, s);
        return v;
    }
    }
    return UNDEF;
}
F(w_set)
{
    UNUSED;
    Page *p = rt->pg;
    TXT(s, ARG(0));
    if (magic == W_COOKIE) { if (p->host.set_cookie && istarts(p->url, "http") && strlen(s) < 4097 && !strpbrk(s, "\r\n")) p->host.set_cookie(p->host.ctx, p, p->url, s); }
    if (magic == W_TITLE) {
        Node *t = find_elem(p->doc, N_title), *h = doc_head(p);
        if (!t && h) { t = node_new(p, ND_ELEM, N_title); put_in(p, h, t, NULL); }
        if (t) { empty(p, t); put_in(p, t, node_text(p, s, (int)strlen(s)), NULL); page_title_changed(p); }
    }
    wf(rt->m, s);
    return UNDEF;
}
F(w_scroll)                                                   /* 0 to, 1 by (CSS px) */
{
    UNUSED;
    Page *p = rt->pg;
    double x = 0, y = 0;
    int ok = 1, hx = 1, hy = 1;
    if (is_obj(ARG(0))) { JV a = get_c(rt, argv[0], "left"), b = get_c(rt, argv[0], "top"); hx = !is_undef(a); hy = !is_undef(b); if (hx) x = to_num(rt, a, &ok); if (!ok) return EXC; if (hy) y = to_num(rt, b, &ok); }
    else { x = to_num(rt, ARG(0), &ok); if (!ok) return EXC; y = to_num(rt, ARG(1), &ok); }
    if (!ok) return EXC;
    x = x > -1e6 && x < 1e6 ? x * p->zoom : x > 0 ? 1e6 : 0; y = y > -1e7 && y < 1e7 ? y * p->zoom : y > 0 ? 1e7 : 0;
    if (magic) page_scroll(p, p->sx + (int)x, p->sy + (int)y); else page_scroll(p, hx ? (int)x : p->sx, hy ? (int)y : p->sy);
    return rt->killed ? EXC : UNDEF;
}
F(w_nav)                                                      /* __nav(address, how): 0 go, 1 replace, 2 a new tab, 3 reload */
{
    UNUSED;
    Page *p = rt->pg;
    int how = is_num(ARG(1)) ? (int)num_of(argv[1]) : 0;
    if (how == 3) { p->host.navigate(p->host.ctx, p, p->url, "GET", NULL, NULL, 0, WEB_NAV_REPLACE | WEB_NAV_RELOAD); return UNDEF; }
    TXT(s, ARG(0));
    if (how == 2 && !p->user_act) { page_log(p, "blocked: a script wanted to open a window without a click"); wf(rt->m, s); return JFALSE; }
    page_navigate(p, s, (how == 1 || !p->load_fired ? WEB_NAV_REPLACE : 0) | (how == 2 ? WEB_NAV_NEWTAB : 0) | (p->user_act ? WEB_NAV_USER : 0));
    wf(rt->m, s);
    return JTRUE;
}
F(w_history)                                                  /* __hist(delta) or __hist(address, replace) */
{
    UNUSED;
    Page *p = rt->pg;
    if (is_num(ARG(0))) { if (p->host.history) p->host.history(p->host.ctx, p, (int)num_of(argv[0])); return UNDEF; }
    TXT(s, ARG(0));
    char *u = page_resolve(p, s);
    wf(rt->m, s);
    if (!u || !web_same_origin(u, p->url)) { wf(rt->m, u); return TYPE_ERR("SecurityError: only addresses of the same site can be put into the history"); }
    wf(rt->m, p->url);
    p->url = u;
    if (!p->base_seen) { wf(rt->m, p->base); p->base = wdup(rt->m, u); }
    if (p->host.url_changed) p->host.url_changed(p->host.ctx, p, u, to_bool(rt, ARG(1)));
    return UNDEF;
}
F(w_dialog)
{
    UNUSED;
    Page *p = rt->pg;
    char *s = is_undef(ARG(0)) ? wdup(rt->m, "") : txt(rt, ARG(0), NULL), *def_ = magic == 2 && !is_undef(ARG(1)) ? txt(rt, argv[1], NULL) : NULL, out[2048] = "";
    if (!s) return EXC;
    if (strlen(s) > 4000) s[4000] = 0;
    double t = p->host.now(p->host.ctx);
    int r = p->host.dialog ? p->host.dialog(p->host.ctx, p, magic, s, def_, out, sizeof out) : 0;
    rt->deadline += p->host.now(p->host.ctx) - t;               /* waiting for the person does not count */
    wf(rt->m, s); wf(rt->m, def_);
    return magic == 0 ? UNDEF : magic == 1 ? mk_bool(r) : r ? u8v(rt, out) : JNULL;
}
F(w_write)
{
    UNUSED;
    for (int i = 0; i < argc; i++) { int n; char *s = txt(rt, argv[i], &n); if (!s) return EXC; js_document_write(rt->pg, s, n); wf(rt->m, s); }
    if (magic) js_document_write(rt->pg, "\n", 1);
    return UNDEF;
}
F(w_create)                                                   /* 0 element, 1 text, 2 comment, 3 fragment, 4 foreign element */
{
    UNUSED;
    Page *p = rt->pg;
    if (magic == 3) return wrap(rt, node_new(p, ND_FRAG, 0));
    int n;
    char *s = txt(rt, ARG(0), &n);
    if (!s) return EXC;
    Node *k;
    if (magic == 1) k = node_text(p, s, n);
    else if (magic == 2) { k = node_text(p, s, n); k->type = ND_COMMENT; }
    else {
        int id = name_id(p, s, 1);
        if (!id || !((s[0] | 32) >= 'a' && (s[0] | 32) <= 'z')) { wf(rt->m, s); return throw_err(rt, PR_SYNTAXERROR, "InvalidCharacterError: not an element name"); }
        k = node_new(p, ND_ELEM, id);
        k->ns = magic == 4;
        if (id == N_template && !k->ns) k->tmpl = node_new(p, ND_FRAG, 0);
    }
    wf(rt->m, s);
    return wrap(rt, k);
}
F(w_frompoint) { UNUSED; Page *p = rt->pg; int ok; double x = to_num(rt, ARG(0), &ok), y = ok ? to_num(rt, ARG(1), &ok) : 0; if (!ok) return EXC; if (!(x >= 0 && y >= 0 && x < 1e6 && y < 1e6)) return JNULL; Hit h; page_update(p); hit_test(p, (float)(x * p->zoom), (float)(y * p->zoom), &h); return h.node && h.node->type == ND_ELEM ? wrap(rt, h.node) : JNULL; }
F(w_selection) { UNUSED; char *s = web_selection(rt->pg, 0); JV v = u8v(rt, s ? s : ""); wf(rt->m, s); return v; }
F(w_media) { UNUSED; TXT(s, ARG(0)); int r = css_media_text(rt->pg, s); wf(rt->m, s); return mk_bool(r); }
F(w_log) { UNUSED; Buf b = { rt->m, NULL, 0, 0 }; bstr(&b, "console: "); for (int i = 0; i < argc && b.n < 4000; i++) { if (i) bch(&b, ' '); char *s = to_u8(rt, is_str(argv[i]) ? argv[i] : err_text(rt, argv[i]), NULL); bstr(&b, s); wf(rt->m, s); } page_log(rt->pg, "%s", bdone(&b)); wf(rt->m, b.p); return UNDEF; }
F(w_now) { UNUSED; return mk_num(magic ? rt->pg->host.wall(rt->pg->host.ctx) : rt->pg->host.now(rt->pg->host.ctx)); }
F(w_random) { UNUSED; if (!is_cls(ARG(0), O_TYPED)) return TYPE_ERR("getRandomValues needs a typed array"); u32 n = typed_len(OBJ(argv[0])); if (n > 65536) return RANGE_ERR("QuotaExceededError"); for (u32 i = 0; i < n; i++) { u32 r = 0; if (rt->pg->host.random) rt->pg->host.random(rt->pg->host.ctx, &r, 4); typed_set(rt, OBJ(argv[0]), i, mk_num(r)); } return argv[0]; }
F(w_formdata)                                                 /* [[name, value], ...] */
{
    UNUSED;
    Node *f = node_of(ARG(0));
    JObj *a = new_array(rt, 0);
    if (!f) return TYPE_ERR("FormData needs a form");
    for (Node *n = rt->pg->doc; n; n = node_walk(n, rt->pg->doc)) {
        if (n->type != ND_ELEM || !(n->name == N_input || n->name == N_select || n->name == N_textarea) || form_of(n) != f || is_disabled(n)) continue;
        const char *k = attr(n, N_name);
        int t = input_kind(n);
        if (!k || !*k || (n->name == N_input && (t == IN_SUBMIT || t == IN_BUTTON || t == IN_RESET || t == IN_IMAGE || t == IN_FILE || ((t == IN_CHECK || t == IN_RADIO) && !n->checked)))) continue;
        int cur = select_index(n), i = 0;
        for (Node *o = n->name == N_select ? node_walk(n, n) : n; o; o = n->name == N_select ? node_walk(o, n) : NULL) {
            if (n->name == N_select && !(o->type == ND_ELEM && o->name == N_option)) continue;
            if (n->name == N_select && !(attr(n, N_multiple) ? o->checked : i == cur)) { i++; continue; }
            JObj *e = new_array(rt, 0);
            arr_push(rt, a, mk_obj(e));
            arr_push(rt, e, u8v(rt, k)); arr_push(rt, e, n->name == N_select ? opt_value(rt, o) : u8v(rt, field_value(n)));
            i++;
        }
    }
    return mk_obj(a);
}
F(w_urlparse)                                                 /* __url(address, base): the full address or null */
{
    UNUSED;
    TXT(s, ARG(0));
    char *b = is_undef(ARG(1)) ? NULL : txt(rt, argv[1], NULL), o[WEB_URL_MAX];
    int ok = web_url_join(b, s, o, sizeof o);
    wf(rt->m, s); wf(rt->m, b);
    return ok ? u8v(rt, o) : JNULL;
}

/* ==== requests ==================================================================================================================== */
static JV buffer(RT *rt, const void *d, int n) { JObj *b = new_obj(rt, O_ABUF, rt->proto[PR_ABUF]); b->u = wa(rt->m, n ? (size_t)n : 1); if (n) memcpy(b->u, d, (size_t)n); b->h.x = (u32)n; return mk_obj(b); }
static const u8 *bytes_of(JV v, int *n)                       /* of an ArrayBuffer or a view */
{
    if (is_cls(v, O_ABUF)) { *n = (int)OBJ(v)->h.x; return OBJ(v)->u; }
    if (is_cls(v, O_TYPED) || is_cls(v, O_DVIEW)) {
        static const u8 sz[] = { 1, 1, 1, 2, 2, 4, 4, 4, 8 };
        JObj *o = OBJ(v), *b = OBJ(o->v);
        size_t off = (size_t)(uintptr_t)o->u, len = CLS(o) == O_DVIEW ? o->alen : (size_t)o->alen * sz[(int)(uintptr_t)o->u2 % 9];
        if (off > b->h.x || len > b->h.x - off) return NULL;
        *n = (int)len;
        return (u8 *)b->u + off;
    }
    return NULL;
}
F(w_utf8)                                                     /* 0 text -> buffer, 1 buffer -> text */
{
    UNUSED;
    int n = 0;
    if (!magic) { char *s = txt(rt, ARG(0), &n); if (!s) return EXC; JV r = buffer(rt, s, n); wf(rt->m, s); return r; }
    const u8 *d = bytes_of(ARG(0), &n);
    if (!d) return rt->atom[A_empty];
    Buf b = { rt->m, NULL, 0, 0 };
    char *cs = is_str(ARG(1)) ? to_u8(rt, argv[1], NULL) : NULL;
    decode_charset(rt->m, d, n, cs ? cs : "utf-8", &b);
    JV r = str_u8(rt, bdone(&b), b.n);
    wf(rt->m, b.p); wf(rt->m, cs);
    return r;
}
static int simple_header(const char *l)                       /* one a page may send anywhere without asking first */
{
    if (istarts(l, "accept:") || istarts(l, "accept-language:") || istarts(l, "content-language:")) return 1;
    if (!istarts(l, "content-type:")) return 0;
    for (l += 13; *l == ' '; l++) ;
    return istarts(l, "text/plain") || istarts(l, "application/x-www-form-urlencoded") || istarts(l, "multipart/form-data");
}
/* __fetch(address, method, ["Name: value", ...], body, credentials 0 none 1 same site 2 always, callback(status, address, headers, buffer, error)) -> id */
F(w_fetch)
{
    UNUSED;
    Page *p = rt->pg;
    if (!is_callable(ARG(5))) return TYPE_ERR("fetch: no callback");
    TXT(s, ARG(0));
    char *u = page_resolve(p, s), *h = strchr(s, '#');
    (void)h;
    wf(rt->m, s);
    if (!u) return TYPE_ERR("fetch: not an address");
    char *frag = strchr(u, '#');
    if (frag && !istarts(u, "data:")) *frag = 0;
    TXT(m, ARG(1));
    int cred = is_num(ARG(4)) ? (int)num_of(argv[4]) : 1, n = 0, simple = ieq(m, "GET") || ieq(m, "HEAD") || ieq(m, "POST"), same = web_same_origin(u, p->url) || istarts(u, "data:"), bad = 0;
    for (char *c = m; *c; c++) { if (*c >= 'a' && *c <= 'z') *c -= 32; if (!((*c >= 'A' && *c <= 'Z') || *c == '-')) bad = 1; }
    if (bad || !*m || strlen(m) > 20 || !strcmp(m, "CONNECT") || !strcmp(m, "TRACE") || !strcmp(m, "TRACK")) { wf(rt->m, m); wf(rt->m, u); return TYPE_ERR("fetch: this method is not allowed"); }
    Buf hb = { rt->m, NULL, 0, 0 };
    if (is_cls(ARG(2), O_ARRAY)) for (u32 i = 0; i < OBJ(argv[2])->alen && i < 100; i++) {
        static const char *const no[] = { "accept-charset:", "accept-encoding:", "access-control-", "connection:", "content-length:", "cookie:", "cookie2:", "date:", "dnt:", "expect:", "host:", "keep-alive:", "origin:", "permissions-policy:", "proxy-", "sec-", "referer:", "te:", "trailer:", "transfer-encoding:", "upgrade:", "via:", "user-agent:", "set-cookie:" };
        char *l = txt(rt, get_idx(rt, argv[2], i), NULL);
        if (!l) return EXC;
        int ok = strchr(l, ':') > l && !strpbrk(l, "\r\n") && l[0] != ' ' && l[0] != '\t';
        for (int k = 0; k < COUNT(no); k++) if (istarts(l, no[k])) ok = 0;
        if (ok) { bstr(&hb, l); bstr(&hb, "\r\n"); if (!simple_header(l)) simple = 0; }
        wf(rt->m, l);
    }
    if (!same && !simple) {                                  /* it would need a question to the server (preflight) that we do not ask */
        page_log(p, "blocked: a request to another site with this method or these headers (%s %s)", m, u);
        wf(rt->m, hb.p); wf(rt->m, m); wf(rt->m, u);
        return TYPE_ERR("Failed to fetch: requests to other sites that need a preflight are not supported");
    }
    char org[1024];
    if (!same || strcmp(m, "GET")) { if (!web_url_origin(p->url, org, sizeof org)) strcpy(org, "null"); bfmt(&hb, "Origin: %.1000s\r\n", org); }
    const void *body = NULL;
    char *bs = NULL;
    if (!is_nullish(ARG(3)) && strcmp(m, "GET") && strcmp(m, "HEAD")) { body = bytes_of(argv[3], &n); if (!body) { bs = txt(rt, argv[3], &n); if (!bs) return EXC; body = bs; } }
    Fetch *f = page_fetch(p, WEB_XHR, u, m, hb.p ? bdone(&hb) : NULL, body, n, cred == 2 || (cred == 1 && same));
    f->js = argv[5]; f->cors = same ? 0 : cred == 2 ? 2 : 1;
    if (cred == 2 && same) f->cors = 4;
    JV id = mk_num(f->id);
    wf(rt->m, hb.p); wf(rt->m, m); wf(rt->m, u); wf(rt->m, bs);
    return id;
}
F(w_abort) { UNUSED; for (Fetch *f = rt->pg->fetches; f; f = f->next) if (f->kind == WEB_XHR && is_num(ARG(0)) && f->id == num_of(argv[0])) f->js = 0; return UNDEF; }
static int header_val(const char *h, const char *name, char *out, int cap)
{
    size_t n = strlen(name);
    for (const char *l = h; l && *l; ) {
        const char *e = strstr(l, "\r\n");
        size_t k = e ? (size_t)(e - l) : strlen(l);
        if (k > n && ieqn(l, name, (int)n) && l[n] == ':') { l += n + 1; k -= n + 1; while (k && is_ws((u8)*l)) l++, k--; while (k && is_ws((u8)l[k - 1])) k--; snprintf(out, (size_t)cap, "%.*s", (int)k, l); return 1; }
        l = e ? e + 2 : NULL;
    }
    return 0;
}
void js_xhr_done(Page *p, Fetch *f, const web_response *r)
{
    RT *rt = p->js;
    if (!rt || !f->js) return;
    volatile JV fn = f->js;
    const char *url = r->url ? r->url : f->url, *err = r->status ? NULL : r->error ? r->error : "no answer";
    int same = web_same_origin(url, p->url) || istarts(f->url, "data:"), cors = f->cors & 3 || !same;
    char o[1024], a[1100] = "", c[20] = "";
    if (!err && cors) {                                       /* may this page read it? The server decides, also after a redirect to another site */
        if (!web_url_origin(p->url, o, sizeof o)) strcpy(o, "null");
        header_val(r->headers, "access-control-allow-origin", a, sizeof a);
        header_val(r->headers, "access-control-allow-credentials", c, sizeof c);
        int cred = (f->cors & 3) == 2 || f->cors == 4;
        if (cred ? strcmp(a, o) || strcmp(c, "true") : strcmp(a, "*") && strcmp(a, o)) { err = "blocked"; page_log(p, "blocked: %s does not allow this page to read it (CORS)", url); }
    }
    if (!enter(rt)) return;
    Buf h = { rt->m, NULL, 0, 0 };
    if (!err) for (const char *l = r->headers; l && *l; ) {
        static const char *const safe[] = { "cache-control:", "content-language:", "content-length:", "content-type:", "expires:", "last-modified:", "pragma:" };
        const char *e = strstr(l, "\r\n");
        int k = e ? (int)(e - l) : (int)strlen(l), ok = !cors;
        for (int i = 0; i < COUNT(safe) && !ok; i++) ok = istarts(l, safe[i]);
        if (istarts(l, "set-cookie")) ok = 0;
        if (ok && memchr(l, ':', (size_t)k)) { bput(&h, l, k); bstr(&h, "\r\n"); }
        l = e ? e + 2 : NULL;
    }
    char ct[8];
    if (!err && r->type && !header_val(r->headers, "content-type", ct, sizeof ct)) { bfmt(&h, "content-type: %.200s\r\n", r->type); }
    JV av[5];
    av[0] = mk_num(err ? 0 : r->status); av[1] = u8v(rt, err ? f->url : url); av[2] = str_u8(rt, bdone(&h), h.n); av[3] = err ? JNULL : buffer(rt, r->data, r->len); av[4] = err ? u8v(rt, err) : JNULL;
    wf(rt->m, h.p);
    JV v = js_call(rt, fn, UNDEF, 5, av);
    if (is_exc(v)) report(rt, "Uncaught ");
    leave(rt);
}

/* ==== setting up ======================================================================================================================= */
F(no_ctor) { UNUSED; return TYPE_ERR("Illegal constructor"); }
F(et_ctor) { UNUSED; JObj *o = new_plain(rt); if (is_obj(rt->newt)) o->proto = proto_for(rt, rt->newt, PR_OBJECT); return mk_obj(o); }
static JObj *iface(RT *rt, const char *name, JObj *up) { JObj *o = new_obj(rt, O_OBJECT, up); js_root(rt, mk_obj(o)); js_ctor(rt, name, no_ctor, 0, 0, o); def_sym(rt, o, Y_toStringTag, str_c(rt, name), PF_C); return o; }
static void both(RT *rt, JObj *o, const char *n, NativeFn g, NativeFn s, int m) { def_acc(rt, o, n, g, s, m); }

static JV run_text(RT *rt, const char *src, int n, const char *url)
{
    int u;
    u16 *w = to_utf16(rt->m, src, n, &u);
    JV r = js_run(rt, w, u, url, 1, 0);
    wf(rt->m, w);
    return r;
}
void js_page_init(Page *p)
{
    if (p->js) return;
    RT *rt = js_new_rt(p);
    p->js = rt;
    Dom *d = wa(rt->m, sizeof *d);
    JObj *g = rt->global, *o;
    d->evt = iface(rt, "EventTarget", rt->proto[PR_OBJECT]);
    js_ctor(rt, "EventTarget", et_ctor, 0, 0, d->evt);
    rt->dom = d;
    rt->mark_node = mark_tree;
    FNS(d->evt, { "addEventListener", et_listen, 2, 0 }, { "removeEventListener", et_listen, 2, 1 }, { "dispatchEvent", et_dispatch, 1, 0 });
    g->proto = d->evt;
    d->event = iface(rt, "Event", rt->proto[PR_OBJECT]);
    js_ctor(rt, "Event", ev_ctor, 1, 0, d->event);
    FNS(d->event, { "preventDefault", ev_op, 0, 0 }, { "stopPropagation", ev_op, 0, 1 }, { "stopImmediatePropagation", ev_op, 0, 2 }, { "initEvent", ev_op, 3, 5 }, { "initCustomEvent", ev_op, 4, 5 });
    both(rt, d->event, "defaultPrevented", ev_op, NULL, 3); def_acc(rt, d->event, "returnValue", ev_op, NULL, 4); def_acc(rt, d->event, "cancelBubble", ev_op, NULL, 7);

    d->node = iface(rt, "Node", d->evt); d->elem = iface(rt, "Element", d->node); d->html = iface(rt, "HTMLElement", d->elem); d->cdata = iface(rt, "CharacterData", d->node); d->text = iface(rt, "Text", d->cdata); d->comment = iface(rt, "Comment", d->cdata);
    d->doc = iface(rt, "Document", d->node); d->frag = iface(rt, "DocumentFragment", d->node); d->doctype = iface(rt, "DocumentType", d->node); d->list = iface(rt, "NodeList", rt->proto[PR_ARRAY]); d->style = iface(rt, "CSSStyleDeclaration", rt->proto[PR_OBJECT]); d->clist = iface(rt, "DOMTokenList", rt->proto[PR_OBJECT]); d->storage = iface(rt, "Storage", rt->proto[PR_OBJECT]);
    def(rt, g, "HTMLCollection", get_c(rt, mk_obj(g), "NodeList"), PF_W | PF_C); def(rt, g, "HTMLDocument", get_c(rt, mk_obj(g), "Document"), PF_W | PF_C);
    static const struct { const char *n; int t[7]; } tags[] = { { "HTMLAnchorElement", { N_a } }, { "HTMLImageElement", { N_img } }, { "HTMLInputElement", { N_input } }, { "HTMLButtonElement", { N_button } }, { "HTMLFormElement", { N_form } }, { "HTMLSelectElement", { N_select } }, { "HTMLOptionElement", { N_option } }, { "HTMLTextAreaElement", { N_textarea } }, { "HTMLDivElement", { N_div } }, { "HTMLSpanElement", { N_span } }, { "HTMLParagraphElement", { N_p } }, { "HTMLBodyElement", { N_body } }, { "HTMLHtmlElement", { N_html } }, { "HTMLHeadElement", { N_head } }, { "HTMLScriptElement", { N_script } }, { "HTMLStyleElement", { N_style } }, { "HTMLLinkElement", { N_link } }, { "HTMLIFrameElement", { N_iframe } }, { "HTMLCanvasElement", { N_canvas } }, { "HTMLTableElement", { N_table } }, { "HTMLTableRowElement", { N_tr } }, { "HTMLTableCellElement", { N_td, N_th } }, { "HTMLTemplateElement", { N_template } }, { "HTMLVideoElement", { N_video } }, { "HTMLAudioElement", { N_audio } }, { "HTMLLIElement", { N_li } }, { "HTMLUListElement", { N_ul } }, { "HTMLOListElement", { N_ol } }, { "HTMLHeadingElement", { N_h1, N_h2, N_h3, N_h4, N_h5, N_h6 } }, { "HTMLLabelElement", { N_label } }, { "HTMLDialogElement", { N_dialog } }, { "HTMLDetailsElement", { N_details } } };
    for (int i = 0; i < COUNT(tags); i++) { o = iface(rt, tags[i].n, d->html); for (int k = 0; k < 7 && tags[i].t[k]; k++) d->tag[tags[i].t[k]] = o; }

    static const struct { const char *n; int m, w; } np[] = { { "nodeType", P_TYPE, 0 }, { "nodeName", P_NAME, 0 }, { "nodeValue", P_VALUE, 1 }, { "parentNode", P_PARENT, 0 }, { "parentElement", P_PARENTEL, 0 }, { "childNodes", P_KIDS, 0 }, { "firstChild", P_FIRST, 0 }, { "lastChild", P_LAST, 0 }, { "previousSibling", P_PREV, 0 }, { "nextSibling", P_NEXT, 0 }, { "ownerDocument", P_OWNER, 0 }, { "textContent", P_TEXT, 1 }, { "isConnected", P_CONNECTED, 0 }, { "children", P_CHILDREN, 0 }, { "firstElementChild", P_FIRSTEL, 0 }, { "lastElementChild", P_LASTEL, 0 }, { "nextElementSibling", P_NEXTEL, 0 }, { "previousElementSibling", P_PREVEL, 0 }, { "childElementCount", P_COUNTEL, 0 } };
    for (int i = 0; i < COUNT(np); i++) both(rt, d->node, np[i].n, n_get, np[i].w ? n_set : NULL, np[i].m);
    both(rt, d->cdata, "data", n_get, n_set, P_VALUE);
    FNS(d->node, { "appendChild", n_insert, 1, 0 }, { "insertBefore", n_insert, 2, 1 }, { "replaceChild", n_insert, 2, 2 }, { "removeChild", n_insert, 1, 3 }, { "remove", n_insert, 0, 4 }, { "cloneNode", n_clone, 0, 0 }, { "contains", n_contains, 1, 0 }, { "compareDocumentPosition", n_position, 1, 0 },
        { "querySelector", q_select, 1, 0 }, { "querySelectorAll", q_select, 1, 1 }, { "getElementsByTagName", q_get, 1, 1 }, { "getElementsByClassName", q_get, 1, 2 });
    FNS(d->elem, { "matches", q_select, 1, 2 }, { "webkitMatchesSelector", q_select, 1, 2 }, { "closest", q_select, 1, 3 }, { "getAttribute", e_attr, 1, 0 }, { "setAttribute", e_attr, 2, 1 }, { "hasAttribute", e_attr, 1, 2 }, { "removeAttribute", e_attr, 1, 3 }, { "getAttributeNames", e_attr, 0, 4 }, { "toggleAttribute", e_attr, 1, 5 }, { "\001attrs", e_attr, 0, 6 },
        { "insertAdjacentHTML", e_adjacent, 2, 0 }, { "\001rect", n_rect, 0, 0 }, { "focus", e_do, 0, 0 }, { "blur", e_do, 0, 1 }, { "click", e_do, 0, 2 }, { "submit", e_do, 0, 3 }, { "requestSubmit", e_do, 0, 4 }, { "reset", e_do, 0, 5 }, { "scrollIntoView", e_do, 0, 6 }, { "select", e_do, 0, 7 });
    both(rt, d->elem, "innerHTML", e_html_get, e_html_set, 0); both(rt, d->elem, "outerHTML", e_html_get, e_html_set, 1);
    def_acc(rt, d->elem, "innerText", e_innertext, n_set, P_TEXT); def_acc(rt, d->elem, "outerText", e_innertext, NULL, P_TEXT);
    for (int i = 0; i < COUNT(refl); i++) both(rt, d->elem, refl[i].js, r_get, r_set, i);
    static const struct { const char *n; int m, w; } ep[] = { { "tagName", E_TAGNAME, 0 }, { "localName", E_LOCAL, 0 }, { "style", E_STYLE, 1 }, { "classList", E_CLASSLIST, 1 }, { "dataset", E_DATASET, 0 }, { "value", E_VALUE, 1 }, { "checked", E_CHECKED, 1 }, { "selected", E_SELECTED, 1 }, { "selectedIndex", E_SELINDEX, 1 }, { "form", E_FORM, 0 }, { "width", E_WIDTH, 1 }, { "height", E_HEIGHT, 1 }, { "naturalWidth", E_NATW, 0 }, { "naturalHeight", E_NATH, 0 }, { "complete", E_COMPLETE, 0 }, { "currentSrc", E_CURSRC, 0 }, { "text", E_TEXT, 1 }, { "indeterminate", E_INDET, 1 }, { "selectionStart", E_SELSTART, 1 }, { "selectionEnd", E_SELEND, 1 }, { "type", E_INPUTTYPE, 1 }, { "offsetParent", E_OFFPARENT, 0 }, { "index", E_OPTINDEX, 0 }, { "defaultValue", E_DEFVALUE, 1 } };
    for (int i = 0; i < COUNT(ep); i++) both(rt, d->elem, ep[i].n, e_get, ep[i].w ? e_set : NULL, ep[i].m);
    both(rt, d->tag[N_template], "content", e_get, NULL, E_CONTENT);
    static const char *const geo[] = { "offsetWidth", "offsetHeight", "offsetLeft", "offsetTop", "clientWidth", "clientHeight", "clientLeft", "clientTop", "scrollWidth", "scrollHeight", "scrollLeft", "scrollTop" };
    for (int i = 0; i < COUNT(geo); i++) both(rt, d->elem, geo[i], g_get, i >= G_SL ? g_set : NULL, i);
    for (int i = 0; i < COUNT(on_types); i++) { char t[40]; snprintf(t, sizeof t, "on%s", on_types[i]); both(rt, d->node, t, on_read, on_write, i); }
    FNS(d->clist, { "add", c_op, 1, 0 }, { "remove", c_op, 1, 1 }, { "toggle", c_op, 1, 2 }, { "contains", c_op, 1, 3 }, { "replace", c_op, 2, 4 }, { "\001all", c_op, 0, 5 }, { "toString", c_op, 0, 6 });
    both(rt, d->clist, "value", c_op, NULL, 6);
    FNS(d->style, { "getPropertyValue", s_op, 1, 0 }, { "setProperty", s_op, 2, 1 }, { "removeProperty", s_op, 1, 2 }, { "getPropertyPriority", s_op, 1, 3 }, { "item", s_op, 1, 7 }, { "\001settext", s_op, 1, 5 });
    both(rt, d->style, "\001text", s_op, NULL, 4); both(rt, d->style, "length", s_op, NULL, 6);
    FNS(d->storage, { "getItem", l_op, 1, 0 }, { "setItem", l_op, 2, 1 }, { "removeItem", l_op, 1, 2 }, { "clear", l_op, 0, 3 }, { "key", l_op, 1, 4 });
    both(rt, d->storage, "length", l_op, NULL, 5);
    FNS(d->doc, { "getElementById", q_get, 1, 0 }, { "getElementsByName", q_get, 1, 3 }, { "createElement", w_create, 1, 0 }, { "createTextNode", w_create, 1, 1 }, { "createComment", w_create, 1, 2 }, { "createDocumentFragment", w_create, 0, 3 }, { "\001foreign", w_create, 1, 4 }, { "write", w_write, 1, 0 }, { "writeln", w_write, 1, 1 }, { "elementFromPoint", w_frompoint, 2, 0 });
    def_fn(rt, d->frag, "getElementById", q_get, 1, 0);
    static const struct { const char *n; int m, w; } dp[] = { { "URL", W_URL, 0 }, { "documentURI", W_URL, 0 }, { "baseURI", W_BASE, 0 }, { "referrer", W_REFERRER, 0 }, { "readyState", W_READY, 0 }, { "activeElement", W_ACTIVE, 0 }, { "currentScript", W_CURSCRIPT, 0 }, { "cookie", W_COOKIE, 1 }, { "head", W_HEAD, 0 }, { "body", W_BODY, 0 }, { "documentElement", W_DOCEL, 0 }, { "scrollingElement", W_DOCEL, 0 }, { "title", W_TITLE, 1 }, { "compatMode", W_COMPAT, 0 } };
    for (int i = 0; i < COUNT(dp); i++) both(rt, d->doc, dp[i].n, w_get, dp[i].w ? w_set : NULL, dp[i].m);
    static const struct { const char *n; int m; } wp[] = { { "innerWidth", W_INNERW }, { "innerHeight", W_INNERH }, { "outerWidth", W_INNERW }, { "outerHeight", W_INNERH }, { "scrollX", W_SCROLLX }, { "scrollY", W_SCROLLY }, { "pageXOffset", W_SCROLLX }, { "pageYOffset", W_SCROLLY }, { "devicePixelRatio", W_DPR }, { "document", W_DOCUMENT }, { "origin", W_ORIGIN }, { "\001url", W_URL }, { "\001focus", W_WINFOCUS } };
    for (int i = 0; i < COUNT(wp); i++) both(rt, g, wp[i].n, w_get, NULL, wp[i].m);
    both(rt, g, "localStorage", w_storage, NULL, 0); both(rt, g, "sessionStorage", w_storage, NULL, 1);
    FNS(g, { "setTimeout", w_timer, 2, 0 }, { "setInterval", w_timer, 2, 1 }, { "requestAnimationFrame", w_timer, 1, 2 }, { "clearTimeout", w_clear, 1, 0 }, { "clearInterval", w_clear, 1, 0 }, { "cancelAnimationFrame", w_clear, 1, 0 }, { "scrollTo", w_scroll, 2, 0 }, { "scroll", w_scroll, 2, 0 }, { "scrollBy", w_scroll, 2, 1 }, { "getComputedStyle", w_computed, 1, 0 }, { "alert", w_dialog, 1, 0 }, { "confirm", w_dialog, 1, 1 }, { "prompt", w_dialog, 2, 2 });
    /* what prelude.js builds on; it takes these names away again */
    o = new_plain(rt);
    def(rt, g, "__h", mk_obj(o), PF_ALL);
    FNS(o, { "nav", w_nav, 2, 0 }, { "hist", w_history, 2, 0 }, { "sel", w_selection, 0, 0 }, { "media", w_media, 1, 0 }, { "log", w_log, 0, 0 }, { "now", w_now, 0, 0 }, { "wall", w_now, 0, 1 }, { "random", w_random, 1, 0 }, { "form", w_formdata, 2, 0 }, { "url", w_urlparse, 2, 0 }, { "enc", w_utf8, 1, 0 }, { "dec", w_utf8, 2, 1 }, { "fetch", w_fetch, 6, 0 }, { "abort", w_abort, 1, 0 });
    d->depth = 1;
    JV r = run_text(rt, web_prelude, (int)sizeof web_prelude - 1, "prelude");
    if (is_exc(r)) report(rt, "prelude: ");
    js_jobs(rt);
    d->depth = 0;
}
void js_page_free(Page *p) { p->js = NULL; }                   /* everything is in the page's memory */

void js_run_script(Page *p, const char *src, int n, const char *url, Node *script)
{
    if (p->dead || !p->scripts_on || p->js_stopped) return;
    if (!p->js) js_page_init(p);
    RT *rt = p->js;
    if (!enter(rt)) return;
    Node *was = p->cur_script;
    p->cur_script = script;
    JV r = run_text(rt, src, n, url);
    if (is_exc(r)) report(rt, "Uncaught ");
    p->cur_script = was;
    leave(rt);
}
char *js_eval_text(Page *p, const char *src)
{
    if (!p->js) js_page_init(p);
    RT *rt = p->js;
    if (!enter(rt)) return wdup(&p->mem, "scripts are switched off");
    JV r = run_text(rt, src, (int)strlen(src), "eval");
    volatile JV hold = r;
    char *s;
    if (is_exc(r)) { char *e = rt->killed ? wdup(rt->m, rt->kill_why) : to_u8(rt, err_text(rt, rt->exc), NULL); Buf b = { rt->m, NULL, 0, 0 }; bstr(&b, "exception: "); bstr(&b, e); wf(rt->m, e); s = bdone(&b); if (!rt->killed) rt->exc = UNDEF; }
    else s = to_u8(rt, err_text(rt, r), NULL);
    (void)hold;
    leave(rt);
    return s;
}
