/* process.c - CreateProcess: start child.exe with arguments and an
 * inherited environment variable, wait for it, read its exit code (7). */
#include <stdio.h>
#include <windows.h>
int main(void) {
    SetEnvironmentVariableA("PORTALS_TEST", "inherited");
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    char cmd[] = "child.exe alpha \"beta gamma\"";
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        printf("RESULT process FAIL CreateProcess error %lu\n", GetLastError());
        return 1;
    }
    DWORD running = 0;
    GetExitCodeProcess(pi.hProcess, &running);
    DWORD w = WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 0, tcode = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    GetExitCodeThread(pi.hThread, &tcode);
    int ok = w == WAIT_OBJECT_0 && code == 7 && tcode == 7 && pi.dwProcessId != GetCurrentProcessId() &&
             GetProcessId(pi.hProcess) == pi.dwProcessId && (running == STILL_ACTIVE || running == 7);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    /* a program that does not exist */
    char bad[] = "nosuchprogram.exe";
    int fails = !CreateProcessA(NULL, bad, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    printf("RESULT process %s child exit code %lu pid %lu\n", ok && fails ? "OK" : "FAIL", code, pi.dwProcessId);
    return ok && fails ? 0 : 1;
}
