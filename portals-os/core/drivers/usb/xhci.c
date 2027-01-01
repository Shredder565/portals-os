/*
 * xhci.c - USB host controllers of the xHCI kind (eXtensible Host
 * Controller Interface 1.x): QEMU "-device qemu-xhci", VirtualBox's USB 3
 * controller, and every PC since about 2012 (USB 1.1, 2.0 and 3.x devices
 * all go through it).
 *
 * Set-up: take the controller from the firmware (USB legacy support
 * capability: BIOS/OS semaphores, SMIs off), stop and reset it, give it the
 * device context base address array (+ scratchpad pages), a command ring
 * and an event ring for interrupter 0 (one segment), turn on MSI-X (or MSI,
 * or the shared INTx line) and run. The supported-protocol capabilities say
 * which root ports are USB 2 and which USB 3.
 *
 * Rings are one page each (255 TRBs + a link TRB back to the start). Every
 * transfer descriptor (TD) is one TRB - control transfers are the usual
 * setup/data/status stages - so the event for a TD's last TRB ends it.
 * Bulk data goes through a 64 KB bounce buffer per endpoint that never
 * crosses a 64 KB boundary (one TRB may not); class drivers can hand us any
 * kernel memory.
 *
 * The interrupt handler walks the event ring: command completions and
 * synchronous transfers wake their waiter (a kevent), port status changes
 * go to the USB thread (usb.c), and finished interrupt-IN TDs call the
 * class driver's callback and are queued again (4 per endpoint). A halted
 * interrupt endpoint is reset from the USB thread. Isochronous endpoints (audio)
 * keep their packets - one TD each, "start as soon as possible" - queued the
 * same way: every event ends all TDs up to its own, and as many new ones go on
 * the ring. Waiters also look at the
 * event ring themselves every 50 ms while they wait, in case an interrupt
 * got lost; at idle nothing polls.
 */
#include "usb.h"

#define RING_TRBS 256
#define EVT_TRBS  256
#define NPEND     4                  /* synchronous TDs per endpoint (1 in practice) / interrupt TDs queued */
#define IBUF_STRIDE 1024
#define BOUNCE    65536

#define ISO_MAX   192                /* isochronous packets queued per endpoint (the ring holds 255) */

#define TRB_NORMAL 1
#define TRB_SETUP  2
#define TRB_DATA   3
#define TRB_STATUS 4
#define TRB_ISOCH  5
#define TRB_LINK   6
#define TRB_ENABLE_SLOT  9
#define TRB_DISABLE_SLOT 10
#define TRB_ADDRESS_DEV  11
#define TRB_CONFIG_EP    12
#define TRB_EVAL_CTX     13
#define TRB_RESET_EP     14
#define TRB_STOP_EP      15
#define TRB_SET_DEQ      16
#define TRB_EV_TRANSFER  32
#define TRB_EV_CMD       33
#define TRB_EV_PORT      34
#define TRB_C   1u
#define TRB_TC  2u
#define TRB_ISP (1u << 2)
#define TRB_IOC (1u << 5)
#define TRB_IDT (1u << 6)
#define TRB_TYPE(t) ((u32)(t) << 10)

#define CC_SUCCESS 1
#define CC_STALL   6
#define CC_SHORT   13
#define CC_UNDERRUN 14
#define CC_OVERRUN 15
#define CC_GONE    (-100)           /* ours: the device was unplugged */

#define USBCMD 0x00
#define USBSTS 0x04
#define PAGESIZE 0x08
#define CRCR   0x18
#define DCBAAP 0x30
#define CONFIG 0x38
#define PORTSC(n) (0x400 + 0x10 * ((n) - 1))
#define CMD_RS 1u
#define CMD_HCRST 2u
#define CMD_INTE 4u
#define CMD_HSEE 8u
#define STS_HCH 1u
#define STS_EINT 8u
#define STS_CNR (1u << 11)
#define PS_CCS 1u
#define PS_PED 2u
#define PS_PR  0x10u
#define PS_PP  0x200u
#define PS_CSC (1u << 17)
#define PS_WRC (1u << 19)
#define PS_PRC (1u << 21)
#define PS_WPR (1u << 31)
#define PS_CHANGES 0x00FE0000u
#define PS_KEEP    0x0E00C3E0u       /* RW bits written back unchanged (link state, power, indicator, wake) */
#define IR0 0x20                     /* interrupter 0 in the runtime registers */

typedef struct { volatile u64 param; volatile u32 status, control; } trb_t;
typedef struct { trb_t *trb; u64 phys; u32 enq, cycle; } xring;

typedef struct xfer {
    u64 data_trb, last;              /* control data stage (short packets); the TRB that ends the TD */
    u32 len, actual;
    volatile int done;
    int code, idx;
    kevent_t ev;
} xfer;

typedef struct xep {
    xring ring;
    u8 dci, in, errs;
    usb_ep *uep;
    xfer *pend[NPEND];
    usb_intr_cb cb; void *ctx;       /* interrupt IN polling */
    u8 *ibuf; u16 ilen;
    volatile int running;
    xfer itd[NPEND];
    u8 *bounce; u64 bounce_base;     /* bulk */
    kevent_t lock;
    const usb_iso_client *iso;       /* isochronous: packets in flight, in order */
    u8 *iso_buf; u32 iso_pages, iso_stride, iso_max, iso_burst; int iso_n, iso_ioc;
    struct { u16 trb, slot, len; } iq[ISO_MAX]; u32 iq_h, iq_t;
} xep;

typedef struct xdev {
    usb_dev *ud;
    u8 *out_ctx, *in_ctx, *ctl_buf;
    xep *ep[32];                     /* by device context index (1 = EP0) */
    volatile int users;
} xdev;

typedef struct xhc {
    usb_hc *hc;
    pci_dev_t *pci;
    volatile u8 *cap, *op, *rt, *db;
    u32 max_slots, max_ports, csz, hcc1;
    u64 *dcbaa;
    xring cmd;
    trb_t *evt; u64 evt_phys, *erst; u32 evt_deq, evt_cycle;
    spinlock_t lock;
    kevent_t cmd_lock, cmd_ev;
    volatile int cmd_done; int cmd_code, cmd_slot; u64 cmd_trb;
    xdev *slots[256];
    u8 proto[256], slot_type[256];
    int vector;
    const char *irqkind;
} xhc;

static int n_xhci;
static const usb_hc_ops xhci_ops;

