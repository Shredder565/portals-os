/*
 * hid.c - USB HID: keyboards, mice and tablets.
 *
 * Keyboards use the boot protocol (SET_PROTOCOL 0): 8-byte reports with the
 * modifier bits and up to six pressed keys (HID usage IDs). We compare each
 * report with the previous one and push key-down/key-up events to the
 * kernel's input queue exactly like the PS/2 driver (src/keyboard.c):
 * Windows virtual-key code, set-1 scan code (0xE0xx for extended keys),
 * the US-layout character, KMOD_* flags; typed characters also go to the
 * text console while no GUI owns the screen. Key repeat is the consumer's
 * job (like Windows' auto-repeat from the key-down state). Caps/Num/Scroll
 * Lock are shared by all USB keyboards; their LEDs are set with
 * SET_REPORT(output) from the USB thread.
 *
 * Mice and tablets: the report descriptor is parsed (buttons, X, Y, wheel:
 * bit offsets, sizes, logical ranges, report IDs). Relative X/Y = mouse,
 * absolute X/Y = tablet (QEMU "-device usb-tablet", VirtualBox's default
 * pointing device). Tablet positions go to the queue as INPUT_MOUSE events
 * with INPUT_MOUSE_ABSOLUTE set and dx/dy scaled to 0..65535 over the whole
 * screen (kapi.h). An interface may describe several pointer reports (wireless
 * receivers do: one for the mouse, one that is never sent; or the buttons in a
 * report of their own), so there is one layout per report ID. A boot mouse whose
 * report descriptor we cannot use is switched to the boot protocol (3 buttons, X, Y,
 * maybe a wheel byte); the others are asked for the report protocol, because the
 * firmware may have left them in the boot protocol, and one that goes on sending
 * boot reports (no report ID in front) is understood too.
 *
 * Joysticks and game pads (application collection Joystick, Game Pad or
 * Multi-axis Controller, and DualShock 4 / DualSense): drivers/input/gamepad.c
 * turns their reports into the state programs read; vibration of the two Sony
 * pads goes out as their output report. Xbox pads are not HID: xpad.c.
 */
#include "usb.h"
#include "input/hidparse.h"
#include "input/gamepad.h"

#define HID_KBD    1
#define HID_MOUSE  2
#define HID_TABLET 3
#define HID_PAD    4
#define HID_SET_REPORT   0x09
#define HID_SET_IDLE     0x0A
#define HID_SET_PROTOCOL 0x0B

typedef struct { u16 off; u8 size, sgn, rel, rid; s32 min, max; } hfield;

#define HID_LAYOUTS 6
typedef struct { u8 rid; int nbuttons; hfield x, y, wheel, btn[8]; } hlayout;

typedef struct hid_pad { pad_dev p; pad_map m; pad_state st; u8 *rdesc; struct hid_dev *h; } hid_pad;

typedef struct hid_dev {
    hid_pad *pad;
    usb_dev *d;
    usb_iface *intf;
    usb_ep *ep;
    int kind, ids, nlay, boot, zeros;
    hlayout lay[HID_LAYOUTS + 1];      /* the last one: the boot protocol */
    u8 prev[8], buttons;
    u32 reports, moves;                /* for "usb" and Settings > About */
    u8 last[8], nlast;
    struct hid_dev *next;
} hid_dev;

static hid_dev *keyboards;             /* usb thread only */
static volatile u8 locks = 1;          /* bit 0 Num Lock, 1 Caps Lock, 2 Scroll Lock (= the LED bits) */

/* ---- keyboard ---------------------------------------------------------------- */
typedef struct { u16 sc; u8 vk; char n, s; } keydef;
static keydef keys[0x68];
static const keydef mod_keys[8] = {
    { 0x1D, 0xA2, 0, 0 }, { 0x2A, 0xA0, 0, 0 }, { 0x38, 0xA4, 0, 0 }, { 0xE05B, 0x5B, 0, 0 },
    { 0xE01D, 0xA3, 0, 0 }, { 0x36, 0xA1, 0, 0 }, { 0xE038, 0xA5, 0, 0 }, { 0xE05C, 0x5C, 0, 0 },
};
static const u8 numpad_nav[11] = { 0x23, 0x28, 0x22, 0x25, 0x0C, 0x27, 0x24, 0x26, 0x21, 0x2D, 0x2E };

