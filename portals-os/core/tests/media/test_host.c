/* test_host.c - host-side driver for the decoders and parsers of win32/mf
 * (built by run-host.sh with -DMF_HOST; host_check.py compares the output
 * with ffmpeg's and Pillow's decodes):
 *   test_host mp3 IN.mp3 OUT.raw     decode an MP3 file to s16le
 *   test_host jpeg IN.jpg OUT.raw    decode a JPEG to BGRX
 *   test_host avi IN.avi OUTDIR      parse an AVI: print the streams, write
 *                                    OUTDIR/audio.raw (the MP3 track decoded
 *                                    from its chunks) and OUTDIR/frameN.jpg /
 *                                    frameN.raw for frames 0, 1 and the last
 *   test_host h264 IN.264 OUT.yuv [THREADS]  decode an Annex B stream, output order, cropped, I420
 *   test_host mp4 IN.mp4 OUTDIR [THREADS]    demux and decode: OUTDIR/video.yuv (and rgb.raw: the
 *                                    first picture as BGRX), OUTDIR/audio.f32, and the time stamps
 *   test_host fuzz h264|mp4 IN ROUNDS [SEED]  decode ROUNDS damaged copies of IN (run-host.sh: under
 *                                    AddressSanitizer and UndefinedBehaviorSanitizer) */
#include "codec.h"
#include <stdio.h>

static unsigned char *load(const char *p, long *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc((size_t)*n + 16);
    if (fread(b, 1, (size_t)*n, f) != (size_t)*n) { fclose(f); free(b); return NULL; }
    fclose(f);
    memset(b + *n, 0, 16);
    return b;
}
static int frd(void *ctx, u64 off, void *buf, u32 n)
{
    FILE *f = ctx;
    if (fseek(f, (long)off, SEEK_SET)) return 0;
    return (int)fread(buf, 1, n, f);
}

static int decode_mp3(const unsigned char *b, long n, FILE *o, int *rate, int *ch)
{
    mp3dec_t *d = mp3_new();
    mp3_hdr_t h;
    static short pcm[1152 * 2];
    long pos = 0;
    int frames = 0;
    if (n > 10 && !memcmp(b, "ID3", 3)) pos = 10 + ((b[6] & 127) << 21 | (b[7] & 127) << 14 | (b[8] & 127) << 7 | (b[9] & 127));
    while (pos < n) {
        int k = mp3_sync(b + pos, (int)(n - pos), &h);
        if (k < 0) break;
        pos += k;
        int s = mp3_decode(d, b + pos, (int)(n - pos), pcm, &h);
        if (!s) { pos++; continue; }
        fwrite(pcm, 2, (size_t)s * h.channels, o);
        pos += h.bytes;
        frames++;
        *rate = (int)h.rate; *ch = h.channels;
    }
    mp3_free(d);
    return frames;
}

static int decode_jpeg(const unsigned char *b, long n, const char *out)
{
    jpeg_info_t in;
    if (jpeg_info(b, (int)n, &in)) return -1;
    unsigned char *o = malloc((size_t)in.width * in.height * 4);
    int r = jpeg_decode(b, (int)n, o, in.width * 4, in.width, in.height, &in);
    FILE *w = fopen(out, "wb");
    fwrite(o, 4, (size_t)in.width * in.height, w);
    fclose(w);
    free(o);
    printf("jpeg %dx%d %d components: %d\n", in.width, in.height, in.components, r);
    return r;
}

