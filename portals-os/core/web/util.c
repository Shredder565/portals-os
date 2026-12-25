/*
 * util.c - memory with a limit, arenas, string buffers, UTF-8/UTF-16, names
 * by number (see wint.h).
 */
#include "wint.h"

#define MEM_MAGIC 0x5057454257454250ull
void mem_die(Mem *m)
{
    if (!m->armed) abort();                    /* only outside of any entry point: a bug, never page content */
    m->armed = 0;
    __builtin_longjmp(m->jb, 1);
}
void *wa(Mem *m, size_t n)
{
    if (n > m->limit || m->used + n > m->limit) mem_die(m);
    MemH *h = calloc(1, n + sizeof *h);
    if (!h) mem_die(m);
    h->size = n; h->magic = MEM_MAGIC;
    h->next = m->head.next; h->prev = &m->head;
    if (h->next) h->next->prev = h;
    m->head.next = h;
    m->used += n + sizeof *h;
    return h + 1;
}
void *wan(Mem *m, size_t n, size_t each) { if (each && n > ((size_t)1 << 40) / each) mem_die(m); return wa(m, n * each); }
void *wr(Mem *m, void *p, size_t n)
{
    if (!p) return wa(m, n);
    MemH *h = (MemH *)p - 1;
    if (n > h->size && (n > m->limit || m->used + (n - h->size) > m->limit)) mem_die(m);
    size_t old = h->size;
    MemH *prev = h->prev, *next = h->next;
    MemH *nh = realloc(h, n + sizeof *h);
    if (!nh) mem_die(m);
    nh->size = n;
    prev->next = nh;
    if (next) next->prev = nh;
    m->used += n; m->used -= old;
    if (n > old) memset((char *)(nh + 1) + old, 0, n - old);
    return nh + 1;
}
void wf(Mem *m, void *p)
{
    if (!p) return;
    MemH *h = (MemH *)p - 1;
    if (h->magic != MEM_MAGIC) abort();
    h->magic = 0;
    h->prev->next = h->next;
    if (h->next) h->next->prev = h->prev;
    m->used -= h->size + sizeof *h;
    free(h);
}
void mem_free_all(Mem *m)
{
    for (MemH *h = m->head.next, *n; h; h = n) { n = h->next; free(h); }
    m->head.next = NULL; m->used = 0;
}

void *aa(Arena *a, size_t n)
{
    n = (n + 15) & ~(size_t)15;
    Chunk *c = a->c;
    if (!c || c->size - c->at < n) {
        size_t sz = c ? 65536 - 64 : 4096 - 64;
        if (sz < n) sz = n;
        c = wa(a->m, sizeof *c + 16 + sz);
        c->size = sz;
        if (a->c && n > 16384) { c->next = a->c->next; a->c->next = c; c->at = n; a->total += n; return (void *)(((uintptr_t)(c + 1) + 15) & ~(uintptr_t)15); }   /* a big one: the current chunk stays */
        c->next = a->c; a->c = c;
    }
    void *p = (void *)((((uintptr_t)(c + 1) + 15) & ~(uintptr_t)15) + c->at);
    c->at += n; a->total += n;
    return p;
}
char *astr(Arena *a, const char *s, int n) { char *p = aa(a, (size_t)n + 1); memcpy(p, s, (size_t)n); p[n] = 0; return p; }
void arena_free(Arena *a) { for (Chunk *c = a->c, *n; c; c = n) { n = c->next; wf(a->m, c); } a->c = NULL; a->total = 0; }

