/*
 * mixer.c - the kernel mixer: every program's sound streams are mixed here
 * into the sound card's DMA ring, at the device rate (48 kHz by default,
 * 44.1 kHz with "sound rate 44100"), 16-bit stereo.
 *
 *  - A stream has a kernel ring buffer in its own format (8/16/24/32-bit,
 *    float, mono/stereo, any rate 1..192 kHz). Programs write into it
 *    (audio_stream_write, from the waveOut system calls); the mixer thread
 *    takes from it, converts, resamples (dsp.c, linear interpolation) to the
 *    device rate, applies the stream's left/right volume and the master
 *    volume, adds everything up in int32 and clips once to int16.
 *  - The mixer thread (priority 15, above normal programs) wakes on every
 *    period interrupt of the card (IOC, about 21 ms) and keeps the ring
 *    filled up to one period behind the DMA position: about 150 ms of
 *    latency, chosen so that a slow emulated machine does not drop out.
 *    If it still falls behind, it skips ahead and counts an xrun.
 *  - Positions: after each mixed chunk every stream records (device frame,
 *    stream bytes consumed). The DMA position (LPIB) tells which device
 *    frame is being heard, so a stream's "played" position is exact to the
 *    chunk (interpolated in between). waveOut uses it for WOM_DONE and
 *    waveOutGetPosition.
 *  - Capture: the card's input ring is read the same way and copied
 *    (resampled, converted) into every running input stream.
 *  - Without a sound card a "null" output consumes at the same pace
 *    (timer-driven), so programs that play sounds still run normally.
 *  - Several devices (drivers/usb/uac.c: headsets and DACs that come and go): a
 *    stream is mixed for the default device, or for the one it was opened on;
 *    each running device has its own ring and position. A device that is
 *    plugged in becomes the default; when it goes, its streams continue on the
 *    one before it, from what was last heard (attach).
 *  - The device stops 3 s after the last output stream closed (codec in
 *    power state D3) and starts again on the next one.
 * Also here: generated tones (Beep, MessageBeep, "sound test") and the
 * shell command "sound".
 */
#include "audio.h"
#include "../../src/core.h"         /* current_thread()->prio for the mixer thread */

#define CHUNK     512               /* device frames mixed at a time */
#define BIG       4096              /* source frames per chunk at most (rate ratio <= 192k/44.1k) */
#define HIST      32
#define IDLE_MS   3000

struct audio_stream {
    struct audio_stream *next;
    int dir;
    audio_dev_t *on;                /* the device it is mixed for now (NULL: capture without any device) */
    u32 want;                       /* id of the device it was opened on, 0 = the default one */
    int lost;                       /* that device is gone */
    audio_fmt_t f;
    u8 *buf; u32 size, pages;
    u64 wr, rd;                     /* bytes: written by the program / taken by the mixer (out); the other way for in */
    dsp_rs_t rs;
    u32 vol;                        /* left | right << 16 */
    int paused, running, kick, was_full;
    u32 underruns, overflows;
    struct { u64 frame, bytes; } hist[HIST];
    int hn, hpos;
    kevent_t ev;
    kevent_t *uev;                  /* a program's event (WASAPI SetEventHandle, DirectSound): set when the mixer took data / captured */
    u64 uev_rd;
    /* generated tone */
    int tone, done, autofree;
    u32 tphase, tstep, tfreq;
    u64 tleft, ttotal, tfade;
};

static spinlock_t mx = SPINLOCK_INIT;
static kevent_t wake;
#define MAXDEV 8
static audio_dev_t *devs[MAXDEV];
static int ndev;
static audio_dev_t *defdev[2];      /* the default devices: output, capture */
static u32 next_dev = 1;
static volatile u32 gen = 1;        /* devices or defaults changed */
static kevent_t gen_ev;
static audio_dev_t null_dev;
static u64 null_t0[2];
static audio_stream_t *streams;
static u32 master_vol = 0xFFFF;
static int master_mute;
static int thread_on;
static u32 want_rate;
static spinlock_t start_lock = SPINLOCK_INIT;
static u64 xruns, clips, mixed_chunks, cap_overflows;
static volatile int klog_dir[2];    /* the default changed: the mixer thread says so */

static s32 acc[CHUNK * 2], tmp[BIG * 2], src[BIG * 2];

/* ---- the null device: no sound card -------------------------------------------- */
static int null_start(audio_dev_t *d, int dir) { (void)d; null_t0[dir] = tick_ms(); return 0; }
static void null_stop(audio_dev_t *d, int dir) { (void)d; (void)dir; }
static u32 null_pos(audio_dev_t *d, int dir)
{
    int r = dir ? d->in_ring_frames : d->ring_frames;
    return (u32)(((tick_ms() - null_t0[dir]) * d->rate / 1000) % (u64)r);
}
static int null_rate(audio_dev_t *d, u32 rate) { d->rate = rate; return 0; }
static void null_describe(audio_dev_t *d, const char *w, void (*out)(void *, const char *), void *ctx)
{
    (void)d; (void)w;
    out(ctx, "no sound card found: sounds are mixed and timed, but not heard (null output)");
}

static audio_dev_t *null_get(void)
{
    if (!null_dev.ring) {
        null_dev.period_frames = 1024;
        null_dev.ring_frames = 8 * 1024;
        null_dev.ring = (s16 *)(uintptr_t)page_alloc(8);
        null_dev.in_ring_frames = 0;
        if (!null_dev.ring) return NULL;
        strcpy(null_dev.name, "null");
        strcpy(null_dev.desc, "No sound card (null output)");
        null_dev.rate = 48000;
        null_dev.rates = AUDIO_RATE_44100 | AUDIO_RATE_48000;
        null_dev.start = null_start; null_dev.stop = null_stop; null_dev.hw_pos = null_pos;
        null_dev.set_rate = null_rate; null_dev.describe = null_describe;
    }
    return &null_dev;
}
/* The default device for a direction. Output always has one (the null device); capture may have none. */
static audio_dev_t *device(int dir) { audio_dev_t *d = defdev[dir]; return d ? d : dir ? NULL : null_get(); }
/* ... held, so that it cannot go away under the caller; dev_put() when done */
static audio_dev_t *dev_hold(int dir)
{
    if (!null_get()) return NULL;
    u64 f = spin_lock_irqsave(&mx);
    audio_dev_t *d = device(dir);
    if (d) d->users++;
    spin_unlock_irqrestore(&mx, f);
    return d;
}
static void dev_put(audio_dev_t *d)
{
    if (!d) return;
    u64 f = spin_lock_irqsave(&mx);
    d->users--;
    spin_unlock_irqrestore(&mx, f);
}

