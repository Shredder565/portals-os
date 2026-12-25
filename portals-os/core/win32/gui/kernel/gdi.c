/*
 * gdi32.c - device contexts, pens, brushes, fonts, bitmaps and drawing.
 *
 * A DC draws on one surface: a window's (the top-level window's pixels,
 * offset and clipped to the window or its client area), a bitmap's (memory
 * DCs), or the screen's. All coordinates are MM_TEXT pixels; the viewport
 * and window origins shift them. Every drawing call marks what it touched
 * so the compositor redraws only that part of the screen.
 *
 * Handles index a table of objects (pens, brushes, fonts, bitmaps, regions,
 * DCs), so a wrong handle is caught instead of followed. Objects belong to
 * the program that made them and are freed when it ends.
 */
#include "gui.h"

enum { OBJ_PEN = 1, OBJ_BRUSH = 2, OBJ_DC = 3, OBJ_PALETTE = 5, OBJ_FONT = 6, OBJ_BITMAP = 7, OBJ_REGION = 8, OBJ_MEMDC = 10 };

typedef struct dcs dcs;
typedef struct {
    u16  type;
    u8   stock, used;
    u32  pid;                  /* owning process; 0 = stock */
    union {
        struct { int style, width; u32 color; } pen;
        struct { int style; u32 color; } brush;
        struct { gfont f; LOGFONTW lf; } font;
        struct { surf_t s; u8 *bits; int user_bits; int dib; int bpp; HDC sel; } bmp;
        rect_t rgn;
        dcs *dc;
    };
} gobj;

typedef struct { HGDIOBJ pen, brush, font, bmp; u32 text, bk; int bkmode, align, vpx, vpy; rect_t uclip; int has_uclip; } dcstate;

struct dcs {
    int  kind;                 /* 0 window, 1 memory, 2 screen */
    HWND hwnd;
    int  client;               /* window DC: client area only */
    rect_t paint;              /* BeginPaint: clip in client coordinates */
    int  has_paint;
    HGDIOBJ pen, brush, font, bmp;
    u32  text, bk;             /* pixels (0xRRGGBB) */
    int  bkmode, align, rop2;
    int  curx, cury;
    int  vpx, vpy;             /* viewport origin minus window origin */
    u32  dcbrush, dcpen;
    rect_t uclip; int has_uclip;   /* clip in logical coordinates */
    dcstate saved[8]; int nsaved;
    HBITMAP default_bmp;
};

#define GBASE 0x40000
#define MAXG 4096
static gobj gtab[MAXG];
static int gnext = 1;

static gobj *gget(HGDIOBJ h, int type)
{
    ULONG_PTR v = (ULONG_PTR)h;
    if (v < GBASE || (v - GBASE) % 4) return NULL;
    v = (v - GBASE) / 4;
    if (v >= MAXG || !gtab[v].used) return NULL;
    if (type && gtab[v].type != type && !(type == OBJ_DC && gtab[v].type == OBJ_MEMDC)) return NULL;
    return &gtab[v];
}

