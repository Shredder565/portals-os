/* gpaint.c - GUI test: a 32-bit DIB section the program writes pixel by
 * pixel (a gradient), shown with BitBlt; dragging the mouse paints into it;
 * the wheel changes the brush size. Reports strokes and a pixel read back. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#define W 320
#define H 240
static HDC mem;
static HBITMAP dib;
static DWORD *px;
static int strokes, radius = 4, lastx, lasty;

static void dot(int x, int y)
{
    for (int dy = -radius; dy <= radius; dy++)
        for (int dx = -radius; dx <= radius; dx++)
            if (dx * dx + dy * dy <= radius * radius && x + dx >= 0 && y + dy >= 0 && x + dx < W && y + dy < H)
                px[(y + dy) * W + x + dx] = 0x00231A13;
}

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB } };
        HDC dc = GetDC(h);
        dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
        mem = CreateCompatibleDC(dc);
        ReleaseDC(h, dc);
        if (!dib || !px) { printf("GUITEST paint FAIL CreateDIBSection\n"); return -1; }
        SelectObject(mem, dib);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                px[y * W + x] = ((255 - y) << 16) | ((x * 200 / W + 40) << 8) | (y * 255 / H);
        printf("GUITEST paint dib ok\n"); fflush(stdout);
        return 0;
    }
    case WM_LBUTTONDOWN: SetCapture(h); lastx = (short)LOWORD(lp); lasty = (short)HIWORD(lp); /* fall through */
    case WM_MOUSEMOVE:
        if ((wp & MK_LBUTTON) || msg == WM_LBUTTONDOWN) {
            int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
            int n = abs(x - lastx) > abs(y - lasty) ? abs(x - lastx) : abs(y - lasty);
            for (int i = 0; i <= n; i++) dot(lastx + (x - lastx) * i / (n ? n : 1), lasty + (y - lasty) * i / (n ? n : 1));
            RECT r = { min(x, lastx) - radius - 1, min(y, lasty) - radius - 1, max(x, lastx) + radius + 2, max(y, lasty) + radius + 2 };
            InvalidateRect(h, &r, FALSE);
            lastx = x; lasty = y;
        }
        return 0;
    case WM_LBUTTONUP: {
        ReleaseCapture();
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        COLORREF c = GetPixel(mem, x, y);
        printf("GUITEST paint stroke %d end %d,%d pixel=%06lx\n", ++strokes, x, y, (unsigned long)c); fflush(stdout);
        return 0;
    }
    case WM_MOUSEWHEEL:
        radius += GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1 : -1;
        if (radius < 1) radius = 1;
        printf("GUITEST paint radius %d\n", radius); fflush(stdout);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        BitBlt(dc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DESTROY: DeleteDC(mem); DeleteObject(dib); printf("GUITEST paint closed\n"); fflush(stdout); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_CROSS);
    wc.lpszClassName = L"PortalsPaint";
    RegisterClassW(&wc);
    RECT r = { 0, 0, W, H };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND h = CreateWindowW(L"PortalsPaint", L"Paint (DIB section)", WS_OVERLAPPEDWINDOW, 300, 200, r.right - r.left, r.bottom - r.top,
                           NULL, NULL, inst, NULL);
    if (!h) return 1;
    ShowWindow(h, show);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}
