/*
 * ohci.c - USB 1.1 host controllers of the OHCI kind (Open Host Controller
 * Interface): the low/full-speed companions of EHCI on AMD/ATI, NVIDIA,
 * SiS, ALi chipsets, Apple machines, many add-in cards; QEMU "-device
 * pci-ohci".
 *
 * Set-up: take the controller from the firmware (the SMM driver gives it
 * back on an ownership change request; a BIOS driver just loses it at the
 * reset), reset it, give it the HCCA and the list heads, go operational and
 * power the root ports. Interrupts: MSI if the function has it, else INTx
 * (the handler checks HcInterruptStatus: the line may be shared).
 *
 * Lists: every endpoint has an endpoint descriptor (ED) in one page with
 * its transfer descriptors (TDs). Control EDs hang after a dummy head on the
 * control list, bulk EDs on the bulk list; interrupt EDs after one of 6
 * skeleton EDs of the periodic tree (the HCCA's 32 entries: skeleton k is
 * reached every 2^k ms and leads to k-1 .. 0). Skeletons and list heads have
 * the skip bit, so the controller only follows them. A transfer is a chain
 * of TDs ending at the ED's dummy tail TD (the classic OHCI queue: the
 * dummy becomes the first TD and a new dummy is appended, then TailP moves);
 * a data TD covers up to 8 KB (two pages). Bulk/interrupt data toggles are
 * carried by the ED. A short IN packet in a TD that is not the last one is a
 * data underrun: the ED halts and we drop the rest of the chain, keeping
 * the toggle. The interrupt handler (writeback-done-head, root hub status
 * change) looks at the chains: waiters are woken, interrupt-IN TDs call the
 * class driver's callback and are queued again. Waiters also look
 * themselves every 50 ms while they wait; at idle nothing polls.
 *
 * Isochronous endpoints (audio): an ED in every frame with isochronous TDs, one
 * packet each and its frame number in it, up to 32 frames ahead.
 *
 * Root ports: connect changes come with the root hub status change
 * interrupt. Low-speed devices get the S bit in their EDs (the controller
 * sends PRE for those behind a full-speed hub).
 */
#include "usb.h"

#define NSKEL 6
#define BOUNCE 65536
#define TDMAX 8192

#define HcRevision 0x00
#define HcControl 0x04
#define HcCommandStatus 0x08
#define HcInterruptStatus 0x0C
#define HcInterruptEnable 0x10
#define HcInterruptDisable 0x14
#define HcHCCA 0x18
#define HcControlHeadED 0x20
#define HcControlCurrentED 0x24
#define HcBulkHeadED 0x28
#define HcBulkCurrentED 0x2C
#define HcFmInterval 0x34
#define HcFmNumber 0x3C
#define HcPeriodicStart 0x40
#define HcLSThreshold 0x44
#define HcRhDescriptorA 0x48
#define HcRhDescriptorB 0x4C
#define HcRhStatus 0x50
#define HcRhPortStatus(n) (0x54 + 4 * ((n) - 1))
#define CTL_PLE 4u
#define CTL_IE  8u
#define CTL_CLE 0x10u
#define CTL_BLE 0x20u
#define CTL_HCFS 0xC0u
#define CTL_OPER 0x80u
#define CTL_IR  0x100u
#define CS_HCR 1u
#define CS_CLF 2u
#define CS_BLF 4u
#define CS_OCR 8u
#define INT_SO   1u
#define INT_WDH  2u
#define INT_UE   0x10u
#define INT_RHSC 0x40u
#define INT_OC   0x40000000u
#define INT_MIE  0x80000000u
#define PS_CCS  1u
#define PS_PES  2u
#define PS_PRS  0x10u
#define PS_PPS  0x100u
#define PS_LSDA 0x200u
#define PS_CSC  0x10000u
#define PS_CHANGES 0x1F0000u

#define ED_SKIP (1u << 14)
#define ED_LS   (1u << 13)
#define ED_ISO  (1u << 15)
#define ED_H    1u
#define ED_C    2u
#define TD_R    (1u << 18)
#define TD_NOINT (7u << 21)
#define TD_CC(x) ((x) >> 28)
#define CC_STALL 4
#define CC_UNDERRUN 9
#define CC_NOTACCESSED 15
#define DP_SETUP 0
#define DP_OUT 1
#define DP_IN  2

typedef struct otd { volatile u32 info, cbp, next, be; u32 len, pad[3]; } otd_t;   /* 32 bytes */
typedef struct oed { volatile u32 info, tail, head, next; u32 pad[4]; } oed_t;    /* 32 bytes */

