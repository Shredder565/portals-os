/*
 * aml.c - the AML interpreter: objects, namespace, the executor.
 *
 * Design (see aml.h): byte code is executed in place. eval() runs one term
 * (an opcode with its operands) and returns its value (a new reference) or
 * NULL for statements; exec_list() runs a TermList until its end or until
 * Return/Break/Continue. Methods are byte ranges called with a fresh
 * aml_ctx (Arg0-6, Local0-7). Errors set A.err: every loop stops and the
 * error unwinds to aml_eval (the whole call chain is abandoned, like ACPICA);
 * at table load an error abandons only the enclosing block and loading goes on.
 *
 * Semantics follow the ACPI 6.5 specification and, where it is silent, what
 * ACPICA / Windows do (implicit conversion on Store to named objects, Arg
 * references written through, names in packages resolved when used, a
 * 10-second guard on While loops, _OSI answered like Windows 11).
 */
#include "aml_int.h"

aml_state A;
int aml_debug = 1;

/* ---- errors -------------------------------------------------------------------- */
void aml_fail(const char *fmt, ...)
{
    if (A.err) return;
    A.err = 1;
    va_list ap; va_start(ap, fmt);
    fmt_vsnprintf(A.errmsg, sizeof A.errmsg, fmt, ap);
    va_end(ap);
}

int aml_last_error(char *buf, int size) { fmt_snprintf(buf, (size_t)size, "%s", A.errmsg); return A.errmsg[0] != 0; }

/* ---- objects -------------------------------------------------------------------- */
aml_obj *obj_new(int type)
{
    aml_obj *o = kzalloc(sizeof *o);
    if (!o) { aml_fail("out of memory"); return NULL; }
    o->refs = 1; o->type = (u8)type;
    A.st.objects_live++;
    return o;
}

void obj_ref(aml_obj *o) { if (o) o->refs++; }

void aml_unref(aml_obj *o)
{
    if (!o || --o->refs > 0) return;
    A.st.objects_live--;
    switch (o->type) {
    case AML_STR: kfree(o->str.ptr); break;
    case AML_BUF: if (!(o->flags & OBJF_STATIC)) kfree(o->buf.ptr); break;
    case AML_PKG: for (u32 i = 0; i < o->pkg.n; i++) aml_unref(o->pkg.e[i]); kfree(o->pkg.e); break;
    case AML_BUFFIELD: aml_unref(o->bf.buf); break;
    case AML_FIELD: aml_unref(o->fld.conn); break;
    case AML_REF: aml_unref(o->ref.target); kfree(o->ref.path); break;
    }
    kfree(o);
}

aml_obj *aml_new_int(u64 v) { aml_obj *o = obj_new(AML_INT); if (o) o->ival = v; return o; }

static aml_obj *new_str_n(const char *s, u32 n)
{
    aml_obj *o = obj_new(AML_STR);
    if (!o) return NULL;
    o->str.ptr = kmalloc(n + 1);
    if (!o->str.ptr) { kfree(o); A.st.objects_live--; aml_fail("out of memory"); return NULL; }
    if (n) memcpy(o->str.ptr, s, n);
    o->str.ptr[n] = 0; o->str.len = n;
    return o;
}
aml_obj *aml_new_str(const char *s) { return new_str_n(s, (u32)strlen(s)); }

aml_obj *aml_new_buf(const void *data, u32 len)
{
    aml_obj *o = obj_new(AML_BUF);
    if (!o) return NULL;
    o->buf.ptr = kzalloc(len ? len : 1);
    if (!o->buf.ptr) { kfree(o); A.st.objects_live--; aml_fail("out of memory"); return NULL; }
    if (data && len) memcpy(o->buf.ptr, data, len);
    o->buf.len = len;
    return o;
}

aml_obj *aml_new_pkg(u32 n)
{
    aml_obj *o = obj_new(AML_PKG);
    if (!o) return NULL;
    o->pkg.e = kzalloc(sizeof(aml_obj *) * (n ? n : 1));
    if (!o->pkg.e) { kfree(o); A.st.objects_live--; aml_fail("out of memory"); return NULL; }
    o->pkg.n = n;
    for (u32 i = 0; i < n; i++) o->pkg.e[i] = obj_new(AML_UNINIT);
    return o;
}

void aml_pkg_set(aml_obj *pkg, u32 i, aml_obj *elem)
{
    if (!pkg || pkg->type != AML_PKG || i >= pkg->pkg.n) { aml_unref(elem); return; }
    aml_unref(pkg->pkg.e[i]);
    pkg->pkg.e[i] = elem;
}

/* A new object with the same value: strings/buffers get their own data,
 * packages their own element array (elements are copied the same way). */
aml_obj *obj_copy(aml_obj *o)
{
    if (!o) return NULL;
    switch (o->type) {
    case AML_INT: return aml_new_int(o->ival);
    case AML_STR: return new_str_n(o->str.ptr, o->str.len);
    case AML_BUF: return aml_new_buf(o->buf.ptr, o->buf.len);
    case AML_PKG: {
        aml_obj *n = aml_new_pkg(o->pkg.n);
        if (!n) return NULL;
        for (u32 i = 0; i < o->pkg.n; i++) aml_pkg_set(n, i, obj_copy(o->pkg.e[i]));
        return n;
    }
    case AML_REF:
        if (o->ref.kind == REF_NAME) {
            aml_obj *n = obj_new(AML_REF);
            if (!n) return NULL;
            n->ref = o->ref;
            n->ref.path = NULL; n->ref.target = NULL;
            if (o->ref.path) { n->ref.path = kmalloc(strlen(o->ref.path) + 1); if (n->ref.path) strcpy(n->ref.path, o->ref.path); }
            return n;
        }
        obj_ref(o);                                          /* other references are shared */
        return o;
    default:
        obj_ref(o);
        return o;
    }
}

void aml_get(aml_obj *o, aml_value *v)
{
    memset(v, 0, sizeof *v);
    if (!o) return;
    v->type = o->type;
    switch (o->type) {
    case AML_INT: v->ival = o->ival; break;
    case AML_STR: v->len = o->str.len; v->data = (const u8 *)o->str.ptr; break;
    case AML_BUF: v->len = o->buf.len; v->data = o->buf.ptr; break;
    case AML_PKG: v->len = o->pkg.n; break;
    }
}

/* ---- names ------------------------------------------------------------------------ */
typedef struct { u8 root, up; u16 nseg; const u8 *seg; } aml_name_t;

static int is_lead(u8 b) { return b == '\\' || b == '^' || b == 0x2E || b == 0x2F || b == '_' || (b >= 'A' && b <= 'Z'); }

/* PkgLength: returns the encoded value (the length counts its own bytes). */
static u32 pkglen_raw(const u8 **pp, const u8 *end)
{
    const u8 *p = *pp;
    if (p >= end) { aml_fail("PkgLength past the end"); return 0; }
    u8 lead = *p++;
    int n = lead >> 6;
    u32 len;
    if (!n) len = lead & 0x3F;
    else {
        len = lead & 0x0F;
        for (int i = 0; i < n; i++) { if (p >= end) { aml_fail("PkgLength past the end"); return 0; } len |= (u32)*p++ << (4 + 8 * i); }
    }
    *pp = p;
    return len;
}

/* PkgLength at *pp: *pp moves past it; returns the end of the package. */
static const u8 *pkg_end(const u8 **pp, const u8 *end)
{
    const u8 *start = *pp;
    u32 len = pkglen_raw(pp, end);
    const u8 *e = start + len;
    if (A.err) return *pp;
    if (e > end || e < *pp) { aml_fail("package (%u bytes) runs past its parent", len); return *pp; }
    return e;
}

