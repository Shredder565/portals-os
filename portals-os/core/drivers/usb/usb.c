/*
 * usb.c - the USB core: the device tree, enumeration, the hub class
 * driver (USB 2 hubs), the "usb" kernel thread and the "usb" shell command.
 *
 * Enumeration of a new device (usb thread): the host controller gives it an
 * address (xHCI: Enable Slot + Address Device; EHCI/UHCI/OHCI: SET_ADDRESS
 * with usb_set_address below), we read the first 8 bytes of
 * the device descriptor (EP0 max packet size), the whole device descriptor,
 * the configuration descriptor and the product string, let the controller
 * set up every endpoint of the first configuration (alternate setting 0),
 * send SET_CONFIGURATION and offer each interface to the class drivers
 * (HID, mass storage). A hub is handled here: power its ports, poll its
 * status-change endpoint, and on a change read the port status, reset the
 * port and enumerate what is behind it (route string, and the hub's
 * transaction translator for low/full-speed devices behind a high-speed hub).
 * Unplugging (root port or hub port) detaches the device and, for a hub,
 * everything behind it: transfers fail with USB_EGONE, class drivers'
 * disconnect() runs, the controller frees the slot.
 */
#include "usb.h"

#define MAX_HC 8
#define HUB_PORTS 15

typedef struct usb_hub {
    usb_dev *d;
    int nports;
    usb_dev *child[HUB_PORTS + 1];
    u8 fails[HUB_PORTS + 1];
    volatile u32 pending;               /* ports with a change (bit n = port n) */
    struct usb_hub *next;
} usb_hub;

static usb_hc *hcs[MAX_HC];
static int n_hc, next_id = 1;
static usb_dev *devices;
static usb_hub *hubs;
static kevent_t work, list_lock;
static volatile int thread_on, busy;
static spinlock_t init_lock = SPINLOCK_INIT;

#define NDEFER 32
static struct { void (*fn)(void *); void *arg; } dq[NDEFER];
static u32 dq_head, dq_tail;
static spinlock_t dq_lock = SPINLOCK_INIT;

static const char *speed_name(int s)
{
    static const char *n[] = { "?", "full-speed", "low-speed", "high-speed", "SuperSpeed", "SuperSpeed+" };
    return s >= 0 && s <= 5 ? n[s] : "?";
}

void usb_wake(void) { if (thread_on) kevent_set(&work); }

void usb_port_changed(usb_hc *hc, int port)
{
    if (!hc || port < 1 || port > 255) return;
    __atomic_fetch_or(&hc->pending[port >> 6], 1ull << (port & 63), __ATOMIC_SEQ_CST);
    usb_wake();
}

void usb_defer(void (*fn)(void *), void *arg)
{
    u64 f = spin_lock_irqsave(&dq_lock);
    int dup = 0;
    for (u32 i = dq_tail; i != dq_head; i++) if (dq[i % NDEFER].fn == fn && dq[i % NDEFER].arg == arg) dup = 1;
    if (!dup && dq_head - dq_tail < NDEFER) { dq[dq_head % NDEFER].fn = fn; dq[dq_head % NDEFER].arg = arg; dq_head++; }
    spin_unlock_irqrestore(&dq_lock, f);
    usb_wake();
}

void usb_defer_cancel(void *arg)
{
    u64 f = spin_lock_irqsave(&dq_lock);
    for (u32 i = dq_tail; i != dq_head; i++) if (dq[i % NDEFER].arg == arg) dq[i % NDEFER].fn = NULL;
    spin_unlock_irqrestore(&dq_lock, f);
}

/* ---- requests ------------------------------------------------------------ */
int usb_control(usb_dev *d, u8 type, u8 req, u16 value, u16 index, void *data, u16 len)
{
    if (d->gone) return USB_EGONE;
    u8 s[8] = { type, req, (u8)value, (u8)(value >> 8), (u8)index, (u8)(index >> 8), (u8)len, (u8)(len >> 8) };
    if (kmutex_lock(&d->ctl_lock)) return USB_EIO;
    int r = d->hc->ops->control(d, s, data, len, 5000);
    kmutex_unlock(&d->ctl_lock);
    return r;
}

