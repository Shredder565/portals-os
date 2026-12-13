/* The PulseAudio native protocol server: what libpulse clients (pactl,
 * paplay, Firefox, Wine, plasma-pa) use. Local Unix socket only, no
 * cookie check (the socket lives in the user's private runtime folder and
 * peers must be the same user), no shared memory: audio travels inline in
 * the socket. */
#include "core.h"
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define SERVER_NAME "PulseAudio (on Portals audio " PORTALS_AUDIO_VERSION ")"
#define SERVER_VERSION "16.1.0"
#define OUT_MAX (32u * 1024 * 1024)
#define READ_BUDGET (256u * 1024)
#define DRIVER "portals-audio"

static int listen_fd = -1;
static uint32_t server_cookie;

/* ------------------------------------------------------------- sending --- */

static void client_flush(client *c)
{
	while (c->out.len && !c->dead) {
		ssize_t n = send(c->fd, bb_data(&c->out), c->out.len, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n > 0) {
			bb_consume(&c->out, (size_t)n);
		} else if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
			break;
		} else {
			c->dead = true;
		}
	}
}

static void send_packet(client *c, uint32_t channel, int64_t offset, uint32_t flags,
			const void *data, size_t len)
{
	if (c->dead)
		return;
	if (c->out.len + len > OUT_MAX) {
		LOG_E("client %u isn't reading; disconnecting it", c->index);
		c->dead = true;
		return;
	}
	uint8_t h[FRAME_HEADER];
	frame_header(h, (uint32_t)len, channel, offset, flags);
	bb_append(&c->out, h, sizeof(h));
	bb_append(&c->out, data, len);
}

static void send_ts(client *c, tsw *t)
{
	send_packet(c, CONTROL_CHANNEL, 0, 0, t->data, t->len);
	tw_free(t);
}

static void reply_simple(client *c, uint32_t tag)
{
	tsw t;
	tw_init(&t);
	tw_cmd(&t, CMD_REPLY, tag);
	send_ts(c, &t);
}

static void reply_error(client *c, uint32_t tag, uint32_t err)
{
	tsw t;
	tw_init(&t);
	tw_cmd(&t, CMD_ERROR, tag);
	tw_u32(&t, err);
	send_ts(c, &t);
}

static void reply_start(tsw *t, uint32_t tag)
{
	tw_init(t);
	tw_cmd(t, CMD_REPLY, tag);
}

void notify(uint32_t facility, uint32_t type, uint32_t index)
{
	for (client *c = C.clients; c; c = c->next) {
		if (!c->authed || c->dead || !(c->sub_mask & (1u << facility)))
			continue;
		tsw t;
		tw_init(&t);
		tw_cmd(&t, CMD_SUBSCRIBE_EVENT, INVALID_INDEX);
		tw_u32(&t, facility | type);
		tw_u32(&t, index);
		send_ts(c, &t);
	}
}

static void send_simple_event(client *c, uint32_t cmd, uint32_t channel)
{
	tsw t;
	tw_init(&t);
	tw_cmd(&t, cmd, INVALID_INDEX);
	tw_u32(&t, channel);
	send_ts(c, &t);
}

void send_request(pstream *s, uint32_t bytes)
{
	tsw t;
	tw_init(&t);
	tw_cmd(&t, CMD_REQUEST, INVALID_INDEX);
	tw_u32(&t, s->channel);
	tw_u32(&t, bytes);
	send_ts(s->client, &t);
}

void send_started(pstream *s)
{
	if (s->client->version >= 13)
		send_simple_event(s->client, CMD_STARTED, s->channel);
}

void send_underflow(pstream *s)
{
	tsw t;
	tw_init(&t);
	tw_cmd(&t, CMD_UNDERFLOW, INVALID_INDEX);
	tw_u32(&t, s->channel);
	if (s->client->version >= 23)
		tw_s64(&t, s->read_index);
	send_ts(s->client, &t);
}

void send_drain_ack(pstream *s, uint32_t tag) { reply_simple(s->client, tag); }

void send_overflow(rstream *s) { send_simple_event(s->client, CMD_OVERFLOW, s->channel); }

void send_record_data(rstream *s, const uint8_t *data, size_t len)
{
	/* in pieces of at most 64 KiB, like PulseAudio's memblocks */
	while (len) {
		size_t k = MIN(len, (size_t)65536);
		k -= k % frame_size(&s->ss);
		if (!k)
			k = len;
		send_packet(s->client, s->channel, 0, 0, data, k);
		data += k;
		len -= k;
	}
}

void send_pstream_moved(pstream *s)
{
	client *c = s->client;
	if (c->version < 12)
		return;
	tsw t;
	tw_init(&t);
	tw_cmd(&t, CMD_PLAYBACK_STREAM_MOVED, INVALID_INDEX);
	tw_u32(&t, s->channel);
	tw_u32(&t, s->sink->index);
	tw_str(&t, s->sink->name);
	tw_bool(&t, false);
	if (c->version >= 13) {
		tw_u32(&t, s->maxlength);
		tw_u32(&t, s->tlength);
		tw_u32(&t, s->prebuf);
		tw_u32(&t, s->minreq);
		tw_usec(&t, C.cfg.latency_ms * 1000ull);
	}
	send_ts(c, &t);
}

void send_rstream_moved(rstream *s)
{
	client *c = s->client;
	if (c->version < 12)
		return;
	tsw t;
	tw_init(&t);
	tw_cmd(&t, CMD_RECORD_STREAM_MOVED, INVALID_INDEX);
	tw_u32(&t, s->channel);
	tw_u32(&t, s->source->index);
	tw_str(&t, s->source->name);
	tw_bool(&t, false);
	if (c->version >= 13) {
		tw_u32(&t, s->maxlength);
		tw_u32(&t, s->fragsize);
		tw_usec(&t, C.cfg.latency_ms * 1000ull);
	}
	send_ts(c, &t);
}

void send_pstream_killed(pstream *s) { send_simple_event(s->client, CMD_PLAYBACK_STREAM_KILLED, s->channel); }
void send_rstream_killed(rstream *s) { send_simple_event(s->client, CMD_RECORD_STREAM_KILLED, s->channel); }

/* ---------------------------------------------------------- info fills --- */

static void put_format(tsw *t, const sample_spec *ss)
{
	proplist p = {0};
	char v[64];
	if (ss) {
		snprintf(v, sizeof(v), "\"%s\"", format_name(ss->format));
		pl_sets(&p, "format.sample_format", v);
		snprintf(v, sizeof(v), "%u", ss->rate);
		pl_sets(&p, "format.rate", v);
		snprintf(v, sizeof(v), "%u", ss->channels);
		pl_sets(&p, "format.channels", v);
	}
	tw_format(t, ENCODING_PCM, &p);
	pl_free(&p);
}

static void put_ports(tsw *t, client *c, const port *ports, unsigned n, unsigned active)
{
	tw_u32(t, n);
	for (unsigned i = 0; i < n; i++) {
		tw_str(t, ports[i].name);
		tw_str(t, ports[i].desc);
		tw_u32(t, ports[i].priority);
		if (c->version >= 24) {
			tw_u32(t, ports[i].available);
			if (c->version >= 34) {
				tw_str(t, NULL);   /* availability group */
				tw_u32(t, 0);      /* type: unknown */
			}
		}
	}
	tw_str(t, n ? ports[active].name : NULL);
}

