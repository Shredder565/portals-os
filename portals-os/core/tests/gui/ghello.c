/* ghello.c - GUI test: a window that paints text, a filled rectangle and an
 * ellipse. Reports over stdout (the serial log): first paint, moves, sizes,
 * close. Built with: x86_64-w64-mingw32-gcc -O2 -s -mwindows */
#include <windows.h>
#include <stdio.h>

static int paints;

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: printf("GUITEST hello created\n"); fflush(stdout); return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HBRUSH br = CreateSolidBrush(RGB(232, 115, 26));            /* Portals orange */
        RECT box = { 20, 60, 220, 140 };
        FillRect(dc, &box, br);
        DeleteObject(br);
        HPEN pen = CreatePen(PS_SOLID, 3, RGB(59, 39, 23));
        HBRUSH br2 = CreateSolidBrush(RGB(90, 140, 200));
        HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, br2);
        Ellipse(dc, 250, 60, 370, 140);
        SelectObject(dc, op); SelectObject(dc, ob);
        DeleteObject(pen); DeleteObject(br2);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(35, 26, 19));
        TextOutW(dc, 20, 20, L"Hello, Portals!", 15);
        HFONT big = CreateFontW(-28, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, 0, 0, L"Segoe UI");
        HGDIOBJ of = SelectObject(dc, big);
        RECT tr = { 0, 150, rc.right, rc.bottom };
        DrawTextW(dc, L"A Win32 window on Portals Core", -1, &tr, DT_CENTER | DT_TOP | DT_SINGLELINE);
        SelectObject(dc, of);
        DeleteObject(big);
        EndPaint(h, &ps);
        if (!paints++) { printf("GUITEST hello painted client=%ldx%ld\n", rc.right, rc.bottom); fflush(stdout); }
        return 0;
    }
    case WM_MOVE: printf("GUITEST hello moved to %d,%d\n", (short)LOWORD(lp), (short)HIWORD(lp)); fflush(stdout); return 0;
    case WM_SIZE: printf("GUITEST hello size %dx%d type %d\n", LOWORD(lp), HIWORD(lp), (int)wp); fflush(stdout); return 0;
    case WM_CLOSE: printf("GUITEST hello closed\n"); fflush(stdout); DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    WNDCLASSEXW wc = { sizeof wc };
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"PortalsHello";
    if (!RegisterClassExW(&wc)) { printf("GUITEST hello FAIL RegisterClassEx\n"); return 1; }
    RECT r = { 0, 0, 400, 220 };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND h = CreateWindowExW(0, L"PortalsHello", L"Hello", WS_OVERLAPPEDWINDOW, 120, 90, r.right - r.left, r.bottom - r.top,
                             NULL, NULL, inst, NULL);
    if (!h) { printf("GUITEST hello FAIL CreateWindowEx\n"); return 1; }
    ShowWindow(h, show);
    UpdateWindow(h);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    printf("GUITEST hello exit %d\n", (int)m.wParam);
    return (int)m.wParam;
}
