/* The PulseAudio native protocol, as libpulse (protocol version 35) speaks
 * it: numbers, the basic value types and the "tagstruct" encoding.
 *
 * Values are written as a one-byte tag followed by big-endian data:
 *   't' string\0   'N' null string   'L' u32   'B' u8   'R' u64   'r' s64
 *   '1'/'0' bool   'a' sample spec (u8 format, u8 channels, u32 rate)
 *   'm' channel map (u8 n, n x u8)    'v' cvolume (u8 n, n x u32)
 *   'V' volume u32   'U' usec u64     'T' timeval (u32 sec, u32 usec)
 *   'x' arbitrary (u32 len, bytes)    'P' proplist (key 't', len 'L',
 *   value 'x' ... terminated by 'N')  'f' format info ('B' encoding, 'P')
 * A packet is a 20-byte header (u32 length, channel, offset hi, offset lo,
 * flags) and a payload: a tagstruct for commands (channel 0xffffffff) or
 * raw audio for a stream channel. */
#ifndef PA_PULSE_H
#define PA_PULSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PROTOCOL_VERSION 35
#define INVALID_INDEX 0xffffffffu
#define CHANNELS_MAX 32
#define VOLUME_NORM 0x10000u
#define VOLUME_MUTED 0u
#define VOLUME_MAX (UINT32_MAX / 2)
#define FRAME_HEADER 20
#define FRAME_MAX (16u * 1024 * 1024)
#define CONTROL_CHANNEL 0xffffffffu

enum {
	CMD_ERROR = 0, CMD_TIMEOUT, CMD_REPLY,
	CMD_CREATE_PLAYBACK_STREAM, CMD_DELETE_PLAYBACK_STREAM,
	CMD_CREATE_RECORD_STREAM, CMD_DELETE_RECORD_STREAM,
	CMD_EXIT, CMD_AUTH, CMD_SET_CLIENT_NAME, CMD_LOOKUP_SINK, CMD_LOOKUP_SOURCE,
	CMD_DRAIN_PLAYBACK_STREAM, CMD_STAT, CMD_GET_PLAYBACK_LATENCY,
	CMD_CREATE_UPLOAD_STREAM, CMD_DELETE_UPLOAD_STREAM, CMD_FINISH_UPLOAD_STREAM,
	CMD_PLAY_SAMPLE, CMD_REMOVE_SAMPLE,
	CMD_GET_SERVER_INFO = 20, CMD_GET_SINK_INFO, CMD_GET_SINK_INFO_LIST,
	CMD_GET_SOURCE_INFO, CMD_GET_SOURCE_INFO_LIST, CMD_GET_MODULE_INFO,
	CMD_GET_MODULE_INFO_LIST, CMD_GET_CLIENT_INFO, CMD_GET_CLIENT_INFO_LIST,
	CMD_GET_SINK_INPUT_INFO, CMD_GET_SINK_INPUT_INFO_LIST,
	CMD_GET_SOURCE_OUTPUT_INFO, CMD_GET_SOURCE_OUTPUT_INFO_LIST,
	CMD_GET_SAMPLE_INFO, CMD_GET_SAMPLE_INFO_LIST, CMD_SUBSCRIBE,
	CMD_SET_SINK_VOLUME = 36, CMD_SET_SINK_INPUT_VOLUME, CMD_SET_SOURCE_VOLUME,
	CMD_SET_SINK_MUTE, CMD_SET_SOURCE_MUTE,
	CMD_CORK_PLAYBACK_STREAM = 41, CMD_FLUSH_PLAYBACK_STREAM, CMD_TRIGGER_PLAYBACK_STREAM,
	CMD_SET_DEFAULT_SINK = 44, CMD_SET_DEFAULT_SOURCE,
	CMD_SET_PLAYBACK_STREAM_NAME, CMD_SET_RECORD_STREAM_NAME,
	CMD_KILL_CLIENT = 48, CMD_KILL_SINK_INPUT, CMD_KILL_SOURCE_OUTPUT,
	CMD_LOAD_MODULE = 51, CMD_UNLOAD_MODULE,
	CMD_ADD_AUTOLOAD_OBSOLETE, CMD_REMOVE_AUTOLOAD_OBSOLETE,
	CMD_GET_AUTOLOAD_INFO_OBSOLETE, CMD_GET_AUTOLOAD_INFO_LIST_OBSOLETE,
	CMD_GET_RECORD_LATENCY = 57, CMD_CORK_RECORD_STREAM, CMD_FLUSH_RECORD_STREAM,
	CMD_PREBUF_PLAYBACK_STREAM = 60,
	CMD_REQUEST = 61, CMD_OVERFLOW, CMD_UNDERFLOW,
	CMD_PLAYBACK_STREAM_KILLED, CMD_RECORD_STREAM_KILLED, CMD_SUBSCRIBE_EVENT,
	CMD_MOVE_SINK_INPUT = 67, CMD_MOVE_SOURCE_OUTPUT, CMD_SET_SINK_INPUT_MUTE,
	CMD_SUSPEND_SINK, CMD_SUSPEND_SOURCE,
	CMD_SET_PLAYBACK_STREAM_BUFFER_ATTR = 72, CMD_SET_RECORD_STREAM_BUFFER_ATTR,
	CMD_UPDATE_PLAYBACK_STREAM_SAMPLE_RATE, CMD_UPDATE_RECORD_STREAM_SAMPLE_RATE,
	CMD_PLAYBACK_STREAM_SUSPENDED = 76, CMD_RECORD_STREAM_SUSPENDED,
	CMD_PLAYBACK_STREAM_MOVED, CMD_RECORD_STREAM_MOVED,
	CMD_UPDATE_RECORD_STREAM_PROPLIST = 80, CMD_UPDATE_PLAYBACK_STREAM_PROPLIST,
	CMD_UPDATE_CLIENT_PROPLIST, CMD_REMOVE_RECORD_STREAM_PROPLIST,
	CMD_REMOVE_PLAYBACK_STREAM_PROPLIST, CMD_REMOVE_CLIENT_PROPLIST,
	CMD_STARTED = 86, CMD_EXTENSION, CMD_GET_CARD_INFO, CMD_GET_CARD_INFO_LIST,
	CMD_SET_CARD_PROFILE, CMD_CLIENT_EVENT, CMD_PLAYBACK_STREAM_EVENT,
	CMD_RECORD_STREAM_EVENT, CMD_PLAYBACK_BUFFER_ATTR_CHANGED,
	CMD_RECORD_BUFFER_ATTR_CHANGED, CMD_SET_SINK_PORT, CMD_SET_SOURCE_PORT,
	CMD_SET_SOURCE_OUTPUT_VOLUME = 98, CMD_SET_SOURCE_OUTPUT_MUTE,
	CMD_SET_PORT_LATENCY_OFFSET = 100, CMD_ENABLE_SRBCHANNEL, CMD_DISABLE_SRBCHANNEL,
	CMD_REGISTER_MEMFD_SHMID, CMD_SEND_OBJECT_MESSAGE,
	CMD_MAX
};

