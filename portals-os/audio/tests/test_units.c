/* Unit tests: volume curves, the tagstruct encoding (against golden bytes
 * and, when it is installed, against libpulse's own encoder), sample
 * formats, remixing, mixing and the resampler's quality. */
#include "dsp.h"
#include "pulse.h"
#include "util.h"

#include <dlfcn.h>
#include <glob.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fputc('\n', stderr); \
	} \
} while (0)

/* ------------------------------------------------------------- volume --- */

static void test_volume(void)
{
	CHECK(vol_to_linear(VOLUME_NORM) == 1.0, "100%% is unity");
	CHECK(vol_to_linear(0) == 0.0, "0 is silent");
	CHECK(vol_from_linear(0.125) == VOLUME_NORM / 2, "cubic: 0.125 -> 50%% (%u)", vol_from_linear(0.125));
	CHECK(fabs(vol_to_db(VOLUME_NORM / 2) - -18.0618) < 0.001, "50%% = -18.06 dB (%f)", vol_to_db(VOLUME_NORM / 2));
	CHECK(vol_percent(vol_from_percent(60)) == 60, "60%% round trip");
	CHECK(vol_from_percent(60) == 39322, "pactl's 60%% is 39322 (%u)", vol_from_percent(60));
	for (uint32_t v = 0; v <= 2 * VOLUME_NORM; v += 997) {
		uint32_t back = vol_from_linear(vol_to_linear(v));
		CHECK(back == v || back + 1 == v || back == v + 1, "linear round trip %u -> %u", v, back);
	}
	cvolume cv;
	cvol_set(&cv, 2, 100);
	cv.values[1] = 300;
	CHECK(cvol_avg(&cv) == 200 && cvol_max(&cv) == 300, "avg/max");
	CHECK(cvol_valid(&cv), "valid");
	cv.values[0] = VOLUME_MAX + 1;
	CHECK(!cvol_valid(&cv), "too loud is invalid");
}

/* ---------------------------------------------------------- tagstruct --- */

static void build(tsw *t, proplist *p)
{
	sample_spec ss = {FMT_S16LE, 2, 44100};
	channel_map map = {2, {POS_FL, POS_FR}};
	cvolume cv = {2, {VOLUME_NORM, 0x8000}};
	tw_init(t);
	tw_u32(t, 0x12345678);
	tw_str(t, "ab");
	tw_str(t, NULL);
	tw_bool(t, true);
	tw_bool(t, false);
	tw_u8(t, 7);
	tw_u64(t, 0x0102030405060708ull);
	tw_s64(t, -2);
	tw_usec(t, 1000000);
	tw_ss(t, &ss);
	tw_map(t, &map);
	tw_cvol(t, &cv);
	tw_arb(t, "xyz", 3);
	tw_props(t, p);
	tw_tv(t, 5000007);
	tw_vol(t, VOLUME_NORM);
}

static const uint8_t golden[] = {
	'L', 0x12, 0x34, 0x56, 0x78,
	't', 'a', 'b', 0,
	'N',
	'1', '0',
	'B', 7,
	'R', 1, 2, 3, 4, 5, 6, 7, 8,
	'r', 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe,
	'U', 0, 0, 0, 0, 0, 0x0f, 0x42, 0x40,
	'a', 3, 2, 0, 0, 0xac, 0x44,
	'm', 2, 1, 2,
	'v', 2, 0, 1, 0, 0, 0, 0, 0x80, 0,
	'x', 0, 0, 0, 3, 'x', 'y', 'z',
	'P', 't', 'm', 'e', 'd', 'i', 'a', '.', 'n', 'a', 'm', 'e', 0,
	'L', 0, 0, 0, 2, 'x', 0, 0, 0, 2, 'Q', 0, 'N',
	'T', 0, 0, 0, 5, 0, 0, 0, 7,
	'V', 0, 1, 0, 0,
};

static void dump_diff(const uint8_t *a, size_t na, const uint8_t *b, size_t nb)
{
	for (size_t i = 0; i < MAX(na, nb); i++)
		if (i >= na || i >= nb || a[i] != b[i]) {
			fprintf(stderr, "  first difference at byte %zu\n", i);
			return;
		}
}