static void put_pic(const h264_pic_t *p, FILE *o)
{
    for (int y = 0; y < p->height; y++) fwrite(p->y + y * p->ystride, 1, (size_t)p->width, o);
    for (int y = 0; y < (p->height + 1) / 2; y++) fwrite(p->u + y * p->cstride, 1, (size_t)(p->width + 1) / 2, o);
    for (int y = 0; y < (p->height + 1) / 2; y++) fwrite(p->v + y * p->cstride, 1, (size_t)(p->width + 1) / 2, o);
}
static int do_h264(const char *in, const char *out, int threads)
{
    long n; unsigned char *b = load(in, &n);
    if (!b) return 1;
    FILE *o = fopen(out, "wb");
    h264dec_t *d = h264_new(threads);
    h264_pic_t p;
    int pics = 0, err = 0;
    long st = -1;
    for (long i = 0; i <= n; i++) {                                 /* one NAL unit at a time */
        if (i < n && !(i + 3 <= n && !b[i] && !b[i + 1] && b[i + 2] == 1)) continue;
        if (st >= 0) {
            int r = h264_nal(d, b + st, (u32)(i - st), 0);
            if (r < 0 && err != H264_E_UNSUPPORTED) err = r;
            while (h264_output(d, &p, 0)) { put_pic(&p, o); pics++; }
        }
        st = i + 3;
        if (i < n) i += 2;
    }
    while (h264_output(d, &p, 1)) { put_pic(&p, o); pics++; }
    h264_free(d);
    fclose(o); free(b);
    printf("h264 %d pictures, status %d\n", pics, err);
    return err ? 3 : 0;
}
static int do_mp4(const char *in, const char *dir, int threads)
{
    FILE *f = fopen(in, "rb");
    if (!f) return 1;
    fseek(f, 0, SEEK_END); long size = ftell(f);
    mp4_t m;
    int r = mp4_open(&m, frd, f, (u64)size), rc = 0;
    if (r) { printf("mp4: not parsed (%d)\n", r); fclose(f); return 1; }
    char path[600];
    for (int i = 0; i < m.ntracks; i++) {
        mp4_track_t *t = &m.t[i];
        printf("track %d %c %.4s oti 0x%x samples %u duration %.3f end %.3f %dx%d %u Hz %u ch config %u bytes\n", i, t->type, (char *)&t->codec, t->oti, t->nsamples,
               t->duration / 1e7, t->end / 1e7, t->width, t->height, t->rate, t->channels, t->config_size);
        u32 mx = 0;
        for (u32 k = 0; k < t->nsamples; k++) if (t->samples[k].size > mx) mx = t->samples[k].size;
        unsigned char *b = malloc(mx + 16);
        if (t->type == 'v' && t->config) {
            h264dec_t *d = h264_new(threads);
            int nl = h264_avcc(d, t->config, t->config_size);
            h264_info_t in;
            printf("avcC %d info %d", nl, h264_info(d, &in));
            if (nl > 0) printf(" %dx%d profile %d level %d", in.width, in.height, in.profile, in.level);
            printf("\n");
            if (nl > 0) {
                snprintf(path, sizeof path, "%s/video.yuv", dir); FILE *o = fopen(path, "wb");
                snprintf(path, sizeof path, "%s/video.pts", dir); FILE *q = fopen(path, "w");
                h264_pic_t p;
                int first = 1;
                for (u32 k = 0; k <= t->nsamples; k++) {
                    if (k < t->nsamples) {
                        int got = frd(f, t->samples[k].off, b, t->samples[k].size), e = h264_decode(d, b, (u32)got, nl, t->samples[k].pts);
                        if (e) { printf("sample %u: %d\n", k, e); rc = 3; }
                    }
                    while (h264_output(d, &p, k == t->nsamples)) {
                        put_pic(&p, o); fprintf(q, "%lld\n", (long long)p.pts);
                        if (first) {
                            u8 *rgb = malloc((size_t)p.width * p.height * 4);
                            yuv420_to_bgrx(&p, rgb, p.width * 4);
                            snprintf(path, sizeof path, "%s/rgb.raw", dir); FILE *g = fopen(path, "wb");
                            fwrite(rgb, 4, (size_t)p.width * p.height, g); fclose(g); free(rgb);
                            first = 0;
                        }
                    }
                }
                fclose(o); fclose(q);
            }
            h264_free(d);
        }
        if (t->type == 'a' && t->config) {
            aacdec_t *a = aac_new(t->config, t->config_size);
            if (!a) printf("aac: refused\n");
            else {
                u32 rate, ch, mask;
                static float pcm[1024 * AAC_MAXCH];
                aac_format(a, &rate, &ch, &mask);
                snprintf(path, sizeof path, "%s/audio.f32", dir); FILE *o = fopen(path, "wb");
                int bad = 0;
                for (u32 k = 0; k < t->nsamples; k++) {
                    int got = frd(f, t->samples[k].off, b, t->samples[k].size);
                    if (aac_decode(a, b, (u32)got, pcm)) bad++;
                    fwrite(pcm, 4, 1024u * ch, o);
                }
                fclose(o);
                printf("aac %u Hz %u ch mask 0x%x, %u frames, %d bad, first pts %lld\n", rate, ch, mask, t->nsamples, bad, t->nsamples ? (long long)t->samples[0].pts : 0);
                if (bad) rc = 3;
                aac_free(a);
            }
        }
        free(b);
    }
    mp4_close(&m);
    fclose(f);
    return rc;
}

