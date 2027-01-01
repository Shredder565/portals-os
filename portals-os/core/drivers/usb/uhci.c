/*
 * uhci.c - USB 1.1 host controllers of the UHCI kind (Universal Host
 * Controller Interface, Intel and VIA): the low/full-speed companions of
 * Intel's EHCI (ICH2..ICH10) and VIA chipsets; QEMU "-device piix3-usb-uhci"
 * and "ich9-usb-uhci1..6".
 *
 * Set-up: hand the controller over from the firmware (LEGSUP in PCI config
 * space: SMIs and the keyboard emulation off, PIRQ on), global + controller
 * reset, a frame list of 1024 entries, run. An UHCI controller has I/O
 * registers (BAR 4) and no MSI: its interrupt is the PCI INTx line, usually
 * shared with EHCI and the other companions (the handler checks USBSTS).
 *
 * Schedule: every frame entry points to one of 8 skeleton QHs (skeleton k
 * is reached in frames that are a multiple of 2^k, and leads to skeleton
 * k-1 .. 0), so an interrupt endpoint's QH linked after skeleton k is polled
 * every 2^k ms. Skeleton 0 leads to the control and bulk QHs (one QH per
 * endpoint), visited every frame. A transfer is a chain of TDs, one per
 * packet (depth-first, so a bulk queue moves many packets per frame), hung
 * into the endpoint's QH element pointer; the last TD has IOC. A short IN
 * packet stops the queue (short packet detect): bulk transfers end there,
 * control transfers go on with the status stage. Data toggles are tracked
 * per endpoint in software. The interrupt handler (IOC, error) looks at the
 * chains: synchronous waiters are woken; interrupt-IN TDs call the class
 * driver's callback and are queued again. Waiters also look themselves
 * every 50 ms while they wait.
 *
 * Isochronous endpoints (audio): one TD per frame, up to 32 frames ahead,
 * linked into the frame list in front of the skeleton QHs; the interrupt
 * handler takes back the frames that have passed and queues them again.
 *
 * Root ports: UHCI has no port-change interrupt, so a small kernel thread
 * reads the two port registers every 250 ms (only those; nothing else polls
 * at idle). Low-speed devices get the LS bit in their TDs (the controller
 * sends the PRE packet for those behind a full-speed hub).
 */
#include "usb.h"

#define NSKEL 8
#define CHAIN_PAGES 2                       /* control/bulk endpoint: QH + 255 TDs */
#define BOUNCE 16384

#define USBCMD  0x00
#define USBSTS  0x02
#define USBINTR 0x04
#define FRNUM   0x06
#define FRBASE  0x08
#define SOFMOD  0x0C
#define PORTSC(n) (0x10 + 2 * ((n) - 1))
#define CMD_RS    1u
#define CMD_HCRESET 2u
#define CMD_GRESET 4u
#define CMD_CF    0x40u
#define CMD_MAXP  0x80u
#define STS_INT   1u
#define STS_ERR   2u
#define STS_HSE   8u
#define STS_HCPE  0x10u
#define STS_HALTED 0x20u
#define PS_CCS  1u
#define PS_CSC  2u
#define PS_PE   4u
#define PS_PEC  8u
#define PS_LSDA 0x100u
#define PS_PR   0x200u
#define PS_RWC  (PS_CSC | PS_PEC)

#define LP_T  1u
#define LP_QH 2u
#define LP_VF 4u
#define TD_ACTIVE (1u << 23)
#define TD_STALL  (1u << 22)
#define TD_ERRS   (0x7Eu << 16)             /* stalled, buffer, babble, NAK, CRC/timeout, bitstuff */
#define TD_IOC    (1u << 24)
#define TD_IOS    (1u << 25)
#define TD_LS     (1u << 26)
#define TD_SPD    (1u << 29)
#define PID_SETUP 0x2D
#define PID_IN    0x69
#define PID_OUT   0xE1

typedef struct utd { volatile u32 link, cs, token, buf; u32 len, pad[3]; } utd_t;   /* 32 bytes */
typedef struct uqh { volatile u32 head, elem; u32 pad[6]; } uqh_t;                 /* 32 bytes */

