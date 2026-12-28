/*
 * riched.c - the rich edit control (riched20.dll RichEdit20W/A, msftedit.dll RICHEDIT50W, riched32.dll RICHEDIT) as far as setup
 * programs, licence pages and log windows need it: text in one font and colour. It is the EDIT control with the messages of the rich
 * one on top: streams (RTF comes in as its text; the way out is text, or RTF without formatting), EM_SETTEXTEX and EM_GETTEXTEX,
 * selections and ranges, a background colour, EM_SETCHARFORMAT for the whole text. Formatting of parts of the text, pictures, OLE objects
 * and the Text Object Model are not there: their messages answer 0.
 * Positions count a line end as one character, as rich edit does; the EDIT control below counts two.
 */
#include "../../gui/user/u.h"
#include "../../comctl32/user/cc.h"
#include "../rtf.h"
#define U_(n) (0x400 + (n))
typedef struct { u32 bg, fg; int has_bg, has_fg; u32 events; HFONT font; LONG height; wchar face[32]; u32 effects; } rich;
static WNDPROC edit;
static HFONT CreateFontIndirectW(const LOGFONTW *l) { HFONT (WINAPI *f)(const LOGFONTW *) = find_export(find_dll("gdi32.dll"), "CreateFontIndirectW"); return f ? f(l) : NULL; }
static void DeleteObject(HFONT o) { BOOL (WINAPI *f)(HFONT) = find_export(find_dll("gdi32.dll"), "DeleteObject"); if (f) f(o); }
static BOOL IsClipboardFormatAvailable(UINT c) { BOOL (WINAPI *f)(UINT) = find_export(find_dll("user32.dll"), "IsClipboardFormatAvailable"); return f && f(c); }
#define CALL(m, w, l) edit(h, m, (WPARAM)(w), (LPARAM)(l))
static const wchar prop[] = { 'P', 'o', 'r', 't', 'a', 'l', 's', 'R', 'i', 'c', 'h', 0 };
typedef HANDLE (WINAPI *gp_fn)(HWND, const wchar *); typedef BOOL (WINAPI *sp_fn)(HWND, const wchar *, HANDLE); typedef HANDLE (WINAPI *rp_fn)(HWND, const wchar *);
static rich *of(HWND h) { static gp_fn gp; if (!gp) gp = (gp_fn)find_export(find_dll("user32.dll"), "GetPropW"); return gp ? (rich *)gp(h, prop) : NULL; }
/* controls.c asks for the colours of an edit control that is one of ours */
int rich_colours(HWND h, u32 *bg, u32 *fg) { rich *r = edit ? of(h) : NULL; if (!r) return 0; *bg = r->has_bg ? r->bg : 0xFFFFFF; *fg = r->has_fg ? r->fg : 0; return 1; }

/* the text as it is in the control; n: its length. To be freed */
static wchar *all(HWND h, int *n) { const int l = (int)CALL(WM_GETTEXTLENGTH, 0, 0); wchar *s = proc_alloc((size_t)(l + 1) * 2); if (!s) return NULL; s[0] = 0; *n = (int)CALL(WM_GETTEXT, l + 1, s); return s; }
static int to_edit(const wchar *s, int n, int p) { if (p < 0) return n; int i = 0; for (; i < n && p > 0; i++, p--) if (s[i] == '\r' && i + 1 < n && s[i + 1] == '\n') i++; return i; }
static int to_rich(const wchar *s, int n, int p) { int c = 0; for (int i = 0; i < p && i < n; i++) if (!(s[i] == '\n' && i && s[i - 1] == '\r')) c++; return c; }
static void get_sel(HWND h, LONG *a, LONG *b) { DWORD x = 0, y = 0; int n; CALL(0xB0, &x, &y); wchar *s = all(h, &n); if (!s) { *a = *b = 0; return; } *a = to_rich(s, n, (int)x); *b = to_rich(s, n, (int)y); proc_free(s); }
static void set_sel(HWND h, LONG a, LONG b) { int n; wchar *s = all(h, &n); if (!s) return; CALL(0xB1, to_edit(s, n, a), b < 0 ? -1 : to_edit(s, n, b)); proc_free(s); }

