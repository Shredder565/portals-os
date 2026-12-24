/*
 * terminal.exe - the Portals terminal window (a console host, like conhost).
 *
 * It creates a console session in the kernel (win32/conhost), starts a
 * program in it (cmd.exe by default; "terminal.exe prog args" runs that
 * program; "terminal.exe /attach PID" is AllocConsole of a running program)
 * and shows what the session's programs write: a grid of cells in a
 * monospace TrueType face with a scrollback of 2000 lines, the usual VT
 * sequences (colours, cursor movement, erase, title), a line editor with
 * history for what they read, Ctrl+C, selection with the mouse and copy /
 * paste through the clipboard.
 *
 * A thread sleeps in the kernel until the programs write (no polling); the
 * caret does not blink, so an idle terminal costs nothing.
 */
#include "ui.h"

enum { CH_CREATE, CH_CLOSE, CH_READ, CH_INPUT, CH_RESIZE, CH_CTRL, CH_CLIENTS, CH_ATTACH, CH_DETACH, CH_MINE, CH_WINDOW, CH_TITLE, CH_CURSOR, CH_WAITING };
typedef ULONGLONG (WINAPI *conhost_fn)(ULONGLONG, ULONGLONG, ULONGLONG, ULONGLONG, ULONGLONG);
static conhost_fn conhost;
static ULONGLONG session;

#define MAXCOLS 240
#define LINES 2000
typedef struct { WCHAR ch; BYTE fg, bg, attr; } Cell;      /* fg/bg: palette indexes 0..15, 16 = default; attr 1 bold 2 reverse */
static Cell *grid;                                         /* LINES * MAXCOLS, a ring */
static int cols = 100, rows = 30, cx, cy, top, total = 1, view;     /* top: first line of the screen; total lines used; view: lines scrolled back */
static BYTE cur_fg = 16, cur_bg = 16, cur_attr;
static int saved_x, saved_y, cursor_on = 1;
static int cw = 9, chh = 18, pad = 10;
static HWND hMain;
static Canvas cv;
static HFONT font;
static WCHAR title[128] = L"Terminal";
static HANDLE child;
static int child_is_shell, done, wait_key;
static CRITICAL_SECTION cs;
static BYTE pend[65536];
static int npend, posted;
static WCHAR line[512];
static int nline;
static WCHAR hist[32][512];
static int nhist, hpos;
static int sel_on, sel_a, sel_b, selecting;                /* selection: absolute cell offsets (line * MAXCOLS + col) */
static char outline[256];
static int noutline;

static const u32 pal[17] = { 0x1A120C, 0xD9533C, 0x7FA650, 0xE0A030, 0x5B8FB0, 0xB0679A, 0x4FA39A, 0xD8C6B2,
                             0x7A6858, 0xF27A5E, 0xA6CF6E, 0xF7C065, 0x86B8D6, 0xD492BD, 0x7FD0C4, 0xFFFFFF, 0 };
#define DEF_FG 0xF3E6D6
#define DEF_BG 0x1A120C
static Cell *line_at(int n) { return grid + (size_t)(n % LINES) * MAXCOLS; }
static void clear_cells(Cell *c, int n) { for (int i = 0; i < n; i++) { c[i].ch = L' '; c[i].fg = cur_fg; c[i].bg = cur_bg; c[i].attr = 0; } }
static void blank_line(int n) { Cell *c = line_at(n); for (int i = 0; i < MAXCOLS; i++) { c[i].ch = L' '; c[i].fg = 16; c[i].bg = 16; c[i].attr = 0; } }

static void newline(void)
{
    if (noutline) { outline[noutline] = 0; ui_log("[terminal] out: %s\n", outline); noutline = 0; }
    if (cy < rows - 1) { cy++; if (top + cy >= total) { blank_line(top + cy); total = top + cy + 1; } return; }
    top++;
    blank_line(top + rows - 1);
    total = top + rows;
    if (sel_on && sel_a < (top + rows - LINES) * MAXCOLS) sel_on = 0;
}
static void put_char(WCHAR ch)
{
    if (cx >= cols) { cx = 0; newline(); }
    Cell *c = line_at(top + cy) + cx;
    c->ch = ch; c->fg = cur_fg; c->bg = cur_bg; c->attr = cur_attr;
    cx++;
    if (ch < 128 && noutline < 250) outline[noutline++] = (char)ch;
    else if (noutline < 250) outline[noutline++] = '?';
}