typedef struct uep {
    uqh_t *qh;                              /* the QH, then the TDs (same pages) */
    utd_t *td;
    int ntd, pages;
    usb_ep *uep;
    usb_dev *ud;
    struct uep *next;
    int type, in, level, toggle;
    volatile int busy, done;
    int nt, ctl, code, status_td, fixed;
    u32 actual;
    kevent_t ev;
    usb_intr_cb cb; void *ctx;
    u8 *ibuf; u16 ilen;
    volatile int running;
    int errs;
    u8 *bounce;
    kevent_t lock;
} uep;

#define NFR 32
typedef struct uiso {                       /* an isochronous endpoint: one TD per frame */
    usb_ep *uep;
    const usb_iso_client *c;
    utd_t *td;
    u8 *buf; u32 pages, stride;
    int in, n, fstep, frame[NFR], tail, next;
    struct uiso *more;
} uiso;

typedef struct udev { uep *ep0; uep *eps[32]; u8 *ctl_buf; volatile int users; } udev;

typedef struct uhc {
    usb_hc *hc;
    pci_dev_t *pci;
    u16 io;
    int nports;
    u32 *frames;
    uqh_t *skel[NSKEL], *async;
    uep *eps;
    uiso *iso;
    spinlock_t lock;
} uhc;

static int n_uhci;
static const usb_hc_ops uhci_ops;

static inline u32 phys(const volatile void *p) { return (u32)(u64)p; }
static inline void wmb(void) { __asm__ volatile("sfence" ::: "memory"); }

/* ---- schedule --------------------------------------------------------------- */
static uep *ep_new(uhc *u, usb_dev *ud, usb_ep *e, int pages)
{
    uep *p = kzalloc(sizeof *p);
    u64 pg = page_alloc((size_t)pages);
    if (!p || !pg) { kfree(p); if (pg) page_free(pg, (size_t)pages); return NULL; }
    p->qh = (uqh_t *)pg;
    p->td = (utd_t *)(pg + sizeof(uqh_t));
    p->ntd = (int)((pages * PAGE_SIZE - sizeof(uqh_t)) / sizeof(utd_t));
    p->pages = pages;
    p->qh->head = LP_T; p->qh->elem = LP_T;
    p->uep = e; p->ud = ud; p->type = e->type; p->in = (e->addr & 0x80) != 0;
    kevent_init(&p->ev, 0, 0);
    kmutex_init(&p->lock);
    e->hcpriv = p;
    u64 f = spin_lock_irqsave(&u->lock);
    p->next = u->eps; u->eps = p;
    spin_unlock_irqrestore(&u->lock, f);
    return p;
}

static void qh_link(uhc *u, uep *p)
{
    uqh_t *after = u->async;
    if (p->type == USB_EP_INTR) {
        int fr = usb_intr_frames(p->uep, 1 << (NSKEL - 1));
        p->level = 0;
        while ((1 << (p->level + 1)) <= fr) p->level++;
        after = u->skel[p->level];
    }
    u64 f = spin_lock_irqsave(&u->lock);
    p->qh->head = after->head;
    wmb();
    after->head = phys(p->qh) | LP_QH;
    spin_unlock_irqrestore(&u->lock, f);
}

static void qh_unlink(uhc *u, uep *p)
{
    u64 f = spin_lock_irqsave(&u->lock);
    uqh_t *q = p->type == USB_EP_INTR ? u->skel[p->level] : u->async;
    for (int guard = 0; guard < 4096 && !(q->head & LP_T); guard++) {
        uqh_t *n = (uqh_t *)(u64)(q->head & ~15u);
        if (n == p->qh) { q->head = p->qh->head; break; }
        q = n;
    }
    spin_unlock_irqrestore(&u->lock, f);
    sleep_ms(2);                                            /* the controller is past this frame */
}

static void td_fill(utd_t *t, u32 link, usb_dev *ud, u8 ep, int pid, int toggle, u32 buf, u32 len, u32 flags)
{
    t->link = link; t->buf = buf; t->len = len;
    t->token = ((len ? len - 1 : 0x7FFu) & 0x7FF) << 21 | (u32)(toggle & 1) << 19 | (u32)(ep & 15) << 15 |
               (u32)(ud->hcaddr & 0x7F) << 8 | (u32)pid;
    wmb();
    t->cs = flags | (ud->speed == USB_SPEED_LOW ? TD_LS : 0) | 3u << 27 | TD_ACTIVE;
}

