/*
 * uac_desc.h - USB Audio Class 1.0 and 2.0 without the hardware: what a
 * configuration descriptor offers (streams, formats, volume units, clocks),
 * and the arithmetic of the streams: samples per packet, feedback values,
 * packing 16-bit stereo into the device's format and back. uac.c does the
 * transfers; tests/usb/host compiles this file with hostile descriptors.
 * Built with -DAUDIO_HOST on the host (plain stdint types, as the mixer's dsp.c).
 */
#ifndef PORTALS_UAC_DESC_H
#define PORTALS_UAC_DESC_H
#include "../audio/audio.h"

#define UAC_MAX_ALTS  24
#define UAC_MAX_RATES 16
#define UAC_MAX_FU    4

typedef struct uac_alt {                 /* one alternate setting of a streaming interface */
    u8  iface, alt, in;                  /* in: 1 = recording */
    u8  ep, attr, interval, sync;        /* sync: 1 asynchronous, 2 adaptive, 3 synchronous, 0 none */
    u16 mps; u8 mult;                    /* bytes per transaction, extra transactions per microframe */
    u8  fb_ep, fb_interval; u16 fb_mps;  /* explicit feedback endpoint (0 = none) */
    u8  implicit;                        /* the feedback is another stream's data (not used) */
    u8  term;                            /* the terminal the interface is connected to */
    u8  channels, slot, bits;            /* slot: bytes per sample on the wire */
    u8  is_float;
    u8  freq_ctl;                        /* UAC1: the endpoint takes a sampling frequency */
    u32 rates[UAC_MAX_RATES]; int nrates;   /* UAC1 discrete rates */
    u32 rate_lo, rate_hi;                /* UAC1 continuous range (0: discrete) */
} uac_alt;

typedef struct uac_path {                /* from the USB side to the speaker, or from the microphone */
    u16 term_type;                       /* 0x0301 speaker, 0x0302 headphones, 0x0201 microphone, 0x0402 headset ... */
    u8  clock;                           /* UAC2: clock source entity (0 = none) */
    u8  clock_sel, clock_pin;            /* UAC2: a selector in front of it, and the input that leads to it */
    int nfu; struct { u8 id; u8 mute, vol; u8 nch; } fu[UAC_MAX_FU];   /* mute / vol: bit 0 master, bit n channel n (bit 7: channels 7 up) */
} uac_path;

typedef struct uac_func {
    int ver;                             /* 1 or 2 */
    u8  ac_if;
    int nalt; uac_alt alt[UAC_MAX_ALTS];
    const u8 *ac; int ac_len;            /* the class-specific audio control descriptors */
} uac_func;

/* cfg[0..len): the configuration descriptor; ac_if: number of an audio control interface in it. Returns the number of usable alternate settings (0 = nothing for us). */
int  uac_parse(const u8 *cfg, int len, int ac_if, uac_func *f);
void uac_find_path(const uac_func *f, const uac_alt *a, uac_path *p);
int  uac_rate_ok(const uac_alt *a, u32 rate);                                   /* UAC1: the descriptor's rates */
/* UAC2: is `rate` inside a GET_RANGE answer (wNumSubRanges, then min / max / res)? */
int  uac2_range_ok(const u8 *r, int len, u32 rate);
int  uac_max_packet(const uac_alt *a);                                          /* bytes per interval */
/* how good a setting is for us at this rate (0 = cannot be used); hs: high speed */
int  uac_score(const uac_alt *a, u32 rate, int hs);

/* samples per packet: rates in 16.16 frames per packet */
u32  uac_nominal(u32 rate, int hs, int interval);
/* a feedback packet (3 bytes 10.14 per ms, 4 bytes 16.16 per microframe; devices that mix the two up are understood):
 * the new 16.16 frames per packet, or 0 if the value makes no sense (more than 1/8 off the nominal rate). */
u32  uac_feedback(const u8 *d, int len, int hs, int interval, u32 nominal);
static inline int uac_next(u32 *acc, u32 step) { *acc = (*acc & 0xFFFF) + step; return (int)(*acc >> 16); }

/* n frames, s16 stereo <-> the wire format; more than two channels: the first two carry the sound (out), the rest silence; mono: the average (out), both sides (in) */
void uac_pack(const uac_alt *a, const s16 *src, int n, u8 *dst);
void uac_unpack(const uac_alt *a, const u8 *src, int n, s16 *dst);
#endif
