/*
 * image.c - icons, cursors and bitmaps from resources and files (user32):
 * LoadIcon, LoadCursor, LoadBitmap, LoadImage (resource or LR_LOADFROMFILE:
 * .bmp, .ico, .cur), CreateIconFromResource(Ex), LookupIconIdFromDirectory(Ex),
 * DrawIcon(Ex) of such icons, CopyIcon, DestroyIcon / DestroyCursor,
 * GetIconInfo.
 *
 * An icon or cursor read from a resource is an object of this process: its
 * pixels as straight (not premultiplied) ARGB, plus its hot spot. HICON is
 * a pointer to it (process heap; never like CURSOR_TAG / ICON_TAG
 * values of the built-in shapes, which the kernel still draws itself).
 * DrawIconEx scales it to the wanted size and draws it with GdiAlphaBlend.
 * Formats: 1/4/8/24/32-bit DIBs with AND masks, 32-bit with alpha, PNG
 * (png.c). The system's own icons (IDI_*) become such objects too when a
 * program loads them. WM_SETICON and class icons go to the window manager
 * (wnd_icon_changed) for title bars and the taskbar.
 */
#include "u.h"
#include "png.h"

#define IMAGE_BITMAP 0
#define IMAGE_ICON 1
#define IMAGE_CURSOR 2
#define LR_LOADFROMFILE 0x10
#define LR_DEFAULTSIZE 0x40
#define LR_SHARED 0x8000
#define RT_CURSOR 1
#define RT_BITMAP 2
#define RT_ICON 3
#define RT_GROUP_CURSOR 12
#define RT_GROUP_ICON 14

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static void *gdi(const char *n) { return find_export(find_dll("gdi32.dll"), n); }
static void *k32(const char *n) { return find_export(find_dll("kernel32.dll"), n); }

typedef struct uicon {
    u32 magic;
    int w, h, hotx, hoty, is_icon, shared;
    u32 *px;                                  /* w * h straight ARGB, top row first */
    struct uicon *next;
} uicon;
#define UICON_MAGIC 0x4E4F4349u               /* "ICON" */
static uicon *icons;
static ulock_t icon_lock;

int uicon_is(HICON h)
{
    if ((ULONG_PTR)h < 0x10000 || ((ULONG_PTR)h & ~(ULONG_PTR)0xFFFF) == CURSOR_TAG || ((ULONG_PTR)h & ~(ULONG_PTR)0xFFFF) == ICON_TAG) return 0;
    ulock(&icon_lock);
    uicon *i = icons;
    while (i && i != (uicon *)h) i = i->next;
    uunlock(&icon_lock);
    return i != NULL;
}

static uicon *icon_new(int w, int h)
{
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return NULL;
    uicon *i = proc_alloc(sizeof *i);
    u32 *px = proc_alloc((size_t)w * h * 4);
    if (!i || !px) { if (i) proc_free(i); if (px) proc_free(px); return NULL; }
    memset(i, 0, sizeof *i);
    memset(px, 0, (size_t)w * h * 4);
    i->magic = UICON_MAGIC; i->w = w; i->h = h; i->px = px; i->is_icon = 1;
    ulock(&icon_lock);
    i->next = icons; icons = i;
    uunlock(&icon_lock);
    return i;
}

static void icon_free(uicon *i)
{
    ulock(&icon_lock);
    for (uicon **pp = &icons; *pp; pp = &(*pp)->next) if (*pp == i) { *pp = i->next; break; }
    uunlock(&icon_lock);
    i->magic = 0;
    proc_free(i->px);
    proc_free(i);
}

/* ---- DIB decoding: any of 1/4/8/16/24/32 bits per pixel into ARGB ---------------------- */
static int dib_row_bytes(int w, int bpp) { return ((w * bpp + 31) / 32) * 4; }

