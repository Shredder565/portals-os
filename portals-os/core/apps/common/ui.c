/*
 * ui.c - the drawing layer, theme and helpers of the Portals shell programs
 * (see ui.h). Shapes are drawn by us into the back buffer with exact-distance
 * anti-aliasing; only text goes through GDI.
 */
#include "ui.h"
#include <stdarg.h>
#include <shellapi.h>

Theme T;

/* ---- the back buffer ------------------------------------------------------ */
int cv_size(Canvas *c, int w, int h)
{
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (c->dc && c->w == w && c->h == h) return 0;
    cv_free(c);
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;       /* top-down */
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    c->dc = CreateCompatibleDC(NULL);
    c->bmp = CreateDIBSection(c->dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!c->dc || !c->bmp || !bits) { cv_free(c); return 0; }
    c->old = SelectObject(c->dc, c->bmp);
    c->px = bits; c->w = w; c->h = h;
    SetBkMode(c->dc, TRANSPARENT);
    cv_unclip(c);
    return 1;
}

void cv_free(Canvas *c)
{
    if (c->dc) { if (c->old) SelectObject(c->dc, c->old); DeleteDC(c->dc); }
    if (c->bmp) DeleteObject(c->bmp);
    ZeroMemory(c, sizeof *c);
}

void cv_clip(Canvas *c, int x, int y, int w, int h)
{
    RECT r = { x < 0 ? 0 : x, y < 0 ? 0 : y, x + w > c->w ? c->w : x + w, y + h > c->h ? c->h : y + h };
    if (r.right < r.left) r.right = r.left;
    if (r.bottom < r.top) r.bottom = r.top;
    c->clip = r;
    HRGN rg = CreateRectRgn(r.left, r.top, r.right, r.bottom);
    SelectClipRgn(c->dc, rg);
    DeleteObject(rg);
}
void cv_unclip(Canvas *c)
{
    c->clip.left = c->clip.top = 0; c->clip.right = c->w; c->clip.bottom = c->h;
    if (c->dc) SelectClipRgn(c->dc, NULL);
}
void cv_show(Canvas *c, HDC dst, int x, int y) { if (c->dc) BitBlt(dst, x, y, c->w, c->h, c->dc, 0, 0, SRCCOPY); }
/* The whole canvas to the window's client area, but not over its visible child windows (the EDIT
 * controls): the area is cut into the rectangles around them. */
typedef struct { HWND parent; RECT r[8]; int n; } KidList;
static BOOL CALLBACK kid_cb(HWND k, LPARAM lp)
{
    KidList *kl = (KidList *)lp;
    if (GetParent(k) != kl->parent || !IsWindowVisible(k) || kl->n >= 8) return TRUE;
    RECT r;
    GetWindowRect(k, &r);
    MapWindowPoints(NULL, kl->parent, (POINT *)&r, 2);
    kl->r[kl->n++] = r;
    return TRUE;
}
void cv_show_wnd(Canvas *c, HDC dst, HWND h)
{
    if (!c->dc) return;
    KidList kl;
    kl.parent = h; kl.n = 0;
    EnumChildWindows(h, kid_cb, (LPARAM)&kl);
    RECT a[40], b[40];
    int na = 1;
    SetRect(&a[0], 0, 0, c->w, c->h);
    for (int k = 0; k < kl.n; k++) {
        RECT *x = &kl.r[k];
        int nb = 0;
        for (int i = 0; i < na && nb <= 36; i++) {
            RECT *r = &a[i], in;
            if (!IntersectRect(&in, r, x)) { b[nb++] = *r; continue; }
            if (in.top > r->top) SetRect(&b[nb++], r->left, r->top, r->right, in.top);
            if (in.bottom < r->bottom) SetRect(&b[nb++], r->left, in.bottom, r->right, r->bottom);
            if (in.left > r->left) SetRect(&b[nb++], r->left, in.top, in.left, in.bottom);
            if (in.right < r->right) SetRect(&b[nb++], in.right, in.top, r->right, in.bottom);
        }
        CopyMemory(a, b, sizeof(RECT) * (SIZE_T)nb);
        na = nb;
    }
    for (int i = 0; i < na; i++) BitBlt(dst, a[i].left, a[i].top, a[i].right - a[i].left, a[i].bottom - a[i].top, c->dc, a[i].left, a[i].top, SRCCOPY);
}

u32 mix(u32 a, u32 b, int t)
{
    if (t <= 0) return a;
    if (t >= 255) return b;
    u32 r = ((((b >> 16) & 0xFF) * (u32)t + ((a >> 16) & 0xFF) * (u32)(255 - t)) / 255) << 16;
    u32 g = ((((b >> 8) & 0xFF) * (u32)t + ((a >> 8) & 0xFF) * (u32)(255 - t)) / 255) << 8;
    u32 bl = ((b & 0xFF) * (u32)t + (a & 0xFF) * (u32)(255 - t)) / 255;
    return r | g | bl;
}
static inline void put(Canvas *c, int x, int y, u32 col, int a)
{
    u32 *p = &c->px[y * c->w + x];
    *p = a >= 255 ? col : mix(*p, col, a);
}
static int clipbox(Canvas *c, int *x0, int *y0, int *x1, int *y1)
{
    if (!c->px) return 0;
    if (*x0 < c->clip.left) *x0 = c->clip.left;
    if (*y0 < c->clip.top) *y0 = c->clip.top;
    if (*x1 > c->clip.right) *x1 = c->clip.right;
    if (*y1 > c->clip.bottom) *y1 = c->clip.bottom;
    return *x0 < *x1 && *y0 < *y1;
}

void cv_fill(Canvas *c, int x, int y, int w, int h, u32 col)
{
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (!clipbox(c, &x0, &y0, &x1, &y1)) return;
    for (int yy = y0; yy < y1; yy++) { u32 *p = &c->px[yy * c->w + x0]; for (int i = x1 - x0; i > 0; i--) *p++ = col; }
}
void cv_fill_a(Canvas *c, int x, int y, int w, int h, u32 col, int a)
{
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (a >= 255) { cv_fill(c, x, y, w, h, col); return; }
    if (a <= 0 || !clipbox(c, &x0, &y0, &x1, &y1)) return;
    for (int yy = y0; yy < y1; yy++) { u32 *p = &c->px[yy * c->w + x0]; for (int i = x1 - x0; i > 0; i--, p++) *p = mix(*p, col, a); }
}
void cv_vgrad(Canvas *c, int x, int y, int w, int h, u32 top, u32 bottom)
{
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (!clipbox(c, &x0, &y0, &x1, &y1)) return;
    for (int yy = y0; yy < y1; yy++) {
        u32 col = mix(top, bottom, h > 1 ? (yy - y) * 255 / (h - 1) : 0);
        u32 *p = &c->px[yy * c->w + x0];
        for (int i = x1 - x0; i > 0; i--) *p++ = col;
    }
}

static inline float fabs_(float v) { return v < 0 ? -v : v; }
static inline float sqrt_(float v) { return __builtin_sqrtf(v); }
static inline int cov(float d) { float v = 0.5f - d; return v <= 0 ? 0 : v >= 1 ? 255 : (int)(v * 255); }
/* distance from (px, py) to the rounded rectangle centred at (cx, cy), half sizes hw, hh, radius r (< 0 inside) */
static inline float sd_round(float px, float py, float cx, float cy, float hw, float hh, float r)
{
    float qx = fabs_(px - cx) - (hw - r), qy = fabs_(py - cy) - (hh - r);
    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    float in = qx > qy ? qx : qy;
    return sqrt_(ox * ox + oy * oy) + (in < 0 ? in : 0) - r;
}

