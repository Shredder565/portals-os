/*
 * ehci.c - USB 2.0 host controllers of the EHCI kind (Enhanced Host
 * Controller Interface 1.0): PCs from about 2002 to 2013 (Intel ICH4..ICH10
 * and 5..7-series, AMD SB600..SB900, NVIDIA, VIA), QEMU "-device usb-ehci"
 * and "ich9-usb-ehci1". EHCI only talks high-speed; low/full-speed devices
 * (keyboards, mice) on its root ports belong to a companion controller
 * (UHCI or OHCI, uhci.c / ohci.c) in the same PCI slot, or sit behind a
 * high-speed hub (on Intel 5-series+ a "rate matching" hub with no
 * companions at all) whose transaction translator (TT) we talk to with
 * split transactions.
 *
 * Set-up: take the controller from the firmware (USBLEGSUP semaphore in
 * PCI config space, SMIs off), reset it, build the periodic frame list and
 * the async schedule (a dummy head QH), run, set CONFIGFLAG (all root ports
 * to EHCI), power the ports, then MSI if the function has it, else its INTx
 * line (shared with the companions: the handler checks USBSTS).
 *
 * Schedules: every endpoint has one 4 KB page: its queue head (QH) and 61
 * qTDs. Control and bulk QHs are in the async ring; interrupt QHs hang off
 * a tree of 8 skeleton QHs in the periodic schedule (skeleton k is visited
 * in frames whose number is a multiple of 2^k, so an endpoint linked after
 * it is polled every 2^k ms; high-speed endpoints with bInterval < 4 also
 * get several microframes in their S-mask). A transfer is a chain of qTDs
 * hung into the idle QH's overlay; IOC on the last qTD (and the error
 * interrupt) makes the interrupt handler look at the chains: synchronous
 * waiters are woken, interrupt-IN qTDs call the class driver's callback and
 * are queued again. Bulk data goes through a 64 KB bounce buffer per
 * endpoint (four 16 KB qTDs; a short packet parks the QH on an inactive
 * qTD through the alternate-next pointer). Waiters also look themselves
 * every 50 ms in case an interrupt got lost; at idle nothing polls.
 *
 * Isochronous endpoints (audio) have one descriptor per frame, up to 32 frames
 * ahead, put in front of the skeleton QHs in the frame list: iTDs with up to
 * eight packets for high-speed devices, siTDs (split transactions) for
 * full-speed ones behind a hub. The interrupt handler takes back the frames
 * the controller has passed, and puts them in again further ahead.
 *
 * Root ports: a connect (port change interrupt) is reset; if the port is
 * not enabled after the reset (or the line state says low-speed before
 * it), the device is not high-speed and the port is handed to the
 * companion (PORT_OWNER); it comes back to EHCI by itself on disconnect.
 *
 * Split transactions: a low/full-speed device behind a high-speed hub gets
 * QHs with the hub's address and port (d->tt_slot / tt_port from usb.c),
 * the C flag for control endpoints, and for interrupt endpoints an S-mask
 * of microframe 0 and a C-mask of microframes 2-4 (the usual choice). QEMU
 * has no high-speed hub, so this path (and siTDs) is untested there.
 */
#include "usb.h"

#define NTD      61                 /* qTDs per endpoint page (after the QH) */
#define TD_STOP  60                 /* the inactive qTD short bulk-IN transfers park on */
#define BOUNCE   65536
#define TDMAX    16384              /* bytes per qTD (page aligned: 4 buffer pages) */
#define NSKEL    8                  /* periodic tree: 1, 2, 4 .. 128 frames */

#define USBCMD   0x00
#define USBSTS   0x04
#define USBINTR  0x08
#define FRINDEX  0x0C
#define CTRLDSSEG 0x10
#define PERIODICBASE 0x14
#define ASYNCADDR 0x18
#define CONFIGFLAG 0x40
#define PORTSC(n) (0x44 + 4 * ((n) - 1))
#define CMD_RS    1u
#define CMD_RESET 2u
#define CMD_PSE   0x10u
#define CMD_ASE   0x20u
#define CMD_IAAD  0x40u
#define STS_INT   1u
#define STS_ERR   2u
#define STS_PCD   4u
#define STS_HSE   0x10u
#define STS_IAA   0x20u
#define STS_HALTED 0x1000u
#define PS_CCS   1u
#define PS_CSC   2u
#define PS_PE    4u
#define PS_PEC   8u
#define PS_OCC   0x20u
#define PS_PR    0x100u
#define PS_LS    0xC00u
#define PS_PP    0x1000u
#define PS_OWNER 0x2000u
#define PS_RWC   (PS_CSC | PS_PEC | PS_OCC)

#define LP_T     1u                 /* terminate */
#define LP_QH    2u                 /* type QH */
#define TOK_ACTIVE 0x80u
#define TOK_HALT   0x40u
#define TOK_BUFERR 0x20u
#define TOK_BABBLE 0x10u
#define TOK_XACT   0x08u
#define TOK_MMF    0x04u
#define TOK_IOC    (1u << 15)
#define TOK_DT     (1u << 31)
#define PID_OUT 0
#define PID_IN  1
#define PID_SETUP 2

typedef struct qtd {
    volatile u32 next, alt, token, buf[5], bufhi[5];
    u32 len;                        /* ours: data bytes (0 = setup/status stage) */
    u32 pad[2];
} qtd_t;                            /* 64 bytes (32-byte aligned) */

typedef struct qh {
    volatile u32 link, info1, info2, cur;
    volatile u32 next, alt, token, buf[5], bufhi[5];   /* the overlay */
    u32 pad[15];
} qh_t;                             /* 128 bytes */

typedef struct itd { volatile u32 link, t[8], buf[7], bufhi[7]; u32 pad[9]; } itd_t;             /* 128 bytes */
typedef struct sitd { volatile u32 link, chr, sched, state, buf[2], back, bufhi[2]; u32 pad[23]; } sitd_t;       /* 128 bytes */
_Static_assert(sizeof(itd_t) == 128 && sizeof(sitd_t) == 128, "iTD size");
#define NFR 32
#define ITD_ACTIVE (1u << 31)
#define ITD_IOC    (1u << 15)