static HGDIOBJ gnew(int type, gobj **out)
{
    for (int k = 0; k < MAXG; k++) {
        int i = (gnext + k) % MAXG;
        if (!i || gtab[i].used) continue;
        memset(&gtab[i], 0, sizeof gtab[i]);
        gtab[i].used = 1; gtab[i].type = (u16)type; gtab[i].pid = current_pid();
        gnext = i + 1;
        *out = &gtab[i];
        return (HGDIOBJ)(ULONG_PTR)(GBASE + i * 4);
    }
    return NULL;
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
    for (int i = 0; i < 5; i++) { stock[i] = gnew(OBJ_BRUSH, &o); o->brush.style = 0; o->brush.color = bc[i]; o->stock = 1; o->pid = 0; }
    stock[5] = gnew(OBJ_BRUSH, &o); o->brush.style = 1; o->stock = 1; o->pid = 0;               /* NULL_BRUSH */
    stock[6] = gnew(OBJ_PEN, &o); o->pen.color = 0xFFFFFF; o->pen.width = 1; o->stock = 1; o->pid = 0;
    stock[7] = gnew(OBJ_PEN, &o); o->pen.color = 0x000000; o->pen.width = 1; o->stock = 1; o->pid = 0;
    stock[8] = gnew(OBJ_PEN, &o); o->pen.style = 5; o->stock = 1; o->pid = 0;                   /* NULL_PEN */
    for (int i = 10; i <= 17; i++) {      /* OEM_FIXED, ANSI_FIXED, ANSI_VAR, SYSTEM, DEVICE_DEFAULT, -, SYSTEM_FIXED, DEFAULT_GUI */
        if (i == 15) continue;
        stock[i] = gnew(OBJ_FONT, &o); o->stock = 1; o->pid = 0;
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
    stock[15] = gnew(OBJ_PALETTE, &o); o->stock = 1; o->pid = 0;                                /* DEFAULT_PALETTE */
    stock[18] = gnew(OBJ_BRUSH, &o); o->brush.style = 9; o->stock = 1; o->pid = 0;              /* DC_BRUSH */
    stock[19] = gnew(OBJ_PEN, &o); o->pen.style = 9; o->pen.width = 1; o->stock = 1; o->pid = 0; /* DC_PEN */
    for (int i = 0; i < 31; i++) { sysbrush[i] = gnew(OBJ_BRUSH, &o); o->brush.color = syscol[i]; o->stock = 1; o->pid = 0; }
}

static HGDIOBJ WINAPI GetStockObject(int i) { stock_init(); return (i >= 0 && i < 20) ? stock[i] : NULL; }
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

/* ==== resolving a DC to pixels =========================================== */
extern surf_t *wm_screen_surface(void);

/* Windows above a window in the same surface (its children with WS_CLIPCHILDREN, windows before it with
 * WS_CLIPSIBLINGS) are not drawn over. The drawing code clips to one rectangle, so what cannot be cut off
 * the rectangle is kept here by resolve() and put back by touched(). All of it runs under w32_lock. */
#define MAXCOVER 64
static struct { surf_t *s; int n; rect_t r[MAXCOVER]; u32 *px, *at[MAXCOVER]; size_t cap; } cover;

static void cover_add(rect_t *clip, wnd *o)
{
    if (!(o->style & WS_VISIBLE) || o->destroying || cover.n < 0) return;
    if (o->exstyle & WS_EX_TRANSPARENT) return;
    int x, y;
    wnd_origin_in_top(o, &x, &y);
    rect_t r = r_and(mkrect(x, y, x + o->w, y + o->h), *clip);
    if (r_empty(&r)) return;
    if (r.l == clip->l && r.r == clip->r && r.t == clip->t) { clip->t = r.b; return; }
    if (r.l == clip->l && r.r == clip->r && r.b == clip->b) { clip->b = r.t; return; }
    if (r.t == clip->t && r.b == clip->b && r.l == clip->l) { clip->l = r.r; return; }
    if (r.t == clip->t && r.b == clip->b && r.r == clip->r) { clip->r = r.l; return; }
    if (cover.n < MAXCOVER) cover.r[cover.n++] = r;
}

static void cover_find(wnd *w, surf_t *s, rect_t *clip)
{
    cover.n = 0; cover.s = s;
    if (w->style & WS_CLIPCHILDREN) for (wnd *c = w->child; c; c = c->next) cover_add(clip, c);
    for (wnd *p = w; p->parent; p = p->parent)
        if (p->style & WS_CLIPSIBLINGS) for (wnd *c = p->parent->child; c && c != p; c = c->next) cover_add(clip, c);
    *clip = r_and(*clip, mkrect(0, 0, s->w, s->h));
    if (!cover.n) return;
    size_t need = 0;
    int k = 0;
    for (int i = 0; i < cover.n; i++) {                    /* the clip may have become smaller meanwhile */
        rect_t r = r_and(cover.r[i], *clip);
        if (r_empty(&r)) continue;
        cover.r[k++] = r;
        need += (size_t)(r.r - r.l) * (size_t)(r.b - r.t);
    }
    cover.n = k;
    if (need > cover.cap) {
        kg_free(cover.px);
        cover.cap = 0;
        cover.px = kg_alloc(need * 4);
        if (!cover.px) { cover.n = 0; return; }
        cover.cap = need;
    }
    u32 *o = cover.px;
    for (int i = 0; i < cover.n; i++) {
        rect_t r = cover.r[i];
        size_t n = (size_t)(r.r - r.l);
        cover.at[i] = o;
        for (int y = r.t; y < r.b; y++, o += n) memcpy(o, &SPX(s, r.l, y), n * 4);
    }
}

static void cover_restore(surf_t *s, rect_t t)
{
    if (cover.s != s) return;
    t = mkrect(t.l - 16, t.t - 16, t.r + 16, t.b + 16);        /* glyphs may stick out of their box */
    for (int i = 0; i < cover.n; i++) {
        rect_t r = cover.r[i], a = r_and(r, t);
        if (r_empty(&a)) continue;
        for (int y = a.t; y < a.b; y++)
            memcpy(&SPX(s, a.l, y), cover.at[i] + (size_t)(y - r.t) * (size_t)(r.r - r.l) + (a.l - r.l), (size_t)(a.r - a.l) * 4);
    }
}

/* surface, clip (surface coords) and logical origin (surface coords); dst: the DC will be drawn on */
static int resolve_for(dcs *d, surf_t **s, rect_t *clip, int *ox, int *oy, int dst)
{
    if (!d) return 0;
    if (d->kind == 0) {
        wnd *w = wnd_get(d->hwnd);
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
        if (d->has_paint) *clip = r_and(*clip, r_off(d->paint, *ox, *oy));
    } else if (d->kind == 1) {
        gobj *b = gget(d->bmp, OBJ_BITMAP);
        if (!b) return 0;
        if (b->bmp.user_bits && b->pid != current_pid()) return 0;    /* another program's memory */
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
    *ox += d->vpx; *oy += d->vpy;
    if (d->has_uclip) *clip = r_and(*clip, r_off(d->uclip, *ox, *oy));
    *clip = r_and(*clip, mkrect(0, 0, (*s)->w, (*s)->h));
    if (dst) {
        cover.n = 0;
        if (d->kind == 0 && !r_empty(clip)) cover_find(wnd_get(d->hwnd), *s, clip);
    }
    return 1;
}
static int resolve(dcs *d, surf_t **s, rect_t *clip, int *ox, int *oy) { return resolve_for(d, s, clip, ox, oy, 1); }
static int resolve_src(dcs *d, surf_t **s, rect_t *clip, int *ox, int *oy) { return resolve_for(d, s, clip, ox, oy, 0); }

int gdi_dc_target(HDC h, surf_t **s, rect_t *clip, int *ox, int *oy) { return resolve(dc_of(h), s, clip, ox, oy); }

static void touched(dcs *d, rect_t r, rect_t clip)
{
    if (!d || d->kind != 0) return;
    wnd *w = wnd_get(d->hwnd);
    if (!w) return;
    r = r_and(r, clip);
    if (r_empty(&r)) return;
    cover_restore(&wnd_top(w)->surf, r);
    wm_dirty_surface(wnd_top(w), r);
}
void gdi_dc_touched(HDC h, rect_t r)
{
    dcs *d = dc_of(h);
    surf_t *s; rect_t clip; int ox, oy;
    if (resolve_src(d, &s, &clip, &ox, &oy)) touched(d, r, clip);
}

/* ==== creating DCs ======================================================= */
static HDC new_dc(int kind, HWND hwnd, int client)
{
    stock_init();
    gobj *o;
    HDC h = gnew(kind == 1 ? OBJ_MEMDC : OBJ_DC, &o);
    if (!h) return NULL;
    dcs *d = kg_zalloc(sizeof *d);
    if (!d) { o->used = 0; return NULL; }
    o->dc = d;
    d->kind = kind; d->hwnd = hwnd; d->client = client;
    d->pen = stock[7]; d->brush = stock[0]; d->font = stock[13];
    d->text = 0x000000; d->bk = 0xFFFFFF; d->bkmode = 2; d->rop2 = 13;
    d->dcbrush = 0xFFFFFF; d->dcpen = 0;
    return h;
}

HDC gdi_window_dc(wnd *w, int client, const rect_t *clip_client)
{
    HDC h = new_dc(0, w->hwnd, client);
    dcs *d = dc_of(h);
    if (!d) return NULL;
    if (clip_client) { d->paint = *clip_client; d->has_paint = 1; }
    if (w->font) d->font = w->font;
    return h;
}

static void free_dc(HDC h)
{
    gobj *o = gget(h, OBJ_DC);
    if (!o) return;
    dcs *d = o->dc;
    if (d->kind == 1) {
        gobj *b = gget(d->bmp, OBJ_BITMAP);
        if (b && b->bmp.sel == h) b->bmp.sel = NULL;
        if (d->default_bmp) { gobj *db = gget(d->default_bmp, OBJ_BITMAP); if (db) { kg_free(db->bmp.bits); db->used = 0; } }
    }
    kg_free(d);
    o->used = 0;
}

void gdi_release_window_dc(HDC h) { free_dc(h); }

static HDC WINAPI GetDC(HWND hwnd)
{
    if (!hwnd) return new_dc(2, NULL, 0);
    wnd *w = wnd_get(hwnd);
    if (!w) return NULL;
    return gdi_window_dc(w, 1, NULL);
}
static int WINAPI ReleaseDC(HWND hwnd, HDC h) { (void)hwnd; dcs *d = dc_of(h); if (!d || d->kind == 1) return 0; free_dc(h); return 1; }

static HBITMAP make_bitmap(int w, int h, u8 *ubits, int topdown);

static HDC WINAPI CreateCompatibleDC(HDC h)
{
    (void)h;
    HDC m = new_dc(1, NULL, 0);
    dcs *d = dc_of(m);
    if (!d) return NULL;
    d->default_bmp = make_bitmap(1, 1, NULL, 1);
    d->bmp = d->default_bmp;
    gobj *b = gget(d->bmp, OBJ_BITMAP);
    if (b) { b->bmp.sel = m; b->pid = 0; }
    return m;
}
static BOOL WINAPI DeleteDC(HDC h) { if (!dc_of(h)) return FALSE; free_dc(h); return TRUE; }

static int WINAPI SaveDC(HDC h)
{
    dcs *d = dc_of(h);
    if (!d || d->nsaved >= 8) return 0;
    dcstate *s = &d->saved[d->nsaved++];
    s->pen = d->pen; s->brush = d->brush; s->font = d->font; s->bmp = d->bmp; s->text = d->text; s->bk = d->bk;
    s->bkmode = d->bkmode; s->align = d->align; s->vpx = d->vpx; s->vpy = d->vpy; s->uclip = d->uclip; s->has_uclip = d->has_uclip;
    return d->nsaved;
}
static BOOL WINAPI RestoreDC(HDC h, int n)
{
    dcs *d = dc_of(h);
    if (!d || !d->nsaved) return FALSE;
    int idx = n < 0 ? d->nsaved + n : n - 1;
    if (idx < 0 || idx >= d->nsaved) return FALSE;
    dcstate *s = &d->saved[idx];
    d->pen = s->pen; d->brush = s->brush; d->font = s->font; d->text = s->text; d->bk = s->bk;
    d->bkmode = s->bkmode; d->align = s->align; d->vpx = s->vpx; d->vpy = s->vpy; d->uclip = s->uclip; d->has_uclip = s->has_uclip;
    d->nsaved = idx;
    return TRUE;
}

/* ==== objects ============================================================ */
static HBRUSH WINAPI CreateSolidBrush(COLORREF c)
{
    gobj *o;
    HBRUSH h = gnew(OBJ_BRUSH, &o);
    if (h) { o->brush.style = 0; o->brush.color = cref2px(c); }
    return h;
}
static HPEN WINAPI CreatePen(int style, int width, COLORREF c)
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

static HFONT WINAPI CreateFontIndirectW(const LOGFONTW *lf)
{
    if (!lf) return NULL;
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
/* bitmaps: always 32 bits per pixel inside */
static HBITMAP make_bitmap(int w, int h, u8 *ubits, int topdown)
{
    if (w <= 0 || h <= 0 || (long long)w * h > 64ll * 1024 * 1024) return NULL;
    gobj *o;
    HBITMAP hb = gnew(OBJ_BITMAP, &o);
    if (!hb) return NULL;
    size_t sz = (size_t)w * h * 4;
    u8 *bits = ubits;
    if (!bits) {
        bits = kg_alloc(sz);
        if (!bits) { o->used = 0; return NULL; }
        memset(bits, 0, sz);
    }
    o->bmp.bits = bits; o->bmp.user_bits = ubits != NULL; o->bmp.bpp = 32;
    o->bmp.s.w = w; o->bmp.s.h = h;
    if (topdown) { o->bmp.s.px = (u32 *)bits; o->bmp.s.stride = w; }
    else { o->bmp.s.px = (u32 *)bits + (size_t)(h - 1) * w; o->bmp.s.stride = -w; }
    return hb;
}

static HBITMAP WINAPI CreateCompatibleBitmap(HDC h, int w, int ht) { (void)h; return make_bitmap(w ? w : 1, ht ? ht : 1, NULL, 1); }
static HBITMAP WINAPI CreateBitmap(int w, int h, UINT planes, UINT bpp, const void *bits)
{
    (void)planes;
    HBITMAP b = make_bitmap(w, h, NULL, 1);
    gobj *o = gget(b, OBJ_BITMAP);
    if (!o || !bits) return b;
    if (bpp == 32) { if (UOK(bits, (size_t)w * h * 4, 0)) memcpy(o->bmp.bits, bits, (size_t)w * h * 4); }
    else if (bpp == 1 && UOK(bits, (size_t)((w + 15) / 16) * 2 * h, 0)) {
        int stride = ((w + 15) / 16) * 2;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                SPX(&o->bmp.s, x, y) = (((const u8 *)bits)[y * stride + x / 8] & (0x80 >> (x & 7))) ? 0xFFFFFF : 0;
    }
    return b;
}

/* A DIB section: its pixels live in the program's memory (user mode
 * allocated them); the kernel touches them only during that program's own
 * system calls. 32 bits per pixel. */
static HBITMAP dib_section(int w, int h, u8 *ubits)
{
    int ht = h < 0 ? -h : h;
    if (w <= 0 || ht <= 0 || !UOK(ubits, (size_t)w * ht * 4, 1)) return NULL;
    HBITMAP b = make_bitmap(w, ht, ubits, h < 0);
    gobj *o = gget(b, OBJ_BITMAP);
    if (o) o->bmp.dib = 1;
    return b;
}

static void obj_free(gobj *o)
{
    if (o->type == OBJ_BITMAP && o->bmp.bits) {
        if (!o->bmp.user_bits) kg_free(o->bmp.bits);       /* DIB section bits belong to the program */
    }
    if (o->type == OBJ_DC || o->type == OBJ_MEMDC) { kg_free(o->dc); }
    o->used = 0;
}

static BOOL WINAPI DeleteObject(HGDIOBJ h)
{
    gobj *o = gget(h, 0);
    if (!o || o->stock) return o != NULL;
    if (o->type == OBJ_DC || o->type == OBJ_MEMDC) return FALSE;
    if (o->type == OBJ_BITMAP && o->bmp.sel) return FALSE;      /* still selected */
    obj_free(o);
    return TRUE;
}

static HGDIOBJ WINAPI SelectObject(HDC hdc, HGDIOBJ h)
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
    case OBJ_REGION: d->uclip = o->rgn; d->has_uclip = 1; return (HGDIOBJ)2;    /* SIMPLEREGION */
    default: return NULL;
    }
    return old;
}

static HGDIOBJ WINAPI GetCurrentObject(HDC hdc, UINT type)
{
    dcs *d = dc_of(hdc);
    if (!d) return NULL;
    switch (type) { case 1: return d->pen; case 2: return d->brush; case 6: return d->font; case 7: return d->bmp; }
    return NULL;
}

static DWORD WINAPI GetObjectType(HGDIOBJ h) { gobj *o = gget(h, 0); return o ? o->type : 0; }

static int WINAPI GetObjectW(HGDIOBJ h, int size, void *out)
{
    gobj *o = gget(h, 0);
    if (!o) return 0;
    switch (o->type) {
    case OBJ_BITMAP: {
        BITMAP b = { 0, o->bmp.s.w, o->bmp.s.h, o->bmp.s.w * 4, 1, 32, o->bmp.dib ? o->bmp.bits : NULL };
        if (!out) return sizeof b;
        int n = size < (int)sizeof b ? size : (int)sizeof b;
        memcpy(out, &b, (size_t)n);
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
        LOGBRUSH lb = { (UINT)(o->brush.style == 1 ? 1 : 0), px2cref(o->brush.color), 0 };
        if (!out) return sizeof lb;
        memcpy(out, &lb, (size_t)(size < (int)sizeof lb ? size : (int)sizeof lb));
        return sizeof lb;
    }
    }
    return 0;
}
/* regions: rectangles only, enough for clipping */
static HRGN WINAPI CreateRectRgn(int l, int t, int r, int b)
{
    gobj *o;
    HRGN h = gnew(OBJ_REGION, &o);
    if (h) o->rgn = mkrect(l, t, r, b);
    return h;
}
static int WINAPI SelectClipRgn(HDC hdc, HRGN rgn)
{
    dcs *d = dc_of(hdc);
    if (!d) return 0;
    gobj *o = gget(rgn, OBJ_REGION);
    if (!o) { d->has_uclip = 0; return 2; }
    d->uclip = o->rgn; d->has_uclip = 1;
    return 2;
}
static int WINAPI IntersectClipRect(HDC hdc, int l, int t, int r, int b)
{
    dcs *d = dc_of(hdc);
    if (!d) return 0;
    rect_t n = mkrect(l, t, r, b);
    d->uclip = d->has_uclip ? r_and(d->uclip, n) : n;
    d->has_uclip = 1;
    return 2;
}
static int WINAPI ExcludeClipRect(HDC hdc, int l, int t, int r, int b) { (void)hdc; (void)l; (void)t; (void)r; (void)b; return 2; }
static int WINAPI GetClipBox(HDC hdc, RECT *out)
{
    dcs *d = dc_of(hdc);
    surf_t *s; rect_t clip; int ox, oy;
    if (!resolve(d, &s, &clip, &ox, &oy)) { memset(out, 0, sizeof *out); return 0; }
    *(rect_t *)out = r_off(clip, -ox, -oy);
    return 2;
}

/* ==== DC attributes ====================================================== */
static COLORREF WINAPI SetTextColor(HDC h, COLORREF c) { dcs *d = dc_of(h); if (!d) return 0xFFFFFFFF; COLORREF o = px2cref(d->text); d->text = cref2px(c); return o; }
static COLORREF WINAPI GetTextColor(HDC h) { dcs *d = dc_of(h); return d ? px2cref(d->text) : 0; }
static COLORREF WINAPI SetBkColor(HDC h, COLORREF c) { dcs *d = dc_of(h); if (!d) return 0xFFFFFFFF; COLORREF o = px2cref(d->bk); d->bk = cref2px(c); return o; }
static COLORREF WINAPI GetBkColor(HDC h) { dcs *d = dc_of(h); return d ? px2cref(d->bk) : 0; }
static int WINAPI SetBkMode(HDC h, int m) { dcs *d = dc_of(h); if (!d) return 0; int o = d->bkmode; d->bkmode = m; return o; }
static int WINAPI GetBkMode(HDC h) { dcs *d = dc_of(h); return d ? d->bkmode : 0; }
static UINT WINAPI SetTextAlign(HDC h, UINT a) { dcs *d = dc_of(h); if (!d) return 0xFFFFFFFF; UINT o = (UINT)d->align; d->align = (int)a; return o; }
static UINT WINAPI GetTextAlign(HDC h) { dcs *d = dc_of(h); return d ? (UINT)d->align : 0; }
static COLORREF WINAPI SetDCBrushColor(HDC h, COLORREF c) { dcs *d = dc_of(h); if (!d) return 0xFFFFFFFF; COLORREF o = px2cref(d->dcbrush); d->dcbrush = cref2px(c); return o; }
static COLORREF WINAPI SetDCPenColor(HDC h, COLORREF c) { dcs *d = dc_of(h); if (!d) return 0xFFFFFFFF; COLORREF o = px2cref(d->dcpen); d->dcpen = cref2px(c); return o; }
static int WINAPI SetROP2(HDC h, int r) { dcs *d = dc_of(h); if (!d) return 0; int o = d->rop2; d->rop2 = r; return o; }
static int WINAPI GetROP2(HDC h) { dcs *d = dc_of(h); return d ? d->rop2 : 0; }
static BOOL WINAPI SetViewportOrgEx(HDC h, int x, int y, POINT *old)
{
    dcs *d = dc_of(h);
    if (!d) return FALSE;
    if (old) { old->x = d->vpx; old->y = d->vpy; }
    d->vpx = x; d->vpy = y;
    return TRUE;
}
static BOOL WINAPI OffsetViewportOrgEx(HDC h, int x, int y, POINT *old)
{
    dcs *d = dc_of(h);
    if (!d) return FALSE;
    if (old) { old->x = d->vpx; old->y = d->vpy; }
    d->vpx += x; d->vpy += y;
    return TRUE;
}
static BOOL WINAPI SetWindowOrgEx(HDC h, int x, int y, POINT *old)
{
    dcs *d = dc_of(h);
    if (!d) return FALSE;
    if (old) { old->x = -d->vpx; old->y = -d->vpy; }
    d->vpx = -x; d->vpy = -y;
    return TRUE;
}
static BOOL WINAPI GetCurrentPositionEx(HDC h, POINT *p) { dcs *d = dc_of(h); if (!d || !p) return FALSE; p->x = d->curx; p->y = d->cury; return TRUE; }

static int WINAPI GetDeviceCaps(HDC h, int i)
{
    (void)h;
    const fb_info_t *fb = fb_get();
    int W = g_scr_w ? g_scr_w : fb ? (int)fb->width : 1024, H = g_scr_h ? g_scr_h : fb ? (int)fb->height : 768;
    switch (i) {
    case 2: return 1;                /* TECHNOLOGY: DT_RASDISPLAY */
    case 4: return W * 254 / 960;    /* HORZSIZE (mm at 96 dpi) */
    case 6: return H * 254 / 960;
    case 8: return W;                /* HORZRES */
    case 10: return H;               /* VERTRES */
    case 12: return 32;              /* BITSPIXEL */
    case 14: return 1;               /* PLANES */
    case 24: return -1;              /* NUMCOLORS */
    case 38: return 0x7E99;          /* RASTERCAPS: bitblt, stretchblt, DIBs... */
    case 88: case 90: return 96;     /* LOGPIXELSX/Y */
    case 116: return 60;             /* VREFRESH */
    case 117: case 118: return W;    /* DESKTOPVERTRES etc. (approx) */
    }
    return 0;
}

/* ==== drawing ============================================================ */
#define DC_PREP(hdc) \
    dcs *d = dc_of(hdc); surf_t *s; rect_t clip; int ox, oy; \
    if (!resolve(d, &s, &clip, &ox, &oy)) return 0;

static int pen_info(dcs *d, u32 *c, int *w)
{
    gobj *p = gget(d->pen, OBJ_PEN);
    if (!p || p->pen.style == 5) return 0;
    *c = p->pen.style == 9 ? d->dcpen : p->pen.color;
    *w = p->pen.width;
    return 1;
}
static int brush_info(dcs *d, HBRUSH b, u32 *c)
{
    gobj *o = gget(brush_handle(b), OBJ_BRUSH);
    if (!o || o->brush.style == 1) return 0;
    *c = o->brush.style == 9 ? d->dcbrush : o->brush.color;
    return 1;
}

static int WINAPI FillRect(HDC hdc, const RECT *r, HBRUSH b)
{
    DC_PREP(hdc);
    u32 c;
    if (!r || !brush_info(d, b, &c)) return 0;
    rect_t a = r_off(*(const rect_t *)r, ox, oy);
    g_fill(s, clip, a, c);
    touched(d, a, clip);
    return 1;
}

static int WINAPI FrameRect(HDC hdc, const RECT *r, HBRUSH b)
{
    DC_PREP(hdc);
    u32 c;
    if (!r || !brush_info(d, b, &c)) return 0;
    rect_t a = r_off(*(const rect_t *)r, ox, oy);
    g_frame(s, clip, a, c);
    touched(d, a, clip);
    return 1;
}

static BOOL WINAPI InvertRect(HDC hdc, const RECT *r)
{
    DC_PREP(hdc);
    if (!r) return FALSE;
    rect_t a = r_and(r_off(*(const rect_t *)r, ox, oy), clip);
    for (int y = a.t; y < a.b; y++) for (int x = a.l; x < a.r; x++) SPX(s, x, y) ^= 0xFFFFFF;
    touched(d, a, clip);
    return TRUE;
}

static BOOL WINAPI DrawFocusRect(HDC hdc, const RECT *r)
{
    DC_PREP(hdc);
    if (!r) return FALSE;
    rect_t a = r_off(*(const rect_t *)r, ox, oy);
    rect_t c = r_and(a, clip);
    for (int x = a.l; x < a.r; x += 2) {
        if (x >= c.l && x < c.r && a.t >= c.t && a.t < c.b) SPX(s, x, a.t) ^= 0xFFFFFF;
        if (x >= c.l && x < c.r && a.b - 1 >= c.t && a.b - 1 < c.b) SPX(s, x, a.b - 1) ^= 0xFFFFFF;
    }
    for (int y = a.t + 2; y < a.b - 1; y += 2) {
        if (y >= c.t && y < c.b && a.l >= c.l && a.l < c.r) SPX(s, a.l, y) ^= 0xFFFFFF;
        if (y >= c.t && y < c.b && a.r - 1 >= c.l && a.r - 1 < c.r) SPX(s, a.r - 1, y) ^= 0xFFFFFF;
    }
    touched(d, a, clip);
    return TRUE;
}

/* DrawEdge: flat Windows 11 style, a light and a dark line */
static BOOL WINAPI DrawEdge(HDC hdc, RECT *r, UINT edge, UINT flags)
{
    DC_PREP(hdc);
    if (!r) return FALSE;
    rect_t a = r_off(*(const rect_t *)r, ox, oy);
    int sunken = (edge & 0xA) != 0;
    u32 lt = sunken ? 0xA0948A : 0xFFFFFF, rb = sunken ? 0xFFFFFF : 0xA0948A;
    if (flags & 1) g_fill(s, clip, mkrect(a.l, a.t, a.l + 1, a.b), lt);
    if (flags & 2) g_fill(s, clip, mkrect(a.l, a.t, a.r, a.t + 1), lt);
    if (flags & 4) g_fill(s, clip, mkrect(a.r - 1, a.t, a.r, a.b), rb);
    if (flags & 8) g_fill(s, clip, mkrect(a.l, a.b - 1, a.r, a.b), rb);
    if (flags & 0x2000) { r->left++; r->top++; r->right--; r->bottom--; }    /* BF_ADJUST */
    touched(d, a, clip);
    return TRUE;
}

static BOOL WINAPI MoveToEx(HDC hdc, int x, int y, POINT *old)
{
    dcs *d = dc_of(hdc);
    if (!d) return FALSE;
    if (old) { old->x = d->curx; old->y = d->cury; }
    d->curx = x; d->cury = y;
    return TRUE;
}

static void line_px(dcs *d, surf_t *s, rect_t clip, int x0, int y0, int x1, int y1)
{
    u32 c; int w;
    if (!pen_info(d, &c, &w)) return;
    if (d->rop2 == 7 || d->rop2 == 6) {                 /* R2_XORPEN / R2_NOT: rubber bands */
        int dx = x1 - x0 > 0 ? x1 - x0 : x0 - x1, dy = y1 - y0 > 0 ? y1 - y0 : y0 - y1, n = dx > dy ? dx : dy;
        for (int i = 0; i < n; i++) {
            int x = x0 + (x1 - x0) * i / n, y = y0 + (y1 - y0) * i / n;
            if (r_has(&clip, x, y)) SPX(s, x, y) ^= (d->rop2 == 6 ? 0xFFFFFF : c);
        }
    } else g_line(s, clip, x0, y0, x1, y1, c, w);
    int hw = w / 2 + 1;
    touched(d, mkrect(rmin(x0, x1) - hw, rmin(y0, y1) - hw, rmax(x0, x1) + hw + 1, rmax(y0, y1) + hw + 1), clip);
}

static BOOL WINAPI LineTo(HDC hdc, int x, int y)
{
    DC_PREP(hdc);
    line_px(d, s, clip, d->curx + ox, d->cury + oy, x + ox, y + oy);
    d->curx = x; d->cury = y;
    return TRUE;
}

static BOOL WINAPI Polyline(HDC hdc, const POINT *p, int n)
{
    DC_PREP(hdc);
    for (int i = 1; i < n; i++) line_px(d, s, clip, p[i - 1].x + ox, p[i - 1].y + oy, p[i].x + ox, p[i].y + oy);
    return TRUE;
}
static BOOL WINAPI PolylineTo(HDC hdc, const POINT *p, DWORD n)
{
    for (DWORD i = 0; i < n; i++) LineTo(hdc, p[i].x, p[i].y);
    return TRUE;
}

static BOOL WINAPI Polygon(HDC hdc, const POINT *p, int n)
{
    DC_PREP(hdc);
    if (n < 2) return FALSE;
    u32 bc;
    if (brush_info(d, d->brush, &bc)) {
        int miny = p[0].y, maxy = p[0].y;
        for (int i = 1; i < n; i++) { miny = rmin(miny, p[i].y); maxy = rmax(maxy, p[i].y); }
        int xs[256];
        for (int y = miny; y < maxy; y++) {
            int k = 0;
            float yy = y + 0.5f;
            for (int i = 0; i < n && k < 256; i++) {
                const POINT *a = &p[i], *b = &p[(i + 1) % n];
                if ((a->y <= yy && b->y > yy) || (b->y <= yy && a->y > yy))
                    xs[k++] = (int)(a->x + (yy - a->y) * (b->x - a->x) / (float)(b->y - a->y) + 0.5f);
            }
            for (int i = 1; i < k; i++) for (int j = i; j > 0 && xs[j] < xs[j - 1]; j--) { int t = xs[j]; xs[j] = xs[j - 1]; xs[j - 1] = t; }
            for (int i = 0; i + 1 < k; i += 2) g_fill(s, clip, mkrect(xs[i] + ox, y + oy, xs[i + 1] + ox, y + oy + 1), bc);
        }
        int minx = p[0].x, maxx = p[0].x;
        for (int i = 1; i < n; i++) { minx = rmin(minx, p[i].x); maxx = rmax(maxx, p[i].x); }
        touched(d, mkrect(minx + ox, miny + oy, maxx + ox + 1, maxy + oy + 1), clip);
    }
    for (int i = 0; i < n; i++) line_px(d, s, clip, p[i].x + ox, p[i].y + oy, p[(i + 1) % n].x + ox, p[(i + 1) % n].y + oy);
    return TRUE;
}

static BOOL WINAPI Rectangle(HDC hdc, int l, int t, int r, int b)
{
    DC_PREP(hdc);
    rect_t a = r_off(mkrect(l, t, r, b), ox, oy);
    u32 bc, pc; int pw;
    int pen = pen_info(d, &pc, &pw);
    if (brush_info(d, d->brush, &bc)) g_fill(s, clip, pen ? mkrect(a.l + 1, a.t + 1, a.r - 1, a.b - 1) : a, bc);
    if (pen) for (int i = 0; i < pw && a.r - a.l > 2 * i && a.b - a.t > 2 * i; i++) g_frame(s, clip, mkrect(a.l + i, a.t + i, a.r - i, a.b - i), pc);
    touched(d, a, clip);
    return TRUE;
}

static BOOL WINAPI RoundRect(HDC hdc, int l, int t, int r, int b, int w, int h)
{
    DC_PREP(hdc);
    (void)h;
    rect_t a = r_off(mkrect(l, t, r, b), ox, oy);
    u32 bc, pc; int pw;
    if (brush_info(d, d->brush, &bc)) g_fill_round(s, clip, a, w / 2, bc);
    if (pen_info(d, &pc, &pw)) g_frame_round(s, clip, a, w / 2, pc);
    touched(d, a, clip);
    return TRUE;
}

static BOOL WINAPI Ellipse(HDC hdc, int l, int t, int r, int b)
{
    DC_PREP(hdc);
    rect_t a = r_off(mkrect(l, t, r, b), ox, oy);
    u32 bc = 0, pc = 0; int pw = 1;
    int fill = brush_info(d, d->brush, &bc), pen = pen_info(d, &pc, &pw);
    g_ellipse(s, clip, a, fill, bc, pen, pc, pw);
    touched(d, a, clip);
    return TRUE;
}

static COLORREF WINAPI SetPixel(HDC hdc, int x, int y, COLORREF c)
{
    DC_PREP(hdc);
    x += ox; y += oy;
    if (!r_has(&clip, x, y)) return (COLORREF)-1;
    SPX(s, x, y) = cref2px(c);
    touched(d, mkrect(x, y, x + 1, y + 1), clip);
    return c;
}
static COLORREF WINAPI GetPixel(HDC hdc, int x, int y)
{
    dcs *d = dc_of(hdc); surf_t *s; rect_t clip; int ox, oy;
    if (!resolve_src(d, &s, &clip, &ox, &oy)) return 0xFFFFFFFF;
    x += ox; y += oy;
    if (x < 0 || y < 0 || x >= s->w || y >= s->h) return 0xFFFFFFFF;
    return px2cref(SPX(s, x, y));
}

/* raster operations on one pixel: s = source, p = pattern (brush), d = destination */
static u32 rop3(DWORD rop, u32 sp, u32 pp, u32 dp)
{
    switch (rop) {
    case 0x00CC0020: return sp;              /* SRCCOPY */
    case 0x00EE0086: return sp | dp;         /* SRCPAINT */
    case 0x008800C6: return sp & dp;         /* SRCAND */
    case 0x00660046: return sp ^ dp;         /* SRCINVERT */
    case 0x00330008: return ~sp & 0xFFFFFF;  /* NOTSRCCOPY */
    case 0x00440328: return sp & ~dp & 0xFFFFFF;   /* SRCERASE */
    case 0x00F00021: return pp;              /* PATCOPY */
    case 0x005A0049: return pp ^ dp;         /* PATINVERT */
    case 0x00550009: return ~dp & 0xFFFFFF;  /* DSTINVERT */
    case 0x00000042: return 0;               /* BLACKNESS */
    case 0x00FF0062: return 0xFFFFFF;        /* WHITENESS */
    case 0x00C000CA: return sp & pp;         /* MERGECOPY */
    case 0x00BB0226: return (~sp & 0xFFFFFF) | dp;  /* MERGEPAINT */
    }
    return sp;
}

static BOOL WINAPI PatBlt(HDC hdc, int x, int y, int w, int h, DWORD rop)
{
    DC_PREP(hdc);
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    rect_t a = r_and(r_off(mkrect(x, y, x + w, y + h), ox, oy), clip);
    u32 pc = 0;
    brush_info(d, d->brush, &pc);
    if (rop == 0x00F00021) g_fill(s, clip, a, pc);
    else for (int yy = a.t; yy < a.b; yy++) for (int xx = a.l; xx < a.r; xx++) SPX(s, xx, yy) = rop3(rop, 0, pc, SPX(s, xx, yy)) & 0xFFFFFF;
    touched(d, a, clip);
    return TRUE;
}

static BOOL blit(dcs *dd, surf_t *ds, rect_t dclip, int dx, int dy, int w, int h, const surf_t *ss, int sx, int sy, DWORD rop, u32 pat)
{
    rect_t a = r_and(mkrect(dx, dy, dx + w, dy + h), dclip);
    a = r_and(a, mkrect(dx - sx, dy - sy, dx - sx + ss->w, dy - sy + ss->h));
    if (r_empty(&a)) return TRUE;
    int n = a.r - a.l;
    int down = (ds == ss) && (a.t > a.t - dy + sy);      /* overlapping copy downwards: bottom-up */
    for (int k = 0; k < a.b - a.t; k++) {
        int y = down ? a.b - 1 - k : a.t + k;
        const u32 *sp = &SPX(ss, a.l - dx + sx, y - dy + sy);
        u32 *dp = &SPX(ds, a.l, y);
        if (rop == 0x00CC0020) memmove(dp, sp, (size_t)n * 4);
        else for (int i = 0; i < n; i++) dp[i] = rop3(rop, sp[i] & 0xFFFFFF, pat, dp[i]) & 0xFFFFFF;
    }
    touched(dd, a, dclip);
    return TRUE;
}

static BOOL WINAPI BitBlt(HDC hdc, int x, int y, int w, int h, HDC src, int sx, int sy, DWORD rop)
{
    DC_PREP(hdc);
    u32 pat = 0;
    brush_info(d, d->brush, &pat);
    if (!src || rop == 0x00F00021 || rop == 0x42 || rop == 0x00FF0062 || rop == 0x00550009 || rop == 0x005A0049) return PatBlt(hdc, x, y, w, h, rop);
    dcs *sd = dc_of(src); surf_t *ss; rect_t sclip; int sox, soy;
    if (!resolve_src(sd, &ss, &sclip, &sox, &soy)) return FALSE;
    return blit(d, s, clip, x + ox, y + oy, w, h, ss, sx + sox, sy + soy, rop, pat);
}

static BOOL WINAPI StretchBlt(HDC hdc, int x, int y, int w, int h, HDC src, int sx, int sy, int sw, int sh, DWORD rop)
{
    if (w == sw && h == sh) return BitBlt(hdc, x, y, w, h, src, sx, sy, rop);
    DC_PREP(hdc);
    dcs *sd = dc_of(src); surf_t *ss; rect_t sclip; int sox, soy;
    if (!resolve_src(sd, &ss, &sclip, &sox, &soy)) return FALSE;
    rect_t dr = mkrect(x + ox, y + oy, x + ox + w, y + oy + h);
    g_stretch(s, clip, dr, ss, mkrect(sx + sox, sy + soy, sx + sox + sw, sy + soy + sh));
    touched(d, mkrect(rmin(dr.l, dr.r), rmin(dr.t, dr.b), rmax(dr.l, dr.r), rmax(dr.t, dr.b)), clip);
    return TRUE;
}

/* A DIB in program memory as a temporary 32-bit surface (converted if it is 8 or 24 bits). */
static int dib_surface(const void *bits, const BITMAPINFO *bi, surf_t *out, u32 **tmp)
{
    const BITMAPINFOHEADER *bh = &bi->bmiHeader;
    int w = bh->biWidth, h = bh->biHeight < 0 ? -bh->biHeight : bh->biHeight, topdown = bh->biHeight < 0;
    *tmp = NULL;
    if (w <= 0 || h <= 0 || !bits) return 0;
    if (bh->biBitCount == 32) {
        out->w = w; out->h = h;
        out->px = topdown ? (u32 *)bits : (u32 *)bits + (size_t)(h - 1) * w;
        out->stride = topdown ? w : -w;
        return 1;
    }
    if (bh->biBitCount != 24 && bh->biBitCount != 8 && bh->biBitCount != 16) return 0;
    u32 *t = kg_alloc((size_t)w * h * 4);
    if (!t) return 0;
    int stride = ((w * bh->biBitCount + 31) / 32) * 4;
    const RGBQUAD *pal = bi->bmiColors;
    for (int y = 0; y < h; y++) {
        const u8 *row = (const u8 *)bits + (size_t)(topdown ? y : h - 1 - y) * stride;
        u32 *o = t + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            if (bh->biBitCount == 24) o[x] = (u32)row[3 * x + 2] << 16 | (u32)row[3 * x + 1] << 8 | row[3 * x];
            else if (bh->biBitCount == 16) { u16 v = ((const u16 *)row)[x]; o[x] = ((v >> 10) & 31) << 19 | ((v >> 5) & 31) << 11 | (v & 31) << 3; }
            else { const RGBQUAD *q = &pal[row[x]]; o[x] = (u32)q->r << 16 | (u32)q->g << 8 | q->b; }
        }
    }
    out->px = t; out->w = w; out->h = h; out->stride = w;
    *tmp = t;
    return 1;
}