void cv_round(Canvas *c, float x, float y, float w, float h, float r, u32 col, int a)
{
    if (w <= 0 || h <= 0 || a <= 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r < 0) r = 0;
    int x0 = (int)x - 1, y0 = (int)y - 1, x1 = (int)(x + w) + 2, y1 = (int)(y + h) + 2;
    if (!clipbox(c, &x0, &y0, &x1, &y1)) return;
    float cx = x + w / 2, cy = y + h / 2, hw = w / 2, hh = h / 2;
    int ix0 = (int)(x + r) + 1, ix1 = (int)(x + w - r) - 1;
    for (int yy = y0; yy < y1; yy++) {
        for (int xx = x0; xx < x1; xx++) {
            if (yy > (int)y + 1 && yy < (int)(y + h) - 2 && xx >= ix0 && xx < ix1) {          /* the middle: solid */
                int n = (ix1 < x1 ? ix1 : x1) - xx;
                u32 *p = &c->px[yy * c->w + xx];
                if (a >= 255) for (int i = 0; i < n; i++) p[i] = col; else for (int i = 0; i < n; i++) p[i] = mix(p[i], col, a);
                xx += n - 1;
                continue;
            }
            int cv = cov(sd_round(xx + 0.5f, yy + 0.5f, cx, cy, hw, hh, r));
            if (cv) put(c, xx, yy, col, cv * a / 255);
        }
    }
}

void cv_round_line(Canvas *c, float x, float y, float w, float h, float r, float th, u32 col, int a)
{
    if (w <= 0 || h <= 0 || a <= 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    int x0 = (int)x - 1, y0 = (int)y - 1, x1 = (int)(x + w) + 2, y1 = (int)(y + h) + 2;
    if (!clipbox(c, &x0, &y0, &x1, &y1)) return;
    float cx = x + w / 2, cy = y + h / 2, hw = w / 2, hh = h / 2;
    int in = (int)(th + r) + 2;
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++) {
            if (yy >= (int)y + in && yy < (int)(y + h) - in && xx >= (int)x + in && xx < (int)(x + w) - in) { xx = (int)(x + w) - in - 1; continue; }
            float d = sd_round(xx + 0.5f, yy + 0.5f, cx, cy, hw, hh, r);
            int cv = cov(fabs_(d + th / 2) - th / 2);
            if (cv) put(c, xx, yy, col, cv * a / 255);
        }
}

void cv_circle(Canvas *c, float cx, float cy, float r, u32 col, int a)
{
    int x0 = (int)(cx - r) - 1, y0 = (int)(cy - r) - 1, x1 = (int)(cx + r) + 2, y1 = (int)(cy + r) + 2;
    if (a <= 0 || !clipbox(c, &x0, &y0, &x1, &y1)) return;
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++) {
            float dx = xx + 0.5f - cx, dy = yy + 0.5f - cy;
            int cv = cov(sqrt_(dx * dx + dy * dy) - r);
            if (cv) put(c, xx, yy, col, cv * a / 255);
        }
}
void cv_ring(Canvas *c, float cx, float cy, float r, float th, u32 col, int a) { cv_arc(c, cx, cy, r, th, 0, 360, col, a); }

/* a fast atan2 in degrees, clockwise from 12 o'clock, 0..360 (good to about 0.1 degree) */
static float angle_of(float dx, float dy)
{
    float ax = fabs_(dx), ay = fabs_(dy), t, an;
    if (ax < 1e-6f && ay < 1e-6f) return 0;
    t = ax < ay ? ax / ay : ay / ax;
    float s = t * t;
    an = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * t + t;     /* radians, 0..pi/4 */
    an *= 57.29578f;
    if (ax > ay) an = 90 - an;                 /* angle from the vertical axis */
    /* an: 0 at straight up/down, 90 at left/right */
    if (dx >= 0 && dy < 0) return an;          /* up-right */
    if (dx >= 0) return 180 - an;              /* down-right */
    if (dy >= 0) return 180 + an;              /* down-left */
    return 360 - an;
}
void cv_arc(Canvas *c, float cx, float cy, float r, float th, float a0, float a1, u32 col, int a)
{
    float ro = r + th / 2;
    int x0 = (int)(cx - ro) - 1, y0 = (int)(cy - ro) - 1, x1 = (int)(cx + ro) + 2, y1 = (int)(cy + ro) + 2;
    if (a <= 0 || !clipbox(c, &x0, &y0, &x1, &y1)) return;
    int full = a1 - a0 >= 359.9f;
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++) {
            float dx = xx + 0.5f - cx, dy = yy + 0.5f - cy;
            int cv = cov(fabs_(sqrt_(dx * dx + dy * dy) - r) - th / 2);
            if (!cv) continue;
            if (!full) {
                float an = angle_of(dx, dy);
                if (an < a0) an += 360;
                if (an > a1) { if (an - 360 >= a0 && an - 360 <= a1) {} else continue; }
            }
            put(c, xx, yy, col, cv * a / 255);
        }
}

void cv_line(Canvas *c, float ax, float ay, float bx, float by, float th, u32 col, int a)
{
    float h = th / 2;
    float minx = ax < bx ? ax : bx, maxx = ax > bx ? ax : bx, miny = ay < by ? ay : by, maxy = ay > by ? ay : by;
    int x0 = (int)(minx - h) - 1, y0 = (int)(miny - h) - 1, x1 = (int)(maxx + h) + 2, y1 = (int)(maxy + h) + 2;
    if (a <= 0 || !clipbox(c, &x0, &y0, &x1, &y1)) return;
    float vx = bx - ax, vy = by - ay, len2 = vx * vx + vy * vy;
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++) {
            float px = xx + 0.5f - ax, py = yy + 0.5f - ay;
            float t = len2 > 0 ? (px * vx + py * vy) / len2 : 0;
            t = t < 0 ? 0 : t > 1 ? 1 : t;
            float dx = px - t * vx, dy = py - t * vy;
            int cv = cov(sqrt_(dx * dx + dy * dy) - h);
            if (cv) put(c, xx, yy, col, cv * a / 255);
        }
}

void cv_tri(Canvas *c, float ax, float ay, float bx, float by, float cx, float cy, u32 col, int a)
{
    float minx = ax < bx ? (ax < cx ? ax : cx) : (bx < cx ? bx : cx), maxx = ax > bx ? (ax > cx ? ax : cx) : (bx > cx ? bx : cx);
    float miny = ay < by ? (ay < cy ? ay : cy) : (by < cy ? by : cy), maxy = ay > by ? (ay > cy ? ay : cy) : (by > cy ? by : cy);
    int x0 = (int)minx - 1, y0 = (int)miny - 1, x1 = (int)maxx + 2, y1 = (int)maxy + 2;
    if (a <= 0 || !clipbox(c, &x0, &y0, &x1, &y1)) return;
    float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (area < 0) { float t = bx; bx = cx; cx = t; t = by; by = cy; cy = t; }
    float ex[3] = { bx - ax, cx - bx, ax - cx }, ey[3] = { by - ay, cy - by, ay - cy }, ox[3] = { ax, bx, cx }, oy[3] = { ay, by, cy }, il[3];
    for (int i = 0; i < 3; i++) { float l = sqrt_(ex[i] * ex[i] + ey[i] * ey[i]); il[i] = l > 0 ? 1 / l : 0; }
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++) {
            float px = xx + 0.5f, py = yy + 0.5f, d = 1e9f;
            for (int i = 0; i < 3; i++) {
                float e = (ex[i] * (py - oy[i]) - ey[i] * (px - ox[i])) * il[i];     /* > 0 inside */
                if (e < d) d = e;
            }
            int cv = cov(-d);
            if (cv) put(c, xx, yy, col, cv * a / 255);
        }
}

