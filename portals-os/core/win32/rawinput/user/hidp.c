/*
 * hidp.c - hid.dll: the HID parser functions (HidP_*) a program needs to
 * understand the reports raw input gives it. "Preparsed data" is our own
 * parser's field list (drivers/input/hidparse.c) - opaque to programs, as on
 * Windows. HidD_* need an open device file, which there is not: they fail.
 * Arrays (keyboards) are left out: only game controllers are HID devices for
 * programs here.
 */
#include "../../mmdevapi/media.h"
#define HIDPARSE_IMPL
#include "../../../drivers/input/hidparse.h"
#include "rawin.h"

#define OK_      0x00110000
#define BAD_PP   ((s32)0xC0110001)
#define NOTFOUND ((s32)0xC0110004)
#define BADLEN   ((s32)0xC0110003)
#define SMALL_   ((s32)0xC0110007)
#define BADRANGE ((s32)0xC0110005)
#define BADTYPE  ((s32)0xC0110002)
#define NULLVAL  ((s32)0x80110001)
#define PP_MAGIC 0x50445048u

typedef struct { u32 magic; u16 bytes[3]; u16 usage, page; hid_desc d; } prep;
u32 hidp_preparsed_size(void) { return sizeof(prep); }
int hidp_preparse(const u8 *rd, int len, void *out)
{
    prep *p = out;
    memset(p, 0, sizeof *p);
    if (hid_parse(rd, len, &p->d) <= 0) return 0;
    for (int t = 0; t < 3; t++)
        for (int i = 0; i < 256; i++) { int b = p->d.report_bits[t][i] ? hid_report_bytes(&p->d, t, i) + 1 : 0; if (b > p->bytes[t]) p->bytes[t] = (u16)b; }
    p->page = (u16)(p->d.app[0] >> 16); p->usage = (u16)p->d.app[0];
    p->magic = PP_MAGIC;
    return 1;
}
#define PREP(x) const prep *p = (x); if (!p || p->magic != PP_MAGIC) return BAD_PP

/* one-bit fields are buttons (grouped: consecutive usages of one report), the rest are values */
static int is_btn(const hid_field *f) { return f->bits == 1; }
static int next_group(const prep *p, int type, int i, int *last)
{
    for (; i < p->d.n; i++) {
        const hid_field *f = &p->d.f[i];
        if (f->type != type || !is_btn(f) || (f->flags & HID_F_ARRAY)) continue;
        int j = i;
        while (j + 1 < p->d.n && p->d.f[j + 1].type == type && is_btn(&p->d.f[j + 1]) && p->d.f[j + 1].usage == p->d.f[j].usage + 1 &&
               p->d.f[j + 1].report_id == f->report_id && p->d.f[j + 1].coll == f->coll) j++;
        *last = j;
        return i;
    }
    return -1;
}
typedef struct {                                   /* HIDP_CAPS: 64 bytes */
    u16 Usage, UsagePage, InLen, OutLen, FeatLen, res[17], nLink, nIB, nIV, nID, nOB, nOV, nOD, nFB, nFV, nFD;
} CAPS;
typedef struct {                                   /* HIDP_BUTTON_CAPS / HIDP_VALUE_CAPS: 72 bytes */
    u16 UsagePage; u8 ReportID, IsAlias; u16 BitField, LinkCollection, LinkUsage, LinkUsagePage;
    u8 IsRange, IsStringRange, IsDesignatorRange, IsAbsolute;
    union {
        struct { u32 res[10]; } b;
        struct { u8 HasNull, res; u16 BitSize, ReportCount, r2[5]; u32 UnitsExp, Units; s32 lmin, lmax, pmin, pmax; } v;
    } u;
    u16 UsageMin, UsageMax, StringMin, StringMax, DesMin, DesMax, DataMin, DataMax;
} BVCAPS;
_Static_assert(sizeof(CAPS) == 64 && sizeof(BVCAPS) == 72, "HID structures");

