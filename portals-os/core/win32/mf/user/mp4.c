/*
 * mp4.c - MP4 / MOV / M4A demuxer (ISO/IEC 14496-12, 14496-14, QuickTime):
 * finds the tracks and makes a flat table of their samples (file offset,
 * size, decoding and presentation time, key frame) from stts, ctts, stsc,
 * stsz/stz2, stco/co64, stss and the first edit of the edit list; also of
 * movie fragments (moof: tfhd, tfdt, trun). The codec configuration comes
 * from avcC (H.264) or esds (AAC, MP3 in MP4). Every box is untrusted: the
 * movie box is read into memory once and parsed with bounds checks, and the
 * tables cannot grow past what the file can hold.
 */
#include "codec.h"

#define B4(a, b, c, d) ((u32)(a) << 24 | (u32)(b) << 16 | (u32)(c) << 8 | (u32)(d))
#define MAX_MOOV (96u << 20)
#define MAX_SAMPLES (8u << 20)

static u32 r32(const u8 *p) { return B4(p[0], p[1], p[2], p[3]); }
static u32 r16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }
static u64 r64(const u8 *p) { return (u64)r32(p) << 32 | r32(p + 4); }

typedef struct { const u8 *p; u32 n; } span;                             /* a box's contents */
/* the next box in s (moved past it); its type, or 0 at the end */
static u32 next_box(span *s, span *c)
{
    if (s->n < 8) return 0;
    u64 sz = r32(s->p);
    u32 t = r32(s->p + 4), h = 8;
    if (sz == 1) { if (s->n < 16) return 0; sz = r64(s->p + 8); h = 16; }
    else if (!sz) sz = s->n;
    if (sz < h || sz > s->n) { if (sz < h) return 0; sz = s->n; }            /* cut off: what there is */
    c->p = s->p + h; c->n = (u32)sz - h;
    s->p += sz; s->n -= (u32)sz;
    return t ? t : 1;
}
static span find(span s, u32 type)
{
    span c;
    u32 t;
    while ((t = next_box(&s, &c))) if (t == type) return c;
    return (span){ NULL, 0 };
}
static s64 to100ns(s64 t, u32 ts)
{
    if (!ts) return 0;
    s64 q = t / ts, r = t % ts;
    if (q > 100000000000ll) q = 100000000000ll;                              /* 3000 years: keep the arithmetic in range */
    if (q < -100000000000ll) q = -100000000000ll;
    return q * 10000000 + r * 10000000 / ts;
}

/* ---- sample descriptions ---- */
static void set_config(mp4_track_t *t, const u8 *p, u32 n)
{
    if (t->config || !n || n > (1u << 20)) return;
    if (!(t->config = codec_alloc(n))) return;
    memcpy(t->config, p, n);
    t->config_size = n;
}
static u32 descr_len(const u8 **p, const u8 *e)
{
    u32 v = 0;
    for (int i = 0; i < 4 && *p < e; i++) { u8 b = *(*p)++; v = v << 7 | (b & 127); if (!(b & 128)) break; }
    return v > (u32)(e - *p) ? (u32)(e - *p) : v;
}
static void esds(mp4_track_t *t, span s)
{
    if (s.n < 5) return;
    const u8 *p = s.p + 4, *e = s.p + s.n;
    if (*p == 3) {                                                          /* ES_Descriptor */
        p++; descr_len(&p, e);
        if (e - p < 3) return;
        u8 f = p[2];
        p += 3;
        if (f & 0x80) p += 2;
        if (f & 0x40) { if (p >= e) return; p += 1 + *p; }
        if (f & 0x20) p += 2;
        if (p >= e) return;
    }
    if (p >= e || *p != 4) return;                                           /* DecoderConfigDescriptor */
    p++; descr_len(&p, e);
    if (e - p < 13) return;
    t->oti = p[0];
    p += 13;
    if (p >= e || *p != 5) return;                                           /* DecoderSpecificInfo */
    p++;
    u32 n = descr_len(&p, e);
    set_config(t, p, n);
}
static void stsd(mp4_track_t *t, span s)
{
    if (s.n < 8) return;
    s.p += 8; s.n -= 8;
    span c;
    u32 ty = next_box(&s, &c);                                               /* the first description; others are ignored */
    if (!ty) return;
    t->codec = __builtin_bswap32(ty);
    if (t->type == 'v') {
        if (c.n < 78) return;
        t->width = (int)r16(c.p + 24); t->height = (int)r16(c.p + 26);
        c.p += 78; c.n -= 78;
        span a = find(c, B4('a', 'v', 'c', 'C'));
        if (a.p) set_config(t, a.p, a.n);
    } else if (t->type == 'a') {
        if (c.n < 28) return;
        u32 ver = r16(c.p + 8), h = 28 + (ver == 1 ? 16 : ver == 2 ? 36 : 0);
        t->channels = r16(c.p + 16); t->bits = r16(c.p + 18); t->rate = r32(c.p + 24) >> 16;
        if (c.n < h) return;
        c.p += h; c.n -= h;
        span a = find(c, B4('e', 's', 'd', 's'));
        if (!a.p) { a = find(c, B4('w', 'a', 'v', 'e')); if (a.p) a = find(a, B4('e', 's', 'd', 's')); }     /* QuickTime */
        if (a.p) esds(t, a);
    }
}

