/*
 * comctl32.c - the common controls (comctl32.dll version 6 subset) inside
 * portals.dll, drawn in the Windows 11 look of the Portals brown theme:
 *
 *   InitCommonControls(Ex), DllGetVersion (6.10), window subclassing
 *   (SetWindowSubclass / DefSubclassProc / RemoveWindowSubclass),
 *   image lists (ImageList_Create / Add / AddMasked / ReplaceIcon / Draw...),
 *   msctls_progress32 (range, position, step, marquee, colours, vertical),
 *   msctls_trackbar32 (range, position, ticks, page/line size, keyboard,
 *     WM_HSCROLL / WM_VSCROLL to the parent),
 *   msctls_updown32 (buddy window, UDS_SETBUDDYINT, UDS_ALIGNRIGHT, wrap,
 *     UDN_DELTAPOS + WM_VSCROLL),
 *   msctls_statusbar32 (parts, simple mode, keeps itself at the bottom),
 *   tooltips_class32 (tools by window or rectangle, shown after the pointer
 *     rests on them; TTN_GETDISPINFO callbacks),
 *   SysTabControl32 (tabs with text and images, TCN_SELCHANGING / SELCHANGE).
 * List view and tree view: listview.c, treeview.c; TaskDialog: taskdialog.c.
 * The classes are registered in every GUI process together with the
 * built-in ones (gui/user/controls.c calls comctl32_register_classes).
 */
#define COMCTL32_IMPL 1
#include "cc.h"

/* ==== helpers =============================================================== */
void *gdi_fn(const char *name) { return find_export(find_dll("gdi32.dll"), name); }
void *user_fn(const char *name) { return find_export(find_dll("user32.dll"), name); }

LRESULT cc_notify(HWND from, int code, NMHDR *nm)
{
    wnd_info i;
    if (!cc_info(from, &i) || !i.parent) return 0;
    nm->hwndFrom = from; nm->idFrom = i.id; nm->code = (UINT)code;
    return send_msg(i.parent, WM_NOTIFY, (WPARAM)i.id, (LPARAM)nm);
}
int cc_parent_unicode(HWND h)
{
    wnd_info i, p;
    if (!cc_info(h, &i) || !cc_info(i.parent, &p)) return 1;
    return p.unicode;
}
void cc_register(const wchar *name, WNDPROC proc, UINT style, u32 cursor)
{
    WNDCLASSEX_ wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc; wc.style = style; wc.lpfnWndProc = proc;
    wc.hCursor = (HCURSOR)(ULONG_PTR)(CURSOR_TAG | cursor); wc.lpszClassName = name;
    SYS(NtRegisterClass, &wc, 1);
}
int cc_font_h(HWND h) { HDC dc = GetDC(h); int f = pd_widths(dc)[95]; ReleaseDC(h, dc); return f > 0 ? f : 16; }
int cc_text_w(HDC dc, const wchar *t, int n)
{
    const int *w = pd_widths(dc);
    int x = 0, i = 0;
    for (; i < n && t[i] && t[i] >= 32 && t[i] < 127; i++) x += w[t[i] - 32];
    if (i >= n || !t[i]) return x;                          /* plain text: from the table */
    int u[256];
    for (x = 0, i = 0; i < n && t[i]; ) { int k = 0; while (k < 256 && i + k < n && t[i + k]) k++; pd_unit_widths(dc, t + i, k, u); for (int j = 0; j < k; j++) x += u[j]; i += k; }
    return x;
}
int cc_text_clip(HDC dc, int x, int y, int maxw, u32 c, const wchar *t)
{
    int n = wlen(t);
    if (maxw <= 0) return 0;
    if (cc_text_w(dc, t, n) <= maxw) { pd_text(dc, x, y, c, t, n); return n; }
    int dots = cc_text_w(dc, (const wchar *)L"...", 3), k = n;
    while (k > 0 && cc_text_w(dc, t, k) + dots > maxw) k--;
    wchar buf[260];
    if (k > 255) k = 255;
    memcpy(buf, t, (size_t)k * 2);
    buf[k] = '.'; buf[k + 1] = '.'; buf[k + 2] = '.';
    pd_text(dc, x, y, c, buf, k + 3);
    return k;
}
int cc_wstr_from(const void *s, int ansi, wchar *out, int n)
{
    if (!s || s == (const void *)LPSTR_TEXTCALLBACKW) { out[0] = 0; return 0; }
    if (ansi) a2w((const char *)s, out, n); else wcpy(out, (const wchar *)s, n);
    return wlen(out);
}
void cc_wstr_to(const wchar *s, int ansi, void *out, int n)
{
    if (!out || n <= 0) return;
    if (ansi) w2a(s, (char *)out, n); else wcpy((wchar *)out, s, n);
}

/* ==== InitCommonControls ===================================================== */
static void WINAPI InitCommonControls(void) { ctl_register_classes(); }
static BOOL WINAPI InitCommonControlsEx(const void *icc) { (void)icc; ctl_register_classes(); return TRUE; }
typedef struct { DWORD cbSize, dwMajorVersion, dwMinorVersion, dwBuildNumber, dwPlatformID; } DLLVERSIONINFO;
static long WINAPI DllGetVersion(DLLVERSIONINFO *v)
{
    if (!v) return (long)0x80070057;
    v->dwMajorVersion = 6; v->dwMinorVersion = 10; v->dwBuildNumber = 22621; v->dwPlatformID = 2;
    return 0;
}
static BOOL WINAPI _TrackMouseEvent(void *t) { (void)t; return TRUE; }

/* ==== window subclassing (SetWindowSubclass) ================================== */
typedef LRESULT (WINAPI *SUBCLASSPROC)(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR_);
#define MAXSUB 512
static struct sub { HWND h; WNDPROC orig; int n; struct { SUBCLASSPROC fn; UINT_PTR id; ULONG_PTR ref; } s[8]; int depth; } subs[MAXSUB];
static struct sub *sub_of(HWND h) { for (int i = 0; i < MAXSUB; i++) if (subs[i].h == h && h) return &subs[i]; return NULL; }
static LRESULT WINAPI SubclassThunk(HWND h, UINT msg, WPARAM wp, LPARAM lp);
static LRESULT sub_call(struct sub *s, int level, HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (level < 0) return CallWindowProcW_(s->orig, h, msg, wp, lp);
    int save = s->depth;
    s->depth = level;
    LRESULT r = s->s[level].fn(h, msg, wp, lp, s->s[level].id, s->s[level].ref);
    s->depth = save;
    return r;
}
static LRESULT WINAPI SubclassThunk(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    struct sub *s = sub_of(h);
    if (!s) return DefWindowProcW(h, msg, wp, lp);
    WNDPROC orig = s->orig;
    LRESULT r = s->n ? sub_call(s, s->n - 1, h, msg, wp, lp) : CallWindowProcW_(orig, h, msg, wp, lp);
    if (msg == WM_NCDESTROY && (s = sub_of(h))) { s->h = NULL; s->n = 0; }
    return r;
}
static BOOL WINAPI SetWindowSubclass(HWND h, SUBCLASSPROC fn, UINT_PTR id, ULONG_PTR ref)
{
    if (!h || !fn) return FALSE;
    struct sub *s = sub_of(h);
    if (!s) {
        for (int i = 0; i < MAXSUB && !s; i++) if (!subs[i].h || !IsWindow(subs[i].h)) s = &subs[i];
        if (!s) return FALSE;
        memset(s, 0, sizeof *s);
        s->h = h;
        s->orig = (WNDPROC)SYS(NtGetLong, h, (u64)(s64)-4, 8);
        SYS(NtSetLong, h, (u64)(s64)-4, (u64)SubclassThunk, 8, 1);
        s->depth = -1;
    }
    for (int i = 0; i < s->n; i++) if (s->s[i].fn == fn && s->s[i].id == id) { s->s[i].ref = ref; return TRUE; }
    if (s->n >= 8) return FALSE;
    s->s[s->n].fn = fn; s->s[s->n].id = id; s->s[s->n].ref = ref; s->n++;
    return TRUE;
}
static BOOL WINAPI GetWindowSubclass(HWND h, SUBCLASSPROC fn, UINT_PTR id, ULONG_PTR *ref)
{
    struct sub *s = sub_of(h);
    if (s) for (int i = 0; i < s->n; i++) if (s->s[i].fn == fn && s->s[i].id == id) { if (ref) *ref = s->s[i].ref; return TRUE; }
    return FALSE;
}
static BOOL WINAPI RemoveWindowSubclass(HWND h, SUBCLASSPROC fn, UINT_PTR id)
{
    struct sub *s = sub_of(h);
    if (!s) return FALSE;
    for (int i = 0; i < s->n; i++) if (s->s[i].fn == fn && s->s[i].id == id) {
        memmove(&s->s[i], &s->s[i + 1], (size_t)(s->n - i - 1) * sizeof s->s[0]);
        s->n--;
        if (!s->n && s->depth < 0) { SYS(NtSetLong, h, (u64)(s64)-4, (u64)s->orig, 8, 1); s->h = NULL; }
        return TRUE;
    }
    return FALSE;
}
static LRESULT WINAPI DefSubclassProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    struct sub *s = sub_of(h);
    if (!s) return DefWindowProcW(h, msg, wp, lp);
    int level = s->depth;
    return sub_call(s, level - 1, h, msg, wp, lp);
}

/* ==== image lists ============================================================ */
struct _IMAGELIST { u32 magic; int cx, cy, flags, n, cap, grow; u32 *px; COLORREF bk; };
#define IL_MAGIC 0x4C4D4921u
#define ILC_MASK 1
#define ILD_TRANSPARENT 1
#define ILD_MASK 0x10
#define ILD_SELECTED 4
#define ILD_FOCUS 2
static int il_ok(HIMAGELIST il) { return il && ((ULONG_PTR)il > 0x10000) && il->magic == IL_MAGIC; }
static HIMAGELIST WINAPI ImageList_Create(int cx, int cy, UINT flags, int initial, int grow)
{
    if (cx <= 0 || cy <= 0 || cx > 256 || cy > 256) return NULL;
    HIMAGELIST il = proc_alloc(sizeof *il);
    if (!il) return NULL;
    memset(il, 0, sizeof *il);
    il->magic = IL_MAGIC; il->cx = cx; il->cy = cy; il->flags = (int)flags; il->grow = grow > 0 ? grow : 4; il->bk = CLR_NONE;
    if (initial > 0) { il->px = proc_alloc((size_t)initial * cx * cy * 4); if (il->px) il->cap = initial; }
    return il;
}
static BOOL WINAPI ImageList_Destroy(HIMAGELIST il)
{
    if (!il_ok(il)) return FALSE;
    il->magic = 0;
    proc_free(il->px);
    proc_free(il);
    return TRUE;
}
static int il_reserve(HIMAGELIST il, int n)
{
    if (n <= il->cap) return 1;
    int nc = il->cap + il->grow;
    if (nc < n) nc = n;
    u32 *p = proc_alloc((size_t)nc * il->cx * il->cy * 4);
    if (!p) return 0;
    if (il->px) { memcpy(p, il->px, (size_t)il->n * il->cx * il->cy * 4); proc_free(il->px); }
    il->px = p; il->cap = nc;
    return 1;
}
int WINAPI ImageList_GetImageCount(HIMAGELIST il) { return il_ok(il) ? il->n : 0; }
static BOOL WINAPI ImageList_SetImageCount(HIMAGELIST il, UINT n)
{
    if (!il_ok(il) || !il_reserve(il, (int)n)) return FALSE;
    if ((int)n > il->n) memset(il->px + (size_t)il->n * il->cx * il->cy, 0, ((size_t)n - il->n) * il->cx * il->cy * 4);
    il->n = (int)n;
    return TRUE;
}
BOOL WINAPI ImageList_GetIconSize(HIMAGELIST il, int *cx, int *cy)
{
    if (!il_ok(il)) return FALSE;
    if (cx) *cx = il->cx;
    if (cy) *cy = il->cy;
    return TRUE;
}
static BOOL WINAPI ImageList_SetIconSize(HIMAGELIST il, int cx, int cy)
{
    if (!il_ok(il) || cx <= 0 || cy <= 0) return FALSE;
    proc_free(il->px); il->px = NULL; il->n = il->cap = 0; il->cx = cx; il->cy = cy;
    return TRUE;
}
static COLORREF WINAPI ImageList_SetBkColor(HIMAGELIST il, COLORREF c) { if (!il_ok(il)) return CLR_NONE; COLORREF o = il->bk; il->bk = c; return o; }
static COLORREF WINAPI ImageList_GetBkColor(HIMAGELIST il) { return il_ok(il) ? il->bk : CLR_NONE; }

