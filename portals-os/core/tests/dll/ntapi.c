/* ntapi.exe - the NT API (ntdll Nt and Rtl functions, looked up with GetProcAddress
 * like most programs do) and the kernel32 functions of milestone 4:
 * versions (10.0.22631 everywhere), process/system information, virtual
 * memory, waits, strings and code pages, heaps, contexts, SLists, FLS,
 * FormatMessage, locales, environment expansion. */
#include <windows.h>
#include <winternl.h>
#include <versionhelpers.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s (line %d, error %lu)\n", what, __LINE__, GetLastError()); fails++; } } while (0)

typedef LONG (NTAPI *qip_fn)(HANDLE, ULONG, void *, ULONG, ULONG *);
typedef LONG (NTAPI *qsi_fn)(ULONG, void *, ULONG, ULONG *);
typedef LONG (NTAPI *alloc_fn)(HANDLE, void **, ULONG_PTR, SIZE_T *, ULONG, ULONG);
typedef LONG (NTAPI *free_fn)(HANDLE, void **, SIZE_T *, ULONG);
typedef LONG (NTAPI *prot_fn)(HANDLE, void **, SIZE_T *, ULONG, ULONG *);
typedef LONG (NTAPI *wait_fn)(HANDLE, BOOLEAN, LARGE_INTEGER *);
typedef LONG (NTAPI *delay_fn)(BOOLEAN, LARGE_INTEGER *);
typedef LONG (NTAPI *close_fn)(HANDLE);
typedef void (NTAPI *initus_fn)(UNICODE_STRING *, const wchar_t *);
typedef LONG (NTAPI *ver_fn)(RTL_OSVERSIONINFOW *);
typedef ULONG (NTAPI *st2err_fn)(LONG);
typedef LONG (NTAPI *u2mb_fn)(char *, ULONG, ULONG *, const wchar_t *, ULONG);
typedef void *(NTAPI *rha_fn)(void *, ULONG, SIZE_T);
typedef BOOLEAN (NTAPI *rhf_fn)(void *, ULONG, void *);
typedef void *(NTAPI *rhr_fn)(void *, ULONG, void *, SIZE_T);
typedef SIZE_T (NTAPI *rhs_fn)(void *, ULONG, void *);
typedef void (NTAPI *cap_fn)(CONTEXT *);
typedef void (NTAPI *rest_fn)(CONTEXT *, void *);

static volatile int restored;
static void WINAPI fls_cb(void *v) { if (v == (void *)0x1234) restored += 100; }
static DWORD WINAPI fls_thread(void *arg) { FlsSetValue((DWORD)(ULONG_PTR)arg, (void *)0x1234); return 0; }

#ifdef _WIN64
#define NCPU_AT 56                                       /* SYSTEM_BASIC_INFORMATION.NumberOfProcessors */
#define ARCH PROCESSOR_ARCHITECTURE_AMD64
#else
#define NCPU_AT 40
#define ARCH PROCESSOR_ARCHITECTURE_INTEL
#endif

