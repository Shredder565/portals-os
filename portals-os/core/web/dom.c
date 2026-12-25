/*
 * dom.c - the document tree: nodes, attributes, walking, text, writing HTML.
 */
#include "wint.h"

/* no tree is deeper than this (layout and painting go down the tree) */
#define MAX_DEPTH 512

Node *node_new(Page *p, int type, int name)
{
    Node *n = wa(&p->mem, sizeof *n);
    n->type = (u8)type; n->name = name; n->pg = p;
    n->all_next = p->all;
    if (p->all) p->all->all_prev = n;
    p->all = n;
    p->nnodes++;
    return n;
}
Node *node_text(Page *p, const char *s, int n)
{
    Node *t = node_new(p, ND_TEXT, 0);
    t->text = wdupn(&p->mem, s, n); t->len = n;
    return t;
}
void node_remove(Node *c)
{
    Node *p = c->parent;
    if (!p) return;
    if (c->prev) c->prev->next = c->next; else p->first = c->next;
    if (c->next) c->next->prev = c->prev; else p->last = c->prev;
    c->parent = c->prev = c->next = NULL;
}
void node_insert(Node *p, Node *c, Node *before)
{
    if (c == before) return;
    node_remove(c);
    if (before && before->parent != p) before = NULL;
    c->parent = p; c->next = before; c->prev = before ? before->prev : p->last;
    if (c->prev) c->prev->next = c; else p->first = c;
    if (before) before->prev = c; else p->last = c;
}
void node_append(Node *p, Node *c) { node_insert(p, c, NULL); }
void node_free_one(Node *n)
{
    Page *p = n->pg;
    Mem *m = &p->mem;
    if (n->js) js_node_gone(p, n);
    if (n->all_prev) n->all_prev->all_next = n->all_next; else p->all = n->all_next;
    if (n->all_next) n->all_next->all_prev = n->all_prev;
    for (int i = 0; i < n->nattrs; i++) wf(m, n->attrs[i].val);
    wf(m, n->attrs); wf(m, n->text); wf(m, n->cls); wf(m, n->value);
    wf(m, n->st); wf(m, n->before); wf(m, n->after);
    for (Listener *l = n->lis, *x; l; l = x) { x = l->next; wf(m, l); }
    p->nnodes--;
    wf(m, n);
}
void node_free_tree(Node *n)
{
    node_remove(n);
    Node *c = n;
    while (c) {                                        /* bottom up, without recursion */
        while (c->first) c = c->first;
        Node *up = c->parent, *nx = c->next;
        int end = c == n;
        if (c->tmpl) { Node *t = c->tmpl; c->tmpl = NULL; node_free_tree(t); }
        if (!end) node_remove(c);
        node_free_one(c);
        if (end) break;
        c = nx ? nx : up;
    }
}
static void attr_index(Node *n, int name, const char *v)
{
    Page *p = n->pg;
    if (name == N_id) n->idn = v && *v ? name_of(&p->names, v, (int)strlen(v)) : 0;
    if (name == N_class) {
        wf(&p->mem, n->cls); n->cls = NULL; n->ncls = 0;
        int cap = 0;
        for (const char *s = v ? v : ""; *s; ) {
            while (is_ws((u8)*s)) s++;
            const char *e = s;
            while (*e && !is_ws((u8)*e)) e++;
            if (e > s && n->ncls < 256) { GROW(&p->mem, n->cls, n->ncls, cap); n->cls[n->ncls++] = name_of(&p->names, s, (int)(e - s)); }
            s = e;
        }
    }
}
const char *attr(Node *n, int name)
{
    if (n->type != ND_ELEM) return NULL;
    for (int i = 0; i < n->nattrs; i++) if (n->attrs[i].name == name) return n->attrs[i].val;
    return NULL;
}
void attr_set(Node *n, int name, const char *v)
{
    if (n->type != ND_ELEM || !name) return;
    Mem *m = &n->pg->mem;
    char *copy = wdup(m, v);
    for (int i = 0; i < n->nattrs; i++) if (n->attrs[i].name == name) { wf(m, n->attrs[i].val); n->attrs[i].val = copy; attr_index(n, name, copy); return; }
    if (n->nattrs >= 1000) { wf(m, copy); return; }
    GROW(m, n->attrs, n->nattrs, n->acap);
    n->attrs[n->nattrs].name = name; n->attrs[n->nattrs++].val = copy;
    attr_index(n, name, copy);
}
void attr_del(Node *n, int name)
{
    for (int i = 0; i < n->nattrs; i++) if (n->attrs[i].name == name) {
        wf(&n->pg->mem, n->attrs[i].val);
        memmove(n->attrs + i, n->attrs + i + 1, (size_t)(n->nattrs - i - 1) * sizeof *n->attrs);
        n->nattrs--;
        attr_index(n, name, NULL);
        return;
    }
}
Node *node_skip(Node *n, Node *root)
{
    while (n && n != root) { if (n->next) return n->next; n = n->parent; }
    return NULL;
}
Node *node_walk(Node *n, Node *root) { return n->first ? n->first : node_skip(n, root); }
int node_in(Node *n, Node *a) { for (; n; n = n->parent) if (n == a) return 1; return 0; }
int node_connected(Node *n) { return n && node_in(n, n->pg->doc); }
Node *find_elem(Node *root, int name) { for (Node *n = root; n; n = node_walk(n, root)) if (n->type == ND_ELEM && n->name == name && !n->ns) return n; return NULL; }
Node *doc_elem(Page *p) { for (Node *n = p->doc ? p->doc->first : NULL; n; n = n->next) if (n->type == ND_ELEM) return n; return NULL; }
static Node *doc_kid(Page *p, int a, int b) { Node *h = doc_elem(p); for (Node *n = h ? h->first : NULL; n; n = n->next) if (n->type == ND_ELEM && (n->name == a || n->name == b)) return n; return NULL; }
Node *doc_body(Page *p) { return doc_kid(p, N_body, N_frameset); }
Node *doc_head(Page *p) { return doc_kid(p, N_head, N_head); }
Node *by_id(Page *p, int idn) { if (idn && p->doc) for (Node *n = p->doc; n; n = node_walk(n, p->doc)) if (n->idn == idn && n->type == ND_ELEM) return n; return NULL; }
int node_depth_ok(Node *parent, Node *c)
{
    int d = 0, h = 0, k = 0;
    for (Node *n = parent; n; n = n->parent) d++;
    for (Node *n = c; n; ) {
        if (k > h) h = k;
        if (d + k > MAX_DEPTH) return 0;
        if (n->first) { n = n->first; k++; continue; }
        while (n != c && !n->next) { n = n->parent; k--; }
        if (n == c) break;
        n = n->next;
    }
    return d + h <= MAX_DEPTH;
}
char *node_text_content(Node *n, int *len)
{
    Buf b = { &n->pg->mem, NULL, 0, 0 };
    if (n->type == ND_TEXT || n->type == ND_COMMENT) bput(&b, n->text, n->len);
    else for (Node *c = n; c; c = node_walk(c, n)) if (c->type == ND_TEXT) bput(&b, c->text, c->len);
    char *s = bdone(&b);
    if (len) *len = b.n;
    return s;
}
void node_set_text(Node *n, const char *s, int len)
{
    char *t = wdupn(&n->pg->mem, s, len);
    wf(&n->pg->mem, n->text);
    n->text = t; n->len = len;
}
Node *node_clone(Node *n, int deep)
{
    Page *p = n->pg;
    Node *c = node_new(p, n->type, n->name);
    c->ns = n->ns;
    c->checked = n->checked; c->dirty_checked = n->dirty_checked;
    if (n->text) { c->text = wdupn(&p->mem, n->text, n->len); c->len = n->len; }
    if (n->value) { c->value = wdup(&p->mem, n->value); c->dirty_value = n->dirty_value; }
    for (int i = 0; i < n->nattrs; i++) attr_set(c, n->attrs[i].name, n->attrs[i].val);
    if (deep && stack_ok(&p->mem)) {
        for (Node *k = n->first; k; k = k->next) node_append(c, node_clone(k, 1));
        if (n->tmpl) c->tmpl = node_clone(n->tmpl, 1);
    }
    return c;
}