typedef struct eiso {
    usb_ep *uep;
    const usb_iso_client *c;
    itd_t *td;                      /* NFR of them (sitd_t for split) */
    u8 *buf; u32 pages, stride, max;
    int in, split, n, fstep, ustep, smask, cmask;     /* n: descriptors in use; one every fstep frames, with a packet every ustep microframes */
    u16 olen[NFR][8];               /* what was sent */
    int frame[NFR]; int tail, next;                   /* the oldest one; the frame the next one goes to */
    struct eiso *more;
} eiso;

typedef struct eep {
    qh_t *qh;                       /* the page: QH, then the qTDs */
    qtd_t *td;
    usb_ep *uep;
    usb_dev *ud;
    struct eep *next;               /* all endpoints of the controller */
    int type, in, level, linked;
    /* the transfer in flight (control/bulk: synchronous; interrupt: the polling qTD) */
    volatile int busy, done;
    int nt, ctl, code;
    u32 actual;
    kevent_t ev;
    usb_intr_cb cb; void *ctx;
    u8 *ibuf; u16 ilen;
    volatile int running;
    int errs;
    u8 *bounce;
    kevent_t lock;
} eep;

typedef struct edev {
    eep *ep0;
    eep *eps[32];
    u8 *ctl_buf;
    volatile int users;
} edev;

typedef struct ehc {
    usb_hc *hc;
    pci_dev_t *pci;
    volatile u8 *cap, *op;
    u32 nports, ncc, hcc;
    u32 *frames;
    qh_t *async, *skel[NSKEL];
    eep *eps;
    eiso *iso;
    spinlock_t lock;
    kevent_t iaa_lock, iaa_ev;
    volatile int iaa_done;
    volatile u32 port_chg;          /* connect changes seen by the interrupt handler (bit n = port n) */
    const char *irqkind;
} ehc;

static int n_ehci;
static const usb_hc_ops ehci_ops;

static inline u32  r32(ehc *e, u32 o) { return mmio_read32(e->op + o); }
static inline void w32(ehc *e, u32 o, u32 v) { mmio_write32(e->op + o, v); }
static inline u32  phys(const volatile void *p) { return (u32)(u64)p; }       /* page_alloc memory: pointer == physical, < 4 GB */
static inline void wmb(void) { __asm__ volatile("sfence" ::: "memory"); }

/* ---- queue heads -------------------------------------------------------------- */
static eep *ep_new(ehc *e, usb_dev *ud, usb_ep *uep)
{
    eep *p = kzalloc(sizeof *p);
    u64 pg = page_alloc(1);
    if (!p || !pg) { kfree(p); if (pg) page_free(pg, 1); return NULL; }
    p->qh = (qh_t *)pg;
    p->td = (qtd_t *)(pg + sizeof(qh_t));
    p->uep = uep; p->ud = ud;
    p->type = uep->type; p->in = (uep->addr & 0x80) != 0;
    kevent_init(&p->ev, 0, 0);
    kmutex_init(&p->lock);
    qh_t *q = p->qh;
    q->link = LP_T; q->next = LP_T; q->alt = LP_T; q->token = 0;
    p->td[TD_STOP].next = LP_T; p->td[TD_STOP].alt = LP_T; p->td[TD_STOP].token = 0;
    uep->hcpriv = p;
    u64 f = spin_lock_irqsave(&e->lock);
    p->next = e->eps; e->eps = p;
    spin_unlock_irqrestore(&e->lock, f);
    return p;
}

/* Endpoint characteristics / capabilities (address, max packet, speed, TT). */
static void qh_info(ehc *e, eep *p)
{
    (void)e;
    usb_dev *ud = p->ud;
    usb_ep *u = p->uep;
    int hs = ud->speed == USB_SPEED_HIGH;
    u32 eps = hs ? 2 : ud->speed == USB_SPEED_LOW ? 1 : 0;
    u32 i1 = (u32)ud->hcaddr | (u32)(u->addr & 15) << 8 | eps << 12 | (u32)(u->mps & 0x7FF) << 16;
    u32 i2 = 1u << 30;
    if (p->type == USB_EP_CONTROL) {
        i1 |= 1u << 14;                                     /* data toggle from the qTDs */
        if (!hs) i1 |= 1u << 27;                            /* control endpoint of a LS/FS device */
    }
    if (p->type != USB_EP_INTR) {
        if (hs) i1 |= 4u << 28;                             /* NAK reload */
    } else if (hs) {
        int b = u->interval < 1 ? 1 : u->interval;
        i2 = (u32)(1 + (u->mult & 3)) << 30 | (b <= 1 ? 0xFFu : b == 2 ? 0x55u : b == 3 ? 0x11u : 0x01u);
    } else i2 |= 0x01u | 0x1Cu << 8;                        /* split: start in uframe 0, complete in 2..4 */
    if (!hs) i2 |= (u32)ud->tt_slot << 16 | (u32)ud->tt_port << 23;
    p->qh->info1 = i1;
    p->qh->info2 = i2;
}

static void async_link(ehc *e, eep *p)
{
    u64 f = spin_lock_irqsave(&e->lock);
    p->qh->link = e->async->link;
    wmb();
    e->async->link = phys(p->qh) | LP_QH;
    p->linked = 1;
    spin_unlock_irqrestore(&e->lock, f);
}

static void periodic_link(ehc *e, eep *p)
{
    p->level = 0;
    int fr = usb_intr_frames(p->uep, 1 << (NSKEL - 1));
    while ((1 << (p->level + 1)) <= fr) p->level++;
    u64 f = spin_lock_irqsave(&e->lock);
    qh_t *s = e->skel[p->level];
    p->qh->link = s->link;
    wmb();
    s->link = phys(p->qh) | LP_QH;
    p->linked = 1;
    spin_unlock_irqrestore(&e->lock, f);
}

