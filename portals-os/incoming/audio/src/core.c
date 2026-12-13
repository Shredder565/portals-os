/* Sinks, sources and streams: mixing, capture, defaults, idle suspend,
 * device failures and the saved state. */
#include "core.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

core C;

#define MIX_CHUNK 2048                 /* frames per mixing step */
#define RETRY_US 2000000u              /* reopen a failed device after this */
#define MAX_QUEUE (4u * 1024 * 1024)   /* bytes, like PulseAudio's maxlength */
#define DEFAULT_TLENGTH_MS 250
#define DEFAULT_MINREQ_MS 20
#define DEFAULT_FRAGSIZE_MS 25

/* ------------------------------------------------------------- scratch --- */

static float *scratch[4];
static size_t scratch_len[4];

static float *scr(int i, size_t floats)
{
	if (scratch_len[i] < floats) {
		scratch[i] = xrealloc(scratch[i], floats * sizeof(float));
		scratch_len[i] = floats;
	}
	return scratch[i];
}

static void gains_for(const cvolume *v, bool mute, float *g, unsigned ch)
{
	for (unsigned c = 0; c < ch; c++)
		g[c] = mute ? 0.0f : (float)vol_to_linear(v->values[c < v->channels ? c : 0]);
}

static void gains_init(float *g, const cvolume *v, bool mute, unsigned ch) { gains_for(v, mute, g, ch); }

static void state_apply(bool is_sink, const char *name, cvolume *vol, bool *mute, unsigned ch);

/* ---------------------------------------------------------- the objects --- */

static void fill_device_props(proplist *p, const char *desc, enum dev_kind kind,
			      const char *target, bool monitor)
{
	pl_sets(p, "device.description", desc);
	pl_sets(p, "device.class", monitor ? "monitor" : kind == DEV_NULL ? "abstract" : "sound");
	pl_sets(p, "device.api", kind == DEV_ALSA ? "alsa" : kind == DEV_NULL ? "null" : "file");
	if (target)
		pl_sets(p, "device.string", target);
}

sink *sink_new(const char *name, const char *desc, enum dev_kind kind, const char *target, int priority)
{
	sink *s = xcalloc(1, sizeof(*s));
	s->index = C.next_sink++;
	s->name = xstrdup(name);
	s->desc = xstrdup(desc);
	s->dev = (device){.kind = kind, .target = target ? xstrdup(target) : NULL, .timerfd = -1};
	s->null_dev = (device){.kind = DEV_NULL, .timerfd = -1};
	s->ss = (sample_spec){FMT_FLOAT32LE, (uint8_t)C.cfg.channels, C.cfg.rate};
	map_default(&s->map, s->ss.channels);
	cvol_set(&s->vol, s->ss.channels, vol_from_percent(100));
	s->priority = priority;
	s->card = -1;
	s->present = true;
	fill_device_props(&s->props, desc, kind, target, false);
	state_apply(true, name, &s->vol, &s->mute, s->ss.channels);
	gains_init(s->gain, &s->vol, s->mute, s->ss.channels);
	/* append, so indices list in order */
	sink **pp = &C.sinks;
	while (*pp)
		pp = &(*pp)->next;
	*pp = s;
	char mname[256], mdesc[300];
	snprintf(mname, sizeof(mname), "%s.monitor", name);
	snprintf(mdesc, sizeof(mdesc), "Monitor of %s", desc);
	s->monitor = source_new(mname, mdesc, DEV_NULL, NULL, -1);
	s->monitor->monitor_of = s;
	pl_sets(&s->monitor->props, "device.class", "monitor");
	notify(EV_SINK, EV_NEW, s->index);
	LOG_I("output %u: %s (%s)", s->index, name, desc);
	return s;
}

static void free_ports(port *p, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		free(p[i].name);
		free(p[i].desc);
	}
}

void sink_remove(sink *s)
{
	LOG_I("output %u removed: %s", s->index, s->name);
	sink **pp = &C.sinks;
	while (*pp && *pp != s)
		pp = &(*pp)->next;
	if (*pp)
		*pp = s->next;
	if (C.default_sink == s)
		C.default_sink = NULL;
	pick_defaults();
	for (pstream *p = C.pstreams, *n; p; p = n) {
		n = p->next;
		if (p->sink != s)
			continue;
		if (C.default_sink) {
			pstream_move(p, C.default_sink);
		} else {
			send_pstream_killed(p);
			pstream_free(p);
		}
	}
	if (s->active)
		dev_close(s->active);
	source_remove(s->monitor);
	notify(EV_SINK, EV_REMOVE, s->index);
	free(s->name);
	free(s->desc);
	free(s->dev.target);
	free_ports(s->ports, s->nports);
	pl_free(&s->props);
	free(s);
}

source *source_new(const char *name, const char *desc, enum dev_kind kind, const char *target, int priority)
{
	source *s = xcalloc(1, sizeof(*s));
	s->index = C.next_source++;
	s->name = xstrdup(name);
	s->desc = xstrdup(desc);
	s->dev = (device){.kind = kind, .capture = true, .target = target ? xstrdup(target) : NULL,
			  .timerfd = -1};
	s->ss = (sample_spec){FMT_FLOAT32LE, (uint8_t)C.cfg.channels, C.cfg.rate};
	map_default(&s->map, s->ss.channels);
	cvol_set(&s->vol, s->ss.channels, vol_from_percent(100));
	s->priority = priority;
	s->card = -1;
	s->present = true;
	fill_device_props(&s->props, desc, kind, target, false);
	state_apply(false, name, &s->vol, &s->mute, s->ss.channels);
	gains_init(s->gain, &s->vol, s->mute, s->ss.channels);
	source **pp = &C.sources;
	while (*pp)
		pp = &(*pp)->next;
	*pp = s;
	notify(EV_SOURCE, EV_NEW, s->index);
	return s;
}