typedef struct oep {
    oed_t *ed;                              /* the ED, then the TDs (same page) */
    otd_t *td;
    int ntd;
    usb_ep *uep;
    usb_dev *ud;
    struct oep *next;
    int type, in, level, dummy;             /* dummy: index of the tail TD */
    int chain[24], nt, ctl;                 /* TD indexes of the transfer in flight */
    volatile int busy, done;
    int code;
    u32 actual;
    kevent_t ev;
    usb_intr_cb cb; void *ctx;
    u8 *ibuf; u16 ilen;
    volatile int running;
    int errs;
    u8 *bounce;
    kevent_t lock;
} oep;

#define NFR 32
typedef struct oitd { volatile u32 info, bp0, next, be; volatile u16 psw[8]; } oitd_t;                              /* 32 bytes */
typedef struct oiso {                       /* an isochronous endpoint: a ring of n + 1 TDs, one of them the empty tail */
    usb_ep *uep;
    const usb_iso_client *c;
    oed_t *ed;
    oitd_t *td;
    u8 *buf; u32 pages, stride;
    int in, n, fstep, head, tail, next, len[NFR + 1];
    struct oiso *more;
} oiso;

typedef struct odev { oep *ep0; oep *eps[32]; u8 *ctl_buf; volatile int users; } odev;

typedef struct ohc {
    usb_hc *hc;
    pci_dev_t *pci;
    volatile u8 *r;
    u32 *hcca;
    oed_t *skel[NSKEL], *ctl_head, *bulk_head;
    int nports;
    oep *eps;
    oiso *iso;
    spinlock_t lock;
    volatile u32 port_chg;
    kevent_t list_lock;
} ohc;

static int n_ohci;
static const usb_hc_ops ohci_ops;

static inline u32  r32(ohc *o, u32 off) { return mmio_read32(o->r + off); }
static inline void w32(ohc *o, u32 off, u32 v) { mmio_write32(o->r + off, v); }
static inline u32  phys(const volatile void *p) { return (u32)(u64)p; }
static inline void wmb(void) { __asm__ volatile("sfence" ::: "memory"); }

/* ---- lists ---------------------------------------------------------------------- */
static void ed_info(oep *p)
{
    usb_dev *ud = p->ud;
    u32 skip = p->ed->info & ED_SKIP;
    p->ed->info = (u32)(ud->hcaddr & 0x7F) | (u32)(p->uep->addr & 15) << 7 | (ud->speed == USB_SPEED_LOW ? ED_LS : 0) |
                  (u32)(p->uep->mps & 0x7FF) << 16 | skip;
}

static oep *ep_new(ohc *o, usb_dev *ud, usb_ep *e)
{
    oep *p = kzalloc(sizeof *p);
    u64 pg = page_alloc(1);
    if (!p || !pg) { kfree(p); if (pg) page_free(pg, 1); return NULL; }
    p->ed = (oed_t *)pg;
    p->td = (otd_t *)(pg + sizeof(oed_t));
    p->ntd = (int)((PAGE_SIZE - sizeof(oed_t)) / sizeof(otd_t)) - 1;  /* the last 32 bytes: setup packet */
    p->uep = e; p->ud = ud; p->type = e->type; p->in = (e->addr & 0x80) != 0;
    p->dummy = 0;
    p->ed->tail = phys(&p->td[0]);
    p->ed->head = phys(&p->td[0]);
    p->ed->next = 0;
    ed_info(p);
    kevent_init(&p->ev, 0, 0);
    kmutex_init(&p->lock);
    e->hcpriv = p;
    u64 f = spin_lock_irqsave(&o->lock);
    p->next = o->eps; o->eps = p;
    spin_unlock_irqrestore(&o->lock, f);
    return p;
}

static oed_t *list_of(ohc *o, oep *p)
{
    return p->type == USB_EP_INTR ? o->skel[p->level] : p->type == USB_EP_CONTROL ? o->ctl_head : o->bulk_head;
}

static void ed_link(ohc *o, oep *p)
{
    if (p->type == USB_EP_INTR) {
        int fr = usb_intr_frames(p->uep, 1 << (NSKEL - 1));
        p->level = 0;
        while ((1 << (p->level + 1)) <= fr) p->level++;
    }
    oed_t *h = list_of(o, p);
    u64 f = spin_lock_irqsave(&o->lock);
    p->ed->next = h->next;
    wmb();
    h->next = phys(p->ed);
    spin_unlock_irqrestore(&o->lock, f);
}

static void ed_unlink(ohc *o, oep *p)
{
    p->ed->info |= ED_SKIP;
    sleep_ms(2);
    oed_t *q = list_of(o, p);
    u64 f = spin_lock_irqsave(&o->lock);
    for (int guard = 0; guard < 4096 && q->next; guard++) {
        oed_t *n = (oed_t *)(u64)(q->next & ~15u);
        if (n == p->ed) { q->next = p->ed->next; break; }
        q = n;
    }
    spin_unlock_irqrestore(&o->lock, f);
    if (p->type == USB_EP_INTR) { sleep_ms(2); return; }
    /* the controller may hold the ED as its current one: stop the lists for a frame, forget it */
    kmutex_lock(&o->list_lock);
    u32 c = r32(o, HcControl);
    w32(o, HcControl, c & ~(CTL_CLE | CTL_BLE));
    sleep_ms(2);
    w32(o, HcControlCurrentED, 0);
    w32(o, HcBulkCurrentED, 0);
    w32(o, HcControl, r32(o, HcControl) | (c & (CTL_CLE | CTL_BLE)));
    kmutex_unlock(&o->list_lock);
}

