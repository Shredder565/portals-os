/*
 * dates.c - comctl32's SysMonthCal32, SysDateTimePick32, SysIPAddress32, msctls_hotkey32, SysLink, ComboBoxEx32.
 *
 * Month calendar: one month, single and range selection, week numbers, today's circle, days in bold (MCS_DAYSTATE).
 * Date and time picker: every part of the format is edited with the arrow keys and digits; Alt+Down or the button opens the
 *   calendar; DTS_SHOWNONE's check box; DTS_UPDOWN's arrows. Custom "X" fields of a format show nothing.
 * ComboBoxEx: a combo box with texts; the pictures of its items are kept and handed back, not drawn.
 * SysAnimate32: AVI clips cannot be opened (ACM_OPEN answers FALSE).
 */
#include "cc.h"

typedef struct { u16 y, mo, wd, d, h, mi, s, ms; } STIME;
#define KFN(name) find_export(find_dll("kernel32.dll"), name)
static int leap(int y) { return !(y % 4) && (y % 100 || !(y % 400)); }
static int mdays(int y, int m) { static const u8 d[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 }; return m == 2 && leap(y) ? 29 : d[(m - 1 + 12) % 12]; }
static int serial(int y, int m, int d) { y -= m <= 2; const int e = y / 400, yo = y - e * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1; return e * 146097 + yo * 365 + yo / 4 - yo / 100 + doy; }      /* days; 0 = 1 March 0000 */
static void from_serial(int n, STIME *t)
{
    const int e = n / 146097, doe = n - e * 146097, yo = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yo + yo / 4 - yo / 100), mp = (5 * doy + 2) / 153;
    t->d = (u16)(doy - (153 * mp + 2) / 5 + 1); t->mo = (u16)(mp < 10 ? mp + 3 : mp - 9); t->y = (u16)(yo + e * 400 + (t->mo <= 2)); t->wd = (u16)((n + 3) % 7);
}
static int ser(const STIME *t) { return serial(t->y, t->mo, t->d); }
static void now(STIME *t) { static void (WINAPI *f)(STIME *); if (!f) f = (void (WINAPI *)(STIME *))KFN("GetLocalTime"); memset(t, 0, sizeof *t); if (f) f(t); }
static int valid(const STIME *t) { return t->y >= 1601 && t->y <= 9999 && t->mo >= 1 && t->mo <= 12 && t->d >= 1 && t->d <= mdays(t->y, t->mo); }
static void date_text(const STIME *t, const wchar *f, wchar *o, int n) { static int (WINAPI *g)(u32, DWORD, const STIME *, const wchar *, wchar *, int); if (!g) g = (int (WINAPI *)(u32, DWORD, const STIME *, const wchar *, wchar *, int))KFN("GetDateFormatW"); o[0] = 0; if (g) g(0x400, 0, t, f, o, n); }
static void time_text(const STIME *t, const wchar *f, wchar *o, int n) { static int (WINAPI *g)(u32, DWORD, const STIME *, const wchar *, wchar *, int); if (!g) g = (int (WINAPI *)(u32, DWORD, const STIME *, const wchar *, wchar *, int))KFN("GetTimeFormatW"); o[0] = 0; if (g) g(0x400, 0, t, f, o, n); }
static int loc_info(int what, wchar *o, int n) { static int (WINAPI *g)(u32, DWORD, wchar *, int); if (!g) g = (int (WINAPI *)(u32, DWORD, wchar *, int))KFN("GetLocaleInfoW"); o[0] = 0; return g ? g(0x400, (DWORD)what, o, n) : 0; }