/* the colour pixels of a DIB (bi = BITMAPINFOHEADER), h rows; out is w*h, top row first */
static int dib_decode(const u8 *bi, u32 size, int h, u32 *out, int *has_alpha)
{
    const BITMAPINFOHEADER *bh = (const BITMAPINFOHEADER *)bi;
    if (size < 40 || bh->biSize < 12 || bh->biSize > size) return -1;
    int w = bh->biWidth, bpp = bh->biBitCount, bottom_up = bh->biHeight > 0;
    if (w <= 0 || w > 4096 || h <= 0 || h > 4096) return -1;
    if (bh->biCompression != 0 && bh->biCompression != 3) return -1;     /* BI_RGB, BI_BITFIELDS */
    u32 ncol = bh->biClrUsed ? bh->biClrUsed : (bpp <= 8 ? 1u << bpp : 0);
    const u8 *pal = bi + bh->biSize;
    u32 masks[3] = { 0x7C00, 0x03E0, 0x001F };
    if (bpp == 32) { masks[0] = 0xFF0000; masks[1] = 0xFF00; masks[2] = 0xFF; }
    if (bh->biCompression == 3) {
        memcpy(masks, pal, 12);
        if (bh->biSize == 40) pal += 12;
    }
    const u8 *bits = pal + (bpp <= 8 ? ncol * 4 : 0);
    int rb = dib_row_bytes(w, bpp);
    if ((u64)(bits - bi) + (u64)rb * h > size) return -1;
    *has_alpha = 0;
    for (int y = 0; y < h; y++) {
        const u8 *row = bits + (size_t)rb * (bottom_up ? h - 1 - y : y);
        u32 *o = out + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            u32 c = 0;
            if (bpp <= 8) {
                u32 idx = bpp == 8 ? row[x] : bpp == 4 ? (row[x / 2] >> ((x & 1) ? 0 : 4)) & 15 : (row[x / 8] >> (7 - (x & 7))) & 1;
                if (idx < ncol) { const u8 *q = pal + idx * 4; c = 0xFF000000u | (u32)q[2] << 16 | (u32)q[1] << 8 | q[0]; }
                else c = 0xFF000000u;
            } else if (bpp == 24) {
                const u8 *q = row + x * 3;
                c = 0xFF000000u | (u32)q[2] << 16 | (u32)q[1] << 8 | q[0];
            } else if (bpp == 32 && bh->biCompression == 0) {
                c = ((const u32 *)row)[x];
                if (c >> 24) *has_alpha = 1;
            } else {
                u32 v = bpp == 16 ? ((const u16 *)row)[x] : ((const u32 *)row)[x];
                u32 ch[3];
                for (int k = 0; k < 3; k++) {
                    u32 m = masks[k], sh = 0, bitsn = 0;
                    if (!m) { ch[k] = 0; continue; }
                    while (!((m >> sh) & 1)) sh++;
                    while ((m >> (sh + bitsn)) & 1) bitsn++;
                    u32 val = (v & m) >> sh;
                    ch[k] = bitsn >= 8 ? val >> (bitsn - 8) : (val * 255) / ((1u << bitsn) - 1);
                }
                c = 0xFF000000u | ch[0] << 16 | ch[1] << 8 | ch[2];
            }
            o[x] = c;
        }
    }
    return 0;
}

/* an RT_ICON / RT_CURSOR resource (or an .ico/.cur file entry): DIB with XOR and AND parts */
static HICON icon_from_dib(const u8 *bits, u32 size, int is_icon)
{
    int hx = 0, hy = 0;
    if (!is_icon) {                                              /* cursors start with the hot spot */
        if (size < 4) return NULL;
        hx = ((const u16 *)bits)[0]; hy = ((const u16 *)bits)[1];
        bits += 4; size -= 4;
    }
    if (size >= 8 && bits[0] == 0x89 && bits[1] == 'P' && bits[2] == 'N' && bits[3] == 'G') {
        int w, h;
        u32 *px;
        if (png_decode(bits, size, 1024, &w, &h, &px)) return NULL;
        uicon *ic = icon_new(w, h);
        if (ic) { memcpy(ic->px, px, (size_t)w * (size_t)h * 4); ic->is_icon = is_icon; ic->hotx = hx; ic->hoty = hy; }
        proc_free(px);
        return (HICON)ic;
    }
    if (size < 40) return NULL;
    const BITMAPINFOHEADER *bh = (const BITMAPINFOHEADER *)bits;
    int w = bh->biWidth, h = (bh->biHeight < 0 ? -bh->biHeight : bh->biHeight) / 2;
    uicon *ic = icon_new(w, h);
    if (!ic) return NULL;
    int alpha;
    if (dib_decode(bits, size, h, ic->px, &alpha)) { icon_free(ic); return NULL; }
    /* the AND mask follows the colour bits: 1 = transparent */
    u32 ncol = bh->biClrUsed ? bh->biClrUsed : (bh->biBitCount <= 8 ? 1u << bh->biBitCount : 0);
    const u8 *mask = bits + bh->biSize + ncol * 4 + (u32)dib_row_bytes(w, bh->biBitCount) * (u32)h;
    int mrb = dib_row_bytes(w, 1);
    int have_mask = (u64)(mask - bits) + (u64)mrb * h <= size;
    for (int y = 0; y < h; y++) {
        const u8 *mrow = have_mask ? mask + (size_t)mrb * (h - 1 - y) : NULL;
        for (int x = 0; x < w; x++) {
            u32 *p = &ic->px[(size_t)y * w + x];
            if (alpha) continue;                                    /* 32-bit with alpha: the mask is not used */
            int transparent = mrow && ((mrow[x / 8] >> (7 - (x & 7))) & 1);
            *p = transparent ? 0 : (*p | 0xFF000000u);
        }
    }
    ic->is_icon = is_icon; ic->hotx = hx; ic->hoty = hy;
    return (HICON)ic;
}

