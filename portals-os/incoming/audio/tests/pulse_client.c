/* A libpulse client that uses the protocol the way Firefox (cubeb), Wine
 * (winepulse), GStreamer and pavucontrol do, to check portals-audiod
 * against the real library:
 *
 *  1. a playback stream created corked with ADJUST_LATENCY and timing
 *     interpolation, filled through pa_stream_begin_write; uncorked, its
 *     clock must advance in real time; cork stops it; set_buffer_attr,
 *     trigger, per-stream volume, drain
 *  2. a peak-detect record stream on the monitor (volume meters)
 *  3. a stream made with pa_stream_new_extended (a format list)
 *  4. sink info by @DEFAULT_SINK@ and server info
 *
 *   pulse-client      (exit 0 = all good; prints measurements)
 */
#include <math.h>
#include <pulse/pulseaudio.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pa_threaded_mainloop *ml;
static pa_context *ctx;
static int failures;
static double phase;
static int peaks_seen;
static float peak_max;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		failures++; \
		fprintf(stderr, "FAIL %d: ", __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fputc('\n', stderr); \
	} \
} while (0)

static void ctx_state(pa_context *c, void *u) { pa_threaded_mainloop_signal(ml, 0); }
static void stream_state(pa_stream *s, void *u) { pa_threaded_mainloop_signal(ml, 0); }
static void success_cb(pa_stream *s, int ok, void *u) { *(int *)u = ok ? 1 : -1; pa_threaded_mainloop_signal(ml, 0); }
static void ctx_success_cb(pa_context *c, int ok, void *u) { *(int *)u = ok ? 1 : -1; pa_threaded_mainloop_signal(ml, 0); }

static int wait_op(pa_operation *o, int *flag)
{
	if (!o)
		return -1;
	while (*flag == 0)
		pa_threaded_mainloop_wait(ml);
	pa_operation_unref(o);
	return *flag;
}

/* cubeb's way of writing: as much as the server asks for */
static void write_cb(pa_stream *s, size_t nbytes, void *u)
{
	while (nbytes > 0) {
		void *data;
		size_t n = nbytes;
		if (pa_stream_begin_write(s, &data, &n) < 0 || !n)
			return;
		float *f = data;
		size_t frames = n / 8;
		for (size_t i = 0; i < frames; i++) {
			float v = 0.25f * (float)sin(phase);
			phase += 2 * M_PI * 440 / 48000;
			f[2 * i] = f[2 * i + 1] = v;
		}
		pa_stream_write(s, data, frames * 8, NULL, 0, PA_SEEK_RELATIVE);
		nbytes -= frames * 8;
	}
}

static void read_cb(pa_stream *s, size_t nbytes, void *u)
{
	const void *data;
	size_t n;
	while (pa_stream_readable_size(s) > 0) {
		if (pa_stream_peek(s, &data, &n) < 0)
			return;
		if (data)
			for (size_t i = 0; i + 4 <= n; i += 4) {
				float v;
				memcpy(&v, (const char *)data + i, 4);
				peaks_seen++;
				if (v > peak_max)
					peak_max = v;
			}
		pa_stream_drop(s);
	}
}

static pa_stream *connect_stream(pa_stream *s, bool record, const pa_buffer_attr *a, pa_stream_flags_t fl,
				 const char *dev)
{
	int r = record ? pa_stream_connect_record(s, dev, a, fl)
		       : pa_stream_connect_playback(s, dev, a, fl, NULL, NULL);
	if (r < 0)
		return NULL;
	for (;;) {
		pa_stream_state_t st = pa_stream_get_state(s);
		if (st == PA_STREAM_READY)
			return s;
		if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED)
			return NULL;
		pa_threaded_mainloop_wait(ml);
	}
}

static pa_usec_t stream_time(pa_stream *s)
{
	pa_usec_t t = 0;
	int flag = 0;
	wait_op(pa_stream_update_timing_info(s, success_cb, &flag), &flag);
	pa_stream_get_time(s, &t);
	return t;
}

static void sink_info_cb(pa_context *c, const pa_sink_info *i, int eol, void *u)
{
	if (i)
		snprintf(u, 256, "%s", i->name);
	if (eol)
		pa_threaded_mainloop_signal(ml, 0);
}

static void server_info_cb(pa_context *c, const pa_server_info *i, void *u)
{
	snprintf(u, 256, "%s", i ? i->server_name : "");
	pa_threaded_mainloop_signal(ml, 0);
}

