/*
 * dsp.c - the sample maths of the kernel mixer: format decoding/encoding,
 * a linear-interpolating resampler, mixing with gain into an int32
 * accumulator, clipping, and a sine for generated tones.
 *
 * Inside the mixer a sample is an int32 in 16-bit range (-32768..32767),
 * always stereo; mono sources are copied to both sides and only the first
 * two channels of a multi-channel source are used (milestone 1). Mixing
 * several streams adds them up in int32 (no overflow for any sane number of
 * streams) and only the final sum is clipped to int16.
 *
 * Uses nothing of the kernel, so tests/audio runs it on the host.
 */
#include "audio.h"

int dsp_fmt_ok(const audio_fmt_t *f)
{
    if (!f || f->rate < 1000 || f->rate > 192000 || f->channels < 1 || f->channels > 8) return 0;
    if (f->is_float) { if (f->bits != 32) return 0; }
    else if (f->bits != 8 && f->bits != 16 && f->bits != 24 && f->bits != 32) return 0;
    return f->block == f->channels * (f->bits / 8);
}

static s32 rd_sample(const audio_fmt_t *f, const u8 *p)
{
    if (f->is_float) {
        float v; memcpy(&v, p, 4);
        if (!(v == v)) return 0;                            /* NaN */
        if (v >= 1.0f) return 32767;
        if (v <= -1.0f) return -32768;
        return (s32)(v * 32767.0f);
    }
    switch (f->bits) {
    case 8:  return ((s32)p[0] - 128) << 8;
    case 16: return (s16)(p[0] | p[1] << 8);
    case 24: return (s32)((u32)p[0] << 8 | (u32)p[1] << 16 | (u32)p[2] << 24) >> 16;
    default: return (s32)((u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24) >> 16;
    }
}

int dsp_decode(const audio_fmt_t *f, const u8 *src, int frames, s32 *out)
{
    int bps = f->bits / 8;
    for (int i = 0; i < frames; i++, src += f->block) {
        s32 l = rd_sample(f, src);
        out[2 * i] = l;
        out[2 * i + 1] = f->channels > 1 ? rd_sample(f, src + bps) : l;
    }
    return frames;
}

static s32 clamp16(s32 v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : v; }

static void wr_sample(const audio_fmt_t *f, u8 *p, s32 v)
{
    v = clamp16(v);
    if (f->is_float) { float x = (float)v / 32768.0f; memcpy(p, &x, 4); return; }
    switch (f->bits) {
    case 8:  p[0] = (u8)((v >> 8) + 128); break;
    case 16: p[0] = (u8)v; p[1] = (u8)(v >> 8); break;
    case 24: p[0] = 0; p[1] = (u8)v; p[2] = (u8)(v >> 8); break;
    default: p[0] = 0; p[1] = 0; p[2] = (u8)v; p[3] = (u8)(v >> 8); break;
    }
}

int dsp_encode(const audio_fmt_t *f, const s32 *in, int frames, u8 *dst)
{
    int bps = f->bits / 8;
    for (int i = 0; i < frames; i++, dst += f->block) {
        s32 l = in[2 * i], r = in[2 * i + 1];
        if (f->channels == 1) { wr_sample(f, dst, (l + r) / 2); continue; }
        wr_sample(f, dst, l);
        wr_sample(f, dst + bps, r);
        for (int c = 2; c < f->channels; c++) wr_sample(f, dst + c * bps, 0);
    }
    return frames;
}

/* ---- resampler ------------------------------------------------------------ */
#define ONE (1ull << 32)

void dsp_rs_init(dsp_rs_t *r, u32 in_rate, u32 out_rate)
{
    r->step = out_rate ? ((u64)in_rate << 32) / out_rate : ONE;
    r->frac = ONE;                                          /* the first output takes an input frame */
    r->prev[0] = r->prev[1] = r->cur[0] = r->cur[1] = 0;
}

int dsp_rs_need(const dsp_rs_t *r, int out_n)
{
    if (out_n <= 0) return 0;
    return (int)((r->frac + (u64)(out_n - 1) * r->step) >> 32);
}

int dsp_rs_run(dsp_rs_t *r, const s32 *in, int in_n, int *used, s32 *out, int out_n)
{
    int k = 0, o = 0;
    for (; o < out_n; o++) {
        while (r->frac >= ONE) {
            if (k >= in_n) goto done;
            r->prev[0] = r->cur[0]; r->prev[1] = r->cur[1];
            r->cur[0] = in[2 * k]; r->cur[1] = in[2 * k + 1];
            k++;
            r->frac -= ONE;
        }
        s64 f = (s64)(r->frac >> 16);                       /* 0..65535 */
        out[2 * o]     = r->prev[0] + (s32)(((s64)(r->cur[0] - r->prev[0]) * f) >> 16);
        out[2 * o + 1] = r->prev[1] + (s32)(((s64)(r->cur[1] - r->prev[1]) * f) >> 16);
        r->frac += r->step;
    }
done:
    if (used) *used = k;
    return o;
}

/* ---- mixing ------------------------------------------------------------------ */
void dsp_mix(s32 *acc, const s32 *in, int n, u32 gain_l, u32 gain_r)
{
    if (gain_l == 65536 && gain_r == 65536) {
        for (int i = 0; i < 2 * n; i++) acc[i] += in[i];
        return;
    }
    for (int i = 0; i < n; i++) {
        acc[2 * i]     += (s32)(((s64)in[2 * i] * gain_l) >> 16);
        acc[2 * i + 1] += (s32)(((s64)in[2 * i + 1] * gain_r) >> 16);
    }
}

int dsp_clip16(const s32 *acc, s16 *out, int n_frames)
{
    int clipped = 0;
    for (int i = 0; i < 2 * n_frames; i++) {
        s32 v = acc[i];
        if (v > 32767) { v = 32767; clipped++; }
        else if (v < -32768) { v = -32768; clipped++; }
        out[i] = (s16)v;
    }
    return clipped;
}

/* ---- sine (Taylor series on a quarter wave) ------------------------------------- */
s32 dsp_sin(u32 phase)
{
    const double half_pi = 1.57079632679489661923;
    u32 q = phase >> 30;
    double t = (double)(phase & 0x3FFFFFFFu) * (half_pi / 1073741824.0), t2 = t * t, v;
    if (q & 1)          /* cos(t) */
        v = 1 - t2 / 2 * (1 - t2 / 12 * (1 - t2 / 30 * (1 - t2 / 56 * (1 - t2 / 90 * (1 - t2 / 132)))));
    else                /* sin(t) */
        v = t * (1 - t2 / 6 * (1 - t2 / 20 * (1 - t2 / 42 * (1 - t2 / 72 * (1 - t2 / 110)))));
    if (q & 2) v = -v;
    return (s32)(v * 32767.0 + (v >= 0 ? 0.5 : -0.5));
}