/* read a bitmap as 32-bit top-down pixels (0x00RRGGBB, alpha in the top byte if it has one) */
typedef int (WINAPI *getdibits_fn)(HDC, HBITMAP, UINT, UINT, void *, BITMAPINFO *, UINT);
static u32 *bitmap_pixels(HBITMAP bm, int *w, int *h)
{
    BITMAP b;
    if (!bm || !GetObjectW(bm, sizeof b, &b) || b.bmWidth <= 0 || b.bmHeight <= 0) return NULL;
    *w = b.bmWidth; *h = b.bmHeight < 0 ? -b.bmHeight : b.bmHeight;
    u32 *px = proc_alloc((size_t)*w * *h * 4);
    if (!px) return NULL;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = 40; bi.bmiHeader.biWidth = *w; bi.bmiHeader.biHeight = -*h; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    getdibits_fn gdb = (getdibits_fn)gdi_fn("GetDIBits");
    HDC dc = GetDC(NULL);
    int ok = gdb && gdb(dc, bm, 0, (UINT)*h, px, &bi, 0);
    ReleaseDC(NULL, dc);
    if (!ok) { proc_free(px); return NULL; }
    if (b.bmBitsPixel != 32) for (int i = 0; i < *w * *h; i++) px[i] &= 0xFFFFFF;
    return px;
}
/* add a strip of images; key = colour that is transparent (or ~0u), mask = 1-bit mask pixels (white = transparent) */
static int il_add(HIMAGELIST il, const u32 *src, int w, int h, const u32 *mask, u32 key)
{
    int k = w / il->cx;
    if (k < 1) k = 1;
    if (!il_reserve(il, il->n + k)) return -1;
    int first = il->n;
    int has_alpha = 0;
    for (int i = 0; i < w * h && !has_alpha; i++) if (src[i] >> 24) has_alpha = 1;
    for (int img = 0; img < k; img++) {
        u32 *d = il->px + (size_t)(il->n + img) * il->cx * il->cy;
        for (int y = 0; y < il->cy; y++)
            for (int x = 0; x < il->cx; x++) {
                int sx = img * il->cx + x;
                u32 p = (sx < w && y < h) ? src[y * w + sx] : 0;
                u32 a = has_alpha ? p >> 24 : 255;
                if (mask && sx < w && y < h && (mask[y * w + sx] & 0xFFFFFF)) a = 0;
                if (key != ~0u && (p & 0xFFFFFF) == key) a = 0;
                d[y * il->cx + x] = (a << 24) | (p & 0xFFFFFF);
            }
    }
    il->n += k;
    return first;
}
static int WINAPI ImageList_Add(HIMAGELIST il, HBITMAP bm, HBITMAP mask)
{
    if (!il_ok(il)) return -1;
    int w, h, mw, mh;
    u32 *px = bitmap_pixels(bm, &w, &h);
    if (!px) return -1;
    u32 *mp = mask ? bitmap_pixels(mask, &mw, &mh) : NULL;
    if (mp && (mw != w || mh != h)) { proc_free(mp); mp = NULL; }
    int r = il_add(il, px, w, h, mp, ~0u);
    proc_free(px); proc_free(mp);
    return r;
}
static int WINAPI ImageList_AddMasked(HIMAGELIST il, HBITMAP bm, COLORREF key)
{
    if (!il_ok(il)) return -1;
    int w, h;
    u32 *px = bitmap_pixels(bm, &w, &h);
    if (!px) return -1;
    int r = il_add(il, px, w, h, NULL, cref2px(key));
    proc_free(px);
    return r;
}
static int WINAPI ImageList_ReplaceIcon(HIMAGELIST il, int i, HICON icon)
{
    if (!il_ok(il) || i >= il->n) return -1;
    int w = 0, h = 0;
    const u32 *src = uicon_pixels(icon, &w, &h);
    u32 *tmp = NULL;
    if (!src) {                                                /* a standard icon (IDI_*): draw it */
        tmp = proc_alloc((size_t)il->cx * il->cy * 4);
        if (!tmp) return -1;
        memset(tmp, 0, (size_t)il->cx * il->cy * 4);
        w = il->cx; h = il->cy;
        int kind = ICON_APP;
        u32 id = (u32)(ULONG_PTR)icon & 0xFFFF;
        if (id == 32513 || id == 32515 + 1) kind = ICON_ERROR;
        else if (id == 32514) kind = ICON_QUESTION; else if (id == 32515) kind = ICON_WARN; else if (id == 32516) kind = ICON_INFO;
        int c = w / 2, r = w / 2 - 1;                          /* a disc in the kind's colour */
        u32 col = kind == ICON_ERROR ? 0xC42B1C : kind == ICON_WARN ? 0xE8A21A : kind == ICON_INFO ? 0x2F6FC2 : TH_ACCENT;
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { int dx = x - c, dy = y - c; if (dx * dx + dy * dy <= r * r) tmp[y * w + x] = 0xFF000000 | col; }
        src = tmp;
    }
    u32 *scaled = proc_alloc((size_t)il->cx * il->cy * 4);
    if (!scaled) { proc_free(tmp); return -1; }
    for (int y = 0; y < il->cy; y++) for (int x = 0; x < il->cx; x++) scaled[y * il->cx + x] = src[(y * h / il->cy) * w + x * w / il->cx];
    int r;
    if (i < 0) { r = il_add(il, scaled, il->cx, il->cy, NULL, ~0u); }
    else { memcpy(il->px + (size_t)i * il->cx * il->cy, scaled, (size_t)il->cx * il->cy * 4); r = i; }
    proc_free(scaled); proc_free(tmp);
    return r;
}
static BOOL WINAPI ImageList_Remove(HIMAGELIST il, int i)
{
    if (!il_ok(il)) return FALSE;
    if (i < 0) { il->n = 0; return TRUE; }
    if (i >= il->n) return FALSE;
    size_t sz = (size_t)il->cx * il->cy;
    memmove(il->px + i * sz, il->px + (i + 1) * sz, (size_t)(il->n - i - 1) * sz * 4);
    il->n--;
    return TRUE;
}
static BOOL WINAPI ImageList_Replace(HIMAGELIST il, int i, HBITMAP bm, HBITMAP mask)
{
    if (!il_ok(il) || i < 0 || i >= il->n) return FALSE;
    int n = il->n, r = ImageList_Add(il, bm, mask);
    if (r < 0) return FALSE;
    size_t sz = (size_t)il->cx * il->cy;
    memcpy(il->px + i * sz, il->px + r * sz, sz * 4);
    il->n = n;
    return TRUE;
}
typedef HBITMAP (WINAPI *cds_fn)(HDC, const BITMAPINFO *, UINT, void **, HANDLE, DWORD);
typedef HDC (WINAPI *ccdc_fn)(HDC);
typedef BOOL (WINAPI *deldc_fn)(HDC);
typedef BOOL (WINAPI *delobj_fn)(HGDIOBJ);
typedef BOOL (WINAPI *bitblt_fn)(HDC, int, int, int, int, HDC, int, int, DWORD);
static BOOL il_draw(HIMAGELIST il, int i, HDC dc, int x, int y, int cx, int cy, COLORREF bk, UINT style)
{
    if (!il_ok(il) || i < 0 || i >= il->n) return FALSE;
    if (cx <= 0) cx = il->cx;
    if (cy <= 0) cy = il->cy;
    static cds_fn cds; static ccdc_fn ccdc; static deldc_fn deldc; static delobj_fn delobj; static bitblt_fn bitblt;
    if (!cds) { cds = (cds_fn)gdi_fn("CreateDIBSection"); ccdc = (ccdc_fn)gdi_fn("CreateCompatibleDC"); deldc = (deldc_fn)gdi_fn("DeleteDC");
                delobj = (delobj_fn)gdi_fn("DeleteObject"); bitblt = (bitblt_fn)gdi_fn("BitBlt"); }
    if (!cds || !ccdc || !bitblt) return FALSE;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = 40; bi.bmiHeader.biWidth = cx; bi.bmiHeader.biHeight = -cy; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    u32 *px = NULL;
    HBITMAP bm = cds(NULL, &bi, 0, (void **)&px, NULL, 0);
    if (!bm || !px) return FALSE;
    HDC mem = ccdc(dc);
    HGDIOBJ old = SelectObject(mem, bm);
    int transparent = (style & ILD_TRANSPARENT) || bk == CLR_NONE || il->bk == CLR_NONE;
    if (transparent) bitblt(mem, 0, 0, cx, cy, dc, x, y, 0x00CC0020);
    else { u32 c = cref2px(bk == CLR_DEFAULT ? il->bk : bk); for (int k = 0; k < cx * cy; k++) px[k] = c; }
    const u32 *src = il->px + (size_t)i * il->cx * il->cy;
    for (int yy = 0; yy < cy; yy++)
        for (int xx = 0; xx < cx; xx++) {
            u32 s = src[(yy * il->cy / cy) * il->cx + xx * il->cx / cx], a = s >> 24, *d = &px[yy * cx + xx];
            if (style & ILD_MASK) { *d = a ? 0 : 0xFFFFFF; continue; }
            if (a == 255) *d = s & 0xFFFFFF;
            else if (a) {
                u32 o = 0;                                   /* the pictures are kept with straight alpha */
                for (int sh = 0; sh < 24; sh += 8) o |= (((s >> sh & 255) * a + (*d >> sh & 255) * (255 - a) + 127) / 255) << sh;
                *d = o;
            }
            if ((style & (ILD_SELECTED | ILD_FOCUS)) && a) *d = ((((*d & 0xFF00FF) + (TH_ACCENT & 0xFF00FF)) >> 1) & 0xFF00FF) | ((((*d & 0xFF00) + (TH_ACCENT & 0xFF00)) >> 1) & 0xFF00);
        }
    bitblt(dc, x, y, cx, cy, mem, 0, 0, 0x00CC0020);
    SelectObject(mem, old);
    deldc(mem);
    delobj(bm);
    return TRUE;
}
BOOL WINAPI ImageList_Draw(HIMAGELIST il, int i, HDC dc, int x, int y, UINT style) { return il_draw(il, i, dc, x, y, 0, 0, CLR_DEFAULT, style); }
static BOOL WINAPI ImageList_DrawEx(HIMAGELIST il, int i, HDC dc, int x, int y, int dx, int dy, COLORREF bk, COLORREF fg, UINT style)
{
    (void)fg;
    return il_draw(il, i, dc, x, y, dx, dy, bk, style);
}
typedef struct { DWORD cbSize; HIMAGELIST himl; int i; HDC hdcDst; int x, y, cx, cy, xBitmap, yBitmap; COLORREF rgbBk, rgbFg; UINT fStyle; } IMAGELISTDRAWPARAMS;
static BOOL WINAPI ImageList_DrawIndirect(const IMAGELISTDRAWPARAMS *p) { return p ? il_draw(p->himl, p->i, p->hdcDst, p->x, p->y, p->cx, p->cy, p->rgbBk, p->fStyle) : FALSE; }
static HIMAGELIST WINAPI ImageList_Duplicate(HIMAGELIST il)
{
    if (!il_ok(il)) return NULL;
    HIMAGELIST d = ImageList_Create(il->cx, il->cy, (UINT)il->flags, il->n, il->grow);
    if (d && il->n && il_reserve(d, il->n)) { memcpy(d->px, il->px, (size_t)il->n * il->cx * il->cy * 4); d->n = il->n; d->bk = il->bk; }
    return d;
}
typedef HANDLE (WINAPI *loadimage_fn)(HINSTANCE, const wchar *, UINT, int, int, UINT);
static HIMAGELIST WINAPI ImageList_LoadImageW(HINSTANCE inst, const wchar *name, int cx, int grow, COLORREF mask, UINT type, UINT flags)
{
    loadimage_fn li = (loadimage_fn)user_fn("LoadImageW");
    if (!li || type != 0) return NULL;                               /* IMAGE_BITMAP only */
    HBITMAP bm = (HBITMAP)li(inst, name, 0, 0, 0, flags);
    if (!bm) return NULL;
    BITMAP b;
    GetObjectW(bm, sizeof b, &b);
    HIMAGELIST il = ImageList_Create(cx, b.bmHeight < 0 ? -b.bmHeight : b.bmHeight, 0x20 | (mask != CLR_NONE ? ILC_MASK : 0), 4, grow);
    if (il) { if (mask != CLR_NONE) ImageList_AddMasked(il, bm, mask); else ImageList_Add(il, bm, NULL); }
    delobj_fn del = (delobj_fn)gdi_fn("DeleteObject");
    if (del) del(bm);
    return il;
}
static HIMAGELIST WINAPI ImageList_LoadImageA(HINSTANCE inst, const char *name, int cx, int grow, COLORREF mask, UINT type, UINT flags)
{
    if (IS_INTRES(name)) return ImageList_LoadImageW(inst, (const wchar *)name, cx, grow, mask, type, flags);
    wchar w[260];
    a2w(name, w, 260);
    return ImageList_LoadImageW(inst, w, cx, grow, mask, type, flags);
}
static HICON WINAPI ImageList_GetIcon(HIMAGELIST il, int i, UINT flags)
{
    (void)flags;
    if (!il_ok(il) || i < 0 || i >= il->n) return NULL;
    static cds_fn cds; static delobj_fn del; static HICON (WINAPI *mk)(void *); static HBITMAP (WINAPI *cb)(int, int, UINT, UINT, const void *);
    if (!cds) { del = (delobj_fn)gdi_fn("DeleteObject"); mk = (HICON (WINAPI *)(void *))user_fn("CreateIconIndirect"); cb = (HBITMAP (WINAPI *)(int, int, UINT, UINT, const void *))gdi_fn("CreateBitmap"); cds = (cds_fn)gdi_fn("CreateDIBSection"); }
    if (!cds || !del || !mk || !cb) return NULL;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = 40; bi.bmiHeader.biWidth = il->cx; bi.bmiHeader.biHeight = -il->cy; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    u32 *px = NULL;
    struct { BOOL icon; DWORD x, y; HBITMAP mask, color; } ii = { TRUE, 0, 0, cb(il->cx, il->cy, 1, 1, NULL), cds(NULL, &bi, 0, (void **)&px, NULL, 0) };
    HICON r = NULL;
    if (ii.mask && ii.color && px) { memcpy(px, il->px + (size_t)i * il->cx * il->cy, (size_t)il->cx * il->cy * 4); r = mk(&ii); }
    if (ii.mask) del(ii.mask);
    if (ii.color) del(ii.color);
    return r;
}
static BOOL WINAPI ImageList_Copy(HIMAGELIST dst, int to, HIMAGELIST src, int from, UINT flags)     /* ILCF_MOVE 0, ILCF_SWAP 1 */
{
    if (!il_ok(dst) || dst != src || to < 0 || from < 0 || to >= dst->n || from >= dst->n) return FALSE;       /* as in Windows: within one list */
    const int n = dst->cx * dst->cy;
    u32 *a = dst->px + (size_t)to * n, *b = dst->px + (size_t)from * n;
    for (int k = 0; k < n; k++) { const u32 t = a[k]; a[k] = b[k]; if (flags & 1) b[k] = t; }
    return TRUE;
}
/* The drag image: a small layered window that lets the mouse through and follows ImageList_DragMove. */
static struct { HIMAGELIST il; int hx, hy, x, y; HWND w, over; BOOL shown; } il_drag;
static void drag_place(void)
{
    static BOOL (WINAPI *swp)(HWND, HWND, int, int, int, int, UINT); static BOOL (WINAPI *gwr)(HWND, RECT *);
    if (!swp) { gwr = (BOOL (WINAPI *)(HWND, RECT *))user_fn("GetWindowRect"); swp = (BOOL (WINAPI *)(HWND, HWND, int, int, int, int, UINT))user_fn("SetWindowPos"); }
    RECT r = { 0, 0, 0, 0 };
    if (il_drag.over) gwr(il_drag.over, &r);                /* the coordinates count from the window's corner, not its client area's */
    if (il_drag.w) swp(il_drag.w, (HWND)(LONG_PTR)-1, r.left + il_drag.x - il_drag.hx, r.top + il_drag.y - il_drag.hy, 0, 0, 1 | 0x10 | (il_drag.shown ? 0x40 : 0x80));
}
static void WINAPI ImageList_EndDrag(void)
{
    if (il_drag.w) DestroyWindow(il_drag.w);
    if (il_drag.il) ImageList_Destroy(il_drag.il);
    memset(&il_drag, 0, sizeof il_drag);
}
static int drag_picture(void)
{
    static cds_fn cds; static ccdc_fn ccdc; static deldc_fn deldc; static delobj_fn delobj; static BOOL (WINAPI *ulw)(HWND, HDC, POINT *, SIZE *, HDC, POINT *, COLORREF, void *, DWORD);
    if (!cds) { ccdc = (ccdc_fn)gdi_fn("CreateCompatibleDC"); deldc = (deldc_fn)gdi_fn("DeleteDC"); delobj = (delobj_fn)gdi_fn("DeleteObject"); ulw = (BOOL (WINAPI *)(HWND, HDC, POINT *, SIZE *, HDC, POINT *, COLORREF, void *, DWORD))user_fn("UpdateLayeredWindow"); cds = (cds_fn)gdi_fn("CreateDIBSection"); }
    HIMAGELIST il = il_drag.il;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = 40; bi.bmiHeader.biWidth = il->cx; bi.bmiHeader.biHeight = -il->cy; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    u32 *px = NULL;
    HBITMAP bm = cds(NULL, &bi, 0, (void **)&px, NULL, 0);
    if (!bm || !px) return 0;
    for (int k = 0; k < il->cx * il->cy; k++) { const u32 s = il->px[k], a = s >> 24; px[k] = a << 24 | (s >> 16 & 255) * a / 255 << 16 | (s >> 8 & 255) * a / 255 << 8 | (s & 255) * a / 255; }
    HDC dc = ccdc(NULL);
    HGDIOBJ old = SelectObject(dc, bm);
    SIZE sz = { il->cx, il->cy };
    POINT z = { 0, 0 };
    DWORD blend = 0x01B40000;                                /* AC_SRC_ALPHA, 180 of 255 */
    const BOOL ok = ulw(il_drag.w, NULL, NULL, &sz, dc, &z, 0, &blend, 2);
    SelectObject(dc, old); deldc(dc); delobj(bm);
    return ok;
}
static BOOL WINAPI ImageList_BeginDrag(HIMAGELIST il, int i, int hx, int hy)
{
    if (!il_ok(il) || i < 0 || i >= il->n) return FALSE;
    ImageList_EndDrag();
    HIMAGELIST d = ImageList_Create(il->cx, il->cy, 0x20, 1, 1);
    if (!d || !il_reserve(d, 1)) return FALSE;
    memcpy(d->px, il->px + (size_t)i * il->cx * il->cy, (size_t)il->cx * il->cy * 4); d->n = 1;
    il_drag.il = d; il_drag.hx = hx; il_drag.hy = hy;
    il_drag.w = CreateWindowExW(0x80000 | 0x20 | 0x80 | 0x08000000 | 8, (const wchar *)L"Static", NULL, 0x80000000u, 0, 0, il->cx, il->cy, NULL, NULL, NULL, NULL);
    if (il_drag.w && drag_picture()) return TRUE;
    ImageList_EndDrag();
    return FALSE;
}
static BOOL WINAPI ImageList_DragMove(int x, int y) { if (!il_drag.il) return FALSE; il_drag.x = x; il_drag.y = y; drag_place(); return TRUE; }
static BOOL WINAPI ImageList_DragShowNolock(BOOL on) { if (!il_drag.il) return FALSE; il_drag.shown = on; drag_place(); return TRUE; }
static BOOL WINAPI ImageList_DragEnter(HWND h, int x, int y) { if (!il_drag.il) return FALSE; il_drag.over = h; il_drag.shown = TRUE; il_drag.x = x; il_drag.y = y; drag_place(); return TRUE; }
static BOOL WINAPI ImageList_DragLeave(HWND h) { (void)h; return ImageList_DragShowNolock(FALSE); }
static BOOL WINAPI ImageList_SetDragCursorImage(HIMAGELIST il, int i, int hx, int hy)               /* the pointer's own picture is drawn by the system */
{ (void)hx; (void)hy; return il_drag.il && il_ok(il) && i >= 0 && i < il->n; }
static HIMAGELIST WINAPI ImageList_GetDragImage(POINT *at, POINT *hot) { if (at) { at->x = il_drag.x; at->y = il_drag.y; } if (hot) { hot->x = il_drag.hx; hot->y = il_drag.hy; } return il_drag.il; }
static BOOL WINAPI ImageList_GetImageInfo(HIMAGELIST il, int i, void *info)
{
    if (!il_ok(il) || i < 0 || i >= il->n || !info) return FALSE;
    struct { HBITMAP a, b; int u1, u2; RECT r; } *p = info;             /* IMAGEINFO; the pictures are not kept as bitmaps */
    p->a = p->b = NULL; p->r.left = 0; p->r.top = 0; p->r.right = il->cx; p->r.bottom = il->cy;
    return TRUE;
}