static void test_tagstruct(void)
{
	proplist p = {0};
	pl_sets(&p, "media.name", "Q");
	tsw t;
	build(&t, &p);
	CHECK(t.len == sizeof(golden) && !memcmp(t.data, golden, t.len), "encoding matches the golden bytes");
	if (t.len != sizeof(golden) || memcmp(t.data, golden, t.len))
		dump_diff(t.data, t.len, golden, sizeof(golden));

	tsr r;
	tr_init(&r, t.data, t.len);
	sample_spec ss;
	channel_map map;
	cvolume cv;
	uint32_t n;
	proplist q = {0};
	CHECK(tr_u32(&r) == 0x12345678, "u32");
	CHECK(!strcmp(tr_str(&r), "ab"), "string");
	CHECK(tr_str(&r) == NULL && !r.err, "null string");
	CHECK(tr_bool(&r) == true && tr_bool(&r) == false, "bools");
	CHECK(tr_u8(&r) == 7, "u8");
	CHECK(tr_u64(&r) == 0x0102030405060708ull, "u64");
	CHECK(tr_s64(&r) == -2, "s64");
	CHECK(tr_usec(&r) == 1000000, "usec");
	tr_ss(&r, &ss);
	CHECK(ss.format == FMT_S16LE && ss.channels == 2 && ss.rate == 44100, "sample spec");
	tr_map(&r, &map);
	CHECK(map.channels == 2 && map.pos[0] == POS_FL && map.pos[1] == POS_FR, "channel map");
	tr_cvol(&r, &cv);
	CHECK(cv.channels == 2 && cv.values[0] == VOLUME_NORM && cv.values[1] == 0x8000, "cvolume");
	const uint8_t *a = tr_arb(&r, &n);
	CHECK(n == 3 && !memcmp(a, "xyz", 3), "arbitrary");
	tr_props(&r, &q);
	CHECK(q.n == 1 && pl_gets(&q, "media.name") && !strcmp(pl_gets(&q, "media.name"), "Q"), "proplist");
	CHECK(tr_tv(&r) == 5000007, "timeval");
	CHECK(tr_vol(&r) == VOLUME_NORM, "volume");
	CHECK(tr_eof(&r) && !r.err, "all read");
	/* a wrong tag is an error, and stays one */
	tr_init(&r, t.data, t.len);
	tr_str(&r);
	CHECK(r.err, "u32 read as a string fails");
	CHECK(tr_u32(&r) == 0 && r.err, "errors stick");
	/* a truncated string is an error, not an overread */
	uint8_t bad[] = {'t', 'a', 'b'};
	tr_init(&r, bad, sizeof(bad));
	CHECK(tr_str(&r) == NULL && r.err, "unterminated string");
	uint8_t bigmap[] = {'m', 40};
	tr_init(&r, bigmap, sizeof(bigmap));
	tr_map(&r, &map);
	CHECK(r.err, "a channel map with 40 channels is refused");

	/* a packet header */
	uint8_t h[FRAME_HEADER];
	frame_header(h, 0x10, CONTROL_CHANNEL, -1, 0x80);
	static const uint8_t gh[FRAME_HEADER] = {0, 0, 0, 0x10, 0xff, 0xff, 0xff, 0xff,
						 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0x80};
	CHECK(!memcmp(h, gh, FRAME_HEADER), "frame header");

	/* what libpulse sends first: AUTH (version 35 with SHM and memfd flags) */
	uint8_t auth[5 + 5 + 5 + 5 + 256] = {'L', 0, 0, 0, CMD_AUTH, 'L', 0, 0, 0, 0,
					     'L', 0xc0, 0, 0, 35, 'x', 0, 0, 1, 0};
	tr_init(&r, auth, sizeof(auth));
	CHECK(tr_u32(&r) == CMD_AUTH && tr_u32(&r) == 0, "auth header");
	uint32_t v = tr_u32(&r);
	CHECK((v & 0xffff) == 35 && (v & 0x80000000u) && (v & 0x40000000u), "auth version and flags");
	tr_arb(&r, &n);
	CHECK(n == 256 && tr_eof(&r) && !r.err, "auth cookie");
	tw_free(&t);
	pl_free(&p);
	pl_free(&q);

	/* proplist update modes */
	proplist x = {0}, y = {0};
	pl_sets(&x, "a", "1");
	pl_sets(&x, "b", "2");
	pl_sets(&y, "b", "3");
	pl_sets(&y, "c", "4");
	pl_update(&x, PROPLIST_MERGE, &y);
	CHECK(!strcmp(pl_gets(&x, "b"), "2") && !strcmp(pl_gets(&x, "c"), "4"), "merge keeps");
	pl_update(&x, PROPLIST_REPLACE, &y);
	CHECK(!strcmp(pl_gets(&x, "b"), "3"), "replace replaces");
	pl_update(&x, PROPLIST_SET, &y);
	CHECK(x.n == 2 && !pl_gets(&x, "a"), "set sets");
	pl_unset(&x, "b");
	CHECK(x.n == 1 && !pl_gets(&x, "b"), "unset");
	pl_free(&x);
	pl_free(&y);
}

