/*
 * uac.c - USB sound: headsets, microphones, speakers and DACs that follow the
 * USB Audio Class 1.0 or 2.0 (their descriptors and the arithmetic:
 * uac_desc.c). Each device becomes one or two devices of the kernel mixer
 * (drivers/audio: one that plays, one that records - their clocks may differ).
 *
 * Playing: the mixer fills a ring of 16-bit stereo at the device's rate, about
 * 150 ms ahead of what was heard. For every packet the controller asks for,
 * the next frames go from the ring into the device's own format. How many
 * frames: the nominal rate for synchronous and adaptive devices; an asynchronous
 * one runs on its own crystal and says on its feedback endpoint how many
 * samples it wants per (micro)frame - we follow it. The position the mixer sees
 * is what has been sent.
 * Recording: whatever number of frames each packet brings goes into the ring.
 *
 * The setting of an interface is chosen for 48 kHz (else 44.1, 32, 16 ...),
 * stereo, 16 bits if there is a choice. The device's own volume is set to 0 dB
 * (or the closest it has) once; loudness is the mixer's master volume, mute
 * also uses the device's mute control.
 *
 * Not here: implicit feedback (such a device gets the nominal rate), more than
 * two channels (the rest are silent), compressed formats, MIDI, the volume keys
 * of headsets.
 */
#include "usb.h"
#include "uac_desc.h"

#define PERIOD   1024
#define PERIODS  8
#define RING     (PERIOD * PERIODS)

typedef struct uac_dev uac_dev;
typedef struct uac_stream {
    audio_dev_t ad;                     /* first: the mixer's device */
    uac_dev *u;
    const uac_alt *a;
    uac_path path;
    usb_ep ep, fb;
    usb_iso_client c, fc;
    s16 *ring;
    u32 nominal;
    volatile u32 step;                  /* frames per packet, 16.16 */
    u32 acc, rd;                        /* fraction left over; next frame of the ring to send */
    volatile u32 pos;                   /* frames sent / recorded, modulo the ring */
    u32 since;                          /* ... since the mixer was last woken */
    u8 part[128]; int npart;            /* recording: a frame cut in two by a packet's end */
    u32 lost, fb_ok, fb_bad;
    int in, listed, open;
    s16 vol_min, vol_max;
} uac_stream;

struct uac_dev {
    usb_dev *d;
    uac_func f;
    uac_stream s[2];                    /* playing, recording */
};

#define HS(u) ((u)->d->speed >= USB_SPEED_HIGH)

/* ---- packets (interrupt context) ------------------------------------------------------- */
static int out_fill(void *ctx, u8 *buf, int max)
{
    uac_stream *s = ctx;
    const uac_alt *a = s->a;
    int fsz = a->channels * a->slot, n = uac_next(&s->acc, s->step), done = 0;
    if (n * fsz > max) n = max / fsz;
    while (done < n) {
        int k = n - done, left = (int)(RING - s->rd);
        if (k > left) k = left;
        uac_pack(a, s->ring + 2 * s->rd, k, buf + done * fsz);
        done += k;
        s->rd = (s->rd + (u32)k) % RING;
    }
    return n * fsz;
}
static void advance(uac_stream *s, u32 n)
{
    s->pos = (s->pos + n) % RING;
    s->since += n;
    if (s->since >= PERIOD) { s->since -= PERIOD; if (s->since >= PERIOD) s->since = 0; audio_dev_irq(&s->ad); }
}
static void out_done(void *ctx, const u8 *data, int len)
{
    (void)data;
    uac_stream *s = ctx;
    if (len < 0) { s->lost++; len = (int)(s->step >> 16) * s->a->channels * s->a->slot; }       /* time went on all the same */
    advance(s, (u32)(len / (s->a->channels * s->a->slot)));
}
static void in_frames(uac_stream *s, const u8 *data, int n)
{
    while (n > 0) {
        int k = (int)(RING - s->pos);
        if (k > n) k = n;
        uac_unpack(s->a, data, k, s->ring + 2 * s->pos);
        data += k * s->a->channels * s->a->slot;
        n -= k;
        advance(s, (u32)k);
    }
}
static void in_done(void *ctx, const u8 *data, int len)
{
    uac_stream *s = ctx;
    int fsz = s->a->channels * s->a->slot;
    if (len < 0) {                                                                 /* a lost packet is a short silence, not a jump */
        s->lost++;
        s->npart = 0;
        for (int n = uac_next(&s->acc, s->nominal); n > 0; ) {
            int k = (int)(RING - s->pos);
            if (k > n) k = n;
            memset(s->ring + 2 * s->pos, 0, (u64)k * 4);
            n -= k;
            advance(s, (u32)k);
        }
        return;
    }
    if (s->npart) {
        int k = fsz - s->npart;
        if (k > len) k = len;
        memcpy(s->part + s->npart, data, (u64)k);
        s->npart += k; data += k; len -= k;
        if (s->npart < fsz) return;
        in_frames(s, s->part, 1);
        s->npart = 0;
    }
    in_frames(s, data, len / fsz);
    s->npart = len % fsz;
    memcpy(s->part, data + len - s->npart, (u64)s->npart);
}
static void fb_done(void *ctx, const u8 *data, int len)
{
    uac_stream *s = ctx;
    if (len < 3) return;                                                           /* nothing new */
    u32 v = uac_feedback(data, len, HS(s->u), s->a->interval, s->nominal);
    if (v) { s->step = v; s->fb_ok++; } else s->fb_bad++;
}