/* Build a chain of n TDs ending at a new dummy: chain[0] is the old dummy. */
static void chain_alloc(oep *p, int n)
{
    int c = 0;
    p->chain[0] = p->dummy;
    for (int k = 1; k <= n; k++) {
        while (c == p->dummy) c++;
        p->chain[k] = c++;
    }
    p->nt = n;
}

static void td_set(oep *p, int k, int dp, int toggle, u32 buf, u32 len, int last_ok_short, int irq)
{
    otd_t *t = &p->td[p->chain[k]], *n = &p->td[p->chain[k + 1]];
    n->info = 0; n->cbp = 0; n->be = 0; n->next = 0;
    t->cbp = len ? buf : 0;
    t->be = len ? buf + len - 1 : 0;
    t->next = phys(n);
    t->len = len;
    t->info = (u32)CC_NOTACCESSED << 28 | (u32)toggle << 24 | (irq ? 0 : TD_NOINT) | (u32)dp << 19 | (last_ok_short ? TD_R : 0);
}

/* Hand the chain to the controller: TailP moves to the new dummy. */
static void chain_go(ohc *o, oep *p)
{
    wmb();
    p->dummy = p->chain[p->nt];
    p->ed->tail = phys(&p->td[p->dummy]);
    if (p->type == USB_EP_CONTROL) w32(o, HcCommandStatus, CS_CLF);
    else if (p->type == USB_EP_BULK) w32(o, HcCommandStatus, CS_BLF);
}

/* Is the chain finished? (lock held) */
static int chain_check(oep *p)
{
    u32 actual = 0;
    int halted = (p->ed->head & ED_H) != 0;
    for (int k = 0; k < p->nt; k++) {
        otd_t *t = &p->td[p->chain[k]];
        u32 cc = TD_CC(t->info);
        if (cc >= 14) {                                     /* not done yet */
            if (halted) break;
            return 0;
        }
        u32 got = t->len;
        if (t->cbp && t->len) got = t->len - (t->be - t->cbp + 1);
        if (cc == 0 || cc == CC_UNDERRUN) {
            actual += got;                                  /* (the setup stage has len 0) */
            if (cc == CC_UNDERRUN || (got < t->len && p->type != USB_EP_CONTROL)) { p->code = 0; p->actual = actual; return 1; }
            continue;
        }
        p->code = cc == CC_STALL ? USB_ESTALL : USB_EIO;
        p->actual = actual;
        return 1;
    }
    if (halted) { p->code = USB_EIO; p->actual = actual; return 1; }
    p->code = 0;
    p->actual = actual;
    return 1;
}

/* After a transfer: drop what is left of the chain (the ED is halted, skipped or idle). */
static void ed_clean(oep *p, int reset_toggle)
{
    u32 c = reset_toggle ? 0 : (p->ed->head & ED_C);
    p->ed->head = phys(&p->td[p->dummy]) | c;
    wmb();
}

static void intr_recover(void *arg);

static void intr_queue(oep *p)
{
    chain_alloc(p, 1);
    td_set(p, 0, DP_IN, 0, phys(p->ibuf), p->ilen, 1, 1);
}

/* ---- isochronous (o->lock held) ---- */
static void iso_put(ohc *o, oiso *s)
{
    int k = s->tail, now = (int)(r32(o, HcFmNumber) & 0xFFFF);
    s16 ahead = (s16)(s->next - now);
    if (ahead < 2 || ahead > 256) s->next = (now + 3) & 0xFFFF;
    oitd_t *t = &s->td[k], *nx = &s->td[(k + 1) % (s->n + 1)];
    u8 *b = s->buf + (u32)k * s->stride;
    int len = s->in ? s->uep->mps : s->c->fill(s->c->ctx, b, s->uep->mps);
    if (len <= 0) { len = 1; b[0] = 0; }                               /* (an empty packet cannot be said here; audio never asks for one) */
    s->len[k] = len;
    t->bp0 = phys(b) & ~0xFFFu;
    t->be = phys(b) + (u32)len - 1;
    t->psw[0] = (u16)(0xE000 | (phys(b) & 0xFFF));
    t->next = phys(nx);
    t->info = (u32)CC_NOTACCESSED << 28 | (u32)s->next;               /* one packet, interrupt at once */
    s->next = (s->next + s->fstep) & 0xFFFF;
    wmb();
    s->tail = (k + 1) % (s->n + 1);
    s->ed->tail = phys(nx);
}
static void iso_scan(ohc *o)
{
    for (oiso *s = o->iso; s; s = s->more) {
        for (int g = 0; g <= NFR && s->head != s->tail; g++) {
            oitd_t *t = &s->td[s->head];
            if (TD_CC(t->info) >= 14) break;
            u16 w = t->psw[0];
            int cc = w >> 12, len = w & 0x7FF;
            if (TD_CC(t->info) == 8) cc = 8;                         /* it came too late for its frame */
            if (s->in) s->c->done(s->c->ctx, s->buf + (u32)s->head * s->stride, cc == 0 || cc == CC_UNDERRUN ? (len > s->uep->mps ? s->uep->mps : len) : -1);
            else s->c->done(s->c->ctx, NULL, cc == 0 ? s->len[s->head] : -1);
            s->head = (s->head + 1) % (s->n + 1);
            iso_put(o, s);
        }
        if (s->ed->head & ED_H) s->ed->head &= ~ED_H;
    }
}

