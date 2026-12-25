/* uac_desc.c - USB Audio Class descriptors and stream arithmetic (see uac_desc.h). No kernel services. */
#include "uac_desc.h"

static u16 g16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 g24(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16; }
static u32 g32(const u8 *p) { return g24(p) | (u32)p[3] << 24; }

int uac_parse(const u8 *c, int len, int ac_if, uac_func *f)
{
    memset(f, 0, sizeof *f);
    f->ac_if = (u8)ac_if;
    int in_ac = 0;
    uac_alt *a = NULL;                   /* the streaming setting being read */
    int fmt = 0, data = 0;               /* it has a PCM format, a data endpoint */
    u8 owned[32] = { 0 };                /* streaming interfaces of this function (UAC1 lists them; UAC2: those after it up to the next AC) */
    int listed = 0, after = 0;
#define DONE() do { if (a && (!fmt || !data || !a->channels || !a->slot)) f->nalt--; a = NULL; } while (0)
    for (int o = 0; o + 2 <= len && c[o] >= 2 && o + c[o] <= len; o += c[o]) {
        const u8 *d = c + o;
        int l = d[0], t = d[1];
        if (t == 4 && l >= 9) {                                              /* interface */
            DONE();
            in_ac = 0;
            if (d[5] != 1) continue;
            if (d[6] == 1) { in_ac = d[2] == ac_if && d[3] == 0; after = d[2] == ac_if; if (in_ac) f->ver = d[7] == 0x20 ? 2 : d[7] == 0x30 ? 0 : 1; continue; }        /* (class 1.0 has no protocol, but some say 4) */
            if (d[6] != 2 || !f->ver || d[3] == 0) continue;                 /* setting 0 has no bandwidth: "off" */
            if (listed ? !(owned[d[2] >> 3] & (1 << (d[2] & 7))) : !after) continue;
            if (f->nalt >= UAC_MAX_ALTS) continue;
            a = &f->alt[f->nalt++];
            memset(a, 0, sizeof *a);
            a->iface = d[2]; a->alt = d[3];
            fmt = data = 0;
        } else if (t == 0x24 && in_ac && l >= 3) {                           /* audio control: header, terminals, units, clocks */
            if (d[2] == 1) {                                                 /* header */
                if (l < 5 || (d[4] == 2) != (f->ver == 2)) { f->ver = 0; continue; }
                int total = l >= 8 ? (f->ver == 2 ? g16(d + 6) : g16(d + 5)) : l;
                f->ac = d;
                f->ac_len = total > len - o ? len - o : total;
                if (f->ver == 1 && l >= 8) for (int k = 0; k < d[7] && 8 + k < l; k++) { owned[d[8 + k] >> 3] |= (u8)(1 << (d[8 + k] & 7)); listed = 1; }
            }
        } else if (t == 0x24 && a && l >= 3) {                               /* streaming: general, format type */
            if (d[2] == 1 && f->ver == 1 && l >= 7) { a->term = d[3]; fmt = g16(d + 5) == 1 || g16(d + 5) == 3; a->is_float = g16(d + 5) == 3; }
            else if (d[2] == 1 && f->ver == 2 && l >= 16) { a->term = d[3]; fmt = d[5] == 1 && (g32(d + 6) & 5); a->is_float = !(g32(d + 6) & 1); a->channels = d[10]; }
            else if (d[2] == 2 && f->ver == 1 && l >= 8 && d[3] == 1) {
                a->channels = d[4]; a->slot = d[5]; a->bits = d[6];
                if (!d[7]) { if (l >= 14) { a->rate_lo = g24(d + 8); a->rate_hi = g24(d + 11); } }
                else for (int k = 0; k < d[7] && 8 + 3 * k + 3 <= l && a->nrates < UAC_MAX_RATES; k++) a->rates[a->nrates++] = g24(d + 8 + 3 * k);
            } else if (d[2] == 2 && f->ver == 2 && l >= 6 && d[3] == 1) { a->slot = d[4]; a->bits = d[5]; }
            if (a->slot > 4 || a->channels > 32 || a->bits > 8 * a->slot || (a->is_float && a->slot != 4)) fmt = 0;
        } else if (t == 5 && a && l >= 7) {                                  /* endpoint */
            if ((d[3] & 3) != 1) continue;
            u16 w = g16(d + 4);
            int use = (d[3] >> 4) & 3;                                       /* 0 data, 1 feedback, 2 implicit feedback */
            int old_fb = data && !a->in && (d[2] & 0x80) && l >= 9;          /* UAC1: the synch endpoint has no usage bits */
            if (use == 1 || old_fb) {
                if (!a->fb_ep && (d[2] & 0x80)) { a->fb_ep = d[2]; a->fb_mps = w & 0x7FF; a->fb_interval = d[6] ? d[6] : 1; }
            } else if (!data) {
                a->ep = d[2]; a->in = d[2] >> 7; a->attr = d[3]; a->mps = w & 0x7FF; a->mult = (w >> 11) & 3; a->interval = d[6] ? d[6] : 1;
                a->sync = (d[3] >> 2) & 3; a->implicit = use == 2;
                data = a->mps > 0 && a->mult < 3 && a->interval <= 16;
            }
        } else if (t == 0x25 && a && l >= 4 && d[2] == 1 && f->ver == 1) a->freq_ctl = d[3] & 1;       /* class-specific endpoint */
    }
    DONE();
#undef DONE
    if (!f->ver || !f->ac) f->nalt = 0;
    return f->nalt;
}