/* ---- the controls ------------------------------------------------------------------------ */
static int ctl_get(uac_dev *u, u8 req, u16 value, u8 unit, void *buf, u16 len)
{
    return usb_control(u->d, 0xA1, req, value, (u16)(unit << 8 | u->f.ac_if), buf, len);
}
static int ctl_set(uac_dev *u, u16 value, u8 unit, void *buf, u16 len)
{
    return usb_control(u->d, 0x21, 1 /* SET_CUR / CUR */, value, (u16)(unit << 8 | u->f.ac_if), buf, len);
}
static void set_mute(uac_stream *s, int on)
{
    u8 b = on != 0;
    for (int i = 0; i < s->path.nfu; i++)
        for (int ch = 0; ch < 8; ch++) if ((s->path.fu[i].mute >> ch) & 1) ctl_set(s->u, (u16)(1 << 8 | ch), s->path.fu[i].id, &b, 1);
}
/* the volume controls on the way: 0 dB, or as close as they get */
static void set_volume(uac_stream *s)
{
    uac_dev *u = s->u;
    for (int i = 0; i < s->path.nfu; i++)
        for (int ch = 0; ch < 8; ch++) {
            if (!((s->path.fu[i].vol >> ch) & 1)) continue;
            u8 b[8];
            s16 lo, hi;
            u16 cs = (u16)(2 << 8 | ch);
            if (u->f.ver == 1) {
                if (ctl_get(u, 0x82, cs, s->path.fu[i].id, b, 2) < 2) continue;    /* GET_MIN, GET_MAX */
                lo = (s16)le16(b);
                if (ctl_get(u, 0x83, cs, s->path.fu[i].id, b, 2) < 2) continue;
                hi = (s16)le16(b);
            } else {
                if (ctl_get(u, 2, cs, s->path.fu[i].id, b, 8) < 8) continue;       /* RANGE: count, min, max, res */
                lo = (s16)le16(b + 2); hi = (s16)le16(b + 4);
            }
            if (hi <= lo) continue;
            s16 v = hi < 0 ? hi : lo > 0 ? lo : 0;
            s->vol_min = lo; s->vol_max = hi;
            b[0] = (u8)v; b[1] = (u8)((u16)v >> 8);
            ctl_set(u, cs, s->path.fu[i].id, b, 2);
        }
}
static int set_rate(uac_stream *s, u32 rate)                                       /* the setting is selected already for UAC1 */
{
    uac_dev *u = s->u;
    u8 b[4] = { (u8)rate, (u8)(rate >> 8), (u8)(rate >> 16), (u8)(rate >> 24) };
    if (u->f.ver == 1) {
        if (!s->a->freq_ctl) return 0;
        usb_control(u->d, 0x22, 1, 0x0100, s->a->ep, b, 3);                        /* some devices with one rate refuse; the descriptor said it can */
        return 0;
    }
    if (!s->path.clock) return 0;
    if (s->path.clock_sel) { u8 pin = s->path.clock_pin; ctl_set(u, 1 << 8, s->path.clock_sel, &pin, 1); }
    int r = ctl_set(u, 0x0100, s->path.clock, b, 4);
    u8 cur[4] = { 0 };
    if (ctl_get(u, 1, 0x0100, s->path.clock, cur, 4) == 4) { u32 is = (u32)cur[0] | (u32)cur[1] << 8 | (u32)cur[2] << 16 | (u32)cur[3] << 24; if (is == rate) return 0; if (is) return -1; }
    return r < 0 ? -1 : 0;
}

