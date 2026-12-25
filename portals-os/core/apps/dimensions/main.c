/*
 * dimensions.exe - Dimensions, the web browser of Portals, for Portals Core.
 *
 * Tabs, address and search bar, back/forward/reload, find, zoom, a private
 * window; trackers are blocked, every address is tried with https first and
 * an unencrypted page needs the person's yes, a wrong certificate ends the
 * visit. The pages themselves are the work of the engine in core/web, which
 * runs in this one thread; requests run in the threads of net.c. This file is
 * the window: it hands the engine the mouse, the keys and a place to draw,
 * and keeps the tabs and their histories.
 *
 *   dimensions.exe [-private] [-log] [address or file]
 */
#include "ui.h"
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "net.h"

#define WM_NET (WM_APP + 1)
#define WM_NAV (WM_APP + 2)
#define TABS_H 36
#define BAR_H 42
#define FIND_H 40
#define MAX_TABS 60
#define SEARCH "https://search.brave.com/search?q="

typedef struct Hist { char *url, *title; int y, doc; } Hist;       /* doc: entries of one and the same loaded page */
typedef struct Nav { char *url, *method, *ctype, *ref; void *body; int len, flags; } Nav;
typedef struct Tab {
    web_page *page;
    LONG serial;                              /* requests carry it: answers to an older page are thrown away */
    Hist *h; int nh, at, docs;
    int loading, wait_doc, inner, blocked, shields_off, crashed;     /* inner: a page of our own (error, start page) */
    double zoom; DWORD due; int waits;        /* waits: due counts */
    Nav nav; int has_nav;
    char *retry;                              /* what "Try again" or "Continue" on our own page means */
    int allow_http;
    DWORD t0; int scroll_to;
    char pend_url[2048];
} Tab;
static Tab *tabs[MAX_TABS];
static int ntabs, cur;
static HWND hMain, hAddr, hFind, hList;
static Canvas cv;
static WNDPROC addr_proc, find_proc;
static int priv, logging, finding, hot = -1, pressed = -1, mouse_in, page_down, clicks, inside, list_pick, eat_char, tracking;
static DWORD last_click; static POINT last_at;
static LONG next_serial = 1;
static Job *late;                             /* answers that came while the engine waited for a dialog */
static char status_[600];
static char home_host[300];                   /* the one site the person said yes to for http */
static HCURSOR cur_now;
static void go(Tab *t, const char *url, int push);
static void layout(void);
static void pump(void);
static Tab *tab_new(const char *url, int show);
static void redraw(void) { InvalidateRect(hMain, NULL, FALSE); }
static Tab *T_(void) { return ntabs ? tabs[cur] : NULL; }
static Tab *tab_of(web_page *p) { for (int i = 0; i < ntabs; i++) if (tabs[i]->page == p) return tabs[i]; return NULL; }
static RECT page_rc(void) { RECT r; GetClientRect(hMain, &r); r.top = TABS_H + BAR_H; if (finding) r.bottom -= FIND_H; if (r.bottom < r.top + 1) r.bottom = r.top + 1; if (r.right < 1) r.right = 1; return r; }
static WCHAR *w8(const char *s) { int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0); WCHAR *w = malloc((size_t)n * 2 + 2); if (w) { w[0] = 0; MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n); } return w; }
static char *n8(const WCHAR *w) { int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL); char *s = malloc((size_t)n + 1); if (s) { s[0] = 0; WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL); } return s; }
static int pre(const char *s, const char *p) { return !_strnicmp(s, p, strlen(p)); }