/* The same values written by libpulse's own tagstruct code (from the
 * private libpulsecommon library) must give the same bytes. */
static void test_against_libpulse(void)
{
	glob_t g;
	if (glob("/usr/lib/*/pulseaudio/libpulsecommon-*.so", 0, NULL, &g) != 0 || !g.gl_pathc) {
		printf("skip: libpulsecommon not installed\n");
		return;
	}
	void *pulse = dlopen("libpulse.so.0", RTLD_NOW | RTLD_GLOBAL);
	void *common = dlopen(g.gl_pathv[0], RTLD_NOW);
	globfree(&g);
	if (!pulse || !common) {
		printf("skip: can't load libpulse (%s)\n", dlerror());
		return;
	}
#define SYM(lib, name) void *name = dlsym(lib, #name); if (!name) { printf("skip: no %s\n", #name); return; }
	SYM(common, pa_tagstruct_new);
	SYM(common, pa_tagstruct_free);
	SYM(common, pa_tagstruct_data);
	SYM(common, pa_tagstruct_putu32);
	SYM(common, pa_tagstruct_puts);
	SYM(common, pa_tagstruct_put_boolean);
	SYM(common, pa_tagstruct_putu8);
	SYM(common, pa_tagstruct_putu64);
	SYM(common, pa_tagstruct_puts64);
	SYM(common, pa_tagstruct_put_usec);
	SYM(common, pa_tagstruct_put_sample_spec);
	SYM(common, pa_tagstruct_put_channel_map);
	SYM(common, pa_tagstruct_put_cvolume);
	SYM(common, pa_tagstruct_put_arbitrary);
	SYM(common, pa_tagstruct_put_proplist);
	SYM(common, pa_tagstruct_put_timeval);
	SYM(common, pa_tagstruct_put_volume);
	SYM(common, pa_tagstruct_put_format_info);
	SYM(pulse, pa_proplist_new);
	SYM(pulse, pa_proplist_sets);
	SYM(pulse, pa_proplist_free);
	SYM(pulse, pa_format_info_new);
	SYM(pulse, pa_format_info_free);
#undef SYM
	void *t = ((void *(*)(void))pa_tagstruct_new)();
	void *pl = ((void *(*)(void))pa_proplist_new)();
	((int (*)(void *, const char *, const char *))pa_proplist_sets)(pl, "media.name", "Q");
	sample_spec ss = {FMT_S16LE, 2, 44100};
	channel_map map = {2, {POS_FL, POS_FR}};
	cvolume cv = {2, {VOLUME_NORM, 0x8000}};
	/* pa_sample_spec is {int format; uint32 rate; uint8 channels} */
	struct { int format; uint32_t rate; uint8_t channels; } pss = {FMT_S16LE, 44100, 2};
	struct { uint8_t channels; int map[32]; } pmap = {2, {POS_FL, POS_FR}};
	struct { long tv_sec, tv_usec; } tv = {5, 7};
	(void)ss; (void)map;
	((void (*)(void *, uint32_t))pa_tagstruct_putu32)(t, 0x12345678);
	((void (*)(void *, const char *))pa_tagstruct_puts)(t, "ab");
	((void (*)(void *, const char *))pa_tagstruct_puts)(t, NULL);
	((void (*)(void *, int))pa_tagstruct_put_boolean)(t, 1);
	((void (*)(void *, int))pa_tagstruct_put_boolean)(t, 0);
	((void (*)(void *, uint8_t))pa_tagstruct_putu8)(t, 7);
	((void (*)(void *, uint64_t))pa_tagstruct_putu64)(t, 0x0102030405060708ull);
	((void (*)(void *, int64_t))pa_tagstruct_puts64)(t, -2);
	((void (*)(void *, uint64_t))pa_tagstruct_put_usec)(t, 1000000);
	((void (*)(void *, const void *))pa_tagstruct_put_sample_spec)(t, &pss);
	((void (*)(void *, const void *))pa_tagstruct_put_channel_map)(t, &pmap);
	((void (*)(void *, const void *))pa_tagstruct_put_cvolume)(t, &cv);
	((void (*)(void *, const void *, size_t))pa_tagstruct_put_arbitrary)(t, "xyz", 3);
	((void (*)(void *, const void *))pa_tagstruct_put_proplist)(t, pl);
	((void (*)(void *, const void *))pa_tagstruct_put_timeval)(t, &tv);
	((void (*)(void *, uint32_t))pa_tagstruct_put_volume)(t, VOLUME_NORM);
	size_t len;
	const uint8_t *data = ((const uint8_t *(*)(void *, size_t *))pa_tagstruct_data)(t, &len);
	bool same = len == sizeof(golden) && !memcmp(data, golden, len);
	CHECK(same, "libpulse writes the golden bytes too");
	if (!same) {
		dump_diff(data, len, golden, sizeof(golden));
		for (size_t i = 0; i < len; i++)
			fprintf(stderr, "%02x%s", data[i], i % 16 == 15 ? "\n" : " ");
		fputc('\n', stderr);
	}

	/* a format info: libpulse's and ours */
	void *t2 = ((void *(*)(void))pa_tagstruct_new)();
	struct { int encoding; void *plist; } *fi = ((void *(*)(void))pa_format_info_new)();
	fi->encoding = ENCODING_PCM;
	((void (*)(void *, const void *))pa_tagstruct_put_format_info)(t2, fi);
	const uint8_t *d2 = ((const uint8_t *(*)(void *, size_t *))pa_tagstruct_data)(t2, &len);
	tsw ours;
	tw_init(&ours);
	tw_format(&ours, ENCODING_PCM, NULL);
	CHECK(len == ours.len && !memcmp(d2, ours.data, len), "format info matches libpulse");
	tw_free(&ours);
	((void (*)(void *))pa_format_info_free)(fi);
	((void (*)(void *))pa_tagstruct_free)(t2);
	((void (*)(void *))pa_tagstruct_free)(t);
	((void (*)(void *))pa_proplist_free)(pl);
	if (same)
		printf("ok: our tagstruct bytes equal libpulse's\n");
}