int usb_get_descriptor(usb_dev *d, u8 type, u8 index, u16 lang, void *buf, u16 len)
{
    return usb_control(d, USB_DIR_IN, USB_REQ_GET_DESCRIPTOR, (u16)(type << 8 | index), lang, buf, len);
}

int usb_set_interface(usb_dev *d, u8 iface, u8 alt)
{
    return usb_control(d, USB_RT_STD_IF, USB_REQ_SET_INTERFACE, alt, iface, NULL, 0);
}

int usb_bulk(usb_ep *ep, void *data, u32 len, u32 timeout_ms)
{
    if (ep->dev->gone) return USB_EGONE;
    return ep->dev->hc->ops->bulk(ep, data, len, timeout_ms);
}

int usb_intr_start(usb_ep *ep, u16 len, usb_intr_cb cb, void *ctx)
{
    return ep->dev->hc->ops->intr_start(ep, len, cb, ctx);
}

int usb_iso_open(usb_ep *ep, int packets, const usb_iso_client *c)
{
    if (ep->dev->gone || !ep->dev->hc->ops->iso_open) return USB_EGONE;
    if (!ep->mps || ep->type != USB_EP_ISOC) return USB_EIO;
    return ep->dev->hc->ops->iso_open(ep, packets, c);
}
void usb_iso_close(usb_ep *ep) { if (ep->hcpriv) ep->dev->hc->ops->iso_close(ep); }

int usb_set_address(usb_dev *d)
{
    usb_hc *hc = d->hc;
    int a = 1;
    while (a < 128 && (hc->addr_used[a >> 5] & (1u << (a & 31)))) a++;
    if (a == 128) return -1;
    hc->addr_used[a >> 5] |= 1u << (a & 31);               /* usb thread only */
    d->hcaddr = 0;
    u8 s[8] = { USB_RT_STD_DEV, 5 /* SET_ADDRESS */, (u8)a, 0, 0, 0, 0, 0 };
    int r = hc->ops->control(d, s, NULL, 0, 1000);
    if (r < 0) { hc->addr_used[a >> 5] &= ~(1u << (a & 31)); return -1; }
    d->hcaddr = (u8)a;
    sleep_ms(2);                                           /* SET_ADDRESS recovery */
    return 0;
}

void usb_free_address(usb_dev *d)
{
    if (d->hcaddr && d->hcaddr < 128) d->hc->addr_used[d->hcaddr >> 5] &= ~(1u << (d->hcaddr & 31));
    d->hcaddr = 0;
}

int usb_intr_frames(usb_ep *ep, int max)
{
    int b = ep->interval, f;
    if (ep->dev->speed == USB_SPEED_HIGH) { b = b < 1 ? 1 : b > 16 ? 16 : b; f = b <= 4 ? 1 : 1 << (b - 4); }
    else f = b < 1 ? 1 : b;
    int p = 1;
    while (p * 2 <= f && p * 2 <= max) p *= 2;
    return p;
}

int usb_clear_halt(usb_ep *ep)
{
    return usb_control(ep->dev, USB_RT_STD_EP, USB_REQ_CLEAR_FEATURE, 0, ep->addr, NULL, 0);
}

usb_ep *usb_find_ep(usb_iface *i, int type, int in)
{
    for (int k = 0; k < i->n_ep; k++)
        if (i->ep[k]->type == type && !!(i->ep[k]->addr & 0x80) == !!in) return i->ep[k];
    return NULL;
}

const u8 *usb_find_desc(usb_dev *d, usb_iface *i, u8 type)
{
    for (u32 o = i->off + d->cfg[i->off]; o + 2 <= i->end && d->cfg[o] >= 2; o += d->cfg[o])
        if (d->cfg[o + 1] == type) return d->cfg + o;
    return NULL;
}