void source_remove(source *s)
{
	source **pp = &C.sources;
	while (*pp && *pp != s)
		pp = &(*pp)->next;
	if (*pp)
		*pp = s->next;
	if (C.default_source == s)
		C.default_source = NULL;
	pick_defaults();
	for (rstream *r = C.rstreams, *n; r; r = n) {
		n = r->next;
		if (r->source != s)
			continue;
		source *to = s->monitor_of ? (C.default_sink ? C.default_sink->monitor : NULL)
					   : C.default_source;
		if (to && to != s) {
			rstream_move(r, to);
		} else {
			send_rstream_killed(r);
			rstream_free(r);
		}
	}
	if (s->opened)
		dev_close(&s->dev);
	notify(EV_SOURCE, EV_REMOVE, s->index);
	free(s->name);
	free(s->desc);
	free(s->dev.target);
	free_ports(s->ports, s->nports);
	pl_free(&s->props);
	free(s);
}

sink *sink_find(uint32_t index, const char *name)
{
	if (name && *name) {
		if (!strcmp(name, "@DEFAULT_SINK@"))
			return C.default_sink;
		for (sink *s = C.sinks; s; s = s->next)
			if (!strcmp(s->name, name))
				return s;
		/* pactl also accepts an index as the name */
		char *end;
		unsigned long i = strtoul(name, &end, 10);
		if (*end || end == name)
			return NULL;
		index = (uint32_t)i;
	}
	for (sink *s = C.sinks; s; s = s->next)
		if (s->index == index)
			return s;
	return NULL;
}

source *source_find(uint32_t index, const char *name)
{
	if (name && *name) {
		if (!strcmp(name, "@DEFAULT_SOURCE@"))
			return C.default_source;
		if (!strcmp(name, "@DEFAULT_MONITOR@"))
			return C.default_sink ? C.default_sink->monitor : NULL;
		for (source *s = C.sources; s; s = s->next)
			if (!strcmp(s->name, name))
				return s;
		char *end;
		unsigned long i = strtoul(name, &end, 10);
		if (*end || end == name)
			return NULL;
		index = (uint32_t)i;
	}
	for (source *s = C.sources; s; s = s->next)
		if (s->index == index)
			return s;
	return NULL;
}

void set_default_sink(sink *s, bool by_user)
{
	if (by_user && s) {
		free(C.saved_default_sink);
		C.saved_default_sink = xstrdup(s->name);
		state_dirty();
	}
	if (C.default_sink == s)
		return;
	sink *old = C.default_sink;
	C.default_sink = s;
	if (s)
		LOG_I("default output: %s", s->name);
	for (pstream *p = C.pstreams; s && p; p = p->next)
		if (!p->explicit_sink && p->sink != s)
			pstream_move(p, s);
	/* monitor recordings of the default output follow it */
	for (rstream *r = C.rstreams; s && old && r; r = r->next)
		if (!r->explicit_source && r->source == old->monitor)
			rstream_move(r, s->monitor);
	notify(EV_SERVER, EV_CHANGE, INVALID_INDEX);
}

void set_default_source(source *s, bool by_user)
{
	if (by_user && s) {
		free(C.saved_default_source);
		C.saved_default_source = xstrdup(s->name);
		state_dirty();
	}
	if (C.default_source == s)
		return;
	C.default_source = s;
	if (s)
		LOG_I("default input: %s", s->name);
	for (rstream *r = C.rstreams; s && r; r = r->next)
		if (!r->explicit_source && !r->source->monitor_of && r->source != s)
			rstream_move(r, s);
	notify(EV_SERVER, EV_CHANGE, INVALID_INDEX);
}

/* The default output: the user's choice when present, else the best one.
 * (A device plugged in while running is made the default by the scanner.) */
void pick_defaults(void)
{
	if (!C.default_sink) {
		sink *best = C.saved_default_sink ? sink_find(INVALID_INDEX, C.saved_default_sink) : NULL;
		if (!best)
			for (sink *s = C.sinks; s; s = s->next)
				if (!best || s->priority > best->priority)
					best = s;
		if (best)
			set_default_sink(best, false);
	}
	if (!C.default_source) {
		source *best = C.saved_default_source ? source_find(INVALID_INDEX, C.saved_default_source) : NULL;
		if (!best)
			for (source *s = C.sources; s; s = s->next)
				if (!s->monitor_of && (!best || s->priority > best->priority))
					best = s;
		if (!best && C.default_sink)
			best = C.default_sink->monitor;
		if (best)
			set_default_source(best, false);
	}
}

static void apply_volume(cvolume *dst, const cvolume *v, unsigned channels)
{
	if (v->channels == channels) {
		*dst = *v;
		return;
	}
	/* a different channel count: use the loudest channel for all */
	cvol_set(dst, channels, cvol_max(v));
}

void sink_set_volume(sink *s, const cvolume *v, bool mute, bool set_mute)
{
	if (v)
		apply_volume(&s->vol, v, s->ss.channels);
	if (set_mute)
		s->mute = mute;
	state_dirty();
	notify(EV_SINK, EV_CHANGE, s->index);
}

void source_set_volume(source *s, const cvolume *v, bool mute, bool set_mute)
{
	if (v)
		apply_volume(&s->vol, v, s->ss.channels);
	if (set_mute)
		s->mute = mute;
	state_dirty();
	notify(EV_SOURCE, EV_CHANGE, s->index);
}