/* Wait until the controller no longer looks at an unlinked async QH
 * (Interrupt on Async Advance doorbell). */
static void async_sync(ehc *e)
{
    if (r32(e, USBSTS) & STS_HALTED) return;
    kmutex_lock(&e->iaa_lock);
    e->iaa_done = 0;
    kevent_reset(&e->iaa_ev);
    w32(e, USBCMD, r32(e, USBCMD) | CMD_IAAD);
    for (int i = 0; i < 40 && !e->iaa_done; i++) {
        kevent_wait(&e->iaa_ev, 5);
        if (!e->iaa_done && (r32(e, USBSTS) & STS_IAA)) { w32(e, USBSTS, STS_IAA); e->iaa_done = 1; }
    }
    kmutex_unlock(&e->iaa_lock);
}

/* Take p's QH out of its schedule and wait until the controller is done with it. */
static void qh_unlink(ehc *e, eep *p)
{
    if (!p->linked) return;
    u64 f = spin_lock_irqsave(&e->lock);
    qh_t *q = p->type == USB_EP_INTR ? e->skel[p->level] : e->async;
    for (int guard = 0; guard < 4096; guard++) {
        u32 l = q->link;
        if (l & LP_T) break;
        qh_t *n = (qh_t *)(u64)(l & ~31u);
        if (n == p->qh) { q->link = p->qh->link; break; }
        if (n == e->async) break;
        q = n;
    }
    p->linked = 0;
    spin_unlock_irqrestore(&e->lock, f);
    if (p->type == USB_EP_INTR) sleep_ms(3);                /* the controller is past this frame */
    else async_sync(e);
}

/* After a transfer ended: unexecuted qTDs off, the overlay idle again
 * (keeping the data toggle unless reset). The QH is idle, halted or unlinked. */
static void qh_idle(eep *p, int reset_toggle)
{
    for (int i = 0; i < p->nt; i++) p->td[i].token &= ~TOK_ACTIVE;
    qh_t *q = p->qh;
    q->alt = LP_T;
    q->next = LP_T;
    if (reset_toggle || (q->token & (TOK_HALT | TOK_ACTIVE))) q->token = reset_toggle ? 0 : (q->token & TOK_DT);
    wmb();
}

static void qtd_fill(qtd_t *t, u32 next, u32 alt, int pid, u32 addr, u32 len, int dt, int ioc)
{
    t->next = next; t->alt = alt; t->len = len;
    for (int k = 0; k < 5; k++) { t->buf[k] = addr ? (addr & ~0xFFFu) + 0x1000u * (u32)k : 0; t->bufhi[k] = 0; }
    t->buf[0] = addr;
    wmb();
    t->token = (dt ? TOK_DT : 0) | len << 16 | (ioc ? TOK_IOC : 0) | 3u << 10 | (u32)pid << 8 | TOK_ACTIVE;
}

/* Is the chain finished? (lock held) 1 = yes, p->code / p->actual set. */
static int chain_check(eep *p)
{
    u32 actual = 0;
    for (int i = 0; i < p->nt; i++) {
        u32 t = p->td[i].token;
        if (t & TOK_ACTIVE) return 0;
        if (t & TOK_HALT) {
            p->code = (t & (TOK_BABBLE | TOK_XACT | TOK_BUFERR | TOK_MMF)) ? USB_EIO : USB_ESTALL;
            p->actual = actual;
            return 1;
        }
        u32 rem = (t >> 16) & 0x7FFF;
        if (p->td[i].len) actual += p->td[i].len - (rem > p->td[i].len ? p->td[i].len : rem);
        if (rem && p->td[i].len && !p->ctl) break;          /* short packet: the rest is not executed */
    }
    p->code = 0;
    p->actual = actual;
    return 1;
}

static void intr_recover(void *arg);

/* ---- isochronous (e->lock held) ---- */
static void iso_put(ehc *e, eiso *s, int k)
{
    itd_t *t = &s->td[k];
    int now = (int)(r32(e, FRINDEX) >> 3) & 1023, ahead = (s->next - now) & 1023;
    if (ahead < 2 || ahead > 512) s->next = (now + 3) & 1023;             /* too late (or the first time): start again a little ahead */
    int f = s->next;
    s->frame[k] = f;
    s->next = (f + s->fstep) & 1023;
    u8 *b = s->buf + (u32)k * s->stride * 8;
    if (!s->split) {
        int lastu = 0;
        for (int u = 0; u < 8; u += s->ustep) lastu = u;
        for (int u = 0; u < 8; u++) {
            t->t[u] = 0;
            if (u % s->ustep) continue;
            u32 a = (u32)u * s->stride;
            int len = s->in ? (int)s->max : s->c->fill(s->c->ctx, b + a, (int)s->max);
            if (len < 0) len = 0;
            s->olen[k][u] = (u16)len;
            t->t[u] = ITD_ACTIVE | (u32)len << 16 | (u == lastu ? ITD_IOC : 0) | (a >> 12) << 12 | (a & 0xFFF);
        }
    } else {
        sitd_t *q = (sitd_t *)t;
        int len = s->in ? (int)s->max : s->c->fill(s->c->ctx, b, (int)s->max);
        if (len < 0) len = 0;
        s->olen[k][0] = (u16)len;
        int ns = s->in ? 1 : len > 188 ? (len + 187) / 188 : 1;            /* 188 bytes per start-split */
        q->sched = (u32)((1 << ns) - 1) | (s->in ? 0xFCu << 8 : 0);
        q->buf[0] = phys(b); q->buf[1] = (phys(b) & ~0xFFFu) + 0x1000u;
        if (!s->in) q->buf[1] |= (ns > 1 ? 1u << 3 : 0) | (u32)ns;
        q->back = LP_T;
        wmb();
        q->state = 1u << 31 | (u32)len << 16 | TOK_ACTIVE;
    }
    t->link = e->frames[f];
    wmb();
    e->frames[f] = phys(t) | (s->split ? 4u : 0u);
}
static void iso_unlink(ehc *e, eiso *s, int k)
{
    volatile u32 *l = &e->frames[s->frame[k]];
    for (int g = 0; g < 256; g++) {
        u32 v = *l;
        if ((v & LP_T) || (v & 6) == LP_QH) return;                       /* the skeleton: not in this list */
        if ((v & ~31u) == phys(&s->td[k])) { *l = s->td[k].link; return; }
        l = &((itd_t *)(u64)(v & ~31u))->link;
    }
}
static void iso_scan(ehc *e)
{
    for (eiso *s = e->iso; s; s = s->more) {
        for (int g = 0; g < NFR; g++) {
            int k = s->tail, now = (int)(r32(e, FRINDEX) >> 3) & 1023, past = (now - s->frame[k]) & 1023;
            if (!past || past > 512) break;                                /* still to come */
            iso_unlink(e, s, k);
            u8 *b = s->buf + (u32)k * s->stride * 8;
            if (!s->split) for (int u = 0; u < 8; u += s->ustep) {
                u32 v = s->td[k].t[u];
                int len = (int)(v >> 16) & 0xFFF, bad = (v >> 28) != 0;
                if (s->in) s->c->done(s->c->ctx, b + (u32)u * s->stride, bad ? -1 : len > (int)s->max ? (int)s->max : len);
                else s->c->done(s->c->ctx, NULL, (v & ITD_ACTIVE) ? -1 : s->olen[k][u]);
            } else {
                u32 v = ((sitd_t *)&s->td[k])->state;
                int left = (int)(v >> 16) & 0x3FF, bad = (v & 0xFC) != 0;
                if (s->in) s->c->done(s->c->ctx, b, bad || left > (int)s->max ? -1 : (int)s->max - left);
                else s->c->done(s->c->ctx, NULL, bad ? -1 : s->olen[k][0]);
            }
            iso_put(e, s, k);
            s->tail = (k + 1) % s->n;
        }
    }
}

