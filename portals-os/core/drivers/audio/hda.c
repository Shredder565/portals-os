/*
 * hda.c - Intel High Definition Audio controllers (PCI class 04:03): every
 * PC since 2004 (ICH6 and later, AMD/NVIDIA chipsets, the HDMI audio
 * function of graphics cards), QEMU's intel-hda / ich9-intel-hda and
 * VirtualBox's "Intel HD Audio".
 *
 *  - Controller reset (GCTL.CRST), then the codecs announce themselves in
 *    STATESTS. Commands go through the CORB ring (command outbound ring
 *    buffer, 256 entries) and responses come back in the RIRB (response
 *    inbound ring); we poll the RIRB write pointer. If the rings do not
 *    answer, the immediate command registers (ICOI/ICII/ICIS) are used.
 *    Unsolicited responses are skipped (jack sense is polled instead).
 *  - Each codec is parsed by hda_codec.c (widget graph, output and input
 *    paths, EAPD ...). The first codec with an analog output is used.
 *  - Playback: the first output stream descriptor, stream tag 1, a ring of
 *    8 periods x 1024 frames (16-bit stereo, 32 KB), described by a buffer
 *    descriptor list (BDL) with an interrupt on completion (IOC) for every
 *    period. Capture: the first input stream descriptor, tag 2, the same
 *    layout. The DMA position comes from LPIB (the DMA position buffer is
 *    enabled too and shown by "sound").
 *  - Interrupts: MSI when the controller has it (irq_register_pci), else
 *    the shared INTx line; the handler clears the stream status bits and
 *    wakes the mixer.
 *  - Formats: 48 kHz (default) or 44.1 kHz, 16-bit stereo, if the
 *    converter supports them (parameter 0x0A).
 *  - Power: the codec goes to D3 when the mixer stops the output (3 s after
 *    the last sound) and back to D0 before it starts.
 *  - Cache coherence: the ring, BDL and command rings are ordinary cached
 *    memory; Intel controllers snoop, but some chipsets set "no snoop", so
 *    everything the CPU writes for the device is flushed with clflush and
 *    everything the device wrote is flushed before it is read.
 * Quirks of real machines: see README.md in this folder.
 */
#include "audio.h"

#define GCAP      0x00
#define GCTL      0x08
#define STATESTS  0x0E
#define INTCTL    0x20
#define INTSTS    0x24
#define CORBLBASE 0x40
#define CORBUBASE 0x44
#define CORBWP    0x48
#define CORBRP    0x4A
#define CORBCTL   0x4C
#define CORBSIZE  0x4E
#define RIRBLBASE 0x50
#define RIRBUBASE 0x54
#define RIRBWP    0x58
#define RINTCNT   0x5A
#define RIRBCTL   0x5C
#define RIRBSTS   0x5D
#define RIRBSIZE  0x5E
#define ICOI      0x60
#define ICII      0x64
#define ICIS      0x68
#define DPLBASE   0x70
#define DPUBASE   0x74
#define SD(i)     (0x80 + 0x20 * (u32)(i))
#define SD_CTL    0x00
#define SD_STS    0x03
#define SD_LPIB   0x04
#define SD_CBL    0x08
#define SD_LVI    0x0C
#define SD_FIFOS  0x10
#define SD_FMT    0x12
#define SD_BDPL   0x18
#define SD_BDPU   0x1C

#define PERIOD_FRAMES 1024
#define NPERIODS      8
#define PERIOD_BYTES  (PERIOD_FRAMES * 4)
#define RING_BYTES    (PERIOD_BYTES * NPERIODS)
#define OUT_TAG       1
#define IN_TAG        2
#define MAX_LOG       1024

typedef struct hda_ctl {
    pci_dev_t *pci;
    volatile u8 *m;
    int iss, oss, bss, nsd, index;
    u32 *corb, *rirb;
    int corb_n, rirb_n;
    u16 corb_wp, rirb_rp;
    int immediate;
    u32 timeouts, unsol;
    kevent_t lock;                  /* one command at a time (a sleeping lock) */
    hda_codec_t *codec[15];
    int ncodec;
    hda_codec_t *cur;
    int osd, isd, out_bidir;
    u32 *obdl, *ibdl;
    volatile u32 *dpbuf;
    u16 ofmt, ifmt;
    int vector, msi;
    int powered;
    audio_dev_t dev;
    pm_dev_t pm;
} hda_ctl_t;

