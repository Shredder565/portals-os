/* gamepad.c - game controller reports to the normalised state (see gamepad.h). No kernel services. */
#define GAMEPAD_IMPL
#include "gamepad.h"

#define XB_UP 0x0001
#define XB_DOWN 0x0002
#define XB_LEFT 0x0004
#define XB_RIGHT 0x0008
#define XB_START 0x0010
#define XB_BACK 0x0020
#define XB_L3 0x0040
#define XB_R3 0x0080
#define XB_LB 0x0100
#define XB_RB 0x0200
#define XB_GUIDE 0x0400
#define XB_A 0x1000
#define XB_B 0x2000
#define XB_X 0x4000
#define XB_Y 0x8000

void pad_neutral(pad_state *st)
{
    u32 packet = st->packet;
    memset(st, 0, sizeof *st);
    st->packet = packet;
    for (int i = 0; i < 8; i++) st->ax[i] = 32768;
    for (int i = 0; i < 4; i++) st->pov[i] = -1;
    st->battery = -1;
}

static int s16le(const u8 *p) { return (s16)(p[0] | p[1] << 8); }
static u16 from_s16(int v) { return (u16)(v + 32768); }
static u16 from_s16_down(int v) { return (u16)(32767 - v); }                 /* up = 0 */

/* hat position 0..7 clockwise from up (anything else: middle) */
static int hat_pov(int h) { return h >= 0 && h < 8 ? h * 4500 : -1; }
static u16 hat_xbtn(int h)
{
    static const u8 t[8] = { XB_UP, XB_UP | XB_RIGHT, XB_RIGHT, XB_RIGHT | XB_DOWN, XB_DOWN, XB_DOWN | XB_LEFT, XB_LEFT, XB_LEFT | XB_UP };
    return h >= 0 && h < 8 ? t[h] : 0;
}
static int xbtn_pov(u16 b)
{
    int up = (b & XB_UP) && !(b & XB_DOWN), dn = (b & XB_DOWN) && !(b & XB_UP), l = (b & XB_LEFT) && !(b & XB_RIGHT), r = (b & XB_RIGHT) && !(b & XB_LEFT);
    if (up) return r ? 4500 : l ? 31500 : 0;
    if (dn) return r ? 13500 : l ? 22500 : 18000;
    return r ? 9000 : l ? 27000 : -1;
}

/* What DirectInput shows of an XInput pad on Windows: X/Y, Rx/Ry, both triggers on Z, ten buttons, one hat. */
static void di_from_xinput(pad_state *st)
{
    static const u16 order[10] = { XB_A, XB_B, XB_X, XB_Y, XB_LB, XB_RB, XB_BACK, XB_START, XB_L3, XB_R3 };
    st->ax[PAD_AX_X] = from_s16(st->lx); st->ax[PAD_AX_Y] = from_s16_down(st->ly);
    st->ax[PAD_AX_RX] = from_s16(st->rx); st->ax[PAD_AX_RY] = from_s16_down(st->ry);
    st->ax[PAD_AX_Z] = (u16)(32768 + ((int)st->lt - (int)st->rt) * 128);
    st->buttons = 0;
    for (int i = 0; i < 10; i++) if (st->xbtn & order[i]) st->buttons |= 1u << i;
    st->pov[0] = xbtn_pov(st->xbtn);
}

/* ---- Xbox 360 -------------------------------------------------------------------- */
int pad_x360_report(const u8 *d, int len, pad_state *st)
{
    if (len < 14 || d[0] != 0x00 || d[1] < 0x0E) return 0;                  /* type 0, length 0x14: the input report */
    st->xbtn = (u16)((d[2] | d[3] << 8) & 0xF7FF);
    st->lt = d[4]; st->rt = d[5];
    st->lx = (s16)s16le(d + 6); st->ly = (s16)s16le(d + 8); st->rx = (s16)s16le(d + 10); st->ry = (s16)s16le(d + 12);
    di_from_xinput(st);
    return 1;
}

int pad_x360w_report(const u8 *d, int len, pad_state *st, int *present)
{
    *present = -1;
    if (len < 2) return 0;
    if (d[0] & 0x08) { *present = (d[1] & 0x80) != 0; return 0; }           /* a pad came or went */
    if (d[1] != 0x01 || len < 4 + 14) return 0;
    return pad_x360_report(d + 4, len - 4, st);
}