/* ---- the way through the units ---------------------------------------------------------- */
/* sub: 2 input terminal, 3 output terminal, or -1 = anything with this id */
static const u8 *entity(const uac_func *f, int sub, int id)
{
    for (int o = 0; o + 4 <= f->ac_len && f->ac[o] >= 3 && o + f->ac[o] <= f->ac_len; o += f->ac[o]) {
        const u8 *d = f->ac + o;
        if (d[1] == 0x24 && d[0] >= 4 && d[2] != 1 && d[3] == id && (sub < 0 || d[2] == sub)) return d;
    }
    return NULL;
}
static void add_fu(const uac_func *f, const u8 *d, uac_path *p)
{
    if (p->nfu >= UAC_MAX_FU) return;
    int k = p->nfu, n = 0;
    u8 mute = 0, vol = 0;
    if (f->ver == 1) {
        int cs = d[0] >= 7 ? d[5] : 0;
        if (!cs) return;
        n = (d[0] - 7) / cs;
        for (int c = 0; c < n; c++) { u8 b = d[6 + c * cs]; int bit = c > 7 ? 7 : c; if (b & 1) mute |= (u8)(1 << bit); if (b & 2) vol |= (u8)(1 << bit); }
    } else {
        if (d[0] < 6) return;
        n = (d[0] - 6) / 4;
        for (int c = 0; c < n; c++) { u32 b = g32(d + 5 + c * 4); int bit = c > 7 ? 7 : c; if ((b & 3) == 3) mute |= (u8)(1 << bit); if ((b >> 2 & 3) == 3) vol |= (u8)(1 << bit); }
    }
    p->fu[k].id = d[3]; p->fu[k].mute = mute; p->fu[k].vol = vol; p->fu[k].nch = (u8)(n > 0 ? n - 1 : 0);
    if (mute || vol) p->nfu++;
}
/* From entity `id` back to `goal` (an input terminal), or to any input terminal that is not USB when goal is 0. Units
 * found on the way go into p. `seen` stops loops; every entity is visited once. */