static int n_ctl;

static inline u8  r8(hda_ctl_t *h, u32 o)  { return *(volatile u8 *)(h->m + o); }
static inline u16 r16(hda_ctl_t *h, u32 o) { return *(volatile u16 *)(h->m + o); }
static inline u32 r32(hda_ctl_t *h, u32 o) { return *(volatile u32 *)(h->m + o); }
static inline void w8(hda_ctl_t *h, u32 o, u8 v)   { *(volatile u8 *)(h->m + o) = v; }
static inline void w16(hda_ctl_t *h, u32 o, u16 v) { *(volatile u16 *)(h->m + o) = v; }
static inline void w32(hda_ctl_t *h, u32 o, u32 v) { *(volatile u32 *)(h->m + o) = v; }

static void cflush(const volatile void *p, u64 n)
{
    const u8 *a = (const u8 *)((uintptr_t)p & ~63ull), *e = (const u8 *)p + n;
    for (; a < e; a += 64) __asm__ volatile("clflush (%0)" :: "r"(a) : "memory");
    mb();
}

/* wait until (r32(o) & mask) == want, up to ms; 0 ok */
static int wait32(hda_ctl_t *h, u32 o, u32 mask, u32 want, u64 ms)
{
    u64 t0 = tick_ms();
    while ((r32(h, o) & mask) != want) { if (tick_ms() - t0 > ms) return -1; udelay(10); }
    return 0;
}
static int wait16(hda_ctl_t *h, u32 o, u16 mask, u16 want, u64 ms)
{
    u64 t0 = tick_ms();
    while ((r16(h, o) & mask) != want) { if (tick_ms() - t0 > ms) return -1; udelay(10); }
    return 0;
}
static int wait8(hda_ctl_t *h, u32 o, u8 mask, u8 want, u64 ms)
{
    u64 t0 = tick_ms();
    while ((r8(h, o) & mask) != want) { if (tick_ms() - t0 > ms) return -1; udelay(10); }
    return 0;
}

/* ---- codec commands ------------------------------------------------------------- */
static u32 icmd(hda_ctl_t *h, u32 cmd)
{
    u64 t0 = tick_ms();
    while (r16(h, ICIS) & 1) { if (tick_ms() - t0 > 50) break; udelay(5); }
    w16(h, ICIS, 2);                                        /* clear "result valid" */
    w32(h, ICOI, cmd);
    w16(h, ICIS, 1);                                        /* busy: send */
    t0 = tick_ms();
    while ((r16(h, ICIS) & 3) != 2) {
        if (tick_ms() - t0 > 100) { h->timeouts++; return ~0u; }
        udelay(5);
    }
    return r32(h, ICII);
}

static u32 corb_cmd(hda_ctl_t *h, u32 cmd)
{
    u16 wp = (u16)((h->corb_wp + 1) % h->corb_n);
    h->corb[wp] = cmd;
    cflush(&h->corb[wp], 4);
    w16(h, CORBWP, wp);
    h->corb_wp = wp;
    u64 t0 = tick_ms();
    for (;;) {
        u16 rwp = r16(h, RIRBWP) & (u16)(h->rirb_n - 1);
        while (h->rirb_rp != rwp) {
            h->rirb_rp = (u16)((h->rirb_rp + 1) % h->rirb_n);
            volatile u32 *e = &h->rirb[2 * h->rirb_rp];
            cflush(e, 8);
            u32 resp = e[0], ex = e[1];
            if (ex & 0x10) { h->unsol++; continue; }       /* unsolicited: not used */
            w8(h, RIRBSTS, 5);
            return resp;
        }
        if (tick_ms() - t0 > 100) break;
        udelay(5);
    }
    w8(h, RIRBSTS, 5);
    if (++h->timeouts >= 3) {
        klog("hda", "hda%d: no answer through the CORB/RIRB, using immediate commands\n", h->index);
        h->immediate = 1;
    }
    return ~0u;
}