int pad_rumble_x360(u8 *o, u16 big, u16 small_)
{
    memset(o, 0, 8);
    o[1] = 0x08; o[3] = (u8)(big >> 8); o[4] = (u8)(small_ >> 8);
    return 8;
}
int pad_rumble_x360w(u8 *o, u16 big, u16 small_)
{
    memset(o, 0, 12);
    o[1] = 0x01; o[2] = 0x0F; o[3] = 0xC0; o[5] = (u8)(big >> 8); o[6] = (u8)(small_ >> 8);
    return 12;
}

/* ---- Xbox One and later: GIP packets (command, options, sequence, length, payload) --------- */
int pad_gip_report(const u8 *d, int len, pad_state *st, u8 *ack, int *nack)
{
    if (nack) *nack = 0;
    if (len < 4) return 0;
    u8 cmd = d[0], opt = d[1];
    int plen = 0, h = 3, shift = 0;
    for (;; shift += 7) {                                                   /* length: 7 bits a byte, low first */
        if (h >= len || shift > 14) return 0;
        plen |= (d[h] & 0x7F) << shift;
        if (!(d[h++] & 0x80)) break;
    }
    if (opt & 0x80) return 0;                                               /* a piece of a longer message: nothing we use */
    if (plen > len - h) return 0;
    const u8 *p = d + h;
    if ((opt & 0x10) && ack && nack) {                                      /* it wants to hear that this arrived */
        memset(ack, 0, 13);
        ack[0] = 0x01; ack[1] = 0x20 | (opt & 0x0F); ack[2] = d[2]; ack[3] = 9;
        ack[5] = cmd; ack[6] = 0x20 | (opt & 0x0F); ack[7] = (u8)plen; ack[8] = (u8)(plen >> 8);
        *nack = 13;
    }
    if (cmd == 0x07 && plen >= 1) {                                         /* the guide button has its own message */
        if (p[0] & 1) st->xbtn |= XB_GUIDE; else st->xbtn &= (u16)~XB_GUIDE;
        return 1;
    }
    if (cmd != 0x20 || plen < 14) return 0;
    u16 b = st->xbtn & XB_GUIDE;
    if (p[0] & 0x04) b |= XB_START;
    if (p[0] & 0x08) b |= XB_BACK;
    b |= (u16)((p[0] & 0xF0) << 8);                                          /* A B X Y */
    b |= p[1] & 0x0F;                                                       /* up down left right */
    if (p[1] & 0x10) b |= XB_LB;
    if (p[1] & 0x20) b |= XB_RB;
    if (p[1] & 0x40) b |= XB_L3;
    if (p[1] & 0x80) b |= XB_R3;
    int lt = p[2] | p[3] << 8, rt = p[4] | p[5] << 8;                       /* 0..1023 */
    st->xbtn = b;
    st->lt = (u8)(lt > 1023 ? 255 : lt >> 2); st->rt = (u8)(rt > 1023 ? 255 : rt >> 2);
    st->lx = (s16)s16le(p + 6); st->ly = (s16)s16le(p + 8); st->rx = (s16)s16le(p + 10); st->ry = (s16)s16le(p + 12);
    di_from_xinput(st);
    return 1;
}
int pad_rumble_gip(u8 *o, u8 seq, u16 big, u16 small_)
{
    memset(o, 0, 13);
    o[0] = 0x09; o[2] = seq; o[3] = 9;
    o[5] = 0x0F;                                                            /* all four motors; the trigger ones stay at 0 */
    o[8] = (u8)((u32)big * 100 / 65535); o[9] = (u8)((u32)small_ * 100 / 65535);     /* per cent */
    o[10] = 0xFF; o[12] = 0xFF;                                             /* on for 2.55 s, repeated: until the next command */
    return 13;
}

/* ---- DualShock 4 and DualSense over USB ------------------------------------------------------- */
static s16 stick8(int v) { v = (v - 128) * 257 + 128; return (s16)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }
static s16 stick8_up(int v) { int s = stick8(v); return (s16)(s == -32768 ? 32767 : -s); }
static u16 wide8(int v) { return (u16)(v * 257); }

