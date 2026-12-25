/* http2.c - see http2.h. Everything the server sends is checked here: what breaks the protocol ends the connection, what is
 * wrong in one answer ends that stream. Limits: header blocks 256 KB in at most 64 frames, 64 KB of fields, 10000 frames
 * in a row that carry nothing. */
#include "http2.h"
#include "hpacktab.inc"

/* ---- HPACK ---- */
void hpack_init(hpack_table *t) { memset(t, 0, sizeof *t); t->max = t->limit = 4096; }
static void evict(hpack_table *t, size_t room)
{
    while (t->n && t->size + room > t->max) {
        int i = (t->at + t->n - 1) & 127;
        t->size -= t->e[i].size;
        tls_free(t->e[i].name);                                      /* (name and value are one piece) */
        t->n--;
    }
}
void hpack_free(hpack_table *t) { t->max = 0; evict(t, 0); }
static int table_add(hpack_table *t, const char *name, size_t nn, const char *value, size_t vn)
{
    size_t need = nn + vn + 32;
    char *p = need <= t->max ? tls_alloc(nn + vn + 2) : NULL;        /* (first: name may be of an entry that goes) */
    if (p) { memcpy(p, name, nn); p[nn] = 0; memcpy(p + nn + 1, value, vn); p[nn + 1 + vn] = 0; }
    evict(t, need);
    if (need > t->max) return 0;                                     /* too large: the table is empty now, not an error */
    if (!p) return -1;
    t->at = (t->at + 127) & 127;                                     /* (4096 / 32 = 128 entries at most) */
    t->e[t->at].name = p; t->e[t->at].value = p + nn + 1; t->e[t->at].size = need;
    t->n++; t->size += need;
    return 0;
}
/* an integer with a prefix of `bits`; -1: cut off or absurdly large */
static s64 hp_int(const u8 **p, const u8 *e, int bits)
{
    u32 m = (1u << bits) - 1, v = *(*p)++ & m;
    if (v < m) return v;
    for (int sh = 0; *p < e && sh <= 21; sh += 7) { u8 b = *(*p)++; v += (u32)(b & 127) << sh; if (!(b & 128)) return v; }
    return -1;
}
int hpack_huffman(const u8 *p, size_t n, char *out, size_t max)
{
    /* canonical code: for each length its first code and where its symbols are in the list sorted by length */
    static u32 first[32]; static u16 count[32], start[32], sym[257];
    static volatile int ready;
    if (!ready) {                                                    /* (two threads at once write the same values) */
        u32 code = 0; u16 at = 0;
        for (int l = 5; l <= 30; l++) {
            u16 c = 0;
            start[l] = at;
            for (int s = 0; s < 257; s++) if (hp_bits[s] == l) { sym[at++] = (u16)s; c++; }
            count[l] = c; first[l] = code; code = (code + c) << 1;
        }
        __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    }
    u32 code = 0;
    int len = 0, ones = 1;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) for (int b = 7; b >= 0; b--) {
        int bit = p[i] >> b & 1;
        code = code << 1 | (u32)bit; len++; ones &= bit;
        if (len > 30) return -1;
        if (len >= 5 && code - first[len] < count[len] && code >= first[len]) {
            u16 s = sym[start[len] + (code - first[len])];
            if (s == 256 || k >= max) return -1;
            out[k++] = (char)s;
            code = 0; len = 0; ones = 1;
        }
    }
    return len > 7 || !ones ? -1 : (int)k;                           /* the rest must be the beginning of the end sign, all ones */
}
static int hp_string(const u8 **p, const u8 *e, char *buf, size_t max, size_t *n)
{
    if (*p >= e) return -1;
    int huff = **p >> 7;
    s64 l = hp_int(p, e, 7);
    if (l < 0 || l > e - *p) return -1;
    if (huff) { int k = hpack_huffman(*p, (size_t)l, buf, max); if (k < 0) return -1; *n = (size_t)k; }
    else { if ((size_t)l > max) return -1; memcpy(buf, *p, (size_t)l); *n = (size_t)l; }
    *p += l;
    return 0;
}
#define FIELD_MAX 65536
static int hp_lookup(hpack_table *t, s64 i, const char **name, const char **value)
{
    if (i < 1) return -1;
    if (i <= 61) { *name = hp_static[i - 1].name; *value = hp_static[i - 1].value; return 0; }
    if (i - 62 >= t->n) return -1;
    int k = (t->at + (int)(i - 62)) & 127;
    *name = t->e[k].name; *value = t->e[k].value;
    return 0;
}
int hpack_decode(hpack_table *t, const u8 *p, size_t n, int (*field)(void *, const char *, size_t, const char *, size_t), void *ctx)
{
    const u8 *e = p + n;
    const char *nm, *vl;
    char *nb = tls_alloc(FIELD_MAX * 2), *vb = nb + FIELD_MAX;
    int bad = !nb, begun = 0;
    while (!bad && p < e) {
        size_t nn, vn;
        u8 b = *p;
        if (b & 0x80) {                                              /* a field of the tables */
            bad = hp_lookup(t, hp_int(&p, e, 7), &nm, &vl);
            if (!bad) bad = field(ctx, nm, strlen(nm), vl, strlen(vl));
            begun = 1;
            continue;
        }
        if ((b & 0xE0) == 0x20) {                                    /* a new size of the table: only at the beginning */
            s64 s = hp_int(&p, e, 5);
            if (begun || s < 0 || (size_t)s > t->limit) { bad = 1; break; }
            t->max = (size_t)s;
            evict(t, 0);
            continue;
        }
        begun = 1;
        int keep = b & 0x40;                                         /* literal, with (01), without (0000) or never (0001) indexing */
        s64 i = hp_int(&p, e, keep ? 6 : 4);
        if (i < 0) { bad = 1; break; }
        if (i) { if (hp_lookup(t, i, &nm, &vl)) { bad = 1; break; } nn = strlen(nm); if (nn > FIELD_MAX) { bad = 1; break; } memcpy(nb, nm, nn); }
        else if (hp_string(&p, e, nb, FIELD_MAX, &nn)) { bad = 1; break; }
        if (hp_string(&p, e, vb, FIELD_MAX, &vn)) { bad = 1; break; }
        if (memchr(nb, 0, nn) || memchr(vb, 0, vn)) { bad = 1; break; }      /* (a NUL is never allowed, and our strings end with one) */
        if (keep && table_add(t, nb, nn, vb, vn)) { bad = 1; break; }
        bad = field(ctx, nb, nn, vb, vn);
    }
    tls_free(nb);
    return bad ? -1 : 0;
}