static u32 hda_send(void *ctx, u32 cmd)
{
    hda_ctl_t *h = ctx;
    kevent_wait(&h->lock, KWAIT_INFINITE);
    u32 r = h->immediate ? icmd(h, cmd) : corb_cmd(h, cmd);
    if (r == ~0u && h->immediate && h->corb) r = icmd(h, cmd);  /* retry once */
    kevent_set(&h->lock);
    return r;
}

static int rings_init(hda_ctl_t *h)
{
    u64 page = h->corb ? (u64)(uintptr_t)h->corb : page_alloc(1);   /* (there already: after S3) */
    if (!page) return -1;
    memset((void *)(uintptr_t)page, 0, PAGE_SIZE);
    h->corb = (u32 *)(uintptr_t)page;
    h->rirb = (u32 *)(uintptr_t)(page + 2048);
    w8(h, CORBCTL, 0);
    w8(h, RIRBCTL, 0);
    wait8(h, CORBCTL, 2, 0, 10);
    wait8(h, RIRBCTL, 2, 0, 10);
    u8 cs = r8(h, CORBSIZE), rs = r8(h, RIRBSIZE);
    int csel = (cs & 0x40) ? 2 : (cs & 0x20) ? 1 : 0, rsel = (rs & 0x40) ? 2 : (rs & 0x20) ? 1 : 0;
    h->corb_n = csel == 2 ? 256 : csel == 1 ? 16 : 2;
    h->rirb_n = rsel == 2 ? 256 : rsel == 1 ? 16 : 2;
    w32(h, CORBLBASE, (u32)page); w32(h, CORBUBASE, (u32)(page >> 32));
    w8(h, CORBSIZE, (u8)((cs & 0xF0) | csel));
    w16(h, CORBRP, 0x8000);                                 /* reset the read pointer */
    wait16(h, CORBRP, 0x8000, 0x8000, 5);                  /* (QEMU and some chips clear it at once) */
    w16(h, CORBRP, 0);
    wait16(h, CORBRP, 0x8000, 0, 5);
    w16(h, CORBWP, 0);
    h->corb_wp = 0;
    w32(h, RIRBLBASE, (u32)(page + 2048)); w32(h, RIRBUBASE, (u32)((page + 2048) >> 32));
    w8(h, RIRBSIZE, (u8)((rs & 0xF0) | rsel));
    w16(h, RIRBWP, 0x8000);                                 /* reset the write pointer */
    w16(h, RINTCNT, 1);
    h->rirb_rp = 0;
    /* DMA on + "response interrupt": we poll, and the interrupt never reaches
     * the CPU (INTCTL.CIE stays off), but some controllers (QEMU's among them)
     * stop after RINTCNT responses until RIRBSTS.RINTFL is set and cleared. */
    w8(h, RIRBCTL, 3);
    w8(h, CORBCTL, 2);
    if (wait8(h, CORBCTL, 2, 2, 10)) { h->immediate = 1; klog("hda", "hda%d: CORB does not start; immediate commands\n", h->index); }
    return 0;
}

/* ---- streams ---------------------------------------------------------------------- */
static void sd_stop(hda_ctl_t *h, int sd)
{
    w32(h, SD(sd) + SD_CTL, r32(h, SD(sd) + SD_CTL) & 0x00FFFFFDu);     /* RUN off (keep STS untouched) */
    wait8(h, SD(sd) + SD_CTL, 2, 0, 20);
    w8(h, SD(sd) + SD_STS, 0x1C);
}