static int count(const prep *p, int type, int btn)
{
    int n = 0;
    if (btn) { for (int i = 0, l; (i = next_group(p, type, i, &l)) >= 0; i = l + 1) n++; return n; }
    for (int i = 0; i < p->d.n; i++) if (p->d.f[i].type == type && !is_btn(&p->d.f[i]) && !(p->d.f[i].flags & HID_F_ARRAY)) n++;
    return n;
}
static s32 WINAPI HidP_GetCaps(const void *pp, CAPS *c)
{
    PREP(pp);
    memset(c, 0, sizeof *c);
    c->Usage = p->usage; c->UsagePage = p->page;
    c->InLen = p->bytes[0]; c->OutLen = p->bytes[1]; c->FeatLen = p->bytes[2];
    c->nLink = 1;
    c->nIB = (u16)count(p, 0, 1); c->nIV = (u16)count(p, 0, 0); c->nOB = (u16)count(p, 1, 1); c->nOV = (u16)count(p, 1, 0); c->nFB = (u16)count(p, 2, 1); c->nFV = (u16)count(p, 2, 0);
    for (int i = 0; i < p->d.n; i++) { if (p->d.f[i].type == 0) c->nID++; else if (p->d.f[i].type == 1) c->nOD++; else c->nFD++; }
    return OK_;
}
static void fill(const prep *p, BVCAPS *c, int i, int last)
{
    const hid_field *f = &p->d.f[i];
    memset(c, 0, sizeof *c);
    c->UsagePage = (u16)(f->usage >> 16); c->ReportID = f->report_id;
    c->BitField = (u16)(2 | (f->flags & HID_F_REL ? 4 : 0));
    c->LinkUsage = p->usage; c->LinkUsagePage = p->page;
    c->IsAbsolute = !(f->flags & HID_F_REL);
    c->IsRange = last > i;
    c->UsageMin = (u16)f->usage; c->UsageMax = last > i ? (u16)p->d.f[last].usage : (u16)f->usage;
    int data = 0;
    for (int k = 0; k < i; k++) if (p->d.f[k].type == f->type) data++;
    c->DataMin = (u16)data; c->DataMax = (u16)(data + last - i);
}
static s32 caps_list(const void *pp, int type, int btn, u16 page, u16 usage, BVCAPS *c, u16 *n)
{
    PREP(pp);
    if (type < 0 || type > 2) return BADTYPE;
    int got = 0, cap = *n;
    if (btn) for (int i = 0, l; (i = next_group(p, type, i, &l)) >= 0; i = l + 1) {
        const hid_field *f = &p->d.f[i];
        if ((page && (f->usage >> 16) != page) || (usage && (usage < (u16)f->usage || usage > (u16)p->d.f[l].usage))) continue;
        if (got < cap) fill(p, &c[got], i, l);
        got++;
    } else for (int i = 0; i < p->d.n; i++) {
        const hid_field *f = &p->d.f[i];
        if (f->type != type || is_btn(f) || (f->flags & HID_F_ARRAY) || (page && (f->usage >> 16) != page) || (usage && (u16)f->usage != usage)) continue;
        if (got < cap) {
            fill(p, &c[got], i, i);
            c[got].u.v.BitSize = f->bits; c[got].u.v.ReportCount = 1;
            c[got].u.v.lmin = f->lmin; c[got].u.v.lmax = f->lmax; c[got].u.v.pmin = f->pmin; c[got].u.v.pmax = f->pmax;
            c[got].u.v.Units = f->unit; c[got].u.v.UnitsExp = (u32)(f->unit_exp & 15);
            c[got].u.v.HasNull = f->usage == 0x00010039;
        }
        got++;
    }
    *n = (u16)(got < cap ? got : cap);
    return !got ? NOTFOUND : got > cap ? SMALL_ : OK_;
}
static s32 WINAPI HidP_GetButtonCaps(int t, BVCAPS *c, u16 *n, const void *pp) { return caps_list(pp, t, 1, 0, 0, c, n); }
static s32 WINAPI HidP_GetValueCaps(int t, BVCAPS *c, u16 *n, const void *pp) { return caps_list(pp, t, 0, 0, 0, c, n); }
static s32 WINAPI HidP_GetSpecificButtonCaps(int t, u16 page, u16 link, u16 us, BVCAPS *c, u16 *n, const void *pp) { (void)link; return caps_list(pp, t, 1, page, us, c, n); }
static s32 WINAPI HidP_GetSpecificValueCaps(int t, u16 page, u16 link, u16 us, BVCAPS *c, u16 *n, const void *pp) { (void)link; return caps_list(pp, t, 0, page, us, c, n); }