static void fill_sink(tsw *t, client *c, sink *s)
{
	tw_u32(t, s->index);
	tw_str(t, s->name);
	tw_str(t, s->desc);
	tw_ss(t, &s->ss);
	tw_map(t, &s->map);
	tw_u32(t, INVALID_INDEX);
	tw_cvol(t, &s->vol);
	tw_bool(t, s->mute);
	tw_u32(t, s->monitor->index);
	tw_str(t, s->monitor->name);
	tw_usec(t, sink_latency_us(s));
	tw_str(t, DRIVER);
	tw_u32(t, DEV_LATENCY | DEV_DECIBEL_VOLUME | (s->dev.kind == DEV_ALSA ? DEV_HARDWARE : 0));
	if (c->version >= 13) {
		tw_props(t, &s->props);
		tw_usec(t, C.cfg.latency_ms * 1000ull);
	}
	if (c->version >= 15) {
		tw_vol(t, VOLUME_NORM);
		tw_u32(t, sink_state(s));
		tw_u32(t, VOLUME_NORM + 1);
		tw_u32(t, INVALID_INDEX);
	}
	if (c->version >= 16)
		put_ports(t, c, s->ports, s->nports, s->active_port);
	if (c->version >= 21) {
		tw_u8(t, 1);
		put_format(t, NULL);
	}
}

static void fill_source(tsw *t, client *c, source *s)
{
	tw_u32(t, s->index);
	tw_str(t, s->name);
	tw_str(t, s->desc);
	tw_ss(t, &s->ss);
	tw_map(t, &s->map);
	tw_u32(t, INVALID_INDEX);
	tw_cvol(t, &s->vol);
	tw_bool(t, s->mute);
	tw_u32(t, s->monitor_of ? s->monitor_of->index : INVALID_INDEX);
	tw_str(t, s->monitor_of ? s->monitor_of->name : NULL);
	tw_usec(t, source_latency_us(s));
	tw_str(t, DRIVER);
	tw_u32(t, DEV_LATENCY | DEV_DECIBEL_VOLUME | (s->dev.kind == DEV_ALSA ? DEV_HARDWARE : 0));
	if (c->version >= 13) {
		tw_props(t, &s->props);
		tw_usec(t, C.cfg.latency_ms * 1000ull);
	}
	if (c->version >= 15) {
		tw_vol(t, VOLUME_NORM);
		tw_u32(t, source_state(s));
		tw_u32(t, VOLUME_NORM + 1);
		tw_u32(t, INVALID_INDEX);
	}
	if (c->version >= 16)
		put_ports(t, c, s->ports, s->nports, s->active_port);
	if (c->version >= 22) {
		tw_u8(t, 1);
		put_format(t, NULL);
	}
}

static const char *stream_name(const proplist *p, const char *fallback)
{
	const char *n = pl_gets(p, "media.name");
	return n ? n : fallback;
}

static void fill_sink_input(tsw *t, client *c, pstream *s)
{
	tw_u32(t, s->index);
	tw_str(t, stream_name(&s->props, "Playback Stream"));
	tw_u32(t, INVALID_INDEX);
	tw_u32(t, s->client->index);
	tw_u32(t, s->sink->index);
	tw_ss(t, &s->ss);
	tw_map(t, &s->map);
	tw_cvol(t, &s->vol);
	tw_usec(t, bytes_to_usec(s->q.len, &s->ss));
	tw_usec(t, sink_latency_us(s->sink));
	tw_str(t, s->rs.half ? "windowed-sinc" : "copy");
	tw_str(t, DRIVER);
	if (c->version >= 11)
		tw_bool(t, s->mute);
	if (c->version >= 13)
		tw_props(t, &s->props);
	if (c->version >= 19)
		tw_bool(t, s->corked);
	if (c->version >= 20) {
		tw_bool(t, true);
		tw_bool(t, true);
	}
	if (c->version >= 21)
		put_format(t, &s->ss);
}

static void fill_source_output(tsw *t, client *c, rstream *s)
{
	tw_u32(t, s->index);
	tw_str(t, stream_name(&s->props, "Record Stream"));
	tw_u32(t, INVALID_INDEX);
	tw_u32(t, s->client->index);
	tw_u32(t, s->source->index);
	tw_ss(t, &s->ss);
	tw_map(t, &s->map);
	tw_usec(t, bytes_to_usec(s->out.len, &s->ss));
	tw_usec(t, source_latency_us(s->source));
	tw_str(t, s->peak_detect ? "peaks" : s->rs.half ? "windowed-sinc" : "copy");
	tw_str(t, DRIVER);
	if (c->version >= 13)
		tw_props(t, &s->props);
	if (c->version >= 19)
		tw_bool(t, s->corked);
	if (c->version >= 22) {
		tw_cvol(t, &s->vol);
		tw_bool(t, s->mute);
		tw_bool(t, true);
		tw_bool(t, true);
		put_format(t, &s->ss);
	}
}

static void fill_client(tsw *t, client *c, client *x)
{
	tw_u32(t, x->index);
	const char *n = pl_gets(&x->props, "application.name");
	tw_str(t, n ? n : "Unknown");
	tw_u32(t, INVALID_INDEX);
	tw_str(t, DRIVER);
	if (c->version >= 13)
		tw_props(t, &x->props);
}

/* ------------------------------------------------------------ commands --- */

static pstream *pstream_by_channel(client *c, uint32_t ch)
{
	for (pstream *s = C.pstreams; s; s = s->next)
		if (s->client == c && s->channel == ch)
			return s;
	return NULL;
}

static rstream *rstream_by_channel(client *c, uint32_t ch)
{
	for (rstream *s = C.rstreams; s; s = s->next)
		if (s->client == c && s->channel == ch)
			return s;
	return NULL;
}

static pstream *pstream_by_index(uint32_t i)
{
	for (pstream *s = C.pstreams; s; s = s->next)
		if (s->index == i)
			return s;
	return NULL;
}

static rstream *rstream_by_index(uint32_t i)
{
	for (rstream *s = C.rstreams; s; s = s->next)
		if (s->index == i)
			return s;
	return NULL;
}

static client *client_by_index(uint32_t i)
{
	for (client *c = C.clients; c; c = c->next)
		if (c->index == i && !c->dead)
			return c;
	return NULL;
}

static void add_client_props(client *c, proplist *p)
{
	/* streams inherit the client's application.* properties */
	for (unsigned i = 0; i < c->props.n; i++)
		if (!strncmp(c->props.items[i].key, "application.", 12))
			pl_update(p, PROPLIST_MERGE, &(proplist){&c->props.items[i], 1});
}

/* a stream created with pa_stream_new_extended: the spec is in a format */
static void ss_from_format(sample_spec *ss, channel_map *map, const proplist *f)
{
	char buf[64];
	const char *v = pl_gets(f, "format.sample_format");
	if (v) {
		snprintf(buf, sizeof(buf), "%s", v[0] == '"' ? v + 1 : v);
		char *q = strchr(buf, '"');
		if (q)
			*q = 0;
		int fmt = format_from_name(buf);
		if (fmt >= 0)
			ss->format = (uint8_t)fmt;
	}
	if ((v = pl_gets(f, "format.rate")))
		ss->rate = (uint32_t)strtoul(v, NULL, 10);
	if ((v = pl_gets(f, "format.channels")))
		ss->channels = (uint8_t)strtoul(v, NULL, 10);
	if (map->channels != ss->channels)
		map_default(map, ss->channels);
}

