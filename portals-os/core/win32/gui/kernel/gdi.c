/*
 * gdi.c - the kernel half of gdi32: device contexts, pens, brushes, fonts, bitmaps, regions and drawing.
 *
 * A DC draws on one surface: a window's (the top-level window's pixels, offset and clipped to the window or its client
 * area), a bitmap's (memory DCs), or the screen's.
 *
 * Coordinates. Logical coordinates go through the world transform and the window/viewport mapping (struct dcs, dc_map())
 * to device coordinates, whose origin is the DC's (ox, oy on the surface). Nearly always that is only a shift; then it is
 * kept in vpx, vpy and nothing is multiplied. Regions (HRGN) hold device coordinates when they are selected into a DC.
 *
 * Clipping. resolve() works out the visible region: the client area, without the children and siblings above the window
 * (WS_CLIPCHILDREN, WS_CLIPSIBLINGS), inside its window region, the update region of BeginPaint and the DC's own clip
 * region. The drawing functions (c_fill...) run once per rectangle of it (`vis`). Every drawing call then marks what it
 * touched, so the compositor redraws only that part of the screen.
 *
 * Bitmaps are 32-bit surfaces inside. A monochrome one holds only 0 and 0xFFFFFF; a DIB section of another depth keeps
 * its real pixels in the program's memory and a 32-bit copy here (dib_in, dib_out).
 *
 * Handles index a table of objects (pens, brushes, fonts, bitmaps, regions, DCs), so a wrong handle is caught instead of
 * followed. Objects belong to the program that made them and are freed when it ends.
 */
#include "gui.h"

enum { OBJ_PEN = 1, OBJ_BRUSH = 2, OBJ_DC = 3, OBJ_PALETTE = 5, OBJ_FONT = 6, OBJ_BITMAP = 7, OBJ_REGION = 8, OBJ_MEMDC = 10, OBJ_EXTPEN = 11 };

typedef struct dcs dcs;
typedef struct {                    /* a DIB section that is not 32 bits deep: the program's pixels */
    u8 *bits; int bpp, stride, topdown; u32 mask[3]; u32 pal[256];
} dibmem;
typedef struct {
    u16  type;
    u8   stock;
    u32  pid;                  /* owning process; 0 = stock */
    union {
        struct { int style, width; u32 color; } pen;
        struct { int style, hatch; u32 color; surf_t pat; int mono; } brush;     /* style: BS_SOLID 0, BS_NULL 1, BS_HATCHED 2, BS_PATTERN 3, DC_BRUSH 9 */
        struct { gfont f; LOGFONTW lf; } font;
        struct { surf_t s; u8 *bits; int user_bits; int dib; int bpp; HDC sel; dibmem *dm; } bmp;
        rgn_t rgn;
        dcs *dc;
    };
} gobj;

struct dcs {
    int  kind;                 /* 0 window, 1 memory, 2 screen */
    HWND hwnd;
    int  client;               /* window DC: client area only */
    rgn_t paint;               /* BeginPaint: the update region, client coordinates */
    int  has_paint;
    HBITMAP default_bmp;
    dcs *saved; int nsaved;    /* SaveDC: copies, the newest first */
    /* from here on: what SaveDC keeps */
    HGDIOBJ pen, brush, font, bmp;
    u32  text, bk;             /* pixels (0xRRGGBB) */
    int  bkmode, align, rop2, stretch, polyfill, layout, borgx, borgy;
    int  curx, cury;
    u32  dcbrush, dcpen;
    rgn_t clip; int has_clip;  /* the application's clip region, device coordinates */
    int  mapmode, gmode, wox, woy, wex, wey, vox, voy, vex, vey;
    float w[6];                /* world transform: eM11, eM12, eM21, eM22, eDx, eDy */
    int  xf;                   /* 0: only the shift vpx, vpy; else the matrix m */
    int  vpx, vpy;
    float m[6];
};

#define GBASE 0x40000
#define MAXG 65536
static gobj *gtab[MAXG];
static int gnext = 1;

static gobj *gget(HGDIOBJ h, int type)
{
    ULONG_PTR v = (ULONG_PTR)h;
    if (v < GBASE || (v - GBASE) % 4) return NULL;
    v = (v - GBASE) / 4;
    if (v >= MAXG || !gtab[v]) return NULL;
    if (type && gtab[v]->type != type && !(type == OBJ_DC && gtab[v]->type == OBJ_MEMDC)) return NULL;
    return gtab[v];
}

static HGDIOBJ gnew(int type, gobj **out)
{
    for (int k = 0; k < MAXG; k++) {
        int i = (gnext + k) % MAXG;
        if (!i || gtab[i]) continue;
        gobj *o = kg_zalloc(sizeof *o);
        if (!o) return NULL;
        o->type = (u16)type; o->pid = current_pid();
        gtab[i] = o;
        gnext = i + 1;
        *out = o;
        return (HGDIOBJ)(ULONG_PTR)(GBASE + i * 4);
    }
    return NULL;
}

/* takes the object out of the table and frees what it owns (a DC's contents: free_dc) */
static void obj_free(HGDIOBJ h)
{
    ULONG_PTR i = ((ULONG_PTR)h - GBASE) / 4;
    gobj *o = gtab[i];
    if (o->type == OBJ_BITMAP) {
        if (!o->bmp.user_bits) kg_free(o->bmp.bits);       /* DIB section bits belong to the program */
        kg_free(o->bmp.dm);
    }
    if (o->type == OBJ_BRUSH) kg_free(o->brush.pat.px);
    if (o->type == OBJ_REGION) rgn_free(&o->rgn);
    gtab[i] = NULL;
    kg_free(o);
}

static dcs *dc_of(HDC h) { gobj *o = gget(h, OBJ_DC); return o ? o->dc : NULL; }

/* ==== stock objects and system colours ================================== */
static HGDIOBJ stock[20];
static HBRUSH sysbrush[31];
static const u32 syscol[31] = {
    0xE8E0D8, TH_DESK_TOP, TH_BAR, TH_BAR_INACTIVE, 0xFAF6F2, TH_WINDOW, 0x4E3A2C, TH_CTRL_TEXT, TH_CTRL_TEXT,
    TH_TEXT, TH_OUTLINE, TH_OUTLINE_INACTIVE, 0xD9C3A5, TH_ACCENT, 0xFFFFFF, TH_FACE, 0xBFB2A5, 0x8F8277,
    TH_CTRL_TEXT, TH_TEXT_INACTIVE, 0xFFFFFF, 0x6B5D52, 0xEFE7DF, TH_CTRL_TEXT, 0xFFF8E6, 0, TH_ACCENT_DARK,
    TH_BAR, TH_BAR_INACTIVE, TH_ACCENT, 0xFAF6F2,
};

COLORREF gdi_sys_color(int i) { return (i >= 0 && i < 31) ? px2cref(syscol[i]) : 0; }

static void stock_init(void)
{
    if (stock[0]) return;
    gobj *o;
    static const u32 bc[5] = { 0xFFFFFF, 0xC0C0C0, 0x808080, 0x404040, 0x000000 };
#define STOCK(i, t) stock[i] = gnew(t, &o); if (!stock[i]) return; o->stock = 1; o->pid = 0
    for (int i = 0; i < 5; i++) { STOCK(i, OBJ_BRUSH); o->brush.color = bc[i]; }
    STOCK(5, OBJ_BRUSH); o->brush.style = 1;               /* NULL_BRUSH */
    STOCK(6, OBJ_PEN); o->pen.color = 0xFFFFFF; o->pen.width = 1;
    STOCK(7, OBJ_PEN); o->pen.color = 0x000000; o->pen.width = 1;
    STOCK(8, OBJ_PEN); o->pen.style = 5;                   /* NULL_PEN */
    for (int i = 10; i <= 17; i++) {      /* OEM_FIXED, ANSI_FIXED, ANSI_VAR, SYSTEM, DEVICE_DEFAULT, -, SYSTEM_FIXED, DEFAULT_GUI */
        if (i == 15) continue;
        STOCK(i, OBJ_FONT);
        int fixed = (i == 10 || i == 11 || i == 16);
        o->font.f = fixed ? g_font_fixed : g_font_ui;
        o->font.f.tt = NULL;
        o->font.lf.lfHeight = -13; o->font.lf.lfWeight = 400;
        o->font.lf.lfPitchAndFamily = fixed ? 0x31 : 0x22;
        /* SYSTEM_FONT (a DC's default) is the regular UI face here, not Windows' bold "System" */
        o->font.f.height = -13;
        a2w(fixed ? "Courier New" : i == 12 ? "Arial" : i == 13 ? "System" : "MS Shell Dlg", o->font.lf.lfFaceName, 32);
        if (i == 13) a2w("Segoe UI", o->font.f.face, 32);
    }
    STOCK(15, OBJ_PALETTE);                                /* DEFAULT_PALETTE */
    STOCK(18, OBJ_BRUSH); o->brush.style = 9;              /* DC_BRUSH */
    STOCK(19, OBJ_PEN); o->pen.style = 9; o->pen.width = 1;                      /* DC_PEN */
    for (int i = 0; i < 31; i++) { sysbrush[i] = gnew(OBJ_BRUSH, &o); if (!sysbrush[i]) return; o->brush.color = syscol[i]; o->stock = 1; o->pid = 0; }
#undef STOCK
}

static HGDIOBJ GetStockObject(int i) { stock_init(); return (i >= 0 && i < 20) ? stock[i] : NULL; }
HBRUSH gdi_sys_brush(int i) { stock_init(); return (i >= 0 && i < 31) ? sysbrush[i] : NULL; }
HFONT gdi_stock_font(int which) { return GetStockObject(which); }
const gfont *gdi_font_of(HFONT f) { gobj *o = gget(f, OBJ_FONT); return o ? &o->font.f : &g_font_ui; }
HFONT gdi_dc_font(HDC h);

static HBRUSH brush_handle(HBRUSH b)          /* (HBRUSH)(COLOR_xxx + 1) is allowed too */
{
    ULONG_PTR v = (ULONG_PTR)b;
    if (v && v <= 31) return gdi_sys_brush((int)v - 1);
    return b;
}

u32 gdi_brush_color(HBRUSH b, int *is_null)
{
    gobj *o = gget(brush_handle(b), OBJ_BRUSH);
    *is_null = !o || o->brush.style == 1;
    return o ? o->brush.color : 0;
}

/* ==== regions as objects ================================================== */
static rgn_t *rgn_of(HRGN h) { gobj *o = gget(h, OBJ_REGION); return o ? &o->rgn : NULL; }
int gdi_rgn_take(HRGN h, rgn_t *out) { rgn_t *r = rgn_of(h); return r ? rgn_copy(out, r) : -1; }        /* out = a copy; -1: no region */
int gdi_rgn_put(HRGN h, const rgn_t *in) { rgn_t *r = rgn_of(h); return r ? rgn_copy(r, in) : -1; }

/* ==== DIB sections of other depths ======================================== */
/* a run of DIB pixels -> 0x00RRGGBB (32-bit ones keep their alpha byte) */
static u32 mask_get(u32 v, u32 m)
{
    if (!m) return 0;
    const int lo = __builtin_ctz(m);
    m >>= lo; v = (v >> lo) & m;
    return m == 0xFF ? v : v * 255 / m;
}
static void dib_row_in(const u8 *row, u32 *o, int x0, int x1, int bpp, const u32 *pal, const u32 *mask)
{
    for (int x = x0; x < x1; x++, o++) switch (bpp) {
    case 1: *o = pal[row[x >> 3] >> (7 - (x & 7)) & 1]; break;
    case 4: *o = pal[row[x >> 1] >> (x & 1 ? 0 : 4) & 15]; break;
    case 8: *o = pal[row[x]]; break;
    case 16: {
        const u32 v = ((const u16 *)row)[x];
        if (mask[1] == 0x3E0 || !mask[1]) *o = (v >> 10 & 31) * 255 / 31 << 16 | (v >> 5 & 31) * 255 / 31 << 8 | (v & 31) * 255 / 31;
        else *o = mask_get(v, mask[0]) << 16 | mask_get(v, mask[1]) << 8 | mask_get(v, mask[2]);
        break;
    }
    case 24: *o = (u32)row[3 * x + 2] << 16 | (u32)row[3 * x + 1] << 8 | row[3 * x]; break;
    default: {
        const u32 v = ((const u32 *)row)[x];
        *o = !mask[1] || (mask[0] == 0xFF0000 && mask[1] == 0xFF00) ? v : mask_get(v, mask[0]) << 16 | mask_get(v, mask[1]) << 8 | mask_get(v, mask[2]);
    } }
}
static int pal_near(const u32 *pal, int n, u32 c)
{
    int best = 0, bd = 0x7FFFFFFF;
    for (int i = 0; i < n; i++) {
        const int r = (int)(pal[i] >> 16 & 255) - (int)(c >> 16 & 255), g = (int)(pal[i] >> 8 & 255) - (int)(c >> 8 & 255), b = (int)(pal[i] & 255) - (int)(c & 255), d = r * r + g * g + b * b;
        if (d < bd) { bd = d; best = i; if (!d) break; }
    }
    return best;
}
static void dib_row_out(u8 *row, const u32 *in, int x0, int x1, int bpp, const u32 *pal, const u32 *mask)
{
    u32 lc = 0xFFFFFFFF; int li = 0;                       /* the last colour looked up */
    for (int x = x0; x < x1; x++, in++) {
        const u32 c = *in;
        if (bpp <= 8 && (c & 0xFFFFFF) != lc) { lc = c & 0xFFFFFF; li = pal_near(pal, 1 << bpp, lc); }
        switch (bpp) {
        case 1: { const u8 m = (u8)(0x80 >> (x & 7)); row[x >> 3] = (u8)(li ? row[x >> 3] | m : row[x >> 3] & ~m); break; }
        case 4: row[x >> 1] = (u8)(x & 1 ? (row[x >> 1] & 0xF0) | li : (row[x >> 1] & 0x0F) | li << 4); break;
        case 8: row[x] = (u8)li; break;
        case 16: ((u16 *)row)[x] = (u16)(mask[1] == 0x7E0 ? (c >> 8 & 0xF800) | (c >> 5 & 0x7E0) | (c >> 3 & 31) : (c >> 9 & 0x7C00) | (c >> 6 & 0x3E0) | (c >> 3 & 31)); break;
        case 24: row[3 * x] = (u8)c; row[3 * x + 1] = (u8)(c >> 8); row[3 * x + 2] = (u8)(c >> 16); break;
        default: ((u32 *)row)[x] = c;
        }
    }
}
static u8 *dm_row(const gobj *o, int y) { const dibmem *d = o->bmp.dm; return d->bits + (size_t)(d->topdown ? y : o->bmp.s.h - 1 - y) * (size_t)d->stride; }
static int dib_in(gobj *o)                                 /* the program may have written its pixels: read them again */
{
    const dibmem *d = o->bmp.dm;
    if (!d) return 1;
    if (!UOK(d->bits, (size_t)d->stride * (size_t)o->bmp.s.h, 1)) return 0;
    for (int y = 0; y < o->bmp.s.h; y++) dib_row_in(dm_row(o, y), &SPX(&o->bmp.s, 0, y), 0, o->bmp.s.w, d->bpp, d->pal, d->mask);
    return 1;
}
static void dib_out(gobj *o, rect_t r)
{
    const dibmem *d = o->bmp.dm;
    for (int y = r.t; y < r.b; y++) dib_row_out(dm_row(o, y), &SPX(&o->bmp.s, r.l, y), r.l, r.r, d->bpp, d->pal, d->mask);
}

/* ==== resolving a DC to pixels =========================================== */
extern surf_t *wm_screen_surface(void);

/* The visible region of the DC that is drawn on, in surface coordinates: vr[0..vn). Set by resolve(); all of it runs
 * under w32_lock. One rectangle nearly always; `cur` holds the others. */
static rgn_t cur;
static rect_t one;
static const rect_t *vr = &one;
static int vn;

static void vis_minus(wnd *o)
{
    if (!(o->style & WS_VISIBLE) || o->destroying || (o->exstyle & WS_EX_TRANSPARENT) || !vn) return;
    int x, y;
    wnd_origin_in_top(o, &x, &y);
    const rect_t r = mkrect(x, y, x + o->w, y + o->h);
    if (vn == 1) {
        const rect_t k = r_and(r, *vr);
        if (r_empty(&k)) return;
    }
    if (vr == &one) { if (rgn_rect(&cur, one)) return; vr = cur.r; }
    if (o->rgn) {
        rgn_t t = { 0, 0, NULL };
        if (!rgn_copy(&t, o->rgn)) { rgn_offset(&t, x, y); rgn_op_rect(&t, &t, r, RGN_AND_); rgn_op(&cur, &cur, &t, RGN_DIFF_); }
        rgn_free(&t);
    } else rgn_op_rect(&cur, &cur, r, RGN_DIFF_);
    vr = cur.r; vn = cur.n;
}
static void vis_and(const rgn_t *r, int dx, int dy)
{
    if (!vn) return;
    if (r->n == 1 && vn == 1) {
        one = r_and(*vr, r_off(r->r[0], dx, dy));
        vr = &one; vn = !r_empty(&one);
        return;
    }
    if (vr == &one) { if (rgn_rect(&cur, one)) return; }
    rgn_offset(&cur, -dx, -dy);
    if (rgn_op(&cur, &cur, r, RGN_AND_)) cur.n = 0;
    rgn_offset(&cur, dx, dy);
    vr = cur.r; vn = cur.n;
}

static void window_vis(dcs *d, wnd *w, int ox, int oy)
{
    if (d->client == 1 && (w->style & WS_CLIPCHILDREN)) for (wnd *c = w->child; c; c = c->next) vis_minus(c);
    for (wnd *p = w; p->parent; p = p->parent)
        if (p->style & WS_CLIPSIBLINGS) for (wnd *c = p->parent->child; c && c != p; c = c->next) vis_minus(c);
    for (wnd *p = w; p->parent; p = p->parent)
        if (p->rgn) { int x, y; wnd_origin_in_top(p, &x, &y); vis_and(p->rgn, x, y); }
    if (d->has_paint) vis_and(&d->paint, ox, oy);
}

/* surface, clip (surface coords: the box of the visible region) and the DC's origin with its shift (surface coords);
 * dst: the DC will be drawn on */