/* a scaled copy of the pixels (premultiplied while averaging: no dark edges); smaller: the average, bigger: the nearest */
static void scale_px(const u32 *s, int sw, int sh, u32 *d, int w, int h, int premul)
{
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        int x0 = x * sw / w, x1 = (x + 1) * sw / w, y0 = y * sh / h, y1 = (y + 1) * sh / h;
        if (x1 <= x0) x1 = x0 + 1;
        if (y1 <= y0) y1 = y0 + 1;
        u32 a = 0, r = 0, g = 0, b = 0;
        const u32 n = (u32)(x1 - x0) * (u32)(y1 - y0);
        for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) { const u32 p = s[yy * sw + xx], pa = p >> 24; a += pa; r += (p >> 16 & 255) * pa; g += (p >> 8 & 255) * pa; b += (p & 255) * pa; }
        if (!a) { d[y * w + x] = 0; continue; }
        const u32 q = premul ? 255 * n : a;
        d[y * w + x] = (a + n / 2) / n << 24 | (r + q / 2) / q << 16 | (g + q / 2) / q << 8 | (b + q / 2) / q;
    }
}
static HICON resized(HICON h, int cx, int cy)              /* takes h over */
{
    uicon *i = (uicon *)h;
    if (!i || (!cx && !cy) || cx < 0 || cy < 0) return h;
    if (!cx) cx = i->w;
    if (!cy) cy = i->h;
    if (cx == i->w && cy == i->h) return h;
    uicon *n = icon_new(cx, cy);
    if (!n) return h;
    scale_px(i->px, i->w, i->h, n->px, cx, cy, 0);
    n->is_icon = i->is_icon; n->hotx = i->hotx * cx / i->w; n->hoty = i->hoty * cy / i->h;
    icon_free(i);
    return (HICON)n;
}

static HICON WINAPI CreateIconFromResourceEx(const u8 *bits, DWORD size, BOOL icon, DWORD ver, int cx, int cy, UINT flags)
{
    (void)ver;
    if (!bits) { set_err(87); return NULL; }
    if (!cx && (flags & LR_DEFAULTSIZE)) cx = cy = 32;
    return resized(icon_from_dib(bits, size, icon), cx, cy);
}
static HICON WINAPI CreateIconFromResource(const u8 *bits, DWORD size, BOOL icon, DWORD ver)
{
    return CreateIconFromResourceEx(bits, size, icon, ver, 0, 0, 0);
}

/* best entry of an icon/cursor group: the size closest to cx (bigger preferred), most colours */
static int WINAPI LookupIconIdFromDirectoryEx(const u8 *dir, BOOL icon, int cx, int cy, UINT flags)
{
    (void)flags;
    if (!dir) return 0;
    u16 n = ((const u16 *)dir)[2];
    if (!cx) cx = icon ? 32 : 32;
    if (!cy) cy = cx;
    int best = 0, best_score = 0x7FFFFFFF;
    for (u16 i = 0; i < n; i++) {
        const u8 *e = dir + 6 + 14 * i;
        int w, h, bpp;
        if (icon) { w = e[0] ? e[0] : 256; h = e[1] ? e[1] : 256; bpp = *(const u16 *)(e + 6); }
        else { w = *(const u16 *)e; h = *(const u16 *)(e + 2) / 2; bpp = *(const u16 *)(e + 6); }
        int d = (w - cx) * (w - cx) + (h - cy) * (h - cy);
        int score = d * 4 + (w < cx ? 1000 : 0) - bpp;
        if (score < best_score) { best_score = score; best = *(const u16 *)(e + 12); }
    }
    return best;
}
static int WINAPI LookupIconIdFromDirectory(const u8 *dir, BOOL icon) { return LookupIconIdFromDirectoryEx(dir, icon, 0, 0, 0); }

/* LoadIcon / LoadCursor share what they load (like LR_SHARED): one object per module and name */
typedef struct shared_ent { void *inst; ULONG_PTR name; int kind; HICON h; struct shared_ent *next; } shared_ent;
static shared_ent *shared;
static HICON shared_get(void *inst, const wchar *name, int kind)
{
    if (!IS_INTRES(name)) return NULL;                            /* string names: not cached */
    for (shared_ent *s = shared; s; s = s->next) if (s->inst == inst && s->name == (ULONG_PTR)name && s->kind == kind) return s->h;
    return NULL;
}
static void shared_put(void *inst, const wchar *name, int kind, HICON h)
{
    if (!IS_INTRES(name) || !h) return;
    shared_ent *s = proc_alloc(sizeof *s);
    if (!s) return;
    s->inst = inst; s->name = (ULONG_PTR)name; s->kind = kind; s->h = h;
    ulock(&icon_lock);
    s->next = shared; shared = s;
    uunlock(&icon_lock);
    ((uicon *)h)->shared = 1;
}

static HICON load_group(void *inst, const wchar *name, int is_icon, int cx, int cy)
{
    u32 size;
    const u8 *dir = rsrc_find(inst, (const wchar *)(ULONG_PTR)(is_icon ? RT_GROUP_ICON : RT_GROUP_CURSOR), name, 0, &size);
    if (!dir || size < 6) return NULL;
    int id = LookupIconIdFromDirectoryEx(dir, is_icon, cx, cy, 0);
    const u8 *bits = id ? rsrc_find(inst, (const wchar *)(ULONG_PTR)(is_icon ? RT_ICON : RT_CURSOR), (const wchar *)(ULONG_PTR)id, 0, &size) : NULL;
    return bits ? icon_from_dib(bits, size, is_icon) : NULL;
}

