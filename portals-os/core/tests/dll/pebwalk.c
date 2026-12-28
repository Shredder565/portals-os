/* pebwalk.exe - finds modules the way shellcode, packers and some runtimes
 * do: GS:[0x60] -> PEB -> Ldr -> InMemoryOrderModuleList, then parses
 * KERNEL32.DLL's export directory by hand to get LoadLibraryA and
 * GetProcAddress, loads tdll.dll with them and finds it in all three lists.
 * Also: API-set names, GetModuleHandleEx(FROM_ADDRESS). */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <winternl.h>

#ifdef _WIN64
#define PEB_ __readgsqword(0x60)
#define PEB_LDR_AT 0x18
#define LDR_MEM_AT 0x20
#else
#define PEB_ __readfsdword(0x30)
#define PEB_LDR_AT 0x0C
#define LDR_MEM_AT 0x14
#endif
typedef struct { LIST_ENTRY load, mem, init; void *base, *entry; ULONG size; UNICODE_STRING full, name; } ENTRY;

static void *find_export(unsigned char *b, const char *name)
{
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    IMAGE_DATA_DIRECTORY *d = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    IMAGE_EXPORT_DIRECTORY *ed = (IMAGE_EXPORT_DIRECTORY *)(b + d->VirtualAddress);
    DWORD *names = (DWORD *)(b + ed->AddressOfNames), *funcs = (DWORD *)(b + ed->AddressOfFunctions);
    WORD *ords = (WORD *)(b + ed->AddressOfNameOrdinals);
    for (DWORD i = 0; i < ed->NumberOfNames; i++)
        if (!strcmp((char *)b + names[i], name)) return b + funcs[ords[i]];
    return NULL;
}

static int in_list(LIST_ENTRY *head, int off, const wchar_t *name)
{
    for (LIST_ENTRY *e = head->Flink; e != head; e = e->Flink) {
        ENTRY *m = (ENTRY *)((char *)e - off);
        if (m->name.Buffer && !_wcsicmp(m->name.Buffer, name)) return 1;
    }
    return 0;
}

int main(void)
{
    unsigned char *peb = (unsigned char *)PEB_;
    unsigned char *ldr = *(unsigned char **)(peb + PEB_LDR_AT);
    LIST_ENTRY *mem = (LIST_ENTRY *)(ldr + LDR_MEM_AT);
    int n = 0, fails = 0;
    void *k32 = NULL;
    wchar_t order[3][32];
    for (LIST_ENTRY *e = mem->Flink; e != mem; e = e->Flink, n++) {
        ENTRY *m = (ENTRY *)((char *)e - 2 * sizeof(void *));
        if (n < 3) { wcsncpy(order[n], m->name.Buffer, 31); order[n][31] = 0; }
        if (n == 0 && m->base != GetModuleHandleA(NULL)) fails++;
        if (!_wcsicmp(m->name.Buffer, L"kernel32.dll")) k32 = m->base;
    }
    printf("modules: %ls, %ls, %ls (%d in all)\n", order[0], order[1], order[2], n);
    if (n < 3 || _wcsicmp(order[0], L"pebwalk.exe") || _wcsicmp(order[1], L"ntdll.dll") || _wcsicmp(order[2], L"kernel32.dll")) fails++;
    if (!k32 || k32 != GetModuleHandleA("KERNEL32")) { printf("kernel32 %p\n", k32); return 1; }

    typedef HMODULE (WINAPI *ll_fn)(const char *);
    typedef FARPROC (WINAPI *gpa_fn)(HMODULE, const char *);
    ll_fn ll = (ll_fn)find_export(k32, "LoadLibraryA");
    gpa_fn gpa = (gpa_fn)find_export(k32, "GetProcAddress");
    if (!ll || !gpa || (void *)gpa != (void *)GetProcAddress((HMODULE)k32, "GetProcAddress")) { printf("exports by hand failed\n"); return 1; }
    HMODULE t = ll("tdll.dll");
    typedef int (*add_fn)(int, int);
    add_fn add = t ? (add_fn)gpa(t, "tdll_add") : NULL;
    if (!add || add(1, 2) != 3) fails++;
    int lists = in_list((LIST_ENTRY *)(ldr + LDR_MEM_AT - 2 * sizeof(void *)), 0, L"tdll.dll") + in_list(mem, 2 * sizeof(void *), L"tdll.dll") +
                in_list((LIST_ENTRY *)(ldr + LDR_MEM_AT + 2 * sizeof(void *)), 4 * sizeof(void *), L"tdll.dll");
    if (lists != 3) fails++;

    HMODULE from = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (const char *)add, &from);
    if (from != t) fails++;
    if (GetModuleHandleA("api-ms-win-core-synch-l1-2-0.dll") != (HMODULE)k32) fails++;
    HMODULE crt = LoadLibraryA("api-ms-win-crt-runtime-l1-1-0.dll");
    if (!crt || crt != GetModuleHandleA("ucrtbase.dll") || !GetProcAddress(crt, "_initterm")) fails++;
    if (!GetModuleHandleA("ntdll") || !GetProcAddress(GetModuleHandleA("ntdll"), "RtlCaptureContext")) fails++;
    printf("RESULT pebwalk %s modules=%d lists=%d\n", fails ? "FAIL" : "OK", n, lists);
    return fails;
}