/* ------------------------------------------------------------ formats --- */

static void test_formats(void)
{
	float in[9] = {0, 0.5f, -0.5f, 0.999f, -1.0f, 0.25f, -0.125f, 0.01f, -0.75f}, out[9];
	uint8_t buf[9 * 4];
	struct { uint8_t f; float tol; } fm[] = {
		{FMT_S16LE, 1.0f / 32000}, {FMT_S16BE, 1.0f / 32000}, {FMT_FLOAT32LE, 0},
		{FMT_FLOAT32BE, 0}, {FMT_S32LE, 1e-6f}, {FMT_S32BE, 1e-6f}, {FMT_S24LE, 1e-6f},
		{FMT_S24BE, 1e-6f}, {FMT_S24_32LE, 1e-6f}, {FMT_S24_32BE, 1e-6f}, {FMT_U8, 1.0f / 100},
		{FMT_ALAW, 0.035f}, {FMT_ULAW, 0.035f},
	};
	for (size_t k = 0; k < ARRAY_LEN(fm); k++) {
		from_float(fm[k].f, in, buf, 9);
		to_float(fm[k].f, buf, out, 9);
		float worst = 0;
		for (int i = 0; i < 9; i++) {
			float e = fabsf(out[i] - in[i]);
			if (fm[k].f == FMT_ALAW || fm[k].f == FMT_ULAW)
				e = e / (fabsf(in[i]) + 0.01f) * 0.01f;   /* relative for log formats */
			worst = MAX(worst, e);
		}
		CHECK(worst <= fm[k].tol, "%s round trip error %g", format_name(fm[k].f), worst);
	}
	/* s16le bytes for 0.5 are 00 40 */
	float h = 0.5f;
	from_float(FMT_S16LE, &h, buf, 1);
	CHECK(buf[0] == 0x00 && buf[1] == 0x40, "s16le 0.5");
	/* clipping, not wrapping */
	float loud[2] = {1.7f, -3.0f};
	from_float(FMT_S16LE, loud, buf, 2);
	to_float(FMT_S16LE, buf, out, 2);
	CHECK(out[0] > 0.99f && out[1] <= -0.99f, "clipped");
	sample_spec ss = {FMT_S16LE, 2, 48000};
	CHECK(frame_size(&ss) == 4 && bytes_to_usec(192000, &ss) == 1000000 &&
	      usec_to_bytes(20000, &ss) == 3840, "byte/time maths");
	CHECK(format_from_name("float32le") == FMT_FLOAT32LE && format_from_name("x") == -1, "names");
}