/* ==== what the engine asks of its host ============================================================ */
static double now_ms(void *c) { (void)c; static LARGE_INTEGER f; LARGE_INTEGER t; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t); return (double)t.QuadPart * 1000 / (double)f.QuadPart; }
static double wall_ms(void *c) { (void)c; FILETIME ft; GetSystemTimeAsFileTime(&ft); return (double)(((ULONGLONG)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10000 - 11644473600000ull); }
static int tz_min(void *c, double t) { (void)c; (void)t; TIME_ZONE_INFORMATION z; DWORD k = GetTimeZoneInformation(&z); return -(int)(z.Bias + (k == TIME_ZONE_ID_DAYLIGHT ? z.DaylightBias : k == TIME_ZONE_ID_STANDARD ? z.StandardBias : 0)); }
BOOLEAN NTAPI SystemFunction036(PVOID, ULONG);
static void random_(void *c, void *b, int n) { (void)c; SystemFunction036(b, (ULONG)n); }
typedef struct { int key; HFONT f; int asc, desc; unsigned used; } Fnt;
static Fnt *font_of(const web_font *f)
{
    static Fnt t[64];
    static unsigned tick;
    int key = f->px << 5 | f->bold << 4 | f->italic << 3 | f->family | 1 << 20, old = 0;
    tick++;
    for (int i = 0; i < 64; i++) { if (t[i].key == key) { t[i].used = tick; return &t[i]; } if (t[i].used < t[old].used) old = i; }
    Fnt *n = &t[old];
    if (n->f) DeleteObject(n->f);
    n->key = key; n->used = tick;
    n->f = CreateFontW(-f->px, 0, 0, 0, f->bold ? FW_BOLD : FW_NORMAL, f->italic, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, f->family == WEB_MONO ? L"Consolas" : f->family == WEB_SERIF ? L"Times New Roman" : L"Segoe UI");
    HGDIOBJ o = SelectObject(cv.dc, n->f);
    TEXTMETRICW tm;
    n->asc = f->px; n->desc = f->px / 4;
    if (GetTextMetricsW(cv.dc, &tm)) { n->asc = tm.tmAscent; n->desc = tm.tmDescent; }
    SelectObject(cv.dc, o);
    return n;
}
static int text_w(void *c, const web_font *f, const uint16_t *s, int n)
{
    (void)c;
    SIZE z = { 0, 0 };
    HGDIOBJ o = SelectObject(cv.dc, font_of(f)->f);
    GetTextExtentPoint32W(cv.dc, (const WCHAR *)s, n, &z);
    SelectObject(cv.dc, o);
    return z.cx;
}
static void metrics(void *c, const web_font *f, int *a, int *d) { (void)c; Fnt *q = font_of(f); *a = q->asc; *d = q->desc; }
static void draw_t(void *c, web_canvas *w, const web_font *f, int x, int top, const uint16_t *s, int n, uint32_t rgb, int rtl, const web_rect *cl)
{
    (void)c; (void)w;
    RECT r = { cl->x0, cl->y0, cl->x1, cl->y1 };
    HGDIOBJ o = SelectObject(cv.dc, font_of(f)->f);
    SetBkMode(cv.dc, TRANSPARENT);
    SetTextColor(cv.dc, RGB(rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255));
    ExtTextOutW(cv.dc, x, top, ETO_CLIPPED | (rtl ? ETO_RTLREADING : 0), &r, (const WCHAR *)s, (UINT)n, NULL);
    SelectObject(cv.dc, o);
}
static int fetch_(void *c, web_page *p, const web_request *q)
{
    (void)c;
    Tab *t = tab_of(p);
    if (!t) return 0;
    if (!t->inner && !t->shields_off && net_is_tracker(q->url, web_url(p))) { t->blocked++; if (logging) ui_log("[dimensions] tracker blocked: %.300s\n", q->url); redraw(); return 0; }
    if (t->inner) return 0;
    Job *j = net_job(q->kind, q->url);
    if (!j) return 0;
    j->serial = t->serial; j->id = q->id; j->cred = q->credentials;
    free(j->method); j->method = _strdup(q->method);
    j->headers = q->headers ? _strdup(q->headers) : NULL; j->referrer = q->referrer ? _strdup(q->referrer) : NULL; j->page_url = q->page_url ? _strdup(q->page_url) : NULL;
    if (q->body_len > 0 && (j->body = malloc((size_t)q->body_len))) { memcpy(j->body, q->body, (size_t)q->body_len); j->body_len = q->body_len; }
    net_send(j);
    return 1;
}
static void inval(void *c, web_page *p) { (void)c; Tab *t = T_(); if (t && t->page == p) redraw(); }
static void due_now(Tab *t) { t->due = GetTickCount(); t->waits = 1; if (hMain) SetTimer(hMain, 1, 10, NULL); }
static void title_text(void) { Tab *t = T_(); char b[400]; const char *s = t && t->nh && t->h[t->at].title ? t->h[t->at].title : ""; snprintf(b, sizeof b, "%.300s%s%s", s, *s ? " - " : "", priv ? "Dimensions (private)" : "Dimensions"); WCHAR *w = w8(b); if (w) SetWindowTextW(hMain, w); free(w); }
static void title_(void *c, web_page *p, const char *s)
{
    (void)c;
    Tab *t = tab_of(p);
    if (!t || !t->nh) return;
    free(t->h[t->at].title);
    t->h[t->at].title = _strdup(s);
    if (logging) ui_log("[dimensions] title \"%.200s\"\n", s);
    if (t == T_()) title_text();
    redraw();
}
static void nav_free(Nav *n) { free(n->url); free(n->method); free(n->ctype); free(n->ref); free(n->body); memset(n, 0, sizeof *n); }
static void navigate(void *c, web_page *p, const char *url, const char *m, const char *ct, const void *b, int n, int fl)
{
    (void)c;
    Tab *t = tab_of(p);
    if (!t || (t->has_nav && !(fl & WEB_NAV_USER))) return;       /* carried out when the engine has returned */
    nav_free(&t->nav);
    t->nav.url = _strdup(url); t->nav.method = _strdup(m); t->nav.ctype = ct ? _strdup(ct) : NULL; t->nav.flags = fl;
    if (!t->inner && pre(web_url(p), "http")) t->nav.ref = _strdup(web_url(p));
    if (n > 0 && (t->nav.body = malloc((size_t)n))) { memcpy(t->nav.body, b, (size_t)n); t->nav.len = n; }
    t->has_nav = 1;
    PostMessageW(hMain, WM_NAV, 0, 0);
}
static void addr_show(void);
static void push(Tab *t, const char *url, int same_doc)
{
    while (t->nh > t->at + 1) { t->nh--; free(t->h[t->nh].url); free(t->h[t->nh].title); }
    if (t->nh > 100) { free(t->h[0].url); free(t->h[0].title); memmove(t->h, t->h + 1, (size_t)--t->nh * sizeof *t->h); t->at--; }
    Hist *q = realloc(t->h, (size_t)(t->nh + 1) * sizeof *q);
    if (!q) return;
    t->h = q;
    memset(&t->h[t->nh], 0, sizeof *q);
    t->h[t->nh].url = _strdup(url);
    if (!same_doc) t->docs++;
    t->h[t->nh].doc = t->docs;
    if (same_doc && t->nh && t->h[t->at].title) t->h[t->nh].title = _strdup(t->h[t->at].title);
    t->at = t->nh++;
}
static void url_changed(void *c, web_page *p, const char *url, int rep)
{
    (void)c;
    Tab *t = tab_of(p);
    int x;
    if (!t || !t->nh) return;
    if (rep) { free(t->h[t->at].url); t->h[t->at].url = _strdup(url); }
    else { web_scroll_pos(p, &x, &t->h[t->at].y); push(t, url, 1); }
    if (t == T_()) addr_show();
    redraw();
}
static void travel(Tab *t, int d);
static void history_(void *c, web_page *p, int d) { (void)c; Tab *t = tab_of(p); if (t && !t->has_nav) { t->nav.flags = -d; t->has_nav = 2; PostMessageW(hMain, WM_NAV, 0, 0); } }
/* a small window with a question and a text box (window.prompt) */
static WCHAR ask_text[2048]; static int ask_ok;
static void shut(HWND h) { static int busy; if (busy || !IsWindow(h)) return; busy = 1; EnableWindow(hMain, TRUE); DestroyWindow(h); busy = 0; }      /* our window must be enabled before: it is the one to become active again */
static LRESULT CALLBACK ask_wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_COMMAND && (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL)) { if (LOWORD(w) == IDOK) { GetDlgItemTextW(h, 10, ask_text, 2048); ask_ok = 1; } shut(h); return 0; }
    if (m == WM_CLOSE) { shut(h); return 0; }
    if (m == WM_CTLCOLORSTATIC || m == WM_CTLCOLOREDIT) { ui_edit_colors((HDC)w); return (LRESULT)ui_edit_brush(); }
    return DefWindowProcW(h, m, w, l);
}
static int modal(HWND h, int block)                                      /* until h is gone */
{
    MSG m;
    if (block) EnableWindow(hMain, FALSE);
    while (IsWindow(h)) {
        BOOL r = GetMessageW(&m, NULL, 0, 0);
        if (r <= 0) { PostQuitMessage(0); break; }
        if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE && (m.hwnd == h || IsChild(h, m.hwnd))) { shut(h); continue; }
        if (m.message == WM_KEYDOWN && m.wParam == VK_RETURN && IsChild(h, m.hwnd) && h != hList) { SendMessageW(h, WM_COMMAND, IDOK, 0); continue; }
        TranslateMessage(&m); DispatchMessageW(&m);
    }
    EnableWindow(hMain, TRUE);
    if (GetActiveWindow() != hMain) SetActiveWindow(hMain);
    SetFocus(hMain);
    return 1;
}
static int dialog(void *c, web_page *p, int kind, const char *text, const char *def, char *out, int cap)
{
    (void)c;
    static DWORD t0; static int n;
    char host[300] = "", cap_[400];
    if (GetTickCount() - t0 > 20000) { t0 = GetTickCount(); n = 0; }
    if (++n > 6 || inside > 1) return 0;                      /* a page that asks without end is not listened to any more */
    if (!web_url_host(web_url(p), host, sizeof host)) strcpy(host, "This page");
    snprintf(cap_, sizeof cap_, "%s says", host);
    WCHAR *wt = w8(text), *wc = w8(cap_);
    int r = 0;
    ui_log("[dimensions] dialog %d: %.200s\n", kind, text);
    inside++;
    if (kind < 2) r = MessageBoxW(hMain, wt ? wt : L"", wc ? wc : L"", kind ? MB_OKCANCEL | MB_ICONQUESTION : MB_OK) == IDOK;
    else {
        static ATOM a;
        if (!a) { WNDCLASSW k = { 0 }; k.lpfnWndProc = ask_wp; k.hInstance = GetModuleHandleW(NULL); k.lpszClassName = L"DimensionsAsk"; k.hCursor = LoadCursorW(NULL, IDC_ARROW); k.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1); a = RegisterClassW(&k); }
        RECT q;
        GetWindowRect(hMain, &q);
        HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME, L"DimensionsAsk", wc, WS_POPUP | WS_CAPTION | WS_SYSMENU, (q.left + q.right) / 2 - 210, q.top + 160, 420, 180, hMain, NULL, GetModuleHandleW(NULL), NULL), e, k;
        WCHAR *wd = w8(def ? def : "");
        k = CreateWindowExW(0, L"STATIC", wt, WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 14, 12, 380, 48, h, NULL, NULL, NULL); SendMessageW(k, WM_SETFONT, (WPARAM)ui_font(13, 0), 0);
        e = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", wd, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 14, 66, 380, 24, h, (HMENU)10, NULL, NULL); SendMessageW(e, WM_SETFONT, (WPARAM)ui_font(13, 0), 0);
        k = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 220, 102, 84, 28, h, (HMENU)IDOK, NULL, NULL); SendMessageW(k, WM_SETFONT, (WPARAM)ui_font(13, 0), 0);
        k = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE, 310, 102, 84, 28, h, (HMENU)IDCANCEL, NULL, NULL); SendMessageW(k, WM_SETFONT, (WPARAM)ui_font(13, 0), 0);
        free(wd);
        ShowWindow(h, SW_SHOW); SetFocus(e); SendMessageW(e, EM_SETSEL, 0, -1);
        ask_ok = 0;
        modal(h, 1);
        if (ask_ok) { char *s = n8(ask_text); if (s) snprintf(out, (size_t)cap, "%s", s); free(s); r = 1; }
    }
    inside--;
    free(wt); free(wc);
    if (late) PostMessageW(hMain, WM_NET, 1, 0);
    return r;
}
static LRESULT CALLBACK list_wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    HWND k = GetDlgItem(h, 1);
    if (m == WM_COMMAND && HIWORD(w) == LBN_SELCHANGE && !(GetKeyState(VK_UP) < 0 || GetKeyState(VK_DOWN) < 0)) { list_pick = (int)SendMessageW(k, LB_GETCURSEL, 0, 0); shut(h); return 0; }
    if (m == WM_ACTIVATE && LOWORD(w) == WA_INACTIVE) { shut(h); return 0; }
    if (m == WM_SETFOCUS) { SetFocus(k); return 0; }
    return DefWindowProcW(h, m, w, l);
}
static LRESULT CALLBACK list_kid(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_KEYDOWN && w == VK_RETURN) { list_pick = (int)SendMessageW(h, LB_GETCURSEL, 0, 0); shut(GetParent(h)); return 0; }
    return CallWindowProcW((WNDPROC)GetWindowLongPtrW(h, GWLP_USERDATA), h, m, w, l);
}
static int popup(void *c, web_page *p, const char *const *it, int n, int curi, int x, int y, int w)
{
    (void)c; (void)p;
    static ATOM a;
    if (inside > 1) return -1;                                 /* (1: the call into the engine that this comes from) */
    if (!a) { WNDCLASSW k = { 0 }; k.lpfnWndProc = list_wp; k.hInstance = GetModuleHandleW(NULL); k.lpszClassName = L"DimensionsList"; k.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1); k.hCursor = LoadCursorW(NULL, IDC_ARROW); a = RegisterClassW(&k); }
    RECT r = page_rc();
    POINT q = { r.left + x, r.top + y };
    int rows = n < 14 ? n : 14, hh = rows * 20 + 4;
    ClientToScreen(hMain, &q);
    if (q.y + hh > GetSystemMetrics(SM_CYSCREEN)) q.y -= hh + 22;
    hList = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"DimensionsList", L"", WS_POPUP | WS_BORDER, q.x, q.y, (w < 60 ? 60 : w) + 18, hh, hMain, NULL, GetModuleHandleW(NULL), NULL);
    RECT rc;
    GetClientRect(hList, &rc);
    HWND k = CreateWindowExW(0, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, 0, 0, rc.right, rc.bottom, hList, (HMENU)1, NULL, NULL);
    SetWindowLongPtrW(k, GWLP_USERDATA, SetWindowLongPtrW(k, GWLP_WNDPROC, (LONG_PTR)list_kid));
    SendMessageW(k, WM_SETFONT, (WPARAM)ui_font(13, 0), 0);
    SendMessageW(k, LB_SETITEMHEIGHT, 0, 20);
    for (int i = 0; i < n; i++) { WCHAR *s = w8(it[i]); SendMessageW(k, LB_ADDSTRING, 0, (LPARAM)(s ? s : L"")); free(s); }
    if (curi >= 0) SendMessageW(k, LB_SETCURSEL, (WPARAM)curi, 0);
    list_pick = -1;
    inside++;
    ShowWindow(hList, SW_SHOW); SetFocus(k);
    ui_log("[dimensions] list of %d at %d,%d\n", n, (int)q.x, (int)q.y);
    modal(hList, 0);                                          /* a click anywhere else closes it */
    ui_log("[dimensions] list closed: %d\n", list_pick);
    inside--;
    hList = NULL;
    if (late) PostMessageW(hMain, WM_NET, 1, 0);
    return list_pick;
}
static void clip_put(const char *s)
{
    WCHAR *w = w8(s);
    if (!w || !OpenClipboard(hMain)) { free(w); return; }
    EmptyClipboard();
    size_t n = 0;
    for (WCHAR *q = w; *q; q++) n += *q == L'\n' ? 2 : 1;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (n + 1) * 2);
    WCHAR *o = g ? GlobalLock(g) : NULL;
    if (o) { for (WCHAR *q = w; *q; q++) { if (*q == L'\n') *o++ = L'\r'; *o++ = *q; } *o = 0; GlobalUnlock(g); SetClipboardData(CF_UNICODETEXT, g); }
    CloseClipboard();
    free(w);
}
static void copy_(void *c, const char *s) { (void)c; clip_put(s); }
static int poll_(void *c, web_page *p) { (void)c; (void)p; return GetAsyncKeyState(VK_ESCAPE) < 0 && GetForegroundWindow() == hMain; }
static void log_(void *c, web_page *p, const char *s) { (void)c; (void)p; if (logging) ui_log("[dimensions] %.400s\n", s); }
static char *get_ck(void *c, web_page *p, const char *u) { (void)c; (void)p; return net_cookies(u, NULL, 1); }
static void set_ck(void *c, web_page *p, const char *u, const char *l) { (void)c; (void)p; net_set_cookie(u, NULL, l, 1); }
static void free_(void *c, void *m) { (void)c; free(m); }
static const web_host host = { NULL, now_ms, wall_ms, tz_min, random_, text_w, metrics, draw_t, fetch_, inval, title_, navigate, url_changed, history_, dialog, popup, copy_, poll_, log_, get_ck, set_ck, free_ };

