/*
 * notepad.exe - Portals Notepad on Portals Core.
 *
 * A text editor of our own (not the EDIT control): the text is one UTF-16
 * buffer with '\n' line ends; visual lines are laid out from cached character
 * widths, with or without word wrap; selection with the keyboard and the
 * mouse, the clipboard (CF_UNICODETEXT), undo/redo of the last change, find
 * (Ctrl+F, F3, Shift+F3, match case), zoom, a status bar (line, column,
 * characters, line ends, encoding).
 *
 * Files: UTF-8 (with or without a byte order mark), UTF-16 little and big
 * endian (by their marks, or by the look of the first bytes), and Windows-1252
 * for bytes that are not UTF-8. A file is saved the way it was read unless
 * File > Encoding says otherwise; line ends stay CRLF or LF as they were.
 * The font comes from the common ChooseFont dialog (Format > Font...) and is
 * kept, like word wrap, in HKCU\Software\Portals\Notepad.
 *
 * "notepad.exe <file>" opens the file: this is the registered program of
 * text files (HKCR\txtfile\shell\open\command).
 */
#include "ui.h"
#include <commdlg.h>
#include <shellapi.h>

#define NP_KEY L"Software\\Portals\\Notepad"
#define STATUS_H 28
#define FIND_H 44
#define SB_W 14
#define PAD_X 10
#define PAD_Y 6
enum { ENC_UTF8, ENC_UTF8BOM, ENC_UTF16LE, ENC_UTF16BE, ENC_ANSI };
static const WCHAR *enc_name[] = { L"UTF-8", L"UTF-8 with BOM", L"UTF-16 LE", L"UTF-16 BE", L"ANSI" };
static const char *enc_id[] = { "utf-8", "utf-8-bom", "utf-16le", "utf-16be", "ansi" };
enum { M_NEW = 100, M_OPEN, M_SAVE, M_SAVEAS, M_EXIT, M_NEWWIN, M_ENC0, M_ENC1, M_ENC2, M_ENC3, M_ENC4, M_CRLF, M_LF,
       M_UNDO = 200, M_CUT, M_COPY, M_PASTE, M_DELETE, M_FIND, M_FINDNEXT, M_FINDPREV, M_SELALL, M_TIME,
       M_WRAP = 300, M_FONT, M_ZOOMIN, M_ZOOMOUT, M_ZOOM0, M_STATUS, M_ABOUT };

static HINSTANCE hInst;
static HWND hMain, hFind;
static HMENU hMenu;
static Canvas cv;
static int CW, CH;

/* the text */
static WCHAR *tb;
static int tlen, tcap, caret, anchor, want_x = -1;
static int modified, encoding = ENC_UTF8, crlf = 1;
static WCHAR path[MAX_PATH];
/* undo: the text before the last group of changes */
static WCHAR *ub;
static int ulen, ucaret, uanchor, have_undo, last_kind;
/* layout */
static int *vl, nvl, vlcap;                 /* where each visual line starts; vl[nvl] = tlen + 1 */
static int wrap = 1, status_on = 1, top, scroll_x, max_w;
static HFONT font;
static LOGFONTW lf;
static int line_h = 18, space_w = 8, zoom = 100;
static unsigned short adv[65536];
static int find_on, find_case, find_fail, sel_drag, sb_drag, sb_grab;
static WCHAR find_q[128];
static RECT rc_text, rc_sb, rc_findbar, rc_fprev, rc_fnext, rc_fcase, rc_fclose;

static char *u8(const WCHAR *w) { static char b[2][600]; static int k; k ^= 1; WideCharToMultiByte(CP_UTF8, 0, w, -1, b[k], 600, NULL, NULL); b[k][599] = 0; return b[k]; }
static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static int sel_a(void) { return imin(caret, anchor); }
static int sel_b(void) { return imax(caret, anchor); }

/* ==== character widths and layout ================================================= */
static int cw(int i)
{
    WCHAR c = tb[i];
    if (c >= 0xDC00 && c <= 0xDFFF && i > 0 && tb[i - 1] >= 0xD800 && tb[i - 1] <= 0xDBFF) return 0;
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < tlen) {
        SIZE s = { 0, 0 };
        HGDIOBJ o = SelectObject(cv.dc, font);
        GetTextExtentPoint32W(cv.dc, tb + i, 2, &s);
        SelectObject(cv.dc, o);
        return s.cx;
    }
    if (adv[c] == 0xFFFF) {
        SIZE s = { 0, 0 };
        HGDIOBJ o = SelectObject(cv.dc, font);
        GetTextExtentPoint32W(cv.dc, &c, 1, &s);
        SelectObject(cv.dc, o);
        adv[c] = (unsigned short)(s.cx > 0xFFF0 ? 0xFFF0 : s.cx < 0 ? 0 : s.cx);
    }
    return adv[c];
}
static int tab_to(int x) { int t = space_w * 8; return (x / t + 1) * t; }
static void vl_add(int pos)
{
    if (nvl + 2 > vlcap) {
        vlcap = vlcap ? vlcap * 2 : 1024;
        int *n = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)vlcap * sizeof(int));
        if (vl) { CopyMemory(n, vl, (SIZE_T)nvl * sizeof(int)); HeapFree(GetProcessHeap(), 0, vl); }
        vl = n;
    }
    vl[nvl++] = pos;
}
static int text_w(void) { int w = rc_text.right - rc_text.left - 2 * PAD_X - SB_W; return w < 40 ? 40 : w; }
static void relayout(void)
{
    int width = text_w();
    nvl = 0; max_w = 0;
    vl_add(0);
    int x = 0, last_space = -1;
    for (int i = 0; i < tlen; i++) {
        WCHAR c = tb[i];
        if (c == L'\n') { if (x > max_w) max_w = x; vl_add(i + 1); x = 0; last_space = -1; continue; }
        int w = c == L'\t' ? tab_to(x) - x : cw(i);
        if (wrap && x + w > width && i > vl[nvl - 1] && w > 0) {
            if (c == L' ' || c == L'\t') { x += w; last_space = i; continue; }       /* spaces hang over the edge */
            int br = last_space >= vl[nvl - 1] ? last_space + 1 : i;
            vl_add(br);
            x = 0; last_space = -1;
            for (int k = br; k < i; k++) x += tb[k] == L'\t' ? tab_to(x) - x : cw(k);
        }
        if (c == L' ' || c == L'\t') last_space = i;
        x += w;
    }
    if (x > max_w) max_w = x;
    vl[nvl] = tlen + 1;
}
static int line_of(int pos)
{
    int lo = 0, hi = nvl - 1;
    while (lo < hi) { int mid = (lo + hi + 1) / 2; if (vl[mid] <= pos) lo = mid; else hi = mid - 1; }
    return lo;
}
/* the end of a visual line (before its line break, if it has one) */
static int line_end(int ln)
{
    int e = ln + 1 < nvl ? vl[ln + 1] : tlen;
    if (ln + 1 < nvl && e > vl[ln] && tb[e - 1] == L'\n') e--;
    return e;
}
static int x_of(int pos)
{
    int ln = line_of(pos), x = 0;
    for (int i = vl[ln]; i < pos && i < tlen; i++) x += tb[i] == L'\t' ? tab_to(x) - x : cw(i);
    return x;
}
static int pos_at(int ln, int px)
{
    if (ln < 0) return 0;
    if (ln >= nvl) return tlen;
    int e = line_end(ln), x = 0, i = vl[ln];
    for (; i < e; i++) {
        int w = tb[i] == L'\t' ? tab_to(x) - x : cw(i);
        if (w && px < x + w / 2) break;
        x += w;
    }
    while (i > vl[ln] && i < tlen && tb[i] >= 0xDC00 && tb[i] <= 0xDFFF) i--;
    return i;
}
static int rows(void) { int r = (rc_text.bottom - rc_text.top - PAD_Y) / line_h; return r < 1 ? 1 : r; }
static void clamp_scroll(void)
{
    int mx = nvl - rows() + 1;
    if (top > mx) top = mx;
    if (top < 0) top = 0;
    int mw = wrap ? 0 : max_w - text_w() + 40;
    if (scroll_x > mw) scroll_x = mw;
    if (scroll_x < 0) scroll_x = 0;
}
static void caret_visible(void)
{
    int ln = line_of(caret), r = rows();
    if (ln < top) top = ln;
    if (ln >= top + r) top = ln - r + 1;
    if (!wrap) {
        int x = x_of(caret), w = text_w();
        if (x < scroll_x) scroll_x = x > 40 ? x - 40 : 0;
        if (x > scroll_x + w - 8) scroll_x = x - w + 40;
    } else scroll_x = 0;
    clamp_scroll();
}