/* ---- positions -------------------------------------------------------------------------- */
static void hist_push(audio_stream_t *s, u64 frame, u64 bytes)
{
    s->hist[s->hpos].frame = frame;
    s->hist[s->hpos].bytes = bytes;
    s->hpos = (s->hpos + 1) % HIST;
    if (s->hn < HIST) s->hn++;
}

/* bytes of s that were heard once the device played up to frame p (mx held) */
static u64 stream_played(audio_stream_t *s, u64 p)
{
    if (s->dir == AUDIO_IN) return s->wr;
    if (!s->hn) return 0;
    int first = (s->hpos - s->hn + HIST) % HIST;
    u64 res = s->hist[first].bytes;
    for (int k = 0; k < s->hn; k++) {
        int i = (first + k) % HIST;
        if (s->hist[i].frame > p) {
            if (k == 0) return res;
            int j = (i - 1 + HIST) % HIST;
            u64 f0 = s->hist[j].frame, f1 = s->hist[i].frame, b0 = s->hist[j].bytes, b1 = s->hist[i].bytes;
            u64 b = b0 + (b1 - b0) * (p - f0) / (f1 - f0);
            return b - b % s->f.block;
        }
        res = s->hist[i].bytes;
    }
    return res;
}

/* Times round the ring since the last look that the position alone does not show (the mixer thread was away for longer than
 * the ring). The clock alone may not say so: an emulated card that is behind (a busy host) catches up later, and its
 * sound would count as heard long before it is. The interrupts, one per period, bound how far it can have come. */
static u64 unseen(audio_dev_t *d, u64 delta, u64 el, u64 *irqs, u64 r)
{
    u64 n = d->irqs - *irqs, most = (n + 1) * (u64)d->period_frames;
    *irqs = d->irqs;
    if (el + r / 8 < delta + r) return 0;
    u64 k = (el + r / 8 - delta) / r, m = most < delta ? 0 : (most - delta) / r;
    return (d == &null_dev || k < m ? k : m) * r;
}

static void update_played(audio_dev_t *d, u64 now)
{
    if (!d->running[0]) return;
    u32 r = (u32)d->ring_frames;
    u32 pos = d->hw_pos(d, 0) % r;
    u64 delta = (pos + r - d->last_hw) % r;
    u64 el = now > d->last_ms ? (now - d->last_ms) * d->rate / 1000 : 0;
    delta += unseen(d, delta, el, &d->last_irqs, r);
    d->played += delta;
    d->last_hw = pos;
    if (now > d->last_ms) d->last_ms = now;
}

/* ---- mixing ------------------------------------------------------------------------------------ */
static void cflush(const void *p, u64 n)
{
    const u8 *a = (const u8 *)((uintptr_t)p & ~63ull), *e = (const u8 *)p + n;
    for (; a < e; a += 64) __asm__ volatile("clflush (%0)" :: "r"(a) : "memory");
    mb();
}

static int ring_read(audio_stream_t *s, u8 *dst_dummy, int frames)   /* decode `frames` from s->rd into src (no consume) */
{
    (void)dst_dummy;
    u32 blk = s->f.block;
    u64 off = s->rd % s->size;
    int first = (int)((s->size - off) / blk);
    if (first > frames) first = frames;
    dsp_decode(&s->f, s->buf + off, first, src);
    if (first < frames) dsp_decode(&s->f, s->buf, frames - first, src + 2 * first);
    return frames;
}

static void gen_tone(audio_stream_t *s, int n)
{
    for (int i = 0; i < n; i++) {
        s32 v = 0;
        if (s->tleft) {
            u64 pos = s->ttotal - s->tleft, env = 256;
            if (pos < s->tfade) env = pos * 256 / s->tfade;
            if (s->tleft < s->tfade) env = s->tleft * 256 / s->tfade;
            v = (s32)(((s64)dsp_sin(s->tphase) * (s64)env) >> 9);       /* half scale */
            s->tphase += s->tstep;
            s->tleft--;
        }
        tmp[2 * i] = tmp[2 * i + 1] = v;
    }
}

static void mix_chunk(audio_dev_t *d, int n)
{
    memset(acc, 0, sizeof(s32) * 2 * (u64)n);
    u32 mg = master_mute ? 0 : dsp_gain(master_vol);
    for (audio_stream_t *s = streams; s; s = s->next) {
        if (s->dir != AUDIO_OUT || s->on != d) continue;
        if (s->tone) {
            if (!s->done) {
                gen_tone(s, n);
                s->rd += (u64)n * 4;
                if (!s->tleft) s->done = 1;
                dsp_mix(acc, tmp, n, mg, mg);
            }
            hist_push(s, d->mixed + (u64)n, s->rd > s->ttotal * 4 ? s->ttotal * 4 : s->rd);
            continue;
        }
        if (!s->paused) {
            int avail = (int)((s->wr - s->rd) / s->f.block);
            int need = dsp_rs_need(&s->rs, n), take = need < avail ? need : avail, used = 0;
            if (take > BIG) take = BIG;
            if (take > 0) ring_read(s, NULL, take);
            int made = dsp_rs_run(&s->rs, src, take, &used, tmp, n);
            s->rd += (u64)used * s->f.block;
            if (made < n && s->was_full) s->underruns++;
            s->was_full = made == n;
            u32 gl = (u32)(((u64)dsp_gain(s->vol & 0xFFFF) * mg) >> 16);
            u32 gr = (u32)(((u64)dsp_gain(s->vol >> 16) * mg) >> 16);
            if (made > 0) dsp_mix(acc, tmp, made, gl, gr);
        }
        hist_push(s, d->mixed + (u64)n, s->rd);
    }
    u32 idx = (u32)((d->mixed - d->start_frame) % (u64)d->ring_frames);
    clips += (u64)dsp_clip16(acc, d->ring + 2 * idx, n);
    cflush(d->ring + 2 * idx, (u64)n * 4);
    d->mixed += (u64)n;
    mixed_chunks++;
}