static HICON stock(int is_icon, const wchar *name)
{
    ULONG_PTR id = IS_INTRES(name) ? (ULONG_PTR)name & 0xFFFF : 32512;
    return (HICON)(ULONG_PTR)((is_icon ? ICON_TAG : CURSOR_TAG) | id);
}

/* a system icon: drawn by the kernel once on black and once on white; the difference is its alpha channel */
static HBITMAP make_dib(int w, int h, u32 **bits);
static HICON stock_icon(const wchar *name)
{
    const ULONG_PTR id = IS_INTRES(name) ? (ULONG_PTR)name & 0xFFFF : 0;
    if (id < 32512 || id > 32518) { set_err(1813); return NULL; }
    enum { N = 32 };
    typedef HDC (WINAPI *ccdc_t)(HDC); typedef BOOL (WINAPI *del_t)(void *);
    u32 *px;
    uicon *ic = icon_new(N, N);
    HBITMAP bm = make_dib(2 * N, N, &px);
    HDC dc = ((ccdc_t)gdi("CreateCompatibleDC"))(NULL);
    if (ic && bm && dc) {
        HGDIOBJ old = SelectObject(dc, bm);
        for (int i = 0; i < 2 * N * N; i++) px[i] = i % (2 * N) < N ? 0 : 0xFFFFFF;
        int a[3] = { 0, 0, N }, b[3] = { N, 0, N };
        SYS(NtDraw, dc, DR_ICON, a, 3, ICON_TAG | id); SYS(NtDraw, dc, DR_ICON, b, 3, ICON_TAG | id);
        for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) {
            const u32 k = px[y * 2 * N + x], w = px[y * 2 * N + N + x], al = 255 - ((w >> 8 & 255) - (k >> 8 & 255));
            u32 o = al << 24;
            for (int s = 0; al && s < 24; s += 8) { const u32 v = (k >> s & 255) * 255 / al; o |= (v > 255 ? 255 : v) << s; }
            ic->px[y * N + x] = al ? o : 0;
        }
        SelectObject(dc, old);
        shared_put(NULL, name, 1, (HICON)ic);
    }
    if (dc) ((del_t)gdi("DeleteDC"))(dc);
    if (bm) ((del_t)gdi("DeleteObject"))(bm);
    return (HICON)ic;
}

static HICON WINAPI LoadIconW(HINSTANCE inst, const wchar *name)
{
    HICON h = shared_get(inst, name, 1);
    if (!inst) return h ? h : stock_icon(name);                   /* IDI_APPLICATION, IDI_ERROR, ... */
    if (h) return h;
    h = load_group(inst, name, 1, 32, 32);
    if (h) { shared_put(inst, name, 1, h); return h; }
    if (IS_INTRES(name) && (ULONG_PTR)name >= 32512 && (ULONG_PTR)name <= 32518) return stock_icon(name);
    set_err(1814);                                                /* ERROR_RESOURCE_NAME_NOT_FOUND */
    return NULL;
}
static HICON WINAPI LoadIconA(HINSTANCE inst, const char *name)
{
    if (IS_INTRES(name)) return LoadIconW(inst, (const wchar *)name);
    wchar *w = a2w_dup(name);
    HICON r = LoadIconW(inst, w);
    proc_free(w);
    return r;
}
static HCURSOR WINAPI LoadCursorW(HINSTANCE inst, const wchar *name)
{
    if (!inst) return stock(0, name);
    HICON h = shared_get(inst, name, 2);
    if (h) return h;
    h = load_group(inst, name, 0, 32, 32);
    if (h) { shared_put(inst, name, 2, h); return h; }
    return stock(0, NULL);
}
static HCURSOR WINAPI LoadCursorA(HINSTANCE inst, const char *name)
{
    if (IS_INTRES(name)) return LoadCursorW(inst, (const wchar *)name);
    wchar *w = a2w_dup(name);
    HCURSOR r = LoadCursorW(inst, w);
    proc_free(w);
    return r;
}