int main(void)
{
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    CHECK(nt != NULL, "ntdll handle");
#define NT(type, name) type name = (type)GetProcAddress(nt, #name); CHECK(name != NULL, #name)
    NT(qip_fn, NtQueryInformationProcess); NT(qsi_fn, NtQuerySystemInformation);
    NT(alloc_fn, NtAllocateVirtualMemory); NT(free_fn, NtFreeVirtualMemory); NT(prot_fn, NtProtectVirtualMemory);
    NT(wait_fn, NtWaitForSingleObject); NT(delay_fn, NtDelayExecution); NT(close_fn, NtClose);
    NT(initus_fn, RtlInitUnicodeString); NT(ver_fn, RtlGetVersion); NT(st2err_fn, RtlNtStatusToDosError);
    NT(u2mb_fn, RtlUnicodeToMultiByteN); NT(rha_fn, RtlAllocateHeap); NT(rhf_fn, RtlFreeHeap);
    NT(rhr_fn, RtlReAllocateHeap); NT(rhs_fn, RtlSizeHeap); NT(cap_fn, RtlCaptureContext); 
#ifdef _WIN64
    NT(rest_fn, RtlRestoreContext);
#endif
    if (fails) return 1;

    /* versions: Windows 11 23H2 */
    RTL_OSVERSIONINFOW rv = { sizeof rv };
    CHECK(RtlGetVersion(&rv) == 0 && rv.dwMajorVersion == 10 && rv.dwMinorVersion == 0 && rv.dwBuildNumber == 22631, "RtlGetVersion");
    OSVERSIONINFOEXA va = { sizeof va };
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    CHECK(GetVersionExA((OSVERSIONINFOA *)&va) && va.dwMajorVersion == 10 && va.dwBuildNumber == 22631 && va.wProductType == VER_NT_WORKSTATION, "GetVersionExA");
    OSVERSIONINFOW vw = { sizeof vw };
    CHECK(GetVersionExW(&vw) && vw.dwMajorVersion == 10 && vw.dwBuildNumber == 22631, "GetVersionExW");
    CHECK(IsWindows10OrGreater() && IsWindows8Point1OrGreater() && IsWindowsVistaSP2OrGreater(), "IsWindows10OrGreater");
    OSVERSIONINFOEXW need11 = { sizeof need11 };
    need11.dwMajorVersion = 10; need11.dwBuildNumber = 22000;
    ULONGLONG m = VerSetConditionMask(VerSetConditionMask(0, VER_MAJORVERSION, VER_GREATER_EQUAL), VER_BUILDNUMBER, VER_GREATER_EQUAL);
    CHECK(VerifyVersionInfoW(&need11, VER_MAJORVERSION | VER_BUILDNUMBER, m), "Windows 11 build check");
    need11.dwMajorVersion = 11;
    CHECK(!VerifyVersionInfoW(&need11, VER_MAJORVERSION, m) && GetLastError() == ERROR_OLD_WIN_VERSION, "version 11.0 is newer");
    DWORD gv = GetVersion();
    CHECK((gv & 0xFF) == 10 && (gv >> 16) == 22631, "GetVersion");
    unsigned char *peb = 
#ifdef _WIN64
        (unsigned char *)__readgsqword(0x60);
#else
        (unsigned char *)__readfsdword(0x30);
#endif
    CHECK(*(ULONG *)(peb + (sizeof(void *) == 8 ? 0x118 : 0xA4)) == 10 && *(USHORT *)(peb + (sizeof(void *) == 8 ? 0x120 : 0xAC)) == 22631, "PEB OS version");

    /* process and system information */
    PROCESS_BASIC_INFORMATION pbi;
    ULONG len = 0;
    CHECK(NtQueryInformationProcess(GetCurrentProcess(), ProcessBasicInformation, &pbi, sizeof pbi, &len) == 0 &&
          pbi.PebBaseAddress == (void *)peb && (DWORD)pbi.UniqueProcessId == GetCurrentProcessId() && len == sizeof pbi, "NtQueryInformationProcess");
    ULONG_PTR port = 1;
    CHECK(NtQueryInformationProcess(GetCurrentProcess(), 7, &port, sizeof port, NULL) == 0 && port == 0, "ProcessDebugPort");
    unsigned char sbi[64];
    CHECK(NtQuerySystemInformation(0, sbi, sizeof sbi, &len) == 0 && *(ULONG *)(sbi + 8) == 4096 && sbi[NCPU_AT] >= 1, "SystemBasicInformation");
    CHECK(NtQuerySystemInformation(0, sbi, 10, &len) == (LONG)0xC0000004 && len == NCPU_AT + sizeof(void *), "info length mismatch");
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    CHECK(si.dwPageSize == 4096 && si.dwNumberOfProcessors == sbi[NCPU_AT] && si.wProcessorArchitecture == ARCH, "GetSystemInfo");
    GetNativeSystemInfo(&si);
    MEMORYSTATUSEX ms = { sizeof ms };
    CHECK(GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > ms.ullAvailPhys && ms.ullAvailPhys > 1024 * 1024, "GlobalMemoryStatusEx");
    CHECK(IsProcessorFeaturePresent(PF_XMMI64_INSTRUCTIONS_AVAILABLE) && !IsProcessorFeaturePresent(PF_3DNOW_INSTRUCTIONS_AVAILABLE), "IsProcessorFeaturePresent");
    LARGE_INTEGER f1, c1, c2;
    CHECK(QueryPerformanceFrequency(&f1) && f1.QuadPart > 1000000, "QueryPerformanceFrequency");
    QueryPerformanceCounter(&c1);

    /* virtual memory */
    void *base = NULL;
    SIZE_T size = 3 * 4096 + 5;
    CHECK(NtAllocateVirtualMemory(GetCurrentProcess(), &base, 0, &size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == 0 && base && size == 4 * 4096, "NtAllocateVirtualMemory");
    memset(base, 0x5A, 4 * 4096);
    ULONG old = 0;
    void *pb = base; SIZE_T ps = 100;
    CHECK(NtProtectVirtualMemory(GetCurrentProcess(), &pb, &ps, PAGE_READONLY, &old) == 0 && old == PAGE_READWRITE && ps == 4096, "NtProtectVirtualMemory");
    MEMORY_BASIC_INFORMATION mbi;
    CHECK(VirtualQuery(base, &mbi, sizeof mbi) == sizeof mbi && mbi.Protect == PAGE_READONLY && mbi.State == MEM_COMMIT && mbi.RegionSize == 4096, "VirtualQuery");
    size = 0;
    CHECK(NtFreeVirtualMemory(GetCurrentProcess(), &base, &size, MEM_RELEASE) == 0, "NtFreeVirtualMemory");
    CHECK(VirtualQuery(base, &mbi, sizeof mbi) && mbi.State == MEM_FREE, "freed");

    /* waits */
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    LARGE_INTEGER t = { .QuadPart = -20 * 10000 };          /* 20 ms, relative */
    DWORD t0 = GetTickCount();
    CHECK(NtWaitForSingleObject(ev, FALSE, &t) == STATUS_TIMEOUT && GetTickCount() - t0 >= 15, "NtWaitForSingleObject timeout");
    SetEvent(ev);
    CHECK(NtWaitForSingleObject(ev, FALSE, NULL) == 0, "NtWaitForSingleObject signalled");
    CHECK(NtClose(ev) == 0 && NtClose(ev) == (LONG)0xC0000008, "NtClose");
    t.QuadPart = -10 * 10000;
    t0 = GetTickCount();
    CHECK(NtDelayExecution(FALSE, &t) == 0 && GetTickCount() - t0 >= 8, "NtDelayExecution");
    Sleep(0);
    SwitchToThread();
    QueryPerformanceCounter(&c2);
    CHECK(c2.QuadPart > c1.QuadPart, "QueryPerformanceCounter");

    /* strings */
    UNICODE_STRING us;
    RtlInitUnicodeString(&us, L"Portals");
    CHECK(us.Length == 14 && us.MaximumLength == 16, "RtlInitUnicodeString");
    char mb[16]; ULONG got = 0;
    CHECK(RtlUnicodeToMultiByteN(mb, sizeof mb, &got, L"caf\x00e9\x20ac", 10) == 0 && got == 8 && !memcmp(mb, "caf\xc3\xa9\xe2\x82\xac", 8), "RtlUnicodeToMultiByteN (ANSI = UTF-8)");
    CHECK(RtlNtStatusToDosError(0xC0000034) == ERROR_FILE_NOT_FOUND && RtlNtStatusToDosError(0xC0000005) == ERROR_NOACCESS &&
          RtlNtStatusToDosError(0) == 0, "RtlNtStatusToDosError");
    wchar_t w[32];
    CHECK(MultiByteToWideChar(CP_UTF8, 0, "\xe2\x82\xac" "1 \xc3\xa9", -1, w, 32) == 5 && w[0] == 0x20AC && w[3] == 0xE9, "MultiByteToWideChar UTF-8");
    CHECK(MultiByteToWideChar(1252, 0, "\x80\xe9", 2, w, 32) == 2 && w[0] == 0x20AC && w[1] == 0xE9 && GetACP() == CP_UTF8, "MultiByteToWideChar 1252");
    CHECK(MultiByteToWideChar(437, 0, "\x82\xdb", 2, w, 32) == 2 && w[0] == 0xE9 && w[1] == 0x2588, "MultiByteToWideChar 437");
    CHECK(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, "\xff", 1, w, 32) == 0 && GetLastError() == ERROR_NO_UNICODE_TRANSLATION, "invalid UTF-8");
    char u8[16];
    CHECK(WideCharToMultiByte(CP_UTF8, 0, L"\x20ac\xd83d\xde00", 3, u8, sizeof u8, NULL, NULL) == 7 && !memcmp(u8, "\xe2\x82\xac\xf0\x9f\x98\x80", 7), "WideCharToMultiByte UTF-8");
    BOOL used = FALSE;
    CHECK(WideCharToMultiByte(1252, 0, L"a\x4e2d", 2, u8, sizeof u8, NULL, &used) == 2 && u8[1] == '?' && used, "WideCharToMultiByte default char");
    CPINFO cpi;
    CHECK(GetCPInfo(CP_UTF8, &cpi) && cpi.MaxCharSize == 4 && GetCPInfo(1252, &cpi) && cpi.MaxCharSize == 1, "GetCPInfo");
    wchar_t up[16];
    CHECK(LCMapStringEx(LOCALE_NAME_USER_DEFAULT, LCMAP_UPPERCASE, L"Stra\u00dfe \u00e9t\u00e9", -1, up, 16, NULL, NULL, 0) == 11 && up[7] == 0xC9, "LCMapStringEx");
    CHECK(CompareStringEx(NULL, NORM_IGNORECASE, L"Hello", -1, L"hELLO", -1, NULL, NULL, 0) == CSTR_EQUAL &&
          CompareStringEx(NULL, 0, L"apple", -1, L"Banana", -1, NULL, NULL, 0) == CSTR_LESS_THAN &&
          CompareStringOrdinal(L"a", -1, L"B", -1, FALSE) == CSTR_GREATER_THAN, "CompareStringEx");
    wchar_t loc[LOCALE_NAME_MAX_LENGTH];
    CHECK(GetUserDefaultLocaleName(loc, LOCALE_NAME_MAX_LENGTH) == 6 && !wcscmp(loc, L"en-US"), "GetUserDefaultLocaleName");
    wchar_t dec[4];
    CHECK(GetLocaleInfoEx(L"en-US", LOCALE_SDECIMAL, dec, 4) == 2 && dec[0] == '.', "GetLocaleInfoEx");

    /* FormatMessage */
    wchar_t *msg = NULL;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_IGNORE_INSERTS, NULL,
                             ERROR_FILE_NOT_FOUND, 0, (wchar_t *)&msg, 0, NULL);
    CHECK(n && msg && !wcscmp(msg, L"The system cannot find the file specified.\r\n"), "FormatMessageW system message");
    LocalFree(msg);
    char fm[64];
    DWORD_PTR args[] = { (DWORD_PTR)"disk", 42 };
    CHECK(FormatMessageA(FORMAT_MESSAGE_FROM_STRING | FORMAT_MESSAGE_ARGUMENT_ARRAY, "%1 has %2!d! files%0", 0, 0, fm, sizeof fm, (va_list *)args) == 17 &&
          !strcmp(fm, "disk has 42 files"), "FormatMessageA inserts");
    CHECK(FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM, NULL, 0x12345, 0, fm, sizeof fm, NULL) == 0 && GetLastError() == ERROR_MR_MID_NOT_FOUND, "unknown message");

    /* heaps */
    void *heap = GetProcessHeap();
    char *h1 = RtlAllocateHeap(heap, HEAP_ZERO_MEMORY, 100);
    CHECK(h1 && !h1[99] && RtlSizeHeap(heap, 0, h1) == 100, "RtlAllocateHeap");
    h1 = RtlReAllocateHeap(heap, HEAP_ZERO_MEMORY, h1, 5000);
    CHECK(h1 && !h1[4999] && HeapSize(heap, 0, h1) == 5000 && RtlFreeHeap(heap, 0, h1), "RtlReAllocateHeap");

