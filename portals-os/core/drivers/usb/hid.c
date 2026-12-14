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
 * screen (kapi.h). A boot mouse whose report descriptor we cannot use is
 * switched to the boot protocol (3 buttons, X, Y, maybe a wheel byte).
 */
#include "usb.h"

#define HID_KBD    1
#define HID_MOUSE  2
#define HID_TABLET 3
#define HID_SET_REPORT   0x09
#define HID_SET_IDLE     0x0A
#define HID_SET_PROTOCOL 0x0B

typedef struct { u16 off; u8 size, sgn, rel, rid; s32 min, max; } hfield;

typedef struct hid_dev {
    usb_dev *d;
    usb_iface *intf;
    usb_ep *ep;
    int kind, ids, nbuttons;
    hfield x, y, wheel, btn[8];
    u8 prev[8], buttons;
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
    int shift = (m & 0x22) != 0, ctrl = (m & 0x11) != 0;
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
    char typed = c;
    if (ctrl && ((c | 0x20) >= 'a' && (c | 0x20) <= 'z')) typed = (char)((c | 0x20) - 'a' + 1);
    if (down && typed && !con_screen_released()) con_input_push((u8)typed);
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
static void parse_report(hid_dev *h, const u8 *p, int n)
{
    struct { u32 page, rsize, rcount, rid; s32 lmin, lmax; } g, stack[4];
    int sp = 0, nu = 0, range = 0;
    u32 usages[16], umin = 0, umax = 0;
    u16 pos[256];
    memset(&g, 0, sizeof g);
    memset(pos, 0, sizeof pos);
    for (int i = 0; i < n; ) {
        u8 b = p[i];
        if (b == 0xFE) { i += 3 + (i + 1 < n ? p[i + 1] : 0); continue; }   /* long item */
        int sz = b & 3; if (sz == 3) sz = 4;
        if (i + 1 + sz > n) break;
        u32 v = 0;
        for (int k = 0; k < sz; k++) v |= (u32)p[i + 1 + k] << (8 * k);
        s32 sv = sz == 1 ? (s8)v : sz == 2 ? (s16)v : (s32)v;
        int type = (b >> 2) & 3, tag = b >> 4;
        i += 1 + sz;
        if (type == 0) {                                       /* main */
            if (tag == 8) {                                    /* Input */
                for (u32 k = 0; k < g.rcount && !(v & 1) && (v & 2); k++) {
                    u32 u = range ? (umin + k <= umax ? umin + k : umax) : nu ? usages[k < (u32)nu ? k : (u32)nu - 1] : 0;
                    if (u <= 0xFFFF) u |= g.page << 16;
                    hfield f = { (u16)(pos[g.rid & 255] + k * g.rsize), (u8)g.rsize, g.lmin < 0, (v & 4) != 0, (u8)g.rid, g.lmin, g.lmax };
                    if (g.rsize > 32) continue;
                    if (u == 0x10030 && !h->x.size) h->x = f;
                    else if (u == 0x10031 && !h->y.size) h->y = f;
                    else if (u == 0x10038 && !h->wheel.size) h->wheel = f;
                    else if ((u >> 16) == 9 && (u & 0xFFFF) >= 1 && (u & 0xFFFF) <= 8 && !h->btn[(u & 0xFFFF) - 1].size) h->btn[(u & 0xFFFF) - 1] = f;
                }
                pos[g.rid & 255] = (u16)(pos[g.rid & 255] + g.rsize * g.rcount);
            }
            nu = 0; range = 0;
        } else if (type == 1) {                                /* global */
            switch (tag) {
            case 0: g.page = v; break;
            case 1: g.lmin = sv; break;
            case 2: g.lmax = g.lmin < 0 ? sv : (s32)v; break;
            case 7: g.rsize = v; break;
            case 8: g.rid = v; h->ids = 1; break;
            case 9: g.rcount = v; break;
            case 10: if (sp < 4) stack[sp++] = g; break;
            case 11: if (sp > 0) g = stack[--sp]; break;
            }
        } else if (type == 2) {                                /* local */
            if (tag == 0 && nu < 16) usages[nu++] = v;
            else if (tag == 1) { umin = v; range = 1; }
            else if (tag == 2) { umax = v; range = 1; }
        }
    }
    for (int k = 0; k < 8; k++) if (h->btn[k].size && h->btn[k].rid == h->x.rid) h->nbuttons = k + 1;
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

static void pointer_report(hid_dev *h, const u8 *d, int len)
{
    if (h->ids) {
        if (len < 1 || d[0] != h->x.rid) return;
        d++; len--;
    }
    input_event_t e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_MOUSE;
    for (int k = 0; k < h->nbuttons; k++) if (h->btn[k].size && getf(d, len, &h->btn[k])) e.buttons |= (u8)(1u << k);
    /* HID buttons 1, 2, 3 = left, right, middle; 4, 5 = back, forward (as kapi bits 3, 4) */
    s32 x = getf(d, len, &h->x), y = getf(d, len, &h->y);
    if (h->kind == HID_TABLET) { e.pressed = INPUT_MOUSE_ABSOLUTE; e.dx = scale(x, &h->x); e.dy = scale(y, &h->y); }
    else { e.dx = x; e.dy = y; }
    if (h->wheel.size) e.dz = getf(d, len, &h->wheel);
    h->buttons = e.buttons;
    e.time_ms = tick_ms();
    input_push(&e);
}

static void hid_cb(usb_ep *ep, void *ctx, const u8 *data, int len)
{
    (void)ep;
    hid_dev *h = ctx;
    if (len <= 0 || !data) return;
    if (h->kind == HID_KBD) kbd_report(h, data, len);
    else pointer_report(h, data, len);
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
        if (r > 0) parse_report(h, rd, r);
        kfree(rd);
        if (h->x.size && h->y.size && h->x.rid == h->y.rid) {
            h->kind = h->x.rel ? HID_MOUSE : HID_TABLET;
            if (h->kind == HID_TABLET) fmt_snprintf(what, sizeof what, "tablet (absolute, %d..%d), %d buttons", h->x.min, h->x.max, h->nbuttons);
            else fmt_snprintf(what, sizeof what, "mouse, %d buttons%s", h->nbuttons, h->wheel.size ? ", wheel" : "");
        } else if (i->sub == 1 && i->proto == 2) {
            usb_control(d, USB_RT_CLASS_IF, HID_SET_PROTOCOL, 0, i->num, NULL, 0);
            memset(h, 0, sizeof *h);
            h->d = d; h->intf = i; h->ep = ep; h->kind = HID_MOUSE; h->nbuttons = 3;
            for (int k = 0; k < 3; k++) h->btn[k] = (hfield){ (u16)k, 1, 0, 1, 0, 0, 1 };
            h->x = (hfield){ 8, 8, 1, 1, 0, -127, 127 };
            h->y = (hfield){ 16, 8, 1, 1, 0, -127, 127 };
            h->wheel = (hfield){ 24, 8, 1, 1, 0, -127, 127 };     /* only if the mouse sends a 4th byte */
            fmt_snprintf(what, sizeof what, "mouse (boot protocol)");
        } else {
            kfree(h);
            return -1;                                         /* not a pointer we understand (yet) */
        }
    }
    usb_control(d, USB_RT_CLASS_IF, HID_SET_IDLE, 0, i->num, NULL, 0);           /* report only on change */
    if (usb_intr_start(ep, ep->mps, hid_cb, h)) { kfree(h); return -1; }
    i->drvdata = h;
    if (h->kind == HID_KBD) { h->next = keyboards; keyboards = h; set_leds(NULL); }
    klog("usb", "device %d: HID %s\n", d->id, what);
    return 0;
}

static void hid_disconnect(usb_dev *d, usb_iface *i)
{
    (void)d;
    hid_dev *h = i->drvdata;
    if (!h) return;
    if (h->kind == HID_KBD) {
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
    fmt_snprintf(buf, (size_t)size, "HID %s", !h ? "?" : h->kind == HID_KBD ? "keyboard" : h->kind == HID_MOUSE ? "mouse" : "tablet");
}

const usb_class usb_hid_class = { "hid", hid_probe, hid_disconnect, hid_describe };