/* ---- string buffers ----------------------------------------------------------- */
static void broom(Buf *b, int n)
{
    if (n < 0 || b->n > (1 << 29) - n) mem_die(b->m);
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 3 / 2 + 32; b->p = wr(b->m, b->p, (size_t)b->cap); }
}
void bput(Buf *b, const void *s, int n) { if (n <= 0) return; broom(b, n); memcpy(b->p + b->n, s, (size_t)n); b->n += n; }
void bstr(Buf *b, const char *s) { bput(b, s, (int)strlen(s)); }
void bch(Buf *b, int c) { broom(b, 1); b->p[b->n++] = (char)c; }
void bfmt(Buf *b, const char *f, ...)
{
    char t[512];
    va_list ap;
    va_start(ap, f);
    int n = vsnprintf(t, sizeof t, f, ap);
    va_end(ap);
    if (n < 0) n = 0;
    bput(b, t, n < (int)sizeof t ? n : (int)sizeof t - 1);
}
int utf8_put(char *o, u32 c)
{
    if (c < 0x80) { o[0] = (char)c; return 1; }
    if (c < 0x800) { o[0] = (char)(0xC0 | c >> 6); o[1] = (char)(0x80 | (c & 63)); return 2; }
    if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
    if (c < 0x10000) { o[0] = (char)(0xE0 | c >> 12); o[1] = (char)(0x80 | (c >> 6 & 63)); o[2] = (char)(0x80 | (c & 63)); return 3; }
    if (c > 0x10FFFF) { return utf8_put(o, 0xFFFD); }
    o[0] = (char)(0xF0 | c >> 18); o[1] = (char)(0x80 | (c >> 12 & 63)); o[2] = (char)(0x80 | (c >> 6 & 63)); o[3] = (char)(0x80 | (c & 63));
    return 4;
}
void butf(Buf *b, u32 cp) { char t[4]; bput(b, t, utf8_put(t, cp)); }
char *bdone(Buf *b) { broom(b, 0); b->p[b->n] = 0; return b->p; }
char *wdupn(Mem *m, const char *s, int n) { char *p = wa(m, (size_t)n + 1); if (n) memcpy(p, s, (size_t)n); return p; }
char *wdup(Mem *m, const char *s) { return wdupn(m, s, (int)strlen(s)); }

int utf8_next(const char *s, int n, int *i)
{
    const u8 *p = (const u8 *)s;
    int k = *i, c = p[k++];
    if (c < 0x80) { *i = k; return c; }
    int need = c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 0;
    if (!need) { *i = k; return 0xFFFD; }
    int v = c & (0x3F >> need), left = need;
    while (left && k < n && (p[k] & 0xC0) == 0x80) { v = v << 6 | (p[k++] & 0x3F); left--; }
    *i = k;
    if (left || (need == 2 && v < 0x800) || (need == 3 && v < 0x10000) || v > 0x10FFFF || (v >= 0xD800 && v < 0xE000)) return 0xFFFD;
    return v;
}
u16 *to_utf16(Mem *m, const char *s, int n, int *out)
{
    u16 *w = wa(m, ((size_t)n + 1) * 2);
    int k = 0;
    for (int i = 0; i < n; ) {
        int c = utf8_next(s, n, &i);
        if (c >= 0x10000) { c -= 0x10000; w[k++] = (u16)(0xD800 + (c >> 10)); w[k++] = (u16)(0xDC00 + (c & 1023)); }
        else w[k++] = (u16)c;
    }
    w[k] = 0;
    if (out) *out = k;
    return w;
}
char *from_utf16(Mem *m, const u16 *s, int n, int *out)
{
    size_t need = 1;
    for (int i = 0; i < n; i++) need += s[i] < 0x80 ? 1 : s[i] < 0x800 ? 2 : 3;
    char *o = wa(m, need + 1);
    int k = 0;
    for (int i = 0; i < n; i++) {
        u32 c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00u);
        k += utf8_put(o + k, c);
    }
    o[k] = 0;
    if (out) *out = k;
    return o;
}