#ifdef _WIN64                                      /* (32-bit programs have no RtlRestoreContext) */
    /* contexts: RtlCaptureContext + RtlRestoreContext come back here once */
    CONTEXT ctx;
    restored = 0;
    RtlCaptureContext(&ctx);
    if (!restored) { restored = 1; RtlRestoreContext(&ctx, NULL); }
    CHECK(restored == 1, "RtlCaptureContext/RtlRestoreContext");
#endif

    /* SLists */
    SLIST_HEADER head;
    InitializeSListHead(&head);
    SLIST_ENTRY *items = _aligned_malloc(4 * sizeof(SLIST_ENTRY), MEMORY_ALLOCATION_ALIGNMENT);
    for (int i = 0; i < 4; i++) InterlockedPushEntrySList(&head, &items[i]);
    CHECK(QueryDepthSList(&head) == 4 && InterlockedPopEntrySList(&head) == &items[3] && QueryDepthSList(&head) == 3, "SList push/pop");
    CHECK(InterlockedFlushSList(&head) == &items[2] && !InterlockedPopEntrySList(&head), "SList flush");
    _aligned_free(items);

    /* fiber-local storage: the callback runs when the thread ends */
    restored = 0;
    DWORD fls = FlsAlloc(fls_cb);
    CHECK(fls != FLS_OUT_OF_INDEXES && FlsSetValue(fls, (void *)7) && FlsGetValue(fls) == (void *)7, "FlsAlloc/Set/Get");
    HANDLE th = CreateThread(NULL, 0, fls_thread, (void *)(ULONG_PTR)fls, 0, NULL);
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    CHECK(restored == 100 && FlsGetValue(fls) == (void *)7 && FlsFree(fls), "FLS callback at thread exit");

    /* environment, time, debug output */
    SetEnvironmentVariableW(L"PORTALS_TEST", L"yes");
    wchar_t ex[128];
    DWORD el = ExpandEnvironmentStringsW(L"%PORTALS_TEST% and %NO_SUCH_VAR%", ex, 128);
    CHECK(el == 22 && !wcscmp(ex, L"yes and %NO_SUCH_VAR%"), "ExpandEnvironmentStringsW");
    wchar_t ev2[8];
    CHECK(GetEnvironmentVariableW(L"portals_test", ev2, 8) == 3 && !wcscmp(ev2, L"yes"), "GetEnvironmentVariableW");
    SYSTEMTIME st, lt;
    GetSystemTime(&st); GetLocalTime(&lt);
    FILETIME ft, ft2;
    GetSystemTimePreciseAsFileTime(&ft);
    CHECK(st.wYear >= 2024 && SystemTimeToFileTime(&st, &ft2) && FileTimeToSystemTime(&ft2, &lt) && lt.wSecond == st.wSecond && lt.wDay == st.wDay, "SystemTime <-> FileTime");
    TIME_ZONE_INFORMATION tz;
    CHECK(GetTimeZoneInformation(&tz) != TIME_ZONE_ID_INVALID && tz.Bias == 0, "GetTimeZoneInformation");
    OutputDebugStringA("ntapi: hello from OutputDebugStringA\n");
    SetUnhandledExceptionFilter(NULL);

    printf("RESULT ntapi %s version=%lu.%lu.%lu\n", fails ? "FAIL" : "OK", rv.dwMajorVersion, rv.dwMinorVersion, rv.dwBuildNumber);
    return fails;
}
