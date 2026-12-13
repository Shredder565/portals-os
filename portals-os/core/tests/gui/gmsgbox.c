/* gmsgbox.c - GUI test: MessageBox without a window of its own (Yes/No with a
 * question icon), then an OK box with the information icon. */
#include <windows.h>
#include <stdio.h>

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)inst; (void)prev; (void)cmd; (void)show;
    int r = MessageBoxW(NULL, L"Portals Core can show message boxes now.\nDo you like the brown theme?",
                        L"Portals", MB_YESNO | MB_ICONQUESTION);
    printf("GUITEST msgbox answer=%s\n", r == IDYES ? "yes" : r == IDNO ? "no" : "other"); fflush(stdout);
    r = MessageBoxA(NULL, "Thank you! This box was opened with MessageBoxA.", "Portals", MB_OK | MB_ICONINFORMATION);
    printf("GUITEST msgbox second=%d\n", r); fflush(stdout);
    return 0;
}