uint32_t sink_state(const sink *s)
{
	if (!s->active)
		return STATE_SUSPENDED;
	for (pstream *p = C.pstreams; p; p = p->next)
		if (p->sink == s && !p->corked)
			return STATE_RUNNING;
	return STATE_IDLE;
}

uint32_t source_state(const source *s)
{
	if (s->monitor_of)
		return sink_state(s->monitor_of);
	if (!s->opened)
		return STATE_SUSPENDED;
	for (rstream *r = C.rstreams; r; r = r->next)
		if (r->source == s && !r->corked)
			return STATE_RUNNING;
	return STATE_IDLE;
}

uint64_t sink_latency_us(const sink *s)
{
	if (!s->active || !s->active->rate)
		return 0;
	return dev_delay(s->active) * 1000000u / s->active->rate;
}

uint64_t source_latency_us(const source *s)
{
	if (s->monitor_of || !s->opened || !s->dev.rate)
		return 0;
	return dev_delay((device *)&s->dev) * 1000000u / s->dev.rate;
}

/* ------------------------------------------------------------ playback --- */

pstream *pstream_new(client *c, sink *sk, const sample_spec *ss, const channel_map *map)
{
	pstream *s = xcalloc(1, sizeof(*s));
	s->index = C.next_pstream++;
	s->client = c;
	s->sink = sk;
	s->ss = *ss;
	s->map = *map;
	cvol_set(&s->vol, ss->channels, VOLUME_NORM);
	gains_init(s->gain, &s->vol, false, ss->channels);
	remix_init(&s->rmx, &s->map, &sk->map);
	rs_init(&s->rs, sk->ss.channels, ss->rate, sk->ss.rate);
	s->next = C.pstreams;
	C.pstreams = s;
	return s;
}

void pstream_free(pstream *s)
{
	pstream **pp = &C.pstreams;
	while (*pp && *pp != s)
		pp = &(*pp)->next;
	if (*pp)
		*pp = s->next;
	notify(EV_SINK_INPUT, EV_REMOVE, s->index);
	bb_free(&s->q);
	rs_free(&s->rs);
	pl_free(&s->props);
	free(s);
}

void pstream_move(pstream *s, sink *to)
{
	if (s->sink == to)
		return;
	s->sink = to;
	remix_init(&s->rmx, &s->map, &to->map);
	rs_free(&s->rs);
	rs_init(&s->rs, to->ss.channels, s->ss.rate, to->ss.rate);
	send_pstream_moved(s);
	notify(EV_SINK_INPUT, EV_CHANGE, s->index);
}

void pstream_snap_volume(pstream *s) { gains_init(s->gain, &s->vol, s->mute, s->ss.channels); }

void pstream_set_rate(pstream *s, uint32_t rate)
{
	s->ss.rate = rate;
	rs_set_rates(&s->rs, rate, s->sink->ss.rate);
}

static uint32_t round_frames(uint64_t bytes, size_t fs)
{
	if (bytes > UINT32_MAX)
		bytes = UINT32_MAX;
	bytes -= bytes % fs;
	return (uint32_t)(bytes < fs ? fs : bytes);
}

void pstream_set_attr(pstream *s, uint32_t maxlength, uint32_t tlength, uint32_t prebuf, uint32_t minreq)
{
	size_t fs = frame_size(&s->ss);
	/* the stream must hold at least two of our mixing periods */
	uint64_t min_t = usec_to_bytes(2000ull * C.cfg.latency_ms / C.cfg.periods, &s->ss);
	if (maxlength == UINT32_MAX || maxlength > MAX_QUEUE)
		maxlength = MAX_QUEUE;
	maxlength = round_frames(maxlength, fs);
	if (tlength == UINT32_MAX)
		tlength = (uint32_t)usec_to_bytes(DEFAULT_TLENGTH_MS * 1000ull, &s->ss);
	if (tlength < min_t)
		tlength = (uint32_t)min_t;
	tlength = round_frames(MIN(tlength, maxlength), fs);
	if (minreq == UINT32_MAX)
		minreq = (uint32_t)MIN(usec_to_bytes(DEFAULT_MINREQ_MS * 1000ull, &s->ss), tlength / 4);
	minreq = round_frames(minreq, fs);
	if (minreq > tlength / 2)
		minreq = round_frames(tlength / 2, fs);
	uint32_t max_prebuf = tlength + (uint32_t)fs - minreq;
	if (prebuf == UINT32_MAX || prebuf > max_prebuf)
		prebuf = max_prebuf;
	if (prebuf)
		prebuf = round_frames(prebuf, fs);
	s->maxlength = maxlength;
	s->tlength = tlength;
	s->prebuf = prebuf;
	s->minreq = minreq;
}

void pstream_request(pstream *s)
{
	size_t fs = frame_size(&s->ss);
	int64_t missing = (int64_t)s->tlength - (int64_t)s->q.len - (int64_t)s->requested;
	if (missing <= 0)
		return;
	missing -= missing % (int64_t)fs;
	if (missing < (int64_t)s->minreq && !(s->q.len == 0 && s->requested == 0 && missing > 0))
		return;
	s->requested += (uint64_t)missing;
	send_request(s, (uint32_t)missing);
}