static int WINAPI StretchDIBits(HDC hdc, int x, int y, int w, int h, int sx, int sy, int sw, int sh,
                                const void *bits, const BITMAPINFO *bi, UINT usage, DWORD rop)
{
    (void)usage; (void)rop;
    DC_PREP(hdc);
    surf_t src; u32 *tmp;
    if (!bi || !dib_surface(bits, bi, &src, &tmp)) return 0;
    if (bi->bmiHeader.biHeight > 0) sy = src.h - sy - sh;          /* bottom-up: y counts from the bottom */
    rect_t dr = mkrect(x + ox, y + oy, x + ox + w, y + oy + h);
    if (w == sw && h == sh) g_blit(s, clip, dr.l, dr.t, &src, sx, sy, w, h);
    else g_stretch(s, clip, dr, &src, mkrect(sx, sy, sx + sw, sy + sh));
    touched(d, mkrect(rmin(dr.l, dr.r), rmin(dr.t, dr.b), rmax(dr.l, dr.r), rmax(dr.t, dr.b)), clip);
    kg_free(tmp);
    return h < 0 ? -h : h;
}

static int WINAPI SetDIBitsToDevice(HDC hdc, int x, int y, DWORD w, DWORD h, int sx, int sy, UINT start, UINT lines,
                                    const void *bits, const BITMAPINFO *bi, UINT usage)
{
    (void)usage; (void)start;
    DC_PREP(hdc);
    surf_t src; u32 *tmp;
    if (!bi || !dib_surface(bits, bi, &src, &tmp)) return 0;
    int sy_top = bi->bmiHeader.biHeight > 0 ? src.h - sy - (int)h : sy;
    g_blit(s, clip, x + ox, y + oy, &src, sx, sy_top, (int)w, (int)h);
    touched(d, mkrect(x + ox, y + oy, x + ox + (int)w, y + oy + (int)h), clip);
    kg_free(tmp);
    return (int)lines;
}