static void keys_init(void)
{
    static const u8 letter_sc[26] = { 0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                      0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C };
    static const u8 numpad_sc[11] = { 0x4F, 0x50, 0x51, 0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49, 0x52, 0x53 };
    static const struct { u8 usage; keydef k; } rest[] = {
        { 0x28, { 0x1C, 0x0D, '\r', '\r' } }, { 0x29, { 0x01, 0x1B, 27, 27 } },    { 0x2A, { 0x0E, 0x08, 8, 8 } },
        { 0x2B, { 0x0F, 0x09, '\t', '\t' } }, { 0x2C, { 0x39, 0x20, ' ', ' ' } },  { 0x2D, { 0x0C, 0xBD, '-', '_' } },
        { 0x2E, { 0x0D, 0xBB, '=', '+' } },   { 0x2F, { 0x1A, 0xDB, '[', '{' } },  { 0x30, { 0x1B, 0xDD, ']', '}' } },
        { 0x31, { 0x2B, 0xDC, '\\', '|' } },  { 0x32, { 0x2B, 0xDC, '\\', '|' } }, { 0x33, { 0x27, 0xBA, ';', ':' } },
        { 0x34, { 0x28, 0xDE, '\'', '"' } },  { 0x35, { 0x29, 0xC0, '`', '~' } },  { 0x36, { 0x33, 0xBC, ',', '<' } },
        { 0x37, { 0x34, 0xBE, '.', '>' } },   { 0x38, { 0x35, 0xBF, '/', '?' } },  { 0x39, { 0x3A, 0x14, 0, 0 } },
        { 0x44, { 0x57, 0x7A, 0, 0 } },       { 0x45, { 0x58, 0x7B, 0, 0 } },      { 0x46, { 0xE037, 0x2C, 0, 0 } },
        { 0x47, { 0x46, 0x91, 0, 0 } },       { 0x48, { 0xE046, 0x13, 0, 0 } },    { 0x49, { 0xE052, 0x2D, 0, 0 } },
        { 0x4A, { 0xE047, 0x24, 0, 0 } },     { 0x4B, { 0xE049, 0x21, 0, 0 } },    { 0x4C, { 0xE053, 0x2E, 0, 0 } },
        { 0x4D, { 0xE04F, 0x23, 0, 0 } },     { 0x4E, { 0xE051, 0x22, 0, 0 } },    { 0x4F, { 0xE04D, 0x27, 0, 0 } },
        { 0x50, { 0xE04B, 0x25, 0, 0 } },     { 0x51, { 0xE050, 0x28, 0, 0 } },    { 0x52, { 0xE048, 0x26, 0, 0 } },
        { 0x53, { 0x45, 0x90, 0, 0 } },       { 0x54, { 0xE035, 0x6F, '/', '/' } }, { 0x55, { 0x37, 0x6A, '*', '*' } },
        { 0x56, { 0x4A, 0x6D, '-', '-' } },   { 0x57, { 0x4E, 0x6B, '+', '+' } },  { 0x58, { 0xE01C, 0x0D, '\r', '\r' } },
        { 0x64, { 0x56, 0xE2, '\\', '|' } },  { 0x65, { 0xE05D, 0x5D, 0, 0 } },
    };
    for (int i = 0; i < 26; i++) keys[4 + i] = (keydef){ letter_sc[i], (u8)('A' + i), (char)('a' + i), (char)('A' + i) };
    for (int i = 0; i < 10; i++) keys[0x1E + i] = (keydef){ (u16)(0x02 + i), (u8)(i < 9 ? '1' + i : '0'), "1234567890"[i], "!@#$%^&*()"[i] };
    for (int i = 0; i < 10; i++) keys[0x3A + i] = (keydef){ (u16)(0x3B + i), (u8)(0x70 + i), 0, 0 };        /* F1-F10 */
    for (int i = 0; i < 11; i++) keys[0x59 + i] = (keydef){ numpad_sc[i], numpad_nav[i], "1234567890."[i], "1234567890."[i] };
    for (unsigned i = 0; i < sizeof rest / sizeof *rest; i++) keys[rest[i].usage] = rest[i].k;
}

