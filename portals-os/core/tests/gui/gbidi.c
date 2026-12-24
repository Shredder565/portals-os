/* gbidi.c - GUI test: complex text. Right-to-left and mixed lines, Arabic joining and lam-alef, marks (Arabic, Hebrew,
 * Latin), DrawText and ExtTextOut with RTLREADING and lpDx, the EDIT control's caret, selection and arrow keys in mixed
 * text, STATIC with WS_EX_RTLREADING, and Uniscribe (usp10.dll). Reports over stdout ("GUITEST bidi ..."). */
#include <windows.h>
#include <usp10.h>
#include <stdio.h>
#include <string.h>

#define say(...) do { printf("GUITEST bidi " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
#define ck(name, ok) say("%s: %s", (ok) ? "OK" : "WRONG", name)

static const wchar_t SALAM[] = L"\u0627\u0644\u0633\u0644\u0627\u0645 \u0639\u0644\u064a\u0643\u0645 \u0648\u0631\u062d\u0645\u0629 \u0627\u0644\u0644\u0647";
static const wchar_t BISMI[] = L"\u0628\u0650\u0633\u0652\u0645\u0650 \u0627\u0644\u0644\u0651\u064e\u0647\u0650 \u0627\u0644\u0631\u064e\u0651\u062d\u0652\u0645\u064e\u0646\u0650";
static const wchar_t SHALOM[] = L"\u05e9\u05c1\u05b8\u05dc\u05d5\u05b9\u05dd \u05e2\u05d5\u05b9\u05dc\u05b8\u05dd, \u05d1\u05bc\u05b0\u05e8\u05b5\u05d0\u05e9\u05c1\u05b4\u05d9\u05ea";
static const wchar_t MIXED[] = L"Portals \u0628\u0648\u0631\u062a\u0627\u0644\u0632 (2026) \u05e9\u05dc\u05d5\u05dd 12:30!";
static const wchar_t LATIN[] = L"Vie\u0323\u0302t Nam cafe\u0301 x\u0301y\u0302 q\u0323\u0307 \u0438\u0306 n\u0303";
static const wchar_t PARA[] = L"\u0647\u0630\u0627 \u0646\u0635 \u0639\u0631\u0628\u064a \u0637\u0648\u064a\u0644 \u0644\u0627\u062e\u062a\u0628\u0627\u0631 \u0627\u0644\u062a\u0641\u0627\u0641 "
                             L"\u0627\u0644\u0623\u0633\u0637\u0631 \u0645\u0639 \u0643\u0644\u0645\u0629 Portals \u0641\u064a \u0627\u0644\u0648\u0633\u0637.";
static const wchar_t EDTEXT[] = L"abc \u05d0\u05d1\u05d2 def";

static HFONT mk(int h, const wchar_t *face) { return CreateFontW(h, 0, 0, 0, 400, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face); }
static int width(HDC dc, const wchar_t *s) { SIZE z = { 0, 0 }; GetTextExtentPoint32W(dc, s, lstrlenW(s), &z); return z.cx; }

/* a white canvas with black text */
typedef struct { HDC dc; HBITMAP bm; DWORD *px; } canvas;
#define CW 400
#define CH 60
static canvas cv(HFONT f)
{
    canvas c;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = CW; bi.bmiHeader.biHeight = -CH; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    c.dc = CreateCompatibleDC(NULL);
    c.bm = CreateDIBSection(c.dc, &bi, 0, (void **)&c.px, NULL, 0);
    SelectObject(c.dc, c.bm);
    SelectObject(c.dc, f);
    SetBkMode(c.dc, TRANSPARENT);
    for (int i = 0; i < CW * CH; i++) c.px[i] = 0xFFFFFF;
    return c;
}
static int same(canvas a, canvas b)
{
    GdiFlush();
    int ink = 0;
    for (int i = 0; i < CW * CH; i++) { if ((a.px[i] ^ b.px[i]) & 0xFFFFFF) return 0; ink += (a.px[i] & 0xFFFFFF) != 0xFFFFFF; }
    return ink > 20;
}