static int resolve_for(dcs *d, surf_t **s, rect_t *clip, int *ox, int *oy, int dst)
{
    wnd *w = NULL;
    if (!d) return 0;
    if (d->kind == 0) {
        w = wnd_get(d->hwnd);
        if (!w) return 0;
        wnd *top = wnd_top(w);
        if (!top->surf.px) return 0;
        *s = &top->surf;
        int x, y;
        wnd_origin_in_top(w, &x, &y);
        if (d->client) {
            *ox = x + w->ncl; *oy = y + w->nct;
            *clip = wnd_client_clip_in_top(w);
        } else {
            *ox = x; *oy = y;
            *clip = mkrect(x, y, x + w->w, y + w->h);
            if (w->parent) *clip = r_and(*clip, wnd_client_clip_in_top(w->parent));
        }
    } else if (d->kind == 1) {
        gobj *b = gget(d->bmp, OBJ_BITMAP);
        if (!b) return 0;
        if (b->bmp.user_bits && b->pid != current_pid()) return 0;    /* another program's memory */
        if (b->bmp.dm && !dib_in(b)) return 0;
        *s = &b->bmp.s;
        *ox = 0; *oy = 0;
        *clip = mkrect(0, 0, b->bmp.s.w, b->bmp.s.h);
    } else {
        extern int uipi_secure_blocks(const char *what);              /* uipi.c: the logon screen / consent prompt is not for programs */
        if (uipi_secure_blocks("read or draw on the screen")) return 0;
        *s = wm_screen_surface();
        if (!*s || !(*s)->px) return 0;
        *ox = 0; *oy = 0;
        *clip = mkrect(0, 0, (*s)->w, (*s)->h);
    }
    *clip = r_and(*clip, mkrect(0, 0, (*s)->w, (*s)->h));
    if (dst) {
        one = *clip; vr = &one; vn = !r_empty(&one);
        if (vn && w) window_vis(d, w, *ox, *oy);
        if (vn && d->has_clip) vis_and(&d->clip, *ox, *oy);
        *clip = vn == 1 ? *vr : vn ? rgn_box(&cur) : mkrect(0, 0, 0, 0);
    }
    *ox += d->vpx; *oy += d->vpy;
    return 1;
}
static int resolve(dcs *d, surf_t **s, rect_t *clip, int *ox, int *oy) { return resolve_for(d, s, clip, ox, oy, 1); }
static int resolve_src(dcs *d, surf_t **s, rect_t *clip, int *ox, int *oy) { return resolve_for(d, s, clip, ox, oy, 0); }

static void touched(dcs *d, rect_t r, rect_t clip)
{
    r = r_and(r, clip);
    if (r_empty(&r)) return;
    if (d->kind == 0) {
        wnd *w = wnd_get(d->hwnd);
        if (w) wm_dirty_surface(wnd_top(w), r);
    } else if (d->kind == 1) {
        gobj *b = gget(d->bmp, OBJ_BITMAP);
        if (b && b->bmp.bpp == 1 && !b->bmp.dib)           /* a monochrome bitmap: black and white */
            for (int y = r.t; y < r.b; y++) for (int x = r.l; x < r.r; x++) { u32 *p = &SPX(&b->bmp.s, x, y); *p = (*p >> 16 & 255) + (*p >> 8 & 255) + (*p & 255) >= 384 ? 0xFFFFFF : 0; }
        if (b && b->bmp.dm) dib_out(b, r_and(r, mkrect(0, 0, b->bmp.s.w, b->bmp.s.h)));
    }
}

/* the drawing functions of gfx.c for every rectangle of the visible region; c: a clip rectangle inside it */
#define EACH(c, q) for (int i_ = 0; i_ < vn; i_++) for (rect_t q = r_and(c, vr[i_]), *p_ = &q; p_ && !r_empty(p_); p_ = NULL)
static void c_fill(surf_t *s, rect_t c, rect_t r, u32 px) { EACH(c, q) g_fill(s, q, r, px); }
static void c_frame(surf_t *s, rect_t c, rect_t r, u32 px) { EACH(c, q) g_frame(s, q, r, px); }
static void c_line(surf_t *s, rect_t c, int x0, int y0, int x1, int y1, u32 px, int w) { EACH(c, q) g_line(s, q, x0, y0, x1, y1, px, w); }
static int vis_has(int x, int y) { for (int i = 0; i < vn; i++) if (r_has(&vr[i], x, y)) return 1; return 0; }

/* ==== mapping ============================================================= */
static int fround(float v) { return v > 1e9f ? 1000000000 : v < -1e9f ? -1000000000 : (int)(v < 0 ? v - 0.5f : v + 0.5f); }

static void dc_map(dcs *d)                                 /* after a change of the mapping: vpx, vpy or the matrix */
{
    float sx = 1, sy = 1;
    if (d->mapmode != 1) { sx = (float)d->vex / (float)d->wex; sy = (float)d->vey / (float)d->wey; }
    float *m = d->m;
    m[0] = d->w[0] * sx; m[1] = d->w[1] * sy; m[2] = d->w[2] * sx; m[3] = d->w[3] * sy;
    m[4] = (d->w[4] - (float)d->wox) * sx + (float)d->vox; m[5] = (d->w[5] - (float)d->woy) * sy + (float)d->voy;
    d->xf = !(m[0] == 1 && m[1] == 0 && m[2] == 0 && m[3] == 1);
    d->vpx = d->xf ? 0 : d->w[4] == 0 ? d->vox - d->wox : fround(m[4]);
    d->vpy = d->xf ? 0 : d->w[5] == 0 ? d->voy - d->woy : fround(m[5]);
}
static void dc_map_init(dcs *d)
{
    d->mapmode = 1; d->gmode = 1; d->wex = d->wey = d->vex = d->vey = 1; d->w[0] = d->w[3] = 1; d->stretch = 1; d->polyfill = 1;
    dc_map(d);
}
/* a logical point -> relative to (ox, oy); then add those */
static void pt_dev(const dcs *d, int *x, int *y)
{
    if (!d->xf) return;
    const float fx = (float)*x, fy = (float)*y;
    *x = fround(fx * d->m[0] + fy * d->m[2] + d->m[4]);
    *y = fround(fx * d->m[1] + fy * d->m[3] + d->m[5]);
}
static rect_t rc_dev(const dcs *d, int l, int t, int r, int b, int ox, int oy)
{
    if (d->xf) {
        pt_dev(d, &l, &t); pt_dev(d, &r, &b);
        if (l > r) { int k = l; l = r; r = k; }
        if (t > b) { int k = t; t = b; b = k; }
    }
    return mkrect(l + ox, t + oy, r + ox, b + oy);
}
static float dc_scale(const dcs *d) { const float s = __builtin_sqrtf(d->m[2] * d->m[2] + d->m[3] * d->m[3]); return d->xf ? s : 1; }     /* heights */
static float dc_scale_x(const dcs *d) { const float s = __builtin_sqrtf(d->m[0] * d->m[0] + d->m[1] * d->m[1]); return d->xf ? s : 1; }
static int dc_len(const dcs *d, int v) { return d->xf ? fround((float)v * dc_scale_x(d)) : v; }
/* device coordinates (relative to the DC's origin, without the shift) -> logical */
static rect_t rc_log(const dcs *d, rect_t r)
{
    if (!d->xf) return r_off(r, -d->vpx, -d->vpy);
    const float det = d->m[0] * d->m[3] - d->m[1] * d->m[2];
    if (det == 0) return mkrect(0, 0, 0, 0);
    int v[4];
    for (int i = 0; i < 2; i++) {
        const float x = (float)(i ? r.r : r.l) - d->m[4], y = (float)(i ? r.b : r.t) - d->m[5];
        v[2 * i] = fround((x * d->m[3] - y * d->m[2]) / det); v[2 * i + 1] = fround((y * d->m[0] - x * d->m[1]) / det);
    }
    return mkrect(rmin(v[0], v[2]), rmin(v[1], v[3]), rmax(v[0], v[2]), rmax(v[1], v[3]));
}

/* ==== creating DCs ======================================================= */
static HDC new_dc(int kind, HWND hwnd, int client)
{
    stock_init();
    gobj *o;
    dcs *d = kg_zalloc(sizeof *d);
    HDC h = d ? gnew(kind == 1 ? OBJ_MEMDC : OBJ_DC, &o) : NULL;
    if (!h) { kg_free(d); return NULL; }
    o->dc = d;
    d->kind = kind; d->hwnd = hwnd; d->client = client;
    d->pen = stock[7]; d->brush = stock[0]; d->font = stock[13];
    d->text = 0x000000; d->bk = 0xFFFFFF; d->bkmode = 2; d->rop2 = 13;
    d->dcbrush = 0xFFFFFF; d->dcpen = 0;
    dc_map_init(d);
    return h;
}

HDC gdi_window_dc(wnd *w, int client, rgn_t *paint)       /* paint: the update region (taken over) or NULL */
{
    HDC h = new_dc(0, w->hwnd, client);
    dcs *d = dc_of(h);
    if (!d) return NULL;
    if (paint) { d->paint = *paint; d->has_paint = 1; memset(paint, 0, sizeof *paint); }
    if (w->font) d->font = w->font;
    return h;
}

static void drop_saved(dcs *d)
{
    dcs *s = d->saved;
    d->saved = s->saved; d->nsaved--;
    rgn_free(&s->clip);
    kg_free(s);
}

static void free_dc(HDC h)
{
    gobj *o = gget(h, OBJ_DC);
    if (!o) return;
    dcs *d = o->dc;
    if (d->kind == 1) {
        gobj *b = gget(d->bmp, OBJ_BITMAP);
        if (b && b->bmp.sel == h) b->bmp.sel = NULL;
        if (d->default_bmp && gget(d->default_bmp, OBJ_BITMAP)) obj_free(d->default_bmp);
    }
    while (d->saved) drop_saved(d);
    rgn_free(&d->paint); rgn_free(&d->clip);
    kg_free(d);
    obj_free(h);
}

void gdi_release_window_dc(HDC h) { free_dc(h); }

static int ReleaseDC(HDC h) { dcs *d = dc_of(h); if (!d || d->kind == 1) return 0; free_dc(h); return 1; }

static HBITMAP make_bitmap(int w, int h, u8 *ubits, int topdown);

static HDC CreateCompatibleDC(HDC h)
{
    (void)h;
    HDC m = new_dc(1, NULL, 0);
    dcs *d = dc_of(m);
    if (!d) return NULL;
    d->default_bmp = make_bitmap(1, 1, NULL, 1);
    d->bmp = d->default_bmp;
    gobj *b = gget(d->bmp, OBJ_BITMAP);
    if (b) { b->bmp.sel = m; b->pid = 0; b->stock = 1; b->bmp.bpp = 1; }       /* Windows: a 1x1 monochrome bitmap */
    return m;
}
static BOOL DeleteDC(HDC h) { if (!dc_of(h)) return FALSE; free_dc(h); return TRUE; }

static int SaveDC(HDC h)
{
    dcs *d = dc_of(h);
    if (!d || d->nsaved >= 1000) return 0;
    dcs *s = kg_alloc(sizeof *s);
    if (!s) return 0;
    *s = *d;
    memset(&s->clip, 0, sizeof s->clip);
    if (rgn_copy(&s->clip, &d->clip)) { kg_free(s); return 0; }
    d->saved = s;
    return ++d->nsaved;
}
static BOOL RestoreDC(HDC h, int n)
{
    dcs *d = dc_of(h);
    if (!d || !d->nsaved) return FALSE;
    const int idx = n < 0 ? d->nsaved + n : n - 1;
    if (idx < 0 || idx >= d->nsaved) return FALSE;
    while (d->nsaved > idx + 1) drop_saved(d);
    dcs *s = d->saved;
    const HGDIOBJ bmp = d->bmp;
    rgn_free(&d->clip);
    memcpy(&d->pen, &s->pen, sizeof *d - __builtin_offsetof(dcs, pen));
    if (d->bmp != bmp) {                                   /* the bitmap goes back as with SelectObject */
        gobj *was = gget(bmp, OBJ_BITMAP), *now = gget(d->bmp, OBJ_BITMAP);
        if (!now || (now->bmp.sel && now->bmp.sel != h)) d->bmp = bmp;
        else { if (was) was->bmp.sel = NULL; now->bmp.sel = h; }
    }
    d->saved = s->saved; d->nsaved = idx;
    kg_free(s);                                            /* its clip region moved over */
    return TRUE;
}

/* ==== objects ============================================================ */
static HBRUSH CreateSolidBrush(COLORREF c)
{
    gobj *o;
    HBRUSH h = gnew(OBJ_BRUSH, &o);
    if (h) o->brush.color = cref2px(c);
    return h;
}
static HBRUSH CreateHatchBrush(int hatch, COLORREF c)
{
    gobj *o;
    HBRUSH h = hatch >= 0 && hatch < 6 ? gnew(OBJ_BRUSH, &o) : NULL;
    if (h) { o->brush.style = 2; o->brush.hatch = hatch; o->brush.color = cref2px(c); }
    return h;
}
static HBRUSH CreatePatternBrush(HBITMAP hb)               /* keeps a copy of the pixels */
{
    gobj *b = gget(hb, OBJ_BITMAP), *o;
    if (!b || (b->bmp.user_bits && b->pid != current_pid()) || !dib_in(b) || (long long)b->bmp.s.w * b->bmp.s.h > 1 << 22) return NULL;
    if (b->bmp.user_bits && !b->bmp.dm && !UOK(b->bmp.bits, (size_t)b->bmp.s.w * (size_t)b->bmp.s.h * 4, 0)) return NULL;
    const int w = b->bmp.s.w, ht = b->bmp.s.h;
    u32 *px = kg_alloc((size_t)w * (size_t)ht * 4);
    HBRUSH h = px ? gnew(OBJ_BRUSH, &o) : NULL;
    if (!h) { kg_free(px); return NULL; }
    for (int y = 0; y < ht; y++) memcpy(px + (size_t)y * w, &SPX(&b->bmp.s, 0, y), (size_t)w * 4);
    o->brush.style = 3; o->brush.mono = b->bmp.bpp == 1 && !b->bmp.dib;
    o->brush.pat.px = px; o->brush.pat.w = o->brush.pat.stride = w; o->brush.pat.h = ht;
    return h;
}
static HPEN CreatePen(int style, int width, COLORREF c)
{
    gobj *o;
    HPEN h = gnew(OBJ_PEN, &o);
    if (h) { o->pen.style = style & 0xF; o->pen.width = width < 1 ? 1 : width; o->pen.color = cref2px(c); }
    return h;
}
static int face_is_fixed(const wchar *f)
{
    static const char *fixed[] = { "courier", "consolas", "lucida console", "terminal", "fixedsys", "mono", "cascadia", NULL };
    char a[64];
    w2a(f, a, sizeof a);
    for (char *p = a; *p; p++) *p = (char)tolower_(*p);
    for (int i = 0; fixed[i]; i++) if (strstr(a, fixed[i])) return 1;
    return 0;
}

static HFONT CreateFontIndirectW(const LOGFONTW *lf)
{
    gobj *o;
    HFONT h = gnew(OBJ_FONT, &o);
    if (!h) return NULL;
    o->font.lf = *lf;
    int ht = lf->lfHeight < 0 ? -lf->lfHeight * 4 / 3 : lf->lfHeight;
    int sc = ht <= 0 ? 1 : (ht + 8) / 16;
    if (sc < 1) sc = 1;
    if (sc > 4) sc = 4;
    gfont f = g_font_ui;
    f.scale = sc;
    f.bold = lf->lfWeight >= 600;
    f.italic = lf->lfItalic != 0;
    f.underline = lf->lfUnderline != 0;
    f.strike = lf->lfStrikeOut != 0;
    f.fixed = (lf->lfPitchAndFamily & 3) == 1 || (lf->lfPitchAndFamily & 0xF0) == 0x30 || face_is_fixed(lf->lfFaceName);
    f.height = lf->lfHeight;              /* TrueType: the exact size (font.c) */
    f.weight = lf->lfWeight > 0 ? lf->lfWeight : 0;
    wstrcpyn(f.face, lf->lfFaceName, 32);
    f.tt = NULL; f.gen = 0;
    o->font.f = f;
    return h;
}
/* bitmaps: 32 bits per pixel inside */
static HBITMAP make_bitmap(int w, int h, u8 *ubits, int topdown)
{
    if (w <= 0 || h <= 0 || (long long)w * h > 64ll * 1024 * 1024) return NULL;
    gobj *o;
    HBITMAP hb = gnew(OBJ_BITMAP, &o);
    if (!hb) return NULL;
    size_t sz = (size_t)w * (size_t)h * 4;
    u8 *bits = ubits;
    if (!bits) {
        bits = kg_zalloc(sz);
        if (!bits) { obj_free(hb); return NULL; }
    }
    o->bmp.bits = bits; o->bmp.user_bits = ubits != NULL; o->bmp.bpp = 32;
    o->bmp.s.w = w; o->bmp.s.h = h;
    if (topdown) { o->bmp.s.px = (u32 *)bits; o->bmp.s.stride = w; }
    else { o->bmp.s.px = (u32 *)bits + (size_t)(h - 1) * w; o->bmp.s.stride = -w; }
    return hb;
}

static HBITMAP CreateCompatibleBitmap(HDC h, int w, int ht)
{
    HBITMAP hb = make_bitmap(w ? w : 1, ht ? ht : 1, NULL, 1);
    dcs *d = dc_of(h);
    gobj *b = gget(hb, OBJ_BITMAP), *sel = d && d->kind == 1 ? gget(d->bmp, OBJ_BITMAP) : NULL;
    if (b && sel && sel->bmp.bpp == 1) b->bmp.bpp = 1;     /* compatible with a memory DC: with the bitmap in it */
    return hb;
}
static HBITMAP CreateBitmap(int w, int h, UINT planes, UINT bpp, const void *bits)
{
    HBITMAP b = make_bitmap(w, h, NULL, 1);
    gobj *o = gget(b, OBJ_BITMAP);
    if (!o) return NULL;
    bpp *= planes ? planes : 1;
    if (bpp == 1) o->bmp.bpp = 1;
    if (!bits || (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32)) return b;
    const size_t stride = ((size_t)w * bpp + 15) / 16 * 2;
    if (!UOK(bits, stride * (size_t)h, 0)) { obj_free(b); return NULL; }
    static const u32 bw[2] = { 0, 0xFFFFFF }, m565[3] = { 0xF800, 0x7E0, 0x1F };
    u32 gray[256];
    for (int i = 0; i < 256; i++) gray[i] = bpp == 4 ? (u32)(i & 15) * 0x111111 : (u32)i * 0x010101;
    for (int y = 0; y < h; y++) dib_row_in((const u8 *)bits + (size_t)y * stride, &SPX(&o->bmp.s, 0, y), 0, w, (int)bpp, bpp == 1 ? bw : gray, m565);
    return b;
}

/* A DIB section: its pixels live in the program's memory (user mode allocated them); the kernel touches them only during
 * that program's own system calls. bi: a checked copy of the header, the masks and the colours. */
static HBITMAP dib_section(const BITMAPINFO *bi, u8 *ubits)
{
    const BITMAPINFOHEADER *bh = &bi->bmiHeader;
    const int w = bh->biWidth, ht = bh->biHeight < 0 ? -bh->biHeight : bh->biHeight, bpp = bh->biBitCount;
    if (w <= 0 || ht <= 0 || (long long)w * ht > 64ll * 1024 * 1024) return NULL;
    const size_t stride = ((size_t)w * (size_t)bpp + 31) / 32 * 4;
    if (!UOK(ubits, stride * (size_t)ht, 1)) return NULL;
    HBITMAP b = make_bitmap(w, ht, bpp == 32 ? ubits : NULL, bpp == 32 ? bh->biHeight < 0 : 1);
    gobj *o = gget(b, OBJ_BITMAP);
    if (!o) return NULL;
    o->bmp.dib = 1; o->bmp.bpp = bpp;
    if (bpp == 32) return b;
    dibmem *d = o->bmp.dm = kg_zalloc(sizeof *d);
    if (!d) { obj_free(b); return NULL; }
    d->bits = ubits; d->bpp = bpp; d->stride = (int)stride; d->topdown = bh->biHeight < 0;
    if (bh->biCompression == 3) memcpy(d->mask, bi->bmiColors, 12);
    if (bpp <= 8) for (int i = 0, n = bh->biClrUsed ? (int)bh->biClrUsed : 1 << bpp; i < n && i < 256; i++) d->pal[i] = (u32)bi->bmiColors[i].r << 16 | (u32)bi->bmiColors[i].g << 8 | bi->bmiColors[i].b;
    return b;
}