/* ---- small text helpers ------------------------------------------------------------ */
int ieq(const char *a, const char *b) { while (*a && lower((u8)*a) == lower((u8)*b)) { a++; b++; } return !*a && !*b; }
int ieqn(const char *a, const char *b, int n) { for (int i = 0; i < n; i++) { if (lower((u8)a[i]) != lower((u8)b[i])) return 0; if (!a[i]) return 1; } return 1; }
int istarts(const char *s, const char *pre) { while (*pre) if (lower((u8)*s++) != lower((u8)*pre++)) return 0; return 1; }
const char *istrstr(const char *s, const char *w) { for (; *s; s++) if (istarts(s, w)) return s; return NULL; }
double parse_double(const char *s, const char **end)
{
    const char *p = s;
    int neg = 0, any = 0, ex = 0, digs = 0;
    double v = 0;
    if (*p == '+' || *p == '-') neg = *p++ == '-';
    for (; *p >= '0' && *p <= '9'; p++, any = 1) { if (digs < 18) { v = v * 10 + (*p - '0'); if (v > 0) digs++; } else ex++; }
    if (*p == '.' && p[1] >= '0' && p[1] <= '9') for (p++; *p >= '0' && *p <= '9'; p++, any = 1) if (digs < 18) { v = v * 10 + (*p - '0'); if (v > 0) digs++; ex--; }
    if (!any) { if (end) *end = s; return 0; }
    if ((*p == 'e' || *p == 'E') && ((p[1] >= '0' && p[1] <= '9') || ((p[1] == '+' || p[1] == '-') && p[2] >= '0' && p[2] <= '9'))) {
        const char *q = p + 1;
        int en = 0, e = 0;
        if (*q == '+' || *q == '-') en = *q++ == '-';
        for (; *q >= '0' && *q <= '9'; q++) if (e < 10000) e = e * 10 + (*q - '0');
        ex += en ? -e : e;
        p = q;
    }
    if (end) *end = p;
    if (ex) v = ex < -340 ? 0 : v * pow(10, ex > 400 ? 400 : ex);
    return neg ? -v : v;
}
u32 hash_bytes(const void *p, int n) { const u8 *s = p; u32 h = 2166136261u; for (int i = 0; i < n; i++) h = (h ^ s[i]) * 16777619u; return h ^ h >> 15; }
char *base64_decode(Mem *m, const char *s, int n, int *out)
{
    char *o = wa(m, (size_t)n * 3 / 4 + 4);
    u32 v = 0;
    int bits = 0, k = 0;
    for (int i = 0; i < n; i++) {
        int c = (u8)s[i], d = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' || c == '-' ? 62 : c == '/' || c == '_' ? 63 : is_ws(c) ? -2 : c == '=' ? -3 : -1;
        if (d == -2) continue;
        if (d == -3) break;
        if (d < 0) { wf(m, o); *out = -1; return NULL; }
        v = v << 6 | (u32)d; bits += 6;
        if (bits >= 8) { bits -= 8; o[k++] = (char)(v >> bits); }
    }
    *out = k;
    return o;
}

/* ---- names ----------------------------------------------------------------------------- */
static void names_put(Names *t, int id)
{
    const char *s = t->s[id];
    u32 h = hash_bytes(s, (int)strlen(s)) & (u32)(t->hcap - 1);
    while (t->hash[h]) h = (h + 1) & (u32)(t->hcap - 1);
    t->hash[h] = id;
}
static int names_add(Names *t, const char *s, int n)
{
    GROW(t->m, t->s, t->n, t->cap);
    t->s[t->n] = wdupn(t->m, s, n);
    int id = t->n++;
    if (t->n * 2 > t->hcap) {
        wf(t->m, t->hash);
        t->hcap = t->hcap ? t->hcap * 2 : 2048;
        t->hash = wan(t->m, (size_t)t->hcap, sizeof(int));
        for (int i = 1; i < t->n; i++) names_put(t, i);
    } else names_put(t, id);
    return id;
}
void names_init(Names *t, Mem *m)
{
    static const char *const known[] = { "",
#define X(n) #n,
#define Y(n, s) s,
#include "names.h"
#undef X
#undef Y
    };
    t->m = m;
    t->hcap = 2048;
    t->hash = wan(m, (size_t)t->hcap, sizeof(int));
    t->cap = 1024;
    t->s = wan(m, (size_t)t->cap, sizeof(char *));
    t->s[0] = wdup(m, "");
    t->n = 1;
    for (int i = 1; i < COUNT(known); i++) names_add(t, known[i], (int)strlen(known[i]));
}
int name_find(Names *t, const char *s, int n)
{
    if (n <= 0) return 0;
    u32 h = hash_bytes(s, n) & (u32)(t->hcap - 1);
    for (int id; (id = t->hash[h]) != 0; h = (h + 1) & (u32)(t->hcap - 1)) if (!strncmp(t->s[id], s, (size_t)n) && !t->s[id][n]) return id;
    return 0;
}
int name_of(Names *t, const char *s, int n)
{
    if (n <= 0) return 0;
    if (memchr(s, 0, (size_t)n)) n = (int)strlen(s);
    if (n > 4096) n = 4096;
    int id = name_find(t, s, n);
    return id ? id : n > 0 ? names_add(t, s, n) : 0;
}
