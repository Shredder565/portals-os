/*
 * xpad.c - Xbox controllers on USB. They are not HID: a vendor-specific
 * interface (class FF) carries Microsoft's own packets, and that interface's
 * subclass and protocol say which:
 *   5D/01  Xbox 360 pad with a cable (and most "Xbox mode" third-party pads)
 *   5D/81  the Xbox 360 wireless receiver: four such interfaces, one per pad;
 *          the pad behind one comes and goes with its own message
 *   47/D0  Xbox One and Series pads (GIP); interface 0 (the others are audio)
 * drivers/input/gamepad.c knows the packets. Here: endpoints, the start-up
 * commands, the player light, vibration, acknowledgements - sent on the
 * interrupt-OUT endpoint by the USB thread (usb_defer), never from the
 * interrupt handler.
 */
#include "usb.h"
#include "input/gamepad.h"

typedef struct xpad {
    pad_dev p;
    pad_state st;
    usb_dev *d;
    usb_iface *i;
    usb_ep *in, *out;
    int kind;                       /* PAD_KIND_X360, X360W, XONE */
    u8 seq;
    volatile int here, listed, start;    /* a pad is there (wireless: tells itself); in the list; start-up commands wanted */
    u8 ack[13]; volatile int nack;
    volatile int new_rumble;
} xpad;

static void send(xpad *x, const void *cmd, int n)
{
    u8 b[32];
    memcpy(b, cmd, (u64)n);
    if (x->out && !x->d->gone) usb_bulk(x->out, b, (u32)n, 200);
}

static void xpad_work(void *arg)                               /* usb thread */
{
    xpad *x = arg;
    if (x->here && !x->listed) { pad_neutral(&x->st); pad_add(&x->p); x->listed = 1; x->start = 1; x->p.want_big = x->p.want_small = 0; }
    else if (!x->here && x->listed) { pad_remove(&x->p); x->listed = 0; }
    if (__atomic_exchange_n(&x->start, 0, __ATOMIC_SEQ_CST)) {
        int slot = x->p.info.xslot;
        if (x->kind == PAD_KIND_XONE) {
            static const u8 on[5] = { 0x05, 0x20, 0x00, 0x01, 0x00 };       /* power: on; it sends input from now on */
            static const u8 led[7] = { 0x0A, 0x20, 0x01, 0x03, 0x00, 0x01, 0x14 };
            send(x, on, 5);
            send(x, led, 7);
            x->seq = 2;
        } else if (slot >= 0 && x->kind == PAD_KIND_X360) {
            u8 led[3] = { 0x01, 0x03, (u8)(6 + slot) };                    /* the quarter of the ring that is this player */
            send(x, led, 3);
        } else if (slot >= 0) {
            u8 led[12] = { 0, 0, 0x08, (u8)(0x40 + 6 + slot) };
            send(x, led, 12);
        }
    }
    if (x->nack) { u8 a[13]; memcpy(a, x->ack, 13); x->nack = 0; send(x, a, 13); }
    if (__atomic_exchange_n(&x->new_rumble, 0, __ATOMIC_SEQ_CST) && x->here) {
        u8 b[16];
        int n = x->kind == PAD_KIND_X360 ? pad_rumble_x360(b, x->p.want_big, x->p.want_small)
              : x->kind == PAD_KIND_X360W ? pad_rumble_x360w(b, x->p.want_big, x->p.want_small)
              : pad_rumble_gip(b, x->seq++, x->p.want_big, x->p.want_small);
        send(x, b, n);
    }
}
static int xpad_rumble(pad_dev *p, u16 big, u16 small_)
{
    (void)big; (void)small_;
    xpad *x = p->priv;
    x->new_rumble = 1;
    usb_defer(xpad_work, x);
    return 0;
}

