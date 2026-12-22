/* test_host.c - host-side driver for the decoders and parsers of win32/mf
 * (built by run-host.sh with -DMF_HOST; host_check.py compares the output
 * with ffmpeg's and Pillow's decodes):
 *   test_host mp3 IN.mp3 OUT.raw     decode an MP3 file to s16le
 *   test_host jpeg IN.jpg OUT.raw    decode a JPEG to BGRX
 *   test_host avi IN.avi OUTDIR      parse an AVI: print the streams, write
 *                                    OUTDIR/audio.raw (the MP3 track decoded
 *                                    from its chunks) and OUTDIR/frameN.jpg /
 *                                    frameN.raw for frames 0, 1 and the last */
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

int main(int argc, char **argv)
{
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
