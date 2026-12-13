/* Core tests: flow control (requests, prebuffering, underruns, drain,
 * overflow), mixing two streams with volumes, corking, recording and the
 * monitor, the default device and state file. The protocol side is
 * replaced by stubs that record what would have been sent. */
#include "../src/core.c"

#include <stdio.h>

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

/* ---- stubs for server.c ---- */
static int n_started, n_underflow, n_request, n_drain, n_overflow, n_moved, n_events;
static uint32_t last_request;
static bytebuf recorded;
static size_t record_packets;

void notify(uint32_t facility, uint32_t type, uint32_t index) { n_events++; }
void send_started(pstream *s) { n_started++; }
void send_underflow(pstream *s) { n_underflow++; }
void send_request(pstream *s, uint32_t bytes) { n_request++; last_request = bytes; }
void send_drain_ack(pstream *s, uint32_t tag) { n_drain++; }
void send_record_data(rstream *s, const uint8_t *data, size_t len)
{
	bb_append(&recorded, data, len);
	record_packets++;
}
void send_overflow(rstream *s) { n_overflow++; }
void send_pstream_moved(pstream *s) { n_moved++; }
void send_rstream_moved(rstream *s) { n_moved++; }
void send_pstream_killed(pstream *s) {}
void send_rstream_killed(rstream *s) {}
void send_suspended(void *stream, bool record, bool suspended) {}

static client fake_client = {.version = 35};

static void write_const(pstream *s, float v, size_t bytes)
{
	size_t n = bytes / sizeof(float);
	float *b = xmalloc(bytes);
	for (size_t i = 0; i < n; i++)
		b[i] = v;
	pstream_write(s, (uint8_t *)b, bytes, 0, SEEK_RELATIVE);
	free(b);
}

/* mix n frames of sink s into a buffer, like sink_run but without a device */
static float *mix(sink *s, size_t n)
{
	static float out[8192];
	unsigned ch = s->ss.channels;
	float *m = scr(0, n * ch);
	memset(m, 0, n * ch * sizeof(float));
	for (pstream *p = C.pstreams, *nx; p; p = nx) {
		nx = p->next;
		if (p->sink == s)
			pstream_mix(p, m, n);
	}
	float g1[CHANNELS_MAX];
	gains_for(&s->vol, s->mute, g1, ch);
	apply_ramp(m, n, ch, s->gain, g1);
	memcpy(s->gain, g1, sizeof(float) * ch);
	clamp_buf(m, n * ch);
	memcpy(out, m, n * ch * sizeof(float));
	if (s->monitor)
		source_post(s->monitor, out, n);
	return out;
}

