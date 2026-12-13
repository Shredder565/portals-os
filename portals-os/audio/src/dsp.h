/* Signal processing: volume curves, sample format conversion, channel
 * remixing and resampling. Everything is interleaved float internally. */
#ifndef PA_DSP_H
#define PA_DSP_H

#include "pulse.h"

#include <stddef.h>
#include <stdint.h>

/* --- volume: PulseAudio's cubic curve (NORM = 0x10000 = 100% = 0 dB) */
double vol_to_linear(uint32_t v);
uint32_t vol_from_linear(double lin);
double vol_to_db(uint32_t v);            /* -inf for 0 */
uint32_t vol_from_percent(double pct);
unsigned vol_percent(uint32_t v);        /* rounded, like pactl */
uint32_t cvol_avg(const cvolume *v);
uint32_t cvol_max(const cvolume *v);
void cvol_set(cvolume *v, unsigned channels, uint32_t value);
bool cvol_valid(const cvolume *v);

/* --- sample specs */
size_t sample_size(uint8_t format);      /* 0 = invalid */
bool ss_valid(const sample_spec *ss);
static inline size_t frame_size(const sample_spec *ss) { return sample_size(ss->format) * ss->channels; }
uint64_t bytes_to_usec(uint64_t bytes, const sample_spec *ss);
uint64_t usec_to_bytes(uint64_t usec, const sample_spec *ss); /* whole frames */
const char *format_name(uint8_t format);
int format_from_name(const char *name);  /* -1 if unknown */
void map_default(channel_map *m, unsigned channels);
bool map_valid(const channel_map *m);

/* bytes in `format` -> float; n = samples (frames x channels) */
void to_float(uint8_t format, const void *src, float *dst, size_t n);
void from_float(uint8_t format, const float *src, void *dst, size_t n);

/* --- channel remixing: out[f][o] = sum_i m[o][i] * in[f][i] */
typedef struct {
	unsigned in, out;
	bool identity;
	float m[CHANNELS_MAX][CHANNELS_MAX];
} remix;
void remix_init(remix *r, const channel_map *in, const channel_map *out);
void remix_run(const remix *r, const float *in, float *out, size_t frames);

/* --- resampler: windowed sinc (Kaiser), 32 taps at the lower rate,
 * 256 interpolated phases. Push input with rs_push, pull output with
 * rs_pull; rs_need says how much more input a given output needs. */
typedef struct {
	unsigned channels, in_rate, out_rate;
	double step;        /* input frames per output frame */
	double pos;         /* next output position, in input frames from buf[0] */
	int half;           /* kernel half width in input frames (0 = plain copy) */
	int phases;
	float *table;       /* (phases + 1) rows of 2*half taps */
	float *buf;         /* buffered input, interleaved */
	size_t frames, cap;
} resampler;

void rs_init(resampler *r, unsigned channels, unsigned in_rate, unsigned out_rate);
void rs_set_rates(resampler *r, unsigned in_rate, unsigned out_rate);
void rs_free(resampler *r);
void rs_reset(resampler *r);
void rs_push(resampler *r, const float *in, size_t frames);
size_t rs_pull(resampler *r, float *out, size_t max_frames);
size_t rs_need(const resampler *r, size_t out_frames);
/* input frames buffered but not yet turned into output (for latency) */
double rs_delay(const resampler *r);

/* --- mixing helpers */
/* dst[f][c] += src[f][c] * gain ramped from g0[c] to g1[c] across frames */
void mix_add_ramp(float *dst, const float *src, size_t frames, unsigned ch,
		  const float *g0, const float *g1);
void apply_ramp(float *buf, size_t frames, unsigned ch, const float *g0, const float *g1);
void clamp_buf(float *buf, size_t n);

#endif
