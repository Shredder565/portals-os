/*
 * db.c - msi.dll: handles, strings, records, databases and views.
 * SQL: SELECT [DISTINCT] columns or * FROM one or two tables [WHERE ...] [ORDER BY ...], INSERT ... [TEMPORARY], UPDATE, DELETE.
 * Changes stay in memory: databases are only read (MsiDatabaseCommit answers ERROR_ACCESS_DENIED).
 */
#include "msi.h"
#include <stdarg.h>

/* ==== handles ============================================================= */
static obj **g_h; static unsigned g_nh; static CRITICAL_SECTION g_cs; static LONG g_csok;
static void lock(void) { while (g_csok != 2) { if (!InterlockedCompareExchange(&g_csok, 1, 0)) { InitializeCriticalSection(&g_cs); g_csok = 2; } else Sleep(0); } EnterCriticalSection(&g_cs); }
void o_ref(void *o) { InterlockedIncrement(&((obj *)o)->refs); }
void o_drop(void *p) { obj *o = p; if (o && !InterlockedDecrement(&o->refs)) { o->kill(o); free(o); } }
MSIHANDLE h_new(obj *o)
{
    unsigned i;
    if (!o) return 0;
    lock();
    for (i = 0; i < g_nh; i++) if (!g_h[i]) break;
    if (i == g_nh) { obj **q = realloc(g_h, sizeof *q * (g_nh + 64)); if (!q) { LeaveCriticalSection(&g_cs); o_drop(o); return 0; } g_h = q; memset(g_h + g_nh, 0, sizeof *q * 64); g_nh += 64; }
    g_h[i] = o;
    LeaveCriticalSection(&g_cs);
    return i + 1;
}
void *h_get(MSIHANDLE h, int kind) { obj *o = NULL; lock(); if (h && h <= g_nh) o = g_h[h - 1]; LeaveCriticalSection(&g_cs); return o && (!kind || o->kind == kind) ? o : NULL; }
__declspec(dllexport) UINT WINAPI MsiCloseHandle(MSIHANDLE h) { obj *o = NULL; if (!h) return 0; lock(); if (h <= g_nh) { o = g_h[h - 1]; g_h[h - 1] = NULL; } LeaveCriticalSection(&g_cs); if (!o) return ERROR_INVALID_HANDLE; o_drop(o); return 0; }
__declspec(dllexport) UINT WINAPI MsiCloseAllHandles(void) { UINT n = 0; for (unsigned i = 1; i <= g_nh; i++) if (h_get(i, 0)) { MsiCloseHandle(i); n++; } return n; }

/* ==== strings =============================================================== */
WCHAR *wdn(const WCHAR *s, size_t n) { WCHAR *d = malloc((n + 1) * 2); if (!d) abort(); if (n) memcpy(d, s, n * 2); d[n] = 0; return d; }
WCHAR *wd(const WCHAR *s) { return wdn(s ? s : L"", s ? wcslen(s) : 0); }
void wset(WCHAR **p, WCHAR *v) { free(*p); *p = v; }
WCHAR *a2wd(const char *s) { const int n = MultiByteToWideChar(CP_ACP, 0, s ? s : "", -1, NULL, 0); WCHAR *w = malloc((size_t)(n + 1) * 2); if (!w) abort(); w[0] = 0; MultiByteToWideChar(CP_ACP, 0, s ? s : "", -1, w, n); return w; }
char *w2ad(const WCHAR *s, UINT cp) { const int n = WideCharToMultiByte(cp, 0, s ? s : L"", -1, NULL, 0, NULL, NULL); char *a = malloc((size_t)n + 1); if (!a) abort(); a[0] = 0; WideCharToMultiByte(cp, 0, s ? s : L"", -1, a, n, NULL, NULL); return a; }
void sb_add(sbuf *b, const WCHAR *s, size_t n) { if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; if (!(b->s = realloc(b->s, b->cap * 2))) abort(); } if (n) memcpy(b->s + b->n, s, n * 2); b->n += n; b->s[b->n] = 0; }
void sb_puts(sbuf *b, const WCHAR *s) { sb_add(b, s ? s : L"", s ? wcslen(s) : 0); }
WCHAR *wfmt(const WCHAR *f, ...)
{
    sbuf b = { 0 }; WCHAR t[32];
    va_list ap; va_start(ap, f);
    sb_add(&b, L"", 0);
    for (; *f; f++) {
        if (*f != '%') { sb_add(&b, f, 1); continue; }
        switch (*++f) {
        case 's': sb_puts(&b, va_arg(ap, const WCHAR *)); break;
        case 'S': { WCHAR *w = a2wd(va_arg(ap, const char *)); sb_puts(&b, w); free(w); break; }
        case 'd': swprintf(t, 32, L"%d", va_arg(ap, int)); sb_puts(&b, t); break;
        case 'u': swprintf(t, 32, L"%u", va_arg(ap, unsigned)); sb_puts(&b, t); break;
        case 'x': swprintf(t, 32, L"%x", va_arg(ap, unsigned)); sb_puts(&b, t); break;
        case '%': sb_add(&b, f, 1); break;
        default: f--;
        }
    }
    va_end(ap);
    return b.s;
}