static u8 kmods(u8 m)
{
    return (u8)(((m & 0x22) ? KMOD_SHIFT : 0) | ((m & 0x11) ? KMOD_CTRL : 0) | ((m & 0x44) ? KMOD_ALT : 0) | ((locks & 2) ? KMOD_CAPS : 0));
}

static void push_key(u16 sc, u16 vk, u32 ch, int down, u8 mods)
{
    input_event_t e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_KEY; e.pressed = (u8)down; e.vk = vk; e.scancode = sc; e.ch = ch; e.mods = mods;
    e.time_ms = tick_ms();
    input_push(&e);
}

static void set_leds(void *arg);

static void key(u8 usage, int down, u8 m)
{
    if (usage >= sizeof keys / sizeof *keys || !keys[usage].vk) return;
    keydef k = keys[usage];
    int shift = (m & 0x22) != 0;
    if (down && (usage == 0x39 || usage == 0x53 || usage == 0x47)) {
        locks ^= usage == 0x53 ? 1 : usage == 0x39 ? 2 : 4;
        usb_defer(set_leds, NULL);
    }
    char c = shift ? k.s : k.n;
    if (usage >= 0x59 && usage <= 0x63) {                      /* numpad: digits with Num Lock, else navigation */
        if ((locks & 1) && !shift) k.vk = usage == 0x63 ? 0x6E : (u8)(0x60 + (usage == 0x62 ? 0 : usage - 0x58));
        else c = 0;
    }
    if ((locks & 2) && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) c ^= 0x20;
    push_key(k.sc, k.vk, (u8)c, down, kmods(m));
}

static int has(const u8 *r, u8 k) { for (int i = 2; i < 8; i++) if (r[i] == k) return 1; return 0; }

static void kbd_report(hid_dev *h, const u8 *data, int len)
{
    u8 cur[8] = { 0 };
    memcpy(cur, data, len < 8 ? (u32)len : 8);
    if (cur[2] == 1) return;                                   /* phantom state (too many keys) */
    u8 m = h->prev[0];
    for (int b = 0; b < 8; b++) {
        if (!((m ^ cur[0]) & (1u << b))) continue;
        push_key(mod_keys[b].sc, mod_keys[b].vk, 0, (cur[0] >> b) & 1, kmods(m));
        m ^= (u8)(1u << b);
    }
    for (int i = 2; i < 8; i++) if (h->prev[i] > 3 && !has(cur, h->prev[i])) key(h->prev[i], 0, m);
    for (int i = 2; i < 8; i++) if (cur[i] > 3 && !has(h->prev, cur[i])) key(cur[i], 1, m);
    memcpy(h->prev, cur, 8);
}

/* LEDs of every USB keyboard (usb thread). */
static void set_leds(void *arg)
{
    (void)arg;
    for (hid_dev *h = keyboards; h; h = h->next) {
        u8 v = locks & 7;
        usb_control(h->d, USB_RT_CLASS_IF, HID_SET_REPORT, 0x0200, h->intf->num, &v, 1);
    }
}

/* ---- report descriptors -------------------------------------------------------- */
/* The descriptor is parsed by the parser all HID transports share
 * (drivers/input/hidparse.c, also used for I2C touchpads); here we pick the
 * fields of a pointer: X, Y, wheel, buttons 1..8. */
static hlayout *layout_of(hid_dev *h, u8 rid, int make)
{
    for (int i = 0; i < h->nlay; i++) if (h->lay[i].rid == rid) return &h->lay[i];
    if (!make || h->nlay == HID_LAYOUTS) return NULL;
    h->lay[h->nlay].rid = rid;
    return &h->lay[h->nlay++];
}