/* Look at every transfer in flight (interrupt handler, or a waiter that suspects a lost interrupt). */
static void scan(ehc *e)
{
    u64 f = spin_lock_irqsave(&e->lock);
    if (e->iso) iso_scan(e);
    for (eep *p = e->eps; p; p = p->next) {
        if (p->busy && !p->done) {
            if (chain_check(p)) { p->done = 1; kevent_set(&p->ev); }
        } else if (p->running) {
            if (!chain_check(p)) continue;
            if (p->code == 0) {
                p->errs = 0;
                p->cb(p->uep, p->ctx, p->ibuf, (int)p->actual);
                if (p->running) {                           /* queue the next poll (the QH is idle) */
                    qtd_fill(&p->td[0], LP_T, LP_T, PID_IN, phys(p->ibuf), p->ilen, 0, 1);
                    p->qh->next = phys(&p->td[0]);
                }
            } else {
                p->running = 0;
                p->cb(p->uep, p->ctx, NULL, -1);
                if (!p->ud->gone) usb_defer(intr_recover, p);
            }
        }
    }
    spin_unlock_irqrestore(&e->lock, f);
}

static void ehci_irq(int vec, void *arg)
{
    (void)vec;
    ehc *e = arg;
    u32 raw = r32(e, USBSTS), st = raw & 0x3F;
    if (!st || raw == 0xFFFFFFFFu) return;                  /* not ours (shared line) / gone */
    w32(e, USBSTS, st);
    if (e->hc) e->hc->irqs++;
    if (st & STS_PCD)
        for (u32 p = 1; p <= e->nports; p++) {
            u32 v = r32(e, PORTSC(p));
            if (!(v & PS_RWC)) continue;
            if (v & PS_CSC) __atomic_fetch_or(&e->port_chg, 1u << p, __ATOMIC_SEQ_CST);
            w32(e, PORTSC(p), v);                           /* clears the change bits, keeps the rest */
            usb_port_changed(e->hc, (int)p);
        }
    if (st & STS_IAA) { e->iaa_done = 1; kevent_set(&e->iaa_ev); }
    if (st & (STS_INT | STS_ERR)) scan(e);
}

/* Sleep until the transfer is done; 1 = done, 0 = timeout. */
static int ewait(ehc *e, eep *p, u32 ms)
{
    u64 end = tick_ms() + ms;
    while (!p->done) {
        u64 now = tick_ms();
        if (now >= end) return 0;
        u64 left = end - now;
        if (kevent_wait(&p->ev, left < 50 ? left : 50) != 0 && !p->done) scan(e);
    }
    return 1;
}

/* Run the p->nt qTDs already filled in p->td; returns bytes or < 0. */
static int run_chain(ehc *e, eep *p, u32 timeout)
{
    usb_dev *ud = p->ud;
    edev *d = ud->hcpriv;
    u64 f = spin_lock_irqsave(&e->lock);
    if (ud->gone) { spin_unlock_irqrestore(&e->lock, f); return USB_EGONE; }
    d->users++;
    p->done = 0; p->code = 0; p->actual = 0;
    kevent_reset(&p->ev);
    p->busy = 1;
    wmb();
    p->qh->next = phys(&p->td[0]);                          /* the idle QH takes the chain */
    spin_unlock_irqrestore(&e->lock, f);
    int ok = ewait(e, p, timeout);
    int r;
    if (!ok) {                                              /* still active: take the QH out first */
        qh_unlink(e, p);
        f = spin_lock_irqsave(&e->lock);
        if (!p->done && chain_check(p)) p->done = 1;
        p->busy = 0;
        qh_idle(p, 0);
        spin_unlock_irqrestore(&e->lock, f);
        if (!ud->gone) { if (p->type == USB_EP_INTR) periodic_link(e, p); else async_link(e, p); }
        r = ud->gone ? USB_EGONE : USB_ETIMEOUT;
    } else {
        f = spin_lock_irqsave(&e->lock);
        p->busy = 0;
        r = p->code ? p->code : (int)p->actual;
        if (p->code != USB_EGONE) qh_idle(p, p->code != 0); /* error: the endpoint starts again at DATA0 */
        spin_unlock_irqrestore(&e->lock, f);
    }
    f = spin_lock_irqsave(&e->lock);
    d->users--;
    spin_unlock_irqrestore(&e->lock, f);
    return r;
}