/* ==== SysMonthCal32 ============================================================= */
typedef struct { int y, m, a, b, anchor, today, max, first, fixed_first, hot, lo, hi, haslo, hashi, delta, drag; u32 bold[3]; } mcal;
#define MC_SIDE 6
static void mc_cell(HWND h, int *cw, int *ch, int *top) { HDC dc = GetDC(h); const int f = pd_widths(dc)[95], w = cc_text_w(dc, (const wchar *)L"00", 2); ReleaseDC(h, dc); *cw = w + 14; *ch = f + 8; *top = 2 * f + 24; }
static int mc_start(const mcal *t) { const int s = serial(t->y, t->m, 1); return s - ((s + 2 - t->first) % 7 + 7) % 7; }       /* the first day shown; t->first: 0 = Monday; (s + 2) % 7: 0 = Monday */
static void mc_need(HWND h, const wnd_info *wi, RECT *r) { int cw, ch, top; mc_cell(h, &cw, &ch, &top); r->left = r->top = 0; r->right = cw * (wi->style & 4 ? 8 : 7) + 2 * MC_SIDE; r->bottom = top + 6 * ch + (wi->style & 0x10 ? MC_SIDE : ch + 8); }
static void mc_range(const mcal *t, STIME *st) { from_serial(t->a, st); from_serial(t->b, st + 1); }
static void mc_tell(HWND h, mcal *t, int code) { struct { NMHDR hdr; STIME s[2]; } n; memset(&n, 0, sizeof n); mc_range(t, n.s); cc_notify(h, code, &n.hdr); }
static void mc_bold(HWND h, mcal *t, const wnd_info *wi)
{
    if (!(wi->style & 1)) return;
    struct { NMHDR hdr; STIME s; int n; u32 *st; } n; u32 v[3] = { 0, 0, 0 };
    memset(&n, 0, sizeof n); from_serial(serial(t->m == 1 ? t->y - 1 : t->y, t->m == 1 ? 12 : t->m - 1, 1), &n.s); n.n = 3; n.st = v;
    cc_notify(h, -747, &n.hdr);
    if (n.st) memcpy(t->bold, n.st, sizeof t->bold);
}
static void mc_show(HWND h, mcal *t, const wnd_info *wi, int y, int m) { while (m < 1) { m += 12; y--; } while (m > 12) { m -= 12; y++; } if (y < 1601 || y > 9999) return; if (y == t->y && m == t->m) return; t->y = y; t->m = m; mc_bold(h, t, wi); cc_inval(h); }
static int mc_ok(const mcal *t, int s) { return !(t->haslo && s < t->lo) && !(t->hashi && s > t->hi); }
static void mc_paint(HWND h, mcal *t, const wnd_info *wi)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    int cw, ch, top;
    mc_cell(h, &cw, &ch, &top);
    const int fh = pd_widths(dc)[95], left = MC_SIDE + (wi->style & 4 ? cw : 0), W = left + 7 * cw + MC_SIDE;
    pd_fill(dc, 0, 0, wi->client_cx, wi->client_cy, 0xFFFFFF);
    STIME q; wchar s[80];
    from_serial(serial(t->y, t->m, 1), &q);
    date_text(&q, (const wchar *)L"MMMM yyyy", s, 80);
    pd_text(dc, (W - cc_text_w(dc, s, 80)) / 2, 8, TH_CTRL_TEXT, s, wlen(s));
    for (int k = 0; k < 2; k++) { const float x = k ? (float)W - 18 : 14, y = 8 + (float)fh / 2, d = k ? 4 : -4; const u32 c = t->hot == -10 - k ? TH_ACCENT : 0x5A4A3E; pd_line(dc, x, y - 5, x + d, y, c); pd_line(dc, x + d, y, x, y + 5, c); }
    for (int i = 0; i < 7; i++) { loc_info(0x31 + (i + t->first) % 7, s, 80); s[2] = 0; pd_text(dc, left + i * cw + (cw - cc_text_w(dc, s, 2)) / 2, 16 + fh, 0x8F8277, s, wlen(s)); }       /* LOCALE_SABBREVDAYNAME1.. */
    pd_fill(dc, left, top - 3, left + 7 * cw, top - 2, 0xE6DDD3);
    const int st = mc_start(t);
    for (int i = 0; i < 42; i++) {
        const int n = st + i, x = left + i % 7 * cw, y = top + i / 7 * ch;
        from_serial(n, &q);
        const int in = q.mo == t->m, sel = n >= t->a && n <= t->b;
        if (sel) pd_round(dc, PD_FILL_ROUND, x + 1, y + 1, x + cw - 1, y + ch - 1, 4, TH_ACCENT);
        else if (t->hot == i) pd_round(dc, PD_FILL_ROUND, x + 1, y + 1, x + cw - 1, y + ch - 1, 4, 0xF1E9E0);
        if (n == t->today && !(wi->style & 8)) pd_round(dc, PD_FRAME_ROUND, x + 1, y + 1, x + cw - 1, y + ch - 1, 4, TH_ACCENT_DARK);
        s[0] = q.d >= 10 ? (wchar)('0' + q.d / 10) : (wchar)('0' + q.d); s[1] = q.d >= 10 ? (wchar)('0' + q.d % 10) : 0; s[2] = 0;
        const int tx = x + (cw - cc_text_w(dc, s, 2)) / 2; const u32 c = sel ? 0xFFFFFF : !mc_ok(t, n) ? 0xDDD5CC : in ? TH_CTRL_TEXT : 0xB0A69C;
        pd_text(dc, tx, y + 4, c, s, wlen(s));
        const int mi = (q.y * 12 + q.mo) - (t->y * 12 + t->m) + 1;
        if (mi >= 0 && mi < 3 && t->bold[mi] >> (q.d - 1) & 1) pd_text(dc, tx + 1, y + 4, c, s, wlen(s));
        if (wi->style & 4 && !(i % 7)) {                       /* the week that holds this row's Thursday */
            STIME th; from_serial(n + ((3 - t->first) % 7 + 7) % 7, &th);
            const int wk = (ser(&th) - serial(th.y, 1, 1)) / 7 + 1;
            s[0] = (wchar)('0' + wk / 10); s[1] = (wchar)('0' + wk % 10); s[2] = 0; pd_text(dc, MC_SIDE + 6, y + 4, 0x8F8277, s[0] == '0' ? s + 1 : s, wlen(s[0] == '0' ? s + 1 : s));
        }
    }
    if (!(wi->style & 0x10)) { from_serial(t->today, &q); wchar f[80]; loc_info(0x1F, f, 80); date_text(&q, f, s, 80); pd_round(dc, PD_FRAME_ROUND, left + 4, top + 6 * ch + 5, left + cw - 4, top + 7 * ch, 3, TH_ACCENT_DARK); pd_text(dc, left + cw + 4, top + 6 * ch + 4, TH_CTRL_TEXT, s, wlen(s)); }
    EndPaint(h, &ps);
}
/* 0..41 a day, -10 back, -11 on, -12 today, -1 nothing */
static int mc_hit(HWND h, const wnd_info *wi, int x, int y)
{
    int cw, ch, top; mc_cell(h, &cw, &ch, &top);
    const int left = MC_SIDE + (wi->style & 4 ? cw : 0), W = left + 7 * cw + MC_SIDE;
    if (y < ch + 4) return x < 32 ? -10 : x >= W - 32 && x < W ? -11 : -1;
    if (y >= top && y < top + 6 * ch && x >= left && x < left + 7 * cw) return (y - top) / ch * 7 + (x - left) / cw;
    return y >= top + 6 * ch && y < top + 7 * ch + 8 && !(wi->style & 0x10) && x < W ? -12 : -1;
}
static void mc_select(HWND h, mcal *t, const wnd_info *wi, int a, int b, int code)
{
    if (a > b) { const int q = a; a = b; b = q; }
    if (t->haslo && a < t->lo) a = t->lo;
    if (t->hashi && b > t->hi) b = t->hi;
    if (b - a >= t->max) { if (t->anchor == b) a = b - t->max + 1; else b = a + t->max - 1; }
    if (!(wi->style & 2)) a = b;
    const int same = a == t->a && b == t->b;
    t->a = a; t->b = b;
    STIME q; from_serial(b, &q);
    if (code) mc_show(h, t, wi, q.y, q.mo);
    if (!same) { cc_inval(h); if (code) mc_tell(h, t, -749); }  /* MCN_SELCHANGE */
    if (code == 2) mc_tell(h, t, -746);                        /* MCN_SELECT: the user has chosen */
}
static LRESULT WINAPI MonthProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    mcal *t = ctl_state(h, sizeof(mcal));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    STIME *st = (STIME *)lp;
    const int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
    int i;
    switch (msg) {
    case WM_CREATE: { STIME q; now(&q); t->today = t->a = t->b = t->anchor = ser(&q); t->y = q.y; t->m = q.mo; t->max = 7; t->hot = -1; wchar f[8]; loc_info(0x100C, f, 8); t->first = f[0] >= '0' && f[0] <= '6' ? f[0] - '0' : 0; mc_bold(h, t, &wi); return 0; }      /* LOCALE_IFIRSTDAYOFWEEK */
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: mc_paint(h, t, &wi); return 0;
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); cc_inval(h); return 0;
    case WM_GETDLGCODE: return 1;
    case WM_MOUSEMOVE:
        i = mc_hit(h, &wi, x, y);
        if (t->drag && i >= 0) { mc_select(h, t, &wi, t->anchor, mc_start(t) + i, 1); return 0; }
        if (i != t->hot) { t->hot = i; InvalidateRect(h, NULL, FALSE); }
        return 0;
    case WM_LBUTTONDOWN:
        if (wi.style & WS_TABSTOP) SetFocus(h);
        i = mc_hit(h, &wi, x, y);
        if (i == -10 || i == -11) { mc_show(h, t, &wi, t->y, t->m + (i == -11 ? 1 : -1) * (t->delta ? t->delta : 1)); return 0; }
        if (i == -12) { t->anchor = t->today; if (mc_ok(t, t->today)) mc_select(h, t, &wi, t->today, t->today, 2); return 0; }
        if (i >= 0 && mc_ok(t, mc_start(t) + i)) { const int n = mc_start(t) + i; if (!(cc_key(VK_SHIFT) && wi.style & 2)) t->anchor = n; t->drag = (wi.style & 2) != 0; if (t->drag) SetCapture(h); mc_select(h, t, &wi, t->anchor, n, t->drag ? 1 : 2); }
        return 0;
    case WM_LBUTTONUP: if (t->drag) { t->drag = 0; ReleaseCapture(); mc_tell(h, t, -746); } return 0;
    case WM_MOUSEWHEEL: mc_show(h, t, &wi, t->y, t->m + ((short)(wp >> 16) > 0 ? -1 : 1)); return 0;
    case WM_KEYDOWN: {
        const int e = t->anchor == t->a ? t->b : t->a; STIME q; int n;
        from_serial(e, &q);
        switch (wp) {
        case VK_LEFT: n = e - 1; break; case VK_RIGHT: n = e + 1; break; case VK_UP: n = e - 7; break; case VK_DOWN: n = e + 7; break;
        case VK_HOME: n = serial(q.y, q.mo, 1); break; case VK_END: n = serial(q.y, q.mo, mdays(q.y, q.mo)); break;
        case VK_PRIOR: case VK_NEXT: { int m = q.mo + (wp == VK_NEXT ? 1 : -1), yy = q.y; if (m < 1) { m = 12; yy--; } if (m > 12) { m = 1; yy++; } n = serial(yy, m, q.d > mdays(yy, m) ? mdays(yy, m) : q.d); break; }
        default: return DefWindowProcW(h, msg, wp, lp);
        }
        if (!mc_ok(t, n)) return 0;
        if (!(cc_key(VK_SHIFT) && wi.style & 2)) t->anchor = n;
        mc_select(h, t, &wi, t->anchor, n, 2);
        return 0;
    }
    case 0x1001: if (!st || wi.style & 2) return FALSE; from_serial(t->a, st); return TRUE;
    case 0x1002: if (!st || wi.style & 2 || !valid(st)) return FALSE; i = ser(st); if (!mc_ok(t, i)) return FALSE; t->anchor = i; mc_select(h, t, &wi, i, i, 0); mc_show(h, t, &wi, st->y, st->mo); return TRUE;
    case 0x1003: return t->max;
    case 0x1004: if ((int)wp < 1) return FALSE; t->max = (int)wp; return TRUE;
    case 0x1005: if (!st || !(wi.style & 2)) return FALSE; mc_range(t, st); return TRUE;
    case 0x1006: if (!st || !(wi.style & 2) || !valid(st) || !valid(st + 1)) return FALSE; t->anchor = ser(st); mc_select(h, t, &wi, ser(st), ser(st + 1), 0); mc_show(h, t, &wi, st[1].y, st[1].mo); return TRUE;
    case 0x1007: { if (st) { if (wp) { from_serial(mc_start(t), st); from_serial(mc_start(t) + 41, st + 1); } else { from_serial(serial(t->y, t->m, 1), st); from_serial(serial(t->y, t->m, mdays(t->y, t->m)), st + 1); } } return wp ? 3 : 1; }
    case 0x1008: if (!lp || wp != 3) return FALSE; memcpy(t->bold, (void *)lp, sizeof t->bold); cc_inval(h); return TRUE;
    case 0x1009: if (!lp) return FALSE; mc_need(h, &wi, (RECT *)lp); return TRUE;
    case 0x100A: case 0x100B: return CLR_DEFAULT;
    case 0x100C: if (st && valid(st)) t->today = ser(st); cc_inval(h); return 0;
    case 0x100D: if (!st) return FALSE; from_serial(t->today, st); return TRUE;
    case 0x100E: {
        struct { UINT cb; POINT pt; UINT hit; STIME st; } *q = (void *)lp;
        if (!q) return 0;
        i = mc_hit(h, &wi, q->pt.x, q->pt.y);
        q->hit = i == -10 ? 0x02010003 : i == -11 ? 0x01010003 : i == -12 ? 0x30000 : i >= 0 ? 0x20001 : q->pt.y < 30 ? 0x10000 : 0x20000;
        if (i >= 0) { from_serial(mc_start(t) + i, &q->st); if (q->st.mo != t->m) q->hit |= mc_start(t) + i < serial(t->y, t->m, 1) ? 0x02000000 : 0x01000000; }
        return q->hit;
    }
    case 0x100F: i = t->first | t->fixed_first << 16; if ((int)lp >= 0 && lp < 7) { t->first = (int)lp; t->fixed_first = 1; } cc_inval(h); return i;
    case 0x1010: return t->first | t->fixed_first << 16;
    case 0x1011: i = 0; if (st) { memset(st, 0, 32); if (t->haslo) { from_serial(t->lo, st); i |= 1; } if (t->hashi) { from_serial(t->hi, st + 1); i |= 2; } } return i;
    case 0x1012: if (!st && wp) return FALSE; t->haslo = (wp & 1) && valid(st); t->hashi = (wp & 2) && valid(st + 1); if (t->haslo) t->lo = ser(st); if (t->hashi) t->hi = ser(st + 1); if (t->haslo && t->a < t->lo) t->a = t->b = t->lo; if (t->hashi && t->b > t->hi) t->a = t->b = t->hi; cc_inval(h); return TRUE;
    case 0x1013: return t->delta ? t->delta : 1;
    case 0x1014: i = t->delta; t->delta = (int)wp; return i;
    case 0x1015: { RECT r; mc_need(h, &wi, &r); return r.right; }
    case 0x1016: return 0;
    case 0x1017: return 1;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== SysDateTimePick32 ========================================================== */
