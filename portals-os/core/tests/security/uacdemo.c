/*
 * uacdemo.c - asks for elevation the way programs do (tests/security/uac-test.py
 * answers the prompts with the mouse and keyboard):
 *   uacdemo filtered   (runas /limited: an administrator's filtered token)
 *       1. ShellExecuteEx "runas" elevated.exe  -> Yes
 *       2. the same                             -> No (ERROR_CANCELLED)
 *       3. ShellExecuteEx "open" needadmin.exe (manifest requireAdministrator) -> Yes
 *   uacdemo standard   (a standard user)
 *       4. "runas": the prompt asks for an administrator's name and password; a wrong one
 *       5. the right one: the program runs elevated as that administrator
 */
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>

static void say(const char *fmt, ...)
{
    char b[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b - 2, fmt, ap);
    va_end(ap);
    strcat(b, "\n");
    OutputDebugStringA(b);
}
static void step(int n, const char *verb, const char *file, const char *tag)
{
    SHELLEXECUTEINFOA si;
    memset(&si, 0, sizeof si);
    si.cbSize = sizeof si;
    si.fMask = SEE_MASK_NOCLOSEPROCESS;
    si.lpVerb = verb;
    si.lpFile = file;
    si.lpParameters = tag;
    si.nShow = SW_SHOWNORMAL;
    say("uacdemo: step %d asking (%s %s)", n, verb, file);
    SetLastError(0);
    BOOL ok = ShellExecuteExA(&si);
    DWORD e = GetLastError(), code = 999;
    if (ok && si.hProcess) { WaitForSingleObject(si.hProcess, 30000); GetExitCodeProcess(si.hProcess, &code); CloseHandle(si.hProcess); }
    say("uacdemo: step %d ok=%d error=%lu exit=%lu", n, ok, ok ? 0 : e, code);
}
int main(int argc, char **argv)
{
    const char *flag = "C:\\TEMP\\uacphase2.txt";
    if (argc > 1 && !strcmp(argv[1], "standard")) {
        while (GetFileAttributesA(flag) == INVALID_FILE_ATTRIBUTES) Sleep(300);
        Sleep(1000);
        step(4, "runas", "C:\\PORTALS\\APPS\\elevated.exe", "cred1");
        Sleep(1000);
        step(5, "runas", "C:\\PORTALS\\APPS\\elevated.exe", "cred2");
        say("RESULT uacdemo done");
        return 0;
    }
    Sleep(6000);                                       /* the desktop comes up */
    step(1, "runas", "C:\\PORTALS\\APPS\\elevated.exe", "yes1");
    Sleep(1000);
    step(2, "runas", "C:\\PORTALS\\APPS\\elevated.exe", "no1");
    Sleep(1000);
    step(3, "open", "C:\\PORTALS\\APPS\\needadmin.exe", "manifest1");
    Sleep(500);
    CreateDirectoryA("C:\\TEMP", NULL);
    HANDLE h = CreateFileA(flag, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return 0;
}
