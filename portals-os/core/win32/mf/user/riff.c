/*
 * riff.c - RIFF parsers for the Media Foundation subset: AVI (headers,
 * stream formats, the chunks of every stream, found by walking the movi
 * lists - also 'rec ' lists and the AVIX parts of OpenDML files over 1 GB -
 * so no index is needed) and WAV (PCM, IEEE float, WAVE_FORMAT_EXTENSIBLE,
 * MPEG Layer III in WAV).
 */
#include "codec.h"

#define FCC(a, b, c, d) ((u32)(a) | (u32)(b) << 8 | (u32)(c) << 16 | (u32)(d) << 24)
static u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u16 rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }

static int add_chunk(avi_stream_t *s, u64 off, u32 size, u32 flags)
{
    if (s->nchunks == s->cap) {
        u32 nc = s->cap ? s->cap * 2 : 256;
        avi_chunk_t *n = codec_alloc(sizeof *n * nc);
        if (!n) return -1;
        if (s->chunks) { memcpy(n, s->chunks, sizeof *n * s->nchunks); codec_free(s->chunks); }
        s->chunks = n; s->cap = nc;
    }
    s->chunks[s->nchunks].off = off;
    s->chunks[s->nchunks].size = size;
    s->chunks[s->nchunks].flags = flags;
    s->nchunks++;
    s->bytes += size;
    return 0;
}

static int two_digits(u32 id)
{
    int a = (int)(id & 0xFF) - '0', b = (int)((id >> 8) & 0xFF) - '0';
    if (a < 0 || a > 9 || b < 0 || b > 9) return -1;
    return a * 10 + b;
}

/* walk a movi list [start, end): chunk headers only */
static void scan_movi(avi_t *a, riff_read_fn rd, void *ctx, u64 start, u64 end, int depth)
{
    u64 p = start;
    u8 h[12];
    while (p + 8 <= end) {
        if (rd(ctx, p, h, 12) < 8) return;
        u32 id = rd32(h), size = rd32(h + 4);
        if (id == FCC('L', 'I', 'S', 'T')) {
            if (depth < 2 && size >= 4) scan_movi(a, rd, ctx, p + 12, p + 8 + size, depth + 1);    /* 'rec ' */
        } else if (id == 0 && size == 0) {
            return;                                           /* zero padding at the end of a short file */
        } else {
            int n = two_digits(id);
            u32 kind = id >> 16;
            if (n >= 0 && n < a->nstreams && kind != FCC(0, 0, 'p', 'c') >> 16 && (size || a->s[n].type == 'v')) {   /* an empty video chunk: a repeated frame */
                if (p + 8 + size > end) size = (u32)(end - p - 8);    /* a cut-off file: the part we have */
                add_chunk(&a->s[n], p + 8, size, 0);
            }
        }
        p += 8 + (u64)size + (size & 1);
    }
}