/* ==== databases =============================================================== */
static void wdb_kill(obj *o) { wdb *w = (wdb *)o; for (uint32_t i = 0; i < w->wn; i++) free(w->w[i]); free(w->w); db_close(&w->d); free(w->file); free(w->path); }
wdb *wdb_open(const WCHAR *path, UINT *err)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER z; DWORD got; wdb *w = NULL;
    *err = ERROR_INSTALL_PACKAGE_OPEN_FAILED;               /* 1619 */
    if (f == INVALID_HANDLE_VALUE) return NULL;
    uint8_t *b = GetFileSizeEx(f, &z) && z.QuadPart > 0 && z.QuadPart < 0x7FF00000 ? malloc((size_t)z.QuadPart) : NULL;
    int ok = b != NULL;
    for (LONGLONG at = 0; ok && at < z.QuadPart; at += got) { const DWORD k = z.QuadPart - at > 1 << 24 ? 1 << 24 : (DWORD)(z.QuadPart - at); ok = ReadFile(f, b + at, k, &got, NULL) && got; }
    CloseHandle(f);
    if (ok && (w = calloc(1, sizeof *w))) {
        *err = ERROR_INSTALL_PACKAGE_INVALID;               /* 1620 */
        if (db_open(&w->d, b, (uint64_t)z.QuadPart)) { free(w); w = NULL; }
    }
    if (!w) { free(b); return NULL; }
    w->o.kind = K_DB; w->o.refs = 1; w->o.kill = wdb_kill; w->file = b; w->path = wd(path); *err = 0;
    return w;
}
const WCHAR *w_str(wdb *w, uint32_t id)
{
    if (!id || id >= w->d.ns) return L"";
    if (w->wn < w->d.ns) { WCHAR **q = realloc(w->w, sizeof *q * w->d.ns); if (!q) return L""; memset(q + w->wn, 0, sizeof *q * (w->d.ns - w->wn)); w->w = q; w->wn = w->d.ns; }
    if (!w->w[id]) {
        const db_string *s = &w->d.s[id]; int own = 0;
        for (uint32_t i = 0; i < w->d.nown && !own; i++) own = w->d.own[i] == s->p;        /* added by us: UTF-8 */
        const UINT cp = own ? CP_UTF8 : w->d.codepage ? (UINT)w->d.codepage : CP_ACP;
        int n = s->n ? MultiByteToWideChar(cp, 0, (const char *)s->p, (int)s->n, NULL, 0) : 0;
        WCHAR *t = malloc(((size_t)n + 1) * 2);
        if (!t) return L"";
        if (n) MultiByteToWideChar(cp, 0, (const char *)s->p, (int)s->n, t, n);
        t[n] = 0; w->w[id] = t;
    }
    return w->w[id];
}
const WCHAR *w_cell(wdb *w, db_table *t, const uint32_t *row, const char *col) { const int c = db_colno(&w->d, t, col); return c < 0 || !DB_ISSTR(t->c[c]) ? L"" : w_str(w, row[c]); }
int w_int(wdb *w, db_table *t, const uint32_t *row, const char *col, int def) { const int c = db_colno(&w->d, t, col); return c < 0 || DB_ISSTR(t->c[c]) || row[c] == MSI_NULL ? def : (int)row[c]; }
uint32_t *w_find(wdb *w, db_table *t, const WCHAR *key) { ROWS(t, r) if (!wcscmp(w_str(w, r[0]), key)) return r; return NULL; }
uint8_t *w_binary(wdb *w, const char *table, const WCHAR *key, uint64_t *n)
{
    char nm[256], *k = w2ad(key, w->d.codepage ? (UINT)w->d.codepage : CP_UTF8);
    snprintf(nm, sizeof nm, "%s.%s", table, k); free(k);
    return db_stream(&w->d, nm, n);
}

/* ---- summary information: a property set ([MS-OLEPS]) in the stream "\5SummaryInformation" ---- */
static const uint8_t *sum_at(wdb *w, int id, uint8_t **own, uint64_t *left)
{
    uint64_t n; uint8_t *b = db_stream(&w->d, "\5SummaryInformation", &n); *own = b;
    if (!b || n < 56) return NULL;
    const uint32_t s = cfb32(b + 44); if (s + 8ull > n) return NULL;
    const uint32_t c = cfb32(b + s + 4); if (c > 100 || s + 8ull + 8ull * c > n) return NULL;
    for (uint32_t i = 0; i < c; i++) if (cfb32(b + s + 8 + 8 * i) == (uint32_t)id) { const uint64_t o = (uint64_t)s + cfb32(b + s + 12 + 8 * i); if (o + 8 > n) return NULL; *left = n - o; return b + o; }
    return NULL;
}
int sum_int(wdb *w, int id, int def) { uint8_t *b; uint64_t l; const uint8_t *p = sum_at(w, id, &b, &l); if (p && cfb32(p) == 3) def = (int)cfb32(p + 4); else if (p && cfb32(p) == 2) def = (short)cfb16(p + 4); free(b); return def; }
WCHAR *sum_str(wdb *w, int id)
{
    uint8_t *b; uint64_t l; const uint8_t *p = sum_at(w, id, &b, &l); WCHAR *r = NULL;
    if (p && cfb32(p) == 30 && cfb32(p + 4) <= l - 8) {
        const int cp = sum_int(w, 1, 1252), n = (int)cfb32(p + 4);
        r = calloc((size_t)n + 1, 2); if (r) MultiByteToWideChar((UINT)(cp & 0xFFFF), 0, (const char *)p + 8, n, r, n);
    }
    free(b);
    return r;
}