static void test_flow(sink *sk)
{
	sample_spec ss = {FMT_FLOAT32LE, 2, 48000};
	channel_map map;
	map_default(&map, 2);
	pstream *s = pstream_new(&fake_client, sk, &ss, &map);
	pstream_set_attr(s, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX);
	CHECK(s->tlength == 48000 * 8 / 4, "default tlength 250 ms (%u)", s->tlength);
	CHECK(s->minreq == 48000 * 8 / 50, "default minreq 20 ms (%u)", s->minreq);
	CHECK(s->prebuf == s->tlength - s->minreq + 8, "prebuf = tlength - minreq + frame (%u)", s->prebuf);
	CHECK(s->maxlength == MAX_QUEUE, "maxlength");
	s->requested = s->tlength;   /* what the create reply grants */

	/* too little to start */
	write_const(s, 0.25f, s->prebuf - 8);
	float *o = mix(sk, 480);
	CHECK(n_started == 0 && o[0] == 0, "not started before prebuf");
	CHECK(s->requested == s->minreq, "requested shrinks as data arrives (%llu)", (unsigned long long)s->requested);
	write_const(s, 0.25f, 8 + s->minreq);   /* more than asked is allowed */
	CHECK(s->requested == 0, "requested at zero");
	o = mix(sk, 480);
	CHECK(n_started == 1, "started once prebuf is reached");
	CHECK(fabsf(o[0] - 0.25f) < 1e-6f && fabsf(o[959] - 0.25f) < 1e-6f, "plays the data (%f)", o[0]);
	int req0 = n_request;
	/* consume until a request goes out: at least minreq must be missing */
	for (int i = 0; i < 4 && n_request == req0; i++)
		mix(sk, 480);
	CHECK(n_request == req0 + 1 && last_request >= s->minreq && last_request % 8 == 0,
	      "one request of >= minreq (%u)", last_request);
	CHECK(s->q.len + s->requested == s->tlength, "queue + requested = tlength");
	int64_t before = s->read_index;
	mix(sk, 480);
	CHECK(s->read_index - before == 480 * 8, "read index counts bytes played");

	/* run dry: one underflow, then prebuffering again */
	for (int i = 0; i < 40; i++)
		mix(sk, 480);
	CHECK(n_underflow == 1, "one underflow (%d)", n_underflow);
	CHECK(!s->playing, "back to prebuffering");
	o = mix(sk, 480);
	CHECK(o[0] == 0, "silence while empty");

	/* drain: a little data, then the drain is answered once it's played */
	write_const(s, 0.5f, 480 * 8 * 2);
	s->draining = true;
	mix(sk, 480);
	CHECK(n_drain == 0, "drain waits for the data");
	mix(sk, 480);
	mix(sk, 480);
	CHECK(n_drain == 1, "drain answered after playing (%d)", n_drain);
	CHECK(n_underflow == 1, "no underflow for a drain");

	/* cork: nothing is consumed */
	write_const(s, 0.5f, s->tlength);
	s->corked = true;
	size_t q = s->q.len;
	o = mix(sk, 480);
	CHECK(s->q.len == q && o[0] == 0, "corked streams don't play");
	s->corked = false;

	/* flush empties the queue and asks for more */
	int r0 = n_request;
	pstream_flush(s);
	CHECK(s->q.len == 0 && n_request == r0 + 1, "flush asks again");

	/* overflow: past maxlength is dropped */
	s->maxlength = 4096;
	write_const(s, 0.1f, 8192);
	CHECK(s->q.len == 4096, "maxlength caps the queue (%zu)", s->q.len);
	/* a negative relative seek rewrites the end */
	int64_t wi = s->write_index;
	write_const(s, 0.2f, 0);
	pstream_write(s, (const uint8_t *)"\0\0\0\0\0\0\0\0", 8, -8, SEEK_RELATIVE);
	CHECK(s->q.len == 4096 && s->write_index == wi, "seek back and overwrite");
	pstream_free(s);
}

static void test_mixing(sink *sk)
{
	sample_spec f = {FMT_FLOAT32LE, 2, 48000}, s16 = {FMT_S16LE, 1, 24000};
	channel_map st, mono;
	map_default(&st, 2);
	map_default(&mono, 1);
	pstream *a = pstream_new(&fake_client, sk, &f, &st);
	pstream *b = pstream_new(&fake_client, sk, &s16, &mono);
	pstream_set_attr(a, UINT32_MAX, UINT32_MAX, 0, UINT32_MAX);
	pstream_set_attr(b, UINT32_MAX, UINT32_MAX, 0, UINT32_MAX);
	write_const(a, 0.25f, 48000 * 8);
	/* b: mono s16 at 24 kHz, a DC level of 0.5 (resampled to 48k, both channels) */
	int16_t half[24000];
	for (int i = 0; i < 24000; i++)
		half[i] = 16384;
	pstream_write(b, (uint8_t *)half, sizeof(half), 0, SEEK_RELATIVE);
	float *o = NULL;
	for (int i = 0; i < 10; i++)
		o = mix(sk, 480);
	CHECK(fabsf(o[100] - 0.75f) < 0.002f && fabsf(o[101] - 0.75f) < 0.002f, "0.25 + 0.5 = 0.75 (%f %f)", o[100], o[101]);
	/* stream volume: b at 50% (cubic: x0.125) */
	cvol_set(&b->vol, 1, VOLUME_NORM / 2);
	mix(sk, 480);   /* ramp */
	o = mix(sk, 480);
	CHECK(fabsf(o[400] - (0.25f + 0.0625f)) < 0.002f, "stream volume 50%% (%f)", o[400]);
	/* sink volume and mute */
	cvol_set(&sk->vol, 2, VOLUME_NORM / 2);
	mix(sk, 480);
	o = mix(sk, 480);
	CHECK(fabsf(o[400] - 0.3125f * 0.125f) < 0.002f, "sink volume 50%% (%f)", o[400]);
	sk->mute = true;
	mix(sk, 480);
	o = mix(sk, 480);
	CHECK(o[0] == 0 && o[1] == 0, "muted");
	sk->mute = false;
	cvol_set(&sk->vol, 2, VOLUME_NORM);
	b->mute = true;
	mix(sk, 480);
	o = mix(sk, 480);
	CHECK(fabsf(o[400] - 0.25f) < 0.002f, "stream mute (%f)", o[400]);
	/* clipping: loud streams don't wrap */
	write_const(a, 0.9f, 48000 * 8);
	b->mute = false;
	cvol_set(&b->vol, 1, VOLUME_NORM);
	pstream_flush(a);
	write_const(a, 0.9f, 48000);
	mix(sk, 480);
	o = mix(sk, 480);
	CHECK(o[0] == 1.0f, "clipped at 1.0 (%f)", o[0]);
	pstream_free(a);
	pstream_free(b);
}