/* reports always start with the report ID byte (0 if the device has none) */
static s32 WINAPI HidP_GetUsages(int t, u16 page, u16 link, u16 *list, u32 *n, const void *pp, const u8 *rep, u32 len)
{
    (void)link;
    PREP(pp);
    if (t < 0 || t > 2) return BADTYPE;
    if (!len) return BADLEN;
    u32 got = 0, cap = *n;
    int seen = 0;
    for (int i = 0; i < p->d.n; i++) {
        const hid_field *f = &p->d.f[i];
        if (f->type != t || !is_btn(f) || (f->flags & HID_F_ARRAY) || (f->usage >> 16) != page || f->report_id != rep[0]) continue;
        seen = 1;
        if (!hid_get(rep + 1, (int)len - 1, f)) continue;
        if (got < cap) list[got] = (u16)f->usage;
        got++;
    }
    *n = got;
    return !seen ? NOTFOUND : got > cap ? SMALL_ : OK_;
}
static u32 WINAPI HidP_MaxUsageListLength(int t, u16 page, const void *pp)
{
    const prep *p = pp;
    u32 n = 0;
    if (!p || p->magic != PP_MAGIC) return 0;
    for (int i = 0; i < p->d.n; i++) if (p->d.f[i].type == t && is_btn(&p->d.f[i]) && (!page || (p->d.f[i].usage >> 16) == page)) n++;
    return n;
}
static s32 value(int t, u16 page, u16 usage, const prep *p, const u8 *rep, u32 len, const hid_field **ff, s32 *v)
{
    if (!len) return BADLEN;
    for (int i = 0; i < p->d.n; i++) {
        const hid_field *f = &p->d.f[i];
        if (f->type != t || is_btn(f) || f->usage != ((u32)page << 16 | usage) || f->report_id != rep[0]) continue;
        *ff = f; *v = hid_get(rep + 1, (int)len - 1, f);
        return OK_;
    }
    return NOTFOUND;
}
static s32 WINAPI HidP_GetUsageValue(int t, u16 page, u16 link, u16 usage, u32 *v, const void *pp, const u8 *rep, u32 len)
{
    (void)link;
    PREP(pp);
    const hid_field *f; s32 x;
    s32 r = value(t, page, usage, p, rep, len, &f, &x);
    if (r == OK_) *v = f->bits < 32 ? (u32)x & ((1u << f->bits) - 1) : (u32)x;       /* not sign-extended, as on Windows */
    return r;
}
static s32 WINAPI HidP_GetScaledUsageValue(int t, u16 page, u16 link, u16 usage, s32 *v, const void *pp, const u8 *rep, u32 len)
{
    (void)link;
    PREP(pp);
    const hid_field *f; s32 x;
    s32 r = value(t, page, usage, p, rep, len, &f, &x);
    if (r != OK_) return r;
    if (x < f->lmin || x > f->lmax) { *v = 0; return NULLVAL; }
    s64 lr = (s64)f->lmax - f->lmin, pr = (s64)f->pmax - f->pmin;
    *v = pr && lr ? (s32)(((s64)x - f->lmin) * pr / lr + f->pmin) : x;
    return OK_;
}
static BOOL WINAPI none(void) { return FALSE; }
static void WINAPI HidD_GetHidGuid(GUID *g) { if (g) *g = (GUID){ 0x4d1e55b2, 0xf16f, 0x11cf, { 0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 } }; }

#define E(n) { #n, (void *)n }
#define N(n) { #n, (void *)none }
static const export_t hid_exports[] = {
    N(HidD_FreePreparsedData), N(HidD_GetAttributes), N(HidD_GetFeature), E(HidD_GetHidGuid), N(HidD_GetInputReport), N(HidD_GetManufacturerString),
    N(HidD_GetNumInputBuffers), N(HidD_GetPreparsedData), N(HidD_GetProductString), N(HidD_GetSerialNumberString), N(HidD_SetFeature),
    N(HidD_SetNumInputBuffers), N(HidD_SetOutputReport), E(HidP_GetButtonCaps), E(HidP_GetCaps), E(HidP_GetScaledUsageValue),
    E(HidP_GetSpecificButtonCaps), E(HidP_GetSpecificValueCaps), E(HidP_GetUsageValue), E(HidP_GetUsages), E(HidP_GetValueCaps),
    E(HidP_MaxUsageListLength), { NULL, NULL }
};
USER_DLL(hid, "hid.dll", hid_exports);