/* Is the chain finished? (lock held) 1 = yes; p->code, p->actual, p->toggle set. */
static int chain_check(uhc *u, uep *p)
{
    (void)u;
    u32 actual = 0;
    for (int i = 0; i < p->nt; i++) {
        utd_t *t = &p->td[i];
        u32 cs = t->cs;
        if (cs & TD_ACTIVE) return 0;
        if (cs & (TD_ERRS & ~(1u << 19))) {                 /* (NAK alone is not an error) */
            p->code = (cs & TD_STALL) ? USB_ESTALL : USB_EIO;
            p->actual = actual;
            p->toggle = 0;
            return 1;
        }
        u32 act = (cs + 1) & 0x7FF;
        if (t->len) actual += act;
        if (!p->ctl) p->toggle = !((t->token >> 19) & 1);
        if (t->len && act < t->len && ((t->token & 0xFF) == PID_IN)) {   /* short packet: the queue stopped here */
            if (!p->ctl) break;
            if (!p->fixed) {                                /* control: go on with the status stage */
                p->fixed = 1;
                p->qh->elem = phys(&p->td[p->status_td]);
                return 0;
            }
            i = p->status_td - 1;
        }
    }
    p->code = 0;
    p->actual = actual;
    return 1;
}

static void intr_recover(void *arg);

/* ---- isochronous (u->lock held) ---- */
static int frame_now(uhc *u) { return inw((u16)(u->io + FRNUM)) & 1023; }
static void iso_put(uhc *u, uiso *s, int k)
{
    int now = frame_now(u), ahead = (s->next - now) & 1023;
    if (ahead < 2 || ahead > 512) s->next = (now + 3) & 1023;
    int f = s->next;
    s->frame[k] = f;
    s->next = (f + s->fstep) & 1023;
    u8 *b = s->buf + (u32)k * s->stride;
    int len = s->in ? s->uep->mps : s->c->fill(s->c->ctx, b, s->uep->mps);
    utd_t *t = &s->td[k];
    td_fill(t, u->frames[f], s->uep->dev, s->uep->addr, s->in ? PID_IN : PID_OUT, 0, phys(b), (u32)(len < 0 ? 0 : len), TD_IOC | TD_IOS);
    t->cs &= ~(3u << 27);                                    /* no retries */
    wmb();
    u->frames[f] = phys(t);
}
static void iso_unlink(uhc *u, uiso *s, int k)
{
    volatile u32 *l = &u->frames[s->frame[k]];
    for (int g = 0; g < 64 && !(*l & (LP_T | LP_QH)); g++) {
        if ((*l & ~15u) == phys(&s->td[k])) { *l = s->td[k].link; return; }
        l = &((utd_t *)(u64)(*l & ~15u))->link;
    }
}
static void iso_scan(uhc *u)
{
    for (uiso *s = u->iso; s; s = s->more)
        for (int g = 0; g < NFR; g++) {
            int k = s->tail, past = (frame_now(u) - s->frame[k]) & 1023;
            if (!past || past > 512) break;
            iso_unlink(u, s, k);
            u32 cs = s->td[k].cs;
            int bad = (cs & (TD_ACTIVE | (TD_ERRS & ~(1u << 19)))) != 0, len = (int)((cs + 1) & 0x7FF);
            if (s->in) s->c->done(s->c->ctx, s->buf + (u32)k * s->stride, bad ? -1 : len > s->uep->mps ? s->uep->mps : len);
            else s->c->done(s->c->ctx, NULL, bad ? -1 : (int)s->td[k].len);
            iso_put(u, s, k);
            s->tail = (k + 1) % s->n;
        }
}

static void scan(uhc *u)
{
    u64 f = spin_lock_irqsave(&u->lock);
    if (u->iso) iso_scan(u);
    for (uep *p = u->eps; p; p = p->next) {
        if (p->busy && !p->done) {
            if (chain_check(u, p)) { p->done = 1; kevent_set(&p->ev); }
        } else if (p->running) {
            if (!chain_check(u, p)) continue;
            if (p->code == 0) {
                p->errs = 0;
                p->cb(p->uep, p->ctx, p->ibuf, (int)p->actual);
                if (p->running) {
                    td_fill(&p->td[0], LP_T, p->ud, p->uep->addr, PID_IN, p->toggle, phys(p->ibuf), p->ilen, TD_IOC);
                    p->qh->elem = phys(&p->td[0]);
                }
            } else {
                p->running = 0;
                p->qh->elem = LP_T;
                p->cb(p->uep, p->ctx, NULL, -1);
                if (!p->ud->gone) usb_defer(intr_recover, p);
            }
        }
    }
    spin_unlock_irqrestore(&u->lock, f);
}