/* ==== pages of our own ================================================================================== */
static const char head_[] = "<!doctype html><html><head><meta charset=utf-8><title>%s</title><style>body{margin:0;min-height:100vh;background:linear-gradient(#3a2316,#1c120b);color:#f7e9d8;font:15px/1.5 sans-serif}"
    ".box{max-width:560px;margin:0 auto;padding:90px 24px 24px;text-align:center}h1{font-size:26px;font-weight:400;margin:18px 0 10px}p{color:#d9c3ab;margin:8px 0}.a{word-break:break-all;color:#ffbd80}"
    "a.b{display:inline-block;margin:18px 6px 0;padding:9px 18px;border-radius:6px;background:#e8731a;color:#fff;text-decoration:none}a.c{background:#5a3a22}input{width:400px;font-size:16px;padding:10px 14px;border:1px solid #a5490f;border-radius:20px;background:#fff8f0;color:#2b1d14}small{color:#a88b70}</style></head><body><div class=box>"
    "<svg width=\"84\" height=\"84\" viewBox=\"0 0 84 84\"><circle cx=\"42\" cy=\"42\" r=\"40\" fill=\"#e8731a\"/><circle cx=\"42\" cy=\"42\" r=\"33\" fill=\"#2b1d14\"/><circle cx=\"42\" cy=\"42\" r=\"27\" fill=\"none\" stroke=\"#f28c38\" stroke-width=\"3\"/><circle cx=\"42\" cy=\"42\" r=\"18\" fill=\"none\" stroke=\"#f8a662\" stroke-width=\"3\"/><circle cx=\"42\" cy=\"42\" r=\"8\" fill=\"#ffd2a1\"/></svg>";
static void esc(char *o, int cap, const char *s) { int k = 0; for (; *s && k < cap - 8; s++) { if (*s == '<') k += sprintf(o + k, "&lt;"); else if (*s == '&') k += sprintf(o + k, "&amp;"); else if (*s == '"') k += sprintf(o + k, "&quot;"); else o[k++] = *s; } o[k] = 0; }
static void set_page(Tab *t, web_page *p)
{
    net_cancel(t->serial);
    t->serial = InterlockedIncrement(&next_serial);
    web_page *old = t->page;
    t->page = p;
    if (old) web_free(old);
}
static void show_inner(Tab *t, const char *title, const char *body)
{
    char *b = malloc(sizeof head_ + strlen(title) + strlen(body) + 40);
    if (!b) return;
    int n = sprintf(b, head_, title);
    n += sprintf(b + n, "%s</div></body></html>", body);
    RECT r = page_rc();
    web_page *p = web_new(&host, "about:dimensions", r.right - r.left, r.bottom - r.top, t->zoom, 1);
    set_page(t, p);
    t->inner = 1; t->loading = t->wait_doc = 0; t->blocked = 0;
    if (p) web_load(p, b, n, "text/html; charset=utf-8");
    free(b);
    due_now(t);
    redraw();
}
static void start_page(Tab *t)
{
    show_inner(t, "New tab", priv ? "<h1>Private window</h1><form action=\"https://search.brave.com/search\"><input name=q placeholder=\"Search or type an address\" autofocus></form><p>Cookies, storage and history of this window are gone when you close it. Other windows do not see them.</p>"
        : "<h1>Dimensions</h1><form action=\"https://search.brave.com/search\"><input name=q placeholder=\"Search or type an address\" autofocus></form><p><small>Trackers are blocked. Pages are loaded with encryption whenever they can be.</small></p>");
}
static void error_page(Tab *t, const Job *j)
{
    char u[3000], b[5000], host_[300] = "", hx[1200];
    const char *f = j->final_url ? j->final_url : j->url, *ti = "This page cannot be opened", *why = "Something went wrong with the connection.";
    int cont = 0;
    esc(u, sizeof u, f);
    web_url_host(f, host_, sizeof host_);
    esc(hx, sizeof hx, host_);
    char extra[1700] = "";
    switch (j->err) {
    case NE_NAME: ti = "This site was not found"; why = "No server has this name. Is the address spelled correctly, and is this computer online?"; break;
    case NE_CONNECT: ti = "This site does not answer"; why = "The server refused the connection or cannot be reached."; break;
    case NE_TIMEOUT: ti = "This site takes too long"; why = "The server did not answer in time."; break;
    case NE_CERT: {
        ti = "This connection is not secure";
        int k = j->secure_flags;
        why = k & 0x20 ? "The certificate has expired or is not valid yet." : k & 0x10 ? "The certificate belongs to another name than this address." : k & 0x8 ? "The certificate was signed by nobody this computer trusts." : k & 0x4 ? "The certificate was revoked." : "The server's certificate or its encryption is not in order.";
        snprintf(extra, sizeof extra, "<p>Somebody could be pretending to be <b>%s</b> to read what you send. Dimensions does not open this page.</p>", hx);
        break;
    }
    case NE_INSECURE: ti = "No secure connection"; why = "This site does not offer an encrypted connection."; snprintf(extra, sizeof extra, "<p>Everything you see and type on <b>%s</b> could be read and changed on the way. Never enter a password there.</p>", hx); cont = 1; break;
    case NE_TOOBIG: ti = "This page is too big"; why = "It is larger than Dimensions can show."; break;
    case NE_LOOP: ti = "This page leads in circles"; why = "The site keeps sending the browser from one address to another."; break;
    case NE_FILE: ti = "This file cannot be opened"; why = "It does not exist, or it cannot be read."; break;
    case NE_SCHEME: ti = "This kind of address is not supported"; why = "Dimensions opens http, https and file addresses."; break;
    }
    snprintf(b, sizeof b, "<h1>%s</h1><p>%s</p>%s<p class=a>%s</p><a class=b href=\"about:retry\">Try again</a>%s", ti, why, extra, u, cont ? "<a class=\"b c\" href=\"about:insecure\">Continue without encryption</a>" : "");
    ui_log("[dimensions] error %d (%d, 0x%x) %.300s: %s\n", j->err, j->winerr, (unsigned)j->secure_flags, f, ti);
    free(t->retry);
    t->retry = _strdup(f);
    show_inner(t, ti, b);
}