static void scan(ohc *o)
{
    u64 f = spin_lock_irqsave(&o->lock);
    if (o->iso) iso_scan(o);
    for (oep *p = o->eps; p; p = p->next) {
        if (p->busy && !p->done) {
            if (chain_check(p)) { p->done = 1; kevent_set(&p->ev); }
        } else if (p->running) {
            if (!chain_check(p)) continue;
            if (p->code == 0 && !(p->ed->head & ED_H)) {
                p->errs = 0;
                p->cb(p->uep, p->ctx, p->ibuf, (int)p->actual);
                if (p->running) { intr_queue(p); chain_go(o, p); }
            } else {
                p->running = 0;
                p->cb(p->uep, p->ctx, NULL, -1);
                if (!p->ud->gone) usb_defer(intr_recover, p);
            }
        }
    }
    spin_unlock_irqrestore(&o->lock, f);
}

static void ohci_irq(int vec, void *arg)
{
    (void)vec;
    ohc *o = arg;
    u32 st = r32(o, HcInterruptStatus);
    if (st == 0xFFFFFFFFu) return;
    st &= r32(o, HcInterruptEnable) & ~INT_MIE;
    if (!st) return;                                        /* not ours (shared line) */
    if (st & INT_WDH) o->hcca[0x84 / 4] = 0;                /* done head: we look at the TDs themselves */
    w32(o, HcInterruptStatus, st);
    if (o->hc) o->hc->irqs++;
    if (st & INT_RHSC)
        for (int p = 1; p <= o->nports; p++) {
            u32 v = r32(o, HcRhPortStatus(p));
            if (!(v & PS_CHANGES)) continue;
            if (v & PS_CSC) __atomic_fetch_or(&o->port_chg, 1u << p, __ATOMIC_SEQ_CST);
            w32(o, HcRhPortStatus(p), v & PS_CHANGES);
            usb_port_changed(o->hc, p);
        }
    if (st & (INT_WDH | INT_UE)) scan(o);
}

static int owait(ohc *o, oep *p, u32 ms)
{
    u64 end = tick_ms() + ms;
    while (!p->done) {
        u64 now = tick_ms();
        if (now >= end) return 0;
        u64 left = end - now;
        if (kevent_wait(&p->ev, left < 50 ? left : 50) != 0 && !p->done) scan(o);
    }
    return 1;
}

static int run_chain(ohc *o, oep *p, u32 timeout)
{
    usb_dev *ud = p->ud;
    odev *d = ud->hcpriv;
    u64 f = spin_lock_irqsave(&o->lock);
    if (ud->gone) { spin_unlock_irqrestore(&o->lock, f); return USB_EGONE; }
    d->users++;
    p->done = 0; p->code = 0; p->actual = 0;
    kevent_reset(&p->ev);
    p->busy = 1;
    chain_go(o, p);
    spin_unlock_irqrestore(&o->lock, f);
    int ok = owait(o, p, timeout);
    if (!ok) {                                              /* skip the ED, then drop the chain */
        p->ed->info |= ED_SKIP;
        sleep_ms(2);
    }
    f = spin_lock_irqsave(&o->lock);
    if (!ok && !p->done && chain_check(p)) { p->done = 1; ok = 1; }
    p->busy = 0;
    int r = !ok ? USB_ETIMEOUT : p->code ? p->code : (int)p->actual;
    if (ud->gone) r = USB_EGONE;
    else {
        ed_clean(p, p->code == USB_ESTALL || (p->code && p->type != USB_EP_CONTROL));
        p->ed->info &= ~ED_SKIP;
    }
    d->users--;
    spin_unlock_irqrestore(&o->lock, f);
    return r;
}