enum {
	ERR_OK = 0, ERR_ACCESS, ERR_COMMAND, ERR_INVALID, ERR_EXIST, ERR_NOENTITY,
	ERR_CONNECTIONREFUSED, ERR_PROTOCOL, ERR_TIMEOUT, ERR_AUTHKEY, ERR_INTERNAL,
	ERR_CONNECTIONTERMINATED, ERR_KILLED, ERR_INVALIDSERVER, ERR_MODINITFAILED,
	ERR_BADSTATE, ERR_NODATA, ERR_VERSION, ERR_TOOLARGE, ERR_NOTSUPPORTED,
	ERR_UNKNOWN, ERR_NOEXTENSION, ERR_OBSOLETE, ERR_NOTIMPLEMENTED
};

enum { /* sample formats */
	FMT_U8 = 0, FMT_ALAW, FMT_ULAW, FMT_S16LE, FMT_S16BE, FMT_FLOAT32LE, FMT_FLOAT32BE,
	FMT_S32LE, FMT_S32BE, FMT_S24LE, FMT_S24BE, FMT_S24_32LE, FMT_S24_32BE, FMT_MAX
};

enum { /* channel positions (a subset is named) */
	POS_MONO = 0, POS_FL, POS_FR, POS_FC, POS_RC, POS_RL, POS_RR, POS_LFE,
	POS_FLC, POS_FRC, POS_SL, POS_SR, POS_AUX0, POS_TC = 44, POS_TFL, POS_TFR, POS_TFC,
	POS_TRL, POS_TRR, POS_TRC, POS_MAX
};

enum { /* subscription facilities and event types */
	EV_SINK = 0, EV_SOURCE, EV_SINK_INPUT, EV_SOURCE_OUTPUT, EV_MODULE, EV_CLIENT,
	EV_SAMPLE_CACHE, EV_SERVER, EV_CARD = 9,
	EV_NEW = 0x00, EV_CHANGE = 0x10, EV_REMOVE = 0x20
};