static void xpad_cb(usb_ep *ep, void *ctx, const u8 *d, int len)
{
    (void)ep;
    xpad *x = ctx;
    if (len <= 0 || !d) return;
    int upd = 0, present = -1, nack = 0;
    if (x->kind == PAD_KIND_X360) upd = pad_x360_report(d, len, &x->st);
    else if (x->kind == PAD_KIND_X360W) {
        upd = pad_x360w_report(d, len, &x->st, &present);
        if (upd && !x->here) present = 1;                      /* it was there before we came */
        if (present >= 0 && present != x->here) { x->here = present; usb_defer(xpad_work, x); }
    } else {
        u8 a[13];
        upd = pad_gip_report(d, len, &x->st, a, &nack);
        if (nack && !x->nack) { memcpy(x->ack, a, 13); x->nack = 1; usb_defer(xpad_work, x); }
        if (d[0] == 0x02 && len >= 4) { x->start = 1; usb_defer(xpad_work, x); }      /* it announces itself (again): switch it on */
    }
    if (upd && x->listed) pad_input(&x->p, &x->st, NULL, 0);
}

static int xpad_probe(usb_dev *d, usb_iface *i)
{
    if (i->cls != 0xFF || !pad_add || !pad_x360_report) return -1;
    int kind = i->sub == 0x5D && i->proto == 0x01 ? PAD_KIND_X360 : i->sub == 0x5D && i->proto == 0x81 ? PAD_KIND_X360W :
               i->sub == 0x47 && i->proto == 0xD0 && i->num == 0 ? PAD_KIND_XONE : 0;
    if (!kind) return -1;
    usb_ep *in = usb_find_ep(i, USB_EP_INTR, 1);
    if (!in || !in->mps) return -1;
    xpad *x = kzalloc(sizeof *x);
    if (!x) return -1;
    x->d = d; x->i = i; x->kind = kind; x->in = in; x->out = usb_find_ep(i, USB_EP_INTR, 0);
    pad_info *n = &x->p.info;
    n->vid = le16(d->desc + 8); n->pid = le16(d->desc + 10); n->version = le16(d->desc + 12);
    n->kind = kind; n->nbtn = 10; n->npov = 1; n->naxes = 5; n->axis_mask = 0x1F; n->usage = 5;
    n->motors = x->out ? 2 : 0;
    const char *nm = kind == PAD_KIND_XONE ? "Xbox Wireless Controller" : kind == PAD_KIND_X360W ? "Xbox 360 Wireless Controller" : "Xbox 360 Controller";
    strncpy(n->name, kind != PAD_KIND_X360W && d->product[0] && strcmp(d->product, "Controller") ? d->product : nm, sizeof n->name - 1);
    x->p.priv = x;
    x->p.rumble = x->out ? xpad_rumble : NULL;
    pad_neutral(&x->st);
    x->here = kind != PAD_KIND_X360W;
    i->drvdata = x;
    if (x->here) { xpad_work(x); if (kind == PAD_KIND_XONE) x->start = 0; }
    if (usb_intr_start(in, in->mps, xpad_cb, x)) {
        if (x->listed) pad_remove(&x->p);
        i->drvdata = NULL;
        kfree(x);
        return -1;
    }
    if (kind == PAD_KIND_X360W && x->out) { static const u8 ask[12] = { 0x08, 0x00, 0x0F, 0xC0 }; send(x, ask, 12); }      /* who is there? */
    klog("usb", "device %d: %s\n", d->id, kind == PAD_KIND_X360W ? "Xbox 360 wireless receiver (one of its four places)" : nm);
    return 0;
}

static void xpad_disconnect(usb_dev *d, usb_iface *i)
{
    (void)d;
    xpad *x = i->drvdata;
    if (!x) return;
    if (x->listed) pad_remove(&x->p);
    usb_defer_cancel(x);
    i->drvdata = NULL;
    kfree(x);
}

static void xpad_describe(usb_dev *d, usb_iface *i, char *buf, int size)
{
    (void)d;
    xpad *x = i->drvdata;
    fmt_snprintf(buf, (size_t)size, "%s", !x ? "?" : x->kind == PAD_KIND_X360W ? "Xbox 360 wireless receiver" : "Xbox controller");
}

const usb_class usb_xpad_class = { "xpad", xpad_probe, xpad_disconnect, xpad_describe };
