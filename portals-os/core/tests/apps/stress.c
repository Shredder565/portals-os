/* stress.c - many short-lived processes and threads, and big VirtualAlloc
 * cycles: nothing may leak or crash (test.sh compares "mem" before/after). */
#include <stdio.h>
#include <string.h>
#include <windows.h>

static volatile LONG ran;
static DWORD WINAPI quick(void *arg) { InterlockedIncrement(&ran); return (DWORD)(INT_PTR)arg; }

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "child")) return 5;
    int ok = 1;
    /* 30 processes, a few at a time */
    for (int i = 0; i < 30; i += 3) {
        PROCESS_INFORMATION pi[3];
        STARTUPINFOA si = { sizeof si };
        for (int k = 0; k < 3; k++) {
            char cmd[] = "stress child";
            ok &= CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi[k]) != 0;
        }
        for (int k = 0; k < 3; k++) {
            DWORD c = 0;
            WaitForSingleObject(pi[k].hProcess, INFINITE);
            GetExitCodeProcess(pi[k].hProcess, &c);
            ok &= c == 5;
            CloseHandle(pi[k].hProcess);
            CloseHandle(pi[k].hThread);
        }
    }
    /* 200 threads, 8 at a time */
    for (int i = 0; i < 200; i += 8) {
        HANDLE t[8];
        for (int k = 0; k < 8; k++) t[k] = CreateThread(NULL, 0, quick, (void *)(INT_PTR)(i + k), 0, NULL);
        WaitForMultipleObjects(8, t, TRUE, INFINITE);
        for (int k = 0; k < 8; k++) { DWORD c = 0; GetExitCodeThread(t[k], &c); ok &= c == (DWORD)(i + k); CloseHandle(t[k]); }
    }
    /* 40 x 8 MB: reserve + commit, touch every page, release */
    for (int i = 0; i < 40; i++) {
        char *p = VirtualAlloc(NULL, 8 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) { ok = 0; break; }
        for (int off = 0; off < (8 << 20); off += 4096) p[off] = (char)i;
        ok &= p[4096 * 100] == (char)i;
        VirtualFree(p, 0, MEM_RELEASE);
    }
    /* a 1 GB reservation costs nothing until it is touched */
    char *big = VirtualAlloc(NULL, 1u << 30, MEM_RESERVE, PAGE_NOACCESS);
    ok &= big != NULL && VirtualAlloc(big + (512 << 20), 4096, MEM_COMMIT, PAGE_READWRITE) != NULL;
    if (big) { big[512 << 20] = 1; VirtualFree(big, 0, MEM_RELEASE); }
    printf("RESULT stress %s threads=%ld\n", ok && ran == 200 ? "OK" : "FAIL", ran);
    return ok && ran == 200 ? 0 : 1;
}