/* ---- bitmaps ------------------------------------------------------------------------- */
typedef HBITMAP (WINAPI *dibsec_fn)(HDC, const BITMAPINFO *, UINT, void **, HANDLE, DWORD);
static HBITMAP make_dib(int w, int h, u32 **bits)
{
    static dibsec_fn cds;
    if (!cds) cds = (dibsec_fn)gdi("CreateDIBSection");
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = 40; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void *p = NULL;
    HBITMAP b = cds ? cds(NULL, &bi, 0, &p, NULL, 0) : NULL;
    *bits = p;
    return b;
}
static HBITMAP bitmap_from_dib(const u8 *bi, u32 size)
{
    if (size < 40) return NULL;
    const BITMAPINFOHEADER *bh = (const BITMAPINFOHEADER *)bi;
    int w = bh->biWidth, h = bh->biHeight < 0 ? -bh->biHeight : bh->biHeight;
    if (w <= 0 || h <= 0 || (u64)w * h > 16u << 20) return NULL;
    u32 *px;
    HBITMAP b = make_dib(w, h, &px);
    if (!b) return NULL;
    int alpha;
    if (dib_decode(bi, size, h, px, &alpha)) {
        typedef BOOL (WINAPI *del_fn)(HGDIOBJ);
        ((del_fn)gdi("DeleteObject"))(b);
        return NULL;
    }
    if (!alpha) for (u64 i = 0; i < (u64)w * h; i++) px[i] &= 0xFFFFFF;
    return b;
}
static HBITMAP WINAPI LoadBitmapW(HINSTANCE inst, const wchar *name)
{
    u32 size;
    const u8 *bi = inst ? rsrc_find(inst, (const wchar *)(ULONG_PTR)RT_BITMAP, name, 0, &size) : NULL;
    if (!bi) { set_err(1814); return NULL; }                       /* system bitmaps (OBM_*): not yet */
    return bitmap_from_dib(bi, size);
}
static HBITMAP WINAPI LoadBitmapA(HINSTANCE inst, const char *name)
{
    if (IS_INTRES(name)) return LoadBitmapW(inst, (const wchar *)name);
    wchar *w = a2w_dup(name);
    HBITMAP r = LoadBitmapW(inst, w);
    proc_free(w);
    return r;
}