static void cmd_create_playback(client *c, uint32_t tag, tsr *t)
{
	sample_spec ss;
	channel_map map;
	cvolume vol;
	uint32_t sink_index, maxlength, tlength, prebuf, minreq;
	const char *sink_name, *name = NULL;
	bool corked, muted = false, adjust = false, volume_set = true, muted_set = false;
	bool fix_format = false, fix_rate = false, fix_channels = false, variable_rate = false;
	bool early = false, relative = false;
	proplist props = {0}, fmt_props = {0};
	uint8_t n_formats = 0, enc;

	if (c->version < 13)
		name = tr_str(t);
	tr_ss(t, &ss);
	tr_map(t, &map);
	sink_index = tr_u32(t);
	sink_name = tr_str(t);
	maxlength = tr_u32(t);
	corked = tr_bool(t);
	tlength = tr_u32(t);
	prebuf = tr_u32(t);
	minreq = tr_u32(t);
	tr_u32(t); /* sync id */
	tr_cvol(t, &vol);
	if (c->version >= 12) {
		tr_bool(t);            /* no_remap */
		tr_bool(t);            /* no_remix */
		fix_format = tr_bool(t);
		fix_rate = tr_bool(t);
		fix_channels = tr_bool(t);
		tr_bool(t);            /* no_move */
		variable_rate = tr_bool(t);
	}
	if (c->version >= 13) {
		muted = tr_bool(t);
		adjust = tr_bool(t);
		tr_props(t, &props);
	}
	if (c->version >= 14) {
		volume_set = tr_bool(t);
		early = tr_bool(t);
	}
	if (c->version >= 15) {
		muted_set = tr_bool(t);
		tr_bool(t);            /* dont_inhibit_auto_suspend */
		tr_bool(t);            /* fail_on_suspend */
	}
	if (c->version >= 17)
		relative = tr_bool(t);
	if (c->version >= 18)
		tr_bool(t);            /* passthrough */
	if (c->version >= 21) {
		n_formats = tr_u8(t);
		for (unsigned i = 0; i < n_formats && !t->err; i++) {
			proplist fp = {0};
			tr_format(t, &enc, &fp);
			if (enc == ENCODING_PCM && !fmt_props.n && fp.n)
				pl_copy(&fmt_props, &fp);
			pl_free(&fp);
		}
	}
	(void)relative;
	if (t->err) {
		pl_free(&props);
		pl_free(&fmt_props);
		c->dead = true;
		return;
	}
	sink *sk = (sink_index != INVALID_INDEX || (sink_name && *sink_name))
		? sink_find(sink_index, sink_name) : C.default_sink;
	bool explicit_sink = sk && sk != C.default_sink;
	if (!sk) {
		pl_free(&props);
		pl_free(&fmt_props);
		reply_error(c, tag, ERR_NOENTITY);
		return;
	}
	if (!ss_valid(&ss) && n_formats) {
		ss = (sample_spec){FMT_FLOAT32LE, sk->ss.channels, sk->ss.rate};
		ss_from_format(&ss, &map, &fmt_props);
	}
	pl_free(&fmt_props);
	if (fix_format)
		ss.format = FMT_FLOAT32LE;
	if (fix_rate)
		ss.rate = sk->ss.rate;
	if (fix_channels) {
		ss.channels = sk->ss.channels;
		map = sk->map;
	}
	if (!map_valid(&map) || map.channels != ss.channels)
		map_default(&map, ss.channels);
	if (!ss_valid(&ss)) {
		pl_free(&props);
		reply_error(c, tag, ERR_INVALID);
		return;
	}
	pstream *s = pstream_new(c, sk, &ss, &map);
	s->channel = c->next_channel++;
	s->explicit_sink = explicit_sink;
	s->corked = corked;
	s->adjust_latency = adjust;
	s->early_requests = early;
	s->variable_rate = variable_rate;
	s->props = props;
	if (name)
		pl_sets(&s->props, "media.name", name);
	add_client_props(c, &s->props);
	if (volume_set && cvol_valid(&vol)) {
		if (vol.channels == ss.channels)
			s->vol = vol;
		else
			cvol_set(&s->vol, ss.channels, cvol_max(&vol));
	}
	if (c->version < 15 || muted_set)
		s->mute = muted;
	pstream_set_attr(s, maxlength, tlength, prebuf, minreq);
	s->requested = s->tlength;
	LOG_D("client %u: playback %u (%s %u ch %u Hz) on %s, tlength %u prebuf %u minreq %u",
	      c->index, s->index, format_name(ss.format), ss.channels, ss.rate, sk->name,
	      s->tlength, s->prebuf, s->minreq);

	tsw r;
	reply_start(&r, tag);
	tw_u32(&r, s->channel);
	tw_u32(&r, s->index);
	tw_u32(&r, s->tlength);    /* missing: the client may write this much */
	if (c->version >= 9) {
		tw_u32(&r, s->maxlength);
		tw_u32(&r, s->tlength);
		tw_u32(&r, s->prebuf);
		tw_u32(&r, s->minreq);
	}
	if (c->version >= 12) {
		tw_ss(&r, &s->ss);
		tw_map(&r, &s->map);
		tw_u32(&r, sk->index);
		tw_str(&r, sk->name);
		tw_bool(&r, false);   /* never "suspended": the output opens for this stream */
	}
	if (c->version >= 13)
		tw_usec(&r, C.cfg.latency_ms * 1000ull);
	if (c->version >= 21)
		put_format(&r, &s->ss);
	send_ts(c, &r);
	notify(EV_SINK_INPUT, EV_NEW, s->index);
}