static int o_control(usb_dev *ud, const u8 setup[8], void *data, u16 len, u32 timeout)
{
    ohc *o = ud->hc->priv;
    odev *d = ud->hcpriv;
    oep *p = d ? d->ep0 : NULL;
    if (!p || len > PAGE_SIZE) return USB_EIO;
    int in = setup[0] & 0x80;
    u8 *buf = d->ctl_buf, *sp = (u8 *)p->ed + PAGE_SIZE - 32;
    memcpy(sp, setup, 8);
    if (!in && len) memcpy(buf, data, len);
    ed_info(p);                                             /* address / max packet may have changed (idle ED) */
    p->ctl = 1;
    chain_alloc(p, len ? 3 : 2);
    int k = 0;
    td_set(p, k++, DP_SETUP, 2, phys(sp), 8, 0, 0);
    if (len) td_set(p, k++, in ? DP_IN : DP_OUT, 3, phys(buf), len, 1, 0);
    td_set(p, k, len && in ? DP_OUT : DP_IN, 3, 0, 0, 0, 1);
    p->td[p->chain[0]].len = 0;                             /* the setup stage is not data */
    int r = run_chain(o, p, timeout);
    if (r > 0 && in) memcpy(data, buf, (u32)r);
    return r;
}

static int o_bulk(usb_ep *e, void *data, u32 len, u32 timeout)
{
    oep *p = e->hcpriv;
    usb_dev *ud = e->dev;
    ohc *o = ud->hc->priv;
    if (!p || kmutex_lock(&p->lock)) return USB_EIO;
    if (!p->bounce && !(p->bounce = (u8 *)page_alloc(BOUNCE / PAGE_SIZE))) { kmutex_unlock(&p->lock); return USB_ENOMEM; }
    u32 done = 0;
    int r = 0;
    p->ctl = 0;
    do {
        u32 n = len - done > BOUNCE ? BOUNCE : len - done;
        if (!p->in) memcpy(p->bounce, (u8 *)data + done, n);
        int nt = n ? (int)((n + TDMAX - 1) / TDMAX) : 1;
        chain_alloc(p, nt);
        for (int k = 0; k < nt; k++) {
            u32 off = (u32)k * TDMAX, l = n - off > TDMAX ? TDMAX : n - off;
            td_set(p, k, p->in ? DP_IN : DP_OUT, 0, phys(p->bounce) + off, l, k == nt - 1, k == nt - 1);
        }
        r = run_chain(o, p, timeout);
        if (r < 0) break;
        if (p->in) memcpy((u8 *)data + done, p->bounce, (u32)r);
        done += (u32)r;
        if ((u32)r < n) break;
    } while (done < len);
    kmutex_unlock(&p->lock);
    return r < 0 ? r : (int)done;
}

static int o_intr_start(usb_ep *e, u16 len, usb_intr_cb cb, void *ctx)
{
    oep *p = e->hcpriv;
    usb_dev *ud = e->dev;
    ohc *o = ud->hc->priv;
    if (!p || !p->in || !len || len > 1023 || p->running) return USB_EIO;
    if (!p->ibuf && !(p->ibuf = (u8 *)page_alloc(1))) return USB_ENOMEM;
    p->ilen = len; p->cb = cb; p->ctx = ctx; p->ctl = 0;
    u64 f = spin_lock_irqsave(&o->lock);
    if (ud->gone) { spin_unlock_irqrestore(&o->lock, f); return USB_EGONE; }
    intr_queue(p);
    p->running = 1;
    chain_go(o, p);
    spin_unlock_irqrestore(&o->lock, f);
    return 0;
}

static void intr_recover(void *arg)
{
    oep *p = arg;
    usb_dev *ud = p->ud;
    ohc *o = ud->hc->priv;
    if (ud->gone || ++p->errs > 5) { if (!ud->gone) klog("usb", "device %d: endpoint %02x keeps failing; stopped\n", ud->id, p->uep->addr); return; }
    sleep_ms(10 + 40 * (u64)p->errs);                       /* back off: an unplug is noticed meanwhile */
    usb_clear_halt(p->uep);
    u64 f = spin_lock_irqsave(&o->lock);
    ed_clean(p, 1);
    if (!ud->gone) { intr_queue(p); p->running = 1; chain_go(o, p); }
    spin_unlock_irqrestore(&o->lock, f);
}

/* ---- devices ---------------------------------------------------------------------- */
static int o_dev_add(usb_dev *ud)
{
    ohc *o = ud->hc->priv;
    odev *d = kzalloc(sizeof *d);
    if (!d) return -1;
    ud->hcpriv = d;
    ud->ep0.mps = 8;
    d->ctl_buf = (u8 *)page_alloc(1);
    if (!d->ctl_buf || !(d->ep0 = ep_new(o, ud, &ud->ep0))) return -1;
    ed_link(o, d->ep0);
    return usb_set_address(ud);
}

static int o_ep0_mps(usb_dev *ud, u16 mps) { ud->ep0.mps = mps; return 0; }