static void uhci_irq(int vec, void *arg)
{
    (void)vec;
    uhc *u = arg;
    u16 st = inw((u16)(u->io + USBSTS));
    if (!(st & 0x1F) || st == 0xFFFF) return;               /* not ours (shared line) */
    outw((u16)(u->io + USBSTS), st & 0x1F);
    if (u->hc) u->hc->irqs++;
    if (st & (STS_INT | STS_ERR)) scan(u);
}

static int uwait(uhc *u, uep *p, u32 ms)
{
    u64 end = tick_ms() + ms;
    while (!p->done) {
        u64 now = tick_ms();
        if (now >= end) return 0;
        u64 left = end - now;
        if (kevent_wait(&p->ev, left < 50 ? left : 50) != 0 && !p->done) scan(u);
    }
    return 1;
}

/* Stop whatever is left of the chain (the queue is idle afterwards). */
static void chain_stop(uep *p)
{
    p->qh->elem = LP_T;
    for (int i = 0; i < p->nt; i++) p->td[i].cs &= ~TD_ACTIVE;
    wmb();
}

static int run_chain(uhc *u, uep *p, u32 timeout)
{
    usb_dev *ud = p->ud;
    udev *d = ud->hcpriv;
    u64 f = spin_lock_irqsave(&u->lock);
    if (ud->gone) { spin_unlock_irqrestore(&u->lock, f); return USB_EGONE; }
    d->users++;
    p->done = 0; p->code = 0; p->actual = 0; p->fixed = 0;
    kevent_reset(&p->ev);
    p->busy = 1;
    wmb();
    p->qh->elem = phys(&p->td[0]);
    spin_unlock_irqrestore(&u->lock, f);
    int ok = uwait(u, p, timeout);
    f = spin_lock_irqsave(&u->lock);
    if (!ok && !p->done && chain_check(u, p)) { p->done = 1; ok = 1; }
    chain_stop(p);
    p->busy = 0;
    int r = !ok ? USB_ETIMEOUT : p->code ? p->code : (int)p->actual;
    if (ud->gone) r = USB_EGONE;
    d->users--;
    spin_unlock_irqrestore(&u->lock, f);
    if (!ok) sleep_ms(2);                                   /* a TD being worked on is written back now */
    return r;
}

static int u_control(usb_dev *ud, const u8 setup[8], void *data, u16 len, u32 timeout)
{
    uhc *u = ud->hc->priv;
    udev *d = ud->hcpriv;
    uep *p = d ? d->ep0 : NULL;
    if (!p || len > PAGE_SIZE) return USB_EIO;
    u32 mps = ud->ep0.mps ? ud->ep0.mps : 8;
    int npk = (int)((len + mps - 1) / mps);
    if (npk + 2 > p->ntd) return USB_EIO;
    int in = setup[0] & 0x80;
    u8 *buf = d->ctl_buf, *sp = (u8 *)p->qh + 16;           /* the setup packet: in the QH's unused half */
    memcpy(sp, setup, 8);
    if (!in && len) memcpy(buf, data, len);
    u32 b = phys(buf);
    int n = 0, tog = 1;
    p->ctl = 1;
    td_fill(&p->td[n], phys(&p->td[n + 1]) | LP_VF, ud, 0, PID_SETUP, 0, phys(sp), 8, 0); p->td[n].len = 0; n++;
    for (u32 o = 0; o < len; o += mps, n++, tog ^= 1) {
        u32 l = len - o < mps ? len - o : mps;
        td_fill(&p->td[n], phys(&p->td[n + 1]) | LP_VF, ud, 0, in ? PID_IN : PID_OUT, tog, b + o, l, in ? TD_SPD : 0);
    }
    p->status_td = n;
    td_fill(&p->td[n], LP_T, ud, 0, len && in ? PID_OUT : PID_IN, 1, 0, 0, TD_IOC);
    p->td[n].len = 0;
    p->nt = n + 1;
    int r = run_chain(u, p, timeout);
    if (r > 0 && in) memcpy(data, buf, (u32)r);
    return r;
}