/* 1 = there is a pointer */
static int parse_report(hid_dev *h, const u8 *p, int n)
{
    hid_desc *d = hid_parse ? kmalloc(sizeof *d) : NULL;       /* no drivers/input: boot protocol */
    if (!d) return 0;
    if (hid_parse(p, n, d) > 0) {
        h->ids = d->uses_ids;
        for (int i = 0; i < d->n; i++) {
            const hid_field *q = &d->f[i];
            if (q->type != HID_INPUT || (q->flags & HID_F_ARRAY) || !q->bits || q->bits > 32) continue;
            if (q->app == 0x00010004 || q->app == 0x00010005 || q->app == 0x00010008) continue;      /* a joystick's axes are not a pointer */
            hfield f = { q->bitoff, q->bits, (q->flags & HID_F_SIGNED) != 0, (q->flags & HID_F_REL) != 0, q->report_id, q->lmin, q->lmax };
            u32 u = q->usage;
            int xy = u == HID_U_X || u == HID_U_Y, mouse = q->app == HID_U_MOUSE || q->app == HID_U_POINTER;
            int button = (u >> 16) == 9 && (u & 0xFFFF) >= 1 && (u & 0xFFFF) <= 8;
            if (!xy && u != HID_U_WHEEL && !button) continue;
            hlayout *l = layout_of(h, q->report_id, xy || mouse);        /* buttons elsewhere (a pen, a keypad) are not the mouse's */
            if (!l) continue;
            if (u == HID_U_X) { if (!l->x.size) l->x = f; }
            else if (u == HID_U_Y) { if (!l->y.size) l->y = f; }
            else if (u == HID_U_WHEEL) { if (!l->wheel.size) l->wheel = f; }
            else if (!l->btn[(u & 0xFFFF) - 1].size) { l->btn[(u & 0xFFFF) - 1] = f; if (l->nbuttons < (int)(u & 0xFFFF)) l->nbuttons = (int)(u & 0xFFFF); }
        }
    }
    kfree(d);
    int abs = 0, rel = 0;
    for (int i = 0; i < h->nlay; i++) {
        hlayout *l = &h->lay[i];
        if (!l->x.size != !l->y.size) l->x.size = l->y.size = 0;         /* one axis is a dial, not a pointer */
        if (l->x.size) { if (l->x.rel) rel = 1; else abs = 1; }
    }
    h->kind = rel ? HID_MOUSE : abs ? HID_TABLET : 0;
    return h->kind != 0;
}

static s32 getf(const u8 *d, int len, const hfield *f)
{
    u32 v = 0;
    for (int i = 0; i < f->size; i++) {
        int bit = f->off + i;
        if (bit / 8 >= len) return 0;
        if ((d[bit >> 3] >> (bit & 7)) & 1) v |= 1u << i;
    }
    if (f->sgn && f->size < 32 && ((v >> (f->size - 1)) & 1)) v |= ~0u << f->size;
    return (s32)v;
}

static s32 scale(s32 v, const hfield *f)
{
    if (f->max <= f->min) return 0;
    if (v < f->min) v = f->min;
    if (v > f->max) v = f->max;
    return (s32)((s64)(v - f->min) * 65535 / (f->max - f->min));
}

static void boot_layout(hlayout *l)
{
    memset(l, 0, sizeof *l);
    l->nbuttons = 3;
    for (int k = 0; k < 3; k++) l->btn[k] = (hfield){ (u16)k, 1, 0, 1, 0, 0, 1 };
    l->x = (hfield){ 8, 8, 1, 1, 0, -127, 127 };
    l->y = (hfield){ 16, 8, 1, 1, 0, -127, 127 };
    l->wheel = (hfield){ 24, 8, 1, 1, 0, -127, 127 };          /* only if the mouse sends a 4th byte */
}

