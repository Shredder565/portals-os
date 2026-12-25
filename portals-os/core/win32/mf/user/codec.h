/*
 * codec.h - shared by the decoders and parsers of win32/mf (mp3dec.c,
 * jpegdec.c, riff.c, h264*.c, aacdec.c, mp4.c). They use nothing of Portals, so tests/media builds
 * them on the host with -DMF_HOST (unit tests against ffmpeg and Pillow).
 */
#ifndef PORTALS_MF_CODEC_H
#define PORTALS_MF_CODEC_H

#ifdef PORTALS_WEB_BUILD                    /* the web engine (core/web) uses the JPEG decoder: plain C, no threads */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
#define codec_alloc(n) calloc(1, (n))
#define codec_free(p) free(p)
typedef struct { void *h; } codec_thread_t;
static inline int codec_cpus(void) { return 1; }
#elif defined(MF_HOST)
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
#include <pthread.h>
#include <unistd.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#define codec_alloc(n) calloc(1, (n))
#define codec_free(p) free(p)
/* a helper thread for the video decoder: futex waits, one thread */
typedef struct { pthread_t t; } codec_thread_t;
static inline int codec_thread_start(codec_thread_t *t, void *(*fn)(void *), void *arg) { return pthread_create(&t->t, NULL, fn, arg) == 0; }
static inline void codec_thread_join(codec_thread_t *t) { pthread_join(t->t, NULL); }
static inline void codec_wait(volatile u32 *a, u32 v) { syscall(SYS_futex, a, FUTEX_WAIT_PRIVATE, v, NULL, NULL, 0); }
static inline void codec_wake(volatile u32 *a) { syscall(SYS_futex, a, FUTEX_WAKE_PRIVATE, 64, NULL, NULL, 0); }
static inline int codec_cpus(void) { return (int)sysconf(_SC_NPROCESSORS_ONLN); }
#elif defined(PORTALS_PLAIN_DLL)       /* windowscodecs.dll (win32/wincodec): the JPEG decoder alone, no threads */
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
typedef struct { void *h; } codec_thread_t;
int  codec_thread_start(codec_thread_t *t, void *(*fn)(void *), void *arg);      /* mfplat.c */
void codec_thread_join(codec_thread_t *t);
int  codec_cpus(void);
static inline void codec_wait(volatile u32 *a, u32 v) { sys_futex_wait(a, v, 4, 0xFFFFFFFFu); }
static inline void codec_wake(volatile u32 *a) { sys_futex_wake(a, 1); }
#endif
/* PORTALS_H264=0 ./build.sh leaves the H.264 and AAC decoders out (patents: README.md) */
#ifndef PORTALS_H264
#define PORTALS_H264 1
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

/* ---- H.264 (h264*.c): Constrained Baseline, Main and High, progressive 8-bit 4:2:0 ---- */
#define H264_E_DATA (-1)            /* damaged or cut off: the picture is concealed, go on */
#define H264_E_UNSUPPORTED (-2)     /* interlaced, 10-bit, 4:2:2/4:4:4, slice groups, data partitioning ... */
#define H264_E_MEMORY (-3)
typedef struct h264dec h264dec_t;
typedef struct h264_info {
    int width, height;              /* after cropping */
    int profile, level;
    int full_range, matrix;         /* VUI: matrix_coefficients (2: not given) */
    int sar_w, sar_h;
    u32 num_units, time_scale;      /* 0: not given; frames per second = time_scale / (2 * num_units) */
} h264_info_t;
typedef struct h264_pic {
    const u8 *y, *u, *v;            /* valid until the next h264_* call */
    int ystride, cstride, width, height;
    int full_range, matrix;
    s64 pts;
} h264_pic_t;
h264dec_t *h264_new(int threads);                          /* 0: as many as there are CPUs (at most 2 are used) */
void h264_free(h264dec_t *d);
/* the avcC box: the parameter sets. Returns the length of the NAL length prefix (1-4), or an error */
int  h264_avcc(h264dec_t *d, const u8 *p, u32 n);
/* the size and format of the first sequence parameter set seen. 0, H264_E_UNSUPPORTED, or H264_E_DATA (none) */
int  h264_info(h264dec_t *d, h264_info_t *info);
int  h264_nal(h264dec_t *d, const u8 *nal, u32 n, s64 pts);     /* one NAL unit, without start code */
/* one access unit (an MP4 sample): NALs with nl-byte length prefixes, or Annex B start codes if nl is 0 */
int  h264_decode(h264dec_t *d, const u8 *p, u32 n, int nl, s64 pts);
int  h264_annexb(h264dec_t *d, const u8 *p, u32 n, s64 pts);     /* a piece of an Annex B stream, whole NALs */
/* the next picture in output order: 1, or 0 if more input is needed. flush: no more input will come */
int  h264_output(h264dec_t *d, h264_pic_t *pic, int flush);
void h264_reset(h264dec_t *d);                                  /* before decoding from another key frame */

/* YUV 4:2:0 -> BGRX (yuv.c). matrix: H.264 matrix_coefficients, 2 = by size (BT.601 below 720 lines, else BT.709) */
void yuv420_to_bgrx(const h264_pic_t *p, u8 *out, int stride);

/* ---- AAC (aacdec.c): AAC-LC, up to 7.1 channels ---- */
#define AAC_MAXCH 8
typedef struct aacdec aacdec_t;
/* asc: the AudioSpecificConfig. NULL if it is not AAC-LC (HE-AAC streams: their AAC-LC part) */
aacdec_t *aac_new(const u8 *asc, u32 n);
void aac_free(aacdec_t *a);
void aac_reset(aacdec_t *a);
void aac_format(const aacdec_t *a, u32 *rate, u32 *channels, u32 *mask);     /* mask: the WAVEFORMATEXTENSIBLE speakers */
/* one raw_data_block: 1024 frames, interleaved in WAVE speaker order, full scale +-1. 0, or -1 (damaged: silence or a repeat) */
int  aac_decode(aacdec_t *a, const u8 *p, u32 n, float *out);

/* ---- MP4 / MOV (mp4.c): ISO base media files, also fragmented ones ---- */
#define MP4_MAX_TRACKS 8
typedef struct mp4_sample { u64 off; s64 dts, pts; u32 size, key; } mp4_sample_t;    /* times in 100 ns, after the edit list */
typedef struct mp4_track {
    int type;                       /* 'v' video, 'a' audio */
    u32 codec;                      /* the sample entry: 'avc1', 'mp4a' ... little-endian FourCC */
    int oti;                        /* mp4a: the object type (0x40 AAC, 0x6B MP3) */
    u32 timescale;
    s64 duration;                   /* 100 ns */
    s64 end;                        /* what the edit list ends at (0: not given): samples past it are padding */
    int width, height;
    u32 rate, channels, bits;
    u8 *config; u32 config_size;    /* avcC contents, or the AudioSpecificConfig */
    mp4_sample_t *samples; u32 nsamples;
} mp4_track_t;
typedef struct mp4 { int ntracks; s64 duration; mp4_track_t t[MP4_MAX_TRACKS]; } mp4_t;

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
int  mp4_open(mp4_t *m, riff_read_fn rd, void *ctx, u64 size);          /* 0, -1 not an MP4 file or damaged, -2 out of memory */
void mp4_close(mp4_t *m);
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