static int u_bulk(usb_ep *e, void *data, u32 len, u32 timeout)
{
    uep *p = e->hcpriv;
    usb_dev *ud = e->dev;
    uhc *u = ud->hc->priv;
    if (!p || kmutex_lock(&p->lock)) return USB_EIO;
    if (!p->bounce && !(p->bounce = (u8 *)page_alloc(BOUNCE / PAGE_SIZE))) { kmutex_unlock(&p->lock); return USB_ENOMEM; }
    u32 mps = e->mps ? e->mps : 64, chunk = (u32)(p->ntd - 1) * mps;
    if (chunk > BOUNCE) chunk = BOUNCE / mps * mps;
    u32 done = 0;
    int r = 0;
    p->ctl = 0;
    do {
        u32 n = len - done > chunk ? chunk : len - done;
        if (!p->in) memcpy(p->bounce, (u8 *)data + done, n);
        int k = 0, tog = p->toggle;                         /* p->toggle follows what really happened */
        u32 o = 0;
        do {
            u32 l = n - o < mps ? n - o : mps;
            int last = o + l >= n;
            td_fill(&p->td[k], last ? LP_T : phys(&p->td[k + 1]) | LP_VF, ud, e->addr, p->in ? PID_IN : PID_OUT,
                    tog, phys(p->bounce) + o, l, (last ? TD_IOC : 0) | (p->in ? TD_SPD : 0));
            tog ^= 1;
            k++; o += l;
        } while (o < n);
        p->nt = k;
        r = run_chain(u, p, timeout);
        if (r < 0) break;
        if (p->in) memcpy((u8 *)data + done, p->bounce, (u32)r);
        done += (u32)r;
        if ((u32)r < n) break;
    } while (done < len);
    kmutex_unlock(&p->lock);
    return r < 0 ? r : (int)done;
}

static int u_intr_start(usb_ep *e, u16 len, usb_intr_cb cb, void *ctx)
{
    uep *p = e->hcpriv;
    usb_dev *ud = e->dev;
    uhc *u = ud->hc->priv;
    if (!p || !p->in || !len || len > 1023 || p->running) return USB_EIO;
    if (!p->ibuf && !(p->ibuf = (u8 *)page_alloc(1))) return USB_ENOMEM;
    p->ilen = len; p->cb = cb; p->ctx = ctx; p->ctl = 0;
    u64 f = spin_lock_irqsave(&u->lock);
    if (ud->gone) { spin_unlock_irqrestore(&u->lock, f); return USB_EGONE; }
    p->nt = 1;
    td_fill(&p->td[0], LP_T, ud, e->addr, PID_IN, p->toggle, phys(p->ibuf), len, TD_IOC);
    p->running = 1;
    wmb();
    p->qh->elem = phys(&p->td[0]);
    spin_unlock_irqrestore(&u->lock, f);
    return 0;
}

static void intr_recover(void *arg)
{
    uep *p = arg;
    usb_dev *ud = p->ud;
    uhc *u = ud->hc->priv;
    if (ud->gone || ++p->errs > 5) { if (!ud->gone) klog("usb", "device %d: endpoint %02x keeps failing; stopped\n", ud->id, p->uep->addr); return; }
    for (int k = 1; k <= u->nports; k++)                    /* no port interrupt: maybe it was unplugged */
        if (inw((u16)(u->io + PORTSC(k))) & PS_CSC) usb_port_changed(u->hc, k);
    sleep_ms(10 + 40 * (u64)p->errs);                       /* back off: an unplug is noticed meanwhile */
    usb_clear_halt(p->uep);
    u64 f = spin_lock_irqsave(&u->lock);
    p->toggle = 0;
    if (!ud->gone) {
        td_fill(&p->td[0], LP_T, ud, p->uep->addr, PID_IN, 0, phys(p->ibuf), p->ilen, TD_IOC);
        p->running = 1;
        wmb();
        p->qh->elem = phys(&p->td[0]);
    }
    spin_unlock_irqrestore(&u->lock, f);
}

/* ---- devices -------------------------------------------------------------------- */
static int u_dev_add(usb_dev *ud)
{
    uhc *u = ud->hc->priv;
    udev *d = kzalloc(sizeof *d);
    if (!d) return -1;
    ud->hcpriv = d;
    ud->ep0.mps = 8;
    d->ctl_buf = (u8 *)page_alloc(1);
    if (!d->ctl_buf || !(d->ep0 = ep_new(u, ud, &ud->ep0, CHAIN_PAGES))) return -1;
    qh_link(u, d->ep0);
    return usb_set_address(ud);
}

static int u_ep0_mps(usb_dev *ud, u16 mps) { ud->ep0.mps = mps; return 0; }

