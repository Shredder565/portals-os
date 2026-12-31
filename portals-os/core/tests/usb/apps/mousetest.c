/* mousetest.c [seconds] - prints the pointer's position and the buttons whenever they change (for tests/usb/mouse-test.py) */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    DWORD end = GetTickCount() + 1000u * (DWORD)(argc > 1 ? atoi(argv[1]) : 600);
    HWND w = CreateWindowA("STATIC", "mousetest", WS_POPUP | WS_VISIBLE, 0, 0, 900, 700, NULL, NULL, NULL, NULL);
    SetForegroundWindow(w);
    SetCursorPos(100, 100);
    POINT o = { -1, -1 };
    int ob = -1;
    printf("mousetest ready\n");
    fflush(stdout);
    while ((int)(end - GetTickCount()) > 0) {
        MSG m;
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
        POINT p;
        GetCursorPos(&p);
        int b = (GetAsyncKeyState(VK_LBUTTON) < 0) | (GetAsyncKeyState(VK_RBUTTON) < 0) << 1 | (GetAsyncKeyState(VK_MBUTTON) < 0) << 2;
        if (p.x != o.x || p.y != o.y || b != ob) { printf("MOUSE %ld,%ld btn=%d\n", p.x, p.y, b); fflush(stdout); o = p; ob = b; }
        Sleep(15);
    }
    return 0;
}