static int e_control(usb_dev *ud, const u8 setup[8], void *data, u16 len, u32 timeout)
{
    ehc *e = ud->hc->priv;
    edev *d = ud->hcpriv;
    eep *p = d ? d->ep0 : NULL;
    if (!p || len > PAGE_SIZE) return USB_EIO;
    int in = setup[0] & 0x80;
    u8 *buf = d->ctl_buf, *sp = (u8 *)p->qh + PAGE_SIZE - 64;     /* the 64 bytes after the qTDs */
    memcpy(sp, setup, 8);
    if (!in && len) memcpy(buf, data, len);
    qh_info(e, p);                                          /* address / max packet may have changed (idle QH) */
    u32 b = phys(buf);
    int n = 0;
    p->ctl = 1;
    p->nt = len ? 3 : 2;
    qtd_fill(&p->td[n], phys(&p->td[n + 1]), LP_T, PID_SETUP, phys(sp), 8, 0, 0); p->td[n].len = 0; n++;
    if (len) { qtd_fill(&p->td[n], phys(&p->td[n + 1]), LP_T, in ? PID_IN : PID_OUT, b, len, 1, 0); n++; }
    qtd_fill(&p->td[n], LP_T, LP_T, len && in ? PID_OUT : PID_IN, 0, 0, 1, 1);
    int r = run_chain(e, p, timeout);
    if (r > 0 && in) memcpy(data, buf, (u32)r);
    return r;
}

static int e_bulk(usb_ep *uep, void *data, u32 len, u32 timeout)
{
    eep *p = uep->hcpriv;
    usb_dev *ud = uep->dev;
    ehc *e = ud->hc->priv;
    if (!p || kmutex_lock(&p->lock)) return USB_EIO;
    if (!p->bounce && !(p->bounce = (u8 *)page_alloc(BOUNCE / PAGE_SIZE))) { kmutex_unlock(&p->lock); return USB_ENOMEM; }
    u32 done = 0;
    int r = 0;
    p->ctl = 0;
    do {
        u32 n = len - done > BOUNCE ? BOUNCE : len - done;
        if (!p->in) memcpy(p->bounce, (u8 *)data + done, n);
        int k = 0;
        for (u32 o = 0; o < n || (k == 0); o += TDMAX, k++) {
            u32 l = n - o > TDMAX ? TDMAX : n - o;
            int last = o + TDMAX >= n;
            qtd_fill(&p->td[k], last ? LP_T : phys(&p->td[k + 1]), p->in && !last ? phys(&p->td[TD_STOP]) : LP_T,
                     p->in ? PID_IN : PID_OUT, phys(p->bounce) + o, l, 0, last);
            if (last) { k++; break; }
        }
        p->nt = k;
        r = run_chain(e, p, timeout);
        if (r < 0) break;
        if (p->in) memcpy((u8 *)data + done, p->bounce, (u32)r);
        done += (u32)r;
        if ((u32)r < n) break;
    } while (done < len);
    kmutex_unlock(&p->lock);
    return r < 0 ? r : (int)done;
}

static int e_intr_start(usb_ep *uep, u16 len, usb_intr_cb cb, void *ctx)
{
    eep *p = uep->hcpriv;
    usb_dev *ud = uep->dev;
    ehc *e = ud->hc->priv;
    if (!p || !p->in || !len || len > 1024 || p->running) return USB_EIO;
    if (!p->ibuf && !(p->ibuf = (u8 *)page_alloc(1))) return USB_ENOMEM;
    p->ilen = len; p->cb = cb; p->ctx = ctx; p->ctl = 0;
    u64 f = spin_lock_irqsave(&e->lock);
    if (ud->gone) { spin_unlock_irqrestore(&e->lock, f); return USB_EGONE; }
    p->nt = 1;
    qtd_fill(&p->td[0], LP_T, LP_T, PID_IN, phys(p->ibuf), len, 0, 1);
    p->running = 1;
    wmb();
    p->qh->next = phys(&p->td[0]);
    spin_unlock_irqrestore(&e->lock, f);
    return 0;
}

static void intr_recover(void *arg)
{
    eep *p = arg;
    usb_dev *ud = p->ud;
    ehc *e = ud->hc->priv;
    if (ud->gone || ++p->errs > 5) { if (!ud->gone) klog("usb", "device %d: endpoint %02x keeps failing; stopped\n", ud->id, p->uep->addr); return; }
    sleep_ms(10 + 40 * (u64)p->errs);                       /* back off: an unplug is noticed meanwhile */
    usb_clear_halt(p->uep);
    u64 f = spin_lock_irqsave(&e->lock);
    qh_idle(p, 1);
    if (!ud->gone) {
        qtd_fill(&p->td[0], LP_T, LP_T, PID_IN, phys(p->ibuf), p->ilen, 0, 1);
        p->running = 1;
        wmb();
        p->qh->next = phys(&p->td[0]);
    }
    spin_unlock_irqrestore(&e->lock, f);
}

/* ---- devices ------------------------------------------------------------------- */
static int e_dev_add(usb_dev *ud)
{
    ehc *e = ud->hc->priv;
    if (ud->speed != USB_SPEED_HIGH && !ud->tt_slot) return -1;      /* LS/FS needs a TT */
    edev *d = kzalloc(sizeof *d);
    if (!d) return -1;
    ud->hcpriv = d;
    d->ctl_buf = (u8 *)page_alloc(1);
    ud->ep0.mps = ud->speed == USB_SPEED_HIGH ? 64 : 8;
    ud->ep0.addr = 0;
    if (!d->ctl_buf || !(d->ep0 = ep_new(e, ud, &ud->ep0))) return -1;
    qh_info(e, d->ep0);
    async_link(e, d->ep0);
    return usb_set_address(ud);
}