static BOOL DeleteObject(HGDIOBJ h)
{
    gobj *o = gget(h, 0);
    if (!o || o->stock) return o != NULL;
    if (o->type == OBJ_DC || o->type == OBJ_MEMDC) return FALSE;
    if (o->type == OBJ_BITMAP && o->bmp.sel) return FALSE;      /* still selected */
    obj_free(h);
    return TRUE;
}

static int SelectClipRgn(HDC hdc, HRGN rgn);
static HGDIOBJ SelectObject(HDC hdc, HGDIOBJ h)
{
    dcs *d = dc_of(hdc);
    gobj *o = gget(h, 0);
    if (!d || !o) return NULL;
    HGDIOBJ old = NULL;
    switch (o->type) {
    case OBJ_PEN: old = d->pen; d->pen = h; break;
    case OBJ_BRUSH: old = d->brush; d->brush = h; break;
    case OBJ_FONT: old = d->font; d->font = h; break;
    case OBJ_BITMAP: {
        if (d->kind != 1) return NULL;
        if (o->bmp.sel && o->bmp.sel != hdc) return NULL;
        old = d->bmp;
        gobj *ob = gget(old, OBJ_BITMAP);
        if (ob) ob->bmp.sel = NULL;
        d->bmp = h; o->bmp.sel = hdc;
        break;
    }
    case OBJ_REGION: return (HGDIOBJ)(ULONG_PTR)SelectClipRgn(hdc, h);
    default: return NULL;
    }
    return old;
}

static HGDIOBJ GetCurrentObject(HDC hdc, UINT type)
{
    dcs *d = dc_of(hdc);
    if (!d) return NULL;
    switch (type) { case 1: return d->pen; case 2: return d->brush; case 5: return stock[15]; case 6: return d->font; case 7: return d->bmp; }
    return NULL;
}

static DWORD GetObjectType(HGDIOBJ h) { gobj *o = gget(h, 0); return o ? o->type : 0; }

static int GetObjectW(HGDIOBJ h, int size, void *out)
{
    gobj *o = gget(h, 0);
    if (!o) return 0;
    switch (o->type) {
    case OBJ_BITMAP: {
        struct { BITMAP b; BITMAPINFOHEADER h; u32 mask[3]; HANDLE sec; DWORD off; } d;       /* DIBSECTION */
        _Static_assert(sizeof d == 104, "DIBSECTION");
        memset(&d, 0, sizeof d);
        const int bpp = o->bmp.bpp, w = o->bmp.s.w, dw = (int)(((size_t)w * (size_t)bpp + 31) / 32 * 4);
        d.b.bmWidth = w; d.b.bmHeight = o->bmp.s.h; d.b.bmWidthBytes = o->bmp.dib ? dw : (w * bpp + 15) / 16 * 2; d.b.bmPlanes = 1; d.b.bmBitsPixel = (WORD)bpp;
        if (o->bmp.dib) d.b.bmBits = o->bmp.dm ? o->bmp.dm->bits : o->bmp.bits;
        d.h.biSize = 40; d.h.biWidth = w; d.h.biHeight = o->bmp.s.h; d.h.biPlanes = 1; d.h.biBitCount = (WORD)bpp; d.h.biSizeImage = (DWORD)(dw * o->bmp.s.h);
        if (o->bmp.dm && o->bmp.dm->mask[1]) { d.h.biCompression = 3; memcpy(d.mask, o->bmp.dm->mask, 12); }
        if (o->bmp.dib && (o->bmp.dm ? o->bmp.dm->topdown : o->bmp.s.stride > 0)) d.h.biHeight = -d.h.biHeight;
        if (!out) return sizeof d.b;
        int n = size >= (int)sizeof d && o->bmp.dib ? (int)sizeof d : size < (int)sizeof d.b ? size : (int)sizeof d.b;
        if (n < (int)sizeof d.b) return 0;
        memcpy(out, &d, (size_t)n);
        return n;
    }
    case OBJ_FONT: {
        if (!out) return sizeof(LOGFONTW);
        int n = size < (int)sizeof(LOGFONTW) ? size : (int)sizeof(LOGFONTW);
        memcpy(out, &o->font.lf, (size_t)n);
        return n;
    }
    case OBJ_PEN: {
        LOGPEN lp = { (UINT)o->pen.style, { o->pen.width, 0 }, px2cref(o->pen.color) };
        if (!out) return sizeof lp;
        memcpy(out, &lp, (size_t)(size < (int)sizeof lp ? size : (int)sizeof lp));
        return sizeof lp;
    }
    case OBJ_BRUSH: {
        LOGBRUSH lb = { (UINT)(o->brush.style == 9 ? 0 : o->brush.style), px2cref(o->brush.color), (ULONG_PTR)o->brush.hatch };
        if (!out) return sizeof lb;
        memcpy(out, &lb, (size_t)(size < (int)sizeof lb ? size : (int)sizeof lb));
        return sizeof lb;
    }
    case OBJ_PALETTE: { u16 n = 20; if (out && size >= 2) memcpy(out, &n, 2); return 2; }
    }
    return 0;
}
/* ==== clipping ============================================================ */
static HRGN CreateRectRgn(int l, int t, int r, int b)
{
    gobj *o;
    HRGN h = gnew(OBJ_REGION, &o);
    if (h && rgn_rect(&o->rgn, mkrect(rmin(l, r), rmin(t, b), rmax(l, r), rmax(t, b)))) { obj_free(h); return NULL; }
    return h;
}
static int SelectClipRgn(HDC hdc, HRGN rgn)
{
    dcs *d = dc_of(hdc);
    if (!d) return 0;
    if (!rgn) { rgn_free(&d->clip); d->has_clip = 0; return 2; }
    rgn_t *r = rgn_of(rgn);
    if (!r || rgn_copy(&d->clip, r)) return 0;
    d->has_clip = 1;
    return rgn_type(r);
}
static int clip_rect(HDC hdc, rect_t r, int op)            /* logical coordinates */
{
    dcs *d = dc_of(hdc);
    if (!d) return 0;
    r = rc_dev(d, r.l, r.t, r.r, r.b, d->vpx, d->vpy);
    if (!d->has_clip) { if (rgn_rect(&d->clip, mkrect(-0x3FFFFFF, -0x3FFFFFF, 0x3FFFFFF, 0x3FFFFFF))) return 0; d->has_clip = 1; }
    if (rgn_op_rect(&d->clip, &d->clip, r, op)) return 0;
    return rgn_type(&d->clip);
}
static int ExtSelectClipRgn(HDC hdc, HRGN rgn, int mode)
{
    dcs *d = dc_of(hdc);
    if (!d) return 0;
    if (mode == RGN_COPY_) return SelectClipRgn(hdc, rgn);
    rgn_t *r = rgn_of(rgn);
    if (!r || mode < 1 || mode > 5) return 0;
    if (!d->has_clip) { if (rgn_rect(&d->clip, mkrect(-0x3FFFFFF, -0x3FFFFFF, 0x3FFFFFF, 0x3FFFFFF))) return 0; d->has_clip = 1; }
    if (rgn_op(&d->clip, &d->clip, r, mode)) return 0;
    return rgn_type(&d->clip);
}
static int GetClipBox(HDC hdc, RECT *out)
{
    dcs *d = dc_of(hdc);
    surf_t *s; rect_t clip; int ox, oy;
    if (!resolve(d, &s, &clip, &ox, &oy)) { memset(out, 0, sizeof *out); return d ? 1 : 0; }
    if (!vn) { memset(out, 0, sizeof *out); return 1; }
    *(rect_t *)out = rc_log(d, r_off(clip, d->vpx - ox, d->vpy - oy));
    return vn > 1 ? 3 : 2;
}

/* ==== DC attributes ====================================================== */
static int GetDeviceCaps(HDC h, int i)
{
    const fb_info_t *fb = fb_get();
    int W = g_scr_w ? g_scr_w : fb ? (int)fb->width : 1024, H = g_scr_h ? g_scr_h : fb ? (int)fb->height : 768;
    dcs *d = dc_of(h);
    switch (i) {
    case 0: return 0x4001;           /* DRIVERVERSION */
    case 2: return 1;                /* TECHNOLOGY: DT_RASDISPLAY */
    case 4: return W * 254 / 960;    /* HORZSIZE (mm at 96 dpi) */
    case 6: return H * 254 / 960;
    case 8: return W;                /* HORZRES */
    case 10: return H;               /* VERTRES */
    case 12: { gobj *b = d && d->kind == 1 ? gget(d->bmp, OBJ_BITMAP) : NULL; return b && b->bmp.bpp == 1 ? 1 : 32; }              /* BITSPIXEL */
    case 14: return 1;               /* PLANES */
    case 16: case 18: return -1;     /* NUMBRUSHES, NUMPENS */
    case 24: return -1;              /* NUMCOLORS */
    case 28: return 0x1FF; case 30: return 0xFE; case 32: return 0xFF; case 34: return 0x7807;       /* CURVECAPS, LINECAPS, POLYGONALCAPS, TEXTCAPS */
    case 36: return 1;               /* CLIPCAPS: CP_RECTANGLE */
    case 38: return 0x7E99;          /* RASTERCAPS: bitblt, stretchblt, DIBs... */
    case 40: case 42: return 36; case 44: return 51;                             /* ASPECTX, ASPECTY, ASPECTXY */
    case 88: case 90: return 96;     /* LOGPIXELSX/Y */
    case 116: return 60;             /* VREFRESH */
    case 117: return H; case 118: return W;                                      /* DESKTOPVERTRES, DESKTOPHORZRES */
    case 120: return 0x31;           /* SHADEBLENDCAPS: constant and pixel alpha, gradient rectangles */
    }
    return 0;
}

/* ==== drawing ============================================================ */
#define DIB_INFO_MAX (40 + 256 * 4)
#define DC_PREP(hdc) \
    dcs *d = dc_of(hdc); surf_t *s; rect_t clip; int ox, oy; \
    if (!resolve(d, &s, &clip, &ox, &oy)) return 0;

static int pen_info(dcs *d, u32 *c, int *w)
{
    gobj *p = gget(d->pen, OBJ_PEN);
    if (!p || p->pen.style == 5) return 0;
    *c = p->pen.style == 9 ? d->dcpen : p->pen.color;
    *w = rmax(1, dc_len(d, p->pen.width));
    return 1;
}
/* a brush as it is drawn: a colour, or a tile */
typedef struct { u32 c; int rop; const gobj *o; u32 text, bk; int opaque, x0, y0; } paint_t;
static int brush_info(dcs *d, HBRUSH b, paint_t *p, int ox, int oy)
{
    gobj *o = gget(brush_handle(b), OBJ_BRUSH);
    if (!o || o->brush.style == 1) return 0;
    p->c = o->brush.style == 9 ? d->dcbrush : o->brush.color;
    p->rop = 13;
    p->o = o->brush.style == 2 || o->brush.style == 3 ? o : NULL;
    p->text = d->text; p->bk = d->bk; p->opaque = d->bkmode == 2;
    p->x0 = ox - d->vpx + d->borgx; p->y0 = oy - d->vpy + d->borgy;
    return 1;
}
static int brush_px(const paint_t *p, int x, int y, u32 *c)          /* 0: nothing here (between the lines of a hatch) */
{
    if (!p->o) { *c = p->c; return 1; }
    x -= p->x0; y -= p->y0;
    if (p->o->brush.style == 3) {
        const surf_t *t = &p->o->brush.pat;
        x %= t->w; y %= t->h;
        if (x < 0) x += t->w;
        if (y < 0) y += t->h;
        *c = SPX(t, x, y) & 0xFFFFFF;
        if (p->o->brush.mono) *c = *c ? p->bk : p->text;
        return 1;
    }
    const int u = x & 7, v = y & 7, h = p->o->brush.hatch;    /* HS_HORIZONTAL, VERTICAL, FDIAGONAL, BDIAGONAL, CROSS, DIAGCROSS */
    if ((h == 0 && v == 4) || (h == 1 && u == 4) || (h == 4 && (u == 4 || v == 4)) || ((h == 2 || h == 5) && u == v) || ((h == 3 || h == 5) && u + v == 7)) { *c = p->c; return 1; }
    *c = p->bk;
    return p->opaque;
}
static u32 rop2(int op, u32 p, u32 d)
{
    switch (op) {
    case 1: return 0; case 2: return ~(p | d) & 0xFFFFFF; case 3: return ~p & d & 0xFFFFFF; case 4: return ~p & 0xFFFFFF; case 5: return p & ~d & 0xFFFFFF;
    case 6: return ~d & 0xFFFFFF; case 7: return p ^ d; case 8: return ~(p & d) & 0xFFFFFF; case 9: return p & d; case 10: return ~(p ^ d) & 0xFFFFFF;
    case 11: return d; case 12: return (~p | d) & 0xFFFFFF; case 14: return (p | ~d) & 0xFFFFFF; case 15: return p | d; case 16: return 0xFFFFFF;
    }
    return p;
}
static void c_paint(surf_t *s, rect_t clip, rect_t r, const paint_t *p)
{
    if (!p->o && p->rop == 13) { c_fill(s, clip, r, p->c); return; }
    EACH(clip, q) {
        const rect_t a = r_and(q, r);
        for (int y = a.t; y < a.b; y++) for (int x = a.l; x < a.r; x++) { u32 c; if (brush_px(p, x, y, &c)) SPX(s, x, y) = p->rop == 13 ? c : rop2(p->rop, c, SPX(s, x, y) & 0xFFFFFF); }
    }
}

static int FillRect(HDC hdc, const RECT *r, HBRUSH b)
{
    DC_PREP(hdc);
    paint_t p;
    if (!brush_info(d, b, &p, ox, oy)) return gget(brush_handle(b), OBJ_BRUSH) != NULL;
    rect_t a = rc_dev(d, r->left, r->top, r->right, r->bottom, ox, oy);
    c_paint(s, clip, a, &p);
    touched(d, a, clip);
    return 1;
}

static int FrameRect(HDC hdc, const RECT *r, HBRUSH b)
{
    DC_PREP(hdc);
    paint_t p;
    if (!brush_info(d, b, &p, ox, oy)) return 0;
    rect_t a = rc_dev(d, r->left, r->top, r->right, r->bottom, ox, oy);
    if (a.r <= a.l || a.b <= a.t) return 0;
    c_paint(s, clip, mkrect(a.l, a.t, a.r, a.t + 1), &p); c_paint(s, clip, mkrect(a.l, a.b - 1, a.r, a.b), &p);
    c_paint(s, clip, mkrect(a.l, a.t, a.l + 1, a.b), &p); c_paint(s, clip, mkrect(a.r - 1, a.t, a.r, a.b), &p);
    touched(d, a, clip);
    return 1;
}

static BOOL InvertRect(HDC hdc, const RECT *r)
{
    DC_PREP(hdc);
    rect_t a = rc_dev(d, r->left, r->top, r->right, r->bottom, ox, oy);
    EACH(clip, q) {
        const rect_t k = r_and(q, a);
        for (int y = k.t; y < k.b; y++) for (int x = k.l; x < k.r; x++) SPX(s, x, y) ^= 0xFFFFFF;
    }
    touched(d, a, clip);
    return TRUE;
}

static BOOL DrawFocusRect(HDC hdc, const RECT *r)
{
    DC_PREP(hdc);
    rect_t a = rc_dev(d, r->left, r->top, r->right, r->bottom, ox, oy);
    EACH(clip, c) {
        for (int x = a.l; x < a.r; x += 2) {
            if (x >= c.l && x < c.r && a.t >= c.t && a.t < c.b) SPX(s, x, a.t) ^= 0xFFFFFF;
            if (x >= c.l && x < c.r && a.b - 1 >= c.t && a.b - 1 < c.b) SPX(s, x, a.b - 1) ^= 0xFFFFFF;
        }
        for (int y = a.t + 2; y < a.b - 1; y += 2) {
            if (y >= c.t && y < c.b && a.l >= c.l && a.l < c.r) SPX(s, a.l, y) ^= 0xFFFFFF;
            if (y >= c.t && y < c.b && a.r - 1 >= c.l && a.r - 1 < c.r) SPX(s, a.r - 1, y) ^= 0xFFFFFF;
        }
    }
    touched(d, a, clip);
    return TRUE;
}

/* DrawEdge: flat Windows 11 style, a light and a dark line */
static BOOL DrawEdge(HDC hdc, RECT *r, UINT edge, UINT flags)
{
    DC_PREP(hdc);
    rect_t a = rc_dev(d, r->left, r->top, r->right, r->bottom, ox, oy);
    int sunken = (edge & 0xA) != 0;
    u32 lt = sunken ? 0xA0948A : 0xFFFFFF, rb = sunken ? 0xFFFFFF : 0xA0948A;
    if (flags & 0x800) c_fill(s, clip, a, TH_FACE);                               /* BF_MIDDLE */
    if (flags & 1) c_fill(s, clip, mkrect(a.l, a.t, a.l + 1, a.b), lt);
    if (flags & 2) c_fill(s, clip, mkrect(a.l, a.t, a.r, a.t + 1), lt);
    if (flags & 4) c_fill(s, clip, mkrect(a.r - 1, a.t, a.r, a.b), rb);
    if (flags & 8) c_fill(s, clip, mkrect(a.l, a.b - 1, a.r, a.b), rb);
    if (flags & 0x2000) { r->left++; r->top++; r->right--; r->bottom--; }    /* BF_ADJUST */
    touched(d, a, clip);
    return TRUE;
}

/* the patterns of PS_DASH, PS_DOT, PS_DASHDOT, PS_DASHDOTDOT, PS_ALTERNATE: pixels on, off, on, off... */
static const u8 dashes[5][8] = { { 18, 6 }, { 3, 3 }, { 9, 6, 3, 6 }, { 9, 3, 3, 3, 3, 3 }, { 1, 1 } };

