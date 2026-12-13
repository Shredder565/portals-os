/* Device backends (see device.h). */
#include "device.h"
#include "util.h"

#include <alsa/asoundlib.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <unistd.h>

struct alsa_pcm {
	snd_pcm_t *pcm;
};

/* ------------------------------------------------- paced (timer) devices --- */

static void wav_header(device *d)
{
	/* 16-bit PCM: easy to read back with any tool */
	uint32_t data = (uint32_t)MIN(d->wav_bytes, 0xfffffff0u);
	uint8_t h[44] = "RIFF....WAVEfmt ";
	uint32_t v;
#define PUT32(off, x) do { v = (x); memcpy(h + (off), &v, 4); } while (0)
#define PUT16(off, x) do { uint16_t s = (uint16_t)(x); memcpy(h + (off), &s, 2); } while (0)
	PUT32(4, 36 + data);
	PUT32(16, 16);
	PUT16(20, 1);
	PUT16(22, d->channels);
	PUT32(24, d->rate);
	PUT32(28, d->rate * d->channels * 2);
	PUT16(32, d->channels * 2);
	PUT16(34, 16);
	memcpy(h + 36, "data", 4);
	PUT32(40, data);
#undef PUT32
#undef PUT16
	long at = ftell(d->wav);
	fseek(d->wav, 0, SEEK_SET);
	fwrite(h, 1, sizeof(h), d->wav);
	fseek(d->wav, at, SEEK_SET);
	fflush(d->wav);
}

/* a test microphone from a WAV file (16-bit PCM or 32-bit float) */
static int load_wav(device *d, const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return -errno;
	uint8_t hdr[12];
	int ret = -EINVAL;
	unsigned ch = 0, bits = 0, fmt = 0;
	if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4))
		goto out;
	for (;;) {
		uint8_t c[8];
		if (fread(c, 1, 8, f) != 8)
			goto out;
		uint32_t len;
		memcpy(&len, c + 4, 4);
		if (!memcmp(c, "fmt ", 4)) {
			uint8_t fm[16];
			if (len < 16 || fread(fm, 1, 16, f) != 16)
				goto out;
			fmt = fm[0] | fm[1] << 8;
			ch = fm[2] | fm[3] << 8;
			bits = fm[14] | fm[15] << 8;
			fseek(f, (long)len - 16, SEEK_CUR);
		} else if (!memcmp(c, "data", 4)) {
			if (!ch || !((fmt == 1 && bits == 16) || (fmt == 3 && bits == 32)))
				goto out;
			size_t bps = bits / 8, n = len / bps;
			uint8_t *raw = xmalloc(len);
			n = fread(raw, bps, n, f);
			d->src_frames = n / ch;
			d->src = xmalloc(sizeof(float) * d->src_frames * d->channels + 1);
			for (uint64_t i = 0; i < d->src_frames; i++)
				for (unsigned o = 0; o < d->channels; o++) {
					size_t k = i * ch + MIN(o, ch - 1);
					float s;
					if (fmt == 1) {
						int16_t v;
						memcpy(&v, raw + k * 2, 2);
						s = v / 32768.0f;
					} else {
						memcpy(&s, raw + k * 4, 4);
					}
					d->src[i * d->channels + o] = s;
				}
			free(raw);
			ret = d->src_frames ? 0 : -EINVAL;
			goto out;
		} else {
			fseek(f, len + (len & 1), SEEK_CUR);
		}
	}
out:
	fclose(f);
	return ret;
}