static int WINAPI GetDIBits(HDC hdc, HBITMAP hb, UINT start, UINT lines, void *bits, BITMAPINFO *bi, UINT usage)
{
    (void)hdc; (void)usage;
    gobj *o = gget(hb, OBJ_BITMAP);
    if (!o || !bi) return 0;
    BITMAPINFOHEADER *bh = &bi->bmiHeader;
    if (!bits) {
        bh->biWidth = o->bmp.s.w; bh->biHeight = o->bmp.s.h; bh->biPlanes = 1; bh->biBitCount = 32;
        bh->biCompression = 0; bh->biSizeImage = (DWORD)(o->bmp.s.w * o->bmp.s.h * 4);
        return 1;
    }
    if (bh->biBitCount != 32) return 0;
    int w = o->bmp.s.w, h = o->bmp.s.h, topdown = bh->biHeight < 0;
    UINT n = 0;
    for (UINT i = start; i < start + lines && (int)i < h; i++, n++) {
        int srow = topdown ? (int)i : h - 1 - (int)i;
        memcpy((u32 *)bits + (size_t)(i - start) * w, &SPX(&o->bmp.s, 0, srow), (size_t)w * 4);
    }
    return (int)n;
}

static int WINAPI SetDIBits(HDC hdc, HBITMAP hb, UINT start, UINT lines, const void *bits, const BITMAPINFO *bi, UINT usage)
{
    (void)hdc; (void)usage; (void)start;
    gobj *o = gget(hb, OBJ_BITMAP);
    surf_t src; u32 *tmp;
    if (!o || !bi || !dib_surface(bits, bi, &src, &tmp)) return 0;
    g_blit(&o->bmp.s, mkrect(0, 0, o->bmp.s.w, o->bmp.s.h), 0, 0, &src, 0, 0, src.w, src.h);
    kg_free(tmp);
    return (int)lines;
}