static void sd_program(hda_ctl_t *h, int sd, int tag, u32 *bdl, s16 *ring, u16 fmt, int bidir_out)
{
    u32 o = SD(sd);
    sd_stop(h, sd);
    w8(h, o + SD_CTL, r8(h, o + SD_CTL) | 1);               /* stream reset */
    wait8(h, o + SD_CTL, 1, 1, 20);
    udelay(10);
    w8(h, o + SD_CTL, r8(h, o + SD_CTL) & ~1);
    wait8(h, o + SD_CTL, 1, 0, 20);
    u64 rp = virt_to_phys(ring), bp = virt_to_phys(bdl);
    for (int i = 0; i < NPERIODS; i++) {
        u64 a = rp + (u64)i * PERIOD_BYTES;
        bdl[4 * i] = (u32)a; bdl[4 * i + 1] = (u32)(a >> 32);
        bdl[4 * i + 2] = PERIOD_BYTES;
        bdl[4 * i + 3] = 1;                                 /* interrupt on completion */
    }
    cflush(bdl, NPERIODS * 16);
    w32(h, o + SD_BDPL, (u32)bp); w32(h, o + SD_BDPU, (u32)(bp >> 32));
    w32(h, o + SD_CBL, RING_BYTES);
    w16(h, o + SD_LVI, NPERIODS - 1);
    w16(h, o + SD_FMT, fmt);
    u32 ctl = r32(h, o + SD_CTL) & 0x0000FF00u;
    ctl |= (u32)tag << 20 | 4 /* IOCE */ | (bidir_out ? 1u << 19 : 0);
    w32(h, o + SD_CTL, ctl);
    w8(h, o + SD_STS, 0x1C);
}

static int hda_start(audio_dev_t *d, int dir)
{
    hda_ctl_t *h = d->priv;
    hda_codec_t *c = h->cur;
    if (!h->powered) {                                      /* back from D3: power up and route again */
        int m = c->muted;
        hda_codec_setup(c);
        if (m) hda_codec_mute(c, 1);
        h->powered = 1;
    }
    if (dir == 0) {
        h->ofmt = hda_fmt_word(d->rate, 16, 2);
        hda_codec_stream(c, 0, OUT_TAG, h->ofmt);
        sd_program(h, h->osd, OUT_TAG, h->obdl, d->ring, h->ofmt, h->out_bidir);
        w32(h, INTCTL, r32(h, INTCTL) | 1u << 31 | 1u << h->osd);
        w32(h, SD(h->osd) + SD_CTL, (r32(h, SD(h->osd) + SD_CTL) & 0x00FFFFFFu) | 2);
    } else {
        h->ifmt = hda_fmt_word(d->rate, 16, 2);
        hda_codec_stream(c, 1, IN_TAG, h->ifmt);
        sd_program(h, h->isd, IN_TAG, h->ibdl, d->in_ring, h->ifmt, 0);
        w32(h, INTCTL, r32(h, INTCTL) | 1u << 31 | 1u << h->isd);
        w32(h, SD(h->isd) + SD_CTL, (r32(h, SD(h->isd) + SD_CTL) & 0x00FFFFFFu) | 2);
    }
    return 0;
}

static void hda_stop(audio_dev_t *d, int dir)
{
    hda_ctl_t *h = d->priv;
    int sd = dir ? h->isd : h->osd;
    w32(h, INTCTL, r32(h, INTCTL) & ~(1u << sd));
    sd_stop(h, sd);
    hda_codec_stream(h->cur, dir, 0, 0);
    if (!d->running[!dir]) {
        hda_codec_power(h->cur, 3);                         /* nothing runs: codec to D3 */
        h->powered = 0;
    }
}

static u32 hda_pos(audio_dev_t *d, int dir)
{
    hda_ctl_t *h = d->priv;
    u32 lpib = r32(h, SD(dir ? h->isd : h->osd) + SD_LPIB);
    if (lpib >= RING_BYTES) lpib = 0;
    return lpib / 4;
}

static int hda_set_rate(audio_dev_t *d, u32 rate)
{
    hda_ctl_t *h = d->priv;
    u32 bit = rate == 44100 ? AUDIO_RATE_44100 : rate == 48000 ? AUDIO_RATE_48000 : 0;
    if (!(d->rates & bit)) return -1;
    (void)h;
    d->rate = rate;
    return 0;
}

static void hda_mute(audio_dev_t *d, int mute) { hda_ctl_t *h = d->priv; hda_codec_mute(h->cur, mute); }

static void hda_poll(audio_dev_t *d)
{
    hda_ctl_t *h = d->priv;
    if (!h->powered) return;
    if (hda_codec_jack_poll(h->cur)) {
        for (int i = 0; i < h->cur->nout; i++)
            if (h->cur->out[i].dev == HDA_DEV_HP && h->cur->out[i].sense)
                klog("sound", "%s: headphones %s\n", d->name, h->cur->out[i].present ? "plugged in: speakers off" : "unplugged: speakers on");
    }
}

