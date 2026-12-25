/*
 * msidb.h - the tables of an installer database: decoded stream names, the string pool, the column descriptions and the
 * rows (kept by column in the file). Untrusted input: string numbers, row counts and column widths are checked against the
 * streams' sizes. Rows can be added in memory (temporary rows of custom actions). Fuzzed: tests/msi/msitest.py.
 */
#pragma once
#ifdef __GNUC__
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "cfb.h"

#define MSI_NULL 0x80000000u                               /* an empty cell (integers); strings: 0 */
typedef struct { uint32_t name; int type; } db_col;        /* type: MSITYPE_*: 0x800 string, 0x100 valid, 0x1000 nullable, 0x2000 key, low byte: width */
typedef struct { uint32_t name; int nc; db_col c[32]; uint32_t nr, cap; uint32_t *v; int changed; } db_table;      /* v[row * nc + column] */
typedef struct { const uint8_t *p; uint32_t n; } db_string;
typedef struct {
    cfb f; char (*sname)[64];                              /* streams' decoded names (UTF-8; "!" in front of tables) */
    db_string *s; uint32_t ns, cap; int refsize, codepage; uint8_t *pool; uint8_t **own; uint32_t nown;
    db_table *t; int nt;
} msidb;
#define DB_ISSTR(c) (((c).type & 0x800) != 0)
#define DB_ISBIN(c) (((c).type & 0xFFF & ~0x100) == 0x800)
#define DB_KEY 0x2000