/* Fill the ring up to one period behind the DMA position (mx held). */
static void mix_output(audio_dev_t *d, u64 now, int prefill)
{
    if (!prefill) update_played(d, now);
    if (d->played > d->mixed) { xruns++; d->mixed = d->played; }
    u64 target = d->played + (u64)(d->ring_frames - d->period_frames);
    while (d->mixed < target) {
        u64 n = target - d->mixed;
        u32 idx = (u32)((d->mixed - d->start_frame) % (u64)d->ring_frames);
        if (n > CHUNK) n = CHUNK;
        if (n > (u64)d->ring_frames - idx) n = (u64)d->ring_frames - idx;
        mix_chunk(d, (int)n);
    }
    for (audio_stream_t *s = streams; s; s = s->next) if (s->dir == AUDIO_OUT && s->on == d) {
        kevent_set(&s->ev);
        if (s->uev && s->rd != s->uev_rd) { s->uev_rd = s->rd; kevent_set(s->uev); }
    }
}

static void capture(audio_dev_t *d, u64 now)
{
    u32 r = (u32)d->in_ring_frames;
    u32 pos = d->hw_pos(d, 1) % r;
    u64 delta = (pos + r - d->cap_last_hw) % r;
    u64 el = now > d->cap_last_ms ? (now - d->cap_last_ms) * d->rate / 1000 : 0;
    delta += unseen(d, delta, el, &d->cap_last_irqs, r);
    d->cap_total += delta;
    d->cap_last_hw = pos;
    if (now > d->cap_last_ms) d->cap_last_ms = now;
    if (d->cap_total - d->cap_rd > (u64)(r - (u32)d->period_frames)) { cap_overflows++; d->cap_rd = d->cap_total - (r - (u32)d->period_frames); }
    while (d->cap_rd < d->cap_total) {
        u32 idx = (u32)(d->cap_rd % r);
        u64 n = d->cap_total - d->cap_rd;
        if (n > CHUNK) n = CHUNK;
        if (n > r - idx) n = r - idx;
        s16 *p = d->in_ring + 2 * idx;
        cflush(p, n * 4);                                   /* drop stale cache lines before reading DMA data */
        for (u64 i = 0; i < 2 * n; i++) acc[i] = p[i];
        for (audio_stream_t *s = streams; s; s = s->next) {
            if (s->dir != AUDIO_IN || s->on != d || !s->running) continue;
            int used = 0, made = dsp_rs_run(&s->rs, acc, (int)n, &used, tmp, BIG);
            u32 gl = dsp_gain(s->vol & 0xFFFF), gr = dsp_gain(s->vol >> 16);
            if (gl != 65536 || gr != 65536)
                for (int i = 0; i < made; i++) { tmp[2 * i] = (s32)(((s64)tmp[2 * i] * gl) >> 16); tmp[2 * i + 1] = (s32)(((s64)tmp[2 * i + 1] * gr) >> 16); }
            for (int i = 0; i < made; i++) {
                if (s->size - (s->wr - s->rd) < s->f.block) { s->overflows++; break; }
                dsp_encode(&s->f, tmp + 2 * i, 1, s->buf + s->wr % s->size);
                s->wr += s->f.block;
            }
            kevent_set(&s->ev);
            if (s->uev) kevent_set(s->uev);
        }
        d->cap_rd += n;
    }
}

/* ---- the mixer thread ---------------------------------------------------------------------------- */
/* Put a stream on a device (mx held; the mixer thread, or the stream is new): from there on it is converted to that
 * device's rate and its position counts that device's frames. What the old device had taken but not played yet is
 * taken again, so a change of device does not skip a piece. */
static void attach(audio_stream_t *s, audio_dev_t *d, u64 now)
{
    audio_dev_t *o = s->on;
    if (o == d) return;
    if (o && s->dir == AUDIO_OUT) {
        if (!o->leaving) update_played(o, now);
        u64 heard = stream_played(s, o->played);
        if (s->tone) {
            u64 all = s->ttotal, left = all - (heard / 4 > all ? all : heard / 4);
            s->ttotal = d->rate == o->rate ? all : all * d->rate / o->rate;
            s->tleft = d->rate == o->rate ? left : left * d->rate / o->rate;
            s->tfade = d->rate / 200;
            if (s->tfade * 2 > s->ttotal) s->tfade = s->ttotal / 2 + 1;
            s->rd = (s->ttotal - s->tleft) * 4;
            s->done = !s->tleft;
        } else if (heard < s->rd) {
            u64 oldest = s->wr > s->size ? s->wr - s->size : 0;       /* the program may have written over it since */
            if (heard < oldest) { heard = oldest + s->f.block - 1; heard -= heard % s->f.block; }
            if (heard < s->rd) s->rd = heard;
        }
        s->hn = s->hpos = 0;
    }
    s->on = d;
    if (!d) return;
    if (s->tone) s->tstep = (u32)(((u64)s->tfreq << 32) / d->rate);
    else if (s->dir == AUDIO_OUT) dsp_rs_init(&s->rs, s->f.rate, d->rate);
    else dsp_rs_init(&s->rs, d->rate, s->f.rate);
    if (s->dir == AUDIO_OUT) hist_push(s, d->mixed, s->rd);
}
static audio_dev_t *wanted(audio_stream_t *s)                         /* mx held */
{
    if (s->want) {
        for (int i = 0; i < ndev; i++) if (devs[i]->id == s->want && !devs[i]->leaving) return devs[i];
        s->want = 0; s->lost = 1;
    }
    return device(s->dir);
}