static int walk(const uac_func *f, int id, int goal, uac_path *p, u8 *seen, int depth)
{
    if (!id || depth > 16 || (seen[id >> 3] & (1 << (id & 7)))) return 0;
    seen[id >> 3] |= (u8)(1 << (id & 7));
    const u8 *d = entity(f, -1, id);
    if (!d) return 0;
    int l = d[0], sub = d[2], keep = p->nfu;
    if (sub == 2) {
        if (l < 6) return 0;
        if (goal ? id != goal : g16(d + 4) == 0x0101) return 0;
        if (!goal) p->term_type = g16(d + 4);
        return 1;
    }
    const u8 *src = NULL;
    int n = 0;
    if (sub == 6) { if (l < 5) return 0; add_fu(f, d, p); src = d + 4; n = 1; }                       /* feature unit */
    else if (sub == 4 || sub == 5) { if (l < 5) return 0; n = d[4]; src = d + 5; if (n > l - 5) n = l - 5; }        /* mixer, selector */
    else if ((sub == 7 || sub == 8 || sub == 9) && l >= 7) { n = d[6]; src = d + 7; if (n > l - 7) n = l - 7; }     /* effect, processing, extension unit */
    for (int k = 0; k < n; k++) if (walk(f, src[k], goal, p, seen, depth + 1)) return 1;
    p->nfu = keep;
    return 0;
}
void uac_find_path(const uac_func *f, const uac_alt *a, uac_path *p)
{
    memset(p, 0, sizeof *p);
    u8 seen[32] = { 0 };
    const u8 *t = entity(f, a->in ? 3 : 2, a->term);
    if (a->in) {
        if (t && t[0] >= 9) walk(f, t[7], 0, p, seen, 0);
    } else for (int o = 0; o + 4 <= f->ac_len && f->ac[o] >= 3 && o + f->ac[o] <= f->ac_len; o += f->ac[o]) {
        const u8 *d = f->ac + o;                                             /* the output terminal our samples come out of */
        if (d[1] != 0x24 || d[2] != 3 || d[0] < 9 || g16(d + 4) == 0x0101) continue;
        memset(seen, 0, sizeof seen);
        if (walk(f, d[7], a->term, p, seen, 0)) { p->term_type = g16(d + 4); break; }
    }
    if (f->ver == 2 && t && t[0] > (a->in ? 8 : 7)) {                        /* the clock: through a multiplier or a selector to a source */
        int id = t[a->in ? 8 : 7];
        for (int g = 0; g < 4 && id; g++) {
            const u8 *d = entity(f, -1, id);
            if (!d) break;
            if (d[2] == 0x0A) { p->clock = (u8)id; break; }
            if (d[2] == 0x0B && d[0] >= 6 && d[4]) { if (!p->clock_sel) { p->clock_sel = (u8)id; p->clock_pin = 1; } id = d[5]; }
            else if (d[2] == 0x0C && d[0] >= 5) id = d[4];
            else break;
        }
    }
}

int uac_rate_ok(const uac_alt *a, u32 rate)
{
    if (a->rate_hi) return rate >= a->rate_lo && rate <= a->rate_hi;
    for (int i = 0; i < a->nrates; i++) if (a->rates[i] == rate) return 1;
    return 0;
}
int uac2_range_ok(const u8 *r, int len, u32 rate)
{
    if (len < 2) return 0;
    int n = g16(r);
    for (int i = 0; i < n && 2 + 12 * i + 12 <= len; i++) {
        u32 lo = g32(r + 2 + 12 * i), hi = g32(r + 6 + 12 * i), res = g32(r + 10 + 12 * i);
        if (rate < lo || rate > hi) continue;
        if (!res || (rate - lo) % res == 0) return 1;
    }
    return 0;
}