typedef struct { STIME t; int none, cur, typed, hot; wchar fmt[128]; int own; HWND cal; HFONT calfont; UINT calstyle; STIME lo, hi; int haslo, hashi; } dtp;
typedef struct { char k; int n, x, w; wchar s[64]; } dfield;     /* k: the format letter, or 0 for text between */
static void dt_format(const dtp *t, const wnd_info *wi, wchar *f)
{
    if (t->own) { wcpy(f, t->fmt, 128); return; }
    loc_info((wi->style & 0xC) == 8 ? 0x1003 : wi->style & 4 && (wi->style & 0xC) != 0xC ? 0x20 : 0x1F, f, 128);
}
static int dt_fields(const dtp *t, const wnd_info *wi, HDC dc, dfield *o, int max)
{
    wchar f[128]; int n = 0, x = 8 + (wi->style & 2 ? 22 : 0);
    dt_format(t, wi, f);
    for (int i = 0; f[i] && n < max; ) {
        dfield *d = &o[n];
        memset(d, 0, sizeof *d);
        const wchar c = f[i];
        if (c < 128 && strchr("dMyhHmst", (char)c)) {
            wchar one[16]; int k = 0;
            while (f[i] == c && k < 8) { one[k++] = f[i++]; } one[k] = 0;
            d->k = (char)c; d->n = k;
            if (strchr("dMy", (char)c)) date_text(&t->t, one, d->s, 64); else time_text(&t->t, one, d->s, 64);
            if (c == 'd' && k > 2) d->k = 0;                   /* the day's name is only shown */
        } else if (c == '\'') { int k = 0; for (i++; f[i]; i++) { if (f[i] == '\'') { if (f[i + 1] != '\'') { i++; break; } i++; } if (k < 63) d->s[k++] = f[i]; } }
        else { int k = 0; while (f[i] && f[i] != '\'' && !(f[i] < 128 && strchr("dMyhHmst", (char)f[i])) && k < 63) { if (f[i] != 'X') d->s[k++] = f[i]; i++; } }
        d->x = x; d->w = cc_text_w(dc, d->s, 64); x += d->w;
        n++;
    }
    return n;
}
static void dt_tell(HWND h, dtp *t) { struct { NMHDR hdr; DWORD fl; STIME st; } n; memset(&n, 0, sizeof n); n.fl = t->none ? 1 : 0; n.st = t->t; cc_notify(h, -759, &n.hdr); }
static void dt_clamp(dtp *t)
{
    if (t->t.d > mdays(t->t.y, t->t.mo)) t->t.d = (u16)mdays(t->t.y, t->t.mo);
    if (t->haslo && ser(&t->t) < ser(&t->lo)) t->t = t->lo;
    if (t->hashi && ser(&t->t) > ser(&t->hi)) t->t = t->hi;
    STIME q; from_serial(ser(&t->t), &q); t->t.wd = q.wd;
}
static int dt_part(dtp *t, char k, int set, int v)            /* a part of the time as the format shows it; set: change it */
{
    STIME *s = &t->t; const int pm = s->h >= 12;
    if (!set) return k == 'd' ? s->d : k == 'M' ? s->mo : k == 'y' ? s->y : k == 'H' ? s->h : k == 'h' ? (s->h % 12 ? s->h % 12 : 12) : k == 'm' ? s->mi : k == 's' ? s->s : pm;
    switch (k) { case 'd': s->d = (u16)v; break; case 'M': s->mo = (u16)v; break; case 'y': s->y = (u16)v; break; case 'H': s->h = (u16)v; break; case 'h': s->h = (u16)(v % 12 + (pm ? 12 : 0)); break; case 'm': s->mi = (u16)v; break; case 's': s->s = (u16)v; break; case 't': s->h = (u16)(s->h % 12 + (v ? 12 : 0)); break; }
    return 0;
}
static void dt_limits(const dtp *t, char k, int *lo, int *hi) { *lo = k == 'd' || k == 'M' || k == 'h' ? 1 : k == 'y' ? 1601 : 0; *hi = k == 'd' ? mdays(t->t.y, t->t.mo) : k == 'M' || k == 'h' ? 12 : k == 'y' ? 9999 : k == 'H' ? 23 : k == 't' ? 1 : 59; }
static void dt_step(HWND h, dtp *t, char k, int by) { int lo, hi, v; dt_limits(t, k, &lo, &hi); v = dt_part(t, k, 0, 0) + by; if (v > hi) v = lo; if (v < lo) v = hi; dt_part(t, k, 1, v); dt_clamp(t); cc_inval(h); dt_tell(h, t); }
static void dt_close(HWND h, dtp *t) { if (t->cal) { HWND c = t->cal; t->cal = NULL; NMHDR n; DestroyWindow(c); cc_notify(h, -753, &n); cc_inval(h); } }
static void dt_open(HWND h, dtp *t, const wnd_info *wi)
{
    NMHDR n; RECT r, wr;
    if (t->cal) { dt_close(h, t); return; }
    if ((wi->style & 0xC) == 8 || wi->style & 1) return;         /* a time, or arrows */
    SYS(NtGetRect, h, 0, &wr);
    t->cal = CreateWindowExW(0x88, (const wchar *)L"SysMonthCal32", NULL, 0x80000000u | WS_BORDER | t->calstyle, wr.left, wr.bottom, 10, 10, h, NULL, NULL, NULL);
    if (!t->cal) return;
    send_msg(t->cal, WM_SETFONT, (WPARAM)(t->calfont ? t->calfont : (HFONT)send_msg(h, WM_GETFONT, 0, 0)), 0);
    send_msg(t->cal, 0x1009, 0, (LPARAM)&r);
    STIME lim[2] = { t->lo, t->hi }; send_msg(t->cal, 0x1012, (WPARAM)((t->haslo ? 1 : 0) | (t->hashi ? 2 : 0)), (LPARAM)lim);
    send_msg(t->cal, 0x1002, 0, (LPARAM)&t->t);
    RECT wa; SYS(NtMetrics, 1, 0, &wa);
    int x = wi->style & 0x20 ? wr.right - r.right - 2 : wr.left, y = wr.bottom; if (y + r.bottom > wa.bottom) y = wr.top - r.bottom - 2; if (x + r.right > wa.right) x = wa.right - r.right - 2;
    cc_setpos(t->cal, x, y, r.right + 2, r.bottom + 2, 4 | 0x10); SYS(NtShowWindow, t->cal, SW_SHOWNA); deliver_sent();
    cc_notify(h, -754, &n);
    cc_inval(h);
}
static void dt_paint(HWND h, dtp *t, const wnd_info *wi)
{
    PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
    if (!dc) return;
    const int W = wi->client_cx, H = wi->client_cy, fh = pd_widths(dc)[95], ty = (H - fh) / 2, on = !(wi->style & 0x08000000u), foc = GetFocus() == h;
    pd_fill(dc, 0, 0, W, H, TH_FACE);
    pd_round(dc, PD_FILL_ROUND, 0, 0, W, H, 4, 0xFFFFFF); pd_round(dc, PD_FRAME_ROUND, 0, 0, W, H, 4, foc ? TH_ACCENT : TH_CTRL_BORDER);
    if (wi->style & 2) { const int y = (H - 14) / 2; if (!t->none) { pd_round(dc, PD_FILL_ROUND, 7, y, 21, y + 14, 3, TH_ACCENT); pd_line(dc, 10, (float)y + 7, 13, (float)y + 10, 0xFFFFFF); pd_line(dc, 13, (float)y + 10, 18, (float)y + 4, 0xFFFFFF); } else pd_round(dc, PD_FRAME_ROUND, 7, y, 21, y + 14, 3, 0x8F8277); }
    dfield f[32]; const int n = dt_fields(t, wi, dc, f, 32);
    for (int i = 0; i < n; i++) {
        const int sel = foc && i == t->cur && f[i].k && !t->none;
        if (f[i].x + f[i].w > W - 24 && i) break;
        if (sel) pd_fill(dc, f[i].x - 1, ty - 1, f[i].x + f[i].w + 1, ty + fh + 1, TH_ACCENT);
        pd_text(dc, f[i].x, ty, sel ? 0xFFFFFF : t->none || !on ? 0xB0A69C : TH_CTRL_TEXT, f[i].s, wlen(f[i].s));
    }
    const u32 c = on ? 0x5A4A3E : 0xB0A69C; const float mx = (float)W - 13, my = (float)H / 2;
    if (wi->style & 1) { pd_line(dc, mx - 4, my - 3, mx, my - 7, c); pd_line(dc, mx, my - 7, mx + 4, my - 3, c); pd_line(dc, mx - 4, my + 3, mx, my + 7, c); pd_line(dc, mx, my + 7, mx + 4, my + 3, c); }
    else { pd_round(dc, PD_FRAME_ROUND, W - 20, H / 2 - 6, W - 6, H / 2 + 7, 2, c); pd_fill(dc, W - 20, H / 2 - 3, W - 6, H / 2 - 2, c); }
    EndPaint(h, &ps);
}
static LRESULT WINAPI DateProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    dtp *t = ctl_state(h, sizeof(dtp));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    STIME *st = (STIME *)lp;
    const int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
    dfield f[32]; int n, i;
    #define FIELDS() do { HDC d_ = GetDC(h); n = dt_fields(t, &wi, d_, f, 32); ReleaseDC(h, d_); if (t->cur >= n || t->cur < 0 || !f[t->cur].k) { t->cur = 0; while (t->cur < n && !f[t->cur].k) t->cur++; } } while (0)
    switch (msg) {
    case WM_CREATE: now(&t->t); if ((wi.style & 0xC) == 8) SYS(NtSetLong, h, (u64)(s64)-16, wi.style | 1, 4, 1); return 0;
    case WM_NCDESTROY: if (t->cal) { DestroyWindow(t->cal); t->cal = NULL; } break;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: dt_paint(h, t, &wi); return 0;
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); cc_inval(h); return 0;
    case WM_SETFOCUS: { NMHDR q; cc_inval(h); cc_notify(h, NM_SETFOCUS, &q); return 0; }
    case WM_KILLFOCUS: { NMHDR q; if (t->cal && (HWND)wp != t->cal) dt_close(h, t); cc_inval(h); cc_notify(h, NM_KILLFOCUS, &q); return 0; }
    case WM_ENABLE: cc_inval(h); return 0;
    case WM_GETDLGCODE: return 0x81;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        SetFocus(h);
        if (wi.style & 2 && x < 24) { t->none = !t->none; cc_inval(h); dt_tell(h, t); return 0; }
        FIELDS();
        if (x >= wi.client_cx - 24) { if (wi.style & 1) { if (t->cur < n && !t->none) dt_step(h, t, f[t->cur].k, y < wi.client_cy / 2 ? 1 : -1); } else dt_open(h, t, &wi); return 0; }
        for (i = 0; i < n; i++) if (f[i].k && x >= f[i].x - 2 && x < f[i].x + f[i].w + 2) { t->cur = i; t->typed = 0; cc_inval(h); }
        return 0;
    case WM_MOUSEWHEEL: FIELDS(); if (t->cur < n && !t->none) dt_step(h, t, f[t->cur].k, (short)(wp >> 16) > 0 ? 1 : -1); return 0;
    case WM_SYSKEYDOWN: if (wp == VK_DOWN) { dt_open(h, t, &wi); return 0; } break;
    case WM_KEYDOWN:
        if (t->cal) { if (wp == VK_ESCAPE || wp == VK_RETURN) dt_close(h, t); else send_msg(t->cal, msg, wp, lp); return 0; }
        if (wp == VK_F4) { dt_open(h, t, &wi); return 0; }
        FIELDS();
        if (t->cur >= n) return 0;
        if (wp == VK_LEFT || wp == VK_RIGHT) { const int d = wp == VK_LEFT ? -1 : 1; for (i = t->cur + d; i >= 0 && i < n; i += d) if (f[i].k) { t->cur = i; break; } t->typed = 0; cc_inval(h); return 0; }
        if (t->none) return 0;
        if (wp == VK_UP || wp == 0x6B) { t->typed = 0; dt_step(h, t, f[t->cur].k, 1); return 0; }
        if (wp == VK_DOWN || wp == 0x6D) { t->typed = 0; dt_step(h, t, f[t->cur].k, -1); return 0; }
        if (wp == VK_HOME || wp == VK_END) { int lo, hi; dt_limits(t, f[t->cur].k, &lo, &hi); dt_part(t, f[t->cur].k, 1, wp == VK_HOME ? lo : hi); dt_clamp(t); cc_inval(h); dt_tell(h, t); return 0; }
        break;
    case WM_CHAR: {
        FIELDS();
        if (wp == ' ' && wi.style & 2) { t->none = !t->none; cc_inval(h); dt_tell(h, t); return 0; }
        if (t->cur >= n || t->none) return 0;
        const char k = f[t->cur].k;
        if (k == 't') { if (wp == 'a' || wp == 'A' || wp == 'p' || wp == 'P') { dt_part(t, 't', 1, wp == 'p' || wp == 'P'); cc_inval(h); dt_tell(h, t); } return 0; }
        if (wp < '0' || wp > '9') return 0;
        int lo, hi, v = t->typed * 10 + (int)(wp - '0'); dt_limits(t, k, &lo, &hi);
        if (k == 'y') { t->typed = v % 10000; const int full = f[t->cur].n <= 2 ? 2000 + v % 100 : v; if (full >= lo && full <= hi) { dt_part(t, 'y', 1, full); dt_clamp(t); dt_tell(h, t); } cc_inval(h); return 0; }
        if (k == 'd') hi = 31;
        if (v > hi) v = (int)(wp - '0');
        t->typed = v;
        if (v >= lo) { dt_part(t, k, 1, v); dt_clamp(t); dt_tell(h, t); if (v * 10 > hi) { t->typed = 0; for (i = t->cur + 1; i < n; i++) if (f[i].k) { t->cur = i; break; } } }
        cc_inval(h);
        return 0;
    }
    case WM_NOTIFY: {
        const NMHDR *q = (const NMHDR *)lp;
        if (t->cal && q && q->hwndFrom == t->cal) {
            if ((int)q->code == -749 || (int)q->code == -746) { STIME s; if (send_msg(t->cal, 0x1001, 0, (LPARAM)&s)) { t->t.y = s.y; t->t.mo = s.mo; t->t.d = s.d; t->t.wd = s.wd; t->none = 0; cc_inval(h); if ((int)q->code == -749) dt_tell(h, t); } if ((int)q->code == -746 && !cc_key(VK_LEFT) && !cc_key(VK_RIGHT) && !cc_key(VK_UP) && !cc_key(VK_DOWN)) PostMessageW(h, 0x100D, 0, 0); }
            else if ((int)q->code == -747) return wi.parent ? send_msg(wi.parent, msg, wp, lp) : 0;
        }
        return 0;
    }
    case WM_GETTEXT: case WM_GETTEXTLENGTH: { wchar s[256]; int o = 0; s[0] = 0; FIELDS(); for (i = 0; i < n; i++) { const int l = wlen(f[i].s); if (o + l < 255) { memcpy(s + o, f[i].s, (size_t)l * 2 + 2); o += l; } } if (msg == WM_GETTEXTLENGTH) return o; if (!wp || !lp) return 0; wcpy((wchar *)lp, s, (int)wp); return wlen((wchar *)lp); }
    case 0x1001: if (!st) return -1; if (t->none) return 1; *st = t->t; return 0;
    case 0x1002: if (wp == 1) { if (!(wi.style & 2)) return FALSE; t->none = 1; cc_inval(h); return TRUE; } if (!st || !valid(st) || st->h > 23 || st->mi > 59 || st->s > 59) return FALSE; if ((t->haslo && ser(st) < ser(&t->lo)) || (t->hashi && ser(st) > ser(&t->hi))) return FALSE; t->t = *st; t->none = 0; dt_clamp(t); cc_inval(h); return TRUE;
    case 0x1003: i = 0; if (st) { memset(st, 0, 32); if (t->haslo) { st[0] = t->lo; i |= 1; } if (t->hashi) { st[1] = t->hi; i |= 2; } } return i;
    case 0x1004: if (!st && wp) return FALSE; t->haslo = (wp & 1) && valid(st); t->hashi = (wp & 2) && valid(st + 1); if (t->haslo) t->lo = st[0]; if (t->hashi) t->hi = st[1]; dt_clamp(t); cc_inval(h); return TRUE;
    case 0x1005: case 0x1032: t->own = lp != 0; if (lp) cc_wstr_from((const void *)lp, msg == 0x1005, t->fmt, 128); t->cur = 0; cc_inval(h); return TRUE;
    case 0x1006: case 0x1007: return CLR_DEFAULT;
    case 0x1008: return (LRESULT)t->cal;
    case 0x1009: t->calfont = (HFONT)wp; return 0;
    case 0x100A: return (LRESULT)t->calfont;
    case 0x100B: i = (int)t->calstyle; t->calstyle = (UINT)lp & 0x1F; return i;
    case 0x100C: return t->calstyle;
    case 0x100D: dt_close(h, t); return 0;
    case 0x100F: { SIZE *s = (SIZE *)lp; if (!s) return FALSE; FIELDS(); s->cx = (n ? f[n - 1].x + f[n - 1].w : 8) + 32; s->cy = cc_font_h(h) + 10; return TRUE; }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== SysIPAddress32 ============================================================= */
