/* gtext.c - GUI test: TrueType text. Faces by name (substitutes), sizes,
 * bold/italic (real and synthetic), underline/strike-out, Unicode beyond
 * ASCII (Latin-1, the check mark, CJK from the fallback face, a surrogate
 * pair), DrawText word wrap, GetTextMetrics / GetTextExtentPoint32 /
 * GetCharWidth32 / GetTextFace / EnumFontFamiliesEx / GetKerningPairs /
 * AddFontResourceEx. Reports over stdout ("GUITEST text ..."). */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define say(...) do { printf("GUITEST text " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static HFONT mk(int h, int weight, int italic, const wchar_t *face)
{
    return CreateFontW(h, 0, 0, 0, weight, italic, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
}

static char *u8(const wchar_t *w) { static char b[512]; WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof b, NULL, NULL); return b; }

static char families[1024];
static int CALLBACK fam_cb(const LOGFONTW *lf, const TEXTMETRICW *tm, DWORD type, LPARAM lp)
{
    (void)tm; (void)lp;
    if (strlen(families) < 900) {
        if (families[0]) strcat(families, ",");
        strcat(families, u8(lf->lfFaceName));
        if (type != TRUETYPE_FONTTYPE) strcat(families, "(?)");
    }
    return 1;
}

static const wchar_t *SAMPLE = L"Gr\u00fc\u00dfe \u2713 \u65e5\u672c \U0001D670 \u00e9\u00e8\u00ea";

static void report(HWND h)
{
    HDC dc = GetDC(h);
    struct { const wchar_t *face; int ht, w; } q[] = { { L"Segoe UI", -12, 400 }, { L"Arial", -16, 700 }, { L"Consolas", -14, 400 },
                                                       { L"MS Shell Dlg", 0, 400 }, { L"Times New Roman", 20, 400 } };
    for (int i = 0; i < 5; i++) {
        HFONT f = mk(q[i].ht, q[i].w, 0, q[i].face);
        HGDIOBJ o = SelectObject(dc, f);
        TEXTMETRICW tm; wchar_t face[64]; SIZE sz;
        GetTextMetricsW(dc, &tm);
        GetTextFaceW(dc, 64, face);
        GetTextExtentPoint32W(dc, L"Hello", 5, &sz);
        char fa[64], fb[64];
        strcpy(fa, u8(q[i].face)); strcpy(fb, u8(face));
        say("face [%s] %d -> [%s] height=%ld ascent=%ld descent=%ld avg=%ld weight=%ld truetype=%d hello=%ldx%ld",
            fa, q[i].ht, fb, tm.tmHeight, tm.tmAscent, tm.tmDescent, tm.tmAveCharWidth, tm.tmWeight,
            (tm.tmPitchAndFamily & TMPF_TRUETYPE) != 0, sz.cx, sz.cy);
        SelectObject(dc, o);
        DeleteObject(f);
    }
    HFONT f = mk(-16, 400, 0, L"Segoe UI");
    HGDIOBJ o = SelectObject(dc, f);
    SIZE a, b, c;
    GetTextExtentPoint32W(dc, SAMPLE, lstrlenW(SAMPLE), &a);
    GetTextExtentPoint32W(dc, L"\U0001D670", 2, &b);                 /* one code point, two UTF-16 units */
    GetTextExtentPoint32W(dc, L"\u65e5", 1, &c);
    int cw[3];
    GetCharWidth32W(dc, 'W', 'W', &cw[0]);
    GetCharWidth32W(dc, 0xFC, 0xFC, &cw[1]);
    GetCharWidth32W(dc, 0x65E5, 0x65E5, &cw[2]);
    say("unicode extent=%ld surrogate_pair=%ld cjk=%ld widths W=%d u-umlaut=%d cjk=%d", a.cx, b.cx, c.cx, cw[0], cw[1], cw[2]);
    int fit = 0, dx[64];
    GetTextExtentExPointW(dc, SAMPLE, lstrlenW(SAMPLE), a.cx / 2, &fit, dx, &a);
    say("extentex fit=%d of %d (half width)", fit, lstrlenW(SAMPLE));
    DWORD kp = GetKerningPairs(dc, 0, NULL);
    KERNINGPAIR pairs[2048];
    DWORD got = GetKerningPairs(dc, kp < 2048 ? kp : 2048, pairs);
    int av = 0;
    for (DWORD i = 0; i < got; i++) if (pairs[i].wFirst == 'A' && pairs[i].wSecond == 'V') av = pairs[i].iKernAmount;
    say("kerning pairs=%lu got=%lu AV=%d", kp, got, av);
    SelectObject(dc, o);
    DeleteObject(f);
    LOGFONTW lf; memset(&lf, 0, sizeof lf); lf.lfCharSet = DEFAULT_CHARSET;
    EnumFontFamiliesExW(dc, &lf, (FONTENUMPROCW)fam_cb, 0, 0);
    say("families %s", families);
    ReleaseDC(h, dc);
    int added = AddFontResourceExW(L"C:\\PORTALS\\FONTS\\DejaVuSansMono.ttf", FR_PRIVATE, NULL);
    say("AddFontResourceEx=%d", added);
    HKEY k;
    wchar_t v[64]; DWORD vl = sizeof v, type = 0;
    v[0] = 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes", 0, KEY_READ, &k) == 0) {
        RegQueryValueExW(k, L"Segoe UI", NULL, &type, (BYTE *)v, &vl);
        RegCloseKey(k);
    }
    say("FontSubstitutes Segoe UI=[%s]", u8(v));
}

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r; GetClientRect(h, &r);
        FillRect(dc, &r, (HBRUSH)GetStockObject(WHITE_BRUSH));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(0x23, 0x1A, 0x13));
        struct { const wchar_t *face; int ht, w, it; const wchar_t *text; } rows[] = {
            { L"Segoe UI", -12, 400, 0, L"Segoe UI 9 pt: The quick brown fox jumps over the lazy dog. 0123456789" },
            { L"Segoe UI", -12, 700, 0, L"Segoe UI 9 pt bold: Sphinx of black quartz, judge my vow!" },
            { L"Arial", -16, 400, 1, L"Arial 12 pt italic (synthetic): Grumpy wizards make toxic brew" },
            { L"Consolas", -14, 400, 0, L"Consolas: for (int i = 0; i < n; i++) { x[i] = 0x2A; }" },
            { L"Segoe UI", -22, 400, 0, NULL },
            { L"Segoe UI", -40, 700, 0, L"Portals \u2713" },
        };
        int y = 10;
        for (int i = 0; i < 6; i++) {
            HFONT f = mk(rows[i].ht, rows[i].w, rows[i].it, rows[i].face);
            HGDIOBJ o = SelectObject(dc, f);
            const wchar_t *t = rows[i].text ? rows[i].text : SAMPLE;
            TextOutW(dc, 12, y, t, lstrlenW(t));
            TEXTMETRICW tm; GetTextMetricsW(dc, &tm);
            if (i == 4) { POINT p = { 12, y + tm.tmAscent }; ClientToScreen(h, &p); say("sample baseline at %ld,%ld height %ld", p.x, p.y, tm.tmHeight); }
            y += tm.tmHeight + 6;
            SelectObject(dc, o);
            DeleteObject(f);
        }
        HFONT f = CreateFontW(-14, 0, 0, 0, 400, 0, 1, 0, 0, 0, 0, 0, 0, L"Segoe UI");
        HGDIOBJ o = SelectObject(dc, f);
        SetTextColor(dc, RGB(0xB8, 0x5A, 0x12));
        TextOutW(dc, 12, y, L"underlined", 10);
        DeleteObject(SelectObject(dc, o));
        f = CreateFontW(-14, 0, 0, 0, 400, 0, 0, 1, 0, 0, 0, 0, 0, L"Segoe UI");
        o = SelectObject(dc, f);
        TextOutW(dc, 120, y, L"struck out", 10);
        DeleteObject(SelectObject(dc, o));
        y += 26;
        f = mk(-13, 400, 0, L"Segoe UI");
        o = SelectObject(dc, f);
        SetTextColor(dc, RGB(0x23, 0x1A, 0x13));
        RECT wr = { 12, y, 300, y + 120 };
        DrawTextW(dc, L"DrawText wraps this paragraph at word boundaries: na\u00efve caf\u00e9 r\u00e9sum\u00e9, "
                      L"\u0394\u03b5\u03bb\u03c4\u03b1, \u041f\u0440\u0438\u0432\u0435\u0442, \u65e5\u672c\u8a9e, &Alt key underlined.",
                  -1, &wr, DT_WORDBREAK);
        RECT dr = { 320, y, 600, y + 120 };
        FillRect(dc, &dr, (HBRUSH)(COLOR_BTNFACE + 1));
        SetTextColor(dc, RGB(0xFF, 0xFF, 0xFF));
        RECT dk = { 320, y, 600, y + 40 };
        HBRUSH dark = CreateSolidBrush(RGB(0x33, 0x23, 0x1A));
        FillRect(dc, &dk, dark);
        DeleteObject(dark);
        DrawTextW(dc, L"Light text on the dark theme", -1, &dk, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SetTextColor(dc, RGB(0x23, 0x1A, 0x13));
        RECT ce = { 320, y + 40, 600, y + 120 };
        DrawTextW(dc, L"Centred, ending with an ellipsis because it is far too long for its box", -1, &ce, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        DeleteObject(SelectObject(dc, o));
        EndPaint(h, &ps);
        static int once;
        if (!once) { once = 1; say("painted"); }
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        say("closed");
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd; (void)show;
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"PortalsTextTest";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    HWND h = CreateWindowExW(0, L"PortalsTextTest", L"Text and fonts \u2013 Gr\u00fc\u00dfe \u2713", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             40, 40, 640, 520, NULL, NULL, inst, NULL);
    report(h);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0)) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}