static void cmd_create_record(client *c, uint32_t tag, tsr *t)
{
	sample_spec ss;
	channel_map map;
	cvolume vol = {0};
	uint32_t source_index, maxlength, fragsize;
	const char *source_name, *name = NULL;
	bool corked, peak = false, fix_format = false, fix_rate = false, fix_channels = false;
	bool muted = false, volume_set = false, muted_set = false;
	proplist props = {0}, fmt_props = {0};
	uint8_t n_formats = 0, enc;

	if (c->version < 13)
		name = tr_str(t);
	tr_ss(t, &ss);
	tr_map(t, &map);
	source_index = tr_u32(t);
	source_name = tr_str(t);
	maxlength = tr_u32(t);
	corked = tr_bool(t);
	fragsize = tr_u32(t);
	if (c->version >= 12) {
		tr_bool(t);
		tr_bool(t);
		fix_format = tr_bool(t);
		fix_rate = tr_bool(t);
		fix_channels = tr_bool(t);
		tr_bool(t);
		tr_bool(t);
	}
	if (c->version >= 13) {
		peak = tr_bool(t);
		tr_bool(t);            /* adjust_latency */
		tr_props(t, &props);
		tr_u32(t);             /* direct_on_input */
	}
	if (c->version >= 14)
		tr_bool(t);            /* early_requests */
	if (c->version >= 15) {
		tr_bool(t);
		tr_bool(t);
	}
	if (c->version >= 22) {
		n_formats = tr_u8(t);
		for (unsigned i = 0; i < n_formats && !t->err; i++) {
			proplist fp = {0};
			tr_format(t, &enc, &fp);
			if (enc == ENCODING_PCM && !fmt_props.n && fp.n)
				pl_copy(&fmt_props, &fp);
			pl_free(&fp);
		}
		tr_cvol(t, &vol);
		muted = tr_bool(t);
		volume_set = tr_bool(t);
		muted_set = tr_bool(t);
		tr_bool(t);            /* relative volume */
	}
	if (c->version >= 23)
		tr_bool(t);            /* passthrough */
	if (t->err) {
		pl_free(&props);
		pl_free(&fmt_props);
		c->dead = true;
		return;
	}
	source *src = (source_index != INVALID_INDEX || (source_name && *source_name))
		? source_find(source_index, source_name) : C.default_source;
	if (!src) {
		pl_free(&props);
		pl_free(&fmt_props);
		reply_error(c, tag, ERR_NOENTITY);
		return;
	}
	if (!ss_valid(&ss) && n_formats) {
		ss = (sample_spec){FMT_FLOAT32LE, src->ss.channels, src->ss.rate};
		ss_from_format(&ss, &map, &fmt_props);
	}
	pl_free(&fmt_props);
	if (fix_format)
		ss.format = FMT_FLOAT32LE;
	if (fix_rate)
		ss.rate = src->ss.rate;
	if (fix_channels) {
		ss.channels = src->ss.channels;
		map = src->map;
	}
	if (!map_valid(&map) || map.channels != ss.channels)
		map_default(&map, ss.channels);
	if (!ss_valid(&ss)) {
		pl_free(&props);
		reply_error(c, tag, ERR_INVALID);
		return;
	}
	rstream *s = rstream_new(c, src, &ss, &map);
	s->channel = c->next_channel++;
	s->explicit_source = source_name && *source_name && strcmp(source_name, "@DEFAULT_SOURCE@") &&
			     strcmp(source_name, "@DEFAULT_MONITOR@");
	s->corked = corked;
	s->peak_detect = peak;
	s->props = props;
	if (name)
		pl_sets(&s->props, "media.name", name);
	add_client_props(c, &s->props);
	if (volume_set && cvol_valid(&vol))
		cvol_set(&s->vol, ss.channels, cvol_max(&vol));
	if (muted_set)
		s->mute = muted;
	rstream_set_attr(s, maxlength, fragsize);
	LOG_D("client %u: record %u (%s %u ch %u Hz) from %s, fragsize %u%s", c->index, s->index,
	      format_name(ss.format), ss.channels, ss.rate, src->name, s->fragsize, peak ? " peaks" : "");

	tsw r;
	reply_start(&r, tag);
	tw_u32(&r, s->channel);
	tw_u32(&r, s->index);
	if (c->version >= 9) {
		tw_u32(&r, s->maxlength);
		tw_u32(&r, s->fragsize);
	}
	if (c->version >= 12) {
		tw_ss(&r, &s->ss);
		tw_map(&r, &s->map);
		tw_u32(&r, src->index);
		tw_str(&r, src->name);
		tw_bool(&r, false);
	}
	if (c->version >= 13)
		tw_usec(&r, C.cfg.latency_ms * 1000ull);
	if (c->version >= 22)
		put_format(&r, &s->ss);
	send_ts(c, &r);
	notify(EV_SOURCE_OUTPUT, EV_NEW, s->index);
}

static void cmd_playback_latency(client *c, uint32_t tag, tsr *t)
{
	uint32_t ch = tr_u32(t);
	uint64_t tv = tr_tv(t);
	pstream *s = pstream_by_channel(c, ch);
	if (t->err || !s) {
		reply_error(c, tag, t->err ? ERR_PROTOCOL : ERR_NOENTITY);
		return;
	}
	tsw r;
	reply_start(&r, tag);
	tw_usec(&r, pstream_latency_us(s));
	tw_usec(&r, 0);
	tw_bool(&r, s->playing && !s->corked && s->sink->active);
	tw_tv(&r, tv);
	tw_tv(&r, wall_us());
	tw_s64(&r, s->write_index);
	tw_s64(&r, s->read_index);
	if (c->version >= 13) {
		tw_u64(&r, s->underrun_for);
		tw_u64(&r, s->playing_for);
	}
	send_ts(c, &r);
}

static void cmd_record_latency(client *c, uint32_t tag, tsr *t)
{
	uint32_t ch = tr_u32(t);
	uint64_t tv = tr_tv(t);
	rstream *s = rstream_by_channel(c, ch);
	if (t->err || !s) {
		reply_error(c, tag, t->err ? ERR_PROTOCOL : ERR_NOENTITY);
		return;
	}
	tsw r;
	reply_start(&r, tag);
	tw_usec(&r, s->source->monitor_of ? sink_latency_us(s->source->monitor_of) : 0);
	tw_usec(&r, source_latency_us(s->source) + bytes_to_usec(s->out.len, &s->ss));
	tw_bool(&r, !s->corked && source_state(s->source) == STATE_RUNNING);
	tw_tv(&r, tv);
	tw_tv(&r, wall_us());
	tw_s64(&r, s->write_index);
	tw_s64(&r, s->read_index);
	send_ts(c, &r);
}

static void cmd_server_info(client *c, uint32_t tag)
{
	sink *ds = C.default_sink;
	sample_spec ss = ds ? ds->ss : (sample_spec){FMT_FLOAT32LE, (uint8_t)C.cfg.channels, C.cfg.rate};
	channel_map map;
	map_default(&map, ss.channels);
	tsw r;
	reply_start(&r, tag);
	tw_str(&r, SERVER_NAME);
	tw_str(&r, SERVER_VERSION);
	tw_str(&r, C.user);
	tw_str(&r, C.host);
	tw_ss(&r, &ss);
	tw_str(&r, ds ? ds->name : NULL);
	tw_str(&r, C.default_source ? C.default_source->name : NULL);
	tw_u32(&r, server_cookie);
	if (c->version >= 15)
		tw_map(&r, &map);
	send_ts(c, &r);
}

