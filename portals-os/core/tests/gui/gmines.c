/* gmines.c - GUI test: a Minesweeper-like game (9x9, 10 mines at fixed
 * places so the test can play it): left click opens (flood fill), right click
 * flags; everything painted with GDI (raised cells, numbers, mines). */
#include <windows.h>
#include <stdio.h>

#define N 9
#define CELL 28
static int mine[N][N], open_[N][N], flag[N][N], opened, over;
static const int mines[10][2] = { {0,8},{1,3},{2,6},{3,1},{4,7},{5,4},{6,0},{7,5},{8,2},{8,8} };

static int count(int x, int y)
{
    int c = 0;
    for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
        int a = x + dx, b = y + dy;
        if (a >= 0 && b >= 0 && a < N && b < N && mine[b][a]) c++;
    }
    return c;
}

static void reveal(int x, int y)
{
    if (x < 0 || y < 0 || x >= N || y >= N || open_[y][x] || flag[y][x]) return;
    open_[y][x] = 1; opened++;
    if (!mine[y][x] && !count(x, y))
        for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) reveal(x + dx, y + dy);
}

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: {
        int x = (short)LOWORD(lp) / CELL, y = (short)HIWORD(lp) / CELL;
        if (x >= N || y >= N || over) return 0;
        if (msg == WM_RBUTTONDOWN) { if (!open_[y][x]) flag[y][x] = !flag[y][x]; printf("GUITEST mines flag %d,%d=%d\n", x, y, flag[y][x]); }
        else {
            reveal(x, y);
            if (mine[y][x]) { over = 1; printf("GUITEST mines boom at %d,%d\n", x, y); }
            else printf("GUITEST mines open %d,%d opened=%d\n", x, y, opened);
            if (opened == N * N - 10) { over = 1; printf("GUITEST mines won\n"); }
        }
        fflush(stdout);
        InvalidateRect(h, NULL, FALSE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        static const COLORREF numc[9] = { 0, RGB(40,90,200), RGB(40,140,60), RGB(200,50,40), RGB(30,30,130), RGB(130,30,30), RGB(30,130,130), RGB(0,0,0), RGB(110,110,110) };
        HBRUSH up = CreateSolidBrush(RGB(214, 196, 170)), down = CreateSolidBrush(RGB(246, 241, 236)), red = CreateSolidBrush(RGB(196, 43, 28));
        HPEN light = CreatePen(PS_SOLID, 1, RGB(250, 245, 238)), dark = CreatePen(PS_SOLID, 1, RGB(150, 128, 104));
        SetBkMode(dc, TRANSPARENT);
        for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) {
            RECT r = { x * CELL, y * CELL, x * CELL + CELL, y * CELL + CELL };
            if (!open_[y][x]) {
                FillRect(dc, &r, up);
                SelectObject(dc, light); MoveToEx(dc, r.left, r.bottom - 1, NULL); LineTo(dc, r.left, r.top); LineTo(dc, r.right - 1, r.top);
                SelectObject(dc, dark); LineTo(dc, r.right - 1, r.bottom - 1); LineTo(dc, r.left, r.bottom - 1);
                if (flag[y][x]) {
                    POINT tri[3] = { { r.left + 9, r.top + 6 }, { r.left + 20, r.top + 11 }, { r.left + 9, r.top + 16 } };
                    SelectObject(dc, GetStockObject(NULL_PEN)); SelectObject(dc, red);
                    Polygon(dc, tri, 3);
                    SelectObject(dc, dark); MoveToEx(dc, r.left + 9, r.top + 6, NULL); LineTo(dc, r.left + 9, r.top + 22);
                }
            } else {
                FillRect(dc, &r, mine[y][x] ? red : down);
                FrameRect(dc, &r, (HBRUSH)GetStockObject(LTGRAY_BRUSH));
                if (mine[y][x]) { SelectObject(dc, GetStockObject(BLACK_BRUSH)); Ellipse(dc, r.left + 7, r.top + 7, r.right - 7, r.bottom - 7); }
                else if (count(x, y)) {
                    wchar_t t[2] = { (wchar_t)('0' + count(x, y)), 0 };
                    SetTextColor(dc, numc[count(x, y)]);
                    DrawTextW(dc, t, 1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }
            }
        }
        DeleteObject(up); DeleteObject(down); DeleteObject(red); DeleteObject(light); DeleteObject(dark);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    for (int i = 0; i < 10; i++) mine[mines[i][1]][mines[i][0]] = 1;
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_HAND);
    wc.lpszClassName = L"PortalsMines";
    RegisterClassW(&wc);
    RECT r = { 0, 0, N * CELL, N * CELL };
    AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    HWND h = CreateWindowW(L"PortalsMines", L"Mines", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                           860, 360, r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    ShowWindow(h, show);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}