/* ==== tabs and going somewhere ================================================================================ */
static void nav_job(Tab *t, const char *url, Nav *n, int fresh)
{
    char u[WEB_URL_MAX];
    int up = 0;
    snprintf(u, sizeof u, "%s", url);
    if (pre(u, "http://") && !net_is_local(u) && !t->allow_http) {       /* https first; ports other than 80 stay as they are */
        char h[300] = "";
        const char *a = u + 7;
        web_url_host(u, h, sizeof h);
        if (strcmp(h, home_host) && !memchr(a, ':', strcspn(a, "/?#")) && strlen(u) + 2 < sizeof u) { memmove(u + 5, u + 4, strlen(u + 4) + 1); u[4] = 's'; up = 1; }
    }
    Job *j = net_job(WEB_DOC, u);
    if (!j) return;
    net_cancel(t->serial);
    t->serial = InterlockedIncrement(&next_serial);
    j->serial = t->serial; j->id = -1; j->upgraded = up; j->allow_http = t->allow_http; j->fresh = fresh;
    if (n && n->method && strcmp(n->method, "GET")) { free(j->method); j->method = _strdup(n->method); j->ctype = n->ctype; n->ctype = NULL; j->body = n->body; j->body_len = n->len; n->body = NULL; }
    if (n && n->ref) { j->referrer = _strdup(n->ref); j->page_url = _strdup(n->ref); }
    t->loading = t->wait_doc = 1; t->t0 = GetTickCount();
    t->allow_http = 0;
    snprintf(t->pend_url, sizeof t->pend_url, "%s", u);
    net_send(j);
    if (t == T_()) addr_show();
    redraw();
}
static void go(Tab *t, const char *url, int add)              /* add: a new place in the history */
{
    char u[WEB_URL_MAX];
    int x;
    if (t->page && t->nh) web_scroll_pos(t->page, &x, &t->h[t->at].y);
    if (!web_url_join(NULL, url, u, sizeof u)) return;
    if (add) push(t, u, 0);
    t->scroll_to = add ? 0 : t->h[t->at].y;
    if (!strcmp(u, "about:start") || !strcmp(u, "about:blank")) { start_page(t); if (t == T_()) addr_show(); return; }
    nav_job(t, u, NULL, 0);
}
static void reload(Tab *t, int fresh) { if (!t->nh) return; int x, y = 0; if (t->page && !t->inner) web_scroll_pos(t->page, &x, &y); t->scroll_to = y; if (!strncmp(t->h[t->at].url, "about:", 6)) start_page(t); else nav_job(t, t->h[t->at].url, NULL, fresh); }
static void stop(Tab *t) { net_cancel(t->serial); t->serial = InterlockedIncrement(&next_serial); t->loading = t->wait_doc = 0; if (t == T_()) addr_show(); redraw(); }
static void travel(Tab *t, int d)
{
    int to = t->at + d, x;
    if (to < 0 || to >= t->nh || !d) return;
    if (t->page && !t->inner) web_scroll_pos(t->page, &x, &t->h[t->at].y);
    int same = t->page && !t->inner && !t->loading && t->h[to].doc == t->h[t->at].doc;
    t->at = to;
    if (same) { web_set_url(t->page, t->h[to].url); web_scroll_to(t->page, 0, t->h[to].y); due_now(t); if (t == T_()) addr_show(); redraw(); }
    else go(t, t->h[to].url, 0);
    if (t == T_()) title_text();
}
static void select_tab(int i)
{
    if (i < 0 || i >= ntabs) return;
    if (T_() && T_()->page && i != cur) web_focus(T_()->page, 0);
    cur = i;
    RECT r = page_rc();
    if (T_()->page) { web_resize(T_()->page, r.right - r.left, r.bottom - r.top); web_focus(T_()->page, GetFocus() == hMain); due_now(T_()); }
    status_[0] = 0;
    title_text(); addr_show(); redraw();
}
static Tab *tab_new(const char *url, int show)
{
    if (ntabs >= MAX_TABS) return NULL;
    Tab *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->zoom = 1;
    int at = ntabs ? cur + 1 : 0;
    memmove(tabs + at + 1, tabs + at, (size_t)(ntabs - at) * sizeof *tabs);
    tabs[at] = t;
    ntabs++;
    if (show || ntabs == 1) cur = at;
    go(t, url && *url ? url : "about:start", 1);
    if (cur == at) select_tab(at);
    ui_log("[dimensions] tab %d of %d\n", at + 1, ntabs);
    return t;
}
static void tab_close(int i)
{
    if (i < 0 || i >= ntabs || inside) return;
    Tab *t = tabs[i];
    set_page(t, NULL);
    memmove(tabs + i, tabs + i + 1, (size_t)(ntabs - i - 1) * sizeof *tabs);
    ntabs--;
    for (int k = 0; k < t->nh; k++) { free(t->h[k].url); free(t->h[k].title); }
    nav_free(&t->nav); free(t->h); free(t->retry); free(t);
    if (!ntabs) { DestroyWindow(hMain); return; }
    if (cur > i || cur >= ntabs) cur--;
    if (cur < 0) cur = 0;
    select_tab(cur);
}
static void do_navs(void)
{
    for (int i = 0; i < ntabs; i++) {
        Tab *t = tabs[i];
        if (!t->has_nav) continue;
        Nav n = t->nav;
        int kind = t->has_nav;
        memset(&t->nav, 0, sizeof t->nav);
        t->has_nav = 0;
        if (kind == 2) { travel(t, -n.flags); continue; }
        if (!n.url) { nav_free(&n); continue; }
        if (t->inner && pre(n.url, "about:")) {               /* the buttons of our own pages */
            char *r = t->retry ? _strdup(t->retry) : NULL;
            if (r && !strcmp(n.url, "about:retry")) nav_job(t, r, NULL, 1);
            else if (r && !strcmp(n.url, "about:insecure")) { web_url_host(r, home_host, sizeof home_host); t->allow_http = 1; nav_job(t, r, NULL, 1); }
            else if (r && !strcmp(n.url, "about:save")) {
                WCHAR f[MAX_PATH] = L"";
                char nm[200];
                const char *e = strpbrk(r + 8, "?#"), *s;
                int l = e ? (int)(e - r) : (int)strlen(r);
                for (s = r + l; s > r && s[-1] != '/'; s--) ;
                snprintf(nm, sizeof nm, "%.*s", (int)(r + l - s), s);
                for (char *q = nm; *q; q++) if (strchr("\\/:*?\"<>|%", *q) || (unsigned char)*q < 32) *q = '_';
                WCHAR *wn = w8(*nm ? nm : "download");
                if (wn) lstrcpynW(f, wn, MAX_PATH - 1);
                free(wn);
                OPENFILENAMEW of;
                ZeroMemory(&of, sizeof of);
                of.lStructSize = sizeof of; of.hwndOwner = hMain; of.lpstrFile = f; of.nMaxFile = MAX_PATH; of.lpstrFilter = L"All files (*.*)\0*.*\0"; of.lpstrTitle = L"Save as"; of.Flags = OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY;
                inside++;
                int ok = GetSaveFileNameW(&of);
                inside--;
                if (ok) { Job *j = net_job(WEB_DOC, r); if (j) { j->save = _wcsdup(f); j->allow_http = 1; net_send(j); snprintf(status_, sizeof status_, "Saving..."); redraw(); } }
            }
            free(r); nav_free(&n);
            continue;
        }
        if (pre(n.url, "mailto:")) { snprintf(status_, sizeof status_, "There is no mail program: %.400s", n.url + 7); redraw(); nav_free(&n); continue; }
        if (n.flags & WEB_NAV_NEWTAB) { Tab *q = tab_new(n.url, 1); if (q && n.ref) { /* (the first request is under way without a referrer: that is fine) */ } nav_free(&n); continue; }
        if (n.flags & WEB_NAV_RELOAD) { reload(t, 1); nav_free(&n); continue; }
        if (!pre(n.url, "http") && !pre(n.url, "file:")) { nav_free(&n); continue; }
        int x;
        if (t->page && t->nh) web_scroll_pos(t->page, &x, &t->h[t->at].y);
        if (n.flags & WEB_NAV_REPLACE && t->nh) { free(t->h[t->at].url); t->h[t->at].url = _strdup(n.url); t->docs++; t->h[t->at].doc = t->docs; } else push(t, n.url, 0);
        t->scroll_to = 0;
        nav_job(t, n.url, &n, 0);
        nav_free(&n);
    }
}
static void loaded(Tab *t)                                    /* the document or a part of it came */
{
    if (t->loading && !t->wait_doc && t->page && !web_loading(t->page)) {
        t->loading = 0;
        int w, h;
        web_doc_size(t->page, &w, &h);
        RECT r = page_rc();
        POINT o = { r.left, r.top };
        ClientToScreen(hMain, &o);
        ui_log("[dimensions] loaded %.300s \"%.200s\" %d x %d in %u ms, at %d,%d\n", web_url(t->page), web_title(t->page), w, h, (unsigned)(GetTickCount() - t->t0), (int)o.x, (int)o.y);
        if (t == T_()) addr_show();
        redraw();
    }
}
static void answer(Job *j)
{
    Tab *t = NULL;
    if (j->save) { char *s = n8(j->save); snprintf(status_, sizeof status_, j->err || j->status != 200 ? "The file could not be saved" : "Saved: %.500s", s ? s : ""); ui_log("[dimensions] saved %d bytes, error %d\n", j->body_len, j->err); free(s); redraw(); net_free(j); return; }
    for (int i = 0; i < ntabs; i++) if (tabs[i]->serial == j->serial) t = tabs[i];
    if (!t || j->err == NE_STOPPED) { net_free(j); return; }
    if (j->id >= 0) {
        web_response r = { j->err ? 0 : j->status, j->final_url, j->type, j->rhead, j->data, j->len, j->err == NE_CERT ? "the certificate is not in order" : j->err ? "no answer" : NULL };
        web_fetched(t->page, j->id, &r);
        due_now(t);
        loaded(t);
    } else if (j->err) error_page(t, j);
    else if (j->download) {
        char u[3000], b[4200];
        esc(u, sizeof u, j->final_url);
        snprintf(b, sizeof b, "<h1>This is a file, not a page</h1><p>Nothing was downloaded yet.</p><p class=a>%s</p><p><small>%.100s</small></p><a class=b href=\"about:save\">Save it...</a>", u, j->type ? j->type : "");
        free(t->retry);
        t->retry = _strdup(j->final_url);
        ui_log("[dimensions] a file: %.300s\n", j->final_url);
        show_inner(t, "A file", b);
    } else {
        RECT r = page_rc();
        web_page *p = web_new(&host, j->final_url, r.right - r.left, r.bottom - r.top, t->zoom, 1);
        LONG keep = t->serial;
        set_page(t, p);
        (void)keep;
        t->inner = 0; t->wait_doc = 0; t->blocked = 0; t->crashed = 0; status_[0] = 0;
        if (t->nh) { free(t->h[t->at].url); t->h[t->at].url = _strdup(j->final_url); }
        if (p) {
            if (j->referrer) web_set_referrer(p, web_same_origin(j->referrer, j->final_url) ? j->referrer : NULL);
            web_load(p, j->data ? j->data : "", j->len, j->type);
            web_focus(p, t == T_() && GetFocus() == hMain);
            if (t->scroll_to) web_scroll_to(p, 0, t->scroll_to);
            due_now(t);
            if (logging) ui_log("[dimensions] document %.300s status %d, %d bytes%s\n", j->final_url, j->status, j->len, j->http2 ? ", HTTP/2" : "");
        }
        if (t == T_()) { addr_show(); title_text(); }
        loaded(t);
    }
    redraw();
    net_free(j);
}
static void pump(void)                                        /* timers of the pages */
{
    if (inside) return;
    DWORD now = GetTickCount(), next = 1000;
    int any = 0;
    for (int i = 0; i < ntabs; i++) {
        Tab *t = tabs[i];
        if (!t->page) continue;
        if (t->waits && (int)(now - t->due) >= 0) {
            inside++;
            int ms = web_tick(t->page);
            inside--;
            if (t != tabs[i]) return;
            if (i != cur && ms >= 0 && ms < 1000) ms = 1000;   /* pages nobody looks at get a turn once a second */
            t->waits = ms >= 0; t->due = GetTickCount() + (DWORD)(ms > 0 ? ms : 0);
            loaded(t);
            if (web_dead(t->page) && !t->crashed) { t->crashed = 1; t->loading = 0; ui_log("[dimensions] page stopped: too much memory\n"); free(t->retry); t->retry = _strdup(t->h[t->at].url); show_inner(t, "This page was stopped", "<h1>This page was stopped</h1><p>It wanted more memory than a page may have. The other tabs are not affected.</p><a class=b href=\"about:retry\">Load it again</a>"); }
        }
        if (t->waits) { int d = (int)(t->due - GetTickCount()); any = 1; if (d < 1) d = 1; if ((DWORD)d < next) next = (DWORD)d; }
    }
    if (any) SetTimer(hMain, 1, next < 10 ? 10 : next, NULL); else KillTimer(hMain, 1);
}