static void dev_start(audio_dev_t *d, int dir)
{
    u64 f = spin_lock_irqsave(&mx);
    if (dir == 0) {
        memset(d->ring, 0, (u64)d->ring_frames * 4);
        cflush(d->ring, (u64)d->ring_frames * 4);
        d->start_frame = d->played = d->mixed;
        d->last_hw = 0;
        d->last_ms = tick_ms(); d->last_irqs = d->irqs;
        mix_output(d, d->last_ms, 1);
    } else {
        memset(d->in_ring, 0, (u64)d->in_ring_frames * 4);
        cflush(d->in_ring, (u64)d->in_ring_frames * 4);
        d->cap_total = d->cap_rd = 0; d->cap_last_hw = 0; d->cap_last_ms = tick_ms(); d->cap_last_irqs = d->irqs;
    }
    spin_unlock_irqrestore(&mx, f);
    int r = d->start(d, dir);
    f = spin_lock_irqsave(&mx);
    if (r == 0) d->running[dir] = 1;
    else {                                                           /* nothing played: take the sound back, try again in a second */
        d->retry_ms[dir] = tick_ms() + 1000;
        if (dir == 0) for (audio_stream_t *s = streams; s; s = s->next) if (s->on == d && s->dir == AUDIO_OUT && !s->tone) { u64 h = stream_played(s, d->played); if (h < s->rd) s->rd = h; s->hn = s->hpos = 0; hist_push(s, d->played, s->rd); }
        if (dir == 0) d->mixed = d->played;
    }
    if (dir == 0) { d->last_ms = tick_ms(); d->last_irqs = d->irqs; } else { d->cap_last_ms = tick_ms(); d->cap_last_irqs = d->irqs; }
    spin_unlock_irqrestore(&mx, f);
}

static void dev_stop(audio_dev_t *d, int dir)
{
    d->stop(d, dir);
    d->running[dir] = 0;
}

static void reinit_rates(audio_dev_t *d)
{
    u64 f = spin_lock_irqsave(&mx);
    for (audio_stream_t *s = streams; s; s = s->next) {
        if (s->on != d) continue;
        if (s->tone) { s->tstep = (u32)(((u64)s->tfreq << 32) / d->rate); continue; }
        if (s->dir == AUDIO_OUT) dsp_rs_init(&s->rs, s->f.rate, d->rate);
        else dsp_rs_init(&s->rs, d->rate, s->f.rate);
    }
    spin_unlock_irqrestore(&mx, f);
}

static void changed(void) { gen++; kevent_set(&gen_ev); }

/* A device was unplugged: nothing may point to it any more. Its streams go to the default device (mixer thread). */
static void remove_dev(audio_dev_t *d)
{
    u64 now = tick_ms(), f = spin_lock_irqsave(&mx);
    int k = 0;
    while (k < ndev && devs[k] != d) k++;
    if (k < ndev) { ndev--; for (; k < ndev; k++) devs[k] = devs[k + 1]; }
    for (int dir = 0; dir < 2; dir++) {
        if (defdev[dir] != d) continue;
        defdev[dir] = NULL;
        for (int i = ndev - 1; i >= 0 && !defdev[dir]; i--)          /* the one that came last before it */
            if (!devs[i]->leaving && (dir ? devs[i]->in_ring_frames : devs[i]->ring_frames)) defdev[dir] = devs[i];
        klog_dir[dir] = 1;
    }
    for (audio_stream_t *s = streams; s; s = s->next) if (s->on == d) attach(s, wanted(s), now);
    spin_unlock_irqrestore(&mx, f);
    for (int dir = 0; dir < 2; dir++) if (d->running[dir]) dev_stop(d, dir);
    changed();
    kevent_set(&d->left);
}

/* One device's turn (mixer thread): start or stop it, mix, capture. */
static void run_dev(audio_dev_t *d)
{
    u64 now = tick_ms();
    int want_out = 0, want_in = 0;
    u64 f = spin_lock_irqsave(&mx);
    for (audio_stream_t *s = streams; s; s = s->next) {
        if (s->on != d) continue;
        if (s->dir == AUDIO_OUT) want_out = 1;
        else if (s->running) want_in = 1;
    }
    spin_unlock_irqrestore(&mx, f);
    if (d == defdev[0] || (d == &null_dev && !defdev[0])) {
        if (want_rate && want_rate != d->rate) {
            int was[2] = { d->running[0], d->running[1] };
            if (was[0]) dev_stop(d, 0);
            if (was[1]) dev_stop(d, 1);
            if (d->set_rate && d->set_rate(d, want_rate) == 0) klog("sound", "%s: device rate %u Hz\n", d->name, d->rate);
            reinit_rates(d);
            if (was[0]) dev_start(d, 0);
            if (was[1]) dev_start(d, 1);
        }
        want_rate = 0;
    }
    if (want_out) d->idle_ms = now;
    if (want_out && !d->running[0] && d->ring_frames && now >= d->retry_ms[0]) dev_start(d, 0);
    else if (!want_out && d->running[0] && now - d->idle_ms > IDLE_MS) dev_stop(d, 0);
    if (want_in && !d->running[1] && d->in_ring_frames && now >= d->retry_ms[1]) dev_start(d, 1);
    else if (!want_in && d->running[1]) dev_stop(d, 1);
    if (d->hw_muted != master_mute && d->set_mute) { d->hw_muted = master_mute; d->set_mute(d, master_mute); }

    f = spin_lock_irqsave(&mx);
    if (d->running[0]) mix_output(d, now, 0);
    if (d->running[1]) capture(d, now);
    spin_unlock_irqrestore(&mx, f);
    if (d->poll && now - d->poll_ms >= 500) { d->poll_ms = now; d->poll(d); }
}