/* ------------------------------------------------------- remix / mix --- */

static void test_remix(void)
{
	channel_map mono, st, five1;
	map_default(&mono, 1);
	map_default(&st, 2);
	map_default(&five1, 6);
	remix r;
	float in[6] = {0.5f}, out[6];
	remix_init(&r, &mono, &st);
	remix_run(&r, in, out, 1);
	CHECK(out[0] == 0.5f && out[1] == 0.5f, "mono -> both");
	float s[2] = {0.2f, 0.6f};
	remix_init(&r, &st, &mono);
	remix_run(&r, s, out, 1);
	CHECK(fabsf(out[0] - 0.4f) < 1e-6f, "stereo -> mono average");
	remix_init(&r, &st, &st);
	CHECK(r.identity, "same layout is a copy");
	remix_init(&r, &five1, &st);
	float all[6] = {1, 1, 1, 1, 1, 1};
	remix_run(&r, all, out, 1);
	CHECK(out[0] <= 1.0001f && out[1] <= 1.0001f && out[0] > 0.5f, "5.1 downmix doesn't clip (%f %f)", out[0], out[1]);
	float only_left[6] = {1, 0, 0, 0, 0, 0};
	remix_run(&r, only_left, out, 1);
	CHECK(out[0] > 0.3f && out[1] == 0, "left stays left");

	/* mixing with a gain ramp */
	float dst[8] = {0}, src[8] = {1, 1, 1, 1, 1, 1, 1, 1}, g0[2] = {0, 1}, g1[2] = {1, 1};
	mix_add_ramp(dst, src, 4, 2, g0, g1);
	CHECK(dst[0] == 0 && dst[6] > 0.7f && dst[6] < 0.8f && dst[1] == 1, "ramp from 0 to 1");
	float sum[2] = {0.75f, -2.0f};
	clamp_buf(sum, 2);
	CHECK(sum[0] == 0.75f && sum[1] == -1.0f, "clamp");
}

/* ----------------------------------------------------------- resampler --- */

/* least-squares fit of a*cos + b*sin + c at a known frequency; returns the
 * amplitude, *snr_db = fit vs residual */
static double fit_sine(const float *x, size_t n, unsigned stride, double hz, double rate, double *snr_db)
{
	double s[3][3] = {{0}}, v[3] = {0};
	for (size_t i = 0; i < n; i++) {
		double w = 2 * M_PI * hz * i / rate, b[3] = {cos(w), sin(w), 1};
		for (int r = 0; r < 3; r++) {
			v[r] += b[r] * x[i * stride];
			for (int k = 0; k < 3; k++)
				s[r][k] += b[r] * b[k];
		}
	}
	/* solve 3x3 by Cramer's rule */
	double det = s[0][0] * (s[1][1] * s[2][2] - s[1][2] * s[2][1]) -
		     s[0][1] * (s[1][0] * s[2][2] - s[1][2] * s[2][0]) +
		     s[0][2] * (s[1][0] * s[2][1] - s[1][1] * s[2][0]);
	double co[3];
	for (int k = 0; k < 3; k++) {
		double m[3][3];
		memcpy(m, s, sizeof(m));
		for (int r = 0; r < 3; r++)
			m[r][k] = v[r];
		co[k] = (m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
			 m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
			 m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0])) / det;
	}
	double sig = 0, res = 0;
	for (size_t i = 0; i < n; i++) {
		double w = 2 * M_PI * hz * i / rate;
		double f = co[0] * cos(w) + co[1] * sin(w) + co[2];
		sig += f * f;
		res += (x[i * stride] - f) * (x[i * stride] - f);
	}
	if (snr_db)
		*snr_db = 10 * log10(sig / (res + 1e-30));
	return hypot(co[0], co[1]);
}