enum { /* sink/source flags */
	DEV_HW_VOLUME_CTRL = 0x1, DEV_LATENCY = 0x2, DEV_HARDWARE = 0x4,
	DEV_NETWORK = 0x8, DEV_HW_MUTE_CTRL = 0x10, DEV_DECIBEL_VOLUME = 0x20,
	DEV_FLAT_VOLUME = 0x40, DEV_DYNAMIC_LATENCY = 0x80
};
enum { STATE_RUNNING = 0, STATE_IDLE = 1, STATE_SUSPENDED = 2 };
enum { SEEK_RELATIVE = 0, SEEK_ABSOLUTE, SEEK_RELATIVE_ON_READ, SEEK_RELATIVE_END };
enum { AVAIL_UNKNOWN = 0, AVAIL_NO = 1, AVAIL_YES = 2 };
enum { PROPLIST_SET = 0, PROPLIST_MERGE, PROPLIST_REPLACE };
enum { ENCODING_ANY = 0, ENCODING_PCM = 1 };

typedef struct { uint8_t format, channels; uint32_t rate; } sample_spec;
typedef struct { uint8_t channels; uint8_t pos[CHANNELS_MAX]; } channel_map;
typedef struct { uint8_t channels; uint32_t values[CHANNELS_MAX]; } cvolume;

typedef struct {
	char *key;
	uint8_t *value;   /* strings include their trailing \0 */
	uint32_t len;
} prop;
typedef struct { prop *items; unsigned n; } proplist;

/* proplist */
void pl_set(proplist *p, const char *key, const void *value, uint32_t len);
void pl_sets(proplist *p, const char *key, const char *value);
const char *pl_gets(const proplist *p, const char *key); /* NULL unless a string */
void pl_unset(proplist *p, const char *key);
void pl_update(proplist *p, unsigned mode, const proplist *other);
void pl_copy(proplist *dst, const proplist *src);
void pl_free(proplist *p);

/* tagstruct writer */
typedef struct { uint8_t *data; size_t len, cap; } tsw;
void tw_init(tsw *t);
void tw_free(tsw *t);
void tw_u8(tsw *t, uint8_t v);
void tw_u32(tsw *t, uint32_t v);
void tw_u64(tsw *t, uint64_t v);
void tw_s64(tsw *t, int64_t v);
void tw_bool(tsw *t, bool v);
void tw_str(tsw *t, const char *s);       /* NULL -> 'N' */
void tw_usec(tsw *t, uint64_t v);
void tw_tv(tsw *t, uint64_t usec_since_epoch);
void tw_vol(tsw *t, uint32_t v);
void tw_ss(tsw *t, const sample_spec *ss);
void tw_map(tsw *t, const channel_map *m);
void tw_cvol(tsw *t, const cvolume *v);
void tw_arb(tsw *t, const void *data, uint32_t len);
void tw_props(tsw *t, const proplist *p);
void tw_format(tsw *t, uint8_t encoding, const proplist *p);
/* a command header: command + tag */
void tw_cmd(tsw *t, uint32_t cmd, uint32_t tag);

/* tagstruct reader; any mismatch sets err and later reads return zeros */
typedef struct { const uint8_t *d; size_t len, pos; bool err; } tsr;
void tr_init(tsr *t, const void *data, size_t len);
uint8_t tr_u8(tsr *t);
uint32_t tr_u32(tsr *t);
uint64_t tr_u64(tsr *t);
int64_t tr_s64(tsr *t);
bool tr_bool(tsr *t);
const char *tr_str(tsr *t);              /* NULL for 'N'; points into the packet */
uint64_t tr_usec(tsr *t);
uint64_t tr_tv(tsr *t);
uint32_t tr_vol(tsr *t);
void tr_ss(tsr *t, sample_spec *ss);
void tr_map(tsr *t, channel_map *m);
void tr_cvol(tsr *t, cvolume *v);
const uint8_t *tr_arb(tsr *t, uint32_t *len);
void tr_props(tsr *t, proplist *p);     /* appends into p */
void tr_format(tsr *t, uint8_t *encoding, proplist *p);
static inline bool tr_eof(const tsr *t) { return t->pos >= t->len; }

/* packet header */
void frame_header(uint8_t out[FRAME_HEADER], uint32_t len, uint32_t channel,
		  int64_t offset, uint32_t flags);

#endif