/* ---- the connection ---- */
enum { F_DATA, F_HEADERS, F_PRIORITY, F_RST, F_SETTINGS, F_PUSH, F_PING, F_GOAWAY, F_WINDOW, F_CONT };
enum { NO_ERROR, PROTOCOL_ERROR, INTERNAL_ERROR, FLOW_CONTROL_ERROR, SETTINGS_TIMEOUT, STREAM_CLOSED, FRAME_SIZE_ERROR, REFUSED_STREAM, CANCEL, COMPRESSION_ERROR, CONNECT_ERROR, ENHANCE_YOUR_CALM };
#define OUR_WINDOW (256 * 1024)                                      /* what a stream may send before we have read it */
#define CONN_WINDOW (1024 * 1024)
#define MAX_FRAME 16384
#define HEAD_MAX (256 * 1024)
struct h2stream {
    h2stream *next;
    h2conn *h;
    u32 id;
    s64 window;                                                      /* we may send */
    u32 taken;                                                       /* read by the program and not yet given back */
    s64 owed;                                                        /* the server may still send */
    char *head; size_t head_n;                                       /* the answer's lines */
    int status, have_head, bad_head, ended, sent_all, gone;          /* gone: the program is done with it */
    int error;                                                       /* HTTP_E_* */
    s64 expect, got;                                                 /* content-length, -1 */
    int head_only;
    u8 *q; size_t q_off, q_n, q_cap;                                 /* body, not yet read */
};
struct h2conn {
    h2_io io;
    hsync lock, wlock;
    int reading, dead;                                               /* dead: HTTP_E_*, nothing works any more */
    u32 next_id, last_ok;                                            /* last_ok: the last stream the server will answer (GOAWAY) */
    int leaving, settled;
    s64 window; u32 peer_window, peer_frame, peer_streams;
    u32 taken; s64 owed;
    int idle_frames;
    h2stream *list; int open;
    hpack_table table;
    u8 *block; size_t block_n; u32 block_id; int block_frames, block_end;        /* a header block that is not complete */
    u8 ctl[128]; size_t ctl_n;
    u8 in[9 + MAX_FRAME];
};