/* ---- text ------------------------------------------------------------------ */
static COLORREF cref(u32 p) { return RGB((p >> 16) & 0xFF, (p >> 8) & 0xFF, p & 0xFF); }
void cv_text(Canvas *c, HFONT f, int x, int y, const WCHAR *t, u32 col)
{
    if (!c->dc || !t) return;
    HGDIOBJ o = SelectObject(c->dc, f);
    SetTextColor(c->dc, cref(col));
    TextOutW(c->dc, x, y, t, lstrlenW(t));
    SelectObject(c->dc, o);
}
void cv_text_in(Canvas *c, HFONT f, int x, int y, int w, int h, const WCHAR *t, u32 col, UINT dt)
{
    if (!c->dc || !t) return;
    RECT r = { x, y, x + w, y + h };
    HGDIOBJ o = SelectObject(c->dc, f);
    SetTextColor(c->dc, cref(col));
    DrawTextW(c->dc, t, -1, &r, dt | DT_NOPREFIX);
    SelectObject(c->dc, o);
}
int cv_text_w(Canvas *c, HFONT f, const WCHAR *t)
{
    SIZE s = { 0, 0 };
    HDC dc = c && c->dc ? c->dc : GetDC(NULL);
    HGDIOBJ o = SelectObject(dc, f);
    GetTextExtentPoint32W(dc, t, lstrlenW(t), &s);
    SelectObject(dc, o);
    if (!(c && c->dc)) ReleaseDC(NULL, dc);
    return s.cx;
}

static struct { int px, bold, mono; HFONT f; } fonts[24];
static HFONT font_get(int px, int bold, int mono)
{
    for (int i = 0; i < 24; i++) if (fonts[i].f && fonts[i].px == px && fonts[i].bold == bold && fonts[i].mono == mono) return fonts[i].f;
    HFONT f = CreateFontW(-px, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY,
                          mono ? FIXED_PITCH : DEFAULT_PITCH, mono ? L"Cascadia Mono" : L"Segoe UI");
    for (int i = 0; i < 24; i++) if (!fonts[i].f) { fonts[i].px = px; fonts[i].bold = bold; fonts[i].mono = mono; fonts[i].f = f; break; }
    return f;
}
HFONT ui_font(int px, int bold) { return font_get(px, bold, 0); }
HFONT ui_mono(int px) { return font_get(px, 0, 1); }

/* ---- registry, theme --------------------------------------------------------- */
int reg_get_dw(HKEY root, const WCHAR *key, const WCHAR *name, DWORD *v)
{
    HKEY k;
    if (RegOpenKeyExW(root, key, 0, KEY_QUERY_VALUE, &k)) return 0;
    DWORD type = 0, cb = 4, d = 0;
    LONG e = RegQueryValueExW(k, name, NULL, &type, (BYTE *)&d, &cb);
    RegCloseKey(k);
    if (e || type != REG_DWORD) return 0;
    *v = d;
    return 1;
}
void reg_set_dw(HKEY root, const WCHAR *key, const WCHAR *name, DWORD v)
{
    HKEY k;
    if (RegCreateKeyExW(root, key, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL)) return;
    RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE *)&v, 4);
    RegCloseKey(k);
}
int reg_get_sz(HKEY root, const WCHAR *key, const WCHAR *name, WCHAR *out, int cch)
{
    HKEY k;
    out[0] = 0;
    if (RegOpenKeyExW(root, key, 0, KEY_QUERY_VALUE, &k)) return 0;
    DWORD type = 0, cb = (DWORD)(cch - 1) * 2;
    LONG e = RegQueryValueExW(k, name, NULL, &type, (BYTE *)out, &cb);
    RegCloseKey(k);
    if (e || (type != REG_SZ && type != REG_EXPAND_SZ)) { out[0] = 0; return 0; }
    out[cb / 2] = 0;
    return 1;
}
void reg_set_sz(HKEY root, const WCHAR *key, const WCHAR *name, const WCHAR *v)
{
    HKEY k;
    if (RegCreateKeyExW(root, key, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL)) return;
    RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)v, (DWORD)(lstrlenW(v) + 1) * 2);
    RegCloseKey(k);
}

void theme_load(void)
{
    DWORD v;
    T.dark = 1;
    T.accent = 0xE8731A;
    if (reg_get_dw(HKEY_CURRENT_USER, THEME_KEY, L"Dark", &v)) T.dark = v != 0;
    if (reg_get_dw(HKEY_CURRENT_USER, THEME_KEY, L"Accent", &v)) T.accent = v & 0xFFFFFF;
    WCHAR fmt[40];
    T.clock24 = 1; T.datefmt = 0;
    if (reg_get_sz(HKEY_CURRENT_USER, INTL_KEY, L"iTime", fmt, 40)) T.clock24 = fmt[0] != L'0';
    if (reg_get_sz(HKEY_CURRENT_USER, INTL_KEY, L"sShortDate", fmt, 40)) T.datefmt = fmt[0] == L'd' ? 1 : fmt[0] == L'M' ? 2 : 0;
    T.accent_hi = mix(T.accent, 0xFFFFFF, 56);
    int lum = (int)(((T.accent >> 16) & 0xFF) * 3 + ((T.accent >> 8) & 0xFF) * 6 + (T.accent & 0xFF)) / 10;
    T.accent_text = lum > 120 ? 0x1C1008 : 0xFFFFFF;
    if (T.dark) {
        T.bg = 0x1E150F; T.panel = 0x281C14; T.panel2 = 0x30221A; T.border = 0x46352A; T.text = 0xF3E6D6; T.dim = 0xB79C82;
        T.hover = 0x38281D; T.press = 0x433024;
    } else {
        T.bg = 0xF6F1EC; T.panel = 0xFFFFFF; T.panel2 = 0xFBF7F3; T.border = 0xDCD0C4; T.text = 0x231A13; T.dim = 0x7A6858;
        T.hover = 0xEFE6DD; T.press = 0xE6D9CC;
    }
    T.sel = mix(T.panel, T.accent, T.dark ? 70 : 50);
    T.bar = 0x22170F; T.bar_text = 0xF3E6D6; T.bar_dim = 0xB79C82; T.bar_hover = 0x3A2A1F; T.bar_border = 0x4A3527;
    T.flyout = 0x2B1E15; T.flyout2 = 0x241911;
    T.wall_top = 0x1A110B; T.wall_bottom = 0x5A3720;
}

void ui_broadcast_setting(const WCHAR *what)
{
    static WCHAR keep[64];                     /* the text must outlive the posted message in this process */
    lstrcpynW(keep, what ? what : L"", 64);
    PostMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, 0);
}

void ui_round_window(HWND h)
{
    HMODULE d = LoadLibraryW(L"dwmapi.dll");
    typedef HRESULT (WINAPI *fn)(HWND, DWORD, const void *, DWORD);
    fn f = d ? (fn)(void *)GetProcAddress(d, "DwmSetWindowAttribute") : NULL;
    if (!f) return;
    DWORD round = 2;                           /* DWMWCP_ROUND */
    f(h, 33, &round, sizeof round);            /* DWMWA_WINDOW_CORNER_PREFERENCE */
    COLORREF border = RGB(0x5A, 0x45, 0x36);
    f(h, 34, &border, sizeof border);          /* DWMWA_BORDER_COLOR */
}

void ui_log(const char *fmt, ...)
{
    char b[1100];                              /* wvsprintf writes at most 1024 characters */
    va_list ap;
    va_start(ap, fmt);
    wvsprintfA(b, fmt, ap);
    va_end(ap);
    OutputDebugStringA(b);
}