static int e_ep0_mps(usb_dev *ud, u16 mps) { ud->ep0.mps = mps; return 0; }   /* the next control transfer rewrites the QH */

static int e_configure(usb_dev *ud)
{
    ehc *e = ud->hc->priv;
    edev *d = ud->hcpriv;
    for (int i = 0; i < ud->n_eps; i++) {
        usb_ep *u = &ud->eps[i];
        if (u->type != USB_EP_BULK && u->type != USB_EP_INTR) continue;    /* isochronous: e_iso_open */
        int idx = (u->addr & 15) | (u->addr & 0x80 ? 16 : 0);
        if (d->eps[idx]) continue;
        eep *p = ep_new(e, ud, u);
        if (!p) return -1;
        d->eps[idx] = p;
        qh_info(e, p);
        if (u->type == USB_EP_INTR) periodic_link(e, p); else async_link(e, p);
    }
    return 0;
}

static void iso_stop(ehc *e, eiso *s)                         /* out of the schedule; the memory is free a frame later */
{
    u64 f = spin_lock_irqsave(&e->lock);
    for (eiso **pp = &e->iso; *pp; pp = &(*pp)->more) if (*pp == s) {
        *pp = s->more;
        for (int k = 0; k < s->n; k++) iso_unlink(e, s, k);
        break;
    }
    spin_unlock_irqrestore(&e->lock, f);
}
static int e_iso_open(usb_ep *uep, int packets, const usb_iso_client *c)
{
    usb_dev *ud = uep->dev;
    ehc *e = ud->hc->priv;
    int hs = ud->speed == USB_SPEED_HIGH, b = uep->interval < 1 ? 1 : uep->interval > 6 ? 6 : uep->interval;
    if (uep->hcpriv || (!hs && !ud->tt_slot)) return USB_EIO;
    eiso *s = kzalloc(sizeof *s);
    if (!s) return USB_ENOMEM;
    s->uep = uep; s->c = c; s->in = uep->addr >> 7; s->split = !hs;
    s->max = hs ? (u32)uep->mps * (uep->mult + 1u) : uep->mps;
    s->stride = s->max <= 1024 ? 1024 : 4096;                  /* no packet in more than two pages; 8 x 3072 bytes would need 7 */
    if (s->max > 3072) { kfree(s); return USB_EIO; }
    if (hs) { s->ustep = b >= 4 ? 8 : 1 << (b - 1); s->fstep = b > 4 ? 1 << (b - 4) : 1; } else { s->ustep = 8; s->fstep = 1 << (b - 1); }
    if (s->stride == 4096 && s->ustep < 2) s->stride = 3072;
    s->n = packets * s->ustep / 8;                             /* packets -> frames */
    s->n = s->n < 8 ? 8 : s->n > NFR ? NFR : s->n;
    s->td = (itd_t *)page_alloc(1);
    s->pages = (u32)(((u64)s->n * s->stride * 8 + PAGE_SIZE - 1) / PAGE_SIZE);
    s->buf = (u8 *)page_alloc(s->pages);
    if (!s->td || !s->buf) { if (s->td) page_free(phys(s->td), 1); if (s->buf) page_free(phys(s->buf), s->pages); kfree(s); return USB_ENOMEM; }
    for (int k = 0; k < s->n; k++) {
        u32 a = phys(s->buf) + (u32)k * s->stride * 8;
        if (hs) {
            for (int p = 0; p < 7; p++) s->td[k].buf[p] = (a & ~0xFFFu) + 0x1000u * (u32)p;
            s->td[k].buf[0] |= (u32)(uep->addr & 15) << 8 | ud->hcaddr;
            s->td[k].buf[1] |= (s->in ? 1u << 11 : 0) | uep->mps;
            s->td[k].buf[2] |= uep->mult + 1u;
        } else ((sitd_t *)&s->td[k])->chr = (s->in ? 1u << 31 : 0) | (u32)ud->tt_port << 24 | (u32)ud->tt_slot << 16 | (u32)(uep->addr & 15) << 8 | ud->hcaddr;
    }
    u64 f = spin_lock_irqsave(&e->lock);
    int gone = ud->gone;
    if (!gone) {
        uep->hcpriv = s;
        s->next = ((int)(r32(e, FRINDEX) >> 3) + 3) & 1023;
        for (int k = 0; k < s->n; k++) iso_put(e, s, k);
        s->more = e->iso; e->iso = s;
    }
    spin_unlock_irqrestore(&e->lock, f);
    if (gone) { page_free(phys(s->td), 1); page_free(phys(s->buf), s->pages); kfree(s); return USB_EGONE; }
    return 0;
}
static void e_iso_close(usb_ep *uep)
{
    ehc *e = uep->dev->hc->priv;
    eiso *s = uep->hcpriv;
    if (!s) return;
    iso_stop(e, s);
    uep->hcpriv = NULL;
    sleep_ms(3);                                               /* the controller is past the frame it was in */
    page_free(phys(s->td), 1);
    page_free(phys(s->buf), s->pages);
    kfree(s);
}

static int e_hub_set(usb_dev *ud, int nports, int ttt, int mtt) { (void)ud; (void)nports; (void)ttt; (void)mtt; return 0; }

static void e_dev_gone(usb_dev *ud)
{
    ehc *e = ud->hc->priv;
    for (eiso *s = e->iso, *n; s; s = n) { n = s->more; if (s->uep->dev == ud) iso_stop(e, s); }
    u64 f = spin_lock_irqsave(&e->lock);
    ud->gone = 1;
    for (eep *p = e->eps; p; p = p->next) {
        if (p->ud != ud) continue;
        p->running = 0;
        if (p->busy && !p->done) { p->code = USB_EGONE; p->done = 1; kevent_set(&p->ev); }
    }
    spin_unlock_irqrestore(&e->lock, f);
}