/* a whole file into memory (LR_LOADFROMFILE) */
/* the JPEG decoder of win32/mf (optional: LoadImage of a .jpg file fails without it) */
int jpeg_info(const u8 *p, int n, void *info) __attribute__((weak));
int jpeg_decode(const u8 *p, int n, u8 *out, int stride, int maxw, int maxh, void *info) __attribute__((weak));
static u8 *read_file(const wchar *path, u32 *size)
{
    typedef HANDLE (WINAPI *cf_fn)(const wchar *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
    typedef BOOL (WINAPI *rf_fn)(HANDLE, void *, DWORD, DWORD *, void *);
    typedef DWORD (WINAPI *gs_fn)(HANDLE, DWORD *);
    typedef BOOL (WINAPI *ch_fn)(HANDLE);
    cf_fn cf = (cf_fn)k32("CreateFileW"); rf_fn rf = (rf_fn)k32("ReadFile"); gs_fn gs = (gs_fn)k32("GetFileSize"); ch_fn ch = (ch_fn)k32("CloseHandle");
    if (!cf || !rf || !gs || !ch) return NULL;
    HANDLE f = cf(path, 0x80000000u, 1, NULL, 3, 0, NULL);
    if (f == (HANDLE)-1) return NULL;
    DWORD n = gs(f, NULL), got = 0;
    u8 *b = (n && n < (64u << 20)) ? proc_alloc(n) : NULL;
    if (b && (!rf(f, b, n, &got, NULL) || got != n)) { proc_free(b); b = NULL; }
    ch(f);
    *size = n;
    return b;
}

static HANDLE load_file(const wchar *path, UINT type, int cx, int cy)
{
    u32 size;
    u8 *b = read_file(path, &size);
    if (!b) { set_err(2); return NULL; }
    HANDLE r = NULL;
    if (type == IMAGE_BITMAP) {
        if (size > 14 && b[0] == 'B' && b[1] == 'M') r = bitmap_from_dib(b + 14, size - 14);
        else if (size > 4 && b[0] == 0xFF && b[1] == 0xD8 && jpeg_info && jpeg_decode) {
            /* a JPEG file (wallpapers): our baseline decoder (win32/mf/user/jpegdec.c) into a 32-bit DIB section */
            struct { int width, height, components; } ji;
            u32 *px = NULL;
            if (jpeg_info(b, (int)size, &ji) == 0 && ji.width > 0 && ji.height > 0 && ji.width <= 8192 && ji.height <= 8192) {
                HBITMAP bm = make_dib(ji.width, ji.height, &px);
                if (bm && px && jpeg_decode(b, (int)size, (u8 *)px, ji.width * 4, ji.width, ji.height, &ji) == 0) r = bm;
                else if (bm) { typedef BOOL (WINAPI *delobj_fn2)(HGDIOBJ); delobj_fn2 d = (delobj_fn2)gdi("DeleteObject"); if (d) d(bm); }
            }
        }
    } else if (size >= 6 && ((u16 *)b)[0] == 0 && (((u16 *)b)[1] == 1 || ((u16 *)b)[1] == 2)) {
        /* .ico / .cur: ICONDIR + 16-byte entries with file offsets; pick like a group */
        u16 n = ((u16 *)b)[2];
        int best = -1, best_score = 0x7FFFFFFF;
        if (!cx) cx = 32;
        if (!cy) cy = cx;
        for (u16 i = 0; i < n && 6 + 16u * (i + 1) <= size; i++) {
            const u8 *e = b + 6 + 16 * i;
            int w = e[0] ? e[0] : 256, h = e[1] ? e[1] : 256, bpp = ((u16 *)b)[1] == 1 ? *(const u16 *)(e + 6) : 32;
            int score = ((w - cx) * (w - cx) + (h - cy) * (h - cy)) * 4 + (w < cx ? 1000 : 0) - bpp;
            if (score < best_score) { best_score = score; best = i; }
        }
        if (best >= 0) {
            const u8 *e = b + 6 + 16 * best;
            u32 len = *(const u32 *)(e + 8), off = *(const u32 *)(e + 12);
            if (off < size && len <= size - off) {
                if (((u16 *)b)[1] == 2) {                             /* a cursor file keeps the hot spot in the entry */
                    u8 *tmp = proc_alloc(len + 4);
                    if (tmp) {
                        ((u16 *)tmp)[0] = *(const u16 *)(e + 4); ((u16 *)tmp)[1] = *(const u16 *)(e + 6);
                        memcpy(tmp + 4, b + off, len);
                        r = icon_from_dib(tmp, len + 4, 0);
                        proc_free(tmp);
                    }
                } else r = icon_from_dib(b + off, len, 1);
            }
        }
    }
    proc_free(b);
    if (!r) set_err(1814);
    return r;
}

static HANDLE WINAPI LoadImageW(HINSTANCE inst, const wchar *name, UINT type, int cx, int cy, UINT fl)
{
    if (fl & LR_LOADFROMFILE) return IS_INTRES(name) ? NULL : load_file(name, type, cx, cy);
    if (type == IMAGE_BITMAP) return LoadBitmapW(inst, name);
    if (type != IMAGE_ICON && type != IMAGE_CURSOR) { set_err(87); return NULL; }
    int is_icon = type == IMAGE_ICON;
    if (!inst) return is_icon ? LoadIconW(NULL, name) : stock(0, name);
    if (!cx && !cy && !(fl & LR_DEFAULTSIZE)) { cx = 32; cy = 32; }
    if (fl & LR_SHARED) { HICON h = shared_get(inst, name, is_icon ? 1 : 2); if (h) return h; }
    HICON h = resized(load_group(inst, name, is_icon, cx ? cx : 32, cy ? cy : 32), cx, cy);
    if (h && (fl & LR_SHARED)) shared_put(inst, name, is_icon ? 1 : 2, h);
    if (!h && IS_INTRES(name) && (ULONG_PTR)name >= 32512) return is_icon ? stock_icon(name) : stock(0, name);
    return h;
}
static HANDLE WINAPI LoadImageA(HINSTANCE inst, const char *name, UINT type, int cx, int cy, UINT fl)
{
    if (IS_INTRES(name)) return LoadImageW(inst, (const wchar *)name, type, cx, cy, fl);
    wchar *w = a2w_dup(name);
    HANDLE r = LoadImageW(inst, w, type, cx, cy, fl);
    proc_free(w);
    return r;
}

static BOOL WINAPI DestroyIcon(HICON h)
{
    if (uicon_is(h) && !((uicon *)h)->shared) icon_free((uicon *)h);
    return TRUE;
}
static BOOL WINAPI DestroyCursor(HCURSOR h) { return DestroyIcon(h); }
static HICON WINAPI CopyIcon(HICON h)
{
    if (!uicon_is(h)) return h;
    uicon *s = (uicon *)h, *d = icon_new(s->w, s->h);
    if (!d) return NULL;
    memcpy(d->px, s->px, (size_t)s->w * s->h * 4);
    d->hotx = s->hotx; d->hoty = s->hoty; d->is_icon = s->is_icon;
    return (HICON)d;
}
static HANDLE WINAPI CopyImage(HANDLE h, UINT type, int cx, int cy, UINT fl)
{
    if (type != IMAGE_BITMAP) {
        if ((fl & 4) && uicon_is(h) && (!cx || cx == ((uicon *)h)->w) && (!cy || cy == ((uicon *)h)->h)) return h;       /* LR_COPYRETURNORG */
        HICON n = CopyIcon(h);
        HANDLE r = uicon_is(n) ? resized(n, cx, cy) : n;
        if (r && (fl & 8)) DestroyIcon(h);                 /* LR_COPYDELETEORG */
        return r;
    }
    BITMAP b;
    if (GetObjectW(h, sizeof b, &b) != sizeof b) { set_err(6); return NULL; }
    if (!cx) cx = b.bmWidth;
    if (!cy) cy = b.bmHeight;
    typedef HDC (WINAPI *ccdc_t)(HDC); typedef BOOL (WINAPI *del_t)(void *); typedef HBITMAP (WINAPI *cb_t)(int, int, UINT, UINT, const void *);
    typedef BOOL (WINAPI *sb_t)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD);
    u32 *px;
    HBITMAP n = (fl & 0x2000) ? make_dib(cx, cy, &px) : ((cb_t)gdi("CreateBitmap"))(cx, cy, 1, b.bmBitsPixel == 1 ? 1 : 32, NULL);        /* LR_CREATEDIBSECTION */
    HDC s = ((ccdc_t)gdi("CreateCompatibleDC"))(NULL), d = ((ccdc_t)gdi("CreateCompatibleDC"))(NULL);
    HGDIOBJ so = SelectObject(s, h), dold = SelectObject(d, n);
    BOOL ok = n && so && dold && ((sb_t)gdi("StretchBlt"))(d, 0, 0, cx, cy, s, 0, 0, b.bmWidth, b.bmHeight, 0xCC0020);
    if (so) SelectObject(s, so);
    if (dold) SelectObject(d, dold);
    ((del_t)gdi("DeleteDC"))(s); ((del_t)gdi("DeleteDC"))(d);
    if (!ok) { if (n) ((del_t)gdi("DeleteObject"))(n); return NULL; }
    if (fl & 8) ((del_t)gdi("DeleteObject"))(h);
    return n;
}
typedef struct { BOOL fIcon; DWORD xHotspot, yHotspot; HBITMAP hbmMask, hbmColor; } ICONINFO_;
static BOOL WINAPI GetIconInfo(HICON h, ICONINFO_ *ii)
{
    if (!ii) return FALSE;
    memset(ii, 0, sizeof *ii);
    if (((ULONG_PTR)h & ~0xFFFFull) == ICON_TAG) h = LoadIconW(NULL, (const wchar *)((ULONG_PTR)h & 0xFFFF));
    if (!uicon_is(h)) { set_err(1402); return FALSE; }              /* the system's pointers have no pixels a program could read */
    uicon *i = (uicon *)h;
    u32 *px;
    ii->fIcon = i->is_icon; ii->xHotspot = (DWORD)i->hotx; ii->yHotspot = (DWORD)i->hoty;
    ii->hbmColor = make_dib(i->w, i->h, &px);
    if (px) memcpy(px, i->px, (size_t)i->w * i->h * 4);
    typedef HBITMAP (WINAPI *cb_t)(int, int, UINT, UINT, const void *);
    const int row = (i->w + 15) / 16 * 2;                  /* the mask: monochrome, 1 = transparent */
    u8 *mk = proc_alloc((size_t)row * (size_t)i->h);
    if (mk) {
        memset(mk, 0, (size_t)row * (size_t)i->h);
        for (int y = 0; y < i->h; y++) for (int x = 0; x < i->w; x++) if (!(i->px[y * i->w + x] >> 24)) mk[y * row + x / 8] |= (u8)(0x80 >> (x & 7));
        ii->hbmMask = ((cb_t)gdi("CreateBitmap"))(i->w, i->h, 1, 1, mk);
        proc_free(mk);
    }
    return ii->hbmColor && ii->hbmMask;
}