static int u_configure(usb_dev *ud)
{
    uhc *u = ud->hc->priv;
    udev *d = ud->hcpriv;
    for (int i = 0; i < ud->n_eps; i++) {
        usb_ep *e = &ud->eps[i];
        if (e->type != USB_EP_BULK && e->type != USB_EP_INTR) continue;
        int idx = (e->addr & 15) | (e->addr & 0x80 ? 16 : 0);
        if (d->eps[idx]) continue;
        uep *p = ep_new(u, ud, e, e->type == USB_EP_BULK ? CHAIN_PAGES : 1);
        if (!p) return -1;
        d->eps[idx] = p;
        qh_link(u, p);
    }
    return 0;
}

static void iso_stop(uhc *u, uiso *s)
{
    u64 f = spin_lock_irqsave(&u->lock);
    for (uiso **pp = &u->iso; *pp; pp = &(*pp)->more) if (*pp == s) {
        *pp = s->more;
        for (int k = 0; k < s->n; k++) iso_unlink(u, s, k);
        break;
    }
    spin_unlock_irqrestore(&u->lock, f);
}
static void iso_free(uiso *s)
{
    if (s->td) page_free(phys(s->td), 1);
    if (s->buf) page_free(phys(s->buf), s->pages);
    kfree(s);
}
static int u_iso_open(usb_ep *uep, int packets, const usb_iso_client *c)
{
    usb_dev *ud = uep->dev;
    uhc *u = ud->hc->priv;
    if (uep->hcpriv || uep->mps > 1023) return USB_EIO;
    uiso *s = kzalloc(sizeof *s);
    if (!s) return USB_ENOMEM;
    int b = uep->interval < 1 ? 1 : uep->interval > 5 ? 5 : uep->interval;
    s->uep = uep; s->c = c; s->in = uep->addr >> 7; s->fstep = 1 << (b - 1); s->stride = 1024;
    s->n = packets < 8 ? 8 : packets > NFR ? NFR : packets;
    s->td = (utd_t *)page_alloc(1);
    s->pages = (u32)((u64)s->n * s->stride / PAGE_SIZE) + 1;
    s->buf = (u8 *)page_alloc(s->pages);
    if (!s->td || !s->buf) { iso_free(s); return USB_ENOMEM; }
    u64 f = spin_lock_irqsave(&u->lock);
    int gone = ud->gone;
    if (!gone) {
        uep->hcpriv = s;
        s->next = (frame_now(u) + 3) & 1023;
        for (int k = 0; k < s->n; k++) iso_put(u, s, k);
        s->more = u->iso; u->iso = s;
    }
    spin_unlock_irqrestore(&u->lock, f);
    if (gone) { iso_free(s); return USB_EGONE; }
    return 0;
}
static void u_iso_close(usb_ep *uep)
{
    uiso *s = uep->hcpriv;
    if (!s) return;
    iso_stop(uep->dev->hc->priv, s);
    uep->hcpriv = NULL;
    sleep_ms(3);
    iso_free(s);
}

static int u_hub_set(usb_dev *ud, int nports, int ttt, int mtt) { (void)ud; (void)nports; (void)ttt; (void)mtt; return 0; }

static void u_dev_gone(usb_dev *ud)
{
    uhc *u = ud->hc->priv;
    for (uiso *s = u->iso, *n; s; s = n) { n = s->more; if (s->uep->dev == ud) iso_stop(u, s); }
    u64 f = spin_lock_irqsave(&u->lock);
    ud->gone = 1;
    for (uep *p = u->eps; p; p = p->next) {
        if (p->ud != ud) continue;
        p->running = 0;
        chain_stop(p);
        if (p->busy && !p->done) { p->code = USB_EGONE; p->done = 1; kevent_set(&p->ev); }
    }
    spin_unlock_irqrestore(&u->lock, f);
}