/* ---- enumeration ------------------------------------------------------------ */
static void parse_config(usb_dev *d)
{
    u8 *c = d->cfg;
    u32 n = d->cfg_len;
    usb_iface *cur = NULL;
    usb_ep *last = NULL;
    for (u32 o = 0; o + 2 <= n; o += c[o]) {
        u8 len = c[o], type = c[o + 1];
        if (len < 2 || o + len > n) break;
        if (type == USB_DT_INTERFACE && len >= 9) {
            if (cur) cur->end = (u16)o;
            cur = NULL; last = NULL;
            if (c[o + 3] == 0 && d->n_ifs < USB_MAX_IFS) {          /* alternate setting 0 only */
                cur = &d->ifs[d->n_ifs++];
                cur->num = c[o + 2]; cur->cls = c[o + 5]; cur->sub = c[o + 6]; cur->proto = c[o + 7];
                cur->off = (u16)o;
            }
        } else if (type == USB_DT_ENDPOINT && len >= 7 && cur && d->n_eps < USB_MAX_EPS && cur->n_ep < 8) {
            usb_ep *e = &d->eps[d->n_eps++];
            u16 w = le16(c + o + 4);
            e->addr = c[o + 2]; e->type = c[o + 3] & 3; e->mps = w & 0x7FF; e->mult = (w >> 11) & 3;
            e->interval = c[o + 6]; e->dev = d;
            cur->ep[cur->n_ep++] = e;
            last = e;
        } else if (type == USB_DT_SS_EP_COMP && len >= 6 && last) last->burst = c[o + 2];
    }
    if (cur) cur->end = (u16)n;
}

static void read_string(usb_dev *d, u8 index, char *out, int size)
{
    u8 buf[128];
    out[0] = 0;
    if (!index) return;
    u16 lang = 0x0409;
    if (usb_get_descriptor(d, USB_DT_STRING, 0, 0, buf, 4) >= 4) lang = le16(buf + 2);
    int r = usb_get_descriptor(d, USB_DT_STRING, index, lang, buf, sizeof buf);
    if (r < 2) return;
    int n = 0;
    for (int i = 2; i + 1 < r && i < buf[0] && n < size - 1; i += 2) {
        u16 ch = le16(buf + i);
        out[n++] = ch >= 32 && ch < 127 ? (char)ch : '?';
    }
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
}

/* ---- what Settings > About lists: HKLM\HARDWARE\DEVICEMAP\PORTALS USB, "Count" and "0", "1", ... = "where|name|what" ---- */
int cm_kset(const char *path, const char *value, u32 type, const void *data, u32 size) __attribute__((weak));
#define USB_KEY "MACHINE\\HARDWARE\\DEVICEMAP\\PORTALS USB"
#define NFAILED 6
static char failed[NFAILED][120];
static u32 n_failed;

static void publish_line(u32 i, const char *s)
{
    char nm[12];
    u16 w[260];
    u32 n = 0;
    while (s[n] && n < 259) { w[n] = (u8)s[n]; n++; }
    w[n] = 0;
    fmt_snprintf(nm, sizeof nm, "%u", i);
    cm_kset(USB_KEY, nm, 1, w, (n + 1) * 2);
}

void usb_publish(void *unused)
{
    (void)unused;
    if (!cm_kset) return;
    u32 n = 0;
    char b[260];
    for (usb_dev *d = devices; d && n < 30; d = d->next) {     /* this is the only thread that changes the list */
        int at = fmt_snprintf(b, sizeof b, "%s: %s|%04x:%04x %s|", d->hc->name, d->path, le16(d->desc + 8), le16(d->desc + 10), d->product);
        if (d->hub) at += fmt_snprintf(b + at, sizeof b - (u64)at, "hub, %d ports", d->hub->nports);
        int any = d->hub != NULL;
        for (int i = 0; i < d->n_ifs && at < (int)sizeof b - 8; i++) {
            char what[96] = "";
            if (!d->ifs[i].drv) continue;
            if (d->ifs[i].drv->describe) d->ifs[i].drv->describe(d, &d->ifs[i], what, sizeof what);
            at += fmt_snprintf(b + at, sizeof b - (u64)at, "%s%s", any ? "; " : "", what[0] ? what : d->ifs[i].drv->name);
            any = 1;
        }
        if (!any) fmt_snprintf(b + at, sizeof b - (u64)at, "no driver (class %02x/%02x/%02x)", d->n_ifs ? d->ifs[0].cls : 0, d->n_ifs ? d->ifs[0].sub : 0, d->n_ifs ? d->ifs[0].proto : 0);
        publish_line(n++, b);
    }
    for (u32 k = 0; k < NFAILED && k < n_failed; k++) publish_line(n++, failed[k]);
    cm_kset(USB_KEY, "Count", 4, &n, 4);
}
void usb_registry_ready(void) { if (thread_on) usb_defer(usb_publish, NULL); }