/* ---- the VT parser ------------------------------------------------------------- */
static int st, np, params[8], priv, u8left;
static unsigned u8cp;
static char osc[128];
static int nosc;
static void sgr(void)
{
    for (int i = 0; i <= np; i++) {
        int p = params[i];
        if (p == 0) { cur_fg = 16; cur_bg = 16; cur_attr = 0; }
        else if (p == 1) cur_attr |= 1;
        else if (p == 7) cur_attr |= 2;
        else if (p == 22) cur_attr &= ~1;
        else if (p == 27) cur_attr &= ~2;
        else if (p >= 30 && p <= 37) cur_fg = (BYTE)(p - 30);
        else if (p >= 40 && p <= 47) cur_bg = (BYTE)(p - 40);
        else if (p >= 90 && p <= 97) cur_fg = (BYTE)(p - 90 + 8);
        else if (p >= 100 && p <= 107) cur_bg = (BYTE)(p - 100 + 8);
        else if (p == 39) cur_fg = 16;
        else if (p == 49) cur_bg = 16;
        else if ((p == 38 || p == 48) && i + 2 <= np && params[i + 1] == 5) { if (params[i + 2] < 16) { if (p == 38) cur_fg = (BYTE)params[i + 2]; else cur_bg = (BYTE)params[i + 2]; } i += 2; }
    }
}
static void csi(char f)
{
    int a = params[0], b = np >= 1 ? params[1] : 0;
    switch (f) {
    case 'm': sgr(); break;
    case 'H': case 'f': cy = (a ? a : 1) - 1; cx = (b ? b : 1) - 1; break;
    case 'A': cy -= a ? a : 1; break;
    case 'B': cy += a ? a : 1; break;
    case 'C': cx += a ? a : 1; break;
    case 'D': cx -= a ? a : 1; break;
    case 'G': cx = (a ? a : 1) - 1; break;
    case 'd': cy = (a ? a : 1) - 1; break;
    case 'J':
        if (a == 2 || a == 3) { for (int y = 0; y < rows; y++) blank_line(top + y); total = top + rows > total ? top + rows : total; }
        else if (a == 0) { clear_cells(line_at(top + cy) + cx, cols - cx); for (int y = cy + 1; y < rows; y++) if (top + y < total) blank_line(top + y); }
        else if (a == 1) { for (int y = 0; y < cy; y++) blank_line(top + y); clear_cells(line_at(top + cy), cx + 1); }
        break;
    case 'K':
        if (a == 0) clear_cells(line_at(top + cy) + cx, cols - cx);
        else if (a == 1) clear_cells(line_at(top + cy), cx + 1);
        else clear_cells(line_at(top + cy), cols);
        break;
    case 's': saved_x = cx; saved_y = cy; break;
    case 'u': cx = saved_x; cy = saved_y; break;
    case 'h': case 'l': if (priv && a == 25) cursor_on = f == 'h'; break;
    }
    if (cx < 0) cx = 0;
    if (cx > cols - 1) cx = cols - 1;
    if (cy < 0) cy = 0;
    if (cy > rows - 1) cy = rows - 1;
    while (top + cy >= total) { blank_line(total); total++; }
}
static void feed(const BYTE *p, int n)
{
    for (int i = 0; i < n; i++) {
        BYTE c = p[i];
        if (st == 1) {                                     /* after ESC */
            if (c == '[') { st = 2; np = 0; priv = 0; ZeroMemory(params, sizeof params); }
            else if (c == ']') { st = 3; nosc = 0; }
            else if (c == '7') { saved_x = cx; saved_y = cy; st = 0; }
            else if (c == '8') { cx = saved_x; cy = saved_y; st = 0; }
            else st = 0;
            continue;
        }
        if (st == 2) {
            if (c >= '0' && c <= '9') params[np] = params[np] * 10 + (c - '0');
            else if (c == ';') { if (np < 7) np++; }
            else if (c == '?') priv = 1;
            else if (c >= 0x40 && c <= 0x7E) { csi((char)c); st = 0; }
            continue;
        }
        if (st == 3) {                                     /* OSC ... BEL: the title */
            if (c == 7 || c == 0x1B) {
                osc[nosc] = 0;
                if ((osc[0] == '0' || osc[0] == '2') && osc[1] == ';') { MultiByteToWideChar(CP_UTF8, 0, osc + 2, -1, title, 128); SetWindowTextW(hMain, title); }
                st = c == 0x1B ? 4 : 0;
            } else if (nosc < 126) osc[nosc++] = (char)c;
            continue;
        }
        if (st == 4) { st = 0; continue; }                 /* the \ of ESC \ */
        if (u8left) {
            if ((c & 0xC0) == 0x80) { u8cp = (u8cp << 6) | (c & 0x3F); if (!--u8left) { if (u8cp < 0x10000) put_char((WCHAR)u8cp); else put_char(0xFFFD); } continue; }
            u8left = 0;
        }
        if (c == 0x1B) st = 1;
        else if (c == '\n') { cx = 0; newline(); }
        else if (c == '\r') cx = 0;
        else if (c == '\b') { if (cx > 0) cx--; }
        else if (c == '\t') { do put_char(L' '); while (cx % 8 && cx < cols); }
        else if (c == 7) {}
        else if (c < 0x20) {}
        else if (c < 0x80) put_char((WCHAR)c);
        else if ((c & 0xE0) == 0xC0) { u8cp = c & 0x1F; u8left = 1; }
        else if ((c & 0xF0) == 0xE0) { u8cp = c & 0x0F; u8left = 2; }
        else if ((c & 0xF8) == 0xF0) { u8cp = c & 0x07; u8left = 3; }
    }
}
static void out_text(const char *s) { feed((const BYTE *)s, lstrlenA(s)); }