/* ==== msctls_progress32 ========================================================= */
enum { PBM_SETRANGE = 0x401, PBM_SETPOS, PBM_DELTAPOS, PBM_SETSTEP, PBM_STEPIT, PBM_SETRANGE32, PBM_GETRANGE, PBM_GETPOS,
       PBM_SETBARCOLOR, PBM_SETMARQUEE, PBM_GETSTEP = 0x40D, PBM_GETBKCOLOR, PBM_GETBARCOLOR, PBM_SETSTATE, PBM_GETSTATE };
#define PBS_SMOOTH 1
#define PBS_VERTICAL 4
#define PBS_MARQUEE 8
typedef struct { int lo, hi, pos, step, marquee, mpos, state; COLORREF bar, bk; } pb_t;
static void pb_paint(HWND h, pb_t *p, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    int W = wi->client_cx, H = wi->client_cy, vert = (wi->style & PBS_VERTICAL) != 0;
    u32 bg = p->bk != CLR_DEFAULT ? cref2px(p->bk) : TH_FACE;
    pd_fill(dc, 0, 0, W, H, bg);
    /* Windows 11: a thin rounded track with the accent fill on top */
    int th = vert ? (W < 6 ? W : 6) : (H < 6 ? H : 6);
    int tl = vert ? (W - th) / 2 : 0, tt = vert ? 0 : (H - th) / 2;
    u32 fill = p->bar != CLR_DEFAULT ? cref2px(p->bar) : p->state == 2 ? 0xC42B1C : p->state == 3 ? 0xD8A400 : TH_ACCENT;
    if (vert) pd_round(dc, PD_FILL_ROUND, tl + th / 2 - 1, 0, tl + th / 2 + 1, H, 1, 0x8F8277);
    else pd_round(dc, PD_FILL_ROUND, 0, tt + th / 2 - 1, W, tt + th / 2 + 1, 1, 0x8F8277);
    if ((wi->style & PBS_MARQUEE) && p->marquee) {
        int len = (vert ? H : W) / 3, at = p->mpos % ((vert ? H : W) + len) - len;
        int a = at < 0 ? 0 : at, b = at + len > (vert ? H : W) ? (vert ? H : W) : at + len;
        if (b > a) { if (vert) pd_round(dc, PD_FILL_ROUND, tl, H - b, tl + th, H - a, th / 2, fill); else pd_round(dc, PD_FILL_ROUND, a, tt, b, tt + th, th / 2, fill); }
    } else if (p->hi > p->lo) {
        long long span = (long long)p->hi - p->lo, v = (long long)p->pos - p->lo;
        int len = (int)((vert ? H : W) * v / span);
        if (len > 0) { if (vert) pd_round(dc, PD_FILL_ROUND, tl, H - len, tl + th, H, th / 2, fill); else pd_round(dc, PD_FILL_ROUND, 0, tt, len, tt + th, th / 2, fill); }
    }
    EndPaint(h, &ps);
}
static LRESULT WINAPI ProgressProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    pb_t *p = ctl_state(h, sizeof(pb_t));
    wnd_info wi;
    if (!p || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    if (!p->step && !p->hi) { p->hi = 100; p->step = 10; p->bar = p->bk = CLR_DEFAULT; p->state = 1; }
    int old = p->pos;
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: pb_paint(h, p, &wi); return 0;
    case WM_TIMER: if (wp == 1) { p->mpos += 4; InvalidateRect(h, NULL, FALSE); } return 0;
    case PBM_SETRANGE: { int o = (p->lo & 0xFFFF) | (p->hi << 16); p->lo = (int)(lp & 0xFFFF); p->hi = (int)((lp >> 16) & 0xFFFF); cc_inval(h); return o; }
    case PBM_SETRANGE32: { int o = (p->lo & 0xFFFF) | (p->hi << 16); p->lo = (int)wp; p->hi = (int)lp; cc_inval(h); return o; }
    case PBM_GETRANGE: if (lp) { ((int *)lp)[0] = p->lo; ((int *)lp)[1] = p->hi; } return wp ? p->lo : p->hi;
    case PBM_SETPOS: p->pos = (int)wp; break;
    case PBM_DELTAPOS: p->pos += (int)wp; break;
    case PBM_SETSTEP: { int o = p->step; p->step = (int)wp; return o; }
    case PBM_GETSTEP: return p->step;
    case PBM_STEPIT: p->pos += p->step; if (p->pos > p->hi) p->pos = p->lo + (p->pos - p->hi); break;
    case PBM_GETPOS: return p->pos;
    case PBM_SETBARCOLOR: { COLORREF o = p->bar; p->bar = (COLORREF)lp; cc_inval(h); return o; }
    case CCM_SETBKCOLOR: { COLORREF o = p->bk; p->bk = (COLORREF)lp; cc_inval(h); return o; }
    case PBM_GETBARCOLOR: return p->bar;
    case PBM_GETBKCOLOR: return p->bk;
    case PBM_SETSTATE: { int o = p->state; p->state = (int)wp; cc_inval(h); return o; }
    case PBM_GETSTATE: return p->state;
    case PBM_SETMARQUEE:
        p->marquee = wp != 0;
        if (p->marquee) SYS(NtTimer, 0, h, 1, lp ? (u64)lp : 30, 0); else SYS(NtTimer, 1, h, 1);
        cc_inval(h);
        return TRUE;
    default: return DefWindowProcW(h, msg, wp, lp);
    }
    if (p->pos < p->lo) p->pos = p->lo;
    if (p->pos > p->hi) p->pos = p->hi;
    if (p->pos != old) InvalidateRect(h, NULL, FALSE);
    return old;
}