static void put24(u8 *p, u32 v) { p[0] = (u8)(v >> 16); p[1] = (u8)(v >> 8); p[2] = (u8)v; }
/* one frame (wlock is taken here); n <= 16384 */
static int frame(h2conn *h, int type, int flags, u32 id, const void *p, size_t n)
{
    u8 b[9 + 64];
    put24(b, (u32)n); b[3] = (u8)type; b[4] = (u8)flags; st32be(b + 5, id);
    if (n <= 64) { if (n) memcpy(b + 9, p, n); return h->io.send(h->io.ctx, b, 9 + n); }
    int r = h->io.send(h->io.ctx, b, 9);
    return r ? r : h->io.send(h->io.ctx, p, n);
}
static int send_frame(h2conn *h, int type, int flags, u32 id, const void *p, size_t n)
{
    sync_lock(&h->wlock);
    int r = frame(h, type, flags, id, p, n);
    sync_unlock(&h->wlock);
    return r;
}
static void send_u32(h2conn *h, int type, u32 id, u32 v) { u8 b[4]; st32be(b, v); send_frame(h, type, 0, id, b, 4); }
/* answers to what came in are made with the lock held, and sent (flush) when it is not: wlock is always taken first */
static void queue(h2conn *h, int type, int flags, u32 id, const void *p, size_t n)
{
    u8 *b = h->ctl + h->ctl_n;
    if (h->ctl_n + 9 + n > sizeof h->ctl) return;                    /* (a frame causes one or two, and they go out before the next one is read) */
    put24(b, (u32)n); b[3] = (u8)type; b[4] = (u8)flags; st32be(b + 5, id);
    if (n) memcpy(b + 9, p, n);
    h->ctl_n += 9 + n;
}
static void queue_u32(h2conn *h, int type, u32 id, u32 v) { u8 b[4]; st32be(b, v); queue(h, type, 0, id, b, 4); }
static void flush(h2conn *h)
{
    u8 b[sizeof h->ctl];
    sync_lock(&h->wlock);
    sync_lock(&h->lock);
    size_t n = h->ctl_n;
    memcpy(b, h->ctl, n); h->ctl_n = 0;
    sync_unlock(&h->lock);
    if (n) h->io.send(h->io.ctx, b, n);
    sync_unlock(&h->wlock);
}

