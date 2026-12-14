/*
 * colordlg.c - ChooseColor and ChooseFont (comdlg32) in the Windows 11 look:
 *
 *   ChooseColor: 48 basic colours and the 16 custom colours (lpCustColors,
 *     "Add to custom colours"), a preview, and red/green/blue boxes with
 *     up-down arrows; CC_RGBINIT starts at rgbResult.
 *   ChooseFont (minimal): face list (the faces GDI knows), style (Regular,
 *     Italic, Bold, Bold Italic), size, a sample; fills the LOGFONT and
 *     iPointSize; CF_INITTOLOGFONTSTRUCT starts from lpLogFont.
 * Both are modal dialogs with OK / Cancel, owner disabled while open.
 */
#include "../../gui/user/u.h"
#include "../../ole32/com.h"

/* a modal loop for our dialogs: Enter = OK (id 1), Esc = Cancel (id 2), Tab moves the focus */
typedef struct { int done, result; } mstate;
static int run_modal(HWND dlg, HWND owner, mstate *st)
{
    int owner_enabled = 0;
    if (owner && SYS(NtQuery, Q_ISENABLED, owner)) { EnableWindow(owner, FALSE); owner_enabled = 1; }
    ShowWindow(dlg, SW_SHOW);
    int quit = 0, qc = 0;
    while (!st->done && IsWindow(dlg)) {
        MSG m;
        if (!GetMessageW(&m, NULL, 0, 0)) { quit = 1; qc = (int)m.wParam; break; }
        if (m.message == WM_KEYDOWN && (m.hwnd == dlg || SYS(NtQuery, Q_ISCHILD, dlg, m.hwnd))) {
            if (m.wParam == VK_ESCAPE) { st->result = 0; st->done = 1; continue; }
            if (m.wParam == VK_RETURN) { send_msg(dlg, WM_COMMAND, 1, 0); continue; }
            if (m.wParam == VK_TAB) {
                HWND kids[64], list[64], f = GetFocus();
                int n = (int)SYS(NtListWindows, dlg, kids, 64), k = 0, cur = 0;
                for (int i = 0; i < n; i++) { wnd_info w; if (SYS(NtWndInfo, kids[i], &w) && (w.style & WS_TABSTOP) && !(w.style & WS_DISABLED)) { if (kids[i] == f) cur = k; list[k++] = kids[i]; } }
                if (k) SetFocus(list[(cur + ((SYS(NtKeyState, 0, VK_SHIFT) & 0x8000) ? k - 1 : 1)) % k]);
                continue;
            }
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (owner_enabled && IsWindow(owner)) EnableWindow(owner, TRUE);
    if (IsWindow(dlg)) { SYS(NtSetLong, dlg, (u64)(s64)-21, 0, 8, 1); DestroyWindow(dlg); }
    if (owner && IsWindow(owner)) { SYS(NtFocus, FOC_SETACTIVE, owner); deliver_sent(); }
    if (quit) SYS(NtPostMessage, 0, WM_QUIT, (u64)(s64)qc, 0, 2);
    return st->result;
}
static HWND make_dialog(const wchar *cls, WNDPROC proc, const wchar *title, HWND owner, int cw, int ch, void *state)
{
    static const wchar *done[4];
    int known = 0;
    for (int i = 0; i < 4; i++) if (done[i] == cls) known = 1;
    if (!known) {
        WNDCLASSEX_ wc;
        memset(&wc, 0, sizeof wc);
        wc.cbSize = sizeof wc; wc.lpfnWndProc = proc; wc.hCursor = (HCURSOR)(ULONG_PTR)(CURSOR_TAG | 32512); wc.lpszClassName = cls;
        wc.hbrBackground = (HBRUSH)(ULONG_PTR)16;
        SYS(NtRegisterClass, &wc, 1);
        for (int i = 0; i < 4; i++) if (!done[i]) { done[i] = cls; break; }
    }
    int l, t, r, b;
    nc_metrics(WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, &l, &t, &r, &b);
    int ww = cw + l + r, wh = ch + t + b;
    RECT wa, orc;
    SYS(NtMetrics, 1, 0, &wa);
    int x = (wa.right - ww) / 2, y = (wa.bottom - wh) / 2;
    if (owner && SYS(NtGetRect, owner, 1, &orc)) {                 /* over the owner if it fits there */
        int ox = orc.left + (orc.right - orc.left - ww) / 2, oy = orc.top + (orc.bottom - orc.top - wh) / 2;
        if (ox >= wa.left && oy >= wa.top && ox + ww <= wa.right && oy + wh <= wa.bottom) { x = ox; y = oy; }
    }
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    HWND h = CreateWindowExW(0, cls, title, WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, ww, wh, owner, NULL, NULL, NULL);
    if (h) SYS(NtSetLong, h, (u64)(s64)-21, state, 8, 1);
    return h;
}
static HWND child(HWND p, const char *cls, const char *text, DWORD style, int x, int y, int w, int h, int id)
{
    wchar c[32], t[64];
    a2w(cls, c, 32); a2w(text ? text : "", t, 64);
    return CreateWindowExW(!strcmp(cls, "EDIT") ? WS_EX_CLIENTEDGE : 0, c, t, WS_CHILD | WS_VISIBLE | style, x, y, w, h, p, (HMENU)(ULONG_PTR)id, NULL, NULL);
}

/* ==== ChooseColor =============================================================================== */
typedef struct { DWORD lStructSize; HWND hwndOwner; HWND hInstance; COLORREF rgbResult; COLORREF *lpCustColors; DWORD Flags;
                 LPARAM lCustData; void *lpfnHook; const void *lpTemplateName; } CHOOSECOLOR_;
#define CC_RGBINIT 1
static const u32 basic[48] = {
    0xFF8080, 0xFFFF80, 0x80FF80, 0x00FF80, 0x80FFFF, 0x0080FF, 0xFF80C0, 0xFF80FF,
    0xFF0000, 0xFFFF00, 0x80FF00, 0x00FF40, 0x00FFFF, 0x0080C0, 0x8080C0, 0xFF00FF,
    0x804040, 0xFF8040, 0x00FF00, 0x008080, 0x004080, 0x8080FF, 0x800040, 0xFF0080,
    0x800000, 0xFF8000, 0x008000, 0x008040, 0x0000FF, 0x0000A0, 0x800080, 0x8000FF,
    0x400000, 0x804000, 0x004000, 0x004040, 0x000080, 0x000040, 0x400040, 0x400080,
    0x000000, 0x808000, 0x808040, 0x808080, 0x408080, 0xC0C0C0, 0x400040, 0xFFFFFF,
};
typedef struct { mstate st; u32 cur; u32 custom[16]; int sel_custom; HWND r, g, b; int updating; } ccstate;
#define CC_SW 26
static void SetWindowTextA_(HWND h, const char *a);
static void cc_cell(int i, int *x, int *y) { *x = 16 + (i % 8) * (CC_SW + 6); *y = 34 + (i / 8) * (CC_SW + 6); }
static void cc_custom_cell(int i, int *x, int *y) { *x = 16 + (i % 8) * (CC_SW + 6); *y = 254 + (i / 8) * (CC_SW + 6); }
static void cc_set_edits(ccstate *c)
{
    c->updating = 1;
    char a[8];
    fmt_snprintf(a, sizeof a, "%u", (c->cur >> 16) & 255); SetWindowTextA_(c->r, a);
    fmt_snprintf(a, sizeof a, "%u", (c->cur >> 8) & 255); SetWindowTextA_(c->g, a);
    fmt_snprintf(a, sizeof a, "%u", c->cur & 255); SetWindowTextA_(c->b, a);
    c->updating = 0;
}
static void SetWindowTextA_(HWND h, const char *a) { wchar w[32]; a2w(a, w, 32); send_msg(h, WM_SETTEXT, 0, (LPARAM)w); }
static int edit_int(HWND h) { wchar w[16]; w[0] = 0; send_msg(h, WM_GETTEXT, 16, (LPARAM)w); int v = 0; for (int i = 0; w[i] >= '0' && w[i] <= '9'; i++) v = v * 10 + (w[i] - '0'); return v > 255 ? 255 : v; }
static LRESULT WINAPI ColorProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    ccstate *c = (ccstate *)SYS(NtGetLong, h, (u64)(s64)-21, 8);
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (c && dc) {
            SetBkMode(dc, 1);
            pd_text(dc, 16, 10, TH_CTRL_TEXT, (const wchar *)L"Basic colours", 13);
            pd_text(dc, 16, 230, TH_CTRL_TEXT, (const wchar *)L"Custom colours", 14);
            for (int i = 0; i < 48; i++) {
                int x, y;
                cc_cell(i, &x, &y);
                int sel = basic[i] == c->cur;
                pd_round(dc, PD_FILL_ROUND, x - 2, y - 2, x + CC_SW + 2, y + CC_SW + 2, 5, sel ? TH_ACCENT : TH_FACE);
                pd_round(dc, PD_FILL_ROUND, x, y, x + CC_SW, y + CC_SW, 4, 0xD3C7BA);
                pd_round(dc, PD_FILL_ROUND, x + 1, y + 1, x + CC_SW - 1, y + CC_SW - 1, 3, basic[i]);
            }
            for (int i = 0; i < 16; i++) {
                int x, y;
                cc_custom_cell(i, &x, &y);
                pd_round(dc, PD_FILL_ROUND, x - 2, y - 2, x + CC_SW + 2, y + CC_SW + 2, 5, i == c->sel_custom ? TH_ACCENT : TH_FACE);
                pd_round(dc, PD_FILL_ROUND, x, y, x + CC_SW, y + CC_SW, 4, 0xD3C7BA);
                pd_round(dc, PD_FILL_ROUND, x + 1, y + 1, x + CC_SW - 1, y + CC_SW - 1, 3, c->custom[i]);
            }
            pd_text(dc, 290, 10, TH_CTRL_TEXT, (const wchar *)L"Colour", 6);
            pd_round(dc, PD_FILL_ROUND, 290, 34, 430, 124, 6, 0xD3C7BA);
            pd_round(dc, PD_FILL_ROUND, 291, 35, 429, 123, 5, c->cur);
            pd_text(dc, 290, 146, TH_CTRL_TEXT, (const wchar *)L"Red", 3);
            pd_text(dc, 290, 182, TH_CTRL_TEXT, (const wchar *)L"Green", 5);
            pd_text(dc, 290, 218, TH_CTRL_TEXT, (const wchar *)L"Blue", 4);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (!c) return 0;
        int x = (short)(lp & 0xFFFF), y = (short)(lp >> 16);
        for (int i = 0; i < 48; i++) { int cx, cy; cc_cell(i, &cx, &cy); if (x >= cx && x < cx + CC_SW && y >= cy && y < cy + CC_SW) { c->cur = basic[i]; c->sel_custom = -1; cc_set_edits(c); InvalidateRect(h, NULL, FALSE); } }
        for (int i = 0; i < 16; i++) { int cx, cy; cc_custom_cell(i, &cx, &cy); if (x >= cx && x < cx + CC_SW && y >= cy && y < cy + CC_SW) { c->cur = c->custom[i]; c->sel_custom = i; cc_set_edits(c); InvalidateRect(h, NULL, FALSE); } }
        return 0;
    }
    case WM_COMMAND: {
        if (!c) return 0;
        int id = (int)(wp & 0xFFFF), code = (int)(wp >> 16);
        if (id == 1) { c->st.result = 1; c->st.done = 1; }
        else if (id == 2) { c->st.result = 0; c->st.done = 1; }
        else if (id == 10) {                                      /* add to custom colours */
            int i = c->sel_custom >= 0 ? c->sel_custom : 0;
            if (c->sel_custom < 0) for (int k = 0; k < 16; k++) if (c->custom[k] == 0xFFFFFF) { i = k; break; }
            c->custom[i] = c->cur; c->sel_custom = (i + 1) % 16;
            InvalidateRect(h, NULL, FALSE);
        } else if ((id >= 11 && id <= 13) && code == 0x300 && !c->updating) {     /* EN_CHANGE */
            c->cur = ((u32)edit_int(c->r) << 16) | ((u32)edit_int(c->g) << 8) | (u32)edit_int(c->b);
            InvalidateRect(h, NULL, FALSE);
        }
        return 0;
    }
    case WM_CLOSE: if (c) { c->st.result = 0; c->st.done = 1; } return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static BOOL choose_color(CHOOSECOLOR_ *cc)
{
    if (!cc || cc->lStructSize < sizeof(CHOOSECOLOR_)) return FALSE;
    ctl_register_classes();
    ccstate c;
    memset(&c, 0, sizeof c);
    c.cur = (cc->Flags & CC_RGBINIT) ? cref2px(cc->rgbResult) : 0;
    c.sel_custom = -1;
    for (int i = 0; i < 16; i++) c.custom[i] = cc->lpCustColors ? cref2px(cc->lpCustColors[i]) : 0xFFFFFF;
    HWND h = make_dialog((const wchar *)L"PortalsColorDialog", ColorProc, (const wchar *)L"Colour", cc->hwndOwner, 470, 380, &c);
    if (!h) return FALSE;
    child(h, "BUTTON", "Add to custom colours", WS_TABSTOP, 290, 254, 166, 30, 10);
    HWND first = NULL;
    c.updating = 1;                                               /* the up-downs write 0 into their buddies */
    for (int k = 0; k < 3; k++) {
        HWND e = child(h, "EDIT", "", WS_TABSTOP | 0x2000 /* ES_NUMBER */, 344, 140 + k * 36, 60, 28, 11 + k);
        HWND u = CreateWindowExW(0, (const wchar *)L"msctls_updown32", NULL, WS_CHILD | WS_VISIBLE | 0x2 | 0x4 | 0x20 | 0x80, 0, 0, 0, 0, h, (HMENU)(ULONG_PTR)(20 + k), NULL, NULL);
        if (u) { send_msg(u, 0x46F, 0, 255); send_msg(u, 0x469, (WPARAM)e, 0); }
        if (k == 0) { c.r = e; first = e; } else if (k == 1) c.g = e; else c.b = e;
    }
    c.updating = 0;
    cc_set_edits(&c);
    child(h, "BUTTON", "OK", WS_TABSTOP | 1, 470 - 232, 380 - 48, 106, 32, 1);
    child(h, "BUTTON", "Cancel", WS_TABSTOP, 470 - 118, 380 - 48, 106, 32, 2);
    if (first) SetFocus(first);
    gui_log("[gui] ChooseColor open\n");
    int r = run_modal(h, cc->hwndOwner ? (HWND)SYS(NtQuery, Q_GETANCESTOR, cc->hwndOwner) : NULL, &c.st);
    if (r) {
        cc->rgbResult = px2cref(c.cur);
        if (cc->lpCustColors) for (int i = 0; i < 16; i++) cc->lpCustColors[i] = px2cref(c.custom[i]);
    }
    gui_log("[gui] ChooseColor closed: %s %06x\n", r ? "OK" : "cancelled", c.cur);
    return r != 0;
}
BOOL WINAPI ChooseColorW(void *c) { return choose_color(c); }
BOOL WINAPI ChooseColorA(void *c) { return choose_color(c); }

/* ==== ChooseFont ===================================================================================== */
typedef struct { DWORD lStructSize; HWND hwndOwner; HDC hDC; void *lpLogFont; int iPointSize; DWORD Flags; COLORREF rgbColors;
                 LPARAM lCustData; void *lpfnHook; const void *lpTemplateName; HINSTANCE hInstance; void *lpszStyle; WORD nFontType;
                 int nSizeMin, nSizeMax; } CHOOSEFONT_;
#define CF_INITTOLOGFONTSTRUCT 0x40
static const char *const faces[] = { "Segoe UI", "Arial", "Calibri", "Cambria", "Consolas", "Courier New", "Georgia", "Microsoft Sans Serif",
                                     "Tahoma", "Times New Roman", "Trebuchet MS", "Verdana" };
static const char *const styles[] = { "Regular", "Italic", "Bold", "Bold Italic" };
static const int sizes[] = { 8, 9, 10, 11, 12, 14, 16, 18, 20, 22, 24, 26, 28, 36, 48, 72 };
typedef struct { mstate st; HWND face, style, size; int f, s, pt; HFONT sample; } cfstate;
typedef HFONT (WINAPI *cf_fn)(int, int, int, int, int, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, const wchar *);
typedef BOOL (WINAPI *delobj_fn)(HGDIOBJ);
static void cf_update(HWND h, cfstate *c)
{
    c->f = (int)send_msg(c->face, 0x188, 0, 0); if (c->f < 0) c->f = 0;
    c->s = (int)send_msg(c->style, 0x188, 0, 0); if (c->s < 0) c->s = 0;
    int si = (int)send_msg(c->size, 0x188, 0, 0);
    c->pt = si >= 0 ? sizes[si] : 11;
    DLLFN(cf, "gdi32.dll", "CreateFontW", cf_fn);
    DLLFN(del, "gdi32.dll", "DeleteObject", delobj_fn);
    if (c->sample && del) del(c->sample);
    wchar fw[40];
    a2w(faces[c->f], fw, 40);
    c->sample = cf ? cf(-(c->pt * 96 / 72), 0, 0, 0, (c->s & 2) ? 700 : 400, (c->s & 1), 0, 0, 0, 0, 0, 0, 0, fw) : NULL;
    InvalidateRect(h, NULL, FALSE);
}
static LRESULT WINAPI FontProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    cfstate *c = (cfstate *)SYS(NtGetLong, h, (u64)(s64)-21, 8);
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (c && dc) {
            pd_text(dc, 16, 10, TH_CTRL_TEXT, (const wchar *)L"Font", 4);
            pd_text(dc, 236, 10, TH_CTRL_TEXT, (const wchar *)L"Style", 5);
            pd_text(dc, 376, 10, TH_CTRL_TEXT, (const wchar *)L"Size", 4);
            pd_text(dc, 16, 214, TH_CTRL_TEXT, (const wchar *)L"Sample", 6);
            pd_round(dc, PD_FILL_ROUND, 16, 236, 464, 310, 6, 0xD3C7BA);
            pd_round(dc, PD_FILL_ROUND, 17, 237, 463, 309, 5, 0xFFFFFF);
            HGDIOBJ old = c->sample ? SelectObject(dc, c->sample) : NULL;
            const int *w = pd_widths(dc);
            pd_text(dc, 30, 273 - w[95] / 2, TH_CTRL_TEXT, (const wchar *)L"AaBbYyZz", 8);
            if (old) SelectObject(dc, old);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_COMMAND: {
        if (!c) return 0;
        int id = (int)(wp & 0xFFFF), code = (int)(wp >> 16);
        if (id == 1) { c->st.result = 1; c->st.done = 1; }
        else if (id == 2) { c->st.result = 0; c->st.done = 1; }
        else if (code == 1) cf_update(h, c);                      /* LBN_SELCHANGE */
        return 0;
    }
    case WM_CLOSE: if (c) { c->st.result = 0; c->st.done = 1; } return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static BOOL choose_font(CHOOSEFONT_ *cf, int ansi)
{
    if (!cf || cf->lStructSize < sizeof(CHOOSEFONT_) - 8 || !cf->lpLogFont) return FALSE;
    ctl_register_classes();
    cfstate c;
    memset(&c, 0, sizeof c);
    HWND h = make_dialog((const wchar *)L"PortalsFontDialog", FontProc, (const wchar *)L"Font", cf->hwndOwner, 480, 370, &c);
    if (!h) return FALSE;
    c.face = child(h, "ListBox", NULL, WS_TABSTOP | WS_BORDER | WS_VSCROLL | 1, 16, 34, 206, 170, 11);
    c.style = child(h, "ListBox", NULL, WS_TABSTOP | WS_BORDER | 1, 236, 34, 126, 170, 12);
    c.size = child(h, "ListBox", NULL, WS_TABSTOP | WS_BORDER | WS_VSCROLL | 1, 376, 34, 88, 170, 13);
    wchar w[48];
    for (unsigned i = 0; i < sizeof faces / sizeof faces[0]; i++) { a2w(faces[i], w, 48); send_msg(c.face, 0x180, 0, (LPARAM)w); }
    for (int i = 0; i < 4; i++) { a2w(styles[i], w, 48); send_msg(c.style, 0x180, 0, (LPARAM)w); }
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) { char a[8]; fmt_snprintf(a, sizeof a, "%d", sizes[i]); a2w(a, w, 48); send_msg(c.size, 0x180, 0, (LPARAM)w); }
    int fi = 0, st = 0, si = 3;
    if (cf->Flags & CF_INITTOLOGFONTSTRUCT) {
        LOGFONTW lw;
        if (ansi) { const LOGFONTA *la = cf->lpLogFont; memcpy(&lw, la, 28); a2w(la->lfFaceName, lw.lfFaceName, 32); }
        else memcpy(&lw, cf->lpLogFont, sizeof lw);
        char fa[40];
        w2a(lw.lfFaceName, fa, sizeof fa);
        for (unsigned i = 0; i < sizeof faces / sizeof faces[0]; i++) if (!stricmp_(faces[i], fa)) fi = (int)i;
        st = (lw.lfItalic ? 1 : 0) | (lw.lfWeight >= 600 ? 2 : 0);
        int pt = lw.lfHeight < 0 ? -lw.lfHeight * 72 / 96 : lw.lfHeight ? lw.lfHeight * 72 / 96 : 11;
        for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) if (sizes[i] <= pt) si = (int)i;
    }
    send_msg(c.face, 0x186, (WPARAM)fi, 0); send_msg(c.style, 0x186, (WPARAM)st, 0); send_msg(c.size, 0x186, (WPARAM)si, 0);
    cf_update(h, &c);
    child(h, "BUTTON", "OK", WS_TABSTOP | 1, 480 - 232, 370 - 48, 106, 32, 1);
    child(h, "BUTTON", "Cancel", WS_TABSTOP, 480 - 118, 370 - 48, 106, 32, 2);
    SetFocus(c.face);
    gui_log("[gui] ChooseFont open\n");
    int r = run_modal(h, cf->hwndOwner ? (HWND)SYS(NtQuery, Q_GETANCESTOR, cf->hwndOwner) : NULL, &c.st);
    if (c.sample) { DLLFN(del, "gdi32.dll", "DeleteObject", delobj_fn); if (del) del(c.sample); }
    if (r) {
        LOGFONTW lw;
        memset(&lw, 0, sizeof lw);
        lw.lfHeight = -(c.pt * 96 / 72); lw.lfWeight = (c.s & 2) ? 700 : 400; lw.lfItalic = (BYTE)(c.s & 1); lw.lfCharSet = 1;
        lw.lfQuality = 5; lw.lfOutPrecision = 3;
        if (ansi) { LOGFONTA *la = cf->lpLogFont; memcpy(la, &lw, 28); fmt_snprintf(la->lfFaceName, 32, "%s", faces[c.f]); }
        else { a2w(faces[c.f], lw.lfFaceName, 32); memcpy(cf->lpLogFont, &lw, sizeof lw); }
        cf->iPointSize = c.pt * 10;
        cf->nFontType = 0x2000;                                     /* SCREEN_FONTTYPE */
    }
    gui_log("[gui] ChooseFont closed: %s %s %d\n", r ? "OK" : "cancelled", faces[c.f], c.pt);
    return r != 0;
}
BOOL WINAPI ChooseFontW(void *c) { return choose_font(c, 0); }
BOOL WINAPI ChooseFontA(void *c) { return choose_font(c, 1); }
