/*
 * audio.h - sound in Portals Core (milestone 1): the internal interface
 * between the sound card drivers (hda.c), the kernel mixer (mixer.c), the
 * sample code (dsp.c), the HD Audio codec logic (hda_codec.c) and the
 * Win32 kernel half (core/win32/winmm/kernel/wave_sys.c).
 *
 *   program --waveOut/PlaySound--> winmm.dll (user mode, core/win32/winmm/user)
 *     --system calls 0x1C00..--> wave_sys.c --audio_stream_*--> mixer.c
 *     --mixes every stream (int32 accumulate, clip) at the device rate-->
 *     the device's DMA ring buffer (hda.c: BDL, IOC interrupts) --> codec.
 *
 * dsp.c and hda_codec.c use nothing of the kernel: tests/audio builds them
 * on the host with -DAUDIO_HOST (unit tests of the mixer maths, the
 * resampler and the codec widget-graph parser).
 */
#ifndef PORTALS_AUDIO_H
#define PORTALS_AUDIO_H

#ifdef AUDIO_HOST
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#define fmt_snprintf snprintf
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
#else
#include "../../src/kapi.h"
#endif

/* ---- sample formats and maths (dsp.c) ---------------------------------- */
typedef struct audio_fmt {
    u32 rate;                       /* frames per second */
    u16 channels;                   /* 1..8 (only the first two are used) */
    u16 bits;                       /* 8 (unsigned), 16, 24, 32 (signed) or 32 float */
    u16 is_float;                   /* 1: 32-bit IEEE float */
    u16 block;                      /* bytes per frame */
} audio_fmt_t;
int  dsp_fmt_ok(const audio_fmt_t *f);              /* 1 if the mixer can play it */

/* Samples inside the mixer: stereo int32 frames in 16-bit range. */
int  dsp_decode(const audio_fmt_t *f, const u8 *src, int frames, s32 *out);
int  dsp_encode(const audio_fmt_t *f, const s32 *in, int frames, u8 *dst);

/* Linear-interpolating resampler with a 32.32 fixed-point phase. */
typedef struct dsp_rs {
    u64 step;                       /* in_rate / out_rate, 32.32 */
    u64 frac;                       /* position between prev and cur, 32.32 (>= 1.0: need input) */
    s32 prev[2], cur[2];
} dsp_rs_t;
void dsp_rs_init(dsp_rs_t *r, u32 in_rate, u32 out_rate);
int  dsp_rs_need(const dsp_rs_t *r, int out_n);     /* input frames needed for out_n outputs */
/* Makes up to out_n output frames from in[0..in_n); *used = input frames
 * taken. Returns the output frames made (fewer only if input ran out). */
int  dsp_rs_run(dsp_rs_t *r, const s32 *in, int in_n, int *used, s32 *out, int out_n);

/* acc[i] += in[i] * gain / 65536 for n stereo frames (gain 65536 = unity). */
void dsp_mix(s32 *acc, const s32 *in, int n, u32 gain_l, u32 gain_r);
/* int32 accumulator -> int16 with clipping; returns the number of clipped samples. */
int  dsp_clip16(const s32 *acc, s16 *out, int n_frames);
/* Volume 0..0xFFFF (Windows style) -> gain 0..65536. */
static inline u32 dsp_gain(u32 vol) { return vol >= 0xFFFF ? 65536u : vol; }
/* sin(2*pi*phase/2^32) * 32767, accurate to about 1e-5 (no libm). */
s32  dsp_sin(u32 phase);