/* ==== records ==================================================================== */
static void fclr(field *f) { free(f->s); free(f->b); memset(f, 0, sizeof *f); }
static void rec_kill(obj *o) { rec *r = (rec *)o; for (int i = 0; i <= r->n; i++) fclr(&r->f[i]); }
rec *rec_new(int n) { rec *r = calloc(1, sizeof *r + (size_t)n * sizeof(field)); if (!r) abort(); r->o.kind = K_REC; r->o.refs = 1; r->o.kill = rec_kill; r->n = n; return r; }
void rec_str(rec *r, int i, const WCHAR *s) { if (i > r->n || i < 0) return; fclr(&r->f[i]); if (s && s[0]) { r->f[i].t = F_STR; r->f[i].s = wd(s); } }
void rec_int(rec *r, int i, int v) { if (i > r->n || i < 0) return; fclr(&r->f[i]); if (v != (int)MSI_NULL) { r->f[i].t = F_INT; r->f[i].i = v; } }
WCHAR *rec_get(const rec *r, int i) { if (!r || i < 0 || i > r->n) return wd(L""); const field *f = &r->f[i]; return f->t == F_STR ? wd(f->s) : f->t == F_INT ? wfmt(L"%d", f->i) : wd(L""); }

#define EX
EX MSIHANDLE WINAPI MsiCreateRecord(UINT n) { return n > 65535 ? 0 : h_new(&rec_new((int)n)->o); }
EX UINT WINAPI MsiRecordGetFieldCount(MSIHANDLE h) { rec *r = h_get(h, K_REC); return r ? (UINT)r->n : (UINT)-1; }
EX BOOL WINAPI MsiRecordIsNull(MSIHANDLE h, UINT i) { rec *r = h_get(h, K_REC); return !r || i > (UINT)r->n || r->f[i].t == F_NONE; }
EX int WINAPI MsiRecordGetInteger(MSIHANDLE h, UINT i)
{
    rec *r = h_get(h, K_REC); WCHAR *e;
    if (!r || i > (UINT)r->n) return (int)MSI_NULL;
    if (r->f[i].t == F_INT) return r->f[i].i;
    if (r->f[i].t != F_STR) return (int)MSI_NULL;
    const long v = wcstol(r->f[i].s, &e, 10);
    return *e || e == r->f[i].s ? (int)MSI_NULL : (int)v;
}
static UINT outw(const WCHAR *s, WCHAR *o, DWORD *n)          /* the rule of the API: *n counts without the final zero on return */
{
    const DWORD l = (DWORD)wcslen(s);
    if (o && !n) return ERROR_INVALID_PARAMETER;
    const DWORD room = n ? *n : 0;
    if (n) *n = l;
    if (!o) return 0;
    if (l < room) { memcpy(o, s, (l + 1) * 2); return 0; }
    if (room) { memcpy(o, s, (room - 1) * 2); o[room - 1] = 0; }
    return ERROR_MORE_DATA;
}
static UINT outa(const WCHAR *s, char *o, DWORD *n)
{
    char *a = w2ad(s, CP_ACP); const DWORD l = (DWORD)strlen(a), room = n ? *n : 0; UINT r = 0;
    if (o && !n) { free(a); return ERROR_INVALID_PARAMETER; }
    if (n) *n = l;
    if (o) { if (l < room) memcpy(o, a, l + 1); else { if (room) { memcpy(o, a, room - 1); o[room - 1] = 0; } r = ERROR_MORE_DATA; } }
    free(a);
    return r;
}
UINT msi_outw(const WCHAR *s, WCHAR *o, DWORD *n) { return outw(s, o, n); }
UINT msi_outa(const WCHAR *s, char *o, DWORD *n) { return outa(s, o, n); }
EX UINT WINAPI MsiRecordGetStringW(MSIHANDLE h, UINT i, WCHAR *o, DWORD *n) { rec *r = h_get(h, K_REC); if (!r) return ERROR_INVALID_HANDLE; WCHAR *s = rec_get(r, (int)i); const UINT e = outw(s, o, n); free(s); return e; }
EX UINT WINAPI MsiRecordGetStringA(MSIHANDLE h, UINT i, char *o, DWORD *n) { rec *r = h_get(h, K_REC); if (!r) return ERROR_INVALID_HANDLE; WCHAR *s = rec_get(r, (int)i); const UINT e = outa(s, o, n); free(s); return e; }
EX UINT WINAPI MsiRecordSetStringW(MSIHANDLE h, UINT i, const WCHAR *s) { rec *r = h_get(h, K_REC); if (!r) return ERROR_INVALID_HANDLE; if (i > (UINT)r->n) return ERROR_INVALID_PARAMETER; rec_str(r, (int)i, s); return 0; }
EX UINT WINAPI MsiRecordSetStringA(MSIHANDLE h, UINT i, const char *s) { WCHAR *w = s ? a2wd(s) : NULL; const UINT e = MsiRecordSetStringW(h, i, w); free(w); return e; }
EX UINT WINAPI MsiRecordSetInteger(MSIHANDLE h, UINT i, int v) { rec *r = h_get(h, K_REC); if (!r) return ERROR_INVALID_HANDLE; if (i > (UINT)r->n) return ERROR_INVALID_PARAMETER; rec_int(r, (int)i, v); return 0; }
EX UINT WINAPI MsiRecordDataSize(MSIHANDLE h, UINT i) { rec *r = h_get(h, K_REC); if (!r || i > (UINT)r->n) return 0; const field *f = &r->f[i]; return f->t == F_STR ? (UINT)wcslen(f->s) : f->t == F_INT ? 4 : f->t == F_BIN ? (UINT)f->n : 0; }
EX UINT WINAPI MsiRecordClearData(MSIHANDLE h) { rec *r = h_get(h, K_REC); if (!r) return ERROR_INVALID_HANDLE; for (int i = 0; i <= r->n; i++) fclr(&r->f[i]); return 0; }
EX UINT WINAPI MsiRecordReadStream(MSIHANDLE h, UINT i, char *o, DWORD *n)
{
    rec *r = h_get(h, K_REC); if (!r) return ERROR_INVALID_HANDLE; if (!n || i > (UINT)r->n) return ERROR_INVALID_PARAMETER;
    field *f = &r->f[i]; if (f->t != F_BIN) return ERROR_INVALID_DATATYPE;
    const uint64_t left = f->n - f->at; if (!o) { *n = (DWORD)left; return 0; }
    const DWORD k = *n < left ? *n : (DWORD)left; memcpy(o, f->b + f->at, k); f->at += k; *n = k; return 0;
}

