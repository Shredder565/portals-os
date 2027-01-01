/*
 * gfx.h - the graphical menu (part of portalsboot.c): the glow, rings and rounded rows of the ISO's start menu, drawn for the
 * resolution the firmware has set. Everything is computed into a picture in memory and shown with the Graphics Output Protocol;
 * letters and icons are the masks of assets.h, scaled. Without such a screen gfx_init says no and the text menu stays.
 *
 * What the text menu would show still goes to a serial port, if there is one (servers, tests).
 */
#include "assets.h"

static EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop;
static EFI_SERIAL_IO_PROTOCOL *Ser;
static UINT32 *bg, *fb;                          /* 0x00RRGGBB: the empty background; what is on the screen */
static int W, H, gfx_ok, gfx_on;
static float K;                                  /* 1.0 at 1920x1080 */
static UINT8 *mask_buf;                          /* one unpacked letter or icon */

#define C_TEXT   0xFFF4E6u
#define C_ITEM   0xE6D0BAu
#define C_DIM    0xB59A84u
#define C_LINE   0xF5C9A0u
#define C_ACCENT 0xF59A45u
#define C_ERROR  0xFFB59Bu

static float fsqrt(float v) { __asm__("sqrtss %0, %0" : "+x"(v)); return v; }
static float fmin_(float a, float b) { return a < b ? a : b; }
static float fmax_(float a, float b) { return a > b ? a : b; }
static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
static int px(float v) { return (int)(v * K + .5f); }

static UINT32 mix(UINT32 a, UINT32 b, float t)
{
    int f = (int)(t * 256 + .5f);
    UINT32 rb = ((a & 0xFF00FF) * (UINT32)(256 - f) + (b & 0xFF00FF) * (UINT32)f) >> 8 & 0xFF00FF;
    UINT32 g = ((a & 0xFF00) * (UINT32)(256 - f) + (b & 0xFF00) * (UINT32)f) >> 8 & 0xFF00;
    return rb | g;
}
static void blend(int x, int y, UINT32 c, float a)
{
    if (x < 0 || y < 0 || x >= W || y >= H || a <= 0) return;
    UINT32 *p = &fb[(UINTN)y * (UINTN)W + (UINTN)x];
    *p = mix(*p, c, a > 1 ? 1 : a);
}

/* Distance to a rounded rectangle's edge (negative inside). */
static float rr_dist(float x, float y, float cx, float cy, float hw, float hh, float r)
{
    float dx = (x > cx ? x - cx : cx - x) - hw + r, dy = (y > cy ? y - cy : cy - y) - hh + r;
    float ox = fmax_(dx, 0), oy = fmax_(dy, 0);
    return fsqrt(ox * ox + oy * oy) + fmin_(fmax_(dx, dy), 0) - r;
}
static void round_rect(int x, int y, int w, int h, float r, UINT32 fill, float fa, UINT32 edge, float ea, float ew)
{
    for (int j = y - 1; j <= y + h; j++)
        for (int i = x - 1; i <= x + w; i++) {
            float d = rr_dist((float)i + .5f, (float)j + .5f, (float)x + (float)w / 2, (float)y + (float)h / 2, (float)w / 2, (float)h / 2, r);
            float in = clamp01(.5f - d);
            if (in <= 0) continue;
            blend(i, j, fill, in * fa);
            if (ea > 0) blend(i, j, edge, in * clamp01(d + ew + .5f) * ea);
        }
}

/* The arch of the logo in units of its 64 x 64 drawing: half width hw, top of the circle part at cy. */
static float arch(float u, float v, float hw, float cy, float s)
{
    float x = u - 32, d = v < cy ? fsqrt(x * x + (v - cy) * (v - cy)) - hw : (x < 0 ? -x : x) - hw;
    return clamp01(.5f - fmax_(d, v - 50) * s);
}
static void logo(int x, int y, int size)
{
    float s = (float)size / 64;
    for (int j = 0; j < size; j++)
        for (int i = 0; i < size; i++) {
            float u = ((float)i + .5f) / s, v = ((float)j + .5f) / s;
            float in = clamp01(.5f - rr_dist(u, v, 32, 32, 30, 30, 14) * s);
            if (in <= 0) continue;
            UINT32 c = mix(0xF59A45, 0xD9640F, clamp01((u + v - 4) / 120));
            c = mix(c, 0xFFF4E6, arch(u, v, 12, 28, s));
            c = mix(c, 0x7A3E12, arch(u, v, 6, 30, s));
            blend(x + i, y + j, c, in);
        }
}