/* ---- drawing (gdi32 DrawIconEx calls this first) ---------------------------------------- */
typedef HDC (WINAPI *ccdc_fn)(HDC);
typedef BOOL (WINAPI *deldc_fn)(HDC);
typedef BOOL (WINAPI *delobj_fn)(HGDIOBJ);
typedef BOOL (WINAPI *bitblt_fn)(HDC, int, int, int, int, HDC, int, int, DWORD);
int uicon_draw_ex(HDC dc, int x, int y, HICON h, int cx, int cy, UINT fl)        /* fl: DI_MASK 1, DI_IMAGE 2, DI_NORMAL 3 */
{
    if (!uicon_is(h)) return 0;
    uicon *ic = (uicon *)h;
    if (cx <= 0) cx = ic->w;
    if (cy <= 0) cy = ic->h;
    if (cx > 2048 || cy > 2048) return 0;
    static ccdc_fn ccdc; static deldc_fn deldc; static delobj_fn delobj; static bitblt_fn bitblt;
    static BOOL (WINAPI *ab)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD);
    if (!ab) { ccdc = (ccdc_fn)gdi("CreateCompatibleDC"); deldc = (deldc_fn)gdi("DeleteDC"); delobj = (delobj_fn)gdi("DeleteObject"); bitblt = (bitblt_fn)gdi("BitBlt"); ab = (__typeof__(ab))gdi("GdiAlphaBlend"); }
    if (!ab) return 0;
    u32 *px;
    HBITMAP bm = make_dib(cx, cy, &px);
    if (!bm) return 0;
    scale_px(ic->px, ic->w, ic->h, px, cx, cy, 1);
    if ((fl & 3) == 1) for (int i = 0; i < cx * cy; i++) px[i] = px[i] >> 24 ? 0 : 0xFFFFFF;           /* the mask alone: white is transparent */
    HDC mem = ccdc(dc);
    HGDIOBJ old = SelectObject(mem, bm);
    if ((fl & 3) == 3 || !(fl & 3)) ab(dc, x, y, cx, cy, mem, 0, 0, cx, cy, 0x01FF0000u);
    else bitblt(dc, x, y, cx, cy, mem, 0, 0, 0x00CC0020);
    SelectObject(mem, old);
    deldc(mem);
    delobj(bm);
    return 1;
}
int uicon_draw(HDC dc, int x, int y, HICON h, int cx, int cy) { return uicon_draw_ex(dc, x, y, h, cx, cy, 3); }
u32 *uicon_cursor(HICON h, int *w, int *hh, int *hx, int *hy)        /* for the kernel: premultiplied, proc_alloc'd */
{
    if (!uicon_is(h)) return NULL;
    const uicon *i = (uicon *)h;
    const size_t n = (size_t)i->w * (size_t)i->h;
    u32 *o = i->w <= 256 && i->h <= 256 ? proc_alloc(n * 4) : NULL;
    if (!o) return NULL;
    for (size_t k = 0; k < n; k++) { const u32 p = i->px[k], a = p >> 24; o[k] = a << 24 | (p >> 16 & 255) * a / 255 << 16 | (p >> 8 & 255) * a / 255 << 8 | (p & 255) * a / 255; }
    *w = i->w; *hh = i->h; *hx = i->is_icon ? i->w / 2 : i->hotx; *hy = i->is_icon ? i->h / 2 : i->hoty;
    return o;
}
const u32 *uicon_pixels(HICON h, int *w, int *hh)          /* straight ARGB, for comctl32 image lists */
{
    if (!uicon_is(h)) return NULL;
    *w = ((uicon *)h)->w; *hh = ((uicon *)h)->h;
    return ((uicon *)h)->px;
}
/* the icon of a top-level window goes to the window manager, 32 x 32: WM_SETICON's small or big one, else the class's. The
 * ones the kernel draws itself (IDI_*) and none at all leave the tile with the first letter of the title. */