static void line_px(dcs *d, surf_t *s, rect_t clip, int x0, int y0, int x1, int y1)
{
    u32 c; int w;
    if (!pen_info(d, &c, &w)) return;
    const int st = gget(d->pen, OBJ_PEN)->pen.style, dash = w == 1 && st >= 1 && st <= 4 ? st - 1 : w == 1 && st == 8 ? 4 : -1;
    if (d->rop2 != 13 || dash >= 0) {
        int dx = x1 - x0 > 0 ? x1 - x0 : x0 - x1, dy = y1 - y0 > 0 ? y1 - y0 : y0 - y1, n = dx > dy ? dx : dy, seg = 0, left = dash >= 0 ? dashes[dash][0] : 0;
        for (int i = 0; i < n; i++) {
            int x = x0 + (int)((long long)(x1 - x0) * i / n), y = y0 + (int)((long long)(y1 - y0) * i / n);
            u32 px = c;
            int on = 1;
            if (dash >= 0) {
                on = !(seg & 1);
                if (!--left) { seg = seg < 7 && dashes[dash][seg + 1] ? seg + 1 : 0; left = dashes[dash][seg]; }
                if (!on) { if (d->bkmode != 2 || st == 8) continue; px = d->bk; }
            }
            for (int k = 0; k < w * w; k++) {
                const int xx = x - w / 2 + k % w, yy = y - w / 2 + k / w;
                if (w > 1 && i && xx != x - w / 2 && xx != x - w / 2 + w - 1 && yy != y - w / 2 && yy != y - w / 2 + w - 1) continue;
                if (vis_has(xx, yy)) SPX(s, xx, yy) = rop2(d->rop2, px, SPX(s, xx, yy) & 0xFFFFFF);
            }
        }
    } else c_line(s, clip, x0, y0, x1, y1, c, w);
    int hw = w / 2 + 1;
    touched(d, mkrect(rmin(x0, x1) - hw, rmin(y0, y1) - hw, rmax(x0, x1) + hw + 1, rmax(y0, y1) + hw + 1), clip);
}
static void line_log(dcs *d, surf_t *s, rect_t clip, int x0, int y0, int x1, int y1, int ox, int oy)
{
    pt_dev(d, &x0, &y0); pt_dev(d, &x1, &y1);
    line_px(d, s, clip, x0 + ox, y0 + oy, x1 + ox, y1 + oy);
}

static BOOL LineTo(HDC hdc, int x, int y)
{
    dcs *d = dc_of(hdc); surf_t *s; rect_t clip; int ox, oy;
    if (!d) return FALSE;
    if (resolve(d, &s, &clip, &ox, &oy)) line_log(d, s, clip, d->curx, d->cury, x, y, ox, oy);
    d->curx = x; d->cury = y;
    return TRUE;
}

static BOOL Polyline(HDC hdc, const POINT *p, int n)
{
    DC_PREP(hdc);
    for (int i = 1; i < n; i++) line_log(d, s, clip, p[i - 1].x, p[i - 1].y, p[i].x, p[i].y, ox, oy);
    return TRUE;
}
static BOOL PolylineTo(HDC hdc, const POINT *p, DWORD n)
{
    for (DWORD i = 0; i < n; i++) LineTo(hdc, p[i].x, p[i].y);
    return TRUE;
}

/* polygons: cnt figures with cnts[i] points each, filled together (alternate or winding), then outlined. p is changed */
static BOOL poly(HDC hdc, POINT *p, const int *cnts, int cnt)
{
    DC_PREP(hdc);
    int n = 0;
    for (int i = 0; i < cnt; i++) n += cnts[i];
    if (n < 2) return FALSE;
    int minx = 0x7FFFFFFF, maxx = -0x7FFFFFFF, miny = 0x7FFFFFFF, maxy = -0x7FFFFFFF;
    for (int i = 0; i < n; i++) {
        pt_dev(d, &p[i].x, &p[i].y);
        p[i].x += ox; p[i].y += oy;
        minx = rmin(minx, p[i].x); maxx = rmax(maxx, p[i].x); miny = rmin(miny, p[i].y); maxy = rmax(maxy, p[i].y);
    }
    paint_t bp;
    if (brush_info(d, d->brush, &bp, ox, oy)) {
        bp.rop = d->rop2;
        typedef struct { int x, w; } edge;
        edge *xs = kg_alloc((size_t)n * sizeof *xs);
        if (!xs) return FALSE;
        for (int y = rmax(miny, clip.t), ye = rmin(maxy, clip.b); y < ye; y++) {
            int k = 0;
            const float yy = (float)y + 0.5f;
            for (int f = 0, at = 0; f < cnt; at += cnts[f++])
                for (int i = 0; i < cnts[f]; i++) {
                    const POINT *a = &p[at + i], *b = &p[at + (i + 1) % cnts[f]];
                    const int dn = (float)a->y <= yy && (float)b->y > yy, up = (float)b->y <= yy && (float)a->y > yy;
                    if (dn || up) { edge e = { fround((float)a->x + (yy - (float)a->y) * (float)(b->x - a->x) / (float)(b->y - a->y)), dn ? 1 : -1 }; int j = k++; for (; j > 0 && xs[j - 1].x > e.x; j--) xs[j] = xs[j - 1]; xs[j] = e; }
                }
            for (int i = 0, wind = 0; i + 1 < k; i++) {
                wind += d->polyfill == 2 ? xs[i].w : 1;
                if (d->polyfill == 2 ? wind : wind & 1) c_paint(s, clip, mkrect(xs[i].x, y, xs[i + 1].x, y + 1), &bp);
            }
        }
        kg_free(xs);
        touched(d, mkrect(minx, miny, maxx + 1, maxy + 1), clip);
    }
    for (int f = 0, at = 0; f < cnt; at += cnts[f++])
        for (int i = 0; i < cnts[f]; i++) { const POINT *a = &p[at + i], *b = &p[at + (i + 1) % cnts[f]]; line_px(d, s, clip, a->x, a->y, b->x, b->y); }
    return TRUE;
}

static BOOL Rectangle(HDC hdc, int l, int t, int r, int b)
{
    DC_PREP(hdc);
    rect_t a = rc_dev(d, l, t, r, b, ox, oy);
    paint_t bp; u32 pc; int pw;
    int pen = pen_info(d, &pc, &pw);
    if (brush_info(d, d->brush, &bp, ox, oy)) { bp.rop = d->rop2; c_paint(s, clip, pen ? mkrect(a.l + 1, a.t + 1, a.r - 1, a.b - 1) : a, &bp); }
    if (pen && (d->rop2 != 13 || (pw == 1 && gget(d->pen, OBJ_PEN)->pen.style % 9 != 0 && gget(d->pen, OBJ_PEN)->pen.style != 6))) {
        line_px(d, s, clip, a.l, a.t, a.r - 1, a.t); line_px(d, s, clip, a.r - 1, a.t, a.r - 1, a.b - 1);
        line_px(d, s, clip, a.r - 1, a.b - 1, a.l, a.b - 1); line_px(d, s, clip, a.l, a.b - 1, a.l, a.t);
    } else if (pen) for (int i = 0; i < pw && a.r - a.l > 2 * i && a.b - a.t > 2 * i; i++) c_frame(s, clip, mkrect(a.l + i, a.t + i, a.r - i, a.b - i), pc);
    touched(d, a, clip);
    return TRUE;
}

static BOOL RoundRect(HDC hdc, int l, int t, int r, int b, int w, int h)
{
    DC_PREP(hdc);
    (void)h;
    rect_t a = rc_dev(d, l, t, r, b, ox, oy);
    w = dc_len(d, w);
    paint_t bp; u32 pc; int pw;
    if (brush_info(d, d->brush, &bp, ox, oy)) {
        if (!bp.o) EACH(clip, q) g_fill_round(s, q, a, w / 2, bp.c);
        else for (int y = a.t; y < a.b; y++) {                 /* a pattern: line by line */
            const float rad = (float)w / 2, k = y < a.t + w / 2 ? (float)(a.t + w / 2 - y) - 0.5f : y >= a.b - w / 2 ? (float)(y - (a.b - w / 2)) + 0.5f : 0, in = k > 0 && k < rad ? rad - __builtin_sqrtf(rad * rad - k * k) : k >= rad ? rad : 0;
            c_paint(s, clip, mkrect(a.l + fround(in), y, a.r - fround(in), y + 1), &bp);
        }
    }
    if (pen_info(d, &pc, &pw)) for (int i = 0; i < pw && a.r - a.l > 2 * i && a.b - a.t > 2 * i; i++) EACH(clip, q) g_frame_round(s, q, mkrect(a.l + i, a.t + i, a.r - i, a.b - i), rmax(0, w / 2 - i), pc);
    touched(d, a, clip);
    return TRUE;
}

static BOOL Ellipse(HDC hdc, int l, int t, int r, int b)
{
    DC_PREP(hdc);
    rect_t a = rc_dev(d, l, t, r, b, ox, oy);
    paint_t bp; u32 pc = 0; int pw = 1;
    int fill = brush_info(d, d->brush, &bp, ox, oy), pen = pen_info(d, &pc, &pw);
    if (fill && bp.o) {                                     /* a pattern: line by line */
        const float rx = (float)(a.r - a.l) / 2, ry = (float)(a.b - a.t) / 2;
        for (int y = a.t; y < a.b && rx > 0 && ry > 0; y++) {
            const float v = ((float)y + 0.5f - (float)a.t - ry) / ry, h = v * v < 1 ? rx * __builtin_sqrtf(1 - v * v) : 0;
            c_paint(s, clip, mkrect(fround((float)a.l + rx - h), y, fround((float)a.l + rx + h), y + 1), &bp);
        }
        fill = 0;
    }
    EACH(clip, q) g_ellipse(s, q, a, fill, bp.c, pen, pc, pw);
    touched(d, a, clip);
    return TRUE;
}

static COLORREF SetPixel(HDC hdc, int x, int y, COLORREF c)
{
    dcs *d = dc_of(hdc); surf_t *s; rect_t clip; int ox, oy;
    if (!resolve(d, &s, &clip, &ox, &oy)) return (COLORREF)-1;
    pt_dev(d, &x, &y);
    x += ox; y += oy;
    if (!vis_has(x, y)) return (COLORREF)-1;
    SPX(s, x, y) = cref2px(c);
    touched(d, mkrect(x, y, x + 1, y + 1), clip);
    return c & 0xFFFFFF;
}
static COLORREF GetPixel(HDC hdc, int x, int y)
{
    dcs *d = dc_of(hdc); surf_t *s; rect_t clip; int ox, oy;
    if (!resolve_src(d, &s, &clip, &ox, &oy)) return 0xFFFFFFFF;
    pt_dev(d, &x, &y);
    x += ox; y += oy;
    if (x < 0 || y < 0 || x >= s->w || y >= s->h) return 0xFFFFFFFF;
    return px2cref(SPX(s, x, y));
}

/* raster operations on one pixel: s = source, p = pattern (brush), d = destination. The third byte of the code is the
 * truth table: bit (p << 2 | s << 1 | d) */
static u32 rop3(DWORD rop, u32 s, u32 p, u32 d)
{
    const u32 t = rop >> 16 & 0xFF;
    u32 r = 0;
    if (t == 0xCC) return s;
    for (int i = 0; i < 8; i++) if (t >> i & 1) r |= (i & 4 ? p : ~p) & (i & 2 ? s : ~s) & (i & 1 ? d : ~d);
    return r & 0xFFFFFF;
}
static int rop_uses_src(DWORD rop) { return ((rop >> 2 ^ rop) & 0x330000) != 0; }
static int rop_uses_pat(DWORD rop) { return ((rop >> 4 ^ rop) & 0x0F0000) != 0; }

static BOOL PatBlt(HDC hdc, int x, int y, int w, int h, DWORD rop)
{
    DC_PREP(hdc);
    rect_t a = rc_dev(d, x, y, x + w, y + h, ox, oy);
    if (a.l > a.r) a = mkrect(a.r + 1, a.t, a.l + 1, a.b);
    if (a.t > a.b) a = mkrect(a.l, a.b + 1, a.r, a.t + 1);
    paint_t p = { 0, 13, NULL, 0, 0, 1, 0, 0 };
    if (rop_uses_pat(rop) && !brush_info(d, d->brush, &p, ox, oy)) return TRUE;
    if (rop >> 16 == 0xF0) c_paint(s, clip, a, &p);
    else EACH(clip, q) {
        const rect_t k = r_and(q, a);
        for (int yy = k.t; yy < k.b; yy++) for (int xx = k.l; xx < k.r; xx++) { u32 c = 0; if (brush_px(&p, xx, yy, &c)) SPX(s, xx, yy) = rop3(rop, 0, c, SPX(s, xx, yy)); }
    }
    touched(d, a, clip);
    return TRUE;
}

/* what a blit does with the pixels (blt_args) */
typedef struct { int how; DWORD rop; const surf_t *mask; int mx, my; u32 key; paint_t p; } bop;
enum { B_ROP, B_ALPHA, B_MASK, B_KEY };

static void blit_rect(surf_t *ds, rect_t a, int dx, int dy, const surf_t *ss, int sx, int sy, const bop *b, int up)
{
    const int n = a.r - a.l;
    for (int k = 0; k < a.b - a.t; k++) {
        const int y = up ? a.b - 1 - k : a.t + k;
        const u32 *sp = ss ? &SPX(ss, a.l - dx + sx, y - dy + sy) : NULL;
        u32 *dp = &SPX(ds, a.l, y);
        if (b->how == B_ROP && b->rop >> 16 == 0xCC) { memmove(dp, sp, (size_t)n * 4); continue; }
        if (b->how == B_ALPHA) {                           /* BLENDFUNCTION: rop = op | flags << 8 | constant alpha << 16 | AC_SRC_ALPHA << 24 */
            const u32 ca = b->rop >> 16 & 255;
            const int pa = (int)(b->rop >> 24) & 1;
            for (int i = 0; i < n; i++) {
                u32 c = sp[i], a8 = pa ? (c >> 24) * ca / 255 : ca;
                if (!a8 && (!pa || !(c & 0xFFFFFF))) continue;
                const u32 q = dp[i], inv = 255 - a8;
                u32 o = 0;
                for (int sh = 0; sh < 32; sh += 8) {       /* a source with its own alpha is premultiplied */
                    u32 v = sh == 24 ? a8 * 255 + (q >> 24) * inv : (c >> sh & 255) * (pa ? ca : a8) + (q >> sh & 255) * inv;
                    v = (v + 127) / 255;
                    o |= (v > 255 ? 255 : v) << sh;
                }
                dp[i] = o;
            }
            continue;
        }
        for (int i = 0; i < n; i++) {
            DWORD rop = b->rop;
            if (b->how == B_KEY) { if ((sp[i] & 0xFFFFFF) == b->key) continue; dp[i] = sp[i]; continue; }
            if (b->how == B_MASK) {
                const int mx = a.l + i - dx + b->mx, my = y - dy + b->my;
                if (mx < 0 || my < 0 || mx >= b->mask->w || my >= b->mask->h || !(SPX(b->mask, mx, my) & 0xFFFFFF)) rop = rop >> 8 & 0xFF0000;     /* MAKEROP4: the background operation */
                if (rop >> 16 == 0xAA) continue;
            }
            u32 pat = 0;
            if (rop_uses_pat(rop) && !brush_px(&b->p, a.l + i, y, &pat)) continue;
            dp[i] = rop3(rop, sp ? sp[i] & 0xFFFFFF : 0, pat, dp[i] & 0xFFFFFF) | (rop >> 16 == 0xCC ? sp[i] & 0xFF000000u : 0);
        }
    }
}

/* all blits. dr: the destination on ds (w, h > 0), sr: the source on ss, of any size (negative = mirrored) */
static BOOL blit(dcs *dd, surf_t *ds, rect_t clip, rect_t dr, dcs *sd, const surf_t *ss, rect_t sr, bop *b)
{
    surf_t t = { NULL, 0, 0, 0 };
    const int w = dr.r - dr.l, h = dr.b - dr.t;
    if (r_empty(&dr) || !vn) return TRUE;
    gobj *sb = sd && sd->kind == 1 ? gget(sd->bmp, OBJ_BITMAP) : NULL, *db = dd->kind == 1 ? gget(dd->bmp, OBJ_BITMAP) : NULL;
    const int smono = sb && sb->bmp.bpp == 1 && !sb->bmp.dib, dmono = db && db->bmp.bpp == 1 && !db->bmp.dib;
    if (ss) {
        const int same = sr.r - sr.l == w && sr.b - sr.t == h, conv = smono != dmono && b->how != B_MASK;
        rect_t a = r_and(dr, clip);
        if (r_empty(&a)) return TRUE;
        if (!same && !conv && b->how == B_ROP && b->rop >> 16 == 0xCC && ss->px != ds->px) {
            EACH(clip, q) g_stretch(ds, q, dr, ss, sr);
            touched(dd, dr, clip);
            return TRUE;
        }
        if (!same || conv || (ss->px == ds->px && vn > 1)) {      /* through a picture of what is visible of the destination */
            t.w = t.stride = a.r - a.l; t.h = a.b - a.t;
            t.px = kg_zalloc((size_t)t.w * (size_t)t.h * 4);
            if (!t.px) return FALSE;
            g_stretch(&t, mkrect(0, 0, t.w, t.h), r_off(dr, -a.l, -a.t), ss, sr);
            if (conv) for (size_t i = 0, n = (size_t)t.w * (size_t)t.h; i < n; i++)
                t.px[i] = smono ? t.px[i] & 0xFFFFFF ? dd->bk : dd->text : (t.px[i] & 0xFFFFFF) == sd->bk ? 0xFFFFFF : 0;
            ss = &t;
            sr = r_off(mkrect(0, 0, w, h), dr.l - a.l, dr.t - a.t);
        }
        clip = r_and(clip, mkrect(dr.l - sr.l, dr.t - sr.t, dr.l - sr.l + ss->w, dr.t - sr.t + ss->h));      /* only what the source has */
    }
    EACH(clip, q) {
        const rect_t a = r_and(q, dr);
        if (!r_empty(&a)) blit_rect(ds, a, dr.l, dr.t, ss, sr.l, sr.t, b, ss && ss->px == ds->px && sr.t < dr.t);
    }
    kg_free(t.px);
    touched(dd, dr, clip);
    return TRUE;
}

static BOOL do_blt(const blt_args *a)
{
    bop b = { B_ROP, a->rop & 0xFFFFFF, NULL, 0, 0, 0, { 0, 13, NULL, 0, 0, 1, 0, 0 } };
    if (a->stretch == BLT_ALPHA) { b.how = B_ALPHA; b.rop = a->rop; if (a->rop & 0xFF || a->w < 0 || a->h < 0 || a->sw < 0 || a->sh < 0) return FALSE; }
    if (a->stretch == BLT_KEY) { b.how = B_KEY; b.key = cref2px(a->rop); }
    if (b.how == B_ROP && a->stretch != BLT_MASK && !rop_uses_src(a->rop)) return PatBlt(a->dst, a->x, a->y, a->w, a->h, a->rop & 0xFFFFFF);
    dcs *sd = dc_of(a->src); surf_t *ss; rect_t sclip; int sox, soy;
    if (!resolve_src(sd, &ss, &sclip, &sox, &soy)) return FALSE;
    if (b.how == B_ALPHA && (a->sx < 0 || a->sy < 0) && sd->kind == 1) return FALSE;
    DC_PREP(a->dst);
    if (a->stretch == BLT_MASK) {
        gobj *m = gget(a->mask, OBJ_BITMAP);
        if (a->mask && (!m || m->bmp.bpp != 1)) return FALSE;
        if (m) { b.how = B_MASK; b.rop = a->rop; b.mask = &m->bmp.s; b.mx = a->mx; b.my = a->my; }
    }
    brush_info(d, d->brush, &b.p, ox, oy);
    int x0 = a->x, y0 = a->y, x1 = a->x + a->w, y1 = a->y + a->h, u0 = a->sx, v0 = a->sy, u1 = a->sx + (a->stretch == BLT_COPY || a->stretch == BLT_MASK ? a->w : a->sw), v1 = a->sy + (a->stretch == BLT_COPY || a->stretch == BLT_MASK ? a->h : a->sh);
    pt_dev(d, &x0, &y0); pt_dev(d, &x1, &y1); pt_dev(sd, &u0, &v0); pt_dev(sd, &u1, &v1);
    if (x1 < x0) { int k = x0; x0 = x1; x1 = k; k = u0; u0 = u1; u1 = k; if (!d->xf) { x0++; x1++; u0++; u1++; } }
    if (y1 < y0) { int k = y0; y0 = y1; y1 = k; k = v0; v0 = v1; v1 = k; if (!d->xf) { y0++; y1++; v0++; v1++; } }
    return blit(d, s, clip, mkrect(x0 + ox, y0 + oy, x1 + ox, y1 + oy), sd, ss, mkrect(u0 + sox, v0 + soy, u1 + sox, v1 + soy), &b);
}

