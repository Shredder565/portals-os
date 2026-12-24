/*
 * image.c - icons, cursors and bitmaps from resources and files (user32):
 * LoadIcon, LoadCursor, LoadBitmap, LoadImage (resource or LR_LOADFROMFILE:
 * .bmp, .ico, .cur), CreateIconFromResource(Ex), LookupIconIdFromDirectory(Ex),
 * DrawIcon(Ex) of such icons, CopyIcon, DestroyIcon / DestroyCursor,
 * GetIconInfo.
 *
 * An icon or cursor read from a resource is an object of this process: its
 * pixels as straight (not premultiplied) ARGB, plus its hot spot. HICON is
 * a pointer to it (process heap, far above the small CURSOR_TAG / ICON_TAG
 * values of the built-in shapes, which the kernel still draws itself).
 * DrawIconEx blends it into the DC in user mode: the destination is read
 * into a 32-bit DIB section, blended, and written back (three BitBlts).
 * Formats: 1/4/8/24/32-bit DIBs with AND masks, 32-bit with alpha. PNG icons
 * (Vista "compressed" entries) are not decoded yet: such an icon falls back
 * to the generic one. The window manager still draws its own generic icon
 * in title bars and the taskbar.
 */
#include "u.h"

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
    if ((ULONG_PTR)h < 0x10000000ull) return 0;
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
        gui_log("[gui] PNG icons are not decoded yet; using the generic icon\n");
        return NULL;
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

static HICON WINAPI CreateIconFromResourceEx(const u8 *bits, DWORD size, BOOL icon, DWORD ver, int cx, int cy, UINT flags)
{
    (void)ver; (void)cx; (void)cy; (void)flags;
    if (!bits) { set_err(87); return NULL; }
    return icon_from_dib(bits, size, icon);
}
static HICON WINAPI CreateIconFromResource(const u8 *bits, DWORD size, BOOL icon, DWORD ver)
{
    return CreateIconFromResourceEx(bits, size, icon, ver, 0, 0, 0);
}

/* best entry of an icon/cursor group: the size closest to cx (bigger preferred), most colours */
static int LookupIconIdFromDirectoryEx(const u8 *dir, BOOL icon, int cx, int cy, UINT flags)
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

static HICON WINAPI LoadIconW(HINSTANCE inst, const wchar *name)
{
    if (!inst) return stock(1, name);                             /* IDI_APPLICATION, IDI_ERROR, ... */
    HICON h = shared_get(inst, name, 1);
    if (h) return h;
    h = load_group(inst, name, 1, 32, 32);
    if (h) { shared_put(inst, name, 1, h); return h; }
    if (IS_INTRES(name) && (ULONG_PTR)name >= 32512 && (ULONG_PTR)name <= 32518) return stock(1, name);
    return stock(1, NULL);                                        /* not found: the generic icon rather than nothing */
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
    if (!inst) return stock(is_icon, name);
    if (!cx && !cy && !(fl & LR_DEFAULTSIZE)) { cx = 32; cy = 32; }
    if (fl & LR_SHARED) { HICON h = shared_get(inst, name, is_icon ? 1 : 2); if (h) return h; }
    HICON h = load_group(inst, name, is_icon, cx ? cx : 32, cy ? cy : 32);
    if (h && (fl & LR_SHARED)) shared_put(inst, name, is_icon ? 1 : 2, h);
    if (!h && IS_INTRES(name) && (ULONG_PTR)name >= 32512) return stock(is_icon, name);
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
    (void)cx; (void)cy; (void)fl;
    return type == IMAGE_BITMAP ? NULL : CopyIcon(h);
}
typedef struct { BOOL fIcon; DWORD xHotspot, yHotspot; HBITMAP hbmMask, hbmColor; } ICONINFO_;
static BOOL WINAPI GetIconInfo(HICON h, ICONINFO_ *ii)
{
    if (!ii) return FALSE;
    memset(ii, 0, sizeof *ii);
    if (!uicon_is(h)) { ii->fIcon = TRUE; ii->xHotspot = ii->yHotspot = 16; return TRUE; }
    uicon *i = (uicon *)h;
    u32 *px;
    ii->fIcon = i->is_icon; ii->xHotspot = (DWORD)i->hotx; ii->yHotspot = (DWORD)i->hoty;
    ii->hbmColor = make_dib(i->w, i->h, &px);
    if (px) memcpy(px, i->px, (size_t)i->w * i->h * 4);
    u32 *mk;
    ii->hbmMask = make_dib(i->w, i->h, &mk);
    if (mk) for (int k = 0; k < i->w * i->h; k++) mk[k] = (i->px[k] >> 24) ? 0 : 0xFFFFFF;
    return ii->hbmColor != NULL;
}

/* ---- drawing (gdi32 DrawIconEx calls this first) ---------------------------------------- */
typedef HDC (WINAPI *ccdc_fn)(HDC);
typedef BOOL (WINAPI *deldc_fn)(HDC);
typedef BOOL (WINAPI *delobj_fn)(HGDIOBJ);
typedef BOOL (WINAPI *bitblt_fn)(HDC, int, int, int, int, HDC, int, int, DWORD);
int uicon_draw(HDC dc, int x, int y, HICON h, int cx, int cy)
{
    if (!uicon_is(h)) return 0;
    uicon *ic = (uicon *)h;
    if (cx <= 0) cx = ic->w;
    if (cy <= 0) cy = ic->h;
    static ccdc_fn ccdc; static deldc_fn deldc; static delobj_fn delobj; static bitblt_fn bitblt;
    if (!ccdc) { ccdc = (ccdc_fn)gdi("CreateCompatibleDC"); deldc = (deldc_fn)gdi("DeleteDC"); delobj = (delobj_fn)gdi("DeleteObject"); bitblt = (bitblt_fn)gdi("BitBlt"); }
    if (!ccdc || !bitblt) return 0;
    u32 *px;
    HBITMAP bm = make_dib(cx, cy, &px);
    if (!bm) return 0;
    HDC mem = ccdc(dc);
    HGDIOBJ old = SelectObject(mem, bm);
    bitblt(mem, 0, 0, cx, cy, dc, x, y, 0x00CC0020);                 /* what is under the icon */
    for (int yy = 0; yy < cy; yy++) {
        int sy = yy * ic->h / cy;
        for (int xx = 0; xx < cx; xx++) {
            u32 s = ic->px[sy * ic->w + xx * ic->w / cx], a = s >> 24, *d = &px[yy * cx + xx];
            if (a == 255) *d = s & 0xFFFFFF;
            else if (a) {
                u32 rb = (((s & 0xFF00FF) * a + (*d & 0xFF00FF) * (255 - a)) / 255) & 0xFF00FF;
                u32 g = (((s & 0xFF00) * a + (*d & 0xFF00) * (255 - a)) / 255) & 0xFF00;
                *d = rb | g;
            }
        }
    }
    bitblt(dc, x, y, cx, cy, mem, 0, 0, 0x00CC0020);
    SelectObject(mem, old);
    deldc(mem);
    delobj(bm);
    return 1;
}
const u32 *uicon_pixels(HICON h, int *w, int *hh)          /* straight ARGB, for comctl32 image lists */
{
    if (!uicon_is(h)) return NULL;
    *w = ((uicon *)h)->w; *hh = ((uicon *)h)->h;
    return ((uicon *)h)->px;
}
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