static void test_record(sink *sk, source *src)
{
	sample_spec ss = {FMT_S16LE, 1, 16000};
	channel_map mono;
	map_default(&mono, 1);
	rstream *r = rstream_new(&fake_client, src, &ss, &mono);
	rstream_set_attr(r, UINT32_MAX, UINT32_MAX);
	CHECK(r->fragsize == 16000 * 2 / 40, "fragsize 25 ms (%u)", r->fragsize);
	float buf[480 * 2];
	for (int i = 0; i < 960; i++)
		buf[i] = 0.5f;
	bb_clear(&recorded);
	record_packets = 0;
	for (int i = 0; i < 10; i++)
		source_post(src, buf, 480);
	/* 100 ms at 16 kHz mono s16 = 3200 bytes (minus the resampler's delay) */
	CHECK(recorded.len > 2800 && recorded.len <= 3200 && recorded.len % 2 == 0, "recorded %zu bytes", recorded.len);
	CHECK(record_packets >= 3, "sent in fragments (%zu)", record_packets);
	int16_t last;
	memcpy(&last, bb_data(&recorded) + recorded.len - 2, 2);
	CHECK(abs(last - 16384) < 100, "level kept (%d)", last);
	/* corked: nothing */
	size_t len = recorded.len;
	r->corked = true;
	source_post(src, buf, 480);
	CHECK(recorded.len == len, "corked record stream gets nothing");
	rstream_free(r);

	/* the monitor hears the mix; a peak stream gets one value per 1/25 s */
	sample_spec pk = {FMT_FLOAT32LE, 1, 25};
	rstream *m = rstream_new(&fake_client, sk->monitor, &pk, &mono);
	m->peak_detect = true;
	rstream_set_attr(m, UINT32_MAX, UINT32_MAX);
	sample_spec f = {FMT_FLOAT32LE, 2, 48000};
	channel_map st;
	map_default(&st, 2);
	pstream *p = pstream_new(&fake_client, sk, &f, &st);
	pstream_set_attr(p, UINT32_MAX, UINT32_MAX, 0, UINT32_MAX);
	write_const(p, -0.6f, 48000 * 8);
	bb_clear(&recorded);
	for (int i = 0; i < 100; i++)   /* one second */
		mix(sk, 480);
	CHECK(recorded.len == 25 * 4, "25 peaks a second (%zu bytes)", recorded.len);
	float peak;
	memcpy(&peak, bb_data(&recorded) + 4, 4);
	CHECK(fabsf(peak - 0.6f) < 0.01f, "peak value (%f)", peak);
	pstream_free(p);
	rstream_free(m);
}

