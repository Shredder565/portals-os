/* gclock.c - GUI test: a clock redrawn on WM_TIMER (once a second), with a
 * large font, double-buffered through a memory DC. Reports the first ticks. */
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

static int ticks;

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: SetTimer(h, 1, 1000, NULL); return 0;
    case WM_TIMER:
        ticks++;
        if (ticks <= 3) { printf("GUITEST clock tick %d\n", ticks); fflush(stdout); }
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        HBRUSH bg = CreateSolidBrush(RGB(43, 30, 21));
        FillRect(mem, &rc, bg);
        DeleteObject(bg);
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t t[32];
        wsprintfW(t, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
        HFONT f = CreateFontW(-48, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, 0, FIXED_PITCH, L"Consolas");
        HGDIOBJ of = SelectObject(mem, f);
        SetBkMode(mem, TRANSPARENT);
        SetTextColor(mem, RGB(242, 196, 109));
        DrawTextW(mem, t, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(mem, of);
        DeleteObject(f);
        wchar_t s[32];
        wsprintfW(s, L"tick %d", ticks);
        SetTextColor(mem, RGB(183, 156, 130));
        TextOutW(mem, 8, 8, s, (int)wcslen(s));
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DESTROY: KillTimer(h, 1); printf("GUITEST clock closed after %d ticks\n", ticks); fflush(stdout); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"PortalsClock";
    RegisterClassW(&wc);
    HWND h = CreateWindowW(L"PortalsClock", L"Clock", WS_OVERLAPPEDWINDOW, 700, 80, 360, 200, NULL, NULL, inst, NULL);
    ShowWindow(h, show);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}
