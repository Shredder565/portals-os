/*
 * wave_abi.h - system calls 0x1C00..0x1CFF: sound, between winmm.dll /
 * kernel32 Beep / user32 MessageBeep (user mode) and the kernel mixer
 * (core/drivers/audio). Shared by kernel/wave_sys.c and user/winmm.c.
 * A stream handle is an ordinary handle of the process (CloseHandle ends
 * the stream; streams close when the process ends).
 */
#ifndef PORTALS_WAVE_ABI_H
#define PORTALS_WAVE_ABI_H

#define SNDSYS_OPEN   0x1C00   /* (dir 0 out / 1 in, const snd_fmt *, buffer ms, u64 *handle) -> 0 or MMSYSERR_* / WAVERR_BADFORMAT */
#define SNDSYS_WRITE  0x1C01   /* (h, buf, len, timeout ms) -> bytes taken (whole frames), (u64)-1 bad handle */
#define SNDSYS_READ   0x1C02   /* (h, buf, len, timeout ms) -> bytes read */
#define SNDSYS_POS    0x1C03   /* (h, snd_pos *) -> 0 */
#define SNDSYS_WAIT   0x1C04   /* (h, target bytes, timeout ms) -> 0 played/available >= target, 1 timeout, 2 kicked */
#define SNDSYS_CTL    0x1C05   /* (h, SNDCTL_*, arg, u32 *out) -> 0 */
#define SNDSYS_INFO   0x1C06   /* (snd_info *) -> 0 */
#define SNDSYS_BEEP   0x1C07   /* (freq or MessageBeep type, ms, SNDBEEP_*) -> 0, or 1 if nothing could play */
#define SNDSYS_MASTER 0x1C08   /* (set: 1 volume, 2 mute; volume 0..0xFFFF; mute; u32 out[2] = volume, mute) */
#define SNDSYS_DEVS   0x1C09   /* (index, snd_dev *) -> 0, 1 no more: the devices, in the order they came */
#define SNDSYS_SETDEF 0x1C0A   /* (dir, id) -> 0: make it the default device */
#define SNDSYS_GEN    0x1C0B   /* (seen, timeout ms) -> a number that changes when a device came, went or the default changed; waits while it is `seen` */
#define SNDSYS_OPENON 0x1C0C   /* as OPEN, 5th argument: device id (0 = the default, which the stream then follows) */

#define SNDCTL_RESET  1        /* drop queued data, positions back to 0 */
#define SNDCTL_PAUSE  2
#define SNDCTL_RESUME 3
#define SNDCTL_KICK   4        /* wake a thread blocked in WRITE/READ/WAIT of this stream */
#define SNDCTL_SETVOL 5        /* arg: left | right << 16 */
#define SNDCTL_GETVOL 6
#define SNDCTL_START  7        /* capture on */
#define SNDCTL_STOP   8        /* capture off */
#define SNDCTL_SETEVENT 9      /* arg: an event handle of the process (0 = none), set whenever the mixer
                                  took data from (out) or captured into (in) the stream: WASAPI / DirectSound */
#define SNDCTL_LOST   11       /* out: 1 if the device the stream was opened on is gone (the default one took over) */
#define SNDCTL_SETRATE 10      /* arg: new sample rate (DirectSound SetFrequency) */

#define SNDBEEP_ASYNC   1
#define SNDBEEP_MSGBEEP 2      /* first argument is a MessageBeep type (MB_ICONHAND ...) */

typedef struct snd_fmt { unsigned int rate; unsigned short channels, bits, is_float, block; } snd_fmt;
typedef struct snd_pos {
    unsigned long long written, consumed, played, queued;
    unsigned int underruns, buffer;
} snd_pos;
typedef struct snd_info {
    unsigned int present, capture, rate, rates;
    char desc[48];
} snd_info;
typedef struct snd_dev {
    unsigned int id, dirs, deflt, rate;     /* dirs, deflt: 1 output, 2 recording */
    int form[2];                            /* EndpointFormFactor of the output and the recording side */
    char key[40], desc[48];                 /* key: the same when it is plugged in again; "" = built in */
} snd_dev;
#endif
