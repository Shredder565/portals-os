/* sndbeep.c - Beep(1500, 500) (synchronous) and MessageBeep(MB_ICONEXCLAMATION)
 * (880 Hz, asynchronous); Beep with a bad frequency fails. */
#include <windows.h>
#include <stdio.h>
int main(void)
{
    DWORD t0 = GetTickCount();
    BOOL ok = Beep(1500, 500);
    DWORD ms = GetTickCount() - t0;
    Sleep(300);
    BOOL mb = MessageBeep(MB_ICONEXCLAMATION);
    Sleep(500);
    SetLastError(0);
    BOOL bad = Beep(5, 100);
    DWORD e = GetLastError();
    int pass = ok && mb && !bad && e == ERROR_INVALID_PARAMETER && ms >= 480 && ms < 3000;
    printf("RESULT sndbeep %s ms=%lu bad=%d err=%lu\n", pass ? "OK" : "FAIL", ms, bad, e);
    return !pass;
}
