/*
 * explorer.exe - Portals Explorer on Portals Core. Like on Windows it is two
 * things in one program:
 *   - the file manager (files.c): "explorer.exe [folder]";
 *   - the shell (shell.c): the desktop with its icons, the taskbar, the Start
 *     menu and Alt+Tab, when no shell is running yet (the "desktop" command or
 *     the logon screen start the program named in Winlogon\Shell) or with
 *     "/shell".
 */
#include "ui.h"

int shell_main(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show);
int files_main(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show);

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show)
{
    const char *c = cmdl ? cmdl : "";
    while (*c == ' ') c++;
    HWND tray = FindWindowW(L"Shell_TrayWnd", NULL);
    if (!lstrcmpiA(c, "/shell") || !tray) {
        /* one shell: a second one started in the same moment (the desktop command and a sign-in) leaves */
        HANDLE one = CreateMutexW(NULL, FALSE, L"PortalsShellProgram");
        if (one && GetLastError() == ERROR_ALREADY_EXISTS) return 0;
        return shell_main(inst, prev, cmdl, show);
    }
    return files_main(inst, prev, cmdl, show);
}