static void mixer_thread(void *arg)
{
    (void)arg;
    current_thread()->prio = 15;    /* like Windows' audio threads (MMCSS "Pro Audio" runs even higher) */
    for (;;) {
        int busy = null_dev.running[0];
        for (int i = 0; i < ndev; i++) busy |= devs[i]->running[0] | devs[i]->running[1];
        kevent_wait(&wake, busy ? 8 : 250);
        if (!null_get()) continue;
        u64 now = tick_ms();
        audio_stream_t *dead = NULL;
        audio_dev_t *list[MAXDEV + 1];
        int n = 0;
        for (int i = 0; i < ndev; i++) if (devs[i]->leaving) { remove_dev(devs[i]); i = -1; }    /* (only this thread takes devices off the list) */
        u64 f = spin_lock_irqsave(&mx);
        for (audio_stream_t **pp = &streams; *pp;) {
            audio_stream_t *s = *pp;
            if (s->tone && s->autofree && s->done && stream_played(s, s->on->played) >= s->ttotal * 4) {
                *pp = s->next; s->next = dead; dead = s; continue;
            }
            attach(s, wanted(s), now);
            pp = &s->next;
        }
        for (int i = 0; i < ndev; i++) list[n++] = devs[i];
        list[n++] = &null_dev;
        spin_unlock_irqrestore(&mx, f);
        while (dead) { audio_stream_t *x = dead->next; kfree(dead); dead = x; }
        for (int i = 0; i < n; i++) run_dev(list[i]);
        for (int dir = 0; dir < 2; dir++) if (klog_dir[dir]) {
            klog_dir[dir] = 0;
            audio_dev_t *d = dev_hold(dir);
            klog("sound", "default %s device: %s\n", dir ? "recording" : "playback", d && d != &null_dev ? d->desc : "none");
            dev_put(d);
        }
    }
}

static void ensure_thread(void)
{
    u64 f = spin_lock_irqsave(&start_lock);
    int start = !thread_on;
    thread_on = 1;
    spin_unlock_irqrestore(&start_lock, f);
    if (start && kthread_create("mixer", mixer_thread, NULL) < 0) thread_on = 0;
}

int audio_register(audio_dev_t *d)
{
    kevent_init(&d->left, 0, 0);
    if (!d->form[0]) d->form[0] = AUDIO_FORM_SPEAKERS;
    if (!d->form[1]) d->form[1] = AUDIO_FORM_MIC;
    u64 f = spin_lock_irqsave(&mx);
    if (ndev >= MAXDEV) { spin_unlock_irqrestore(&mx, f); return -1; }
    d->id = next_dev++;
    int hot = d->key[0] != 0, at = ndev;
    for (int i = 0; i < ndev && !hot; i++) if (!devs[i]->key[0]) { strcpy(d->key, d->name); break; }     /* the second built-in card needs a name of its own */
    /* pluggable devices take over; of the built-in cards the first one stays the default */
    devs[ndev++] = d;
    if (d->ring_frames && (!defdev[0] || hot)) { klog_dir[0] = defdev[0] != NULL; defdev[0] = d; }
    if (d->in_ring_frames && (!defdev[1] || hot)) { klog_dir[1] = defdev[1] != NULL; defdev[1] = d; }
    spin_unlock_irqrestore(&mx, f);
    klog("sound", "%s: %s, %u Hz, ring %d frames (%d periods)%s\n", d->name, d->desc, d->rate, d->ring_frames ? d->ring_frames : d->in_ring_frames,
         (d->ring_frames ? d->ring_frames : d->in_ring_frames) / d->period_frames, !d->in_ring_frames ? "" : d->ring_frames ? ", capture" : ", capture only");
    ensure_thread();
    changed();
    kevent_set(&wake);
    return at;
}

void audio_unregister(audio_dev_t *d)
{
    u64 f = spin_lock_irqsave(&mx);
    int there = 0;
    for (int i = 0; i < ndev; i++) if (devs[i] == d) there = 1;
    d->leaving = there;
    spin_unlock_irqrestore(&mx, f);
    if (!there) return;
    kevent_set(&wake);
    while (kevent_wait(&d->left, 1000) != 0) kevent_set(&wake);   /* the mixer thread lets go of it */
    while (d->users) sleep_ms(1);
}

int audio_dev_info(int index, audio_devinfo_t *o)
{
    memset(o, 0, sizeof *o);
    u64 f = spin_lock_irqsave(&mx);
    int r = -1, k = 0;
    for (int i = 0; i < ndev; i++) {
        audio_dev_t *d = devs[i];
        if (d->leaving || k++ != index) continue;
        o->id = d->id; o->dirs = (d->ring_frames ? 1 : 0) | (d->in_ring_frames ? 2 : 0);
        o->deflt = (defdev[0] == d ? 1 : 0) | (defdev[1] == d ? 2 : 0);
        o->rate = d->rate; o->form[0] = d->form[0]; o->form[1] = d->form[1];
        memcpy(o->key, d->key, sizeof o->key); memcpy(o->desc, d->desc, sizeof o->desc);
        r = 0;
        break;
    }
    spin_unlock_irqrestore(&mx, f);
    return r;
}

int audio_set_default(int dir, u32 id)
{
    int r = -1;
    dir = dir != 0;
    u64 f = spin_lock_irqsave(&mx);
    for (int i = 0; i < ndev; i++) {
        audio_dev_t *d = devs[i];
        if (d->id != id || d->leaving || !(dir ? d->in_ring_frames : d->ring_frames)) continue;
        if (defdev[dir] != d) { defdev[dir] = d; klog_dir[dir] = 1; }
        r = 0;
    }
    spin_unlock_irqrestore(&mx, f);
    if (r == 0) { changed(); kevent_set(&wake); }
    return r;
}

u32 audio_generation(u32 seen, u64 timeout_ms)
{
    u64 end = tick_ms() + timeout_ms;
    while (gen == seen) {
        u64 now = tick_ms();
        if (now >= end) break;
        kevent_reset(&gen_ev);
        if (gen != seen) break;
        if (kevent_wait(&gen_ev, end - now > 200 ? 200 : end - now) < 0) break;     /* (another waiter may have reset it) */
    }
    return gen;
}

void audio_dev_irq(audio_dev_t *d) { d->irqs++; kevent_set(&wake); }

