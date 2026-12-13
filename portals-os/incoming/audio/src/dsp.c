/* Volume curves, sample formats, channel remixing and mixing. */
#include "dsp.h"
#include "util.h"

#include <math.h>
#include <string.h>

/* -------------------------------------------------------------- volume --- */

double vol_to_linear(uint32_t v)
{
	if (v == 0)
		return 0.0;
	double f = (double)v / VOLUME_NORM;
	return f * f * f;
}

uint32_t vol_from_linear(double lin)
{
	if (!(lin > 0.0))
		return 0;
	double v = cbrt(lin) * VOLUME_NORM;
	if (v >= VOLUME_MAX)
		return VOLUME_MAX;
	return (uint32_t)lround(v);
}

double vol_to_db(uint32_t v)
{
	if (v == 0)
		return -INFINITY;
	return 60.0 * log10((double)v / VOLUME_NORM);
}

uint32_t vol_from_percent(double pct)
{
	if (pct <= 0)
		return 0;
	double v = pct / 100.0 * VOLUME_NORM;
	return v >= VOLUME_MAX ? VOLUME_MAX : (uint32_t)lround(v);
}

unsigned vol_percent(uint32_t v)
{
	return (unsigned)(((uint64_t)v * 100 + VOLUME_NORM / 2) / VOLUME_NORM);
}

uint32_t cvol_avg(const cvolume *v)
{
	uint64_t s = 0;
	for (unsigned i = 0; i < v->channels; i++)
		s += v->values[i];
	return v->channels ? (uint32_t)(s / v->channels) : 0;
}

uint32_t cvol_max(const cvolume *v)
{
	uint32_t m = 0;
	for (unsigned i = 0; i < v->channels; i++)
		m = MAX(m, v->values[i]);
	return m;
}

void cvol_set(cvolume *v, unsigned channels, uint32_t value)
{
	v->channels = (uint8_t)channels;
	for (unsigned i = 0; i < channels; i++)
		v->values[i] = value;
}

bool cvol_valid(const cvolume *v)
{
	if (v->channels == 0 || v->channels > CHANNELS_MAX)
		return false;
	for (unsigned i = 0; i < v->channels; i++)
		if (v->values[i] > VOLUME_MAX)
			return false;
	return true;
}

/* ------------------------------------------------------- sample specs --- */

static const struct { const char *name; size_t size; } formats[FMT_MAX] = {
	[FMT_U8] = {"u8", 1}, [FMT_ALAW] = {"aLaw", 1}, [FMT_ULAW] = {"uLaw", 1},
	[FMT_S16LE] = {"s16le", 2}, [FMT_S16BE] = {"s16be", 2},
	[FMT_FLOAT32LE] = {"float32le", 4}, [FMT_FLOAT32BE] = {"float32be", 4},
	[FMT_S32LE] = {"s32le", 4}, [FMT_S32BE] = {"s32be", 4},
	[FMT_S24LE] = {"s24le", 3}, [FMT_S24BE] = {"s24be", 3},
	[FMT_S24_32LE] = {"s24-32le", 4}, [FMT_S24_32BE] = {"s24-32be", 4},
};

size_t sample_size(uint8_t format) { return format < FMT_MAX ? formats[format].size : 0; }
const char *format_name(uint8_t format) { return format < FMT_MAX ? formats[format].name : "invalid"; }

int format_from_name(const char *name)
{
	for (int i = 0; name && i < FMT_MAX; i++)
		if (strcmp(formats[i].name, name) == 0)
			return i;
	return -1;
}

bool ss_valid(const sample_spec *ss)
{
	return ss->format < FMT_MAX && ss->channels >= 1 && ss->channels <= CHANNELS_MAX &&
	       ss->rate >= 1 && ss->rate <= 768000;
}

uint64_t bytes_to_usec(uint64_t bytes, const sample_spec *ss)
{
	size_t fs = frame_size(ss);
	if (!fs || !ss->rate)
		return 0;
	return bytes / fs * 1000000u / ss->rate;
}

uint64_t usec_to_bytes(uint64_t usec, const sample_spec *ss)
{
	return usec * ss->rate / 1000000u * frame_size(ss);
}