static void gdi_checks(HFONT f)
{
    canvas a = cv(f), b = cv(f);
    TextOutW(a.dc, 5, 5, L"cafe\u0301", 5); TextOutW(b.dc, 5, 5, L"caf\u00e9", 4);
    ck("TextOut: e + U+0301 looks like U+00E9", same(a, b) && width(a.dc, L"cafe\u0301") == width(a.dc, L"caf\u00e9"));
    a = cv(f); b = cv(f);
    int wa = width(a.dc, L"\u05d0"), wb = width(a.dc, L"\u05d1"), wg = width(a.dc, L"\u05d2");
    TextOutW(a.dc, 5, 5, L"\u05d0\u05d1\u05d2", 3);
    TextOutW(b.dc, 5, 5, L"\u05d2", 1); TextOutW(b.dc, 5 + wg, 5, L"\u05d1", 1); TextOutW(b.dc, 5 + wg + wb, 5, L"\u05d0", 1);
    ck("TextOut: Hebrew letters from right to left", same(a, b) && width(a.dc, L"\u05d0\u05d1\u05d2") == wa + wb + wg);
    a = cv(f); b = cv(f);
    TextOutW(a.dc, 5, 5, L"ab \u05d0\u05d1 (c)", 9);
    int x = 5; TextOutW(b.dc, x, 5, L"ab ", 3); x += width(b.dc, L"ab "); TextOutW(b.dc, x, 5, L"\u05d1", 1); x += wb; TextOutW(b.dc, x, 5, L"\u05d0", 1); x += wa; TextOutW(b.dc, x, 5, L" (c)", 4);
    ck("TextOut: a right-to-left word in left-to-right text", same(a, b));
    a = cv(f); b = cv(f);
    ExtTextOutW(a.dc, 5, 5, ETO_RTLREADING, NULL, L"ab (\u05d0) 12", 9, NULL);
    x = 5; TextOutW(b.dc, x, 5, L"12 (", 4); x += width(b.dc, L"12 ("); TextOutW(b.dc, x, 5, L"\u05d0", 1); x += wa; TextOutW(b.dc, x, 5, L") ab", 4);
    ck("ETO_RTLREADING: right-to-left paragraph, mirrored brackets", same(a, b));
    a = cv(f); b = cv(f);
    SetTextAlign(a.dc, TA_RTLREADING); TextOutW(a.dc, 5, 5, L"Hello!", 6); TextOutW(b.dc, 5, 5, L"!Hello", 6);
    ck("TA_RTLREADING: \"Hello!\" shows as \"!Hello\"", same(a, b));
    a = cv(f); b = cv(f);
    int dx[3] = { 40, 30, 20 };
    ExtTextOutW(a.dc, 5, 5, 0, NULL, L"abc", 3, dx);
    TextOutW(b.dc, 5, 5, L"a", 1); TextOutW(b.dc, 45, 5, L"b", 1); TextOutW(b.dc, 75, 5, L"c", 1);
    ck("ExtTextOut: lpDx places the characters", same(a, b));
    a = cv(f); b = cv(f);
    WORD gi[8];
    GetGlyphIndicesW(a.dc, L"Glyph", 5, gi, 0);
    ExtTextOutW(a.dc, 5, 5, ETO_GLYPH_INDEX, NULL, (LPCWSTR)gi, 5, NULL); TextOutW(b.dc, 5, 5, L"Glyph", 5);
    ck("ETO_GLYPH_INDEX with GetGlyphIndices", same(a, b));
    ck("lam-alef is one glyph, letters join", width(a.dc, L"\u0644\u0627") < width(a.dc, L"\u0644") + width(a.dc, L"\u0627") && width(a.dc, L"\u0628\u0628\u0628") != 3 * width(a.dc, L"\u0628"));
    ck("marks take no room", width(a.dc, L"\u0628\u0650\u0633\u0652\u0645") == width(a.dc, L"\u0628\u0633\u0645") && width(a.dc, L"\u05d1\u05b8") == wb);
    RECT r = { 0, 0, 150, 0 };
    int h1 = DrawTextW(a.dc, PARA, -1, &r, DT_WORDBREAK | DT_CALCRECT | DT_RTLREADING);
    TEXTMETRICW tm; GetTextMetricsW(a.dc, &tm);
    say("drawtext wrapped height=%d lines=%d", h1, (int)(h1 / tm.tmHeight));
}