static const usb_class *const classes[] = { &usb_hid_class, &usb_msc_class, &usb_xpad_class, &usb_uac_class };
static int hub_init(usb_dev *d);

static usb_dev *attach(usb_hc *hc, usb_dev *parent, int port, int speed)
{
    usb_dev *d = kzalloc(sizeof *d);
    if (!d) return NULL;
    d->hc = hc; d->parent = parent; d->port = (u8)port; d->speed = (u8)speed;
    d->ep0.dev = d; d->ep0.type = USB_EP_CONTROL;
    kmutex_init(&d->ctl_lock);
    if (parent) {
        d->root_port = parent->root_port; d->depth = (u8)(parent->depth + 1);
        d->route = parent->route | (u32)(port > 15 ? 15 : port) << (4 * parent->depth);
        if (speed == USB_SPEED_FULL || speed == USB_SPEED_LOW) {
            if (parent->speed == USB_SPEED_HIGH) { d->tt_slot = parent->hcaddr; d->tt_port = (u8)port; }
            else { d->tt_slot = parent->tt_slot; d->tt_port = parent->tt_port; d->tt_mtt = parent->tt_mtt; }
        }
        fmt_snprintf(d->path, sizeof d->path, "%s.%d", parent->path, port);
    } else {
        d->root_port = (u8)port;
        fmt_snprintf(d->path, sizeof d->path, "port %d", port);
    }
    d->id = next_id++;
    const usb_hc_ops *ops = hc->ops;
    const char *why = "too deep";
    u8 c9[9];
    if (d->depth > 5) goto fail;
    why = "no address";
    if (ops->dev_add(d)) goto fail;
    sleep_ms(2);
    why = "no device descriptor";
    if (usb_get_descriptor(d, USB_DT_DEVICE, 0, 0, d->desc, 8) < 8) goto fail;
    u16 mps0 = speed >= USB_SPEED_SUPER ? (u16)(1u << (d->desc[7] & 15)) : d->desc[7];
    if (mps0 >= 8 && mps0 != d->ep0.mps && ops->ep0_mps(d, mps0)) goto fail;
    if (usb_get_descriptor(d, USB_DT_DEVICE, 0, 0, d->desc, 18) < 18) goto fail;
    why = "no configuration descriptor";
    if (usb_get_descriptor(d, USB_DT_CONFIG, 0, 0, c9, 9) < 9) goto fail;
    d->cfg_len = le16(c9 + 2);
    if (d->cfg_len > PAGE_SIZE) d->cfg_len = PAGE_SIZE;
    if (d->cfg_len < 9 || !(d->cfg = kzalloc(d->cfg_len))) goto fail;
    if (usb_get_descriptor(d, USB_DT_CONFIG, 0, 0, d->cfg, d->cfg_len) < 9) goto fail;
    parse_config(d);
    read_string(d, d->desc[15], d->product, sizeof d->product);
    if (!d->product[0]) read_string(d, d->desc[14], d->product, sizeof d->product);
    why = "endpoints not configured";
    if (ops->configure(d)) goto fail;
    why = "SET_CONFIGURATION failed";
    if (usb_control(d, USB_RT_STD_DEV, USB_REQ_SET_CONFIGURATION, d->cfg[5], 0, NULL, 0) < 0) goto fail;

    kmutex_lock(&list_lock);
    usb_dev **pp = &devices;
    while (*pp) pp = &(*pp)->next;
    *pp = d;
    kmutex_unlock(&list_lock);
    klog("usb", "device %d on %s: %s, %04x:%04x \"%s\", class %02x, %d interface(s)\n", d->id, d->path, speed_name(speed),
         le16(d->desc + 8), le16(d->desc + 10), d->product, d->desc[4] ? d->desc[4] : d->n_ifs ? d->ifs[0].cls : 0, d->n_ifs);
    if (d->desc[4] == 9 || (d->n_ifs && d->ifs[0].cls == 9)) { hub_init(d); return d; }
    int claimed = 0;
    usb_defer(usb_publish, NULL);
    for (int i = 0; i < d->n_ifs; i++)
        for (unsigned k = 0; k < sizeof classes / sizeof *classes && !d->ifs[i].drv; k++)
            if (classes[k]->probe(d, &d->ifs[i]) == 0) { d->ifs[i].drv = classes[k]; claimed++; }
    if (!claimed) klog("usb", "device %d: no driver for it (interface class %02x/%02x/%02x)\n", d->id,
                       d->n_ifs ? d->ifs[0].cls : 0, d->n_ifs ? d->ifs[0].sub : 0, d->n_ifs ? d->ifs[0].proto : 0);
    return d;
fail:
    klog("usb", "device on %s (%s): enumeration failed: %s\n", d->path, speed_name(speed), why);
    fmt_snprintf(failed[n_failed++ % NFAILED], sizeof failed[0], "%s: %s|%s device|not started: %s", hc->name, d->path, speed_name(speed), why);
    usb_defer(usb_publish, NULL);
    ops->dev_remove(d);
    kfree(d->cfg);
    kfree(d);
    return NULL;
}

