/*
 * tnote.c - the "notepad" of the shell test: a GUI program that opens the
 * text file named on its command line in a multi-line EDIT (like Notepad),
 * prints what it read, and closes itself after two seconds. shtest.exe
 * registers it for .txt in HKEY_CLASSES_ROOT and opens a .txt with
 * ShellExecute.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static char text[4096];
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    static HWND edit;
    switch (m) {
    case WM_CREATE:
        edit = CreateWindowExA(0, "EDIT", text, WS_CHILD | WS_VISIBLE | ES_MULTILINE | WS_VSCROLL, 0, 0, 100, 100, h, (HMENU)1, NULL, NULL);
        SetTimer(h, 1, 2000, NULL);
        return 0;
    case WM_SIZE: MoveWindow(edit, 0, 0, LOWORD(lp), HIWORD(lp), TRUE); return 0;
    case WM_TIMER: {
        char back[4096];
        GetWindowTextA(edit, back, sizeof back);
        printf("RESULT tnote OK edit=[%s]\n", back);
        fflush(stdout);
        DestroyWindow(h);
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(h, m, wp, lp);
}
int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev;
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    char path[MAX_PATH] = "";
    if (argc > 1) WideCharToMultiByte(CP_UTF8, 0, argv[1], -1, path, sizeof path, NULL, NULL);
    LocalFree(argv);
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
    text[n] = 0;
    if (f) fclose(f);
    printf("tnote: opened [%s] %u bytes, command line [%s]\n", path, (unsigned)n, cmd);
    fflush(stdout);
    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = "TNote"; wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassA(&wc);
    char title[300];
    snprintf(title, sizeof title, "%s - TNote", path);
    HWND h = CreateWindowA("TNote", title, WS_OVERLAPPEDWINDOW, 200, 150, 480, 300, NULL, NULL, inst, NULL);
    ShowWindow(h, show);
    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageA(&m); }
    return n ? 0 : 2;
}