/* ---- stream arithmetic --------------------------------------------------------------------- */
int uac_max_packet(const uac_alt *a) { return a->mps * (a->mult + 1); }
u32 uac_nominal(u32 rate, int hs, int interval)
{
    int e = interval < 1 ? 0 : interval > 16 ? 15 : interval - 1;
    return (u32)((((u64)rate << 16) << e) / (hs ? 8000 : 1000));
}
int uac_score(const uac_alt *a, u32 rate, int hs)
{
    if (!a->channels || !a->slot || !rate) return 0;
    int iv = a->interval;
    if (iv > (hs ? 8 : 4)) return 0;
    u32 frames = (uac_nominal(rate, hs, iv) + 0xFFFF) >> 16;                 /* (out_fill never sends more than fits) */
    if (frames * a->channels * a->slot > (u32)uac_max_packet(a)) return 0;    /* the rate does not fit */
    int s = 1000;
    s += a->is_float ? 40 : a->slot == 2 && a->bits == 16 ? 200 : a->slot == 3 ? 150 : a->slot == 4 ? 140 : 10;
    s += a->channels == 2 ? 400 : a->channels == 1 ? (a->in ? 390 : 100) : 300 - a->channels;
    if (!a->in && a->sync == 1 && !a->fb_ep) s -= 50;                        /* runs on its own clock and does not tell us how fast */
    return s;
}
u32 uac_feedback(const u8 *d, int len, int hs, int interval, u32 nominal)
{
    if (len < 3) return 0;
    u32 v = len >= 4 ? g32(d) & 0x0FFFFFFF : g24(d);
    if (!v || !nominal) return 0;
    int e = interval < 1 ? 0 : interval > 16 ? 15 : interval - 1;
    u32 per = nominal >> e;                                                  /* 16.16 frames per (micro)frame */
    u64 x = hs || len >= 4 ? v : (u64)v << 2;                                /* 10.14 -> 16.16 */
    /* devices send 10.14 in four bytes, 16.16 in three, or per ms instead of per microframe: take the scale that fits */
    for (int k = 0; k < 24 && x < (u64)per * 3 / 4; k++) x <<= 1;
    for (int k = 0; k < 24 && x > (u64)per * 3 / 2; k++) x >>= 1;
    if (x < (u64)per - per / 8 || x > (u64)per + per / 8) return 0;
    return (u32)(x << e);
}

static void put(const uac_alt *a, u8 *p, s32 v)                              /* v: 16-bit range */
{
    if (a->is_float) { union { float f; u32 u; } x; x.f = (float)v / 32768.0f; p[0] = (u8)x.u; p[1] = (u8)(x.u >> 8); p[2] = (u8)(x.u >> 16); p[3] = (u8)(x.u >> 24); return; }
    switch (a->slot) {
    case 1: p[0] = (u8)(v >> 8); break;
    case 2: p[0] = (u8)v; p[1] = (u8)(v >> 8); break;
    case 3: p[0] = 0; p[1] = (u8)v; p[2] = (u8)(v >> 8); break;
    default: p[0] = p[1] = 0; p[2] = (u8)v; p[3] = (u8)(v >> 8); break;
    }
}
static s32 get(const uac_alt *a, const u8 *p)
{
    if (a->is_float) {
        union { float f; u32 u; } x; x.u = g32(p);
        if ((x.u & 0x7F800000) == 0x7F800000) return 0;                      /* infinity, not a number */
        float v = x.f * 32768.0f;
        return v >= 32767.0f ? 32767 : v <= -32768.0f ? -32768 : (s32)v;
    }
    switch (a->slot) {
    case 1: return (s8)p[0] * 256;
    case 2: return (s16)g16(p);
    case 3: return (s16)g16(p + 1);
    default: return (s16)g16(p + 2);
    }
}
void uac_pack(const uac_alt *a, const s16 *s, int n, u8 *d)
{
    if (a->channels == 2 && a->slot == 2) { memcpy(d, s, (size_t)n * 4); return; }
    memset(d, 0, (size_t)n * a->channels * a->slot);
    for (int i = 0; i < n; i++, s += 2) {
        if (a->channels == 1) put(a, d, (s[0] + s[1]) / 2);
        else { put(a, d, s[0]); put(a, d + a->slot, s[1]); }
        d += a->channels * a->slot;
    }
}
void uac_unpack(const uac_alt *a, const u8 *s, int n, s16 *d)
{
    for (int i = 0; i < n; i++, d += 2) {
        d[0] = (s16)get(a, s);
        d[1] = a->channels > 1 ? (s16)get(a, s + a->slot) : d[0];
        s += a->channels * a->slot;
    }
}