static void detach(usb_dev *d)
{
    usb_hub *h = d->hub;
    if (h) {
        for (int p = 1; p <= h->nports; p++) if (h->child[p]) { detach(h->child[p]); h->child[p] = NULL; }
        for (usb_hub **pp = &hubs; *pp; pp = &(*pp)->next) if (*pp == h) { *pp = h->next; break; }
    }
    d->hc->ops->dev_gone(d);
    for (int i = 0; i < d->n_ifs; i++)
        if (d->ifs[i].drv && d->ifs[i].drv->disconnect) d->ifs[i].drv->disconnect(d, &d->ifs[i]);
    kmutex_lock(&list_lock);
    for (usb_dev **pp = &devices; *pp; pp = &(*pp)->next) if (*pp == d) { *pp = d->next; break; }
    kmutex_unlock(&list_lock);
    klog("usb", "device %d on %s (\"%s\") disconnected\n", d->id, d->path, d->product);
    d->hc->ops->dev_remove(d);
    usb_defer(usb_publish, NULL);
    kfree(h);
    kfree(d->cfg);
    kfree(d);
}

/* ---- hubs (USB 2 hub class) ------------------------------------------------- */
#define HUB_PORT_RESET 4
#define HUB_PORT_POWER 8
#define HUB_C_PORT_CONNECTION 16
#define HUB_C_PORT_RESET 20

static void hub_cb(usb_ep *ep, void *ctx, const u8 *data, int len)
{
    (void)ep;
    usb_hub *h = ctx;
    if (len <= 0 || !data) return;
    u32 bits = 0;
    for (int i = 0; i < len && i < 4; i++) bits |= (u32)data[i] << (8 * i);
    __atomic_fetch_or(&h->pending, bits & ~1u, __ATOMIC_SEQ_CST);  /* bit 0: the hub itself (power, overcurrent) */
    usb_wake();
}

static int hub_port_status(usb_dev *d, int p, u16 *st, u16 *ch)
{
    u8 b[4];
    if (usb_control(d, USB_DIR_IN | USB_RT_CLASS_OTHER, USB_REQ_GET_STATUS, 0, (u16)p, b, 4) < 4) return -1;
    *st = le16(b); *ch = le16(b + 2);
    return 0;
}