/* ==== the window's parts ============================================================ */
static void set_title(void)
{
    WCHAR t[MAX_PATH + 40];
    const WCHAR *b = path;
    for (const WCHAR *p = path; *p; p++) if (*p == L'\\') b = p + 1;
    wsprintfW(t, L"%s%s - Notepad", modified ? L"*" : L"", path[0] ? b : L"Untitled");
    SetWindowTextW(hMain, t);
}
static void layout(void)
{
    RECT rc;
    GetClientRect(hMain, &rc);
    CW = rc.right; CH = rc.bottom;
    cv_size(&cv, CW > 0 ? CW : 1, CH > 0 ? CH : 1);
    SetRect(&rc_text, 0, 0, CW, CH - (status_on ? STATUS_H : 0));
    SetRect(&rc_sb, CW - SB_W, rc_text.top, CW, rc_text.bottom);
    int fw = CW - 40 < 420 ? CW - 40 : 420;
    SetRect(&rc_findbar, CW - SB_W - 14 - fw, 8, CW - SB_W - 14, 8 + FIND_H);
    SetRect(&rc_fclose, rc_findbar.right - 36, rc_findbar.top + 7, rc_findbar.right - 6, rc_findbar.bottom - 7);
    SetRect(&rc_fnext, rc_fclose.left - 32, rc_findbar.top + 7, rc_fclose.left - 2, rc_findbar.bottom - 7);
    SetRect(&rc_fprev, rc_fnext.left - 32, rc_findbar.top + 7, rc_fnext.left - 2, rc_findbar.bottom - 7);
    SetRect(&rc_fcase, rc_fprev.left - 36, rc_findbar.top + 7, rc_fprev.left - 4, rc_findbar.bottom - 7);
    if (hFind) MoveWindow(hFind, rc_findbar.left + 38, rc_findbar.top + 12, rc_fcase.left - rc_findbar.left - 46, 20, TRUE);
}
static void place_caret(void)
{
    if (GetFocus() != hMain) return;
    int ln = line_of(caret);
    int x = rc_text.left + PAD_X + x_of(caret) - scroll_x, y = rc_text.top + PAD_Y + (ln - top) * line_h;
    if (ln < top || ln >= top + rows() || x < rc_text.left || x > rc_sb.left) SetCaretPos(-100, -100);
    else SetCaretPos(x, y);
}
static void sb_thumb(int *ty, int *th)
{
    int h = rc_sb.bottom - rc_sb.top - 8, r = rows();
    int t = nvl > r ? h * r / (nvl + r - 1) : h;
    if (t < 28) t = 28;
    *th = t;
    *ty = rc_sb.top + 4 + (nvl > 1 ? (int)((long long)(h - t) * top / (nvl - 1 > 0 ? nvl - 1 : 1)) : 0);
}
static void draw_run(int x, int y, int a, int b, u32 col)
{
    /* the characters a..b of one visual line, from pixel x (tabs advance) */
    HDC dc = cv.dc;
    SetTextColor(dc, RGB((col >> 16) & 255, (col >> 8) & 255, col & 255));
    int base = vl[line_of(a)], px = 0;
    for (int i = base; i < a; i++) px += tb[i] == L'\t' ? tab_to(px) - px : cw(i);
    int s = a;
    for (int i = a; i <= b; i++) {
        if (i == b || tb[i] == L'\t') {
            if (i > s) {
                TextOutW(dc, x + px, y, tb + s, i - s);
                for (int k = s; k < i; k++) px += cw(k);
            }
            if (i < b) px = tab_to(px);
            s = i + 1;
        }
    }
}
static void draw(void)
{
    Canvas *c = &cv;
    u32 paper = T.dark ? 0x1B130D : 0xFFFFFF;
    cv_fill(c, 0, 0, CW, CH, paper);
    HGDIOBJ of = SelectObject(c->dc, font);
    SetBkMode(c->dc, TRANSPARENT);
    int a = sel_a(), b = sel_b(), r = rows() + 1;
    cv_clip(c, rc_text.left, rc_text.top, rc_sb.left - rc_text.left, rc_text.bottom - rc_text.top);
    for (int ln = top; ln < nvl && ln < top + r; ln++) {
        int y = rc_text.top + PAD_Y + (ln - top) * line_h, s = vl[ln], e = line_end(ln), x0 = rc_text.left + PAD_X - scroll_x;
        if (a < b && a <= e && b > s) {                    /* the selected part of this line */
            int sa = imax(a, s), sb = imin(b, e);
            int xa = x_of(sa), xb = sb > sa ? xa : xa;
            for (int i = sa; i < sb; i++) xb += tb[i] == L'\t' ? tab_to(xb) - xb : cw(i);
            if (b > e && ln + 1 < nvl) xb += space_w;      /* the line break is selected too */
            if (xb > xa) cv_fill(c, x0 + xa, y, xb - xa, line_h, GetFocus() == hMain || find_on ? T.sel : T.hover);
        }
        if (e > s) draw_run(x0, y, s, e, T.text);
    }
    cv_unclip(c);
    SelectObject(c->dc, of);
    /* the scroll bar */
    if (nvl > rows()) {
        int ty, th;
        sb_thumb(&ty, &th);
        cv_round(c, (float)(rc_sb.left + 4), (float)ty, 6, (float)th, 3, sb_drag ? T.dim : mix(paper, T.dim, 120), 255);
    }
    /* the find bar */
    if (find_on) {
        RECT *f = &rc_findbar;
        cv_round(c, (float)f->left, (float)f->top, (float)(f->right - f->left), FIND_H, 8, T.panel2, 255);
        cv_round_line(c, (float)f->left, (float)f->top, (float)(f->right - f->left), FIND_H, 8, 1, find_fail ? 0xD05040 : T.border, 255);
        ui_icon(c, IC_SEARCH, (float)(f->left + 12), (float)(f->top + 13), 18, T.dim, NULL);
        if (find_case) cv_round(c, (float)rc_fcase.left, (float)rc_fcase.top, 32, 30, 5, T.sel, 255);
        cv_text_in(c, ui_font(13, find_case), rc_fcase.left, rc_fcase.top, 32, 30, L"Aa", T.text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        ui_icon(c, IC_CHEVRON_UP, (float)(rc_fprev.left + 8), (float)(rc_fprev.top + 8), 14, T.text, NULL);
        /* next: the same chevron pointing down, from two lines */
        float nx = (float)(rc_fnext.left + 15), ny = (float)(rc_fnext.top + 18);
        cv_line(c, nx - 4.5f, ny - 4, nx, ny + 0.5f, 1.4f, T.text, 255);
        cv_line(c, nx, ny + 0.5f, nx + 4.5f, ny - 4, 1.4f, T.text, 255);
        ui_icon(c, IC_CLOSE, (float)(rc_fclose.left + 9), (float)(rc_fclose.top + 9), 12, T.text, NULL);
    }
    /* the status bar */
    if (status_on) {
        int y = CH - STATUS_H;
        cv_fill(c, 0, y, CW, STATUS_H, T.panel);
        cv_fill(c, 0, y, CW, 1, T.border);
        WCHAR t[80];
        int ln = line_of(caret), para = 1, col;
        for (int i = 0; i < caret; i++) if (tb[i] == L'\n') para++;
        int ps = caret;
        while (ps > 0 && tb[ps - 1] != L'\n') ps--;
        col = caret - ps + 1;
        (void)ln;
        HFONT sf = ui_font(12, 0);
        wsprintfW(t, L"Ln %d, Col %d", para, col);
        cv_text_in(c, sf, 14, y, 150, STATUS_H, t, T.dim, DT_VCENTER | DT_SINGLELINE);
        if (a < b) wsprintfW(t, L"%d of %d characters", b - a, tlen); else wsprintfW(t, L"%d characters", tlen);
        if (CW > 520) cv_text_in(c, sf, 170, y, 200, STATUS_H, t, T.dim, DT_VCENTER | DT_SINGLELINE);
        /* from the right: encoding, line ends, zoom; each with a hairline on its left */
        static const int colw[3] = { 136, 140, 70 };
        const WCHAR *ct[3];
        wsprintfW(t, L"%d%%", zoom);
        ct[0] = enc_name[encoding]; ct[1] = crlf ? L"Windows (CRLF)" : L"Unix (LF)"; ct[2] = t;
        int x = CW;
        for (int i = 0; i < 3 && x - colw[i] > 330; i++) {
            x -= colw[i];
            cv_fill(c, x, y + 7, 1, STATUS_H - 14, T.border);
            cv_text_in(c, sf, x + 14, y, colw[i] - 18, STATUS_H, ct[i], T.dim, DT_VCENTER | DT_SINGLELINE);
        }
    }
}
static void redraw(void) { place_caret(); InvalidateRect(hMain, NULL, FALSE); }

/* ==== the font ======================================================================== */
static void font_apply(void)
{
    LOGFONTW l = lf;
    l.lfHeight = lf.lfHeight * zoom / 100;
    if (!l.lfHeight) l.lfHeight = -14;
    HFONT f = CreateFontIndirectW(&l);
    if (!f) return;
    if (font) DeleteObject(font);
    font = f;
    for (int i = 0; i < 65536; i++) adv[i] = 0xFFFF;
    TEXTMETRICW tm;
    HGDIOBJ o = SelectObject(cv.dc, font);
    GetTextMetricsW(cv.dc, &tm);
    SIZE s = { 8, 0 };
    GetTextExtentPoint32W(cv.dc, L" ", 1, &s);
    SelectObject(cv.dc, o);
    line_h = tm.tmHeight + tm.tmExternalLeading + 2;
    if (line_h < 8) line_h = 8;
    space_w = s.cx > 0 ? s.cx : 8;
    if (GetFocus() == hMain) { DestroyCaret(); CreateCaret(hMain, NULL, 1, line_h); ShowCaret(hMain); }
    relayout();
    caret_visible();
}

/* ==== editing ========================================================================= */
static int grow(int need)
{
    if (need + 1 <= tcap) return 1;
    int cap = tcap * 2 > need + 1 ? tcap * 2 : need + 4096;
    WCHAR *n = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)cap * sizeof(WCHAR));
    if (!n) return 0;
    if (tb) { CopyMemory(n, tb, (SIZE_T)tlen * sizeof(WCHAR)); HeapFree(GetProcessHeap(), 0, tb); }
    tb = n; tcap = cap;
    return 1;
}
static void undo_save(int kind)
{
    if (kind && kind == last_kind && have_undo) return;      /* typing goes into one step */
    if (ub) HeapFree(GetProcessHeap(), 0, ub);
    ub = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)(tlen + 1) * sizeof(WCHAR));
    if (!ub) { have_undo = 0; return; }
    CopyMemory(ub, tb, (SIZE_T)tlen * sizeof(WCHAR));
    ulen = tlen; ucaret = caret; uanchor = anchor; have_undo = 1;
}
/* replace a..b with n characters; kind: 1 typing, 2 erasing (merged into one undo step), 0 anything else */
static void replace(int a, int b, const WCHAR *s, int n, int kind)
{
    if (a > b) { int t = a; a = b; b = t; }
    if (a == b && !n) return;
    if (!grow(tlen - (b - a) + n)) return;
    undo_save(kind);
    last_kind = kind;
    MoveMemory(tb + a + n, tb + b, (SIZE_T)(tlen - b) * sizeof(WCHAR));
    if (n) CopyMemory(tb + a, s, (SIZE_T)n * sizeof(WCHAR));
    tlen += n - (b - a);
    caret = anchor = a + n;
    want_x = -1;
    if (!modified) { modified = 1; set_title(); }
    relayout();
    caret_visible();
    redraw();
}
static void do_undo(void)
{
    if (!have_undo) return;
    WCHAR *cur = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)(tlen + 1) * sizeof(WCHAR));
    if (!cur) return;
    CopyMemory(cur, tb, (SIZE_T)tlen * sizeof(WCHAR));
    int cl = tlen, cc = caret, ca = anchor;
    if (!grow(ulen)) { HeapFree(GetProcessHeap(), 0, cur); return; }
    CopyMemory(tb, ub, (SIZE_T)ulen * sizeof(WCHAR));
    tlen = ulen; caret = ucaret; anchor = uanchor;
    HeapFree(GetProcessHeap(), 0, ub);
    ub = cur; ulen = cl; ucaret = cc; uanchor = ca;            /* undo again = redo */
    last_kind = 0; modified = 1; want_x = -1;
    set_title(); relayout(); caret_visible(); redraw();
}
/* text from outside (the clipboard, a file): CRLF and CR become '\n' */
static int normalise(WCHAR *s, int n)
{
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] == L'\r') { s[k++] = L'\n'; if (i + 1 < n && s[i + 1] == L'\n') i++; }
        else if (s[i]) s[k++] = s[i];
    }
    return k;
}
static void copy_sel(int cut)
{
    int a = sel_a(), b = sel_b();
    if (a == b) return;
    int extra = 0;
    for (int i = a; i < b; i++) if (tb[i] == L'\n') extra++;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)(b - a + extra + 1) * sizeof(WCHAR));
    if (!g) return;
    WCHAR *d = GlobalLock(g);
    int k = 0;
    for (int i = a; i < b; i++) { if (tb[i] == L'\n') d[k++] = L'\r'; d[k++] = tb[i]; }
    d[k] = 0;
    GlobalUnlock(g);
    if (OpenClipboard(hMain)) { EmptyClipboard(); SetClipboardData(CF_UNICODETEXT, g); CloseClipboard(); ui_log("[notepad] copied %d characters\n", b - a); }
    else GlobalFree(g);
    if (cut) replace(a, b, NULL, 0, 0);
}
static void paste(void)
{
    if (!OpenClipboard(hMain)) return;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    const WCHAR *s = h ? GlobalLock(h) : NULL;
    if (s) {
        int n = lstrlenW(s);
        WCHAR *t = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)(n + 1) * sizeof(WCHAR));
        if (t) {
            CopyMemory(t, s, (SIZE_T)n * sizeof(WCHAR));
            n = normalise(t, n);
            replace(sel_a(), sel_b(), t, n, 0);
            ui_log("[notepad] pasted %d characters\n", n);
            HeapFree(GetProcessHeap(), 0, t);
        }
        GlobalUnlock(h);
    }
    CloseClipboard();
}
static int is_word(WCHAR c) { return c > 127 || (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || c == L'_'; }
static int step(int pos, int dir, int word)
{
    if (dir < 0) {
        if (pos <= 0) return 0;
        pos--;
        if (pos > 0 && tb[pos] >= 0xDC00 && tb[pos] <= 0xDFFF) pos--;
        if (word) { while (pos > 0 && !is_word(tb[pos])) pos--; while (pos > 0 && is_word(tb[pos - 1])) pos--; }
    } else {
        if (pos >= tlen) return tlen;
        if (word) { while (pos < tlen && is_word(tb[pos])) pos++; while (pos < tlen && !is_word(tb[pos])) pos++; }
        else { pos++; if (pos < tlen && tb[pos] >= 0xDC00 && tb[pos] <= 0xDFFF) pos++; }
    }
    return pos;
}
static void move_to(int pos, int extend, int keep_x)
{
    caret = pos < 0 ? 0 : pos > tlen ? tlen : pos;
    if (!extend) anchor = caret;
    if (!keep_x) want_x = -1;
    last_kind = 0;
    caret_visible();
    redraw();
}
static void move_lines(int d, int extend)
{
    int ln = line_of(caret);
    if (want_x < 0) want_x = x_of(caret);
    int t = ln + d;
    if (t < 0) { move_to(0, extend, 0); return; }
    if (t >= nvl) { move_to(tlen, extend, 0); return; }
    move_to(pos_at(t, want_x), extend, 1);
}

/* ==== find ============================================================================== */
static WCHAR fold(WCHAR c) { return find_case ? c : (WCHAR)(ULONG_PTR)CharLowerW((LPWSTR)(ULONG_PTR)c); }
static void find_step(int dir)
{
    if (hFind) GetWindowTextW(hFind, find_q, 128);
    int n = lstrlenW(find_q);
    if (!n) return;
    int start = dir > 0 ? sel_b() : sel_a() - 1, found = -1;
    if (dir > 0 && sel_a() == sel_b()) start = caret;
    for (int k = 0; k <= tlen && found < 0; k++) {
        int i = dir > 0 ? (start + k) % (tlen + 1) : ((start - k) % (tlen + 1) + (tlen + 1)) % (tlen + 1);
        if (i + n > tlen) continue;
        int m = 0;
        while (m < n && fold(tb[i + m]) == fold(find_q[m])) m++;
        if (m == n) found = i;
    }
    find_fail = found < 0;
    if (found >= 0) {
        anchor = found; caret = found + n; want_x = -1; last_kind = 0;
        caret_visible();
        if (find_on && line_of(caret) - top < 3 && top > 0) { top = imax(0, line_of(caret) - 3); clamp_scroll(); }   /* not under the find bar */
        int para = 1;
        for (int i = 0; i < found; i++) if (tb[i] == L'\n') para++;
        ui_log("[notepad] find \"%s\": match at %d (line %d)\n", u8(find_q), found, para);
    } else ui_log("[notepad] find \"%s\": no match\n", u8(find_q));
    redraw();
}
static void find_show(int on)
{
    find_on = on; find_fail = 0;
    if (on) {
        int a = sel_a(), b = sel_b();
        if (b > a && b - a < 100 && line_of(a) == line_of(b)) { WCHAR t[128]; CopyMemory(t, tb + a, (SIZE_T)(b - a) * sizeof(WCHAR)); t[b - a] = 0; SetWindowTextW(hFind, t); }
        ShowWindow(hFind, SW_SHOW);
        SetFocus(hFind);
        SendMessageW(hFind, EM_SETSEL, 0, -1);
        RECT r;
        GetWindowRect(hFind, &r);
        ui_log("[notepad] find bar open, edit at %d,%d\n", (int)(r.left + 30), (int)(r.top + 10));
    } else { ShowWindow(hFind, SW_HIDE); SetFocus(hMain); }
    redraw();
}

/* ==== files ============================================================================= */
static int utf8_ok(const BYTE *b, int n)
{
    for (int i = 0; i < n; ) {
        BYTE c = b[i];
        int k = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 && c >= 0xC2 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 && c <= 0xF4 ? 3 : -1;
        if (k < 0 || i + k >= n + (k ? 0 : 1)) return 0;
        for (int j = 1; j <= k; j++) if ((b[i + j] & 0xC0) != 0x80) return 0;
        i += k + 1;
    }
    return 1;
}
static void set_text(WCHAR *s, int n)
{
    crlf = 1;
    for (int i = 0; i < n; i++) if (s[i] == L'\n') { crlf = i > 0 && s[i - 1] == L'\r'; break; } else if (s[i] == L'\r' && (i + 1 >= n || s[i + 1] != L'\n')) { crlf = 0; break; }
    n = normalise(s, n);
    grow(n);
    CopyMemory(tb, s, (SIZE_T)n * sizeof(WCHAR));
    tlen = n; caret = anchor = 0; top = scroll_x = 0; modified = 0; have_undo = 0; last_kind = 0; want_x = -1;
    relayout();
}
static int load_file(const WCHAR *file)
{
    HANDLE f = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    DWORD size = GetFileSize(f, NULL), got = 0;
    if (size > 32u * 1024 * 1024) { CloseHandle(f); return -1; }
    BYTE *b = HeapAlloc(GetProcessHeap(), 0, size + 2);
    WCHAR *w = HeapAlloc(GetProcessHeap(), 0, ((SIZE_T)size + 2) * sizeof(WCHAR));
    if (!b || !w) { CloseHandle(f); return -1; }
    BOOL ok = ReadFile(f, b, size, &got, NULL);
    CloseHandle(f);
    if (!ok) got = 0;
    int n = 0, enc;
    if (got >= 2 && b[0] == 0xFF && b[1] == 0xFE) { enc = ENC_UTF16LE; n = (int)(got - 2) / 2; CopyMemory(w, b + 2, (SIZE_T)n * 2); }
    else if (got >= 2 && b[0] == 0xFE && b[1] == 0xFF) { enc = ENC_UTF16BE; n = (int)(got - 2) / 2; for (int i = 0; i < n; i++) w[i] = (WCHAR)(b[2 + 2 * i] << 8 | b[3 + 2 * i]); }
    else if (got >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) { enc = ENC_UTF8BOM; n = MultiByteToWideChar(CP_UTF8, 0, (const char *)b + 3, (int)got - 3, w, (int)size + 1); }
    else if (got >= 4 && !(got & 1) && b[1] == 0 && b[3] == 0 && b[0] && b[2]) { enc = ENC_UTF16LE; n = (int)got / 2; CopyMemory(w, b, (SIZE_T)n * 2); }   /* no mark, looks like UTF-16 */
    else if (utf8_ok(b, (int)got)) { enc = ENC_UTF8; n = got ? MultiByteToWideChar(CP_UTF8, 0, (const char *)b, (int)got, w, (int)size + 1) : 0; }
    else { enc = ENC_ANSI; n = MultiByteToWideChar(1252, 0, (const char *)b, (int)got, w, (int)size + 1); }
    if (n < 0) n = 0;
    encoding = enc;
    set_text(w, n);
    HeapFree(GetProcessHeap(), 0, b); HeapFree(GetProcessHeap(), 0, w);
    GetFullPathNameW(file, MAX_PATH, path, NULL);
    set_title();
    WCHAR first[64];
    int k = 0;
    while (k < 60 && k < tlen && tb[k] != L'\n') { first[k] = tb[k]; k++; }
    first[k] = 0;
    int paras = 1;
    for (int i = 0; i < tlen; i++) if (tb[i] == L'\n') paras++;
    ui_log("[notepad] opened \"%s\": %d bytes, %d characters, %d lines, %s, %s, first line \"%s\"\n", u8(path), (int)got, tlen, paras, enc_id[encoding], crlf ? "crlf" : "lf", u8(first));
    return 1;
}
static int save_file(const WCHAR *file)
{
    int extra = 0;
    if (crlf) for (int i = 0; i < tlen; i++) if (tb[i] == L'\n') extra++;
    int n = tlen + extra;
    WCHAR *w = HeapAlloc(GetProcessHeap(), 0, ((SIZE_T)n + 1) * sizeof(WCHAR));
    if (!w) return 0;
    for (int i = 0, k = 0; i < tlen; i++) { if (tb[i] == L'\n' && crlf) w[k++] = L'\r'; w[k++] = tb[i]; }
    BYTE *out = NULL;
    DWORD bytes = 0;
    if (encoding == ENC_UTF16LE || encoding == ENC_UTF16BE) {
        out = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)n * 2 + 2);
        if (out) {
            out[0] = encoding == ENC_UTF16LE ? 0xFF : 0xFE; out[1] = encoding == ENC_UTF16LE ? 0xFE : 0xFF;
            for (int i = 0; i < n; i++) { BYTE lo = (BYTE)w[i], hi = (BYTE)(w[i] >> 8); out[2 + 2 * i] = encoding == ENC_UTF16LE ? lo : hi; out[3 + 2 * i] = encoding == ENC_UTF16LE ? hi : lo; }
            bytes = (DWORD)n * 2 + 2;
        }
    } else {
        UINT cp = encoding == ENC_ANSI ? 1252 : CP_UTF8;
        int need = n ? WideCharToMultiByte(cp, 0, w, n, NULL, 0, NULL, NULL) : 0;
        out = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)need + 4);
        if (out) {
            int o = 0;
            if (encoding == ENC_UTF8BOM) { out[0] = 0xEF; out[1] = 0xBB; out[2] = 0xBF; o = 3; }
            if (n) WideCharToMultiByte(cp, 0, w, n, (char *)out + o, need, NULL, NULL);
            bytes = (DWORD)(need + o);
        }
    }
    HeapFree(GetProcessHeap(), 0, w);
    if (!out) return 0;
    HANDLE f = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD done = 0;
    int ok = f != INVALID_HANDLE_VALUE && WriteFile(f, out, bytes, &done, NULL) && done == bytes;
    if (f != INVALID_HANDLE_VALUE) { FlushFileBuffers(f); CloseHandle(f); }
    HeapFree(GetProcessHeap(), 0, out);
    if (!ok) {
        WCHAR m[MAX_PATH + 80];
        wsprintfW(m, L"Notepad could not save\n%s\n\nCheck that the folder exists and that you may write there.", file);
        ui_log("[notepad] save failed: \"%s\" (error %u)\n", u8(file), (unsigned)GetLastError());
        MessageBoxW(hMain, m, L"Notepad", MB_OK | MB_ICONWARNING);
        return 0;
    }
    GetFullPathNameW(file, MAX_PATH, path, NULL);
    modified = 0; last_kind = 0;
    set_title();
    ui_log("[notepad] saved \"%s\": %u bytes, %d characters, %s, %s\n", u8(path), (unsigned)bytes, tlen, enc_id[encoding], crlf ? "crlf" : "lf");
    return 1;
}
static const WCHAR FILTER[] = L"Text documents (*.txt)\0*.txt\0All files (*.*)\0*.*\0";
static int save_as(void)
{
    WCHAR file[MAX_PATH];
    lstrcpyW(file, path[0] ? path : L"Untitled.txt");
    OPENFILENAMEW of;
    ZeroMemory(&of, sizeof of);
    of.lStructSize = sizeof of; of.hwndOwner = hMain; of.lpstrFile = file; of.nMaxFile = MAX_PATH; of.lpstrFilter = FILTER;
    of.lpstrDefExt = L"txt"; of.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (!GetSaveFileNameW(&of)) return 0;
    return save_file(file);
}
static int save(void) { return path[0] ? save_file(path) : save_as(); }
/* unsaved changes: ask; 1 = go on */
static int may_discard(void)
{
    if (!modified) return 1;
    WCHAR m[MAX_PATH + 60];
    const WCHAR *b = path;
    for (const WCHAR *p = path; *p; p++) if (*p == L'\\') b = p + 1;
    wsprintfW(m, L"Do you want to save changes to %s?", path[0] ? b : L"Untitled");
    int r = MessageBoxW(hMain, m, L"Notepad", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (r == IDYES) return save();
    return r == IDNO;
}
static void open_dialog(void)
{
    if (!may_discard()) return;
    WCHAR file[MAX_PATH] = L"";
    OPENFILENAMEW of;
    ZeroMemory(&of, sizeof of);
    of.lStructSize = sizeof of; of.hwndOwner = hMain; of.lpstrFile = file; of.nMaxFile = MAX_PATH; of.lpstrFilter = FILTER;
    of.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&of)) return;
    int r = load_file(file);
    if (r <= 0) MessageBoxW(hMain, r < 0 ? L"This file is too large for Notepad." : L"Notepad could not open the file.", L"Notepad", MB_OK | MB_ICONWARNING);
    caret_visible(); redraw();
}