/* ---- drawing ---------------------------------------------------------------------- */
static void geometry(void)
{
    RECT rc;
    GetClientRect(hMain, &rc);
    int nc = (rc.right - 2 * pad - 10) / cw, nr = (rc.bottom - 2 * pad) / chh;
    if (nc < 20) nc = 20;
    if (nc > MAXCOLS) nc = MAXCOLS;
    if (nr < 4) nr = 4;
    if (nr > 100) nr = 100;
    if (nr != rows) {
        /* keep the cursor's line on the screen: the screen is the last nr lines up to the cursor */
        int cur = top + cy;
        int nt = cur - (nr - 1);
        if (nt < 0) nt = 0;
        if (total - nt > nr) nt = total - nr > cur - (nr - 1) ? (cur - (nr - 1) > 0 ? cur - (nr - 1) : 0) : nt;
        top = nt; cy = cur - top;
        while (total < top + cy + 1) { blank_line(total); total++; }
        rows = nr;
    }
    if (cx >= nc) cx = nc - 1;
    cols = nc;
    if (conhost && session) conhost(CH_RESIZE, session, (ULONGLONG)cols, (ULONGLONG)rows, 0);
}
static int first_line(void) { int f = top - view; int lo = total - LINES > 0 ? total - LINES : 0; return f < lo ? lo : f; }
static void draw(void)
{
    RECT rc;
    GetClientRect(hMain, &rc);
    cv_size(&cv, rc.right, rc.bottom);
    cv_fill(&cv, 0, 0, rc.right, rc.bottom, DEF_BG);
    HGDIOBJ of = SelectObject(cv.dc, font);
    int f0 = first_line();
    int a = sel_a < sel_b ? sel_a : sel_b, b = sel_a < sel_b ? sel_b : sel_a;
    WCHAR run[MAXCOLS + 1];
    for (int y = 0; y < rows; y++) {
        int ln = f0 + y;
        if (ln >= total) break;
        Cell *c = line_at(ln);
        int x = 0;
        while (x < cols) {
            int sel = sel_on && ln * MAXCOLS + x >= a && ln * MAXCOLS + x <= b;
            BYTE fg = c[x].fg, bg = c[x].bg, at = c[x].attr;
            int n = 0, ascii = 1;
            while (x + n < cols && c[x + n].fg == fg && c[x + n].bg == bg && c[x + n].attr == at && (sel_on && ln * MAXCOLS + x + n >= a && ln * MAXCOLS + x + n <= b) == sel) {
                run[n] = c[x + n].ch; if (run[n] > 126) ascii = 0; n++;
            }
            u32 f = fg == 16 ? DEF_FG : pal[fg], g = bg == 16 ? DEF_BG : pal[bg];
            if ((at & 1) && fg < 8) f = pal[fg + 8];
            if (at & 2) { u32 t = f; f = g; g = t; }
            if (sel) { g = T.accent; f = T.accent_text; }
            if (g != DEF_BG) cv_fill(&cv, pad + x * cw, pad + y * chh, n * cw, chh, g);
            int blank = 1;
            for (int i = 0; i < n; i++) if (run[i] != L' ') blank = 0;
            if (!blank) {
                SetTextColor(cv.dc, RGB((f >> 16) & 255, (f >> 8) & 255, f & 255));
                if (ascii) TextOutW(cv.dc, pad + x * cw, pad + y * chh, run, n);
                else for (int i = 0; i < n; i++) if (run[i] != L' ') TextOutW(cv.dc, pad + (x + i) * cw, pad + y * chh, run + i, 1);
            }
            x += n;
        }
    }
    SelectObject(cv.dc, of);
    if (cursor_on && !view && !done) cv_fill(&cv, pad + cx * cw, pad + cy * chh + chh - 3, cw, 2, T.accent);
    else if (cursor_on && !view) cv_fill(&cv, pad + cx * cw, pad + cy * chh + chh - 3, cw, 2, 0x7A6858);
    int back = top - (total - LINES > 0 ? total - LINES : 0);
    if (back > 0) {
        int track = rc.bottom - 8, th = track * rows / (back + rows);
        if (th < 24) th = 24;
        cv_round(&cv, (float)(rc.right - 9), (float)(4 + (track - th) * (back - view) / back), 5, (float)th, 2.5f, 0x6B5A4C, 255);
    }
}
static void redraw(void) { InvalidateRect(hMain, NULL, FALSE); }
static ULONGLONG fed_total;                                /* bytes of output processed so far: the kernel answers cursor queries when we are up to date */
static void report_cursor(void) { if (conhost && session) conhost(CH_CURSOR, session, 1, (ULONGLONG)(cx | cy << 16), fed_total); }

