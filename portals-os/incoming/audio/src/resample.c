/* A small windowed-sinc resampler.
 *
 * Each output sample is a dot product of 2*half input samples with a
 * Kaiser-windowed sinc centred on the exact (fractional) input position.
 * The kernel is tabulated at 256 phases and interpolated linearly between
 * them. Its cutoff sits at 95% of the lower rate's Nyquist frequency, so
 * downsampling is anti-aliased (the kernel is stretched by in/out) and
 * upsampling suppresses images. Equal rates skip the filter entirely.
 * The position is kept as an exact fraction (ipos + fpos/out_rate), so
 * long streams don't drift. */
#include "dsp.h"
#include "util.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define HALF_TAPS 16      /* at the lower of the two rates: 32 taps */
#define PHASES 256
#define KAISER_BETA 6.5   /* about 68 dB stop-band attenuation */
#define CUTOFF 0.95       /* of the lower rate's Nyquist frequency */
#define MAX_HALF 128      /* caps the kernel for extreme downsampling */

/* the position, as an exact fraction, is stored in pos as ipos + fpos/out */
typedef struct { long ipos; uint64_t fpos; } fixpos;

static double bessel_i0(double x)
{
	double sum = 1, term = 1, q = x * x / 4;
	for (int k = 1; k < 50; k++) {
		term *= q / ((double)k * k);
		sum += term;
		if (term < sum * 1e-12)
			break;
	}
	return sum;
}

static void build_table(resampler *r)
{
	free(r->table);
	r->table = NULL;
	r->half = 0;
	if (r->in_rate == r->out_rate)
		return;
	double c = r->out_rate < r->in_rate ? (double)r->out_rate / r->in_rate : 1.0;
	int half = (int)ceil(HALF_TAPS / c);
	if (half > MAX_HALF)
		half = MAX_HALF;
	int taps = 2 * half;
	double fc = c * CUTOFF, i0b = bessel_i0(KAISER_BETA);
	r->half = half;
	r->phases = PHASES;
	r->table = xmalloc(sizeof(float) * (size_t)(PHASES + 1) * taps);
	for (int q = 0; q <= PHASES; q++) {
		float *row = r->table + (size_t)q * taps;
		double frac = (double)q / PHASES, sum = 0;
		for (int k = 0; k < taps; k++) {
			double t = (k - half + 1) - frac;
			double x = t / half;
			double w = fabs(x) >= 1.0 ? 0.0 : bessel_i0(KAISER_BETA * sqrt(1 - x * x)) / i0b;
			double s = t == 0 ? 1.0 : sin(M_PI * fc * t) / (M_PI * fc * t);
			row[k] = (float)(fc * s * w);
			sum += row[k];
		}
		for (int k = 0; k < taps; k++)   /* exact unity gain at DC */
			row[k] = (float)(row[k] / sum);
	}
}

static fixpos get_pos(const resampler *r)
{
	double ip = floor(r->pos);
	fixpos p = {(long)ip, (uint64_t)llround((r->pos - ip) * r->out_rate)};
	if (p.fpos >= r->out_rate) {
		p.ipos++;
		p.fpos -= r->out_rate;
	}
	return p;
}

/* pos is kept as a double for callers, but rebuilt from the exact pair on
 * each step: fpos is always an integer count of 1/out_rate input frames. */
static void set_pos(resampler *r, fixpos p) { r->pos = (double)p.ipos + (double)p.fpos / r->out_rate; }

static void prefill(resampler *r)
{
	size_t z = r->half > 0 ? (size_t)r->half - 1 : 0;
	r->frames = 0;
	if (z) {
		if (r->cap < z) {
			r->buf = xrealloc(r->buf, z * r->channels * sizeof(float));
			r->cap = z;
		}
		memset(r->buf, 0, z * r->channels * sizeof(float));
		r->frames = z;
	}
	r->pos = (double)z;
}

void rs_init(resampler *r, unsigned channels, unsigned in_rate, unsigned out_rate)
{
	memset(r, 0, sizeof(*r));
	r->channels = channels;
	r->in_rate = in_rate;
	r->out_rate = out_rate;
	r->step = (double)in_rate / out_rate;
	build_table(r);
	prefill(r);
}