/* ---- the mixer's side (its thread) ---------------------------------------------------------- */
static void s_stop(audio_dev_t *ad, int dir)
{
    (void)dir;
    uac_stream *s = ad->priv;
    if (!s->open) return;
    if (s->fb.dev) usb_iso_close(&s->fb);
    usb_iso_close(&s->ep);
    s->open = 0;
    if (!s->u->d->gone) usb_set_interface(s->u->d, s->a->iface, 0);                /* no bandwidth, the device may sleep */
}
static int s_start(audio_dev_t *ad, int dir)
{
    (void)dir;
    uac_stream *s = ad->priv;
    uac_dev *u = s->u;
    usb_dev *d = u->d;
    if (d->gone || s->open) return -1;
    usb_set_interface(d, s->a->iface, 0);
    if (u->f.ver == 2 && set_rate(s, ad->rate)) { klog("sound", "%s: the clock did not take %u Hz\n", ad->name, ad->rate); return -1; }
    s->nominal = s->step = uac_nominal(ad->rate, HS(u), s->a->interval);
    s->acc = 0; s->rd = 0; s->pos = 0; s->since = 0; s->npart = 0;
    memset(&s->ep, 0, sizeof s->ep);
    memset(&s->fb, 0, sizeof s->fb);
    s->ep.dev = d; s->ep.addr = s->a->ep; s->ep.type = USB_EP_ISOC; s->ep.mps = s->a->mps; s->ep.mult = s->a->mult; s->ep.interval = s->a->interval;
    s->c.fill = out_fill; s->c.done = s->in ? in_done : out_done; s->c.ctx = s;
    int perms = HS(u) ? 8 >> (s->a->interval > 4 ? 3 : s->a->interval - 1) : 1;    /* packets per ms */
    s->open = 1;
    int r = usb_set_interface(d, s->a->iface, s->a->alt);
    if (r >= 0 && u->f.ver == 1) set_rate(s, ad->rate);
    if (r >= 0) r = usb_iso_open(&s->ep, 24 * (perms ? perms : 1), &s->c);         /* 24 ms ahead */
    if (r >= 0 && s->a->fb_ep && !s->in) {
        s->fb.dev = d; s->fb.addr = s->a->fb_ep; s->fb.type = USB_EP_ISOC; s->fb.mps = s->a->fb_mps; s->fb.interval = s->a->fb_interval;
        s->fc.done = fb_done; s->fc.ctx = s;
        if (s->fb.mps < 3 || usb_iso_open(&s->fb, 16, &s->fc) < 0) { s->fb.dev = NULL; klog("sound", "%s: no feedback; nominal rate\n", ad->name); }
    }
    if (r < 0) { s_stop(ad, dir); if (!d->gone) klog("sound", "%s: cannot start (error %d)\n", ad->name, r); return -1; }
    return 0;
}
static u32 s_pos(audio_dev_t *ad, int dir) { (void)dir; return ((uac_stream *)ad->priv)->pos; }
static void s_mute(audio_dev_t *ad, int m) { uac_stream *s = ad->priv; if (!s->in && !s->u->d->gone) set_mute(s, m); }
static u32 pick_rate(uac_stream *s, u32 only);
static int s_rate(audio_dev_t *ad, u32 rate)
{
    uac_stream *s = ad->priv;
    if (!pick_rate(s, rate)) { pick_rate(s, ad->rate); return -1; }
    ad->rate = rate;
    return 0;
}
static void s_describe(audio_dev_t *ad, const char *what, void (*out)(void *, const char *), void *ctx)
{
    uac_stream *s = ad->priv;
    static const char *syn[4] = { "no", "asynchronous", "adaptive", "synchronous" };
    char l[160];
    (void)what;
    fmt_snprintf(l, sizeof l, "  USB device %d, audio class %d.0, interface %d setting %d: %d channel(s), %d-bit in %d bytes, endpoint %02x (%s%s), %d volume unit(s)",
                 s->u->d->id, s->u->f.ver, s->a->iface, s->a->alt, s->a->channels, s->a->bits, s->a->slot, s->a->ep, syn[s->a->sync & 3], s->a->fb_ep ? " with feedback" : "", s->path.nfu);
    out(ctx, l);
    fmt_snprintf(l, sizeof l, "  frames per packet %u.%04u (nominal %u.%04u), feedback %u good, %u ignored, packets lost %u", s->step >> 16, (s->step & 0xFFFF) * 10000 / 65536,
                 s->nominal >> 16, (s->nominal & 0xFFFF) * 10000 / 65536, s->fb_ok, s->fb_bad, s->lost);
    out(ctx, l);
}