static inline u32  r32(volatile u8 *b, u32 o) { return mmio_read32(b + o); }
static inline void w32(volatile u8 *b, u32 o, u32 v) { mmio_write32(b + o, v); }
static inline void w64(volatile u8 *b, u32 o, u64 v) { w32(b, o, (u32)v); w32(b, o + 4, (u32)(v >> 32)); }
static u32 *ctx(xhc *x, u8 *base, int i) { return (u32 *)(base + i * x->csz); }
static void doorbell(xhc *x, int slot, int target) { mb(); w32(x->db, (u32)slot * 4, (u32)target); }

static void *dma_page(void) { return (void *)page_alloc(1); }   /* below 4 GB: pointer == physical */

static int ring_init(xring *r)
{
    r->trb = dma_page();
    r->phys = (u64)r->trb; r->enq = 0; r->cycle = 1;
    return r->trb ? 0 : -1;
}

/* Put one TRB on a ring (caller holds x->lock); returns its physical address. */
static u64 ring_push(xring *r, u64 param, u32 status, u32 control)
{
    trb_t *t = &r->trb[r->enq];
    t->param = param; t->status = status;
    __asm__ volatile("" ::: "memory");
    t->control = (control & ~TRB_C) | r->cycle;
    u64 at = r->phys + (u64)r->enq * 16;
    if (++r->enq == RING_TRBS - 1) {
        trb_t *l = &r->trb[RING_TRBS - 1];
        l->param = r->phys; l->status = 0;
        __asm__ volatile("" ::: "memory");
        l->control = TRB_TYPE(TRB_LINK) | TRB_TC | r->cycle;
        r->enq = 0; r->cycle ^= 1;
    }
    return at;
}

/* ---- events ----------------------------------------------------------- */
static void td_done(xep *ep, int i, int code)
{
    xfer *t = ep->pend[i];
    ep->pend[i] = NULL;
    t->code = code; t->done = 1;
    kevent_set(&t->ev);
}