/* ==== text =============================================================== */
static const gfont *dc_font(dcs *d) { return gdi_font_of(d->font); }

/* opts: ETO_*; ETO_GLYPH_INDEX: t are glyph ids of the font's own face. dx: advances (per unit or glyph), off: x, y per glyph */
static BOOL text_out(HDC hdc, int x, int y, UINT opts, const RECT *rc, const wchar *t, int n, const int *dx, const int *off)
{
    DC_PREP(hdc);
    const gfont *f = dc_font(d);
    if (d->align & 1) { x = d->curx; y = d->cury; }       /* TA_UPDATECP */
    finst *gin = opts & 0x10 ? font_resolve(f) : NULL;
    int w = 0, hgt = g_font_h(f);
    if (dx) for (int i = 0; i < n; i++) w += dx[i];
    else w = gin ? font_glyphs(NULL, clip, 0, 0, t, n, gin, 0, NULL, NULL) : g_text_w(f, t, n);
    int ha = d->align & 6, va = d->align & 24;
    if (ha == 6) x -= w / 2; else if (ha == 2) x -= w;
    if (va == 8) y -= hgt; else if (va == 24) y -= g_font_ascent(f);
    rect_t box = r_off(mkrect(x, y, x + w, y + hgt), ox, oy);
    rect_t tclip = clip;
    if (rc && (opts & 4)) tclip = r_and(clip, r_off(*(const rect_t *)rc, ox, oy));       /* ETO_CLIPPED */
    if (rc && (opts & 2)) { rect_t o = r_off(*(const rect_t *)rc, ox, oy); g_fill(s, tclip, o, d->bk); touched(d, o, tclip); }   /* ETO_OPAQUE */
    if (d->bkmode == 2 && !(rc && (opts & 2))) g_fill(s, tclip, box, d->bk);
    if (gin) font_glyphs(s, tclip, box.l, box.t, t, n, gin, d->text, dx, off);
    else g_text_ex(s, tclip, box.l, box.t, t, n, f, d->text, (opts & 0x80) || (d->align & 0x100) ? TL_RTL : 0, dx);   /* ETO_RTLREADING, TA_RTLREADING */
    if (d->align & 1) d->curx += w;
    touched(d, box, tclip);
    return TRUE;
}

