/* commit.c - memory runs out in good order: VirtualAlloc and malloc fail with an error, a program that needs
 * more than there is does not start, and afterwards everything is there again. */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include "t.h"

/* A thread's stack grows page by page, and with no memory left the next page is a stack overflow (on Windows too). How much is
 * left after the loop below (under 64 KB) depends on the machine: have the stack that CreateProcess needs before. */
static __attribute__((noinline)) void stack_first(void)
{
    volatile char a[65536];
    for (int i = sizeof a - 1; i >= 0; i -= 1024) a[i] = 0;
}

int main(void)
{
    stack_first();
    MEMORYSTATUSEX m = { sizeof m }, m2 = { sizeof m2 };
    CHECK(GlobalMemoryStatusEx(&m) && m.ullAvailPageFile > 0);
    static void *blk[4096];
    int n = 0;
    SIZE_T step = 16 << 20;
    /* address space is not the limit: 1 TB can be reserved */
    void *big = VirtualAlloc(NULL, 1ull << 40, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(big != NULL);
    CHECK(VirtualAlloc((char *)big + (1ull << 39), 4096, MEM_COMMIT, PAGE_READWRITE) != NULL);
    ((char *)big)[1ull << 39] = 1;
    CHECK(VirtualFree(big, 0, MEM_RELEASE));
    CHECK(!VirtualAlloc(NULL, 1ull << 40, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) && (GetLastError() == ERROR_COMMITMENT_LIMIT || GetLastError() == ERROR_NOT_ENOUGH_MEMORY));
    while (step >= 65536 && n < 4096) {
        void *p = VirtualAlloc(NULL, step, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) { step /= 2; continue; }
        blk[n++] = p;
    }
    DWORD e = GetLastError();
    CHECK(n > 8 && n < 4096 && (e == ERROR_COMMITMENT_LIMIT || e == ERROR_NOT_ENOUGH_MEMORY));
    /* everything promised can be used */
    ULONGLONG sum = 0;
    for (int i = 0; i < n; i++) {
        MEMORY_BASIC_INFORMATION mi;
        VirtualQuery(blk[i], &mi, sizeof mi);
        for (SIZE_T o = 0; o < mi.RegionSize; o += 4096) ((volatile char *)blk[i])[o] = (char)i;
        sum += mi.RegionSize;
    }
    CHECK(malloc(64 << 20) == NULL);
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    char cmd[] = "hello.exe";
    BOOL started = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);     /* it may just fit, or not: no hang, no crash of ours */
    if (started) { WaitForSingleObject(pi.hProcess, 20000); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
    for (int i = 0; i < n; i++) VirtualFree(blk[i], 0, MEM_RELEASE);
    GlobalMemoryStatusEx(&m2);
    CHECK(m2.ullAvailPageFile + (8 << 20) >= m.ullAvailPageFile);
    CHECK(sum >= m.ullAvailPageFile / 2);
    CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi) && WaitForSingleObject(pi.hProcess, 20000) == WAIT_OBJECT_0);
    DONE("commit");
}