static void cmd_info(client *c, uint32_t cmd, uint32_t tag, tsr *t)
{
	tsw r;
	uint32_t idx = INVALID_INDEX;
	const char *name = NULL;
	bool list = cmd == CMD_GET_SINK_INFO_LIST || cmd == CMD_GET_SOURCE_INFO_LIST ||
		    cmd == CMD_GET_CLIENT_INFO_LIST || cmd == CMD_GET_SINK_INPUT_INFO_LIST ||
		    cmd == CMD_GET_SOURCE_OUTPUT_INFO_LIST || cmd == CMD_GET_MODULE_INFO_LIST ||
		    cmd == CMD_GET_SAMPLE_INFO_LIST || cmd == CMD_GET_CARD_INFO_LIST;
	if (!list) {
		idx = tr_u32(t);
		if (cmd == CMD_GET_SINK_INFO || cmd == CMD_GET_SOURCE_INFO ||
		    cmd == CMD_GET_SAMPLE_INFO || cmd == CMD_GET_CARD_INFO)
			name = tr_str(t);
		if (t->err) {
			reply_error(c, tag, ERR_PROTOCOL);
			return;
		}
	}
	reply_start(&r, tag);
	bool found = list;
	switch (cmd) {
	case CMD_GET_SINK_INFO_LIST:
		for (sink *s = C.sinks; s; s = s->next)
			fill_sink(&r, c, s);
		break;
	case CMD_GET_SINK_INFO: {
		sink *s = sink_find(idx, name);
		if ((found = s))
			fill_sink(&r, c, s);
		break;
	}
	case CMD_GET_SOURCE_INFO_LIST:
		for (source *s = C.sources; s; s = s->next)
			fill_source(&r, c, s);
		break;
	case CMD_GET_SOURCE_INFO: {
		source *s = source_find(idx, name);
		if ((found = s))
			fill_source(&r, c, s);
		break;
	}
	case CMD_GET_CLIENT_INFO_LIST:
		for (client *x = C.clients; x; x = x->next)
			if (x->authed && !x->dead)
				fill_client(&r, c, x);
		break;
	case CMD_GET_CLIENT_INFO: {
		client *x = client_by_index(idx);
		if ((found = x))
			fill_client(&r, c, x);
		break;
	}
	case CMD_GET_SINK_INPUT_INFO_LIST:
		for (pstream *s = C.pstreams; s; s = s->next)
			fill_sink_input(&r, c, s);
		break;
	case CMD_GET_SINK_INPUT_INFO: {
		pstream *s = pstream_by_index(idx);
		if ((found = s))
			fill_sink_input(&r, c, s);
		break;
	}
	case CMD_GET_SOURCE_OUTPUT_INFO_LIST:
		for (rstream *s = C.rstreams; s; s = s->next)
			fill_source_output(&r, c, s);
		break;
	case CMD_GET_SOURCE_OUTPUT_INFO: {
		rstream *s = rstream_by_index(idx);
		if ((found = s))
			fill_source_output(&r, c, s);
		break;
	}
	default:   /* modules, samples, cards: none */
		break;
	}
	if (!found) {
		tw_free(&r);
		reply_error(c, tag, ERR_NOENTITY);
		return;
	}
	send_ts(c, &r);
}

static void cmd_volume(client *c, uint32_t cmd, uint32_t tag, tsr *t)
{
	uint32_t idx = tr_u32(t);
	const char *name = NULL;
	cvolume v = {0};
	bool mute = false, is_mute = cmd == CMD_SET_SINK_MUTE || cmd == CMD_SET_SOURCE_MUTE ||
				   cmd == CMD_SET_SINK_INPUT_MUTE || cmd == CMD_SET_SOURCE_OUTPUT_MUTE;
	if (cmd == CMD_SET_SINK_VOLUME || cmd == CMD_SET_SOURCE_VOLUME || cmd == CMD_SET_SINK_MUTE ||
	    cmd == CMD_SET_SOURCE_MUTE)
		name = tr_str(t);
	if (is_mute)
		mute = tr_bool(t);
	else
		tr_cvol(t, &v);
	if (t->err || (!is_mute && !cvol_valid(&v))) {
		reply_error(c, tag, t->err ? ERR_PROTOCOL : ERR_INVALID);
		return;
	}
	switch (cmd) {
	case CMD_SET_SINK_VOLUME:
	case CMD_SET_SINK_MUTE: {
		sink *s = sink_find(idx, name);
		if (!s)
			goto noent;
		sink_set_volume(s, is_mute ? NULL : &v, mute, is_mute);
		break;
	}
	case CMD_SET_SOURCE_VOLUME:
	case CMD_SET_SOURCE_MUTE: {
		source *s = source_find(idx, name);
		if (!s)
			goto noent;
		source_set_volume(s, is_mute ? NULL : &v, mute, is_mute);
		break;
	}
	case CMD_SET_SINK_INPUT_VOLUME:
	case CMD_SET_SINK_INPUT_MUTE: {
		pstream *s = pstream_by_index(idx);
		if (!s)
			goto noent;
		if (is_mute)
			s->mute = mute;
		else if (v.channels == s->ss.channels)
			s->vol = v;
		else
			cvol_set(&s->vol, s->ss.channels, cvol_max(&v));
		notify(EV_SINK_INPUT, EV_CHANGE, s->index);
		break;
	}
	default: {
		rstream *s = rstream_by_index(idx);
		if (!s)
			goto noent;
		if (is_mute)
			s->mute = mute;
		else
			cvol_set(&s->vol, s->ss.channels, cvol_max(&v));
		notify(EV_SOURCE_OUTPUT, EV_CHANGE, s->index);
	}
	}
	reply_simple(c, tag);
	return;
noent:
	reply_error(c, tag, ERR_NOENTITY);
}

static void cmd_stream(client *c, uint32_t cmd, uint32_t tag, tsr *t)
{
	uint32_t ch = tr_u32(t);
	bool record = cmd == CMD_DELETE_RECORD_STREAM || cmd == CMD_CORK_RECORD_STREAM ||
		      cmd == CMD_FLUSH_RECORD_STREAM || cmd == CMD_SET_RECORD_STREAM_NAME ||
		      cmd == CMD_SET_RECORD_STREAM_BUFFER_ATTR ||
		      cmd == CMD_UPDATE_RECORD_STREAM_SAMPLE_RATE;
	pstream *p = record ? NULL : pstream_by_channel(c, ch);
	rstream *r = record ? rstream_by_channel(c, ch) : NULL;
	if (t->err) {
		reply_error(c, tag, ERR_PROTOCOL);
		return;
	}
	if (!p && !r) {
		reply_error(c, tag, ERR_NOENTITY);
		return;
	}
	tsw rep;
	switch (cmd) {
	case CMD_DELETE_PLAYBACK_STREAM:
		pstream_free(p);
		break;
	case CMD_DELETE_RECORD_STREAM:
		rstream_free(r);
		break;
	case CMD_DRAIN_PLAYBACK_STREAM:
		if (p->draining)
			reply_simple(c, p->drain_tag);   /* superseded */
		if (!p->q.len && !p->playing && !p->corked) {
			break;
		}
		p->draining = true;
		p->drain_tag = tag;
		return;                           /* answered when played */
	case CMD_CORK_PLAYBACK_STREAM:
		p->corked = tr_bool(t);
		if (!p->corked)   /* resuming from silence: start at the volume, no ramp */
			pstream_snap_volume(p);
		notify(EV_SINK_INPUT, EV_CHANGE, p->index);
		break;
	case CMD_CORK_RECORD_STREAM:
		r->corked = tr_bool(t);
		notify(EV_SOURCE_OUTPUT, EV_CHANGE, r->index);
		break;
	case CMD_FLUSH_PLAYBACK_STREAM:
		pstream_flush(p);
		break;
	case CMD_FLUSH_RECORD_STREAM:
		r->read_index += (int64_t)r->out.len;
		bb_clear(&r->out);
		break;
	case CMD_TRIGGER_PLAYBACK_STREAM:
		if (p->q.len && !p->playing) {
			p->playing = true;
			p->underrun_sent = false;
			send_started(p);
		}
		break;
	case CMD_PREBUF_PLAYBACK_STREAM:
		p->playing = false;
		break;
	case CMD_SET_PLAYBACK_STREAM_NAME:
	case CMD_SET_RECORD_STREAM_NAME: {
		const char *n = tr_str(t);
		if (!n) {
			reply_error(c, tag, ERR_INVALID);
			return;
		}
		pl_sets(p ? &p->props : &r->props, "media.name", n);
		notify(p ? EV_SINK_INPUT : EV_SOURCE_OUTPUT, EV_CHANGE, p ? p->index : r->index);
		break;
	}
	case CMD_SET_PLAYBACK_STREAM_BUFFER_ATTR: {
		uint32_t ml = tr_u32(t), tl = tr_u32(t), pb = tr_u32(t), mr = tr_u32(t);
		if (c->version >= 13)
			p->adjust_latency = tr_bool(t);
		if (c->version >= 14)
			p->early_requests = tr_bool(t);
		pstream_set_attr(p, ml, tl, pb, mr);
		reply_start(&rep, tag);
		tw_u32(&rep, p->maxlength);
		tw_u32(&rep, p->tlength);
		tw_u32(&rep, p->prebuf);
		tw_u32(&rep, p->minreq);
		if (c->version >= 13)
			tw_usec(&rep, C.cfg.latency_ms * 1000ull);
		send_ts(c, &rep);
		pstream_request(p);
		return;
	}
	case CMD_SET_RECORD_STREAM_BUFFER_ATTR: {
		uint32_t ml = tr_u32(t), fr = tr_u32(t);
		if (c->version >= 13)
			tr_bool(t);
		if (c->version >= 14)
			tr_bool(t);
		rstream_set_attr(r, ml, fr);
		reply_start(&rep, tag);
		tw_u32(&rep, r->maxlength);
		tw_u32(&rep, r->fragsize);
		if (c->version >= 13)
			tw_usec(&rep, C.cfg.latency_ms * 1000ull);
		send_ts(c, &rep);
		return;
	}
	case CMD_UPDATE_PLAYBACK_STREAM_SAMPLE_RATE:
	case CMD_UPDATE_RECORD_STREAM_SAMPLE_RATE: {
		uint32_t rate = tr_u32(t);
		if (t->err || !rate || rate > 768000) {
			reply_error(c, tag, ERR_INVALID);
			return;
		}
		if (p)
			pstream_set_rate(p, rate);
		else
			rstream_set_rate(r, rate);
		break;
	}
	}
	if (t->err) {
		reply_error(c, tag, ERR_PROTOCOL);
		return;
	}
	reply_simple(c, tag);
}