static BOOL WINAPI ExtTextOutW(HDC hdc, int x, int y, UINT opts, const RECT *rc, const wchar *t, UINT n, const int *dx)
{
    if (!t || !n) {
        if (rc && (opts & 2)) { DC_PREP(hdc); rect_t o = r_off(*(const rect_t *)rc, ox, oy); g_fill(s, clip, o, d->bk); touched(d, o, clip); }
        return TRUE;
    }
    return text_out(hdc, x, y, opts, rc, t, (int)n, dx, NULL);
}
static BOOL WINAPI GetTextExtentPoint32W(HDC hdc, const wchar *t, int n, SIZE *sz)
{
    dcs *d = dc_of(hdc);
    const gfont *f = d ? dc_font(d) : &g_font_ui;
    if (!sz) return FALSE;
    sz->cx = t ? g_text_w(f, t, n) : 0;
    sz->cy = g_font_h(f);
    return TRUE;
}
static BOOL WINAPI GetTextMetricsW(HDC hdc, TEXTMETRICW *tm)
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
static int WINAPI GetTextFaceW(HDC hdc, int n, wchar *out)
{
    dcs *d = dc_of(hdc);
    const gfont *f = d ? dc_font(d) : &g_font_ui;
    finst *in = font_resolve(f);
    const char *name = in ? font_family(in) : f->fixed ? "Portals Mono" : "Portals UI";
    if (out && n > 0) a2w(name, out, n);
    return (int)strlen(name) + 1;
}
static BOOL WINAPI GetCharWidth32W(HDC hdc, UINT first, UINT last, int *out)
{
    dcs *d = dc_of(hdc);
    const gfont *f = d ? dc_font(d) : &g_font_ui;
    for (UINT c = first; c <= last; c++) out[c - first] = g_char_w(f, c);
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
#define DT_CALCRECT 0x400
#define DT_NOPREFIX 0x800
#define DT_END_ELLIPSIS 0x8000
#define DT_RTLREADING 0x20000

static int WINAPI DrawTextW(HDC hdc, const wchar *str, int n, RECT *rc, UINT fmt)
{
    dcs *d = dc_of(hdc);
    if (!d || !str || !rc) return 0;
    if (n < 0) n = wstrlen(str);
    const gfont *f = dc_font(d);
    int lh = g_font_h(f), width = rc->right - rc->left;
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
        if (!(fmt & DT_WORDBREAK) || maxw < width) rc->right = rc->left + maxw;
        rc->bottom = rc->top + total;
        kg_free(t);
        return total;
    }
    surf_t *s; rect_t clip; int ox, oy;
    if (!resolve(d, &s, &clip, &ox, &oy)) { kg_free(t); return 0; }
    rect_t box = r_off(*(rect_t *)rc, ox, oy);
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
        if (d->bkmode == 2) g_fill(s, tclip, mkrect(x, y, x + lw, y + lh), d->bk);
        g_text_ex(s, tclip, x, y, ls, len, f, d->text, (fmt & DT_RTLREADING) || (d->align & 0x100) ? TL_RTL : 0, NULL);
        if (ul >= starts[k] && ul < starts[k] + lens[k]) {
            int ux = x + g_text_w(f, ls, ul - starts[k]), uy, uth, sty;
            g_font_lines(f, &uy, &uth, &sty);
            int cw = g_text_w(f, ls + (ul - starts[k]), (ls[ul - starts[k]] >= 0xD800 && ls[ul - starts[k]] < 0xDC00) ? 2 : 1);
            g_fill(s, tclip, mkrect(ux, y + uy, ux + cw - 1, y + uy + uth), d->text);
        }
        touched(d, mkrect(x, y, x + lw, y + lh), tclip);
    }
    kg_free(t);
    return total;
}