static void hda_irq(int vector, void *ctx)
{
    (void)vector;
    hda_ctl_t *h = ctx;
    u32 s = r32(h, INTSTS);
    if (!s || s == ~0u) return;
    for (int i = 0; i < h->nsd && i < 30; i++)
        if (s & (1u << i)) w8(h, SD(i) + SD_STS, r8(h, SD(i) + SD_STS));
    if (s & (1u << 30)) { w8(h, RIRBSTS, 5); w16(h, STATESTS, r16(h, STATESTS)); }
    audio_dev_irq(&h->dev);
}

/* ---- shell ------------------------------------------------------------------------------ */
static void hda_describe(audio_dev_t *d, const char *what, void (*out)(void *, const char *), void *ctx)
{
    hda_ctl_t *h = d->priv;
    char l[160];
    if (what[0] == 'w') { for (int i = 0; i < h->ncodec; i++) hda_codec_describe(h->codec[i], out, ctx); return; }
    if (what[0] == 'd') {
        for (int i = 0; i < h->ncodec; i++) {
            hda_codec_t *c = h->codec[i];
            fmt_snprintf(l, sizeof l, "# codec %d %s: %d verbs (command response)", c->cad, c->name, c->nlog);
            out(ctx, l);
            for (int k = 0; k < c->nlog; k++) {
                fmt_snprintf(l, sizeof l, "VERB %08x %08x", c->log[2 * k], c->log[2 * k + 1]);
                out(ctx, l);
            }
        }
        return;
    }
    if (what[0] == 'g') {
        const char *a = what + 4;
        while (*a == ' ') a++;
        u32 m = 0;
        int hex = a[0] == '0' && (a[1] == 'x' || a[1] == 'X');
        if (hex) a += 2;
        for (; *a; a++) {
            u32 v = *a >= '0' && *a <= '9' ? (u32)(*a - '0') : *a >= 'a' && *a <= 'f' ? (u32)(*a - 'a' + 10) : *a >= 'A' && *a <= 'F' ? (u32)(*a - 'A' + 10) : 99;
            if (v > 15 || (!hex && v > 9)) break;
            m = m * (hex ? 16 : 10) + v;
        }
        hda_codec_gpio(h->cur, m);
        fmt_snprintf(l, sizeof l, "%s: GPIO mask %x (codec has %d GPIOs)", d->name, h->cur->gpio_mask, h->cur->gpio_count);
        out(ctx, l);
        return;
    }
    pci_dev_t *p = h->pci;
    fmt_snprintf(l, sizeof l, "  %s: PCI %02x:%02x.%x %04x:%04x, HDA %d.%d, %d in / %d out / %d bidir streams, %s, %s commands%s",
                 d->name, p->bus, p->dev, p->fn, p->vendor_id, p->device_id, r8(h, 3), r8(h, 2), h->iss, h->oss, h->bss,
                 h->msi ? "MSI" : "INTx", h->immediate ? "immediate" : "CORB/RIRB", h->powered ? ", codec D0" : ", codec D3");
    out(ctx, l);
    fmt_snprintf(l, sizeof l, "  stream %d (out, tag %d, fmt %04x) LPIB %u DMA position %u; stream %d (in) LPIB %u; verb timeouts %u",
                 h->osd, OUT_TAG, h->ofmt, r32(h, SD(h->osd) + SD_LPIB), h->dpbuf ? h->dpbuf[2 * h->osd] : 0,
                 h->isd, h->isd >= 0 ? r32(h, SD(h->isd) + SD_LPIB) : 0, h->timeouts);
    out(ctx, l);
    for (int i = 0; i < h->ncodec; i++) {
        hda_codec_t *c = h->codec[i];
        int k = fmt_snprintf(l, sizeof l, "  codec %d: %s%s, %d outputs:", c->cad, c->name, c == h->cur ? " (in use)" : "", c->nout);
        for (int j = 0; j < c->nout && k < (int)sizeof l - 40; j++)
            k += fmt_snprintf(l + k, sizeof l - (size_t)k, " %s%s", hda_dev_name(c->out[j].dev), c->out[j].enabled ? "" : "(off)");
        if (c->nin) fmt_snprintf(l + k, sizeof l - (size_t)k, "; input: %s", hda_dev_name(c->in[0].dev));
        out(ctx, l);
    }
}