void map_default(channel_map *m, unsigned channels)
{
	/* the same layouts as pa_channel_map_init_auto(..., PA_CHANNEL_MAP_DEFAULT) */
	static const uint8_t layouts[9][8] = {
		{0}, {POS_MONO}, {POS_FL, POS_FR}, {POS_FL, POS_FR, POS_FC},
		{POS_FL, POS_FR, POS_RL, POS_RR}, {POS_FL, POS_FR, POS_FC, POS_RL, POS_RR},
		{POS_FL, POS_FR, POS_FC, POS_LFE, POS_RL, POS_RR},
		{POS_FL, POS_FR, POS_FC, POS_LFE, POS_RC, POS_SL, POS_SR},
		{POS_FL, POS_FR, POS_FC, POS_LFE, POS_RL, POS_RR, POS_SL, POS_SR},
	};
	m->channels = (uint8_t)channels;
	for (unsigned i = 0; i < channels; i++)
		m->pos[i] = channels <= 8 ? layouts[channels][i] : (uint8_t)(POS_AUX0 + i);
}

bool map_valid(const channel_map *m)
{
	if (m->channels == 0 || m->channels > CHANNELS_MAX)
		return false;
	for (unsigned i = 0; i < m->channels; i++)
		if (m->pos[i] >= POS_MAX)
			return false;
	return true;
}

/* ---------------------------------------------------------- conversion --- */

static float alaw_to_float(uint8_t a)
{
	a ^= 0x55;
	int t = (a & 0x0f) << 4, seg = (a & 0x70) >> 4;
	t = seg == 0 ? t + 8 : seg == 1 ? t + 0x108 : (t + 0x108) << (seg - 1);
	return (float)((a & 0x80) ? t : -t) / 32768.0f;
}

static float ulaw_to_float(uint8_t u)
{
	u = ~u;
	int t = ((u & 0x0f) << 3) + 0x84;
	t <<= (u & 0x70) >> 4;
	return (float)((u & 0x80) ? 0x84 - t : t - 0x84) / 32768.0f;
}

static uint8_t float_to_ulaw(float f)
{
	int pcm = (int)lrintf(f * 32767.0f) >> 2; /* 14 bit */
	uint8_t mask = 0xff;
	if (pcm < 0) {
		pcm = -pcm;
		mask = 0x7f;
	}
	if (pcm > 8159)
		pcm = 8159;
	pcm += 33;
	int seg = 0;
	for (int v = pcm >> 6; v && seg < 7; v >>= 1)
		seg++;
	uint8_t uval = (uint8_t)((seg << 4) | ((pcm >> (seg + 1)) & 0x0f));
	return uval ^ mask;
}

static uint8_t float_to_alaw(float f)
{
	int pcm = (int)lrintf(f * 32767.0f) >> 3; /* 13 bit */
	uint8_t mask;
	if (pcm >= 0) {
		mask = 0xd5;
	} else {
		mask = 0x55;
		pcm = -pcm - 1;
	}
	if (pcm > 4095)
		pcm = 4095;
	int seg = 0;
	for (int v = pcm >> 5; v && seg < 7; v >>= 1)
		seg++;
	uint8_t aval = (uint8_t)(seg << 4);
	aval |= seg < 2 ? (pcm >> 1) & 0x0f : (pcm >> seg) & 0x0f;
	return aval ^ mask;
}