static void pointer_report(hid_dev *h, const u8 *d, int len)
{
    hlayout *l = NULL;
    /* 0 is no report ID: a mouse that sends it is still in the boot protocol (SET_PROTOCOL did not reach it) */
    if (h->ids && !h->boot && h->intf->sub == 1 && h->intf->proto == 2) {
        h->zeros = d[0] == 0 && len >= 3 && len <= 8 ? h->zeros + 1 : 0;
        if (h->zeros == 3) h->boot = 1;
    }
    if (h->boot) l = &h->lay[HID_LAYOUTS];
    else if (h->ids) {
        if (len < 1 || !(l = layout_of(h, d[0], 0))) return;
        d++; len--;
    } else l = layout_of(h, 0, 0);
    if (!l) return;
    input_event_t e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_MOUSE;
    e.buttons = l->nbuttons ? 0 : h->buttons;                  /* a report without buttons does not release them */
    for (int k = 0; k < l->nbuttons; k++) if (l->btn[k].size && getf(d, len, &l->btn[k])) e.buttons |= (u8)(1u << k);
    /* HID buttons 1, 2, 3 = left, right, middle; 4, 5 = back, forward (as kapi bits 3, 4) */
    if (l->x.size) {
        s32 x = getf(d, len, &l->x), y = getf(d, len, &l->y);
        if (!l->x.rel) { e.pressed = INPUT_MOUSE_ABSOLUTE; e.dx = scale(x, &l->x); e.dy = scale(y, &l->y); }
        else { e.dx = x; e.dy = y; }
        if (x || y) h->moves++;
    }
    if (l->wheel.size) e.dz = getf(d, len, &l->wheel);
    h->buttons = e.buttons;
    e.time_ms = tick_ms();
    input_push(&e);
}

static void hid_cb(usb_ep *ep, void *ctx, const u8 *data, int len)
{
    (void)ep;
    hid_dev *h = ctx;
    if (len <= 0 || !data) return;
    h->nlast = (u8)(len < 8 ? len : 8);
    memcpy(h->last, data, h->nlast);
    u32 c = ++h->reports;
    if (c == 1 || c == 20 || c == 200 || c == 2000) usb_defer(usb_publish, NULL);     /* the list in Settings: seen now and then */
    if (h->kind == HID_KBD) kbd_report(h, data, len);
    else if (h->kind == HID_PAD) {
        hid_pad *g = h->pad;
        u8 r[80];                                              /* for raw input: the ID byte is always there, 0 without IDs */
        if (!pad_hid_report(&g->m, data, len, &g->st)) return;
        if (len > (int)sizeof r - 1) len = (int)sizeof r - 1;
        r[0] = 0;
        memcpy(r + !g->m.ids, data, (u64)len);
        pad_input(&g->p, &g->st, r, len + !g->m.ids);
    }
    else pointer_report(h, data, len);
}

/* ---- game controllers ---------------------------------------------------------------- */
static void hid_pad_out(void *arg)                             /* usb thread: the motors as last wished */
{
    hid_pad *g = arg;
    hid_dev *h = g->h;
    u8 out[64];
    int n = pad_rumble_hid(g->m.kind, out, g->p.want_big, g->p.want_small);
    if (n <= 0 || h->d->gone) return;
    usb_ep *ep = usb_find_ep(h->intf, USB_EP_INTR, 0);
    if (ep) usb_bulk(ep, out, (u32)n, 200);
    else usb_control(h->d, USB_RT_CLASS_IF, HID_SET_REPORT, (u16)(0x0200 | out[0]), h->intf->num, out, (u16)n);
}
static int hid_pad_rumble(pad_dev *p, u16 big, u16 small_) { (void)big; (void)small_; usb_defer(hid_pad_out, p->priv); return 0; }