/* ---- input ------------------------------------------------------------------------ */
static void send_line(void)
{
    char u[1600];
    line[nline] = 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, line, nline, u, sizeof u - 2, NULL, NULL);
    u[n++] = '\n';
    if (nline && (nhist == 0 || lstrcmpW(hist[(nhist - 1) % 32], line))) { lstrcpyW(hist[nhist % 32], line); nhist++; }
    hpos = nhist;
    nline = 0;
    out_text("\r\n");                                      /* the cursor is on the next line before the program sees its input */
    report_cursor();
    for (int off = 0; off < n; off += 500) conhost(CH_INPUT, session, (ULONGLONG)(u + off), (ULONGLONG)(n - off > 500 ? 500 : n - off), 0);
}
static void erase_input(void)
{
    while (nline > 0) { nline--; if (cx > 0) cx--; else if (cy > 0) { cy--; cx = cols - 1; } Cell *c = line_at(top + cy) + cx; c->ch = L' '; }
}
static void type_char(WCHAR ch)
{
    if (ch == L'\r' || ch == L'\n') { send_line(); return; }
    if (ch == 8) { if (nline > 0) { nline--; if (cx > 0) cx--; else if (cy > 0) { cy--; cx = cols - 1; } Cell *c = line_at(top + cy) + cx; c->ch = L' '; if (noutline) noutline--; } return; }
    if (ch < 32 || nline >= 500) return;
    line[nline++] = ch;
    BYTE f = cur_fg, b = cur_bg, a = cur_attr;
    cur_fg = 16; cur_bg = 16; cur_attr = 0;
    put_char(ch);
    cur_fg = f; cur_bg = b; cur_attr = a;
}
static void paste(void)
{
    if (!OpenClipboard(hMain)) return;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    const WCHAR *t = h ? GlobalLock(h) : NULL;
    int n = 0;
    if (t) { for (; *t; t++, n++) { if (*t == L'\n') continue; type_char(*t); } GlobalUnlock(h); }
    CloseClipboard();
    ui_log("[terminal] pasted %d characters\n", n);
}
static void copy_selection(void)
{
    if (!sel_on) return;
    int a = sel_a < sel_b ? sel_a : sel_b, b = sel_a < sel_b ? sel_b : sel_a;
    int la = a / MAXCOLS, lb = b / MAXCOLS;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, ((SIZE_T)(lb - la + 1) * (MAXCOLS + 2) + 1) * 2);
    WCHAR *o = GlobalLock(h);
    int n = 0;
    for (int l = la; l <= lb; l++) {
        Cell *c = line_at(l);
        int x0 = l == la ? a % MAXCOLS : 0, x1 = l == lb ? b % MAXCOLS : cols - 1;
        if (x1 > cols - 1) x1 = cols - 1;
        int end = x1;
        if (l != lb || x1 == cols - 1) while (end >= x0 && c[end].ch == L' ') end--;       /* no trailing blanks */
        for (int x = x0; x <= end; x++) o[n++] = c[x].ch;
        if (l != lb) { o[n++] = L'\r'; o[n++] = L'\n'; }
    }
    o[n] = 0;
    char u[300];
    WideCharToMultiByte(CP_UTF8, 0, o, -1, u, sizeof u, NULL, NULL);
    u[299] = 0;
    for (char *p = u; *p; p++) if (*p == '\r' || *p == '\n') *p = '|';
    GlobalUnlock(h);
    if (OpenClipboard(hMain)) { EmptyClipboard(); SetClipboardData(CF_UNICODETEXT, h); CloseClipboard(); } else GlobalFree(h);
    ui_log("[terminal] copied %d characters: \"%s\"\n", n, u);
    sel_on = 0;
}
static int cell_at(int mx, int my)
{
    int x = (mx - pad) / cw, y = (my - pad) / chh;
    if (x < 0) x = 0;
    if (x > cols - 1) x = cols - 1;
    if (y < 0) y = 0;
    if (y > rows - 1) y = rows - 1;
    int ln = first_line() + y;
    if (ln >= total) ln = total - 1;
    return ln * MAXCOLS + x;
}