/* ---- probe ------------------------------------------------------------------------------- */
/* Stop everything, reset the controller; the codecs that answer, as a bit mask (< 0: it is stuck). */
static int hda_reset(hda_ctl_t *h)
{
    w32(h, INTCTL, 0);
    for (int i = 0; i < h->nsd; i++) w32(h, SD(i) + SD_CTL, r32(h, SD(i) + SD_CTL) & 0x00FFFFFDu);
    w8(h, CORBCTL, 0); w8(h, RIRBCTL, 0);
    w32(h, GCTL, r32(h, GCTL) & ~1u);
    if (wait32(h, GCTL, 1, 0, 100)) klog("hda", "hda%d: reset did not assert\n", h->index);
    udelay(200);
    w32(h, GCTL, r32(h, GCTL) | 1);
    if (wait32(h, GCTL, 1, 1, 100)) return -1;
    u16 st = 0;
    for (int i = 0; i < 50 && !(st = r16(h, STATESTS) & 0x7FFF); i++) sleep_ms(2);   /* codecs need 521 us */
    w16(h, STATESTS, st);
    return st;
}

/* S3 (kapi.h): what plays is stopped; the mixer sees that and starts it
 * again after waking (hda_start routes and powers the codec anew). */
static int hda_pm_suspend(void *ctx)
{
    hda_ctl_t *h = ctx;
    for (int dir = 0; h->cur && dir < 2; dir++) if (h->dev.running[dir]) { hda_stop(&h->dev, dir); h->dev.running[dir] = 0; }
    w32(h, INTCTL, 0);
    w8(h, CORBCTL, 0); w8(h, RIRBCTL, 0);
    return 0;
}
static int hda_pm_resume(void *ctx)
{
    hda_ctl_t *h = ctx;
    if (h->pci->vendor_id == 0x8086) pci_write8(h->pci, 0x44, pci_read8(h->pci, 0x44) & ~7);
    int st = hda_reset(h);
    if (st < 0 || (h->cur && !(st & (1 << h->cur->cad)))) return -1;
    h->immediate = 0; h->timeouts = 0;
    if (rings_init(h)) return -1;
    if (h->dpbuf) { u64 dp = (u64)(uintptr_t)h->dpbuf; w32(h, DPUBASE, (u32)(dp >> 32)); w32(h, DPLBASE, (u32)dp | 1); }
    h->powered = 0;
    w32(h, INTCTL, 1u << 31);
    return 0;
}