typedef struct { int v[4], cur; u8 lo[4], hi[4]; } ipa;        /* v: -1 = empty */
static void ip_changed(HWND h, ipa *t, int i) { struct { NMHDR hdr; int f, v; } n = { { 0 }, i, t->v[i] }; cc_inval(h); cc_notify(h, -860, &n.hdr); wnd_info wi; if (cc_info(h, &wi) && wi.parent) send_msg(wi.parent, WM_COMMAND, (WPARAM)(0x300u << 16 | (u16)wi.id), (LPARAM)h); }
static LRESULT WINAPI IpProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    ipa *t = ctl_state(h, sizeof(ipa));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    int i;
    const int cw = wi.client_cx / 4;
    switch (msg) {
    case WM_CREATE: for (i = 0; i < 4; i++) { t->v[i] = -1; t->hi[i] = 255; } return 0;
    case WM_ERASEBKGND: return 1;
    case WM_GETDLGCODE: return 0x81;
    case WM_SETFOCUS: case WM_KILLFOCUS: cc_inval(h); return 0;
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); cc_inval(h); return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); if (!dc) return 0;
        const int fh = pd_widths(dc)[95], y = (wi.client_cy - fh) / 2, foc = GetFocus() == h;
        pd_fill(dc, 0, 0, wi.client_cx, wi.client_cy, 0xFFFFFF); pd_round(dc, PD_FRAME_ROUND, 0, 0, wi.client_cx, wi.client_cy, 3, foc ? TH_ACCENT : TH_CTRL_BORDER);
        for (i = 0; i < 4; i++) {
            wchar s[4]; int n = 0; if (t->v[i] >= 100) s[n++] = (wchar)('0' + t->v[i] / 100); if (t->v[i] >= 10) s[n++] = (wchar)('0' + t->v[i] / 10 % 10); if (t->v[i] >= 0) s[n++] = (wchar)('0' + t->v[i] % 10); s[n] = 0;
            const int x = i * cw + (cw - cc_text_w(dc, s, n)) / 2;
            if (foc && i == t->cur) pd_fill(dc, i * cw + 5, y + fh + 1, (i + 1) * cw - 5, y + fh + 2, TH_ACCENT);
            pd_text(dc, x, y, TH_CTRL_TEXT, s, n);
            if (i < 3) pd_text(dc, (i + 1) * cw - 2, y, TH_CTRL_TEXT, (const wchar *)L".", 1);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN: SetFocus(h); t->cur = cw ? (short)(lp & 0xFFFF) / cw : 0; if (t->cur > 3) t->cur = 3; cc_inval(h); return 0;
    case WM_KEYDOWN: if ((wp == VK_LEFT || (wp == VK_BACK && t->v[t->cur] < 0)) && t->cur) t->cur--; else if (wp == VK_RIGHT && t->cur < 3) t->cur++; else if (wp == VK_DELETE) { t->v[t->cur] = -1; ip_changed(h, t, t->cur); } cc_inval(h); return 0;
    case WM_CHAR:
        i = t->cur;
        if (wp == '.' || wp == ' ') { if (t->v[i] >= 0 && i < 3) t->cur++; cc_inval(h); return 0; }
        if (wp == 8) { if (t->v[i] >= 0) { t->v[i] = t->v[i] >= 10 ? t->v[i] / 10 : -1; ip_changed(h, t, i); } return 0; }
        if (wp >= '0' && wp <= '9') { int v = (t->v[i] < 0 || t->v[i] >= 100 ? 0 : t->v[i]) * 10 + (int)(wp - '0'); if (v > t->hi[i]) v = t->hi[i]; t->v[i] = v; ip_changed(h, t, i); if (v >= 100 && i < 3) { t->cur++; t->v[t->cur] = -1; cc_inval(h); } }
        return 0;
    case WM_GETTEXTLENGTH: case WM_GETTEXT: { char a[32]; fmt_snprintf(a, sizeof a, "%d.%d.%d.%d", t->v[0] < 0 ? 0 : t->v[0], t->v[1] < 0 ? 0 : t->v[1], t->v[2] < 0 ? 0 : t->v[2], t->v[3] < 0 ? 0 : t->v[3]); if (msg == WM_GETTEXTLENGTH) return (LRESULT)strlen(a); a2w(a, (wchar *)lp, (int)wp); return wlen((wchar *)lp); }
    case WM_SETTEXT: { const wchar *s = (const wchar *)lp; for (i = 0; i < 4; i++) { t->v[i] = -1; while (s && *s >= '0' && *s <= '9') { t->v[i] = (t->v[i] < 0 ? 0 : t->v[i]) * 10 + (*s++ - '0'); if (t->v[i] > 255) t->v[i] = 255; } if (s && *s == '.') s++; } cc_inval(h); return TRUE; }
    case 0x464: for (i = 0; i < 4; i++) t->v[i] = -1; cc_inval(h); return 0;
    case 0x465: for (i = 0; i < 4; i++) t->v[i] = (int)(lp >> (24 - 8 * i) & 255); cc_inval(h); return 0;
    case 0x466: { u32 a = 0; int n = 0; for (i = 0; i < 4; i++) { a = a << 8 | (u32)(t->v[i] < 0 ? 0 : t->v[i]); n += t->v[i] >= 0; } if (lp) *(u32 *)lp = a; return n; }
    case 0x467: if (wp > 3) return FALSE; t->lo[wp] = (u8)lp; t->hi[wp] = (u8)(lp >> 8); return TRUE;
    case 0x468: t->cur = wp > 3 ? 0 : (int)wp; SetFocus(h); cc_inval(h); return 0;
    case 0x469: for (i = 0; i < 4; i++) if (t->v[i] >= 0) return FALSE; return TRUE;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== msctls_hotkey32 =============================================================== */
typedef struct { int vk, mod, inval, sub; } hkey;             /* mod: HOTKEYF_SHIFT 1, CONTROL 2, ALT 4, EXT 8 */
static void hk_text(const hkey *t, wchar *o)
{
    char a[96] = ""; int (WINAPI *kn)(LONG, wchar *, int) = (void *)user_fn("GetKeyNameTextW"); UINT (WINAPI *mv)(UINT, UINT) = (void *)user_fn("MapVirtualKeyW");
    if (t->mod & 2) strcat(a, "Ctrl + ");
    if (t->mod & 1) strcat(a, "Shift + ");
    if (t->mod & 4) strcat(a, "Alt + ");
    if (!t->vk && !t->mod) strcat(a, "None");
    a2w(a, o, 96);
    const int n = wlen(o);
    if (t->vk && kn && mv && !kn((LONG)(mv((UINT)t->vk, 0) << 16 | (t->mod & 8 ? 1u << 24 : 0)), o + n, 40)) { o[n] = (wchar)t->vk; o[n + 1] = 0; }
}
static LRESULT WINAPI HotkeyProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    hkey *t = ctl_state(h, sizeof(hkey));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_GETDLGCODE: return 0x84;                          /* DLGC_WANTALLKEYS | WANTCHARS */
    case WM_SETFOCUS: case WM_KILLFOCUS: cc_inval(h); return 0;
    case WM_LBUTTONDOWN: SetFocus(h); return 0;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); if (!dc) return 0; wchar s[96]; hk_text(t, s); pd_fill(dc, 0, 0, wi.client_cx, wi.client_cy, 0xFFFFFF); pd_round(dc, PD_FRAME_ROUND, 0, 0, wi.client_cx, wi.client_cy, 3, GetFocus() == h ? TH_ACCENT : TH_CTRL_BORDER); cc_text_clip(dc, 6, (wi.client_cy - pd_widths(dc)[95]) / 2, wi.client_cx - 12, TH_CTRL_TEXT, s); EndPaint(h, &ps); return 0; }
    case WM_CHAR: case WM_SYSCHAR: return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        int m = (cc_key(VK_SHIFT) ? 1 : 0) | (cc_key(VK_CONTROL) ? 2 : 0) | (cc_key(VK_MENU) ? 4 : 0);
        if (wp == VK_TAB || wp == VK_ESCAPE || wp == VK_RETURN) return DefWindowProcW(h, msg, wp, lp);
        t->vk = 0;
        if ((wp == VK_BACK || wp == VK_DELETE || wp == VK_SPACE) && !m) t->mod = 0;
        else if (wp == VK_SHIFT || wp == VK_CONTROL || wp == VK_MENU) t->mod = m;
        else { static const u8 bit[8] = { 1, 2, 4, 8, 16, 32, 64, 128 }; const int form = m == 0 ? 0 : m == 1 ? 1 : m == 2 ? 2 : m == 4 ? 3 : m == 3 ? 4 : m == 5 ? 5 : m == 6 ? 6 : 7; if (t->inval & bit[form]) m = t->sub; t->vk = (int)wp; t->mod = m | (lp >> 24 & 1 ? 8 : 0); }
        cc_inval(h);
        if (wi.parent) send_msg(wi.parent, WM_COMMAND, (WPARAM)(0x300u << 16 | (u16)wi.id), (LPARAM)h);       /* EN_CHANGE */
        return 0;
    }
    case WM_KEYUP: case WM_SYSKEYUP: if (!t->vk && t->mod) { t->mod = 0; cc_inval(h); } return 0;
    case 0x401: t->vk = (int)(wp & 0xFF); t->mod = (int)(wp >> 8 & 0xF); cc_inval(h); return 0;
    case 0x402: return t->vk | t->mod << 8;
    case 0x403: t->inval = (int)wp; t->sub = (int)(lp & 0xF); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== SysLink ======================================================================== */
