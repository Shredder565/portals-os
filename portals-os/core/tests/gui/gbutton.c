/* gbutton.c - GUI test: an edit box, a button, a check box and a label.
 * Clicking the button sets the label to "Hello, <text>!"; reports over stdout. */
#include <windows.h>
#include <stdio.h>

#define ID_EDIT 101
#define ID_BUTTON 102
#define ID_LABEL 103
#define ID_CHECK 104

static HWND edit, label, check;

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        HFONT f = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        CreateWindowExW(0, L"STATIC", L"Your name:", WS_CHILD | WS_VISIBLE, 20, 24, 100, 20, h, NULL, NULL, NULL);
        edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                               120, 18, 220, 30, h, (HMENU)ID_EDIT, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", L"Say hello", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                        350, 18, 110, 30, h, (HMENU)ID_BUTTON, NULL, NULL);
        check = CreateWindowExW(0, L"BUTTON", L"Shout", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                120, 60, 120, 24, h, (HMENU)ID_CHECK, NULL, NULL);
        label = CreateWindowExW(0, L"STATIC", L"(nothing yet)", WS_CHILD | WS_VISIBLE, 20, 100, 440, 24, h, (HMENU)ID_LABEL, NULL, NULL);
        SendMessageW(edit, WM_SETFONT, (WPARAM)f, 0);
        SetFocus(edit);
        printf("GUITEST button created\n"); fflush(stdout);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == ID_BUTTON && HIWORD(wp) == BN_CLICKED) {
            char name[64], text[128];
            GetWindowTextA(edit, name, sizeof name);
            int shout = SendMessageW(check, BM_GETCHECK, 0, 0) == BST_CHECKED;
            snprintf(text, sizeof text, shout ? "HELLO, %s!" : "Hello, %s!", name);
            SetWindowTextA(label, text);
            char back[128];
            GetWindowTextA(label, back, sizeof back);
            printf("GUITEST button clicked label=[%s]\n", back); fflush(stdout);
        } else if (LOWORD(wp) == ID_CHECK) {
            printf("GUITEST button check=%d\n", (int)SendMessageW(check, BM_GETCHECK, 0, 0)); fflush(stdout);
        } else if (LOWORD(wp) == ID_EDIT && HIWORD(wp) == EN_CHANGE) {
            char name[64];
            GetWindowTextA(edit, name, sizeof name);
            printf("GUITEST button edit=[%s]\n", name); fflush(stdout);
        }
        return 0;
    case WM_DESTROY: printf("GUITEST button closed\n"); fflush(stdout); PostQuitMessage(0); return 0;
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
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"PortalsButtonTest";
    RegisterClassW(&wc);
    HWND h = CreateWindowW(L"PortalsButtonTest", L"Buttons and edit boxes", WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME,
                           200, 160, 500, 190, NULL, NULL, inst, NULL);
    ShowWindow(h, show);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (IsDialogMessageW(h, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