static int o_configure(usb_dev *ud)
{
    ohc *o = ud->hc->priv;
    odev *d = ud->hcpriv;
    for (int i = 0; i < ud->n_eps; i++) {
        usb_ep *e = &ud->eps[i];
        if (e->type != USB_EP_BULK && e->type != USB_EP_INTR) continue;
        int idx = (e->addr & 15) | (e->addr & 0x80 ? 16 : 0);
        if (d->eps[idx]) continue;
        oep *p = ep_new(o, ud, e);
        if (!p) return -1;
        d->eps[idx] = p;
        ed_link(o, p);
    }
    return 0;
}

static void iso_stop(ohc *o, oiso *s)
{
    u64 f = spin_lock_irqsave(&o->lock);
    for (oiso **pp = &o->iso; *pp; pp = &(*pp)->more) if (*pp == s) {
        *pp = s->more;
        s->ed->info |= ED_SKIP;
        for (oed_t *q = o->skel[0]; q && q->next; q = (oed_t *)(u64)(q->next & ~15u))
            if ((q->next & ~15u) == phys(s->ed)) { q->next = s->ed->next; break; }
        break;
    }
    spin_unlock_irqrestore(&o->lock, f);
}
static void iso_free(oiso *s)
{
    if (s->ed) page_free(phys(s->ed), 1);
    if (s->buf) page_free(phys(s->buf), s->pages);
    kfree(s);
}
static int o_iso_open(usb_ep *uep, int packets, const usb_iso_client *c)
{
    usb_dev *ud = uep->dev;
    ohc *o = ud->hc->priv;
    if (uep->hcpriv || uep->mps > 1023) return USB_EIO;
    oiso *s = kzalloc(sizeof *s);
    if (!s) return USB_ENOMEM;
    int b = uep->interval < 1 ? 1 : uep->interval > 5 ? 5 : uep->interval;
    s->uep = uep; s->c = c; s->in = uep->addr >> 7; s->fstep = 1 << (b - 1); s->stride = 1024;
    s->n = packets < 8 ? 8 : packets > NFR ? NFR : packets;
    s->ed = (oed_t *)page_alloc(1);
    s->pages = (u32)((u64)(s->n + 1) * s->stride / PAGE_SIZE) + 1;
    s->buf = (u8 *)page_alloc(s->pages);
    if (!s->ed || !s->buf) { iso_free(s); return USB_ENOMEM; }
    s->td = (oitd_t *)(s->ed + 1);
    s->ed->head = s->ed->tail = phys(&s->td[0]);
    s->ed->info = (u32)(ud->hcaddr & 0x7F) | (u32)(uep->addr & 15) << 7 | (s->in ? 2u : 1u) << 11 | ED_ISO | (u32)(uep->mps & 0x7FF) << 16;
    u64 f = spin_lock_irqsave(&o->lock);
    int gone = ud->gone;
    if (!gone) {
        uep->hcpriv = s;
        s->next = (int)(r32(o, HcFmNumber) & 0xFFFF) + 3;
        for (int k = 0; k < s->n; k++) iso_put(o, s);
        s->ed->next = o->skel[0]->next;
        wmb();
        o->skel[0]->next = phys(s->ed);
        s->more = o->iso; o->iso = s;
    }
    spin_unlock_irqrestore(&o->lock, f);
    if (gone) { iso_free(s); return USB_EGONE; }
    return 0;
}
static void o_iso_close(usb_ep *uep)
{
    oiso *s = uep->hcpriv;
    if (!s) return;
    iso_stop(uep->dev->hc->priv, s);
    uep->hcpriv = NULL;
    sleep_ms(3);
    iso_free(s);
}

static int o_hub_set(usb_dev *ud, int nports, int ttt, int mtt) { (void)ud; (void)nports; (void)ttt; (void)mtt; return 0; }

static void o_dev_gone(usb_dev *ud)
{
    ohc *o = ud->hc->priv;
    for (oiso *s = o->iso, *n; s; s = n) { n = s->more; if (s->uep->dev == ud) iso_stop(o, s); }
    u64 f = spin_lock_irqsave(&o->lock);
    ud->gone = 1;
    for (oep *p = o->eps; p; p = p->next) {
        if (p->ud != ud) continue;
        p->running = 0;
        p->ed->info |= ED_SKIP;
        if (p->busy && !p->done) { p->code = USB_EGONE; p->done = 1; kevent_set(&p->ev); }
    }
    spin_unlock_irqrestore(&o->lock, f);
}