static int timer_open(device *d, unsigned rate, unsigned channels, unsigned latency_ms,
		      unsigned periods)
{
	d->rate = rate;
	d->channels = channels;
	d->buffer = rate * latency_ms / 1000;
	d->period = d->buffer / (periods ? periods : 1);
	if (d->kind == DEV_FILE && !d->capture) {
		d->wav = fopen(d->target, "w+b");
		if (!d->wav)
			return -errno;
		d->wav_bytes = 0;
		wav_header(d);
		fseek(d->wav, 44, SEEK_SET);
	} else if (d->kind == DEV_FILE && d->capture) {
		int r = load_wav(d, d->target);
		if (r < 0)
			return r;
		d->src_pos = 0;
	}
	d->timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (d->timerfd < 0)
		return -errno;
	uint64_t ns = (uint64_t)d->period * 1000000000u / rate;
	struct itimerspec its = {
		.it_interval = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)},
		.it_value = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)},
	};
	timerfd_settime(d->timerfd, 0, &its, NULL);
	d->t0_us = now_us();
	d->frames_done = 0;
	return 0;
}

static uint64_t timer_elapsed_frames(device *d)
{
	return (now_us() - d->t0_us) * d->rate / 1000000u;
}

static long timer_avail(device *d)
{
	uint64_t ticks;
	if (read(d->timerfd, &ticks, sizeof(ticks)) < 0 && errno != EAGAIN)
		return -errno;
	uint64_t el = timer_elapsed_frames(d);
	uint64_t due = el + (d->capture ? 0 : d->buffer);
	if (due > d->frames_done + 4 * (uint64_t)d->buffer + d->rate) {
		/* we were stopped for a long time (e.g. suspended): don't catch up */
		d->t0_us = now_us();
		d->frames_done = 0;
		return d->capture ? 0 : (long)d->buffer;
	}
	if (due <= d->frames_done)
		return 0;
	long avail = (long)(due - d->frames_done);
	return avail >= (long)d->period ? avail : 0;
}

/* ----------------------------------------------------------------- ALSA --- */

static int alsa_recover(device *d, int err)
{
	snd_pcm_t *pcm = d->alsa->pcm;
	if (err == -EPIPE) {
		LOG_D("%s: %s", d->target, d->capture ? "overrun" : "underrun");
		err = snd_pcm_prepare(pcm);
		d->started = false;
		d->prefill = !d->capture;
	} else if (err == -ESTRPIPE) {
		LOG_I("%s: resuming after system suspend", d->target);
		err = snd_pcm_resume(pcm);
		if (err == -EAGAIN)
			return 0;     /* try again on the next wakeup */
		if (err < 0)
			err = snd_pcm_prepare(pcm);
		d->started = false;
		d->prefill = !d->capture;
	}
	if (err >= 0 && d->capture && !d->started) {
		err = snd_pcm_start(pcm);
		d->started = err >= 0;
	}
	return err;
}

static int alsa_open(device *d, unsigned rate, unsigned channels, unsigned latency_ms,
		     unsigned periods)
{
	snd_pcm_t *pcm;
	int err = snd_pcm_open(&pcm, d->target,
			       d->capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK,
			       SND_PCM_NONBLOCK);
	if (err < 0)
		return err;
	snd_pcm_hw_params_t *hw;
	snd_pcm_hw_params_alloca(&hw);
	unsigned r = rate, ch = channels;
	snd_pcm_uframes_t period, buffer;
	if ((err = snd_pcm_hw_params_any(pcm, hw)) < 0 ||
	    (err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_FLOAT_LE)) < 0 ||
	    (err = snd_pcm_hw_params_set_channels_near(pcm, hw, &ch)) < 0)
		goto fail;
	/* our resampler is better than plug's linear one: use a native rate */
	snd_pcm_hw_params_set_rate_resample(pcm, hw, 0);
	if ((err = snd_pcm_hw_params_set_rate_near(pcm, hw, &r, NULL)) < 0)
		goto fail;
	period = (snd_pcm_uframes_t)r * latency_ms / 1000 / (periods ? periods : 1);
	if ((err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL)) < 0)
		goto fail;
	buffer = period * (periods ? periods : 1);
	if ((err = snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer)) < 0 ||
	    (err = snd_pcm_hw_params(pcm, hw)) < 0)
		goto fail;
	snd_pcm_hw_params_get_period_size(hw, &period, NULL);
	snd_pcm_hw_params_get_buffer_size(hw, &buffer);

	snd_pcm_sw_params_t *sw;
	snd_pcm_sw_params_alloca(&sw);
	snd_pcm_sw_params_current(pcm, sw);
	snd_pcm_sw_params_set_avail_min(pcm, sw, period);
	snd_pcm_sw_params_set_start_threshold(pcm, sw, d->capture ? 1 : buffer);
	if ((err = snd_pcm_sw_params(pcm, sw)) < 0)
		goto fail;
	if ((err = snd_pcm_prepare(pcm)) < 0)
		goto fail;
	d->alsa = xcalloc(1, sizeof(*d->alsa));
	d->alsa->pcm = pcm;
	d->rate = r;
	d->channels = ch;
	d->period = (unsigned)period;
	d->buffer = (unsigned)buffer;
	d->started = false;
	if (d->capture) {
		if ((err = snd_pcm_start(pcm)) < 0) {
			free(d->alsa);
			d->alsa = NULL;
			goto fail;
		}
		d->started = true;
	}
	return 0;