static void db_name(const uint16_t *in, int n, char *out)
{
    static const char cs[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz._";
    int o = 0;
    for (int i = 0; i < n && o < 60; i++) {
        const uint32_t c = in[i];
        if (c >= 0x3800 && c < 0x4800) { out[o++] = cs[(c - 0x3800) & 63]; out[o++] = cs[(c - 0x3800) >> 6 & 63]; }
        else if (c >= 0x4800 && c < 0x4840) out[o++] = cs[c - 0x4800];
        else if (c == 0x4840) out[o++] = '!';
        else if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
        else { out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
    }
    out[o] = 0;
}
static uint8_t *db_stream(const msidb *d, const char *name, uint64_t *n)
{
    for (int i = 0; i < d->f.ns; i++) if (!strcmp(d->sname[i], name)) { *n = d->f.s[i].size; return cfb_read(&d->f, &d->f.s[i]); }
    *n = 0;
    return NULL;
}
static void db_close(msidb *d)
{
    for (int i = 0; i < d->nt; i++) free(d->t[i].v);
    for (uint32_t i = 0; i < d->nown; i++) free(d->own[i]);
    free(d->t); free(d->own); free(d->s); free(d->pool); free(d->sname); cfb_free(&d->f);
    memset(d, 0, sizeof *d);
}
static uint32_t db_find(const msidb *d, const char *s, uint32_t n) { for (uint32_t i = 1; i < d->ns; i++) if (d->s[i].n == n && d->s[i].p && !memcmp(d->s[i].p, s, n)) return i; return 0; }
static uint32_t db_add(msidb *d, const char *s, uint32_t n)             /* the number of a string, a new one if need be; 0 for "" */
{
    if (!n) return 0;
    uint32_t i = db_find(d, s, n);
    if (i) return i;
    uint8_t *c = (uint8_t *)malloc(n), **o = (uint8_t **)realloc(d->own, sizeof *o * (d->nown + 1));
    if (o) d->own = o;
    if (!c || !o) { free(c); return 0; }
    if (d->ns == d->cap) { const uint32_t k = d->cap ? d->cap * 2 : 64; db_string *q = (db_string *)realloc(d->s, sizeof *q * k); if (!q) { free(c); return 0; } d->s = q; d->cap = k; }
    if (!d->ns) { d->s[0].p = NULL; d->s[0].n = 0; d->ns = 1; }
    memcpy(c, s, n); d->own[d->nown++] = c; d->s[d->ns].p = c; d->s[d->ns].n = n;
    return d->ns++;
}
static int db_is(const msidb *d, uint32_t id, const char *name) { return id < d->ns && d->s[id].n == strlen(name) && !memcmp(d->s[id].p, name, d->s[id].n); }
static inline db_table *db_get(const msidb *d, const char *name) { for (int k = 0; k < d->nt; k++) if (d->t[k].nc && db_is(d, d->t[k].name, name)) return &d->t[k]; return NULL; }
static inline int db_colno(const msidb *d, const db_table *t, const char *name) { for (int k = 0; t && k < t->nc; k++) if (db_is(d, t->c[k].name, name)) return k; return -1; }
static uint32_t *db_newrow(db_table *t)
{
    if (t->nr == t->cap) { const uint32_t k = t->cap ? t->cap * 2 : 8; uint32_t *q = (uint32_t *)realloc(t->v, sizeof *q * (size_t)k * (size_t)t->nc); if (!q) return NULL; t->v = q; t->cap = k; }
    uint32_t *r = t->v + (size_t)t->nr++ * (size_t)t->nc;
    for (int i = 0; i < t->nc; i++) r[i] = DB_ISSTR(t->c[i]) ? 0 : MSI_NULL;
    t->changed = 1;
    return r;
}
static int db_width(const msidb *d, const db_col *c) { return DB_ISBIN(*c) ? 2 : DB_ISSTR(*c) ? d->refsize : (c->type & 0xFF) > 2 ? 4 : 2; }
static int db_rows(const msidb *d, db_table *t, const uint8_t *p, uint64_t n)      /* column after column */
{
    uint64_t w = 0;
    for (int i = 0; i < t->nc; i++) w += (uint64_t)db_width(d, &t->c[i]);
    if (!w) return 1;
    const uint64_t nr = n / w;
    if (nr > 0x1000000 || !nr) return !nr;
    if (!(t->v = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)nr * (size_t)t->nc))) return 0;
    t->nr = t->cap = (uint32_t)nr;
    uint64_t at = 0;
    for (int c = 0; c < t->nc; c++) {
        const int k = db_width(d, &t->c[c]);
        for (uint64_t r = 0; r < nr; r++, at += (uint64_t)k) {
            uint32_t v = 0;
            for (int b = 0; b < k; b++) v |= (uint32_t)p[at + (uint64_t)b] << (8 * b);
            if (DB_ISBIN(t->c[c])) ;                         /* 1: there is a stream */
            else if (DB_ISSTR(t->c[c])) { if (v >= d->ns) v = 0; }
            else if (!v) v = MSI_NULL; else v = k == 4 ? v ^ 0x80000000u : (uint32_t)((int32_t)v - 0x8000);
            t->v[r * (uint64_t)t->nc + (uint64_t)c] = v;
        }
    }
    return 1;
}
static int db_open(msidb *d, const uint8_t *p, uint64_t n)              /* p must stay valid */
{
    memset(d, 0, sizeof *d);
    if (cfb_open(&d->f, p, n)) return -1;
    d->sname = (char (*)[64])calloc((size_t)d->f.ns + 1, 64);
    if (!d->sname) goto bad;
    for (int i = 0; i < d->f.ns; i++) db_name(d->f.s[i].name, d->f.s[i].nlen, d->sname[i]);
    uint64_t np, nd, nt, nc;
    uint8_t *pool = db_stream(d, "!_StringPool", &np), *tabs = NULL, *cols = NULL;
    d->pool = db_stream(d, "!_StringData", &nd);
    if (!pool || !d->pool || np < 4) { free(pool); goto bad; }
    const uint32_t h = cfb32(pool);
    d->codepage = (int)(h & 0xFFFF); d->refsize = h & 0x80000000u ? 3 : 2;
    d->cap = (uint32_t)(np / 4) + 1; d->s = (db_string *)calloc(d->cap, sizeof *d->s); d->ns = 1;
    uint64_t at = 0;
    for (uint64_t i = 4; d->s && i + 4 <= np; ) {
        uint32_t len = cfb16(pool + i); const uint32_t ref = cfb16(pool + i + 2);
        i += 4;
        if (!len && ref) { if (i + 4 > np) break; len = cfb32(pool + i); i += 4; }    /* 64 KB and more: the length has an entry of its own */
        if (len > nd - at) { free(pool); goto bad; }
        d->s[d->ns].p = d->pool + at; d->s[d->ns].n = len; d->ns++; at += len;
    }
    free(pool);
    if (!d->s) goto bad;
    /* _Tables: names; _Columns: table, number, name, type */
    tabs = db_stream(d, "!_Tables", &nt); cols = db_stream(d, "!_Columns", &nc);
    const uint32_t rs = (uint32_t)d->refsize, n1 = (uint32_t)(nt / rs), n2 = (uint32_t)(nc / (2 * rs + 4));
    if (!tabs || n1 > 4096 || !(d->t = (db_table *)calloc((size_t)n1 + 1, sizeof *d->t))) { free(tabs); free(cols); goto bad; }
    #define REF(q) (cfb16(q) | (rs == 3 ? (uint32_t)(q)[2] << 16 : 0))
    for (uint32_t i = 0; i < n1; i++) { const uint32_t id = REF(tabs + i * rs); if (id && id < d->ns && d->s[id].n && d->s[id].n < 60) d->t[d->nt++].name = id; }
    for (uint32_t i = 0; cols && i < n2; i++) {
        const uint32_t id = REF(cols + i * rs), nm = REF(cols + (uint64_t)n2 * (rs + 2) + i * rs); const int no = (int)cfb16(cols + (uint64_t)n2 * rs + 2 * i) - 0x8000, ty = (int)cfb16(cols + (uint64_t)n2 * (2 * rs + 2) + 2 * i) - 0x8000;
        for (int k = 0; k < d->nt; k++) if (d->t[k].name == id && no >= 1 && no <= 32 && nm && nm < d->ns) { d->t[k].c[no - 1].name = nm; d->t[k].c[no - 1].type = ty; if (no > d->t[k].nc) d->t[k].nc = no; }
    }
    free(tabs); free(cols);
    for (int k = 0; k < d->nt; k++) {
        db_table *t = &d->t[k]; char nm[64]; int ok = t->nc > 0;
        for (int i = 0; i < t->nc; i++) if (!t->c[i].name) ok = 0;
        if (!ok) { t->nc = 0; continue; }
        nm[0] = '!'; memcpy(nm + 1, d->s[t->name].p, d->s[t->name].n); nm[1 + d->s[t->name].n] = 0;
        uint64_t z; uint8_t *b = db_stream(d, nm, &z);
        if (b && !db_rows(d, t, b, z)) { free(b); goto bad; }
        free(b);
    }
    return 0;
bad:
    db_close(d);
    return -1;
}