/* ==== menus ============================================================================== */
static void menus_update(void)
{
    CheckMenuItem(hMenu, M_WRAP, wrap ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(hMenu, M_STATUS, status_on ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuRadioItem(hMenu, M_ENC0, M_ENC4, (UINT)(M_ENC0 + encoding), MF_BYCOMMAND);
    CheckMenuRadioItem(hMenu, M_CRLF, M_LF, crlf ? M_CRLF : M_LF, MF_BYCOMMAND);
    int sel = sel_a() != sel_b();
    EnableMenuItem(hMenu, M_UNDO, have_undo ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(hMenu, M_CUT, sel ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(hMenu, M_COPY, sel ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(hMenu, M_DELETE, sel ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(hMenu, M_PASTE, IsClipboardFormatAvailable(CF_UNICODETEXT) ? MF_ENABLED : MF_GRAYED);
}
static void make_menu(void)
{
    HMENU file = CreatePopupMenu(), edit = CreatePopupMenu(), fmt = CreatePopupMenu(), view = CreatePopupMenu(), help = CreatePopupMenu(), enc = CreatePopupMenu(), eol = CreatePopupMenu();
    AppendMenuW(file, MF_STRING, M_NEW, L"&New\tCtrl+N");
    AppendMenuW(file, MF_STRING, M_NEWWIN, L"New &window\tCtrl+Shift+N");
    AppendMenuW(file, MF_STRING, M_OPEN, L"&Open...\tCtrl+O");
    AppendMenuW(file, MF_STRING, M_SAVE, L"&Save\tCtrl+S");
    AppendMenuW(file, MF_STRING, M_SAVEAS, L"Save &as...\tCtrl+Shift+S");
    AppendMenuW(file, MF_SEPARATOR, 0, NULL);
    for (int i = 0; i < 5; i++) AppendMenuW(enc, MF_STRING, (UINT_PTR)(M_ENC0 + i), enc_name[i]);
    AppendMenuW(file, MF_POPUP, (UINT_PTR)enc, L"&Encoding");
    AppendMenuW(eol, MF_STRING, M_CRLF, L"Windows (CRLF)");
    AppendMenuW(eol, MF_STRING, M_LF, L"Unix (LF)");
    AppendMenuW(file, MF_POPUP, (UINT_PTR)eol, L"&Line ends");
    AppendMenuW(file, MF_SEPARATOR, 0, NULL);
    AppendMenuW(file, MF_STRING, M_EXIT, L"E&xit");
    AppendMenuW(edit, MF_STRING, M_UNDO, L"&Undo\tCtrl+Z");
    AppendMenuW(edit, MF_SEPARATOR, 0, NULL);
    AppendMenuW(edit, MF_STRING, M_CUT, L"Cu&t\tCtrl+X");
    AppendMenuW(edit, MF_STRING, M_COPY, L"&Copy\tCtrl+C");
    AppendMenuW(edit, MF_STRING, M_PASTE, L"&Paste\tCtrl+V");
    AppendMenuW(edit, MF_STRING, M_DELETE, L"De&lete\tDel");
    AppendMenuW(edit, MF_SEPARATOR, 0, NULL);
    AppendMenuW(edit, MF_STRING, M_FIND, L"&Find...\tCtrl+F");
    AppendMenuW(edit, MF_STRING, M_FINDNEXT, L"Find &next\tF3");
    AppendMenuW(edit, MF_STRING, M_FINDPREV, L"Find pre&vious\tShift+F3");
    AppendMenuW(edit, MF_SEPARATOR, 0, NULL);
    AppendMenuW(edit, MF_STRING, M_SELALL, L"Select &all\tCtrl+A");
    AppendMenuW(edit, MF_STRING, M_TIME, L"Time/&Date\tF5");
    AppendMenuW(fmt, MF_STRING, M_WRAP, L"&Word wrap");
    AppendMenuW(fmt, MF_STRING, M_FONT, L"&Font...");
    AppendMenuW(view, MF_STRING, M_ZOOMIN, L"Zoom &in\tCtrl+Plus");
    AppendMenuW(view, MF_STRING, M_ZOOMOUT, L"Zoom &out\tCtrl+Minus");
    AppendMenuW(view, MF_STRING, M_ZOOM0, L"&Restore default zoom\tCtrl+0");
    AppendMenuW(view, MF_SEPARATOR, 0, NULL);
    AppendMenuW(view, MF_STRING, M_STATUS, L"&Status bar");
    AppendMenuW(help, MF_STRING, M_ABOUT, L"&About Notepad");
    hMenu = CreateMenu();
    AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)file, L"&File");
    AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)edit, L"&Edit");
    AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)fmt, L"F&ormat");
    AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)view, L"&View");
    AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)help, L"&Help");
}
static void set_zoom(int z)
{
    zoom = z < 50 ? 50 : z > 400 ? 400 : z;
    font_apply();
    redraw();
}
static void command(int id)
{
    switch (id) {
    case M_NEW:
        if (!may_discard()) break;
        tlen = 0; caret = anchor = 0; top = scroll_x = 0; modified = 0; have_undo = 0; path[0] = 0; encoding = ENC_UTF8; crlf = 1;
        relayout(); set_title(); redraw();
        break;
    case M_NEWWIN: ui_run(L"notepad.exe"); break;
    case M_OPEN: open_dialog(); break;
    case M_SAVE: save(); redraw(); break;
    case M_SAVEAS: save_as(); redraw(); break;
    case M_EXIT: SendMessageW(hMain, WM_CLOSE, 0, 0); break;
    case M_ENC0: case M_ENC1: case M_ENC2: case M_ENC3: case M_ENC4:
        if (encoding != id - M_ENC0) { encoding = id - M_ENC0; modified = 1; set_title(); ui_log("[notepad] encoding: %s\n", enc_id[encoding]); redraw(); }
        break;
    case M_CRLF: case M_LF: if (crlf != (id == M_CRLF)) { crlf = id == M_CRLF; modified = 1; set_title(); redraw(); } break;
    case M_UNDO: do_undo(); break;
    case M_CUT: copy_sel(1); break;
    case M_COPY: copy_sel(0); break;
    case M_PASTE: paste(); break;
    case M_DELETE: replace(sel_a(), sel_b(), NULL, 0, 0); break;
    case M_FIND: find_show(1); break;
    case M_FINDNEXT: if (!find_q[0] && !find_on) find_show(1); else find_step(1); break;
    case M_FINDPREV: if (!find_q[0] && !find_on) find_show(1); else find_step(-1); break;
    case M_SELALL: anchor = 0; caret = tlen; last_kind = 0; redraw(); break;
    case M_TIME: {
        SYSTEMTIME st;
        WCHAR t[40];
        GetLocalTime(&st);
        wsprintfW(t, L"%02d:%02d %04d-%02d-%02d", st.wHour, st.wMinute, st.wYear, st.wMonth, st.wDay);
        replace(sel_a(), sel_b(), t, lstrlenW(t), 0);
        break;
    }
    case M_WRAP:
        wrap = !wrap;
        reg_set_dw(HKEY_CURRENT_USER, NP_KEY, L"WordWrap", (DWORD)wrap);
        relayout(); caret_visible(); redraw();
        ui_log("[notepad] word wrap %s: %d visual lines\n", wrap ? "on" : "off", nvl);
        break;
    case M_FONT: {
        CHOOSEFONTW cf;
        LOGFONTW l = lf;
        ZeroMemory(&cf, sizeof cf);
        cf.lStructSize = sizeof cf; cf.hwndOwner = hMain; cf.lpLogFont = &l; cf.Flags = CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT;
        if (ChooseFontW(&cf)) {
            lf = l;
            if (lf.lfHeight > 0) lf.lfHeight = -lf.lfHeight;
            reg_set_sz(HKEY_CURRENT_USER, NP_KEY, L"FontFace", lf.lfFaceName);
            reg_set_dw(HKEY_CURRENT_USER, NP_KEY, L"FontHeight", (DWORD)-lf.lfHeight);
            reg_set_dw(HKEY_CURRENT_USER, NP_KEY, L"FontWeight", (DWORD)lf.lfWeight);
            reg_set_dw(HKEY_CURRENT_USER, NP_KEY, L"FontItalic", lf.lfItalic);
            font_apply(); redraw();
            ui_log("[notepad] font: %s %d px\n", u8(lf.lfFaceName), (int)-lf.lfHeight);
        }
        break;
    }
    case M_ZOOMIN: set_zoom(zoom + 10); break;
    case M_ZOOMOUT: set_zoom(zoom - 10); break;
    case M_ZOOM0: set_zoom(100); break;
    case M_STATUS: status_on = !status_on; reg_set_dw(HKEY_CURRENT_USER, NP_KEY, L"StatusBar", (DWORD)status_on); layout(); relayout(); clamp_scroll(); redraw(); break;
    case M_ABOUT: MessageBoxW(hMain, L"Portals Notepad\n\nA plain text editor for Portals Core: UTF-8 and UTF-16 files, find, word wrap, zoom.", L"About Notepad", MB_OK | MB_ICONINFORMATION); break;
    }
}