static void e_dev_remove(usb_dev *ud)
{
    ehc *e = ud->hc->priv;
    edev *d = ud->hcpriv;
    e_dev_gone(ud);
    if (!d) { usb_free_address(ud); return; }
    for (int i = 0; i < 5000 && d->users; i++) sleep_ms(1);
    for (eep *p = e->eps; p; p = p->next) if (p->ud == ud) { usb_defer_cancel(p); qh_unlink(e, p); }
    usb_free_address(ud);
    if (d->users) { klog("usb", "device %d: still in use; its memory is kept\n", ud->id); return; }
    u64 f = spin_lock_irqsave(&e->lock);
    eep *mine = NULL;
    for (eep **pp = &e->eps; *pp; ) {
        eep *p = *pp;
        if (p->ud == ud) { *pp = p->next; p->next = mine; mine = p; } else pp = &p->next;
    }
    spin_unlock_irqrestore(&e->lock, f);
    while (mine) {
        eep *p = mine;
        mine = p->next;
        page_free(phys(p->qh), 1);
        if (p->ibuf) page_free(phys(p->ibuf), 1);
        if (p->bounce) page_free(phys(p->bounce), BOUNCE / PAGE_SIZE);
        if (p->uep) p->uep->hcpriv = NULL;
        kfree(p);
    }
    if (d->ctl_buf) page_free(phys(d->ctl_buf), 1);
    ud->hcpriv = NULL;
    kfree(d);
}

/* ---- root ports ----------------------------------------------------------------- */
static int e_port_status(usb_hc *hc, int port, int *changed)
{
    ehc *e = hc->priv;
    u32 v = r32(e, PORTSC(port));
    u32 latched = __atomic_fetch_and(&e->port_chg, ~(1u << port), __ATOMIC_SEQ_CST) & (1u << port);
    *changed = latched || (v & PS_CSC);
    if (v & PS_RWC) w32(e, PORTSC(port), v);
    if (v & PS_OWNER) return 0;                             /* the companion's */
    return (v & PS_CCS) != 0;
}

static int handoff(ehc *e, int port, u32 v, const char *why)
{
    if (!e->ncc) {
        klog("usb", "%s: port %d: %s device, but this EHCI has no companion controller (needs a USB 2 hub)\n", e->hc->name, port, why);
        return -1;
    }
    w32(e, PORTSC(port), (v & ~(PS_RWC | PS_PE)) | PS_OWNER);
    klog("usb", "%s: port %d: %s device, handed to the companion controller\n", e->hc->name, port, why);
    return 0;
}

static int e_port_reset(usb_hc *hc, int port)
{
    ehc *e = hc->priv;
    u32 o = PORTSC(port), v = r32(e, o);
    if (!(v & PS_CCS) || (v & PS_OWNER)) return (v & PS_OWNER) ? 0 : -1;
    if ((v & PS_LS) == 0x400) return handoff(e, port, v, "low-speed");     /* K state: low-speed */
    w32(e, o, (v & ~(PS_RWC | PS_PE)) | PS_PR);
    sleep_ms(50);
    w32(e, o, r32(e, o) & ~(PS_RWC | PS_PR));
    for (int i = 0; i < 20 && (r32(e, o) & PS_PR); i++) sleep_ms(1);
    sleep_ms(2);
    v = r32(e, o);
    if (!(v & PS_CCS)) return -1;
    if (!(v & PS_PE)) return handoff(e, port, v, "full-speed");
    return USB_SPEED_HIGH;
}

static void e_stop(usb_hc *hc);
static int e_start(usb_hc *hc);

static const usb_hc_ops ehci_ops = {
    e_port_status, e_port_reset, e_dev_add, e_ep0_mps, e_configure, e_hub_set,
    e_control, e_bulk, e_intr_start, e_dev_gone, e_dev_remove, e_iso_open, e_iso_close, e_stop, e_start,
};

/* ---- set-up --------------------------------------------------------------------- */
static void bios_handoff(ehc *e)
{
    u32 eecp = (e->hcc >> 8) & 0xFF;
    for (int guard = 0; eecp >= 0x40 && guard < 16; guard++) {
        u32 v = pci_read32(e->pci, (u16)eecp);
        if ((v & 0xFF) == 1) {                              /* USBLEGSUP */
            if (v & (1u << 16)) {
                pci_write8(e->pci, (u16)(eecp + 3), 1);     /* OS owned semaphore */
                int i = 0;
                for (; i < 100 && (pci_read32(e->pci, (u16)eecp) & (1u << 16)); i++) sleep_ms(10);
                if (i == 100) { klog("usb", "ehci: firmware did not let go of the controller; taking it\n"); pci_write8(e->pci, (u16)(eecp + 2), 0); }
                else klog("usb", "ehci: taken over from the firmware (USB legacy support off)\n");
            } else pci_write8(e->pci, (u16)(eecp + 3), 1);
            pci_write32(e->pci, (u16)(eecp + 4), 0xE0000000u);   /* SMIs off, their status cleared */
        }
        eecp = (v >> 8) & 0xFF;
    }
}

static qh_t *dummy_qh(void)
{
    qh_t *q = (qh_t *)page_alloc(1);                         /* a page each: simple, there are 9 */
    if (!q) return NULL;
    q->link = LP_T; q->next = LP_T; q->alt = LP_T;
    q->info1 = 2u << 12;                                    /* high-speed, address 0, endpoint 0 */
    q->info2 = 1u << 30 | 1;
    q->token = TOK_HALT;                                    /* never executed */
    return q;
}

/* Off the firmware, stopped and reset. */
static int e_reset(ehc *e)
{
    bios_handoff(e);

    w32(e, USBINTR, 0);
    w32(e, USBCMD, r32(e, USBCMD) & ~(CMD_RS | CMD_PSE | CMD_ASE));
    for (int i = 0; i < 20 && !(r32(e, USBSTS) & STS_HALTED); i++) sleep_ms(1);
    w32(e, USBCMD, CMD_RESET);
    int i = 0;
    for (; i < 250 && (r32(e, USBCMD) & CMD_RESET); i++) sleep_ms(1);
    if (i == 250) { klog("usb", "ehci: controller reset failed\n"); return -1; }
    return 0;
}