/* ---- the session's threads ------------------------------------------------------------ */
#define WM_OUTPUT (WM_APP + 1)
#define WM_CHILDEXIT (WM_APP + 2)
static DWORD WINAPI reader(void *arg)
{
    (void)arg;
    static BYTE buf[8192];
    for (;;) {
        ULONGLONG n = conhost(CH_READ, session, (ULONGLONG)buf, sizeof buf, 10000);
        if (n == ~0ull) break;
        if (!n) { PostMessageW(hMain, WM_OUTPUT, 1, 0); continue; }      /* woken without bytes: a program waits for input, a title... */
        for (;;) {
            EnterCriticalSection(&cs);
            int room = (int)sizeof pend - npend, take = (int)n < room ? (int)n : room;
            CopyMemory(pend + npend, buf, (SIZE_T)take);
            npend += take;
            int post = !posted;
            posted = 1;
            LeaveCriticalSection(&cs);
            if (post) PostMessageW(hMain, WM_OUTPUT, 0, 0);
            if (take == (int)n) break;
            MoveMemory(buf, buf + take, (SIZE_T)(n - (ULONGLONG)take));
            n -= (ULONGLONG)take;
            Sleep(5);                                      /* the window is behind: let it draw */
        }
    }
    return 0;
}
static DWORD WINAPI waiter(void *arg)
{
    (void)arg;
    DWORD code = 0;
    WaitForSingleObject(child, INFINITE);
    GetExitCodeProcess(child, &code);
    PostMessageW(hMain, WM_CHILDEXIT, code, 0);
    return 0;
}

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: if (hMain && w != SIZE_MINIMIZED) { geometry(); redraw(); } return 0;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); draw(); cv_show(&cv, dc, 0, 0); EndPaint(h, &ps); return 0; }
    case WM_OUTPUT: {
        static BYTE tmp[65536];
        EnterCriticalSection(&cs);
        int n = npend;
        CopyMemory(tmp, pend, (SIZE_T)n);
        npend = 0; posted = 0;
        LeaveCriticalSection(&cs);
        if (n) { feed(tmp, n); fed_total += (ULONGLONG)n; view = 0; report_cursor(); redraw(); }
        WCHAR t[128];
        if (conhost(CH_TITLE, 2, (ULONGLONG)t, 128, session) && t[0] && lstrcmpW(t, title)) { lstrcpyW(title, t); SetWindowTextW(h, title); }
        return 0;
    }
    case WM_CHILDEXIT:
        if (child_is_shell) { DestroyWindow(h); return 0; }
        {
            char t[100];
            wsprintfA(t, "\r\n\x1b[90m[the program ended with code %d - press a key to close this window]\x1b[0m", (int)w);
            out_text(t);
            ui_log("[terminal] program ended with code %d\n", (int)w);
            done = 1; wait_key = 1;
            redraw();
        }
        return 0;
    case WM_CHAR:
        if (wait_key) { DestroyWindow(h); return 0; }
        if (w == 3) {                                      /* Ctrl+C: copy a selection, else end the program in front */
            if (sel_on) { copy_selection(); redraw(); return 0; }
            out_text("^C\r\n");
            nline = 0;
            ULONGLONG ended = conhost(CH_CTRL, session, (ULONGLONG)(child_is_shell ? 1 << 8 : 0), 0, 0);
            ui_log("[terminal] Ctrl+C: %d program ended\n", (int)ended);
            redraw();
            return 0;
        }
        if (w == 22) { paste(); view = 0; redraw(); return 0; }                 /* Ctrl+V */
        if (w == 1) { sel_on = 1; sel_a = first_line() * MAXCOLS; sel_b = (top + cy) * MAXCOLS + cx; redraw(); return 0; }   /* Ctrl+A: what is on the screen */
        if (sel_on && w == L'\r') { copy_selection(); redraw(); return 0; }     /* Enter copies a selection, like conhost */
        sel_on = 0;
        view = 0;
        type_char((WCHAR)w);
        redraw();
        return 0;
    case WM_KEYDOWN:
        if (wait_key && w != VK_SHIFT && w != VK_CONTROL && w != VK_MENU) { DestroyWindow(h); return 0; }
        if (w == VK_UP || w == VK_DOWN) {
            int lo = nhist > 32 ? nhist - 32 : 0;
            if (w == VK_UP && hpos > lo) hpos--; else if (w == VK_DOWN && hpos < nhist) hpos++; else return 0;
            erase_input();
            if (hpos < nhist) for (const WCHAR *p = hist[hpos % 32]; *p; p++) type_char(*p);
            redraw();
        }
        else if (w == VK_PRIOR || w == VK_NEXT) {
            int back = top - (total - LINES > 0 ? total - LINES : 0);
            view += w == VK_PRIOR ? rows - 1 : -(rows - 1);
            if (view > back) view = back;
            if (view < 0) view = 0;
            redraw();
        }
        else if (w == VK_INSERT && (GetKeyState(VK_SHIFT) & 0x8000)) { paste(); redraw(); }
        else if (w == VK_ESCAPE) { if (sel_on) sel_on = 0; else erase_input(); redraw(); }
        return 0;
    case WM_MOUSEWHEEL: {
        int back = top - (total - LINES > 0 ? total - LINES : 0);
        view += (short)HIWORD(w) / 120 * 3;
        if (view > back) view = back;
        if (view < 0) view = 0;
        redraw();
        return 0;
    }
    case WM_LBUTTONDOWN: SetCapture(h); selecting = 1; sel_on = 0; sel_a = sel_b = cell_at((short)LOWORD(l), (short)HIWORD(l)); redraw(); return 0;
    case WM_MOUSEMOVE:
        if (selecting) { int c = cell_at((short)LOWORD(l), (short)HIWORD(l)); if (c != sel_b || !sel_on) { sel_b = c; sel_on = sel_a != sel_b; redraw(); } }
        return 0;
    case WM_LBUTTONUP: if (selecting) { selecting = 0; ReleaseCapture(); if (sel_on) ui_log("[terminal] selection %d cells\n", (sel_a < sel_b ? sel_b - sel_a : sel_a - sel_b) + 1); } return 0;
    case WM_RBUTTONUP: if (sel_on) copy_selection(); else paste(); redraw(); return 0;
    case WM_SETTINGCHANGE: theme_load(); redraw(); return 0;
    case WM_GETMINMAXINFO: ((MINMAXINFO *)l)->ptMinTrackSize.x = 360; ((MINMAXINFO *)l)->ptMinTrackSize.y = 200; return 0;
    case WM_CLOSE:
        if (conhost && session) { for (int i = 0; i < 8 && conhost(CH_CTRL, session, 0, 0, 0); i++) Sleep(30); }      /* the window closes: its programs end */
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: if (conhost && session) conhost(CH_CLOSE, session, 0, 0, 0); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show)
{
    (void)prev; (void)show;
    theme_load();
    conhost = (conhost_fn)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "PortalsConhost");
    grid = VirtualAlloc(NULL, (SIZE_T)LINES * MAXCOLS * sizeof(Cell), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!conhost || !grid) { MessageBoxW(NULL, L"This system has no console sessions (win32/conhost).", L"Terminal", MB_OK | MB_ICONERROR); return 1; }
    blank_line(0);
    InitializeCriticalSection(&cs);
    font = ui_mono(15);
    {
        HDC dc = GetDC(NULL);
        HGDIOBJ o = SelectObject(dc, font);
        TEXTMETRICW tm;
        SIZE s;
        GetTextMetricsW(dc, &tm);
        GetTextExtentPoint32W(dc, L"M", 1, &s);
        cw = s.cx > 0 ? s.cx : 9; chh = tm.tmHeight > 0 ? tm.tmHeight + 1 : 18;
        SelectObject(dc, o);
        ReleaseDC(NULL, dc);
    }
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = MainProc; wc.hInstance = inst; wc.lpszClassName = L"PortalsConsole";
    wc.hCursor = LoadCursorW(NULL, IDC_IBEAM);
    RegisterClassW(&wc);
    RECT wr = { 0, 0, cols * cw + 2 * pad + 10, rows * chh + 2 * pad };
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
    cv_size(&cv, 8, 8);
    HWND w = CreateWindowExW(0, L"PortalsConsole", title, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, inst, NULL);
    hMain = w;
    geometry();
    session = conhost(CH_CREATE, (ULONGLONG)cols, (ULONGLONG)rows, 0, 0);
    if (!session) { MessageBoxW(NULL, L"A console session could not be created.", L"Terminal", MB_OK | MB_ICONERROR); return 1; }
    conhost(CH_WINDOW, session, 1, (ULONGLONG)(ULONG_PTR)w, 0);

    /* what runs in it */
    WCHAR cmd[600];
    const char *a = cmdl ? cmdl : "";
    while (*a == ' ') a++;
    if (!lstrcmpiA(a, "") ) { lstrcpyW(cmd, L"cmd.exe"); child_is_shell = 1; }
    else MultiByteToWideChar(CP_UTF8, 0, a, -1, cmd, 600);
    if ((a[0] == '/') && (a[1] | 32) == 'a' && (a[2] | 32) == 't' && (a[3] | 32) == 't' && a[7] == ' ') {
        DWORD pid = 0;
        for (const char *d = a + 8; *d >= '0' && *d <= '9'; d++) pid = pid * 10 + (DWORD)(*d - '0');
        conhost(CH_ATTACH, session, (ULONGLONG)pid, 0, 0);
        child = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        ui_log("[terminal] attached to process %u\n", (unsigned)pid);
    } else {
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        ZeroMemory(&si, sizeof si);
        si.cb = sizeof si;
        if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { child = pi.hProcess; CloseHandle(pi.hThread); }
        else {
            char t[700], u[600];
            WideCharToMultiByte(CP_UTF8, 0, cmd, -1, u, sizeof u, NULL, NULL);
            wsprintfA(t, "\x1b[91mCould not start %s (error %u).\x1b[0m\r\n", u, (unsigned)GetLastError());
            out_text(t);
            done = 1; wait_key = 1;
        }
        const WCHAR *b = cmd;
        if (!child_is_shell) { WCHAR tt[128]; ui_app_title(*b == L'"' ? b + 1 : b, tt, 100); for (WCHAR *q = tt; *q; q++) if (*q == L' ' || *q == L'"') { *q = 0; break; } wsprintfW(title, L"%s - Terminal", tt); SetWindowTextW(w, title); }
    }
    CloseHandle(CreateThread(NULL, 0, reader, NULL, 0, NULL));
    if (child) CloseHandle(CreateThread(NULL, 0, waiter, NULL, 0, NULL));
    ShowWindow(w, SW_SHOW);
    RECT r;
    POINT o = { 0, 0 };
    GetWindowRect(w, &r);
    ClientToScreen(w, &o);
    ui_log("[terminal] window %p at %d,%d size %dx%d, %dx%d cells of %dx%d, text at %d,%d\n", w, (int)r.left, (int)r.top, (int)(r.right - r.left), (int)(r.bottom - r.top),
           cols, rows, cw, chh, (int)(o.x + pad), (int)(o.y + pad));
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