static void u_dev_remove(usb_dev *ud)
{
    uhc *u = ud->hc->priv;
    udev *d = ud->hcpriv;
    u_dev_gone(ud);
    usb_free_address(ud);
    if (!d) return;
    for (int i = 0; i < 5000 && d->users; i++) sleep_ms(1);
    for (uep *p = u->eps; p; p = p->next) if (p->ud == ud) { usb_defer_cancel(p); qh_unlink(u, p); }
    if (d->users) { klog("usb", "device %d: still in use; its memory is kept\n", ud->id); return; }
    u64 f = spin_lock_irqsave(&u->lock);
    uep *mine = NULL;
    for (uep **pp = &u->eps; *pp; ) {
        uep *p = *pp;
        if (p->ud == ud) { *pp = p->next; p->next = mine; mine = p; } else pp = &p->next;
    }
    spin_unlock_irqrestore(&u->lock, f);
    while (mine) {
        uep *p = mine;
        mine = p->next;
        page_free(phys(p->qh), (size_t)p->pages);
        if (p->ibuf) page_free(phys(p->ibuf), 1);
        if (p->bounce) page_free(phys(p->bounce), BOUNCE / PAGE_SIZE);
        if (p->uep) p->uep->hcpriv = NULL;
        kfree(p);
    }
    if (d->ctl_buf) page_free(phys(d->ctl_buf), 1);
    ud->hcpriv = NULL;
    kfree(d);
}

/* ---- root ports ------------------------------------------------------------------ */
static int u_port_status(usb_hc *hc, int port, int *changed)
{
    uhc *u = hc->priv;
    u16 o = (u16)(u->io + PORTSC(port)), v = inw(o);
    *changed = (v & PS_CSC) != 0;
    if (v & PS_RWC) outw(o, (u16)((v & PS_PE) | (v & PS_RWC)));   /* write 1 to clear the change bits */
    return (v & PS_CCS) != 0;
}

static int u_port_reset(usb_hc *hc, int port)
{
    uhc *u = hc->priv;
    u16 o = (u16)(u->io + PORTSC(port));
    u16 v = inw(o);
    if (!(v & PS_CCS)) return -1;
    outw(o, PS_PR);
    sleep_ms(50);
    outw(o, 0);
    udelay(20);
    for (int i = 0; i < 10; i++) {                          /* UHCI: software enables the port */
        v = inw(o);
        if (!(v & PS_CCS)) return -1;
        if (v & PS_RWC) { outw(o, (u16)((v & PS_PE) | (v & PS_RWC))); continue; }
        if (v & PS_PE) break;
        outw(o, PS_PE);
        sleep_ms(10);
    }
    v = inw(o);
    if (v & PS_RWC) outw(o, (u16)((v & PS_PE) | (v & PS_RWC)));
    if (!(v & PS_PE)) return -1;
    return (v & PS_LSDA) ? USB_SPEED_LOW : USB_SPEED_FULL;
}

static void u_stop(usb_hc *hc);
static int u_start(usb_hc *hc);

static const usb_hc_ops uhci_ops = {
    u_port_status, u_port_reset, u_dev_add, u_ep0_mps, u_configure, u_hub_set,
    u_control, u_bulk, u_intr_start, u_dev_gone, u_dev_remove, u_iso_open, u_iso_close, u_stop, u_start,
};

/* Root ports have no change interrupt: look at them 4 times a second. */
static void port_thread(void *arg)
{
    uhc *u = arg;
    for (;;) {
        sleep_ms(250);
        for (int p = 1; p <= u->nports; p++)
            if (inw((u16)(u->io + PORTSC(p))) & PS_CSC) usb_port_changed(u->hc, p);
    }
}

/* ---- set-up ------------------------------------------------------------------------ */
/* Off the firmware, bus and controller reset. */
static int u_reset(uhc *u)
{
    pci_dev_t *pd = u->pci;
    pci_write16(pd, 0xC0, 0x8F00);                          /* LEGSUP: legacy keyboard / SMIs off, status cleared */
    outw((u16)(u->io + USBINTR), 0);
    outw((u16)(u->io + USBCMD), 0);
    for (int i = 0; i < 20 && !(inw((u16)(u->io + USBSTS)) & STS_HALTED); i++) sleep_ms(1);
    outw((u16)(u->io + USBCMD), CMD_GRESET);
    sleep_ms(50);
    outw((u16)(u->io + USBCMD), 0);
    sleep_ms(10);
    outw((u16)(u->io + USBCMD), CMD_HCRESET);
    int i = 0;
    for (; i < 100 && (inw((u16)(u->io + USBCMD)) & CMD_HCRESET); i++) sleep_ms(1);
    if (i == 100) { klog("usb", "uhci: controller reset failed\n"); return -1; }
    return 0;
}