/* ==== msctls_trackbar32 ========================================================== */
enum { TBM_GETPOS = 0x400, TBM_GETRANGEMIN, TBM_GETRANGEMAX, TBM_GETTIC, TBM_SETTIC, TBM_SETPOS, TBM_SETRANGE, TBM_SETRANGEMIN,
       TBM_SETRANGEMAX, TBM_CLEARTICS, TBM_SETSEL, TBM_SETSELSTART, TBM_SETSELEND, TBM_GETPTICS = 0x40E, TBM_GETTICPOS,
       TBM_GETNUMTICS, TBM_GETSELSTART, TBM_GETSELEND, TBM_CLEARSEL, TBM_SETTICFREQ, TBM_SETPAGESIZE, TBM_GETPAGESIZE,
       TBM_SETLINESIZE, TBM_GETLINESIZE, TBM_GETTHUMBRECT, TBM_GETCHANNELRECT, TBM_SETTHUMBLENGTH, TBM_GETTHUMBLENGTH,
       TBM_SETTOOLTIPS, TBM_GETTOOLTIPS, TBM_SETTIPSIDE, TBM_SETBUDDY, TBM_GETBUDDY, TBM_SETPOSNOTIFY = 0x442 };
#define TBS_AUTOTICKS 1
#define TBS_VERT 2
#define TBS_NOTICKS 0x10
#define TBS_BOTH 8
typedef struct { int lo, hi, pos, page, line, freq, drag, focused, hot, init; } tb_t;
static int tb_len(wnd_info *wi) { return ((wi->style & TBS_VERT) ? wi->client_cy : wi->client_cx) - 24; }
static int tb_at(tb_t *t, wnd_info *wi)            /* thumb centre along the channel */
{
    int len = tb_len(wi);
    if (t->hi <= t->lo || len <= 0) return 12;
    return 12 + (int)((long long)len * (t->pos - t->lo) / (t->hi - t->lo));
}
static void tb_paint(HWND h, tb_t *t, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    int W = wi->client_cx, H = wi->client_cy, vert = (wi->style & TBS_VERT) != 0, en = !(wi->style & WS_DISABLED);
    ctl_fill(h, dc, 0x0138, 0, 0, W, H);                     /* WM_CTLCOLORSTATIC */
    int c = vert ? W / 2 : H / 2, at = tb_at(t, wi), len = tb_len(wi);
    u32 acc = en ? TH_ACCENT : 0xC8BCB0;
    if (!vert) {
        pd_round(dc, PD_FILL_ROUND, 12, c - 2, 12 + len, c + 2, 2, 0x8F8277);
        pd_round(dc, PD_FILL_ROUND, 12, c - 2, at, c + 2, 2, acc);
    } else {
        pd_round(dc, PD_FILL_ROUND, c - 2, 12, c + 2, 12 + len, 2, 0x8F8277);
        pd_round(dc, PD_FILL_ROUND, c - 2, at, c + 2, 12 + len, 2, acc);
    }
    if ((wi->style & TBS_AUTOTICKS) && !(wi->style & TBS_NOTICKS) && t->hi > t->lo) {
        int f = t->freq > 0 ? t->freq : 1;
        for (int v = t->lo; v <= t->hi; v += f) {
            int p = 12 + (int)((long long)len * (v - t->lo) / (t->hi - t->lo));
            if (!vert) pd_fill(dc, p, c + 9, p + 1, c + 13, 0xA89C90); else pd_fill(dc, c + 9, p, c + 13, p + 1, 0xA89C90);
        }
    }
    float tx = vert ? (float)c : (float)at, ty = vert ? (float)at : (float)c;
    pd_circle(dc, tx, ty, 10.0f, 0xD3C7BA);
    pd_circle(dc, tx, ty, 9.0f, 0xFFFFFF);
    pd_circle(dc, tx, ty, t->drag ? 4.5f : t->hot ? 6.5f : 5.5f, acc);
    if (t->focused) pd_round(dc, PD_FRAME_ROUND, 1, 1, W - 1, H - 1, 4, 0xE6DED6);
    EndPaint(h, &ps);
}
static void tb_set(HWND h, tb_t *t, int pos, int notify_code)
{
    if (pos < t->lo) pos = t->lo;
    if (pos > t->hi) pos = t->hi;
    if (pos == t->pos && notify_code != 5 && notify_code != 4 && notify_code != 8) return;
    int changed = pos != t->pos;
    t->pos = pos;
    if (changed) InvalidateRect(h, NULL, FALSE);
    if (notify_code >= 0) {
        wnd_info wi;
        if (cc_info(h, &wi) && wi.parent)
            send_msg(wi.parent, (wi.style & TBS_VERT) ? WM_VSCROLL : WM_HSCROLL, (WPARAM)(u16)notify_code | ((WPARAM)(u16)pos << 16), (LPARAM)h);
    }
}
static LRESULT WINAPI TrackbarProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    tb_t *t = ctl_state(h, sizeof(tb_t));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    if (!t->init) { t->init = 1; t->hi = 100; t->page = 20; t->line = 1; t->freq = 1; }
    int vert = (wi.style & TBS_VERT) != 0;
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: tb_paint(h, t, &wi); return 0;
    case WM_LBUTTONDOWN: {
        SetFocus(h);
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16), p = vert ? y : x, at = tb_at(t, &wi);
        if (p >= at - 11 && p <= at + 11) { t->drag = 1; SetCapture(h); cc_inval(h); return 0; }
        tb_set(h, t, t->pos + (p < at ? -t->page : t->page) * (vert ? 1 : 1), p < at ? 2 : 3);
        tb_set(h, t, t->pos, 8);
        return 0;
    }
    case WM_MOUSEMOVE: {
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16), p = vert ? y : x;
        if (t->drag) {
            int len = tb_len(&wi);
            int v = len > 0 ? t->lo + (int)(((long long)(p - 12) * (t->hi - t->lo) + len / 2) / len) : t->lo;
            if (v != t->pos) tb_set(h, t, v, 5);
        } else { int hot = p >= tb_at(t, &wi) - 11 && p <= tb_at(t, &wi) + 11; if (hot != t->hot) { t->hot = hot; InvalidateRect(h, NULL, FALSE); } }
        return 0;
    }
    case WM_MOUSELEAVE: if (t->hot) { t->hot = 0; InvalidateRect(h, NULL, FALSE); } return 0;
    case WM_LBUTTONUP:
        if (t->drag) { t->drag = 0; ReleaseCapture(); tb_set(h, t, t->pos, 4); tb_set(h, t, t->pos, 8); cc_inval(h); }
        return 0;
    case WM_KEYDOWN: {
        int code = -1, v = t->pos;
        switch (wp) {
        case VK_LEFT: case VK_UP: v -= t->line; code = 0; break;
        case VK_RIGHT: case VK_DOWN: v += t->line; code = 1; break;
        case VK_PRIOR: v -= t->page; code = 2; break;
        case VK_NEXT: v += t->page; code = 3; break;
        case VK_HOME: v = t->lo; code = 6; break;
        case VK_END: v = t->hi; code = 7; break;
        }
        if (code >= 0) { tb_set(h, t, v, code); tb_set(h, t, t->pos, 8); }
        return 0;
    }
    case WM_SETFOCUS: t->focused = 1; cc_inval(h); return 0;
    case WM_KILLFOCUS: t->focused = 0; cc_inval(h); return 0;
    case WM_GETDLGCODE: return 0x1;
    case TBM_GETPOS: return t->pos;
    case TBM_GETRANGEMIN: return t->lo;
    case TBM_GETRANGEMAX: return t->hi;
    case TBM_SETPOS: case TBM_SETPOSNOTIFY: tb_set(h, t, (int)lp, msg == TBM_SETPOSNOTIFY ? 4 : -1); return 0;
    case TBM_SETRANGE: t->lo = (int)(short)(lp & 0xFFFF); t->hi = (int)(short)((lp >> 16) & 0xFFFF); tb_set(h, t, t->pos, -1); cc_inval(h); return 0;
    case TBM_SETRANGEMIN: t->lo = (int)lp; tb_set(h, t, t->pos, -1); cc_inval(h); return 0;
    case TBM_SETRANGEMAX: t->hi = (int)lp; tb_set(h, t, t->pos, -1); cc_inval(h); return 0;
    case TBM_SETTICFREQ: t->freq = (int)wp; cc_inval(h); return 0;
    case TBM_SETPAGESIZE: { int o = t->page; t->page = (int)lp; return o; }
    case TBM_GETPAGESIZE: return t->page;
    case TBM_SETLINESIZE: { int o = t->line; t->line = (int)lp; return o; }
    case TBM_GETLINESIZE: return t->line;
    case TBM_GETNUMTICS: return t->freq > 0 && t->hi > t->lo ? (t->hi - t->lo) / t->freq + 1 : 2;
    case TBM_SETTIC: case TBM_CLEARTICS: case TBM_SETSEL: case TBM_SETSELSTART: case TBM_SETSELEND: case TBM_CLEARSEL:
    case TBM_SETTHUMBLENGTH: case TBM_SETTOOLTIPS: case TBM_SETTIPSIDE: return 0;
    case TBM_GETTHUMBRECT: if (lp) { int at = tb_at(t, &wi); RECT *r = (RECT *)lp;
        if (vert) { r->left = 0; r->right = wi.client_cx; r->top = at - 10; r->bottom = at + 10; }
        else { r->left = at - 10; r->right = at + 10; r->top = 0; r->bottom = wi.client_cy; } } return 0;
    case TBM_GETCHANNELRECT: if (lp) { RECT *r = (RECT *)lp; r->left = 12; r->right = 12 + tb_len(&wi); r->top = wi.client_cy / 2 - 2; r->bottom = r->top + 4; } return 0;
    case TBM_GETBUDDY: case TBM_SETBUDDY: case TBM_GETTOOLTIPS: return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== msctls_updown32 ============================================================== */
enum { UDM_SETRANGE = 0x465, UDM_GETRANGE, UDM_SETPOS, UDM_GETPOS, UDM_SETBUDDY, UDM_GETBUDDY, UDM_SETACCEL, UDM_GETACCEL,
       UDM_SETBASE, UDM_GETBASE, UDM_SETRANGE32, UDM_GETRANGE32, UDM_SETPOS32, UDM_GETPOS32 };