static void usp_checks(void)
{
    HDC dc = CreateCompatibleDC(NULL);
    HFONT ui = mk(-32, L"Segoe UI"), ar = mk(-32, L"Arabic Typesetting");
    SelectObject(dc, ar);
    wchar_t face[64]; GetTextFaceW(dc, 64, face);
    SCRIPT_CONTROL sc; SCRIPT_STATE ss; SCRIPT_ITEM it[32]; int n = 0;
    memset(&sc, 0, sizeof sc); memset(&ss, 0, sizeof ss);
    HRESULT hr = ScriptItemize(MIXED, lstrlenW(MIXED), 32, &sc, &ss, it, &n);
    char line[600] = "";
    for (int i = 0; i <= n && !hr; i++) sprintf(line + strlen(line), " %d:%d", it[i].iCharPos, i < n ? it[i].a.s.uBidiLevel : -1);
    say("itemize hr=%lx items=%d%s", hr, n, line);
    BYTE lv[32]; int v2l[32], l2v[32];
    for (int i = 0; i < n; i++) lv[i] = it[i].a.s.uBidiLevel;
    ck("ScriptLayout", ScriptLayout(n, lv, v2l, l2v) == S_OK && v2l[0] == 0 && l2v[v2l[n / 2]] == n / 2);
    const SCRIPT_PROPERTIES **pp; int np = 0;
    ck("ScriptGetProperties: Arabic is complex", ScriptGetProperties(&pp, &np) == S_OK && np > 4 && pp[it[1].a.eScript]->fComplex && !pp[it[0].a.eScript]->fComplex);
    ck("ScriptIsComplex", ScriptIsComplex(SALAM, 5, SIC_COMPLEX) == S_OK && ScriptIsComplex(L"abc", 3, SIC_COMPLEX) == S_FALSE);
    static const wchar_t *const T[4] = { SALAM, BISMI, L"\u0644\u0627 \u0644\u0622 \u0628\u0644\u0651\u064e\u0627", L"\u05e9\u05c1\u05b8\u05dc\u05d5\u05b9\u05dd" };
    for (int t = 0; t < 4; t++) {
        SCRIPT_CACHE cache = NULL; WORD g[128], lc[64]; SCRIPT_VISATTR va[128]; int adv[128], ng = 0, len = lstrlenW(T[t]); GOFFSET off[128]; ABC abc;
        ScriptItemize(T[t], len, 32, &sc, &ss, it, &n);
        HRESULT h1 = ScriptShape(dc, &cache, T[t], len, 128, &it[0].a, g, lc, va, &ng);
        HRESULT h2 = h1 ? h1 : ScriptPlace(dc, &cache, g, ng, va, &it[0].a, adv, off, &abc);
        char o[1500] = "";
        for (int i = 0; i < ng && !h2; i++) sprintf(o + strlen(o), "|%d,%d,%ld,%ld,%d", g[i], adv[i], off[i].du, off[i].dv, va[i].fClusterStart);
        say("shape %d items=%d hr=%lx %s %s", t, n, h2, h2 ? "" : o + 1, "end");
        if (!h2) {
            int ok = 1, cp, tr, x, x2;
            for (int i = 0; i < len; i++) {
                ScriptCPtoX(i, FALSE, len, ng, lc, va, adv, &it[0].a, &x); ScriptCPtoX(i, TRUE, len, ng, lc, va, adv, &it[0].a, &x2);
                if (x2 > x) ok = 0;                                                            /* right to left */
                if (x - x2 > 2) { ScriptXtoCP((x + x2) / 2 + 1, len, ng, lc, va, adv, &it[0].a, &cp, &tr); if (cp != i) ok = 0; }
            }
            ck("ScriptCPtoX and ScriptXtoCP agree", ok);
            canvas a = cv(ar), b = cv(ar);
            ScriptTextOut(a.dc, &cache, 5, 5, 0, NULL, &it[0].a, NULL, 0, g, ng, adv, NULL, off); TextOutW(b.dc, 5, 5, T[t], len);
            ck("ScriptTextOut draws like TextOut", same(a, b));
        }
        ScriptFreeCache(&cache);
    }
    SelectObject(dc, ui);
    SCRIPT_CACHE cache = NULL; WORD g[128], lc[64]; SCRIPT_VISATTR va[128]; int ng;
    ScriptItemize(SALAM, 5, 32, &sc, &ss, it, &n);
    ck("ScriptShape: USP_E_SCRIPT_NOT_IN_FONT", ScriptShape(dc, &cache, SALAM, 5, 128, &it[0].a, g, lc, va, &ng) == USP_E_SCRIPT_NOT_IN_FONT);
    ScriptFreeCache(&cache);
    SCRIPT_STRING_ANALYSIS ssa = NULL;
    int len = lstrlenW(MIXED), ok = 1;
    hr = ScriptStringAnalyse(dc, MIXED, len, 3 * len, -1, SSA_GLYPHS | SSA_FALLBACK, 0, NULL, NULL, NULL, NULL, NULL, &ssa);
    if (!hr) {
        const SIZE *z = ScriptString_pSize(ssa);
        for (int i = 0; i < len; i++) { int a, b, cp, tr; ScriptStringCPtoX(ssa, i, FALSE, &a); ScriptStringCPtoX(ssa, i, TRUE, &b); if (abs(a - b) > 2) { ScriptStringXtoCP(ssa, (a + b) / 2, &cp, &tr); if (cp != i) ok = 0; } }
        ck("ScriptString: CPtoX and XtoCP agree, as wide as TextOut", ok && z->cx == width(dc, MIXED));
        ScriptStringFree(&ssa);
    }
    ck("ScriptStringFree", ssa == NULL && !hr);
}

