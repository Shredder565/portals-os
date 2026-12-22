/*
 * codec.h - shared by the decoders and parsers of win32/mf (mp3dec.c,
 * jpegdec.c, riff.c). They use nothing of Portals, so tests/media builds
 * them on the host with -DMF_HOST (unit tests against ffmpeg and Pillow).
 */
#ifndef PORTALS_MF_CODEC_H
#define PORTALS_MF_CODEC_H

#ifdef MF_HOST
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
#define codec_alloc(n) calloc(1, (n))
#define codec_free(p) free(p)
#else
#include "../../../src/user/user.h"
static inline void *codec_alloc(size_t n) { void *p = proc_alloc(n); if (p) memset(p, 0, n); return p; }
#define codec_free(p) proc_free(p)
#endif

/* ---- maths without libm (tables are computed once) ---- */
#define C_PI 3.14159265358979323846
static inline double c_sin(double x)
{
    double t = x / (2 * C_PI);                       /* reduce to [-pi, pi] */
    t -= (double)(s64)t;
    if (t > 0.5) t -= 1; else if (t < -0.5) t += 1;
    x = t * 2 * C_PI;
    if (x > C_PI / 2) x = C_PI - x; else if (x < -C_PI / 2) x = -C_PI - x;
    double x2 = x * x, s = x, term = x;
    for (int i = 1; i < 12; i++) { term *= -x2 / ((2 * i) * (2 * i + 1)); s += term; }
    return s;
}
static inline double c_cos(double x) { return c_sin(x + C_PI / 2); }
static inline double c_sqrt(double x) { return x > 0 ? __builtin_sqrt(x) : 0; }
static inline double c_exp2(double x)                /* 2^x */
{
    if (x < -1000) return 0;
    double fl = (double)(s64)x;
    if (fl > x) fl -= 1;
    double f = (x - fl) * 0.69314718055994530942, t = 1, s = 1;
    for (int i = 1; i < 18; i++) { t *= f / i; s += t; }
    union { double d; u64 u; } v; v.u = (u64)((s64)fl + 1023) << 52;
    return s * v.d;
}
static inline double c_cbrt(double x)                /* x >= 0 */
{
    if (x <= 0) return 0;
    double y = x > 1 ? x / 3 : 1;
    for (int i = 0; i < 200; i++) { double n = y - (y * y * y - x) / (3 * y * y); if (n == y) break; y = n; }
    return y;
}

/* ---- MP3 (mp3dec.c): MPEG-1/2/2.5 Audio Layer III ---- */
typedef struct mp3_hdr {
    u32 rate, bitrate;
    int channels, samples, bytes;   /* samples per channel in the frame; frame length in bytes */
    int lsf, mpeg25, mode, mode_ext, crc, sri;
} mp3_hdr_t;
typedef struct mp3dec mp3dec_t;
/* Parse a frame header at p (4 bytes); returns the frame length, 0 if none. */
int  mp3_header(const u8 *p, mp3_hdr_t *h);
/* Find the next frame: a header whose following frame starts with a header
 * too (or the data ends). Returns its offset, -1 if none. */
int  mp3_sync(const u8 *p, int n, mp3_hdr_t *h);
mp3dec_t *mp3_new(void);
void mp3_free(mp3dec_t *d);
void mp3_reset(mp3dec_t *d);                   /* after a seek: forget the bit reservoir and the filter state */
/* Decode one whole frame (len bytes from its header). pcm gets h.samples
 * interleaved frames of h.channels s16 samples. Returns the samples per
 * channel (0: not a frame). A frame whose bit reservoir is missing (just
 * after a seek) decodes to silence. */
int  mp3_decode(mp3dec_t *d, const u8 *frame, int len, s16 *pcm, mp3_hdr_t *h);

/* ---- JPEG (jpegdec.c): baseline (and extended 8-bit) Huffman JPEG ---- */
typedef struct jpeg_info { int width, height, components; } jpeg_info_t;
/* Read the size only. 0 ok. */
int  jpeg_info(const u8 *p, int n, jpeg_info_t *info);
/* Decode into 32-bit BGRX pixels (top-down, stride bytes per row, alpha
 * 255). Motion JPEG frames without their own Huffman tables use the
 * standard ones (AVI1). Returns 0, or a negative error. */
int  jpeg_decode(const u8 *p, int n, u8 *out, int stride, int maxw, int maxh, jpeg_info_t *info);

/* ---- RIFF (riff.c): AVI and WAV ---- */
#define AVI_MAX_STREAMS 4
typedef struct avi_chunk { u64 off; u32 size; u32 flags; } avi_chunk_t;   /* data offset in the file */
typedef struct avi_stream {
    int type;                       /* 'v' video, 'a' audio, 0 other */
    u32 handler;                    /* video fourcc: 'MJPG' ... */
    u32 scale, rate, start, length; /* time base: rate/scale per second */
    u32 samplesize;
    /* strf */
    u16 tag, channels, block, bits; /* audio: WAVEFORMATEX */
    u32 srate, avgbytes;
    u32 compression; int width, height, bitcount;   /* video: BITMAPINFOHEADER */
    u8 *extra; u32 extra_size;
    avi_chunk_t *chunks; u32 nchunks, cap;
    u64 bytes;                      /* sum of chunk sizes */
} avi_stream_t;
typedef struct avi {
    u32 usec_per_frame, total_frames, width, height;
    int nstreams;
    avi_stream_t s[AVI_MAX_STREAMS];
} avi_t;
/* read(ctx, offset, buf, n) -> bytes read */
typedef int (*riff_read_fn)(void *ctx, u64 off, void *buf, u32 n);
/* Parse an AVI file: headers, stream formats, the chunk index (idx1, or a
 * scan of the movi list, also of OpenDML AVIX parts). 0 ok. */
int  avi_open(avi_t *a, riff_read_fn rd, void *ctx, u64 size);
void avi_close(avi_t *a);
typedef struct wav {
    u16 tag, channels, block, bits;
    u32 rate, avgbytes;
    int is_float;
    u64 data_off, data_size;
} wav_t;
/* Parse a WAV file (PCM, float, WAVE_FORMAT_EXTENSIBLE, MP3 in WAV). 0 ok. */
int  wav_open(wav_t *w, riff_read_fn rd, void *ctx, u64 size);
#endif