static int hda_probe(pci_dev_t *p)
{
    if (p->class_code != 0x04 || p->subclass != 0x03) return -1;
    if (p->bar_flags[0] & PCI_BAR_IO) return -1;
    hda_ctl_t *h = kzalloc(sizeof *h);
    if (!h) return -1;
    h->pci = p;
    h->index = n_ctl;
    pci_enable(p, 1);
    h->m = pci_map_regs(p, 0);
    if (!h->m) { kfree(h); return -1; }
    kevent_init(&h->lock, 0, 1);
    if (p->vendor_id == 0x8086) pci_write8(p, 0x44, pci_read8(p, 0x44) & ~7);   /* TCSEL: traffic class 0 */
    u16 gcap = r16(h, GCAP);
    h->iss = (gcap >> 8) & 15; h->oss = (gcap >> 12) & 15; h->bss = (gcap >> 3) & 31;
    h->nsd = h->iss + h->oss + h->bss;
    if (!h->oss && !h->bss) { klog("hda", "controller %04x:%04x has no output streams\n", p->vendor_id, p->device_id); kfree(h); return -1; }
    /* stop everything the firmware may have left running, then reset */
    int st = hda_reset(h);
    if (st < 0) { klog("hda", "hda%d: controller does not leave reset\n", n_ctl); kfree(h); return -1; }
    if (rings_init(h)) { kfree(h); return -1; }
    u64 dp = page_alloc(1);
    if (dp) { h->dpbuf = (volatile u32 *)(uintptr_t)dp; w32(h, DPUBASE, (u32)(dp >> 32)); w32(h, DPLBASE, (u32)dp | 1); }
    for (int cad = 0; cad < 15; cad++) {
        if (!(st & (1u << cad))) continue;
        hda_codec_t *c = kzalloc(sizeof *c);
        if (!c) break;
        c->verb = hda_send; c->ctx = h; c->cad = cad;
        c->log = kmalloc(MAX_LOG * 8); c->maxlog = c->log ? MAX_LOG : 0;
        if (hda_codec_parse(c) != 0) {
            klog("hda", "hda%d: codec %d: not an audio codec (%08x)\n", n_ctl, cad, c->vendor);
            kfree(c->log); kfree(c);
            continue;
        }
        c->maxlog = c->nlog;                                /* keep only the parse in the log */
        h->codec[h->ncodec++] = c;
        klog("hda", "hda%d: codec %d: %s, %d outputs, %d inputs\n", n_ctl, cad, c->name, c->nout, c->nin);
        if (!h->cur && c->nout) h->cur = c;
    }
    p->driver_data = h;
    n_ctl++;
    fmt_snprintf(h->dev.name, sizeof h->dev.name, "hda%d", h->index);
    h->pm = (pm_dev_t){ .name = h->dev.name, .pci = p, .order = PM_AUDIO, .suspend = hda_pm_suspend, .resume = hda_pm_resume, .ctx = h };
    pm_register(&h->pm);
    if (!h->cur) { klog("hda", "hda%d: no codec with an analog output (HDMI only?)\n", h->index); return 0; }
    hda_codec_t *c = h->cur;
    hda_codec_setup(c);
    h->powered = 1;
    /* converter rates: what the DAC (and ADC) of the chosen paths can do */
    u32 pcm = c->w[c->out[0].conv].pcm;
    audio_dev_t *d = &h->dev;
    fmt_snprintf(d->name, sizeof d->name, "hda%d", h->index);
    fmt_snprintf(d->desc, sizeof d->desc, "%s (HD Audio)", c->name);
    d->rates = (hda_rate_ok(pcm, 44100) ? AUDIO_RATE_44100 : 0) | (hda_rate_ok(pcm, 48000) ? AUDIO_RATE_48000 : 0);
    if (!d->rates) d->rates = AUDIO_RATE_48000;            /* every HDA codec must do 48 kHz */
    d->rate = (d->rates & AUDIO_RATE_48000) ? 48000 : 44100;
    d->period_frames = PERIOD_FRAMES;
    d->ring_frames = PERIOD_FRAMES * NPERIODS;
    u64 ring = page_alloc(RING_BYTES / PAGE_SIZE), bdl = page_alloc(1);
    if (!ring || !bdl) return 0;
    d->ring = (s16 *)(uintptr_t)ring;
    h->obdl = (u32 *)(uintptr_t)bdl;
    h->ibdl = (u32 *)(uintptr_t)(bdl + 2048);
    if (h->oss) { h->osd = h->iss; h->out_bidir = 0; }
    else { h->osd = h->iss + h->oss; h->out_bidir = 1; }
    h->isd = -1;
    if (h->iss && c->nin) {
        u64 iring = page_alloc(RING_BYTES / PAGE_SIZE);
        if (iring) { h->isd = 0; d->in_ring = (s16 *)(uintptr_t)iring; d->in_ring_frames = PERIOD_FRAMES * NPERIODS; }
    }
    d->start = hda_start; d->stop = hda_stop; d->hw_pos = hda_pos; d->set_rate = hda_set_rate;
    d->set_mute = hda_mute; d->poll = hda_poll; d->describe = hda_describe;
    d->priv = h;
    h->msi = pci_find_cap(p, 0x05) != 0;
    h->vector = irq_register_pci(p, hda_irq, h);
    if (h->vector < 0) klog("hda", "%s: no interrupt; the mixer polls\n", d->name);
    w32(h, INTCTL, 1u << 31);
    audio_register(d);
    return 0;
}

static driver_t hda_driver = { "hda", NULL, hda_probe };
KAPI_DRIVER(hda_driver);
