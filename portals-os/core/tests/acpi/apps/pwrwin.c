/* pwrwin.c - a window that reports WM_POWERBROADCAST and scroll messages
 * (the kernel log shows OutputDebugString). Shows the current power status;
 * tests/acpi/acpi-test.py changes the fake battery and expects the line
 * "pwrwin: PBT_APMPOWERSTATUSCHANGE ...". */
#include <windows.h>
#include <stdio.h>

static char line1[128] = "waiting for WM_POWERBROADCAST", line2[128];
static int count;

static void status(char *buf, int n)
{
    SYSTEM_POWER_STATUS s;
    GetSystemPowerStatus(&s);
    snprintf(buf, n, "AC %u, battery %u%%, flag 0x%02x", s.ACLineStatus, s.BatteryLifePercent, s.BatteryFlag);
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    char b[200];
    switch (m) {
    case WM_POWERBROADCAST:
        count++;
        status(line2, sizeof line2);
    {
        const char *what = w == PBT_APMPOWERSTATUSCHANGE ? "PBT_APMPOWERSTATUSCHANGE" : w == PBT_APMBATTERYLOW ? "PBT_APMBATTERYLOW" : w == PBT_APMSUSPEND ? "PBT_APMSUSPEND" : "other";
        snprintf(line1, sizeof line1, "WM_POWERBROADCAST #%d: %s", count, what);
        snprintf(b, sizeof b, "pwrwin: %s (%s)\n", what, line2);
    }
        OutputDebugStringA(b);
        InvalidateRect(h, NULL, TRUE);
        return TRUE;
    case WM_MOUSEWHEEL: case 0x020E:
        snprintf(b, sizeof b, "pwrwin: %s delta %d\n", m == WM_MOUSEWHEEL ? "WM_MOUSEWHEEL" : "WM_MOUSEHWHEEL", (short)HIWORD(w));
        OutputDebugStringA(b);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        TextOutA(dc, 12, 12, line1, (int)strlen(line1));
        TextOutA(dc, 12, 36, line2, (int)strlen(line2));
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = "pwrwin";
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1); wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassA(&wc);
    status(line2, sizeof line2);
    HWND h = CreateWindowA("pwrwin", "Power", WS_OVERLAPPEDWINDOW, 80, 80, 460, 140, NULL, NULL, inst, NULL);
    ShowWindow(h, show);
    OutputDebugStringA("pwrwin: window up\n");
    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}