static int hub_init(usb_dev *d)
{
    if (d->speed >= USB_SPEED_SUPER) {
        klog("usb", "device %d: USB 3 hub - its SuperSpeed half is not supported yet (USB 2 devices behind it work)\n", d->id);
        return -1;
    }
    u8 hd[16];
    usb_ep *ep = d->n_ifs ? usb_find_ep(&d->ifs[0], USB_EP_INTR, 1) : NULL;
    if (!ep || usb_control(d, USB_DIR_IN | USB_RT_CLASS_DEV, USB_REQ_GET_DESCRIPTOR, USB_DT_HUB << 8, 0, hd, sizeof hd) < 7) {
        klog("usb", "device %d: hub without a hub descriptor or status endpoint\n", d->id);
        return -1;
    }
    usb_hub *h = kzalloc(sizeof *h);
    if (!h) return -1;
    h->d = d;
    h->nports = hd[2] > HUB_PORTS ? HUB_PORTS : hd[2];
    u16 chars = le16(hd + 3);
    if (d->hc->ops->hub_set(d, h->nports, (chars >> 5) & 3, 0))
        klog("usb", "device %d: the controller did not take the hub information\n", d->id);
    for (int p = 1; p <= h->nports; p++) usb_control(d, USB_RT_CLASS_OTHER, USB_REQ_SET_FEATURE, HUB_PORT_POWER, (u16)p, NULL, 0);
    sleep_ms(hd[5] * 2 < 100 ? 100 : hd[5] * 2);
    d->hub = h;
    h->pending = ((1u << (h->nports + 1)) - 1) & ~1u;
    h->next = hubs;
    hubs = h;
    if (usb_intr_start(ep, (u16)((h->nports + 8) / 8), hub_cb, h))
        klog("usb", "device %d: hub status endpoint failed; ports are checked only now\n", d->id);
    klog("usb", "device %d: hub with %d ports (%s)\n", d->id, h->nports,
         d->speed == USB_SPEED_HIGH ? "high-speed, transaction translator for low/full-speed devices" : "full-speed");
    return 0;
}

static void hub_port(usb_hub *h, int p)
{
    usb_dev *d = h->d;
    u16 st, ch;
    if (d->gone || hub_port_status(d, p, &st, &ch)) return;
    for (int b = 0; b < 5; b++)
        if (ch & (1u << b)) usb_control(d, USB_RT_CLASS_OTHER, USB_REQ_CLEAR_FEATURE, (u16)(HUB_C_PORT_CONNECTION + b), (u16)p, NULL, 0);
    usb_dev *c = h->child[p];
    if (ch & 1) h->fails[p] = 0;
    int conn = st & 1;
    if (c && (!conn || (ch & 1))) { detach(c); h->child[p] = c = NULL; }
    if (!conn || c || h->fails[p] >= 3) return;
    sleep_ms(100);                                         /* debounce */
    usb_control(d, USB_RT_CLASS_OTHER, USB_REQ_SET_FEATURE, HUB_PORT_RESET, (u16)p, NULL, 0);
    int i = 0;
    for (; i < 50; i++) {
        sleep_ms(10);
        if (hub_port_status(d, p, &st, &ch)) return;
        if ((ch & 0x10) || !(st & 0x10)) break;
    }
    usb_control(d, USB_RT_CLASS_OTHER, USB_REQ_CLEAR_FEATURE, HUB_C_PORT_RESET, (u16)p, NULL, 0);
    if (!(st & 1) || !(st & 2)) { h->fails[p]++; klog("usb", "%s.%d: port reset failed\n", d->path, p); return; }
    int speed = (st & 0x200) ? USB_SPEED_LOW : (st & 0x400) ? USB_SPEED_HIGH : USB_SPEED_FULL;
    sleep_ms(10);                                          /* reset recovery */
    c = attach(d->hc, d, p, speed);
    if (c) h->child[p] = c; else h->fails[p]++;
}

/* ---- root ports and the USB thread ------------------------------------------- */
static void root_port(usb_hc *hc, int p)
{
    int changed = 0, conn = hc->ops->port_status(hc, p, &changed);
    usb_dev *c = hc->root[p];
    if (changed) hc->fails[p] = 0;
    if (c && (!conn || changed)) { detach(c); hc->root[p] = c = NULL; }
    if (!conn || c || hc->fails[p] >= 3) return;
    int speed = hc->ops->port_reset(hc, p);
    if (speed == 0) return;                                /* handed to a companion controller */
    if (speed > 0) c = attach(hc, NULL, p, speed);
    if (c) hc->root[p] = c; else hc->fails[p]++;
}