#define UDS_WRAP 1
#define UDS_SETBUDDYINT 2
#define UDS_ALIGNRIGHT 4
#define UDS_ALIGNLEFT 8
#define UDS_AUTOBUDDY 0x10
#define UDS_ARROWKEYS 0x20
#define UDS_HORZ 0x40
#define UDS_NOTHOUSANDS 0x80
#define UDN_DELTAPOS (-722)
typedef struct { NMHDR hdr; int iPos, iDelta; } NMUPDOWN;
typedef struct { int lo, hi, pos, pressed, hot, base, init; HWND buddy; WNDPROC buddy_proc; } ud_t;
static void ud_show(HWND h, ud_t *u, wnd_info *wi)
{
    if (!u->buddy || !(wi->style & UDS_SETBUDDYINT)) return;
    char a[24];
    if (u->base == 16) fmt_snprintf(a, sizeof a, "0x%X", u->pos);
    else if (!(wi->style & UDS_NOTHOUSANDS) && (u->pos >= 1000 || u->pos <= -1000)) {
        char t[24]; fmt_snprintf(t, sizeof t, "%d", u->pos < 0 ? -u->pos : u->pos);
        int n = (int)strlen(t), k = 0;
        if (u->pos < 0) a[k++] = '-';
        for (int i = 0; i < n; i++) { a[k++] = t[i]; if ((n - i - 1) % 3 == 0 && i < n - 1) a[k++] = ','; }
        a[k] = 0;
    } else fmt_snprintf(a, sizeof a, "%d", u->pos);
    wchar w[24];
    a2w(a, w, 24);
    send_msg(u->buddy, WM_SETTEXT, 0, (LPARAM)w);
    (void)h;
}
static int ud_read_buddy(ud_t *u, wnd_info *wi)
{
    if (!u->buddy || !(wi->style & UDS_SETBUDDYINT)) return u->pos;
    wchar w[32];
    w[0] = 0;
    send_msg(u->buddy, WM_GETTEXT, 32, (LPARAM)w);
    char a[32];
    int k = 0;
    for (int i = 0; w[i] && k < 31; i++) if (w[i] != ',') a[k++] = (char)w[i];
    a[k] = 0;
    char *end;
    long v = strtol(a, &end, u->base == 16 ? 16 : 10);
    return end != a ? (int)v : u->pos;
}
static void ud_step(HWND h, ud_t *u, wnd_info *wi, int up)
{
    u->pos = ud_read_buddy(u, wi);
    int dir = u->hi >= u->lo ? 1 : -1, delta = up ? dir : -dir;
    NMUPDOWN nm;
    memset(&nm, 0, sizeof nm);
    nm.iPos = u->pos; nm.iDelta = delta;
    if (cc_notify(h, UDN_DELTAPOS, &nm.hdr)) return;               /* the parent said no */
    int lo = u->lo < u->hi ? u->lo : u->hi, hi = u->lo < u->hi ? u->hi : u->lo;
    int np = u->pos + nm.iDelta;
    if (np > hi) np = (wi->style & UDS_WRAP) ? lo : hi;
    if (np < lo) np = (wi->style & UDS_WRAP) ? hi : lo;
    u->pos = np;
    ud_show(h, u, wi);
    if (wi->parent) send_msg(wi->parent, (wi->style & UDS_HORZ) ? WM_HSCROLL : WM_VSCROLL, 4 | ((WPARAM)(u16)np << 16), (LPARAM)h);
}
static LRESULT WINAPI BuddyProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    HWND ud = (HWND)SYS(NtProp, 1, h, (const wchar *)L"PortalsUpDown");
    ud_t *u = ud ? ctl_state(ud, 0) : NULL;
    if (!u || !u->buddy_proc) return DefWindowProcW(h, msg, wp, lp);
    if (msg == WM_KEYDOWN && (wp == VK_UP || wp == VK_DOWN)) {
        wnd_info wi;
        if (cc_info(ud, &wi) && (wi.style & UDS_ARROWKEYS)) { ud_step(ud, u, &wi, wp == VK_UP); return 0; }
    }
    return u->buddy_proc(h, msg, wp, lp);
}
static void ud_set_buddy(HWND h, ud_t *u, wnd_info *wi, HWND b)
{
    u->buddy = b;
    if (!b) return;
    if (wi->style & UDS_ARROWKEYS) {
        SYS(NtProp, 0, b, (const wchar *)L"PortalsUpDown", h);
        u->buddy_proc = (WNDPROC)SYS(NtGetLong, b, (u64)(s64)-4, 8);
        if (u->buddy_proc != BuddyProc) SYS(NtSetLong, b, (u64)(s64)-4, (u64)BuddyProc, 8, 1);
    }
    if (wi->style & (UDS_ALIGNRIGHT | UDS_ALIGNLEFT)) {
        RECT br;
        SYS(NtGetRect, b, 1, &br);
        POINT p = { br.left, br.top };
        if (wi->parent) SYS(NtMapPoints, 0, wi->parent, &p, 1);
        int bw = br.right - br.left, bh = br.bottom - br.top, uw = 24;
        if (wi->style & UDS_ALIGNRIGHT) { cc_setpos(b, p.x, p.y, bw - uw, bh, 4 | 0x10); cc_setpos(h, p.x + bw - uw, p.y, uw, bh, 4 | 0x10); }
        else { cc_setpos(b, p.x + uw, p.y, bw - uw, bh, 4 | 0x10); cc_setpos(h, p.x, p.y, uw, bh, 4 | 0x10); }
    }
    ud_show(h, u, wi);
}
static void ud_paint(HWND h, ud_t *u, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    int W = wi->client_cx, H = wi->client_cy, horz = (wi->style & UDS_HORZ) != 0;
    pd_fill(dc, 0, 0, W, H, TH_FACE);
    pd_round(dc, PD_FILL_ROUND, 0, 0, W, H, 4, TH_CTRL_BORDER);
    pd_round(dc, PD_FILL_ROUND, 1, 1, W - 1, H - 1, 3, 0xFDFCFB);
    for (int k = 0; k < 2; k++) {                                 /* k 0 = up/right, 1 = down/left */
        int pressed = u->pressed == k + 1, hot = u->hot == k + 1;
        int l = horz ? (k ? 1 : W / 2) : 1, t = horz ? 1 : (k ? H / 2 : 1), r = horz ? (k ? W / 2 : W - 1) : W - 1, b = horz ? H - 1 : (k ? H - 1 : H / 2);
        if (pressed || hot) pd_round(dc, PD_FILL_ROUND, l, t, r, b, 3, pressed ? 0xE6DED6 : 0xF3EEE9);
        float cx = (l + r) / 2.0f, cy = (t + b) / 2.0f;
        u32 c = 0x5A4A3E;
        if (!horz) {
            float d = k ? 1.5f : -1.5f;
            pd_line(dc, cx - 3.5f, cy - d, cx, cy + d, c); pd_line(dc, cx, cy + d, cx + 3.5f, cy - d, c);
        } else {
            float d = k ? -1.5f : 1.5f;
            pd_line(dc, cx - d, cy - 3.5f, cx + d, cy, c); pd_line(dc, cx + d, cy, cx - d, cy + 3.5f, c);
        }
    }
    if (!horz) pd_fill(dc, 4, H / 2, W - 4, H / 2 + 1, 0xE6DED6);
    EndPaint(h, &ps);
}
static LRESULT WINAPI UpDownProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    ud_t *u = ctl_state(h, sizeof(ud_t));
    wnd_info wi;
    if (!u || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    if (!u->init) { u->init = 1; u->lo = 100; u->hi = 0; u->base = 10; }
    int horz = (wi.style & UDS_HORZ) != 0;
    switch (msg) {
    case WM_CREATE:
        if (wi.style & UDS_AUTOBUDDY) {
            HWND prev = (HWND)SYS(NtQuery, Q_GETWINDOW, h, 3);             /* GW_HWNDPREV */
            if (prev) ud_set_buddy(h, u, &wi, prev);
        }
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: ud_paint(h, u, &wi); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
        int up = horz ? x >= wi.client_cx / 2 : y < wi.client_cy / 2;
        u->pressed = up ? 1 : 2;
        InvalidateRect(h, NULL, FALSE);
        SetCapture(h);
        ud_step(h, u, &wi, up);
        SYS(NtTimer, 0, h, 1, 400, 0);
        return 0;
    }
    case WM_TIMER:
        if (wp == 1 && u->pressed) { SYS(NtTimer, 0, h, 1, 80, 0); ud_step(h, u, &wi, u->pressed == 1); }
        return 0;
    case WM_LBUTTONUP: case WM_CAPTURECHANGED:
        if (u->pressed) {
            u->pressed = 0; SYS(NtTimer, 1, h, 1); InvalidateRect(h, NULL, FALSE);
            if (msg == WM_LBUTTONUP) ReleaseCapture();
            if (wi.parent) send_msg(wi.parent, horz ? WM_HSCROLL : WM_VSCROLL, 8 | ((WPARAM)(u16)u->pos << 16), (LPARAM)h);
        }
        return 0;
    case WM_MOUSEMOVE: {
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16), hot = 0;
        if (x >= 0 && y >= 0 && x < wi.client_cx && y < wi.client_cy) hot = (horz ? x >= wi.client_cx / 2 : y < wi.client_cy / 2) ? 1 : 2;
        if (hot != u->hot) { u->hot = hot; InvalidateRect(h, NULL, FALSE); }
        return 0;
    }
    case WM_MOUSELEAVE: if (u->hot) { u->hot = 0; InvalidateRect(h, NULL, FALSE); } return 0;
    case UDM_SETRANGE: u->hi = (short)(lp & 0xFFFF); u->lo = (short)((lp >> 16) & 0xFFFF); return 0;
    case UDM_GETRANGE: return (LRESULT)((u32)(u16)u->lo << 16 | (u16)u->hi);
    case UDM_SETRANGE32: u->lo = (int)wp; u->hi = (int)lp; return 0;
    case UDM_GETRANGE32: if (wp) *(int *)wp = u->lo; if (lp) *(int *)lp = u->hi; return 0;
    case UDM_SETPOS: case UDM_SETPOS32: { int o = u->pos; u->pos = msg == UDM_SETPOS ? (short)(lp & 0xFFFF) : (int)lp; ud_show(h, u, &wi); return o; }
    case UDM_GETPOS: u->pos = ud_read_buddy(u, &wi); return (u16)u->pos;
    case UDM_GETPOS32: u->pos = ud_read_buddy(u, &wi); if (lp) *(BOOL *)lp = FALSE; return u->pos;
    case UDM_SETBUDDY: { HWND o = u->buddy; ud_set_buddy(h, u, &wi, (HWND)wp); return (LRESULT)o; }
    case UDM_GETBUDDY: return (LRESULT)u->buddy;
    case UDM_SETBASE: { int o = u->base; if (wp == 10 || wp == 16) u->base = (int)wp; ud_show(h, u, &wi); return o; }
    case UDM_GETBASE: return u->base;
    case UDM_SETACCEL: return TRUE;
    case UDM_GETACCEL: return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static HWND WINAPI CreateUpDownControl(DWORD style, int x, int y, int cx, int cy, HWND parent, int id, HINSTANCE inst,
                                       HWND buddy, int up, int low, int pos)
{
    HWND h = CreateWindowExW(0, (const wchar *)L"msctls_updown32", NULL, style, x, y, cx, cy, parent, (HMENU)(ULONG_PTR)id, inst, NULL);
    if (!h) return NULL;
    send_msg(h, UDM_SETRANGE32, (WPARAM)low, up);
    if (buddy) send_msg(h, UDM_SETBUDDY, (WPARAM)buddy, 0);
    send_msg(h, UDM_SETPOS32, 0, pos);
    return h;
}

/* ==== msctls_statusbar32 =========================================================== */
enum { SB_SETTEXTA = 0x401, SB_GETTEXTA, SB_GETTEXTLENGTHA, SB_SETPARTS, SB_GETPARTS = 0x406, SB_GETBORDERS, SB_SETMINHEIGHT,
       SB_SIMPLE, SB_GETRECT, SB_SETTEXTW, SB_GETTEXTLENGTHW, SB_GETTEXTW, SB_ISSIMPLE, SB_SETICON, SB_SETTIPTEXTA,
       SB_SETTIPTEXTW, SB_GETTIPTEXTA, SB_GETTIPTEXTW, SB_GETICON };