static int sony_report(int kind, const u8 *d, int len, pad_state *st)
{
    int ds5 = kind == PAD_KIND_DS5;
    if (len < (ds5 ? 11 : 10) || d[0] != 0x01) return 0;
    const u8 *b = d + (ds5 ? 8 : 5);                                        /* hat + face, shoulders, PS + touch */
    int l2 = ds5 ? d[5] : d[8], r2 = ds5 ? d[6] : d[9];
    st->ax[PAD_AX_X] = wide8(d[1]); st->ax[PAD_AX_Y] = wide8(d[2]);
    st->ax[PAD_AX_Z] = wide8(d[3]); st->ax[PAD_AX_RZ] = wide8(d[4]);
    st->ax[PAD_AX_RX] = wide8(l2); st->ax[PAD_AX_RY] = wide8(r2);
    int hat = b[0] & 15;
    st->pov[0] = hat_pov(hat);
    st->buttons = (u32)(b[0] >> 4) | (u32)b[1] << 4 | (u32)(b[2] & (ds5 ? 7 : 3)) << 12;   /* square cross circle triangle L1 R1 L2 R2 share options L3 R3 PS touch (mute) */
    u16 x = hat_xbtn(hat);
    if (b[0] & 0x10) x |= XB_X;
    if (b[0] & 0x20) x |= XB_A;
    if (b[0] & 0x40) x |= XB_B;
    if (b[0] & 0x80) x |= XB_Y;
    if (b[1] & 0x01) x |= XB_LB;
    if (b[1] & 0x02) x |= XB_RB;
    if (b[1] & 0x10) x |= XB_BACK;
    if (b[1] & 0x20) x |= XB_START;
    if (b[1] & 0x40) x |= XB_L3;
    if (b[1] & 0x80) x |= XB_R3;
    if (b[2] & 0x01) x |= XB_GUIDE;
    st->xbtn = x;
    st->lt = (u8)l2; st->rt = (u8)r2;
    st->lx = stick8(d[1]); st->ly = stick8_up(d[2]); st->rx = stick8(d[3]); st->ry = stick8_up(d[4]);
    int bat = ds5 ? 53 : 30;
    if (len > bat) { int l = d[bat] & 15; st->battery = (s8)(l >= 10 ? 100 : l * 10); }
    return 1;
}
int pad_rumble_hid(int kind, u8 *o, u16 big, u16 small_)
{
    if (kind == PAD_KIND_DS4) {
        memset(o, 0, 32);
        o[0] = 0x05; o[1] = 0x01;                                           /* the motors only; the light bar stays */
        o[4] = (u8)(small_ >> 8); o[5] = (u8)(big >> 8);
        return 32;
    }
    if (kind == PAD_KIND_DS5) {
        memset(o, 0, 48);
        o[0] = 0x02; o[1] = 0x03;                                           /* "compatible vibration" */
        o[3] = (u8)(small_ >> 8); o[4] = (u8)(big >> 8);
        return 48;
    }
    return 0;
}

/* ---- HID: from the report descriptor ----------------------------------------------------------- */
static int sony_kind(u16 vid, u16 pid)
{
    if (vid != 0x054C) return PAD_KIND_GENERIC;
    if (pid == 0x05C4 || pid == 0x09CC || pid == 0x0BA0) return PAD_KIND_DS4;
    if (pid == 0x0CE6 || pid == 0x0DF2) return PAD_KIND_DS5;
    return PAD_KIND_GENERIC;
}

static int axis_of(u32 u)
{
    switch (u) {
    case 0x00010030: return PAD_AX_X;  case 0x00010031: return PAD_AX_Y;  case 0x00010032: return PAD_AX_Z;
    case 0x00010033: return PAD_AX_RX; case 0x00010034: return PAD_AX_RY; case 0x00010035: return PAD_AX_RZ;
    case 0x00010036: case 0x00010037: case 0x00010038: return PAD_AX_S0;    /* slider, dial, wheel */
    case 0x000200C8: return PAD_AX_X;                                       /* simulation: steering, accelerator, brake, */
    case 0x000200C4: return PAD_AX_Y;  case 0x000200C5: return PAD_AX_RZ;
    case 0x000200BB: return PAD_AX_S0; case 0x000200BA: return PAD_AX_RZ;   /* throttle, rudder */
    }
    return -1;
}
static int is_pad_app(u32 app) { return app == 0x00010004 || app == 0x00010005 || app == 0x00010008; }