void pstream_write(pstream *s, const uint8_t *data, size_t len, int64_t offset, unsigned seek)
{
	if (seek == SEEK_RELATIVE && offset < 0 && (uint64_t)-offset <= s->q.len) {
		/* rewrite the end of what we still have */
		s->q.len -= (size_t)-offset;
		s->write_index += offset;
	} else if (offset != 0 || seek != SEEK_RELATIVE) {
		LOG_D("stream %u: ignoring seek %u/%lld", s->index, seek, (long long)offset);
	}
	if (s->q.len + len > s->maxlength) {
		size_t keep = s->q.len < s->maxlength ? s->maxlength - s->q.len : 0;
		LOG_D("stream %u: overflow, dropping %zu bytes", s->index, len - keep);
		len = keep;
	}
	bb_append(&s->q, data, len);
	s->write_index += (int64_t)len;
	s->requested -= MIN(s->requested, len);
}

void pstream_flush(pstream *s)
{
	s->read_index += (int64_t)s->q.len;
	bb_clear(&s->q);
	rs_reset(&s->rs);
	s->playing = false;
	pstream_request(s);
}

uint64_t pstream_latency_us(const pstream *s)
{
	return sink_latency_us(s->sink) + (uint64_t)(rs_delay(&s->rs) * 1000000.0 / s->ss.rate);
}

/* Produce up to n frames of this stream at the sink's rate and channels. */
static size_t pstream_render(pstream *s, float *out, size_t n)
{
	unsigned ich = s->ss.channels, och = s->sink->ss.channels;
	size_t fs = frame_size(&s->ss), produced = 0;
	while (produced < n) {
		produced += rs_pull(&s->rs, out + produced * och, n - produced);
		if (produced >= n)
			break;
		size_t take = MIN(rs_need(&s->rs, n - produced), s->q.len / fs);
		if (!take)
			break;
		take = MIN(take, (size_t)MIX_CHUNK);
		float *in = scr(2, take * ich), *rm = scr(3, take * och);
		float g1[CHANNELS_MAX];
		to_float(s->ss.format, bb_data(&s->q), in, take * ich);
		gains_for(&s->vol, s->mute, g1, ich);
		apply_ramp(in, take, ich, s->gain, g1);
		memcpy(s->gain, g1, sizeof(float) * ich);
		remix_run(&s->rmx, in, rm, take);
		rs_push(&s->rs, rm, take);
		bb_consume(&s->q, take * fs);
		s->read_index += (int64_t)(take * fs);
	}
	return produced;
}

