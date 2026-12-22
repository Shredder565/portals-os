/* hidparse.c - HID report descriptor parser (see hidparse.h). */
#define HIDPARSE_IMPL
#include "hidparse.h"

int hid_parse(const u8 *p, int n, hid_desc *out)
{
    struct { u32 page, rsize, rcount, rid, unit; s32 lmin, lmax, pmin, pmax, uexp; } g, stack[4];
    struct { u32 usage; u8 kind; u16 idx; } coll[16];
    int sp = 0, nu = 0, range = 0, depth = 0, ncoll = 0;
    u32 usages[32], umin = 0, umax = 0;
    memset(&g, 0, sizeof g);
    memset(out, 0, sizeof *out);
    for (int i = 0; i < n; ) {
        u8 b = p[i];
        if (b == 0xFE) { if (i + 2 >= n) return -1; i += 3 + p[i + 1]; continue; }   /* long item */
        int sz = b & 3; if (sz == 3) sz = 4;
        if (i + 1 + sz > n) return -1;
        u32 v = 0;
        for (int k = 0; k < sz; k++) v |= (u32)p[i + 1 + k] << (8 * k);
        s32 sv = sz == 1 ? (s8)v : sz == 2 ? (s16)v : (s32)v;
        int type = (b >> 2) & 3, tag = b >> 4;
        i += 1 + sz;
        if (type == 0) {                                       /* main items */
            if (tag == 8 || tag == 9 || tag == 11) {           /* Input, Output, Feature */
                int rt = tag == 8 ? HID_INPUT : tag == 9 ? HID_OUTPUT : HID_FEATURE;
                u16 *pos = &out->report_bits[rt][g.rid & 255];
                int is_const = v & 1, is_var = (v & 2) != 0;
                /* a long run of bytes under one usage (vendor blobs such as the 256-byte PTPHQA certificate) is one field */
                u32 nf = (g.rcount > 32 && !range && nu <= 1) ? 1 : g.rcount;
                for (u32 k = 0; k < nf && !is_const && g.rsize && g.rsize <= 32; k++) {
                    if (out->n >= HID_MAX_FIELDS) { out->truncated = 1; break; }
                    u32 u = 0;
                    if (is_var) {
                        u = range ? (umin + k <= umax ? umin + k : umax) : nu ? usages[k < (u32)nu ? k : (u32)nu - 1] : 0;
                        if (u && u <= 0xFFFF) u |= g.page << 16;
                    }
                    hid_field *f = &out->f[out->n++];
                    f->usage = u;
                    f->bitoff = (u16)(*pos + k * g.rsize); f->bits = (u8)g.rsize;
                    f->report_id = (u8)g.rid; f->type = (u8)rt;
                    f->flags = (u8)(((v & 4) ? HID_F_REL : 0) | (is_var ? 0 : HID_F_ARRAY) | (g.lmin < 0 ? HID_F_SIGNED : 0));
                    f->lmin = g.lmin; f->lmax = g.lmax; f->pmin = g.pmin; f->pmax = g.pmax;
                    f->unit = g.unit; f->unit_exp = (s8)g.uexp;
                    for (int c = depth - 1; c >= 0 && c < 16; c--) if (coll[c].kind == 1) { f->app = coll[c].usage; break; }
                    if (depth > 0 && depth <= 16) { f->coll = coll[depth - 1].idx; f->coll_usage = coll[depth - 1].usage; }
                }
                *pos = (u16)(*pos + g.rsize * g.rcount);
            } else if (tag == 10) {                            /* Collection */
                u32 u = nu ? usages[0] : range ? umin : 0;
                if (u && u <= 0xFFFF) u |= g.page << 16;
                if (depth < 16) { coll[depth].usage = u; coll[depth].kind = (u8)v; coll[depth].idx = (u16)++ncoll; }
                if (v == 1 && out->napp < 8) out->app[out->napp++] = u;
                depth++;
            } else if (tag == 12) { if (depth > 0) depth--; }  /* End Collection */
            nu = 0; range = 0; umin = umax = 0;
        } else if (type == 1) {                                /* global items */
            switch (tag) {
            case 0: g.page = v; break;
            case 1: g.lmin = sv; break;
            case 2: g.lmax = g.lmin < 0 ? sv : (s32)v; break;
            case 3: g.pmin = sv; break;
            case 4: g.pmax = g.pmin < 0 ? sv : (s32)v; break;
            case 5: g.uexp = (v & 15) >= 8 ? (s32)(v & 15) - 16 : (s32)(v & 15); break;
            case 6: g.unit = v; break;
            case 7: g.rsize = v; break;
            case 8: g.rid = v; out->uses_ids = 1; break;
            case 9: g.rcount = v; break;
            case 10: if (sp < 4) stack[sp++] = g; break;
            case 11: if (sp > 0) g = stack[--sp]; break;
            }
        } else if (type == 2) {                                /* local items */
            if (sz == 4) { /* a 32-bit usage carries its page */ }
            if (tag == 0 && nu < 32) usages[nu++] = v;
            else if (tag == 1) { umin = sz == 4 || !v ? v : (v | g.page << 16); range = 1; }
            else if (tag == 2) { umax = sz == 4 || !v ? v : (v | g.page << 16); range = 1; }
        }
    }
    return out->n;
}

s32 hid_get(const u8 *d, int len, const hid_field *f)
{
    u32 v = 0;
    for (int i = 0; i < f->bits; i++) {
        int bit = f->bitoff + i;
        if (bit / 8 >= len) return 0;
        if ((d[bit >> 3] >> (bit & 7)) & 1) v |= 1u << i;
    }
    if ((f->flags & HID_F_SIGNED) && f->bits < 32 && ((v >> (f->bits - 1)) & 1)) v |= ~0u << f->bits;
    return (s32)v;
}

void hid_put(u8 *d, int len, const hid_field *f, u32 v)
{
    for (int i = 0; i < f->bits; i++) {
        int bit = f->bitoff + i;
        if (bit / 8 >= len) return;
        if ((v >> i) & 1) d[bit >> 3] |= (u8)(1u << (bit & 7)); else d[bit >> 3] &= (u8)~(1u << (bit & 7));
    }
}

const hid_field *hid_find(const hid_desc *d, u32 usage, int type, int report_id, int from)
{
    for (int i = from < 0 ? 0 : from; i < d->n; i++)
        if (d->f[i].usage == usage && d->f[i].type == type && (report_id < 0 || d->f[i].report_id == report_id)) return &d->f[i];
    return NULL;
}

int hid_report_bytes(const hid_desc *d, int type, int report_id)
{
    return (d->report_bits[type][report_id & 255] + 7) / 8;
}