/* ---- writing HTML ------------------------------------------------------------------- */
int is_void_elem(int n)
{
    switch (n) {
    case N_area: case N_base: case N_br: case N_col: case N_embed: case N_hr: case N_img: case N_input: case N_link: case N_meta: case N_param: case N_source: case N_track: case N_wbr:
    case N_bgsound: case N_basefont: case N_frame: case N_keygen: return 1;
    }
    return 0;
}
static void esc(Buf *b, const char *s, int n, int in_attr)
{
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (c == '&') bstr(b, "&amp;");
        else if (c == '"' && in_attr) bstr(b, "&quot;");
        else if (c == '<' && !in_attr) bstr(b, "&lt;");
        else if (c == '>' && !in_attr) bstr(b, "&gt;");
        else if ((u8)c == 0xC2 && i + 1 < n && (u8)s[i + 1] == 0xA0) { bstr(b, "&nbsp;"); i++; }
        else bch(b, c);
    }
}
static int raw_text(Node *n)
{
    if (!n || n->type != ND_ELEM) return 0;
    switch (n->name) { case N_script: case N_style: case N_xmp: case N_iframe: case N_noembed: case N_noframes: case N_plaintext: return 1; case N_noscript: return n->pg->scripts_on; }
    return 0;
}
void html_serialize(Buf *b, Node *n, int outer)
{
    Page *p = n->pg;
    if (!stack_ok(&p->mem)) return;
    if (outer) switch (n->type) {
    case ND_TEXT: if (raw_text(n->parent)) bput(b, n->text, n->len); else esc(b, n->text, n->len, 0); return;
    case ND_COMMENT: bstr(b, "<!--"); bput(b, n->text, n->len); bstr(b, "-->"); return;
    case ND_DOCTYPE: bstr(b, "<!DOCTYPE "); bstr(b, name_str(&p->names, n->name)); bch(b, '>'); return;
    case ND_ELEM:
        bch(b, '<'); bstr(b, name_str(&p->names, n->name));
        for (int i = 0; i < n->nattrs; i++) { bch(b, ' '); bstr(b, name_str(&p->names, n->attrs[i].name)); bstr(b, "=\""); esc(b, n->attrs[i].val, (int)strlen(n->attrs[i].val), 1); bch(b, '"'); }
        bch(b, '>');
        if (is_void_elem(n->name) && !n->ns) return;
    }
    for (Node *c = (n->tmpl ? n->tmpl : n)->first; c; c = c->next) html_serialize(b, c, 1);
    if (outer && n->type == ND_ELEM) { bstr(b, "</"); bstr(b, name_str(&p->names, n->name)); bch(b, '>'); }
}