/* GradientFill: a rectangle; a: x0, y0, x1, y1, then the 16-bit colours r, g, b of both ends, 1 = from top to bottom */
static BOOL grad_rect(HDC hdc, const int *a)
{
    DC_PREP(hdc);
    rect_t r = rc_dev(d, a[0], a[1], a[2], a[3], ox, oy);
    const int n = a[10] ? r.b - r.t : r.r - r.l, first = a[10] ? r.t : r.l;
    if (n <= 0) return TRUE;
    rect_t k = r_and(r, clip);
    for (int i = a[10] ? k.t : k.l; i < (a[10] ? k.b : k.r); i++) {
        u32 c = 0;
        for (int j = 0; j < 3; j++) c = c << 8 | (u32)(((long long)a[4 + j] * (n - (i - first)) + (long long)a[7 + j] * (i - first)) / n >> 8 & 255);
        c_fill(s, clip, a[10] ? mkrect(r.l, i, r.r, i + 1) : mkrect(i, r.t, i + 1, r.b), c);
    }
    touched(d, r, clip);
    return TRUE;
}

/* A DIB in program memory as a 32-bit surface (a converted copy if it is of another depth). lines: how many there are */
static int dib_surface(const void *bits, const BITMAPINFO *bi, int lines, surf_t *out, u32 **tmp)
{
    const BITMAPINFOHEADER *bh = &bi->bmiHeader;
    const int w = bh->biWidth, topdown = bh->biHeight < 0, bpp = bh->biBitCount;
    *tmp = NULL;
    if (w <= 0 || lines <= 0 || !bits) return 0;
    static const u32 none[3];
    const u32 *mask = bh->biCompression == 3 ? (const u32 *)bi->bmiColors : none;
    if (bpp == 32 && (!mask[1] || (mask[0] == 0xFF0000 && mask[1] == 0xFF00))) {
        out->w = w; out->h = lines;
        out->px = topdown ? (u32 *)bits : (u32 *)bits + (size_t)(lines - 1) * (size_t)w;
        out->stride = topdown ? w : -w;
        return 1;
    }
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) return 0;
    u32 pal[256], *t = kg_alloc((size_t)w * (size_t)lines * 4);
    if (!t) return 0;
    if (bpp <= 8) for (int i = 0; i < 1 << bpp; i++) pal[i] = (u32)bi->bmiColors[i].r << 16 | (u32)bi->bmiColors[i].g << 8 | bi->bmiColors[i].b;
    const size_t stride = ((size_t)w * (size_t)bpp + 31) / 32 * 4;
    for (int y = 0; y < lines; y++) dib_row_in((const u8 *)bits + (size_t)(topdown ? y : lines - 1 - y) * stride, t + (size_t)y * (size_t)w, 0, w, bpp, pal, mask);
    out->px = t; out->w = w; out->h = lines; out->stride = w;
    *tmp = t;
    return 1;
}

static int StretchDIBits(const dib_args *a, const BITMAPINFO *bi)
{
    DC_PREP(a->hdc);
    surf_t src; u32 *tmp;
    const int full = bi->bmiHeader.biHeight < 0 ? -bi->bmiHeader.biHeight : bi->bmiHeader.biHeight;
    if (!dib_surface(a->bits, bi, full, &src, &tmp)) return 0;
    int sy = a->sy, x0 = a->x, y0 = a->y, x1 = a->x + a->w, y1 = a->y + a->h, u0 = a->sx, u1 = a->sx + a->sw;
    if (bi->bmiHeader.biHeight > 0) sy = src.h - sy - a->sh;          /* bottom-up: y counts from the bottom */
    int v0 = sy, v1 = sy + a->sh;
    pt_dev(d, &x0, &y0); pt_dev(d, &x1, &y1);
    if (x1 < x0) { int k = x0; x0 = x1; x1 = k; k = u0; u0 = u1; u1 = k; }
    if (y1 < y0) { int k = y0; y0 = y1; y1 = k; k = v0; v0 = v1; v1 = k; }
    bop b = { B_ROP, a->rop ? a->rop : 0xCC0020, NULL, 0, 0, 0, { 0, 13, NULL, 0, 0, 1, 0, 0 } };
    brush_info(d, d->brush, &b.p, ox, oy);
    BOOL r = blit(d, s, clip, mkrect(x0 + ox, y0 + oy, x1 + ox, y1 + oy), NULL, &src, mkrect(u0, v0, u1, v1), &b);
    kg_free(tmp);
    return r ? full : 0;
}

static int SetDIBitsToDevice(const dib_args *a, const BITMAPINFO *bi)
{
    DC_PREP(a->hdc);
    surf_t src; u32 *tmp;
    const int full = bi->bmiHeader.biHeight < 0 ? -bi->bmiHeader.biHeight : bi->bmiHeader.biHeight;
    const int lines = rmin((int)a->lines, full);
    if (!dib_surface(a->bits, bi, lines, &src, &tmp)) return 0;
    /* the lines there are: scan lines start.. of the picture, counted from the bottom (or the top of a top-down one) */
    const int first = bi->bmiHeader.biHeight > 0 ? full - (int)a->start - lines : (int)a->start, sy = bi->bmiHeader.biHeight > 0 ? full - a->sy - a->h : a->sy;
    int x = a->x, y = a->y;
    pt_dev(d, &x, &y);
    bop b = { B_ROP, 0xCC0020, NULL, 0, 0, 0, { 0, 13, NULL, 0, 0, 1, 0, 0 } };
    blit(d, s, clip, mkrect(x + ox, y + oy, x + ox + a->w, y + oy + a->h), NULL, &src, r_off(mkrect(0, 0, a->w, a->h), a->sx, sy - first), &b);
    kg_free(tmp);
    return lines;
}

static const u32 vga16[16] = { 0, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080, 0x008080, 0xC0C0C0, 0x808080, 0xFF0000, 0x00FF00, 0xFFFF00, 0x0000FF, 0xFF00FF, 0x00FFFF, 0xFFFFFF };
/* bi: header and room for 256 colours; what the caller gets back */
static int GetDIBits(const dib_args *a, BITMAPINFO *bi)
{
    gobj *o = gget(a->bmp, OBJ_BITMAP);
    if (!o || (o->bmp.user_bits && o->pid != current_pid()) || !dib_in(o)) return 0;
    if (o->bmp.user_bits && !UOK(o->bmp.bits, (size_t)o->bmp.s.w * (size_t)o->bmp.s.h * 4, 0)) return 0;
    BITMAPINFOHEADER *bh = &bi->bmiHeader;
    const int w = o->bmp.s.w, h = o->bmp.s.h;
    if (!bh->biBitCount) {                                  /* only the header is asked for */
        const int bpp = o->bmp.bpp;
        bh->biWidth = w; bh->biHeight = h; bh->biPlanes = 1; bh->biBitCount = (WORD)bpp;
        bh->biCompression = 0; bh->biSizeImage = (DWORD)(((size_t)w * (size_t)bpp + 31) / 32 * 4 * (size_t)h); bh->biClrUsed = bh->biClrImportant = 0;
        return 1;
    }
    const int bpp = bh->biBitCount, topdown = bh->biHeight < 0;
    u32 pal[256];
    if (bpp <= 8) {
        const int n = 1 << bpp;
        for (int i = 0; i < n; i++) pal[i] = o->bmp.dm && o->bmp.dm->bpp == bpp ? o->bmp.dm->pal[i] : bpp == 1 ? i ? 0xFFFFFF : 0 : bpp == 4 ? vga16[i]
                                           : i < 216 ? (u32)(i / 36 * 51) << 16 | (u32)(i / 6 % 6 * 51) << 8 | (u32)(i % 6 * 51) : (u32)(i - 216) * 255 / 39 * 0x010101;
        for (int i = 0; i < n; i++) { RGBQUAD q = { (BYTE)pal[i], (BYTE)(pal[i] >> 8), (BYTE)(pal[i] >> 16), 0 }; bi->bmiColors[i] = q; }
        bh->biClrUsed = 0;
    }
    const size_t stride = ((size_t)bh->biWidth * (size_t)bpp + 31) / 32 * 4;
    const int hh = topdown ? -bh->biHeight : bh->biHeight, cw = rmin(w, bh->biWidth);
    bh->biSizeImage = (DWORD)(stride * (size_t)hh);
    if (!a->bits) return h;
    const u32 *mask = (const u32 *)bi->bmiColors;
    static const u32 none[3];
    if (bh->biCompression != 3) mask = none;
    UINT n = 0;
    for (UINT i = a->start; i - a->start < a->lines && (int)i < hh; i++, n++) {
        const int srow = topdown ? (int)i : hh - 1 - (int)i;
        if (srow >= h) continue;
        dib_row_out((u8 *)a->bits + (size_t)(i - a->start) * stride, &SPX(&o->bmp.s, 0, srow), 0, cw, bpp, pal, mask);
    }
    return (int)n;
}

static int SetDIBits(const dib_args *a, const BITMAPINFO *bi)
{
    gobj *o = gget(a->bmp, OBJ_BITMAP);
    surf_t src; u32 *tmp;
    const int full = bi->bmiHeader.biHeight < 0 ? -bi->bmiHeader.biHeight : bi->bmiHeader.biHeight, lines = rmin((int)a->lines, full);
    if (!o || (o->bmp.user_bits && o->pid != current_pid()) || !dib_in(o)) return 0;
    if (o->bmp.user_bits && !UOK(o->bmp.bits, (size_t)o->bmp.s.w * (size_t)o->bmp.s.h * 4, 1)) return 0;
    if (!dib_surface(a->bits, bi, lines, &src, &tmp)) return 0;
    const int first = bi->bmiHeader.biHeight > 0 ? full - (int)a->start - lines : (int)a->start;
    const rect_t all = mkrect(0, 0, o->bmp.s.w, o->bmp.s.h);
    g_blit(&o->bmp.s, all, 0, first, &src, 0, 0, src.w, src.h);
    if (o->bmp.dm) dib_out(o, all);
    if (o->bmp.bpp == 1 && !o->bmp.dib) for (int y = 0; y < o->bmp.s.h; y++) for (int x = 0; x < o->bmp.s.w; x++) { u32 *p = &SPX(&o->bmp.s, x, y); *p = (*p >> 16 & 255) + (*p >> 8 & 255) + (*p & 255) >= 384 ? 0xFFFFFF : 0; }
    kg_free(tmp);
    return lines;
}

/* ==== text =============================================================== */
static const gfont *dc_font(dcs *d)                         /* the selected font, at the size the mapping gives it. The result is good until the next call */
{
    const gfont *f = gdi_font_of(d->font);
    if (!d->xf) return f;
    static gfont g[2];                                     /* under w32_lock; two, so that a caller with one of its own can ask again */
    static int turn;
    gfont *o = &g[turn ^= 1];
    *o = *f;
    const int h = f->height ? f->height : -13, k = fround((float)h * dc_scale(d));
    o->height = k ? k : h < 0 ? -1 : 1;
    o->gen = 0; o->tt = NULL;
    return o;
}
static int log_x(const dcs *d, int v) { const float s = dc_scale_x(d); return d->xf && s > 0 ? fround((float)v / s) : v; }       /* widths and heights for the program */
static int log_y(const dcs *d, int v) { const float s = dc_scale(d); return d->xf && s > 0 ? fround((float)v / s) : v; }

/* Text along a line at an angle (lfEscapement): drawn level into a picture of coverage, which is then turned about the
 * reference point. (rx, ry): that point on the surface; box: the level text relative to it. */
static float sin_deg(float a)
{
    while (a > 180) a -= 360;
    while (a < -180) a += 360;
    if (a > 90) a = 180 - a; else if (a < -90) a = -180 - a;
    const float r = a * 0.017453293f, q = r * r;
    return r * (1 - q / 6 * (1 - q / 20 * (1 - q / 42 * (1 - q / 72))));
}
static void text_turned(dcs *d, surf_t *s, rect_t clip, int rx, int ry, rect_t box, float deg, UINT opts, finst *gin, const wchar *t, int n, int *dx, int *off)
{
    const int px = 16, py = 6, tw = box.r - box.l + 2 * px, th = box.b - box.t + 2 * py;
    if (tw <= 0 || th <= 0 || (long long)tw * th > 16 << 20) return;
    surf_t m = { kg_zalloc((size_t)tw * (size_t)th * 4), tw, th, tw };
    if (!m.px) return;
    const rect_t all = mkrect(0, 0, tw, th);
    if (gin) font_glyphs(&m, all, px, py, t, n, gin, 0xFFFFFF, dx, off); else g_text_ex(&m, all, px, py, t, n, dc_font(d), 0xFFFFFF, (opts & 0x80) || (d->align & 0x100) ? TL_RTL : 0, dx);
    const float c = sin_deg(deg + 90), q = sin_deg(deg);
    float l = 1e9f, tp = 1e9f, r = -1e9f, b = -1e9f;
    for (int i = 0; i < 4; i++) {
        const float u = (float)(i & 1 ? box.r + px : box.l - px), v = (float)(i & 2 ? box.b + py : box.t - py), X = u * c + v * q, Y = v * c - u * q;
        if (X < l) l = X;
        if (X > r) r = X;
        if (Y < tp) tp = Y;
        if (Y > b) b = Y;
    }
    const rect_t to = mkrect(rx + (int)l - 1, ry + (int)tp - 1, rx + (int)r + 2, ry + (int)b + 2);
    EACH(clip, k) {
        const rect_t z = r_and(k, to);
        for (int y = z.t; y < z.b; y++) for (int x = z.l; x < z.r; x++) {
            const float X = (float)(x - rx) + 0.5f, Y = (float)(y - ry) + 0.5f, u = X * c - Y * q, v = X * q + Y * c;
            u32 *o = &SPX(s, x, y);
            if (d->bkmode == 2 && u >= (float)box.l && u < (float)box.r && v >= (float)box.t && v < (float)box.b) *o = d->bk;
            const float fu = u - (float)box.l + (float)px - 0.5f, fv = v - (float)box.t + (float)py - 0.5f;
            if (fu < 0 || fv < 0 || fu >= (float)(tw - 1) || fv >= (float)(th - 1)) continue;
            const int iu = (int)fu, iv = (int)fv; const float a = fu - (float)iu, e = fv - (float)iv;
            #define CV(i, j) ((float)(SPX(&m, i, j) & 255))
            const float cov = (CV(iu, iv) * (1 - a) + CV(iu + 1, iv) * a) * (1 - e) + (CV(iu, iv + 1) * (1 - a) + CV(iu + 1, iv + 1) * a) * e;
            #undef CV
            if (cov > 0.5f) *o = g_blend(*o, d->text, (int)(cov * 256 / 255 + 0.5f));
        }
    }
    touched(d, to, clip);
    kg_free(m.px);
}

/* opts: ETO_*; ETO_GLYPH_INDEX: t are glyph ids of the font's own face. dx: advances (per unit or glyph), off: x, y per glyph */
static BOOL text_out(HDC hdc, int x, int y, UINT opts, const RECT *rc, const wchar *t, int n, int *dx, int *off)
{
    dcs *d = dc_of(hdc); surf_t *s; rect_t clip; int ox, oy;
    if (!d) return FALSE;
    if (!resolve(d, &s, &clip, &ox, &oy)) return FALSE;
    const gfont *f = dc_font(d);
    if (d->align & 1) { x = d->curx; y = d->cury; }       /* TA_UPDATECP */
    if (d->xf && dx) {                                     /* advances: rounded so that the end stays right */
        int at = 0, to = 0;
        for (int i = 0; i < n; i++) { at += dx[i]; const int e = dc_len(d, at); dx[i] = e - to; to = e; }
    }
    if (d->xf && off) for (int i = 0; i < 2 * n; i++) off[i] = dc_len(d, off[i]);
    pt_dev(d, &x, &y);
    finst *gin = opts & 0x10 ? font_resolve(f) : NULL;
    int w = 0, hgt = g_font_h(f);
    if (dx) for (int i = 0; i < n; i++) w += dx[i];
    else w = gin ? font_glyphs(NULL, clip, 0, 0, t, n, gin, 0, NULL, NULL) : g_text_w(f, t, n);
    const int rx = x, ry = y;
    int ha = d->align & 6, va = d->align & 24;
    if (ha == 6) x -= w / 2; else if (ha == 2) x -= w;
    if (va == 8) y -= hgt; else if (va == 24) y -= g_font_ascent(f);
    rect_t box = r_off(mkrect(x, y, x + w, y + hgt), ox, oy);
    rect_t tclip = clip, o = rc ? rc_dev(d, rc->left, rc->top, rc->right, rc->bottom, ox, oy) : clip;
    if (rc && (opts & 4)) tclip = r_and(clip, o);          /* ETO_CLIPPED */
    if (rc && (opts & 2)) { c_fill(s, tclip, o, d->bk); touched(d, o, tclip); }   /* ETO_OPAQUE */
    const gobj *fo = gget(d->font, OBJ_FONT);
    if (fo && fo->font.lf.lfEscapement % 3600) {
        text_turned(d, s, tclip, rx + ox, ry + oy, mkrect(x - rx, y - ry, x - rx + w, y - ry + hgt), (float)(fo->font.lf.lfEscapement % 3600) / 10, opts, gin, t, n, dx, off);
        return TRUE;
    }
    if (d->bkmode == 2 && !(rc && (opts & 2))) c_fill(s, tclip, box, d->bk);
    EACH(tclip, q) {
        if (gin) font_glyphs(s, q, box.l, box.t, t, n, gin, d->text, dx, off);
        else g_text_ex(s, q, box.l, box.t, t, n, f, d->text, (opts & 0x80) || (d->align & 0x100) ? TL_RTL : 0, dx);   /* ETO_RTLREADING, TA_RTLREADING */
    }
    if (d->align & 1) d->curx += log_x(d, w);
    touched(d, r_or(box, mkrect(box.l - 16, box.t - 4, box.r + 16, box.b + 4)), tclip);           /* glyphs may stick out of their box */
    return TRUE;
}

