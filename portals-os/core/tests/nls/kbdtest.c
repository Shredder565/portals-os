/* kbdtest.c - a window that logs what the keyboard types; "kbdtest time" prints the clock. */
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
static void say(const char *f, ...) { char b[300]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a); OutputDebugStringA(b); }
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CHAR: case WM_SYSCHAR: say("KBD %s %04X\n", m == WM_CHAR ? "char" : "syschar", (unsigned)w); return 0;
    case WM_DEADCHAR: say("KBD dead %04X\n", (unsigned)w); return 0;
    case WM_KEYDOWN: if (w > 0x12) say("KBD down vk=%02X ctrl=%d alt=%d\n", (unsigned)w, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_MENU) < 0); break;
    case WM_INPUTLANGCHANGE: { char n[16]; GetKeyboardLayoutNameA(n); say("KBD layout %08X %s\n", (unsigned)l, n); break; }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
int main(int c, char **v)
{
    if (c > 1) {
        SYSTEMTIME u, t;
        GetSystemTime(&u); GetLocalTime(&t);
        printf("TIME utc %04d-%02d-%02d %02d:%02d local %02d:%02d\n", u.wYear, u.wMonth, u.wDay, u.wHour, u.wMinute, t.wHour, t.wMinute);
        return 0;
    }
    WNDCLASSW wc = { 0, proc, 0, 0, GetModuleHandleW(NULL), NULL, LoadCursorW(NULL, (LPCWSTR)IDC_ARROW), (HBRUSH)(COLOR_WINDOW + 1), NULL, L"kbdtest" };
    RegisterClassW(&wc);
    HWND h = CreateWindowExW(0, L"kbdtest", L"kbdtest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 400, 200, NULL, NULL, wc.hInstance, NULL);
    SetForegroundWindow(h); SetFocus(h);
    HKL k[8];
    char n[16], user[64];
    DWORD un = sizeof user;
    GetKeyboardLayoutNameA(n); GetUserNameA(user, &un);
    say("KBD ready user %s layouts %d active %s\n", user, GetKeyboardLayoutList(8, k), n);
    INPUT in[2] = { { .type = INPUT_KEYBOARD }, { .type = INPUT_KEYBOARD } };
    in[0].ki.wScan = in[1].ki.wScan = 0x4E2D; in[0].ki.dwFlags = KEYEVENTF_UNICODE; in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof *in);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}