int pad_map_init(pad_map *m, const hid_desc *d, u16 vid, u16 pid)
{
    memset(m, 0, sizeof *m);
    m->kind = sony_kind(vid, pid);
    m->ids = d->uses_ids;
    int found = 0;
    for (int i = 0; i < d->n; i++) {
        const hid_field *f = &d->f[i];
        if (f->type != HID_INPUT || (f->flags & (HID_F_ARRAY | HID_F_REL)) || !is_pad_app(f->app) || !f->bits || f->bits > 32) continue;
        found = 1;
        int a = axis_of(f->usage);
        if (a == PAD_AX_S0 && m->ax[a].bits) a = PAD_AX_S1;
        if (a >= 0) { if (!m->ax[a].bits) { m->ax[a] = *f; m->axis_mask |= 1u << a; } }
        else if (f->usage == 0x00010039) { if (m->npov < 4) m->pov[m->npov++] = *f; }
        else if ((f->usage >> 16) == 9 && (f->usage & 0xFFFF) >= 1 && (f->usage & 0xFFFF) <= 32) {
            int b = (int)(f->usage & 0xFFFF) - 1;
            if (!m->btn[b].bits) { m->btn[b] = *f; if (b + 1 > m->nbtn) m->nbtn = b + 1; }
        }
    }
    if (m->kind != PAD_KIND_GENERIC) {                                      /* known layout: the descriptor's vendor fields do not matter */
        m->axis_mask = 0x3F; m->naxes = 6; m->npov = 1; m->nbtn = m->kind == PAD_KIND_DS5 ? 15 : 14;
        return found ? 0 : -1;
    }
    for (int a = 0; a < 8; a++) if (m->ax[a].bits) m->naxes++;
    return found && (m->naxes || m->nbtn || m->npov) ? 0 : -1;
}

static u16 scale16(s32 v, const hid_field *f)
{
    s64 lo = f->lmin, hi = f->lmax, x = v;
    if (!(f->flags & HID_F_SIGNED)) x = (s64)(u32)v;
    if (hi <= lo) { if (f->bits >= 32) return 32768; lo = 0; hi = (s64)((1ull << f->bits) - 1); }       /* broken range: the whole field */
    if (x < lo) x = lo;
    if (x > hi) x = hi;
    return (u16)((x - lo) * 65535 / (hi - lo));
}

int pad_hid_report(const pad_map *m, const u8 *data, int len, pad_state *st)
{
    if (len < 1) return 0;
    if (m->kind != PAD_KIND_GENERIC) return sony_report(m->kind, data, len, st);
    u8 id = 0;
    if (m->ids) { id = data[0]; data++; len--; }
    int any = 0;
#define OURS(f) ((f).bits && (!m->ids || (f).report_id == id) && ((f).bitoff + (f).bits + 7) / 8 <= len)
    for (int a = 0; a < 8; a++) if (OURS(m->ax[a])) { st->ax[a] = scale16(hid_get(data, len, &m->ax[a]), &m->ax[a]); any = 1; }
    for (int b = 0; b < m->nbtn; b++) if (OURS(m->btn[b])) {
        if (hid_get(data, len, &m->btn[b])) st->buttons |= 1u << b; else st->buttons &= ~(1u << b);
        any = 1;
    }
    for (int k = 0; k < m->npov; k++) if (OURS(m->pov[k])) {
        s64 v = (s64)hid_get(data, len, &m->pov[k]) - m->pov[k].lmin, n = (s64)m->pov[k].lmax - m->pov[k].lmin + 1;
        st->pov[k] = n >= 2 && n <= 360 && v >= 0 && v < n ? (int)(v * 36000 / n) : -1;   /* 8 or 4 ways; outside the range = middle */
        any = 1;
    }
#undef OURS
    return any;
}