/* ---- streams --------------------------------------------------------------------------------------- */
audio_stream_t *audio_stream_open(int dir, const audio_fmt_t *fm, u32 buf_ms) { return audio_stream_open_on(0, dir, fm, buf_ms); }
audio_stream_t *audio_stream_open_on(u32 dev, int dir, const audio_fmt_t *fm, u32 buf_ms)
{
    if (!dsp_fmt_ok(fm) || !null_get()) return NULL;
    ensure_thread();
    audio_stream_t *s = kzalloc(sizeof *s);
    if (!s) return NULL;
    if (!buf_ms) buf_ms = 250;
    if (buf_ms > 4000) buf_ms = 4000;
    u64 bytes = (u64)fm->rate * fm->block * buf_ms / 1000;
    if (bytes < 16384) bytes = 16384;
    if (bytes > (1u << 20)) bytes = 1u << 20;
    s->pages = (u32)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    s->size = (u32)(s->pages * PAGE_SIZE);
    s->size -= s->size % fm->block;
    s->buf = (u8 *)(uintptr_t)page_alloc(s->pages);
    if (!s->buf) { kfree(s); return NULL; }
    s->dir = dir;
    s->f = *fm;
    s->vol = 0xFFFFFFFF;
    s->running = dir == AUDIO_OUT;
    kevent_init(&s->ev, 0, 0);
    u64 f = spin_lock_irqsave(&mx);
    s->want = dev;
    audio_dev_t *d = wanted(s);
    if (!d || s->lost) {                                      /* no such device (any more), or nothing to record with */
        spin_unlock_irqrestore(&mx, f);
        page_free((u64)(uintptr_t)s->buf, s->pages);
        kfree(s);
        return NULL;
    }
    attach(s, d, tick_ms());
    s->next = streams;
    streams = s;
    spin_unlock_irqrestore(&mx, f);
    kevent_set(&wake);
    return s;
}

void audio_stream_close(audio_stream_t *s)
{
    if (!s) return;
    u64 f = spin_lock_irqsave(&mx);
    for (audio_stream_t **pp = &streams; *pp; pp = &(*pp)->next) if (*pp == s) { *pp = s->next; break; }
    spin_unlock_irqrestore(&mx, f);
    kevent_set(&s->ev);
    if (s->buf) page_free((u64)(uintptr_t)s->buf, s->pages);
    kfree(s);
    kevent_set(&wake);
}

int audio_stream_lost(audio_stream_t *s) { return s->lost; }

static u64 remaining(u64 deadline, u64 timeout)
{
    if (timeout == KWAIT_INFINITE) return KWAIT_INFINITE;
    u64 now = tick_ms();
    return now >= deadline ? 0 : deadline - now;
}

s64 audio_stream_write(audio_stream_t *s, const void *buf, u64 n, u64 timeout_ms)
{
    if (s->dir != AUDIO_OUT) return -1;
    const u8 *p = buf;
    u64 done = 0, deadline = timeout_ms == KWAIT_INFINITE ? 0 : tick_ms() + timeout_ms;
    n -= n % s->f.block;
    while (done < n) {
        u64 f = spin_lock_irqsave(&mx);
        u64 space = s->size - (s->wr - s->rd), k = n - done;
        space -= space % s->f.block;
        if (k > space) k = space;
        u64 off = s->wr % s->size, first = s->size - off;
        if (first > k) first = k;
        memcpy(s->buf + off, p + done, first);
        if (k > first) memcpy(s->buf, p + done + first, k - first);
        s->wr += k;
        int kicked = s->kick;
        s->kick = 0;
        spin_unlock_irqrestore(&mx, f);
        done += k;
        if (done >= n || kicked) break;
        u64 rem = remaining(deadline, timeout_ms);
        if (!rem || kevent_wait(&s->ev, rem) < 0) break;
    }
    kevent_set(&wake);
    return (s64)done;
}

s64 audio_stream_read(audio_stream_t *s, void *buf, u64 n, u64 timeout_ms)
{
    if (s->dir != AUDIO_IN) return -1;
    u8 *p = buf;
    u64 deadline = timeout_ms == KWAIT_INFINITE ? 0 : tick_ms() + timeout_ms;
    n -= n % s->f.block;
    for (;;) {
        u64 f = spin_lock_irqsave(&mx);
        u64 k = s->wr - s->rd;
        if (k > n) k = n;
        u64 off = s->rd % s->size, first = s->size - off;
        if (first > k) first = k;
        memcpy(p, s->buf + off, first);
        if (k > first) memcpy(p + first, s->buf, k - first);
        s->rd += k;
        int kicked = s->kick;
        s->kick = 0;
        spin_unlock_irqrestore(&mx, f);
        if (k || kicked || !n) return (s64)k;
        u64 rem = remaining(deadline, timeout_ms);
        if (!rem || kevent_wait(&s->ev, rem) < 0) return 0;
    }
}

void audio_stream_pos(audio_stream_t *s, audio_pos_t *p)
{
    u64 f = spin_lock_irqsave(&mx);
    audio_dev_t *d = s->on;
    if (d && s->dir == AUDIO_OUT && !d->leaving) update_played(d, tick_ms());
    p->written = s->wr;
    p->consumed = s->rd;
    p->played = s->dir == AUDIO_OUT ? stream_played(s, d->played) : s->wr;
    p->queued = s->wr - s->rd;
    p->underruns = s->underruns + s->overflows;
    p->buffer = s->size;
    spin_unlock_irqrestore(&mx, f);
}

int audio_stream_wait(audio_stream_t *s, u64 target, u64 timeout_ms)
{
    u64 deadline = timeout_ms == KWAIT_INFINITE ? 0 : tick_ms() + timeout_ms;
    for (;;) {
        u64 f = spin_lock_irqsave(&mx);
        u64 v;
        if (s->dir == AUDIO_OUT) { if (!s->on->leaving) update_played(s->on, tick_ms()); v = stream_played(s, s->on->played); }
        else v = s->wr - s->rd;
        int kicked = s->kick;
        s->kick = 0;
        spin_unlock_irqrestore(&mx, f);
        if (v >= target) return 0;
        if (kicked) return 2;
        u64 rem = remaining(deadline, timeout_ms);
        if (!rem || kevent_wait(&s->ev, rem) < 0) return 1;
    }
}