static void iqueue(xep *ep, xfer *t)
{
    t->done = 0;
    t->last = ring_push(&ep->ring, (u64)(ep->ibuf + t->idx * IBUF_STRIDE), ep->ilen,
                        TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
}

static void intr_recover(void *arg);

/* ---- isochronous packets (x->lock held) ---- */
static void iso_queue(xep *ep, int slot)
{
    u8 *b = ep->iso_buf + (u32)slot * ep->iso_stride;
    int len = ep->in ? (int)ep->iso_max : ep->iso->fill(ep->iso->ctx, b, (int)ep->iso_max);
    if (len < 0) len = 0;
    u32 mps = ep->uep->mps, pk = len ? ((u32)len + mps - 1) / mps : 1, bn = ep->iso_burst + 1;
    u32 tbc = (pk + bn - 1) / bn - 1, last = pk % bn ? pk % bn - 1 : bn - 1;
    u32 k = ep->iq_t++ % ISO_MAX;
    ep->iq[k].trb = (u16)ep->ring.enq; ep->iq[k].slot = (u16)slot; ep->iq[k].len = (u16)len;
    int ioc = ep->in || slot % ep->iso_ioc == ep->iso_ioc - 1;
    ring_push(&ep->ring, (u64)b, (u32)len, TRB_TYPE(TRB_ISOCH) | 1u << 31 /* as soon as possible */ | tbc << 7 | last << 16 | (ioc ? TRB_IOC : 0) | (ep->in ? TRB_ISP : 0));
}
static void iso_event(xhc *x, xep *ep, u64 p, int code, u32 resid)
{
    u64 off = p - ep->ring.phys;
    int idx = p >= ep->ring.phys && off < RING_TRBS * 16 ? (int)(off / 16) : -1, n = 0;
    if (code == CC_UNDERRUN || code == CC_OVERRUN) n = (int)(ep->iq_t - ep->iq_h);        /* the ring ran dry: everything on it is done */
    else for (u32 k = ep->iq_h; k != ep->iq_t; k++) if (ep->iq[k % ISO_MAX].trb == idx) { n = (int)(k - ep->iq_h) + 1; break; }
    if (!n) return;
    for (int i = 0; i < n; i++) {
        u32 k = ep->iq_h++ % ISO_MAX;
        int mine = ep->iq[k].trb == idx, len = ep->iq[k].len, slot = ep->iq[k].slot;
        if (ep->in) {
            int got = !mine || (code != CC_SUCCESS && code != CC_SHORT) ? -1 : resid > (u32)len ? 0 : len - (int)resid;
            ep->iso->done(ep->iso->ctx, ep->iso_buf + (u32)slot * ep->iso_stride, got);
        } else ep->iso->done(ep->iso->ctx, NULL, len);
        iso_queue(ep, slot);
    }
    doorbell(x, ep->uep->dev->hcaddr, ep->dci);
}

static void transfer_event(xhc *x, u64 p, u32 s, u32 c)
{
    xdev *d = x->slots[(c >> 24) & 0xFF];
    xep *ep = d ? d->ep[(c >> 16) & 31] : NULL;
    if (!ep || (c & 4)) return;                     /* unknown, or an event data TRB (not used) */
    int code = (int)(s >> 24);
    u32 resid = s & 0xFFFFFF;
    if (ep->iso) { iso_event(x, ep, p, code, resid); return; }
    for (int i = 0; i < NPEND; i++) {               /* synchronous transfers */
        xfer *t = ep->pend[i];
        if (!t) continue;
        if (p == t->last) {
            if (code == CC_SHORT && t->data_trb == t->last) t->actual = t->len - resid;
            td_done(ep, i, code == CC_SHORT ? CC_SUCCESS : code);
            return;
        }
        if (t->data_trb && p == t->data_trb) {
            if (code == CC_SHORT) t->actual = t->len - resid;
            else if (code != CC_SUCCESS) td_done(ep, i, code);
            return;
        }
    }
    if (!ep->running) return;
    for (int i = 0; i < NPEND; i++) {               /* interrupt IN polling */
        xfer *t = &ep->itd[i];
        if (t->done || p != t->last) continue;
        t->done = 1;
        if (code == CC_SUCCESS || code == CC_SHORT) {
            ep->errs = 0;
            ep->cb(ep->uep, ep->ctx, ep->ibuf + t->idx * IBUF_STRIDE, (int)(ep->ilen - (code == CC_SHORT ? resid : 0)));
            if (ep->running) { iqueue(ep, t); doorbell(x, d->ud->hcaddr, ep->dci); }
        } else {                                    /* the endpoint halted: reset it from the USB thread */
            ep->cb(ep->uep, ep->ctx, NULL, -1);
            ep->running = 0;
            if (!d->ud->gone) usb_defer(intr_recover, ep);
        }
        return;
    }
}

/* Walk the event ring (interrupt handler, or a waiter that suspects a lost interrupt). */
static void events(xhc *x)
{
    u64 f = spin_lock_irqsave(&x->lock);
    int n = 0;
    for (;;) {
        trb_t *e = &x->evt[x->evt_deq];
        u32 c = e->control;
        if ((c & 1) != x->evt_cycle) break;
        __asm__ volatile("" ::: "memory");
        u64 p = e->param;
        u32 s = e->status;
        switch ((c >> 10) & 63) {
        case TRB_EV_CMD:
            if (p == x->cmd_trb && !x->cmd_done) {
                x->cmd_code = (int)(s >> 24); x->cmd_slot = (int)(c >> 24);
                x->cmd_done = 1;
                kevent_set(&x->cmd_ev);
            }
            break;
        case TRB_EV_PORT: usb_port_changed(x->hc, (int)((p >> 24) & 0xFF)); break;
        case TRB_EV_TRANSFER: transfer_event(x, p, s, c); break;
        }
        if (++x->evt_deq == EVT_TRBS) { x->evt_deq = 0; x->evt_cycle ^= 1; }
        n++;
    }
    if (n) w64(x->rt, IR0 + 0x18, (x->evt_phys + x->evt_deq * 16) | 8);    /* ERDP, clear EHB */
    spin_unlock_irqrestore(&x->lock, f);
}

static void xhci_irq(int vec, void *arg)
{
    (void)vec;
    xhc *x = arg;
    u32 st = r32(x->op, USBSTS), im = r32(x->rt, IR0);
    if (!(st & STS_EINT) && !(im & 1)) return;      /* not ours (shared line) */
    w32(x->op, USBSTS, STS_EINT);
    w32(x->rt, IR0, im | 1);                        /* IP is write-1-to-clear; IE stays on */
    if (x->hc) x->hc->irqs++;
    events(x);
}

/* Sleep until *done (the interrupt sets it); 1 = done, 0 = timeout. */
static int xwait(xhc *x, volatile int *done, kevent_t *ev, u32 ms)
{
    u64 end = tick_ms() + ms;
    while (!*done) {
        u64 now = tick_ms();
        if (now >= end) return 0;
        u64 left = end - now;
        if (kevent_wait(ev, left < 50 ? left : 50) != 0 && !*done) events(x);
    }
    return 1;
}

/* ---- commands --------------------------------------------------------- */
static int command(xhc *x, u64 param, u32 control, int *slot)
{
    kmutex_lock(&x->cmd_lock);
    u64 f = spin_lock_irqsave(&x->lock);
    x->cmd_done = 0;
    kevent_reset(&x->cmd_ev);
    x->cmd_trb = ring_push(&x->cmd, param, 0, control);
    spin_unlock_irqrestore(&x->lock, f);
    doorbell(x, 0, 0);
    int code = xwait(x, &x->cmd_done, &x->cmd_ev, 5000) ? x->cmd_code : -1;
    if (slot) *slot = x->cmd_slot;
    if (code < 0) klog("usb", "%s: command %u timed out\n", x->hc->name, (control >> 10) & 63);
    kmutex_unlock(&x->cmd_lock);
    return code;
}

/* After a stall/error (reset) or a timeout (stop): make the endpoint usable
 * again, skipping whatever is left on its ring. */
static void ep_recover(xhc *x, xdev *d, xep *ep, int stop)
{
    u32 id = (u32)d->ud->hcaddr << 24 | (u32)ep->dci << 16;
    command(x, 0, TRB_TYPE(stop ? TRB_STOP_EP : TRB_RESET_EP) | id, NULL);
    u64 f = spin_lock_irqsave(&x->lock);
    u64 deq = (ep->ring.phys + ep->ring.enq * 16) | ep->ring.cycle;
    spin_unlock_irqrestore(&x->lock, f);
    command(x, deq, TRB_TYPE(TRB_SET_DEQ) | id, NULL);
}

static void intr_recover(void *arg)
{
    xep *ep = arg;
    usb_dev *ud = ep->uep->dev;
    xdev *d = ud->hcpriv;
    xhc *x = ud->hc->priv;
    if (ud->gone || ++ep->errs > 5) { if (!ud->gone) klog("usb", "device %d: endpoint %02x keeps failing; stopped\n", ud->id, ep->uep->addr); return; }
    sleep_ms(10);
    ep_recover(x, d, ep, 0);
    u64 f = spin_lock_irqsave(&x->lock);
    if (!ud->gone) {
        ep->running = 1;
        for (int i = 0; i < NPEND; i++) iqueue(ep, &ep->itd[i]);
        doorbell(x, ud->hcaddr, ep->dci);
    }
    spin_unlock_irqrestore(&x->lock, f);
}

/* ---- transfers -------------------------------------------------------- */
static int add_pend(xep *ep, xfer *t)
{
    for (int i = 0; i < NPEND; i++) if (!ep->pend[i]) { ep->pend[i] = t; return 0; }
    return -1;
}

/* Begin a synchronous transfer (lock held): fails if the device is gone. */
static int begin(xdev *d, xfer *t, u32 len)
{
    memset(t, 0, sizeof *t);
    kevent_init(&t->ev, 0, 0);
    t->len = t->actual = len;
    if (d->ud->gone) return USB_EGONE;
    d->users++;
    return 0;
}

static int finish(xhc *x, xdev *d, xep *ep, xfer *t, u32 timeout)
{
    int ok = xwait(x, &t->done, &t->ev, timeout);
    u64 f = spin_lock_irqsave(&x->lock);
    if (!ok && !t->done) for (int i = 0; i < NPEND; i++) if (ep->pend[i] == t) ep->pend[i] = NULL;
    ok = t->done;
    spin_unlock_irqrestore(&x->lock, f);
    int r;
    if (!ok) { r = USB_ETIMEOUT; if (!d->ud->gone) ep_recover(x, d, ep, 1); }
    else if (t->code == CC_SUCCESS) r = (int)t->actual;
    else if (t->code == CC_GONE) r = USB_EGONE;
    else { r = t->code == CC_STALL ? USB_ESTALL : USB_EIO; if (!d->ud->gone) ep_recover(x, d, ep, 0); }
    f = spin_lock_irqsave(&x->lock);
    d->users--;
    spin_unlock_irqrestore(&x->lock, f);
    return r;
}

static int x_control(usb_dev *ud, const u8 setup[8], void *data, u16 len, u32 timeout)
{
    xhc *x = ud->hc->priv;
    xdev *d = ud->hcpriv;
    xep *ep = d->ep[1];
    int in = setup[0] & 0x80;
    if (len > PAGE_SIZE) return USB_EIO;
    if (!in && len) memcpy(d->ctl_buf, data, len);
    u64 sp;
    memcpy(&sp, setup, 8);
    xfer t;
    u64 f = spin_lock_irqsave(&x->lock);
    int r = begin(d, &t, len);
    if (r) { spin_unlock_irqrestore(&x->lock, f); return r; }
    ring_push(&ep->ring, sp, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | (len ? (in ? 3u : 2u) << 16 : 0));
    if (len) t.data_trb = ring_push(&ep->ring, (u64)d->ctl_buf, len, TRB_TYPE(TRB_DATA) | TRB_ISP | (in ? 1u << 16 : 0));
    t.last = ring_push(&ep->ring, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | (len && in ? 0 : 1u << 16));
    add_pend(ep, &t);
    spin_unlock_irqrestore(&x->lock, f);
    doorbell(x, ud->hcaddr, 1);
    r = finish(x, d, ep, &t, timeout);
    if (r > 0 && in) memcpy(data, d->ctl_buf, (u32)r);
    return r;
}

/* 64 KB of DMA memory that does not cross a 64 KB boundary. */
static int alloc_bounce(xep *ep)
{
    u64 p = page_alloc(31);
    if (!p) return -1;
    u64 a = (p + 0xFFFF) & ~0xFFFFull;
    if (a > p) page_free(p, (a - p) / PAGE_SIZE);
    if (p + 31 * PAGE_SIZE > a + BOUNCE) page_free(a + BOUNCE, (p + 31 * PAGE_SIZE - a - BOUNCE) / PAGE_SIZE);
    ep->bounce = (u8 *)a; ep->bounce_base = a;
    return 0;
}

static int x_bulk(usb_ep *uep, void *data, u32 len, u32 timeout)
{
    xep *ep = uep->hcpriv;
    usb_dev *ud = uep->dev;
    xdev *d = ud->hcpriv;
    xhc *x = ud->hc->priv;
    if (!ep || kmutex_lock(&ep->lock)) return USB_EIO;
    if (!ep->bounce && alloc_bounce(ep)) { kmutex_unlock(&ep->lock); return USB_ENOMEM; }
    u32 done = 0;
    int r = 0;
    do {
        u32 n = len - done > BOUNCE ? BOUNCE : len - done;
        if (!ep->in) memcpy(ep->bounce, (u8 *)data + done, n);
        xfer t;
        u64 f = spin_lock_irqsave(&x->lock);
        r = begin(d, &t, n);
        if (r) { spin_unlock_irqrestore(&x->lock, f); break; }
        t.last = t.data_trb = ring_push(&ep->ring, ep->bounce_base, n, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
        add_pend(ep, &t);
        spin_unlock_irqrestore(&x->lock, f);
        doorbell(x, ud->hcaddr, ep->dci);
        r = finish(x, d, ep, &t, timeout);
        if (r < 0) break;
        if (ep->in) memcpy((u8 *)data + done, ep->bounce, (u32)r);
        done += (u32)r;
        if ((u32)r < n) break;                       /* short packet: the device has no more */
    } while (done < len);
    kmutex_unlock(&ep->lock);
    return r < 0 ? r : (int)done;
}

static int x_intr_start(usb_ep *uep, u16 len, usb_intr_cb cb, void *cbctx)
{
    xep *ep = uep->hcpriv;
    usb_dev *ud = uep->dev;
    xhc *x = ud->hc->priv;
    if (!ep || !ep->in || !len || len > IBUF_STRIDE || ep->running) return USB_EIO;
    if (!ep->ibuf && !(ep->ibuf = dma_page())) return USB_ENOMEM;
    ep->ilen = len; ep->cb = cb; ep->ctx = cbctx;
    u64 f = spin_lock_irqsave(&x->lock);
    if (ud->gone) { spin_unlock_irqrestore(&x->lock, f); return USB_EGONE; }
    ep->running = 1;
    for (int i = 0; i < NPEND; i++) { ep->itd[i].idx = i; iqueue(ep, &ep->itd[i]); }
    doorbell(x, ud->hcaddr, ep->dci);
    spin_unlock_irqrestore(&x->lock, f);
    return 0;
}

/* ---- devices ---------------------------------------------------------- */
static xep *new_ep(xdev *d, usb_ep *uep, int dci)
{
    xep *ep = kzalloc(sizeof *ep);
    if (!ep || ring_init(&ep->ring)) { kfree(ep); return NULL; }
    ep->dci = (u8)dci; ep->in = (dci & 1) || dci == 1; ep->uep = uep;
    kmutex_init(&ep->lock);
    uep->hcpriv = ep;
    d->ep[dci] = ep;
    return ep;
}

static int x_dev_add(usb_dev *ud)
{
    xhc *x = ud->hc->priv;
    int slot = 0;
    int cc = command(x, 0, TRB_TYPE(TRB_ENABLE_SLOT) | (u32)x->slot_type[ud->root_port] << 16, &slot);
    if (cc != CC_SUCCESS || slot <= 0 || (u32)slot > x->max_slots) { klog("usb", "%s: no device slot (code %d)\n", ud->hc->name, cc); return -1; }
    xdev *d = kzalloc(sizeof *d);
    if (!d) { command(x, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (u32)slot << 24, NULL); return -1; }
    d->ud = ud; ud->hcpriv = d; ud->hcaddr = (u8)slot;
    d->out_ctx = dma_page(); d->in_ctx = dma_page(); d->ctl_buf = dma_page();
    xep *ep0 = new_ep(d, &ud->ep0, 1);
    if (!d->out_ctx || !d->in_ctx || !d->ctl_buf || !ep0) return -1;
    u16 mps = ud->speed >= USB_SPEED_SUPER ? 512 : ud->speed == USB_SPEED_HIGH ? 64 : 8;
    ud->ep0.mps = mps;
    x->dcbaa[slot] = (u64)d->out_ctx;
    u64 f = spin_lock_irqsave(&x->lock);
    x->slots[slot] = d;
    spin_unlock_irqrestore(&x->lock, f);

    u32 *ic = ctx(x, d->in_ctx, 0), *sc = ctx(x, d->in_ctx, 1), *e0 = ctx(x, d->in_ctx, 2);
    ic[1] = 3;                                                 /* add slot + EP0 */
    sc[0] = ud->route | (u32)ud->speed << 20 | 1u << 27 | (ud->tt_mtt ? 1u << 25 : 0);
    sc[1] = (u32)ud->root_port << 16;
    sc[2] = ud->tt_slot ? (u32)ud->tt_slot | (u32)ud->tt_port << 8 : 0;
    e0[1] = 3u << 1 | 4u << 3 | (u32)mps << 16;                /* 3 retries, control */
    e0[2] = (u32)ep0->ring.phys | 1; e0[3] = (u32)(ep0->ring.phys >> 32);
    e0[4] = 8;
    cc = command(x, (u64)d->in_ctx, TRB_TYPE(TRB_ADDRESS_DEV) | (u32)slot << 24, NULL);
    if (cc != CC_SUCCESS) { klog("usb", "%s: address device failed (code %d)\n", ud->hc->name, cc); return -1; }
    return 0;
}

static int x_ep0_mps(usb_dev *ud, u16 mps)
{
    xhc *x = ud->hc->priv;
    xdev *d = ud->hcpriv;
    memset(d->in_ctx, 0, PAGE_SIZE);
    ctx(x, d->in_ctx, 0)[1] = 2;
    u32 *e0 = ctx(x, d->in_ctx, 2);
    memcpy(e0, ctx(x, d->out_ctx, 1), 32);
    e0[1] = (e0[1] & 0xFFFF) | (u32)mps << 16;
    ud->ep0.mps = mps;
    return command(x, (u64)d->in_ctx, TRB_TYPE(TRB_EVAL_CTX) | (u32)ud->hcaddr << 24, NULL) == CC_SUCCESS ? 0 : -1;
}

static int ep_interval(usb_dev *ud, usb_ep *e)
{
    int b = e->interval;
    if (ud->speed >= USB_SPEED_HIGH) { b = b ? b - 1 : 0; return b > 15 ? 15 : b; }
    if (e->type == USB_EP_ISOC) return (b ? b - 1 : 0) + 3;
    int n = 31 - __builtin_clz((u32)(b ? b : 1) * 8);          /* bInterval ms -> 2^n x 125 us */
    return n < 3 ? 3 : n > 10 ? 10 : n;
}

static int x_configure(usb_dev *ud)
{
    xhc *x = ud->hc->priv;
    xdev *d = ud->hcpriv;
    memset(d->in_ctx, 0, PAGE_SIZE);
    u32 *ic = ctx(x, d->in_ctx, 0), *sc = ctx(x, d->in_ctx, 1);
    memcpy(sc, ctx(x, d->out_ctx, 0), 32);
    ic[1] = 1;
    int maxdci = 1;
    for (int i = 0; i < ud->n_eps; i++) {
        usb_ep *e = &ud->eps[i];
        if (e->type != USB_EP_BULK && e->type != USB_EP_INTR) continue;    /* isochronous: x_iso_open */
        int in = e->addr >> 7, dci = (e->addr & 15) * 2 + in;
        if (dci < 2 || d->ep[dci]) continue;
        xep *ep = new_ep(d, e, dci);
        if (!ep) return -1;
        int intr = e->type == USB_EP_INTR;
        u32 burst = (intr && ud->speed == USB_SPEED_HIGH) ? e->mult : e->burst;
        u32 *ec = ctx(x, d->in_ctx, dci + 1);
        ec[0] = intr ? (u32)ep_interval(ud, e) << 16 : 0;
        ec[1] = 3u << 1 | (u32)(intr ? (in ? 7 : 3) : (in ? 6 : 2)) << 3 | burst << 8 | (u32)e->mps << 16;
        ec[2] = (u32)ep->ring.phys | 1; ec[3] = (u32)(ep->ring.phys >> 32);
        ec[4] = intr ? (u32)e->mps | (u32)e->mps * (burst + 1) << 16 : 3072;
        ic[1] |= 1u << dci;
        if (dci > maxdci) maxdci = dci;
    }
    if (ic[1] == 1) return 0;
    sc[0] = (sc[0] & ~(31u << 27)) | (u32)maxdci << 27;
    int cc = command(x, (u64)d->in_ctx, TRB_TYPE(TRB_CONFIG_EP) | (u32)ud->hcaddr << 24, NULL);
    if (cc != CC_SUCCESS) klog("usb", "device %d: configure endpoint failed (code %d)\n", ud->id, cc);
    return cc == CC_SUCCESS ? 0 : -1;
}

/* Isochronous endpoints come with an alternate setting: they are added to (and taken from) the device's configuration alone. */
static int iso_config(xhc *x, usb_dev *ud, xep *ep, int add)
{
    xdev *d = ud->hcpriv;
    usb_ep *e = ep->uep;
    memset(d->in_ctx, 0, PAGE_SIZE);
    u32 *ic = ctx(x, d->in_ctx, 0), *sc = ctx(x, d->in_ctx, 1);
    memcpy(sc, ctx(x, d->out_ctx, 0), 32);
    int maxdci = 1;
    for (int i = 1; i < 32; i++) if (d->ep[i] && (add || d->ep[i] != ep)) maxdci = i;
    sc[0] = (sc[0] & ~(31u << 27)) | (u32)maxdci << 27;
    ic[1] = 1;
    if (add) {
        ic[1] |= 1u << ep->dci;
        u32 *ec = ctx(x, d->in_ctx, ep->dci + 1), esit = ep->iso_max;
        ec[0] = (u32)ep_interval(ud, e) << 16 | (ud->speed >= USB_SPEED_SUPER ? (u32)e->mult << 8 : 0);
        ec[1] = (ep->in ? 5u : 1u) << 3 | ep->iso_burst << 8 | (u32)e->mps << 16;
        ec[2] = (u32)ep->ring.phys | 1; ec[3] = (u32)(ep->ring.phys >> 32);
        ec[4] = esit | esit << 16;
    } else ic[0] = 1u << ep->dci;
    int cc = command(x, (u64)d->in_ctx, TRB_TYPE(TRB_CONFIG_EP) | (u32)ud->hcaddr << 24, NULL);
    if (cc != CC_SUCCESS && add) klog("usb", "device %d: no bandwidth for endpoint %02x (code %d)\n", ud->id, e->addr, cc);
    return cc == CC_SUCCESS ? 0 : -1;
}
static void iso_free(xdev *d, xep *ep)
{
    if (d) d->ep[ep->dci] = NULL;
    ep->uep->hcpriv = NULL;
    if (ep->ring.trb) page_free(ep->ring.phys, 1);
    if (ep->iso_buf) page_free((u64)ep->iso_buf, ep->iso_pages);
    kfree(ep);
}
static int x_iso_open(usb_ep *uep, int packets, const usb_iso_client *c)
{
    usb_dev *ud = uep->dev;
    xhc *x = ud->hc->priv;
    xdev *d = ud->hcpriv;
    int in = uep->addr >> 7, dci = (uep->addr & 15) * 2 + in;
    if (!d || dci < 2 || d->ep[dci]) return USB_EIO;
    if (packets > ISO_MAX) packets = ISO_MAX;
    xep *ep = new_ep(d, uep, dci);
    if (!ep) return USB_ENOMEM;
    ep->iso_burst = ud->speed == USB_SPEED_HIGH ? uep->mult : uep->burst;
    ep->iso_max = (u32)uep->mps * (ep->iso_burst + 1) * (ud->speed >= USB_SPEED_SUPER ? uep->mult + 1u : 1u);
    ep->iso_stride = 64;                                       /* a power of two: no packet crosses a 64 KB boundary */
    while (ep->iso_stride < ep->iso_max) ep->iso_stride *= 2;
    ep->iso_n = packets;
    int perms = ep_interval(ud, uep) < 3 ? 8 >> ep_interval(ud, uep) : 1;      /* packets per millisecond: one interrupt for them */
    ep->iso_ioc = perms;
    ep->iso_pages = (u32)(((u64)packets * ep->iso_stride + PAGE_SIZE - 1) / PAGE_SIZE);
    ep->iso_buf = ep->iso_max <= 32768 ? (u8 *)page_alloc(ep->iso_pages) : NULL;
    if (!ep->iso_buf) { iso_free(d, ep); return USB_ENOMEM; }
    if (iso_config(x, ud, ep, 1)) { iso_free(d, ep); return USB_EIO; }
    u64 f = spin_lock_irqsave(&x->lock);
    if (!ud->gone) {
        ep->iso = c;
        for (int i = 0; i < packets; i++) iso_queue(ep, i);
        doorbell(x, ud->hcaddr, dci);
    }
    spin_unlock_irqrestore(&x->lock, f);
    return 0;
}
static void x_iso_close(usb_ep *uep)
{
    usb_dev *ud = uep->dev;
    xhc *x = ud->hc->priv;
    xep *ep = uep->hcpriv;
    if (!ep) return;
    u64 f = spin_lock_irqsave(&x->lock);
    ep->iso = NULL;
    spin_unlock_irqrestore(&x->lock, f);
    /* also when the device is gone: the controller must let go of the ring and the buffers before they are freed */
    command(x, 0, TRB_TYPE(TRB_STOP_EP) | (u32)ud->hcaddr << 24 | (u32)ep->dci << 16, NULL);
    iso_config(x, ud, ep, 0);
    f = spin_lock_irqsave(&x->lock);
    xdev *d = ud->hcpriv;
    if (d) d->ep[ep->dci] = NULL;
    spin_unlock_irqrestore(&x->lock, f);
    iso_free(d, ep);
}

static int x_hub_set(usb_dev *ud, int nports, int ttt, int mtt)
{
    xhc *x = ud->hc->priv;
    xdev *d = ud->hcpriv;
    for (int cmd = TRB_CONFIG_EP; ; cmd = TRB_EVAL_CTX) {
        memset(d->in_ctx, 0, PAGE_SIZE);
        u32 *sc = ctx(x, d->in_ctx, 1);
        memcpy(sc, ctx(x, d->out_ctx, 0), 32);
        ctx(x, d->in_ctx, 0)[1] = 1;
        sc[0] |= 1u << 26 | (mtt ? 1u << 25 : 0);
        sc[1] = (sc[1] & 0x00FFFFFF) | (u32)nports << 24;
        sc[2] = (sc[2] & ~(3u << 16)) | (u32)ttt << 16;
        if (command(x, (u64)d->in_ctx, TRB_TYPE(cmd) | (u32)ud->hcaddr << 24, NULL) == CC_SUCCESS) return 0;
        if (cmd == TRB_EVAL_CTX) return -1;
    }
}

static void x_dev_gone(usb_dev *ud)
{
    xhc *x = ud->hc->priv;
    xdev *d = ud->hcpriv;
    u64 f = spin_lock_irqsave(&x->lock);
    ud->gone = 1;
    for (int i = 0; d && i < 32; i++) {
        xep *ep = d->ep[i];
        if (!ep) continue;
        ep->running = 0;
        ep->iso = NULL;
        for (int k = 0; k < NPEND; k++) if (ep->pend[k]) td_done(ep, k, CC_GONE);
    }
    spin_unlock_irqrestore(&x->lock, f);
}

static void x_dev_remove(usb_dev *ud)
{
    xhc *x = ud->hc->priv;
    xdev *d = ud->hcpriv;
    if (!d) {
        if (ud->hcaddr) command(x, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (u32)ud->hcaddr << 24, NULL);
        return;
    }
    x_dev_gone(ud);
    for (int i = 0; i < 32; i++) if (d->ep[i]) usb_defer_cancel(d->ep[i]);
    for (int i = 0; i < 5000 && d->users; i++) sleep_ms(1);
    command(x, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (u32)ud->hcaddr << 24, NULL);
    u64 f = spin_lock_irqsave(&x->lock);
    x->slots[ud->hcaddr] = NULL;
    x->dcbaa[ud->hcaddr] = 0;
    spin_unlock_irqrestore(&x->lock, f);
    if (d->users) { klog("usb", "device %d: still in use; its memory is kept\n", ud->id); return; }
    for (int i = 0; i < 32; i++) {
        xep *ep = d->ep[i];
        if (!ep) continue;
        if (ep->ring.trb) page_free(ep->ring.phys, 1);
        if (ep->ibuf) page_free((u64)ep->ibuf, 1);
        if (ep->bounce) page_free(ep->bounce_base, BOUNCE / PAGE_SIZE);
        if (ep->iso_buf) page_free((u64)ep->iso_buf, ep->iso_pages);
        if (ep->uep) ep->uep->hcpriv = NULL;
        kfree(ep);
    }
    if (d->out_ctx) page_free((u64)d->out_ctx, 1);
    if (d->in_ctx) page_free((u64)d->in_ctx, 1);
    if (d->ctl_buf) page_free((u64)d->ctl_buf, 1);
    ud->hcpriv = NULL;
    kfree(d);
}

/* ---- root ports ------------------------------------------------------- */
static int x_port_status(usb_hc *hc, int port, int *changed)
{
    xhc *x = hc->priv;
    u32 v = r32(x->op, PORTSC(port));
    *changed = (v & PS_CSC) != 0;
    if (v & PS_CHANGES) w32(x->op, PORTSC(port), (v & PS_KEEP) | (v & PS_CHANGES));
    return (v & PS_CCS) != 0;
}

static int x_port_reset(usb_hc *hc, int port)
{
    xhc *x = hc->priv;
    u32 o = PORTSC(port), v = r32(x->op, o);
    if (!(v & PS_CCS)) return -1;
    if (x->proto[port] >= 3) {                      /* USB 3: enabled by link training */
        for (int i = 0; i < 30 && !(v & PS_PED); i++) { sleep_ms(10); v = r32(x->op, o); }
        if (!(v & PS_PED)) {                        /* warm reset */
            w32(x->op, o, (v & PS_KEEP) | PS_WPR);
            for (int i = 0; i < 50; i++) { sleep_ms(10); v = r32(x->op, o); if (v & (PS_WRC | PS_PRC)) break; }
            w32(x->op, o, (v & PS_KEEP) | (v & (PS_WRC | PS_PRC)));
            v = r32(x->op, o);
        }
    } else {                                        /* USB 2: a port reset enables it */
        w32(x->op, o, (v & PS_KEEP) | PS_PR);
        for (int i = 0; i < 50; i++) { sleep_ms(10); v = r32(x->op, o); if (!(v & PS_PR) && (v & PS_PRC)) break; }
        w32(x->op, o, (v & PS_KEEP) | PS_PRC);
        v = r32(x->op, o);
    }
    if ((v & (PS_CCS | PS_PED)) != (PS_CCS | PS_PED)) return -1;
    int speed = (int)((v >> 10) & 15);
    return speed ? speed : -1;
}

static void x_stop(usb_hc *hc);
static int x_start(usb_hc *hc);

static const usb_hc_ops xhci_ops = {
    x_port_status, x_port_reset, x_dev_add, x_ep0_mps, x_configure, x_hub_set,
    x_control, x_bulk, x_intr_start, x_dev_gone, x_dev_remove, x_iso_open, x_iso_close, x_stop, x_start,
};

/* ---- set-up ----------------------------------------------------------- */
static u8 pci_cap_next(pci_dev_t *d, u8 id)
{
    if (!(pci_read16(d, 6) & 0x10)) return 0;
    u8 p = pci_read8(d, 0x34);
    for (int n = 0; p && n < 48; n++) {
        if (pci_read8(d, p) == id) return p;
        p = pci_read8(d, p + 1);
    }
    return 0;
}

/* MSI-X: every table entry -> one vector on this CPU (as drivers/storage/kglue.c). */
static int msix(pci_dev_t *d, u8 cap, int vec)
{
    u16 ctl = pci_read16(d, cap + 2);
    u32 tab = pci_read32(d, cap + 4), n = (ctl & 0x7FFu) + 1;
    int bir = tab & 7;
    if (!d->bar[bir] || (d->bar_flags[bir] & PCI_BAR_IO)) return -1;
    volatile u8 *t = map_mmio(d->bar[bir] + (tab & ~7u), n * 16);
    if (!t) return -1;
    u32 a, b, c, dd;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(dd) : "a"(1), "c"(0));
    for (u32 i = 0; i < n; i++) {
        w32(t, i * 16 + 0, 0xFEE00000u | (b >> 24) << 12);
        w32(t, i * 16 + 4, 0);
        w32(t, i * 16 + 8, (u32)vec);
        w32(t, i * 16 + 12, 0);
    }
    pci_write16(d, cap + 2, (u16)((ctl | 0x8000) & ~0x4000));
    return 0;
}

static int irq_setup(xhc *x)
{
    u8 mx = pci_cap_next(x->pci, 0x11);
    if (mx) {
        int vec = irq_alloc_vector();
        if (vec >= 0 && !irq_register(vec, xhci_irq, x) && !msix(x->pci, mx, vec)) { x->irqkind = "MSI-X"; return vec; }
    }
    int vec = irq_register_pci(x->pci, xhci_irq, x);           /* MSI, else the INTx line */
    x->irqkind = vec < 0 ? "no interrupt (polled while busy)" : pci_find_cap(x->pci, 0x05) ? "MSI" : "INTx";
    return vec;
}

/* Take the controller from the firmware; note the protocol of every port. */
static void ext_caps(xhc *x)
{
    u32 off = (x->hcc1 >> 16) << 2;
    for (int guard = 0; off && guard < 64 && (u64)off + 16 <= x->pci->bar_size[0]; guard++) {
        volatile u8 *c = x->cap + off;
        u32 v = r32(c, 0);
        if (v == 0xFFFFFFFF) return;                /* gone */
        if ((v & 0xFF) == 1) {                      /* USB legacy support */
            if (v & (1u << 16)) {
                w32(c, 0, v | 1u << 24);            /* OS owned */
                int i = 0;
                for (; i < 100 && (r32(c, 0) & (1u << 16)); i++) sleep_ms(10);
                if (i == 100) { klog("usb", "xhci: firmware did not let go of the controller; taking it\n"); w32(c, 0, (r32(c, 0) & ~(1u << 16)) | 1u << 24); }
                else klog("usb", "xhci: taken over from the firmware (USB legacy support off)\n");
            } else w32(c, 0, v | 1u << 24);
            u32 ctl = r32(c, 4);
            w32(c, 4, (ctl & ~(1u | 1u << 4 | 7u << 13)) | 7u << 29);   /* SMIs off, clear their status */
        } else if ((v & 0xFF) == 2) {               /* supported protocol */
            u32 d2 = r32(c, 8), first = d2 & 0xFF, count = (d2 >> 8) & 0xFF, stype = r32(c, 12) & 0x1F;
            for (u32 p = first; p < first + count && p < 256; p++) { x->proto[p] = (u8)(v >> 24); x->slot_type[p] = (u8)stype; }
        }
        u32 next = (v >> 8) & 0xFF;
        off = next ? off + (next << 2) : 0;
    }
}

/* Take the controller, reset it, give it (empty) rings; it does not run yet. Also after S3. */
static int x_reset(xhc *x)
{
    pci_dev_t *pd = x->pci;
    /* Intel 7-series .. 9-series: route the USB 2 ports from EHCI to xHCI (as Linux does) */
    if (pd->vendor_id == 0x8086 && (pd->device_id == 0x1E31 || pd->device_id == 0x8C31 || pd->device_id == 0x9C31 ||
                                    pd->device_id == 0x8CB1 || pd->device_id == 0x9CB1)) {
        pci_write32(pd, 0xD8, pci_read32(pd, 0xDC));
        pci_write32(pd, 0xD0, pci_read32(pd, 0xD4));
    }
    if (r32(x->cap, 0) == 0xFFFFFFFF) { klog("usb", "xhci: the controller does not answer\n"); return -1; }
    ext_caps(x);

    w32(x->op, USBCMD, r32(x->op, USBCMD) & ~(CMD_RS | CMD_INTE));
    for (int i = 0; i < 100 && !(r32(x->op, USBSTS) & STS_HCH); i++) sleep_ms(1);
    w32(x->op, USBCMD, CMD_HCRST);
    sleep_ms(2);
    int i = 0;
    for (; i < 1000 && (r32(x->op, USBCMD) & CMD_HCRST || r32(x->op, USBSTS) & STS_CNR); i++) sleep_ms(1);
    if (i == 1000 || !(r32(x->op, PAGESIZE) & 1)) { klog("usb", "xhci: controller reset failed\n"); return -1; }

    w32(x->op, CONFIG, x->max_slots);
    if (!x->dcbaa) x->dcbaa = dma_page();
    u32 hcs2 = r32(x->cap, 8);
    u32 nsp = ((hcs2 >> 27) & 0x1F) | ((hcs2 >> 21) & 0x1F) << 5;
    if (nsp && !x->dcbaa[0]) {
        u64 *arr = dma_page();
        for (u32 k = 0; arr && k < nsp && k < 512; k++) arr[k] = (u64)dma_page();
        x->dcbaa[0] = (u64)arr;
    }
    w64(x->op, DCBAAP, (u64)x->dcbaa);
    if (!x->cmd.trb) ring_init(&x->cmd);
    memset((void *)x->cmd.trb, 0, PAGE_SIZE);
    x->cmd.enq = 0; x->cmd.cycle = 1;
    w64(x->op, CRCR, x->cmd.phys | 1);
    if (!x->evt) { x->evt = dma_page(); x->erst = dma_page(); }
    memset((void *)x->evt, 0, PAGE_SIZE);
    x->evt_phys = (u64)x->evt; x->evt_cycle = 1; x->evt_deq = 0;
    u64 *erst = x->erst;
    erst[0] = x->evt_phys; erst[1] = EVT_TRBS;
    w32(x->rt, IR0 + 0x08, 1);                       /* ERSTSZ */
    w64(x->rt, IR0 + 0x18, x->evt_phys);             /* ERDP */
    w64(x->rt, IR0 + 0x10, (u64)erst);               /* ERSTBA */
    w32(x->rt, IR0 + 0x04, 160);                     /* moderation: 40 us */
    w32(x->rt, IR0, 3);                              /* IE, clear IP */
    return 0;
}

static void x_run(xhc *x)
{
    w32(x->op, USBCMD, CMD_RS | CMD_INTE | CMD_HSEE);
    for (int i = 0; i < 100 && (r32(x->op, USBSTS) & STS_HCH); i++) sleep_ms(1);
}

/* ---- S3 (usb.c) ---- */
static void x_stop(usb_hc *hc)
{
    xhc *x = hc->priv;
    w32(x->rt, IR0, 1);
    w32(x->op, USBCMD, r32(x->op, USBCMD) & ~(CMD_RS | CMD_INTE | CMD_HSEE));
    for (int i = 0; i < 100 && !(r32(x->op, USBSTS) & STS_HCH); i++) sleep_ms(1);
}
static int x_start(usb_hc *hc)
{
    xhc *x = hc->priv;
    if (x_reset(x)) return -1;
    x_run(x);
    for (u32 p = 1; p <= x->max_ports; p++) { u32 v = r32(x->op, PORTSC(p)); if (!(v & PS_PP)) w32(x->op, PORTSC(p), (v & PS_KEEP) | PS_PP); }
    sleep_ms(120);                                  /* links train, devices connect */
    return 0;
}

static int xhci_probe(pci_dev_t *pd)
{
    if (pd->class_code != 0x0C || pd->subclass != 0x03 || pd->prog_if != 0x30) return -1;
    if (!pd->bar[0] || (pd->bar_flags[0] & PCI_BAR_IO)) return -1;
    xhc *x = kzalloc(sizeof *x);
    if (!x) return -1;
    x->pci = pd;
    pci_enable(pd, 1);
    x->cap = pci_map_regs(pd, 0);
    if (!x->cap) { kfree(x); return -1; }
    u32 hcs1 = r32(x->cap, 4);
    u16 version = (u16)(r32(x->cap, 0) >> 16);
    x->hcc1 = r32(x->cap, 0x10);
    x->op = x->cap + (r32(x->cap, 0) & 0xFF);
    x->rt = x->cap + (r32(x->cap, 0x18) & ~0x1Fu);
    x->db = x->cap + (r32(x->cap, 0x14) & ~3u);
    x->max_slots = hcs1 & 0xFF; x->max_ports = (hcs1 >> 24) & 0xFF;
    x->csz = (x->hcc1 & 4) ? 64 : 32;
    u64 len = pd->bar_size[0];
    if (!x->max_slots || !x->max_ports || (u64)(x->op - x->cap) + PORTSC(x->max_ports) + 4 > len || (u64)(x->rt - x->cap) + 0x40 > len ||
        (u64)(x->db - x->cap) + 4 * (u64)(x->max_slots + 1) > len) {
        klog("usb", "xhci: PCI %02x:%02x.%x: its registers make no sense (%08x %08x): left alone\n", pd->bus, pd->dev, pd->fn, r32(x->cap, 0), hcs1);
        kfree(x);
        return -1;
    }
    kevent_init(&x->cmd_ev, 0, 0);
    kmutex_init(&x->cmd_lock);
    if (x_reset(x)) { kfree(x); return -1; }

    char name[16];
    fmt_snprintf(name, sizeof name, "xhci%d", n_xhci++);
    x->hc = usb_hc_register(&xhci_ops, x, (int)x->max_ports, name);
    if (!x->hc) return -1;
    x->vector = irq_setup(x);
    usb_pm_register(x->hc, pd);
    x_run(x);

    int powered = 0;
    char ports[64] = "";
    u32 lo2 = 0, hi2 = 0, lo3 = 0, hi3 = 0;
    for (u32 p = 1; p <= x->max_ports; p++) {
        u32 v = r32(x->op, PORTSC(p));
        if (!(v & PS_PP)) { w32(x->op, PORTSC(p), (v & PS_KEEP) | PS_PP); powered = 1; }
        if (x->proto[p] >= 3) { if (!lo3) lo3 = p; hi3 = p; } else { if (!lo2) lo2 = p; hi2 = p; }
    }
    if (lo2 && lo3) fmt_snprintf(ports, sizeof ports, "USB 2: %u-%u, USB 3: %u-%u", lo2, hi2, lo3, hi3);
    else fmt_snprintf(ports, sizeof ports, "USB %d", lo3 ? 3 : 2);
    if (powered) sleep_ms(20);
    fmt_snprintf(x->hc->info, sizeof x->hc->info, "PCI %02x:%02x.%x, xHCI %x.%02x, %u ports (%s), %u slots, %s",
                 pd->bus, pd->dev, pd->fn, version >> 8, version & 0xFF, x->max_ports, ports, x->max_slots, x->irqkind);
    klog("usb", "%s: %s\n", name, x->hc->info);
    for (u32 p = 1; p <= x->max_ports; p++) usb_port_changed(x->hc, (int)p);
    usb_settle(4000);                               /* devices plugged in at boot get their drive letters now */
    return 0;
}

static driver_t xhci_driver = { "xhci", NULL, xhci_probe };
KAPI_DRIVER(xhci_driver);