void wnd_icon_changed(HWND h)
{
    typedef HANDLE (WINAPI *gp_fn)(HWND, const wchar *); static gp_fn gp;
    static const wchar big[] = { 'P', 'o', 'r', 't', 'a', 'l', 's', 'B', 'i', 'g', 'I', 'c', 'o', 'n', 0 };
    if (!gp) gp = (gp_fn)find_export(find_dll("user32.dll"), "GetPropW");
    const HICON k[4] = { gp ? (HICON)gp(h, big) : NULL, (HICON)SYS(NtGetLong, h, KA((s64)GWLP_PORTALS_ICON), 8), (HICON)SYS(NtClassLong, h, -14, 0, 0), (HICON)SYS(NtClassLong, h, -34, 0, 0) };
    static u8 had[64];                                       /* whether a window of this slot ever had one: most never do */
    const uicon *c = NULL;
    for (int i = 0; i < 4 && !c; i++) if (uicon_is(k[i]) && ((uicon *)k[i])->px && ((uicon *)k[i])->w > 0) c = (uicon *)k[i];
    u8 *mark = &had[(ULONG_PTR)h & 63];
    if (!c) { if (*mark) SYS(NtShell, SH_WNDICON, h, 1, 0); return; }
    u32 *px = proc_alloc(32 * 32 * 4);
    if (!px) return;
    for (int y = 0; y < 32; y++) for (int x = 0; x < 32; x++) {
        const int x0 = x * c->w / 32, y0 = y * c->h / 32; int x1 = (x + 1) * c->w / 32, y1 = (y + 1) * c->h / 32;
        if (x1 <= x0) x1 = x0 + 1;
        if (y1 <= y0) y1 = y0 + 1;
        u32 a = 0, r = 0, g = 0, b = 0, n = 0;
        for (int v = y0; v < y1; v++) for (int u = x0; u < x1; u++) { const u32 p = c->px[v * c->w + u], q = p >> 24; a += q; r += (p >> 16 & 255) * q; g += (p >> 8 & 255) * q; b += (p & 255) * q; n++; }
        px[y * 32 + x] = a ? (a / n) << 24 | (r / a) << 16 | (g / a) << 8 | b / a : 0;
    }
    *mark = 1;
    SYS(NtShell, SH_WNDICON, h, 1, px);
    proc_free(px);
}
/* private: the shell program asks for the pixels (its taskbar) */
static BOOL WINAPI PortalsWindowIcon(HWND h, u32 *px) { return (BOOL)SYS(NtShell, SH_WNDICON, h, 0, px); }
static const export_t icon_x[] = { { "PortalsWindowIcon", (void *)PortalsWindowIcon }, { NULL, NULL } };
USER_DLL(user32_wndicon, "user32.dll", icon_x);

int uicon_size(HICON h, int *w, int *hh)
{
    if (!uicon_is(h)) return 0;
    *w = ((uicon *)h)->w; *hh = ((uicon *)h)->h;
    return 1;
}

#define E(n) { #n, (void *)n }
static const export_t image_exports[] = {
    E(CopyIcon), E(CopyImage), E(CreateIconFromResource), E(CreateIconFromResourceEx), E(DestroyCursor), E(DestroyIcon),
    E(GetIconInfo), E(LoadBitmapA), E(LoadBitmapW), E(LoadCursorA), E(LoadCursorW), E(LoadIconA), E(LoadIconW),
    E(LoadImageA), E(LoadImageW), E(LookupIconIdFromDirectory), E(LookupIconIdFromDirectoryEx),
    { NULL, NULL }
};
USER_DLL(user32_image, "user32.dll", image_exports);