void audio_stream_kick(audio_stream_t *s)
{
    u64 f = spin_lock_irqsave(&mx);
    s->kick = 1;
    spin_unlock_irqrestore(&mx, f);
    kevent_set(&s->ev);
}

void audio_stream_reset(audio_stream_t *s)
{
    u64 f = spin_lock_irqsave(&mx);
    audio_dev_t *d = s->on;
    s->wr = s->rd = 0;
    s->hn = s->hpos = 0;
    s->was_full = 0;
    if (s->dir == AUDIO_OUT) { dsp_rs_init(&s->rs, s->f.rate, d ? d->rate : 48000); hist_push(s, d ? d->mixed : 0, 0); }
    else dsp_rs_init(&s->rs, d ? d->rate : 48000, s->f.rate);
    spin_unlock_irqrestore(&mx, f);
    kevent_set(&s->ev);
}

void audio_stream_pause(audio_stream_t *s, int pause)
{
    u64 f = spin_lock_irqsave(&mx);
    s->paused = pause;
    spin_unlock_irqrestore(&mx, f);
}

void audio_stream_start(audio_stream_t *s, int run)
{
    u64 f = spin_lock_irqsave(&mx);
    s->running = run;
    spin_unlock_irqrestore(&mx, f);
    kevent_set(&wake);
}

kevent_t *audio_stream_set_event(audio_stream_t *s, kevent_t *ev)
{
    u64 f = spin_lock_irqsave(&mx);
    kevent_t *old = s->uev;
    s->uev = ev;
    s->uev_rd = s->rd;
    spin_unlock_irqrestore(&mx, f);
    return old;
}

int audio_stream_set_rate(audio_stream_t *s, u32 rate)
{
    if (rate < 1000 || rate > 192000 || s->tone) return -1;
    u64 f = spin_lock_irqsave(&mx);
    audio_dev_t *d = s->on;
    s->f.rate = rate;                                       /* keep the phase: no click when a game bends the pitch */
    if (s->dir == AUDIO_OUT) s->rs.step = ((u64)rate << 32) / (d ? d->rate : 48000);
    else s->rs.step = ((u64)(d ? d->rate : 48000) << 32) / rate;
    spin_unlock_irqrestore(&mx, f);
    return 0;
}

void audio_stream_volume(audio_stream_t *s, u32 lr, int set, u32 *out)
{
    u64 f = spin_lock_irqsave(&mx);
    if (set) s->vol = lr;
    if (out) *out = s->vol;
    spin_unlock_irqrestore(&mx, f);
}

/* ---- tones, master volume, info ----------------------------------------------------------------- */
int audio_tone(u32 freq, u32 ms, int wait)
{
    if (!null_get() || freq < 20 || freq > 20000 || !ms) return -1;
    if (ms > 10000) ms = 10000;
    ensure_thread();
    audio_stream_t *s = kzalloc(sizeof *s);
    if (!s) return -1;
    s->dir = AUDIO_OUT;
    s->tone = 1;
    s->tfreq = freq;
    s->f.block = 4;
    kevent_init(&s->ev, 0, 0);
    u64 f = spin_lock_irqsave(&mx);
    audio_dev_t *d = device(AUDIO_OUT);
    s->on = d;
    s->f.rate = d->rate;
    s->tstep = (u32)(((u64)freq << 32) / d->rate);
    s->ttotal = s->tleft = (u64)ms * d->rate / 1000;
    s->tfade = d->rate / 200;                           /* 5 ms fade in/out: no clicks */
    if (s->tfade * 2 > s->ttotal) s->tfade = s->ttotal / 2 + 1;
    s->autofree = !wait;
    hist_push(s, d->mixed, 0);
    s->next = streams;
    streams = s;
    spin_unlock_irqrestore(&mx, f);
    kevent_set(&wake);
    if (!wait) return 0;
    audio_stream_wait(s, s->ttotal * 4, ms + 3000);
    audio_stream_close(s);
    return 0;
}

void audio_master(int set, u32 vol, int mute, u32 *vol_out, int *mute_out)
{
    u64 f = spin_lock_irqsave(&mx);
    if (set & 1) master_vol = vol > 0xFFFF ? 0xFFFF : vol;
    if (set & 2) master_mute = mute != 0;
    if (vol_out) *vol_out = master_vol;
    if (mute_out) *mute_out = master_mute;
    spin_unlock_irqrestore(&mx, f);
    if (set & 2) kevent_set(&wake);
}

void audio_get_info(audio_info_t *i)
{
    memset(i, 0, sizeof *i);
    audio_dev_t *d = dev_hold(AUDIO_OUT);
    if (!d) return;
    i->present = d != &null_dev;
    i->capture = defdev[1] != NULL;
    i->rate = d->rate;
    i->rates = d->rates;
    strncpy(i->desc, d->desc, sizeof i->desc - 1);
    dev_put(d);
}

/* ---- shell: sound ------------------------------------------------------------------------------- */
static void out_line(void *ctx, const char *l) { (void)ctx; kprintf("%s\n", l); }

static const char *skip(const char *s) { while (*s == ' ') s++; return s; }
static u32 num(const char **s)
{
    u32 v = 0;
    *s = skip(*s);
    int hex = (*s)[0] == '0' && ((*s)[1] == 'x' || (*s)[1] == 'X');
    if (hex) *s += 2;
    for (;; (*s)++) {
        char c = **s;
        if (c >= '0' && c <= '9') v = v * (hex ? 16 : 10) + (u32)(c - '0');
        else if (hex && c >= 'a' && c <= 'f') v = v * 16 + (u32)(c - 'a' + 10);
        else if (hex && c >= 'A' && c <= 'F') v = v * 16 + (u32)(c - 'A' + 10);
        else break;
    }
    return v;
}
static int word(const char *a, const char *w)
{
    size_t n = strlen(w);
    return strncmp(a, w, n) == 0 && (a[n] == 0 || a[n] == ' ');
}

