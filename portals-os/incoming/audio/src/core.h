/* The sound server's objects: outputs (sinks), inputs (sources), the
 * streams of applications (sink inputs = playback, source outputs =
 * record) and the clients that own them. One thread does everything: the
 * poll loop in main.c wakes up for device periods and client sockets. */
#ifndef PA_CORE_H
#define PA_CORE_H

#include "device.h"
#include "dsp.h"
#include "pulse.h"
#include "util.h"

#include <sys/types.h>

struct client;

typedef struct port {
	char *name, *desc;
	uint32_t priority, available;   /* AVAIL_* */
} port;

typedef struct sink {
	struct sink *next;
	uint32_t index;
	char *name, *desc;
	device dev, null_dev;       /* null_dev paces streams while dev can't open */
	device *active;             /* &dev, &null_dev or NULL (suspended) */
	proplist props;
	sample_spec ss;             /* always float32le, at the device rate */
	channel_map map;
	cvolume vol;
	bool mute;
	float gain[CHANNELS_MAX];
	struct source *monitor;
	int priority;
	int card;                   /* ALSA card number, -1 if none */
	port ports[2];
	unsigned nports, active_port;
	bool present;               /* seen by the last device scan */
	uint64_t idle_since, retry_at;
} sink;

typedef struct source {
	struct source *next;
	uint32_t index;
	char *name, *desc;
	device dev;
	bool opened;
	proplist props;
	sample_spec ss;
	channel_map map;
	cvolume vol;
	bool mute;
	float gain[CHANNELS_MAX];
	sink *monitor_of;
	int priority;
	int card;
	port ports[2];
	unsigned nports, active_port;
	bool present;
	uint64_t idle_since, retry_at;
} source;

typedef struct pstream {        /* playback: a "sink input" */
	struct pstream *next;
	uint32_t index, channel;
	struct client *client;
	sink *sink;
	bool explicit_sink;         /* asked for this sink: don't follow the default */
	sample_spec ss;
	channel_map map;
	cvolume vol;
	bool mute;
	float gain[CHANNELS_MAX];
	proplist props;
	bytebuf q;                  /* audio waiting to be played, client format */
	uint32_t maxlength, tlength, prebuf, minreq;
	uint64_t requested;         /* asked for, not yet arrived */
	int64_t write_index, read_index;
	uint64_t playing_for, underrun_for;
	bool corked, playing, underrun_sent, draining, adjust_latency, early_requests;
	bool variable_rate;
	uint32_t drain_tag;
	remix rmx;
	resampler rs;
} pstream;

typedef struct rstream {        /* record: a "source output" */
	struct rstream *next;
	uint32_t index, channel;
	struct client *client;
	source *source;
	bool explicit_source, peak_detect;
	sample_spec ss;
	channel_map map;
	cvolume vol;
	bool mute;
	float gain[CHANNELS_MAX];
	proplist props;
	bytebuf out;                /* converted audio not sent yet */
	uint32_t maxlength, fragsize;
	int64_t write_index, read_index;
	bool corked;
	remix rmx;
	resampler rs;
	double peak_acc;            /* peak detection */
	float peak;
	uint32_t peak_n;
} rstream;

typedef struct client {
	struct client *next;
	uint32_t index;
	int fd;
	uint32_t version;
	bool authed, dead;
	proplist props;
	uint32_t sub_mask;
	uint32_t next_channel;
	bytebuf in, out;
	uid_t uid;
	pid_t pid;
} client;

typedef struct config {
	unsigned rate, channels, latency_ms, periods, idle_suspend_ms;
	const char *backend;        /* alsa | file | null */
	const char *sink_file;      /* backend=file: WAV written here */
	const char *source_spec;    /* backend=file: sine:HZ or a WAV path */
	const char *alsa_device;    /* only this ALSA PCM (no scanning) */
	char *state_path;
	char *socket_path;
} config;

typedef struct core {
	config cfg;
	sink *sinks;
	source *sources;
	pstream *pstreams;
	rstream *rstreams;
	client *clients;
	sink *default_sink;
	source *default_source;
	char *saved_default_sink, *saved_default_source;
	uint32_t next_sink, next_source, next_pstream, next_rstream, next_client;
	uint64_t save_at;           /* write the state file at this time (0 = clean) */
	uint64_t rescan_at;         /* look at the ALSA devices again */
	bool started;               /* initial scan done (later devices are "hotplugged") */
	char *user, *host;
} core;

extern core C;

/* objects */
sink *sink_new(const char *name, const char *desc, enum dev_kind kind, const char *target, int priority);
void sink_remove(sink *s);
source *source_new(const char *name, const char *desc, enum dev_kind kind, const char *target, int priority);
void source_remove(source *s);
sink *sink_find(uint32_t index, const char *name);     /* name may be @DEFAULT_SINK@ */
source *source_find(uint32_t index, const char *name);
void set_default_sink(sink *s, bool by_user);
void set_default_source(source *s, bool by_user);
void pick_defaults(void);
void sink_set_volume(sink *s, const cvolume *v, bool mute, bool set_mute);
void source_set_volume(source *s, const cvolume *v, bool mute, bool set_mute);
uint32_t sink_state(const sink *s);
uint32_t source_state(const source *s);
uint64_t sink_latency_us(const sink *s);
uint64_t source_latency_us(const source *s);

pstream *pstream_new(client *c, sink *sk, const sample_spec *ss, const channel_map *map);
void pstream_free(pstream *s);
void pstream_move(pstream *s, sink *to);
void pstream_set_attr(pstream *s, uint32_t maxlength, uint32_t tlength, uint32_t prebuf, uint32_t minreq);
void pstream_write(pstream *s, const uint8_t *data, size_t len, int64_t offset, unsigned seek);
void pstream_flush(pstream *s);
void pstream_request(pstream *s);       /* send REQUEST if the client should write */
uint64_t pstream_latency_us(const pstream *s);
void pstream_set_rate(pstream *s, uint32_t rate);
void pstream_snap_volume(pstream *s);

rstream *rstream_new(client *c, source *src, const sample_spec *ss, const channel_map *map);
void rstream_free(rstream *s);
void rstream_move(rstream *s, source *to);
void rstream_set_attr(rstream *s, uint32_t maxlength, uint32_t fragsize);
void rstream_set_rate(rstream *s, uint32_t rate);

/* the loop */
int core_pollfds(struct pollfd *pfd, int max);
void core_dispatch(struct pollfd *pfd);
int core_timeout(void);
void core_tick(void);          /* timers: idle suspend, retries, rescans, saving */
void core_init(void);
void core_shutdown(void);

/* state file */
void state_load(void);
void state_save(void);
void state_dirty(void);

/* device discovery (alsa_cards.c) */
void cards_scan(void);
int cards_pollfds(struct pollfd *pfd, int max);
void cards_dispatch(struct pollfd *pfd, int n);
void cards_prepare_mixer(int card, bool capture);
void cards_close(void);

/* server.c: protocol side */
void notify(uint32_t facility, uint32_t type, uint32_t index);
void send_started(pstream *s);
void send_underflow(pstream *s);
void send_request(pstream *s, uint32_t bytes);
void send_drain_ack(pstream *s, uint32_t tag);
void send_record_data(rstream *s, const uint8_t *data, size_t len);
void send_overflow(rstream *s);
void send_pstream_moved(pstream *s);
void send_rstream_moved(rstream *s);
void send_pstream_killed(pstream *s);
void send_rstream_killed(rstream *s);
void send_suspended(void *stream, bool record, bool suspended);

#endif