/* ---- the sample tables ---- */
static u32 table(span s, u32 head, u32 entry)                                  /* the count in a table box, limited to what is there */
{
    if (s.n < head) return 0;
    u32 n = r32(s.p + head - 4), mx = (s.n - head) / entry;
    return n < mx ? n : mx;
}
static int samples(mp4_track_t *t, span stbl, u64 fsize)
{
    span sz = find(stbl, B4('s', 't', 's', 'z')), z2 = find(stbl, B4('s', 't', 'z', '2')), sc = find(stbl, B4('s', 't', 's', 'c')),
         co = find(stbl, B4('s', 't', 'c', 'o')), c8 = find(stbl, B4('c', 'o', '6', '4')), tt = find(stbl, B4('s', 't', 't', 's')),
         ct = find(stbl, B4('c', 't', 't', 's')), ss = find(stbl, B4('s', 't', 's', 's'));
    u32 n = 0, fixed = 0, fb = 32;
    if (sz.p && sz.n >= 12) { fixed = r32(sz.p + 4); n = fixed ? r32(sz.p + 8) : table(sz, 12, 4); }
    else if (z2.p && z2.n >= 12) {
        fb = z2.p[7]; n = r32(z2.p + 8);
        if (fb != 4 && fb != 8 && fb != 16) return 0;
        u64 mx = (u64)(z2.n - 12) * 8 / fb;
        if (n > mx) n = (u32)mx;
    }
    if (fixed && n > fsize / fixed) n = (u32)(fsize / fixed);
    if (n > MAX_SAMPLES) n = MAX_SAMPLES;
    if (!n) return 0;
    mp4_sample_t *v = codec_alloc(sizeof *v * (size_t)n);
    if (!v) return -2;
    /* offsets: chunk by chunk */
    u32 nsc = table(sc, 8, 12), nco = co.p ? table(co, 8, 4) : table(c8, 8, 8), k = 0;
    for (u32 i = 0; i < nsc && k < n; i++) {
        u32 first = r32(sc.p + 8 + 12 * i), per = r32(sc.p + 12 + 12 * i), last = i + 1 < nsc ? r32(sc.p + 20 + 12 * i) : nco + 1;
        if (!first || last > nco + 1) last = nco + 1;
        for (u32 c = first ? first : 1; c < last && k < n; c++) {
            u64 off = co.p ? r32(co.p + 8 + 4 * (c - 1)) : r64(c8.p + 8 + 8 * (size_t)(c - 1));
            for (u32 j = 0; j < per && k < n; j++, k++) {
                u32 l = fixed ? fixed : sz.p ? r32(sz.p + 12 + 4 * k) : fb == 16 ? r16(z2.p + 12 + 2 * k) : fb == 8 ? z2.p[12 + k] : (u32)(z2.p[12 + k / 2] >> (k & 1 ? 0 : 4) & 15);
                if (off > fsize || l > fsize - off) l = off > fsize ? 0 : (u32)(fsize - off);
                v[k].off = off; v[k].size = l; v[k].key = !ss.p;
                off += l;
            }
        }
    }
    n = k;                                                                    /* samples without a chunk do not exist */
    /* times, still in the track's units */
    u32 nt = table(tt, 8, 8), nc = ct.p ? table(ct, 8, 8) : 0;
    s64 d = 0;
    k = 0;
    for (u32 i = 0; i < nt; i++) {
        u32 c = r32(tt.p + 8 + 8 * i), dl = r32(tt.p + 12 + 8 * i);
        for (; c && k < n; c--, k++) { v[k].dts = v[k].pts = d; d += dl; }
    }
    for (; k < n; k++) v[k].dts = v[k].pts = d;
    t->duration = d;
    k = 0;
    for (u32 i = 0; i < nc; i++) {
        u32 c = r32(ct.p + 8 + 8 * i);
        s32 o = (s32)r32(ct.p + 12 + 8 * i);
        for (; c && k < n; c--, k++) v[k].pts += o;
    }
    u32 ns = ss.p ? table(ss, 8, 4) : 0;
    for (u32 i = 0; i < ns; i++) { u32 x = r32(ss.p + 8 + 4 * i); if (x && x <= n) v[x - 1].key = 1; }
    t->samples = v; t->nsamples = n;
    return 0;
}