static HWND edit, stat;
static HFONT f26, f20;
static void sel(char *o) { DWORD a, b; SendMessageW(edit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b); sprintf(o + strlen(o), "%lu ", b); }
static int px(int i) { return (short)LOWORD(SendMessageW(edit, EM_POSFROMCHAR, (WPARAM)i, 0)); }
static void edit_checks(void)
{
    char o[400] = "";
    for (int i = 0; i <= 11; i++) sprintf(o + strlen(o), "%d ", px(i));
    say("edit positions %s", o);
    ck("EDIT: Hebrew carets go from right to left", px(0) < px(1) && px(3) < px(5) && px(4) > px(5) && px(5) > px(6) && px(4) == px(7) && px(8) > px(7) && px(11) > px(10));
    SendMessageW(edit, EM_SETSEL, 0, 0);
    o[0] = 0;
    for (int i = 0; i < 12; i++) { SendMessageW(edit, WM_KEYDOWN, VK_RIGHT, 0); sel(o); }
    say("edit right %s", o);
    o[0] = 0;
    for (int i = 0; i < 12; i++) { SendMessageW(edit, WM_KEYDOWN, VK_LEFT, 0); sel(o); }
    say("edit left %s", o);
    int mid = (px(5) + px(6)) / 2;
    ck("EDIT: EM_CHARFROMPOS in right-to-left text", LOWORD(SendMessageW(edit, EM_CHARFROMPOS, 0, MAKELPARAM(mid + 2, 8))) == 5 && LOWORD(SendMessageW(edit, EM_CHARFROMPOS, 0, MAKELPARAM(mid - 3, 8))) == 6);
    wchar_t t[64];
    SetWindowTextW(edit, L"xe\u0323\u0301y");
    SendMessageW(edit, EM_SETSEL, 1, 1);
    SendMessageW(edit, WM_KEYDOWN, VK_RIGHT, 0);
    o[0] = 0; sel(o);
    SendMessageW(edit, WM_CHAR, 8, 0);
    GetWindowTextW(edit, t, 64);
    ck("EDIT: Right skips the marks, Backspace takes the last mark", !strcmp(o, "4 ") && !lstrcmpW(t, L"xe\u0323y"));
    SendMessageW(edit, EM_SETSEL, 1, 1);
    SendMessageW(edit, WM_KEYDOWN, VK_DELETE, 0);
    GetWindowTextW(edit, t, 64);
    ck("EDIT: Delete takes the letter with its marks", !lstrcmpW(t, L"xy"));
    SetWindowTextW(edit, EDTEXT);
    SendMessageW(edit, EM_SETSEL, 2, 6);
    SetFocus(edit);
}