static void cmd_proplist(client *c, uint32_t cmd, uint32_t tag, tsr *t)
{
	proplist *target = NULL;
	uint32_t fac = EV_CLIENT, idx = c->index;
	if (cmd != CMD_UPDATE_CLIENT_PROPLIST && cmd != CMD_REMOVE_CLIENT_PROPLIST) {
		uint32_t ch = tr_u32(t);
		bool rec = cmd == CMD_UPDATE_RECORD_STREAM_PROPLIST || cmd == CMD_REMOVE_RECORD_STREAM_PROPLIST;
		pstream *p = rec ? NULL : pstream_by_channel(c, ch);
		rstream *r = rec ? rstream_by_channel(c, ch) : NULL;
		if (p) {
			target = &p->props;
			fac = EV_SINK_INPUT;
			idx = p->index;
		} else if (r) {
			target = &r->props;
			fac = EV_SOURCE_OUTPUT;
			idx = r->index;
		}
	} else {
		target = &c->props;
	}
	if (!target) {
		reply_error(c, tag, ERR_NOENTITY);
		return;
	}
	if (cmd == CMD_UPDATE_CLIENT_PROPLIST || cmd == CMD_UPDATE_PLAYBACK_STREAM_PROPLIST ||
	    cmd == CMD_UPDATE_RECORD_STREAM_PROPLIST) {
		uint32_t mode = tr_u32(t);
		proplist p = {0};
		tr_props(t, &p);
		if (!t->err)
			pl_update(target, mode, &p);
		pl_free(&p);
	} else {
		const char *k;
		while ((k = tr_str(t)) && !t->err)
			pl_unset(target, k);
	}
	if (t->err) {
		reply_error(c, tag, ERR_PROTOCOL);
		return;
	}
	notify(fac, EV_CHANGE, idx);
	reply_simple(c, tag);
}