#define SB_MAXPARTS 16
typedef struct { int n, edges[SB_MAXPARTS], simple, minh; wchar *text[SB_MAXPARTS + 1]; HICON icon[SB_MAXPARTS]; } st_t;
#define SBARS_SIZEGRIP 0x100
static void st_place(HWND h, wnd_info *wi, st_t *s)
{
    if (!wi->parent) return;
    if (wi->style & 1) return;                                       /* CCS_TOP: not handled, leave it where it is */
    RECT pr;
    SYS(NtGetRect, wi->parent, 0, &pr);
    int H = cc_font_h(h) + 10;
    if (s->minh > H) H = s->minh;
    if (wi->style & 0x8) return;                                     /* CCS_NOPARENTALIGN */
    cc_setpos(h, 0, pr.bottom - H, pr.right, H, 4 | 0x10);
}
static int st_part_rect(st_t *s, wnd_info *wi, int i, RECT *r)
{
    int n = s->simple ? 1 : (s->n ? s->n : 1);
    if (i < 0 || i >= n) return 0;
    int l = i ? (s->simple ? 0 : s->edges[i - 1]) : 0, rr = (s->simple || !s->n || s->edges[i] < 0) ? wi->client_cx : s->edges[i];
    r->left = l; r->right = rr > wi->client_cx ? wi->client_cx : rr; r->top = 0; r->bottom = wi->client_cy;
    return 1;
}
static void st_paint(HWND h, st_t *s, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    int W = wi->client_cx, H = wi->client_cy, fh = pd_widths(dc)[95];
    pd_fill(dc, 0, 0, W, H, 0xF3EEE9);
    pd_fill(dc, 0, 0, W, 1, 0xE0D6CC);
    int n = s->simple ? 1 : (s->n ? s->n : 1);
    for (int i = 0; i < n; i++) {
        RECT r;
        st_part_rect(s, wi, i, &r);
        const wchar *t = s->text[s->simple ? SB_MAXPARTS : i];
        int x = r.left + 8;
        if (!s->simple && s->icon[i]) { uicon_draw(dc, x, (H - 16) / 2, s->icon[i], 16, 16); x += 20; }
        if (t) cc_text_clip(dc, x, (H - fh) / 2, r.right - x - 6, TH_CTRL_TEXT, t);
        if (i < n - 1) pd_fill(dc, r.right - 1, 5, r.right, H - 5, 0xD3C7BA);
    }
    if (wi->style & SBARS_SIZEGRIP)
        for (int k = 0; k < 3; k++) for (int j = 0; j <= k; j++) pd_fill(dc, W - 5 - j * 4, H - 5 - (k - j) * 4, W - 3 - j * 4, H - 3 - (k - j) * 4, 0xA89C90);
    EndPaint(h, &ps);
}
static LRESULT WINAPI StatusProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    st_t *s = ctl_state(h, sizeof(st_t));
    wnd_info wi;
    if (!s || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    switch (msg) {
    case WM_CREATE: {
        const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp;
        if (cs && cs->lpszName && !IS_INTRES(cs->lpszName) && *(const wchar *)cs->lpszName) s->text[0] = cc_wdup(cs->lpszName);
        st_place(h, &wi, s);
        return 0;
    }
    case WM_NCDESTROY: for (int i = 0; i <= SB_MAXPARTS; i++) { proc_free(s->text[i]); s->text[i] = NULL; } return 0;
    case WM_SIZE: if (!(wi.style & 0x4)) { static int depth; if (!depth) { depth = 1; st_place(h, &wi, s); depth = 0; } } return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: st_paint(h, s, &wi); return 0;
    case SB_SETPARTS: {
        int n = (int)wp;
        if (n < 1 || n > SB_MAXPARTS || !lp) return FALSE;
        s->n = n;
        memcpy(s->edges, (const int *)lp, (size_t)n * sizeof(int));
        cc_inval(h);
        return TRUE;
    }
    case SB_GETPARTS: { int n = s->n ? s->n : 1; if (lp) for (int i = 0; i < (int)wp && i < n; i++) ((int *)lp)[i] = s->n ? s->edges[i] : -1; return n; }
    case SB_SETTEXTW: case SB_SETTEXTA: {
        int part = (int)(wp & 0xFF);
        if (part == 255) part = SB_MAXPARTS;
        if (part > SB_MAXPARTS) return FALSE;
        proc_free(s->text[part]);
        s->text[part] = NULL;
        if (lp) s->text[part] = msg == SB_SETTEXTA ? a2w_dup((const char *)lp) : cc_wdup((const wchar *)lp);
        cc_inval(h);
        return TRUE;
    }
    case SB_GETTEXTW: case SB_GETTEXTA: case SB_GETTEXTLENGTHW: case SB_GETTEXTLENGTHA: {
        int part = (int)(wp & 0xFF);
        if (part > SB_MAXPARTS) return 0;
        const wchar *t = s->text[part] ? s->text[part] : (const wchar *)L"";
        int n = wlen(t);
        if (msg == SB_GETTEXTW && lp) memcpy((wchar *)lp, t, (size_t)n * 2 + 2);
        if (msg == SB_GETTEXTA && lp) { char *a = w2a_dup(t); if (a) { n = (int)strlen(a); memcpy((char *)lp, a, (size_t)n + 1); proc_free(a); } }
        return n;
    }
    case WM_SETTEXT: proc_free(s->text[0]); s->text[0] = cc_wdup((const wchar *)lp); cc_inval(h); return TRUE;
    case WM_GETTEXT: { const wchar *t = s->text[0] ? s->text[0] : (const wchar *)L""; wcpy((wchar *)lp, t, (int)wp); return wlen((wchar *)lp); }
    case WM_GETTEXTLENGTH: return wlen(s->text[0]);
    case SB_SIMPLE: s->simple = wp != 0; cc_inval(h); return 0;
    case SB_ISSIMPLE: return s->simple;
    case SB_GETRECT: return lp ? st_part_rect(s, &wi, (int)wp, (RECT *)lp) : FALSE;
    case SB_SETMINHEIGHT: s->minh = (int)wp; return 0;
    case SB_SETICON: if ((int)wp >= 0 && (int)wp < SB_MAXPARTS) { s->icon[wp] = (HICON)lp; cc_inval(h); } return TRUE;
    case SB_GETICON: return ((int)wp >= 0 && (int)wp < SB_MAXPARTS) ? (LRESULT)s->icon[wp] : 0;
    case SB_GETBORDERS: if (lp) { ((int *)lp)[0] = 0; ((int *)lp)[1] = 2; ((int *)lp)[2] = 2; } return TRUE;
    case SB_SETTIPTEXTA: case SB_SETTIPTEXTW: case SB_GETTIPTEXTA: case SB_GETTIPTEXTW: return 0;
    case CCM_SETBKCOLOR: return CLR_DEFAULT;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static HWND WINAPI CreateStatusWindowW(LONG style, const wchar *text, HWND parent, UINT id)
{
    return CreateWindowExW(0, (const wchar *)L"msctls_statusbar32", text, (DWORD)style, 0, 0, 0, 0, parent, (HMENU)(ULONG_PTR)id, NULL, NULL);
}
static HWND WINAPI CreateStatusWindowA(LONG style, const char *text, HWND parent, UINT id)
{
    wchar *w = a2w_dup(text);
    HWND h = CreateStatusWindowW(style, w, parent, id);
    proc_free(w);
    return h;
}
static void WINAPI DrawStatusTextW(HDC dc, RECT *r, const wchar *t, UINT flags)
{
    (void)flags;
    if (!r) return;
    pd_fill(dc, r->left, r->top, r->right, r->bottom, 0xF3EEE9);
    if (t) cc_text_clip(dc, r->left + 6, r->top + (r->bottom - r->top - pd_widths(dc)[95]) / 2, r->right - r->left - 12, TH_CTRL_TEXT, t);
}

/* ==== tooltips_class32 ================================================================ */
enum { TTM_ACTIVATE = 0x401, TTM_SETDELAYTIME = 0x403, TTM_ADDTOOLA = 0x404, TTM_DELTOOLA, TTM_NEWTOOLRECTA, TTM_RELAYEVENT,
       TTM_GETTOOLINFOA, TTM_SETTOOLINFOA, TTM_HITTESTA, TTM_GETTEXTA, TTM_UPDATETIPTEXTA, TTM_GETTOOLCOUNT, TTM_ENUMTOOLSA,
       TTM_GETCURRENTTOOLA, TTM_WINDOWFROMPOINT, TTM_TRACKACTIVATE, TTM_TRACKPOSITION, TTM_SETTIPBKCOLOR, TTM_SETTIPTEXTCOLOR,
       TTM_GETDELAYTIME, TTM_GETTIPBKCOLOR, TTM_GETTIPTEXTCOLOR, TTM_SETMAXTIPWIDTH, TTM_GETMAXTIPWIDTH, TTM_SETMARGIN,
       TTM_GETMARGIN, TTM_POP, TTM_UPDATE, TTM_GETBUBBLESIZE, TTM_ADJUSTRECT, TTM_SETTITLEA, TTM_SETTITLEW,
       TTM_POPUP = 0x422, TTM_ADDTOOLW = 0x432, TTM_DELTOOLW, TTM_NEWTOOLRECTW, TTM_GETTOOLINFOW, TTM_SETTOOLINFOW,
       TTM_HITTESTW, TTM_GETTEXTW, TTM_UPDATETIPTEXTW, TTM_GETCURRENTTOOLW = 0x43B };
#define TTF_IDISHWND 1
#define TTF_TRACK 0x20
#define TTF_ABSOLUTE 0x80
#define TTN_GETDISPINFOW (-530)
#define TTN_GETDISPINFOA (-520)
#define TTN_SHOW (-521)
#define TTN_POP (-522)
typedef struct { UINT cbSize, uFlags; HWND hwnd; UINT_PTR uId; RECT rect; HINSTANCE hinst; void *lpszText; LPARAM lParam; void *lpReserved; } TOOLINFOW_;
typedef struct { NMHDR hdr; void *lpszText; wchar szText[80]; HINSTANCE hinst; UINT uFlags; LPARAM lParam; } NMTTDISPINFOW_;
#define TT_MAX 256
typedef struct { struct { UINT flags; HWND hwnd; UINT_PTR id; RECT rect; wchar *text; int callback; HINSTANCE inst; LPARAM lp; } t[TT_MAX];
                 int n, active, shown, done, cur, over, track, maxw; u64 since; POINT last; HWND owner; } tt_t;
static int tt_find(tt_t *s, HWND hw, UINT_PTR id) { for (int i = 0; i < s->n; i++) if (s->t[i].hwnd == hw && s->t[i].id == id) return i; return -1; }
static void tt_settext(tt_t *s, int i, const void *txt, int ansi, HINSTANCE inst)
{
    proc_free(s->t[i].text);
    s->t[i].text = NULL; s->t[i].callback = 0;
    if (txt == (const void *)LPSTR_TEXTCALLBACKW) { s->t[i].callback = 1; return; }
    if (IS_INTRES(txt) && txt) { wchar w[256]; rsrc_load_string(inst, (u32)(ULONG_PTR)txt, w, 256); s->t[i].text = cc_wdup(w); return; }
    if (txt) s->t[i].text = ansi ? a2w_dup((const char *)txt) : cc_wdup((const wchar *)txt);
}
static void tt_text(HWND h, tt_t *s, int i, wchar *out, int n)
{
    out[0] = 0;
    if (!s->t[i].callback) { if (s->t[i].text) wcpy(out, s->t[i].text, n); return; }
    NMTTDISPINFOW_ di;
    memset(&di, 0, sizeof di);
    di.hdr.hwndFrom = h; di.hdr.idFrom = s->t[i].id; di.hdr.code = (UINT)TTN_GETDISPINFOW; di.uFlags = s->t[i].flags; di.lParam = s->t[i].lp;
    HWND to = s->t[i].hwnd ? s->t[i].hwnd : s->owner;
    if (s->t[i].flags & TTF_IDISHWND) { HWND p = GetParent((HWND)s->t[i].id); if (p) to = p; }
    if (!to) return;
    send_msg(to, WM_NOTIFY, s->t[i].id, (LPARAM)&di);
    if (di.lpszText && !IS_INTRES(di.lpszText)) wcpy(out, (const wchar *)di.lpszText, n);
    else if (di.szText[0]) wcpy(out, di.szText, n);
}
static int tt_hit(tt_t *s, POINT sp)
{
    HWND under = (HWND)SYS(NtQuery, Q_FROMPOINT, 0, (u64)(u32)sp.x | (u64)(u32)sp.y << 32);
    for (int i = 0; i < s->n; i++) {
        if (s->t[i].flags & TTF_TRACK) continue;
        if (s->t[i].flags & TTF_IDISHWND) { if (under == (HWND)s->t[i].id) return i; continue; }
        if (!s->t[i].hwnd || !IsWindow(s->t[i].hwnd)) continue;
        POINT p = sp;
        SYS(NtMapPoints, 0, s->t[i].hwnd, &p, 1);
        if (under != s->t[i].hwnd) continue;
        RECT r = s->t[i].rect;
        if (p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom) return i;
    }
    return -1;
}
static void tt_show(HWND h, tt_t *s, int i, POINT at)
{
    wchar t[512];
    tt_text(h, s, i, t, 512);
    if (!t[0]) return;
    SYS(NtText, 1, h, t);
    HDC dc = GetDC(h);
    RECT r = { 0, 0, s->maxw > 0 ? s->maxw : 400, 0 };
    DrawTextW(dc, t, -1, &r, 0x400 | 0x800 | (s->maxw > 0 ? 0x10 : 0x20));
    ReleaseDC(h, dc);
    int w = r.right + 18, hh = r.bottom + 10;
    RECT wa;
    SYS(NtMetrics, 1, 0, &wa);
    int x = at.x, y = at.y + 22;
    if (x + w > wa.right) x = wa.right - w;
    if (y + hh > wa.bottom) y = at.y - hh - 4;
    cc_setpos(h, x, y, w, hh, 0x10 | 4);
    SYS(NtShowWindow, h, SW_SHOWNA);
    deliver_sent();
    cc_inval(h);
    s->shown = 1; s->cur = i;
    char a[120];
    w2a(t, a, sizeof a);
    gui_log("[gui] tooltip shown: %s\n", a);
}
static void tt_hide(HWND h, tt_t *s) { if (s->shown) { SYS(NtShowWindow, h, SW_HIDE); deliver_sent(); s->shown = 0; } }
static LRESULT WINAPI TooltipProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    tt_t *s = ctl_state(h, sizeof(tt_t));
    if (!s) return DefWindowProcW(h, msg, wp, lp);
    switch (msg) {
    case WM_CREATE: { const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp; s->active = 1; s->cur = -1; s->over = -1; s->owner = cs ? cs->hwndParent : NULL; return 0; }
    case WM_NCDESTROY: for (int i = 0; i < s->n; i++) proc_free(s->t[i].text); s->n = 0; return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        pd_fill(dc, 0, 0, rc.right, rc.bottom, 0xFBF8F5);
        wchar t[512];
        SYS(NtText, 0, h, t, 512);
        SetBkMode(dc, 1);
        SetTextColor(dc, px2cref(TH_CTRL_TEXT));
        RECT r = { 9, 5, rc.right - 9, rc.bottom - 5 };
        DrawTextW(dc, t, -1, &r, 0x800 | (s->maxw > 0 ? 0x10 : 0x20));
        EndPaint(h, &ps);
        return 0;
    }
    case WM_TIMER: {
        if (wp != 1 || !s->active || s->track) return 0;
        POINT p;
        SYS(NtCursor, 1, 0, &p);
        int i = tt_hit(s, p);
        if (i != s->over || p.x != s->last.x || p.y != s->last.y) {
            if (i != s->over) { tt_hide(h, s); s->over = i; }
            s->since = tick_ms(); s->last = p; s->done = 0;
            if (s->shown && i != s->cur) tt_hide(h, s);
        } else if (i >= 0 && !s->shown && !s->done && tick_ms() - s->since >= 500) tt_show(h, s, i, p);
        else if (s->shown && tick_ms() - s->since > 6000) { tt_hide(h, s); s->done = 1; }        /* not again until the pointer moves */
        return 0;
    }
    case TTM_ADDTOOLW: case TTM_ADDTOOLA: {
        const TOOLINFOW_ *ti = (const TOOLINFOW_ *)lp;
        if (!ti || s->n >= TT_MAX) return FALSE;
        int i = s->n++;
        memset(&s->t[i], 0, sizeof s->t[i]);
        s->t[i].flags = ti->uFlags; s->t[i].hwnd = ti->hwnd; s->t[i].id = ti->uId; s->t[i].rect = ti->rect; s->t[i].inst = ti->hinst;
        s->t[i].lp = ti->cbSize >= 48 ? ti->lParam : 0;
        tt_settext(s, i, ti->lpszText, msg == TTM_ADDTOOLA, ti->hinst);
        SYS(NtTimer, 0, h, 1, 100, 0);
        return TRUE;
    }
    case TTM_DELTOOLW: case TTM_DELTOOLA: {
        const TOOLINFOW_ *ti = (const TOOLINFOW_ *)lp;
        int i = ti ? tt_find(s, ti->hwnd, ti->uId) : -1;
        if (i < 0) return 0;
        proc_free(s->t[i].text);
        memmove(&s->t[i], &s->t[i + 1], (size_t)(s->n - i - 1) * sizeof s->t[0]);
        s->n--;
        if (s->cur == i) tt_hide(h, s);
        return 0;
    }
    case TTM_NEWTOOLRECTW: case TTM_NEWTOOLRECTA: {
        const TOOLINFOW_ *ti = (const TOOLINFOW_ *)lp;
        int i = ti ? tt_find(s, ti->hwnd, ti->uId) : -1;
        if (i >= 0) s->t[i].rect = ti->rect;
        return 0;
    }
    case TTM_UPDATETIPTEXTW: case TTM_UPDATETIPTEXTA: case TTM_SETTOOLINFOW: case TTM_SETTOOLINFOA: {
        const TOOLINFOW_ *ti = (const TOOLINFOW_ *)lp;
        int i = ti ? tt_find(s, ti->hwnd, ti->uId) : -1;
        if (i >= 0) tt_settext(s, i, ti->lpszText, msg == TTM_UPDATETIPTEXTA || msg == TTM_SETTOOLINFOA, ti->hinst);
        if (i >= 0 && s->shown && s->cur == i) { POINT p; SYS(NtCursor, 1, 0, &p); tt_show(h, s, i, p); }
        return 0;
    }
    case TTM_GETTOOLCOUNT: return s->n;
    case TTM_ACTIVATE: s->active = wp != 0; if (!s->active) tt_hide(h, s); return 0;
    case TTM_POP: tt_hide(h, s); return 0;
    case TTM_POPUP: { POINT p; SYS(NtCursor, 1, 0, &p); int i = tt_hit(s, p); if (i >= 0) tt_show(h, s, i, p); return 0; }
    case TTM_SETMAXTIPWIDTH: { int o = s->maxw; s->maxw = (int)lp; return o; }
    case TTM_GETMAXTIPWIDTH: return s->maxw;
    case TTM_TRACKACTIVATE: {
        const TOOLINFOW_ *ti = (const TOOLINFOW_ *)lp;
        int i = ti ? tt_find(s, ti->hwnd, ti->uId) : -1;
        s->track = wp != 0;
        if (!wp) tt_hide(h, s);
        else if (i >= 0) { POINT p; SYS(NtCursor, 1, 0, &p); p.y -= 22; tt_show(h, s, i, p); }
        return 0;
    }
    case TTM_TRACKPOSITION: if (s->shown) cc_setpos(h, (short)(lp & 0xFFFF), (short)(lp >> 16), 0, 0, 1 | 4 | 0x10); return 0;
    case TTM_RELAYEVENT: case TTM_SETDELAYTIME: case TTM_SETTIPBKCOLOR: case TTM_SETTIPTEXTCOLOR: case TTM_SETMARGIN:
    case TTM_SETTITLEA: case TTM_SETTITLEW: case TTM_UPDATE: case TTM_ADJUSTRECT: return 0;
    case TTM_GETTEXTW: case TTM_GETTEXTA: {
        const TOOLINFOW_ *ti = (const TOOLINFOW_ *)lp;
        int i = ti ? tt_find(s, ti->hwnd, ti->uId) : -1;
        if (i < 0 || !ti->lpszText) return 0;
        wchar t[512]; tt_text(h, s, i, t, 512);
        cc_wstr_to(t, msg == TTM_GETTEXTA, ti->lpszText, wp ? (int)wp : 80);
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== SysTabControl32 ================================================================== */
enum { TCM_GETIMAGELIST = 0x1302, TCM_SETIMAGELIST, TCM_GETITEMCOUNT, TCM_GETITEMA, TCM_SETITEMA, TCM_INSERTITEMA, TCM_DELETEITEM,
       TCM_DELETEALLITEMS, TCM_GETITEMRECT, TCM_GETCURSEL, TCM_SETCURSEL, TCM_HITTEST, TCM_SETITEMEXTRA, TCM_ADJUSTRECT = 0x1328,
       TCM_SETITEMSIZE, TCM_REMOVEIMAGE, TCM_SETPADDING, TCM_GETROWCOUNT, TCM_GETTOOLTIPS, TCM_SETTOOLTIPS, TCM_GETCURFOCUS,
       TCM_SETCURFOCUS, TCM_SETMINTABWIDTH, TCM_DESELECTALL, TCM_HIGHLIGHTITEM, TCM_SETEXTENDEDSTYLE, TCM_GETEXTENDEDSTYLE,
       TCM_GETITEMW = 0x133C, TCM_SETITEMW, TCM_INSERTITEMW };
#define TCIF_TEXT 1
#define TCIF_IMAGE 2
#define TCIF_PARAM 8
#define TCN_SELCHANGE (-551)
#define TCN_SELCHANGING (-552)
typedef struct { UINT mask; DWORD dwState, dwStateMask; void *pszText; int cchTextMax, iImage; LPARAM lParam; } TCITEMW_;
#define TAB_MAX 32
typedef struct { struct { wchar *text; int image; LPARAM lp; int x, w; } t[TAB_MAX]; int n, cur, hot, focused; HIMAGELIST il; } tab_t;
#define TAB_H 34
static void tab_layout(HWND h, tab_t *t)
{
    HDC dc = GetDC(h);
    int x = 4;
    for (int i = 0; i < t->n; i++) {
        int w = cc_text_w(dc, t->t[i].text ? t->t[i].text : (const wchar *)L"", wlen(t->t[i].text)) + 28;
        if (t->il && t->t[i].image >= 0) { int cx = 16; ImageList_GetIconSize(t->il, &cx, NULL); w += cx + 6; }
        t->t[i].x = x; t->t[i].w = w;
        x += w + 2;
    }
    ReleaseDC(h, dc);
}
static void tab_paint(HWND h, tab_t *t, wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    int W = wi->client_cx, H = wi->client_cy, fh = pd_widths(dc)[95];
    ctl_fill(h, dc, 0x0138, 0, 0, W, H);
    pd_round(dc, PD_FILL_ROUND, 0, TAB_H - 1, W, H, 6, TH_CTRL_BORDER);
    pd_round(dc, PD_FILL_ROUND, 1, TAB_H, W - 1, H - 1, 5, 0xFFFFFF);
    for (int i = 0; i < t->n; i++) {
        int x = t->t[i].x, w = t->t[i].w, sel = i == t->cur;
        if (sel) {
            pd_round(dc, PD_FILL_ROUND, x, 2, x + w, TAB_H + 6, 6, TH_CTRL_BORDER);
            pd_round(dc, PD_FILL_ROUND, x + 1, 3, x + w - 1, TAB_H + 6, 5, 0xFFFFFF);
            pd_fill(dc, x + 1, TAB_H - 1, x + w - 1, TAB_H + 2, 0xFFFFFF);
            pd_round(dc, PD_FILL_ROUND, x + w / 2 - 8, TAB_H - 4, x + w / 2 + 8, TAB_H - 1, 1, TH_ACCENT);
        } else if (i == t->hot) pd_round(dc, PD_FILL_ROUND, x + 2, 5, x + w - 2, TAB_H - 4, 5, 0xEDE6DF);
        int tx = x + 14;
        if (t->il && t->t[i].image >= 0) { int cx = 16, cy = 16; ImageList_GetIconSize(t->il, &cx, &cy); ImageList_Draw(t->il, t->t[i].image, dc, tx, (TAB_H - cy) / 2, 1); tx += cx + 6; }
        if (t->t[i].text) pd_text(dc, tx, (TAB_H - fh) / 2 - 1, sel ? TH_CTRL_TEXT : 0x5A4A3E, t->t[i].text, wlen(t->t[i].text));
        if (sel && t->focused) pd_round(dc, PD_FRAME_ROUND, x + 3, 5, x + w - 3, TAB_H - 5, 4, TH_ACCENT);
    }
    EndPaint(h, &ps);
}
static int tab_select(HWND h, tab_t *t, int i, int notify)
{
    if (i < 0 || i >= t->n || i == t->cur) return t->cur;
    NMHDR nm;
    if (notify && cc_notify(h, TCN_SELCHANGING, &nm)) return t->cur;
    int old = t->cur;
    t->cur = i;
    cc_inval(h);
    if (notify) cc_notify(h, TCN_SELCHANGE, &nm);
    return old;
}
static void tab_set(tab_t *t, int i, const TCITEMW_ *it, int ansi)
{
    if (it->mask & TCIF_TEXT) {
        proc_free(t->t[i].text);
        t->t[i].text = it->pszText ? (ansi ? a2w_dup((const char *)it->pszText) : cc_wdup((const wchar *)it->pszText)) : NULL;
    }
    if (it->mask & TCIF_IMAGE) t->t[i].image = it->iImage;
    if (it->mask & TCIF_PARAM) t->t[i].lp = it->lParam;
}
static LRESULT WINAPI TabProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    tab_t *t = ctl_state(h, sizeof(tab_t));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    switch (msg) {
    case WM_CREATE: t->cur = -1; t->hot = -1; return 0;
    case WM_NCDESTROY: for (int i = 0; i < t->n; i++) proc_free(t->t[i].text); t->n = 0; return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: tab_paint(h, t, &wi); return 0;
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); tab_layout(h, t); cc_inval(h); return 0;
    case WM_LBUTTONDOWN: {
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
        if (y >= TAB_H) return 0;
        for (int i = 0; i < t->n; i++) if (x >= t->t[i].x && x < t->t[i].x + t->t[i].w) {
            if (wi.style & WS_TABSTOP) SetFocus(h);
            tab_select(h, t, i, 1);
            NMHDR nm; cc_notify(h, NM_CLICK, &nm);
            break;
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16), hot = -1;
        if (y >= 0 && y < TAB_H) for (int i = 0; i < t->n; i++) if (x >= t->t[i].x && x < t->t[i].x + t->t[i].w) hot = i;
        if (hot != t->hot) { t->hot = hot; InvalidateRect(h, NULL, FALSE); }
        return 0;
    }
    case WM_MOUSELEAVE: if (t->hot >= 0) { t->hot = -1; InvalidateRect(h, NULL, FALSE); } return 0;
    case WM_KEYDOWN:
        if (wp == VK_LEFT && t->cur > 0) tab_select(h, t, t->cur - 1, 1);
        else if (wp == VK_RIGHT && t->cur < t->n - 1) tab_select(h, t, t->cur + 1, 1);
        return 0;
    case WM_SETFOCUS: t->focused = 1; cc_inval(h); return 0;
    case WM_KILLFOCUS: t->focused = 0; cc_inval(h); return 0;
    case WM_GETDLGCODE: return 0x1;
    case TCM_INSERTITEMW: case TCM_INSERTITEMA: {
        const TCITEMW_ *it = (const TCITEMW_ *)lp;
        if (!it || t->n >= TAB_MAX) return -1;
        int i = (int)wp;
        if (i < 0 || i > t->n) i = t->n;
        memmove(&t->t[i + 1], &t->t[i], (size_t)(t->n - i) * sizeof t->t[0]);
        memset(&t->t[i], 0, sizeof t->t[0]);
        t->t[i].image = -1;
        t->n++;
        tab_set(t, i, it, msg == TCM_INSERTITEMA);
        if (t->cur < 0) t->cur = 0; else if (t->cur >= i && t->n > 1) t->cur++;
        tab_layout(h, t);
        cc_inval(h);
        return i;
    }
    case TCM_SETITEMW: case TCM_SETITEMA:
        if ((int)wp < 0 || (int)wp >= t->n || !lp) return FALSE;
        tab_set(t, (int)wp, (const TCITEMW_ *)lp, msg == TCM_SETITEMA);
        tab_layout(h, t); cc_inval(h);
        return TRUE;
    case TCM_GETITEMW: case TCM_GETITEMA: {
        TCITEMW_ *it = (TCITEMW_ *)lp;
        if ((int)wp < 0 || (int)wp >= t->n || !it) return FALSE;
        if (it->mask & TCIF_TEXT) cc_wstr_to(t->t[wp].text ? t->t[wp].text : (const wchar *)L"", msg == TCM_GETITEMA, it->pszText, it->cchTextMax);
        if (it->mask & TCIF_IMAGE) it->iImage = t->t[wp].image;
        if (it->mask & TCIF_PARAM) it->lParam = t->t[wp].lp;
        return TRUE;
    }
    case TCM_DELETEITEM:
        if ((int)wp < 0 || (int)wp >= t->n) return FALSE;
        proc_free(t->t[wp].text);
        memmove(&t->t[wp], &t->t[wp + 1], (size_t)(t->n - (int)wp - 1) * sizeof t->t[0]);
        t->n--;
        if (t->cur >= t->n) t->cur = t->n - 1;
        tab_layout(h, t); cc_inval(h);
        return TRUE;
    case TCM_DELETEALLITEMS: for (int i = 0; i < t->n; i++) proc_free(t->t[i].text); t->n = 0; t->cur = -1; cc_inval(h); return TRUE;
    case TCM_GETITEMCOUNT: return t->n;
    case TCM_GETCURSEL: return t->cur;
    case TCM_SETCURSEL: return tab_select(h, t, (int)wp, 0);
    case TCM_GETCURFOCUS: return t->cur;
    case TCM_SETCURFOCUS: tab_select(h, t, (int)wp, 1); return 0;
    case TCM_GETITEMRECT:
        if ((int)wp < 0 || (int)wp >= t->n || !lp) return FALSE;
        ((RECT *)lp)->left = t->t[wp].x; ((RECT *)lp)->right = t->t[wp].x + t->t[wp].w; ((RECT *)lp)->top = 2; ((RECT *)lp)->bottom = TAB_H;
        return TRUE;
    case TCM_HITTEST: {
        struct { POINT pt; UINT flags; } *ht = (void *)lp;
        if (!ht) return -1;
        for (int i = 0; i < t->n; i++) if (ht->pt.y >= 0 && ht->pt.y < TAB_H && ht->pt.x >= t->t[i].x && ht->pt.x < t->t[i].x + t->t[i].w) { ht->flags = 6; return i; }
        ht->flags = 1;
        return -1;
    }
    case TCM_ADJUSTRECT: {
        RECT *r = (RECT *)lp;
        if (!r) return 0;
        if (wp) { r->top -= TAB_H + 4; r->left -= 4; r->right += 4; r->bottom += 4; }
        else { r->top += TAB_H + 4; r->left += 4; r->right -= 4; r->bottom -= 4; }
        return 0;
    }
    case TCM_SETIMAGELIST: { HIMAGELIST o = t->il; t->il = (HIMAGELIST)lp; tab_layout(h, t); cc_inval(h); return (LRESULT)o; }
    case TCM_GETIMAGELIST: return (LRESULT)t->il;
    case TCM_GETROWCOUNT: return 1;
    case TCM_SETITEMSIZE: case TCM_SETPADDING: case TCM_SETMINTABWIDTH: case TCM_SETITEMEXTRA: case TCM_DESELECTALL:
    case TCM_HIGHLIGHTITEM: case TCM_SETEXTENDEDSTYLE: case TCM_GETEXTENDEDSTYLE: case TCM_GETTOOLTIPS: case TCM_SETTOOLTIPS: return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== registration and exports ============================================================== */
PAINTABLE(TooltipProc)
PAINTABLE(StatusProc)
PAINTABLE(ProgressProc)
PAINTABLE(TrackbarProc)
PAINTABLE(TabProc)
PAINTABLE(UpDownProc)
void comctl32_register_classes(void)
{
    cc_register((const wchar *)L"msctls_progress32", ProgressProc_, 0, 32512);
    cc_register((const wchar *)L"msctls_trackbar32", TrackbarProc_, 0, 32512);
    cc_register((const wchar *)L"msctls_updown32", UpDownProc_, 0, 32512);
    cc_register((const wchar *)L"msctls_statusbar32", StatusProc_, CS_DBLCLKS, 32512);
    cc_register((const wchar *)L"tooltips_class32", TooltipProc_, 0, 32512);
    cc_register((const wchar *)L"SysTabControl32", TabProc_, CS_DBLCLKS, 32512);
    cc_listview_register();
    cc_treeview_register();
    cc_bars_register();
    cc_dates_register();
}

static int WINAPI LoadIconMetric(HINSTANCE inst, const wchar *name, int metric, HICON *out)
{
    typedef HICON (WINAPI *li_fn)(HINSTANCE, const wchar *);
    li_fn li = (li_fn)user_fn("LoadIconW");
    (void)metric;
    if (!out || !li) return (int)0x80070057;
    *out = li(inst, name);
    return *out ? 0 : (int)0x80004005;
}
static int WINAPI LoadIconWithScaleDown(HINSTANCE inst, const wchar *name, int cx, int cy, HICON *out) { (void)cx; (void)cy; return LoadIconMetric(inst, name, 0, out); }
static void *WINAPI GetEffectiveClientRect(HWND h, RECT *r, const int *info) { (void)info; GetClientRect(h, r); return NULL; }
static BOOL WINAPI FlatSB_SetScrollInfo_(HWND h, int bar, const void *si, BOOL redraw) { return SetScrollInfo(h, bar, si, redraw); }
static BOOL WINAPI InitializeFlatSB(HWND h) { (void)h; return TRUE; }

extern int WINAPI TaskDialogIndirect(const void *cfg, int *button, int *radio, BOOL *verify);
extern int WINAPI TaskDialog(HWND owner, HINSTANCE inst, const wchar *title, const wchar *main, const wchar *content, DWORD buttons, const wchar *icon, int *button);
#define E(n) { #n, (void *)n }
static const export_t comctl32_exports[] = {
    E(CreateStatusWindowA), E(CreateStatusWindowW), E(CreateUpDownControl), E(DefSubclassProc), E(DllGetVersion),
    E(DrawStatusTextW), { "DrawStatusText", (void *)DrawStatusTextW }, E(GetEffectiveClientRect), E(GetWindowSubclass),
    E(ImageList_Copy), E(ImageList_BeginDrag), E(ImageList_EndDrag), E(ImageList_DragMove), E(ImageList_DragEnter), E(ImageList_DragLeave), E(ImageList_DragShowNolock), E(ImageList_SetDragCursorImage), E(ImageList_GetDragImage),
    E(ImageList_Add), E(ImageList_AddMasked), E(ImageList_Create), E(ImageList_Destroy), E(ImageList_Draw), E(ImageList_DrawEx),
    E(ImageList_DrawIndirect), E(ImageList_Duplicate), E(ImageList_GetBkColor), E(ImageList_GetIcon), E(ImageList_GetIconSize),
    E(ImageList_GetImageCount), E(ImageList_GetImageInfo), E(ImageList_LoadImageA), E(ImageList_LoadImageW),
    { "ImageList_LoadImage", (void *)ImageList_LoadImageA }, E(ImageList_Remove), E(ImageList_Replace), E(ImageList_ReplaceIcon),
    E(ImageList_SetBkColor), E(ImageList_SetIconSize), E(ImageList_SetImageCount), E(InitCommonControls), E(InitCommonControlsEx),
    E(InitializeFlatSB), { "FlatSB_SetScrollInfo", (void *)FlatSB_SetScrollInfo_ },
    E(LoadIconMetric), E(LoadIconWithScaleDown), E(RemoveWindowSubclass), E(SetWindowSubclass), E(TaskDialog), E(TaskDialogIndirect),
    E(_TrackMouseEvent),
    { NULL, NULL }
};
USER_DLL(comctl32, "comctl32.dll", comctl32_exports);