static BOOL ExtTextOutW(HDC hdc, int x, int y, UINT opts, const RECT *rc, const wchar *t, UINT n, int *dx)
{
    if (!t || !n) {
        if (rc && (opts & 2)) { DC_PREP(hdc); rect_t o = rc_dev(d, rc->left, rc->top, rc->right, rc->bottom, ox, oy); c_fill(s, clip, o, d->bk); touched(d, o, clip); }
        return TRUE;
    }
    return text_out(hdc, x, y, opts, rc, t, (int)n, dx, NULL);
}
static BOOL GetTextExtentPoint32W(HDC hdc, const wchar *t, int n, SIZE *sz)
{
    dcs *d = dc_of(hdc);
    const gfont *f = d ? dc_font(d) : &g_font_ui;
    if (!sz) return FALSE;
    sz->cx = t ? g_text_w(f, t, n) : 0;
    sz->cy = g_font_h(f);
    if (d) { sz->cx = log_x(d, sz->cx); sz->cy = log_y(d, sz->cy); }
    return TRUE;
}
static BOOL GetTextMetricsW(HDC hdc, TEXTMETRICW *tm)
{
    dcs *d = dc_of(hdc);
    const gfont *f = d ? dc_font(d) : &g_font_ui;
    if (!tm) return FALSE;
    memset(tm, 0, sizeof *tm);
    finst *in = font_resolve(f);
    if (in) {                                                  /* TrueType: the face's own metrics at this size */
        int h, a, de, e, av, mw;
        font_info(in, &h, &a, &de, &e, &av, &mw);
        tm->tmHeight = h; tm->tmAscent = a; tm->tmDescent = de; tm->tmInternalLeading = h - font_em(in);
        tm->tmExternalLeading = e; tm->tmAveCharWidth = av; tm->tmMaxCharWidth = mw;
        tm->tmWeight = font_weight(in); tm->tmDigitizedAspectX = tm->tmDigitizedAspectY = 96;
        tm->tmFirstChar = 32; tm->tmLastChar = 0xFFFC; tm->tmDefaultChar = 0x25A1; tm->tmBreakChar = ' ';
        tm->tmItalic = (BYTE)(f->italic != 0); tm->tmUnderlined = (BYTE)f->underline; tm->tmStruckOut = (BYTE)f->strike;
        int fixed = font_fixed(in);
        tm->tmPitchAndFamily = (BYTE)((fixed ? 0 : 1) | 2 | 4 | (fixed ? 0x30 : 0x20));   /* variable pitch bit, TMPF_VECTOR, TMPF_TRUETYPE */
        if (d && d->xf) {
            tm->tmHeight = log_y(d, tm->tmHeight); tm->tmAscent = log_y(d, tm->tmAscent); tm->tmDescent = tm->tmHeight - tm->tmAscent; tm->tmInternalLeading = log_y(d, tm->tmInternalLeading);
            tm->tmExternalLeading = log_y(d, tm->tmExternalLeading); tm->tmAveCharWidth = log_x(d, tm->tmAveCharWidth); tm->tmMaxCharWidth = log_x(d, tm->tmMaxCharWidth);
        }
        return TRUE;
    }
    int sc = f->scale;
    tm->tmHeight = 16 * sc; tm->tmAscent = 12 * sc; tm->tmDescent = 4 * sc; tm->tmInternalLeading = 2 * sc;
    tm->tmAveCharWidth = f->fixed ? 8 * sc : 7 * sc; tm->tmMaxCharWidth = 8 * sc + (f->bold ? 1 : 0);
    tm->tmWeight = f->bold ? 700 : 400; tm->tmDigitizedAspectX = tm->tmDigitizedAspectY = 96;
    tm->tmFirstChar = 32; tm->tmLastChar = 126; tm->tmDefaultChar = '?'; tm->tmBreakChar = ' ';
    tm->tmItalic = (BYTE)f->italic; tm->tmUnderlined = (BYTE)f->underline; tm->tmStruckOut = (BYTE)f->strike;
    tm->tmPitchAndFamily = (BYTE)((f->fixed ? 0 : 1) | 6 | (f->fixed ? 0x30 : 0x20));  /* TMPF_FIXED_PITCH set = variable pitch */
    return TRUE;
}
static int GetTextFaceW(HDC hdc, int n, wchar *out)
{
    dcs *d = dc_of(hdc);
    const gfont *f = d ? dc_font(d) : &g_font_ui;
    finst *in = font_resolve(f);
    const char *name = in ? font_family(in) : f->fixed ? "Portals Mono" : "Portals UI";
    if (out && n > 0) a2w(name, out, n);
    return (int)strlen(name) + 1;
}
static BOOL GetCharWidth32W(HDC hdc, UINT first, UINT last, int *out)
{
    dcs *d = dc_of(hdc);
    const gfont *f = d ? dc_font(d) : &g_font_ui;
    for (UINT c = first; c <= last; c++) out[c - first] = d ? log_x(d, g_char_w(f, c)) : g_char_w(f, c);
    return TRUE;
}

/* DrawText: lines, word wrap, alignment, '&' prefixes, end ellipsis. */
#define DT_CENTER 1
#define DT_RIGHT 2
#define DT_VCENTER 4
#define DT_BOTTOM 8
#define DT_WORDBREAK 0x10
#define DT_SINGLELINE 0x20
#define DT_EXPANDTABS 0x40
#define DT_NOCLIP 0x100
#define DT_EXTERNALLEADING 0x200
#define DT_CALCRECT 0x400
#define DT_NOPREFIX 0x800
#define DT_END_ELLIPSIS 0x8000
#define DT_RTLREADING 0x20000

static int DrawTextW(HDC hdc, const wchar *str, int n, RECT *rc, UINT fmt)
{
    dcs *d = dc_of(hdc);
    if (!d || !str || !rc) return 0;
    if (n < 0) n = wstrlen(str);
    const gfont *f = dc_font(d);
    RECT lrc = *rc;                                        /* everything below is in device units (relative to the DC's origin) */
    if (d->xf) { const rect_t v = rc_dev(d, rc->left, rc->top, rc->right, rc->bottom, 0, 0); memcpy(&lrc, &v, sizeof lrc); }
    int lh = g_font_h(f), width = lrc.right - lrc.left;
    if ((fmt & DT_EXTERNALLEADING) && font_resolve(f)) { int h, a, de, e, av, mw; font_info(font_resolve(f), &h, &a, &de, &e, &av, &mw); lh += e; }
    /* strip '&' prefixes */
    wchar *t = kg_alloc((size_t)(n + 4) * 2);
    if (!t) return 0;
    int m = 0, ul = -1;
    for (int i = 0; i < n; i++) {
        if (!(fmt & DT_NOPREFIX) && str[i] == '&') { if (i + 1 < n && str[i + 1] == '&') { t[m++] = '&'; i++; } else ul = m; continue; }
        t[m++] = str[i];
    }
    /* break into lines: [start, len) pairs */
    int starts[256], lens[256], nl = 0, maxw = 0;
    int i = 0;
    while (i <= m && nl < 256) {
        int s0 = i, e = i;
        if (fmt & DT_SINGLELINE) e = m;
        else while (e < m && t[e] != '\n' && t[e] != '\r') e++;
        if ((fmt & DT_WORDBREAK) && !(fmt & DT_SINGLELINE) && g_text_w(f, t + s0, e - s0) > width) {
            int x = 0, lastsp = -1, k = s0, *uw = kg_alloc((size_t)(e - s0) * sizeof(int));
            if (!uw) { kg_free(t); return 0; }
            g_unit_widths(f, t + s0, e - s0, uw);
            for (; k < e; k++) {
                if (t[k] == ' ') lastsp = k;
                x += uw[k - s0];
                if (x > width && k > s0) break;
            }
            kg_free(uw);
            if (k < e && k > s0 && t[k] >= 0xDC00 && t[k] < 0xE000) k--;     /* never between the halves of a pair */
            if (k < e) { e = (lastsp > s0) ? lastsp : k; }
        }
        starts[nl] = s0; lens[nl] = e - s0;
        int lw = g_text_w(f, t + s0, e - s0);
        if (lw > maxw) maxw = lw;
        nl++;
        if (e >= m) break;
        i = e;
        if (t[i] == '\r' && i + 1 < m && t[i + 1] == '\n') i += 2;
        else if (t[i] == '\r' || t[i] == '\n' || t[i] == ' ') i++;
    }
    int total = nl * lh;
    if (fmt & DT_CALCRECT) {
        if (!(fmt & DT_WORDBREAK) || maxw < width || width <= 0) rc->right = rc->left + log_x(d, maxw);
        const int lt = log_y(d, total);
        if ((fmt & DT_SINGLELINE) && (fmt & DT_BOTTOM)) rc->top = rc->bottom - lt; else rc->bottom = rc->top + lt;
        kg_free(t);
        return lt;
    }
    surf_t *s; rect_t clip; int ox, oy;
    if (!resolve(d, &s, &clip, &ox, &oy)) { kg_free(t); return 0; }
    rect_t box = r_off(*(rect_t *)&lrc, ox, oy);
    rect_t tclip = (fmt & DT_NOCLIP) ? clip : r_and(clip, box);
    int y = box.t;
    if (fmt & DT_VCENTER) y = box.t + (box.b - box.t - total) / 2;
    else if (fmt & DT_BOTTOM) y = box.b - total;
    for (int k = 0; k < nl; k++, y += lh) {
        const wchar *ls = t + starts[k];
        int len = lens[k];
        wchar ell[260];
        if ((fmt & DT_END_ELLIPSIS) && g_text_w(f, ls, len) > width && len < 250) {
            int dots = g_text_w(f, (const wchar *)L"...", 3);
            while (len > 0 && g_text_w(f, ls, len) + dots > width) len--;
            memcpy(ell, ls, (size_t)len * 2);
            ell[len] = '.'; ell[len + 1] = '.'; ell[len + 2] = '.';
            ls = ell; len += 3;
        }
        int lw = g_text_w(f, ls, len);
        int x = box.l;
        if (fmt & DT_CENTER) x = box.l + (box.r - box.l - lw) / 2;
        else if (fmt & DT_RIGHT) x = box.r - lw;
        if (d->bkmode == 2) c_fill(s, tclip, mkrect(x, y, x + lw, y + lh), d->bk);
        EACH(tclip, q) g_text_ex(s, q, x, y, ls, len, f, d->text, (fmt & DT_RTLREADING) || (d->align & 0x100) ? TL_RTL : 0, NULL);
        if (ul >= starts[k] && ul < starts[k] + lens[k]) {
            int ux = x + g_text_w(f, ls, ul - starts[k]), uy, uth, sty;
            g_font_lines(f, &uy, &uth, &sty);
            int cw = g_text_w(f, ls + (ul - starts[k]), (ls[ul - starts[k]] >= 0xD800 && ls[ul - starts[k]] < 0xDC00) ? 2 : 1);
            c_fill(s, tclip, mkrect(ux, y + uy, ux + cw - 1, y + uy + uth), d->text);
        }
        touched(d, mkrect(x - 16, y - 4, x + lw + 16, y + lh + 4), tclip);
    }
    kg_free(t);
    return log_y(d, total);
}

/* ScrollDC, ScrollWindowEx: move the pixels of the rectangle sr by dx, dy inside cr (device coordinates of the DC; NULL =
 * everything). upd: what has to be drawn again */
static int scroll_dc(dcs *d, int dx, int dy, const rect_t *sr, const rect_t *cr, rgn_t *upd)
{
    surf_t *s; rect_t clip; int ox, oy;
    if (!resolve(d, &s, &clip, &ox, &oy)) return 0;
    ox -= d->vpx; oy -= d->vpy;
    rgn_t v = { 0, 0, NULL }, src = v, dst = v, t = v;
    const rgn_t now = { vn, 0, (rect_t *)vr };
    const rect_t all = mkrect(-0x1FFFFFFF, -0x1FFFFFFF, 0x1FFFFFFF, 0x1FFFFFFF);
    const rect_t S = sr ? r_off(*sr, ox, oy) : clip, C = cr ? r_off(*cr, ox, oy) : all;
    int bad = rgn_copy(&v, &now) || rgn_op_rect(&src, &v, S, RGN_AND_) || rgn_copy(&dst, &src);
    if (!bad) {
        rgn_offset(&dst, dx, dy);
        bad = rgn_op(&dst, &dst, &v, RGN_AND_) || rgn_op_rect(&dst, &dst, C, RGN_AND_);
        bad = bad || rgn_op_rect(&t, &v, C, RGN_AND_) || rgn_op_rect(upd, &t, S, RGN_AND_) || rgn_op_rect(&t, &t, r_off(S, dx, dy), RGN_AND_)
                  || rgn_op(upd, upd, &t, RGN_OR_) || rgn_op(upd, upd, &dst, RGN_DIFF_);
    }
    if (!bad && dst.n) {
        bop b = { B_ROP, 0xCC0020, NULL, 0, 0, 0, { 0, 13, NULL, 0, 0, 1, 0, 0 } };
        const rect_t to = rgn_box(&dst);
        rgn_t keep = cur;
        cur = dst; vr = cur.r; vn = cur.n;                 /* only the parts whose source can be seen */
        blit(d, s, to, to, d, s, r_off(to, -dx, -dy), &b);
        dst = cur; cur = keep; vn = 0;
    }
    rgn_offset(upd, -ox, -oy);
    rgn_free(&v); rgn_free(&src); rgn_free(&dst); rgn_free(&t);
    return bad ? 0 : rgn_type(upd);
}

static u64 k_ScrollWindow(const scroll_args *ua)
{
    scroll_args a;
    RECT sr, cr, box = { 0, 0, 0, 0 };
    if (!UOK(ua, sizeof a, 0)) return 0;
    memcpy(&a, ua, sizeof a);
    if (a.scroll) { if (!UOK(a.scroll, sizeof sr, 0)) return 0; memcpy(&sr, a.scroll, sizeof sr); }
    if (a.clip) { if (!UOK(a.clip, sizeof cr, 0)) return 0; memcpy(&cr, a.clip, sizeof cr); }
    if (a.box && !UOK(a.box, sizeof box, 1)) return 0;
    rgn_t upd = { 0, 0, NULL };
    int r = 0;
    W32_LOCK();
    if (a.hdc) {
        dcs *d = dc_of(a.hdc);
        if (d) {
            const rect_t s = a.scroll ? rc_dev(d, sr.left, sr.top, sr.right, sr.bottom, d->vpx, d->vpy) : mkrect(0, 0, 0, 0), c = a.clip ? rc_dev(d, cr.left, cr.top, cr.right, cr.bottom, d->vpx, d->vpy) : s;
            r = scroll_dc(d, dc_len(d, a.dx), dc_len(d, a.dy), a.scroll ? &s : NULL, a.clip ? &c : NULL, &upd);
        }
    } else {
        wnd *w = wnd_get(a.hwnd);
        if (w) {
            rect_t s = mkrect(0, 0, rmax(0, w->w - w->ncl - w->ncr), rmax(0, w->h - w->nct - w->ncb));
            if (a.scroll) { rect_t q; memcpy(&q, &sr, sizeof q); s = r_and(s, q); }
            if (wnd_visible(w)) {
                const HDC h = gdi_window_dc(w, 1, NULL);
                dcs *d = dc_of(h);
                if (d) {
                    if (a.flags & 1) d->client = 2;        /* SW_SCROLLCHILDREN: with the pixels of the children */
                    r = scroll_dc(d, a.dx, a.dy, &s, a.clip ? (const rect_t *)&cr : NULL, &upd);
                }
                free_dc(h);
                if (w->upd.n) {                            /* what was invalid moves along */
                    rgn_t t = { 0, 0, NULL };
                    if (!rgn_op_rect(&t, &w->upd, s, RGN_AND_) && t.n) {
                        rgn_offset(&t, a.dx, a.dy);
                        if (!a.clip || !rgn_op_rect(&t, &t, *(const rect_t *)&cr, RGN_AND_)) wnd_invalidate_rgn(w, &t, 1);
                    }
                    rgn_free(&t);
                }
                if ((a.flags & 2) && upd.n) wnd_invalidate_rgn(w, &upd, (a.flags & 4) != 0);          /* SW_INVALIDATE, SW_ERASE */
            } else r = 1;
            if (a.flags & 1) wnd_scroll_children(w, a.scroll ? &s : NULL, a.dx, a.dy);
        }
    }
    if (r && a.upd) gdi_rgn_put(a.upd, &upd);
    const rect_t b = rgn_box(&upd);
    W32_UNLOCK();
    rgn_free(&upd);
    memcpy(&box, &b, sizeof box);
    if (a.box) memcpy(a.box, &box, sizeof box);
    return (u64)r;
}

/* ==== regions: system calls ============================================== */
static u64 k_Region(int op, u64 a, u64 b, u64 c, u64 d)
{
    rect_t rc = { 0, 0, 0, 0 }, *list = NULL;
    u64 r = 0;
    if (op == RG_SETRECT || op == RG_RECTIN || op == RG_RECTVISIBLE) { if (!UOK(b, sizeof rc, 0)) return 0; memcpy(&rc, (const void *)b, sizeof rc); }
    if (op == RG_FROMRECTS) {
        if (b > RGN_MAX || (b && !UOK(a, b * sizeof rc, 0)) || !(list = kg_alloc((size_t)b * sizeof rc + 1))) return 0;
        memcpy(list, (const void *)a, (size_t)b * sizeof rc);
    }
    u32 count = 0;
    rgn_t tmp = { 0, 0, NULL };
    W32_LOCK();
    rgn_t *x = rgn_of((HRGN)a), *y;
    switch (op) {
    case RG_COMBINE: {
        const rgn_t *p = rgn_of((HRGN)b), *q = d == RGN_COPY_ ? p : rgn_of((HRGN)c);
        if (x && p && q && d >= 1 && d <= 5 && !rgn_op(x, p, q, (int)d)) r = (u64)rgn_type(x);
        break;
    }
    case RG_OFFSET: if (x) { rgn_offset(x, (int)b, (int)c); r = (u64)rgn_type(x); } break;
    case RG_BOX: if (x) { rc = rgn_box(x); r = (u64)rgn_type(x); } break;
    case RG_SETRECT: r = x && !rgn_rect(x, rc); break;
    case RG_DATA: if (x && !rgn_copy(&tmp, x)) r = 1 + (count = (u32)x->n); break;
    case RG_FROMRECTS: {
        gobj *o;
        const HRGN h = gnew(OBJ_REGION, &o);
        if (h && rgn_from_rects(&o->rgn, list, (int)b)) obj_free(h); else r = (u64)h;
        break;
    }
    case RG_EQUAL: y = rgn_of((HRGN)b); r = x && y && rgn_same(x, y); break;
    case RG_PTIN: r = x && rgn_has(x, (int)b, (int)c); break;
    case RG_RECTIN: r = x && rgn_meets(x, rc); break;
    case RG_GETCLIP: {                                     /* -> 1 there is one, 0 none, -1 error */
        dcs *q = dc_of((HDC)a);
        y = rgn_of((HRGN)b);
        r = (u64)-1;
        if (!q || !y) break;
        if (c != 4) { r = 0; if (q->has_clip) r = rgn_copy(y, &q->clip) ? (u64)-1 : 1; break; }
        surf_t *s; rect_t clip; int ox, oy;                /* SYSRGN: the visible region, screen coordinates */
        const int had = q->has_clip;
        q->has_clip = 0;
        const int ok = resolve(q, &s, &clip, &ox, &oy);
        q->has_clip = had;
        const rgn_t now = { vn, 0, (rect_t *)vr };
        if (!ok || rgn_copy(y, &now)) break;
        wnd *t = q->kind == 0 ? wnd_top(wnd_get(q->hwnd)) : NULL;
        if (t) rgn_offset(y, t->x, t->y);
        r = 1;
        break;
    }
    case RG_EXTSELECT: r = (u64)ExtSelectClipRgn((HDC)a, (HRGN)b, (int)c); break;
    case RG_OFFSETCLIP: { dcs *q = dc_of((HDC)a); if (q) { if (q->has_clip) rgn_offset(&q->clip, dc_len(q, (int)b), dc_len(q, (int)c)); r = q->has_clip ? (u64)rgn_type(&q->clip) : 2; } break; }
    case RG_FILL: case RG_INVERT: {
        y = rgn_of((HRGN)b);
        if (!y || rgn_copy(&tmp, y)) break;
        r = 1;
        for (int i = 0; i < tmp.n && r; i++) {
            RECT q;
            memcpy(&q, &tmp.r[i], sizeof q);
            r = op == RG_FILL ? (u64)FillRect((HDC)a, &q, (HBRUSH)c) : (u64)InvertRect((HDC)a, &q);
        }
        break;
    }
    case RG_PTVISIBLE: case RG_RECTVISIBLE: {
        dcs *q = dc_of((HDC)a); surf_t *s; rect_t clip; int ox, oy;
        if (!resolve(q, &s, &clip, &ox, &oy)) break;
        if (op == RG_PTVISIBLE) { int px = (int)b, py = (int)c; pt_dev(q, &px, &py); r = (u64)vis_has(px + ox, py + oy); break; }
        rc = rc_dev(q, rc.l, rc.t, rc.r, rc.b, ox, oy);
        for (int i = 0; i < vn; i++) { const rect_t k = r_and(vr[i], rc); if (!r_empty(&k)) r = 1; }
        break;
    }
    default: r = wnd_region_op(op, (HWND)a, (HRGN)b, (int)c, (int)d);
    }
    W32_UNLOCK();
    kg_free(list);
    if (op == RG_BOX && r) { if (UOK(b, sizeof rc, 1)) memcpy((void *)b, &rc, sizeof rc); else r = 0; }
    if (op == RG_DATA && b) { const size_t n = (count < c ? count : (size_t)c) * sizeof rc; if (n) { if (UOK(b, n, 1)) memcpy((void *)b, tmp.r, n); else r = 0; } }
    rgn_free(&tmp);
    return r;
}