int pt_in(int x, int y, const RECT *r) { return x >= r->left && x < r->right && y >= r->top && y < r->bottom; }

void ui_fmt_size(unsigned long long b, WCHAR *out)
{
    static const WCHAR *u[] = { L"bytes", L"KB", L"MB", L"GB", L"TB" };
    if (b < 1024) { wsprintfW(out, L"%u bytes", (unsigned)b); return; }
    int i = 0;
    unsigned long long whole = b, frac = 0;
    while (whole >= 1024 && i < 4) { frac = (whole % 1024) * 10 / 1024; whole /= 1024; i++; }
    if (whole >= 100) wsprintfW(out, L"%u %s", (unsigned)whole, u[i]);
    else wsprintfW(out, L"%u.%u %s", (unsigned)whole, (unsigned)frac, u[i]);
}
void ui_fmt_time(const FILETIME *ft, WCHAR *out, int with_time)
{
    SYSTEMTIME st;
    FILETIME l;
    out[0] = 0;
    if (!ft->dwLowDateTime && !ft->dwHighDateTime) return;
    if (!FileTimeToLocalFileTime(ft, &l)) l = *ft;
    if (!FileTimeToSystemTime(&l, &st)) return;
    ui_fmt_date(&st, out);
    if (with_time) { lstrcatW(out, L" "); ui_fmt_clock(&st, out + lstrlenW(out), 0); }
}
void ui_fmt_clock(const SYSTEMTIME *st, WCHAR *out, int seconds)
{
    int h = st->wHour;
    if (!T.clock24) h = h % 12 ? h % 12 : 12;
    if (seconds) wsprintfW(out, T.clock24 ? L"%02d:%02d:%02d" : L"%d:%02d:%02d", h, st->wMinute, st->wSecond);
    else wsprintfW(out, T.clock24 ? L"%02d:%02d" : L"%d:%02d", h, st->wMinute);
    if (!T.clock24) lstrcatW(out, st->wHour < 12 ? L" AM" : L" PM");
}
void ui_fmt_date(const SYSTEMTIME *st, WCHAR *out)
{
    WCHAR pic[40];                             /* the user's own picture (Settings: the region's, or one of the three) */
    if (reg_get_sz(HKEY_CURRENT_USER, INTL_KEY, L"sShortDate", pic, 40) && GetDateFormatW(LOCALE_USER_DEFAULT, 0, st, pic, out, 40)) return;
    if (T.datefmt == 1) wsprintfW(out, L"%02d/%02d/%04d", st->wDay, st->wMonth, st->wYear);
    else if (T.datefmt == 2) wsprintfW(out, L"%d/%d/%04d", st->wMonth, st->wDay, st->wYear);
    else wsprintfW(out, L"%04d-%02d-%02d", st->wYear, st->wMonth, st->wDay);
}