/* ScrollWindow: move the client pixels, invalidate what was uncovered */
static BOOL WINAPI ScrollWindow(HWND h, int dx, int dy, const RECT *r, const RECT *clip)
{
    (void)r; (void)clip;
    wnd *w = wnd_get(h);
    if (!w) return FALSE;
    HDC dc = GetDC(h);
    dcs *d = dc_of(dc);
    surf_t *s; rect_t c; int ox, oy;
    if (resolve(d, &s, &c, &ox, &oy)) {
        int cw = c.r - c.l, ch = c.b - c.t;
        blit(d, s, c, c.l + dx, c.t + dy, cw, ch, s, c.l, c.t, 0x00CC0020, 0);
        rect_t inv;
        if (dy > 0) inv = mkrect(0, 0, cw, dy); else if (dy < 0) inv = mkrect(0, ch + dy, cw, ch);
        else if (dx > 0) inv = mkrect(0, 0, dx, ch); else inv = mkrect(cw + dx, 0, cw, ch);
        wnd_invalidate(w, &inv, 1);
    }
    ReleaseDC(h, dc);
    return TRUE;
}

/* ==== the end of a program =============================================== */
void gdi_process_exit(u32 pid)
{
    for (int i = 1; i < MAXG; i++) {
        gobj *o = &gtab[i];
        if (!o->used || o->stock || o->pid != pid) continue;
        obj_free(o);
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
    if (kind == 2 || !hwnd) r = new_dc(2, NULL, 0);
    else {
        wnd *w = wnd_get(hwnd);
        if (w) r = gdi_window_dc(w, kind == 0, NULL);
    }
    W32_UNLOCK();
    return (u64)r;
}
static u64 k_ReleaseDC(HDC h) { W32_LOCK(); int r = ReleaseDC(NULL, h); W32_UNLOCK(); return (u64)r; }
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

static u64 k_CreateObj(int kind, u64 a, u64 b, u64 c, u64 d)
{
    LOGFONTW lf;
    RECT rc;
    if (kind == CO_FONT) { if (!UOK(a, sizeof lf, 0)) return 0; memcpy(&lf, (void *)a, sizeof lf); }
    if (kind == CO_RGN) { if (!UOK(a, sizeof rc, 0)) return 0; memcpy(&rc, (void *)a, sizeof rc); }
    W32_LOCK();
    HGDIOBJ r = NULL;
    switch (kind) {
    case CO_BRUSH: r = a == 1 ? GetStockObject(5) : CreateSolidBrush((COLORREF)b); break;
    case CO_PEN: r = CreatePen((int)a, (int)b, (COLORREF)c); break;
    case CO_FONT: r = CreateFontIndirectW(&lf); break;
    case CO_BITMAP: r = CreateBitmap((int)a, (int)b, 1, (UINT)c, (const void *)d); break;
    case CO_COMPAT_BITMAP: r = CreateCompatibleBitmap(NULL, (int)a, (int)b); break;
    case CO_DIB: r = dib_section((int)a, (int)b, (u8 *)c); break;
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
static u64 k_ObjInfo(int op, HGDIOBJ h, UINT kind, void *rp)
{
    W32_LOCK();
    u64 r;
    if (op == 3 || op == 4) {                               /* a region's rectangle: read it, change it; kind = RECT * is in the last argument */
        W32_UNLOCK();
        rect_t rc;
        if (op == 4 && (!UOK((u64)rp, sizeof rc, 0) || copy_from_user(&rc, rp, sizeof rc))) return 0;
        W32_LOCK();
        gobj *o = gget(h, OBJ_REGION);
        if (o && op == 4) o->rgn = rc;
        if (o) rc = o->rgn;
        W32_UNLOCK();
        return o && (op == 4 || !copy_to_user(rp, &rc, sizeof rc));
    }
    if (op == 2) { dcs *d = dc_of((HDC)h); r = (d && d->kind == 0) ? (u64)d->hwnd : 0; }      /* WindowFromDC (opengl32: the window of a DC) */
    else r = op == 0 ? (u64)GetObjectType(h) : (u64)GetCurrentObject((HDC)h, kind);
    W32_UNLOCK();
    return r;
}

static u64 k_DCAttr(HDC hdc, int op, u64 a, u64 b, POINT *out)
{
    POINT p = { 0, 0 };
    u64 r = 0;
    W32_LOCK();
    switch (op) {
    case DA_TEXTCOLOR: r = SetTextColor(hdc, (COLORREF)a); break;
    case DA_BKCOLOR: r = SetBkColor(hdc, (COLORREF)a); break;
    case DA_BKMODE: r = (u64)SetBkMode(hdc, (int)a); break;
    case DA_TEXTALIGN: r = SetTextAlign(hdc, (UINT)a); break;
    case DA_DCBRUSH: r = SetDCBrushColor(hdc, (COLORREF)a); break;
    case DA_DCPEN: r = SetDCPenColor(hdc, (COLORREF)a); break;
    case DA_ROP2: r = (u64)SetROP2(hdc, (int)a); break;
    case DA_GET_TEXTCOLOR: r = GetTextColor(hdc); break;
    case DA_GET_BKCOLOR: r = GetBkColor(hdc); break;
    case DA_GET_BKMODE: r = (u64)GetBkMode(hdc); break;
    case DA_GET_TEXTALIGN: r = GetTextAlign(hdc); break;
    case DA_GET_ROP2: r = (u64)GetROP2(hdc); break;
    case DA_VIEWPORT: r = SetViewportOrgEx(hdc, (int)a, (int)b, &p); break;
    case DA_WINDOWORG: r = SetWindowOrgEx(hdc, (int)a, (int)b, &p); break;
    case DA_OFFSETVIEWPORT: r = OffsetViewportOrgEx(hdc, (int)a, (int)b, &p); break;
    case DA_GETPOS: r = GetCurrentPositionEx(hdc, &p); break;
    case DA_MOVETO: r = MoveToEx(hdc, (int)a, (int)b, &p); break;
    }
    W32_UNLOCK();
    if (out && op >= DA_VIEWPORT && UOK(out, sizeof p, 1)) *out = p;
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
    case 1: r = (u64)IntersectClipRect(hdc, rc.left, rc.top, rc.right, rc.bottom); break;
    case 2: r = (u64)ExcludeClipRect(hdc, rc.left, rc.top, rc.right, rc.bottom); break;
    case 3: r = (u64)GetClipBox(hdc, &rc); break;
    }
    W32_UNLOCK();
    if (op == 3 && UOK(ur, sizeof rc, 1)) memcpy(ur, &rc, sizeof rc);
    return r;
}

static BOOL draw_icon(HDC dc, int x, int y, HICON icon, int size)
{
    surf_t *s; rect_t clip; int ox, oy;
    if (!gdi_dc_target(dc, &s, &clip, &ox, &oy)) return FALSE;
    int kind = ICON_APP;
    switch ((ULONG_PTR)icon & 0xFFFF) {
    case 32513: kind = ICON_ERROR; break; case 32514: kind = ICON_QUESTION; break;
    case 32515: kind = ICON_WARN; break; case 32516: kind = ICON_INFO; break; case 32517: kind = ICON_PORTALS; break;
    }
    g_icon(s, clip, ox + x, oy + y, size > 0 ? size : 32, kind, "A");
    gdi_dc_touched(dc, mkrect(ox + x, oy + y, ox + x + size, oy + y + size));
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
    case DR_POLYGON: r = Polygon(hdc, (const POINT *)args, n / 2); break;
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
    BOOL r = a.stretch ? StretchBlt(a.dst, a.x, a.y, a.w, a.h, a.src, a.sx, a.sy, a.sw, a.sh, a.rop)
                       : BitBlt(a.dst, a.x, a.y, a.w, a.h, a.src, a.sx, a.sy, a.rop);
    W32_UNLOCK();
    return (u64)r;
}

/* the BITMAPINFO of a DIB call (header + up to 256 colours) and the size of its pixels */
static int dib_info(const BITMAPINFO *ubi, u8 *buf, size_t *bits_size, UINT lines)
{
    if (!UOK(ubi, sizeof(BITMAPINFOHEADER), 0)) return 0;
    BITMAPINFOHEADER h;
    memcpy(&h, ubi, sizeof h);
    int colors = h.biBitCount <= 8 ? (h.biClrUsed ? (int)h.biClrUsed : 1 << h.biBitCount) : 0;
    if (colors > 256) colors = 256;
    size_t n = sizeof h + (size_t)colors * 4;
    if (!UOK(ubi, n, 0)) return 0;
    memcpy(buf, ubi, n);
    int ht = h.biHeight < 0 ? -h.biHeight : h.biHeight;
    if (lines && (int)lines < ht) ht = (int)lines;
    *bits_size = (size_t)(((h.biWidth * h.biBitCount + 31) / 32) * 4) * (size_t)ht;
    return h.biWidth > 0 && h.biWidth < 65536 && ht < 65536;
}

static u64 k_DIB(int op, const dib_args *ua)
{
    dib_args a;
    u8 bi[sizeof(BITMAPINFOHEADER) + 256 * 4];
    size_t bsize = 0;
    if (!UOK(ua, sizeof a, 0)) return 0;
    memcpy(&a, ua, sizeof a);
    if (!dib_info(a.bi, bi, &bsize, op == DIB_GETBITS ? a.lines : 0)) return 0;
    int writes = op == DIB_GETBITS;
    if (a.bits && !UOK(a.bits, bsize, writes)) return 0;
    if (op == DIB_GETBITS && !a.bits && !UOK(a.bi, sizeof(BITMAPINFOHEADER), 1)) return 0;
    u64 r = 0;
    W32_LOCK();
    switch (op) {
    case DIB_STRETCH: r = (u64)StretchDIBits(a.hdc, a.x, a.y, a.w, a.h, a.sx, a.sy, a.sw, a.sh, a.bits, (BITMAPINFO *)bi, a.usage, a.rop); break;
    case DIB_TODEVICE: r = (u64)SetDIBitsToDevice(a.hdc, a.x, a.y, (DWORD)a.w, (DWORD)a.h, a.sx, a.sy, a.start, a.lines, a.bits, (BITMAPINFO *)bi, a.usage); break;
    case DIB_GETBITS: r = (u64)GetDIBits(a.hdc, a.bmp, a.start, a.lines, (void *)a.bits, (BITMAPINFO *)bi, a.usage); break;
    case DIB_SETBITS: r = (u64)SetDIBits(a.hdc, a.bmp, a.start, a.lines, a.bits, (BITMAPINFO *)bi, a.usage); break;
    }
    W32_UNLOCK();
    if (op == DIB_GETBITS && !a.bits) memcpy((void *)a.bi, bi, sizeof(BITMAPINFOHEADER));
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
static u64 k_ScrollWindow(HWND h, int dx, int dy) { W32_LOCK(); BOOL r = ScrollWindow(h, dx, dy, NULL, NULL); W32_UNLOCK(); return (u64)r; }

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
    rect_t rr = mkrect(a[0] + ox, a[1] + oy, a[2] + ox, a[3] + oy), tr = rr;
    switch (op) {
    case PD_FILL: g_fill(s, clip, rr, (u32)a[4]); break;
    case PD_BLEND: g_fill_blend(s, clip, rr, (u32)a[4], a[5]); break;
    case PD_FILL_ROUND: g_fill_round(s, clip, rr, a[4], (u32)a[5]); break;
    case PD_FRAME_ROUND: g_frame_round(s, clip, rr, a[4], (u32)a[5]); break;
    case PD_FRAME: g_frame(s, clip, rr, (u32)a[4]); break;
    case PD_CIRCLE16: {
        float cx = a[0] / 16.0f + ox, cy = a[1] / 16.0f + oy, rad = a[2] / 16.0f;
        g_circle_aa(s, clip, cx, cy, rad, (u32)a[3]);
        tr = mkrect((int)(cx - rad - 2), (int)(cy - rad - 2), (int)(cx + rad + 3), (int)(cy + rad + 3));
        break;
    }
    case PD_LINE16: g_line_aa(s, clip, a[0] / 16.0f + ox, a[1] / 16.0f + oy, a[2] / 16.0f + ox, a[3] / 16.0f + oy, (u32)a[4]);
        tr = mkrect(rmin(a[0], a[2]) / 16 + ox - 2, rmin(a[1], a[3]) / 16 + oy - 2, rmax(a[0], a[2]) / 16 + ox + 3, rmax(a[1], a[3]) / 16 + oy + 3);
        break;
    case PD_ICON: g_icon(s, clip, a[0] + ox, a[1] + oy, a[2], a[3], name[0] ? name : "A");
        tr = mkrect(a[0] + ox, a[1] + oy, a[0] + ox + a[2], a[1] + oy + a[2]);
        break;
    case PD_TEXT: {
        const gfont *f = gdi_font_of(d->font);
        int x1 = g_text_ex(s, clip, a[0] + ox, a[1] + oy, t ? t : (const wchar *)L"", t ? n : 0, f, (u32)a[2], a[3] | (d->align & 0x100 ? TL_RTL : 0), NULL);
        tr = mkrect(a[0] + ox, a[1] + oy, x1, a[1] + oy + g_font_h(f));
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
        { NR_ScrollWindow, k_ScrollWindow }, { NR_PortalsDraw, k_PortalsDraw },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) ksyscall_register(t[i].nr, (ksyscall_fn)t[i].fn);
}