typedef struct { UINT mask; int link; UINT state, statemask; wchar id[48]; wchar url[2084]; } LITEM_;
#define LK_MAX 16
typedef struct { wchar *raw, *text; struct { int a, z; wchar id[48]; wchar *url; UINT st; } l[LK_MAX]; int n, cur, down; } slink;
static void lk_free(slink *t) { proc_free(t->raw); proc_free(t->text); for (int i = 0; i < t->n; i++) proc_free(t->l[i].url); memset(t, 0, sizeof *t); t->down = -1; }
static void lk_parse(slink *t, const wchar *s)                /* text <a href="..." id="...">text</a> */
{
    lk_free(t);
    t->raw = cc_wdup(s); t->text = proc_alloc((size_t)wlen(s) * 2 + 2);
    if (!t->raw || !t->text) return;
    int o = 0, open = 0;
    for (int i = 0; s[i]; ) {
        if (s[i] == '<' && (s[i + 1] | 32) == 'a' && (s[i + 2] == ' ' || s[i + 2] == '>') && !open && t->n < LK_MAX) {
            t->l[t->n].a = o; t->l[t->n].st = 2; t->l[t->n].id[0] = 0; t->l[t->n].url = NULL;
            for (i += 2; s[i] && s[i] != '>'; ) {
                while (s[i] == ' ') i++;
                const int k = i; while (s[i] && s[i] != '=' && s[i] != '>' && s[i] != ' ') i++;
                const int kl = i - k; if (s[i] != '=') { if (s[i] == '>') break; if (!kl) { if (s[i]) i++; } continue; }
                i++; wchar q = s[i] == '"' || s[i] == '\'' ? s[i++] : 0; const int v = i; while (s[i] && (q ? s[i] != q : s[i] != ' ' && s[i] != '>')) i++;
                const int vl = i - v; if (q && s[i]) i++;
                if (kl == 2 && (s[k] | 32) == 'i' && (s[k + 1] | 32) == 'd') { const int c = vl > 47 ? 47 : vl; memcpy(t->l[t->n].id, s + v, (size_t)c * 2); t->l[t->n].id[c] = 0; }
                if (kl == 4 && (s[k] | 32) == 'h' && !t->l[t->n].url) { const int c = vl > 2083 ? 2083 : vl; wchar *u = proc_alloc((size_t)c * 2 + 2); if (u) { memcpy(u, s + v, (size_t)c * 2); u[c] = 0; t->l[t->n].url = u; } }
            }
            if (s[i]) i++;
            open = 1; continue;
        }
        if (open && s[i] == '<' && s[i + 1] == '/' && (s[i + 2] | 32) == 'a' && s[i + 3] == '>') { t->l[t->n++].z = o; open = 0; i += 4; continue; }
        t->text[o++] = s[i++];
    }
    if (open) t->l[t->n++].z = o;
    t->text[o] = 0;
}
/* lays the words out; f(NULL dc) only measures; hit: the link at x, y; returns the height */
static int lk_walk(slink *t, HDC dc, int W, int paint, int focus, int x0, int y0, int *hit)
{
    const int fh = pd_widths(dc)[95] + 2, n = wlen(t->text);
    int x = 0, y = 0;
    for (int i = 0; i < n; ) {
        int k = i, li = -1; while (k < n && t->text[k] != ' ' && t->text[k] != '\n') k++;
        if (k < n && t->text[k] == ' ') k++;
        int w = cc_text_w(dc, t->text + i, k - i);
        if (x && x + w > W) { x = 0; y += fh; }
        while (i < k) {                                       /* a word can hold the end of a link */
            li = -1; int z = k;
            for (int j = 0; j < t->n; j++) { if (i >= t->l[j].a && i < t->l[j].z) { li = j; if (t->l[j].z < z) z = t->l[j].z; } else if (t->l[j].a > i && t->l[j].a < z) z = t->l[j].a; }
            w = cc_text_w(dc, t->text + i, z - i);
            if (paint) { pd_text(dc, x, y, li >= 0 ? TH_ACCENT_DARK : TH_CTRL_TEXT, t->text + i, z - i); if (li >= 0) pd_fill(dc, x, y + fh - 3, x + w, y + fh - 2, TH_ACCENT_DARK); if (li >= 0 && focus && li == t->cur) pd_frame(dc, x - 1, y, x + w + 1, y + fh, TH_ACCENT); }
            if (hit && li >= 0 && x0 >= x && x0 < x + w && y0 >= y && y0 < y + fh) *hit = li;
            x += w; i = z;
        }
        if (k < n && t->text[k] == '\n') { x = 0; y += fh; i = k + 1; }
    }
    return y + fh;
}
static void lk_click(HWND h, slink *t, int i, int code) { struct { NMHDR hdr; LITEM_ it; } *n = proc_alloc(sizeof *n); if (!n) return; memset(n, 0, sizeof *n); n->it.mask = 15; n->it.link = i; n->it.state = t->l[i].st; wcpy(n->it.id, t->l[i].id, 48); if (t->l[i].url) wcpy(n->it.url, t->l[i].url, 2084); cc_notify(h, code, &n->hdr); proc_free(n); }
static LRESULT WINAPI LinkProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    slink *t = ctl_state(h, sizeof(slink));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    int i = -1;
    switch (msg) {
    case WM_CREATE: { const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp; lk_parse(t, cs && cs->lpszName ? (const wchar *)cs->lpszName : (const wchar *)L""); return 0; }
    case WM_NCDESTROY: lk_free(t); break;
    case WM_SETTEXT: lk_parse(t, lp ? (const wchar *)lp : (const wchar *)L""); cc_inval(h); return TRUE;
    case WM_GETTEXT: wcpy((wchar *)lp, t->raw ? t->raw : (const wchar *)L"", (int)wp); return wlen((wchar *)lp);
    case WM_GETTEXTLENGTH: return t->raw ? wlen(t->raw) : 0;
    case WM_ERASEBKGND: return 1;
    case WM_SETFONT: DefWindowProcW(h, msg, wp, lp); cc_inval(h); return 0;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); if (!dc) return 0; pd_fill(dc, 0, 0, wi.client_cx, wi.client_cy, TH_FACE); if (t->text) lk_walk(t, dc, wi.client_cx, 1, GetFocus() == h, 0, 0, NULL); EndPaint(h, &ps); return 0; }
    case WM_SETFOCUS: case WM_KILLFOCUS: cc_inval(h); return 0;
    case WM_NCHITTEST: { POINT p = { (short)(lp & 0xFFFF), (short)(lp >> 16) }; SYS(NtMapPoints, 0, h, &p, 1); HDC dc = GetDC(h); if (t->text) lk_walk(t, dc, wi.client_cx, 0, 0, p.x, p.y, &i); ReleaseDC(h, dc); return i >= 0 ? HTCLIENT : -1; }        /* only the links take the mouse */
    case WM_SETCURSOR: { HCURSOR (WINAPI *lc)(HINSTANCE, const wchar *) = (void *)user_fn("LoadCursorW"); HCURSOR (WINAPI *sc)(HCURSOR) = (void *)user_fn("SetCursor"); if (lc && sc) sc(lc(NULL, (const wchar *)(ULONG_PTR)32649)); return TRUE; }
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: { HDC dc = GetDC(h); if (t->text) lk_walk(t, dc, wi.client_cx, 0, 0, (short)(lp & 0xFFFF), (short)(lp >> 16), &i); ReleaseDC(h, dc); if (msg == WM_LBUTTONDOWN) { t->down = i; if (i >= 0) { t->cur = i; SetFocus(h); } } else { const int d = t->down; t->down = -1; if (i >= 0 && i == d) lk_click(h, t, i, NM_CLICK); } return 0; }
    case WM_KEYDOWN: if (wp == VK_TAB) { const int d = cc_key(VK_SHIFT) ? -1 : 1; if (t->cur + d >= 0 && t->cur + d < t->n) { t->cur += d; cc_inval(h); return 0; } } if ((wp == VK_RETURN || wp == VK_SPACE) && t->cur < t->n) { lk_click(h, t, t->cur, NM_RETURN); return 0; } break;
    case WM_GETDLGCODE: { const MSG *m = (const MSG *)lp; if (m && m->message == WM_KEYDOWN && m->wParam == VK_TAB) { const int d = cc_key(VK_SHIFT) ? -1 : 1; if (t->cur + d >= 0 && t->cur + d < t->n) return 4; } return m && m->wParam == VK_RETURN ? 4 : 0; }
    case 0x701: { HDC dc = GetDC(h); const int hh = t->text ? lk_walk(t, dc, wp ? (int)wp : wi.client_cx, 0, 0, 0, 0, NULL) : 0; if (lp) { ((SIZE *)lp)->cy = hh; ((SIZE *)lp)->cx = t->text ? cc_text_w(dc, t->text, wlen(t->text)) : 0; } ReleaseDC(h, dc); return hh; }
    case 0x700: { struct { POINT pt; LITEM_ it; } *q = (void *)lp; if (!q || !t->text) return FALSE; HDC dc = GetDC(h); lk_walk(t, dc, wi.client_cx, 0, 0, q->pt.x, q->pt.y, &i); ReleaseDC(h, dc); q->it.link = i; return i >= 0; }
    case 0x702: case 0x703: { LITEM_ *q = (LITEM_ *)lp; if (!q || q->link < 0 || q->link >= t->n) return FALSE; i = q->link; if (msg == 0x702) { if (q->mask & 2) t->l[i].st = (t->l[i].st & ~q->statemask) | (q->state & q->statemask); if (q->mask & 4) wcpy(t->l[i].id, q->id, 48); if (q->mask & 8) { proc_free(t->l[i].url); t->l[i].url = cc_wdup(q->url); } cc_inval(h); } else { if (q->mask & 2) q->state = t->l[i].st; if (q->mask & 4) wcpy(q->id, t->l[i].id, 48); if (q->mask & 8) wcpy(q->url, t->l[i].url ? t->l[i].url : (const wchar *)L"", 2084); } return TRUE; }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ==== ComboBoxEx32: a COMBOBOX in a window of its own ================================= */