h2conn *h2_open(const h2_io *io)
{
    h2conn *h = tls_alloc(sizeof *h);
    if (!h) return NULL;
    memset(h, 0, sizeof *h);
    h->io = *io;
    h->next_id = 1; h->last_ok = 0x7FFFFFFF;
    h->window = 65535; h->peer_window = 65535; h->peer_frame = MAX_FRAME; h->peer_streams = 100; h->owed = CONN_WINDOW;
    hpack_init(&h->table);
    static const char magic[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    u8 b[24 + 9 + 18 + 13], *p = b + 24;
    memcpy(b, magic, 24);
    put24(p, 18); p[3] = F_SETTINGS; p[4] = 0; st32be(p + 5, 0); p += 9;
    static const u32 set[3][2] = { { 2, 0 }, { 4, OUR_WINDOW }, { 6, FIELD_MAX } };      /* no push, the window, the size of header lists */
    for (int i = 0; i < 3; i++) { p[0] = 0; p[1] = (u8)set[i][0]; st32be(p + 2, set[i][1]); p += 6; }
    put24(p, 4); p[3] = F_WINDOW; p[4] = 0; st32be(p + 5, 0); st32be(p + 9, CONN_WINDOW - 65535);
    if (h->io.send(h->io.ctx, b, sizeof b)) h->dead = HTTP_E_SEND;
    return h;
}
static void stream_free(h2stream *s) { tls_free(s->q); tls_free(s->head); tls_free(s); }
void h2_free(h2conn *h)
{
    if (!h) return;
    if (!h->dead) { u8 b[8] = { 0 }; send_frame(h, F_GOAWAY, 0, 0, b, 8); }
    for (h2stream *s = h->list, *n; s; s = n) { n = s->next; stream_free(s); }
    hpack_free(&h->table);
    tls_free(h->block);
    tls_free(h);
}
static h2stream *find(h2conn *h, u32 id) { for (h2stream *s = h->list; s; s = s->next) if (s->id == id) return s; return NULL; }
static int fatal(h2conn *h, u32 code)                                /* the server broke the rules: say so, and that was it */
{
    u8 b[8];
    if (!h->dead) { h->dead = HTTP_E_PROTOCOL; st32be(b, 0); st32be(b + 4, code); queue(h, F_GOAWAY, 0, 0, b, 8); }
    return -1;
}
static void end_stream(h2stream *s, int error, int tell, u32 code)
{
    if (s->ended) return;
    s->ended = 1; s->error = s->error ? s->error : error;
    if (tell) queue_u32(s->h, F_RST, s->id, code);
}

/* ---- what comes in (lock held) ---- */
typedef struct { h2stream *s; int regular, trailers; size_t total; } hctx;
static int on_field(void *ctx, const char *n, size_t nn, const char *v, size_t vn)
{
    hctx *x = ctx;
    h2stream *s = x->s;
    x->total += nn + vn + 32;
    if (!s || s->bad_head || x->trailers) return 0;                  /* (decoded all the same: the table must stay right) */
    if (x->total > FIELD_MAX) { s->bad_head = 1; return 0; }
    if (nn && n[0] == ':') {
        if (x->regular || s->status || nn != 7 || memcmp(n, ":status", 7) || vn != 3 || v[0] < '1' || v[0] > '9' || v[1] < '0' || v[1] > '9' || v[2] < '0' || v[2] > '9') { s->bad_head = 1; return 0; }
        s->status = (v[0] - '0') * 100 + (v[1] - '0') * 10 + v[2] - '0';
        char l[32];
        int k = fmt_snprintf(l, sizeof l, "HTTP/2.0 %d \r\n", s->status);
        if (!(s->head = tls_realloc(s->head, (size_t)k + 1))) return -1;
        memcpy(s->head, l, (size_t)k); s->head_n = (size_t)k;
        return 0;
    }
    x->regular = 1;
    if (!s->status || !nn) { s->bad_head = 1; return 0; }
    for (size_t i = 0; i < nn; i++) if ((u8)n[i] <= 32 || (u8)n[i] >= 127 || (n[i] >= 'A' && n[i] <= 'Z') || n[i] == ':') { s->bad_head = 1; return 0; }
    for (size_t i = 0; i < vn; i++) if (v[i] == '\r' || v[i] == '\n') { s->bad_head = 1; return 0; }
    if ((nn == 10 && !memcmp(n, "connection", 10)) || (nn == 17 && !memcmp(n, "transfer-encoding", 17)) || (nn == 7 && !memcmp(n, "upgrade", 7)) || (nn == 10 && !memcmp(n, "keep-alive", 10))) { s->bad_head = 1; return 0; }
    if (nn == 14 && !memcmp(n, "content-length", 14)) {
        s64 l = 0;
        for (size_t i = 0; i < vn; i++) { if (v[i] < '0' || v[i] > '9' || l > (1ll << 50)) { s->bad_head = 1; return 0; } l = l * 10 + v[i] - '0'; }
        if (!vn || (s->expect >= 0 && s->expect != l)) { s->bad_head = 1; return 0; }
        s->expect = l;
    }
    char *p = tls_realloc(s->head, s->head_n + nn + vn + 5);
    if (!p) return -1;
    s->head = p; p += s->head_n;
    memcpy(p, n, nn); p += nn; *p++ = ':'; *p++ = ' '; memcpy(p, v, vn); p += vn; *p++ = '\r'; *p++ = '\n';
    s->head_n = (size_t)(p - s->head);
    return 0;
}
static void check_length(h2stream *s) { if (!s->head_only && s->status != 204 && s->status != 304 && s->expect >= 0 && s->got != s->expect && !s->error) s->error = HTTP_E_CLOSED; }
static int header_block(h2conn *h)
{
    h2stream *s = find(h, h->block_id);
    hctx x = { s && !s->ended ? s : NULL, 0, s && s->have_head, 0 };
    if (!s && (h->block_id >= h->next_id || !(h->block_id & 1))) return fatal(h, PROTOCOL_ERROR);
    int bad = hpack_decode(&h->table, h->block, h->block_n, on_field, &x);
    tls_free(h->block); h->block = NULL; h->block_n = 0; h->block_id = 0;
    if (bad) return fatal(h, COMPRESSION_ERROR);
    if (!x.s) return 0;
    if (x.trailers) { if (!h->block_end) { end_stream(s, HTTP_E_PROTOCOL, 1, PROTOCOL_ERROR); return 0; } }
    else if (s->bad_head || !s->status) { s->bad_head = 1; end_stream(s, HTTP_E_PROTOCOL, 1, PROTOCOL_ERROR); return 0; }
    else if (s->status < 200) {                                      /* 100, 103: the real one is to come */
        if (h->block_end || s->status == 101) { end_stream(s, HTTP_E_PROTOCOL, 1, PROTOCOL_ERROR); return 0; }
        s->status = 0; s->head_n = 0; s->expect = -1;
        return 0;
    } else {
        char *p = tls_realloc(s->head, s->head_n + 3);
        if (!p) return fatal(h, INTERNAL_ERROR);
        s->head = p; memcpy(p + s->head_n, "\r\n", 3);
        s->have_head = 1;
    }
    if (h->block_end) { check_length(s); s->ended = 1; }
    return 0;
}
static int block_add(h2conn *h, const u8 *p, size_t n, int flags)
{
    if (h->block_n + n > HEAD_MAX || ++h->block_frames > 64) return fatal(h, ENHANCE_YOUR_CALM);
    u8 *b = tls_realloc(h->block, h->block_n + n + 1);
    if (!b) return fatal(h, INTERNAL_ERROR);
    h->block = b; memcpy(b + h->block_n, p, n); h->block_n += n;
    return flags & 4 ? header_block(h) : 0;                          /* END_HEADERS */
}
static int unpad(const u8 **p, size_t *n, int flags) { if (!(flags & 8)) return 0; if (!*n || (size_t)**p + 1 > *n) return -1; size_t pad = **p; ++*p; *n -= 1 + pad; return 0; }
static int on_frame(h2conn *h, int type, int flags, u32 id, const u8 *p, size_t n)
{
    h2stream *s = id ? find(h, id) : NULL;
    size_t whole = n;
    if (h->block_id && (type != F_CONT || id != h->block_id)) return fatal(h, PROTOCOL_ERROR);
    if (!h->settled && type != F_SETTINGS) return fatal(h, PROTOCOL_ERROR);      /* its preface */
    if (type == F_DATA && n) h->idle_frames = 0; else if (++h->idle_frames > 10000) return fatal(h, ENHANCE_YOUR_CALM);
    int idle = id && !s && (id >= h->next_id || !(id & 1));          /* a stream nobody has opened */
    switch (type) {
    case F_DATA:
        if (!id || idle || unpad(&p, &n, flags)) return fatal(h, PROTOCOL_ERROR);
        if ((h->owed -= (s64)whole) < 0) return fatal(h, FLOW_CONTROL_ERROR);
        if (!s || s->ended || s->gone) {                             /* for one we gave up: only the connection's window counts */
            h->taken += (u32)whole;
        } else {
            if ((s->owed -= (s64)whole) < 0) { h->taken += (u32)whole; end_stream(s, HTTP_E_PROTOCOL, 1, FLOW_CONTROL_ERROR); break; }
            if (!s->have_head) { h->taken += (u32)whole; end_stream(s, HTTP_E_PROTOCOL, 1, PROTOCOL_ERROR); break; }
            s->taken += (u32)(whole - n); h->taken += (u32)(whole - n);
            if (s->q_off && s->q_off + s->q_n + n > s->q_cap) { memmove(s->q, s->q + s->q_off, s->q_n); s->q_off = 0; }
            if (s->q_n + n > s->q_cap) {
                size_t c = s->q_cap ? s->q_cap * 2 : 32768;
                while (c < s->q_n + n) c *= 2;
                u8 *q = tls_realloc(s->q, c);
                if (!q) return fatal(h, INTERNAL_ERROR);
                s->q = q; s->q_cap = c;
            }
            if (n) memcpy(s->q + s->q_off + s->q_n, p, n);
            s->q_n += n; s->got += (s64)n;
            if (s->expect >= 0 && s->got > s->expect) end_stream(s, HTTP_E_PROTOCOL, 1, PROTOCOL_ERROR);
            else if (flags & 1) { check_length(s); s->ended = 1; }
        }
        if (h->taken > CONN_WINDOW / 2) { u32 t = h->taken; h->taken = 0; h->owed += t; queue_u32(h, F_WINDOW, 0, t); }
        break;
    case F_HEADERS:
        if (!id || unpad(&p, &n, flags)) return fatal(h, PROTOCOL_ERROR);
        if (flags & 0x20) { if (n < 5) return fatal(h, FRAME_SIZE_ERROR); p += 5; n -= 5; }
        h->block_id = id; h->block_n = 0; h->block_frames = 0; h->block_end = flags & 1;
        return block_add(h, p, n, flags);
    case F_CONT:
        if (!h->block_id) return fatal(h, PROTOCOL_ERROR);
        return block_add(h, p, n, flags);
    case F_PRIORITY: if (!id) return fatal(h, PROTOCOL_ERROR); if (n != 5) return fatal(h, FRAME_SIZE_ERROR); break;
    case F_RST:
        if (n != 4) return fatal(h, FRAME_SIZE_ERROR);
        if (!id || idle) return fatal(h, PROTOCOL_ERROR);
        if (s && !s->ended) { u32 e = ld32be(p); s->ended = s->sent_all = 1; if (e != NO_ERROR || !s->have_head) s->error = e == REFUSED_STREAM ? HTTP_E_AGAIN : HTTP_E_CLOSED; }
        break;
    case F_SETTINGS:
        if (id) return fatal(h, PROTOCOL_ERROR);
        if (flags & 1) { if (n) return fatal(h, FRAME_SIZE_ERROR); if (!h->settled) return fatal(h, PROTOCOL_ERROR); break; }
        if (n % 6) return fatal(h, FRAME_SIZE_ERROR);
        for (; n; p += 6, n -= 6) {
            u32 k = (u32)p[0] << 8 | p[1], v = ld32be(p + 2);
            if (k == 2 && v > 0) return fatal(h, PROTOCOL_ERROR);    /* (a server cannot allow push) */
            if (k == 3) h->peer_streams = v;
            if (k == 4) {
                if (v > 0x7FFFFFFF) return fatal(h, FLOW_CONTROL_ERROR);
                for (h2stream *t = h->list; t; t = t->next) if ((t->window += (s64)v - h->peer_window) > 0x7FFFFFFF) return fatal(h, FLOW_CONTROL_ERROR);
                h->peer_window = v;
            }
            if (k == 5) { if (v < 16384 || v > 16777215) return fatal(h, PROTOCOL_ERROR); h->peer_frame = v; }
        }
        h->settled = 1;
        queue(h, F_SETTINGS, 1, 0, NULL, 0);
        break;
    case F_PUSH: return fatal(h, PROTOCOL_ERROR);
    case F_PING:
        if (id) return fatal(h, PROTOCOL_ERROR);
        if (n != 8) return fatal(h, FRAME_SIZE_ERROR);
        if (!(flags & 1)) queue(h, F_PING, 1, 0, p, 8);
        break;
    case F_GOAWAY:
        if (id) return fatal(h, PROTOCOL_ERROR);
        if (n < 8) return fatal(h, FRAME_SIZE_ERROR);
        h->leaving = 1; h->last_ok = ld32be(p) & 0x7FFFFFFF;
        for (h2stream *t = h->list; t; t = t->next) if (t->id > h->last_ok && !t->ended) { t->ended = 1; t->error = HTTP_E_AGAIN; }     /* it has not looked at these */
        break;
    case F_WINDOW: {
        if (n != 4) return fatal(h, FRAME_SIZE_ERROR);
        if (idle) return fatal(h, PROTOCOL_ERROR);
        u32 v = ld32be(p) & 0x7FFFFFFF;
        if (!id) { if (!v || (h->window += v) > 0x7FFFFFFF) return fatal(h, v ? FLOW_CONTROL_ERROR : PROTOCOL_ERROR); }
        else if (s && !s->ended) { if (!v || (s->window += v) > 0x7FFFFFFF) end_stream(s, HTTP_E_PROTOCOL, 1, v ? FLOW_CONTROL_ERROR : PROTOCOL_ERROR); }
        break;
    }
    }                                                                /* other types: ignored, as the RFC wants */
    return 0;
}

/* reads one frame. The lock is held at both ends and given back while waiting. */
static void read_frame(h2conn *h)
{
    h->reading = 1;
    sync_unlock(&h->lock);
    size_t have = 0, want = 9;
    int r = 1;
    while (have < want) {
        r = h->io.recv(h->io.ctx, h->in + have, want - have);
        if (r <= 0) break;
        have += (size_t)r;
        if (have == 9 && want == 9) { u32 l = (u32)h->in[0] << 16 | (u32)h->in[1] << 8 | h->in[2]; if (l > MAX_FRAME) { r = -100; break; } want = 9 + l; }
    }
    sync_lock(&h->lock);
    h->reading = 0;
    if (r == -100) fatal(h, FRAME_SIZE_ERROR);
    else if (r <= 0) { if (!h->dead) h->dead = r ? r : HTTP_E_CLOSED; }
    else on_frame(h, h->in[3], h->in[4], ld32be(h->in + 5) & 0x7FFFFFFF, h->in + 9, want - 9);
    sync_wake(&h->lock);
    if (h->ctl_n) { sync_unlock(&h->lock); flush(h); sync_lock(&h->lock); }
}
/* one step towards what a thread waits for: reads a frame, or waits for the thread that reads */
static void wait_more(h2conn *h) { if (h->reading) sync_wait(&h->lock, 1000); else read_frame(h); }

int h2_usable(h2conn *h)
{
    sync_lock(&h->lock);
    while (!h->dead && !h->reading && h->io.pending(h->io.ctx)) read_frame(h);            /* a GOAWAY, or the end of the connection, may have come */
    int ok = !h->dead && !h->leaving && (u32)h->open < h->peer_streams && h->next_id < 0x7FFFFFF0;
    sync_unlock(&h->lock);
    return ok;
}

/* ---- requests ---- */
typedef struct { u8 *p; size_t n, cap; } buf_t;
static int put(buf_t *b, const void *p, size_t n)
{
    if (b->n + n > b->cap) { size_t c = (b->cap + n) * 2 + 256; u8 *q = tls_realloc(b->p, c); if (!q) return -1; b->p = q; b->cap = c; }
    memcpy(b->p + b->n, p, n); b->n += n;
    return 0;
}
static int put_int(buf_t *b, u8 first, int bits, size_t v)
{
    u8 t[8]; int k = 0;
    u32 m = (1u << bits) - 1;
    if (v < m) t[k++] = (u8)(first | v);
    else { t[k++] = (u8)(first | m); v -= m; while (v > 127) { t[k++] = (u8)(v | 128); v >>= 7; } t[k++] = (u8)v; }
    return put(b, t, (size_t)k);
}
static int put_field(buf_t *b, const char *n, size_t nn, const char *v, size_t vn)
{
    int name = 0;
    for (int i = 0; i < 61; i++) {
        if (strlen(hp_static[i].name) != nn || memcmp(hp_static[i].name, n, nn)) continue;
        if (!name) name = i + 1;
        if (strlen(hp_static[i].value) == vn && !memcmp(hp_static[i].value, v, vn)) return put_int(b, 0x80, 7, (size_t)i + 1);
    }
    /* never into a table: nothing of ours is guessable from sizes, and the server need not keep it. Secrets: marked for proxies too */
    int secret = name == 23 || name == 32 || name == 49;
    if (put_int(b, secret ? 0x10 : 0, 4, (size_t)name)) return -1;
    if (!name && (put_int(b, 0, 7, nn) || put(b, n, nn))) return -1;
    return put_int(b, 0, 7, vn) || put(b, v, vn) ? -1 : 0;
}
static int skip_name(const char *n, size_t nn)                       /* belongs to an HTTP/1.1 connection, or is a pseudo field here */
{
    static const char *const no[] = { "connection", "host", "keep-alive", "proxy-connection", "transfer-encoding", "upgrade", "te", "http2-settings" };
    for (int i = 0; i < 8; i++) if (strlen(no[i]) == nn && !memcmp(no[i], n, nn)) return 1;
    return 0;
}
int h2_request(h2conn *h, const char *method, const char *scheme, const char *authority, const char *path, const char *lines, int body, h2stream **out)
{
    buf_t b = { NULL, 0, 0 };
    int r = put_field(&b, ":method", 7, method, strlen(method)) || put_field(&b, ":scheme", 7, scheme, strlen(scheme)) ||
            put_field(&b, ":authority", 10, authority, strlen(authority)) || put_field(&b, ":path", 5, path, strlen(path));
    for (const char *l = lines; l && *l && !r; ) {
        const char *e = strstr(l, "\r\n"), *c = l;
        if (!e) e = l + strlen(l);
        while (c < e && *c != ':') c++;
        char n[128];
        size_t nn = (size_t)(c - l);
        if (c < e && nn && nn < sizeof n) {
            for (size_t i = 0; i < nn; i++) n[i] = l[i] >= 'A' && l[i] <= 'Z' ? (char)(l[i] + 32) : l[i];
            const char *v = c + 1, *ve = e;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            if (!skip_name(n, nn)) r = put_field(&b, n, nn, v, (size_t)(ve - v));
        }
        l = *e ? e + 2 : e;
    }
    h2stream *s = r ? NULL : tls_alloc(sizeof *s);
    if (!s) { tls_free(b.p); return HTTP_E_NOMEM; }
    memset(s, 0, sizeof *s);
    s->h = h; s->expect = -1; s->owed = OUR_WINDOW; s->sent_all = !body; s->head_only = !strcmp(method, "HEAD");
    /* the number and the frame together: the numbers must arrive in order */
    sync_lock(&h->wlock);
    sync_lock(&h->lock);
    if (h->dead || h->leaving || (u32)h->open >= h->peer_streams) { sync_unlock(&h->lock); sync_unlock(&h->wlock); tls_free(b.p); tls_free(s); return HTTP_E_AGAIN; }
    s->id = h->next_id; h->next_id += 2;
    s->window = h->peer_window;
    s->next = h->list; h->list = s; h->open++;
    sync_unlock(&h->lock);
    for (size_t at = 0; !r; ) {
        size_t k = b.n - at > MAX_FRAME ? MAX_FRAME : b.n - at;
        r = frame(h, at ? F_CONT : F_HEADERS, (at + k == b.n ? 4 : 0) | (!at && !body ? 1 : 0), s->id, b.p + at, k);
        at += k;
        if (at >= b.n) break;
    }
    sync_unlock(&h->wlock);
    tls_free(b.p);
    if (r) { sync_lock(&h->lock); if (!h->dead) h->dead = HTTP_E_SEND; sync_unlock(&h->lock); h2_end(s); return HTTP_E_AGAIN; }
    *out = s;
    return 0;
}
int h2_body(h2stream *s, const void *data, size_t n, int last)
{
    h2conn *h = s->h;
    const u8 *p = data;
    if (s->sent_all) return n ? HTTP_E_SEND : 0;
    do {
        sync_lock(&h->lock);
        while (n && !h->dead && !s->ended && (s->window <= 0 || h->window <= 0)) wait_more(h);
        if (h->dead) { int e = h->dead; sync_unlock(&h->lock); return e; }
        if (s->ended) { sync_unlock(&h->lock); return s->error; }       /* it has answered already and wants no more: fine if there is no error */
        size_t k = n;
        if (k > h->peer_frame) k = h->peer_frame;
        if (k > MAX_FRAME) k = MAX_FRAME;
        if (n && (s64)k > s->window) k = (size_t)s->window;
        if (n && (s64)k > h->window) k = (size_t)h->window;
        s->window -= (s64)k; h->window -= (s64)k;
        sync_unlock(&h->lock);
        int fin = last && k == n, r = k || fin ? send_frame(h, F_DATA, fin, s->id, p, k) : 0;
        if (r) return r;
        if (fin) s->sent_all = 1;
        p += k; n -= k;
    } while (n);
    return 0;
}
int h2_head(h2stream *s, char **raw)
{
    h2conn *h = s->h;
    sync_lock(&h->lock);
    while (!s->have_head && !s->ended && !h->dead) wait_more(h);
    int r = 0;
    *raw = NULL;
    if (s->have_head) { *raw = s->head; s->head = NULL; s->head_n = 0; }
    else r = s->error ? s->error : h->dead ? h->dead : HTTP_E_PROTOCOL;
    sync_unlock(&h->lock);
    return r;
}
int h2_read(h2stream *s, u8 *p, int max)
{
    h2conn *h = s->h;
    sync_lock(&h->lock);
    while (!s->q_n && !s->ended && !h->dead) wait_more(h);
    int r;
    u32 give = 0, gives = 0;
    if (s->q_n) {
        r = s->q_n < (size_t)max ? (int)s->q_n : max;
        memcpy(p, s->q + s->q_off, (size_t)r);
        s->q_off += (size_t)r; s->q_n -= (size_t)r;
        if (!s->q_n) s->q_off = 0;
        s->taken += (u32)r; h->taken += (u32)r;
        if (s->taken > OUR_WINDOW / 2 && !s->ended) { gives = s->taken; s->taken = 0; s->owed += gives; }
        if (h->taken > CONN_WINDOW / 2) { give = h->taken; h->taken = 0; h->owed += give; }
    } else r = s->error ? s->error : s->ended ? 0 : h->dead;
    sync_unlock(&h->lock);
    if (gives) send_u32(h, F_WINDOW, s->id, gives);
    if (give) send_u32(h, F_WINDOW, 0, give);
    return r;
}
void h2_end(h2stream *s)
{
    if (!s) return;
    h2conn *h = s->h;
    sync_lock(&h->lock);
    int cancel = !h->dead && (!s->ended || !s->sent_all);
    h->taken += (u32)s->q_n;                                         /* what it did not read is room again */
    for (h2stream **q = &h->list; *q; q = &(*q)->next) if (*q == s) { *q = s->next; break; }
    h->open--;
    u32 id = s->id;
    sync_wake(&h->lock);
    sync_unlock(&h->lock);
    if (cancel) send_u32(h, F_RST, id, CANCEL);
    stream_free(s);
}