int ui_run(const WCHAR *cmdline)
{
    WCHAR cmd[600];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    lstrcpynW(cmd, cmdline, 600);
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

static HBRUSH edit_brush;
static u32 edit_brush_col = 0xFFFFFFFF;
HBRUSH ui_edit_brush(void)
{
    u32 col = T.dark ? T.panel2 : 0xFFFFFF;
    if (!edit_brush || edit_brush_col != col) {
        if (edit_brush) DeleteObject(edit_brush);
        edit_brush = CreateSolidBrush(cref(col));
        edit_brush_col = col;
    }
    return edit_brush;
}
void ui_edit_colors(HDC dc)
{
    SetBkColor(dc, cref(T.dark ? T.panel2 : 0xFFFFFF));
    SetTextColor(dc, cref(T.text));
}

/* ---- icons ---------------------------------------------------------------------
 * Drawn on a 24-unit grid scaled to the size asked for. */
typedef struct { Canvas *c; float x, y, s; } IC;
#define X(v) (ic->x + (v) * ic->s)
#define Y(v) (ic->y + (v) * ic->s)
#define S(v) ((v) * ic->s)
static void ln(IC *ic, float x0, float y0, float x1, float y1, float th, u32 col) { cv_line(ic->c, X(x0), Y(y0), X(x1), Y(y1), S(th) < 1.15f ? 1.15f : S(th), col, 255); }
static void rr(IC *ic, float x, float y, float w, float h, float r, u32 col) { cv_round(ic->c, X(x), Y(y), S(w), S(h), S(r), col, 255); }
static void rl(IC *ic, float x, float y, float w, float h, float r, float th, u32 col) { cv_round_line(ic->c, X(x), Y(y), S(w), S(h), S(r), S(th) < 1.15f ? 1.15f : S(th), col, 255); }
static void ci(IC *ic, float cx, float cy, float r, u32 col) { cv_circle(ic->c, X(cx), Y(cy), S(r), col, 255); }
static void ar(IC *ic, float cx, float cy, float r, float th, float a0, float a1, u32 col) { cv_arc(ic->c, X(cx), Y(cy), S(r), S(th) < 1.15f ? 1.15f : S(th), a0, a1, col, 255); }
static void tr(IC *ic, float x0, float y0, float x1, float y1, float x2, float y2, u32 col) { cv_tri(ic->c, X(x0), Y(y0), X(x1), Y(y1), X(x2), Y(y2), col, 255); }
static void tile(IC *ic, u32 top, u32 bottom)
{
    /* a rounded tile with a vertical gradient: bands of rounded slices */
    int n = (int)S(20);
    if (n < 1) n = 1;
    rr(ic, 2, 2, 20, 20, 5, bottom);
    Canvas *c = ic->c;
    RECT keep = c->clip;
    for (int i = 0; i < n; i++) {
        int y0 = (int)(Y(2) + i * S(20) / n), y1 = (int)(Y(2) + (i + 1) * S(20) / n) + 1;
        RECT r = { keep.left, y0 > keep.top ? y0 : keep.top, keep.right, y1 < keep.bottom ? y1 : keep.bottom };
        if (r.bottom <= r.top) continue;
        c->clip = r;
        rr(ic, 2, 2, 20, 20, 5, mix(top, bottom, i * 255 / n));
    }
    c->clip = keep;
}
static void folder(IC *ic, u32 back, u32 front_top, u32 front_bottom)
{
    rr(ic, 2, 4, 9.5f, 6, 1.8f, back);
    rr(ic, 2, 6, 20, 13.5f, 2, back);
    Canvas *c = ic->c;
    RECT keep = c->clip;
    int n = (int)S(12);
    if (n < 1) n = 1;
    for (int i = 0; i < n; i++) {
        int y0 = (int)(Y(8.5f) + i * S(12) / n), y1 = (int)(Y(8.5f) + (i + 1) * S(12) / n) + 1;
        RECT r = { keep.left, y0 > keep.top ? y0 : keep.top, keep.right, y1 < keep.bottom ? y1 : keep.bottom };
        if (r.bottom <= r.top) continue;
        c->clip = r;
        rr(ic, 2, 8.5f, 20, 12, 2, mix(front_top, front_bottom, i * 255 / n));
    }
    c->clip = keep;
}
static void monitor(IC *ic, u32 col, float th)
{
    rl(ic, 3, 4, 18, 12.5f, 1.8f, th, col);
    ln(ic, 12, 16.5f, 12, 19.5f, th, col);
    ln(ic, 8, 20, 16, 20, th, col);
}
static void speaker(IC *ic, u32 col)
{
    rr(ic, 3, 9.5f, 4.5f, 5, 0.8f, col);
    tr(ic, 6.5f, 9.5f, 11.5f, 5.5f, 11.5f, 18.5f, col);
    tr(ic, 6.5f, 9.5f, 6.5f, 14.5f, 11.5f, 18.5f, col);
}

void ui_icon(Canvas *c, int id, float x, float y, float size, u32 col, const WCHAR *label)
{
    IC icv = { c, x, y, size / 24.0f }, *ic = &icv;
    float th = 1.6f;
    switch (id) {
    /* ---- coloured ---- */
    case IC_START:
        tile(ic, 0xF59A45, 0xD9640F);
        rr(ic, 7.5f, 6.5f, 9, 12.5f, 4.5f, 0xFFF4E6);
        cv_fill(c, (int)X(7.5f), (int)Y(14), (int)S(9) + 1, (int)S(5), 0xFFF4E6);
        rr(ic, 9.75f, 9, 4.5f, 10, 2.25f, 0x7A3E12);
        cv_fill(c, (int)(X(9.75f) + 0.5f), (int)Y(14), (int)(S(4.5f) + 0.5f), (int)S(5), 0x7A3E12);
        break;
    case IC_FOLDER: case IC_FILES: folder(ic, 0xD9892B, 0xF7C065, 0xEEA53C); break;
    case IC_NEWFOLDER:
        folder(ic, 0xD9892B, 0xF7C065, 0xEEA53C);
        ci(ic, 17.5f, 17, 5, 0x3E8E4E);
        ln(ic, 15, 17, 20, 17, 1.4f, 0xFFFFFF); ln(ic, 17.5f, 14.5f, 17.5f, 19.5f, 1.4f, 0xFFFFFF);
        break;
    case IC_FILE: case IC_TEXT: case IC_IMAGE: case IC_MUSIC: case IC_VIDEO: case IC_DLL: case IC_DOCUMENTS: {
        u32 paper = 0xF7F2EC, edge = 0xC9BBAD;
        rr(ic, 4.6f, 2.1f, 14.8f, 19.8f, 2.2f, edge);
        rr(ic, 5.2f, 2.7f, 13.6f, 18.6f, 1.8f, paper);
        tr(ic, 13.6f, 2.7f, 18.8f, 7.9f, 13.6f, 7.9f, 0xD9CCBF);
        if (id == IC_TEXT || id == IC_DOCUMENTS) {
            ln(ic, 8, 11, 16, 11, 1.1f, 0x9C8570); ln(ic, 8, 14, 16, 14, 1.1f, 0x9C8570); ln(ic, 8, 17, 13.5f, 17, 1.1f, 0x9C8570);
            if (id == IC_DOCUMENTS) ln(ic, 8, 8, 11, 8, 1.1f, 0xE8731A);
        } else if (id == IC_IMAGE) {
            rr(ic, 7, 9.5f, 10, 8.5f, 1, 0xBFD9E6);
            ci(ic, 14.4f, 12, 1.4f, 0xF2A93B);
            tr(ic, 7, 18, 10.5f, 13, 14, 18, 0x7C9A55); tr(ic, 11, 18, 14.5f, 14.5f, 17, 18, 0x5F7F42);
        } else if (id == IC_MUSIC) {
            ln(ic, 11, 10, 11, 17, 1.3f, 0xB85A12); ln(ic, 11, 10, 15.5f, 9, 1.3f, 0xB85A12); ln(ic, 15.5f, 9, 15.5f, 16, 1.3f, 0xB85A12);
            ci(ic, 9.8f, 17.2f, 1.7f, 0xB85A12); ci(ic, 14.3f, 16.2f, 1.7f, 0xB85A12);
        } else if (id == IC_VIDEO) {
            rr(ic, 7.5f, 10, 9, 7.5f, 1.2f, 0x6B4A33); tr(ic, 10.8f, 11.8f, 14.2f, 13.75f, 10.8f, 15.7f, 0xFFFFFF);
        } else if (id == IC_DLL) {
            ar(ic, 12, 14, 2.6f, 1.4f, 0, 360, 0x8F7D6E);
            for (int i = 0; i < 4; i++) { static const float dx[4] = { 0, 1, 0.707f, -0.707f }, dy[4] = { 1, 0, 0.707f, 0.707f };
                ln(ic, 12 - dx[i] * 4.4f, 14 - dy[i] * 4.4f, 12 + dx[i] * 4.4f, 14 + dy[i] * 4.4f, 1.3f, 0x8F7D6E); }
            ci(ic, 12, 14, 1.4f, paper);
        }
        break;
    }
    case IC_ARCHIVE:
        rr(ic, 3.5f, 6, 17, 14, 2, 0xC8964F); rr(ic, 3.5f, 6, 17, 4.5f, 2, 0xA87736);
        rr(ic, 10, 9, 4, 3, 0.8f, 0xF4E2C4);
        break;
    case IC_APP: {
        static const u32 pal[8][2] = { { 0xE98A3A, 0xC9621A }, { 0xC65B3F, 0x9E3F2A }, { 0xB98B3E, 0x93692A }, { 0x8A6B52, 0x664C39 },
                                       { 0x7F8F4E, 0x5D6C36 }, { 0xA9573F, 0x7E3B28 }, { 0xD0A24C, 0xAA7C2C }, { 0x5E7D86, 0x436069 } };
        unsigned hsh = 0;
        for (const WCHAR *p = label; p && *p; p++) hsh = hsh * 31 + (unsigned)(*p | 32);
        tile(ic, pal[hsh % 8][0], pal[hsh % 8][1]);
        WCHAR t[2] = { label && *label ? *label : L'?', 0 };
        CharUpperW(t);
        int px = (int)(size * 0.52f);
        HFONT f = ui_font(px < 8 ? 8 : px, 1);
        int w = cv_text_w(c, f, t);
        cv_text(c, f, (int)(x + (size - w) / 2), (int)(y + size * 0.5f - px * 0.62f), t, 0xFFFFFF);
        break;
    }
    case IC_DRIVE:
        rr(ic, 2.5f, 8, 19, 9.5f, 2.2f, 0xB4A494); rr(ic, 2.5f, 8, 19, 7.5f, 2.2f, 0xD8CCBF);
        ci(ic, 18, 14.6f, 1, 0x6FBF5F); ln(ic, 5.5f, 14.6f, 12, 14.6f, 1.1f, 0x8F7D6E);
        break;
    case IC_PC:
        rr(ic, 2.5f, 3.5f, 19, 13, 2, 0x5A4636); rr(ic, 3.8f, 4.8f, 16.4f, 10.4f, 1, 0xE9843A);
        tr(ic, 3.8f, 15.2f, 20.2f, 8, 20.2f, 15.2f, 0xD9640F);
        rr(ic, 9.5f, 16.5f, 5, 3, 0.5f, 0x8F7D6E); rr(ic, 7, 19.2f, 10, 1.6f, 0.8f, 0xB4A494);
        break;
    case IC_RECYCLE:
        rr(ic, 5.5f, 7, 13, 14.5f, 2.2f, 0xC9BBAD); rr(ic, 6.8f, 8.3f, 10.4f, 12, 1.4f, 0xEFE7DE);
        rr(ic, 4, 4.6f, 16, 2.6f, 1.2f, 0xA8998A); rr(ic, 9.5f, 2.8f, 5, 2.4f, 1, 0xA8998A);
        ln(ic, 9.6f, 11, 9.6f, 17.5f, 1.1f, 0x7FA06A); ln(ic, 12, 11, 12, 17.5f, 1.1f, 0x7FA06A); ln(ic, 14.4f, 11, 14.4f, 17.5f, 1.1f, 0x7FA06A);
        break;
    case IC_SETTINGS: {
        tile(ic, 0x8A796A, 0x5E4F43);
        for (int i = 0; i < 4; i++) { static const float dx[4] = { 0, 1, 0.707f, -0.707f }, dy[4] = { 1, 0, 0.707f, 0.707f };
            ln(ic, 12 - dx[i] * 6.3f, 12 - dy[i] * 6.3f, 12 + dx[i] * 6.3f, 12 + dy[i] * 6.3f, 2.4f, 0xFFFFFF); }
        ci(ic, 12, 12, 4.9f, 0xFFFFFF); ci(ic, 12, 12, 2.2f, 0x6E5E51);
        break;
    }
    case IC_TERMINAL:
        tile(ic, 0x3A2A1F, 0x1E140E);
        rl(ic, 2, 2, 20, 20, 5, 1, 0x6B5240);
        ln(ic, 6.5f, 8.5f, 10, 12, 1.7f, 0xF2A65A); ln(ic, 10, 12, 6.5f, 15.5f, 1.7f, 0xF2A65A);
        ln(ic, 12, 16, 17, 16, 1.7f, 0xF3E6D6);
        break;
    case IC_NOTEPAD:
        tile(ic, 0xEDB85C, 0xC98A2B);
        rr(ic, 6, 5.5f, 12, 14, 1.6f, 0xFFFDF8);
        ln(ic, 8.3f, 10, 15.7f, 10, 1.2f, 0xB9853A); ln(ic, 8.3f, 13, 15.7f, 13, 1.2f, 0xB9853A); ln(ic, 8.3f, 16, 13, 16, 1.2f, 0xB9853A);
        for (int i = 0; i < 4; i++) rr(ic, 7.6f + i * 2.6f, 4.2f, 1.1f, 2.8f, 0.5f, 0x7A5A2A);
        break;
    case IC_DIMENSIONS:                                    /* the portal: rings around a light */
        ci(ic, 12, 12, 10, 0xE8731A); ci(ic, 12, 12, 8.2f, 0x2B1D14); cv_ring(ic->c, X(12), Y(12), S(6.2f), S(1.3f), 0xF28C38, 255); cv_ring(ic->c, X(12), Y(12), S(3.9f), S(1.2f), 0xF8A662, 255); ci(ic, 12, 12, 1.7f, 0xFFD2A1);
        break;
    case IC_RUNAPP:
        tile(ic, 0x8E7361, 0x5F4737);
        tr(ic, 9.3f, 7.2f, 17, 12, 9.3f, 16.8f, 0xFFFFFF);
        break;
    case IC_SHIELD:
        ln(ic, 12, 3.5f, 18.8f, 6.2f, th, col); ln(ic, 18.8f, 6.2f, 18.8f, 11.5f, th, col); ln(ic, 18.8f, 11.5f, 16.6f, 16.8f, th, col); ln(ic, 16.6f, 16.8f, 12, 20.5f, th, col);
        ln(ic, 12, 3.5f, 5.2f, 6.2f, th, col); ln(ic, 5.2f, 6.2f, 5.2f, 11.5f, th, col); ln(ic, 5.2f, 11.5f, 7.4f, 16.8f, th, col); ln(ic, 7.4f, 16.8f, 12, 20.5f, th, col);
        break;
    case IC_APPGRID:
        rl(ic, 4, 4, 6.8f, 6.8f, 1.5f, th, col); rl(ic, 13.2f, 4, 6.8f, 6.8f, 1.5f, th, col);
        rl(ic, 4, 13.2f, 6.8f, 6.8f, 1.5f, th, col); rl(ic, 13.2f, 13.2f, 6.8f, 6.8f, 1.5f, th, col);
        break;
    case IC_GEAR:
        ar(ic, 12, 12, 5.4f, th, 0, 360, col); ar(ic, 12, 12, 2.2f, th, 0, 360, col);
        for (int i = 0; i < 8; i++) { static const float dx[8] = { 0, 0.707f, 1, 0.707f, 0, -0.707f, -1, -0.707f }, dy[8] = { -1, -0.707f, 0, 0.707f, 1, 0.707f, 0, -0.707f };
            ln(ic, 12 + dx[i] * 5.8f, 12 + dy[i] * 5.8f, 12 + dx[i] * 8.4f, 12 + dy[i] * 8.4f, th * 1.5f, col); }
        break;
    case IC_USERADD:
        ar(ic, 10, 8, 3.4f, th, 0, 360, col); ar(ic, 10, 20.5f, 7, th, -62, 62, col);
        ln(ic, 18.5f, 5, 18.5f, 11, th, col); ln(ic, 15.5f, 8, 21.5f, 8, th, col);
        break;
    case IC_TASKMGR:
        tile(ic, 0x6C8B58, 0x48663A);
        ln(ic, 5, 15.5f, 8.5f, 11.5f, 1.7f, 0xFFFFFF); ln(ic, 8.5f, 11.5f, 11.5f, 14, 1.7f, 0xFFFFFF);
        ln(ic, 11.5f, 14, 15, 7.5f, 1.7f, 0xFFFFFF); ln(ic, 15, 7.5f, 19, 12, 1.7f, 0xFFFFFF);
        ln(ic, 5, 18.5f, 19, 18.5f, 1.1f, 0xCFE3C0);
        break;
    /* ---- glyphs in the colour asked for ---- */
    case IC_SEARCH: ar(ic, 10.5f, 10.5f, 5.6f, th, 0, 360, col); ln(ic, 14.8f, 14.8f, 19.5f, 19.5f, th, col); break;
    case IC_POWER: case IC_SHUTDOWN: ar(ic, 12, 12.8f, 7, th, 32, 328, col); ln(ic, 12, 4, 12, 11.5f, th, col); break;
    case IC_BACK: ln(ic, 19, 12, 5.5f, 12, th, col); ln(ic, 5.5f, 12, 11, 6.5f, th, col); ln(ic, 5.5f, 12, 11, 17.5f, th, col); break;
    case IC_FORWARD: ln(ic, 5, 12, 18.5f, 12, th, col); ln(ic, 18.5f, 12, 13, 6.5f, th, col); ln(ic, 18.5f, 12, 13, 17.5f, th, col); break;
    case IC_UP: ln(ic, 12, 19, 12, 5.5f, th, col); ln(ic, 12, 5.5f, 6.5f, 11, th, col); ln(ic, 12, 5.5f, 17.5f, 11, th, col); break;
    case IC_REFRESH: case IC_RESTART:
        ar(ic, 12, 12, 6.8f, th, 55, 345, col);
        tr(ic, 12.2f, 2.2f, 17, 5.3f, 12.2f, 8.6f, col);
        break;
    case IC_CHEVRON: ln(ic, 9.5f, 6.5f, 15, 12, th, col); ln(ic, 15, 12, 9.5f, 17.5f, th, col); break;
    case IC_CHEVRON_UP: ln(ic, 6.5f, 14.5f, 12, 9, th, col); ln(ic, 12, 9, 17.5f, 14.5f, th, col); break;
    case IC_CLOSE: case IC_ENDTASK: ln(ic, 6.5f, 6.5f, 17.5f, 17.5f, th, col); ln(ic, 17.5f, 6.5f, 6.5f, 17.5f, th, col); break;
    case IC_LIST: for (int i = 0; i < 3; i++) { ci(ic, 5, 7 + i * 5, 1.1f, col); ln(ic, 8.5f, 7 + i * 5, 19.5f, 7 + i * 5, th, col); } break;
    case IC_GRID: for (int i = 0; i < 4; i++) rl(ic, 4.5f + (i & 1) * 8.5f, 4.5f + (i >> 1) * 8.5f, 6.5f, 6.5f, 1.5f, th, col); break;
    case IC_SORT:
        ln(ic, 8, 18.5f, 8, 5.5f, th, col); ln(ic, 8, 5.5f, 4.5f, 9, th, col); ln(ic, 8, 5.5f, 11.5f, 9, th, col);
        ln(ic, 16, 5.5f, 16, 18.5f, th, col); ln(ic, 16, 18.5f, 12.5f, 15, th, col); ln(ic, 16, 18.5f, 19.5f, 15, th, col);
        break;
    case IC_CUT:
        ar(ic, 7, 17, 2.6f, th, 0, 360, col); ar(ic, 17, 17, 2.6f, th, 0, 360, col);
        ln(ic, 8.6f, 15, 16.5f, 4.5f, th, col); ln(ic, 15.4f, 15, 7.5f, 4.5f, th, col);
        break;
    case IC_COPY: rl(ic, 8, 7.5f, 11, 13, 2, th, col); ln(ic, 5, 16.5f, 5, 5.5f, th, col); ln(ic, 5, 5.5f, 6.5f, 4, th, col); ln(ic, 6.5f, 4, 14.5f, 4, th, col); break;
    case IC_PASTE: rl(ic, 5, 5, 14, 16, 2, th, col); rr(ic, 8.5f, 3, 7, 4, 1.2f, col); ln(ic, 8.5f, 12, 15.5f, 12, th * 0.8f, col); ln(ic, 8.5f, 16, 13.5f, 16, th * 0.8f, col); break;
    case IC_DELETE:
        ln(ic, 4.5f, 6.5f, 19.5f, 6.5f, th, col); ln(ic, 9.5f, 6.2f, 9.5f, 4, th, col); ln(ic, 9.5f, 4, 14.5f, 4, th, col); ln(ic, 14.5f, 4, 14.5f, 6.2f, th, col);
        ln(ic, 6.5f, 7, 7.5f, 19.5f, th, col); ln(ic, 7.5f, 19.5f, 16.5f, 19.5f, th, col); ln(ic, 16.5f, 19.5f, 17.5f, 7, th, col);
        ln(ic, 10.3f, 10, 10.5f, 16.5f, th * 0.8f, col); ln(ic, 13.7f, 10, 13.5f, 16.5f, th * 0.8f, col);
        break;
    case IC_RENAME:
        rl(ic, 3, 8, 13.5f, 8, 1.8f, th, col); ln(ic, 18, 4.5f, 18, 19.5f, th, col); ln(ic, 16, 4.5f, 20, 4.5f, th, col); ln(ic, 16, 19.5f, 20, 19.5f, th, col);
        ln(ic, 6.5f, 12, 10.5f, 12, th, col);
        break;
    case IC_PROPS: rl(ic, 4, 4, 16, 16, 2.5f, th, col); ln(ic, 8, 9, 16, 9, th * 0.8f, col); ln(ic, 8, 12.5f, 16, 12.5f, th * 0.8f, col); ln(ic, 8, 16, 13, 16, th * 0.8f, col); break;
    case IC_HOME:
        ln(ic, 3.5f, 11.5f, 12, 4, th, col); ln(ic, 12, 4, 20.5f, 11.5f, th, col);
        ln(ic, 6, 10, 6, 19.5f, th, col); ln(ic, 6, 19.5f, 18, 19.5f, th, col); ln(ic, 18, 19.5f, 18, 10, th, col);
        ln(ic, 10.3f, 19, 10.3f, 14, th, col); ln(ic, 10.3f, 14, 13.7f, 14, th, col); ln(ic, 13.7f, 14, 13.7f, 19, th, col);
        break;
    case IC_DESKTOP: case IC_DISPLAY: case IC_SYSTEM: monitor(ic, col, th); break;
    case IC_DOWNLOADS: ln(ic, 12, 4, 12, 15, th, col); ln(ic, 12, 15, 7.5f, 10.5f, th, col); ln(ic, 12, 15, 16.5f, 10.5f, th, col); ln(ic, 5, 19.5f, 19, 19.5f, th, col); break;
    case IC_NETWORK: case IC_NONET:
        rl(ic, 4, 4, 16, 11, 1.8f, th, col); ln(ic, 12, 15, 12, 18, th, col); ln(ic, 5, 19.5f, 19, 19.5f, th, col); ci(ic, 12, 19.5f, 1.6f, col);
        if (id == IC_NONET) { ln(ic, 9, 7, 15, 12, th, col); ln(ic, 15, 7, 9, 12, th, col); }
        break;
    case IC_WIFI: ar(ic, 12, 18, 12, th, 315, 405, col); ar(ic, 12, 18, 8, th, 315, 405, col); ar(ic, 12, 18, 4, th, 315, 405, col); ci(ic, 12, 18, 1.4f, col); break;
    case IC_VOLUME: case IC_SOUND: speaker(ic, col); ar(ic, 11, 12, 4.5f, th, 45, 135, col); ar(ic, 11, 12, 8, th, 45, 135, col); break;
    case IC_MUTE: speaker(ic, col); ln(ic, 15, 9.5f, 20, 14.5f, th, col); ln(ic, 20, 9.5f, 15, 14.5f, th, col); break;
    case IC_BATTERY: rl(ic, 2.5f, 7.5f, 17, 9, 2, th, col); rr(ic, 20, 10, 1.8f, 4, 0.8f, col); rr(ic, 5, 10, 9, 4, 0.8f, col); break;
    case IC_PLUG: tr(ic, 13.5f, 3, 6.5f, 13, 12, 13, col); tr(ic, 10.5f, 21, 17.5f, 11, 12, 11, col); break;
    case IC_USER: case IC_ACCOUNTS: ci(ic, 12, 8.5f, 3.8f, col); rr(ic, 5, 14, 14, 9, 5.5f, col); break;
    case IC_CLOCK: ar(ic, 12, 12, 8, th, 0, 360, col); ln(ic, 12, 7.5f, 12, 12, th, col); ln(ic, 12, 12, 15.5f, 14, th, col); break;
    case IC_INFO: ar(ic, 12, 12, 8, th, 0, 360, col); ci(ic, 12, 8.2f, 1.2f, col); ln(ic, 12, 11.2f, 12, 16.5f, th, col); break;
    case IC_PALETTE:
        ar(ic, 12, 12, 8, th, 0, 360, col); ci(ic, 8.5f, 9.5f, 1.3f, col); ci(ic, 12.5f, 7.8f, 1.3f, col); ci(ic, 15.8f, 10.5f, 1.3f, col); ci(ic, 14.5f, 15, 2, col);
        break;
    case IC_RUN: tr(ic, 8, 5, 19, 12, 8, 19, col); break;
    case IC_SLEEP: ar(ic, 12, 12, 7, th, 20, 250, col); ar(ic, 15.5f, 8.5f, 5.2f, th, 195, 290, col); break;
    case IC_CHECK: ln(ic, 5, 12.5f, 10, 17.5f, th, col); ln(ic, 10, 17.5f, 19, 7, th, col); break;
    case IC_CHART: ln(ic, 4, 17, 9, 11, th, col); ln(ic, 9, 11, 13, 14.5f, th, col); ln(ic, 13, 14.5f, 20, 6.5f, th, col); ln(ic, 4, 20, 20, 20, th * 0.7f, col); break;
    }
}

static int ends_with(const WCHAR *s, const WCHAR *e)
{
    int ls = lstrlenW(s), le = lstrlenW(e);
    return ls >= le && !lstrcmpiW(s + ls - le, e);
}
int ui_icon_for_exe(const WCHAR *n)
{
    const WCHAR *b = n;
    for (const WCHAR *p = n; *p; p++) if (*p == L'\\' || *p == L'/') b = p + 1;
    if (!lstrcmpiW(b, L"explorer.exe") || !lstrcmpiW(b, L"files") || !lstrcmpiW(b, L"explorer.exe")) return IC_FILES;
    if (!lstrcmpiW(b, L"settings.exe") || !lstrcmpiW(b, L"settings")) return IC_SETTINGS;
    if (!lstrcmpiW(b, L"taskmgr.exe") || !lstrcmpiW(b, L"taskmgr")) return IC_TASKMGR;
    if (!lstrcmpiW(b, L"terminal.exe") || !lstrcmpiW(b, L"console") || !lstrcmpiW(b, L"cmd.exe") || !lstrcmpiW(b, L"cmd")) return IC_TERMINAL;
    if (!lstrcmpiW(b, L"notepad.exe") || !lstrcmpiW(b, L"notepad")) return IC_NOTEPAD;
    if (!lstrcmpiW(b, L"portals-setup.exe") || !lstrcmpiW(b, L"portals-setup")) return IC_DRIVE;
    if (!lstrcmpiW(b, L"dimensions.exe") || !lstrcmpiW(b, L"dimensions")) return IC_DIMENSIONS;
    if (!lstrcmpiW(b, L"run.exe") || !lstrcmpiW(b, L"run")) return IC_RUNAPP;
    return IC_APP;
}
int ui_icon_for_file(const WCHAR *name, DWORD attr)
{
    if (attr & FILE_ATTRIBUTE_DIRECTORY) return IC_FOLDER;
    static const struct { const WCHAR *ext; int ic; } m[] = {
        { L".txt", IC_TEXT }, { L".log", IC_TEXT }, { L".ini", IC_TEXT }, { L".md", IC_TEXT }, { L".c", IC_TEXT }, { L".h", IC_TEXT }, { L".cfg", IC_TEXT }, { L".csv", IC_TEXT },
        { L".bmp", IC_IMAGE }, { L".jpg", IC_IMAGE }, { L".jpeg", IC_IMAGE }, { L".png", IC_IMAGE }, { L".ico", IC_IMAGE },
        { L".wav", IC_MUSIC }, { L".mp3", IC_MUSIC }, { L".avi", IC_VIDEO }, { L".mp4", IC_VIDEO },
        { L".dll", IC_DLL }, { L".sys", IC_DLL }, { L".efi", IC_DLL }, { L".zip", IC_ARCHIVE }, { L".img", IC_ARCHIVE },
        { L".exe", IC_APP }, { L".com", IC_APP },
    };
    for (unsigned i = 0; i < sizeof m / sizeof m[0]; i++) if (ends_with(name, m[i].ext)) return m[i].ic == IC_APP ? ui_icon_for_exe(name) : m[i].ic;
    return IC_FILE;
}

/* ---- shell helpers --------------------------------------------------------------- */
void ui_app_title(const WCHAR *exe, WCHAR *out, int cch)
{
    const WCHAR *b = exe;
    for (const WCHAR *p = exe; *p; p++) if (*p == L'\\' || *p == L'/') b = p + 1;
    static const WCHAR *known[][2] = { { L"files", L"Files" }, { L"settings", L"Settings" }, { L"taskmgr", L"Task Manager" },
                                       { L"terminal", L"Terminal" }, { L"explorer", L"File Explorer" }, { L"cmd", L"Command Prompt" },
                                       { L"notepad", L"Notepad" }, { L"run", L"Run" }, { L"portals-setup", L"Install Portals" }, { L"dimensions", L"Dimensions" } };
    WCHAR base[64];
    lstrcpynW(base, b, 64);
    int n = lstrlenW(base);
    if (n > 4 && !lstrcmpiW(base + n - 4, L".exe")) base[n - 4] = 0;
    for (unsigned i = 0; i < sizeof known / sizeof known[0]; i++) if (!lstrcmpiW(base, known[i][0])) { lstrcpynW(out, known[i][1], cch); return; }
    lstrcpynW(out, base, cch);
    if (out[0] >= L'a' && out[0] <= L'z') out[0] -= 32;
}

int ui_exe_is_gui(const WCHAR *path)
{
    BYTE b[1024];
    DWORD got = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return -1;
    BOOL ok = ReadFile(f, b, sizeof b, &got, NULL);
    CloseHandle(f);
    if (!ok || got < 0x100 || b[0] != 'M' || b[1] != 'Z') return -1;
    DWORD pe = *(DWORD *)(b + 0x3C);
    if (pe + 0x60 > got || *(DWORD *)(b + pe) != 0x4550) return -1;
    return *(WORD *)(b + pe + 24 + 68) == 2;
}

int ui_find_program(const WCHAR *name, WCHAR *path)
{
    static const WCHAR *dirs[] = { L"", L"C:\\PORTALS\\APPS\\", L"C:\\PORTALS\\SYSTEM\\" };
    int has_dir = 0, n = lstrlenW(name);
    for (const WCHAR *p = name; *p; p++) if (*p == L'\\' || *p == L':') has_dir = 1;
    int has_ext = n > 4 && name[n - 4] == L'.';
    if (n > 200) return 0;
    for (int d = 0; d < (has_dir ? 1 : 3); d++)
        for (int e = has_ext ? 1 : 0; e < 2; e++) {
            wsprintfW(path, e ? L"%s%s" : L"%s%s.exe", dirs[d], name);
            DWORD a = GetFileAttributesW(path);
            if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY) && ui_exe_is_gui(path) >= 0) {
                if (!d && !has_dir) { WCHAR full[MAX_PATH]; if (GetFullPathNameW(path, MAX_PATH, full, NULL)) lstrcpyW(path, full); }
                return 1;
            }
        }
    return 0;
}