/* ---- fuzzing ---- */
typedef struct { const unsigned char *b; long n; } mem_t;
static int mrd(void *ctx, u64 off, void *buf, u32 n)
{
    mem_t *m = ctx;
    if (off >= (u64)m->n) return 0;
    if (n > (u64)m->n - off) n = (u32)((u64)m->n - off);
    memcpy(buf, m->b + off, n);
    return (int)n;
}
static u32 rs = 1;
static u32 rnd(u32 n) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return n ? rs % n : 0; }
static u32 sink;
static void touch(const h264_pic_t *p)
{
    for (int y = 0; y < p->height; y++) sink += p->y[y * p->ystride] + p->y[y * p->ystride + p->width - 1];
    u8 *o = malloc((size_t)p->width * p->height * 4);
    yuv420_to_bgrx(p, o, p->width * 4);
    sink += o[0];
    free(o);
}
static int fuzz(const char *kind, const char *in, int rounds)
{
    long n0; unsigned char *src = load(in, &n0);
    if (!src) return 1;
    long pics = 0, bad = 0, frames = 0;
    for (int it = 0; it < rounds; it++) {
        long n = n0;
        unsigned char *b = malloc((size_t)n);                      /* exact size: reads past the end are seen */
        memcpy(b, src, (size_t)n);
        /* the start of the file holds the headers: half the damage goes there */
        int k = 1 + (int)rnd(it & 1 ? 4 : 40);
        for (int i = 0; i < k; i++) {
            long at = (long)rnd(rnd(2) ? (u32)n : (u32)(n < 600 ? n : 600));
            switch (rnd(5)) {
            case 0: b[at] ^= (u8)(1 << rnd(8)); break;
            case 1: b[at] = (u8)rnd(256); break;
            case 2: b[at] = rnd(2) ? 0xFF : 0; break;
            case 3: { long l = 1 + (long)rnd(64); if (at + l < n) memmove(b + at, b + at + l, (size_t)(n - at - l)); break; }
            default: if (at + 4 <= n) { u32 v = rnd(3) ? rnd(300) : 0xFFFFFFFFu - rnd(300); b[at] = (u8)(v >> 24); b[at + 1] = (u8)(v >> 16); b[at + 2] = (u8)(v >> 8); b[at + 3] = (u8)v; }
            }
        }
        if (rnd(6) == 0) n = 1 + (long)rnd((u32)n);
        b = realloc(b, (size_t)n);
        h264_pic_t p;
        if (!strcmp(kind, "h264")) {
            h264dec_t *d = h264_new(1 + (it & 1));
            for (long i = 0, st = -1; i <= n; i++) {
                if (i < n && !(i + 3 <= n && !b[i] && !b[i + 1] && b[i + 2] == 1)) continue;
                if (st >= 0) { if (h264_nal(d, b + st, (u32)(i - st), 0) < 0) bad++; while (h264_output(d, &p, 0)) { touch(&p); pics++; } if (rnd(200) == 0) h264_reset(d); }
                st = i + 3;
                if (i < n) i += 2;
            }
            while (h264_output(d, &p, 1)) { touch(&p); pics++; }
            h264_free(d);
        } else {
            mem_t mm = { b, n };
            mp4_t m;
            if (mp4_open(&m, mrd, &mm, (u64)n)) { bad++; free(b); continue; }
            for (int t = 0; t < m.ntracks; t++) {
                mp4_track_t *tr = &m.t[t];
                h264dec_t *d = NULL; aacdec_t *a = NULL;
                int nl = 0;
                if (tr->type == 'v') { d = h264_new(1); if (tr->config) nl = h264_avcc(d, tr->config, tr->config_size); if (nl < 0) bad++; }
                else if (tr->config && !(a = aac_new(tr->config, tr->config_size))) bad++;
                for (u32 s = 0; s < tr->nsamples && s < 400; s++) {
                    u32 l = tr->samples[s].size > 1000000 ? 1000000 : tr->samples[s].size;
                    unsigned char *c = malloc(l ? l : 1);
                    l = (u32)mrd(&mm, tr->samples[s].off, c, l);
                    if (d) { if (h264_decode(d, c, l, nl > 0 ? nl : 4, tr->samples[s].pts) < 0) bad++; while (h264_output(d, &p, 0)) { touch(&p); pics++; } }
                    if (a) { static float pcm[1024 * AAC_MAXCH]; if (aac_decode(a, c, l, pcm)) bad++; frames++; sink += pcm[5] > 0; }
                    free(c);
                }
                if (d) { while (h264_output(d, &p, 1)) { touch(&p); pics++; } h264_free(d); }
                aac_free(a);
            }
            mp4_close(&m);
        }
        free(b);
    }
    free(src);
    printf("fuzz %s: %d rounds, %ld pictures and %ld AAC frames decoded, %ld errors reported (%u)\n", kind, rounds, pics, frames, bad, sink & 1);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 5 && !strcmp(argv[1], "fuzz")) { rs = argc > 5 ? (u32)atoi(argv[5]) | 1 : 1; return fuzz(argv[2], argv[3], atoi(argv[4])); }
    if (argc >= 4 && !strcmp(argv[1], "h264")) return do_h264(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 0);
    if (argc >= 4 && !strcmp(argv[1], "mp4")) return do_mp4(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 0);
    if (argc < 4) { fprintf(stderr, "usage: test_host mp3|jpeg|avi IN OUT\n"); return 2; }
    if (!strcmp(argv[1], "mp3")) {
        long n; unsigned char *b = load(argv[2], &n);
        if (!b) return 1;
        FILE *o = fopen(argv[3], "wb");
        int rate = 0, ch = 0, f = decode_mp3(b, n, o, &rate, &ch);
        fclose(o);
        printf("mp3 %d frames %d Hz %d ch\n", f, rate, ch);
        return f > 0 ? 0 : 1;
    }
    if (!strcmp(argv[1], "jpeg")) {
        long n; unsigned char *b = load(argv[2], &n);
        return b ? decode_jpeg(b, n, argv[3]) != 0 : 1;
    }
    if (!strcmp(argv[1], "avi")) {
        FILE *f = fopen(argv[2], "rb");
        if (!f) return 1;
        fseek(f, 0, SEEK_END); long size = ftell(f);
        avi_t a;
        if (avi_open(&a, frd, f, (u64)size)) { printf("avi: not parsed\n"); return 1; }
        printf("avi %ux%u %u frames %u us/frame, %d streams\n", a.width, a.height, a.total_frames, a.usec_per_frame, a.nstreams);
        char path[600];
        for (int i = 0; i < a.nstreams; i++) {
            avi_stream_t *s = &a.s[i];
            printf("stream %d type %c handler %.4s rate %u/%u chunks %u bytes %llu", i, s->type ? s->type : '-', (char *)&s->handler,
                   s->rate, s->scale, s->nchunks, (unsigned long long)s->bytes);
            if (s->type == 'a') printf(" tag 0x%x %u Hz %u ch", s->tag, s->srate, s->channels);
            if (s->type == 'v') printf(" %dx%d %.4s", s->width, s->height, (char *)&s->compression);
            printf("\n");
            if (s->type == 'a' && s->tag == 0x55) {                 /* the MP3 track: chunks joined, decoded */
                unsigned char *all = malloc(s->bytes + 16);
                u64 k = 0;
                for (u32 c = 0; c < s->nchunks; c++) k += (u64)frd(f, s->chunks[c].off, all + k, s->chunks[c].size);
                memset(all + k, 0, 16);
                snprintf(path, sizeof path, "%s/audio.raw", argv[3]);
                FILE *o = fopen(path, "wb");
                int rate = 0, ch = 0, fr = decode_mp3(all, (long)k, o, &rate, &ch);
                fclose(o);
                printf("audio: %d MP3 frames decoded\n", fr);
                free(all);
            }
            if (s->type == 'v') {
                u32 pick[3] = { 0, 1, s->nchunks - 1 };
                for (int j = 0; j < 3; j++) {
                    avi_chunk_t *c = &s->chunks[pick[j]];
                    unsigned char *b = malloc(c->size + 16);
                    frd(f, c->off, b, c->size);
                    snprintf(path, sizeof path, "%s/frame%u.jpg", argv[3], pick[j]);
                    FILE *o = fopen(path, "wb"); fwrite(b, 1, c->size, o); fclose(o);
                    snprintf(path, sizeof path, "%s/frame%u.raw", argv[3], pick[j]);
                    if (decode_jpeg(b, c->size, path)) return 1;
                    free(b);
                }
            }
        }
        avi_close(&a);
        fclose(f);
        return 0;
    }
    return 2;
}