/* ---- fragments ---- */
typedef struct { u32 id, dur, size, flags; s64 next; u32 cap; } frag_t;          /* a track's defaults (trex), and the time it has reached */
static int fragment(mp4_t *m, frag_t *fr, span moof, u64 at, u64 fsize)
{
    span c;
    u32 ty;
    u64 implicit = at;                                                            /* where data goes on without an explicit offset */
    while ((ty = next_box(&moof, &c))) {
        if (ty != B4('t', 'r', 'a', 'f')) continue;
        span h = find(c, B4('t', 'f', 'h', 'd')), td = find(c, B4('t', 'f', 'd', 't')), x;
        if (!h.p || h.n < 8) continue;
        u32 f = r32(h.p) & 0xFFFFFF, id = r32(h.p + 4), o = 8, i;
        for (i = 0; i < (u32)m->ntracks && fr[i].id != id; i++) { }
        if (i == (u32)m->ntracks) continue;
        mp4_track_t *t = &m->t[i];
        u64 base = f & 0x20000 ? at : implicit;
        u32 dur = fr[i].dur, size = fr[i].size, fl = fr[i].flags, need = (f & 1 ? 8 : 0) + (f & 2 ? 4 : 0) + (f & 8 ? 4 : 0) + (f & 16 ? 4 : 0) + (f & 32 ? 4 : 0);
        if (h.n - 8 < need) continue;
        if (f & 1) { base = r64(h.p + o); o += 8; }
        if (f & 2) o += 4;
        if (f & 8) { dur = r32(h.p + o); o += 4; }
        if (f & 16) { size = r32(h.p + o); o += 4; }
        if (f & 32) fl = r32(h.p + o);
        if (td.p && td.n >= 8) fr[i].next = td.p[0] ? td.n >= 12 ? (s64)(r64(td.p + 4) & 0x7FFFFFFFFFFFFFFFull) : 0 : (s64)r32(td.p + 4);
        if (fr[i].next > 1ll << 60) fr[i].next = 0;
        u64 off = base;
        while ((ty = next_box(&c, &x))) {
            if (ty != B4('t', 'r', 'u', 'n') || x.n < 8) continue;
            u32 rf = r32(x.p) & 0xFFFFFF, n = r32(x.p + 4), p = 8, ff = fl, es = (rf & 0x100 ? 4 : 0) + (rf & 0x200 ? 4 : 0) + (rf & 0x400 ? 4 : 0) + (rf & 0x800 ? 4 : 0);
            if (rf & 1) { if (x.n < p + 4) continue; off = base + (u64)(s64)(s32)r32(x.p + p); p += 4; }
            if (rf & 4) { if (x.n < p + 4) continue; ff = r32(x.p + p); p += 4; }
            if (es && n > (x.n - p) / es) n = (x.n - p) / es;
            if (!es && (!size || n > fsize / size)) continue;
            if (n > MAX_SAMPLES - t->nsamples) n = MAX_SAMPLES - t->nsamples;
            if (t->nsamples + n > fr[i].cap) {
                u32 nc = t->nsamples + n + (t->nsamples >> 1) + 256;
                mp4_sample_t *v = codec_alloc(sizeof *v * (size_t)nc);
                if (!v) return -2;
                if (t->samples) { memcpy(v, t->samples, sizeof *v * t->nsamples); codec_free(t->samples); }
                t->samples = v; fr[i].cap = nc;
            }
            for (u32 k = 0; k < n; k++) {
                u32 d = dur, l = size, sf = k ? fl : ff;
                s32 co = 0;
                if (rf & 0x100) { d = r32(x.p + p); p += 4; }
                if (rf & 0x200) { l = r32(x.p + p); p += 4; }
                if (rf & 0x400) { sf = r32(x.p + p); p += 4; }
                if (rf & 0x800) { co = (s32)r32(x.p + p); p += 4; }
                if (off > fsize || l > fsize - off) l = off > fsize ? 0 : (u32)(fsize - off);
                mp4_sample_t *s = &t->samples[t->nsamples++];
                s->off = off; s->size = l; s->key = !(sf & 0x10000);
                s->dts = fr[i].next; s->pts = s->dts + co;
                off += l; fr[i].next += d;
            }
            t->duration = fr[i].next;
        }
        implicit = off;
    }
    return 0;
}