/* A mask (4-bit coverage, packed) scaled by z, its top left corner at (x, y). */
static void draw_mask(const UINT8 *src, int w, int h, float x, float y, float z, UINT32 c)
{
    for (int n = 0; n < w * h; src++) for (int k = (*src & 15) + 1; k-- && n < w * h;) mask_buf[n++] = *src >> 4;
    int x0 = (int)x, y0 = (int)y, x1 = (int)(x + (float)w * z) + 1, y1 = (int)(y + (float)h * z) + 1;
    int sub = z < 1 ? 4 : 2;                                          /* samples per pixel each way */
    for (int j = y0; j <= y1; j++)
        for (int i = x0; i <= x1; i++) {
            float sum = 0;
            for (int b = 0; b < sub; b++)
                for (int a = 0; a < sub; a++) {
                    float u = ((float)i + ((float)a + .5f) / (float)sub - x) / z - .5f, v = ((float)j + ((float)b + .5f) / (float)sub - y) / z - .5f;
                    if (u <= -1 || v <= -1 || u >= (float)w || v >= (float)h) continue;
                    int iu = (int)(u + 1) - 1, iv = (int)(v + 1) - 1;
                    float fu = u - (float)iu, fv = v - (float)iv;
                    float p00 = iu >= 0 && iv >= 0 ? mask_buf[iv * w + iu] : 0, p10 = iu + 1 < w && iv >= 0 ? mask_buf[iv * w + iu + 1] : 0;
                    float p01 = iu >= 0 && iv + 1 < h ? mask_buf[(iv + 1) * w + iu] : 0, p11 = iu + 1 < w && iv + 1 < h ? mask_buf[(iv + 1) * w + iu + 1] : 0;
                    sum += (p00 * (1 - fu) + p10 * fu) * (1 - fv) + (p01 * (1 - fu) + p11 * fu) * fv;
                }
            blend(i, j, c, sum / (float)(15 * sub * sub));
        }
}
static void icon(int which, int x, int y, int size, UINT32 c)
{
    if (which == ICON_LOGO) logo(x, y, size);
    else draw_mask(masks + icon_at[which], ICON_PX, ICON_PX, (float)x, (float)y, (float)size / ICON_PX, c);
}

static const Glyph *glyph(CHAR16 ch)
{
    for (int i = 0; i < NGLYPHS; i++) if (glyphs[i].ch == ch) return &glyphs[i];
    return &glyphs['?' - ' '];
}
static float text_width(const CHAR16 *s, UINTN n, float size)
{
    float w = 0;
    for (UINTN i = 0; i < n && s[i]; i++) w += (float)glyph(s[i])->adv16 / 16;
    return w * size / FONT_EM;
}
/* n characters with their baseline at y; align 0 left of x, 1 centred on it. Longer than max (if given): cut with "...". */
static void text16(const CHAR16 *s, UINTN n, float x, float y, float size, UINT32 c, int align, float max)
{
    float z = size / FONT_EM, w = text_width(s, n, size), dots = 0;
    int cut = max > 0 && w > max;
    if (cut) { dots = text_width((const CHAR16 *)L"\x2026", 1, size); while (n && text_width(s, n, size) + dots > max) n--; w = text_width(s, n, size) + dots; }
    if (align) x -= w / 2;
    for (UINTN i = 0; i < n + (cut ? 1 : 0); i++) {
        if (i < n && !s[i]) break;
        const Glyph *g = glyph(i < n ? s[i] : 0x2026);
        draw_mask(masks + g->at, g->w, g->h, x + (float)g->left * z, y - (float)g->top * z, z, c);
        x += (float)g->adv16 / 16 * z;
    }
}
static void text8(const char *s, float x, float y, float size, UINT32 c, int align, float max)
{
    static CHAR16 w[256];
    UINTN n = to16(s, w, 256);
    text16(w, n, x, y, size, c, align, max);
}
/* A paragraph centred on x, wrapped to width; returns the baseline after it. */
static float para8(const char *s, float x, float y, float size, UINT32 c, float width)
{
    static CHAR16 w[800];
    UINTN n = to16(s, w, 800), at = 0;
    while (at < n) {
        UINTN end = at, good = 0;
        while (end < n && w[end] != '\n') {
            if (w[end] == ' ') good = end;
            if (text_width(w + at, end + 1 - at, size) > width) { if (good) end = good; break; }
            end++;
        }
        if (end == at) end++;
        text16(w + at, end - at, x, y, size, c, 1, 0);
        y += size * 1.45f;
        at = end;
        while (at < n && (w[at] == ' ' || w[at] == '\n')) at++;
    }
    return y;
}

