/*
 * big.c - a program of well over 2 MB (a 3.2 MB table in .rdata, 1 MB of
 * .data), to check that the loader maps programs from their file on demand:
 *   - the table's contents, read at both ends, everywhere and backwards;
 *   - only touched pages use memory (GetProcessMemoryInfo);
 *   - copy-on-write: what this process writes to .data, a second process
 *     running the same file does not see (it runs "big child");
 *   - page rights of the sections (VirtualQuery): code execute + read, tables
 *     read-only, data copy-on-write and then writable; writing to the table
 *     and running data both fault;
 *   - bigdll.dll and bigdll2.dll, the same DLL at the same preferred address:
 *     the second is relocated page by page (pointers across page edges too).
 * Built with -Wl,--image-base 0x140000000 like MSVC programs.
 */
#include <windows.h>
#include <psapi.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#define N 400000
extern const uint64_t table[N];
__asm__(".section .rdata,\"dr\"\n.balign 16\n.globl table\ntable:\n.set v, 1\n.rept 400000\n.quad v * 0x9E3779B1 + 0x1234567\n.set v, v + 1\n.endr\n.text\n");
static uint64_t expect(int i) { return (uint64_t)(i + 1) * 0x9E3779B1u + 0x1234567u; }
#define M 131072
uint64_t data[M] = { 11, 22, 33, [M / 2] = 44, [M - 1] = 55 };

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad = 1; printf("big: FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static size_t working_set(void)
{
    PROCESS_MEMORY_COUNTERS c = { sizeof c };
    return K32GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof c) ? c.WorkingSetSize : 0;
}
static DWORD prot(const void *p) { MEMORY_BASIC_INFORMATION m; return VirtualQuery(p, &m, sizeof m) ? m.Protect : 0; }

static volatile DWORD faults;
static jmp_buf jb;
static LONG CALLBACK veh(EXCEPTION_POINTERS *e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    faults++;
    e->ContextRecord->Rip = (DWORD64)(uintptr_t)longjmp;
    e->ContextRecord->Rcx = (DWORD64)(uintptr_t)jb;
    e->ContextRecord->Rdx = 1;
    e->ContextRecord->Rsp = (e->ContextRecord->Rsp & ~15ull) - 40;
    return EXCEPTION_CONTINUE_EXECUTION;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) {
        int ok = data[0] == 11 && data[M / 2] == 44 && data[M - 1] == 55 && table[N - 1] == expect(N - 1);
        data[0] = 999;
        printf("RESULT bigchild %s data=%llu,%llu,%llu\n", ok ? "OK" : "FAILED", (unsigned long long)data[1], (unsigned long long)data[M / 2], (unsigned long long)data[M - 1]);
        return ok ? 5 : 1;
    }
    size_t ws0 = working_set();
    CHECK(ws0 && ws0 < 3u << 20, "working set %llu KB before touching the table", (unsigned long long)ws0 >> 10);
    CHECK(table[N - 1] == expect(N - 1) && table[0] == expect(0), "table ends");
    for (int i = N - 1; i >= 0; i -= 511) if (table[i] != expect(i)) { CHECK(0, "table[%d]", i); break; }
    for (int i = 0; i < N; i++) if (table[i] != expect(i)) { CHECK(0, "table[%d]", i); break; }
    size_t ws1 = working_set();
    CHECK(ws1 >= ws0 + (3u << 20), "working set %llu -> %llu KB", (unsigned long long)ws0 >> 10, (unsigned long long)ws1 >> 10);

    DWORD code = prot(main), ro = prot(table), cow = prot(&data[M / 4]);
    data[M / 4] = 7;
    DWORD rw = prot(&data[M / 4]);
    CHECK(code == PAGE_EXECUTE_READ && ro == PAGE_READONLY && cow == PAGE_WRITECOPY && rw == PAGE_READWRITE, "rights %lx %lx %lx %lx", code, ro, cow, rw);
    void *h = AddVectoredExceptionHandler(1, veh);
    if (!setjmp(jb)) *(volatile uint64_t *)(uintptr_t)&table[1000] = 1;
    data[M / 4] = 0xC3C3C3C3C3C3C3C3ull;
    if (!setjmp(jb)) ((void (*)(void))(uintptr_t)&data[M / 4])();
    RemoveVectoredExceptionHandler(h);
    CHECK(faults == 2 && table[1000] == expect(1000), "%lu of 2 forbidden accesses faulted", faults);

    data[0] = 100; data[M / 2] = 200; data[M - 1] = 300;
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    char cmd[] = "big.exe child";
    DWORD ec = 0;
    CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi), "CreateProcess error %lu", GetLastError());
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    CHECK(ec == 5, "the second process saw our data (exit code %lu)", ec);
    CHECK(data[0] == 100 && data[M / 2] == 200 && data[M - 1] == 300, "our data changed");

    HMODULE d[2] = { LoadLibraryA("bigdll.dll"), LoadLibraryA("bigdll2.dll") };
    int moved = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(d[i], "LoadLibrary %d: error %lu", i, GetLastError());
        int (*check)(void) = d[i] ? (int (*)(void))GetProcAddress(d[i], "bigdll_check") : NULL;
        int r = check ? check() : -1;
        CHECK(r == 0, "bigdll %d: pointer %d is wrong", i, r);
        IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)d[i] + ((IMAGE_DOS_HEADER *)d[i])->e_lfanew);
        CHECK(nt->OptionalHeader.ImageBase == (ULONGLONG)(uintptr_t)d[i], "ImageBase in memory");
        if ((ULONGLONG)(uintptr_t)d[i] != 0x7D0000000ull) moved++;
        if (d[i]) FreeLibrary(d[i]);
    }
    CHECK(moved == 1, "%d of 2 DLLs moved", moved);
    HANDLE f = CreateFileA("C:\\PORTALS\\APPS\\big.exe", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(f == INVALID_HANDLE_VALUE, "a running program could be opened for writing");
    if (bad) { printf("RESULT big FAILED\n"); return 1; }
    printf("RESULT big OK table=%d ws=%s faults=%lu moved=%d\n", N, ws1 - ws0 >= 3u << 20 ? "demand" : "?", faults, moved);
    return 0;
}