int gdi_copy_from(HDC src, surf_t *d, int sx, int sy, int w, int h)
{
    dcs *sd = dc_of(src); surf_t *s; rect_t clip; int ox, oy;
    if (!d->px || !resolve_src(sd, &s, &clip, &ox, &oy)) return 0;
    g_blit(d, mkrect(0, 0, d->w, d->h), 0, 0, s, sx + ox, sy + oy, w, h);
    return 1;
}

/* ==== the end of a program =============================================== */
void gdi_process_exit(u32 pid)
{
    for (int i = 1; i < MAXG; i++) {
        gobj *o = gtab[i];
        if (!o || o->stock || o->pid != pid) continue;
        const HGDIOBJ h = (HGDIOBJ)(ULONG_PTR)(GBASE + i * 4);
        if (o->type == OBJ_DC || o->type == OBJ_MEMDC) free_dc(h); else obj_free(h);
    }
}

HGDIOBJ gdi_stock(int i) { return GetStockObject(i); }

/* ==== system calls ========================================================
 * User data is copied in before w32_lock is taken and results are copied
 * out after it is dropped, except DIB pixels, which are read and written
 * in place (they can be megabytes). */
static u64 k_GetDC(HWND hwnd, int kind)
{
    W32_LOCK();
    HDC r = NULL;
    if (kind == 2 || !hwnd) r = new_dc(2, NULL, 0);          /* the screen */
    else {
        wnd *w = wnd_get(hwnd);
        if (w) r = gdi_window_dc(w, kind == 0, NULL);
    }
    W32_UNLOCK();
    return (u64)r;
}
static u64 k_ReleaseDC(HDC h) { W32_LOCK(); int r = ReleaseDC(h); W32_UNLOCK(); return (u64)r; }
static u64 k_CreateCompatibleDC(HDC h) { W32_LOCK(); HDC r = CreateCompatibleDC(h); W32_UNLOCK(); return (u64)r; }
static u64 k_DeleteDC(HDC h) { W32_LOCK(); BOOL r = DeleteDC(h); W32_UNLOCK(); return (u64)r; }
static u64 k_SaveRestoreDC(HDC h, int op, int n)
{
    W32_LOCK();
    u64 r = op == 0 ? (u64)SaveDC(h) : (u64)RestoreDC(h, n);
    W32_UNLOCK();
    return r;
}
static u64 k_Stock(int op, int i)
{
    W32_LOCK();
    HGDIOBJ r = op == 0 ? GetStockObject(i) : gdi_sys_brush(i);
    W32_UNLOCK();
    return (u64)r;
}

static int dib_info(const BITMAPINFO *ubi, u8 *buf, size_t *bits_size, UINT lines);
static u64 k_CreateObj(int kind, u64 a, u64 b, u64 c, u64 d)
{
    LOGFONTW lf;
    RECT rc;
    u8 bi[DIB_INFO_MAX];
    size_t n;
    if (kind == CO_FONT) { if (!UOK(a, sizeof lf, 0)) return 0; memcpy(&lf, (void *)a, sizeof lf); }
    if (kind == CO_RGN) { if (!UOK(a, sizeof rc, 0)) return 0; memcpy(&rc, (void *)a, sizeof rc); }
    if (kind == CO_DIB && !dib_info((const BITMAPINFO *)a, bi, &n, 0)) return 0;
    W32_LOCK();
    HGDIOBJ r = NULL;
    switch (kind) {
    case CO_BRUSH: r = a == 1 ? GetStockObject(5) : a == 2 ? CreateHatchBrush((int)c, (COLORREF)b) : a == 3 ? CreatePatternBrush((HBITMAP)c) : CreateSolidBrush((COLORREF)b); break;
    case CO_PEN: r = CreatePen((int)a, (int)b, (COLORREF)c); break;
    case CO_FONT: r = CreateFontIndirectW(&lf); break;
    case CO_BITMAP: r = CreateBitmap((int)a, (int)b, 1, (UINT)c, (const void *)d); break;
    case CO_COMPAT_BITMAP: r = CreateCompatibleBitmap((HDC)c, (int)a, (int)b); break;
    case CO_DIB: r = dib_section((const BITMAPINFO *)bi, (u8 *)b); break;
    case CO_RGN: r = CreateRectRgn(rc.left, rc.top, rc.right, rc.bottom); break;
    }
    W32_UNLOCK();
    return (u64)r;
}
static u64 k_DeleteObject(HGDIOBJ h) { W32_LOCK(); BOOL r = DeleteObject(h); W32_UNLOCK(); return (u64)r; }
static u64 k_SelectObject(HDC hdc, HGDIOBJ h) { W32_LOCK(); HGDIOBJ r = SelectObject(hdc, h); W32_UNLOCK(); return (u64)r; }
static u64 k_GetObject(HGDIOBJ h, int size, void *out, int ansi)
{
    (void)ansi;
    u8 buf[128];
    if (size < 0) return 0;
    if (size > (int)sizeof buf) size = sizeof buf;
    W32_LOCK();
    int r = GetObjectW(h, out ? size : 0, out ? buf : NULL);
    W32_UNLOCK();
    if (out && r > 0) {
        int n = r < size ? r : size;
        if (!UOK(out, (size_t)n, 1)) return 0;
        memcpy(out, buf, (size_t)n);
    }
    return (u64)r;
}
static u64 k_ObjInfo(int op, HGDIOBJ h, UINT kind, const RGBQUAD *uc)
{
    if (op == 5) {                                          /* SetDIBColorTable: (hdc, first | count << 16, colours) */
        RGBQUAD c[256];
        const u32 first = kind & 0xFFFF, n = kind >> 16;
        u32 k = 0;
        if (!n || n > 256 || !UOK(uc, n * sizeof *c, 0)) return 0;
        memcpy(c, uc, n * sizeof *c);
        W32_LOCK();
        dcs *d = dc_of((HDC)h);
        gobj *b = d && d->kind == 1 ? gget(d->bmp, OBJ_BITMAP) : NULL;
        if (b && b->bmp.dm && b->bmp.dm->bpp <= 8) for (; k < n && first + k < 1u << b->bmp.dm->bpp; k++) b->bmp.dm->pal[first + k] = (u32)c[k].r << 16 | (u32)c[k].g << 8 | c[k].b;
        W32_UNLOCK();
        return k;
    }
    W32_LOCK();
    u64 r;
    if (op == 2) { dcs *d = dc_of((HDC)h); r = (d && d->kind == 0) ? (u64)d->hwnd : 0; }      /* WindowFromDC (opengl32: the window of a DC) */
    else r = op == 0 ? (u64)GetObjectType(h) : (u64)GetCurrentObject((HDC)h, kind);
    W32_UNLOCK();
    return r;
}

#define SWAP(f, v) do { r = (u64)(s64)(f); (f) = (v); } while (0)
static u64 k_DCAttr(HDC hdc, int op, u64 a, u64 b, void *out)
{
    union { POINT p; int v[8]; float f[6]; } u;
    size_t n = 0;                                          /* bytes to copy out */
    u64 r = 0;
    float x[6];
    memset(&u, 0, sizeof u);
    if (op == DA_WORLD && b != 1) { if (!UOK(a, sizeof x, 0)) return 0; memcpy(x, (const void *)a, sizeof x); }
    W32_LOCK();
    dcs *d = dc_of(hdc);
    if (!d) {
        W32_UNLOCK();
        return op == DA_TEXTCOLOR || op == DA_BKCOLOR || op == DA_GET_TEXTCOLOR || op == DA_GET_BKCOLOR || op == DA_DCBRUSH || op == DA_DCPEN || op == DA_TEXTALIGN || op == DA_GET_TEXTALIGN ? 0xFFFFFFFF : 0;
    }
    switch (op) {
    case DA_TEXTCOLOR: r = px2cref(d->text); d->text = cref2px((COLORREF)a); break;
    case DA_BKCOLOR: r = px2cref(d->bk); d->bk = cref2px((COLORREF)a); break;
    case DA_BKMODE: if (a == 1 || a == 2) SWAP(d->bkmode, (int)a); break;
    case DA_TEXTALIGN: SWAP(d->align, (int)a); break;
    case DA_DCBRUSH: r = px2cref(d->dcbrush); d->dcbrush = cref2px((COLORREF)a); break;
    case DA_DCPEN: r = px2cref(d->dcpen); d->dcpen = cref2px((COLORREF)a); break;
    case DA_ROP2: if (a >= 1 && a <= 16) SWAP(d->rop2, (int)a); break;
    case DA_STRETCHMODE: if (a >= 1 && a <= 4) SWAP(d->stretch, (int)a); break;
    case DA_POLYFILL: if (a == 1 || a == 2) SWAP(d->polyfill, (int)a); break;
    case DA_GRAPHICSMODE: if (a == 2 || (a == 1 && d->w[0] == 1 && !d->w[1] && !d->w[2] && d->w[3] == 1 && !d->w[4] && !d->w[5])) SWAP(d->gmode, (int)a); break;
    case DA_GET_TEXTCOLOR: r = px2cref(d->text); break;
    case DA_GET_BKCOLOR: r = px2cref(d->bk); break;
    case DA_GET_BKMODE: r = (u64)d->bkmode; break;
    case DA_GET_TEXTALIGN: r = (u64)(UINT)d->align; break;
    case DA_GET_ROP2: r = (u64)d->rop2; break;
    case DA_GET_STRETCHMODE: r = (u64)d->stretch; break;
    case DA_GET_POLYFILL: r = (u64)d->polyfill; break;
    case DA_GET_GRAPHICSMODE: r = (u64)d->gmode; break;
    case DA_GET_MAPMODE: r = (u64)d->mapmode; break;
    case DA_GET_DCBRUSH: r = px2cref(d->dcbrush); break;
    case DA_GET_DCPEN: r = px2cref(d->dcpen); break;
    case DA_BRUSHORG: u.p.x = d->borgx; u.p.y = d->borgy; d->borgx = (int)a; d->borgy = (int)b; r = 1; n = 8; break;
    case DA_GET_BRUSHORG: u.p.x = d->borgx; u.p.y = d->borgy; r = 1; n = 8; break;
    case DA_VIEWPORT: u.p.x = d->vox; u.p.y = d->voy; d->vox = (int)a; d->voy = (int)b; dc_map(d); r = 1; n = 8; break;
    case DA_WINDOWORG: u.p.x = d->wox; u.p.y = d->woy; d->wox = (int)a; d->woy = (int)b; dc_map(d); r = 1; n = 8; break;
    case DA_OFFSETVIEWPORT: u.p.x = d->vox; u.p.y = d->voy; d->vox += (int)a; d->voy += (int)b; dc_map(d); r = 1; n = 8; break;
    case DA_WINDOWEXT: case DA_VIEWPORTEXT: {
        int *ex = op == DA_WINDOWEXT ? &d->wex : &d->vex, *ey = op == DA_WINDOWEXT ? &d->wey : &d->vey;
        u.p.x = *ex; u.p.y = *ey; n = 8; r = 1;
        if (d->mapmode < 7) break;                         /* only MM_ISOTROPIC and MM_ANISOTROPIC take them */
        if (!(int)a || !(int)b) { r = 0; break; }
        *ex = (int)a; *ey = (int)b;
        if (d->mapmode == 7) {                             /* the viewport shrinks until both units are the same size */
            const float ax = (float)d->vex / (float)d->wex, ay = (float)d->vey / (float)d->wey, fx = ax < 0 ? -ax : ax, fy = ay < 0 ? -ay : ay;
            if (fx > fy) d->vex = fround((float)d->vex * fy / fx); else if (fy > fx) d->vey = fround((float)d->vey * fx / fy);
            if (!d->vex) d->vex = 1;
            if (!d->vey) d->vey = 1;
        }
        dc_map(d);
        break;
    }
    case DA_MAPMODE: {
        static const int unit[8] = { 1, 1, 254, 2540, 100, 1000, 1440, 254 };             /* logical units per inch */
        if (a < 1 || a > 8) break;
        SWAP(d->mapmode, (int)a);
        if (a == 1) d->wex = d->wey = d->vex = d->vey = 1;
        else if (a != 8) {
            d->wex = d->wey = unit[a];
            d->vex = 96; d->vey = -96;                     /* y goes up */
        }
        dc_map(d);
        break;
    }
    case DA_WORLD: {                                       /* b: MWT_IDENTITY 1, MWT_LEFTMULTIPLY 2, MWT_RIGHTMULTIPLY 3, set 4 */
        if (d->gmode != 2) break;
        float *w = d->w, k[6];
        if (b == 1) { k[0] = k[3] = 1; k[1] = k[2] = k[4] = k[5] = 0; }
        else if (b == 4) memcpy(k, x, sizeof k);
        else {
            const float *p = b == 2 ? x : w, *q = b == 2 ? w : x;       /* p first, then q */
            k[0] = p[0] * q[0] + p[1] * q[2]; k[1] = p[0] * q[1] + p[1] * q[3]; k[2] = p[2] * q[0] + p[3] * q[2]; k[3] = p[2] * q[1] + p[3] * q[3];
            k[4] = p[4] * q[0] + p[5] * q[2] + q[4]; k[5] = p[4] * q[1] + p[5] * q[3] + q[5];
        }
        if (k[0] * k[3] == k[1] * k[2]) break;             /* singular */
        memcpy(w, k, sizeof k);
        dc_map(d);
        r = 1;
        break;
    }
    case DA_GET_WORLD: memcpy(u.f, d->w, sizeof u.f); r = 1; n = sizeof u.f; break;
    case DA_GET_XFORM: memcpy(u.f, d->m, sizeof u.f); r = 1; n = sizeof u.f; break;
    case DA_GET_ORGEXT: { const int v[8] = { d->wox, d->woy, d->wex, d->wey, d->vox, d->voy, d->vex, d->vey }; memcpy(u.v, v, sizeof v); r = 1; n = sizeof v; break; }
    case DA_GETPOS: u.p.x = d->curx; u.p.y = d->cury; r = 1; n = 8; break;
    case DA_MOVETO: u.p.x = d->curx; u.p.y = d->cury; d->curx = (int)a; d->cury = (int)b; r = 1; n = 8; break;
    }
    W32_UNLOCK();
    if (out && n) { if (!UOK(out, n, 1)) return 0; memcpy(out, &u, n); }
    return r;
}

static u64 k_Clip(HDC hdc, int op, u64 a, u64 b, RECT *ur)
{
    RECT rc = { 0, 0, 0, 0 };
    (void)b;
    if ((op == 1 || op == 2) && (!UOK(ur, sizeof rc, 0))) return 0;
    if (op == 1 || op == 2) memcpy(&rc, ur, sizeof rc);
    W32_LOCK();
    u64 r = 0;
    switch (op) {
    case 0: r = (u64)SelectClipRgn(hdc, (HRGN)a); break;
    case 1: r = (u64)clip_rect(hdc, *(const rect_t *)&rc, RGN_AND_); break;
    case 2: r = (u64)clip_rect(hdc, *(const rect_t *)&rc, RGN_DIFF_); break;
    case 3: r = (u64)GetClipBox(hdc, &rc); break;
    }
    W32_UNLOCK();
    if (op == 3 && UOK(ur, sizeof rc, 1)) memcpy(ur, &rc, sizeof rc);
    return r;
}

static BOOL draw_icon(HDC dc, int x, int y, HICON icon, int size)
{
    DC_PREP(dc);
    int kind = ICON_APP;
    switch ((ULONG_PTR)icon & 0xFFFF) {
    case 32513: kind = ICON_ERROR; break; case 32514: kind = ICON_QUESTION; break;
    case 32515: kind = ICON_WARN; break; case 32516: kind = ICON_INFO; break; case 32517: kind = ICON_PORTALS; break;
    }
    if (size <= 0) size = 32;
    pt_dev(d, &x, &y);
    size = dc_len(d, size);
    EACH(clip, q) g_icon(s, q, ox + x, oy + y, size, kind, "A");
    touched(d, mkrect(ox + x, oy + y, ox + x + size, oy + y + size), clip);
    return TRUE;
}