/* The frame list is ready: go, interrupts on. */
static void u_run(uhc *u)
{
    pci_dev_t *pd = u->pci;
    outl((u16)(u->io + FRBASE), phys(u->frames));
    outw((u16)(u->io + FRNUM), 0);
    outb((u16)(u->io + SOFMOD), 64);
    pci_write16(pd, 0xC0, 0x2000);                          /* LEGSUP: PIRQ (the INTx line) on */
    outw((u16)(u->io + USBSTS), 0x3F);
    outw((u16)(u->io + USBINTR), 0x0D);                     /* timeout/CRC, IOC, short packet */
    outw((u16)(u->io + USBCMD), CMD_RS | CMD_CF | CMD_MAXP);
}

/* ---- S3 (usb.c) ---- */
static void u_stop(usb_hc *hc)
{
    uhc *u = hc->priv;
    outw((u16)(u->io + USBINTR), 0);
    outw((u16)(u->io + USBCMD), 0);
    for (int i = 0; i < 20 && !(inw((u16)(u->io + USBSTS)) & STS_HALTED); i++) sleep_ms(1);
}
static int u_start(usb_hc *hc)
{
    uhc *u = hc->priv;
    if (u_reset(u)) return -1;
    u_run(u);
    sleep_ms(100);
    return 0;
}

static int uhci_probe(pci_dev_t *pd)
{
    if (pd->class_code != 0x0C || pd->subclass != 0x03 || pd->prog_if != 0x00) return -1;
    int bar = 4;
    if (!pd->bar[bar] || !(pd->bar_flags[bar] & PCI_BAR_IO)) {
        for (bar = 0; bar < 6 && !(pd->bar[bar] && (pd->bar_flags[bar] & PCI_BAR_IO)); bar++) ;
        if (bar == 6) return -1;
    }
    ehci_before_companion(pd);
    uhc *u = kzalloc(sizeof *u);
    if (!u) return -1;
    u->pci = pd;
    u->io = (u16)pd->bar[bar];
    pci_enable(pd, 1);
    if (inw((u16)(u->io + PORTSC(1))) == 0xFFFF) { klog("usb", "uhci: PCI %02x:%02x.%x does not answer: left alone\n", pd->bus, pd->dev, pd->fn); kfree(u); return -1; }
    if (u_reset(u)) { kfree(u); return -1; }
    for (u->nports = 0; u->nports < 8; u->nports++) {
        u16 v = inw((u16)(u->io + PORTSC(u->nports + 1)));
        if (!(v & 0x80) || v == 0xFFFF) break;
    }
    if (u->nports < 2) u->nports = 2;

    u->frames = (u32 *)page_alloc(1);
    u64 sk = page_alloc(1);                                 /* the skeleton and async head QHs */
    if (!u->frames || !sk) { kfree(u); return -1; }
    for (int k = 0; k < NSKEL; k++) u->skel[k] = (uqh_t *)(sk + 32 * (u64)k);
    u->async = (uqh_t *)(sk + 32 * NSKEL);
    u->async->head = LP_T; u->async->elem = LP_T;
    for (int k = 0; k < NSKEL; k++) {
        u->skel[k]->elem = LP_T;
        u->skel[k]->head = phys(k ? u->skel[k - 1] : u->async) | LP_QH;
    }
    for (int f = 0; f < 1024; f++) {
        int k = f ? __builtin_ctz((u32)f) : NSKEL - 1;
        u->frames[f] = phys(u->skel[k < NSKEL ? k : NSKEL - 1]) | LP_QH;
    }

    char name[16];
    fmt_snprintf(name, sizeof name, "uhci%d", n_uhci++);
    u->hc = usb_hc_register(&uhci_ops, u, u->nports, name);
    if (!u->hc) return -1;
    int vec = irq_register_pci(pd, uhci_irq, u);
    u_run(u);
    usb_pm_register(u->hc, pd);
    fmt_snprintf(u->hc->info, sizeof u->hc->info, "PCI %02x:%02x.%x, UHCI, I/O %x, %d ports, %s",
                 pd->bus, pd->dev, pd->fn, u->io, u->nports, vec < 0 ? "no interrupt (polled while busy)" : "INTx");
    klog("usb", "%s: %s\n", name, u->hc->info);
    kthread_create("uhci-ports", port_thread, u);
    for (int p = 1; p <= u->nports; p++) usb_port_changed(u->hc, p);
    usb_settle(4000);
    return 0;
}

static driver_t uhci_driver = { "uhci", NULL, uhci_probe };
KAPI_DRIVER(uhci_driver);