typedef struct { UINT mask; LONG_PTR item; void *text; int cch, image, sel, overlay, indent; LPARAM lp; } CBEITEM_;
typedef struct { HWND cb; HIMAGELIST il; UINT ex; } cbex;
typedef struct { LPARAM lp; int image, sel, overlay, indent; } cbxi;       /* kept as the combo box item's data */
static cbxi *cbx_item(cbex *t, LONG_PTR i) { const LRESULT d = send_msg(t->cb, 0x150, (WPARAM)i, 0); return d == -1 ? NULL : (cbxi *)d; }
static LRESULT WINAPI ComboExProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    cbex *t = ctl_state(h, sizeof(cbex));
    wnd_info wi;
    if (!t || !cc_info(h, &wi)) return DefWindowProcW(h, msg, wp, lp);
    switch (msg) {
    case WM_CREATE: { const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp; t->cb = CreateWindowExW(0, (const wchar *)L"COMBOBOX", NULL, WS_CHILD | WS_VISIBLE | WS_VSCROLL | (wi.style & 0x4F), 0, 0, wi.client_cx, cs && cs->cy > 40 ? cs->cy : 200, h, (HMENU)(ULONG_PTR)wi.id, NULL, NULL);
        if (t->cb) { RECT r; SYS(NtGetRect, t->cb, 0, &r); cc_setpos(h, 0, 0, wi.client_cx, r.bottom - r.top, 2 | 4 | 0x10); } return t->cb ? 0 : -1; }
    case WM_SIZE: if (t->cb) cc_setpos(t->cb, 0, 0, wi.client_cx, 200, 4 | 0x10); return 0;
    case WM_SETFONT: if (t->cb) send_msg(t->cb, msg, wp, lp); return DefWindowProcW(h, msg, wp, lp);
    case WM_SETFOCUS: if (t->cb) SetFocus(t->cb); return 0;
    case WM_ENABLE: if (t->cb) EnableWindow(t->cb, (BOOL)wp); return 0;
    case WM_COMMAND: return wi.parent ? send_msg(wi.parent, msg, (wp & 0xFFFF0000u) | (u16)wi.id, (LPARAM)h) : 0;
    case WM_NCDESTROY: case WM_DESTROY: if (msg == WM_DESTROY && t->cb) for (LRESULT i = send_msg(t->cb, 0x146, 0, 0) - 1; i >= 0; i--) proc_free(cbx_item(t, i)); break;
    case WM_GETTEXT: case WM_GETTEXTLENGTH: case WM_SETTEXT: return t->cb ? send_msg(t->cb, msg, wp, lp) : 0;
    case 0x401: case 0x40B: {                                 /* CBEM_INSERTITEM */
        const CBEITEM_ *q = (const CBEITEM_ *)lp; cbxi *x; wchar s[512];
        if (!q || !t->cb || !(x = proc_alloc(sizeof *x))) return -1;
        memset(x, 0, sizeof *x); x->image = x->sel = -1;
        cc_wstr_from(q->mask & 1 ? q->text : NULL, msg == 0x401, s, 512);
        if (q->mask & 2) x->image = q->image;
        if (q->mask & 4) x->sel = q->sel;
        if (q->mask & 8) x->overlay = q->overlay;
        if (q->mask & 0x10) x->indent = q->indent;
        if (q->mask & 0x20) x->lp = q->lp;
        const LRESULT i = send_msg(t->cb, 0x14A, (WPARAM)q->item, (LPARAM)s);
        if (i < 0) { proc_free(x); return -1; }
        send_msg(t->cb, 0x151, (WPARAM)i, (LPARAM)x);
        return i;
    }
    case 0x402: { const HIMAGELIST o = t->il; t->il = (HIMAGELIST)lp; return (LRESULT)o; }
    case 0x403: return (LRESULT)t->il;
    case 0x404: case 0x40D: {
        CBEITEM_ *q = (CBEITEM_ *)lp; if (!q || !t->cb) return FALSE;
        const LONG_PTR i = q->item < 0 ? send_msg(t->cb, 0x147, 0, 0) : q->item; const cbxi *x = i < 0 ? NULL : cbx_item(t, i);
        if (!x) return FALSE;
        if (q->mask & 1 && q->text) { const LRESULT n = send_msg(t->cb, 0x149, (WPARAM)i, 0); wchar *s = n >= 0 ? proc_alloc((size_t)n * 2 + 2) : NULL; if (s) { send_msg(t->cb, 0x148, (WPARAM)i, (LPARAM)s); cc_wstr_to(s, msg == 0x404, q->text, q->cch); proc_free(s); } }
        if (q->mask & 2) q->image = x->image;
        if (q->mask & 4) q->sel = x->sel;
        if (q->mask & 8) q->overlay = x->overlay;
        if (q->mask & 0x10) q->indent = x->indent;
        if (q->mask & 0x20) q->lp = x->lp;
        return TRUE;
    }
    case 0x405: case 0x40C: { const CBEITEM_ *q = (const CBEITEM_ *)lp; cbxi *x = q && q->item >= 0 ? cbx_item(t, q->item) : NULL; if (!x) return FALSE; if (q->mask & 2) x->image = q->image; if (q->mask & 4) x->sel = q->sel; if (q->mask & 0x10) x->indent = q->indent; if (q->mask & 0x20) x->lp = q->lp; return TRUE; }
    case 0x406: return (LRESULT)t->cb;
    case 0x407: return 0;
    case 0x408: case 0x40E: { const UINT o = t->ex; t->ex = wp ? (t->ex & ~(UINT)wp) | (UINT)(lp & wp) : (UINT)lp; return o; }
    case 0x409: return t->ex;
    case 0x40A: return FALSE;
    case 0x144: { proc_free(cbx_item(t, (LONG_PTR)wp)); break; }                         /* CB_DELETESTRING */
    case 0x14B: for (LRESULT i = send_msg(t->cb, 0x146, 0, 0) - 1; i >= 0; i--) proc_free(cbx_item(t, i)); break;       /* CB_RESETCONTENT */
    case 0x150: { const cbxi *x = cbx_item(t, (LONG_PTR)wp); return x ? x->lp : -1; }
    case 0x151: { cbxi *x = cbx_item(t, (LONG_PTR)wp); if (!x) return -1; x->lp = lp; return 0; }
    }
    if (msg >= 0x140 && msg <= 0x165 && t->cb) return send_msg(t->cb, msg, wp, lp);
    return DefWindowProcW(h, msg, wp, lp);
}
static LRESULT WINAPI AnimateProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) { if (msg >= 0x464 && msg <= 0x468) return 0; return DefWindowProcW(h, msg, wp, lp); }

PAINTABLE(DateProc)
PAINTABLE(HotkeyProc)
PAINTABLE(MonthProc)
PAINTABLE(LinkProc)
PAINTABLE(AnimateProc)
PAINTABLE(ComboExProc)
PAINTABLE(IpProc)
void cc_dates_register(void)
{
    cc_register((const wchar *)L"SysMonthCal32", MonthProc_, 0, 32512);
    cc_register((const wchar *)L"SysDateTimePick32", DateProc_, CS_DBLCLKS, 32512);
    cc_register((const wchar *)L"SysIPAddress32", IpProc_, 0, 32513);
    cc_register((const wchar *)L"msctls_hotkey32", HotkeyProc_, 0, 32512);
    cc_register((const wchar *)L"SysLink", LinkProc_, 0, 32512);
    cc_register((const wchar *)L"ComboBoxEx32", ComboExProc_, 0, 32512);
    cc_register((const wchar *)L"SysAnimate32", AnimateProc_, 0, 32512);
}