/* rd (kept if it is a pad) */
static int hid_pad_probe(hid_dev *h, u8 *rd, int len, char *what, int size)
{
    if (!pad_map_init || !pad_add || !hid_parse || len <= 0) return -1;
    usb_dev *d = h->d;
    hid_desc *hd = kmalloc(sizeof *hd);
    hid_pad *g = kzalloc(sizeof *g);
    if (!hd || !g || hid_parse(rd, len, hd) <= 0 || pad_map_init(&g->m, hd, le16(d->desc + 8), le16(d->desc + 10))) { kfree(hd); kfree(g); return -1; }
    int longest = 0, app = 0;
    for (int i = 0; i < 256; i++) { int b = hid_report_bytes(hd, HID_INPUT, i); if (b > longest) longest = b; }
    for (int i = 0; i < hd->napp && !app; i++) if (hd->app[i] == 0x00010004 || hd->app[i] == 0x00010005 || hd->app[i] == 0x00010008) app = (int)(hd->app[i] & 15);
    kfree(hd);
    pad_info *n = &g->p.info;
    n->vid = le16(d->desc + 8); n->pid = le16(d->desc + 10); n->version = le16(d->desc + 12);
    n->kind = g->m.kind; n->nbtn = g->m.nbtn; n->npov = g->m.npov; n->naxes = g->m.naxes; n->axis_mask = g->m.axis_mask;
    n->motors = g->m.kind != PAD_KIND_GENERIC ? 2 : 0;
    n->hid = 1; n->usage = app ? app : 5; n->in_len = longest + 1;
    const char *nm = d->product[0] ? d->product : "Game controller";
    if (g->m.kind == PAD_KIND_DS4) nm = "DualShock 4 Wireless Controller";
    if (g->m.kind == PAD_KIND_DS5) nm = "DualSense Wireless Controller";
    strncpy(n->name, nm, sizeof n->name - 1);
    g->h = h; g->rdesc = rd;
    g->p.rdesc = rd; g->p.rdesc_len = (u16)len; g->p.priv = g;
    if (n->motors) g->p.rumble = hid_pad_rumble;
    pad_neutral(&g->st);
    h->pad = g;
    h->kind = HID_PAD;
    fmt_snprintf(what, (size_t)size, "%s, %d buttons, %d axes, %d hats", app == 4 ? "joystick" : "game pad", n->nbtn, n->naxes, n->npov);
    return 0;
}