int avi_open(avi_t *a, riff_read_fn rd, void *ctx, u64 size)
{
    memset(a, 0, sizeof *a);
    u8 h[64];
    if (rd(ctx, 0, h, 12) < 12 || rd32(h) != FCC('R', 'I', 'F', 'F') || rd32(h + 8) != FCC('A', 'V', 'I', ' ')) return -1;
    u64 riff_end = 8 + (u64)rd32(h + 4);
    if (riff_end > size) riff_end = size;
    int cur = -1, found_movi = 0;
    u64 p = 12;
    /* the first RIFF: hdrl and movi */
    while (p + 8 <= riff_end) {
        if (rd(ctx, p, h, 12) < 8) break;
        u32 id = rd32(h), sz = rd32(h + 4);
        if (id == FCC('L', 'I', 'S', 'T')) {
            u32 lt = rd32(h + 8);
            if (lt == FCC('h', 'd', 'r', 'l') || lt == FCC('s', 't', 'r', 'l')) {
                if (lt == FCC('s', 't', 'r', 'l')) { if (a->nstreams >= AVI_MAX_STREAMS) { p += 8 + (u64)sz + (sz & 1); continue; } cur = a->nstreams++; }
                p += 12;                                      /* descend */
                continue;
            }
            if (lt == FCC('m', 'o', 'v', 'i')) { scan_movi(a, rd, ctx, p + 12, p + 8 + sz > riff_end ? riff_end : p + 8 + sz, 0); found_movi = 1; }
        } else if (id == FCC('a', 'v', 'i', 'h') && sz >= 40) {
            u8 b[56]; memset(b, 0, sizeof b);
            rd(ctx, p + 8, b, sz < 56 ? sz : 56);
            a->usec_per_frame = rd32(b); a->total_frames = rd32(b + 16); a->width = rd32(b + 32); a->height = rd32(b + 36);
        } else if (id == FCC('s', 't', 'r', 'h') && cur >= 0 && sz >= 48) {
            u8 b[56]; memset(b, 0, sizeof b);
            rd(ctx, p + 8, b, sz < 56 ? sz : 56);
            avi_stream_t *s = &a->s[cur];
            u32 t = rd32(b);
            s->type = t == FCC('v', 'i', 'd', 's') ? 'v' : t == FCC('a', 'u', 'd', 's') ? 'a' : 0;
            s->handler = rd32(b + 4);
            s->scale = rd32(b + 20); s->rate = rd32(b + 24); s->start = rd32(b + 28); s->length = rd32(b + 32);
            s->samplesize = rd32(b + 44);
            if (!s->scale) s->scale = 1;
            if (!s->rate) s->rate = 1;
        } else if (id == FCC('s', 't', 'r', 'f') && cur >= 0) {
            avi_stream_t *s = &a->s[cur];
            u8 b[64]; memset(b, 0, sizeof b);
            rd(ctx, p + 8, b, sz < 64 ? sz : 64);
            if (s->type == 'a' && sz >= 16) {
                s->tag = rd16(b); s->channels = rd16(b + 2); s->srate = rd32(b + 4); s->avgbytes = rd32(b + 8);
                s->block = rd16(b + 12); s->bits = rd16(b + 14);
                u32 cb = sz >= 18 ? rd16(b + 16) : 0;
                if (cb && cb <= sz - 18 && cb < 4096) { s->extra = codec_alloc(cb); if (s->extra) { rd(ctx, p + 8 + 18, s->extra, cb); s->extra_size = cb; } }
            } else if (s->type == 'v' && sz >= 40) {
                s->width = (int)rd32(b + 4); s->height = (int)rd32(b + 8); s->bitcount = rd16(b + 14); s->compression = rd32(b + 16);
            }
        }
        p += 8 + (u64)sz + (sz & 1);
    }
    /* OpenDML: more RIFF 'AVIX' parts, each with a movi list */
    p = riff_end + (riff_end & 1);
    while (p + 12 <= size) {
        if (rd(ctx, p, h, 12) < 12 || rd32(h) != FCC('R', 'I', 'F', 'F')) break;
        u64 end = p + 8 + (u64)rd32(h + 4);
        if (end > size) end = size;
        if (rd32(h + 8) == FCC('A', 'V', 'I', 'X')) {
            u64 q = p + 12;
            while (q + 12 <= end) {
                if (rd(ctx, q, h, 12) < 12) break;
                u32 sz = rd32(h + 4);
                if (rd32(h) == FCC('L', 'I', 'S', 'T') && rd32(h + 8) == FCC('m', 'o', 'v', 'i')) scan_movi(a, rd, ctx, q + 12, q + 8 + sz > end ? end : q + 8 + sz, 0);
                q += 8 + (u64)sz + (sz & 1);
            }
        }
        p = end + (end & 1);
    }
    if (!a->nstreams || !found_movi) { avi_close(a); return -1; }
    return 0;
}

void avi_close(avi_t *a)
{
    for (int i = 0; i < a->nstreams; i++) {
        if (a->s[i].chunks) codec_free(a->s[i].chunks);
        if (a->s[i].extra) codec_free(a->s[i].extra);
    }
    memset(a, 0, sizeof *a);
}

int wav_open(wav_t *w, riff_read_fn rd, void *ctx, u64 size)
{
    memset(w, 0, sizeof *w);
    u8 h[12], f[40];
    if (rd(ctx, 0, h, 12) < 12 || rd32(h) != FCC('R', 'I', 'F', 'F') || rd32(h + 8) != FCC('W', 'A', 'V', 'E')) return -1;
    u64 p = 12;
    int have_fmt = 0;
    while (p + 8 <= size) {
        if (rd(ctx, p, h, 8) < 8) break;
        u32 id = rd32(h), sz = rd32(h + 4);
        if (id == FCC('f', 'm', 't', ' ') && sz >= 16) {
            memset(f, 0, sizeof f);
            rd(ctx, p + 8, f, sz < 40 ? sz : 40);
            w->tag = rd16(f); w->channels = rd16(f + 2); w->rate = rd32(f + 4); w->avgbytes = rd32(f + 8);
            w->block = rd16(f + 12); w->bits = rd16(f + 14);
            if (w->tag == 0xFFFE && sz >= 40) w->tag = rd16(f + 24);     /* the SubFormat GUID's first word */
            w->is_float = w->tag == 3;
            have_fmt = 1;
        } else if (id == FCC('d', 'a', 't', 'a')) {
            w->data_off = p + 8;
            w->data_size = sz;
            if (w->data_off + w->data_size > size || sz == 0xFFFFFFFFu) w->data_size = size - w->data_off;   /* streamed WAVs */
            break;
        }
        p += 8 + (u64)sz + (sz & 1);
    }
    if (!have_fmt || !w->data_off || !w->channels || !w->rate) return -1;
    return 0;
}