static void pstream_mix(pstream *s, float *mix, size_t n)
{
	if (s->corked)
		return;
	if (!s->playing) {
		if (s->q.len == 0 && s->draining) {
			s->draining = false;
			send_drain_ack(s, s->drain_tag);
			return;
		}
		if (!s->q.len || (s->q.len < s->prebuf && !s->draining))
			return;
		s->playing = true;
		s->underrun_sent = false;
		s->underrun_for = 0;
		/* starting from silence: no need to ramp to the volume */
		gains_init(s->gain, &s->vol, s->mute, s->ss.channels);
		send_started(s);
	}
	unsigned och = s->sink->ss.channels;
	float *tmp = scr(1, n * och);
	size_t got = pstream_render(s, tmp, n);
	static const float one[CHANNELS_MAX] = {
		1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
		1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
	mix_add_ramp(mix, tmp, got, och, one, one);
	s->playing_for += got * frame_size(&s->sink->ss);
	if (got == n)
		s->underrun_sent = false;   /* flowing again: report the next one */
	if (got < n) {
		if (s->draining) {
			s->draining = false;
			s->playing = false;
			send_drain_ack(s, s->drain_tag);
		} else {
			if (!s->underrun_sent) {
				s->underrun_sent = true;
				send_underflow(s);
			}
			LOG_D("stream %u: underrun (%zu of %zu frames)", s->index, got, n);
			s->underrun_for += (n - got) * frame_size(&s->sink->ss);
			s->playing_for = 0;
			if (s->prebuf > 0)
				s->playing = false;
		}
	}
	pstream_request(s);
}

/* ------------------------------------------------------------- record --- */

rstream *rstream_new(client *c, source *src, const sample_spec *ss, const channel_map *map)
{
	rstream *s = xcalloc(1, sizeof(*s));
	s->index = C.next_rstream++;
	s->client = c;
	s->source = src;
	s->ss = *ss;
	s->map = *map;
	cvol_set(&s->vol, ss->channels, VOLUME_NORM);
	gains_init(s->gain, &s->vol, false, ss->channels);
	remix_init(&s->rmx, &src->map, &s->map);
	rs_init(&s->rs, ss->channels, src->ss.rate, ss->rate);
	s->next = C.rstreams;
	C.rstreams = s;
	return s;
}

void rstream_free(rstream *s)
{
	rstream **pp = &C.rstreams;
	while (*pp && *pp != s)
		pp = &(*pp)->next;
	if (*pp)
		*pp = s->next;
	notify(EV_SOURCE_OUTPUT, EV_REMOVE, s->index);
	bb_free(&s->out);
	rs_free(&s->rs);
	pl_free(&s->props);
	free(s);
}

void rstream_move(rstream *s, source *to)
{
	if (s->source == to)
		return;
	s->source = to;
	remix_init(&s->rmx, &to->map, &s->map);
	rs_free(&s->rs);
	rs_init(&s->rs, s->ss.channels, to->ss.rate, s->ss.rate);
	send_rstream_moved(s);
	notify(EV_SOURCE_OUTPUT, EV_CHANGE, s->index);
}

void rstream_set_rate(rstream *s, uint32_t rate)
{
	s->ss.rate = rate;
	rs_set_rates(&s->rs, s->source->ss.rate, rate);
}

void rstream_set_attr(rstream *s, uint32_t maxlength, uint32_t fragsize)
{
	size_t fs = frame_size(&s->ss);
	if (maxlength == UINT32_MAX || maxlength > MAX_QUEUE)
		maxlength = MAX_QUEUE;
	maxlength = round_frames(maxlength, fs);
	if (fragsize == UINT32_MAX || fragsize == 0)
		fragsize = (uint32_t)usec_to_bytes(DEFAULT_FRAGSIZE_MS * 1000ull, &s->ss);
	fragsize = round_frames(MIN(fragsize, maxlength), fs);
	s->maxlength = maxlength;
	s->fragsize = fragsize;
}

static void rstream_flush_out(rstream *s, bool force)
{
	size_t fs = frame_size(&s->ss);
	if (s->out.len > s->maxlength) {
		size_t drop = s->out.len - s->maxlength;
		drop += (fs - drop % fs) % fs;
		bb_consume(&s->out, drop);
		send_overflow(s);
	}
	if (s->out.len < s->fragsize && !force)
		return;
	size_t len = s->out.len - s->out.len % fs;
	if (!len)
		return;
	send_record_data(s, bb_data(&s->out), len);
	bb_consume(&s->out, len);
	s->read_index += (int64_t)len;
}

static void rstream_feed(rstream *s, const float *in, size_t n, unsigned sch, unsigned srate)
{
	if (s->corked)
		return;
	unsigned och = s->ss.channels;
	size_t fs = frame_size(&s->ss);
	if (s->peak_detect) {
		/* one sample per (source rate / stream rate) frames: the peak */
		uint32_t per = s->ss.rate ? MAX(1u, srate / s->ss.rate) : srate;
		for (size_t f = 0; f < n; f++) {
			for (unsigned c = 0; c < sch; c++)
				s->peak = MAX(s->peak, fabsf(in[f * sch + c]));
			if (++s->peak_n >= per) {
				float v[CHANNELS_MAX];
				for (unsigned c = 0; c < och; c++)
					v[c] = s->mute ? 0 : s->peak;
				from_float(s->ss.format, v, bb_reserve(&s->out, fs), och);
				bb_commit(&s->out, fs);
				s->write_index += (int64_t)fs;
				s->peak = 0;
				s->peak_n = 0;
			}
		}
		rstream_flush_out(s, true);
		return;
	}
	for (size_t done = 0; done < n;) {
		size_t k = MIN(n - done, (size_t)MIX_CHUNK);
		float *rm = scr(2, k * och);
		remix_run(&s->rmx, in + done * sch, rm, k);
		rs_push(&s->rs, rm, k);
		done += k;
		size_t room = (size_t)((double)k * s->ss.rate / srate) + 4;
		float *o = scr(3, room * och);
		size_t got;
		while ((got = rs_pull(&s->rs, o, room)) > 0) {
			float g1[CHANNELS_MAX];
			gains_for(&s->vol, s->mute, g1, och);
			apply_ramp(o, got, och, s->gain, g1);
			memcpy(s->gain, g1, sizeof(float) * och);
			from_float(s->ss.format, o, bb_reserve(&s->out, got * fs), got * och);
			bb_commit(&s->out, got * fs);
			s->write_index += (int64_t)(got * fs);
		}
	}
	rstream_flush_out(s, false);
}

/* Audio arrived from a source (a device, or a sink's mix for a monitor). */
static void source_post(source *src, const float *buf, size_t n)
{
	bool any = false;
	for (rstream *r = C.rstreams; r; r = r->next)
		if (r->source == src && !r->corked)
			any = true;
	if (!any)
		return;
	unsigned ch = src->ss.channels;
	float *b = scr(0, n * ch);
	if (b != buf)
		memcpy(b, buf, n * ch * sizeof(float));
	float g1[CHANNELS_MAX];
	gains_for(&src->vol, src->mute, g1, ch);
	apply_ramp(b, n, ch, src->gain, g1);
	memcpy(src->gain, g1, sizeof(float) * ch);
	for (rstream *r = C.rstreams, *nx; r; r = nx) {
		nx = r->next;
		if (r->source == src)
			rstream_feed(r, b, n, ch, src->ss.rate);
	}
}

/* ------------------------------------------------------------- devices --- */

static bool source_wanted(const source *s)
{
	for (rstream *r = C.rstreams; r; r = r->next)
		if (r->source == s && !r->corked)
			return true;
	return false;
}

static bool sink_wanted(const sink *s)
{
	for (pstream *p = C.pstreams; p; p = p->next)
		if (p->sink == s && !p->corked)
			return true;
	return s->monitor && source_wanted(s->monitor);
}

static void sink_rate_changed(sink *s, unsigned rate)
{
	if (s->ss.rate == rate)
		return;
	LOG_I("%s runs at %u Hz", s->name, rate);
	s->ss.rate = rate;
	s->monitor->ss.rate = rate;
	for (pstream *p = C.pstreams; p; p = p->next)
		if (p->sink == s)
			rs_set_rates(&p->rs, p->ss.rate, rate);
	for (rstream *r = C.rstreams; r; r = r->next)
		if (r->source == s->monitor)
			rs_set_rates(&r->rs, rate, r->ss.rate);
}

/* The device gave another channel count than asked (a custom ALSA device):
 * follow it. (plughw devices always give what we ask.) */
static void sink_channels_changed(sink *s, unsigned ch)
{
	LOG_I("%s has %u channels", s->name, ch);
	uint32_t v = cvol_max(&s->vol);
	s->ss.channels = s->monitor->ss.channels = (uint8_t)ch;
	map_default(&s->map, ch);
	s->monitor->map = s->map;
	cvol_set(&s->vol, ch, v);
	cvol_set(&s->monitor->vol, ch, cvol_max(&s->monitor->vol));
	gains_init(s->monitor->gain, &s->monitor->vol, s->monitor->mute, ch);
	for (pstream *p = C.pstreams; p; p = p->next)
		if (p->sink == s) {
			remix_init(&p->rmx, &p->map, &s->map);
			rs_free(&p->rs);
			rs_init(&p->rs, ch, p->ss.rate, s->ss.rate);
		}
	for (rstream *r = C.rstreams; r; r = r->next)
		if (r->source == s->monitor)
			remix_init(&r->rmx, &s->map, &r->map);
	notify(EV_SINK, EV_CHANGE, s->index);
	notify(EV_SOURCE, EV_CHANGE, s->monitor->index);
}

static void source_channels_changed(source *s, unsigned ch)
{
	LOG_I("%s has %u channels", s->name, ch);
	s->ss.channels = (uint8_t)ch;
	map_default(&s->map, ch);
	cvol_set(&s->vol, ch, cvol_max(&s->vol));
	for (rstream *r = C.rstreams; r; r = r->next)
		if (r->source == s)
			remix_init(&r->rmx, &s->map, &r->map);
	notify(EV_SOURCE, EV_CHANGE, s->index);
}

static void sink_start(sink *s)
{
	uint64_t now = now_us();
	if (s->dev.kind == DEV_ALSA && s->card >= 0)
		cards_prepare_mixer(s->card, false);
	int err = -1;
	if (now >= s->retry_at)
		err = dev_open(&s->dev, C.cfg.rate, s->ss.channels, C.cfg.latency_ms, C.cfg.periods);
	if (err >= 0) {
		s->active = &s->dev;
	} else {
		if (now >= s->retry_at)
			LOG_E("can't open %s (%s): %s; retrying", s->name, s->dev.target ? s->dev.target : "",
			      err == -1 ? "" : strerror(-err));
		s->retry_at = now + RETRY_US;
		/* pace the streams with a silent clock meanwhile, so apps don't stall */
		if (dev_open(&s->null_dev, s->ss.rate, s->ss.channels, C.cfg.latency_ms, C.cfg.periods) < 0)
			return;
		s->active = &s->null_dev;
	}
	if (s->active->channels != s->ss.channels)
		sink_channels_changed(s, s->active->channels);
	sink_rate_changed(s, s->active->rate);
	/* start at the current volume, no ramp from whatever it was before */
	gains_init(s->gain, &s->vol, s->mute, s->ss.channels);
	s->idle_since = 0;
	notify(EV_SINK, EV_CHANGE, s->index);
}

static void sink_stop(sink *s)
{
	if (!s->active)
		return;
	dev_close(s->active);
	s->active = NULL;
	notify(EV_SINK, EV_CHANGE, s->index);
}

static void source_start(source *s)
{
	uint64_t now = now_us();
	if (now < s->retry_at)
		return;
	if (s->dev.kind == DEV_ALSA && s->card >= 0)
		cards_prepare_mixer(s->card, true);
	int err = dev_open(&s->dev, C.cfg.rate, s->ss.channels, C.cfg.latency_ms, C.cfg.periods);
	if (err < 0) {
		LOG_E("can't open %s: %s; retrying", s->name, strerror(-err));
		s->retry_at = now + RETRY_US;
		return;
	}
	s->opened = true;
	s->idle_since = 0;
	if (s->dev.channels != s->ss.channels)
		source_channels_changed(s, s->dev.channels);
	gains_init(s->gain, &s->vol, s->mute, s->ss.channels);
	if (s->ss.rate != s->dev.rate) {
		s->ss.rate = s->dev.rate;
		for (rstream *r = C.rstreams; r; r = r->next)
			if (r->source == s)
				rs_set_rates(&r->rs, s->dev.rate, r->ss.rate);
	}
	notify(EV_SOURCE, EV_CHANGE, s->index);
}

static void source_stop(source *s)
{
	if (!s->opened)
		return;
	dev_close(&s->dev);
	s->opened = false;
	notify(EV_SOURCE, EV_CHANGE, s->index);
}

static void sink_failed(sink *s, long err)
{
	LOG_E("%s stopped working: %s", s->name, strerror((int)-err));
	dev_close(s->active);
	s->active = NULL;
	s->retry_at = now_us() + RETRY_US / 2;
	if (s->dev.kind == DEV_ALSA)
		C.rescan_at = now_us() + 300000;
	sink_start(s);  /* the silent clock until the device is back (or gone) */
}

static void sink_run(sink *s, long avail)
{
	unsigned ch = s->ss.channels;
	device *d = s->active;
	if (d->prefill && avail > (long)d->period) {
		/* A device that just started wants its whole buffer at once. Give
		 * it silence and mix only the last period: the streams' own
		 * buffers then don't run dry on the first wakeup. */
		size_t n = (size_t)avail - d->period;
		float *z = scr(0, MIN(n, (size_t)MIX_CHUNK) * ch);
		memset(z, 0, MIN(n, (size_t)MIX_CHUNK) * ch * sizeof(float));
		for (size_t done = 0; done < n;) {
			size_t k = MIN(n - done, (size_t)MIX_CHUNK);
			int w = dev_write(d, z, (unsigned)k);
			if (w < 0) {
				sink_failed(s, w);
				return;
			}
			if (w == 0)
				break;
			done += (size_t)w;
		}
		avail = d->period;
	}
	d->prefill = false;
	while (avail > 0) {
		size_t n = MIN((size_t)avail, (size_t)MIX_CHUNK);
		float *mix = scr(0, n * ch);
		memset(mix, 0, n * ch * sizeof(float));
		for (pstream *p = C.pstreams, *nx; p; p = nx) {
			nx = p->next;
			if (p->sink == s)
				pstream_mix(p, mix, n);
		}
		float g1[CHANNELS_MAX];
		gains_for(&s->vol, s->mute, g1, ch);
		apply_ramp(mix, n, ch, s->gain, g1);
		memcpy(s->gain, g1, sizeof(float) * ch);
		clamp_buf(mix, n * ch);
		/* source_post reuses scratch 0 in place, so write first */
		int w = dev_write(s->active, mix, (unsigned)n);
		if (w < 0) {
			sink_failed(s, w);
			return;
		}
		if (s->monitor)
			source_post(s->monitor, mix, n);
		if ((size_t)w < n)
			break;
		avail -= (long)n;
	}
}

static void source_run(source *s, long avail)
{
	unsigned ch = s->dev.channels;
	while (avail > 0) {
		size_t n = MIN((size_t)avail, (size_t)MIX_CHUNK);
		float *buf = scr(1, n * ch);
		int r = dev_read(&s->dev, buf, (unsigned)n);
		if (r < 0) {
			LOG_E("%s stopped working: %s", s->name, strerror(-r));
			source_stop(s);
			s->retry_at = now_us() + RETRY_US / 2;
			if (s->dev.kind == DEV_ALSA)
				C.rescan_at = now_us() + 300000;
			return;
		}
		if (r == 0)
			break;
		source_post(s, buf, (size_t)r);
		avail -= r;
	}
}

/* ---------------------------------------------------------------- loop --- */

#define MAX_OWNERS 64
static struct { void *obj; bool is_sink; int first, count; } owners[MAX_OWNERS];
static int nowners;

int core_pollfds(struct pollfd *pfd, int max)
{
	int n = 0;
	nowners = 0;
	for (sink *s = C.sinks; s && nowners < MAX_OWNERS; s = s->next) {
		if (!s->active)
			continue;
		int k = dev_pollfds(s->active, pfd + n, max - n);
		owners[nowners++] = (typeof(owners[0])){s, true, n, k};
		n += k;
	}
	for (source *s = C.sources; s && nowners < MAX_OWNERS; s = s->next) {
		if (!s->opened)
			continue;
		int k = dev_pollfds(&s->dev, pfd + n, max - n);
		owners[nowners++] = (typeof(owners[0])){s, false, n, k};
		n += k;
	}
	return n;
}

void core_dispatch(struct pollfd *pfd)
{
	for (int i = 0; i < nowners; i++) {
		bool ready = false;
		for (int k = 0; k < owners[i].count; k++)
			ready |= pfd[owners[i].first + k].revents != 0;
		if (!ready)
			continue;
		if (owners[i].is_sink) {
			sink *s = owners[i].obj;
			if (!s->active)
				continue;
			long avail = dev_avail(s->active, pfd + owners[i].first, owners[i].count);
			if (avail < 0)
				sink_failed(s, avail);
			else
				sink_run(s, avail);
		} else {
			source *s = owners[i].obj;
			if (!s->opened)
				continue;
			long avail = dev_avail(&s->dev, pfd + owners[i].first, owners[i].count);
			if (avail < 0) {
				LOG_E("%s stopped working: %s", s->name, strerror((int)-avail));
				source_stop(s);
				s->retry_at = now_us() + RETRY_US / 2;
			} else {
				source_run(s, avail);
			}
		}
	}
}

void core_tick(void)
{
	uint64_t now = now_us(), idle = (uint64_t)C.cfg.idle_suspend_ms * 1000;
	if (C.rescan_at && now >= C.rescan_at) {
		C.rescan_at = 0;
		cards_scan();
	}
	for (sink *s = C.sinks; s; s = s->next) {
		bool want = sink_wanted(s);
		if (want && !s->active)
			sink_start(s);
		else if (want && s->active == &s->null_dev && s->dev.kind != DEV_NULL && now >= s->retry_at) {
			dev_close(&s->null_dev);
			s->active = NULL;
			sink_start(s);
		}
		if (want) {
			s->idle_since = 0;
		} else if (s->active) {
			if (!s->idle_since)
				s->idle_since = now;
			else if (now - s->idle_since >= idle)
				sink_stop(s);
		}
	}
	for (source *s = C.sources; s; s = s->next) {
		if (s->monitor_of)
			continue;
		bool want = source_wanted(s);
		if (want && !s->opened)
			source_start(s);
		if (want) {
			s->idle_since = 0;
		} else if (s->opened) {
			if (!s->idle_since)
				s->idle_since = now;
			else if (now - s->idle_since >= idle)
				source_stop(s);
		}
	}
	if (C.save_at && now >= C.save_at) {
		C.save_at = 0;
		state_save();
	}
}

static int until(uint64_t at, uint64_t now)
{
	if (!at)
		return -1;
	return at <= now ? 0 : (int)((at - now + 999) / 1000);
}

static void earliest(int *t, int v)
{
	if (v >= 0 && (*t < 0 || v < *t))
		*t = v;
}

int core_timeout(void)
{
	uint64_t now = now_us(), idle = (uint64_t)C.cfg.idle_suspend_ms * 1000;
	int t = -1;
	earliest(&t, until(C.rescan_at, now));
	earliest(&t, until(C.save_at, now));
	for (sink *s = C.sinks; s; s = s->next) {
		if (s->active && s->idle_since)
			earliest(&t, until(s->idle_since + idle, now));
		if (s->active == &s->null_dev && s->dev.kind != DEV_NULL && sink_wanted(s))
			earliest(&t, until(s->retry_at, now));
	}
	for (source *s = C.sources; s; s = s->next) {
		if (s->opened && s->idle_since)
			earliest(&t, until(s->idle_since + idle, now));
		if (!s->opened && !s->monitor_of && source_wanted(s))
			earliest(&t, until(s->retry_at, now));
	}
	return t;
}

void core_init(void)
{
	char host[256] = "localhost";
	gethostname(host, sizeof(host) - 1);
	C.host = xstrdup(host);
	const char *u = getenv("USER");
	C.user = xstrdup(u ? u : "user");
	state_load();
	if (!strcmp(C.cfg.backend, "file")) {
		sink_new("file_output", "File output", DEV_FILE, C.cfg.sink_file, 100);
		const char *src = C.cfg.source_spec ? C.cfg.source_spec : "sine:440";
		if (!strncmp(src, "sine:", 5))
			source_new("test_input", "Test tone input", DEV_SINE, src + 5, 100);
		else
			source_new("test_input", "Test file input", DEV_FILE, src, 100);
	} else if (!strcmp(C.cfg.backend, "null")) {
		sink_new("auto_null", "Dummy Output", DEV_NULL, NULL, 0);
	} else if (C.cfg.alsa_device) {
		sink_new("alsa_output.custom", "Sound output", DEV_ALSA, C.cfg.alsa_device, 100);
	} else {
		cards_scan();
	}
	C.started = true;
	pick_defaults();
}

void core_shutdown(void)
{
	if (C.save_at)
		state_save();
	while (C.sinks)
		sink_remove(C.sinks);
	while (C.sources)
		source_remove(C.sources);
	cards_close();
	for (int i = 0; i < 4; i++)
		free(scratch[i]);
}

/* ---------------------------------------------------------- state file --- */
/* ~/.local/state/portals-audio/state, lines of:
 *   default-sink NAME | default-source NAME | sink NAME VOLUME MUTE | source NAME VOLUME MUTE */

typedef struct saved { struct saved *next; bool is_sink; char *name; uint32_t vol; bool mute; } saved;
static saved *saved_list;

static saved *saved_get(bool is_sink, const char *name, bool create)
{
	for (saved *s = saved_list; s; s = s->next)
		if (s->is_sink == is_sink && !strcmp(s->name, name))
			return s;
	if (!create)
		return NULL;
	saved *s = xcalloc(1, sizeof(*s));
	s->is_sink = is_sink;
	s->name = xstrdup(name);
	s->vol = VOLUME_NORM;
	s->next = saved_list;
	saved_list = s;
	return s;
}

void state_load(void)
{
	if (C.cfg.state_path) {
		FILE *f = fopen(C.cfg.state_path, "r");
		char line[512], a[32], name[400];
		unsigned vol, mute;
		while (f && fgets(line, sizeof(line), f)) {
			if (sscanf(line, "default-sink %399s", name) == 1) {
				free(C.saved_default_sink);
				C.saved_default_sink = xstrdup(name);
			} else if (sscanf(line, "default-source %399s", name) == 1) {
				free(C.saved_default_source);
				C.saved_default_source = xstrdup(name);
			} else if (sscanf(line, "%31s %399s %u %u", a, name, &vol, &mute) == 4 &&
				   (!strcmp(a, "sink") || !strcmp(a, "source"))) {
				saved *s = saved_get(!strcmp(a, "sink"), name, true);
				s->vol = MIN(vol, VOLUME_MAX);
				s->mute = mute != 0;
			}
		}
		if (f)
			fclose(f);
	}
}

/* the saved volume of a device, if any */
static void state_apply(bool is_sink, const char *name, cvolume *vol, bool *mute, unsigned ch)
{
	saved *v = saved_get(is_sink, name, false);
	if (v) {
		cvol_set(vol, ch, v->vol);
		*mute = v->mute;
	}
}

void state_dirty(void)
{
	if (!C.save_at)
		C.save_at = now_us() + 1000000;
}

static void mkdirs(const char *path)
{
	char tmp[1024];
	snprintf(tmp, sizeof(tmp), "%s", path);
	for (char *p = tmp + 1; *p; p++)
		if (*p == '/') {
			*p = 0;
			mkdir(tmp, 0700);
			*p = '/';
		}
}

void state_save(void)
{
	if (!C.cfg.state_path)
		return;
	for (sink *s = C.sinks; s; s = s->next) {
		saved *v = saved_get(true, s->name, true);
		v->vol = cvol_max(&s->vol);
		v->mute = s->mute;
	}
	for (source *s = C.sources; s; s = s->next) {
		if (s->monitor_of)
			continue;
		saved *v = saved_get(false, s->name, true);
		v->vol = cvol_max(&s->vol);
		v->mute = s->mute;
	}
	mkdirs(C.cfg.state_path);
	char tmp[1100];
	snprintf(tmp, sizeof(tmp), "%s.new", C.cfg.state_path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		LOG_E("can't save %s: %s", tmp, strerror(errno));
		return;
	}
	if (C.saved_default_sink)
		fprintf(f, "default-sink %s\n", C.saved_default_sink);
	if (C.saved_default_source)
		fprintf(f, "default-source %s\n", C.saved_default_source);
	for (saved *s = saved_list; s; s = s->next)
		fprintf(f, "%s %s %u %u\n", s->is_sink ? "sink" : "source", s->name, s->vol, s->mute);
	if (fclose(f) == 0)
		rename(tmp, C.cfg.state_path);
}