/* ==== the address bar ============================================================================================ */
static void addr_show(void)
{
    Tab *t = T_();
    if (!t || GetFocus() == hAddr) return;
    const char *u = t->loading && !t->inner ? t->pend_url : t->nh ? t->h[t->at].url : "";
    if (t->loading && t->pend_url[0]) u = t->pend_url;
    if (!strncmp(u, "about:", 6)) u = "";
    WCHAR *w = w8(u);
    if (w) SetWindowTextW(hAddr, w);
    free(w);
}
static void enc_query(char *o, int cap, const char *s) { int k = 0; for (; *s && k < cap - 4; s++) { unsigned char c = (unsigned char)*s; if ((c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || strchr("-._~", c)) o[k++] = (char)c; else if (c == ' ') o[k++] = '+'; else k += sprintf(o + k, "%%%02X", c); } o[k] = 0; }
/* what was typed: an address, a file or words to search for */
static void addr_go(const char *in, int newtab)
{
    char s[2100], u[WEB_URL_MAX] = "";
    while (*in == ' ' || *in == '\t') in++;
    snprintf(s, sizeof s, "%s", in);
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0;
    if (!n) return;
    int blank = strchr(s, ' ') != NULL;
    size_t hl = strcspn(s, "/?#");
    char *dot = memchr(s, '.', hl), *colon = memchr(s, ':', hl);
    if (pre(s, "http://") || pre(s, "https://") || pre(s, "file:") || !strcmp(s, "about:start")) snprintf(u, sizeof u, "%s", s);
    else if (((s[0] | 32) >= 'a' && (s[0] | 32) <= 'z') && s[1] == ':' && (s[2] == '\\' || s[2] == '/')) { int k = sprintf(u, "file:///"); for (char *q = s; *q && k < 6000; q++) { if (*q == '\\') u[k++] = '/'; else if (*q == ' ' || *q == '%' || *q == '#' || *q == '?') k += sprintf(u + k, "%%%02X", *q); else u[k++] = *q; } u[k] = 0; }
    else if (!blank && ((dot && dot != s && dot[1] && dot != s + hl - 1) || pre(s, "localhost") || (colon && colon[1] >= '0' && colon[1] <= '9'))) { char t[2200]; snprintf(t, sizeof t, "http://%s", s); snprintf(u, sizeof u, "%s%s", net_is_local(t) ? "http://" : "https://", s); if (colon && !net_is_local(t)) snprintf(u, sizeof u, "https://%s", s); }
    else { char q[6400]; enc_query(q, sizeof q, s); snprintf(u, sizeof u, "%s%s", SEARCH, q); }
    ui_log("[dimensions] go %.300s\n", u);
    SetFocus(hMain);
    if (newtab || !T_()) tab_new(u, 1); else go(T_(), u, 1);
}
static LRESULT CALLBACK addr_wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_KEYDOWN && w == VK_RETURN) { WCHAR t[2048]; GetWindowTextW(h, t, 2048); char *s = n8(t); if (s) addr_go(s, GetKeyState(VK_MENU) < 0); free(s); return 0; }
    if (m == WM_KEYDOWN && w == VK_ESCAPE) { SetFocus(hMain); addr_show(); return 0; }
    if (m == WM_CHAR && w < 32 && w != 8 && w != 1 && w != 3 && w != 22 && w != 24 && w != 26) return 0;      /* what is left of a shortcut */
    if (m == WM_LBUTTONDOWN && GetFocus() != h) { SetFocus(h); SendMessageW(h, EM_SETSEL, 0, -1); return 0; }
    if (m == WM_SETFOCUS || m == WM_KILLFOCUS) redraw();
    return CallWindowProcW(addr_proc, h, m, w, l);
}
static void find_run(int dir)
{
    WCHAR t[200];
    GetWindowTextW(hFind, t, 200);
    char *s = n8(t);
    int c = 0, n = 0;
    if (T_() && T_()->page) n = web_find(T_()->page, s && *s ? s : NULL, dir, &c);
    if (s && *s) snprintf(status_, sizeof status_, n ? "%d of %d" : "Not found", c, n); else status_[0] = 0;
    if (s && *s) ui_log("[dimensions] find \"%.100s\": %d of %d\n", s, c, n);
    free(s);
    redraw();
}
static void find_show(int on)
{
    if (on && !finding) { finding = 1; layout(); ShowWindow(hFind, SW_SHOW); }
    if (on) { SetFocus(hFind); SendMessageW(hFind, EM_SETSEL, 0, -1); return; }
    if (!finding) return;
    finding = 0; status_[0] = 0;
    ShowWindow(hFind, SW_HIDE);
    if (T_() && T_()->page) web_find(T_()->page, NULL, 0, NULL);
    layout();
    SetFocus(hMain);
}
static LRESULT CALLBACK find_wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_KEYDOWN && (w == VK_RETURN || w == VK_F3)) { find_run(GetKeyState(VK_SHIFT) < 0 ? -1 : 1); return 0; }
    if (m == WM_KEYDOWN && w == VK_ESCAPE) { find_show(0); return 0; }
    if (m == WM_CHAR && w < 32 && w != 8 && w != 1 && w != 3 && w != 22 && w != 24 && w != 26) return 0;      /* what is left of a shortcut */
    LRESULT r = CallWindowProcW(find_proc, h, m, w, l);
    if (m == WM_CHAR) find_run(0);
    return r;
}