static void handle_command(client *c, const uint8_t *data, size_t len)
{
	tsr t;
	tr_init(&t, data, len);
	uint32_t cmd = tr_u32(&t), tag = tr_u32(&t);
	if (t.err) {
		c->dead = true;
		return;
	}
	if (!c->authed && cmd != CMD_AUTH) {
		reply_error(c, tag, ERR_ACCESS);
		return;
	}
	LOG_D("client %u: command %u tag %u", c->index, cmd, tag);
	switch (cmd) {
	case CMD_AUTH: {
		uint32_t v = tr_u32(&t);
		uint32_t n;
		tr_arb(&t, &n);   /* the cookie: not checked (local, same user only) */
		if (t.err) {
			c->dead = true;
			return;
		}
		c->version = MIN(v & 0xffffu, (uint32_t)PROTOCOL_VERSION);
		if (c->version < 8) {
			reply_error(c, tag, ERR_VERSION);
			return;
		}
		c->authed = true;
		tsw r;
		reply_start(&r, tag);
		tw_u32(&r, PROTOCOL_VERSION);   /* no SHM/memfd flags: audio stays inline */
		send_ts(c, &r);
		return;
	}
	case CMD_SET_CLIENT_NAME: {
		tsw r;
		if (c->version >= 13) {
			proplist p = {0};
			tr_props(&t, &p);
			if (!t.err)
				pl_update(&c->props, PROPLIST_REPLACE, &p);
			pl_free(&p);
		} else {
			pl_sets(&c->props, "application.name", tr_str(&t));
		}
		if (t.err) {
			reply_error(c, tag, ERR_PROTOCOL);
			return;
		}
		char pid[16];
		snprintf(pid, sizeof(pid), "%d", (int)c->pid);
		if (c->pid > 0 && !pl_gets(&c->props, "application.process.id"))
			pl_sets(&c->props, "application.process.id", pid);
		reply_start(&r, tag);
		if (c->version >= 13)
			tw_u32(&r, c->index);
		send_ts(c, &r);
		notify(EV_CLIENT, EV_CHANGE, c->index);
		return;
	}
	case CMD_GET_SERVER_INFO:
		cmd_server_info(c, tag);
		return;
	case CMD_GET_SINK_INFO: case CMD_GET_SINK_INFO_LIST:
	case CMD_GET_SOURCE_INFO: case CMD_GET_SOURCE_INFO_LIST:
	case CMD_GET_CLIENT_INFO: case CMD_GET_CLIENT_INFO_LIST:
	case CMD_GET_SINK_INPUT_INFO: case CMD_GET_SINK_INPUT_INFO_LIST:
	case CMD_GET_SOURCE_OUTPUT_INFO: case CMD_GET_SOURCE_OUTPUT_INFO_LIST:
	case CMD_GET_MODULE_INFO: case CMD_GET_MODULE_INFO_LIST:
	case CMD_GET_SAMPLE_INFO: case CMD_GET_SAMPLE_INFO_LIST:
	case CMD_GET_CARD_INFO: case CMD_GET_CARD_INFO_LIST:
		cmd_info(c, cmd, tag, &t);
		return;
	case CMD_LOOKUP_SINK:
	case CMD_LOOKUP_SOURCE: {
		const char *name = tr_str(&t);
		uint32_t idx = INVALID_INDEX;
		if (cmd == CMD_LOOKUP_SINK) {
			sink *s = sink_find(INVALID_INDEX, name);
			idx = s ? s->index : INVALID_INDEX;
		} else {
			source *s = source_find(INVALID_INDEX, name);
			idx = s ? s->index : INVALID_INDEX;
		}
		if (idx == INVALID_INDEX) {
			reply_error(c, tag, ERR_NOENTITY);
			return;
		}
		tsw r;
		reply_start(&r, tag);
		tw_u32(&r, idx);
		send_ts(c, &r);
		return;
	}
	case CMD_SUBSCRIBE:
		c->sub_mask = tr_u32(&t);
		reply_simple(c, tag);
		return;
	case CMD_SET_SINK_VOLUME: case CMD_SET_SOURCE_VOLUME:
	case CMD_SET_SINK_MUTE: case CMD_SET_SOURCE_MUTE:
	case CMD_SET_SINK_INPUT_VOLUME: case CMD_SET_SINK_INPUT_MUTE:
	case CMD_SET_SOURCE_OUTPUT_VOLUME: case CMD_SET_SOURCE_OUTPUT_MUTE:
		cmd_volume(c, cmd, tag, &t);
		return;
	case CMD_SET_DEFAULT_SINK: {
		sink *s = sink_find(INVALID_INDEX, tr_str(&t));
		if (!s) {
			reply_error(c, tag, ERR_NOENTITY);
			return;
		}
		set_default_sink(s, true);
		reply_simple(c, tag);
		return;
	}
	case CMD_SET_DEFAULT_SOURCE: {
		source *s = source_find(INVALID_INDEX, tr_str(&t));
		if (!s) {
			reply_error(c, tag, ERR_NOENTITY);
			return;
		}
		set_default_source(s, true);
		reply_simple(c, tag);
		return;
	}
	case CMD_CREATE_PLAYBACK_STREAM:
		cmd_create_playback(c, tag, &t);
		return;
	case CMD_CREATE_RECORD_STREAM:
		cmd_create_record(c, tag, &t);
		return;
	case CMD_DELETE_PLAYBACK_STREAM: case CMD_DELETE_RECORD_STREAM:
	case CMD_DRAIN_PLAYBACK_STREAM: case CMD_CORK_PLAYBACK_STREAM:
	case CMD_FLUSH_PLAYBACK_STREAM: case CMD_TRIGGER_PLAYBACK_STREAM:
	case CMD_PREBUF_PLAYBACK_STREAM: case CMD_CORK_RECORD_STREAM:
	case CMD_FLUSH_RECORD_STREAM: case CMD_SET_PLAYBACK_STREAM_NAME:
	case CMD_SET_RECORD_STREAM_NAME: case CMD_SET_PLAYBACK_STREAM_BUFFER_ATTR:
	case CMD_SET_RECORD_STREAM_BUFFER_ATTR: case CMD_UPDATE_PLAYBACK_STREAM_SAMPLE_RATE:
	case CMD_UPDATE_RECORD_STREAM_SAMPLE_RATE:
		cmd_stream(c, cmd, tag, &t);
		return;
	case CMD_GET_PLAYBACK_LATENCY:
		cmd_playback_latency(c, tag, &t);
		return;
	case CMD_GET_RECORD_LATENCY:
		cmd_record_latency(c, tag, &t);
		return;
	case CMD_UPDATE_CLIENT_PROPLIST: case CMD_UPDATE_PLAYBACK_STREAM_PROPLIST:
	case CMD_UPDATE_RECORD_STREAM_PROPLIST: case CMD_REMOVE_CLIENT_PROPLIST:
	case CMD_REMOVE_PLAYBACK_STREAM_PROPLIST: case CMD_REMOVE_RECORD_STREAM_PROPLIST:
		cmd_proplist(c, cmd, tag, &t);
		return;
	case CMD_MOVE_SINK_INPUT: {
		uint32_t idx = tr_u32(&t), si = tr_u32(&t);
		const char *sn = tr_str(&t);
		pstream *p = pstream_by_index(idx);
		sink *s = sink_find(si, sn);
		if (!p || !s) {
			reply_error(c, tag, ERR_NOENTITY);
			return;
		}
		pstream_move(p, s);
		p->explicit_sink = s != C.default_sink;
		reply_simple(c, tag);
		return;
	}
	case CMD_MOVE_SOURCE_OUTPUT: {
		uint32_t idx = tr_u32(&t), si = tr_u32(&t);
		const char *sn = tr_str(&t);
		rstream *r = rstream_by_index(idx);
		source *s = source_find(si, sn);
		if (!r || !s) {
			reply_error(c, tag, ERR_NOENTITY);
			return;
		}
		rstream_move(r, s);
		r->explicit_source = s != C.default_source;
		reply_simple(c, tag);
		return;
	}
	case CMD_KILL_CLIENT: {
		client *x = client_by_index(tr_u32(&t));
		if (!x) {
			reply_error(c, tag, ERR_NOENTITY);
			return;
		}
		x->dead = true;
		reply_simple(c, tag);
		return;
	}
	case CMD_KILL_SINK_INPUT: {
		pstream *p = pstream_by_index(tr_u32(&t));
		if (!p) {
			reply_error(c, tag, ERR_NOENTITY);
			return;
		}
		send_pstream_killed(p);
		pstream_free(p);
		reply_simple(c, tag);
		return;
	}
	case CMD_KILL_SOURCE_OUTPUT: {
		rstream *r = rstream_by_index(tr_u32(&t));
		if (!r) {
			reply_error(c, tag, ERR_NOENTITY);
			return;
		}
		send_rstream_killed(r);
		rstream_free(r);
		reply_simple(c, tag);
		return;
	}
	case CMD_SUSPEND_SINK:
	case CMD_SUSPEND_SOURCE:
		/* suspending is automatic when idle */
		reply_simple(c, tag);
		return;
	case CMD_SET_SINK_PORT:
	case CMD_SET_SOURCE_PORT: {
		uint32_t idx = tr_u32(&t);
		const char *name = tr_str(&t), *pn = tr_str(&t);
		port *ports = NULL;
		unsigned n = 0, *active = NULL;
		uint32_t fac = EV_SINK, oi = 0;
		if (cmd == CMD_SET_SINK_PORT) {
			sink *s = sink_find(idx, name);
			if (s) {
				ports = s->ports; n = s->nports; active = &s->active_port; oi = s->index;
			}
		} else {
			source *s = source_find(idx, name);
			if (s) {
				ports = s->ports; n = s->nports; active = &s->active_port;
				fac = EV_SOURCE; oi = s->index;
			}
		}
		for (unsigned i = 0; pn && i < n; i++)
			if (!strcmp(ports[i].name, pn)) {
				/* the codec routes by itself (jack sensing); this is a label */
				*active = i;
				notify(fac, EV_CHANGE, oi);
				reply_simple(c, tag);
				return;
			}
		reply_error(c, tag, ERR_NOENTITY);
		return;
	}
	case CMD_STAT: {
		tsw r;
		reply_start(&r, tag);
		for (int i = 0; i < 5; i++)
			tw_u32(&r, 0);
		send_ts(c, &r);
		return;
	}
	case CMD_EXTENSION:
		reply_error(c, tag, ERR_NOEXTENSION);
		return;
	case CMD_PLAY_SAMPLE:
	case CMD_REMOVE_SAMPLE:
	case CMD_SET_CARD_PROFILE:
	case CMD_UNLOAD_MODULE:
	case CMD_SET_PORT_LATENCY_OFFSET:
		reply_error(c, tag, ERR_NOENTITY);
		return;
	case CMD_EXIT:
		reply_error(c, tag, ERR_ACCESS);
		return;
	case CMD_CREATE_UPLOAD_STREAM:
	case CMD_LOAD_MODULE:
		reply_error(c, tag, ERR_NOTSUPPORTED);
		return;
	default:
		LOG_D("client %u: command %u not implemented", c->index, cmd);
		reply_error(c, tag, ERR_NOTIMPLEMENTED);
	}
}