/* ---- probe / disconnect ---------------------------------------------------------- */
static int hid_probe(usb_dev *d, usb_iface *i)
{
    if (i->cls != 3) return -1;
    usb_ep *ep = usb_find_ep(i, USB_EP_INTR, 1);
    if (!ep) return -1;
    if (!keys[4].vk) keys_init();
    hid_dev *h = kzalloc(sizeof *h);
    if (!h) return -1;
    h->d = d; h->intf = i; h->ep = ep;
    char what[64];
    if (i->sub == 1 && i->proto == 1) {
        usb_control(d, USB_RT_CLASS_IF, HID_SET_PROTOCOL, 0, i->num, NULL, 0);    /* boot protocol */
        h->kind = HID_KBD;
        fmt_snprintf(what, sizeof what, "keyboard (boot protocol)");
    } else {
        const u8 *hd = usb_find_desc(d, i, USB_DT_HID);
        u16 rlen = 0;
        for (int k = 0; hd && hd[0] >= 9 && k < hd[5] && 9 + 3 * k <= hd[0]; k++)
            if (hd[6 + 3 * k] == USB_DT_REPORT) rlen = le16(hd + 7 + 3 * k);
        u8 *rd = rlen ? kmalloc(rlen) : NULL;
        int r = rd ? usb_control(d, USB_DIR_IN | USB_RT_STD_IF, USB_REQ_GET_DESCRIPTOR, USB_DT_REPORT << 8, i->num, rd, rlen) : -1;
        int isptr = r > 0 && parse_report(h, rd, r);
        if (!isptr && r > 0 && hid_pad_probe(h, rd, r, what, sizeof what) == 0) rd = NULL;     /* the pad keeps it */
        kfree(rd);
        if (h->kind == HID_PAD) ;
        else if (isptr) {
            hlayout *l = h->lay;
            int nb = 0, wheel = 0;
            for (int k = 0; k < h->nlay; k++) {
                if (h->lay[k].x.size && (!l->x.size || h->lay[k].x.rel > l->x.rel)) l = &h->lay[k];
                if (h->lay[k].nbuttons > nb) nb = h->lay[k].nbuttons;
                wheel |= h->lay[k].wheel.size;
            }
            if (i->sub == 1 && i->proto == 2) {                /* the BIOS uses the boot protocol; do not count on the reset */
                usb_control(d, USB_RT_CLASS_IF, HID_SET_PROTOCOL, 1, i->num, NULL, 0);
                boot_layout(&h->lay[HID_LAYOUTS]);
            }
            if (h->kind == HID_TABLET) fmt_snprintf(what, sizeof what, "tablet (absolute, %d..%d), %d buttons", l->x.min, l->x.max, nb);
            else fmt_snprintf(what, sizeof what, "mouse, %d buttons%s", nb, wheel ? ", wheel" : "");
        } else if (i->sub == 1 && i->proto == 2) {
            usb_control(d, USB_RT_CLASS_IF, HID_SET_PROTOCOL, 0, i->num, NULL, 0);
            memset(h, 0, sizeof *h);
            h->d = d; h->intf = i; h->ep = ep; h->kind = HID_MOUSE; h->boot = 1;
            boot_layout(&h->lay[HID_LAYOUTS]);
            fmt_snprintf(what, sizeof what, "mouse (boot protocol)");
        } else {
            kfree(h);
            return -1;                                         /* not a pointer we understand (yet) */
        }
    }
    usb_control(d, USB_RT_CLASS_IF, HID_SET_IDLE, 0, i->num, NULL, 0);           /* report only on change */
    i->drvdata = h;
    if (h->kind == HID_PAD) pad_add(&h->pad->p);
    if (usb_intr_start(ep, ep->mps, hid_cb, h)) {
        if (h->pad) { pad_remove(&h->pad->p); usb_defer_cancel(h->pad); kfree(h->pad->rdesc); kfree(h->pad); }
        i->drvdata = NULL;
        kfree(h);
        return -1;
    }
    if (h->kind == HID_KBD) { h->next = keyboards; keyboards = h; set_leds(NULL); }
    klog("usb", "device %d: HID %s\n", d->id, what);
    return 0;
}

static void hid_disconnect(usb_dev *d, usb_iface *i)
{
    (void)d;
    hid_dev *h = i->drvdata;
    if (!h) return;
    if (h->kind == HID_PAD) {
        pad_remove(&h->pad->p);
        usb_defer_cancel(h->pad);
        kfree(h->pad->rdesc);
        kfree(h->pad);
    } else if (h->kind == HID_KBD) {
        for (hid_dev **pp = &keyboards; *pp; pp = &(*pp)->next) if (*pp == h) { *pp = h->next; break; }
        static const u8 none[8];
        kbd_report(h, none, 8);                                /* nothing stays pressed */
    } else if (h->buttons) {
        input_event_t e;
        memset(&e, 0, sizeof e);
        e.type = INPUT_MOUSE;
        input_push(&e);
    }
    i->drvdata = NULL;
    kfree(h);
}

static void hid_describe(usb_dev *d, usb_iface *i, char *buf, int size)
{
    (void)d;
    hid_dev *h = i->drvdata;
    int n = fmt_snprintf(buf, (size_t)size, "HID %s", !h ? "?" : h->kind == HID_KBD ? "keyboard" : h->kind == HID_MOUSE ? "mouse" : h->kind == HID_PAD ? "game controller" : "tablet");
    if (!h || h->kind == HID_KBD || n >= size) return;         /* what a keyboard sent is nobody's business */
    n += fmt_snprintf(buf + n, (size_t)(size - n), " (%u reports, %u moves%s", h->reports, h->moves, h->nlast ? ", last" : "");
    for (int k = 0; k < h->nlast && n < size; k++) n += fmt_snprintf(buf + n, (size_t)(size - n), " %02x", h->last[k]);
    if (n < size) fmt_snprintf(buf + n, (size_t)(size - n), ")");
}

const usb_class usb_hid_class = { "hid", hid_probe, hid_disconnect, hid_describe };