/* ---- HD Audio codec (hda_codec.c) --------------------------------------- */
#define HDA_MAX_NID   128
#define HDA_MAX_CONN  32
#define HDA_MAX_PATH  8
#define HDA_MAX_OUT   8
#define HDA_MAX_IN    4
/* widget types (audio widget capabilities bits 23:20) */
#define HDA_W_DAC     0
#define HDA_W_ADC     1
#define HDA_W_MIXER   2
#define HDA_W_SELECT  3
#define HDA_W_PIN     4
#define HDA_W_POWER   5
#define HDA_W_KNOB    6
#define HDA_W_BEEP    7
#define HDA_W_VENDOR  15
/* default device (configuration default bits 23:20) */
#define HDA_DEV_LINEOUT 0
#define HDA_DEV_SPEAKER 1
#define HDA_DEV_HP      2
#define HDA_DEV_CD      3
#define HDA_DEV_SPDIF   4
#define HDA_DEV_DIGOUT  5
#define HDA_DEV_LINEIN  8
#define HDA_DEV_AUX     9
#define HDA_DEV_MIC     10

typedef struct hda_widget {
    u8  present, type;
    u32 caps;                       /* audio widget capabilities (parameter 0x09) */
    u32 pincaps, config;            /* pins: parameter 0x0C, configuration default */
    u32 inamp, outamp;              /* amplifier capabilities (the AFG's unless overridden) */
    u32 pcm, formats;               /* converters: parameters 0x0A, 0x0B */
    u8  nconn, conn[HDA_MAX_CONN];  /* connection list (ranges expanded) */
    u8  sel;                        /* connection selected by us */
} hda_widget_t;

typedef struct hda_path {           /* consumer -> source: pin..DAC, or ADC..pin */
    u8 n;
    u8 nid[HDA_MAX_PATH];
    u8 idx[HDA_MAX_PATH];           /* connection index at nid[i] that leads to nid[i+1] */
} hda_path_t;

typedef struct hda_port {
    u8  pin, conv;                  /* pin widget, its DAC or ADC */
    u8  dev;                        /* HDA_DEV_* */
    u8  jack;                       /* 1: external jack (else fixed/internal) */
    u8  sense;                      /* presence detect usable */
    u8  present;                    /* last jack-sense result */
    u8  enabled;                    /* pin output currently on */
    hda_path_t path;
} hda_port_t;

typedef u32 (*hda_verb_fn)(void *ctx, u32 cmd);     /* send a command, return the response (~0u on timeout) */

typedef struct hda_codec {
    hda_verb_fn verb; void *ctx;
    int  cad;                       /* codec address 0..14 */
    u32  vendor, revision, subsys;
    int  afg;                       /* audio function group node, 0 if none */
    u32  afg_pcm, afg_formats, afg_inamp, afg_outamp, afg_power;
    int  gpio_count;
    int  first, count;              /* widget nodes */
    hda_widget_t w[HDA_MAX_NID];
    hda_port_t out[HDA_MAX_OUT]; int nout;
    hda_port_t in[HDA_MAX_IN];   int nin;
    int  muted;
    char name[40];                  /* "Realtek ALC269", "QEMU HDA codec" ... */
    u32  gpio_mask;                 /* GPIOs we drive high (sound gpio) */
    /* verb log of the parse (sound dump; captured for tests/audio) */
    u32 *log; int nlog, maxlog;
} hda_codec_t;

u32  hda_cmd(int cad, int nid, u32 verb, u32 payload);   /* build a command word (4- or 12-bit verb) */
u32  hda_verb(hda_codec_t *c, int nid, u32 verb, u32 payload);
/* Read the codec's function groups and widgets, choose output and input
 * paths. Returns 0 if it is an audio codec (paths may still be empty). */
int  hda_codec_parse(hda_codec_t *c);
/* Power up and route: selectors, amps (unmuted at 0 dB), pin controls,
 * EAPD, GPIO quirks. */
void hda_codec_setup(hda_codec_t *c);
/* Bind the converters of the chosen outputs (dir 0) or input (dir 1) to a
 * stream tag (0 = unbind) with a stream format word. */
void hda_codec_stream(hda_codec_t *c, int dir, int tag, u16 fmt);
void hda_codec_mute(hda_codec_t *c, int mute);
/* Jack sense: headphones plugged in silence the speakers. Returns 1 if the
 * routing changed. */