static void paint(HWND h, HDC dc)
{
    (void)h;
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, f26);
    TextOutW(dc, 16, 10, SALAM, lstrlenW(SALAM));
    TextOutW(dc, 330, 10, BISMI, lstrlenW(BISMI));
    TextOutW(dc, 16, 52, SHALOM, lstrlenW(SHALOM));
    TextOutW(dc, 330, 52, LATIN, lstrlenW(LATIN));
    TextOutW(dc, 16, 94, MIXED, lstrlenW(MIXED));
    ExtTextOutW(dc, 16, 130, ETO_RTLREADING, NULL, MIXED, lstrlenW(MIXED), NULL);
    SelectObject(dc, f20);
    RECT r = { 460, 94, 700, 200 };
    FrameRect(dc, &r, GetSysColorBrush(COLOR_HIGHLIGHT));
    InflateRect(&r, -4, -2);
    DrawTextW(dc, PARA, -1, &r, DT_WORDBREAK | DT_RIGHT | DT_RTLREADING);
    SCRIPT_STRING_ANALYSIS ssa = NULL;
    if (!ScriptStringAnalyse(dc, MIXED, lstrlenW(MIXED), 200, -1, SSA_GLYPHS | SSA_FALLBACK, 0, NULL, NULL, NULL, NULL, NULL, &ssa)) {
        ScriptStringOut(ssa, 16, 172, 0, NULL, 4, 12, FALSE);
        ScriptStringFree(&ssa);
    }
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); paint(h, dc); EndPaint(h, &ps); return 0; }
    case WM_TIMER: {
        KillTimer(h, 1);
        gdi_checks(f26); usp_checks(); edit_checks();
        POINT p = { 0, 0 }; ClientToScreen(h, &p);
        say("client at %ld,%ld done", p.x, p.y);
        return 0;
    }
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"gbidi"; wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1); wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    RegisterClassW(&wc);
    f26 = mk(-26, L"Segoe UI"); f20 = mk(-18, L"Segoe UI");
    HWND h = CreateWindowExW(0, L"gbidi", L"Bidi \u05e9\u05dc\u05d5\u05dd \u0633\u0644\u0627\u0645", WS_OVERLAPPEDWINDOW, 120, 80, 740, 360, NULL, NULL, inst, NULL);
    edit = CreateWindowExW(0, L"EDIT", EDTEXT, WS_CHILD | WS_VISIBLE | WS_BORDER, 16, 214, 330, 34, h, (HMENU)1, inst, NULL);
    HWND e2 = CreateWindowExW(WS_EX_RTLREADING | WS_EX_RIGHT, L"EDIT", L"\u0645\u0631\u062d\u0628\u0627 abc, \u0633\u0644\u0627\u0645!", WS_CHILD | WS_VISIBLE | WS_BORDER, 370, 214, 330, 34, h, (HMENU)2, inst, NULL);
    stat = CreateWindowExW(WS_EX_RTLREADING | WS_EX_RIGHT, L"STATIC", L"Label: \u05e9\u05dc\u05d5\u05dd (3)!", WS_CHILD | WS_VISIBLE, 16, 262, 330, 28, h, (HMENU)3, inst, NULL);
    HWND b = CreateWindowExW(0, L"BUTTON", L"\u0645\u0648\u0627\u0641\u0642 OK", WS_CHILD | WS_VISIBLE, 370, 262, 160, 32, h, (HMENU)4, inst, NULL);
    SendMessageW(edit, WM_SETFONT, (WPARAM)f20, TRUE); SendMessageW(e2, WM_SETFONT, (WPARAM)f20, TRUE);
    SendMessageW(stat, WM_SETFONT, (WPARAM)f20, TRUE); SendMessageW(b, WM_SETFONT, (WPARAM)f20, TRUE);
    ShowWindow(h, show);
    SetTimer(h, 1, 300, NULL);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) { DestroyWindow(h); continue; }
        TranslateMessage(&m); DispatchMessageW(&m);
    }
    return 0;
}