static void handle_packet(client *c, uint32_t channel, int64_t offset, uint32_t flags,
			  const uint8_t *data, size_t len)
{
	if (channel == CONTROL_CHANNEL) {
		handle_command(c, data, len);
		return;
	}
	if (flags & 0x80000000u) {   /* shared memory: never offered */
		LOG_E("client %u sent shared memory, which wasn't offered", c->index);
		c->dead = true;
		return;
	}
	pstream *s = pstream_by_channel(c, channel);
	if (!s)
		return;   /* a stream deleted a moment ago: drop */
	pstream_write(s, data, len, offset, flags & 0xffu);
}

static void be32s(const uint8_t *p, uint32_t *out, int n)
{
	for (int i = 0; i < n; i++)
		out[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
			 (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
}

static void client_read(client *c)
{
	size_t total = 0;
	while (total < READ_BUDGET) {
		uint8_t *p = bb_reserve(&c->in, 65536);
		ssize_t n = recv(c->fd, p, 65536, MSG_DONTWAIT);
		if (n > 0) {
			bb_commit(&c->in, (size_t)n);
			total += (size_t)n;
			if (n < 65536)
				break;
		} else if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
			break;
		} else {
			c->dead = true;
			break;
		}
	}
	while (!c->dead && c->in.len >= FRAME_HEADER) {
		uint32_t h[5];
		be32s(bb_data(&c->in), h, 5);
		if (h[0] > FRAME_MAX) {
			LOG_E("client %u: packet too large", c->index);
			c->dead = true;
			break;
		}
		if (c->in.len < FRAME_HEADER + h[0])
			break;
		handle_packet(c, h[1], (int64_t)((uint64_t)h[2] << 32 | h[3]), h[4],
			      bb_data(&c->in) + FRAME_HEADER, h[0]);
		bb_consume(&c->in, FRAME_HEADER + h[0]);
	}
}

static void client_free(client *c)
{
	for (pstream *s = C.pstreams, *n; s; s = n) {
		n = s->next;
		if (s->client == c)
			pstream_free(s);
	}
	for (rstream *s = C.rstreams, *n; s; s = n) {
		n = s->next;
		if (s->client == c)
			rstream_free(s);
	}
	client **pp = &C.clients;
	while (*pp && *pp != c)
		pp = &(*pp)->next;
	if (*pp)
		*pp = c->next;
	bool was_authed = c->authed;
	LOG_D("client %u gone", c->index);
	close(c->fd);
	bb_free(&c->in);
	bb_free(&c->out);
	pl_free(&c->props);
	if (was_authed)
		notify(EV_CLIENT, EV_REMOVE, c->index);
	free(c);
}

static void accept_clients(void)
{
	for (;;) {
		int fd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (fd < 0)
			return;
		struct ucred cr = {0};
		socklen_t cl = sizeof(cr);
		if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &cl) == 0 &&
		    cr.uid != getuid() && cr.uid != 0) {
			LOG_E("refusing a client of user %u", (unsigned)cr.uid);
			close(fd);
			continue;
		}
		int sz = 256 * 1024;
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
		client *c = xcalloc(1, sizeof(*c));
		c->index = C.next_client++;
		c->fd = fd;
		c->uid = cr.uid;
		c->pid = cr.pid;
		c->next_channel = 0;
		c->next = C.clients;
		C.clients = c;
		notify(EV_CLIENT, EV_NEW, c->index);
	}
}

/* --------------------------------------------------------------- setup --- */

int server_listen(const char *path)
{
	/* systemd socket activation: our socket is fd 3 */
	const char *lp = getenv("LISTEN_PID"), *lf = getenv("LISTEN_FDS");
	if (lp && lf && (pid_t)atoi(lp) == getpid() && atoi(lf) >= 1) {
		listen_fd = 3;
		fcntl(listen_fd, F_SETFD, FD_CLOEXEC);
		fcntl(listen_fd, F_SETFL, fcntl(listen_fd, F_GETFL) | O_NONBLOCK);
		unsetenv("LISTEN_PID");
		unsetenv("LISTEN_FDS");
		unsetenv("LISTEN_FDNAMES");
		LOG_I("listening on the socket from systemd");
	} else {
		struct sockaddr_un sa = {.sun_family = AF_UNIX};
		if (strlen(path) >= sizeof(sa.sun_path)) {
			LOG_E("socket path too long: %s", path);
			return -1;
		}
		snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
		char dir[sizeof(sa.sun_path)];
		snprintf(dir, sizeof(dir), "%s", path);
		char *slash = strrchr(dir, '/');
		if (slash && slash != dir) {
			*slash = 0;
			mkdir(dir, 0700);
		}
		int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (probe >= 0 && connect(probe, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
			LOG_E("another sound server is already using %s", path);
			close(probe);
			return -1;
		}
		if (probe >= 0)
			close(probe);
		unlink(path);
		listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (listen_fd < 0 || bind(listen_fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
		    listen(listen_fd, 64) < 0) {
			LOG_E("can't listen on %s: %s", path, strerror(errno));
			return -1;
		}
		chmod(path, 0600);
		LOG_I("listening on %s", path);
	}
	server_cookie = (uint32_t)getpid() ^ (uint32_t)now_us();
	return 0;
}

int server_pollfds(struct pollfd *pfd, int max)
{
	int n = 0;
	if (listen_fd >= 0 && n < max)
		pfd[n++] = (struct pollfd){.fd = listen_fd, .events = POLLIN};
	for (client *c = C.clients; c && n < max; c = c->next)
		pfd[n++] = (struct pollfd){.fd = c->fd,
					   .events = (short)(POLLIN | (c->out.len ? POLLOUT : 0))};
	return n;
}

void server_dispatch(struct pollfd *pfd, int n)
{
	int i = 0;
	bool new_clients = false;
	if (listen_fd >= 0 && i < n) {
		new_clients = pfd[i].revents & POLLIN;
		i++;
	}
	/* pfd was built from the client list in order; clients are only added
	 * at the head by accept (done after this loop) */
	for (client *c = C.clients; c && i < n; c = c->next, i++) {
		if (pfd[i].fd != c->fd)
			break;
		if (pfd[i].revents & (POLLIN | POLLHUP | POLLERR))
			client_read(c);
	}
	if (new_clients)
		accept_clients();
}

/* send what's queued, forget disconnected clients */
void server_flush(void)
{
	for (client *c = C.clients, *n; c; c = n) {
		n = c->next;
		client_flush(c);
	}
	for (client *c = C.clients, *n; c; c = n) {
		n = c->next;
		if (c->dead)
			client_free(c);
	}
}

void server_close(const char *path)
{
	while (C.clients)
		client_free(C.clients);
	if (listen_fd >= 0) {
		close(listen_fd);
		if (listen_fd != 3 && path)
			unlink(path);
	}
	listen_fd = -1;
}