static void o_dev_remove(usb_dev *ud)
{
    ohc *o = ud->hc->priv;
    odev *d = ud->hcpriv;
    o_dev_gone(ud);
    usb_free_address(ud);
    if (!d) return;
    for (int i = 0; i < 5000 && d->users; i++) sleep_ms(1);
    for (oep *p = o->eps; p; p = p->next) if (p->ud == ud) { usb_defer_cancel(p); ed_unlink(o, p); }
    if (d->users) { klog("usb", "device %d: still in use; its memory is kept\n", ud->id); return; }
    u64 f = spin_lock_irqsave(&o->lock);
    oep *mine = NULL;
    for (oep **pp = &o->eps; *pp; ) {
        oep *p = *pp;
        if (p->ud == ud) { *pp = p->next; p->next = mine; mine = p; } else pp = &p->next;
    }
    spin_unlock_irqrestore(&o->lock, f);
    while (mine) {
        oep *p = mine;
        mine = p->next;
        page_free(phys(p->ed), 1);
        if (p->ibuf) page_free(phys(p->ibuf), 1);
        if (p->bounce) page_free(phys(p->bounce), BOUNCE / PAGE_SIZE);
        if (p->uep) p->uep->hcpriv = NULL;
        kfree(p);
    }
    if (d->ctl_buf) page_free(phys(d->ctl_buf), 1);
    ud->hcpriv = NULL;
    kfree(d);
}

/* ---- root ports ---------------------------------------------------------------------- */
static int o_port_status(usb_hc *hc, int port, int *changed)
{
    ohc *o = hc->priv;
    u32 v = r32(o, HcRhPortStatus(port));
    u32 latched = __atomic_fetch_and(&o->port_chg, ~(1u << port), __ATOMIC_SEQ_CST) & (1u << port);
    *changed = latched || (v & PS_CSC);
    if (v & PS_CHANGES) w32(o, HcRhPortStatus(port), v & PS_CHANGES);
    return (v & PS_CCS) != 0;
}

static int o_port_reset(usb_hc *hc, int port)
{
    ohc *o = hc->priv;
    u32 v = r32(o, HcRhPortStatus(port));
    if (!(v & PS_CCS)) return -1;
    w32(o, HcRhPortStatus(port), PS_PRS);                   /* SetPortReset */
    for (int i = 0; i < 50; i++) { sleep_ms(10); v = r32(o, HcRhPortStatus(port)); if (!(v & PS_PRS)) break; }
    sleep_ms(10);
    v = r32(o, HcRhPortStatus(port));
    if (!(v & PS_CCS) || (v & PS_PRS)) return -1;
    if (!(v & PS_PES)) { w32(o, HcRhPortStatus(port), PS_PES); sleep_ms(5); v = r32(o, HcRhPortStatus(port)); }  /* SetPortEnable */
    if (!(v & PS_PES)) return -1;
    return (v & PS_LSDA) ? USB_SPEED_LOW : USB_SPEED_FULL;
}

static void o_stop(usb_hc *hc);
static int o_start(usb_hc *hc);

static const usb_hc_ops ohci_ops = {
    o_port_status, o_port_reset, o_dev_add, o_ep0_mps, o_configure, o_hub_set,
    o_control, o_bulk, o_intr_start, o_dev_gone, o_dev_remove, o_iso_open, o_iso_close, o_stop, o_start,
};

/* ---- set-up ------------------------------------------------------------------------- */
/* Off the firmware, reset, running on our lists (interrupts still off), ports powered. */
static int o_reset(ohc *o)
{
    u32 ctl = r32(o, HcControl);
    if (ctl & CTL_IR) {                                     /* an SMM driver owns it: ask for it */
        w32(o, HcInterruptEnable, INT_OC);
        w32(o, HcCommandStatus, CS_OCR);
        int i = 0;
        for (; i < 100 && (r32(o, HcControl) & CTL_IR); i++) sleep_ms(10);
        if (i == 100) { klog("usb", "ohci: firmware (SMM) did not let go of the controller; taking it\n"); w32(o, HcControl, r32(o, HcControl) & ~CTL_IR); }
        else klog("usb", "ohci: taken over from the firmware (SMM)\n");
    }
    w32(o, HcInterruptDisable, 0xFFFFFFFFu);
    u32 fi = r32(o, HcFmInterval) & 0x3FFF;
    if (fi < 11000 || fi > 13000) fi = 11999;
    w32(o, HcControl, 0);                                   /* USB reset state: bus reset to the ports */
    sleep_ms(50);
    w32(o, HcCommandStatus, CS_HCR);
    int i = 0;
    for (; i < 1000 && (r32(o, HcCommandStatus) & CS_HCR); i++) udelay(10);
    if (i == 1000) { klog("usb", "ohci: controller reset failed\n"); return -1; }
    /* the controller is suspended now and must go operational within 2 ms */

    w32(o, HcHCCA, phys(o->hcca));
    w32(o, HcControlHeadED, phys(o->ctl_head));
    w32(o, HcBulkHeadED, phys(o->bulk_head));
    w32(o, HcControlCurrentED, 0);
    w32(o, HcBulkCurrentED, 0);
    u32 fsmps = (6 * (fi - 210)) / 7;
    w32(o, HcFmInterval, ((r32(o, HcFmInterval) & 0x80000000u) ^ 0x80000000u) | fsmps << 16 | fi);
    w32(o, HcPeriodicStart, fi * 9 / 10);
    w32(o, HcLSThreshold, 0x628);
    w32(o, HcInterruptStatus, 0xFFFFFFFFu);
    w32(o, HcControl, 3u | CTL_PLE | CTL_IE | CTL_CLE | CTL_BLE | CTL_OPER);   /* control:bulk 4:1, operational */

    u32 rha = r32(o, HcRhDescriptorA);
    o->nports = (int)(rha & 0xFF);
    if (o->nports > 15) o->nports = 15;
    if (!(rha & (1u << 9))) {                               /* power switched ports: power them */
        if (rha & (1u << 8)) for (int p = 1; p <= o->nports; p++) w32(o, HcRhPortStatus(p), PS_PPS);
        else w32(o, HcRhStatus, 1u << 16);                  /* SetGlobalPower */
    }
    u32 potpgt = (rha >> 24) * 2;
    sleep_ms(potpgt < 20 ? 20 : potpgt);
    return 0;
}