static inline uint32_t ld32(const uint8_t *p, bool be)
{
	return be ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]
		  : (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

static inline void st32(uint8_t *p, uint32_t v, bool be)
{
	if (be) {
		p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
	} else {
		p[3] = v >> 24; p[2] = v >> 16; p[1] = v >> 8; p[0] = v;
	}
}

static inline float clampf(float v) { return v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v; }

void to_float(uint8_t format, const void *src, float *dst, size_t n)
{
	const uint8_t *p = src;
	bool be = format == FMT_S16BE || format == FMT_FLOAT32BE || format == FMT_S32BE ||
		  format == FMT_S24BE || format == FMT_S24_32BE;
	switch (format) {
	case FMT_U8:
		for (size_t i = 0; i < n; i++)
			dst[i] = ((int)p[i] - 128) / 128.0f;
		break;
	case FMT_ALAW:
		for (size_t i = 0; i < n; i++)
			dst[i] = alaw_to_float(p[i]);
		break;
	case FMT_ULAW:
		for (size_t i = 0; i < n; i++)
			dst[i] = ulaw_to_float(p[i]);
		break;
	case FMT_S16LE:
	case FMT_S16BE:
		for (size_t i = 0; i < n; i++) {
			uint16_t v = be ? (uint16_t)(p[2 * i] << 8 | p[2 * i + 1])
					: (uint16_t)(p[2 * i + 1] << 8 | p[2 * i]);
			dst[i] = (int16_t)v / 32768.0f;
		}
		break;
	case FMT_FLOAT32LE:
	case FMT_FLOAT32BE:
		for (size_t i = 0; i < n; i++) {
			uint32_t v = ld32(p + 4 * i, be);
			float f;
			memcpy(&f, &v, 4);
			dst[i] = isfinite(f) ? f : 0.0f;
		}
		break;
	case FMT_S32LE:
	case FMT_S32BE:
		for (size_t i = 0; i < n; i++)
			dst[i] = (float)((int32_t)ld32(p + 4 * i, be) / 2147483648.0);
		break;
	case FMT_S24LE:
	case FMT_S24BE:
		for (size_t i = 0; i < n; i++) {
			const uint8_t *q = p + 3 * i;
			uint32_t v = be ? (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8
					: (uint32_t)q[2] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[0] << 8;
			dst[i] = (float)((int32_t)v / 2147483648.0);
		}
		break;
	case FMT_S24_32LE:
	case FMT_S24_32BE:
		for (size_t i = 0; i < n; i++)
			dst[i] = (float)((int32_t)(ld32(p + 4 * i, be) << 8) / 2147483648.0);
		break;
	default:
		memset(dst, 0, n * sizeof(float));
	}
}

static inline int32_t to_s32(float f)
{
	double d = (double)clampf(f) * 2147483648.0;
	if (d >= 2147483647.0)
		return INT32_MAX;
	return (int32_t)lrint(d);
}

void from_float(uint8_t format, const float *src, void *dst, size_t n)
{
	uint8_t *p = dst;
	bool be = format == FMT_S16BE || format == FMT_FLOAT32BE || format == FMT_S32BE ||
		  format == FMT_S24BE || format == FMT_S24_32BE;
	switch (format) {
	case FMT_U8:
		for (size_t i = 0; i < n; i++) {
			long v = lrintf(clampf(src[i]) * 127.0f) + 128;
			p[i] = (uint8_t)v;
		}
		break;
	case FMT_ALAW:
		for (size_t i = 0; i < n; i++)
			p[i] = float_to_alaw(clampf(src[i]));
		break;
	case FMT_ULAW:
		for (size_t i = 0; i < n; i++)
			p[i] = float_to_ulaw(clampf(src[i]));
		break;
	case FMT_S16LE:
	case FMT_S16BE:
		for (size_t i = 0; i < n; i++) {
			long v = lrintf(clampf(src[i]) * 32768.0f);
			uint16_t u = (uint16_t)(int16_t)(v > 32767 ? 32767 : v);
			if (be) {
				p[2 * i] = u >> 8; p[2 * i + 1] = (uint8_t)u;
			} else {
				p[2 * i] = (uint8_t)u; p[2 * i + 1] = u >> 8;
			}
		}
		break;
	case FMT_FLOAT32LE:
	case FMT_FLOAT32BE:
		for (size_t i = 0; i < n; i++) {
			uint32_t v;
			memcpy(&v, &src[i], 4);
			st32(p + 4 * i, v, be);
		}
		break;
	case FMT_S32LE:
	case FMT_S32BE:
		for (size_t i = 0; i < n; i++)
			st32(p + 4 * i, (uint32_t)to_s32(src[i]), be);
		break;
	case FMT_S24LE:
	case FMT_S24BE:
		for (size_t i = 0; i < n; i++) {
			uint32_t v = (uint32_t)to_s32(src[i]);
			uint8_t *q = p + 3 * i;
			if (be) {
				q[0] = v >> 24; q[1] = v >> 16; q[2] = v >> 8;
			} else {
				q[2] = v >> 24; q[1] = v >> 16; q[0] = v >> 8;
			}
		}
		break;
	case FMT_S24_32LE:
	case FMT_S24_32BE:
		for (size_t i = 0; i < n; i++)
			st32(p + 4 * i, (uint32_t)(to_s32(src[i]) >> 8), be);
		break;
	default:
		memset(dst, 0, n * sample_size(format));
	}
}

/* ------------------------------------------------------------- remixing --- */

static int side(uint8_t pos)
{
	switch (pos) {
	case POS_FL: case POS_RL: case POS_SL: case POS_FLC: case POS_TFL: case POS_TRL:
		return -1;
	case POS_FR: case POS_RR: case POS_SR: case POS_FRC: case POS_TFR: case POS_TRR:
		return 1;
	default:
		return 0;
	}
}

void remix_init(remix *r, const channel_map *in, const channel_map *out)
{
	memset(r, 0, sizeof(*r));
	r->in = in->channels;
	r->out = out->channels;
	if (in->channels == out->channels && memcmp(in->pos, out->pos, in->channels) == 0) {
		r->identity = true;
		return;
	}
	if (in->channels == 1) {               /* mono everywhere */
		for (unsigned o = 0; o < r->out; o++)
			r->m[o][0] = 1.0f;
		return;
	}
	if (out->channels == 1) {              /* average everything */
		for (unsigned i = 0; i < r->in; i++)
			r->m[0][i] = 1.0f / (float)r->in;
		return;
	}
	for (unsigned i = 0; i < r->in; i++) {
		uint8_t p = in->pos[i];
		bool done = false;
		for (unsigned o = 0; o < r->out; o++)
			if (out->pos[o] == p) {
				r->m[o][i] = 1.0f;
				done = true;
			}
		if (done || p == POS_LFE)          /* like PulseAudio: LFE is not spread */
			continue;
		int s = side(p);
		for (unsigned o = 0; o < r->out; o++) {
			int so = side(out->pos[o]);
			if (s != 0 && so == s && (out->pos[o] == POS_FL || out->pos[o] == POS_FR))
				r->m[o][i] = 1.0f;
			else if (s == 0 && (out->pos[o] == POS_FL || out->pos[o] == POS_FR))
				r->m[o][i] = 0.7071f;
		}
	}
	/* keep every output row at unity gain or below so a downmix can't clip */
	for (unsigned o = 0; o < r->out; o++) {
		float sum = 0;
		for (unsigned i = 0; i < r->in; i++)
			sum += r->m[o][i];
		if (sum > 1.0f)
			for (unsigned i = 0; i < r->in; i++)
				r->m[o][i] /= sum;
	}
}

void remix_run(const remix *r, const float *in, float *out, size_t frames)
{
	if (r->identity) {
		memmove(out, in, frames * r->in * sizeof(float));
		return;
	}
	for (size_t f = 0; f < frames; f++) {
		const float *x = in + f * r->in;
		float *y = out + f * r->out;
		for (unsigned o = 0; o < r->out; o++) {
			float s = 0;
			for (unsigned i = 0; i < r->in; i++)
				s += r->m[o][i] * x[i];
			y[o] = s;
		}
	}
}

/* --------------------------------------------------------------- mixing --- */

void mix_add_ramp(float *dst, const float *src, size_t frames, unsigned ch,
		  const float *g0, const float *g1)
{
	for (unsigned c = 0; c < ch; c++) {
		float g = g0[c], d = frames ? (g1[c] - g0[c]) / (float)frames : 0;
		if (d == 0) {
			if (g == 0)
				continue;
			for (size_t f = 0; f < frames; f++)
				dst[f * ch + c] += src[f * ch + c] * g;
		} else {
			for (size_t f = 0; f < frames; f++, g += d)
				dst[f * ch + c] += src[f * ch + c] * g;
		}
	}
}

void apply_ramp(float *buf, size_t frames, unsigned ch, const float *g0, const float *g1)
{
	for (unsigned c = 0; c < ch; c++) {
		float g = g0[c], d = frames ? (g1[c] - g0[c]) / (float)frames : 0;
		if (d == 0 && g == 1.0f)
			continue;
		for (size_t f = 0; f < frames; f++, g += d)
			buf[f * ch + c] *= g;
	}
}

void clamp_buf(float *buf, size_t n)
{
	for (size_t i = 0; i < n; i++)
		buf[i] = clampf(buf[i]);
}