int  hda_codec_jack_poll(hda_codec_t *c);
/* Power state of the AFG and widgets: 0 = D0 (on), 3 = D3 (off). */
void hda_codec_power(hda_codec_t *c, int d);
/* Drive GPIO pins high (some laptops switch their speaker amplifier with a
 * GPIO; mask 0 releases them). */
void hda_codec_gpio(hda_codec_t *c, u32 mask);
/* Stream format word (SDnFMT / converter format) for 16-bit stereo. */
u16  hda_fmt_word(u32 rate, int bits, int channels);
int  hda_rate_ok(u32 pcm, u32 rate);                /* parameter 0x0A supports it */
const char *hda_type_name(int t);
const char *hda_dev_name(int d);
/* Text description of the widget graph (sound widgets); out(ctx, line). */
void hda_codec_describe(hda_codec_t *c, void (*out)(void *ctx, const char *line), void *ctx);

/* ---- devices and streams (mixer.c) -------------------------------------- */
typedef struct audio_dev {
    char name[16];                  /* "hda0" */
    char desc[48];                  /* "Realtek ALC887 (Intel HDA)" */
    u32  rate;                      /* device rate (48000 or 44100) */
    u32  rates;                     /* AUDIO_RATE_* it can do */
    int  period_frames, ring_frames;/* output ring: ring_frames = n periods */
    s16 *ring;                      /* output DMA ring (stereo s16) */
    int  in_ring_frames;            /* capture ring (0 = no capture) */
    s16 *in_ring;
    int  (*start)(struct audio_dev *d, int dir);      /* dir 0 out, 1 in */
    void (*stop)(struct audio_dev *d, int dir);
    u32  (*hw_pos)(struct audio_dev *d, int dir);     /* frame index in the ring the DMA is at */
    int  (*set_rate)(struct audio_dev *d, u32 rate);  /* while stopped */
    void (*set_mute)(struct audio_dev *d, int mute);
    void (*poll)(struct audio_dev *d);                /* every ~0.5 s from the mixer thread (jack sense) */
    /* shell "sound ...": what = "" (summary), "widgets", "dump" (verb log),
     * "gpio MASK" ...; prints with out(ctx, line). Thread context. */
    void (*describe)(struct audio_dev *d, const char *what, void (*out)(void *ctx, const char *line), void *ctx);
    void *priv;
    char key[40];                   /* the same device has the same key when it comes back ("" = the built-in card) */
    int  form[2];                   /* what it is, out and in: AUDIO_FORM_* (0 = speakers / microphone) */
    /* the mixer's */
    u32  id;                        /* never reused */
    int  running[2];
    u64  irqs;
    u64  mixed, played, start_frame, last_ms;       /* output position (device frames since it started) */
    u32  last_hw; u64 last_irqs, cap_last_irqs;
    u64  cap_total, cap_rd, cap_last_ms;            /* capture position */
    u32  cap_last_hw;
    u64  idle_ms, retry_ms[2], poll_ms;
    int  hw_muted;
    int  leaving, users;
#ifndef AUDIO_HOST
    kevent_t left;
#endif
} audio_dev_t;
/* Windows' EndpointFormFactor numbers */
#define AUDIO_FORM_SPEAKERS   1
#define AUDIO_FORM_LINE       2
#define AUDIO_FORM_HEADPHONES 3
#define AUDIO_FORM_MIC        4
#define AUDIO_FORM_HEADSET    5
#define AUDIO_RATE_44100 1
#define AUDIO_RATE_48000 2

int  audio_register(audio_dev_t *d);                /* a sound card is ready; one that comes while Portals runs becomes the default, like on Windows */
void audio_unregister(audio_dev_t *d);              /* it is gone (unplugged): its streams move to the default device; returns when nobody uses d */
void audio_dev_irq(audio_dev_t *d);                 /* from the interrupt handler: a period is done */