/* ==== the window ========================================================================== */
static int mouse_pos(int mx, int my)
{
    int ln = top + (my - rc_text.top - PAD_Y) / line_h;
    if (my < rc_text.top + PAD_Y) ln = top - 1;
    if (ln < 0) return 0;
    return pos_at(ln, mx - rc_text.left - PAD_X + scroll_x);
}
static void on_key(WPARAM vk)
{
    int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0, shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    switch (vk) {
    case VK_LEFT: if (!shift && !ctrl && sel_a() != sel_b()) move_to(sel_a(), 0, 0); else move_to(step(caret, -1, ctrl), shift, 0); break;
    case VK_RIGHT: if (!shift && !ctrl && sel_a() != sel_b()) move_to(sel_b(), 0, 0); else move_to(step(caret, 1, ctrl), shift, 0); break;
    case VK_UP: move_lines(-1, shift); break;
    case VK_DOWN: move_lines(1, shift); break;
    case VK_PRIOR: move_lines(-(rows() - 1), shift); break;
    case VK_NEXT: move_lines(rows() - 1, shift); break;
    case VK_HOME: move_to(ctrl ? 0 : vl[line_of(caret)], shift, 0); break;
    case VK_END: move_to(ctrl ? tlen : line_end(line_of(caret)), shift, 0); break;
    case VK_DELETE:
        if (shift && sel_a() != sel_b()) copy_sel(1);
        else if (sel_a() != sel_b()) replace(sel_a(), sel_b(), NULL, 0, 0);
        else if (caret < tlen) replace(caret, step(caret, 1, ctrl), NULL, 0, 2);
        break;
    case VK_INSERT: if (ctrl) copy_sel(0); else if (shift) paste(); break;
    case VK_F3: command(shift ? M_FINDPREV : M_FINDNEXT); break;
    case VK_F5: command(M_TIME); break;
    case VK_ESCAPE: if (find_on) find_show(0); break;
    case VK_OEM_PLUS: case VK_ADD: if (ctrl) command(M_ZOOMIN); break;
    case VK_OEM_MINUS: case VK_SUBTRACT: if (ctrl) command(M_ZOOMOUT); break;
    default:
        if (!ctrl) break;
        switch (vk) {
        case 'A': command(M_SELALL); break;
        case 'C': command(M_COPY); break;
        case 'X': command(M_CUT); break;
        case 'V': command(M_PASTE); break;
        case 'Z': case 'Y': command(M_UNDO); break;
        case 'F': command(M_FIND); break;
        case 'N': command(shift ? M_NEWWIN : M_NEW); break;
        case 'O': command(M_OPEN); break;
        case 'S': command(shift ? M_SAVEAS : M_SAVE); break;
        case '0': command(M_ZOOM0); break;
        }
    }
}
static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        draw();
        cv_show_wnd(&cv, dc, h);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_SIZE:
        if (!hMain) break;
        layout(); relayout(); clamp_scroll(); redraw();
        return 0;
    case WM_SETFOCUS: CreateCaret(h, NULL, 1, line_h); ShowCaret(h); redraw(); return 0;
    case WM_KILLFOCUS: DestroyCaret(); InvalidateRect(h, NULL, FALSE); return 0;
    case WM_INITMENU: case WM_INITMENUPOPUP: menus_update(); return 0;
    case WM_COMMAND:
        if (!l || HIWORD(w) <= 1) { if ((HWND)l != hFind) command(LOWORD(w)); }
        if ((HWND)l == hFind && HIWORD(w) == EN_CHANGE && find_fail) { find_fail = 0; InvalidateRect(h, NULL, FALSE); }
        return 0;
    case WM_CTLCOLOREDIT: {
        static HBRUSH br; static u32 was = 0xFFFFFFFF;
        SetTextColor((HDC)w, RGB((T.text >> 16) & 255, (T.text >> 8) & 255, T.text & 255));
        SetBkColor((HDC)w, RGB((T.panel2 >> 16) & 255, (T.panel2 >> 8) & 255, T.panel2 & 255));
        if (was != T.panel2) { if (br) DeleteObject(br); br = CreateSolidBrush(RGB((T.panel2 >> 16) & 255, (T.panel2 >> 8) & 255, T.panel2 & 255)); was = T.panel2; }
        return (LRESULT)br;
    }
    case WM_KEYDOWN: on_key(w); return 0;
    case WM_CHAR:
        if (GetKeyState(VK_CONTROL) & 0x8000 && !(GetKeyState(VK_MENU) & 0x8000)) return 0;
        if (w == 8) { if (sel_a() != sel_b()) replace(sel_a(), sel_b(), NULL, 0, 0); else if (caret > 0) replace(step(caret, -1, 0), caret, NULL, 0, 2); }
        else if (w == 13) { WCHAR c = L'\n'; replace(sel_a(), sel_b(), &c, 1, 0); }
        else if (w == 9 || w >= 32) { WCHAR c = (WCHAR)w; replace(sel_a(), sel_b(), &c, 1, sel_a() == sel_b() && c != L' ' ? 1 : 0); }
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        if (find_on && pt_in(x, y, &rc_findbar)) {
            if (pt_in(x, y, &rc_fclose)) find_show(0);
            else if (pt_in(x, y, &rc_fnext)) find_step(1);
            else if (pt_in(x, y, &rc_fprev)) find_step(-1);
            else if (pt_in(x, y, &rc_fcase)) { find_case = !find_case; redraw(); }
            return 0;
        }
        SetFocus(h);
        if (x >= rc_sb.left && y < rc_text.bottom && nvl > rows()) {
            int ty, th;
            sb_thumb(&ty, &th);
            if (y >= ty && y < ty + th) { sb_drag = 1; sb_grab = y - ty; SetCapture(h); }
            else { top += y < ty ? -(rows() - 1) : rows() - 1; clamp_scroll(); }
            redraw();
            return 0;
        }
        if (y >= rc_text.bottom) return 0;
        int p = mouse_pos(x, y);
        if (m == WM_LBUTTONDBLCLK) {
            int a = p, b = p;
            while (a > 0 && is_word(tb[a - 1])) a--;
            while (b < tlen && is_word(tb[b])) b++;
            anchor = a; caret = b; want_x = -1; last_kind = 0;
            redraw();
            return 0;
        }
        move_to(p, (GetKeyState(VK_SHIFT) & 0x8000) != 0, 0);
        sel_drag = 1;
        SetCapture(h);
        return 0;
    }
    case WM_MOUSEMOVE: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        if (sb_drag) {
            int ty, th, hh = rc_sb.bottom - rc_sb.top - 8;
            sb_thumb(&ty, &th);
            if (hh - th > 0) top = (int)((long long)(y - sb_grab - rc_sb.top - 4) * (nvl - 1) / (hh - th));
            clamp_scroll(); redraw();
        } else if (sel_drag) {
            if (y < rc_text.top) { top--; clamp_scroll(); }
            if (y > rc_text.bottom) { top++; clamp_scroll(); }
            caret = mouse_pos(x, y); want_x = -1;
            redraw();
        }
        return 0;
    }
    case WM_LBUTTONUP: if (sel_drag || sb_drag) { sel_drag = sb_drag = 0; ReleaseCapture(); redraw(); } return 0;
    case WM_RBUTTONUP: {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        if (p.y >= rc_text.bottom) return 0;
        ClientToScreen(h, &p);
        HMENU mn = CreatePopupMenu();
        AppendMenuW(mn, MF_STRING, M_UNDO, L"Undo");
        AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
        AppendMenuW(mn, MF_STRING, M_CUT, L"Cut");
        AppendMenuW(mn, MF_STRING, M_COPY, L"Copy");
        AppendMenuW(mn, MF_STRING, M_PASTE, L"Paste");
        AppendMenuW(mn, MF_STRING, M_DELETE, L"Delete");
        AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
        AppendMenuW(mn, MF_STRING, M_SELALL, L"Select all");
        int sel = sel_a() != sel_b();
        EnableMenuItem(mn, M_UNDO, have_undo ? MF_ENABLED : MF_GRAYED);
        EnableMenuItem(mn, M_CUT, sel ? MF_ENABLED : MF_GRAYED);
        EnableMenuItem(mn, M_COPY, sel ? MF_ENABLED : MF_GRAYED);
        EnableMenuItem(mn, M_DELETE, sel ? MF_ENABLED : MF_GRAYED);
        int c = TrackPopupMenu(mn, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, h, NULL);
        DestroyMenu(mn);
        if (c) command(c);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int d = (short)HIWORD(w) / 40;
        if (LOWORD(w) & MK_CONTROL) { set_zoom(zoom + (d > 0 ? 10 : -10)); return 0; }
        if (LOWORD(w) & MK_SHIFT) scroll_x -= d * space_w * 3; else top -= d;
        clamp_scroll(); redraw();
        return 0;
    }
    case WM_DROPFILES: {
        WCHAR f[MAX_PATH];
        if (DragQueryFileW((HDROP)w, 0, f, MAX_PATH) && may_discard()) { load_file(f); caret_visible(); redraw(); }
        DragFinish((HDROP)w);
        return 0;
    }
    case WM_SETTINGCHANGE: theme_load(); redraw(); return 0;
    case WM_CLOSE: if (may_discard()) DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show)
{
    (void)prev; (void)show;
    hInst = inst;
    theme_load();
    DWORD v;
    WCHAR face[32];
    ZeroMemory(&lf, sizeof lf);
    lf.lfHeight = -15; lf.lfWeight = FW_NORMAL; lf.lfCharSet = DEFAULT_CHARSET;
    lstrcpyW(lf.lfFaceName, L"Consolas");
    if (reg_get_sz(HKEY_CURRENT_USER, NP_KEY, L"FontFace", face, 32) && face[0]) lstrcpyW(lf.lfFaceName, face);
    if (reg_get_dw(HKEY_CURRENT_USER, NP_KEY, L"FontHeight", &v) && v >= 6 && v <= 200) lf.lfHeight = -(LONG)v;
    if (reg_get_dw(HKEY_CURRENT_USER, NP_KEY, L"FontWeight", &v)) lf.lfWeight = (LONG)v;
    if (reg_get_dw(HKEY_CURRENT_USER, NP_KEY, L"FontItalic", &v)) lf.lfItalic = (BYTE)(v != 0);
    if (reg_get_dw(HKEY_CURRENT_USER, NP_KEY, L"WordWrap", &v)) wrap = v != 0;
    if (reg_get_dw(HKEY_CURRENT_USER, NP_KEY, L"StatusBar", &v)) status_on = v != 0;
    grow(4096);

    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = MainProc; wc.hInstance = inst; wc.lpszClassName = L"Notepad"; wc.style = CS_DBLCLKS;
    wc.hCursor = LoadCursorW(NULL, IDC_IBEAM);
    RegisterClassW(&wc);
    make_menu();
    cv_size(&cv, 8, 8);
    HWND w = CreateWindowExW(WS_EX_ACCEPTFILES, L"Notepad", L"Untitled - Notepad", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 820, 560, NULL, hMenu, inst, NULL);
    hFind = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, w, (HMENU)900, inst, NULL);
    SendMessageW(hFind, WM_SETFONT, (WPARAM)ui_font(13, 0), 0);
    hMain = w;
    layout();
    font_apply();

    /* the file to open: the command line (quotes allowed) */
    WCHAR arg[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, cmdl ? cmdl : "", -1, arg, MAX_PATH);
    WCHAR *a = arg;
    while (*a == L' ') a++;
    if (*a == L'"') { a++; for (WCHAR *q = a; *q; q++) if (*q == L'"') { *q = 0; break; } }
    for (int n = lstrlenW(a); n > 0 && a[n - 1] == L' '; n--) a[n - 1] = 0;
    if (*a) {
        int r = load_file(a);
        if (r == 0 && GetFileAttributesW(a) == INVALID_FILE_ATTRIBUTES) { GetFullPathNameW(a, MAX_PATH, path, NULL); ui_log("[notepad] new file \"%s\"\n", u8(path)); }   /* "notepad new.txt" */
        else if (r <= 0) MessageBoxW(w, L"Notepad could not open the file.", L"Notepad", MB_OK | MB_ICONWARNING);
    }
    set_title();
    ShowWindow(w, SW_SHOW);
    SetFocus(w);
    RECT wr;
    GetWindowRect(w, &wr);
    POINT o = { 0, 0 };
    ClientToScreen(w, &o);
    ui_log("[notepad] window %p at %d,%d size %dx%d, text at %d,%d\n", w, (int)wr.left, (int)wr.top, (int)(wr.right - wr.left), (int)(wr.bottom - wr.top), (int)o.x + PAD_X, (int)o.y + PAD_Y);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.hwnd == hFind && msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_RETURN) { find_step(GetKeyState(VK_SHIFT) & 0x8000 ? -1 : 1); continue; }
            if (msg.wParam == VK_ESCAPE) { find_show(0); continue; }
            if (msg.wParam == VK_F3) { find_step(GetKeyState(VK_SHIFT) & 0x8000 ? -1 : 1); continue; }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
