/* winclip.c - drawing on a window leaves the windows above it alone (WS_CLIPCHILDREN, WS_CLIPSIBLINGS), also
 * after SetParent, and the default palette is an object that can be deleted: what toolkits like Tk rely on. */
#include <windows.h>
#include "t.h"

#define RED RGB(200, 0, 0)
#define GREEN RGB(0, 160, 0)
#define BLUE RGB(0, 0, 220)
static void fill(HWND w, int l, int t, int r, int b, COLORREF c)
{
    HDC dc = GetDC(w);
    RECT rc = { l, t, r, b };
    HBRUSH br = CreateSolidBrush(c);
    FillRect(dc, &rc, br);
    DeleteObject(br);
    ReleaseDC(w, dc);
}
static COLORREF at(HWND w, int x, int y) { HDC dc = GetDC(w); COLORREF c = GetPixel(dc, x, y); ReleaseDC(w, dc); return c; }

int main(void)
{
    WNDCLASSW wc = { .lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"winclip" };
    CHECK(RegisterClassW(&wc));
    HWND top = CreateWindowExW(0, L"winclip", L"winclip", WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN, 40, 40, 300, 200, NULL, NULL, wc.hInstance, NULL);
    HWND a = CreateWindowExW(0, L"winclip", L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 50, 50, 100, 60, top, NULL, wc.hInstance, NULL);
    HWND b = CreateWindowExW(0, L"winclip", L"", WS_POPUP, 0, 0, 40, 40, NULL, NULL, wc.hInstance, NULL);
    CHECK(top && a && b);
    fill(a, 0, 0, 100, 60, RED);
    fill(top, 0, 0, 300, 200, BLUE);                       /* the parent draws all over: not on its child */
    CHECK(at(top, 10, 10) == BLUE && at(top, 60, 60) == RED && at(a, 99, 59) == RED && at(top, 150, 110) == BLUE);

    /* the same with a bitmap, a line and text */
    HDC dc = GetDC(top), m = CreateCompatibleDC(dc);
    HBITMAP bm = CreateCompatibleBitmap(dc, 300, 200), old = SelectObject(m, bm);
    PatBlt(m, 0, 0, 300, 200, WHITENESS);
    CHECK(BitBlt(dc, 0, 0, 300, 200, m, 0, 0, SRCCOPY));
    MoveToEx(dc, 0, 70, NULL); LineTo(dc, 299, 70);
    SetBkColor(dc, GREEN);
    RECT all = { 0, 0, 300, 200 };
    ExtTextOutW(dc, 60, 60, 0, &all, L"MMMMMMMMMMMMMMM", 15, NULL);
    CHECK(GetPixel(dc, 10, 10) == RGB(255, 255, 255) && GetPixel(dc, 70, 70) == RED && GetPixel(dc, 10, 70) == 0);
    SelectObject(m, old); DeleteObject(bm); DeleteDC(m); ReleaseDC(top, dc);

    /* a top-level window becomes a child, over its sibling */
    SetWindowLongPtrW(b, GWL_STYLE, WS_CHILD | WS_CLIPSIBLINGS);
    CHECK(SetParent(b, top) != NULL && GetParent(b) == top);
    CHECK(SetWindowPos(b, HWND_TOP, 130, 90, 40, 40, SWP_SHOWWINDOW | SWP_NOACTIVATE));
    CHECK(IsWindowVisible(b));
    fill(b, 0, 0, 40, 40, GREEN);
    fill(a, 0, 0, 100, 60, RED);                           /* the lower sibling keeps out of the upper one */
    CHECK(at(top, 140, 100) == GREEN && at(top, 120, 80) == RED);
    CHECK(SetWindowPos(b, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE));
    fill(a, 0, 0, 100, 60, RED);
    fill(b, 0, 0, 40, 40, GREEN);
    CHECK(at(top, 140, 100) == RED && at(top, 160, 120) == GREEN);

    HPALETTE p = CreateHalftonePalette(NULL);
    HDC s = GetDC(NULL);
    CHECK(GetStockObject(DEFAULT_PALETTE) && SelectPalette(s, GetStockObject(DEFAULT_PALETTE), FALSE));
    CHECK(DeleteObject(GetStockObject(DEFAULT_PALETTE)));  /* a stock object: nothing happens, no error */
    if (p) DeleteObject(p);
    ReleaseDC(NULL, s);
    CHECK(DestroyWindow(top) && !IsWindow(a) && !IsWindow(b));
    DONE("winclip");
}