static void show(int y, int h)
{
    if (y < 0) { h += y; y = 0; }
    if (y + h > H) h = H - y;
    if (h > 0) Gop->Blt(Gop, fb, EfiBltBufferToVideo, 0, (UINTN)y, 0, (UINTN)y, (UINTN)W, (UINTN)h, (UINTN)W * 4);
}
static void restore(int y, int h)                /* the empty background again */
{
    if (y < 0) { h += y; y = 0; }
    if (y + h > H) h = H - y;
    if (h > 0) memcpy(fb + (UINTN)y * (UINTN)W, bg + (UINTN)y * (UINTN)W, (UINTN)h * (UINTN)W * 4);
}

static void make_background(void)
{
    UINT32 c0 = color_blue ? 0x15578A : 0x8A4513, c1 = color_blue ? 0x14304A : 0x4A2614, c2 = color_blue ? 0x0C131A : 0x1A110C;
    UINT32 ring = color_blue ? 0x6FB7F0 : 0xF0A050;
    static const float rx[2] = { .52f, .38f }, ry[2] = { .66f, .50f }, op[2] = { .16f, .24f };
    float half = (float)H / 720 + .5f;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < (W + 1) / 2; x++) {
            float u = ((float)x + .5f) / (float)W - .5f, v = ((float)y + .5f) / (float)H - 1.05f, d = fsqrt(u * u + v * v) / .85f;
            /* half a step of noise: no visible bands in the dark part */
            UINT32 h = (UINT32)x * 374761393u + (UINT32)y * 668265263u;
            h = (h ^ h >> 13) * 1274126177u;
            d += ((float)(h >> 24) - 127.5f) * .00002f;
            UINT32 c = d < .45f ? mix(c0, c1, clamp01(d / .45f)) : mix(c1, c2, clamp01((d - .45f) / .55f));
            for (int k = 0; k < 2; k++) {
                float ex = u / rx[k], ey = (((float)y + .5f) / (float)H - 1.18f) / ry[k], e = fsqrt(ex * ex + ey * ey);
                if (e < .9f || e > 1.1f) continue;
                float gx = ex / (rx[k] * (float)W), gy = ey / (ry[k] * (float)H);
                float dist = (e - 1) * e / fsqrt(gx * gx + gy * gy);              /* in pixels */
                c = mix(c, ring, clamp01(half + .5f - (dist < 0 ? -dist : dist)) * op[k]);
            }
            UINT32 *row = bg + (UINTN)y * (UINTN)W;
            row[x] = c; row[W - 1 - x] = c;
        }
}

static int gfx_init(void)
{
    EFI_GUID gg = GOP_GUID, sg = SERIAL_IO_GUID;
    EFI_PHYSICAL_ADDRESS a = 0;
    if (EFI_ERROR(BS->HandleProtocol(ST->ConsoleOutHandle, &gg, (void **)&Gop)) && EFI_ERROR(BS->LocateProtocol(&gg, 0, (void **)&Gop))) return 0;
    if (!Gop || !Gop->Mode || !Gop->Mode->Info || !Gop->Blt) return 0;
    W = (int)Gop->Mode->Info->HorizontalResolution; H = (int)Gop->Mode->Info->VerticalResolution;
    if (W < 640 || H < 480 || W > 8192 || H > 8192) return 0;
    UINTN bytes = (UINTN)W * (UINTN)H * 4, pages = (bytes * 2 + 4095) / 4096;
    if (EFI_ERROR(BS->AllocatePages(AllocateAnyPages, EfiLoaderData, pages, &a))) return 0;
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, 128 * 128, (void **)&mask_buf))) { BS->FreePages(a, pages); return 0; }
    bg = (UINT32 *)(UINTN)a; fb = bg + (UINTN)W * (UINTN)H;
    K = fmin_((float)H / 1080, (float)W / 1400);
    if (EFI_ERROR(BS->LocateProtocol(&sg, 0, (void **)&Ser))) Ser = 0;
    make_background();
    return 1;
}

static void serial(const char *s)
{
    UINTN n = slen(s);
    if (Ser && n && EFI_ERROR(Ser->Write(Ser, &n, (void *)s))) Ser = 0;            /* nobody there: never wait for it again */
}