static int parse_name(const u8 **pp, const u8 *end, aml_name_t *n)
{
    const u8 *p = *pp;
    memset(n, 0, sizeof *n);
    if (p < end && *p == '\\') { n->root = 1; p++; }
    else while (p < end && *p == '^') { n->up++; p++; }
    if (p >= end) { aml_fail("name past the end"); return -1; }
    if (*p == 0) { p++; n->nseg = 0; }
    else if (*p == 0x2E) { n->nseg = 2; p++; }
    else if (*p == 0x2F) { if (p + 1 >= end) { aml_fail("bad name"); return -1; } n->nseg = p[1]; p += 2; }
    else n->nseg = 1;
    n->seg = p;
    p += 4 * n->nseg;
    if (p > end) { aml_fail("name past the end"); return -1; }
    for (int i = 0; i < 4 * n->nseg; i++) {
        u8 c = n->seg[i];
        if (!(c == '_' || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) { aml_fail("bad name character 0x%x", c); return -1; }
    }
    *pp = p;
    return 0;
}

static void name_text(const aml_name_t *n, char *buf, int size)
{
    int k = 0;
    if (n->root && k < size - 1) buf[k++] = '\\';
    for (int i = 0; i < n->up && k < size - 1; i++) buf[k++] = '^';
    for (int s = 0; s < n->nseg; s++) {
        if (s && k < size - 1) buf[k++] = '.';
        for (int i = 0; i < 4 && k < size - 1; i++) buf[k++] = (char)n->seg[4 * s + i];
    }
    buf[k] = 0;
}

/* ---- namespace ---------------------------------------------------------------------- */
aml_node *ns_lookup_seg(aml_node *parent, const char *seg)
{
    for (aml_node *c = parent ? parent->child : NULL; c; c = c->next)
        if (!memcmp(c->name, seg, 4)) return c;
    return NULL;
}

aml_node *deref_alias(aml_node *n)
{
    for (int i = 0; n && n->type == AML_ALIAS && i < 8; i++) n = n->obj ? n->obj->alias.target : NULL;
    return n;
}

aml_node *ns_create(aml_ctx *c, aml_node *parent, const char *seg, int type, aml_obj *obj)
{
    aml_node *n = kzalloc(sizeof *n);
    if (!n) { aml_fail("out of memory"); aml_unref(obj); return NULL; }
    memcpy(n->name, seg, 4);
    n->parent = parent; n->type = (u8)type; n->obj = obj;
    if (parent) {
        if (parent->last_child) parent->last_child->next = n; else parent->child = n;
        parent->last_child = n;
    }
    A.st.nodes++;
    if (type == AML_METHOD) A.st.methods++;
    if (type == AML_DEVICE) A.st.devices++;
    if (c && !c->load) {                                     /* made by a method: goes when it returns */
        n->temp = 1;
        if (c->ntemps == c->captemps) {
            int nc = c->captemps ? c->captemps * 2 : 8;
            aml_node **t = kmalloc(sizeof(aml_node *) * nc);
            if (t) { if (c->temps) { memcpy(t, c->temps, sizeof(aml_node *) * c->ntemps); kfree(c->temps); } c->temps = t; c->captemps = nc; }
        }
        if (c->ntemps < c->captemps) c->temps[c->ntemps++] = n;
    }
    return n;
}

void ns_delete(aml_node *n)
{
    if (!n) return;
    while (n->child) ns_delete(n->child);
    aml_node *p = n->parent;
    if (p) {
        aml_node *prev = NULL;
        for (aml_node *c = p->child; c; prev = c, c = c->next)
            if (c == n) {
                if (prev) prev->next = n->next; else p->child = n->next;
                if (p->last_child == n) p->last_child = prev;
                break;
            }
    }
    if (n->type == AML_METHOD) A.st.methods--;
    if (n->type == AML_DEVICE) A.st.devices--;
    A.st.nodes--;
    aml_unref(n->obj);
    kfree(n);
}

/* Resolve a parsed name. search: the single-segment search rules (scope,
 * then each parent up to the root). Returns NULL if not found. */
static aml_node *resolve(aml_node *scope, const aml_name_t *nm, int search)
{
    aml_node *s = nm->root ? A.root : scope;
    for (int i = 0; i < nm->up && s; i++) s = s->parent;
    if (!s) return NULL;
    if (nm->nseg == 0) return s;
    if (nm->nseg == 1 && search && !nm->root && !nm->up) {
        for (aml_node *t = s; t; t = t->parent) {
            aml_node *r = ns_lookup_seg(t, (const char *)nm->seg);
            if (r) return r;
        }
        return NULL;
    }
    for (int i = 0; i < nm->nseg && s; i++) s = ns_lookup_seg(deref_alias(s), (const char *)nm->seg + 4 * i);
    return s;
}

aml_node *ns_resolve(aml_node *scope, const u8 *name, int search)
{
    const u8 *p = name;
    aml_name_t nm;
    int e = A.err;
    if (parse_name(&p, name + 1024, &nm) < 0) { if (!e) { A.err = 0; } return NULL; }
    return resolve(scope, &nm, search);
}

/* For a new object: the parent node and the last segment of the name. */
static aml_node *resolve_parent(aml_node *scope, const aml_name_t *nm, const char **seg)
{
    if (nm->nseg == 0) { aml_fail("empty name for a new object"); return NULL; }
    aml_name_t p = *nm;
    p.nseg--;
    *seg = (const char *)nm->seg + 4 * (nm->nseg - 1);
    aml_node *r = resolve(scope, &p, 0);
    return deref_alias(r);
}

/* Text path (C callers): "\\_SB.PCI0.LPCB", "^FOO", "_STA"; segments shorter than 4 are padded with '_'. */
static aml_node *find_text(aml_node *scope, const char *path, int search)
{
    if (!path || !*path) return scope;
    u8 enc[260];
    int k = 0;
    const char *s = path;
    if (*s == '\\') { enc[k++] = '\\'; s++; }
    while (*s == '^') { enc[k++] = '^'; s++; }
    int nseg = 0;
    u8 segs[240];
    while (*s && nseg < 60) {
        int i = 0;
        while (*s && *s != '.') { if (i < 4) segs[4 * nseg + i] = (u8)((*s >= 'a' && *s <= 'z') ? *s - 32 : *s); i++; s++; }
        for (; i < 4; i++) segs[4 * nseg + i] = '_';
        nseg++;
        if (*s == '.') s++;
    }
    if (nseg == 0) enc[k++] = 0;
    else if (nseg == 2) enc[k++] = 0x2E;
    else if (nseg > 2) { enc[k++] = 0x2F; enc[k++] = (u8)nseg; }
    memcpy(enc + k, segs, 4 * nseg);
    k += 4 * nseg;
    const u8 *p = enc;
    aml_name_t nm;
    if (parse_name(&p, enc + k, &nm) < 0) { A.err = 0; return NULL; }
    return resolve(scope ? scope : A.root, &nm, search);
}

aml_node *aml_root(void) { return A.root; }
aml_node *aml_find(aml_node *scope, const char *path) { return find_text(scope, path, 0); }
int aml_exists(aml_node *scope, const char *path) { return find_text(scope, path, 0) != NULL; }
const char *aml_name(aml_node *n) { static char b[5]; if (!n) return "?"; memcpy(b, n->name, 4); b[4] = 0; return b; }
aml_node *aml_parent(aml_node *n) { return n ? n->parent : NULL; }
aml_node *aml_child(aml_node *n, aml_node *after) { return after ? after->next : n ? n->child : NULL; }
int aml_type(aml_node *n) { n = deref_alias(n); return n ? n->type : -1; }

int aml_path(aml_node *n, char *buf, int size)
{
    aml_node *chain[64];
    int d = 0;
    for (aml_node *t = n; t && t != A.root && d < 64; t = t->parent) chain[d++] = t;
    int k = 0;
    if (size > 1) buf[k++] = '\\';
    for (int i = d - 1; i >= 0; i--) {
        for (int j = 0; j < 4 && k < size - 1; j++) buf[k++] = chain[i]->name[j];
        if (i && k < size - 1) buf[k++] = '.';
    }
    if (size > 0) buf[k < size ? k : size - 1] = 0;
    return k;
}

void aml_walk(aml_node *start, int (*fn)(aml_node *n, int depth, void *ctx), void *ctx)
{
    if (!start) start = A.root;
    /* iterative depth-first walk (namespaces can be deep) */
    aml_node *n = start->child;
    int depth = 1;
    while (n) {
        int r = fn(n, depth, ctx);
        if (r < 0) return;
        if (r == 0 && n->child) { n = n->child; depth++; continue; }
        while (n && !n->next) {
            n = n->parent; depth--;
            if (n == start || depth <= 0) return;
        }
        if (n) n = n->next;
    }
}

/* ---- references ----------------------------------------------------------------------- */
static aml_obj *new_ref(int kind)
{
    aml_obj *o = obj_new(AML_REF);
    if (o) o->ref.kind = (u8)kind;
    return o;
}

static aml_node *refname_node(aml_obj *r)
{
    if (!r->ref.node && r->ref.path) {
        r->ref.node = find_text(r->ref.scope, r->ref.path, 1);
    }
    return r->ref.node;
}

aml_obj *aml_pkg_elem(aml_obj *pkg, u32 i)
{
    if (!pkg || pkg->type != AML_PKG || i >= pkg->pkg.n) return NULL;
    aml_obj *e = pkg->pkg.e[i];
    if (e && e->type == AML_REF && e->ref.kind == REF_NAME) {
        aml_node *n = deref_alias(refname_node(e));
        if (n && n->obj && (n->type == AML_INT || n->type == AML_STR || n->type == AML_BUF || n->type == AML_PKG)) return n->obj;
    }
    return e;
}

aml_node *aml_pkg_elem_node(aml_obj *pkg, u32 i)
{
    if (!pkg || pkg->type != AML_PKG || i >= pkg->pkg.n) return NULL;
    aml_obj *e = pkg->pkg.e[i];
    if (e && e->type == AML_REF && (e->ref.kind == REF_NAME || e->ref.kind == REF_NODE))
        return e->ref.kind == REF_NAME ? refname_node(e) : e->ref.node;
    if (e && e->type == AML_STR) return find_text(A.root, e->str.ptr, 1);
    return NULL;
}

int aml_pkg_int(aml_obj *pkg, u32 i, u64 *v)
{
    aml_obj *e = aml_pkg_elem(pkg, i);
    return e ? to_int(e, v) : -1;
}

/* the value a reference points to (new reference) */
static aml_obj *deref(aml_ctx *c, aml_obj *r)
{
    if (!r) return NULL;
    if (r->type != AML_REF) { obj_ref(r); return r; }
    switch (r->ref.kind) {
    case REF_NODE: return node_value(c, r->ref.node);
    case REF_NAME: {
        aml_node *n = refname_node(r);
        if (!n) { aml_fail("unresolved name %s in a package", r->ref.path ? r->ref.path : "?"); return NULL; }
        return node_value(c, n);
    }
    case REF_OBJ: obj_ref(r->ref.target); return r->ref.target;
    case REF_INDEX: {
        aml_obj *t = r->ref.target;
        u32 i = r->ref.index;
        if (t->type == AML_PKG) {
            if (i >= t->pkg.n) { aml_fail("Index %u past the package (%u)", i, t->pkg.n); return NULL; }
            aml_obj *e = t->pkg.e[i];
            if (e->type == AML_REF && e->ref.kind == REF_NAME) return deref(c, e);
            obj_ref(e); return e;
        }
        if (t->type == AML_BUF) { if (i >= t->buf.len) { aml_fail("Index past the buffer"); return NULL; } return aml_new_int(t->buf.ptr[i]); }
        if (t->type == AML_STR) { if (i >= t->str.len) { aml_fail("Index past the string"); return NULL; } return aml_new_int((u8)t->str.ptr[i]); }
        aml_fail("Index of a %d", t->type);
        return NULL;
    }
    }
    return NULL;
}

/* Read a named object (Name, field, ...): new reference. */
aml_obj *node_value(aml_ctx *c, aml_node *n)
{
    n = deref_alias(n);
    if (!n) { aml_fail("alias to nothing"); return NULL; }
    switch (n->type) {
    case AML_FIELD: return field_read(c, n);
    case AML_BUFFIELD: return buffield_read(n->obj);
    case AML_INT: case AML_STR: case AML_BUF: case AML_PKG: case AML_UNINIT: case AML_DDB:
        if (n->obj) { obj_ref(n->obj); return n->obj; }
        return aml_new_int(0);
    default: {                                              /* devices, mutexes, regions...: a reference */
        aml_obj *r = new_ref(REF_NODE);
        if (r) r->ref.node = n;
        return r;
    }
    }
}

/* ---- the executor ------------------------------------------------------------------------- */
static aml_obj *eval(aml_ctx *c, const u8 **pp, const u8 *end);

/* a TermArg that must produce a value */
static aml_obj *operand(aml_ctx *c, const u8 **pp, const u8 *end)
{
    if (*pp >= end) { aml_fail("operand missing"); return NULL; }
    const u8 *at = *pp;
    aml_obj *o = eval(c, pp, end);
    if (!o && !A.err) aml_fail("opcode 0x%x has no value", *at);
    if (o && o->type == AML_REF && o->ref.kind == REF_NAME) { aml_obj *v = deref(c, o); aml_unref(o); return v; }
    return o;
}

static int operand_int(aml_ctx *c, const u8 **pp, const u8 *end, u64 *v)
{
    aml_obj *o = operand(c, pp, end);
    if (!o) { *v = 0; return -1; }
    int r = to_int(o, v);
    if (r) aml_fail("operand (type %d) is not an integer", o->type);
    aml_unref(o);
    return r;
}

/* Targets: where Store and the operators with a Target write. */
enum { T_NONE, T_NODE, T_LOCAL, T_ARG, T_DEBUG, T_REF, T_MISSING };
typedef struct { int kind; aml_node *node; int idx; aml_obj *ref; } target_t;

static void target_done(target_t *t) { if (t->kind == T_REF) aml_unref(t->ref); t->ref = NULL; }

/* SuperName / Target. quiet: an unknown name is T_MISSING instead of an error (CondRefOf). */
static int parse_target(aml_ctx *c, const u8 **pp, const u8 *end, target_t *t, int quiet)
{
    memset(t, 0, sizeof *t);
    const u8 *p = *pp;
    if (p >= end) { aml_fail("target missing"); return -1; }
    u8 op = *p;
    if (op == 0x00) { *pp = p + 1; t->kind = T_NONE; return 0; }
    if (op >= 0x60 && op <= 0x67) { *pp = p + 1; t->kind = T_LOCAL; t->idx = op - 0x60; return 0; }
    if (op >= 0x68 && op <= 0x6E) { *pp = p + 1; t->kind = T_ARG; t->idx = op - 0x68; return 0; }
    if (op == 0x5B && p + 1 < end && p[1] == 0x31) { *pp = p + 2; t->kind = T_DEBUG; return 0; }
    if (is_lead(op)) {
        aml_name_t nm;
        if (parse_name(&p, end, &nm) < 0) return -1;
        aml_node *n = resolve(c->scope, &nm, 1);
        if (!n) {
            if (quiet & 1) { *pp = p; t->kind = T_MISSING; return 0; }
            char b[64]; name_text(&nm, b, sizeof b);
            aml_fail("target %s not found", b);
            return -1;
        }
        n = deref_alias(n);
        if (n->type == AML_METHOD && n->obj && !quiet) {       /* MethodInvocation as a SuperName: it returns a reference */
            *pp = p;
            int na = n->obj->m.flags & 7;
            aml_obj *args[7] = { 0 };
            for (int i = 0; i < na && !A.err; i++) args[i] = operand(c, pp, end);
            aml_obj *r = A.err ? NULL : call_method(c, n, args, na);
            for (int i = 0; i < na; i++) aml_unref(args[i]);
            if (!r) return -1;
            if (r->type != AML_REF) { aml_unref(r); aml_fail("method target did not return a reference"); return -1; }
            t->kind = T_REF; t->ref = r;
            return 0;
        }
        *pp = p; t->kind = T_NODE; t->node = n;
        return 0;
    }
    /* Index, RefOf, DerefOf ... evaluate to a reference */
    aml_obj *r = eval(c, pp, end);
    if (!r) { if (!A.err) aml_fail("bad target opcode 0x%x", op); return -1; }
    if (r->type != AML_REF) {
        /* DerefOf("\\NAME") / a string that names an object */
        aml_unref(r);
        aml_fail("target is not a reference (opcode 0x%x)", op);
        return -1;
    }
    t->kind = T_REF; t->ref = r;
    return 0;
}

static void debug_print(aml_obj *v, int depth)
{
    if (!v) { aml_os_log("[acpi] Debug: (null)\n"); return; }
    switch (v->type) {
    case AML_INT: aml_os_log("[acpi] Debug: 0x%llx\n", v->ival); break;
    case AML_STR: aml_os_log("[acpi] Debug: \"%s\"\n", v->str.ptr); break;
    case AML_BUF: {
        char b[100]; int k = 0;
        for (u32 i = 0; i < v->buf.len && k < 90; i++) k += fmt_snprintf(b + k, sizeof b - k, "%02x ", v->buf.ptr[i]);
        b[k] = 0;
        aml_os_log("[acpi] Debug: buffer[%u] %s\n", v->buf.len, b);
        break;
    }
    case AML_PKG:
        aml_os_log("[acpi] Debug: package[%u]\n", v->pkg.n);
        if (depth < 1) for (u32 i = 0; i < v->pkg.n && i < 8; i++) debug_print(v->pkg.e[i], depth + 1);
        break;
    default: aml_os_log("[acpi] Debug: object type %d\n", v->type);
    }
}

static int store_node(aml_ctx *c, aml_node *n, aml_obj *v, int copyobj)
{
    n = deref_alias(n);
    if (!n) return -1;
    if (v->type == AML_REF && v->ref.kind == REF_NAME) {    /* a package element naming an object */
        aml_obj *d = deref(c, v);
        if (!d) return -1;
        int r = store_node(c, n, d, copyobj);
        aml_unref(d);
        return r;
    }
    if (n->type == AML_FIELD) return field_write(c, n, v);
    if (n->type == AML_BUFFIELD) return buffield_write(n->obj, v);
    aml_obj *nv = NULL;
    if (copyobj || n->type == AML_UNINIT || n->type == AML_DDB) nv = obj_copy(v);
    else switch (n->type) {
    case AML_INT: { u64 x; if (to_int(v, &x)) { aml_fail("store: %d to an integer", v->type); return -1; } nv = aml_new_int(x & A.ones); break; }
    case AML_STR: nv = to_str(v, 0); break;
    case AML_BUF: {                                          /* into the existing buffer (fields point at it) */
        aml_obj *b = to_buf(v);
        if (!b) return -1;
        aml_obj *t = n->obj;
        if (t->flags & OBJF_STATIC) {
            u8 *d = kmalloc(t->buf.len ? t->buf.len : 1);
            if (d) { memcpy(d, t->buf.ptr, t->buf.len); t->buf.ptr = d; t->flags &= (u8)~OBJF_STATIC; }
        }
        if (t->buf.len == 0) {
            u8 *d = kzalloc(b->buf.len ? b->buf.len : 1);
            if (d) { kfree(t->buf.ptr); t->buf.ptr = d; t->buf.len = b->buf.len; }
        }
        if (b->buf.len <= t->buf.len) { memset(t->buf.ptr, 0, t->buf.len); memcpy(t->buf.ptr, b->buf.ptr, b->buf.len); }
        else memcpy(t->buf.ptr, b->buf.ptr, t->buf.len);
        aml_unref(b);
        return 0;
    }
    case AML_PKG:
        if (v->type != AML_PKG) { aml_fail("store: %d to a package", v->type); return -1; }
        nv = obj_copy(v);
        break;
    default:
        aml_fail("store to %s (type %d) not possible", aml_name(n), n->type);
        return -1;
    }
    if (!nv) return -1;
    aml_unref(n->obj);
    n->obj = nv;
    n->type = nv->type;
    return 0;
}

static int store_ref(aml_ctx *c, aml_obj *r, aml_obj *v, int copyobj)
{
    switch (r->ref.kind) {
    case REF_NODE: return store_node(c, r->ref.node, v, copyobj);
    case REF_NAME: { aml_node *n = refname_node(r); if (!n) { aml_fail("store through an unresolved name"); return -1; } return store_node(c, n, v, copyobj); }
    case REF_OBJ: {
        aml_obj *t = r->ref.target;
        if (t->type == AML_INT) { u64 x; if (to_int(v, &x)) return -1; t->ival = x & A.ones; return 0; }   /* RefOf(Local) */
        aml_fail("store through RefOf of a %d", t->type);
        return -1;
    }
    case REF_INDEX: {
        aml_obj *t = r->ref.target;
        u32 i = r->ref.index;
        u64 x;
        if (t->type == AML_PKG) {
            if (i >= t->pkg.n) { aml_fail("store past the package"); return -1; }
            aml_obj *e = t->pkg.e[i];
            if (e->type == AML_REF && e->ref.kind == REF_NAME) return store_ref(c, e, v, copyobj);
            aml_pkg_set(t, i, obj_copy(v));
            return 0;
        }
        if (to_int(v, &x)) { aml_fail("store: not an integer for a byte"); return -1; }
        if (t->type == AML_BUF && i < t->buf.len) {
            if (t->flags & OBJF_STATIC) { u8 *d = kmalloc(t->buf.len); if (!d) return -1; memcpy(d, t->buf.ptr, t->buf.len); t->buf.ptr = d; t->flags &= (u8)~OBJF_STATIC; }
            t->buf.ptr[i] = (u8)x; return 0;
        }
        if (t->type == AML_STR && i < t->str.len) { t->str.ptr[i] = (char)x; return 0; }
        aml_fail("store past the buffer/string");
        return -1;
    }
    }
    return -1;
}

/* Store (copyobj 0) or CopyObject (1) v into target. */
static int store(aml_ctx *c, target_t *t, aml_obj *v, int copyobj)
{
    if (!v) return -1;
    switch (t->kind) {
    case T_NONE: case T_MISSING: return 0;
    case T_DEBUG: if (aml_debug) debug_print(v, 0); return 0;
    case T_LOCAL: {
        aml_obj *nv = (v->type == AML_REF && v->ref.kind != REF_NAME) ? (obj_ref(v), v) : obj_copy(v);
        if (!nv) return -1;
        aml_unref(c->loc[t->idx]); c->loc[t->idx] = nv;
        return 0;
    }
    case T_ARG: {
        aml_obj *a = c->arg[t->idx];
        if (a && a->type == AML_REF && !copyobj && a->ref.kind != REF_NAME) return store_ref(c, a, v, 0);
        aml_obj *nv = (v->type == AML_REF && v->ref.kind != REF_NAME) ? (obj_ref(v), v) : obj_copy(v);
        if (!nv) return -1;
        aml_unref(c->arg[t->idx]); c->arg[t->idx] = nv;
        return 0;
    }
    case T_NODE: return store_node(c, t->node, v, copyobj);
    case T_REF: return store_ref(c, t->ref, v, copyobj);
    }
    return -1;
}

/* value of a target (Increment, Decrement...): new reference */
static aml_obj *target_value(aml_ctx *c, target_t *t)
{
    switch (t->kind) {
    case T_LOCAL: if (!c->loc[t->idx]) { aml_fail("Local%d is not set", t->idx); return NULL; } return deref(c, c->loc[t->idx]);
    case T_ARG: if (!c->arg[t->idx]) { aml_fail("Arg%d is not set", t->idx); return NULL; } return deref(c, c->arg[t->idx]);
    case T_NODE: return node_value(c, t->node);
    case T_REF: return deref(c, t->ref);
    }
    aml_fail("no value in this target");
    return NULL;
}

/* the object a SuperName stands for, without reading fields (ObjectType, SizeOf, RefOf) */
static int target_type(aml_ctx *c, target_t *t)
{
    aml_obj *o = NULL;
    switch (t->kind) {
    case T_LOCAL: o = c->loc[t->idx]; break;
    case T_ARG: o = c->arg[t->idx]; break;
    case T_NODE: { aml_node *n = deref_alias(t->node); if (!n) return 0; return n->type == AML_SCOPE ? (n == A.root || !memcmp(n->name, "_SB_", 4) ? AML_DEVICE : 0) : n->type; }
    case T_DEBUG: return AML_DEBUG;
    case T_REF: o = t->ref; break;
    default: return 0;
    }
    if (!o) return 0;
    if (o->type == AML_REF) {
        if (o->ref.kind == REF_NODE || o->ref.kind == REF_NAME) {
            aml_node *n = deref_alias(o->ref.kind == REF_NODE ? o->ref.node : refname_node(o));
            return n ? (n->type == AML_SCOPE ? 0 : n->type) : 0;
        }
        aml_obj *v = deref(c, o);
        int ty = v ? v->type : 0;
        if (v && v->type == AML_REF && v->ref.kind == REF_NODE) { aml_node *n = deref_alias(v->ref.node); ty = n ? n->type : 0; }
        aml_unref(v);
        return ty;
    }
    return o->type;
}

/* store the result of an operator into its Target operand (parsed at *pp) */
static aml_obj *result_to_target(aml_ctx *c, const u8 **pp, const u8 *end, aml_obj *res)
{
    target_t t;
    if (!res) return NULL;
    if (parse_target(c, pp, end, &t, 0) < 0) { aml_unref(res); return NULL; }
    store(c, &t, res, 0);
    target_done(&t);
    if (A.err) { aml_unref(res); return NULL; }
    return res;
}

/* ---- method calls -------------------------------------------------------------------------- */
aml_obj *call_method(aml_ctx *caller, aml_node *n, aml_obj **args, int nargs)
{
    aml_obj *m = n->obj;
    int depth = caller ? caller->depth + 1 : 0;
    if (depth > 48) { aml_fail("method calls nested too deeply (%s)", aml_name(n)); return NULL; }
    if (m->m.native) return m->m.native(caller, args, nargs);
    if (aml_debug >= 2) { char b[80]; aml_path(n, b, sizeof b); aml_os_log("[acpi] call %s\n", b); }
    aml_ctx c;
    memset(&c, 0, sizeof c);
    c.depth = depth;
    c.scope = n;                                             /* names inside resolve from the method's own scope */
    c.nargs = nargs;
    for (int i = 0; i < nargs && i < 7; i++) { c.arg[i] = args[i]; obj_ref(args[i]); }
    exec_list(&c, m->m.start, m->m.end);
    aml_obj *r = c.ret;
    for (int i = 0; i < 7; i++) aml_unref(c.arg[i]);
    for (int i = 0; i < 8; i++) aml_unref(c.loc[i]);
    for (int i = c.ntemps - 1; i >= 0; i--) ns_delete(c.temps[i]);
    kfree(c.temps);
    if (A.err) { aml_unref(r); return NULL; }
    if (!r) r = aml_new_int(0);                              /* no Return: Zero */
    return r;
}

/* ---- named objects --------------------------------------------------------------------- */
static aml_node *create_named(aml_ctx *c, const aml_name_t *nm, int type, aml_obj *obj)
{
    const char *seg;
    aml_node *parent = resolve_parent(c->scope, nm, &seg);
    if (!parent) {
        char b[64]; name_text(nm, b, sizeof b);
        aml_unref(obj);
        aml_fail("parent of %s not found", b);
        return NULL;
    }
    aml_node *old = ns_lookup_seg(parent, seg);
    if (old) {
        char b[64]; name_text(nm, b, sizeof b);
        if (c->load) {
            /* a second definition in another table: ACPICA reports it and keeps the first */
            if (aml_debug) aml_os_log("[acpi] %s already exists (type %d), second definition ignored\n", b, old->type);
            aml_unref(obj);
            return old;
        }
        aml_unref(obj);
        aml_fail("%s already exists", b);
        return NULL;
    }
    return ns_create(c, parent, seg, type, obj);
}

/* Scope-like blocks: Scope, Device, Processor, PowerResource, ThermalZone */
static void run_block(aml_ctx *c, aml_node *n, const u8 *p, const u8 *end)
{
    aml_node *saved = c->scope;
    c->scope = n;
    exec_list(c, p, end);
    c->scope = saved;
}

static void parse_field_list(aml_ctx *c, const u8 *p, const u8 *end, int kind, u8 flags,
                             aml_node *region, aml_node *index, aml_node *data, aml_node *bank, u64 bankval)
{
    u32 bit = 0;
    u8 attrib = 0, alen = 0;
    aml_obj *conn = NULL;
    while (p < end && !A.err) {
        u8 b = *p;
        if (b == 0x00) { p++; bit += pkglen_raw(&p, end); }
        else if (b == 0x01) {
            if (p + 3 > end) { aml_fail("AccessField past the end"); break; }
            flags = (u8)((flags & 0xF0) | (p[1] & 0x0F)); attrib = p[2]; alen = 0;
            p += 3;
        } else if (b == 0x03) {
            if (p + 4 > end) { aml_fail("ExtendedAccessField past the end"); break; }
            flags = (u8)((flags & 0xF0) | (p[1] & 0x0F)); attrib = p[2]; alen = p[3];
            p += 4;
        } else if (b == 0x02) {                              /* Connection(): resource buffer or name */
            p++;
            aml_unref(conn); conn = NULL;
            if (p < end && *p == 0x11) conn = operand(c, &p, end);
            else {
                aml_name_t nm;
                if (parse_name(&p, end, &nm) < 0) break;
                aml_node *cn = resolve(c->scope, &nm, 1);
                if (cn) conn = node_value(c, cn);
            }
            A.err = A.err && !c->load ? A.err : (c->load ? 0 : A.err);
        } else {
            if (p + 4 > end) { aml_fail("field name past the end"); break; }
            char seg[4]; memcpy(seg, p, 4); p += 4;
            u32 len = pkglen_raw(&p, end);
            aml_obj *f = obj_new(AML_FIELD);
            if (!f) break;
            f->fld.kind = (u8)kind; f->fld.flags = flags; f->fld.attrib = attrib; f->fld.attrib_len = alen;
            f->fld.region = region; f->fld.index = index; f->fld.data = data; f->fld.bank = bank; f->fld.bankval = bankval;
            f->fld.bitoff = bit; f->fld.bitlen = len;
            if (conn) { obj_ref(conn); f->fld.conn = conn; }
            if (!ns_lookup_seg(c->scope, seg)) ns_create(c, c->scope, seg, AML_FIELD, f);
            else aml_unref(f);
            bit += len;
        }
    }
    aml_unref(conn);
}

static aml_node *name_operand_node(aml_ctx *c, const u8 **pp, const u8 *end, const char *what)
{
    aml_name_t nm;
    if (parse_name(pp, end, &nm) < 0) return NULL;
    aml_node *n = deref_alias(resolve(c->scope, &nm, 1));
    if (!n) { char b[64]; name_text(&nm, b, sizeof b); aml_fail("%s %s not found", what, b); }
    return n;
}

/* Package / VarPackage elements: data objects, names (kept as references), or TermArgs */
static aml_obj *package_elements(aml_ctx *c, const u8 *p, const u8 *end, u32 count)
{
    aml_obj *pkg = aml_new_pkg(count);
    if (!pkg) return NULL;
    u32 i = 0;
    while (p < end && !A.err) {
        aml_obj *e;
        if (is_lead(*p)) {
            const u8 *s = p;
            aml_name_t nm;
            if (parse_name(&p, end, &nm) < 0) break;
            e = new_ref(REF_NAME);
            if (!e) break;
            char b[260]; name_text(&nm, b, sizeof b);
            e->ref.path = kmalloc(strlen(b) + 1);
            if (e->ref.path) strcpy(e->ref.path, b);
            e->ref.scope = c->scope;
            e->ref.node = resolve(c->scope, &nm, 1);
            (void)s;
        } else e = operand(c, &p, end);
        if (!e) break;
        if (i < count) aml_pkg_set(pkg, i, e); else aml_unref(e);
        i++;
    }
    if (A.err) { aml_unref(pkg); return NULL; }
    return pkg;
}

static int create_buffer_field(aml_ctx *c, aml_obj *src, u64 bitoff, u64 bitlen, const aml_name_t *nm)
{
    if (!src || src->type != AML_BUF) {
        if (src && (src->type == AML_STR || src->type == AML_INT)) {
            /* allowed on a buffer only; ACPICA converts nothing here */
        }
        aml_fail("CreateField on a %d", src ? src->type : -1);
        return -1;
    }
    if (bitoff + bitlen > (u64)src->buf.len * 8 || bitlen == 0) { aml_fail("buffer field (%llu+%llu bits) outside the buffer (%u bytes)", bitoff, bitlen, src->buf.len); return -1; }
    aml_obj *f = obj_new(AML_BUFFIELD);
    if (!f) return -1;
    obj_ref(src);
    f->bf.buf = src; f->bf.bitoff = (u32)bitoff; f->bf.bitlen = (u32)bitlen;
    return create_named(c, nm, AML_BUFFIELD, f) ? 0 : -1;
}

/* Load a table from memory (DSDT/SSDT body after the header) into scope. */
int load_aml(const u8 *aml, u32 len, aml_node *scope)
{
    aml_ctx c;
    memset(&c, 0, sizeof c);
    c.load = 1;
    c.scope = scope ? scope : A.root;
    c.tbl = aml; c.tbl_end = aml + len;
    exec_list(&c, aml, aml + len);
    for (int i = 0; i < 8; i++) aml_unref(c.loc[i]);
    aml_unref(c.ret);
    int e = A.err;
    A.err = 0;
    return e ? -1 : 0;
}

static aml_obj *do_load(aml_ctx *c, const u8 *tbl, aml_node *scope, const char *what)
{
    (void)c;
    if (!tbl || (memcmp(tbl, "SSDT", 4) && memcmp(tbl, "OEM", 3) && memcmp(tbl, "DSDT", 4))) return aml_new_int(0);
    u32 len = rd32(tbl + 4);
    if (len < 36) return aml_new_int(0);
    aml_os_log("[acpi] Load: %s %.4s %.8s (%u bytes)\n", what, tbl, tbl + 16, len);
    /* a nested load: keep the method's error state apart */
    int saved = A.err;
    A.err = 0;
    aml_ctx lc;
    memset(&lc, 0, sizeof lc);
    lc.load = 1; lc.scope = scope ? scope : A.root;
    exec_list(&lc, tbl + 36, tbl + len);
    for (int i = 0; i < 8; i++) aml_unref(lc.loc[i]);
    aml_unref(lc.ret);
    A.err = saved;
    A.st.tables++;
    aml_obj *h = obj_new(AML_DDB);
    if (h) h->ival = (u64)(uintptr_t)tbl;
    return h;
}

/* ---- logic helpers ------------------------------------------------------------------------- */
static int compare(aml_obj *a, aml_obj *b, int *res)       /* -1/0/1 */
{
    if (a->type == AML_INT) {
        u64 y;
        if (to_int(b, &y)) return -1;
        *res = a->ival < y ? -1 : a->ival > y;
        return 0;
    }
    if (a->type == AML_STR || a->type == AML_BUF) {
        aml_obj *bb = a->type == AML_STR ? to_str(b, 0) : to_buf(b);
        if (!bb) return -1;
        const u8 *x = a->type == AML_STR ? (const u8 *)a->str.ptr : a->buf.ptr, *y = bb->type == AML_STR ? (const u8 *)bb->str.ptr : bb->buf.ptr;
        u32 lx = a->type == AML_STR ? a->str.len : a->buf.len, ly = bb->type == AML_STR ? bb->str.len : bb->buf.len;
        u32 n = lx < ly ? lx : ly;
        int r = 0;
        for (u32 i = 0; i < n && !r; i++) r = x[i] < y[i] ? -1 : x[i] > y[i];
        if (!r) r = lx < ly ? -1 : lx > ly;
        *res = r;
        aml_unref(bb);
        return 0;
    }
    aml_fail("compare of a %d", a->type);
    return -1;
}

static aml_obj *bool_obj(int b) { return aml_new_int(b ? A.ones : 0); }

aml_obj *aml_concat(aml_obj *a, aml_obj *b);
aml_obj *aml_concat_res(aml_obj *a, aml_obj *b);
aml_obj *aml_mid(aml_obj *src, u64 idx, u64 len);
aml_obj *aml_to_integer(aml_obj *o);
aml_obj *aml_to_string(aml_obj *o, u64 maxlen);
int aml_match_one(int op, aml_obj *e, aml_obj *v);

/* ---- eval: one term ---------------------------------------------------------------------- */
#define NEED(n) do { if (p + (n) > end) { aml_fail("opcode 0x%x past the end", op); return NULL; } } while (0)

static aml_obj *eval_binop(aml_ctx *c, u8 op, const u8 **pp, const u8 *end)
{
    u64 a, b, r = 0;
    if (operand_int(c, pp, end, &a) || operand_int(c, pp, end, &b)) return NULL;
    switch (op) {
    case 0x72: r = a + b; break;
    case 0x74: r = a - b; break;
    case 0x77: r = a * b; break;
    case 0x79: r = b >= (u64)(A.int64 ? 64 : 32) ? 0 : a << b; break;
    case 0x7A: r = b >= (u64)(A.int64 ? 64 : 32) ? 0 : (a & A.ones) >> b; break;
    case 0x7B: r = a & b; break;
    case 0x7C: r = ~(a & b); break;
    case 0x7D: r = a | b; break;
    case 0x7E: r = ~(a | b); break;
    case 0x7F: r = a ^ b; break;
    case 0x85: if (!b) { aml_fail("Mod by zero"); return NULL; } r = a % b; break;
    }
    return result_to_target(c, pp, end, aml_new_int(r & A.ones));
}

static aml_obj *eval(aml_ctx *c, const u8 **pp, const u8 *end)
{
    const u8 *p = *pp;
    if (p >= end) { aml_fail("term past the end"); return NULL; }
    u8 op = *p;
    A.cur_op = p;
    A.st.ops++;
    aml_obj *r = NULL;

    /* names: a value, or a method call */
    if (is_lead(op)) {
        aml_name_t nm;
        if (parse_name(&p, end, &nm) < 0) return NULL;
        aml_node *n = deref_alias(resolve(c->scope, &nm, 1));
        if (!n) {
            char b[64]; name_text(&nm, b, sizeof b);
            *pp = p;
            aml_fail("%s not found", b);
            return NULL;
        }
        *pp = p;
        if (n->type == AML_METHOD && n->obj) {
            int na = n->obj->m.flags & 7;
            aml_obj *args[7] = { 0 };
            for (int i = 0; i < na && !A.err; i++) args[i] = operand(c, pp, end);
            if (!A.err) r = call_method(c, n, args, na);
            for (int i = 0; i < na; i++) aml_unref(args[i]);
            return r;
        }
        return node_value(c, n);
    }
    if (op >= 0x60 && op <= 0x67) {
        *pp = p + 1;
        aml_obj *l = c->loc[op - 0x60];
        if (!l) { aml_fail("Local%d used before it was set", op - 0x60); return NULL; }
        obj_ref(l);
        return l;
    }
    if (op >= 0x68 && op <= 0x6E) {
        *pp = p + 1;
        aml_obj *a = c->arg[op - 0x68];
        if (!a) { aml_fail("Arg%d not passed", op - 0x68); return NULL; }
        if (a->type == AML_REF && a->ref.kind != REF_INDEX) return deref(c, a);    /* references passed in are read through */
        obj_ref(a);
        return a;
    }

    p++;
    switch (op) {
    /* ---- data ---- */
    case 0x00: r = aml_new_int(0); break;
    case 0x01: r = aml_new_int(1); break;
    case 0xFF: r = aml_new_int(A.ones); break;
    case 0x0A: NEED(1); r = aml_new_int(p[0]); p += 1; break;
    case 0x0B: NEED(2); r = aml_new_int(rd16(p)); p += 2; break;
    case 0x0C: NEED(4); r = aml_new_int(rd32(p)); p += 4; break;
    case 0x0E: NEED(8); r = aml_new_int(rd64(p) & A.ones); p += 8; break;
    case 0x0D: {
        const u8 *s = p;
        while (p < end && *p) p++;
        if (p >= end) { aml_fail("string past the end"); return NULL; }
        r = new_str_n((const char *)s, (u32)(p - s));
        p++;
        break;
    }
    case 0x11: {                                             /* Buffer */
        const u8 *e = pkg_end(&p, end);
        u64 size;
        if (A.err || operand_int(c, &p, e, &size)) return NULL;
        u32 init = (u32)(e - p);
        if (size > 0x100000) { aml_fail("buffer of %llu bytes", size); return NULL; }
        u32 n = (u32)size > init ? (u32)size : init;
        if (size < init) n = init;                           /* ACPICA: initializer longer than size wins */
        r = aml_new_buf(NULL, n);
        if (r) memcpy(r->buf.ptr, p, init);
        p = e;
        break;
    }
    case 0x12: {                                             /* Package */
        const u8 *e = pkg_end(&p, end);
        if (A.err || p >= e) { if (!A.err) aml_fail("package without a count"); return NULL; }
        u32 count = *p++;
        r = package_elements(c, p, e, count);
        p = e;
        break;
    }
    case 0x13: {                                             /* VarPackage */
        const u8 *e = pkg_end(&p, end);
        u64 count;
        if (A.err || operand_int(c, &p, e, &count)) return NULL;
        if (count > 0x10000) { aml_fail("VarPackage of %llu", count); return NULL; }
        r = package_elements(c, p, e, (u32)count);
        p = e;
        break;
    }

    /* ---- namespace ---- */
    case 0x06: {                                             /* Alias */
        aml_name_t src, al;
        if (parse_name(&p, end, &src) < 0 || parse_name(&p, end, &al) < 0) return NULL;
        aml_node *t = resolve(c->scope, &src, 1);
        if (!t) { char b[64]; name_text(&src, b, sizeof b); aml_fail("Alias target %s not found", b); break; }
        aml_obj *o = obj_new(AML_ALIAS);
        if (o) { o->alias.target = t; create_named(c, &al, AML_ALIAS, o); }
        break;
    }
    case 0x08: {                                             /* Name */
        aml_name_t nm;
        if (parse_name(&p, end, &nm) < 0) return NULL;
        aml_obj *v = operand(c, &p, end);
        if (!v) break;
        if (v->type == AML_BUF && 0) v->flags |= OBJF_STATIC;
        aml_obj *own = (v->refs > 1) ? obj_copy(v) : (obj_ref(v), v);
        aml_unref(v);
        if (own) create_named(c, &nm, own->type, own);
        break;
    }
    case 0x10: {                                             /* Scope */
        const u8 *e = pkg_end(&p, end);
        aml_name_t nm;
        if (A.err || parse_name(&p, e, &nm) < 0) return NULL;
        aml_node *n = deref_alias(resolve(c->scope, &nm, 0));
        if (!n) {
            char b[64]; name_text(&nm, b, sizeof b);
            aml_fail("Scope(%s): not found", b);
            *pp = e;
            return NULL;
        }
        run_block(c, n, p, e);
        p = e;
        break;
    }
    case 0x14: {                                             /* Method */
        const u8 *e = pkg_end(&p, end);
        aml_name_t nm;
        if (A.err || parse_name(&p, e, &nm) < 0 || p >= e) { if (!A.err) aml_fail("Method too short"); return NULL; }
        aml_obj *m = obj_new(AML_METHOD);
        if (!m) return NULL;
        m->m.flags = *p++;
        m->m.start = p; m->m.end = e;
        create_named(c, &nm, AML_METHOD, m);
        p = e;
        break;
    }
    case 0x15: {                                             /* External: only a declaration */
        aml_name_t nm;
        if (parse_name(&p, end, &nm) < 0) return NULL;
        NEED(2);
        p += 2;
        break;
    }

    /* ---- statements ---- */
    case 0xA0: {                                             /* If ... Else */
        const u8 *e = pkg_end(&p, end);
        u64 pred;
        if (A.err || operand_int(c, &p, e, &pred)) return NULL;
        int taken = (pred & A.ones) != 0;
        if (taken) exec_list(c, p, e);
        p = e;
        if (p < end && *p == 0xA1) {                         /* the Else that belongs to it */
            p++;
            const u8 *ee = pkg_end(&p, end);
            if (A.err) return NULL;
            if (!taken && !c->flow) exec_list(c, p, ee);
            p = ee;
        }
        break;
    }
    case 0xA1: {                                             /* a lone Else (after a skipped If): skip */
        const u8 *e = pkg_end(&p, end);
        p = e;
        break;
    }
    case 0xA2: {                                             /* While */
        const u8 *e = pkg_end(&p, end);
        if (A.err) return NULL;
        const u8 *body = p;
        u64 start = aml_os_ms(), iters = 0;
        for (;;) {
            const u8 *q = body;
            u64 pred;
            if (operand_int(c, &q, e, &pred)) break;
            if (!(pred & A.ones)) break;
            exec_list(c, q, e);
            if (A.err) break;
            if (c->flow == FLOW_BREAK) { c->flow = FLOW_NONE; break; }
            if (c->flow == FLOW_CONTINUE) c->flow = FLOW_NONE;
            if (c->flow == FLOW_RETURN) break;
            if ((++iters & 0x3FF) == 0 || iters < 16) {
                if (aml_os_ms() - start > 10000 || iters > 50000000) {
                    A.st.loop_timeouts++;
                    aml_fail("While loop still running after 10 s: aborted");
                    break;
                }
            }
        }
        p = e;
        break;
    }
    case 0xA3: case 0xCC: break;                             /* Noop, BreakPoint */
    case 0xA4: {                                             /* Return */
        aml_obj *v = NULL;
        if (p < end && c->load && 0) { }
        v = operand(c, &p, end);
        if (!v) return NULL;
        aml_unref(c->ret);
        c->ret = v;
        c->flow = FLOW_RETURN;
        break;
    }
    case 0xA5: c->flow = FLOW_BREAK; break;
    case 0x9F: c->flow = FLOW_CONTINUE; break;
    case 0x86: {                                             /* Notify */
        target_t t;
        u64 v;
        if (parse_target(c, &p, end, &t, 0) < 0) return NULL;
        if (operand_int(c, &p, end, &v)) { target_done(&t); return NULL; }
        aml_node *n = t.kind == T_NODE ? t.node : (t.kind == T_REF && t.ref->ref.kind == REF_NODE) ? t.ref->ref.node :
                      (t.kind == T_ARG && c->arg[t.idx] && c->arg[t.idx]->type == AML_REF && c->arg[t.idx]->ref.kind == REF_NODE) ? c->arg[t.idx]->ref.node :
                      (t.kind == T_LOCAL && c->loc[t.idx] && c->loc[t.idx]->type == AML_REF && c->loc[t.idx]->ref.kind == REF_NODE) ? c->loc[t.idx]->ref.node : NULL;
        target_done(&t);
        if (!n) { aml_fail("Notify of something that is not a named object"); return NULL; }
        if (A.notify) A.notify(n, (u32)v, A.notify_ctx);
        break;
    }

    /* ---- operators ---- */
    case 0x70: case 0x9D: {                                  /* Store, CopyObject */
        aml_obj *v = operand(c, &p, end);
        if (!v) return NULL;
        target_t t;
        if (parse_target(c, &p, end, &t, 0) < 0) { aml_unref(v); return NULL; }
        store(c, &t, v, op == 0x9D);
        target_done(&t);
        r = v;
        break;
    }
    case 0x72: case 0x74: case 0x77: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: case 0x85:
        *pp = p;
        return eval_binop(c, op, pp, end);
    case 0x75: case 0x76: {                                  /* Increment, Decrement */
        target_t t;
        if (parse_target(c, &p, end, &t, 0) < 0) return NULL;
        aml_obj *v = target_value(c, &t);
        u64 x;
        if (v && !to_int(v, &x)) {
            r = aml_new_int((op == 0x75 ? x + 1 : x - 1) & A.ones);
            store(c, &t, r, 0);
        } else if (v) aml_fail("Increment of a %d", v->type);
        aml_unref(v);
        target_done(&t);
        break;
    }
    case 0x78: {                                             /* Divide */
        u64 a, b;
        if (operand_int(c, &p, end, &a) || operand_int(c, &p, end, &b)) return NULL;
        if (!b) { aml_fail("Divide by zero"); return NULL; }
        aml_obj *rem = result_to_target(c, &p, end, aml_new_int(a % b));
        aml_unref(rem);
        if (A.err) return NULL;
        r = result_to_target(c, &p, end, aml_new_int(a / b));
        break;
    }
    case 0x80: { u64 a; if (operand_int(c, &p, end, &a)) return NULL; r = result_to_target(c, &p, end, aml_new_int(~a & A.ones)); break; }
    case 0x81: case 0x82: {                                  /* FindSetLeftBit, FindSetRightBit */
        u64 a; if (operand_int(c, &p, end, &a)) return NULL;
        a &= A.ones;
        u64 n = 0;
        if (a) {
            if (op == 0x81) { n = 64; while (!(a >> 63)) { a <<= 1; n--; } }
            else { n = 1; while (!(a & 1)) { a >>= 1; n++; } }
        }
        r = result_to_target(c, &p, end, aml_new_int(n));
        break;
    }
    case 0x90: case 0x91: {                                  /* LAnd, LOr (both operands are evaluated) */
        u64 a, b;
        if (operand_int(c, &p, end, &a) || operand_int(c, &p, end, &b)) return NULL;
        r = bool_obj(op == 0x90 ? (a && b) : (a || b));
        break;
    }
    case 0x92: { u64 a; if (operand_int(c, &p, end, &a)) return NULL; r = bool_obj(!a); break; }
    case 0x93: case 0x94: case 0x95: {                       /* LEqual, LGreater, LLess */
        aml_obj *a = operand(c, &p, end);
        if (!a) return NULL;
        aml_obj *b = operand(c, &p, end);
        if (!b) { aml_unref(a); return NULL; }
        int cmp;
        if (!compare(a, b, &cmp)) r = bool_obj(op == 0x93 ? cmp == 0 : op == 0x94 ? cmp > 0 : cmp < 0);
        else if (!A.err) aml_fail("cannot compare a %d with a %d", a->type, b->type);
        aml_unref(a); aml_unref(b);
        break;
    }
    case 0x73: case 0x84: {                                  /* Concat, ConcatRes */
        aml_obj *a = operand(c, &p, end);
        if (!a) return NULL;
        aml_obj *b = operand(c, &p, end);
        if (!b) { aml_unref(a); return NULL; }
        aml_obj *res = op == 0x73 ? aml_concat(a, b) : aml_concat_res(a, b);
        aml_unref(a); aml_unref(b);
        if (!res) return NULL;
        r = result_to_target(c, &p, end, res);
        break;
    }
    case 0x96: case 0x97: case 0x98: case 0x99: {           /* ToBuffer, ToDecimalString, ToHexString, ToInteger */
        aml_obj *a = operand(c, &p, end);
        if (!a) return NULL;
        aml_obj *res = op == 0x96 ? to_buf(a) : op == 0x97 ? to_str(a, 2) : op == 0x98 ? to_str(a, 1) : aml_to_integer(a);
        aml_unref(a);
        if (!res) return NULL;
        r = result_to_target(c, &p, end, res);
        break;
    }
    case 0x9C: {                                             /* ToString */
        aml_obj *a = operand(c, &p, end);
        if (!a) return NULL;
        u64 len;
        if (operand_int(c, &p, end, &len)) { aml_unref(a); return NULL; }
        aml_obj *res = aml_to_string(a, len);
        aml_unref(a);
        if (!res) return NULL;
        r = result_to_target(c, &p, end, res);
        break;
    }
    case 0x9E: {                                             /* Mid */
        aml_obj *a = operand(c, &p, end);
        if (!a) return NULL;
        u64 idx, len;
        if (operand_int(c, &p, end, &idx) || operand_int(c, &p, end, &len)) { aml_unref(a); return NULL; }
        aml_obj *res = aml_mid(a, idx, len);
        aml_unref(a);
        if (!res) return NULL;
        r = result_to_target(c, &p, end, res);
        break;
    }
    case 0x71: {                                             /* RefOf */
        target_t t;
        if (parse_target(c, &p, end, &t, 2) < 0) return NULL;
        if (t.kind == T_NODE) { r = new_ref(REF_NODE); if (r) r->ref.node = t.node; }
        else if (t.kind == T_REF) { r = t.ref; t.ref = NULL; t.kind = T_NONE; }
        else if (t.kind == T_LOCAL || t.kind == T_ARG) {
            aml_obj *o = t.kind == T_LOCAL ? c->loc[t.idx] : c->arg[t.idx];
            if (!o) { aml_fail("RefOf an unset Local/Arg"); return NULL; }
            if (o->type == AML_REF) { obj_ref(o); r = o; }
            else { r = new_ref(REF_OBJ); if (r) { obj_ref(o); r->ref.target = o; } }
        } else aml_fail("RefOf this target");
        target_done(&t);
        break;
    }
    case 0x83: {                                             /* DerefOf */
        aml_obj *a;
        if (p < end && *p >= 0x60 && *p <= 0x6E) {          /* Local/Arg holding a reference: no automatic read-through */
            int i = *p - 0x60;
            a = i < 8 ? c->loc[i] : c->arg[i - 8];
            p++;
            if (!a) { aml_fail("DerefOf an unset Local/Arg"); return NULL; }
            obj_ref(a);
        } else {
            a = eval(c, &p, end);
            if (!a) { if (!A.err) aml_fail("DerefOf of nothing"); return NULL; }
        }
        if (a->type == AML_REF) r = deref(c, a);
        else if (a->type == AML_STR) {                       /* DerefOf("\\NAME") */
            aml_node *n = find_text(c->scope, a->str.ptr, 1);
            if (n) r = node_value(c, n); else aml_fail("DerefOf(\"%s\"): not found", a->str.ptr);
        } else { obj_ref(a); r = a; }                        /* already a value (ArgX read through) */
        aml_unref(a);
        break;
    }
    case 0x87: {                                             /* SizeOf */
        target_t t;
        if (parse_target(c, &p, end, &t, 0) < 0) return NULL;
        aml_obj *v = target_value(c, &t);
        target_done(&t);
        if (!v) return NULL;
        if (v->type == AML_STR) r = aml_new_int(v->str.len);
        else if (v->type == AML_BUF) r = aml_new_int(v->buf.len);
        else if (v->type == AML_PKG) r = aml_new_int(v->pkg.n);
        else aml_fail("SizeOf a %d", v->type);
        aml_unref(v);
        break;
    }
    case 0x88: {                                             /* Index */
        aml_obj *src = operand(c, &p, end);
        if (!src) return NULL;
        u64 i;
        if (operand_int(c, &p, end, &i)) { aml_unref(src); return NULL; }
        if (src->type != AML_PKG && src->type != AML_BUF && src->type != AML_STR) { aml_fail("Index of a %d", src->type); aml_unref(src); return NULL; }
        u32 n = src->type == AML_PKG ? src->pkg.n : src->type == AML_BUF ? src->buf.len : src->str.len;
        if (i >= n) { aml_fail("Index %llu past the end (%u)", i, n); aml_unref(src); return NULL; }
        aml_obj *ref = new_ref(REF_INDEX);
        if (!ref) { aml_unref(src); return NULL; }
        ref->ref.target = src; ref->ref.index = (u32)i;
        r = result_to_target(c, &p, end, ref);
        break;
    }
    case 0x89: {                                             /* Match */
        aml_obj *pkg = operand(c, &p, end);
        if (!pkg) return NULL;
        NEED(1);
        u8 op1 = *p++;
        aml_obj *v1 = operand(c, &p, end);
        if (!v1 || p >= end) { aml_unref(pkg); aml_unref(v1); if (!A.err) aml_fail("Match truncated"); return NULL; }
        u8 op2 = *p++;
        aml_obj *v2 = operand(c, &p, end);
        u64 start = 0;
        if (v2) operand_int(c, &p, end, &start);
        if (!A.err) {
            if (pkg->type != AML_PKG) aml_fail("Match on a %d", pkg->type);
            else {
                u64 found = A.ones;
                for (u32 i = (u32)start; i < pkg->pkg.n; i++) {
                    aml_obj *e = aml_pkg_elem(pkg, i);
                    if (!e || (e->type != AML_INT && e->type != AML_STR && e->type != AML_BUF)) continue;
                    if (aml_match_one(op1, e, v1) && aml_match_one(op2, e, v2)) { found = i; break; }
                }
                r = aml_new_int(found);
            }
        }
        aml_unref(pkg); aml_unref(v1); aml_unref(v2);
        break;
    }
    case 0x8E: {                                             /* ObjectType */
        target_t t;
        if (parse_target(c, &p, end, &t, 2) < 0) return NULL;
        r = aml_new_int((u64)target_type(c, &t));
        target_done(&t);
        break;
    }
    case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8F: {  /* CreateDWord/Word/Byte/Bit/QWordField */
        aml_obj *src = operand(c, &p, end);
        if (!src) return NULL;
        u64 idx;
        aml_name_t nm;
        if (operand_int(c, &p, end, &idx) || parse_name(&p, end, &nm) < 0) { aml_unref(src); return NULL; }
        u64 bits = op == 0x8A ? 32 : op == 0x8B ? 16 : op == 0x8C ? 8 : op == 0x8D ? 1 : 64;
        create_buffer_field(c, src, op == 0x8D ? idx : idx * 8, bits, &nm);
        aml_unref(src);
        break;
    }

    /* ---- 0x5B extended opcodes ---- */
    case 0x5B: {
        NEED(1);
        u8 x = *p++;
        switch (x) {
        case 0x01: {                                         /* Mutex */
            aml_name_t nm;
            if (parse_name(&p, end, &nm) < 0) return NULL;
            NEED(1);
            aml_obj *m = obj_new(AML_MUTEX);
            if (m) { m->mtx.sync = *p & 15; create_named(c, &nm, AML_MUTEX, m); }
            p++;
            break;
        }
        case 0x02: {                                         /* Event */
            aml_name_t nm;
            if (parse_name(&p, end, &nm) < 0) return NULL;
            aml_obj *ev = obj_new(AML_EVENT);
            if (ev) create_named(c, &nm, AML_EVENT, ev);
            break;
        }
        case 0x12: {                                         /* CondRefOf */
            target_t t;
            if (parse_target(c, &p, end, &t, 1) < 0) return NULL;
            int ok = t.kind != T_MISSING && t.kind != T_NONE;
            if ((t.kind == T_LOCAL && !c->loc[t.idx]) || (t.kind == T_ARG && !c->arg[t.idx])) ok = 0;
            aml_obj *ref = NULL;
            if (ok && t.kind == T_NODE) { ref = new_ref(REF_NODE); if (ref) ref->ref.node = t.node; }
            else if (ok && t.kind == T_REF) { ref = t.ref; obj_ref(ref); }
            else if (ok) { aml_obj *o = t.kind == T_LOCAL ? c->loc[t.idx] : c->arg[t.idx]; ref = new_ref(REF_OBJ); if (ref) { obj_ref(o); ref->ref.target = o; } }
            target_done(&t);
            target_t dst;
            if (parse_target(c, &p, end, &dst, 0) < 0) { aml_unref(ref); return NULL; }
            if (ok && ref) store(c, &dst, ref, 0);
            target_done(&dst);
            aml_unref(ref);
            r = bool_obj(ok);
            break;
        }
        case 0x13: {                                         /* CreateField */
            aml_obj *src = operand(c, &p, end);
            if (!src) return NULL;
            u64 bit, n;
            aml_name_t nm;
            if (operand_int(c, &p, end, &bit) || operand_int(c, &p, end, &n) || parse_name(&p, end, &nm) < 0) { aml_unref(src); return NULL; }
            create_buffer_field(c, src, bit, n, &nm);
            aml_unref(src);
            break;
        }
        case 0x1F: {                                         /* LoadTable */
            aml_obj *a[6] = { 0 };
            for (int i = 0; i < 6 && !A.err; i++) a[i] = operand(c, &p, end);
            if (!A.err) {
                aml_obj *sig = to_str(a[0], 0), *oem = to_str(a[1], 0), *oemt = to_str(a[2], 0), *root = to_str(a[3], 0), *pp_ = to_str(a[4], 0);
                const u8 *tbl = (sig && sig->str.len == 4) ? aml_os_find_table(sig->str.ptr, oem ? oem->str.ptr : "", oemt ? oemt->str.ptr : "") : NULL;
                aml_node *rs = root && root->str.len ? find_text(c->scope, root->str.ptr, 0) : A.root;
                if (tbl) {
                    r = do_load(c, tbl, rs, "LoadTable");
                    if (pp_ && pp_->str.len) {
                        aml_node *pn = find_text(rs, pp_->str.ptr, 0);
                        if (pn) store_node(c, pn, a[5], 0);
                    }
                } else r = aml_new_int(0);
                aml_unref(sig); aml_unref(oem); aml_unref(oemt); aml_unref(root); aml_unref(pp_);
            }
            for (int i = 0; i < 6; i++) aml_unref(a[i]);
            break;
        }
        case 0x20: {                                         /* Load(region or buffer, DDBHandle) */
            aml_obj *src = NULL;
            const u8 *tbl = NULL;
            u8 *copy = NULL;
            if (is_lead(*p)) {
                aml_node *n = name_operand_node(c, &p, end, "Load source");
                if (!n) return NULL;
                if (n->type == AML_REGION && n->obj->rgn.space == AML_SPACE_MEM) {
                    u32 len = (u32)aml_os_mem_read(n->obj->rgn.base + 4, 32);
                    if (len >= 36 && len <= n->obj->rgn.len + 0 && len < 0x100000) {
                        copy = kmalloc(len);
                        if (copy) for (u32 i = 0; i < len; i++) copy[i] = (u8)aml_os_mem_read(n->obj->rgn.base + i, 8);
                        tbl = copy;
                    }
                } else src = node_value(c, n);
            } else src = operand(c, &p, end);
            if (src && src->type == AML_BUF && src->buf.len >= 36) {
                copy = kmalloc(src->buf.len);
                if (copy) { memcpy(copy, src->buf.ptr, src->buf.len); tbl = copy; }
            }
            aml_unref(src);
            if (A.err) { kfree(copy); return NULL; }
            aml_obj *h = do_load(c, tbl, A.root, "Load");      /* the copy stays: methods point into it */
            r = result_to_target(c, &p, end, h);
            if (r) { aml_unref(r); r = bool_obj(tbl != NULL); }
            break;
        }
        case 0x21: { u64 us; if (operand_int(c, &p, end, &us)) return NULL; aml_os_stall(us > 100000 ? 100000 : (u32)us); break; }
        case 0x22: { u64 ms; if (operand_int(c, &p, end, &ms)) return NULL; aml_os_sleep(ms > 10000 ? 10000 : (u32)ms); break; }
        case 0x23: {                                         /* Acquire: we are the only AML thread, it always succeeds */
            target_t t;
            if (parse_target(c, &p, end, &t, 0) < 0) return NULL;
            NEED(2);
            p += 2;
            aml_node *n = t.kind == T_NODE ? t.node : NULL;
            if (n && n == A.gl && n->obj->mtx.depth == 0) aml_os_global_lock(1);
            if (n && n->obj && n->type == AML_MUTEX) n->obj->mtx.depth++;
            target_done(&t);
            r = aml_new_int(0);
            break;
        }
        case 0x27: {                                         /* Release */
            target_t t;
            if (parse_target(c, &p, end, &t, 0) < 0) return NULL;
            aml_node *n = t.kind == T_NODE ? t.node : NULL;
            if (n && n->obj && n->type == AML_MUTEX && n->obj->mtx.depth) {
                n->obj->mtx.depth--;
                if (n == A.gl && n->obj->mtx.depth == 0) aml_os_global_lock(0);
            }
            target_done(&t);
            break;
        }
        case 0x24: case 0x26: {                              /* Signal, Reset */
            target_t t;
            if (parse_target(c, &p, end, &t, 0) < 0) return NULL;
            if (t.kind == T_NODE && t.node->type == AML_EVENT) {
                if (x == 0x24) t.node->obj->ev.count++; else t.node->obj->ev.count = 0;
            }
            target_done(&t);
            break;
        }
        case 0x25: {                                         /* Wait(event, ms): Zero when signalled */
            target_t t;
            u64 ms;
            if (parse_target(c, &p, end, &t, 0) < 0) return NULL;
            if (operand_int(c, &p, end, &ms)) { target_done(&t); return NULL; }
            aml_obj *ev = t.kind == T_NODE && t.node->type == AML_EVENT ? t.node->obj : NULL;
            target_done(&t);
            if (ev && ev->ev.count) { ev->ev.count--; r = aml_new_int(0); }
            else { if (ms && ms != 0xFFFF) aml_os_sleep(ms > 1000 ? 1000 : (u32)ms); r = aml_new_int(A.ones); }
            break;
        }
        case 0x28: case 0x29: {                              /* FromBCD, ToBCD */
            u64 v, out = 0, mul = 1;
            if (operand_int(c, &p, end, &v)) return NULL;
            if (x == 0x28) { for (int i = 0; i < 16 && v; i++) { out += (v & 15) * mul; mul *= 10; v >>= 4; } }
            else { for (int i = 0; i < 16 && v; i++) { out |= (v % 10) << (4 * i); v /= 10; } }
            r = result_to_target(c, &p, end, aml_new_int(out & A.ones));
            break;
        }
        case 0x2A: { target_t t; if (parse_target(c, &p, end, &t, 0) < 0) return NULL; target_done(&t); break; }   /* Unload: tables stay */
        case 0x30: r = aml_new_int(0x20261221); break;      /* Revision: the interpreter's */
        case 0x31: {                                         /* Debug as a value: a reference to itself */
            r = new_ref(REF_OBJ);
            if (r) r->ref.target = aml_new_int(0);
            break;
        }
        case 0x32: {                                         /* Fatal */
            NEED(5);
            u8 type = p[0]; u32 code = rd32(p + 1);
            p += 5;
            u64 arg;
            if (operand_int(c, &p, end, &arg)) return NULL;
            aml_os_log("[acpi] AML Fatal(type 0x%x, code 0x%x, arg 0x%llx)\n", type, code, arg);
            break;
        }
        case 0x33: r = aml_new_int(aml_os_timer100ns() & A.ones); break;
        case 0x80: {                                         /* OperationRegion */
            aml_name_t nm;
            if (parse_name(&p, end, &nm) < 0) return NULL;
            NEED(1);
            u8 space = *p++;
            u64 off, len;
            if (operand_int(c, &p, end, &off) || operand_int(c, &p, end, &len)) return NULL;
            aml_obj *o = obj_new(AML_REGION);
            if (!o) return NULL;
            o->rgn.space = space; o->rgn.base = off; o->rgn.len = len;
            aml_node *n = create_named(c, &nm, AML_REGION, o);
            if (n && n->obj == o) o->rgn.node = n;
            break;
        }
        case 0x88: {                                         /* DataRegion(sig, oem, oemtable) */
            aml_name_t nm;
            if (parse_name(&p, end, &nm) < 0) return NULL;
            aml_obj *a[3] = { 0 };
            for (int i = 0; i < 3 && !A.err; i++) a[i] = operand(c, &p, end);
            if (!A.err) {
                aml_obj *sig = to_str(a[0], 0), *oem = to_str(a[1], 0), *oemt = to_str(a[2], 0);
                const u8 *tbl = sig && sig->str.len == 4 ? aml_os_find_table(sig->str.ptr, oem ? oem->str.ptr : "", oemt ? oemt->str.ptr : "") : NULL;
                aml_obj *o = obj_new(AML_REGION);
                if (o) {
                    o->rgn.space = AML_SPACE_MEM;
                    o->rgn.base = tbl ? (u64)(uintptr_t)tbl : 0; o->rgn.len = tbl ? rd32(tbl + 4) : 0;
                    aml_node *n = create_named(c, &nm, AML_REGION, o);
                    if (n && n->obj == o) o->rgn.node = n;
                }
                aml_unref(sig); aml_unref(oem); aml_unref(oemt);
            }
            for (int i = 0; i < 3; i++) aml_unref(a[i]);
            break;
        }
        case 0x81: {                                         /* Field */
            const u8 *e = pkg_end(&p, end);
            if (A.err) return NULL;
            aml_node *rg = name_operand_node(c, &p, e, "Field region");
            if (!rg || p >= e) { *pp = e; return NULL; }
            u8 flags = *p++;
            if (rg->type != AML_REGION) { aml_fail("Field on %s, not a region", aml_name(rg)); *pp = e; return NULL; }
            parse_field_list(c, p, e, 0, flags, rg, NULL, NULL, NULL, 0);
            p = e;
            break;
        }
        case 0x86: {                                         /* IndexField */
            const u8 *e = pkg_end(&p, end);
            if (A.err) return NULL;
            aml_node *ix = name_operand_node(c, &p, e, "IndexField index");
            aml_node *dt = ix ? name_operand_node(c, &p, e, "IndexField data") : NULL;
            if (!ix || !dt || p >= e) { *pp = e; return NULL; }
            u8 flags = *p++;
            parse_field_list(c, p, e, 1, flags, NULL, ix, dt, NULL, 0);
            p = e;
            break;
        }
        case 0x87: {                                         /* BankField */
            const u8 *e = pkg_end(&p, end);
            if (A.err) return NULL;
            aml_node *rg = name_operand_node(c, &p, e, "BankField region");
            aml_node *bk = rg ? name_operand_node(c, &p, e, "BankField bank") : NULL;
            u64 bv;
            if (!rg || !bk || operand_int(c, &p, e, &bv) || p >= e) { *pp = e; return NULL; }
            u8 flags = *p++;
            parse_field_list(c, p, e, 2, flags, rg, NULL, NULL, bk, bv);
            p = e;
            break;
        }
        case 0x82: case 0x83: case 0x84: case 0x85: {        /* Device, Processor, PowerResource, ThermalZone */
            const u8 *e = pkg_end(&p, end);
            aml_name_t nm;
            if (A.err || parse_name(&p, e, &nm) < 0) return NULL;
            int type = x == 0x82 ? AML_DEVICE : x == 0x83 ? AML_PROCESSOR : x == 0x84 ? AML_POWERRES : AML_THERMAL;
            aml_obj *o = obj_new(type);
            if (!o) return NULL;
            if (x == 0x83) { if (p + 6 > e) { aml_unref(o); aml_fail("Processor too short"); return NULL; } o->cpu.id = p[0]; o->cpu.pblk = rd32(p + 1); o->cpu.pblklen = p[5]; p += 6; }
            if (x == 0x84) { if (p + 3 > e) { aml_unref(o); aml_fail("PowerResource too short"); return NULL; } o->pr.level = p[0]; o->pr.order = rd16(p + 1); p += 3; }
            aml_node *n = create_named(c, &nm, type, o);
            if (n) run_block(c, n, p, e);
            p = e;
            break;
        }
        default:
            A.st.unknown_ops++;
            aml_fail("unknown opcode 0x5B 0x%x", x);
            return NULL;
        }
        break;
    }
    default:
        A.st.unknown_ops++;
        aml_fail("unknown opcode 0x%x", op);
        return NULL;
    }
    *pp = p;
    if (A.err) { aml_unref(r); return NULL; }
    return r;
}

/* Run a TermList. In a table load an error abandons only this list (the
 * rest of the enclosing block); in a method it unwinds everything. */
void exec_list(aml_ctx *c, const u8 *p, const u8 *end)
{
    while (p < end && !c->flow) {
        const u8 *at = p;
        aml_obj *r = eval(c, &p, end);
        aml_unref(r);
        if (A.err) {
            if (c->load) {
                char b[80];
                aml_path(c->scope, b, sizeof b);
                aml_os_log("[acpi] load error in %s at +0x%x (opcode 0x%x): %s\n", b,
                           c->tbl ? (u32)(at - c->tbl) + 36 : 0, *at, A.errmsg);
                A.st.load_errors++;
                A.err = 0;
            }
            return;
        }
        if (p <= at) { aml_fail("no progress at opcode 0x%x", *at); return; }
    }
}

/* ---- predefined objects ----------------------------------------------------------------- */
static const char *const osi_yes[] = {
    "Windows 2000", "Windows 2001", "Windows 2001 SP1", "Windows 2001.1", "Windows 2001 SP2", "Windows 2001.1 SP1",
    "Windows 2006", "Windows 2006.1", "Windows 2006 SP1", "Windows 2006 SP2", "Windows 2009", "Windows 2012",
    "Windows 2013", "Windows 2015", "Windows 2016", "Windows 2017", "Windows 2017.2", "Windows 2018", "Windows 2018.2",
    "Windows 2019", "Windows 2020", "Windows 2021", "Windows 2022",
    "Module Device", "Processor Device", "3.0 Thermal Model", "3.0 _SCP Extensions", "Processor Aggregator Device",
    "Extended Address Space Descriptor", NULL
};

aml_obj *native_osi(aml_ctx *c, aml_obj **args, int nargs)
{
    (void)c;
    if (nargs < 1 || !args[0] || args[0]->type != AML_STR) return aml_new_int(0);
    int yes = 0;
    for (int i = 0; osi_yes[i]; i++) if (!strcmp(osi_yes[i], args[0]->str.ptr)) yes = 1;
    if (aml_debug >= 2) aml_os_log("[acpi] _OSI(\"%s\") = %s\n", args[0]->str.ptr, yes ? "yes" : "no");
    return aml_new_int(yes ? A.ones : 0);
}

int aml_init(void)
{
    memset(&A, 0, sizeof A);
    A.int64 = 1; A.ones = ~0ull;
    A.root = kzalloc(sizeof(aml_node));
    if (!A.root) return -1;
    memcpy(A.root->name, "\\___", 4);
    A.root->type = AML_SCOPE;
    A.st.nodes = 1;
    static const char *const scopes[] = { "_GPE", "_PR_", "_SB_", "_SI_", "_TZ_" };
    for (int i = 0; i < 5; i++) ns_create(NULL, A.root, scopes[i], i == 2 ? AML_DEVICE : AML_SCOPE, i == 2 ? obj_new(AML_DEVICE) : NULL);
    aml_node *sb = ns_lookup_seg(A.root, "_SB_");
    if (sb) A.st.devices--;                                  /* not a real device */
    aml_obj *m = obj_new(AML_METHOD);
    if (m) { m->m.flags = 1; m->m.native = native_osi; ns_create(NULL, A.root, "_OSI", AML_METHOD, m); }
    ns_create(NULL, A.root, "_OS_", AML_STR, aml_new_str("Microsoft Windows NT"));
    ns_create(NULL, A.root, "_REV", AML_INT, aml_new_int(2));
    aml_obj *gl = obj_new(AML_MUTEX);
    A.gl = ns_create(NULL, A.root, "_GL_", AML_MUTEX, gl);
    return 0;
}

/* ---- public evaluation ----------------------------------------------------------------- */
typedef struct { const void *tbl; const char *what; int ret; } load_req;
static u64 load_body(void *arg)
{
    load_req *rq = arg;
    const u8 *t = rq->tbl;
    u32 len = rd32(t + 4);
    if (!memcmp(t, "DSDT", 4)) {
        A.int64 = t[8] >= 2;
        A.ones = A.int64 ? ~0ull : 0xFFFFFFFFull;
    }
    u32 before = A.st.load_errors;
    aml_ctx c;
    memset(&c, 0, sizeof c);
    c.load = 1; c.scope = A.root;
    c.tbl = t + 36; c.tbl_end = t + len;
    exec_list(&c, t + 36, t + len);
    for (int i = 0; i < 8; i++) aml_unref(c.loc[i]);
    aml_unref(c.ret);
    A.err = 0;
    A.st.tables++;
    rq->ret = (int)(A.st.load_errors - before);
    (void)rq->what;
    return 0;
}

int aml_load_table(const void *table, const char *what)
{
    if (!A.root || !table) return -1;
    load_req rq = { table, what, 0 };
    aml_os_lock();
    aml_os_call(load_body, &rq);
    aml_os_unlock();
    return rq.ret;
}

typedef struct { aml_node *scope; const char *path; aml_obj **args; int nargs; aml_obj **result; int ret; } eval_req;
static u64 eval_body(void *arg)
{
    eval_req *rq = arg;
    A.err = 0; A.errmsg[0] = 0;
    aml_node *n = deref_alias(find_text(rq->scope ? rq->scope : A.root, rq->path, 0));
    if (rq->result) *rq->result = NULL;
    if (!n) { rq->ret = -1; return 0; }
    aml_obj *r;
    if (n->type == AML_METHOD && n->obj) {
        aml_ctx c;
        memset(&c, 0, sizeof c);
        c.depth = 0;
        r = call_method(NULL, n, rq->args, rq->nargs);
    } else r = node_value(NULL, n);
    if (A.err || !r) {
        if (aml_debug) { char b[100]; aml_path(n, b, sizeof b); aml_os_log("[acpi] %s failed: %s\n", b, A.errmsg); }
        A.st.eval_errors++;
        A.err = 0;
        aml_unref(r);
        rq->ret = -1;
        return 0;
    }
    if (r->type == AML_REF && r->ref.kind == REF_NAME) { aml_obj *v = deref(NULL, r); aml_unref(r); r = v; }
    if (rq->result) *rq->result = r; else aml_unref(r);
    rq->ret = 0;
    return 0;
}

int aml_eval(aml_node *scope, const char *path, aml_obj **args, int nargs, aml_obj **result)
{
    if (!A.root) return -1;
    eval_req rq = { scope, path, args, nargs, result, -1 };
    aml_os_lock();
    aml_os_call(eval_body, &rq);
    aml_os_unlock();
    return rq.ret;
}

int aml_eval_int(aml_node *scope, const char *path, u64 *out)
{
    aml_obj *r = NULL;
    if (aml_eval(scope, path, NULL, 0, &r) < 0) return -1;
    u64 v = 0;
    int bad = !r || to_int(r, &v);
    aml_unref(r);
    if (bad) return -1;
    *out = v;
    return 0;
}

void aml_set_notify_callback(void (*fn)(aml_node *n, u32 value, void *ctx), void *ctx) { A.notify = fn; A.notify_ctx = ctx; }

void aml_get_stats(aml_stats_t *s) { *s = A.st; }

/* ---- device helpers --------------------------------------------------------------------- */
static void eisa_text(u32 id, char *out)
{
    /* EISA id: compressed vendor (3 letters, 5 bits each) + product (4 hex digits), byte-swapped */
    u32 v = ((id & 0xFF) << 24) | ((id & 0xFF00) << 8) | ((id >> 8) & 0xFF00) | (id >> 24);
    out[0] = (char)('@' + ((v >> 26) & 31));
    out[1] = (char)('@' + ((v >> 21) & 31));
    out[2] = (char)('@' + ((v >> 16) & 31));
    static const char hx[] = "0123456789ABCDEF";
    for (int i = 0; i < 4; i++) out[3 + i] = hx[(v >> (12 - 4 * i)) & 15];
    out[7] = 0;
}

static int id_text(aml_obj *o, char *buf, int size)
{
    if (!o) return -1;
    if (o->type == AML_INT) { if (size < 8) return -1; eisa_text((u32)o->ival, buf); return 0; }
    if (o->type == AML_STR) { fmt_snprintf(buf, (size_t)size, "%s", o->str.ptr); return 0; }
    return -1;
}

int aml_hid(aml_node *dev, char *buf, int size)
{
    aml_obj *r = NULL;
    if (aml_eval(dev, "_HID", NULL, 0, &r) < 0) return -1;
    int e = id_text(r, buf, size);
    aml_unref(r);
    return e;
}

int aml_match_id(aml_node *dev, const char *id)
{
    char b[64];
    if (!aml_find(dev, "_HID") && !aml_find(dev, "_CID")) return 0;
    if (aml_find(dev, "_HID") && aml_hid(dev, b, sizeof b) == 0 && !strcmp(b, id)) return 1;
    if (!aml_find(dev, "_CID")) return 0;
    aml_obj *r = NULL;
    if (aml_eval(dev, "_CID", NULL, 0, &r) < 0) return 0;
    int yes = 0;
    if (r->type == AML_PKG) {
        for (u32 i = 0; i < r->pkg.n && !yes; i++) if (id_text(aml_pkg_elem(r, i), b, sizeof b) == 0 && !strcmp(b, id)) yes = 1;
    } else if (id_text(r, b, sizeof b) == 0 && !strcmp(b, id)) yes = 1;
    aml_unref(r);
    return yes;
}

u32 aml_sta(aml_node *dev)
{
    if (!aml_find(dev, "_STA")) return 0x0F;
    u64 v;
    if (aml_eval_int(dev, "_STA", &v) < 0) return 0;
    return (u32)v;
}

void aml_uuid(const char *s, u8 out[16])
{
    /* text order -> ToUUID byte order: the first three groups are little-endian */
    static const int order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    u8 raw[16];
    int k = 0;
    for (const char *p = s; *p && k < 32; p++) {
        int d = (*p >= '0' && *p <= '9') ? *p - '0' : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10 : (*p >= 'A' && *p <= 'F') ? *p - 'A' + 10 : -1;
        if (d < 0) continue;
        if (k & 1) raw[k / 2] = (u8)(raw[k / 2] | d); else raw[k / 2] = (u8)(d << 4);
        k++;
    }
    for (int i = 0; i < 16; i++) out[order[i]] = raw[i];
}

int aml_dsm(aml_node *dev, const u8 uuid[16], u64 rev, u64 func, aml_obj *arg, aml_obj **result)
{
    if (!aml_find(dev, "_DSM")) return -1;
    aml_obj *args[4];
    args[0] = aml_new_buf(uuid, 16);
    args[1] = aml_new_int(rev);
    args[2] = aml_new_int(func);
    args[3] = arg ? arg : aml_new_pkg(0);
    if (arg) obj_ref(arg);
    int r = aml_eval(dev, "_DSM", args, 4, result);
    for (int i = 0; i < 4; i++) aml_unref(args[i]);
    return r;
}

/* ---- _REG and _INI ---------------------------------------------------------------------- */
typedef struct { int space; } reg_ctx;
static int reg_walk(aml_node *n, int depth, void *vctx)
{
    (void)depth;
    reg_ctx *rc = vctx;
    if (n->type != AML_REGION || !n->obj || n->obj->rgn.space != rc->space) return 0;
    aml_node *dev = n->parent;
    if (!dev || rc->space > 7 || (dev->reg_done & (1u << rc->space))) return 0;
    dev->reg_done |= (u8)(1u << rc->space);
    aml_node *reg = ns_lookup_seg(dev, "_REG");
    if (!reg || reg->type != AML_METHOD) return 0;
    aml_obj *args[2] = { aml_new_int((u64)rc->space), aml_new_int(1) };
    A.err = 0;
    aml_obj *r = call_method(NULL, reg, args, 2);
    if (A.err) { char b[80]; aml_path(reg, b, sizeof b); aml_os_log("[acpi] %s(%d) failed: %s\n", b, rc->space, A.errmsg); A.err = 0; }
    aml_unref(r); aml_unref(args[0]); aml_unref(args[1]);
    return 0;
}

static u64 reg_body(void *arg) { aml_walk(A.root, reg_walk, arg); return 0; }

static void run_reg(int space)
{
    reg_ctx rc = { space };
    aml_os_lock();
    aml_os_call(reg_body, &rc);
    aml_os_unlock();
}

int aml_install_region_handler(int space, aml_region_fn fn, void *ctx)
{
    if (space < 0 || space >= 16) return -1;
    A.handler[space].fn = fn; A.handler[space].ctx = ctx;
    if (A.root) run_reg(space);
    return 0;
}

void aml_reg_defaults(void) { run_reg(AML_SPACE_MEM); run_reg(AML_SPACE_IO); run_reg(AML_SPACE_PCI); }

typedef struct { int count; } ini_ctx;
static int ini_walk(aml_node *n, int depth, void *vctx)
{
    (void)depth;
    ini_ctx *ic = vctx;
    if (n->type != AML_DEVICE && n->type != AML_PROCESSOR && n->type != AML_THERMAL && n->type != AML_POWERRES) return n->type == AML_SCOPE ? 0 : 1;
    if (n->type != AML_DEVICE) return 1;
    u32 sta = 0x0F;
    aml_node *s = ns_lookup_seg(n, "_STA");
    if (s) {
        A.err = 0;
        aml_obj *r = s->type == AML_METHOD ? call_method(NULL, s, NULL, 0) : node_value(NULL, s);
        u64 v = 0;
        if (!A.err && r && !to_int(r, &v)) sta = (u32)v; else sta = 0;
        aml_unref(r);
        A.err = 0;
    }
    if (!(sta & 1)) return (sta & 8) ? 0 : 1;               /* not present: children only if functional */
    aml_node *ini = n->parent == A.root && !memcmp(n->name, "_SB_", 4) ? NULL : ns_lookup_seg(n, "_INI");   /* \_SB._INI ran first */
    if (ini && ini->type == AML_METHOD) {
        A.err = 0;
        aml_obj *r = call_method(NULL, ini, NULL, 0);
        if (A.err) { char b[80]; aml_path(ini, b, sizeof b); aml_os_log("[acpi] %s failed: %s\n", b, A.errmsg); A.err = 0; }
        aml_unref(r);
        ic->count++;
    }
    return 0;
}

static u64 ini_body(void *arg)
{
    ini_ctx *ic = arg;
    aml_node *sb = ns_lookup_seg(A.root, "_SB_");
    aml_node *ini = sb ? ns_lookup_seg(sb, "_INI") : NULL;
    if (ini && ini->type == AML_METHOD) {
        A.err = 0;
        aml_obj *r = call_method(NULL, ini, NULL, 0);
        if (A.err) aml_os_log("[acpi] \\_SB._INI failed: %s\n", A.errmsg);
        A.err = 0;
        aml_unref(r);
        ic->count++;
    }
    aml_walk(A.root, ini_walk, ic);
    return 0;
}

int aml_init_devices(void)
{
    ini_ctx ic = { 0 };
    aml_os_lock();
    aml_os_call(ini_body, &ic);
    aml_os_unlock();
    return ic.count;
}

/* for tests: the number of arguments of a method node (-1: not a method) */
int amltest_method_args(aml_node *n)
{
    n = deref_alias(n);
    if (!n || n->type != AML_METHOD || !n->obj) return -1;
    return n->obj->m.native ? 1 : (n->obj->m.flags & 7);
}