static float *sine(size_t frames, unsigned ch, double hz, double rate, double amp)
{
	float *b = xmalloc(sizeof(float) * frames * ch);
	for (size_t i = 0; i < frames; i++)
		for (unsigned c = 0; c < ch; c++)
			b[i * ch + c] = (float)(amp * sin(2 * M_PI * hz * i / rate));
	return b;
}

static size_t run_rs(unsigned in_rate, unsigned out_rate, const float *in, size_t frames,
		     unsigned ch, float **out)
{
	resampler r;
	rs_init(&r, ch, in_rate, out_rate);
	size_t cap = (size_t)((double)frames * out_rate / in_rate) + 64, n = 0;
	*out = xmalloc(sizeof(float) * cap * ch);
	/* odd chunk sizes on purpose */
	for (size_t done = 0; done < frames;) {
		size_t k = MIN(frames - done, (size_t)(97 + done % 389));
		rs_push(&r, in + done * ch, k);
		done += k;
		n += rs_pull(&r, *out + n * ch, cap - n);
	}
	rs_free(&r);
	return n;
}

static double rms(const float *x, size_t n, unsigned stride)
{
	double s = 0;
	for (size_t i = 0; i < n; i++)
		s += (double)x[i * stride] * x[i * stride];
	return sqrt(s / (double)n);
}