/* A screen with one line, before the computer restarts or turns off. */
static void gfx_status(const char *s)
{
    int z = px(112);
    restore(0, H);
    logo((W - z) / 2, H / 2 - z - px(20), z);
    text8(s, (float)W / 2, (float)H / 2 + 50 * K, 28 * K, C_TEXT, 1, 0);
    show(0, H);
}

/* ---- the menu ---- */
typedef struct { const char *label; const char *desc; int tag; } Item;
static int item_icon(const Item *it);

static struct { int top, step, h, x, w, first, fit; } box;

static void gfx_item(const Item *it, int i, int selected)
{
    int y = box.top + (i - box.first) * box.step;
    restore(y - 2, box.h + 4);
    if (selected) round_rect(box.x, y, box.w, box.h, 14 * K, 0xF07A20, .28f, C_ACCENT, 1, fmax_(2 * K, 1));
    else round_rect(box.x, y, box.w, box.h, 14 * K, C_TEXT, .055f, C_TEXT, .09f, fmax_(1.5f * K, 1));
    int z = px(38);
    icon(item_icon(it), box.x + px(20), y + (box.h - z) / 2, z, selected ? C_TEXT : C_LINE);
    float tx = (float)box.x + 78 * K, max = (float)box.w - 98 * K;
    int two = it->desc && it->desc[0];
    text8(it->label, tx, (float)y + (float)box.h / 2 + (two ? -3 : 8) * K, 24 * K, selected ? 0xFFFFFF : C_ITEM, 0, max);
    if (two) text8(it->desc, tx, (float)y + (float)box.h / 2 + 21 * K, 16 * K, selected ? C_LINE : C_DIM, 0, max);
}
static void gfx_countdown(const char *s)
{
    int y = H - px(118), h = px(40);
    restore(y, h);
    if (s && *s) text8(s, (float)W / 2, (float)(y + h) - 12 * K, 20 * K, C_LINE, 1, 0);
    show(y, h);
}
static void gfx_rows(const Item *items, int n, int sel)
{
    if (sel < box.first) box.first = sel;
    if (sel >= box.first + box.fit) box.first = sel - box.fit + 1;
    for (int i = box.first; i < n && i < box.first + box.fit; i++) gfx_item(&items[i], i, i == sel);
    if (box.fit < n) {                                              /* more than the screen holds: where we are */
        int len = box.step * box.fit - px(8), x = box.x + box.w + px(12), w = px(6);
        for (int j = box.top; j < box.top + len; j++) memcpy(fb + (UINTN)j * (UINTN)W + x, bg + (UINTN)j * (UINTN)W + x, (UINTN)w * 4);
        round_rect(x, box.top, w, len, (float)w / 2, C_TEXT, .10f, 0, 0, 0);
        round_rect(x, box.top + len * box.first / n, w, len * box.fit / n, (float)w / 2, C_ACCENT, .9f, 0, 0, 0);
    }
    show(box.top - 2, box.step * box.fit + 4);
}
static void gfx_menu(const char *title, const char *msg, int msg_err, const Item *items, int n, int sel, const char *info)
{
    float cx = (float)W / 2, width = 900 * K;
    int z = px(96), y = px(64), two = 0;
    restore(0, H);
    logo((W - z) / 2, y, z);
    float t = (float)(y + z) + 66 * K;
    text8(title, cx, t, 40 * K, C_TEXT, 1, 0);
    t += 42 * K;
    if (msg && *msg) t = para8(msg, cx, t, 19 * K, msg_err ? C_ERROR : C_DIM, width);
    for (int i = 0; i < n; i++) if (items[i].desc && items[i].desc[0]) two = 1;
    box.h = px(two ? 68 : 54); box.step = box.h + px(10);
    box.w = px(680); box.x = (W - box.w) / 2; box.top = (int)t; box.first = 0;
    int bottom = H - px(info && slen(info) > 60 ? 200 : 158);       /* a long hint needs its lines */
    if (n * box.step > bottom - box.top + px(10)) {                 /* closer together, if that shows them all */
        int step = (bottom - box.top + px(8)) / n;
        if (step >= px(two ? 60 : 46)) { box.step = step; box.h = step - px(8); }
    }
    box.fit = (bottom - box.top + px(10)) / box.step;
    if (box.fit < 1) box.fit = 1;
    if (box.fit > n) box.fit = n;
    gfx_rows(items, n, sel);
    if (info && *info) para8(info, cx, (float)bottom + 26 * K, 15 * K, C_DIM, width);
    text8("Up and Down: choose     Enter: start     Esc: back", cx, (float)H - 34 * K, 17 * K, C_DIM, 1, 0);
    show(0, H);
}