int mp4_open(mp4_t *m, riff_read_fn rd, void *ctx, u64 fsize)
{
    memset(m, 0, sizeof *m);
    u8 h[16];
    u64 at = 0;
    u8 *mv = NULL;
    u32 mn = 0, mts = 0;
    int r = -1, known = 0;
    frag_t fr[MP4_MAX_TRACKS];
    s64 edit[MP4_MAX_TRACKS], delay[MP4_MAX_TRACKS], seg[MP4_MAX_TRACKS];
    memset(fr, 0, sizeof fr); memset(edit, 0, sizeof edit); memset(delay, 0, sizeof delay); memset(seg, 0, sizeof seg);
    for (int guard = 0; at + 8 <= fsize && guard < 1000000; guard++) {
        int got = rd(ctx, at, h, 16);
        if (got < 8) break;
        u64 sz = r32(h);
        u32 ty = r32(h + 4), hd = 8;
        if (sz == 1) { if (got < 16) break; sz = r64(h + 8); hd = 16; }
        else if (!sz) sz = fsize - at;
        if (sz < hd) break;
        if (sz > fsize - at) sz = fsize - at;
        if (ty == B4('f', 't', 'y', 'p') || ty == B4('m', 'o', 'o', 'v') || ty == B4('m', 'd', 'a', 't') || ty == B4('w', 'i', 'd', 'e') || ty == B4('f', 'r', 'e', 'e') || ty == B4('s', 'k', 'i', 'p')) known = 1;
        if (!known) break;                                                        /* not this format */
        if ((ty == B4('m', 'o', 'o', 'v') && !mv) || (ty == B4('m', 'o', 'o', 'f') && mv)) {
            u64 bn = sz - hd;
            if (bn > MAX_MOOV) break;
            u8 *b = codec_alloc((size_t)bn + 8);
            if (!b) { r = -2; break; }
            u32 n = 0;
            while (n < bn) { int k = rd(ctx, at + hd + n, b + n, (u32)bn - n > 65536 ? 65536 : (u32)bn - n); if (k <= 0) break; n += (u32)k; }
            if (ty == B4('m', 'o', 'o', 'f')) {
                int e = fragment(m, fr, (span){ b, n }, at, fsize);
                codec_free(b);
                if (e) { r = e; goto out; }
            } else {
                mv = b; mn = n;
                span s = { mv, mn }, c, x = find(s, B4('m', 'v', 'h', 'd'));
                if (x.p && x.n >= 20) mts = x.p[0] ? x.n >= 24 ? r32(x.p + 20) : 0 : r32(x.p + 12);
                span ex = find(s, B4('m', 'v', 'e', 'x'));
                u32 b4;
                while ((b4 = next_box(&s, &c))) {
                    if (b4 != B4('t', 'r', 'a', 'k') || m->ntracks >= MP4_MAX_TRACKS) continue;
                    span md = find(c, B4('m', 'd', 'i', 'a')), mh = find(md, B4('m', 'd', 'h', 'd')), hl = find(md, B4('h', 'd', 'l', 'r')),
                         st = find(find(md, B4('m', 'i', 'n', 'f')), B4('s', 't', 'b', 'l')), tk = find(c, B4('t', 'k', 'h', 'd')),
                         el = find(find(c, B4('e', 'd', 't', 's')), B4('e', 'l', 's', 't'));
                    if (!st.p || !hl.p || hl.n < 12 || !mh.p || mh.n < 24) continue;
                    const int i = m->ntracks;
                    mp4_track_t *t = &m->t[i];
                    u32 kind = r32(hl.p + 8);
                    t->type = kind == B4('v', 'i', 'd', 'e') ? 'v' : kind == B4('s', 'o', 'u', 'n') ? 'a' : 0;
                    if (!t->type) continue;
                    t->timescale = mh.p[0] ? r32(mh.p + 20) : r32(mh.p + 12);
                    if (!t->timescale) { t->type = 0; continue; }
                    m->ntracks++;
                    stsd(t, find(st, B4('s', 't', 's', 'd')));
                    int e = samples(t, st, fsize);
                    if (e) { r = e; goto out; }
                    fr[i].cap = t->nsamples; fr[i].next = t->duration;
                    if (tk.p && tk.n >= 24) fr[i].id = tk.p[0] ? r32(tk.p + 20) : r32(tk.p + 12);
                    span e2 = ex, y;                                               /* the defaults of its fragments */
                    u32 q;
                    while ((q = next_box(&e2, &y)))
                        if (q == B4('t', 'r', 'e', 'x') && y.n >= 24 && r32(y.p + 4) == fr[i].id) { fr[i].dur = r32(y.p + 12); fr[i].size = r32(y.p + 16); fr[i].flags = r32(y.p + 20); }
                    if (el.p && el.n >= 8) {                                        /* the edit list: empty edits, then the first real one */
                        const int v1 = el.p[0] == 1;
                        const u32 es = v1 ? 20 : 12, ne = table(el, 8, es);
                        for (u32 j = 0; j < ne; j++) {
                            const u8 *p = el.p + 8 + es * j;
                            s64 dr = v1 ? (s64)(r64(p) & 0x7FFFFFFFFFFFFFFFull) : (s64)r32(p), mt = v1 ? (s64)r64(p + 8) : (s64)(s32)r32(p + 4);
                            if (mt < 0) { delay[i] += to100ns(dr, mts); if (delay[i] > 1ll << 60) delay[i] = 0; continue; }
                            edit[i] = mt; if (ne - j == 1) seg[i] = to100ns(dr, mts);
                            break;
                        }
                    }
                }
                if (m->ntracks) r = 0;
            }
        }
        at += sz;
    }
out:
    if (mv) codec_free(mv);
    if (r) { mp4_close(m); return r; }
    for (int i = 0; i < m->ntracks; i++) {
        mp4_track_t *t = &m->t[i];
        const s64 sh = delay[i] - to100ns(edit[i], t->timescale);
        s64 last = 0;
        const s64 avg = t->nsamples ? to100ns(t->duration, t->timescale) / t->nsamples : 0;
        for (u32 k = 0; k < t->nsamples; k++) {
            mp4_sample_t *s = &t->samples[k];
            s->dts = to100ns(s->dts, t->timescale) + sh; s->pts = to100ns(s->pts, t->timescale) + sh;
            if (s->pts + avg > last) last = s->pts + avg;
        }
        if (seg[i] > 0) { t->end = delay[i] + seg[i]; if (t->end < last) last = t->end; }
        t->duration = last;
        if (t->duration > m->duration) m->duration = t->duration;
    }
    return 0;
}
void mp4_close(mp4_t *m)
{
    for (int i = 0; i < MP4_MAX_TRACKS; i++) {
        if (m->t[i].samples) codec_free(m->t[i].samples);
        if (m->t[i].config) codec_free(m->t[i].config);
    }
    memset(m, 0, sizeof *m);
}