static void test_resampler(void)
{
	float *out;
	/* equal rates: an exact copy, no delay */
	float *in = sine(1000, 2, 1000, 48000, 0.5);
	size_t n = run_rs(48000, 48000, in, 1000, 2, &out);
	CHECK(n == 1000 && !memcmp(in, out, sizeof(float) * 2000), "48k -> 48k is a copy");
	free(in);
	free(out);

	struct { unsigned from, to; double hz, min_snr, max_gain_db; } pass[] = {
		{44100, 48000, 1000, 70, 0.05}, {44100, 48000, 10000, 60, 0.1},
		{44100, 48000, 16000, 50, 0.5}, {48000, 44100, 1000, 70, 0.05},
		{22050, 48000, 5000, 60, 0.1}, {48000, 16000, 3000, 60, 0.1},
		{96000, 48000, 1000, 70, 0.05}, {8000, 48000, 440, 60, 0.1},
	};
	for (size_t k = 0; k < ARRAY_LEN(pass); k++) {
		size_t frames = pass[k].from;   /* one second */
		in = sine(frames, 2, pass[k].hz, pass[k].from, 0.5);
		n = run_rs(pass[k].from, pass[k].to, in, frames, 2, &out);
		double snr;
		size_t skip = 200;
		double amp = fit_sine(out + skip * 2, n - 2 * skip, 2, pass[k].hz, pass[k].to, &snr);
		/* the fit's phase reference moved by `skip`; amplitude and SNR don't care */
		double gain_db = 20 * log10(amp / 0.5);
		CHECK(fabs(gain_db) <= pass[k].max_gain_db && snr >= pass[k].min_snr,
		      "%u -> %u Hz, %.0f Hz tone: gain %.3f dB, SNR %.1f dB", pass[k].from, pass[k].to,
		      pass[k].hz, gain_db, snr);
		double expect = (double)frames * pass[k].to / pass[k].from;
		/* the kernel's look-ahead keeps the last few input frames back */
		double slack = 20.0 * MAX(1.0, (double)pass[k].to / pass[k].from) + 8;
		CHECK(fabs((double)n - expect) < slack, "%u -> %u: %zu frames for %.0f", pass[k].from,
		      pass[k].to, n, expect);
		printf("resample %6u -> %6u Hz, %5.0f Hz: gain %+.3f dB, SNR %.1f dB\n", pass[k].from,
		       pass[k].to, pass[k].hz, gain_db, snr);
		free(in);
		free(out);
	}

	/* aliasing: a 30 kHz tone can't exist at 48 kHz, it must be removed,
	 * not folded down to 18 kHz */
	struct { unsigned from, to; double hz, max_db; } stop[] = {
		{96000, 48000, 30000, -55}, {96000, 44100, 28000, -55}, {48000, 16000, 12000, -55},
		{44100, 48000, 0, 0},
	};
	for (size_t k = 0; k < ARRAY_LEN(stop) && stop[k].hz; k++) {
		in = sine(stop[k].from, 1, stop[k].hz, stop[k].from, 0.5);
		n = run_rs(stop[k].from, stop[k].to, in, stop[k].from, 1, &out);
		double level = 20 * log10(rms(out + 200, n - 400, 1) / (0.5 / sqrt(2)) + 1e-12);
		CHECK(level <= stop[k].max_db, "%u -> %u Hz: %.0f Hz tone left at %.1f dB",
		      stop[k].from, stop[k].to, stop[k].hz, level);
		printf("alias   %6u -> %6u Hz, %5.0f Hz: %.1f dB\n", stop[k].from, stop[k].to, stop[k].hz, level);
		free(in);
		free(out);
	}

	/* images: upsampling 22.05k -> 48k must not add the mirror at 22050-f */
	in = sine(22050, 1, 9000, 22050, 0.5);
	n = run_rs(22050, 48000, in, 22050, 1, &out);
	double image = fit_sine(out + 200, n - 400, 1, 22050 - 9000, 48000, NULL);
	CHECK(20 * log10(image / 0.5) < -55, "image at 13050 Hz: %.1f dB", 20 * log10(image / 0.5));
	free(in);
	free(out);

	/* rs_need is exact: pushing what it asks for yields the frames */
	resampler r;
	rs_init(&r, 2, 44100, 48000);
	float buf[4096 * 2] = {0}, o[4096 * 2];
	for (int round = 0; round < 50; round++) {
		size_t want = 100 + (size_t)round * 7;
		size_t need = rs_need(&r, want);
		rs_push(&r, buf, need);
		size_t got = rs_pull(&r, o, want);
		CHECK(got == want, "round %d: need %zu gave %zu of %zu", round, need, got, want);
		CHECK(rs_need(&r, 1) >= 1 || r.frames > (size_t)r.half, "no excess input");
	}
	/* changing rate mid-stream keeps going */
	rs_set_rates(&r, 48000, 48000);
	size_t need = rs_need(&r, 256);
	rs_push(&r, buf, need);
	CHECK(rs_pull(&r, o, 256) == 256, "after a rate change");
	rs_set_rates(&r, 32000, 48000);
	need = rs_need(&r, 256);
	rs_push(&r, buf, need);
	CHECK(rs_pull(&r, o, 256) == 256, "after another rate change");
	rs_free(&r);

	/* a long stream doesn't drift: 60 s of 44.1k -> exactly 60 s of 48k */
	rs_init(&r, 1, 44100, 48000);
	size_t total = 0;
	static float zero[4410], sink_buf[8192];
	for (int i = 0; i < 600; i++) {
		rs_push(&r, zero, 4410);
		total += rs_pull(&r, sink_buf, 8192);
	}
	CHECK(total + (size_t)r.half >= 2880000 - 2 && total <= 2880000, "60 s: %zu frames", total);
	rs_free(&r);
}

static void test_bench(void)
{
	/* the cost of resampling a stereo stream (for the report) */
	float *in = sine(441000, 2, 1000, 44100, 0.5), *out;
	uint64_t t0 = now_us();
	size_t n = run_rs(44100, 48000, in, 441000, 2, &out);
	uint64_t t1 = now_us();
	printf("cpu: resampling 10 s of stereo 44.1k -> 48k took %.1f ms (%.2f%% of one core)\n",
	       (t1 - t0) / 1000.0, (t1 - t0) / 100000.0);
	CHECK(n > 470000, "bench output");
	free(in);
	free(out);
}

int main(void)
{
	test_volume();
	test_tagstruct();
	test_against_libpulse();
	test_formats();
	test_remix();
	test_resampler();
	test_bench();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