static void test_defaults(void)
{
	sink *a = sink_new("a", "A", DEV_NULL, NULL, 10);
	sink *b = sink_new("b", "B", DEV_NULL, NULL, 20);
	C.default_sink = NULL;
	pick_defaults();
	CHECK(C.default_sink == b, "highest priority wins");
	sample_spec f = {FMT_FLOAT32LE, 2, 48000};
	channel_map st;
	map_default(&st, 2);
	pstream *p = pstream_new(&fake_client, b, &f, &st);
	int moved = n_moved;
	set_default_sink(a, true);
	CHECK(p->sink == a && n_moved == moved + 1, "streams follow the default");
	CHECK(C.saved_default_sink && !strcmp(C.saved_default_sink, "a"), "user choice remembered");
	CHECK(sink_find(INVALID_INDEX, "@DEFAULT_SINK@") == a, "@DEFAULT_SINK@");
	char idx[16];
	snprintf(idx, sizeof(idx), "%u", b->index);
	CHECK(sink_find(INVALID_INDEX, idx) == b, "index as a name");
	CHECK(source_find(INVALID_INDEX, "@DEFAULT_MONITOR@") == a->monitor, "@DEFAULT_MONITOR@");
	sink_remove(a);
	CHECK(C.default_sink == b && p->sink == b, "removing the default moves streams back");
	pstream_free(p);
	/* volumes are saved and come back */
	cvolume v;
	cvol_set(&v, 2, VOLUME_NORM / 4);
	sink_set_volume(b, &v, true, true);
	state_save();
	free(C.saved_default_sink);
	C.saved_default_sink = NULL;
	sink_remove(b);
	while (saved_list) {   /* forget what's in memory, read it back */
		saved *n = saved_list->next;
		free(saved_list->name);
		free(saved_list);
		saved_list = n;
	}
	state_load();
	sink *b2 = sink_new("b", "B", DEV_NULL, NULL, 20);
	CHECK(b2->vol.values[0] == VOLUME_NORM / 4 && b2->mute, "saved volume restored (%u)", b2->vol.values[0]);
	CHECK(C.saved_default_sink && !strcmp(C.saved_default_sink, "a"), "saved default read back");
	sink_remove(b2);
}

/* devices are opened when wanted and suspended when idle */
static void test_suspend(void)
{
	C.cfg.idle_suspend_ms = 0;
	sink *s = sink_new("t", "T", DEV_NULL, NULL, 1);
	core_tick();
	CHECK(!s->active, "idle sink stays closed");
	sample_spec f = {FMT_S16LE, 2, 44100};
	channel_map st;
	map_default(&st, 2);
	pstream *p = pstream_new(&fake_client, s, &f, &st);
	core_tick();
	CHECK(s->active == &s->dev && s->dev.open, "opened for a stream");
	CHECK(s->ss.rate == 48000 && p->rs.half > 0, "44.1k stream resampled");
	struct pollfd pfd[4];
	CHECK(core_pollfds(pfd, 4) == 1, "a timer fd to wait on");
	pstream_free(p);
	core_tick();
	core_tick();
	CHECK(!s->active, "closed when idle");
	sink_remove(s);
}

int main(void)
{
	log_level = 0;
	char state[] = "/tmp/portals-audio-test-XXXXXX";
	int fd = mkstemp(state);
	close(fd);
	C.cfg = (config){.rate = 48000, .channels = 2, .latency_ms = 30, .periods = 3,
			 .idle_suspend_ms = 1000, .backend = "null", .state_path = state};
	sink *sk = sink_new("test", "Test", DEV_NULL, NULL, 1);
	source *src = source_new("mic", "Mic", DEV_NULL, NULL, 1);
	pick_defaults();
	CHECK(C.default_sink == sk && C.default_source == src, "defaults");
	test_flow(sk);
	test_mixing(sk);
	test_record(sk, src);
	sink_remove(sk);
	source_remove(src);
	test_defaults();
	test_suspend();
	unlink(state);
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