/* ==== views ===================================================================== */
typedef struct expr { int op; struct expr *a, *b; int tab, col, par, i; WCHAR *s; } expr;   /* op: 'c' column 'n' number 's' text '?' parameter '&' '|' '=' '!' '<' '>' 'l' <= 'g' >= '0' IS NULL '1' IS NOT NULL */
typedef struct {
    obj o; wdb *db; int kind;                               /* 's'elect 'i'nsert 'u'pdate 'd'elete 'x' nothing */
    db_table *t[2]; char *tn[2]; int nt; int ct[32], cc[32], nc; int ot[8], oc[8], no; expr *w; expr *val[32]; int np;
    uint32_t (*res)[2]; uint32_t nres, at; int temp, distinct;
} view;
static void ex_free(expr *e) { if (e) { ex_free(e->a); ex_free(e->b); free(e->s); free(e); } }
static void view_kill(obj *o) { view *v = (view *)o; ex_free(v->w); for (int i = 0; i < 32; i++) ex_free(v->val[i]); free(v->res); free(v->tn[0]); free(v->tn[1]); o_drop(v->db); }
typedef struct { const WCHAR *p; int t; WCHAR s[2048]; int i, quoted; view *v; int bad; } lex;      /* t: 0 end, 'i' name, 's' text, 'n' number, or the character ('l' <=, 'g' >=, '!' <>) */
static void next(lex *l)
{
    const WCHAR *p = l->p; int n = 0;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    l->quoted = 0; l->s[0] = 0;
    if (!*p) { l->t = 0; l->p = p; return; }
    if (*p == '`' || *p == '\'') { const WCHAR q = *p++; while (*p && (*p != q || (q == '\'' && p[1] == q && ++p))) { if (n < 2047) l->s[n++] = *p; p++; } if (!*p) l->bad = 1; else p++; l->s[n] = 0; l->t = q == '`' ? 'i' : 's'; l->quoted = 1; }
    else if ((*p >= '0' && *p <= '9') || (*p == '-' && p[1] >= '0' && p[1] <= '9')) { WCHAR *e; l->i = (int)wcstol(p, &e, 10); p = e; l->t = 'n'; }
    else if (iswalpha(*p) || *p == '_') { while ((iswalnum(*p) || *p == '_') && n < 2047) l->s[n++] = *p++; l->s[n] = 0; l->t = 'i'; }
    else if (*p == '<' && p[1] == '>') { l->t = '!'; p += 2; } else if (*p == '<' && p[1] == '=') { l->t = 'l'; p += 2; } else if (*p == '>' && p[1] == '=') { l->t = 'g'; p += 2; }
    else l->t = *p++;
    l->p = p;
}
static int kw(const lex *l, const WCHAR *k) { return l->t == 'i' && !l->quoted && !_wcsicmp(l->s, k); }
static int take(lex *l, const WCHAR *k) { if (!kw(l, k)) return 0; next(l); return 1; }
static void colref(lex *l, int *tab, int *col)               /* [table.]column, resolved */
{
    WCHAR a[128] = L"", b[128]; view *v = l->v;
    *tab = *col = -1;
    if (l->t != 'i') { l->bad = 1; return; }
    lstrcpynW(b, l->s, 128); next(l);
    if (l->t == '.') { next(l); lstrcpynW(a, b, 128); if (l->t != 'i') { l->bad = 1; return; } lstrcpynW(b, l->s, 128); next(l); }
    char *ca = w2ad(a, CP_UTF8), *cb = w2ad(b, CP_UTF8);
    for (int i = 0; i < v->nt && *col < 0; i++) if ((!ca[0] || !strcmp(ca, v->tn[i])) && v->t[i]) { const int c = db_colno(&v->db->d, v->t[i], cb); if (c >= 0) { *tab = i; *col = c; } }
    free(ca); free(cb);
    if (*col < 0) l->bad = 1;
}
static expr *ex_new(int op) { expr *e = calloc(1, sizeof *e); if (!e) abort(); e->op = op; return e; }
static expr *value(lex *l)
{
    expr *e = NULL;
    if (l->t == 'n') { e = ex_new('n'); e->i = l->i; next(l); } else if (l->t == 's') { e = ex_new('s'); e->s = wd(l->s); next(l); }
    else if (l->t == '?') { e = ex_new('?'); e->par = ++l->v->np; next(l); } else { e = ex_new('c'); colref(l, &e->tab, &e->col); }
    return e;
}
static expr *cond_or(lex *l, int depth);
static expr *cond_and(lex *l, int depth)
{
    expr *e;
    if (depth > 40) { l->bad = 1; return ex_new('n'); }
    if (l->t == '(') { next(l); e = cond_or(l, depth + 1); if (l->t != ')') l->bad = 1; else next(l); }
    else {
        expr *a = value(l);
        if (take(l, L"IS")) { const int no = take(l, L"NOT"); if (!take(l, L"NULL")) l->bad = 1; e = ex_new(no ? '1' : '0'); e->a = a; }
        else { const int op = l->t; if (op != '=' && op != '!' && op != '<' && op != '>' && op != 'l' && op != 'g') l->bad = 1; else next(l); e = ex_new(op); e->a = a; e->b = value(l); }
    }
    if (!l->bad && take(l, L"AND")) { expr *q = ex_new('&'); q->a = e; q->b = cond_and(l, depth + 1); return q; }
    return e;
}
static expr *cond_or(lex *l, int depth) { expr *e = cond_and(l, depth); while (!l->bad && take(l, L"OR")) { expr *q = ex_new('|'); q->a = e; q->b = cond_and(l, depth); e = q; } return e; }
static void addtab(lex *l) { view *v = l->v; if (l->t != 'i' || v->nt >= 2) { l->bad = 1; return; } v->tn[v->nt] = w2ad(l->s, CP_UTF8); v->t[v->nt] = db_get(&v->db->d, v->tn[v->nt]); if (!v->t[v->nt]) l->bad = 1; v->nt++; next(l); }
static view *parse(wdb *db, const WCHAR *sql)
{
    view *v = calloc(1, sizeof *v); lex *l = calloc(1, sizeof *l);
    if (!v || !l) abort();
    v->o.kind = K_VIEW; v->o.refs = 1; v->o.kill = view_kill; v->db = db; o_ref(db);
    l->p = sql; l->v = v; next(l);
    if (take(l, L"SELECT")) {
        v->kind = 's'; v->distinct = take(l, L"DISTINCT");
        const lex keep = *l; int depth = 0;                  /* the tables come after the columns: look at them first */
        while (l->t && !(kw(l, L"FROM") && !depth)) next(l);
        next(l); addtab(l); while (l->t == ',') { next(l); addtab(l); }
        lex after = *l; const int bad = l->bad;
        *l = keep; l->bad = bad;
        if (l->t == '*') { next(l); for (int i = 0; i < v->nt; i++) for (int c = 0; v->t[i] && c < v->t[i]->nc && v->nc < 32; c++) { v->ct[v->nc] = i; v->cc[v->nc++] = c; } }
        else for (;;) { if (v->nc >= 32) { l->bad = 1; break; } colref(l, &v->ct[v->nc], &v->cc[v->nc]); v->nc++; if (l->t != ',' || l->bad) break; next(l); }
        if (!kw(l, L"FROM")) l->bad = 1;
        after.bad = l->bad; *l = after;
        if (!l->bad && take(l, L"WHERE")) v->w = cond_or(l, 0);
        if (!l->bad && take(l, L"ORDER")) { if (!take(l, L"BY")) l->bad = 1; while (!l->bad && v->no < 8) { colref(l, &v->ot[v->no], &v->oc[v->no]); v->no++; if (l->t != ',') break; next(l); } }
    } else if (take(l, L"INSERT")) {
        v->kind = 'i'; if (!take(l, L"INTO")) l->bad = 1;
        addtab(l); if (l->t != '(') l->bad = 1; next(l);
        while (!l->bad && v->nc < 32) { colref(l, &v->ct[v->nc], &v->cc[v->nc]); v->nc++; if (l->t != ',') break; next(l); }
        if (l->t != ')') l->bad = 1;
        next(l); if (!take(l, L"VALUES") || l->t != '(') l->bad = 1;
        next(l);
        for (int i = 0; i < v->nc && !l->bad; i++) { v->val[i] = value(l); if (l->t == ',') next(l); }
        if (l->t != ')') l->bad = 1; else next(l);
        v->temp = take(l, L"TEMPORARY");
    } else if (take(l, L"UPDATE")) {
        v->kind = 'u'; addtab(l); if (!take(l, L"SET")) l->bad = 1;
        while (!l->bad && v->nc < 32) { colref(l, &v->ct[v->nc], &v->cc[v->nc]); if (l->t != '=') { l->bad = 1; break; } next(l); v->val[v->nc++] = value(l); if (l->t != ',') break; next(l); }
        if (!l->bad && take(l, L"WHERE")) v->w = cond_or(l, 0);
    } else if (take(l, L"DELETE")) { v->kind = 'd'; if (!take(l, L"FROM")) l->bad = 1; addtab(l); if (!l->bad && take(l, L"WHERE")) v->w = cond_or(l, 0); }
    else if (take(l, L"ALTER")) { v->kind = 'x'; while (l->t) next(l); }          /* HOLD and FREE: temporary rows stay until the end anyway */
    else l->bad = 1;
    if (l->t) l->bad = 1;
    const int bad = l->bad; free(l);
    if (bad) { o_drop(v); return NULL; }
    return v;
}
typedef struct { int str, i; const WCHAR *s; WCHAR *own; } val;
static val ex_val(view *v, const expr *e, uint32_t *const row[2], const rec *p)
{
    val r = { 0, (int)MSI_NULL, L"", NULL };
    if (!e) return r;
    if (e->op == 'n') r.i = e->i; else if (e->op == 's') { r.str = 1; r.s = e->s; }
    else if (e->op == '?') { if (p && e->par <= p->n) { const field *f = &p->f[e->par]; if (f->t == F_STR) { r.str = 1; r.s = f->s; } else if (f->t == F_INT) r.i = f->i; } }
    else if (e->op == 'c') { const db_col *c = &v->t[e->tab]->c[e->col]; const uint32_t x = row[e->tab][e->col]; if (DB_ISSTR(*c)) { r.str = 1; r.s = DB_ISBIN(*c) ? L"" : w_str(v->db, x); } else r.i = (int)x; }
    return r;
}
static int ex_true(view *v, const expr *e, uint32_t *const row[2], const rec *p)
{
    if (!e) return 1;
    if (e->op == '&') return ex_true(v, e->a, row, p) && ex_true(v, e->b, row, p);
    if (e->op == '|') return ex_true(v, e->a, row, p) || ex_true(v, e->b, row, p);
    const val a = ex_val(v, e->a, row, p);
    const int nul = a.str ? !a.s[0] : a.i == (int)MSI_NULL;
    if (e->op == '0' || e->op == '1') return nul == (e->op == '0');
    const val b = ex_val(v, e->b, row, p);
    if (a.str || b.str) {                                    /* text: only equal or not (a missing parameter is "") */
        const int same = !wcscmp(a.str ? a.s : L"", b.str ? b.s : L"") && a.str + (b.str && 1) == 2;
        if ((!a.str && nul) || (!b.str && b.i == (int)MSI_NULL)) return e->op == '=' ? !(a.str ? a.s[0] : b.s[0]) : e->op == '!' ? (a.str ? a.s[0] : b.s[0]) != 0 : 0;
        return e->op == '=' ? same : e->op == '!' ? !same : 0;
    }
    if (nul || b.i == (int)MSI_NULL) return e->op == '=' ? nul && b.i == (int)MSI_NULL : e->op == '!' ? !(nul && b.i == (int)MSI_NULL) : 0;
    switch (e->op) { case '=': return a.i == b.i; case '!': return a.i != b.i; case '<': return a.i < b.i; case '>': return a.i > b.i; case 'l': return a.i <= b.i; default: return a.i >= b.i; }
}
static void put(view *v, db_table *t, uint32_t *row, int c, val x)
{
    if (DB_ISBIN(t->c[c])) return;
    if (DB_ISSTR(t->c[c])) { WCHAR n[16]; const WCHAR *s = x.s; if (!x.str) { n[0] = 0; if (x.i != (int)MSI_NULL) swprintf(n, 16, L"%d", x.i); s = n; } char *a = w2ad(s, CP_UTF8); row[c] = db_add(&v->db->d, a, (uint32_t)strlen(a)); free(a); }
    else row[c] = x.str ? (x.s[0] ? (uint32_t)wcstol(x.s, NULL, 10) : MSI_NULL) : (uint32_t)x.i;
}
static __thread view *g_sort;
static int cmp_res(const void *a, const void *b)
{
    const uint32_t *x = a, *y = b; view *v = g_sort;
    for (int i = 0; i < v->no; i++) {
        db_table *t = v->t[v->ot[i]]; const int c = v->oc[i]; const uint32_t p = t->v[x[v->ot[i]] * (uint32_t)t->nc + (uint32_t)c], q = t->v[y[v->ot[i]] * (uint32_t)t->nc + (uint32_t)c];
        if (p == q) continue;
        if (DB_ISSTR(t->c[c])) { const int k = wcscmp(w_str(v->db, p), w_str(v->db, q)); if (k) return k; } else return (int)p < (int)q ? -1 : 1;
    }
    return x[0] != y[0] ? (x[0] < y[0] ? -1 : 1) : (x[1] > y[1]) - (x[1] < y[1]);
}
static UINT view_run(view *v, const rec *p)
{
    free(v->res); v->res = NULL; v->nres = v->at = 0;
    if (v->kind == 'x') return 0;
    db_table *a = v->t[0], *b = v->nt > 1 ? v->t[1] : NULL;
    if (v->kind == 'i') {
        uint32_t *none[2] = { NULL, NULL }; uint32_t *r = db_newrow(a);
        if (!r) return ERROR_OUTOFMEMORY;
        for (int i = 0; i < v->nc; i++) put(v, a, r, v->cc[i], ex_val(v, v->val[i], none, p));
        return 0;
    }
    uint32_t cap = 0;
    for (uint32_t i = 0; i < a->nr; i++) for (uint32_t j = 0; j < (b ? b->nr : 1); j++) {
        uint32_t *row[2] = { a->v + (size_t)i * (size_t)a->nc, b ? b->v + (size_t)j * (size_t)b->nc : NULL };
        if (!ex_true(v, v->w, row, p)) continue;
        if (v->kind == 'u') { for (int c = 0; c < v->nc; c++) put(v, a, row[0], v->cc[c], ex_val(v, v->val[c], row, p)); a->changed = 1; continue; }
        if (v->nres == cap) { cap = cap ? cap * 2 : 16; void *q = realloc(v->res, sizeof *v->res * cap); if (!q) return ERROR_OUTOFMEMORY; v->res = q; }
        v->res[v->nres][0] = i; v->res[v->nres++][1] = j;
    }
    if (v->kind == 'd') { for (uint32_t k = v->nres; k--; ) { const uint32_t i = v->res[k][0]; memmove(a->v + (size_t)i * (size_t)a->nc, a->v + (size_t)(i + 1) * (size_t)a->nc, sizeof(uint32_t) * (size_t)(a->nr - i - 1) * (size_t)a->nc); a->nr--; } a->changed = 1; v->nres = 0; return 0; }
    if (v->no && v->nres > 1) { g_sort = v; qsort(v->res, v->nres, sizeof *v->res, cmp_res); }
    if (v->distinct) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < v->nres; i++) { int dup = 0; for (uint32_t j = 0; j < n && !dup; j++) { dup = 1; for (int c = 0; c < v->nc && dup; c++) { const db_table *t = v->t[v->ct[c]]; if (t->v[v->res[i][v->ct[c]] * (uint32_t)t->nc + (uint32_t)v->cc[c]] != t->v[v->res[j][v->ct[c]] * (uint32_t)t->nc + (uint32_t)v->cc[c]]) dup = 0; } } if (!dup) { v->res[n][0] = v->res[i][0]; v->res[n++][1] = v->res[i][1]; } }
        v->nres = n;
    }
    return 0;
}
static wdb *any_db(MSIHANDLE h) { wdb *w = h_get(h, K_DB); if (!w) { session *s = h_get(h, K_SESSION); if (s) w = s->db; } return w; }
EX UINT WINAPI MsiDatabaseOpenViewW(MSIHANDLE h, const WCHAR *q, MSIHANDLE *o) { wdb *w = any_db(h); if (!w) return ERROR_INVALID_HANDLE; if (!q || !o) return ERROR_INVALID_PARAMETER; view *v = parse(w, q); *o = 0; if (!v) { mlog(L"SQL not understood, or a table that is not there: %s", q); return ERROR_BAD_QUERY_SYNTAX; } *o = h_new(&v->o); return 0; }
EX UINT WINAPI MsiDatabaseOpenViewA(MSIHANDLE h, const char *q, MSIHANDLE *o) { WCHAR *w = a2wd(q); const UINT r = MsiDatabaseOpenViewW(h, w, o); free(w); return r; }
EX UINT WINAPI MsiViewExecute(MSIHANDLE h, MSIHANDLE p) { view *v = h_get(h, K_VIEW); return v ? view_run(v, p ? h_get(p, K_REC) : NULL) : ERROR_INVALID_HANDLE; }
EX UINT WINAPI MsiViewClose(MSIHANDLE h) { view *v = h_get(h, K_VIEW); if (!v) return ERROR_INVALID_HANDLE; v->nres = v->at = 0; return 0; }
EX UINT WINAPI MsiViewFetch(MSIHANDLE h, MSIHANDLE *o)
{
    view *v = h_get(h, K_VIEW);
    if (!v) return ERROR_INVALID_HANDLE;
    if (!o) return ERROR_INVALID_PARAMETER;
    *o = 0;
    if (v->at >= v->nres) return ERROR_NO_MORE_ITEMS;
    rec *r = rec_new(v->nc); const uint32_t *x = v->res[v->at++];
    for (int i = 0; i < v->nc; i++) {
        db_table *t = v->t[v->ct[i]]; const int c = v->cc[i];
        if (x[v->ct[i]] >= t->nr) continue;
        const uint32_t *row = t->v + (size_t)x[v->ct[i]] * (size_t)t->nc;
        if (DB_ISBIN(t->c[c])) { if (row[c]) { WCHAR *k = wd(L""); for (int j = 0; j < t->nc; j++) if (t->c[j].type & DB_KEY) { WCHAR num[16]; swprintf(num, 16, L"%d", (int)row[j]); wset(&k, wfmt(L"%s%s%s", k, k[0] ? L"." : L"", DB_ISSTR(t->c[j]) ? w_str(v->db, row[j]) : num)); } r->f[i + 1].b = w_binary(v->db, v->tn[v->ct[i]], k, &r->f[i + 1].n); if (r->f[i + 1].b) r->f[i + 1].t = F_BIN; free(k); } }
        else if (DB_ISSTR(t->c[c])) rec_str(r, i + 1, w_str(v->db, row[c])); else rec_int(r, i + 1, (int)row[c]);
    }
    *o = h_new(&r->o);
    return 0;
}
EX UINT WINAPI MsiViewModify(MSIHANDLE h, int mode, MSIHANDLE hr)
{
    view *v = h_get(h, K_VIEW); rec *r = h_get(hr, K_REC);
    if (!v || !r) return ERROR_INVALID_HANDLE;
    if (mode == 0 || mode == -1) return 0;                    /* REFRESH, SEEK: the rows are read live */
    if (v->kind != 's' || v->nt != 1) return ERROR_INVALID_DATA;
    db_table *t = v->t[0]; uint32_t *row;
    if (mode == 1 || mode == 7 || mode == 3) {                 /* INSERT, INSERT_TEMPORARY, ASSIGN */
        if (!(row = db_newrow(t))) return ERROR_OUTOFMEMORY;
    } else if ((mode == 2 || mode == 4 || mode == 6) && v->at && v->res[v->at - 1][0] < t->nr) row = t->v + (size_t)v->res[v->at - 1][0] * (size_t)t->nc;       /* UPDATE, REPLACE, DELETE: the row fetched last */
    else return ERROR_FUNCTION_FAILED;
    if (mode == 6) { const uint32_t i = v->res[v->at - 1][0]; memmove(row, row + t->nc, sizeof(uint32_t) * (size_t)(t->nr - i - 1) * (size_t)t->nc); t->nr--; for (uint32_t k = 0; k < v->nres; k++) if (v->res[k][0] > i) v->res[k][0]--; return 0; }
    for (int i = 0; i < v->nc && i < r->n; i++) { const field *f = &r->f[i + 1]; val x = { f->t == F_STR, f->t == F_INT ? f->i : (int)MSI_NULL, f->t == F_STR ? f->s : L"", NULL }; put(v, t, row, v->cc[i], x); }
    return 0;
}
EX UINT WINAPI MsiViewGetColumnInfo(MSIHANDLE h, int what, MSIHANDLE *o)
{
    view *v = h_get(h, K_VIEW);
    if (!v || !o) return ERROR_INVALID_HANDLE;
    rec *r = rec_new(v->nc); WCHAR s[16];
    for (int i = 0; i < v->nc; i++) { const db_col *c = &v->t[v->ct[i]]->c[v->cc[i]]; if (!what) rec_str(r, i + 1, w_str(v->db, c->name)); else { const int nul = (c->type & 0x1000) != 0; swprintf(s, 16, L"%c%d", DB_ISBIN(*c) ? (nul ? 'V' : 'v') : DB_ISSTR(*c) ? (c->type & 0x200 ? (nul ? 'L' : 'l') : nul ? 'S' : 's') : nul ? 'I' : 'i', c->type & 0xFF); rec_str(r, i + 1, s); } }
    *o = h_new(&r->o);
    return 0;
}
EX UINT WINAPI MsiOpenDatabaseW(const WCHAR *path, const WCHAR *mode, MSIHANDLE *o)
{
    if (!path || !o) return ERROR_INVALID_PARAMETER;
    *o = 0;
    if ((ULONG_PTR)mode > 2) return ERROR_CALL_NOT_IMPLEMENTED;                       /* MSIDBOPEN_CREATE...: databases are not written */
    UINT e; wdb *w = wdb_open(path, &e);
    if (!w) return e == ERROR_INSTALL_PACKAGE_OPEN_FAILED ? ERROR_OPEN_FAILED : e;
    *o = h_new(&w->o);
    return 0;
}
EX UINT WINAPI MsiOpenDatabaseA(const char *p, const char *m, MSIHANDLE *o) { WCHAR *w = a2wd(p); const UINT r = MsiOpenDatabaseW(w, (const WCHAR *)m, o); free(w); return r; }
EX UINT WINAPI MsiDatabaseCommit(MSIHANDLE h) { return any_db(h) ? ERROR_ACCESS_DENIED : ERROR_INVALID_HANDLE; }
EX int WINAPI MsiGetDatabaseState(MSIHANDLE h) { return any_db(h) ? 0 : -1; }            /* MSIDBSTATE_READ */
EX int WINAPI MsiDatabaseIsTablePersistentW(MSIHANDLE h, const WCHAR *t) { wdb *w = any_db(h); if (!w || !t) return -1; char *a = w2ad(t, CP_UTF8); const int r = db_get(&w->d, a) ? 1 : 2; free(a); return r; }
EX int WINAPI MsiDatabaseIsTablePersistentA(MSIHANDLE h, const char *t) { wdb *w = any_db(h); return !w || !t ? -1 : db_get(&w->d, t) ? 1 : 2; }
EX UINT WINAPI MsiDatabaseGetPrimaryKeysW(MSIHANDLE h, const WCHAR *tn, MSIHANDLE *o)
{
    wdb *w = any_db(h); if (!w) return ERROR_INVALID_HANDLE; if (!tn || !o) return ERROR_INVALID_PARAMETER;
    char *a = w2ad(tn, CP_UTF8); db_table *t = db_get(&w->d, a); free(a); if (!t) return ERROR_INVALID_TABLE;
    int n = 0; for (int i = 0; i < t->nc; i++) n += (t->c[i].type & DB_KEY) != 0;
    rec *r = rec_new(n); rec_str(r, 0, tn); n = 0; for (int i = 0; i < t->nc; i++) if (t->c[i].type & DB_KEY) rec_str(r, ++n, w_str(w, t->c[i].name));
    *o = h_new(&r->o);
    return 0;
}
/* ---- summary information handles: the database itself ---- */
typedef struct { obj o; wdb *w; } sum;
static void sum_kill(obj *o) { o_drop(((sum *)o)->w); }
EX UINT WINAPI MsiGetSummaryInformationW(MSIHANDLE h, const WCHAR *path, UINT n, MSIHANDLE *o)
{
    if (!o) return ERROR_INVALID_PARAMETER;
    *o = 0; if (n) return ERROR_CALL_NOT_IMPLEMENTED;
    wdb *w; UINT e;
    if (h) { if (!(w = any_db(h))) return ERROR_INVALID_HANDLE; o_ref(w); } else if (!path || !(w = wdb_open(path, &e))) return ERROR_INSTALL_PACKAGE_INVALID;
    sum *s = calloc(1, sizeof *s); if (!s) abort(); s->o.kind = K_SUM; s->o.refs = 1; s->o.kill = sum_kill; s->w = w; *o = h_new(&s->o);
    return 0;
}
EX UINT WINAPI MsiGetSummaryInformationA(MSIHANDLE h, const char *p, UINT n, MSIHANDLE *o) { WCHAR *w = p ? a2wd(p) : NULL; const UINT r = MsiGetSummaryInformationW(h, w, n, o); free(w); return r; }
EX UINT WINAPI MsiSummaryInfoGetPropertyCount(MSIHANDLE h, UINT *n) { sum *s = h_get(h, K_SUM); if (!s) return ERROR_INVALID_HANDLE; UINT c = 0; for (int i = 1; i < 20; i++) { uint8_t *b; uint64_t l; if (sum_at(s->w, i, &b, &l)) c++; free(b); } if (n) *n = c; return 0; }
static UINT sum_get(MSIHANDLE h, UINT id, UINT *type, INT *i, FILETIME *ft, WCHAR **str)
{
    sum *s = h_get(h, K_SUM); uint8_t *b; uint64_t l;
    *str = NULL;
    if (!s) return ERROR_INVALID_HANDLE;
    const uint8_t *p = sum_at(s->w, (int)id, &b, &l); const UINT t = p ? cfb32(p) : 0;
    if (type) *type = t;
    if (t == 64 && ft && l >= 12) memcpy(ft, p + 4, 8);
    if ((t == 2 || t == 3) && i) *i = sum_int(s->w, (int)id, 0);
    free(b); *str = t == 30 ? sum_str(s->w, (int)id) : NULL;
    return 0;
}
EX UINT WINAPI MsiSummaryInfoGetPropertyW(MSIHANDLE h, UINT id, UINT *t, INT *i, FILETIME *ft, WCHAR *o, DWORD *n) { WCHAR *s; UINT r = sum_get(h, id, t, i, ft, &s); if (!r && s) r = outw(s, o, n); free(s); return r; }
EX UINT WINAPI MsiSummaryInfoGetPropertyA(MSIHANDLE h, UINT id, UINT *t, INT *i, FILETIME *ft, char *o, DWORD *n) { WCHAR *s; UINT r = sum_get(h, id, t, i, ft, &s); if (!r && s) r = outa(s, o, n); free(s); return r; }