/* ---- probe -------------------------------------------------------------------------------------- */
/* The best setting for `only` (0: the best rate there is). Sets s->a, s->path; returns the rate or 0. */
static u32 pick_rate(uac_stream *s, u32 only)
{
    static const u32 pref[] = { 48000, 44100, 96000, 88200, 32000, 24000, 22050, 16000, 192000, 176400, 11025, 8000 };
    uac_dev *u = s->u;
    u8 *range = kmalloc(2 + 12 * 20);
    int best = 0;
    u32 rate = 0;
    if (!range) return 0;
    for (unsigned r = 0; r < sizeof pref / sizeof *pref && !best; r++) {
        if (only && pref[r] != only) continue;
        int clk = -1, ok = 0;
        for (int i = 0; i < u->f.nalt; i++) {
            const uac_alt *a = &u->f.alt[i];
            if (a->in != s->in) continue;
            uac_path p;
            uac_find_path(&u->f, a, &p);
            if (u->f.ver == 1) ok = uac_rate_ok(a, pref[r]);
            else if (p.clock != clk) {
                clk = p.clock;
                int n = clk ? ctl_get(u, 2, 0x0100, p.clock, range, 2 + 12 * 20) : 0;
                ok = n >= 14 ? uac2_range_ok(range, n, pref[r]) : pref[r] == 48000;        /* no range: whatever it runs at */
            }
            int sc = ok ? uac_score(a, pref[r], HS(u)) : 0;
            if (sc > best) { best = sc; s->a = a; s->path = p; rate = pref[r]; }
        }
    }
    kfree(range);
    return rate;
}