void ui_open_path(HWND owner, const WCHAR *path)
{
    WCHAR cmd[600];
    DWORD a = GetFileAttributesW(path);
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) { wsprintfW(cmd, L"explorer.exe \"%s\"", path); ui_run(cmd); return; }
    int n = lstrlenW(path);
    if (n > 4 && !lstrcmpiW(path + n - 4, L".exe")) {
        int gui = ui_exe_is_gui(path);
        if (gui == 0) wsprintfW(cmd, L"terminal.exe \"%s\"", path);       /* a console program: in a terminal window */
        else wsprintfW(cmd, L"\"%s\"", path);
        if (gui >= 0 && ui_run(cmd)) return;
    }
    HINSTANCE r = ShellExecuteW(owner, L"open", path, NULL, NULL, SW_SHOWNORMAL);
    if ((INT_PTR)r <= 32) {
        WCHAR m[400];
        wsprintfW(m, (INT_PTR)r == SE_ERR_NOASSOC ? L"No program is set up to open this type of file:\n%s" : L"Portals cannot open\n%s", path);
        MessageBoxW(owner, m, L"Open", MB_OK | MB_ICONINFORMATION);
    }
}

/* Shut down or restart like a Windows program must: the shutdown privilege is in the user's token
 * but has to be enabled first (AdjustTokenPrivileges), then ExitWindowsEx. */
int ui_power(int restart)
{
    HANDLE tok;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
        TOKEN_PRIVILEGES tp;
        ZeroMemory(&tp, sizeof tp);
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        if (LookupPrivilegeValueW(NULL, L"SeShutdownPrivilege", &tp.Privileges[0].Luid)) AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL);
        CloseHandle(tok);
    }
    BOOL ok = ExitWindowsEx(restart ? EWX_REBOOT : EWX_SHUTDOWN | EWX_POWEROFF, 0);
    if (!ok) ui_log("[ui] ExitWindowsEx failed: error %u\n", (unsigned)GetLastError());
    return ok != 0;
}