typedef struct { wchar *s; int n, cap; } out;
static void put(void *x, unsigned short c) { out *o = x; if (o->n + 2 > o->cap) { const int k = o->cap * 2 + 512; wchar *p = proc_realloc(o->s, (size_t)k * 2); if (!p) return; o->s = p; o->cap = k; } o->s[o->n++] = c; o->s[o->n] = 0; }
static void put_nl(out *o, wchar c, wchar *last) { if (c == '\n' && *last != '\r') put(o, '\r'); if (*last == '\r' && c != '\n') put(o, '\n'); put(o, c); *last = c; }
static unsigned short high(unsigned char c) { static int (WINAPI *mb)(u32, u32, const char *, int, wchar *, int); wchar w = c; if (!mb) mb = find_export(find_dll("kernel32.dll"), "MultiByteToWideChar"); const char a = (char)c; if (mb) mb(1252, 0, &a, 1, &w, 1); return w; }
static int is_rtf(const u8 *b, size_t n) { return n > 5 && b[0] == '{' && b[1] == '\\' && b[2] == 'r' && b[3] == 't' && b[4] == 'f'; }
/* bytes -> text with \r\n line ends */
static void decode(const u8 *b, size_t n, int rtf, int uni, u32 cp, out *o)
{
    wchar last = 0;
    put(o, 0); o->n = 0;
    if (rtf) { rtf_plain(b, n, put, o, high); return; }
    if (uni) { for (size_t i = 0; i + 1 < n; i += 2) put_nl(o, (wchar)(b[i] | b[i + 1] << 8), &last); }
    else {
        int (WINAPI *mb)(u32, u32, const char *, int, wchar *, int) = find_export(find_dll("kernel32.dll"), "MultiByteToWideChar");
        const int k = n && mb ? mb(cp, 0, (const char *)b, (int)n, NULL, 0) : 0; wchar *w = proc_alloc((size_t)(k + 1) * 2);
        if (w && k) { mb(cp, 0, (const char *)b, (int)n, w, k); for (int i = 0; i < k; i++) put_nl(o, w[i], &last); }
        proc_free(w);
    }
    if (last == '\r') put(o, '\n');
}
static void place(HWND h, const wchar *s, int selection) { if (selection) CALL(0xC2, 0, s); else { CALL(WM_SETTEXT, 0, s); CALL(0xB1, 0, 0); } }
#pragma pack(push, 4)
typedef struct { uptr cookie; DWORD err; DWORD (WINAPI *cb)(uptr, u8 *, LONG, LONG *); } EDITSTREAM_;
#pragma pack(pop)
static LRESULT stream_in(HWND h, UINT f, EDITSTREAM_ *es)
{
    u8 *b = NULL; size_t n = 0, cap = 0; out o = { 0 };
    if (!es || !es->cb) return 0;
    es->err = 0;
    for (;;) {
        LONG got = 0;
        if (n + 8192 > cap) { u8 *q = proc_realloc(b, cap = cap * 2 + 16384); if (!q) { es->err = 8; break; } b = q; }
        if ((es->err = es->cb(es->cookie, b + n, 8192, &got)) || got <= 0) break;
        n += (size_t)(got > 8192 ? 8192 : got);
        if (n > 32u << 20) break;
    }
    decode(b, n, (f & 2) && is_rtf(b, n), !(f & 2) && (f & 0x10), 0, &o);
    if (o.s) place(h, o.s, (f & 0x8000) != 0);
    const int k = o.n; proc_free(o.s); proc_free(b);
    return k;
}
static LRESULT stream_out(HWND h, UINT f, EDITSTREAM_ *es)
{
    int n; if (!es || !es->cb) return 0;
    wchar *s = all(h, &n), *p = s; if (!s) return 0;
    if (f & 0x8000) { DWORD a = 0, b = 0; CALL(0xB0, &a, &b); if ((int)b > n) b = (DWORD)n; if (a > b) a = b; p = s + a; n = (int)(b - a); }
    u8 *o = proc_alloc((size_t)n * 10 + 200); size_t k = 0;
    if (!o) { proc_free(s); return 0; }
    if (f & 2) {
        static const char hd[] = "{\\rtf1\\ansi\\uc1{\\fonttbl{\\f0 Segoe UI;}}\\f0\\fs18 "; memcpy(o, hd, sizeof hd - 1); k = sizeof hd - 1;
        for (int i = 0; i < n; i++) { const wchar c = p[i]; if (c == '\r') continue; if (c == '\n') k += (size_t)fmt_snprintf((char *)o + k, 12, "\\par\r\n"); else if (c == '\\' || c == '{' || c == '}') { o[k++] = '\\'; o[k++] = (u8)c; } else if (c < 128) o[k++] = (u8)c; else k += (size_t)fmt_snprintf((char *)o + k, 12, "\\u%d?", (int)(s16)c); }
        o[k++] = '}';
    } else if (f & 0x10) { memcpy(o, p, (size_t)n * 2); k = (size_t)n * 2; }
    else { int (WINAPI *wm)(u32, u32, const wchar *, int, char *, int, const char *, BOOL *) = find_export(find_dll("kernel32.dll"), "WideCharToMultiByte"); k = n && wm ? (size_t)wm(0, 0, p, n, (char *)o, n * 4, NULL, NULL) : 0; }
    es->err = 0;
    for (size_t at = 0; at < k; ) { LONG got = 0; const LONG z = k - at > 4096 ? 4096 : (LONG)(k - at); if ((es->err = es->cb(es->cookie, o + at, z, &got)) || got <= 0) break; at += (size_t)got; }
    proc_free(o); proc_free(s);
    return (LRESULT)k;
}
/* CHARFORMATW: cbSize, mask, effects, yHeight (twips), yOffset, colour, charset, pitch, face[32]; the ANSI one has a narrow face */
static int char_format(HWND h, rich *r, const u8 *c, int ansi)
{
    const u32 size = *(const u32 *)c, mask = *(const u32 *)(c + 4); int font = 0;
    if (size < 60) return 0;
    if (mask & 0x40000000) { r->has_fg = !(*(const u32 *)(c + 8) & 0x40000000); const u32 v = *(const u32 *)(c + 20); r->fg = (v & 0xFF) << 16 | (v & 0xFF00) | (v >> 16 & 0xFF); }
    if (mask & 0x80000000) { r->height = *(const LONG *)(c + 12); font = 1; }
    if (mask & 0x20000000) { if (ansi) a2w((const char *)c + 26, r->face, 32); else memcpy(r->face, c + 26, 64); r->face[31] = 0; font = 1; }
    if (mask & 0xF) { r->effects = (r->effects & ~(mask & 0xF)) | (*(const u32 *)(c + 8) & mask & 0xF); font = 1; }
    if (font) {
        LOGFONTW l; HFONT old = r->font; HFONT cur = (HFONT)CALL(WM_GETFONT, 0, 0); memset(&l, 0, sizeof l); if (!cur || !GetObjectW(cur, sizeof l, &l)) l.lfHeight = -12;
        if (r->height > 0) l.lfHeight = -(r->height * 96 / 1440);
        if (r->face[0]) memcpy(l.lfFaceName, r->face, 64);
        l.lfWeight = r->effects & 1 ? 700 : 400; l.lfItalic = (r->effects & 2) != 0; l.lfUnderline = (r->effects & 4) != 0; l.lfStrikeOut = (r->effects & 8) != 0;
        r->font = CreateFontIndirectW(&l); if (r->font) CALL(WM_SETFONT, r->font, 1);
        if (old) DeleteObject(old);
    }
    InvalidateRect(h, NULL, TRUE);
    return 1;
}
static LRESULT find(HWND h, UINT f, u8 *p, int wide, int ex)        /* FINDTEXT(EX): range, text, found range */
{
    LONG *g = (LONG *)p; int n, r = -1; wchar *s = all(h, &n), t[300]; const void *q = *(void **)(p + 8);
    if (!s || !q) { proc_free(s); return -1; }
    if (wide) wcpy(t, q, 300); else a2w(q, t, 300);
    const int k = wlen(t), down = f & 1, a = to_edit(s, n, g[0]), b = to_edit(s, n, g[1]), lo = a < b ? a : b, hi = a < b ? b : a;
#define SAME(i) ({ int j_ = 0; for (; j_ < k; j_++) { wchar x = s[(i) + j_], y = t[j_]; if (!(f & 4)) { if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; } if (x != y) break; } j_ == k; })
    if (k) { if (down) { for (int i = lo; i + k <= hi && r < 0; i++) if (SAME(i)) r = i; } else for (int i = hi - k; i >= lo && r < 0; i--) if (SAME(i)) r = i; }
#undef SAME
    const int e = r < 0 ? -1 : to_rich(s, n, r); if (ex) { g += 2 + sizeof(void *) / 4; g[0] = e; g[1] = e < 0 ? -1 : e + k; }
    proc_free(s);
    return e;
}
static int copy_out(const wchar *s, int n, void *to, int max, int wide, u32 cp)     /* with one \r for a line end; returns the length */
{
    int k = 0; if (max <= 0 || !to) return 0;
    if (wide) { wchar *o = to; for (int i = 0; i < n && k < max - 1; i++) if (!(s[i] == '\n' && i && s[i - 1] == '\r')) o[k++] = s[i]; o[k] = 0; return k; }
    wchar *t = proc_alloc((size_t)(n + 1) * 2); if (!t) return 0;
    for (int i = 0; i < n; i++) if (!(s[i] == '\n' && i && s[i - 1] == '\r')) t[k++] = s[i];
    int (WINAPI *wm)(u32, u32, const wchar *, int, char *, int, const char *, BOOL *) = find_export(find_dll("kernel32.dll"), "WideCharToMultiByte");
    int m = k && wm ? wm(cp, 0, t, k, to, max - 1, NULL, NULL) : 0; ((char *)to)[m > 0 ? m : 0] = 0;
    proc_free(t);
    return m;
}
static LRESULT rich_msg(HWND h, UINT msg, WPARAM wp, LPARAM lp, int ansi)
{
    rich *r = of(h);
    switch (msg) {
    case WM_NCCREATE: { sp_fn sp = (sp_fn)find_export(find_dll("user32.dll"), "SetPropW"); r = proc_alloc(sizeof *r); if (!r || !sp) return 0; memset(r, 0, sizeof *r); sp(h, prop, (HANDLE)r); const LRESULT k = CALL(msg, wp, lp); CALL(0xC5, 32767, 0); return k; }
    case WM_NCDESTROY: { rp_fn rp = (rp_fn)find_export(find_dll("user32.dll"), "RemovePropW"); const LRESULT k = CALL(msg, wp, lp); if (rp) rp(h, prop); if (r && r->font) DeleteObject(r->font); proc_free(r); return k; }
    }
    if (!r) return CALL(msg, wp, lp);
    switch (msg) {
    case WM_SETTEXT: {                                         /* a text that begins with {\rtf is a document */
        if (!lp) break;
        const wchar *s = (const wchar *)lp; if (!(s[0] == '{' && s[1] == '\\' && s[2] == 'r' && s[3] == 't' && s[4] == 'f')) break;
        const int n = wlen(s); u8 *b = proc_alloc((size_t)n + 1); out o = { 0 }; if (!b) return 0;
        for (int i = 0; i < n; i++) b[i] = (u8)s[i];
        decode(b, (size_t)n, 1, 0, 0, &o); if (o.s) place(h, o.s, 0); proc_free(o.s); proc_free(b);
        return 1; }
    case U_(37): return IsClipboardFormatAvailable(13) || IsClipboardFormatAvailable(1);              /* EM_CANPASTE */
    case U_(52): if (lp) get_sel(h, (LONG *)lp, (LONG *)lp + 1); return 0;                            /* EM_EXGETSEL */
    case U_(53): CALL(0xC5, lp ? lp : 65536, 0); return 0;                                            /* EM_EXLIMITTEXT */
    case U_(54): { int n; wchar *s = all(h, &n); if (!s) return 0; const LRESULT k = CALL(0xC9, (int)lp < 0 ? -1 : to_edit(s, n, (int)lp), 0); proc_free(s); return k; }      /* EM_EXLINEFROMCHAR */
    case U_(55): if (lp) { set_sel(h, ((LONG *)lp)[0], ((LONG *)lp)[1]); LONG a, b; get_sel(h, &a, &b); return b; } return 0;       /* EM_EXSETSEL */
    case 0xB1: set_sel(h, (LONG)wp, (LONG)lp); return 0;
    case 0xB0: { LONG a, b; get_sel(h, &a, &b); if (wp) *(DWORD *)wp = (DWORD)a; if (lp) *(DWORD *)lp = (DWORD)b; return (LRESULT)((u32)(u16)a | (u32)(u16)b << 16); }
    case 0xBB: { int n; const LRESULT k = CALL(msg, wp, lp); wchar *s = all(h, &n); if (!s) return k; const LRESULT q = k < 0 ? k : to_rich(s, n, (int)k); proc_free(s); return q; }      /* EM_LINEINDEX */
    case U_(56): case U_(79): return lp ? find(h, (UINT)wp, (u8 *)lp, !ansi, msg == U_(79)) : -1;      /* EM_FINDTEXT(EX) */
    case U_(123): case U_(124): return lp ? find(h, (UINT)wp, (u8 *)lp, 1, msg == U_(124)) : -1;
    case U_(58): {                                             /* EM_GETCHARFORMAT: one format for all */
        u8 *c = (u8 *)lp; if (!c || *(u32 *)c < 60) return 0;
        LOGFONTW l; memset(&l, 0, sizeof l); HFONT f = (HFONT)CALL(WM_GETFONT, 0, 0); if (!f || !GetObjectW(f, sizeof l, &l)) { l.lfHeight = -12; l.lfWeight = 400; }
        *(u32 *)(c + 4) = 0xE000000F; *(u32 *)(c + 8) = (l.lfWeight >= 600 ? 1u : 0) | (l.lfItalic ? 2u : 0) | (l.lfUnderline ? 4u : 0) | (l.lfStrikeOut ? 8u : 0) | (r->has_fg ? 0 : 0x40000000u); *(LONG *)(c + 12) = (l.lfHeight < 0 ? -l.lfHeight : l.lfHeight) * 15;
        *(LONG *)(c + 16) = 0; *(u32 *)(c + 20) = (r->fg & 0xFF) << 16 | (r->fg & 0xFF00) | (r->fg >> 16 & 0xFF); c[24] = l.lfCharSet; c[25] = l.lfPitchAndFamily;
        if (ansi) w2a(l.lfFaceName, (char *)c + 26, 32); else if (*(u32 *)c >= 92) memcpy(c + 26, l.lfFaceName, 64);
        return 0xE000000F; }
    case U_(68): {                                             /* EM_SETCHARFORMAT: the whole text; of a part of it only if that is everything */
        if (!lp) return 0;
        if ((wp & 1) && !(wp & 4)) { DWORD a = 0, b = 0; CALL(0xB0, &a, &b); if (a || (int)b < (int)CALL(WM_GETTEXTLENGTH, 0, 0)) return 0; }
        return char_format(h, r, (const u8 *)lp, ansi); }
    case U_(59): return r->events;
    case U_(69): { const u32 o = r->events; r->events = (u32)lp; return o; }
    case U_(62): { DWORD a = 0, b = 0; int n; CALL(0xB0, &a, &b); wchar *s = all(h, &n); if (!s || !lp) { proc_free(s); return 0; } if ((int)b > n) b = (DWORD)n; if (a > b) a = b; const int k = copy_out(s + a, (int)(b - a), (void *)lp, 0x7FFFFFFF, !ansi, 0); proc_free(s); return k; }       /* EM_GETSELTEXT */
    case U_(75): { LONG *t = (LONG *)lp; int n; if (!t) return 0; wchar *s = all(h, &n); if (!s) return 0; const int a = to_edit(s, n, t[0]), b = to_edit(s, n, t[1]); const int k = b > a ? copy_out(s + a, b - a, *(void **)(t + 2), 0x7FFFFFFF, !ansi, 0) : 0; proc_free(s); return k; }      /* EM_GETTEXTRANGE */
    case U_(66): { DWORD a = 0, b = 0; CALL(0xB0, &a, &b); return a == b ? 0 : b - a > 1 ? 1 | 4 : 1; }                       /* EM_SELECTIONTYPE */
    case U_(67): { const u32 o = r->has_bg ? r->bg : 0xFFFFFF; r->has_bg = !wp; r->bg = ((u32)lp & 0xFF) << 16 | ((u32)lp & 0xFF00) | ((u32)lp >> 16 & 0xFF); InvalidateRect(h, NULL, TRUE); return (LRESULT)((o & 0xFF) << 16 | (o & 0xFF00) | (o >> 16 & 0xFF)); }
    case U_(73): return stream_in(h, (UINT)wp, (EDITSTREAM_ *)lp);
    case U_(74): return stream_out(h, (UINT)wp, (EDITSTREAM_ *)lp);
    case U_(94): {                                             /* EM_GETTEXTEX: cb, flags, codepage */
        const DWORD *g = (const DWORD *)wp; int n; if (!g || !lp) return 0; wchar *s = all(h, &n), *p = s; if (!s) return 0;
        if (g[1] & 2) { DWORD a = 0, b = 0; CALL(0xB0, &a, &b); if ((int)b > n) b = (DWORD)n; if (a > b) a = b; p = s + a; n = (int)(b - a); }
        int k;
        if (g[1] & 1) { if (g[2] == 1200) { const int z = (int)(g[0] / 2) - 1; k = z < 0 ? 0 : n < z ? n : z; if (z >= 0) { memcpy((void *)lp, p, (size_t)k * 2); ((wchar *)lp)[k] = 0; } } else { int (WINAPI *wm)(u32, u32, const wchar *, int, char *, int, const char *, BOOL *) = find_export(find_dll("kernel32.dll"), "WideCharToMultiByte"); k = n && wm && g[0] ? wm(g[2], 0, p, n, (char *)lp, (int)g[0] - 1, NULL, NULL) : 0; if (g[0]) ((char *)lp)[k > 0 ? k : 0] = 0; } }
        else k = copy_out(p, n, (void *)lp, g[2] == 1200 ? (int)(g[0] / 2) : (int)g[0], g[2] == 1200, g[2]);
        proc_free(s);
        return k; }
    case U_(95): {                                             /* EM_GETTEXTLENGTHEX: flags, codepage */
        const DWORD *g = (const DWORD *)wp; int n; if (!g) return 0; wchar *s = all(h, &n); if (!s) return 0;
        int k = g[0] & 1 ? n : to_rich(s, n, n);
        if (g[1] != 1200 && !(g[0] & 8)) { int (WINAPI *wm)(u32, u32, const wchar *, int, char *, int, const char *, BOOL *) = find_export(find_dll("kernel32.dll"), "WideCharToMultiByte"); if (n && wm) k = wm(g[1], 0, s, n, NULL, 0, NULL, NULL) - (n - k); }
        else if (g[0] & 16) k *= 2;
        proc_free(s);
        return k; }
    case U_(97): {                                             /* EM_SETTEXTEX: flags, codepage */
        const DWORD *g = (const DWORD *)wp; out o = { 0 }; if (!g) return 0; const u8 *b = (const u8 *)lp; size_t n = 0;
        if (b) { if (g[1] == 1200) { while (((const wchar *)b)[n]) n++; n *= 2; } else while (b[n]) n++; }
        decode(b, n, b && is_rtf(b, n), g[1] == 1200, g[1], &o); if (o.s) place(h, o.s, (g[0] & 2) != 0);
        proc_free(o.s);
        return 1; }
    case U_(78): return 0;
    case U_(77): return 0;
    case U_(90): return 1 | 8 | 32;                            /* EM_GETTEXTMODE: plain text, multi level undo, multiple code pages */
    case U_(89): case U_(91): case U_(120): case U_(70): return msg == U_(120) || msg == U_(70);                             /* accepted, without an effect */
    case U_(63): case U_(65): case U_(71): case U_(72): case U_(60): case U_(61): case U_(57): case U_(96): return 0;
    }
    return CALL(msg, wp, lp);
}
static LRESULT WINAPI RichWProc(HWND h, UINT m, WPARAM w, LPARAM l) { return rich_msg(h, m, w, l, 0); }
static LRESULT WINAPI RichAProc(HWND h, UINT m, WPARAM w, LPARAM l) { return rich_msg(h, m, w, l, 1); }      /* the A class: its own messages carry narrow text; WM_SETTEXT and the like are converted by SendMessageA */
void riched_register(WNDPROC edit_proc)
{
    edit = edit_proc;
    cc_register((const wchar *)L"RichEdit20W", RichWProc, CS_DBLCLKS, 32513); cc_register((const wchar *)L"RICHEDIT50W", RichWProc, CS_DBLCLKS, 32513); cc_register((const wchar *)L"RichEdit20A", RichAProc, CS_DBLCLKS, 32513); cc_register((const wchar *)L"RICHEDIT", RichAProc, CS_DBLCLKS, 32513);
}
static long WINAPI CreateTextServices(void *outer, void *host, void **out) { (void)outer; (void)host; if (out) *out = NULL; return (long)0x80004001; }     /* the windowless control: not here */
static const export_t ex[] = { { "CreateTextServices", (void *)CreateTextServices }, { NULL, NULL } };
USER_DLL(riched20, "riched20.dll", ex);
USER_DLL(riched32, "riched32.dll", ex);
USER_DLL(msftedit, "msftedit.dll", ex);