static void sleep_unlocked(unsigned ms)
{
	pa_threaded_mainloop_unlock(ml);
	usleep(ms * 1000);
	pa_threaded_mainloop_lock(ml);
}

int main(void)
{
	ml = pa_threaded_mainloop_new();
	ctx = pa_context_new(pa_threaded_mainloop_get_api(ml), "portals-audio test client");
	pa_context_set_state_callback(ctx, ctx_state, NULL);
	pa_threaded_mainloop_lock(ml);
	pa_threaded_mainloop_start(ml);
	if (pa_context_connect(ctx, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) < 0) {
		fprintf(stderr, "can't connect\n");
		return 2;
	}
	while (pa_context_get_state(ctx) != PA_CONTEXT_READY) {
		if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx))) {
			fprintf(stderr, "connection failed\n");
			return 2;
		}
		pa_threaded_mainloop_wait(ml);
	}

	/* 4. info */
	char name[256] = "", server[256] = "";
	pa_operation *o = pa_context_get_sink_info_by_name(ctx, "@DEFAULT_SINK@", sink_info_cb, name);
	while (pa_operation_get_state(o) == PA_OPERATION_RUNNING)
		pa_threaded_mainloop_wait(ml);
	pa_operation_unref(o);
	CHECK(*name, "sink info by @DEFAULT_SINK@");
	o = pa_context_get_server_info(ctx, server_info_cb, server);
	while (pa_operation_get_state(o) == PA_OPERATION_RUNNING)
		pa_threaded_mainloop_wait(ml);
	pa_operation_unref(o);
	CHECK(strstr(server, "Portals"), "server name %s", server);

	/* 1. cubeb-style playback */
	pa_sample_spec ss = {PA_SAMPLE_FLOAT32LE, 48000, 2};
	pa_buffer_attr a = {(uint32_t)-1, (uint32_t)pa_usec_to_bytes(40000, &ss), (uint32_t)-1, (uint32_t)-1, (uint32_t)-1};
	pa_stream *s = pa_stream_new(ctx, "cubeb-like", &ss, NULL);
	pa_stream_set_state_callback(s, stream_state, NULL);
	pa_stream_set_write_callback(s, write_cb, NULL);
	s = connect_stream(s, false, &a, PA_STREAM_START_CORKED | PA_STREAM_ADJUST_LATENCY |
			   PA_STREAM_INTERPOLATE_TIMING | PA_STREAM_AUTO_TIMING_UPDATE, NULL);
	CHECK(s, "playback stream");
	if (!s)
		return 1;
	CHECK(pa_stream_is_corked(s) == 1, "starts corked");
	const pa_buffer_attr *got = pa_stream_get_buffer_attr(s);
	printf("buffer: tlength %u (%.1f ms), prebuf %u, minreq %u\n", got->tlength,
	       pa_bytes_to_usec(got->tlength, &ss) / 1000.0, got->prebuf, got->minreq);
	int flag = 0;
	CHECK(wait_op(pa_stream_cork(s, 0, success_cb, &flag), &flag) == 1, "uncork");
	sleep_unlocked(100);
	pa_usec_t t0 = stream_time(s);
	sleep_unlocked(500);
	pa_usec_t t1 = stream_time(s);
	double ran = (t1 - t0) / 1000.0;
	printf("clock: %.1f ms of stream time in 500 ms\n", ran);
	CHECK(ran > 420 && ran < 580, "stream clock runs in real time (%.1f ms)", ran);
	pa_usec_t lat = 0;
	int neg = 0;
	CHECK(pa_stream_get_latency(s, &lat, &neg) == 0 && lat < 120000, "latency %.1f ms", lat / 1000.0);
	printf("latency: %.1f ms (asked for 40 ms in total)\n", lat / 1000.0);

	/* per-stream volume and mute, as pavucontrol does */
	pa_cvolume cv;
	pa_cvolume_set(&cv, 2, PA_VOLUME_NORM / 2);
	flag = 0;
	CHECK(wait_op(pa_context_set_sink_input_volume(ctx, pa_stream_get_index(s), &cv, ctx_success_cb, &flag),
		      &flag) == 1, "sink input volume");
	flag = 0;
	CHECK(wait_op(pa_context_set_sink_input_mute(ctx, pa_stream_get_index(s), 0, ctx_success_cb, &flag),
		      &flag) == 1, "sink input mute");

	/* corked: the clock stops */
	flag = 0;
	wait_op(pa_stream_cork(s, 1, success_cb, &flag), &flag);
	sleep_unlocked(50);
	pa_usec_t c0 = stream_time(s);
	sleep_unlocked(300);
	pa_usec_t c1 = stream_time(s);
	CHECK(c1 - c0 < 30000, "corked clock moved %.1f ms", (c1 - c0) / 1000.0);
	flag = 0;
	wait_op(pa_stream_cork(s, 0, success_cb, &flag), &flag);

	/* new buffer size while playing (Wine does this) */
	pa_buffer_attr b = *got;
	b.tlength = (uint32_t)pa_usec_to_bytes(20000, &ss);
	flag = 0;
	CHECK(wait_op(pa_stream_set_buffer_attr(s, &b, success_cb, &flag), &flag) == 1, "set_buffer_attr");
	flag = 0;
	CHECK(wait_op(pa_stream_trigger(s, success_cb, &flag), &flag) == 1, "trigger");

	/* 2. a peak meter on the monitor while this plays */
	pa_sample_spec pss = {PA_SAMPLE_FLOAT32LE, 25, 1};
	pa_buffer_attr pa = {(uint32_t)-1, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1, 4};
	pa_stream *meter = pa_stream_new(ctx, "peak", &pss, NULL);
	pa_stream_set_state_callback(meter, stream_state, NULL);
	pa_stream_set_read_callback(meter, read_cb, NULL);
	meter = connect_stream(meter, true, &pa, PA_STREAM_PEAK_DETECT | PA_STREAM_ADJUST_LATENCY, "@DEFAULT_MONITOR@");
	CHECK(meter, "peak stream");
	sleep_unlocked(500);
	printf("peaks: %d values, max %.3f (a 0.25 sine at 50%% = 0.031)\n", peaks_seen, peak_max);
	CHECK(peaks_seen >= 8 && peaks_seen <= 20, "about 12 peaks in 0.5 s (%d)", peaks_seen);
	CHECK(peak_max > 0.02f && peak_max < 0.05f, "peak level %.3f", peak_max);
	if (meter) {
		pa_stream_disconnect(meter);
		pa_stream_unref(meter);
	}

	/* drain: stop feeding, wait until played */
	pa_stream_set_write_callback(s, NULL, NULL);
	flag = 0;
	CHECK(wait_op(pa_stream_drain(s, success_cb, &flag), &flag) == 1, "drain");
	pa_stream_disconnect(s);
	pa_stream_unref(s);

	/* 3. pa_stream_new_extended (GStreamer's pulsesink) */
	pa_format_info *fi = pa_format_info_new();
	fi->encoding = PA_ENCODING_PCM;
	pa_format_info_set_sample_format(fi, PA_SAMPLE_S16LE);
	pa_format_info_set_rate(fi, 44100);
	pa_format_info_set_channels(fi, 1);
	pa_stream *e = pa_stream_new_extended(ctx, "extended", &fi, 1, NULL);
	pa_format_info_free(fi);
	pa_stream_set_state_callback(e, stream_state, NULL);
	e = connect_stream(e, false, NULL, 0, NULL);
	CHECK(e, "extended stream");
	if (e) {
		const pa_sample_spec *es = pa_stream_get_sample_spec(e);
		CHECK(es->format == PA_SAMPLE_S16LE && es->rate == 44100 && es->channels == 1,
		      "extended stream format %s %u %u", pa_sample_format_to_string(es->format), es->rate, es->channels);
		static int16_t buf[4410];
		for (int i = 0; i < 4410; i++)
			buf[i] = (int16_t)(8000 * sin(2 * M_PI * 1000 * i / 44100.0));
		pa_stream_write(e, buf, sizeof(buf), NULL, 0, PA_SEEK_RELATIVE);
		flag = 0;
		CHECK(wait_op(pa_stream_drain(e, success_cb, &flag), &flag) == 1, "extended drain");
		pa_stream_disconnect(e);
		pa_stream_unref(e);
	}

	pa_context_disconnect(ctx);
	pa_threaded_mainloop_unlock(ml);
	pa_threaded_mainloop_stop(ml);
	pa_context_unref(ctx);
	pa_threaded_mainloop_free(ml);
	printf("%s\n", failures ? "FAILED" : "all good");
	return failures ? 1 : 0;
}