void rs_set_rates(resampler *r, unsigned in_rate, unsigned out_rate)
{
	if (in_rate == r->in_rate && out_rate == r->out_rate)
		return;
	fixpos p = get_pos(r);
	int old_half = r->half;
	p.fpos = p.fpos * out_rate / r->out_rate;
	r->in_rate = in_rate;
	r->out_rate = out_rate;
	r->step = (double)in_rate / out_rate;
	build_table(r);
	/* keep the same input sample under the read position: pad or trim the
	 * history to the new kernel's size */
	long want = r->half > 0 ? r->half - 1 : 0, have = p.ipos;
	(void)old_half;
	if (want > have) {
		size_t add = (size_t)(want - have);
		if (r->cap < r->frames + add) {
			r->cap = r->frames + add;
			r->buf = xrealloc(r->buf, r->cap * r->channels * sizeof(float));
		}
		memmove(r->buf + add * r->channels, r->buf, r->frames * r->channels * sizeof(float));
		memset(r->buf, 0, add * r->channels * sizeof(float));
		r->frames += add;
		p.ipos += (long)add;
	} else if (have > want) {
		size_t drop = (size_t)(have - want);
		memmove(r->buf, r->buf + drop * r->channels, (r->frames - drop) * r->channels * sizeof(float));
		r->frames -= drop;
		p.ipos -= (long)drop;
	}
	set_pos(r, p);
}

void rs_free(resampler *r)
{
	free(r->table);
	free(r->buf);
	memset(r, 0, sizeof(*r));
}

void rs_reset(resampler *r) { prefill(r); }

void rs_push(resampler *r, const float *in, size_t frames)
{
	if (r->frames + frames > r->cap) {
		size_t cap = r->cap ? r->cap : 1024;
		while (cap < r->frames + frames)
			cap *= 2;
		r->buf = xrealloc(r->buf, cap * r->channels * sizeof(float));
		r->cap = cap;
	}
	memcpy(r->buf + r->frames * r->channels, in, frames * r->channels * sizeof(float));
	r->frames += frames;
}

size_t rs_pull(resampler *r, float *out, size_t max_frames)
{
	unsigned ch = r->channels, taps = 2 * (unsigned)r->half;
	fixpos p = get_pos(r);
	uint64_t istep = r->in_rate / r->out_rate, fstep = r->in_rate % r->out_rate;
	size_t n = 0;
	while (n < max_frames) {
		long i = p.ipos;
		if (i + r->half >= (long)r->frames)
			break;
		float *y = out + n * ch;
		if (!r->half) {
			memcpy(y, r->buf + (size_t)i * ch, ch * sizeof(float));
		} else {
			double ph = (double)p.fpos / r->out_rate * r->phases;
			int q = (int)ph;
			float w = (float)(ph - q);
			const float *a = r->table + (size_t)q * taps, *b = a + taps;
			const float *x = r->buf + (size_t)(i - r->half + 1) * ch;
			for (unsigned c = 0; c < ch; c++)
				y[c] = 0;
			for (unsigned k = 0; k < taps; k++) {
				float coef = a[k] + w * (b[k] - a[k]);
				const float *xs = x + (size_t)k * ch;
				for (unsigned c = 0; c < ch; c++)
					y[c] += coef * xs[c];
			}
		}
		n++;
		p.ipos += (long)istep;
		p.fpos += fstep;
		if (p.fpos >= r->out_rate) {
			p.fpos -= r->out_rate;
			p.ipos++;
		}
	}
	/* forget input that no future output can reach */
	long first = p.ipos - (r->half > 0 ? r->half - 1 : 0);
	if (first > 0) {
		size_t drop = MIN((size_t)first, r->frames);
		memmove(r->buf, r->buf + drop * ch, (r->frames - drop) * ch * sizeof(float));
		r->frames -= drop;
		p.ipos -= (long)drop;
	}
	set_pos(r, p);
	return n;
}

size_t rs_need(const resampler *r, size_t out_frames)
{
	if (!out_frames)
		return 0;
	fixpos p = get_pos(r);
	uint64_t k = out_frames - 1;
	uint64_t f = p.fpos + k * (r->in_rate % r->out_rate);
	long last = p.ipos + (long)(k * (r->in_rate / r->out_rate) + f / r->out_rate);
	long need = last + r->half + 1 - (long)r->frames;
	return need > 0 ? (size_t)need : 0;
}

double rs_delay(const resampler *r)
{
	double d = (double)r->frames - r->pos;
	return d > 0 ? d : 0;
}