typedef struct audio_stream audio_stream_t;
#define AUDIO_OUT 0
#define AUDIO_IN  1
/* Open a stream (thread context). buf_ms: kernel buffer length (0 = 250 ms). */
audio_stream_t *audio_stream_open(int dir, const audio_fmt_t *f, u32 buf_ms);        /* on the default device, and follows it when it changes */
audio_stream_t *audio_stream_open_on(u32 dev, int dir, const audio_fmt_t *f, u32 buf_ms);   /* on one device (0 = the default) */
int   audio_stream_lost(audio_stream_t *s);         /* 1: it was opened on a device that is gone (the default one plays it now) */
void  audio_stream_close(audio_stream_t *s);
/* Copy bytes into an output stream (kernel memory). Waits up to timeout_ms
 * for room; returns the bytes taken (a whole number of frames). */
s64   audio_stream_write(audio_stream_t *s, const void *buf, u64 n, u64 timeout_ms);
/* Take captured bytes from an input stream; waits up to timeout_ms for some. */
s64   audio_stream_read(audio_stream_t *s, void *buf, u64 n, u64 timeout_ms);
typedef struct audio_pos {
    u64 written;                    /* bytes given to the stream */
    u64 consumed;                   /* bytes the mixer took (out) / captured (in) */
    u64 played;                     /* bytes heard: the DMA position reached them (out) */
    u64 queued;                     /* bytes waiting in the kernel buffer */
    u32 underruns;
    u32 buffer;                     /* kernel buffer size in bytes */
} audio_pos_t;
void  audio_stream_pos(audio_stream_t *s, audio_pos_t *p);
/* Wait until played >= target (out) or captured data is there (in), or
 * timeout / audio_stream_kick. 0 reached, 1 timeout. */
int   audio_stream_wait(audio_stream_t *s, u64 target, u64 timeout_ms);
void  audio_stream_kick(audio_stream_t *s);         /* wake waiters (reset, close) */
void  audio_stream_reset(audio_stream_t *s);        /* drop queued data, positions back to 0 */
void  audio_stream_pause(audio_stream_t *s, int pause);
void  audio_stream_volume(audio_stream_t *s, u32 lr, int set, u32 *out);   /* low word left, high right */
void  audio_stream_start(audio_stream_t *s, int run);   /* input: capture on/off */
/* An extra event set whenever the mixer took data from the stream (out) or
 * captured into it (in) - WASAPI's event-driven mode. Returns the previous
 * one (the caller holds the references). */
#ifndef AUDIO_HOST
kevent_t *audio_stream_set_event(audio_stream_t *s, kevent_t *ev);
#endif
/* Change the sample rate of an open stream (DirectSound SetFrequency). */
int   audio_stream_set_rate(audio_stream_t *s, u32 rate);

/* A generated tone (Beep, MessageBeep, sound test). wait = 1: returns when
 * it has been played. Returns 0, or -1 without any output. */
int   audio_tone(u32 freq, u32 ms, int wait);
void  audio_master(int set, u32 vol, int mute, u32 *vol_out, int *mute_out);   /* vol 0..0xFFFF */
typedef struct audio_info {
    int  present;                   /* a real sound card (not the null output) */
    int  capture;                   /* it can record */
    u32  rate, rates;
    char desc[48];
} audio_info_t;
void  audio_get_info(audio_info_t *i);
/* The devices, for the endpoint lists. index 0..; returns 0, or -1 when there are no more. */
typedef struct audio_devinfo { u32 id; int dirs, deflt; u32 rate; int form[2]; char key[40], desc[48]; } audio_devinfo_t;   /* bit 0 out, bit 1 in */
int   audio_dev_info(int index, audio_devinfo_t *i);
int   audio_set_default(int dir, u32 id);           /* 0 ok */
u32   audio_generation(u32 seen, u64 timeout_ms);   /* changes when a device came, went or the default changed; waits while it is `seen` */
#endif