fail:
	snd_pcm_close(pcm);
	return err;
}

/* -------------------------------------------------------------- generic --- */

int dev_open(device *d, unsigned rate, unsigned channels, unsigned latency_ms, unsigned periods)
{
	if (d->open)
		return 0;
	d->timerfd = -1;
	int err = d->kind == DEV_ALSA ? alsa_open(d, rate, channels, latency_ms, periods)
				      : timer_open(d, rate, channels, latency_ms, periods);
	if (err < 0) {
		dev_close(d);
		return err;
	}
	d->open = true;
	d->prefill = !d->capture;
	LOG_I("opened %s %s: %u Hz, %u ch, period %u, buffer %u frames (%.1f ms)",
	      d->capture ? "input" : "output", d->target ? d->target : "null", d->rate,
	      d->channels, d->period, d->buffer, d->buffer * 1000.0 / d->rate);
	return 0;
}

void dev_close(device *d)
{
	if (d->alsa) {
		snd_pcm_drop(d->alsa->pcm);
		snd_pcm_close(d->alsa->pcm);
		free(d->alsa);
		d->alsa = NULL;
	}
	if (d->timerfd >= 0)
		close(d->timerfd);
	d->timerfd = -1;
	if (d->wav) {
		wav_header(d);
		fclose(d->wav);
		d->wav = NULL;
	}
	free(d->src);
	d->src = NULL;
	if (d->open)
		LOG_I("closed %s %s", d->capture ? "input" : "output", d->target ? d->target : "null");
	d->open = false;
}

int dev_pollfds(device *d, struct pollfd *pfd, int max)
{
	if (!d->open)
		return 0;
	if (d->alsa) {
		int n = snd_pcm_poll_descriptors_count(d->alsa->pcm);
		if (n > max)
			n = max;
		return snd_pcm_poll_descriptors(d->alsa->pcm, pfd, (unsigned)n);
	}
	if (max < 1)
		return 0;
	pfd[0] = (struct pollfd){.fd = d->timerfd, .events = POLLIN};
	return 1;
}

long dev_avail(device *d, struct pollfd *pfd, int n)
{
	if (!d->open)
		return -ENODEV;
	if (!d->alsa)
		return timer_avail(d);
	snd_pcm_t *pcm = d->alsa->pcm;
	unsigned short rev = 0;
	if (n > 0) {
		int err = snd_pcm_poll_descriptors_revents(pcm, pfd, (unsigned)n, &rev);
		if (err < 0)
			return err;
		if (rev & (POLLERR | POLLNVAL)) {
			snd_pcm_state_t st = snd_pcm_state(pcm);
			if (st == SND_PCM_STATE_DISCONNECTED)
				return -ENODEV;
			if (st == SND_PCM_STATE_XRUN || st == SND_PCM_STATE_SUSPENDED) {
				int e = alsa_recover(d, st == SND_PCM_STATE_XRUN ? -EPIPE : -ESTRPIPE);
				if (e < 0)
					return e;
			}
		}
	}
	snd_pcm_sframes_t a = snd_pcm_avail_update(pcm);
	if (a < 0) {
		int e = alsa_recover(d, (int)a);
		if (e < 0)
			return e;
		a = snd_pcm_avail_update(pcm);
		if (a < 0)
			return 0;
	}
	return a >= (snd_pcm_sframes_t)d->period ? (long)a : 0;
}