static void sound_do(audio_dev_t *d, const char *a)
{
    if (word(a, "test")) {
        a += 4;
        u32 fr = num(&a), ms = num(&a);
        if (!fr) fr = 1000;
        if (!ms) ms = 1000;
        kprintf("sound: playing %u Hz for %u ms on %s\n", fr, ms, d->name);
        if (audio_tone(fr, ms, 1)) kprintf("sound: no output\n");
        return;
    }
    if (word(a, "vol")) {
        a += 3;
        a = skip(a);
        if (*a) {
            u32 v = num(&a);
            if (v > 100) v = 100;
            audio_master(1, v * 0xFFFF / 100, 0, NULL, NULL);
        }
        u32 v; int m;
        audio_master(0, 0, 0, &v, &m);
        kprintf("sound: master volume %u%%%s\n", (v * 100 + 0x7FFF) / 0xFFFF, m ? " (muted)" : "");
        return;
    }
    if (word(a, "mute") || word(a, "unmute")) {
        audio_master(2, 0, a[0] == 'm', NULL, NULL);
        kprintf("sound: %s\n", a[0] == 'm' ? "muted" : "unmuted");
        return;
    }
    if (word(a, "rate")) {
        a += 4;
        u32 r = num(&a);
        if ((r == 44100 && (d->rates & AUDIO_RATE_44100)) || (r == 48000 && (d->rates & AUDIO_RATE_48000))) {
            want_rate = r;
            kevent_set(&wake);
            for (int i = 0; i < 100 && want_rate; i++) sleep_ms(10);
            kprintf("sound: device rate %u Hz\n", d->rate);
        } else kprintf("sound: rate 44100 or 48000 (the device can do:%s%s)\n",
                       (d->rates & AUDIO_RATE_44100) ? " 44100" : "", (d->rates & AUDIO_RATE_48000) ? " 48000" : "");
        return;
    }
    if (word(a, "use")) {                                     /* sound use NAME: the default device for what it can do */
        a = skip(a + 3);
        u32 id = 0;
        int dirs = 0;
        u64 f = spin_lock_irqsave(&mx);
        for (int i = 0; i < ndev; i++) if (!strcmp(devs[i]->name, a)) { id = devs[i]->id; dirs = (devs[i]->ring_frames ? 1 : 0) | (devs[i]->in_ring_frames ? 2 : 0); }
        spin_unlock_irqrestore(&mx, f);
        if ((dirs & 1) && audio_set_default(AUDIO_OUT, id) == 0) kprintf("sound: playing on %s\n", a);
        if ((dirs & 2) && audio_set_default(AUDIO_IN, id) == 0) kprintf("sound: recording from %s\n", a);
        if (!dirs) kprintf("sound: no device \"%s\" (\"sound\" lists them)\n", a);
        return;
    }
    if (*a && !word(a, "widgets") && !word(a, "dump") && !word(a, "gpio")) {
        kprintf("usage: sound [widgets | dump | test [Hz [ms]] | vol [0-100] | mute | unmute | rate 44100|48000 | use NAME | gpio MASK]\n");
        return;
    }
    if (*a) { if (d->describe) d->describe(d, a, out_line, NULL); return; }
    u32 v; int m;
    audio_master(0, 0, 0, &v, &m);
    for (int i = 0; i < ndev; i++)
        kprintf("%s%s: %s%s\n", devs[i] == d ? "* " : "  ", devs[i]->name, devs[i]->desc, devs[i] == defdev[1] ? " (records)" : "");
    if (d == &null_dev) kprintf("* null: %s\n", d->desc);
    kprintf("  rate %u Hz 16-bit stereo, ring %d frames, output %s, capture %s, master volume %u%%%s\n", d->rate, d->ring_frames,
            d->running[0] ? "running" : "stopped", !d->in_ring_frames ? "none" : d->running[1] ? "running" : "stopped",
            (v * 100 + 0x7FFF) / 0xFFFF, m ? " (muted)" : "");
    u64 f = spin_lock_irqsave(&mx);
    update_played(d, tick_ms());
    u64 mx_ = d->mixed, pl = d->played, xr = xruns, cl = clips, ir = d->irqs, co = cap_overflows;
    int ns = 0;
    struct { int dir, tone; u32 rate, ch, bits, vol, under; u64 q, pl; } info[8];
    for (audio_stream_t *s = streams; s && ns < 8; s = s->next, ns++) {
        info[ns].dir = s->dir; info[ns].tone = s->tone; info[ns].rate = s->f.rate; info[ns].ch = s->f.channels;
        info[ns].bits = s->f.bits; info[ns].vol = s->vol; info[ns].under = s->underruns + s->overflows;
        info[ns].q = s->wr - s->rd; info[ns].pl = stream_played(s, s->on ? s->on->played : 0);
    }
    spin_unlock_irqrestore(&mx, f);
    kprintf("  frames mixed %llu, played %llu, interrupts %llu, xruns %llu, clipped samples %llu, capture overflows %llu\n",
            mx_, pl, ir, xr, cl, co);
    for (int i = 0; i < ns; i++) {
        if (info[i].tone) kprintf("  stream %d: tone\n", i);
        else kprintf("  stream %d: %s %u Hz %u ch %u-bit, volume %04x/%04x, %llu bytes queued, %llu played, %u xruns\n", i,
                     info[i].dir ? "in " : "out", info[i].rate, info[i].ch, info[i].bits, info[i].vol & 0xFFFF, info[i].vol >> 16,
                     info[i].q, info[i].pl, info[i].under);
    }
    if (d->describe) d->describe(d, "", out_line, NULL);
}

static void sound_cmd(const char *args)
{
    audio_dev_t *d = dev_hold(AUDIO_OUT);
    if (!d) { kprintf("sound: out of memory\n"); return; }
    sound_do(d, skip(args ? args : ""));
    dev_put(d);
}

static int audio_init(void)
{
    kevent_init(&wake, 0, 0);
    kevent_init(&gen_ev, 1, 0);
    kapi_shell_command("sound", "sound cards and the mixer (sound widgets | test [Hz [ms]] | vol N | mute | rate R)", sound_cmd);
    return 0;
}
static driver_t audio_driver = { "audio", audio_init, NULL };
KAPI_DRIVER(audio_driver);