static int run_one(void)
{
    for (int h = 0; h < n_hc; h++)
        for (int w = 0; w < 4; w++) {
            if (hcs[h]->off) continue;
            u64 bits = __atomic_exchange_n(&hcs[h]->pending[w], 0, __ATOMIC_SEQ_CST);
            if (!bits) continue;
            for (; bits; bits &= bits - 1) root_port(hcs[h], w * 64 + __builtin_ctzll(bits));
            return 1;
        }
    for (usb_hub *h = hubs; h; h = h->next) {
        u32 bits = __atomic_exchange_n(&h->pending, 0, __ATOMIC_SEQ_CST);
        if (!bits) continue;
        for (; bits; bits &= bits - 1) hub_port(h, __builtin_ctz(bits));   /* h stays: only its parent can remove it */
        return 1;
    }
    u64 f = spin_lock_irqsave(&dq_lock);
    if (dq_tail != dq_head) {
        void (*fn)(void *) = dq[dq_tail % NDEFER].fn;
        void *arg = dq[dq_tail % NDEFER].arg;
        dq_tail++;
        spin_unlock_irqrestore(&dq_lock, f);
        if (fn) fn(arg);
        return 1;
    }
    spin_unlock_irqrestore(&dq_lock, f);
    return 0;
}

/* ---- S3 (kapi.h pm_register) ------------------------------------------------------
 * The bus loses its power: for USB, sleeping is unplugging everything and
 * plugging it in again. Before: every device of the controller is detached
 * (by the USB thread, as always) and the controller stopped. After: it is
 * reset and its ports are enumerated anew. A stick gets a new block device
 * then, so files open on one keep the machine awake. */
int usb_msc_is(blockdev_t *b, void *ctx);
int vfs_open_on(int (*is_it)(blockdev_t *b, void *ctx), void *ctx) __attribute__((weak));

static const char *usb_pm_blocked(void *ctx)
{
    (void)ctx;
    int n = vfs_open_on ? vfs_open_on(usb_msc_is, NULL) : 0;
    return n < 0 ? "Portals runs from a USB disk, which is gone while the machine sleeps" : n ? "files are open on a USB disk (close them first)" : NULL;
}

static void pm_off_work(void *arg)
{
    usb_hc *hc = arg;
    hc->off = 1;
    for (int p = 255; p > 0; p--) if (hc->root[p]) { detach(hc->root[p]); hc->root[p] = NULL; }
    hc->ops->stop(hc);
    kevent_set(&hc->pm_ev);
}
static void pm_on_work(void *arg)
{
    usb_hc *hc = arg;
    if (hc->ops->start(hc)) klog("usb", "%s: the controller did not start again\n", hc->name);
    memset(hc->fails, 0, sizeof hc->fails);
    hc->off = 0;
    for (int p = 1; p <= hc->nports; p++) usb_port_changed(hc, p);
    kevent_set(&hc->pm_ev);
}
static int usb_pm_quiesce(void *ctx)
{
    usb_hc *hc = ctx;
    kevent_reset(&hc->pm_ev);
    usb_defer(pm_off_work, hc);
    for (int i = 0; i < 300; i++) if (kevent_wait(&hc->pm_ev, 100) == 0) return 0;
    return -1;
}
static void usb_pm_thaw(void *ctx)
{
    usb_hc *hc = ctx;
    kevent_reset(&hc->pm_ev);
    usb_defer(pm_on_work, hc);
    kevent_wait(&hc->pm_ev, 10000);                        /* in order: EHCI before its companions */
}

void usb_pm_register(usb_hc *hc, pci_dev_t *pci)
{
    kevent_init(&hc->pm_ev, 0, 0);
    hc->pm = (pm_dev_t){ .name = hc->name, .pci = pci, .order = PM_USB, .blocked = usb_pm_blocked, .quiesce = usb_pm_quiesce, .thaw = usb_pm_thaw, .ctx = hc };
    pm_register(&hc->pm);
}

static void usb_thread(void *arg)
{
    (void)arg;
    for (;;) {
        busy = 1;
        while (run_one()) ;
        busy = 0;
        kevent_wait(&work, KWAIT_INFINITE);
    }
}

static int anything_pending(void)
{
    for (int h = 0; h < n_hc; h++) for (int w = 0; w < 4; w++) if (hcs[h]->pending[w] && !hcs[h]->off) return 1;
    for (usb_hub *h = hubs; h; h = h->next) if (h->pending) return 1;
    return dq_tail != dq_head;
}

void usb_settle(u64 timeout_ms)
{
    u64 end = tick_ms() + timeout_ms;
    sleep_ms(30);
    while (tick_ms() < end && (busy || anything_pending())) sleep_ms(20);
}

static void usb_shell(const char *args);