static u64 k_Draw(HDC hdc, int op, const int *uargs, int n, u64 extra)
{
    int stackbuf[64], *args = stackbuf;
    if (n < 0 || n > 16384) return 0;
    if (n > 64) { args = kg_alloc((size_t)n * 4); if (!args) return 0; }
    if (n && (!UOK(uargs, (size_t)n * 4, 0))) { if (args != stackbuf) kg_free(args); return 0; }
    memcpy(args, uargs, (size_t)n * 4);
    RECT *rc = (RECT *)args;
    u64 r = 0;
    W32_LOCK();
    switch (op) {
    case DR_FILLRECT: if (n >= 4) r = (u64)FillRect(hdc, rc, (HBRUSH)extra); break;
    case DR_FRAMERECT: if (n >= 4) r = (u64)FrameRect(hdc, rc, (HBRUSH)extra); break;
    case DR_INVERTRECT: if (n >= 4) r = InvertRect(hdc, rc); break;
    case DR_FOCUSRECT: if (n >= 4) r = DrawFocusRect(hdc, rc); break;
    case DR_EDGE: if (n >= 6) r = DrawEdge(hdc, rc, (UINT)args[4], (UINT)args[5]); break;
    case DR_LINETO: if (n >= 2) r = LineTo(hdc, args[0], args[1]); break;
    case DR_POLYLINE: r = Polyline(hdc, (const POINT *)args, n / 2); break;
    case DR_POLYLINETO: r = PolylineTo(hdc, (const POINT *)args, (DWORD)(n / 2)); break;
    case DR_POLYGON: { const int c = n / 2; r = (u64)poly(hdc, (POINT *)args, &c, 1); break; }
    case DR_POLYPOLYGON: {                                 /* the counts (extra of them), then the points */
        long long sum = 0;
        int ok = extra > 0 && extra < (u64)n;
        for (u64 i = 0; ok && i < extra; i++) { ok = args[i] >= 2; sum += args[i]; }
        if (ok && sum * 2 == (long long)n - (long long)extra) r = (u64)poly(hdc, (POINT *)(args + extra), args, (int)extra);
        break;
    }
    case DR_GRADRECT: if (n >= 11) r = (u64)grad_rect(hdc, args); break;
    case DR_RECTANGLE: if (n >= 4) r = Rectangle(hdc, args[0], args[1], args[2], args[3]); break;
    case DR_ROUNDRECT: if (n >= 6) r = RoundRect(hdc, args[0], args[1], args[2], args[3], args[4], args[5]); break;
    case DR_ELLIPSE: if (n >= 4) r = Ellipse(hdc, args[0], args[1], args[2], args[3]); break;
    case DR_SETPIXEL: if (n >= 2) r = SetPixel(hdc, args[0], args[1], (COLORREF)extra); break;
    case DR_GETPIXEL: if (n >= 2) r = GetPixel(hdc, args[0], args[1]); break;
    case DR_PATBLT: if (n >= 4) r = PatBlt(hdc, args[0], args[1], args[2], args[3], (DWORD)extra); break;
    case DR_ICON: if (n >= 3) r = draw_icon(hdc, args[0], args[1], (HICON)extra, args[2]); break;
    }
    W32_UNLOCK();
    if (op == DR_EDGE && n >= 4 && UOK(uargs, 16, 1)) memcpy((void *)uargs, args, 16);
    if (args != stackbuf) kg_free(args);
    return r;
}

static u64 k_Blt(const blt_args *ua)
{
    blt_args a;
    if (!UOK(ua, sizeof a, 0)) return 0;
    memcpy(&a, ua, sizeof a);
    W32_LOCK();
    BOOL r = do_blt(&a);
    W32_UNLOCK();
    return (u64)r;
}

/* the BITMAPINFO of a DIB call (header, masks or up to 256 colours) in the layout of a BITMAPINFOHEADER, and the size of its pixels */
static int dib_info(const BITMAPINFO *ubi, u8 *buf, size_t *bits_size, UINT lines)
{
    if (!UOK(ubi, 12, 0)) return 0;
    const u32 hs = *(const u32 *)ubi;
    BITMAPINFOHEADER h;
    memset(buf, 0, DIB_INFO_MAX);
    const u8 *u = (const u8 *)ubi;
    if (hs == 12) {                                        /* BITMAPCOREHEADER */
        const u16 *c = (const u16 *)(u + 4);
        memset(&h, 0, sizeof h);
        h.biSize = 40; h.biWidth = c[0]; h.biHeight = c[1]; h.biPlanes = c[2]; h.biBitCount = c[3];
        if (h.biBitCount <= 8) {
            const int n = 1 << h.biBitCount;
            if (!UOK(u + 12, (size_t)n * 3, 0)) return 0;
            for (int i = 0; i < n; i++) memcpy(buf + 40 + 4 * i, u + 12 + 3 * i, 3);
        }
    } else {
        if (hs < 40 || hs > 256 || !UOK(ubi, sizeof h, 0)) return 0;
        memcpy(&h, ubi, sizeof h);
        if (h.biCompression != 0 && h.biCompression != 3) return 0;               /* BI_RGB, BI_BITFIELDS */
        if (h.biBitCount <= 8) {
            int n = h.biBitCount ? (int)(h.biClrUsed && h.biClrUsed < 256 ? h.biClrUsed : 1u << h.biBitCount) : 0;
            if (n > 1 << h.biBitCount) n = 1 << h.biBitCount;
            if (n && !UOK(u + hs, (size_t)n * 4, 0)) return 0;
            memcpy(buf + 40, u + hs, (size_t)n * 4);
        } else if (h.biCompression == 3) { if (!UOK(u + 40, 12, 0)) return 0; memcpy(buf + 40, u + 40, 12); }
    }
    memcpy(buf, &h, sizeof h);
    if (h.biHeight == -0x7FFFFFFF - 1) return 0;
    int ht = h.biHeight < 0 ? -h.biHeight : h.biHeight;
    if (lines && (int)lines < ht) ht = (int)lines;
    *bits_size = ((size_t)(u32)h.biWidth * h.biBitCount + 31) / 32 * 4 * (size_t)ht;
    return h.biWidth > 0 && h.biWidth < 65536 && ht < 65536 && (h.biBitCount == 1 || h.biBitCount == 4 || h.biBitCount == 8 || h.biBitCount == 16 || h.biBitCount == 24 || h.biBitCount == 32);
}

static u64 k_DIB(int op, const dib_args *ua)
{
    dib_args a;
    u8 bi[DIB_INFO_MAX];
    size_t bsize = 0;
    if (!UOK(ua, sizeof a, 0)) return 0;
    memcpy(&a, ua, sizeof a);
    const int ask = op == DIB_GETBITS && !a.bits;          /* the program wants the header */
    if (ask && UOK(a.bi, sizeof(BITMAPINFOHEADER), 1) && !a.bi->bmiHeader.biBitCount) memset(bi, 0, sizeof bi);
    else if (!dib_info(a.bi, bi, &bsize, op == DIB_STRETCH ? 0 : a.lines)) return 0;
    if (!ask && (!a.bits || (bsize && !UOK(a.bits, bsize, op == DIB_GETBITS)))) return 0;
    if (op != DIB_STRETCH && !a.lines && !ask) return 0;
    u64 r = 0;
    W32_LOCK();
    switch (op) {
    case DIB_STRETCH: r = (u64)StretchDIBits(&a, (BITMAPINFO *)bi); break;
    case DIB_TODEVICE: r = (u64)SetDIBitsToDevice(&a, (BITMAPINFO *)bi); break;
    case DIB_GETBITS: r = (u64)GetDIBits(&a, (BITMAPINFO *)bi); break;
    case DIB_SETBITS: r = (u64)SetDIBits(&a, (BITMAPINFO *)bi); break;
    }
    W32_UNLOCK();
    if (op == DIB_GETBITS && r && UOK(a.bi, sizeof(BITMAPINFOHEADER), 1) && a.bi->bmiHeader.biSize >= 40) {
        BITMAPINFOHEADER *h = (BITMAPINFOHEADER *)bi;
        const u32 hs = a.bi->bmiHeader.biSize;
        h->biSize = hs;
        memcpy((void *)a.bi, bi, sizeof *h);
        if (h->biBitCount <= 8 && a.usage == 0) { const size_t n = (size_t)4 << h->biBitCount; if (UOK((u8 *)a.bi + hs, n, 1) && (a.bits || bsize)) memcpy((u8 *)a.bi + hs, bi + 40, n); }
    }
    return r;
}

static wchar *copy_text(const wchar *us, int n)
{
    if (n < 0 || n > 8192 || (n && !UOK(us, (size_t)n * 2, 0))) return NULL;
    wchar *t = kg_alloc((size_t)n * 2 + 2);
    if (!t) return NULL;
    memcpy(t, us, (size_t)n * 2);
    t[n] = 0;
    return t;
}

static u64 k_TextOut(const text_args *ua)
{
    font_wait_ready(15000);                            /* half of the fonts would give other sizes than all of them */
    text_args a;
    RECT rc;
    if (!UOK(ua, sizeof a, 0)) return 0;
    memcpy(&a, ua, sizeof a);
    if (a.rc) { if (!UOK(a.rc, sizeof rc, 0)) return 0; memcpy(&rc, a.rc, sizeof rc); }
    wchar *t = copy_text(a.s, a.n);
    if (!t && a.n) return 0;
    int *dx = NULL;
    if (a.dx && a.n > 0) {
        if (!UOK(a.dx, (size_t)a.n * 4, 0) || !(dx = kg_alloc((size_t)a.n * 4))) { kg_free(t); return 0; }
        memcpy(dx, a.dx, (size_t)a.n * 4);
    }
    W32_LOCK();
    BOOL r = ExtTextOutW(a.hdc, a.x, a.y, a.opts, a.rc ? &rc : NULL, t, (UINT)a.n, dx);
    W32_UNLOCK();
    kg_free(dx);
    kg_free(t);
    return (u64)r;
}

/* NR_TextLayout, TL_GLYPHOUT: ScriptTextOut. a: a kernel copy; its pointers are the program's, a->s and a->n are checked */
u64 gdi_glyph_out(const tl_args *a)
{
    const int n = a->n;
    RECT rc;
    if (a->rc) { if (!UOK(a->rc, sizeof rc, 0)) return 0; memcpy(&rc, a->rc, sizeof rc); }
    if (n <= 0) return 1;
    if ((a->adv && !UOK(a->adv, (size_t)n * 4, 0)) || (a->off && !UOK(a->off, (size_t)n * 8, 0))) return 0;
    int *v = kg_alloc((size_t)n * 14);
    if (!v) return 0;
    if (a->adv) memcpy(v, a->adv, (size_t)n * 4);
    if (a->off) memcpy(v + n, a->off, (size_t)n * 8);
    wchar *g = (wchar *)(v + 3 * n);
    memcpy(g, a->s, (size_t)n * 2);
    W32_LOCK();
    BOOL r = text_out(a->hdc, a->x, a->y, a->opts | 0x10, a->rc ? &rc : NULL, g, n, a->adv ? v : NULL, a->off ? v + n : NULL);
    W32_UNLOCK();
    kg_free(v);
    return (u64)r;
}

static u64 k_DrawText(HDC hdc, const wchar *us, int n, RECT *urc, UINT fmt)
{
    font_wait_ready(15000);                            /* half of the fonts would give other sizes than all of them */
    RECT rc;
    if (!UOK(urc, sizeof rc, 1)) return 0;
    memcpy(&rc, urc, sizeof rc);
    if (n < 0) { n = 0; while (n < 8192 && UOK(us + n, 2, 0) && us[n]) n++; }
    wchar *t = copy_text(us, n);
    if (!t) return 0;
    W32_LOCK();
    int r = DrawTextW(hdc, t, n, &rc, fmt);
    W32_UNLOCK();
    kg_free(t);
    memcpy(urc, &rc, sizeof rc);
    return (u64)r;
}

static u64 k_TextExtent(HDC hdc, const wchar *us, int n, SIZE *usz)
{
    font_wait_ready(15000);                            /* half of the fonts would give other sizes than all of them */
    SIZE sz;
    if (!UOK(usz, sizeof sz, 1)) return 0;
    wchar *t = copy_text(us, n);
    if (!t && n) return 0;
    W32_LOCK();
    BOOL r = GetTextExtentPoint32W(hdc, t, n, &sz);
    W32_UNLOCK();
    kg_free(t);
    memcpy(usz, &sz, sizeof sz);
    return (u64)r;
}

static u64 k_TextMetrics(HDC hdc, void *out, int op, u64 a, u64 b)
{
    font_wait_ready(15000);                            /* half of the fonts would give other sizes than all of them */
    union { TEXTMETRICW tm; wchar face[32]; int widths[256]; } u;
    size_t n = 0;
    u64 r = 0;
    if (op == 3) {                                         /* (text, n <= 256): the advance of each UTF-16 unit */
        int cnt = (int)b;
        if (cnt <= 0 || cnt > 256) return 0;
        wchar *t = copy_text((const wchar *)a, cnt);
        if (!t) return 0;
        W32_LOCK();
        dcs *d = dc_of(hdc);
        g_unit_widths(d ? dc_font(d) : &g_font_ui, t, cnt, u.widths);
        W32_UNLOCK();
        kg_free(t);
        if (!UOK(out, (size_t)cnt * 4, 1)) return 0;
        memcpy(out, u.widths, (size_t)cnt * 4);
        return 1;
    }
    W32_LOCK();
    if (op == 0) { r = GetTextMetricsW(hdc, &u.tm); n = sizeof u.tm; }
    else if (op == 1) { r = (u64)GetTextFaceW(hdc, 32, u.face); n = 64; }
    else if (op == 2 && b >= a && b - a < 256) { r = GetCharWidth32W(hdc, (UINT)a, (UINT)b, u.widths); n = (size_t)(b - a + 1) * 4; }
    W32_UNLOCK();
    if (n && out) { if (!UOK(out, n, 1)) return 0; memcpy(out, &u, n); }
    return r;
}

static u64 k_DeviceCaps(HDC hdc, int i) { return (u64)(s64)GetDeviceCaps(hdc, i); }

/* Portals' own drawing for the built-in controls and dialogs (user/controls.c):
 * anti-aliased rounded rectangles, circles and lines, icons, plain text. */
static u64 k_PortalsDraw(HDC hdc, int op, int *uargs, const wchar *utext, int n)
{
    int a[16];
    if (!UOK(uargs, sizeof a, 0)) return 0;
    memcpy(a, uargs, sizeof a);
    wchar *t = NULL;
    char name[40];
    name[0] = 0;
    if (utext && n > 0) { t = copy_text(utext, n); if (!t) return 0; }
    if (op == PD_ICON && t) w2a(t, name, sizeof name);
    int widths[100];
    u64 r = 1;
    W32_LOCK();
    surf_t *s; rect_t clip; int ox, oy;
    dcs *d = dc_of(hdc);
    if (!resolve(d, &s, &clip, &ox, &oy)) { W32_UNLOCK(); kg_free(t); return 0; }
    if (d->xf && op != PD_WIDTHS) {                        /* the controls under a mapping (WM_PRINTCLIENT into a scaled DC): positions only */
        const int k = op == PD_CIRCLE16 || op == PD_LINE16 ? 16 : 1;
        int x0 = a[0] / k, y0 = a[1] / k, x1 = a[2] / k, y1 = a[3] / k;
        pt_dev(d, &x0, &y0); a[0] = x0 * k; a[1] = y0 * k;
        if (op != PD_CIRCLE16 && op != PD_ICON && op != PD_TEXT) { pt_dev(d, &x1, &y1); a[2] = x1 * k; a[3] = y1 * k; }
    }
    rect_t rr = mkrect(a[0] + ox, a[1] + oy, a[2] + ox, a[3] + oy), tr = rr;
    switch (op) {
    case PD_FILL: EACH(clip, q) g_fill(s, q, rr, (u32)a[4]); break;
    case PD_BLEND: EACH(clip, q) g_fill_blend(s, q, rr, (u32)a[4], a[5]); break;
    case PD_FILL_ROUND: EACH(clip, q) g_fill_round(s, q, rr, a[4], (u32)a[5]); break;
    case PD_FRAME_ROUND: EACH(clip, q) g_frame_round(s, q, rr, a[4], (u32)a[5]); break;
    case PD_FRAME: EACH(clip, q) g_frame(s, q, rr, (u32)a[4]); break;
    case PD_CIRCLE16: {
        float cx = a[0] / 16.0f + ox, cy = a[1] / 16.0f + oy, rad = a[2] / 16.0f;
        EACH(clip, q) g_circle_aa(s, q, cx, cy, rad, (u32)a[3]);
        tr = mkrect((int)(cx - rad - 2), (int)(cy - rad - 2), (int)(cx + rad + 3), (int)(cy + rad + 3));
        break;
    }
    case PD_LINE16: EACH(clip, q) g_line_aa(s, q, a[0] / 16.0f + ox, a[1] / 16.0f + oy, a[2] / 16.0f + ox, a[3] / 16.0f + oy, (u32)a[4]);
        tr = mkrect(rmin(a[0], a[2]) / 16 + ox - 2, rmin(a[1], a[3]) / 16 + oy - 2, rmax(a[0], a[2]) / 16 + ox + 3, rmax(a[1], a[3]) / 16 + oy + 3);
        break;
    case PD_ICON: EACH(clip, q) g_icon(s, q, a[0] + ox, a[1] + oy, a[2], a[3], name[0] ? name : "A");
        tr = mkrect(a[0] + ox, a[1] + oy, a[0] + ox + a[2], a[1] + oy + a[2]);
        break;
    case PD_TEXT: {
        const gfont *f = dc_font(d);
        int x1 = a[0] + ox;
        EACH(clip, q) x1 = g_text_ex(s, q, a[0] + ox, a[1] + oy, t ? t : (const wchar *)L"", t ? n : 0, f, (u32)a[2], a[3] | (d->align & 0x100 ? TL_RTL : 0), NULL);
        tr = mkrect(a[0] + ox - 16, a[1] + oy - 4, x1 + 16, a[1] + oy + g_font_h(f) + 4);
        break;
    }
    case PD_WIDTHS: {
        const gfont *f = gdi_font_of(d->font);
        for (int c = 32; c < 127; c++) widths[c - 32] = g_char_w(f, (wchar)c);
        widths[95] = g_font_h(f);
        widths[96] = g_font_ascent(f);
        r = 2;
        break;
    }
    default: r = 0;
    }
    if (r == 1) touched(d, tr, clip);
    W32_UNLOCK();
    kg_free(t);
    if (r == 2) { if (!UOK(uargs, 97 * 4, 1)) return 0; memcpy(uargs, widths, 97 * 4); r = 1; }
    return r;
}

HFONT gdi_dc_font(HDC h) { dcs *d = dc_of(h); return d ? d->font : NULL; }

void gdi_syscalls_register(void)
{
    static const struct { u32 nr; void *fn; } t[] = {
        { NR_GetDC, k_GetDC }, { NR_ReleaseDC, k_ReleaseDC }, { NR_CreateCompatibleDC, k_CreateCompatibleDC },
        { NR_DeleteDC, k_DeleteDC }, { NR_SaveRestoreDC, k_SaveRestoreDC }, { NR_Stock, k_Stock },
        { NR_CreateObj, k_CreateObj }, { NR_DeleteObject, k_DeleteObject }, { NR_SelectObject, k_SelectObject },
        { NR_GetObject, k_GetObject }, { NR_ObjInfo, k_ObjInfo }, { NR_DCAttr, k_DCAttr }, { NR_Clip, k_Clip },
        { NR_Draw, k_Draw }, { NR_Blt, k_Blt }, { NR_DIB, k_DIB }, { NR_TextOut, k_TextOut }, { NR_DrawText, k_DrawText },
        { NR_TextExtent, k_TextExtent }, { NR_TextMetrics, k_TextMetrics }, { NR_DeviceCaps, k_DeviceCaps },
        { NR_ScrollWindow, k_ScrollWindow }, { NR_PortalsDraw, k_PortalsDraw }, { NR_Region, k_Region },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) ksyscall_register(t[i].nr, (ksyscall_fn)t[i].fn);
}