static int add_stream(uac_dev *u, int in)
{
    uac_stream *s = &u->s[in];
    usb_dev *d = u->d;
    s->u = u; s->in = in;
    u32 rate = pick_rate(s, 0);
    if (!rate) return -1;
    s->ring = (s16 *)(uintptr_t)page_alloc(RING * 4 / PAGE_SIZE);
    if (!s->ring) return -1;
    audio_dev_t *ad = &s->ad;
    static int nth;
    fmt_snprintf(ad->name, sizeof ad->name, "usb%d%s", in ? nth : ++nth, in ? "in" : "");
    fmt_snprintf(ad->desc, sizeof ad->desc, "%s", d->product[0] ? d->product : "USB Audio Device");
    fmt_snprintf(ad->key, sizeof ad->key, "usb-%04x-%04x-%02x-%s", le16(d->desc + 8), le16(d->desc + 10), u->f.ac_if, d->path);
    for (char *c = ad->key; *c; c++) if (*c == ' ') *c = '-';
    u16 t = s->path.term_type;
    ad->form[in] = t == 0x0302 ? AUDIO_FORM_HEADPHONES : (t >> 8) == 4 ? AUDIO_FORM_HEADSET : in ? AUDIO_FORM_MIC : t == 0x0603 || t == 0x0601 ? AUDIO_FORM_LINE : AUDIO_FORM_SPEAKERS;
    ad->rate = rate;
    if (!in) for (int i = 0; i < 2; i++) {
        uac_stream t2 = { .u = u, .in = 0 };
        u32 r = i ? 48000 : 44100;
        if (pick_rate(&t2, r)) ad->rates |= i ? AUDIO_RATE_48000 : AUDIO_RATE_44100;
    }
    ad->period_frames = PERIOD;
    if (in) { ad->in_ring = s->ring; ad->in_ring_frames = RING; } else { ad->ring = s->ring; ad->ring_frames = RING; }
    ad->start = s_start; ad->stop = s_stop; ad->hw_pos = s_pos; ad->set_mute = s_mute; ad->describe = s_describe;
    ad->set_rate = s_rate;
    ad->priv = s;
    set_volume(s);
    set_mute(s, 0);
    static const char *fn[6] = { "", "speakers", "line", "headphones", "microphone", "headset" };
    klog("usb", "device %d: audio class %d.0 %s (%s), %u Hz, %d channel(s), %d-bit%s\n", d->id, u->f.ver, in ? "recording" : "playback", fn[ad->form[in]], rate,
         s->a->channels, s->a->bits, in ? "" : s->a->sync == 1 ? s->a->fb_ep ? ", asynchronous with feedback" : ", asynchronous without feedback" : s->a->sync == 2 ? ", adaptive" : ", synchronous");
    if (audio_register(ad) < 0) { page_free((u64)(uintptr_t)s->ring, RING * 4 / PAGE_SIZE); s->ring = NULL; return -1; }
    s->listed = 1;
    return 0;
}

static int uac_probe(usb_dev *d, usb_iface *i)
{
    if (i->cls != 1 || i->sub != 1) return -1;
    uac_dev *u = kzalloc(sizeof *u);
    if (!u) return -1;
    u->d = d;
    int n = uac_parse(d->cfg, d->cfg_len, i->num, &u->f);
    int got = 0;
    if (n > 0) for (int in = 0; in < 2; in++) if (add_stream(u, in) == 0) got++;
    if (!got) {
        klog("usb", "device %d: audio interface %d has no stream we can use\n", d->id, i->num);
        kfree(u);
        return -1;
    }
    i->drvdata = u;
    for (int k = 0; k < d->n_ifs; k++)                                             /* its streaming interfaces are ours too */
        for (int a = 0; a < u->f.nalt; a++) if (d->ifs[k].num == u->f.alt[a].iface && !d->ifs[k].drv) d->ifs[k].drv = &usb_uac_class;
    return 0;
}

static void uac_disconnect(usb_dev *d, usb_iface *i)
{
    (void)d;
    uac_dev *u = i->drvdata;
    if (!u) return;                                                                /* (a streaming interface) */
    for (int k = 0; k < 2; k++) {
        uac_stream *s = &u->s[k];
        if (s->listed) audio_unregister(&s->ad);                                   /* stops it, and returns when the mixer has let go */
        if (s->ring) page_free((u64)(uintptr_t)s->ring, RING * 4 / PAGE_SIZE);
    }
    i->drvdata = NULL;
    kfree(u);
}

static void uac_describe(usb_dev *d, usb_iface *i, char *buf, int size)
{
    (void)d;
    uac_dev *u = i->drvdata;
    fmt_snprintf(buf, (size_t)size, "%s", !u ? "audio stream" : u->s[0].listed && u->s[1].listed ? "headset / sound card" : u->s[0].listed ? "speakers / headphones" : "microphone");
}

const usb_class usb_uac_class = { "uac", uac_probe, uac_disconnect, uac_describe };
