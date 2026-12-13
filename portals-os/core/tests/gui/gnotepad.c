/* gnotepad.c - GUI test: a Notepad-like window, a multi-line EDIT control
 * that fills the client area and follows WM_SIZE, with a fixed-pitch font. */
#include <windows.h>
#include <stdio.h>

static HWND edit;

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
                               0, 0, 100, 100, h, (HMENU)1, NULL, NULL);
        HFONT f = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, 0, FIXED_PITCH | FF_MODERN, L"Consolas");
        SendMessageW(edit, WM_SETFONT, (WPARAM)f, TRUE);
        SetWindowTextW(edit, L"Portals Notepad\r\n");
        SendMessageW(edit, EM_SETSEL, (WPARAM)-1, -1);
        printf("GUITEST notepad created\n"); fflush(stdout);
        return 0;
    }
    case WM_SIZE: MoveWindow(edit, 0, 0, LOWORD(lp), HIWORD(lp), TRUE); return 0;
    case WM_SETFOCUS: SetFocus(edit); return 0;
    case WM_COMMAND:
        if (HIWORD(wp) == EN_CHANGE) {
            int lines = (int)SendMessageW(edit, EM_GETLINECOUNT, 0, 0);
            char text[256];
            GetWindowTextA(edit, text, sizeof text);
            for (char *p = text; *p; p++) if (*p == '\r') *p = '|'; else if (*p == '\n') *p = '/';
            printf("GUITEST notepad lines=%d text=[%s]\n", lines, text); fflush(stdout);
        }
        return 0;
    case WM_CLOSE: {
        int n = GetWindowTextLengthW(edit);
        printf("GUITEST notepad closing with %d characters\n", n); fflush(stdout);
        DestroyWindow(h);
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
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
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"PortalsNotepad";
    RegisterClassW(&wc);
    HWND h = CreateWindowW(L"PortalsNotepad", L"Untitled - Notepad", WS_OVERLAPPEDWINDOW, 160, 120, 560, 360, NULL, NULL, inst, NULL);
    ShowWindow(h, show);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}