/* ---- S3 (usb.c) ---- */
static void o_stop(usb_hc *hc)
{
    ohc *o = hc->priv;
    w32(o, HcInterruptDisable, 0xFFFFFFFFu);
    w32(o, HcControl, 0);                                   /* USB reset state: no lists, no DMA */
    sleep_ms(2);
}
static int o_start(usb_hc *hc)
{
    ohc *o = hc->priv;
    if (o_reset(o)) return -1;
    w32(o, HcInterruptStatus, 0xFFFFFFFFu);
    w32(o, HcInterruptEnable, INT_MIE | INT_WDH | INT_UE | INT_RHSC);
    sleep_ms(100);
    return 0;
}

static int ohci_probe(pci_dev_t *pd)
{
    if (pd->class_code != 0x0C || pd->subclass != 0x03 || pd->prog_if != 0x10) return -1;
    if (!pd->bar[0] || (pd->bar_flags[0] & PCI_BAR_IO)) return -1;
    ehci_before_companion(pd);
    ohc *o = kzalloc(sizeof *o);
    if (!o) return -1;
    o->pci = pd;
    pci_enable(pd, 1);
    o->r = pci_map_regs(pd, 0);
    if (!o->r) { kfree(o); return -1; }
    kmutex_init(&o->list_lock);
    u32 rev = r32(o, HcRevision) & 0xFF;
    /* the HCCA and the list heads */
    {
        u64 mem = page_alloc(2);
        if (!mem) { kfree(o); return -1; }
        o->hcca = (u32 *)mem;
        for (int k = 0; k < NSKEL + 2; k++) {
            oed_t *ed = (oed_t *)(mem + PAGE_SIZE + 32 * (u64)k);
            ed->info = ED_SKIP;
            if (k < NSKEL) o->skel[k] = ed;
        }
        o->ctl_head = (oed_t *)(mem + PAGE_SIZE + 32 * NSKEL);
        o->bulk_head = (oed_t *)(mem + PAGE_SIZE + 32 * (NSKEL + 1));
        for (int k = 1; k < NSKEL; k++) o->skel[k]->next = phys(o->skel[k - 1]);
        for (int f = 0; f < 32; f++) {
            int k = f ? __builtin_ctz((u32)f) : NSKEL - 1;
            o->hcca[f] = phys(o->skel[k < NSKEL ? k : NSKEL - 1]);
        }
    }
    if (o_reset(o)) { kfree(o); return -1; }

    char name[16];
    fmt_snprintf(name, sizeof name, "ohci%d", n_ohci++);
    o->hc = usb_hc_register(&ohci_ops, o, o->nports, name);
    if (!o->hc) return -1;
    int vec = irq_register_pci(pd, ohci_irq, o);
    w32(o, HcInterruptStatus, 0xFFFFFFFFu);
    w32(o, HcInterruptEnable, INT_MIE | INT_WDH | INT_UE | INT_RHSC);
    usb_pm_register(o->hc, pd);
    fmt_snprintf(o->hc->info, sizeof o->hc->info, "PCI %02x:%02x.%x, OHCI %u.%u, %d ports, %s",
                 pd->bus, pd->dev, pd->fn, rev >> 4, rev & 15, o->nports,
                 vec < 0 ? "no interrupt (polled while busy)" : pci_find_cap(pd, 0x05) ? "MSI" : "INTx");
    klog("usb", "%s: %s\n", name, o->hc->info);
    for (int p = 1; p <= o->nports; p++) usb_port_changed(o->hc, p);
    usb_settle(4000);
    return 0;
}

static driver_t ohci_driver = { "ohci", NULL, ohci_probe };
KAPI_DRIVER(ohci_driver);