/* ==== drawing ========================================================================================================= */
enum { B_BACK, B_FWD, B_LOAD, B_SHIELD, B_ZOOM, B_MENU, B_NEW, B_FPREV, B_FNEXT, B_FCLOSE, B_TAB = 100, B_X = 200 };
static RECT btn[10];
static int tab_w(void) { RECT r; GetClientRect(hMain, &r); int w = (r.right - 52) / (ntabs ? ntabs : 1); return w > 220 ? 220 : w < 40 ? 40 : w; }
static RECT tab_rc(int i) { int w = tab_w(); RECT r = { 8 + i * w, 6, 8 + i * w + w - 3, TABS_H }; return r; }
static void rings(float x, float y, float s) { cv_circle(&cv, x + s / 2, y + s / 2, s / 2, 0xe8731a, 255); cv_circle(&cv, x + s / 2, y + s / 2, s * .39f, 0x2b1d14, 255); cv_ring(&cv, x + s / 2, y + s / 2, s * .27f, s * .08f, 0xf8a662, 255); cv_circle(&cv, x + s / 2, y + s / 2, s * .1f, 0xffd2a1, 255); }
static void icon_btn(int b, int ic, int x, int on)
{
    SetRect(&btn[b], x, TABS_H + 5, x + 32, TABS_H + 37);
    if (hot == b && on) cv_round(&cv, (float)x, TABS_H + 5, 32, 32, 6, pressed == b ? T.press : T.hover, 255);
    ui_icon(&cv, ic, (float)x + 7, TABS_H + 12, 18, on ? T.text : mix(T.dim, T.panel, 140), NULL);
}
static void draw_ui(void)
{
    RECT r;
    GetClientRect(hMain, &r);
    u32 strip = priv ? 0x2a1a2e : T.bar;
    Tab *t = T_();
    cv_fill(&cv, 0, 0, r.right, TABS_H, strip);
    for (int i = 0; i < ntabs; i++) {
        RECT q = tab_rc(i);
        int w = q.right - q.left, on = i == cur, h = hot == B_TAB + i || hot == B_X + i;
        if (on || h) { cv_round(&cv, (float)q.left, (float)q.top, (float)w, TABS_H - 6 + 8, 8, on ? T.panel : mix(strip, T.bar_hover, 200), 255); }
        const char *s = tabs[i]->nh && tabs[i]->h[tabs[i]->at].title && *tabs[i]->h[tabs[i]->at].title ? tabs[i]->h[tabs[i]->at].title : tabs[i]->nh && strncmp(tabs[i]->h[tabs[i]->at].url, "about:", 6) ? tabs[i]->h[tabs[i]->at].url : "New tab";
        if (tabs[i]->loading) { DWORD a = GetTickCount() / 4 % 360; cv_arc(&cv, (float)q.left + 17, 21, 6, 2, (float)a, (float)a + 250, T.accent, 255); } else rings((float)q.left + 10, 14, 14);
        WCHAR *ws = w8(s);
        if (w > 74) cv_text_in(&cv, ui_font(12, 0), q.left + 30, q.top, w - 52, TABS_H - 6, ws ? ws : L"", on ? T.text : T.bar_text, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        free(ws);
        if (on || h) { int x = q.right - 21; if (hot == B_X + i) cv_round(&cv, (float)x, 13, 16, 16, 4, T.press, 255); ui_icon(&cv, IC_CLOSE, (float)x + 2, 15, 12, on ? T.text : T.bar_text, NULL); }
    }
    { int x = 8 + ntabs * tab_w() + 4; SetRect(&btn[B_NEW], x, 7, x + 28, TABS_H - 2); if (hot == B_NEW) cv_round(&cv, (float)x, 7, 28, 27, 6, T.bar_hover, 255); cv_line(&cv, (float)x + 9, 20.5f, (float)x + 19, 20.5f, 1.6f, T.bar_text, 255); cv_line(&cv, (float)x + 14, 15.5f, (float)x + 14, 25.5f, 1.6f, T.bar_text, 255); }
    cv_fill(&cv, 0, TABS_H, r.right, BAR_H, T.panel);
    cv_fill(&cv, 0, TABS_H + BAR_H - 1, r.right, 1, T.border);
    icon_btn(B_BACK, IC_BACK, 6, t && t->at > 0);
    icon_btn(B_FWD, IC_FORWARD, 40, t && t->at + 1 < t->nh);
    icon_btn(B_LOAD, t && t->loading ? IC_CLOSE : IC_REFRESH, 74, 1);
    int ax = 114, aw = r.right - 114 - 44 - 6;
    cv_round(&cv, (float)ax, TABS_H + 6, (float)aw, 30, 15, T.bg, 255);
    cv_round_line(&cv, (float)ax, TABS_H + 6, (float)aw, 30, 15, 1, GetFocus() == hAddr ? T.accent : T.border, 255);
    /* what kind of connection: a lock for https, a warning for http */
    const char *u = t && t->page && !t->inner ? web_url(t->page) : "";
    if (pre(u, "https:")) { cv_round(&cv, (float)ax + 11, TABS_H + 19, 12, 9, 2, T.dim, 255); cv_ring(&cv, (float)ax + 17, TABS_H + 18, 4, 1.6f, T.dim, 255); cv_fill(&cv, ax + 11, TABS_H + 19, 12, 2, T.dim); }
    else if (pre(u, "http:")) { cv_tri(&cv, (float)ax + 17, TABS_H + 14, (float)ax + 10, TABS_H + 27, (float)ax + 24, TABS_H + 27, 0xc0392b, 255); cv_fill(&cv, ax + 16, TABS_H + 18, 2, 5, 0xffffff); }
    else ui_icon(&cv, IC_SEARCH, (float)ax + 10, TABS_H + 14, 14, T.dim, NULL);
    WCHAR s[60];
    int sx = ax + aw - 8, sh = t && !t->inner && t->page;
    SetRectEmpty(&btn[B_SHIELD]); SetRectEmpty(&btn[B_ZOOM]);
    if (sh) {
        if (t->shields_off) lstrcpyW(s, L"Shields off"); else wsprintfW(s, L"Shields on \u00b7 %d", t->blocked);
        int w = cv_text_w(&cv, ui_font(12, 0), s) + 30;
        SetRect(&btn[B_SHIELD], sx - w, TABS_H + 9, sx, TABS_H + 33);
        cv_round(&cv, (float)(sx - w), TABS_H + 9, (float)w, 24, 12, hot == B_SHIELD ? T.press : T.hover, 255);
        ui_icon(&cv, IC_SHIELD, (float)(sx - w) + 7, TABS_H + 14, 14, t->shields_off ? T.dim : T.accent, NULL);
        cv_text_in(&cv, ui_font(12, 0), sx - w + 25, TABS_H + 9, w - 26, 24, s, T.text, DT_SINGLELINE | DT_VCENTER);
        sx -= w + 6;
    }
    if (t && fabs(t->zoom - 1) > .01) { wsprintfW(s, L"%d%%", (int)(t->zoom * 100 + .5)); int w = cv_text_w(&cv, ui_font(12, 0), s) + 14; SetRect(&btn[B_ZOOM], sx - w, TABS_H + 9, sx, TABS_H + 33); cv_text_in(&cv, ui_font(12, 0), sx - w, TABS_H + 9, w, 24, s, T.dim, DT_SINGLELINE | DT_VCENTER | DT_CENTER); }
    icon_btn(B_MENU, IC_LIST, r.right - 40, 1);
    if (finding) {
        int y = r.bottom - FIND_H;
        cv_fill(&cv, 0, y, r.right, FIND_H, T.panel);
        cv_fill(&cv, 0, y, r.right, 1, T.border);
        cv_round(&cv, 10, (float)y + 6, 270, 28, 5, T.bg, 255);
        cv_round_line(&cv, 10, (float)y + 6, 270, 28, 5, 1, T.border, 255);
        static const int ic[3] = { IC_CHEVRON_UP, IC_CHEVRON, IC_CLOSE };
        for (int i = 0; i < 3; i++) { int x = 288 + i * 32; SetRect(&btn[B_FPREV + i], x, y + 6, x + 28, y + 34); if (hot == B_FPREV + i) cv_round(&cv, (float)x, (float)y + 6, 28, 28, 5, T.hover, 255); if (i == 1) { cv_line(&cv, (float)x + 9, (float)y + 17, (float)x + 14, (float)y + 22, 1.6f, T.text, 255); cv_line(&cv, (float)x + 14, (float)y + 22, (float)x + 19, (float)y + 17, 1.6f, T.text, 255); } else ui_icon(&cv, ic[i], (float)x + 7, (float)y + 13, 14, T.text, NULL); }
        WCHAR *w = w8(status_);
        if (w) cv_text(&cv, ui_font(12, 0), 396, y + 13, w, T.dim);
        free(w);
    }
}
static void paint(HDC dc)
{
    RECT r, p = page_rc();
    GetClientRect(hMain, &r);
    if (r.right < 1 || r.bottom < 1) return;
    if (!inside) {                                            /* while the engine waits for an answer, the last picture stays */
        cv_size(&cv, r.right, r.bottom);
        Tab *t = T_();
        if (t && t->page) {
            GdiFlush();
            web_canvas c = { cv.px + (size_t)p.top * (size_t)cv.w, cv.w, p.bottom - p.top, cv.w };
            (void)c;
            web_canvas whole = { cv.px, cv.w, p.bottom, cv.w };
            inside++;
            web_paint(t->page, &whole, p.left, p.top);
            inside--;
            GdiFlush();
            /* scroll bar: how far down the page */
            int w, h, x, y, vh = p.bottom - p.top;
            web_doc_size(t->page, &w, &h); web_scroll_pos(t->page, &x, &y);
            if (h > vh) { int bh = vh * vh / h; if (bh < 28) bh = 28; int by = (int)((double)(vh - bh) * y / (h - vh)); cv_round(&cv, (float)p.right - 10, (float)(p.top + by) + 2, 7, (float)bh - 4, 3.5f, 0x8a6a50, tracking ? 255 : 170); }
        } else cv_fill(&cv, 0, p.top, r.right, p.bottom - p.top, T.bg);
        draw_ui();
        const char *s = t && t->page ? web_hover_link(t->page) : NULL;
        if (!s && !finding && status_[0]) s = status_;
        if (s) {
            char q[300];
            snprintf(q, sizeof q, "%.290s", s);
            WCHAR *w = w8(q);
            int tw = w ? cv_text_w(&cv, ui_font(12, 0), w) + 16 : 0;
            if (tw > r.right * 2 / 3) tw = r.right * 2 / 3;
            cv_fill(&cv, 0, p.bottom - 22, tw, 22, T.panel); cv_fill(&cv, 0, p.bottom - 22, tw, 1, T.border); cv_fill(&cv, tw, p.bottom - 22, 1, 22, T.border);
            if (w) cv_text_in(&cv, ui_font(12, 0), 8, p.bottom - 22, tw - 12, 22, w, T.text, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            free(w);
        }
    }
    cv_show_wnd(&cv, dc, hMain);
}
static void layout(void)
{
    RECT r;
    GetClientRect(hMain, &r);
    int rx = 114 + (r.right - 114 - 50) - 150;
    MoveWindow(hAddr, 146, TABS_H + 13, rx - 146 > 40 ? rx - 146 : 40, 18, TRUE);
    MoveWindow(hFind, 18, r.bottom - FIND_H + 12, 254, 18, TRUE);
    RECT p = page_rc();
    if (!inside && T_() && T_()->page) { web_resize(T_()->page, p.right - p.left, p.bottom - p.top); due_now(T_()); }
    redraw();
}

/* ==== mouse, keys, menu =================================================================================================== */
static int hit(int x, int y)
{
    if (y < TABS_H) { for (int i = 0; i < ntabs; i++) { RECT q = tab_rc(i); if (x >= q.left && x < q.right) return x >= q.right - 22 && (tab_w() > 74 || i == cur) ? B_X + i : B_TAB + i; } }
    for (int i = 0; i < 10; i++) { if (i >= B_FPREV && !finding) continue; if (pt_in(x, y, &btn[i])) return i; }
    return -1;
}
static void set_zoom(Tab *t, double z) { if (z < .3) z = .3; if (z > 4) z = 4; t->zoom = z; if (t->page) { web_zoom(t->page, z); due_now(t); } redraw(); }
static void do_copy(int cut) { Tab *t = T_(); char *s = t && t->page ? web_selection(t->page, cut) : NULL; if (s) { clip_put(s); ui_log("[dimensions] copied: %.200s\n", s); web_mem_free(t->page, s); } }
static void do_paste(void)
{
    Tab *t = T_();
    if (!t || !t->page || !OpenClipboard(hMain)) return;
    HANDLE g = GetClipboardData(CF_UNICODETEXT);
    const WCHAR *w = g ? GlobalLock(g) : NULL;
    char *s = w ? n8(w) : NULL;
    if (w) GlobalUnlock(g);
    CloseClipboard();
    if (s && strlen(s) < 1000000) web_text(t->page, s);
    free(s);
    due_now(t);
}
static void new_window(int p)
{
    WCHAR me[MAX_PATH], c[MAX_PATH + 40];
    GetModuleFileNameW(NULL, me, MAX_PATH);
    wsprintfW(c, L"\"%s\"%s", me, p ? L" -private" : L"");
    ui_run(c);
}
static void command(int id)
{
    Tab *t = T_();
    if (!t) return;
    switch (id) {
    case 1: tab_new(NULL, 1); SetFocus(hAddr); break;
    case 2: new_window(0); break;
    case 3: new_window(1); break;
    case 4: find_show(1); break;
    case 5: set_zoom(t, t->zoom + (t->zoom < 1.45 ? .1 : .25)); break;
    case 6: set_zoom(t, t->zoom - (t->zoom < 1.55 ? .1 : .25)); break;
    case 7: set_zoom(t, 1); break;
    case 8: tab_close(cur); break;
    case 9: DestroyWindow(hMain); break;
    case 10: travel(t, -1); break;
    case 11: travel(t, 1); break;
    case 12: reload(t, 1); break;
    case 13: do_copy(0); break;
    case 14: if (t->page) web_select_all(t->page); redraw(); break;
    case 15: do_paste(); break;
    }
}
static void main_menu(void)
{
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"New tab\tCtrl+T"); AppendMenuW(m, MF_STRING, 2, L"New window\tCtrl+N"); AppendMenuW(m, MF_STRING, 3, L"New private window\tCtrl+Shift+N"); AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, 4, L"Find on this page...\tCtrl+F"); AppendMenuW(m, MF_STRING, 5, L"Larger\tCtrl++"); AppendMenuW(m, MF_STRING, 6, L"Smaller\tCtrl+-"); AppendMenuW(m, MF_STRING, 7, L"Normal size\tCtrl+0"); AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, 8, L"Close this tab\tCtrl+W"); AppendMenuW(m, MF_STRING, 9, L"Close Dimensions");
    POINT p = { btn[B_MENU].right, btn[B_MENU].bottom };
    ClientToScreen(hMain, &p);
    int id = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTALIGN, p.x, p.y, 0, hMain, NULL);
    DestroyMenu(m);
    if (id) command(id);
}
static void page_menu(int x, int y)
{
    Tab *t = T_();
    if (!t || !t->page) return;
    char link[2100] = "";
    const char *l = web_hover_link(t->page);
    if (l) snprintf(link, sizeof link, "%s", l);
    char *s = web_selection(t->page, 0);
    HMENU m = CreatePopupMenu();
    if (*link) { AppendMenuW(m, MF_STRING, 30, L"Open link in new tab"); AppendMenuW(m, MF_STRING, 31, L"Copy link address"); AppendMenuW(m, MF_SEPARATOR, 0, NULL); }
    AppendMenuW(m, MF_STRING | (t->at > 0 ? 0 : MF_GRAYED), 10, L"Back"); AppendMenuW(m, MF_STRING | (t->at + 1 < t->nh ? 0 : MF_GRAYED), 11, L"Forward"); AppendMenuW(m, MF_STRING, 12, L"Reload"); AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (s ? 0 : MF_GRAYED), 13, L"Copy"); if (web_editing(t->page)) AppendMenuW(m, MF_STRING, 15, L"Paste"); AppendMenuW(m, MF_STRING, 14, L"Select all");
    web_mem_free(t->page, s);
    POINT p = { x, y };
    ClientToScreen(hMain, &p);
    int id = (int)TrackPopupMenu(m, TPM_RETURNCMD, p.x, p.y, 0, hMain, NULL);
    DestroyMenu(m);
    if (id == 30) tab_new(link, 0); else if (id == 31) clip_put(link); else if (id) command(id);
    redraw();
}
static int mods(void) { return (GetKeyState(VK_SHIFT) < 0 ? WEB_SHIFT : 0) | (GetKeyState(VK_CONTROL) < 0 ? WEB_CTRL : 0) | (GetKeyState(VK_MENU) < 0 ? WEB_ALT : 0); }
static void set_cursor(int c)
{
    static const WCHAR *const id[] = { (const WCHAR *)IDC_ARROW, (const WCHAR *)IDC_HAND, (const WCHAR *)IDC_IBEAM, (const WCHAR *)IDC_WAIT, (const WCHAR *)IDC_SIZEALL, (const WCHAR *)IDC_NO, (const WCHAR *)IDC_CROSS };
    cur_now = LoadCursorW(NULL, id[c >= 0 && c < 7 ? c : 0]);
    SetCursor(cur_now);
}
static void page_mouse(int what, int x, int y, int button, int n)
{
    Tab *t = T_();
    RECT p = page_rc();
    if (!t || !t->page || inside) return;
    char *was = web_hover_link(t->page) ? _strdup(web_hover_link(t->page)) : NULL;
    inside++;
    int c = web_mouse(t->page, what, x - p.left, y - p.top, button, n, mods());
    inside--;
    set_cursor(c);
    const char *l = web_hover_link(t->page);
    if (!!l != !!was || (l && was && strcmp(l, was))) redraw();
    free(was);
    due_now(t);
}
static void bar_drag(int y) { Tab *t = T_(); RECT p = page_rc(); int w, h, vh = p.bottom - p.top; if (!t || !t->page) return; web_doc_size(t->page, &w, &h); int bh = vh * vh / (h > 0 ? h : 1); if (bh < 28) bh = 28; if (vh > bh && h > vh) web_scroll_to(t->page, 0, (int)((double)(y - p.top - tracking) * (h - vh) / (vh - bh))); redraw(); }
static int on_key(WPARAM k)                                   /* 1: it was a shortcut of the browser */
{
    int m = mods(), c = m & WEB_CTRL;
    Tab *t = T_();
    if (!t) return 0;
    if (c && !(m & WEB_ALT)) switch (k) {
        case 'T': command(1); return 1;
        case 'W': case VK_F4: tab_close(cur); return 1;
        case 'L': SetFocus(hAddr); SendMessageW(hAddr, EM_SETSEL, 0, -1); return 1;
        case 'F': find_show(1); return 1;
        case 'R': reload(t, 1); return 1;
        case 'N': new_window(m & WEB_SHIFT); return 1;
        case VK_TAB: select_tab((cur + (m & WEB_SHIFT ? ntabs - 1 : 1)) % ntabs); return 1;
        case VK_OEM_PLUS: case VK_ADD: command(5); return 1;
        case VK_OEM_MINUS: case VK_SUBTRACT: command(6); return 1;
        case '0': case VK_NUMPAD0: command(7); return 1;
        case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': select_tab((int)k - '1'); return 1;
        case '9': select_tab(ntabs - 1); return 1;
    }
    if (m & WEB_ALT) { if (k == VK_LEFT) { travel(t, -1); return 1; } if (k == VK_RIGHT) { travel(t, 1); return 1; } if (k == 'D') { SetFocus(hAddr); SendMessageW(hAddr, EM_SETSEL, 0, -1); return 1; } }
    if (k == VK_F5) { reload(t, 1); return 1; }
    if (k == VK_F6) { SetFocus(hAddr); SendMessageW(hAddr, EM_SETSEL, 0, -1); return 1; }
    if (k == VK_F3) { if (finding) find_run(m & WEB_SHIFT ? -1 : 1); else find_show(1); return 1; }
    return 0;
}
static void page_key(WPARAM k)
{
    static const struct { int vk, k; const char *n; } ks[] = { { VK_LEFT, WEB_K_LEFT, "ArrowLeft" }, { VK_RIGHT, WEB_K_RIGHT, "ArrowRight" }, { VK_UP, WEB_K_UP, "ArrowUp" }, { VK_DOWN, WEB_K_DOWN, "ArrowDown" }, { VK_HOME, WEB_K_HOME, "Home" }, { VK_END, WEB_K_END, "End" }, { VK_PRIOR, WEB_K_PGUP, "PageUp" }, { VK_NEXT, WEB_K_PGDN, "PageDown" },
        { VK_BACK, WEB_K_BACK, "Backspace" }, { VK_DELETE, WEB_K_DEL, "Delete" }, { VK_RETURN, WEB_K_ENTER, "Enter" }, { VK_TAB, WEB_K_TAB, "Tab" }, { VK_ESCAPE, WEB_K_ESC, "Escape" }, { VK_SPACE, WEB_K_SPACE, " " }, { VK_SHIFT, 0, "Shift" }, { VK_CONTROL, 0, "Control" } };
    Tab *t = T_();
    int m = mods(), c = 0;
    char n[8] = "";
    const char *name = NULL;
    if (!t || !t->page || inside) return;
    eat_char = 0;
    for (int i = 0; i < (int)(sizeof ks / sizeof *ks); i++) if (ks[i].vk == (int)k) { c = ks[i].k; name = ks[i].n; }
    if (!name) { UINT u = MapVirtualKeyW((UINT)k, 2) & 0xFFFF; if (u < 33 || u > 126) return; if (u >= 'A' && u <= 'Z' && !(m & WEB_SHIFT)) u += 32; n[0] = (char)u; name = n; }
    if (m & WEB_CTRL && !(m & WEB_ALT)) switch (k) { case 'C': case VK_INSERT: do_copy(0); return; case 'X': do_copy(1); redraw(); return; case 'V': do_paste(); return; case 'A': web_select_all(t->page); redraw(); return; }
    if (k == VK_ESCAPE && t->loading) { stop(t); return; }
    inside++;
    int used = web_key(t->page, c, name, m);
    inside--;
    if (used && (n[0] || k == VK_SPACE)) eat_char = 1;
    if (k == VK_SPACE && web_editing(t->page) && !used) eat_char = 0;
    if (k == VK_BACK && !used) travel(t, m & WEB_SHIFT ? 1 : -1);
    due_now(t);
}
static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
    switch (m) {
    case WM_NET:
        if (l) { Job *j = (Job *)l, **a = &late; j->next = NULL; while (*a) a = &(*a)->next; *a = j; }
        while (late && !inside) { Job *j = late; late = j->next; answer(j); }
        return 0;
    case WM_NAV: if (inside) { SetTimer(h, 2, 50, NULL); return 0; } do_navs(); return 0;
    case WM_TIMER: if (w == 2) { if (!inside) { KillTimer(h, 2); do_navs(); } return 0; } pump(); if (T_() && T_()->loading) { RECT q = { 0, 0, 4000, TABS_H }; InvalidateRect(h, &q, FALSE); } return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); paint(dc); EndPaint(h, &ps); return 0; }
    case WM_SIZE: if (w != SIZE_MINIMIZED && hAddr) layout(); return 0;
    case WM_GETMINMAXINFO: ((MINMAXINFO *)l)->ptMinTrackSize.x = 480; ((MINMAXINFO *)l)->ptMinTrackSize.y = 320; return 0;
    case WM_SETTINGCHANGE: theme_load(); redraw(); return 0;
    case WM_CTLCOLOREDIT: {                                   /* the two boxes lie on the background colour */
        static HBRUSH br; static u32 of;
        if (!br || of != T.bg) { if (br) DeleteObject(br); of = T.bg; br = CreateSolidBrush(RGB(of >> 16 & 255, of >> 8 & 255, of & 255)); }
        SetTextColor((HDC)w, RGB(T.text >> 16 & 255, T.text >> 8 & 255, T.text & 255)); SetBkColor((HDC)w, RGB(of >> 16 & 255, of >> 8 & 255, of & 255));
        return (LRESULT)br;
    }
    case WM_SETFOCUS: case WM_KILLFOCUS: if (!inside && T_() && T_()->page) { web_focus(T_()->page, m == WM_SETFOCUS); due_now(T_()); } return 0;
    case WM_SETCURSOR: if (LOWORD(l) == HTCLIENT && (HWND)w == h) { SetCursor(cur_now ? cur_now : LoadCursorW(NULL, IDC_ARROW)); return 1; } break;
    case WM_MOUSEMOVE: {
        if (!mouse_in) { TRACKMOUSEEVENT e = { sizeof e, TME_LEAVE, h, 0 }; TrackMouseEvent(&e); mouse_in = 1; }
        if (tracking) { bar_drag(y); return 0; }
        RECT p = page_rc();
        int k = page_down ? -1 : hit(x, y);
        if (k != hot) { hot = k; redraw(); }
        if (page_down || pt_in(x, y, &p)) page_mouse(0, x, y, 0, 0); else { set_cursor(0); if (T_() && T_()->page && web_hover_link(T_()->page)) page_mouse(3, 0, 0, 0, 0); }
        return 0;
    }
    case WM_MOUSELEAVE: mouse_in = 0; hot = -1; if (!page_down) page_mouse(3, 0, 0, 0, 0); redraw(); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        RECT p = page_rc();
        if (inside) return 0;
        if (pt_in(x, y, &p)) {
            Tab *t = T_();
            int dw, dh;
            if (GetFocus() != h) SetFocus(h);
            DWORD now = GetTickCount();
            clicks = now - last_click < GetDoubleClickTime() && abs(x - last_at.x) < 5 && abs(y - last_at.y) < 5 ? clicks + 1 : 1;
            last_click = now; last_at.x = x; last_at.y = y;
            SetCapture(h);
            if (t && t->page && x >= p.right - 11) {          /* the scroll bar */
                int sx, sy, vh = p.bottom - p.top;
                web_doc_size(t->page, &dw, &dh); web_scroll_pos(t->page, &sx, &sy);
                if (dh > vh) { int bh = vh * vh / dh; if (bh < 28) bh = 28; int by = (int)((double)(vh - bh) * sy / (dh - vh)); tracking = y - p.top - by; if (tracking < 1 || tracking >= bh) tracking = bh / 2; bar_drag(y); return 0; }
            }
            page_down = 1;
            page_mouse(1, x, y, 0, clicks);
            return 0;
        }
        pressed = hit(x, y);
        SetCapture(h);
        if (pressed >= B_TAB && pressed < B_X) { select_tab(pressed - B_TAB); pressed = -1; }
        redraw();
        return 0;
    }
    case WM_LBUTTONUP: {
        if (GetCapture() == h) ReleaseCapture();
        if (tracking) { tracking = 0; redraw(); return 0; }
        if (page_down) { page_down = 0; page_mouse(2, x, y, 0, clicks); return 0; }
        int k = hit(x, y), was = pressed;
        Tab *t = T_();
        pressed = -1;
        redraw();
        if (k != was || k < 0 || !t) return 0;
        if (k >= B_X) tab_close(k - B_X);
        else switch (k) {
            case B_BACK: travel(t, -1); break; case B_FWD: travel(t, 1); break;
            case B_LOAD: if (t->loading) stop(t); else reload(t, 1); break;
            case B_SHIELD: t->shields_off = !t->shields_off; ui_log("[dimensions] shields %s\n", t->shields_off ? "off" : "on"); reload(t, 1); break;
            case B_ZOOM: set_zoom(t, 1); break; case B_MENU: main_menu(); break; case B_NEW: command(1); break;
            case B_FPREV: find_run(-1); break; case B_FNEXT: find_run(1); break; case B_FCLOSE: find_show(0); break;
        }
        return 0;
    }
    case WM_MBUTTONDOWN: { RECT p = page_rc(); if (pt_in(x, y, &p)) page_mouse(1, x, y, 1, 1); return 0; }
    case WM_MBUTTONUP: { RECT p = page_rc(); int k = hit(x, y); if (pt_in(x, y, &p)) page_mouse(2, x, y, 1, 1); else if (k >= B_TAB) tab_close(k >= B_X ? k - B_X : k - B_TAB); return 0; }
    case WM_RBUTTONUP: { RECT p = page_rc(); if (pt_in(x, y, &p) && !inside) { page_mouse(1, x, y, 2, 1); page_mouse(2, x, y, 2, 1); page_menu(x, y); } return 0; }
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
        POINT q = { x, y };
        RECT p = page_rc();
        Tab *t = T_();
        int d = GET_WHEEL_DELTA_WPARAM(w);
        ScreenToClient(h, &q);
        if (!t || !t->page || inside) return 0;
        if (GetKeyState(VK_CONTROL) < 0) { command(d > 0 ? 5 : 6); return 0; }
        inside++;
        if (m == WM_MOUSEHWHEEL) web_wheel(t->page, q.x - p.left, q.y - p.top, d, 0); else if (GetKeyState(VK_SHIFT) < 0) web_wheel(t->page, q.x - p.left, q.y - p.top, -d, 0); else web_wheel(t->page, q.x - p.left, q.y - p.top, 0, -d * 100 / 120);
        inside--;
        due_now(t);
        return 0;
    }
    case WM_KEYDOWN: case WM_SYSKEYDOWN: if (on_key(w)) { eat_char = 1; return 0; } if (m == WM_KEYDOWN) { page_key(w); return 0; } break;
    case WM_CHAR: {
        static WCHAR hi;
        Tab *t = T_();
        if (eat_char) { eat_char = 0; return 0; }
        if (w < 32 || w == 127 || !t || !t->page || inside) return 0;
        if ((w & 0xFC00) == 0xD800) { hi = (WCHAR)w; return 0; }
        WCHAR s[3] = { (WCHAR)w, 0, 0 };
        if ((w & 0xFC00) == 0xDC00 && hi) { s[0] = hi; s[1] = (WCHAR)w; }
        hi = 0;
        char *u = n8(s);
        inside++;
        if (u) web_text(t->page, u);
        inside--;
        free(u);
        due_now(t);
        return 0;
    }
    case WM_DROPFILES: { WCHAR f[MAX_PATH]; if (DragQueryFileW((HDROP)w, 0, f, MAX_PATH)) { char *s = n8(f); if (s) addr_go(s, 0); free(s); } DragFinish((HDROP)w); return 0; }
    case WM_CLOSE: if (inside) return 0; DestroyWindow(h); return 0;
    case WM_DESTROY: ui_log("[dimensions] closed\n"); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE in, HINSTANCE prev, LPWSTR cmd, int show)
{
    (void)prev; (void)cmd;
    WCHAR first[2048] = L"";
    int n;
    LPWSTR *a = CommandLineToArgvW(GetCommandLineW(), &n);
    for (int i = 1; a && i < n; i++) { if (!lstrcmpiW(a[i], L"-private")) priv = 1; else if (!lstrcmpiW(a[i], L"-log")) logging = 1; else lstrcpynW(first, a[i], 2048); }
    theme_load();
    web_mem_limit = (size_t)256 << 20;
    WNDCLASSEXW k;
    ZeroMemory(&k, sizeof k);
    k.cbSize = sizeof k; k.style = CS_DBLCLKS; k.lpfnWndProc = wp; k.hInstance = in; k.lpszClassName = L"PortalsDimensions"; k.hCursor = LoadCursorW(NULL, IDC_ARROW);
    RegisterClassExW(&k);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN), w = sw * 4 / 5 > 1200 ? 1200 : sw * 4 / 5, hh = sh * 4 / 5;
    if (w < 700) w = sw < 700 ? sw : 700;
    hMain = CreateWindowExW(WS_EX_ACCEPTFILES, L"PortalsDimensions", L"Dimensions", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, (sw - w) / 2, (sh - hh) / 3, w, hh, NULL, NULL, in, NULL);
    if (!hMain) return 1;
    cv_size(&cv, 16, 16);
    net_start(hMain, WM_NET);
    hAddr = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10, hMain, (HMENU)1, in, NULL);
    hFind = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, hMain, (HMENU)2, in, NULL);
    SendMessageW(hAddr, WM_SETFONT, (WPARAM)ui_font(14, 0), 0); SendMessageW(hFind, WM_SETFONT, (WPARAM)ui_font(13, 0), 0);
    SendMessageW(hAddr, EM_LIMITTEXT, 2040, 0); SendMessageW(hFind, EM_LIMITTEXT, 150, 0);
    addr_proc = (WNDPROC)SetWindowLongPtrW(hAddr, GWLP_WNDPROC, (LONG_PTR)addr_wp);
    find_proc = (WNDPROC)SetWindowLongPtrW(hFind, GWLP_WNDPROC, (LONG_PTR)find_wp);
    layout();
    char *s = n8(first);
    if (s && *s) addr_go(s, 1); else { tab_new(NULL, 1); }
    free(s);
    ShowWindow(hMain, show == SW_HIDE ? SW_SHOWNORMAL : show);
    if (*first) SetFocus(hMain); else SetFocus(hAddr);
    UpdateWindow(hMain);
    ui_log("[dimensions] window %d x %d%s\n", w, hh, priv ? ", private" : "");
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        /* keys typed while a page was being worked on were meant for the box that has the focus by now */
        if (m.message >= WM_KEYFIRST && m.message <= WM_KEYLAST && m.hwnd == hMain && (GetFocus() == hAddr || GetFocus() == hFind)) m.hwnd = GetFocus();
        /* shortcuts also work while the address or the find box has the focus */
        if (m.message == WM_KEYDOWN && (m.hwnd == hAddr || m.hwnd == hFind) && !inside) { int c = GetKeyState(VK_CONTROL) < 0; if (((c && !strchr("CXVAZ", (int)m.wParam)) || m.wParam == VK_F5 || m.wParam == VK_F3) && on_key(m.wParam)) continue; }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    ExitProcess(0);
}