usb_hc *usb_hc_register(const usb_hc_ops *ops, void *priv, int nports, const char *name)
{
    u64 f = spin_lock_irqsave(&init_lock);
    int first = !thread_on && !n_hc;
    if (first) { kevent_init(&work, 0, 0); kmutex_init(&list_lock); }
    spin_unlock_irqrestore(&init_lock, f);
    if (n_hc >= MAX_HC) return NULL;
    usb_hc *hc = kzalloc(sizeof *hc);
    if (!hc) return NULL;
    hc->ops = ops; hc->priv = priv; hc->nports = nports; hc->id = n_hc;
    strncpy(hc->name, name, sizeof hc->name - 1);
    hcs[n_hc++] = hc;
    if (first) {
        thread_on = 1;
        kthread_create("usb", usb_thread, NULL);
        kapi_shell_command("usb", "USB devices (usb crc <file>, usb write <file> <text>)", usb_shell);
    }
    return hc;
}

/* ---- the "usb" shell command ---------------------------------------------- */
static u32 crc32(const u8 *p, u64 n, u32 crc)
{
    crc = ~crc;
    while (n--) { crc ^= *p++; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1)); }
    return ~crc;
}

static int open_file(const char *path, int flags, volume_t **v, void **f)
{
    if (!path[0] || path[1] != ':' || !(*v = fs_volume(path[0]))) return -1;
    path += 2;
    while (*path == '\\' || *path == '/') path++;
    return (*v)->fs->open((*v)->vol, path, flags, f);
}

static void usb_shell(const char *args)
{
    while (*args == ' ') args++;
    volume_t *v;
    void *f;
    if (!strncmp(args, "crc ", 4)) {                       /* checksum of a file (tests) */
        const char *path = args + 4;
        u8 *buf = kmalloc(16384);
        if (!buf || open_file(path, FS_O_READ, &v, &f)) { kprintf("usb crc: cannot open %s\n", path); kfree(buf); return; }
        u64 off = 0;
        u32 c = 0;
        s64 n;
        while ((n = v->fs->read(f, off, buf, 16384)) > 0) { c = crc32(buf, (u64)n, c); off += (u64)n; }
        v->fs->close(f);
        kfree(buf);
        kprintf("usb crc: %s: %llu bytes, crc32 %08x%s\n", path, off, c, n < 0 ? " (read error)" : "");
        return;
    }
    if (!strncmp(args, "write ", 6)) {                     /* write a line to a file (tests) */
        char path[128];
        const char *s = args + 6;
        int i = 0;
        while (*s && *s != ' ' && i < 127) path[i++] = *s++;
        path[i] = 0;
        while (*s == ' ') s++;
        char text[256];
        int n = fmt_snprintf(text, sizeof text, "%s\r\n", s);
        if (open_file(path, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC, &v, &f)) { kprintf("usb write: cannot create %s\n", path); return; }
        s64 w = v->fs->write(f, 0, text, (u64)n);
        v->fs->close(f);
        kprintf("usb write: %s: %lld bytes written\n", path, w);
        return;
    }
    if (!n_hc) { kprintf("USB: no USB host controller (xHCI, EHCI, UHCI, OHCI) found\n"); return; }
    kmutex_lock(&list_lock);
    for (int h = 0; h < n_hc; h++) {
        usb_hc *hc = hcs[h];
        kprintf("%s: %s; %llu interrupts\n", hc->name, hc->info, hc->irqs);
        for (usb_dev *d = devices; d; d = d->next) {
            if (d->hc != hc) continue;
            char what[96] = "";
            if (d->hub) fmt_snprintf(what, sizeof what, "hub, %d ports", d->hub->nports);
            for (int i = 0; i < d->n_ifs && !what[0]; i++)
                if (d->ifs[i].drv && d->ifs[i].drv->describe) d->ifs[i].drv->describe(d, &d->ifs[i], what, sizeof what);
            kprintf("  %*s%2d %-9s %-11s %04x:%04x %-24s %s\n", d->depth * 2, "", d->id, d->path, speed_name(d->speed),
                    le16(d->desc + 8), le16(d->desc + 10), d->product, what[0] ? what : "(no driver)");
        }
    }
    kmutex_unlock(&list_lock);
}