int dev_write(device *d, const float *buf, unsigned frames)
{
	if (!d->alsa) {
		if (d->wav) {
			int16_t tmp[4096];
			size_t n = (size_t)frames * d->channels;
			for (size_t i = 0; i < n;) {
				size_t k = MIN(n - i, ARRAY_LEN(tmp));
				for (size_t j = 0; j < k; j++) {
					float v = buf[i + j];
					v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
					long s = lrintf(v * 32767.0f);
					tmp[j] = (int16_t)s;
				}
				fwrite(tmp, 2, k, d->wav);
				i += k;
			}
			d->wav_bytes += n * 2;
			if (d->wav_bytes - d->wav_header_at >= (uint64_t)d->rate * d->channels * 2) {
				wav_header(d);   /* keep the file readable while running */
				d->wav_header_at = d->wav_bytes;
			}
		}
		d->frames_done += frames;
		return (int)frames;
	}
	unsigned done = 0;
	while (done < frames) {
		snd_pcm_sframes_t w = snd_pcm_writei(d->alsa->pcm, buf + (size_t)done * d->channels,
						     frames - done);
		if (w == -EAGAIN)
			break;
		if (w < 0) {
			int e = alsa_recover(d, (int)w);
			if (e < 0)
				return e;
			continue;
		}
		done += (unsigned)w;
	}
	return (int)done;
}

int dev_read(device *d, float *buf, unsigned frames)
{
	if (!d->alsa) {
		unsigned ch = d->channels;
		for (unsigned f = 0; f < frames; f++) {
			float s = 0;
			if (d->kind == DEV_SINE) {
				double hz = d->target ? atof(d->target) : 440.0;
				s = 0.5f * (float)sin(d->phase);
				d->phase += 2 * M_PI * hz / d->rate;
				if (d->phase > 2 * M_PI)
					d->phase -= 2 * M_PI;
			}
			for (unsigned c = 0; c < ch; c++) {
				if (d->kind == DEV_FILE && d->src)
					s = d->src[d->src_pos * ch + c];
				buf[f * ch + c] = s;
			}
			if (d->kind == DEV_FILE && d->src && ++d->src_pos >= d->src_frames)
				d->src_pos = 0;
		}
		d->frames_done += frames;
		return (int)frames;
	}
	unsigned done = 0;
	while (done < frames) {
		snd_pcm_sframes_t r = snd_pcm_readi(d->alsa->pcm, buf + (size_t)done * d->channels,
						    frames - done);
		if (r == -EAGAIN)
			break;
		if (r < 0) {
			int e = alsa_recover(d, (int)r);
			if (e < 0)
				return e;
			continue;
		}
		done += (unsigned)r;
	}
	return (int)done;
}

uint64_t dev_delay(device *d)
{
	if (!d->open)
		return 0;
	if (d->alsa) {
		snd_pcm_sframes_t del = 0;
		if (snd_pcm_delay(d->alsa->pcm, &del) < 0 || del < 0)
			return 0;
		return (uint64_t)del;
	}
	uint64_t el = timer_elapsed_frames(d);
	if (d->capture)
		return el > d->frames_done ? el - d->frames_done : 0;
	return d->frames_done > el ? d->frames_done - el : 0;
}

int dev_timeout(device *d)
{
	(void)d;
	return -1;   /* every device has a pollable fd */
}
