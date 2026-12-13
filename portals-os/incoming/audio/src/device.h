/* Audio devices: ALSA hardware, a WAV file (for tests), a sine generator
 * (a test microphone) and "null" (a paced, silent device). All of them are
 * opened in float32 at a chosen rate and channel count and are driven from
 * the main poll loop. */
#ifndef PA_DEVICE_H
#define PA_DEVICE_H

#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum dev_kind { DEV_NULL, DEV_ALSA, DEV_FILE, DEV_SINE };

struct alsa_pcm;

typedef struct device {
	enum dev_kind kind;
	bool capture;
	char *target;          /* ALSA device string / file path / sine frequency */
	/* while open */
	bool open;
	unsigned rate, channels;
	unsigned period, buffer;   /* frames */
	struct alsa_pcm *alsa;
	int timerfd;
	uint64_t t0_us, frames_done;
	FILE *wav;
	uint64_t wav_bytes, wav_header_at;
	float *src;            /* file source: whole file, interleaved */
	uint64_t src_frames, src_pos;
	double phase;
	bool started;
	bool prefill;          /* playback: just (re)started, fill with silence first */
} device;

/* open in float at `rate` (the device may choose another: read dev->rate) */
int dev_open(device *d, unsigned rate, unsigned channels, unsigned latency_ms, unsigned periods);
void dev_close(device *d);
int dev_pollfds(device *d, struct pollfd *pfd, int max);
/* frames that can be written/read now; <0: the device is gone or broken */
long dev_avail(device *d, struct pollfd *pfd, int n);
int dev_write(device *d, const float *buf, unsigned frames);
int dev_read(device *d, float *buf, unsigned frames);
/* frames queued in the device, not heard yet (or captured, not read yet) */
uint64_t dev_delay(device *d);
/* the poll timeout this device needs (ms), -1 = none */
int dev_timeout(device *d);

#endif