/* The schedules are ready: go, ports routed to us and powered, interrupts on. */
static void e_run(ehc *e)
{
    if (e->hcc & 1) w32(e, CTRLDSSEG, 0);
    w32(e, PERIODICBASE, phys(e->frames));
    w32(e, ASYNCADDR, phys(e->async));
    w32(e, FRINDEX, 0);
    int i;
    u32 hcs = mmio_read32(e->cap + 4);
    w32(e, USBSTS, 0x3F);
    w32(e, USBINTR, STS_INT | STS_ERR | STS_PCD | STS_HSE | STS_IAA);
    w32(e, USBCMD, 8u << 16 | CMD_PSE | CMD_ASE | CMD_RS);  /* interrupt threshold 1 ms, 1024 frames */
    for (i = 0; i < 20 && (r32(e, USBSTS) & STS_HALTED); i++) sleep_ms(1);
    w32(e, CONFIGFLAG, 1);                                  /* every port routed to EHCI */
    sleep_ms(5);
    if (hcs & 0x10)                                         /* port power control */
        for (u32 p = 1; p <= e->nports; p++) {
            u32 v = r32(e, PORTSC(p));
            if (!(v & PS_PP)) w32(e, PORTSC(p), (v & ~PS_RWC) | PS_PP);
        }
    sleep_ms(20);
}

/* ---- S3 (usb.c) ---- */
static void e_stop(usb_hc *hc)
{
    ehc *e = hc->priv;
    w32(e, USBINTR, 0);
    w32(e, USBCMD, r32(e, USBCMD) & ~(CMD_RS | CMD_PSE | CMD_ASE));
    for (int i = 0; i < 20 && !(r32(e, USBSTS) & STS_HALTED); i++) sleep_ms(1);
}
static int e_start(usb_hc *hc)
{
    ehc *e = hc->priv;
    if (e_reset(e)) return -1;
    e_run(e);
    sleep_ms(100);
    return 0;
}

static int ehci_setup(pci_dev_t *pd)
{
    if (pd->driver_data) return 0;                          /* done already (ehci_before_companion) */
    if (!pd->bar[0] || (pd->bar_flags[0] & PCI_BAR_IO)) return -1;
    ehc *e = kzalloc(sizeof *e);
    if (!e) return -1;
    e->pci = pd;
    pci_enable(pd, 1);
    e->cap = pci_map_regs(pd, 0);
    if (!e->cap) { kfree(e); return -1; }
    e->op = e->cap + mmio_read32(e->cap) % 256;
    u32 hcs = mmio_read32(e->cap + 4);
    u16 version = (u16)(mmio_read32(e->cap) >> 16);
    e->hcc = mmio_read32(e->cap + 8);
    e->nports = hcs & 15; e->ncc = (hcs >> 12) & 15;
    kevent_init(&e->iaa_ev, 0, 0);
    kmutex_init(&e->iaa_lock);
    if (e_reset(e)) { kfree(e); return -1; }

    e->frames = (u32 *)page_alloc(1);
    e->async = dummy_qh();
    for (int k = 0; k < NSKEL; k++) e->skel[k] = dummy_qh();
    if (!e->frames || !e->async || !e->skel[NSKEL - 1]) { kfree(e); return -1; }
    e->async->link = phys(e->async) | LP_QH;
    e->async->info1 |= 1u << 15;                            /* head of the reclamation list */
    for (int k = 1; k < NSKEL; k++) e->skel[k]->link = phys(e->skel[k - 1]) | LP_QH;
    for (int f = 0; f < 1024; f++) {
        int k = f ? __builtin_ctz((u32)f) : NSKEL - 1;
        e->frames[f] = phys(e->skel[k < NSKEL ? k : NSKEL - 1]) | LP_QH;
    }

    char name[16];
    fmt_snprintf(name, sizeof name, "ehci%d", n_ehci++);
    e->hc = usb_hc_register(&ehci_ops, e, (int)e->nports, name);
    if (!e->hc) return -1;
    pd->driver_data = e;
    int vec = irq_register_pci(pd, ehci_irq, e);           /* MSI if it has it, else INTx */
    e->irqkind = vec < 0 ? "no interrupt (polled while busy)" : pci_find_cap(pd, 0x05) ? "MSI" : "INTx";
    e_run(e);
    usb_pm_register(e->hc, pd);
    fmt_snprintf(e->hc->info, sizeof e->hc->info, "PCI %02x:%02x.%x, EHCI %x.%02x, %u ports, %u companion controller(s), %s",
                 pd->bus, pd->dev, pd->fn, version >> 8, version & 0xFF, e->nports, e->ncc, e->irqkind);
    klog("usb", "%s: %s\n", name, e->hc->info);
    for (u32 p = 1; p <= e->nports; p++) usb_port_changed(e->hc, (int)p);
    usb_settle(4000);
    return 0;
}

static int ehci_probe(pci_dev_t *pd)
{
    if (pd->class_code != 0x0C || pd->subclass != 0x03 || pd->prog_if != 0x20) return -1;
    return ehci_setup(pd);
}

void ehci_before_companion(pci_dev_t *c)
{
    for (int i = 0; i < pci_count(); i++) {
        pci_dev_t *pd = pci_get(i);
        if (pd != c && pd->segment == c->segment && pd->bus == c->bus && pd->dev == c->dev &&
            pd->class_code == 0x0C && pd->subclass == 0x03 && pd->prog_if == 0x20 && !pd->driver && !pd->driver_data)
            ehci_setup(pd);
    }
}

static driver_t ehci_driver = { "ehci", NULL, ehci_probe };
KAPI_DRIVER(ehci_driver);
